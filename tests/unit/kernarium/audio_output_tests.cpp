// SPDX-License-Identifier: GPL-2.0-or-later

#include "KernariumAudioOutput.hpp"
#include "require.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

using kernarium::audiooutput::OutputRequest;
using kernarium::audiooutput::parseOutput;
using kernarium::audiooutput::selectOutput;
using uml::testing::require;

/* The enumerators of uml::audio::OutputMode, which the runtime instantiates
 * selectOutput with (that translation unit does not compile unless they match). */
enum class Mode { host, null };

/* What a launch with `requested` gets, and what the runtime said of it. */
struct Selection {
    Mode mode;
    std::string said;
};

Selection select(const char* requested)
{
    std::FILE* log = std::tmpfile();
    require(log != nullptr, "a scratch stream");
    const Mode mode = selectOutput<Mode>(requested, log);
    std::rewind(log);
    std::string said;
    for (int c = std::fgetc(log); c != EOF; c = std::fgetc(log))
        said.push_back(static_cast<char>(c));
    std::fclose(log);
    return {mode, said};
}

/* A launch that says nothing gets the host's output, and so does one that
 * states it: a test whose subject is the real output route says "host". */
void test_a_launch_that_asks_for_nothing_gets_the_host_output()
{
    require(parseOutput(nullptr) == OutputRequest::host,
        "an unset variable is the host's output");
    require(parseOutput("") == OutputRequest::host,
        "an empty variable is the host's output");
    require(parseOutput("host") == OutputRequest::host,
        "host states the host's output");
}

/* Only "null" asks for the silent output. */
void test_null_asks_for_the_null_output()
{
    require(parseOutput("null") == OutputRequest::null,
        "null is the null output");
}

/* Anything else is the driver's mistake. It is reported and acts as no
 * request, so a misspelt value never silences a run by guesswork. */
void test_anything_else_is_a_mistake()
{
    for (const char* value : {"Null", "NULL", "none", "silent", "mute", "off",
             "0", "1", "true", " null", "null ", "nul", "host ", "Host"})
        require(parseOutput(value) == OutputRequest::invalid, value);
}

/* What the audio service is handed: a null request gets the null output, and
 * the runtime says so. Returning the host's output after saying it would
 * leave a test run audible with a log that claims it is not. */
void test_a_null_request_gets_the_null_output_and_says_so()
{
    const auto got = select("null");
    require(got.mode == Mode::null, "null selects the null output");
    require(got.said == "Kernarium: the guest's audio output is the null "
                        "output for this launch\n",
        got.said.c_str());
}

/* Every other launch gets the host's output, and only a mistake is reported. */
void test_every_other_launch_gets_the_host_output()
{
    for (const char* value : {static_cast<const char*>(nullptr), "", "host"}) {
        const auto got = select(value);
        require(got.mode == Mode::host, "the host's output");
        require(got.said.empty(), "nothing is said of an ordinary launch");
    }
    for (const char* value : {"Null", "mute", "nul", "null ", "1"}) {
        const auto got = select(value);
        require(got.mode == Mode::host, value);
        require(got.said.find("KERNARIUM_AUDIO_OUTPUT must be null or host") !=
                std::string::npos,
            value);
        require(got.said.find(std::string {"not '"} + value + "'") !=
                std::string::npos,
            value);
    }
}

/* The name a driver sets is part of the contract, and the packaging script and
 * the archive check look for it. */
void test_the_name_is_the_documented_one()
{
    require(std::strcmp(kernarium::audiooutput::outputVariable,
                "KERNARIUM_AUDIO_OUTPUT") == 0,
        "the variable's name");
}

} // namespace

int main()
{
    test_a_launch_that_asks_for_nothing_gets_the_host_output();
    test_null_asks_for_the_null_output();
    test_anything_else_is_a_mistake();
    test_a_null_request_gets_the_null_output_and_says_so();
    test_every_other_launch_gets_the_host_output();
    test_the_name_is_the_documented_one();
    std::puts("audio output tests passed");
    return EXIT_SUCCESS;
}
