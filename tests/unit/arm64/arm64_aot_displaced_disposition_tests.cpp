// SPDX-License-Identifier: GPL-2.0-or-later
/* What the illegal-instruction handler of rewritten code keeps of the
 * disposition SIGILL had, and the calls that put it over that disposition
 * (cpu/arm64/aot/aot_displaced_disposition.hpp), against a stand-in for the
 * signal calls: a record that is never torn and is published once for each
 * disposition the handler really displaced, however another thread races the
 * install, and a call that fails leaves the state it had. */
#include "cpu/arm64/aot/aot_displaced_disposition.hpp"
#include "require.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <latch>
#include <new>
#include <optional>
#include <thread>
#include <vector>

namespace {

using ::uml::testing::require;
namespace aot = ::uml::cpu::arm64::aot;

void handler_a(int, siginfo_t *, void *) {}
void plain_handler(int) {}
void ours(int, siginfo_t *, void *) {}

/* The signal calls: the disposition SIGILL has, and what each replace does. */
struct Fake final {
	struct Step final {
		bool fails = false;
		/* Another thread's disposition that is in place when this replace
		 * runs, and is the one it displaces. */
		std::optional<struct sigaction> racer;
	};

	[[nodiscard]] int read(struct sigaction *seen)
	{
		++reads;
		if (read_fails)
			return -1;
		*seen = current;
		return 0;
	}

	[[nodiscard]] int replace(const struct sigaction &action,
		struct sigaction *previous)
	{
		if (ring != nullptr)
			published_at_replace.push_back(ring->published());
		const auto step = replaces < script.size() ? script[replaces] : Step{};
		++replaces;
		if (step.fails)
			return -1;
		*previous = step.racer.value_or(current);
		current = action;
		return 0;
	}

