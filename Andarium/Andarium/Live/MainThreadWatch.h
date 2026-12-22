// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef ANDARIUM_MAIN_THREAD_WATCH_H
#define ANDARIUM_MAIN_THREAD_WATCH_H

#import <Foundation/Foundation.h>
#import <mach-o/dyld_images.h>
#import <mach/mach.h>
#import <pthread.h>

NS_ASSUME_NONNULL_BEGIN

/// When the main thread's silence is a freeze. Every `tick` seconds the watch
/// asks the main queue for an answer and takes one step of this rule. A step
/// that comes more than `allowance` late says that the watch itself did not
/// run (a suspended process, a debugger's stop, a host with no time to give),
/// so that time is never held against the main thread.
typedef struct {
    double tick;
    double allowance;
    /// Seconds without an answer at which a stack is taken. A main thread that
    /// is busy, and not waiting, is left alone until the second.
    double stages[3];
    double lastStep;
    double silentFrom;
    int stage;
    bool stepped;
    bool answeredOnce;
} AndariumMainThreadRule;

typedef NS_ENUM(int, AndariumMainThreadStep) {
    AndariumMainThreadStepNone,
    /// The main thread answered: ask again.
    AndariumMainThreadStepAsk,
    /// It answered after a freeze that was recorded: say so, and ask again.
    AndariumMainThreadStepEnded,
    /// A stack is due. `stage` counts those of this freeze, this one included.
    AndariumMainThreadStepCapture,
};

FOUNDATION_EXPORT AndariumMainThreadRule andarium_main_thread_rule(void);
/// `silent` receives how long the main thread has not answered.
FOUNDATION_EXPORT AndariumMainThreadStep andarium_main_thread_rule_step(
    AndariumMainThreadRule* rule, double now, bool answered, bool waiting, double* silent);

enum {
    /// The most addresses one stack has, and the bound of its memory reads.
    ANDARIUM_MAIN_THREAD_FRAMES = 64,
};

/// Whether the image at one path is the application's: its executable, at the
/// other, or in that one's folder, also when an earlier installation's.
FOUNDATION_EXPORT bool andarium_main_thread_ours(const char* executable, const char* image);

/// Copies the path at `address`, whole and with its end, or leaves `path` empty:
/// the last name in a part of a path may be that of a folder.
FOUNDATION_EXPORT void andarium_main_thread_path(uint64_t address, char* path, size_t size);

/// A waiting thread's call stack from its program counter, link register and
/// frame pointer: the count of `addresses`, which has room for
/// `ANDARIUM_MAIN_THREAD_FRAMES`. Only frame records from `start` to `end`, the
/// part of its stack in use, are read. It allocates nothing and takes no lock.
FOUNDATION_EXPORT size_t andarium_main_thread_walk(uint64_t counter, uint64_t link, uint64_t frame,
    uint64_t start, uint64_t end, uint64_t* addresses);

/// What the watch asks of the system that the system can refuse.
typedef struct {
    void* _Nullable (*_Nonnull allocate)(size_t size);
    void (*_Nonnull deallocate)(void* _Nullable memory);
    kern_return_t (*_Nonnull semaphore)(semaphore_t* made);
    int (*_Nonnull thread)(pthread_t _Nullable* _Nonnull thread, const pthread_attr_t* attributes,
        void* _Nullable (*_Nonnull run)(void* _Nullable), void* _Nullable context);
    ssize_t (*_Nonnull write)(int file, const void* bytes, size_t size);
    int (*_Nonnull synchronize)(int file);
    /// The list dyld keeps for debuggers; false while it changes it.
    bool (*_Nonnull images)(struct dyld_all_image_infos* list);
} AndariumMainThreadSystem;

FOUNDATION_EXPORT AndariumMainThreadSystem andarium_main_thread_system(void);

/// Records what the main thread waits in when it stops answering: a background
/// thread writes its call stack, and those of the threads that run this
/// application's code, to a file. A line names a loaded image and an offset
/// into its code, or the name dyld knows for that place; no thread name,
/// register, argument or memory content is ever written, and an address outside
/// the code of every image is left out, as all are when the images change while
/// they are read. No thread is ever stopped for it.
///
/// What the system refuses leaves the application without a record and nothing
/// else: no memory, semaphore or thread, no place for the file, a full disk. A
/// write that failed is the last one, and the file has whole lines alone.
///
/// It starts at rest. `resume` and `rest`, on the main thread, say that the
/// application came to the front and left it: what the main thread does
/// elsewhere, and what was before a `resume`, is never a freeze.
@interface AndariumMainThreadWatch : NSObject
/// Its thread has the file open and goes on.
@property(readonly) BOOL recording;
@property(readonly) NSUInteger captures;
@property(readonly) NSUInteger endedFreezes;
@property(readonly) NSUInteger checks;
/// Processor time the checks took on the watch's own thread.
@property(readonly) uint64_t checkNanoseconds;

/// The file never holds more than `limit` bytes. A freeze that begins with more
/// than half of them used starts the record again.
- (nullable instancetype)initWithRule:(AndariumMainThreadRule)rule
                                limit:(NSUInteger)limit
                               system:(AndariumMainThreadSystem)system NS_DESIGNATED_INITIALIZER;
- (nullable instancetype)initWithRule:(AndariumMainThreadRule)rule limit:(NSUInteger)limit;
- (instancetype)init NS_UNAVAILABLE;
/// `file` runs on the watch's own thread and says where to write, over what is
/// there; nil records nothing.
- (BOOL)startWithFile:(NSURL* _Nullable (^NS_SWIFT_SENDABLE)(void))file;
- (void)resume;
- (void)rest;
- (void)stop;
@end

NS_ASSUME_NONNULL_END

#endif
