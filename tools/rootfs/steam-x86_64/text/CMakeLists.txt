# SPDX-License-Identifier: GPL-2.0-or-later
cmake_minimum_required(VERSION 3.27)
project(KernariumText LANGUAGES CXX)

if(
    NOT UML_STEAM_VERIFIED_SDK
    OR NOT CMAKE_SYSTEM_NAME STREQUAL "Linux"
    OR NOT CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64"
)
    message(FATAL_ERROR "Build the text service in the x86-64 Deckarium builder root")
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(xcb REQUIRED IMPORTED_TARGET xcb xcb-xinput xcb-xkb xcb-xtest)

add_executable(kernarium-text main.cpp kwin_input.cpp x_keyboard.cpp)
target_link_libraries(kernarium-text PRIVATE PkgConfig::xcb)
target_compile_features(kernarium-text PRIVATE cxx_std_20)
target_compile_options(kernarium-text PRIVATE -Wall -Wextra -Werror)