	struct sigaction current{};
	bool read_fails = false;
	std::vector<Step> script;
	/* The ring the install records in, and how many records it held at each
	 * replace: a disposition is recorded before the handler is put over it. */
	const aot::DispositionRing<16> *ring = nullptr;
	std::vector<std::uint64_t> published_at_replace;
	unsigned reads = 0;
	unsigned replaces = 0;
};

[[nodiscard]] struct sigaction information(void (*handler)(int, siginfo_t *, void *),
	int flags, int signal_in_mask = 0)
{
	struct sigaction action {};
	action.sa_sigaction = handler;
	action.sa_flags = flags | SA_SIGINFO;
	sigemptyset(&action.sa_mask);
	if (signal_in_mask != 0)
		sigaddset(&action.sa_mask, signal_in_mask);
	return action;
}

[[nodiscard]] bool same(const struct sigaction &a, const struct sigaction &b)
{
	return aot::same_disposition(a, b);
}

void a_plain_install_publishes_the_displaced_disposition_once()
{
	Fake fake;
	fake.current = information(handler_a, SA_RESTART | SA_RESETHAND, SIGUSR1);
	const auto before = fake.current;
	aot::DispositionRing<16> ring;
	fake.ring = &ring;
	require(aot::put_handler_over(fake, ring, ours) == aot::Installed::over);
	require(ring.published() == 1);
	require(same(ring.newest(), before));
	require(fake.published_at_replace == std::vector<std::uint64_t>{1});
	require(aot::is_handler(fake.current, ours));
	/* Its own flags and the displaced one's restart and mask, less SIGILL. */
	require(fake.current.sa_flags ==
		(SA_SIGINFO | SA_ONSTACK | SA_NODEFER | SA_RESTART));
	require(sigismember(&fake.current.sa_mask, SIGUSR1) == 1);
	require(sigismember(&fake.current.sa_mask, SIGILL) == 0);
	require(fake.replaces == 1);
}

void the_default_is_the_record_before_any()
{
	aot::DispositionRing<16> ring;
	require(ring.published() == 0);
	require(ring.newest().sa_handler == SIG_DFL);
	require(ring.newest().sa_flags == 0);
}

void an_ignored_sigill_is_restarted_not_interrupted()
{
	Fake fake;
	fake.current.sa_handler = SIG_IGN;
	sigemptyset(&fake.current.sa_mask);
	aot::DispositionRing<16> ring;
	require(aot::put_handler_over(fake, ring, ours) == aot::Installed::over);
	require(ring.newest().sa_handler == SIG_IGN);
	require((fake.current.sa_flags & SA_RESTART) != 0);
	/* A handler that did not ask for it is not restarted. */
	Fake plain;
	plain.current.sa_handler = plain_handler;
	sigemptyset(&plain.current.sa_mask);
	aot::DispositionRing<16> plain_ring;
	require(aot::put_handler_over(plain, plain_ring, ours) ==
		aot::Installed::over);
	require((plain.current.sa_flags & SA_RESTART) == 0);
}

void the_handler_masks_what_the_displaced_one_masks()
{
	Fake fake;
	fake.current = information(handler_a, SA_NODEFER, SIGILL);
	sigaddset(&fake.current.sa_mask, SIGUSR2);
	aot::DispositionRing<16> ring;
	require(aot::put_handler_over(fake, ring, ours) == aot::Installed::over);
	require(sigismember(&fake.current.sa_mask, SIGUSR2) == 1);
	/* The handler blocks SIGILL itself, for the displaced one, when that
	 * one asks for it. */
	require(sigismember(&fake.current.sa_mask, SIGILL) == 0);
	const auto displaced = ring.newest();
	require(sigismember(&displaced.sa_mask, SIGILL) == 1);
}

void a_failed_read_or_first_replace_puts_nothing_over()
{
	Fake no_read;
	no_read.read_fails = true;
	aot::DispositionRing<16> ring;
	require(aot::put_handler_over(no_read, ring, ours) ==
		aot::Installed::refused);
	require(no_read.replaces == 0 && ring.published() == 0);

	Fake no_replace;
	no_replace.current = information(handler_a, 0);
	const auto before = no_replace.current;
	no_replace.script = {{true, std::nullopt}};
	aot::DispositionRing<16> second;
	require(aot::put_handler_over(no_replace, second, ours) ==
		aot::Installed::refused);
	require(same(no_replace.current, before));
	require(!aot::is_handler(no_replace.current, ours));
}

void a_handler_that_is_already_there_stays_with_its_record()
{
	Fake fake;
	fake.current = information(ours, SA_ONSTACK | SA_NODEFER);
	aot::DispositionRing<16> ring;
	ring.publish(information(handler_a, 0));
	require(aot::put_handler_over(fake, ring, ours) == aot::Installed::over);
	require(fake.replaces == 0 && ring.published() == 1);
	require(ring.newest().sa_sigaction == handler_a);
}

void a_race_publishes_what_the_handler_really_displaced()
{
	const auto first = information(handler_a, 0);
	const auto raced = information(handler_a, SA_RESTART, SIGUSR1);
	Fake fake;
	fake.current = first;
	/* Another thread replaced the disposition between the read and the
	 * replace. */
	fake.script = {{false, raced}};
	aot::DispositionRing<16> ring;
	fake.ring = &ring;
	require(aot::put_handler_over(fake, ring, ours) == aot::Installed::over);
	require((fake.published_at_replace == std::vector<std::uint64_t>{1, 2}));
	/* The first attempt's replace displaced the racer, and its handler was
	 * put over the second attempt's record in turn: the newest record is the
	 * disposition that was there when the last replace ran, which is the
	 * racer's. */
	require(ring.published() == 2);
	require(same(ring.newest(), raced));
	require(aot::is_handler(fake.current, ours));
	require(sigismember(&fake.current.sa_mask, SIGUSR1) == 1);
}

void races_are_followed_three_times_and_the_last_is_recorded()
{
	Fake fake;
	fake.current = information(handler_a, 0);
	const auto one = information(handler_a, 0, SIGUSR1);
	const auto two = information(handler_a, 0, SIGUSR2);
	const auto three = information(handler_a, SA_RESTART, SIGHUP);
	fake.script = {{false, one}, {false, two}, {false, three}};
	aot::DispositionRing<16> ring;
	require(aot::put_handler_over(fake, ring, ours) == aot::Installed::over);
	require(fake.replaces == 3);
	require(ring.published() <= 4);
	require(same(ring.newest(), three));
	require(aot::is_handler(fake.current, ours));
}

void a_failed_retry_keeps_the_state_it_had()
{
	const auto raced = information(handler_a, SA_RESTART, SIGUSR1);
	Fake fake;
	fake.current = information(handler_a, 0);
	fake.script = {{false, raced}, {true, std::nullopt}};
	aot::DispositionRing<16> ring;
	require(aot::put_handler_over(fake, ring, ours) == aot::Installed::over);
	/* The handler of the first replace stands, over what it displaced, which
	 * is the record. */
	require(aot::is_handler(fake.current, ours));
	require(same(ring.newest(), raced));
}

void a_ring_keeps_the_newest_record()
{
	aot::DispositionRing<4> ring;
	for (unsigned index = 1; index <= 40; ++index) {
		struct sigaction action {};
		action.sa_flags = static_cast<int>(index);
		ring.publish(action);
		require(ring.newest().sa_flags == static_cast<int>(index));
	}
	require(ring.published() == 40);
}

/* Two records the same word twice: a copy that mixes two of them is torn. A
 * ring of two records is rewritten by every second publish, so that a reader
 * that is slow meets it at once. */
template <class Ring>
void no_reader_sees_a_torn_record(Ring &ring, std::uint64_t publishes)
{
	std::atomic<bool> stop{false};
	std::atomic<unsigned> torn{0};
	std::latch reading{3};
	std::vector<std::thread> readers;
	for (unsigned thread = 0; thread < 3; ++thread)
		readers.emplace_back([&] {
			std::uint64_t last = 0;
			bool first = true;
			while (!stop.load(std::memory_order_relaxed)) {
				const auto record = ring.newest();
				std::uint64_t words[2];
				std::memcpy(words, &record, sizeof(words));
				if (words[0] != words[1] || words[0] < last)
					torn.fetch_add(1);
				last = words[0];
				if (first)
					reading.count_down();
				first = false;
			}
		});
	/* A loaded host can run every publish before it runs a new thread. */
	reading.wait();
	for (std::uint64_t value = 1; value <= publishes; ++value) {
		const std::uint64_t words[2] = {value, value};
		struct sigaction action;
		std::memcpy(&action, words, sizeof(action));
		ring.publish(action);
	}
	stop.store(true);
	for (auto &reader : readers)
		reader.join();
	require(torn.load() == 0, "a reader saw a record that was not published");
}

void a_reader_never_sees_a_torn_record()
{
	aot::DispositionRing<2> ring;
	no_reader_sees_a_torn_record(ring, 400'000);
}

/* The same on rings that span cache lines (of 64 and of 128 bytes): the
 * records of the small ring end where one line does and its count is alone on
 * the next, and the large one's records fill two lines and its count is on a
 * third. A record that is rewritten before the count that moved the ring on is
 * visible, and a reader that is slow, copy two halves of two records there. */
void a_reader_never_sees_a_torn_record_across_cache_lines()
{
	alignas(128) static unsigned char storage[2][512];
	auto *small = new (storage[0] + 96) aot::DispositionRing<2>;
	static_assert(sizeof(aot::DispositionRing<2>) == 40);
	no_reader_sees_a_torn_record(*small, 1'500'000);
	auto *large = new (storage[1]) aot::DispositionRing<16>;
	static_assert(sizeof(aot::DispositionRing<16>) == 264);
	no_reader_sees_a_torn_record(*large, 1'500'000);
}

} // namespace

int main()
{
	a_plain_install_publishes_the_displaced_disposition_once();
	the_default_is_the_record_before_any();
	an_ignored_sigill_is_restarted_not_interrupted();
	the_handler_masks_what_the_displaced_one_masks();
	a_failed_read_or_first_replace_puts_nothing_over();
	a_handler_that_is_already_there_stays_with_its_record();
	a_race_publishes_what_the_handler_really_displaced();
	races_are_followed_three_times_and_the_last_is_recorded();
	a_failed_retry_keeps_the_state_it_had();
	a_ring_keeps_the_newest_record();
	a_reader_never_sees_a_torn_record();
	a_reader_never_sees_a_torn_record_across_cache_lines();
	return 0;
}
