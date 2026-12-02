// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * A host that is slow to commit guest RAM, and a check of what the guest does
 * meanwhile.
 *
 * A test runner inserts this library into the launcher it starts
 * (DYLD_INSERT_LIBRARIES) and names a directory in UML_GUEST_RAM_PROBE_DIRECTORY.
 * The library interposes madvise(). The guest releases RAM with
 * MADV_FREE_REUSABLE and takes it back with MADV_FREE_REUSE, so the library:
 *
 *   - counts the releases;
 *   - counts the commits, and while the file "delay" exists in the directory
 *     and holds a number of microseconds, delays each commit by that long
 *     before it reaches the host. Counting it as delayed, it then asks Darwin
 *     for the state of every host page of the range, and counts the pages
 *     that are reusable and dirty. A released page is reusable, and a store
 *     marks it dirty without taking the mark away; only the commit does, so a
 *     page in both states was written before the commit that covers it. Free
 *     pages are never written, so the guest must not produce one. The first
 *     such address is kept. A query that fails, or that names fewer pages
 *     than the range holds, is counted as failed: the range was not checked,
 *     so a runner must not pass on it. A range whose every page was queried
 *     counts as sampled, with its pages.
 *
 * A thread of the library rewrites the file "counts" in the directory every
 * 50 ms with one line of decimal numbers:
 *
 *   <releases> <commits> <delayed> <sampled> <sampled pages> <failed>
 *   <violations> <first violating address>
 *
 * The file is replaced atomically, so a runner never reads half of it. The
 * library does nothing in any process that is not a launcher, or without the
 * directory, and nothing in the product loads it. The interposed path makes no
 * allocation and takes no lock: it runs on the guest's carrier threads inside a
 * host call.
 */
#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

