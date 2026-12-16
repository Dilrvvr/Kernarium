// SPDX-License-Identifier: Apache-2.0
//
// The record store's file system calls on a POSIX system (fp_store.hpp). A file
// is read with a bound on its size, never through a symbolic link, and a
// missing file counts as absent only when its directory can be searched.
#pragma once

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <string>

#include "fp_store.hpp"

namespace andarium::biometric {
class PosixFiles final : public Files {
public:
    Presence read(const std::string& path, std::vector<uint8_t>& out) override {
        out.clear();
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) {
            if (errno == ENOENT && ::access(parent(path).c_str(), R_OK | X_OK) == 0) return Presence::absent;
            return Presence::unreadable;
        }
        // One byte more than a record: a longer file is not a record.
        uint8_t buffer[record_size + 1];
        std::size_t have = 0;
        for (;;) {
            const ssize_t count = ::read(fd, buffer + have, sizeof(buffer) - have);
            if (count < 0 && errno == EINTR) continue;
            if (count < 0) {
                ::close(fd);
                return Presence::unreadable;
            }
            if (count == 0 || (have += std::size_t(count)) == sizeof(buffer)) break;
        }
        ::close(fd);
        out.assign(buffer, buffer + have);
        return Presence::present;
    }

    bool write_synced(const std::string& path, std::span<const uint8_t> data) override {
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0) return false;
        std::size_t done = 0;
        while (done < data.size()) {
            const ssize_t count = ::write(fd, data.data() + done, data.size() - done);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) {
                ::close(fd);
                return false;
            }
            done += std::size_t(count);
        }
        const bool synced = ::fsync(fd) == 0;
        return ::close(fd) == 0 && synced;
    }

    bool rename(const std::string& from, const std::string& to) override { return ::rename(from.c_str(), to.c_str()) == 0; }

    bool unlink(const std::string& path) override { return ::unlink(path.c_str()) == 0 || errno == ENOENT; }

    bool sync_dir(const std::string& dir) override {
        const int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0) return false;
        const bool synced = ::fsync(fd) == 0;
        return ::close(fd) == 0 && synced;
    }

private:
    static std::string parent(const std::string& path) {
        const auto slash = path.rfind('/');
        return slash == std::string::npos ? "." : path.substr(0, slash == 0 ? 1 : slash);
    }
};
}  // namespace andarium::biometric
