# SPDX-License-Identifier: GPL-2.0-or-later
cmake_minimum_required(VERSION 3.27)
project(KernariumBattery LANGUAGES CXX)

if(
    NOT UML_STEAM_VERIFIED_SDK
    OR NOT CMAKE_SYSTEM_NAME STREQUAL "Linux"
    OR NOT CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64"
)
    message(FATAL_ERROR "Build the battery service in the x86-64 Deckarium builder root")
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(systemd REQUIRED IMPORTED_TARGET libsystemd)

add_executable(kernarium-battery main.cpp)
target_link_libraries(kernarium-battery PRIVATE PkgConfig::systemd)
target_compile_features(kernarium-battery PRIVATE cxx_std_20)
target_compile_options(kernarium-battery PRIVATE -Wall -Wextra -Werror)
