// SPDX-License-Identifier: GPL-2.0-or-later

/*
 * The console on the socket pair. The test plays a guest that took the pair
 * (mconsole.fd=) on the descriptor the run hands to the kernel, and speaks
 * protocol 3, whose replies echo the request's identifier.
 */

#include "guest_console.hpp"
#include "guest_console_pair_support.hpp"
#include "guest_console_test_support.hpp"
#include "require.hpp"
#include "socket_paths.hpp"
#include "wait_until.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

using uml::testing::PairGuest;
using uml::testing::awaitRequest;
using uml::testing::bindServer;
using uml::testing::receiveRequest;
using uml::testing::require;
using uml::testing::sendReply;
using uml::testing::waitUntil;
using ::uml::device::GuestConsoleRun;
using ::uml::device::GuestMemoryFigures;
using ::uml::device::GuestMemoryQuery;
using ::uml::device::GuestMemoryResult;
using ::uml::device::GuestRequest;
using ::uml::device::GuestSuspendSync;
using ::uml::device::GuestSuspension;
using ::uml::device::GuestWriteback;
using namespace std::chrono_literals;

std::size_t openDescriptors()
{
	std::size_t count = 0U;
	for (int descriptor = 0; descriptor < 1024; ++descriptor)
		count += ::fcntl(descriptor, F_GETFD) != -1;
	return count;
}

const ::uml::device::GuestConsoleLocation &processLocation()
{
	const auto &location = ::uml::device::guest_console_location();
	require(location.has_value());
	return *location;
}

/* The greeting puts every request on the pair: the host opens no socket and
 * binds nothing, and the run's end closes both ends. */
void theGreetingPutsRequestsOnThePair()
{
	int guestDescriptor = -1;
	{
		const GuestConsoleRun run {true};
		const PairGuest guest {run};
		guestDescriptor = guest.descriptor();
		/* Nothing serves a console yet. */
		require(::uml::device::set_guest_page_cache_trim_nowait(true) ==
			GuestRequest::unreachable);
		require(!guest.ask(100ms).has_value(),
			"a request was sent before the guest served the pair");
		guest.greet();
		const auto descriptors = openDescriptors();
		std::thread console {[&] {
			const auto trim = guest.expect("trim on");
			require(guest.reply(trim.id, 0U, "on"));
		}};
		require(::uml::device::set_guest_page_cache_trim(true) ==
			GuestRequest::done);
		console.join();
		require(openDescriptors() == descriptors,
			"the host opened another socket");
		require(std::filesystem::is_empty(processLocation().directory),
			"the host bound a socket");
	}
	require(::fcntl(guestDescriptor, F_GETFD) == -1 && errno == EBADF,
		"the run's end left the pair open");
}

/* Requests need not wait for one another: each carries its own identifier, and
 * each reply reaches the request it names, in any order. */
void requestsCarryIdentifiersAndNeedNotWait()
{
	const GuestConsoleRun run {true};
	const PairGuest guest {run};
	guest.greet();
	require(::uml::device::set_guest_page_cache_trim_nowait(true) ==
		GuestRequest::sent);
	require(::uml::device::set_guest_page_cache_trim_nowait(false) ==
		GuestRequest::sent, "a request waited for an unanswered one");
	auto query = GuestMemoryQuery::start();
	require(query.has_value());
	const auto on = guest.expect("trim on");
	const auto off = guest.expect("trim off");
	const auto mem = guest.expect("mem");
	require(on.id != 0U && off.id > on.id && mem.id > off.id,
		"the identifiers are not each request's own");
	require(guest.reply(mem.id, 0U, "total=64 available=32 free=16"));
	require(guest.reply(off.id, 0U, "off"));
	require(guest.reply(on.id, 0U, "on"));
	GuestMemoryFigures figures;
	require(query->await(10s, figures) == GuestMemoryResult::done);
	require(figures.total_bytes == 64U);
}

/* A reply that comes after its request was given up is known by its
 * identifier and answers no later one, and so is one nobody asked for. */
void aLateReplyIsNotTakenForALaterRequest()
{
	const GuestConsoleRun run {true};
	const PairGuest guest {run};
	guest.greet();
	std::thread console {[&] {
		const auto first = guest.expect("sync");
		const auto second = guest.expect("sync");
		require(guest.reply(first.id, 1U, "Out of memory"));
		require(guest.reply(second.id + 100U, 1U, "Out of memory"));
		require(guest.reply(second.id, 0U, "synced in 1 ms"));
	}};
	require(::uml::device::request_guest_writeback(300ms, 0U) ==
		GuestWriteback::unanswered);
	require(::uml::device::request_guest_writeback(5000ms, 0U) ==
		GuestWriteback::done, "another request's reply was taken");
	console.join();
}

/* A "mem" that waits for its reply does not hold the console: a wake goes past
 * it and each gets its own reply, one read by either thread. */
