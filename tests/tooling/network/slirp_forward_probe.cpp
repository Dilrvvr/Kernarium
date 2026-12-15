/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The host-forward specification is the only user-facing grammar the user
 * network exposes, and a silently misread forward is worse than a refused one:
 * the guest port simply never answers. Pin every accepted form, every default,
 * and the malformed shapes that must be refused, and when a forward may join
 * a SLiRP instance.
 */
#include "provider.hpp"
#include "slirp_tcp_harness.hpp"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace {

int failures;

void expect_rejected(std::string_view specification)
{
	uml::network::HostForward forward{};

	if (!uml::network::parse_host_forward(specification, forward))
		return;
	fprintf(stderr, "accepted malformed forward '%.*s'\n",
		static_cast<int>(specification.size()), specification.data());
	failures++;
}

void expect_parsed(std::string_view specification, bool udp,
		   std::string_view host_address, unsigned int host_port,
		   std::string_view guest_address, unsigned int guest_port)
{
	uml::network::HostForward forward{};

	if (!uml::network::parse_host_forward(specification, forward)) {
		fprintf(stderr, "rejected valid forward '%.*s'\n",
			static_cast<int>(specification.size()),
			specification.data());
		failures++;
		return;
	}
	if (forward.udp == udp && forward.host_address == host_address &&
	    forward.host_port == host_port &&
	    forward.guest_address == guest_address &&
	    forward.guest_port == guest_port)
		return;
	fprintf(stderr,
		"forward '%.*s' parsed as %s %s:%u-%s:%u\n",
		static_cast<int>(specification.size()), specification.data(),
		forward.udp ? "udp" : "tcp", forward.host_address.c_str(),
		static_cast<unsigned int>(forward.host_port),
		forward.guest_address.c_str(),
		static_cast<unsigned int>(forward.guest_port));
	failures++;
}

/* A loopback port nothing listens on, found by letting the host pick one. */
std::uint16_t unused_loopback_port()
{
	const int descriptor = socket(AF_INET, SOCK_STREAM, 0);
	if (descriptor < 0)
		return 0;
	sockaddr_in address{};
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	socklen_t length = sizeof(address);
	std::uint16_t port = 0;
	if (bind(descriptor, reinterpret_cast<const sockaddr *>(&address),
		 sizeof(address)) == 0 &&
	    getsockname(descriptor, reinterpret_cast<sockaddr *>(&address),
			&length) == 0)
		port = ntohs(address.sin_port);
	close(descriptor);
	return port;
}

void expect(bool condition, const char *what)
{
	if (condition)
		return;
	fprintf(stderr, "%s\n", what);
	failures++;
}

/* libslirp takes no lock, and its worker walks the socket lists a forward is
 * linked into (and, when the host port is taken, freed from). Every forward
 * therefore joins an instance before that instance's worker starts, and none
 * joins one that is running. The taken port exercises the path that frees. */
void forwards_join_before_the_worker_runs()
{
	const int taken = socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in address{};
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	socklen_t length = sizeof(address);
	expect(taken >= 0 &&
		       bind(taken, reinterpret_cast<const sockaddr *>(&address),
			    sizeof(address)) == 0 &&
		       listen(taken, 1) == 0 &&
		       getsockname(taken, reinterpret_cast<sockaddr *>(&address),
				   &length) == 0,
	       "could not hold a loopback port");

	uml::network::SlirpProvider provider;
	uml::network::HostForward forward{};
	forward.host_port = unused_loopback_port();
	forward.guest_port = 22;
	expect(forward.host_port != 0, "no free loopback port");
	expect(provider.add_forward(forward) == 0,
	       "a forward registered before open was refused");
	uml::network::HostForward busy{};
	busy.host_port = ntohs(address.sin_port);
	busy.guest_port = 80;
	expect(provider.add_forward(busy) == 0,
	       "a forward on a taken port was refused before open");

	std::array<unsigned char, 6> mac{};
	unsigned int mtu = 0;
	expect(provider.open(mac, mtu) == 0, "the provider did not open");
	expect(provider.forwards_installed_while_running_for_testing() == 0,
	       "a forward was installed while the SLiRP worker ran");
	uml::network::HostForward late{};
	late.host_port = unused_loopback_port();
	late.guest_port = 23;
	expect(provider.add_forward(late) == -EBUSY,
	       "a forward was accepted into a running instance");

	provider.stop();
	expect(provider.add_forward(late) == 0,
	       "a stopped provider refused a forward");
	expect(provider.open(mac, mtu) == 0, "the provider did not reopen");
	expect(provider.forwards_installed_while_running_for_testing() == 0,
	       "a reopen installed a forward while the SLiRP worker ran");
	provider.stop();
	if (taken >= 0)
		close(taken);
}

/* Loopback ports nothing listens on, all distinct: every socket stays bound
 * until all are picked. */
std::vector<std::uint16_t> unused_loopback_ports(std::size_t count)
{
	std::vector<int> descriptors;
	std::vector<std::uint16_t> ports;
	for (std::size_t index = 0; index < count; ++index) {
		const int descriptor = socket(AF_INET, SOCK_STREAM, 0);
		if (descriptor < 0)
			break;
		descriptors.push_back(descriptor);
		sockaddr_in address{};
		address.sin_family = AF_INET;
		address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		socklen_t length = sizeof(address);
		if (bind(descriptor, reinterpret_cast<const sockaddr *>(&address),
			 sizeof(address)) != 0 ||
		    getsockname(descriptor, reinterpret_cast<sockaddr *>(&address),
				&length) != 0)
			break;
		ports.push_back(ntohs(address.sin_port));
	}
	for (const int descriptor : descriptors)
		close(descriptor);
	return ports;
}

/* SLiRP learns about a forwarded connection only when the event loop polls
 * that forward's listener, so every listener has to be in the poll set
 * however many sockets the guest's flows add. The forwards are made the
 * sockets here because a test can hold hundreds of them without a guest.
 * A connection to the first and to the last one registered must each make
 * SLiRP reach for the guest, which puts a frame on the guest side. */
void every_forward_listener_is_polled(bool first)
{
	constexpr std::size_t forwards = 600;
	const auto ports = unused_loopback_ports(forwards);
	expect(ports.size() == forwards, "could not pick enough loopback ports");
	if (ports.size() != forwards)
		return;

	uml::network::SlirpProvider provider;
	for (const auto port : ports) {
		uml::network::HostForward forward{};
		forward.host_port = port;
		forward.guest_port = 7;
		expect(provider.add_forward(forward) == 0,
		       "a forward registered before open was refused");
	}
	std::array<unsigned char, 6> mac{};
	unsigned int mtu = 0;
	if (provider.open(mac, mtu) != 0) {
		expect(false, "the provider did not open with many forwards");
		return;
	}
	pollfd irq{provider.irq_fd(), POLLIN, 0};
	expect(poll(&irq, 1, 200) == 0,
	       "the provider sent a frame before any connection");

	const int client = socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in address{};
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	address.sin_port = htons(first ? ports.front() : ports.back());
	expect(client >= 0 &&
		       connect(client, reinterpret_cast<const sockaddr *>(&address),
			       sizeof(address)) == 0,
	       "could not connect to a forwarded port");
	irq.revents = 0;
	expect(poll(&irq, 1, 5000) == 1 && (irq.revents & POLLIN) != 0,
	       first ? "the first forward's connection never reached SLiRP" :
		       "the last forward's connection never reached SLiRP");
	if (client >= 0)
		close(client);
	provider.stop();
}

enum class Revocation { narrow, off, erase, master_off };

using Provider = uml::network::SlirpProvider;
using uml::platform::UniqueDescriptor;

