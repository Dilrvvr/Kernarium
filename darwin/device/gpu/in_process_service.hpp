// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "platform/descriptor.hpp"

#include "context_memory_ledger.hpp"
#include "display.hpp"
#include "shared_memory_regions.hpp"
#include "../vhost_user/request_gate.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace uml::gpu {

struct InProcessGpuOptions {
    DisplayMode displayMode {DisplayMode::vnc};
    std::string vncBindAddress {"127.0.0.1"};
    std::uint16_t vncPort {5900};
    std::string vncPassword;
    std::uint32_t width {1280};
    std::uint32_t height {720};
    std::uint32_t dotsPerInch {};
    uml::input::vnc::PointerMode pointerMode {
        uml::input::vnc::PointerMode::mouse};
    void* nativeView {};
    bool autoResizeGuest {true};
    /* The refresh rate of the one mode the guest sees: 60, or 120 on the iOS
     * native display of a device whose screen can show it
     * (Display::refreshRate). */
    std::uint32_t refreshRate {60};
    /* What the windowless display (DisplayMode::offscreen) presents into. */
    OffscreenDisplayOptions offscreen {};
    /* Where the display's keys and pointer go instead of the guest's
     * touchscreen and side keys, when set: the sink is called on the
     * display's input thread, with the events a VNC or native display sends
     * the touchscreen (uml::input::vnc), and must return promptly. The input
     * endpoint of the connection is then never written to. */
    uml::input::vnc::VncInputSink inputRedirect;
    /* Told how many clients a VNC display has whenever that changes
     * (Display::setClientObserver); a display without clients never calls
     * it. It outlives the display's first client, so it may be called from the
     * display's thread until stop() returns. */
    Display::ClientObserver clientObserver;
    /* Shared with the other backends of the same guest. This service
     * publishes every host-visible blob range it maps there, so a device
     * whose guest names a buffer inside the region can resolve it. */
    std::shared_ptr<uml::virtio::SharedMemoryRegions> sharedMemoryRegions;
    /* The most device memory a Venus guest may allocate, counted against
     * everything the host GPU holds for this process, or zero for no bound. */
    std::uint64_t deviceMemoryLimit {};
    /* Whether the host's Vulkan driver may advertise ray tracing to the guest,
     * on a GPU that has the hardware. */
    bool allowRayTracing {};
    /* Whether the guest orders its graphics work across contexts with
     * explicit fences (an Android guest's EGL native fences), so the service
     * may set aside the commands of a context that holds several unfinished
     * fences and serve the other contexts meanwhile. A guest that relies on
     * the host serving commands in the order it queued them must leave it
     * off (README, "Busy Virgl contexts"). */
    bool parkBusyContexts {};
    /* What the display tells its guest it can show (Display::setColourOptions):
     * the sRGB display unless a test launcher states otherwise. */
    DisplayColourOptions colour {};
    /* The run states W, the wide-colour switch of the application: the display
     * tells its guest the Display P3 gamut and offers it the 10-bit scanout
     * formats (wideRunColourOptions). Without it the display is what `colour`
     * says. */
    bool wideColour{};
};

/* The device memory budget and what the process holds against it. */
struct DeviceMemoryFigures {
    /* The budget, B. */
    std::uint64_t budgetBytes {};
    /* The pool's own count, which the budget refuses by
     * (accountedGpuBytes(), plus the reservations in flight). Memory the
     * host's drivers hold for reuse is in it. */
    std::uint64_t usageBytes {};
};

/* The graphics memory budget and who holds it, at one instant. */
struct GraphicsMemory {
    /* The device memory budget, B; 0 when the process has none. */
    std::uint64_t budgetBytes {};
    /* What the host GPU holds against it, cache the drivers keep for reuse
     * included. */
    std::uint64_t usageBytes {};
    /* What the guest's contexts hold of it (ContextMemoryLedger). */
    std::uint64_t contextBytes {};
    /* Whether a reclaimer in the guest acts on the host's memory reports
     * (Display::guestReclaims): the host's own then stands down. */
    bool guestReclaims {};
    /* The holders that fit the request, largest first. */
    std::vector<ContextMemoryLedger::Holder> holders;
};

