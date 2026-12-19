# SPDX-License-Identifier: GPL-2.0-or-later
# Test-only video support; see README.md.
add_library(uml_test_synthetic_encoder INTERFACE)
add_library(UML::TestSyntheticEncoder ALIAS uml_test_synthetic_encoder)
target_include_directories(uml_test_synthetic_encoder INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(uml_test_synthetic_encoder INTERFACE UML::VideoEncoder)

# The machine-wide lock of the tests that open hardware video sessions (hardware_lock.hpp).
add_library(uml_test_video_hardware_lock INTERFACE)
add_library(UML::TestVideoHardwareLock ALIAS uml_test_video_hardware_lock)
target_include_directories(uml_test_video_hardware_lock INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})

# A measurement, not a test: inserted into a test binary with DYLD_INSERT_LIBRARIES, it prints how
# many VideoToolbox sessions the process created (session_counter.cpp).
add_library(uml_test_video_session_counter SHARED session_counter.cpp)
target_link_libraries(
    uml_test_video_session_counter
    PRIVATE "-framework CoreFoundation" "-framework CoreMedia" "-framework VideoToolbox"
)
