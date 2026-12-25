# SPDX-License-Identifier: GPL-2.0-or-later

# The Mach-O reader that the gadget-layout, gadget-label and bundle-identifier
# tests share, on small synthetic files: those tests need built images, which
# a tooling tree lacks.
uml_add_tooling_test(
    NAME macho-reader
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/support/test_macho.py
    LABELS cpu;emulator
    TIMEOUT 60
)

# The interruption runner reads a booted Simulator device's processes from
# `ps`, whose rows of a process with multi-line arguments include lines that
# are no process; the runner ignores them rather than failing before it runs
# either test binary. The same test holds every interruption case to one of the
# runner's shards.
uml_add_tooling_test(
    NAME apple-audio-interruption-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/support/test_run_ios_interruption.py
        --runner ${PROJECT_SOURCE_DIR}/tests/integration/audio/run_ios_interruption.py
    LABELS device;audio
    TIMEOUT 60
)

# The wrapper of a packaging row that expects the checker to refuse an input,
# which holds the exit status that a CTest output expression would ignore.
uml_add_tooling_test(
    NAME expect-refusal-wrapper
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/support/test_expect_refusal.py
    LABELS audit
    TIMEOUT 60
)

uml_add_tooling_test(
    NAME replacement-boot-launcher-sample
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/support/test_launcher_sample.py
    LABELS guest
    TIMEOUT 30
)

# The listing that the tree-reading tooling tests share judges the files Git
# lists and never one it ignores (the dependency sources under external/, the
# nested Deckarium clone, build folders), where a checkout holds such files; a
# tree without Git is walked.
uml_add_tooling_test(
    NAME tooling-tracked-tree
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/support/test_tracked_tree.py
    LABELS audit
    TIMEOUT 60
)
