# SPDX-License-Identifier: GPL-2.0-or-later

# The rule for naming a host file in a UBD kernel argument, shared by every
# product that composes one.
add_library(uml_device_ubd_path INTERFACE)
add_library(UML::DeviceUbdPath ALIAS uml_device_ubd_path)
uml_declare_architecture_target(uml_device_ubd_path device)
target_include_directories(uml_device_ubd_path INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})

# How a launcher reads a kernel command line for the words it sets itself
# (quotes, every ASCII white space): one rule for the Android launchers, the
# release's command-line file and the launchers that take no such word at all.
add_library(uml_device_kernel_command_line INTERFACE)
add_library(UML::DeviceKernelCommandLine ALIAS uml_device_kernel_command_line)
uml_declare_architecture_target(uml_device_kernel_command_line device)
target_include_directories(
    uml_device_kernel_command_line
    INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}
)

# How soon a guest kernel writes dirty pages to its disks, as the kernel
# arguments every launch passes.
add_library(uml_device_guest_writeback INTERFACE)
add_library(UML::DeviceGuestWriteback ALIAS uml_device_guest_writeback)
uml_declare_architecture_target(uml_device_guest_writeback device)
target_include_directories(uml_device_guest_writeback INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})

add_library(
    uml_android_boot
    STATIC
    android_boot.cpp
    android_data_disk.cpp
    android_gpt.cpp
    android_identity.cpp
    android_layout.cpp
    android_release_identity.cpp
    sparse_gpt_disk.cpp
)
add_library(UML::AndroidBoot ALIAS uml_android_boot)
uml_declare_architecture_target(uml_android_boot device)
target_include_directories(uml_android_boot PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(
    uml_android_boot
    PUBLIC UML::DeviceUbdPath UML::DeviceKernelCommandLine
)

# The persistent data disk of an image boot, which the Kernarium runtime makes.
add_library(uml_image_boot STATIC image_data_disk.cpp)
add_library(UML::ImageBoot ALIAS uml_image_boot)
uml_declare_architecture_target(uml_image_boot device)
target_include_directories(uml_image_boot PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(uml_image_boot PUBLIC UML::AndroidBoot)

add_library(uml_boot_initramfs STATIC boot_initramfs.cpp)
add_library(UML::BootInitramfs ALIAS uml_boot_initramfs)
uml_declare_architecture_target(uml_boot_initramfs device)
target_include_directories(uml_boot_initramfs PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
