// SPDX-License-Identifier: Apache-2.0
//
// The fingerprint HAL's Binder objects of the guest's sensor (android.hardware.biometrics.fingerprint,
// version 5): the HAL, its session and the cancellation signal of each started operation. They only
// translate: every call is checked for the caller (the framework's system_server runs as AID_SYSTEM,
// and nothing else may call any object of this process), turned into a task for the worker, and
// answered at once. What the sensor decides is sensor_core.hpp's.
#pragma once

#include <aidl/android/hardware/biometrics/fingerprint/BnFingerprint.h>

#include <atomic>
#include <memory>

#include "HostLink.hpp"
#include "TokenClient.hpp"
#include "fp_store.hpp"
#include "posix_files.hpp"
#include "sensor_core.hpp"
#include "worker.hpp"

namespace andarium::biometric {
// Everything the process owns, made once, for the life of the process.
class Runtime {
public:
    Runtime();
    // Binds the port and starts the threads; false when the sensor cannot work (it is then not registered).
    [[nodiscard]] bool start();

    Worker worker;
    PosixFiles files;
    Store store;
    HostLink host;
    TokenClient tokens;
    std::unique_ptr<Timers> timers;
    std::unique_ptr<Clock> clock;
    std::unique_ptr<Random> random;
    Sensor sensor;
    std::atomic<uint64_t> last_session{0};
};

class Fingerprint final : public aidl::android::hardware::biometrics::fingerprint::BnFingerprint {
public:
    explicit Fingerprint(Runtime& runtime) : runtime_(runtime) {}

    ndk::ScopedAStatus getSensorProps(std::vector<aidl::android::hardware::biometrics::fingerprint::SensorProps>* out) override;
    ndk::ScopedAStatus createSession(int32_t sensorId, int32_t userId,
                                     const std::shared_ptr<aidl::android::hardware::biometrics::fingerprint::ISessionCallback>& cb,
                                     std::shared_ptr<aidl::android::hardware::biometrics::fingerprint::ISession>* out) override;

private:
    Runtime& runtime_;
};
}  // namespace andarium::biometric
