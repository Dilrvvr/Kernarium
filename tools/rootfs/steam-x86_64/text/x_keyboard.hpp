// SPDX-License-Identifier: GPL-2.0-or-later
// The keyboard of one Xwayland display: the key map, Caps Lock, the window that has the focus, the
// questions it is asked and, in the gaming session, the key presses.
#pragma once

#include "text_typing.hpp"

#include <xcb/xcb.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace kernarium::text {

// What the focused window and its parents say.
struct Focused {
    // The window that stands for the program: the first a window manager keeps, else the
    // outermost. 0 when no window has the focus.
    xcb_window_t program = 0;
    // The one that takes the question _NET_WM_PING; 0 when none of them does.
    xcb_window_t asked = 0;
    // A window manager's client or a named window: an X program's, and not the window KWin gives
    // the focus while a Wayland program has it.
    bool kept = false;
    bool steam = false;
};

class XKeyboard {
public:
    // Opens a display such as ":0"; when it refuses without, with each of the Xauthority files.
    // Null when it cannot be opened or lacks XTEST or XInput 2.
    [[nodiscard]] static std::unique_ptr<XKeyboard> open(
        const std::string& display, const std::vector<std::string>& authorities);

    ~XKeyboard();
    XKeyboard(const XKeyboard&) = delete;
    XKeyboard& operator=(const XKeyboard&) = delete;

    [[nodiscard]] const std::string& name() const {
        return name_;
    }
    [[nodiscard]] bool broken() const;
    // The display gamescope names as the one that has the keyboard; empty where it names none.
    [[nodiscard]] std::string focusDisplay();

    [[nodiscard]] Focused focused();
    // The window that ping() asks from now on; 0: none.
    void ask(xcb_window_t window) {
        asked_ = window;
    }

    // The lent codes get these keysyms; what they had is kept on the root window first.
    [[nodiscard]] bool lend(const std::array<std::uint32_t, lentCount>& wanted);
    // The usual map comes back, from what the root window holds. False when it could not be written.
    [[nodiscard]] bool restore();

    // The modifiers that are held or locked now; none when the server did not say.
    [[nodiscard]] std::optional<std::uint16_t> modifiers();
    // Whether the Caps Lock key is one.
    [[nodiscard]] bool capsKeyIsUsual();
    // Notes on the root window that Caps Lock was taken off, or that it is back.
    [[nodiscard]] bool noteLock(bool taken);
    [[nodiscard]] bool lockNoted();
    // Whether the root window's note is of Caps Lock alone, with no lent codes.
    [[nodiscard]] bool lockAlone() const {
        return lockAlone_;
    }
    // Drops such a note without waiting for the server's answer.
    void forgetLock();
    // Waits until the server has read the connection that was kept open for this, and closes it.
    static void finishParked();

    // Asks the window whether it has caught up; its answer comes after every key event sent to it
    // before. False at once with no window to ask.
    [[nodiscard]] bool ping();
    // The keys whose releases awaitReleases() waits for.
    void expect(std::span<const std::uint8_t> codes);
    // One press and release through XTEST.
    [[nodiscard]] bool xtest(std::uint8_t code);
    void awaitReleases(std::chrono::milliseconds limit);

private:
    XKeyboard(xcb_connection_t* connection, xcb_window_t root, std::string name);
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
    bool settled();

    xcb_connection_t* connection_;
    xcb_window_t root_;
    std::string name_;
    xcb_window_t asked_{};
    xcb_atom_t protocols_{};
    xcb_atom_t pingAtom_{};
    xcb_atom_t stateAtom_{};
    xcb_atom_t savedAtom_{};
    xcb_atom_t focusDisplayAtom_{};
    std::uint8_t inputOpcode_{};
    std::uint32_t stamp_{};
    bool answered_{};
    bool lockAlone_{}; // the saved property holds the note of Caps Lock alone
    bool unread_{}; // a request was sent that nothing has waited for
    Releases releases_;
};

} // namespace kernarium::text
