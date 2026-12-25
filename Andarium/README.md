# Andarium

Andarium is the iOS application that runs one Android (LineageOS 24, Android
17) guest at a time on the Darwin runtime. Android ships inside the app; the
user keeps one or more virtual machines, and creates, sizes and erases the
guest of each. [Kernarium](../Kernarium/README.md) stays
the developer application for Linux guests and Android bundles. Andarium also
runs on Apple silicon Macs in Designed for iPad mode (macOS 27.0 minimum via
`LSMinimumSystemVersion`) and builds for the iOS Simulator, where the guest
renders on the CPU for UI tests
([`graphics.md`](../docs/graphics.md#ios-simulator-software-renderer)).

## Ownership

`Andarium/Shared/` holds screens and models shared by both app targets;
`Andarium/Preview/` provides Simulator mock screens and launch arguments;
`Andarium/Live/` owns device runtime, storage and session wiring;
`AndariumCore/` is the UIKit-free Swift package for model, storage and ADB
logic (re-exporting `GuestHostCore`); `AndariumTests/`, `AndariumUITests/`,
`AndariumPreviewUITests/`, `Config/`, `scripts/`, and `Andarium.xcodeproj/`
hold tests, entitlements/manifests/xcconfigs, tooling, and the Xcode project.
Shared hosting code (runtime loader, display/touch view, shader caches) lives
in [`../GuestHost/Sources`](../GuestHost/README.md), and the runtime-free
views both targets build in `../GuestHost/UI`.

`Andarium.xcodeproj/project.xcproj` uses Xcode 27's JSON format; run
`xcrun xcprojformatter --update Andarium/Andarium.xcodeproj` after any hand
edit. All configurations inherit from `Config/Andarium.xcconfig` (Release from
`Config/Release.xcconfig`, which AltStore includes), which
includes `../GuestHost/Config/Signing.xcconfig`; the signing team stays in the
ignored `Signing.local.xcconfig`
([`GuestHost/README.md`](../GuestHost/README.md#signing)).

## Targets

- `Andarium`: the device application (iPhone, iPad, and Apple silicon Mac in
  Designed for iPad mode), embedding the Android runtime frameworks and bundled
  system image. Runs one scene and one guest per process (`AndariumProcess`),
  pauses when backgrounded except during active background media or Picture in
  Picture, which its AltStore configuration lacks ([Runtime](#runtime)), and
  requires the Increased Memory Limit entitlement (Extended Virtual Addressing
  is optional; `Config/Andarium.entitlements`).
- `AndariumUITests`: UI tests of `Andarium`, never shipped in the app.
- `AndariumPreview` and `AndariumPreviewUITests`: Simulator-only mock target
  (`Shared` + `Preview` + `GuestHost/UI`, no runtime) driven by launch
  arguments in `Preview/AppEntry.swift` and `scripts/capture-screens.py`. A
  hook in `Shared` that only the mock target uses sits behind
  `ANDARIUM_PREVIEW`, which only this target defines:

```sh
xcodebuild -project Andarium/Andarium.xcodeproj -scheme AndariumPreview \
    -destination 'platform=iOS Simulator,name=iPad Pro 11-inch (M5)' build
```

## Devices

Andarium requires Metal 4 (A14 or later), verified at launch by
`HostDevice.runsGuestGraphics` (`UIRequiredDeviceCapabilities` lists `metal`;
Simulator software rendering always passes). Every configuration sets
`SUPPORTS_MAC_DESIGNED_FOR_IPHONE_IPAD=YES`, and `ITSAppUsesNonExemptEncryption`
is `NO` in `Config/Info.plist`.

- **iPhone:** portrait-only UI where Android owns display rotation (fed via
  `DeviceOrientationObserver` when the release carries the `orientation` host
  feature, [Kernarium](../Kernarium/README.md#automation-runs)) and sensor axes
  stay fixed. The views over Android's picture turn with it
  ([Views over a turned Android](#views-over-a-turned-android)).
- **iPad:** full-screen or windowed, host drives rotation (Android stays at
  rotation 0, display follows the scene, sensor axes follow interface
  orientation via `MotionMount` / `SessionOrientationPolicy`). Home draws one
  column, or two where its space is wider than tall (`HomeArrangement`); a
  sheet, an alert or the keyboard over it never changes that.
- **Folding iPhone:** cover display behaves as an iPhone (with a camera-strip
  side-key column unless Whole screen is active); inner display behaves as an
  iPad, splitting Home/sheets around the hinge when bent and using a laptop
  deck pose when bent sideways (`FoldLayout.swift`, `FoldSceneReader`).

### Views over a turned Android

An iPhone's interface stays portrait while Android turns its display (a game
that holds landscape, a turn of the phone that Android follows, a half turn).
The views Andarium draws over Android's picture follow the display, in all four
turns (`AndroidTurn`): the status capsule and the notice cards (the Paste card
and the Face ID control among them), and the busy, low-space and screen reader
covers, which keep their dimming on the whole glass. They are laid out for the
person and turned onto the glass inside the glass's safe area (`TurnedLayer`),
so a card hangs from the person's top whichever edge that is and keeps its place
in a right-to-left layout, where physical sides stay physical (an edge the
layout names is the leading or trailing one). While Android is sideways the
first piece, the capsule or the first notice, hangs 20 points in from the glass
edge that is the person's top: the closed keys' glass and the room beside it, so
it is the same with the keys on that edge or the other (`TurnedHudPlacement`,
`ClosedKeysPlacement.neighbourInset`); the column keeps the same room at the
person's bottom where the keys lie along it. Upright and upside down keep their
24 and 36 points. A turn fades the views out, moves them and fades them in, 0.15
s each way, and waits while a finger is down on one of these views
(`AndroidTurnPresenter`, which redraws nothing while the turn the views draw is
the same); a finger on Android's picture holds nothing. VoiceOver reads the
pieces in the person's order from the top in all four turns: the capsule, the
opening pill, then the cards from the top of the column (`TurnedSlot`), and each
card's title, its line, its main button, then the rest, the close last
(`TurnedReadingRank`). Turned, the pieces are read before Android's screen, and
the open message bar, which lies over them, before the pieces. Each piece is a
container of its own: iOS 26 answers a finger anywhere in a container with it,
so one around them all would hide Android's screen and the message bar. A column
taller than its room scrolls at the width of the notices and leaves the rest of
Android's picture touchable.

The side keys keep their place and their order; their hit area is the same, but
for a closed pair while Android is sideways and a notice is up, whose touch
frame is 20 points wide, not 36 (`ClosedKeysPlacement.touchWidth`), so that no
button, close or Paste control of a card lies under it; it is 36 again when the
notice goes. Open keys turn their symbols, a turn brings faded closed keys back,
and the key bar's faces show their symbol alone while Android is sideways (the
names stay as accessibility labels) and its volume slide goes toward the
person's top. Their symbols change place without spinning under Reduce Motion.
Settings, alerts, the share and file windows and the iOS keyboard follow the
interface and stay upright, and the keys' tip waits for an upright moment. An
iPad, a folding iPhone's inner display and the Mac, where the host turns the
interface, are unchanged, and so is a folding iPhone's cover, whose pieces keep
the plan `FoldSessionOverlay` gives them, their symbols included
(`AppModel.androidTurn`).

The turn is the display's own rotation, learned over the app's adb link, which
accepts the host's key with USB debugging off
([Android README](../android/lineage-24/README.md#debugging-and-adb)). One
events stream per run (`AndroidTurnEvents.command`) and one
`AndroidDisplayRotation` read at its start and for each line that carries the
window-configuration bit do all of it; nothing polls, and nothing flows while
the display holds still. The rules are `AndroidTurnWatch` (no clock, no
connection) and `AndroidTurnRunner` carries them out. The stream runs from
Android's boot to the run's end in a normal run whose guest owns rotation. It is
closed while the guest is held or asleep and while the app is in the
background, and the views keep their turn meanwhile. While Android is starting,
going down or restarting, and in Recovery, the views are upright. A lost stream
is reopened after 1, 2, 4 and 8 seconds, then at the next lifecycle event; the
views keep the turn last read meanwhile and go upright when the last try fails,
and a run whose adb link never works stays upright.

Tests: `AndroidTurnTests`, `AndroidTurnEventsTests` and `AndroidTurnWatchTests`
in `AndariumCore`; `AndroidTurnRuntimeTests`, `TurnedLayerTests`,
`TurnedGapTests`, `TurnedViewsTests` and `TurnedCoversTests` in `AndariumTests`;
`AndroidTurnUITests` in `AndariumPreviewUITests`, whose preview arguments
`-androidTurn left|right|down` and `-androidTurnAfter <ms>` belong to the
preview target alone and turn the views on an iPhone only: on an iPad the same
suite holds that they stay as the interface is, upright or on its side.
Whether iOS pastes from a turned Paste control on a real iPhone, VoiceOver's
voice in a turned card, and the system Face ID sheet beside a turned control
are checked on a device.

### The screen area

"Screen area" in Home's Display sheet, beside the resolution (shown on devices
with a sensor housing, home indicator strip, or rounded corners; absent on Mac,
Vision Pro, and home-button iPhones), selects how the guest fills the display on
the next start (`ScreenAreaPreference`, default `whole`):

- **Safe area:** keeps Android clear of housing, corners and indicator strip.
- **Extend to bottom:** extends into the bottom indicator strip (deferring the
  bottom edge gesture so first swipes reach Android) while staying below any
  top housing.
- **Whole screen:** fills all edges and reports obstructed regions (housing,
  strip, corner radii/padding) in rotation-0 guest pixels via the release's
  `android.display_edges` helper
  ([Android README](../android/lineage-24/README.md)); requires the helper on
  displays with a housing and falls back to Safe area (or Extend to bottom on
  housingless displays) with a per-boot notice on failure.

Geometry readings use public APIs plus a per-model `HousingTable` (checked by
opt-in `HousingTableDriftTests`). Releases listing the `edges` boot option
receive `androidboot.kernarium.edges=` at normal boot (skipped once after an
incomplete boot and never used in Recovery), verified and updated per boot via
`EdgesLink` / `EdgesAreaRule`. Everything behind the guest display stays black
in both light and dark appearance (`AndariumHostingController`); Android is not
told crease geometry.

## Build

Packaging the Android runtime, which builds it from the commit
([Kernarium README](../Kernarium/README.md)), and staging the accepted release
require no Linux runtime build:

```sh
Kernarium/scripts/package-ios-frameworks.sh --runtimes android
Andarium/scripts/stage-system-image.py
xcodebuild -project Andarium/Andarium.xcodeproj -scheme Andarium \
    -destination 'generic/platform=iOS' build
```

Frameworks write to `.build/kernarium-xcframeworks` (shared with Kernarium).
`UmlArm64Aot.xcframework` is packaged for Simulator runtimes from the accepted
AOT artifact and for device runtimes when `accepted-aot.env` accepts it for
archives (or via `--configure-arg -DUML_AOT_ARTIFACT=DIR` for measurement
builds).
A device build refuses frameworks that are not what the runtime inputs of the
commit it builds make ([`scripts/check-packaged-runtime.py`](../scripts/check-packaged-runtime.py);
the [Kernarium README](../Kernarium/README.md) describes the record and the override).
`stage-system-image.py` verifies the accepted release manifest, layout and any
Magisk `root/` files (`verify-magisk-boot.py`) into `.build/andarium-system`,
with the accepted [recording of its graphics
programs](../tools/graphics-recording/README.md) when one is installed.
Developer builds may stage an unsigned proof image (`--release DIR
--unsigned-proof`, optionally `--aot-artifact DIR`), which runs only on a fresh
or isolated guest instance (`ANDARIUM_GUEST_INSTANCE`) and is refused by
Release archives. A developer build may also
carry [another Android kernel](../kernel/mainline-6.18/README.md#your-own-android-kernel).

Run hosted tests in the Simulator (after packaging Simulator slices with
`package-ios-frameworks.sh --sdk simulator --runtimes android`; test action
uses null audio output):

```sh
xcodebuild test -project Andarium/Andarium.xcodeproj -scheme Andarium \
    -destination 'platform=iOS Simulator,name=iPad Pro 11-inch (M5)' \
    -only-testing:AndariumTests
```

See [`docs/testing.md`](../docs/testing.md#apple-builds-and-kernarium) for
Simulator destinations and Mac Designed-for-iPad derived-data rules.

### Configurations

Debug, Release and AltStore support launch automation variables, harness console
reports, and copy-mode document picking (`Shared/CopyDocumentPicker.swift`,
enforced by the "Check document pickers" build phase running
[`scripts/check-document-pickers.py`](scripts/check-document-pickers.py),
staging copies under `tmp/PickedFiles/` and sweeping stale temporary folders on
startup). A Release build on a device discards standard output and error that
are pipes, unless a harness or diagnostic variable asks for them
(`StandardStreams`). JIT policy and UI live in the app target
(`Shared/Jit.swift`, `Live/JitDebugger.swift`), not `AndariumCore`.

Release is used by Archive (`xcodebuild -project Andarium/Andarium.xcodeproj
-scheme Andarium archive`, app icon `DuskJade`).

AltStore, for the AltStore PAL marketplace, is archived by the
`AndariumAltStore` scheme. `Config/AltStore.xcconfig` includes Release and
differs in these ways only: the bundle identifier is Release's with `.pal`
appended, the build number is its own, above Release's
(`APP_BUILD_NUMBER`), the app icon is `DuskEmber`, the `ALTSTORE` and `NO_JIT`
conditions leave out `JitDebugger`, the StikDebug link, every JIT surface of
the app (Home's row and card, the boot question, the Stats tag) and the `stikdebug`
scheme of `Info.plist`, the files that hold the JIT's words (`JIT.xcstrings`,
`WhatsNewJIT.xcstrings`, `WhatsNewJIT.json`) are not in the bundle, there is
no update notice (so no `altstore` or `sidestore` scheme), What's New lists
no entry about a feature the build lacks, and every feedback report names the
configuration and the install source `AltStore PAL` without the picker. The
`NO_BACKGROUND_MODES` condition leaves out the background modes: Android
pauses when the app leaves the front, with no choice of anything else (no
Background section on Home or in Settings, no Picture in Picture window, no
Now Playing card or remote commands, no AVKit or MediaPlayer), `Info.plist`
declares no `UIBackgroundModes`, and the files that hold the modes' words
(`Background.xcstrings`, `WhatsNewBackground.xcstrings`,
`WhatsNewBackground.json`) are not in the bundle, nor is the code that serves
them (CallKit's call probe, the audio session observer and the audio activity
bridge): the build does not load AVKit, MediaPlayer, CallKit or
BackgroundTasks. The runtime frameworks are Release's: the JIT engine inside
them, GuestHostCore's `Jit/` sources and the loader's JIT, sound cushion, audio
activity and background QoS entry points remain, and nothing in the application
calls them. The application still tells the loader's sound output whether the
guest is in front or paused (`kernarium_runtime_loader_set_audio_background`),
closes the microphone and holds the GPU while the guest is away, and turns
Android's background audio hardening off at each boot (`AudioHardeningOff`,
which runs in every background setting).

AltStore PAL reads the source `sideload/altstore-pal.json`, served from `main`.
The AltStore archive's alternative distribution package is released, every file
unchanged, as `andarium-<version>-<build>` of the public
`Kernarium-AltStore-PAL` repository; a Kernarium release holds no package. Only
once that release is live does the version get its entry, first in `versions`,
with each file in `assetURLs` and that build's `appPermissions`
(`andarium-altstore-pal-source`).

On Release and AltStore install/archive actions, two gates run:

- [`scripts/check-embedded-artifacts.py`](../scripts/check-embedded-artifacts.py)
  verifies the accepted Android release, kernel (neutral `kernarium@kernarium`
  banner), Magisk root files, AOT framework (`--aot`), and Acknowledgements
  digest (`--acknowledgements`) match the archived commit and staged/packaged
  outputs; unsigned proofs and dirty inputs fail, and pending input changes
  require an explicit `PENDING_INPUTS_DECISION`. The same phase fails an
  archive that carries FEXCore or the x86-64 gadget engine in any binary
  (`scripts/check-no-fexcore.py`, `scripts/check-no-x86-engine.py`).
- [`scripts/check-release-archive.py`](scripts/check-release-archive.py)
  rejects invalid or placeholder X handles, feedback receivers (including RFC
  2606/6761 domains), or update hosts; private host paths or debug maps in
  binaries/frameworks; linked test frameworks or test-support modules
  (`AndariumCoreTestSupport`, `GuestHostCoreTestSupport`);
  Simulator-only `KERNARIUM_AUDIO_OUTPUT`; and forbids anything of Bluetooth:
  usage texts, background modes, required-device capabilities, and a
  `CoreBluetooth` load command in the application's executable, the
  executables of its embedded frameworks and the dylibs beside it. It
  requires what Face ID in Android needs: `NSFaceIDUsageDescription` with the
  project's text, and a `LocalAuthentication` load command in the
  application's code. For an AltStore archive (`--configuration
  "$CONFIGURATION"`) it also refuses a `UIBackgroundModes`, `WKBackgroundModes`,
  `BGTaskSchedulerPermittedIdentifiers` or always-location key in any
  `Info.plist` of the bundle; a load command for AVKit, MediaPlayer, CallKit or
  BackgroundTasks in any slice of any Mach-O file; the names of the background
  modes' types, and the system's side of them, in the host code; and their
  string tables and release-note file, by name and by their words.

Privacy manifests (`Config/PrivacyInfo.xcprivacy`, `Kernarium/PrivacyManifests`)
are checked during framework packaging by `scripts/check-privacy-manifests.py`.

### Send feedback

Compiled in under `FEEDBACK_MAIL` (every configuration) only when ignored
`Config/Feedback.local.xcconfig` (copied from `.example`) sets
`FEEDBACK_RECEIVER` into `Info.plist` (tests/captures pass
`FEEDBACK_ADDRESS=feedback@example.com` on the `xcodebuild` command line;
`AndariumPreview` never reads the local file). Logic lives in
`Shared/Feedback/Logic/` (also tested via `AndariumCore`) and strings in the
`Feedback` table; the mail subject prefix and diagnostic info block stay
English.

Requires both subject and details, attaches bug reports (inspectable in a
read-only unextracted archive viewer), screenshots (the PNG the runtime makes
of the display view,
[`capture_guest_frame`](../Kernarium/README.md#guest-display-capture)), media,
and Files via the copy-mode picker while rejecting Android package files
(`.apk`/`.apks`/`.xapk`/`.apkm`). Nothing about picked files is logged or
retained after the sheet closes.

### Follow developer on X

Compiled in under `FOLLOW_X` in Release and AltStore builds only when ignored
`Config/Developer.local.xcconfig` sets `DEVELOPER_X_HANDLE` (handle only, never
a URL) and ignored `Config/Local/x-logo.svg` is present (neither is tracked;
build and archive gates verify both). Debug tests/captures enable it with
`FOLLOW_X_HANDLE=example_handle` (drawing the stand-in cross of
`XLogoGlyph.xcassets`, or the maker's logo with `FOLLOW_X_LOGO_SOURCE=local`).
Passive `openURL` row in Info with no tracking, badge or stored state
(`Shared/FollowX/`, `FollowX` string table).

### Update notice

Uses [GuestHost's Update notice](../GuestHost/README.md#update-notice) with
Andarium's AltStore source at `sideload/source.json` (served from `main`,
updated after each release is published, validated by `guest-host-core`).
Compiled in under `UPDATE_NOTICE` in Release builds only (AltStore has none) when ignored
`GuestHost/Config/Update.local.xcconfig` names a host (Debug tests pass
`UPDATE_SOURCE_HOST` / `UPDATE_SOURCE_PATH`; `AndariumPreview` uses a mock
file). Adds `altstore` and `sidestore` to `LSApplicationQueriesSchemes` (every
build declares `stikdebug` but AltStore), checks at most once daily on Home when idle and
never during runs, tests, or Low Data Mode (`Live/AppUpdateLaunch.swift`).

### Home toolbar menu

When Send feedback is compiled in, Home and Welcome replace the Info button
with a toolbar menu keeping Info's glyph and accessibility label (`Info`,
separator, `Send feedback`; `Shared/HomeMenu.swift`). Without it, Info remains
a plain button and no menu code is compiled.

## Model and storage

`AndariumCore` owns all platform-independent state and rules, tested on the
host (`andarium-core`, [`testing.md`](../docs/testing.md#andarium)); UI
controls are gated on runtime `Capabilities`.

- **Memory.** Bounds and defaults come from the loaded runtime (`MemoryPolicy`),
  with a 1.5 GiB Andarium floor (`Limits.minimumMemoryMiB`). Home and System
  warn above conservative RAM (`MemoryWarning`) and VRAM thresholds
  (`GraphicsMemoryWarning`); launches missing Increased Memory Limit (or with
  insufficient address space for a VM) display a persistent `EntitlementNotice`
  card linking to sideloading setup. A start the host refuses for memory on
  such an installation ends on the failure screen under the same notice: its
  title, a text for this installation (`Installation`), the How to fix button
  except in the AltStore PAL build, and a report line that names the
  capability. The failure screen's column scrolls where the text size makes
  it taller than the screen.
- **Start failures.** `StartCause` is what the application knows stopped a
  start, and `EndCard` chooses what the failure screen says for it: a cause a
  person can act on has its own words, and every other end keeps the general
  ones. Only the failure screen reports a restart loop.
- **Virtual machines.** A process runs one virtual machine. The ordinary one
  keeps `Library/Guest/` and the install's earlier keys and records; each
  other one (`VirtualMachines.swift`, a name of up to 24 characters in any
  language) is a folder `Library/Guests/<identifier>/` with its own guest,
  snapshots, app catalogue, ADB key and remembered text-message sender.
  People call them profiles. Home has one Profiles row, which names the one in
  use and the one chosen and opens the Profiles sheet (`ProfilesSheet`,
  `ProfilesModel`): each profile is a tree, its root and its snapshots. A root's
  dialog chooses it (`VirtualMachineSwitcher`) or deletes it, and a root with
  neither is no button: the one chosen says in a line that another comes first,
  and the one in use says why as its hint; the plus button
  opens the name sheet (`ProfileNameSheet`), and a successful create chooses the
  new one. A choice is stored for the next start and asks to close and reopen
  Andarium; the application never ends itself. The first-launch screen's
  capsule (`ProfileLaunchCapsule`) opens the sheet, and the card after an icon
  of another profile's app (`ProfileIconCard`) chooses that profile. Only a
  person's own launch reads the choice (`AppEntry.readsSavedChoice`): one that
  states no launch setting, the JIT, engine, debugger and haptics settings and
  `ANDARIUM_GUEST_INSTANCE` included, and is no test or probe. Every other
  launch, and an erase at launch, acts on the ordinary virtual machine. The one
  in use and the one chosen cannot be deleted; a delete renames the folder
  first, and a start finishes one a kill left. What a run leaves for the next
  launch (the pause and edges markers, the session and start records) belongs
  to the virtual machine that ran, the ordinary one's staying in
  `Application Support`; MetricKit reports, the camera's colour data and the
  install's preferences are shared. A Home Screen icon, Shortcuts
  action or Spotlight entry belongs to the virtual machine it was made in (an
  entry made before there were several belongs to the ordinary one): it opens
  there only, and elsewhere says which virtual machine it is in and shows the
  fallback picture, never this one's artwork; Spotlight and the Shortcuts list
  offer the apps of the one in use. A harness's isolated instance offers and
  opens none. A failed create or delete shows its title and, where the reason
  is Andarium's own (a name taken or too long, the list unreadable), that
  reason, never the system's sentence, which names a folder. Erase deletes the
  guest's files and keeps the virtual machine, its name and the records of its
  icons.
- **Storage and updates.** Guest data lives in the virtual machine's folder,
  `Library/Guest/` for the ordinary one (kept free of spaces for UBD kernel
  arguments, `DiskPath`). The runtime creates and only grows `data.img`;
  pending resizes apply at the next start (`Lifecycle.start`).
  `InstanceRules.decide` enforces the
  [guest instance contract](../android/lineage-24/README.md#guest-instance-storage),
  cloning `data.img` across updates until the updated Android boots. Erasing a
  virtual machine deletes all guest data, snapshots, ADB key, installation
  identity, and SMS state. Guests are excluded from iCloud/computer backups
  unless "Include in backups" is enabled; snapshots are never backed up.
  Set Up removes nothing that holds guest data: it goes on only when a folder
  listing that throws shows none of `InstanceFiles.setUpGuardedNames` (data and
  first-release disks, `instance.json`, the key store's files, snapshots), and
  otherwise leaves the folder as it was. Home then offers Repair (writes the
  settings only), Erase, or Try Again for an unreadable folder; only a
  confirmed Erase removes a first-release disk.
- **Snapshots.** APFS clones of `data.img` plus `instance.json` under
  `Snapshots/` in that folder (`SnapshotStore`, `SnapshotDriver`,
  `SnapshotWords`), retaining installation identity on restore. Create, Restore
  and Delete run only while stopped (Create also requires clean shutdown, no
  pending update, and APFS cloning); each has a single atomic rename commit
  point with startup recovery (`TwoDiskStorage.recoverSnapshots`). Restoring an
  older Android triggers an update on next start; newer Androids or older
  layouts are refused. Rename works at any time. The Profiles sheet lists the
  snapshots of every other virtual machine from its own folder
  (`SnapshotFolder`, `ProfileSnapshots`) and deletes one there, unless that
  folder records an unfinished restore; taking and restoring belong to the one
  in use.
- **Key store records.** `GuestKeyStore` keeps a locked disk's master key
  sealed to the device's chip keys (the `ChipKeys` seam; the application's
  Secure Enclave implementation is not wired yet). `keystore.json` indexes the
  generations; the sealed, code and recovery files name their store and
  generation in both name and header; `instance.json` schema 3 records the
  lock. Lock, re-seal and Erase each write `keystore-journal.json` first
  (objects owned, referenced and retired), and launch recovery rolls an
  unfinished one forward or back by name and header, never deleting a file
  that names another store or generation. The recovery code (15 random
  bytes, typed as 24 Crockford symbols and a check symbol of the same 32; the
  entry folds width forms) is shown only after a fresh owner
  check opens the `code` key and the code opens the recovery file; a start
  never uses that key. An index whose chip keys belong to another app is not
  damaged: the code re-seals it under this app's keys and none of the other's
  is used or deleted. The macOS Android launcher and
  `tools/boot_android.py` refuse such a folder
  ([block devices](../darwin/device/block/README.md#folders-locked-with-andariums-key-store)).
- **Release notes.** Stored in `Shared/WhatsNew.json` and
  `Localization/WhatsNew.xcstrings` (`WhatsNewRules`, `WhatsNewStore`). Home
  shows a launch-limited ribbon for eligible device/feature entries up to the
  current build, suppressed in harness/test launches. An entry names the
  feature it is about in its `requirement`; Info's history and the ribbon leave
  out an entry about a feature the build lacks (`WhatsNewFeature.decidedByBuild`:
  the JIT, the update notice, and text to speech and Clipboard, which the
  Android release carries as `SystemInfo.supportsHostSpeech` and its
  `clipboard` boot option). A requirement the build does not
  know fails the tests of the bundled notes, and in the application leaves out
  its entry alone. The notes about the JIT and
  about the background modes are addition files, `Shared/WhatsNewJIT.json` and
  `Shared/WhatsNewBackground.json` (`WhatsNewAddition`), each with its own
  table, which the AltStore configuration leaves out; their entries join a
  release or take the place of one of its entries.

## Runtime

Andarium drives the Android runtime via `GuestHost`'s loader. A clean Android
power-off releases guest RAM and returns to Home for another start in the same
process; unclean exits, host stops, or `KERNARIUM_RUNTIME_RESULT_MEMORY_REFUSED`
show the end screen and require reopening the app. The termination edge
quiesces the guest and then settles the host's GPU and video work
(`LivePauseEffects`, `settle_for_termination`, at most 1.5 s of the edge's
wait).

- **Background.** Backgrounded guests pause (`PauseController`) unless set to
  **Keep media playing** (requires `android.media_bridge`; keeps Android
  running screen-off with GPU held via `hold_gpu_when_idle`, background waiters
  frozen via `HeldGPUFreezeSession`, minute write-back, Now Playing + remote
  commands via `MediaBridgeClient` over hostile-guest-bounded ADB stream, and
  `MediaCushionPlan`; disables Android background audio hardening per boot) or
  **Picture in Picture** (`GuestPictureInPicture`, non-mixing audio session,
  dynamic vCPU QoS following audio activity). Both modes close the microphone,
  pause on phone calls (`LiveCallProbe`), and can be disabled for testing with
  `ANDARIUM_BACKGROUND_MODES=off`. Limits: `SILENT` detection (~60 s) is
  guest-wide and counts periods discarded while output is unavailable. Opt-in
  guest coverage: `MediaBackgroundGuestTests`. The AltStore configuration
  has none of the modes or what serves them (`NO_BACKGROUND_MODES`): its
  backgrounded guests always pause, and it has no call probe, audio session
  observer, audio activity bridge or sound cushion. The disabling of Android's
  background audio hardening runs at each boot in every background setting,
  so the AltStore build has it too.
- **Graphics programs.** Where the system carries a recording of the graphics
  programs Android draws (`prewarm.jsonl`, made per Android release), the
  launch asks the runtime to prepare them on a thread of its own
  (`prepare_graphics_programs`), so that a start compiles fewer of them while
  Android draws its first screens. `ANDARIUM_GRAPHICS_PROGRAMS=0` starts
  without them.
- **No Google apps, on purpose.** First-boot screen and every Send feedback
  sheet state that Android ships without Google apps; these are the sole
  strings permitted to name Google (`scripts/localization.py`).
- **Slow start.** After a patience threshold on the pause-aware `GuestRunClock`
  (`SlowStart`), the boot screen offers synced Stop (`RunStop`/`StopSettle`)
  and Send feedback with a masked start log attached. The log includes stage
  times and session-record diagnostics for the current boot, and can quote
  the app's console tail when the record has no output (`BootRecordBinding`).
- **Recovery and time zone.** Seeing `init: starting service 'recovery'` on the
  console switches the session into recovery mode (`ConsoleScanner`). In
  Recovery the open side keys are one column of Power, Up, Down and Settings
  (the closed keys' width, no Back or Home; the key bar holds the same four),
  and Settings offers a Recovery
  section (Reboot to Android and Reboot to Recovery, then Power off and Force
  stop), each confirmed in an alert and run one at a time, statistics without
  the frame rate, ADB over network and Save recovery log. Save recovery log
  reads the identifiers and the boot's record once as it is asked, masks and
  writes the file on a worker (`RecoveryLogStaging`), and writes nothing for a
  collection a restart or the run's end overtakes. Every start passes the host
  time zone (`GuestTimeZone`,
  [Android README](../android/lineage-24/README.md#time-zone)).
- **Language at first start.** A guest whose first Android start is not
  finished, a retried one included, is passed the first of the preferred
  languages Andarium sees (a language given to Andarium alone in iOS Settings,
  otherwise the device's) in which Android's framework is translated, in the
  tag the wizard stores (`GuestLanguage`, from the table generated for the
  release, [Android README](../android/lineage-24/README.md#language)), so
  Android starts in it; a language Android lacks is skipped for the next, and
  no other start passes one. Nothing shows on screen. The
  host's masked diagnostics hide the tag (`GuestLogMasking`); Android's raw
  reports can carry the language and stay private. The guest takes it only
  while it holds no language and Android has never run on its data.
- **Haptics.** On Taptic Engine devices, plays guest vibrator effects over
  vsock 5557 (`HapticsProtocol`) while foregrounded; controlled by the
  per-guest Haptics switch or `ANDARIUM_HAPTICS=0` (neither governs game
  controller rumble).
- **Clipboard.** Copies text between Android and the device over vsock 5562
  (`ClipboardProtocol`, state machine `ClipboardHost`, run glue
  `ClipboardSync`) in a release that offers the clipboard. The per-guest
  Clipboard switch under Capabilities, off until the person turns it on and
  read at start, governs both directions. With it off, the text Android reports
  is dropped on arrival and the device's pasteboard is read only where the
  person pastes. With it on, Android's copies are written while the app is in
  front, a sensitive one with iOS's local-only and two-minute expiry options
  (the app requests that handling, and what another device of the same account
  receives is iOS's to decide), and a new copy made on the device goes to
  Android by itself: it is read once while the app is in front, and its text is
  sent only while a look still finds text there. iOS's pasteboard service
  answers without a time limit, so every call to the pasteboard (looks, reads,
  writes and clears, the setup's too) is made off the main thread, one at a
  time: a silent service holds back the clipboard's own work and nothing else.
  No copy is marked as sensitive in Android. iOS may ask about such a read
  (Paste from Other Apps in the app's page in Settings, a row iOS shows only
  once it has asked), and only the time a read takes tells that it did. Where a
  slow read gives nothing and the question took the app out of the front, that
  is a refusal once the app is back, without a second read, unless it went into
  the background; where the app stayed in front, the copy is read once more
  soon, and not after the app was away, before it counts as a refusal. The app
  keeps that iOS ever asked, in a file left out of backups. After Allow Paste
  the reads go on. A refusal ends that run's reads;
  a setting that denies ends them and shows the switch off, so a later run
  copies neither way until the person turns it on again
  (`ClipboardAccessPreference`). In the run where they end, Android's copies
  still arrive and a notice says so once. Turning the switch on reads nothing:
  where iOS has never asked, or was last seen to ask or to deny, it shows a
  guided setup over Home (`ClipboardSetup`, the device's side in
  `ClipboardTurnOn`) that leads to the Settings row, which iOS has only after a
  first paste: one read whose text goes nowhere. Where iOS has never asked and
  the pasteboard holds nothing, or only the application's own text, a page with
  a Copy button in Safari's view (`ClipboardCopyPage`, served on 127.0.0.1
  while it is up and the application is in front) gives that paste its text.
  Where the paste read the page's word, and it is still the newest copy, it is
  taken out of the pasteboard again and the application's own text is put back;
  anything else stays. While iOS asks before each paste, the Clipboard row says
  so and leads to the Settings step, and a run in which iOS first asks, without
  the setup having led to Settings, offers them in a notice once.
  The system Paste control on a card over the session offers each new copy made
  on the device that does not go by itself: every one with the switch off or
  after the reads ended, else one that could not be sent. A copy is found from
  the pasteboard's change count and whether it holds text, never by reading it,
  and a copy made before the run is not offered, unless the run's first look
  came too late to tell. The card goes after 8 seconds (not while VoiceOver or
  Switch Control runs), on a tap or a close, when the next copy brings its own
  (not announced again within a second and a half of the last announcement), or
  when the app leaves the front. iOS pastes without a prompt only from an
  opaque, uncovered control, so nothing over or around the card fades, covers
  or scales it, and an offer closes open side keys. A card for whose control
  iOS reports no size goes, as iOS draws that control blank. A paste that
  cannot be made and a tap of the control that went through each show a short
  notice. Command-V is not claimed: keys go to Android as typed. While Android
  is turned the card turns with the others and takes its new place at once,
  with no fade; `TurnedViews.pasteCardTurns` is the one switch that leaves this
  card upright, for an iPhone that refuses a turned control.
  The link's deadlines and its retry run only while the guest can be asked, in
  front or kept running behind the screen for media
  (`PauseController.guestCanBeAsked`, followed by `ClipboardSync`). Each
  resume gives a deadline its whole time again and retries a waiting
  connection at once, so a pause does not end a stream that survives it.
  Android's own autosuspend raises no signal and is not covered.
- **Speech.** An Android release that offers speech protocol version 1 can
  render speech with installed host voices over vsock 5564, speaking each
  language with the voice the system picks for it, or with the voice a
  person chose in VoiceOver for text in that voice's language and script.
  Finding that voice is best effort: while the app is in front and Android's
  engine is paired and idle, hidden renders of one phrase with and without
  VoiceOver's settings pick out the voice of the phone's language that
  VoiceOver speaks with. VoiceOver off, no match, two voices that match and are
  not one voice, or an error leaves the system's choice. The result is kept in
  memory only and withdrawn when VoiceOver, the foreground, the installed
  voices or the connection change; a result already found stays while the app
  is away.
  Android's rate stays in charge. The app sends the synthesized samples back to
  Android for playback. A new virtual machine
  gets that engine as Android's default, once, shortly after a boot, after the
  device's speech check passed and while Android's choice is unset; one set up
  by an earlier version keeps its engine. Speech has no app controls, and
  speech text is kept in memory for its chunk and absent from logs and records.
  Voices rank by the nearness of their tag to the text's language and script,
  then by quality; the system's choice for a language decides between voices
  that tie. The engine loads while the guest boots only for a machine whose
  Android engine paired in an earlier run, which a marker beside the machine's
  own files records: a start takes it, a pairing writes it again, and a lost
  connection or a restore removes it; a marker that cannot be removed counts
  for nothing. Where Android was moved to another engine without the app seeing
  the connection end, the first start after that loads the engine once for
  nothing and no later one does. An install on eSpeak that never paired renders
  nothing before the guest asks, and every start lists the installed voices.
- **Heat and 120 Hz.** Reports only iOS `critical` thermal state over vsock
  5559 (`ThermalProtocol`, hysteresis in `ThermalPolicy`) to cap guest frame
  rate unless Settings' "When hot" is set to Full frame rate
  (`HeatLimitPreference`, `ANDARIUM_HEAT_LIMIT`). The Display sheet offers
  "120 Hz" (`HighRefreshPreference`, `ANDARIUM_HIGH_REFRESH`) on `>= 100 Hz`
  screens, at the resolution ticked, where the boot size fits EDID
  ([Display refresh rate](../Kernarium/README.md#display-refresh-rate)),
  throttling to 60 Hz (`MODERATE`) in Low Power Mode or on `< 100 Hz` displays.
- **Wide color.** This version does not offer it (`WideColour.isOffered`): the
  Display sheet has no "Color" section, no start asks for it, and a stored
  choice stays as it is. In a version that does, the sheet's "Wide color" switch
  (`WideColourPreference`, `ANDARIUM_WIDE_COLOUR`) is on until the person turns
  it off and applies at the next start. The start asks for it
  (`AppModel.asksForWideColour`) when the installed release names the
  `wide_colour` boot option, the window's screen shows Display P3 and the host is
  neither the iOS Simulator nor a Mac or Vision Pro running the iPad app (which
  offers no row); a start asks the same in Recovery, whose boot the runtime
  keeps without it. Where any of these fails the switch is dimmed with its
  reason and the stored choice stays. The runtime
  grants it once against the boot view's own screen
  ([Display wide colour](../Kernarium/README.md#display-wide-colour)); a window
  that later moves to a standard screen needs nothing of the application,
  because the system maps the Display P3 frames for the screen they are on.
- **Game controllers.** Foreground-only HID relay over vsock 5558
  (`GamepadProtocol`) exposing connected controllers (DualSense, DualShock 4,
  Xbox, generic HID) with rumble/light/player LEDs; button presses wake a
  self-suspended guest. [GuestHost](../GuestHost/README.md#rules) owns the
  host controller and rumble implementation.
- **Key store wire.** The guest's key services reach the host over vsock 700
  (KeyMint), 702 (Weaver), 703 (fingerprint) and 704 (bootstrap) in KNKS
  frames (`GuestKeyStoreProtocol`, with its bounds in `GuestKeyStoreRules`
  and the Weaver record in `KeyStoreWeaverRecord`, at most 4096 bytes). The
  golden file `tests/unit/andarium/fixtures/keystore-golden.txt` is the
  contract; the Swift tests and `keystore_protocol_tests.cpp` both read it.
- **Face ID in Android.** The host's half of the guest's
  [fingerprint sensor](../android/lineage-24/README.md#fingerprint) on vsock
  706 (`BiometricWire`, `BiometricHost`, `BiometricStream` and the
  application's run, `BiometricLinkRun`, in AndariumCore; `FaceIDLinkSync` and
  `Live/BiometricConnector.swift` join it to the model). The per-Android
  switch (`Guest.faceID`, off by default) adds the `biometric` product SKU
  (`haptics_biometric` with haptics) at the next start, for a release whose
  manifest names the `biometric` boot option (`ReleaseBootOptions.biometric`)
  and nowhere else. A match is answered only for a request that a person has
  tapped and that iOS (`LAContext`) has accepted for that request, within the
  sensor's 60 seconds; iOS's yes, and the next try after a miss, wait for the
  application to be active again, however long iOS's sheet takes to leave.
  The link's last events are in a bug report (`andarium/face-id.txt`). A
  request nobody acts on is cancelled or left unanswered. A loss of the
  sensor is told only in an Android that runs, never in one that stops,
  powers off or restarts. A tap, a key or a button acts on the control the
  person saw (the
  showing it was drawn for), never on the request the model holds when it
  runs, and a request is shown, acted on and answered only where Android's
  picture is uncovered (no sheet, alert, Settings, busy or low-space screen,
  or reader card) in the key window of an active scene. A scan Android asks
  again by itself within `BiometricHost.quietMilliseconds` of a close is kept
  unshown until the person presses Power, and what it asks after a touch on
  its picture is shown. While Android is turned sideways the control stands
  in the third of Android's picture its prompt leaves free, at the person's left turned
  counter-clockwise and right turned clockwise, and no narrower than a card can be
  (`TurnedHudPlacement.besidePrompt`). The pairing secret is an item of
  this device's Keychain
  (`KeychainPairingSecrets`, not synchronised, never replaced while
  unreadable) with a per-machine generation file (`PairingGenerations`)
  that Erase and deleting the machine retire (an Erase turns the switch off,
  in memory and on disk, before any data goes, and the machine starts again
  only once the Erase finished or its settings are read back); a tag is made from both and
  from the device's face-set state, so a machine copied or imported to another
  device, one erased since the tag was made, and a changed set of faces
  answer nothing the guest accepts (`faceIDFacesChanged`). A snapshot
  restored on the same device keeps its tag and stays usable while the
  generation, the secret and the faces are the ones it was made with.
  Neither secret nor tag reaches a log, a session record or a bug report. Command-Return reaches the control through the
  display's key gate (`FaceIDKeyGate`), a game controller's Home button takes
  the control while a request shows (`GamepadHomeClaim`), and the control turns
  with Android's display like the other views over it. Opt-in
  guest coverage: `tests/integration/android/biometric` with `--host-probe`.
- **Location.** Per-guest switch (off by default, when-in-use permission only,
  never background/Always) feeds the
  [GNSS device](../darwin/device/gnss/README.md) only while foregrounded and
  guest-powered, using a fresh `CLLocationManager` per reading
  (`HostLocation`, `LocationSession`) and showing an in-session prompt once per
  run if the guest requests location while off. `andarium/location.txt` never
  records coordinates, accuracies, timestamps or app names.
- **Camera.** Per-guest switch (off by default, read at boot for
  `android_camera_mode`, live vs blocked). Composes camera layout without
  permission, deducts live camera memory from the VRAM pool
  (`plan_camera_reserve`, [camera device](../darwin/device/camera/README.md)),
  forwards host body rotation
  ([orientation](../darwin/device/camera/README.md#orientation)), stores lens
  calibration in backup-excluded Application Support, and uses
  `KERNARIUM_CAMERA_SOURCE` on Simulator (opt-in `CameraGuestTests`).
- **Root.** Shown only when the bundled release carries `root/`
  (`RootRelease`). Boots `root/init_boot-magisk.img`
  ([boot selection](../darwin/device/block/README.md#boot-selection)), installs
  and launches the release's Magisk APK (`RootAppStep`), falls back to
  non-rooted boots after an incomplete rooted start using the previous
  `SessionRecord`, and offers one-shot `safe_mode` recovery starts when the
  release supports it (`andarium/root.txt`).
- **Input, VoiceOver, keyboard/mouse and resolution.** Touch and cancellation
  use [GuestHost](../GuestHost/README.md); idle side keys fade to Settings'
  opacity unless accessibility settings keep them solid (`SideKeysFade`).
  A finger of VoiceOver's finds Android's screen only where nothing over it
  takes its own touches: the cards, the text message bar with its keyboard and a
  folding display's side keys each take their share of the screen, and a sheet,
  an alert or a screen over the run takes all of it (`AppModel.touchCovers`; the
  display asks for it, as iOS 26's hit test finds it under SwiftUI's views too).
  While VoiceOver runs, the closed side keys of a folding display are the whole
  column at their edge, so a finger anywhere in it finds them; Android's screen
  reader has no less room for it. With Android upright, VoiceOver reads
  Android's screen first, then the keys, then the statistics and the cards, on
  a folding display as on a phone.
  Each of these views is asked where it is at that moment (`TouchCovers`); none
  reports that it moved, as SwiftUI drops a report when several come in a frame.
  VoiceOver switches the display to a direct-touch element while Android's
  screen reader is active, or about to be turned on, and takes every touch in
  that element's frame, so the frame keeps out of all these. What is beside a
  card gets no touches while it is up.
  VoiceOver's focus stays in the open side keys, which have a Close element of
  VoiceOver's own, close as a notice or card comes up, close after their
  Settings key switches the screen reader, and, with Android's screen reader on,
  close after Back and Home, which send VoiceOver to Android's screen. While
  VoiceOver runs, no tip shows beside the closed keys, Settings over a session
  has the full height only, and the screen reader's switch follows the apps and
  file sections.
  Hardware keyboards (HID usages, `CapsLockReconciler`, `HardwareInputPolicy`)
  and iPad pointer/mouse (optional "Use the pointer as touch", pointer capture
  via Game Controller) plug dynamically once booted. Resolution offers 1.0, 0.5
  steps, and Native (`ResolutionChoices`, `DisplayOptions`); native host
  allocations share the iOS process memory limit. No field asks an iPad for a
  number, decimal or phone pad: it floats there, and a tap outside it ends the
  application (an iPadOS defect). A port field takes the keyboard's number keys
  on an iPad (`PortForwardFields.portKeyboard`), and `andarium-number-pad-keyboards`
  refuses a pad asked for without a test of the idiom.
- **Key bar.** While VoiceOver runs, a row of keys under Android's screen
  replaces the side keys: Back, Home, Overview, Volume, Settings and Power
  (Recovery: Power, Up, Down and Settings), 56 pt tall, 68 pt on iPad. A
  folding display keeps its side keys. Android's screen gives way by the bar's
  room (`KeyBar`, `SideKeysBar`); a run that began without VoiceOver gives up
  the room when VoiceOver first runs in it, and keeps it, through Android's own
  restart too, until the run ends (`KeyBarRun`). The screen shrinks once; under
  Extend to bottom and Whole screen the shape with the bar is one more exchange
  with the helper, and when that fails the fallback above applies and the screen
  takes a second size. Volume is one adjustable key that steps Android's media volume through
  the guest's shell one command at a time and says the level Android reports,
  as VoiceOver lands on the key (the system's element-focused notification) and
  after each step; a level that a landing's read corrects is said only while the
  focus is still on Volume. Swipes that Android does not carry out in time are
  reported once, however many there were, and the level is read again every few
  seconds for about a minute, or until Android answers, a swipe or the end
  of the run, so the key does not keep a level Android does not have beyond that
  (`KeyBarVolume`). When Settings closes over the bar, VoiceOver's focus is taken
  to the Settings key once, as the sheet is gone. Any landing it reports once
  the bar has named the key ends the request, and so do two seconds without one
  (a notice with no element is no landing); Android's screen reader's
  direct-touch display does not take the focus meanwhile (`KeyBarFocusReturn`). Settings' row that opens Android's
  Accessibility page is no such close: the focus is for the page, and the key
  is not asked for. Without VoiceOver a
  slide up or down on Volume presses the key
  device's volume key, a step for each stretch of the slide, and Android shows
  its own volume panel (`KeyBarSlide`). While nothing plays, Android drops the
  keys that come as its panel does, so the slide shows the panel first and
  sends its steps once Android takes them; while something plays they go as the
  slide counts them (`KeyBarSlidePacer`). The bar does not rise with the iOS
  keyboard, and a key under the keyboard or the text message bar leaves the
  accessibility tree (`KeyBar.isCovered`).
  When the bar first shows after a boot, one shell exchange records the attempt
  in a setting of Android's own and then switches Android to gesture navigation.
  It switches once: it acts only on answers it understood, only a refusal is
  tried again, and whatever a person picks in Android's settings afterwards
  stays. The host stores and restores nothing (`KeyBarNavigation`).
- **JIT and AOT.** On iPhone/iPad (never Simulator, Mac, or Vision Pro), Home's
  JIT status (absent from the AltStore configuration) prepares executable memory
  when StikDebug attaches (or via
  `stikdebug://enable-jit`, `Jit.swift`, `JitDebugger.swift`; Debug builds
  require `ANDARIUM_JIT_DEBUGGER=1` and Release builds honor `=0` for Xcode;
  a build whose launch counts no attached debugger offers no "Turn on JIT"),
  falling back to gadgets when unprepared; JIT cold code runs slower on
  startup/app launches than gadgets
  ([cold code](../darwin/cpu/arm64/jit/README.md#cold-code)). A start by a
  person who turned JIT on that cannot use it asks on the boot screen
  whether to start without JIT (`JitQuestionPanel.swift`); the saved root
  choices stay as the start's action found them until the start goes on, so a
  Stop, or a process that ends there, leaves the card that action answered.
  Start is greyed on Home while Home's call to StikDebug waits. A process whose
  executable is outside its main bundle runs inside a host application
  (`HostedRun`): the "Turn on JIT" call is offered without the `canOpenURL`
  check and names the host's bundle identifier, and Home's JIT card words its
  three steps to StikDebug for it: tap "Turn on JIT" (the ordinary hint where
  Home offers no such button), or close and reopen the host (named by its
  `Info.plist`, shown only) and open Andarium inside it (`JitHosting`). AOT
  (`UmlArm64Aot.framework`) is always active when embedded (`ANDARIUM_AOT=0`
  disables for harnesses), with per-start choices and whether the process is
  hosted recorded in `start.txt` for bug reports. An uncaught exception adds
  its name and reason to that record (`UncaughtExceptionNote`), which the
  crash report's "abort() called" does not say; the bug report copies the
  record with the container's paths removed.
- **Motion.** Foreground on-demand accelerometer and gyroscope (plus
  magnetometer with the `compass` host feature; none on Mac/Simulator) over
  vsock 5556 using one process-lifetime `CMMotionManager` (never released
  because Core Motion crashes on deallocation), requiring the
  [motion sub-HAL](../android/lineage-24/README.md#motion-sensors).
  `ANDARIUM_COMPASS_READOUT=1` prints Core Motion diagnostics.
- **Text messages.** Settings > Developer > Send text message injects incoming
  SMS over vsock 5560 (`GuestSmsChannel`, `GuestSms`), requiring the
  [SMS service](../android/lineage-24/README.md#text-messages).
- **Free space, statistics, graphics memory, network, notices and records.**
  Low-space resident pause uses shared [GuestHostCore](../GuestHost/README.md)
  thresholds (`HostStorage`, `RunSpace`). Statistics follow
  [`Kernarium/README.md`](../Kernarium/README.md#statistics) on demand
  (`StatsPreference`, `ANDARIUM_STATS`). Foreground graphics-refusal banners
  and background `GraphicsReclaim` stand down when guest LMK reclaims.
  `NetworkAccessWatcher` (`NWPathMonitor`) surfaces iOS cellular/Wi-Fi denials
  and informs the runtime; system memory-pressure levels show no app notice.
  In-session notices use opaque high-contrast cards (`Shared/NoticeBacking.swift`).
  `PreviousSession`, `ExitReports` (MetricKit), `StallRecord`,
  `GraphicsWaitRecord` and `GuestProcFiles` attach bounded, identifier-masked
  records to bug reports, and so does `MainThreadWatch`: the call stacks, as
  addresses and names of code alone, of a main thread that stops answering for
  three seconds while the app is in front. It stops no thread.
  Release and AltStore carry it (`MAIN_THREAD_WATCH_CONDITION` in
  `Config/Release.xcconfig`).

## Android operations

Andarium connects to `adbd` over private vsock port 5555 (`AndariumCore/Adb`)
using a device-only, non-synchronized RSA-2048 Keychain key (`AdbKeyStore`)
authorized via `android_adb_public_key`.

- **Android's screen reader.** A screen reader is on while TalkBack is, or
  another accessibility service is bound that has asked to explore by touch
  (`ScreenReaderState.isOn`, read in the guest once Android has booted); the
  display's direct touch, the card, the Settings switch and the side keys
  follow that one answer. The guest's record (`ScreenReaderChoices`, erased with
  the guest) holds the reader last in use and the services seen to be no
  reader, so the switch turns off the reader in use and turns on that one again
  or TalkBack, and leaves a reader it cannot tell from other services to
  Android's own settings; a reader whose package is gone is never written, and
  one that does not bind is replaced by TalkBack for the rest of the session
  without being forgotten. Under VoiceOver with no reader on, a card offers to
  turn one on; declining holds for this run or for this guest. VoiceOver's
  Power menu action raises that card in place of Android's menu while no reader
  is on. While VoiceOver runs and the switch can change, an action on Android's
  screen turns the reader on, and one on the Settings key switches it either way
  (`AppModel.screenReaderAction`). The run's start sentence, and the key bar's
  where the bar comes up in a run, are spoken at high priority, and the card,
  the news that a reader is on, Android's alerts and the display's focus wait
  until VoiceOver has spoken them. Where Andarium switches the reader, it and
  VoiceOver do not speak at once: VoiceOver says that the reader is on before it
  is turned on, and that it is off after the reader's own last words, each wait
  within a bound; the display, where VoiceOver then lands, says only its name for
  a few seconds. A turn-on that VoiceOver was told of makes the display the
  direct-touch area a moment first: it takes no touch for Android until the
  reader is on, and VoiceOver turned off in that moment ends it, with touches
  taken again and the reader turned on at once. The display takes VoiceOver's
  focus only while no screen, sheet, alert or question of Andarium's is over it
  and the text message bar is closed. During Android's setup the display's hint
  says setup needs the built-in reader
  ([Android README](../android/lineage-24/README.md#accessibility)).
- **Create bug report and Install APK.** Bug reports append container-scrubbed
  session and MetricKit records under `andarium/` (`BugReportAttachments`).
  Single APKs stream with host/guest space and 4 GiB checks, prompting once for
  `--bypass-low-target-sdk-block` only on `INSTALL_FAILED_DEPRECATED_SDK_VERSION`.
  An install that the package manager has answered, and a batch of imports
  once its last file has its name (once for the batch, not for each file), ask
  the guest to write its storage back (`GuestWriteBack`).
  The action waits for the guest's reply and the host's flush together for five
  seconds at most; a run has one request outstanding, and one made for an
  earlier run is dropped. A request that is not confirmed is logged and never
  fails the action. A batch asks through the operations it began with, so one
  that a restart or the run's end cut short asks nothing of the guest that
  follows (the person's own cancel still asks once). The boot's Magisk app
  install asks without waiting, so that the 45 second limit of its step counts
  the install alone.
- **Split app containers.** Installs `.apks`, `.xapk` and `.apkm` (never `.zip`
  or `.aab`) in place via bounded `ZipArchive` (`ApkContainer`, `BundleTable`):
  matches bundletool `toc.pb` variants and install-time asset packs strictly to
  the guest, streams splits into one PM session (abandoning on cancel/error),
  and copies verified OBBs only to `Android/obb/<package>/` (other data paths
  ignored; partial OBB failure reports a warning).
- **Old app compatibility.** Settings > Apps toggles legacy pre-Android 4.0
  compatibility per app via the image's `kernarium_oldapp` command
  (`OldAppCompatibility`).
- **Add to Home Screen.** Exposes launchable Android apps via `@available(iOS
  27.0, *)` App Intents (`OpenAndroidAppIntent`, `AndroidAppStore`) backed by
  `kernarium_apps`, caching flattened host-rendered icons and supporting
  optional Spotlight indexing (`andarium-open-intent-availability`). On Mac,
  Vision Pro, and iOS 26, no Home Screen tiles/entities are exposed.
- **File browser.** Browses, imports and exports `/storage/emulated/0/` once
  mounted (`LiveGuestFiles`, `AdbSync`, serialized with APK install and bug
  reports). Imports write to hidden `.andarium-*.part` files, atomically rename
  and trigger MediaStore indexing, with `PartialFileSweep` cleaning interrupted
  partials on later boots; transfers stop on backgrounding.
- **ADB over network.** Off on every launch unless the guest's stored Start
  with Android choice (`keepAdbOverNetwork`, off by default) turns it on at a
  normal boot, which an alert reports, with a button to the switch, for as long
  as the listener is open. Switching ADB over network off in a normal run, USB
  debugging going off and a factory reset clear the choice; Recovery neither
  offers nor clears it. Requires guest USB debugging or Recovery; it neither
  requests nor checks the iOS Local Network permission (its listener is a plain
  socket). `AdbNetworkBridge` relays up to 8 IPv4 TCP 5555 connections
  (including `127.0.0.1`, not `::1`) to fresh vsock streams while foregrounded.
  In a normal session the bytes are relayed raw and guest `adbd` handles
  authentication; in Recovery, which shows no prompt, the listener is on the
  loopback address (USB through a proxy, or an app on the device) unless Local
  network is chosen, and the bridge authenticates to the guest with the app's
  key, so it serves any client that reaches it; Settings says so under the
  access chosen.
- **Port forwarding.** Settings > Developer > Port forwarding keeps up to 16
  forwards from a TCP, UDP or TCP and UDP port on this device to a port in
  Android, each optionally open to other devices. The guest record's
  `portForwards` and `portForwardingOn` (the switch for all) hold them, and
  `AppModel+PortForwarding` saves only what the runtime reports applied. A
  runtime carries the feature by supplying `RuntimeDriver.portForwarding`
  (`PortForwardingSource`); without it Settings has no entry. `LiveRuntime`
  supplies `LivePortForwarding` over runtime API 63, which keeps the runtime's
  list the guest's forwards. The Simulator preview and Debug tests play
  `ScriptedPortForwarding` instead. Forwards, TCP and UDP, need no Local
  Network permission.
- **Device discovery.** A switch under Home > Capabilities keeps the choice
  per guest, off by default, and turning it on is where iOS asks for the local
  network. While it is on, Android's multicast DNS questions about the types
  in the application's `NSBonjourServices` (the one list, which iOS also
  requires) are answered from iOS's service discovery
  ([user network](../darwin/README.md#user-network)), and iOS's Local Network
  permission is needed; off, nothing is searched for and the app never asks
  for it. The list leaves out what needs IPv6, such as Matter, which the
  guest's network lacks.
- **Privacy.** Required-reason APIs added by these operations are DiskSpace
  (`E174.1`) and FileTimestamp (`3B52.1` on import, `C617.1` on export).

### Reporting a problem

Public reports go to GitHub issues with version/build, install route and Apple
ID kind, device/OS, JIT status, changed settings and reproduction steps. Never
attach a bug report to a public issue: Android's report carries accounts,
installed apps, notifications, logs, location, serial number, ADB key, time
zone and `eth0` MAC
([installation identity](../darwin/device/block/README.md#installation-identity)).
Send bug reports privately via Send feedback and reference the GitHub issue
number; builds without a feedback address report in the issue alone.

## Acknowledgements

The [shared acknowledgements model and views](../GuestHost/README.md#home-and-start)
use Andarium's resource and catalog.
Info covers linked libraries, including LLVM on the Simulator. The
`scripts/acknowledgements.py --verify` check compares the bundled notices
with pinned sources and accepted artifact records. The tooling test checks
the rendered digests and framework and prefix coverage. Magisk and BusyBox
appear only when the bundled release carries root (`requires_root`). AOT translated
library notices come from the AOT artifact's `licences.json` ("Translated
system libraries" under AOSP, shown only when `UmlArm64Aot.framework` is
embedded) and their digest is verified at archive time.

## Languages

Supported in English, Simplified Chinese, Traditional Chinese (Taiwan),
Japanese, Spanish (Spain), Arabic, Portuguese (Brazil), Russian, Turkish,
Ukrainian, German, French, Vietnamese, Polish and Korean
via String Catalogs (`Localization/`,
`AndariumCore`, and conditional `JIT`, `Background`, `WhatsNewBackground`,
`WhatsNewJIT`, `Feedback`, `FollowX` tables excluded when their feature is
absent). The language set belongs to the application:
`scripts/localization.py` holds Andarium's catalogs and project to its set (a
language outside it, or a catalog the script does not list, fails the check), and
another application's catalogs keep their own; the shared GuestHostCore catalog
follows Andarium's set.
A fraction on screen takes the decimal separator of the application's language,
not the region's, with Latin digits; logs and reports keep "." (`Formats`).
Terminology rules: "virtual machine" = 虚拟机 / 虛擬機器 / 仮想マシン /
máquina virtual / الجهاز الافتراضي; "profile" = 环境 / 環境 / プロファイル /
perfil / بيئة (not 配置文件, 設定檔 or 个人资料, which read as a settings file
or as personal data, nor ملف شخصي);
Simplified Chinese uses 存储空间 for guest storage (keeping
Apple's 储存空间 for iOS Settings), uses 你, omits spaces around Latin text, and
keeps spaces before numeric units; Spanish uses the informal tú and says ordenador
and instantánea (snapshot); Arabic is Modern Standard Arabic in the words of
Apple's own iOS, addresses no one by gender (a verbal noun or an impersonal
form, never a command), has the six plural categories and a count in words
for zero, one and two, writes Western digits and « » quotes, starts a line
that opens with Latin, a digit or an argument with a right-to-left mark and
isolates every `%@` with U+2068 and U+2069 (a Latin name with its argument,
"iOS %@", as one piece) so names, versions and paths read in order, and keeps
a number with its Latin unit by a no-break space (U+00A0, which the check
requires); Russian, Turkish, Ukrainian, German, French, Vietnamese, Brazilian
Portuguese, Polish and Korean address the person as iOS does (вы, siz, ви, du,
vous, bạn, você, ty, and Korean's polite endings without 당신), never call
Android a guest, write no straight quotation mark or apostrophe, and French
keeps a no-break space before `: ; ! ?` and inside « » (the check refuses the
rest); Apple's capability names (Increased Memory Limit,
Extended Virtual Addressing), the unit "dpi" and the label "Root" stay English
in every language (`required` in `Localization/english-only.json`; the check
fails a value that translates them, or holds one only inside a longer word);
logs, bug reports and technical identifiers stay English.
Cards/alerts and the failure screen's headline and text pass
`String.keepingTogether` (`LineBreaksTests`).

Right-to-left languages mirror the interface (navigation, rows, chevrons,
menus, progress), but not the Android picture and its touch mapping, nor the
side keys and fold hinge, whose sides are physical edges of the device. A view
that belongs to the guest applies `physicalSides()` (`PhysicalLayout.swift`) and
sets its text back to the reading direction with `readingDirection(_:)`; a
graph with time (`Sparkline`) runs left to right, and a license text and the
details block of a feedback mail start at the left. The ruler (`GuestRuler`)
mirrors as a slider does: its values rise from right to left, and its drawing,
drag, taps and VoiceOver's adjust agree; the rail of a profile tree
(`RailCanvas`) stands where the text starts. A symbol that points the way
(`chevron.forward`, `arrow.up.forward`) follows the language; `chevron.right`
and `arrow.up.right` do not. A line the code builds from Arabic words and a
figure with its Latin unit goes through `MixedDirectionText.line`, which
isolates each piece and starts the line right to left in such a language and
changes nothing in another.
`RightToLeftUITests` compares the Android picture, the side keys, the ruler and
the profiles' rails in English and Arabic.

Validation gate: `scripts/localization.py check` and, after building `Andarium`
and `AndariumPreview` with `SWIFT_EMIT_LOC_STRINGS=YES
FEEDBACK_ADDRESS=feedback@example.com FOLLOW_X_HANDLE=example_handle`,
`scripts/localization.py sync --check --stringsdata <DerivedData>`; the
`andarium-core-localization-sync` tooling test checks `AndariumCore`'s table.
Verify new screens under Xcode's Accented Pseudolanguage.

## Automation

Harness launches (`xcrun devicectl device process launch` with `DEVICECTL_CHILD_`
variables) drive state without UI interaction. The harness controls are in
[LaunchEnvironment.swift](Andarium/Live/LaunchEnvironment.swift), and
[ConsoleReport.swift](Andarium/Shared/ConsoleReport.swift) owns console report
lines. See [Kernarium's automation runs](../Kernarium/README.md#automation-runs)
for runtime overrides specific to the Android automation build.

UI probes can open a guestless session. Harness instances isolate guest data
under `Library/TestGuests/` and support low-space pause testing; the device
runner and the JIT debugger refuse an Andarium launch that names none
(`ANDARIUM_GUEST_INSTANCE`), and so does the UI automation script's `launch`
unless it says `--ordinary-vm`. The device
[Android runner](../tests/perf/run_ios_device_android.py) pairs with the
[JIT debugger](../tests/integration/support/ios_jit_debugger.py). With
`--authorized-adb` the runner also supports release runtimes when the named
test guest already trusts the shared adb server's key.

On Apple silicon Macs, launch via `xcodebuild test -scheme Andarium -destination
'platform=macOS,variant=Designed for iPad'
-only-testing:AndariumTests/AutomationHoldTests` with `TEST_RUNNER_`-prefixed
variables and `TEST_RUNNER_ANDARIUM_HOLD_SECONDS`
([`docs/testing.md`](../docs/testing.md#andarium)).

Container `Documents` belongs to the harness (Andarium never deletes foreign
files); `Library/Guest/` and the virtual machines in `Library/Guests/` belong
to Andarium. Local network permission prompts require user interaction
(`run_ios_device_android.py --wait-active`).
