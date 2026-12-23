// SPDX-License-Identifier: GPL-2.0-or-later
#include "x_keyboard.hpp"

#include <xcb/xinput.h>
#include <xcb/xtest.h>

#include <poll.h>
#include <stdlib.h>

#include <cstdlib>
#include <cstring>

namespace kernarium::text {

namespace {

constexpr std::chrono::milliseconds pingLimit{1000};
constexpr const char* savedName = "_KERNARIUM_TEXT_KEYS";

template <class Reply> using Owned = std::unique_ptr<Reply, decltype(&std::free)>;

template <class Reply> Owned<Reply> own(Reply* reply) {
    return {reply, &std::free};
}

} // namespace

std::unique_ptr<XKeyboard> XKeyboard::open(
    const std::string& display, const std::vector<std::string>& authorities) {
    for (std::size_t attempt = 0; attempt <= authorities.size(); ++attempt) {
        if (attempt != 0)
            setenv("XAUTHORITY", authorities[attempt - 1].c_str(), 1);
        int screenNumber = 0;
        xcb_connection_t* connection = xcb_connect(display.c_str(), &screenNumber);
        if (xcb_connection_has_error(connection)) {
            xcb_disconnect(connection);
            continue;
        }
        xcb_screen_iterator_t screens = xcb_setup_roots_iterator(xcb_get_setup(connection));
        for (int index = 0; index < screenNumber && screens.rem > 0; ++index)
            xcb_screen_next(&screens);
        if (screens.rem == 0) {
            xcb_disconnect(connection);
            return nullptr;
        }
        std::unique_ptr<XKeyboard> keyboard(new XKeyboard(connection, screens.data->root));
        if (!keyboard->start())
            return nullptr;
        return keyboard;
    }
    return nullptr;
}

XKeyboard::XKeyboard(xcb_connection_t* connection, xcb_window_t root)
    : connection_(connection), root_(root) {}

XKeyboard::~XKeyboard() {
    xcb_disconnect(connection_);
}

bool XKeyboard::start() {
    const xcb_query_extension_reply_t* test = xcb_get_extension_data(connection_, &xcb_test_id);
    const xcb_query_extension_reply_t* input = xcb_get_extension_data(connection_, &xcb_input_id);
    if (test == nullptr || !test->present || input == nullptr || !input->present)
        return false;
    inputOpcode_ = input->major_opcode;
    const auto version = own(xcb_input_xi_query_version_reply(
        connection_, xcb_input_xi_query_version(connection_, 2, 2), nullptr));
    if (!version || version->major_version < 2)
        return false;

    protocols_ = atom("WM_PROTOCOLS");
    pingAtom_ = atom("_NET_WM_PING");
    stateAtom_ = atom("WM_STATE");
    savedAtom_ = atom(savedName);
    if (protocols_ == XCB_ATOM_NONE || pingAtom_ == XCB_ATOM_NONE || savedAtom_ == XCB_ATOM_NONE)
        return false;

    // The windows' answers to a question come to the root window.
    const std::uint32_t events = XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY;
    xcb_change_window_attributes(connection_, root_, XCB_CW_EVENT_MASK, &events);

    struct {
        xcb_input_event_mask_t head;
        std::uint32_t mask;
    } raw{{XCB_INPUT_DEVICE_ALL_MASTER, 1}, XCB_INPUT_XI_EVENT_MASK_RAW_KEY_RELEASE};
    xcb_input_xi_select_events(connection_, root_, 1, &raw.head);
    return settled();
}

xcb_atom_t XKeyboard::atom(const char* name) {
    const auto reply = own(xcb_intern_atom_reply(connection_,
        xcb_intern_atom(connection_, 0, static_cast<std::uint16_t>(std::strlen(name)), name),
        nullptr));
    return reply ? reply->atom : xcb_atom_t{XCB_ATOM_NONE};
}

// A round trip: everything sent before has been done.
bool XKeyboard::settled() {
    const auto reply =
        own(xcb_get_input_focus_reply(connection_, xcb_get_input_focus(connection_), nullptr));
    return reply && !xcb_connection_has_error(connection_);
}

void XKeyboard::handle(const xcb_generic_event_t& event) {
    const std::uint8_t type = event.response_type & 0x7f;
    if (type == XCB_CLIENT_MESSAGE) {
        const auto& message = reinterpret_cast<const xcb_client_message_event_t&>(event);
        if (message.type == protocols_ && message.data.data32[0] == pingAtom_)
            answered_ = message.data.data32[1];
    } else if (type == XCB_GE_GENERIC) {
        const auto& generic = reinterpret_cast<const xcb_ge_generic_event_t&>(event);
        if (generic.extension == inputOpcode_ && generic.event_type == XCB_INPUT_RAW_KEY_RELEASE)
            ++releases_;
    }
}

void XKeyboard::drain() {
    while (auto event = own(xcb_poll_for_event(connection_)))
        handle(*event);
}

template <class Done> bool XKeyboard::wait(Done done, std::chrono::milliseconds limit) {
    const auto end = std::chrono::steady_clock::now() + limit;
    for (;;) {
        drain();
        if (done())
            return true;
        if (xcb_connection_has_error(connection_) || std::chrono::steady_clock::now() >= end)
            return false;
        pollfd watched{xcb_get_file_descriptor(connection_), POLLIN, 0};
        poll(&watched, 1, 4);
    }
}

std::vector<xcb_window_t> XKeyboard::focusChain() {
    std::vector<xcb_window_t> chain;
    const auto focus =
        own(xcb_get_input_focus_reply(connection_, xcb_get_input_focus(connection_), nullptr));
    if (!focus)
        return chain;
    xcb_window_t window = focus->focus;
    // 0 is no focus, 1 follows the pointer.
    while (window > XCB_INPUT_FOCUS_POINTER_ROOT && window != root_ && chain.size() < 32) {
        chain.push_back(window);
        const auto tree =
            own(xcb_query_tree_reply(connection_, xcb_query_tree(connection_, window), nullptr));
        if (!tree)
            break;
        window = tree->parent;
    }
    return chain;
}

bool XKeyboard::hasProperty(xcb_window_t window, xcb_atom_t property) {
    const auto reply = own(xcb_get_property_reply(connection_,
        xcb_get_property(connection_, 0, window, property, XCB_GET_PROPERTY_TYPE_ANY, 0, 1),
        nullptr));
    return reply && reply->type != XCB_ATOM_NONE;
}

bool XKeyboard::isClientWindow(const std::vector<xcb_window_t>& chain) {
    for (const xcb_window_t window : chain) {
        if (hasProperty(window, stateAtom_) || hasProperty(window, XCB_ATOM_WM_CLASS))
            return true;
    }
    return false;
}

void XKeyboard::target(xcb_window_t window) {
    target_ = window;
}

bool XKeyboard::ping() {
    xcb_client_message_event_t question{};
    question.response_type = XCB_CLIENT_MESSAGE;
    question.format = 32;
    question.window = target_;
    question.type = protocols_;
    question.data.data32[0] = pingAtom_;
    question.data.data32[1] = ++stamp_;
    question.data.data32[2] = target_;
    xcb_send_event(
        connection_, 0, target_, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char*>(&question));
    xcb_flush(connection_);
    return wait([this] { return answered_ == stamp_; }, pingLimit);
}

bool XKeyboard::readMap(std::vector<std::uint32_t>& map, std::uint32_t& per) {
    const auto reply = own(xcb_get_keyboard_mapping_reply(
        connection_, xcb_get_keyboard_mapping(connection_, firstCode, codeSpan), nullptr));
    if (!reply)
        return false;
    per = reply->keysyms_per_keycode;
    const xcb_keysym_t* syms = xcb_get_keyboard_mapping_keysyms(reply.get());
    const int length = xcb_get_keyboard_mapping_keysyms_length(reply.get());
    if (length < 0 || static_cast<std::size_t>(length) != std::size_t{codeSpan} * per)
        return false;
    map.assign(syms, syms + length);
    return true;
}

bool XKeyboard::writeRows(const std::vector<std::uint32_t>& before,
    const std::vector<std::uint32_t>& after, std::uint32_t per) {
    for (const Row& row : rows) {
        const std::size_t begin =
            std::size_t{static_cast<std::size_t>(row.first - firstCode)} * per;
        const std::size_t length = std::size_t{row.length} * per;
        if (std::memcmp(&before[begin], &after[begin], length * sizeof after[0]) == 0)
            continue;
        const xcb_void_cookie_t cookie = xcb_change_keyboard_mapping_checked(
            connection_, row.length, row.first, static_cast<std::uint8_t>(per), &after[begin]);
        if (const auto error = own(xcb_request_check(connection_, cookie)))
            return false;
    }
    return true;
}

bool XKeyboard::load(SavedKeys& saved) {
    const auto reply = own(xcb_get_property_reply(connection_,
        xcb_get_property(connection_, 0, root_, savedAtom_, XCB_ATOM_CARDINAL, 0, savedSizeLimit),
        nullptr));
    if (!reply || reply->type != XCB_ATOM_CARDINAL || reply->format != 32)
        return false;
    const auto* words = static_cast<const std::uint32_t*>(xcb_get_property_value(reply.get()));
    const std::size_t count =
        static_cast<std::size_t>(xcb_get_property_value_length(reply.get())) / sizeof *words;
    return decodeSaved({words, count}, saved);
}

bool XKeyboard::store(const SavedKeys& saved) {
    std::vector<std::uint32_t> words(savedSize(saved.perCode));
    encodeSaved(saved, words);
    const xcb_void_cookie_t cookie =
        xcb_change_property_checked(connection_, XCB_PROP_MODE_REPLACE, root_, savedAtom_,
            XCB_ATOM_CARDINAL, 32, static_cast<std::uint32_t>(words.size()), words.data());
    const auto error = own(xcb_request_check(connection_, cookie));
    wipe(words.data(), words.size() * sizeof words[0]);
    return !error;
}

bool XKeyboard::lend(const std::array<std::uint32_t, lentCount>& wanted) {
    std::vector<std::uint32_t> map;
    std::uint32_t per = 0;
    if (!readMap(map, per))
        return false;
    SavedKeys saved;
    if (!load(saved))
        saved = {};
    std::vector<std::uint32_t> changed = map;
    // The property first: a service that dies from here on leaves what restore needs.
    bool done =
        lendKeys(changed, per, wanted, saved) && store(saved) && writeRows(map, changed, per);
    wipe(map.data(), map.size() * sizeof map[0]);
    wipe(changed.data(), changed.size() * sizeof changed[0]);
    wipe(&saved.lent, sizeof saved.lent);
    return done;
}

bool XKeyboard::restore() {
    SavedKeys saved;
    if (!load(saved))
        return true;
    std::vector<std::uint32_t> map;
    std::uint32_t per = 0;
    if (!readMap(map, per))
        return false;
    // The server's width may be smaller than the one the codes had.
    const std::uint32_t wide = std::max(per, saved.perCode);
    std::vector<std::uint32_t> before(std::size_t{codeSpan} * wide);
    for (std::size_t code = 0; code < codeSpan; ++code)
        std::copy_n(&map[code * per], per, &before[code * wide]);
    std::vector<std::uint32_t> after = before;
    bool done = true;
    if (returnKeys(after, wide, saved))
        done = writeRows(before, after, wide);
    if (done)
        xcb_delete_property(connection_, root_, savedAtom_);
    wipe(map.data(), map.size() * sizeof map[0]);
    wipe(before.data(), before.size() * sizeof before[0]);
    return settled() && done;
}

void XKeyboard::expect() {
    if (expecting_)
        return;
    drain();
    releases_ = 0;
    expecting_ = true;
}

bool XKeyboard::xtest(std::uint8_t code) {
    xcb_test_fake_input(connection_, XCB_KEY_PRESS, code, XCB_CURRENT_TIME, XCB_NONE, 0, 0, 0);
    xcb_test_fake_input(connection_, XCB_KEY_RELEASE, code, XCB_CURRENT_TIME, XCB_NONE, 0, 0, 0);
    return xcb_flush(connection_) > 0;
}

void XKeyboard::awaitReleases(std::size_t count, std::chrono::milliseconds limit) {
    xcb_flush(connection_);
    static_cast<void>(wait([this, count] { return releases_ >= count; }, limit));
    expecting_ = false;
}

} // namespace kernarium::text
