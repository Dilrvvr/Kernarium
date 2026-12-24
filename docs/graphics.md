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
  context's fence and release do not wait for its queued work. Whatever another
  context then does with a resource it touched (read or write it, bind or
  unbind it, replace a texture's storage with a first image bind or view,
  export it) is ordered behind that work on the other context's own driver
  thread (`u_threaded_context` epochs), and a context that is destroyed waits
  for such work on what it has bound. A map or upload of an idle texture that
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
acceleration-structure descriptor writes that name no structure, indirect
acceleration-structure builds on a device that did not enable them, failed
asynchronous memory binds and `VK_KHR_pipeline_binary` requests mark the
context lost or fail safely before reaching the driver. A physical-device query
of an extension the guest was not offered answers an empty result, or marks the
context lost when it has none, and a mesh draw of a device that did not enable
`VK_EXT_mesh_shader`, or the creation of an acceleration structure by one that
did not enable `VK_KHR_acceleration_structure`, marks it lost, because the host
runtime forwards such a command to an entry the device lacks. A counter, wait
or signal command on a semaphore that is not a timeline one, and the creation
of a semaphore whose type is neither binary nor timeline, mark it lost too.
Host image copies validate extents and memory bounds without leaking unwritten
host bytes.
The Metal driver's command paths use only the part of a first, a count, an
index or an offset that lies inside what it names and ignore the rest, because
the host builds compile its assertions out: the fixed-size arrays of command
buffer state (transform feedback buffers and counters, per-attachment blend
state, viewports, scissors, sample locations, vertex bindings, colour
attachments and the locations a command or a pipeline gives them, descriptor
sets, dynamic buffers, push constants), the bindings
and elements of a descriptor write or copy, the layers of a clear, the queries
a command names in a pool, and the attachments and subpasses of a render pass.
A descriptor set layout of more dynamic buffers than the driver holds (64), or
whose highest binding number leaves no count of bindings in 32 bits, is
refused when it is created. A descriptor write that carries no array of its
descriptors writes none. A
command that makes the GPU read or write a buffer fails the command buffer, and
does not reach the GPU, when the buffer is the null handle or has no memory (a
fill and an update included) or the bytes the command names do not lie in it:
the arguments and the count word of an indirect draw or dispatch, the counter of
a byte-count draw (whose stride is not zero) and of a transform feedback, the
predicate of a conditional rendering, a buffer marker, an update or a copy of
buffers, the destination of a copy of query results, and the bytes a copy between
a buffer and an image reads or writes (rows of the row length, slices of the
image height, in the blocks of the format). The mip level, texels and layers a
region of such a copy names must lie in the image (a 3D image has one layer,
whatever it is made to be seen as), and a region that cannot be
converted (a row length or image height below the extent, or a row of more
than 4 GiB) fails the command buffer. A copy between two images is held to the
same:
the aspect, mip level, layers, offset and extent of each side lie in its image
(a 3D image has one layer, whatever it is made to be seen as), the samples
match, a compressed image's regions are whole blocks or end at its edge, and a
copy that passes through a staging buffer, because the formats or the
dimensions differ, is sized by the whole product of extent, layers and depth.
A region that fails is left out, and fails the command buffer; the others are
copied. A copy between multisample images of two formats copies nothing and
fails nothing. The aspects, mip levels and layers that an image view or a clear
names must lie in the image (the slices of a 3D image at the base level count as its
layers, and "all the rest" of a count is taken from a base inside the image;
a clear names only the aspects it clears). The creation of a view whose range
does not lie in its image fails and makes nothing, and a clear with such a
range makes no view and fails the command buffer; so does one whose levels or
layers its type cannot take (more than one layer for a view that is not an
array, more than one level for a view of the blocks of a compressed image as
texels or of a 3D image as 2D, and more than one slice for a 3D view). A blit
or a resolve names subresources, offsets and extents that lie in its images
(aspects of colour, depth and stencil, a level below 32, offsets and extents
inside the level, and for a 3D image its depth); a region that does not is left
out and fails the command buffer, and the others run. Binding a buffer or an
image to memory it does
not fit is refused. A fill of a bound buffer stops at its end. An indirect draw
that reads its count on the GPU draws the lesser of its maximum and that count,
so the draws that do not fit the buffer are left out and a maximum larger than
the buffer is not an error. No indirect draw runs more draws than the
advertised `maxDrawIndirectCount`, and a stride of zero runs one. The commands
that name a range by address (`VK_KHR_device_address_commands`) are held to a range inside
a memory object: the indirect draws (clipped the same way) and dispatches, the
byte-count counter, the counters and buffers of transform feedback, the
predicate, the buffer marker, the destination of a copy of query results, the
vertex and index buffers they bind, and the bytes a copy of memory, an update or
a fill writes: the bytes the command names, held to the memory object from the
address of its destination whatever size that range claims. A copy between
memory and an image is held to the range claimed as well. A range of no bytes
is valid at any address. Two vertex or index ranges that Zink makes from legal
OpenGL fail nothing: a vertex range that starts in front of the memory object it
ends in, of which a pipeline with `robustBufferAccess2` fetches nothing in
front, and the wrapped 32-bit size of an offset past the end of a buffer, which
binds an empty range. A command buffer remembers the last eight memory
objects it found an address in, so that check is a compare, and takes the
device's lock and walks its allocations only for an object it has not used
since the last free of memory. The address of a buffer is where its memory
object puts it, the memory's address plus the bind offset, also under Metal's
shader validation, which gives each Metal buffer an address of its own. The
commands that name a buffer or an image by
handle (copies, fills, updates, blits, resolves, the attachments of a
rendering, and the acceleration structures a build or a copy names) note the
memory it is bound to the same way, once per command or per pass and never per
draw. The vertex buffer of the runtime's own draws (a
clear of an attachment, a blit, a resolve) comes out of the command buffer's
pool and is bound by its address; the command buffer holds that one bind only
while the driver runs the command that mapped it, and no address a command of
the application names reaches the pool. It also keeps every memory object a command
names, up to 4096, and fails with `VK_ERROR_TOO_MANY_OBJECTS` when a full list
holds only memory that is still there. A submit of a command buffer that failed
recording, or that names memory freed since it was recorded, loses the queue
instead of running it; memory freed after the submit, while the GPU still runs
the work, is not held back.
A build of acceleration structures is held to memory objects too: the vertices,
indices, transform and boxes of each geometry, the instances of a top-level
build and the scratch (aligned to 256 bytes, of the size the size query
reported) each lie in one memory object, or the command buffer fails and nothing
is built. A bottom-level build does not let Metal read the application's indices or
boxes: it copies them, with no index above the geometry's `maxVertex`, to
storage that only the driver allocates, a private buffer of the pool made for
the build and kept until its command buffer is reset or freed, and what Metal
reads of the vertices lies in the range found to be memory; the length Metal
is told for triangles with no index is made up to a stride for each vertex, as
far as the memory object reaches, which Metal's validation layer asks for. The
size query's
scratch is what Metal asks for and no more. A build whose copies no buffer of
the device could hold fails the command buffer, and the size query reports it
as zero; so does one whose copies the pool cannot hold. A command that builds several
structures stops at the first that is refused. An update names a source of the
same level as its destination and the two do not overlap; a copy of a structure
is a clone, into a structure at least as large, or a compaction, and the two do
not overlap. Instances given as an array of pointers
(`arrayOfPointers`) are refused, fail the command buffer, and are logged once
per device.
A write of a descriptor of a buffer, image or texel buffer type that has no array
of infos is queued without a copy of the array. `vkGetQueryPoolResults` reads the queries
of the pool and writes the results that fit in the data it is given.
The iOS Simulator's software driver records commands for later and does not
pass through these paths. Object creation (the create-info of pipelines,
pipeline layouts, descriptor set layouts, render passes, query pools and
descriptor update templates) and the other `vkGet*` commands are not covered.
Handle-named objects freed between the recording and the submit of a command
buffer (events, query pools, descriptor sets) are not noted, and neither is
memory that a descriptor set names and that is freed before the submit.
The renderer's input validation (`vkr_validate`) ends the context of a command
that breaks a Vulkan valid-usage rule which the device's own limits or the
command's own arrays decide: viewport, scissor, vertex-binding, descriptor-set
and push-constant ranges, vertex input, colour and layer counts of a rendering
and of a framebuffer, clear rectangles, render pass, pipeline layout,
descriptor set layout and descriptor pool creation, specialization entries,
image view ranges, and a `pNext` chain that repeats a structure type. It logs
the command and the rule once and refuses only input a rule makes invalid: a
field the specification says the device ignores is served, such as the
inheritance info of a primary command buffer, of one that continues no render
pass, or of one that names a render pass. A valid call pays integer compares on
values its handler already reads; the limits are the physical device's, copied
when the device is created.
`vkCreatePipelineCache` ignores guest data, so guests cannot feed serialized
pipelines to the host driver (guest SPIR-V still enters SPIR-V-to-NIR), and
`vkGetPipelineCacheData` returns the host driver's data for the cache: only
what the host's own compiles put there, growing as pipelines are compiled
through it, so a guest that stores the blob has something new to store.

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
- **Acceleration structures:** A structure made in a buffer that has its
  memory is placed there at once; one made before its buffer has memory is
  placed when it is first used, and has no address if the buffer is destroyed
  first. It lives in the guest's
  own buffer memory at the buffer's address, so it costs nothing beyond that
  buffer and the padding below; one bound to host-visible memory gets a private
  heap of its own, which the pool counts and which stays resident until the
  last submission that uses the structure has finished. Metal places a structure at the
  alignment the device reports for heaps, which the driver reads from the
  device (1 KiB on some GPUs, 16 KiB on others) and Vulkan's 256 bytes does not
  cover, so the size the driver reports for a structure carries
  that alignment less 256 bytes as padding. A device that makes its first
  structure also holds, counted by the pool, a 4 KiB control block, an address
  table of 128 KiB (8192 slots) that grows as structures are made, and an empty top-level
  structure, and the first command that needs one, such as a top-level
  build or a build over boxes or indexed triangles, compiles five small Metal programs. The first descriptor set layout with an acceleration-structure
  binding, or a mutable binding that may hold one, makes the same table and
  control block. A guest that makes no structure and binds none, and a device
  with the gate closed or a GPU without ray tracing, hold none of it, create
  every descriptor set layout as without the extension, and refuse a structure
  made through `vkCreateAccelerationStructure2KHR` and a shader that declares
  the ray query capability. Build scratch is the guest's memory and holds only
  what Metal asks for. The converted instances of a top-level build (72 bytes
  each), and the boxes (24 bytes each) and the clamped copy of the indices of a
  bottom-level one, are written to a private pooled buffer made for the build,
  in updates as well as builds, and held by the command buffer until it is
  reset or freed.
