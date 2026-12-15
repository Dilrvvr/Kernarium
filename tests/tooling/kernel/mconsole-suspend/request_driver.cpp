// SPDX-License-Identifier: GPL-2.0-or-later
// The receive of the socket the host passes in, cut out of the series' topic,
// on real Darwin sockets with one sender: a request is taken only whole, with
// an identifier that a request has.
#include "request.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(condition)                                                   \
	do {                                                               \
		if (!(condition)) {                                        \
			std::fprintf(stderr, "FAIL %s:%d %s\n", __FILE__,  \
				__LINE__, #condition);                     \
			std::exit(1);                                      \
		}                                                          \
	} while (0)

namespace {

struct Tagged {
	mconsole_request request;
	std::uint32_t id;
};

static_assert(sizeof(mconsole_request) == 524U && sizeof(Tagged) == 528U);

Tagged make(std::uint32_t id)
{
	Tagged datagram {};
	datagram.request.magic = 0xcafebabeU;
	datagram.request.version = 3U;
	datagram.request.len = 3U;
	std::memcpy(datagram.request.data, "mem", 3U);
	datagram.id = id;
	return datagram;
}

} // namespace

int main()
{
	int pair[2] {-1, -1};
	CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) == 0);
	CHECK(test_take_socket(pair[1]) == 0);
	CHECK(fcntl(pair[1], F_SETFL, fcntl(pair[1], F_GETFL) | O_NONBLOCK) == 0);
	mc_request request {};

	/* Nothing to read. */
	CHECK(test_take_request(pair[1], &request) == 0);

	/* A whole request, as the host sends it. */
	auto datagram = make(5U);
	CHECK(send(pair[0], &datagram, sizeof(datagram), 0) == sizeof(datagram));
	CHECK(test_take_request(pair[1], &request) == 1);
	CHECK(request.passed == 1 && request.id == 5U);
	CHECK(request.len == static_cast<int>(sizeof(request.request)));
	CHECK(request.request.version == 3U && request.request.len == 3U);
	CHECK(std::memcmp(request.request.data, "mem", 3U) == 0);

	/* A request without the identifier. */
	CHECK(send(pair[0], &datagram, sizeof(datagram.request), 0) ==
		sizeof(datagram.request));
	CHECK(test_take_request(pair[1], &request) == 0);
	/* Cut short. */
	CHECK(send(pair[0], &datagram, 100, 0) == 100);
	CHECK(test_take_request(pair[1], &request) == 0);
	/* With half an identifier. */
	datagram = make(0x01020304U);
	CHECK(send(pair[0], &datagram, sizeof(datagram.request) + 2U, 0) ==
		static_cast<ssize_t>(sizeof(datagram.request) + 2U));
	CHECK(test_take_request(pair[1], &request) == 0);
	/* With the greeting's identifier, which no request has. */
	datagram = make(0U);
	CHECK(send(pair[0], &datagram, sizeof(datagram), 0) == sizeof(datagram));
	CHECK(test_take_request(pair[1], &request) == 0);
	/* Longer than a request and its identifier. */
	std::array<char, 600> longer {};
	std::memcpy(longer.data(), &datagram, sizeof(datagram));
	const auto tagged = make(9U);
	std::memcpy(longer.data(), &tagged, sizeof(tagged));
	CHECK(send(pair[0], longer.data(), longer.size(), 0) ==
		static_cast<ssize_t>(longer.size()));
	CHECK(test_take_request(pair[1], &request) == 0);

	/* None of that cost the next request its place. */
	datagram = make(UINT32_MAX);
	CHECK(send(pair[0], &datagram, sizeof(datagram), 0) == sizeof(datagram));
	CHECK(test_take_request(pair[1], &request) == 1 && request.id == UINT32_MAX);

	(void)close(pair[0]);
	(void)close(pair[1]);
	std::puts("PASS a request on the socket the host passes in is taken only whole");
	return 0;
}
