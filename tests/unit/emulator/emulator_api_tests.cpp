// SPDX-License-Identifier: GPL-2.0-or-later
#include "uml/emulator.h"
#include "allocation_failure.hpp"
#include "cpu/arm64/gadgets/sme_support.hpp"
#include "cpu/arm64/id_registers.hpp"
#include "cpu/arm64/jit/jit_sme_support.hpp"
#include "cpu/arm64/sme_profile.hpp"
#include "device/network/device.hpp"
#include "emulator_test_support.hpp"
#include "native_window_test_support.hpp"
#include "platform/apple/host_features.hpp"
#include "platform/run_routing.hpp"
#include "require.hpp"
#include "refused_device_run.hpp"
#include "run_window_slot.hpp"
#include "runtime/context.hpp"
#include "runtime/execution_engine.hpp"
#include "runtime/session_record.hpp"
#include "scratch_backing.hpp"
#include "scratch_directory.hpp"
#include "testing.hpp"
#include "uml_darwin_cpu.h"
#include "uml_darwin_network.h"
#include "uml_darwin_memory.h"
#include "uml_darwin_static_mmu.h"
#if UML_EMULATOR_TEST_HAS_SLIRP
#include "uml_slirp_net.h"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>

extern "C" int darwin_uml_net_open(unsigned char mac[6], unsigned int *mtu);
extern "C" int darwin_uml_net_irq_fd(void);
extern "C" int darwin_uml_net_read(void *buffer, unsigned long capacity);
extern "C" int darwin_uml_net_write(const void *buffer, unsigned long length);