- **Boxes:** Metal tests a ray against a box as one with open faces, where a
  Vulkan box is closed, so a build copies each box a little
  larger (on each axis, by a few parts in a million of that axis's largest
  coordinate, up to 1e38, since Metal finds nothing in a box with a bound near
  2^127) and Metal builds from the copy. A box stride of 0, 8 or 16 bytes is
  valid, as is any multiple of 8. A ray that only touches a face, an edge or a corner is
  a candidate, and so may be one that passes just outside; the shader decides
  what hits. A box Vulkan takes as inactive stays inactive, and a box with an
  infinite bound is passed on as given, which Metal does not trace reliably.
- **Address table:** Work that is already submitted reads the table through a
  control block and sees only the memory its submission made resident, so a
  larger table is filled and made resident first, takes every change the old
  one takes, and is named by the control block only once everything submitted
  before it has reported; the table it replaces is freed once nothing that
  could have read it is running. A replacement is made large enough for every
  structure the table in use can still take, so making a structure waits for
  the GPU only once that table is fifteen sixteenths full and the replacement
  still waits for work: it then waits for that work, holding no lock, for two
  seconds and returns `VK_ERROR_OUT_OF_DEVICE_MEMORY` if it has not run.
- **Serialization:** A bottom-level structure over triangles or boxes
  serializes completely, in both kinds of memory. A top-level structure bakes
  the identifiers of its instances' structures into Metal's data, which cannot
  be remapped, so a blob of one is reported incompatible by
  `vkGetDeviceAccelerationStructureCompatibilityKHR` and deserializing into a
  top-level structure ends the command buffer with `VK_ERROR_FEATURE_NOT_PRESENT`;
  cloning one works.
