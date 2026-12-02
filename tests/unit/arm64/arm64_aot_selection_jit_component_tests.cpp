// SPDX-License-Identifier: GPL-2.0-or-later
/* A composition that links the JIT component and nothing of the gadget engine
 * or the engine factory carries the ahead-of-time runtime and its framework
 * (the component is shared CPU code), so the choice of the component can be
 * made and read through it alone. */
#include "cpu/aot_selection.hpp"
#include "cpu/arm64/aot/aot_runtime.hpp"

#include <cstdio>

namespace {

namespace aot = uml::cpu::arm64::aot;
using uml::cpu::AotSelection;

#define require(condition) \
	do { \
		if (!(condition)) { \
			std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, \
				#condition); \
			return 1; \
		} \
	} while (false)

} // namespace

int main()
{
	const auto release = aot::embedded_release();
	require(release.has_value());
	require(aot::select(AotSelection::on, &*release));
	require(aot::enabled());
	auto other = *release;
	other.id = "another-release";
	require(!aot::select(AotSelection::on, &other));
	std::printf("the JIT component selects the ahead-of-time component for "
		    "the release it was made from\n");
	return 0;
}
