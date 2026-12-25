/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The guest's name server is answered by the host's system resolver, and the
 * guest's DNS never makes SLiRP open a host Internet socket: SLiRP's own proxy
 * would send each query to the host's first configured server, which on most
 * networks is a local-network router.
 *
 * The probe runs the provider with the resolver confined to
 * kDNSServiceInterfaceIndexLocalOnly, which answers from /etc/hosts and gives
 * an immediate negative answer for any other name, so it needs no network.
 * It checks UDP and TCP, the name server and the gateway address, a missing
 * name (NXDOMAIN, where the system itself says only "no such record"), the
 * refusals (a non-DNS TCP port is reset, a non-DNS datagram is dropped), guest
 * multicast, and a stop and reopen. The wire rules themselves are the unit
 * test network-dns-rules.
 *
 * The system resolver says "no such record" alike for a name that does not
 * exist and for one without a record of the asked type, so the resolver asks
 * an address question's other type once before it calls a name missing. The
 * probe registers a name with an A record only and one with an AAAA record
 * only in the system's local-only registry (NOERROR with no answer, not
 * NXDOMAIN), and each way the check can end is made and checked: a record or
 * an alias of the other type, "no such record", any other failure, a start
 * that fails, a start that finds the daemon gone, a deadline and a lost
 * connection while the check is out, a retransmission and a flood of missing
 * names meanwhile, no query of the system left behind on any of these paths,
 * and the questions the check does not apply to (the root name, another type
 * or class, an alias that was followed).
 *
 * While the host has no network path the system resolver says "no such
 * record" at once, and the guest must be told to try again instead. The
 * probe stands in for the path with the provider's state: a missing name is
 * NXDOMAIN while the path is usable, with SERVFAIL (and counted as
 * failed) while it is not, over UDP and TCP, a name with records is answered
 * in both states, an alias whose target has no record is one answer while the
 * path is usable and SERVFAIL without records while it is not (the aliases
 * alone are no address), and the state at the moment of the answer decides, not
 * the state when the query came in. An outage that was reported ends with the
 * provider's stop. A last part starts the system's monitor and checks that the
 * provider hears a report of that open, whichever path this host has, and that
 * one monitor serves the provider's life, across a stop and a reopen. The
 * system giving no monitor is made here too: the provider then makes another
 * at its next open, and keeps the one that works. What the state does to an
 * answer across a stop and a reopen is checked with a monitor that writes
 * nothing, the state being the probe's own: a monitor that works keeps an
 * outage across a stop, and one the system did not give does not.
 */
#include "dns_message.hpp"
#include "host_network_path_attempt.hpp"
#include "provider.hpp"
#include "slirp_tcp_harness.hpp"
#include "uml_slirp_net.h"

#include <dns_sd.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace slirp_harness;
using Address = std::array<std::uint8_t, 4>;
using Clock = std::chrono::steady_clock;
namespace dns = uml::network::dns;

constexpr Address name_server{10, 0, 2, 3};
constexpr Address gateway{10, 0, 2, 2};

int failures;

void fail(const char *label, const std::string &message)
{
	std::fprintf(stderr, "%s: %s\n", label, message.c_str());
	failures++;
}

std::vector<std::uint8_t> wire(const char *presentation)
{
	return dns::wire_name(presentation).value_or(std::vector<std::uint8_t>{});
}

std::vector<std::uint8_t> query_message(std::uint16_t id, const char *name,
					std::uint16_t type, bool edns = false,
					std::uint16_t klass = 1)
{
	std::vector<std::uint8_t> message(12, 0);
	put16(message, 0, id);
	put16(message, 2, 0x0100); /* RD */
	put16(message, 4, 1);
	put16(message, 10, edns ? 1 : 0);
	const auto encoded = wire(name);
	message.insert(message.end(), encoded.begin(), encoded.end());
	message.resize(message.size() + 4);
	put16(message, message.size() - 4, type);
	put16(message, message.size() - 2, klass);
	if (edns) {
		const std::uint8_t opt[] = {0, 0, 41, 0x04, 0xd0, 0, 0, 0, 0, 0, 0};
		message.insert(message.end(), std::begin(opt), std::end(opt));
	}
	return message;
}

std::vector<std::uint8_t> udp_frame(const Address &destination,
				    std::uint16_t source_port,
				    std::uint16_t destination_port,
				    const std::vector<std::uint8_t> &payload)
{
	const std::size_t udp_length = 8 + payload.size();
	std::vector<std::uint8_t> frame(14 + 20 + udp_length, 0);
	for (std::size_t index = 0; index < 6; ++index) {
		frame[index] = 0xff;
		frame[6 + index] = guest_mac[index];
	}
	put16(frame, 12, 0x0800);
	frame[14] = 0x45;
	put16(frame, 16, static_cast<std::uint16_t>(20 + udp_length));
	put16(frame, 20, 0x4000);
	frame[22] = 64;
	frame[23] = IPPROTO_UDP;
	for (std::size_t index = 0; index < 4; ++index) {
		frame[26 + index] = guest_ip[index];
		frame[30 + index] = destination[index];
	}
	put16(frame, 24, checksum_fold(checksum_add(0, &frame[14], 20)));
	put16(frame, 34, source_port);
	put16(frame, 36, destination_port);
	put16(frame, 38, static_cast<std::uint16_t>(udp_length));
	std::copy(payload.begin(), payload.end(), frame.begin() + 42);
	std::uint32_t sum = checksum_add(0, &frame[26], 8);
	sum += IPPROTO_UDP;
	sum += static_cast<std::uint32_t>(udp_length);
	sum = checksum_add(sum, &frame[34], udp_length);
	put16(frame, 40, checksum_fold(sum));
	return frame;
}

std::vector<std::uint8_t> tcp_data_frame(const Address &destination,
					 std::uint16_t source_port,
					 std::uint32_t seq, std::uint32_t ack,
					 std::uint8_t flags,
					 const std::vector<std::uint8_t> &payload)
{
	auto frame = tcp_frame(guest_ip, destination, source_port, 53, seq, ack,
			       flags, 65535, payload.size());
	std::copy(payload.begin(), payload.end(), frame.begin() + 54);
	put16(frame, 50, 0);
	std::uint32_t sum = checksum_add(0, &frame[26], 8);
	sum += IPPROTO_TCP;
	sum += static_cast<std::uint32_t>(frame.size() - 34);
	sum = checksum_add(sum, &frame[34], frame.size() - 34);
	put16(frame, 50, checksum_fold(sum));
	return frame;
}

std::vector<std::uint8_t> arp_request()
{
	std::vector<std::uint8_t> frame(42, 0);
	for (std::size_t index = 0; index < 6; ++index) {
		frame[index] = 0xff;
		frame[6 + index] = guest_mac[index];
		frame[22 + index] = guest_mac[index];
	}
	put16(frame, 12, 0x0806);
	put16(frame, 14, 1);
	put16(frame, 16, 0x0800);
	frame[18] = 6;
	frame[19] = 4;
	put16(frame, 20, 1);
	std::copy(guest_ip.begin(), guest_ip.end(), frame.begin() + 28);
	std::copy(gateway.begin(), gateway.end(), frame.begin() + 38);
	return frame;
}

class Guest final {
public:
	explicit Guest(uml::network::SlirpProvider &provider)
		: provider_(provider)
	{
	}

	bool send(const std::vector<std::uint8_t> &frame)
	{
		return provider_.write({reinterpret_cast<const std::byte *>(
						frame.data()),
					frame.size()}) == 0;
	}

	/* The next frame the provider delivers that `accept` takes. */
	template <class Accept>
	std::optional<std::vector<std::uint8_t>> receive(Accept accept,
							 int timeout_ms = 3000)
	{
		const auto deadline =
			Clock::now() + std::chrono::milliseconds{timeout_ms};
		std::array<std::byte, 2048> buffer{};
		while (Clock::now() < deadline) {
			const int length = provider_.read(buffer);
			if (length <= 0) {
				pollfd descriptor{provider_.irq_fd(), POLLIN, 0};
				(void)::poll(&descriptor, 1, 10);
				continue;
			}
			std::vector<std::uint8_t> frame(
				reinterpret_cast<const std::uint8_t *>(buffer.data()),
				reinterpret_cast<const std::uint8_t *>(buffer.data()) +
					length);
			if (accept(frame))
				return frame;
		}
		return std::nullopt;
	}

private:
	uml::network::SlirpProvider &provider_;
};

struct Reply {
	std::uint16_t id{};
	std::uint8_t rcode{};
	bool truncated{};
	std::uint16_t answers{};
	std::vector<std::uint8_t> message;
};

std::optional<Reply> parse_reply(const std::vector<std::uint8_t> &message)
{
	if (message.size() < 12 || (message[2] & 0x80) == 0)
		return std::nullopt;
	return Reply{get16(message, 0), static_cast<std::uint8_t>(message[3] & 0x0f),
		     (message[2] & 0x02) != 0, get16(message, 6), message};
}

/* A UDP DNS reply from `server`:53 to `port`. */
std::optional<Reply> udp_reply(const std::vector<std::uint8_t> &frame,
			       const Address &server, std::uint16_t port)
{
	if (frame.size() < 42 || get16(frame, 12) != 0x0800 ||
	    frame[23] != IPPROTO_UDP || get16(frame, 34) != 53 ||
	    get16(frame, 36) != port)
		return std::nullopt;
	for (std::size_t index = 0; index < 4; ++index)
		if (frame[26 + index] != server[index] ||
		    frame[30 + index] != guest_ip[index])
			return std::nullopt;
	return parse_reply({frame.begin() + 42, frame.end()});
}

