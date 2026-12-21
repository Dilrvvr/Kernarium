// SPDX-License-Identifier: GPL-2.0-or-later

#include "in_process_service.hpp"

#include "capture_admission.hpp"
#include "exit_drain.hpp"
#include "gpu_vhost_user_server.hpp"
#include "guest_end.hpp"
#include "held_waiters.hpp"
#include "platform/descriptor.hpp"
#include "platform/graphics_wait_figures.hpp"
#include "request_gate.hpp"
#include "unique_descriptor.hpp"
#include "vhost_user_server.hpp"
#include "virgl_renderer.hpp"

#ifndef UML_GPU_SERVICE_TRANSPORT_TESTING
#define UML_GPU_SERVICE_TRANSPORT_TESTING 0
#endif

#if UML_GPU_STARTUP_TESTING || UML_GPU_SERVICE_TRANSPORT_TESTING
#include "in_process_service_testing.hpp"
#endif

#include <atomic>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <utility>

#include <sys/socket.h>
#include <unistd.h>

namespace uml::gpu {
namespace {

using DescriptorPair = std::array<UniqueDescriptor, 2>;

DescriptorPair makeInputSocketPair()
{
    std::array<int, 2> descriptors {-1, -1};
    if (::socketpair(AF_UNIX, SOCK_DGRAM, 0, descriptors.data()) != 0) {
        throw std::runtime_error(
            "in-process display input socketpair failed: " +
            std::string(std::strerror(errno)));
    }
    DescriptorPair result {
        UniqueDescriptor {descriptors[0]}, UniqueDescriptor {descriptors[1]}};
    for (const auto& descriptor : result) {
        uml::platform::configureDescriptorOrThrow(
            descriptor.get(),
            {.closeOnExec = true},
            "in-process GPU descriptor");
    }
    uml::platform::configureDescriptorOrThrow(
        result[0].get(), {.nonblocking = true}, "display input socket");
    uml::platform::configureDescriptorOrThrow(
        result[0].get(),
        {.noSigpipe = true},
        "display input no-signal writes");
#if UML_GPU_STARTUP_TESTING
    testing::startupCheckpoint(
        testing::StartupFailure::afterInputSocketPair);
#endif
    return result;
}

} // namespace

class InProcessGpuService::Implementation {
public:
    explicit Implementation(InProcessGpuOptions options)
        : options_(std::move(options))
    {
        /* The input pair first, as it has always been: a start-up that fails
         * later gives its descriptors back with the members. */
        input_ = makeInputChannel();
        service_ = makeService();
    }

    /* A service that goes without stop() does not leave the process's
     * background hold set for the next one. */
    ~Implementation()
    {
        if (backgroundHeld_.exchange(false)) {
            VirglRenderer::setBackgroundHeld(false);
            uml::platform::graphicsWaitFigures().noteHold(false);
        }
    }

    Implementation(const Implementation&) = delete;
    Implementation& operator=(const Implementation&) = delete;

    bool holdRequests(std::chrono::milliseconds budget) noexcept
    {
        const bool quiet = requestGate_->hold(budget);
        setBackgroundHeld(true);
        /* A hold placed after the guest said it is ending finds a guest that
         * can no longer stop for want of its GPU: it discards as well. Either
         * this sees the guest's end, or the guest's end sees this hold. */
        if (guestEnded_.load())
            (void)requestGate_->discard();
        return quiet;
    }

    RequestGate::QuietHold holdRequestsWhenQuiet(
        std::chrono::milliseconds quiet,
        RequestGate::Clock::time_point deadline,
        std::chrono::milliseconds drain) noexcept
    {
        const auto result = requestGate_->holdWhenQuiet(quiet, deadline, drain);
        setBackgroundHeld(true);
        /* As for holdRequests(): a hold that lands after the guest said it
         * is ending discards too. */
        if (guestEnded_.load())
            (void)requestGate_->discard();
        return result;
    }

