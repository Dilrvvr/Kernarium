// SPDX-License-Identifier: GPL-2.0-or-later
#include "slirp_tcp_harness.hpp"

#include "../../unit/require/require.hpp"

#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/tcp.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <limits>
#include <memory>
#include <string_view>

namespace {

using namespace slirp_harness;
using uml::testing::require;
using uml::testing::requireSyscall;

constexpr std::uint16_t guest_port = 12345;
constexpr std::array<std::uint8_t, 4> wlan_ip{10, 0, 2, 16};
constexpr std::uint32_t loopback = INADDR_LOOPBACK;

class Socket {
public:
	explicit Socket(int type) : fd_{socket(AF_INET, type, 0)}
	{
		requireSyscall(fd_ >= 0, "socket");
	}
	~Socket() { close(fd_); }
	Socket(const Socket &) = delete;
	Socket &operator=(const Socket &) = delete;

	int fd() const { return fd_; }

private:
	int fd_;
};

sockaddr_in endpoint(std::uint32_t address, std::uint16_t port)
{
	sockaddr_in bound{};
	bound.sin_len = sizeof(bound);
	bound.sin_family = AF_INET;
	bound.sin_addr.s_addr = htonl(address);
	bound.sin_port = htons(port);
	return bound;
}

sockaddr_in local(int fd)
{
	sockaddr_in bound{};
	socklen_t size = sizeof(bound);
	requireSyscall(getsockname(fd, reinterpret_cast<sockaddr *>(&bound),
				  &size) == 0, "getsockname");
	return bound;
}

std::uint16_t bind_socket(const Socket &socket, std::uint32_t address,
			  std::uint16_t port = 0)
{
	const auto bound = endpoint(address, port);
	requireSyscall(bind(socket.fd(), reinterpret_cast<const sockaddr *>(&bound),
			    sizeof(bound)) == 0, "bind");
	return ntohs(local(socket.fd()).sin_port);
}

std::uint16_t add_forward(Network &net, bool udp, std::uint32_t address = loopback,
			  std::uint16_t port = 0, std::uint16_t target = guest_port)
{
	requireSyscall(slirp_add_hostfwd(net.slirp(), udp, in_addr{htonl(address)},
					 port, in_addr{}, target) == 0,
		       "add forward");
	return ntohs(local(net.registered_fd()).sin_port);
}

int remove_forward(Network &net, bool udp, std::uint16_t port,
		   std::uint32_t address = loopback)
{
	return slirp_remove_hostfwd(net.slirp(), udp, in_addr{htonl(address)}, port);
}

void connect_client(const Socket &client, std::uint16_t port)
{
	const auto bound = endpoint(loopback, port);
	requireSyscall(connect(client.fd(), reinterpret_cast<const sockaddr *>(&bound),
			       sizeof(bound)) == 0, "connect");
}

std::optional<Segment> find_tcp(Network &net, std::uint16_t port,
			      std::uint8_t flags, std::size_t payload = 0)
{
	for (const auto &frame : net.frames()) {
		const auto segment = parse_tcp(frame);
		if (segment && segment->source_port == port &&
		    (segment->flags & flags) == flags && segment->payload == payload)
			return segment;
	}
	return {};
}

Segment accept_client(Network &net, const Socket &client, std::uint16_t port,
		      std::uint16_t target = guest_port)
{
	constexpr std::uint32_t sequence = 5000;
	net.frames().clear();
	connect_client(client, port);
	net.pump(1, 20);
	const auto syn = find_tcp(net, ntohs(local(client.fd()).sin_port), tcp_syn);
	require(syn && syn->destination_port == target, "guest received accepted SYN");
	net.input(tcp_frame(guest_ip, gateway_ip, target, syn->source_port,
			    sequence, syn->seq + 1, tcp_syn | tcp_ack, 65535));
	require(find_tcp(net, syn->source_port, tcp_ack).has_value(),
		"accepted flow completed the guest handshake");
	net.frames().clear();
	return *syn;
}

void check_client_data(Network &net, const Socket &client, const Segment &syn)
{
	const char byte = 'a';
	requireSyscall(send(client.fd(), &byte, 1, 0) == 1, "write accepted flow");
	net.pump(1, 20);
	require(find_tcp(net, syn.source_port, tcp_ack, 1).has_value(),
		"accepted flow still delivered data");
	net.frames().clear();
}

void replace_socket(int fd, int type)
{
	const Socket replacement{type};
	requireSyscall(dup2(replacement.fd(), fd) == fd, "replace registered descriptor");
	require(local(fd).sin_port == 0, "replacement socket must be unbound");
}

void retire_listener(bool udp)
{
	Network net;
	require(net.resolve(), "resolve gateway");
	const auto port = add_forward(net, udp);
	const auto listener = net.registered_fd();
	const Socket client{SOCK_STREAM};
	std::optional<Segment> accepted;
	if (!udp)
		accepted = accept_client(net, client, port);

	replace_socket(listener, udp ? SOCK_DGRAM : SOCK_STREAM);
	const auto count = net.unregistrations();
	require(remove_forward(net, udp, port, INADDR_ANY) == -1, "wrong bind address");
	require(net.unregistrations() == count, "missing forward changed registrations");
	require(remove_forward(net, udp, port) == 0, "remove replaced listener");
	require(net.unregistrations() == count + 1 && net.unregistered_fd() == listener,
		"unregister the replaced listener once");
	require(remove_forward(net, udp, port) == -1, "listener is gone");
	require(net.unregistrations() == count + 1, "second removal changed registrations");
	require(add_forward(net, udp, loopback, port) == port, "rebind exact endpoint");
	if (accepted)
		check_client_data(net, client, *accepted);
	if (udp)
		require(remove_forward(net, true, port) == 0, "healthy UDP removal");
}

void start_outbound(Network &net, const Socket &listener, std::uint16_t source)
{
	const auto port = bind_socket(listener, loopback);
	requireSyscall(listen(listener.fd(), 1) == 0, "listen for guest connection");
	net.input(tcp_frame(guest_ip, gateway_ip, source, port, 9000, 0, tcp_syn, 65535));
	net.pump(1, 20);
	const auto syn = find_tcp(net, port, tcp_syn | tcp_ack);
	require(syn.has_value(), "outbound flow reached the host");
	net.input(tcp_frame(guest_ip, gateway_ip, source, port,
			    9001, syn->seq + 1, tcp_ack, 65535));
}

void reset_connections()
{
	Network net;
	require(net.resolve(), "resolve gateway");
	const auto first = add_forward(net, false);
	const auto second = add_forward(net, false, loopback, 0, guest_port + 1);
	const Socket healthy{SOCK_STREAM};
	const Socket failed{SOCK_STREAM};
	const Socket other{SOCK_STREAM};
	const auto healthy_syn = accept_client(net, healthy, first);
	const auto failed_syn = accept_client(net, failed, first);
	const int bad_fd = net.registered_fd();
	const auto other_syn = accept_client(net, other, second, guest_port + 1);
	const Socket outbound{SOCK_STREAM};
	start_outbound(net, outbound, guest_port + 2);
	net.frames().clear();

	require(remove_forward(net, false, first) == 0, "pause closes listener");
	check_client_data(net, healthy, healthy_syn);
	replace_socket(bad_fd, SOCK_STREAM);
	unsigned checked = 0;
	const auto failed_socket = [](slirp_os_socket fd, void *opaque) -> bool {
		++*static_cast<unsigned *>(opaque);
		int err = 0;
		socklen_t length = sizeof(err);
		if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &length) < 0 || err)
			return true;
		tcp_connection_info info{};
		length = sizeof(info);
		return getsockopt(fd, IPPROTO_TCP, TCP_CONNECTION_INFO, &info, &length) < 0 ||
			info.tcpi_state == 0;
	};
	require(slirp_check_hostfwd_tcp_flows(net.slirp(), first, failed_socket, &checked)
			== 1 && checked == 2, "check selected only the failed flow");
	require(find_tcp(net, failed_syn.source_port, tcp_rst).has_value(),
		"failed accepted flow reset in guest");

	const auto all = [](slirp_os_socket, void *) -> bool { return true; };
	require(slirp_reset_tcp_flows(net.slirp(), all, nullptr) == 1,
		"outbound reset still selects only the guest flow");
	require(slirp_reset_hostfwd_tcp_flows(net.slirp(), first) == 1,
		"end the remaining accepted flow despite listener removal");
	require(find_tcp(net, healthy_syn.source_port, tcp_rst).has_value(),
		"revoked accepted flow reset in guest");
	require(slirp_reset_hostfwd_tcp_flows(net.slirp(), first) == 0, "already reset");
	check_client_data(net, other, other_syn);
}

