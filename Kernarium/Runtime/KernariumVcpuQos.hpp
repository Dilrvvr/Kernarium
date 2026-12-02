// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "platform/background_figures.hpp"

#include <mach/mach.h>
#include <pthread.h>
#include <pthread/qos.h>

#include <cstring>
#include <mutex>
#include <utility>
#include <vector>

namespace kernarium::vcpu {

/* The guest's vCPU carrier threads, which the host names "uml-vcpu-..." when it
 * starts them. */
inline constexpr char carrierPrefix[] = "uml-vcpu-";

/* Calls `change(thread)` for each carrier thread of this process, with its
 * Mach port, and returns how many calls answered true; a negative value when
 * the process's threads could not be listed. A thread that exits meanwhile is
 * one the call may or may not see. */
template <typename Change>
[[nodiscard]] int forEachCarrier(Change&& change)
{
    thread_act_array_t threads = nullptr;
    mach_msg_type_number_t count = 0;
    if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS)
        return -1;
    int changed = 0;
    for (mach_msg_type_number_t index = 0; index < count; ++index) {
        thread_extended_info_data_t info {};
        mach_msg_type_number_t infoCount = THREAD_EXTENDED_INFO_COUNT;
        if (thread_info(
                threads[index],
                THREAD_EXTENDED_INFO,
                reinterpret_cast<thread_info_t>(&info),
                &infoCount) == KERN_SUCCESS &&
            std::strncmp(info.pth_name, carrierPrefix, sizeof(carrierPrefix) - 1U) == 0 &&
            change(threads[index])) {
            ++changed;
        }
        (void)mach_port_deallocate(mach_task_self(), threads[index]);
    }
    (void)vm_deallocate(
        mach_task_self(),
        reinterpret_cast<vm_address_t>(threads),
        count * sizeof(thread_act_t));
    return changed;
}

/* The user-initiated quality of service for the carriers while the
 * application lifts them for a sound that plays behind its screen. The
 * carriers keep the default quality of service, which the system runs mostly
 * on the efficiency cores while the application is in the background, long
 * enough behind other work to run the sound's ring dry. An override raises a
 * thread's quality of service without touching the one the thread asked for,
 * so ending it gives the thread back exactly what it had.
 *
 * It holds every override it started, in this object and nowhere else, so that
 * nothing outlives a call that ends them: `set(false)` ends them all, and a
 * `set(true)` that finds some ends them first and raises the threads that exist
 * now. Calls may come from any thread.
 *
 * An override belongs to a thread that lives: a start reaches a thread through
 * its `pthread_t`, which is dead storage once the guest's shutdown has joined
 * the thread, and an end that comes after the thread's exit leaves a dead
 * Mach name behind. So the runtime closes the raise (`close()`) before the
 * carriers can be retired, on every path a guest ends by (the guest's own
 * report of its shutdown, and the application's stop), and opens it again
 * (`open()`) when the next boot begins, before that boot has a carrier. While
 * it is closed, a `set(true)` raises nothing. */
class QosRaise final {
public:
    QosRaise() = default;
    QosRaise(const QosRaise&) = delete;
    QosRaise& operator=(const QosRaise&) = delete;
    ~QosRaise() { (void)set(false); }

    /* Raises the carriers that exist now (true), or ends every raise (false).
     * Returns the number of threads raised, or of overrides ended; a negative
     * value if the threads could not be listed (nothing is raised then). A
     * raise asked for while the object is closed raises nothing. */
    int set(bool raised)
    {
        std::lock_guard lock(mutex_);
        const int ended = endAll();
        if (!raised) {
            ::uml::platform::noteBackgroundRaise(false);
            return ended;
        }
        if (closed_)
            return 0;
        const int started = forEachCarrier([this](thread_act_t thread) {
            const pthread_t carrier = pthread_from_mach_thread_np(thread);
            if (carrier == nullptr)
                return false;
            const pthread_override_t override =
                pthread_override_qos_class_start_np(carrier, QOS_CLASS_USER_INITIATED, 0);
            if (override == nullptr)
                return false;
            try {
                overrides_.push_back(override);
            } catch (...) {
                (void)pthread_override_qos_class_end_np(override);
                return false;
            }
            return true;
        });
        /* The session record counts the time some thread was raised. */
        ::uml::platform::noteBackgroundRaise(!overrides_.empty());
        return started;
    }

