/* SPDX-License-Identifier: GPL-2.0-or-later */
/* What the probes built for both x86 ABIs share: each ABI's system call
 * numbers and entry, the calls whose arguments differ, and the process entry.
 * A probe defines `extern "C" int probe_main(long *stack)`, which receives the
 * initial stack (argc, then argv); its return value is the exit status. */
#pragma once

namespace linux_abi {

#if defined(__x86_64__)
inline constexpr const char* abi = "x86-64";
constexpr long nr_read = 0, nr_write = 1, nr_open = 2, nr_close = 3, nr_mmap = 9, nr_mprotect = 10,
               nr_munmap = 11, nr_ioctl = 16, nr_pread64 = 17, nr_pwrite64 = 18,
               nr_sched_yield = 24, nr_mremap = 25, nr_madvise = 28, nr_shmget = 29, nr_shmat = 30,
               nr_shmctl = 31, nr_nanosleep = 35, nr_getpid = 39, nr_socket = 41, nr_sendto = 44,
               nr_bind = 49, nr_setsockopt = 54, nr_fork = 57, nr_vfork = 58, nr_exit = 60,
               nr_wait4 = 61, nr_kill = 62, nr_shmdt = 67, nr_ftruncate = 77, nr_unlink = 87,
               nr_prctl = 157, nr_io_setup = 206, nr_exit_group = 231, nr_memfd_create = 319,
               nr_io_uring_setup = 425, nr_io_uring_enter = 426, nr_io_uring_register = 427;
#else
inline constexpr const char* abi = "i386";
/* nr_mmap is mmap2, whose offset counts 4 KiB pages: see map_memory(). */
constexpr long nr_read = 3, nr_write = 4, nr_open = 5, nr_close = 6, nr_mmap = 192,
               nr_mprotect = 125, nr_munmap = 91, nr_ioctl = 54, nr_pread64 = 180,
               nr_pwrite64 = 181, nr_sched_yield = 158, nr_mremap = 163, nr_madvise = 219,
               nr_shmget = 395, nr_shmat = 397, nr_shmctl = 396, nr_nanosleep = 162, nr_getpid = 20,
               nr_socket = 359, nr_sendto = 369, nr_bind = 361, nr_setsockopt = 366, nr_fork = 2,
               nr_vfork = 190, nr_exit = 1, nr_wait4 = 114, nr_kill = 37, nr_shmdt = 398,
               nr_ftruncate = 93, nr_unlink = 10, nr_prctl = 172, nr_io_setup = 245,
               nr_exit_group = 252, nr_memfd_create = 356, nr_io_uring_setup = 425,
               nr_io_uring_enter = 426, nr_io_uring_register = 427;
#endif

/* A pointer-sized unsigned integer: 32 bits under i386. */
using word = unsigned long;

inline long raw_syscall(
    long number, long a0 = 0, long a1 = 0, long a2 = 0, long a3 = 0, long a4 = 0, long a5 = 0) {
    long result;
#if defined(__x86_64__)
    register long r10 __asm__("r10") = a3;
    register long r8 __asm__("r8") = a4;
    register long r9 __asm__("r9") = a5;
    __asm__ volatile("syscall"
        : "=a"(result)
        : "a"(number), "D"(a0), "S"(a1), "d"(a2), "r"(r10), "r"(r8), "r"(r9)
        : "rcx", "r11", "memory", "cc");
#else
    /* The sixth argument goes in EBP, which an operand cannot name: pushed
	 * first, from its slot while ESP is still the compiler's, then loaded
	 * from the stack after EBP is saved. */
    __asm__ volatile("push %7\n\tpush %%ebp\n\tmov 4(%%esp), %%ebp\n\tint $0x80\n\t"
                     "pop %%ebp\n\tadd $4, %%esp"
        : "=a"(result)
        : "a"(number), "b"(a0), "c"(a1), "d"(a2), "S"(a3), "D"(a4), "m"(a5)
        : "memory", "cc");
#endif
    return result;
}

/* Whether a system call's result is one of the error numbers. A mapping may
 * sit above 2 GiB under i386, where it reads as negative. */
inline bool failed(long result) {
    return result < 0 && result > -4096;
}

/* mmap() with a byte offset, a multiple of 4 KiB, under both ABIs. */
inline long map_memory(word length, long protection, long flags, long fd = -1, word offset = 0) {
#if defined(__x86_64__)
    const word operand = offset;
#else
    const word operand = offset >> 12;
#endif
    return raw_syscall(
        nr_mmap, 0, static_cast<long>(length), protection, flags, fd, static_cast<long>(operand));
}

/* pread() and pwrite() with a byte offset: i386 takes it in two registers. */
inline long transfer_at(
    long number, long fd, const void* buffer, word length, unsigned long long offset) {
#if defined(__x86_64__)
    return raw_syscall(number, fd, reinterpret_cast<long>(buffer), static_cast<long>(length),
        static_cast<long>(offset));
#else
    return raw_syscall(number, fd, reinterpret_cast<long>(buffer), static_cast<long>(length),
        static_cast<long>(offset), static_cast<long>(offset >> 32));
#endif
}

inline long read_at(long fd, void* buffer, word length, unsigned long long offset) {
    return transfer_at(nr_pread64, fd, buffer, length, offset);
}

inline long write_at(long fd, const void* buffer, word length, unsigned long long offset) {
    return transfer_at(nr_pwrite64, fd, buffer, length, offset);
}

} // namespace linux_abi

extern "C" {

/* The compiler may turn a loop or an initializer into these; a freestanding
 * program has no libc to provide them. */
void* memset(void* destination, int value, unsigned long count) {
    void* result = destination;
    __asm__ volatile("rep stosb" : "+D"(destination), "+c"(count) : "a"(value) : "memory");
    return result;
}

void* memcpy(void* destination, const void* source, unsigned long count) {
    void* result = destination;
    __asm__ volatile("rep movsb" : "+D"(destination), "+S"(source), "+c"(count) : : "memory");
    return result;
}

int probe_main(long* stack);

[[noreturn]] void probe_entry(long* stack) {
    linux_abi::raw_syscall(linux_abi::nr_exit_group, probe_main(stack));
    __builtin_trap();
}
}

/* The entry aligns the stack as a C function's caller does. */
#if defined(__x86_64__)
__asm__(".text\n"
        ".global _start\n"
        ".type _start,@function\n"
        "_start:\n"
        "	xor %ebp, %ebp\n"
        "	mov %rsp, %rdi\n"
        "	and $-16, %rsp\n"
        "	call probe_entry\n"
        "	hlt\n"
        ".size _start,.-_start\n");
#else
__asm__(".text\n"
        ".global _start\n"
        ".type _start,@function\n"
        "_start:\n"
        "	xor %ebp, %ebp\n"
        "	mov %esp, %eax\n"
        "	and $-16, %esp\n"
        "	sub $12, %esp\n"
        "	push %eax\n"
        "	call probe_entry\n"
        "	hlt\n"
        ".size _start,.-_start\n");
#endif