void accepted_cap()
{
	Network net;
	require(net.resolve(), "resolve gateway");
	const auto first = add_forward(net, false);
	const auto second = add_forward(net, false, loopback, 0, guest_port + 1);
	const Socket outbound{SOCK_STREAM};
	start_outbound(net, outbound, guest_port + 2);
	std::vector<std::unique_ptr<Socket>> clients;
	const auto baseline = net.registrations();
	for (unsigned index = 0; index < 64; ++index) {
		auto client = std::make_unique<Socket>(SOCK_STREAM);
		connect_client(*client, index % 2 == 0 ? first : second);
		net.pump(1, 20);
		clients.push_back(std::move(client));
	}
	require(net.registrations() == baseline + 64, "admit 64 plus the outbound flow");
	const Socket excess{SOCK_STREAM};
	connect_client(excess, first);
	net.pump(1, 20);
	require(net.registrations() == baseline + 64, "do not register the 65th client");
	pollfd ready{excess.fd(), POLLIN, 0};
	require(poll(&ready, 1, 200) == 1, "65th client closed without waiting for guest");
	char byte{};
	require(recv(excess.fd(), &byte, 1, MSG_DONTWAIT) == 0, "65th client saw EOF");

	require(slirp_reset_hostfwd_tcp_flows(net.slirp(), first) == 32,
		"release the first forward's capacity");
	for (unsigned index = 0; index < 32; ++index) {
		auto client = std::make_unique<Socket>(SOCK_STREAM);
		connect_client(*client, second);
		net.pump(1, 20);
		clients.push_back(std::move(client));
	}
	const auto filled = net.registrations();
	require(filled == baseline + 96, "each ended flow freed one seat");
	const Socket second_excess{SOCK_STREAM};
	connect_client(second_excess, second);
	net.pump(1, 20);
	require(net.registrations() == filled, "return to the same cap");
	require(slirp_reset_hostfwd_tcp_flows(net.slirp(), second) == 64, "release all 64");
}

