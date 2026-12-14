// SPDX-License-Identifier: GPL-2.0-or-later
// The management console's reply send, cut out of the series' topic
// (test_darwin_mconsole_suspend.py), on real Darwin sockets: a reset left on
// the console costs no reply and doubles none.
#include "../reset_sockets.hpp"

#include <cstdio>
#include <string>

extern "C" ssize_t test_send(int, const void *, size_t, const sockaddr *,
	socklen_t);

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
		return test_send(console, text, std::strlen(text),
			reinterpret_cast<const sockaddr *>(&to), sizeof(to));
	};
	assert(reply("first") == 5 && received(client) == "first");
	leave_reset(console);
	assert(reply("second") == 6);
	assert(received(client) == "second" && received(client).empty());
	assert(taken_error(console) == 0);
	close(client);
	unlink("client");
	assert(reply("third") < 0 && errno != ECONNRESET);
	close(console);
	unlink("console");
	std::puts("PASS a reply with a left reset is sent once");
}