namespace {

constexpr char thread_name[] = "uml-ram-probe";
constexpr unsigned write_period_milliseconds = 50;
constexpr std::size_t path_capacity = 1024;
/* Pages the interposed path queries at once, from the stack. */
constexpr std::size_t query_pages = 256;
constexpr unsigned delay_limit_microseconds = 1000000;

std::atomic<bool> active{false};
char delay_path[path_capacity];
std::atomic<std::uint64_t> releases{0};
std::atomic<std::uint64_t> commits{0};
std::atomic<std::uint64_t> delayed{0};
std::atomic<std::uint64_t> sampled{0};
std::atomic<std::uint64_t> sampled_pages{0};
std::atomic<std::uint64_t> failed{0};
std::atomic<std::uint64_t> violations{0};
std::atomic<std::uint64_t> first_violation{0};

void sleep_ns(std::uint64_t nanoseconds)
{
	timespec time{};
	time.tv_sec = static_cast<time_t>(nanoseconds / 1000000000ULL);
	time.tv_nsec = static_cast<long>(nanoseconds % 1000000000ULL);
	while (nanosleep(&time, &time) != 0) {
	}
}

/* The delay the runner asks for, in microseconds, or 0 for none. */
unsigned requested_delay()
{
	const int descriptor = open(delay_path, O_RDONLY | O_CLOEXEC);
	if (descriptor < 0)
		return 0;
	char text[24];
	const ssize_t length = read(descriptor, text, sizeof(text) - 1);
	close(descriptor);
	if (length <= 0)
		return 0;
	text[length] = '\0';
	const unsigned long value = std::strtoul(text, nullptr, 10);
	return static_cast<unsigned>(
		std::min<unsigned long>(value, delay_limit_microseconds));
}

/* Count the pages of [address, address + length) that Darwin lists as both
 * reusable and dirty, and remember the first. The range counts as sampled
 * only when every one of its pages was queried. */
void check_range(std::uintptr_t address, std::size_t length)
{
	const auto page = static_cast<std::size_t>(getpagesize());
	int dispositions[query_pages];
	std::uintptr_t cursor = address & ~(page - 1);
	const std::uintptr_t end = address + length;
	std::uint64_t pages = 0;
	while (cursor < end) {
		const std::size_t bytes = std::min<std::size_t>(
			end - cursor, query_pages * page);
		const std::size_t wanted = (bytes + page - 1) / page;
		mach_vm_size_t count = query_pages;
		if (mach_vm_page_range_query(mach_task_self(), cursor, bytes,
			    reinterpret_cast<mach_vm_address_t>(dispositions),
			    &count) != KERN_SUCCESS ||
		    count != wanted) {
			failed.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		pages += count;
		for (mach_vm_size_t index = 0; index < count; ++index) {
			constexpr int both =
				VM_PAGE_QUERY_PAGE_REUSABLE | VM_PAGE_QUERY_PAGE_DIRTY;
			if ((dispositions[index] & both) != both)
				continue;
			violations.fetch_add(1, std::memory_order_relaxed);
			std::uint64_t none = 0;
			(void)first_violation.compare_exchange_strong(
				none, cursor + index * page,
				std::memory_order_relaxed);
		}
		cursor += bytes;
	}
	sampled.fetch_add(1, std::memory_order_relaxed);
	sampled_pages.fetch_add(pages, std::memory_order_relaxed);
}

int uml_guest_ram_probe_madvise(void *address, size_t length, int advice)
{
	if (active.load(std::memory_order_relaxed)) {
		if (advice == MADV_FREE_REUSABLE) {
			releases.fetch_add(1, std::memory_order_relaxed);
		} else if (advice == MADV_FREE_REUSE) {
			commits.fetch_add(1, std::memory_order_relaxed);
			if (const unsigned microseconds = requested_delay()) {
				delayed.fetch_add(1, std::memory_order_relaxed);
				sleep_ns(microseconds * 1000ULL);
				check_range(reinterpret_cast<std::uintptr_t>(address),
					    length);
			}
		}
	}
	return madvise(address, length, advice);
}

struct Interposer {
	const void *replacement;
	const void *replacee;
};

__attribute__((used, section("__DATA,__interpose")))
const Interposer interposers[] = {
	{reinterpret_cast<const void *>(uml_guest_ram_probe_madvise),
	 reinterpret_cast<const void *>(madvise)},
};

void publish(const std::string &counts, const std::string &staging)
{
	char line[240];
	const int length = std::snprintf(
		line, sizeof(line), "%llu %llu %llu %llu %llu %llu %llu %llu\n",
		static_cast<unsigned long long>(releases.load()),
		static_cast<unsigned long long>(commits.load()),
		static_cast<unsigned long long>(delayed.load()),
		static_cast<unsigned long long>(sampled.load()),
		static_cast<unsigned long long>(sampled_pages.load()),
		static_cast<unsigned long long>(failed.load()),
		static_cast<unsigned long long>(violations.load()),
		static_cast<unsigned long long>(first_violation.load()));
	const int descriptor = open(staging.c_str(),
				    O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (descriptor < 0)
		return;
	const bool written = write(descriptor, line, static_cast<size_t>(length)) ==
			     length;
	close(descriptor);
	if (written)
		(void)rename(staging.c_str(), counts.c_str());
}

void serve(const std::string *directory)
{
	pthread_setname_np(thread_name);
	const std::string counts = *directory + "/counts";
	const std::string staging = *directory + "/counts.new";
	for (;;) {
		publish(counts, staging);
		sleep_ns(write_period_milliseconds * 1000000ULL);
	}
}

__attribute__((constructor)) void start()
{
	const char *const target = getprogname();
	const char *const where = std::getenv("UML_GUEST_RAM_PROBE_DIRECTORY");
	if (where == nullptr || target == nullptr ||
	    std::strncmp(target, "uml-darwin", 10) != 0)
		return;
	const auto *directory = new std::string(where);
	const std::string delay = *directory + "/delay";
	if (delay.size() >= sizeof(delay_path))
		return;
	std::memcpy(delay_path, delay.c_str(), delay.size() + 1);
	active.store(true, std::memory_order_relaxed);
	/* The launcher blocks the guest timer on the threads it makes, and so
	 * does this one: ITIMER_REAL must reach the designated CPU only. */
	sigset_t all{};
	sigfillset(&all);
	sigset_t previous{};
	(void)pthread_sigmask(SIG_SETMASK, &all, &previous);
	try {
		std::thread{serve, directory}.detach();
	} catch (...) {
	}
	(void)pthread_sigmask(SIG_SETMASK, &previous, nullptr);
}

} // namespace
