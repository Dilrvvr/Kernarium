// SPDX-License-Identifier: GPL-2.0-or-later

// The runtime's side of the guest-frame capture (runtime API 66): what the
// entry refuses, how a display's result becomes the application's callback,
// that the callback runs exactly once and never on the calling thread, that
// the entry does not wait for what the source waits for, and that a capture
// nothing completes ends as a failure at its deadline.

#include "KernariumCapture.hpp"
#include "named_tests.hpp"
#include "require.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#include <dispatch/dispatch.h>

namespace {

using namespace kernarium::capture;
using uml::gpu::CaptureCompletion;
using uml::gpu::CaptureEncoding;
using uml::gpu::CaptureGeometry;
using uml::gpu::CapturePrimaries;
using uml::gpu::CaptureResult;
using uml::gpu::CaptureStatus;
using uml::gpu::CaptureTransfer;
using uml::testing::require;

using namespace std::chrono_literals;

constexpr auto longDeadline = 60s;
constexpr auto shortDeadline = 50ms;

/* What the application's callback saw: a copy of each delivery. */
struct Seen {
    dispatch_semaphore_t delivered = dispatch_semaphore_create(0);
    std::atomic<int> calls{};
    std::thread::id thread;
    kernarium_runtime_capture capture{};
    std::vector<std::uint8_t> png;
};

void record(void* context, const kernarium_runtime_capture* capture) {
    auto* seen = static_cast<Seen*>(context);
    seen->thread = std::this_thread::get_id();
    seen->capture = *capture;
    seen->png.clear();
    if (capture->png != nullptr)
        seen->png.assign(capture->png, capture->png + capture->png_size);
    seen->calls.fetch_add(1);
    dispatch_semaphore_signal(seen->delivered);
}

/* A short pause for a delivery that must not come. */
void settle() {
    dispatch_semaphore_t gone = dispatch_semaphore_create(0);
    dispatch_semaphore_wait(gone, dispatch_time(DISPATCH_TIME_NOW, 300 * NSEC_PER_MSEC));
}

void awaitDelivery(Seen& seen) {
    /* A delivery that never comes ends the case, not the run. */
    require(dispatch_semaphore_wait(
                seen.delivered, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) == 0);
}

/* The way the display completes: later, on another thread. */
Source answering(CaptureStatus status, CaptureEncoding encoding = {}) {
    return [status, encoding](CaptureGeometry geometry, CaptureCompletion done) {
        uml::gpu::completeCaptureLater(status, encoding, geometry, std::move(done));
    };
}

/* A deadline that a case fires itself, so that what came before it is known:
 * on a loaded host the system's timer can run before a capture's job does. */
struct HeldDeadline {
    std::chrono::milliseconds delay{};
    void* held{};
    void (*fire)(void*){};
};
HeldDeadline heldDeadline;

void holdDeadline(std::chrono::milliseconds delay, void* held, void (*fire)(void*)) noexcept {
    heldDeadline = {delay, held, fire};
}

int start(std::uint32_t geometry, Seen& seen, const Source& source,
    std::chrono::milliseconds deadline = std::chrono::duration_cast<std::chrono::milliseconds>(
        longDeadline)) {
    return begin(geometry, record, &seen, deadline, source);
}

void anEntryWithoutACallbackOrWithAnUnknownGeometryStartsNothing() {
    int started = 0;
    const Source source = [&started](CaptureGeometry, CaptureCompletion) { ++started; };
    Seen seen;
    require(begin(KERNARIUM_RUNTIME_CAPTURE_PRESENTED, nullptr, &seen, longDeadline, source) ==
        -EINVAL);
    require(begin(2U, record, &seen, longDeadline, source) == -EINVAL);
    require(begin(std::numeric_limits<std::uint32_t>::max(), record, &seen, longDeadline, source) ==
        -EINVAL);
    require(started == 0);
    settle();
    require(seen.calls == 0);
}

void theGeometryTheApplicationNamesIsTheOneTheSourceIsAsked() {
    std::vector<CaptureGeometry> asked;
    const Source source = [&asked](CaptureGeometry geometry, CaptureCompletion done) {
        asked.push_back(geometry);
        uml::gpu::completeCaptureLater(CaptureStatus::noFrame, {}, geometry, std::move(done));
    };
    Seen scanout;
    require(start(KERNARIUM_RUNTIME_CAPTURE_SCANOUT, scanout, source) == 0);
    awaitDelivery(scanout);
    Seen presented;
    require(start(KERNARIUM_RUNTIME_CAPTURE_PRESENTED, presented, source) == 0);
    awaitDelivery(presented);
    require(asked.size() == 2);
    require(asked[0] == CaptureGeometry::scanout);
    require(asked[1] == CaptureGeometry::presented);
    require(scanout.capture.geometry == KERNARIUM_RUNTIME_CAPTURE_SCANOUT);
    require(presented.capture.geometry == KERNARIUM_RUNTIME_CAPTURE_PRESENTED);
}

void aCapturedFrameReachesTheCallbackWithItsPictureAndItsEncoding() {
    const std::vector<std::uint8_t> picture{0x89, 'P', 'N', 'G', 1, 2, 3};
    CaptureEncoding encoding;
    encoding.primaries = CapturePrimaries::displayP3;
    const Source source = [&](CaptureGeometry geometry, CaptureCompletion done) {
        uml::gpu::runCaptureLater([=] {
            CaptureResult result;
            result.status = CaptureStatus::captured;
            result.png = picture;
            result.encoding = encoding;
            result.geometry = geometry;
            result.width = 1179;
            result.height = 2556;
            done(std::move(result));
        });
    };
    Seen seen;
    require(start(KERNARIUM_RUNTIME_CAPTURE_PRESENTED, seen, source) == 0);
    awaitDelivery(seen);
    require(seen.capture.struct_size == sizeof(kernarium_runtime_capture));
    require(seen.capture.status == KERNARIUM_RUNTIME_CAPTURE_OK);
    require(seen.capture.geometry == KERNARIUM_RUNTIME_CAPTURE_PRESENTED);
    require(seen.capture.primaries == KERNARIUM_RUNTIME_CAPTURE_PRIMARIES_DISPLAY_P3);
    require(seen.capture.transfer == KERNARIUM_RUNTIME_CAPTURE_TRANSFER_SRGB);
    require(seen.capture.bit_depth == 8U);
    require(seen.capture.width == 1179U && seen.capture.height == 2556U);
    require(seen.capture.png_size == picture.size());
    require(seen.png == picture);
}

void aRefusalCarriesNoPicture() {
    Seen seen;
    require(start(KERNARIUM_RUNTIME_CAPTURE_SCANOUT, seen, answering(CaptureStatus::noGuest)) == 0);
    awaitDelivery(seen);
    require(seen.capture.status == KERNARIUM_RUNTIME_CAPTURE_NO_GUEST);
    require(seen.capture.png == nullptr && seen.capture.png_size == 0);
    require(seen.capture.width == 0U && seen.capture.height == 0U);
}

void everyStatusHasItsOwnWordAndAnUnknownOneIsAFailure() {
    struct Row {
        CaptureStatus status;
        std::uint32_t word;
    };
    static constexpr std::array<Row, 8> rows{{
        {CaptureStatus::captured, KERNARIUM_RUNTIME_CAPTURE_OK},
        {CaptureStatus::noGuest, KERNARIUM_RUNTIME_CAPTURE_NO_GUEST},
        {CaptureStatus::noFrame, KERNARIUM_RUNTIME_CAPTURE_NO_FRAME},
        {CaptureStatus::notOnScreen, KERNARIUM_RUNTIME_CAPTURE_NOT_ON_SCREEN},
        {CaptureStatus::unsupportedEncoding, KERNARIUM_RUNTIME_CAPTURE_UNSUPPORTED_ENCODING},
        {CaptureStatus::busy, KERNARIUM_RUNTIME_CAPTURE_BUSY},
        {CaptureStatus::gpuHeld, KERNARIUM_RUNTIME_CAPTURE_GPU_HELD},
        {CaptureStatus::failed, KERNARIUM_RUNTIME_CAPTURE_FAILED},
    }};
    for (const auto& row : rows)
        require(statusCode(row.status) == row.word);
    require(statusCode(static_cast<CaptureStatus>(200)) == KERNARIUM_RUNTIME_CAPTURE_FAILED);
    require(statusCode(CaptureStatus::captured) != statusCode(CaptureStatus::failed));
}

void everyEncodingHasItsOwnWord() {
    require(primariesCode(CapturePrimaries::srgb) == KERNARIUM_RUNTIME_CAPTURE_PRIMARIES_SRGB);
    require(primariesCode(CapturePrimaries::displayP3) ==
        KERNARIUM_RUNTIME_CAPTURE_PRIMARIES_DISPLAY_P3);
    require(primariesCode(CapturePrimaries::bt2020) == KERNARIUM_RUNTIME_CAPTURE_PRIMARIES_BT2020);
    require(transferCode(CaptureTransfer::srgb) == KERNARIUM_RUNTIME_CAPTURE_TRANSFER_SRGB);
    require(transferCode(CaptureTransfer::pq) == KERNARIUM_RUNTIME_CAPTURE_TRANSFER_PQ);
    require(transferCode(CaptureTransfer::hlg) == KERNARIUM_RUNTIME_CAPTURE_TRANSFER_HLG);
    CaptureEncoding bt2100;
    bt2100.primaries = CapturePrimaries::bt2020;
    bt2100.transfer = CaptureTransfer::pq;
    bt2100.bitDepth = 10;
    Seen seen;
    require(start(KERNARIUM_RUNTIME_CAPTURE_SCANOUT, seen,
                answering(CaptureStatus::unsupportedEncoding, bt2100)) == 0);
    awaitDelivery(seen);
    require(seen.capture.status == KERNARIUM_RUNTIME_CAPTURE_UNSUPPORTED_ENCODING);
    require(seen.capture.primaries == KERNARIUM_RUNTIME_CAPTURE_PRIMARIES_BT2020);
    require(seen.capture.transfer == KERNARIUM_RUNTIME_CAPTURE_TRANSFER_PQ);
    require(seen.capture.bit_depth == 10U);
}

/* A source that completes inside its own call, the way a refusal does. The
 * entry hands the work to a runtime thread, so the application's callback is
 * never run inside the application's call, whatever the source does. */
void theCallbackNeverRunsOnTheCallingThread() {
    const Source source = [](CaptureGeometry geometry, CaptureCompletion done) {
        CaptureResult result;
        result.status = CaptureStatus::noFrame;
        result.geometry = geometry;
        done(std::move(result));
    };
    const auto caller = std::this_thread::get_id();
    for (int round = 0; round < 200; ++round) {
        Seen seen;
        require(start(KERNARIUM_RUNTIME_CAPTURE_SCANOUT, seen, source) == 0);
        awaitDelivery(seen);
        require(seen.thread != caller);
        require(seen.capture.status == KERNARIUM_RUNTIME_CAPTURE_NO_FRAME);
    }
}

/* The application may call the entry from its main thread. What the source
 * takes (the runtime's GPU lock, a frame copy) is held by another thread; the
 * entry returns while it is held, and the capture follows when that thread
 * lets go. */
void theEntryDoesNotWaitForWhatTheSourceWaitsFor() {
    std::mutex held;
    std::atomic<bool> released{};
    dispatch_semaphore_t locked = dispatch_semaphore_create(0);
    dispatch_semaphore_t letGo = dispatch_semaphore_create(0);
    std::thread holder([&] {
        std::lock_guard lock(held);
        dispatch_semaphore_signal(locked);
        /* The bound lets an entry that does wait come back, and fail. */
        dispatch_semaphore_wait(letGo, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC));
        released = true;
    });
    require(
        dispatch_semaphore_wait(locked, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) == 0);

