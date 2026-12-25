# SPDX-License-Identifier: GPL-2.0-or-later

# Programs that the root images' producers compile into them, as far as they
# run on any host: the Deckarium image's battery service model
# (tools/rootfs/steam-x86_64/battery): its frames and what UPower says of them.
add_executable(uml_steam_battery_state_tests steam_battery_state_tests.cpp)
target_include_directories(
    uml_steam_battery_state_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/tools/rootfs/steam-x86_64/battery
)
target_link_libraries(uml_steam_battery_state_tests PRIVATE uml_test_require)
uml_add_unit_test(NAME steam-battery-state
    COMMAND uml_steam_battery_state_tests
    LABELS "rootfs;steam;battery"
)

# The Deckarium image's text service (tools/rootfs/steam-x86_64/text): its
# requests, the key codes it borrows and the pace of a text.
add_executable(uml_steam_text_tests steam_text_tests.cpp)
target_include_directories(
    uml_steam_text_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/tools/rootfs/steam-x86_64/text
)
target_link_libraries(uml_steam_text_tests PRIVATE uml_test_require)
uml_add_unit_test(NAME steam-text-input
    COMMAND uml_steam_text_tests
    LABELS "rootfs;steam;text"
)
