// SPDX-License-Identifier: Apache-2.0

#define LOG_TAG "andarium.fingerprint"

#include "Fingerprint.hpp"

#include <aidl/android/hardware/biometrics/common/BnCancellationSignal.h>
#include <aidl/android/hardware/biometrics/fingerprint/BnSession.h>
#include <android/binder_auto_utils.h>
#include <android/binder_ibinder.h>
#include <log/log.h>
#include <sys/random.h>
#include <time.h>

#include <cerrno>
#include <cstring>

namespace andarium::biometric {
namespace fp = aidl::android::hardware::biometrics::fingerprint;
namespace common = aidl::android::hardware::biometrics::common;
namespace keymaster = aidl::android::hardware::keymaster;

namespace {
// system_server's uid. Every object of this process answers to it and to nobody else, whatever
// handle the caller holds.
constexpr uid_t system_uid = 1000;
constexpr int32_t sensor_id = 1;

bool from_system() { return AIBinder_getCallingUid() == system_uid; }
ndk::ScopedAStatus denied() { return ndk::ScopedAStatus::fromExceptionCode(EX_SECURITY); }
ndk::ScopedAStatus fine() { return ndk::ScopedAStatus::ok(); }

class WorkerTimers final : public Timers {
public:
    explicit WorkerTimers(Worker& worker) : worker_(worker) {}
    uint64_t after(int64_t milliseconds, std::function<void()> task) override {
        return worker_.after(milliseconds, std::move(task));
    }
    void cancel(uint64_t id) override {
        if (id != 0) worker_.cancel(id);
    }

private:
    Worker& worker_;
};

class BoottimeClock final : public Clock {
public:
    int64_t boottime_ms() override {
        timespec now{};
        clock_gettime(CLOCK_BOOTTIME, &now);
        return int64_t(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
    }
};

class KernelRandom final : public Random {
public:
    void fill(uint8_t* bytes, std::size_t size) override {
        std::size_t have = 0;
        while (have < size) {
            const ssize_t count = getrandom(bytes + have, size - have, 0);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) {
                ALOGE("no random bytes: %s", strerror(errno));
                _exit(1);
            }
            have += std::size_t(count);
        }
    }
};

fp::Error to_aidl(Err error) {
    switch (error) {
        case Err::hw_unavailable:
            return fp::Error::HW_UNAVAILABLE;
        case Err::timeout:
            return fp::Error::TIMEOUT;
        case Err::canceled:
            return fp::Error::CANCELED;
        case Err::unable_to_remove:
            return fp::Error::UNABLE_TO_REMOVE;
        default:
            return fp::Error::UNABLE_TO_PROCESS;
    }
}

AuthToken from_hat(const keymaster::HardwareAuthToken& hat) {
    AuthToken token;
    token.challenge = hat.challenge;
    token.user_id = hat.userId;
    token.authenticator_id = hat.authenticatorId;
    token.authenticator_type = int32_t(hat.authenticatorType);
    token.timestamp_ms = hat.timestamp.milliSeconds;
    token.mac = hat.mac;
    return token;
}

keymaster::HardwareAuthToken to_hat(const AuthToken& token) {
    keymaster::HardwareAuthToken hat;
    hat.challenge = token.challenge;
    hat.userId = token.user_id;
    hat.authenticatorId = token.authenticator_id;
    hat.authenticatorType = keymaster::HardwareAuthenticatorType(token.authenticator_type);
    hat.timestamp.milliSeconds = token.timestamp_ms;
    hat.mac = token.mac;
    return hat;
}

// The session callback of the framework, as the sensor's Events. Only the worker calls it.
class CallbackEvents final : public Events {
public:
    explicit CallbackEvents(std::shared_ptr<fp::ISessionCallback> callback) : callback_(std::move(callback)) {}

    void challenge_generated(int64_t challenge) override { note(callback_->onChallengeGenerated(challenge)); }
    void challenge_revoked(int64_t challenge) override { note(callback_->onChallengeRevoked(challenge)); }
    void error(Err error) override { note(callback_->onError(to_aidl(error), 0)); }
    void enrollment_progress(int32_t template_id, int32_t remaining) override {
        note(callback_->onEnrollmentProgress(template_id, remaining));
    }
    void authentication_succeeded(int32_t template_id, const AuthToken& token) override {
        note(callback_->onAuthenticationSucceeded(template_id, to_hat(token)));
    }
    void authentication_failed() override { note(callback_->onAuthenticationFailed()); }
    void lockout_timed(int64_t milliseconds) override { note(callback_->onLockoutTimed(milliseconds)); }
    void lockout_permanent() override { note(callback_->onLockoutPermanent()); }
    void lockout_cleared() override { note(callback_->onLockoutCleared()); }
    void enrollments_enumerated(const std::vector<int32_t>& ids) override { note(callback_->onEnrollmentsEnumerated(ids)); }
    void enrollments_removed(const std::vector<int32_t>& ids) override { note(callback_->onEnrollmentsRemoved(ids)); }
    void authenticator_id_retrieved(int64_t id) override { note(callback_->onAuthenticatorIdRetrieved(id)); }
    void authenticator_id_invalidated(int64_t id) override { note(callback_->onAuthenticatorIdInvalidated(id)); }
    void session_closed() override { note(callback_->onSessionClosed()); }

private:
    static void note(const ndk::ScopedAStatus& status) {
        if (!status.isOk()) ALOGW("a session callback failed: %s", status.getDescription().c_str());
    }
    std::shared_ptr<fp::ISessionCallback> callback_;
};

// The cancellation signal of one operation: it ends that operation and no other.
class CancelSignal final : public common::BnCancellationSignal {
public:
    CancelSignal(Runtime& runtime, uint64_t session, uint64_t seq) : runtime_(runtime), session_(session), seq_(seq) {}

