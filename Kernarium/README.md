# Kernarium

Kernarium is the iOS application that runs one Linux or Android guest on the
Darwin runtime. It targets iOS devices (also running on Apple silicon Macs in
Designed for iPad mode from macOS 27.0 via `LSMinimumSystemVersion`) and the
iOS Simulator, where the guest renders on the CPU, GL and Vulkan, for UI tests
([`graphics.md`](../docs/graphics.md#ios-simulator-software-renderer)). Build,
launch, and test entry points are in
[`testing.md`](../docs/testing.md#apple-builds-and-kernarium).
[Andarium](../Andarium/README.md) is the Android-only application.

`Kernarium/` owns the SwiftUI app (settings, guest selection, console,
microphone setting, background running and PiP); `Runtime/` builds one runtime
framework per kernel flavor; `KernariumTests/`, `KernariumUITests/`,
`KernariumAutomation/`, `AudioInterrupter/`, and `scripts/` hold tests,
automation hosts, and packaging tools. Shared hosting code (runtime loader,
display, input, microphone permission, shader-cache bounds) lives in
[`GuestHost/`](../GuestHost/README.md).

## Runtimes and runs

Kernarium embeds `6.18`-series 4 KiB-page runtime frameworks for Linux
(`KRuntime_6_18_4K`) and Android (`KRuntime_Android_6_18_4K`), linking none at
launch and loading exactly one for the process lifetime. A third,
`KRuntime_X86_64_6_18_4K` (guest flavour `KERNARIUM_RUNTIME_GUEST_LINUX_X86_64`,
runtime API 60), is the x86_64 kernel slice for an application that runs x86-64
userspace; Kernarium and Andarium do not embed it. It boots as the Linux runtime
does, from the x86_64 boot base and an image of x86-64 userspace, or by the
[image boot](#image-boot); it has the hardware keyboard, mouse and pointer; and
it executes the gadget engine and, on the device once a debugger has prepared
the executable-memory region, the x86-64 JIT. Its device slice alone carries
FEXCore, its Simulator slice only the numeric libraries the engine takes from
FEX, and no other framework carries FEXCore or the x86-64 engine
(`scripts/check-no-fexcore.py`, `scripts/check-no-x86-engine.py`).
`package-ios-frameworks.sh --runtimes x86_64` packages it. Framework names remain
stable across patch releases and kernel commits, and each carries its kernel
ELF in signed Mach-O `__TEXT`
([architecture](../docs/architecture.md#memory-and-executable-code)). Its
`Info.plist` records that kernel's full release (`KernariumKernelRelease`), from
the accepted bundle's manifest; applications name the kernel from it.
Packaging refuses a runtime that records another release than the kernel it
embeds, and `scripts/check-embedded-artifacts.py` holds the record to the
accepted bundle: a Release archive runs it for both runtimes (the "Check
embedded artifacts" build phase) and stops on a kernel that is not the
accepted one or is behind its patch series. Packaging bundles each runtime's
dSYM in its XCFramework (enriched with kernel ELF symbols by
`scripts/kernel-dsym-symbols.py`) and strips the framework binary with
`strip -S` so build-host debug-map paths do not ship while keeping the matching
UUID.

For a device, `scripts/package-ios-frameworks.sh` builds from the commit. It
resolves `HEAD` once, clones it into a folder of the run's own under `.build/`,
configures and builds the device runtimes there, publishes the frameworks and
removes the folder, so every device package is a full compile of its runtimes.
From the checkout it takes only the ignored inputs it links into that folder
(`.build/dependencies`, `.build/kernel`, `.build/android`, `.build/rootfs`),
never a build tree.
It refuses runtime inputs with uncommitted changes and names them;
`--ignore-uncommitted` packages the commit without them, into a package no
application build takes. The XCFrameworks replace the output folder as a whole,
so packaging refuses a folder that holds anything else, or that is or lies above
the checkout or the home folder.
`--configure-arg -DNAME=VALUE` configures the device runtimes with a value of
the developer's own, such as another kernel. Simulator slices come from the
checkout's incremental Simulator trees.

Each device slice records in `PackagedFrom.json` the executable's UUID and
platform, a digest of the content of the runtime inputs of that runtime's
family (`scripts/packaged_runtime.py` lists them: a runtime embeds its own
accepted kernel, and only the x86-64 runtime links FEX), the commit, digests
of the ignored inputs, the names given with `--configure-arg` and whether
`--ignore-uncommitted` was used, never a file name. Packaging publishes nothing
when the build changes a file of the commit, when the run is killed outright
(its folder then stays under `.build/`), or when the checkout is not a Git work
tree of its own. A device build of Andarium or Deckarium, an archive included,
runs
`scripts/check-packaged-runtime.py` on the frameworks it embeds (the "Check
packaged runtime" build phase). It fails on a framework whose executable is not
the one recorded, whose inputs now hold other content (a change, committed or
not, a deletion, a move or a rename counts; a file only touched, or a change
that was changed back, does not), or that has no record, and names the command
that packages again. It also fails on a runtime packaged with
`--ignore-uncommitted` or recorded in an older format, and an archive on one
packaged with `--configure-arg`. A build that is not an archive may otherwise go
on with
`PACKAGED_RUNTIME_OVERRIDE='<id> <why>'`. The failure prints the id, which
covers those frameworks, the current inputs and the findings, so a later change
needs a new one; the reason is required, the build log carries the finding, and
an archive never takes it, nor does any build for `--ignore-uncommitted` or an
unreadable record. The check does not prove that nobody replaced a
framework by hand with another file that keeps its executable's UUID, nor that
a dependency prefix is current beyond what packaging verified. Simulator and
test builds are not checked, and neither are Kernarium's own.

Kernarium executes one run per launch on the `uml-launcher` thread, leaving the
main thread to UIKit and MetalKit. Guest-initiated restarts reboot inside the
same run (`set_restart_callback` re-applies kernel settings such as page-cache
trimming and vCPU throttling); once the run returns, the app requires a
relaunch ([architecture](../docs/architecture.md#guest-lifecycle)). Launch
defaults live in `Kernarium/Kernarium/EmulatorConfiguration.swift`.

## Memory

Guest RAM bounds, defaults, and the fixed launch GPU budget are owned by
[`architecture.md`](../docs/architecture.md#memory-and-executable-code) and
[`graphics.md`](../docs/graphics.md#device-memory-budget). Settings query the
loaded runtime for the maximum and default RAM; `plan_gpu_budget` shows a
dismissible notice if the GPU budget falls below its floor, and only an
unadmitted guest RAM size (`kernarium_runtime_loader_guest_memory_admitted`)
refuses a launch. `KERNARIUM_GPU_BUDGET_*_MIB` and `KERNARIUM_GUEST_MEMORY_MIB`
override values for one measurement launch without persisting.

The runtime handles system memory pressure itself and also exposes
`set_memory_pressure_callback` to notify an application before each pressure
response; neither application currently registers a callback.

## Audio background and activity

The runtime API exposes background audio mode (`set_audio_background`),
paused-media state (`set_audio_media_paused`), how the output shares the audio
session (`set_audio_output_mix`), media cushion controls (`set_audio_cushion`,
`audio_cushion_command`), and audio activity notifications/queries
(`set_audio_activity_callback`, `get_audio_activity`, `get_audio_heard`).
Kernarium sets none of these and keeps its mixing session; the device contract
is in [`../darwin/device/audio/README.md`](../darwin/device/audio/README.md#background).

## Guest storage

A Linux guest boots an image from Documents, defaulting to the accepted KDE
desktop image `kde-20260929-r2.erofs`
([`tools/rootfs/desktop`](../tools/rootfs/desktop/README.md)) while keeping any
previously selected image. An Android guest is a `.kern` bundle in Documents
([Android README](../android/lineage-24/README.md#apple-consumers-and-guest-bundles))
holding the read-only system disk and persistent `guest/data.img` (created on
first launch and reopened thereafter; rebuilding the app or runtime must not
erase it). When copying a bundle to a device, target `Documents/<name>.kern`
explicitly—never copy into or replace `Documents` itself.

Launches do not compare kernel, runtime, or rootfs release identities; missing
or malformed inputs fail at their file/image boundary. The runtime creates or
grows the Android data disk to the requested capacity (never shrinking it) and
attaches exactly the system and data disks
([static disk contract](../android/lineage-24/README.md#static-disk-and-boot-contract)).

An Android run that cannot prepare its disks or its boot says why where a
person can act on it:
`KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_NO_SPACE` (the host has no room for
the data disk), `KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_UNUSABLE` (the data
disk cannot be used), `KERNARIUM_RUNTIME_RESULT_ANDROID_CAMERA_GPU_MEMORY`
(the live cameras would hold the whole GPU budget),
`KERNARIUM_RUNTIME_RESULT_ANDROID_ROOT_IMAGE` (root was asked for and the
release's root boot image cannot be booted) and
`KERNARIUM_RUNTIME_RESULT_SYSTEM_DAMAGED` (the release or the embedded kernel
is missing or damaged).

## Guest boot

A Linux run boots the embedded base ramdisk
([`tools/rootfs/boot-ramdisk`](../tools/rootfs/boot-ramdisk/README.md)) plus a
per-run `/init` and `/boot.env` segment written to the temp directory and
removed on exit. `/init` mounts the read-only rootfs on `ubd0` beneath a fresh
sparse ext4 overlay (`kernarium-overlay.ext4`) on `ubd1` and switches root into
`/sbin/init` (`graphical.target`).

A run on the x86-64 JIT keeps its translations across app starts when the boot
request states an absolute folder and a 32-byte key (runtime API 72,
`x86_translation_directory` and `x86_translation_key`). The application owns
both: it keeps the folder out of backups and the key in storage only it reads,
and deletes them with the data they came from. The files are a cache, and a
run that opens the folder marks it
([x86-64 JIT](../darwin/cpu/x86_64/jit/README.md#translated-code-store)).

The runtime edits no image and types nothing on the console: accounts, groups,
display-manager policy, and networking belong to the image (carried by KDE,
Phrog, and postmarketOS under
[`tools/rootfs/desktop`](../tools/rootfs/desktop/README.md); `rootfs.erofs`
uses its own defaults).

### Image boot

A request names exactly one of three shapes by the paths it fills in, and a
request of two, of none, or of a shape the loaded runtime does not boot fails
the run with a line that says which: the Linux shape above (`rootfs_path`,
`overlay_path`), the Android shape (`android_release_path`,
`android_data_disk_path`), and the image shape (`image_path`, `image_init`,
`data_disk_path`, `data_gib`, `seed_path`, `data_layout`), which either Linux
runtime boots. An image boot is for an image that brings its own init and its
own persistent storage: the guest has no boot ramdisk and no overlay of the
runtime's, its kernel mounts the EROFS image read-only as the root and runs
`image_init`, and it has exactly three block devices in order: the image
(`ubda`), the data disk (`ubdb`) and an optional read-only seed image (`ubdc`).
The runtime passes no policy argument; what the image does at boot is its own.

The runtime creates a data disk that is absent as a sparse GPT of `data_gib`
GiB, grows one that exists when `data_gib` is larger, keeps it when it is not,
and never shrinks or formats one. A data disk supports one runtime process,
and iOS-family hosts do not detect a second. The application passes the image's
`data_layout` from its release policy (runtime API 64, default 2). The runtime
checks the disk's GPT layout number before any writes. An image boot reports
`KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_NO_SPACE` when the host lacks
space to prepare the disk, `KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_LAYOUT_MISMATCH`
when its layout differs from the image's, and
`KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_UNUSABLE` for other preparation refusals
([block devices](../darwin/device/block/README.md#sparse-gpt-disks-and-the-image-data-disk)
own the layout). Growing the filesystem, formatting and seeding it are the
image's own init's. The application owns where the files are, which capacity to
ask for and the notice to show when a start fails; the image, the seed and the
data disk are different files, and none is the session record. A clean image
power-off releases the guest so the application can start it again.

An application can set a memory planning limit before JIT preparation and
boot. The runtime uses it for the execution-engine caches and GPU budget.
Memory diagnostics still report the system's limit.

## Automation runs

Release runtimes accept no host payload and carry no test harness;
`scripts/package-ios-frameworks.sh` verifies release runtimes omit all
automation controls below. Test and benchmark lanes package one of two
automation variants instead:

- **Linux automation** (`kernarium-ios-device-automation`, packaged with
  `--automation`): enables `KERNARIUM_BOOT_PAYLOAD` (a plain filename in
  Documents, padded `newc` segment up to 64 MiB appended to the initrd,
  attaching the stdout artifact relay), `KERNARIUM_SYSTEMD_UNIT`, and
  `KERNARIUM_PAYLOAD_REMOVE=1` (deletes the payload after reading). Used by
  `tests/integration/support/kernarium.py`,
  [`testing.md`](../docs/testing.md#apple-builds-and-kernarium), and
  [`tests/perf/README.md`](../tests/perf/README.md).
- **Android automation** (`kernarium-ios-device-android-automation`, packaged
  with `--android-automation`): release runtimes always pass
  `androidboot.kernarium.adb_auth=1`. Only this variant reads
  `KERNARIUM_ANDROID_ADB_AUTH=0`, and only when `KERNARIUM_HOST_FORWARD` is
  unset or loopback-only (because disabling auth grants an unauthenticated
  shell; the user network gives the guest no path to host loopback,
  [`darwin/README.md`](../darwin/README.md#user-network)). Only this variant
  also reads `KERNARIUM_LOCAL_DISCOVERY`, a comma-separated list of DNS
  service types for which the guest's local discovery is on.

Every Simulator runtime (and never a device runtime, enforced by packaging and
Andarium's archive check) reads `KERNARIUM_AUDIO_OUTPUT=null|host` so Simulator
test runs stay silent (`scripts/run-ios-simulator-tests.sh` and Xcode test
schemes set `null`).

To time first shader compiles, build Kernarium or Andarium with
`SWIFT_ACTIVE_COMPILATION_CONDITIONS='$(inherited) COLD_METAL_CACHE'` and set
`KERNARIUM_COLD_METAL_CACHE=1` for the launch, which then removes the
application's [Metal shader cache](../docs/graphics.md#metal-shader-cache),
whatever its size. Debug builds read the setting too; release builds do not
carry it.

`prepare_graphics_programs` of the runtime API takes a release's recording of
the graphics programs Android draws and that release's id, and prepares them on
a background thread while the application is in front; a run does not wait for
it
([`darwin/device/gpu/README.md`](../darwin/device/gpu/README.md#prepared-graphics-programs)).

The runtime alone owns Android launcher kernel arguments (release command-line
files may not set them): ADB channel/key (`android_adb_public_key`; vsock-only
when `KERNARIUM_HOST_FORWARD` is unset), host time zone (`android_time_zone`;
[Andarium](../Andarium/README.md#runtime) sends the system zone), host feature
bits (`android_host_features`, mapped by `KernariumHostFeatures.hpp`),
per-installation identity
([`darwin/device/block/README.md#installation-identity`](../darwin/device/block/README.md#installation-identity)),
AOT disable (`android_aot_disabled`), root/safe-mode boot selection
([`darwin/device/block/README.md#boot-selection`](../darwin/device/block/README.md#boot-selection),
[Android](../android/lineage-24/README.md#root-files)), display edges
(`android_display_edges` / `set_android_display_edges`, validated via
`uml::android::checkDisplayEdges`, invalid values dropped with a log line), and
the language a new Android's Setup Wizard starts in (`android_language`, API 68,
validated via `uml::android::validLanguageTag`, an invalid tag dropped with a
log line; [Android](../android/lineage-24/README.md#language) owns what the
guest does with it). The `androidboot.kernarium.wide_colour=` argument is the
host-feature table's alone and the colour test launcher's, and is reserved
too, so no command-line file turns wide colour on.
See `Kernarium/Runtime/KernariumRuntime.h` for request fields and defaults;
Kernarium sends none of the Andarium-only options.

## Devices and display

Kernarium attaches:

- absolute touchscreen (0–32767 mapped to the guest's visible rectangle) and
  side-key evdev keyboard (Linux key codes 1–127 plus Back/Home);
- on iPads (not the iPad app on a Mac or a Vision Pro), a stylus fed by the
  Apple Pencil (`send_stylus`, runtime API 58;
  [`darwin/device/input`](../darwin/device/input/README.md#stylus)), for
  Android and Linux guests alike;
- Virtio-Sound playback and capture (silent unless Microphone is enabled);
- Android-only Virtio battery reflecting host battery;
- SLiRP networking from the verified iOS prefix, recording DNS/DHCP/TCP counts
  and app network notices (`set_network_notice`) in the session record;
- Android-only local discovery: `set_local_discovery` (runtime API 73;
  `kernarium_runtime_loader_set_local_discovery`) names the DNS service types
  by which the guest's apps find devices on the local network
  ([`darwin/README.md`](../darwin/README.md#user-network)); no list, the
  default, keeps the guest's multicast on the virtual link;
- Virtio vsock ([`darwin/device/vsock`](../darwin/device/vsock/README.md)) for
  host-initiated streams (`connect_vsock`);
- Android-only Virtio GNSS
  ([`darwin/device/gnss`](../darwin/device/gnss/README.md)); Linux runtimes
  answer `-ENODEV`;
- Android-only Virtio camera
  ([`darwin/device/camera`](../darwin/device/camera/README.md)), discovering
  cameras without permission, composing `androidboot.product.vendor.sku` per
  boot, reserving live host memory from the GPU pool (`plan_camera_reserve`),
  and exposing mode/state/rotation callbacks
  ([orientation](../darwin/device/camera/README.md#orientation));
  `KERNARIUM_CAMERA_SOURCE` selects synthetic, `host:back` (blocks front opens
  while keeping the layout), or no cameras for any other value;
- Pluggable hardware keyboard, mouse and pointer for the Android and the
  x86-64 Linux runtime
  ([`darwin/device/input`](../darwin/device/input/README.md)); the arm64 Linux
  runtime answers `-ENODEV` and Kernarium uses none of them;
- Virtio-GPU Metal framebuffer and `ttyS0` mirrored to a terminal view.

A hardware keyboard types into the guest from launch while the guest runs and
the framebuffer is in front, with no keyboard button pressed; Settings, the
serial console and a guest paused for space take the keys away
(`GuestKeyFocus`). The text path reaches the guest as the English letters,
digits and symbols `LinuxKeyboard` maps.

Point mode maps safe-area points at 160 DPI; Retina multiplies geometry and DPI
by `nativeScale`. Hosts short on hibernation space quiesce resident via
`quiesce_resident` ([architecture](../docs/architecture.md#hibernation)).
Host-cancelled touches call `cancel_touch` (turning the slot into a palm before
lift so no tap/click fires, verified by `guest-touch-cancel`); known limits:
X11 under Xwayland has no per-touch cancel, and Android Recovery ignores the
tool type ([`android/lineage-24/README.md`](../android/lineage-24/README.md)).

Shader cache policies are in
[`graphics.md`](../docs/graphics.md#metal-shader-cache). Kernarium supports
only a single scene (one guest per process) and follows window geometry,
tiling, Slide Over, Full Screen Apps, and rotation.

### Guest display capture

`capture_guest_frame` (runtime API 66; `kernarium_runtime_loader_capture_guest_frame`)
asks the guest's display for a PNG of its newest frame and answers through a
callback that runs once, on a runtime thread and never inside the call (it may
begin before the call has returned to its caller). The call only queues the
capture, so the main thread may make it. The geometry is `SCANOUT` (the frame
as the guest drew it) or `PRESENTED` (the picture the display view shows, at
its drawable's size); the PNG carries the frame's encoding, which the capture
also states. `bit_depth` is the depth of the file's codes: 8 is an 8-bit PNG,
10 is a 16-bit PNG whose samples are the codes scaled by 65535 / 1023 (a
reader finds a code again by `(1023 * v + 32767) / 65535`); only a `SCANOUT`
capture of a frame the display shows at ten bits is 10, and a `PRESENTED`
picture is always 8. A capture nothing completes ends as `FAILED` after
fifteen seconds, one made before the previous capture's file is written is
`BUSY`, and one made while the guest's GPU is held is `GPU_HELD`. Andarium's
Send feedback screenshot is this picture. The display's contract is in
[`darwin/device/gpu`](../darwin/device/gpu/README.md#capture).

### Display refresh rate

Guests default to a single 60 Hz display mode. With
`KERNARIUM_RUNTIME_ANDROID_HOST_HIGH_REFRESH`, the runtime decides once at boot
whether to grant 120 Hz (`NativeDisplay::grantedRefreshRate`): the boot screen
must support at least 100 Hz and the boot size's 120 Hz timing must fit the
EDID (`darwin/device/gpu/edid_timing.hpp`; native 12.9"/13" iPad Pro sizes do
not, and macOS/visionOS always refuse). When granted, Android receives a 120 Hz
mode and `androidboot.kernarium.high_refresh=1` (post-resize modes use 120 Hz
only if the new size fits); when refused, the run stays 60 Hz in every respect.
`display_refresh_hz` in runtime statistics reports the granted rate.

At 60 Hz (and on macOS), presents follow guest flushes directly. At 120 Hz, a
window-scene display link paces presents dynamically between 60 and 120 Hz
under screen/EDID/Low Power Mode ceilings and bounded drawable waits
(`darwin/device/gpu/present_pacer.hpp`). `CADisableMinimumFrameDurationOnPhone`
in `Info.plist` permits >60 Hz on iPhone. Guest behavior is in
[`android/lineage-24/README.md`](../android/lineage-24/README.md).

### Display wide colour

With `KERNARIUM_RUNTIME_ANDROID_HOST_WIDE_COLOUR` (API 69) the runtime decides
once at boot whether to grant wide colour (`NativeDisplay::grantedWideColour`):
the boot view's own screen must have a Display P3 gamut, and it is never the
iOS Simulator, macOS or an iPad app on a Mac or a Vision Pro. When granted, the
run's display states the P3 gamut and offers the 10-bit formats together
(`InProcessGpuOptions::wideColour`,
[`darwin/device/gpu`](../darwin/device/gpu/README.md#colour-description)), and
each Android boot receives `androidboot.kernarium.wide_colour=1`; a Recovery
boot never does (`hostfeatures::forBoot` takes the bit away like the
biometric one), so a run that starts in Recovery has wide colour once it goes
on to Android. When refused, the bit is dropped with a log line and the run's
display is the sRGB display it has always been, byte for byte. The decision is the run's: the glass shows Display
P3 frames on any screen (the system maps the gamut for one that cannot show
it), so a window that moves to a standard screen while Android runs keeps its
10-bit pictures and needs no restart.

### Microphone

The Microphone setting is off by default (guest records silence, no prompt).
Only turning it on prompts iOS (`MicrophoneSetting`) and notifies the runtime
(`set_microphone`, which never prompts). While enabled, camera video mode opens
the microphone in standby ahead of recording, and backgrounded guests keep
recording under the `audio` background mode
([`../darwin/device/audio/README.md`](../darwin/device/audio/README.md#microphone)).

## Lifecycle

Kernarium syncs the guest on focus loss, quiesces on background/termination,
and resumes on foregrounding
([architecture](../docs/architecture.md#guest-lifecycle), `GuestSettle`). The
termination edge quiesces the guest and then settles the host's GPU and video
work (`settle_for_termination`, runtime API 70, at most 1.5 s of the edge's
wait; the [exit drain](../darwin/device/gpu/README.md#leaving-the-process)). Keys
and game-controller buttons (`wake_for_input`) wake a self-suspended guest;
touches do not. Every host-initiated stop routes through
`EmulatorLauncher.stop()`, requesting a bounded guest sync off the main actor
before stopping (`GuestStopDelivery`, [GuestHost](../GuestHost/README.md)).

Because iOS revokes GPU access shortly after `didEnterBackground`, Kernarium
holds GPU requests (`GuestGPUHold`, ending any active Android camera video
first within the background edge deadline) before quiescing under a
`guest-sync` background task, releasing the hold on foregrounding. Guest
page-cache trimming stays off in foreground and trims once on quiesce. On
devices, quiesce hibernates guest RAM
([architecture](../docs/architecture.md#hibernation), overridable via
`KERNARIUM_GUEST_HIBERNATION=off|on`); a background-edge marker lets the next
launch report if iOS terminated the suspended app.

### Keeping a guest running in the background

Background mode is stored per guest rootfs name and defaults to `off`
(`BackgroundController` / `BackgroundPolicy.swift`). `pictureInPicture` keeps
the guest running while mirroring frames (`kernarium_runtime_loader_set_frame_sink`,
[`graphics.md`](../docs/graphics.md)) into an `AVSampleBufferDisplayLayer`
under the `audio` background mode and a mixing playback session. Running
background guests throttle vCPUs (`set_background_throttle`, or
`set_background_qos` for active audio) and enable periodic page-cache trimming
(`set_page_cache_trimming`).

### Low space on the device

Host storage accounting and thresholds live in
[GuestHostCore](../GuestHost/README.md) (`HostStorage`, excluding purgeable
space; full-volume disk I/O pauses in the kernel per
[kernel contract](../kernel/common/README.md#block-devices-and-filesystems)).
Launches require minimum free space (`StartSpace`), and `GuestSpacePause`
suspends a running guest resident (`quiesce_resident`) when free space drops
below the run floor, offering Resume (once space recovers) or Shut down
(synced stop; Kernarium has no clean power-off). While `spaceHeld`, lifecycle
edges hold the GPU and end PiP without waking the guest.
`KERNARIUM_SPACE_HARNESS=1` drives the flow via `free-space-mib` and
`space-answer` files in Documents (`SpaceHarness.swift`).

## Statistics

`read_statistics` and `read_guest_memory` (called off the main thread; returns
`-EAGAIN` rather than waking a sleeping guest) report CPU utilization,
presented frames, GPU memory budget/usage/refusals, and per-process graphics
allocations (`read_graphics_memory`, `guest_reclaims`,
[`docs/graphics.md`](../docs/graphics.md#device-memory-budget)), plus
`read_gpu_waiters` for processes waiting behind a closed GPU hold.
`KernariumStatistics.hpp` owns the rules (tested by `kernarium-statistics`).

## Simulator

Build a `kernarium-ios-simulator*` runtime preset, package with
`scripts/package-ios-frameworks.sh --sdk simulator`, and run UI tests via
Xcode or `scripts/run-ios-simulator-tests.sh`
([`docs/testing.md`](../docs/testing.md#apple-builds-and-kernarium)).

## Scripts

The iPad automation watch gives a pending runner relaunch time to report its
outcome and keeps the host if its heartbeat resumes. Its status reports the
automation host's thermal state, the latest replacement that started and its
outcome, and the watch's script revision. When a host ends, the watch records
its last heartbeat and available
runner diagnostics, including a Mac CoreDeviceService crash correlated with
a lost connection. The last heartbeat cannot show a thermal change at kill
time. After an approval failure, the watch waits for a manual start without
an idle-sleep assertion. A manual start reports success once the watch adopts
the host and sees its heartbeat advance. Status reports the time since the
last inferred human approval for that device.
Reload the watch with no manual start in flight.

The automation host looks which application is in front and then presses, and
a switch between the two sends that press to the other application: never put
anything into its `keys`, `type` or `key` that must not appear in another
application.

XCTest waits, before an event and after it, up to a minute each time, for the
application it is asked of to be idle, which one that draws or animates all the
time never is. The host therefore makes taps, drags and keys through the
system, at the same place on the screen. `type`, `launch`, `activate`,
`terminate` and an element that has to be scrolled into view still ask the
application: they are answered at their bound, `ping` is answered meanwhile,
and the commands behind them are not run until XCTest returns.
No alert or card is answered on the way to an event: the host replaces a private
XCTest getter for that, and sends nothing where the getter is missing.

Script options live in each script's `--help` or header. Three non-obvious
rules: `package-ios-frameworks.sh` overwrites one shared output directory, so
re-run the full set after `--runtimes android` before building Kernarium;
for a device it packages the preset's GPU prefix or the one
`KERNARIUM_DEVICE_GPU_PREFIX` names, for the Simulator the prefix its runtime
trees were configured with (`-DUML_APPLE_GPU_DEPENDENCY_PREFIX`), which
`KERNARIUM_SIMULATOR_GPU_PREFIX` may only repeat, and it fails on a runtime
whose build did not record that prefix as the one it linked (a configure alone
relinks nothing: build the tree again); and `audio-interrupter.py build` signs
using
[`GuestHost/Config/Signing.local.xcconfig`](../GuestHost/README.md#signing) or
`UML_DEVELOPMENT_TEAM`.
