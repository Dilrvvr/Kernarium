// SPDX-License-Identifier: GPL-2.0-or-later
// How a text reaches the window that has the focus. Before each part the service makes sure that the
// same window still has it. For an X window the key codes of the letters and digits are lent to the
// part's own letters, the window is asked twice whether it has caught up, the codes are pressed, and
// the usual key map comes back later. A Wayland program gets keysyms. No X and no sockets here, so
// that any host can test it.
#pragma once

#include "text_protocol.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <utility>

namespace kernarium::text {

struct Row {
    std::uint8_t first;
    std::uint8_t length;
};

// The four rows of the keyboard's letters, digits and signs: X key codes are the input layer's
// codes plus 8.
inline constexpr std::array<Row, 4> rows{{{10, 12}, {24, 12}, {38, 12}, {51, 11}}};
inline constexpr std::size_t lentCount = 47;
inline constexpr std::uint8_t firstCode = 10;
inline constexpr std::uint8_t codeSpan = 52;

[[nodiscard]] constexpr std::uint8_t lentCode(std::size_t index) {
    for (const Row& row : rows) {
        if (index < row.length)
            return static_cast<std::uint8_t>(row.first + index);
        index -= row.length;
    }
    return 0;
}

inline constexpr std::uint8_t backspaceCode = 22;
inline constexpr std::uint8_t enterCode = 36;
inline constexpr std::uint32_t backspaceSym = 0xff08;
inline constexpr std::uint32_t returnSym = 0xff0d;

// The keysym of a letter: Latin-1 is its own, anything else is named by its code point.
[[nodiscard]] constexpr std::uint32_t keysymFor(char32_t letter) {
    const auto value = static_cast<std::uint32_t>(letter);
    return (value >= 0x20 && value < 0x7f) || (value >= 0xa0 && value < 0x100)
        ? value
        : 0x01000000u | value;
}

// Steam's page loses a key when about 50 reach it without a pause (its log: React error 185), also
// when they come at a slow pace, and it takes about 2 s without one to start over. So at most
// burstLimit keys go to it together, and then none for burstRest. Other windows need no rest.
inline constexpr std::size_t partLimit = 32;
inline constexpr std::size_t burstLimit = 40;
inline constexpr std::chrono::milliseconds burstRest{2500};
inline constexpr std::chrono::milliseconds releaseWait{500};
// A window that takes no question, or did not answer it, gets this long instead.
inline constexpr std::chrono::milliseconds silentWait{300};
// Wine looks a letter up after it has answered; it gets this long, or longer for a long part.
inline constexpr std::chrono::milliseconds settleLeast{100};
inline constexpr std::chrono::milliseconds settlePerLetter{20};
// A program takes a press within 2 ms of the same key's release for a repeat of the key, and may
// drop it. This is the time between the server's having that release and the next press.
inline constexpr std::chrono::milliseconds repeatGap{5};
// What an X server or KWin does not answer is not waited for longer than this: the service ends.
// A slow host must not reach it.
inline constexpr std::chrono::seconds stepLimit{15};
// Xwayland takes this long, at most, for a keysym that KWin's map lacks (up to 200 ms measured):
// KWin gives it a new map for each, and Xwayland answers nothing until it has taken them all.
inline constexpr std::chrono::milliseconds keysymCost{500};
// No longer than this is held to Xwayland's account, however long the text: twice the longest wait
// measured, 57 s after 300 letters. So a server that hangs is still found.
inline constexpr std::chrono::seconds backlogLimit{120};

// Whether a window's WM_CLASS, the instance and the class each ended by a NUL, is one of Steam's.
[[nodiscard]] inline bool steamClass(std::string_view wmClass) {
    const std::size_t end = wmClass.find('\0');
    if (end == std::string_view::npos)
        return false;
    std::string_view name = wmClass.substr(end + 1);
    name = name.substr(0, name.find('\0'));
    return wmClass.substr(0, end) == "steamwebhelper" || name == "steam" || name == "Steam";
}

// The display gamescope names in its property, which is a string however wide the property's items
// are: the text up to the first NUL, when it is a display's.
[[nodiscard]] inline std::string_view displayName(std::string_view value) {
    const std::string_view name = value.substr(0, value.find('\0'));
    return name.starts_with(':') ? name : std::string_view{};
}

// Whether a client message is a window's answer to the question numbered `stamp`.
[[nodiscard]] constexpr bool answersPing(std::span<const std::uint32_t, 5> data, std::uint32_t ping,
    std::uint32_t stamp, std::uint32_t window) {
    return data[0] == ping && data[1] == stamp && data[2] == window;
}

// The releases that are still to come of the keys that were pressed. Others, such as a hand's or a
// gamepad's, do not count.
class Releases {
public:
    void expect(std::span<const std::uint8_t> codes) {
        pending_ = {};
        left_ = codes.size();
        for (const std::uint8_t code : codes)
            ++pending_[code];
    }
    void saw(std::uint32_t code) {
        if (code < pending_.size() && pending_[code] != 0) {
            --pending_[code];
            --left_;
        }
    }
    [[nodiscard]] bool done() const {
        return left_ == 0;
    }

private:
    std::array<std::uint16_t, 256> pending_{};
    std::size_t left_ = 0;
};

// Gives the letters the lent codes in turn, so that a code is taken again as late as possible.
class Ring {
public:
    // `part` is at most partLimit letters; `codes` receives the key code to press for each.
    void assign(std::span<const char32_t> part, std::span<std::uint8_t> codes) {
        std::array<char32_t, partLimit> letters{};
        std::array<std::uint8_t, partLimit> keys{};
        std::size_t count = 0;
        for (std::size_t index = 0; index < part.size(); ++index) {
            std::size_t known = 0;
            while (known < count && letters[known] != part[index])
                ++known;
            if (known == count) {
                const std::size_t slot = next_++ % lentCount;
                syms_[slot] = keysymFor(part[index]);
                letters[count] = part[index];
                keys[count] = lentCode(slot);
                ++count;
            }
            codes[index] = keys[known];
        }
        wipe(letters.data(), sizeof letters);
    }
    // The keysym each lent code is to have; 0 for one that no letter has taken since clear().
    [[nodiscard]] const std::array<std::uint32_t, lentCount>& syms() const {
        return syms_;
    }
    void clear() {
        wipe(syms_.data(), sizeof syms_);
    }

private:
    std::array<std::uint32_t, lentCount> syms_{};
    std::size_t next_ = 0;
};

inline constexpr std::size_t maxSymsPerCode = 32;

// What the lent codes had before, and whether Caps Lock was taken off. It is kept on the X server
// while something is borrowed, so that it comes back also after the service was killed, and it goes
// with the X server.
struct SavedKeys {
    std::uint32_t perCode = 0;
    bool locked = false;
    // The keysym a code was given; 0: not borrowed.
    std::array<std::uint32_t, lentCount> lent{};
    // What of ours the code held before that, and holds until the server's map is written.
    std::array<std::uint32_t, lentCount> earlier{};
    std::array<std::array<std::uint32_t, maxSymsPerCode>, lentCount> usual{};
};

// Whether a code still holds what it was given: our letter on both levels. A layout the server put
// there since does not look like that.
[[nodiscard]] inline bool holdsOurs(
    const std::uint32_t* code, const SavedKeys& saved, std::size_t index) {
    return saved.lent[index] != 0 && code[0] != 0 && code[0] == code[1] &&
        (code[0] == saved.lent[index] || code[0] == saved.earlier[index]);
}

// `map` holds the keysyms of the codes firstCode onwards, `per` for each. Gives the lent codes the
// wanted keysyms and remembers what they had. False when the map cannot be used.
[[nodiscard]] inline bool lendKeys(std::span<std::uint32_t> map, std::uint32_t per,
    const std::array<std::uint32_t, lentCount>& wanted, SavedKeys& saved) {
    if (per < 2 || per > maxSymsPerCode || map.size() != std::size_t{codeSpan} * per)
        return false;
    for (std::size_t index = 0; index < lentCount; ++index) {
        if (wanted[index] == 0)
            continue;
        std::uint32_t* code = map.data() + std::size_t{lentCode(index)} * per - firstCode * per;
        // A code that does not hold what it was given has been given something else by the server:
        // a new usual one.
        const bool ours = holdsOurs(code, saved, index);
        if (!ours) {
            saved.usual[index] = {};
            std::copy_n(code, per, saved.usual[index].begin());
        }
        saved.earlier[index] = ours ? code[0] : 0;
        saved.lent[index] = wanted[index];
        std::fill_n(code, per, 0u);
        // Both levels, so that a held Shift changes nothing.
        code[0] = code[1] = wanted[index];
    }
    // Widest first: the server's width may shrink while codes are borrowed.
    saved.perCode = std::max(saved.perCode, per);
    return true;
}

// Gives back every code that still holds what it was given, and forgets all of them. True when the
// map changed.
[[nodiscard]] inline bool returnKeys(
    std::span<std::uint32_t> map, std::uint32_t per, SavedKeys& saved) {
    bool changed = false;
    if (per >= 2 && per <= maxSymsPerCode && map.size() == std::size_t{codeSpan} * per) {
        for (std::size_t index = 0; index < lentCount; ++index) {
            std::uint32_t* code = map.data() + std::size_t{lentCode(index)} * per - firstCode * per;
            if (!holdsOurs(code, saved, index))
                continue;
            std::copy_n(saved.usual[index].begin(), per, code);
            changed = true;
        }
    }
    wipe(saved.lent.data(), sizeof saved.lent);
    wipe(saved.earlier.data(), sizeof saved.earlier);
    return changed;
}

// The form on the root window: 2, per, whether Caps Lock is to come back, then for each lent code
// its keysym, the earlier one and its usual ones.
inline constexpr std::uint32_t savedVersion = 2;

[[nodiscard]] constexpr std::size_t savedSize(std::uint32_t per) {
    return 3 + lentCount * (std::size_t{2} + per);
}

inline constexpr std::size_t savedSizeLimit = savedSize(maxSymsPerCode);

// Writes savedSize(saved.perCode) words.
inline void encodeSaved(const SavedKeys& saved, std::span<std::uint32_t> words) {
    words[0] = savedVersion;
    words[1] = saved.perCode;
    words[2] = saved.locked ? 1 : 0;
    std::size_t at = 3;
    for (std::size_t index = 0; index < lentCount; ++index) {
        words[at++] = saved.lent[index];
        words[at++] = saved.earlier[index];
        std::copy_n(saved.usual[index].begin(), saved.perCode, words.begin() + at);
        at += saved.perCode;
    }
}

[[nodiscard]] inline bool decodeSaved(std::span<const std::uint32_t> words, SavedKeys& saved) {
    if (words.size() < 3 || words[0] != savedVersion || words[1] < 2 || words[1] > maxSymsPerCode ||
        words.size() != savedSize(words[1]))
        return false;
    saved.perCode = words[1];
    saved.locked = words[2] != 0;
    std::size_t at = 3;
    for (std::size_t index = 0; index < lentCount; ++index) {
        saved.lent[index] = words[at++];
        saved.earlier[index] = words[at++];
        saved.usual[index] = {};
        std::copy_n(words.begin() + at, saved.perCode, saved.usual[index].begin());
        at += saved.perCode;
    }
    return true;
}

// Until when Xwayland may still be busy with the keysyms that went to Wayland programs, as long as
// it has not answered since.
class Backlog {
public:
    void sent(std::uint32_t symbol, std::chrono::steady_clock::time_point now) {
        // KWin's map has the printable ASCII and the keys such as BackSpace.
        const bool mapped =
            (symbol >= 0x20 && symbol < 0x7f) || (symbol >= 0xff00 && symbol <= 0xffff);
        if (!mapped) {
            until_ = std::min<std::chrono::steady_clock::time_point>(
                std::max(until_, now) + keysymCost, now + backlogLimit);
        }
    }
    // An answer comes after all that went before.
    void answered() {
        until_ = {};
    }
    [[nodiscard]] bool behind(std::chrono::steady_clock::time_point now) const {
        return until_ > now;
    }
    // How long a step that begins now may take.
    [[nodiscard]] std::chrono::seconds limit(std::chrono::steady_clock::time_point now) const {
        return stepLimit +
            std::chrono::ceil<std::chrono::seconds>(
                std::max(until_ - now, std::chrono::steady_clock::duration::zero()));
    }

private:
    std::chrono::steady_clock::time_point until_{};
};

// The order of one text: the parts, the rests, the lent codes, the questions and the presses. `Keys`
// does them on the window that has the focus:
//   bool beginPart()     the window and the way are those the text began with, and no key is held
//                        that would make commands of the letters. A Wayland program is asked once
//                        per text, as the question waits for Xwayland
//   bool capsOff()       Caps Lock is off from now on, once per text of letters
//   void capsBack()      Caps Lock as it was, at the end of every text of letters
//   bool aimed()         the window and the way are still those
//   bool direct()        a Wayland program: keysyms, no key map
//   bool paced()         a window that loses keys which come without a rest
//   bool symbol(std::uint32_t), bool sync()     one keysym, and all of them taken
//   bool lend(const std::array<std::uint32_t, lentCount>&)  the lent codes get these keysyms
//   bool ping()          true once the window answered that it has caught up; false at once for a
//                        window that takes no such question
//   void expect(std::span<const std::uint8_t>), bool press(std::uint8_t),
//   void awaitReleases(std::chrono::milliseconds)
//                        codes that will be pressed, one press and release of each, and a wait
//                        until the X server has seen their releases, or the time is up
// and `Clock` is std::chrono::steady_clock's time, with
//   bool sleepUntil(time)   false when the text is to end: nobody waits for it, or it has to stop
//   void pause(duration)    a short wait that nothing ends
template <class Clock> class Typist {
public:
    explicit Typist(Clock& clock) : clock_(clock) {}

    // False when the keys failed, the window changed or the text was to end; a part of the text may
    // have arrived.
    template <class Keys> [[nodiscard]] bool letters(Keys& keys, std::span<const char32_t> text) {
        std::array<std::uint8_t, partLimit> codes{};
        std::size_t at = 0;
        bool done = true;
        while (at < text.size() && done) {
            if (!rest(keys)) {
                done = false;
                break;
            }
            const std::size_t count = take(keys, text.size() - at);
            const std::span<const char32_t> part = text.subspan(at, count);
            done = begin(keys, at == 0) && (at != 0 || keys.capsOff()) &&
                (keys.direct() ? symbols(keys, part)
                               : lent(keys, part, std::span(codes).first(count)));
            at += count;
        }
        keys.capsBack();
        wipe(codes.data(), sizeof codes);
        return done;
    }

    // Presses one key, such as backspace, `count` times.
    template <class Keys>
    [[nodiscard]] bool key(Keys& keys, std::uint8_t code, std::uint32_t symbol, std::size_t count) {
        std::array<std::uint8_t, partLimit> codes{};
        codes.fill(code);
        bool done = true;
        bool first = true;
        while (count != 0 && done) {
            if (!rest(keys))
                return false;
            const std::size_t taken = take(keys, count);
            done = begin(keys, std::exchange(first, false));
            if (done && keys.direct()) {
                for (std::size_t at = 0; done && at < taken; ++at)
                    done = keys.symbol(symbol);
                done = done && keys.sync();
                ended_ = clock_.now();
            } else if (done) {
                done = press(keys, std::span(codes).first(taken), catchUp(keys));
            }
            count -= taken;
        }
        return done;
    }

    // The usual map came back: the letters are forgotten.
    void clear() {
        ring_.clear();
    }

private:
    // A run that is full waits until the page has had its rest. False when the text is to end.
    template <class Keys> bool rest(Keys& keys) {
        if (keys.paced() && run_ >= burstLimit && !clock_.sleepUntil(ended_ + burstRest))
            return false;
        if (clock_.now() - ended_ >= burstRest)
            run_ = 0;
        return clock_.sleepUntil(clock_.now());
    }

    template <class Keys> static bool begin(Keys& keys, bool first) {
        return (!first && keys.direct()) || keys.beginPart();
    }

    // How many keys the next part takes.
    template <class Keys> std::size_t take(Keys& keys, std::size_t remaining) {
        std::size_t count = std::min(remaining, partLimit);
        if (keys.paced()) {
            count = std::min(count, burstLimit - run_);
            run_ += count;
        }
        return count;
    }

    template <class Keys> bool symbols(Keys& keys, std::span<const char32_t> part) {
        for (const char32_t letter : part) {
            if (!keys.symbol(keysymFor(letter)))
                return false;
        }
        const bool done = keys.sync();
        ended_ = clock_.now();
        return done;
    }

    template <class Keys>
    bool lent(Keys& keys, std::span<const char32_t> part, std::span<std::uint8_t> codes) {
        ring_.assign(part, codes);
        if (!keys.lend(ring_.syms()))
            return false;
        const bool answered = catchUp(keys);
        // In the question's place, a while to read the new map.
        if (!answered && !clock_.sleepUntil(clock_.now() + silentWait))
            return false;
        return press(keys, codes, answered);
    }

    // Asks twice. False when the window gave no answer: it is not asked again for this part.
    template <class Keys> bool catchUp(Keys& keys) {
        return keys.ping() && keys.ping();
    }

    template <class Keys>
    bool press(Keys& keys, std::span<const std::uint8_t> codes, bool answered) {
        // The questions took a while: nothing is pressed for a text that nobody waits for, or into
        // another window.
        if (!clock_.sleepUntil(clock_.now()) || !keys.aimed())
            return false;
        // A program takes a press right after the same key's release for a repeat of the key, by
        // the server's times of both. So the keys go in runs that hold no code twice in a row, and
        // the next run waits until the server has had the releases, and a moment more.
        std::size_t from = 0;
        for (std::size_t at = 1; at <= codes.size(); ++at) {
            if (at < codes.size() && codes[at] != codes[at - 1])
                continue;
            if (from != 0)
                clock_.pause(repeatGap);
            const std::span<const std::uint8_t> run = codes.subspan(from, at - from);
            keys.expect(run);
            for (const std::uint8_t code : run) {
                if (!keys.press(code))
                    return false;
                ended_ = clock_.now();
            }
            keys.awaitReleases(releaseWait);
            from = at;
        }
        if (answered)
            static_cast<void>(catchUp(keys));
        clock_.pause(
            std::max<std::chrono::milliseconds>(settleLeast, settlePerLetter * codes.size()));
        ended_ = clock_.now();
        return true;
    }

    Clock& clock_;
    Ring ring_;
    std::size_t run_ = 0;
    std::chrono::steady_clock::time_point ended_{};
};

} // namespace kernarium::text
