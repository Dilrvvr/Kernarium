// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The in-process service's part of the exit drain: the threads a service
 * starts do not take the signals that end the process, and an exit that
 * began on the service's own thread (a fault in the renderer or the driver)
 * is not waited for from that thread.
 *
 * The service is the shipped one with the transport test device in place of
 * the renderer: no GPU is used. The drain is once per process, so each
 * exit runs in a child of this executable.
 */
#include "exit_drain.hpp"
#include "gpu_test_support.hpp"
#include "in_process_service.hpp"
#include "in_process_service_testing.hpp"
#include "in_process_vhost_user_service.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <poll.h>
#include <pthread.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace uml::gpu::testing {
namespace {

using namespace std::chrono_literals;

InProcessGpuOptions serviceOptions()
{
    InProcessGpuOptions options;
    options.vncPort = 0;
    options.width = 64;
    options.height = 64;
    return options;
}

/* What the shipped service does with the thread it starts, which every
 * in-process device service starts through the same class. */
void everyServiceThreadBlocksTheSignalsThatEndTheProcess()
{
    {
        InProcessGpuService service {serviceOptions()};
        require(
            transportTestServiceBlockedSignals() == 5,
            "the GPU service thread leaves a signal that ends the process, "
            "or the guest's timer, unblocked");
        service.stop();
    }
    InProcessVhostUserService other {
        "test",
        "uml-test",
        InProcessVhostUserService::ServerFactory(
            [] { return makeTransportTestServer(); })};
    require(
        transportTestServiceBlockedSignals() == 5,
        "an in-process device service thread leaves a signal that ends the "
        "process, or the guest's timer, unblocked");
    require(
        other.threadToken() == transportTestServiceThread(),
        "the service does not know its own thread");
    other.stop();
}

/* The drain's answer, written by the handler that began it. */
int drainReport[2] = {-1, -1};

struct DrainReport {
    int outcome;
    long elapsedMilliseconds;
};

void beginTheDrain(int) noexcept
{
    const auto begun = std::chrono::steady_clock::now();
    DrainReport report {};
    report.outcome = static_cast<int>(
        uml::device::drain_before_exit(5000ms));
    report.elapsedMilliseconds = static_cast<long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - begun).count());
    (void)::write(drainReport[1], &report, sizeof(report));
}

/* Once the service is serving, a hold waits for its thread to run the
 * device's notice: the case a hold that cannot be noticed would ignore. */
void waitUntilAHoldIsNoticed(InProcessGpuService& service)
{
    bool noticed = false;
    for (unsigned attempt = 0; attempt < 500 && !noticed; ++attempt) {
        (void)service.holdRequests(100ms);
        noticed = transportTestHoldNotices() != 0;
        service.releaseRequests();
        if (!noticed)
            std::this_thread::sleep_for(10ms);
    }
    require(noticed, "the service never noticed a hold");
    require(!service.requestsHeld());
}

/* `venusLeft`: the driver's stop reports work it could not wait for.
 * `restarts`: the guest has been restarted that many times first, so the
 * thread the drain must know is the last service's. */
[[noreturn]] void runExitDrainOn(
    const bool serviceThread,
    const bool venusLeft = false,
    const unsigned restarts = 0)
{
    require(::pipe(drainReport) == 0);
    require(uml::device::start_exit_drain());
    transportTestExitStopResult(venusLeft ? ETIMEDOUT : 0);
    transportTestWantsHoldNotice(true);
    InProcessGpuService service {serviceOptions()};
    for (unsigned restart = 0; restart < restarts; ++restart)
        service.startNextConnection();
    UniqueDescriptor transport {descriptorFromName(service.takeConnectionName())};
    UniqueDescriptor input {descriptorFromName(service.takeInputConnectionName())};
    waitUntilAHoldIsNoticed(service);
    const unsigned noticesBefore = transportTestHoldNotices();
    require(transportTestExitStops() == 0);

    struct sigaction action {};
    action.sa_handler = beginTheDrain;
    sigemptyset(&action.sa_mask);
    require(::sigaction(SIGUSR1, &action, nullptr) == 0);
    /* The signal stands for what begins the drain on a thread: on the
     * service's own, a fault in the renderer or the driver; on the main
     * thread, a termination signal, which the host's own threads leave to
     * it. */
    const auto target = serviceThread ?
        reinterpret_cast<pthread_t>(transportTestServiceThread()) :
        ::pthread_self();
    require(::pthread_kill(target, SIGUSR1) == 0);

    pollfd wait {drainReport[0], POLLIN, 0};
    require(::poll(&wait, 1, 15000) == 1, "the drain never ended");
    DrainReport report {};
    require(::read(drainReport[0], &report, sizeof(report)) ==
        static_cast<ssize_t>(sizeof(report)));
    require(
        report.outcome == static_cast<int>(uml::device::ExitDrainOutcome::settled),
        "the exit drain did not settle");
    require(
        report.elapsedMilliseconds < 2000,
        serviceThread ?
            "the drain that began on the service thread waited for that "
            "thread, which stands in its handler" :
            "the drain of a service whose thread is free was not prompt");
    /* The Venus queues were closed to the guest once, before the hold, on
     * either thread, with no more than half of the drain's time. */
    require(
        transportTestExitStops() == 1,
        "the exit drain did not stop the Venus queues exactly once");
    require(
        transportTestNoticesAtExitStop() == noticesBefore,
        "the exit drain held the requests before it stopped the guest's Venus "
        "intake");
    require(
        transportTestExitStopBudget() > 0ms &&
            transportTestExitStopBudget() <= 2500ms,
        "the Venus stop did not get a share of the drain's time that leaves "
        "the rest to the hold");
    /* On the service's thread nothing was held (the hold cannot finish); on
     * the main thread the service held its requests, as a hold does. */
    require(
        service.requestsHeld() == !serviceThread,
        serviceThread ?
            "the service held its requests although its thread was lost" :
            "the service did not hold its requests for the drain");
    service.stop();
    std::_Exit(EXIT_SUCCESS);
}

