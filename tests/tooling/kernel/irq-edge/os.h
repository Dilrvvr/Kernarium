// SPDX-License-Identifier: GPL-2.0-or-later
#include <poll.h>
void panic(const char *, ...) __attribute__((noreturn));
void os_set_thread_name(const char *name);
void os_warn(const char *, ...);
#define UM_NSEC_PER_SEC 1000000000ULL
long long os_nsecs(void);
unsigned long long darwin_poll_nsecs(void);
// The backend's polls go through the driver, which can interrupt one.
int test_poll(struct pollfd *, nfds_t, int);
#define poll(fds, count, timeout) test_poll(fds, count, timeout)
