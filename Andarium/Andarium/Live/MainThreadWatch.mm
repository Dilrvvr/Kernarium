// SPDX-License-Identifier: GPL-2.0-or-later
// Release carries it where MAIN_THREAD_WATCH_CONDITION (Release.xcconfig) says
// so; a Debug build has it for the hosted tests alone.
#if DEBUG || MAIN_THREAD_WATCH
#import "MainThreadWatch.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string_view>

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
// The top byte is no part of a data address: Swift marks the frame of an
// asynchronous function there.
constexpr uint64_t kDataAddress = 0x00FFFFFFFFFFFFFFULL;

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

// Microseconds the thread ran, and what it does now. False when it is not
// known, as of a thread that is over.
bool processorTime(thread_t thread, uint64_t& spent, int& runState) {
    thread_basic_info_data_t info;
    mach_msg_type_number_t size = THREAD_BASIC_INFO_COUNT;
    spent = 0;
    runState = 0;
    if (thread_info(thread, THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&info), &size) !=
        KERN_SUCCESS) {
        return false;
    }
    runState = info.run_state;
    spent = (static_cast<uint64_t>(info.user_time.seconds) +
                static_cast<uint64_t>(info.system_time.seconds)) *
            1000000 +
        static_cast<uint64_t>(info.user_time.microseconds) +
        static_cast<uint64_t>(info.system_time.microseconds);
    return true;
}

// Where the thread's own stack ends: its stack pointer is in it, and the kernel
// says how far it goes. Anything that is not mapped as a stack is none.
uint64_t stackEnd(uint64_t pointer) {
    vm_address_t start = pointer;
    vm_size_t size = 0;
    natural_t depth = 32;
    // The long form counts the pages of what may be the guest's whole memory.
    vm_region_submap_short_info_data_64_t info;
    mach_msg_type_number_t count = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
    if (vm_region_recurse_64(mach_task_self(), &start, &size, &depth,
            reinterpret_cast<vm_region_recurse_info_t>(&info), &count) != KERN_SUCCESS ||
        start > pointer || info.user_tag != VM_MEMORY_STACK) {
        return pointer;
    }
    return start + size;
}

// A return address without its signature. The instruction knows which bits that
// is, and is there in a build without pointer authentication too, as the
// platform's own `pthread_stack_frame_decode_np` is not in the Simulator.
uint64_t withoutSignature(uint64_t address) {
    uint64_t plain;
    asm("mov x30, %1\n\txpaclri\n\tmov %0, x30" : "=r"(plain) : "r"(address) : "x30");
    return plain;
}

struct ThreadStack {
    int runState;
    bool main;
    // It ran while it was read, or may have: only where it stood is known.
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
// the same registers and processor time after the walk say that it did: a
// thread that woke and waits again has run for longer than their unit.
void readStack(thread_t thread, ThreadStack& stack) {
    stack.count = 0;
    for (int attempt = 0; attempt < 3; ++attempt) {
        uint64_t spent = 0;
        const bool known = processorTime(thread, spent, stack.runState);
        arm_thread_state64_t state;
        stack.moving = false;
        if (!readRegisters(thread, state)) {
            break;
        }
        const uint64_t pointer = arm_thread_state64_get_sp(state);
        stack.count = andarium_main_thread_walk(arm_thread_state64_get_pc(state),
            static_cast<uint64_t>(arm_thread_state64_get_lr(state)),
            arm_thread_state64_get_fp(state), pointer, stackEnd(pointer), stack.pcs);
        arm_thread_state64_t after;
        uint64_t spentAfter = 0;
        int runState = 0;
        if (readRegisters(thread, after) && memcmp(&state, &after, sizeof(state)) == 0 && known &&
            processorTime(thread, spentAfter, runState) && spentAfter == spent) {
            return;
        }
    }
    stack.moving = true;
    stack.count = std::min<size_t>(stack.count, 2);
}

struct Range {
    uint64_t start;
    uint64_t end;
};

struct Image {
    uint64_t start;
    // Its instructions, one section each: what is between them is data. The
    // system's libraries have up to five; an address in one beyond the room is
    // left out.
    std::array<Range, 8> code;
    size_t codeCount;
    uint8_t uuid[16];
    // Empty when its path could not be read.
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

// Made and freed by hand: a failure of any part of it is an answer, never an
// exception. The object, the watch's thread and each question to the main thread
// hold it.
struct Watch {
    AndariumMainThreadSystem system;
    AndariumMainThreadRule rule;
    size_t limit;
    std::atomic<int> holders{1};
    // What the thread takes the file from, once.
    NSURL* (^source)(void) = nil;
    int file = -1;
    size_t written = 0;
    // A write failed: nothing more is written, and the watch is over.
    bool failed = false;
    Room* room = nullptr;
    // Signalled after a change of `resting` or `stopping`.
    semaphore_t told = SEMAPHORE_NULL;
    std::atomic<bool> resting{true};
    std::atomic<bool> stopping{false};
    std::atomic<bool> recording{false};

