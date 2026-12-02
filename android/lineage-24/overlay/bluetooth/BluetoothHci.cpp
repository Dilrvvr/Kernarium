// SPDX-License-Identifier: Apache-2.0

#define LOG_TAG "andarium.bluetooth"

#include "BluetoothHci.hpp"

#include <android/binder_auto_utils.h>
#include <log/log.h>

#include <atomic>
#include <cstdint>
#include <utility>

namespace andarium::bluetooth {
using aidl::android::hardware::bluetooth::IBluetoothHciCallbacks;
using aidl::android::hardware::bluetooth::Status;

namespace {
Status status_of(InitStatus status) {
    switch (status) {
        case InitStatus::success: return Status::SUCCESS;
        case InitStatus::already_initialized: return Status::ALREADY_INITIALIZED;
        case InitStatus::unable_to_open_interface: return Status::UNABLE_TO_OPEN_INTERFACE;
        case InitStatus::hardware_initialization_error: return Status::HARDWARE_INITIALIZATION_ERROR;
        case InitStatus::unknown: break;
    }
    return Status::UNKNOWN;
}

// The one service object of the process, for the death notices: the binder of a
// stack that died hands this the cookie it was linked with, which is the id of
// that stack's initialize and nothing else (the object lives as long as the
// process, and a notice for a stack that is no longer the recorded one is none).
std::atomic<BluetoothHci*> service{nullptr};
void* cookie_of(ClientId client) { return reinterpret_cast<void*>(static_cast<uintptr_t>(client)); }
void on_death(void* cookie) {
    if (auto* hci = service.load()) hci->callback_died(static_cast<ClientId>(reinterpret_cast<uintptr_t>(cookie)));
}

// The calls the stack makes with a packet that is not worth a log line each
// are counted by the core; these are the ones that say something once.
std::atomic<bool> logged_sco{false};
std::atomic<bool> logged_iso{false};
}  // namespace

BluetoothHci::BluetoothHci() : link_(*this), death_recipient_(AIBinder_DeathRecipient_new(on_death)) {
    service = this;
}

bool BluetoothHci::start() { return link_.start(); }

ndk::ScopedAStatus BluetoothHci::initialize(const std::shared_ptr<IBluetoothHciCallbacks>& callback) {
    if (callback == nullptr) {
        ALOGE("initialize without a callback");
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    std::optional<InitStatus> refused;
    {
        std::lock_guard lifecycle(lifecycle_mutex_);
        refused = open_locked(callback);
    }
    // A refused stack is told with no lock of the HAL held.
    if (refused) {
        ALOGW("initialize refused: %s",
              *refused == InitStatus::already_initialized ? "the HAL is open" : "the stack or the link is not usable");
        callback->initializationComplete(status_of(*refused));
    }
    return ndk::ScopedAStatus::ok();
}

std::optional<InitStatus> BluetoothHci::open_locked(const std::shared_ptr<IBluetoothHciCallbacks>& callback) {
    // The stack that is open keeps its callback: a second one is told so, and
    // is recorded nowhere.
    if (binding_.bound()) return InitStatus::already_initialized;
    const ClientId client = ++last_client_;
    binding_.bind(client, callback);
    // The stack's process dying is the stack closing: the host is told so and
    // starts clean. A binder that cannot be watched is no stack to open for.
    if (const auto linked = AIBinder_linkToDeath(callback->asBinder().get(), death_recipient_.get(), cookie_of(client));
        linked != STATUS_OK) {
        ALOGE("cannot watch the stack's callback (status %d)", int(linked));
        binding_.release(client);
        return InitStatus::unable_to_open_interface;
    }
    if (const auto status = link_.initialize(client); status != InitStatus::success) {
        unlink(client, binding_.release(client));
        return status;
    }
    return std::nullopt;
}

// The recorded stack closes: whoever calls (the stack, its death), under the
// lifecycle mutex, so that the stack that closes is the one that was recorded
// when it was decided.
ndk::ScopedAStatus BluetoothHci::close() {
    std::lock_guard lifecycle(lifecycle_mutex_);
    const auto [client, callback] = binding_.release_any();
    unlink(client, callback);
    link_.close();
    return ndk::ScopedAStatus::ok();
}

void BluetoothHci::callback_died(ClientId client) {
    std::lock_guard lifecycle(lifecycle_mutex_);
    // A notice for a stack that has closed, or been replaced, is none: the
    // stack now recorded is not the one that died.
    const auto callback = binding_.release(client);
    if (callback == nullptr) return;
    ALOGW("the stack's process died");
    unlink(client, callback);
    link_.close();
}

void BluetoothHci::unlink(ClientId client, const std::shared_ptr<IBluetoothHciCallbacks>& callback) {
    if (callback != nullptr) {
        AIBinder_unlinkToDeath(callback->asBinder().get(), death_recipient_.get(), cookie_of(client));
    }
}

// Every call that sends something to the host answers the stack at once: what
// the host cannot take is dropped by the core and counted, as a controller
// that is not there would drop it.
ndk::ScopedAStatus BluetoothHci::sendHciCommand(const std::vector<uint8_t>& command) {
    link_.command(command);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus BluetoothHci::sendAclData(const std::vector<uint8_t>& data) {
    link_.acl(data);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus BluetoothHci::sendScoData(const std::vector<uint8_t>&) {
    if (!logged_sco.exchange(true)) ALOGW("SCO data is not carried: the controller has no SCO");
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus BluetoothHci::sendIsoData(const std::vector<uint8_t>&) {
    if (!logged_iso.exchange(true)) ALOGW("ISO data is not carried: the controller has no ISO");
    return ndk::ScopedAStatus::ok();
}

void BluetoothHci::init_complete(ClientId client, InitStatus status) {
    // The stack this completion is for, if it is still the recorded one: its
    // callback is called, and a failure ends only that stack's recording. A
    // completion that arrives after that stack closed finds nobody.
    const auto callback = binding_.callback(client);
    if (callback == nullptr) return;
    callback->initializationComplete(status_of(status));
    // A failed initialization leaves no stack open (the core has closed it):
    // the next initialize is a new one.
    if (status != InitStatus::success) unlink(client, binding_.release(client));
}

void BluetoothHci::event(ClientId client, std::span<const uint8_t> packet) {
    if (const auto callback = binding_.callback(client)) {
        callback->hciEventReceived(std::vector<uint8_t>(packet.begin(), packet.end()));
    }
}

void BluetoothHci::acl(ClientId client, std::span<const uint8_t> packet) {
    if (const auto callback = binding_.callback(client)) {
        callback->aclDataReceived(std::vector<uint8_t>(packet.begin(), packet.end()));
    }
}
}  // namespace andarium::bluetooth