- **Misuse:** Calls the driver cannot serve do not reach Metal: sizes of a
  build the device cannot make are zero, a build into a structure smaller than
  its sizes, a range outside its buffer or pool, a null or missing array, a
  count or stride past the limits and a structure of another type than the
  query's end the command buffer with an error or return an error, and the
  host-side commands of the extension and indirect builds are present and
  return `VK_ERROR_FEATURE_NOT_PRESENT`.
- **Ray queries:** A ray query is a Metal `intersection_query` in the shader's
  function, and every ray query variable of a shader, whatever its array
  nesting, is one element of an array of them. An acceleration-structure
  descriptor is the structure's 8-byte device address; Metal traces against an
  identifier, which the shader finds from the address in the device's address
  table, and an address the table does not know (or a null one) traces the
  empty structure. A procedural primitive stays a candidate until the shader
  generates a hit, which must lie inside the ray's range and in front of the
  committed one. A triangle is front facing when it is clockwise, as in
  Vulkan. A ray query variable that is copied, as a by-value argument is,
  names the query it was last copied from, as long as the original is not used
  after the copy; a copy into an element of an array is refused. A ray that
  starts and ends at one distance still tests its start. The instance
  shader-binding-table
  record offset reads 0, since Metal's ray query cannot report it, and
  triangle vertex positions (position fetch) are not advertised. A ray that
  meets two triangles at their shared edge may be reported for neither, where
  Vulkan's watertight test reports exactly one. Metal gives every query of a
  function private memory of its own when the pipeline is made, which the
  device memory budget does not count, so queries that are not live together
  share one and a function with more than 64 is refused with
  `VK_ERROR_OUT_OF_DEVICE_MEMORY`.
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
- Destroying a queue answers every commit it ever made first, replays and
  first submissions alike, on the live Metal queue and on every one it retired
  before. The wait ends when nothing has been answered for 5 s, or after 30 s
  if answers keep arriving a few at a time. What is still unanswered then is
  given up: the device is lost, one line says how much was left, and no commit
  record keeps a native Metal queue referenced. A record outlives its queue as
  before, so a late report from Metal finds it whole and releases nothing twice.
