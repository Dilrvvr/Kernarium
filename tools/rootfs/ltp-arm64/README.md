# arm64 LTP root image

This producer derives the root image an arm64 LTP campaign boots when it is
not run on the unified `rootfs.erofs` as it stands: the pinned unified image
with `/opt/ltp` replaced by the LTP release that
[`ltp-release.env`](../ltp-release.env) pins, built in a chroot of the
extracted tree with the image's own toolchain. Nothing else in the tree
changes: `derive.py` compares the tree before and after the build and refuses
any difference, so a difference between a campaign on the unified image and one
on the derived image is LTP's.

`derive.py` checks the source against [`manifest.json`](../manifest.json),
checks that the cloned release tag is the pinned commit, refuses to replace an
output, and keeps the host's free space above `--reserve-gib` while it
extracts. It writes `<output>.erofs` and a `<output>.erofs.json` receipt that
names the source digest, the LTP tag and commit, and the output digest.

Run it as root on native arm64 Linux with `erofs-utils` and `git`:

```sh
sudo tools/rootfs/ltp-arm64/derive.py --source /path/to/rootfs.erofs \
  --work /path/to/scratch --output /path/to/ltp-arm64-<tag>.erofs
```

`--tree-only` stops at the verified tree and `--from-tree` writes the image
from it, for a host that must pause before the long `mkfs.erofs`.

The image still carries the unified image's benchmark payloads, so it stays
local and is never published or committed. Select it with the CMake cache
variable `UML_LTP_ROOTFS`; the LTP campaign targets otherwise boot
`UML_INTEGRATION_ROOTFS`
([testing](../../../docs/testing.md#ltp)). The x86-64 counterpart is
[`ltp-x86_64`](../ltp-x86_64/README.md).
