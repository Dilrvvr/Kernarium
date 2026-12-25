# LineageOS 24 UML guest producer

This directory owns the standalone LineageOS 24 (Android 17, AOSP
`android-17.0.0_r1` plus LineageOS forks) guest producer for Darwin UML. Exact
source identity and product name live in
[`metadata/lineage.env`](metadata/lineage.env). The guest kernel is owned by
[`../../kernel/mainline-6.18`](../../kernel/mainline-6.18/README.md#android-product).

The producer runs locally on an x86_64 Linux builder with builder-local paths
only; transport, hosts, accounts, and credentials stay outside this repository.

## Producer boundary

`build/prepare-sources.sh` is the only producer command allowed to access the
network; patching, builds, verification, image assembly, and publication are
offline (`p0002` keeps `lunch` from calling `roomservice.py`).

The producer produces three outputs using scripts under `build/` (each script's
`--help` owns its interface): `lineage_andarium` target files (with kernel-less
`init_boot` and LineageOS recovery), one static GPT system disk, and a compact
rootfs release for Apple consumers. The `android-6.18` kernel artifact is an
input (`--kernel-artifact`), verified against the tracked mainline source and
shipped unchanged; updating the kernel never republishes the GPT or invalidates
a guest bundle.

## Source and patch ownership

- `metadata/`: pinned Repo manifest (`base-manifest.xml`), snapshot/product
  identity (`lineage.env`), Magisk pin (`magisk.env`), and accepted release/AOT
  descriptors.
- `patches/projects.tsv` and `patches/projects/`: generated per-project series
  (`pNNNN` routes), the only maintained modifications to upstream projects.
- `overlay/`: the `device/kernarium/andarium` product tree, synchronized as one
  verified unit.
- `third_party/`: pins for guest Mesa (`mesa-venus/`), Soong conversion
  (`meson2hermetic/`), and TalkBack/eSpeak NG/libsonic (`accessibility/`,
  materialized with `dependencies/patches/`).
- `tools/` and `support/`: regenerators, verifiers, release tools, and tracked
  disk/release/instance policies.

Every series uses [`scripts/patch_series.py`](../../scripts/patch_series.py)
and is identified by its final tree. Never edit generated patch files; amend
clean topic branches and run the matching regenerator under `tools/`. No host
test compiles the composer (`p0017`), so its hwc3 service is built for both
ABIs on the build host before a colour change merges.

## Android product

The product is `lineage_andarium` (brand Andarium, manufacturer Kernarium,
device `andarium`, lunch target `lineage_andarium-cp2a-user`), built on
Cuttlefish plus LineageOS's `common_full_tablet_wifionly` chain with absent
Cuttlefish hardware excluded in `overlay/lineage_andarium.mk`.
`Build.SOC_MANUFACTURER` and `SOC_MODEL` are `Kernarium` and `Virtual CPU`.

- **ABIs.** 64-bit system with 32-bit app ABI (`arm64-v8a`, `armeabi-v7a`,
  `armeabi` via `zygote64_32`); daemons, HALs, recovery, and ramdisks stay
  64-bit. The kernel runs 4 KiB pages for 4 KiB-aligned 32-bit libraries, and
  `p0036` keeps 32-bit `getdents` (ARM 141) in the app seccomp allowlist. A
  32-bit application's WebView renderer is a 32-bit process, started from a
  32-bit WebView zygote that the 32-bit zygote forks with the application's
  first renderer; the 64-bit WebView zygote starts at boot for 64-bit
  applications (`p0007`;
  [`android-webview-renderer`](../../docs/testing.md#release-candidate-qualification)
  holds both). The 32-bit zygote and the 32-bit WebView relro
  file start only when a package needs the 32-bit ABI: `system_server` asks init
  by property, waits without the zygote lock for a bounded time, preloads it
  before its first connection is published, and gives it the settings it missed
  (`p0007`, `p0037`). While the 32-bit zygote first starts, other app starts
  wait for it.
- **Compiler target.** The 64-bit native code and ART's compiler (boot image,
  preopted code, the on-device compiler and the JIT) target ARMv8.2-A with LSE
  atomics and the dot product, which the virtual CPU runs natively, and ask
  for no pointer authentication, branch targets, memory tagging, SVE or
  half-precision arithmetic (the engines run half precision natively only on
  hosts that have it, and the AOT rewriter steps out on it). The ARMv8.2-A
  target also admits LOR and DPB encodings, which the guest neither implements
  nor advertises; compilers do not emit them on their own. The board names the
  architecture variant, keeps CPU variant `cortex-a53` and names ART's feature
  list (`overlay/BoardConfig.mk`; a `build/make` topic of route `p0002` reads
  it); `build/build-aosp.sh` checks the list in the generated dexpreopt config
  before anything compiles, and the target-files verifier checks the vendor
  properties against the boot images' recorded features and the native code's
  atomics. The 32-bit side is unchanged.
- **Applications.** Stock LineageOS core apps (Settings, Trebuchet, Files,
  Package Installer, WebView, LatinIME, ThemePicker, Messaging, TalkBack,
  eSpeak NG, Aperture, Gallery, Music, Calendar, Calculator, PDF viewer,
  Backup); no browser, app store, install restriction, or Google apps/services
  (open-source components built from source and the pinned unmodified Magisk
  files under [Root files](#root-files) are admitted).
- **Signature spoofing.** No microG is shipped. LineageOS's restricted
  signature spoofing is enabled in `user` builds (`p0007`): only
  `com.google.android.gms` and `com.android.vending` signed with microG's key
  and carrying Google's certificate metadata present that certificate; no
  setting or API is exposed.
- **Settings.** Stock Settings minus pages for absent hardware (`p0009`):
  Connected devices, Bluetooth (pages and their search entries, developer
  option, pairing, hearing devices, media output), telephony, biometric, USB,
  hotspot, wireless display, and System update; the fingerprint page appears
  only with the host's sensor ([Fingerprint](#fingerprint)).
- **Hardware not advertised.** Telephony (beyond SMS reception), NFC, UWB,
  Thread, face and iris biometrics, secure element, USB, Bluetooth, and Trusty;
  haptics, the fingerprint sensor, and cameras appear only when the host enables
  them. SecureElement is kept
  non-persistent (route `p0024`), starting on demand for `SEService` clients.
- **Diagnostics.** A `user` image uses host console, UML mconsole, and tracefs
  rather than guest root; only work beyond those needs `userdebug`.

### Build variants

`LINEAGE24_BUILD_VARIANT` in `metadata/lineage.env` selects `user` (default,
the only signed/published/accepted variant: no `su`, no `adb root`,
`ro.debuggable=0`, enforcing SELinux, no test apps) or `userdebug` (debuggable,
AOSP test keys, never re-signed). Each variant uses its own output directory.

### First boot and provisioning

LineageOS Setup Wizard runs on first boot with four steps (Welcome, Language,
Date and time, Theme; Welcome and Theme for secondary users) and exits directly
to the home screen without LineageOS's closing page (`p0026`). Trade-in mode is
absent because DeviceDiagnostics is excluded. Harnesses provision fresh guests
over adb with [`tools/android_provision.py`](../../tools/android_provision.py).

The home screen is one empty page with Files and Settings on the dock (Launcher3
resource overlay); newly installed apps fill from page one (`p0010`).

### Accessibility

The image builds open-source `TalkBack` and `eSpeakNG` into `/product/app` from
the commits pinned in `third_party/accessibility/` and the series under
`dependencies/patches/` (verified in lockstep with `dependencies/manifest.tsv`
by `tools/verify-accessibility-source.py`). Nothing is enabled by default;
Andarium toggles TalkBack at the user's request. Neither app requests network
or Google Play services permissions (enforced by `verify-target-files.py`), and
TalkBack excludes Google Play services libraries (no image OCR).

Setup Wizard exposes language and region names, including visible qualifiers,
for speech in their own locale and then in the UI locale, with identical names
spoken once. The
[`android-locale-speech` proof test](../../tests/integration/android/locale_speech/)
reads the descriptions and their locale spans from the accessibility tree.

### Motion sensors

`overlay/sensors/` provides an AIDL multi-HAL motion sub-HAL exposing an
accelerometer and gyroscope (10 ms minimum period) over a single host-only
connection on vsock port 5556 (CID 2; wire in
`overlay/sensors/motion_protocol.hpp` and `MotionStream.swift`). Axes match the
virtual display with guest `CLOCK_BOOTTIME` timestamps
([scene policy](../../Andarium/README.md#devices)).

Optional launch flags:

- `androidboot.kernarium.orientation=1`: exposes `TYPE_DEVICE_ORIENTATION` so
  window rotation follows host orientation proposals under Android policy.
- `androidboot.kernarium.compass=1`: exposes `TYPE_MAGNETIC_FIELD` and declares
  `android.hardware.sensor.compass` (`p0007` `SystemConfig`), using the 20-byte
  `"ANC3"` control frame.

### Haptics

The vibrator exists only when the host passes
`androidboot.product.hardware.sku=haptics`, which selects ODM manifest
`overlay/vibrator/manifest_haptics.xml` and starts the vendor AIDL `IVibrator`
v4 HAL (`overlay/vibrator/`). It listens on vsock port 5557 (CID 2; wire in
`overlay/vibrator/haptics_protocol.hpp` and `HapticsProtocol.swift`, pinned by
golden frames in `tests/unit/andarium/fixtures`), supports amplitude control,
predefined effects, composition primitives, and fixed-duration completion
callbacks, and omits PWLE, frequency control, audio-coupled, always-on, and
vendor effects.

### Location

`/dev/gnss0` (Virtio GNSS, [stream contract](../../darwin/device/gnss/README.md))
backs vendor AIDL `IGnss/default` v7 (`overlay/gnss/`), declared on every
device with `android.hardware.location` and `android.hardware.location.gps`.
The HAL powers `/dev/gnss0` from `start()` to `stop()`, holds an autosuspend
wakelock during sessions, reports NMEA epoch fixes (never setting clock or time
zone, and downgrading host-approximate fixes to >= 2000 m uncertainty with no
altitude/speed/bearing), and answers unsupported hardware extensions
(satellites, raw measurements, ephemeris, geofencing, batching) with
`EX_UNSUPPORTED_OPERATION`. Non-blocking reporter-thread and queue mechanics
live in `overlay/gnss/*.hpp` (tested by `gnss-hal-*` unit tests).

### Thermal

`overlay/thermal/` replaces AOSP's example thermal HAL with vendor AIDL
`IThermal/default` exposing one `SKIN` sensor driven by the host
(`overlay/thermal/thermal_protocol.hpp` and `ThermalProtocol.swift`, golden
frames in `tests/unit/andarium/fixtures`), capped at `CRITICAL` (never
`EMERGENCY` or `SHUTDOWN`). `/vendor/etc/displayconfig/default.xml` (`p0007`)
caps display render rate to 60 Hz at `MODERATE` and 30 Hz from `SEVERE`
upwards without changing display mode (`tests/integration/android/run_android_thermal.py`).

### High-refresh display

For a 120 Hz host display, the launch passes
`androidboot.kernarium.high_refresh=1` and exposes a single 120 Hz EDID mode;
Android renders at the mode rate and steps down per content or thermal cap.

### Wide colour

`androidboot.kernarium.wide_colour=1` turns on the composer's colour policy
(`ro.vendor.hwc.drm.kernarium_colour`) and
`ro.surface_flinger.has_wide_color_display`. The composer then lists only the
colour modes and HDR types the connected screen can carry, keeps on a plane
only layers encoded as the screen's output is, and states each frame's colour
space and HDR metadata to the host. On a display whose primary plane lists
`ABGR2101010` (the host offers its 10-bit scanout formats only to the colour
test launcher and to a run that states wide colour), it also asks SurfaceFlinger for an `RGBA_1010102` client target
in the active mode's dataspace. Without the argument, colour handling is
stock. The colour test launcher passes it on its command line
(`--wide-colour-boot-arg`); the product launchers refuse that
(`tests/integration/android/run_android_colour_policy.py`), the application
runtime reserves it so a release command-line file cannot set it, and
`product-colour-lab-unreachable` checks the product trees. A product run gets
it from the host-feature table
([Kernarium](../../Kernarium/README.md#display-wide-colour)). An image whose
composer takes the argument and asks for the 10-bit client target sets
`ro.kernarium.wide_colour_boot=1` (system_ext), which the publisher records as
the manifest's boot option `wide_colour`: the application offers wide colour
only for a release that names it.

### Display edges

To keep system bars and apps clear of host notches, camera islands, rounded
corners, and home indicators, the host writes a shape request to global setting
`kernarium_display_edges` and reads status from `sys.kernarium.edges.state`
(images carrying the helper set `ro.kernarium.display_edges=1`, manifest flag
`display_edges`; vectors in `tests/unit/andarium/fixtures/edges-golden.txt`).

`KernariumEdges` (`overlay/edges/`, privileged `system_ext` app in domain
`kernarium_edges`, exempted from battery saver) validates requests against the
active display, applies them via fabricated `android` overlays (`edges_a` /
`edges_b`), verifies display geometry, rolls back and quarantines failures, and
rate-limits overlay churn (`EdgesEngine.java` and `EdgesJobService.java` own
retry, recovery-timer, state-file, and rate-limit mechanics; force-stopping the
app disables updates until the next boot). `p0007` makes `CutoutSpecification`
treat malformed cutout paths as no cutout instead of crashing `system_server`,
and syncs fabricated overlay files in `Idmap2Service` before enabling them.

For non-recovery boots, images with `ro.kernarium.display_edges_boot=1`
(manifest boot option `edges`) accept `androidboot.kernarium.edges=<value>`
(`1/<W>x<H>/<top>/<bottom>/<rt>/<rb>/<pad>`), applied in
`OverlayManagerService` (`p0007`) before the launcher starts with a crash-loop
guard (`/data/system/kernarium_edges_boot`, status in
`sys.kernarium.edges.boot`); `KernariumEdges` adopts the boot shape once
settled, and `p0010` updates Launcher3 taskbar insets when a cutout changes.
Launcher3 extends its swipe region by the cutout safe inset on the gesture edge,
and SystemUI's back gesture ends above the bottom one (`p0007`).
Tests: `android17-edges-helper` (`tests/tooling/android/test_edges_helper.py`)
and `tests/integration/android/run_android_edges.py`.

### Speech engine

`android.kernarium.speech` appears as **iOS voices** and is available during
Direct Boot. Its priority of −1 ranks below eSpeak NG, and the image leaves
engine selection to Android and the user. In Android user 0 it uses eligible
host voices through `kernarium_speech_relay` on vsock port 5564. Secondary
users and profiles use eSpeak NG locally. The image advertises the
protocol major through `ro.kernarium.speech` and the release manifest's
`android.speech`. The [wire fixture](../../tests/unit/andarium/fixtures/speech-golden-frames.txt)
pins the protocol. The engine's settings button in Android opens a read-only
page that describes it. Android's Text-to-speech settings page also asks the
engine for its voice data and for a sample text: the engine lists every
language eSpeak NG serves, those the host has offered, and the language the
page will ask about (the person's choice for the engine, else the system's)
where the engine serves it at all, so that the page enables Play before the host
has answered. It sends no sample of its own, so that the page plays Android's
sample for the language.

The engine falls back to eSpeak NG for unsupported languages, an unavailable
host, and unfinished speech. It sends eSpeak markup whole to the inner engine.
Deadlines use guest uptime, and the engine records counts without speech text.
The [speech proof test](../../tests/integration/android/speech/README.md)
checks the engine on an enforcing Android image.

### Game controllers

`kernarium_gamepad` (`overlay/gamepad/`) starts at boot on non-recovery boots,
listens on vsock port 5558 (CID 2; wire in `gamepad_protocol.hpp` and
`GamepadProtocol.swift`), and exposes up to eight host controllers as
`/dev/uhid` devices so kernel HID drivers and Android key layouts bind them.
All controller descriptors and report semantics stay on the host; reconnecting
recreates devices (`android-gamepad`,
[`tests/integration/android/gamepad`](../../tests/integration/android/gamepad/README.md)).

### Fingerprint

A fingerprint sensor exists only when the host passes
`androidboot.product.hardware.sku=biometric` (`haptics_biometric` on a device
that also has haptics). The SKU selects ODM manifest
`overlay/biometric/manifest_biometric.xml`, starts the vendor AIDL `IFingerprint`
v5 HAL (`overlay/biometric/`, user `system`), and makes `SystemConfig` (`p0007`)
read `permissions/kernarium_biometric/` (the `android.hardware.fingerprint`
feature, the component override that enables the fingerprint settings page, and
the overrides that turn off the Identity Check promotions). Any other SKU has no
sensor, process, port, KeyMint service, or fingerprint setting, and starts as
it does without this feature. A recovery boot is never passed it, by either
host (`kernarium::hostfeatures::forBoot`). A release whose image carries the HAL binary names
the `biometric` boot option in its manifest, which is how the host application
knows that the release has the sensor; Andarium offers Face ID in Android for
no other release.

The HAL stands in for hardware: one rear, strong sensor with ID 1, one template
per user, interaction detect supported. The host application approves each
enrolment and scan over vsock port 706 (the guest listens; the host, CID 2,
connects once per boot; wire in `biometric_wire.hpp` and link rules in
`host_protocol.hpp`, pinned by `tests/unit/andarium/fixtures/biometric-golden-frames.txt`;
decisions in `sensor_core.hpp`). Without a host link every enrolment and scan
fails at once and the PIN is unaffected. Each user's record (secure user id,
template id, authenticator id, pairing nonce and tag, failed scans, lockout) is
one file in `/data/vendor_de/<user>/fpdata`, replaced atomically. Five failed
scans lock the sensor for five minutes, again at ten and fifteen, and the twentieth
locks it until the password is entered. A scan that the host has not answered ends
after 60 seconds with error 3 (timeout). The sensor is declared as a rear sensor and
ignores the operation context, so a lock screen with the display off asks the host for
a scan without a touch: the host application shows its biometric request only after
a person's action.

The private service `kernarium.fingerprint.IFingerprintTokens` of the KeyMint
process (`p0005`; registered only for these SKUs) verifies the password token of an
enrolment or lockout reset and mints the token of a scan. The sensor and that
service answer the framework's uid alone; the target-files verifier checks the
service's label and that only the platform's reviewed domains find it or call the
binder of either process.

The framework (`p0007`) treats the HAL as hardware that can be slow or gone:
its lookups and the registration are bounded by a deadline, so a sensor that
does not answer never holds up the start, and a user's templates are reconciled
with the sensor's record before use and with the credential's secure user id
before enrolment. Identity Check is off for these SKUs, and the authenticator
ids of a work profile are those of the credential owner.

### Camera

Host cameras arrive on Virtio camera (ID 65533;
[`../../kernel/common/video/README.md`](../../kernel/common/video/README.md#camera-device-id-65533))
at `/dev/video10`+ and are served by the lazy Google emulated camera HAL
(`hardware/google/camera`, `p0030`; rules in `overlay/camera/hal/` tested by
`andarium-camera-*`), restarted via a `system_ext` init trigger whenever
`cameraserver` starts. Aperture (`p0031`, with static RRO in
`overlay/overlay/packages/apps/Aperture`) omits Google Lens and free zoom,
showing one button per host lens labelled by 35 mm-equivalent ratio, and ends
and saves an active recording on recoverable `ERROR_DEVICE`.

The host selects a closed camera feature/media-profile layout via
`androidboot.product.vendor.sku=<layout>`; [`tools/camera_layouts.py`](tools/camera_layouts.py)
is the single source of the layout matrix, fallback order, and generated files
under `overlay/camera/generated/` (no layout declares `camera.level.full`).
Blocked camera sessions assert `SW_CAMERA_LENS_COVER=1` on the side-key device
so Android holds the hardware privacy toggle without showing an unblock prompt
(`p0007` `SensorPrivacyService`). When the host ends video on backgrounding,
`camera_session.hpp` fails encoder sessions with `ERROR_REQUEST` +
`ERROR_DEVICE` and silently reopens non-encoder streams; `camera_plan.hpp`,
`camera_crop.hpp`, `camera_streams.hpp`, and `camera_exif.hpp` own synthesized
sizes, crop/zoom, idle stream shutdown, Exif, and RAW metadata.
`camera_controls.hpp` lights a torch or fires a single flash only under AE mode
OFF or ON (an auto-flash or always-flash mode decides the flash itself) and
reports a continuous focus mode as passive scanning or focused, never as an
active scan, and as locked (at once in video mode) only while its trigger holds
one; the torch is out when an open ends (the camera HAL's contract), and the quick
setting's torch stays on only while no application has the flash camera open.
After a focus trigger in auto or macro mode it reports a scan until the host has
rested after one, or has none to make, or a bound has passed, since the host says
it rests before it starts a scan; a continuous mode's trigger waits only for a
scan already under way, and continuous picture locks the lens after that scan, for
a lock stops it where it is. Either holds its locked state until a cancel or a
change of mode. A precapture sequence ends when the host's exposure is settled or
its readings stop changing, neither of them within 200 ms of a change that the
frames do not have yet, and at the first result half a second on at the latest,
since applications wait for it before they take a picture.
A request that changes a manual exposure holds its buffers, for at most a
second plus twice the exposure and never past a flush or a close (which ends the
request before any buffer is queued), until the host's frame records state that
exposure or, for a camera that clamps it, settle on one value (a camera the host
made black is not waited for); it writes the
exposure and the sensitivity before the mode (and the lock before the bias),
sets the frame rate first and rounded down (never faster than the exposure),
and has one record for its photo, Exif data and result (`camera_controls.hpp`,
`camera_request.hpp`). An application that never uses a manual exposure is never
held.
`camera_plan.hpp` lists no colour correction mode,
transform or gains, since the host has no colour matrix (AWB mode OFF stays
offered, so an application that looks for the gains key does not find manual
white balance although the mode is there). An
opened camera stamps all its frames on one boot-time sequence across
reconfigurations (`camera_clock.hpp`, `camera_session.hpp`): one offset that
follows a guest's sleep forward, and no stamp at or before the one before it; a
stream whose buffers the node cannot take as dma-bufs
copies its frames while the camera's other streams keep sharing theirs, and the
next configuration tries again. Smoke test:
`tests/integration/android/run_android_camera.py` (`android-camera`,
`android-camera-restart`).

### Text messages

The guest receives SMS from the host and sends none. From boot,
`kernarium_sms_listener` (`overlay/sms/listener/`) holds vsock port 5560
without accepting or reading it; when a host connection queues, it triggers
oneshot `kernarium_sms_wake` to start the non-exported, non-persistent system
app `KernariumSms` (`overlay/sms/`), which takes the listening socket over
`/dev/socket/kernarium_sms`, accepts only CID 2, and exits when idle.
Backoff, framing, deduplication, and SELinux isolation (`kernarium_sms*.te`,
enforced by `verify-target-files.py`) live in `overlay/sms/` and
`GuestSmsChannel.swift`/`GuestSms.swift`.

Payload version 2 includes a read-only sender-name capability query. A host
uses the legacy sender rules until the running service declares GSM 7-bit
names. Such names use the default alphabet and its extension table and fit
11 septets. The host keeps the legacy spelling on the wire for senders the
legacy rule accepts, including during a capability change. For other names
it composes Unicode accents, uses the legacy spelling if that rule then
accepts the name, preserves edge spaces otherwise, and refuses blank names.
Version 2 delivery and retry requests also work with earlier hosts.
The delivered PDU preserves the sender name in its originating address, and
Android applies its e-mail gateway rule to short senders as on a phone.
The `android17-sms-service` tooling test exercises this contract.

`KernariumSms` persists each host message ID in device-protected storage before
broadcasting SMS-DELIVER PDUs (`SMS_DELIVER` then `SMS_RECEIVED`), preventing
duplicate delivery on retry and answering uncertain when prior delivery cannot
be confirmed. The product ships Messaging and TelephonyProvider (`p0034` adds
`MANAGE_APP_OPS_MODES` without TeleService) and declares
`android.hardware.telephony.messaging` + `config_sms_capable`, without
`android.hardware.telephony`.

### Clipboard

The clipboard bridge starts when the boot argument
`androidboot.kernarium.clipboard=1` is present. Releases with the relay's
init service advertise the `clipboard` boot option. The framework monitor
(`p0007`) bridges literal text and HTML for the eligible foreground full
user and uses Android's clipboard propagation rules for profiles.

The relay (`overlay/clipboard/`) pairs system_server with host CID 2 on
vsock port 5562. The target-files verifier checks the startup condition,
socket labels and SELinux grants. Rooted guests are outside the protection.

The relay's optional `--peer-type` selects the peer's SELinux type at any MLS
level, `--peer-app` with that type accepts application UIDs from any Android
user, and `--hold-host` keeps the newest host connection while waiting for a
guest peer without a replacement deadline. The clipboard uses none of these
options.

### Networking

`eth0` is the host SLiRP management NIC (10.0.2.0/24; adb via host forward to
10.0.2.15, unmanaged by Android, installation-unique MAC and serial). At
`post-fs-data`, `kernarium_net_setup` (`overlay/tools/`) disables IPv6 on
`eth0`/`buried_eth0` (so no MAC-derived link-local address leaks) and stacks
`virt_wifi` `wlan0` with a derived MAC (`kernarium_wifi_mac.h`). Apps see Wi-Fi
only (open SSID `VirtWifi`, saved once by `kernarium_wifi_network.sh` and never
auto-disabled for no internet via `KernariumWifiOverlay`; no ethernet, SoftAP,
Wi-Fi Direct, Aware, RTT, or `wificond`).

`p0029` validates Wi-Fi once private DNS passes and probes asynchronously;
`p0033` surfaces failed probes as a warning without unvalidating or showing
sign-in notifications. `p0032` orders bypassable VPN UID rules ahead of default
network firewall rules.

### Audio, settings and lock screen defaults

The vendor audio policy exposes one built-in Virtio microphone
(`android.hardware.microphone`, carrying silence unless host capture is
enabled) and `android.software.midi` (virtual MIDI only). Playback uses a 5 ms
`SCHED_FIFO` primary fast-mixer output and a 2048-frame `deep_buffer` output
across Virtio sound's two playback substreams (`p0005`; `p0028` sets initial
AAudio callback capacity to two bursts and grows on underrun; timestamp and
real-time capture pacing details live in `p0005` and
[`../../darwin/device/audio/README.md`](../../darwin/device/audio/README.md)).
The primary playback PCM stays running when its ring empties.
Virtio battery reports host level and charging state (5% steps on iOS).
`ro.lockscreen.disable.default` disables the swipe lock screen on a fresh
`/data` for user 0 only.

### Keyboard and mouse

Host input exposes permanent Virtio-input identities (`1af4:0003` Hardware
Keyboard, `1af4:0004` Mouse, `1af4:0005` Pointer, hot-plugged on demand, plus
always-present `1af4:0002` side keys with a six-key layout, and `1af4:0006`
Stylus (an Apple Pencil on iPads, absent on other hosts); config in
`overlay/input/` and host contract in
[`../../darwin/device/input/README.md`](../../darwin/device/input/README.md)).
"Show on-screen keyboard" defaults to off (migrated once for older guests by
`kernarium_keyboard_default.sh`). `p0022` toggles mouse `LED_MISC` during
pointer capture so the host captures its pointer. Product init defines no
`bugreport` keychord (enforced by verifier).

### Debugging and adb

Developer options and USB debugging default to off; `ro.adb.secure` follows the
build variant (`p0001`). `adbd` listens on TCP 5555 and vsock 5555 and honors
three host-controlled launch properties (`p0011`):

- `ro.boot.kernarium.adb_auth`: `1` on iOS (automation runtime may disable on
  loopback, [`../../Kernarium/README.md`](../../Kernarium/README.md#automation-runs)),
  `0` on standalone macOS.
- `ro.boot.kernarium.adb_tcp=0`: disables TCP 5555 (vsock only, used by iOS
  Release).
- `ro.boot.kernarium.adb_key`: host-authorized adb public key, restricted to
  `kernarium_adb_key_prop` (readable by `adbd` and `dumpstate`, never apps).

Toggling user debugging restarts `adbd` rather than stopping it (`p0007`), and
while user debugging is off `adbd` accepts only the host key (`p0011`). `p0011`
also refuses `adb root` on `user` builds and refuses `adb reverse` targeting
vsock or inherited descriptors (`run_android_adb_debugging.py`).

### Old applications

An opt-in compatibility layer (`/system/lib/libkernarium_oldapp.so`,
`overlay/oldapp/`) supports legacy 32-bit Dalvik apps (target API < 14, non-system,
single-package UID) switched on via `persist.sys.kernarium.oldapp.<package>`
(`p0007` `ActivityThread.handleBindApplication`). It patches ART's JNI table to
expose Dalvik-layout `byte[]` shadow blocks to application native code (not
platform libraries) and redirects app native allocator imports to a heap below
2 GiB (with `free`/`realloc` wrappers across loaded libraries).

Implementation details and bounds live in `overlay/oldapp/` (`jni_shim.hpp`,
`jni_shim.cpp`, `oldapp_android.cpp`, `low_arena.hpp`). Known scope limits (why
the layer is opt-in per app): native methods returning a shadow block to Java,
`byte[]` parameters or `byte[][]` elements, raw reads of other objects,
non-PLT/packed/text-relocation allocator imports, `memalign`, and > 512 loaded
libraries (`run_android_oldapp.py`).

### Framework and CTS behaviour

Framework, policy, and CTS fixes live in `patches/projects/` and `overlay/`.
The product uses software KeyMint/gatekeeper, enforcing SELinux, no
`system_other`, and no modules/DLKMs. No remote key provisioning is configured
(no server registers a software KeyMint), so KeyMint signs attestations with
its own keys. Known non-defect CTS outcomes:

- LineageOS `restricted_networking_mode` stays on by default (CTS runs set 0).
- `HostsideVpnTests#testAutomaticOnOffKeepaliveModeClose`, `...NoClose`, and
  `#testDownloadWithDownloadManagerDisallowed` fail on LineageOS netd's
  split-tunnel VPN fallback behavior.
- Device-reboot CTS tests cannot pass when the emulator exits on reboot.
  `CtsWindowManagerHostTestCases` holds only such a test
  (`PersistsAcrossRebootsTest`), so its row is `unverified`.
- `NearbyDevicesPermissionTest` and `NearbyDevicesRenouncePermissionTest`
  (`CtsPermissionTestCases`) and `PermissionTest30WithBluetooth`
  (`CtsPermissionUiTestCases`) need a Bluetooth adapter, which the product
  does not have: their class setup fails and tradefed ends the module
  unfinished. The verified rows exclude them; the `bluetooth` rows of
  `cts/modules.tsv` (`unverified`) run them.
- `JobSchedulingTest#testAnr_*` and `SurfaceSyncGroupTests#testProcessCrash`
  assume `hw_timeout_multiplier < 5`.
- Upstream dEQP `deqp:testercore` exit-race abort and quiet-host requirement
  for EGL `get_frame_timestamps`.
- HEVC 4K60 decode and largest 32-bit encode performance points
  ([hardware video](#hardware-video-encoding-and-decoding)).
- `CtsLocationGnssTestCases` / `VtsHalGnssTargetTest` satellite, raw
  measurement, and navigation-message cases (absent from host position).
- Upstream DocumentsUI `CascadingMenuPopup` `IllegalStateException` at >= 720 dp.

### Boot, memory and time

- First boot compiles nothing (`tools/precompile-first-boot-apps.py`).
- Boot animation is disabled; RCU grace periods stay expedited until
  `sys.boot_completed`.
- Launchers set `androidboot.hw_timeout_multiplier` from vCPU count (3 at 6+,
  5 below, `darwin/device/block/android_boot.hpp`; vendor init defaults to 5)
  and replace the command line's fallback `androidboot.serialno=umlandroid17`
  with the installation serial ([`../../darwin/device/block/README.md`](../../darwin/device/block/README.md)).
- Compressed zram swap (half of RAM) enables at `sys.boot_completed`;
  PinnerService does not pin Launcher3; `kernarium_reclaim_boot_apps.sh`
  reclaims cached boot-helper processes after boot completes; `lmkd` reclaims
  cached GPU-memory holders on `/sys/class/drm/card0/gpu_memory_report`
  pressure (`p0027`, `ro.lmk.gpu_reclaim`).
- The guest uses the host wall clock (no NTP/network time origins, enforced by
  verifier), relies on kernel DRM vblank pacing (no
  `present_fence_not_reliable`), and requires Incremental FS in the kernel.

### Time zone

The host passes `androidboot.kernarium.timezone` (validated IANA name; omitted
by the standalone macOS launcher). At boot completion, `kernarium_time_zone.sh`
applies it via `cmd alarm set-timezone` only if the current zone matches the
last zone it applied (`persist.sys.kernarium.timezone_applied`), preserving
user-chosen zones.

### Language

A new guest's Setup Wizard starts in the language of the host's person. For a
guest that has not finished its first start, the host passes
`androidboot.kernarium.language`, the tag Android itself stores when a language
is chosen in the wizard (`ja`, `ar-EG`, `zh-Hans-CN`;
[`android_language.hpp`](../../darwin/device/block/android_language.hpp) owns
the form, and the standalone macOS launcher passes it only for
`--android-language`). Init runs `kernarium_language.sh` in `post-fs-data`,
after the persistent properties load and before the zygote starts, so the
framework reads the language as it starts: Android is in it, and the wizard's
first screen where the wizard has text in it, every language is still offered,
and nothing restarts. The script stores the tag as `persist.sys.locale` only
while it is of that form, the guest holds no language, and Android has never
run on its data (`/data/system/packages.xml`, its backup and its reserve copy
are all absent; the platform keeps no provisioned property, and a database that
cannot be read counts as present). A set-up, restored or updated guest, and one
whose wizard was left half way, keeps its language. Keyboard, spell checker and speech follow the stored
language as they follow a language chosen in the wizard, which additionally
writes `system_locales` and pins the keyboard's subtype.

The host passes only a language in which the framework is translated: one it
lacks is skipped for the next of the person's, never given another script.
[`GuestLanguageTable.swift`](../../Andarium/AndariumCore/Sources/AndariumCore/GuestLanguageTable.swift)
lists, for each such language and script, the regions of Android's language
list. A language the Setup Wizard has no text in still counts: its pages show
English and the rest of Android the language. A row without a script serves the
language's usual script only, so a tag whose region implies another (Kazakh in
China is Arabic) is skipped too, and the generator takes a region's resources
for such a row only where the list gives that region for it.
`tools/guest_language_table.py` generates the table from a release's
`framework-res.apk`, and
`verify-target-files.py` fails a release whose table differs. The hint has a
property type of its own, `kernarium_language_boot_prop`, that only the script
reads. The script logs what came of the tag and never the tag, and the verifier
requires the packaged script and init file to be the tracked ones.

### Old application switch

Per-package compatibility state lives in
`persist.sys.kernarium.oldapp.<package>` (restricted `kernarium_oldapp_prop`:
shell writes, apps read, other apps blocked by neverallow), bound to the
package installation so uninstall/reinstall clears it. `kernarium_oldapp`
(`overlay/oldapp_switch/`, Java `app_process` tool on `system_ext`, run as adb
shell without root) lists eligible apps (`OldAppEligibility`) and toggles state
(`OldAppCommand` and `--help` own arguments, fields, and statuses;
`run_android_oldapp_switch.py`). Kept compatible across releases: property
prefix/type, eligibility/persistence rules, and CLI contract.

### Launcher applications

`kernarium_apps` (`overlay/app_shortcuts/`, `system_ext` Java shell tool, no
permissions, read-only) and `KernariumIcons` (`overlay/app_icons/`, unprivileged
`system_ext` app rendering icons in an isolated service via
`content://com.kernarium.icons`, verified by `check_icons_app`) power Andarium's
Add to Home Screen.

Verbs: `digest`, `list`, `icons` (192x192 PNGs checked by `PngCheck.java`), and
`launch` (`cmd activity start-activity` on current launcher entries only).
Grammar, sanitization, timeouts, size bounds, and exit codes (0/1/2/64) live in
`overlay/app_shortcuts/` and `overlay/app_icons/` (`run_android_app_shortcuts.py`).
Kept compatible across releases: CLI verbs, framing, grammar, bounds, and
statuses (the tool-to-renderer IPC ships as one image unit).

### Media sessions

`kernarium_media` (`overlay/media_bridge/`, `system_ext` Java shell tool,
advertised by `ro.kernarium.media_bridge=1` / manifest `media_bridge`) bridges
Android's active media session and transport controls over stdin/stdout when
the host runs `kernarium_media serve 1` as adb shell (using shell's
`MEDIA_CONTENT_CONTROL`, no persistent service or wakelock).

Protocol frames, field/size/rate bounds, artwork scaling/deduplication, toggle
handling, and exit codes (0/1/2/64) are owned by `overlay/media_bridge/` and
`tests/unit/andarium/fixtures/media-bridge-golden-frames.txt`
(`run_android_media_bridge.py`). Kept compatible across releases: CLI, framing,
bounds, and exit statuses.

### Branding and diagnostics

Setup Wizard names the system Andarium via RRO; Settings, About, boot
animation, and build properties keep LineageOS names. LineageOS statistics
reporting is removed (`p0025`, `p0026`), enforced by the verifier.

## Graphics

Android builds both GLES (`lib*_kernarium`, Virgl gallium,
`ro.hardware.egl=kernarium`) and Vulkan (`vulkan.virtio`, Mesa Venus,
`ro.hardware.vulkan=virtio`) from this project's guest Mesa pin, with
`gralloc.minigbm` (`ro.hardware.gralloc=minigbm`) and
`VK_ANDROID_native_buffer` ([host requirements](../../docs/graphics.md#android-guest-requirements)).
Early-init sets `debug.mesa.vn.perf=no_async_mem_alloc` so host GPU budget
refusals return `VK_ERROR_OUT_OF_DEVICE_MEMORY` instead of aborting.

The boot command line is the sole writer of graphics HAL properties, OpenGL ES
version, and `androidboot.lcd_density` (verifier rejects vendor copies;
launchers always pass density). Touch uses fixed 0..32767 coordinates (10
contacts on iOS, single pointer on VNC).

`third_party/mesa-venus/` pins upstream Mesa, the guest Vulkan series
([`../../tools/rootfs/vulkan/`](../../tools/rootfs/vulkan/README.md)), and the
Android Soong port series; changing Venus protocol or Vulkan-Headers requires
regenerating codecs (`tools/generate-mesa-venus-port.py protocol`), verified by
`tools/verify-mesa-venus-source.py`. The verifier requires
`MESA_VENUS_UPSTREAM_RELEASE` to name the release of the `mesa` row in
`tools/rootfs/vulkan/sources.tsv`; `MESA_VENUS_GUEST_EPOCH` is a label for the
guest series pin (its tree) and is not compared.

The product declares OpenGL ES 3.2 (`androidboot.opengles.version=196610`),
`android.hardware.opengles.aep`, and pinned `opengles.deqp.level` 132776705
(verified against Android 17 CTS on both ABIs). It declares Vulkan 1.4 (`level`
1, `compute` 0) with no `vulkan.deqp.level` until Vulkan dEQP must-pass lists
pass (enforced by verifier). Known limit: `vkMapMemory` on host-visible
hardware buffers fails with `VK_ERROR_MEMORY_MAP_FAILED` because gralloc uses a
classic 3D resource; `VK_KHR_external_memory_fd` and
`VK_EXT_external_memory_dma_buf` map and share blobs normally (checked by
`kernarium_vk_*` / `kernarium_ahb_*` tools in `overlay/tools/`).

`gralloc.minigbm` backs a GPU-only `R8G8B8_UNORM` hardware buffer (texture,
render target or overlay usage) with the four-byte X format, since the host has
no 24-bit pixel format, and keeps one that only the CPU touches as three bytes a
pixel, up to a third of the host's largest texture wide. It reports a 24-bit
buffer that the CPU shares with the GPU, a camera or a video codec, and one for
front rendering, as unsupported (`kernarium_ahb_rgb888`). The guest Vulkan driver refuses a 24-bit
hardware buffer, since the renderer has no 24-bit image: its image-format query
and its hardware-buffer format properties say so. The
platform's Vulkan loader asks it that way before it lists a 24-bit surface
format, and lists none to an instance that has no such query. Nor does it give a
Vulkan 1.0 instance without `VK_KHR_get_physical_device_properties2` the queries
of that extension (`kernarium_vk_surface_formats`).

Where the host renders them, apps get 10-bit (`RGBA_1010102`) and half-float
(`RGBA_FP16`) EGL window and pbuffer configs and Vulkan images and swapchains,
and EGL advertises `EGL_EXT_pixel_format_float`. A request that an 8-bit config
satisfies gets that one first, and neither wide config is recordable or a
framebuffer target. The screen stays 8-bit SDR: neither format is scanned out,
so Android composes such windows itself. A CPU read of such a window through
an `AImageReader` locks the buffer with its producer's fence without ending the
process; the NDK offers no plane of a 10-bit one (`kernarium_wide_render_targets`).
An image reader, NDK or Java, gives an `RGBA_FP16` image one plane of 8 bytes a
pixel (`kernarium_wide_render_targets`, `kernarium_image_reader`).

## Hardware video encoding and decoding

Host VideoToolbox codecs attach via Virtio video
([`darwin/device/video`](../../darwin/device/video/README.md)) and expose
Codec2 hardware AVC/HEVC encoders and AVC/HEVC/VP9 decoders via
`external/v4l2_codec2` (`p0018`) alongside software `c2.android.*` codecs
(hardware decoders preferred; AV1 stays software; HDR renders as SDR).
The V4L2 encoders use the framework's picture-size colour defaults for each
aspect the client leaves unspecified.
Unsupported VP9 profiles (12-bit, 4:2:2, 4:4:4) fail on the hardware decoder.
`overlay/config/media_codecs_c2.xml` owns performance points and limits,
checked by `verify-target-files.py` (opt-in qualification in
[`../../docs/testing.md`](../../docs/testing.md#android)).

## Payload reduction

Remove unwanted packages only through `KERNARIUM_REMOVED_PACKAGES` in
`overlay/lineage_andarium.mk` and regenerated patches, never by deleting files
from built images (verifier rejects reappearing modules and requires retained
dependencies such as CAS HAL APEX, modular framework containers, and
EasterEgg).

To keep adb connected across idle screen-off, `p0011` sets
`sys.kernarium.adb.host_connected` while an adb host is attached and product
init holds `suspend_blocker` against Android autosuspend (host mconsole suspend
still suspends the guest,
[kernel](../../kernel/common/README.md#suspend-wake-and-the-management-console)).

## Static disk and boot contract

The guest sees exactly two disks (a third stalls first-stage init):

- **System disk** (`guest/system.img`, read-only, `ubd0r`): raw GPT packing
  `init_boot`, `recovery`, and five Zstandard-compressed EROFS partitions
  (`system`, `system_ext`, `product`, `vendor`, `odm`, plus compressed APEX
  payloads; `p0013`, `p0023`).
- **Data disk** (`ubd1`, writable, discard enabled): sparse host-created GPT
  (`misc`, `metadata`, reserved gap, `userdata`;
  [`darwin/device/block`](../../darwin/device/block/README.md)) formatted by
  first-stage init (unencrypted ext4; host app sandbox protects the bundle).

`support/image/disk-policy.json` owns partition layout policy; `tools/ubd-disk.py assemble`
emits `system.img` and `partition-layout.json` (the sole layout file read by
the host, with no boot-time hashing). Data disks only grow online in Android
(never in recovery). There is no `super`, dynamic partitions, Virtual A/B, AVB,
OTA slots, or DLKM partitions.

`init_boot` and `recovery` (`overlay/recovery/`, `p0016`) are kernel-less
boot-image-v4 ramdisks; the kernel stays outside the disk. Boot mode `auto`
honors `misc` (`boot-recovery`, `bootonce-bootloader`). Guest reboots restart
in-process; repeated rapid or unfinished reboot loops terminate with exit
status 3. `build/assemble-image.sh` and `tools/verify-lineage-recovery.py` own
assembly and recovery checks.

## Release installation

`support/release/release-manifest.schema.json` defines the compact rootfs
release, including build number (`ro.build.version.incremental`, passed via
`build-aosp.sh --build-number N`) and `outer.input_trees` covering every path
marked `input` in [`support/release/input-paths.tsv`](support/release/input-paths.tsv)
(unclassified files fail `lineage24-release-inputs`).
`metadata/accepted-release.env` selects the reviewed release without builder
paths, and [`scripts/check-embedded-artifacts.py`](../../scripts/check-embedded-artifacts.py)
verifies it against archived commits.
From manifest schema 9 the release record and the accepted descriptor hold the
SHA-256 of every system disk partition, and each comparison of a release with
them refuses a missing, extra or different partition; an older release holds
none and only its own older descriptor accepts it.

Install a reviewed release on the workstation:

```sh
android/lineage-24/tools/install-release.py \
  --source /absolute/local/path/to/release
```

The installer validates hashes and installs atomically under
`.build/android/releases` without replacing existing releases; `--aot-artifact`
also validates and installs the AOT artifact under `.build/android/aot`
(accepted in `metadata/accepted-aot.env`, with
`LINEAGE24_ACCEPTED_AOT_ARCHIVES` gating Release archiving).
`--print-acceptance` prints the acceptance descriptor. Apple CMake never
imports the rootfs release or runs Android build tools. Kernel selection stays
independent via
[`accepted-android-4k.env`](../../kernel/mainline-6.18/artifacts/accepted-android-4k.env).

### Release signing

Every `user` release is signed with one maintainer-managed private key set kept
outside the repository, logs, and releases (no unsigned publication, no
per-build keys). `tools/publish-release.py --signing-keys DIR` requires an
owner-only key directory, refuses non-`user` variants, signs in a private work
directory deleted unconditionally afterwards, rewrites release certificates to
`keys/releasekey.x509.pem` (`verify-target-files.py --signed`), and requires
`otacerts.zip` in system and recovery to trust only the release certificate.

The [attended release request](../../tools/android-release-request) gates
installation on the signing invocation's final result, checks selected signing
keys against public identities from the prior release before transfer, and
requires operator settlement after an interrupted run.

### Root files

Releases may carry Magisk root files under `root/` (`init_boot-magisk.img` and
unmodified `Magisk-<version>.apk`, pinned by version and APK SHA-256 in
[`metadata/magisk.env`](metadata/magisk.env); no Magisk files live in the repo).
`build/assemble-image.sh --magisk-apk APK` produces them (`tools/magisk-boot.py`),
`tools/publish-release.py` requires `--magisk-apk` or `--without-root`,
`tools/verify-magisk-boot.py` verifies `root/` end-to-end (producer, installer,
and `Andarium/scripts/stage-system-image.py`), and accepted descriptors bind
the root record via `LINEAGE24_ACCEPTED_ROOT_RECORD_SHA256` (checked by
`scripts/check-embedded-artifacts.py`).

Passing `androidboot.kernarium.safe_mode=1` on first boot maps to
`ro.sys.safemode` (`overlay/tools/kernarium_safe_mode.rc`, manifest boot option
`safe_mode`) so Magisk disables modules and Zygisk until re-enabled.

### Superseded releases

After a replacement release is validated, remove the superseded Android build,
release, transfer, and guest-bundle artifacts from the local `.build` tree,
local temporary directories, and the Android build machine. Resolve releases
and bundles from their manifests and build outputs from their recorded
invocation and canonical output root, and delete only explicit Android paths.
Preserve the current accepted release and its active writable bundle, the
Android source and patch-producer checkouts, accepted kernel inputs, dependency
prefixes, non-Android guests, and unrelated files beside a bundle.

## Storage accounting

`StorageManager` (`p0007`) reports exact sums of `/data` and the five mounted
OS partitions without retail capacity rounding.

## Guest instance storage

A guest instance directory holds `data.img`
([`darwin/device/block`](../../darwin/device/block/README.md)), `identity.json`
([installation identity](../../darwin/device/block/README.md#installation-identity)),
and `instance.json` (never the system disk). Every launcher implements the
update rules in [`tools/android_instance.py`](../../tools/android_instance.py)
and [`support/instance/update-decisions.json`](support/instance/update-decisions.json),
ordering solely by integer build number (except the legacy public-release range
in `legacy_build_numbers`, which sorts older than all others):

| Case | Action |
| --- | --- |
| no instance | create it; host creates `data.img`, guest formats on first boot |
| same release | start |
| newer build, same `data_layout` | APFS-clone snapshot, record pending update, start |
| newer build, newer `data_layout` | snapshot, run registered migration (none yet), start |
| older build | refuse (Android data does not downgrade) |
| same build with different release/system disk, or `data.img` without `instance.json` | refuse |
| unfinished update, same build | retry keeping snapshot, restore, or reset |
| unfinished update, newer build | restore pre-update snapshot, then update directly |

Andarium additionally isolates unsigned proof images (`acceptance=unsigned-proof`,
instance record schema 2): they never update populated instances and instances
they create never update to another system (Erase is the way out).

An update finishes at first `sys.boot_completed`, clearing the pending record
and deleting the APFS clone `data.img.pre-<release_id>` (volumes without APFS
clones refuse updates). Future data layouts modify only the reserved gap, never
moving `userdata`.

## Apple consumers and guest bundles

The `macos-android17` preset builds the macOS Android product against a
compatible Android kernel artifact without affecting Linux builds.
[`../../tools/boot_android.py`](../../tools/boot_android.py) is the macOS
launcher: it selects the accepted release and guest instance, applies update
rules, exposes ADB on loopback only, and records silence unless
`--audio-input host` is set
([audio README](../../darwin/device/audio/README.md#microphone); `--help` owns
options).

Kernarium bundles an Android guest as a `.kern` directory holding
`release-manifest.json`, `boot/kernel-command-line.txt`, `guest/system.img`,
`guest/partition-layout.json`, writable `guest/data.img`, and
`guest/identity.json*` (kernel comes from the runtime framework; launches append
host-owned density, timeout multiplier, ADB, and TBI arguments; see
[`../../Kernarium/README.md`](../../Kernarium/README.md#guest-storage)).
Andarium stages the accepted release via
`Andarium/scripts/stage-system-image.py`
([`../../Andarium/README.md`](../../Andarium/README.md#build)), with the
accepted recording of its graphics programs, made after a release is accepted
([`../../tools/graphics-recording`](../../tools/graphics-recording/README.md)).

## Validation boundary

The [overlay sepolicy checker](tools/check-overlay-sepolicy.py) enforces
Android's vendor and ODM property namespaces before the policy build.

Producer checks cover source/patch identity, target files, VINTF, SELinux,
alignment, module exclusions, partition layout, ramdisks, and release
inventory; runtime gates are owned by Apple products. Historical boot, ART,
memory, and topology work lives in
[`../../docs/optimization-history.md`](../../docs/optimization-history.md).
