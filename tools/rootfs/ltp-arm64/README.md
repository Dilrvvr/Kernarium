# arm64 LTP root image

This producer derives the root image an arm64 LTP campaign boots: the pinned
unified `rootfs.erofs` with `/opt/ltp` replaced by the LTP release that
[`ltp-release.env`](../ltp-release.env) pins, built in a chroot of the
extracted tree with the image's own toolchain. Everything else in the image,
including the guest user's home, is kept. `derive.py` records the source image's
content and metadata (file contents, modes, owners, extended attributes, link
groups, device numbers) and refuses a tree or a final image that differs from
it anywhere but under `/opt/ltp`, so a difference between a campaign on the
unified image and one on the derived image is LTP's. LTP's `kirk`, `libkirk`
and `ltx` submodules are not fetched: the runner drives each case itself.

The clone is the only network step; the build runs without a network. A kept
tree is bound to the source digest and the pins it was built from. The producer
refuses to publish over an existing image, to write its output under the stage,
or to leave a receipt without its image. It writes `<output>.erofs` and a
`<output>.erofs.json` receipt naming the source digest, the LTP tag and commit,
and the output digest.

Run it as root on native arm64 Linux with `erofs-utils` and `git`:

```sh
sudo tools/rootfs/ltp-arm64/derive.py --source /path/to/rootfs.erofs \
  --work /path/to/scratch --output /path/to/ltp-arm64-<tag>.erofs
```

`--tree-only` stops at the verified tree and `--from-tree` writes the image
from it, for a host that must pause before the long `mkfs.erofs`.

The image still carries the unified image's benchmark payloads, so it stays
local and is never published or committed. A campaign boots the image of the
pinned release from the image store `.build/rootfs/ltp-arm64`, or the one that
`--rootfs` or the CMake cache variable `UML_LTP_ROOTFS` names
([testing](../../../docs/testing.md#ltp)). The x86-64 counterpart is
[`ltp-x86_64`](../ltp-x86_64/README.md).