bool has_loopback_answer(const Reply &reply)
{
	const std::uint8_t loopback[] = {0, 1, 0, 1, 0, 0, 0, 0, 0, 4,
					 127, 0, 0, 1};
	/* Type A, class IN, any TTL, RDLENGTH 4, 127.0.0.1. */
	for (std::size_t index = 0; index + sizeof(loopback) <= reply.message.size();
	     ++index) {
		bool match = true;
		for (std::size_t byte = 0; byte < sizeof(loopback); ++byte) {
			if (byte >= 4 && byte < 8)
				continue;
			if (reply.message[index + byte] != loopback[byte]) {
				match = false;
				break;
			}
		}
		if (match)
			return true;
	}
	return false;
}

void check_udp(uml::network::SlirpProvider &provider, Guest &guest)
{
	const auto internet = provider.internet_sockets_for_testing();
	std::uint16_t port = 40000;
	for (const auto &server : {name_server, gateway}) {
		const char *label = server == name_server ?
			"UDP to the name server" : "UDP to the gateway";
		++port;
		const std::uint16_t id = static_cast<std::uint16_t>(0x5100 + port);
		const auto started = Clock::now();
		if (!guest.send(udp_frame(server, port, 53,
					  query_message(id, "localhost", 1))))
			fail(label, "the provider refused the query");
		std::optional<Reply> reply;
		(void)guest.receive([&](const std::vector<std::uint8_t> &frame) {
			reply = udp_reply(frame, server, port);
			return reply.has_value();
		});
		if (!reply || reply->id != id || reply->rcode != 0 ||
		    !has_loopback_answer(*reply)) {
			fail(label, "localhost has no 127.0.0.1 answer");
			continue;
		}
		std::printf("%s: localhost answered in %lld ms\n", label,
			    static_cast<long long>(
				    std::chrono::duration_cast<
					    std::chrono::milliseconds>(
					    Clock::now() - started)
					    .count()));
	}

	const char *label = "a missing name";
	if (!guest.send(udp_frame(name_server, 40100, 53,
				  query_message(0x6200,
						"uml-dns-probe-missing.invalid",
						1))))
		fail(label, "the provider refused the query");
	std::optional<Reply> reply;
	(void)guest.receive([&](const std::vector<std::uint8_t> &frame) {
		reply = udp_reply(frame, name_server, 40100);
		return reply.has_value();
	});
	if (!reply || reply->answers != 0 ||
	    reply->rcode != dns::rcode_nxdomain)
		fail(label, "a name that does not exist is not NXDOMAIN");
	else
		std::printf("%s: rcode %u\n", label, reply->rcode);

	label = "guest multicast";
	const Address mdns{224, 0, 0, 251};
	const auto before_multicast = provider.internet_sockets_for_testing();
	if (!guest.send(udp_frame(mdns, 5353, 5353, query_message(0, "adb.example", 255))))
		fail(label, "the provider refused the datagram");
	std::this_thread::sleep_for(std::chrono::milliseconds{200});
	if (provider.internet_sockets_for_testing() != before_multicast)
		fail(label, "an mDNS datagram left the virtual link");

	label = "a datagram to another port";
	if (!guest.send(udp_frame(name_server, 40101, 123,
				  std::vector<std::uint8_t>(48, 0))))
		fail(label, "the provider refused the datagram");
	if (guest.receive([](const std::vector<std::uint8_t> &frame) {
		    return frame.size() > 42 && frame[23] == IPPROTO_UDP &&
			    get16(frame, 36) == 40101;
	    }, 300))
		fail(label, "it was answered");

	if (provider.internet_sockets_for_testing() != internet)
		fail("UDP", "the guest's DNS made SLiRP open a host Internet socket");

	/* The witness itself: a datagram SLiRP does handle, to the gateway's
	 * discard port, which it sends to host loopback, is counted. */
	label = "the socket witness";
	if (!guest.send(udp_frame(gateway, 40102, 9,
				  std::vector<std::uint8_t>(8, 0))))
		fail(label, "the provider refused the datagram");
	const auto deadline = Clock::now() + std::chrono::seconds{2};
	while (provider.internet_sockets_for_testing() == internet &&
	       Clock::now() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds{1});
	if (provider.internet_sockets_for_testing() == internet)
		fail(label, "a datagram SLiRP forwards was not counted");
}

/* One DNS-over-TCP exchange with `server`:53; returns the reply. With
 * `half_close` the guest sends its FIN with the query, as a client does that
 * shuts down its sending side and then reads. */
std::optional<Reply> tcp_exchange(Guest &guest, const Address &server,
				  std::uint16_t port,
				  const std::vector<std::uint8_t> &message,
				  bool half_close = false)
{
	const auto from_server = [&](const std::vector<std::uint8_t> &frame) {
		const auto segment = parse_tcp(frame);
		return segment && segment->source == server &&
			segment->source_port == 53 &&
			segment->destination_port == port;
	};
	std::uint32_t seq = 1000;
	if (!guest.send(tcp_frame(guest_ip, server, port, 53, seq, 0, tcp_syn,
				  65535)))
		return std::nullopt;
	const auto synack = guest.receive(from_server);
	if (!synack)
		return std::nullopt;
	const auto handshake = *parse_tcp(*synack);
	if ((handshake.flags & (tcp_syn | tcp_ack)) != (tcp_syn | tcp_ack))
		return std::nullopt;
	++seq;
	std::uint32_t ack = handshake.seq + 1;
	std::vector<std::uint8_t> framed;
	framed.push_back(static_cast<std::uint8_t>(message.size() >> 8));
	framed.push_back(static_cast<std::uint8_t>(message.size()));
	framed.insert(framed.end(), message.begin(), message.end());
	if (!guest.send(tcp_data_frame(server, port, seq, ack,
				       tcp_ack | tcp_psh |
					       (half_close ? tcp_fin : 0),
				       framed)))
		return std::nullopt;
	seq += static_cast<std::uint32_t>(framed.size()) + (half_close ? 1 : 0);

	std::vector<std::uint8_t> stream;
	while (stream.size() < 2 ||
	       stream.size() < 2U + get16(stream, 0)) {
		const auto frame = guest.receive(from_server);
		if (!frame)
			return std::nullopt;
		const auto segment = *parse_tcp(*frame);
		if ((segment.flags & tcp_rst) != 0)
			return std::nullopt;
		if (segment.payload == 0)
			continue;
		const std::size_t offset = frame->size() - segment.payload;
		stream.insert(stream.end(), frame->begin() + offset, frame->end());
		ack = segment.seq + static_cast<std::uint32_t>(segment.payload);
		(void)guest.send(tcp_frame(guest_ip, server, port, 53, seq, ack,
					   tcp_ack, 65535));
	}
	if (!half_close)
		(void)guest.send(tcp_frame(guest_ip, server, port, 53, seq, ack,
					   tcp_fin | tcp_ack, 65535));
	return parse_reply({stream.begin() + 2, stream.end()});
}

void check_tcp(uml::network::SlirpProvider &provider, Guest &guest)
{
	const auto internet = provider.internet_sockets_for_testing();
	std::uint16_t port = 41000;
	for (const auto &server : {name_server, gateway}) {
		const char *label = server == name_server ?
			"TCP to the name server" : "TCP to the gateway";
		const auto reply = tcp_exchange(guest, server, ++port,
						query_message(0x7300, "localhost", 1));
		if (!reply || reply->id != 0x7300 || reply->rcode != 0 ||
		    !has_loopback_answer(*reply))
			fail(label, "localhost has no 127.0.0.1 answer");
	}

	const char *label = "TCP half-close";
	const auto half = tcp_exchange(guest, name_server, ++port,
				       query_message(0x7301, "localhost", 1),
				       true);
	if (!half || half->id != 0x7301 || half->rcode != 0 ||
	    !has_loopback_answer(*half))
		fail(label, "a client that shut down its sending side got no answer");

	label = "DNS over TLS";
	if (!guest.send(tcp_frame(guest_ip, name_server, 41100, 853, 5000, 0,
				  tcp_syn, 65535)))
		fail(label, "the provider refused the SYN");
	const auto reset = guest.receive([](const std::vector<std::uint8_t> &frame) {
		const auto segment = parse_tcp(frame);
		return segment && segment->source_port == 853 &&
			segment->destination_port == 41100;
	});
	const auto segment = reset ? parse_tcp(*reset) : std::nullopt;
	if (!segment || segment->flags != (tcp_rst | tcp_ack) ||
	    segment->ack != 5001)
		fail(label, "port 853 of the name server is not reset");

	if (provider.internet_sockets_for_testing() != internet)
		fail("TCP", "the guest's DNS made SLiRP open a host Internet socket");
}

/* A UDP query to the name server, sent from `port`. */
bool send_query(Guest &guest, const char *name, std::uint16_t id,
		std::uint16_t port, std::uint16_t type = 1,
		std::uint16_t klass = 1)
{
	return guest.send(udp_frame(name_server, port, 53,
				    query_message(id, name, type, false, klass)));
}

/* The reply to the query `id` from `port`, if one comes in time. */
std::optional<Reply> receive_reply(Guest &guest, std::uint16_t id,
				   std::uint16_t port, int timeout_ms = 3000)
{
	std::optional<Reply> reply;
	(void)guest.receive([&](const std::vector<std::uint8_t> &frame) {
		reply = udp_reply(frame, name_server, port);
		return reply.has_value() && reply->id == id;
	}, timeout_ms);
	return reply;
}

