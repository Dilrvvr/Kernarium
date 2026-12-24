// SPDX-License-Identifier: GPL-2.0-or-later

// Replays a pipeline recording once on this host's GL display and says what
// could not be made, so that a recording is checked before it is accepted.

#include "pipeline_prewarm.hpp"

#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>

int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: %s <recording> <release id>\n", argv[0]);
        return 2;
    }
    std::ifstream file(argv[1], std::ios::binary);
    const std::string text(std::istreambuf_iterator<char>(file), {});
    const auto recording = uml::gpu::parsePipelineRecording(text, argv[2]);
    if (!file || !recording) {
        std::fprintf(stderr, "%s is not a recording of %s\n", argv[1], argv[2]);
        return 1;
    }
    uml::gpu::PrewarmGate gate(true);
    const auto counts = uml::gpu::replayOnHostGl(*recording, gate);
    if (!counts) {
        std::fprintf(stderr, "no host GL context\n");
        return 1;
    }
    std::printf("pipelines %zu replayed %zu failed %zu unused lines %zu\n",
        recording->pipelines.size(), counts->replayed, counts->failed, recording->damagedLines);
    return counts->failed == 0 && recording->damagedLines == 0 && !recording->pipelines.empty() ? 0
                                                                                                : 1;
}
