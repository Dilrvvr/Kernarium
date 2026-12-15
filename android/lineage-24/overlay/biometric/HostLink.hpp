// SPDX-License-Identifier: Apache-2.0
//
// The guest end of the private fingerprint stream (biometric_wire.hpp): the
// sensor listens on vsock port 706 before it registers, takes the host (CID 2)
// once per boot and nothing else, and speaks the protocol of host_protocol.hpp
// on it. One thread reads the stream and the listener; the worker writes. Each
// started frame must be whole within two seconds and a connection that does
// not send READY within five seconds is closed. An idle stream may stay silent
// as long as it likes. When the stream ends, for whatever reason, the link is
// over until the next boot: no later connection is taken.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>

#include <android-base/unique_fd.h>

#include "host_protocol.hpp"
#include "sensor_core.hpp"

namespace andarium::biometric {
class HostLink final : public Host {
public:
    using OnResult = std::function<void(uint64_t number, Outcome outcome, std::optional<Secret> tag)>;
    using OnLost = std::function<void()>;

    HostLink();
    ~HostLink();
    HostLink(const HostLink&) = delete;
    HostLink& operator=(const HostLink&) = delete;

    // Makes the listener and starts the thread; false (the reason is logged) when the port cannot be had.
    // Both callbacks run on the link thread and must only post work.
    [[nodiscard]] bool start(OnResult on_result, OnLost on_lost);

    bool ready() override;
    uint64_t enrol(uint32_t user, uint32_t template_id, const Secret& nonce) override;
    uint64_t auth(uint32_t user, uint32_t template_id, const Secret& nonce, const Secret& tag) override;
    void cancel(uint64_t number) override;

private:
    void serve(android::base::unique_fd listener);
    void accept_host(int listener, android::base::unique_fd& stream);
    // False: the stream ended.
    bool read_stream(android::base::unique_fd& stream);
    void lose(android::base::unique_fd& stream, const char* why);
    // With the mutex held.
    bool send(const std::vector<uint8_t>& frame);

    android::base::unique_fd wake_;
    std::atomic<bool> quit_{false};
    std::mutex mutex_;
    HostProtocol protocol_;
    int stream_fd_ = -1;
    bool dead_ = false;
    bool accepted_once_ = false;
    uint64_t frames_in_ = 0;  // the serve thread's count of whole frames
    FrameReader reader_{Direction::from_host};
    OnResult on_result_;
    OnLost on_lost_;
    std::thread thread_;
};
}  // namespace andarium::biometric
