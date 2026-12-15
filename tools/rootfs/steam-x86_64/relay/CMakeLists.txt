# SPDX-License-Identifier: GPL-2.0-or-later
cmake_minimum_required(VERSION 3.27)
project(KernariumGamepadRelay LANGUAGES CXX)

if(NOT UML_STEAM_VERIFIED_SDK OR NOT CMAKE_SYSTEM_NAME STREQUAL "Linux"
   OR NOT CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64")
    message(FATAL_ERROR "Build the relay in the x86-64 Deckarium builder root")
endif()

set(RELAY_SOURCE_DIR "" CACHE PATH "Android gamepad source directory")
add_executable(kernarium-gamepad "${RELAY_SOURCE_DIR}/Relay.cpp" "${RELAY_SOURCE_DIR}/main.cpp")
target_include_directories(kernarium-gamepad PRIVATE compat)
target_compile_features(kernarium-gamepad PRIVATE cxx_std_20)
target_compile_options(kernarium-gamepad PRIVATE -Wall -Wextra -Werror)
