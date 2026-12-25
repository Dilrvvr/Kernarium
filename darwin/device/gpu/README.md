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

A destroyed Venus context that still waits for its ring's command is counted
(`VirglRenderer::readVenusEndingContexts`), and the record names the count
when it is not 0.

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

## Busy Virgl contexts

With `InProcessGpuOptions::parkBusyContexts` (an Android guest, whose work is
ordered by explicit fences), a Virgl context that holds `busyContextFenceLimit`
unfinished fences has its later control requests kept in the server until
fewer remain; every other context, the fence poll and the scanout poll are
served meanwhile, so one app's shader compile stops no other window. Only a
Virgl context starts a wait, never a Venus one or the cursor queue, and a
guest that relies on the host serving contexts in the order it queued them
leaves the option off.

What is kept stays in order by keys. A request declares the keys it touches:
its context (when not 0), every resource it names, the scanout for what
changes or presents one, and the host-visible aperture for what maps or
unmaps a blob. The release of a resource also takes the scanout when the
resource is the one shown, or a kept request will show it, and the aperture
when it is a mapped blob, or a kept request will map it. What the device shows
or maps is read from it when the request is met (`releaseEffects`); a kept
request that will show or map the resource is one that names it and has the
scanout's or the aperture's key kept, and the release then takes that key.
`VirtioGpuDevice::orderingKeys` states the rest for every command, and a unit
test walks every command. Requests that share a key run in arrival order, so a
request of the control queue with a key in common with a kept one is kept
behind it, whatever its context. A request of the device's own context that
names a resource also waits for the kept requests of the contexts that hold
the resource, by the host's ledger and by the kept requests that name it, whose
attachment the ledger does not know yet. A change of the scanout does not: a
guest that parks orders what a context drew by fences, and the compositor's
frame is not held for what another context has still to draw. A key lives as
long as a kept request carries it.

The keys cover what a request names. What a submission uses inside its stream
is reached through the context key, the ledger and the kept requests above,
not named.

A context cannot hold the others back for long:

- it keeps at most the requests and bytes of `BusyContextParking`, and what is
  over the bound runs as before the feature until its fences fall below the
  limit;
- what has waited as long as a fence is kept waits no longer
  (`DeferredFences::maximumFenceWait`), and runs;
- when the server's own bounds are reached, every kept context is released the
  same way;
- a request that carries a device-timeline fence is not kept: it releases its
  own context, if it is busy, and the contexts that have requests kept under
  its keys or that those wait behind, and is answered once nothing older of
  its keys waits, within a pass of the server. The same releases follow a
  context over its share. Only a context the guest has made is remembered as
  released, until its fences fall below the limit or none are left.

## Scanout of a busy texture

A flush of a Virgl scanout asks the renderer for the resource's Metal texture.
While the context that writes it still has the work queued behind a shader
compile, the renderer answers `EAGAIN`. The device then answers the flush as
success, keeps the previous picture, and records the flush as pending: the
resource, the union of the damage since, and the frame's description. The
transport thread retries it every 500 µs for as long as one is pending
(`pollPendingScanout`) and presents it as a flush would, with no readback. A
scanout change, a removal of the resource and a reset drop it.

## Scanout textures

A display presents a scanout's texture only when the scanout pass can bind it
(`scanoutPassBinds`): a 2D texture, or a 2D array of one layer, that shaders may
read, in one of the 8-bit or 10-bit unsigned-normalised formats the pass reads
as float (the formats `MetalReadback` lists). Any other texture is
`unsupported`, and the device reads the scanout on the CPU instead. A Virgl
scanout is read back from the renderer and shown from those pixels. A Venus
scanout whose texture is a Metal heap image has no pixels on the CPU (its
blob names the host allocation and holds none): it shows black, and the device
logs that once. A single-sample 2D image of one layer in one of those formats,
which the Venus renderer exports as a Metal texture, is created with the
sampled usage added to the guest's, because Metal lets a shader read only a
texture made with shader-read usage.

## Leaving the process

A process that ends with GPU work open stays in the host's kernel until that
work is over, and an open queue there can outlast it. An end the process
chooses settles the GPU side first, in a bounded order.

