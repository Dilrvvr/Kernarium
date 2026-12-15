// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "platform/descriptor.hpp"
#include "require.hpp"
#include "start_descriptors.hpp"

#include <array>
#include <cerrno>
#include <cstdio>
#include <poll.h>
#include <libproc.h>
#include <span>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace uml::testing {

inline int open_descriptor_count()
{
	// A fixed buffer suffices for these processes. Fail on possible truncation.
	std::array<proc_fdinfo, 512> descriptors{};
	const int bytes = proc_pidinfo(getpid(), PROC_PIDLISTFDS, 0,
		descriptors.data(), sizeof(descriptors));
	require(bytes > 0 && static_cast<std::size_t>(bytes) < sizeof(descriptors),
		"could not count the test process's descriptors");
	return bytes / static_cast<int>(sizeof(proc_fdinfo));
}

inline bool peer_closed(int peer)
{
	pollfd event{.fd = peer, .events = POLLIN, .revents = 0};
	char byte{};
	return poll(&event, 1, 1000) == 1 &&
		recv(peer, &byte, 1, MSG_PEEK | MSG_DONTWAIT) == 0;
}

/* Verify the socket itself: the transferred number may have been reused
 * independently by a different thread by the time the run returns. */
inline int refused_device_run(uml_emulator *emulator,
	std::span<const char *const> arguments,
	const char *const environment[] = nullptr,
	void (*before_run)() = nullptr)
{
	std::array<platform::UniqueDescriptor, 2> peers;
	emulator::StartDescriptors descriptors;
	std::vector<std::string> device_arguments;
	for (std::size_t index = 0; index < peers.size(); ++index) {
		int sockets[2]{};
		require(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0,
			"could not open the device socketpair");
		peers[index].reset(sockets[0]);
		descriptors.append_virtio(device_arguments,
			platform::UniqueDescriptor{sockets[1]}, index + 1);
	}
	std::vector<const char *> argv(arguments.begin(), arguments.end());
	for (const auto &argument : device_arguments)
		argv.push_back(argument.c_str());
	if (before_run != nullptr)
		before_run();
	const int status = emulator::run_with_descriptors(emulator,
		static_cast<int>(argv.size()), argv.data(), environment,
		std::move(descriptors));
	for (const auto &peer : peers)
		require(peer_closed(peer.get()), "a refused run retained a device socket");
	return status;
}

} // namespace uml::testing
