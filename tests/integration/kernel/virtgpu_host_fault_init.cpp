// SPDX-License-Identifier: GPL-2.0-or-later
// Freestanding arm64/Linux /init of the Virtio-GPU host-fault tests; the
// host is virtgpu_host_fault_tests.cpp. virtgpu.test= selects the case.
//
// loss: the host keeps every resource creation and then loses its backend. The
// init starts virtgpu.count= processes, each of which creates one resource on
// /dev/dri/card0: a 2D resource through DRM_IOCTL_VIRTGPU_RESOURCE_CREATE and
// a guest blob through DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, in turns. Every
// call must fail with ENODEV, well before the driver's answer timeout, and
// leave no handle, and the shared memory the objects took must come back once
// the device is gone. It reports one "LOSS" line.
//
// churn: the host offers no blobs, answers every creation and loses its
// backend while the creations go on, so that some are queued on a ring that
// has room after it broke. Each of virtgpu.count= processes creates and closes
// resources until a creation fails, which must be with ENODEV and in time; the
// shared memory must come back as in loss. Three in four create through
// DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, which waits for the host, and the rest
// through DRM_IOCTL_MODE_CREATE_DUMB, which queues its command and returns. It
// reports the same "LOSS" line.
//
// In both, a creation that failed with another error than ENODEV says which
// result and handle it got in a line of its own. The line's place in the console
// does not order the call against the loss of the backend.
//
// vblank: virtgpu.count= times, CPU1 runs the vblank timer of the CRTC and the
// host then holds CPU1 back past the expiry the stopped timer left queued
// there, while CPU2 restarts the timer. The vblank CPU2 then reads must be the
// latest one on the grid, not one a frame or more in the past. It reports one
// "VBLANK" line.
//
// fence-timeline: DRM files of this process submit fenced command buffers to a
// device that holds some and answers the rest, and the process reports one
// "FENCE" line for each thing it checks. Two files each submit, the first's
// fence and the second's first one held and the second's next answered: with
// one fence timeline for the device the answer signals the first file's fence
// too, with one per file it signals only the second file's own earlier fence
// ("mid", "end"). A third file that creates its context with two rings keeps
// them ("rings"). Files that create theirs with the capsets VIRGL, VIRGL2 and
// Venus each submit once ("contexts"). A file submits again with its own
// earlier fence as the input fence and must not wait for it ("same_file"); a
// second file submits with that fence and waits for it where the files have
// timelines of their own ("foreign"); both fences are then answered
// ("timed"). A file closed with a fence pending still sees it signalled
// ("closed"). A child of this process waits on the fence of a file that the
// device never answers, and ends on SIGKILL where it waits ("kill").
//
// Every case powers the guest off.

namespace {

constexpr long nr_ioctl = 29;
constexpr long nr_mkdirat = 34;
constexpr long nr_mount = 40;
constexpr long nr_faccessat = 48;
constexpr long nr_openat = 56;
constexpr long nr_close = 57;
constexpr long nr_read = 63;
constexpr long nr_write = 64;
constexpr long nr_exit_group = 94;
constexpr long nr_ppoll = 73;
constexpr long nr_nanosleep = 101;
constexpr long nr_sched_setaffinity = 122;
constexpr long nr_clock_gettime = 113;
constexpr long nr_sync = 81;
constexpr long nr_reboot = 142;
constexpr long nr_clone = 220;
constexpr long nr_wait4 = 260;
constexpr long nr_kill = 129;

constexpr long at_fdcwd = -100;
constexpr long o_rdonly = 0;
constexpr long o_rdwr = 2;
constexpr long o_wronly = 1;
constexpr long sigchld = 17;
constexpr long sigkill = 9;
constexpr long wnohang = 1;
constexpr long clock_monotonic = 1;
constexpr long enodev = 19;
constexpr long eintr = 4;
constexpr long eagain = 11;

/* DRM_IOW(0x09, struct drm_gem_close). */
constexpr unsigned long ioctl_gem_close =
    (1UL << 30) | (8UL << 16) | (static_cast<unsigned long>('d') << 8) | 0x09;

constexpr int maximum_children = 512;
/* A creation that took this long waited for the driver's answer timeout. */
constexpr long prompt_milliseconds = 10000;
/* The size of each object, so that a leaked one shows in Shmem. */
constexpr unsigned int object_bytes = 1U << 20;

/* How a child ends: the exit status the parent counts. */
enum Outcome : int {
    failed_with_enodev = 0,
    returned_a_handle = 1,
    failed_otherwise = 2,
    took_too_long = 3,
};

inline long sys(long number, long a0 = 0, long a1 = 0, long a2 = 0, long a3 = 0, long a4 = 0) {
    register long x8 __asm__("x8") = number;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    register long x3 __asm__("x3") = a3;
    register long x4 __asm__("x4") = a4;
    __asm__ volatile("svc #0"
        : "+r"(x0)
        : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4)
        : "memory", "cc");
    return x0;
}

