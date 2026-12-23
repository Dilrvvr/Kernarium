// SPDX-License-Identifier: GPL-2.0-or-later
// kernarium-text: types text of any language into the window that has the focus, in the gaming and
// in the desktop session. Its socket unit holds the vsock port and only the host is served. It
// writes nothing anywhere, and overwrites what it held of a text when the text is done.
//
// kernarium-text --restore gives the usual key maps back and ends: the unit runs it when the
// service stopped, also when it was killed.

#include "kwin_input.hpp"
#include "text_protocol.hpp"
#include "text_typing.hpp"
#include "x_keyboard.hpp"

#include <linux/vm_sockets.h>
#include <dirent.h>
#include <poll.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <memory>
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
// And not sooner than this after it, when the host asks: Wine looks a letter up late.
constexpr std::chrono::milliseconds releaseGuard{200};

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
        if (!keyboard->focusChain().empty())
            return keyboard;
        if (!other)
            other = std::move(keyboard);
    }
    return other;
}

struct SystemClock {
    [[nodiscard]] static Clock::time_point now() {
        return Clock::now();
    }
    static void sleepUntil(Clock::time_point time) {
        std::this_thread::sleep_until(time);
    }
};

// The way into the session that runs now: gamescope's (the lent key codes, pressed through XTEST)
// or KWin's (pressed through fake input, and for a Wayland program as keysyms). It is also the
// `Keys` of the typist.
class Session {
public:
    static std::unique_ptr<Session> open(const std::string& runtime) {
        auto session = std::make_unique<Session>();
        if (accepting(runtime + "/gamescope-0")) {
            session->keyboard_ = openKeyboard(runtime);
            if (!session->keyboard_)
                return nullptr;
        } else {
            // XTEST raises a permission dialog in KWin's session, so only its fake input will do.
            session->input_ = text::KWinInput::open(runtime);
            if (!session->input_)
                return nullptr;
            session->keyboard_ = openKeyboard(runtime);
        }
        return session;
    }

    // Chooses the way for the window that has the focus now. False when no window can take text.
    bool focus() {
        direct_ = false;
        std::vector<xcb_window_t> chain;
        if (keyboard_)
            chain = keyboard_->focusChain();
        if (!chain.empty() && (!input_ || keyboard_->isClientWindow(chain))) {
            keyboard_->target(chain.front());
            return true;
        }
        direct_ = input_ != nullptr;
        return direct_ && input_->hasKeysym();
    }
    // A Wayland program has the focus: keysyms, no key map.
    [[nodiscard]] bool direct() const {
        return direct_;
    }
    bool symbol(std::uint32_t value) {
        return input_->keysym(value);
    }
    bool sync() {
        return input_->sync();
    }
    bool restore() {
        return !keyboard_ || keyboard_->restore();
    }

    bool lend(const std::array<std::uint32_t, text::lentCount>& wanted) {
        return keyboard_->lend(wanted);
    }
    bool ping() {
        return keyboard_->ping();
    }
    bool press(std::uint8_t code) {
        keyboard_->expect();
        return input_ ? input_->key(code - 8u) : keyboard_->xtest(code);
    }
    void awaitReleases(std::size_t count, std::chrono::milliseconds limit) {
        if (input_)
            static_cast<void>(input_->sync());
        keyboard_->awaitReleases(count, limit);
    }

private:
    std::unique_ptr<text::XKeyboard> keyboard_;
    std::unique_ptr<text::KWinInput> input_; // none in gamescope's session
    bool direct_ = false;
};

