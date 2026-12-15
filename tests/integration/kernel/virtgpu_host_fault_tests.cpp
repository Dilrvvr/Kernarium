// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Faults of the host of a Virtio-GPU, on a device served in-process by the
 * production transport. The guest's /init is virtgpu_host_fault_init.cpp.
 *
 * loss: the backend is lost while the guest creates resources. The driver waits for the host's answer to a creation so that a resource the
 * host refused never becomes a handle. A backend that goes answers nothing
 * more, and the device is retired: the creations waiting for an answer, and
 * those waiting for a full control ring to take their command, must then fail
 * at once with ENODEV, leave no handle and keep no reference to their object.
 * The device answers what the driver asks while it binds, keeps every
 * creation, and a little after the first one loses its connection. The guest
 * starts as many creations at once as the run asks: a few, which all sit in
 * the ring waiting for an answer, or more than the ring holds, so that the
 * rest wait for room in it.
 *
 * churn: the backend is lost while the guest goes on creating resources, so
 * that some creations are queued after the ring broke and before the driver
 * learns that the device is going, with room left in the ring. The device
 * offers no blobs, so that some creations do not wait for it; it answers what
 * it is asked, and goes a little after the first creation. Those creations
 * must fail with ENODEV too, release their object once and leave no buffer
 * behind. The window is narrow, so a single boot can miss it: the run boots
 * several.
 *
 * vblank: the vCPU that runs a CRTC's vblank timer is held back. A timer that
 * stops at a tick leaves one more expiry queued, and a restart from another
 * CPU that finds that expiry overdue must still arm a point of its grid in the
 * future: armed at the overdue one, the current vblank reads a frame or more
 * old, and a page flip can complete before its frame. The device answers every
 * command and has one scanout. The guest asks for each hold, and the host
 * suspends the Darwin thread of the guest's CPU1.
 *
 * fence-timeline: two DRM files submit fenced command buffers to a device that
 * holds the first file's fence and the second file's first one, answers the
 * second file's next and later answers the held ones. A kernel that gives each
 * Virgl file a fence timeline of its own (VIRTIO_GPU_F_UML_VIRGL_CTX_FENCE),
 * on a device that offers it, signals only the second file's fences with that
 * answer, and sends its fences ring-flagged; any other pair signals the
 * first file's fence with it too, and sends them flagless. A third file that
 * creates its context with two rings keeps them on every kernel: its ring
 * submission goes out on the ring and its other one stays flagless.
 * fence-timeline-unoffered runs the same device without the offer, so that a
 * kernel that has the feature meets a host that does not. The kernel image
 * says which behaviour a run expects.
 *
 * A process boots one guest, so each run is a child process of this one, with
 * its console in a log the parent then checks.
 *
 *   uml_virtgpu_host_fault_tests loss|vblank|fence-timeline|
 *       fence-timeline-unoffered KERNEL INIT SCRATCH
 *
 * The loss case runs loss and then churn. A lost connection closes, so the
 * guest's later kicks fail instead of filling a socket nobody reads.
 */
#include "uml/emulator.h"
#include "start_descriptors.hpp"

#include "boot_initramfs.hpp"
#include "in_process_vhost_user_service.hpp"
#include "vhost_user_device.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <fstream>
#include <iterator>
#include <mach/mach.h>
#include <mutex>
#include <poll.h>
#include <pthread.h>
#include <regex>
#include <spawn.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

extern char** environ;