template <typename T> long ptr(T* p) {
    return reinterpret_cast<long>(p);
}

long console = -1;

unsigned long length(const char* s) {
    unsigned long n = 0;
    while (s[n])
        n++;
    return n;
}

void out(const char* s) {
    sys(nr_write, console, ptr(s), static_cast<long>(length(s)));
}

void out_num(long value) {
    char buffer[24];
    int at = 23;
    buffer[at] = 0;
    unsigned long v = value < 0 ? -static_cast<unsigned long>(value) : value;
    do {
        buffer[--at] = static_cast<char>('0' + v % 10);
        v /= 10;
    } while (v);
    if (value < 0)
        buffer[--at] = '-';
    out(buffer + at);
}

void sleep_ms(long milliseconds) {
    const long request[2] = {milliseconds / 1000, (milliseconds % 1000) * 1000000};
    sys(nr_nanosleep, ptr(request), 0);
}

long now_ns() {
    long time[2] = {};
    sys(nr_clock_gettime, clock_monotonic, ptr(time));
    return time[0] * 1000000000L + time[1];
}

long now_ms() {
    return now_ns() / 1000000;
}

bool exists(const char* path) {
    return sys(nr_faccessat, at_fdcwd, ptr(path), 0) == 0;
}

/* Reads a small file into buffer, ending it; returns its length. */
long read_text(const char* path, char* buffer, long capacity) {
    const long fd = sys(nr_openat, at_fdcwd, ptr(path), o_rdonly);
    if (fd < 0) {
        buffer[0] = 0;
        return 0;
    }
    long total = 0;
    while (total < capacity - 1) {
        const long got = sys(nr_read, fd, ptr(buffer + total), capacity - 1 - total);
        if (got <= 0)
            break;
        total += got;
    }
    sys(nr_close, fd);
    buffer[total] = 0;
    return total;
}

bool contains(const char* text, const char* word) {
    const unsigned long size = length(word);
    for (const char* at = text; *at; ++at) {
        unsigned long i = 0;
        while (i < size && at[i] == word[i])
            ++i;
        if (i == size)
            return true;
    }
    return false;
}

/* The number after `key` in `text`, or -1. */
long number_after(const char* text, const char* key) {
    const unsigned long size = length(key);
    for (const char* at = text; *at; ++at) {
        unsigned long i = 0;
        while (i < size && at[i] == key[i])
            ++i;
        if (i != size)
            continue;
        const char* digit = at + size;
        while (*digit == ' ' || *digit == '\t')
            ++digit;
        long value = 0;
        while (*digit >= '0' && *digit <= '9')
            value = value * 10 + (*digit++ - '0');
        return value;
    }
    return -1;
}

long shmem_kib() {
    static char text[8192];
    read_text("/proc/meminfo", text, sizeof(text));
    return number_after(text, "Shmem:");
}

[[noreturn]] void power_off() {
    sys(nr_sync);
    sys(nr_reboot, 0xfee1dead, 672274793, 0x4321fedc);
    for (;;)
        sys(nr_exit_group, 1);
}

/* The UAPI structures, declared here as the init takes no headers. */
struct ResourceCreate {
    unsigned int target;
    unsigned int format;
    unsigned int bind;
    unsigned int width;
    unsigned int height;
    unsigned int depth;
    unsigned int array_size;
    unsigned int last_level;
    unsigned int nr_samples;
    unsigned int flags;
    unsigned int bo_handle;
    unsigned int res_handle;
    unsigned int size;
    unsigned int stride;
};

struct CreateBlob {
    unsigned int blob_mem;
    unsigned int blob_flags;
    unsigned int bo_handle;
    unsigned int res_handle;
    unsigned long size;
    unsigned int pad;
    unsigned int cmd_size;
    unsigned long cmd;
    unsigned long blob_id;
};

constexpr unsigned long iowr(unsigned long number, unsigned long size) {
    return (3UL << 30) | (size << 16) | (static_cast<unsigned long>('d') << 8) | number;
}

