// SPDX-License-Identifier: GPL-2.0-or-later
// The Deckarium image's text service: the host's requests, the borrowed key codes and the usual map
// they come back to, and the order and pace in which a text reaches a window.
#include "text_protocol.hpp"
#include "text_typing.hpp"
#include "require.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace kernarium::text;
using uml::testing::require;
using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

namespace {

std::vector<std::uint8_t> request(std::uint8_t type, std::span<const std::uint8_t> payload) {
    std::vector<std::uint8_t> bytes{'K', 'T', 1, type};
    for (int shift = 0; shift < 32; shift += 8)
        bytes.push_back(static_cast<std::uint8_t>(payload.size() >> shift));
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

Parse parsed(std::span<const std::uint8_t> bytes) {
    Request read;
    std::size_t size = 0;
    return parseRequest(bytes, read, size);
}

void require_requests_are_read() {
    const std::array<std::uint8_t, 3> abc{'a', 'b', 'c'};
    std::vector<std::uint8_t> bytes = request(1, abc);
    bytes.insert(bytes.end(), {'K', 'T', 1, 4, 0, 0, 0, 0});
    Request read;
    std::size_t size = 0;
    require(parseRequest(bytes, read, size) == Parse::complete && size == 11 &&
            read.type == Type::text &&
            std::equal(read.payload.begin(), read.payload.end(), abc.begin()),
        "a text, with the request after it left alone");
    require(parseRequest(std::span(bytes).subspan(size), read, size) == Parse::complete &&
            size == 8 && read.type == Type::release && read.payload.empty(),
        "a release");
    for (std::size_t length = 0; length < 11; ++length)
        require(parsed(std::span(bytes).first(length)) == Parse::partial, "a part waits");
    require(parsed(request(3, {})) == Parse::complete, "an enter");
    const std::array<std::uint8_t, 4> three{3, 0, 0, 0};
    require(
        parsed(request(2, three)) == Parse::complete && eraseCount(three) == 3, "three presses");
}

void require_wrong_requests_are_refused() {
    const std::array<std::uint8_t, 4> four{'a', 'b', 'c', 'd'};
    for (const std::size_t byte : {0u, 1u, 2u}) {
        std::vector<std::uint8_t> bytes = request(1, four);
        bytes[byte] ^= 0x20;
        require(parsed(bytes) == Parse::malformed, "a changed head is refused");
        require(parsed(std::span(bytes).first(byte + 1)) == Parse::malformed,
            "also before the rest has come");
    }
    require(parsed(request(0, {})) == Parse::malformed, "no type 0");
    require(parsed(request(5, {})) == Parse::malformed, "no type 5");
    require(parsed(request(1, {})) == Parse::malformed, "no empty text");
    require(parsed(request(3, four)) == Parse::malformed, "enter takes nothing");
    require(parsed(request(4, four)) == Parse::malformed, "release takes nothing");
    require(parsed(request(2, {})) == Parse::malformed, "a count is four bytes");
    const std::vector<std::uint8_t> longest(textLimit, 'a');
    require(parsed(request(1, longest)) == Parse::complete, "the longest text");
    const std::vector<std::uint8_t> longer(textLimit + 1, 'a');
    const std::vector<std::uint8_t> head = request(1, longer);
    require(parsed(std::span(head).first(headerSize)) == Parse::malformed,
        "a longer one is refused by its head");
    require(eraseCount(std::array<std::uint8_t, 4>{0, 0, 0, 0}) == 0, "no presses");
    require(eraseCount(std::array<std::uint8_t, 4>{1, 0x10, 0, 0}) == 0, "over the limit");
}

bool decodes(std::string_view utf8, std::u32string_view expected) {
    std::array<char32_t, 64> out{};
    std::size_t count = 0;
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(utf8.data());
    if (!decodeText({bytes, utf8.size()}, out, count))
        return false;
    return std::u32string_view(out.data(), count) == expected;
}

bool refused(std::string_view utf8) {
    std::array<char32_t, 64> out{};
    std::size_t count = 7;
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(utf8.data());
    return !decodeText({bytes, utf8.size()}, out, count) && count == 7;
}

void require_text_is_decoded() {
    require(decodes("A~ ", U"A~ "), "ASCII");
    require(decodes("é€日\U0001F600", U"é€日\U0001F600"), "two, three and four bytes");
    require(decodes("\u00a0\ue000\U0010ffff", U"\u00a0\ue000\U0010ffff"), "the edges");
    require(refused(std::string_view("a\0b", 3)), "a NUL");
    require(refused("a\nb") && refused("a\tb") && refused("\x1b"), "control characters");
    require(refused("\x7f") && refused("\xc2\x80") && refused("\xc2\x9f"), "DEL and C1");
    require(refused("\xc0\xaf") && refused("\xe0\x80\xaf") && refused("\xf0\x80\x80\xaf"),
        "longer forms than needed");
    require(refused("\xed\xa0\x80") && refused("\xed\xbf\xbf"), "surrogates");
    require(refused("\xf4\x90\x80\x80") && refused("\xf8\x88\x80\x80\x80"), "beyond Unicode");
    require(refused("\x80") && refused("\xc3") && refused("\xe6\x97") && refused("\xc3\x41"),
        "cut or wrong continuations");
    std::array<char32_t, 3> three{};
    std::size_t count = 2;
    const std::array<std::uint8_t, 2> two{'a', 'b'};
    require(!decodeText(two, three, count) && count == 2, "what does not fit is not taken");
}

void require_keysyms() {
    require(keysymFor(U'a') == 'a' && keysymFor(U'é') == 0xe9 && keysymFor(U'ÿ') == 0xff,
        "Latin-1 is its own keysym");
    require(keysymFor(U'€') == 0x010020acu && keysymFor(U'日') == 0x010065e5u &&
            keysymFor(U'\U0001F600') == 0x0101f600u,
        "the rest is named by its code point");
}

void require_the_lent_codes() {
    std::set<int> codes;
    for (std::size_t index = 0; index < lentCount; ++index)
        codes.insert(lentCode(index));
    require(codes.size() == lentCount, "47 different codes");
    require(*codes.begin() >= firstCode && *codes.rbegin() < firstCode + codeSpan,
        "within the span that is read");
    // Backspace, Tab, Enter, Left Control and Left Shift keep their own keys.
    for (const int key : {int{backspaceCode}, 23, int{enterCode}, 37, 50})
        require(!codes.contains(key), "a key that is not a letter's stays");
}

void require_the_ring() {
    Ring ring;
    std::array<std::uint8_t, partLimit> codes{};
    const std::u32string_view part = U"abab€a";
    ring.assign(part, codes);
    require(codes[0] == codes[2] && codes[0] == codes[5] && codes[1] == codes[3],
        "one code for each different letter of a part");
    require(codes[0] == lentCode(0) && codes[1] == lentCode(1) && codes[4] == lentCode(2),
        "codes in turn");
    require(ring.syms()[0] == 'a' && ring.syms()[1] == 'b' && ring.syms()[2] == 0x010020acu &&
            ring.syms()[3] == 0,
        "what each code is to have");
    ring.assign(std::u32string_view(U"a"), codes);
    require(codes[0] == lentCode(3), "the next part takes the next codes, also for a letter seen");
    std::u32string many;
    for (char32_t letter = U'\u4e00'; letter < U'\u4e00' + partLimit; ++letter)
        many += letter;
    ring.assign(many, codes);
    ring.assign(many, codes);
    require(codes[partLimit - 1] == lentCode((4 + 2 * partLimit - 1) % lentCount),
        "after the last code the first comes again");
    ring.clear();
    require(std::all_of(ring.syms().begin(), ring.syms().end(),
                [](std::uint32_t symbol) { return symbol == 0; }),
        "forgotten");
}

// A map of the server with `per` keysyms for each code; the usual ones name their place.
std::vector<std::uint32_t> usualMap(std::uint32_t per) {
    std::vector<std::uint32_t> map(std::size_t{codeSpan} * per);
    for (std::size_t index = 0; index < map.size(); ++index)
        map[index] = static_cast<std::uint32_t>(0x1000 + index);
    return map;
}

std::size_t place(std::size_t index, std::uint32_t per) {
    return std::size_t{static_cast<std::size_t>(lentCode(index) - firstCode)} * per;
}

void require_the_usual_map_comes_back() {
    const std::vector<std::uint32_t> usual = usualMap(4);
    std::vector<std::uint32_t> map = usual;
    SavedKeys saved;
    std::array<std::uint32_t, lentCount> wanted{};
    wanted[0] = 0x010065e5u;
    wanted[20] = 0xe9;
    require(lendKeys(map, 4, wanted, saved), "lent");
    require(map[place(0, 4)] == 0x010065e5u && map[place(0, 4) + 1] == 0x010065e5u &&
            map[place(0, 4) + 2] == 0 && map[place(0, 4) + 3] == 0,
        "both levels, and no more");
    require(map[place(1, 4)] == usual[place(1, 4)], "the others stay");
    // Another text takes another letter for the first code: the usual one is still the first one.
    wanted[0] = 0x010672u;
    require(lendKeys(map, 4, wanted, saved), "lent again");
    std::vector<std::uint32_t> words(savedSize(saved.perCode));
    encodeSaved(saved, words);
    SavedKeys read;
    require(decodeSaved(words, read), "what is kept can be read");
    require(returnKeys(map, 4, read) && map == usual, "everything as it was");
    require(!returnKeys(map, 4, read), "nothing is given back twice");
}

void require_a_replaced_map_is_left_alone() {
    std::vector<std::uint32_t> map = usualMap(2);
    SavedKeys saved;
    std::array<std::uint32_t, lentCount> wanted{};
    wanted[0] = 0x3b1;
    wanted[1] = 0x3b2;
    require(lendKeys(map, 2, wanted, saved), "lent");
    // The server's map is replaced under the first code (another layout).
    map[place(0, 2)] = 0x5555;
    map[place(0, 2) + 1] = 0x6666;
    std::vector<std::uint32_t> copy = map;
    require(returnKeys(copy, 2, saved), "the second code is given back");
    require(copy[place(0, 2)] == 0x5555, "the replaced one is not touched");
    require(copy[place(1, 2)] == usualMap(2)[place(1, 2)], "the other is as it was");

    SavedKeys again;
    std::vector<std::uint32_t> other = usualMap(2);
    require(lendKeys(other, 2, wanted, again), "lent");
    other[place(0, 2)] = 0x7777;
    require(lendKeys(other, 2, wanted, again), "lent after a new layout");
    require(returnKeys(other, 2, again) && other[place(0, 2)] == 0x7777,
        "the new layout's key is the usual one now");
}

void require_wrong_saved_keys_are_refused() {
    SavedKeys saved;
    std::vector<std::uint32_t> map = usualMap(3);
    std::array<std::uint32_t, lentCount> wanted{};
    wanted[2] = 'q';
    require(lendKeys(map, 3, wanted, saved), "lent");
    std::vector<std::uint32_t> words(savedSize(3));
    encodeSaved(saved, words);
    SavedKeys read;
    std::vector<std::uint32_t> changed = words;
    changed[0] = savedVersion - 1;
    require(!decodeSaved(changed, read), "another version");
    changed = words;
    changed[1] = 1;
    require(!decodeSaved(changed, read), "a width of one");
    changed[1] = 33;
    require(!decodeSaved(changed, read), "a width over the limit");
    changed = words;
    changed.pop_back();
    require(!decodeSaved(changed, read), "a short one");
    require(!decodeSaved({}, read), "none");

    std::vector<std::uint32_t> one(codeSpan);
    require(!lendKeys(one, 1, wanted, saved), "a map of one level cannot be used");
    std::vector<std::uint32_t> shorter(codeSpan * 2 - 1);
    require(!lendKeys(shorter, 2, wanted, saved), "nor a short map");
}

void require_the_width_is_kept() {
    SavedKeys saved;
    std::vector<std::uint32_t> wide = usualMap(5);
    std::array<std::uint32_t, lentCount> wanted{};
    wanted[3] = 'x';
    require(lendKeys(wide, 5, wanted, saved), "lent");
    std::vector<std::uint32_t> narrow = usualMap(2);
    wanted[3] = 'y';
    require(lendKeys(narrow, 2, wanted, saved) && saved.perCode == 5,
        "the width of the earlier capture is not lost when the server's shrinks");
}

struct FakeClock {
    Clock::time_point time{std::chrono::seconds(100)};
    // Whether nobody waits for the text any more; asked in every wait.
    std::function<bool()> over{};
    [[nodiscard]] Clock::time_point now() const {
        return time;
    }
    bool sleepUntil(Clock::time_point until) {
        time = std::max(time, until);
        return !over || !over();
    }
    void pause(Clock::duration duration) {
        time += duration;
    }
};

struct Event {
    char kind{};
    int value{};
    Clock::time_point time{};
};

// Records what a text does; a key press takes a millisecond. A part's events are b (the window is
// the one, and the part begins), m (the map), q (a question), a (the window is still the one), p (a
// press), r (the releases), s (a keysym) and y (all keysyms taken). A text of letters has one c
// (Caps Lock off) and, at its end, one k (Caps Lock back).
struct FakeKeys {
    FakeClock& clock;
    std::vector<Event> events{};
    bool answers = true;
    bool wayland = false;
    bool steam = false;
    int partsAllowed = 1 << 30;
    bool stays = true;
    int pressLimit = 1 << 30;
    int expected = 0;
    bool capsWorks = true;

    bool note(char kind, int value = 0) {
        events.push_back({kind, value, clock.time});
        return true;
    }
    bool beginPart() {
        note('b');
        return partsAllowed-- > 0;
    }
    bool capsOff() {
        note('c');
        return capsWorks;
    }
    void capsBack() {
        note('k');
    }
    bool aimed() {
        note('a');
        return stays;
    }
    [[nodiscard]] bool direct() const {
        return wayland;
    }
    [[nodiscard]] bool paced() const {
        return steam;
    }
    bool symbol(std::uint32_t value) {
        return note('s', static_cast<int>(value));
    }
    bool sync() {
        return note('y');
    }
    bool lend(const std::array<std::uint32_t, lentCount>& wanted) {
        int count = 0;
        for (const std::uint32_t symbol : wanted)
            count += symbol != 0;
        return note('m', count);
    }
    bool ping() {
        note('q', answers ? 1 : 0);
        return answers;
    }
    void expect(std::span<const std::uint8_t> codes) {
        expected = static_cast<int>(codes.size());
    }
    bool press(std::uint8_t code) {
        if (pressLimit-- <= 0)
            return false;
        note('p', code);
        clock.time += milliseconds(1);
        return true;
    }
    void awaitReleases(milliseconds) {
        note('r', expected);
    }
};

std::string kinds(const std::vector<Event>& events) {
    std::string text;
    for (const Event& event : events)
        text += event.kind;
    return text;
}

// The keys pressed in each part.
std::vector<int> part_sizes(const std::vector<Event>& events) {
    std::vector<int> sizes;
    int pressed = 0;
    for (const Event& event : events) {
        if (event.kind == 'p')
            ++pressed;
        if (event.kind == 'b' && pressed != 0)
            sizes.push_back(std::exchange(pressed, 0));
    }
    if (pressed != 0)
        sizes.push_back(pressed);
    return sizes;
}

std::size_t count_of(const std::vector<Event>& events, char kind) {
    return static_cast<std::size_t>(std::count_if(
        events.begin(), events.end(), [kind](const Event& event) { return event.kind == kind; }));
}

// The most keys that reach the window with no rest of burstRest between them.
std::size_t longest_run(const std::vector<Event>& events) {
    std::size_t longest = 0;
    std::size_t run = 0;
    Clock::time_point last{};
    for (const Event& event : events) {
        if (event.kind != 'p')
            continue;
        run = event.time - last >= burstRest ? 1 : run + 1;
        longest = std::max(longest, run);
        last = event.time;
    }
    return longest;
}

void require_the_order_of_a_text() {
    FakeClock clock;
    FakeKeys keys{clock};
    Typist<FakeClock> typist(clock);
    const auto began = clock.time;
    require(typist.letters(keys, std::u32string_view(U"ab")), "typed");
    require(kinds(keys.events) == "bcmqqapprqqk",
        "the part begins, Caps Lock off, the map, two questions, the window again, the presses, "
        "their releases, two questions, Caps Lock back");
    require(clock.time - began >= settleLeast, "a while for a program that looks a letter up late");
    keys.events.clear();
    std::u32string text;
    for (int index = 0; index < 40; ++index)
        text += static_cast<char32_t>(U'\u0400' + index);
    require(typist.letters(keys, text), "typed");
    const std::string part = "bcmqqa" + std::string(partLimit, 'p') + "rqq";
    require(kinds(keys.events) == part + "bmqqapppppppprqqk",
        "every part asks for the window again, and every map change is followed by two questions");
}

void require_a_window_that_does_not_answer() {
    FakeClock clock;
    FakeKeys keys{clock};
    keys.answers = false;
    Typist<FakeClock> typist(clock);
    const auto began = clock.time;
    require(typist.letters(keys, std::u32string_view(U"a")), "typed");
    require(kinds(keys.events) == "bcmqaprk", "one question, no more");
    require(clock.time - began >= silentWait + settleLeast, "and one short wait in its place");
    require(clock.time - began < silentWait + settleLeast + milliseconds(10), "and no other");
}

void require_the_window_and_the_way_stay() {
    FakeClock clock;
    FakeKeys keys{clock};
    Typist<FakeClock> typist(clock);
    const std::u32string text(100, U'x');
    keys.partsAllowed = 1;
    require(!typist.letters(keys, text), "another window at the second part");
    require(count_of(keys.events, 'p') == partLimit && count_of(keys.events, 'm') == 1,
        "nothing for the other window, not even a map");
    require(kinds(keys.events).ends_with("bk"), "and Caps Lock is put back");
    keys.events.clear();
    keys.partsAllowed = 1 << 30;
    keys.stays = false;
    require(
        !typist.letters(keys, std::u32string_view(U"ab")), "another window after the questions");
    require(kinds(keys.events) == "bcmqqak", "no press for it");
}

void require_a_wayland_program_gets_keysyms() {
    FakeClock clock;
    FakeKeys keys{clock};
    keys.wayland = true;
    Typist<FakeClock> typist(clock);
    require(typist.letters(keys, std::u32string_view(U"a€")), "typed");
    require(kinds(keys.events) == "bcssyk", "no map and no questions");
    require(keys.events[2].value == 'a' && keys.events[3].value == 0x010020ac, "the letters");
    keys.events.clear();
    require(typist.key(keys, backspaceCode, backspaceSym, 2), "pressed");
    require(kinds(keys.events) == "bssy" && keys.events[1].value == 0xff08, "backspace's keysym");
}

// The question for the window waits for Xwayland, which is busy with the keysyms: once per text.
// Whether the text is to end is still asked before every part.
void require_a_wayland_program_is_asked_once() {
    FakeClock clock;
    FakeKeys keys{clock};
    keys.wayland = true;
    Typist<FakeClock> typist(clock);
    const std::u32string text(100, U'x');
    keys.partsAllowed = 1;
    require(typist.letters(keys, text), "a second question is never asked");
    require(count_of(keys.events, 'b') == 1 && count_of(keys.events, 's') == 100, "one question");
    keys.events.clear();
    keys.partsAllowed = 1;
    require(typist.key(keys, backspaceCode, backspaceSym, 100), "nor for single keys");
    require(count_of(keys.events, 'b') == 1 && count_of(keys.events, 's') == 100, "one question");
    keys.events.clear();
    keys.partsAllowed = 0;
    require(!typist.letters(keys, text), "not the window");
    require(count_of(keys.events, 's') == 0, "nothing for it");
    keys.events.clear();
    keys.partsAllowed = 1 << 30;
    clock.over = [&keys] { return count_of(keys.events, 's') != 0; };
    require(!typist.letters(keys, text), "stopped");
    require(count_of(keys.events, 's') == partLimit, "after the part that was on its way");
}

void require_caps_lock_once_per_text() {
    for (const bool wayland : {false, true}) {
        FakeClock clock;
        FakeKeys keys{clock};
        keys.wayland = wayland;
        Typist<FakeClock> typist(clock);
        const std::u32string text(100, U'x');
        require(typist.letters(keys, text), "typed");
        require(count_of(keys.events, 'c') == 1 && count_of(keys.events, 'k') == 1,
            "off once and back once, however many parts");
        require(kinds(keys.events).starts_with("bc") && kinds(keys.events).ends_with("k"),
            "off before the first letter, back after the last");
        keys.events.clear();
        require(typist.key(keys, enterCode, returnSym, 1), "pressed");
        require(count_of(keys.events, 'c') == 0 && count_of(keys.events, 'k') == 0,
            "Caps Lock does not change what Enter does");
        keys.events.clear();
        keys.capsWorks = false;
        require(!typist.letters(keys, text), "no letter with Caps Lock still on");
        require(count_of(keys.events, 'p') == 0 && count_of(keys.events, 's') == 0 &&
                kinds(keys.events).ends_with("k"),
            "and it is put back");
    }
}

void require_a_key_taken_twice_waits() {
    FakeClock clock;
    FakeKeys keys{clock};
    Typist<FakeClock> typist(clock);
    require(typist.letters(keys, std::u32string_view(U"aab")), "typed");
    require(kinds(keys.events) == "bcmqqaprpprqqk",
        "the server has had the release before the same key goes again");
    std::vector<Clock::time_point> times;
    for (const Event& event : keys.events) {
        if (event.kind == 'p')
            times.push_back(event.time);
    }
    require(times.size() == 3 && times[1] - times[0] >= repeatGap + milliseconds(1),
        "the same key again only after a gap, or a program takes it for a repeat");
    require(times[2] - times[1] < repeatGap, "another key at once");
}

void require_the_pace() {
    FakeClock clock;
    FakeKeys keys{clock};
    keys.steam = true;
    Typist<FakeClock> typist(clock);
    const std::u32string text(200, U'x');
    require(typist.letters(keys, text), "typed");
    require(count_of(keys.events, 'p') == 200, "every letter is pressed");
    require(longest_run(keys.events) == burstLimit, "never more than 40 without a rest");
    require(part_sizes(keys.events) == std::vector<int>{32, 8, 32, 8, 32, 8, 32, 8, 32, 8},
        "and 40 at once each time");

    // After a rest nothing waits.
    keys.events.clear();
    clock.time += burstRest;
    const auto began = clock.time;
    require(typist.letters(keys, text.substr(0, 40)), "typed");
    require(keys.events.front().time == began, "at once");
    require(part_sizes(keys.events) == std::vector<int>{32, 8}, "a new run");
}

void require_other_windows_do_not_rest() {
    FakeClock clock;
    FakeKeys keys{clock};
    Typist<FakeClock> typist(clock);
    const std::u32string text(200, U'x');
    require(typist.letters(keys, text), "typed");
    require(part_sizes(keys.events) == std::vector<int>{32, 32, 32, 32, 32, 32, 8}, "whole parts");
    require(longest_run(keys.events) == 200, "and no rest");

    // Nor right after a full run into Steam's window.
    keys.steam = true;
    require(typist.letters(keys, text.substr(0, burstLimit)), "typed");
    keys.steam = false;
    keys.events.clear();
    const Clock::time_point began = clock.time;
    require(typist.letters(keys, text), "typed");
    require(keys.events.front().time == began, "another window's text does not wait");
}

void require_the_run_counts_across_texts() {
    FakeClock clock;
    FakeKeys keys{clock};
    keys.steam = true;
    Typist<FakeClock> typist(clock);
    const std::u32string part(30, U'x');
    require(typist.letters(keys, part), "typed");
    const Clock::time_point before = clock.time;
    keys.events.clear();
    clock.time += burstRest - milliseconds(1);
    require(typist.letters(keys, part), "typed");
    require(part_sizes(keys.events) == std::vector<int>{10, 20},
        "10 are left of the run when the rest was too short");
    require(keys.events.back().time - before >= 2 * burstRest - milliseconds(1),
        "and the others wait for theirs");
}

void require_a_stop_and_a_failure() {
    FakeClock clock;
    FakeKeys keys{clock};
    Typist<FakeClock> typist(clock);
    const std::u32string text(100, U'x');
    clock.over = [&keys] { return count_of(keys.events, 'r') != 0; };
    require(!typist.letters(keys, text), "stopped");
    require(count_of(keys.events, 'p') == partLimit, "after the part that was on its way");

    keys.events.clear();
    keys.steam = true;
    clock.time += burstRest;
    const auto began = clock.time;
    clock.over = [&clock, began] { return clock.time - began >= burstRest; };
    require(!typist.letters(keys, text), "stopped in the rest");
    require(count_of(keys.events, 'p') == burstLimit, "nothing is typed after it");

    keys.events.clear();
    keys.steam = false;
    keys.answers = false;
    clock.time += burstRest;
    const auto silent = clock.time;
    clock.over = [&clock, silent] { return clock.time - silent >= silentWait; };
    require(!typist.letters(keys, text), "stopped in the wait for a silent window");
    require(count_of(keys.events, 'p') == 0 && kinds(keys.events).ends_with("qk"), "no press");

    keys.events.clear();
    keys.answers = true;
    clock.over = [&keys] { return count_of(keys.events, 'q') != 0; };
    require(!typist.letters(keys, text), "stopped during the questions");
    require(count_of(keys.events, 'p') == 0, "no press");

    keys.events.clear();
    clock.over = {};
    keys.pressLimit = 3;
    require(!typist.letters(keys, std::u32string_view(U"abcdef")), "a press that failed ends it");
    require(kinds(keys.events).ends_with("pppk"), "and Caps Lock is put back");
}

void require_single_keys() {
    FakeClock clock;
    FakeKeys keys{clock};
    Typist<FakeClock> typist(clock);
    require(typist.key(keys, backspaceCode, backspaceSym, 3), "pressed");
    require(kinds(keys.events) == "bqqaprprprqq", "asked before and after, no map");
    require(std::all_of(keys.events.begin(), keys.events.end(),
                [](const Event& event) { return event.kind != 'p' || event.value == 22; }),
        "backspace");
    keys.events.clear();
    keys.answers = false;
    const auto silent = clock.time;
    require(typist.key(keys, enterCode, returnSym, 1), "pressed");
    require(clock.time - silent < settleLeast + milliseconds(10), "a silent window costs no wait");
    keys.answers = true;
    keys.events.clear();
    clock.over = [] { return true; };
    require(!typist.key(keys, enterCode, returnSym, 3), "stopped before the first");
    require(keys.events.empty(), "nothing pressed");
    clock.over = {};
    keys.steam = true;
    clock.time += burstRest;
    require(typist.key(keys, backspaceCode, backspaceSym, 100), "pressed");
    require(count_of(keys.events, 'p') == 100 && longest_run(keys.events) == burstLimit,
        "backspaces rest like letters");
}

// Xwayland takes a while for every keysym that KWin's map lacks, and answers nothing meanwhile: the
// step that waits for it may take that much longer.
void require_a_busy_xwayland_is_waited_for() {
    using std::chrono::seconds;
    const Clock::time_point now{seconds(100)};
    Backlog backlog;
    require(stepLimit >= seconds(15) && backlog.limit(now) == stepLimit, "room for a slow host");
    for (int index = 0; index < 100; ++index)
        backlog.sent(0x01000430, now);
    require(backlog.limit(now) >= stepLimit + seconds(20), "longer after a hundred letters");
    require(backlog.limit(now + seconds(60)) == stepLimit, "and not for ever");
    require(backlog.behind(now) && !backlog.behind(now + seconds(60)), "behind for as long");
    backlog.answered();
    require(!backlog.behind(now) && backlog.limit(now) == stepLimit, "an answer ends it");
    for (int index = 0; index < 4096; ++index)
        backlog.sent(0x01000430, now);
    require(backlog.limit(now) == stepLimit + backlogLimit, "no text is waited for longer");
    require(!backlog.behind(now + backlogLimit) && backlogLimit >= seconds(90),
        "nor behind longer, which is more than 300 letters took");
    Backlog usual;
    for (const std::uint32_t symbol : {std::uint32_t{'a'}, backspaceSym, returnSym})
        usual.sent(symbol, now);
    require(usual.limit(now) == stepLimit && !usual.behind(now),
        "the keys KWin's map has cost nothing");
    usual.sent(0xe9, now);
    require(usual.limit(now) > stepLimit, "an accented letter does");
}

void require_steam_is_known_by_its_class() {
    using namespace std::string_view_literals;
    require(steamClass("steamwebhelper\0steam\0"sv), "the client's pages");
    require(steamClass("steam\0Steam\0"sv), "its own windows");
    require(steamClass("steamwebhelper\0Chromium\0"sv), "also by the program's name");
    require(!steamClass("gtkfield\0Gtkfield\0"sv), "another program");
    require(!steamClass("steam_app_570\0steam_app_570\0"sv), "a game Steam started");
    require(!steamClass("steam"sv) && !steamClass({}), "no class");
}

void require_the_names_and_answers() {
    using namespace std::string_view_literals;
    require(displayName(":1\0\0\0"sv) == ":1" && displayName(":0") == ":0", "a display");
    require(displayName("").empty() && displayName("wayland-0").empty() &&
            displayName("\0:0"sv).empty(),
        "not one");
    const std::array<std::uint32_t, 5> answer{300, 7, 0x1000006, 0, 0};
    require(answersPing(answer, 300, 7, 0x1000006), "the answer");
    require(!answersPing(answer, 301, 7, 0x1000006), "another message");
    require(!answersPing(answer, 300, 8, 0x1000006), "an earlier question's");
    require(!answersPing(answer, 300, 7, 0x1000005), "another window's");
}

void require_only_our_releases_count() {
    Releases releases;
    require(releases.done(), "none to wait for");
    const std::array<std::uint8_t, 3> codes{10, 10, 11};
    releases.expect(codes);
    releases.saw(10);
    releases.saw(38); // a hand's
    releases.saw(1000);
    releases.saw(11);
    releases.saw(11);
    require(!releases.done(), "one of ours is still to come");
    releases.saw(10);
    require(releases.done(), "all have come");
}

void require_the_saved_keys_keep_all() {
    std::vector<std::uint32_t> map = usualMap(3);
    SavedKeys saved;
    std::array<std::uint32_t, lentCount> wanted{};
    wanted[46] = 'q';
    require(lendKeys(map, 3, wanted, saved), "lent");
    wanted[46] = 'w';
    require(lendKeys(map, 3, wanted, saved), "lent again");
    saved.locked = true;
    std::vector<std::uint32_t> words(savedSize(3));
    encodeSaved(saved, words);
    SavedKeys read;
    require(decodeSaved(words, read) && read.locked && read.perCode == 3 && read.lent[46] == 'w' &&
            read.earlier[46] == 'q' && read.usual[46] == saved.usual[46],
        "Caps Lock, the letter given, the one before it and the usual keys");
}

// The service may be killed after it noted a code's new letter and before the server's map had it.
void require_a_code_taken_again_comes_back() {
    std::vector<std::uint32_t> map = usualMap(2);
    SavedKeys saved;
    std::array<std::uint32_t, lentCount> wanted{};
    wanted[0] = 0x3b1;
    require(lendKeys(map, 2, wanted, saved), "lent");
    std::vector<std::uint32_t> unwritten = map;
    wanted[0] = 0x3b2;
    require(lendKeys(unwritten, 2, wanted, saved), "noted");
    require(returnKeys(map, 2, saved) && map == usualMap(2), "the code holds the earlier letter");
}

// A layout that the server put there meanwhile may have our letter on one level.
void require_only_our_letters_are_given_back() {
    std::vector<std::uint32_t> map = usualMap(2);
    SavedKeys saved;
    std::array<std::uint32_t, lentCount> wanted{};
    wanted[0] = 0x6c6;
    require(lendKeys(map, 2, wanted, saved), "lent");
    map[place(0, 2) + 1] = 0x6e6;
    require(!returnKeys(map, 2, saved) && map[place(0, 2) + 1] == 0x6e6, "left as it is");
}

void require_a_refused_text_leaves_nothing() {
    std::array<char32_t, 8> out{};
    std::size_t count = 0;
    const std::array<std::uint8_t, 7> bytes{'s', 'e', 'c', 'r', 'e', 't', 0xff};
    require(!decodeText(bytes, out, count) && count == 0, "refused");
    require(std::all_of(out.begin(), out.end(), [](char32_t letter) { return letter == 0; }),
        "and nothing of it stays");
}

} // namespace

int main() {
    require_requests_are_read();
    require_wrong_requests_are_refused();
    require_text_is_decoded();
    require_keysyms();
    require_the_lent_codes();
    require_the_ring();
    require_the_usual_map_comes_back();
    require_a_replaced_map_is_left_alone();
    require_wrong_saved_keys_are_refused();
    require_the_width_is_kept();
    require_the_order_of_a_text();
    require_a_window_that_does_not_answer();
    require_the_window_and_the_way_stay();
    require_a_wayland_program_gets_keysyms();
    require_a_wayland_program_is_asked_once();
    require_caps_lock_once_per_text();
    require_a_busy_xwayland_is_waited_for();
    require_a_key_taken_twice_waits();
    require_the_pace();
    require_other_windows_do_not_rest();
    require_the_run_counts_across_texts();
    require_a_stop_and_a_failure();
    require_single_keys();
    require_steam_is_known_by_its_class();
    require_the_names_and_answers();
    require_only_our_releases_count();
    require_the_saved_keys_keep_all();
    require_a_code_taken_again_comes_back();
    require_only_our_letters_are_given_back();
    require_a_refused_text_leaves_nothing();
    return 0;
}