    std::atomic<bool> releasedWhenTaken{};
    const Source source = [&](CaptureGeometry geometry, CaptureCompletion done) {
        std::lock_guard lock(held);
        releasedWhenTaken = released.load();
        CaptureResult result;
        result.status = CaptureStatus::noFrame;
        result.geometry = geometry;
        done(std::move(result));
    };
    Seen seen;
    require(start(KERNARIUM_RUNTIME_CAPTURE_PRESENTED, seen, source) == 0);
    require(!released);
    require(seen.calls == 0);
    dispatch_semaphore_signal(letGo);
    awaitDelivery(seen);
    holder.join();
    require(releasedWhenTaken);
    require(seen.capture.status == KERNARIUM_RUNTIME_CAPTURE_NO_FRAME);
}

void aSourceThatCompletesTwiceDeliversOnce() {
    const Source source = [](CaptureGeometry geometry, CaptureCompletion done) {
        uml::gpu::runCaptureLater([geometry, done] {
            CaptureResult first;
            first.status = CaptureStatus::noFrame;
            first.geometry = geometry;
            done(first);
            CaptureResult second;
            second.status = CaptureStatus::captured;
            second.geometry = geometry;
            done(second);
        });
    };
    Seen seen;
    require(start(KERNARIUM_RUNTIME_CAPTURE_SCANOUT, seen, source) == 0);
    awaitDelivery(seen);
    settle();
    require(seen.calls == 1);
    require(seen.capture.status == KERNARIUM_RUNTIME_CAPTURE_NO_FRAME);
}