/* The KMS structures the vblank case uses. */
struct CardResources {
    unsigned long fb_ids;
    unsigned long crtc_ids;
    unsigned long connector_ids;
    unsigned long encoder_ids;
    unsigned int count_fbs;
    unsigned int count_crtcs;
    unsigned int count_connectors;
    unsigned int count_encoders;
    unsigned int min_width;
    unsigned int max_width;
    unsigned int min_height;
    unsigned int max_height;
};

struct ModeInfo {
    unsigned int clock;
    unsigned short hdisplay, hsync_start, hsync_end, htotal, hskew;
    unsigned short vdisplay, vsync_start, vsync_end, vtotal, vscan;
    unsigned int vrefresh;
    unsigned int flags;
    unsigned int type;
    char name[32];
};

struct Connector {
    unsigned long encoders;
    unsigned long modes;
    unsigned long properties;
    unsigned long property_values;
    unsigned int count_modes;
    unsigned int count_properties;
    unsigned int count_encoders;
    unsigned int encoder_id;
    unsigned int connector_id;
    unsigned int connector_type;
    unsigned int connector_type_id;
    unsigned int connection;
    unsigned int width_mm;
    unsigned int height_mm;
    unsigned int subpixel;
    unsigned int pad;
};

struct CreateDumb {
    unsigned int height;
    unsigned int width;
    unsigned int bpp;
    unsigned int flags;
    unsigned int handle;
    unsigned int pitch;
    unsigned long size;
};

struct Framebuffer {
    unsigned int fb_id;
    unsigned int width;
    unsigned int height;
    unsigned int pitch;
    unsigned int bpp;
    unsigned int depth;
    unsigned int handle;
};

struct Crtc {
    unsigned long set_connectors;
    unsigned int count_connectors;
    unsigned int crtc_id;
    unsigned int fb_id;
    unsigned int x;
    unsigned int y;
    unsigned int gamma_size;
    unsigned int mode_valid;
    ModeInfo mode;
};

/* union drm_wait_vblank: the request, and the reply over it. */
struct WaitVblank {
    unsigned int type;
    unsigned int sequence;
    long seconds;
    long microseconds;
};

/* struct drm_virtgpu_execbuffer, without the syncobj lists it is not given. */
struct Execbuffer {
    unsigned int flags;
    unsigned int size;
    unsigned long command;
    unsigned long bo_handles;
    unsigned int num_bo_handles;
    int fence_fd;
    unsigned int ring_idx;
    unsigned int syncobj_stride;
    unsigned int num_in_syncobjs;
    unsigned int num_out_syncobjs;
    unsigned long in_syncobjs;
    unsigned long out_syncobjs;
};

static_assert(sizeof(Execbuffer) == 64);

/* struct drm_virtgpu_context_init and its parameters. */
struct ContextParam {
    unsigned long param;
    unsigned long value;
};

struct ContextInit {
    unsigned int num_params;
    unsigned int pad;
    unsigned long ctx_set_params;
};

constexpr unsigned int execbuf_fence_fd_in = 0x01;
constexpr unsigned int execbuf_fence_fd_out = 0x02;
constexpr unsigned int execbuf_ring_idx = 0x04;
constexpr unsigned long context_param_capset_id = 0x0001;
constexpr unsigned long context_param_num_rings = 0x0002;
constexpr long pollin = 1;
constexpr unsigned long ioctl_execbuffer = iowr(0x42, sizeof(Execbuffer));
constexpr unsigned long ioctl_context_init = iowr(0x4b, sizeof(ContextInit));
constexpr unsigned long ioctl_resource_create = iowr(0x44, sizeof(ResourceCreate));
constexpr unsigned long ioctl_create_blob = iowr(0x4a, sizeof(CreateBlob));
constexpr unsigned long ioctl_create_dumb = iowr(0xb2, sizeof(CreateDumb));
/* How long a creator that does not wait for the host rests between creations,
 * so that the ring still has room when its backend goes. */
constexpr long dumb_pause_microseconds = 200;

/* The kinds of creation a creator makes. */
enum class Kind { resource, blob, dumb };

