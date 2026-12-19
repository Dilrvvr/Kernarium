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

`hardware_lock.hpp` is the lock of the tests that open VideoToolbox sessions,
which the system limits across every process. A test's `main()` takes it before
its first session and holds it until the process ends
(`UML::TestVideoHardwareLock`); the wait is bounded by
`UML_VIDEO_HARDWARE_LOCK_WAIT_SECONDS`, after which the test fails naming the
holder. The lock is an `flock` on a private file (mode 0600, never opened
through a link) in the user's temporary directory, so the kernel frees it with
its holder, and it is one lock per user account: every worktree and `ctest` of
the user shares it, and accounts that must exclude each other name one file in
`UML_VIDEO_HARDWARE_LOCK_FILE`. `uml_video_hardware_tests()` in
`cmake/UmlTesting.cmake` registers the tests that take it, adds the resource
lock for one CTest run and the wait to the test's timeout;
`platform-video-hardware-lock` tests the lock. The hardware users are
`platform-video-decoder`, `platform-video-decoder-recovery`,
`platform-video-encoder`, `platform-video-encoder-packed-rgb-color`,
`platform-video-encoder-recovery`, `platform-video-encoder-jpeg-bound`,
`platform-video-encoder-cache`, `video-encoder-capabilities`,
`virtio-video-encoder-protocol` and `camera-apple-turned-still`.

A test that reaches the encoder's capability discovery also declares
`DiscoverySettledAtExit` (`discovery_settle.hpp`, `UML::TestDiscoverySettle`)
after it takes the lock. After a cache hit the discovery thread of a process
measures the concurrent sessions and nothing joins it; the guard stops the
discovery, as the product does at the end of a run, and waits within a bound for
the thread to end before the process does, so the test ends by returning from
`main()` (an `exit()` there skips the guard). It needs the
encoder's unit-test variant, which the test links itself: a device or camera
library brings the product's encoder in as a dependency, which CMake places
after the test's own libraries, so the variant's symbols are found first.

## Session counter

`session_counter.cpp` builds `uml_test_video_session_counter`, an interposer for
a measurement and not a test: run a test binary with
`DYLD_INSERT_LIBRARIES` set to it and it prints, when the process ends, how many
VideoToolbox compression and decompression sessions the process created. The
scripted host of the encoder discovery tests
(`tests/unit/platform/scripted_encoder_host.hpp`) counts the sessions the same
answers would cost a real host. The cache test depends on the interposer, so a
build of `unit-test-binaries` leaves it beside the test binaries.
