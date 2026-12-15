// SPDX-License-Identifier: GPL-2.0-or-later

#import <CoreFoundation/CoreFoundation.h>

#include "ConsoleOutputRelay.hpp"
#include "../require/require.hpp"

#include <atomic>
#include <malloc/malloc.h>

namespace {

using guesthost::ConsoleOutputRelay;
using uml::testing::require;
constexpr NSUInteger cap = KERNARIUM_BOUNDED_CONSOLE_BATCH_LIMIT;

// Count submissions as well as calls: an empty drain per chunk would be
// invisible to the receiver but still leave unbounded main-queue work.
struct Harness final {
    std::atomic<NSUInteger> enqueued {};
    std::unique_ptr<ConsoleOutputRelay> relay;

    static std::shared_ptr<Harness> make()
    {
        auto harness = std::make_shared<Harness>();
        auto weak = std::weak_ptr(harness);
        harness->relay = std::make_unique<ConsoleOutputRelay>(^(dispatch_block_t drain) {
            if (auto owner = weak.lock()) {
                ++owner->enqueued;
                dispatch_async(dispatch_get_main_queue(), ^{
                    (void)owner; // The queue must not outlive its relay.
                    drain();
                });
            }
        });
        return harness;
    }

    void send(NSData* data) { relay->forward(data.bytes, data.length); }
};

bool await(dispatch_semaphore_t semaphore)
{
    return dispatch_semaphore_wait(semaphore,
        dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0;
}

bool onConsole(dispatch_block_t work)
{
    auto done = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        work();
        dispatch_semaphore_signal(done);
    });
    return await(done);
}

void serveMainUntil(dispatch_semaphore_t done)
{
    const auto deadline = dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC);
    while (dispatch_semaphore_wait(done, DISPATCH_TIME_NOW) != 0) {
        require(dispatch_time(DISPATCH_TIME_NOW, 0) < deadline, "main queue did not drain");
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, true);
    }
}

void mainBarrier()
{
    auto passed = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_main_queue(), ^{ dispatch_semaphore_signal(passed); });
    serveMainUntil(passed);
}

NSData* pattern(NSUInteger length)
{
    auto* result = [NSMutableData dataWithLength:length];
    auto* bytes = static_cast<unsigned char*>(result.mutableBytes);
    for (NSUInteger index = 0; index < length; ++index)
        bytes[index] = ((index >> 8) ^ index) & 255;
    return result;
}

void testFloodQueuesOneDrainKeepsPrefixCountsLossAndTapsEveryByte()
{
    auto host = Harness::make();
    NSData* sent = pattern(4 * cap + 17);
    NSMutableData* observed = [NSMutableData data];
    __block uint64_t seenEpoch = 0;
    auto* deliveries = [NSMutableArray<NSData*> array];
    __block uint64_t dropped = 0;
    host->relay->replace(nil, ^(const void* bytes, size_t length, uint64_t epoch) {
        require(!NSThread.isMainThread);
        [observed appendBytes:bytes length:length];
        seenEpoch = epoch;
    }, ^(NSData* data, uint64_t lost, uint64_t epoch) {
        require(NSThread.isMainThread);
        require(epoch == seenEpoch);
        [deliveries addObject:data];
        dropped = lost;
    });
    require(onConsole(^{
        const auto* bytes = static_cast<const char*>(sent.bytes);
        for (NSUInteger offset = 0; offset < sent.length; offset += 997)
            host->relay->forward(bytes + offset, std::min<NSUInteger>(997, sent.length - offset));
    }));
    require(host->enqueued.load() == 1U);
    require(deliveries.count == 0U);
    mainBarrier();
    require([observed isEqual:sent]);
    require([deliveries isEqual:(@[[sent subdataWithRange:NSMakeRange(0, cap)]])]);
    require(dropped == sent.length - cap);

    // Replay an ordinary boot's volume after overflowing the previous batch.
    NSData* ordinary = pattern(32199);
    require(onConsole(^{
        for (NSUInteger offset = 0; offset < ordinary.length; offset += 4096)
            host->relay->forward(static_cast<const char*>(ordinary.bytes) + offset,
                std::min<NSUInteger>(4096, ordinary.length - offset));
    }));
    mainBarrier();
    require(host->enqueued.load() == 2U);
    require(deliveries.count == 2U);
    require([deliveries.lastObject isEqual:ordinary]);
    require(dropped == 0U);
}

