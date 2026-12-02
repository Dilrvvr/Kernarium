// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdio>
#include <cstring>

namespace kernarium::audiooutput {

/* The environment variable that asks a launch for the null audio output, the
 * sink behind the macOS launcher's --audio-output=null: the guest hears its
 * device play in real time, and nothing reaches the host's speakers. A test of
 * the iOS Simulator sets it so that the Mac that hosts the run stays quiet.
 * Only the Simulator runtimes (KERNARIUM_SIMULATOR_AUDIO_OUTPUT) include this
 * header, so only they contain the name; the packaging script refuses a device
 * runtime that does, and the archive check refuses an application. */
inline constexpr char outputVariable[] = "KERNARIUM_AUDIO_OUTPUT";

enum class OutputRequest { host, null, invalid };

/* "null" asks for the null output, and "host", an empty value and an unset
 * variable ask for the host's output, which a test whose subject is the real
 * output route states by name. Anything else is a mistake of the driver that
 * the runtime reports and does not act on, so a misspelt value never mutes (or
 * unmutes) a run by guesswork. */
[[nodiscard]] inline OutputRequest parseOutput(const char* value) noexcept
{
    if (value == nullptr || value[0] == '\0' ||
        std::strcmp(value, "host") == 0)
        return OutputRequest::host;
    return std::strcmp(value, "null") == 0 ? OutputRequest::null
                                           : OutputRequest::invalid;
}

/* The output a launch gets, in the enumerators of `Mode`
 * (uml::audio::OutputMode in the runtime): `requested` is the variable's
 * value, and `log` the stream that says which output the launch got, which a
 * test run reads. A mistaken value is reported and gets the host's output. The
 * runtime hands the result to the audio service, so what a null request gets
 * is decided here and nowhere else. */
template <typename Mode>
[[nodiscard]] inline Mode selectOutput(const char* requested, std::FILE* log)
{
    switch (parseOutput(requested)) {
    case OutputRequest::null:
        std::fputs(
            "Kernarium: the guest's audio output is the null output for this "
            "launch\n",
            log);
        return Mode::null;
    case OutputRequest::invalid:
        std::fprintf(
            log,
            "Kernarium: %s must be null or host, not '%s'; the host's output "
            "is used\n",
            outputVariable,
            requested);
        break;
    case OutputRequest::host:
        break;
    }
    return Mode::host;
}

} // namespace kernarium::audiooutput
