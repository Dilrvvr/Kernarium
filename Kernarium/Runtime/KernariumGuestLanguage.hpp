// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "KernariumRuntime.h"
#include "block/android_language.hpp"

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>

namespace kernarium::language {

/* The language an Android guest's Setup Wizard starts in (runtime API 68): the
 * tag of the kernel argument androidboot.kernarium.language, which the
 * release's command-line file cannot set. The form and its length are
 * uml::android's (android_language.hpp, which the macOS launcher shares). A
 * tag is never a reason to fail a boot: one that is not valid is dropped with
 * a line, and the boot carries no argument. */

/* What a request states before the language was added to it. */
inline constexpr std::size_t bootSizeBeforeLanguage =
    offsetof(kernarium_runtime_boot, android_language);

/* The tag `boot` states: the text when its struct_size covers the field and the
 * text is valid, and none otherwise. An older caller, whose request ends before
 * the field, states none. At most one byte past the longest tag is read of the
 * caller's string. */
[[nodiscard]] inline std::string requestedTag(
    const kernarium_runtime_boot& boot, std::FILE* log)
{
    if (boot.struct_size < bootSizeBeforeLanguage + sizeof(boot.android_language) ||
        boot.android_language == nullptr || boot.android_language[0] == '\0')
        return {};
    const std::size_t length = ::strnlen(
        boot.android_language, uml::android::languageMaximumLength + 1U);
    const std::string_view tag {boot.android_language, length};
    if (uml::android::validLanguageTag(tag))
        return std::string {tag};
    std::fputs("Kernarium: ignoring an invalid language tag\n", log);
    return {};
}

} // namespace kernarium::language
