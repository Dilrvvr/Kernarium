// SPDX-License-Identifier: GPL-2.0-or-later
#include "KernariumRestartLoop.hpp"
#include "emulator_test_support.hpp"
#include "in_process_service.hpp"
#include "kernel_threads.hpp"
#include "refused_device_run.hpp"
#include "runtime/context.hpp"
#include "vhost_user_protocol.hpp"

#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <semaphore>

namespace {

using namespace std::chrono_literals;
using uml::platform::UniqueDescriptor;
using uml::testing::require;
namespace protocol = uml::gpu::protocol;

pthread_t old_thread;
std::binary_semaphore release_thread{0};
unsigned entries;

void *old_kernel_thread(void *)
{
	require(release_thread.try_acquire_for(10s), "the old thread was not released");
	return nullptr;
}

int kernel(int argc, char *const argv[], char *const[])
{
	constexpr std::string_view prefix{"virtio_uml.device=fd="};
	require(argc > 1, "the kernel did not receive its arguments");
	const std::string_view device{argv[1]};
	require(device.starts_with(prefix), "the kernel did not receive its device");
	const UniqueDescriptor socket{std::atoi(device.data() + prefix.size())};
	if (++entries == 1) {
		require(uml::runtime::kernel_pthread_create(
			&old_thread, nullptr, old_kernel_thread, nullptr) == 0);
		uml::emulator::testing::report_guest_shutdown(
			uml::runtime::GuestShutdownKind::restart, "");
		return 0;
	}
	const protocol::VhostHeader request{
		.request = static_cast<std::uint32_t>(protocol::VhostRequest::getFeatures),
		.flags = protocol::vhostUserVersion,
		.size = 0};
	require(send(socket.get(), &request, sizeof(request), MSG_NOSIGNAL) ==
		sizeof(request), "could not send a request over the retried endpoint");
	std::array<std::byte, sizeof(protocol::VhostHeader) + sizeof(std::uint64_t)>
		reply{};
	for (std::size_t received = 0; received < reply.size();) {
		pollfd event{.fd = socket.get(), .events = POLLIN, .revents = 0};
		require(poll(&event, 1, 1000) == 1, "the retried device did not answer");
		const auto size = recv(socket.get(), reply.data() + received,
			reply.size() - received, MSG_DONTWAIT);
		require(size > 0, "the retried device closed its socket");
		received += static_cast<std::size_t>(size);
	}
	protocol::VhostHeader header{};
	std::memcpy(&header, reply.data(), sizeof(header));
	require(header.request == request.request &&
		header.flags == (protocol::vhostUserVersion | protocol::vhostUserReply) &&
		header.size == sizeof(std::uint64_t), "invalid reply from the retried device");
	uml::emulator::testing::report_guest_shutdown(
		uml::runtime::GuestShutdownKind::power_off, "");
	return 0;
}

enum class Construction { normal, stop, invalid };

class Launch final : public kernarium::restart::Machine {
public:
	explicit Launch(Construction construction = Construction::normal)
		: construction_{construction}
	{
		int sockets[2]{};
		require(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
		channel_.reset(sockets[0]);
		console_peer_.reset(sockets[1]);
	}

	bool startBoot(unsigned restarts, bool retry) override
	{
		require(!service_, "a retry did not retire the previous service");
		service_ = uml::console::makeInProcessService(channel_.get(), "test");
		arguments_ = {"uml-test", "--execution-engine=gadgets"};
		uml::emulator::StartDescriptors pending;
		pending.append_virtio(arguments_, service_->takeConnectionDescriptor(), 3);
		if (construction_ != Construction::normal || (restarts == 1 && !retry)) {
			int sockets[2]{};
			require(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
			refused_peer_.reset(sockets[0]);
			pending.append_virtio(arguments_, UniqueDescriptor{sockets[1]}, 3);
		}
		if (construction_ == Construction::invalid)
			return false;
		descriptors_ = std::move(pending);
		stop_ = construction_ == Construction::stop;
		return true;
	}

	int enter() override
	{
		std::vector<const char *> argv;
		for (const auto &argument : arguments_)
			argv.push_back(argument.c_str());
		const int result = uml::emulator::run_with_descriptors(
			emulator_.get(), argv.size(), argv.data(), nullptr, std::move(descriptors_));
		if (result == -UML_EMULATOR_RUNTIME_ERROR) {
			require(uml::testing::peer_closed(refused_peer_.get()),
				"the hand-back refusal retained its endpoint");
			++refusals;
		}
		return result;
	}

	bool runEnd(kernarium::restart::RunEnd &end) override
	{
		uml_emulator_run_end info{.struct_size = sizeof(info)};
		require(uml_emulator_get_run_end(emulator_.get(), &info) == UML_EMULATOR_OK);
		using Kind = kernarium::restart::RunEnd::Kind;
		end.kind = info.kind == UML_EMULATOR_RUN_END_RESTART ? Kind::restart :
			Kind::powerOff;
		return true;
	}

	void stopBoot() noexcept override
	{
		service_.reset();
		descriptors_ = {};
	}

	bool constructionEndpointClosed() const
	{
		return uml::testing::peer_closed(refused_peer_.get());
	}
	bool startRefusedForMemory() noexcept override { return false; }
	void resetLink() noexcept override {}
	bool stopRequested() noexcept override { return stop_; }
	bool bootHeld() noexcept override { return false; }
	void waitWhileHeld(std::chrono::milliseconds) override {}
	void pause(std::chrono::milliseconds) override
	{
		require(!service_, "the refused device remained live during backoff");
		release_thread.release();
		require(pthread_join(old_thread, nullptr) == 0);
	}
	kernarium::restart::Clock::time_point now() noexcept override
	{
		return kernarium::restart::Clock::now();
	}
	void say(const std::string &) noexcept override {}
	void restarting(unsigned) noexcept override {}
	bool consoleAnswers() noexcept override { return true; }
	void booted(unsigned, bool) noexcept override {}

	unsigned refusals{};

private:
	Construction construction_;
	bool stop_{};
	UniqueDescriptor channel_;
	UniqueDescriptor console_peer_;
	UniqueDescriptor refused_peer_;
	uml::testing::Emulator emulator_{uml::testing::make_emulator(kernel)};
	std::unique_ptr<uml::gpu::InProcessVhostUserService> service_;
	uml::emulator::StartDescriptors descriptors_;
	std::vector<std::string> arguments_;
};

} // namespace

int main()
{
	{
		Launch cancelled{Construction::stop};
		require(kernarium::restart::run(cancelled) == 0 &&
			entries == 0 && cancelled.constructionEndpointClosed(),
			"cancelling boot construction leaked a device endpoint");
	}
	{
		Launch invalid{Construction::invalid};
		require(kernarium::restart::run(invalid) == -UML_EMULATOR_RUNTIME_ERROR &&
			entries == 0 && invalid.constructionEndpointClosed(),
			"construction refusal retained a device endpoint");
	}
	Launch retry;
	require(kernarium::restart::run(retry) == 0 &&
		retry.refusals == 1 && entries == 2,
		"the restart did not pass from hand-back refusal to device exchange");
}
