// SPDX-License-Identifier: GPL-2.0-or-later

// The guest's NDK ABI, linked against the libraries of the release under test.
using Size = __SIZE_TYPE__;
using U64 = __UINT64_TYPE__;
using U32 = __UINT32_TYPE__;
using I64 = __INT64_TYPE__;
using Byte = unsigned char;

struct AMediaCodec;
struct AMediaFormat;
struct BufferInfo {
    int offset;
    int size;
    I64 presentation_time;
    U32 flags;
};
struct Timespec {
    long seconds;
    long nanoseconds;
};

extern "C" {
char *getenv(const char *);
unsigned long getauxval(unsigned long);
int open(const char *, int, ...);
long read(int, void *, Size);
int close(int);
int dprintf(int, const char *, ...);
int clock_gettime(int, Timespec *);
void *memcpy(void *, const void *, Size);
void _exit(int);
void *dlsym(void *, const char *);
void ABinderProcess_startThreadPool();
AMediaCodec *AMediaCodec_createCodecByName(const char *);
AMediaCodec *AMediaCodec_createDecoderByType(const char *);
int AMediaCodec_getName(AMediaCodec *, char **);
void AMediaCodec_releaseName(AMediaCodec *, char *);
int AMediaCodec_configure(AMediaCodec *, const AMediaFormat *, void *, void *, U32);
int AMediaCodec_start(AMediaCodec *);
int AMediaCodec_stop(AMediaCodec *);
int AMediaCodec_delete(AMediaCodec *);
long AMediaCodec_dequeueInputBuffer(AMediaCodec *, I64);
Byte *AMediaCodec_getInputBuffer(AMediaCodec *, Size, Size *);
int AMediaCodec_queueInputBuffer(AMediaCodec *, Size, long, Size, U64, U32);
long AMediaCodec_dequeueOutputBuffer(AMediaCodec *, BufferInfo *, I64);
Byte *AMediaCodec_getOutputBuffer(AMediaCodec *, Size, Size *);
AMediaFormat *AMediaCodec_getOutputFormat(AMediaCodec *);
int AMediaCodec_releaseOutputBuffer(AMediaCodec *, Size, bool);
AMediaFormat *AMediaFormat_new();
void AMediaFormat_delete(AMediaFormat *);
void AMediaFormat_setInt32(AMediaFormat *, const char *, int);
void AMediaFormat_setString(AMediaFormat *, const char *, const char *);
bool AMediaFormat_getInt32(AMediaFormat *, const char *, int *);
}

namespace {

constexpr U32 kEndOfStream = 4;
constexpr long kTryAgain = -1;
constexpr long kFormatChanged = -2;
constexpr long kBuffersChanged = -3;
constexpr int kYuv420Planar = 19;
constexpr Size kMaxClipSize = 256 * 1024;
constexpr U32 kMaxFrames = 120;
constexpr int kMaxDimension = 512;

bool fail(const char *reason) {
    dprintf(2, "media failure: %s\n", reason);
    return false;
}

U32 le32(const Byte *bytes) {
    return U32{bytes[0]} | (U32{bytes[1]} << 8) |
           (U32{bytes[2]} << 16) | (U32{bytes[3]} << 24);
}

struct Clip {
    Byte bytes[kMaxClipSize + 1]{};
    Size size{};
    Size offset{32};
    int width{};
    int height{};
    U32 frames{};

    bool load(const char *path, U32 fourcc) {
        const int fd = open(path, 0);
        if (fd < 0) {
            return fail("cannot open IVF clip");
        }
        while (size < sizeof(bytes)) {
            const long amount = read(fd, bytes + size, sizeof(bytes) - size);
            if (amount < 0) {
                close(fd);
                return fail("cannot read IVF clip");
            }
            if (amount == 0) {
                break;
            }
            size += static_cast<Size>(amount);
        }
        close(fd);
        if (size < offset || size > kMaxClipSize ||
            le32(bytes) != 0x46494b44 || le32(bytes + 4) != (32U << 16) ||
            le32(bytes + 8) != fourcc) {
            return fail("invalid IVF header");
        }
        width = bytes[12] | (bytes[13] << 8);
        height = bytes[14] | (bytes[15] << 8);
        frames = le32(bytes + 24);
        if (width <= 0 || height <= 0 || width > kMaxDimension ||
            height > kMaxDimension || ((width | height) & 1) ||
            frames == 0 || frames > kMaxFrames) {
            return fail("invalid IVF dimensions or frame count");
        }
        return true;
    }

