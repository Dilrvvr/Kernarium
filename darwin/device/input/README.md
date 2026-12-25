# Virtio input

`darwin/device/input/virtio` is the host end of the guest's Virtio-input devices
(device ID 18) over the common vhost-user transport. `darwin/device/input/vnc`
turns a VNC client's keys and pointer into events for the touchscreen and the
side-key keyboard.

## Devices

Each device has a permanent identity (`BUS_VIRTUAL`, vendor `1af4`, product,
name and `uniq` serial) and additive-only event bitmaps, because Android keys
keyboard layouts and settings to them (`virtio_input_device.cpp`):

| Kind | Product | Name | Serial |
|---|---|---|---|
| touchscreen | 0001 | Kernarium Touchscreen | `kernarium-touch-0` |
| side keys | 0002 | Kernarium Keyboard | `kernarium-keyboard-0` |
| hardware keyboard | 0003 | Kernarium Hardware Keyboard | `kernarium-hardware-keyboard-0` |
| mouse | 0004 | Kernarium Mouse | `kernarium-mouse-0` |
| pointer | 0005 | Kernarium Pointer | `kernarium-pointer-0` |
| stylus | 0006 | Kernarium Stylus | `kernarium-stylus-0` |

- The pointer is the mouse's absolute half (`BTN_TOOL_MOUSE` with absolute
  positions scaled uniformly onto the display); the hardware keyboard maps HID
  usages without key repeat (Android repeats keys and owns the layout);
  `LED_MISC` on the mouse signals Android pointer capture.
- Side keys advertise `SW_CAMERA_LENS_COVER` only when stated before boot
  (`EventQueue::setSwitch`), reporting it first and after every reset as
  Android's hardware camera privacy switch
  ([`darwin/device/camera`](../camera/README.md)).

## Stylus

The stylus is a direct pen tablet (`INPUT_PROP_DIRECT`): `BTN_TOOL_PEN` and
`BTN_TOOL_RUBBER`, `BTN_TOUCH`, `BTN_STYLUS`, a position over the touchscreen's
range, pressure, tilt and hover distance. A run has it only when its boot
request asks (`kernarium_runtime_boot.stylus`, runtime API 58), and it is the
last device a run appends, so no other device's index moves. A run without it
keeps its device list, kernel command line and device configurations
unchanged.

- `kernarium_runtime_send_stylus` turns each sample into one whole report
  (`virtio/stylus.hpp` states the encoding); it keeps no state, never wakes a
  suspended guest, and does nothing before the guest runs or without the flag.
  A contact always carries exactly one tool. A tip-up ends the tip alone: a lift
  into a live hover keeps the tool (proximity) and a held squeeze (the button),
  and only proximity-out, or a forced release (a device reset, a pause, a
  display change, the application leaving the front), ends the tool, the tip
  and the button together.
- The queue starts with a neutral report (every key up, pressure and distance
  0), and leads with it again after every reset and every resumed ring
  (`VhostUserDevice::ringEnabledAgain`), so a contact the guest held when its
  state was lost does not stay down. Overflow drops a report whole and
  releases what the guest holds (`HeldInput`).
- Android classifies the device as an internal direct touchscreen with a
  stylus, so its own rule applies: finger input in a window is dropped while
  the stylus hovers or touches there. The handoff between the Pencil and a
  finger is ordered only within each device, since Android reads the two
  devices separately: when Android is running behind, a finger touch that lands
  just after the Pencil leaves can be ignored, and one that ends just before the
  Pencil comes near can be cancelled, in that window only.
- A Linux guest's libinput sees a tablet tool. It reports no tip for a
  contact at a very low raw pressure, which is a hover at distance 0 to it, and
  takes a hover that stops moving for a short time as the tool leaving.

## Connected state

The hardware keyboard, mouse and pointer exist from boot, in an Android guest
and in an x86-64 Linux guest (the arm64 Linux runtime has none and answers
`-ENODEV`), and are plugged and unplugged dynamically
(`EventQueue::Attachment::pluggable`); the mouse and pointer are plugged
together as one mouse. An x86-64 guest's image ignores the absolute pointer, so
its applications use the relative mouse alone.

- A device advertises its event bitmaps only while plugged and probed, and
  raises configuration changes only for visible transitions.
- Unplugging first sends releases for every held key, button and pointer
  contact; input for an unplugged device is dropped.
- Input arriving while a plugged device awaits the driver's registration notice
  ([`kernel/common/input`](../../../kernel/common/input/README.md)) waits in a
  bounded hold (`EventQueue::heldEventLimit`); overflow drops held input and
  resets host tracking until registration. A kernel without the driver change
  never registers a plugged device.
- The keyboard's keys wait in the same hold for `EventQueue::readerSettle`
  after the notice too, because a guest's readers open a new event node only
  after the driver has registered it; an unplug meanwhile drops them.
- Queue overflow drops a report whole and sends one synthetic release for all
  held keys and contacts (`HeldInput`) on the next accepted report or drain.
- Only key/button presses and whole wheel detents wake a suspended guest;
  motion and releases never do.
- `HardwareInput::setStatusCallback` reports lock LEDs, pointer capture, and
  driver registration changes; `RegistrationSummary` maps these to the
  runtime's `KERNARIUM_RUNTIME_INPUT_STATUS_KEYBOARD_REGISTERED` and
  `_POINTER_REGISTERED` notices.

## macOS launcher

`--hardware-input` (requiring `--gpu` with a VNC or native display) exposes the
Andarium input device set, auto-plugging keyboard/mouse on first input and
logging state changes to stderr (`hardware_input_bridge.hpp`).

`--input-script=PATH` exists only in the `-input-test` launchers (CMake
`UML_STYLUS_TEST_LAUNCHERS`); it drives the stylus and the touchscreen from a
timed script that restarts when `PATH.start` is written (`virtio/script.hpp`
states the grammar). The product launchers refuse it.

## Testing

`ctest -R '^virtio-input-'` and `kernarium-stylus` (unit),
`run_launcher_refusals.py` (launcher option checks), and `guest-hardware-input`
(integration). The host's handling of an Apple Pencil in a real guest is the
opt-in hosted suite `AndariumTests/StylusGuestTests`
(`ANDARIUM_STYLUS_TESTS=1`, Debug builds).