void testReplacementClearsPendingBoundedBytesButLegacyCallsSurviveSwitches()
{
    auto host = Harness::make();
    NSData* old = pattern(cap + 41);
    NSData* fresh = pattern(50);
    NSMutableArray<NSData*>* legacy = [NSMutableArray array];
    NSMutableArray<NSData*>* bounded = [NSMutableArray array];
    host->relay->replace(nil, nil, ^(NSData*, uint64_t, uint64_t) {
        uml::testing::fail("Retired bounded handler was called");
    });
    require(onConsole(^{ host->send(old); }));
    host->relay->replace(nil, nil, ^(NSData* data, uint64_t lost, uint64_t) {
        require(lost == 0U);
        [bounded addObject:data];
    });
    require(onConsole(^{ host->send(fresh); }));
    require(host->enqueued.load() == 1U);
    mainBarrier();
    require([bounded isEqual:(@[fresh])]);

    require(onConsole(^{ host->send(old); }));
    host->relay->replace(nil); // Clear bounded output with a drain pending.
    mainBarrier();
    require([bounded isEqual:(@[fresh])]);

    // Switch both directions without making the already queued legacy blocks
    // share a drain, change owner, or acquire the bounded byte limit.
    host->relay->replace(nil, nil, ^(NSData*, uint64_t, uint64_t) {
        uml::testing::fail("Bounded output survived switching to legacy");
    });
    require(onConsole(^{ host->send(fresh); }));
    host->relay->replace(^(NSData* data) { [legacy addObject:data]; });
    const auto submissions = host->enqueued.load();
    require(onConsole(^{ host->send(old); host->send(fresh); }));
    require(host->enqueued.load() - submissions == 2U, "legacy must submit once per chunk");
    host->relay->replace(nil, nil, ^(NSData* data, uint64_t, uint64_t) {
        [bounded addObject:data];
    });
    require(onConsole(^{ host->send(fresh); }));
    mainBarrier();
    require([legacy isEqual:(@[old, fresh])]);
    require([bounded isEqual:(@[fresh, fresh])]);

    host->relay->replace(^(NSData* data) { [legacy addObject:data]; });
    require(onConsole(^{ host->send(old); }));
    host->relay->replace(nil);
    mainBarrier();
    require([legacy isEqual:(@[old, fresh, old])]);
}

void testPendingBoundedDrainDoesNotKeepAClearedConsumerAlive()
{
    auto host = Harness::make();
    __weak NSObject* weakTarget;
    {
        NSObject* target = [NSObject new];
        weakTarget = target;
        host->relay->replace(nil, nil, ^(NSData*, uint64_t, uint64_t) {
            (void)target;
            uml::testing::fail("Cleared consumer was called");
        });
        require(onConsole(^{ host->send(pattern(61)); }));
    }
    require(weakTarget != nil);
    host->relay->replace(nil);
    require(weakTarget == nil);
    mainBarrier();
}