/* The GPU of one process's guest, and the display it presents on.
 *
 * The display (the VNC listener and its clients, or the native window or
 * view) and the frame tap belong to the service and last until stop(). The
 * guest's connection does not: it is the Virtio-GPU device, the renderer and
 * every context and resource the guest made, and it lasts as long as that
 * guest. A guest that restarts itself is a new guest on the same machine, so
 * startNextConnection() ends the old connection and opens a fresh one while
 * the display, and what is attached to it, carries on. */
class InProcessGpuService {
public:
    explicit InProcessGpuService(InProcessGpuOptions options);
    ~InProcessGpuService();

    InProcessGpuService(const InProcessGpuService&) = delete;
    InProcessGpuService& operator=(const InProcessGpuService&) = delete;

    /* Transfer each guest endpoint of the current connection exactly once.
     * The service retains only the opposite endpoint used by its worker, so
     * guest closure and numeric descriptor reuse cannot make service teardown
     * close an unrelated file. */
    [[nodiscard]] uml::platform::UniqueDescriptor takeConnectionDescriptor();
    [[nodiscard]] uml::platform::UniqueDescriptor takeInputConnectionDescriptor();
    [[nodiscard]] std::string takeConnectionName();
    [[nodiscard]] std::string takeInputConnectionName();

    /* The guest the connection served has gone. Ends that connection, which
     * resets the device and destroys the renderer with everything the old
     * guest created in it, including its share of the device memory pool, and
     * opens a fresh one for the next guest, whose endpoints can then be
     * taken. The display carries on, cleared until the next
     * guest scans out, and so do the clients on it. Display input that
     * arrives while no connection exists is dropped.
     *
     * The request gate stays closed: a hold in place when the guest restarted
     * holds the new device, which opens it with releaseRequests() like the
     * old one. A hold that discarded the old guest's requests because that
     * guest was ending becomes a plain hold again.
     *
     * The old guest's endpoints are the guest's to close: the service shuts
     * its own ends down whatever the guest has done, and an endpoint left open
     * only holds a descriptor until it is closed. Throws, with the display as
     * it was, when the new connection cannot be opened; the service may then
     * have no connection, and a later call tries again. Throws
     * std::logic_error after stop(). */
    void startNextConnection();
    /* Retires the current device and input channel while keeping the display. */
    void stopConnection() noexcept;

    /* Ends the connection and the display. */
    void stop() noexcept;

    /* Holds back the guest's GPU requests so none reaches the renderer, and
     * with it the host GPU, until releaseRequests(). A request that arrives
     * meanwhile waits in its virtqueue, through any suspend of the guest that
     * disables and re-enables the ring, and runs in order after the release.
     * Returns whether no request was still running after `budget`; the hold
     * is in place either way. Work the renderer already has, fences included,
     * carries on. The application holds before it enters the background, where
     * the host GPU is revoked within seconds.
     *
     * The hold promises that requests wait, which a guest that is ending
     * cannot do: its shutdown drains the rings. When the guest reports its end
     * (device/guest_end/guest_end.hpp) behind a hold, the service completes
     * its waiting and arriving requests as success, with their fences, and
     * runs none, until startNextConnection(). */
    [[nodiscard]] bool holdRequests(
        std::chrono::milliseconds budget) noexcept;
    /* The same hold, taken once the guest's requests have been quiet for
     * `quiet`, or at `deadline` whichever comes first, and reported as which
     * (RequestGate::holdWhenQuiet). The gate stays open until then, so the
     * work the guest is finishing finishes; "quiet" is no request running, no
     * request deferred behind a fence and not yet answered, and none begun or
     * ended for the quiet time. The decision and the closing are one step.
     * `drain` is the wait for a running request that a hold at the limit
     * makes, as `budget` is for holdRequests(). */
    [[nodiscard]] RequestGate::QuietHold holdRequestsWhenQuiet(
        std::chrono::milliseconds quiet,
        RequestGate::Clock::time_point deadline,
        std::chrono::milliseconds drain) noexcept;
    void releaseRequests() noexcept;
    [[nodiscard]] bool requestsHeld() const noexcept;

