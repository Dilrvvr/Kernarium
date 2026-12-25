// SPDX-License-Identifier: GPL-2.0-or-later
// The management console's reply send, cut out of the series' topics
// (test_darwin_mconsole_suspend.py), on real Darwin sockets: a reset left on
// the console costs no reply and doubles none, and a reply on a connected
// socket takes no address.
#include "../reset_sockets.hpp"

#include <cstdio>
#include <string>

extern "C" ssize_t test_send(int, const void *, size_t, const sockaddr *,
	socklen_t);

// The sends of mconsole_send(), counted. They can be made to report a reset
// instead of sending.
static int sends;
static int connected_sends;
static int resets_to_report;

extern "C" ssize_t test_sendto(int fd, const void *reply, size_t len, int flags,
	const sockaddr *to, socklen_t to_len)
{
	sends++;
	if (resets_to_report > 0) {
		resets_to_report--;
		errno = ECONNRESET;
		return -1;
	}
	return sendto(fd, reply, len, flags, to, to_len);
}

extern "C" ssize_t test_connected_send(int fd, const void *reply, size_t len,
	int flags)
{
	sends++;
	connected_sends++;
	if (resets_to_report > 0) {
		resets_to_report--;
		errno = ECONNRESET;
		return -1;
	}
	return send(fd, reply, len, flags);
}

static std::string received(int fd)
{
	char buffer[64];
	const ssize_t length = recv(fd, buffer, sizeof(buffer), MSG_DONTWAIT);
	return length < 0 ? std::string{} :
		std::string(buffer, static_cast<size_t>(length));
}

int main()
{
	const int console = bound_socket("console");
	const int client = bound_socket("client");
	const sockaddr_un to = socket_name("client");
	const auto reply = [&](const char *text) {
		sends = 0;
		return test_send(console, text, std::strlen(text),
			reinterpret_cast<const sockaddr *>(&to), sizeof(to));
	};
	assert(reply("first") == 5 && sends == 1 && received(client) == "first");
	leave_reset(console);
	assert(reply("second") == 6 && sends == 2);
	assert(received(client) == "second" && received(client).empty());
	assert(taken_error(console) == 0);
	// A reply is sent again once, however long the reset lasts.
	resets_to_report = 8;
	assert(reply("again") < 0 && errno == ECONNRESET && sends == 2);
	assert(received(client).empty());
	resets_to_report = 0;
	// No other failure is sent again: a client that closed, and one whose
	// name is gone too.
	close(client);
	assert(reply("third") < 0 && errno == ECONNREFUSED && sends == 1);
	unlink("client");
	assert(reply("third") < 0 && errno == ENOENT && sends == 1);
	assert(connected_sends == 0);
	close(console);
	unlink("console");
	// The socket the host passes in is connected, so no reply names an address,
	// and a reset is answered the same way. One thread, so no send meets another.
	int pair[2];
	assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) == 0);
	const auto passed = [&](const char *text) {
		sends = 0;
		connected_sends = 0;
		return test_send(pair[0], text, std::strlen(text), nullptr, 0);
	};
	assert(passed("tagged") == 6 && sends == 1 && connected_sends == 1);
	assert(received(pair[1]) == "tagged");
	resets_to_report = 1;
	assert(passed("after") == 5 && sends == 2 && connected_sends == 2);
	assert(received(pair[1]) == "after" && received(pair[1]).empty());
	close(pair[0]);
	close(pair[1]);
	std::puts("PASS a reply with a left reset is sent once, again for a reset only");
}
