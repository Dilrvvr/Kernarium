// SPDX-License-Identifier: GPL-2.0-or-later

// The host's hold against the real device: the production fence, the
// production factory and a device whose thread is where the test puts it.

#include "audio_background.hpp"
#include "capture_source.hpp"
#include "in_process_service.hpp"
#include "microphone_authorization.hpp"
#include "microphone_switch.hpp"
#include "period_clock.hpp"
#include "playback_sink.hpp"
#include "require.hpp"
#include "thread_fence.hpp"
#include "virtio_sound_device.hpp"
#include "wait_until.hpp"
#include "watchdog.hpp"

#include <mach/mach.h>
#include <mach/semaphore.h>
#include <mach/task.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <memory>
#include <span>
#include <thread>
#include <utility>

namespace {

using uml::audio::AudioBackground;
using uml::audio::BackgroundMode;
using uml::testing::require;
using uml::testing::waitUntil;

using namespace std::chrono_literals;

[[nodiscard]] bool settled(void* context) noexcept
{
    return static_cast<const AudioBackground*>(context)->holdSettled();
}

/* A Mach semaphore the device's thread waits on, so that the wait leaves
 * nothing of libsystem_c on its stack for the fence to defer on. */
class Gate final {
public:
    Gate()
    {
        require(::semaphore_create(
                    ::mach_task_self(), &semaphore_, SYNC_POLICY_FIFO, 0) ==
            KERN_SUCCESS);
    }

    ~Gate() { (void)::semaphore_destroy(::mach_task_self(), semaphore_); }

    Gate(const Gate&) = delete;
    Gate& operator=(const Gate&) = delete;

    /* For the thread that is held: says it arrived and waits to be let go. */
    void pass() noexcept
    {
        arrived_.store(true);
        while (!open_.load())
            (void)::semaphore_timedwait(semaphore_, mach_timespec_t {0, 2000000});
    }

    [[nodiscard]] bool arrived() const noexcept { return arrived_.load(); }

    void let() noexcept
    {
        open_.store(true);
        (void)::semaphore_signal_all(semaphore_);
    }

    void arm() noexcept
    {
        arrived_.store(false);
        open_.store(false);
        armed_.store(true);
    }

    /* Waits only when armed, once. */
    void passIfArmed() noexcept
    {
        if (armed_.exchange(false))
            pass();
    }

private:
    semaphore_t semaphore_ {};
    std::atomic<bool> arrived_ {};
    std::atomic<bool> open_ {};
    std::atomic<bool> armed_ {};
};

struct Gates final {
    Gate construction;
    Gate call;
    Gate teardown;
};

/* A capture source whose construction, event handling and destruction wait for
 * the test, each at a place where the hold must not stop the device's thread. */
class BlockingCapture final : public uml::audio::CaptureSource {
public:
    explicit BlockingCapture(std::shared_ptr<Gates> gates)
        : gates_(std::move(gates))
    {
        gates_->construction.passIfArmed();
    }

    ~BlockingCapture() override { gates_->teardown.passIfArmed(); }

    void configure(const uml::audio::CaptureParameters&) noexcept override {}
    void prepare() noexcept override {}
    void start() noexcept override {}
    void stop() noexcept override {}
    void release() noexcept override {}
    void reset() noexcept override {}
    void handleEvents() noexcept override { gates_->call.passIfArmed(); }

    [[nodiscard]] std::size_t read(std::span<std::uint8_t>) noexcept override
    {
        return 0;
    }

private:
    std::shared_ptr<Gates> gates_;
};

/* A waker whose destruction waits for the test. The microphone switch
 * destroys the one it held when the capture source registers its own, under
 * its lock and inside the source's constructor: the place the factory builds
 * the source, before the device exists. */
class BlockingWaker final : public uml::audio::Waker {
public:
    explicit BlockingWaker(std::shared_ptr<Gates> gates)
        : gates_(std::move(gates))
    {
    }

