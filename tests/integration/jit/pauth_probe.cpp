// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Freestanding arm64 Linux probe for the disabled-address-key PAuth profile.
 * Install as /init in an initramfs to run without a userspace toolchain.
 */
extern "C" {
unsigned long probe_pacia(unsigned long, unsigned long);
unsigned long probe_ldraa(unsigned long, const unsigned long *);
void probe_retab();
unsigned long probe_braa();
unsigned long probe_pacga(unsigned long, unsigned long);
long probe_clone_thread(void *stack, int *tid);
[[noreturn]] void pauth_reset_thread();
extern const char probe_pacia_word, probe_ldraa_word, probe_retab_word,
	probe_braa_word, probe_pacga_word;
}

asm(R"(
	.text
	.global _start
_start:
	mov x0, sp
	b pauth_probe_start

	.global probe_pacia, probe_pacia_word
probe_pacia:
probe_pacia_word:
	.inst 0xdac10020 // pacia x0, x1
	ret

	.global probe_ldraa, probe_ldraa_word
probe_ldraa:
probe_ldraa_word:
	.inst 0xf8200420 // ldraa x0, [x1]
	ret

	.global probe_retab, probe_retab_word
probe_retab:
probe_retab_word:
	.inst 0xd65f0fff // retab
	ret

	.global probe_braa, probe_braa_word
probe_braa:
	adr x0, 1f
	mov x1, xzr
probe_braa_word:
	.inst 0xd71f0801 // braa x0, x1
	mov x0, #0
	ret
1:
	mov x0, #1
	ret

	.global probe_pacga, probe_pacga_word
probe_pacga:
probe_pacga_word:
	.inst 0x9ac13000 // pacga x0, x0, x1
	ret

	.global probe_clone_thread
probe_clone_thread:
	mov x4, x1
	mov x1, x0
	mov x0, #0x900
	movk x0, #0x21, lsl #16 // VM | SIGHAND | THREAD | CHILD_CLEARTID
	mov x2, xzr
	mov x3, xzr
	mov x8, #220
	svc #0
	cbz x0, pauth_reset_thread
	ret
)");

namespace {

enum Syscall : long {
	mkdirat = 34, mount = 40, openat = 56, read = 63, write = 64,
	exit_thread = 93, exit_group = 94, futex = 98, ptrace = 117,
	kill = 129, rt_sigaction = 134, reboot = 142, prctl = 167,
	getpid = 172, clone = 220, execve = 221, wait4 = 260,
};

constexpr long pac_reset_keys = 54;
constexpr long pac_set_enabled_keys = 60;
constexpr long pac_get_enabled_keys = 61;
constexpr long address_keys = 15;
constexpr long generic_key = 16;

long call(Syscall number, long a0 = 0, long a1 = 0, long a2 = 0,
	  long a3 = 0, long a4 = 0, long a5 = 0)
{
	register long x0 asm("x0") = a0;
	register long x1 asm("x1") = a1;
	register long x2 asm("x2") = a2;
	register long x3 asm("x3") = a3;
	register long x4 asm("x4") = a4;
	register long x5 asm("x5") = a5;
	register long x8 asm("x8") = number;
	asm volatile("svc #0" : "+r"(x0)
		     : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8)
		     : "memory", "cc");
	return x0;
}

long address(const void *p)
{
	return reinterpret_cast<long>(p);
}

template<unsigned N>
void print(const char (&text)[N])
{
	call(write, 1, address(text), N - 1);
}

[[noreturn]] void finish(int status)
{
	if (call(getpid) == 1) {
		const auto fd = status == 0 ? -1 : call(openat, -100, address("/proc/exitcode"), 1);
		if (status == 0 || (fd >= 0 && call(write, fd, address("1\n"), 2) == 2))
			call(reboot, 0xfee1dead, 672274793, 0x4321fedc);
	}
	call(exit_group, status);
	__builtin_trap();
}