/* A UDP query to the name server; the reply. */
std::optional<Reply> ask(Guest &guest, const char *name, std::uint16_t id,
			 std::uint16_t port, std::uint16_t type = 1,
			 std::uint16_t klass = 1, int timeout_ms = 3000)
{
	if (!send_query(guest, name, id, port, type, klass))
		return std::nullopt;
	return receive_reply(guest, id, port, timeout_ms);
}

/* "No such name": the answer for a name that does not exist. */
bool is_nxdomain(const std::optional<Reply> &reply)
{
	return reply && reply->answers == 0 &&
		reply->rcode == dns::rcode_nxdomain;
}

/* "No error, no records": a name that exists without the asked record. */
bool is_nodata(const std::optional<Reply> &reply)
{
	return reply && reply->answers == 0 &&
		reply->rcode == dns::rcode_noerror;
}

bool is_servfail(const std::optional<Reply> &reply)
{
	return reply && reply->answers == 0 &&
		reply->rcode == dns::rcode_servfail;
}

/* One record of the asked type: a name that exists with it. */
bool is_one_answer(const std::optional<Reply> &reply)
{
	return reply && reply->answers == 1 &&
		reply->rcode == dns::rcode_noerror;
}

bool has_answer_count(const std::optional<Reply> &reply, std::uint16_t answers,
		      std::uint16_t rcode)
{
	return reply && reply->answers == answers && reply->rcode == rcode;
}

bool has_loopback(const std::optional<Reply> &reply)
{
	return reply && reply->rcode == dns::rcode_noerror &&
		has_loopback_answer(*reply);
}

/* The names of the system resolver's local-only registry that the probe
 * fills. The registry takes a record only in the mDNS domain: a name under
 * .invalid, .test, .example, .localhost, .home.arpa, .lan, .internal or a real
 * domain is refused as a bad parameter, which is why these names are the
 * environment-portability allowlist entry of this file. */
constexpr const char *alias_name = "uml-dns-probe-alias.local";
constexpr const char *v4_only_name = "uml-dns-probe-v4only.local";
constexpr const char *v6_only_name = "uml-dns-probe-v6only.local";

/* One record in the system resolver's local-only registry, which stays while
 * the object lives. A CNAME to a name with no record makes a query for an
 * address of the alias get the alias, then "no such record"; an A record alone
 * makes a name that has no AAAA record, and the reverse. */
class LocalRecord final {
public:
	LocalRecord(const char *name, std::uint16_t type,
		    const std::vector<std::uint8_t> &data)
	{
		if (DNSServiceCreateConnection(&connection_) !=
		    kDNSServiceErr_NoError)
			return;
		if (DNSServiceRegisterRecord(
			    connection_, &record_, kDNSServiceFlagsUnique,
			    kDNSServiceInterfaceIndexLocalOnly, name, type,
			    kDNSServiceClass_IN,
			    static_cast<std::uint16_t>(data.size()),
			    data.data(), 120, &registered, this) !=
		    kDNSServiceErr_NoError)
			return;
		/* The daemon says so when the record is in. */
		const int descriptor = DNSServiceRefSockFD(connection_);
		const auto deadline = Clock::now() + std::chrono::seconds{5};
		while (!done_ && Clock::now() < deadline) {
			pollfd waiting{descriptor, POLLIN, 0};
			if (::poll(&waiting, 1, 100) > 0 &&
			    DNSServiceProcessResult(connection_) !=
				    kDNSServiceErr_NoError)
				break;
		}
	}
	LocalRecord(const LocalRecord &) = delete;
	LocalRecord &operator=(const LocalRecord &) = delete;
	~LocalRecord()
	{
		if (connection_ != nullptr)
			DNSServiceRefDeallocate(connection_);
	}
	[[nodiscard]] bool ok() const noexcept { return ok_; }

private:
	static void DNSSD_API registered(DNSServiceRef, DNSRecordRef,
					 DNSServiceFlags,
					 DNSServiceErrorType error,
					 void *context)
	{
		auto *self = static_cast<LocalRecord *>(context);
		self->ok_ = error == kDNSServiceErr_NoError;
		self->done_ = true;
	}

	DNSServiceRef connection_{};
	DNSRecordRef record_{};
	bool done_{};
	bool ok_{};
};

/* Changes the path from the resolver's thread, after the system has
 * answered and before the guest is. */
struct PathChange final {
	uml::platform::HostNetworkPathState *path{};
	bool usable{};
};

void change_path(void *context)
{
	const auto *change = static_cast<const PathChange *>(context);
	change->path->report(change->usable);
}

/* A missing name asks for a retry while the host has no network path, and is
 * NXDOMAIN while it has one; a name with records is answered
 * either way; and the state when the answer is made decides. */
void check_outage(uml::network::SlirpProvider &provider, Guest &guest)
{
	auto &path = provider.path_state_for_testing();
	const char *const missing = "uml-dns-probe-outage.invalid";
	std::uint16_t port = 42000;
	const auto before = provider.counters();
	const int failures_before = failures;
	if (!path.usable())
		fail("the path state", "it does not start usable");
	const LocalRecord alias{alias_name, kDNSServiceType_CNAME,
				wire("uml-dns-probe-target.invalid")};
	if (!alias.ok())
		fail("the alias record", "the system did not take it");

	const char *label = "a missing name with a path";
	if (!is_nxdomain(ask(guest, missing, 0x7a01, ++port)))
		fail(label, "a missing name is not NXDOMAIN");

	label = "an alias with no address, with a path";
	const auto aliased = ask(guest, alias_name, 0x7a0a, ++port);
	if (!aliased || aliased->rcode != dns::rcode_noerror ||
	    aliased->answers != 1)
		fail(label, "no answer that carries the alias");

	path.report(false);
	label = "an alias with no address, with no path";
	if (!is_servfail(ask(guest, alias_name, 0x7a0b, ++port)))
		fail(label, "the alias was passed on, or the guest was not told "
			    "to try again");
	label = "a missing name with no path";
	if (!is_servfail(ask(guest, missing, 0x7a02, ++port)))
		fail(label, "the guest was not told to try again");
	label = "a name with records and no path";
	if (!has_loopback(ask(guest, "localhost", 0x7a03, ++port)))
		fail(label, "localhost has no 127.0.0.1 answer");
	label = "a missing name over TCP with no path";
	if (!is_servfail(tcp_exchange(guest, name_server, ++port,
				      query_message(0x7a04, missing, 1))))
		fail(label, "the guest was not told to try again");
	label = "a name with records over TCP and no path";
	if (!has_loopback(tcp_exchange(guest, name_server, ++port,
				       query_message(0x7a05, "localhost", 1))))
		fail(label, "localhost has no 127.0.0.1 answer");

	path.report(true);
	label = "a missing name once the path is back";
	if (!is_nxdomain(ask(guest, missing, 0x7a06, ++port)))
		fail(label, "a missing name is not NXDOMAIN");
	label = "a missing name over TCP once the path is back";
	if (!is_nxdomain(tcp_exchange(guest, name_server, ++port,
				      query_message(0x7a07, missing, 1))))
		fail(label, "a missing name is not NXDOMAIN");

	/* The state at the answer decides: the system answers while the path is
	 * as it was, and the path changes before the guest is told. */
	PathChange change{&path, false};
	provider.set_dns_before_answer_for_testing(&change_path, &change);
	label = "a path lost as the answer is made";
	if (!is_servfail(ask(guest, missing, 0x7a08, ++port)))
		fail(label, "the state when the query came in decided");
	change.usable = true;
	label = "a path back as the answer is made";
	if (!is_nxdomain(ask(guest, missing, 0x7a09, ++port)))
		fail(label, "the state when the query came in decided");
	provider.set_dns_before_answer_for_testing(nullptr, nullptr);
	if (!path.usable())
		fail("the path state", "it was left in an outage");

	/* Each query is one outcome: an answer, or a failure the guest retries.
	 * Seven were answered (two names with records, an alias with a path, four
	 * missing names with a path) and four met the outage (an alias and three
	 * missing names). */
	const auto counts = provider.counters();
	const auto answered = counts.dns_answered - before.dns_answered;
	const auto failed = counts.dns_failed - before.dns_failed;
	if (answered != 7 || failed != 4 ||
	    counts.dns_policy_denied != before.dns_policy_denied ||
	    counts.dns_timed_out != before.dns_timed_out)
		fail("the counts", "answered " + std::to_string(answered) +
			", failed " + std::to_string(failed) +
			" for seven answers and four outages");
	if (failures == failures_before)
		std::puts("the guest is told to retry while the host has no path");
}

bool open_provider(uml::network::SlirpProvider &provider, Guest &guest)
{
	std::array<unsigned char, 6> mac{};
	unsigned int mtu = 0;
	provider.set_dns_interface_for_testing(kDNSServiceInterfaceIndexLocalOnly);
	if (provider.open(mac, mtu) != 0)
		return false;
	(void)guest.send(arp_request());
	(void)guest.receive([](const std::vector<std::uint8_t> &frame) {
		return frame.size() >= 14 && get16(frame, 12) == 0x0806;
	});
	return true;
}

/* The replies from the name server to `port` that arrive within `window_ms`. */
std::vector<Reply> replies_within(Guest &guest, std::uint16_t port,
				  int window_ms)
{
	std::vector<Reply> replies;
	const auto end = Clock::now() + std::chrono::milliseconds{window_ms};
	for (;;) {
		const auto left = std::chrono::duration_cast<
			std::chrono::milliseconds>(end - Clock::now()).count();
		if (left <= 0)
			break;
		std::optional<Reply> reply;
		if (!guest.receive([&](const std::vector<std::uint8_t> &frame) {
			    reply = udp_reply(frame, name_server, port);
			    return reply.has_value();
		    }, static_cast<int>(left)))
			break;
		replies.push_back(*reply);
	}
	return replies;
}