    std::atomic<uint64_t> asked{0};
    std::atomic<uint64_t> answered{0};
    std::atomic<double> answeredAt{0};
    std::atomic<thread_t> mainThread{MACH_PORT_NULL};

    std::atomic<uint64_t> captures{0};
    std::atomic<uint64_t> ended{0};
    std::atomic<uint64_t> checks{0};
    std::atomic<uint64_t> checkNanoseconds{0};

    Watch(const AndariumMainThreadSystem& system, const AndariumMainThreadRule& rule, size_t limit)
        : system(system), rule(rule), limit(limit) {}

    ~Watch() {
        if (told != SEMAPHORE_NULL) {
            semaphore_destroy(mach_task_self(), told);
        }
    }

    static Watch* make(
        const AndariumMainThreadSystem& system, const AndariumMainThreadRule& rule, size_t limit) {
        void* const place = system.allocate(sizeof(Watch));
        if (place == nullptr) {
            return nullptr;
        }
        Watch* const watch = new (place) Watch(system, rule, limit);
        if (system.semaphore(&watch->told) != KERN_SUCCESS) {
            watch->told = SEMAPHORE_NULL;
            watch->release();
            return nullptr;
        }
        return watch;
    }

    Watch* hold() {
        holders.fetch_add(1);
        return this;
    }

    void release() {
        if (holders.fetch_sub(1) == 1) {
            void (*const deallocate)(void*) = system.deallocate;
            this->~Watch();
            deallocate(this);
        }
    }

