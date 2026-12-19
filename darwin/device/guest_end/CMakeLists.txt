# SPDX-License-Identifier: GPL-2.0-or-later
#
# The registry through which a device learns that its guest is ending, shared
# by the devices that hold guest requests and by the runtime that receives the
# kernel's report, and the one through which a device settles its host work
# before the process ends without unwinding (exit_drain.hpp). A static library
# keeps each table a single object in every final link, as for the socket
# paths.

add_library(uml_device_guest_end STATIC guest_end.cpp exit_drain.cpp)
add_library(UML::DeviceGuestEnd ALIAS uml_device_guest_end)
uml_declare_architecture_target(uml_device_guest_end device)
target_include_directories(uml_device_guest_end PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# The handler of the signals a host fault raises: it removes the socket paths,
# settles the host's GPU work through the drain, then ends the process.
add_library(uml_device_host_fault STATIC host_fault.cpp)
add_library(UML::DeviceHostFault ALIAS uml_device_host_fault)
uml_declare_architecture_target(uml_device_host_fault device)
target_include_directories(uml_device_host_fault PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(uml_device_host_fault PUBLIC UML::DeviceGuestEnd UML::DeviceSocketPaths)
