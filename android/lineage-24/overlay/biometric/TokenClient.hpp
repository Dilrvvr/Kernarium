// SPDX-License-Identifier: Apache-2.0
//
// The sensor's two calls to KeyMint's private service
// (kernarium.fingerprint.IFingerprintTokens/default, registered by the stock
// KeyMint process on the boots that have the sensor). The service is looked up
// without blocking, by retrying checkService on a thread of this class, never on
// a Binder thread and never on the worker. A call runs on that thread too, one
// at a time, and the worker abandons it after two seconds: the caller's
// `done` then runs with no answer, and a late answer is dropped. A call that
// waited behind a stalled one past its two seconds is not made at all.
#pragma once

#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

#include "sensor_core.hpp"
#include "worker.hpp"

namespace aidl::kernarium::fingerprint {
class IFingerprintTokens;
}

namespace andarium::biometric {
class TokenClient final : public Tokens {
public:
    explicit TokenClient(Worker& worker) : worker_(worker) {}
    ~TokenClient();
    TokenClient(const TokenClient&) = delete;
    TokenClient& operator=(const TokenClient&) = delete;

    void start();

    void verify(const AuthToken& token, int64_t expected_challenge,
                std::function<void(std::optional<int64_t>)> done) override;
    void mint(int64_t sid, int64_t authenticator_id, int64_t operation_id,
              std::function<void(std::optional<AuthToken>)> done) override;

    // The service's binder died.
    void service_died();

private:
    using Service = aidl::kernarium::fingerprint::IFingerprintTokens;
    struct Job {
        std::chrono::steady_clock::time_point deadline;
        std::function<void(Service*)> run;  // runs the call and posts its answer; called with null when there is no service
        std::function<void()> skip;         // the job's answer when it never ran
    };

    void enqueue(Job job);
    void loop();
    std::shared_ptr<Service> lookup();
    std::shared_ptr<Service> find_service();

    Worker& worker_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<Job> jobs_;
    std::shared_ptr<Service> service_;
    bool quit_ = false;
    bool dead_ = false;  // KeyMint died: the sensor takes no more token calls until the reboot
    std::thread thread_;
};
}  // namespace andarium::biometric