void open_provider(Provider &provider)
{
	std::array<unsigned char, 6> mac{};
	unsigned int mtu = 0;
	expect(provider.open(mac, mtu) == 0, "forward provider did not open");
}

sockaddr_in local_address(uint16_t port, uint32_t interface = INADDR_LOOPBACK)
{
	sockaddr_in address{};
	address.sin_len = sizeof(address);
	address.sin_family = AF_INET;
	address.sin_port = htons(port);
	address.sin_addr.s_addr = htonl(interface);
	return address;
}

uint16_t unused_udp_port()
{
	const UniqueDescriptor socket_fd{socket(AF_INET, SOCK_DGRAM, 0)};
	auto address = local_address(0, INADDR_ANY);
	socklen_t length = sizeof(address);
	if (socket_fd.get() < 0 ||
	    bind(socket_fd.get(), reinterpret_cast<sockaddr *>(&address), length) != 0 ||
	    getsockname(socket_fd.get(), reinterpret_cast<sockaddr *>(&address), &length) != 0)
		return 0;
	return ntohs(address.sin_port);
}

void send_udp(int socket_fd, uint16_t port,
	      std::array<char, 4> message = {'S', 'L', 'I', 'R'},
	      uint32_t interface = INADDR_LOOPBACK)
{
	const auto address = local_address(port, interface);
	expect(sendto(socket_fd, message.data(), message.size(), 0,
		   reinterpret_cast<const sockaddr *>(&address), sizeof(address)) ==
	           static_cast<ssize_t>(message.size()), "could not send UDP control bytes");
}

bool has_guest_frame(Provider &provider, int milliseconds)
{
	pollfd descriptor{provider.irq_fd(), POLLIN, 0};
	return poll(&descriptor, 1, milliseconds) == 1 && (descriptor.revents & POLLIN) != 0;
}

bool received_udp_bytes(Provider &provider, std::array<char, 4> message,
	std::chrono::milliseconds wait = std::chrono::milliseconds{350})
{
	using Clock = std::chrono::steady_clock;
	const auto deadline = Clock::now() + wait;
	std::array<std::byte, 2048> frame{};
	const auto bytes = std::as_bytes(std::span{message});
	while (Clock::now() < deadline) {
		const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
			deadline - Clock::now()).count();
		if (left <= 0 || !has_guest_frame(provider, static_cast<int>(left)))
			return false;
		const int length = provider.read(frame);
		if (length >= 46 && frame[23] == std::byte{IPPROTO_UDP} &&
		    std::equal(bytes.begin(), bytes.end(), frame.begin() + 42))
			return true;
	}
	return false;
}

void learn_guest_address(Provider &provider)
{
	const std::array<unsigned char, 42> arp{
		0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
		0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 0x08, 0x06,
		0x00, 0x01, 0x08, 0x00, 0x06, 0x04, 0x00, 0x01,
		0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 10, 0, 2, 15,
		0, 0, 0, 0, 0, 0, 10, 0, 2, 2,
	};
	expect(provider.write(std::as_bytes(std::span{arp})) == 0,
	       "could not send guest ARP request");
	expect(has_guest_frame(provider, 2000), "guest ARP request received no answer");
	std::array<std::byte, 2048> frame{};
	expect(provider.read(frame) >= 42, "could not read guest ARP answer");
}

std::optional<slirp_harness::Segment> guest_tcp_segment(
	Provider &provider, uint16_t port, uint8_t flags, size_t payload)
{
	using Clock = std::chrono::steady_clock;
	const auto deadline = Clock::now() + std::chrono::seconds{2};
	std::vector<uint8_t> frame(2048);
	while (Clock::now() < deadline) {
		const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
			deadline - Clock::now()).count();
		if (left <= 0 || !has_guest_frame(provider, static_cast<int>(left)))
			break;
		frame.resize(2048);
		const int length = provider.read(std::as_writable_bytes(std::span{frame}));
		if (length <= 0)
			continue;
		frame.resize(static_cast<size_t>(length));
		const auto segment = slirp_harness::parse_tcp(frame);
		if (segment && segment->destination_port == port &&
		    (segment->flags & flags) == flags && segment->payload == payload)
			return segment;
	}
	return std::nullopt;
}

void check_healthy_connection_through_refusal_and_pause()
{
	using namespace slirp_harness;
	Provider provider;
	provider.set_before_app_bind_for_testing(
		[](uint8_t, uint16_t, uint16_t guest, bool) {
			return guest == 7002 ? EADDRINUSE : 0;
		});
	open_provider(provider);
	expect(provider.set_port_forward_gate(true, true) == 0, "open healthy connection gate");
	const uml_port_forward forward{1, unused_loopback_port(), 7001, UML_PORT_FORWARD_TCP, 1, 0};
	expect(provider.change_port_forward(nullptr, &forward, nullptr) == 0, "install healthy forward");
	learn_guest_address(provider);
	UniqueDescriptor client{socket(AF_INET, SOCK_STREAM, 0)};
	const auto address = local_address(forward.host_port);
	expect(connect(client.get(), reinterpret_cast<const sockaddr *>(&address), sizeof(address)) == 0,
	       "could not open the healthy host connection");
	const auto syn = guest_tcp_segment(provider, forward.guest_port, tcp_syn, 0);
	expect(syn.has_value(), "guest received no SYN");
	if (!syn)
		return;
	uint32_t seq = 1024;
	const auto write = [&](uint32_t ack, uint8_t flags, size_t count) {
		const auto frame = tcp_frame(syn->destination, syn->source, forward.guest_port,
			syn->source_port, seq, ack, flags, 65535, count);
		expect(provider.write(std::as_bytes(std::span{frame})) == 0, "guest TCP write failed");
	};
	write(syn->seq + 1, tcp_syn | tcp_ack, 0);
	++seq;
	const auto exchange = [&] {
		constexpr std::array expected{'a', 'b', 'c', 'd'};
		expect(send(client.get(), expected.data(), expected.size(), MSG_NOSIGNAL) ==
		       static_cast<ssize_t>(expected.size()), "host sent no echo bytes");
		const auto segment = guest_tcp_segment(provider, forward.guest_port, tcp_ack, expected.size());
		if (!segment)
			return false;
		write(segment->seq + expected.size(), tcp_psh | tcp_ack, expected.size());
		seq += expected.size();
		pollfd host{client.get(), POLLIN, 0};
		std::array<char, expected.size()> reply{};
		return poll(&host, 1, 2000) == 1 &&
		       recv(client.get(), reply.data(), reply.size(), MSG_WAITALL | MSG_DONTWAIT) ==
		           static_cast<ssize_t>(reply.size()) && reply == expected;
	};
	expect(exchange(), "initial host-forward TCP echo failed");
	const auto installs = provider.forwards_installed_while_running_for_testing();
	const auto registrations = provider.internet_sockets_for_testing();
	expect(provider.check_port_forwards() == 0 &&
	       provider.forwards_installed_while_running_for_testing() == installs &&
	       provider.internet_sockets_for_testing() == registrations && exchange(),
	       "a healthy check changed sockets or interrupted the original TCP echo");
	auto moved = forward;
	moved.host_port = unused_loopback_port();
	moved.guest_port = 7002;
	expect(provider.change_port_forward(&forward, &moved, nullptr) == -EADDRINUSE &&
	       provider.forwards_installed_while_running_for_testing() == installs && exchange(),
	       "a step-one refusal interrupted the old forward's connection");
	expect(provider.set_port_forward_gate(false, true) == 0 &&
	       provider.set_port_forward_gate(true, true) == 0 &&
	       provider.check_port_forwards() == 0 && exchange(),
	       "a pause and checked resume interrupted the original TCP echo");

	const auto resumed_installs = provider.forwards_installed_while_running_for_testing();
	const linger reset{1, 0};
	expect(setsockopt(client.get(), SOL_SOCKET, SO_LINGER, &reset, sizeof(reset)) == 0,
	       "could not prepare client reset");
	client.reset();
	expect(guest_tcp_segment(provider, forward.guest_port, tcp_rst, 0).has_value(),
	       "client reset did not reach the guest");
	const UniqueDescriptor next{socket(AF_INET, SOCK_STREAM, 0)};
	expect(provider.check_port_forwards() == 0 &&
	       provider.forwards_installed_while_running_for_testing() == resumed_installs &&
	       connect(next.get(), reinterpret_cast<const sockaddr *>(&address), sizeof(address)) == 0,
	       "client reset retired or rebuilt a healthy listener");
	std::puts("Forward healthy TCP row exercised: checked, refused edit, paused, resumed, reset");
}