    // The part of the start that takes memory and touches files, on the watch's
    // own thread. What was there stays as it is unless there is room for all.
    bool open() {
        room = static_cast<Room*>(system.allocate(sizeof(Room)));
        if (room == nullptr) {
            return false;
        }
        room->used = 0;
        NSURL* const url = source();
        source = nil;
        if (url == nil) {
            return false;
        }
        file = ::open(url.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (file < 0) {
            return false;
        }
        begin();
        return !failed;
    }

    void shut() {
        if (file >= 0) {
            close(file);
            file = -1;
        }
        system.deallocate(room);
        room = nullptr;
    }

    // The record starts, or starts again without the freezes it had.
    void begin() {
        if (written > 0) {
            if (ftruncate(file, 0) != 0 || lseek(file, 0, SEEK_SET) != 0) {
                failed = true;
                return;
            }
            written = 0;
        }
        line("main-thread-watch 1 started %lld", static_cast<long long>(time(nullptr)));
        flush();
    }

    void flush() {
        // Whole lines, and none beyond the limit.
        const size_t size = wholeLines(std::min(room->used, limit - written));
        size_t done = 0;
        while (done < size && !failed) {
            const ssize_t part = system.write(file, room->out + done, size - done);
            if (part > 0) {
                done += static_cast<size_t>(part);
            } else if (part == 0 || errno != EINTR) {
                failed = true;
            }
        }
        if (done < size) {
            // A full disk took a part of a line.
            done = wholeLines(done);
            ftruncate(file, static_cast<off_t>(written + done));
        }
        written += done;
        room->used = 0;
    }

    // The bytes of the first `size` that are whole lines.
    size_t wholeLines(size_t size) const {
        while (size > 0 && room->out[size - 1] != '\n') {
            --size;
        }
        return size;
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
    // the main thread may hold. False when it was changed meanwhile.
    bool readImages() {
        for (int attempt = 0; attempt < 3; ++attempt) {
            dyld_all_image_infos before;
            dyld_all_image_infos after;
            room->imageCount = 0;
            if (system.images(&before)) {
                readImagesOf(before);
                if (system.images(&after) &&
                    after.infoArrayChangeTimestamp == before.infoArrayChangeTimestamp) {
                    return true;
                }
            }
        }
        // What was read last may be of an image that is gone.
        room->imageCount = 0;
        return false;
    }

    void readImagesOf(const dyld_all_image_infos& all) {
        const uint64_t list = reinterpret_cast<uint64_t>(all.infoArray);
        char executable[sizeof(room->path)] = {};
        for (uint32_t index = 0; index < all.infoArrayCount; ++index) {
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
                        readCode(image, segment, room->commands + at + sizeof(segment));
                    }
                } else if (command.cmd == LC_UUID && command.cmdsize >= sizeof(uuid_command)) {
                    uuid_command uuid;
                    memcpy(&uuid, room->commands + at, sizeof(uuid));
                    memcpy(image.uuid, uuid.uuid, sizeof(image.uuid));
                }
                at += command.cmdsize;
            }
            if (image.codeCount == 0) {
                continue;
            }
            andarium_main_thread_path(
                reinterpret_cast<uint64_t>(entry.imageFilePath), room->path, sizeof(room->path));
            const char* slash = strrchr(room->path, '/');
            strlcpy(image.name, slash == nullptr ? room->path : slash + 1, sizeof(image.name));
            if (header.filetype == MH_EXECUTE) {
                memcpy(executable, room->path, sizeof(executable));
            }
            image.ours = andarium_main_thread_ours(executable, room->path);
            ++room->imageCount;
        }
        std::sort(room->images.begin(), room->images.begin() + room->imageCount,
            [](const Image& left, const Image& right) { return left.start < right.start; });
    }

    static void readCode(Image& image, const segment_command_64& segment, const uint8_t* sections) {
        for (uint32_t index = 0; index < segment.nsects && image.codeCount < image.code.size() &&
            (index + 1) * sizeof(section_64) <= segment.cmdsize - sizeof(segment);
            ++index) {
            section_64 section;
            memcpy(&section, sections + index * sizeof(section), sizeof(section));
            if ((section.flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS)) == 0) {
                continue;
            }
            const uint64_t from = image.start + (section.addr - segment.vmaddr);
            image.code[image.codeCount++] = {from, from + section.size};
        }
    }

