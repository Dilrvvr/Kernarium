// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef ANDARIUM_MAIN_THREAD_WATCH_H
#define ANDARIUM_MAIN_THREAD_WATCH_H

#import <Foundation/Foundation.h>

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

/// Records what the main thread waits in when it stops answering: a background
/// thread writes its call stack, and those of the threads that run this
/// application's code, to `file`. A line names a loaded image and an offset
/// into it; no register, argument or memory content is ever written, and an
/// address outside every image is left out.
@interface AndariumMainThreadWatch : NSObject
@property(readonly) NSUInteger captures;
@property(readonly) NSUInteger endedFreezes;
@property(readonly) NSUInteger checks;
/// Processor time the checks took on the watch's own thread.
@property(readonly) uint64_t checkNanoseconds;

/// `symbolNames` adds the names dyld knows after each report.
- (instancetype)initWithFile:(NSURL*)file
                        rule:(AndariumMainThreadRule)rule
                 symbolNames:(BOOL)symbolNames NS_DESIGNATED_INITIALIZER;
- (instancetype)init NS_UNAVAILABLE;
- (BOOL)start;
- (void)stop;
/// Adds a line with the time. `words` must live as long as the process.
- (void)note:(const char*)words;
@end

NS_ASSUME_NONNULL_END

#endif