void check_narrowed_udp_listener(Provider &provider, int client, uint16_t port)
{
	constexpr std::array loopback_message{'L', 'O', 'C', '+'};
	send_udp(client, port, loopback_message);
	expect(received_udp_bytes(provider, loopback_message, std::chrono::seconds{2}),
	       "narrow: replacement listener did not deliver loopback bytes");

	ifaddrs *interfaces = nullptr;
	if (getifaddrs(&interfaces) != 0) {
		expect(false, "narrow: could not read local interfaces");
		return;
	}
	std::optional<uint32_t> address;
	for (const auto *entry = interfaces; entry != nullptr; entry = entry->ifa_next) {
		if (entry->ifa_addr && entry->ifa_addr->sa_family == AF_INET &&
		    (entry->ifa_flags & (IFF_UP | IFF_LOOPBACK)) == IFF_UP) {
			const auto *ipv4 = reinterpret_cast<const sockaddr_in *>(entry->ifa_addr);
			address = ntohl(ipv4->sin_addr.s_addr);
			break;
		}
	}
	freeifaddrs(interfaces);
	if (!address) {
		std::fputs("SKIP narrow address check: no local non-loopback IPv4 address\n", stderr);
		return;
	}
	constexpr std::array external_message{'L', 'A', 'N', '-'};
	send_udp(client, port, external_message, *address);
	expect(!received_udp_bytes(provider, external_message),
	       "narrow: bytes sent to a local non-loopback address reached the guest");
}

/* The positive control proves that the queued host datagram generates a
 * guest UDP frame after the guest's ARP request learned its address. */
void revoke_before_poll_dispatch(Revocation kind, const char *label)
{
	Provider provider;
	open_provider(provider);
	expect(provider.set_port_forward_gate(true, true) == 0, "open app gate");
	const uint16_t port = unused_udp_port();
	expect(port != 0, "could not choose an app UDP port");
	const uml_port_forward initial{1, port, 7001, UML_PORT_FORWARD_UDP, 1, 1};
	uml_port_forward_state result{};
	expect(provider.change_port_forward(nullptr, &initial, &result) == 0 &&
	       result.listening, "app UDP forward did not bind");
	learn_guest_address(provider);
	const UniqueDescriptor client{socket(AF_INET, SOCK_DGRAM, 0)};
	send_udp(client.get(), port);
	expect(has_guest_frame(provider, 2000), "positive control did not reach the guest");
	std::array<std::byte, 2048> frame{};
	const auto received = provider.read(frame);
	expect(received >= 46 && frame[23] == std::byte{IPPROTO_UDP} &&
	       frame[42] == std::byte{'S'}, "guest did not receive control datagram bytes");

	provider.pause_transmit_for_testing();
	if (!provider.wait_for_transmit_pause_for_testing()) {
		expect(false, "worker did not reach its hold");
		provider.resume_transmit_for_testing();
		return;
	}
	auto desired = initial;
	if (kind == Revocation::narrow)
		desired.external = 0;
	if (kind == Revocation::off)
		desired.enabled = 0;
	const int status = kind == Revocation::master_off ?
		provider.enable_port_forwards(false) :
		provider.change_port_forward(&initial,
			kind == Revocation::erase ? nullptr : &desired, &result);
	expect(status == 0, "held worker prevented revocation from committing");
	std::array<uml_port_forward_state, 1> snapshot{};
	int master = 0;
	const int saved = provider.port_forward_states(snapshot, &master);
	expect(saved == (kind == Revocation::erase ? 0 : 1),
	       "saved list did not show revocation at return");
	expect(master == (kind == Revocation::master_off ? 0 : 1),
	       "saved master switch did not show revocation at return");
	if (saved == 1)
		expect(snapshot[0].forward.enabled == desired.enabled &&
		       snapshot[0].forward.external == desired.external && !snapshot[0].listening,
		       "saved forward retained its old exposure");
	constexpr std::array<char, 4> stalled_message{'R', 'V', 'O', 'K'};
	send_udp(client.get(), port, stalled_message);
	/* macOS can deliver loopback UDP after sendto returns. Wait for the old
	 * socket to receive the datagram before the worker can replace it. */
	const bool queued = provider.wait_app_listener_readable_for_testing(initial.id, 1000);
	expect(queued, "revocation datagram did not queue on the old listener");
	provider.resume_transmit_for_testing();
	if (!queued)
		return;
	if (received_udp_bytes(provider, stalled_message)) {
		std::fprintf(stderr, "%s: bytes through revoked listener reached the guest\n", label);
		++failures;
	}
	if (kind == Revocation::narrow)
		check_narrowed_udp_listener(provider, client.get(), port);
	provider.stop();

	Provider relaunched;
	if (saved == 1)
		expect(relaunched.change_port_forward(nullptr, &snapshot[0].forward, nullptr) == 0,
		       "relaunch could not import the saved forward");
	if (master == 0)
		expect(relaunched.enable_port_forwards(false) == 0, "relaunch could not import master off");
	expect(relaunched.set_port_forward_gate(true, true) == 0, "relaunch gate");
	open_provider(relaunched);
	expect(relaunched.check_port_forwards() == 0, "relaunch check");
	relaunched.pause_transmit_for_testing();
	expect(relaunched.wait_for_transmit_pause_for_testing(), "relaunch worker did not reach its hold");
	const auto address = relaunched.app_bind_address_for_testing(initial.id);
	expect(kind == Revocation::narrow ?
		address && address->s_addr == htonl(INADDR_LOOPBACK) : !address,
		"relaunch retained wildcard exposure");
	relaunched.resume_transmit_for_testing();
	std::printf("Forward revocation row exercised: %s\n", label);
}

void a_stalled_request_expires_without_a_saved_entry()
{
	Provider provider;
	open_provider(provider);
	expect(provider.set_port_forward_gate(true, true) == 0, "open expiry gate");
	provider.pause_transmit_for_testing();
	if (!provider.wait_for_transmit_pause_for_testing()) {
		expect(false, "worker did not reach the expiry hold");
		provider.resume_transmit_for_testing();
		return;
	}
	const uml_port_forward desired{1, unused_udp_port(), 7001, UML_PORT_FORWARD_UDP, 1, 0};
	expect(provider.change_port_forward(nullptr, &desired, nullptr) == -ETIMEDOUT,
	       "unanswered ordinary request did not time out");
	expect(provider.port_forward_states({}) == 0, "expired request changed the saved list");
	provider.resume_transmit_for_testing();
	expect(provider.check_port_forwards() == 0, "expiry settlement check");
	expect(provider.port_forward_states({}) == 0, "expired request ran after release");
}

