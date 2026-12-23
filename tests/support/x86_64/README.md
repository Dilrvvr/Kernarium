# Measuring the x86-64 translated code store

The instrumented FEX archives are test inputs. Build one with
`build-store-test-fex.sh SOURCE_ROOT BUILD_ROOT ios observer` from the same
replay as the verified device prefix. Package the device runtime with
`package-ios-frameworks.sh --sdk device --runtimes x86_64 --automation
--jit-measurement --configure-arg -DUML_X86_TEST_FEX_ARCHIVE=/path/to/archive`,
which configures `kernarium-ios-device-x86_64-measurement`; a prefix other
than its production default takes a second `--configure-arg` for
`UML_IOS_X86_DEPENDENCY_PREFIX`. The measurement build preset builds
`KernariumRuntimeMeasurements`. A release archive rejects the observer. The
reference compiler is host test-only and the packager rejects it even in
measurement packages.

The Mac measurement build uses FEXCore's ordinary native geometry by
default. Set `DARWIN_UML_X86_TRANSLATED_CODE_BOUNDED=1` in that build for a
fixed-class comparison. Keep the route identical in both arms.

Run both phone arms from one install with six vCPUs and the same guest RAM
and accepted image. Prepare JIT and detach as for a normal debugger launch.
Select `DARWIN_UML_X86_TRANSLATED_CODE_STORE=off` or `on` before launching
each fresh process. Write each numeric trace to a new absolute sandbox path
via `DARWIN_UML_X86_TRANSLATED_CODE_TRACE`. Collect the observer and arm lines,
including requested and actual RX size. Clean guest shutdown flushes the
carrier footers. The trace reader needs device-clock BOOT, READY and navigation
marks in `CLOCK_UPTIME_RAW` nanoseconds.

Use an isolated round disk, offline and signed out. Record cold-start pressure
for both arms separately, then alternate eight retained-disk starts in
off/on/on/off/off/on/on/off order. Every timed launch follows a clean Steam
session stop on the same round disk. Confirm the clean shutdown in the guest
log and record its duration. A Steam session killed after its stop timeout
requires an untimed recovery start followed by a clean stop before the next
timed launch. Retain the unclean stop and recovery evidence. BOOT marks the
start of guest execution.
Measure start from the start tap using the same device clock as READY. The
READY probe is a 160-pixel picture sampled twice per second. It requires two
samples with at least 3% of pixels above 64. Settle for 15 s, idle for 5 s,
then send Down Down Up Up Right Left at 1 Hz for 30 s. Count presented frames
in that window. Sample whole-task physical footprint (`TASK_VM_INFO.phys_footprint`)
independently of the JIT trace. Record the process limit, BOOT+30 s footprint,
peak, thermal state,
pressure, SIGILL and jetsam. The requested RX size does not establish actual
footprint and attempted alias retirement does not establish its charge.

Pass the timed and cold row arrays to `judge_translated_code_store.py`.
Each timed row includes `preceding_stop` and `stop`, with the guest-logged
`kind` and stop-tap to guest-exit `duration_s` from the two shutdowns.
Include the cache class, carrier count and reservations from the arm line.
The judge reports every pair. It uses unconditional paired and arm-median
peak and worst headroom lines at 114 MiB among rows that all follow a clean
stop. A block with an unclean predecessor or an unexplained memory failure
is inconclusive. High-boot frequencies from the 3.05 GiB BOOT+30 s split are
reported as diagnostics. The repeat ratio must reach 1.2 and paired start and presented
frame rate must meet their non-regression lines. SIGILL or jetsam fails the
proof. Clean the run's disk and trace files after preserving the report.

## Checking the code pool

The `pool-check` variant of `build-store-test-fex.sh` builds a FEXCore that
walks its code pool after each segment's turn and ends the process on the
first thing that does not hold. A Mac unit-test build configured with
`-DUML_X86_CODE_POOL_CHECK=ON` and `-DUML_X86_TEST_FEX_ARCHIVE` set to that
archive links it, and registers the tests that make each of the checker's
mistakes on purpose. It is never linked into a product.
