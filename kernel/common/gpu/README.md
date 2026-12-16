# UML Virtio-GPU extensions

`virtio_gpu_uml.h` owns the packed little-endian wire of the private extensions
of the Virtio-GPU device. They are independent of the public API and the
host/kernel bridge ABI, and the wire is the same for every maintained kernel
slice. Wire fields, flags and the ordering rule are documented in the header.

## Memory report (`VIRTIO_GPU_F_UML_MEMORY_REPORT`)

The host reports device memory budget pressure and per-process holders to the
guest kernel. The device offers the feature only while its renderer has a
memory budget. The query (`VIRTIO_GPU_CMD_UML_GET_MEMORY`) answers immediately
from host counters without waiting for the renderer; `SUBSCRIBE` enables
`VIRTIO_GPU_EVENT_UML_MEMORY` notifications on pressure transitions and
refusals; and `GUEST_RECLAIMS` stands down the host's own reclaimer for the
connection. Pressure evaluation and thresholds live in
`darwin/device/gpu/memory_pressure.hpp` and
[`docs/graphics.md`](../../../docs/graphics.md#device-memory-budget); the
[kernel README](../README.md#devices) owns the guest sysfs file.

## Colour description (`VIRTIO_GPU_F_UML_COLOR`)

The Android product tells the host what colours its committed frames hold, and
the host may offer an EDID that says what its display can show. The device
always offers the feature; a kernel built without
`CONFIG_DRM_VIRTIO_GPU_UML_COLOR` does not negotiate it.

- The guest kernel creates the connector's `Colorspace` and
  `HDR_OUTPUT_METADATA` properties only when the feature is negotiated, and a
  host offers wide-colour or HDR EDID blocks only to a driver that negotiated
  it. Without negotiation the EDID is the sRGB one.
- An atomic commit that changes the committed `Colorspace` value or metadata
  blob, and the first commit after a probe or a resume, queues
  `VIRTIO_GPU_CMD_UML_SET_SCANOUT_DESCRIPTION` on the control queue before its
  scanout update and flush. The host applies the description to the flushes
  that follow it in queue order. No description, a device reset and a new
  negotiation of the features mean an sRGB SDR frame; a suspend keeps the
  description, which the driver sends again with its first commit after the
  resume. Metadata with EOTF 0, and no metadata, are SDR.
- `VIRTIO_GPU_F_UML_SCANOUT_10BIT` (valid only with the colour feature) lets the
  primary plane list `XBGR2101010` and `ABGR2101010`, which the host refuses
  unless it was negotiated; the host reads a 3D resource in virgl's
  `R10G10B10A2_UNORM` as the same ten-bit frame, and names that format in the
  Virgl2 capset's scanout mask only when it offers the feature. The Darwin
  product host does not offer it yet.

Host handling lives in `darwin/device/gpu`
([README](../../../darwin/device/gpu/README.md)); the guest contract is in the
[kernel README](../README.md#devices).

## Virgl fence timelines (`VIRTIO_GPU_F_UML_VIRGL_CTX_FENCE`)

A Virgl client's submissions wait behind every earlier fence of every other
client, because the device has one fence timeline. The device always offers the
feature. A driver that negotiated it gives each DRM file with a Virgl context
and no rings of its own a timeline for the fences of its submissions, and sends
them as `VIRTIO_GPU_FLAG_INFO_RING_IDX` fences on ring 0, so the host may
answer one file's fence before an earlier fence of another. A file's own fences
stay in order, a Venus context keeps its rings, and the fences of transfers,
resource creation, planes and prime stay on the device timeline. Userspace is
unchanged. A driver without the topic, or a host that does not offer the
feature, keeps the one timeline. The kernel
[README](../README.md#devices) owns the guest behaviour and
`guest-virtgpu-fence-timeline` the ordering.

## Maintenance

Edit the canonical header, then run `sync-protocol.py --kernel-source PATH`
(or `--verify`) to synchronize `drivers/gpu/drm/virtio/virtgpu_uml.h` and check
for upstream `virtio_gpu.h` code collisions; amend the owning topic and
regenerate each line's series. Never edit generated patch output. A change to
the driver runs `guest-virtgpu-memory-report` before a kernel release.
