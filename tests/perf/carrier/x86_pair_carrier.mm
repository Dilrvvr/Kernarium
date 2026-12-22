// SPDX-License-Identifier: GPL-2.0-or-later
// The application x86_phone_pairs.py installs: it loads the x86-64 runtime
// embedded in it, prepares the JIT when asked, and boots the automation
// runtime's boot payload. The guest console and the carrier's own lines go to
// stdout and to Documents/x86pair-console.txt, with what the run is evidence
// of: the runtime that was loaded, the engine it ran on and the phone, salted.
// What the runtime itself prints is kept apart and only read.

#import <CommonCrypto/CommonDigest.h>
#import <MetalKit/MetalKit.h>
#import <UIKit/UIKit.h>

#include <fcntl.h>
#include <mach-o/dyld.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#import "KernariumRuntimeLoader.h"

namespace {

std::mutex outputMutex;
int resultFile = -1;
// The launcher's console. File descriptor 1 is the runtime's: a file, which
// engineOf() searches for what the runtime says about the engine.
int consoleFile = -1;
NSString* runtimePrinted;

void writeAll(int descriptor, const char* bytes, size_t length) {
    while (length != 0) {
        const ssize_t written = ::write(descriptor, bytes, length);
        if (written <= 0)
            return;
        bytes += written;
        length -= static_cast<size_t>(written);
    }
}

void emit(const void* bytes, size_t length) {
    std::lock_guard lock(outputMutex);
    writeAll(resultFile, static_cast<const char*>(bytes), length);
    writeAll(consoleFile, static_cast<const char*>(bytes), length);
}

void say(NSString* line) {
    NSData* data = [[line stringByAppendingString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding];
    emit(data.bytes, data.length);
}

NSString* thermalName() {
    switch (NSProcessInfo.processInfo.thermalState) {
    case NSProcessInfoThermalStateNominal:
        return @"nominal";
    case NSProcessInfoThermalStateFair:
        return @"fair";
    case NSProcessInfoThermalStateSerious:
        return @"serious";
    case NSProcessInfoThermalStateCritical:
        return @"critical";
    }
    return @"unknown";
}

// Main thread only.
int chargePercent() {
    UIDevice.currentDevice.batteryMonitoringEnabled = YES;
    const float level = UIDevice.currentDevice.batteryLevel;
    return level < 0 ? -1 : static_cast<int>(std::lround(level * 100));
}

NSString* sha256(const void* bytes, size_t length) {
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(bytes, static_cast<CC_LONG>(length), digest);
    NSMutableString* text = [NSMutableString string];
    for (unsigned char byte : digest)
        [text appendFormat:@"%02x", byte];
    return text;
}

// The loaded x86-64 runtime: its name and the digest of the file it was loaded
// from. Nil unless there is exactly one.
NSString* loadedRuntime() {
    NSString* found = nil;
    for (uint32_t index = 0; index < _dyld_image_count(); ++index) {
        const char* image = _dyld_get_image_name(index);
        if (image == nullptr || std::strstr(image, "/Frameworks/KRuntime_X86_64_") == nullptr)
            continue;
        if (found != nil)
            return nil;
        found = @(image);
    }
    NSData* file = found == nil
        ? nil
        : [NSData dataWithContentsOfFile:found options:NSDataReadingMappedIfSafe error:nil];
    if (file == nil || file.length > UINT32_MAX)
        return nil;
    return [NSString
        stringWithFormat:@"%@ sha256=%@", found.lastPathComponent, sha256(file.bytes, file.length)];
}

// The phone, as one run's salt has it: no identifier leaves it. Main thread
// only.
NSString* phoneDigest() {
    NSString* salt = NSProcessInfo.processInfo.environment[@"X86PAIR_SALT"];
    NSString* identifier = UIDevice.currentDevice.identifierForVendor.UUIDString;
    if (salt.length == 0 || identifier == nil)
        return @"unknown";
    NSData* data = [[NSString stringWithFormat:@"%@\n%@", salt, identifier]
        dataUsingEncoding:NSUTF8StringEncoding];
    return [@"sha256=" stringByAppendingString:sha256(data.bytes, data.length)];
}

// Which engine the run was on. A boot that asked for the JIT and was given
// gadgets says so on stdout; that the guest's console is there too shows the
// search can see it.
NSString* engineOf(bool jit) {
    std::fflush(stdout);
    NSData* printed = [NSData dataWithContentsOfFile:runtimePrinted];
    auto says = [printed](const char* phrase) {
        return printed.length != 0 &&
            memmem(printed.bytes, printed.length, phrase, std::strlen(phrase)) != nullptr;
    };
    if (!says("UML_SESSION_EXIT:"))
        return @"unknown";
    return jit && !says("running on gadgets, not the JIT") ? @"jit" : @"gadgets";
}

// Keeps what the runtime prints apart from what the carrier reports.
bool keepRuntimeOutput() {
    runtimePrinted = [NSTemporaryDirectory() stringByAppendingPathComponent:@"x86pair-stdout.txt"];
    const int printed = ::open(
        runtimePrinted.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0600);
    consoleFile = ::dup(STDOUT_FILENO);
    const bool kept =
        printed >= 0 && consoleFile >= 0 && ::dup2(printed, STDOUT_FILENO) == STDOUT_FILENO;
    if (printed >= 0)
        ::close(printed);
    return kept;
}

uint32_t number(NSString* name, uint32_t fallback) {
    const int value = [NSProcessInfo.processInfo.environment[name] intValue];
    return value > 0 ? static_cast<uint32_t>(value) : fallback;
}

// A file the runtime takes for a disk; a payload that replaces /init reads
// neither of them.
std::string stubFile(NSString* name, off_t size, mode_t mode) {
    NSString* path = [NSTemporaryDirectory() stringByAppendingPathComponent:name];
    [NSFileManager.defaultManager removeItemAtPath:path error:nil];
    const int descriptor = ::open(path.fileSystemRepresentation, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (descriptor < 0)
        return {};
    const bool made = ::ftruncate(descriptor, size) == 0 && ::fchmod(descriptor, mode) == 0;
    ::close(descriptor);
    return made ? std::string(path.fileSystemRepresentation) : std::string();
}

void finish(int status, int exitCode) {
    __block int charge = -1;
    dispatch_sync(dispatch_get_main_queue(), ^{
      charge = chargePercent();
    });
    say([NSString
        stringWithFormat:@"X86PAIR:device-end thermal=%@ charge=%d", thermalName(), charge]);
    if (status >= 0)
        say([NSString stringWithFormat:@"Kernarium: runtime returned %d", status]);
    dispatch_async(dispatch_get_main_queue(), ^{
      std::exit(exitCode);
    });
}

void refuse(NSString* why) {
    say([@"X86PAIR:refused " stringByAppendingString:why]);
    finish(-1, 3);
}

void boot(MTKView* view) {
    const uint32_t memory = number(@"KERNARIUM_GUEST_MEMORY_MIB", 1024);
    const uint32_t processors = number(@"KERNARIUM_VCPU_COUNT", 1);
    const bool jit =
        [NSProcessInfo.processInfo.environment[@"KERNARIUM_EXECUTION_ENGINE"] isEqual:@"jit"];
    const std::string rootfs = stubFile(@"x86pair-stub.erofs", 1 << 20, 0400);
    const std::string overlay = stubFile(@"x86pair-stub.ext4", 16 << 20, 0600);
    if (rootfs.empty() || overlay.empty())
        return refuse(@"stub-files");
    if (kernarium_runtime_loader_select(KERNARIUM_RUNTIME_GUEST_LINUX_X86_64) != 0)
        return refuse(@"no-x86-64-runtime");
    NSString* runtime = loadedRuntime();
    if (runtime == nil)
        return refuse(@"runtime-identity");
    say([@"X86PAIR:runtime " stringByAppendingString:runtime]);
    kernarium_runtime_loader_set_bounded_console_output_handler(
        ^(const void* bytes, size_t length, uint64_t) {
          emit(bytes, length);
        },
        nil);
    if (jit) {
        if (!kernarium_runtime_loader_debugger_attached())
            return refuse(@"jit=no-debugger");
        const int prepared = kernarium_runtime_loader_prepare_jit(1, memory, processors);
        if (prepared != KERNARIUM_RUNTIME_JIT_READY)
            return refuse([NSString stringWithFormat:@"jit=%d", prepared]);
        say(@"X86PAIR:jit ready");
    }
    kernarium_runtime_boot request{};
    request.struct_size = sizeof(request);
    request.width = 1024;
    request.height = 768;
    request.dots_per_inch = 160;
    request.guest_memory_mib = memory;
    request.guest_processor_count = processors;
    request.use_jit = jit ? KERNARIUM_RUNTIME_ENGINE_JIT : KERNARIUM_RUNTIME_ENGINE_GADGETS;
    request.rootfs_path = rootfs.c_str();
    request.overlay_path = overlay.c_str();
    const int result = kernarium_runtime_loader_run(view, &request);
    say([@"X86PAIR:engine " stringByAppendingString:engineOf(jit)]);
    finish(result, result == 0 ? 0 : 1);
}

void start(MTKView* view) {
    NSString* documents =
        NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
    NSString* path = [documents stringByAppendingPathComponent:@"x86pair-console.txt"];
    resultFile = ::open(path.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (resultFile < 0 || !keepRuntimeOutput())
        std::exit(2);
    NSString* nonce = NSProcessInfo.processInfo.environment[@"X86PAIR_RUN"] ?: @"";
    say([@"X86PAIR:run " stringByAppendingString:nonce]);
    const NSProcessInfoThermalState thermal = NSProcessInfo.processInfo.thermalState;
    const int charge = chargePercent();
    say([NSString stringWithFormat:@"X86PAIR:device thermal=%@ charge=%d", thermalName(), charge]);
    say([@"X86PAIR:phone " stringByAppendingString:phoneDigest()]);
    UIApplication.sharedApplication.idleTimerDisabled = YES;
    // The run keeps its thread for the guest's life and reaches the main queue
    // while it starts. A thread made here, not a queue's worker, inherits the
    // main thread's SIGALRM block, which the loader set before main.
    NSThread* worker = [[NSThread alloc] initWithBlock:^{
      if (thermal >= NSProcessInfoThermalStateSerious)
          refuse(@"thermal");
      else if (charge >= 0 && charge < 20)
          refuse(@"charge");
      else
          boot(view);
    }];
    worker.name = @"uml-launcher";
    [worker start];
}

} // namespace

@interface CarrierDelegate : UIResponder <UIApplicationDelegate>
@end

@implementation CarrierDelegate
@end

@interface CarrierSceneDelegate : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow* window;
@end

@implementation CarrierSceneDelegate
- (void)scene:(UIScene*)scene
    willConnectToSession:(UISceneSession*)session
                 options:(UISceneConnectionOptions*)options {
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene*)scene];
    UIViewController* controller = [UIViewController new];
    MTKView* view = [[MTKView alloc] initWithFrame:self.window.bounds
                                            device:MTLCreateSystemDefaultDevice()];
    controller.view = view;
    self.window.rootViewController = controller;
    [self.window makeKeyAndVisible];
    start(view);
}
@end

int main(int argc, char* argv[]) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([CarrierDelegate class]));
    }
}