    // The image whose code the address is in.
    Image* imageOf(uint64_t address) {
        Image* const begin = room->images.data();
        Image* const end = begin + room->imageCount;
        Image* found = std::upper_bound(begin, end, address,
            [](uint64_t value, const Image& image) { return value < image.start; });
        if (found == begin) {
            return nullptr;
        }
        --found;
        const auto code = found->code.begin();
        const bool inside = std::any_of(code, code + found->codeCount,
            [&](const Range& range) { return address >= range.start && address < range.end; });
        return inside && (address & 3) == 0 ? found : nullptr;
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
        const bool listed = readImages();
        line("%s no answer for %.1f s, stage %d, %lld", rule.stage == 1 ? "freeze" : "still",
            silent, rule.stage, static_cast<long long>(time(nullptr)));
        if (!listed) {
            line("the images changed while they were read");
        }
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
                // An address in no image's code is generated code or no caller
                // at all: a stack holds other things too.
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
        if (!failed && system.synchronize(file) != 0) {
            failed = true;
        }
        if (failed) {
            return;
        }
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

    // The question that is outstanding holds the watch beyond a stop. A function
    // and not a block: a block's memory may be refused.
    void ask() {
        asked.fetch_add(1);
        dispatch_async_f(dispatch_get_main_queue(), hold(), [](void* context) {
            Watch* const watch = static_cast<Watch*>(context);
            watch->answeredAt.store(seconds());
            // The main thread runs, and so it answers whatever was asked by now.
            watch->answered.store(watch->asked.load());
            watch->release();
        });
    }

    // One tick, or for as long as the application is not in front: no step, and
    // so no wake-up, then.
    kern_return_t wait() {
        if (resting.load()) {
            return semaphore_wait(told);
        }
        mach_timespec_t tick;
        tick.tv_sec = static_cast<unsigned int>(rule.tick);
        tick.tv_nsec = static_cast<clock_res_t>((rule.tick - tick.tv_sec) * NSEC_PER_SEC);
        return semaphore_timedwait(told, tick);
    }

    void run() {
        Watch* const watch = this;
        uint64_t spentAtAsk = 0;
        double askedAt = 0;
        const auto askAgain = [&] {
            int runState = 0;
            processorTime(watch->mainThread.load(), spentAtAsk, runState);
            askedAt = seconds();
            watch->ask();
        };
        const auto end = [&](double at) {
            watch->line("answered after %.1f s", at - askedAt);
            watch->flush();
            watch->ended.fetch_add(1);
        };
        while (!watch->failed) {
            const kern_return_t waited = watch->wait();
            if (waited == KERN_ABORTED) {
                continue;
            }
            if (waited == KERN_SUCCESS) {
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
            if (waited != KERN_OPERATION_TIMED_OUT) {
                return;
            }
            const uint64_t before = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
            const bool answered = watch->answered.load() == watch->asked.load();
            const double now = seconds();
            bool waiting = false;
            if (!answered) {
                int runState = 0;
                uint64_t spent = 0;
                processorTime(watch->mainThread.load(), spent, runState);
                spent -= spentAtAsk;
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

AndariumMainThreadSystem andarium_main_thread_system(void) {
    AndariumMainThreadSystem system;
    system.allocate = malloc;
    system.deallocate = free;
    system.semaphore = [](semaphore_t* made) {
        return semaphore_create(mach_task_self(), made, SYNC_POLICY_FIFO, 0);
    };
    system.thread = pthread_create;
    system.write = write;
    system.synchronize = fsync;
    system.images = [](dyld_all_image_infos* list) {
        task_dyld_info_data_t info;
        mach_msg_type_number_t size = TASK_DYLD_INFO_COUNT;
        return task_info(mach_task_self(), TASK_DYLD_INFO, reinterpret_cast<task_info_t>(&info),
                   &size) == KERN_SUCCESS &&
            readMemory(info.all_image_info_addr, list, offsetof(dyld_all_image_infos, dyldPath)) &&
            list->infoArray != nullptr;
    };
    return system;
}

void andarium_main_thread_path(uint64_t address, char* path, size_t size) {
    // The end is not known, so no read crosses into a page that the path may not reach.
    for (size_t used = 0; used < size;) {
        const size_t room =
            static_cast<size_t>(vm_page_size - ((address + used) & (vm_page_size - 1)));
        const size_t part = std::min(room, size - used);
        if (!readMemory(address + used, path + used, part)) {
            break;
        }
        if (memchr(path + used, 0, part) != nullptr) {
            return;
        }
        used += part;
    }
    path[0] = 0;
}

bool andarium_main_thread_ours(const char* executable, const char* image) {
    // A device's list has the executable without the "/private" that its frameworks have.
    const auto plain = [](const char* path) {
        return strncmp(path, "/private/", 9) == 0 ? path + 8 : path;
    };
    // After an installation over an earlier one, dyld can have the frameworks in the earlier
    // one's folder, which has been moved away: only the folder's own name stays the same.
    const std::string_view path = plain(executable);
    const std::string_view other = plain(image);
    const size_t end = path.rfind('/');
    if (end == path.npos || end == 0) {
        return false;
    }
    const size_t start = path.rfind('/', end - 1);
    return start != path.npos && other.starts_with(path.substr(0, path.find('/', 1) + 1)) &&
        other.find(path.substr(start, end + 1 - start)) != other.npos;
}

size_t andarium_main_thread_walk(uint64_t counter, uint64_t link, uint64_t frame, uint64_t start,
    uint64_t end, uint64_t* addresses) {
    size_t count = 0;
    link = withoutSignature(link);
    frame &= kDataAddress;
    addresses[count++] = counter;
    // A function that made no frame of its own, as a system call's stub does
    // not, has its caller only here. One that made a frame has it there again.
    addresses[count++] = link;
    // A guest's register can stand in the frame pointer: no record is outside the stack.
    for (size_t read = 0; read < kMaximumFrames - 2 && frame >= start &&
        frame + 2 * sizeof(uint64_t) <= end && (frame & 7) == 0;
        ++read) {
        // The address of the next record, and the caller.
        uint64_t record[2];
        if (!readMemory(frame, record, sizeof(record)) || record[1] == 0) {
            break;
        }
        const uint64_t caller = withoutSignature(record[1]);
        if (read != 0 || caller != link) {
            addresses[count++] = caller;
        }
        // The next one is further up.
        start = frame + 1;
        frame = record[0] & kDataAddress;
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
    Watch* _watch;
    BOOL _started;
}

- (instancetype)initWithRule:(AndariumMainThreadRule)rule limit:(NSUInteger)limit {
    return [self initWithRule:rule limit:limit system:andarium_main_thread_system()];
}

- (instancetype)initWithRule:(AndariumMainThreadRule)rule
                       limit:(NSUInteger)limit
                      system:(AndariumMainThreadSystem)system {
    self = [super init];
    if (self != nil) {
        _watch = Watch::make(system, rule, limit);
        if (_watch == nullptr) {
            return nil;
        }
    }
    return self;
}

- (void)dealloc {
    if (_watch != nullptr) {
        [self stop];
        _watch->release();
    }
}

- (BOOL)startWithFile:(NSURL* (^)(void))file {
    if (_started) {
        return NO;
    }
    _watch->source = [file copy];
    pthread_attr_t attributes;
    if (_watch->source == nil || pthread_attr_init(&attributes) != 0) {
        return NO;
    }
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    // Below this class a busy device delays the watch, which then measures nothing.
    pthread_attr_set_qos_class_np(&attributes, QOS_CLASS_USER_INITIATED, 0);
    pthread_t thread;
    const int failure = _watch->system.thread(
        &thread, &attributes,
        [](void* context) -> void* {
            pthread_setname_np("andarium-main-watch");
            Watch* const watch = static_cast<Watch*>(context);
            @autoreleasepool {
                if (watch->open()) {
                    watch->recording.store(true);
                    watch->run();
                    watch->recording.store(false);
                }
                watch->shut();
            }
            watch->release();
            return nullptr;
        },
        _watch->hold());
    pthread_attr_destroy(&attributes);
    if (failure != 0) {
        _watch->source = nil;
        _watch->release();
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
    semaphore_signal(_watch->told);
}

- (void)resume {
    dispatch_assert_queue(dispatch_get_main_queue());
    _watch->mainThread.store(pthread_mach_thread_np(pthread_self()));
    _watch->resting.store(false);
    semaphore_signal(_watch->told);
}

- (void)rest {
    dispatch_assert_queue(dispatch_get_main_queue());
    _watch->resting.store(true);
    semaphore_signal(_watch->told);
}

- (BOOL)recording {
    return _watch->recording.load();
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