    /* Whether the guest has its primary scanout on: an Android guest whose
     * screen is off has none (Display::guestScanoutActive). Any thread; it
     * does not depend on the request gate, so it answers while requests are
     * held, but only a guest whose requests ran has set or cleared it. Nothing
     * before the display exists, which the first connection makes. */
    [[nodiscard]] std::optional<bool> guestScanoutActive() const noexcept;

    /* Captures the newest frame of the guest's display as a PNG file
     * (Display::captureFrame) and completes `done` exactly once, never inside
     * this call: with `noGuest` while no display exists, and with `gpuHeld`
     * while requests are held, or when they are held before the capture's GPU
     * work begins (the request gate owns that rule, capture_admission.hpp).
     * Any thread. */
    void captureFrame(CaptureGeometry geometry, CaptureCompletion done) noexcept;

    /* The size in pixels of the guest's primary scanout: the area a
     * display's pointer position is relative to (Display::guestScanoutMode).
     * Any thread, and nothing while the guest has no scanout, before the
     * display exists and once stop() has let it go. */
    [[nodiscard]] std::optional<Display::GuestScanoutMode> guestScanoutMode()
        const noexcept;

    /* The display's frame counters (Display::statistics): the frames the guest
     * offered and the frames that reached the screen, since the display was
     * made, which a guest that restarts does not reset. The display counts
     * them as it presents, whether or not anyone reads them, so asking costs
     * the call alone. Any thread, whether or not requests are held. Nothing
     * once stop() has let the display go. */
    [[nodiscard]] std::optional<DisplayStatistics> displayStatistics()
        const noexcept;

    /* The rate the host granted the display's mode (Display::refreshRate): 60,
     * or 120 for a run granted the 120 Hz display. Nothing once stop() has let
     * the display go. Any thread. */
    [[nodiscard]] std::optional<std::uint32_t> displayRefreshRate()
        const noexcept;

    /* How many times the device answered the guest that the host GPU had no
     * room for an allocation, since the display was made (a guest that
     * restarts does not reset it). Only an answer the guest received counts:
     * a refusal the host reclaimed and retried past does not. Any thread,
     * whether or not requests are held. Nothing once stop() has let the
     * display go. */
    [[nodiscard]] std::optional<std::uint64_t> memoryRefusals() const noexcept;

    /* The device memory budget and what the process holds against it, while a
     * renderer with a budget runs; nothing without one. It reads the pool's
     * counters, about 0.1 ms, and waits for no request: any thread, whether or
     * not requests are held. */
    [[nodiscard]] std::optional<DeviceMemoryFigures> deviceMemory()
        const noexcept;

    /* The device memory budget, what the process holds against it and what
     * the guest's contexts hold of that, with the `maximumHolders` largest
     * holders (a guest process, or a context the host cannot tell the process
     * of) that hold at least `minimumBytes` and have been quiet for at least
     * `minimumIdle`. It reads counters and sums nothing, about 0.1 ms, and
     * waits for no request: any thread, whether or not requests are held.
     * Nothing once stop() has let the display go. The budget and the usage
     * are zero while no renderer has one. */
    [[nodiscard]] std::optional<GraphicsMemory> graphicsMemory(
        std::size_t maximumHolders,
        std::chrono::milliseconds minimumIdle,
        std::uint64_t minimumBytes) const;

    /* The guest processes that have a request waiting behind the closed gate:
     * the owners the ledger knows of the contexts the gate names (the
     * transport notes a context when the device leaves one of its requests
     * unanswered, and forgets it when the context is destroyed), each process
     * once. Writes up to `out.size()` of them and returns how many; none while
     * the gate is open, and when no process can be named (a guest kernel
     * without the process naming). It reads counters, waits for no request
     * and may be called from any thread, whether or not requests are held. */
    [[nodiscard]] std::size_t heldWaiters(
        std::span<ProcessIdentity> out) const noexcept;

    /* The port a VNC display listens on, or nothing for any other display. */
    [[nodiscard]] std::optional<std::uint16_t> vncPort() const noexcept;

private:
    class Implementation;
    std::unique_ptr<Implementation> implementation_;
};

} // namespace uml::gpu
