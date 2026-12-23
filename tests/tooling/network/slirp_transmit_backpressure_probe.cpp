/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * A guest transmit into a full ring waits for the SLiRP event loop instead of
 * being dropped: the guest driver has no queue flow control, so a refused
 * frame is a lost packet. The event loop is parked at its next dequeue, which
 * makes a full ring deterministic.
 */
#include "provider.hpp"
#include "uml_slirp_net.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <errno.h>
#include <poll.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <thread>
#include <unistd.h>

namespace {

using uml::network::SlirpProvider;
using Clock = std::chrono::steady_clock;

struct NetworkContext final {
	void *value = uml_slirp_net_create();

	~NetworkContext()
	{
		if (value != nullptr) {
			uml_slirp_net_stop(value);
			uml_slirp_net_destroy(value);
		}
	}
};

/* An all-zero Ethernet frame has no protocol SLiRP handles, so the event loop
 * consumes and discards it. */
const std::array<std::uint8_t, 64> frame{};

/* Every frame the ring has accepted, from any writer. */
std::atomic<std::uint64_t> accepted_frames{0};

int write_frame(void *network)
{
	const int result =
		uml_slirp_net_write(network, frame.data(), frame.size());
	if (result == 0)
		accepted_frames.fetch_add(1, std::memory_order_relaxed);
	return result;
}

/* Poll a condition the event loop makes true, for at most two seconds. */
template <class Ready> bool wait_until(Ready ready)
{
	const auto deadline = Clock::now() + std::chrono::seconds{2};
	while (!ready()) {
		if (Clock::now() >= deadline)
			return false;
		std::this_thread::sleep_for(std::chrono::milliseconds{1});
	}
	return true;
}

/* A resumed loop still has the frames of the last fill to take. A pause
 * requested before it has taken them all parks it with some still queued,
 * and the ring can then no longer hold its capacity. */
bool wait_for_drained_ring(SlirpProvider &provider)
{
	return wait_until([&provider] {
		return provider.processed_transmits_for_testing() ==
		       accepted_frames.load(std::memory_order_relaxed);
	});
}

/* Park the event loop and leave the ring holding its capacity. */
bool fill_parked_ring(void *network, SlirpProvider &provider)
{
	const auto processed = provider.processed_transmits_for_testing();
	provider.pause_transmit_for_testing();
	if (write_frame(network) != 0 ||
	    !provider.wait_for_transmit_pause_for_testing())
		return false;
	/* The loop normally parks before dequeuing that frame, but may take it
	 * first; the ring keeps one slot empty to tell full from empty. */
	const std::size_t queued =
		provider.processed_transmits_for_testing() == processed ? 1 : 0;
	for (std::size_t index = queued + 1; index < uml::network::ring_size;
	     ++index)
		if (write_frame(network) != 0)
			return false;
	return true;
}

bool wait_for_one_waiter(SlirpProvider &provider)
{
	return wait_until([&provider] {
		return provider.transmit_space_waiters_for_testing() == 1;
	});
}

bool fail(const char *message)
{
	std::fprintf(stderr, "%s\n", message);
	return false;
}

/* Only a frame that finds the ring empty wakes the loop, so a lost wake would
 * leave a burst queued until the loop's one-second poll timeout. */
bool bursts_are_taken_promptly(void *network, SlirpProvider &provider)
{
	for (int burst = 0; burst < 2000; ++burst) {
		for (int index = 0; index <= burst % 4; ++index)
			if (write_frame(network) != 0)
				return fail("a burst frame was refused");
		const auto deadline =
			Clock::now() + std::chrono::milliseconds{500};
		while (provider.processed_transmits_for_testing() !=
		       accepted_frames.load(std::memory_order_relaxed)) {
			if (Clock::now() >= deadline)
				return fail("a queued burst did not wake the loop");
			std::this_thread::yield();
		}
	}
	return true;
}

/* The kernel watches the interrupt descriptor edge-triggered, so every frame
 * must raise it again. It stays readable until the last queued frame is read,
 * and a ring that never empties must not fill it. */
bool receive_readiness_follows_the_ring(void *network, SlirpProvider &provider)
{
	const std::array<std::byte, 64> received{};
	std::array<std::byte, 64> buffer{};
	const int descriptor = uml_slirp_net_irq_fd(network);
	pollfd irq{descriptor, POLLIN, 0};
	const auto deliver = [&] {
		return provider.enqueue_received_for_testing(received) ==
		       static_cast<slirp_ssize_t>(received.size());
	};
	const auto take = [&] {
		return uml_slirp_net_read(network, buffer.data(),
					  buffer.size()) ==
		       static_cast<int>(received.size());
	};

	const int queue = ::kqueue();
	struct kevent change{};
	EV_SET(&change, static_cast<uintptr_t>(descriptor), EVFILT_READ,
	       EV_ADD | EV_CLEAR, 0, 0, nullptr);
	if (queue < 0 || ::kevent(queue, &change, 1, nullptr, 0, nullptr) != 0)
		return fail("the interrupt descriptor could not be watched");
	for (int index = 0; index < 3; ++index) {
		struct kevent event{};
		const timespec now{};
		if (!deliver() ||
		    ::kevent(queue, nullptr, 0, &event, 1, &now) != 1)
			return fail("a frame did not raise the interrupt again");
	}
	::close(queue);
	for (int index = 0; index < 3; ++index) {
		if (::poll(&irq, 1, 0) != 1)
			return fail("queued frames left the interrupt quiet");
		if (!take())
			return fail("a queued frame was not read");
	}
	if (::poll(&irq, 1, 0) != 0)
		return fail("an empty ring left the interrupt raised");

	if (!deliver())
		return fail("a received frame was refused");
	for (int index = 0; index < 100000; ++index) {
		int pending = 0;
		if (!deliver() || !take() ||
		    ::ioctl(descriptor, FIONREAD, &pending) != 0 || pending < 1 ||
		    pending > static_cast<int>(uml::network::ring_size) + 1)
			return fail("a busy ring let the interrupt pipe grow");
	}
	if (!take() || ::poll(&irq, 1, 0) != 0)
		return fail("the drained ring left the interrupt raised");

	/* A burst can arrive between two reads, leaving more bytes in the
	 * pipe than one batch takes. A read that finds more than the ring's
	 * worth takes all but one of them, however many batches that needs. */
	if (!deliver())
		return fail("a received frame was refused");
	int long_drains = 0;
	for (int round = 0; round < 8; ++round) {
		for (int index = 0; index < 200; ++index)
			if (!deliver())
				return fail("a burst frame was refused");
		for (int index = 0; index < 200; ++index) {
			int before = 0;
			int after = 0;
			if (::ioctl(descriptor, FIONREAD, &before) != 0 ||
			    !take() ||
			    ::ioctl(descriptor, FIONREAD, &after) != 0 ||
			    after < 1)
				return fail("a burst left the interrupt quiet");
			if (before > static_cast<int>(uml::network::ring_size)) {
				++long_drains;
				if (after != 1)
					return fail("a long drain left bytes");
			}
		}
	}
	if (long_drains == 0)
		return fail("no burst outran one batch");
	if (!take() || ::poll(&irq, 1, 0) != 0)
		return fail("a drained burst left the interrupt raised");
	return true;
}

/* stop() discards the frames nobody read, and with them the count of their
 * bytes. A count left over would make the next session empty its pipe while
 * frames still wait. The network is stopped on entry and on return. */
bool a_reopened_network_counts_from_zero(void *network, SlirpProvider &provider)
{
	const std::array<std::byte, 64> received{};
	std::array<std::byte, 64> buffer{};
	unsigned char mac[6];
	unsigned int mtu;
	for (const int frames :
	     {200, static_cast<int>(uml::network::ring_size) - 1}) {
		if (uml_slirp_net_open(network, mac, &mtu) != 0)
			return fail("network reopen failed");
		for (int index = 0; index < frames; ++index)
			if (provider.enqueue_received_for_testing(received) !=
			    static_cast<slirp_ssize_t>(received.size()))
				return fail("a frame was refused after reopen");
		if (frames != 200) {
			int pending = 0;
			if (uml_slirp_net_read(network, buffer.data(),
					       buffer.size()) !=
				    static_cast<int>(received.size()) ||
			    ::ioctl(uml_slirp_net_irq_fd(network), FIONREAD,
				    &pending) != 0 ||
			    pending < 1)
				return fail("frames of a new session wait unseen");
		}
		uml_slirp_net_stop(network);
	}
	return true;
}

bool run(void *network, SlirpProvider &provider)
{
	unsigned char mac[6];
	unsigned int mtu;
	if (uml_slirp_net_open(network, mac, &mtu) != 0)
		return fail("network open failed");
	if (!receive_readiness_follows_the_ring(network, provider) ||
	    !bursts_are_taken_promptly(network, provider))
		return false;
	if (!fill_parked_ring(network, provider))
		return fail("a parked ring did not accept its capacity");

	const auto started = Clock::now();
	if (write_frame(network) != -EAGAIN)
		return fail("a full ring with a stalled loop accepted a frame");
	const auto waited = Clock::now() - started;
	if (waited < uml::network::transmit_space_wait / 2 ||
	    waited > std::chrono::seconds{2})
		return fail("a full ring refused a frame without its bounded wait");

	std::atomic_int result{1};
	std::thread writer{[&] { result.store(write_frame(network)); }};
	const bool waiting = wait_for_one_waiter(provider);
	provider.resume_transmit_for_testing();
	writer.join();
	if (!waiting)
		return fail("a writer did not wait on the full ring");
	if (result.load() != 0)
		return fail("a waiting writer was refused after the loop drained");

	if (!wait_for_drained_ring(provider))
		return fail("the resumed loop did not drain the ring");
	if (!fill_parked_ring(network, provider))
		return fail("the ring could not be filled a second time");
	writer = std::thread{[&] { result.store(write_frame(network)); }};
	const bool waiting_at_stop = wait_for_one_waiter(provider);
	uml_slirp_net_stop(network);
	writer.join();
	if (!waiting_at_stop)
		return fail("a writer did not wait before stop");
	if (result.load() != -EINVAL)
		return fail("stop did not release a waiting writer");
	return a_reopened_network_counts_from_zero(network, provider);
}

} // namespace

int main()
{
	NetworkContext network;
	if (network.value == nullptr)
		return 1;
	if (!run(network.value, *static_cast<SlirpProvider *>(network.value)))
		return 1;
	std::puts("PASS: a full transmit ring waits for the event loop, "
		  "is bounded, and is released by stop");
	return 0;
}
