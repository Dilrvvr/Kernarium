// SPDX-License-Identifier: GPL-2.0-or-later
// Release carries it (MAIN_THREAD_WATCH_CONDITION of Release.xcconfig); a Debug
// build has it for the hosted tests alone.
#if DEBUG || MAIN_THREAD_WATCH
#import "MainThreadWatch.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>

#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld_images.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

namespace {

constexpr size_t kMaximumFrames = ANDARIUM_MAIN_THREAD_FRAMES;
constexpr size_t kMaximumThreads = 192;
constexpr size_t kMaximumImages = 2048;
constexpr size_t kMaximumNamed = 512;
// A user address never has these bits; a pointer signature does.
constexpr uint64_t kAddressMask = 0x00007FFFFFFFFFFFULL;

double seconds() {
    static const double scale = [] {
        mach_timebase_info_data_t base;
        mach_timebase_info(&base);
        return static_cast<double>(base.numer) / base.denom / 1e9;
    }();
    return static_cast<double>(mach_absolute_time()) * scale;
}

bool readMemory(uint64_t address, void* into, size_t size) {
    vm_size_t got = 0;
    return vm_read_overwrite(mach_task_self(), static_cast<vm_address_t>(address), size,
               reinterpret_cast<vm_address_t>(into), &got) == KERN_SUCCESS &&
        got == size;
}

// The end of the string is not known, so no read crosses into a page that the
// string may not reach.
void readString(uint64_t address, char* into, size_t size) {
    size_t used = 0;
    while (used + 1 < size) {
        const size_t room =
            static_cast<size_t>(vm_page_size - ((address + used) & (vm_page_size - 1)));
        const size_t part = std::min(room, size - 1 - used);
        if (!readMemory(address + used, into + used, part)) {
            break;
        }
        if (memchr(into + used, 0, part) != nullptr) {
            return;
        }
        used += part;
    }
    into[used] = 0;
}

// Microseconds the thread ran, and what it does now.
uint64_t processorTime(thread_t thread, int& runState) {
    thread_basic_info_data_t info;
    mach_msg_type_number_t size = THREAD_BASIC_INFO_COUNT;
    if (thread_info(thread, THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&info), &size) !=
        KERN_SUCCESS) {
        runState = 0;
        return 0;
    }
    runState = info.run_state;
    return (static_cast<uint64_t>(info.user_time.seconds) +
               static_cast<uint64_t>(info.system_time.seconds)) *
        1000000 +
        static_cast<uint64_t>(info.user_time.microseconds) +
        static_cast<uint64_t>(info.system_time.microseconds);
}

struct ThreadStack {
    int runState;
    bool main;
    // It ran while it was read, so only where it stood is known.
    bool moving;
    size_t count;
    uint64_t pcs[kMaximumFrames];
};

bool readRegisters(thread_t thread, arm_thread_state64_t& state) {
    state = {};
    mach_msg_type_number_t size = ARM_THREAD_STATE64_COUNT;
    return thread_get_state(thread, ARM_THREAD_STATE64, reinterpret_cast<thread_state_t>(&state),
               &size) == KERN_SUCCESS;
}

// Never stops the thread: a stopped one keeps its locks, and one that is not
// resumed never runs again. A stack stands still while its thread waits, and
// the same registers and processor time after the walk say that it did.
void readStack(thread_t thread, ThreadStack& stack) {
    for (int attempt = 0; attempt < 3; ++attempt) {
        const uint64_t spent = processorTime(thread, stack.runState);
        arm_thread_state64_t state;
        stack.moving = false;
        stack.count = 0;
        if (!readRegisters(thread, state)) {
            return;
        }
        stack.count = andarium_main_thread_walk(arm_thread_state64_get_pc(state),
            reinterpret_cast<uint64_t>(arm_thread_state64_get_lr(state)),
            arm_thread_state64_get_fp(state), stack.pcs);
        arm_thread_state64_t after;
        int runState = 0;
        if (readRegisters(thread, after) && memcmp(&state, &after, sizeof(state)) == 0 &&
            processorTime(thread, runState) == spent) {
            return;
        }
    }
    stack.moving = true;
    stack.count = std::min<size_t>(stack.count, 2);
}

struct Image {
    uint64_t start;
    uint64_t end;
    uint8_t uuid[16];
    char name[56];
    bool ours;
    bool written;
};

