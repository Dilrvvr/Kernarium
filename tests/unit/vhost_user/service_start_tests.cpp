// SPDX-License-Identifier: GPL-2.0-or-later

#include "held_request_harness.hpp"
#include "in_process_vhost_user_service.hpp"
#include "vhost_user_server_testing.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <future>
#include <memory>
#include <poll.h>
#include <pthread.h>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <unistd.h>

namespace {

using namespace std::chrono_literals;
using uml::gpu::InProcessVhostUserService;
using uml::testing::require;
using uml::testing::requireSyscall;
using uml::virtio::held_request_harness::HoldingDevice;

auto makeDevice() {
    return std::make_unique<HoldingDevice>(HoldingDevice::Options{});
}

void expectReports(int fd) {
    constexpr std::string_view expected =
        "held (uml-start-test) service still starting after 30 s\n"
        "held (uml-start-test) service still starting after 60 s\n";
    std::array<char, expected.size()> output{};
    std::size_t received = 0;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (received < output.size()) {
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        require(remaining > 0ms, "startup report deadline expired");
        pollfd readable{fd, POLLIN, 0};
        require(::poll(&readable, 1, static_cast<int>(remaining.count())) == 1,
            "missing startup report");
        const auto count = ::read(fd, output.data() + received, output.size() - received);
        requireSyscall(count > 0, "reading startup reports");
        received += static_cast<std::size_t>(count);
    }
    require(std::string_view(output.data(), output.size()) == expected,
        "startup reports must name the service and each elapsed period");
}

void expectFailureWithFullPipe(int fd) {
    const int flags = ::fcntl(fd, F_GETFL);
    requireSyscall(flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0,
        "setting nonblocking mode to fill the capture pipe");
    std::array<char, 4096> filler{};
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    ssize_t written;
    do {
        require(std::chrono::steady_clock::now() < deadline, "capture pipe did not fill");
        written = ::write(fd, filler.data(), filler.size());
    } while (written > 0);
    require(written < 0 && errno == EAGAIN, "the capture pipe must be full");
    requireSyscall(::fcntl(fd, F_SETFL, flags) == 0, "restoring blocking pipe mode");
    pollfd writable{fd, POLLOUT, 0};
    require(::poll(&writable, 1, 0) == 0, "the full capture pipe must be unwritable");

    std::promise<void> entered;
    auto started = entered.get_future();
    std::promise<void> release;
    auto released = release.get_future();
    std::packaged_task<std::string()> start([&] {
        try {
            InProcessVhostUserService service{"full", "uml-start-test",
                InProcessVhostUserService::DeviceFactory([&]() -> std::unique_ptr<HoldingDevice> {
                    entered.set_value();
                    require(released.wait_for(5s) == std::future_status::ready);
                    throw std::runtime_error("factory failed with stderr full");
                })};
        } catch (const std::runtime_error& error) {
            return std::string(error.what());
        }
        return std::string{};
    });
    auto result = start.get_future();
    std::thread starter(std::move(start));
    require(started.wait_for(5s) == std::future_status::ready, "factory did not enter");
    std::this_thread::sleep_for(100ms);
    release.set_value();
    require(result.wait_for(2s) == std::future_status::ready,
        "service failure waited for the full stderr pipe");
    require(result.get() == "factory failed with stderr full", "service exception changed");
    starter.join();
}

std::atomic<int> terminationSignals{0};

void countTermination(int) noexcept {
    terminationSignals.fetch_add(1, std::memory_order_release);
}

/* The service thread does not take the signals that end the process, and the
 * thread that makes the service does, as soon as the service thread exists: the
 * device's factory may take seconds (the encoder's waits for its capability
 * discovery), and a signal in that time is not held back until it is done. */
void aTerminationSignalIsAnsweredWhileTheServiceStarts() {
    struct sigaction action{};
    action.sa_handler = countTermination;
    sigemptyset(&action.sa_mask);
    struct sigaction previous{};
    requireSyscall(::sigaction(SIGTERM, &action, &previous) == 0, "installing the handler");

    std::promise<void> entered;
    auto enteredFuture = entered.get_future();
    std::atomic<bool> answeredBeforeTheDevice{false};
    const auto makeSlowDevice = [&] {
        entered.set_value();
        const auto until = std::chrono::steady_clock::now() + 3s;
        while (terminationSignals.load(std::memory_order_acquire) == 0 &&
            std::chrono::steady_clock::now() < until)
            std::this_thread::sleep_for(2ms);
        answeredBeforeTheDevice.store(terminationSignals.load(std::memory_order_acquire) != 0);
        return makeDevice();
    };
    std::thread starter([&] {
        InProcessVhostUserService service{"signalled", "uml-start-test", makeSlowDevice};
        require(service.takeConnectionDescriptor().get() >= 0, "signalled service did not start");
    });
    require(enteredFuture.wait_for(5s) == std::future_status::ready, "factory did not enter");
    requireSyscall(::pthread_kill(starter.native_handle(), SIGTERM) == 0, "signalling the starter");
    starter.join();
    requireSyscall(::sigaction(SIGTERM, &previous, nullptr) == 0, "restoring the handler");
    require(answeredBeforeTheDevice.load(), "a termination signal waited for the service to start");
    require(terminationSignals.load() == 1, "the termination signal was not answered once");
}

} // namespace

int main() {
    uml::testing::failure_output = stdout;
    int channel[2];
    requireSyscall(::pipe(channel) == 0, "opening stderr capture");
    uml::gpu::UniqueDescriptor readEnd{channel[0]};
    uml::gpu::UniqueDescriptor writeEnd{channel[1]};
    uml::gpu::UniqueDescriptor saved{::dup(STDERR_FILENO)};
    requireSyscall(saved.get() >= 0, "saving stderr");
    requireSyscall(::dup2(writeEnd.get(), STDERR_FILENO) == STDERR_FILENO, "capturing stderr");

    {
        InProcessVhostUserService immediate{"immediate", "uml-start-test", makeDevice};
        pollfd readable{readEnd.get(), POLLIN, 0};
        require(::poll(&readable, 1, 0) == 0, "an immediate start reported a stall");
    }

    uml::gpu::testing::setStartupReportInterval(20ms);
    std::promise<void> release;
    auto released = release.get_future();
    const auto makeHeldDevice = [&] {
        require(released.wait_for(10s) == std::future_status::ready, "service was not released");
        return makeDevice();
    };
    std::thread starter([&] {
        InProcessVhostUserService held{"held", "uml-start-test", makeHeldDevice};
        require(held.takeConnectionDescriptor().get() >= 0, "held service did not start");
    });
    expectReports(readEnd.get());
    release.set_value();
    starter.join();

    expectFailureWithFullPipe(writeEnd.get());
    aTerminationSignalIsAnsweredWhileTheServiceStarts();
    requireSyscall(::dup2(saved.get(), STDERR_FILENO) == STDERR_FILENO, "restoring stderr");
}
