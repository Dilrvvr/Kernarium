# SPDX-License-Identifier: GPL-2.0-or-later

# Fails when the units a diagnostics build rewrote (one line each in the
# libraries.txt the rewriter writes) are more than the per-library counter
# tables of the report hold (library_slots, aot_diagnostics.hpp). Run with
# -DLIBRARIES=<libraries.txt> -DSLOTS=<library_slots> -P.

if(NOT DEFINED LIBRARIES OR NOT DEFINED SLOTS)
    message(FATAL_ERROR "LIBRARIES and SLOTS are required")
endif()
file(STRINGS "${LIBRARIES}" _units REGEX "^[0-9]+.")
list(LENGTH _units _count)
if(_count EQUAL 0)
    message(FATAL_ERROR "${LIBRARIES} names no unit")
endif()
if(_count GREATER SLOTS)
    message(
        FATAL_ERROR
        "${LIBRARIES} names ${_count} units (libraries, boot images and test "
        "fixtures), more than the ${SLOTS} the diagnostics report keeps "
        "counters for: raise library_slots in "
        "darwin/cpu/arm64/aot/aot_diagnostics.hpp"
    )
endif()