// Everything a report needs, held from the start: a report never allocates,
// because the main thread may wait with the allocator's lock.
struct Room {
    std::array<Image, kMaximumImages> images;
    size_t imageCount;
    std::array<ThreadStack, kMaximumThreads> threads;
    size_t threadCount;
    std::array<uint64_t, kMaximumNamed> named;
    uint8_t commands[64 * 1024];
    char path[1024];
    char out[32 * 1024];
    size_t used;
};

struct Watch {
    AndariumMainThreadRule rule;
    size_t limit = 0;
    int file = -1;
    size_t written = 0;
    std::unique_ptr<Room> room;
    // Signalled after a change of `resting` or `stopping`.
    dispatch_semaphore_t told = dispatch_semaphore_create(0);
    std::atomic<bool> resting{true};
    std::atomic<bool> stopping{false};

    std::atomic<uint64_t> asked{0};
    std::atomic<uint64_t> answered{0};
    std::atomic<double> answeredAt{0};
    std::atomic<thread_t> mainThread{MACH_PORT_NULL};

    std::atomic<uint64_t> captures{0};
    std::atomic<uint64_t> ended{0};
    std::atomic<uint64_t> checks{0};
    std::atomic<uint64_t> checkNanoseconds{0};

    ~Watch() {
        if (file >= 0) {
            close(file);
        }
    }

    // The record starts, or starts again without the freezes it had.
    void begin() {
        if (written > 0) {
            if (ftruncate(file, 0) != 0 || lseek(file, 0, SEEK_SET) != 0) {
                return;
            }
            written = 0;
        }
        line("main-thread-watch 1 started %lld", static_cast<long long>(time(nullptr)));
        flush();
    }

    void flush() {
        // Whole lines, and none beyond the limit.
        size_t size = std::min(room->used, limit - written);
        while (size < room->used && size > 0 && room->out[size - 1] != '\n') {
            --size;
        }
        size_t from = 0;
        while (from < size) {
            const ssize_t part = ::write(file, room->out + from, size - from);
            if (part <= 0) {
                break;
            }
            from += static_cast<size_t>(part);
            written += static_cast<size_t>(part);
        }
        room->used = 0;
    }

    void line(const char* format, ...) __attribute__((format(printf, 2, 3))) {
        if (room->used + 512 > sizeof(room->out)) {
            flush();
        }
        va_list values;
        va_start(values, format);
        const int length = vsnprintf(room->out + room->used, 511, format, values);
        va_end(values);
        if (length <= 0) {
            return;
        }
        room->used += std::min<size_t>(static_cast<size_t>(length), 510);
        room->out[room->used++] = '\n';
    }

    // The list dyld keeps for debuggers, read without dyld's own lock, which
    // the main thread may hold.
    void readImages() {
        room->imageCount = 0;
        task_dyld_info_data_t info;
        mach_msg_type_number_t size = TASK_DYLD_INFO_COUNT;
        if (task_info(mach_task_self(), TASK_DYLD_INFO, reinterpret_cast<task_info_t>(&info),
                &size) != KERN_SUCCESS) {
            return;
        }
        dyld_all_image_infos all;
        if (!readMemory(
                info.all_image_info_addr, &all, offsetof(dyld_all_image_infos, notification))) {
            return;
        }
        const uint64_t list = reinterpret_cast<uint64_t>(all.infoArray);
        size_t folder = 0;
        char ours[sizeof(room->path)] = {};
        for (uint32_t index = 0; list != 0 && index < all.infoArrayCount; ++index) {
            if (room->imageCount == room->images.size()) {
                break;
            }
            dyld_image_info entry;
            if (!readMemory(list + index * sizeof(entry), &entry, sizeof(entry))) {
                break;
            }
            const uint64_t start = reinterpret_cast<uint64_t>(entry.imageLoadAddress);
            mach_header_64 header;
            if (!readMemory(start, &header, sizeof(header)) || header.magic != MH_MAGIC_64 ||
                header.sizeofcmds > sizeof(room->commands) ||
                !readMemory(start + sizeof(header), room->commands, header.sizeofcmds)) {
                continue;
            }
            Image& image = room->images[room->imageCount];
            image = {};
            image.start = start;
            for (uint32_t at = 0; at + sizeof(load_command) <= header.sizeofcmds;) {
                load_command command;
                memcpy(&command, room->commands + at, sizeof(command));
                if (command.cmdsize < sizeof(command) || command.cmdsize > header.sizeofcmds - at) {
                    break;
                }
                if (command.cmd == LC_SEGMENT_64 && command.cmdsize >= sizeof(segment_command_64)) {
                    segment_command_64 segment;
                    memcpy(&segment, room->commands + at, sizeof(segment));
                    if (strncmp(segment.segname, SEG_TEXT, sizeof(segment.segname)) == 0) {
                        image.end = start + segment.vmsize;
                    }
                } else if (command.cmd == LC_UUID && command.cmdsize >= sizeof(uuid_command)) {
                    uuid_command uuid;
                    memcpy(&uuid, room->commands + at, sizeof(uuid));
                    memcpy(image.uuid, uuid.uuid, sizeof(image.uuid));
                }
                at += command.cmdsize;
            }
            if (image.end == 0) {
                continue;
            }
            readString(
                reinterpret_cast<uint64_t>(entry.imageFilePath), room->path, sizeof(room->path));
            const char* slash = strrchr(room->path, '/');
            strlcpy(image.name, slash == nullptr ? room->path : slash + 1, sizeof(image.name));
            // The executable is the application's; what lies in its folder is too.
            if (header.filetype == MH_EXECUTE && slash != nullptr) {
                folder = static_cast<size_t>(slash + 1 - room->path);
                memcpy(ours, room->path, folder);
                image.ours = true;
            } else {
                image.ours = folder != 0 && strncmp(room->path, ours, folder) == 0;
            }
            ++room->imageCount;
        }
        std::sort(room->images.begin(), room->images.begin() + room->imageCount,
            [](const Image& left, const Image& right) { return left.start < right.start; });
    }

