// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The internal switch between the two A64 JIT backends: DARWIN_UML_A64_JIT_BACKEND
 * names `v2` or `legacy`, every other word is `legacy`, an unset variable is
 * `v2`, and a configuration carries the choice. The executor's side of it,
 * which backend compiles what it is given, is asserted by what the executor
 * runs (arm64_jit_v2_executor_tests.cpp).
 */
#include "jit_test_support.hpp"
#include "cpu/engine.hpp"

#include <cstdlib>
#include <string_view>

using namespace uml::emulator::tests;

namespace {

using uml::cpu::JitBackend;

constexpr const char *variable = "DARWIN_UML_A64_JIT_BACKEND";

void the_words_name_their_backend()
{
	require(uml::cpu::parse_jit_backend("v2") == JitBackend::v2);
	require(uml::cpu::parse_jit_backend("legacy") == JitBackend::legacy);
	for (const std::string_view other :
	     {"", "V2", "v2 ", " v2", "v", "v22", "2", "gadgets", "on", "1"})
		require(uml::cpu::parse_jit_backend(other) == JitBackend::legacy);
}

void the_environment_selects_a_configurations_backend()
{
	/* No variable: the default, which is v2. */
	require(::unsetenv(variable) == 0);
	require(uml::cpu::jit_backend_from_environment() == JitBackend::v2);
	require(uml::cpu::EngineConfiguration{}.jit_backend == JitBackend::v2);
	require(::setenv(variable, "v2", 1) == 0);
	require(uml::cpu::jit_backend_from_environment() == JitBackend::v2);
	require(uml::cpu::EngineConfiguration{}.jit_backend == JitBackend::v2);
	/* The diagnostics switch: the old backend. */
	require(::setenv(variable, "legacy", 1) == 0);
	require(uml::cpu::jit_backend_from_environment() == JitBackend::legacy);
	require(uml::cpu::EngineConfiguration{}.jit_backend == JitBackend::legacy);
	/* A word that names neither, and an empty one, are the legacy backend as
	 * they were before v2 was the default. */
	for (const char *other : {"bogus", "", "V2"}) {
		require(::setenv(variable, other, 1) == 0);
		require(uml::cpu::EngineConfiguration{}.jit_backend ==
			JitBackend::legacy);
	}
	require(::unsetenv(variable) == 0);
}

} // namespace

int main()
{
	require(jit_available() == 1);
	the_words_name_their_backend();
	the_environment_selects_a_configurations_backend();
	return 0;
}
