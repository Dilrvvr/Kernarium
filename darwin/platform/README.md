# Platform video encoder

`video_encoder.hpp` is the platform's hardware video encoder interface; nothing
in it names VideoToolbox, V4L2 or the Virtio wire. The Apple backend
(`apple/video_encoder*.{mm,hpp}`) builds as `UML::VideoEncoder` for macOS, iOS
device and iOS Simulator using public VideoToolbox APIs only. The
[Virtio encoder device](../device/video/README.md#encoder-device-id-30) maps
this interface to the wire. The decoder counterpart is `video_decoder.hpp`
(`UML::VideoDecoder`).

## Discovery

`videoEncodeCapabilities()` publishes only profiles, input layouts, sizes and
rate-control modes proven by an actual encode on the host (`apple/video_encoder_discovery.mm`),
at or above `kVideoEncodeMinimumSide`, excluding profiles no guest API can name
(`video_encoder.hpp`). `prepareVideoEncodeCapabilities()` probes on a dedicated
thread; the first query waits for it, and a host that proves nothing reports no
encoder.

Unanswered probes (busy/lost hardware, timeout) are retried and are not treated
as refusals; a discovery with unanswered probes is incomplete and never cached,
and later queries may re-run discovery within bounded retries. Complete results
cache as JSON keyed by host model, OS build and format revision
(`UML_VIDEO_ENCODE_CACHE`; empty disables). A process's published capability
set never shrinks, and concurrent session counts below the probe ceiling are
re-measured once in the background without lowering cached counts.

The discovery thread opens hardware sessions (up to sixteen at once after a cache
hit) and nothing joins it, so a process ends it first:
`settleVideoEncodeDiscovery(bound)` stops it at its next probe, starts none again
for the rest of the process, and waits at most `bound` for the one in flight,
which ends by its own deadline. What it cut short is neither cached nor
published. It makes no discovery that did not exist.

## Sessions

Hardware is required. Callers write frames into the session's pixel-buffer pool
(`acquireFrame()`) with no second copy, and every submitted frame is answered
exactly once.

- **Output and B-frames:** Annex B in decode order with parameter sets per
  settings; B-frames use a single pattern when requested at or above the
  discovered run, otherwise none.
- **Levels:** streams state at least the requested level and the lowest level
  fitting their size, frame rate and bit rate, lowering VideoToolbox's choice
  only where provably valid (`apple/video_encoder_levels.hpp`). `update()` does
  not restate the level.
- **Input and colour:** `rgba` swaps R/B into `bgra` on submit, and full-range
  RGB is converted by the platform because VideoToolbox converts RGB to video
  range only; `VideoEncodeColor` attaches to buffers and VUI independently.
- **Rate control:** the standard real-time encoder is default; the platform
  selects the low-latency encoder only for temporal layers or per-frame-type QP.
  `update()` applies bitrate/frame-rate changes live and replaces the session
  at a key frame on quality/QP-bound changes.

## Errors and recovery

`configure()` returns `invalid`, `unsupported`, `exhausted` or `failed`. A
system-revoked session rebuilds at the same settings and re-encodes unanswered
frames starting with a key frame; a second loss with no intervening output ends
the stream with errors until `reset()`.

## Tests

`platform-video-encoder-bitstream` and `platform-video-encoder-discovery` need
no hardware. The tests that open hardware video sessions (the encoder tests,
the two decoder tests and the other hardware users listed in
[`tests/support/video`](../../tests/support/video/README.md)) take turns: the
`video-encoder-hardware` resource lock within a CTest run, and the lock file of
the user account their `main()` takes across the runs of every worktree on the
host.
`platform-video-encoder-cache` discovers on the host once; its other cases run
the product's cache reader and writer over a scripted host
(`platform-video-encoder-cache-stand-in` runs all of them without a session),
and a test that reaches the discovery waits for its thread before it exits.
`Kernarium/KernariumTests/HostVideoEncoderTests.mm` checks the same on iPad.

# Platform camera

`camera.hpp` is the platform's camera interface; nothing in it names
AVFoundation, V4L2 or the Virtio wire. `UML::AppleCamera`
(`apple/camera_capture.mm`) implements it for macOS, iOS device and iOS
Simulator, and `camera_authorization.hpp` handles system permission.

- **Discovery** (`cameras()`, `concurrentSets()`) requires no authorization and
  never prompts; an Objective-C exception returns no cameras and logs one line.
  Camera ordering is stable; iOS 27.1 foldable device types are gated by
  availability; front cameras publish no flash. On iOS `sensorOrientation` is
  the portrait mounting angle (0 on macOS and Vision Pro) and frames/stills
  deliver unmirrored in that orientation. Built-in front cameras are presented
  at 270° (turning frames half around and encoding stills via
  `apple/turned_still.hpp` in sRGB hardware JPEG, refusing unturnable or Bayer
  stills, and mapping 3A regions back); square dynamic-aspect formats are pinned
  to 4:3/3:4 per admission (`photo_dimensions.hpp`, `RatioPins`). Zoom ranges
  always contain 1.0 (`zoomRatioScale`, `recommendedZoomMaximum`/`maximumZoom`).
- **Sessions and rates.** `openSession()` requires system authorization and is
  the only call that lights the capture indicator. A session is one
  `AVCaptureMultiCamSession` (iOS) or `AVCaptureSession` (macOS) delivering
  full-range NV12 frames. Each camera runs in one anchor format chosen once
  (`photo_dimensions.hpp`); admission and resize are transactional with full
  device-state rollback (`camera_capture.mm`, `StreamCache`), and multi-camera
  sessions require `multiCamera` anchors. Offered rates are whole numbers up to
  30 fps (`rateSettingFor`).
- **Controls and stills.** Zoom (virtual) cameras accept automatic 3A only. On
  iOS, stabilization chooses low-latency, then standard, else none
  (`video_stabilization.hpp`), never automatic. Stills capture JPEG, Bayer
  (carrying DNG colour data via `dng_color.hpp`), or both, at exact requested
  anchor sizes (excluding 24 MP deferred proxies); failures report structured
  reasons (`camera_still_failure.hpp`). While a video is stabilized the host
  takes a JPEG still's pixels, which may be a crop, and scales and encodes them
  to the size asked (`apple/turned_still.hpp`); Bayer stills are not scaled.
  Still exposure comes from Exif/DNG (`still_exposure.hpp`), with missing or
  implausible values reported as zero.
  Each setting is written to the device alone, so one the device refuses costs
  no other; a camera states the sensitivity and exposure range of its anchor
  format (a longest exposure at most a tenth of a percent above a whole frame
  rate's interval as that interval), and a manual exposure is brought within the
  running format's range.
  A bias under a lock moves the locked exposure. A camera with manual exposure
  writes it as a custom exposure, sensitivity first, within the format's and
  the frame's limits, and unlocks to automatic with that bias. A camera without
  leaves the bias to the device, and its lock settles once the readings have
  moved by it, or have stayed short of it for a second. A region alone under a
  lock is no write. A lock written before the camera states an exposure is
  written once it does, and a camera opened again takes its lock anew. A stream
  whose exposure is not manual runs at its own frame, also after a long manual
  exposure.
  One tracker (`exposure_control.hpp`) states the exposure of the frames and
  the photos: frames before a changed exposure applies are searching at any
  age, a manual exposure is the one asked from the frame it applies at, a lock
  holds the exposure it settled at until the next write, and a photo is read
  from the write it was captured under (its own where a newer write is not
  yet answered, or where it was taken before the lock latched and states
  another exposure); a write that is not answered ends its wait after a bound
  that grows with the exposure and the frame duration, and states what the
  device holds. The first frames of a video that starts are held back while a
  manual exposure is not in them, to the same bound and never so long that the
  stand-ins come first; frames of a running video
  and of a start with no manual exposure are not held, and the device layer's
  wait for a first picture covers the hold. The same bound ends a device's flag
  that it is adjusting its exposure or white balance, where its readings stay at
  rest: within a few percent of the first of their run for 100 ms. An automatic
  exposure is not at rest in the 200 ms after a write that follows another (from
  the time the device applies it), nor in the first 200 ms of delivered frames
  after the camera is opened, its streams are configured anew (a change of the
  rate alone is none) or its torch is switched, and a lock that a bias moves is
  waited for longer, since a phone ramps over seconds. A metering region
  written alone starts that wait afresh, but in a run of such writes less than
  600 ms apart the third and later do so only a second and a half after the
  last wait began, so that an application that follows a subject is not left
  searching;
  the device is told every region. A photo of an
  automatic exposure is searching while the preview is. A frame
  duration that cuts a manual exposure short releases the time asked. The
  tracker lives exactly as long as the camera's input is in the session, and
  an admission that adds the input or the video output writes the applied
  settings again (`settingsWrittenAgain`). The torch is lit at the
  brightest level the system allows and is reported fired while it is active.
- **Interruptions and recovery.** System interruptions deliver events without
  stopping the session; system pressure caps frame rates (20 fps serious, 15 fps
  critical). A runtime error restarts once; both restart and interruption end
  run anchor recovery (`recoverAnchors`), dropping pre-repair samples on the
  session's capture clock (`RepairBoundary`) before announcing `resumed`. A
  refused repair is terminal (`failed`, `RecoveryLatch`).
- **Transforms and synthetic camera.** `nv12_transform.hpp` provides portable
  and Apple-accelerated (`apple/accelerated_nv12.hpp`) NV12 crop/rotate/scale.
  `UML::SyntheticCamera` (`synthetic_camera/`) is a non-hardware camera with
  phone/tablet/laptop profiles, multi-camera budget, deterministic chart marker
  (`decodeChartMarker`), stills, manual clock, and pipe-driven interruptions
  (`UML_SYNTHETIC_CAMERA_CONTROL`); it is never a real camera. The test-only
  `uml-darwin-android17-edge-test` launcher also reads
  `UML_BACKGROUND_EDGE_CONTROL` to simulate app background transitions
  (`android-camera-video-leave`).

Tests: `camera-frame-transform`, `camera-dng-color`, `camera-key-path-observer`,
`camera-discovery-unavailable-call`, `camera-synthetic` and
`camera-apple-discovery`. Apple capture sessions are never run in automated
tests because a test must never capture from a real camera.
