// SPDX-License-Identifier: GPL-2.0-or-later
#include "x_keyboard.hpp"

#include <xcb/xinput.h>
#include <xcb/xtest.h>

#include <poll.h>
#include <stdlib.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <utility>

namespace kernarium::text {

namespace {

constexpr std::chrono::milliseconds pingLimit{1000};
constexpr const char* savedName = "_KERNARIUM_TEXT_KEYS";
constexpr std::uint8_t capsCode = 66;
constexpr std::uint32_t capsSym = 0xffe5;

template <class Reply> using Owned = std::unique_ptr<Reply, decltype(&std::free)>;

template <class Reply> Owned<Reply> own(Reply* reply) {
    return {reply, &std::free};
}

// Nothing of another client comes between what is read and what is written under it, such as a
// --restore beside a service that has just started.
class Grab {
public:
    explicit Grab(xcb_connection_t* connection) : connection_(connection) {
        xcb_grab_server(connection_);
    }
    ~Grab() {
        xcb_ungrab_server(connection_);
        xcb_flush(connection_);
    }
    Grab(const Grab&) = delete;
    Grab& operator=(const Grab&) = delete;

private:
    xcb_connection_t* connection_;
};

std::string_view value(const xcb_get_property_reply_t* reply) {
    return {static_cast<const char*>(xcb_get_property_value(reply)),
        static_cast<std::size_t>(xcb_get_property_value_length(reply))};
}

Owned<xcb_get_property_reply_t> property(xcb_connection_t* connection, xcb_window_t window,
    xcb_atom_t name, xcb_atom_t type, std::uint32_t words) {
    return own(xcb_get_property_reply(
        connection, xcb_get_property(connection, 0, window, name, type, 0, words), nullptr));
}

bool anyLent(const SavedKeys& saved) {
    return std::any_of(
        saved.lent.begin(), saved.lent.end(), [](std::uint32_t symbol) { return symbol != 0; });
}

// A connection with a request on it that Xwayland may not have read yet.
xcb_connection_t* parked = nullptr;

// The windows' answers to a question come to the root window, and so does the release of a key.
void listen(xcb_connection_t* connection, xcb_window_t root, bool on) {
    const std::uint32_t events = on ? XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY : 0;
    xcb_change_window_attributes(connection, root, XCB_CW_EVENT_MASK, &events);

    struct {
        xcb_input_event_mask_t head;
        std::uint32_t mask;
    } raw{{XCB_INPUT_DEVICE_ALL_MASTER, 1}, 0};
    raw.mask = on ? XCB_INPUT_XI_EVENT_MASK_RAW_KEY_RELEASE : 0;
    xcb_input_xi_select_events(connection, root, 1, &raw.head);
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
        std::unique_ptr<XKeyboard> keyboard(new XKeyboard(connection, screens.data->root, display));
        if (!keyboard->start())
            return nullptr;
        return keyboard;
    }
    return nullptr;
}

XKeyboard::XKeyboard(xcb_connection_t* connection, xcb_window_t root, std::string name)
    : connection_(connection), root_(root), name_(std::move(name)) {}

XKeyboard::~XKeyboard() {
    if (!unread_ || broken()) {
        xcb_disconnect(connection_);
        return;
    }
    // An Xwayland that is behind drops what it has not read of a connection that closes: this one
    // stays, hearing nothing, until finishParked().
    listen(connection_, root_, false);
    xcb_flush(connection_);
    xcb_disconnect(std::exchange(parked, connection_));
}

void XKeyboard::finishParked() {
    if (parked == nullptr)
        return;
    // A round trip: all that was sent on it has been read.
    std::free(xcb_get_input_focus_reply(parked, xcb_get_input_focus(parked), nullptr));
    xcb_disconnect(std::exchange(parked, nullptr));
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
    focusDisplayAtom_ = atom("GAMESCOPE_KEYBOARD_FOCUS_DISPLAY");
    if (protocols_ == XCB_ATOM_NONE || pingAtom_ == XCB_ATOM_NONE || savedAtom_ == XCB_ATOM_NONE)
        return false;

    listen(connection_, root_, true);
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
        if (message.type == protocols_ && message.format == 32 &&
            answersPing(
                std::span<const std::uint32_t, 5>(message.data.data32), pingAtom_, stamp_, asked_))
            answered_ = true;
    } else if (type == XCB_GE_GENERIC) {
        const auto& generic = reinterpret_cast<const xcb_ge_generic_event_t&>(event);
        if (generic.extension == inputOpcode_ && generic.event_type == XCB_INPUT_RAW_KEY_RELEASE)
            releases_.saw(reinterpret_cast<const xcb_input_raw_key_release_event_t&>(event).detail);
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

bool XKeyboard::broken() const {
    return xcb_connection_has_error(connection_) != 0;
}

std::string XKeyboard::focusDisplay() {
    const auto reply =
        property(connection_, root_, focusDisplayAtom_, XCB_GET_PROPERTY_TYPE_ANY, 16);
    // This connection may only be read for this: its events do not stay.
    drain();
    if (!reply || reply->type == XCB_ATOM_NONE)
        return {};
    return std::string(displayName(value(reply.get())));
}

Focused XKeyboard::focused() {
    Focused found;
    const auto focus =
        own(xcb_get_input_focus_reply(connection_, xcb_get_input_focus(connection_), nullptr));
    if (!focus)
        return found;
    xcb_window_t window = focus->focus;
    xcb_window_t outermost = 0;
    // 0 is no focus, 1 follows the pointer.
    for (int depth = 0; depth < 32 && window > XCB_INPUT_FOCUS_POINTER_ROOT && window != root_;
        ++depth) {
        const auto state = property(connection_, window, stateAtom_, XCB_GET_PROPERTY_TYPE_ANY, 1);
        const auto named = property(connection_, window, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 64);
        const auto takes = property(connection_, window, protocols_, XCB_ATOM_ATOM, 32);
        const bool managed = state && state->type != XCB_ATOM_NONE;
        const bool classed = named && named->type == XCB_ATOM_STRING;
        found.kept = found.kept || managed || classed;
        found.steam = found.steam || (classed && steamClass(value(named.get())));
        if (found.program == 0 && managed)
            found.program = window;
        if (found.asked == 0 && takes && takes->type == XCB_ATOM_ATOM && takes->format == 32) {
            const auto* atoms = static_cast<const xcb_atom_t*>(xcb_get_property_value(takes.get()));
            const auto* last =
                atoms + xcb_get_property_value_length(takes.get()) / sizeof(xcb_atom_t);
            if (std::find(atoms, last, pingAtom_) != last)
                found.asked = window;
        }
        outermost = window;
        const auto tree =
            own(xcb_query_tree_reply(connection_, xcb_query_tree(connection_, window), nullptr));
        if (!tree)
            break;
        window = tree->parent;
    }
    if (found.program == 0)
        found.program = outermost;
    return found;
}

bool XKeyboard::ping() {
    if (asked_ == 0)
        return false;
    xcb_client_message_event_t question{};
    question.response_type = XCB_CLIENT_MESSAGE;
    question.format = 32;
    question.window = asked_;
    question.type = protocols_;
    question.data.data32[0] = pingAtom_;
    question.data.data32[1] = ++stamp_;
    question.data.data32[2] = asked_;
    answered_ = false;
    xcb_send_event(
        connection_, 0, asked_, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char*>(&question));
    xcb_flush(connection_);
    return wait([this] { return answered_; }, pingLimit);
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
    wipe(xcb_get_keyboard_mapping_keysyms(reply.get()), map.size() * sizeof map[0]);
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
    const auto reply = property(connection_, root_, savedAtom_, XCB_ATOM_CARDINAL, savedSizeLimit);
    if (!reply || reply->type != XCB_ATOM_CARDINAL || reply->format != 32)
        return false;
    const auto* words = static_cast<const std::uint32_t*>(xcb_get_property_value(reply.get()));
    const std::size_t count =
        static_cast<std::size_t>(xcb_get_property_value_length(reply.get())) / sizeof *words;
    const bool read = decodeSaved({words, count}, saved);
    wipe(xcb_get_property_value(reply.get()), count * sizeof *words);
    return read;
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
    const Grab grab(connection_);
    std::vector<std::uint32_t> map;
    std::uint32_t per = 0;
    if (!readMap(map, per))
        return false;
    SavedKeys saved;
    if (!load(saved))
        saved = {};
    std::vector<std::uint32_t> changed = map;
    // The property first: a service that dies from here on leaves what restore needs.
    const bool done =
        lendKeys(changed, per, wanted, saved) && store(saved) && writeRows(map, changed, per);
    wipe(map.data(), map.size() * sizeof map[0]);
    wipe(changed.data(), changed.size() * sizeof changed[0]);
    wipe(&saved.lent, sizeof saved.lent);
    wipe(&saved.earlier, sizeof saved.earlier);
    return done;
}

bool XKeyboard::restore() {
    const Grab grab(connection_);
    SavedKeys saved;
    if (!load(saved)) {
        // Also one that cannot be read goes.
        xcb_delete_property(connection_, root_, savedAtom_);
        return settled();
    }
    std::vector<std::uint32_t> map;
    std::uint32_t per = 0;
    if (!readMap(map, per)) {
        wipe(&saved, sizeof saved);
        return false;
    }
    // The server's width may be smaller than the one the codes had.
    const std::uint32_t wide = std::max(per, saved.perCode);
    std::vector<std::uint32_t> before(std::size_t{codeSpan} * wide);
    for (std::size_t code = 0; code < codeSpan; ++code)
        std::copy_n(&map[code * per], per, &before[code * wide]);
    std::vector<std::uint32_t> after = before;
    bool done = !returnKeys(after, wide, saved) || writeRows(before, after, wide);
    wipe(map.data(), map.size() * sizeof map[0]);
    wipe(before.data(), before.size() * sizeof before[0]);
    // While the map still has the letters, what gives the codes back stays.
    if (done) {
        if (saved.locked)
            done = store(saved);
        else
            xcb_delete_property(connection_, root_, savedAtom_);
    }
    return settled() && done;
}

std::optional<std::uint16_t> XKeyboard::modifiers() {
    const auto reply =
        own(xcb_query_pointer_reply(connection_, xcb_query_pointer(connection_, root_), nullptr));
    if (!reply)
        return std::nullopt;
    return reply->mask;
}

bool XKeyboard::capsKeyIsUsual() {
    const auto reply = own(xcb_get_keyboard_mapping_reply(
        connection_, xcb_get_keyboard_mapping(connection_, capsCode, 1), nullptr));
    return reply && reply->keysyms_per_keycode != 0 &&
        xcb_get_keyboard_mapping_keysyms(reply.get())[0] == capsSym;
}

bool XKeyboard::noteLock(bool taken) {
    const Grab grab(connection_);
    SavedKeys saved;
    if (!load(saved))
        saved = {};
    saved.perCode = std::max(saved.perCode, 2u);
    saved.locked = taken;
    const bool lent = anyLent(saved);
    lockAlone_ = taken && !lent;
    const bool kept = taken || lent;
    const bool stored = kept && store(saved);
    wipe(&saved, sizeof saved);
    if (kept)
        return stored;
    xcb_delete_property(connection_, root_, savedAtom_);
    return settled();
}

void XKeyboard::forgetLock() {
    // Beside lent keys the note stays, for restore() to read.
    if (!lockAlone_)
        return;
    lockAlone_ = false;
    xcb_delete_property(connection_, root_, savedAtom_);
    xcb_flush(connection_);
    unread_ = true;
}

bool XKeyboard::lockNoted() {
    SavedKeys saved;
    const bool noted = load(saved) && saved.locked;
    wipe(&saved, sizeof saved);
    return noted;
}

void XKeyboard::expect(std::span<const std::uint8_t> codes) {
    drain();
    releases_.expect(codes);
}

bool XKeyboard::xtest(std::uint8_t code) {
    xcb_test_fake_input(connection_, XCB_KEY_PRESS, code, XCB_CURRENT_TIME, XCB_NONE, 0, 0, 0);
    xcb_test_fake_input(connection_, XCB_KEY_RELEASE, code, XCB_CURRENT_TIME, XCB_NONE, 0, 0, 0);
    return xcb_flush(connection_) > 0;
}

void XKeyboard::awaitReleases(std::chrono::milliseconds limit) {
    xcb_flush(connection_);
    static_cast<void>(wait([this] { return releases_.done(); }, limit));
}

} // namespace kernarium::text
