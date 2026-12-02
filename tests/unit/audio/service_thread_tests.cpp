// SPDX-License-Identifier: GPL-2.0-or-later

// The thread that serves the guest's sound device: it carries every period
// between the guest and the host's output with a few milliseconds of slack, so
// the production factory starts it above the default quality of service (and
// never real-time).

#include "in_process_service.hpp"
#include "require.hpp"

#include <mach/mach.h>
#include <pthread.h>
#include <pthread/qos.h>

#include <cstring>
#include <optional>

namespace {

using uml::testing::require;

/* The quality of service of this process's thread called `name`, if there is
 * one. */
[[nodiscard]] std::optional<qos_class_t> qualityOfServiceOf(const char* name)
{
    thread_act_array_t threads = nullptr;
    mach_msg_type_number_t count = 0;
    require(::task_threads(::mach_task_self(), &threads, &count) ==
        KERN_SUCCESS);
    std::optional<qos_class_t> found;
    for (mach_msg_type_number_t index = 0; index < count; ++index) {
        thread_extended_info_data_t info {};
        mach_msg_type_number_t infoCount = THREAD_EXTENDED_INFO_COUNT;
        if (!found &&
            ::thread_info(threads[index], THREAD_EXTENDED_INFO,
                reinterpret_cast<thread_info_t>(&info),
                &infoCount) == KERN_SUCCESS &&
            std::strcmp(info.pth_name, name) == 0) {
            const pthread_t thread =
                ::pthread_from_mach_thread_np(threads[index]);
            qos_class_t quality = QOS_CLASS_UNSPECIFIED;
            int relative = 0;
            require(thread != nullptr);
            require(::pthread_get_qos_class_np(thread, &quality, &relative) ==
                0);
            found = quality;
        }
        (void)::mach_port_deallocate(::mach_task_self(), threads[index]);
    }
    (void)::vm_deallocate(::mach_task_self(),
        reinterpret_cast<vm_address_t>(threads),
        count * sizeof(thread_act_t));
    return found;
}

void theServiceThreadRunsAboveTheDefault()
{
    uml::audio::ServiceOptions options;
    options.output = uml::audio::OutputMode::null;
    const auto service = uml::audio::makeInProcessService(options);
    const auto quality = qualityOfServiceOf("uml-audio");
    require(quality.has_value(), "no thread is named uml-audio");
    require(*quality == QOS_CLASS_USER_INITIATED,
        "the sound thread is not at user-initiated quality of service");
}

} // namespace

int main()
{
    theServiceThreadRunsAboveTheDefault();
    return 0;
}