/* Waits for the resolver to have dropped `count` answers while they were held:
 * the query being waited on has reached the system. */
bool wait_dropped(uml::network::HostResolver &resolver, std::uint64_t count)
{
	const auto deadline = Clock::now() + std::chrono::seconds{3};
	while (resolver.answers_dropped_for_testing() < count) {
		if (Clock::now() >= deadline)
			return false;
		std::this_thread::sleep_for(std::chrono::milliseconds{2});
	}
	return true;
}

/* Waits for the resolver to have asked the system `count` sibling checks in
 * all: each of them is out, its entry listed and its verdict not in, from the
 * moment it is counted. */
bool wait_checks_out(uml::network::HostResolver &resolver, std::uint64_t count,
		     int timeout_ms = 3000)
{
	const auto deadline = Clock::now() + std::chrono::milliseconds{timeout_ms};
	while (resolver.siblings_started_for_testing() < count) {
		if (Clock::now() >= deadline)
			return false;
		std::this_thread::sleep_for(std::chrono::milliseconds{2});
	}
	return true;
}

/* Waits for the resolver to have recorded `count` answers of the system in
 * all, whether it has completed their questions or not. */
bool wait_replies(uml::network::HostResolver &resolver, std::uint64_t count)
{
	const auto deadline = Clock::now() + std::chrono::seconds{3};
	while (resolver.replies_for_testing() < count) {
		if (Clock::now() >= deadline)
			return false;
		std::this_thread::sleep_for(std::chrono::milliseconds{2});
	}
	return true;
}

/* A reply of the name server to whatever port it went to. */
std::optional<Reply> reply_to_any_port(const std::vector<std::uint8_t> &frame)
{
	if (frame.size() < 42)
		return std::nullopt;
	return udp_reply(frame, name_server, get16(frame, 36));
}

/* Waits for the resolver to hold no query of the system resolver. */
bool wait_idle(uml::network::HostResolver &resolver)
{
	const auto deadline = Clock::now() + std::chrono::milliseconds{1000};
	while (resolver.live_queries_for_testing() != 0) {
		if (Clock::now() >= deadline)
			return false;
		std::this_thread::sleep_for(std::chrono::milliseconds{2});
	}
	return true;
}

/* How long a row that registers a record from the resolver's thread waits for
 * its reply: longer than the registration and the resolver's own deadline take
 * together, so that a reply does come. */
constexpr int late_alias_ms = 20'000;

/* What a hook of the resolver's thread leaves in the system's registry: a CNAME
 * of a name, put there between the check's own two queries. */
struct LateAlias final {
	const char *name{};
	std::unique_ptr<LocalRecord> record;
	const char *target{"uml-dns-probe-target.invalid"};
};

void register_late_alias(void *context)
{
	auto *late = static_cast<LateAlias *>(context);
	late->record = std::make_unique<LocalRecord>(
		late->name, kDNSServiceType_CNAME, wire(late->target));
}

/* A record of the registry, tried again while the system still holds a record
 * of the name that its last owner has just let go. */
std::unique_ptr<LocalRecord> register_record(
	const char *name, std::uint16_t type,
	const std::vector<std::uint8_t> &data)
{
	std::unique_ptr<LocalRecord> record;
	const auto end = Clock::now() + std::chrono::seconds{3};
	do {
		record = std::make_unique<LocalRecord>(name, type, data);
		if (record->ok())
			break;
		std::this_thread::sleep_for(std::chrono::milliseconds{20});
	} while (Clock::now() < end);
	return record;
}

/* How the queries counted since the last look ended. */
class Tally final {
public:
	explicit Tally(uml::network::SlirpProvider &provider)
		: provider_(provider), before_(provider.counters())
	{
	}

	void expect(const char *label, std::uint64_t answered,
		    std::uint64_t failed, std::uint64_t timed_out = 0,
		    std::uint64_t policy_denied = 0)
	{
		const auto now = provider_.counters();
		const auto got_answered = now.dns_answered - before_.dns_answered;
		const auto got_failed = now.dns_failed - before_.dns_failed;
		const auto got_timed_out = now.dns_timed_out - before_.dns_timed_out;
		const auto got_denied =
			now.dns_policy_denied - before_.dns_policy_denied;
		if (got_answered != answered || got_failed != failed ||
		    got_timed_out != timed_out || got_denied != policy_denied)
			fail(label, "counted " + std::to_string(got_answered) +
				    " answered, " + std::to_string(got_failed) +
				    " failed, " + std::to_string(got_timed_out) +
				    " timed out, " + std::to_string(got_denied) +
				    " denied, not " + std::to_string(answered) +
				    ", " + std::to_string(failed) + ", " +
				    std::to_string(timed_out) + ", " +
				    std::to_string(policy_denied));
		before_ = now;
	}

private:
	uml::network::SlirpProvider &provider_;
	uml::network::NetworkCounts before_;
};

/* The system resolver says "no such record" for a name that does not exist as
 * for one without the asked record, and the resolver asks an address
 * question's other type once before it calls the name missing. Each end of
 * that check is made here, with the real system resolver where it can give it
 * and with the resolver's test hooks where it cannot (an answer that is late,
 * a failure of the check, a daemon that goes away while it is out). */