/* One creation; its handle goes in `handle`. */
long create(long fd, Kind kind, unsigned int& handle) {
    handle = 0;
    if (kind == Kind::dumb) {
        CreateDumb dumb = {};
        dumb.width = 512;
        dumb.height = 512; /* object_bytes, at 32 bits a pixel */
        dumb.bpp = 32;
        const long result = sys(nr_ioctl, fd, static_cast<long>(ioctl_create_dumb), ptr(&dumb));
        handle = dumb.handle;
        return result;
    }
    if (kind == Kind::resource) {
        ResourceCreate create;
        create.target = 2; /* PIPE_TEXTURE_2D */
        create.format = 1; /* B8G8R8A8_UNORM */
        create.bind = 0;
        create.width = 64;
        create.height = 64;
        create.depth = 1;
        create.array_size = 1;
        create.last_level = 0;
        create.nr_samples = 0;
        create.flags = 0;
        create.bo_handle = 0;
        create.res_handle = 0;
        create.size = object_bytes;
        create.stride = 0;
        const long result =
            sys(nr_ioctl, fd, static_cast<long>(ioctl_resource_create), ptr(&create));
        handle = create.bo_handle;
        return result;
    }
    CreateBlob create;
    create.blob_mem = 1; /* VIRTGPU_BLOB_MEM_GUEST */
    create.blob_flags = 1; /* VIRTGPU_BLOB_FLAG_USE_MAPPABLE */
    create.bo_handle = 0;
    create.res_handle = 0;
    create.size = object_bytes;
    create.pad = 0;
    create.cmd_size = 0;
    create.cmd = 0;
    create.blob_id = 0;
    const long result = sys(nr_ioctl, fd, static_cast<long>(ioctl_create_blob), ptr(&create));
    handle = create.bo_handle;
    return result;
}

/* Names what a creation that failed otherwise returned, in one write: several
 * creators report at once. */
void report_other(long result, unsigned int handle) {
    char line[96];
    unsigned long at = 0;
    const auto text = [&](const char* part) {
        while (*part)
            line[at++] = *part++;
    };
    const auto number = [&](long value) {
        char digits[24];
        int count = 0;
        unsigned long rest = value < 0 ? -static_cast<unsigned long>(value) : value;
        do {
            digits[count++] = static_cast<char>('0' + rest % 10);
            rest /= 10;
        } while (rest);
        if (value < 0)
            line[at++] = '-';
        while (count)
            line[at++] = digits[--count];
    };
    text("LOSS other result=");
    number(result);
    text(" handle=");
    number(handle);
    text("\n");
    line[at] = 0;
    out(line);
}

/* One creation, checked. */
int create_one(long fd, int index) {
    const long started = now_ms();
    unsigned int handle = 0;
    const long result = create(fd, index % 2 == 0 ? Kind::resource : Kind::blob, handle);

    if (result == 0 || handle != 0)
        return returned_a_handle;
    if (result != -enodev) {
        report_other(result, handle);
        return failed_otherwise;
    }
    if (now_ms() - started >= prompt_milliseconds)
        return took_too_long;
    return failed_with_enodev;
}

/* Creates and closes resources until a creation fails, and checks that one. */
int create_until_the_device_goes(long fd, int index) {
    const Kind kind = index % 4 == 3 ? Kind::dumb : Kind::resource;
    for (;;) {
        const long started = now_ms();
        unsigned int handle = 0;
        const long result = create(fd, kind, handle);
        if (now_ms() - started >= prompt_milliseconds)
            return took_too_long;
        if (result != 0) {
            if (result == -enodev && handle == 0)
                return failed_with_enodev;
            report_other(result, handle);
            return failed_otherwise;
        }
        unsigned int close[2] = {handle, 0};
        sys(nr_ioctl, fd, static_cast<long>(ioctl_gem_close), ptr(close));
        if (kind == Kind::dumb) {
            const long pause[2] = {0, dumb_pause_microseconds * 1000};
            sys(nr_nanosleep, ptr(pause), 0);
        }
    }
}

/* A KMS ioctl, restarted if a signal cuts it short. */
template <typename T> long kms(long fd, unsigned long number, T* argument) {
    long result;
    do
        result = sys(nr_ioctl, fd, static_cast<long>(iowr(number, sizeof(T))), ptr(argument));
    while (result == -eintr || result == -eagain);
    return result;
}

void pin_to(int cpu) {
    const unsigned long mask = 1UL << cpu;
    sys(nr_sched_setaffinity, 0, sizeof(mask), ptr(&mask));
}

/* The timestamp of the current vblank of the first CRTC (ahead = 0), or of the
 * one `ahead` from now, or -1. */
long vblank_ns(long fd, unsigned int ahead) {
    WaitVblank wait = {};
    wait.type = 1; /* _DRM_VBLANK_RELATIVE */
    wait.sequence = ahead;
    if (kms(fd, 0x3a, &wait) != 0)
        return -1;
    return wait.seconds * 1000000000L + wait.microseconds * 1000;
}

