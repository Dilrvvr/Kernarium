// SPDX-License-Identifier: GPL-2.0-or-later
// mconsole_take_socket() of the series' topic on real Darwin sockets: it takes
// the connected Unix datagram socket that the host passes in and nothing else.
#include "request.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstdio>
#include <initializer_list>
#include <cstdlib>
#include <netinet/in.h>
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

int main()
{
	int pair[2] {-1, -1};
	CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) == 0);
	CHECK(test_take_socket(pair[1]) == 0);

	/* A stream socket, and a datagram socket with no peer. */
	int stream[2] {-1, -1};
	CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, stream) == 0);
	CHECK(test_take_socket(stream[0]) == -EINVAL);
	const int alone = socket(AF_UNIX, SOCK_DGRAM, 0);
	CHECK(alone >= 0);
	CHECK(test_take_socket(alone) < 0);

	/* A datagram socket that is connected, to an address that is not a Unix
	 * socket's: connecting a datagram socket sends nothing. */
	const int inet = socket(AF_INET, SOCK_DGRAM, 0);
	CHECK(inet >= 0);
	sockaddr_in peer {};
	peer.sin_family = AF_INET;
	peer.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	peer.sin_port = htons(9);
	CHECK(connect(inet, reinterpret_cast<sockaddr *>(&peer), sizeof(peer)) == 0);
	CHECK(test_take_socket(inet) == -EINVAL);

	/* A descriptor that is not open. */
	CHECK(test_take_socket(-1) < 0);

	for (const int descriptor : {pair[0], pair[1], stream[0], stream[1], alone, inet})
		(void)close(descriptor);
	std::puts("PASS the socket the host passes in is a connected Unix datagram socket");
	return 0;
}