    ndk::ScopedAStatus cancel() override {
        if (!from_system()) return denied();
        runtime_.worker.post([&runtime = runtime_, session = session_, seq = seq_] { runtime.sensor.cancel(session, seq); });
        return fine();
    }

private:
    Runtime& runtime_;
    uint64_t session_;
    uint64_t seq_;
};

class SessionImpl final : public fp::BnSession {
public:
    SessionImpl(Runtime& runtime, uint64_t id, std::shared_ptr<CallbackEvents> events)
        : runtime_(runtime), id_(id), events_(std::move(events)) {}

    ndk::ScopedAStatus generateChallenge() override {
        if (!from_system()) return denied();
        post([id = id_](Sensor& sensor) { sensor.generate_challenge(id); });
        return fine();
    }

    ndk::ScopedAStatus revokeChallenge(int64_t challenge) override {
        if (!from_system()) return denied();
        post([id = id_, challenge](Sensor& sensor) { sensor.revoke_challenge(id, challenge); });
        return fine();
    }

    ndk::ScopedAStatus enroll(const keymaster::HardwareAuthToken& hat, std::shared_ptr<common::ICancellationSignal>* out) override {
        if (!from_system()) return denied();
        const uint64_t seq = next_seq_++;
        *out = ndk::SharedRefBase::make<CancelSignal>(runtime_, id_, seq);
        post([id = id_, seq, token = from_hat(hat)](Sensor& sensor) { sensor.enroll(id, seq, token); });
        return fine();
    }

    ndk::ScopedAStatus authenticate(int64_t operationId, std::shared_ptr<common::ICancellationSignal>* out) override {
        if (!from_system()) return denied();
        const uint64_t seq = next_seq_++;
        *out = ndk::SharedRefBase::make<CancelSignal>(runtime_, id_, seq);
        post([id = id_, seq, operationId](Sensor& sensor) { sensor.authenticate(id, seq, operationId); });
        return fine();
    }

    ndk::ScopedAStatus detectInteraction(std::shared_ptr<common::ICancellationSignal>* out) override {
        if (!from_system()) return denied();
        const uint64_t seq = next_seq_++;
        *out = ndk::SharedRefBase::make<CancelSignal>(runtime_, id_, seq);
        post([id = id_, seq](Sensor& sensor) { sensor.detect_interaction(id, seq); });
        return fine();
    }

    ndk::ScopedAStatus enumerateEnrollments() override {
        if (!from_system()) return denied();
        post([id = id_](Sensor& sensor) { sensor.enumerate_enrollments(id); });
        return fine();
    }

    ndk::ScopedAStatus removeEnrollments(const std::vector<int32_t>& enrollmentIds) override {
        if (!from_system()) return denied();
        post([id = id_, enrollmentIds](Sensor& sensor) { sensor.remove_enrollments(id, enrollmentIds); });
        return fine();
    }

    ndk::ScopedAStatus getAuthenticatorId() override {
        if (!from_system()) return denied();
        post([id = id_](Sensor& sensor) { sensor.get_authenticator_id(id); });
        return fine();
    }

    ndk::ScopedAStatus invalidateAuthenticatorId() override {
        if (!from_system()) return denied();
        post([id = id_](Sensor& sensor) { sensor.invalidate_authenticator_id(id); });
        return fine();
    }

    ndk::ScopedAStatus resetLockout(const keymaster::HardwareAuthToken& hat) override {
        if (!from_system()) return denied();
        post([id = id_, token = from_hat(hat)](Sensor& sensor) { sensor.reset_lockout(id, token); });
        return fine();
    }

    ndk::ScopedAStatus close() override {
        if (!from_system()) return denied();
        runtime_.worker.post([&runtime = runtime_, id = id_, events = events_] { runtime.sensor.close_session(id, *events); });
        return fine();
    }

