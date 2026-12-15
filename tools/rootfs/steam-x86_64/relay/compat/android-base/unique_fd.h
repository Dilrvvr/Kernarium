// SPDX-License-Identifier: Apache-2.0
// Compiled only into the controller relay shared with the Android image,
// whose sources are Apache-2.0.
#pragma once

#include <unistd.h>
#include <utility>

namespace android::base {

class unique_fd {
public:
    unique_fd() = default;
    explicit unique_fd(int fd) noexcept : fd_(fd) {}
    ~unique_fd() { reset(); }

    unique_fd(unique_fd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}

    unique_fd& operator=(unique_fd&& other) noexcept {
        if (this != &other) {
            reset(std::exchange(other.fd_, -1));
        }
        return *this;
    }

    int get() const noexcept { return fd_; }
    operator int() const noexcept { return fd_; }

    void reset(int fd = -1) noexcept {
        const int previous = std::exchange(fd_, fd);
        if (previous >= 0) {
            close(previous);
        }
    }

private:
    int fd_ = -1;
};

}  // namespace android::base
