// SPDX-License-Identifier: GPL-2.0-or-later

/* The 10-bit scanout's numbers on the CPU (ten_bit.hpp, gamut_map.hpp's
 * 10-bit input, scanout_framebuffer.hpp): the one rule that reduces a 10-bit
 * code to 8 bits, the words of the two private formats, and what a
 * framebuffer does with a frame of each, by the table the fixture states
 * (tests/tooling/gpu/generate_ten_bit.py derives it in exact arithmetic,
 * with no reference to the code under test). */

#include "gamut_map.hpp"
#include "protocol.hpp"
#include "scanout_framebuffer.hpp"
#include "ten_bit.hpp"
#include "require.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace {

using uml::gpu::FrameDepth;
using uml::gpu::FramebufferStorage;
using uml::gpu::ScanoutFramebuffer;
using uml::gpu::gamut::DisplayP3ToSrgb8;
using uml::gpu::protocol::GpuFormat;
using uml::testing::require;

namespace tenbit = uml::gpu::tenbit;
namespace protocol = uml::gpu::protocol;

constexpr auto formatA2 = static_cast<GpuFormat>(protocol::gpuFormatUmlR10G10B10A2);
constexpr auto formatX2 = static_cast<GpuFormat>(protocol::gpuFormatUmlR10G10B10X2);

struct Word {
    unsigned red {};
    unsigned green {};
    unsigned blue {};
    unsigned alpha {};
    std::uint32_t value {};
};

struct P3Case {
    std::array<unsigned, 3> input {};
    std::array<std::uint8_t, 3> expected {};
};

struct Fixture {
    std::array<std::uint8_t, 1024> round {};
    std::array<unsigned, 256> widen {};
    std::array<unsigned, 1024> sixteen{};
    std::vector<Word> words;
    std::vector<P3Case> p3;
};

Fixture readFixture(const char* path)
{
    std::ifstream file(path);
    require(file.is_open());
    Fixture fixture;
    std::size_t rounds = 0;
    std::size_t widens = 0;
    std::size_t sixteens = 0;
    std::string line;
    while (std::getline(file, line)) {
        if (line.empty() || line[0] == '#')
            continue;
        std::istringstream text(line);
        std::string kind;
        text >> kind;
        if (kind == "round") {
            unsigned code = 0;
            unsigned value = 0;
            require(static_cast<bool>(text >> code >> value) && code < 1024 && value < 256);
            fixture.round[code] = static_cast<std::uint8_t>(value);
            ++rounds;
        } else if (kind == "widen") {
            unsigned code = 0;
            unsigned value = 0;
            require(static_cast<bool>(text >> code >> value) && code < 256 && value < 1024);
            fixture.widen[code] = value;
            ++widens;
        } else if (kind == "sixteen") {
            unsigned code = 0;
            unsigned value = 0;
            require(static_cast<bool>(text >> code >> value) && code < 1024 && value < 65536);
            fixture.sixteen[code] = value;
            ++sixteens;
        } else if (kind == "word") {
            Word word;
            std::string hex;
            require(static_cast<bool>(text >> word.red >> word.green >> word.blue >> word.alpha >> hex));
            word.value = static_cast<std::uint32_t>(std::stoul(hex, nullptr, 16));
            fixture.words.push_back(word);
        } else if (kind == "p3") {
            P3Case item;
            unsigned out[3] {};
            require(static_cast<bool>(
                text >> item.input[0] >> item.input[1] >> item.input[2] >> out[0] >> out[1] >> out[2]));
            for (std::size_t i = 0; i < 3; ++i)
                item.expected[i] = static_cast<std::uint8_t>(out[i]);
            fixture.p3.push_back(item);
        } else {
            require(false);
        }
    }
    require(rounds == 1024 && widens == 256 && sixteens == 1024);
    require(fixture.words.size() >= 9 && fixture.p3.size() > 6000);
    return fixture;
}

