// SPDX-License-Identifier: GPL-2.0-or-later
#include "kwin_input.hpp"
#include "text_protocol.hpp"

#include <dirent.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>

namespace kernarium::text {

namespace {

constexpr const char* interfaceName = "org_kde_kwin_fake_input";
constexpr std::uint32_t displayObject = 1;
// wl_display
constexpr std::uint32_t syncRequest = 0;
constexpr std::uint32_t registryRequest = 1;
// org_kde_kwin_fake_input
constexpr std::uint32_t authenticateRequest = 0;
constexpr std::uint32_t keyRequest = 10;
constexpr std::uint32_t keysymRequest = 12;
constexpr std::uint32_t maximumVersion = 6;
constexpr std::chrono::milliseconds replyLimit{2000};

void put(std::vector<std::uint8_t>& body, std::uint32_t value) {
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(&value);
    body.insert(body.end(), bytes, bytes + sizeof value);
}

void put(std::vector<std::uint8_t>& body, std::string_view text) {
    put(body, static_cast<std::uint32_t>(text.size() + 1));
    body.insert(body.end(), text.begin(), text.end());
    body.resize(body.size() + 4 - text.size() % 4);
}

std::uint32_t word(const std::uint8_t* bytes) {
    std::uint32_t value = 0;
    std::memcpy(&value, bytes, sizeof value);
    return value;
}

// The names of the sockets a compositor listens on, lowest first.
std::vector<std::string> sockets(const std::string& directory) {
    std::vector<std::string> names;
    if (DIR* listing = opendir(directory.c_str())) {
        while (const dirent* entry = readdir(listing)) {
            const std::string_view name = entry->d_name;
            if (name.starts_with("wayland-") && !name.ends_with(".lock"))
                names.emplace_back(name);
        }
        closedir(listing);
    }
    std::sort(names.begin(), names.end());
    return names;
}

int connectTo(const std::string& path) {
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (path.size() >= sizeof address.sun_path)
        return -1;
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    const int socket = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (socket < 0)
        return -1;
    if (connect(socket, reinterpret_cast<const sockaddr*>(&address), sizeof address) != 0) {
        close(socket);
        return -1;
    }
    return socket;
}

} // namespace

std::unique_ptr<KWinInput> KWinInput::open(const std::string& runtimeDirectory) {
    for (const std::string& name : sockets(runtimeDirectory)) {
        const int socket = connectTo(runtimeDirectory + "/" + name);
        if (socket < 0)
            continue;
        std::unique_ptr<KWinInput> input(new KWinInput(socket));
        if (input->start())
            return input;
    }
    return nullptr;
}

KWinInput::~KWinInput() {
    close(socket_);
}

bool KWinInput::start() {
    registry_ = next_++;
    std::vector<std::uint8_t> body;
    put(body, registry_);
    if (!send(displayObject, registryRequest, body) || !sync() || globalName_ == 0)
        return false;

    input_ = next_++;
    body.clear();
    put(body, globalName_);
    put(body, std::string_view(interfaceName));
    put(body, version_);
    put(body, input_);
    // wl_registry.bind
    if (!send(registry_, 0, body))
        return false;
    body.clear();
    put(body, std::string_view("kernarium-text"));
    put(body, std::string_view("text of the host's keyboard"));
    return send(input_, authenticateRequest, body) && sync();
}

bool KWinInput::write(const void* data, std::size_t size) {
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    for (std::size_t at = 0; at < size;) {
        const ssize_t count = ::send(socket_, bytes + at, size - at, MSG_NOSIGNAL);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return false;
        at += static_cast<std::size_t>(count);
    }
    return true;
}

bool KWinInput::send(
    std::uint32_t object, std::uint32_t opcode, const std::vector<std::uint8_t>& body) {
    std::vector<std::uint8_t> message;
    put(message, object);
    put(message, static_cast<std::uint32_t>((body.size() + 8) << 16 | opcode));
    message.insert(message.end(), body.begin(), body.end());
    return write(message.data(), message.size());
}

// In one write, so that no press goes out without its release.
bool KWinInput::pressAndRelease(std::uint32_t opcode, std::uint32_t value) {
    const std::uint32_t head = 16u << 16 | opcode;
    std::array<std::uint32_t, 8> words{input_, head, value, 1, input_, head, value, 0};
    const bool sent = write(words.data(), sizeof words);
    wipe(words.data(), sizeof words);
    return sent;
}

bool KWinInput::key(std::uint32_t code) {
    return pressAndRelease(keyRequest, code);
}

bool KWinInput::keysym(std::uint32_t symbol) {
    return pressAndRelease(keysymRequest, symbol);
}

bool KWinInput::sync() {
    const std::uint32_t callback = next_++;
    std::vector<std::uint8_t> body;
    put(body, callback);
    return send(displayObject, syncRequest, body) && receive(callback);
}

bool KWinInput::handle(std::uint32_t object, std::uint32_t opcode, const std::uint8_t* body,
    std::size_t size, std::uint32_t callback, bool& done) {
    if (object == callback) {
        done = true;
    } else if (object == displayObject && opcode == 0) {
        return false; // wl_display.error
    } else if (object == registry_ && opcode == 0 && size >= 12) {
        // wl_registry.global: name, interface, version
        const std::uint32_t length = word(body + 4);
        const std::size_t padded = (std::size_t{length} + 3) / 4 * 4;
        if (length == 0 || size - 8 < padded + 4)
            return true;
        const std::string_view name(reinterpret_cast<const char*>(body + 8), length - 1);
        if (name == interfaceName) {
            globalName_ = word(body);
            version_ = std::min(word(body + 8 + padded), maximumVersion);
        }
    }
    return true;
}

bool KWinInput::receive(std::uint32_t callback) {
    const auto end = std::chrono::steady_clock::now() + replyLimit;
    bool done = false;
    while (!done) {
        while (received_.size() >= 8) {
            const std::uint32_t object = word(received_.data());
            const std::uint32_t second = word(received_.data() + 4);
            const std::size_t size = second >> 16;
            if (size < 8)
                return false;
            if (received_.size() < size)
                break;
            const bool good =
                handle(object, second & 0xffff, received_.data() + 8, size - 8, callback, done);
            received_.erase(received_.begin(), received_.begin() + size);
            if (!good)
                return false;
        }
        if (done)
            break;
        if (std::chrono::steady_clock::now() >= end)
            return false;
        pollfd watched{socket_, POLLIN, 0};
        if (poll(&watched, 1, 100) <= 0)
            continue;
        std::array<std::uint8_t, 4096> chunk;
        const ssize_t count = recv(socket_, chunk.data(), chunk.size(), 0);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0 || received_.size() > (1u << 20))
            return false;
        received_.insert(received_.end(), chunk.begin(), chunk.begin() + count);
    }
    return true;
}

} // namespace kernarium::text