/* Sets the preferred mode on the first output and returns the frame duration,
 * or 0. */
long set_first_mode(long fd) {
    static unsigned int crtc_ids[8];
    static unsigned int connector_ids[8];
    CardResources resources = {};
    if (kms(fd, 0xa0, &resources) != 0)
        return 0;
    resources.count_fbs = 0;
    resources.count_encoders = 0;
    resources.crtc_ids = ptr(crtc_ids);
    resources.connector_ids = ptr(connector_ids);
    if (resources.count_crtcs > 8 || resources.count_connectors > 8 ||
        kms(fd, 0xa0, &resources) != 0)
        return 0;

    static ModeInfo modes[64];
    static unsigned int encoders[8];
    static unsigned int properties[64];
    static unsigned long property_values[64];
    Connector connector = {};
    connector.connector_id = connector_ids[0];
    if (kms(fd, 0xa7, &connector) != 0 || connector.count_modes > 64 ||
        connector.count_encoders > 8 || connector.count_properties > 64)
        return 0;
    connector.encoders = ptr(encoders);
    connector.modes = ptr(modes);
    connector.properties = ptr(properties);
    connector.property_values = ptr(property_values);
    if (kms(fd, 0xa7, &connector) != 0 || connector.count_modes == 0)
        return 0;

    CreateDumb dumb = {};
    dumb.width = modes[0].hdisplay;
    dumb.height = modes[0].vdisplay;
    dumb.bpp = 32;
    Framebuffer framebuffer = {};
    if (kms(fd, 0xb2, &dumb) != 0)
        return 0;
    framebuffer.width = dumb.width;
    framebuffer.height = dumb.height;
    framebuffer.pitch = dumb.pitch;
    framebuffer.bpp = 32;
    framebuffer.depth = 24;
    framebuffer.handle = dumb.handle;
    if (kms(fd, 0xae, &framebuffer) != 0)
        return 0;
    Crtc crtc = {};
    crtc.set_connectors = ptr(&connector_ids[0]);
    crtc.count_connectors = 1;
    crtc.crtc_id = crtc_ids[0];
    crtc.fb_id = framebuffer.fb_id;
    crtc.mode_valid = 1;
    crtc.mode = modes[0];
    if (kms(fd, 0xa2, &crtc) != 0)
        return 0;
    /* The mode's clock is in kHz. */
    return static_cast<long>(modes[0].htotal) * modes[0].vtotal * 1000000L / modes[0].clock;
}

[[noreturn]] void run_loss(long fd, long children, bool churn) {
    out("LOSS started\n");
    const long shmem_before = shmem_kib();
    static long child[maximum_children];
    for (int index = 0; index < children; ++index) {
        child[index] = sys(nr_clone, sigchld, 0, 0, 0, 0);
        if (child[index] == 0)
            sys(nr_exit_group,
                churn ? create_until_the_device_goes(fd, index) : create_one(fd, index));
        if (child[index] < 0) {
            out("LOSS clone failed\n");
            power_off();
        }
    }
    out("LOSS creations started\n");

    long finished = 0;
    long count[4] = {};
    long abnormal = 0;
    const long deadline = now_ms() + 90000;
    while (finished < children && now_ms() < deadline) {
        for (int index = 0; index < children; ++index) {
            if (child[index] <= 0)
                continue;
            int status = 0;
            if (sys(nr_wait4, child[index], ptr(&status), wnohang, 0) != child[index])
                continue;
            child[index] = 0;
            ++finished;
            const int code = (status >> 8) & 0xff;
            if ((status & 0x7f) != 0 || code > took_too_long)
                ++abnormal;
            else
                ++count[code];
        }
        sleep_ms(50);
    }

    /* The device goes once every submission let go of it. */
    for (int attempt = 0; attempt < 100 && exists("/sys/class/drm/card0"); ++attempt)
        sleep_ms(100);
    const bool gone = !exists("/sys/class/drm/card0");
    sys(nr_close, fd);
    /* The files of released objects are freed by deferred work. */
    long shmem_after = shmem_kib();
    for (int attempt = 0; attempt < 100 && shmem_after > shmem_before + 2048; ++attempt) {
        sleep_ms(100);
        shmem_after = shmem_kib();
    }

    out("LOSS finished=");
    out_num(finished);
    out(" enodev=");
    out_num(count[failed_with_enodev]);
    out(" handle=");
    out_num(count[returned_a_handle]);
    out(" other=");
    out_num(count[failed_otherwise]);
    out(" slow=");
    out_num(count[took_too_long]);
    out(" abnormal=");
    out_num(abnormal);
    out(" gone=");
    out_num(gone ? 1 : 0);
    out(" shmem_kib=");
    out_num(shmem_before);
    out(",");
    out_num(shmem_after);
    out("\n");
    out("LOSS done\n");
    power_off();
}