void checkRule(const Fixture& fixture)
{
    for (std::uint32_t code = 0; code < 1024; ++code) {
        require(tenbit::toEight(code) == fixture.round[code]);
        require(tenbit::toEightByShifts(code) == fixture.round[code]);
    }
    for (std::uint32_t code = 0; code < 256; ++code) {
        require(tenbit::fromEight(static_cast<std::uint8_t>(code)) == fixture.widen[code]);
        /* An 8-bit code that turned 10-bit and is reduced again is the code
         * it started as. */
        require(tenbit::toEight(fixture.widen[code]) == code);
    }
    for (std::uint32_t code = 0; code < 1024; ++code) {
        require(tenbit::toSixteen(code) == fixture.sixteen[code]);
        /* The scaling is undone exactly, and no two codes share a 16-bit one. */
        require(tenbit::fromSixteen(tenbit::toSixteen(code)) == code);
        require(code == 0 || tenbit::toSixteen(code) > tenbit::toSixteen(code - 1));
    }
    require(tenbit::toSixteen(0) == 0 && tenbit::toSixteen(1023) == 65535);
    require(tenbit::toEight(0) == 0 && tenbit::toEight(1023) == 255);
    /* Every 8-bit code is the nearest to at least three 10-bit codes, and
     * the rule is monotonic. */
    std::array<unsigned, 256> uses {};
    for (std::uint32_t code = 0; code < 1024; ++code) {
        ++uses[tenbit::toEight(code)];
        require(code == 0 || tenbit::toEight(code) >= tenbit::toEight(code - 1));
    }
    for (const auto count : uses)
        require(count >= 3 && count <= 5);
}

void checkWords(const Fixture& fixture)
{
    for (const auto& word : fixture.words) {
        require(tenbit::pack(word.red, word.green, word.blue, word.alpha << 30U) == word.value);
        require(tenbit::red(word.value) == word.red);
        require(tenbit::green(word.value) == word.green);
        require(tenbit::blue(word.value) == word.blue);
    }
    require(tenbit::opaqueAlphaBits == 0xc0000000U);
}

void checkGamut(const Fixture& fixture)
{
    const auto& map = DisplayP3ToSrgb8::shared();
    for (const auto& item : fixture.p3) {
        const auto got = map.mapTen(item.input[0], item.input[1], item.input[2]);
        if (got != item.expected) {
            std::fprintf(stderr, "P3 %u %u %u: got %u %u %u expected %u %u %u\n", item.input[0],
                item.input[1], item.input[2], got[0], got[1], got[2], item.expected[0],
                item.expected[1], item.expected[2]);
            require(false);
        }
    }
    /* A grey is the same grey, rounded by the rule of ten_bit.hpp. */
    for (std::uint32_t grey = 0; grey < 1024; ++grey) {
        const auto code = tenbit::toEight(grey);
        require(map.mapTen(grey, grey, grey) == (std::array<std::uint8_t, 3> {code, code, code}));
    }
    /* Words to pixels: blue, green, red, opaque; a repeated pixel and a
     * change right after it; the top bits of a word are not colour. */
    std::vector<std::uint32_t> words;
    std::vector<std::uint8_t> expected;
    unsigned alpha = 0;
    for (const auto& item : fixture.p3) {
        for (int repeat = 0; repeat < 2; ++repeat) {
            words.push_back(tenbit::pack(
                item.input[0], item.input[1], item.input[2], (alpha++ & 3U) << 30U));
            expected.insert(expected.end(),
                {item.expected[2], item.expected[1], item.expected[0], 0xff});
        }
    }
    std::vector<std::uint8_t> pixels(words.size() * 4U);
    map.mapTenBitPixels(words.data(), pixels.data(), words.size());
    require(pixels == expected);
}

/* The rows of a source: four ramps (red, green, blue, grey) of `width`
 * pixels, 0 to 1023 and on, each pixel with its own alpha bits. */
std::vector<std::uint32_t> rampWords(std::uint32_t width, std::uint32_t& alphaSeed)
{
    std::vector<std::uint32_t> words;
    for (unsigned ramp = 0; ramp < 4; ++ramp) {
        for (std::uint32_t x = 0; x < width; ++x) {
            const std::uint32_t code = x % 1024;
            const std::uint32_t alpha = (alphaSeed++ & 3U) << 30U;
            switch (ramp) {
            case 0: words.push_back(tenbit::pack(code, 0, 0, alpha)); break;
            case 1: words.push_back(tenbit::pack(0, code, 0, alpha)); break;
            case 2: words.push_back(tenbit::pack(0, 0, code, alpha)); break;
            default: words.push_back(tenbit::pack(code, code, code, alpha)); break;
            }
        }
    }
    return words;
}

