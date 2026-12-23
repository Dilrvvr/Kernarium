// SPDX-License-Identifier: GPL-2.0-or-later
// The keyboard of one Xwayland display: the key map, the window that has the focus, the questions
// it is asked and, in the gaming session, the key presses.
#pragma once

#include "text_typing.hpp"

#include <xcb/xcb.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace kernarium::text {

class XKeyboard {
public:
    // Opens a display such as ":0"; when it refuses without, with each of the Xauthority files.
    // Null when it cannot be opened or lacks XTEST or XInput 2.
    [[nodiscard]] static std::unique_ptr<XKeyboard> open(
        const std::string& display, const std::vector<std::string>& authorities);

    ~XKeyboard();
    XKeyboard(const XKeyboard&) = delete;
    XKeyboard& operator=(const XKeyboard&) = delete;

    // The focused window and its parents up to the root; empty when no window has the focus.
    [[nodiscard]] std::vector<xcb_window_t> focusChain();
    // Whether the chain holds a window that a window manager keeps: an X program's, and not the
    // window KWin gives the focus while a Wayland program has it.
    [[nodiscard]] bool isClientWindow(const std::vector<xcb_window_t>& chain);
    // The window that is asked from now on.
    void target(xcb_window_t window);

    // The lent codes get these keysyms; what they had is kept on the root window first.
    [[nodiscard]] bool lend(const std::array<std::uint32_t, lentCount>& wanted);
    // The usual map comes back, from what the root window holds. False when it could not be written.
    [[nodiscard]] bool restore();

    // Asks the window whether it has caught up (_NET_WM_PING); its answer comes after every key
    // event sent to it before.
    [[nodiscard]] bool ping();
    // Counts the releases of the keys that come next.
    void expect();
    // One press and release through XTEST.
    [[nodiscard]] bool xtest(std::uint8_t code);
    void awaitReleases(std::size_t count, std::chrono::milliseconds limit);

private:
    XKeyboard(xcb_connection_t* connection, xcb_window_t root);
    bool start();
    xcb_atom_t atom(const char* name);
    void handle(const xcb_generic_event_t& event);
    void drain();
    template <class Done> bool wait(Done done, std::chrono::milliseconds limit);
    bool readMap(std::vector<std::uint32_t>& map, std::uint32_t& per);
    bool writeRows(const std::vector<std::uint32_t>& before,
        const std::vector<std::uint32_t>& after, std::uint32_t per);
    bool load(SavedKeys& saved);
    bool store(const SavedKeys& saved);
    bool hasProperty(xcb_window_t window, xcb_atom_t property);
    bool settled();

    xcb_connection_t* connection_;
    xcb_window_t root_;
    xcb_window_t target_{};
    xcb_atom_t protocols_{};
    xcb_atom_t pingAtom_{};
    xcb_atom_t stateAtom_{};
    xcb_atom_t savedAtom_{};
    std::uint8_t inputOpcode_{};
    std::uint32_t stamp_{};
    std::uint32_t answered_{};
    std::size_t releases_{};
    bool expecting_{};
};

} // namespace kernarium::text