/* SLiRP sends its FIN first. Exercise both receiving one FIN+ACK and
 * entering CLOSING before the guest acknowledges the FIN. */
void close_from_host(Network &net, std::uint16_t port, bool separate_ack)
{
	Segment syn{};
	{
		const Socket client{SOCK_STREAM};
		syn = accept_client(net, client, port);
	}
	net.pump(1, 20);
	const auto fin = find_tcp(net, syn.source_port, tcp_fin);
	require(fin.has_value(), "host close sent FIN");
	constexpr std::uint32_t guest_fin = 5001;
	const auto guest_ack = separate_ack ? fin->seq : fin->seq + 1;
	net.input(tcp_frame(guest_ip, gateway_ip, guest_port, syn.source_port,
			    guest_fin, guest_ack, tcp_fin | tcp_ack, 65535));
	if (separate_ack)
		net.input(tcp_frame(guest_ip, gateway_ip, guest_port, syn.source_port,
				    guest_fin + 1, fin->seq + 1, tcp_ack, 65535));
}

void accepted_cap_excludes_time_wait()
{
	Network net;
	require(net.resolve(), "resolve gateway");
	const auto port = add_forward(net, false);
	const auto before = net.unregistrations();
	const auto started = net.now_ms();
	for (unsigned index = 0; index < 64; ++index)
		close_from_host(net, port, index % 2 == 0);
	require(net.unregistrations() == before && net.now_ms() - started < 500,
		"all 64 closed flows remained in TIME_WAIT");

	/* The first connection is the 65th overall. Fill the cap while the
	 * closed flows remain, then let those flows expire with the cap full. */
	std::vector<std::unique_ptr<Socket>> active;
	const auto baseline = net.registrations();
	for (unsigned index = 0; index < 64; ++index) {
		auto client = std::make_unique<Socket>(SOCK_STREAM);
		(void)accept_client(net, *client, port);
		active.push_back(std::move(client));
	}
	require(net.registrations() == baseline + 64, "closed flows consumed no seats");
	for (unsigned tick = 0; tick < 24; ++tick)
		net.pump(500);
	require(net.unregistrations() == before + 64, "all TIME_WAIT flows expired");

	const Socket excess{SOCK_STREAM};
	connect_client(excess, port);
	net.pump(1, 20);
	require(net.registrations() == baseline + 64, "expiry did not release a seat twice");
	pollfd ready{excess.fd(), POLLIN, 0};
	require(poll(&ready, 1, 200) == 1, "65th live connection closed immediately");
	char byte{};
	require(recv(excess.fd(), &byte, 1, MSG_DONTWAIT) == 0, "65th live connection saw EOF");
}

