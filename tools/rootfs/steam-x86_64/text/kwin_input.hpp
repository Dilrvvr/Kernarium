// SPDX-License-Identifier: GPL-2.0-or-later
// KWin's fake input (org_kde_kwin_fake_input), which presses keys in the desktop session without
// the permission dialog that XTEST raises there. KWin offers it only to a program whose .desktop
// file asks for it (X-KDE-Wayland-Interfaces). A small client of the Wayland wire protocol.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace kernarium::text {

class KWinInput {
public:
    // Connects to the Wayland sockets (wayland-N) of the runtime directory and takes the first
    // compositor that offers the interface. Null when none does.
    [[nodiscard]] static std::unique_ptr<KWinInput> open(const std::string& runtimeDirectory);

    ~KWinInput();
    KWinInput(const KWinInput&) = delete;
    KWinInput& operator=(const KWinInput&) = delete;

    // One press and release of a key of the input layer's codes.
    [[nodiscard]] bool key(std::uint32_t code);
    // One press and release of a keysym, whatever key has it; KWin of version 6 and later.
    [[nodiscard]] bool keysym(std::uint32_t symbol);
    [[nodiscard]] bool hasKeysym() const {
        return version_ >= 6;
    }
    // A round trip: the compositor has taken everything sent before.
    [[nodiscard]] bool sync();

private:
    explicit KWinInput(int socket) : socket_(socket) {}
    bool start();
    bool write(const void* data, std::size_t size);
    bool send(std::uint32_t object, std::uint32_t opcode, const std::vector<std::uint8_t>& body);
    bool pressAndRelease(std::uint32_t opcode, std::uint32_t value);
    bool receive(std::uint32_t callback);
    bool handle(std::uint32_t object, std::uint32_t opcode, const std::uint8_t* body,
        std::size_t size, std::uint32_t callback, bool& done);

    int socket_;
    std::uint32_t next_ = 2;
    std::uint32_t registry_ = 0;
    std::uint32_t input_ = 0;
    std::uint32_t globalName_ = 0;
    std::uint32_t version_ = 0;
    std::vector<std::uint8_t> received_;
};

} // namespace kernarium::text