namespace {

using namespace std::chrono_literals;

/* The backend goes this long after it kept the first creation, by which time
 * every creation the guest started is either in the ring or waiting for it. */
constexpr auto loss_delay = 3s;
constexpr auto child_deadline = 240s;
/* How long CPU1 stays suspended: past the guest's restart, 45 ms after the
 * tick it waited for. */
constexpr auto hold_time = 60ms;
/* The name the UML kernel gives the Darwin thread of its CPU1. */
constexpr std::string_view cpu1_thread = "uml-vcpu-1-carrier";
/* The descriptor on which the guest process takes the parent's holds. */
constexpr int hold_descriptor = 3;
constexpr long vblank_trials = 32;
/* How many trials must have restarted a stopped timer. */
constexpr long vblank_restarts_needed = 4;
/* Creators of the churn run, and the creations each must make before the loss
 * for the run to have kept them going across it. */
constexpr long churn_children = 32;
constexpr long churn_creations_needed = 4;
/* A boot of the churn run that the loss catches between the queue breaking and
 * the device going misses it about one time in ten. */
constexpr int churn_boots = 3;

constexpr std::uint32_t gpu_device_id = 16;
constexpr std::uint64_t gpu_feature_virgl = 1ULL << 0U;
constexpr std::uint64_t gpu_feature_resource_blob = 1ULL << 3U;
constexpr std::uint64_t gpu_feature_context_init = 1ULL << 4U;
constexpr std::uint64_t gpu_feature_virgl_context_fence = 1ULL << 20U;

constexpr std::uint32_t command_get_display_info = 0x0100;
constexpr std::uint32_t command_resource_create_2d = 0x0101;
constexpr std::uint32_t command_resource_create_blob = 0x010c;
constexpr std::uint32_t command_submit_3d = 0x0207;
constexpr std::uint32_t response_ok_no_data = 0x1100;
constexpr std::uint32_t response_ok_display_info = 0x1101;
constexpr std::uint32_t flag_fence = 1U << 0U;
constexpr std::uint32_t flag_info_ring_index = 1U << 1U;
/* The text the driver's feature line carries once it has the topic. */
constexpr std::string_view fence_timeline_marker = "virgl_ctx_fence";

constexpr std::size_t header_size = 24;
constexpr std::size_t display_modes_size = 16 * 24;

constexpr std::string_view failures[]{"WARNING:", "BUG ", "Oops", "Call Trace:", "Kernel panic",
    "Darwin UML panic", "Kernel mode fault", "UBSAN", "KASAN",
    /* slab_debug reports a double free or a corrupted object this way. */
    "=============================================================="};

/* The guest process, which a timed-out CTest's interrupt must not orphan. */
volatile sig_atomic_t guest_process = 0;

extern "C" void stop_guest(int signal) {
    if (guest_process > 0)
        ::kill(static_cast<pid_t>(guest_process), SIGKILL);
    ::_exit(128 + signal);
}

std::vector<char> read_file(const char* path) {
    std::ifstream file{path, std::ios::binary};
    if (!file)
        throw std::runtime_error{std::string{"cannot read "} + path};
    return {std::istreambuf_iterator<char>{file}, {}};
}

/* One whole line per write, so the transport thread's lines do not split
 * the kernel's. */
void log_line(const std::string& line) {
    const std::string text = "host-fault: " + line + "\n";
    (void)!::write(STDOUT_FILENO, text.data(), text.size());
}

struct ControlHeader final {
    std::uint32_t type{};
    std::uint32_t flags{};
    std::uint64_t fence{};
    std::uint32_t context{};
    std::uint32_t ring{};
};

static_assert(sizeof(ControlHeader) == header_size);

struct DisplayMode final {
    std::uint32_t x{};
    std::uint32_t y{};
    std::uint32_t width{1024};
    std::uint32_t height{768};
    std::uint32_t enabled{1};
    std::uint32_t flags{};
};

struct GpuConfiguration final {
    std::uint32_t eventsRead{};
    std::uint32_t eventsClear{};
    std::uint32_t scanouts{1};
    std::uint32_t capsets{};
};

/* What the device kept, read by the child once the guest has stopped. */
std::atomic_long kept_creations{};

/* The device of every run: in the loss run it has no scanout, keeps every
 * creation and then goes; in the churn run it has no scanout, answers every
 * command and then goes; in the vblank case it answers everything. */
class FaultingGpu final : public uml::virtio::VhostUserDevice {
public:
    FaultingGpu(bool lose, bool keep, bool blobs) : lose_{lose}, keep_{keep}, blobs_{blobs} {
        if (::pipe(wake_) != 0)
            throw std::runtime_error{"cannot create the loss pipe"};
        for (const int descriptor : wake_) {
            if (::fcntl(descriptor, F_SETFL, O_NONBLOCK) != 0 ||
                ::fcntl(descriptor, F_SETFD, FD_CLOEXEC) != 0)
                throw std::runtime_error{"cannot configure the loss pipe"};
        }
    }

    ~FaultingGpu() override {
        {
            std::lock_guard lock{mutex_};
            stopping_ = true;
        }
        stop_.notify_all();
        if (timer_.joinable())
            timer_.join();
        ::close(wake_[0]);
        ::close(wake_[1]);
    }

    FaultingGpu(const FaultingGpu&) = delete;
    FaultingGpu& operator=(const FaultingGpu&) = delete;

    [[nodiscard]] const char* name() const noexcept override {
        return "Faulting GPU";
    }

    [[nodiscard]] std::uint64_t features() const noexcept override {
        return blobs_ ? gpu_feature_resource_blob : 0;
    }

    [[nodiscard]] std::size_t queueCount() const noexcept override {
        return 2;
    }

    [[nodiscard]] std::vector<std::uint8_t> configuration() const override {
        return uml::virtio::toBytes(GpuConfiguration{});
    }

    void writeConfiguration(std::uint32_t, std::uint32_t, std::span<const std::uint8_t>) override {}

