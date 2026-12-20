// SPDX-License-Identifier: GPL-2.0-or-later

// The block ring a real-time microphone thread fills and an ordinary thread empties, and the gate that makes a stop of
// the microphone final: both are headers, so nothing here needs an audio device.

#include "capture_block_ring.hpp"
#include "capture_delivery_gate.hpp"
#include "require.hpp"
#include "wait_until.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <thread>
#include <vector>

namespace {

using uml::audio::CaptureBlockRing;
using uml::audio::CaptureDeliveryGate;
using uml::testing::require;

// Allocations made by the thread that asks to be watched: the real-time side must make none.
thread_local bool watching = false;
std::atomic<std::size_t> allocations{0};

} // namespace

void* operator new(std::size_t size) {
    if (watching)
        allocations.fetch_add(1, std::memory_order_relaxed);
    if (void* const memory = std::malloc(size))
        return memory;
    throw std::bad_alloc();
}

void operator delete(void* memory) noexcept {
    std::free(memory);
}

void operator delete(void* memory, std::size_t) noexcept {
    std::free(memory);
}

namespace {

/* One block of `frames` frames in `channels` planes: sample f of channel c is `first` + f, and 100000 more for each
 * channel after the first, so that a sample says where it came from. */
struct Planes {
    Planes(std::uint32_t channels, std::size_t frames, float first)
        : data(channels, std::vector<float>(frames)) {
        for (std::uint32_t channel = 0; channel < channels; ++channel) {
            pointers.push_back(data[channel].data());
            for (std::size_t frame = 0; frame < frames; ++frame)
                data[channel][frame] =
                    first + static_cast<float>(frame) + static_cast<float>(channel) * 100000.0f;
        }
    }

    std::vector<std::vector<float>> data;
    std::vector<const float*> pointers;
};

struct Room {
    Room(std::uint32_t channels, std::size_t frames) : data(channels, std::vector<float>(frames)) {
        for (auto& plane : data)
            pointers.push_back(plane.data());
    }

