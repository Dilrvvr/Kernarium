// SPDX-License-Identifier: GPL-2.0-or-later
// Datagram sockets as the guest's console uses them, for the kernel harnesses
// that run on real Darwin sockets. Names are relative to the working directory.
#pragma once

#include <cassert>
#include <cerrno>
#include <cstring>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

inline sockaddr_un socket_name(const char *name)
{
	sockaddr_un address{};
	address.sun_family = AF_UNIX;
	assert(std::strlen(name) < sizeof(address.sun_path));
	std::strcpy(address.sun_path, name);
	return address;
}

inline int bound_socket(const char *name)
{
	unlink(name);
	const int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
	const sockaddr_un address = socket_name(name);
	assert(fd >= 0 && bind(fd, reinterpret_cast<const sockaddr *>(&address),
		sizeof(address)) == 0);
	return fd;
}

// Leaves ECONNRESET on `fd', as a reply's socket closing while the reply is
// being sent does.
inline void leave_reset(int fd)
{
	const int peer = bound_socket("peer");
	const sockaddr_un address = socket_name("peer");
	assert(connect(fd, reinterpret_cast<const sockaddr *>(&address),
		sizeof(address)) == 0);
	close(peer);
	unlink("peer");
}

inline bool polls_readable(int fd)
{
	pollfd waiting{fd, POLLIN, 0};
	assert(poll(&waiting, 1, 0) >= 0);
	return (waiting.revents & (POLLIN | POLLHUP | POLLERR)) != 0;
}

// Takes the pending error of `fd', 0 for none.
inline int taken_error(int fd)
{
	int error = 0;
	socklen_t length = sizeof(error);
	assert(getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) == 0);
	return error;
}