[[noreturn]] void run_vblank(long fd, long trials) {
    const long period = set_first_mode(fd);
    if (period <= 0) {
        out("VBLANK no mode\n");
        power_off();
    }

    long restarted = 0;
    long stale = 0;
    long off_grid = 0;
    long errors = 0;
    for (long trial = 0; trial < trials; ++trial) {
        /* The last trial's timer stops, and CPU1 starts it again. */
        pin_to(1);
        sleep_ms(120);
        const long tick = vblank_ns(fd, 1);
        if (tick < 0) {
            ++errors;
            continue;
        }
        /* The next tick stops the timer and leaves one more expiry
		 * queued on CPU1. The host holds CPU1 back from about then. */
        out("VBLANK hold ");
        out_num(trial);
        out("\n");
        pin_to(2);
        while (now_ns() - tick < 45000000L) {
        }
        const long asked = now_ns();
        const long latest = vblank_ns(fd, 0);
        const long next = vblank_ns(fd, 1);
        if (latest < 0 || next < 0) {
            ++errors;
            continue;
        }
        /* The tick CPU1 had not yet left: the host held it back before
		 * the timer stopped, so nothing was restarted. */
        if (latest == tick)
            continue;
        ++restarted;
        /* Stamps reach user space truncated to a microsecond. */
        if (latest + 2000 < asked - period)
            ++stale;
        const long phase = (latest - tick) % period;
        if ((phase > 2000 && phase < period - 2000) || next + 2000 < asked)
            ++off_grid;
    }

    out("VBLANK trials=");
    out_num(trials);
    out(" restarted=");
    out_num(restarted);
    out(" stale=");
    out_num(stale);
    out(" off_grid=");
    out_num(off_grid);
    out(" errors=");
    out_num(errors);
    out("\n");
    out("VBLANK done\n");
    power_off();
}

/* Submits a command buffer on `fd` that returns a fence descriptor, which is
 * the fence of this submission alone, on ring `ring` when `on_ring`, after the
 * fence behind `after` when it is not -1; -1 when the driver refuses it. */
long submit_fence(long fd, bool on_ring = false, unsigned int ring = 0, long after = -1) {
    static unsigned char command[16];
    Execbuffer buffer{};
    buffer.flags = execbuf_fence_fd_out | (on_ring ? execbuf_ring_idx : 0) |
        (after >= 0 ? execbuf_fence_fd_in : 0);
    buffer.ring_idx = ring;
    buffer.size = sizeof(command);
    buffer.command = static_cast<unsigned long>(ptr(command));
    buffer.fence_fd = static_cast<int>(after);
    if (sys(nr_ioctl, fd, static_cast<long>(ioctl_execbuffer), ptr(&buffer)) < 0)
        return -1;
    return buffer.fence_fd;
}

/* A file of the DRM device whose context is made with the capset `capset`, or
 * the driver's default when it is 0; -1 when that fails. */
long open_context(unsigned long capset) {
    const long file = sys(nr_openat, at_fdcwd, ptr("/dev/dri/card0"), o_rdwr);
    if (file < 0 || capset == 0)
        return file;
    ContextParam parameter{context_param_capset_id, capset};
    ContextInit init{1, 0, static_cast<unsigned long>(ptr(&parameter))};
    if (sys(nr_ioctl, file, static_cast<long>(ioctl_context_init), ptr(&init)) == 0)
        return file;
    sys(nr_close, file);
    return -1;
}

/* Whether the fence behind `descriptor` is signalled within `milliseconds`. */
bool signalled(long descriptor, long milliseconds) {
    struct {
        int fd;
        short events;
        short revents;
    } watched{static_cast<int>(descriptor), pollin, 0};
    const long timeout[2] = {milliseconds / 1000, (milliseconds % 1000) * 1000000};
    return sys(nr_ppoll, ptr(&watched), 1, ptr(timeout), 0, 8) > 0 &&
        (watched.revents & pollin) != 0;
}

/* A "FENCE" line written whole, as the device logs its own lines from another
 * thread while the guest runs. */