A clean stop is in order. The guest's devices stop together, at one 3 s bound
(`InProcessVhostUserService::requestStop` and `joinBefore`: a service thread
whose device does not return is left to the process's end).
`InProcessGpuService::stop` then ends the GPU service thread, whose device reset quiesces the renderer
(GL and Venus) before it destroys a context, and releases the display, whose
`MetalPresentation::shutdown` refuses further frames and waits up to 2 s for
the one on the GPU (`FrameFlight`), for the frame mirror, for the screen
capture's readback, queue and picture (`shutdownCapture`, 2 s in all), and,
on the VNC display, for the readback (`MetalReadback::shutdown`, 2 s). A
completion that lands after a wait gave up publishes nothing and a draw that
was held past the stop commits nothing. The macOS launcher then destroys the
service inside an autorelease pool and leaves through `_Exit`.

An end that unwinds nothing settles through the exit drain
(`device/guest_end/exit_drain.hpp`). A device registers a callback; the guest
kernel's exit, the macOS launcher's first termination signal (after the socket
paths are removed), a host fault or guest crash and, on iOS, the application's
termination (`settle_for_termination` of the runtime API) run the callbacks on
a thread of their own and wait for them at most 5 s (2 s for a fault or
crash; the iOS termination asks for at most 1.5 s). Each callback has an equal
share of the time that is left, in registration order. The GPU service's
callback first stops the guest's Venus work at the driver (below), then holds
the guest's requests as a hold does (skipped when the exit began on the
service thread itself), waits for the renderer's work and for the display's
frame (`settleFrames`: the native display's flight, mirror and capture, the
VNC display's readback). The video encoder's capability discovery and the
streams of each video service register a callback of their own
([`../video/README.md`](../video/README.md#encoder-device-id-30)). A
second termination signal, a second caller or the end of the bound ends the
process as it ended before. The drain is async-signal-safe on the calling
side. The threads that serve the guest (device services, encoder discovery)
block the termination signals, so those arrive on another thread; a fault on a
service thread starts the drain there, which the callbacks know
(`exit_drain_caller()`) and do not wait for. The iOS runtime starts the drain's
thread once per process; it installs no termination-signal handler, and a
process the system ends with SIGKILL cannot be answered.

**Venus work at an exit.** A guest that writes the shared Venus ring, or
submits without a context fence, reaches the host GPU without a fence the
renderer waits for. An exit therefore first closes the driver's Venus queues
for good (`VirglRenderer::stopVenusForExit`, `virgl_renderer_stop_venus`,
`kk_stop_for_exit`), with half of the drain's time: what the guest submits
afterwards fails as work for a lost device, and every commit a queue had not
answered is waited for. It is one way and only an ending process calls it; a
pause or a hold never does. A clean stop arms the driver's teardown deadline
for the whole of the device reset (`VirglRenderer::setVenusTeardownDeadline`,
`kk_set_teardown_deadline`, 15 s), and so does the renderer's destruction
around its cleanup. The reset disarms it only after the render server has
acknowledged the context destroys, which end its workers
(`VirglRenderer::waitContextTeardown`, `virgl_renderer_wait_context_teardown`),
within the deadline and a short grace, so a queue that cannot finish loses the
device instead of holding the stop. The renderer destroys a Venus context only
after the context's fenced work has returned.

**A context that ends in a long command.** A ring command can take as long as a
shader compile. Destroying its context, releasing its ring's memory, or a
guest's wait for or destroy of that ring holds up no other context, and neither
does the render server's answer to a wait for ended contexts. A destroyed
context's number is free at once, and what the context still frees or allocates
is counted as no context's. It keeps its memory until the command returns, so
a ring's allocation that finds no room is tried again as each such context
goes, for up to 25 seconds in all, before it asks the host for any. A guest that
maps a buffer allocated behind such an allocation holds up the device's thread,
and with it every context, for as long. A guest's wait in a ring for a fence or
a semaphore ends within a second of the ring being told to stop, which
destroying its context does at once, also while the context's own thread waits
for that ring; such a ring asks for no memory again.
Each context, ending or not, has one of the render server's 256 workers, and a
context past that is refused.

## Holding the host's GPU still

The host holds the GPU still for a suspended or backgrounded app in three
steps: the gate stops admitting requests, the deferred fences complete, and
the renderer quiesces: it makes a fence on every GL context and polls them
until each has signalled or the hold's own deadline has passed, so no wait on
one context outlasts the hold, whichever context is current. It checks the
deadline before each context it makes current and stops walking once it has
passed. Leaving a context flushes it, and a flush into a queue with no batch
left waits for that driver thread, as every context switch of the renderer
does; that one flush can run past the deadline. A hold that has not drained by
then reports that the host is not quiet, and the renderer frees and wakes
nothing after it. The quiesce also waits, with the time the GL wait left, for
the fences the Venus contexts owe the guest (`virgl_renderer_quiesce_venus`,
which submits nothing, so it is safe on a context whose driver queue is gone).
A device reset quiesces the renderer the same way before it releases a
resource or destroys a context, so no context's queue reads memory that has
gone and no Vulkan device is destroyed with work the guest was owed. Work a
context had queued before the hold still reaches the GPU from its driver
thread; iOS rejects each such commit, which the driver reports and replaces the
queue for, as it does for a guest that is backgrounded with no hold at all. A
reclaim of cached GPU memory, as at a memory warning, does not run while the
guest is held: the hold waits for one under way, and the release waits for
none.

The gate asks the device (`holdBegun`) once for each hold on a served
connection and the hold waits for the answer, which is given only when the
device's work has settled: a closing with no connection served is quiet at
once; one that lands during a reset, or while the connection is torn down, is
answered after the reset has ended; a notice that comes after the hold's
deadline asks the renderer for nothing. A guest capture's permission to begin
GPU work ([Capture](#capture)) is an entry of the same gate, so the hold waits
for the capture to have committed and for the device's answer together.

Host memory a GPU unit reads in place (a pinned buffer, an exported
texture's pages, an image over an exporter's segment) is counted. The resource
holds one reference and the host GL driver one for each object it made over
the pages, dropped when it destroys that object, so releasing a resource waits
for no context and nothing is polled for it. A driver that cannot report the
release is given no pages to read in place. A Metal texture that outlives a
resource over an aliased image holds the pages too. The server polls the
renderer for a waiting query, also when only Venus fences are held.

## Colour description

The device always offers `VIRTIO_GPU_F_UML_COLOR`
([contract](../../../kernel/common/gpu/README.md#colour-description-virtio_gpu_f_uml_color));
it offers `VIRTIO_GPU_F_UML_SCANOUT_10BIT` only in a test launcher.

- **Description:** a driver that negotiated the feature sends one description
  per scanout. It applies to the flushes that follow it on the control queue,
  waits behind pending fences like any scanout change, and goes to the display
  beside each presented frame (`FrameDescription` in `display.hpp`);
  [Colour paths](#colour-paths) says what each display does with it. The
  device hands the display a frame's description in the call that publishes
  its pixels (a readback that fails publishes neither), and the display keeps
  none between frames, so a frame is never held under another's and a guest's
  first frame does not inherit the last guest's description. No description,
  a device reset and a new negotiation are sRGB SDR; a resume keeps the
  description, which the requests kept across the suspend were made under.
  The log names each change with the flush it applies from (after
  thirty-two, only every power of two), and the first description after a
  connection, reset or resume even when it changes nothing. A description
  states a colorimetry and an EOTF only from what the display's EDID lists
  (`edid_colour::advertisesDescription`): Display P3 for a wide display,
  BT.2020 RGB and YCC and the transfers its HDR block names for an HDR one,
  and `DEFAULT` and the SDR EOTF always. Any other is refused with
  `ERR_INVALID_PARAMETER`, says so once in the log, and leaves the description
  in force, so no colour or transfer the run did not advertise reaches the
  glass, a capture or VNC.
- **EDID:** `edid_colour.cpp` builds the base block and the CTA-861 extension.
  A capability of `{wide colour, extended range, headroom, transfer}` (all off
  unless a run states wide colour, below) adds the P3 chromaticities, the colorimetry block, and for
  extended range the HDR static metadata block; the result goes only to a
  driver that negotiated the feature and is otherwise the sRGB EDID, byte for
  byte. The headroom code is `floor(32 * log2(H * 203 / 50))` and HDR is
  offered only from code 84.
- **10-bit formats:** `ABGR2101010` and `XBGR2101010` (the private format
  codes of `protocol.hpp`) and a 3D resource in virgl's `R10G10B10A2_UNORM`
  are refused in resource creation and scanout setup unless negotiated. Their
  words are the DRM layout, which is Metal's `RGB10A2Unorm`; an `X2` frame's
  alpha is opaque. Each is 4 bytes per pixel, as the 8-bit formats are. The
  Virgl2 capset's scanout mask names `R10G10B10A2` (bit 8) only when the display
  offers the 10-bit feature; every other byte of every capset is the
  renderer's.

Two things set a capability or offer the 10-bit feature. A test launcher
(`UML_APP_COLOUR_TEST`, never part of a product) sets any capability and the
offer on its own (`colour_test_options.hpp`). A product states **wide colour**
as one option of the run, `InProcessGpuOptions::wideColour`, which the
application runtime sets once at the start from its grant
([Kernarium](../../../Kernarium/README.md#display-wide-colour)): the run's
display states the P3 gamut and offers the 10-bit formats together, never one
without the other, and nothing else of a capability (no extended range). Its
EDID is the lab's P3 display with the 10-bit offer, byte for byte. A run
without the option, which is every run that was not granted it, differs from
the product before it by no byte. A lab host and an Android image that asks
for a 10-bit client target
([`android/lineage-24`](../../../android/lineage-24/README.md)) come from the
same revision: an earlier colour test launcher offers the feature but refuses
that client target's scanout. A guest that asks for the gamut without having
negotiated the extension gets the sRGB EDID and a log line. The guest's
`androidboot.kernarium.wide_colour=` argument is reserved for the host-feature
table's row and the colour test launcher's switch
(`uml::android::wideColourPrefix` in `android_boot.hpp`): every product
launcher and the application runtime reserve it, so no command-line file sets
it, and `product-colour-lab-unreachable` fails a product tree that names the
lab's switches or any other use of the word.

## Colour paths

A frame is shown in the colour space its description names. `FrameColour`
(`frame_colour.hpp`) classifies it: no description or colorimetry `DEFAULT` is
sRGB; SDR with `DCI_P3_RGB_D65` (11) is Display P3 (P3 primaries, D65 white,
sRGB transfer); anything else (BT.2020, theatre P3, any HDR) is `other`. An
sRGB or `other` frame takes the paths of an old kernel's frame, bit for bit.
It adds no pass, copy or write to the glass, the mirror, VNC or capture:
`DisplayStatistics::colourLayerWrites`, `colourTapWrites` and `convertedFrames`
stay zero in an sRGB-only run (a presentation prints them as `Native display
colour:` under `UML_GPU_FRAME_STATS`). What an sRGB frame does carry is one
comparison of its colour with the previous frame's in the VNC display, and, in
an application's Picture in Picture window, one lookup of each of the three
colour attachments of the mirror's buffer.

| Path | A Display P3 frame |
| --- | --- |
| Glass | The view's layer takes the Display P3 colour space before the drawable is acquired, because a drawable keeps the space the layer had at that moment; the frame that turns the layer is therefore drawn into a drawable of its own colour with no synchronous present. A frame that is not P3 gives the layer back the space it had, a blank frame (the first after a resize) keeps the layer as it is, and a presentation that stops restores a layer it turned, on the main thread, and a draw that began before the stop either tagged first or finds the presentation stopped and writes nothing. The system converts for a screen that cannot show P3, so a window on a second screen needs no pass of ours. A CPU frame's pixels and colour are read together, in the claim that draws it. |
| VNC | Converted to sRGB (RFB carries 24-bit sRGB) by the gamut formula, in the critical section that writes the framebuffer. A change of colour class re-sends the whole view, and the device asks the display about the frame's own description (`needsFullCpuFallbackFor`) at every flush of a CPU or readback frame, the flush of a 2D resource and of a blob's mapped pixels included, so the update that carries a new colour reads the whole frame and no pixel stays in the old one. |
| Capture | A P3 PNG with the Display P3 profile and the frame's own codes, at the frame's own depth, for `scanout` and `presented` alike; `other` is refused as `unsupportedEncoding` before any GPU work. |
| Picture in Picture | The mirror's buffers carry the Display P3 colour space, primaries and transfer attachments (only P3 buffers are tagged); the window's layer converts. A mirrored CPU frame is uploaded to a private texture of the mirror, so the glass's draw and the mirror never share one; the mirror gives those textures back when a native frame replaces the CPU image, when the mode changes and when it stops. The application remakes its sample format description when the attachment values change ([`KernariumRuntime.h`](../../../Kernarium/Runtime/KernariumRuntime.h)). |

## Ten-bit frames

A frame's depth is its source's: the pixel format of a native texture, the
format code of a CPU frame. `ten_bit.hpp` holds the one rule that reduces a
10-bit code to 8 bits (`(255 * c + 511) / 1023`, which has no ties) and the
widening that is its inverse, `toSixteen` (`(65535 * c + 511) / 1023`, also
without ties, exact under `fromSixteen`) that scales a code to a 16-bit
sample, and `gamut_map.hpp` maps a 10-bit Display P3 code to sRGB with one
rounding. Only the glass and the `scanout` capture keep ten bits; every other
path rounds once, by the 8-bit rule, where it reads the frame.

| Path | A ten-bit frame |
| --- | --- |
| Glass | Drawn in one pass into a `BGR10A2Unorm` drawable, on the classic, blob and Venus paths and for a CPU frame alike, in sRGB and in Display P3, on any screen. The drawable takes `BGR10A2Unorm` once, with the first ten-bit frame and before the drawable is acquired, and keeps it until the presentation stops, when it is restored to `BGRA8Unorm`: an 8-bit frame is drawn on it as it is (every 8-bit code is held and comes back by one rounding), so a screen that scans out frames of ten and of eight bits in turn, as a wide-colour run's does, never reallocates the drawable pool; an 8-bit guest never has a 10-bit drawable and its frames take no extra pass, copy or memory. A texture of 10-bit pixels is shown at ten bits only behind a scanout the guest declared in a 10-bit format (`MetalScanout::tenBitAllowed`); behind any other it is drawn at 8 bits. A layer that refuses the format stays at 8 bits, which rounds on the store. |
| VNC | The framebuffer the RFB encoder reads is 8 bits; a 10-bit frame is rounded once when it is written or, for a CPU frame at another size than the guest's mode, when its 10-bit staging texture is read (the P3 map of a Display P3 frame takes the 10-bit code and rounds once). A texture that is scaled, turned over or `BGR10A2Unorm` is drawn at ten bits only behind a scanout the guest declared in a 10-bit format, and at 8 bits behind any other. |
| Capture | A `scanout` capture keeps ten bits wherever the glass shows them: a CPU frame of a 10-bit format, and a 10-bit texture behind a scanout declared in a 10-bit format; it reads the words as they are, and the PNG is 16 bits ([Capture](#capture)). A `presented` capture is drawn by the glass's pass into an 8-bit target, whose store is the rule, so its PNG is 8 bits, as is a frame the glass shows at 8 bits (a 10-bit texture behind an 8-bit scanout), rounded once. |
| Picture in Picture | The mirror's buffers stay `BGRA8Unorm`; a 10-bit texture or CPU frame is drawn into them at ten bits and rounded by the store. |

`DisplayStatistics::tenBitFrames`, `drawableFormatWrites`, `scanoutPasses` and
`tenBitPassBuilds` count the glass's frames at ten bits, the changes of the
drawable's format, the glass's passes (one per frame at either depth) and the
builds of the pass that draws into a 10-bit drawable (the first ten-bit frame,
texture or CPU, makes it); a presentation prints them as `Native display
depth:` under `UML_GPU_FRAME_STATS`. A run that never has a ten-bit frame reports
zero ten-bit frames, format writes and pass builds; a wide-colour run, whose
composer asks for a ten-bit client target, builds the pass and writes the format
once, then counts its ten-bit frames.

`gamut_map.hpp` is the one conversion of a P3 code to sRGB: sRGB decode, the
P3-to-sRGB matrix, clamp to the sRGB gamut, nearest-code encode. Its
`gpu-gamut-map` test checks every case of an exact-arithmetic fixture
(`tests/tooling/gpu/generate_p3_to_srgb.py`) and agrees with
CoreGraphics within one code.

## Capture

`Display::captureFrame` writes the guest's newest frame as a PNG
(`capture_writer.hpp`) and completes once, on a host queue and never inside the
call. The runtime offers it to an application as
[`capture_guest_frame`](../../../Kernarium/README.md#guest-display-capture).

- **Held GPU:** one rule, the request gate's. The service answers `gpuHeld`
  at once while the gate is held, and a capture takes a gate entry
  (`capture_admission.hpp`) right before its GPU work, so no GPU work begins
  after a hold and a hold waits for work already committed. The entry ends
  once the system has scheduled the committed work (a wait of at most a
  second on the capture's own queue), which is what iOS finishes when the app
  leaves the screen; the work's completion is not waited for.
- **Threads:** the caller books the capture and returns; it waits for no lock,
  frame copy or texture upload (the view's size is the only thing read on the
  main thread). The GPU work runs on the presentation's own queue and command
  queue, and the picture is copied and encoded off the draw path.
- **Memory:** a capture's readback buffer and draw target are released when it
  ends, whichever way it ends. A capture is busy until its file is written
  (`MetalPresentation::captureFile`), not only while the GPU works, so two
  files are never made together; the rows of a 16-bit file are made as the
  encoder reads them.
- **Stop:** `MetalPresentation::shutdown` ends the capture in flight as `failed`
  and waits for the capture thread, so no capture of that display allocates,
  encodes or commits anything once it returns. A stop made from the capture
  thread itself (a completion that stops the display) does not wait for it.

- **Geometries:** `scanout` is the frame at its own size and way up, whatever
  the view's rotation. `presented` is the picture the display view shows: the
  presentation's own pass (sampling, rotation, aspect-fit bars), at the size
  of the view's drawable. The pixels of `presented` are drawn on the GPU and
  only encoded by the writer.
- **Encoding:** an RGB PNG whose tag is the frame's encoding: sRGB with an
  `sRGB` chunk, Display P3 with its profile. The encoding is decided with the
  frame (`captureEncodingOf` in `frame_colour.hpp`) and travels with its
  pixels; the writer never changes a code, so a frame in another colour space
  (BT.2020, theatre P3, PQ or HLG) is refused (`unsupportedEncoding`). No
  frame of BT.2020 primaries with an SDR transfer is shown by any display
  class yet, so none is captured either.
- **Depth:** `CaptureEncoding::bitDepth` is the depth of the frame's own
  words, and only a `scanout` capture of a frame the glass shows at ten bits
  is 10. An 8-bit frame, and every `presented` capture, is an 8-bit PNG, byte
  for byte as before; a frame of ten bits that a `presented` capture shows is
  rounded once. A `scanout` frame of ten bits is a 16-bit PNG whose samples
  are the codes scaled by 65535 / 1023 (`tenbit::toSixteen`), alpha dropped.
  The writer states 10 bits only for an image of 10-bit words, and rounds
  such an image once to 8 bits when the encoding says 8.
- **Refusals:** `noGuest` (no display), `noFrame` (nothing drawn yet, or a
  cleared CPU display for `scanout`; a cleared CPU display is black for
  `presented`), `notOnScreen` (`presented` while the view is in no window,
  hidden, without a drawable, or absent), `busy` (the previous capture's file
  is not yet written), `gpuHeld` (the guest's GPU is held), and `failed` (a
  failed command buffer, no completion within ten seconds, or the presentation
  stopped). A `presented` capture whose view is gone first is `notOnScreen`.
- **Displays:** `scanout` of a GPU frame reads it through `MetalReadback`,
  shared with VNC. The VNC display captures nothing (`noFrame`); the offscreen
  display captures `scanout` and has no view for `presented`.

## Prepared graphics programs

`pipeline_prewarm.hpp` replays a recording of the pipelines that the system
programs of one Android release draw (`pipeline_recording.hpp`), so that the
shader compilers' caches hold them before the guest first asks. It runs on one
background thread, on a GL context of its own on the display the renderer uses,
and only with a hardware provider. On iOS it submits nothing while the
application is not in front. Without a recording for the installed release, and
for any line or pipeline that fails, the guest compiles as it does today.
[`tools/graphics-recording`](../../../tools/graphics-recording/README.md) makes
and accepts a release's recording.

## Build and test

`ctest -R gpu-device-held` in the `macos-unit-gpu` tree holds the contract above,
and `ctest -R '^gpu-device-park-busy-context$'` the one for busy Virgl contexts.
`ctest -R '^gpu-(edid-colour|scanout-description)$'` holds the colour contract.
`ctest -R '^gpu-(capture-writer|metal-capture|metal-capture-failure|metal-capture-file|metal-capture-shutdown|service-capture-hold)$'`
holds the capture contract, and `ctest -R '^gpu-(ten-bit|native-ten-bit-presentation)$'`
its ten-bit part (the rules against an exact-arithmetic fixture, and captures
decoded from the PNG's own bytes).
`ctest -R '^gpu-pipeline-prewarm$'` holds the replay and the shared display.
