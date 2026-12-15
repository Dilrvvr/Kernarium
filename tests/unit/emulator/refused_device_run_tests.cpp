// SPDX-License-Identifier: GPL-2.0-or-later
#include "emulator_test_support.hpp"
#include "in_process_service.hpp"
#include "refused_device_run.hpp"

#include <array>
#include <cstdio>
#include <fcntl.h>
#include <memory>
#include <string>
#include <string_view>

namespace {

using uml::platform::UniqueDescriptor;
using uml::testing::make_emulator;
using uml::testing::open_descriptor_count;
using uml::testing::refused_device_run;
using uml::testing::require;

int guest_descriptor = -1;
int replacement_source = -1;
std::string expected_argument;
int entries;

int kernel(int argc, char *const argv[], char *const[])
{
	++entries;
	require(argc > 1 && std::string_view{argv[1]} == expected_argument,
		"the vhost-user argument changed before kernel entry");
	require(fcntl(guest_descriptor, F_GETFD) >= 0,
		"the kernel's vhost-user endpoint was already closed");
	require(close(guest_descriptor) == 0 &&
			dup2(replacement_source, guest_descriptor) == guest_descriptor,
		"could not reuse the descriptor number closed by the kernel");
	return 126;
}

void service_endpoints_close_on_refusal(uml_emulator *emulator, int channel)
{
	constexpr std::size_t device_count = 9;
	const int before = open_descriptor_count();
	int status = -1;
	{
		std::array<std::unique_ptr<uml::gpu::InProcessVhostUserService>,
			device_count> services;
		uml::emulator::StartDescriptors descriptors;
		std::vector<std::string> device_arguments{
			"uml-test", "--execution-engine=invalid"};
		for (std::size_t index = 0; index < device_count; ++index) {
			services[index] = uml::console::makeInProcessService(
				channel, "test");
			descriptors.append_virtio(device_arguments,
				services[index]->takeConnectionDescriptor(), 3);
		}
		std::vector<const char *> arguments;
		for (const auto &argument : device_arguments)
			arguments.push_back(argument.c_str());
		status = uml::emulator::run_with_descriptors(emulator,
			arguments.size(), arguments.data(), nullptr, std::move(descriptors));
	}
	const int after = open_descriptor_count();
	std::printf("refused service start: status %d, descriptor delta %+d\n",
		status, after - before);
	std::fflush(stdout);
	require(status == -UML_EMULATOR_INVALID_ARGUMENT && entries == 0,
		"the invalid-engine launch reached its kernel");
	require(after == before, "a refused start leaked service socket endpoints");
}

void kernel_owns_endpoints_from_entry(uml_emulator *emulator)
{
	int sockets[2]{};
	require(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0,
		"could not open the vhost-user socketpair");
	UniqueDescriptor peer{sockets[0]};
	replacement_source = peer.get();
	guest_descriptor = sockets[1];
	expected_argument = uml::gpu::virtioDeviceArgument(
		"fd=" + std::to_string(guest_descriptor), 3);
	const char *arguments[]{"uml-test", expected_argument.c_str(),
		"--execution-engine=gadgets"};
	uml::emulator::StartDescriptors descriptors;
	descriptors.add(UniqueDescriptor{guest_descriptor});
	require(uml::emulator::run_with_descriptors(emulator, 3, arguments,
			nullptr, std::move(descriptors)) == 126 &&
			entries == 1,
		"the kernel's return status was changed or entry was skipped");
	UniqueDescriptor replacement{guest_descriptor};
	require(fcntl(replacement.get(), F_GETFD) >= 0,
		"run cleanup closed a descriptor reused after kernel entry");
}

void argument_text_does_not_transfer_a_socket(uml_emulator *emulator)
{
	int sockets[2]{};
	require(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
	const UniqueDescriptor peer{sockets[0]};
	const UniqueDescriptor borrowed{sockets[1]};
	const auto text = "virtio_uml.device=fd=" + std::to_string(borrowed.get()) + ":3";
	const char *arguments[]{"uml-test", "--execution-engine", text.c_str()};
	require(uml_emulator_run(emulator, 3, arguments, nullptr) ==
		-UML_EMULATOR_INVALID_ARGUMENT);
	const char byte = 'x';
	require(send(borrowed.get(), &byte, sizeof(byte), MSG_NOSIGNAL) == sizeof(byte),
		"argument text closed a socket still owned by its caller");
}

void an_image_that_cannot_enter_leaves_no_endpoints()
{
	constexpr char image[]{0};
	const auto emulator = uml::testing::create_emulator({
		.abi_version = UML_EMULATOR_ABI_VERSION,
		.struct_size = sizeof(uml_emulator_config),
		.rootfs_path = "/tmp/uml-test.img",
		.kernel_image = image,
		.kernel_image_size = sizeof(image),
	});
	const char *arguments[]{"uml-test-image-refusal", "--execution-engine=gadgets"};
#if UML_TEST_KERNEL_RUNNER
	constexpr int status = 126;
#else
	constexpr int status = -UML_EMULATOR_UNSUPPORTED;
#endif
	require(refused_device_run(emulator.get(), arguments) == status,
		"the unusable image was not refused");
}

} // namespace

int main()
{
	const auto emulator = make_emulator(kernel);
	int sockets[2]{};
	require(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0,
		"could not open the console channel");
	const UniqueDescriptor channel{sockets[0]};
	const UniqueDescriptor peer{sockets[1]};
	for (int attempt = 0; attempt < 3; ++attempt)
		service_endpoints_close_on_refusal(emulator.get(), channel.get());
	argument_text_does_not_transfer_a_socket(emulator.get());
	an_image_that_cannot_enter_leaves_no_endpoints();
	kernel_owns_endpoints_from_entry(emulator.get());
}