void check(bool ok, const char *message, unsigned length)
{
	if (ok)
		return;
	print("FAIL PAuth ");
	call(write, 1, address(message), length);
	print("\n");
	finish(1);
}

template<unsigned N>
void check(bool ok, const char (&message)[N])
{
	check(ok, message, N - 1);
}

struct SigContext {
	unsigned long fault_address;
	unsigned long regs[31];
	unsigned long sp;
	unsigned long pc;
};

/* Linux AArch64 UAPI ucontext, through the integer portion of sigcontext. */
struct UContext {
	unsigned long flags;
	void *link;
	unsigned long stack[3];
	unsigned char signal_mask[128];
	alignas(16) SigContext registers;
};
static_assert(__builtin_offsetof(UContext, registers.pc) == 440);

volatile unsigned traps;
volatile bool allow_probe_traps;

void on_sigill(int, void *, UContext *context)
{
	const auto pc = context->registers.pc;
	if (!allow_probe_traps ||
	    (pc != reinterpret_cast<unsigned long>(&probe_pacia_word) &&
	     pc != reinterpret_cast<unsigned long>(&probe_ldraa_word) &&
	     pc != reinterpret_cast<unsigned long>(&probe_retab_word) &&
	     pc != reinterpret_cast<unsigned long>(&probe_braa_word) &&
	     pc != reinterpret_cast<unsigned long>(&probe_pacga_word))) {
		print("FAIL unexpected guest SIGILL\n");
		finish(1);
	}
	traps = traps + 1;
	context->registers.pc += 4;
}

struct SigAction {
	decltype(&on_sigill) handler;
	unsigned long flags;
	void *restorer;
	unsigned long mask;
};

unsigned long hwcap(const unsigned long *stack)
{
	const auto *env = stack + 1 + stack[0] + 1;
	while (*env != 0)
		++env;
	const auto *aux = env + 1;
	for (; aux[0] != 0; aux += 2)
		if (aux[0] == 16)
			return aux[1];
	return 0;
}

bool contains(const char *text, long size, const char *feature)
{
	for (long offset = 0; offset + 4 <= size; ++offset) {
		unsigned count = 0;
		while (count != 4 && text[offset + count] == feature[count])
			++count;
		if (count == 4 && offset > 0 && text[offset - 1] == ' ' &&
		    (offset + 4 == size || text[offset + 4] == ' ' ||
		     text[offset + 4] == '\n'))
			return true;
	}
	return false;
}

void check_cpuinfo()
{
	static char text[4096];
	const auto fd = call(openat, -100, address("/proc/cpuinfo"));
	check(fd >= 0, "open cpuinfo");
	const auto size = call(read, fd, address(text), sizeof(text));
	check(contains(text, size, "paca") && contains(text, size, "pacg"),
	      "cpuinfo PAuth features");
}

struct GenericCodes {
	unsigned long first;
	unsigned long second;

	bool operator==(const GenericCodes &) const = default;
};

GenericCodes codes()
{
	return {probe_pacga(0x12345678, 0x9abcdef0),
		probe_pacga(0x87654321, 0x0fedcba9)};
}

GenericCodes thread_parent;
GenericCodes signal_codes;
alignas(16) char thread_stack[65536];
int thread_tid = 1;
bool thread_ok;

void on_reset_signal(int, void*, UContext*)
{
	check(call(prctl, pac_reset_keys, generic_key) == 0, "signal RESET");
	signal_codes = codes();
}

void check_task_keys()
{
	thread_parent = codes();
	check(probe_clone_thread(thread_stack + sizeof(thread_stack), &thread_tid) > 0,
		"CLONE_VM thread");
	while (__atomic_load_n(&thread_tid, __ATOMIC_ACQUIRE) != 0)
		call(futex, address(&thread_tid), 0, 1);
	check(__atomic_load_n(&thread_ok, __ATOMIC_ACQUIRE) && codes() == thread_parent,
		"sibling RESET isolation");

	const SigAction action{on_reset_signal, 4, nullptr, 0};
	check(call(rt_sigaction, 10, address(&action), 0, 8) == 0, "install RESET handler");
	check(call(kill, call(getpid), 10) == 0, "send RESET signal");
	check(signal_codes != thread_parent && codes() == signal_codes,
		"signal RESET lost across sigreturn");
}

