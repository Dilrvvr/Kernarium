# Private Virtio video wire contract

`virtio_video.h` owns the packed little-endian protocol shared by the host
Virtio video devices and the maintained mainline and Android kernel drivers:
decoder (device ID 31), encoder (device ID 30), and camera (device ID 65533).
It is independent of the public API and the host/kernel bridge ABI, and the
wire format is the same for every maintained kernel slice. Field layouts,
commands, flags, and limits are documented in `virtio_video.h`.

Edit the canonical header, then run `sync-protocol.py --kernel-source PATH`
(or `--verify`) to update `include/uapi/linux/virtio_video.h` in each
patch-producing kernel checkout and verify `virtio_video_v4l2_ids.h` against
that tree's UAPI headers. Amend the owning video topic and regenerate each
line's series; never edit generated patch output. A driver change runs
`guest-v4l2-decode`, `guest-v4l2-encode`, `guest-video-teardown`,
`guest-v4l2-capture`, `guest-v4l2-capture-blocked`,
`guest-v4l2-capture-suspend`, `guest-video-camera-reset`,
`guest-video-camera-slow-clear`, and `guest-video-camera-slow-stop` before a
kernel release.

## Resources and failed buffers

A scatter entry names guest-physical memory, or an offset in a virtio
shared-memory region when `VIRTIO_VIDEO_F_RESOURCE_SHM_REGION` is negotiated.
`VIRTIO_VIDEO_CMD_RESOURCE_ATTACH` scatter lists may span multiple command-queue
descriptors without indirect descriptors (`darwin/device/video/guest_buffers.cpp`
enforces per-plane and per-resource bounds).

A capture buffer completed with `VIRTIO_VIDEO_DEQUEUE_FLAG_ERR` or
`VIRTIO_VIDEO_DEQUEUE_FLAG_EOS` reaches the client empty with the failed
frame's timestamp, or 0 if it stands for none (`guest-video-error-answer`).

## Decoder

The host advertises supported profiles and levels up to its hardware limits
([device README](../../../darwin/device/video/README.md)); the driver exposes
them as read-only V4L2 menus. Any profile or level value appended to the wire
requires a matching row in `virtio_video_helpers.c`, which otherwise falls back
to the menu's first entry. Coded-queue `VIDIOC_S_FMT` sends the client's
`sizeimage` in `SET_PARAMS` and reports the size the device answers, and fails
with `EBUSY` while that queue has buffers; a client passes 0 unless it wants
more than the picture's buffer, and `VIDIOC_TRY_FMT` keeps the stream's current
size (`guest-v4l2-decode`).

On resolution change, the driver turns the host's trailing empty `EOS` buffer
into `V4L2_BUF_FLAG_LAST`, reads the new parameters before queueing
`V4L2_EVENT_SOURCE_CHANGE`, and returns `EPIPE` from `VIDIOC_DQBUF` until the
client restarts the capture queue (`guest-v4l2-decode`).

## Encoder (device ID 30)

The encoder is a separate device instance bound only when
`VIRTIO_VIDEO_F_V4L2_CONTROLS` is negotiated; a decoder never offers it.
Controls cross the wire as stable Linux V4L2 IDs and menu indices
(`virtio_video_v4l2_ids.h`), and the driver registers and forwards the host's
published list unchanged ([device README](../../../darwin/device/video/README.md#encoder-controls)).

The driver sends a raw frame only once the coded queue is streaming and no
drain is pending, adopts the host's plane layout (ignoring client strides),
passes raw colorimetry unchanged, and delivers `CODEC_CONFIG` buffers with no
frame-type flag. Because upstream V4L2 has no hybrid log-gamma transfer
function and resets unknown values on `VIDIOC_S_FMT`, the kernel line carries
the local UAPI extension `V4L2_XFER_FUNC_HLG = 8`; adopt upstream's value in
that topic and `virtio_video_v4l2_ids.h` if upstream adds one.

## Camera (device ID 65533)

One device (`UML_VIRTIO_VIDEO_CAMERA_DEVICE_ID`) carries every host camera
over the codecs' command and event queues with `VIRTIO_VIDEO_F_V4L2_CONTROLS`.
Wire formats, camera descriptions, stream kinds, exposure sequences, still
groups, flags, and private `VIRTIO_VIDEO_CAMERA_CID_*` controls live in
`virtio_video.h`; host camera ordering, tiers, blocked/interrupted/lost-video
policy, and calibration live in
[`darwin/device/camera/README.md`](../../../darwin/device/camera/README.md).

Across a guest suspend, event buffers stay in the ring and the device keeps
deferred requests; the driver stops streams before suspend, re-checks stream
state on resume, and recreates streams, controls, buffers, and a monotonic
sequence offset if the device was reset. When stopping a stream, the driver
returns buffers to the client only after the device can no longer write them,
destroying the stream and waiting for completion if a clear times out
(`drivers/media/virtio/virtio_video_camera.c`). Queued buffers across all
cameras are capped (`VIRTIO_VIDEO_CAMERA_MAX_QUEUED`) so command descriptors
remain available; excess buffers complete as failed immediately.

### Guest nodes

The shared camera topic registers two V4L2 nodes per camera starting at
`/dev/video10` (keeping `video0` to `video9` for codecs):
`virtio-camera<i>-capture` (multi-planar `MMAP`/`DMABUF` for NV12 video and
JPEG/Bayer stills) and `virtio-camera<i>-meta` (`VCAM` `MMAP` metadata).
Opening a node creates no host stream; each open file creates its own stream
on format or buffer setup, and controls share one camera-wide state backed by
an internal metadata stream so controls such as torch work while idle. The
driver answers `V4L2_CID_PRIVACY` and the read-only
`VIRTIO_VIDEO_CAMERA_CID_DESCRIPTION` locally.