void testExplicitBoundaryBeforeADrainDiscardsItsBytesAndLoss()
{
    auto host = Harness::make();
    NSData* old = pattern(cap + 41);
    NSData* fresh = pattern(51);
    NSMutableArray<NSNumber*>* tapEpochs = [NSMutableArray array];
    NSMutableArray<NSNumber*>* drainEpochs = [NSMutableArray array];
    host->relay->replace(nil, ^(const void*, size_t, uint64_t epoch) {
        [tapEpochs addObject:@(epoch)];
    }, ^(NSData* data, uint64_t lost, uint64_t epoch) {
        require([data isEqual:fresh]);
        require(lost == 0U);
        [drainEpochs addObject:@(epoch)];
    });
    require(onConsole(^{ host->send(old); }));
    host->relay->markBoundary();
    require(onConsole(^{ host->send(fresh); }));
    require(host->enqueued.load() == 1U);
    mainBarrier();
    require(tapEpochs.count == 2U);
    require(![tapEpochs.firstObject isEqual:tapEpochs.lastObject]);
    require(drainEpochs.count == 1U);
    require([drainEpochs.firstObject isEqual:tapEpochs.lastObject]);
}

void testSmallBatchDoesNotRetainACapacitySizedAllocation()
{
    auto host = Harness::make();
    NSData* sent = pattern(1024);
    __block NSData* delivered = nil;
    host->relay->replace(nil, nil, ^(NSData* data, uint64_t, uint64_t) {
        delivered = data;
    });
    require(onConsole(^{ host->send(sent); }));
    mainBarrier();
    require([delivered isEqual:sent]);
    require(malloc_size(delivered.bytes) < cap, "small batch retained the full relay allocation");
}

void testRestartDrainsTheOldEpochBeforeTheNewOne()
{
    auto host = Harness::make();
    NSData* old = pattern(cap + 41);
    NSData* fresh = pattern(51);
    auto* taps = [NSMutableArray<NSNumber*> array];
    auto* received = [NSMutableArray<NSData*> array];
    auto* epochs = [NSMutableArray<NSNumber*> array];
    auto* loss = [NSMutableArray<NSNumber*> array];
    host->relay->replace(nil, ^(const void*, size_t, uint64_t epoch) {
        [taps addObject:@(epoch)];
    }, ^(NSData* data, uint64_t lost, uint64_t epoch) {
        [received addObject:data];
        [epochs addObject:@(epoch)];
        [loss addObject:@(lost)];
    });
    require(onConsole(^{
        host->send(old);
        host->relay->runtimeRestarted();
        host->send(fresh);
    }));
    require(host->enqueued.load() == 1U);
    mainBarrier();
    mainBarrier();
    require(taps.count == 2U && ![taps.firstObject isEqual:taps.lastObject]);
    require([received isEqual:(@[[old subdataWithRange:NSMakeRange(0, cap)], fresh])],
        "restart must deliver the old prefix before the new boot");
    require([epochs isEqual:taps], "restart delivery and tap epochs differ");
    require([loss isEqual:(@[@41, @0])], "restart must retain the old batch's loss");
}

void testClearingFromTheRestartTailCancelsTheNextBatch()
{
    auto host = Harness::make();
    auto weak = std::weak_ptr(host);
    NSData* tail = pattern(82);
    __block unsigned calls = 0;
    host->relay->replace(nil, nil, ^(NSData* data, uint64_t, uint64_t) {
        ++calls;
        require([data isEqual:tail]);
        if (auto owner = weak.lock())
            owner->relay->replace(nil);
    });
    require(onConsole(^{
        host->send(tail);
        host->relay->runtimeRestarted();
        host->send(pattern(67));
    }));
    mainBarrier();
    mainBarrier();
    require(calls == 1U);
}