    Image* imageOf(uint64_t address) {
        Image* const begin = room->images.data();
        Image* const end = begin + room->imageCount;
        Image* found = std::upper_bound(begin, end, address,
            [](uint64_t value, const Image& image) { return value < image.start; });
        if (found == begin) {
            return nullptr;
        }
        --found;
        return address < found->end ? found : nullptr;
    }

    void captureThreads(bool others) {
        const thread_t main = mainThread.load();
        room->threadCount = 0;
        const auto add = [&](thread_t thread) {
            ThreadStack& stack = room->threads[room->threadCount++];
            stack.main = thread == main;
            readStack(thread, stack);
        };
        add(main);
        if (!others) {
            return;
        }
        thread_act_array_t threads = nullptr;
        mach_msg_type_number_t count = 0;
        if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS) {
            return;
        }
        const thread_t own = pthread_mach_thread_np(pthread_self());
        for (mach_msg_type_number_t index = 0; index < count; ++index) {
            if (threads[index] != main && threads[index] != own &&
                room->threadCount < room->threads.size()) {
                add(threads[index]);
            }
            mach_port_deallocate(mach_task_self(), threads[index]);
        }
        vm_deallocate(
            mach_task_self(), reinterpret_cast<vm_address_t>(threads), count * sizeof(thread_t));
    }

    void report(double silent, bool others) {
        // Room for all of a freeze: the newest one is the one a person reports.
        if (rule.stage == 1 && written > limit / 2) {
            begin();
        }
        captureThreads(others);
        readImages();
        line("%s no answer for %.1f s, stage %d, %lld", rule.stage == 1 ? "freeze" : "still",
            silent, rule.stage, static_cast<long long>(time(nullptr)));
        for (size_t index = 0; index < room->threadCount; ++index) {
            const ThreadStack& stack = room->threads[index];
            const auto runsOurs = [&] {
                for (size_t at = 0; at < stack.count; ++at) {
                    const Image* image = imageOf(stack.pcs[at]);
                    if (image != nullptr && image->ours) {
                        return true;
                    }
                }
                return false;
            };
            if (!stack.main && !runsOurs()) {
                continue;
            }
            line("thread %zu %sstate %d%s", index, stack.main ? "main " : "", stack.runState,
                stack.moving ? " moving" : "");
            for (size_t at = 0; at < stack.count; ++at) {
                // An address in no image is generated code or not an address
                // at all: a guest's register can stand in a frame pointer.
                Image* image = imageOf(stack.pcs[at]);
                if (image == nullptr) {
                    continue;
                }
                image->written = true;
                line("  %zu %s+0x%llx", at, image->name, stack.pcs[at] - image->start);
            }
        }
        for (size_t index = 0; index < room->imageCount; ++index) {
            const Image& image = room->images[index];
            if (!image.written) {
                continue;
            }
            const uint8_t* id = image.uuid;
            line("image %s 0x%llx "
                 "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
                image.name, image.start, id[0], id[1], id[2], id[3], id[4], id[5], id[6], id[7],
                id[8], id[9], id[10], id[11], id[12], id[13], id[14], id[15]);
        }
        flush();
        fsync(file);
        captures.fetch_add(1);
        writeNames();
    }

    // After the report is on the disk: `dladdr` may wait for the main thread.
    void writeNames() {
        size_t count = 0;
        for (size_t index = 0; index < room->threadCount; ++index) {
            const ThreadStack& stack = room->threads[index];
            for (size_t at = 0; at < stack.count && count < room->named.size(); ++at) {
                if (imageOf(stack.pcs[at]) != nullptr) {
                    room->named[count++] = stack.pcs[at];
                }
            }
        }
        std::sort(room->named.begin(), room->named.begin() + count);
        count = static_cast<size_t>(
            std::unique(room->named.begin(), room->named.begin() + count) - room->named.begin());
        for (size_t index = 0; index < count; ++index) {
            const uint64_t address = room->named[index];
            const Image* image = imageOf(address);
            Dl_info info;
            if (dladdr(reinterpret_cast<const void*>(address), &info) == 0 ||
                info.dli_sname == nullptr) {
                continue;
            }
            line("name %s+0x%llx %.300s+0x%llx", image->name, address - image->start,
                info.dli_sname, address - reinterpret_cast<uint64_t>(info.dli_saddr));
        }
        flush();
    }

    static void ask(const std::shared_ptr<Watch>& watch) {
        const uint64_t question = watch->asked.fetch_add(1) + 1;
        // A block takes a reference as it is: only a copy outlives a stop.
        const std::shared_ptr<Watch> held = watch;
        dispatch_async(dispatch_get_main_queue(), ^{
          held->answeredAt.store(seconds());
          held->answered.store(question);
        });
    }

    static void run(const std::shared_ptr<Watch>& watch) {
        uint64_t spentAtAsk = 0;
        double askedAt = 0;
        const auto askAgain = [&] {
            int runState = 0;
            spentAtAsk = processorTime(watch->mainThread.load(), runState);
            askedAt = seconds();
            ask(watch);
        };
        const auto end = [&](double at) {
            watch->line("answered after %.1f s", at - askedAt);
            watch->flush();
            watch->ended.fetch_add(1);
        };
        while (true) {
            // No step, and so no wake-up, while the application is not in front.
            const dispatch_time_t next = watch->resting.load()
                ? DISPATCH_TIME_FOREVER
                : dispatch_time(
                      DISPATCH_TIME_NOW, static_cast<int64_t>(watch->rule.tick * NSEC_PER_SEC));
            if (dispatch_semaphore_wait(watch->told, next) == 0) {
                if (watch->stopping.load()) {
                    return;
                }
                // The main thread itself told: a freeze is over, and what comes counts from here.
                if (watch->rule.stage > 0) {
                    end(seconds());
                }
                watch->rule.stage = 0;
                watch->rule.stepped = false;
                if (!watch->resting.load()) {
                    askAgain();
                }
                continue;
            }
            const uint64_t before = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
            const bool answered = watch->answered.load() == watch->asked.load();
            const double now = seconds();
            bool waiting = false;
            if (!answered) {
                int runState = 0;
                const uint64_t spent =
                    processorTime(watch->mainThread.load(), runState) - spentAtAsk;
                // An uninterruptible wait is the kernel's, bringing in memory from a slow disk for one: busy too.
                waiting = runState == TH_STATE_WAITING &&
                    static_cast<double>(spent) / 1e6 < (now - askedAt) / 10;
            }
            double silent = 0;
            switch (andarium_main_thread_rule_step(&watch->rule, now, answered, waiting, &silent)) {
            case AndariumMainThreadStepNone:
                break;
            case AndariumMainThreadStepCapture:
                watch->report(silent, watch->rule.stage != 2);
                continue;
            case AndariumMainThreadStepEnded:
                end(watch->answeredAt.load());
                askAgain();
                continue;
            case AndariumMainThreadStepAsk:
                askAgain();
                break;
            }
            watch->checks.fetch_add(1);
            watch->checkNanoseconds.fetch_add(
                clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - before);
        }
    }
};

} // namespace

