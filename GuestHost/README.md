# GuestHost

GuestHost is the iOS source shared by [Kernarium](../Kernarium/README.md),
[Andarium](../Andarium/README.md) and Deckarium (its own repository, checked
out at the ignored `Deckarium/`): hosting a guest on a Kernarium runtime framework, presenting its display,
routing input, managing shader caches, the JIT's executable-memory request, and
handling shared lifecycle and storage rules.

`Sources/` and `UI/` compile directly into each application module as
synchronized folders (so types stay `internal` and `@testable import` reaches
them) rather than a Swift package, because the loader is Objective-C++ over the
runtime header. `Sources/` is what needs the runtime or a live host service:
the loader, the display and its input, shader caches and system adapters.
Kernarium, Andarium and Deckarium compile it; the Simulator preview targets
(`AndariumPreview`, `DeckariumPreview`) do not. `UI/` is the runtime-free
SwiftUI and UIKit views and window helpers that those three applications and
both previews compile, so a screen shared by an application and its preview
lives there. A file there names no runtime, loader, shader cache or live
adapter, and compiles in the applications' Swift 5 mode and the previews'
Swift 6 mode. Pure platform-independent logic lives in the
`Core/` Swift package (`GuestHostCore`, tested with `swift test` /
`guest-host-core`), which includes the JIT request (`Jit/`: the request,
answer and status, the call to StikDebug (`StikDebugLive.swift`) with its
bounded wait, the debugger gate, and the coordinator that prepares the memory
off the main thread and decides what a start does). Each application supplies
its console prefix and engine name. Each application owns its JIT display text.
A build that defines `NO_JIT` (Andarium's AltStore configuration) leaves out the
call to StikDebug and the display frame wait; the package's `Jit/` sources stay.
The coordinator also owns the start's question and the remembered choice.
Andarium and Deckarium wait for a frame of the presenting window before launch
preparation and again after publishing the preparing state. Each wait has a
short deadline for an unavailable or inactive display.
In a hosted run, the StikDebug request uses the host application's bundle
identifier as the return destination and skips the scheme query, which
depends on the host's Info.plist.

Applications configure Mesa's disk shader cache at launch, before loading a
runtime or creating views. The cache lives below the application's cache
directory and Mesa bounds it. Metal's cache has a separate index limit.

The core package also owns the shared Linux key codes, pointer capture and
session gesture policy, and the gamepad relay and haptics model.
`GuestHostCoreTestSupport` supplies JIT fakes and gamepad relay and haptics
fixtures to package and hosted tests. In a hosted run the test-support
framework uses the application's `GuestHostCore` framework. Shared xcconfigs
live in `Config/` (`Signing.xcconfig`, `Update.xcconfig`).

## Home and start

GuestHostCore owns display choices, capacity stops, ruler thinning, console
line framing, slow-start timing, run report layout, memory entitlement
notices and the acknowledgements resource model. Each app provides its boot
markers, storage policy, report reasons and localized words.
`Sources/GuestHostDeviceProbe.swift` reads the loader's memory entitlements
and checks the graphics requirement. `UI/` provides the ruler, storage
panel, usage bar and acknowledgement pages.

## Console output

The loader's legacy handler delivers each chunk on the main queue without
loss. The opt-in relay can tap the full stream on the runtime's console
thread and coalesce main-queue delivery with a byte limit and a loss count.
Registration changes and explicit boundaries discard pending bounded data.
An in-place restart keeps the previous boot's pending batch and its loss count
ahead of the next boot's batch. If several restarts outpace delivery, the relay
keeps the oldest waiting restart batch and discards intervening tails.
Both opt-in callbacks carry the console epoch, which also changes at an
in-place runtime restart, so scanners need not infer boot boundaries from
main-queue notification order.

## Session readings

GuestHostCore owns the guest statistics and HUD placement rules, the graphics
refusal notice policy, and the edge controls' idle fade and preference.
`Sources/GuestReadings.swift` reads statistics, guest memory and graphics
memory on one serial queue and provides the refusal polling loop. Each app
decides when it wants readings and supplies its own preference keys and
display text. The capsule, sparkline and bars live in `UI/`.

## Update notice

Sideloaded Release builds check a maker-hosted AltStore-format JSON source
(extended with a `kernariumUpdates` block carrying format version and per-build
release pages). Shared logic lives in `Core/Sources/GuestHostCore/Update/` and
shared views in `UI/UpdateNoticeViews.swift`; each application supplies
its original `UpdateAppIdentifier` (`Info.plist`, preserved across re-signing
by sideloading tools), name, check timing and Home card. The words follow
the application bundle's selected localization.

- **Untrusted input and link policy.** Plain UTF-8 JSON only (`UpdateFile`);
  invalid entries are skipped individually, and only a higher build matching
  the device's iOS range is offered. Every shown sentence is the application's
  own. Links must be `https` on the source host or an allowlisted host in
  `UpdateLinkHosts` (`UpdateLinkPolicy`); sideloading app links use fixed
  templates, never URLs from the file.
- **Privacy-preserving fetch.** At most one `GET` per 24 hours via an ephemeral
  session (no cookies, cache, credentials or conditional headers; fixed
  `User-Agent` and `Accept-Language`; `https`-only including redirects),
  skipped under Low Data Mode (`UpdateReader`, `UpdateStore`). Any response
  consumes the day before decoding, and stored records are re-validated on load.
- **Configuration.** Host, path and allowed link hosts come from the ignored
  `Config/Update.local.xcconfig` (copied from its `.example`, mapped by
  `Config/Update.xcconfig`) in Release builds only. Non-Release builds and
  forks without it make no request and show no notice.

## Signing

Both projects include `Config/Signing.xcconfig`, which names no team. Put your
Apple Developer team in the ignored `Config/Signing.local.xcconfig`:

```sh
cp GuestHost/Config/Signing.local.xcconfig.example GuestHost/Config/Signing.local.xcconfig
# then set DEVELOPMENT_TEAM in it
```

Without it, Simulator builds succeed unsigned and device builds fail with
Xcode's missing-team error. Never set the team in Xcode's Signing &
Capabilities editor (which modifies the tracked project). Each worktree needs
its own copy. `Kernarium/scripts/audio-interrupter.py` reads the same file (or
`UML_DEVELOPMENT_TEAM`). `repository-environment-portability` rejects tracked
team IDs.

## Rules

- **Touch and accessibility.** The display follows its window's scene for
  interactive resizing, unless the application gives it a `fixedDisplaySize`:
  the guest's resolution is then fixed, the display draws into a drawable of
  that size, reports its first layout once, and a turn, a Split View or a
  window resize starts no resize hold and reports no geometry. It forwards up to ten simultaneous
  contacts (`GuestInput.swift`). Cancelled contacts (`touchesCancelled`, mode
  change, view leaving window) call `cancel_touch` rather than lifting so no
  tap or click fires
  ([`Kernarium/README.md`](../Kernarium/README.md#devices-and-display)).
  Applications may supply `touchDidBegin` and `GuestDisplayAccessibility`
  (one VoiceOver child element, which yields to the application's views over
  the display, or a direct-touch one with `allowsDirectInteraction` and
  `silentOnTouch` so gestures reach a guest screen reader, whose frame keeps
  clear of them; it may carry one VoiceOver action, and keep the touches that
  begin on it from the guest); Kernarium passes neither.
  The application answers where those views are (`accessibilityCovers`, asked
  each time VoiceOver wants to know): iOS 26's public hit test finds the display
  under SwiftUI's views too, so it cannot tell.
- **Game controllers.** `GuestGameControllers` connects iOS controllers to the
  guest HID relay. `GuestHapticsPlayer.swift` turns the core's haptic shapes
  into Core Haptics patterns for playback. The application supplies the run
  and foreground state and chooses whether to take system gestures.
  `XboxProfile` emits the real Bluetooth Xbox Wireless Controller
  (`045e:0b13`) 17-byte input report with 15 contiguous Button Page slots
  (`0x09:0x01`–`0x0f`, keeping unused `BTN_C` and `BTN_Z` slots 3 and 6 as
  `Data, Variable` zero bits so SDL's HIDAPI parser accepts the descriptor
  and matches real hardware), digital L2/R2 on slots 9 and 10, Consumer
  Record (`0x0c:0x00b2`) in byte 16, and Output Report 3 for rumble.
- **Hosting controller.** `GuestHostingController` backs the guest display in
  black and applies the application's pointer lock and edge deferral to its
  scene. The application owns orientation and when those preferences apply.
- **Hardware input.** `GuestHardwareInputRuntime.swift` connects the system's
  keyboard and mouse to the runtime. Keyboard (HID Keyboard/Keypad usages) and
  system pointer routing (`GuestHardwareInput.swift`) are active only when an
  application supplies `hardwareInput`. The on-screen text path can be used
  alongside hardware input without giving up hardware focus when the keyboard
  hides. A Delete held on the software keyboard repeats. Before its caret the
  software keyboard sees only what it typed since it opened or the guest's
  caret may last have moved (Return, Tab, a touch, a hardware key), so a word
  typed by sliding starts with no space there. Curly quotes, long dashes, the
  ellipsis and the non-breaking spaces are typed as their ASCII forms; other
  characters a US keyboard lacks are dropped.
  Where the runtime has no hardware input (Kernarium's arm64 Linux
  guest), `hardwareFocus` still makes the text display the first responder with
  its software keyboard closed, and the keys reach the guest as typed
  characters. Pointer touches remain mouse or finger for their lifetime, the system
  pointer hides only over the display, and focus/scene loss releases all held
  keys and buttons.
- **Apple Pencil.** An application that supplies a `GuestStylusState`
  (`GuestStylusRuntime.swift`; both applications, on an iPad only and not on
  the iPad app running on a Mac or a Vision Pro: `GuestApplicationHost`) routes
  the Pencil's touch, hover, double tap and squeeze to the guest's stylus
  (`send_stylus`,
  [`darwin/device/input/README.md`](../darwin/device/input/README.md#stylus));
  fingers stay touches. One view owns the Pencil at a time, and a lost owner,
  pause, resign, display change or change of how the view maps onto the display
  ends what it held with the neutral report; the Pencil reaches the guest again
  only when the application is active, the guest's input is running and
  nothing covers the display (`GuestStylusAdmission`; Kernarium's serial
  console does).
  An in-display hover ends on exit, scene deactivation, a display transition,
  or when Pencil hover callbacks go silent, including after a lift into hover.
  A lift sends the touch's own last point as a contact sample first only when
  the previous send returned at least `GuestStylusState.liftSampleSpacing`
  before: UIKit often ends a touch in the turn of its last move, and the
  guest, which stamps each report as it arrives, would read the pair as a fling
  from a pen at rest. In that turn the lift is where the last report was.
  The state machine is `Core/Sources/GuestHostCore/GuestStylus.swift`. Debug
  builds can feed it from a timed script (`KERNARIUM_STYLUS_SCRIPT`,
  `GuestStylusScriptSource.swift`) for Simulator and device checks; Release
  builds contain none of it.
- **Boundaries and build settings.** Files here depend only on system
  frameworks and the runtime header, never on application views, settings or
  product text. Every application must keep matching Swift settings (Swift 5
  language mode, main-actor default isolation, approachable concurrency).
  `GuestPictureInPicture` lives here while background policy stays in each
  application; a build that defines `NO_BACKGROUND_MODES` (Andarium's AltStore
  configuration) compiles the file to nothing, so that it imports no AVKit.
- **Validation.** Any change here affects every application that compiles
  it; build and test each. `guesthost-ui-folder` holds that each application
  and preview target takes `UI/` as a whole folder and no preview takes
  anything of `Sources/`.
