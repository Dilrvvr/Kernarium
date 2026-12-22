// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef ANDARIUM_TESTS_FORGED_FRAMES_H
#define ANDARIUM_TESTS_FORGED_FRAMES_H

#import <Foundation/Foundation.h>
#include <mach-o/dyld_images.h>
#include <mach/mach.h>

NS_ASSUME_NONNULL_BEGIN

/// Waits for `told` with a frame record of its own making above the wait: the
/// caller in it is `caller`, and the record after it is the one at `next`, or
/// this function's own when `next` is null.
FOUNDATION_EXPORT void andarium_test_wait_under_forged_frame(
    semaphore_t told, const void* caller, const void* _Nullable next);

/// A list of one image, with a word of data between two of code. The end of its
/// path cannot be read.
FOUNDATION_EXPORT bool andarium_test_forged_images(struct dyld_all_image_infos* list);
/// Its words: 0 is code, 1 the data and 2 code again.
FOUNDATION_EXPORT const void* andarium_test_forged_place(int index);

NS_ASSUME_NONNULL_END

#endif