void check_missing_names(uml::network::SlirpProvider &provider, Guest &guest)
{
	auto &resolver = provider.resolver_for_testing();
	auto &path = provider.path_state_for_testing();
	const int failures_before = failures;
	const char *const missing = "uml-dns-probe-nx.invalid";
	std::uint16_t port = 43000;
	std::uint16_t id = 0x7c00;
	Tally tally{provider};

	/* A row ends with what it did: how many sibling checks it started, and
	 * that no query of the system resolver is left behind. */
	std::uint64_t started = resolver.siblings_started_for_testing();
	const auto row = [&](const char *label, bool ok, const char *wrong,
			     std::uint64_t checks) {
		if (!ok)
			fail(label, wrong);
		const auto now = resolver.siblings_started_for_testing();
		if (now - started != checks)
			fail(label, "the sibling check ran " +
				    std::to_string(now - started) +
				    " time(s), not " + std::to_string(checks));
		started = now;
		if (!wait_idle(resolver))
			fail(label, "a query of the system resolver was left "
				    "behind");
	};
	const auto over_tcp = [&](const char *name, std::uint16_t type) {
		return tcp_exchange(guest, name_server, ++port,
				    query_message(++id, name, type));
	};

	/* The name has no record when the system answers the question, and a
	 * CNAME of it when the check's own query goes out: the system, not an
	 * injected answer, gives the check an alias of the name, and the name
	 * exists. */
	{
		/* The resolver's thread stays in the hook for as long as the
		 * system takes to accept the record. The context outlives that
		 * thread, and is read only after a reply, which the thread
		 * sends once the hook has returned. */
		static LateAlias late{v6_only_name, nullptr};
		resolver.set_before_sibling_for_testing(&register_late_alias,
							&late);
		const auto reply = ask(guest, v6_only_name, ++id, ++port,
				       dns::type_a, 1, late_alias_ms);
		resolver.set_before_sibling_for_testing(nullptr, nullptr);
		if (!reply) {
			fail("a CNAME the system gives the check", "no reply");
			return;
		}
		if (!late.record || !late.record->ok())
			fail("a CNAME the system gives the check",
			     "the hook did not register it");
		row("a CNAME the system gives the check", is_nodata(reply),
		    "not NOERROR with no answer", 1);
		tally.expect("the counts of a CNAME the system gives the check",
			     1, 0);
		/* The name is registered again below. */
		late.record.reset();
	}

	const auto v4_only = register_record(v4_only_name, kDNSServiceType_A,
					     {192, 0, 2, 7});
	const auto v6_only = register_record(
		v6_only_name, kDNSServiceType_AAAA,
		{0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 7});
	const auto alias = register_record(
		alias_name, kDNSServiceType_CNAME,
		wire("uml-dns-probe-target.invalid"));
	if (!v4_only->ok() || !v6_only->ok() || !alias->ok()) {
		fail("the registry records", "the system did not take them");
		return;
	}

	/* The system resolver's own answers. */
	row("a missing name, A",
	    is_nxdomain(ask(guest, missing, ++id, ++port, dns::type_a)),
	    "not NXDOMAIN", 1);
	row("a missing name, AAAA",
	    is_nxdomain(ask(guest, missing, ++id, ++port, dns::type_aaaa)),
	    "not NXDOMAIN", 1);
	row("a missing name over TCP, A",
	    is_nxdomain(over_tcp(missing, dns::type_a)), "not NXDOMAIN", 1);
	row("a missing name over TCP, AAAA",
	    is_nxdomain(over_tcp(missing, dns::type_aaaa)), "not NXDOMAIN", 1);
	row("AAAA of a name with only an A record",
	    is_nodata(ask(guest, v4_only_name, ++id, ++port, dns::type_aaaa)),
	    "not NOERROR with no answer", 1);
	row("AAAA of a name with only an A record, over TCP",
	    is_nodata(over_tcp(v4_only_name, dns::type_aaaa)),
	    "not NOERROR with no answer", 1);
	row("A of a name with only an A record",
	    is_one_answer(ask(guest, v4_only_name, ++id, ++port, dns::type_a)),
	    "no record", 0);
	row("A of a name with only an AAAA record",
	    is_nodata(ask(guest, v6_only_name, ++id, ++port, dns::type_a)),
	    "not NOERROR with no answer", 1);
	row("A of a name with only an AAAA record, over TCP",
	    is_nodata(over_tcp(v6_only_name, dns::type_a)),
	    "not NOERROR with no answer", 1);
	row("AAAA of a name with only an AAAA record",
	    is_one_answer(ask(guest, v6_only_name, ++id, ++port,
			      dns::type_aaaa)),
	    "no record", 0);
	/* The root has neither address, and it exists. */
	row("A of the root name",
	    is_nodata(ask(guest, ".", ++id, ++port, dns::type_a)),
	    "not NOERROR with no answer", 0);
	tally.expect("the counts of the system's answers", 11, 0);

	/* What the check does not apply to. */
	row("TXT of a missing name",
	    is_nodata(ask(guest, missing, ++id, ++port, 16)),
	    "not NOERROR with no answer", 0);
	row("MX of a missing name",
	    is_nodata(ask(guest, missing, ++id, ++port, 15)),
	    "not NOERROR with no answer", 0);
	/* Class IN, answered "no such record" as the system would for the
	 * class that is no address's: the control for the next row. */
	resolver.inject_reply_error_for_testing(kDNSServiceErr_NoSuchRecord);
	row("class IN, answered no such record",
	    is_nxdomain(ask(guest, missing, ++id, ++port, dns::type_a)),
	    "not NXDOMAIN", 1);
	resolver.inject_reply_error_for_testing(kDNSServiceErr_NoSuchRecord);
	row("class CH, answered no such record",
	    is_nodata(ask(guest, missing, ++id, ++port, dns::type_a, 3)),
	    "not NOERROR with no answer", 0);
	/* A followed alias: were the check run for it, the sibling's answer
	 * that is armed here would turn it into NXDOMAIN. */
	resolver.inject_sibling_answer_for_testing(kDNSServiceErr_NoSuchRecord);
	row("A of an alias with no address",
	    is_one_answer(ask(guest, alias_name, ++id, ++port, dns::type_a)),
	    "no answer that carries the alias", 0);
	row("AAAA of an alias with no address",
	    is_one_answer(ask(guest, alias_name, ++id, ++port, dns::type_aaaa)),
	    "no answer that carries the alias", 0);
	resolver.inject_sibling_answer_for_testing(0);
	tally.expect("the counts of the questions it does not apply to", 6, 0);

	/* An answer of the check that the system does not give on request. */
	resolver.inject_sibling_answer_for_testing(0, dns::type_cname);
	row("an alias of the name as the check's answer",
	    is_nodata(ask(guest, missing, ++id, ++port, dns::type_a)),
	    "not NOERROR with no answer", 1);
	resolver.inject_sibling_answer_for_testing(0, dns::type_aaaa);
	row("a record of the other type as the check's answer",
	    is_nodata(ask(guest, missing, ++id, ++port, dns::type_a)),
	    "not NOERROR with no answer", 1);
	/* An alias of another name says nothing of this one: the system's own
	 * answer to the check, "no such record", decides. */
	resolver.inject_sibling_answer_for_testing(
		0, dns::type_cname, "uml-dns-probe-other.invalid");
	row("an alias of another name as the check's answer",
	    is_nxdomain(ask(guest, missing, ++id, ++port, dns::type_a)),
	    "not NXDOMAIN", 1);
	/* The system says "no such record" for a name that does not exist and
	 * is not known to say "no such name" for one: that is no fact about
	 * the name, and the question is answered as it was. */
	resolver.inject_sibling_answer_for_testing(kDNSServiceErr_NoSuchName);
	row("no such name as the check's answer",
	    is_nodata(ask(guest, missing, ++id, ++port, dns::type_a)),
	    "not NOERROR with no answer", 1);
	tally.expect("the counts of the check's answers", 4, 0);

	/* A failure of the check never makes the question one that failed. */
	for (const auto error : {kDNSServiceErr_NoMemory,
				 kDNSServiceErr_PolicyDenied,
				 kDNSServiceErr_Timeout}) {
		resolver.inject_sibling_answer_for_testing(error);
		row("a failure as the check's answer",
		    is_nodata(ask(guest, missing, ++id, ++port, dns::type_a)),
		    "not NOERROR with no answer", 1);
	}
	for (const auto error : {kDNSServiceErr_NoMemory,
				 kDNSServiceErr_NotPermitted}) {
		resolver.inject_sibling_submit_error_for_testing(error);
		row("a check that cannot start",
		    is_nodata(ask(guest, missing, ++id, ++port, dns::type_aaaa)),
		    "not NOERROR with no answer", 0);
	}
	tally.expect("the counts of the failed checks", 5, 0);
	/* The check finds the daemon gone: the question is answered as it was,
	 * and the resolver connects again for the next one. */
	resolver.inject_sibling_submit_error_for_testing(
		kDNSServiceErr_ServiceNotRunning);
	row("a check that finds the connection lost",
	    is_nodata(ask(guest, missing, ++id, ++port, dns::type_a)),
	    "not NOERROR with no answer", 0);
	row("a missing name after a lost connection",
	    is_nxdomain(ask(guest, missing, ++id, ++port, dns::type_a)),
	    "not NXDOMAIN", 1);
	tally.expect("the counts of a lost connection", 2, 0);

	/* The same, with a question still in flight that the system has not
	 * answered, and a second missing name whose answer comes in the batch
	 * of the first: the connection is lost for them all, so the second
	 * starts no check on it and is answered as it was, and the question in
	 * flight is lost with the connection. */
	{
		const char *const label =
			"a check that finds the connection lost, with others";
		const char *const second_missing =
			"uml-dns-probe-nx-second.invalid";
		const auto dropped = resolver.answers_dropped_for_testing();
		resolver.hold_answers_for_testing(true);
		const std::uint16_t flight_id = ++id;
		const std::uint16_t flight_port = ++port;
		if (!send_query(guest, v4_only_name, flight_id, flight_port) ||
		    !wait_dropped(resolver, dropped + 1))
			fail(label, "the question in flight never reached the "
				    "system");
		resolver.hold_answers_for_testing(false);
		resolver.hold_completions_for_testing(true);
		resolver.inject_sibling_submit_error_for_testing(
			kDNSServiceErr_ServiceNotRunning);
		const auto replies = resolver.replies_for_testing();
		const std::uint16_t first_id = ++id;
		const std::uint16_t first_port = ++port;
		const std::uint16_t second_id = ++id;
		const std::uint16_t second_port = ++port;
		if (!send_query(guest, missing, first_id, first_port) ||
		    !send_query(guest, second_missing, second_id, second_port,
				dns::type_aaaa) ||
		    !wait_replies(resolver, replies + 2))
			fail(label, "the system's answers did not come");
		resolver.hold_completions_for_testing(false);
		const auto first = receive_reply(guest, first_id, first_port);
		const auto second = receive_reply(guest, second_id, second_port);
		const auto flight = receive_reply(guest, flight_id, flight_port);
		row(label,
		    is_nodata(first) && is_nodata(second) && is_servfail(flight),
		    "not NOERROR twice and SERVFAIL for the question in flight",
		    0);
		tally.expect("the counts of a lost connection with others", 2,
			     1);
	}
	row("a missing name after a lost connection with others",
	    is_nxdomain(ask(guest, missing, ++id, ++port, dns::type_a)),
	    "not NXDOMAIN", 1);
	tally.expect("the counts after a lost connection with others", 1, 0);

	/* The deadline passes while the check is out: the answer the system
	 * gave stands, and the question is no failure and no timeout. */
	resolver.hold_sibling_answers_for_testing(true);
	resolver.set_deadline_for_testing(std::chrono::milliseconds{400});
	{
		const auto dropped = resolver.answers_dropped_for_testing();
		const auto begun = Clock::now();
		const auto reply = ask(guest, missing, ++id, ++port,
				       dns::type_a);
		const auto waited = std::chrono::duration_cast<
			std::chrono::milliseconds>(Clock::now() - begun);
		row("a deadline while the check is out", is_nodata(reply),
		    "not NOERROR with no answer", 1);
		/* The question is answered, so its check's query at the system
		 * is cancelled: the count of queries the resolver holds counts
		 * only those not yet deallocated. */
		row("a deadline cancels the query of the check at the system",
		    wait_idle(resolver) &&
			    resolver.live_queries_for_testing() == 0,
		    "the query of the check is still held", 0);
		if (waited < std::chrono::milliseconds{300})
			fail("a deadline while the check is out",
			     "the answer did not wait for the check");
		if (resolver.answers_dropped_for_testing() <= dropped)
			fail("a deadline while the check is out",
			     "the check never reached the system");
		tally.expect("the counts of a deadline during the check", 1, 0);
	}
	/* A retransmission of a question whose check is out is the same
	 * question, and the guest gets one answer. The check is out when the
	 * resolver has counted it, and the retransmission goes only then. */
	{
		const char *const label = "a retransmission while the check is out";
		resolver.set_deadline_for_testing(std::chrono::milliseconds{2000});
		++id;
		++port;
		const auto checks = resolver.siblings_started_for_testing();
		const bool sent = send_query(guest, missing, id, port);
		if (!sent || !wait_checks_out(resolver, checks + 1))
			fail(label, "the check never went out");
		const bool again = send_query(guest, missing, id, port);
		const auto replies = replies_within(guest, port, 3500);
		row(label,
		    again && replies.size() == 1 && is_nodata(replies.front()),
		    "not exactly one NOERROR answer", 1);
		tally.expect("the counts of a retransmission", 1, 0);
		resolver.set_deadline_for_testing(std::chrono::milliseconds{400});
	}
	resolver.hold_sibling_answers_for_testing(false);
	/* The deadline long after the verdict: nothing answers a second time. */
	resolver.set_deadline_for_testing(std::chrono::milliseconds{250});
	{
		++id;
		++port;
		const bool sent = send_query(guest, missing, id, port);
		const auto replies = replies_within(guest, port, 700);
		row("a deadline after the verdict",
		    sent && replies.size() == 1 && is_nxdomain(replies.front()),
		    "not exactly one NXDOMAIN answer", 1);
		tally.expect("the counts of an answer before its deadline", 1, 0);
	}
	resolver.set_deadline_for_testing(std::chrono::milliseconds{0});

	/* The daemon goes away while the check is out: the question is lost
	 * with every other, as before, and the resolver connects again. */
	resolver.hold_sibling_answers_for_testing(true);
	{
		const auto dropped = resolver.answers_dropped_for_testing();
		const std::uint16_t first_id = ++id;
		const std::uint16_t first_port = ++port;
		if (!send_query(guest, missing, first_id, first_port))
			fail("a lost connection while the check is out",
			     "the provider refused the query");
		if (!wait_dropped(resolver, dropped + 1))
			fail("a lost connection while the check is out",
			     "the check never reached the system");
		resolver.inject_submit_error_for_testing(
			kDNSServiceErr_ServiceNotRunning);
		const auto second = ask(guest, "localhost", ++id, ++port);
		const auto first = receive_reply(guest, first_id, first_port);
		row("a lost connection while the check is out",
		    is_servfail(first) && is_servfail(second),
		    "a question was not answered SERVFAIL", 1);
		tally.expect("the counts of a lost connection during the check",
			     0, 2);
	}
	resolver.hold_sibling_answers_for_testing(false);
	row("a missing name after a lost connection during the check",
	    is_nxdomain(ask(guest, missing, ++id, ++port, dns::type_a)),
	    "not NXDOMAIN", 1);
	tally.expect("the counts after a lost connection", 1, 0);

	/* A flood of missing names: the table's limit bounds the questions in
	 * flight, a check adds no entry to it, and each question is answered
	 * once, the ones the table refused at once. */
	{
		constexpr std::size_t limit = 4;
		constexpr std::size_t flood = 40;
		provider.set_dns_pending_limit_for_testing(limit);
		resolver.hold_sibling_answers_for_testing(true);
		resolver.set_deadline_for_testing(std::chrono::milliseconds{3000});
		std::vector<std::uint16_t> ports;
		const auto checks = resolver.siblings_started_for_testing();
		for (std::size_t index = 0; index < flood; ++index) {
			const auto name = "uml-dns-probe-flood-" +
				std::to_string(index) + ".invalid";
			ports.push_back(++port);
			if (!send_query(guest, name.c_str(), ++id, ports.back()))
				fail("a flood of missing names",
				     "the provider refused a query");
			/* The table is full when the first `limit` have their
			 * checks out; the rest come to a full table. */
			if (index + 1 == limit &&
			    !wait_checks_out(resolver, checks + limit, 2000))
				fail("a flood of missing names",
				     "the checks never went out");
		}
		std::size_t refused = 0;
		std::size_t waited_on = 0;
		std::size_t other = 0;
		std::size_t replies = 0;
		const auto end = Clock::now() + std::chrono::seconds{8};
		while (replies < flood && Clock::now() < end) {
			std::optional<Reply> reply;
			if (!guest.receive([&](const std::vector<std::uint8_t>
							       &frame) {
				    reply = reply_to_any_port(frame);
				    return reply.has_value();
			    }, 4500))
				break;
			++replies;
			if (is_servfail(reply))
				++refused;
			else if (is_nodata(reply))
				++waited_on;
			else
				++other;
		}
		const auto spare = replies_within(guest, ports.front(), 100);
		row("a flood of missing names",
		    replies == flood && refused == flood - limit &&
			    waited_on == limit && other == 0 && spare.empty(),
		    "not one answer each, the table's limit in flight",
		    limit);
		tally.expect("the counts of a flood", limit, flood - limit);
		provider.set_dns_pending_limit_for_testing(0);
		resolver.hold_sibling_answers_for_testing(false);
		resolver.set_deadline_for_testing(std::chrono::milliseconds{0});
	}

	/* The deadline passes with the check out while the host has no path:
	 * the guest is told to try again and the count says the query failed,
	 * not that it timed out. */
	resolver.hold_sibling_answers_for_testing(true);
	resolver.set_deadline_for_testing(std::chrono::milliseconds{400});
	path.report(false);
	row("a deadline while the check is out, with no path",
	    is_servfail(ask(guest, missing, ++id, ++port, dns::type_a)),
	    "the guest was not told to try again", 1);
	path.report(true);
	resolver.hold_sibling_answers_for_testing(false);
	resolver.set_deadline_for_testing(std::chrono::milliseconds{0});
	tally.expect("the counts of a deadline during the check, no path", 0,
		     1);

	/* The host without a path: the check changes nothing the guest is
	 * told. A name that has the other type is "no such record" for the
	 * question, which the guest is told to retry like any other, and a
	 * name with the asked record is answered. */
	path.report(false);
	row("AAAA of a name with only an A record, with no path",
	    is_servfail(ask(guest, v4_only_name, ++id, ++port, dns::type_aaaa)),
	    "the guest was not told to try again", 1);
	row("A of a name with only an A record, with no path",
	    is_one_answer(ask(guest, v4_only_name, ++id, ++port, dns::type_a)),
	    "no record", 0);
	row("a missing name, A, with no path",
	    is_servfail(ask(guest, missing, ++id, ++port, dns::type_a)),
	    "the guest was not told to try again", 1);
	row("a missing name over TCP, AAAA, with no path",
	    is_servfail(over_tcp(missing, dns::type_aaaa)),
	    "the guest was not told to try again", 1);
	path.report(true);
	tally.expect("the counts without a path", 1, 3);

	if (!path.usable())
		fail("the path state", "it was left in an outage");
	if (failures == failures_before)
		std::puts("a missing name is NXDOMAIN, a name without the asked "
			  "record is not");
}