    [[nodiscard]] uml::virtio::VhostUserQueueResult processQueue(std::uint32_t index, std::uint64_t,
        std::span<const std::uint8_t> request, std::size_t capacity) override {
        using uml::virtio::VhostUserQueueAction;

        if (index != 0 || request.size() < header_size)
            return {.action = VhostUserQueueAction::complete, .response = {}};
        const auto header = uml::virtio::fromBytes<ControlHeader>(request);
        if (lose_ &&
            (header.type == command_resource_create_2d ||
                header.type == command_resource_create_blob)) {
            if (kept_creations.fetch_add(1) == 0)
                start_loss_timer();
            if (keep_)
                return {.action = VhostUserQueueAction::defer, .response = {}};
        }

        ControlHeader answer{};
        answer.type = header.type == command_get_display_info ? response_ok_display_info
                                                              : response_ok_no_data;
        if ((header.flags & flag_fence) != 0) {
            answer.flags = flag_fence;
            answer.fence = header.fence;
            answer.context = header.context;
        }
        auto response = uml::virtio::toBytes(answer);
        if (header.type == command_get_display_info) {
            response.resize(header_size + display_modes_size);
            /* One scanout for the vblank case; none enabled for the
			 * loss case, so that no framebuffer is created. */
            if (!lose_) {
                const DisplayMode first{};
                std::memcpy(response.data() + header_size, &first, sizeof(first));
            }
        }
        if (response.size() > capacity)
            response.resize(capacity);
        return {.action = VhostUserQueueAction::complete, .response = std::move(response)};
    }

    void reset() noexcept override {}

    [[nodiscard]] int eventDescriptor() const noexcept override {
        return wake_[0];
    }

    void drainEventSource() override {
        char byte;
        if (::read(wake_[0], &byte, 1) != 1)
            return;
        log_line(
            "losing the backend with " + std::to_string(kept_creations.load()) + " creations kept");
        /* The transport reports the failure and closes the connection. */
        throw std::runtime_error{"the test loses the backend"};
    }

private:
    void start_loss_timer() {
        timer_ = std::thread{[this] {
            std::unique_lock lock{mutex_};
            if (stop_.wait_for(lock, loss_delay, [this] { return stopping_; }))
                return;
            const char byte = 1;
            (void)!::write(wake_[1], &byte, 1);
        }};
    }

    const bool lose_;
    const bool keep_;
    const bool blobs_;
    int wake_[2]{-1, -1};
    std::mutex mutex_;
    std::condition_variable stop_;
    bool stopping_{};
    std::thread timer_;
};

/* The device of the fence-timeline cases. It answers every command, except
 * that it holds the first two fenced submissions the guest sends and answers
 * the third at once; the fourth's answer releases the two it held, and the
 * rest are answered at once. Whether it offers the fence timelines is the
 * case's choice. It logs each fenced submission as the wire carries it, and
 * the features the guest negotiated. */
class FenceTimelineGpu final : public uml::virtio::VhostUserDevice {
public:
    explicit FenceTimelineGpu(bool offer) : offer_{offer} {
        if (::pipe(wake_) != 0)
            throw std::runtime_error{"cannot create the release pipe"};
        for (const int descriptor : wake_) {
            if (::fcntl(descriptor, F_SETFL, O_NONBLOCK) != 0 ||
                ::fcntl(descriptor, F_SETFD, FD_CLOEXEC) != 0)
                throw std::runtime_error{"cannot configure the release pipe"};
        }
    }

    ~FenceTimelineGpu() override {
        ::close(wake_[0]);
        ::close(wake_[1]);
    }

    FenceTimelineGpu(const FenceTimelineGpu&) = delete;
    FenceTimelineGpu& operator=(const FenceTimelineGpu&) = delete;

    [[nodiscard]] const char* name() const noexcept override {
        return "Fence timeline GPU";
    }

    [[nodiscard]] std::uint64_t features() const noexcept override {
        return gpu_feature_virgl | gpu_feature_context_init |
            (offer_ ? gpu_feature_virgl_context_fence : 0);
    }

    [[nodiscard]] std::size_t queueCount() const noexcept override {
        return 2;
    }

    [[nodiscard]] std::vector<std::uint8_t> configuration() const override {
        return uml::virtio::toBytes(GpuConfiguration{});
    }

    void writeConfiguration(std::uint32_t, std::uint32_t, std::span<const std::uint8_t>) override {}

    void featuresNegotiated(std::uint64_t features) noexcept override {
        if (features != 0)
            log_line(std::string{"fence-timeline negotiated bit20="} +
                ((features & gpu_feature_virgl_context_fence) != 0 ? "1" : "0"));
    }