    bool queue(AMediaCodec *codec, Size index, U32 frame) {
        if (frame == frames) {
            return offset == size &&
                   AMediaCodec_queueInputBuffer(codec, index, 0, 0, 0, kEndOfStream) == 0;
        }
        if (size - offset < 12) {
            return false;
        }
        const Size length = le32(bytes + offset);
        offset += 12;
        Size space = 0;
        Byte *buffer = AMediaCodec_getInputBuffer(codec, index, &space);
        if (length == 0 || length > size - offset || length > space || !buffer) {
            return false;
        }
        memcpy(buffer, bytes + offset, length);
        offset += length;
        return AMediaCodec_queueInputBuffer(codec, index, 0, length,
                                            U64{frame} * 62500, 0) == 0;
    }
};

struct Layout {
    int stride{};
    int slice_height{};

    bool read(AMediaCodec *codec, const Clip &clip) {
        AMediaFormat *format = AMediaCodec_getOutputFormat(codec);
        if (!format) {
            return fail("missing output format");
        }
        int width = 0;
        int height = 0;
        int color = 0;
        stride = 0;
        slice_height = 0;
        AMediaFormat_getInt32(format, "width", &width);
        AMediaFormat_getInt32(format, "height", &height);
        AMediaFormat_getInt32(format, "color-format", &color);
        AMediaFormat_getInt32(format, "stride", &stride);
        AMediaFormat_getInt32(format, "slice-height", &slice_height);
        AMediaFormat_delete(format);
        if (stride == 0) {
            stride = width;
        }
        if (slice_height == 0) {
            slice_height = height;
        }
        if (width != clip.width || height != clip.height || color != kYuv420Planar ||
            stride < width || slice_height < height || stride > kMaxDimension ||
            slice_height > kMaxDimension || ((stride | slice_height) & 1)) {
            dprintf(2, "output layout width=%d height=%d color=%d stride=%d slice-height=%d\n",
                    width, height, color, stride, slice_height);
            return fail("unexpected YUV420 planar output layout");
        }
        return true;
    }

