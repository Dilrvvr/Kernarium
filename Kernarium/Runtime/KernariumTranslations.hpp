// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "KernariumRuntime.h"
#include "platform/descriptor.hpp"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <limits.h>
#include <unistd.h>

namespace kernarium::translations {

/* The folder and key a run keeps the x86-64 JIT's translations with across
 * app starts (runtime API 71). The emulator takes the key over a descriptor
 * (darwin/cpu/x86_64/jit/README.md, "Translated code store"), so it is in no
 * argument, variable or file, and the runtime holds no copy of it once the
 * request is read. What is not valid is dropped with a line: the folder never
 * fails a boot. */

/* What a request states before the folder and key were added to it. */
inline constexpr std::size_t bootSizeBeforeTranslations =
    offsetof(kernarium_runtime_boot, x86_translation_directory);

struct Store final {
    std::string directory;
    /* The read end of the pipe that holds the key, until the first run of the
     * handle takes it. */
    uml::platform::UniqueDescriptor key;
    /* Its number, which every boot's arguments name: the handle reads it at
     * its first run only. */
    int number {-1};

    void appendArguments(std::vector<std::string>& arguments) const
    {
        arguments.emplace_back("--x86-code-cache=" + directory);
        arguments.emplace_back("--x86-code-cache-key-fd=" + std::to_string(number));
    }

    /* For the run that is about to start: it reads the key and closes the
     * descriptor, whatever becomes of it. */
    void handOver() noexcept { (void)key.release(); }
};

/* A pipe that holds `key` with its writing end closed, above the standard
 * descriptors, which is what the emulator accepts; empty if the system gives
 * none. A pipe takes the 32 bytes without a reader. */
[[nodiscard]] inline uml::platform::UniqueDescriptor keyDescriptor(
    const std::uint8_t* key) noexcept
{
    int ends[2] {-1, -1};
    if (::pipe(ends) != 0)
        return {};
    uml::platform::UniqueDescriptor read {ends[0]};
    uml::platform::UniqueDescriptor write {ends[1]};
    std::size_t sent = 0;
    while (sent < KERNARIUM_RUNTIME_TRANSLATION_KEY_BYTES) {
        const auto count = ::write(
            write.get(), key + sent, KERNARIUM_RUNTIME_TRANSLATION_KEY_BYTES - sent);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return {};
        sent += static_cast<std::size_t>(count);
    }
    return uml::platform::UniqueDescriptor {
        ::fcntl(read.get(), F_DUPFD_CLOEXEC, STDERR_FILENO + 1)};
}

/* The store of a run whose JIT has `jitCacheBudget` bytes of cache, or none. A
 * run on the gadget engine keeps no translations and its key is not read. A
 * request whose struct_size does not cover both fields states none. */
[[nodiscard]] inline std::optional<Store> open(const kernarium_runtime_boot& boot,
    std::size_t jitCacheBudget, std::FILE* log)
{
    if (boot.struct_size < bootSizeBeforeTranslations +
            sizeof(boot.x86_translation_directory) + sizeof(boot.x86_translation_key) ||
        jitCacheBudget == 0 ||
        (boot.x86_translation_directory == nullptr && boot.x86_translation_key == nullptr))
        return std::nullopt;
    const auto drop = [log](const char* why) {
        std::fprintf(log, "Kernarium: keeping no x86 translations: %s\n", why);
        return std::nullopt;
    };
    if (boot.x86_translation_directory == nullptr || boot.x86_translation_key == nullptr)
        return drop("the folder and the key are stated together");
    const std::size_t length = ::strnlen(boot.x86_translation_directory, PATH_MAX);
    if (length == PATH_MAX || boot.x86_translation_directory[0] != '/')
        return drop("the folder is not an absolute path");
    Store store {.directory = std::string {boot.x86_translation_directory, length},
        .key = keyDescriptor(boot.x86_translation_key)};
    if (store.key.get() < 0)
        return drop("the key cannot be passed");
    store.number = store.key.get();
    return store;
}

} // namespace kernarium::translations
