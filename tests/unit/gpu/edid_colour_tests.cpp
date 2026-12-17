// SPDX-License-Identifier: GPL-2.0-or-later

/* The EDID of a display with a wide-colour or HDR capability. A display with no
 * capability, and a driver that did not negotiate the colour extension, get
 * the EDID the device has always built, byte for byte, for every size, density
 * and rate of the fixture (captured before the extension existed). A
 * capability adds a Display P3 primaries block and a CTA-861 extension with
 * the colorimetry and HDR static metadata blocks it implies, with valid
 * checksums; an HDR capability needs a luminance code of 84 or more, and the
 * code follows from the display's headroom as floor(32 log2(H 203 / 50)). */

#include "colour_capability.hpp"
#include "colour_test_options.hpp"
#include "colour_test_support.hpp"
#include "edid_colour.hpp"
#include "edid_colour_reader.hpp"
#include "require.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace uml::gpu::testing {
namespace {

using ::uml::testing::require;

struct Row {
    std::uint32_t width {};
    std::uint32_t height {};
    std::uint32_t dotsPerInch {};
    std::uint32_t rate {};
    std::vector<std::uint8_t> bytes;
};

std::vector<Row> readFixture(const char* path)
{
    std::ifstream file(path);
    require(file.is_open(), "the EDID fixture opens");
    std::vector<Row> rows;
    std::string line;
    while (std::getline(file, line)) {
        if (line.empty() || line[0] == '#')
            continue;
        std::istringstream text(line);
        Row row;
        std::string hex;
        require(static_cast<bool>(
                    text >> row.width >> row.height >> row.dotsPerInch >>
                    row.rate >> hex),
            "a row is width, height, density, rate and the bytes");
        require(hex.size() == 2 * edid_colour::blockSize,
            "a row's EDID is one base block");
        for (std::size_t index = 0; index < hex.size(); index += 2) {
            row.bytes.push_back(static_cast<std::uint8_t>(
                std::stoul(hex.substr(index, 2), nullptr, 16)));
        }
        rows.push_back(std::move(row));
    }
    require(rows.size() >= 40, "the fixture has its rows");
    return rows;
}

bool sumsToZero(std::span<const std::uint8_t> block)
{
    unsigned sum = 0;
    for (const auto byte : block)
        sum += byte;
    return (sum & 0xffU) == 0;
}

/* GET_EDID of the device the row describes. */
std::vector<std::uint8_t> edidOf(
    const Row& row,
    const DisplayColourOptions& options,
    std::uint64_t negotiated,
    std::vector<std::string>* lines = nullptr,
    unsigned requests = 1)
{
    ColourRenderer renderer;
    renderer.displayWidth = row.width;
    renderer.displayHeight = row.height;
    renderer.grantedRate = row.rate;
    renderer.options = options;
    VirtioGpuDevice device {
        renderer, noGuestReads, noGuestMappings, row.dotsPerInch};
    device.featuresNegotiated(negotiated);
    protocol::GpuGetEdid request {};
    request.header.type = static_cast<std::uint32_t>(protocol::GpuCommand::getEdid);
    std::vector<std::uint8_t> bytes(sizeof(request));
    std::memcpy(bytes.data(), &request, sizeof(request));
    std::vector<std::uint8_t> reply;
    for (unsigned count = 0; count < requests; ++count)
        reply = device.process(bytes, false);
    require(responseOf(reply) == protocol::GpuResponse::okEdid,
        "GET_EDID answered with an EDID");
    protocol::GpuEdid information {};
    require(reply.size() == sizeof(information), "an EDID reply has its size");
    std::memcpy(&information, reply.data(), sizeof(information));
    require(information.size <= information.edid.size(), "the EDID fits");
    if (lines != nullptr)
        *lines = renderer.lines;
    return std::vector<std::uint8_t>(
        information.edid.begin(), information.edid.begin() + information.size);
}

constexpr std::uint64_t colourFeature = protocol::virtioGpuFeatureUmlColor;

DisplayColourOptions options(
    bool wide, bool hdr, std::uint8_t code, HdrTransfer transfer,
    bool lowHeadroom = false)
{
    return {.capability = {.wide = wide,
                .hdr = hdr,
                .luminanceCode = code,
                .transfer = transfer},
        .test = {.allowLowHeadroom = lowHeadroom}};
}

void todaysEdidIsUnchanged(const std::vector<Row>& rows)
{
    for (const auto& row : rows) {
        /* No capability: the default display, whatever was negotiated. */
        require(edidOf(row, {}, 0) == row.bytes,
            "the default display's EDID changed");
        require(edidOf(row, {}, colourFeature) == row.bytes,
            "the default display's EDID changed with the extension");
        require(edidOf(row, {}, colourFeature |
                    protocol::virtioGpuFeatureUmlScanout10Bit) == row.bytes,
            "the default display's EDID changed with the 10-bit feature");
        /* A capability states a CV and a transfer, but W and E are off. */
        require(edidOf(row, options(false, false, 138, HdrTransfer::pq),
                    colourFeature) == row.bytes,
            "a capability that is off changed the EDID");
        std::vector<std::string> lines;
        /* A capability the driver did not negotiate: today's EDID, and one
         * line however many times it asks. */
        require(edidOf(row, options(true, false, 0, HdrTransfer::both), 0,
                    &lines, 3) == row.bytes,
            "a wide display's EDID changed for a driver without the extension");
        require(lines.size() == 1, "the refused offer was not logged once");
        require(edidOf(row, options(true, true, 138, HdrTransfer::both), 0,
                    &lines, 2) == row.bytes,
            "an HDR display's EDID changed for a driver without the extension");
        require(lines.size() == 1, "the HDR offer was not logged once");
        /* HDR with too little headroom, and no test flag: today's EDID. */
        require(edidOf(row, options(true, true, 83, HdrTransfer::both),
                    colourFeature, &lines) == row.bytes,
            "headroom under 84 reached the EDID");
        require(lines.size() == 1, "the refusal was not logged");
    }
}

/* The builder alone, on the first row's base block. */
std::array<std::uint8_t, edid_colour::blockSize> baseBlock(const Row& row)
{
    std::array<std::uint8_t, edid_colour::blockSize> base {};
    std::copy(row.bytes.begin(), row.bytes.end(), base.begin());
    return base;
}

void requireBaseKept(
    const std::vector<std::uint8_t>& built,
    const std::array<std::uint8_t, edid_colour::blockSize>& base)
{
    require(built.size() == 2 * edid_colour::blockSize,
        "a colour EDID is the base block and one extension");
    for (std::size_t index = 0; index < edid_colour::blockSize; ++index) {
        /* The default colour space flag, the chromaticities, the extension
         * count and its checksum differ. */
        if (index == 24 || (index >= 25 && index <= 34) || index == 126 ||
            index == 127) {
            continue;
        }
        require(built[index] == base[index], "a colour EDID changed the base");
    }
    require(built[24] == (base[24] & ~0x04), "sRGB stayed the default colour space");
    require(built[126] == 1, "the base block counts one extension");
    require(sumsToZero(std::span(built).first(edid_colour::blockSize)),
        "the base block's checksum is wrong");
    require(sumsToZero(std::span(built).last(edid_colour::blockSize)),
        "the extension's checksum is wrong");
    require(built[edid_colour::blockSize] == 0x02 &&
            built[edid_colour::blockSize + 1] == 0x03,
        "the extension is a CTA-861 revision 3 block");
}

void displayP3AddsItsPrimariesAndColorimetry(const std::vector<Row>& rows)
{
    const auto base = baseBlock(rows.front());
    const auto built = edid_colour::build(base,
        options(true, false, 0, HdrTransfer::both).capability, true, false);
    require(built.outcome == edid_colour::Outcome::wide, "P3 was not built");
    requireBaseKept(built.bytes, base);
    /* x and y of red 0.680, 0.320, green 0.265, 0.690, blue 0.150, 0.060 and
     * the D65 white point 0.3127, 0.3290 as ten-bit fractions. */
    const std::array<std::uint8_t, 10> p3 {
        0x0f, 0x91, 0xae, 0x52, 0x43, 0xb0, 0x26, 0x0f, 0x50, 0x54};
    for (std::size_t index = 0; index < p3.size(); ++index) {
        require(built.bytes[25 + index] == p3[index],
            "a Display P3 chromaticity byte is wrong");
    }
    const auto extension = std::span(built.bytes).last(edid_colour::blockSize);
    /* One colorimetry block of an extended tag: ST 2113 RGB, which is Display
     * P3; nothing else, and no HDR block. */
    const std::array<std::uint8_t, 4> data {0xe3, 0x05, 0x00, 0x80};
    require(extension[2] == 4 + data.size(), "the data blocks end elsewhere");
    for (std::size_t index = 0; index < data.size(); ++index)
        require(extension[4 + index] == data[index], "a P3 block byte is wrong");
    const auto parsed = readExtension(extension);
    require(parsed.st2113Rgb && !parsed.bt2020Rgb && !parsed.bt2020Ycc &&
            !parsed.bt2020Cycc && !parsed.ictcp && !parsed.hasHdrBlock &&
            !parsed.pq && !parsed.hlg,
        "a P3 display lists more than P3");
}

void hdrAddsItsBlocksForEveryTransfer(const std::vector<Row>& rows)
{
    const auto base = baseBlock(rows.front());
    struct Case {
        HdrTransfer transfer;
        std::uint8_t flags;
        bool pq;
        bool hlg;
    };
    for (const auto& [transfer, flags, pq, hlg] :
        {Case {HdrTransfer::pq, 0x05, true, false},
            Case {HdrTransfer::hlg, 0x09, false, true},
            Case {HdrTransfer::both, 0x0d, true, true}}) {
        for (const std::uint8_t code : {std::uint8_t {84}, std::uint8_t {115},
                 std::uint8_t {138}, std::uint8_t {255}}) {
            const auto built = edid_colour::build(base,
                options(true, true, code, transfer).capability, true, false);
            require(built.outcome == edid_colour::Outcome::hdr,
                "HDR was not built");
            requireBaseKept(built.bytes, base);
            const std::array<std::uint8_t, 10> p3 {
                0x0f, 0x91, 0xae, 0x52, 0x43, 0xb0, 0x26, 0x0f, 0x50, 0x54};
            for (std::size_t index = 0; index < p3.size(); ++index) {
                require(built.bytes[25 + index] == p3[index],
                    "an HDR display's primaries are not Display P3");
            }
            const auto extension =
                std::span(built.bytes).last(edid_colour::blockSize);
            /* Colorimetry: BT.2020 RGB and YCC, then Display P3 and ICtCp;
             * then the HDR static metadata block: the EOTFs, type 1, the
             * desired maximum and frame-average codes and the minimum. */
            const std::array<std::uint8_t, 11> data {0xe3, 0x05, 0xc0, 0xc0,
                0xe6, 0x06, flags, 0x01, code, code, 64};
            require(extension[2] == 4 + data.size(),
                "the data blocks end elsewhere");
            for (std::size_t index = 0; index < data.size(); ++index) {
                require(extension[4 + index] == data[index],
                    "an HDR block byte is wrong");
            }
            const auto parsed = readExtension(extension);
            require(parsed.st2113Rgb && parsed.bt2020Rgb && parsed.bt2020Ycc &&
                    !parsed.bt2020Cycc && parsed.ictcp && parsed.hasHdrBlock,
                "the colour modes of an HDR display are wrong");
            require(parsed.pq == pq && parsed.hlg == hlg,
                "the HDR types of an HDR display are wrong");
            require(parsed.desiredMaximum == code &&
                    parsed.desiredAverage == code &&
                    parsed.desiredMinimum == 64,
                "the luminances of an HDR display are wrong");
        }
    }
}

void hdrImpliesWideAndNeedsHeadroom(const std::vector<Row>& rows)
{
    const auto base = baseBlock(rows.front());
    /* E alone is W as well. */
    const auto implied = edid_colour::build(base,
        options(false, true, 115, HdrTransfer::pq).capability, true, false);
    require(implied.outcome == edid_colour::Outcome::hdr &&
            implied.bytes.size() == 2 * edid_colour::blockSize,
        "HDR did not imply wide colour");

    /* CV 83 is the largest code under the least headroom HDR needs. */
    const auto capability = options(true, true, 83, HdrTransfer::both).capability;
    const auto refused = edid_colour::build(base, capability, true, false);
    require(refused.outcome == edid_colour::Outcome::refusedHeadroom &&
            std::equal(refused.bytes.begin(), refused.bytes.end(),
                base.begin(), base.end()),
        "CV 83 was not refused with today's EDID");
    /* The test fixture passes it; the product never sets the flag. */
    const auto fixture = edid_colour::build(base, capability, true, true);
    require(fixture.outcome == edid_colour::Outcome::hdr,
        "the low-headroom fixture was refused");
    const auto parsed = readExtension(
        std::span(fixture.bytes).last(edid_colour::blockSize));
    require(parsed.desiredMaximum == 83 && parsed.pq && parsed.hlg,
        "the low-headroom fixture does not state CV 83");
    /* Wide alone has no headroom to need. */
    require(edid_colour::build(base,
                options(true, false, 0, HdrTransfer::both).capability, true,
                false).outcome == edid_colour::Outcome::wide,
        "wide colour needed headroom");
    for (const std::uint8_t code : {std::uint8_t {0}, std::uint8_t {1},
             std::uint8_t {64}, std::uint8_t {83}}) {
        require(edid_colour::build(base,
                    options(true, true, code, HdrTransfer::both).capability,
                    true, false).outcome ==
                edid_colour::Outcome::refusedHeadroom,
            "a code under 84 passed");
    }
    for (const std::uint8_t code : {std::uint8_t {84}, std::uint8_t {85},
             std::uint8_t {115}, std::uint8_t {255}}) {
        require(edid_colour::build(base,
                    options(true, true, code, HdrTransfer::both).capability,
                    true, false).outcome == edid_colour::Outcome::hdr,
            "a code of 84 or more was refused");
    }
    /* Not negotiated, and nothing built. */
    require(edid_colour::build(base, capability, false, true).outcome ==
            edid_colour::Outcome::notNegotiated,
        "an unnegotiated EDID was built");
    require(edid_colour::build(base, {}, true, false).outcome ==
            edid_colour::Outcome::plain,
        "a display with no capability built colour blocks");
}

/* H, CV and L(CV), with the bytes the EDID states. */
void theHeadroomBecomesTheLuminanceCode(const std::vector<Row>& rows)
{
    const auto base = baseBlock(rows.front());
    struct Case {
        double headroom;
        std::uint8_t code;
        double nits;
        bool hdr;
    };
    /* H is the display's peak over an SDR white of 203 cd/m2. */
    for (const auto& [headroom, code, nits, hdr] : {
             Case {0.5, 32, 100.0, false},
             Case {1.0, 64, 200.0, false},
             Case {1.4, 80, 282.8427, false},
             Case {1.51, 83, 301.8329, false},
             Case {1.52, 84, 308.4422, true},
             Case {2.0, 96, 400.0, true},
             Case {3.0, 115, 603.6658, true},
             Case {1000.0 / 203.0, 138, 993.4862, true},
             Case {10.0, 170, 1986.9725, true},
             Case {1.0e6, 255, 12525.7224, true},
         }) {
        require(luminanceCodeForHeadroom(headroom) == code,
            "a headroom has another luminance code");
        const double stated = luminanceOfCode(code);
        require(stated > nits - 0.001 && stated < nits + 0.001,
            "a luminance code states another luminance");
        const auto built = edid_colour::build(base,
            options(true, true, luminanceCodeForHeadroom(headroom),
                HdrTransfer::both).capability, true, false);
        require((built.outcome == edid_colour::Outcome::hdr) == hdr,
            "the headroom's HDR decision is wrong");
        if (hdr) {
            const auto parsed = readExtension(
                std::span(built.bytes).last(edid_colour::blockSize));
            require(parsed.desiredMaximum == code,
                "the EDID does not state the headroom's code");
        }
    }
    require(luminanceCodeForHeadroom(0.0) == 0 &&
            luminanceCodeForHeadroom(-1.0) == 0,
        "a headroom that is not positive has no code");
}

/* A reader that trusted the extension's own lengths would read a block that
 * ends after the data collection does, or one that runs off the block. */
void theReaderRefusesAMalformedExtension(const std::vector<Row>& rows)
{
    const auto base = baseBlock(rows.front());
    const auto built = edid_colour::build(
        base, options(true, true, 115, HdrTransfer::both).capability, true,
        false);
    std::array<std::uint8_t, edid_colour::blockSize> extension {};
    std::copy_n(built.bytes.end() - edid_colour::blockSize,
        edid_colour::blockSize, extension.begin());
    require(readExtension(extension).wellFormed &&
            readExtension(extension).hasHdrBlock,
        "the reader refuses the extension the builder wrote");

    /* The collection ends inside the last data block. */
    auto shortCollection = extension;
    shortCollection[2] = static_cast<std::uint8_t>(shortCollection[2] - 1U);
    require(!readExtension(shortCollection).wellFormed &&
            !readExtension(shortCollection).hasHdrBlock,
        "a block that crosses the collection's end was read");

    /* A block that declares more than the extension has left. */
    auto runsOff = extension;
    runsOff[2] = 127;
    runsOff[120] = 0xff;
    require(!readExtension(runsOff).wellFormed,
        "a block that runs off the extension was read");

    /* Neither the end, the revision nor the size is taken on trust. */
    auto endBeyond = extension;
    endBeyond[2] = 128;
    require(!readExtension(endBeyond).wellFormed,
        "a collection that ends past the checksum was read");
    auto otherRevision = extension;
    otherRevision[1] = 2;
    require(!readExtension(otherRevision).wellFormed,
        "an extension of another revision was read");
    require(!readExtension(std::span(extension).first(127)).wellFormed,
        "a short extension was read");
    auto empty = extension;
    empty[2] = 0;
    require(readExtension(empty).wellFormed && !readExtension(empty).hasHdrBlock,
        "an extension with no data blocks was refused");
}

void deviceBuildsWhatTheBuilderBuilds(const std::vector<Row>& rows)
{
    /* The same bytes through the device, for every size of the fixture. */
    for (const auto& row : rows) {
        const auto base = baseBlock(row);
        for (const auto transfer :
            {HdrTransfer::pq, HdrTransfer::hlg, HdrTransfer::both}) {
            const auto capability = options(true, true, 115, transfer);
            const auto expected = edid_colour::build(
                base, capability.capability, true, false);
            require(edidOf(row, capability, colourFeature) == expected.bytes,
                "the device's colour EDID differs from the builder's");
        }
        const auto p3 = options(true, false, 0, HdrTransfer::both);
        require(edidOf(row, p3, colourFeature) ==
                edid_colour::build(base, p3.capability, true, false).bytes,
            "the device's P3 EDID differs from the builder's");
        const auto low = options(true, true, 83, HdrTransfer::both, true);
        require(edidOf(row, low, colourFeature) ==
                edid_colour::build(base, low.capability, true, true).bytes,
            "the device's low-headroom EDID differs from the builder's");
    }
}

/* What the test launcher's `--display-colour=` says. */
void theLauncherStatesTheDisplayColour()
{
    const auto srgb = parseDisplayColour("srgb");
    require(srgb && *srgb == DisplayColourOptions {}, "srgb is no capability");
    const auto p3 = parseDisplayColour("p3");
    require(p3 && p3->capability.wide && !p3->capability.hdr &&
            !p3->test.allowLowHeadroom,
        "p3 is wide colour alone");
    const auto both = parseDisplayColour("p3-hdr:115:both");
    require(both && both->capability.wide && both->capability.hdr &&
            both->capability.luminanceCode == 115 &&
            both->capability.transfer == HdrTransfer::both &&
            !both->test.allowLowHeadroom,
        "p3-hdr:115:both");
    const auto pq = parseDisplayColour("p3-hdr:138:pq");
    const auto hlg = parseDisplayColour("p3-hdr:255:hlg");
    require(pq && pq->capability.luminanceCode == 138 &&
            pq->capability.transfer == HdrTransfer::pq &&
            hlg && hlg->capability.luminanceCode == 255 &&
            hlg->capability.transfer == HdrTransfer::hlg,
        "p3-hdr with one transfer");
    /* The fixture the product's builder refuses on its own. */
    const auto low = parseDisplayColour("low-headroom");
    require(low && low->capability.hdr && low->capability.luminanceCode == 83 &&
            low->capability.transfer == HdrTransfer::both &&
            low->test.allowLowHeadroom,
        "low-headroom is CV 83 with the test flag");
    /* p3-hdr states its code, and the builder, not the parser, refuses 83
     * without the flag. */
    const auto stated = parseDisplayColour("p3-hdr:83:both");
    require(stated && !stated->test.allowLowHeadroom,
        "p3-hdr:83 carries no test flag");
    for (const char* text : {"", "p3-hdr", "p3-hdr:", "p3-hdr:115",
             "p3-hdr:115:", "p3-hdr:115:dolby", "p3-hdr:256:pq",
             "p3-hdr:-1:pq", "p3-hdr::pq", "p3-hdr:1x:pq", "p3-hdr:115:pq:x",
             "P3", "hdr", "p3 ", "srgb:1", "low-headroom:84"}) {
        require(!parseDisplayColour(text), text);
    }
}

/* The grant of wide colour to a run that asks (NativeDisplay::grantedWideColour
 * reads the three facts and this decides): an iPhone or an iPad whose own
 * screen shows Display P3, never the Simulator, never an iPad app on a Mac. */
/* What a frame description may state of a display is what its EDID lists:
 * every capability the builder takes, the EDID it makes read back by the
 * reader (which knows the block's layout and not the builder's constants),
 * and the colorimetry values and EOTFs it lists are exactly the ones
 * advertisesDescription accepts, over every DRM colorimetry and EOTF the
 * wire carries.
 * Mutants: a colorimetry advertised that no block lists; an EOTF accepted
 * for the other transfer; HDR accepted without the headroom the EDID
 * refused; the wide colorimetry accepted by a display that shows only
 * sRGB. */
void aDescriptionIsAdvertisedExactlyWhenTheEdidListsIt(const std::vector<Row>& rows)
{
    const auto base = baseBlock(rows.front());
    std::size_t combinations = 0;
    for (const bool wide : {false, true}) {
        for (const bool hdr : {false, true}) {
            for (const std::uint8_t code : {std::uint8_t {0}, std::uint8_t {83},
                     std::uint8_t {84}, std::uint8_t {115}}) {
                for (const auto transfer : {HdrTransfer::pq, HdrTransfer::hlg,
                         HdrTransfer::both}) {
                    for (const bool lowHeadroom : {false, true}) {
                        const auto capability =
                            options(wide, hdr, code, transfer).capability;
                        const auto built = edid_colour::build(
                            base, capability, true, lowHeadroom);
                        ExtensionReading listed;
                        if (built.bytes.size() == 2 * edid_colour::blockSize) {
                            listed = readExtension(std::span(built.bytes)
                                                       .last(edid_colour::blockSize));
                        }
                        for (std::uint32_t colorimetry = 0; colorimetry <= 15;
                             ++colorimetry) {
                            const bool expected = colorimetry == 0 ||
                                (colorimetry == 11 && listed.st2113Rgb) ||
                                (colorimetry == 9 && listed.bt2020Rgb) ||
                                (colorimetry == 10 && listed.bt2020Ycc);
                            require(edid_colour::advertisesDescription(
                                        capability, lowHeadroom, colorimetry, 0) ==
                                    expected,
                                "a colorimetry is advertised other than as the "
                                "EDID lists it");
                        }
                        for (std::uint8_t eotf = 0; eotf <= 7; ++eotf) {
                            const bool expected = eotf == 0 ||
                                (eotf == 2 && listed.pq) ||
                                (eotf == 3 && listed.hlg);
                            require(edid_colour::advertisesDescription(
                                        capability, lowHeadroom, 0, eotf) ==
                                    expected,
                                "an EOTF is advertised other than as the EDID "
                                "lists it");
                        }
                        ++combinations;
                    }
                }
            }
        }
    }
    require(combinations == 96, "a capability was not covered");
    /* The wire's own values: the DRM names the guest kernel writes. */
    require(edid_colour::drmColorimetryDciP3RgbD65 == 11 &&
            edid_colour::drmColorimetryBt2020Rgb == 9 &&
            edid_colour::drmColorimetryBt2020Ycc == 10 &&
            edid_colour::drmEotfPq == 2 && edid_colour::drmEotfHlg == 3,
        "a DRM value is not the kernel's");
}

void wideColourIsGrantedOnlyToADeviceWhoseScreenShowsDisplayP3()
{
    require(wideColourGranted(false, false, true), "a device with a P3 screen");
    require(!wideColourGranted(false, false, false), "a standard screen");
    require(!wideColourGranted(true, false, true), "the Simulator");
    require(!wideColourGranted(false, true, true), "an iPad app on a Mac or a Vision Pro");
    for (int facts = 0; facts < 8; ++facts) {
        const bool simulator = (facts & 1) != 0, macOrVision = (facts & 2) != 0,
                   p3 = (facts & 4) != 0;
        require(wideColourGranted(simulator, macOrVision, p3) ==
                    (!simulator && !macOrVision && p3),
            "the three facts");
    }
}

} // namespace
} // namespace uml::gpu::testing

int main(int argc, char** argv)
{
    try {
        if (argc != 2) {
            std::fprintf(stderr, "usage: %s <edid-base-blocks.txt>\n", argv[0]);
            return 2;
        }
        const auto rows = uml::gpu::testing::readFixture(argv[1]);
        uml::gpu::testing::todaysEdidIsUnchanged(rows);
        uml::gpu::testing::displayP3AddsItsPrimariesAndColorimetry(rows);
        uml::gpu::testing::hdrAddsItsBlocksForEveryTransfer(rows);
        uml::gpu::testing::hdrImpliesWideAndNeedsHeadroom(rows);
        uml::gpu::testing::theHeadroomBecomesTheLuminanceCode(rows);
        uml::gpu::testing::theReaderRefusesAMalformedExtension(rows);
        uml::gpu::testing::deviceBuildsWhatTheBuilderBuilds(rows);
        uml::gpu::testing::theLauncherStatesTheDisplayColour();
        uml::gpu::testing::aDescriptionIsAdvertisedExactlyWhenTheEdidListsIt(rows);
        uml::gpu::testing::wideColourIsGrantedOnlyToADeviceWhoseScreenShowsDisplayP3();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
    std::puts("gpu-edid-colour: ok");
    return 0;
}
