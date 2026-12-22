// SPDX-License-Identifier: GPL-2.0-or-later
// org.freedesktop.UPower for the guest, in place of upowerd. The battery is the
// one the host reports over virtio vsock; with no report there is none. One
// event loop and no timer: an idle guest is never woken by this.

#include "battery_state.hpp"

#include <systemd/sd-bus.h>
#include <systemd/sd-daemon.h>
#include <systemd/sd-event.h>

#include <linux/vm_sockets.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <type_traits>

namespace battery = kernarium::battery;

namespace {

constexpr const char* busName = "org.freedesktop.UPower";
constexpr const char* daemonPath = "/org/freedesktop/UPower";
constexpr const char* daemonInterface = "org.freedesktop.UPower";
constexpr const char* deviceInterface = "org.freedesktop.UPower.Device";
// The interface the image's own upower implements.
constexpr const char* daemonVersion = "1.91.5";

class Service;

struct Object {
    Service* service;
    battery::Device kind;
    sd_bus_slot* slot{};
};

class Service {
public:
    int run();
    [[nodiscard]] const std::optional<battery::Reading>& reading() const {
        return reading_;
    }
    [[nodiscard]] std::uint64_t updated() const {
        return updated_;
    }
    void apply(const std::optional<battery::Reading>& reading);
    int accept();
    int receive();

private:
    int add(Object& object);
    void remove(Object& object);
    void announce(const char* signal, battery::Device device);
    void changed(const Object& object, const std::optional<battery::Reading>& before,
        std::uint64_t updatedBefore);
    void disconnect();

