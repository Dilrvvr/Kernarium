// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "guest_console.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace uml::device {

/* A request that is not waited for, or is waited for only briefly, has at
 * least this long to be answered before the host gives the reply up. */
inline constexpr std::chrono::milliseconds console_reply_wait {
	std::chrono::seconds {2}};

enum class ConsoleResult {
	/* Nothing was sent: no console was reachable, or its queue had no room. */
	not_sent,
	/* Nothing was sent: an earlier request is still waiting for its reply. */
	busy,
	/* No complete reply arrived by the deadline. */
	pending,
	accepted,
	/* A part of the reply carried the error flag. */
	rejected,
	/* A datagram is no reply of the kind the guest's driver sends: shorter than
	 * its header, longer than a reply can be, or advertising more text than it
	 * carries. What it said cannot be trusted either way. */
	malformed,
};

/*
 * The host's side of one guest run's management console. However many requests
 * the host makes, the guest has one socket to answer, and no request opens or
 * closes a socket of the host's, which a Darwin host needs.
 *
 * A kernel that takes the socket pair made by open_pair() says so over it, and
 * then every request carries an identifier that its reply echoes (protocol 3),
 * so requests may be outstanding together and a late reply names the request it
 * answers. A run stays on the pair once a kernel has greeted on it, and on the
 * path once the host has opened a client there: a greeting that comes after is
 * not taken.
 *
 * Any other kernel binds its console at the location's path (protocol 2, which
 * has no identifier). There the host keeps one bound and connected socket and
 * sends a request only when no earlier one is still owed a reply, with one
 * exception: the wake that aborts a suspend, whose reply ("running") no reply
 * to a suspend can be. The socket is replaced only when a reply has not come in
 * its time, or when the console at the path is no longer the one it was made
 * for. A request that asked to wait for its reply, sent on a socket replaced
 * after the wait for the earlier one, is still waited for a short while.
 *
 * send() is for one thread at a time. receive() may run beside it and beside
 * other receive() calls.
 */
class ConsoleChannel final {
public:
	using Clock = std::chrono::steady_clock;
	using Deadline = Clock::time_point;

	/* A request that was sent, and what has arrived of its reply. */
	struct Pending;

	struct Sent final {
		/* not_sent or busy when there is no request. */
		ConsoleResult result;
		std::shared_ptr<Pending> request;
	};

	ConsoleChannel();
	~ConsoleChannel();

	ConsoleChannel(const ConsoleChannel &) = delete;
	ConsoleChannel &operator=(const ConsoleChannel &) = delete;

	/* Makes the socket pair for a guest about to start, once, and returns the
	 * guest's descriptor, which the channel owns and closes with itself.
	 * Negative when no pair could be made. */
	[[nodiscard]] int open_pair() noexcept;

	/* Sends `command`. `deadline` bounds the wait for room in the console's
	 * queue and, on a kernel without identifiers, the wait for an earlier
	 * request's reply; a deadline that has passed waits for neither. */
	[[nodiscard]] Sent send(const GuestConsoleLocation &location,
		std::string_view command, Deadline deadline);

	/* Collects the reply to `request`, waiting until `deadline` for it as a
	 * whole, every part of a multipart reply included. A deadline that has
	 * passed only takes what has arrived. The parts that arrived stay with the
	 * request, text and error flag both, so a later call delivers a reply that
	 * was not complete. `response` takes nothing until it is. */
	[[nodiscard]] ConsoleResult receive(Pending &request, std::string &response,
		Deadline deadline);

	/* The host has given the reply up: it is no longer waited for before
	 * another request is sent. */
	void give_up(Pending &request) noexcept;

private:
	class PathClient;

	[[nodiscard]] Sent send_pair(std::unique_lock<std::mutex> &lock,
		std::string_view command, Deadline deadline);
	[[nodiscard]] Sent send_path(std::unique_lock<std::mutex> &lock,
		const GuestConsoleLocation &location, std::string_view command,
		Deadline deadline, Deadline entered);
	[[nodiscard]] bool connect_path(const GuestConsoleLocation &location);
	/* Closes the path socket; nothing owed to it can arrive any more. */
	void drop_path(std::unique_lock<std::mutex> &lock) noexcept;
	/* Sends one datagram, waiting for room until `deadline`. Zero when it
	 * was sent, else the error. */
	[[nodiscard]] int transmit(std::unique_lock<std::mutex> &lock,
		int descriptor, const void *datagram, std::size_t size,
		Deadline deadline);
	[[nodiscard]] int descriptor() const noexcept;
	void take_greeting() noexcept;
	/* Routes every datagram that has arrived; false when none had. */
	bool drain() noexcept;
	void route(const char *datagram, std::size_t size) noexcept;
	void finish(Pending &request, ConsoleResult result) noexcept;
	/* Waits for input, or for the thread that reads it to have read it. */
	void wait_for_input(std::unique_lock<std::mutex> &lock, Deadline deadline);

	std::mutex mutex_;
	std::condition_variable changed_;
	/* One thread polls the socket, and the others wait for what it reads. */
	bool reading_ {false};
	/* The path socket is about to be closed: no thread starts to poll it. */
	bool replacing_ {false};
	/* Sent and not yet answered. */
	std::vector<std::shared_ptr<Pending>> outstanding_;
	int pair_host_ {-1};
	int pair_guest_ {-1};
	/* The guest said it took the pair. */
	bool paired_ {false};
	std::uint32_t next_id_ {1U};
	std::unique_ptr<PathClient> path_;
};

} // namespace uml::device