/* A guest restart replaces the service (stopConnection(),
 * startNextConnection()) while an exit drain asks whether the exit began on
 * the service's thread: the drain reads no member that the restart is
 * writing. The window is a few instructions wide, so a plain build rarely
 * sees a failure; a thread-sanitizer build of this program reports the race
 * at once. */
[[noreturn]] void runExitDrainDuringRestarts()
{
    require(::pipe(drainReport) == 0);
    require(uml::device::start_exit_drain());
    transportTestExitStopResult(0);
    InProcessGpuService service {serviceOptions()};
    std::atomic_bool stopRestarting {};
    std::atomic<unsigned> restarts {};
    std::thread restarter([&] {
        while (!stopRestarting.load(std::memory_order_acquire)) {
            try {
                service.startNextConnection();
            } catch (...) {
                return;
            }
            restarts.fetch_add(1, std::memory_order_acq_rel);
        }
    });
    for (unsigned attempt = 0;
         attempt < 2000 && restarts.load(std::memory_order_acquire) < 20;
         ++attempt)
        std::this_thread::sleep_for(10ms);
    require(restarts.load(std::memory_order_acquire) >= 20, "no restarts");

    struct sigaction action {};
    action.sa_handler = beginTheDrain;
    sigemptyset(&action.sa_mask);
    require(::sigaction(SIGUSR1, &action, nullptr) == 0);
    require(::pthread_kill(::pthread_self(), SIGUSR1) == 0);

    pollfd wait {drainReport[0], POLLIN, 0};
    const bool ended = ::poll(&wait, 1, 15000) == 1;
    stopRestarting.store(true, std::memory_order_release);
    restarter.join();
    require(ended, "the drain during restarts never ended");
    DrainReport report {};
    require(::read(drainReport[0], &report, sizeof(report)) ==
        static_cast<ssize_t>(sizeof(report)));
    require(
        report.outcome == static_cast<int>(uml::device::ExitDrainOutcome::settled),
        "the exit drain beside a restarting service did not settle");
    require(
        transportTestExitStops() == 1,
        "the exit drain did not stop the Venus queues exactly once");
    service.stop();
    std::_Exit(EXIT_SUCCESS);
}

void exitDrainChild(const char* executable, const char* mode)
{
    const pid_t child = launchChild(executable, mode);
    const int status = waitForChild(child, 90s);
    require(WIFEXITED(status), "the exit drain child did not end by itself");
    require(WEXITSTATUS(status) == EXIT_SUCCESS, mode);
}

} // namespace
} // namespace uml::gpu::testing

int main(int argc, char* argv[])
{
    using namespace uml::gpu::testing;
    if (argc == 2) {
        if (std::strcmp(argv[1], "--exit-drain-on-main-thread-child") == 0)
            runExitDrainOn(false);
        if (std::strcmp(argv[1], "--exit-drain-on-service-thread-child") == 0)
            runExitDrainOn(true);
        if (std::strcmp(argv[1], "--exit-drain-with-venus-work-left-child") == 0)
            runExitDrainOn(false, true);
        if (std::strcmp(argv[1], "--exit-drain-on-restarted-service-thread-child") == 0)
            runExitDrainOn(true, false, 3);
        if (std::strcmp(argv[1], "--exit-drain-during-restarts-child") == 0)
            runExitDrainDuringRestarts();
        return EXIT_FAILURE;
    }
    if (argc != 1)
        return EXIT_FAILURE;
    everyServiceThreadBlocksTheSignalsThatEndTheProcess();
    exitDrainChild(argv[0], "--exit-drain-on-main-thread-child");
    exitDrainChild(argv[0], "--exit-drain-on-service-thread-child");
    /* Work that the stop could not wait for does not keep the drain from
     * holding the requests and settling the rest. */
    exitDrainChild(argv[0], "--exit-drain-with-venus-work-left-child");
    /* A restarted service's thread is still known as the service's. */
    exitDrainChild(argv[0], "--exit-drain-on-restarted-service-thread-child");
    /* A drain that runs while the guest restarts reads nothing the restart
     * writes: each child is one drain, so several make the race likely. */
    for (unsigned child = 0; child < 6; ++child)
        exitDrainChild(argv[0], "--exit-drain-during-restarts-child");
    std::puts("GPU in-process service exit tests passed");
    return 0;
}
