// SPDX-License-Identifier: GPL-2.0-or-later

#include "KernariumAndroidRoot.hpp"
#include "named_tests.hpp"
#include "require.hpp"

#include <cstddef>
#include <cstdint>

namespace {

using namespace kernarium::androidroot;
using uml::android::RootMode;
using uml::testing::require;

/* A request of the current layout that states `root`. */
kernarium_runtime_boot request(std::uint32_t root)
{
    kernarium_runtime_boot boot {};
    boot.struct_size = static_cast<std::uint32_t>(sizeof(boot));
    boot.android_root = root;
    return boot;
}

void aRequestThatStatesNothingBootsTheReleasesOwnRamdisk()
{
    require(rootMode(request(0U)) == RootMode::off);
    /* A zeroed request, as Kernarium makes one, is today's launch. */
    kernarium_runtime_boot zeroed {};
    zeroed.struct_size = static_cast<std::uint32_t>(sizeof(zeroed));
    require(rootMode(zeroed) == RootMode::off);
}

void anyNonzeroWordAsksForTheRootBoot()
{
    require(rootMode(request(1U)) == RootMode::on);
    require(rootMode(request(2U)) == RootMode::on);
    require(rootMode(request(0xffffffffU)) == RootMode::on);
}

void aRequestThatEndsBeforeTheWordNeverStatesIt()
{
    /* An older application's request is shorter than the word, and the bytes
     * past its struct_size are not its own: whatever they hold is not read. */
    kernarium_runtime_boot boot = request(1U);
    boot.struct_size = static_cast<std::uint32_t>(bootSizeBeforeRoot);
    require(rootMode(boot) == RootMode::off);
    boot.struct_size = static_cast<std::uint32_t>(
        bootSizeBeforeRoot + sizeof(boot.android_root) - 1U);
    require(rootMode(boot) == RootMode::off);
    boot.struct_size = static_cast<std::uint32_t>(
        bootSizeBeforeRoot + sizeof(boot.android_root));
    require(rootMode(boot) == RootMode::on);
}

void theWordIsFollowedByTheSafeWordAndTheApiIsTheOneThatAddedIt()
{
    /* A later field is a later API: nothing but the safe word may follow the
     * word unnoticed, because every request that ends before it would then
     * state it too. */
    require(bootSizeBeforeRoot + sizeof(std::uint32_t) <=
            sizeof(kernarium_runtime_boot));
    require(bootSizeBeforeSafeMode ==
            bootSizeBeforeRoot + sizeof(std::uint32_t));
    require(KERNARIUM_RUNTIME_API_VERSION >= 46U);
}

/* A request of the current layout that states `safe`. */
kernarium_runtime_boot safeRequest(std::uint32_t safe)
{
    kernarium_runtime_boot boot {};
    boot.struct_size = static_cast<std::uint32_t>(sizeof(boot));
    boot.android_safe_mode = safe;
    return boot;
}

void aRequestThatStatesNothingStartsNormally()
{
    require(!safeMode(safeRequest(0U)));
    kernarium_runtime_boot zeroed {};
    zeroed.struct_size = static_cast<std::uint32_t>(sizeof(zeroed));
    require(!safeMode(zeroed));
    /* The word is its own: the root word does not ask for the safe start. */
    require(!safeMode(request(1U)));
    require(rootMode(safeRequest(1U)) == RootMode::off);
}

void anyNonzeroSafeWordAsksForTheSafeStart()
{
    require(safeMode(safeRequest(1U)));
    require(safeMode(safeRequest(2U)));
    require(safeMode(safeRequest(0xffffffffU)));
}

void aRequestThatEndsBeforeTheSafeWordNeverStatesIt()
{
    /* A request of API 46 ends at the word: whatever the bytes past its
     * struct_size hold is not its own. */
    kernarium_runtime_boot boot = safeRequest(1U);
    boot.struct_size = static_cast<std::uint32_t>(bootSizeBeforeSafeMode);
    require(!safeMode(boot));
    boot.struct_size = static_cast<std::uint32_t>(
        bootSizeBeforeSafeMode + sizeof(boot.android_safe_mode) - 1U);
    require(!safeMode(boot));
    boot.struct_size = static_cast<std::uint32_t>(
        bootSizeBeforeSafeMode + sizeof(boot.android_safe_mode));
    require(safeMode(boot));
}

void theSafeWordIsFollowedOnlyByTheDisplayEdgesPointerAndTheApiIsTheOneThatAddedIt()
{
    /* Nothing but the display edges pointer (runtime API 53, in its own test)
     * may follow the safe word unnoticed. */
    require(bootSizeBeforeSafeMode + sizeof(std::uint32_t) <=
            sizeof(kernarium_runtime_boot));
    require(offsetof(kernarium_runtime_boot, android_display_edges) >=
            bootSizeBeforeSafeMode + sizeof(std::uint32_t));
    require(offsetof(kernarium_runtime_boot, android_display_edges) -
                bootSizeBeforeSafeMode <=
            sizeof(void*));
    require(KERNARIUM_RUNTIME_API_VERSION >= 47U);
}

} // namespace

int main()
{
    static constexpr uml::testing::NamedTest tests[] = {
        {"a-request-that-states-nothing-boots-the-releases-own-ramdisk",
         aRequestThatStatesNothingBootsTheReleasesOwnRamdisk},
        {"any-nonzero-word-asks-for-the-root-boot",
         anyNonzeroWordAsksForTheRootBoot},
        {"a-request-that-ends-before-the-word-never-states-it",
         aRequestThatEndsBeforeTheWordNeverStatesIt},
        {"the-word-is-followed-by-the-safe-word-and-the-api-is-the-one-that-added-it",
         theWordIsFollowedByTheSafeWordAndTheApiIsTheOneThatAddedIt},
        {"a-request-that-states-nothing-starts-normally",
         aRequestThatStatesNothingStartsNormally},
        {"any-nonzero-safe-word-asks-for-the-safe-start",
         anyNonzeroSafeWordAsksForTheSafeStart},
        {"a-request-that-ends-before-the-safe-word-never-states-it",
         aRequestThatEndsBeforeTheSafeWordNeverStatesIt},
        {"the-safe-word-is-followed-only-by-the-display-edges-pointer-and-the-api-is-the-one-that-added-it",
         theSafeWordIsFollowedOnlyByTheDisplayEdgesPointerAndTheApiIsTheOneThatAddedIt},
    };
    return uml::testing::runNamedTests(tests);
}