- Hardware ray tracing sits behind one gate in the driver: an Apple GPU of
  family 9 or newer that traces from every shader stage, and either the host
  process allowing it (`virgl_renderer_set_ray_tracing_allowed`, which the
  x86-64 products make before the renderer first uses the driver and withdraw
  with the renderer, and no other product does) or
  `MESA_KK_EXPERIMENTAL=ray_tracing`, which host tests set. It is off by
  default. With the gate closed the driver advertises neither
  `VK_KHR_acceleration_structure` nor `VK_KHR_ray_query` and keeps its single
  memory type, and holds nothing for either. With it open the device has a
  device-only memory type in front of the unified one: Metal private storage
  in a placement heap, which the CPU never maps, so `vkMapMemory` and host
  image copies refuse it. Host-transfer and linear images, and every buffer
  and image that may be exported, use the unified type, and the host image
  copy properties say that memory type requirements differ between images.
  Venus then shows the guest three types, the device-only one, a
  device-local one and the host-visible one. What the pool counts for it is in
  the [device memory budget](#device-memory-budget).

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

## Prepared graphics programs

Andarium fills these caches at launch for the graphics programs that Android's
own apps draw, from a recording made once per Android release:
[replay](../darwin/device/gpu/README.md#prepared-graphics-programs),
[recording](../tools/graphics-recording/README.md).

## Validation

Use `check-gpu` and `check-gpu-asan-ubsan`; guest conformance, WebGL, Aquarium
and physical-device campaigns are opt-in in [`testing.md`](testing.md). Past
backend/performance work is in [`optimization-history.md`](optimization-history.md).