void stop_cancels_the_request_before_the_next_instance()
{
	Provider provider;
	open_provider(provider);
	expect(provider.set_port_forward_gate(true, true) == 0, "open stop test gate");
	provider.pause_transmit_for_testing();
	expect(provider.wait_for_transmit_pause_for_testing(), "worker did not hold for stop");
	const uml_port_forward app{1, unused_loopback_port(), 7001, UML_PORT_FORWARD_TCP, 1, 0};
	int result = 0;
	std::jthread requester{[&] { result = provider.change_port_forward(nullptr, &app, nullptr); }};
	expect(provider.wait_for_forward_request_for_testing(), "stop test did not enqueue the request");
	provider.stop();
	requester.join();
	expect(result == -ECANCELED, "stop did not settle the old instance's request");
	open_provider(provider);
	expect(provider.check_port_forwards() == 0 && provider.port_forward_states({}) == 0,
	       "the cancelled request carried into the replacement instance");
	expect(provider.change_port_forward(nullptr, &app, nullptr) == 0,
	       "the new instance could not apply its own request");
}

void stale_bind_cannot_commit_after_gate_reopens()
{
	std::mutex mutex;
	std::condition_variable changed;
	bool bound = false;
	bool release = false;
	Provider provider;
	provider.set_app_bind_hook_for_testing([&] {
		std::unique_lock lock{mutex};
		if (bound)
			return;
		bound = true;
		changed.notify_all();
		(void)changed.wait_for(lock, std::chrono::seconds{3}, [&] { return release; });
	});
	open_provider(provider);
	expect(provider.set_port_forward_gate(true, true) == 0, "open revision test gate");
	const uml_port_forward app{1, unused_loopback_port(), 7001, UML_PORT_FORWARD_TCP, 1, 0};
	int result = 0;
	std::jthread requester{[&] { result = provider.change_port_forward(nullptr, &app, nullptr); }};
	{
		std::unique_lock lock{mutex};
		expect(changed.wait_for(lock, std::chrono::seconds{1}, [&] { return bound; }),
		       "revision test did not reach the bind");
	}
	const auto closed = provider.begin_port_forward_gate(false, false);
	expect(closed != 0, "the running provider did not acknowledge a pending gate close");
	expect(provider.begin_port_forward_gate(true, true) == 0, "gate reopen should not wait");
	{
		std::lock_guard lock{mutex};
		release = true;
	}
	changed.notify_all();
	requester.join();
	expect(result == -ECANCELED && provider.port_forward_states({}) == 0,
	       "a stale bind committed in the reopened gate");
	expect(provider.wait_port_forward_gate(closed) == 0, "old gate close was not drained");
	expect(provider.change_port_forward(nullptr, &app, nullptr) == 0,
	       "the current gate could not apply a fresh request");
}

void saved_forwards_survive_a_failed_link_open()
{
	Provider provider;
	const uml_port_forward app{1, unused_udp_port(), 7001, UML_PORT_FORWARD_UDP, 1, 0};
	expect(provider.change_port_forward(nullptr, &app, nullptr) == 0, "could not save app forward");
	expect(provider.set_port_forward_gate(true, true) == 0, "open first boot gate");
	open_provider(provider);
	std::array<uml_port_forward_state, 1> states{};
	expect(provider.check_port_forwards() == 0 &&
	       provider.port_forward_states(states) == 1 && states[0].listening,
	       "first open did not install saved forward");
	expect(provider.set_port_forward_gate(false, false) == 0, "close old boot gate");
	provider.stop();
	provider.set_host_address_reader_for_testing(
		[]() -> std::optional<uml::network::HostAddresses> { return std::nullopt; });
	std::array<unsigned char, 6> mac{};
	unsigned int mtu = 0;
	expect(provider.open(mac, mtu) == -EIO, "link reopen should fail without host addresses");
	expect(provider.port_forward_states(states) == 1 && !states[0].listening,
	       "failed reopen lost the saved list or kept a listener");
	provider.set_host_address_reader_for_testing({});
	expect(provider.set_port_forward_gate(true, true) == 0, "open next normal boot gate");
	open_provider(provider);
	expect(provider.check_port_forwards() == 0 &&
	       provider.port_forward_states(states) == 1 && states[0].listening,
	       "next guest open did not install the saved forward");
}

void refused_edits_preserve_saved_forward_across_resume()
{
	Provider provider;
	const auto initial_port = unused_loopback_port();
	const auto next_port = unused_loopback_port();
	const uml_port_forward initial{1, initial_port, 7001, UML_PORT_FORWARD_TCP, 1, 0};
	provider.set_before_app_bind_for_testing(
		[](uint8_t, uint16_t, uint16_t guest, bool external) {
			return external || guest == 7002 ? EADDRINUSE : 0;
		});
	open_provider(provider);
	expect(provider.set_port_forward_gate(true, true) == 0, "open restart-order gate");
	expect(provider.change_port_forward(nullptr, &initial, nullptr) == 0, "install old forward");
	const auto check_connect = [&](uint16_t port) {
		const UniqueDescriptor socket_fd{socket(AF_INET, SOCK_STREAM, 0)};
		const auto address = local_address(port);
		return connect(socket_fd.get(), reinterpret_cast<const sockaddr *>(&address),
			sizeof(address)) == 0;
	};
	auto changed = initial;
	changed.host_port = next_port;
	changed.guest_port = 7002;
	const auto old_installs = provider.forwards_installed_while_running_for_testing();
	expect(provider.change_port_forward(&initial, &changed, nullptr) == -EADDRINUSE &&
	       check_connect(initial_port), "step-one refusal touched the old listener");
	expect(provider.forwards_installed_while_running_for_testing() == old_installs,
	       "step-one refusal rebound the old listener");
	changed.host_port = initial_port;
	expect(provider.change_port_forward(&initial, &changed, nullptr) == -EADDRINUSE &&
	       check_connect(initial_port), "after a colliding bind refusal the old listener was not restored");
	auto wider = initial;
	wider.external = 1;
	expect(provider.change_port_forward(&initial, &wider, nullptr) == -EADDRINUSE,
	       "the refused widening was applied");
	const uml_port_forward other{2, next_port, 7002, UML_PORT_FORWARD_TCP, 1, 0};
	expect(provider.change_port_forward(nullptr, &other, nullptr) == -EADDRINUSE,
	       "the refused add was applied");
	expect(provider.set_port_forward_gate(false, true) == 0, "close gate for pause");
	expect(provider.set_port_forward_gate(true, true) == 0, "reopen gate after pause");
	expect(provider.check_port_forwards() == 0, "check after resume");
	std::array<uml_port_forward_state, 2> saved{};
	expect(provider.port_forward_states(saved) == 1 && saved[0].listening &&
	       saved[0].forward.guest_port == initial.guest_port && !saved[0].forward.external,
	       "resume restored a refused edit or add");
	expect(check_connect(initial_port) && !check_connect(next_port),
	       "resume bound a refused port");
	auto moved = initial;
	moved.host_port = next_port;
	expect(provider.change_port_forward(&initial, &moved, nullptr) == 0 &&
	       check_connect(next_port) && !check_connect(initial_port),
	       "a successful noncolliding edit did not move the listener");
}

void refused_narrowing_never_rebinds_wildcard()
{
	std::atomic_bool refuse_loopback{true};
	Provider provider;
	const uml_port_forward exposed{1, unused_loopback_port(), 7001, UML_PORT_FORWARD_TCP, 1, 1};
	provider.set_before_app_bind_for_testing([&](uint8_t, uint16_t, uint16_t, bool external) {
		return !external && refuse_loopback.load() ? EADDRINUSE : 0;
	});
	open_provider(provider);
	expect(provider.set_port_forward_gate(true, true) == 0, "open narrowing gate");
	expect(provider.change_port_forward(nullptr, &exposed, nullptr) == 0, "install wildcard for narrowing");
	auto local = exposed;
	local.external = 0;
	expect(provider.change_port_forward(&exposed, &local, nullptr) == 0,
	       "narrowing did not commit before the loopback bind");
	expect(provider.check_port_forwards() == 0, "check refused narrowing");
	std::array<uml_port_forward_state, 1> saved{};
	expect(provider.port_forward_states(saved) == 1 && !saved[0].forward.external &&
	       !saved[0].listening && saved[0].error == EADDRINUSE,
	       "refused narrowing restored wildcard or lost its errno");
	refuse_loopback.store(false);
	expect(provider.check_port_forwards() == 0 &&
	       provider.port_forward_states(saved) == 1 && saved[0].listening,
	       "only the saved loopback bind should be retried");
}