size_t andarium_main_thread_walk(
    uint64_t counter, uint64_t link, uint64_t frame, uint64_t* addresses) {
    size_t count = 0;
    link &= kAddressMask;
    frame &= kAddressMask;
    addresses[count++] = counter & kAddressMask;
    // A function that made no frame of its own, as a system call's stub does
    // not, has its caller only here. One that made a frame has it there again.
    addresses[count++] = link;
    for (size_t read = 0; read < kMaximumFrames - 2 && frame != 0 && (frame & 7) == 0; ++read) {
        uint64_t record[2];
        if (!readMemory(frame, record, sizeof(record))) {
            break;
        }
        const uint64_t caller = record[1] & kAddressMask;
        if (caller == 0) {
            break;
        }
        if (read != 0 || caller != link) {
            addresses[count++] = caller;
        }
        const uint64_t next = record[0] & kAddressMask;
        if (next <= frame) {
            break;
        }
        frame = next;
    }
    return count;
}

AndariumMainThreadRule andarium_main_thread_rule(void) {
    AndariumMainThreadRule rule = {};
    rule.tick = 1;
    rule.allowance = 0.5;
    rule.stages[0] = 3;
    rule.stages[1] = 10;
    rule.stages[2] = 30;
    return rule;
}

AndariumMainThreadStep andarium_main_thread_rule_step(
    AndariumMainThreadRule* rule, double now, bool answered, bool waiting, double* silent) {
    const double since = rule->stepped ? now - rule->lastStep : 0;
    if (!rule->stepped) {
        rule->silentFrom = now;
    }
    rule->stepped = true;
    rule->lastStep = now;
    if (since > rule->tick + rule->allowance) {
        // An open freeze goes on without the time nobody ran; anything else
        // starts again.
        rule->silentFrom = rule->stage == 0 ? now : rule->silentFrom + since - rule->tick;
    }
    *silent = now - rule->silentFrom;
    if (answered) {
        const bool ended = rule->stage > 0;
        rule->stage = 0;
        rule->silentFrom = now;
        rule->answeredOnce = true;
        return ended ? AndariumMainThreadStepEnded : AndariumMainThreadStepAsk;
    }
    // A launch that has not reached its run loop is slow, not frozen.
    if (!rule->answeredOnce || rule->stage == 3 || *silent < rule->stages[rule->stage]) {
        return AndariumMainThreadStepNone;
    }
    if (rule->stage == 0 && !waiting && *silent < rule->stages[1]) {
        return AndariumMainThreadStepNone;
    }
    ++rule->stage;
    return AndariumMainThreadStepCapture;
}