/* A stop with the check out leaves no query of the system resolver behind and
 * answers no one. */
void check_stop_during_check(uml::network::SlirpProvider &provider,
			     Guest &guest)
{
	const char *label = "a stop while the check is out";
	auto &resolver = provider.resolver_for_testing();
	resolver.hold_sibling_answers_for_testing(true);
	const auto dropped = resolver.answers_dropped_for_testing();
	const bool sent = send_query(guest, "uml-dns-probe-stop.invalid",
				     0x7d01, 44001);
	if (!sent || !wait_dropped(resolver, dropped + 1))
		fail(label, "the check never reached the system");
	if (resolver.live_queries_for_testing() != 1)
		fail(label, "the question does not hold one query of the "
			    "system resolver");
	provider.stop();
	if (resolver.live_queries_for_testing() != 0)
		fail(label, "a query of the system resolver outlived the stop");
	if (!replies_within(guest, 44001, 200).empty())
		fail(label, "a question was answered after the stop");
	resolver.hold_sibling_answers_for_testing(false);
	if (!open_provider(provider, guest)) {
		fail(label, "the provider did not reopen");
		return;
	}
	if (!is_nxdomain(ask(guest, "uml-dns-probe-stop.invalid", 0x7d02, 44002)))
		fail(label, "a missing name after the reopen is not NXDOMAIN");
}

/* Without a socket path for DNS over TCP, a connection to port 53 is reset
 * like one to any other port: SLiRP, with its own proxy off, would connect to
 * the literal address on the host's network. */
void check_tcp_without_stream(uml::network::SlirpProvider &provider,
			      Guest &guest)
{
	const auto internet = provider.internet_sockets_for_testing();
	std::uint16_t port = 41200;
	for (const auto &server : {name_server, gateway}) {
		const char *label = server == name_server ?
			"TCP without a stream socket, name server" :
			"TCP without a stream socket, gateway";
		++port;
		if (!guest.send(tcp_frame(guest_ip, server, port, 53, 7000, 0,
					  tcp_syn, 65535)))
			fail(label, "the provider refused the SYN");
		const auto answer = guest.receive(
			[&](const std::vector<std::uint8_t> &frame) {
				const auto segment = parse_tcp(frame);
				return segment && segment->source == server &&
					segment->source_port == 53 &&
					segment->destination_port == port;
			});
		const auto segment = answer ? parse_tcp(*answer) : std::nullopt;
		if (!segment || segment->flags != (tcp_rst | tcp_ack) ||
		    segment->ack != 7001)
			fail(label, "port 53 is not reset");
	}
	if (provider.internet_sockets_for_testing() != internet)
		fail("TCP without a stream socket",
		     "SLiRP opened a host Internet socket");
}

/* An outage that was reported is over when the provider stops: a reopen whose
 * monitor has not reported yet (none runs here) is answered as a host with a
 * path is. */
void check_reopen_after_outage(uml::network::SlirpProvider &provider,
			       Guest &guest)
{
	const char *label = "a reopen after an outage";
	auto &path = provider.path_state_for_testing();
	path.report(false);
	provider.stop();
	if (!open_provider(provider, guest)) {
		fail(label, "the provider did not reopen");
		return;
	}
	if (!path.usable())
		fail(label, "the reopened provider starts in the old outage");
	if (!is_nxdomain(ask(guest, "uml-dns-probe-reopen.invalid", 0x7a0c,
			     42200)))
		fail(label, "a missing name was not NXDOMAIN");
}

/* Ends the provider's monitor: an open that no monitor is asked for drops the
 * one it holds, and the state is the one of a host with a path again. */