    bool digest(const Clip &clip, const Byte *buffer, Size length, U32 frame) const {
        const Size luma = static_cast<Size>(stride) * slice_height;
        const Size chroma = luma / 4;
        if (luma == 0 || length < luma + chroma + (clip.height / 2 - 1) *
                                  (stride / 2) + clip.width / 2) {
            return fail("short output buffer");
        }
        U64 hash = 14695981039346656037ULL;
        for (int plane = 0; plane < 3; ++plane) {
            const int shift = plane == 0 ? 0 : 1;
            const Byte *base = plane == 0 ? buffer : buffer + luma + (plane - 1) * chroma;
            for (int y = 0; y < (clip.height >> shift); ++y) {
                const Byte *row = base + y * (stride >> shift);
                for (int x = 0; x < (clip.width >> shift); ++x) {
                    hash = (hash ^ row[x]) * 1099511628211ULL;
                }
            }
        }
        dprintf(1, "frame %u %016llx\n", frame, static_cast<unsigned long long>(hash));
        return true;
    }
};

bool decode(AMediaCodec *codec, Clip &clip) {
    Layout layout;
    U32 input = 0;
    U32 output = 0;
    Timespec start{};
    if (clock_gettime(1, &start) != 0) {
        return fail("cannot read monotonic clock");
    }
    for (;;) {
        Timespec now{};
        if (clock_gettime(1, &now) != 0 || now.seconds - start.seconds >= 120) {
            dprintf(2, "decoder progress: queued=%u decoded=%u\n", input, output);
            return fail("decoder deadline reached");
        }
        if (input <= clip.frames) {
            const long index = AMediaCodec_dequeueInputBuffer(codec, 10000);
            if (index >= 0) {
                if (!clip.queue(codec, index, input)) {
                    return fail("invalid frame or input queue failed");
                }
                ++input;
            } else if (index != kTryAgain) {
                return fail("input dequeue failed");
            }
        }

        BufferInfo info{};
        const long index = AMediaCodec_dequeueOutputBuffer(codec, &info, 10000);
        if (index == kFormatChanged) {
            if (!layout.read(codec, clip)) {
                return false;
            }
            continue;
        }
        if (index == kTryAgain || index == kBuffersChanged) {
            continue;
        }
        if (index < 0 || info.size < 0 || info.offset < 0) {
            return fail("output dequeue failed");
        }
        if (info.size != 0) {
            Size capacity = 0;
            const Byte *buffer = AMediaCodec_getOutputBuffer(codec, index, &capacity);
            // getOutputBuffer exposes the valid range, already at its offset.
            if (!buffer || static_cast<Size>(info.size) > capacity ||
                output >= clip.frames ||
                !layout.digest(clip, buffer, info.size, output)) {
                return fail("invalid decoded frame");
            }
            ++output;
        }
        if (AMediaCodec_releaseOutputBuffer(codec, index, false) != 0) {
            return fail("output release failed");
        }
        if (info.flags & kEndOfStream) {
            if (input != clip.frames + 1 || output != clip.frames) {
                return fail("input and output frame counts differ");
            }
            dprintf(1, "frames in=%u out=%u\n", clip.frames, output);
            return true;
        }
    }
}

bool run(const char *path, bool av1) {
    Clip clip;
    if (!clip.load(path, av1 ? 0x31305641 : 0x30395056)) {
        return false;
    }
    const char *mime = av1 ? "video/av01" : "video/x-vnd.on2.vp9";
    // Codec2 returns completed work over Binder, even in synchronous mode.
    ABinderProcess_startThreadPool();
    AMediaCodec *codec = av1 ? AMediaCodec_createDecoderByType(mime) :
                              AMediaCodec_createCodecByName("c2.android.vp9.decoder");
    if (!codec) {
        return fail("cannot create codec");
    }

    char *name = nullptr;
    AMediaFormat *format = AMediaFormat_new();
    bool okay = false;
    if (format && AMediaCodec_getName(codec, &name) == 0 && name) {
        dprintf(1, "component %s\n", name);
        dprintf(1, "hwcap2_i8mm=%lu\n", (getauxval(26) >> 13) & 1UL);
        AMediaFormat_setString(format, "mime", mime);
        AMediaFormat_setInt32(format, "width", clip.width);
        AMediaFormat_setInt32(format, "height", clip.height);
        AMediaFormat_setInt32(format, "color-format", kYuv420Planar);
        if (AMediaCodec_configure(codec, format, nullptr, nullptr, 0) == 0 &&
            AMediaCodec_start(codec) == 0) {
            okay = decode(codec, clip);
            okay = AMediaCodec_stop(codec) == 0 && okay;
        } else {
            fail("cannot configure or start codec");
        }
    } else {
        fail("cannot read codec name or allocate format");
    }
    if (format) {
        AMediaFormat_delete(format);
    }
    if (name) {
        AMediaCodec_releaseName(codec, name);
    }
    return AMediaCodec_delete(codec) == 0 && okay;
}

using Main = int (*)(int, char **, char **);
Main toybox_main{};

int media_main(int argc, char **argv, char **envp) {
    const char *path = getenv("AOT_MEDIA_CLIP");
    if (!path || !run(path, getenv("AOT_MEDIA_AV1") != nullptr)) {
        return 1;
    }
    return toybox_main(argc, argv, envp);
}

} // namespace

// Use the guest executable's normal libc startup, then run the probe before
// toybox true. Codec2 callbacks need Binder and the dynamic linker available
// on other threads, which a preload constructor cannot assume.
extern "C" [[noreturn]] void __libc_init(void *args, void (*fini)(), Main main,
                                        const void *structors) {
    using Init = void (*)(void *, void (*)(), Main, const void *);
    auto *init = reinterpret_cast<Init>(dlsym(reinterpret_cast<void *>(-1L), "__libc_init"));
    if (!init) {
        fail("cannot resolve guest libc startup");
        _exit(1);
    }
    toybox_main = main;
    init(args, fini, media_main, structors);
    __builtin_unreachable();
}
