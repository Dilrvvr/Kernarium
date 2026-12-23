// SPDX-License-Identifier: GPL-2.0-or-later

#include "cold_metal_shader_cache.hpp"

#include "process_cache_location.hpp"

#include <CoreFoundation/CoreFoundation.h>

#include <dlfcn.h>
#include <signal.h>
#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <system_error>
#include <vector>

namespace uml::gpu {

namespace {

namespace fs = std::filesystem;

/* A launch's directory is named by its process's number. */
bool belongs_to_a_gone_process(const std::string& name) noexcept {
    pid_t process = 0;
    const char* const last = name.data() + name.size();
    const auto parsed = std::from_chars(name.data(), last, process);
    return parsed.ec == std::errc{} && parsed.ptr == last && process > 0 && kill(process, 0) != 0 &&
        errno == ESRCH;
}

void remove_caches_of_gone_processes(const fs::path& parent) {
    std::vector<fs::path> gone;
    std::error_code error;
    for (fs::directory_iterator entry(parent, error); !error && entry != fs::directory_iterator{};
        entry.increment(error)) {
        if (belongs_to_a_gone_process(entry->path().filename().string()))
            gone.push_back(entry->path());
    }
    for (const fs::path& directory : gone)
        remove_cold_metal_shader_cache(directory);
}

} // namespace

std::optional<fs::path> use_cold_metal_shader_cache(
    const fs::path& parent, std::string& reason) noexcept try {
    using SetShaderCachePath = void (*)(CFStringRef);
    void* const symbol = dlsym(RTLD_DEFAULT, "MTLSetShaderCachePath");
    if (symbol == nullptr) {
        reason = "Metal has no MTLSetShaderCachePath";
        return std::nullopt;
    }
    remove_caches_of_gone_processes(parent);
    const fs::path directory = parent / std::to_string(getpid());
    std::error_code error;
    /* An earlier process with this number may have left one. */
    fs::remove_all(directory, error);
    if (!error)
        fs::create_directories(directory, error);
    if (error) {
        reason = "cannot make " + directory.string() + " empty: " + error.message();
        return std::nullopt;
    }
    CFStringRef const path =
        CFStringCreateWithCString(kCFAllocatorDefault, directory.c_str(), kCFStringEncodingUTF8);
    if (path == nullptr) {
        reason = directory.string() + " is not UTF-8";
        return std::nullopt;
    }
    reinterpret_cast<SetShaderCachePath>(symbol)(path);
    CFRelease(path);
    return directory;
} catch (...) {
    reason = "out of memory";
    return std::nullopt;
}

std::optional<fs::path> use_own_cold_metal_shader_cache(std::string& reason) noexcept try {
    const auto identifier = main_bundle_identifier();
    const auto root = darwin_user_cache_directory();
    if (!identifier || !root) {
        reason = "this process has no cache directory of its own";
        return std::nullopt;
    }
    return use_cold_metal_shader_cache(*root / *identifier / "cold-metal-cache", reason);
} catch (...) {
    reason = "out of memory";
    return std::nullopt;
}

void remove_cold_metal_shader_cache(const fs::path& directory) noexcept try {
    std::error_code ignored;
    fs::remove_all(directory, ignored);
} catch (...) {
}

} // namespace uml::gpu