void drop_path_monitor(uml::network::SlirpProvider &provider, Guest &guest)
{
	const char *label = "a dropped path monitor";
	auto &path = provider.path_state_for_testing();
	/* What the monitor reported last, written here as the system would. */
	path.report(false);
	provider.set_path_monitor_for_testing(false);
	if (!open_provider(provider, guest)) {
		fail(label, "the provider did not open");
		return;
	}
	if (provider.path_monitor_for_testing() != nullptr)
		fail(label, "the provider kept a monitor that was no longer asked "
			    "for");
	if (!path.usable())
		fail(label, "the last report of a dropped monitor stayed the state");
	provider.stop();
}

/* The provider starts the system's monitor at open() and hears its report of
 * that open, whichever path this host has, and the one monitor serves its life.
 * What the report says is the host's own and may move at any moment, so only
 * that it arrives and how many monitors were made are checked here; what the
 * state does to an answer is checked with a monitor that writes nothing. */
void check_path_monitor(uml::network::SlirpProvider &provider, Guest &guest)
{
	const char *label = "the system's path monitor";
	provider.set_path_monitor_for_testing(true);
	const auto made_before = provider.path_monitors_made_for_testing();
	/* A report that counts is one of this open: the earlier reports here
	 * were made by the probe itself. */
	const auto reports_before = provider.path_state_for_testing().reports();
	if (!open_provider(provider, guest)) {
		fail(label, "the provider did not open");
		provider.set_path_monitor_for_testing(false);
		return;
	}
	auto &path = provider.path_state_for_testing();
	const auto deadline = Clock::now() + std::chrono::seconds{10};
	while (path.reports() == reports_before && Clock::now() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds{5});
	if (path.reports() == reports_before) {
		fail(label, "the system did not report the path");
	} else {
		std::printf("%s: the host's path is %s\n", label,
			    path.usable() ? "usable" : "down");
		/* A guest's restart stops and opens the provider again, and the
		 * monitor lives on. */
		provider.stop();
		if (!open_provider(provider, guest))
			fail(label, "the provider did not reopen");
		else if (provider.path_monitors_made_for_testing() !=
			 made_before + 1)
			fail(label, "the monitor was made again at the reopen");
	}
	provider.stop();
	drop_path_monitor(provider, guest);
}

/* A monitor that reports nothing, for a check that writes the state itself as
 * the system would: the only writer is the probe. It says it failed when it was
 * made to. */
class ControlledMonitor final : public uml::platform::HostNetworkPathMonitor {
public:
	explicit ControlledMonitor(bool failed) : failed_(failed) {}
	[[nodiscard]] bool failed() const noexcept override { return failed_; }

private:
	const bool failed_;
};

/* While a monitor that works lives, a stop does not end an outage it reported
 * (a guest's restart stops and opens the provider again): a reopen still tells
 * a guest to retry, until a report says the path is back. A monitor the system
 * gave no monitor reports nothing, so a stop ends an outage as with no monitor
 * at all. */
void check_state_across_a_restart(uml::network::SlirpProvider &provider,
				  Guest &guest)
{
	const char *label = "the state across a restart";
	auto &path = provider.path_state_for_testing();
	provider.set_path_monitor_for_testing(true);
	provider.set_path_monitor_factory_for_testing(
		[](uml::platform::HostNetworkPathState &) {
			return std::make_unique<ControlledMonitor>(false);
		});
	const auto made_before = provider.path_monitors_made_for_testing();
	if (!open_provider(provider, guest)) {
		fail(label, "the provider did not open");
	} else {
		path.report(false);
		if (!is_servfail(ask(guest, "uml-dns-probe-monitor.invalid",
				     0x7a10, 42100)))
			fail(label, "a missing name was not told to retry");
		provider.stop();
		if (path.usable())
			fail(label, "the stop ended an outage that a monitor which "
				    "works keeps");
		if (!open_provider(provider, guest)) {
			fail(label, "the provider did not reopen");
		} else {
			if (!is_servfail(ask(guest, "uml-dns-probe-monitor.invalid",
					     0x7a11, 42101)))
				fail(label, "a reopen during an outage did not tell "
					    "a guest to retry");
			path.report(true);
			if (!is_nxdomain(ask(guest, "uml-dns-probe-monitor.invalid",
					     0x7a12, 42102)))
				fail(label, "a path that is back did not end the "
					    "outage");
			if (provider.path_monitors_made_for_testing() !=
			    made_before + 1)
				fail(label, "the monitor was made again at the "
					    "reopen");
		}
	}
	provider.stop();
	drop_path_monitor(provider, guest);

	provider.set_path_monitor_for_testing(true);
	provider.set_path_monitor_factory_for_testing(
		[](uml::platform::HostNetworkPathState &) {
			return std::make_unique<ControlledMonitor>(true);
		});
	if (!open_provider(provider, guest)) {
		fail(label, "the provider did not open with a failed monitor");
	} else {
		path.report(false);
		provider.stop();
		if (!path.usable())
			fail(label, "the stop kept an outage that a monitor the "
				    "system did not give cannot end");
	}
	provider.stop();
	provider.set_path_monitor_factory_for_testing({});
	drop_path_monitor(provider, guest);
}

/* The system's creation fails for the first monitor only. */
std::atomic<int> system_creations;

bool only_the_first_system_creation_fails()
{
	return system_creations.fetch_add(1) != 0;
}

/* The system gives the provider no path monitor at its first open: the monitor
 * says so (nothing waits for its report), the next open makes another, whose
 * report arrives, and that one, which works, is kept however often the provider
 * stops and opens. */
void check_a_monitor_the_system_did_not_give(
	uml::network::SlirpProvider &provider, Guest &guest)
{
	const char *label = "a path monitor the system did not give";
	auto &path = provider.path_state_for_testing();
	system_creations = 0;
	provider.set_path_monitor_factory_for_testing(
		[](uml::platform::HostNetworkPathState &state) {
			return uml::platform::makeAppleHostNetworkPathMonitor(
				state, only_the_first_system_creation_fails);
		});
	provider.set_path_monitor_for_testing(true);
	const auto made_before = provider.path_monitors_made_for_testing();
	if (!open_provider(provider, guest)) {
		fail(label, "the provider did not open");
		provider.set_path_monitor_factory_for_testing({});
		provider.set_path_monitor_for_testing(false);
		return;
	}
	const auto *first = provider.path_monitor_for_testing();
	const auto deadline = Clock::now() + std::chrono::seconds{10};
	while (first != nullptr && !first->failed() && Clock::now() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds{5});
	if (first == nullptr || !first->failed())
		fail(label, "a monitor the system did not give did not say so");
	provider.stop();
	/* The stop reports too, in place of a monitor that never will: only a
	 * report after it is the new monitor's, which has asked the system by
	 * then. */
	const auto reports_at_reopen = path.reports();
	if (!open_provider(provider, guest)) {
		fail(label, "the provider did not reopen");
	} else {
		const auto report_deadline = Clock::now() + std::chrono::seconds{10};
		while (path.reports() == reports_at_reopen &&
		       Clock::now() < report_deadline)
			std::this_thread::sleep_for(std::chrono::milliseconds{5});
		if (path.reports() == reports_at_reopen)
			fail(label, "the reopen did not make another monitor");
		if (system_creations.load() != 2)
			fail(label, "the system was not asked a second time");
		const auto *second = provider.path_monitor_for_testing();
		if (second == nullptr || second->failed())
			fail(label, "the reopen did not hold a monitor that works");
		/* A monitor that works stays, as at every stop and reopen. */
		provider.stop();
		if (!open_provider(provider, guest))
			fail(label, "the provider did not reopen again");
		else if (provider.path_monitors_made_for_testing() !=
				 made_before + 2 ||
			 system_creations.load() != 2)
			fail(label, "a monitor that works was made again");
	}
	provider.stop();
	provider.set_path_monitor_factory_for_testing({});
	drop_path_monitor(provider, guest);
}

/* Where the resolver bound its DNS-over-TCP socket, for the log of a run on a
 * device or in the Simulator. */
void report_stream(const char *label, uml::network::SlirpProvider &provider)
{
	auto &resolver = provider.resolver_for_testing();
	std::printf("%s: DNS over TCP %s\n", label,
		    resolver.streams_available() ?
			    resolver.stream_path().c_str() : "is unavailable");
}

bool starts_with(const std::string &text, const std::string &prefix)
{
	return text.compare(0, prefix.size(), prefix) == 0;
}

/* The socket for DNS over TCP goes where $TMPDIR names, when that leaves room
 * in sun_path (an iOS device's container tmp does), and in a shorter
 * directory when it does not (an iOS Simulator's does not). */
void check_stream_directory(uml::network::SlirpProvider &provider, Guest &guest,
			    const char *label, const std::string &directory,
			    bool expect_inside)
{
	::setenv("TMPDIR", directory.c_str(), 1);
	if (!open_provider(provider, guest)) {
		fail(label, "the provider did not open");
		return;
	}
	report_stream(label, provider);
	auto &resolver = provider.resolver_for_testing();
	if (!resolver.streams_available())
		fail(label, "the resolver has no DNS-over-TCP listener");
	else if (starts_with(resolver.stream_path(), directory) != expect_inside)
		fail(label, expect_inside ?
			"the socket is not in $TMPDIR" :
			"the socket is in a directory too long for sun_path");
	else if (resolver.stream_path().size() >= sizeof(sockaddr_un::sun_path))
		fail(label, "the socket path does not fit sun_path");
	check_tcp(provider, guest);
	provider.stop();
}

