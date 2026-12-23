// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>

/* The only first-party owner of executable memory. It maps JIT memory, opens
 * and closes the calling thread's write window over it, and publishes the
 * instructions written there. JIT engines reach executable memory only
 * through these calls; the gadget engines and shared CPU code never link
 * them. allocate, release and set_writable have the shapes of FEXCore's
 * executable-memory hooks.
 *
 * There are two routes to JIT memory. On macOS a mapping made for JIT is written
 * inside the calling thread's write window. On the region route one region is
 * prepared for the process once (by a debugger on an iOS device; by the process
 * itself in the macOS x86-64 product, whose figures then match a device's), and
 * the memory is written through a second, writable mapping of the same pages
 * (writable_alias) with no write window. The process holds the region once in
 * its memory footprint: the owner gives the alias's page-table entries back
 * after the preparation and for a writer's completed pages
 * (retire_written_pages).
 */
namespace uml::cpu::jit_memory {

/* The host page on every Apple arm64 product, and the granule the owner serves
 * on an iOS device. */
inline constexpr std::size_t host_page_bytes = 16U * 1024U;

/* An iOS debugger prepared a 401 MiB region and failed at 457 MiB. */
inline constexpr std::size_t maximum_executable_region_bytes = 400 * 1024 * 1024;

/* Whether this process can run JIT code. On macOS: a publication route exists
 * and a JIT mapping succeeds; the answer is probed once per process, and a
 * process that can claims the window allocate serves from then, before other
 * mappings fill the range near this image. On an iOS device: the region
 * prepare_debugger_region made is ready.
 */
[[nodiscard]] bool available() noexcept;

/* Returns size bytes of JIT memory that executes, or nullptr. On macOS it is
 * also readable and writable, and a thread writes it only inside its write
 * window; the memory comes from one window near this image, because Apple
 * cores predict an indirect branch's target cheaply only near the branch. On
 * an iOS device it comes from the prepared region, in whole 16 KiB granules,
 * and is written through writable_alias. Memory released and served again
 * may still hold its old bytes.
 */
[[nodiscard]] void *allocate(std::size_t size) noexcept;

/* The calls below end in the C library, which the compiler cannot prove
 * nothrow. They are not noexcept, so none compiles to a frame with its own
 * terminate handler.
 */

/* Returns memory allocate served; size is the size it was asked for. */
void release(void *mapping, std::size_t size);

/* Opens (true) or closes (false) the calling thread's write window over every
 * JIT mapping. While the window is open, the thread cannot execute JIT code.
 * On an iOS device there is no window: the call does nothing.
 */
void set_writable(bool writable);

/* The address to write the instructions of the JIT memory at `executable`
 * through, which allocate served. On macOS it is `executable`, written inside
 * the write window. On an iOS device it is the same bytes in the region's
 * writable mapping, an address that never executes. Instructions are still
 * made visible at `executable` (invalidate_instruction_cache).
 */
[[nodiscard]] void *writable_alias(void *executable) noexcept;

/* Makes size bytes of instructions written at code visible to instruction
 * fetch. Call it once they are written, with the write window open or closed:
 * the publication is the same either way, and a region has no window.
 */
void invalidate_instruction_cache(void *code, std::size_t size);

/* Tells the owner that the caller has written the whole host pages inside the
 * size bytes at `executable` (memory allocate served the caller) and writes none
 * of them again for now, so that a page the writable mapping holds an entry for
 * costs the process no second entry. On an iOS device the kernel charges the
 * process for every page-table entry that maps a page, and a page written
 * through the alias is mapped by it as well as at `executable`; the owner makes
 * the range inaccessible and writable again, which takes the alias's entries
 * away and leaves the pages wired. A page written later costs its entry again.
 * It does nothing on macOS, and when the kernel refuses (the region stays as it
 * is, charged twice, and says so once).
 *
 * The range is inaccessible for the length of the call: the caller must own it
 * and must not write any of its pages, nor may another thread, until the call
 * returns. An arena calls it for the completed pages behind its write position,
 * and the owner calls it for a range release takes back.
 */
void retire_written_pages(void *executable, std::size_t size);

/* Reserves size bytes of ordinary read-write data between two inaccessible
 * guard regions, each one host page long, or returns nullptr. A JIT keeps
 * data its generated code addresses unchecked there, so an engine fault that
 * runs off either end stops at a guard instead of corrupting the heap. size
 * must be a multiple of the host page size.
 */
[[nodiscard]] void *reserve_guarded(std::size_t size) noexcept;

/* Releases a reservation reserve_guarded made of size bytes. */
void release_guarded(void *data, std::size_t size);

/* How an iOS device gets its JIT memory. */
enum class RegionStatus : std::uint8_t {
	/* The region is mapped, a debugger blessed it, the process detached from
	 * it and code written through the alias ran from the executable mapping.
	 * It stays so for the life of the process. */
	ready,
	/* This build has no region route: the Simulator, or a macOS build that
	 * keeps its MAP_JIT window. */
	unsupported,
	/* No debugger is attached, or it left without preparing usable pages.
	 * Preparation can be retried. */
	no_debugger,
	/* The region could not be mapped, the debugger did not bless it in time,
	 * the pages could not be wired, or code did not run from them. */
	failed,
	/* An earlier call prepared a region smaller than this one, and the
	 * debugger is gone. */
	smaller,
};

/* Whether this build has the region route (RegionStatus::unsupported
 * otherwise): an iOS device's, or the macOS x86-64 product's, which prepares
 * the region without a debugger (self_prepared_route). */
[[nodiscard]] bool debugger_route() noexcept;

/* Whether the region route needs no debugger: the macOS x86-64 product, which
 * makes its own pages executable. Its JIT is available before a region exists,
 * and the run that sets its budget prepares it. */
[[nodiscard]] bool self_prepared_route() noexcept;

/* Whether a debugger is attached to this process (P_TRACED). */
[[nodiscard]] bool debugger_attached() noexcept;

/* Prepares, once per process, one region of at least `bytes` for JIT memory.
 * It maps the region read-execute near this image and below 1 TiB, makes its
 * writable alias, asks the debugger to bless each of its pages, tells the
 * debugger to detach, wires the pages, and checks that code written through
 * the alias runs. A debugger that does not answer within a bound fails the
 * call. A later call with no more bytes than the region holds returns ready
 * at once; one with more returns smaller. It blocks for the seconds the
 * debugger takes, so call it from a worker thread, and never from a thread
 * that executes JIT code.
 */
[[nodiscard]] RegionStatus prepare_debugger_region(std::size_t bytes) noexcept;

/* Tells an attached debugger that services this protocol to detach, so a
 * process that will not use JIT memory does not stay under it. Does nothing
 * when no debugger is attached or the route does not exist. */
void release_debugger() noexcept;

/* The bytes of the prepared region, zero before it is ready. */
[[nodiscard]] std::size_t prepared_region_bytes() noexcept;

} // namespace uml::cpu::jit_memory
