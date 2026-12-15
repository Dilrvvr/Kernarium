// SPDX-License-Identifier: GPL-2.0-or-later
#include "provider.hpp"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netinet/tcp.h>
#if UML_SLIRP_TESTING
#include <poll.h>
#endif
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <utility>

namespace uml::network {
namespace {

constexpr auto request_wait = std::chrono::seconds{2};
/* Darwin's TCP_CONNECTION_INFO reports TCPS_LISTEN as 1. The iOS SDK
 * publishes the query but omits the TCP state constants. */
constexpr int tcp_listen_state = 1;
constexpr std::array<uint8_t, 2> protocols{
	UML_PORT_FORWARD_TCP, UML_PORT_FORWARD_UDP};

bool equal_forward(const uml_port_forward &left, const uml_port_forward &right)
{
	return left.id == right.id && left.host_port == right.host_port &&
		left.guest_port == right.guest_port && left.protocols == right.protocols &&
		left.enabled == right.enabled && left.external == right.external;
}

bool valid_forward(const uml_port_forward &forward)
{
	return forward.id != 0 && forward.host_port != 0 &&
		forward.guest_port != 0 && forward.protocols != 0 &&
		(forward.protocols & ~(UML_PORT_FORWARD_TCP | UML_PORT_FORWARD_UDP)) == 0 &&
		forward.enabled <= 1 && forward.external <= 1 &&
		(forward.host_port != 5555 ||
		 (forward.protocols & UML_PORT_FORWARD_TCP) == 0);
}

template<typename Records>
auto find_record(Records &records, uint64_t id)
{
	return std::ranges::find_if(records, [=](const auto &record) {
		return record.state.forward.id == id;
	});
}

int tcp_state(int descriptor) noexcept
{
	tcp_connection_info info{};
	socklen_t size = sizeof(info);
	if (::getsockopt(descriptor, IPPROTO_TCP, TCP_CONNECTION_INFO, &info, &size) < 0)
		return -1;
	return info.tcpi_state;
}

int probe_address(in_addr address, uint16_t port) noexcept
{
	const uml::platform::UniqueDescriptor probe{::socket(AF_INET, SOCK_STREAM, 0)};
	if (probe.get() < 0)
		return errno;
	const int reuse = 1;
	if (::setsockopt(probe.get(), SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0)
		return errno;
	sockaddr_in local{};
	local.sin_len = sizeof(local);
	local.sin_family = AF_INET;
	local.sin_addr = address;
	local.sin_port = htons(port);
	return ::bind(probe.get(), reinterpret_cast<const sockaddr *>(&local),
		sizeof(local)) == 0 ? 0 : errno;
}

int probe_tcp(in_addr address, uint16_t port) noexcept
{
	if (address.s_addr != htonl(INADDR_ANY))
		return probe_address({htonl(INADDR_ANY)}, port);
	int error = probe_address({htonl(INADDR_LOOPBACK)}, port);
	if (error != 0)
		return error;
	ifaddrs *interfaces = nullptr;
	if (::getifaddrs(&interfaces) < 0)
		return errno;
	for (auto *entry = interfaces; entry != nullptr; entry = entry->ifa_next) {
		if (entry->ifa_addr == nullptr || entry->ifa_addr->sa_family != AF_INET)
			continue;
		const auto *local = reinterpret_cast<const sockaddr_in *>(entry->ifa_addr);
		if (local->sin_addr.s_addr == htonl(INADDR_LOOPBACK))
			continue;
		error = probe_address(local->sin_addr, port);
		if (error != 0)
			break;
	}
	::freeifaddrs(interfaces);
	return error;
}

void log_bind(uint8_t protocol, uint16_t host_port, uint16_t guest_port, int error)
{
	std::fprintf(stderr,
		"Darwin user network: %s forward %u to %u refused (errno %d)\n",
		protocol == UML_PORT_FORWARD_TCP ? "TCP" : "UDP",
		static_cast<unsigned>(host_port), static_cast<unsigned>(guest_port), error);
}

} // namespace

void SlirpProvider::register_forward_listener(slirp_os_socket descriptor) noexcept
{
	if (registering_listener_ == nullptr)
		return;
	if (registering_listener_->protocol == UML_PORT_FORWARD_TCP &&
	    tcp_state(descriptor) != tcp_listen_state)
		return;
	registering_listener_->descriptor = descriptor;
}

int SlirpProvider::install_forward(Listener listener, uint64_t request_id) noexcept
{
	int error = 0;
#if UML_SLIRP_TESTING
	if (listener.owner != 0 && before_app_bind_for_testing_)
		error = before_app_bind_for_testing_(
			listener.protocol, listener.host_port, listener.guest_port,
			listener.host.s_addr == htonl(INADDR_ANY));
#endif
	if (error == 0 && listener.owner != 0 && listener.protocol == UML_PORT_FORWARD_TCP)
		error = probe_tcp(listener.host, listener.host_port);
	if (error == 0 && listener.owner != 0 && !can_bind_forward(request_id))
		return ECANCELED;
	if (error == 0) {
#if UML_SLIRP_TESTING
		if (worker_.joinable())
			forwards_installed_while_running_for_testing_.fetch_add(
				1, std::memory_order_relaxed);
#endif
		registering_listener_ = &listener;
		errno = 0;
		const int added = slirp_add_hostfwd(slirp_.get(),
			listener.protocol == UML_PORT_FORWARD_UDP,
			listener.host, listener.host_port, listener.guest, listener.guest_port);
		error = added == 0 ? 0 : (errno != 0 ? errno : EIO);
		registering_listener_ = nullptr;
		if (error == 0 && listener.descriptor < 0) {
			(void)slirp_remove_hostfwd(slirp_.get(),
				listener.protocol == UML_PORT_FORWARD_UDP,
				listener.host, listener.host_port);
			error = EIO;
		}
	}
	if (error != 0) {
		log_bind(listener.protocol, listener.host_port, listener.guest_port, error);
		return error;
	}
	listeners_.push_back(listener);
#if UML_SLIRP_TESTING
	if (listener.owner != 0 && app_bind_hook_for_testing_)
		app_bind_hook_for_testing_();
#endif
	return 0;
}

int SlirpProvider::commit_udp_forward(const Listener &listener) noexcept
{
	if (listener.protocol == UML_PORT_FORWARD_UDP &&
	    slirp_commit_udp_hostfwd(slirp_.get(), listener.host, listener.host_port) != 0) {
		const int error = errno == 0 ? EIO : errno;
		log_bind(listener.protocol, listener.host_port, listener.guest_port, error);
		return error;
	}
	return 0;
}

void SlirpProvider::commit_app_udp_forward(uml_port_forward_state &state,
	bool provisional_only) noexcept
{
	if (!state.listening || (state.forward.protocols & UML_PORT_FORWARD_UDP) == 0)
		return;
	const auto udp = std::ranges::find_if(listeners_, [&](const Listener &listener) {
		return listener.owner == state.forward.id &&
			listener.protocol == UML_PORT_FORWARD_UDP &&
			(!provisional_only || listener.provisional);
	});
	if (udp == listeners_.end())
		return;
	if (const int error = commit_udp_forward(*udp); error != 0) {
		state.error = error;
		state.failed_protocol = UML_PORT_FORWARD_UDP;
		state.listening = 0;
	}
}

void SlirpProvider::install_environment_forwards() noexcept
{
	for (const auto &forward : forwards_) {
		Listener listener{};
		if (::inet_pton(AF_INET, forward.host_address.c_str(), &listener.host) != 1 ||
		    ::inet_pton(AF_INET, forward.guest_address.c_str(), &listener.guest) != 1)
			continue;
		listener.host_port = forward.host_port;
		listener.guest_port = forward.guest_port;
		listener.protocol = forward.udp ? UML_PORT_FORWARD_UDP : UML_PORT_FORWARD_TCP;
		if (std::ranges::any_of(listeners_, [&](const Listener &active) {
			    return active.owner == 0 && active.host.s_addr == listener.host.s_addr &&
				    active.host_port == listener.host_port &&
				    active.protocol == listener.protocol;
		    }))
			continue;
		if (install_forward(listener) == 0 && commit_udp_forward(listeners_.back()) != 0)
			remove_forward(listeners_.size() - 1);
	}
}

void SlirpProvider::remove_forward(std::size_t index) noexcept
{
	const auto listener = listeners_[index];
	(void)slirp_remove_hostfwd(slirp_.get(),
		listener.protocol == UML_PORT_FORWARD_UDP, listener.host, listener.host_port);
	listeners_.erase(listeners_.begin() + static_cast<std::ptrdiff_t>(index));
}

void SlirpProvider::remove_app_listeners(uint64_t owner) noexcept
{
	for (std::size_t index = listeners_.size(); index != 0; --index) {
		if (listeners_[index - 1].owner == owner)
			remove_forward(index - 1);
	}
}

bool SlirpProvider::app_listener(slirp_os_socket descriptor) const noexcept
{
	return std::ranges::any_of(listeners_, [=](const Listener &listener) {
		return listener.owner != 0 && listener.descriptor == descriptor;
	});
}

int SlirpProvider::validate_forward_change(const ForwardRequest &request) const
{
	const auto &before = request.before;
	const auto &after = request.after;
	if ((before.id == 0 && after.id == 0) ||
	    (before.id != 0 && after.id != 0 && before.id != after.id) ||
	    (after.id != 0 && !valid_forward(after)))
		return -EINVAL;
	if (before.id != 0) {
		const auto saved = find_record(app_forwards_, before.id);
		if (saved == app_forwards_.end() ||
		    !equal_forward(saved->state.forward, before) ||
		    (request.expected_revision != 0 &&
		     request.expected_revision != saved->revision))
			return -ESTALE;
	}
	if (after.id == 0)
		return 0;
	if (before.id == 0 && find_record(app_forwards_, 0) == app_forwards_.end())
		return -ENOSPC;
	for (const auto &record : app_forwards_) {
		const auto &other = record.state.forward;
		if (other.id == 0 || other.id == before.id)
			continue;
		if (other.id == after.id)
			return -EEXIST;
		if ((other.protocols & after.protocols) == 0)
			continue;
		if (other.host_port == after.host_port ||
		    ((other.protocols & after.protocols & UML_PORT_FORWARD_UDP) != 0 &&
		     other.guest_port == after.guest_port))
			return -EADDRINUSE;
	}
	return 0;
}

void SlirpProvider::commit_forward_change(const ForwardRequest &request,
	uml_port_forward_state detail, bool needs_bind) noexcept
{
	auto slot = find_record(app_forwards_, request.before.id);
	detail.forward = request.after;
	*slot = {detail, ++next_forward_revision_, needs_bind};
}

int SlirpProvider::submit_forward_request(ForwardRequest request,
	uml_port_forward_state *detail)
{
	std::unique_lock lock{forward_mutex_};
	if (request.kind == ForwardRequest::Kind::change) {
		if (const int error = validate_forward_change(request); error != 0)
			return error;
		const auto &before = request.before;
		const auto &after = request.after;
		const bool revoke = before.id != 0 && (after.id == 0 ||
			(before.enabled && !after.enabled) || (before.external && !after.external));
		if (revoke || !forward_running_ || !forward_gate_ || !forward_master_enabled_) {
			/* A narrowing commits before the worker can run. The replacement
			 * has not been confirmed, so its status is an ordinary error until
			 * the worker attempts the loopback bind. */
			uml_port_forward_state state{.forward = after};
			const bool needs_bind = revoke && after.enabled && forward_running_ &&
				forward_gate_ && forward_master_enabled_;
			if (needs_bind)
				state.error = EAGAIN;
			commit_forward_change(request, state, needs_bind);
			if (detail != nullptr)
				*detail = state;
			if (forward_running_)
				wake();
			return 0;
		}
		if (before.id != 0)
			request.expected_revision = find_record(app_forwards_, before.id)->revision;
	} else if (request.kind == ForwardRequest::Kind::enable &&
		   (!request.enable || !forward_running_ || !forward_gate_)) {
		++master_revision_;
		if (!request.enable) {
			for (auto &record : app_forwards_) {
				record.revision = ++next_forward_revision_;
				record.state.error = 0;
				record.state.failed_protocol = 0;
				record.state.listening = 0;
				record.needs_bind = false;
			}
		}
		forward_master_enabled_ = request.enable;
		if (forward_running_)
			wake();
		return 0;
	} else if (!forward_running_) {
		return 0;
	}
	request.expected_master_revision = master_revision_;
	request.expected_gate_revision = closed_gate_revision_;
	const auto id = ++next_forward_request_;
	forward_requests_.emplace(id, request);
#if UML_SLIRP_TESTING
	forward_condition_.notify_all();
#endif
	wake();
	const auto settled = [&] { return forward_requests_.at(id).settled; };
	if (!forward_condition_.wait_for(lock, request_wait, settled)) {
		forward_requests_.at(id).cancelled = true;
		wake();
		if (!forward_condition_.wait_for(lock, request_wait, settled)) {
			forward_requests_.at(id).abandoned = true;
			return -ETIMEDOUT;
		}
	}
	const auto &outcome = forward_requests_.at(id);
	const int result = outcome.result;
	if (detail != nullptr)
		*detail = outcome.detail;
	forward_requests_.erase(id);
	return result;
}

int SlirpProvider::change_port_forward(const uml_port_forward *before,
	const uml_port_forward *after, uml_port_forward_state *detail)
{
	ForwardRequest request;
	if (before != nullptr)
		request.before = *before;
	if (after != nullptr)
		request.after = *after;
	return submit_forward_request(request, detail);
}

int SlirpProvider::enable_port_forwards(bool enabled)
{
	ForwardRequest request;
	request.kind = ForwardRequest::Kind::enable;
	request.enable = enabled;
	return submit_forward_request(request, nullptr);
}

int SlirpProvider::set_port_forward_gate(bool open, bool keep_connections)
{
	return wait_port_forward_gate(begin_port_forward_gate(open, keep_connections));
}

uint64_t SlirpProvider::begin_port_forward_gate(bool open, bool keep_connections)
{
	std::lock_guard lock{forward_mutex_};
	const bool changed = forward_gate_ != open;
	forward_gate_ = open;
	forward_gate_pending_ |= changed || open;
	if (!forward_running_)
		return 0;
	wake();
	if (open)
		return 0;
	end_flows_at_gate_close_ |= !keep_connections;
	return ++closed_gate_revision_;
}

int SlirpProvider::wait_port_forward_gate(uint64_t revision)
{
	if (revision == 0)
		return 0;
	std::unique_lock lock{forward_mutex_};
	return forward_condition_.wait_for(lock, request_wait, [&] {
		return confirmed_gate_revision_ >= revision || !forward_running_;
	}) ? 0 : -ETIMEDOUT;
}

int SlirpProvider::check_port_forwards()
{
	ForwardRequest request;
	request.kind = ForwardRequest::Kind::check;
	return submit_forward_request(request, nullptr);
}

int SlirpProvider::port_forward_states(std::span<uml_port_forward_state> states,
	int *master_enabled)
{
	std::lock_guard lock{forward_mutex_};
	if (master_enabled != nullptr)
		*master_enabled = forward_master_enabled_ ? 1 : 0;
	std::size_t count = 0;
	for (const auto &record : app_forwards_) {
		if (record.state.forward.id == 0)
			continue;
		if (count < states.size()) {
			states[count] = record.state;
			if (!forward_gate_ || !forward_master_enabled_)
				states[count].listening = 0;
		}
		++count;
	}
	return static_cast<int>(count);
}

void SlirpProvider::finish_forward_requests() noexcept
{
	std::lock_guard lock{forward_mutex_};
	forward_running_ = false;
	for (auto &record : app_forwards_)
		record.state.listening = 0;
	for (auto it = forward_requests_.begin(); it != forward_requests_.end();) {
		auto &request = it->second;
		if (request.abandoned) {
			it = forward_requests_.erase(it);
			continue;
		}
		if (!request.settled) {
			request.cancelled = true;
			request.settled = true;
			request.result = -ECANCELED;
		}
		++it;
	}
	forward_condition_.notify_all();
}

void SlirpProvider::remember_forward(const uml_port_forward &forward) noexcept
{
	auto slot = find_record(flow_owners_, forward.id);
	if (slot == flow_owners_.end())
		slot = find_record(flow_owners_, 0);
	*slot = *find_record(app_forwards_, forward.id);
}

void SlirpProvider::end_forward_flows(uint64_t owner) noexcept
{
	const auto remembered = find_record(flow_owners_, owner);
	if (remembered == flow_owners_.end())
		return;
	const auto &forward = remembered->state.forward;
	if ((forward.protocols & UML_PORT_FORWARD_TCP) != 0)
		(void)slirp_reset_hostfwd_tcp_flows(slirp_.get(), forward.host_port);
	*remembered = {};
}

void SlirpProvider::reconcile_forward_revocations() noexcept
{
	for (const auto &owner : flow_owners_) {
		const auto id = owner.state.forward.id;
		if (id == 0)
			continue;
		const auto saved = find_record(app_forwards_, id);
		if (forward_master_enabled_ && saved != app_forwards_.end() &&
		    owner.revision == saved->revision && !end_flows_at_gate_close_)
			continue;
		remove_app_listeners(id);
		end_forward_flows(id);
	}
	if (closed_gate_revision_ == confirmed_gate_revision_)
		return;
	for (std::size_t index = listeners_.size(); index != 0; --index) {
		if (listeners_[index - 1].owner != 0)
			remove_forward(index - 1);
	}
	for (auto &record : app_forwards_)
		record.state.listening = 0;
	end_flows_at_gate_close_ = false;
	confirmed_gate_revision_ = closed_gate_revision_;
	forward_condition_.notify_all();
}

bool SlirpProvider::can_bind_forward(uint64_t request_id) noexcept
{
	std::lock_guard lock{forward_mutex_};
	if (!forward_running_ || !forward_gate_ ||
	    confirmed_gate_revision_ != closed_gate_revision_)
		return false;
	if (request_id == 0)
		return forward_master_enabled_;
	const auto it = forward_requests_.find(request_id);
	if (it == forward_requests_.end() || it->second.cancelled ||
	    it->second.expected_master_revision != master_revision_ ||
	    it->second.expected_gate_revision != closed_gate_revision_)
		return false;
	return it->second.kind == ForwardRequest::Kind::enable ||
		(forward_master_enabled_ && validate_forward_change(it->second) == 0);
}

uml_port_forward_state SlirpProvider::bind_forward(const uml_port_forward &forward,
	uint64_t request_id, uint8_t mask, bool provisional) noexcept
{
	uml_port_forward_state result{.forward = forward};
	if (!forward.enabled)
		return result;
	if (mask == 0)
		mask = forward.protocols;
	for (const auto protocol : protocols) {
		if ((mask & protocol) == 0)
			continue;
		result.failed_protocol = protocol;
		if (!can_bind_forward(request_id)) {
			result.error = ECANCELED;
			return result;
		}
		const bool udp = protocol == UML_PORT_FORWARD_UDP;
		if (std::ranges::any_of(forwards_, [&](const HostForward &entry) {
			    return entry.udp == udp &&
				    (entry.host_port == forward.host_port ||
				     (udp && entry.guest_port == forward.guest_port));
		    })) {
			result.error = EADDRINUSE;
			log_bind(protocol, forward.host_port, forward.guest_port, result.error);
			return result;
		}
		Listener listener{
			.owner = forward.id,
			.host = {htonl(forward.external ? INADDR_ANY : INADDR_LOOPBACK)},
			.host_port = forward.host_port,
			.guest_port = forward.guest_port,
			.protocol = protocol,
			.provisional = provisional,
		};
		(void)::inet_pton(AF_INET, guest_address, &listener.guest);
		result.error = install_forward(listener, request_id);
		if (result.error != 0)
			return result;
	}
	result.failed_protocol = 0;
	result.listening = 1;
	return result;
}

void SlirpProvider::run_forward_change(uint64_t id, const ForwardRequest &request) noexcept
{
	const auto &before = request.before;
	const auto &after = request.after;
	uint8_t collisions = 0;
	for (const auto &listener : listeners_) {
		if (listener.owner == before.id && before.id != 0 &&
		    listener.host_port == after.host_port)
			collisions |= listener.protocol & after.protocols;
	}
	const auto separate = static_cast<uint8_t>(after.protocols & ~collisions);
	uml_port_forward_state result{.forward = after};
	if (separate != 0)
		result = bind_forward(after, id, separate, true);
	bool old_removed = false;
	bool old_was_listening = false;
	if (result.error == 0 && can_bind_forward(id)) {
		std::lock_guard lock{forward_mutex_};
		const auto active = forward_requests_.find(id);
		if (active != forward_requests_.end() && !active->second.cancelled &&
		    forward_gate_ && forward_master_enabled_ &&
		    request.expected_gate_revision == closed_gate_revision_ &&
		    request.expected_master_revision == master_revision_ &&
		    validate_forward_change(request) == 0) {
			for (std::size_t index = listeners_.size(); index != 0; --index) {
				const auto &listener = listeners_[index - 1];
				if (listener.owner == before.id && before.id != 0 && !listener.provisional) {
					old_was_listening = true;
					remove_forward(index - 1);
				}
			}
			if (before.id != 0)
				end_forward_flows(before.id);
			if (before.id != 0)
				find_record(app_forwards_, before.id)->state.listening = 0;
			old_removed = true;
		}
	}
	if (result.error == 0 && !old_removed)
		result.error = ECANCELED;
	if (result.error == 0 && collisions != 0)
		result = bind_forward(after, id, collisions, true);

	const bool enabling = before.id != 0 && !before.enabled && after.enabled;
	const bool bind_refused = result.error != 0 && result.error != ECANCELED;
	if (result.error != 0) {
		for (std::size_t index = listeners_.size(); index != 0; --index) {
			if (listeners_[index - 1].provisional)
				remove_forward(index - 1);
		}
	}
	bool committed = false;
	{
		std::lock_guard lock{forward_mutex_};
		const auto pending = forward_requests_.find(id);
		if (pending != forward_requests_.end() && !pending->second.cancelled &&
		    forward_running_ && forward_gate_ &&
		    forward_master_enabled_ && request.expected_master_revision == master_revision_ &&
		    request.expected_gate_revision == closed_gate_revision_ &&
		    validate_forward_change(request) == 0) {
			if (result.error == 0)
				commit_app_udp_forward(result, true);
			if (result.error == 0 || (enabling && bind_refused)) {
				commit_forward_change(request, result);
				committed = true;
				if (result.listening)
					remember_forward(after);
				pending->second.settled = true;
				pending->second.detail = result;
				forward_condition_.notify_all();
			}
		}
	}
	if (committed && result.error == 0) {
		for (auto &listener : listeners_)
			listener.provisional = false;
		return;
	}
	for (std::size_t index = listeners_.size(); index != 0; --index) {
		if (listeners_[index - 1].provisional)
			remove_forward(index - 1);
	}
	if (committed)
		return;
	if (old_was_listening) {
		/* The saved record is still the old one. A concurrent revocation
		 * wins before any retry or poll can use it. */
		bind_saved_forwards(true, before.id, false);
	}
	std::lock_guard lock{forward_mutex_};
	const auto queued = forward_requests_.find(id);
	if (queued == forward_requests_.end() || queued->second.settled)
		return;
	queued->second.detail = result;
	queued->second.result = queued->second.cancelled || result.error == 0 ?
		-ECANCELED : -result.error;
	queued->second.settled = true;
	forward_condition_.notify_all();
}

void SlirpProvider::bind_saved_forwards(bool retry_failed, uint64_t owner,
	bool commit_udp) noexcept
{
	for (std::size_t index = 0; index < app_forwards_.size(); ++index) {
		ForwardRecord snapshot;
		{
			std::lock_guard lock{forward_mutex_};
			if (!forward_gate_ || !forward_master_enabled_)
				return;
			snapshot = app_forwards_[index];
		}
		const auto &forward = snapshot.state.forward;
		if (forward.id == 0 || (owner != 0 && forward.id != owner) ||
		    !forward.enabled || snapshot.state.listening ||
		    (!retry_failed && !snapshot.needs_bind))
			continue;
		auto result = bind_forward(forward);
		std::lock_guard lock{forward_mutex_};
		auto &saved = app_forwards_[index];
		if (saved.revision != snapshot.revision || !forward_gate_ ||
		    !forward_running_ || !forward_master_enabled_ ||
		    confirmed_gate_revision_ != closed_gate_revision_) {
			remove_app_listeners(forward.id);
			continue;
		}
		if (commit_udp)
			commit_app_udp_forward(result, false);
		saved.state = result;
		saved.needs_bind = false;
		if (result.listening)
			remember_forward(forward);
		else
			remove_app_listeners(forward.id);
	}
}

void SlirpProvider::run_forward_enable(uint64_t id, const ForwardRequest &request) noexcept
{
	decltype(app_forwards_) snapshots;
	{
		std::lock_guard lock{forward_mutex_};
		snapshots = app_forwards_;
	}
	for (auto &record : snapshots) {
		const auto forward = record.state.forward;
		if (!forward.enabled || record.state.listening) {
			record = {};
			continue;
		}
		record.state = bind_forward(forward, id, forward.protocols, true);
	}
	std::lock_guard lock{forward_mutex_};
	const auto pending = forward_requests_.find(id);
	const bool apply = pending != forward_requests_.end() &&
		!pending->second.cancelled && forward_running_ && forward_gate_ &&
		request.expected_gate_revision == closed_gate_revision_ &&
		request.expected_master_revision == master_revision_;
	if (apply) {
		forward_master_enabled_ = true;
		++master_revision_;
	}
	for (std::size_t index = 0; index < snapshots.size(); ++index) {
		auto &attempt = snapshots[index];
		auto &saved = app_forwards_[index];
		const auto owner = attempt.state.forward.id;
		if (apply && saved.revision != attempt.revision &&
		    saved.state.forward.enabled && !saved.state.listening)
			saved.needs_bind = true;
		if (owner == 0)
			continue;
		const bool current = apply && saved.revision == attempt.revision;
		if (current)
			commit_app_udp_forward(attempt.state, true);
		for (std::size_t pos = listeners_.size(); pos != 0; --pos) {
			auto &listener = listeners_[pos - 1];
			if (!listener.provisional || listener.owner != owner)
				continue;
			if (!current || attempt.state.error != 0)
				remove_forward(pos - 1);
			else
				listener.provisional = false;
		}
		if (!current)
			continue;
		saved.state = attempt.state;
		saved.needs_bind = false;
		if (saved.state.listening)
			remember_forward(saved.state.forward);
	}
	if (pending != forward_requests_.end() && !pending->second.settled) {
		pending->second.result = apply ? 0 : -ECANCELED;
		pending->second.settled = true;
		forward_condition_.notify_all();
	}
}

void SlirpProvider::process_forward_requests() noexcept
{
	bool retry = false;
	{
		std::lock_guard lock{forward_mutex_};
		reconcile_forward_revocations();
		retry = std::exchange(forward_gate_pending_, false);
	}
	bind_saved_forwards(retry);
	for (;;) {
		uint64_t id = 0;
		ForwardRequest request;
		{
			std::lock_guard lock{forward_mutex_};
			reconcile_forward_revocations();
			std::erase_if(forward_requests_, [](const auto &entry) {
				return entry.second.abandoned;
			});
			auto next = std::ranges::find_if(forward_requests_, [](const auto &entry) {
				return !entry.second.settled;
			});
			if (next == forward_requests_.end())
				return;
			auto &pending = next->second;
			if (pending.cancelled || !forward_running_) {
				pending.result = -ECANCELED;
				pending.settled = true;
				forward_condition_.notify_all();
				continue;
			}
			id = next->first;
			request = pending;
			if (request.kind == ForwardRequest::Kind::change &&
				   (!forward_gate_ || !forward_master_enabled_)) {
				pending.result = validate_forward_change(request);
				if (pending.result == 0)
					commit_forward_change(request, {.forward = request.after});
				pending.settled = true;
				forward_condition_.notify_all();
				continue;
			}
		}
		if (request.kind == ForwardRequest::Kind::change) {
			run_forward_change(id, request);
		} else if (request.kind == ForwardRequest::Kind::enable) {
			run_forward_enable(id, request);
		} else {
			check_forward_sockets();
			std::lock_guard lock{forward_mutex_};
			const auto pending = forward_requests_.find(id);
			if (pending != forward_requests_.end()) {
				pending->second.result = pending->second.cancelled ? -ECANCELED : 0;
				pending->second.settled = true;
				forward_condition_.notify_all();
			}
		}
	}
}

void SlirpProvider::retire_poll_failures(PollState &state) noexcept
{
	for (auto &descriptor : state.descriptors) {
		if ((descriptor.revents & (POLLNVAL | POLLERR)) == 0)
			continue;
		const auto found = std::ranges::find_if(listeners_, [&](const Listener &entry) {
			return entry.descriptor == descriptor.fd;
		});
		if (found == listeners_.end())
			continue;
		descriptor.revents = 0;
		const auto failed = *found;
		std::fprintf(stderr, "Darwin user network: retired host forward (poll error)\n");
		if (failed.owner == 0) {
			remove_forward(static_cast<std::size_t>(found - listeners_.begin()));
			continue;
		}
		auto saved = find_record(app_forwards_, failed.owner);
		if (saved != app_forwards_.end()) {
			saved->state.error = EIO;
			saved->state.failed_protocol = failed.protocol;
			saved->state.listening = 0;
		}
		/* Zero the other half's poll result as well. */
		for (auto &slot : state.descriptors) {
			if (std::ranges::any_of(listeners_, [&](const Listener &entry) {
				    return entry.owner == failed.owner && entry.descriptor == slot.fd;
			    }))
				slot.revents = 0;
		}
		remove_app_listeners(failed.owner);
	}
}

bool SlirpProvider::accepted_socket_failed(slirp_os_socket descriptor, void *opaque) noexcept
{
#if !UML_SLIRP_TESTING
	(void)opaque;
#endif
	int error = 0;
	socklen_t size = sizeof(error);
	const bool socket_error = ::getsockopt(descriptor, SOL_SOCKET, SO_ERROR, &error, &size) < 0 ||
		error != 0;
	const auto state = socket_error ? -1 : tcp_state(descriptor);
	if (state <= 0) {
#if UML_SLIRP_TESTING
		static_cast<SlirpProvider *>(opaque)->failed_accepted_checks_for_testing_
			.fetch_add(1, std::memory_order_release);
#endif
		std::fprintf(stderr, "Darwin user network: ending host-forward connection (%s)\n",
			socket_error ? "SO_ERROR" : "TCP_CONNECTION_INFO");
		return true;
	}
	return false;
}

void SlirpProvider::check_forward_sockets() noexcept
{
	{
		std::lock_guard lock{forward_mutex_};
		reconcile_forward_revocations();
		for (std::size_t index = listeners_.size(); index != 0; --index) {
			if (index > listeners_.size())
				continue;
			const auto listener = listeners_[index - 1];
			sockaddr_in address{};
			socklen_t size = sizeof(address);
			int error = 0;
			socklen_t error_size = sizeof(error);
			const char *failed = nullptr;
			if (::getsockname(listener.descriptor, reinterpret_cast<sockaddr *>(&address),
					&size) < 0 || address.sin_family != AF_INET ||
			    address.sin_addr.s_addr != listener.host.s_addr ||
			    address.sin_port != htons(listener.host_port))
				failed = "getsockname";
			else if (::getsockopt(listener.descriptor, SOL_SOCKET, SO_ERROR,
					 &error, &error_size) < 0 || error != 0)
				failed = "SO_ERROR";
			else if (listener.protocol == UML_PORT_FORWARD_TCP &&
				 tcp_state(listener.descriptor) != tcp_listen_state)
				failed = "TCP_CONNECTION_INFO";
			if (failed == nullptr)
				continue;
			std::fprintf(stderr, "Darwin user network: rebuilding host forward (%s)\n", failed);
			if (listener.owner == 0) {
				remove_forward(index - 1);
			} else {
				auto saved = find_record(app_forwards_, listener.owner);
				saved->state.listening = 0;
				remove_app_listeners(listener.owner);
			}
		}
		for (const auto &forward : forwards_) {
			if (!forward.udp)
				(void)slirp_check_hostfwd_tcp_flows(slirp_.get(), forward.host_port,
					accepted_socket_failed, this);
		}
		for (const auto &owner : flow_owners_) {
			const auto &forward = owner.state.forward;
			if ((forward.protocols & UML_PORT_FORWARD_TCP) != 0)
				(void)slirp_check_hostfwd_tcp_flows(slirp_.get(), forward.host_port,
					accepted_socket_failed, this);
		}
	}
	install_environment_forwards();
	bind_saved_forwards(true);
}

#if UML_SLIRP_TESTING
bool SlirpProvider::wait_for_forward_request_for_testing() noexcept
{
	std::unique_lock lock{forward_mutex_};
	return forward_condition_.wait_for(lock, request_wait, [&] {
		return std::ranges::any_of(forward_requests_, [](const auto &entry) {
			return !entry.second.settled;
		});
	});
}

bool SlirpProvider::replace_accepted_socket_for_testing(uint16_t host_port) noexcept
{
	std::lock_guard lock{transmit_pause_mutex_};
	if (!transmit_pause_reached_for_testing_ || !transmit_pause_requested_for_testing_)
		return false;
	struct Replacement {
		int descriptor;
		bool replaced{};
	};
	const uml::platform::UniqueDescriptor unused{::socket(AF_INET, SOCK_STREAM, 0)};
	if (unused.get() < 0)
		return false;
	Replacement replacement{unused.get()};
	const auto replace_one = [](slirp_os_socket descriptor, void *opaque) {
		auto &change = *static_cast<Replacement *>(opaque);
		if (!change.replaced)
			change.replaced = ::dup2(change.descriptor, descriptor) >= 0;
		return false;
	};
	/* The test has parked the only worker before replacing the socket. */
	(void)slirp_check_hostfwd_tcp_flows(slirp_.get(), host_port, replace_one, &replacement);
	return replacement.replaced;
}

std::optional<in_addr> SlirpProvider::app_bind_address_for_testing(uint64_t owner) noexcept
{
	std::lock_guard lock{transmit_pause_mutex_};
	if (!transmit_pause_reached_for_testing_ || !transmit_pause_requested_for_testing_)
		return std::nullopt;
	const auto listener = std::ranges::find_if(listeners_, [=](const Listener &entry) {
		return entry.owner == owner;
	});
	if (listener == listeners_.end())
		return std::nullopt;
	sockaddr_in address{};
	socklen_t size = sizeof(address);
	if (::getsockname(listener->descriptor, reinterpret_cast<sockaddr *>(&address), &size) != 0 ||
	    address.sin_family != AF_INET)
		return std::nullopt;
	return address.sin_addr;
}

bool SlirpProvider::wait_app_listener_readable_for_testing(
	uint64_t owner, int timeout_ms) noexcept
{
	std::lock_guard lock{transmit_pause_mutex_};
	if (!transmit_pause_reached_for_testing_ || !transmit_pause_requested_for_testing_ ||
	    owner == 0 || timeout_ms < 0)
		return false;
	const auto listener = std::ranges::find_if(listeners_, [=](const Listener &entry) {
		return entry.owner == owner && entry.protocol == UML_PORT_FORWARD_UDP &&
			!entry.provisional;
	});
	if (listener == listeners_.end())
		return false;
	pollfd descriptor{listener->descriptor, POLLIN, 0};
	return ::poll(&descriptor, 1, timeout_ms) == 1 && (descriptor.revents & POLLIN) != 0;
}

bool SlirpProvider::replace_app_listener_for_testing(uint64_t owner, bool close_only) noexcept
{
	std::lock_guard lock{transmit_pause_mutex_};
	if (!transmit_pause_reached_for_testing_ || !transmit_pause_requested_for_testing_)
		return false;
	const auto listener = std::ranges::find_if(listeners_, [=](const Listener &entry) {
		return entry.owner == owner;
	});
	if (listener == listeners_.end())
		return false;
	if (close_only)
		return ::close(listener->descriptor) == 0;
	const auto type = listener->protocol == UML_PORT_FORWARD_TCP ? SOCK_STREAM : SOCK_DGRAM;
	const uml::platform::UniqueDescriptor unused{::socket(AF_INET, type, 0)};
	return unused.get() >= 0 && ::dup2(unused.get(), listener->descriptor) >= 0;
}
#endif

} // namespace uml::network
