// SPDX-License-Identifier: GPL-2.0-or-later

/* The gamut map of a Display P3 frame onto sRGB (gamut_map.hpp). Its expected
 * numbers are a fixture computed from the published primaries and transfer
 * function in exact arithmetic (tests/tooling/gpu/generate_p3_to_srgb.py), not from the
 * header: the matrix, every case's codes, in both byte orders and with the
 * fourth byte kept. CoreGraphics' own conversion of the same colours is the
 * cross-check on this Mac: it must agree within one code. */

#include "gamut_map.hpp"
#include "require.hpp"

#import <CoreFoundation/CoreFoundation.h>
#import <CoreGraphics/CoreGraphics.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

using uml::gpu::gamut::DisplayP3ToSrgb8;
using uml::gpu::gamut::displayP3ToSrgb;
using uml::testing::require;

using Rgb = std::array<std::uint8_t, 3>;

struct Case {
    Rgb input {};
    Rgb expected {};
};

struct Fixture {
    std::array<std::array<double, 3>, 3> matrix {};
    std::vector<Case> cases;
};

Fixture readFixture(const char* path)
{
    std::ifstream file(path);
    require(file.is_open(), "the gamut fixture opens");
    Fixture fixture;
    std::size_t rows = 0;
    std::string line;
    while (std::getline(file, line)) {
        if (line.empty() || line[0] == '#')
            continue;
        std::istringstream text(line);
        if (line.rfind("matrix ", 0) == 0) {
            std::string word;
            std::size_t row = 0;
            text >> word >> row;
            require(row < 3 && row == rows, "the fixture's matrix rows come in order");
            for (std::size_t column = 0; column < 3; ++column) {
                std::string coefficient;
                require(static_cast<bool>(text >> coefficient), "a matrix row has three values");
                fixture.matrix[row][column] = std::strtod(coefficient.c_str(), nullptr);
            }
            ++rows;
            continue;
        }
        Case current;
        unsigned values[6] {};
        for (auto& value : values)
            require(static_cast<bool>(text >> value) && value < 256, "a case has six codes");
        for (std::size_t index = 0; index < 3; ++index) {
            current.input[index] = static_cast<std::uint8_t>(values[index]);
            current.expected[index] = static_cast<std::uint8_t>(values[3 + index]);
        }
        fixture.cases.push_back(current);
    }
    require(rows == 3, "the fixture has the matrix");
    require(fixture.cases.size() > 3000, "the fixture has its cases");
    return fixture;
}

void checkMatrix(const Fixture& fixture)
{
    for (std::size_t row = 0; row < 3; ++row) {
        double sum = 0.0;
        for (std::size_t column = 0; column < 3; ++column) {
            require(std::fabs(displayP3ToSrgb[row][column] - fixture.matrix[row][column]) < 1e-15,
                "the header's matrix is the one derived from the primaries");
            sum += displayP3ToSrgb[row][column];
        }
        require(std::fabs(sum - 1.0) < 1e-15, "a matrix row sums to the white");
    }
}

void checkMap(const Fixture& fixture)
{
    const auto& map = DisplayP3ToSrgb8::shared();
    for (const auto& item : fixture.cases) {
        const auto got = map.map(item.input[0], item.input[1], item.input[2]);
        if (got != item.expected) {
            std::fprintf(stderr, "P3 %u %u %u: got %u %u %u, expected %u %u %u\n", item.input[0],
                item.input[1], item.input[2], got[0], got[1], got[2], item.expected[0],
                item.expected[1], item.expected[2]);
            require(false, "a code differs from the derived table");
        }
    }
    /* The named colours of the plan's rows: a P3 colour outside sRGB loses
     * what sRGB cannot state, white and mid grey stay, and black is black. */
    require(map.map(0, 255, 0) == Rgb({0, 255, 0}), "P3 green clips to sRGB green");
    require(map.map(255, 0, 0) == Rgb({255, 0, 0}), "P3 red clips to sRGB red");
    require(map.map(255, 255, 255) == Rgb({255, 255, 255}), "white is white");
    require(map.map(128, 128, 128) == Rgb({128, 128, 128}), "mid grey is mid grey");
    require(map.map(0, 0, 0) == Rgb({0, 0, 0}), "black is black");
    for (unsigned grey = 0; grey < 256; ++grey) {
        const auto code = static_cast<std::uint8_t>(grey);
        require(map.map(code, code, code) == Rgb({code, code, code}), "a grey stays the same grey");
    }
}

