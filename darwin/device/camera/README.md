# Virtio camera

`UML::CameraDevice` serves the host's cameras to a guest over the Virtio video
camera wire ([`kernel/common/video`](../../../kernel/common/video/README.md),
device ID `cameraDeviceId`) using the common vhost-user transport and
`UML::VideoGuestBuffers`. It runs against a caller-supplied
`darwin/platform/camera.hpp` backend (AVFoundation on Apple hosts, or the
synthetic camera in tests and synthetic launcher runs) and links no capture
backend itself.

`makeInProcessCameraService()` runs it on one transport thread, configured per
launch with a `CameraMode`, `CameraTier`, and `CameraDeviceOptions`.

## Contract

- **Modes.** Live mode opens a platform capture session on demand (queued video
  buffer, still, or torch) and closes it when idle; ungranted host permission
  behaves as an interrupted live session. Blocked mode never calls
  `Camera::openSession` (so the host capture indicator cannot light), sets
  `VIRTIO_VIDEO_CAMERA_SESSION_F_BLOCKED`, completes video buffers black on its
  own timer, fails stills, and notifies `onState` (`blockedInUse` / `idle`)
  while a guest app has a camera open.
- **Cameras and concurrency.** Wire order is primary back (wide, else ultra
  wide, else telephoto), front (wide lens on multi-front iPads), remaining back
  lenses, then external cameras (up to 8); no virtual zoom camera is published.
  Up to two cameras run concurrently when permitted by platform multi-camera
  sets (`CameraUse::streams`), prioritizing primary back + front. Zoom ranges
  start at 1.0 up to the anchor format's recommended ceiling; sensor size and
  focal length reflect the camera's field of view (and physical focal length
  once calibrated); a picture's metadata states that same focal length, not the
  platform's own. A camera that has no RAW still states a pixel array of the
  area of its largest (limited) photo or video size, in the sensor's shape, and
  at least as wide and as tall as any photo or video size; where that makes the
  array smaller than the sensor's, the zoom is also stated no higher than the
  array's shorter side over 32 pixels (`maximumZoomOfPixelArray`): a smaller
  crop region comes back from the camera service and the HAL off by more than
  the 5 percent the CTS accepts. A camera arranged again keeps that cap.
- **Sensitivity.** A camera is stated with the sensitivity range of its anchor
  format, widened to hold 100 as the camera HAL states it; every frame's and
  photo's metadata (`metaOf`) holds its sensitivity within that range
  (`sensitivityWithinRange`), whatever the platform read, except that a
  reading of 0 (the platform read none) stays 0.
- **Tiers and memory.** Small tier caps sessions at 1080p video, 12 MP stills
  and 4 buffers; large tier is 4K, 48 MP and 6 buffers (`camera_tiers.hpp`).
  Hosts are currently capped at `largestOfferedTier` (small); front stills are
  always capped at `frontStillMaximumPixels`. Live sessions reserve host memory
  outside guest RAM (`CameraUse`, `liveCameraReserveMiB`) deducted from the GPU
  pool via `composeCameras` / `plan_camera_reserve`; where the host encodes
  stills and no lens takes a RAW, stills count at the largest size the cameras
  offer. Later boots stay within the first boot's reservation
  (`composeCamerasWithin`), and blocked sessions reserve nothing. The device
  enforces concurrent camera and still admission bounds
  (`stillAdmissionBytes`); oversized stills fail before copy.
- **Frames and stabilization.** Video buffers are NV12 BT.709 full range at
  `raw_pitch.hpp` pitch, centred-cropped, rotated and scaled through
  `Camera::makeFrameTransformer()` ([`darwin/platform`](../../platform/README.md)),
  applying built-in front `presentationTurn` (180 degrees) in the same pass.
  Requested stabilization maps to low-latency, else standard, never iOS
  automatic (whose preview lag exceeds a second), applied before video starts
  so initial frames have the final crop.
- **Stills.** JPEG buffers reserve an in-place Exif APP1 gap (`jpeg_gap.hpp`),
  truncated at EOI and verified against configured dimensions; RAW buffers hold
  16-bit rows. Grouped captures (`GROUP_MORE`) and pending stills enforce
  delivery timeouts (`camera_device.cpp`). Hosts listing capture formats run
  each camera in one anchor format (`photo_dimensions.hpp`, rate capped at 30
  fps) so every offered stream and still can run; concurrency is dropped if
  multi-camera formats cannot match the anchor's best offer. Non-interruption
  still failures and platform camera presentation details report via
  `onStillFailure` and `onCameraPresentation` for the session record. A photo
  with the exposure locked or set is taken without the platform's multi-frame
  processing, which would take an exposure of its own.