    void releaseRequests() noexcept
    {
        setBackgroundHeld(false);
        requestGate_->release();
    }

    bool requestsHeld() const noexcept
    {
        return requestGate_->held();
    }

    std::optional<bool> guestScanoutActive() const noexcept
    {
        std::lock_guard lock(displayMutex_);
        if (!display_)
            return std::nullopt;
        return display_->guestScanoutActive();
    }

    void captureFrame(CaptureGeometry geometry, CaptureCompletion done) noexcept
    {
        /* A held GPU is refused at once; a hold that closes after this
         * look is met by the admission, right before the capture's GPU
         * work. */
        if (requestGate_->held()) {
            completeCaptureLater(
                CaptureStatus::gpuHeld, CaptureEncoding {}, geometry,
                std::move(done));
            return;
        }
        try {
            auto admit = gateAdmission(requestGate_);
            std::lock_guard lock(displayMutex_);
            if (display_) {
                display_->captureFrame(
                    geometry, std::move(admit), std::move(done));
                return;
            }
        } catch (...) {
            completeCaptureLater(
                CaptureStatus::failed, CaptureEncoding {}, geometry,
                std::move(done));
            return;
        }
        completeCaptureLater(
            CaptureStatus::noGuest, CaptureEncoding {}, geometry,
            std::move(done));
    }

    std::optional<Display::GuestScanoutMode> guestScanoutMode() const noexcept
    {
        std::lock_guard lock(displayMutex_);
        if (!display_)
            return std::nullopt;
        return display_->guestScanoutMode();
    }

    std::optional<DisplayStatistics> displayStatistics() const noexcept
    {
        std::lock_guard lock(displayMutex_);
        if (!display_)
            return std::nullopt;
        return display_->statistics();
    }

    std::optional<std::uint32_t> displayRefreshRate() const noexcept
    {
        std::lock_guard lock(displayMutex_);
        if (!display_)
            return std::nullopt;
        return display_->refreshRate();
    }

    std::optional<std::uint64_t> memoryRefusals() const noexcept
    {
        std::lock_guard lock(displayMutex_);
        if (!display_)
            return std::nullopt;
        return display_->memoryRefusals();
    }

    std::optional<GraphicsMemory> graphicsMemory(
        std::size_t maximumHolders,
        std::chrono::milliseconds minimumIdle,
        std::uint64_t minimumBytes) const
    {
        std::lock_guard lock(displayMutex_);
        if (!display_)
            return std::nullopt;
        auto snapshot = display_->graphicsLedger().snapshot(
            ContextMemoryLedger::Clock::now(),
            maximumHolders,
            minimumIdle,
            minimumBytes);
        GraphicsMemory memory {
            .contextBytes = snapshot.totalBytes,
            .guestReclaims = display_->guestReclaims(),
            .holders = std::move(snapshot.holders),
        };
        if (const auto pool = VirglRenderer::deviceMemory()) {
            memory.budgetBytes = pool->budgetBytes;
            memory.usageBytes = pool->usageBytes;
        }
        return memory;
    }

    std::size_t heldWaiters(std::span<ProcessIdentity> out) const noexcept
    {
        std::lock_guard lock(displayMutex_);
        if (!display_)
            return 0;
        return heldWaiterProcesses(*requestGate_, display_->graphicsLedger(), out);
    }

    UniqueDescriptor takeConnectionDescriptor()
    {
        std::lock_guard lock(connectionMutex_);
        if (!service_)
            throw std::logic_error("GPU has no connection");
        return service_->takeConnectionDescriptor();
    }

    UniqueDescriptor takeInputConnectionDescriptor()
    {
        std::lock_guard lock(inputMutex_);
        if (input_.descriptors[0].get() < 0)
            throw std::logic_error("GPU has no connection");
        if (input_.descriptors[1].get() < 0)
            throw std::logic_error("GPU input endpoint already transferred");
        return std::move(input_.descriptors[1]);
    }