    [[nodiscard]] uml::virtio::VhostUserQueueResult processQueue(std::uint32_t index,
        std::uint64_t requestId, std::span<const std::uint8_t> request,
        std::size_t capacity) override {
        using uml::virtio::VhostUserQueueAction;

        if (index != 0 || request.size() < header_size)
            return {.action = VhostUserQueueAction::complete, .response = {}};
        const auto header = uml::virtio::fromBytes<ControlHeader>(request);
        auto response = answer(header, capacity);
        if (header.type != command_submit_3d || (header.flags & flag_fence) == 0)
            return {.action = VhostUserQueueAction::complete, .response = std::move(response)};

        const long number = ++submissions_;
        char flags[16];
        std::snprintf(flags, sizeof(flags), "0x%x", header.flags);
        log_line("fence-timeline submit n=" + std::to_string(number) +
            " ctx=" + std::to_string(header.context) + " flags=" + flags + " ring=" +
            std::to_string(header.ring & 0xffU) + " fence=" + std::to_string(header.fence));
        if (number <= 2) {
            held_.push_back({requestId, std::move(response)});
            return {.action = VhostUserQueueAction::defer, .response = {}};
        }
        if (number == 4) {
            released_ = true;
            const char byte = 1;
            (void)!::write(wake_[1], &byte, 1);
        }
        return {.action = VhostUserQueueAction::complete, .response = std::move(response)};
    }

    void reset() noexcept override {
        held_.clear();
        released_ = false;
    }

    [[nodiscard]] int eventDescriptor() const noexcept override {
        return wake_[0];
    }

    void drainEventSource() override {
        char byte;
        while (::read(wake_[0], &byte, 1) == 1) {
        }
    }

    [[nodiscard]] bool takeQueueCompletion(
        uml::virtio::VhostUserQueueCompletion& completion) override {
        if (!released_ || held_.empty())
            return false;
        completion = std::move(held_.front());
        held_.pop_front();
        return true;
    }

private:
    /* The answer to `header`: what the guest's driver needs to retire it, with
     * the fence and its ring flag echoed. */
    [[nodiscard]] static std::vector<std::uint8_t> answer(
        const ControlHeader& header, std::size_t capacity) {
        ControlHeader reply{};
        reply.type = header.type == command_get_display_info ? response_ok_display_info
                                                             : response_ok_no_data;
        if ((header.flags & flag_fence) != 0) {
            reply.flags = header.flags & (flag_fence | flag_info_ring_index);
            reply.fence = header.fence;
            reply.context = header.context;
            reply.ring = header.ring;
        }
        auto bytes = uml::virtio::toBytes(reply);
        if (header.type == command_get_display_info)
            bytes.resize(header_size + display_modes_size);
        if (bytes.size() > capacity)
            bytes.resize(capacity);
        return bytes;
    }

    const bool offer_;
    int wake_[2]{-1, -1};
    long submissions_{};
    bool released_{};
    std::deque<uml::virtio::VhostUserQueueCompletion> held_;
};

/* Suspends the guest's CPU1 for hold_time and says whether it found it. */
bool hold_cpu1() {
    thread_act_array_t threads = nullptr;
    mach_msg_type_number_t count = 0;
    if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS)
        return false;
    bool held = false;
    for (mach_msg_type_number_t index = 0; index < count; ++index) {
        const pthread_t thread = pthread_from_mach_thread_np(threads[index]);
        char name[64]{};
        if (thread != nullptr && pthread_getname_np(thread, name, sizeof(name)) == 0 &&
            name == cpu1_thread && thread_suspend(threads[index]) == KERN_SUCCESS) {
            std::this_thread::sleep_for(hold_time);
            held = thread_resume(threads[index]) == KERN_SUCCESS;
        }
        mach_port_deallocate(mach_task_self(), threads[index]);
    }
    vm_deallocate(
        mach_task_self(), reinterpret_cast<vm_address_t>(threads), count * sizeof(*threads));
    return held;
}

/* Takes the parent's holds, on a thread that takes none of the guest's
 * signals. */
void start_holder() {
    sigset_t all;
    sigset_t before;
    sigfillset(&all);
    if (pthread_sigmask(SIG_BLOCK, &all, &before) != 0)
        std::_Exit(10);
    std::thread{[] {
        char byte;
        while (::read(hold_descriptor, &byte, 1) == 1)
            if (hold_cpu1())
                log_line("held cpu1");
    }}.detach();
    if (pthread_sigmask(SIG_SETMASK, &before, nullptr) != 0)
        std::_Exit(10);
}

