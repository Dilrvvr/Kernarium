// SPDX-License-Identifier: GPL-2.0-or-later

#include "host_environment.hpp"
#include "named_tests.hpp"
#include "require.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unistd.h>

namespace {

using uml::testing::require;
namespace platform = uml::platform;

constexpr std::uint64_t mib = 1024ULL * 1024ULL;

/* Leaves the environment and the launch option as the case found them. */
class LimitScope final {
public:
	LimitScope()
	{
		if (const char *value = std::getenv(platform::memory_limit_variable)) {
			had_ = true;
			saved_ = value;
		}
		::unsetenv(platform::memory_limit_variable);
		platform::set_configured_process_memory_limit(0);
	}

	~LimitScope()
	{
		platform::set_memory_planning_limit_bytes(0);
		platform::set_configured_process_memory_limit(0);
		if (had_)
			::setenv(platform::memory_limit_variable, saved_.c_str(), 1);
		else
			::unsetenv(platform::memory_limit_variable);
	}

	LimitScope(const LimitScope &) = delete;
	LimitScope &operator=(const LimitScope &) = delete;

private:
	bool had_{};
	std::string saved_;
};

void setVariable(const char *value)
{
	require(::setenv(platform::memory_limit_variable, value, 1) == 0);
}

/* What `body` writes to stderr. */
std::string capturingStderr(void (*body)())
{
	std::fflush(stderr);
	int channel[2];
	require(::pipe(channel) == 0);
	const int saved = ::dup(STDERR_FILENO);
	require(saved >= 0);
	::dup2(channel[1], STDERR_FILENO);
	::close(channel[1]);
	body();
	std::fflush(stderr);
	::dup2(saved, STDERR_FILENO);
	::close(saved);
	std::string text;
	char buffer[256];
	while (const auto count = ::read(channel[0], buffer, sizeof buffer)) {
		if (count < 0)
			break;
		text.append(buffer, static_cast<std::size_t>(count));
	}
	::close(channel[0]);
	return text;
}

/* A question that changes nothing reads the limit without the once-only line a
 * malformed variable prints, and leaves that line for the first read that
 * reports. This case runs first: nothing before it has used the report up. */
void theQuietReadDoesNotReportAMalformedVariableOrUseUpItsReport()
{
	const LimitScope scope;
	setVariable("not-a-number");
	require(capturingStderr([] {
		(void)platform::quiet_process_memory_limit_bytes();
	}).empty(), "the quiet read reported a malformed variable");
	/* The launch's read of the limit is as quiet, and before the first
	 * reporting read it is the one that would use the report up. */
	require(capturingStderr([] {
		(void)platform::prospective_process_memory_limit_bytes(0);
	}).empty(), "the launch's read reported a malformed variable");
	const auto first = capturingStderr([] {
		(void)platform::process_memory_limit_bytes();
	});
	require(first.find("is not a whole number of MiB") != std::string::npos,
		"the first reporting read did not report: the quiet one used it up");
	require(capturingStderr([] {
		(void)platform::process_memory_limit_bytes();
	}).empty(), "the report is not once only");
	/* The same figure as the reporting read for a good value and for the
	 * launch option. */
	setVariable("2867");
	require(platform::quiet_process_memory_limit_bytes() ==
			platform::process_memory_limit_bytes(),
		"the quiet read gave another figure");
	platform::set_configured_process_memory_limit(1536 * mib);
	require(platform::quiet_process_memory_limit_bytes() ==
			platform::process_memory_limit_bytes(),
		"the quiet read ignored the launch option");
}

void theVariableIsAWholeNumberOfMebibytes()
{
	require(platform::parse_memory_limit_mib("2867") == 2867 * mib);
	require(platform::parse_memory_limit_mib("1") == mib);
	require(platform::parse_memory_limit_mib("1048576") == 1048576 * mib);
	for (const char *refused : {"", "0", "00", "-1", "+5", "1.5", "2867M",
		     "2867 ", " 2867", "0x10", "1048577", "99999999999999999999"})
		require(platform::parse_memory_limit_mib(refused) == 0, refused);
	require(platform::parse_memory_limit_mib(nullptr) == 0);
}

void theHostsOwnLimitAlwaysWins()
{
	require(platform::resolve_process_memory_limit(0, 0) == 0);
	require(platform::resolve_process_memory_limit(0, 2867 * mib) ==
		2867 * mib);
	require(platform::resolve_process_memory_limit(2900 * mib, 0) ==
		2900 * mib);
	require(platform::resolve_process_memory_limit(2900 * mib, 1536 * mib) ==
		2900 * mib);
	require(platform::resolve_process_memory_limit(1536 * mib, 2900 * mib) ==
		1536 * mib);
}

void theLaunchStatesTheLimitByOptionOrVariable()
{
	const LimitScope scope;
	require(platform::configured_process_memory_limit_bytes() == 0);

	setVariable("2867");
	require(platform::configured_process_memory_limit_bytes() == 2867 * mib);

	/* The option is the launch's own word, so it beats the variable, and
	 * withdrawing it gives the variable back. */
	platform::set_configured_process_memory_limit(2048 * mib);
	require(platform::configured_process_memory_limit_bytes() == 2048 * mib);
	platform::set_configured_process_memory_limit(0);
	require(platform::configured_process_memory_limit_bytes() == 2867 * mib);

	/* A variable that is not a whole number of MiB states nothing. */
	setVariable("2867M");
	require(platform::configured_process_memory_limit_bytes() == 0);
	setVariable("");
	require(platform::configured_process_memory_limit_bytes() == 0);
}

/* A launch reads the limit its run will have before the run publishes the
 * option: the option stated, else the variable, never the option an earlier
 * run left published, and without any change. */
void aLaunchReadsTheLimitItsRunWillHave()
{
	const LimitScope scope;
	const auto host = platform::process_memory_limit_bytes();
	if (host != 0) {
		/* The host's own limit wins over anything stated. */
		require(platform::prospective_process_memory_limit_bytes(0) ==
			host);
		require(platform::prospective_process_memory_limit_bytes(
				1536 * mib) == host);
		return;
	}
	require(platform::prospective_process_memory_limit_bytes(0) == 0);
	require(platform::prospective_process_memory_limit_bytes(1536 * mib) ==
		1536 * mib);

	setVariable("2867");
	require(platform::prospective_process_memory_limit_bytes(0) ==
		2867 * mib);
	require(platform::prospective_process_memory_limit_bytes(1536 * mib) ==
		1536 * mib);

	/* An option an earlier run published is not the next run's. */
	platform::set_configured_process_memory_limit(2048 * mib);
	require(platform::prospective_process_memory_limit_bytes(0) ==
		2867 * mib);
	require(platform::prospective_process_memory_limit_bytes(1536 * mib) ==
		1536 * mib);
	::unsetenv(platform::memory_limit_variable);
	require(platform::prospective_process_memory_limit_bytes(0) == 0);

	/* It publishes nothing. */
	require(platform::configured_process_memory_limit_bytes() ==
		2048 * mib);
	platform::set_configured_process_memory_limit(0);
	require(platform::configured_process_memory_limit_bytes() == 0);

	/* A variable that names no whole number of MiB states nothing. */
	setVariable("2867M");
	require(platform::prospective_process_memory_limit_bytes(0) == 0);
}

void aHostWithoutALimitTakesTheStatedOne()
{
	const LimitScope scope;
	/* macOS sets no limit on an ordinary process. A host that does set one
	 * is iOS, where the stated limit changes nothing. */
	const auto host = platform::process_memory_limit_bytes();
	require(!platform::process_memory_limit_is_virtual());

	setVariable("2867");
	if (host == 0) {
		require(platform::process_memory_limit_bytes() == 2867 * mib);
		require(platform::process_memory_limit_is_virtual());
		platform::set_configured_process_memory_limit(1536 * mib);
		require(platform::process_memory_limit_bytes() == 1536 * mib);
		platform::set_configured_process_memory_limit(0);
	} else {
		require(!platform::process_memory_limit_is_virtual());
	}

	::unsetenv(platform::memory_limit_variable);
	require(platform::process_memory_limit_bytes() == host);
	require(!platform::process_memory_limit_is_virtual());
}

void aPlanningLimitLeavesTheProcessLimitAlone()
{
	const LimitScope scope;
	setVariable("8192");
	const auto processLimit = platform::process_memory_limit_bytes();
	require(platform::memory_planning_limit_bytes() == processLimit);

	platform::set_memory_planning_limit_bytes(6144 * mib);
	require(platform::memory_planning_limit_bytes() == 6144 * mib);
	require(platform::memory_planning_limit_bytes(true) == 6144 * mib);
	require(platform::process_memory_limit_bytes() == processLimit);
	require(platform::quiet_process_memory_limit_bytes() == processLimit);

	platform::set_memory_planning_limit_bytes(0);
	require(platform::memory_planning_limit_bytes() == processLimit);
}

} // namespace

int main()
{
	static constexpr uml::testing::NamedTest tests[] {
		{"the-quiet-read-does-not-report-or-use-up-the-report",
			theQuietReadDoesNotReportAMalformedVariableOrUseUpItsReport},
		{"the-variable-is-a-whole-number-of-mebibytes",
			theVariableIsAWholeNumberOfMebibytes},
		{"the-hosts-own-limit-always-wins", theHostsOwnLimitAlwaysWins},
		{"the-launch-states-the-limit-by-option-or-variable",
			theLaunchStatesTheLimitByOptionOrVariable},
		{"a-launch-reads-the-limit-its-run-will-have",
			aLaunchReadsTheLimitItsRunWillHave},
		{"a-host-without-a-limit-takes-the-stated-one",
			aHostWithoutALimitTakesTheStatedOne},
		{"a-planning-limit-leaves-the-process-limit-alone",
			aPlanningLimitLeavesTheProcessLimitAlone},
	};
	return uml::testing::runNamedTests(tests);
}
