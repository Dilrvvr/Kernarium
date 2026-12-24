// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * A suspended process hears no notice of a change of the host's power mode, and
 * the count of its active cores has no notice at all: the return to the app has
 * the stall watch read both again, and its record says what it found.
 */
#include "emulator_test_support.hpp"
#include "require.hpp"
#include "scratch_directory.hpp"
#include "session_record.hpp"
#include "stall_watch.hpp"
#include "uml/emulator.h"
#include "wait_until.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>

namespace {

using uml::testing::require;

/* A host whose Low Power Mode and active core count the test moves with no
 * notice, as they move while the process is suspended. */
struct UnnotifiedHost final : uml::platform::HostThermalProvider {
    static inline std::atomic<bool> lowPowerMode{false};
    static inline std::atomic<std::uint8_t> activeProcessors{6};

    uml::platform::HostThermalState state() noexcept override {
        uml::platform::HostThermalState result;
        result.lowPowerMode = lowPowerMode.load();
        result.activeProcessors = activeProcessors.load();
        return result;
    }
};

/* Whether the record has a power transition that ends in `figures`: Low Power
 * Mode (1 for on), then the active core count. */
bool recordsPowerChange(const std::filesystem::path& record, std::string_view figures) {
    std::ifstream file{record, std::ios::binary};
    for (std::string line; std::getline(file, line);)
        if (line.starts_with("power ") && line.ends_with(figures))
            return true;
    return false;
}

} // namespace

int main() {
    const uml::testing::ScratchSubdirectory directory{"uml-return-host-state.XXXXXX"};
    const auto record = directory.path() / "session";
    require(uml::runtime::begin_session_record(record.string(), {}), "begin the record");
    {
        const auto watch = uml::runtime::start_stall_watch(std::make_unique<UnnotifiedHost>());
        require(watch != nullptr);
        const auto emulator = uml::testing::create_emulator({
            .abi_version = UML_EMULATOR_ABI_VERSION,
            .struct_size = sizeof(uml_emulator_config),
        });
        /* The app is left. No console answers, so the guest is left running. */
        (void)uml_emulator_quiesce(emulator.get(), nullptr);
        UnnotifiedHost::lowPowerMode = true;
        UnnotifiedHost::activeProcessors = 4;
        require(uml_emulator_resume(emulator.get()) == UML_EMULATOR_OK);
        require(uml::testing::waitUntil(
                    [&] { return recordsPowerChange(record, " 1 4"); }, std::chrono::seconds{20}),
            "the return did not record the power mode and core count");
    }
    uml::runtime::reset_session_record();
}
