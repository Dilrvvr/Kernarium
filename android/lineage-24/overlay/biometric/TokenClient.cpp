// SPDX-License-Identifier: Apache-2.0

#define LOG_TAG "andarium.fingerprint"

#include "TokenClient.hpp"

#include <aidl/kernarium/fingerprint/IFingerprintTokens.h>
#include <android/binder_manager.h>
#include <log/log.h>

#include <chrono>

namespace andarium::biometric {
using aidl::android::hardware::security::keymint::HardwareAuthenticatorType;
using aidl::android::hardware::security::keymint::HardwareAuthToken;
using aidl::android::hardware::security::secureclock::Timestamp;
using aidl::kernarium::fingerprint::IFingerprintTokens;

namespace {
constexpr auto call_budget = std::chrono::milliseconds(2000);
constexpr auto lookup_retry = std::chrono::milliseconds(500);

HardwareAuthToken to_keymint(const AuthToken& token) {
    HardwareAuthToken out;
    out.challenge = token.challenge;
    out.userId = token.user_id;
    out.authenticatorId = token.authenticator_id;
    out.authenticatorType = HardwareAuthenticatorType(token.authenticator_type);
    out.timestamp = Timestamp();
    out.timestamp.milliSeconds = token.timestamp_ms;
    out.mac = token.mac;
    return out;
}

AuthToken from_keymint(const HardwareAuthToken& token) {
    AuthToken out;
    out.challenge = token.challenge;
    out.user_id = token.userId;
    out.authenticator_id = token.authenticatorId;
    out.authenticator_type = int32_t(token.authenticatorType);
    out.timestamp_ms = token.timestamp.milliSeconds;
    out.mac = token.mac;
    return out;
}

void on_binder_died(void* cookie) {
    ALOGW("KeyMint's private service died");
    static_cast<TokenClient*>(cookie)->service_died();
}

// One call: its answer reaches `done` once, on the worker, from whichever of
// the call and the two-second timer comes first.
template <typename Answer>
struct Pending {
    explicit Pending(std::function<void(std::optional<Answer>)> done) : done(std::move(done)) {}
    void finish(std::optional<Answer> answer) {
        if (!done) return;
        auto callback = std::move(done);
        done = nullptr;
        callback(std::move(answer));
    }
    std::function<void(std::optional<Answer>)> done;
};
}  // namespace

TokenClient::~TokenClient() {
    {
        std::lock_guard lock(mutex_);
        quit_ = true;
    }
    wake_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void TokenClient::start() {
    thread_ = std::thread([this] { loop(); });
}

void TokenClient::service_died() {
    std::lock_guard lock(mutex_);
    dead_ = true;
    service_.reset();
    wake_.notify_all();
}

void TokenClient::enqueue(Job job) {
    {
        std::lock_guard lock(mutex_);
        jobs_.push_back(std::move(job));
    }
    wake_.notify_all();
}

std::shared_ptr<IFingerprintTokens> TokenClient::lookup() {
    static const std::string name = std::string(IFingerprintTokens::descriptor) + "/default";
    ndk::SpAIBinder binder(AServiceManager_checkService(name.c_str()));
    if (binder.get() == nullptr) return nullptr;
    auto service = IFingerprintTokens::fromBinder(binder);
    if (!service) return nullptr;
    static AIBinder_DeathRecipient* recipient = AIBinder_DeathRecipient_new(on_binder_died);
    if (AIBinder_linkToDeath(binder.get(), recipient, this) != STATUS_OK) return nullptr;
    ALOGI("found %s", name.c_str());
    return service;
}

// The service, looked up unless it is in hand or KeyMint has died; null when there is none.
std::shared_ptr<TokenClient::Service> TokenClient::find_service() {
    {
        std::lock_guard lock(mutex_);
        if (service_ || dead_) return service_;
    }
    auto service = lookup();
    std::lock_guard lock(mutex_);
    if (dead_ || !service) return nullptr;
    service_ = service;
    return service;
}

void TokenClient::loop() {
    for (;;) {
        find_service();  // after KeyMint's death it finds none until the reboot: jobs end unavailable
        std::unique_lock lock(mutex_);
        if (quit_) return;
        if (jobs_.empty()) {
            // With the service in hand the thread sleeps until a job or its death; without, it looks again soon;
            // after its death it only waits for jobs.
            if (service_) {
                wake_.wait(lock, [this] { return quit_ || !jobs_.empty() || !service_; });
            } else if (dead_) {
                wake_.wait(lock, [this] { return quit_ || !jobs_.empty(); });
            } else {
                wake_.wait_for(lock, lookup_retry, [this] { return quit_ || !jobs_.empty(); });
            }
            if (quit_) return;
            if (jobs_.empty()) continue;
        }
        Job job = std::move(jobs_.front());
        jobs_.pop_front();
        std::shared_ptr<Service> service = service_;
        lock.unlock();
        if (!service) service = find_service();
        if (std::chrono::steady_clock::now() > job.deadline) {
            job.skip();
        } else {
            job.run(service.get());
        }
    }
}

void TokenClient::verify(const AuthToken& token, int64_t expected_challenge,
                         std::function<void(std::optional<int64_t>)> done) {
    auto pending = std::make_shared<Pending<int64_t>>(std::move(done));
    const uint64_t timer = worker_.after(call_budget.count(), [pending] { pending->finish(std::nullopt); });
    enqueue(Job{std::chrono::steady_clock::now() + call_budget,
                [this, pending, timer, token, expected_challenge](Service* service) {
                    std::optional<int64_t> answer;
                    if (service != nullptr) {
                        int64_t sid = 0;
                        const auto status = service->verifyPasswordToken(to_keymint(token), expected_challenge, &sid);
                        if (status.isOk() && sid != 0) answer = sid;
                        if (!status.isOk()) ALOGW("verifyPasswordToken failed: %s", status.getDescription().c_str());
                    }
                    worker_.post([this, pending, timer, answer] {
                        worker_.cancel(timer);
                        pending->finish(answer);
                    });
                },
                [this, pending, timer] {
                    worker_.post([this, pending, timer] {
                        worker_.cancel(timer);
                        pending->finish(std::nullopt);
                    });
                }});
}

void TokenClient::mint(int64_t sid, int64_t authenticator_id, int64_t operation_id,
                       std::function<void(std::optional<AuthToken>)> done) {
    auto pending = std::make_shared<Pending<AuthToken>>(std::move(done));
    const uint64_t timer = worker_.after(call_budget.count(), [pending] { pending->finish(std::nullopt); });
    enqueue(Job{std::chrono::steady_clock::now() + call_budget,
                [this, pending, timer, sid, authenticator_id, operation_id](Service* service) {
                    std::optional<AuthToken> answer;
                    if (service != nullptr) {
                        HardwareAuthToken token;
                        const auto status = service->mintFingerprintToken(sid, authenticator_id, operation_id, &token);
                        if (status.isOk()) answer = from_keymint(token);
                        if (!status.isOk()) ALOGW("mintFingerprintToken failed: %s", status.getDescription().c_str());
                    }
                    worker_.post([this, pending, timer, answer] {
                        worker_.cancel(timer);
                        pending->finish(answer);
                    });
                },
                [this, pending, timer] {
                    worker_.post([this, pending, timer] {
                        worker_.cancel(timer);
                        pending->finish(std::nullopt);
                    });
                }});
}
}  // namespace andarium::biometric
