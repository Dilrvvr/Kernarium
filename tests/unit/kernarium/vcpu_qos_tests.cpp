// SPDX-License-Identifier: GPL-2.0-or-later

#include "KernariumVcpuQos.hpp"
#include "guest_end.hpp"
#include "platform/background_figures.hpp"
#include "require.hpp"

#include <mach/mach.h>
#include <mach/task_policy.h>
#include <pthread.h>
#include <pthread/qos.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

/* The raise of the vCPU carriers' quality of service: which threads it takes,
 * that the system's own priority query reads it back and reads the old value
 * after the end, and that nothing is left held at the end of a raise, of an
 * object or of a thread that went. The threads here are stand-ins named as the
 * host names a carrier ("uml-vcpu-N-carrier"). */
namespace {

using uml::testing::require;

/* Whether the task's thread list holds the thread with `id`, an identifier that
 * no second thread is given. */
bool listed(std::uint64_t id)
{
    thread_act_array_t threads = nullptr;
    mach_msg_type_number_t count = 0;
    require(task_threads(mach_task_self(), &threads, &count) == KERN_SUCCESS, "the threads could not be listed");
    bool found = false;
    for (mach_msg_type_number_t index = 0; index < count; ++index) {
        thread_identifier_info_data_t info {};
        mach_msg_type_number_t infoCount = THREAD_IDENTIFIER_INFO_COUNT;
        if (thread_info(threads[index], THREAD_IDENTIFIER_INFO, reinterpret_cast<thread_info_t>(&info),
                &infoCount) == KERN_SUCCESS &&
            info.thread_id == id)
            found = true;
        (void)mach_port_deallocate(mach_task_self(), threads[index]);
    }
    (void)vm_deallocate(
        mach_task_self(), reinterpret_cast<vm_address_t>(threads), count * sizeof(thread_act_t));
    return found;
}

/* A thread that has a name and waits to be released, as a carrier waits for
 * the guest's work. */
class Worker final {
public:
    explicit Worker(std::string name)
        : name_(std::move(name))
    {
        thread_ = std::thread([this] {
            (void)pthread_setname_np(name_.c_str());
            {
                std::lock_guard lock(mutex_);
                (void)pthread_threadid_np(nullptr, &id_);
                mach_ = pthread_mach_thread_np(pthread_self());
                /* A send right of the task's own to the thread's port: the name
                 * stays, as a dead name, when the thread has gone, which is
                 * what the count of rights looks at. */
                right_ = mach_thread_self();
                ready_ = true;
            }
            changed_.notify_all();
            std::unique_lock lock(mutex_);
            changed_.wait(lock, [this] { return released_; });
        });
        std::unique_lock lock(mutex_);
        changed_.wait(lock, [this] { return ready_; });
    }

    Worker(const Worker&) = delete;
    Worker& operator=(const Worker&) = delete;

    ~Worker() { finish(); }

    /* Lets the thread return, and waits until it has and until the task no
     * longer lists it: a joined thread stays listed for a moment, and a count
     * of the carriers would still take it. */
    void finish()
    {
        {
            std::lock_guard lock(mutex_);
            released_ = true;
        }
        changed_.notify_all();
        if (!thread_.joinable())
            return;
        thread_.join();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (listed(id_)) {
            require(std::chrono::steady_clock::now() < deadline, "a joined thread stayed listed");
            std::this_thread::yield();
        }
    }

    /* The thread's port name, which the task holds a send right to until
     * `releaseRight()`. */
    [[nodiscard]] mach_port_t port() const { return right_; }
    void releaseRight()
    {
        if (right_ != MACH_PORT_NULL)
            (void)mach_port_deallocate(mach_task_self(), right_);
        right_ = MACH_PORT_NULL;
    }

    /* The base priority the system gives the thread now. */
    [[nodiscard]] int priority() const
    {
        thread_extended_info_data_t info {};
        mach_msg_type_number_t count = THREAD_EXTENDED_INFO_COUNT;
        require(thread_info(mach_, THREAD_EXTENDED_INFO, reinterpret_cast<thread_info_t>(&info), &count) ==
                    KERN_SUCCESS,
            "the thread's priority could not be read");
        return info.pth_priority;
    }