void slow_timer()
{
	Network net;
	require(net.resolve(), "resolve gateway");
	const auto max = std::numeric_limits<std::uint32_t>::max();
	const auto idle = net.poll_timeout(max);
	const auto port = add_forward(net, false);
	add_forward(net, true);
	require(idle > 499 && net.poll_timeout(max) == idle, "listeners keep idle timeout");
	const Socket client{SOCK_STREAM};
	connect_client(client, port);
	net.pump(1, 20);
	require(net.poll_timeout(max) == 499, "accepted flow enables slow timeout");
}

std::vector<std::uint8_t> udp_frame(const std::array<std::uint8_t, 4> &source,
				    std::uint32_t dest, std::uint16_t sport,
				    std::uint16_t dport)
{
	std::vector<std::uint8_t> frame(43, 0);
	std::fill_n(frame.begin(), 6, 0xff);
	std::copy(guest_mac.begin(), guest_mac.end(), frame.begin() + 6);
	put16(frame, 12, 0x0800);
	frame[14] = 0x45;
	put16(frame, 16, 29);
	frame[22] = 64;
	frame[23] = IPPROTO_UDP;
	std::copy(source.begin(), source.end(), frame.begin() + 26);
	put32(frame, 30, dest);
	put16(frame, 24, checksum_fold(checksum_add(0, frame.data() + 14, 20)));
	put16(frame, 34, sport);
	put16(frame, 36, dport);
	put16(frame, 38, 9);
	frame.back() = 'r';
	return frame;
}

constexpr std::uint32_t alias = 0x0a000202;

void host_datagram(const Socket &socket, std::uint32_t address, std::uint16_t port)
{
	const auto forward = endpoint(address, port);
	const char byte = 'p';
	requireSyscall(sendto(socket.fd(), &byte, 1, 0,
			     reinterpret_cast<const sockaddr *>(&forward),
			     sizeof(forward)) == 1, "send datagram to forward");
}

bool guest_datagram(Network &net, std::uint32_t source, std::uint16_t port)
{
	return std::any_of(net.frames().begin(), net.frames().end(),
		[&](const auto &frame) {
			return frame.size() >= 43 && get16(frame, 12) == 0x0800 &&
				frame[23] == IPPROTO_UDP && get32(frame, 26) == source &&
				get16(frame, 34) == port && get16(frame, 36) == guest_port &&
				get16(frame, 38) == 9 && frame[42] == 'p';
		});
}

std::uint16_t receive_reply(const Socket &socket, bool expected)
{
	pollfd readable{socket.fd(), POLLIN, 0};
	const int ready = poll(&readable, 1, expected ? 100 : 0);
	require(ready == (expected ? 1 : 0), expected ? "missing datagram" : "unsolicited datagram");
	if (!expected)
		return 0;
	sockaddr_in sender{};
	socklen_t size = sizeof(sender);
	char byte{};
	requireSyscall(recvfrom(socket.fd(), &byte, 1, MSG_DONTWAIT,
			       reinterpret_cast<sockaddr *>(&sender), &size) == 1,
		       "read guest reply");
	require(byte == 'r', "guest reply payload");
	return ntohs(sender.sin_port);
}

SlirpHostfwdUdpStatus udp_status(Network &net, std::uint16_t port)
{
	SlirpHostfwdUdpStatus status{};
	require(slirp_get_hostfwd_udp_status(net.slirp(), port, &status) == 0,
		"read UDP forward status");
	return status;
}

void warm_peer(Network &net, const Socket &peer, std::uint32_t address,
	       std::uint16_t forward, std::uint32_t key, std::uint16_t peer_port)
{
	net.frames().clear();
	host_datagram(peer, address, forward);
	net.pump(1, 20);
	require(guest_datagram(net, key, peer_port), "peer's datagram reached guest");
}