void protocol_switches_bind_before_close_and_reach_switches_close_first()
{
	enum class Step { idle, to_udp, to_tcp, change_guest_port, widen, narrow };
	std::atomic<Step> step{Step::idle};
	std::atomic_bool expected_order{false};
	Provider provider;
	const uint16_t port = unused_loopback_port();
	const auto address = local_address(port);
	const auto tcp_reachable = [&] {
		const UniqueDescriptor client{socket(AF_INET, SOCK_STREAM, 0)};
		return connect(client.get(), reinterpret_cast<const sockaddr *>(&address),
			sizeof(address)) == 0;
	};
	const auto udp_available = [&] {
		const UniqueDescriptor socket_fd{socket(AF_INET, SOCK_DGRAM, 0)};
		return bind(socket_fd.get(), reinterpret_cast<const sockaddr *>(&address),
			sizeof(address)) == 0;
	};
	provider.set_before_app_bind_for_testing([&](uint8_t protocol, uint16_t, uint16_t, bool external) {
		switch (step.load()) {
		case Step::idle:
			break;
		case Step::to_udp:
			expected_order.store(protocol == UML_PORT_FORWARD_UDP && tcp_reachable());
			break;
		case Step::to_tcp:
			expected_order.store(protocol == UML_PORT_FORWARD_TCP && !udp_available());
			break;
		case Step::change_guest_port:
			expected_order.store(protocol == UML_PORT_FORWARD_TCP && !external && !tcp_reachable());
			break;
		case Step::widen:
			expected_order.store(external && !tcp_reachable());
			break;
		case Step::narrow:
			expected_order.store(!external && !tcp_reachable());
			break;
		}
		return 0;
	});
	open_provider(provider);
	expect(provider.set_port_forward_gate(true, true) == 0, "open protocol-order gate");
	const uml_port_forward tcp{1, port, 7001, UML_PORT_FORWARD_TCP, 1, 0};
	auto udp = tcp;
	udp.protocols = UML_PORT_FORWARD_UDP;
	expect(provider.change_port_forward(nullptr, &tcp, nullptr) == 0, "initial TCP forward");
	step.store(Step::to_udp);
	expect(provider.change_port_forward(&tcp, &udp, nullptr) == 0 &&
	       expected_order.exchange(false) && !tcp_reachable() && !udp_available(),
	       "TCP-to-UDP must stage UDP while TCP is still open");
	step.store(Step::to_tcp);
	expect(provider.change_port_forward(&udp, &tcp, nullptr) == 0 &&
	       expected_order.exchange(false) && tcp_reachable() && udp_available(),
	       "UDP-to-TCP must stage TCP while UDP is still open");
	auto changed_guest = tcp;
	changed_guest.guest_port = 7002;
	step.store(Step::change_guest_port);
	expect(provider.change_port_forward(&tcp, &changed_guest, nullptr) == 0 &&
	       expected_order.exchange(false) && tcp_reachable(),
	       "changing the guest port must close the colliding TCP listener before the bind");
	auto external = changed_guest;
	external.external = 1;
	step.store(Step::widen);
	expect(provider.change_port_forward(&changed_guest, &external, nullptr) == 0 &&
	       expected_order.exchange(false) && tcp_reachable(),
	       "widening must close the previous TCP listener before the wildcard bind");
	step.store(Step::narrow);
	expect(provider.change_port_forward(&external, &changed_guest, nullptr) == 0 &&
	       provider.check_port_forwards() == 0 && expected_order.exchange(false) && tcp_reachable(),
	       "narrowing must close the wildcard listener before the loopback bind");
	std::puts("Forward restart order row exercised: protocols, guest port, widening and narrowing");
}

uint16_t guest_udp_source_port(Provider &provider, int sink, uint16_t guest_port,
	uint16_t sink_port)
{
	using namespace slirp_harness;
	std::vector<std::uint8_t> frame(43, 0);
	std::fill_n(frame.begin(), 6, 0xff);
	std::copy(guest_mac.begin(), guest_mac.end(), frame.begin() + 6);
	put16(frame, 12, 0x0800);
	frame[14] = 0x45;
	put16(frame, 16, 29);
	frame[22] = 64;
	frame[23] = IPPROTO_UDP;
	std::copy(guest_ip.begin(), guest_ip.end(), frame.begin() + 26);
	std::copy(gateway_ip.begin(), gateway_ip.end(), frame.begin() + 30);
	put16(frame, 24, checksum_fold(checksum_add(0, frame.data() + 14, 20)));
	put16(frame, 34, guest_port);
	put16(frame, 36, sink_port);
	put16(frame, 38, 9);
	frame[42] = 'r';
	expect(provider.write(std::as_bytes(std::span{frame})) == 0, "ordinary UDP write failed");
	pollfd ready{sink, POLLIN, 0};
	if (poll(&ready, 1, 1000) != 1)
		return 0;
	sockaddr_in source{};
	socklen_t length = sizeof(source);
	char byte{};
	if (recvfrom(sink, &byte, 1, MSG_DONTWAIT,
		    reinterpret_cast<sockaddr *>(&source), &length) != 1 || byte != 'r')
		return 0;
	return ntohs(source.sin_port);
}

void refused_tcp_rebind_keeps_ordinary_udp()
{
	std::atomic_bool refuse_tcp_once{false};
	Provider provider;
	provider.allow_guest_loopback_for_testing();
	provider.set_before_app_bind_for_testing([&](uint8_t protocol, uint16_t, uint16_t, bool) {
		return protocol == UML_PORT_FORWARD_TCP && refuse_tcp_once.exchange(false) ? EADDRINUSE : 0;
	});
	const UniqueDescriptor sink{socket(AF_INET, SOCK_DGRAM, 0)};
	auto destination = local_address(0);
	socklen_t length = sizeof(destination);
	if (bind(sink.get(), reinterpret_cast<sockaddr *>(&destination), length) != 0 ||
	    getsockname(sink.get(), reinterpret_cast<sockaddr *>(&destination), &length) != 0) {
		expect(false, "bind the ordinary UDP fixture");
		return;
	}
	open_provider(provider);
	learn_guest_address(provider);
	expect(provider.set_port_forward_gate(true, true) == 0, "open UDP rollback gate");
	const uml_port_forward old{1, unused_loopback_port(), 7001, UML_PORT_FORWARD_TCP, 1, 0};
	expect(provider.change_port_forward(nullptr, &old, nullptr) == 0, "install the TCP half");
	const auto sink_port = ntohs(destination.sin_port);
	const auto source = guest_udp_source_port(provider, sink.get(), old.guest_port, sink_port);
	expect(source != 0, "ordinary guest UDP flow did not reach the fixture");
	const auto unrelated_port = static_cast<uint16_t>(old.guest_port + 1);
	const auto unrelated = guest_udp_source_port(provider, sink.get(), unrelated_port, sink_port);
	expect(unrelated != 0, "unrelated ordinary guest UDP flow did not reach the fixture");
	const auto registrations = provider.internet_sockets_for_testing();
	auto combined = old;
	combined.protocols |= UML_PORT_FORWARD_UDP;
	refuse_tcp_once.store(true);
	expect(provider.change_port_forward(&old, &combined, nullptr) == -EADDRINUSE,
	       "the TCP+UDP edit did not refuse the colliding TCP rebind");
	std::array<uml_port_forward_state, 1> saved{};
	expect(provider.port_forward_states(saved) == 1 && saved[0].listening &&
	       saved[0].forward.protocols == UML_PORT_FORWARD_TCP,
	       "the rollback left a different saved forward or lost TCP");
	expect(guest_udp_source_port(provider, sink.get(), old.guest_port, sink_port) == source &&
	       guest_udp_source_port(provider, sink.get(), unrelated_port, sink_port) == unrelated &&
	       provider.internet_sockets_for_testing() == registrations + 2,
	       "a refused UDP staging operation detached the ordinary guest UDP flow");
	constexpr std::array control{'P', 'R', 'E', '+'};
	send_udp(sink.get(), source, control);
	expect(received_udp_bytes(provider, control, std::chrono::seconds{2}),
	       "the original ordinary socket could not carry a reply before commit");
	expect(provider.change_port_forward(&old, &combined, nullptr) == 0 &&
	       provider.port_forward_states(saved) == 1 && saved[0].listening &&
	       saved[0].forward.protocols == combined.protocols,
	       "the combined retry did not commit both halves");
	const auto after_commit = provider.internet_sockets_for_testing();
	constexpr std::array retired{'O', 'L', 'D', '-'};
	send_udp(sink.get(), source, retired);
	expect(!received_udp_bytes(provider, retired),
	       "the old ordinary UDP socket still carried a reply after commit");
	expect(guest_udp_source_port(provider, sink.get(), unrelated_port, sink_port) == unrelated &&
	       provider.internet_sockets_for_testing() == after_commit,
	       "UDP commit detached an unrelated ordinary flow");
	constexpr std::array peer{'P', 'E', 'E', 'R'};
	send_udp(sink.get(), old.host_port, peer);
	expect(received_udp_bytes(provider, peer, std::chrono::seconds{2}) &&
	       guest_udp_source_port(provider, sink.get(), old.guest_port, sink_port) == old.host_port,
	       "the committed UDP forward did not carry the live peer's reply");
	std::puts("Forward UDP rollback row exercised: TCP rebind refused, ordinary UDP kept");
}