    void stopConnection() noexcept
    {
        std::lock_guard connectionLock(connectionMutex_);
        service_.reset();
        serviceThreadToken_.store(0, std::memory_order_release);
        std::lock_guard inputLock(inputMutex_);
        input_ = {};
    }

    std::string takeConnectionName()
    {
        std::lock_guard lock(connectionMutex_);
        if (!service_)
            throw std::logic_error("GPU has no connection");
        return service_->takeConnectionName();
    }

    std::string takeInputConnectionName()
    {
        std::lock_guard lock(inputMutex_);
        if (input_.descriptors[0].get() < 0)
            throw std::logic_error("GPU has no connection");
        if (input_.descriptors[1].get() < 0)
            throw std::logic_error("GPU input endpoint already transferred");
        auto name = input_.connectionName;
        (void)input_.descriptors[1].release();
        return name;
    }

    void startNextConnection()
    {
        /* Everything that can fail without touching the connection that is
         * there comes first. */
        auto input = makeInputChannel();
        std::lock_guard lock(connectionMutex_);
        if (stopped_)
            throw std::logic_error("GPU service is stopped");
        if (service_) {
            service_->stop();
            service_.reset();
            serviceThreadToken_.store(0, std::memory_order_release);
        }
        /* The guest is gone, and a hold that discarded its requests is a
         * plain hold for the next one: that guest waits behind the gate as
         * designed, and the application opens it as for any other. */
        guestEnded_.store(false);
        requestGate_->returnToHold();
        /* Nor has the new guest a scanout yet, whatever the old one left. */
        {
            std::lock_guard displayLock(displayMutex_);
            if (display_)
                display_->setGuestScanoutActive(false);
        }
        {
            /* Input from the display has nowhere to go until the new guest
             * has its endpoint, and a guest that is not there yet must not
             * find the clicks of the one before it. */
            std::lock_guard inputLock(inputMutex_);
            input_ = {};
        }
        service_ = makeService();
        std::lock_guard inputLock(inputMutex_);
        input_ = std::move(input);
        reportedInputFailure_.store(false, std::memory_order_relaxed);
    }

    void stop() noexcept
    {
        {
            std::lock_guard lock(connectionMutex_);
            stopped_ = true;
            if (service_) {
                service_->stop();
                serviceThreadToken_.store(0, std::memory_order_release);
            }
        }
        /* The next service starts with its gate open. */
        setBackgroundHeld(false);
        /* The display goes with the service; the last reference to it is the
         * connection's, which has just ended. */
        std::shared_ptr<Display> display;
        {
            std::lock_guard lock(displayMutex_);
            display = std::move(display_);
        }
    }

    std::optional<std::uint16_t> vncPort() const noexcept
    {
        std::lock_guard lock(displayMutex_);
        return display_ ? display_->vncPort() : std::nullopt;
    }

private:
    void setBackgroundHeld(bool held) noexcept
    {
        backgroundHeld_.store(held);
        VirglRenderer::setBackgroundHeld(held);
        uml::platform::graphicsWaitFigures().noteHold(held);
    }

    /* The guest said it is ending. Runs on the guest kernel's thread, which
     * the guest's shutdown depends on, so it only flags the end and turns a
     * closed gate to discarding. */
    static void guestEnded(void* implementation) noexcept
    {
        auto& self = *static_cast<Implementation*>(implementation);
        self.guestEnded_.store(true);
        (void)self.requestGate_->discard();
    }

    /* The process is about to end with nothing unwound (exit_drain.hpp): a
     * signal, the guest kernel's exit, a fault. Nothing more of the guest's
     * reaches the host GPU: the driver's queues are closed to every later
     * submission first, whatever ring or socket it comes from, and the work
     * they already took is waited for; then the requests are held, the
     * renderer's GL and fenced work is waited for (holdRequests()), and so is
     * the frame the display has on the GPU, all by the deadline. Runs on the
     * drain thread, with the teardown of a clean stop possibly running beside
     * it: it takes no lock of the connection, which a restart holds while it
     * replaces the service, and calls nothing that destroys. */
    static void settleForExit(
        void* implementation,
        std::chrono::steady_clock::time_point deadline) noexcept
    {
        static_cast<Implementation*>(implementation)->settleForExit(deadline);
    }

