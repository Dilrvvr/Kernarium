// SPDX-License-Identifier: GPL-2.0-or-later

#include "cold_metal_shader_cache.hpp"
#include "require.hpp"
#include "scratch_directory.hpp"

#include <sys/wait.h>
#include <unistd.h>

#include <fstream>
#include <string>

namespace {

using uml::testing::require;
using uml::testing::ScratchSubdirectory;
namespace fs = std::filesystem;

void write(const fs::path& file) {
    fs::create_directories(file.parent_path());
    std::ofstream stream(file, std::ios::binary);
    stream << "compiled";
    require(stream.good());
}

/* A number no process has any more. */
pid_t goneProcess() {
    const pid_t child = fork();
    require(child >= 0);
    if (child == 0)
        _exit(0);
    int status = 0;
    require(waitpid(child, &status, 0) == child);
    return child;
}

void theDirectoryIsEmptyEvenWhereOneWasLeft() {
    const ScratchSubdirectory root{"uml-cold-metal-XXXXXX"};
    const auto own = root.path() / std::to_string(getpid());
    write(own / "functions.data");
    std::string reason;
    const auto directory = uml::gpu::use_cold_metal_shader_cache(root.path(), reason);
    require(directory.has_value());
    require(reason.empty());
    require(*directory == own);
    require(fs::is_directory(*directory));
    require(fs::is_empty(*directory));
}

/* A killed launch's directory goes; a running launch's, another user's
 * process's and whatever no launch made stay. */
void onlyTheDirectoriesOfGoneProcessesAreRemoved() {
    const ScratchSubdirectory root{"uml-cold-metal-XXXXXX"};
    const auto gone = root.path() / std::to_string(goneProcess());
    const auto running = root.path() / std::to_string(getppid());
    const auto another_users = root.path() / "1";
    const auto unnamed = root.path() / "kept-1";
    for (const auto& directory : {gone, running, another_users, unnamed})
        write(directory / "functions.data");
    std::string reason;
    require(uml::gpu::use_cold_metal_shader_cache(root.path(), reason).has_value());
    require(!fs::exists(gone));
    require(fs::exists(running / "functions.data"));
    require(fs::exists(another_users / "functions.data"));
    require(fs::exists(unnamed / "functions.data"));
}

void aParentThatIsAFileIsRefusedWithItsReason() {
    const ScratchSubdirectory root{"uml-cold-metal-XXXXXX"};
    const auto file = root.path() / "file";
    write(file);
    std::string reason;
    require(!uml::gpu::use_cold_metal_shader_cache(file, reason));
    require(!reason.empty());
}

void theDirectoryIsRemovedWhenTheLaunchEnds() {
    const ScratchSubdirectory root{"uml-cold-metal-XXXXXX"};
    std::string reason;
    const auto directory = uml::gpu::use_cold_metal_shader_cache(root.path(), reason);
    require(directory.has_value());
    write(*directory / "16777235_594" / "functions.list");
    uml::gpu::remove_cold_metal_shader_cache(*directory);
    require(!fs::exists(*directory));
    require(fs::exists(root.path()));
}

/* The test binary has no Info.plist, as every process without a bundle
 * identifier: it has no cache of its own, and says so. */
void aProcessWithoutAnIdentifierHasNoneOfItsOwn() {
    std::string reason;
    require(!uml::gpu::use_own_cold_metal_shader_cache(reason));
    require(!reason.empty());
}

} // namespace

int main() {
    theDirectoryIsEmptyEvenWhereOneWasLeft();
    onlyTheDirectoriesOfGoneProcessesAreRemoved();
    aParentThatIsAFileIsRefusedWithItsReason();
    theDirectoryIsRemovedWhenTheLaunchEnds();
    aProcessWithoutAnIdentifierHasNoneOfItsOwn();
    return 0;
}