struct FenceLine {
    char text[192];
    unsigned long used{};

    explicit FenceLine(const char* name) {
        put("FENCE ");
        put(name);
    }

    void put(const char* piece) {
        for (; *piece && used + 1 < sizeof(text); ++piece)
            text[used++] = *piece;
    }

    FenceLine& field(const char* key, long value) {
        put(" ");
        put(key);
        put("=");
        char digits[24];
        int at = 23;
        digits[at] = 0;
        unsigned long rest = value < 0 ? -static_cast<unsigned long>(value) : value;
        do {
            digits[--at] = static_cast<char>('0' + rest % 10);
            rest /= 10;
        } while (rest);
        if (value < 0)
            digits[--at] = '-';
        put(digits + at);
        return *this;
    }

    void write() {
        put("\n");
        text[used] = 0;
        out(text);
    }
};

[[noreturn]] void run_fence_timeline(long first_file) {
    const long second_file = open_context(0);
    if (second_file < 0) {
        out("FENCE no second file\n");
        power_off();
    }
    /* The device holds the first and the second submission and answers the
     * third; the fourth releases what it held. */
    const long first = submit_fence(first_file);
    const long second_a = submit_fence(second_file);
    const long second_b = submit_fence(second_file);
    if (first < 0 || second_a < 0 || second_b < 0) {
        out("FENCE submit failed\n");
        power_off();
    }
    const bool answered = signalled(second_b, 10000);
    /* A fence the answer does not signal must not be signalled later by it
     * either. */
    sleep_ms(500);
    const bool second_earlier = signalled(second_a, 0);
    const bool first_mid = signalled(first, 0);
    FenceLine{"mid"}
        .field("answered", answered)
        .field("second_earlier", second_earlier)
        .field("first", first_mid)
        .write();

    const long release = submit_fence(second_file);
    const bool released = release >= 0 && signalled(release, 10000);
    const bool first_end = signalled(first, 10000);
    FenceLine{"end"}.field("released", released).field("first", first_end).write();

    /* A file that names rings keeps them: a submission on one goes out on
     * it, and one that names none is on the device's timeline as before. */
    const long ring_file = sys(nr_openat, at_fdcwd, ptr("/dev/dri/card0"), o_rdwr);
    ContextParam rings{context_param_num_rings, 2};
    ContextInit init{1, 0, static_cast<unsigned long>(ptr(&rings))};
    const bool created = ring_file >= 0 &&
        sys(nr_ioctl, ring_file, static_cast<long>(ioctl_context_init), ptr(&init)) == 0;
    const long on_ring = created ? submit_fence(ring_file, true, 1) : -1;
    const long off_ring = created ? submit_fence(ring_file) : -1;
    const bool ring_signalled = on_ring >= 0 && signalled(on_ring, 10000);
    const bool other_signalled = off_ring >= 0 && signalled(off_ring, 10000);
    FenceLine{"rings"}
        .field("created", created)
        .field("ring", ring_signalled)
        .field("other", other_signalled)
        .write();

    /* Files with the capsets VIRGL, VIRGL2 and Venus, which names no rings:
     * the device answers each submission at once. */
    const long virgl_file = open_context(1);
    const long virgl2_file = open_context(2);
    const long venus_file = open_context(4);
    const long virgl = virgl_file >= 0 ? submit_fence(virgl_file) : -1;
    const long virgl2 = virgl2_file >= 0 ? submit_fence(virgl2_file) : -1;
    const long venus = venus_file >= 0 ? submit_fence(venus_file) : -1;
    FenceLine{"contexts"}
        .field("virgl", virgl >= 0 && signalled(virgl, 10000))
        .field("virgl2", virgl2 >= 0 && signalled(virgl2, 10000))
        .field("venus", venus >= 0 && signalled(venus, 10000))
        .write();

    /* A file's fence and its next, held by the device for a while. Waiting on
     * its own earlier fence must not wait for the device. */
    const long file_a = open_context(2);
    const long fence_a = file_a >= 0 ? submit_fence(file_a) : -1;
    const long same_began = now_ms();
    const long fence_a2 = fence_a >= 0 ? submit_fence(file_a, false, 0, fence_a) : -1;
    const long same_ms = now_ms() - same_began;
    const bool a_pending = fence_a >= 0 && !signalled(fence_a, 0);
    FenceLine{"same_file"}
        .field("returned", fence_a2 >= 0)
        .field("pending", a_pending)
        .field("ms", same_ms)
        .write();

    /* Another file's submission that waits on that fence. */
    const long file_b = open_context(2);
    const long foreign_began = now_ms();
    const long fence_b = file_b >= 0 && fence_a >= 0 ? submit_fence(file_b, false, 0, fence_a) : -1;
    const long foreign_ms = now_ms() - foreign_began;
    const bool a_signalled = fence_a >= 0 && signalled(fence_a, 0);
    FenceLine{"foreign"}
        .field("returned", fence_b >= 0)
        .field("a_signalled", a_signalled)
        .field("ms", foreign_ms)
        .write();
    const bool a_done = fence_a >= 0 && signalled(fence_a, 10000);
    const bool a2_done = fence_a2 >= 0 && signalled(fence_a2, 10000);
    const bool b_done = fence_b >= 0 && signalled(fence_b, 10000);
    FenceLine{"timed"}.field("a", a_done).field("a2", a2_done).field("b", b_done).write();

    /* A file closed with its fence pending: the fence is still signalled. */
    const long file_c = open_context(2);
    const long fence_c = file_c >= 0 ? submit_fence(file_c) : -1;
    if (file_c >= 0)
        sys(nr_close, file_c);
    FenceLine{"closed"}.field("signalled", fence_c >= 0 && signalled(fence_c, 10000)).write();

    /* A fence the device never answers, and a child that submits with it as
     * its input fence from a file of its own. */
    const long file_e = open_context(2);
    const long fence_e = file_e >= 0 ? submit_fence(file_e) : -1;
    if (fence_e < 0) {
        out("FENCE submit failed\n");
        power_off();
    }
    const long child = sys(nr_clone, sigchld, 0, 0, 0, 0);
    if (child < 0) {
        out("FENCE clone failed\n");
        power_off();
    }
    if (child == 0) {
        const long file_d = open_context(2);
        sys(nr_exit_group, file_d >= 0 && submit_fence(file_d, false, 0, fence_e) >= 0 ? 0 : 1);
    }
    int status = 0;
    bool ended = false;
    for (long waited = 0; waited < 3000 && !ended; waited += 20) {
        if (sys(nr_wait4, child, ptr(&status), wnohang, 0) == child)
            ended = true;
        else
            sleep_ms(20);
    }
    const bool blocked = !ended;
    bool killed = false;
    if (blocked) {
        sys(nr_kill, child, sigkill);
        for (long waited = 0; waited < 10000 && !killed; waited += 20) {
            if (sys(nr_wait4, child, ptr(&status), wnohang, 0) == child)
                killed = (status & 0x7f) == sigkill;
            else
                sleep_ms(20);
        }
    }
    FenceLine{"kill"}
        .field("blocked", blocked)
        .field("killed", killed)
        .field("clean", ended && status == 0)
        .write();
    out("FENCE done\n");
    power_off();
}

} // namespace

