// SPDX-License-Identifier: GPL-2.0-or-later
// kernarium-text: types text of any language into the window that has the focus, in the gaming and
// in the desktop session. Its socket unit holds the vsock port and only the host is served. It
// writes nothing anywhere, and overwrites what it held of a text when the text is done.
//
// kernarium-text --restore gives the usual key maps and Caps Lock back and ends: the unit runs it
// when the service stopped, also when it was killed.

#include "kwin_input.hpp"
#include "text_protocol.hpp"
#include "text_typing.hpp"
#include "x_keyboard.hpp"

#include <linux/vm_sockets.h>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace text = kernarium::text;

namespace {

using Clock = std::chrono::steady_clock;

// The usual map is back this long after the last letter, unless the host asks sooner: a program that
// is busy, such as Steam just after its start, reads the letters late.
constexpr std::chrono::milliseconds idleLimit{5000};
// And not sooner than this after it: Wine looks a letter up late.
constexpr std::chrono::milliseconds releaseGuard{200};

// A key that types nothing, and Caps Lock's in X's codes and in the input layer's.
constexpr std::uint8_t unusedCode = 8;
constexpr std::uint32_t capsKey = 58;

// What a hung X server or KWin does not answer is not waited for: with no step done in time the
// process ends, and its unit gives the usual map back. Longer while Xwayland is behind.
text::Backlog backlog;

void arm() {
    alarm(static_cast<unsigned>(backlog.limit(Clock::now()).count()));
}

std::string runtimeDirectory() {
    if (const char* set = std::getenv("XDG_RUNTIME_DIR"))
        return set;
    return "/run/user/" + std::to_string(getuid());
}

std::vector<std::string> entries(const std::string& directory, std::string_view prefix) {
    std::vector<std::string> names;
    if (DIR* listing = opendir(directory.c_str())) {
        while (const dirent* entry = readdir(listing)) {
            if (std::string_view(entry->d_name).starts_with(prefix))
                names.emplace_back(entry->d_name);
        }
        closedir(listing);
    }
    std::sort(names.begin(), names.end());
    return names;
}

// ":0" for /tmp/.X11-unix/X0.
std::vector<std::string> displays() {
    std::vector<std::string> names;
    for (const std::string& socket : entries("/tmp/.X11-unix", "X"))
        names.push_back(":" + socket.substr(1));
    return names;
}

std::vector<std::string> authorities(const std::string& runtime) {
    std::vector<std::string> paths;
    for (const std::string& name : entries(runtime, "xauth_"))
        paths.push_back(runtime + "/" + name);
    return paths;
}

bool accepting(const std::string& path) {
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (path.size() >= sizeof address.sun_path)
        return false;
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    const int socket = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (socket < 0)
        return false;
    const bool answered =
        connect(socket, reinterpret_cast<const sockaddr*>(&address), sizeof address) == 0;
    close(socket);
    return answered;
}

// The display whose focus is a window, or else the first that opens.
std::unique_ptr<text::XKeyboard> openKeyboard(const std::string& runtime) {
    const std::vector<std::string> keys = authorities(runtime);
    std::unique_ptr<text::XKeyboard> other;
    for (const std::string& display : displays()) {
        std::unique_ptr<text::XKeyboard> keyboard = text::XKeyboard::open(display, keys);
        if (!keyboard)
            continue;
        if (keyboard->focused().program != 0)
            return keyboard;
        if (!other)
            other = std::move(keyboard);
    }
    return other;
}

// Whether Caps Lock is on; none when the server did not say.
std::optional<bool> capsOn(text::XKeyboard& keyboard) {
    const auto held = keyboard.modifiers();
    if (!held)
        return std::nullopt;
    return (*held & XCB_MOD_MASK_LOCK) != 0;
}

// gamescope's session presses with XTEST's keyboard, which brings its own Caps Lock state with its
// first key: a key that types nothing comes first, and the state read after it is the one the
// letters will have.
bool takeKeyboard(text::XKeyboard& keyboard, const text::KWinInput* input) {
    return input != nullptr || keyboard.xtest(unusedCode);
}

// Caps Lock on or off, by its own key, pressed the way the letters are.
bool setCapsLock(text::XKeyboard& keyboard, text::KWinInput* input, bool on) {
    if (!takeKeyboard(keyboard, input))
        return false;
    if (capsOn(keyboard) == on)
        return true;
    if (!keyboard.capsKeyIsUsual())
        return false;
    if (input ? !input->key(capsKey) || !input->sync() : !keyboard.xtest(capsKey + 8))
        return false;
    for (int attempt = 0; attempt < 60; ++attempt) {
        if (capsOn(keyboard) == on)
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    return false;
}

// What has been changed and is not yet as it was, whichever session changed it.
struct Owed {
    bool keys = false; // codes are lent
    bool capsLock = false; // Caps Lock was taken off
};

// The way into the session that runs now: gamescope's (the lent key codes, pressed through XTEST)
// or KWin's (pressed through fake input, and for a Wayland program as keysyms). It is also the
// `Keys` of the typist.
class Session {
public:
    Session(std::string runtime, Owed& owed) : runtime_(std::move(runtime)), owed_(owed) {}

    static std::unique_ptr<Session> open(const std::string& runtime, Owed& owed) {
        arm();
        auto session = std::make_unique<Session>(runtime, owed);
        // XTEST raises a permission dialog in KWin's session, so its fake input comes first; a
        // gamescope there, for a game, has a socket of the same name as the gaming session's.
        session->input_ = text::KWinInput::open(runtime);
        if (!session->input_) {
            if (!accepting(runtime + "/gamescope-0"))
                return nullptr;
            session->openInGamescope();
            if (!session->keyboard_)
                return nullptr;
        }
        return session;
    }

    // Takes the window that has the focus now for the text that begins. False when none can take
    // text.
    bool focus() {
        kept_ = false;
        const std::optional<Aim> aim = look();
        if (!aim)
            return false;
        began_ = *aim;
        return true;
    }
    // For one BackSpace or Return, the same key in every window: after a Wayland program's letters
    // it goes their way while Xwayland is behind, as the question would wait for seconds.
    bool keep() {
        kept_ = direct() && backlog.behind(Clock::now());
        return kept_;
    }
    // Whether the window and the way are still the ones the text began with.
    bool aimed() {
        const std::optional<Aim> aim = look();
        return aim && aim->window == began_.window;
    }
    // A Wayland program has the focus: keysyms, no key map.
    [[nodiscard]] bool direct() const {
        return began_.window == 0;
    }
    [[nodiscard]] bool paced() const {
        return began_.steam;
    }

    bool beginPart() {
        if (kept_)
            return true;
        if (!aimed())
            return false;
        if (!keyboard_)
            return true;
        const auto held = keyboard_->modifiers();
        // Held with a letter, these make a command of it.
        constexpr std::uint16_t commands = XCB_MOD_MASK_CONTROL | XCB_MOD_MASK_1 | XCB_MOD_MASK_4;
        return held && (*held & commands) == 0;
    }
    // Caps Lock would make capitals of the letters. It is noted first, so that it comes back also
    // when the service is killed.
    bool capsOff() {
        if (!keyboard_)
            return true;
        arm();
        if (!takeKeyboard(*keyboard_, input_.get()))
            return false;
        const std::optional<bool> caps = capsOn(*keyboard_);
        if (!caps || !*caps)
            return caps.has_value();
        if (!keyboard_->noteLock(true))
            return false;
        owed_.capsLock = true;
        off_ = setCapsLock(*keyboard_, input_.get(), false);
        return off_;
    }
    void capsBack() {
        // KWin is told and not asked where Xwayland is gone, as KWin's Caps Lock outlives it, and
        // where it is behind a Wayland program's letters: its answer would take seconds.
        const bool gone = keyboard_ && keyboard_->broken();
        if (off_ && input_ &&
            (gone || (direct() && keyboard_->lockAlone() && backlog.behind(Clock::now()))) &&
            input_->key(capsKey) && input_->sync()) {
            keyboard_->forgetLock();
            owed_.capsLock = false;
        }
        // Nothing is owed to a server that is gone.
        if (gone)
            owed_.capsLock = false;
        off_ = false;
        // Twice: the person's own press may spoil one, or it may come late.
        for (int attempt = 0; attempt < 2 && owed_.capsLock && keyboard_; ++attempt) {
            arm();
            if (!setCapsLock(*keyboard_, input_.get(), true))
                continue;
            static_cast<void>(keyboard_->noteLock(false));
            owed_.capsLock = false;
        }
    }

    bool symbol(std::uint32_t value) {
        arm();
        backlog.sent(value, Clock::now());
        return input_->keysym(value);
    }
    bool sync() {
        arm();
        return input_->sync();
    }
    // Caps Lock and the usual map are back. Nothing is asked of X where none of it was changed:
    // Xwayland may be busy for seconds with a Wayland program's keysyms.
    bool restore() {
        capsBack();
        if (!owed_.keys || !keyboard_)
            return true;
        arm();
        if (!keyboard_->restore())
            return false;
        owed_.keys = false;
        return true;
    }

    bool lend(const std::array<std::uint32_t, text::lentCount>& wanted) {
        arm();
        owed_.keys = true;
        return keyboard_->lend(wanted);
    }
    bool ping() {
        arm();
        return keyboard_->ping();
    }
    void expect(std::span<const std::uint8_t> codes) {
        arm();
        keyboard_->expect(codes);
    }
    bool press(std::uint8_t code) {
        arm();
        return input_ ? input_->key(code - 8u) : keyboard_->xtest(code);
    }
    void awaitReleases(std::chrono::milliseconds limit) {
        arm();
        if (input_)
            static_cast<void>(input_->sync());
        keyboard_->awaitReleases(limit);
    }

private:
    // Who gets a text: an X window, or with no window a Wayland program.
    struct Aim {
        xcb_window_t window = 0;
        bool steam = false;
    };

    // gamescope may run two X servers, one for Steam and one for games, and says on the first
    // which of them has the keyboard.
    void openInGamescope() {
        const std::vector<std::string> keys = authorities(runtime_);
        for (const std::string& display : displays()) {
            auto guide = text::XKeyboard::open(display, keys);
            if (guide && !guide->focusDisplay().empty()) {
                guide_ = std::move(guide);
                break;
            }
        }
        keyboard_ =
            guide_ ? text::XKeyboard::open(guide_->focusDisplay(), keys) : openKeyboard(runtime_);
    }

    std::optional<Aim> look() {
        arm();
        // Plasma's X server may start late.
        if (input_ && !keyboard_)
            keyboard_ = openKeyboard(runtime_);
        if (guide_) {
            const std::string named = guide_->focusDisplay();
            if (!named.empty() && (!keyboard_ || named != keyboard_->name()))
                return std::nullopt;
        }
        if (keyboard_) {
            const text::Focused now = keyboard_->focused();
            // A server that is gone is not looked past: the service begins anew, with none of the
            // letters, on the one that runs now.
            if (keyboard_->broken())
                return std::nullopt;
            backlog.answered();
            text::XKeyboard::finishParked();
            if (now.program != 0 && (!input_ || now.kept)) {
                keyboard_->ask(now.asked);
                return Aim{now.program, now.steam};
            }
        }
        if (input_ && input_->hasKeysym())
            return Aim{};
        return std::nullopt;
    }

    const std::string runtime_;
    std::unique_ptr<text::XKeyboard> keyboard_;
    std::unique_ptr<text::XKeyboard> guide_; // only where gamescope names a display
    std::unique_ptr<text::KWinInput> input_; // none in gamescope's session
    Aim began_;
    bool kept_ = false;
    bool off_ = false; // Caps Lock was seen off after this session took it off
    Owed& owed_;
};

// The waits of the service, which end when nobody waits for a text any more. It is the typist's
// clock.
struct Host {
    int listener;
    int signals;
    int client = -1;
    int waiting = -1; // a newer connection, not yet served
    bool gone = false; // the client closed its side
    bool ending = false; // the service stops
    bool failed = false; // because something broke

    [[nodiscard]] static Clock::time_point now() {
        return Clock::now();
    }
    static void pause(Clock::duration duration) {
        std::this_thread::sleep_for(duration);
    }
    bool sleepUntil(Clock::time_point time) {
        arm();
        for (;;) {
            std::array<pollfd, 3> watched{
                {{signals, POLLIN, 0}, {listener, POLLIN, 0}, {client, POLLRDHUP, 0}}};
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(time - now());
            if (poll(watched.data(), watched.size(),
                    static_cast<int>(std::max<std::int64_t>(0, left.count()))) < 0) {
                if (errno == EINTR)
                    continue;
                fail();
                return false;
            }
            heed(watched);
            if (ending || gone || waiting >= 0)
                return false;
            if (now() >= time)
                return true;
        }
    }
    // What a poll of the signals, the listener and the client, in this order, says about the end.
    void heed(const std::array<pollfd, 3>& watched) {
        if (watched[0].revents != 0)
            ending = true;
        if ((watched[1].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
            fail();
        else if (watched[1].revents != 0 && waiting < 0)
            accept();
        if ((watched[2].revents & (POLLRDHUP | POLLHUP | POLLERR)) != 0)
            gone = true;
    }
    // Takes a connection of the host's; any other is closed.
    void accept() {
        sockaddr_vm peer{};
        socklen_t size = sizeof peer;
        const int accepted = accept4(
            listener, reinterpret_cast<sockaddr*>(&peer), &size, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (accepted < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR && errno != ECONNABORTED)
                fail();
        } else if (peer.svm_cid != VMADDR_CID_HOST) {
            close(accepted);
        } else {
            waiting = accepted;
        }
    }
    void fail() {
        ending = failed = true;
    }
};

class Server {
public:
    Server(int listener, int signals) : host_{listener, signals} {}

    // False when the service ends because something broke.
    bool run() {
        while (!host_.ending) {
            std::array<pollfd, 3> watched{{{host_.signals, POLLIN, 0}, {host_.listener, POLLIN, 0},
                {host_.client, POLLIN, 0}}};
            int wait = -1;
            if (session_) {
                const auto left =
                    std::chrono::ceil<std::chrono::milliseconds>(typed_ + idleLimit - Clock::now());
                wait = static_cast<int>(std::max<std::int64_t>(0, left.count()));
            }
            // Nothing runs while nothing comes: an idle guest is not woken by this.
            alarm(0);
            if (poll(watched.data(), watched.size(), wait) < 0) {
                if (errno != EINTR)
                    host_.fail();
                continue;
            }
            host_.heed(watched);
            if (host_.ending)
                break;
            adopt(std::exchange(host_.waiting, -1));
            if (watched[2].revents != 0 && host_.client == watched[2].fd)
                receive();
            adopt(std::exchange(host_.waiting, -1));
            if (session_ && Clock::now() >= typed_ + idleLimit)
                static_cast<void>(close());
        }
        drop();
        arm();
        text::XKeyboard::finishParked();
        return !host_.failed;
    }

private:
    // A newer connection replaces the old one.
    void adopt(int client) {
        if (client < 0)
            return;
        drop();
        host_.client = client;
    }

    void drop() {
        if (host_.client >= 0)
            ::close(host_.client);
        host_.client = -1;
        host_.gone = false;
        filled_ = 0;
        text::wipe(buffer_.data(), buffer_.size());
        static_cast<void>(close());
    }

    // The usual map is back and the letters are forgotten.
    bool close() {
        bool done = true;
        if (session_) {
            if (owed_.keys)
                std::this_thread::sleep_until(typed_ + releaseGuard);
            done = session_->restore();
            session_.reset();
        }
        typist_.clear();
        return done;
    }

    // `key` for a single BackSpace or Return.
    Session* ready(bool key = false) {
        if (session_ && !(key && session_->keep()) && !session_->focus())
            static_cast<void>(close());
        if (!session_) {
            session_ = Session::open(runtime_, owed_);
            if (session_ && !session_->focus())
                static_cast<void>(close());
        }
        // A Wayland program's keysyms keep Xwayland busy for long: what is lent goes back before
        // them.
        if (session_ && session_->direct() && owed_.keys) {
            std::this_thread::sleep_until(typed_ + releaseGuard);
            static_cast<void>(session_->restore());
            typist_.clear();
        }
        return session_.get();
    }

    // A text that did not get through leaves no lent codes behind.
    bool ended(bool done) {
        typed_ = Clock::now();
        if (!done)
            static_cast<void>(close());
        return done;
    }

    bool typeLetters(std::span<const char32_t> letters) {
        Session* session = ready();
        return session != nullptr && ended(typist_.letters(*session, letters));
    }

    bool pressKey(std::uint8_t code, std::uint32_t symbol, std::size_t count) {
        Session* session = ready(count == 1);
        return session != nullptr && ended(typist_.key(*session, code, symbol, count));
    }

    void answer(bool taken, std::size_t count) {
        const std::uint8_t byte = taken ? text::answerTaken : text::answerRefused;
        for (std::size_t index = 0; index < count && host_.client >= 0; ++index) {
            if (send(host_.client, &byte, 1, MSG_NOSIGNAL | MSG_DONTWAIT) != 1)
                drop();
        }
    }

    void consume(std::size_t count) {
        std::memmove(buffer_.data(), buffer_.data() + count, filled_ - count);
        filled_ -= count;
        text::wipe(buffer_.data() + filled_, count);
    }

    // Everything that has arrived is read before any of it is typed: texts that came while the
    // window was busy go out together.
    void receive() {
        bool gone = false;
        while (filled_ < buffer_.size()) {
            const ssize_t count = recv(
                host_.client, buffer_.data() + filled_, buffer_.size() - filled_, MSG_DONTWAIT);
            if (count > 0) {
                filled_ += static_cast<std::size_t>(count);
                continue;
            }
            if (count < 0 && errno == EINTR)
                continue;
            gone = count == 0 || (errno != EAGAIN && errno != EWOULDBLOCK);
            break;
        }
        serve();
        if (gone)
            drop();
    }

    void serve() {
        while (host_.client >= 0 && !host_.ending && !host_.gone && host_.waiting < 0) {
            text::Request request;
            std::size_t size = 0;
            const text::Parse parsed = text::parseRequest({buffer_.data(), filled_}, request, size);
            if (parsed == text::Parse::partial)
                return;
            if (parsed == text::Parse::malformed) {
                drop();
                return;
            }
            switch (request.type) {
            case text::Type::text:
                serveText(request, size);
                break;
            case text::Type::erase: {
                const std::uint32_t count = text::eraseCount(request.payload);
                consume(size);
                answer(count != 0 && pressKey(text::backspaceCode, text::backspaceSym, count), 1);
                break;
            }
            case text::Type::enter:
                consume(size);
                answer(pressKey(text::enterCode, text::returnSym, 1), 1);
                break;
            case text::Type::release:
                consume(size);
                answer(close(), 1);
                break;
            }
        }
    }

    void serveText(const text::Request& first, std::size_t size) {
        std::size_t count = 0;
        if (!text::decodeText(first.payload, letters_, count)) {
            consume(size);
            answer(false, 1);
            return;
        }
        std::size_t used = size;
        std::size_t requests = 1;
        text::Request next;
        std::size_t nextSize = 0;
        while (text::parseRequest({buffer_.data() + used, filled_ - used}, next, nextSize) ==
                text::Parse::complete &&
            next.type == text::Type::text && text::decodeText(next.payload, letters_, count)) {
            used += nextSize;
            ++requests;
        }
        consume(used);
        const bool done = typeLetters(std::span(letters_).first(count));
        text::wipe(letters_.data(), count * sizeof letters_[0]);
        answer(done, requests);
    }

    const std::string runtime_ = runtimeDirectory();
    Host host_;
    text::Typist<Host> typist_{host_};
    Owed owed_;
    std::unique_ptr<Session> session_;
    Clock::time_point typed_{};
    std::array<std::uint8_t, 2 * text::requestLimit> buffer_{};
    std::size_t filled_ = 0;
    std::array<char32_t, 2 * text::textLimit> letters_{};
};

bool listening(int descriptor) {
    int value = 0;
    socklen_t size = sizeof value;
    if (getsockopt(descriptor, SOL_SOCKET, SO_DOMAIN, &value, &size) != 0 || value != AF_VSOCK)
        return false;
    size = sizeof value;
    return getsockopt(descriptor, SOL_SOCKET, SO_ACCEPTCONN, &value, &size) == 0 && value != 0;
}

// Caps Lock and the usual map of one display.
void restoreDisplay(
    const std::string& display, const std::string& runtime, const std::vector<std::string>& keys) {
    // Xwayland may still be behind with what the service sent before it ended.
    alarm(static_cast<unsigned>((text::stepLimit + text::backlogLimit).count()));
    auto keyboard = text::XKeyboard::open(display, keys);
    if (!keyboard)
        return;
    if (keyboard->lockNoted()) {
        const auto input = text::KWinInput::open(runtime);
        static_cast<void>(setCapsLock(*keyboard, input.get(), true));
        static_cast<void>(keyboard->noteLock(false));
    }
    static_cast<void>(keyboard->restore());
}

// One display after another, each in a process of its own: one that does not answer ends only that.
void restoreAll() {
    const std::string runtime = runtimeDirectory();
    const std::vector<std::string> keys = authorities(runtime);
    for (const std::string& display : displays()) {
        const pid_t child = fork();
        if (child <= 0) {
            restoreDisplay(display, runtime, keys);
            if (child == 0)
                _exit(0);
            continue;
        }
        while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "--restore") == 0) {
        restoreAll();
        return 0;
    }
    // The socket unit holds the port and passes it as descriptor 3.
    constexpr int listener = 3;
    if (argc != 1 || !listening(listener) || fcntl(listener, F_SETFL, O_NONBLOCK) != 0)
        return 1;
    std::signal(SIGPIPE, SIG_IGN);
    sigset_t stops;
    sigemptyset(&stops);
    sigaddset(&stops, SIGTERM);
    sigaddset(&stops, SIGINT);
    sigprocmask(SIG_BLOCK, &stops, nullptr);
    const int signals = signalfd(-1, &stops, SFD_CLOEXEC);
    if (signals < 0)
        return 1;
    Server server(listener, signals);
    return server.run() ? 0 : 1;
}
