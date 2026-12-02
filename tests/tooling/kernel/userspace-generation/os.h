// SPDX-License-Identifier: GPL-2.0-or-later
// The kernel interfaces os-Darwin/skas/process.c uses that upstream UML owns
// (os.h, kern_util.h, as-layout.h, skas.h, smp.h and their neighbours), as the
// test needs them. The series' own headers come from the series.
#ifndef FX_OS_H
#define FX_OS_H
#include <signal.h>
#include <stdarg.h>
#include <sys/types.h>
#include <sysdep/archsetjmp.h>
#include <sysdep/faultinfo.h>
#include <sysdep/ptrace.h>
#include "uml_darwin_bridge.h"

#define CONFIG_SMP 1
#define CONFIG_TRACE_IRQFLAGS 0
#define IS_ENABLED(option) (option)
#define UML_DARWIN_GUEST_ADDRESS_LIMIT 0x600000000000UL
#define UM_THREAD_SIZE 65536
#define UML_SHUTDOWN_POWER_OFF DARWIN_UML_SHUTDOWN_POWER_OFF
#define UML_SHUTDOWN_HALT DARWIN_UML_SHUTDOWN_HALT
#define UML_SHUTDOWN_RESTART DARWIN_UML_SHUTDOWN_RESTART
// The task switch is not exercised, so the libc routines stand in for the
// port's own.
#define UML_LONGJMP(buffer, value) longjmp(*(buffer), (value))
#define UML_SETJMP(buffer) setjmp(*(buffer))

#ifdef __cplusplus
extern "C" {
#endif

int setjmp(jmp_buf);
void longjmp(jmp_buf, int) __attribute__((noreturn));

struct mm_id {
	unsigned long darwin_generation;
};
struct siginfo;

int uml_curr_cpu(void);
void panic(const char *fmt, ...) __attribute__((noreturn));
void os_warn(const char *fmt, ...);
void fatal_sigsegv(void) __attribute__((noreturn));
int um_get_signals(void);
int um_set_signals(int enable);
int um_set_signals_trace(int enable);
void um_trace_signals_on(void);
void um_trace_signals_off(void);
void unblock_signals(void);
void unblock_signals_trace(void);
void block_signals_trace(void);
int change_sig(int signal, int on);
void interrupt_end(void);
int singlestepping(void);
void handle_syscall(struct uml_pt_regs *regs);
unsigned long segv(struct faultinfo fi, unsigned long ip, int is_user,
		   struct uml_pt_regs *regs, void *mc);
void relay_signal(int sig, struct siginfo *si, struct uml_pt_regs *regs,
		  void *mc);
void darwin_timer_enable_cooperative(void);
void darwin_timer_poll(struct uml_pt_regs *registers);
int darwin_timers_cooperative(void);
struct mm_id *current_mm_id(void);
void current_mm_sync(void);
void current_mm_force_sync(unsigned long address);
int current_mm_access_granted(unsigned long address, int is_write);
int current_mm_prefault_host_slot(unsigned long address, int is_write);
unsigned long current_tls(void);
void current_set_tls(unsigned long tls);

#ifdef __cplusplus
}
#endif
#endif
