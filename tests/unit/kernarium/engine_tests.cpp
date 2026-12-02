// SPDX-License-Identifier: GPL-2.0-or-later

#include "KernariumEngine.hpp"
#include "require.hpp"

#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <string_view>

namespace {

using uml::testing::require;
using namespace kernarium::engine;

/* What the environment selects, and how many times the boot asked for it. */
struct Environment {
    const char* selection;
    int reads = 0;

    const char* operator()()
    {
        ++reads;
        return selection;
    }
};

std::string_view start(std::uint32_t use_jit, const char* selection)
{
    Environment environment {selection};
    return starting(use_jit, environment);
}

/* The application owns the engine of a request that states one: a raw jit in
 * the environment must not survive into a start that has no prepared memory,
 * where the emulator refuses it. */
void aStatedEngineStartsFromTheGadgetsWhateverTheEnvironmentSays()
{
    for (const char* selection : {"auto", "jit", "gadgets"}) {
        require(start(KERNARIUM_RUNTIME_ENGINE_GADGETS, selection) == "gadgets",
            "a gadget statement took the environment's engine");
        require(start(KERNARIUM_RUNTIME_ENGINE_JIT, selection) == "gadgets",
            "a JIT statement started from the environment's engine");
    }
}

/* A request that states nothing, as every request did before the statement
 * existed, leaves the engine to the environment. */
void anUnstatedEngineIsTheEnvironments()
{
    for (const char* selection : {"auto", "jit", "gadgets"})
        require(start(KERNARIUM_RUNTIME_ENGINE_UNSTATED, selection) == selection,
            "an unstated engine did not follow the environment");
}

/* The environment is read, and so reported when it is malformed, only for a
 * request that needs it. */
void theEnvironmentIsReadOnlyForAnUnstatedEngine()
{
    Environment unstated {"jit"};
    starting(KERNARIUM_RUNTIME_ENGINE_UNSTATED, unstated);
    require(unstated.reads == 1, "an unstated engine did not read the environment");
    Environment stated {"jit"};
    starting(KERNARIUM_RUNTIME_ENGINE_JIT, stated);
    starting(KERNARIUM_RUNTIME_ENGINE_GADGETS, stated);
    require(stated.reads == 0, "a stated engine read the environment");
}

void onlyTheJitStatementAsksForTheJit()
{
    require(!asksForJit(KERNARIUM_RUNTIME_ENGINE_UNSTATED), "nothing asked for the JIT");
    require(asksForJit(KERNARIUM_RUNTIME_ENGINE_JIT), "the JIT statement did not");
    require(!asksForJit(KERNARIUM_RUNTIME_ENGINE_GADGETS), "the gadget statement asked for the JIT");
    // A later value is the JIT request every nonzero value was before.
    require(asksForJit(7), "an unknown nonzero value is not a JIT request");
    require(states(7) && !states(0), "an unknown value is a statement, zero is none");
}

}  // namespace

int main()
{
    aStatedEngineStartsFromTheGadgetsWhateverTheEnvironmentSays();
    anUnstatedEngineIsTheEnvironments();
    theEnvironmentIsReadOnlyForAnUnstatedEngine();
    onlyTheJitStatementAsksForTheJit();
    std::puts("PASS: a boot request that states its engine starts from the gadgets and leaves the environment out");
    return EXIT_SUCCESS;
}
