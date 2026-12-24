# Testing and preparation

CMake/Ninja and CTest are the first-party source of truth. Start with the
narrowest relevant target or exact test, then run the one workflow that owns
the changed behavior. `cmake --list-presets=all` lists the preset surface.

## Test suites

Every first-party CTest has exactly one primary suite, set by the registering
helper in `cmake/UmlTesting.cmake`; `ctest -N -L <suite>` lists a tree's
registrations:

- `unit`: native C++/assembly behavior; no runtime Python, shell, kernel,
  network, CLI, or rootfs dependency;
- `tooling`: repository, build, manifest, and source-policy checks; and
- `integration`: guest, rootfs, GUI, network, and kernel behavior.

Performance and long external campaigns are not CTest correctness suites.

Rules every test follows:

- Every test has a hard `TIMEOUT` (unit default 600 s; tooling sized for gate
  concurrency on a loaded host). Internal waits are bounded below the test's
  `TIMEOUT` and never retried or unbounded. A tooling test that needs more
  than half its `TIMEOUT` on a loaded host is made cheaper (shared set-up, an
  event where a poll or sleep stands, fewer process starts) or split into
  `<test>-shard<N>` with `uml_add_tooling_shards`; it keeps its `TIMEOUT`.
- Remove temporary files on every exit path: Swift `ScratchDirectory` or
  `defer`, Java `finally`, Python `with` / `tempfile.TemporaryDirectory`
  (CTest sends `SIGINT` then `SIGKILL`, and `unittest` skips cleanup callbacks
  on `KeyboardInterrupt`).
- `<suite>-build-<tool>` fixtures are added automatically for built tools
  (`$<TARGET_FILE:...>`) so running a single test after configure works.
- Tooling tests run tools against fixtures rather than grepping tracked source
  or restating values another file owns; guest shell run on the host gets stubs
  for host-wide commands such as `sync`.
- A tooling test that reads the repository judges the files Git lists
  (`tests/tooling/support/tracked_tree.py`), never a directory walk that meets
  ignored files, and a test that resolves build settings states every local
  setting on the command line: a checkout with ignored local files gives the
  verdict of a clean worktree of the same commit.
- Unit tests keep scratch under `tests/unit/scratch/` (or `$TMPDIR` for Unix
  sockets so paths fit `sun_path`), take data paths as registration arguments,
  and assert with `tests/unit/require/require.hpp`. Shell tooling tests receive
  `test-scratch/<test>` as `$TMPDIR`.
- CPU instruction assets are generated in the build tree from checked-in tables
  and independent golden expectations using Python's standard library only
  ([source contract](../tools/instruction-corpus/README.md)); binaries are not
  tracked.

`repository-environment-portability` scans tracked and new unignored files for
private host/account values, private addresses, `Claude-Session:` trailers, Apple
signing identifiers, and Xcode builds outside the validated list. Add site
tokens to `UML_PORTABILITY_DENYLIST` (or
`${XDG_CONFIG_HOME:-$HOME/.config}/linux-um-darwin/portability-denylist`);
reviewed exceptions live in
`tests/tooling/cmake/environment-portability-allow.tsv` (unused entries fail).
`repository-license-headers` enforces the [licensing rule](../LICENSES/README.md)
with exceptions in `tests/tooling/cmake/license-header-exceptions.tsv`. Both
scripts document their rules with `--list-rules`.

For one test, use an anchored expression:

```sh
ctest --test-dir .build/presets/macos-unit \
  -R '^exact-test-name$' --output-on-failure
```

## Canonical host workflows

