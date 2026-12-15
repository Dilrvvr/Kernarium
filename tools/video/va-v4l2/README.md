# VA-API backend over the Virtio video decoder and encoder

`uml_drv_video.so` is a guest-only libva backend driver (`LIBVA_DRIVER_NAME=uml`)
that exposes the [Virtio video device](../../../darwin/device/video/README.md)
(`/dev/videoN`) to Linux VA-API clients. It is built natively for the guest it
runs in, against that guest's own libva and libdrm, and is never part of the
Apple host build.

## Contracts

- **Offered.** VP9 Profile 0 decode, H.264 and HEVC encode (profiles and
  rate-control modes the encoder node offers), and `VAProfileNone` video
  processing. H.264 and HEVC decode are not advertised because a stateful
  decoder needs the original byte stream, which VA-API no longer carries.
  Everything else answers `VA_STATUS_ERROR_UNIMPLEMENTED`; nothing aborts,
  because this code runs inside a browser's GPU process.
- **Synchronous decode.** `vaEndPicture` waits for the picture because Chromium
  never calls `vaSyncSurface` after decode. Hidden VP9 frames are presented
  immediately so later display-only submissions find their surface.
- **Surfaces and dma-buf.** Exported surfaces use one buffer object holding all
  planes; multi-object imported descriptors are accepted as encode inputs only.
  The driver brackets its own CPU accesses to imported or GBM surfaces with
  `DMA_BUF_IOCTL_SYNC`; `vaDeriveImage` mappings stay the client's to bracket.
- **Packed RGB and lent buffers.** Decode defaults to packed RGB (`AR24`) when
  offered; `UML_VA_V4L2_EXPORT=argb` exports that shadow as one ARGB plane for
  guest Mesa without plane-offset import. Single-plane `V4L2_MEMORY_DMABUF`
  capture queues decode straight into driver surfaces.
- **Encode.** One VA context runs one encode session started on the first
  picture; B-frames, multiple slices and temporal layers are refused, not
  approximated.
- **Sandboxed processes.** A pre-opened pool of V4L2 descriptors is created at
  first initialisation in a process because sandboxed renderers cannot open
  device nodes; when exhausted, `vaCreateContext` returns
  `VA_STATUS_ERROR_MAX_NUM_EXCEEDED`.
- **Serialisation and vendor string.** Every entry point touching driver state
  takes the driver lock. The vendor string begins with `Mesa Gallium driver` so
  Chromium imports multi-plane GBM encode frames.
- **Configuration and mechanics.** `driver.hpp`, `driver.cpp`, `v4l2_decoder.hpp`,
  `v4l2_pool.hpp`, `encode.hpp` and `encode_map.hpp` own the `UML_VA_V4L2_*` /
  `UML_VA_DRM_DEVICE` variables and internal mechanics.

## Building and testing

```sh
cmake --preset guest && cmake --build --preset guest
./build/uml_va_v4l2_tests
LIBVA_DRIVER_NAME=uml LIBVA_DRIVERS_PATH=$PWD/build \
  ./build/va_decode_probe movie.ivf --out - | md5sum
```

`tests/probe_selftest.sh build` and `tests/ffmpeg_selftest.sh build` run the
decode and encode probes through libva against `fake_drv_video` without a Virtio
video device.

## The gbm module: planar buffers for Debian's libgbm

`virtio_gpu_gbm.so` ([`gbm/`](gbm/)) installs at
`/usr/lib/<triplet>/gbm/virtio_gpu_gbm.so` (`GBM_BACKEND=dri` disables it) to
add planar buffer allocation (`NV12`, `P010`, three-plane formats) on top of
Mesa's DRI backend for `virtio_gpu`.

- It intercepts only planar allocation and falls back to Mesa otherwise.
- Each planar buffer uses one linear dma-buf object per plane at offset 0;
  whole-buffer `gbm_bo_map`/`gbm_bo_write` fail with `ENOSYS`.
- Built for 64-bit guests only, against frozen libgbm backend ABI version 1
  ([`gbm/abi.hpp`](gbm/abi.hpp)).
- Read-write export and GPU-to-CPU visibility of plane descriptors require a
  guest kernel that exports virtio-gpu dma-bufs read-write and transfers them
  around dma-buf CPU access.

## In the Debian desktop images

The starter Plasma, KDE and x86-64 desktop images ship the driver, the gbm
module and [`chromium.d/kernarium-video`](chromium.d/kernarium-video) (selecting
the driver, render node, `UML_VA_V4L2_EXPORT=argb`, and H.264 hardware encode).
[`tools/rootfs/producer.sh`](../../rootfs/producer.sh) builds and tests them
against each image's own libva and libdrm; the
[desktop derivation](../../rootfs/desktop/README.md) installs them into KDE.

## In the Steam x86-64 image

[`tools/rootfs/steam-x86_64`](../../rootfs/steam-x86_64/README.md) compiles and
tests the driver in its builder root and installs it at
`/usr/lib/x86_64-linux-gnu/dri/uml_drv_video.so`. When the module and
`/dev/video-dec0` are present, the gaming session exports
`LIBVA_DRIVER_NAME=uml` and `KERNARIUM_CEF_VAAPI=1` and starts Steam with
`-cef-enable-vaapi` and `VaapiIgnoreDriverChecks`.
