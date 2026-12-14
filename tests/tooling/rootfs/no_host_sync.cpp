// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Test support only: a library the golden data disk test inserts into sgdisk
 * (DYLD_INSERT_LIBRARIES). sgdisk calls sync() after it writes a partition
 * table, which waits for every mounted filesystem of the host, for seconds
 * while anything on the host writes. The test reads the image back through the
 * same host, so nothing it checks needs the image on a drive.
 */
#include <unistd.h>

namespace {

void leaveWritebackToTheHost() {}

struct Interpose final {
    const void* replacement;
    const void* replacee;
};

__attribute__((used, section("__DATA,__interpose"))) const Interpose interposers[] = {
    {reinterpret_cast<const void*>(&leaveWritebackToTheHost),
        reinterpret_cast<const void*>(&::sync)},
};

} // namespace