Every workflow needs the
[host prerequisites](../dependencies/README.md#host-prerequisites). A guest
test states its vCPU count with `ncpus=` (`guest-mmu-stress` skips on hosts
with fewer than ten vCPUs); launcher defaults follow the
[applications' vCPU limit](architecture.md#memory-and-executable-code).

```sh
cmake --workflow --preset check-unit        # the ordinary host check
cmake --workflow --preset check-tooling     # tooling tests alone
cmake --workflow --preset check-style       # pinned formatters and lint baselines
cmake --workflow --preset check-integration # see below
cmake --workflow --preset check-gpu
cmake --workflow --preset check-gpu-asan-ubsan
cmake --workflow --preset check-loader-asan-ubsan
cmake --workflow --preset check-unit-census # after a gadget cache or census change
```

The style workflow registers tooling tests only with `UML_BUILD_STYLE_TESTS`.
The five formatter checks compare the working tree to HEAD during rollout.
Each family switches to a full tracked-tree check after its sweep. The lint
checks compare all eligible files against committed, shrink-only baselines.
See the [style policy](../tools/style/README.md) and the
[verified lint tools prefix](../dependencies/README.md#prepare-build-and-verify).

Full sanitizer suites run separately (`macos-unit-asan-ubsan`/`unit-asan-ubsan`
and `macos-unit-tsan`/`unit-tsan`, instrumenting Objective-C++ too). Sanitized
tests take a free native window via
`tests/unit/memory/native_window_test_support.hpp`; AddressSanitizer ignores
`mlock()`, so wired-RAM cases report unsupported there. It also serves the
nothrow `operator new` itself and gives every thread a signal stack of its own:
a test that replaces `operator new` replaces the nothrow form too, one that
sets a signal stack puts the previous one back, and one that leaves a handler
by a jump restores the signal mask with it, so the thread can end.

Unit tests that open hardware video sessions (the video encoder and decoder
tests and the other users that
[`tests/support/video`](../tests/support/video/README.md) lists) take a lock
of the user account, so the gates of different worktrees on one host run them in
turn; the encoder's capability cache test discovers on the host once and runs
its other cases over a scripted host, and `platform-video-encoder-cache-stand-in`
runs them where no session can be opened.

The `unit-gpu` test preset owns GPU workflow test selection (`uml_add_gpu_unit_test`
requires a `gpu-` prefix; presets inheriting `unit-gpu` must not override its
filter). GPU unit tests isolate Metal's shader cache in their scratch
directory. GPU workflows require the `apple-gpu-vulkan-experiment` dependency
prefix; changes crossing Venus or KosmicKrisp also run `check-integration`.

### Opt-in lanes

A CTest lane registers only when its input is named; the runner's `--help` or
the test's header holds the mechanics.

| Lane | Entry point | Checks |
| --- | --- | --- |
| `dependency-kosmickrisp-spirv-regeneration` | `cmake --preset macos-tooling -DUML_KOSMICKRISP_SPIRV_BUILD_HOST=<host>` | prebuilt KosmicKrisp SPIR-V against a rebuild on the pinned Debian host |
| `apple-ios-mac-vk-gl-cts` | `macos-integration` with `UML_IOS_MAC_CTS_ROOTFS`, `_ROOTFS_RECEIPT` and `_CAMPAIGN` | CTS campaign in the unmodified iOS device build on an Apple silicon Mac |
| x86-64 phone pairs, a runner alone | [`x86_phone_pairs.py`](../tests/perf/README.md#x86-64-phone-pairs) on a connected iPhone (`--dry` without one) | a changed x86-64 engine against its control |
| `apple-ios-device-vk-cts` | `macos-integration` with `UML_IOS_DEVICE_VK_CTS_DEVICE` and `_CAMPAIGN` | Vulkan CTS campaign on a connected iOS device |
| `andarium-simulator-vulkan` | `macos-integration` with `UML_ANDARIUM_SIMULATOR_VULKAN_DEVICE` | Android's Vulkan presentation on lavapipe in Andarium's iOS Simulator build |
| `guest-v4l2-decode`, `-gpu` | `UML_V4L2_PROBE_BINARY` | the [Virtio video decoder](../darwin/device/video/README.md) |
| `guest-v4l2-encode` | `UML_V4L2_ENCODE_PROBE_BINARY` | the Virtio video encoder |
| `guest-v4l2-mmap-capture` | `UML_V4L2_MMAP_CAPTURE_PROBE_BINARY` | blob-backed capture buffer allocation on an idle guest |
| `guest-futex-atomic` | `UML_FUTEX_PROBE_BINARY` | futex contract in the [common kernel README](../kernel/common/README.md) |
| `guest-pauth-gadgets`, `guest-pauth-jit` (and their `-no-tbi` variants) | `UML_TEST_ARM64_PAUTH` | [disabled-address-key PAuth](../kernel/common/README.md), compat controls, and the PAC masks for each data TBI setting |
| `guest-gbm-dmabuf` | `UML_GBM_DMABUF_PROBE_BINARY` | virtio-gpu dma-buf contract |
| `guest-drm-vblank` | `UML_DRM_FLIP_PROBE_BINARY` | Virtio-GPU vblank pacing across idle gaps |
| `guest-aarch32-kernel` | built from `tests/integration/aarch32/` | kernel AArch32 task support (needs `python3`, `as`, `ld` in rootfs) |
| `apple-audio-playback`, `-interruption-shard*`, `-interruption-ios26-shard*`, `guest-virtio-sound-delay-host` | `UML_TEST_APPLE_AUDIO=ON` | real macOS output, iOS interruption/background/activity behavior (iOS 27 and iOS 26 Simulators), and guest stream delay |

Probe sources are built for the guest architecture (each header says how). The
real microphone is checked by hand because granting access is the user's act
([audio README](../darwin/device/audio/README.md)).

The iOS GPU lane runs the unmodified iOS device build on an Apple silicon Mac
(Designed for iPad). The iOS Simulator renders on CPU
([`graphics.md`](graphics.md#ios-simulator-software-renderer)) and suits UI
tests only, never conformance or performance. Package automation runtimes with
`package-ios-frameworks.sh --automation` before either CTS lane
([Kernarium](../Kernarium/README.md#automation-runs)).

A campaign is judged by its `summary.txt`, never by a console marker alone.
Only a baked device campaign excludes cases (`DEVICE_EXCLUSIONS` in
`run_vk_cts.py`, neither pass nor failure); Mac lanes run the released
selection unchanged. Per-frame or per-bind diagnostics report once so they do
not flood the shared device console.

## Integration prerequisites and workflows

Integration needs four local inputs: the accepted kernel bundle under
`.build/kernel/artifacts`, the accepted boot base archive under `.build/rootfs`
([boot ramdisk](../tools/rootfs/boot-ramdisk/README.md)), the verified
dependency prefix, and the unified `rootfs.erofs` image. It needs no kernel
checkout or compiler. Configuring the tree stops unless `UML_INTEGRATION_ROOTFS`
has the size `tools/rootfs/manifest.json` pins, so a derived image such as a
desktop set-up variant cannot run the guest rows;
`tools/rootfs/verify.py --image` authenticates an image by digest.

```sh
cmake --workflow --preset check-integration
```

`check-integration` configures, builds, runs tooling checks, and runs the fast
integration suite; `integration-full` runs the complete guest set.
`ctest -N -L integration` lists guest tests, and each runner, probe, or owning
README states what it checks. Fault-injection driver paths use the test-only
shim in `tests/support/vhost_user` or test-only preload libraries rather than
production switches. Guests reach no host listener
([user network](../darwin/README.md#user-network)).

The serial harness boots each guest through the launcher's per-run initramfs
and the [harness session](../tools/rootfs/boot-ramdisk/README.md#harness-session),
keeping the emulator in the harness's process group with a watchdog so signals
and timeouts always end the guest. An emulator that printed its stop line and
stays in `ps` state E for ten seconds, one still in that state after a stop
request, and any emulator that stays in it for ten seconds, with its parent or
without, is reported as its own error (`EmulatorExitStuck`) and sent no kill.
No runner that starts an emulator (the guest harness, the Android test
launcher, the GPU guest and CTS runners, `tools/boot_android.py`) starts one
while it lasts: a process in the kernel's exit holds what the next guest
needs, and the error asks for a restart of the host first. A stop asks the
launcher to settle the host's GPU work, which takes up to five seconds,
before the harness ends it by force. Single-program guest
checks run through
`tests/integration/support/run_guest_probe.py`. Override a kernel only as a
whole matching bundle via `UML_MAINLINE_618_KERNEL_ARTIFACT_DIR`; never
override individual files.

## Rootfs contract

`rootfs.erofs` is an immutable unified guest image mounted read-only beneath a
disposable OverlayFS layer (the Steam appliance owns a separate persistent GPT
data disk). Updates replace the whole authenticated image through
`tools/rootfs/provision.py`; there is no in-place maintenance workflow. Images
own accounts, credentials, login policy, gettys, desktop packages, and `/opt`
payloads; launchers must not invent replacement users or general login policy.
`tools/rootfs/starter` owns writable starter disks and boot base archives
([README](../tools/rootfs/starter/README.md)).

The [x86-64 smoke image](../tools/rootfs/x86_64-smoke/README.md) qualifies the
x86_64-userspace kernel slice (no registered CTests). Run its runners directly
(`tests/integration/x86_64/run_guest_x86_64_*.py`, `run_v4l2_*.py`,
`run_gpu_guest.py`) with `macos-x86_64` `uml-darwin` and an x86-64 EROFS image
such as the [x86-64 LTP rootfs](../tools/rootfs/ltp-x86_64/README.md). Pass
`--engine jit` and `UML_TEST_JIT_TIER=N` for the
[tiered engine](../darwin/cpu/x86_64/jit/README.md#tiered-execution) when
changes reach either engine. Full JIT dispatch coverage requires untiered
execution, since a tiered address space can exit before promotion. The
[Deckarium image producer](../tools/rootfs/steam-x86_64/README.md) owns the
gaming image and its release. The `rootfs-steam-x86-64-*` tooling tests cover
the release and the embedded-image check without booting a guest.

## Apple builds and Kernarium

```sh
cmake --preset ios-device && cmake --build --preset ios-device
cmake --preset ios-simulator && cmake --build --preset ios-simulator
scripts/build-xcframework.sh
```

Kernarium runtime presets target arm64 Linux, Android, and x86-64 userspace on
iOS device (`kernarium-ios-device*`) and Simulator (`kernarium-ios-simulator*`).
The x86-64 runtime presets require the `ios-x86` dependency prefix.
`Kernarium/scripts/package-ios-frameworks.sh --sdk device|simulator` packages
slices for Xcode: device slices from the commit, in full
([Kernarium](../Kernarium/README.md)), Simulator slices from the built Simulator
trees. Deckarium uses `--runtimes x86_64`. Pass `EXCLUDED_ARCHS=x86_64` for
generic Simulator destinations. KosmicKrisp is device-only and Lavapipe
Simulator-only (`Kernarium/scripts/embed-device-framework.sh`). Signing comes
from the ignored `GuestHost/Config/Signing.local.xcconfig`
([setup](../GuestHost/README.md#signing)); Simulator builds work unsigned
without it. Apple builds validate the accepted kernel bundle's ABI, page
profile, product family, and `6.18` series without building Linux or Android.

`Kernarium/scripts/run-ios-mac.sh` and `make-guest-bundle.py` (`--help`) launch
and assemble bundles on an Apple silicon Mac via `xcodebuild test` (which
strips `TEST_RUNNER_` prefixes when forwarding env vars). Never put DerivedData
for a Mac run under `/tmp`, `/var/tmp`, or `$TMPDIR` (Gatekeeper rejects it;
`scripts/check-run-location.py` enforces this) or on a removable volume (macOS
prompts for access and hangs the launch). Shared schemes disable coverage by
default (`-enableCodeCoverage YES` enables it).

Simulator runs set `KERNARIUM_AUDIO_OUTPUT=null` so playback does not sound on
the host Mac ([Kernarium](../Kernarium/README.md#automation-runs)); device and
Mac runs use real audio output. Changes to offered guest memory must be proven
at the largest offered size through `kernarium_runtime_loader_run` in Simulator
or on Mac, not via a CLI launcher.

Connected iOS device runs go through `tests/perf/run_ios_device_android.py` for
Andarium ([automation](../Andarium/README.md#automation)) and Kernarium's
runners for Linux (`tests/integration/support/ios_device.py`). Keep phone
haptics off (`ANDARIUM_HAPTICS=0`) unless testing haptics (`--haptics` leaves
the switch to the person). Runs requesting AOT (`--setting ANDARIUM_AOT=1` or
`DARWIN_UML_AOT=1`) fail unless every guest start's captured console reports
`Darwin AOT:` entered. Every device run requires at least five free JetsamEvent
and crash-report slots ([preflight](../tests/integration/support/ios_device_reports.py)
counts them and refuses a short store; `--leave-device-reports` runs anyway,
and only `--move-device-reports` archives and clears the reports outside
checkouts before starting). A tool that counts ends with exit status 10,
printed with the refusal, when a kind is short and nothing was moved, and the
iPad automation watch records it and stops instead of retrying. The Android
runner and the CTS device worker also ask the UI automation host for a system
alert right before they install and before every launch, a test guest's erase
included, and stop when one is up, naming only its kind. A question follows
another only when a wait, an install or a move of the report store separates
them. A host that cannot be asked is said, and the run goes on; a worker that
is ending gives its erase's question a few seconds and leaves the guest
unerased when none comes. The worker renews its lease before each device
command that question makes, through
`KERNARIUM_AUTOMATION_BEFORE_DEVICE_COMMAND`, which the automation script
reads for one-shot commands only (`build`, `start` and `watch` ignore it and
do not pass it on). `iproxy` and the report mover start only
for a device on this Mac's USB cable, which the mover's check reads again after
the reports are copied
([alert check](../tests/integration/support/ios_device_alert.py)). Android
recovery checks use a fresh disposable bundle with
`TEST_RUNNER_KERNARIUM_ANDROID_BOOT_MODE=recovery`; never run wipe checks
against an existing user bundle.

A device cabled to another Mac is reached through a device route: an
executable that `UML_IOS_DEVICE_ROUTE` names (the site's own, kept outside the
repository). Set, every devicectl call of the runners goes through it as
devicectl's own words and returns devicectl's own shapes
([`ios_device.py`](../tests/integration/support/ios_device.py)); unset, the
runners call devicectl as before. The device then reports the transport
`route`, so `iproxy`, the report mover (`--move-device-reports`) and the JIT
debugger refuse it. The summaries of the Android and Linux device runners carry
`device_route` and name the wall-clock fields that include the route's own
latency (`seconds`, and the Android runner's `boot_seconds` and
`waited_for_active_seconds`); those rows are not comparable with unrouted rows.
Times the guest measures itself are unaffected.

`KernariumTests` runs on an iPad (reference, all pass), in the iOS Simulator
(`Kernarium/scripts/run-ios-simulator-tests.sh` for UI tests and for
`GuestRunEndTests`, which boot the KDE image it stages;
`HostVideoEncoderTests` skips), and as an iPad app on an Apple silicon Mac
(where `theKeyBarNeverCoversTheConsole`, `anUnfocusedConsoleKeepsEveryRow`,
`theKeyboardButtonFocusesTheViewOnScreen`, and `anEndedRunIsNeverStartedAgain`
can fail due to Mac windowing/accessibility hosting).

### Andarium

`guest-host-core` and `andarium-core` (unit, macOS, `swift test`) cover the
shared `GuestHost/Core` and `Andarium/AndariumCore` packages. Build and run the
hosted app tests (`AndariumTests`), UI tests (`AndariumUITests`), and preview
UI tests (`AndariumPreviewUITests`, scheme `AndariumPreview`) with Xcode:

```sh
xcodebuild test -project Andarium/Andarium.xcodeproj -scheme Andarium \
  -destination 'platform=iOS Simulator,id=<udid>' \
  -only-testing:AndariumTests \
  FEEDBACK_ADDRESS=feedback@example.com FOLLOW_X_HANDLE=example_handle \
  UPDATE_SOURCE_HOST=example.com UPDATE_SOURCE_PATH=/source.json
```

- Enable accessibility in the Simulator first (`xcrun simctl spawn <udid>
  defaults write com.apple.Accessibility ApplicationAccessibilityEnabled -bool
  true`; cleared on reboot and by a UI test run), or accessibility-tree suites
  fail.
- `AndariumTests` runs suites serially over one key window (`HostWindow.take()`);
  `AndariumUITests` requires `-parallel-testing-enabled NO`. The Test action
  pins English.
- A change's gate runs the suites that own the changed files; the whole app
  test matrix runs on `main`, before every archive and daily.
- The matrix runs `AndariumTests` on iOS 26 and iOS 27 Simulators and an iPhone
  Duo Simulator (plus `AndariumPreviewUITests` on iPhone Duo for fold layout;
  an external harness puts the Simulator in a pose and states it in
  `TEST_RUNNER_ANDARIUM_FOLD_POSE`, and the suite fails a statement the
  window contradicts; a Duo starts on its cover). `AndariumUITests`
  runs on iPad and iPhone Simulators; `NoGoogleNoticeUITests` boots a real
  Simulator guest and needs the packaged Simulator Android runtime and staged
  system image ([Build](../Andarium/README.md#build)).
- Simulator limitations: no VoiceOver speech, no camera (`simctl privacy`
  cannot grant/revoke), no magnetometer, no iPhone `UIDevice` rotation under
  portrait-only UI, and no Escape/Delete/Caps Lock/F13/lone Shift/Globe or raw
  pointer-lock mouse motion.
- Feature-gated suites: `ANDARIUM_BACKGROUND_MODES=off` (on by default),
  `ANDARIUM_EDGES_SEARCH=full`
  (`swift test -c release -Xswiftc -enable-testing`).
- `AndariumCoreTestSupport` links only into test targets and probes, never the
  production app. Each Swift test file's header documents its coverage and any
  opt-in switch (`ANDARIUM_*`, passed through `xcodebuild test` as
  `TEST_RUNNER_ANDARIUM_*`; such as `AdbOverVsockTests`,
  `RetinaMemoryTests`, `MotionOverVsockTests`, `EdgesGuestTests`,
  `CameraGuestTests`, `KeyboardMouseGuestTests`, `MediaBackgroundGuestTests`,
  `HousingTableDriftTests`). Helper APKs such as `AndariumStorageTests` are
  signed with the AOSP test key, never a release key.
- Tooling CTests (`ctest -N -L tooling`) cover privacy manifests, touch
  feedback, acknowledgements, local xcconfig ignores, the shared `GuestHost/UI`
  folder's membership in each application and preview target, Send
  feedback settings, the absence of any Bluetooth setting, the AltStore
  configuration (`andarium-altstore-configuration`), copy-mode document
  pickers, the iPad's number pads (`andarium-number-pad-keyboards`), the Metal
  shader cache's launch call in both applications
  (`andarium-metal-shader-cache-launch`), the start's uncaught-exception
  handler (`andarium-uncaught-exception-note`), Release archive checks
  (`andarium-release-archive`), and the iOS JIT debugger
  (`run_ios_device_android.py --engine jit` is the device JIT lane).

### UI automation on a device

Unattended device automation runs through the long-lived `KernariumAutomation`
UI-test host so a single device approval serves subsequent commands.
`Kernarium/scripts/ipad-automation.py --help` and its docstring own all
commands, `watch` semantics, failure statuses, and `launchd` setup. Keep all
automation code in test targets, disable screen video and attachments, store
result bundles under the state directory (not DerivedData), and place launchd
job files and logs on a volume with ownership enabled.

Hardware keyboard rows use [the Bluetooth keyboard driver](../Kernarium/scripts/bluetooth-keyboard.py)
with a reserved Linux BlueZ controller reached over an existing SSH control
connection. The driver sends complete HID key state independently of the
automation host's UI actions. Its `--proof` mode registers GATT services and
a short non-connectable advertisement without a device. Provision the helper
with root-owned copies of `bluetooth_keyboard_guard.py` (executable) and
`bluetooth_keyboard_trace.py` from `Kernarium/scripts/` under the root-owned
`/usr/local/libexec/kernarium-bluetooth-keyboard/` directory. The driver needs
non-interactive sudo for the installed guard's `serve` and `recover` commands.
The guard restores the controller and removes the row's bond, including after
transport loss. Its recovery record lives beside BlueZ state and is replayed
before a new row. An approved pairing row admits one inbound candidate and
can reconnect to its own saved bond while the row is open. iOS may list the
controller under another name than the advertised one and can show two entries
after one pairing. Forget every such entry on the device before the row ends:
the guard removes only the controller's bond, and a bond left on one side can
stop the next pairing. An optional HCI trace distinguishes local publication,
HCI transmission to the controller, and controller completion. Trace evidence
ends at the controller.
The protocol returns controller and registration status, report outcomes,
and LED state without exposing Bluetooth names or addresses. The
`kernarium-bluetooth-keyboard-report` tooling test exercises the encoder,
cleanup, and trace attribution without BlueZ.

### Ear checks by automation

[`tools/ear-checks`](../tools/ear-checks/README.md) judges the sound of a
device check from a recording, with a model that accepts audio. Its tooling
CTests (`ctest -R '^ear-checks-'`) use synthetic sound and stand-ins; a run
against a device or a model is opt-in.

### Edge gestures (device only)

The Simulator shows which edges a run defers (`AndariumPreview -screen
session`) but not what iPadOS does with the swipes. Check on an iPad, under a
lease with the automation host and a guest using 3-button navigation, whether
the host's synthesized edge swipes start system gestures and what iOS does for
each deferred edge. A run keeps the home indicator visible, which the bottom
edge's deferral needs.

### Window layout (device only)

Window layout follows iPadOS windowing, which only a device has. Whenever the
guest view's layout changes, check on an iPad in Full Screen Apps, Windowed
Apps and Stage Manager, switching Multitasking under the running application in
both directions: the view must move at once, resize the guest display
(`wm size`), keep touch coordinates mapped and show no lost GPU backend. In
each mode also turn the iPad through its four orientations in a session: the
interface and the guest's display follow, the last frame keeps its proportions
meanwhile, and a game that asks for one orientation is letterboxed in the
other. Restore Full Screen Apps before releasing the lease.

### Background lifecycle (device only)

Only a device revokes the GPU, freezes the process and reclaims it. Whenever
the lifecycle handlers, the GPU hold or the quiesce change, background the
application on an iPad for a KDE and an Android guest (about 20 s and two
minutes) and read its console (`xcrun devicectl device process launch
--console`). A Release build of Andarium discards standard output and error that
are pipes, so set one of its diagnostic variables for such a launch
([Andarium](../Andarium/README.md)). Each cycle must show the GPU requests held
and the guest's
`PM: suspend entry`, then on return the release, `PM: suspend exit`, the display
rendering, and no `virtio_gpu` response errors, Metal errors, RCU stalls or
watchdog lines; on a device it must also show guest RAM hibernated and
restored. A hold count of `0` means a request was still running after a second:
a finding, not a pass. Low-space pause adds a cycle: pause the guest (no
hibernation image in tmp, guest CPU time still), background and return, then
Resume. Use `--guest-hibernation=on` to exercise hibernation on a Mac; check
Picture in Picture (`KERNARIUM_BACKGROUND_MODE`) and post-termination restart
notices the same way, and remove any guest bundles or payloads copied to
Documents afterward.

### Guest statistics

`guest-statistics` (integration, GPU) boots a Linux guest with `--stats` and
checks CPU, frame, and memory counters against the guest's own; unit tests
cover each host source (`ctest -N -R 'statistics'`). For Android, run
`uml-darwin-android17 --stats=1000` under enforcing SELinux and verify memory
reporting with no `avc` denial.

### Deckarium

The Deckarium repository, checked out at the ignored `Deckarium/`, registers its
tests here when it is present. `deckarium-core` checks the JIT card and gamepad
layout in the Swift package.
`deckarium-localization` checks the String Catalogs' translations and the
project's language list.
`kernarium-image-boot` and `image-data-disk` check the runtime's image boot
request and its data disk. `rootfs-steam-data-disk-golden` checks the disk
fixtures against the image producer.

Deckarium (`Deckarium/docs/README.md#targets`) owns the hosted application tests
and the runtime-free Preview UI tests. Run each scheme's test action on a
Simulator dedicated to the run. The hosted scheme needs the packaged x86-64
runtime and graphics frameworks, and the Simulator's accessibility enabled as
for [Andarium](#andarium): its tests read SwiftUI's accessibility tree.

```sh
xcodebuild -project Deckarium/Deckarium.xcodeproj -scheme Deckarium \
    -destination 'platform=iOS Simulator,name=<device>' test
xcodebuild -project Deckarium/Deckarium.xcodeproj -scheme DeckariumPreview \
    -destination 'platform=iOS Simulator,name=<device>' test
```

## LTP

The full LTP campaign is opt-in and runs only on the gadget or JIT engines.
`tests/integration/ltp/verified-tests.tsv` and `disabled-tests.tsv` are the
exact manifests; a disabled case is an intentional product or kernel-policy
exclusion, and a kernel feature is never enabled solely to raise the count.
The runner boots the LTP root image of the release that
[`ltp-release.env`](../tools/rootfs/ltp-release.env) pins, built by the
[arm64](../tools/rootfs/ltp-arm64/README.md) or
[x86-64](../tools/rootfs/ltp-x86_64/README.md) producer and found in the image
store `.build/rootfs/ltp-<arch>` (`--rootfs` or the CMake variable
`UML_LTP_ROOTFS` chooses another image), checks that its `/opt/ltp` is that
release, and uses the kernel bundle's `modules.builtin` (the shipped kernels
have `CONFIG_MODULES=n`). A row's expectation names what its case must report:
`pass`, `pass-with-skip` (with `skipped=N`), `skip`, or an exemption the reason
explains. Case bounds are sized on the gadget engine and scaled for
`--engine jit`, which compiles every exec'd process from scratch
([cold code](../darwin/cpu/arm64/jit/README.md#cold-code)); the factor is
recorded in the results. `--guest-arch x86_64` runs the manifests on the x86-64
root image with the overrides in `tests/integration/ltp/x86_64/`, which exist
only where that userspace or the x86 ABI changes a case's outcome.
`python3 tests/integration/ltp/run_guest_ltp.py --help` lists the options.

A new LTP release or kernel is checked against the previous one with
`python3 tests/integration/ltp/compare_ltp_results.py --strict OLD NEW` on two
`--results-dir` outputs of the same architecture and engine. It refuses a
partial, stale or mismatched campaign (exit status 2), lists every case whose
outcome, counts or coverage changed, and with `--strict` exits 1 on a
regression, a lost case, or a count change for the worse.

## CPU instruction tests

Instruction semantics belong to the corpora, each owned by its README:
[A64](../tests/unit/arm64/corpus/README.md) (inventory in
[`a64-instruction-coverage.md`](a64-instruction-coverage.md), representative
cases rather than exhaustive variant proof),
[AArch32](../tests/unit/arm64/aarch32_corpus/README.md) and
[x86-64](../tests/unit/x86_64/corpus/README.md). Instructions no Apple host
runs (non-streaming SVE, SM3, SM4, LOR, RNDR) have observed results in the
[native oracle archives](../tests/unit/arm64/native_oracle/README.md). Engine behavior the corpus
cannot hold has focused tests whose headers say what they check
(`ctest -N -R '^arm64-'`); AArch32 JIT tests exist only on macOS. A guest
`SIGILL` is a correctness blocker in every suite.

- **Ahead-of-time code.** `arm64-aot-differential` and `arm64-aot-reporter`
  register with `UML_AOT_DIAGNOSTICS` and either `UML_AOT_TEST_FIXTURES` for
  the synthetic unit libraries or `UML_AOT_IMAGE` with `UML_AOT_FSCK_EROFS`
  for a release image.
  `arm64-aot-code-synchronize` checks IC IVAU fault and retry through the
  shared AOT entry loop on both engines in the image-free macOS unit build.
  `arm64-aot-illegal` runs the six I8MM forms of a stand-in rewritten library
  on both engines, on any host of that build, and checks the guest's illegal
  instruction and the hand-off of every other `SIGILL` to each disposition
  that was there (default, ignored, plain and information handlers, with
  `SA_RESTART`, masks and `errno`) for a trap of each class and for a sent
  signal; `arm64-aot-illegal-entries` injects the saved syndromes and stacks
  the handler must refuse, and runs the leased slots (many `CpuState`s, hand-over
  between threads, a full table, a frame left held by a jump);
  `arm64-aot-active-entries` checks the slot table itself (the nearest frame,
  a nested entry, the lease and its release);
  `arm64-aot-displaced-disposition` checks the record of the displaced
  disposition against a fake signal API, from readers on one cache line and on
  several;
  `arm64-aot-illegal-host` runs the product's runtime on the same words as
  they are, so that the host decides (handler only without FEAT_I8MM);
  `arm64-aot-native-sites` checks the native I8MM words the release's manifest
  lists, and that a literal of the same bits inside another instruction's
  expansion is not one; and `aot-guest-illegal` and `aot-guest-illegal-jit`
  run one of them in an Android guest, skipping on a host that has FEAT_I8MM.
  Opt-in `aot-guest-workloads` and
  `aot-guest-workloads-jit` (`tests/integration/aot/run_aot_guest.py`) compare
  an Android guest with `DARWIN_UML_AOT=0` vs `1` across covered library
  families, faults/patching, protobuf tombstones/debugger rows, multi-process
  sharing, and VP9 and AV1 software decode. The rows register for an image
  build or with an artifact and `UML_AOT_GUEST_RELEASE`. Execution
  evidence and exact page-mapping audits require a diagnostics build; product
  builds check `vmmap` text residency only, and packaging/unit audits
  (`arm64-aot-runtime-product`, `memory-product-carries-no-count-audit`,
  `arm64-jit-executor-product-carries-no-measurement`) keep diagnostics and
  measurement code out of product binaries. `--study-eviction` applies only to
  an unshipped study kernel.
- **A64 and AArch32 corpora.** `arm64-instruction-corpus` (plus
  `arm64-instruction-corpus-jit-v2` for dispatch ownership and
  `arm64-opcode-outcome-equivalence` for the opcode witnesses),
  `arm64-emitted-registers` (forbids host `x18`, which Darwin clears on
  interrupt), `arm64-instruction-corpus-invalid-encoding` (`-llvm` opt-in), the
  AArch32 corpus/decoder/semantics suites, and `guest-aarch32-engine-gadgets` /
  `-jit` gate instruction and engine contracts.
  `arm64-instruction-corpus-bc-cond` checks the generated BC.cond record.
- **Architecture archive freshness.** Configure with
  `-DUML_A64_ARCHITECTURE_ARCHIVE=<archive>` for
  `arm64-instruction-oracle-freshness` and `arm64-sme-encoding-table-freshness`,
  or `-DUML_A32_ARCHITECTURE_ARCHIVE=<archive>` for
  `arm64-a32-encoding-table-freshness` and `arm64-a32-corpus-plan-freshness`
  (all skip without the archive or pinned LLVM MC).
- **SME and host-native features.** Guest SME is on by default
  (`DARWIN_UML_GUEST_SME=0` turns it off); on an SME host (M4 Mac), run the
  SME and corpus suites both ways (`tools/arm64-tests/sme-sm0-scan.py` scans
  shipped binaries for SM=0 SVE words). Gadgets that execute instructions
  natively on host hardware (`FEAT_ECV`, `FEAT_I8MM`, `FEAT_BF16`, `FEAT_FHM`
  on an A15 iPad; `FEAT_AFP`, `FEAT_RPRES` on an A17 Pro or M4 Mac) must be
  checked by hand on hardware with those features (Kernarium `guest-hwcap-sanity`
  plus the touched corpus cases compared against macOS gadgets; JIT paths on M4
  or newer Mac).

## Android

Build-side contracts (`lineage24-*`, `android-partition-boot-selection`,
`android17-instance-rules`, `android17-macos-launcher-options`, `gnss-hal-*`,
`guest-android-disks`) run without an Android build
([storage](../android/lineage-24/README.md#static-disk-and-boot-contract),
[block device](../darwin/device/block/README.md)). Test-only launchers
(`uml-darwin-gnss-test`, `uml-darwin-android17-gnss-test`,
`uml-darwin-android17-edge-test`) never ship in products.

### Release candidate qualification

Qualify a release candidate on its image across every engine that runs Android
(Mac gadgets and JIT, iPad gadgets). A `SIGILL` anywhere is a blocker.

- **Boot.** `boot_completed` with 64-bit and 32-bit ABI lists, the secondary
  zygote started once a 32-bit package exists (none runs at a boot without one;
  `android-boot-home` installs one after the boot) and then running without
  restarts, SELinux enforcing with no 32-bit denials, and no package compiled on
  first boot.
- **Applications.** 32-bit (`armeabi`-only, `armeabi-v7a`-only, dual-ABI with
  `--abi armeabi-v7a`) and Java-only apps select the expected ABI, draw via
  GLES/Vulkan, and leave no tombstone; a deliberate `SIGSEGV` produces a
  symbolized `crash_dump32` tombstone. Legacy `armeabi` smoke uses three
  unmodified F-Droid builds (Simon Tatham's Puzzles 9561.1, Gears ES2 7, Gloomy
  Dungeons 2013.03.07.0416) on a physical iPad (`--bypass-low-target-sdk-block`,
  no `--abi`).
- **WebView renderer.** A 32-bit and a 64-bit application's WebView renderer
  live on after the browser purges its discardable memory
  (`android-webview-renderer`, opt-in through
  `UML_ANDROID_WEBVIEW_RENDERER_RELEASE`). The renderer of a 32-bit application
  is a 32-bit process, a child of the 32-bit WebView zygote under the 32-bit
  zygote; a release that starts it as a 64-bit process fails the test, and so
  does one that starts no out-of-process renderer.
- **CTS.** An Andarium release is cut only after the
  [Android CTS campaign](#android-cts-campaign) passed on the Android release it
  embeds.
- **Alignment.** Engine probe from `/data/local/tmp` on both engines raises
  `SIGBUS` on misaligned `LDM`, `STM`, `LDRD`, `STRD`, and `VLDM`.
- **Cost and storage.** ABBA cold/warm boot time, `MemAvailable`, zygote
  `dumpsys meminfo`, and image sizes; partition hashes match layout, blank data
  disk formats on boot, recovery "wipe data" resets `userdata`, upgrades retain
  data, and downgrades on a newer instance are refused.
- **Hardware video (`--video`).** Five `c2.v4l2.*` codecs in `MediaCodecList`
  with no SELinux/seccomp denials, media CTS encoder/decoder classes pass on
  both ABIs through hardware codecs without regressing `c2.android.*` (run
  decoder performance classes on a quiet host).
- **Hardware keyboard and mouse (`--hardware-input`).** `android-keymouse`,
  `CtsInputTestCases`, `CtsHardwareTestCases`, `CtsViewTestCases`, and
  `CtsInputMethodTestCases` pass with default devices and with a connected
  client ([Keyboard and mouse](../android/lineage-24/README.md#keyboard-and-mouse)).
- **Cameras (`--camera=synthetic`, `androidboot.product.vendor.sku`).**
  `android-camera`, `android-camera-restart`, `android-camera-video-lost`,
  `VtsAidlHalCameraProvider_TargetTest`, and the CTS campaign's camera modules
  on a test device (`CtsCameraTestCases` with a RAW rerun over saved
  calibration; the blocked `CtsSensorPrivacyTestCases` session runs without
  side keys, or the hardware toggle fails reminder tests by design). Verify no
  `hal_camera_default` denials, non-vacuous `p0030` symbol check on built
  `libgooglecamerahwl_impl.so`, and lens buttons without zoom controls
  ([Camera](../android/lineage-24/README.md#camera)).

### Android CTS campaign

`tests/integration/android/run_android_cts_campaign.py` (`--help`) runs it; the
opt-in `android-cts-campaign` test runs its Mac modules.
`tests/integration/android/cts/modules.tsv` lists the modules in run order, with
the suite package they are for and where each runs: general modules on Macs,
modules that need hardware a Mac guest does not have (the camera modules) on a
test device. A release is qualified with every row of the list except the
`unverified` ones, which have never run to a verdict.

- The release boots with its ahead-of-time component, as a product runs it.
- One process holds a campaign folder at a time. Every launch of tradefed is
  recorded before it starts and has a log and results folder of its own: a
  resume first counts the failures and guest `SIGILL` of a launch that was cut
  off, and stops while its tradefed still runs. A report counts only when it
  lies in its launch's results folder and records the job's own command line. A
  report that does not, cannot be read or is missing makes the attempt a
  tooling error; a guest `SIGILL` in any of them is recorded. A folder of an
  older evidence version is neither resumed nor merged.
- A failure in a module its job was not run for is listed and keeps the
  campaign INCOMPLETE until someone has looked at it.
- A module runs only in its place. `--place device:camera` runs the device rows
  on one connected test device, a fresh test guest at a time on the installed
  Andarium build, under the device lease and at thermal state nominal, which
  after a guest ended it must have read for at least ten minutes without a break
  (a run may raise that hold, never lower it), and again reads nominal as the
  launch is prepared, or holds again; a guest serves a bounded time and
  the rest of its row continues in a new one. The run needs a lease command and
  a thermal command, and gives the device nothing more once the lease is lost.
  The guest's adb reaches the device through iproxy over USB, or, for a device
  that is not on this Mac's USB, through the program `--device-relay` names (run
  as `PROGRAM DEVICE PORT`, listening on that loopback port itself; the USB-cable
  refusal is iproxy's and is not made for it). A test guest starts in English
  (`--device-language` names another), because the product starts a fresh guest
  in the application's first language and the suite's UI selectors are English
  text.
  A Mac folder and a device folder merge into the release verdict. A row the
  device cannot take (lease, locked, too warm, a system alert, a camera that is
  not shared, a report store without free slots) is
  reported NOT RUN with the reason, and the release is INCOMPLETE, as it is while
  a test guest is left on the device; when the device refused its erase the
  report says why, and the worker runs no later row. The device report options and the
  report-slot exit status are those of the other device runners.
- Before each camera job the device worker measures what every lens sees and
  keeps only the numbers. A dark or covered lens, or a main lens without a
  picture, at the first look ends the run before any camera test
  (`--allow-dark-scene` starts anyway), and the report names a later one.
- A failure that `cts/known-failures.tsv` does not excuse runs alone twice; if it
  fails both times, the campaign fails. A failure any attempt saw is one,
  whatever a retry showed. A guest `SIGILL` fails the campaign at once.
- Only the tracked list excuses a failure, and no tool writes it: adding an entry
  is an explicit decision, committed with its reason. An entry whose test passes
  is reported for removal.
- A campaign passes only when every module of the release set, and every single
  test a row names, has results.

### Opt-in Android guest suites

Opt-in `android-*` integration suites register when their
`UML_ANDROID_<NAME>_RELEASE` cache variable (and any required probe APK from
`tests/integration/android/*/README.md`) is set and the Android macOS launcher
is built (`UML_BUILD_ANDROID17_CLI=ON` with `UML_KERNEL_PRODUCT=android-17`, as
the Linux kernel cannot boot Android's init). `tests/integration/android/CMakeLists.txt`
owns all cache variables, `ctest -N -L android` lists the suites, and each
`run_android_*.py` docstring and `--help` owns its checks and options (and
matching `android17-*` tooling tests run without a guest; the Java ones need the
[host JDK](../dependencies/README.md#host-prerequisites), and
`run_android_orientation.py` needs a JDK's `keytool` and `jarsigner`). The two
mutation tests `android17-icon-renderer` and `android17-app-shortcuts-command`
run as CTest shards named `<test>-shard<N>` (`--shard INDEX/COUNT`; `--list`
prints a shard's cases and runs nothing), and `android17-mutation-shards` holds
that the registered shards together run every case once.

The `macos-android17` preset with `UML_BUILD_INTEGRATION_TESTS=ON` registers
the Android suites without the Linux launcher or its rootfs.

- The macOS launcher keeps ADB authorization off; runtime ADB key authorization
  is tested by `AndariumTests/AdbOverVsockTests`.
- User builds provide no root shell (debuggable/root-only modes skip or require
  a userdebug build); `--proof-image` boots unsigned schema-0 proof images on a
  fresh instance.
- Every first-party script reaching a guest over adb uses the shared adb
  server, targets `-s 127.0.0.1:<port>`, and disconnects only its own serial on
  exit (`android-adb-debugging`'s stranger-key step is the sole private server;
  `repository-adb-shared-server` enforces this). Default forward ports use
  `GUEST_SLOT_PORT_BASE` inside a slot and a fixed port outside one.

## x86 instruction conformance

The x86 gadget engine's external campaign is the pinned FEX `x86-conformance`
suite (x86-64 and i386 modes); for the gadget engine FEX is a test input only.
The x86-64 JIT links FEXCore on macOS and in the iOS device x86-64 runtime.
Materialize each mode with `tools/fex-tests/build-asm-corpus.py` (generated
data stays outside the repository) and run it with `tools/fex-tests/run-asm-corpus.py`;
the JIT takes the same campaign through `uml_x86_64_fex_asm_jit_runner`. The
[campaign README](../tools/fex-tests/README.md) owns the exclusion policy.
Acceptance is every applicable case in both modes passing under that policy,
with no decoder or semantic failures. The macOS unit tree also holds the JIT to
`tests/unit/x86_64/jit_corpus_exclusions.tsv` and
`tier_switch_exclusions.tsv`, whose rows fail the test when they stop matching.
`ctest -N -L x86-64` lists the other x86-64 unit tests, whose headers say what
they check. The macOS `x86-64-jit-*` tests include variants for the prepared
executable-memory region. The `engine-kind-link-audit` and
`x86-64-jit-configure-scope` tooling tests enforce the JIT's build scope.
`ios-products-carry-no-fexcore` and `ios-products-carry-no-x86-engine` enforce
the corresponding binary boundaries for packaged runtimes and applications.
The `andarium-embedded-artifacts` shards also check Deckarium's archive gate for
the packaged x86-64 kernel. `deckarium-capture-timeline` and `deckarium-capture-build`
check the [session capture](../Deckarium/docs/README.md#session-capture)'s
reader and its compile-out; `packaged-products-carry-no-aot-diagnostics`
refuses, with no option, a product that holds any of the capture's names.

The CPUID unit tests check both engines against an independent baseline
snapshot. An isolated macOS unit build can select just the listed candidate
bits in x86 unit runners with `-DUML_X86_CPUID_TEST_PROFILE=vaes,vpclmulqdq`.
The installable emulator archive uses baseline
CPUID in the same build. Product and integration configurations reject
the option.

## Performance and external campaigns

Benchmarks, full LTP, external networking, KDE/VNC/WebGL desktop campaigns, GPU
conformance, SMP stress, official A64 semantics and connected-device runs are
opt-in; run them only when the change or question crosses that boundary.
Geekbench runs the image-local payload, or an attached payload image checked by
SHA-256, through the checked-in workload script with `--no-upload` and
`--iterations 1`. Manual performance tools are under
[`../tests/perf/README.md`](../tests/perf/README.md); record conclusions in
[`optimization-history.md`](optimization-history.md), not raw logs. A release's
qualification of speed and memory use is judged and bound to its commit by
[`qualify_judge.py`](../tests/perf/README.md#release-qualification). GPU
capabilities and unsupported Vulkan work are in [`graphics.md`](graphics.md).

The guest timer latency proof compares two Android launchers, each carrying a
kernel:
[`run_android_timer_latency.py`](../tests/integration/android/run_android_timer_latency.py)
boots them by turns in paired blocks, each guest rooted for the kernel's timer
trace events, and
[`timer_latency.py`](../tests/integration/android/timer_latency.py) judges how
long after its programmed deadline each timer expires. A comparison passes when
no required statistic of any timer in any planned cell grows by more than 1 ms,
and is inconclusive rather than passed where the evidence is short. A pass does
not establish when a woken program runs again, that the guest's clock is right,
or how an unrooted boot behaves. Its rows of record need an otherwise idle
host.

## Graphics conformance campaigns

Guest CTS qualification is opt-in, receipt-bound and separate from the
`check-gpu` workflows, which never launch a guest or make a Vulkan support
claim. Every campaign guest is JIT with four vCPUs and 4 GiB. Two rules bound
what any graphics run may claim:

- A version or capability rises only when natural capset discovery and a
  functional test agree. `MESA_GL_VERSION_OVERRIDE`,
  `MESA_GLES_VERSION_OVERRIDE`, forced Virgl capability bits and
  extension-string injection are never evidence.
- A run must exercise the real Virtio-GPU/Virgl path; an app-owned
  framebuffer, a Chromium-specific preload or any other substitute for the
  guest's driver stack invalidates the result for capability purposes.

`tests/integration/gpu/run_vk_cts.py` runs Vulkan, `run_vk_gl_cts.py` OpenGL
and OpenGL ES, and `run_graphics_cts_campaign.py` coordinates both (`--help`
owns options; `--verify-only` reparses evidence without a guest). Runs bind to
`tests/integration/gpu/vulkan_cts_receipt.json` (or the combined OpenGL image
receipt and EGL config inventory from the same emulator, image, and KosmicKrisp
provider). Window-system cases render on real surfaces (native Xorg with
Virgl-backed glamor; KWin nested on Xorg for Wayland); Xwayland and Xvfb are
rejected.

A shard passes only when the guest ran the exact enumerated selection once in
order, delivered its full QPA, shut down Virtio-GPU cleanly, and produced only
oracle-accepted statuses (`NotSupported`, warning, and `Waiver` stay distinct
from `Pass`). A complete campaign is not an all-`Pass`, all-features, or
Khronos conformance claim. Budget concurrency from host physical footprint and
the `IOAccelerator (graphics)` row of `vmmap -summary`, not process RSS.

### OpenGL ES3 FBO state-query waiver

`tests/integration/gpu/vk_gl_cts_waivers.json` holds granted waivers (new ones
require the project owner's grant). The sole entry covers the fifteen
`dEQP-GL45-ES3.functional.state_query` cases asserting default-framebuffer
state in `es3-main` while rendering into a framework-owned FBO, scoped to
matching API, configuration name, and draw surface. Verification accepts
`Waiver` only for listed cases whose QPA session header names the granted list,
rejecting failures, unlisted waivers, or missing headers, and records
`unwaived_runner_success: false`. A waived result is not a pass and makes no
conformance claim.

### Framebuffer completeness compatibility warning

`KHR-GL46.direct_state_access.framebuffers_check_status` reports
`CompatibilityWarning` when an optional observation sees
`GL_FRAMEBUFFER_COMPLETE`; the runner counts that status as a success and
expects two such observations
([why](graphics.md#guest-capability-boundary)).

## Claiming completion

A passing structural audit does not prove generated-code shape, performance,
kernel boot or guest behavior, and a unit test does not prove an external
campaign. Report only checks actually run and name any input or campaign that
was unavailable. Do not normalize compiler metadata or require byte-identical
independent builds. For a measured A/B, record the revision and dirty state,
configuration, command, result and exit status.