extern "C" [[noreturn]] void _start() {
    sys(nr_mkdirat, at_fdcwd, ptr("/dev"), 0755);
    sys(nr_mkdirat, at_fdcwd, ptr("/proc"), 0755);
    sys(nr_mkdirat, at_fdcwd, ptr("/sys"), 0755);
    sys(nr_mount, ptr("devtmpfs"), ptr("/dev"), ptr("devtmpfs"), 0, 0);
    sys(nr_mount, ptr("proc"), ptr("/proc"), ptr("proc"), 0, 0);
    sys(nr_mount, ptr("sysfs"), ptr("/sys"), ptr("sysfs"), 0, 0);
    console = sys(nr_openat, at_fdcwd, ptr("/dev/console"), o_wronly);

    static char cmdline[4096];
    read_text("/proc/cmdline", cmdline, sizeof(cmdline));
    const long count = number_after(cmdline, "virtgpu.count=");
    const bool vblank = contains(cmdline, "virtgpu.test=vblank");
    const bool churn = contains(cmdline, "virtgpu.test=churn");
    const bool fence_timeline = contains(cmdline, "virtgpu.test=fence-timeline");
    for (int attempt = 0; attempt < 200 && !exists("/dev/dri/card0"); ++attempt)
        sleep_ms(100);
    const long fd = sys(nr_openat, at_fdcwd, ptr("/dev/dri/card0"), o_rdwr);
    if (fd < 0 || count <= 0 || count > maximum_children) {
        out("virtgpu: no device\n");
        power_off();
    }
    if (fence_timeline)
        run_fence_timeline(fd);
    if (vblank)
        run_vblank(fd, count);
    run_loss(fd, count, churn);
}