std::span<const std::uint8_t> bytesOf(const std::vector<std::uint32_t>& words)
{
    return {reinterpret_cast<const std::uint8_t*>(words.data()), words.size() * 4U};
}

std::vector<std::uint8_t> copyPixels(ScanoutFramebuffer& framebuffer)
{
    std::lock_guard lock(framebuffer);
    const auto pixels = framebuffer.pixels();
    return {pixels.begin(), pixels.end()};
}

std::uint32_t wordAt(const std::vector<std::uint8_t>& pixels, std::size_t index)
{
    std::uint32_t word = 0;
    std::memcpy(&word, pixels.data() + index * 4U, sizeof(word));
    return word;
}

/* An 8-bit framebuffer (the VNC display's, a staging image) rounds a 10-bit
 * frame once as it writes it, in either format. */
void checkEightBitFramebuffer(const Fixture& fixture)
{
    for (const auto format : {formatA2, formatX2}) {
        constexpr std::uint32_t width = 1024;
        std::uint32_t seed = 0;
        const auto words = rampWords(width, seed);
        ScanoutFramebuffer framebuffer(width, 4, FramebufferStorage::retained);
        const auto rectangle = framebuffer.update(
            bytesOf(words), width, 4, width * 4U, format, 0, 0, 0, 0, width, 4);
        require(rectangle.width == width && rectangle.height == 4);
        require(framebuffer.depth() == FrameDepth::eight);
        const auto pixels = copyPixels(framebuffer);
        require(pixels.size() == static_cast<std::size_t>(width) * 4U * 4U);
        for (std::size_t index = 0; index < words.size(); ++index) {
            const auto word = words[index];
            require(pixels[index * 4U] == fixture.round[tenbit::blue(word)]);
            require(pixels[index * 4U + 1U] == fixture.round[tenbit::green(word)]);
            require(pixels[index * 4U + 2U] == fixture.round[tenbit::red(word)]);
            require(pixels[index * 4U + 3U] == 0xff);
        }
    }
}

/* A rectangle of a larger source with a padded stride, written at an offset,
 * leaves the rest of the framebuffer alone. */
void checkEightBitRectangle(const Fixture& fixture)
{
    constexpr std::uint32_t sourceWidth = 37;
    constexpr std::uint32_t sourceHeight = 9;
    constexpr std::size_t stride = (sourceWidth + 5U) * 4U;
    std::vector<std::uint8_t> source(stride * sourceHeight, 0xa5);
    for (std::uint32_t y = 0; y < sourceHeight; ++y) {
        for (std::uint32_t x = 0; x < sourceWidth; ++x) {
            const auto word = tenbit::pack(
                (x * 29U + y * 7U) % 1024, (x * 13U + y * 101U) % 1024, (x * 3U + y) % 1024);
            std::memcpy(source.data() + y * stride + x * 4U, &word, sizeof(word));
        }
    }
    ScanoutFramebuffer framebuffer(20, 12, FramebufferStorage::retained);
    const auto rectangle = framebuffer.update(
        source, sourceWidth, sourceHeight, stride, formatA2, 3, 2, 5, 4, 11, 6);
    require(rectangle.x == 5 && rectangle.y == 4 && rectangle.width == 11 && rectangle.height == 6);
    const auto pixels = copyPixels(framebuffer);
    for (std::uint32_t y = 0; y < 12; ++y) {
        for (std::uint32_t x = 0; x < 20; ++x) {
            const bool inside = x >= 5 && x < 16 && y >= 4 && y < 10;
            const auto at = (static_cast<std::size_t>(y) * 20U + x) * 4U;
            if (!inside) {
                require(wordAt(pixels, at / 4U) == 0);
                continue;
            }
            std::uint32_t word = 0;
            std::memcpy(&word, source.data() + (y - 4U + 2U) * stride + (x - 5U + 3U) * 4U, 4);
            require(pixels[at] == fixture.round[tenbit::blue(word)]);
            require(pixels[at + 1U] == fixture.round[tenbit::green(word)]);
            require(pixels[at + 2U] == fixture.round[tenbit::red(word)]);
            require(pixels[at + 3U] == 0xff);
        }
    }
}

/* A Display P3 ten-bit frame in an 8-bit framebuffer is mapped once, from its
 * 10-bit codes, by the table of the fixture; not first rounded to 8 bits. */