struct IoVec {
	void* base;
	unsigned long length;
};

void check_regsets(long child, bool data_tbi)
{
	constexpr long get_regset = 0x4204, set_regset = 0x4205;
	constexpr long pac_mask = 0x406, pac_enabled = 0x40a;
	constexpr unsigned long lower = 0x007f800000000000UL;
	constexpr unsigned long upper = 0xff00000000000000UL;
	const auto data_mask = data_tbi ? lower : (lower | upper);
	unsigned long masks[2]{};
	IoVec io{masks, sizeof(masks)};
	check(call(ptrace, get_regset, child, pac_mask, address(&io)) == 0 &&
			io.length == sizeof(masks) && masks[1] == (lower | upper) &&
			masks[0] == data_mask,
		"PAC mask regset");
	unsigned long enabled = ~0UL;
	io = {&enabled, sizeof(enabled)};
	check(call(ptrace, get_regset, child, pac_enabled, address(&io)) == 0 &&
			io.length == sizeof(enabled) && enabled == 0,
		"PAC enabled regset");
	check(call(ptrace, set_regset, child, pac_enabled, address(&io)) == 0, "PAC regset disable");
	enabled = 1;
	check(call(ptrace, set_regset, child, pac_enabled, address(&io)) == -22, "PAC regset enable");
}

bool equal(const char* left, const char* right)
{
	while (*left != '\0' && *left == *right) {
		++left;
		++right;
	}
	return *left == *right;
}

template<unsigned N>
bool expected_setting(const unsigned long *stack, const char *when_true,
		      const char *when_false, const char (&missing)[N])
{
	for (const auto* env = stack + 2 + stack[0]; *env != 0; ++env) {
		const auto* value = reinterpret_cast<const char*>(*env);
		if (equal(value, when_true))
			return true;
		if (equal(value, when_false))
			return false;
	}
	check(false, missing);
	finish(1);
}

void write_hex(char *text, unsigned long value)
{
	for (unsigned index = 0; index != 16; ++index)
		text[index] = "0123456789abcdef"[(value >> (60 - index * 4)) & 15];
	text[16] = '\0';
}

unsigned long read_hex(const char *text)
{
	unsigned long result = 0;
	for (unsigned index = 0; index != 16; ++index)
		result = (result << 4) |
			static_cast<unsigned>(text[index] >= 'a' ?
				text[index] - 'a' + 10 : text[index] - '0');
	return result;
}

} // namespace

extern "C" [[noreturn]] void pauth_reset_thread()
{
	const bool inherited = codes() == thread_parent;
	const bool reset = call(prctl, pac_reset_keys, generic_key) == 0 && codes() != thread_parent;
	__atomic_store_n(&thread_ok, inherited && reset, __ATOMIC_RELEASE);
	call(exit_thread, 0);
	__builtin_unreachable();
}

