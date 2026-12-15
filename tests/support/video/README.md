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
