// SPDX-License-Identifier: GPL-2.0-or-later
/* The product's own runtime with a blob of the test fixture library that
 * holds its six I8MM words as they are. A host without the extension takes
 * its fault at each of them, on both engines: the guest's own illegal
 * instruction there. A host with it runs them, and the runtime leaves SIGILL
 * as it found it: the handler is on hosts that need it only.
 * argv[1] is the fixture library, argv[2] the list of its sites. */
#include "arm64_aot_illegal_support.hpp"
#include "arm64_cross_generation_test_support.hpp"
#include "jit_test_support.hpp"
#include "require.hpp"
#include "runtime_test_route.hpp"

#include "cpu/aot_selection.hpp"
#include "cpu/arm64/aot/aot_runtime.hpp"
#include "cpu/engine.hpp"
#include "cpu/engine_factory.hpp"
#include "platform/apple/host_features.hpp"

#include <cstdio>
#include <signal.h>

namespace {

namespace aot = uml::cpu::arm64::aot;
using namespace uml::testing::aot_illegal;
using uml::testing::require;

[[nodiscard]] struct sigaction disposition()
{
	struct sigaction current{};
	require(sigaction(SIGILL, nullptr, &current) == 0);
	return current;
}

/* A guest that stays a few thousand instructions in rewritten code and ends
 * where it is told to (tools/aot/fixture.py LATE_AT: x0 laps of `sub; cbz;
 * b`), for an entry that touches none of the six words. */
void enter_somewhere(Guest &guest)
{
	uml::cpu::arm64::CpuState cpu{};
	fill(cpu, guest.generation);
	cpu.registers[0] = 2000;
	cpu.pc = bias + 0x3800;
	(void)cross::run(
		*guest.vcpu.engine, *guest.vcpu.memory, guest.generation, cpu);
	/* The laps were all run: the entry did not end early. */
	require(cpu.registers[0] == 0, "the guest did not run its laps");
}

} // namespace

int main(int argc, char **argv)
{
	require(argc == 3, "usage: <fixture library> <list of sites>");
	const auto image = load_library(argv[1]);
	const auto sites = read_words(argv[2]);
	require(sites.size() == words);
	for (unsigned index = 0; index < words; ++index)
		require(sites[index].guest == first_word + 4 * index &&
			word_at(sites[index].host) != 0);
	const auto release = aot::embedded_release();
	require(release.has_value(), "the blob carries no release");
	const bool extension =
		uml::platform::apple::probed_host_capabilities().has(
			uml::cpu::ArmFeature::i8mm);

	const uml::testing::RuntimeTestRoute route;
	const auto before = disposition();
	require(aot::select(uml::cpu::AotSelection::on, &*release));
	require(aot::enabled());
	unsigned ran = 0;
	for (const auto kind : {EngineKind::gadgets, EngineKind::jit}) {
		if (!uml::cpu::cpu_engine_available(kind))
			continue;
		const bool session = kind == EngineKind::jit;
		if (session)
			require(uml::cpu::arm64::
					acquire_jit_cache_run_session());
		Guest guest{kind, image};
		if (extension) {
			enter_somewhere(guest);
		} else {
			for (unsigned index = 0; index < words; ++index)
				require(guest.illegal_at(index),
					"a word of the host's own "
					"was not the guest's illegal instruction");
		}
		if (session)
			uml::cpu::arm64::release_jit_cache_run_session();
		++ran;
	}
	require(ran > 0);
	const auto after = disposition();
	const bool unchanged = after.sa_sigaction == before.sa_sigaction &&
		after.sa_flags == before.sa_flags;
	if (extension) {
		require(unchanged,
			"the runtime put a handler over SIGILL on a host "
			"that has the extension");
		std::printf(
			"the host has the extension: SIGILL left as it was after "
			"entries on %u engines\n",
			ran);
	} else {
		require(!unchanged && (after.sa_flags & SA_SIGINFO) != 0,
			"no handler took SIGILL on a host without the extension");
		std::printf(
			"the host lacks the extension: the six I8MM words are the "
			"guest's illegal instruction on %u engines\n",
			ran);
	}
	std::puts("arm64 aot illegal host tests passed");
}
