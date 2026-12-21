# Virtio video decoder

`UML::VideoDevice` exposes a stateful V4L2 decoder through Virtio device 31
over the common vhost-user transport. It owns command validation, stream state,
guest buffer mappings and completion events; decoding belongs to
`UML::VideoDecoder` in the platform layer (VideoToolbox hardware decode, no GPU
context required). Encoding is a separate device, ID 30, described
[below](#encoder-device-id-30).

macOS enables the decoder with `--video`; Kernarium supplies it when hardware
decoding is available. The guest driver creates `/dev/video0` (and the Steam
image aliases `/dev/video-dec0` for CEF). The wire contract is in
[`../../../kernel/common/video/README.md`](../../../kernel/common/video/README.md).

## Decoder contract

- **Codecs and formats.** Advertises platform-supported H.264, HEVC, VP9
  (registered via VideoToolbox supplemental decode from iOS 26.2) and JPEG
  profiles within advertised platform size/level limits (`video_decoder.mm`).
  Decoded frames copy into NV12, YUV420, P010, or packed BGRA buffers at the
  pitch in `raw_pitch.hpp`; 10-bit streams narrow with rounding to 8-bit
  capture formats.
- **Capture format and shared memory.** Clients choose capture format after the
  source-change event; mid-stream changes take effect at the next random-access
  point. `VIRTIO_VIDEO_F_RESOURCE_SHM_REGION` is offered only when given a
  Virtio-GPU shared-memory index, and buffers whose blob is gone complete with
  an error.
- **Order and seek.** H.264 and HEVC output is reordered to display order
  (except H.264 field pictures, which leave in decode order); VP9 and JPEG
  leave as decoded. Capture `min_buffers` reflects stream reorder depth
  (`virtio_video_device.cpp`). Coded-queue `QUEUE_CLEAR` drops pictures and
  reorder state while keeping parameter sets and capture format.
- **Resolution change.** Delivers all pictures of the old size, an empty
  `EOS` (V4L2 `LAST`) buffer, and `VIRTIO_VIDEO_EVENT_DECODER_RESOLUTION_CHANGED`,
  holding back the new-size coded buffer until the capture queue is
  reconfigured, stopped, drained or cleared. A client-requested drain ends at
  the first `LAST` buffer.
- **Input and errors.** Input is complete Annex B access units, JPEG images, or
  VP9 packets/superframes; coded packets wait when no capture buffer is free.
  A coded buffer is as large as the picture needs (at most the 8 MiB packet),
  or the larger size the client asks for in `SET_PARAMS`, up to 8 MiB.
  VP9 headers are validated across every frame of a packet before reaching
  hardware (`vp9_stream.hpp`, `video_decoder.mm`); intra-only VP9 size changes
  are unsupported. Hardware decode errors fail pictures until the client seeks.
- **Activity log.** Setting `UML_VIDEO_ACTIVITY_LOG` appends advertised
  profiles and per-stream codec totals (`activity_log.hpp`).

## Suspend and session loss

Both video devices keep queued stream buffers across ring disable/enable
(`keepsDeferredRequestsWhileDisabled()`) and deliver completions/events on
re-enable so streams survive guest suspend; driver teardown or memory-map
changes still reset the device.

If the system invalidates a platform session (such as iOS backgrounding), the
decoder rebuilds from stored parameter sets and drops pictures until the next
sync frame without error (a second loss with no picture between errors), and
the encoder restarts at a key frame. Final loss fails frames with `ERR` and
sends `VIRTIO_VIDEO_EVENT_ERROR`.

## Encoder (device ID 30)

`VirtioVideoEncoderDevice` runs an independent vhost-user service with Virtio
encoder ID 30, created only when the platform reports a hardware encoder
(`--video-encoder` on macOS, which fails if unavailable; Kernarium and the
Android launcher enable it beside the decoder). It depends only on
`darwin/platform/video_encoder.hpp`, the memory layer and device contracts,
with pure capability/control tables (`encoder_capabilities.cpp`,
`encoder_controls.cpp`). The wire contract is in
[`../../../kernel/common/video/README.md#encoder-device-id-30`](../../../kernel/common/video/README.md#encoder-device-id-30).

- **Session and buffers.** Guest sees a `stateful-encoder` node. Platform
  session creation happens at the first raw frame; non-dynamic controls and
  formats then answer `ERR_BUSY`. Control sets apply atomically. Raw buffers
  complete once copied into a platform frame; coded output is Annex B
  (H.264/HEVC) or JFIF (JPEG) in decode order with source timestamps.
  `QUEUE_CLEAR` ends the session and resets to a key frame.
- **Output, drain and limits.** Oversized frames complete with `ERR` and force
  a subsequent key frame. `STREAM_DRAIN` completes after earlier frames and
  emits an empty `EOS` buffer. Unrecoverable session refusal sends
  `VIRTIO_VIDEO_EVENT_ERROR` (guest recovers via `QUEUE_CLEAR`). Concurrent
  streams are capped at 8 or the platform limit. `UML_VIDEO_ACTIVITY_LOG` logs
  encoder activity marked `encoder`.
- **End of the process.** The capability discovery's thread is ended for the
  rest of the process before the process ends (`encoder_discovery_exit.hpp`):
  the macOS launcher's finish settles it after the services stop, and every
  end that unwinds nothing reaches it through the exit drain, as a
  `EncoderDiscoveryExitDrain` registers it (macOS launcher, Kernarium run). A
  Kernarium run's own end leaves it running: the process goes on and the next
  run finds the answer. The wait is at most 2 s; a hardware encoder that does
  not answer ends the process with the discovery as it was, after a line on
  stderr. An encoder that ends waits at most 2 s for a drain still inside
  VideoToolbox, and the launcher's stop of the device services is bounded
  ([GPU](../gpu/README.md#leaving-the-process)). The streams a guest has open
  end too: at a clean stop with the service's reset, and at the ends that
  unwind nothing through the exit drain, which closes each service's request
  gate (`streams_exit_drain.hpp`) so that the service's own thread ends them
  (`holdBegun()` of both devices). The wait is at most 1 s for each service.

### Encoder controls

Published via `VIRTIO_VIDEO_CMD_QUERY_V4L2_CONTROLS` using Linux UAPI IDs in
[`virtio_video_v4l2_ids.h`](../../../kernel/common/video/virtio_video_v4l2_ids.h)
(verified by `sync-protocol.py`); the guest registers exactly what is
published. Controls are locked while encoding unless marked dynamic in
`encoder_controls.cpp`.

- Only codecs, profiles, levels, tiers, raw formats and optional controls
  verified by platform discovery are advertised; unemulable controls and
  non-V4L2 profiles are omitted (`encoder_controls.cpp`).
- Colorimetry and HDR travel via `SET_STREAM_INFO` and HEVC Main 10 HDR10
  compound controls and are echoed by coded-queue `GET_STREAM_INFO`.

## Testing

Unit/protocol: `virtio-video-protocol`, `virtio-video-suspend`,
`vhost-user-held-requests`. Hardware, taking the video hardware lock
([`tests/support/video`](../../../tests/support/video/README.md)):
`virtio-video-encoder-protocol`, `video-encoder-capabilities`,
`platform-video-decoder`, `platform-video-decoder-recovery`,
`platform-video-encoder-recovery`.
Opt-in integration: `guest-v4l2-decode` ([testing](../../../docs/testing.md)),
`guest-video-suspend`.