@implementation AndariumMainThreadWatch {
    std::shared_ptr<Watch> _watch;
    NSURL* _file;
    BOOL _started;
}

- (instancetype)initWithFile:(NSURL*)file
                        rule:(AndariumMainThreadRule)rule
                       limit:(NSUInteger)limit {
    self = [super init];
    if (self != nil) {
        _file = file;
        _watch = std::make_shared<Watch>();
        _watch->rule = rule;
        _watch->limit = limit;
    }
    return self;
}

- (void)dealloc {
    [self stop];
}

- (BOOL)start {
    if (_started) {
        return NO;
    }
    _watch->file =
        open(_file.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (_watch->file < 0) {
        return NO;
    }
    _watch->room = std::make_unique_for_overwrite<Room>();
    _watch->room->used = 0;
    _watch->begin();
    auto* held = new std::shared_ptr<Watch>(_watch);
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    // Below this class a busy device delays the watch, which then measures nothing.
    pthread_attr_set_qos_class_np(&attributes, QOS_CLASS_USER_INITIATED, 0);
    pthread_t thread;
    const int failure = pthread_create(
        &thread, &attributes,
        [](void* context) -> void* {
            pthread_setname_np("andarium-main-watch");
            const std::unique_ptr<std::shared_ptr<Watch>> watch(
                static_cast<std::shared_ptr<Watch>*>(context));
            @autoreleasepool {
                Watch::run(*watch);
            }
            return nullptr;
        },
        held);
    pthread_attr_destroy(&attributes);
    if (failure != 0) {
        delete held;
        return NO;
    }
    _started = YES;
    return YES;
}

- (void)stop {
    if (!_started) {
        return;
    }
    _started = NO;
    _watch->stopping.store(true);
    dispatch_semaphore_signal(_watch->told);
}

- (void)resume {
    dispatch_assert_queue(dispatch_get_main_queue());
    _watch->mainThread.store(pthread_mach_thread_np(pthread_self()));
    _watch->resting.store(false);
    dispatch_semaphore_signal(_watch->told);
}

- (void)rest {
    dispatch_assert_queue(dispatch_get_main_queue());
    _watch->resting.store(true);
    dispatch_semaphore_signal(_watch->told);
}

- (NSUInteger)captures {
    return _watch->captures.load();
}

- (NSUInteger)endedFreezes {
    return _watch->ended.load();
}

- (NSUInteger)checks {
    return _watch->checks.load();
}

- (uint64_t)checkNanoseconds {
    return _watch->checkNanoseconds.load();
}

@end
#endif