    /* Closes the Venus queues for good and waits for what they hold: true when
     * nothing is left. It needs neither the renderer's thread nor the
     * service's, so it is made wherever the exit began. */
    [[nodiscard]] static bool stopGuestVenusWork(
        std::chrono::milliseconds budget) noexcept
    {
#if UML_GPU_SERVICE_TRANSPORT_TESTING
        return testing::transportTestExitStop(budget) == 0;
#else
        return VirglRenderer::stopVenusForExit(budget) == 0;
#endif
    }

    void settleForExit(
        std::chrono::steady_clock::time_point deadline) noexcept
    {
        const auto left = [deadline] {
            const auto now = std::chrono::steady_clock::now();
            return deadline > now ?
                std::chrono::ceil<std::chrono::milliseconds>(deadline - now) :
                std::chrono::milliseconds {0};
        };
        /* The guest may keep submitting over its shared ring while the
         * requests are held: intake stops first, for good, and gets half of
         * the time, so that the hold and the display keep the rest. */
        const bool venusStopped = stopGuestVenusWork(left() / 2);
        /* The exit began on the service's own thread: a fault in the
         * renderer or the driver, which stands in its handler. The gate's
         * hold waits for that thread to leave its request and to run the
         * device's notice, and the renderer's quiesce is for that thread to
         * run, so none of it can finish: only the display, which no
         * service-thread call is needed for, is settled, in the whole of the
         * time. */
        const std::uintptr_t serviceThread =
            serviceThreadToken_.load(std::memory_order_acquire);
        const bool onServiceThread = serviceThread != 0 &&
            serviceThread == uml::device::exit_drain_caller();
        const bool quiet = onServiceThread ? false : holdRequests(left());
        std::shared_ptr<Display> display;
        {
            std::lock_guard lock(displayMutex_);
            display = display_;
        }
        const bool framesSettled = !display || display->settleFrames(left());
        if (!venusStopped || !quiet || !framesSettled) {
            std::fprintf(
                stderr,
                "GPU: the host's work was not settled at exit (%s)\n",
                !venusStopped ? "the Venus queues still held work" :
                onServiceThread ? "the exit began on the GPU thread" :
                !quiet ? "requests or renderer still running" :
                         "a presented frame still on the GPU");
        }
    }

    struct InputChannel {
        DescriptorPair descriptors {};
        std::string connectionName;
    };

    [[nodiscard]] static InputChannel makeInputChannel()
    {
        InputChannel channel;
        channel.descriptors = makeInputSocketPair();
        channel.connectionName =
            "fd=" + std::to_string(channel.descriptors[1].get());
        return channel;
    }

    [[nodiscard]] std::unique_ptr<InProcessVhostUserService> makeService()
    {
        return std::make_unique<InProcessVhostUserService>(
            "GPU",
            "uml-gpu",
            InProcessVhostUserService::ServerFactory(
                [this] { return makeServer(); }),
            options_.sharedMemoryRegions,
            requestGate_);
    }