- **Metadata, interruptions and lost video.** Meta streams emit one
  `virtio_video_camera_meta` per exposure (including black frames), using zero
  for unknown optical/exposure fields. Blocked, resuming and interrupted
  streams deliver timed black frames and report transitions once
  (`CAMERA_INTERRUPTED`/`CAMERA_UNAVAILABLE`, `CAMERA_RESUMED`/`CAMERA_AVAILABLE`),
  dropping pre-boundary stale frames by inbox serial. A capture that only starts
  (no interruption, no earlier failure) delivers no black stand-in until its
  first real frame or 1.5 s, so the guest's first picture is a real one; a
  manual exposure's wait adds to that, and the stand-ins begin 3 s after the
  start at the latest (an exposure of half a second or more on top). A
  change of the rate alone of a capture that delivers is one platform start: the
  settings are not applied again and no stand-in is given. The age the guest
  gets with a picture never makes its stamp earlier than the camera's previous
  picture's. Entering the background
  (`interruptedInBackground`) with a video stream open marks that camera's
  video lost—delivering an interrupted meta record then failing video buffers
  until the guest closes all video streams on that camera. `BackgroundVideo`
  (`holdAfterVideoEnds`, `background_video.hpp`) lets the host end guest video
  and wait within its edge budget before holding the GPU request gate.
- **Video mode, suspend and reset.** `onVideoMode` reports when a live,
  uninterrupted camera streams with stabilization requested so the host can
  open microphone standby before recording
  ([`darwin/device/audio`](../audio/README.md#microphone)). The event queue
  never holds a buffer; deferred stream requests survive ring disable/enable
  across guest suspend (`keepsDeferredRequestsWhileDisabled()`). Device reset
  drops all streams, groups, pending events and control state.
- **Calibration and controls.** RAW is offered only for lenses with stored
  colour data (`CalibrationStore`, per host model and lens). A lens's first
  unit-zoom still takes a courtesy Bayer still to populate the store for
  subsequent boots; Bayer failure does not fail the JPEG. Controls are
  camera-scoped and applied atomically (`camera_controls.cpp`). A frame's flash
  state is ready with a flash, partial while a torch the guest asked for is not
  yet lit in the frame, and fired once the frame shows it lit. An autofocus stop
  (`AUTO_FOCUS_STOP`) holds the lens where it is.

## Launcher

The macOS launcher enables the device with `--camera=` (appended last among
Virtio devices so earlier indices do not shift; options are defined in
`darwin/app/macos/main.cpp`), using `UML::CameraSource`. The `host` source
requires prior system camera permission and refuses to start without prompting
if ungranted.

## Layout

Android images carry a closed set of camera layouts passed via
`androidboot.product.vendor.sku` (`camera_layout.hpp`;
`android/lineage-24/tools/camera_layouts.py` owns the set). `composeLayout()`
selects the best matching layout (or nearest fallback) from discovery alone
without requesting permission or opening a session, re-composed on each boot so
newly learned RAW calibration takes effect on restart. Release command lines
may not set the SKU. Blocked sessions with cameras advertise
`SW_CAMERA_LENS_COVER` on the side-key input device (`lensCoverAdvertised()`);
layout `none` omits the camera device.

## Orientation

When the host owns rotation (an iPad window), the guest display stays at
rotation 0 while the device body turns clockwise by `turn` (0, 90, 180 or 270
degrees). At boot, `SENSOR_ORIENTATION` is adjusted from each camera's base
orientation (`camera_orientation.hpp`: back `base + turn`, front `base - turn`,
external unchanged; built-in front base is 270 via 180-degree
`presentationTurn`, with metering and focus regions mapped back through it).
Post-boot turns reach the guest only via automatic `ROTATE_AND_CROP`
(`CameraDeviceOptions::automaticRotation`).

## Tests

Unit: `camera-controls`, `camera-description`, `camera-jpeg-gap`,
`camera-calibration`, `camera-apple-turned-still`, `camera-orientation`,
`camera-layout`, `camera-source`, `camera-device` (synthetic backend), and
`camera-held-requests`. The AVFoundation capture backend itself is not run by
automated tests.