    // The sensor has no display and no pointer.
    ndk::ScopedAStatus onPointerDown(int32_t, int32_t, int32_t, float, float) override { return checked(); }
    ndk::ScopedAStatus onPointerUp(int32_t) override { return checked(); }
    ndk::ScopedAStatus onUiReady() override { return checked(); }
    ndk::ScopedAStatus onPointerDownWithContext(const fp::PointerContext&) override { return checked(); }
    ndk::ScopedAStatus onPointerUpWithContext(const fp::PointerContext&) override { return checked(); }
    ndk::ScopedAStatus onContextChanged(const common::OperationContext&) override { return checked(); }
    ndk::ScopedAStatus onPointerCancelWithContext(const fp::PointerContext&) override { return checked(); }
    ndk::ScopedAStatus setIgnoreDisplayTouches(bool) override { return checked(); }

    // The operation's context says how the framework uses it, which a sensor without a display does not need.
    ndk::ScopedAStatus authenticateWithContext(int64_t operationId, const common::OperationContext&,
                                               std::shared_ptr<common::ICancellationSignal>* out) override {
        return authenticate(operationId, out);
    }
    ndk::ScopedAStatus enrollWithContext(const keymaster::HardwareAuthToken& hat, const common::OperationContext&,
                                         std::shared_ptr<common::ICancellationSignal>* out) override {
        return enroll(hat, out);
    }
    ndk::ScopedAStatus detectInteractionWithContext(const common::OperationContext&,
                                                    std::shared_ptr<common::ICancellationSignal>* out) override {
        return detectInteraction(out);
    }

private:
    ndk::ScopedAStatus checked() { return from_system() ? fine() : denied(); }

    template <typename Call>
    void post(Call call) {
        runtime_.worker.post([&runtime = runtime_, call = std::move(call)] { call(runtime.sensor); });
    }

    Runtime& runtime_;
    uint64_t id_;
    std::shared_ptr<CallbackEvents> events_;
    std::atomic<uint64_t> next_seq_{1};
};

struct DeathCookie {
    Runtime* runtime;
    uint64_t session;
};

void on_callback_died(void* cookie) {
    const auto* death = static_cast<DeathCookie*>(cookie);
    death->runtime->worker.post([runtime = death->runtime, session = death->session] { runtime->sensor.session_died(session); });
}

void on_unlinked(void* cookie) { delete static_cast<DeathCookie*>(cookie); }

AIBinder_DeathRecipient* death_recipient() {
    static AIBinder_DeathRecipient* recipient = [] {
        AIBinder_DeathRecipient* made = AIBinder_DeathRecipient_new(on_callback_died);
        AIBinder_DeathRecipient_setOnUnlinked(made, on_unlinked);
        return made;
    }();
    return recipient;
}
}  // namespace

Runtime::Runtime()
    : store(files, "/data/vendor_de"),
      tokens(worker),
      timers(std::make_unique<WorkerTimers>(worker)),
      clock(std::make_unique<BoottimeClock>()),
      random(std::make_unique<KernelRandom>()),
      sensor(Env{store, host, tokens, *timers, *clock, *random}) {}

bool Runtime::start() {
    if (!host.start(
                [this](uint64_t number, Outcome outcome, std::optional<Secret> tag) {
                    worker.post([this, number, outcome, tag] { sensor.host_result(number, outcome, tag); });
                },
                [this] { worker.post([this] { sensor.host_lost(); }); })) {
        return false;
    }
    tokens.start();
    return true;
}

ndk::ScopedAStatus Fingerprint::getSensorProps(std::vector<fp::SensorProps>* out) {
    if (!from_system()) return denied();
    fp::SensorProps props;
    props.commonProps.sensorId = sensor_id;
    props.commonProps.sensorStrength = common::SensorStrength::STRONG;
    props.commonProps.maxEnrollmentsPerUser = 1;
    props.sensorType = fp::FingerprintSensorType::REAR;
    props.supportsNavigationGestures = false;
    props.supportsDetectInteraction = true;
    props.halHandlesDisplayTouches = false;
    props.halControlsIllumination = false;
    *out = {props};
    return fine();
}

ndk::ScopedAStatus Fingerprint::createSession(int32_t sensorId, int32_t userId, const std::shared_ptr<fp::ISessionCallback>& cb,
                                              std::shared_ptr<fp::ISession>* out) {
    if (!from_system()) return denied();
    if (sensorId != sensor_id || userId < 0 || cb == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    const uint64_t id = ++runtime_.last_session;
    auto events = std::make_shared<CallbackEvents>(cb);
    auto session = ndk::SharedRefBase::make<SessionImpl>(runtime_, id, events);
    auto* cookie = new DeathCookie{&runtime_, id};
    if (AIBinder_linkToDeath(cb->asBinder().get(), death_recipient(), cookie) != STATUS_OK) {
        delete cookie;
        ALOGW("the session callback cannot be watched for death");
    }
    runtime_.worker.post([&runtime = runtime_, id, user = int(userId), events] { runtime.sensor.open_session(id, user, events); });
    *out = session;
    ALOGI("session %llu opened for user %d", static_cast<unsigned long long>(id), userId);
    return fine();
}
}  // namespace andarium::biometric