    /*
     * Runs on the service thread. EGL current contexts are thread-local, so
     * the single virglrenderer owner is constructed, used, reset and destroyed
     * on that thread; provider context creation is serialized, while current
     * context and guest submission stay on this one thread. The display is
     * made once, by the first connection on its thread with the guest timer
     * blocked as every worker of it needs, and every later connection borrows
     * it.
     */
    std::unique_ptr<VhostUserServer> makeServer()
    {
        /* Published first, for the exit drain, which learns from it that its
         * own thread is the service's without touching the service that a
         * restart may be replacing (settleForExit). */
        serviceThreadToken_.store(
            uml::device::exit_drain_thread_token(), std::memory_order_release);
#if UML_GPU_STARTUP_TESTING
        testing::startupCheckpoint(testing::StartupFailure::workerEntry);
#endif
#if UML_GPU_SERVICE_TRANSPORT_TESTING
        return testing::makeTransportTestServer();
#else
        std::shared_ptr<Display> display;
        {
            std::lock_guard lock(displayMutex_);
            display = display_;
        }
        if (!display) {
            display = makeGpuDisplay(
                options_.vncBindAddress,
                options_.vncPort,
                options_.vncPassword,
                options_.width,
                options_.height,
                [this](
                    std::span<const uml::input::vnc::VncInputEvent> events) {
                    sendInput(events);
                },
                options_.displayMode,
                options_.nativeView,
                options_.dotsPerInch,
                options_.pointerMode,
                options_.autoResizeGuest,
                options_.offscreen,
                options_.refreshRate);
            /* A client that connects before this is not counted, which a
             * client of a display that was just made cannot tell. */
            display->setClientObserver(options_.clientObserver);
            display->setColourOptions(
                options_.wideColour ? wideRunColourOptions() : options_.colour);
            std::lock_guard lock(displayMutex_);
            display_ = display;
        }
        return makeGpuVhostUserServer(
            std::move(display), options_.vncBindAddress, options_.dotsPerInch,
            false, options_.parkBusyContexts);
#endif
    }

    void sendInput(
        std::span<const uml::input::vnc::VncInputEvent> events) noexcept
    {
        if (options_.inputRedirect) {
            if (!uml::input::vnc::tryDeliver(options_.inputRedirect, events) &&
                !reportedInputFailure_.exchange(
                    true, std::memory_order_relaxed)) {
                std::fputs(
                    "Unable to forward display input to the redirect\n",
                    stderr);
            }
            return;
        }
        const auto bytes = events.size_bytes();
        std::lock_guard lock(inputMutex_);
        if (input_.descriptors[0].get() < 0)
            return;
        const auto sent = ::send(
            input_.descriptors[0].get(), events.data(), bytes, MSG_DONTWAIT);
        if (sent == static_cast<ssize_t>(bytes)) {
            return;
        }
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return;
        }
        if (!reportedInputFailure_.exchange(true, std::memory_order_relaxed)) {
            std::fprintf(
                stderr,
                "Unable to forward display input to UML: %s\n",
                sent < 0 ? std::strerror(errno) : "short datagram");
        }
    }

    InProcessGpuOptions options_;
    /* The channel display input travels on, to the guest that has the other
     * end. Taken by the display's input thread, so it has a lock of its own. */
    std::mutex inputMutex_;
    InputChannel input_;
    std::atomic_bool reportedInputFailure_ {};
    std::shared_ptr<RequestGate> requestGate_ {
        std::make_shared<RequestGate>()};
    /* Whether the connection's guest has said it is ending. */
    std::atomic_bool guestEnded_ {};
    /* This service set the process's background hold (setBackgroundHeld). */
    std::atomic_bool backgroundHeld_ {};
    /* After the gate and the flag it acts on. */
    uml::device::GuestEndRegistration guestEndRegistration_ {
        &Implementation::guestEnded, this};
    mutable std::mutex displayMutex_;
    std::shared_ptr<Display> display_;
    std::mutex connectionMutex_;
    bool stopped_ {};
    /* The service thread's identity (exit_drain_thread_token), from the
     * moment it makes its server until its service is gone: 0 between. Set
     * by that thread and cleared, under connectionMutex_, after the service
     * that ran it has ended and before the next one is made, so a reader
     * needs no lock and never reaches the service through service_. */
    std::atomic<std::uintptr_t> serviceThreadToken_ {};
    /* Last, so the service thread, which forwards input through the members
     * above, is stopped before any of them goes. */
    std::unique_ptr<InProcessVhostUserService> service_;
    /* After the service, so it is unregistered first: a settling that is
     * running ends before anything it reaches goes. */
    uml::device::ExitDrainRegistration exitDrainRegistration_ {
        &Implementation::settleForExit, this};
};