    /* The quality of service the thread asked for, which a raise leaves alone. */
    [[nodiscard]] qos_class_t requested() const
    {
        qos_class_t qos = QOS_CLASS_UNSPECIFIED;
        int relative = 0;
        require(pthread_get_qos_class_np(pthread_from_mach_thread_np(mach_), &qos, &relative) == 0,
            "the thread's quality of service could not be read");
        return qos;
    }

private:
    std::string name_;
    std::thread thread_;
    std::mutex mutex_;
    std::condition_variable changed_;
    bool ready_ = false;
    bool released_ = false;
    std::uint64_t id_ = 0;
    mach_port_t mach_ = MACH_PORT_NULL;
    mach_port_t right_ = MACH_PORT_NULL;
};

struct Rights {
    mach_port_urefs_t send = 0;
    mach_port_urefs_t dead = 0;
};

/* How many send and dead-name references the task holds on `port`. */
Rights rightsOn(mach_port_t port)
{
    Rights rights;
    (void)mach_port_get_refs(mach_task_self(), port, MACH_PORT_RIGHT_SEND, &rights.send);
    (void)mach_port_get_refs(mach_task_self(), port, MACH_PORT_RIGHT_DEAD_NAME, &rights.dead);
    return rights;
}

/* An override shows in a thread's priority only where the application's own
 * role leaves the thread below it: this process takes the role of an
 * application in the background for the test, as the application is while its
 * sound plays, and gives the old one back. */
class BackgroundRole final {
public:
    BackgroundRole()
    {
        mach_msg_type_number_t count = TASK_CATEGORY_POLICY_COUNT;
        boolean_t isDefault = FALSE;
        require(task_policy_get(mach_task_self(), TASK_CATEGORY_POLICY,
                    reinterpret_cast<task_policy_t>(&before_), &count, &isDefault) == KERN_SUCCESS,
            "the process's role could not be read");
        task_category_policy_data_t background {.role = TASK_BACKGROUND_APPLICATION};
        require(task_policy_set(mach_task_self(), TASK_CATEGORY_POLICY,
                    reinterpret_cast<task_policy_t>(&background), TASK_CATEGORY_POLICY_COUNT) == KERN_SUCCESS,
            "the process could not take the background role");
    }

    BackgroundRole(const BackgroundRole&) = delete;
    BackgroundRole& operator=(const BackgroundRole&) = delete;

