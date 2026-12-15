// SPDX-License-Identifier: GPL-2.0-or-later

#include "console_channel.hpp"

#include "sockets/socket_paths.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <optional>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>

namespace uml::device {

namespace {

/* arch/um/drivers/mconsole.h. A request without an identifier is what every
 * kernel takes; only a kernel that took the socket pair is sent one with. */
constexpr std::uint32_t consoleMagic = 0xcafebabeU;
constexpr std::uint32_t untaggedVersion = 2U;
constexpr std::uint32_t taggedVersion = 3U;
constexpr std::size_t maximumData = 512U;
/* The identifier of the guest's greeting, which no request has. */
constexpr std::uint32_t greetingId = 0U;

struct Request final {
	std::uint32_t magic;
	std::uint32_t version;
	std::uint32_t length;
	std::array<char, maximumData> data;
};

struct TaggedRequest final {
	Request request;
	std::uint32_t id;
};

/* A reply's header, which its text follows. A tagged reply has the identifier
 * of the request it answers between the two. */
struct ReplyHeader final {
	std::uint32_t error;
	std::uint32_t more;
	std::uint32_t length;
};

static_assert(sizeof(Request) == 524U && sizeof(TaggedRequest) == 528U &&
	sizeof(ReplyHeader) == 12U);

constexpr std::size_t untaggedHeader = sizeof(ReplyHeader);
constexpr std::size_t taggedHeader = untaggedHeader + sizeof(std::uint32_t);
/* One byte more than any reply is long, so that a datagram that is longer,
 * which recv would cut to fit, shows. */
using Datagram = std::array<char, taggedHeader + maximumData + 1U>;

/* Room for the replies of a command that sends many before they are read. */
constexpr int socketBuffer = 64 * 1024;
/* A request that finds no room in the console's queue tries again at this
 * interval, within its own reply wait. */
constexpr std::chrono::milliseconds sendRetryPause {2};
/* A thread polls the socket for this long at most before it looks again, so
 * that a socket about to be replaced is soon left. */
constexpr std::chrono::milliseconds readSlice {1000};
/* A request that asked for a reply and was sent on a socket that had just been
 * replaced for an unanswered one waits at least this long for it, or as long as
 * its caller allowed if that is less: the wait for the earlier reply took what
 * its caller allowed, and none of it was spent on this request. */
constexpr std::chrono::milliseconds replyFloor {250};

/* A client socket's identifier is this many hexadecimal digits, so the widest
 * reply path is known before any request is sent. */
constexpr std::size_t clientIdDigits = 8U;
std::atomic_uint32_t nextClientId;

[[nodiscard]] bool fillAddress(sockaddr_un &address, const std::string &path)
{
	if (path.size() >= sizeof(address.sun_path))
		return false;
	address = {};
	address.sun_family = AF_UNIX;
	std::memcpy(address.sun_path, path.c_str(), path.size() + 1U);
	return true;
}

[[nodiscard]] bool setUpSocket(int descriptor) noexcept
{
	const int enabled = 1;
	return ::fcntl(descriptor, F_SETFD, FD_CLOEXEC) == 0 &&
		::setsockopt(descriptor, SOL_SOCKET, SO_NOSIGPIPE, &enabled,
			sizeof(enabled)) == 0 &&
		::setsockopt(descriptor, SOL_SOCKET, SO_RCVBUF, &socketBuffer,
			sizeof(socketBuffer)) == 0 &&
		::setsockopt(descriptor, SOL_SOCKET, SO_SNDBUF, &socketBuffer,
			sizeof(socketBuffer)) == 0;
}

[[nodiscard]] bool noRoom(int error) noexcept
{
	return error == ENOBUFS || error == EAGAIN;
}

} // namespace

struct ConsoleChannel::Pending final {
	std::uint32_t id {};
	bool suspend {};
	bool wake {};
	/* Until then the reply is waited for before anything else is sent on a
	 * socket without identifiers. */
	Deadline window {};
	/* The reply is waited for until then at least, whatever deadline a
	 * receive is given; unset when there is no such floor. */
	Deadline reply_by {};
	/* The parts of the reply that have arrived, and whether any carried the
	 * error flag. */
	std::string partial;
	bool rejected {};
	std::string response;
	std::optional<ConsoleResult> outcome;
	/* A datagram that is no reply arrived and no receive has said so yet. */
	bool malformed {};
	/* The socket the reply would have come to is closed. */
	bool lost {};
};

/*
 * The one socket the host talks to a console at a path through. Darwin does not
 * autobind a Unix datagram socket, so it is bound next to the console for the
 * guest to answer it, and it is connected, so that a send neither connects nor
 * disconnects it.
 */
class ConsoleChannel::PathClient final {
public:
	[[nodiscard]] static std::unique_ptr<PathClient> open(
		const GuestConsoleLocation &location, const struct stat &console)
	{
		std::array<char, clientIdDigits + 1U> id {};
		(void)std::snprintf(id.data(), id.size(), "%08x",
			static_cast<unsigned int>(nextClientId.fetch_add(
				1U, std::memory_order_relaxed)));
		auto client = std::make_unique<PathClient>();
		client->path_ = location.client_prefix + id.data();
		client->device_ = console.st_dev;
		client->inode_ = console.st_ino;
		sockaddr_un own {};
		sockaddr_un peer {};
		if (!fillAddress(own, client->path_) ||
		    !fillAddress(peer, location.console))
			return nullptr;
		(void)::unlink(client->path_.c_str());
		client->descriptor_ = ::socket(AF_UNIX, SOCK_DGRAM, 0);
		if (client->descriptor_ < 0 || !setUpSocket(client->descriptor_) ||
		    ::bind(client->descriptor_, reinterpret_cast<sockaddr *>(&own),
			    sizeof(own)) != 0)
			return nullptr;
		/* A terminating signal would otherwise leave the socket, and with
		 * it the run's directory. */
		try {
			auto guard = std::make_unique<SocketPath>(client->path_);
			guard->adopt();
			client->guard_ = std::move(guard);
		} catch (...) {
		}
		if (::connect(client->descriptor_,
			    reinterpret_cast<sockaddr *>(&peer), sizeof(peer)) != 0)
			return nullptr;
		return client;
	}

