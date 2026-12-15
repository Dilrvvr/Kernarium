# SPDX-License-Identifier: GPL-2.0-or-later

# GuestHost/UI is the runtime-free source every application and preview target
# compiles: the manifests of the three projects name it as a whole folder for
# Andarium, AndariumPreview, Deckarium, DeckariumPreview and Kernarium, and no
# preview target takes anything of GuestHost/Sources.
uml_add_tooling_test(
    NAME guesthost-ui-folder
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/guesthost/test_ui_folder.py
        --repository ${PROJECT_SOURCE_DIR}
    LABELS guesthost;andarium;deckarium;kernarium
    TIMEOUT 60
)
