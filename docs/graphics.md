# Apple graphics support

This document owns the product's graphics boundary, claims and stack contracts.
Mechanics live in `darwin/device/gpu` and in the maintained Mesa and
virglrenderer series under `dependencies/patches`.

## Current path

Every Apple product uses one Virtio-GPU rendering path on one host GL provider:

```text
guest Mesa -> Virtio-GPU/Virgl -> vhost-user -> virglrenderer
    -> Mesa Zink over KosmicKrisp -> MTLTexture -> AppKit or UIKit
```

- **Provider and prefix:** Mesa Zink over packaged KosmicKrisp via surfaceless
  EGL on an explicit EGL device, providing desktop OpenGL 4.6 core
  (`GL_ARB_buffer_storage` over the vhost-user shared-memory aperture).
  virglrenderer and libepoxy come from the verified `apple-gpu-vulkan-experiment`
  prefix; no product links CGL, OpenGL.framework, EAGL, MoltenVK, a Vulkan
  loader, or ambient libepoxy/virglrenderer. macOS and iOS device build from
  the same sources (the device slice also runs on Apple silicon Macs in
  Designed for iPad mode). The iOS Simulator uses
  [CPU renderers](#ios-simulator-software-renderer) because KosmicKrisp
  requires Metal 4: llvmpipe for GL and lavapipe for Vulkan. Destroying a GL context frees its Metal pipelines and MSL;
  contexts share one Zink screen and shader cache.
- **Contexts:** Each Virgl context renders on a driver thread of its own, so
  one client's first-use shader compile does not hold up another's frames. A
  context's fence and release do not wait for its queued work. What another
  context reads of its output is ordered on the reader's own driver thread
  (`u_threaded_context` epochs), and a map or upload of an idle texture that
  the calling thread runs itself waits for the writer's work to reach the GPU
  first; an explicit flush of a mapped range and an unsynchronized unmap are
  that work too. That wait is for the other context's epoch alone: never for
  the caller's own later work, such as a compile, and never on a buffer that
  only one context has used. A
  texture's copy to its shared-memory segment rides the fence of the context
  that wrote it, so one client's export never waits behind another's draw.
  Host pages a driver reads in place (a coherent buffer, an image over an
  exporter's segment) are counted: the driver drops its reference when it
  destroys what it made over them (`EGL_MESA_host_memory_release`), so
  releasing a resource waits for no context. The pages of released
  resources that a driver still reads are bounded at 128 MiB (64 MiB on iOS):
  past that the renderer pins no more and copies them as it does for a
  driver that cannot say when it is done, except for a coherent buffer the
  guest maps, which has no copy to fall back to. Such buffers pass that
  ceiling up to a bound of their own, 256 MiB (128 MiB on iOS) of released
  pages, after the context has been asked, once for as long as the released
  pages stand above the ceiling, to give back its finished batches, and a
  map fails only past that. A query result the caller only
  polls is answered "not yet" without waiting for the driver thread, and a
  context queues up to 24 batches, so one that fences and flushes while it
  compiles keeps going. A context starts with ten batches and forty buffer
  lists and takes one more of either only when the next is still with its
  driver thread, so one that never waits costs about 18 KiB more than the
  small rings and one that does about 230 KiB more; a ring does not shrink
  again while the context lives. `GALLIUM_TC_STATS=true` prints what each
  context used when it is destroyed, and how many uploads waited for the
  driver thread. An
  image uploaded to a busy texture, in a render pass or not, goes through a
  staging buffer of the size it reads and is ordered on the driver thread, so
  no upload waits for another context's compile; a context holds at most
  32 MiB of staging buffers for its driver thread, and an upload past that
  waits as it would without the topic. An upload to a texture that more
  than one context uses is never written unsynchronized: it is staged or
  waits. Naming a texture for display answers
  "busy" while the work that writes it has not reached the GPU, including a
  flush that still sits in the driver's submit queue. The blitter's own GL
  context joins what every other context takes part in: a guest context's
  next fence signals after the blits drawn for it, and the background hold,
  a reset and a reclaim visit it. A query result or
  readback the caller waits for orders only through the context's whole
  queue. A bindless handle is not stamped: a context that reads through one
  sees another context's work only once the application orders it with a
  fence, and Virgl offers no bindless textures to a guest. The iOS Simulator's llvmpipe and lavapipe have no driver thread and
  run a context's work as it is submitted.
- **Presentation:** The GPU transport thread owns renderer lifecycle. Fenced
  Virgl submissions retire on host timeline cookies with bounded poll backoff
  (`deferred_fences.hpp`) and non-blocking pending queue notifications; state
  mutations wait for deferred fences, and a refused command fails alone. AppKit
  and UIKit share the Metal presentation layer, presenting exported Metal
  textures directly when shapes match and using CPU readback otherwise (Venus
  scanouts stay native Metal textures). A scanout whose texture is still busy
  keeps the previous picture and is presented, with no readback, once the
  texture is ready; a picture held back for 100 ms while flushes of it keep
  arriving makes the next flush wait for the GPU to finish it, for a frame
  (about 16 ms) at most and never for work still on a driver thread: a
  picture not done by then stays held, and the next wait is 100 ms away. iOS presents on guest flush at 60 Hz,
  or display-link paced at 120 Hz when granted (`present_pacer.hpp`,
  [Display refresh rate](../Kernarium/README.md#display-refresh-rate)). VNC is
  a macOS diagnostic consumer with asynchronous readback when connected;
  `frame_tap.hpp` mirrors frames for Picture in Picture. Guests cannot
  distinguish presented frames from discarded ones.
- **Guest-visible guarantees:**
  - Newly created textures hold zeros across all levels and layers (compressed
    formats hold zero blocks; creation fails with `ENOMEM` if zeroing cannot
    allocate). Only imported textures keep prior content. Under a full memory
    budget, a refused staging upload is dropped without error.
  - Classic R8 single-row plain byte buffers with shared/linear and
    software/camera/codec bind flags (Android gralloc JPEG buffers) keep no
    host GPU storage, stay backed by guest memory only, reject non-transfer
    commands and cannot be exported or scanned out.
  - Shared-memory texture exports write back on fences without overwriting an
    importer's data after a refused first export. Metal-heap shared images keep
    tiled storage with lossless compression disabled and enforce backing bounds.
  - Android uses single direct touch contact; other guests use absolute pointer
    hover, buttons and wheel.

## iOS Simulator software renderer

Because Simulator lacks Metal 4 for KosmicKrisp, Kernarium and Andarium render
there on the CPU for UI tests only:

```text
guest Mesa -> Virtio-GPU/Virgl -> vhost-user -> virglrenderer
    -> Mesa llvmpipe over surfaceless EGL -> readback -> UIKit
guest Vulkan -> Venus -> virglrenderer -> lavapipe -> readback
```

- The `ios-simulator-arm64` prefix holds libepoxy, virglrenderer with Venus,
  Mesa llvmpipe/softpipe and `Lavapipe.framework`
  ([dependencies](../dependencies/README.md)).
- llvmpipe's LLVM JIT, under Mesa's OpenGL and its lavapipe Vulkan driver,
  manages its own executable memory—the sole exception to the
  [executable-memory rule](architecture.md), limited to this test-only
  product.
- Guests see Virgl with OpenGL ES 3.2 and Venus on lavapipe, a virtual GPU
  without ray tracing whose DRM format modifiers are linear only; there is no
  GPU budget, and every scanout is a readback, a Vulkan one through its host
  mapping. `UML_GPU_SOFTWARE_RENDERER` is derived solely
  from `ios-simulator`, apart from one unit-test variant of the device that
  only its test links; the architecture audit, prefix verifier and iOS
  packaging reject it, and Lavapipe, elsewhere.

## Guest capability boundary

What the guest is told must match what the host can run:

- **Versions:** macOS reports desktop OpenGL 4.6 core / GLSL 4.60 via Virgl
  (unqualified; guest Zink over Venus is the qualified desktop GL path on
  macOS). macOS, iOS devices and Android report OpenGL ES 3.2 with the Android
  Extension Pack.
- **Formats and codecs:** Virgl advertises only host-supported depth/stencil
  formats and restricts scanout bits to displayable 8-bit RGB layouts (never
  YUV). Planar 8-bit YUV uses per-plane textures (`VIRGL_CAP_V2_PACKED_YUV`);
  single-plane rows pad to 16 bytes for Metal. ETC1/ETC2/EAC and ASTC LDR pass
  through natively to KosmicKrisp. BC/RGTC/BPTC and `textureCompressionBC` are
  gated on `MTLDevice.supportsBCTextureCompression` (unsupported iOS GPUs abort
  on BC textures). Hardware video decode is separate
  ([Virtio video](../darwin/device/video/README.md),
  [`uml_drv_video.so`](../tools/video/va-v4l2/README.md)); H.264 High10 is
  advertised only where probed, excluding macOS.
- **Guest/kernel split:** Guest userspace (`rootfs.erofs` Mesa, libdrm, WSI,
  CTS) is unmodified—never replaced, preloaded or overlay-substituted. The sole
  exception is Debian's `virtio_gpu_gbm.so` backend module for planar buffer
  allocation
  ([va-v4l2](../tools/video/va-v4l2/README.md#the-gbm-module-planar-buffers-for-debians-libgbm)),
  bypassable via `GBM_BACKEND=dri`. Required `virtio_gpu`/DRM/UAPI/`arch/um`
  work belongs in the maintained kernel series; private userspace ioctls must
  never become production dependencies. Display geometry and density come via
  EDID ([`../Kernarium/README.md`](../Kernarium/README.md#devices-and-display)).

## Dynamic native geometry

- Native AppKit and UIKit views publish geometry to the guest only after live
  resize or transitions settle. Auto-resize (`--gpu-auto-resize=on|off`, on by
  default) updates the Virtio-GPU mode once per distinct settled size.
- Applied guest modes are authoritative: macOS resizes its window to match; iOS
  and VNC aspect-fit inside their view/framebuffer (also when auto-resize is
  off). CPU readback copies allocate lazily and fail with OOM on allocation
  failure.
- Rendering and input share one centered aspect-fit rectangle; letterbox
  touches only pass as part of gestures begun inside it, and mode changes
  release held buttons and contacts.

## Vulkan

Every GPU build advertises Vulkan through Venus: on KosmicKrisp on macOS and
iOS device, on lavapipe in the iOS Simulator
([software renderer](#ios-simulator-software-renderer)). It is backed by blob
resources and the vhost-user shared-memory aperture. Over KosmicKrisp, Venus
exposes the driver's real capabilities with no forced versions, injected
extensions, CPU shader/rasterization fallbacks or steady-state readbacks;
unsupported features are reported unsupported. The renderer creates the host
instance at the highest Vulkan version it serves, or at the application's when
that is higher, and the physical device's version bounds the commands it
serves, so an application that enables the features of a core version gets
that version's commands whatever instance version it created; the versions and
properties a guest reads do not depend on it. Conformance is asserted only by
receipt-bound guest CTS campaigns
([`testing.md`](testing.md#graphics-conformance-campaigns)).

### Guest memory boundary

Because untrusted guest code drives the renderer, every layer bounds writes
derived from guest state: host writes stay within attached resource backings,
control-queue reply descriptors, declared Venus reply windows and bound
transform-feedback ranges. Destroyed render-pass attachment views/images,
unexposed entry points, null required handles, shaderless pipeline stages,
failed asynchronous memory binds and `VK_KHR_pipeline_binary` requests mark the
context lost or fail safely before reaching the driver. A physical-device query
of an extension the guest was not offered answers an empty result, or marks the
context lost when it has none, and a mesh draw of a device that did not enable
`VK_EXT_mesh_shader` marks it lost, because the host runtime forwards such a
command to an entry the device lacks. Host image copies
validate extents and memory bounds without leaking unwritten host bytes.
`vkCreatePipelineCache` ignores guest data and `vkGetPipelineCacheData` returns
an empty cache so guests cannot feed serialized pipelines to the host driver
(guest SPIR-V still enters SPIR-V-to-NIR).

### Host-visible memory is bounded by the blob aperture

Host-visible Vulkan memory lives in host shared memory mapped into the fixed
guest-physical blob aperture (`protocol::hostVisibleSharedMemoryRegionSize`,
which must equal the kernel's `UML_VHOST_USER_SHMEM_SIZE`), not guest RAM.
Blobs larger than their backing host pages are refused. The aperture sizes the
host-visible heap and also holds Venus rings and command/reply pools; replies
over 16 MiB use a dedicated mapping unmapped on consumption (carried by the
Android Venus port).

### Device memory budget

Host GPU memory counts against the app footprint, so the host assigns a fixed
budget `B` at launch ([memory architecture](architecture.md#memory-and-executable-code))
enforced by one process-wide pool (`device/gpu/device_memory_pool.*`). The pool
counts Metal allocations (excluding imported host memory) plus kernel graphics
ledger usage beyond resident KosmicKrisp heaps, holds a reserve below `B`, and
shrinks advertised heaps and budgets to its headroom.

- **Enforcement:** Every KosmicKrisp allocation (Venus and host GL) reserves
  from the pool before Metal allocation and makes heaps resident before
  releasing the reservation (`freed_memory_watch.hpp` retires freed heaps and
  waits briefly for the ledger when memory was recently freed). Command,
  descriptor and query pools, pipelines, presentation/VNC/decoder surfaces and
  a device's initial geometry heap floor are counted but never refused.
- **OpenGL refusals:** Refused resources reclaim finished context work and
  host driver caches and retry once (`virgl_renderer.cpp`, Mesa `u_reclaim`),
  then fail with `ENOMEM` / `GL_OUT_OF_MEMORY` without corrupting existing
  state; guest creation ioctls wait synchronously (including for gralloc blobs)
  so refused buffers leave no importable handle. Unrecoverable staged uploads
  drop without error; draws with refused uploads skip with `GL_OUT_OF_MEMORY`.
- **Venus refusals:** Linux Venus submits allocations asynchronously (failing
  the context on next use); Android allocates synchronously and returns
  `VK_ERROR_OUT_OF_DEVICE_MEMORY`. While a guest reclaimer is armed, an
  eligible refused Venus allocation waits briefly on its render-server thread
  for a quiet holder to exit and retries (`device/gpu/reclaim_wait.*`); OpenGL
  allocations on the transport thread never wait.
- **Accounting and reclaim:** `Display::memoryRefusals` counts only final
  refusals across guest restarts (`gpu_memory_refusals`, `gpu_memory_budget_bytes`,
  `gpu_memory_used_bytes` in runtime stats / `--stats`).
  `context_memory_ledger.*` attributes Virgl resources and Venus device memory
  to guest processes via context debug names (`<name>|pid=<tgid>|comm=<comm>`,
  [kernel contract](../kernel/common/README.md#devices)); release-only commands
  do not reset a holder's idle time. `read_graphics_memory` exposes quiet
  holders for Andarium's `GraphicsReclaim`.
- **Idle release:** a Venus context quiet for two idle intervals has the host's
  Vulkan devices release the command storage they keep for reuse; critical
  memory pressure and a pool refusal release it too, beside the OpenGL
  driver's caches.
- **Guest memory report:** When budgeted, the device advertises
  `VIRTIO_GPU_F_UML_MEMORY_REPORT` ([`kernel/common/gpu`](../kernel/common/gpu/README.md))
  so the guest kernel (`gpu_memory_report`) can query budget, usage, refusals
  and quiet holders without blocking on the renderer, and subscribe to
  config-change events on sustained pressure (`device/gpu/memory_pressure.*`)
  or refusals with no periodic idle wakeups. While `GUEST_RECLAIMS` is set,
  `GraphicsReclaim` stands down.

### Android guest requirements

Android's Soong Mesa port provides both Virgl GLES and the Venus Vulkan HAL
([`../android/lineage-24/README.md`](../android/lineage-24/README.md#graphics)).
Linux Venus meets `VP_ANDROID_17_requirements` except four standing limits:

- `protectedMemory` (no Metal equivalent);
- `shaderBufferInt64Atomics` (unavailable in this Metal feature set);
- `shaderFloat16` (withheld because native half arithmetic can time out Apple
  GPUs on NaN-heavy concurrent shaders; 16-bit storage classes are supported);
- `VK_KHR_pipeline_binary` (excluded by the
  [guest memory boundary](#guest-memory-boundary)).

`VK_EXT_image_drm_format_modifier` exposes `DRM_FORMAT_MOD_LINEAR` only; Android
native-buffer and hardware-buffer requirements are met, and guest/renderer share
one pinned `venus-protocol` series ([`../dependencies/README.md`](../dependencies/README.md)).

### KosmicKrisp driver contracts

Run-time guarantees of the patched host KosmicKrisp driver
([`../dependencies/README.md`](../dependencies/README.md)):

- Imports bind directly to their exporting libraries (no global image search).
- Invalid Metal texture views return `VK_ERROR_OUT_OF_DEVICE_MEMORY` rather
  than triggering Metal assertions (3D-of-non-3D and 2D-of-3D views use safe
  aliases). Unbound buffer/image copies and clears fail with Vulkan errors
  rather than passing null Metal objects; refused binds report
  `VK_ERROR_OUT_OF_DEVICE_MEMORY` and log one line.
- Input-attachment loads (used by Zink framebuffer fetch / advanced blend) read
  the stored texture, not writes from the same render pass.
- Point clipping uses `VK_POINT_CLIPPING_BEHAVIOR_USER_CLIP_PLANES_ONLY`.
- Unsatisfied timeline waits gate on the CPU before Metal submission;
  same-queue later-submitted timeline signals stay unsupported.
- Subgroup ops map to Metal SIMD groups in compute and fragment stages (single
  invocation elsewhere); image atomics complete before subsequent memory ops;
  memory-writing vertex/tessellation-evaluation shaders with loops run as
  compute; buffer loads cap at 16 bytes; consecutive load-only render passes
  share one command buffer.
- A render pass's direct primitive restart draws are unrolled ahead of its
  encoder rather than between draws; where the command buffer may already have
  written what they read, only a long pass is split for it.
- A shader that declares a float32 denormal mode gets it, in arithmetic,
  derivatives, float atomic adds, `frexp`, `ldexp`, `FaceForward`, shadow
  lookups and group min, max and scans: `DenormPreserve` runs in exact integer
  arithmetic (the hardware result where operands and result are ordinary) and
  `DenormFlushToZero` flushes what the GPU passes through. Shaders that declare
  none compile to the same Metal source as before. Only float32 modes are
  advertised (`denormBehaviorIndependence` is 32-bit only). One corner differs
  from IEEE: a flush result that rounds up from the subnormal range to the
  smallest normal number comes out zero. A preserved `pow`, `exp2` or `log2` is
  accurate to Vulkan's bounds for them, not exact, and `pow` of a NaN
  exponent or a NaN with a zero exponent is the library's, which Vulkan leaves
  undefined.

### Apple8 (A15) device behaviour

Observed hardware/Metal 4 behaviours on physical Apple8 (A15) iOS devices
(device capabilities like BC and 32-bit float filtering are queried dynamically):

- **Faults look like timeouts:** Metal 4 cannot distinguish a GPU fault from a
  timeout.
- **Dead queues and lost signals:** Faulted command queues never recover and
  are retired for a replacement; killed submissions' pending signals/queries
  are completed and overdue signals probe and retire rejecting queues so guests
  cannot wedge.
- **Unavoidable device faults:** Heavy fragment stores, render-stage 3D/array
  sampling, or long runs of small render passes can kill a submission (see
  [`optimization-history.md`](optimization-history.md)). Out-of-bounds texture
  atomics fault Metal and are bounds-checked in the driver.
- **iOS footprint:** Geometry heaps grow on demand and release when unused;
  Zink/KosmicKrisp trim idle caches and command storage; KosmicKrisp stores
  pipeline MSL compressed with LZFSE; virglrenderer shared-memory segments use
  unlinked container files outside footprint on iOS (POSIX shmem on macOS).

## Metal shader cache

Because Metal reads its entire per-process shader cache index on first compile
and exposes no bound/clear API, Kernarium, Andarium and macOS emulators delete
their cache at launch before Metal device creation when the index exceeds its
limit (`GuestHost/Sources/MetalShaderCache.swift`,
`darwin/device/gpu/metal_shader_cache.hpp`). Processes without a bundle ID
([Darwin README](../darwin/README.md#products-and-defaults)) share an unbounded
cache, so GPU unit tests isolate their own.

## Mesa shader cache

Apps and emulators configure a per-process Mesa cache directory and size limit
once at launch before any thread reads the environment, preserving pre-set env
vars (`GuestHost/Sources/MesaShaderCache.swift`,
`darwin/device/gpu/mesa_shader_cache.hpp`; keep both in sync). The cache uses
Mesa's lock-free one-file-per-entry format (database/single-file formats hold
file locks, causing iOS to terminate suspended apps). KosmicKrisp stores dynamic
vertex-input pipeline variants in the same cache, validating entries on load
and falling back to recompilation on any mismatch; `MESA_KK_VARIANT_CACHE=0`
disables it and `MESA_KK_VARIANT_LOG=1` logs lookups.

## Validation

Use `check-gpu` and `check-gpu-asan-ubsan`; guest conformance, WebGL, Aquarium
and physical-device campaigns are opt-in in [`testing.md`](testing.md). Past
backend/performance work is in [`optimization-history.md`](optimization-history.md).