void checkEightBitDisplayP3(const Fixture& fixture)
{
    const auto count = static_cast<std::uint32_t>(fixture.p3.size());
    std::vector<std::uint32_t> words;
    for (const auto& item : fixture.p3)
        words.push_back(tenbit::pack(item.input[0], item.input[1], item.input[2], 0));
    ScanoutFramebuffer framebuffer(count, 1, FramebufferStorage::retained);
    (void)framebuffer.update(
        bytesOf(words), count, 1, count * 4U, formatX2, 0, 0, 0, 0, count, 1, true);
    const auto pixels = copyPixels(framebuffer);
    unsigned differentFromRounding = 0;
    for (std::size_t index = 0; index < fixture.p3.size(); ++index) {
        const auto& item = fixture.p3[index];
        require(pixels[index * 4U] == item.expected[2]);
        require(pixels[index * 4U + 1U] == item.expected[1]);
        require(pixels[index * 4U + 2U] == item.expected[0]);
        require(pixels[index * 4U + 3U] == 0xff);
        if (item.expected[0] != fixture.round[item.input[0]])
            ++differentFromRounding;
    }
    /* The table is not the plain rounding with the map applied after it. */
    require(differentFromRounding > 1000);
}

/* A framebuffer that keeps ten bits keeps every one of them, and holds
 * exactly the bytes an 8-bit one does. */
void checkTenBitFramebuffer()
{
    for (const auto format : {formatA2, formatX2}) {
        constexpr std::uint32_t width = 1024;
        std::uint32_t seed = 1;
        const auto words = rampWords(width, seed);
        ScanoutFramebuffer framebuffer(
            width, 4, FramebufferStorage::lazy, true);
        ScanoutFramebuffer eightBit(width, 4);
        require(!framebuffer.hasStorage());
        (void)framebuffer.update(
            bytesOf(words), width, 4, width * 4U, format, 0, 0, 0, 0, width, 4);
        (void)eightBit.update(
            bytesOf(words), width, 4, width * 4U, format, 0, 0, 0, 0, width, 4);
        require(framebuffer.depth() == FrameDepth::ten);
        require(eightBit.depth() == FrameDepth::eight);
        require(framebuffer.rowBytes() == eightBit.rowBytes());
        const auto pixels = copyPixels(framebuffer);
        require(pixels.size() == copyPixels(eightBit).size());
        for (std::size_t index = 0; index < words.size(); ++index) {
            const auto stored = wordAt(pixels, index);
            /* The colour is the guest's, every one of its 1024 codes. */
            require((stored & 0x3fffffffU) == (words[index] & 0x3fffffffU));
            /* An A2 word is kept whole; an X2 word's alpha is made opaque. */
            require(stored == (format == formatA2 ? words[index] :
                                                   (words[index] | 0xc0000000U)));
        }
        /* A P3 frame is tagged by its caller, not mapped here. */
        ScanoutFramebuffer tagged(width, 4, FramebufferStorage::lazy, true);
        (void)tagged.update(
            bytesOf(words), width, 4, width * 4U, format, 0, 0, 0, 0, width, 4, true);
        require(tagged.depth() == FrameDepth::ten);
        require(wordAt(copyPixels(tagged), 5) == wordAt(pixels, 5));
    }
}

std::vector<std::uint8_t> eightBitImage(std::uint32_t width, std::uint32_t height)
{
    std::vector<std::uint8_t> image(static_cast<std::size_t>(width) * height * 4U);
    for (std::size_t index = 0; index < image.size(); ++index)
        image[index] = static_cast<std::uint8_t>((index * 37U + index / 5U) & 0xffU);
    return image;
}

/* The depth changes with the frame, and the image is never half of each: a
 * partial update in the other depth brings the rest of the image along as the
 * same colours, widened or rounded. */