namespace {

template<typename Provider>
concept HasStopCallback = requires(Provider provider) { provider.stop; };

static_assert(!HasStopCallback<uml::network::Provider>);

bool kernel_arguments_valid;
bool console_argument_is_the_kernels;
bool execution_option_was_stripped;
bool kernel_inputs_were_mutable;
unsigned long kernel_top_byte_ignore;
#if UML_EMULATOR_TEST_HAS_SLIRP
bool network_kernel_ran;
bool ip_argument_present;
#endif

struct NetworkState final {
	int writes{};
	unsigned int mtu{1500};
};


struct NativeShadowKernelState final {
	std::uintptr_t address{};
	int fd{-1};
	std::uint8_t expected{};
	std::uint8_t replacement{};
	int status{};
	bool valid{};
};

NativeShadowKernelState native_shadow_a;
NativeShadowKernelState native_shadow_b;

using uml::testing::refused_device_run;
using uml::testing::require;

void test_c_api_rejects_inconsistent_creation_inputs()
{
	auto *stale = reinterpret_cast<uml_emulator *>(std::uintptr_t{1});
	require(uml_emulator_create(nullptr, &stale) ==
			-UML_EMULATOR_INVALID_ARGUMENT && stale == nullptr,
		"failed creation did not clear the caller's output handle");

	const uml_emulator_config inconsistent_image{
		.abi_version = UML_EMULATOR_ABI_VERSION,
		.struct_size = sizeof(uml_emulator_config),
		.rootfs_path = "/tmp/rootfs.erofs",
		.kernel_image = nullptr,
		.kernel_image_size = 1,
	};
	stale = reinterpret_cast<uml_emulator *>(std::uintptr_t{1});
	require(uml_emulator_create(&inconsistent_image, &stale) ==
			-UML_EMULATOR_INVALID_ARGUMENT && stale == nullptr,
		"null kernel image with a positive size was accepted");
}

void test_memory_bridge_rejects_split_address_space_ranges()
{
	constexpr std::uintptr_t address_limit =
		DARWIN_UML_NATIVE_ADDRESS_START;
	constexpr std::uintptr_t low_page =
		address_limit - DARWIN_UML_GUEST_PAGE_SIZE;
	constexpr unsigned long split_length = 2 * DARWIN_UML_GUEST_PAGE_SIZE;
	const auto *address = reinterpret_cast<void *>(low_page);
	const auto rejected = [](int result) {
		return result == -1 && errno == EINVAL;
	};

	errno = 0;
	require(rejected(darwin_uml_vm_map(const_cast<void *>(address), -1, 0,
		split_length, PROT_READ, 0, 0)),
		"split static/native map was routed to one address-space implementation");
	errno = 0;
	require(rejected(darwin_uml_vm_map_generation(17,
		const_cast<void *>(address), -1, 0, split_length,
		PROT_READ, 0, 0)),
		"split generation map was routed to one address-space implementation");
	errno = 0;
	require(rejected(darwin_uml_vm_protect(
		const_cast<void *>(address), split_length, PROT_READ)),
		"split protect was routed to one address-space implementation");
	errno = 0;
	require(rejected(darwin_uml_vm_unmap(
		const_cast<void *>(address), split_length)),
		"split unmap was routed to one address-space implementation");
	errno = 0;
	require(rejected(darwin_uml_vm_unmap_generation(
		17, const_cast<void *>(address), split_length)),
		"split generation unmap was routed to one address-space implementation");
	errno = 0;
	require(rejected(darwin_uml_vm_drop(
		const_cast<void *>(address), split_length)),
		"split drop was silently accepted");
	errno = 0;
	require(rejected(darwin_uml_vm_sync_from_backing(address_limit - 1)),
		"split backing refresh was silently accepted");
	errno = 0;
	require(rejected(darwin_uml_vm_sync_from_buffer(
		low_page, nullptr, split_length)),
		"split copy range was not rejected before address-space access");
}

[[nodiscard]] uml::runtime::ExecutionEngine current_execution_engine() noexcept
{
	const auto *context = uml::runtime::current_context();
	return context == nullptr ? uml::runtime::ExecutionEngine::automatic :
		context->execution_engine();
}


using uml::testing::ScratchBacking;

constexpr std::string_view backing_name = "uml-emulator-native-shadow-XXXXXX";

using uml::testing::RunWindowSlot;

int native_shadow_kernel(NativeShadowKernelState &state)
{
	state.valid = darwin_uml_vm_map(
		reinterpret_cast<void *>(state.address), state.fd, 0,
		DARWIN_UML_GUEST_PAGE_SIZE, PROT_READ | PROT_WRITE, 0, 1) == 0;
	if (state.valid)
		state.valid = *reinterpret_cast<volatile std::uint8_t *>(
			state.address) == state.expected;
	if (state.valid)
		*reinterpret_cast<volatile std::uint8_t *>(state.address) =
			state.replacement;
	return state.status;
}

int native_shadow_kernel_a(int, char *const[], char *const[])
{
	return native_shadow_kernel(native_shadow_a);
}

int native_shadow_kernel_b(int, char *const[], char *const[])
{
	return native_shadow_kernel(native_shadow_b);
}


int run_kernel(int argc, char *const argv[], char *const envp[])
{
	const auto arguments = std::span{argv, static_cast<std::size_t>(argc)};
	const bool rootfs = std::ranges::any_of(arguments, [](const char *argument) {
		return std::strcmp(argument, "ubd0c=/tmp/rootfs.erofs") == 0;
	});
	const bool root = std::ranges::any_of(arguments, [](const char *argument) {
		return std::strcmp(argument, "root=/dev/ubda") == 0;
	});
	const bool root_type = std::ranges::any_of(
		arguments, [](const char *argument) {
			return std::strcmp(argument, "rootfstype=erofs") == 0;
		});
	const bool environment = envp != nullptr && envp[0] != nullptr &&
		std::strcmp(envp[0], "UML_TEST=1") == 0;
	execution_option_was_stripped = std::ranges::none_of(
		arguments, [](const char *argument) {
			return std::string_view{argument}.starts_with(
				"--execution-engine");
		});
	kernel_arguments_valid = rootfs && root && root_type && environment;
	const auto separator = std::ranges::find_if(
		arguments, [](const char *argument) {
			return std::strcmp(argument, "--") == 0;
		});
	const auto console = std::ranges::find_if(
		arguments, [](const char *argument) {
			return std::string_view{argument}.starts_with(
				"mconsole.fd=");
		});
	console_argument_is_the_kernels = console < separator;
	unsigned char mac[6]{};
	unsigned int mtu{};
	const unsigned char frame[4]{1, 2, 3, 4};
	kernel_arguments_valid = kernel_arguments_valid &&
		darwin_uml_net_open(mac, &mtu) == 0 && mtu == 1500 &&
		darwin_uml_net_irq_fd() == 42 &&
		darwin_uml_net_read(nullptr, 0) == 0 &&
		darwin_uml_net_write(frame, sizeof(frame)) == 0;
	kernel_top_byte_ignore = darwin_uml_guest_top_byte_ignore();
	argv[0][0] = 'U';
	envp[0][0] = 'u';
	kernel_inputs_were_mutable = argv[0][0] == 'U' && envp[0][0] == 'u';
	return 73;
}

bool current_stop_requested()
{
	const auto *context = ::uml::runtime::current_context();
	return context != nullptr && context->stop_requested();
}

int network_open(void *, uint8_t mac[6], unsigned int *mtu)
{
	std::fill_n(mac, 6, uint8_t{0x52});
	*mtu = 1500;
	return 0;
}

int instance_network_open(void *context, uint8_t mac[6], unsigned int *mtu)
{
	const auto &state = *static_cast<NetworkState *>(context);
	std::fill_n(mac, 6, uint8_t{0x52});
	*mtu = state.mtu;
	return 0;
}

int network_irq_fd(void *) { return 42; }
int network_read(void *, void *, size_t) { return 0; }

int network_write(void *context, const void *, size_t)
{
	static_cast<NetworkState *>(context)->writes++;
	return 0;
}


#if UML_EMULATOR_TEST_HAS_SLIRP
int network_kernel(int argc, char *const argv[], char *const[])
{
	const auto arguments = std::span{argv, static_cast<std::size_t>(argc)};
	network_kernel_ran = true;
	ip_argument_present = std::ranges::any_of(
		arguments, [](const char *argument) {
			return std::string_view{argument}.starts_with("ip=");
		});
	return 0;
}
#endif

using uml::testing::create_emulator;
using uml::testing::make_emulator;

void test_capabilities_describe_the_kernel()
{
	const char *missing_handle[]{"uml-test-null-handle"};
	require(refused_device_run(nullptr, missing_handle) ==
			-UML_EMULATOR_INVALID_ARGUMENT,
		"a null emulator handle was accepted");
	const auto empty = create_emulator({
		.abi_version = UML_EMULATOR_ABI_VERSION,
		.struct_size = sizeof(uml_emulator_config),
	});
	uml_emulator_capabilities capabilities{
		.struct_size = sizeof(uml_emulator_capabilities),
	};
	require(uml_emulator_get_capabilities(empty.get(), &capabilities) ==
			UML_EMULATOR_OK &&
		capabilities.abi_version == UML_EMULATOR_ABI_VERSION &&
		capabilities.can_run == 0 && capabilities.sandbox_safe == 1 &&
		capabilities.platform != nullptr,
		"a handle without a kernel misreported its capabilities");
	const char *arguments[]{"uml-test"};
	require(refused_device_run(empty.get(), arguments) ==
			-UML_EMULATOR_UNSUPPORTED,
		"a handle without a kernel did not refuse to run");

	const auto embedded = make_emulator(run_kernel);
	require(uml_emulator_get_capabilities(embedded.get(), &capabilities) ==
			UML_EMULATOR_OK &&
		capabilities.can_run == UML_EMULATOR_TEST_HAS_KERNEL_RUNNER &&
		capabilities.sandbox_safe == !UML_EMULATOR_TEST_HAS_KERNEL_RUNNER,
		"an embedded kernel image misreported its capabilities");
}

bool stop_seen;

int stop_sampling_kernel(int, char *const[], char *const[])
{
	stop_seen = current_stop_requested();
	return 0;
}

uml_emulator *self_stopping_handle;
unsigned int self_stopping_entries;

/* The first run stops itself; later runs only sample. */
int self_stopping_kernel(int, char *const[], char *const[])
{
	const bool before = current_stop_requested();
	if (self_stopping_entries++ != 0) {
		stop_seen = before;
		return 0;
	}
	uml_emulator_request_stop(self_stopping_handle);
	stop_seen = !before && current_stop_requested();
	return 0;
}

/* A stop request reaches the run it overlaps and no later one. */
void test_stop_requests_belong_to_one_run()
{
	const auto sampling = make_emulator(stop_sampling_kernel);
	const char *arguments[]{"uml-test", "--execution-engine=gadgets"};
	uml_emulator_request_stop(sampling.get());
	stop_seen = true;
	require(uml_emulator_run(sampling.get(), 2, arguments, nullptr) == 0 &&
			!stop_seen,
		"a run inherited a stop requested while its handle was idle");

	const auto stopping = make_emulator(self_stopping_kernel);
	self_stopping_handle = stopping.get();
	stop_seen = false;
	require(uml_emulator_run(stopping.get(), 2, arguments, nullptr) == 0 &&
			stop_seen,
		"a stop requested during a run did not reach that run");
	stop_seen = true;
	require(uml_emulator_run(stopping.get(), 2, arguments, nullptr) == 0 &&
			!stop_seen,
		"a later run inherited an earlier run's stop");
	self_stopping_handle = nullptr;
}

unsigned int refused_window_entries;

int refused_window_kernel(int, char *const[], char *const[])
{
	++refused_window_entries;
	return 0;
}

/* A run whose guest the host cannot hold ends with a result of its own before
 * its kernel starts, rather than the kernel's exit ending the process, and
 * leaves the process's guest unspent: the next run, in a window the host has,
 * boots. A window at an address no process has stands for a host that will not
 * reserve it. */
void test_run_the_host_cannot_hold_fails_before_the_kernel_starts()
{
	constexpr std::uintptr_t beyond_the_address_space = 1ULL << 48;
	const auto emulator = make_emulator(refused_window_kernel);
	const char *arguments[]{"uml-test", "--execution-engine=gadgets"};
	uml::emulator::testing::place_native_kernel_window(
		beyond_the_address_space);
	const int refused = refused_device_run(emulator.get(), arguments);
	uml::emulator::testing::place_native_kernel_window(
		uml::testing::native_test_window_start);
	require(refused == -UML_EMULATOR_OUT_OF_MEMORY,
		"a run whose window the host would not reserve did not fail with "
		"the out-of-memory result");
	require(refused_window_entries == 0,
		"a run the host could not hold entered its kernel");
	require(uml_emulator_run(emulator.get(), 2, arguments, nullptr) == 0 &&
			refused_window_entries == 1,
		"a refused run spent the process's guest");
}

void test_run_boundary()
{
	/* The guest kernel reads guest_hwcaps() of the probed host, the words
	 * arm64-advertised-features pins, before and after a run selects an
	 * engine: outside a run, as both engines present it
	 * (sme_host_for_support). */
	namespace arm64 = ::uml::cpu::arm64;
	const auto expected = arm64::detail::guest_hwcaps(
		arm64::sme_host_for_support(
			::uml::platform::apple::probed_host_capabilities(),
			std::min(arm64::gadgets::sme_support,
				arm64::jit::sme_support)));
	require(darwin_uml_guest_top_byte_ignore() == 0,
		"top-byte-ignore was reported outside a run");
	require(darwin_uml_guest_hwcap() == expected[0],
		"guest HWCAP does not match the host-safe virtual CPU");
	require(darwin_uml_guest_hwcap2() == expected[1],
		"guest HWCAP2 does not match the host-safe virtual CPU");

	NetworkState network_state;
	uml_emulator_network_callbacks network{
		.struct_size = sizeof(uml_emulator_network_callbacks),
		.context = &network_state,
		.open = network_open,
		.irq_fd = network_irq_fd,
		.read = network_read,
		.write = network_write,
	};
	char rootfs_path[]{"/tmp/rootfs.erofs"};
	auto image = uml::emulator::testing::kernel_image(run_kernel);
	uml_emulator_config config{
		.abi_version = UML_EMULATOR_ABI_VERSION,
		.struct_size = sizeof(uml_emulator_config),
		.rootfs_path = rootfs_path,
		.kernel_image = image.data(),
		.kernel_image_size = image.size(),
		.network = &network,
	};
	const auto emulator = create_emulator(config);
	rootfs_path[0] = 'X';
	std::ranges::fill(image, std::byte{0});
	network.open = nullptr;
	config.rootfs_path = nullptr;
	config.kernel_image = nullptr;
	config.kernel_image_size = 0;
	config.network = nullptr;
	uml_emulator_capabilities capabilities{
		.struct_size = sizeof(uml_emulator_capabilities),
	};
	require(uml_emulator_get_capabilities(emulator.get(), &capabilities) ==
		UML_EMULATOR_OK, "capability query failed");
	require(capabilities.userspace_execution == UML_EMULATOR_NATIVE_JIT,
		"macOS did not default to the native JIT");
	char argument_zero[]{"uml-test"};
	char argument_one[]{"--execution-engine=gadgets"};
	char argument_two[]{"--jit-cache-budget=1G"};
	char argument_three[]{"ncpus=1"};
	char argument_four[]{"--"};
	char argument_five[]{"for-init"};
	char environment_zero[]{"UML_TEST=1"};
	const char *arguments[]{argument_zero, argument_one, argument_two,
		argument_three, argument_four, argument_five};
	const char *environment[]{environment_zero, nullptr};
	require(uml_emulator_run(emulator.get(), 6, arguments, environment) == 73,
		"kernel result was not returned");
	require(console_argument_is_the_kernels,
		"the kernel did not receive its console before \"--\"");
	require(kernel_inputs_were_mutable &&
		std::strcmp(argument_zero, "uml-test") == 0 &&
		std::strcmp(argument_one, "--execution-engine=gadgets") == 0 &&
		std::strcmp(argument_two, "--jit-cache-budget=1G") == 0 &&
		std::strcmp(argument_three, "ncpus=1") == 0 &&
		std::strcmp(environment_zero, "UML_TEST=1") == 0,
		"run did not isolate caller-owned argument/environment buffers");
	require(uml_emulator_get_capabilities(emulator.get(), &capabilities) ==
		UML_EMULATOR_OK &&
		capabilities.userspace_execution == UML_EMULATOR_STATIC_GADGETS,
		"handle-local gadget selection was not retained");
	require(darwin_uml_guest_hwcap() == expected[0] &&
			darwin_uml_guest_hwcap2() == expected[1],
		"gadget selection changed the virtual CPU contract");
	require(execution_option_was_stripped,
		"host execution option leaked into kernel arguments");
	require(kernel_arguments_valid,
		"kernel arguments or network callbacks were invalid");
	require(network_state.writes == 1,
		"network callback was not invoked exactly once");
	require(kernel_top_byte_ignore == 1,
		"a run without a top-byte-ignore option did not report it");
	/* The kernel decides at boot whether to offer the tagged-address ABI
	 * from the setting, which is the run's own and is consumed before the
	 * kernel sees its arguments. */
	const char *tbi_arguments[]{
		"uml-test", "--execution-engine=gadgets", "--guest-no-top-byte-ignore"};
	require(uml_emulator_run(
			emulator.get(), 3, tbi_arguments, environment) == 73,
		"a run with the top-byte-ignore off switch did not enter the kernel");
	require(kernel_top_byte_ignore == 0,
		"--guest-no-top-byte-ignore did not reach the kernel's query");
	/* The gadget run's deliberately different JIT budget/CPU pair must not
	 * freeze process-global JIT geometry. A later default JIT run publishes
	 * its own pair and enters normally.
	 */
	const char *jit_arguments[]{
		"uml-test", "--execution-engine=jit"};
	require(uml_emulator_run(
			emulator.get(), 2, jit_arguments, environment) == 73,
		"a gadget-only configuration froze later JIT geometry");
	require(network_state.writes == 3 && kernel_top_byte_ignore == 1,
		"the sequential JIT run did not enter the kernel, or kept "
		"the previous run's top-byte-ignore off switch");

	require(refused_device_run(emulator.get(), jit_arguments, environment,
			uml::testing::fail_next_allocation) == -UML_EMULATOR_OUT_OF_MEMORY,
		"an argument allocation failure escaped the public run boundary");
	require(uml::runtime::acquire_translation_cache_run_session(),
		"could not reserve a JIT session before the test run");
	const int refused_session =
		refused_device_run(emulator.get(), jit_arguments, environment);
	uml::runtime::release_translation_cache_run_session();
	require(refused_session == -UML_EMULATOR_RUNTIME_ERROR,
		"the run started with the JIT session already held");

	const char *invalid_arguments[]{
		"uml-test", "--execution-engine=invalid"};
	require(refused_device_run(emulator.get(), invalid_arguments, environment) ==
		-UML_EMULATOR_INVALID_ARGUMENT,
		"invalid execution engine was accepted");
	const char *invalid_fallback[]{
		"uml-test", "--jit-gadget-fallback=off"};
	require(refused_device_run(emulator.get(), invalid_fallback, environment) ==
		-UML_EMULATOR_INVALID_ARGUMENT,
		"removed JIT gadget fallback option was accepted");
	const char *below_minimum_budget[]{
		"uml-test", "--execution-engine=jit", "--jit-cache-budget=1K"};
	require(refused_device_run(emulator.get(), below_minimum_budget,
			environment) == -UML_EMULATOR_RUNTIME_ERROR,
		"below-minimum JIT budget did not fail launch clearly");
	const char *incompatible_budget[]{
		"uml-test", "--execution-engine=jit", "--jit-cache-budget=1G"};
	require(refused_device_run(emulator.get(), incompatible_budget,
			environment) == -UML_EMULATOR_RUNTIME_ERROR,
		"sequentially incompatible JIT budget did not fail launch clearly");
}


void test_native_shadow_domains_retire_on_every_handle_exit(
	RunWindowSlot &slot)
{
	ScratchBacking backing_a{backing_name, DARWIN_UML_GUEST_PAGE_SIZE};
	backing_a.put_byte(0, std::byte{0x31});
	ScratchBacking backing_b{backing_name, DARWIN_UML_GUEST_PAGE_SIZE};
	backing_b.put_byte(0, std::byte{0xa7});
	native_shadow_a = {
		.address = slot.page(),
		.fd = backing_a.descriptor(),
		.expected = 0x31,
		.replacement = 0x42,
		.status = 0,
	};
	native_shadow_b = {
		.address = slot.page(),
		.fd = backing_b.descriptor(),
		.expected = 0xa7,
		.replacement = 0xb8,
		.status = 37,
	};
	const auto handle_a = make_emulator(native_shadow_kernel_a);
	const auto handle_b = make_emulator(native_shadow_kernel_b);
	const char *arguments[]{"native-shadow-domain"};
	require(uml_emulator_run(handle_a.get(), 1, arguments, nullptr) == 0 &&
		native_shadow_a.valid,
		"normal native-shadow run failed");
	require(slot.retired(),
		"normal run retained native-shadow mapping or protection state");
	std::uint8_t backing_value{};
	require(pread(backing_a.descriptor(), &backing_value, sizeof(backing_value), 0) ==
			static_cast<ssize_t>(sizeof(backing_value)) &&
		backing_value == 0x42,
		"normal native-shadow retirement did not flush backing state");

	require(uml_emulator_run(handle_b.get(), 1, arguments, nullptr) == 37 &&
		native_shadow_b.valid,
		"abnormal-return native-shadow run failed");
	require(slot.retired(),
		"abnormal return retained native-shadow state");
	require(pread(backing_b.descriptor(), &backing_value, sizeof(backing_value), 0) ==
			static_cast<ssize_t>(sizeof(backing_value)) &&
		backing_value == 0xb8,
		"abnormal native-shadow retirement did not flush backing state");

	native_shadow_b.expected = 0xb8;
	native_shadow_b.replacement = 0xc9;
	native_shadow_b.status = 0;
	native_shadow_b.valid = false;
	require(uml_emulator_run(handle_b.get(), 1, arguments, nullptr) == 0 &&
		native_shadow_b.valid && slot.retired(),
		"handle could not retry with a fresh native-shadow domain");
}


void test_active_registries_are_allocation_free_and_transactional()
{
	NetworkState state_a{.mtu = 1701};
	NetworkState state_b{.mtu = 1702};
	uml::network::ProviderContext provider_a{{
		.context = &state_a,
		.open = instance_network_open,
		.irq_fd = network_irq_fd,
		.read = network_read,
		.write = network_write,
	}};
	uml::network::ProviderContext provider_b{{
		.context = &state_b,
		.open = instance_network_open,
		.irq_fd = network_irq_fd,
		.read = network_read,
		.write = network_write,
	}};
	uml::runtime::Context context_a;
	uml::runtime::Context context_b;
	require(context_a.set_execution_engine(
			uml::runtime::ExecutionEngine::gadgets) == 0,
		"could not select registry test engine");
	require(context_b.set_execution_engine(
			uml::runtime::ExecutionEngine::gadgets) == 0,
		"could not select second registry test engine");

	const auto unbound_sees = [](uml::runtime::ExecutionEngine expected_engine,
					  int expected_open,
					  unsigned int expected_mtu) {
		bool valid = false;
		std::thread sample{[&] {
			unsigned char mac[6]{};
			unsigned int mtu{};
			const int result = darwin_uml_net_open(mac, &mtu);
			valid = current_execution_engine() == expected_engine &&
				result == expected_open &&
				(expected_open != 0 || mtu == expected_mtu);
		}};
		sample.join();
		return valid;
	};

	/* Route publication and retirement used by Emulator::run() are
	 * allocation-free across sequential runs. */
	{
		uml::runtime::RunScope run_a{context_a};
		require(run_a.entered(), "registry test run A was not admitted");
		uml::testing::fail_next_allocation();
		{
			uml::routing::ActiveRouteScope active_a{&context_a, &provider_a};
			require(uml::testing::cancel_pending_allocation_failure(),
				"route publication unexpectedly allocated");
			unsigned char mac[6]{};
			unsigned int mtu{};
			require(current_execution_engine() ==
					uml::runtime::ExecutionEngine::gadgets &&
				darwin_uml_net_open(mac, &mtu) == 0 && mtu == 1701,
				"bound thread did not observe handle A");
			require(unbound_sees(
					uml::runtime::ExecutionEngine::gadgets, 0, 1701),
				"unbound thread did not observe handle A");
			uml::testing::fail_next_allocation();
		}
		require(uml::testing::cancel_pending_allocation_failure(),
			"route retirement unexpectedly allocated");
	}
	{
		unsigned char mac[6]{};
		unsigned int mtu{};
		require(current_execution_engine() ==
				uml::runtime::ExecutionEngine::automatic &&
			darwin_uml_net_open(mac, &mtu) == -ENETDOWN,
			"retired handle A did not fail closed on bound thread");
		require(unbound_sees(
				uml::runtime::ExecutionEngine::automatic, -ENETDOWN, 0),
			"retired handle A did not fail closed on unbound thread");
	}
	{
		uml::runtime::RunScope run_b{context_b};
		require(run_b.entered(), "registry test run B was not admitted");
		uml::testing::fail_next_allocation();
		{
			uml::routing::ActiveRouteScope active_b{&context_b, &provider_b};
			require(uml::testing::cancel_pending_allocation_failure(),
				"second route publication unexpectedly allocated");
			unsigned char mac[6]{};
			unsigned int mtu{};
			require(current_execution_engine() ==
					uml::runtime::ExecutionEngine::gadgets &&
				darwin_uml_net_open(mac, &mtu) == 0 && mtu == 1702,
				"bound thread did not observe handle B");
			require(unbound_sees(
					uml::runtime::ExecutionEngine::gadgets, 0, 1702),
				"unbound thread did not observe handle B");
		}
	}
	require(unbound_sees(
			uml::runtime::ExecutionEngine::automatic, -ENETDOWN, 0),
		"retired handle B did not fail closed on unbound thread");
}

struct RouteEntryProbe final {
	std::mutex mutex;
	std::condition_variable changed;
	bool sample_requested{};
	bool sample_done{};
	bool stop_sampler{};
	bool fail_post_open{};
	std::size_t fail_post_open_index{};
	std::size_t post_open_allocations{};
	std::atomic_bool entered{};
	std::atomic_bool observed_pre_entry_route{};
	std::atomic_size_t post_open_unbound_checks{};
	bool bound_valid{};
	bool unbound_valid{};
};

RouteEntryProbe *active_route_entry_probe = nullptr;

void observe_allocation_before_kernel_entry() noexcept
{
	auto *const probe = active_route_entry_probe;
	if (probe == nullptr || probe->entered.load(std::memory_order_acquire))
		return;
	const auto bound = uml::routing::current_route();
	if (bound.runtime != nullptr || bound.network != nullptr)
		probe->observed_pre_entry_route.store(
			true, std::memory_order_release);
	if (!::uml::runtime::session_record_open())
		return;
	{
		std::unique_lock lock{probe->mutex};
		probe->sample_done = false;
		probe->sample_requested = true;
		probe->changed.notify_one();
		probe->changed.wait(lock, [&] { return probe->sample_done; });
	}
	const auto index = probe->post_open_allocations++;
	if (probe->fail_post_open && index == probe->fail_post_open_index)
		uml::testing::fail_next_allocation();
}

int route_entry_probe_kernel(int, char *const[], char *const[])
{
	auto *const probe = active_route_entry_probe;
	if (probe == nullptr)
		return 91;
	probe->entered.store(true, std::memory_order_release);
	const auto bound = uml::routing::current_route();
	unsigned char bound_mac[6]{};
	unsigned int bound_mtu{};
	probe->bound_valid = bound.runtime != nullptr &&
		bound.network != nullptr &&
		current_execution_engine() ==
			uml::runtime::ExecutionEngine::gadgets &&
		darwin_uml_net_open(bound_mac, &bound_mtu) == 0 &&
		bound_mtu == 1709;
	bool unbound_ok = false;
	std::thread sample{[&] {
		const auto unbound = uml::routing::current_route();
		unsigned char mac[6]{};
		unsigned int mtu{};
		unbound_ok = unbound.runtime != nullptr &&
			unbound.network != nullptr &&
			current_execution_engine() ==
				uml::runtime::ExecutionEngine::gadgets &&
			darwin_uml_net_open(mac, &mtu) == 0 && mtu == 1709;
	}};
	sample.join();
	probe->unbound_valid = unbound_ok;
	return 41;
}

void test_route_publishes_only_at_kernel_entry()
{
	NetworkState network_state{.mtu = 1709};
	const uml_emulator_network_callbacks callbacks{
		.struct_size = sizeof(uml_emulator_network_callbacks),
		.context = &network_state,
		.open = instance_network_open,
		.irq_fd = network_irq_fd,
		.read = network_read,
		.write = network_write,
	};
	const uml::testing::ScratchSubdirectory scratch{"route-entry-XXXXXX"};
	const auto fail_record = scratch.path() / "stall-oom.txt";
	const auto fail_record_text = fail_record.string();
	const auto fail_record_arg = "--session-record=" + fail_record_text;

	RouteEntryProbe probe;
	struct ProbeScope final {
		RouteEntryProbe *previous;
		explicit ProbeScope(RouteEntryProbe *current) noexcept
			: previous{active_route_entry_probe}
		{
			active_route_entry_probe = current;
			uml::testing::set_allocation_observer(
				observe_allocation_before_kernel_entry);
		}
		~ProbeScope()
		{
			uml::testing::set_allocation_observer(nullptr);
			(void)uml::testing::cancel_pending_allocation_failure();
			active_route_entry_probe = previous;
		}
	} scope{&probe};

	std::thread unbound_sampler{[&] {
		std::unique_lock lock{probe.mutex};
		for (;;) {
			probe.changed.wait(lock, [&] {
				return probe.sample_requested || probe.stop_sampler;
			});
			if (probe.stop_sampler)
				return;
			probe.sample_requested = false;
			lock.unlock();
			const auto route = uml::routing::current_route();
			if (route.runtime != nullptr || route.network != nullptr)
				probe.observed_pre_entry_route.store(
					true, std::memory_order_release);
			probe.post_open_unbound_checks.fetch_add(
				1, std::memory_order_relaxed);
			lock.lock();
			probe.sample_done = true;
			probe.changed.notify_one();
		}
	}};
	struct SamplerJoin final {
		RouteEntryProbe &probe;
		std::thread &thread;
		~SamplerJoin()
		{
			{
				std::lock_guard lock{probe.mutex};
				probe.stop_sampler = true;
			}
			probe.changed.notify_all();
			if (thread.joinable())
				thread.join();
		}
	} join_sampler{probe, unbound_sampler};

	/* 1. Fail allocation after begin_session_record() opens the record
	 * (in start_stall_watch()): zero route publications may be observed
	 * during the entire failed attempt. */
	const auto emulator = make_emulator(route_entry_probe_kernel, &callbacks);
	const char *arguments[]{
		"uml-test", "--execution-engine=gadgets", fail_record_arg.c_str()};
	bool saw_stall_watch_oom = false;
	for (std::size_t target = 0; target < 16; ++target) {
		probe.fail_post_open = true;
		probe.fail_post_open_index = target;
		probe.post_open_allocations = 0;
		probe.entered.store(false, std::memory_order_release);
		probe.observed_pre_entry_route.store(false, std::memory_order_release);
		probe.post_open_unbound_checks.store(0, std::memory_order_relaxed);

		std::atomic_bool stop_poller{false};
		std::atomic_bool poller_saw_route{false};
		std::thread poller{[&] {
			while (!stop_poller.load(std::memory_order_acquire)) {
				const auto route = uml::routing::current_route();
				if (route.runtime != nullptr || route.network != nullptr)
					poller_saw_route.store(true, std::memory_order_release);
			}
		}};
		const int status = uml_emulator_run(
			emulator.get(), 3, arguments, nullptr);
		(void)uml::testing::cancel_pending_allocation_failure();
		stop_poller.store(true, std::memory_order_release);
		poller.join();

		require(!probe.observed_pre_entry_route.load(std::memory_order_acquire),
			"failed start published route before kernel entry");
		if (status == -UML_EMULATOR_OUT_OF_MEMORY &&
		    !probe.entered.load(std::memory_order_acquire) &&
		    probe.post_open_unbound_checks.load(
			    std::memory_order_relaxed) != 0) {
			require(!poller_saw_route.load(std::memory_order_acquire),
				"unbound poller saw route during failed stall-watch start");
			saw_stall_watch_oom = true;
			break;
		}
	}
	probe.fail_post_open = false;
	require(saw_stall_watch_oom,
		"test did not reach post-session-record stall-watch OOM refusal");
	require(uml::routing::current_route().runtime == nullptr &&
		uml::routing::current_route().network == nullptr,
		"failed stall-watch start left a route published");

	/* 2. A truncated non-test kernel image fails before entry and must never
	 * publish a route during the attempt. */
	constexpr std::array<std::byte, 4> truncated{
		std::byte{0x7f}, std::byte{'E'}, std::byte{'L'}, std::byte{'F'}};
	const uml_emulator_config truncated_config{
		.abi_version = UML_EMULATOR_ABI_VERSION,
		.struct_size = sizeof(uml_emulator_config),
		.rootfs_path = "/tmp/rootfs.erofs",
		.kernel_image = truncated.data(),
		.kernel_image_size = truncated.size(),
		.network = &callbacks,
	};
	uml_emulator *raw_truncated = nullptr;
	require(uml_emulator_create(&truncated_config, &raw_truncated) ==
			UML_EMULATOR_OK && raw_truncated != nullptr,
		"could not create truncated-kernel emulator");
	const std::unique_ptr<uml_emulator, decltype(&uml_emulator_destroy)>
		truncated_emulator{raw_truncated, uml_emulator_destroy};
	const auto truncated_record = scratch.path() / "truncated.txt";
	const auto truncated_record_text = truncated_record.string();
	const auto truncated_record_arg =
		"--session-record=" + truncated_record_text;
	probe.post_open_allocations = 0;
	probe.entered.store(false, std::memory_order_release);
	probe.observed_pre_entry_route.store(false, std::memory_order_release);
	const char *truncated_arguments[]{
		"uml-test", "--execution-engine=gadgets",
		truncated_record_arg.c_str()};
	std::atomic_bool stop_truncated_poller{false};
	std::atomic_bool truncated_poller_saw_route{false};
	std::thread truncated_poller{[&] {
		while (!stop_truncated_poller.load(std::memory_order_acquire)) {
			const auto route = uml::routing::current_route();
			if (route.runtime != nullptr || route.network != nullptr)
				truncated_poller_saw_route.store(
					true, std::memory_order_release);
		}
	}};
	for (int attempt = 0; attempt < 16; ++attempt) {
		const int status = uml_emulator_run(
			truncated_emulator.get(), 3, truncated_arguments, nullptr);
#if UML_EMULATOR_TEST_HAS_KERNEL_RUNNER
		require(status == 126,
			"truncated kernel image did not fail in ELF loader");
#else
		require(status == -UML_EMULATOR_UNSUPPORTED,
			"truncated kernel image did not return unsupported");
#endif
	}
	stop_truncated_poller.store(true, std::memory_order_release);
	truncated_poller.join();
	require(!probe.observed_pre_entry_route.load(std::memory_order_acquire) &&
		!truncated_poller_saw_route.load(std::memory_order_acquire),
		"failed truncated-kernel start published route during attempt");

	/* 3. A successful entry observes zero publications during preparation,
	 * both endpoints inside the kernel on bound and unbound threads, and
	 * clean retirement after return. */
	const auto ok_record = scratch.path() / "ok.txt";
	const auto ok_record_text = ok_record.string();
	const auto ok_record_arg = "--session-record=" + ok_record_text;
	probe.post_open_allocations = 0;
	probe.entered.store(false, std::memory_order_release);
	probe.observed_pre_entry_route.store(false, std::memory_order_release);
	probe.post_open_unbound_checks.store(0, std::memory_order_relaxed);
	probe.bound_valid = false;
	probe.unbound_valid = false;
	const char *ok_arguments[]{
		"uml-test", "--execution-engine=gadgets", ok_record_arg.c_str()};
	require(uml_emulator_run(emulator.get(), 3, ok_arguments, nullptr) == 41,
		"successful route-entry probe did not complete");
	require(probe.entered.load(std::memory_order_acquire),
		"route-entry probe never entered kernel");
	require(probe.post_open_unbound_checks.load(std::memory_order_relaxed) != 0,
		"route-entry probe did not sample pre-entry allocations");
	require(!probe.observed_pre_entry_route.load(std::memory_order_acquire),
		"successful start published route before kernel entry");
	require(probe.bound_valid && probe.unbound_valid,
		"successful kernel entry did not observe both route endpoints");
	require(uml::routing::current_route().runtime == nullptr &&
		uml::routing::current_route().network == nullptr,
		"completed run did not retire route");
}

#if UML_EMULATOR_TEST_HAS_SLIRP
/* No maintained kernel builds IP_PNP, so a user network leaves addressing to
 * guest userspace and adds nothing to the kernel command line. */
void test_injected_user_network_adds_no_kernel_ip_configuration()
{
	void *network_context = uml_slirp_net_create();
	require(network_context != nullptr,
		"injected user-network creation failed");
	const std::unique_ptr<void, decltype(&uml_slirp_net_destroy)> network{
		network_context, uml_slirp_net_destroy};
	const uml_emulator_network_callbacks callbacks{
		.struct_size = sizeof(uml_emulator_network_callbacks),
		.context = network.get(),
		.open = uml_slirp_net_open,
		.irq_fd = uml_slirp_net_irq_fd,
		.read = uml_slirp_net_read,
		.write = uml_slirp_net_write,
	};
	const auto emulator = make_emulator(network_kernel, &callbacks);
	const char *arguments[]{"uml-test"};
	require(uml_emulator_run(emulator.get(), 1, arguments, nullptr) == 0,
		"injected-network emulator run failed");
	uml_slirp_net_stop(network.get());
	require(network_kernel_ran,
		"injected-network emulator never entered its kernel");
	require(!ip_argument_present,
		"injected user network added kernel IP autoconfiguration");
}
#endif

} // namespace