/* A Unix socket's name left in the file system, as a killed process leaves. */
void leave_socket(const std::string &path)
{
	sockaddr_un address{};
	address.sun_family = AF_UNIX;
	std::strncpy(address.sun_path, path.c_str(), sizeof(address.sun_path) - 1);
	const int descriptor = ::socket(AF_UNIX, SOCK_STREAM, 0);
	if (descriptor < 0)
		return;
	(void)::bind(descriptor, reinterpret_cast<sockaddr *>(&address),
		     sizeof(address));
	(void)::close(descriptor);
}

/* The pid of a process that has exited and been collected. */
pid_t exited_process()
{
	const pid_t child = ::fork();
	if (child == 0)
		::_exit(0);
	int status = 0;
	if (child > 0)
		(void)::waitpid(child, &status, 0);
	return child;
}

bool exists(const std::string &path)
{
	struct stat details{};
	return ::lstat(path.c_str(), &details) == 0;
}

/* A run killed outright leaves its DNS-over-TCP socket. The next run in that
 * directory removes it, and nothing else: not a live process's socket, not a
 * file that is no socket, not another name. */
void check_abandoned_streams(uml::network::SlirpProvider &provider,
			     Guest &guest)
{
	const char *label = "a killed run's DNS-over-TCP socket";
	char base[] = "/tmp/uml-dns-probe.XXXXXX";
	if (::mkdtemp(base) == nullptr) {
		fail(label, "no scratch directory");
		return;
	}
	const std::string directory = std::string(base) + "/";
	const std::string prefix{uml::network::dns_stream_prefix};
	const pid_t dead = exited_process();
	const pid_t other_dead = exited_process();
	const auto stale = directory + prefix + std::to_string(dead);
	const auto live = directory + prefix + std::to_string(::getppid());
	const auto regular = directory + prefix + std::to_string(other_dead);
	const auto unrelated = directory + "mconsole";
	leave_socket(stale);
	leave_socket(live);
	leave_socket(unrelated);
	(void)::close(::open(regular.c_str(), O_CREAT | O_WRONLY, 0600));

	::setenv("TMPDIR", directory.c_str(), 1);
	if (!open_provider(provider, guest)) {
		fail(label, "the provider did not open");
	} else {
		const std::string own = provider.resolver_for_testing().stream_path();
		if (exists(stale))
			fail(label, "the socket of a process that exited was kept");
		if (!exists(live))
			fail(label, "the socket of a live process was removed");
		if (!exists(regular))
			fail(label, "a file that is no socket was removed");
		if (!exists(unrelated))
			fail(label, "a socket of another name was removed");
		if (!starts_with(own, directory) || !exists(own))
			fail(label, "the run has no socket of its own");
		provider.stop();
		if (exists(own))
			fail(label, "the run's socket outlived it");
	}
	std::error_code ignored;
	std::filesystem::remove_all(base, ignored);
}

/* A name of the link's service discovery does not exist for the name server,
 * whatever the registry holds for it: the system, which would ask the local
 * network, is not asked. A host name of the link is looked up as before. */
void check_service_names(uml::network::SlirpProvider &provider, Guest &guest)
{
	auto &resolver = provider.resolver_for_testing();
	const char *const type_name = "_uml-probe._tcp.local.";
	const char *const instance = "one._uml-probe._tcp.local.";
	const char *const host = "uml-dns-probe-host.local.";
	const char *const to_service = "uml-dns-probe-to-service.local.";
	const char *const late_to_service = "uml-dns-probe-late.local.";
	constexpr std::uint16_t type_ptr = 12;
	constexpr std::uint16_t type_srv = 33;
	std::uint16_t port = 45000;
	std::uint16_t id = 0x7e00;
	const auto over_tcp = [&](const char *name, std::uint16_t type) {
		return tcp_exchange(guest, name_server, ++port,
				    query_message(++id, name, type));
	};
	const auto pointer = register_record(type_name, kDNSServiceType_PTR,
					     wire(instance));
	const auto address = register_record(host, kDNSServiceType_A,
					     {192, 0, 2, 9});
	const auto alias = register_record(to_service, kDNSServiceType_CNAME,
					   wire(type_name));
	if (!pointer->ok() || !address->ok() || !alias->ok()) {
		fail("the registry records of services",
		     "the system did not take them");
		return;
	}

	const auto asked = resolver.replies_for_testing();
	const auto unasked = [&](const char *label, bool ok) {
		if (!ok)
			fail(label, "not NXDOMAIN with no answer");
		if (resolver.replies_for_testing() != asked)
			fail(label, "the system resolver was asked");
	};
	unasked("a service type",
		is_nxdomain(ask(guest, type_name, ++id, ++port, type_ptr)));
	unasked("a service type over TCP",
		is_nxdomain(over_tcp(type_name, type_ptr)));
	unasked("a service type in capitals",
		is_nxdomain(ask(guest, "_UML-PROBE._TCP.LOCAL.", ++id, ++port,
				type_ptr)));
	unasked("an instance of a type",
		is_nxdomain(ask(guest, instance, ++id, ++port, type_srv)));
	unasked("the list of types",
		is_nxdomain(ask(guest, "_services._dns-sd._udp.local.", ++id,
				++port, type_ptr)));

	if (!has_answer_count(
		    ask(guest, host, ++id, ++port, dns::type_a), 1,
		    dns::rcode_noerror))
		fail("a host name of the link", "not its one record");

	/* An alias that leads to a service name ends there: the alias, and no
	 * such name. */
	if (!has_answer_count(ask(guest, to_service, ++id, ++port, type_ptr), 1,
			      dns::rcode_nxdomain))
		fail("an alias of a service type", "not NXDOMAIN with the alias");
	if (!has_answer_count(over_tcp(to_service, dns::type_a), 1,
			      dns::rcode_nxdomain))
		fail("an alias of a service type, A over TCP",
		     "not NXDOMAIN with the alias");

	/* The same alias given to the sibling check. */
	static LateAlias late{late_to_service, nullptr, type_name};
	resolver.set_before_sibling_for_testing(&register_late_alias, &late);
	const auto reply = ask(guest, late_to_service, ++id, ++port,
			       dns::type_a, 1, late_alias_ms);
	resolver.set_before_sibling_for_testing(nullptr, nullptr);
	if (!reply) {
		fail("an alias of a service type given to the check",
		     "no reply");
		return;
	}
	if (!late.record || !late.record->ok())
		fail("an alias of a service type given to the check",
		     "the hook did not register it");
	if (!is_nxdomain(reply))
		fail("an alias of a service type given to the check",
		     "not NXDOMAIN");
	if (!wait_idle(resolver))
		fail("the service names",
		     "a query of the system resolver was left behind");
}

} // namespace

int main()
{
	const char *original = std::getenv("TMPDIR");
	const std::string saved_directory = original != nullptr ? original : "";
	uml::network::SlirpProvider provider;
	Guest guest{provider};

	if (!open_provider(provider, guest)) {
		std::fprintf(stderr, "the provider did not open\n");
		return 1;
	}
	if (!provider.resolver_for_testing().streams_available())
		fail("TCP", "the resolver has no DNS-over-TCP listener");
	report_stream(saved_directory.empty() ? "default $TMPDIR (unset)" :
			      "default $TMPDIR", provider);
	check_udp(provider, guest);
	check_tcp(provider, guest);
	check_outage(provider, guest);
	check_missing_names(provider, guest);
	check_service_names(provider, guest);
	check_stop_during_check(provider, guest);
	check_reopen_after_outage(provider, guest);

	/* A guest restart: the resolver comes back with the link. */
	provider.stop();
	if (!open_provider(provider, guest)) {
		std::fprintf(stderr, "the provider did not reopen\n");
		return 1;
	}
	check_udp(provider, guest);
	provider.stop();
	check_path_monitor(provider, guest);
	check_a_monitor_the_system_did_not_give(provider, guest);
	check_state_across_a_restart(provider, guest);

	provider.set_dns_streams_unavailable_for_testing(true);
	if (open_provider(provider, guest)) {
		if (provider.resolver_for_testing().streams_available())
			fail("TCP without a stream socket",
			     "a listener exists though no path was offered");
		check_tcp_without_stream(provider, guest);
		provider.stop();
	} else {
		fail("TCP without a stream socket", "the provider did not open");
	}
	provider.set_dns_streams_unavailable_for_testing(false);

	/* An iOS device's container tmp is 89 bytes and the socket's name fits
	 * it; the Simulator's is about 164 and does not. */
	char base[] = "/tmp/uml-dns-probe.XXXXXX";
	if (::mkdtemp(base) == nullptr) {
		fail("stream directory", "no scratch directory");
	} else {
		const std::string container = std::string(base) + "/" +
			std::string(52, 't') + "/";
		if (::mkdir((container.substr(0, container.size() - 1)).c_str(),
			    0700) != 0)
			fail("stream directory", "no container directory");
		else
			check_stream_directory(provider, guest,
					       "a container tmp that fits",
					       container, true);
		std::error_code ignored;
		std::filesystem::remove_all(base, ignored);
	}
	check_stream_directory(provider, guest, "a container tmp too long",
			       "/" + std::string(150, 'l') + "/tmp/", false);
	check_abandoned_streams(provider, guest);

	if (original != nullptr)
		::setenv("TMPDIR", saved_directory.c_str(), 1);
	else
		::unsetenv("TMPDIR");

	if (failures != 0) {
		std::fprintf(stderr, "%d DNS check(s) failed\n", failures);
		return 1;
	}
	std::puts("guest DNS is answered by the system resolver");
	return 0;
}