void udp_rollback()
{
	Network net;
	require(net.resolve(), "resolve gateway");
	const Socket sink{SOCK_DGRAM};
	const auto sink_port = bind_socket(sink, loopback);
	net.input(udp_frame(guest_ip, alias, guest_port, sink_port));
	const auto ordinary_port = receive_reply(sink, true);
	warm_peer(net, sink, loopback, ordinary_port, alias, sink_port);

	const auto before = net.unregistrations();
	const auto staged = add_forward(net, true);
	const int listener = net.registered_fd();
	require(remove_forward(net, true, staged) == 0, "roll back staged listener");

	/* Reply to the original host socket before the guest can open another. */
	warm_peer(net, sink, loopback, ordinary_port, alias, sink_port);
	net.input(udp_frame(guest_ip, alias, guest_port, sink_port));
	require(receive_reply(sink, true) == ordinary_port,
		"guest still sends from the original host socket");
	require(net.unregistrations() == before + 1 && net.unregistered_fd() == listener,
		"rollback unregistered only the staged listener");
}

void udp_cleanup()
{
	Network net;
	require(net.resolve(), "resolve gateway");
	const auto initial = add_forward(net, true);
	require(remove_forward(net, true, initial) == 0, "remove initial forward");
	const Socket sink{SOCK_DGRAM};
	const auto sink_port = bind_socket(sink, loopback);
	net.input(udp_frame(guest_ip, alias, guest_port, sink_port));
	receive_reply(sink, true);
	const int ordinary = net.registered_fd();

	const Socket blocker{SOCK_DGRAM};
	const auto blocked_port = bind_socket(blocker, loopback);
	require(slirp_add_hostfwd(net.slirp(), true, in_addr{htonl(loopback)},
				 blocked_port, in_addr{}, guest_port) == -1,
		"refuse occupied bind");
	net.input(udp_frame(guest_ip, alias, guest_port, sink_port));
	require(receive_reply(sink, true) == ntohs(local(ordinary).sin_port),
		"failed add preserved the ordinary socket");

	const auto before = net.unregistrations();
	const in_addr bind_address{htonl(loopback)};
	require(slirp_commit_udp_hostfwd(net.slirp(), bind_address, 0) == -1 &&
		errno == EINVAL, "reject invalid host port");
	require(slirp_commit_udp_hostfwd(net.slirp(), bind_address, initial) == -1 &&
		errno == ENOENT, "reject commit without a listener");

	require(add_forward(net, true, loopback, initial) == initial, "stage replacement");
	const auto again = add_forward(net, true);
	require(net.unregistrations() == before, "staging kept guest sockets");
	require(slirp_commit_udp_hostfwd(net.slirp(), in_addr{htonl(INADDR_ANY)}, initial) ==
			-1 && errno == ENOENT && net.unregistrations() == before,
		"wrong bind address left guest sockets intact");
	requireSyscall(slirp_commit_udp_hostfwd(net.slirp(), bind_address, initial) == 0,
		       "commit replacement");
	require(net.unregistrations() == before + 1 && net.unregistered_fd() == ordinary,
		"commit detached only the shadowing socket");
	require(remove_forward(net, true, again) == 0, "other forward survived cleanup");
	warm_peer(net, sink, loopback, initial, alias, sink_port);
	net.input(udp_frame(guest_ip, alias, guest_port, sink_port));
	require(receive_reply(sink, true) == initial, "reply routed through committed forward");
	require(remove_forward(net, true, initial) == 0, "committed listener remained registered");
}