void aCaptureNothingCompletesFailsAtItsDeadline() {
    /* The system's timer ends it, whether the source was reached or not. */
    Seen timed;
    require(start(
                KERNARIUM_RUNTIME_CAPTURE_PRESENTED, timed,
                [](CaptureGeometry, CaptureCompletion) {}, shortDeadline) == 0);
    awaitDelivery(timed);
    require(timed.capture.status == KERNARIUM_RUNTIME_CAPTURE_FAILED);
    require(timed.capture.geometry == KERNARIUM_RUNTIME_CAPTURE_PRESENTED);
    require(timed.capture.png == nullptr && timed.capture.png_size == 0);

    /* The completion that comes after the deadline is the second delivery. */
    CaptureCompletion held;
    dispatch_semaphore_t taken = dispatch_semaphore_create(0);
    const Source source = [&](CaptureGeometry, CaptureCompletion done) {
        held = std::move(done);
        dispatch_semaphore_signal(taken);
    };
    Seen seen;
    require(begin(KERNARIUM_RUNTIME_CAPTURE_PRESENTED, record, &seen, shortDeadline, source,
                holdDeadline) == 0);
    require(
        dispatch_semaphore_wait(taken, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) == 0);
    require(heldDeadline.delay == shortDeadline);
    heldDeadline.fire(heldDeadline.held);
    require(seen.calls == 1);
    require(seen.capture.status == KERNARIUM_RUNTIME_CAPTURE_FAILED);
    CaptureResult late;
    late.status = CaptureStatus::captured;
    late.geometry = CaptureGeometry::presented;
    held(late);
    require(seen.calls == 1);
    require(seen.capture.status == KERNARIUM_RUNTIME_CAPTURE_FAILED);
}

