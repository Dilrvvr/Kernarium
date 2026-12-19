# Video decoder fixtures

These synthetic fixtures feed the platform video decoder tests
(`tests/unit/platform/`) and the guest V4L2 probe
(`tests/integration/video/v4l2_decode_probe.cpp`). The file names state each
stream's codec and feature, and the tests that read them state what each checks.

- `.bin` files hold Annex B access units, JPEG images, VP9 frames, or raw
  Annex B streams with no container; `.ivf` files hold multi-frame VP9 clips;
  `.raw` references are tightly packed NV12 or P010 with no row padding.
- The patterns contain no third-party imagery. Multi-picture streams use flat
  gray luma ramps, repeat parameter sets at each random access point, and carry
  no encoder identification strings (H.264 strips SEI type 6).
- The platform test decodes only the profiles, levels and tiers the host's
  capability probe reports, so nothing is advertised that the hardware does
  not decode.

## Synthetic encoder

`synthetic_encoder.hpp` is a `uml::platform::VideoEncoder` that wraps each raw
frame in a small Annex B or JFIF unit naming the frame. The Virtio video encoder
device tests link it as `UML::TestSyntheticEncoder`; no production target does.

## Hardware lock

`hardware_lock.hpp` is the machine-wide lock of the tests that open VideoToolbox
sessions, which the system limits across every process. A test's `main()` takes
it before its first session and holds it until the process ends
(`UML::TestVideoHardwareLock`); the wait is bounded by
`UML_VIDEO_HARDWARE_LOCK_WAIT_SECONDS`, after which the test fails naming the
holder. The lock is an `flock` on a file in the user's temporary directory, so
the kernel frees it with its holder. `uml_video_hardware_tests()` in
`cmake/UmlTesting.cmake` registers the tests that take it and adds the
resource lock for one CTest run; `platform-video-hardware-lock` tests the lock.
The hardware users are `platform-video-decoder`,
`platform-video-decoder-recovery`, `platform-video-encoder`,
`platform-video-encoder-packed-rgb-color`, `platform-video-encoder-recovery`,
`platform-video-encoder-jpeg-bound`, `platform-video-encoder-cache`,
`video-encoder-capabilities`, `virtio-video-encoder-protocol` and
`camera-apple-turned-still`.
