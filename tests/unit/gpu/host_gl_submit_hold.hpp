// SPDX-License-Identifier: GPL-2.0-or-later

// Holds the host Vulkan driver's submit thread, so that a batch the driver
// thread of a context has flushed stays queued for the GPU, and a test can ask
// what a caller is told about a texture that such a batch writes. Zink submits
// each batch on a queue thread of its own; this stops that thread while it
// waits for work, which a thread that is waiting for work can be, and starts it
// again when the hold ends.
#pragma once

#include <mach/mach.h>
#include <pthread.h>

#include <unistd.h>

#include <atomic>
#include <cstring>

namespace uml::gpu::testing {

class SubmitQueueHold final {
public:
    SubmitQueueHold() = default;
    SubmitQueueHold(const SubmitQueueHold&) = delete;
    SubmitQueueHold& operator=(const SubmitQueueHold&) = delete;
    ~SubmitQueueHold() { release(); }

    /* Stops the submit thread once it is waiting for work. False when the
     * driver runs no such thread, which is how it runs with one CPU or with
     * synchronous flushes: there is no queue to hold then. */
    [[nodiscard]] bool acquire()
    {
        thread_act_array_t threads {};
        mach_msg_type_number_t count = 0;
        if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS)
            return false;
        mach_port_t found = MACH_PORT_NULL;
        for (mach_msg_type_number_t index = 0; index < count; ++index) {
            const pthread_t thread = pthread_from_mach_thread_np(threads[index]);
            char name[64] {};
            if (found == MACH_PORT_NULL && thread != nullptr &&
                pthread_getname_np(thread, name, sizeof(name)) == 0 &&
                std::strstr(name, "zfq") != nullptr) {
                found = threads[index];
            } else {
                (void)mach_port_deallocate(mach_task_self(), threads[index]);
            }
        }
        (void)vm_deallocate(
            mach_task_self(),
            reinterpret_cast<vm_address_t>(threads),
            count * sizeof(*threads));
        if (found == MACH_PORT_NULL)
            return false;
        /* A thread that is waiting for work holds none of the queue's locks. */
        for (unsigned attempt = 0; attempt < 400; ++attempt) {
            thread_basic_info_data_t information {};
            mach_msg_type_number_t size = THREAD_BASIC_INFO_COUNT;
            if (thread_info(
                    found,
                    THREAD_BASIC_INFO,
                    reinterpret_cast<thread_info_t>(&information),
                    &size) == KERN_SUCCESS &&
                information.run_state == TH_STATE_WAITING) {
                if (thread_suspend(found) != KERN_SUCCESS)
                    break;
                thread_ = found;
                return true;
            }
            usleep(5'000);
        }
        (void)mach_port_deallocate(mach_task_self(), found);
        return false;
    }

    /* Starts the submit thread again. Safe from any thread, once. */
    void release()
    {
        const mach_port_t thread = thread_.exchange(MACH_PORT_NULL);
        if (thread == MACH_PORT_NULL)
            return;
        (void)thread_resume(thread);
        (void)mach_port_deallocate(mach_task_self(), thread);
    }

private:
    std::atomic<mach_port_t> thread_ {MACH_PORT_NULL};
};

} // namespace uml::gpu::testing
