# Desktop images

This directory owns deriving the desktop images Kernarium boots (KDE Plasma from
the pinned unified `rootfs.erofs`; Phosh/Phrog and postmarketOS/Sxmo from
user-supplied images) so guest policy is baked into the image rather than
injected at boot.

[`images.json`](images.json) pins each image's source size/SHA-256, setup script
(`setup/*`, each owning its policy in its header and body), compressor, and
accepted output. [`derive.py`](derive.py) refuses mismatched sources and never
overwrites an existing output; a change to a setup or derivation requires a new
release.

- Derivation removes each source's machine ID so every guest generates its own
  at first boot.
- The KDE image also installs the [Virtio video VA-API
  driver](../../video/va-v4l2/README.md), its gbm module, and `/etc/chromium.d`
  wiring (built on arm64 Debian 13; digests recorded in the receipt).
- Each image keeps its own init, networking, accounts, and session; Kernarium
  boots it via the generic per-run `/init`
  ([Kernarium/README.md](../../../Kernarium/README.md#guest-boot)). The accepted
  KDE image is Kernarium's default
  ([Kernarium/README.md](../../../Kernarium/README.md#guest-storage)), staged
  from `.build/rootfs/<release>/` by `Kernarium/scripts/run-ios-mac.sh`.

## Deriving

Run as root on arm64 Linux with `erofs-utils`:

```sh
sudo tools/rootfs/desktop/derive.py --image kde --driver /path/to/uml_drv_video.so \
  --gbm-module /path/to/virtio_gpu_gbm.so \
  --source /path/to/rootfs.erofs --output /path/to/kde-<date>-r<n>.erofs
```

Publish under a new name and record it in `images.json`; never replace an
accepted image or its source. A new KDE release also updates
`RootfsImage.defaultFilename` in `Kernarium/Kernarium/EmulatorConfiguration.swift`,
its tests, and the Kernarium README (`tests/tooling/rootfs/test_desktop_images.py`
enforces agreement with `images.json`).
