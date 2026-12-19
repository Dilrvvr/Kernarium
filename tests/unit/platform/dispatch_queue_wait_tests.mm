// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * wait_for_queue (platform/apple/dispatch_queue_wait.hpp) is how an object
 * that ends waits for the work its serial queue still runs, at a bound. It
 * answers true once everything queued before the call has run, and false at
 * the bound when the queue's work does not return (a call into a hardware
 * driver that does not answer); the caller that gave up leaves nothing for the
 * queue's marker to find freed, and a later wait on the same queue answers
 * once the work has returned.
 */
#import <Foundation/Foundation.h>

#include "apple/dispatch_queue_wait.hpp"
#include "require.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <thread>

namespace {

using uml::testing::require;
using namespace std::chrono_literals;
using uml::platform::apple::wait_for_queue;

dispatch_queue_t makeQueue()
{
	return dispatch_queue_create("org.uml.test.queue-wait", DISPATCH_QUEUE_SERIAL);
}

void anIdleQueueAnswersAtOnce()
{
	dispatch_queue_t queue = makeQueue();
	const auto start = std::chrono::steady_clock::now();
	require(wait_for_queue(queue, 10s), "an idle queue has run what was queued");
	require(std::chrono::steady_clock::now() - start < 2s, "an idle queue answers at once");
}

void aQueueWaitsForTheWorkQueuedBeforeIt()
{
	dispatch_queue_t queue = makeQueue();
	auto ran = std::make_shared<std::atomic<int>>(0);
	dispatch_async(queue, ^{
		std::this_thread::sleep_for(150ms);
		ran->store(1);
	});
	require(wait_for_queue(queue, 10s), "the queue answers once its work has run");
	require(ran->load() == 1, "the work queued before the wait has run when it answers");
}

void aQueueThatDoesNotReturnEndsTheWaitAtItsBound()
{
	dispatch_queue_t queue = makeQueue();
	dispatch_semaphore_t held = dispatch_semaphore_create(0);
	dispatch_async(queue, ^{
		dispatch_semaphore_wait(held, DISPATCH_TIME_FOREVER);
	});
	const auto start = std::chrono::steady_clock::now();
	const bool reached = wait_for_queue(queue, 200ms);
	const auto took = std::chrono::steady_clock::now() - start;
	require(!reached, "a queue that has not returned has not been reached");
	require(took >= 190ms, "the wait lasts for its bound");
	require(took < 3s, "the wait ends at its bound, not with the work");

	/* The marker is still queued behind the held work and finds its own state
	 * after the caller has gone. */
	dispatch_semaphore_signal(held);
	require(wait_for_queue(queue, 10s), "the queue is reached once its work has returned");
}

void aWaitWithNoTimeLeftDoesNotWait()
{
	dispatch_queue_t queue = makeQueue();
	dispatch_semaphore_t held = dispatch_semaphore_create(0);
	dispatch_async(queue, ^{
		dispatch_semaphore_wait(held, DISPATCH_TIME_FOREVER);
	});
	const auto start = std::chrono::steady_clock::now();
	require(!wait_for_queue(queue, 0ms), "no time left reaches nothing");
	require(std::chrono::steady_clock::now() - start < 1s, "no time left waits for nothing");
	dispatch_semaphore_signal(held);
	require(wait_for_queue(queue, 10s), "the queue is reached after the work returns");
}

} // namespace

int main()
{
	@autoreleasepool {
		anIdleQueueAnswersAtOnce();
		aQueueWaitsForTheWorkQueuedBeforeIt();
		aQueueThatDoesNotReturnEndsTheWaitAtItsBound();
		aWaitWithNoTimeLeftDoesNotWait();
	}
	std::puts("dispatch queue wait ok");
	return 0;
}