void checkDepthChanges(const Fixture& fixture)
{
    constexpr std::uint32_t width = 16;
    constexpr std::uint32_t height = 8;
    const auto eight = eightBitImage(width, height);
    std::vector<std::uint32_t> tenWords(width * height);
    for (std::size_t index = 0; index < tenWords.size(); ++index) {
        tenWords[index] = tenbit::pack(
            (index * 41U) % 1024, (index * 97U + 3U) % 1024, (index * 7U + 900U) % 1024, 0);
    }
    ScanoutFramebuffer framebuffer(width, height, FramebufferStorage::lazy, true);
    /* An 8-bit frame first: the framebuffer is as an 8-bit one is. */
    (void)framebuffer.update(
        eight, width, height, width * 4U, GpuFormat::b8g8r8a8Unorm, 0, 0, 0, 0, width, height);
    require(framebuffer.depth() == FrameDepth::eight);
    require(copyPixels(framebuffer) == eight);

    /* A ten-bit rectangle over it: the image turns ten-bit, its old pixels
     * the codes they had, widened (alpha opaque), the rectangle's own raw. */
    constexpr std::uint32_t rx = 4, ry = 2, rw = 6, rh = 3;
    (void)framebuffer.update(bytesOf(tenWords), width, height, width * 4U, formatX2, rx, ry, rx, ry, rw, rh);
    require(framebuffer.depth() == FrameDepth::ten);
    auto pixels = copyPixels(framebuffer);
    for (std::uint32_t y = 0; y < height; ++y) {
        for (std::uint32_t x = 0; x < width; ++x) {
            const auto index = static_cast<std::size_t>(y) * width + x;
            const auto stored = wordAt(pixels, index);
            if (x >= rx && x < rx + rw && y >= ry && y < ry + rh) {
                require(stored == (tenWords[index] | 0xc0000000U));
            } else {
                const auto expected = tenbit::pack(
                    fixture.widen[eight[index * 4U + 2U]],
                    fixture.widen[eight[index * 4U + 1U]],
                    fixture.widen[eight[index * 4U]]);
                require(stored == expected);
            }
        }
    }

    /* An 8-bit rectangle over that: back to 8 bits, the old pixels rounded by
     * the rule, the rectangle's own converted. */
    std::vector<std::uint8_t> patch(static_cast<std::size_t>(width) * height * 4U, 0);
    for (std::size_t index = 0; index < patch.size(); ++index)
        patch[index] = static_cast<std::uint8_t>(index * 11U + 3U);
    constexpr std::uint32_t px = 1, py = 5, pw = 3, ph = 2;
    (void)framebuffer.update(
        patch, width, height, width * 4U, GpuFormat::b8g8r8a8Unorm, px, py, px, py, pw, ph);
    require(framebuffer.depth() == FrameDepth::eight);
    const auto before = pixels;
    pixels = copyPixels(framebuffer);
    for (std::uint32_t y = 0; y < height; ++y) {
        for (std::uint32_t x = 0; x < width; ++x) {
            const auto index = static_cast<std::size_t>(y) * width + x;
            if (x >= px && x < px + pw && y >= py && y < py + ph) {
                for (std::size_t byte = 0; byte < 4; ++byte)
                    require(pixels[index * 4U + byte] == patch[index * 4U + byte]);
                continue;
            }
            const auto word = wordAt(before, index);
            require(pixels[index * 4U] == fixture.round[tenbit::blue(word)]);
            require(pixels[index * 4U + 1U] == fixture.round[tenbit::green(word)]);
            require(pixels[index * 4U + 2U] == fixture.round[tenbit::red(word)]);
            require(pixels[index * 4U + 3U] == 0xff);
        }
    }

    /* A whole frame of the other depth has no old pixels to bring along. */
    (void)framebuffer.update(
        bytesOf(tenWords), width, height, width * 4U, formatA2, 0, 0, 0, 0, width, height);
    require(framebuffer.depth() == FrameDepth::ten);
    pixels = copyPixels(framebuffer);
    for (std::size_t index = 0; index < tenWords.size(); ++index)
        require(wordAt(pixels, index) == tenWords[index]);

    /* A clear and a resize leave no image of either depth. */
    framebuffer.clear();
    require(!framebuffer.hasStorage() && framebuffer.depth() == FrameDepth::eight);
    (void)framebuffer.update(
        bytesOf(tenWords), width, height, width * 4U, formatA2, 0, 0, 0, 0, width, height);
    require(framebuffer.depth() == FrameDepth::ten);
    framebuffer.resize(8, 8);
    require(!framebuffer.hasStorage() && framebuffer.depth() == FrameDepth::eight);
    /* The first update of a cleared framebuffer, partial, starts from black
     * in its own depth. */
    (void)framebuffer.update(bytesOf(tenWords), width, height, width * 4U, formatA2, 0, 0, 2, 2, 3, 3);
    require(framebuffer.depth() == FrameDepth::ten);
    pixels = copyPixels(framebuffer);
    require(wordAt(pixels, 0) == 0 && wordAt(pixels, 2 * 8 + 2) == tenWords[0]);
}

