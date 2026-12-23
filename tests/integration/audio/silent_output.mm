// SPDX-License-Identifier: GPL-2.0-or-later
#include "silent_output.hpp"

#import <AVFAudio/AVFAudio.h>
#import <objc/runtime.h>

namespace {
void quiet(AVAudioNode* to) {
    if ([to isKindOfClass:[AVAudioMixerNode class]])
        static_cast<AVAudioMixerNode*>(to).outputVolume = 0.0F;
}
} // namespace

void silenceAudioOutput() {
    Method connect = class_getInstanceMethod([AVAudioEngine class], @selector(connect:to:format:));
    using Connect = void (*)(id, SEL, AVAudioNode*, AVAudioNode*, AVAudioFormat*);
    static const auto connectOriginal =
        reinterpret_cast<Connect>(method_getImplementation(connect));
    method_setImplementation(connect,
        imp_implementationWithBlock(
            ^(id engine, AVAudioNode* from, AVAudioNode* to, AVAudioFormat* format) {
              connectOriginal(engine, @selector(connect:to:format:), from, to, format);
              quiet(to);
            }));
    // The one that reports its failure, from the systems that have it.
    Method reporting =
        class_getInstanceMethod([AVAudioEngine class], @selector(connect:to:format:error:));
    if (reporting == nullptr)
        return;
    using Reporting =
        BOOL (*)(id, SEL, AVAudioNode*, AVAudioNode*, AVAudioFormat*, NSError* __autoreleasing*);
    static const auto reportingOriginal =
        reinterpret_cast<Reporting>(method_getImplementation(reporting));
    method_setImplementation(reporting,
        imp_implementationWithBlock(^BOOL(id engine, AVAudioNode* from, AVAudioNode* to,
            AVAudioFormat* format, NSError* __autoreleasing* error) {
          const BOOL connected = reportingOriginal(
              engine, @selector(connect:to:format:error:), from, to, format, error);
          if (connected)
              quiet(to);
          return connected;
        }));
}