void environment_udp_ports_conflict_with_app_ports()
{
	Provider provider;
	uml::network::HostForward environment{};
	environment.udp = true;
	environment.host_port = unused_udp_port();
	environment.guest_address = "10.0.2.16";
	environment.guest_port = 7001;
	expect(provider.add_forward(environment) == 0, "environment UDP forward refused");
	const auto duplicate = unused_udp_port();
	auto another = environment;
	another.host_port = duplicate;
	another.guest_address = "10.0.2.15";
	expect(provider.add_forward(another) == -EADDRINUSE,
	       "second environment UDP forward took the same guest port");
	open_provider(provider);
	expect(provider.set_port_forward_gate(true, true) == 0, "open cross-set gate");
	const uml_port_forward app{1, duplicate, environment.guest_port,
		UML_PORT_FORWARD_UDP, 1, 0};
	uml_port_forward_state detail{};
	expect(provider.change_port_forward(nullptr, &app, &detail) == -EADDRINUSE &&
	       detail.failed_protocol == UML_PORT_FORWARD_UDP,
	       "app UDP forward took an environment UDP guest port");
	expect(provider.port_forward_states({}) == 0, "refused forward changed the saved list");
	expect(provider.set_port_forward_gate(false, true) == 0, "close cross-set gate");
	const UniqueDescriptor replacement{socket(AF_INET, SOCK_DGRAM, 0)};
	const auto address = local_address(environment.host_port);
	expect(bind(replacement.get(), reinterpret_cast<const sockaddr *>(&address),
		    sizeof(address)) < 0 && errno == EADDRINUSE,
	       "closing the app gate closed the environment forward");
}

void tcp_probe_refuses_overlapping_listener(bool external)
{
	const UniqueDescriptor other{socket(AF_INET, SOCK_STREAM, 0)};
	auto address = local_address(0, external ? INADDR_LOOPBACK : INADDR_ANY);
	socklen_t length = sizeof(address);
	if (other.get() < 0 ||
	    bind(other.get(), reinterpret_cast<sockaddr *>(&address), length) != 0 ||
	    getsockname(other.get(), reinterpret_cast<sockaddr *>(&address), &length) != 0 ||
	    listen(other.get(), 1) != 0) {
		expect(false, "TCP probe fixture did not listen");
		return;
	}
	Provider provider;
	open_provider(provider);
	expect(provider.set_port_forward_gate(true, true) == 0, "open TCP probe gate");
	const uml_port_forward app{1, ntohs(address.sin_port), 7001,
		UML_PORT_FORWARD_TCP, 1, static_cast<uint8_t>(external)};
	uml_port_forward_state detail{};
	expect(provider.change_port_forward(nullptr, &app, &detail) == -EADDRINUSE &&
	       detail.failed_protocol == UML_PORT_FORWARD_TCP,
	       "TCP probe accepted overlapping listener");
	expect(provider.port_forward_states({}) == 0, "TCP conflict changed the saved list");
}

void cancelled_partial_bind_is_undone()
{
	std::mutex mutex;
	std::condition_variable changed;
	bool bound = false;
	bool release = false;
	Provider provider;
	provider.set_app_bind_hook_for_testing([&] {
		std::unique_lock lock{mutex};
		bound = true;
		changed.notify_all();
		(void)changed.wait_for(lock, std::chrono::seconds{6}, [&] { return release; });
	});
	open_provider(provider);
	expect(provider.set_port_forward_gate(true, true) == 0, "open partial bind gate");
	const uml_port_forward wanted{1, unused_loopback_port(), 7001,
		UML_PORT_FORWARD_TCP | UML_PORT_FORWARD_UDP, 1, 0};
	int outcome = 0;
	std::jthread caller{[&] {
		outcome = provider.change_port_forward(nullptr, &wanted, nullptr);
	}};
	{
		std::unique_lock lock{mutex};
		expect(changed.wait_for(lock, std::chrono::seconds{1}, [&] { return bound; }),
		       "worker did not reach the first half's bind");
	}
	std::this_thread::sleep_for(std::chrono::milliseconds{2200});
	{
		std::lock_guard lock{mutex};
		release = true;
	}
	changed.notify_all();
	caller.join();
	expect(outcome == -ECANCELED, "partially bound request failed to settle cancelled");
	expect(provider.port_forward_states({}) == 0, "partial bind changed the saved list");
	const UniqueDescriptor check{socket(AF_INET, SOCK_STREAM, 0)};
	const auto address = local_address(wanted.host_port);
	expect(bind(check.get(), reinterpret_cast<const sockaddr *>(&address),
		    sizeof(address)) == 0, "cancelled TCP half still held its port");
}

