# Virtio GPU device

`VirtioGpuDevice` is the host end of the guest's Virtio-GPU device: the 2D
path, the Virgl renderer and the Venus render server, behind the common
vhost-user transport (`gpu_vhost_user_server.cpp`). [`docs/graphics.md`](../../../docs/graphics.md)
owns the rendering path and its limits; this file owns what the device does
for the request gate.

## While the request gate is held

The runtime closes the gate (`darwin/device/vhost_user/request_gate.hpp`) while
a guest keeps running with its screen off, and iOS lets no GPU work run. While
it is closed the device calls nothing of the renderer or the display:

- **Answered immediately:** display, EDID and memory queries, cached capability
  sets, and cursor commands.
- **Spooled for replay on open:** host-only Virgl state, draw, context,
  resource and backing commands, answered as success (with any fence completed
  immediately unless a fenced request waits ahead, because guest fences retire
  in order).
- **Parked in order until open:** requests needing the host GPU, host data,
  guest-page access at execution, Venus commands, scanout changes, or anything
  exceeding the spool limits (`held_spool_limits.hpp`). Requests behind a
  parked one are still answered when allowed; stopping a ring while closed ends
  only its parked chains without resetting the device.
- **In-flight fences and timers:** fences owed when the gate closes are
  answered immediately without the renderer so none remain owed while closed;
  an in-flight job may then return wrong readback or compute data or lose a
  cached layer until redrawn, while host memory stays safe. The device's own
  timers wait for the gate (or for discard on guest shutdown).
- **Waiters:** while closed, `RequestGate::waiters` (read via `read_gpu_waiters`)
  names guest processes blocked on parked requests so the application can
  freeze them until the gate opens.

## Wait figures

The service publishes what its thread is inside, the control queue, its oldest
fences, the pool's reclaims, the Venus contexts and the guest's requests for a
Venus ring (`darwin/platform/graphics_wait_figures.hpp`) for the runtime's
graphics wait record. The device writes no record and calls nothing above it.

A renderer in this process also has the figures read where each Venus ring
thread is in its commands: the number of the command in hand, when it began
and what the commands of 100 ms or more have taken. The renderer library keeps
them for each ring in a table of 64 rings, and the reader
(`VirglRenderer::readVenusRingFigures`) takes no lock and never waits, so the
record may read it on any thread. The ring thread's cost is one clock read and
two stores for each command, and one more of each when it has run out of
commands.

## Virgl fence timelines

The device always offers `VIRTIO_GPU_F_UML_VIRGL_CTX_FENCE`
([contract](../../../kernel/common/gpu/README.md#virgl-fence-timelines-virtio_gpu_f_uml_virgl_ctx_fence)).
It keeps no per-file state for it. A Virgl fence that carries a ring index
(ring 0) is on its context's own timeline: it retires on its own status,
whatever the other contexts have pending, and the requests behind it in the
queue do not wait for it. A fence without the flag (a transfer, resource
creation, an older kernel) is on the device timeline: it is held behind every
earlier device-timeline fence that is still busy, and a request that carries
one is not answered ahead of them. A request that fails after an older fence
on its timeline is still pending is held the same way, so an answer never
passes an older one; an answer held this way never asks the renderer. A Venus
fence keeps the queue gate either way.

## Holding the host's GPU still

The host holds the GPU still for a suspended or backgrounded app in three
steps: the gate stops admitting requests, the deferred fences complete, and
the renderer quiesces, which waits for every GL context to submit and finish
what it queued, within the hold's own deadline. A hold that has not drained
by then reports that the host is not quiet. A device reset quiesces the
renderer the same way before it releases a resource, so no context's queue
reads memory that has gone. The gate asks the device (`holdBegun`) once for
each hold on a served connection and the hold waits for the answer.

## Colour description

The device always offers `VIRTIO_GPU_F_UML_COLOR`
([contract](../../../kernel/common/gpu/README.md#colour-description-virtio_gpu_f_uml_color));
it offers `VIRTIO_GPU_F_UML_SCANOUT_10BIT` only in a test launcher.

- **Description:** a driver that negotiated the feature sends one description
  per scanout. It applies to the flushes that follow it on the control queue,
  waits behind pending fences like any scanout change, and goes to the display
  beside each presented frame (`FrameDescription` in `display.hpp`);
  presentation, tagging and readback do not use it yet. The device hands the
  display a frame's description in the call that publishes its pixels (a
  readback that fails publishes neither), and the display keeps none between
  frames, so a frame is never held under another's and a guest's first frame
  does not inherit the last guest's description. No description, a device
  reset and a new negotiation are sRGB SDR; a resume keeps the description,
  which the requests kept across the suspend were made under. The log names
  each change with the flush it applies from (after thirty-two, only every
  power of two), and the first description after a connection, reset or
  resume even when it changes nothing.
- **EDID:** `edid_colour.cpp` builds the base block and the CTA-861 extension.
  A capability of `{wide colour, extended range, headroom, transfer}` (all off
  in the product) adds the P3 chromaticities, the colorimetry block, and for
  extended range the HDR static metadata block; the result goes only to a
  driver that negotiated the feature and is otherwise the sRGB EDID, byte for
  byte. The headroom code is `floor(32 * log2(H * 203 / 50))` and HDR is
  offered only from code 84.
- **10-bit formats:** refused in resource creation and scanout setup unless
  negotiated.

Only a test launcher (`UML_APP_COLOUR_TEST`, never part of a product) sets a
capability or offers the 10-bit feature (`colour_test_options.hpp`).

## Build and test

`ctest -R gpu-device-held` in the `macos-unit-gpu` tree holds the contract above.
`ctest -R '^gpu-(edid-colour|scanout-description)$'` holds the colour contract.