[[noreturn]] void run_child(const std::string& test, const char* kernel_path, const char* init_path,
    const std::string& scratch, const std::string& count) {
    const auto kernel = read_file(kernel_path);
    const uml_emulator_config config{
        .abi_version = UML_EMULATOR_ABI_VERSION,
        .struct_size = sizeof(uml_emulator_config),
        .kernel_image = kernel.data(),
        .kernel_image_size = kernel.size(),
    };
    uml_emulator* created = nullptr;
    if (uml_emulator_create(&config, &created) != UML_EMULATOR_OK)
        std::_Exit(10);
    /* Like every embedder, keep the kernel's early SIGALRM off this
	 * process's own threads; the service thread inherits the mask. */
    sigset_t timer;
    sigemptyset(&timer);
    sigaddset(&timer, SIGALRM);
    if (pthread_sigmask(SIG_BLOCK, &timer, nullptr) != 0)
        std::_Exit(10);

    const std::string initrd = scratch + "/initrd";
    const std::string disk = scratch + "/empty-disk.img";
    uml::boot::InitramfsArchive archive;
    archive.addHostFile("/init", init_path, 0755);
    (void)::unlink(initrd.c_str());
    uml::boot::writeNewFile(initrd, archive.serialize());
    const int descriptor = ::open(disk.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
    if (descriptor < 0 || ::ftruncate(descriptor, 16 << 20) != 0)
        std::_Exit(10);
    ::close(descriptor);

    const bool lose = test == "loss" || test == "churn";
    const bool keep = test == "loss";
    const bool blobs = test != "churn";
    const bool fence_timeline = test.starts_with("fence-timeline");
    const bool offer = test == "fence-timeline";
    if (test == "vblank")
        start_holder();
    uml::gpu::InProcessVhostUserService service{
        "Faulting GPU", "uml-host-fault", [=]() -> std::unique_ptr<uml::virtio::VhostUserDevice> {
            if (fence_timeline)
                return std::make_unique<FenceTimelineGpu>(offer);
            return std::make_unique<FaultingGpu>(lose, keep, blobs);
        }};
    /* SLUB checks that nothing is freed twice. */
    std::vector<std::string> command{"uml-virtgpu-host-fault", "ubd0c=" + disk, "initrd=" + initrd,
        "mem=1G", "ncpus=4", "slab_debug=FZPU",
        "virtgpu.test=" + (fence_timeline ? std::string{"fence-timeline"} : test),
        "virtgpu.count=" + count};
    uml::emulator::StartDescriptors descriptors;
    descriptors.append_virtio(command, service.takeConnectionDescriptor(), gpu_device_id);
    std::vector<const char*> arguments;
    for (const auto& argument : command)
        arguments.push_back(argument.c_str());
    const int result = uml::emulator::run_with_descriptors(created,
        static_cast<int>(arguments.size()), arguments.data(), nullptr, std::move(descriptors));
    service.stop();
    log_line("kept=" + std::to_string(kept_creations.load()));
    log_line("run returned " + std::to_string(result));
    std::_Exit(result == 0 ? 0 : 11);
}

std::string describe(int status) {
    if (WIFEXITED(status))
        return "exit " + std::to_string(WEXITSTATUS(status));
    if (WIFSIGNALED(status))
        return std::string{"signal "} + strsignal(WTERMSIG(status));
    return "status " + std::to_string(status);
}

/* One boot of a case: its console, and how its process ended. */
struct Run final {
    std::string console;
    std::vector<std::string> problems;
};

/* Boots one guest of `test`, holds CPU1 when the guest asks for it, and
 * returns the console with what any run must not show. */
Run boot_guest(const char* self, const std::string& test, const char* kernel_path,
    const char* init_path, const std::string& scratch, long count) {
    int console[2];
    int control[2];
    if (::pipe(console) != 0 || ::pipe(control) != 0)
        throw std::runtime_error{"cannot create the guest's pipes"};
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&actions, console[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, console[1], STDERR_FILENO);
    posix_spawn_file_actions_adddup2(&actions, control[0], hold_descriptor);
    for (const int descriptor : {console[0], console[1], control[0], control[1]})
        if (descriptor != hold_descriptor)
            posix_spawn_file_actions_addclose(&actions, descriptor);
    const std::string number = std::to_string(count);
    const char* child_arguments[]{self, "--child", test.c_str(), kernel_path, init_path,
        scratch.c_str(), number.c_str(), nullptr};
    pid_t child = 0;
    const int spawned = posix_spawn(
        &child, self, &actions, nullptr, const_cast<char* const*>(child_arguments), environ);
    posix_spawn_file_actions_destroy(&actions);
    ::close(console[1]);
    ::close(control[0]);
    if (spawned != 0)
        throw std::runtime_error{"cannot start the guest process"};
    guest_process = child;

    Run run;
    const auto deadline = std::chrono::steady_clock::now() + child_deadline;
    bool timed_out = false;
    std::size_t scanned = 0;
    long holds = 0;
    for (;;) {
        if (std::chrono::steady_clock::now() > deadline) {
            timed_out = true;
            ::kill(child, SIGKILL);
            break;
        }
        struct pollfd waiting{console[0], POLLIN, 0};
        if (::poll(&waiting, 1, 100) <= 0)
            continue;
        char buffer[4096];
        const auto got = ::read(console[0], buffer, sizeof(buffer));
        if (got <= 0)
            break;
        run.console.append(buffer, static_cast<std::size_t>(got));
        for (auto end = run.console.find('\n', scanned); end != std::string::npos;
            end = run.console.find('\n', scanned)) {
            const std::string_view line{run.console.data() + scanned, end - scanned};
            scanned = end + 1;
            if (line.find("VBLANK hold ") == std::string_view::npos)
                continue;
            /* The console reaches here some milliseconds after the
			 * tick; the delays spread the holds over the frame that
			 * follows the one the timer stops at. */
            std::this_thread::sleep_for(std::chrono::milliseconds{8 + (holds++ % 8) * 2});
            const char byte = 1;
            (void)!::write(control[1], &byte, 1);
        }
    }
    int status = 0;
    ::waitpid(child, &status, 0);
    guest_process = 0;
    ::close(console[0]);
    ::close(control[1]);

    const std::string log_path = scratch + "/guest-" + test + "-" + number + ".log";
    std::ofstream{log_path} << run.console;
    if (timed_out)
        run.problems.push_back(
            "the guest did not stop within " + std::to_string(child_deadline.count()) + " s");
    else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        run.problems.push_back("the guest process ended with " + describe(status));
    for (const auto failure : failures)
        if (run.console.find(failure) != std::string::npos)
            run.problems.push_back("the guest printed \"" + std::string{failure} + "\"");
    return run;
}

bool report(const char* test, const Run& run, const std::string& passed) {
    if (run.problems.empty()) {
        std::printf("%s: %s\n", test, passed.c_str());
        return true;
    }
    for (const auto& problem : run.problems)
        std::fprintf(stderr, "guest-virtgpu-host-fault %s: %s\n", test, problem.c_str());
    const std::string& log = run.console;
    std::fprintf(stderr, "--- console ---\n%s\n",
        log.size() > 20000 ? log.substr(log.size() - 20000).c_str() : log.c_str());
    return false;
}

/* Where a run's creations are when the backend goes: all waiting in the ring,
 * some waiting for room in it, or still going on. */
enum class Load { in_ring, ring_full, churn };

/* Boots one guest with `children` creators and loses the backend. */
bool run_loss(const char* self, const char* kernel_path, const char* init_path,
    const std::string& scratch, long children, Load load) {
    const char* test = load == Load::churn ? "churn" : "loss";
    Run run = boot_guest(self, test, kernel_path, init_path, scratch, children);
    for (const auto expected : {"the vhost-user backend is gone", "LOSS done"})
        if (run.console.find(expected) == std::string::npos)
            run.problems.push_back(std::string{"missing \""} + expected + "\"");

    const std::regex outcome{"LOSS finished=([0-9]+) enodev=([0-9]+) handle=([0-9]+) "
                             "other=([0-9]+) slow=([0-9]+) abnormal=([0-9]+) gone=([0-9]+) "
                             "shmem_kib=([0-9]+),([0-9]+)"};
    const std::regex kept{"host-fault: kept=([0-9]+)"};
    std::smatch result;
    std::smatch held;
    std::string summary;
    if (!std::regex_search(run.console, result, outcome) ||
        !std::regex_search(run.console, held, kept)) {
        run.problems.push_back("the run reported no outcome");
    } else {
        summary = result.str() + " " + held.str();
        if (std::stol(result[1]) != children || std::stol(result[2]) != children ||
            std::stol(result[7]) != 1)
            run.problems.push_back("not every creation failed with "
                                   "ENODEV and left no device: " +
                summary);
        /* A leaked object keeps its 1 MiB of shared memory. */
        if (std::stol(result[9]) > std::stol(result[8]) + 2048)
            run.problems.push_back("objects stayed allocated: " + summary);
        const long in_ring = std::stol(held[1]);
        if (load == Load::churn) {
            if (in_ring < churn_creations_needed * children)
                run.problems.push_back("the creations did not go on "
                                       "across the loss: " +
                    summary);
        } else if (load == Load::ring_full ? !(in_ring > 0 && in_ring < children)
                                           : in_ring != children) {
            run.problems.push_back("the creations did not wait where "
                                   "this run puts them: " +
                summary);
        }
    }
    return report(test, run,
        std::to_string(children) + " creators failed promptly with ENODEV (" + summary + ")");
}

/* Boots one guest and holds CPU1 behind each stopping vblank timer. */
bool run_vblank(
    const char* self, const char* kernel_path, const char* init_path, const std::string& scratch) {
    Run run = boot_guest(self, "vblank", kernel_path, init_path, scratch, vblank_trials);
    long held = 0;
    for (auto at = run.console.find("host-fault: held cpu1"); at != std::string::npos;
        at = run.console.find("host-fault: held cpu1", at + 1))
        ++held;
    if (held != vblank_trials)
        run.problems.push_back("CPU1's thread was held " + std::to_string(held) + " times of " +
            std::to_string(vblank_trials));

    const std::regex outcome{"VBLANK trials=([0-9]+) restarted=([0-9]+) stale=([0-9]+) "
                             "off_grid=([0-9]+) errors=([0-9]+)"};
    std::smatch result;
    std::string summary;
    if (!std::regex_search(run.console, result, outcome) ||
        run.console.find("VBLANK done") == std::string::npos) {
        run.problems.push_back("the run reported no outcome");
    } else {
        summary = result.str();
        if (std::stol(result[2]) < vblank_restarts_needed)
            run.problems.push_back("too few trials restarted a "
                                   "stopped timer: " +
                summary);
        if (std::stol(result[3]) != 0)
            run.problems.push_back("a restart left the vblank a frame "
                                   "or more old: " +
                summary);
        if (std::stol(result[4]) != 0 || std::stol(result[5]) != 0)
            run.problems.push_back("vblanks off the grid or failed "
                                   "calls: " +
                summary);
    }
    return report("vblank", run, summary);
}

/* One fenced submission as the device logged it. */
struct Submission final {
    long number{};
    long context{};
    unsigned long flags{};
    long ring{};
};

/* Boots one guest on the fence-timeline device and checks what it saw against
 * what the kernel and the offer promise: a kernel with the topic, on a device
 * that offers the feature, puts the fences of a DRM file on a timeline of its
 * own, ring-flagged on ring 0, so the answer to the second file's later fence
 * leaves the first file's fence unsignalled until the device answers it;
 * every other pair has one timeline, flagless, and the answer signals the
 * first file's fence too. */
bool run_fence_timeline(const char* self, const char* kernel_path, const char* init_path,
    const std::string& scratch, bool offered) {
    const auto kernel = read_file(kernel_path);
    const bool has_topic = std::string_view{kernel.data(), kernel.size()}.find(
                               fence_timeline_marker) != std::string_view::npos;
    const bool timelines = has_topic && offered;
    const char* test = offered ? "fence-timeline" : "fence-timeline-unoffered";
    Run run = boot_guest(self, test, kernel_path, init_path, scratch, 1);

    const auto note = [&run](const std::string& problem) { run.problems.push_back(problem); };
    for (const auto expected : {"FENCE done"})
        if (run.console.find(expected) == std::string::npos)
            note(std::string{"missing \""} + expected + "\"");

    /* What the guest driver reports about the feature. */
    const bool driver_has = run.console.find(fence_timeline_marker) != std::string::npos;
    if (driver_has != has_topic)
        note(std::string{"the kernel image "} + (has_topic ? "has" : "lacks") +
            " the topic but its driver " + (driver_has ? "reports" : "does not report") +
            " the feature");
    const std::string negotiated_mark = std::string{"+"} + std::string{fence_timeline_marker};
    if ((run.console.find(negotiated_mark) != std::string::npos) != timelines)
        note(std::string{"the driver "} + (timelines ? "did not negotiate" : "negotiated") +
            " the fence timelines");

    /* What the device saw: the negotiation, and the four fenced submissions. */
    const std::regex negotiation{"host-fault: fence-timeline negotiated bit20=([01])"};
    std::smatch found;
    if (!std::regex_search(run.console, found, negotiation))
        note("the device saw no negotiation");
    else if ((found[1] == "1") != timelines)
        note(std::string{"the device saw the feature "} +
            (found[1] == "1" ? "negotiated" : "not negotiated") + " in a run that expects it " +
            (timelines ? "negotiated" : "not negotiated"));
    const std::regex submission{"host-fault: fence-timeline submit n=([0-9]+) ctx=([0-9]+) "
                                "flags=0x([0-9a-f]+) ring=([0-9]+) fence=[0-9]+"};
    std::vector<Submission> submissions;
    for (std::sregex_iterator at{run.console.begin(), run.console.end(), submission}, end;
        at != end; ++at)
        submissions.push_back({std::stol((*at)[1]), std::stol((*at)[2]),
            std::stoul((*at)[3], nullptr, 16), std::stol((*at)[4])});
    if (submissions.size() != 6) {
        note("the device saw " + std::to_string(submissions.size()) + " fenced submissions of 6");
    } else {
        /* The first four are two files' submissions, flagged on ring 0 when
         * the file has a timeline of its own. */
        for (std::size_t each = 0; each < 4; ++each) {
            const auto& sent = submissions[each];
            if (((sent.flags & flag_info_ring_index) != 0) != timelines || sent.ring != 0)
                note("submission " + std::to_string(sent.number) + " was sent with flags " +
                    std::to_string(sent.flags) + " and ring " + std::to_string(sent.ring) +
                    " where " + (timelines ? "a ring-flagged ring-0" : "a flagless") +
                    " fence is expected");
        }
        if (submissions[0].context == submissions[1].context ||
            submissions[1].context != submissions[2].context ||
            submissions[2].context != submissions[3].context)
            note("the submissions did not come from two files' contexts, one then the other");
        /* The fifth and sixth are a file's that names rings: its ring-1
         * submission goes out on ring 1 and the other stays flagless, on every
         * kernel. */
        if ((submissions[4].flags & flag_info_ring_index) == 0 || submissions[4].ring != 1)
            note("the submission on a ring was not sent on it: flags " +
                std::to_string(submissions[4].flags) + " ring " +
                std::to_string(submissions[4].ring));
        if ((submissions[5].flags & flag_info_ring_index) != 0)
            note("a submission of a file with rings that names none was sent ring-flagged");
        if (submissions[4].context != submissions[5].context ||
            submissions[4].context == submissions[1].context ||
            submissions[4].context == submissions[0].context)
            note("the last two submissions did not come from a third file's context");
    }

    /* What the guest saw. The answer to the third submission signals the
     * second file's earlier fence either way; whether it signals the first
     * file's depends on the timelines. */
    const std::regex middle{"FENCE mid answered=([01]) second_earlier=([01]) first=([01])"};
    const std::regex end{"FENCE end released=([01]) first=([01])"};
    const std::regex ring_file{"FENCE rings created=([01]) ring=([01]) other=([01])"};
    std::smatch mid;
    std::smatch last;
    std::smatch rings;
    std::string summary;
    if (!std::regex_search(run.console, mid, middle) ||
        !std::regex_search(run.console, last, end) ||
        !std::regex_search(run.console, rings, ring_file)) {
        note("the guest reported no outcome");
    } else {
        summary = mid.str() + "; " + last.str() + "; " + rings.str();
        if (mid[1] != "1" || mid[2] != "1")
            note("the answer did not signal the second file's fences: " + summary);
        if ((mid[3] == "0") != timelines)
            note(std::string{"the first file's fence was "} +
                (mid[3] == "0" ? "pending" : "signalled") +
                " after the answer to the second "
                "file's fence, where it is expected to be " +
                (timelines ? "pending" : "signalled") + ": " + summary);
        if (last[1] != "1" || last[2] != "1")
            note(
                "the first file's fence was not signalled once the device answered it: " + summary);
        if (rings[1] != "1" || rings[2] != "1" || rings[3] != "1")
            note("the file with rings did not get both its fences signalled: " + summary);
    }
    return report(test, run,
        std::string{timelines ? "per-file timelines" : "one timeline"} + " (kernel " +
            (has_topic ? "with" : "without") + " the topic, device " +
            (offered ? "offers" : "does not offer") + " the feature): " + summary);
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 7 && std::string_view{argv[1]} == "--child")
            run_child(argv[2], argv[3], argv[4], argv[5], argv[6]);
        const std::string_view test = argc == 5 ? argv[1] : "";
        if (test != "loss" && test != "vblank" && test != "fence-timeline" &&
            test != "fence-timeline-unoffered") {
            std::fprintf(stderr,
                "usage: %s loss|vblank|fence-timeline|fence-timeline-unoffered KERNEL INIT "
                "SCRATCH\n",
                argv[0]);
            return 2;
        }
        const std::string scratch = argv[4];
        if (::mkdir(scratch.c_str(), 0700) != 0 && errno != EEXIST)
            throw std::runtime_error{"cannot create " + scratch};
        std::signal(SIGINT, stop_guest);
        std::signal(SIGTERM, stop_guest);
        if (test == "vblank")
            return run_vblank(argv[0], argv[2], argv[3], scratch) ? 0 : 1;
        if (test.starts_with("fence-timeline"))
            return run_fence_timeline(argv[0], argv[2], argv[3], scratch, test == "fence-timeline")
                ? 0
                : 1;
        /* Answers awaited in the ring, then more than the ring holds, then
         * creations that go on while the ring has room. */
        const bool answered = run_loss(argv[0], argv[2], argv[3], scratch, 4, Load::in_ring);
        const bool full = run_loss(argv[0], argv[2], argv[3], scratch, 200, Load::ring_full);
        bool churn = true;
        for (int boot = 0; boot < churn_boots && churn; ++boot)
            churn = run_loss(argv[0], argv[2], argv[3], scratch, churn_children, Load::churn);
        return answered && full && churn ? 0 : 1;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "guest-virtgpu-host-fault: %s\n", error.what());
        return 1;
    }
}
