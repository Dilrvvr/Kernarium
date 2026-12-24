# The recording of a release's graphics programs

Android's own programs draw with a small set of GL pipelines. An application
that carries a recording of them can make them before the guest asks
([darwin/device/gpu](../../darwin/device/gpu/README.md), "Prepared graphics
programs"). The recording holds shader sources and draw state as the host's GL
saw them, and nothing a person or an application made. One recording belongs to
one Android release: record again for each release, and again when the way the
host translates shaders changes.

| File | What it is |
| --- | --- |
| `record.py` | the command: `build`, `record`, `accept`, `verify` |
| `walk.py` | the walk: the app drawer, Settings, the shade, recents, the keyboard |
| `virglrenderer-recorder.patch` | the recorder, for the tooling build only |
| `recording_contract.py` | the recording, its descriptor and where it is installed |
| `skia-LICENSE.txt` | Skia's licence: its generator inside Android makes the recorded shaders, and Andarium's [acknowledgements](../../Andarium/README.md#acknowledgements) carry it |

## Making one

```sh
# A virglrenderer with the recorder, its own GPU prefix and an emulator on it.
tools/graphics-recording/record.py build --work <folder>
# Boot the accepted release there on a fresh guest and walk it.
tools/graphics-recording/record.py record --work <folder> --out <file>
# Replay it on the product's GPU prefix, install it and write the descriptor.
tools/graphics-recording/record.py accept <file>
```

`build` clones the checkout's commit into the work folder and adds the recorder
to that clone's virglrenderer series, so no product build accepts the prefix it
makes. `record` needs a host that can run a graphics guest, the guest display
it sets and `adb`; it fails when a screen of the walk does not show, and writes
nothing then. `accept` needs every pipeline to replay with an empty shader
cache; it installs the file at `.build/android/prewarm/<release id>.jsonl` and
writes [accepted-prewarm.env](../../android/lineage-24/metadata/accepted-prewarm.env),
which is committed.

`Andarium/scripts/stage-system-image.py` copies the accepted recording of the
release it stages into the system the application packages, and
`scripts/check-embedded-artifacts.py` refuses an archive with any other file in
its place. A release without an accepted recording starts as before.

After a driver set changes, `record.py verify` replays the accepted recording
on the new prefix. It shows that the pipelines still compile, not that the
guest still asks for them: a change to the shader translation needs a new
recording.