int main()
{
	try {
		/* Runs take the test's native window: the product's on an
		 * ordinary build, one the sanitizer leaves free on a sanitized
		 * build. */
		uml::emulator::testing::place_native_kernel_window(
			uml::testing::native_test_window_start);
		test_c_api_rejects_inconsistent_creation_inputs();
		test_memory_bridge_rejects_split_address_space_ranges();
		test_capabilities_describe_the_kernel();
		test_stop_requests_belong_to_one_run();
		test_run_boundary();
		test_run_the_host_cannot_hold_fails_before_the_kernel_starts();
		{
			RunWindowSlot native_shadow_slot;
			test_native_shadow_domains_retire_on_every_handle_exit(
				native_shadow_slot);
		}
		test_active_registries_are_allocation_free_and_transactional();
		test_route_publishes_only_at_kernel_entry();
#if UML_EMULATOR_TEST_HAS_SLIRP
		test_injected_user_network_adds_no_kernel_ip_configuration();
#endif
		return EXIT_SUCCESS;
	} catch (const std::exception &error) {
		std::fprintf(stderr, "emulator API test failed: %s\n", error.what());
		return EXIT_FAILURE;
	} catch (...) {
		std::fprintf(stderr, "emulator API test failed: unknown exception\n");
		return EXIT_FAILURE;
	}
}
