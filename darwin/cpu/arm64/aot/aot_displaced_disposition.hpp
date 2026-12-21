// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/* What the illegal-instruction handler of rewritten code (aot_runtime.cpp)
 * keeps of the disposition SIGILL had before it, and the calls that put the
 * handler over that disposition. Header-only and parameterized on the signal
 * calls, so that a test runs the same code against a stand-in for them. */
#include <atomic>
#include <cstdint>
#include <cstring>
#include <signal.h>
#include <type_traits>

namespace uml::cpu::arm64::aot {

/* The dispositions the handler displaced, newest last. A record is written
 * once, under the caller's lock, before the handler is put over what it
 * records, and the newest is the one a reader copies. A reader looks at the
 * count again after the copy: a record is rewritten only when the count has
 * moved on by the ring's size, and a reader that finds it moved that far reads
 * again. The words of a record are atomics, so that the copy is not a data
 * race, and it takes no lock, so that a signal handler may use it. */
template <unsigned Records>
class DispositionRing final {
public:
	static_assert(Records >= 2);
	static_assert(sizeof(struct sigaction) == 2 * sizeof(std::uint64_t));
	static_assert(std::is_trivially_copyable_v<struct sigaction>);

	constexpr DispositionRing() = default;

	/* The writer's: one at a time. */
	void publish(const struct sigaction &disposition) noexcept
	{
		std::uint64_t words[2];
		std::memcpy(words, &disposition, sizeof(words));
		const auto next = count_.load(std::memory_order_relaxed) + 1;
		auto &record = records_[next % Records];
		/* The count that moved the ring on is visible before the record
		 * it frees is rewritten: a release store orders what came before
		 * it, not what follows. */
		std::atomic_thread_fence(std::memory_order_release);
		record[0].store(words[0], std::memory_order_relaxed);
		record[1].store(words[1], std::memory_order_relaxed);
		count_.store(next, std::memory_order_release);
	}

	/* The newest record; the default disposition before any. */
	[[nodiscard]] struct sigaction newest() const noexcept
	{
		for (;;) {
			const auto count = count_.load(std::memory_order_acquire);
			const auto &record = records_[count % Records];
			std::uint64_t words[2] = {
				record[0].load(std::memory_order_relaxed),
				record[1].load(std::memory_order_relaxed)};
			std::atomic_thread_fence(std::memory_order_acquire);
			if (count_.load(std::memory_order_relaxed) - count <
			    Records - 1) {
				struct sigaction disposition;
				std::memcpy(&disposition, words, sizeof(disposition));
				return disposition;
			}
		}
	}

	[[nodiscard]] std::uint64_t published() const noexcept
	{
		return count_.load(std::memory_order_relaxed);
	}

private:
	std::atomic<std::uint64_t> records_[Records][2]{};
	std::atomic<std::uint64_t> count_{0};
};

using Handler = void (*)(int, siginfo_t *, void *);

[[nodiscard]] inline bool is_handler(const struct sigaction &disposition,
	Handler handler) noexcept
{
	return (disposition.sa_flags & SA_SIGINFO) != 0 &&
		disposition.sa_sigaction == handler;
}

[[nodiscard]] inline bool same_disposition(const struct sigaction &a,
	const struct sigaction &b) noexcept
{
	return a.sa_sigaction == b.sa_sigaction && a.sa_flags == b.sa_flags &&
		a.sa_mask == b.sa_mask;
}

/* The handler's own action over the disposition it displaces: that one's
 * signal mask and restart flag, and SA_RESTART where it ignores SIGILL (an
 * ignored signal never interrupts a call, and one that is sent to the handler
 * must not either). The handler masks SIGILL itself where the displaced
 * disposition asks for it. */
[[nodiscard]] inline struct sigaction handler_over(
	const struct sigaction &displaced, Handler handler) noexcept
{
	struct sigaction action {};
	action.sa_sigaction = handler;
	action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER |
		(displaced.sa_flags & SA_RESTART);
	if (displaced.sa_handler == SIG_IGN)
		action.sa_flags |= SA_RESTART;
	action.sa_mask = displaced.sa_mask;
	sigdelset(&action.sa_mask, SIGILL);
	return action;
}

enum class Installed {
	/* The first call that puts the handler over SIGILL failed: nothing is. */
	refused,
	/* The handler is SIGILL's, and the ring's newest record is what it
	 * displaced. */
	over,
};

/* Puts the handler over SIGILL's disposition, which `calls.read` and
 * `calls.replace` (sigaction(SIGILL, ...) with the same arguments) read and
 * replace, and records what it displaced in `ring` before the handler is
 * there. Another thread may change the disposition between the read and the
 * replace; the replace says what it replaced, and a handler that went over
 * something else is put over that, up to three times, and the ring's newest
 * record is what the handler really displaced. A replace that fails after the
 * first leaves the handler of the call before it. A handler that is already
 * SIGILL's (an earlier boot of the process put it there) stays, with its
 * record. */
template <class Calls, class Ring>
[[nodiscard]] Installed put_handler_over(Calls &calls, Ring &ring,
	Handler handler) noexcept
{
	struct sigaction seen {};
	if (calls.read(&seen) != 0)
		return Installed::refused;
	if (is_handler(seen, handler))
		return Installed::over;
	for (unsigned attempt = 1;; ++attempt) {
		/* What a fault outside the blob goes to is in place before the
		 * handler is. */
		ring.publish(seen);
		const struct sigaction action = handler_over(seen, handler);
		struct sigaction previous {};
		if (calls.replace(action, &previous) != 0)
			return attempt == 1 ? Installed::refused : Installed::over;
		if (same_disposition(previous, seen))
			return Installed::over;
		seen = previous;
		if (attempt == 3 || is_handler(seen, handler)) {
			if (!is_handler(seen, handler))
				ring.publish(seen);
			return Installed::over;
		}
	}
}

} // namespace uml::cpu::arm64::aot
