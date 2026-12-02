// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "KernariumRuntime.h"

#include <cstdint>

namespace kernarium::engine {

/* How a boot request's use_jit chooses the engine (KernariumRuntime.h). A
 * request that states one (KERNARIUM_RUNTIME_ENGINE_JIT or _GADGETS) owns the
 * choice: the application that sends it has decided for this start whether the
 * JIT's memory is ready, and the environment's KERNARIUM_EXECUTION_ENGINE,
 * which could still say jit, must not override that, because the emulator
 * refuses the JIT where nothing was prepared. A request that states nothing
 * leaves the engine to the environment, as every request did before. */

/* Whether the request states its engine. */
constexpr bool states(std::uint32_t use_jit) noexcept
{
    return use_jit != KERNARIUM_RUNTIME_ENGINE_UNSTATED;
}

/* Whether the request asks for the JIT engine. A value this version does not
 * know is the JIT request that every nonzero value was before the gadget
 * statement existed. */
constexpr bool asksForJit(std::uint32_t use_jit) noexcept
{
    return states(use_jit) && use_jit != KERNARIUM_RUNTIME_ENGINE_GADGETS;
}

/* The engine a boot starts from, before the argument that replaces it with the
 * JIT once its memory is ready. `environment` yields the environment's
 * selection and is evaluated only for a request that states no engine. */
template <typename Selection>
constexpr const char* starting(
    std::uint32_t use_jit, Selection&& environment) noexcept(noexcept(environment()))
{
    return states(use_jit) ? "gadgets" : environment();
}

} // namespace kernarium::engine
