// SPDX-License-Identifier: GPL-2.0-or-later
#import "ForgedFrames.h"

__attribute__((noinline)) void andarium_test_wait_under_forged_frame(
    semaphore_t told, const void* caller, const void* next) {
    const void* record[2] = {next != nullptr ? next : __builtin_frame_address(0), caller};
    // The wait is a system call's stub, which makes no frame: the record is the first one above it.
    register uint64_t semaphore asm("x0") = told;
    asm volatile("mov x19, x29\n"
                 "mov x29, %1\n"
                 "bl _semaphore_wait\n"
                 "mov x29, x19\n"
        : "+r"(semaphore)
        : "r"(record)
        : "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14",
        "x15", "x16", "x17", "x19", "lr", "cc", "memory");
}