void tcp_probe_ignores_non_listening_socket(bool time_wait)
{
	UniqueDescriptor server{socket(AF_INET, SOCK_STREAM, 0)};
	UniqueDescriptor client{socket(AF_INET, SOCK_STREAM, 0)};
	const int reuse = 1;
	auto address = local_address(0);
	socklen_t length = sizeof(address);
	if (server.get() < 0 || client.get() < 0 ||
	    setsockopt(server.get(), SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) != 0 ||
	    bind(server.get(), reinterpret_cast<sockaddr *>(&address), length) != 0 ||
	    getsockname(server.get(), reinterpret_cast<sockaddr *>(&address), &length) != 0 ||
	    listen(server.get(), 1) != 0 ||
	    connect(client.get(), reinterpret_cast<const sockaddr *>(&address), length) != 0) {
		expect(false, "connected TCP probe fixture did not connect");
		return;
	}
	UniqueDescriptor held{accept(server.get(), nullptr, nullptr)};
	expect(held.get() >= 0, "connected TCP probe fixture did not accept");
	/* The listener's local endpoint is free while the accepted socket
	 * still shares its port. */
	server.reset();
	if (time_wait) {
		const timeval bounded{.tv_sec = 1, .tv_usec = 0};
		char byte = 0;
		expect(setsockopt(client.get(), SOL_SOCKET, SO_RCVTIMEO, &bounded, sizeof(bounded)) == 0 &&
		       setsockopt(held.get(), SOL_SOCKET, SO_RCVTIMEO, &bounded, sizeof(bounded)) == 0 &&
		       shutdown(held.get(), SHUT_WR) == 0 && recv(client.get(), &byte, 1, 0) == 0 &&
		       shutdown(client.get(), SHUT_WR) == 0 && recv(held.get(), &byte, 1, 0) == 0,
		       "TCP fixture could not put its accepted connection into TIME_WAIT");
		held.reset();
		client.reset();
	}
	Provider provider;
	open_provider(provider);
	expect(provider.set_port_forward_gate(true, true) == 0, "open kept-flow probe gate");
	const uml_port_forward app{1, ntohs(address.sin_port), 7001, UML_PORT_FORWARD_TCP, 1, 1};
	expect(provider.change_port_forward(nullptr, &app, nullptr) == 0,
	       time_wait ? "the TCP probe mistook TIME_WAIT for a listener" :
			   "the TCP probe mistook a connected socket for a listener");
}

void gate_closes_before_pause_confirmation()
{
	Provider provider;
	const uml_port_forward app{1, unused_loopback_port(), 7001, UML_PORT_FORWARD_TCP, 1, 0};
	expect(provider.change_port_forward(nullptr, &app, nullptr) == 0,
	       "a forward cannot be saved before the network is open");
	open_provider(provider);
	expect(provider.check_port_forwards() == 0, "closed gate return check");
	std::array<uml_port_forward_state, 1> snapshot{};
	expect(provider.port_forward_states(snapshot) == 1 && !snapshot[0].listening,
	       "opening a provider installed a forward behind a closed gate");
	expect(provider.set_port_forward_gate(true, true) == 0, "open pause test gate");
	expect(provider.check_port_forwards() == 0, "open gate return check");
	expect(provider.port_forward_states(snapshot) == 1 && snapshot[0].listening,
	       "opening the gate on an open provider did not install the forward");
	const auto installs = provider.forwards_installed_while_running_for_testing();
	expect(provider.check_port_forwards() == 0 &&
	       provider.forwards_installed_while_running_for_testing() == installs,
	       "return check rebound a healthy listener");
	provider.pause_transmit_for_testing();
	if (!provider.wait_for_transmit_pause_for_testing()) {
		expect(false, "worker did not reach the pause hold");
		provider.resume_transmit_for_testing();
		return;
	}
	const auto internet_sockets = provider.internet_sockets_for_testing();
	expect(provider.set_port_forward_gate(false, true) == -ETIMEDOUT,
	       "a held worker confirmed the pause");
	const UniqueDescriptor queued{socket(AF_INET, SOCK_STREAM, 0)};
	const auto address = local_address(app.host_port);
	expect(connect(queued.get(), reinterpret_cast<const sockaddr *>(&address),
		       sizeof(address)) == 0,
	       "the kernel could not queue the pause test's connection");
	provider.resume_transmit_for_testing();
	expect(provider.check_port_forwards() == 0, "paused gate return check");
	expect(provider.internet_sockets_for_testing() == internet_sockets,
	       "SLiRP accepted a TCP connection behind the closed app gate");
	expect(provider.port_forward_states(snapshot) == 1 && !snapshot[0].listening,
	       "the app listener stayed installed during pause");
	expect(provider.set_port_forward_gate(true, true) == 0, "reopen pause test gate");
	expect(provider.check_port_forwards() == 0, "resumed gate return check");
	expect(provider.port_forward_states(snapshot) == 1 && snapshot[0].listening,
	       "resuming did not reopen the app listener from the saved list");
}

void stopped_listener_is_retired_or_rebuilt(uint8_t protocol, bool close_only)
{
	Provider provider;
	open_provider(provider);
	expect(provider.set_port_forward_gate(true, true) == 0, "open listener check gate");
	const auto port = protocol == UML_PORT_FORWARD_TCP ?
		unused_loopback_port() : unused_udp_port();
	const uml_port_forward app{1, port, 7001, protocol, 1, 0};
	expect(provider.change_port_forward(nullptr, &app, nullptr) == 0,
	       "listener check could not install its forward");
	UniqueDescriptor client{};
	if (protocol == UML_PORT_FORWARD_TCP) {
		client.reset(socket(AF_INET, SOCK_STREAM, 0));
		const auto address = local_address(port);
		expect(connect(client.get(), reinterpret_cast<const sockaddr *>(&address),
			       sizeof(address)) == 0,
		       "client could not connect before replacing the listener");
		expect(has_guest_frame(provider, 2000), "SLiRP did not accept the original flow");
	}
	const auto installs = provider.forwards_installed_while_running_for_testing();
	provider.pause_transmit_for_testing();
	expect(provider.wait_for_transmit_pause_for_testing(), "listener check worker did not hold");
	expect(provider.replace_app_listener_for_testing(app.id, close_only),
	       "listener check could not replace the descriptor");
	provider.resume_transmit_for_testing();
	std::array<uml_port_forward_state, 1> snapshot{};
	if (close_only) {
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
		do {
			(void)provider.port_forward_states(snapshot);
			if (!snapshot[0].listening)
				break;
			std::this_thread::sleep_for(std::chrono::milliseconds{5});
		} while (std::chrono::steady_clock::now() < deadline);
		expect(!snapshot[0].listening && snapshot[0].error == EIO,
		       "invalid listener was not retired by poll");
	}
	expect(provider.check_port_forwards() == 0, "listener return check failed");
	expect(provider.port_forward_states(snapshot) == 1 && snapshot[0].listening,
	       "listener was not rebuilt");
	expect(provider.forwards_installed_while_running_for_testing() == installs + 1,
	       "listener check did not bind exactly one replacement");
	if (protocol == UML_PORT_FORWARD_TCP) {
		pollfd host{client.get(), POLLIN, 0};
		expect(poll(&host, 1, 150) == 0, "rebuilding a listener closed its accepted flow");
	} else {
		learn_guest_address(provider);
		const UniqueDescriptor peer{socket(AF_INET, SOCK_DGRAM, 0)};
		send_udp(peer.get(), port);
		expect(has_guest_frame(provider, 2000), "rebuilt UDP listener did not deliver a datagram");
	}
	std::printf("Forward descriptor row exercised: %s %s\n",
		protocol == UML_PORT_FORWARD_TCP ? "TCP" : "UDP",
		close_only ? "closed" : "replaced");
}

void revocation_ends_tcp_kept_across_pause()
{
	Provider provider;
	open_provider(provider);
	expect(provider.set_port_forward_gate(true, true) == 0, "open accepted flow gate");
	const uml_port_forward live{1, unused_loopback_port(), 7001, UML_PORT_FORWARD_TCP, 1, 0};
	expect(provider.change_port_forward(nullptr, &live, nullptr) == 0,
	       "could not install the accepted flow's forward");
	const UniqueDescriptor client{socket(AF_INET, SOCK_STREAM, 0)};
	const auto address = local_address(live.host_port);
	expect(connect(client.get(), reinterpret_cast<const sockaddr *>(&address),
		       sizeof(address)) == 0, "accepted flow client could not connect");
	expect(has_guest_frame(provider, 2000), "SLiRP did not accept the flow");
	expect(provider.set_port_forward_gate(false, true) == 0, "pause did not confirm closure");
	pollfd host{client.get(), POLLIN, 0};
	expect(poll(&host, 1, 150) == 0, "pause closed the accepted TCP connection");
	auto disabled = live;
	disabled.enabled = 0;
	expect(provider.change_port_forward(&live, &disabled, nullptr) == 0,
	       "revocation during pause did not commit");
	expect(provider.check_port_forwards() == 0, "check did not settle revocation");
	expect(poll(&host, 1, 1000) == 1,
	       "revocation left the accepted connection open");
	std::puts("Forward accepted flow row exercised: pause keeps, off ends");
}

