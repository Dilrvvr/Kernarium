// SPDX-License-Identifier: GPL-2.0-or-later

/* Counts the VideoToolbox sessions a process creates.
 *
 * A dynamic-library interposer for a measurement, not a test: it is inserted into a test binary
 * with DYLD_INSERT_LIBRARIES and prints one line to stderr when the process ends,
 *
 *   video sessions: compression 12 (failed 0), decompression 3 (failed 0)
 *
 * counting every VTCompressionSessionCreate and VTDecompressionSessionCreate the process makes,
 * whether the system gave it a session or not. The count lives here and nowhere in the product, so
 * the figure of a test is what the product did and not what it was asked to report. */

#include <CoreMedia/CoreMedia.h>
#include <VideoToolbox/VideoToolbox.h>

#include <atomic>
#include <cstdio>

namespace {

std::atomic<unsigned> compressionCreated{0};
std::atomic<unsigned> compressionFailed{0};
std::atomic<unsigned> decompressionCreated{0};
std::atomic<unsigned> decompressionFailed{0};

OSStatus countedCompressionCreate(CFAllocatorRef allocator, int32_t width, int32_t height,
                                  CMVideoCodecType codec, CFDictionaryRef specification,
                                  CFDictionaryRef attributes, CFAllocatorRef compressedAllocator,
                                  VTCompressionOutputCallback callback, void* refcon,
                                  VTCompressionSessionRef* session) {
    const OSStatus status =
        VTCompressionSessionCreate(allocator, width, height, codec, specification, attributes,
                                   compressedAllocator, callback, refcon, session);
    ++(status == noErr ? compressionCreated : compressionFailed);
    return status;
}

OSStatus countedDecompressionCreate(CFAllocatorRef allocator, CMVideoFormatDescriptionRef format,
                                    CFDictionaryRef specification, CFDictionaryRef attributes,
                                    const VTDecompressionOutputCallbackRecord* callback,
                                    VTDecompressionSessionRef* session) {
    const OSStatus status =
        VTDecompressionSessionCreate(allocator, format, specification, attributes, callback, session);
    ++(status == noErr ? decompressionCreated : decompressionFailed);
    return status;
}

struct Report {
    ~Report() {
        std::fprintf(stderr, "video sessions: compression %u (failed %u), decompression %u (failed %u)\n",
                     compressionCreated.load(), compressionFailed.load(), decompressionCreated.load(),
                     decompressionFailed.load());
    }
} report;

struct Interpose {
    const void* replacement;
    const void* replacee;
};

__attribute__((used)) const Interpose interposeCompression
    __attribute__((section("__DATA,__interpose"))) = {
        reinterpret_cast<const void*>(&countedCompressionCreate),
        reinterpret_cast<const void*>(&VTCompressionSessionCreate)};
__attribute__((used)) const Interpose interposeDecompression
    __attribute__((section("__DATA,__interpose"))) = {
        reinterpret_cast<const void*>(&countedDecompressionCreate),
        reinterpret_cast<const void*>(&VTDecompressionSessionCreate)};

} // namespace