extern "C" [[noreturn]] void pauth_probe_start(const unsigned long *stack)
{
	call(mkdirat, -100, address("/proc"), 0555);
	call(mount, address("proc"), address("/proc"), address("proc"));
	const SigAction action{on_sigill, 4, nullptr, 0};
	check(call(rt_sigaction, 4, address(&action), 0, 8) == 0, "install SIGILL handler");

	const auto* arm = reinterpret_cast<const char*>(stack[2]);
	if (stack[0] == 4 && equal(arm, "pauth-exec")) {
		const GenericCodes old{
			read_hex(reinterpret_cast<const char*>(stack[3])),
			read_hex(reinterpret_cast<const char*>(stack[4])),
		};
		check(codes() != old, "generic key preserved across exec");
		print("PAuth PASS fork=same exec=changed reset=verified\n");
		finish(0);
	}

	const bool before = expected_setting(stack, "PAUTH_PROBE_ARM=before",
		"PAUTH_PROBE_ARM=after", "PAUTH_PROBE_ARM must select before or after");
	const auto caps = (hwcap(stack) >> 30) & 3;
	check(caps == (before ? 0UL : 3UL), "unexpected PACA/PACG for requested arm");
	if (!before) {
		unsigned long isar1;
		asm volatile("mrs %0, S3_0_C0_C6_1" : "=r"(isar1));
		check((isar1 & 0xff000ff0) == 0x10000100, "ISAR1 API/GPI");
		check_cpuinfo();
		check(call(prctl, pac_set_enabled_keys, address_keys, 0) == 0, "disable keys");
		check(call(prctl, pac_set_enabled_keys, address_keys, 1) == -22, "enable key");
		check(call(prctl, pac_set_enabled_keys, generic_key, 0) == -22,
		      "SET accepted generic key");
		check(call(prctl, pac_get_enabled_keys) == 0, "enabled keys");
	}

	allow_probe_traps = before;
	const unsigned long value = 0x123456789abcdef0;
	const auto preserved = probe_pacia(value, 0x98765432);
	const auto loaded = probe_ldraa(0, &value);
	probe_retab();
	const auto branched = probe_braa();
	const auto generic = probe_pacga(0xffff, 0x7890);
	allow_probe_traps = false;
	if (before) {
		check(traps == 5 && branched == 0, "baseline trap count");
		print("PAuth BEFORE traps=5\n");
		finish(0);
	}

	check(traps == 0 && preserved == value && loaded == value &&
	      branched == 1 && (generic & 0xffffffffUL) == 0, "in-engine operations");
	print("PAuth AFTER traps=0 paca=1 pacg=1 isar1=API/GPI prctl=verified\n");

	const auto original = codes();
	check(codes() == original, "unstable generic signature");
	check(call(prctl, pac_reset_keys, address_keys) == 0 && codes() == original,
	      "address reset altered generic key");
	check(call(prctl, pac_reset_keys, generic_key) == 0 && codes() != original,
	      "generic reset preserved key");

	const auto reset = codes();
	check(
		call(prctl, pac_reset_keys, 32) == -22 && codes() == reset, "RESET accepted unknown bits");
	check_task_keys();

	const auto parent = codes();
	const auto child = call(clone, 17);
	check(child >= 0, "fork");
	if (child == 0) {
		check(codes() == parent, "fork key mismatch");
		check(call(ptrace, 0) == 0 && call(kill, call(getpid), 19) == 0, "stop tracee");
		const char* const argv[]{"/pauth-compat", nullptr};
		const char* const env[]{nullptr};
		call(execve, address(argv[0]), address(argv), address(env));
		check(false, "exec compat probe");
		finish(1);
	}
	int status = -1;
	check(call(wait4, child, address(&status)) == child && status == 0x137f, "ptrace stop");
	const bool data_tbi = expected_setting(stack, "PAUTH_PROBE_TBI=on",
		"PAUTH_PROBE_TBI=off", "PAUTH_PROBE_TBI must select on or off");
	check_regsets(child, data_tbi);
	check(call(ptrace, 17, child) == 0, "detach tracee");
	check(call(wait4, child, address(&status)) == child && status == 0,
		"compat rejected PAuth controls");

	char first[17];
	char second[17];
	write_hex(first, parent.first);
	write_hex(second, parent.second);
	const auto *path = reinterpret_cast<const char *>(stack[1]);
	const char *const argv[]{path, "pauth-exec", first, second, nullptr};
	const char *const env[]{nullptr};
	call(execve, address(path), address(argv), address(env));
	check(false, "exec");
	finish(1);
}