void testSeveralRestartsKeepOneWaitingTail()
{
    auto host = Harness::make();
    NSData* oldest = pattern(11);
    NSData* latest = pattern(29);
    auto* delivered = [NSMutableArray<NSData*> array];
    KernariumBoundedConsoleOutputHandler deliver = ^(NSData* data, uint64_t, uint64_t) {
        [delivered addObject:data];
    };
    host->relay->replace(nil, nil, deliver);
    require(onConsole(^{
        host->send(oldest);
        host->relay->runtimeRestarted();
        host->send(pattern(17));
        host->relay->runtimeRestarted();
        host->send(latest);
    }));
    mainBarrier();
    mainBarrier();
    require([delivered isEqual:(@[oldest, latest])]);

    require(onConsole(^{
        host->send(oldest);
        host->relay->runtimeRestarted();
    }));
    host->relay->markBoundary();
    require(onConsole(^{ host->send(latest); }));
    mainBarrier();
    require([delivered isEqual:(@[oldest, latest, latest])]);

    require(onConsole(^{
        host->send(oldest);
        host->relay->runtimeRestarted();
    }));
    host->relay->replace(nil, nil, deliver);
    require(onConsole(^{ host->send(latest); }));
    mainBarrier();
    mainBarrier();
    require([delivered isEqual:(@[oldest, latest, latest, latest])],
        "replacement delivered the previous registration's restart tail");
}

void testBoundaryFromAnActiveDrainDeliversNewEpochInANewDrain()
{
    auto host = Harness::make();
    auto weak = std::weak_ptr(host);
    NSData* old = pattern(19);
    NSData* fresh = pattern(73);
    auto finished = dispatch_semaphore_create(0);
    __block uint64_t prior = 0;
    host->relay->replace(nil, nil, ^(NSData* data, uint64_t lost, uint64_t epoch) {
        require(lost == 0U);
        if ([data isEqual:old]) {
            if (auto owner = weak.lock()) {
                prior = epoch;
                owner->relay->markBoundary();
                require(onConsole(^{ owner->send(fresh); }));
                require(owner->enqueued.load() == 2U);
            }
        } else {
            require([data isEqual:fresh]);
            require(epoch > prior);
            dispatch_semaphore_signal(finished);
        }
    });
    require(onConsole(^{ host->send(old); }));
    serveMainUntil(finished);
}

void testInFlightTapCannotAppendAcrossBoundaryOrClear()
{
    for (bool clear : {false, true}) {
        auto host = Harness::make();
        NSData* old = pattern(71);
        NSData* fresh = pattern(57);
        auto entered = dispatch_semaphore_create(0);
        auto resume = dispatch_semaphore_create(0);
        auto done = dispatch_semaphore_create(0);
        auto* deliveries = [NSMutableArray<NSData*> array];
        KernariumBoundedConsoleOutputHandler drain = ^(NSData* data, uint64_t, uint64_t) {
            [deliveries addObject:data];
        };
        host->relay->replace(nil, ^(const void*, size_t length, uint64_t) {
            if (length == old.length) {
                dispatch_semaphore_signal(entered);
                require(await(resume));
            }
        }, drain);
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
            host->send(old);
            dispatch_semaphore_signal(done);
        });
        require(await(entered));
        if (clear) {
            host->relay->replace(nil);
            host->relay->replace(nil, nil, drain);
        } else {
            host->relay->markBoundary();
        }
        dispatch_semaphore_signal(resume);
        require(await(done));
        require(onConsole(^{ host->send(fresh); }));
        mainBarrier();
        require([deliveries isEqual:(@[fresh])]);
    }
}

} // namespace

int main()
{
    @autoreleasepool {
        testFloodQueuesOneDrainKeepsPrefixCountsLossAndTapsEveryByte();
        testReplacementClearsPendingBoundedBytesButLegacyCallsSurviveSwitches();
        testPendingBoundedDrainDoesNotKeepAClearedConsumerAlive();
        testExplicitBoundaryBeforeADrainDiscardsItsBytesAndLoss();
        testSmallBatchDoesNotRetainACapacitySizedAllocation();
        testRestartDrainsTheOldEpochBeforeTheNewOne();
        testClearingFromTheRestartTailCancelsTheNextBatch();
        testSeveralRestartsKeepOneWaitingTail();
        testBoundaryFromAnActiveDrainDeliversNewEpochInANewDrain();
        testInFlightTapCannotAppendAcrossBoundaryOrClear();
    }
    std::puts("console output relay: ok");
}