void udp_loopback()
{
	Network net{in_addr{htonl(alias)}, true};
	require(net.resolve(), "resolve gateway");
	const auto forward = add_forward(net, true);
	const int fd = net.registered_fd();
	const Socket peer{SOCK_DGRAM};
	const auto port = bind_socket(peer, loopback);
	const Socket stranger{SOCK_DGRAM};
	const auto stranger_port = bind_socket(stranger, loopback);
	warm_peer(net, peer, loopback, forward, alias, port);
	require(udp_status(net, forward).peer_count == 1, "one known peer");

	net.frames().clear();
	net.input(udp_frame(guest_ip, alias, guest_port, stranger_port));
	receive_reply(stranger, false);
	require(std::any_of(net.frames().begin(), net.frames().end(), [](const auto &frame) {
		return frame.size() >= 42 && get16(frame, 12) == 0x0800 &&
			frame[23] == IPPROTO_ICMP && frame[34] == 3;
	}), "unknown peer produces ICMP unreachable");
	net.input(udp_frame(guest_ip, alias, guest_port + 1, port));
	receive_reply(peer, false);
	net.input(udp_frame(guest_ip, alias, guest_port, port));
	require(receive_reply(peer, true) == forward, "reply came from the forward");

	/* Keep the bound socket alive while sendto sees a failed descriptor. */
	const int saved = dup(fd);
	requireSyscall(saved >= 0 && close(fd) == 0, "hold UDP socket and close descriptor");
	net.input(udp_frame(guest_ip, alias, guest_port, port));
	auto status = udp_status(net, forward);
	require(status.last_reply_errno == EBADF && status.reply_error_pending &&
		!status.reply_delivered_since_error, "keep the send errno");
	requireSyscall(dup2(saved, fd) == fd && close(saved) == 0, "restore UDP descriptor");
	net.input(udp_frame(guest_ip, alias, guest_port, port));
	require(receive_reply(peer, true) == forward, "successful reply after refusal");
	status = udp_status(net, forward);
	require(status.last_reply_errno == EBADF && !status.reply_error_pending &&
		status.reply_delivered_since_error, "success cleared pending without losing errno");

	net.pump(239'999);
	net.input(udp_frame(guest_ip, alias, guest_port, port));
	require(receive_reply(peer, true) == forward, "delayed reply before expiry");
	net.pump(1);
	net.input(udp_frame(guest_ip, alias, guest_port, port));
	receive_reply(peer, false);
	require(udp_status(net, forward).peer_count == 0, "expire at 240 seconds");

	warm_peer(net, peer, loopback, forward, alias, port);
	require(remove_forward(net, true, forward) == 0, "remove UDP forward");
	net.input(udp_frame(guest_ip, alias, guest_port, port));
	receive_reply(peer, false);
	require(add_forward(net, true, loopback, forward) == forward, "re-add UDP forward");
	require(udp_status(net, forward).peer_count == 0, "rebound forward starts empty");
	net.input(udp_frame(guest_ip, alias, guest_port, port));
	receive_reply(peer, false);
}

void udp_alternate_source()
{
	Network net;
	require(net.resolve(), "resolve gateway");
	const auto forward = add_forward(net, true);
	const Socket peer{SOCK_DGRAM};
	const auto port = bind_socket(peer, loopback);
	const Socket sink{SOCK_DGRAM};
	const auto sink_port = bind_socket(sink, loopback);

	/* Warm the ordinary source cache from the same address and guest port. */
	net.input(udp_frame(wlan_ip, alias, guest_port, sink_port));
	const auto ordinary_port = receive_reply(sink, true);
	require(ordinary_port != forward, "ordinary datagram used a different socket");
	warm_peer(net, peer, loopback, forward, alias, port);
	net.input(udp_frame(wlan_ip, alias, guest_port, port));
	require(receive_reply(peer, true) == forward, "port match beat source cache");
	net.input(udp_frame(wlan_ip, alias, guest_port, sink_port));
	require(receive_reply(sink, true) == ordinary_port, "unknown key uses ordinary path");
}

std::optional<std::uint32_t> non_loopback_address()
{
	ifaddrs *addresses = nullptr;
	requireSyscall(getifaddrs(&addresses) == 0, "read host interfaces");
	std::optional<std::uint32_t> result;
	for (const ifaddrs *entry = addresses; entry != nullptr; entry = entry->ifa_next) {
		if (entry->ifa_addr && entry->ifa_addr->sa_family == AF_INET &&
		    (entry->ifa_flags & (IFF_UP | IFF_LOOPBACK)) == IFF_UP) {
			const auto *address = reinterpret_cast<const sockaddr_in *>(entry->ifa_addr);
			result = ntohl(address->sin_addr.s_addr);
			break;
		}
	}
	freeifaddrs(addresses);
	return result;
}

void udp_mixed_peers(std::uint32_t remote)
{
	Network net{in_addr{htonl(alias)}, true};
	require(net.resolve(), "resolve gateway");
	const auto forward = add_forward(net, true, INADDR_ANY);
	const Socket local_peer{SOCK_DGRAM};
	const auto local_port = bind_socket(local_peer, loopback);
	const Socket remote_peer{SOCK_DGRAM};
	const auto remote_port = bind_socket(remote_peer, remote);
	warm_peer(net, local_peer, loopback, forward, alias, local_port);
	warm_peer(net, remote_peer, remote, forward, remote, remote_port);
	require(udp_status(net, forward).peer_count == 2, "mixed peers have separate entries");
	net.input(udp_frame(wlan_ip, remote, guest_port, remote_port));
	require(receive_reply(remote_peer, true) == forward, "alternate source matched remote peer");
	net.input(udp_frame(wlan_ip, alias, guest_port, local_port));
	require(receive_reply(local_peer, true) == forward, "alternate source matched loopback peer");
}

void udp_overlap(std::uint32_t remote)
{
	/* This alias exists only on the test instance. A routed datagram from
	 * that address and a loopback datagram now have the same guest key. */
	Network net{in_addr{htonl(remote)}, true};
	require(net.resolve(), "resolve DNS on the virtual subnet");
	const auto forward = add_forward(net, true, INADDR_ANY);
	const Socket first{SOCK_DGRAM};
	const auto port = bind_socket(first, loopback);
	const Socket second{SOCK_DGRAM};
	require(bind_socket(second, remote, port) == port, "share port across two client addresses");

	warm_peer(net, first, loopback, forward, remote, port);
	net.frames().clear();
	host_datagram(second, remote, forward);
	net.pump(1, 20);
	require(!guest_datagram(net, remote, port), "colliding second peer was dropped");
	auto status = udp_status(net, forward);
	require(status.peer_count == 1 && status.key_conflicts == 1, "count the key collision");
	net.input(udp_frame(guest_ip, remote, guest_port, port));
	require(receive_reply(first, true) == forward, "original peer kept its key");
	receive_reply(second, false);

	net.pump(240'000);
	warm_peer(net, second, remote, forward, remote, port);
	net.input(udp_frame(guest_ip, remote, guest_port, port));
	require(receive_reply(second, true) == forward, "key reused only after expiry");
	receive_reply(first, false);
}


void udp_peer_cap()
{
	Network net{in_addr{htonl(alias)}, true};
	require(net.resolve(), "resolve gateway");
	const auto forward = add_forward(net, true);
	std::vector<std::unique_ptr<Socket>> peers;
	std::array<std::uint16_t, 65> ports{};
	for (std::size_t index = 0; index < ports.size(); ++index) {
		if (index == 64) {
			/* Refresh the first peer so the second is now the oldest. */
			warm_peer(net, *peers[0], loopback, forward, alias, ports[0]);
		}
		auto peer = std::make_unique<Socket>(SOCK_DGRAM);
		ports[index] = bind_socket(*peer, loopback);
		warm_peer(net, *peer, loopback, forward, alias, ports[index]);
		peers.push_back(std::move(peer));
	}
	require(udp_status(net, forward).peer_count == 64, "peer table stays bounded");
	net.input(udp_frame(guest_ip, alias, guest_port, ports[0]));
	require(receive_reply(*peers[0], true) == forward, "refreshed peer kept its entry");
	net.input(udp_frame(guest_ip, alias, guest_port, ports[1]));
	receive_reply(*peers[1], false);
	net.input(udp_frame(guest_ip, alias, guest_port, ports.back()));
	require(receive_reply(*peers.back(), true) == forward, "newest peer was admitted");
}

} // namespace

int main(int argc, char **argv)
{
	require(argc == 2, "choose a hosted forward test");
	const std::string_view test{argv[1]};
	if (test == "retire-tcp")
		retire_listener(false);
	else if (test == "retire-udp")
		retire_listener(true);
	else if (test == "reset")
		reset_connections();
	else if (test == "cap")
		accepted_cap();
	else if (test == "cap-time-wait")
		accepted_cap_excludes_time_wait();
	else if (test == "idle")
		slow_timer();
	else if (test == "udp-rollback")
		udp_rollback();
	else if (test == "udp-cleanup")
		udp_cleanup();
	else if (test == "udp-loopback")
		udp_loopback();
	else if (test == "udp-alternate-source")
		udp_alternate_source();
	else if (test == "udp-peer-cap")
		udp_peer_cap();
	else if (test == "udp-mixed-peers" || test == "udp-overlap") {
		const auto remote = non_loopback_address();
		if (!remote) {
			std::puts("SKIP: no active non-loopback IPv4 address");
			return 77;
		}
		if (test == "udp-mixed-peers")
			udp_mixed_peers(*remote);
		else
			udp_overlap(*remote);
	} else
		uml::testing::fail("unknown hosted forward test");

	std::printf("PASS: %s\n", argv[1]);
	return 0;
}