	PathClient() = default;

	~PathClient()
	{
		if (descriptor_ >= 0)
			::close(descriptor_);
		guard_.reset();
		if (!path_.empty())
			(void)::unlink(path_.c_str());
	}

	PathClient(const PathClient &) = delete;
	PathClient &operator=(const PathClient &) = delete;

	[[nodiscard]] int descriptor() const noexcept { return descriptor_; }

	/* Whether the socket at the console's path is still the one this client
	 * was connected to. */
	[[nodiscard]] bool reaches(const struct stat &console) const noexcept
	{
		return console.st_dev == device_ && console.st_ino == inode_;
	}

private:
	int descriptor_ {-1};
	std::string path_;
	std::unique_ptr<SocketPath> guard_;
	dev_t device_ {};
	ino_t inode_ {};
};

ConsoleChannel::ConsoleChannel() = default;

ConsoleChannel::~ConsoleChannel()
{
	path_.reset();
	if (pair_host_ >= 0)
		::close(pair_host_);
	if (pair_guest_ >= 0)
		::close(pair_guest_);
}

int ConsoleChannel::open_pair() noexcept
{
	const std::lock_guard lock {mutex_};
	if (pair_host_ >= 0)
		return pair_guest_;
	std::array<int, 2> ends {-1, -1};
	if (::socketpair(AF_UNIX, SOCK_DGRAM, 0, ends.data()) != 0)
		return -1;
	if (!setUpSocket(ends[0]) || !setUpSocket(ends[1])) {
		::close(ends[0]);
		::close(ends[1]);
		return -1;
	}
	pair_host_ = ends[0];
	pair_guest_ = ends[1];
	return pair_guest_;
}

int ConsoleChannel::descriptor() const noexcept
{
	if (paired_)
		return pair_host_;
	return path_ ? path_->descriptor() : -1;
}

/* The guest's greeting on the pair, which it sends once it serves it. Until
 * then nothing is sent there. A run that has opened its path client stays on
 * the path: a greeting that comes after is not taken, so that no request is
 * owed on the one socket while the other is read. */
void ConsoleChannel::take_greeting() noexcept
{
	if (paired_ || pair_host_ < 0 || path_)
		return;
	for (int count = 0; count < 16; ++count) {
		Datagram datagram {};
		const auto received = ::recv(pair_host_, datagram.data(),
			datagram.size(), MSG_DONTWAIT);
		if (received < 0) {
			if (errno == EINTR)
				continue;
			return;
		}
		if (static_cast<std::size_t>(received) < taggedHeader)
			continue;
		std::uint32_t id = 0U;
		std::memcpy(&id, datagram.data() + untaggedHeader, sizeof(id));
		if (id == greetingId) {
			paired_ = true;
			return;
		}
	}
}

void ConsoleChannel::finish(Pending &request, ConsoleResult result) noexcept
{
	request.outcome = result;
	std::erase_if(outstanding_, [&request](const auto &other) {
		return other.get() == &request;
	});
	changed_.notify_all();
}

void ConsoleChannel::route(const char *datagram, std::size_t size) noexcept
{
	const auto header = paired_ ? taggedHeader : untaggedHeader;
	ReplyHeader fields {};
	std::uint32_t id = greetingId;
	if (size >= header) {
		std::memcpy(&fields, datagram, sizeof(fields));
		if (paired_)
			std::memcpy(&id, datagram + untaggedHeader, sizeof(id));
	}
	const bool malformed = size < header || size > header + maximumData ||
		fields.length > maximumData || fields.length > size - header;
	std::string_view text;
	if (!malformed) {
		text = std::string_view {datagram + header, fields.length};
		/* The guest's driver counts the NUL that ends each reply in the
		 * reply's length. It ends the text and is no part of it. */
		if (!text.empty() && text.back() == '\0')
			text.remove_suffix(1U);
	}
	Pending *target = nullptr;
	if (paired_ && size >= header) {
		/* A reply to a request given up and forgotten names none. */
		for (const auto &request : outstanding_) {
			if (request->id == id)
				target = request.get();
		}
	} else if (!outstanding_.empty()) {
		target = outstanding_.front().get();
		/* A wake beside a suspend: the guest answers a wake "running" and
		 * no suspend that way. */
		if (outstanding_.size() > 1U) {
			const bool running = !malformed && fields.error == 0U &&
				fields.more == 0U && text == "running";
			for (const auto &request : outstanding_) {
				if (request->wake == running) {
					target = request.get();
					break;
				}
			}
		}
	}
	if (target == nullptr)
		return;
	if (malformed) {
		target->partial.clear();
		target->rejected = false;
		/* A suspend is aborted and its reply still read. */
		if (target->suspend) {
			target->malformed = true;
			changed_.notify_all();
		} else {
			finish(*target, ConsoleResult::malformed);
		}
		return;
	}
	target->partial.append(text);
	target->rejected = target->rejected || fields.error != 0U;
	if (fields.more != 0U)
		return;
	target->response = std::move(target->partial);
	finish(*target, target->rejected ? ConsoleResult::rejected :
		ConsoleResult::accepted);
}

bool ConsoleChannel::drain() noexcept
{
	const int source = descriptor();
	if (source < 0)
		return false;
	bool took = false;
	/* Bounded, as the socket's buffer holds far fewer replies than this. */
	for (int count = 0; count < 256; ++count) {
		Datagram datagram {};
		const auto received = ::recv(source, datagram.data(),
			datagram.size(), MSG_DONTWAIT);
		if (received < 0) {
			/* A reset a peer left is taken by this call and is no
			 * datagram. */
			if (errno == EINTR || errno == ECONNRESET)
				continue;
			break;
		}
		took = true;
		route(datagram.data(), static_cast<std::size_t>(received));
	}
	return took;
}

void ConsoleChannel::wait_for_input(std::unique_lock<std::mutex> &lock,
	Deadline deadline)
{
	const int source = descriptor();
	if (reading_ || replacing_ || source < 0) {
		changed_.wait_until(lock, deadline);
		return;
	}
	const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(
		deadline - Clock::now());
	const auto slice = std::clamp(remaining,
		std::chrono::milliseconds {0}, readSlice);
	reading_ = true;
	lock.unlock();
	pollfd waiting {source, POLLIN, 0};
	const int ready = ::poll(&waiting, 1, static_cast<int>(slice.count()));
	lock.lock();
	reading_ = false;
	const bool took = drain();
	changed_.notify_all();
	/* A socket that polls as ready and holds nothing is not spun on. */
	if (ready > 0 && !took) {
		lock.unlock();
		std::this_thread::sleep_for(sendRetryPause);
		lock.lock();
	}
}

ConsoleResult ConsoleChannel::receive(Pending &request, std::string &response,
	Deadline deadline)
{
	std::unique_lock lock {mutex_};
	deadline = std::max(deadline, request.reply_by);
	for (;;) {
		/* The thread that polls reads for every request. */
		if (!reading_)
			(void)drain();
		if (request.outcome) {
			response.append(request.response);
			request.response.clear();
			return *request.outcome;
		}
		if (request.malformed) {
			request.malformed = false;
			return ConsoleResult::malformed;
		}
		if (request.lost || Clock::now() >= deadline)
			return ConsoleResult::pending;
		wait_for_input(lock, deadline);
	}
}

void ConsoleChannel::give_up(Pending &request) noexcept
{
	const std::lock_guard lock {mutex_};
	request.window = Clock::now();
}

int ConsoleChannel::transmit(std::unique_lock<std::mutex> &lock,
	int descriptor, const void *datagram, std::size_t size,
	Deadline deadline)
{
	for (;;) {
		const auto sent = ::send(descriptor, datagram, size, MSG_DONTWAIT);
		if (sent == static_cast<ssize_t>(size))
			return 0;
		const int error = sent < 0 ? errno : EMSGSIZE;
		if (error == EINTR)
			continue;
		const auto now = Clock::now();
		if (!noRoom(error) || now >= deadline)
			return error;
		lock.unlock();
		std::this_thread::sleep_for(std::min<Clock::duration>(
			sendRetryPause, deadline - now));
		lock.lock();
	}
}

bool ConsoleChannel::connect_path(const GuestConsoleLocation &location)
{
	struct stat console {};
	if (::lstat(location.console.c_str(), &console) != 0 ||
	    !S_ISSOCK(console.st_mode))
		return false;
	path_ = PathClient::open(location, console);
	return path_ != nullptr;
}

void ConsoleChannel::drop_path(std::unique_lock<std::mutex> &lock) noexcept
{
	replacing_ = true;
	changed_.wait(lock, [this] { return !reading_; });
	for (const auto &request : outstanding_)
		request->lost = true;
	outstanding_.clear();
	path_.reset();
	replacing_ = false;
	changed_.notify_all();
}

ConsoleChannel::Sent ConsoleChannel::send(const GuestConsoleLocation &location,
	std::string_view command, Deadline deadline)
{
	if (command.size() >= maximumData)
		return {ConsoleResult::not_sent, nullptr};
	const auto entered = Clock::now();
	std::unique_lock lock {mutex_};
	take_greeting();
	return paired_ ? send_pair(lock, command, deadline) :
		send_path(lock, location, command, deadline, entered);
}

ConsoleChannel::Sent ConsoleChannel::send_pair(
	std::unique_lock<std::mutex> &lock, std::string_view command,
	Deadline deadline)
{
	if (!reading_)
		(void)drain();
	/* A request nobody holds any more is owed nothing: its reply names it. */
	std::erase_if(outstanding_, [](const auto &request) {
		return request.use_count() == 1;
	});
	auto request = std::make_shared<Pending>();
	request->id = next_id_;
	next_id_ = next_id_ == UINT32_MAX ? greetingId + 1U : next_id_ + 1U;
	TaggedRequest datagram {{consoleMagic, taggedVersion,
		static_cast<std::uint32_t>(command.size()), {}}, request->id};
	std::memcpy(datagram.request.data.data(), command.data(), command.size());
	request->suspend = command == "suspend";
	request->wake = command == "wake";
	outstanding_.push_back(request);
	if (transmit(lock, pair_host_, &datagram, sizeof(datagram),
		    deadline) != 0) {
		std::erase(outstanding_, request);
		return {ConsoleResult::not_sent, nullptr};
	}
	return {ConsoleResult::pending, std::move(request)};
}

ConsoleChannel::Sent ConsoleChannel::send_path(
	std::unique_lock<std::mutex> &lock, const GuestConsoleLocation &location,
	std::string_view command, Deadline deadline, Deadline entered)
{
	struct stat console {};
	if (::lstat(location.console.c_str(), &console) != 0 ||
	    !S_ISSOCK(console.st_mode))
		return {ConsoleResult::not_sent, nullptr};
	if (path_ && !path_->reaches(console))
		drop_path(lock);
	if (!path_ && !connect_path(location))
		return {ConsoleResult::not_sent, nullptr};
	const bool wake = command == "wake";
	bool replaced = false;
	for (;;) {
		if (!reading_)
			(void)drain();
		const auto owed = std::find_if(outstanding_.begin(),
			outstanding_.end(), [wake](const auto &request) {
				return !(wake && request->suspend);
			});
		if (owed == outstanding_.end())
			break;
		const auto window = (*owed)->window;
		const auto now = Clock::now();
		if (now >= window) {
			/* Its reply did not come in its time: the socket it would
			 * come to is replaced. */
			drop_path(lock);
			if (!connect_path(location))
				return {ConsoleResult::not_sent, nullptr};
			replaced = true;
			break;
		}
		if (now >= deadline)
			return {ConsoleResult::busy, nullptr};
		wait_for_input(lock, std::min(deadline, window));
	}
	auto request = std::make_shared<Pending>();
	request->suspend = command == "suspend";
	request->wake = wake;
	/* The wait for the earlier reply may have taken all that the caller
	 * allowed. A request that asked to wait for its reply is then still given
	 * the floor after the replacement; one that asked for no wait has an
	 * allowance of none, and so a floor of none. */
	if (replaced) {
		const auto allowed =
			std::max(deadline - entered, Clock::duration::zero());
		const auto floor = Clock::now() +
			std::min<Clock::duration>(allowed, replyFloor);
		if (floor > deadline) {
			request->reply_by = floor;
			deadline = floor;
		}
	}
	request->window = std::max(deadline, Clock::now() + console_reply_wait);
	Request datagram {consoleMagic, untaggedVersion,
		static_cast<std::uint32_t>(command.size()), {}};
	std::memcpy(datagram.data.data(), command.data(), command.size());
	for (int attempt = 0; attempt < 2; ++attempt) {
		outstanding_.push_back(request);
		int error = transmit(lock, path_->descriptor(), &datagram,
			sizeof(datagram), deadline);
		/* A reset a reply left fails one send, which sends nothing. */
		if (error == ECONNRESET)
			error = transmit(lock, path_->descriptor(), &datagram,
				sizeof(datagram), deadline);
		if (error == 0)
			return {ConsoleResult::pending, std::move(request)};
		std::erase(outstanding_, request);
		if (noRoom(error))
			break;
		/* The socket no longer reaches the console. */
		drop_path(lock);
		if (!connect_path(location))
			break;
	}
	return {ConsoleResult::not_sent, nullptr};
}

} // namespace uml::device
