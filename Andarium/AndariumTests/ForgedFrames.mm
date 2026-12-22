// SPDX-License-Identifier: GPL-2.0-or-later
#import "ForgedFrames.h"

#include <cstddef>
#include <cstring>

#include <mach-o/loader.h>
#include <sys/mman.h>
#include <unistd.h>

namespace {

struct ForgedImage {
    mach_header_64 header;
    segment_command_64 text;
    section_64 sections[2];
    uint32_t places[3];
};

const ForgedImage& forgedImage() {
    static const ForgedImage made = [] {
        ForgedImage image = {};
        image.header.magic = MH_MAGIC_64;
        image.header.filetype = MH_DYLIB;
        image.header.sizeofcmds = sizeof(image.text) + sizeof(image.sections);
        image.text.cmd = LC_SEGMENT_64;
        image.text.cmdsize = image.header.sizeofcmds;
        strlcpy(image.text.segname, SEG_TEXT, sizeof(image.text.segname));
        image.text.nsects = 2;
        for (size_t index = 0; index < 2; ++index) {
            section_64& section = image.sections[index];
            section.addr = offsetof(ForgedImage, places) + 2 * index * sizeof(image.places[0]);
            section.size = sizeof(image.places[0]);
            section.flags = S_ATTR_PURE_INSTRUCTIONS;
        }
        return image;
    }();
    return made;
}

const char* pathWithoutAnEnd() {
    static const char* const made = [] {
        const size_t page = static_cast<size_t>(getpagesize());
        char* const pages = static_cast<char*>(
            mmap(nullptr, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0));
        const char folder[] = {'/', 'f', 'o', 'l', 'd', 'e', 'r'};
        memcpy(pages + page - sizeof(folder), folder, sizeof(folder));
        mprotect(pages + page, page, PROT_NONE);
        return pages + page - sizeof(folder);
    }();
    return made;
}

} // namespace

bool andarium_test_forged_images(dyld_all_image_infos* list) {
    static const dyld_image_info image = {
        reinterpret_cast<const mach_header*>(&forgedImage().header), pathWithoutAnEnd(), 0};
    *list = {};
    list->infoArray = &image;
    list->infoArrayCount = 1;
    return true;
}

const void* andarium_test_forged_place(int index) {
    return &forgedImage().places[index];
}

__attribute__((noinline)) void andarium_test_wait_under_forged_frame(
    semaphore_t told, const void* caller, const void* next) {
    const void* record[2] = {next != nullptr ? next : __builtin_frame_address(0), caller};
    // The wait is a system call's stub, which makes no frame: the record is the first one above it.
    register uint64_t semaphore asm("x0") = told;
    asm volatile("mov x19, x29\n"
                 "mov x29, %1\n"
                 "bl _semaphore_wait\n"
                 "mov x29, x19\n"
        : "+r"(semaphore)
        : "r"(record)
        : "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14",
        "x15", "x16", "x17", "x19", "lr", "cc", "memory");
}
