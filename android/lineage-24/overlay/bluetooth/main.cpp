// SPDX-License-Identifier: Apache-2.0

#define LOG_TAG "andarium.bluetooth"

#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <log/log.h>

#include <memory>
#include <string>

#include "BluetoothHci.hpp"

using andarium::bluetooth::BluetoothHci;
using aidl::android::hardware::bluetooth::IBluetoothHci;

// The vendor Bluetooth HAL of a guest started with a Bluetooth controller. The
// service is declared in a manifest fragment on every boot (an AIDL service
// that is not declared cannot register) and started by init only when the host
// says it offers Bluetooth (ro.boot.kernarium.bluetooth=1), so the stack never
// finds it otherwise. Its packets reach the host application over vsock
// (HostLink).
int main() {
    // Two threads serve the stack: one call can wait for the host's socket
    // (a second at most) while another still closes the HAL.
    ABinderProcess_setThreadPoolMaxThreadCount(1);

    // The object lives as long as the process: the binder death notices reach
    // it through a pointer.
    static std::shared_ptr<BluetoothHci> hci = ndk::SharedRefBase::make<BluetoothHci>();
    // A HAL that cannot listen is not registered, so that no stack finds a HAL
    // that never answers: the process ends and init starts it again, with its own
    // backoff, as long as the property is set.
    if (!hci->start()) {
        ALOGE("the link cannot be made: exiting");
        return 1;
    }

    const std::string instance = std::string(IBluetoothHci::descriptor) + "/default";
    if (AServiceManager_addService(hci->asBinder().get(), instance.c_str()) != STATUS_OK) {
        ALOGE("cannot register %s", instance.c_str());
        return 1;
    }
    ABinderProcess_startThreadPool();
    ABinderProcess_joinThreadPool();
    return 1;  // joinThreadPool does not return.
}