void checkPixels(const Fixture& fixture)
{
    const auto& map = DisplayP3ToSrgb8::shared();
    /* Both byte orders, the fourth byte kept, repeated pixels (the repeat
     * shortcut) and a change right after one. */
    for (const bool redFirst : {false, true}) {
        std::vector<std::uint8_t> pixels;
        std::vector<std::uint8_t> expected;
        std::uint8_t tag = 1;
        for (const auto& item : fixture.cases) {
            for (int repeat = 0; repeat < 2; ++repeat) {
                const auto& in = item.input;
                const auto& out = item.expected;
                if (redFirst) {
                    pixels.insert(pixels.end(), {in[0], in[1], in[2], tag});
                    expected.insert(expected.end(), {out[0], out[1], out[2], tag});
                } else {
                    pixels.insert(pixels.end(), {in[2], in[1], in[0], tag});
                    expected.insert(expected.end(), {out[2], out[1], out[0], tag});
                }
                ++tag;
            }
        }
        map.mapPixels(pixels.data(), pixels.size() / 4, redFirst);
        require(pixels == expected, "a converted row is the table, in either byte order");
    }
}

[[nodiscard]] CGColorSpaceRef namedSpace(CFStringRef name)
{
    CGColorSpaceRef space = CGColorSpaceCreateWithName(name);
    require(space != nullptr, "the colour space exists");
    return space;
}

/* CoreGraphics' own P3-to-sRGB conversion of one column of colours: a Display
 * P3 image drawn into an sRGB bitmap. */
std::vector<Rgb> coreGraphicsConversion(const std::vector<Rgb>& colours)
{
    const std::size_t count = colours.size();
    std::vector<std::uint8_t> source(count * 4, 0xFF);
    for (std::size_t index = 0; index < count; ++index) {
        source[index * 4 + 0] = colours[index][0];
        source[index * 4 + 1] = colours[index][1];
        source[index * 4 + 2] = colours[index][2];
    }
    CGColorSpaceRef p3 = namedSpace(kCGColorSpaceDisplayP3);
    CGColorSpaceRef srgb = namedSpace(kCGColorSpaceSRGB);
    CGDataProviderRef provider = CGDataProviderCreateWithData(
        nullptr, source.data(), source.size(), nullptr);
    CGImageRef image = CGImageCreate(count, 1, 8, 32, count * 4, p3,
        static_cast<CGBitmapInfo>(kCGImageAlphaNoneSkipLast), provider, nullptr, false,
        kCGRenderingIntentRelativeColorimetric);
    require(image != nullptr, "the Display P3 image is made");
    std::vector<std::uint8_t> target(count * 4, 0);
    CGContextRef context = CGBitmapContextCreate(target.data(), count, 1, 8, count * 4, srgb,
        static_cast<CGBitmapInfo>(kCGImageAlphaNoneSkipLast));
    require(context != nullptr, "the sRGB bitmap is made");
    CGContextSetInterpolationQuality(context, kCGInterpolationNone);
    CGContextSetRenderingIntent(context, kCGRenderingIntentRelativeColorimetric);
    CGContextDrawImage(context, CGRectMake(0, 0, count, 1), image);
    std::vector<Rgb> result(count);
    for (std::size_t index = 0; index < count; ++index) {
        result[index] = {
            target[index * 4 + 0], target[index * 4 + 1], target[index * 4 + 2]};
    }
    CGContextRelease(context);
    CGImageRelease(image);
    CGDataProviderRelease(provider);
    CGColorSpaceRelease(srgb);
    CGColorSpaceRelease(p3);
    return result;
}

void checkAgainstCoreGraphics(const Fixture& fixture)
{
    const auto& map = DisplayP3ToSrgb8::shared();
    std::vector<Rgb> colours;
    for (const auto& item : fixture.cases)
        colours.push_back(item.input);
    const auto system = coreGraphicsConversion(colours);
    int worst = 0;
    std::size_t differing = 0;
    for (std::size_t index = 0; index < colours.size(); ++index) {
        const auto ours = map.map(colours[index][0], colours[index][1], colours[index][2]);
        bool differs = false;
        for (std::size_t channel = 0; channel < 3; ++channel) {
            const int gap = std::abs(static_cast<int>(ours[channel]) - system[index][channel]);
            worst = std::max(worst, gap);
            differs = differs || gap != 0;
        }
        differing += differs ? 1 : 0;
    }
    std::printf("gamut map against CoreGraphics: %zu colours, %zu differ, worst gap %d\n",
        colours.size(), differing, worst);
    require(worst <= 1, "CoreGraphics' conversion of the same colours is within one code");
}

} // namespace

int main(int argc, char** argv)
{
    require(argc == 2, "usage: gamut_map_tests <p3-to-srgb.txt>");
    @autoreleasepool {
        const auto fixture = readFixture(argv[1]);
        checkMatrix(fixture);
        checkMap(fixture);
        checkPixels(fixture);
        checkAgainstCoreGraphics(fixture);
    }
    return 0;
}