    std::vector<std::vector<float>> data;
    std::vector<float*> pointers;
};

void blocksComeBackInOrderWithTheTimeOfTheFirst() {
    CaptureBlockRing ring(2, 64, 8, 32);
    const Planes first(2, 10, 0.0f);
    const Planes second(2, 7, 10.0f);
    require(ring.push(first.pointers.data(), 10, 111));
    require(ring.push(second.pointers.data(), 7, 222));
    require(ring.held() == 17);
    Room room(2, 32);
    std::uint64_t time = 0;
    require(ring.pop(room.pointers.data(), 32, time) == 17, "both blocks come out as one run");
    require(time == 111, "stamped with the first block's time");
    for (std::uint32_t channel = 0; channel < 2; ++channel)
        for (std::size_t frame = 0; frame < 17; ++frame)
            require(room.data[channel][frame] ==
                    static_cast<float>(frame) + static_cast<float>(channel) * 100000.0f,
                "samples in order, each channel in its plane");
    require(ring.held() == 0);
    require(ring.pop(room.pointers.data(), 32, time) == 0, "nothing is held now");
}

void popTakesWholeBlocksThatFitTheRoom() {
    CaptureBlockRing ring(1, 64, 8, 16);
    const Planes a(1, 10, 0.0f);
    const Planes b(1, 10, 10.0f);
    require(ring.push(a.pointers.data(), 10, 1));
    require(ring.push(b.pointers.data(), 10, 2));
    Room room(1, 16);
    std::uint64_t time = 0;
    require(
        ring.pop(room.pointers.data(), 16, time) == 10, "the second block would not fit the room");
    require(time == 1);
    require(ring.pop(room.pointers.data(), 16, time) == 10, "and it is the next run");
    require(time == 2);
    require(room.data[0][0] == 10.0f && room.data[0][9] == 19.0f);
}

/* A block larger than the room still comes out, alone, so a run cannot get stuck behind it. */
void aBlockLargerThanTheRoomComesOutAlone() {
    CaptureBlockRing ring(1, 64, 8, 16);
    const Planes a(1, 12, 0.0f);
    const Planes b(1, 3, 12.0f);
    require(ring.push(a.pointers.data(), 12, 1));
    require(ring.push(b.pointers.data(), 3, 2));
    Room room(1, 16);
    std::uint64_t time = 0;
    require(ring.pop(room.pointers.data(), 8, time) == 12,
        "the first block is taken though it exceeds the room");
    require(time == 1);
    require(ring.pop(room.pointers.data(), 8, time) == 3 && time == 2, "the next run follows");
}

void theRingWrapsAroundItsEnd() {
    CaptureBlockRing ring(2, 32, 4, 16);
    Room room(2, 16);
    float next = 0.0f;
    for (int round = 0; round < 40; ++round) {
        const Planes block(2, 11, next);
        require(ring.push(block.pointers.data(), 11, static_cast<std::uint64_t>(round + 1)));
        std::uint64_t time = 0;
        require(ring.pop(room.pointers.data(), 16, time) == 11);
        require(time == static_cast<std::uint64_t>(round + 1));
        for (std::size_t frame = 0; frame < 11; ++frame) {
            require(room.data[0][frame] == next + static_cast<float>(frame),
                "channel 0 across the end");
            require(room.data[1][frame] == next + static_cast<float>(frame) + 100000.0f,
                "channel 1 across the end");
        }
        next += 11.0f;
    }
}

void aBlockThatDoesNotFitIsDroppedWholeAndCounted() {
    CaptureBlockRing ring(1, 32, 4, 16);
    const Planes block(1, 16, 0.0f);
    require(ring.push(block.pointers.data(), 16, 1));
    require(ring.push(block.pointers.data(), 16, 2));
    require(!ring.push(block.pointers.data(), 16, 3), "no room for a third");
    require(ring.dropped() == 16);
    const Planes larger(1, 17, 0.0f);
    require(!ring.push(larger.pointers.data(), 17, 4), "larger than the maximum");
    require(ring.dropped() == 33);
    Room room(1, 16);
    std::uint64_t time = 0;
    require(ring.pop(room.pointers.data(), 16, time) == 16 && time == 1, "what was kept is intact");
    require(ring.pop(room.pointers.data(), 16, time) == 16 && time == 2);
    // The room is back, so the ring takes blocks again.
    require(ring.push(block.pointers.data(), 16, 5));
}

/* The first block pushed after a drop is marked, and a run never spans the mark: audio is missing before that block,
 * so its time and its count are not the continuation of the blocks before it. */
void theFirstBlockAfterADropIsMarkedAndStartsItsOwnRun() {
    CaptureBlockRing ring(1, 32, 8, 16);
    const Planes block(1, 16, 0.0f);
    Room room(1, 64);
    std::uint64_t time = 0;
    bool after = true;
    require(ring.push(block.pointers.data(), 16, 1));
    require(ring.push(block.pointers.data(), 16, 2));
    require(!ring.push(block.pointers.data(), 16, 3), "dropped: no room");
    require(ring.pop(room.pointers.data(), 16, time, &after) == 16 && time == 1 && !after,
        "what came before the drop is not marked");
    require(ring.push(block.pointers.data(), 16, 4), "the room is back");
    require(!ring.push(block.pointers.data(), 16, 5), "full again: this one is dropped too");
    require(ring.pop(room.pointers.data(), 64, time, &after) == 16 && time == 2 && !after,
        "the run before the mark ends at it");
    require(ring.pop(room.pointers.data(), 64, time, &after) == 16 && time == 4 && after,
        "the block after the drop begins a run of its own, marked");
    require(ring.push(block.pointers.data(), 16, 6));
    require(ring.pop(room.pointers.data(), 64, time, &after) == 16 && time == 6 && after,
        "the block after the second drop is marked too");
    require(ring.push(block.pointers.data(), 16, 7));
    require(ring.pop(room.pointers.data(), 64, time, &after) == 16 && time == 7 && !after,
        "and the mark is reported once");
}

/* A block that follows the drop joins the run of the blocks after it, not the blocks before the drop. */
void theBlocksAfterADropAreOneRun() {
    CaptureBlockRing ring(1, 64, 8, 16);
    const Planes block(1, 8, 0.0f);
    Room room(1, 64);
    std::uint64_t time = 0;
    bool after = false;
    require(ring.push(block.pointers.data(), 8, 1));
    const Planes larger(1, 17, 0.0f);
    require(!ring.push(larger.pointers.data(), 17, 2), "larger than the maximum: dropped");
    require(ring.push(block.pointers.data(), 8, 3));
    require(ring.push(block.pointers.data(), 8, 4));
    require(ring.pop(room.pointers.data(), 64, time, &after) == 8 && time == 1 && !after);
    require(ring.pop(room.pointers.data(), 64, time, &after) == 16 && time == 3 && after,
        "the two blocks after the drop come out together");
}

/* The maximum is the ring's own limit, not a side effect of a full ring: a block over it is refused with room to
 * spare, so that a pop with the least room can always take the oldest block. */
void aBlockLargerThanTheMaximumIsRefusedEvenWithRoom() {
    CaptureBlockRing ring(1, 64, 8, 16);
    const Planes larger(1, 17, 0.0f);
    require(!ring.push(larger.pointers.data(), 17, 1), "larger than the maximum");
    require(ring.dropped() == 17 && ring.held() == 0, "it is counted and nothing is kept");
    const Planes block(1, 16, 0.0f);
    require(ring.push(block.pointers.data(), 16, 2), "a block of the maximum is taken");
}

void theBlockDescriptorsBoundTheRingToo() {
    CaptureBlockRing ring(1, 1024, 4, 16);
    const Planes block(1, 1, 0.0f);
    for (int count = 0; count < 4; ++count)
        require(ring.push(block.pointers.data(), 1, 1));
    require(!ring.push(block.pointers.data(), 1, 1), "four blocks are what the descriptors hold");
}

/* The real-time side calls push() and held() only: neither allocates. */
void theProducerSideAllocatesNothing() {
    CaptureBlockRing ring(2, 4096, 64, 512);
    const Planes block(2, 480, 0.0f);
    Room room(2, 512);
    std::uint64_t time = 0;
    allocations.store(0);
    watching = true;
    for (int round = 0; round < 1000; ++round) {
        (void)ring.push(block.pointers.data(), 480, 1);
        (void)ring.held();
        watching = false;
        (void)ring.pop(room.pointers.data(), 512, time);
        watching = true;
    }
    watching = false;
    require(allocations.load() == 0, "push and held allocate nothing");
}

/* A producer thread and a consumer thread: every frame arrives, once, in order. */
void blocksCrossBetweenThreadsInOrder() {
    CaptureBlockRing ring(2, 2048, 128, 256);
    constexpr std::size_t total = 200000;
    std::atomic<bool> failed{false};
    std::thread producer([&] {
        std::size_t sent = 0;
        std::vector<float> left(256);
        std::vector<float> right(256);
        while (sent < total) {
            const std::size_t count = std::min<std::size_t>(total - sent, 1 + sent % 241);
            for (std::size_t frame = 0; frame < count; ++frame) {
                left[frame] = static_cast<float>(sent + frame);
                right[frame] = -static_cast<float>(sent + frame);
            }
            const float* planes[] = {left.data(), right.data()};
            if (ring.push(planes, count, sent + 1))
                sent += count;
            else
                std::this_thread::yield();
        }
    });
    Room room(2, 256);
    std::size_t received = 0;
    std::uint64_t time = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (received < total && std::chrono::steady_clock::now() < deadline) {
        const std::size_t frames = ring.pop(room.pointers.data(), 256, time);
        if (frames == 0) {
            std::this_thread::yield();
            continue;
        }
        if (time != received + 1)
            failed = true;
        for (std::size_t frame = 0; frame < frames; ++frame) {
            if (room.data[0][frame] != static_cast<float>(received + frame) ||
                room.data[1][frame] != -static_cast<float>(received + frame))
                failed = true;
        }
        received += frames;
    }
    producer.join();
    require(received == total && !failed, "the ring lost, repeated or reordered frames");
}

void aClosedGateDeliversNothingAndAnOpenOneDoes() {
    CaptureDeliveryGate gate;
    int delivered = 0;
    require(!gate.deliver([&] { ++delivered; }), "a gate that was never opened is closed");
    const auto version = gate.next();
    require(gate.open(version), "opens for the version of the start");
    require(gate.deliver([&] { ++delivered; }) && delivered == 1);
    const auto stopped = gate.next();
    require(stopped == version + 1, "a stop is a version of its own");
    require(
        !gate.deliver([&] { ++delivered; }) && delivered == 1, "nothing is delivered after a stop");
}

/* An open that was made for a start the transport thread has since stopped or restarted is refused: it cannot let a
 * microphone it began earlier deliver into a ring the stop released. */
void anOpenForAnEarlierVersionIsRefused() {
    CaptureDeliveryGate gate;
    const auto first = gate.next();
    (void)gate.next();
    require(!gate.open(first), "the microphone opened for a start that has been stopped");
    int delivered = 0;
    require(!gate.deliver([&] { ++delivered; }) && delivered == 0);
    const auto second = gate.version();
    require(gate.open(second));
    require(gate.open(second), "opening twice for one version is the same");
    require(gate.deliver([&] { ++delivered; }) && delivered == 1);
}

/* next() returns once a delivery under way has finished, and the deliveries after it find the gate closed. */
void aStopWaitsForTheDeliveryUnderWay() {
    CaptureDeliveryGate gate;
    require(gate.open(gate.next()));
    std::atomic<bool> inside{false};
    std::atomic<bool> release{false};
    std::atomic<bool> finished{false};
    std::thread deliverer([&] {
        (void)gate.deliver([&] {
            inside = true;
            while (!release.load())
                std::this_thread::yield();
            finished = true;
        });
    });
    require(uml::testing::waitUntil([&] { return inside.load(); }, std::chrono::seconds(10)),
        "a delivery is under way");
    std::atomic<bool> stopped{false};
    std::thread stopper([&] {
        (void)gate.next();
        stopped = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    require(!stopped.load(), "the stop waits for the delivery");
    release = true;
    stopper.join();
    deliverer.join();
    require(finished.load() && stopped.load());
}

/* Nothing is written once next() has returned, whatever the deliverer does. */
void nothingIsDeliveredAfterTheStopReturns() {
    for (int round = 0; round < 200; ++round) {
        CaptureDeliveryGate gate;
        require(gate.open(gate.next()));
        std::atomic<bool> stop{false};
        std::atomic<std::uint64_t> written{0};
        std::thread deliverer([&] {
            while (!stop.load(std::memory_order_acquire))
                (void)gate.deliver([&] { written.fetch_add(1, std::memory_order_relaxed); });
        });
        std::this_thread::sleep_for(std::chrono::microseconds(200));
        (void)gate.next();
        const auto at = written.load();
        std::this_thread::sleep_for(std::chrono::microseconds(300));
        require(written.load() == at, "a delivery reached the ring after the stop returned");
        stop = true;
        deliverer.join();
    }
}

} // namespace

int main() {
    blocksComeBackInOrderWithTheTimeOfTheFirst();
    popTakesWholeBlocksThatFitTheRoom();
    aBlockLargerThanTheRoomComesOutAlone();
    theRingWrapsAroundItsEnd();
    aBlockThatDoesNotFitIsDroppedWholeAndCounted();
    theFirstBlockAfterADropIsMarkedAndStartsItsOwnRun();
    theBlocksAfterADropAreOneRun();
    aBlockLargerThanTheMaximumIsRefusedEvenWithRoom();
    theBlockDescriptorsBoundTheRingToo();
    theProducerSideAllocatesNothing();
    blocksCrossBetweenThreadsInOrder();
    aClosedGateDeliversNothingAndAnOpenOneDoes();
    anOpenForAnEarlierVersionIsRefused();
    aStopWaitsForTheDeliveryUnderWay();
    nothingIsDeliveredAfterTheStopReturns();
    return EXIT_SUCCESS;
}