/* An 8-bit frame is what it always was: a framebuffer that keeps ten bits
 * writes the bytes of one that does not, in every 8-bit format. */
void checkEightBitFramesUnchanged()
{
    constexpr std::uint32_t width = 70;
    constexpr std::uint32_t height = 9;
    const auto source = eightBitImage(width, height);
    const std::array formats {
        GpuFormat::b8g8r8a8Unorm, GpuFormat::b8g8r8x8Unorm, GpuFormat::a8r8g8b8Unorm,
        GpuFormat::x8r8g8b8Unorm, GpuFormat::r8g8b8a8Unorm, GpuFormat::x8b8g8r8Unorm,
        GpuFormat::a8b8g8r8Unorm, GpuFormat::r8g8b8x8Unorm};
    for (const auto format : formats) {
        for (const bool p3 : {false, true}) {
            ScanoutFramebuffer keeping(width, height, FramebufferStorage::lazy, true);
            ScanoutFramebuffer plain(width, height);
            (void)keeping.update(source, width, height, width * 4U, format, 0, 0, 0, 0, width, height, p3);
            (void)plain.update(source, width, height, width * 4U, format, 0, 0, 0, 0, width, height, p3);
            require(keeping.depth() == FrameDepth::eight);
            require(copyPixels(keeping) == copyPixels(plain));
            /* And again, partially, over the image of the first. */
            (void)keeping.update(source, width, height, width * 4U, format, 5, 4, 9, 2, 20, 3, p3);
            (void)plain.update(source, width, height, width * 4U, format, 5, 4, 9, 2, 20, 3, p3);
            require(keeping.depth() == FrameDepth::eight);
            require(copyPixels(keeping) == copyPixels(plain));
        }
    }
}

void checkRefusals()
{
    ScanoutFramebuffer framebuffer(4, 4);
    std::vector<std::uint8_t> source(4 * 4 * 4);
    bool threw = false;
    try {
        (void)framebuffer.update(
            source, 4, 4, 16, static_cast<GpuFormat>(0x0f03), 0, 0, 0, 0, 4, 4);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    require(threw);
    threw = false;
    /* A short 10-bit source is refused as an 8-bit one is. */
    try {
        (void)framebuffer.update(
            std::span<const std::uint8_t>(source).first(40), 4, 4, 16, formatA2, 0, 0, 0, 0, 4, 4);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    require(threw);
}

} // namespace

/* Red and blue exchanged and nothing else, twice is the word itself, for every
 * code of each channel and every alpha. */
void checkRedAndBlueSwap() {
    for (std::uint32_t code = 0; code <= tenbit::maximumCode; ++code) {
        for (std::uint32_t alpha = 0; alpha < 4; ++alpha) {
            const std::uint32_t alphaBits = alpha << 30U;
            const auto word =
                tenbit::pack(code, (code * 7U) & 0x3ffU, (code * 13U + 5U) & 0x3ffU, alphaBits);
            const auto swapped = tenbit::swapRedAndBlue(word);
            require(tenbit::red(swapped) == tenbit::blue(word));
            require(tenbit::blue(swapped) == tenbit::red(word));
            require(tenbit::green(swapped) == tenbit::green(word));
            require((swapped & 0xc0000000U) == alphaBits);
            require(tenbit::swapRedAndBlue(swapped) == word);
        }
    }
}

int main(int argc, char** argv)
{
    require(argc == 2);
    const auto fixture = readFixture(argv[1]);
    checkRule(fixture);
    checkRedAndBlueSwap();
    checkWords(fixture);
    /* The table of the 10-bit codes is made by the first 10-bit colour that
     * is mapped, not by 8-bit frames in either gamut. */
    const auto& map = DisplayP3ToSrgb8::shared();
    require(!map.tenBitTableBuilt());
    checkEightBitFramesUnchanged();
    require(!map.tenBitTableBuilt());
    checkGamut(fixture);
    require(map.tenBitTableBuilt());
    checkEightBitFramebuffer(fixture);
    checkEightBitRectangle(fixture);
    checkEightBitDisplayP3(fixture);
    checkTenBitFramebuffer();
    checkDepthChanges(fixture);
    checkRefusals();
    std::puts("ten-bit: ok");
    return 0;
}
