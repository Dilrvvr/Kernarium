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
 * A process boots one guest, so each run is a child process of this one, with
 * its console in a log the parent then checks.
 *
 *   uml_virtgpu_host_fault_tests loss|vblank KERNEL INIT SCRATCH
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
constexpr std::uint64_t gpu_feature_resource_blob = 1ULL << 3U;

constexpr std::uint32_t command_get_display_info = 0x0100;
constexpr std::uint32_t command_resource_create_2d = 0x0101;
constexpr std::uint32_t command_resource_create_blob = 0x010c;
constexpr std::uint32_t response_ok_no_data = 0x1100;
constexpr std::uint32_t response_ok_display_info = 0x1101;
constexpr std::uint32_t flag_fence = 1U << 0U;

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
    if (!lose)
        start_holder();
    uml::gpu::InProcessVhostUserService service{"Faulting GPU", "uml-host-fault",
        [lose, keep, blobs] { return std::make_unique<FaultingGpu>(lose, keep, blobs); }};
    /* SLUB checks that nothing is freed twice. */
    std::vector<std::string> command{"uml-virtgpu-host-fault", "ubd0c=" + disk, "initrd=" + initrd,
        "mem=1G", "ncpus=4", "slab_debug=FZPU", "virtgpu.test=" + test, "virtgpu.count=" + count};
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

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 7 && std::string_view{argv[1]} == "--child")
            run_child(argv[2], argv[3], argv[4], argv[5], argv[6]);
        const std::string_view test = argc == 5 ? argv[1] : "";
        if (test != "loss" && test != "vblank") {
            std::fprintf(stderr, "usage: %s loss|vblank KERNEL INIT SCRATCH\n", argv[0]);
            return 2;
        }
        const std::string scratch = argv[4];
        if (::mkdir(scratch.c_str(), 0700) != 0 && errno != EEXIST)
            throw std::runtime_error{"cannot create " + scratch};
        std::signal(SIGINT, stop_guest);
        std::signal(SIGTERM, stop_guest);
        if (test == "vblank")
            return run_vblank(argv[0], argv[2], argv[3], scratch) ? 0 : 1;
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