InProcessGpuService::InProcessGpuService(InProcessGpuOptions options)
{
    /* The service starts its thread with the guest timer blocked, and every
     * VNC, virglrenderer and Metal worker started from that thread inherits
     * the mask. */
    VirglRenderer::setDeviceMemoryLimit(options.deviceMemoryLimit);
    VirglRenderer::setRayTracingAllowed(options.allowRayTracing);
    implementation_ =
        std::make_unique<Implementation>(std::move(options));
}

InProcessGpuService::~InProcessGpuService() = default;

uml::platform::UniqueDescriptor InProcessGpuService::takeConnectionDescriptor()
{
    return implementation_->takeConnectionDescriptor();
}

uml::platform::UniqueDescriptor InProcessGpuService::takeInputConnectionDescriptor()
{
    return implementation_->takeInputConnectionDescriptor();
}

void InProcessGpuService::stopConnection() noexcept
{
    implementation_->stopConnection();
}

std::string InProcessGpuService::takeConnectionName()
{
    return implementation_->takeConnectionName();
}

std::string InProcessGpuService::takeInputConnectionName()
{
    return implementation_->takeInputConnectionName();
}

void InProcessGpuService::startNextConnection()
{
    implementation_->startNextConnection();
}

void InProcessGpuService::stop() noexcept
{
    implementation_->stop();
}

bool InProcessGpuService::holdRequests(
    std::chrono::milliseconds budget) noexcept
{
    return implementation_->holdRequests(budget);
}

RequestGate::QuietHold InProcessGpuService::holdRequestsWhenQuiet(
    std::chrono::milliseconds quiet,
    RequestGate::Clock::time_point deadline,
    std::chrono::milliseconds drain) noexcept
{
    return implementation_->holdRequestsWhenQuiet(quiet, deadline, drain);
}

void InProcessGpuService::releaseRequests() noexcept
{
    implementation_->releaseRequests();
}

bool InProcessGpuService::requestsHeld() const noexcept
{
    return implementation_->requestsHeld();
}

std::optional<bool> InProcessGpuService::guestScanoutActive() const noexcept
{
    return implementation_->guestScanoutActive();
}

void InProcessGpuService::captureFrame(
    CaptureGeometry geometry, CaptureCompletion done) noexcept
{
    implementation_->captureFrame(geometry, std::move(done));
}

std::optional<Display::GuestScanoutMode> InProcessGpuService::guestScanoutMode()
    const noexcept
{
    return implementation_->guestScanoutMode();
}

std::size_t InProcessGpuService::heldWaiters(
    std::span<ProcessIdentity> out) const noexcept
{
    return implementation_->heldWaiters(out);
}

std::optional<std::uint16_t> InProcessGpuService::vncPort() const noexcept
{
    return implementation_->vncPort();
}

std::optional<DisplayStatistics> InProcessGpuService::displayStatistics()
    const noexcept
{
    return implementation_->displayStatistics();
}

std::optional<std::uint32_t> InProcessGpuService::displayRefreshRate()
    const noexcept
{
    return implementation_->displayRefreshRate();
}

std::optional<std::uint64_t> InProcessGpuService::memoryRefusals()
    const noexcept
{
    return implementation_->memoryRefusals();
}

std::optional<DeviceMemoryFigures> InProcessGpuService::deviceMemory()
    const noexcept
{
    const auto memory = VirglRenderer::deviceMemory();
    if (!memory)
        return std::nullopt;
    return DeviceMemoryFigures {
        .budgetBytes = memory->budgetBytes,
        .usageBytes = memory->usageBytes,
    };
}

std::optional<GraphicsMemory> InProcessGpuService::graphicsMemory(
    std::size_t maximumHolders,
    std::chrono::milliseconds minimumIdle,
    std::uint64_t minimumBytes) const
{
    return implementation_->graphicsMemory(
        maximumHolders, minimumIdle, minimumBytes);
}

} // namespace uml::gpu