void aCompletionBeforeTheDeadlineIsNotFollowedByAFailure() {
    Seen seen;
    require(begin(KERNARIUM_RUNTIME_CAPTURE_SCANOUT, record, &seen, shortDeadline,
                answering(CaptureStatus::noFrame), holdDeadline) == 0);
    awaitDelivery(seen);
    /* The deadline, after the answer: still the one delivery. */
    heldDeadline.fire(heldDeadline.held);
    require(seen.calls == 1);
    require(seen.capture.status == KERNARIUM_RUNTIME_CAPTURE_NO_FRAME);
}

void aSourceThatThrowsFailsTheCaptureAndTheEntryStillAccepts() {
    const Source source = [](CaptureGeometry, CaptureCompletion) {
        throw std::runtime_error("source");
    };
    Seen seen;
    require(start(KERNARIUM_RUNTIME_CAPTURE_SCANOUT, seen, source) == 0);
    awaitDelivery(seen);
    require(seen.capture.status == KERNARIUM_RUNTIME_CAPTURE_FAILED);
    settle();
    require(seen.calls == 1);
}

/* A deadline that fires before the utility thread takes up the capture has
 * answered the application: the source is not asked for a capture nobody
 * waits for. */
void aQueuedCaptureTheDeadlineAlreadyAnsweredIsNotStarted() {
    Seen seen;
    std::atomic<int> asked{};
    const Source source = [&](CaptureGeometry, CaptureCompletion) { asked.fetch_add(1); };
    auto answered = std::make_shared<Request>(record, &seen, CaptureGeometry::scanout);
    Job late{answered, CaptureGeometry::scanout, source};
    answered->fail();
    require(seen.calls == 1);
    run(late);
    require(asked == 0);
    /* One nobody answered is started. */
    auto waiting = std::make_shared<Request>(record, &seen, CaptureGeometry::scanout);
    Job queued{waiting, CaptureGeometry::scanout, source};
    run(queued);
    require(asked == 1);
    require(!waiting->delivered());
}

} // namespace

int main() {
    static const std::array<uml::testing::NamedTest, 13> tests{{
        {"an-entry-without-a-callback-or-with-an-unknown-geometry-starts-nothing",
            anEntryWithoutACallbackOrWithAnUnknownGeometryStartsNothing},
        {"the-geometry-the-application-names-is-the-one-the-source-is-asked",
            theGeometryTheApplicationNamesIsTheOneTheSourceIsAsked},
        {"a-captured-frame-reaches-the-callback-with-its-picture-and-encoding",
            aCapturedFrameReachesTheCallbackWithItsPictureAndItsEncoding},
        {"a-refusal-carries-no-picture", aRefusalCarriesNoPicture},
        {"every-status-has-its-own-word-and-an-unknown-one-is-a-failure",
            everyStatusHasItsOwnWordAndAnUnknownOneIsAFailure},
        {"every-encoding-has-its-own-word", everyEncodingHasItsOwnWord},
        {"the-callback-never-runs-on-the-calling-thread", theCallbackNeverRunsOnTheCallingThread},
        {"the-entry-does-not-wait-for-what-the-source-waits-for",
            theEntryDoesNotWaitForWhatTheSourceWaitsFor},
        {"a-source-that-completes-twice-delivers-once", aSourceThatCompletesTwiceDeliversOnce},
        {"a-capture-nothing-completes-fails-at-its-deadline",
            aCaptureNothingCompletesFailsAtItsDeadline},
        {"a-completion-before-the-deadline-is-not-followed-by-a-failure",
            aCompletionBeforeTheDeadlineIsNotFollowedByAFailure},
        {"a-source-that-throws-fails-the-capture-and-the-entry-still-accepts",
            aSourceThatThrowsFailsTheCaptureAndTheEntryStillAccepts},
        {"a-queued-capture-the-deadline-already-answered-is-not-started",
            aQueuedCaptureTheDeadlineAlreadyAnsweredIsNotStarted},
    }};
    return uml::testing::runNamedTests(tests);
}
