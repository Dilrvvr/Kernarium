// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The end of a process stops its device services at one bound
 * (InProcessVhostUserService::requestStop and joinBefore): the services are
 * asked together, a thread that ends is joined, and a thread whose device does
 * not return is detached at the bound instead of waited for. The detached
 * thread keeps what it uses alive, so ending it later, or destroying the
 * service object at once, harms nothing.
 */
#include "gpu_test_support.hpp"
#include "in_process_vhost_user_service.hpp"
#include "vhost_user_device.hpp"
#include "vhost_user_server.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using uml::gpu::InProcessVhostUserService;
using uml::gpu::VhostUserServer;
using uml::testing::require;

/* A device that queues nothing, whose destruction on the service thread waits
 * until the test lets it go: a driver call that does not return. */
class StuckAtTheEndDevice final : public uml::virtio::VhostUserDevice {
public:
    struct Gate {
        std::atomic<bool> release {false};
        std::atomic<bool> ended {false};
    };

    explicit StuckAtTheEndDevice(std::shared_ptr<Gate> gate) : gate_(std::move(gate)) {}
    ~StuckAtTheEndDevice() override
    {
        while (!gate_->release.load())
            std::this_thread::sleep_for(2ms);
        gate_->ended.store(true);
    }

    [[nodiscard]] const char* name() const noexcept override { return "stuck-at-the-end"; }
    [[nodiscard]] std::uint64_t features() const noexcept override { return 0; }
    [[nodiscard]] std::size_t queueCount() const noexcept override { return 1; }
    [[nodiscard]] std::vector<std::uint8_t> configuration() const override { return {}; }
    void writeConfiguration(std::uint32_t, std::uint32_t, std::span<const std::uint8_t>) override {}
    [[nodiscard]] uml::virtio::VhostUserQueueResult processQueue(
        std::uint32_t, std::uint64_t, std::span<const std::uint8_t>, std::size_t) override
    {
        return {};
    }
    void reset() noexcept override {}

private:
    std::shared_ptr<Gate> gate_;
};

std::unique_ptr<InProcessVhostUserService> makeService(const std::shared_ptr<StuckAtTheEndDevice::Gate>& gate)
{
    return std::make_unique<InProcessVhostUserService>("exit-test", "uml-exit-test",
        InProcessVhostUserService::DeviceFactory(
            [gate] { return std::make_unique<StuckAtTheEndDevice>(gate); }));
}

void aServiceThatEndsIsJoined()
{
    auto gate = std::make_shared<StuckAtTheEndDevice::Gate>();
    gate->release.store(true);
    auto service = makeService(gate);
    service->requestStop();
    require(service->joinBefore(std::chrono::steady_clock::now() + 5s), "an ending service is joined");
    require(gate->ended.load(), "the device ended on its thread before the join returned");
    service->stop();
}

void aServiceThatDoesNotReturnEndsTheWaitAtTheBound()
{
    auto gate = std::make_shared<StuckAtTheEndDevice::Gate>();
    auto service = makeService(gate);
    const auto start = std::chrono::steady_clock::now();
    service->requestStop();
    const bool ended = service->joinBefore(start + 300ms);
    const auto took = std::chrono::steady_clock::now() - start;
    require(!ended, "a stuck device has not ended at the bound");
    require(took >= 290ms, "the wait lasts for its bound");
    require(took < 3s, "the wait ends at its bound, not with the device");

    /* The detached thread is not waited for again, and the object may go. */
    const auto second = std::chrono::steady_clock::now();
    service->stop();
    service.reset();
    require(std::chrono::steady_clock::now() - second < 1s,
        "a stop or the destructor after the bound does not wait for the thread");

    gate->release.store(true);
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!gate->ended.load() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(5ms);
    require(gate->ended.load(), "the detached thread ends its device once it is let go");
}

void severalServicesShareOneBound()
{
    constexpr int count = 4;
    std::vector<std::shared_ptr<StuckAtTheEndDevice::Gate>> gates;
    std::vector<std::unique_ptr<InProcessVhostUserService>> services;
    for (int index = 0; index < count; ++index) {
        gates.push_back(std::make_shared<StuckAtTheEndDevice::Gate>());
        services.push_back(makeService(gates.back()));
    }
    const auto start = std::chrono::steady_clock::now();
    const auto deadline = start + 400ms;
    for (auto& service : services)
        service->requestStop();
    int left = 0;
    for (auto& service : services)
        if (!service->joinBefore(deadline))
            ++left;
    const auto took = std::chrono::steady_clock::now() - start;
    require(left == count, "every stuck service is reported");
    require(took < 2s, "the stuck services share one bound, not one each");
    for (auto& gate : gates)
        gate->release.store(true);
    for (auto& gate : gates) {
        const auto limit = std::chrono::steady_clock::now() + 5s;
        while (!gate->ended.load() && std::chrono::steady_clock::now() < limit)
            std::this_thread::sleep_for(5ms);
        require(gate->ended.load(), "each detached thread ends once it is let go");
    }
}

} // namespace

int main()
{
    uml::testing::failure_output = stdout;
    aServiceThatEndsIsJoined();
    aServiceThatDoesNotReturnEndsTheWaitAtTheBound();
    severalServicesShareOneBound();
    std::puts("vhost-user service exit ok");
    return 0;
}