void aWakeGoesPastAnOutstandingRequest()
{
	const GuestConsoleRun run {true};
	const PairGuest guest {run};
	guest.greet();
	std::atomic_bool woken {};
	std::thread console {[&] {
		const auto mem = guest.expect("mem");
		const auto wake = guest.expect("wake");
		require(guest.reply(wake.id, 0U, "running"));
		require(waitUntil([&] { return woken.load(); }, 10s));
		require(guest.reply(mem.id, 0U, "total=64 available=32 free=16"));
	}};
	auto query = GuestMemoryQuery::start();
	require(query.has_value());
	GuestMemoryFigures figures;
	GuestMemoryResult result {};
	std::thread waiter {[&] { result = query->await(10s, figures); }};
	require(::uml::device::wake_guest(),
		"a wake waited for another request's reply");
	woken.store(true);
	waiter.join();
	console.join();
	require(result == GuestMemoryResult::done && figures.total_bytes == 64U);
}

/* The parts of two replies that arrive in turn stay apart. */
void partsOfTwoRepliesStayApart()
{
	const GuestConsoleRun run {true};
	const PairGuest guest {run};
	guest.greet();
	auto query = GuestMemoryQuery::start();
	require(query.has_value());
	std::thread console {[&] {
		const auto mem = guest.expect("mem");
		const auto sync = guest.expect("sync");
		require(guest.reply(mem.id, 0U, "total=64 ", 1U));
		require(guest.reply(sync.id, 0U, "synced ", 1U));
		require(guest.reply(mem.id, 0U, "available=32 free=16"));
		require(guest.reply(sync.id, 0U, "in 1 ms"));
	}};
	require(::uml::device::request_guest_writeback(5000ms, 0U) ==
		GuestWriteback::done);
	console.join();
	GuestMemoryFigures figures;
	require(query->await(10s, figures) == GuestMemoryResult::done);
	require(figures.total_bytes == 64U && figures.free_bytes == 16U);
}

/* A guest that never answers costs each request its own wait and nothing
 * else. One that never reads fills the pair, after which a request is not sent:
 * at once for one that does not wait, within its wait for one that does. */
void aGuestThatNeverAnswersIsWaitedForNoLonger()
{
	const GuestConsoleRun run {true};
	const PairGuest guest {run};
	guest.greet();
	const auto began = std::chrono::steady_clock::now();
	require(::uml::device::request_guest_writeback(300ms, 0U) ==
		GuestWriteback::unanswered);
	auto query = GuestMemoryQuery::start();
	require(query.has_value());
	GuestMemoryFigures figures;
	require(query->await(200ms, figures) == GuestMemoryResult::unanswered);
	require(::uml::device::trim_guest_page_cache(300U) ==
		GuestRequest::unanswered);
	require(std::chrono::steady_clock::now() - began < 2500ms);

	auto last = GuestRequest::sent;
	for (int count = 0; count < 4096 && last == GuestRequest::sent; ++count)
		last = ::uml::device::set_guest_page_cache_trim_nowait(true);
	require(last == GuestRequest::unreachable, "the pair never filled");
	auto started = std::chrono::steady_clock::now();
	require(::uml::device::set_guest_page_cache_trim_nowait(true) ==
		GuestRequest::unreachable);
	require(std::chrono::steady_clock::now() - started < 300ms,
		"a request that does not wait waited for room");
	started = std::chrono::steady_clock::now();
	require(::uml::device::request_guest_writeback(300ms, 0U) ==
		GuestWriteback::unreachable);
	const auto took = std::chrono::steady_clock::now() - started;
	require(took >= 250ms && took < 1500ms,
		"a request that found no room did not end with its wait");

	/* The guest reads again, and answers what is asked now. */
	std::size_t queued = 0U;
	while (queued < 8192U && guest.ask(200ms).has_value())
		++queued;
	require(queued > 0U && queued < 8192U);
	std::thread console {[&] {
		const auto sync = guest.expect("sync");
		require(guest.reply(sync.id, 0U, "synced in 1 ms"));
	}};
	require(::uml::device::request_guest_writeback(5000ms, 0U) ==
		GuestWriteback::done);
	console.join();
}

/* What the guest replies to a suspend says whether it synced, and a resume
 * wakes it. */
void aSuspendStatesItsSyncAndTheResumeWakes()
{
	const GuestConsoleRun run {true};
	const PairGuest guest {run};
	guest.greet();
	std::thread console {[&] {
		const auto suspend = guest.expect("suspend");
		require(guest.reply(suspend.id, 0U, "suspended, synced"));
		const auto wake = guest.expect("wake");
		require(guest.reply(wake.id, 0U, "running"));
	}};
	auto sync = GuestSuspendSync::unstated;
	const auto suspension = ::uml::device::suspend_guest(&sync);
	require(suspension == GuestSuspension::system &&
		sync == GuestSuspendSync::synced);
	require(::uml::device::resume_guest(suspension) == GuestRequest::done);
	console.join();
}

/* A suspend that is aborted reads its own final reply, which decides: a
 * refusal is a guest that runs, and "suspended" after the wake proves
 * nothing. */