    ~BlockingWaker() override { gates_->construction.passIfArmed(); }

    void notify() const noexcept override {}

private:
    std::shared_ptr<Gates> gates_;
};

/* The microphone's permission, which nothing here asks for. */
class UnaskedAuthorization final : public uml::platform::MicrophoneAuthorization {
public:
    [[nodiscard]] uml::platform::MicrophonePermission permission()
        const noexcept override
    {
        return uml::platform::MicrophonePermission::undetermined;
    }

    void request(
        std::function<void(uml::platform::MicrophonePermission)>) override
    {
    }
};

/* The production factory's device, idle and attached: the host begins its
 * hold and the real fence takes the moment within its budget, which a device
 * that stayed busy for its whole life would never allow. */
void theIdleDeviceOfTheProductionFactoryIsAcceptedByTheRealFence()
{
    const auto hub = std::make_shared<AudioBackground>();
    uml::audio::ServiceOptions options;
    options.output = uml::audio::OutputMode::null;
    options.background = hub;
    const auto service = uml::audio::makeInProcessService(options);
    require(hub->holdSettled(), "no hold is on and the device is busy");
    require(hub->beginHold());
    uml::runtime::ThreadFence fence;
    require(fence.hold(5000, &settled, hub.get()),
        "the idle device was never accepted");
    require(fence.report().named >= 1, "the device's thread was not held");
    fence.release();
    hub->endHold();
    service->stop();
}

/* A device built the way the factory builds it, with its thread where the
 * test wants it: inside its construction, inside a call and inside its
 * teardown. In each place the fence evaluates the condition and refuses, and
 * once the thread is let go the same hold is accepted. */
void aDeviceInsideConstructionACallOrTeardownIsNeverAccepted()
{
    const auto hub = std::make_shared<AudioBackground>();
    const auto gates = std::make_shared<Gates>();
    std::unique_ptr<uml::gpu::InProcessVhostUserService> service;
    require(hub->beginHold());

    // Construction, on the service's thread, under the busy interval the
    // factory opens first.
    gates->construction.arm();
    std::thread starter([&] {
        service = std::make_unique<uml::gpu::InProcessVhostUserService>(
            "Virtio Sound", "uml-audio", [&] {
                const AudioBackground::HoldBusy busy(hub);
                return std::make_unique<uml::audio::VirtioSoundDevice>(
                    uml::audio::makeNullPlaybackSink(),
                    [] { return uml::audio::makeNullPlaybackSink(); },
                    std::make_unique<BlockingCapture>(gates),
                    uml::audio::makePeriodClock(), hub);
            });
    });
    require(waitUntil([&] { return gates->construction.arrived(); }, 5s),
        "the construction never reached the capture source");
    {
        uml::runtime::ThreadFence fence;
        require(!fence.hold(300, &settled, hub.get()),
            "a device inside its construction was accepted");
        require(fence.report().unsettled > 0,
            "the fence did not evaluate the condition");
    }
    gates->construction.let();
    starter.join();
    {
        // The device acknowledged the hold in force at its construction.
        uml::runtime::ThreadFence fence;
        require(fence.hold(5000, &settled, hub.get()),
            "the constructed device was never accepted");
        fence.release();
    }

    // A call: the device's thread woken by the host's setting of the mode,
    // inside handleEvents.
    gates->call.arm();
    hub->setMode(BackgroundMode::media);
    require(waitUntil([&] { return gates->call.arrived(); }, 5s),
        "the device was not woken into a call");
    {
        uml::runtime::ThreadFence fence;
        require(!fence.hold(300, &settled, hub.get()),
            "a device inside a call was accepted");
        require(fence.report().unsettled > 0);
    }
    gates->call.let();
    {
        uml::runtime::ThreadFence fence;
        require(fence.hold(5000, &settled, hub.get()),
            "the device was never accepted after its call");
        fence.release();
    }

    // Teardown: the capture source's destructor, inside the device's.
    gates->teardown.arm();
    std::thread stopper([&] { service->stop(); });
    require(waitUntil([&] { return gates->teardown.arrived(); }, 5s),
        "the device's teardown never reached the capture source");
    {
        uml::runtime::ThreadFence fence;
        require(!fence.hold(300, &settled, hub.get()),
            "a device inside its teardown was accepted");
        require(fence.report().unsettled > 0);
        require(!hub->holdSettled());
    }
    gates->teardown.let();
    stopper.join();
    require(hub->holdSettled(), "the device is gone and still busy");
    hub->endHold();
}

/* The factory itself opens the construction's busy interval, before the sink
 * and the microphone source exist: the device has no waker on the hub yet and
 * would otherwise count as idle and detached, so the fence could stop the
 * thread inside the capture source's constructor with the microphone switch's
 * lock held. The test stops the production factory's thread there. */
void theProductionFactorysConstructionIsBusyBeforeTheDeviceExists()
{
    const auto hub = std::make_shared<AudioBackground>();
    const auto gates = std::make_shared<Gates>();
    const auto microphone = std::make_shared<uml::audio::MicrophoneSwitch>(
        std::make_shared<UnaskedAuthorization>());
    microphone->setWaker(std::make_shared<BlockingWaker>(gates));
    uml::audio::ServiceOptions options;
    options.output = uml::audio::OutputMode::null;
    options.microphone = microphone;
    options.background = hub;
    require(hub->beginHold());

    gates->construction.arm();
    std::unique_ptr<uml::gpu::InProcessVhostUserService> service;
    std::thread starter([&] { service = uml::audio::makeInProcessService(options); });
    require(waitUntil([&] { return gates->construction.arrived(); }, 5s),
        "the factory never reached the microphone switch");
    {
        uml::runtime::ThreadFence fence;
        require(!fence.hold(300, &settled, hub.get()),
            "the factory's thread was accepted before its device existed");
        require(fence.report().unsettled > 0,
            "the fence did not evaluate the condition");
    }
    gates->construction.let();
    starter.join();
    {
        uml::runtime::ThreadFence fence;
        require(fence.hold(5000, &settled, hub.get()),
            "the device the factory built was never accepted");
        fence.release();
    }
    hub->endHold();
    service->stop();
}

/* A device that comes up while a hold is in force has applied it: it holds no
 * claim on the session and no thread that could take one, so it says so
 * before it makes a single call. */
void aDeviceBuiltUnderAHoldAcknowledgesItAtConstruction()
{
    const auto hub = std::make_shared<AudioBackground>();
    require(hub->beginHold());
    std::unique_ptr<uml::audio::VirtioSoundDevice> device;
    {
        const auto gates = std::make_shared<Gates>();
        const AudioBackground::HoldBusy busy(hub);
        device = std::make_unique<uml::audio::VirtioSoundDevice>(
            uml::audio::makeNullPlaybackSink(),
            [] { return uml::audio::makeNullPlaybackSink(); },
            std::make_unique<BlockingCapture>(gates),
            uml::audio::makePeriodClock(), hub);
        require(!hub->holdSettled(), "the construction is in progress");
    }
    require(hub->holdSettled(), "the device did not acknowledge the hold");
    // A hold that ends and begins again is a new one, which the device
    // answers with its next call.
    hub->endHold();
    require(hub->beginHold());
    require(!hub->holdSettled());
    device->drainEventSource();
    require(hub->holdSettled(), "a call did not acknowledge the hold");
    device.reset();
    require(hub->holdSettled());
}

} // namespace

int main()
{
    const uml::testing::Watchdog watchdog {"the hold against the device", 120s};
    theIdleDeviceOfTheProductionFactoryIsAcceptedByTheRealFence();
    aDeviceInsideConstructionACallOrTeardownIsNeverAccepted();
    theProductionFactorysConstructionIsBusyBeforeTheDeviceExists();
    aDeviceBuiltUnderAHoldAcknowledgesItAtConstruction();
    return EXIT_SUCCESS;
}