    /* Ends every raise and refuses the next until `open()`. Returns the number
     * of overrides ended. A start that is under way finishes first, so that when
     * this returns no override stands and none can start: the threads may be
     * retired from then on. It takes the lock a start holds, which is held only
     * across calls that wait for nothing, so it may be called where the guest's
     * shutdown waits for it (`device/guest_end/guest_end.hpp`). */
    int close()
    {
        std::lock_guard lock(mutex_);
        closed_ = true;
        const int ended = endAll();
        ::uml::platform::noteBackgroundRaise(false);
        return ended;
    }

    /* Allows a raise again: a boot begins, with no carrier yet. */
    void open()
    {
        std::lock_guard lock(mutex_);
        closed_ = false;
    }

    /* How many overrides stand now. */
    [[nodiscard]] std::size_t raised() const
    {
        std::lock_guard lock(mutex_);
        return overrides_.size();
    }

private:
    int endAll()
    {
        const int ended = static_cast<int>(overrides_.size());
        for (const pthread_override_t override : overrides_)
            (void)pthread_override_qos_class_end_np(override);
        overrides_.clear();
        return ended;
    }

    mutable std::mutex mutex_;
    std::vector<pthread_override_t> overrides_;
    bool closed_ = false;
};

/* The callback of the guest's own report that it is ending
 * (`uml::device::GuestEndRegistration`), whose context is the `QosRaise`: the
 * raise closes while the carriers live. */
inline void closeAtGuestEnd(void* context) noexcept
{
    (void)static_cast<QosRaise*>(context)->close();
}

/* The application's stop, in the order that holds against a boot that begins
 * meanwhile: the request is published first and the raise closes after, so a
 * boot that opens the raise before the close sees the request (`openForBoot`),
 * and one that opens it after the close finds the request already there. */
template <typename PublishStop>
void closeForStop(QosRaise& raise, PublishStop&& publishStop)
{
    publishStop();
    (void)raise.close();
}

/* A boot begins, with no carrier yet: the raise may begin for it, unless the
 * application's stop is pending, which a close made before this open could not
 * have kept out. */
template <typename StopPending>
void openForBoot(QosRaise& raise, StopPending&& stopPending)
{
    raise.open();
    if (stopPending())
        (void)raise.close();
}

/* The turn of the throttle's note and of the end of a boot's policy: a throttle
 * that listed the carriers before they were joined notes its result before the
 * end of the boot's policy, not after it. */
inline std::mutex backgroundThrottleTurn;

/* Holds down (`enabled`) or releases the carriers that exist now with
 * `apply(thread)`, which answers whether it changed that thread, and notes for
 * the session record whether some thread stands held down. Returns how many
 * threads it changed, or a negative value if the threads could not be listed. */
template <typename Apply>
[[nodiscard]] int applyBackgroundThrottle(bool enabled, Apply&& apply)
{
    std::lock_guard turn(backgroundThrottleTurn);
    const int changed = forEachCarrier(std::forward<Apply>(apply));
    ::uml::platform::noteBackgroundThrottle(enabled && changed > 0);
    return changed;
}

/* The guest's carriers are gone, or about to be: what the application held on
 * them ends with them. The raise's overrides end while their threads live when
 * the object was closed before (`QosRaise::close`); this is for what is still
 * standing, and ends the session record's count of the throttle too, which
 * belongs to carriers that no longer exist. */
inline void endBackgroundPolicy(QosRaise& raise)
{
    (void)raise.set(false);
    std::lock_guard turn(backgroundThrottleTurn);
    ::uml::platform::noteBackgroundThrottle(false);
}

} // namespace kernarium::vcpu
