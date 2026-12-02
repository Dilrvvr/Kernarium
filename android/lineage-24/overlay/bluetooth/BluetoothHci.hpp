// SPDX-License-Identifier: Apache-2.0
//
// android.hardware.bluetooth.IBluetoothHci/default for the guest: the stack's
// HCI packets go to the host application's LE controller over the private
// stream (HostLink) and its events and ACL data come back, in order. The
// stack's callback is called with no lock of the HAL held, and only for the
// stack (the initialize, named by a client id) that the call was made for: a
// completion, an event or a death notice that comes after that stack closed
// reaches no later one (ClientBinding). The HAL's state is the HalCore's.
#pragma once

#include <aidl/android/hardware/bluetooth/BnBluetoothHci.h>
#include <aidl/android/hardware/bluetooth/IBluetoothHciCallbacks.h>
#include <android/binder_auto_utils.h>

#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

#include "HostLink.hpp"
#include "client_binding.hpp"

namespace andarium::bluetooth {
class BluetoothHci final : public aidl::android::hardware::bluetooth::BnBluetoothHci, private StackPort {
public:
    using Callbacks = aidl::android::hardware::bluetooth::IBluetoothHciCallbacks;

    BluetoothHci();

    // Starts the link. Called once, after the object is held by a shared
    // pointer; false when the link cannot be made (the HAL then does not register).
    [[nodiscard]] bool start();

    ndk::ScopedAStatus initialize(const std::shared_ptr<Callbacks>& callback) override;
    ndk::ScopedAStatus close() override;
    ndk::ScopedAStatus sendHciCommand(const std::vector<uint8_t>& command) override;
    ndk::ScopedAStatus sendAclData(const std::vector<uint8_t>& data) override;
    ndk::ScopedAStatus sendScoData(const std::vector<uint8_t>& data) override;
    ndk::ScopedAStatus sendIsoData(const std::vector<uint8_t>& data) override;

    // The process of the stack `client` died (its callback binder is gone).
    void callback_died(ClientId client);

private:
    void init_complete(ClientId client, InitStatus status) override;
    void event(ClientId client, std::span<const uint8_t> packet) override;
    void acl(ClientId client, std::span<const uint8_t> packet) override;

    // Records the stack and opens the link for it, or says why not. Called with
    // lifecycle_mutex_ held; calls nothing of the stack.
    std::optional<InitStatus> open_locked(const std::shared_ptr<Callbacks>& callback);
    void unlink(ClientId client, const std::shared_ptr<Callbacks>& callback);

    HostLink link_;
    // Serializes initialize, close and the stack's death: one stack at a time
    // is opened or closed. Never held by a call that the host's stream makes,
    // and never across a call into the stack.
    std::mutex lifecycle_mutex_;
    ClientId last_client_ = 0;  // under lifecycle_mutex_
    ClientBinding<Callbacks> binding_;
    ndk::ScopedAIBinder_DeathRecipient death_recipient_;
};
}  // namespace andarium::bluetooth
