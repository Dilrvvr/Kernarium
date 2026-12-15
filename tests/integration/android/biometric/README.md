# Android fingerprint sensor tests

This directory is the host-side test kit for the guest's fingerprint sensor
(the `biometric` and `haptics_biometric` product SKUs, whose sensor service
connects to the phone over vsock port 706 with the wire the
`android/lineage-24/overlay/biometric` sources define). It proves the guest
only: no iPhone, iOS code or phone enrolment is involved, and nothing here is
part of a product image.

| Piece | What it is |
|-------|------------|
| `host/biometric_wire.py` | The R16 frame codec: encode, decode, the order rules both ends keep, and the tag derivation. `biometric_wire_vectors.json` holds its vectors (`biometric_wire.py --write`, then `--check`), for the C++ unit test to read as well. |
| `host/responder.py` | The phone stand-in. It connects to the forwarded port after boot, answers HELLO with READY, serves ENROL and AUTH under a scenario (match, miss, cancel, unavailable, timeout, hold, drop, wrong nonce, wrong number, junk, each with a delay), and logs every request without a nonce, tag or secret. A runner drives it over a Unix socket. |
| `app/`, `Android.bp`, `build-apk.sh` | `AndariumBiometricProbe`, a foreground application that uses AndroidKeyStore and BiometricPrompt the way an application does, and probes the callers of the two new Binder services. |
| `host/run_android_biometric.py` | The runner. Its modules are `biometric_guest.py` (adb, the launcher, the responder child), `biometric_stages.py` (the stages) and `biometric_parsers.py` (the readers of platform output). |

## The probe application

The package `org.example.andarium.biometricprobe` takes broadcasts to
`org.example.andarium.biometricprobe.COMMAND` (the commands are documented on
`BiometricActivity`) and writes `files/state.json`, which the runner reads with
`adb exec-out run-as ... cat files/state.json` after a `dump` whose `nonce`
it finds in the file. It prints no key material: a key is named by its alias
and a result is a flag, a count or an exception class. The `callers` command
and the runner's shell lookups try the sensor and the private KeyMint
interface as the shell and as an application, and expect a refusal of each.
Both callers reach the services through the Binder transaction codes of the
overlay's AIDL files, written by hand with the Parcel API, and the hidden
`ServiceManager.checkService`: when an application's lookup is unreachable the
stage reports `BLOCKED`, not a pass.

Build the APK from the SDK tools in an Android source tree's prebuilts, with
no Soong run:

```sh
tests/integration/android/biometric/build-apk.sh ANDROID_ROOT OUTPUT_DIR
```

It writes only below `OUTPUT_DIR` and signs with the AOSP test key. The probe
is never installed in a release image.

## The runner

```sh
tests/integration/android/biometric/host/run_android_biometric.py \
  --release RELEASE_DIR --probe-apk AndariumBiometricProbe.apk
```

`--help` documents the options and each stage; `--list-stages` lists them. The
runner boots the installed release on its own instance with the macOS launcher
(`macos-android17`; `--emulator` names it, else `tools/boot_android.py`'s default),
`--vsock-forward=127.0.0.1:0-706`, a silent audio output and, for a sensor SKU,
the bare launcher argument `androidboot.product.hardware.sku=<sku>`; SKU
`none` passes no SKU argument.

Each stage prints `STAGE <name> PASS|FAIL|BLOCKED <detail>` followed by the
control it was paired with, its checks and its timings, and the run writes a
JSON result (`--result-json`). A stage passes only when no check failed or
blocked and a control check passed. `BLOCKED` names a trial that could not be
made (no sensor in the SKU, no baseline, a page that did not render) and is
never a pass. An illegal instruction in any log, or a launcher that dies of
`SIGILL`, fails the run at once.

| Exit status | Meaning |
|-------------|---------|
| 0 | Every stage passed. |
| 1 | A stage failed. |
| 3 | No stage failed and at least one is `BLOCKED`. |
| 2 | An option or an input is wrong. |

Two stages compare against another release and are `BLOCKED` without their
input: `boot-time` against `--baseline-keyguard-seconds` (the keyguard time of
a release without the sensor), and `off` against `--baseline-json` (the result
of the `off` stage on that release). The `prompt`, `hold`, `linkcut` and
`enrol` stages use the SKU's sensor and the responder; `off` boots SKU `none`,
and a control boot of `--control-sku` shows its checks can see a sensor.

## CTest

`android-biometric` registers when `UML_ANDROID_BIOMETRIC_RELEASE` and
`UML_ANDROID_BIOMETRIC_PROBE_APK` name a release and the built APK and the
Android macOS launcher is built; `android-biometric-off` and
`android-biometric-boot-time` also need their baseline cache variable. All
three boot Android and are opt-in; `tests/integration/android/CMakeLists.txt`
owns the variables.

The `tooling` tests `android17-biometric-wire`, `android17-biometric-responder`
and `android17-biometric-runner` run without a guest: the codec and its
vectors, the responder over socket pairs and a real child process, and the
runner's parsers, options, verdicts, the guest driver and the stages against a
scripted Android.

## Licences

The probe application, `Android.bp` and `build-apk.sh` are Apache-2.0, as code
built in the Android tree. The Python under `host/` runs on the build host,
imports `tools/boot_android.py` and is GPL-2.0-or-later
([licence rule](../../../../LICENSES/README.md)).