    ~BackgroundRole()
    {
        (void)task_policy_set(mach_task_self(), TASK_CATEGORY_POLICY,
            reinterpret_cast<task_policy_t>(&before_), TASK_CATEGORY_POLICY_COUNT);
    }

private:
    task_category_policy_data_t before_ {};
};

std::vector<std::unique_ptr<Worker>> carriers(int count)
{
    std::vector<std::unique_ptr<Worker>> workers;
    for (int index = 0; index < count; ++index)
        workers.push_back(std::make_unique<Worker>("uml-vcpu-" + std::to_string(index) + "-carrier"));
    return workers;
}

/* The carriers, and only they, are raised, the system's priority query reads
 * the raise, and the end gives every priority back and leaves the quality of
 * service that the thread asked for as it was. */
void theCarriersAreRaisedAndOnlyThey()
{
    const BackgroundRole role;
    auto workers = carriers(3);
    Worker audio {"uml-audio"};
    Worker unnamed {""};

    const int carrierBefore = workers[0]->priority();
    const int audioBefore = audio.priority();
    const int unnamedBefore = unnamed.priority();
    const qos_class_t asked = workers[0]->requested();
    for (const auto& worker : workers)
        require(worker->priority() == carrierBefore, "the stand-in carriers do not start alike");

    kernarium::vcpu::QosRaise raise;
    require(raise.raised() == 0, "an override stood before any raise");
    require(raise.set(true) == 3, "the raise did not take the three carriers");
    require(raise.raised() == 3, "the raise holds another number of overrides than it raised");
    for (const auto& worker : workers) {
        require(worker->priority() > carrierBefore, "a carrier was not raised");
        require(worker->requested() == asked, "the raise changed the quality of service the carrier asked for");
    }
    require(audio.priority() == audioBefore, "a thread of another name was raised");
    require(unnamed.priority() == unnamedBefore, "a thread of no name was raised");

    require(raise.set(false) == 3, "the end did not end the three overrides");
    require(raise.raised() == 0, "an override stood after its end");
    for (const auto& worker : workers) {
        require(worker->priority() == carrierBefore, "a carrier kept its raise after the end");
        require(worker->requested() == asked, "the end changed the quality of service the carrier asked for");
    }
    require(raise.set(false) == 0, "an end with nothing raised ended something");
}

/* A second raise renews the first: it holds one override for each carrier and
 * not two, and one end ends all of them. */
void aRaiseStandingIsRenewedNotDoubled()
{
    const BackgroundRole role;
    auto workers = carriers(2);
    const int before = workers[0]->priority();

    kernarium::vcpu::QosRaise raise;
    require(raise.set(true) == 2, "the first raise did not take the two carriers");
    require(raise.set(true) == 2, "the second raise did not take the two carriers");
    require(raise.raised() == 2, "a raise standing was doubled by the next");
    require(raise.set(false) == 2, "the end did not end the two overrides");
    for (const auto& worker : workers)
        require(worker->priority() == before, "an override outlived the one end");
}

/* A raise reaches the carriers that exist when it is asked, and the end of it
 * is a call of its own: carriers that came later are not raised by the first
 * call, and those that went leave nothing held. */
void aGuestThatRestartedLeavesNothingHeld()
{
    const BackgroundRole role;
    kernarium::vcpu::QosRaise raise;
    {
        auto old = carriers(2);
        require(raise.set(true) == 2, "the raise did not take the old guest's carriers");
        /* The guest ends: its carriers return, with the raise standing. */
    }
    require(raise.raised() == 2, "the overrides of threads that went were dropped before the end");

    auto restarted = carriers(2);
    const int before = restarted[0]->priority();
    require(restarted[1]->priority() == before, "the new carriers do not start alike");
    require(raise.set(false) == 2, "the end did not end the overrides of the old guest's carriers");
    require(raise.raised() == 0, "an override of the old guest outlived the end");
    for (const auto& worker : restarted)
        require(worker->priority() == before, "the end touched the new guest's carriers");

    /* The new guest's carriers are raised by a raise of their own, and a
     * destroyed object ends it. */
    {
        kernarium::vcpu::QosRaise next;
        require(next.set(true) == 2, "the raise did not take the new guest's carriers");
        for (const auto& worker : restarted)
            require(worker->priority() > before, "a carrier of the new guest was not raised");
    }
    for (const auto& worker : restarted)
        require(worker->priority() == before, "a destroyed raise left a carrier raised");
}

/* The session record's count of the time the carriers were raised: a raise
 * counts while it stands, an end stops it, and a raise of nothing counts
 * nothing. */
void theTimeOfTheRaiseIsCounted()
{
    namespace platform = uml::platform;
    using namespace std::chrono_literals;
    platform::forgetBackgroundFigures();
    {
        kernarium::vcpu::QosRaise none;
        require(none.set(true) == 0, "a raise took a thread with no carrier's name");
        std::this_thread::sleep_for(20ms);
        require(platform::backgroundFigures().raise_ns == 0, "a raise of nothing was counted");
    }
    const BackgroundRole role;
    auto workers = carriers(2);
    kernarium::vcpu::QosRaise raise;
    require(raise.set(true) == 2, "the raise did not take the two carriers");
    std::this_thread::sleep_for(30ms);
    const auto during = platform::backgroundFigures().raise_ns;
    require(during >= 25'000'000ULL && during < 5'000'000'000ULL, "a raise in force was not counted");
    require(raise.set(true) == 2, "the renewed raise did not take the two carriers");
    require(raise.set(false) == 2, "the end did not end the two overrides");
    const auto ended = platform::backgroundFigures().raise_ns;
    require(ended >= during, "the count fell");
    std::this_thread::sleep_for(20ms);
    require(platform::backgroundFigures().raise_ns == ended, "an end went on counting");
    platform::forgetBackgroundFigures();
}

/* A close ends every override while the threads live and refuses the next
 * until the raise is opened again. */
void aClosedRaiseRaisesNothingUntilItIsOpened()
{
    const BackgroundRole role;
    auto workers = carriers(2);
    const int before = workers[0]->priority();
    kernarium::vcpu::QosRaise raise;
    require(raise.set(true) == 2, "the raise did not take the two carriers");
    require(raise.close() == 2, "the close did not end the two overrides");
    require(raise.raised() == 0, "an override stood after the close");
    for (const auto& worker : workers)
        require(worker->priority() == before, "a carrier kept its raise after the close");
    require(raise.set(true) == 0, "a closed raise raised a carrier");
    require(raise.raised() == 0, "a closed raise holds an override");
    require(raise.set(false) == 0, "the end of a closed raise ended something");
    raise.open();
    require(raise.set(true) == 2, "the reopened raise did not take the carriers");
    for (const auto& worker : workers)
        require(worker->priority() > before, "a carrier was not raised by the reopened raise");
    require(raise.close() == 2, "the second close did not end the two overrides");
}

/* A start that races the retirement of the carriers: the close comes first,
 * as the runtime's hooks make it, and nothing is raised after it, however the
 * calls interleave. Neither the carriers that go nor the threads that come
 * after them under the same names (the next boot's) are touched once it has
 * returned. */
void aStartRacingARetirementNeverReachesAThreadThatIsNotALiveCarrier()
{
    const BackgroundRole role;
    constexpr int cycles = 150;
    for (int cycle = 0; cycle < cycles; ++cycle) {
        kernarium::vcpu::QosRaise raise;
        auto old = carriers(3);
        const int before = old[0]->priority();
        std::atomic<bool> closed {false};
        std::atomic<bool> stop {false};
        std::atomic<int> late {0};
        std::thread raiser([&] {
            while (!stop.load()) {
                const bool after = closed.load();
                if (raise.set(true) != 0 && after)
                    late.fetch_add(1);
                std::this_thread::yield();
            }
        });
        for (int spin = 0; spin < cycle % 9; ++spin)
            std::this_thread::yield();
        (void)raise.close();
        closed.store(true);
        require(raise.raised() == 0, "an override stood after the close");
        for (const auto& worker : old)
            require(worker->priority() == before, "a carrier kept its raise after the close");
        /* The retirement, and the next boot's carriers under the same names. */
        old.clear();
        auto next = carriers(3);
        std::this_thread::yield();
        for (const auto& worker : next)
            require(worker->priority() == before, "a thread that was not a carrier of the closed raise was raised");
        stop.store(true);
        raiser.join();
        require(late.load() == 0, "a raise began after the close had returned");
        require(raise.raised() == 0, "an override was left standing");
        raise.open();
        require(raise.set(true) == 3, "the reopened raise did not take the next boot's carriers");
        for (const auto& worker : next)
            require(worker->priority() > before, "a carrier of the next boot was not raised");
        require(raise.close() == 3, "the close did not end the next boot's overrides");
    }
}

/* The rights the task holds on a carrier's port, which the system's own
 * reference of an override adds to: the end gives them back while the carrier
 * lives, and a carrier retired after it leaves no dead name beyond the one the
 * task's own right made for a thread nobody raised. */
void anEndLeavesNoMachRightBehind()
{
    const BackgroundRole role;
    auto raised = std::make_unique<Worker>("uml-vcpu-0-carrier");
    auto control = std::make_unique<Worker>("uml-audio");
    const Rights start = rightsOn(raised->port());
    const Rights controlStart = rightsOn(control->port());
    kernarium::vcpu::QosRaise raise;
    require(raise.set(true) == 1, "the raise did not take the carrier");
    const Rights standing = rightsOn(raised->port());
    require(raise.close() == 1, "the close did not end the override");
    const Rights ended = rightsOn(raised->port());
    require(ended.send == start.send && ended.dead == start.dead,
        "the close left a right on the carrier's port: " + std::to_string(ended.send) + "/" +
            std::to_string(ended.dead) + " against " + std::to_string(start.send) + "/" +
            std::to_string(start.dead));
    std::fprintf(stderr, "rights on the carrier: start %u/%u, raised %u/%u, ended %u/%u\n",
        start.send, start.dead, standing.send, standing.dead, ended.send, ended.dead);
    /* The retirement, after the end: the thread's rights turn into one dead
     * name, and the raised carrier holds no more of them than a thread that
     * nobody raised. The system takes a moment after the join to do it. */
    raised->finish();
    control->finish();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    Rights goneRaised = rightsOn(raised->port());
    Rights goneControl = rightsOn(control->port());
    while ((goneRaised.send != 0 || goneControl.send != 0) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        goneRaised = rightsOn(raised->port());
        goneControl = rightsOn(control->port());
    }
    std::fprintf(stderr, "after the retirement: carrier %u/%u (was %u/%u), control %u/%u (was %u/%u)\n",
        goneRaised.send, goneRaised.dead, start.send, start.dead, goneControl.send, goneControl.dead,
        controlStart.send, controlStart.dead);
    require(goneRaised.send == 0 && goneControl.send == 0, "a retired thread's port did not die");
    require(goneRaised.dead == goneControl.dead,
        "a carrier retired after the close holds a right that a thread nobody raised does not");
    raised->releaseRight();
    control->releaseRight();
}

/* The guest's own report that it is ending closes the raise: the runtime
 * registers `closeAtGuestEnd` for the run. */
void theGuestsOwnReportClosesTheRaiseBeforeItsThreadsGo()
{
    const BackgroundRole role;
    auto workers = carriers(2);
    const int before = workers[0]->priority();
    kernarium::vcpu::QosRaise raise;
    require(raise.set(true) == 2, "the raise did not take the two carriers");
    {
        uml::device::GuestEndRegistration registration {&kernarium::vcpu::closeAtGuestEnd, &raise};
        uml::device::notify_guest_end();
        require(raise.raised() == 0, "the report left an override standing");
        for (const auto& worker : workers)
            require(worker->priority() == before, "a carrier kept its raise after the report");
        require(raise.set(true) == 0, "a raise began after the guest said it was ending");
    }
    raise.open();
    require(raise.set(true) == 2, "the opened raise did not take the carriers");
    uml::device::notify_guest_end();
    require(raise.raised() == 2, "a report reached a registration that had gone");
    require(raise.close() == 2, "the close did not end the two overrides");
}

/* The throttle's interval ends with the carriers it belonged to: a guest that
 * restarts records no throttle time for its next boot before the application
 * holds that boot's threads down. */
void theThrottleIntervalEndsWithTheCarriers()
{
    namespace platform = uml::platform;
    using namespace std::chrono_literals;
    platform::forgetBackgroundFigures();
    platform::noteBackgroundThrottle(true);
    std::this_thread::sleep_for(20ms);
    require(platform::backgroundFigures().throttle_ns >= 15'000'000ULL, "a throttle in force was not counted");
    kernarium::vcpu::QosRaise raise;
    kernarium::vcpu::endBackgroundPolicy(raise);
    const auto ended = platform::backgroundFigures().throttle_ns;
    std::this_thread::sleep_for(20ms);
    require(platform::backgroundFigures().throttle_ns == ended, "the throttle went on counting for a boot that ended");
    platform::noteBackgroundThrottle(true);
    std::this_thread::sleep_for(20ms);
    require(platform::backgroundFigures().throttle_ns > ended, "the next boot's throttle was not counted");
    kernarium::vcpu::endBackgroundPolicy(raise);
    platform::forgetBackgroundFigures();
}

/* A stop that comes in the gap between two boots leaves the raise closed, in
 * every order of its two steps (the request, then the close) against the
 * boot's two (the open, then the look at the request): the carriers of the boot
 * that was opened retire without a raise standing on them. */
void aStopInTheGapBetweenTwoBootsLeavesTheRaiseClosed()
{
    const BackgroundRole role;
    auto workers = carriers(2);
    kernarium::vcpu::QosRaise raise;
    std::atomic_bool stop {false};
    const auto publish = [&] { stop.store(true); };
    const auto pending = [&] { return stop.load(); };

    /* The stop is over before the boot opens: the open finds the request. */
    raise.close();
    kernarium::vcpu::closeForStop(raise, publish);
    kernarium::vcpu::openForBoot(raise, pending);
    require(raise.set(true) == 0, "a boot that opened after a stop raised the carriers");
    require(raise.raised() == 0, "an override stood after a stop that came before the open");

    /* The request comes after the boot's open and before its look: the look
     * finds it, and the stop's own close, which comes later, finds the raise
     * closed. */
    stop.store(false);
    kernarium::vcpu::openForBoot(raise, [&] {
        publish();
        return pending();
    });
    require(raise.set(true) == 0, "a stop between the open and the look left the raise open");
    kernarium::vcpu::closeForStop(raise, [] {});
    require(raise.set(true) == 0, "the stop's close opened the raise");

    /* The request comes after the boot's look: the close, which comes after the
     * request, ends what the boot raised. */
    stop.store(false);
    kernarium::vcpu::openForBoot(raise, pending);
    require(raise.set(true) == 2, "a boot with no stop pending did not raise the carriers");
    kernarium::vcpu::closeForStop(raise, publish);
    require(raise.raised() == 0, "the stop's close left an override standing");
    require(raise.set(true) == 0, "a raise asked after the stop raised the carriers");

    /* A boot after that, with the request gone, raises again. */
    stop.store(false);
    kernarium::vcpu::openForBoot(raise, pending);
    require(raise.set(true) == 2, "the next run's boot did not raise the carriers");
    require(raise.close() == 2, "the close did not end the two overrides");
}

/* The same against threads that race: whichever way the two interleave, the
 * raise is closed once both have run. */
void aStopRacingABootsOpenLeavesTheRaiseClosed()
{
    const BackgroundRole role;
    auto workers = carriers(2);
    kernarium::vcpu::QosRaise raise;
    std::atomic_bool stop {false};
    for (int round = 0; round < 2000; ++round) {
        stop.store(false);
        raise.close();
        std::atomic<int> ready {0};
        const auto meet = [&ready] {
            ready.fetch_add(1);
            while (ready.load() < 2) {
            }
        };
        std::thread boot {[&] {
            meet();
            kernarium::vcpu::openForBoot(raise, [&] { return stop.load(); });
        }};
        std::thread stopper {[&] {
            meet();
            kernarium::vcpu::closeForStop(raise, [&] { stop.store(true); });
        }};
        boot.join();
        stopper.join();
        require(raise.set(true) == 0, "a stop racing a boot's open left the raise open");
    }
}

/* A throttle that listed the carriers before they were joined notes its result
 * before the end of the boot's policy, so the meter does not count a boot that
 * has no throttled thread. */
void aThrottleStillUnderWayDoesNotOutliveTheEndOfTheBoot()
{
    namespace platform = uml::platform;
    using namespace std::chrono_literals;
    platform::forgetBackgroundFigures();
    Worker carrier {"uml-vcpu-0-carrier"};
    kernarium::vcpu::QosRaise raise;
    std::mutex mutex;
    std::condition_variable changed;
    bool inside = false;
    bool release = false;
    std::thread throttle {[&] {
        const int result = kernarium::vcpu::applyBackgroundThrottle(true, [&](thread_act_t) {
            std::unique_lock lock(mutex);
            inside = true;
            changed.notify_all();
            changed.wait(lock, [&] { return release; });
            return true;
        });
        require(result == 1, "the throttle did not take the carrier");
    }};
    {
        std::unique_lock lock(mutex);
        changed.wait(lock, [&] { return inside; });
    }
    std::thread end {[&] { kernarium::vcpu::endBackgroundPolicy(raise); }};
    /* The end comes while the throttle still lists. */
    std::this_thread::sleep_for(50ms);
    {
        std::lock_guard lock(mutex);
        release = true;
    }
    changed.notify_all();
    throttle.join();
    end.join();
    const auto ended = platform::backgroundFigures().throttle_ns;
    std::this_thread::sleep_for(20ms);
    require(platform::backgroundFigures().throttle_ns == ended,
        "a throttle that finished after the end of the boot went on counting for the next");
    /* A throttle that lists the carriers a boot has counts. */
    require(kernarium::vcpu::applyBackgroundThrottle(true, [](thread_act_t) { return true; }) == 1,
        "the throttle did not take the carrier");
    std::this_thread::sleep_for(20ms);
    require(platform::backgroundFigures().throttle_ns > ended, "a throttle in force was not counted");
    kernarium::vcpu::endBackgroundPolicy(raise);
    /* One that takes nothing counts nothing. */
    require(kernarium::vcpu::applyBackgroundThrottle(true, [](thread_act_t) { return false; }) == 0,
        "the throttle changed a thread it was told it could not");
    const auto none = platform::backgroundFigures().throttle_ns;
    std::this_thread::sleep_for(20ms);
    require(platform::backgroundFigures().throttle_ns == none, "a throttle that took no thread was counted");
    platform::forgetBackgroundFigures();
}

/* No carrier, no raise: the call says zero and holds nothing. */
void noCarriersNoRaise()
{
    Worker audio {"uml-audio"};
    kernarium::vcpu::QosRaise raise;
    require(raise.set(true) == 0, "a raise took a thread with no carrier's name");
    require(raise.raised() == 0, "a raise holds an override with no carrier");
    require(raise.set(false) == 0, "the end of nothing ended something");
}

/* Calls from several threads leave no override held once every one has ended
 * its own, and none of the calls fails. */
void callsFromSeveralThreadsDoNotLeak()
{
    const BackgroundRole role;
    auto workers = carriers(2);
    const int before = workers[0]->priority();
    kernarium::vcpu::QosRaise raise;
    std::atomic<int> failures {0};
    std::vector<std::thread> callers;
    for (int index = 0; index < 4; ++index)
        callers.emplace_back([&] {
            for (int round = 0; round < 200; ++round) {
                if (raise.set(true) != 2)
                    failures.fetch_add(1);
                if (raise.set(false) < 0)
                    failures.fetch_add(1);
            }
        });
    for (auto& caller : callers)
        caller.join();
    require(failures.load() == 0, "a call raced with another and failed");
    require(raise.set(false) >= 0 && raise.raised() == 0, "an override was left held by the racing calls");
    for (const auto& worker : workers)
        require(worker->priority() == before, "a carrier was left raised by the racing calls");
}

}  // namespace

int main()
{
    theCarriersAreRaisedAndOnlyThey();
    aRaiseStandingIsRenewedNotDoubled();
    aGuestThatRestartedLeavesNothingHeld();
    aClosedRaiseRaisesNothingUntilItIsOpened();
    aStartRacingARetirementNeverReachesAThreadThatIsNotALiveCarrier();
    anEndLeavesNoMachRightBehind();
    theGuestsOwnReportClosesTheRaiseBeforeItsThreadsGo();
    theThrottleIntervalEndsWithTheCarriers();
    aStopInTheGapBetweenTwoBootsLeavesTheRaiseClosed();
    aStopRacingABootsOpenLeavesTheRaiseClosed();
    aThrottleStillUnderWayDoesNotOutliveTheEndOfTheBoot();
    noCarriersNoRaise();
    theTimeOfTheRaiseIsCounted();
    callsFromSeveralThreadsDoNotLeak();
    std::puts("PASS: the vCPU carriers' quality of service is raised and given back, and nothing is left held");
    return EXIT_SUCCESS;
}
