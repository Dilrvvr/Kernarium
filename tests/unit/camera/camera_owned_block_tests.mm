// SPDX-License-Identifier: GPL-2.0-or-later
// A completion handler that the platform calls after the code that made it has returned (apple/owned_block.hpp), as
// the answers to the camera's exposure writes are: the device calls them on its own queue some frames later. The
// block must own what it uses. Built the other way, naming the locals of the lambdas around it (which capture them
// with `[&]`), a block keeps a reference to them and the handler reads a stack slot that is gone; here the handler is
// made inside nested lambdas as the backend makes it, the stack is overwritten after they return, and the handler
// still finds what it used, on the thread that calls it and for as long as the block lives. No camera is opened.
#import <Foundation/Foundation.h>

#include "owned_block.hpp"
#include "require.hpp"

#include <atomic>
#include <cstdint>
#include <memory>

using uml::platform::apple::ownedBlock;
using uml::testing::require;

namespace {

std::atomic<int> alive {0};

struct Probe {
    Probe() { ++alive; }
    ~Probe()
    {
        value = -1;
        --alive;
    }
    int value = 7;
};

// What the last call of the handler read.
std::atomic<std::uint64_t> sawTicket {0};
std::atomic<int> sawValue {0};
std::atomic<int> sawArgument {0};
std::atomic<int> calls {0};

void (^kept)(int) = nil;

// Writes over the stack that the lambdas below used, so that a handler that still refers to it finds other values.
[[gnu::noinline]] int overwriteStack()
{
    volatile std::uint64_t filler[512];
    int sum = 0;
    for (int index = 0; index < 512; ++index) {
        filler[index] = 0xabababababababab;
        sum += int(filler[index] & 1);
    }
    return sum;
}

// The shape of the backend's write of an exposure: lambdas that capture by reference around the one that makes the
// handler, which is given the locals of the outermost.
void makeTheHandler()
{
    const auto each = [](auto&& write) { write(); };
    each([&] {
        const std::shared_ptr<Probe> held = std::make_shared<Probe>();
        const std::shared_ptr<const void> clock = std::make_shared<int>(3);
        const auto answerTo = [&](std::uint64_t ticket) {
            return ownedBlock<int>([held, ticket, clock](int argument) {
                sawTicket = ticket;
                sawValue = held->value + (clock ? 1 : 0);
                sawArgument = argument;
                ++calls;
            });
        };
        const auto expect = [&](auto&& call) { call(std::uint64_t(41)); };
        expect([&](std::uint64_t ticket) { kept = answerTo(ticket); });
    });
}

void reset()
{
    sawTicket = 0;
    sawValue = 0;
    sawArgument = 0;
    calls = 0;
}

void aHandlerOwnsWhatItUsesAfterTheCodeThatMadeItReturned()
{
    @autoreleasepool {
        reset();
        makeTheHandler();
        overwriteStack();
        require(alive == 1, "what the handler uses is alive after the lambdas returned");
        kept(5);
        require(calls == 1 && sawTicket == 41 && sawValue == 8 && sawArgument == 5,
                "the handler reads the ticket and the values it was given");
        // A platform copies a handler it keeps; the copy owns what the first did.
        void (^copy)(int) = [kept copy];
        kept = nil;
        require(alive == 1, "a copy of the handler keeps what it uses");
        overwriteStack();
        copy(6);
        require(calls == 2 && sawTicket == 41 && sawValue == 8 && sawArgument == 6, "and calls it again");
    }
    require(alive == 0, "what the handler used goes with the last block that holds it");
}

void aHandlerCalledOnAnotherQueueFindsWhatItUsed()
{
    @autoreleasepool {
        reset();
        makeTheHandler();
        overwriteStack();
        dispatch_queue_t queue = dispatch_queue_create("camera.owned.block.tests", DISPATCH_QUEUE_SERIAL);
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        void (^handler)(int) = kept;
        kept = nil;
        dispatch_async(queue, ^{
            handler(9);
            dispatch_semaphore_signal(done);
        });
        require(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) == 0,
                "the queue calls the handler");
        require(calls == 1 && sawTicket == 41 && sawValue == 8 && sawArgument == 9,
                "which finds the ticket and the values it was given");
        // The queue lets go of the block it ran only after the call: draining it makes the last check exact.
        dispatch_sync(queue, ^{
        });
    }
    require(alive == 0, "and nothing outlives the handler");
}

} // namespace

int main()
{
    aHandlerOwnsWhatItUsesAfterTheCodeThatMadeItReturned();
    aHandlerCalledOnAnotherQueueFindsWhatItUsed();
    return 0;
}