    std::optional<battery::Reading> reading_;
    std::uint64_t updated_{};
    sd_bus* bus_{};
    sd_event* event_{};
    Object display_{this, battery::Device::display};
    Object battery_{this, battery::Device::battery};
    Object linePower_{this, battery::Device::linePower};
    int listener_{-1};
    int client_{-1};
    sd_event_source* clientSource_{};
    battery::FrameReader frames_;
};

int appendValue(sd_bus_message* reply, const battery::Value& value) {
    const char type = battery::signatureOf(value);
    return std::visit(
        [&](const auto& field) -> int {
            using Field = std::decay_t<decltype(field)>;
            if constexpr (std::is_same_v<Field, bool>) {
                const int flag = field;
                return sd_bus_message_append_basic(reply, 'b', &flag);
            } else if constexpr (std::is_same_v<Field, std::string_view>) {
                return sd_bus_message_append_basic(reply, 's', field.data());
            } else {
                return sd_bus_message_append_basic(reply, type, &field);
            }
        },
        value);
}

int getDeviceProperty(sd_bus*, const char*, const char*, const char* property,
    sd_bus_message* reply, void* userdata, sd_bus_error*) {
    const Object& object = *static_cast<Object*>(userdata);
    return appendValue(reply,
        battery::deviceProperty(
            object.kind, property, object.service->reading(), object.service->updated()));
}

int getDaemonProperty(sd_bus*, const char*, const char*, const char* property,
    sd_bus_message* reply, void* userdata, sd_bus_error*) {
    const Service& service = *static_cast<Service*>(userdata);
    if (std::strcmp(property, "DaemonVersion") == 0)
        return sd_bus_message_append_basic(reply, 's', daemonVersion);
    const int flag =
        std::strcmp(property, "OnBattery") == 0 && battery::onBattery(service.reading());
    return sd_bus_message_append_basic(reply, 'b', &flag);
}

int enumerateDevices(sd_bus_message* call, void* userdata, sd_bus_error*) {
    const Service& service = *static_cast<Service*>(userdata);
    if (!service.reading())
        return sd_bus_reply_method_return(call, "ao", 0);
    return sd_bus_reply_method_return(call, "ao", 2,
        battery::devicePath(battery::Device::linePower),
        battery::devicePath(battery::Device::battery));
}

int enumerateKbdBacklights(sd_bus_message* call, void*, sd_bus_error*) {
    return sd_bus_reply_method_return(call, "ao", 0);
}

int getDisplayDevice(sd_bus_message* call, void*, sd_bus_error*) {
    return sd_bus_reply_method_return(call, "o", battery::devicePath(battery::Device::display));
}

// The guest never acts on a low battery: the device does.
int getCriticalAction(sd_bus_message* call, void*, sd_bus_error*) {
    return sd_bus_reply_method_return(call, "s", "Ignore");
}

int refresh(sd_bus_message* call, void*, sd_bus_error*) {
    return sd_bus_reply_method_return(call, "");
}

int getHistory(sd_bus_message* call, void*, sd_bus_error*) {
    return sd_bus_reply_method_return(call, "a(udu)", 0);
}

int getStatistics(sd_bus_message* call, void*, sd_bus_error*) {
    return sd_bus_reply_method_return(call, "a(dd)", 0);
}

int enableChargeThreshold(sd_bus_message* call, void*, sd_bus_error*) {
    return sd_bus_reply_method_errorf(
        call, SD_BUS_ERROR_NOT_SUPPORTED, "the device charges itself");
}

const sd_bus_vtable daemonVtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_PROPERTY(
        "DaemonVersion", "s", getDaemonProperty, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("OnBattery", "b", getDaemonProperty, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("LidIsClosed", "b", getDaemonProperty, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("LidIsPresent", "b", getDaemonProperty, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_METHOD("EnumerateDevices", "", "ao", enumerateDevices, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD(
        "EnumerateKbdBacklights", "", "ao", enumerateKbdBacklights, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("GetDisplayDevice", "", "o", getDisplayDevice, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("GetCriticalAction", "", "s", getCriticalAction, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_SIGNAL("DeviceAdded", "o", 0),
    SD_BUS_SIGNAL("DeviceRemoved", "o", 0),
    SD_BUS_VTABLE_END,
};

const sd_bus_vtable deviceVtable[] = {
    SD_BUS_VTABLE_START(0),
#define KERNARIUM_PROPERTY_ENTRY(name, signature) \
    SD_BUS_PROPERTY(name, signature, getDeviceProperty, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    KERNARIUM_UPOWER_DEVICE_PROPERTIES(KERNARIUM_PROPERTY_ENTRY)
#undef KERNARIUM_PROPERTY_ENTRY
        SD_BUS_METHOD("Refresh", "", "", refresh, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("GetHistory", "suu", "a(udu)", getHistory, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("GetStatistics", "s", "a(dd)", getStatistics, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD(
        "EnableChargeThreshold", "b", "", enableChargeThreshold, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_VTABLE_END,
};

int Service::add(Object& object) {
    return sd_bus_add_object_vtable(bus_, &object.slot, battery::devicePath(object.kind),
        deviceInterface, deviceVtable, &object);
}

void Service::remove(Object& object) {
    object.slot = sd_bus_slot_unref(object.slot);
}

void Service::announce(const char* signal, battery::Device device) {
    sd_bus_emit_signal(bus_, daemonPath, daemonInterface, signal, "o", battery::devicePath(device));
}

void Service::changed(const Object& object, const std::optional<battery::Reading>& before,
    std::uint64_t updatedBefore) {
    std::vector<const char*> names =
        battery::changedDeviceProperties(object.kind, before, reading_, updatedBefore, updated_);
    if (names.empty())
        return;
    names.push_back(nullptr);
    sd_bus_emit_properties_changed_strv(
        bus_, battery::devicePath(object.kind), deviceInterface, const_cast<char**>(names.data()));
}

void Service::apply(const std::optional<battery::Reading>& reading) {
    if (reading == reading_)
        return;
    if (!reading_) {
        // Half an export ends the service with its error, before anything is
        // announced; the unit starts it again.
        const int error = battery::addBoth(
            linePower_, battery_, [this](Object& object) { return add(object); },
            [this](Object& object) { remove(object); });
        if (error < 0) {
            std::fprintf(stderr, "kernarium-battery: cannot export the battery: %s\n",
                std::strerror(-error));
            sd_event_exit(event_, error);
            return;
        }
    }
    const std::optional<battery::Reading> before = reading_;
    const std::uint64_t updatedBefore = updated_;
    reading_ = reading;
    updated_ = static_cast<std::uint64_t>(std::time(nullptr));
    if (!before) {
        announce("DeviceAdded", battery::Device::linePower);
        announce("DeviceAdded", battery::Device::battery);
    } else if (!reading_) {
        announce("DeviceRemoved", battery::Device::linePower);
        announce("DeviceRemoved", battery::Device::battery);
        remove(linePower_);
        remove(battery_);
    } else {
        changed(linePower_, before, updatedBefore);
        changed(battery_, before, updatedBefore);
    }
    changed(display_, before, updatedBefore);
    if (battery::onBattery(before) != battery::onBattery(reading_))
        sd_bus_emit_properties_changed(bus_, daemonPath, daemonInterface, "OnBattery", nullptr);
}

void Service::disconnect() {
    if (client_ < 0)
        return;
    clientSource_ = sd_event_source_disable_unref(clientSource_);
    close(client_);
    client_ = -1;
}

int onClient(sd_event_source*, int, std::uint32_t, void* userdata) {
    return static_cast<Service*>(userdata)->receive();
}

int onListener(sd_event_source*, int, std::uint32_t, void* userdata) {
    return static_cast<Service*>(userdata)->accept();
}

int Service::accept() {
    sockaddr_vm peer{};
    socklen_t size = sizeof peer;
    const int fd =
        accept4(listener_, reinterpret_cast<sockaddr*>(&peer), &size, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (fd < 0)
        return 0;
    if (peer.svm_cid != VMADDR_CID_HOST) {
        close(fd);
        return 0;
    }
    // A newer connection replaces the old one. The reading stays: the host
    // sends its newest one at once.
    disconnect();
    client_ = fd;
    frames_ = {};
    if (sd_event_add_io(event_, &clientSource_, fd, EPOLLIN, onClient, this) < 0) {
        disconnect();
        apply(std::nullopt);
        return 0;
    }
    std::fputs("kernarium-battery: the host is connected\n", stderr);
    return 0;
}

int Service::receive() {
    std::array<std::uint8_t, 64> bytes;
    std::optional<battery::Reading> latest;
    bool ended = false;
    for (;;) {
        const ssize_t count = read(client_, bytes.data(), bytes.size());
        if (count > 0) {
            if (!frames_.feed({bytes.data(), static_cast<std::size_t>(count)}, latest)) {
                ended = true;
                break;
            }
            continue;
        }
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            break;
        ended = true;
        break;
    }
    if (ended) {
        std::fputs("kernarium-battery: the host is gone\n", stderr);
        disconnect();
        apply(std::nullopt);
    } else if (latest) {
        apply(latest);
    }
    return 0;
}

int Service::run() {
    // The socket unit holds the port, so a connection that comes first starts
    // the service.
    if (sd_listen_fds(1) != 1 || sd_is_socket(SD_LISTEN_FDS_START, AF_VSOCK, SOCK_STREAM, 1) <= 0)
        return -ENOTSOCK;
    listener_ = SD_LISTEN_FDS_START;
    int error = sd_event_default(&event_);
    if (error < 0)
        return error;
    error = sd_bus_open_system(&bus_);
    if (error < 0)
        return error;
    error =
        sd_bus_add_object_vtable(bus_, nullptr, daemonPath, daemonInterface, daemonVtable, this);
    if (error < 0)
        return error;
    error = add(display_);
    if (error < 0)
        return error;
    error = sd_bus_request_name(bus_, busName, 0);
    if (error < 0)
        return error;
    error = sd_bus_set_exit_on_disconnect(bus_, 1);
    if (error < 0)
        return error;
    error = sd_bus_attach_event(bus_, event_, SD_EVENT_PRIORITY_NORMAL);
    if (error < 0)
        return error;
    error = sd_event_add_io(event_, nullptr, listener_, EPOLLIN, onListener, this);
    if (error < 0)
        return error;
    return sd_event_loop(event_);
}

} // namespace

int main() {
    Service service;
    const int error = service.run();
    if (error < 0) {
        std::fprintf(stderr, "kernarium-battery: %s\n", std::strerror(-error));
        return 1;
    }
    return 0;
}
