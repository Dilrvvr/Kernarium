// SPDX-License-Identifier: GPL-2.0-or-later
// How a text reaches a window of Xwayland. The key codes of the letters and digits are lent to the
// text's own letters, the window is asked twice whether it has caught up, the codes are pressed, and
// the usual key map comes back later. No X and no sockets here, so that any host can test it.
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace kernarium::text {

// Overwrites what was typed, also where the compiler sees no later read.
inline void wipe(void* data, std::size_t size) {
    std::memset(data, 0, size);
    __asm__ __volatile__("" : : "r"(data) : "memory");
}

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

// Steam's page loses letters when more than about 45 come at once (its log: React error 185), so at
// most burstLimit come together, and then paceCount in each paceTime, until a rest of burstRest.
inline constexpr std::size_t partLimit = 32;
inline constexpr std::size_t burstLimit = 40;
inline constexpr std::size_t paceCount = 8;
inline constexpr std::chrono::milliseconds paceTime{320};
inline constexpr std::chrono::milliseconds burstRest{1000};
inline constexpr std::chrono::milliseconds releaseWait{500};
// A window that does not answer the question gets this long instead.
inline constexpr std::chrono::milliseconds silentWait{300};
// Wine looks a letter up after it has answered; it gets this long, or longer for a long part.
inline constexpr std::chrono::milliseconds settleLeast{100};
inline constexpr std::chrono::milliseconds settlePerLetter{20};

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

// What the lent codes had before. It is kept on the X server while they are borrowed, so that the
// usual map comes back also after the service was killed, and it goes with the X server.
struct SavedKeys {
    std::uint32_t perCode = 0;
    // The keysym a code was given; 0: not borrowed.
    std::array<std::uint32_t, lentCount> lent{};
    std::array<std::array<std::uint32_t, maxSymsPerCode>, lentCount> usual{};
};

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
        // A code that is not what it was given has been given something else by the server: a new
        // usual one.
        if (saved.lent[index] == 0 || code[0] != saved.lent[index]) {
            saved.usual[index] = {};
            std::copy_n(code, per, saved.usual[index].begin());
        }
        saved.lent[index] = wanted[index];
        std::fill_n(code, per, 0u);
        // Both levels, so that a held Shift or Caps Lock changes nothing.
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
            if (saved.lent[index] == 0 || code[0] != saved.lent[index])
                continue;
            std::copy_n(saved.usual[index].begin(), per, code);
            changed = true;
        }
    }
    wipe(saved.lent.data(), sizeof saved.lent);
    return changed;
}

// The form on the root window: 1, per, then for each lent code its keysym and its usual ones.
inline constexpr std::uint32_t savedVersion = 1;

[[nodiscard]] constexpr std::size_t savedSize(std::uint32_t per) {
    return 2 + lentCount * (std::size_t{1} + per);
}

inline constexpr std::size_t savedSizeLimit = savedSize(maxSymsPerCode);

// Writes savedSize(saved.perCode) words.
inline void encodeSaved(const SavedKeys& saved, std::span<std::uint32_t> words) {
    words[0] = savedVersion;
    words[1] = saved.perCode;
    std::size_t at = 2;
    for (std::size_t index = 0; index < lentCount; ++index) {
        words[at++] = saved.lent[index];
        std::copy_n(saved.usual[index].begin(), saved.perCode, words.begin() + at);
        at += saved.perCode;
    }
}

[[nodiscard]] inline bool decodeSaved(std::span<const std::uint32_t> words, SavedKeys& saved) {
    if (words.size() < 2 || words[0] != savedVersion || words[1] < 2 || words[1] > maxSymsPerCode ||
        words.size() != savedSize(words[1]))
        return false;
    saved.perCode = words[1];
    std::size_t at = 2;
    for (std::size_t index = 0; index < lentCount; ++index) {
        saved.lent[index] = words[at++];
        saved.usual[index] = {};
        std::copy_n(words.begin() + at, saved.perCode, saved.usual[index].begin());
        at += saved.perCode;
    }
    return true;
}

// The order of one text: the pacing, the lent codes, the questions and the presses. `Keys` does them
// on the window that has the focus:
//   bool lend(const std::array<std::uint32_t, lentCount>&)  the lent codes get these keysyms
//   bool ping()                   true once the window answered that it has caught up
//   bool press(std::uint8_t)      one press and release of a key code
//   void awaitReleases(std::size_t, std::chrono::milliseconds)
//                                 until the X server has seen that many releases, or the time is up
// and `Clock` is std::chrono::steady_clock's time, with sleepUntil().
template <class Clock> class Typist {
public:
    explicit Typist(Clock& clock) : clock_(clock) {}

    // False when the keys failed, or stop() asked for an end; a part of the text may have arrived.
    template <class Keys, class Stop>
    [[nodiscard]] bool letters(Keys& keys, std::span<const char32_t> text, Stop stop) {
        std::array<std::uint8_t, partLimit> codes{};
        std::size_t at = 0;
        bool done = true;
        while (at < text.size() && done) {
            if (stop()) {
                done = false;
                break;
            }
            const std::size_t count = next(text.size() - at);
            const std::span<const char32_t> part = text.subspan(at, count);
            ring_.assign(part, codes);
            done = keys.lend(ring_.syms());
            if (done) {
                catchUp(keys);
                done = press(keys, std::span(codes).first(count));
            }
            at += count;
        }
        wipe(codes.data(), sizeof codes);
        return done;
    }

    // Presses one key code, such as backspace, `count` times.
    template <class Keys, class Stop>
    [[nodiscard]] bool key(Keys& keys, std::uint8_t code, std::size_t count, Stop stop) {
        std::array<std::uint8_t, partLimit> codes{};
        codes.fill(code);
        while (count != 0) {
            if (stop())
                return false;
            const std::size_t taken = next(count);
            catchUp(keys);
            if (!press(keys, std::span(codes).first(taken)))
                return false;
            count -= taken;
        }
        return true;
    }

    // The usual map came back: the letters are forgotten.
    void clear() {
        ring_.clear();
    }

private:
    // Waits until the next part may start and says how many letters it takes.
    std::size_t next(std::size_t remaining) {
        if (clock_.now() - ended_ > burstRest)
            run_ = 0;
        std::size_t room = paceCount;
        if (run_ < burstLimit)
            room = std::min(partLimit, burstLimit - run_);
        else
            clock_.sleepUntil(began_ + paceTime);
        const std::size_t count = std::min(remaining, room);
        run_ += count;
        began_ = clock_.now();
        return count;
    }

    template <class Keys> void catchUp(Keys& keys) {
        if (!keys.ping()) {
            clock_.sleepUntil(clock_.now() + silentWait);
            return;
        }
        static_cast<void>(keys.ping());
    }

    template <class Keys> bool press(Keys& keys, std::span<const std::uint8_t> codes) {
        for (const std::uint8_t code : codes) {
            if (!keys.press(code))
                return false;
        }
        keys.awaitReleases(codes.size(), releaseWait);
        catchUp(keys);
        clock_.sleepUntil(clock_.now() +
            std::max<std::chrono::milliseconds>(settleLeast, settlePerLetter * codes.size()));
        ended_ = clock_.now();
        return true;
    }

    Clock& clock_;
    Ring ring_;
    std::size_t run_ = 0;
    std::chrono::steady_clock::time_point began_{};
    std::chrono::steady_clock::time_point ended_{};
};

} // namespace kernarium::text
