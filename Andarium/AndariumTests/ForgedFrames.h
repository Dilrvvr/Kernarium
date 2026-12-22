// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef ANDARIUM_TESTS_FORGED_FRAMES_H
#define ANDARIUM_TESTS_FORGED_FRAMES_H

#import <Foundation/Foundation.h>
#include <mach/mach.h>

NS_ASSUME_NONNULL_BEGIN

/// Waits for `told` with a frame record of its own making above the wait: the
/// caller in it is `caller`, and the record after it is the one at `next`, or
/// this function's own when `next` is null.
FOUNDATION_EXPORT void andarium_test_wait_under_forged_frame(
    semaphore_t told, const void* caller, const void* _Nullable next);

NS_ASSUME_NONNULL_END

#endif
