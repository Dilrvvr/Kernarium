// SPDX-License-Identifier: GPL-2.0-or-later

#include "playback_output_cycle.hpp"
#include "require.hpp"

#include <cstdint>

namespace {

using uml::audio::OutputCycle;
using uml::audio::OutputCycles;
using uml::audio::PlaybackParameters;
using uml::testing::require;

// A stereo 16-bit stream at 48 kHz of `periods` periods of `frames` frames.
constexpr PlaybackParameters stream(std::uint32_t frames, std::uint32_t periods)
{
    return {
        .bufferBytes = frames * periods * 4U,
        .periodBytes = frames * 4U,
        .sampleRate = 48000,
        .channels = 2,
        .bytesPerSample = 2,
    };
}

// A low-latency guest buffer gets a cycle of a quarter of it, so the output
// never holds more of the guest's buffer than the guest has left to refill.
void cycleIsAQuarterOfTheGuestBuffer()
{
    require(OutputCycle::frames(stream(240, 4)) == 240,
        "four 5 ms periods give a 5 ms cycle");
    require(OutputCycle::frames(stream(240, 2)) == 120,
        "two 5 ms periods give a 2.5 ms cycle");
    require(OutputCycle::frames(stream(480, 2)) == 240,
        "two 10 ms periods give a 5 ms cycle");
    require(OutputCycle::seconds(stream(240, 4)) == 240.0 / 48000.0,
        "the cycle in seconds is its frames at the stream's rate");
}

// A large buffer does not lengthen the cycle past the usual output default,
// and a tiny one does not shorten it past what an output can serve.
void cycleIsBounded()
{
    require(OutputCycle::frames(stream(1024, 4)) == OutputCycle::maximumFrames,
        "an 85 ms buffer keeps the 512-frame cycle");
    require(OutputCycle::frames(stream(8192, 128)) == OutputCycle::maximumFrames,
        "the largest buffer keeps the 512-frame cycle");
    require(OutputCycle::frames(stream(64, 2)) == OutputCycle::minimumFrames,
        "a 128-frame buffer still gets a 64-frame cycle");
    require(OutputCycle::frames(stream(16, 2)) == OutputCycle::minimumFrames,
        "no cycle is shorter than 64 frames");
}

// Parameters the device would refuse do not divide by zero.
void degenerateParametersAreHarmless()
{
    PlaybackParameters none {};
    require(OutputCycle::frames(none) == OutputCycle::maximumFrames,
        "a stream without frames asks for the default cycle");
    require(OutputCycle::seconds(none) == 0.0,
        "a stream without a rate asks for nothing");
}

// The output device keeps one cycle for the process: with two outputs it is the
// shortest either asks, so that a stream with a deep buffer never lengthens
// the cycle of one that needs a short one, and an output that asks nothing
// does not count.
void theProcessRunsAtTheShortestCycleAsked()
{
    OutputCycles cycles;
    require(cycles.shortest() == 0.0, "nothing asked, nothing set");
    const double deep = OutputCycle::seconds(stream(1920, 4));
    const double quick = OutputCycle::seconds(stream(240, 4));
    cycles.ask(1, deep);
    require(cycles.shortest() == deep, "a lone deep stream runs at its cycle");
    cycles.ask(0, quick);
    require(cycles.shortest() == quick,
        "the stream that needs the short cycle gets it");
    cycles.ask(1, quick / 2.0);
    require(cycles.shortest() == quick / 2.0, "either stream may be the shorter");
    cycles.ask(1, 0.0);
    require(cycles.shortest() == quick, "an output that ends asks nothing");
    cycles.ask(0, 0.0);
    cycles.ask(1, deep);
    require(cycles.shortest() == deep,
        "the deep stream's cycle returns once the other has ended");
    cycles.ask(1, -1.0);
    require(cycles.shortest() == 0.0, "a negative ask is no ask");
}

// A request that ends leaves the device at a cycle some output no longer asks:
// the cycle of the outputs that remain is the one to set. With no output left
// the device keeps what it has.
void aWithdrawnRequestLetsTheSurvivorApply()
{
    OutputCycles cycles;
    const double deep = OutputCycle::seconds(stream(1920, 4));
    const double quick = OutputCycle::seconds(stream(240, 4));
    require(cycles.set(0, quick) == quick,
        "the first stream's cycle is set when it asks");
    cycles.applied(quick);
    require(cycles.set(1, deep) == 0.0,
        "a deeper stream leaves the device at the short cycle");
    require(cycles.set(0, 0.0) == deep,
        "the first stream's release lets the second's cycle apply");
    cycles.applied(deep);
    require(cycles.set(1, 0.0) == 0.0,
        "the last request that ends leaves the device where it is");
}

// A guest that recovers from an underrun releases its stream and starts it
// again without setting it up: the request its release withdrew is asked
// again, and sets the cycle the other stream's request had left.
void aStreamThatStartsAgainAsksAgain()
{
    OutputCycles cycles;
    const double deep = OutputCycle::seconds(stream(1920, 4));
    const double quick = OutputCycle::seconds(stream(240, 4));
    require(cycles.set(0, quick) == quick);
    cycles.applied(quick);
    require(cycles.set(1, deep) == 0.0);
    require(cycles.set(0, 0.0) == deep);
    cycles.applied(deep);
    require(cycles.set(0, quick) == quick,
        "the stream that starts again gets its short cycle back");
    cycles.applied(quick);
    require(cycles.set(0, quick) == 0.0,
        "an ask for the cycle the device runs at changes nothing");
}

// A write the device refused leaves it at the cycle it had: the output that
// asked is not told the device is where it asked, and asks again.
void aRefusedCycleIsAskedAgain()
{
    OutputCycles cycles;
    const double quick = OutputCycle::seconds(stream(240, 4));
    require(cycles.set(0, quick) == quick);
    // The device refused: nothing is recorded as applied.
    require(cycles.set(0, quick) == quick,
        "the cycle is asked for again until the device takes it");
    cycles.applied(quick);
    require(cycles.set(0, quick) == 0.0,
        "and not again once it has");
}

} // namespace

int main()
{
    cycleIsAQuarterOfTheGuestBuffer();
    cycleIsBounded();
    degenerateParametersAreHarmless();
    theProcessRunsAtTheShortestCycleAsked();
    aWithdrawnRequestLetsTheSurvivorApply();
    aStreamThatStartsAgainAsksAgain();
    aRefusedCycleIsAskedAgain();
    return 0;
}