int acceptHost(int listener) {
    sockaddr_vm peer{};
    socklen_t size = sizeof peer;
    const int client =
        accept4(listener, reinterpret_cast<sockaddr*>(&peer), &size, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (client >= 0 && peer.svm_cid != VMADDR_CID_HOST) {
        close(client);
        return -1;
    }
    return client;
}

bool readable(int descriptor) {
    pollfd watched{descriptor, POLLIN, 0};
    return poll(&watched, 1, 0) > 0;
}

class Server {
public:
    Server(int listener, int signals) : listener_(listener), signals_(signals) {}

    void run() {
        while (!ending_) {
            std::array<pollfd, 3> watched{
                {{signals_, POLLIN, 0}, {listener_, POLLIN, 0}, {client_, POLLIN, 0}}};
            int wait = -1;
            if (session_) {
                const auto left =
                    std::chrono::ceil<std::chrono::milliseconds>(typed_ + idleLimit - Clock::now());
                wait = static_cast<int>(std::max<std::int64_t>(0, left.count()));
            }
            // Nothing runs while nothing comes: an idle guest is not woken by this.
            if (poll(watched.data(), watched.size(), wait) < 0 && errno != EINTR)
                break;
            if (watched[0].revents != 0)
                break;
            if (watched[1].revents != 0)
                adopt(acceptHost(listener_));
            if (watched[2].revents != 0 && client_ == watched[2].fd)
                receive();
            adopt(std::exchange(waiting_, -1));
            if (session_ && Clock::now() >= typed_ + idleLimit)
                close();
        }
        drop();
    }

private:
    // A newer connection replaces the old one.
    void adopt(int client) {
        if (client < 0)
            return;
        drop();
        client_ = client;
    }

    void drop() {
        if (client_ >= 0)
            ::close(client_);
        client_ = -1;
        filled_ = 0;
        text::wipe(buffer_.data(), buffer_.size());
        close();
    }

    // The usual map is back and the letters are forgotten.
    void close() {
        if (session_)
            static_cast<void>(session_->restore());
        session_.reset();
        typist_.clear();
    }

    // Whether the text that is being typed is to end: the service stops, or another connection
    // from the host waits.
    bool stopping() {
        if (readable(signals_))
            ending_ = true;
        if (waiting_ < 0 && readable(listener_))
            waiting_ = acceptHost(listener_);
        return ending_ || waiting_ >= 0;
    }

    Session* ready() {
        if (session_ && !session_->focus())
            close();
        if (!session_) {
            session_ = Session::open(runtime_);
            if (session_ && !session_->focus())
                close();
        }
        return session_.get();
    }

    bool typeLetters(std::span<const char32_t> letters) {
        Session* session = ready();
        if (!session)
            return false;
        bool done = true;
        if (session->direct()) {
            for (std::size_t at = 0; done && at < letters.size(); ++at) {
                done = (at % text::partLimit != 0 || (!stopping() && session->sync())) &&
                    session->symbol(text::keysymFor(letters[at]));
            }
            done = done && session->sync();
        } else {
            done = typist_.letters(*session, letters, [this] { return stopping(); });
        }
        typed_ = Clock::now();
        return done;
    }

    bool pressKey(std::uint8_t code, std::uint32_t symbol, std::size_t count) {
        Session* session = ready();
        if (!session)
            return false;
        bool done = true;
        if (session->direct()) {
            for (std::size_t at = 0; done && at < count; ++at) {
                done = (at % text::partLimit != 0 || (!stopping() && session->sync())) &&
                    session->symbol(symbol);
            }
            done = done && session->sync();
        } else {
            done = typist_.key(*session, code, count, [this] { return stopping(); });
        }
        typed_ = Clock::now();
        return done;
    }

    bool release() {
        if (!session_)
            return true;
        std::this_thread::sleep_until(typed_ + releaseGuard);
        const bool done = session_->restore();
        close();
        return done;
    }

    void answer(bool taken, std::size_t count) {
        const std::uint8_t byte = taken ? text::answerTaken : text::answerRefused;
        for (std::size_t index = 0; index < count && client_ >= 0; ++index) {
            if (send(client_, &byte, 1, MSG_NOSIGNAL | MSG_DONTWAIT) != 1)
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
            const ssize_t count =
                recv(client_, buffer_.data() + filled_, buffer_.size() - filled_, MSG_DONTWAIT);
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
        while (client_ >= 0 && !ending_ && waiting_ < 0) {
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
                answer(release(), 1);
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
    const int listener_;
    const int signals_;
    int client_ = -1;
    int waiting_ = -1;
    bool ending_ = false;
    SystemClock clock_;
    text::Typist<SystemClock> typist_{clock_};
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

} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "--restore") == 0) {
        const std::string runtime = runtimeDirectory();
        const std::vector<std::string> keys = authorities(runtime);
        for (const std::string& display : displays()) {
            if (auto keyboard = text::XKeyboard::open(display, keys))
                static_cast<void>(keyboard->restore());
        }
        return 0;
    }
    // The socket unit holds the port and passes it as descriptor 3.
    constexpr int listener = 3;
    if (argc != 1 || !listening(listener))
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
    server.run();
    return 0;
}