void anAbortedSuspendReadsItsOwnReply(std::uint32_t error,
	std::string_view text, GuestSuspension expected)
{
	const GuestConsoleRun run {true};
	const PairGuest guest {run};
	guest.greet();
	std::thread console {[&] {
		const auto suspend = guest.expect("suspend");
		/* Aborted at once, not at the deadline. */
		guest.reply_cut_short(suspend.id);
		const auto wake = guest.expect("wake");
		require(guest.reply(wake.id, 0U, "running"));
		require(guest.reply(suspend.id, error, text));
		if (expected != GuestSuspension::none) {
			const auto again = guest.expect("wake");
			require(guest.reply(again.id, 0U, "running"));
		}
	}};
	const auto started = std::chrono::steady_clock::now();
	const auto suspension = ::uml::device::suspend_guest();
	require(std::chrono::steady_clock::now() - started < 5s);
	require(suspension == expected);
	require(::uml::device::resume_guest(suspension) == GuestRequest::done);
	console.join();
}

/* A suspend the guest never answers is aborted at its deadline and is not a
 * suspended guest; the resume wakes it again. */
void aSilentSuspendOnThePairIsUnconfirmed()
{
	const GuestConsoleRun run {true};
	const PairGuest guest {run};
	guest.greet();
	std::chrono::steady_clock::duration aborted {};
	std::thread console {[&] {
		(void)guest.expect("suspend");
		const auto began = std::chrono::steady_clock::now();
		const auto wake = guest.ask(20s);
		require(wake.has_value() && wake->command == "wake");
		aborted = std::chrono::steady_clock::now() - began;
		require(guest.expect("wake").id != wake->id);
	}};
	const auto suspension = ::uml::device::suspend_guest();
	require(suspension == GuestSuspension::unconfirmed);
	require(::uml::device::resume_guest(suspension) ==
		GuestRequest::unanswered);
	console.join();
	require(aborted >= 9500ms && aborted < 11000ms);
}

/* A run that has opened its client at the console's path stays on the path: a
 * greeting that comes after is not taken. The reply that a thread waits for on
 * the path is still read, the next request goes where the last one went, and
 * the guest's end of the pair hears nothing. */
void aGreetingAfterTheFallbackLeavesTheRunOnItsPath()
{
	const GuestConsoleRun run {true};
	const PairGuest guest {run};
	const int server = bindServer(processLocation().console);
	std::atomic_bool greeted {false};
	std::vector<std::string> heard;
	std::thread console {[&] {
		sockaddr_un client {};
		socklen_t length {};
		for (int count = 0; count < 2; ++count) {
			if (!awaitRequest(server, 10000))
				return;
			length = sizeof(client);
			const auto command = receiveRequest(server, client, length);
			heard.push_back(command);
			if (command != "mem") {
				(void)sendReply(server, client, length, 0U, "running");
				continue;
			}
			/* The reply comes once the greeting has. */
			(void)waitUntil([&] { return greeted.load(); }, 10s);
			(void)sendReply(server, client, length, 0U,
				"total=64 available=32 free=16");
		}
	}};
	/* No greeting yet: the request goes to the console at the path. */
	auto query = GuestMemoryQuery::start();
	require(query.has_value(), "the console at the path was not reached");
	GuestMemoryFigures figures;
	GuestMemoryResult result {};
	std::thread waiter {[&] {
		result = query->await(10s, figures);
	}};
	/* The waiter is reading the path when the greeting arrives. */
	std::this_thread::sleep_for(150ms);
	guest.greet();
	greeted = true;
	require(::uml::device::wake_guest(),
		"the wake after the greeting was not answered");
	waiter.join();
	console.join();
	require(result == GuestMemoryResult::done && figures.total_bytes == 64,
		"the reply on the path was not read");
	require(heard == std::vector<std::string> {"mem", "wake"});
	require(!guest.ask(100ms).has_value(),
		"a request went to the pair after the fallback");
	(void)::close(server);
}

void runPrivately(void (*group)())
{
	const uml::testing::PrivateTemporaryDirectory temporary {
		"uml-console-pair-test.XXXXXX"};
	require(std::filesystem::path {processLocation().directory}
			.parent_path() == temporary.path());
	group();
}

} // namespace

int main(int argc, char **argv)
{
	const std::string_view selected = argc > 1 ? argv[1] : "";
	if (selected == "requests") {
		runPrivately([] {
			theGreetingPutsRequestsOnThePair();
			requestsCarryIdentifiersAndNeedNotWait();
			aLateReplyIsNotTakenForALaterRequest();
			aWakeGoesPastAnOutstandingRequest();
			partsOfTwoRepliesStayApart();
			aGuestThatNeverAnswersIsWaitedForNoLonger();
			aGreetingAfterTheFallbackLeavesTheRunOnItsPath();
		});
	} else if (selected == "suspend") {
		runPrivately([] {
			aSuspendStatesItsSyncAndTheResumeWakes();
			anAbortedSuspendReadsItsOwnReply(1U, "Suspend failed: -16",
				GuestSuspension::none);
			anAbortedSuspendReadsItsOwnReply(0U, "suspended",
				GuestSuspension::unconfirmed);
		});
	} else if (selected == "silent") {
		runPrivately(aSilentSuspendOnThePairIsUnconfirmed);
	} else {
		return EXIT_FAILURE;
	}
	return EXIT_SUCCESS;
}