void check_ends_only_a_replaced_accepted_socket()
{
	using namespace slirp_harness;
	Provider provider;
	open_provider(provider);
	expect(provider.set_port_forward_gate(true, true) == 0, "open accepted descriptor gate");
	const uml_port_forward forward{1, unused_loopback_port(), 7001, UML_PORT_FORWARD_TCP, 1, 0};
	expect(provider.change_port_forward(nullptr, &forward, nullptr) == 0, "install listener for descriptor check");
	learn_guest_address(provider);
	const auto initial_registrations = provider.internet_sockets_for_testing();
	const UniqueDescriptor first{socket(AF_INET, SOCK_STREAM, 0)};
	const UniqueDescriptor second{socket(AF_INET, SOCK_STREAM, 0)};
	const auto address = local_address(forward.host_port);
	std::array<uint16_t, 2> peers{};
	size_t index = 0;
	for (int fd : {first.get(), second.get()}) {
		expect(connect(fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) == 0,
		       "could not connect before replacing accepted socket");
		const auto syn = guest_tcp_segment(provider, forward.guest_port, tcp_syn, 0);
		expect(syn.has_value(), "guest received no SYN before accepted descriptor check");
		if (!syn)
			return;
		peers[index++] = syn->source_port;
		const auto reply = tcp_frame(syn->destination, syn->source, forward.guest_port,
			syn->source_port, 1024, syn->seq + 1, tcp_syn | tcp_ack, 65535);
		expect(provider.write(std::as_bytes(std::span{reply})) == 0, "guest SYN ACK failed");
	}
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
	while (provider.internet_sockets_for_testing() < initial_registrations + 2 &&
	       std::chrono::steady_clock::now() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds{5});
	expect(provider.internet_sockets_for_testing() == initial_registrations + 2,
	       "the two incoming flows were not accepted");
	provider.pause_transmit_for_testing();
	expect(provider.wait_for_transmit_pause_for_testing(), "hold accepted descriptor worker");
	expect(provider.replace_accepted_socket_for_testing(forward.host_port),
	       "replace one accepted socket");
	provider.resume_transmit_for_testing();
	expect(provider.check_port_forwards() == 0, "accepted descriptor check failed");
	expect(provider.failed_accepted_checks_for_testing() == 1,
	       "check did not select exactly the replaced accepted connection");
	const auto reset = guest_tcp_segment(provider, forward.guest_port, tcp_rst, 0);
	expect(reset && (reset->source_port == peers[0] || reset->source_port == peers[1]),
	       "the bad accepted connection did not reset to Android");
	std::array<pollfd, 2> hosts{{{first.get(), POLLIN, 0}, {second.get(), POLLIN, 0}}};
	expect(poll(hosts.data(), hosts.size(), 150) == 1,
	       "one original host connection should still be open");
	const UniqueDescriptor fresh{socket(AF_INET, SOCK_STREAM, 0)};
	expect(connect(fresh.get(), reinterpret_cast<const sockaddr *>(&address), sizeof(address)) == 0,
	       "accepted descriptor failure retired the listener");
	std::puts("Forward accepted descriptor row exercised: one reset to Android, one flow kept");
}

} // namespace

int main(void)
{
	/* The short form is the one an operator types: TCP, bound to loopback so
	 * the forward is not reachable off the machine, aimed at the DHCP lease. */
	expect_parsed("5555-5555", false, "127.0.0.1", 5555, "10.0.2.15", 5555);
	expect_parsed("8022-22", false, "127.0.0.1", 8022, "10.0.2.15", 22);
	expect_parsed("tcp:5555-5555", false, "127.0.0.1", 5555, "10.0.2.15",
		      5555);
	expect_parsed("udp:5353-5353", true, "127.0.0.1", 5353, "10.0.2.15",
		      5353);
	/* Binding off loopback has to be spelled out, never inferred. */
	expect_parsed("tcp:0.0.0.0:5555-10.0.2.15:5555", false, "0.0.0.0", 5555,
		      "10.0.2.15", 5555);
	expect_parsed("192.168.64.1:80-10.0.2.15:8080", false, "192.168.64.1",
		      80, "10.0.2.15", 8080);
	expect_parsed("udp:127.0.0.1:69-69", true, "127.0.0.1", 69, "10.0.2.15",
		      69);

	expect_rejected("");
	expect_rejected("5555");
	expect_rejected("-5555");
	expect_rejected("5555-");
	expect_rejected("0-5555");
	expect_rejected("5555-0");
	expect_rejected("65536-5555");
	expect_rejected("5555-65536");
	expect_rejected("sctp:5555-5555");
	expect_rejected("tcp:5555");
	expect_rejected("nothost:5555-5555");
	expect_rejected("127.0.0.1:-5555");
	expect_rejected("5555x-5555");
	expect_rejected("5555-5555x");
	expect_rejected("::1:5555-5555");

	forwards_join_before_the_worker_runs();

	/* Each forward holds a listening socket, more than the default
	 * descriptor limit allows. */
	rlimit files{};
	if (getrlimit(RLIMIT_NOFILE, &files) == 0 && files.rlim_cur < 2048 &&
	    files.rlim_max >= 2048) {
		files.rlim_cur = 2048;
		(void)setrlimit(RLIMIT_NOFILE, &files);
	}
	every_forward_listener_is_polled(true);
	every_forward_listener_is_polled(false);
	revoke_before_poll_dispatch(Revocation::narrow, "narrow");
	revoke_before_poll_dispatch(Revocation::off, "off");
	revoke_before_poll_dispatch(Revocation::erase, "delete");
	revoke_before_poll_dispatch(Revocation::master_off, "all off");
	a_stalled_request_expires_without_a_saved_entry();
	stop_cancels_the_request_before_the_next_instance();
	stale_bind_cannot_commit_after_gate_reopens();
	saved_forwards_survive_a_failed_link_open();
	refused_edits_preserve_saved_forward_across_resume();
	refused_narrowing_never_rebinds_wildcard();
	protocol_switches_bind_before_close_and_reach_switches_close_first();
	environment_udp_ports_conflict_with_app_ports();
	tcp_probe_refuses_overlapping_listener(false);
	tcp_probe_refuses_overlapping_listener(true);
	cancelled_partial_bind_is_undone();
	tcp_probe_ignores_non_listening_socket(false);
	tcp_probe_ignores_non_listening_socket(true);
	gate_closes_before_pause_confirmation();
	stopped_listener_is_retired_or_rebuilt(UML_PORT_FORWARD_TCP, false);
	stopped_listener_is_retired_or_rebuilt(UML_PORT_FORWARD_UDP, false);
	stopped_listener_is_retired_or_rebuilt(UML_PORT_FORWARD_TCP, true);
	revocation_ends_tcp_kept_across_pause();
	check_ends_only_a_replaced_accepted_socket();
	check_healthy_connection_through_refusal_and_pause();
	refused_tcp_rebind_keeps_ordinary_udp();

	if (failures != 0) {
		fprintf(stderr, "%d host-forward expectations failed\n",
			failures);
		return 1;
	}
	printf("PASS: host-forward specifications parse with loopback and "
	       "DHCP-lease defaults and refuse malformed forms, forwards "
	       "join an instance only before its worker runs, and every "
	       "forward's listener is polled\n");
	return 0;
}
