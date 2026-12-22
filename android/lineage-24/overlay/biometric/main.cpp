// SPDX-License-Identifier: Apache-2.0

#define LOG_TAG "andarium.fingerprint"

#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <log/log.h>

#include <memory>
#include <string>

#include "Fingerprint.hpp"

using andarium::biometric::Fingerprint;
using andarium::biometric::Runtime;

// The fingerprint sensor of a guest started with the biometric product setting
// (ro.boot.product.hardware.sku is biometric or haptics_biometric; init starts
// this process only then). It listens for the host's approval before it
// registers, so a sensor that cannot be reached is never registered: the
// process ends, init does not restart a oneshot service, and Android sees no
// fingerprint hardware while the PIN keeps working.
int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(2);
    static Runtime runtime;
    if (!runtime.start()) {
        ALOGE("the sensor cannot start: exiting");
        return 1;
    }
    static std::shared_ptr<Fingerprint> hal = ndk::SharedRefBase::make<Fingerprint>(runtime);
    const std::string instance = std::string(Fingerprint::descriptor) + "/default";
    if (AServiceManager_addService(hal->asBinder().get(), instance.c_str()) != STATUS_OK) {
        ALOGE("cannot register %s", instance.c_str());
        return 1;
    }
    ABinderProcess_startThreadPool();
    ABinderProcess_joinThreadPool();
    return 1;  // joinThreadPool does not return.
}
