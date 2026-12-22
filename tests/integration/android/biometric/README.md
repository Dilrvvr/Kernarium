# Android fingerprint sensor tests

This directory is the host-side test kit for the guest's fingerprint sensor
(the `biometric` and `haptics_biometric` product SKUs, whose sensor service
connects to the phone over vsock port 706 with the wire the
`android/lineage-24/overlay/biometric` sources define). It proves the guest
only: no iPhone, iOS code or phone enrolment is involved, and nothing here is
part of a product image. With `--host-probe` the phone stand-in is the
application's own host code instead
([The application's host code](#the-applications-host-code)).

| Piece | What it is |
|-------|------------|
| `host/biometric_wire.py` | The R16 frame codec: encode, decode, the order rules both ends keep, and the tag derivation. The golden frames in `tests/unit/andarium/fixtures/biometric-golden-frames.txt` are the one format check the C++ unit tests and the codec's test share. |
| `host/responder.py` | The phone stand-in, on threads of the runner's process. It connects to the forwarded port after boot, answers HELLO with READY, serves ENROL and AUTH under a scenario (a queue of outcomes taken one per request, then a default: match, miss, cancel, unavailable, timeout, hold, drop), and logs every request without a nonce, tag or secret. The sensor asks again at once after a miss, so a scenario that must not be retried has the default `hold`. |
| `host/host_probe.py` | The same handle over `andarium-faceid-probe`, the application's host code on the Mac (see below); the `staletap` and `faceid` stages need it. |
| `app/`, `build-apk.sh` | `AndariumBiometricProbe`, a foreground application that uses AndroidKeyStore and BiometricPrompt the way an application does, and probes the callers of the two new Binder services. |
| `host/run_android_biometric.py` | The runner. Its modules are `biometric_guest.py` (adb, the launcher, the responder handle), `biometric_stages.py` (the stages) and `biometric_parsers.py` (the readers of platform output). |

## The application's host code

`andarium-faceid-probe` is a SwiftPM executable of the AndariumCore package
(`swift build --product andarium-faceid-probe` in `Andarium/AndariumCore`; it is
test-only and never linked into the application). It runs the application's own
link, state machine, pairing and run (`BiometricStream`, `BiometricHost`,
`PairingGenerations`, `BiometricLinkRun`) against the guest's sensor through the
launcher's vsock forward. What is scripted around them is what a device and a
person supply: the screen, a person's tap and cancel, iOS's yes, the device's
face-set state and a file-backed secret. `host/host_probe.py` drives it with
one line per command on its standard input and reads one JSON line per event
from its output, which the run keeps as `probe-log.jsonl`; an event holds names
and numbers, never a template, a tag or a secret. The model, the screens, the
real `LAContext` and the Keychain are not in this loop; the application's own
unit tests cover them.

## The probe application

The package `org.example.andarium.biometricprobe` takes broadcasts to
`org.example.andarium.biometricprobe.COMMAND` (the commands are documented on
`BiometricActivity`) and writes `files/state.json`, which the runner reads with
`adb exec-out run-as ... cat files/state.json` after a `dump` whose `nonce`
it finds in the file. It prints no key material: a key is named by its alias
and a result is a flag, a count or an exception class. The `callers` command
and the runner's shell lookups try the sensor and the private KeyMint
interface as the shell and as an application. The shell finds both services;
its calls to the sensor are refused by policy at the binder (the call fails
with `transport:DeadObjectException` or `transport:SecurityException`) and its
calls to the KeyMint tokens service are refused by the service (`denied`). An
application finds neither; one that did find a service must be refused too.
Both callers reach the services through the Binder transaction codes of the
overlay's AIDL files, written by hand with the Parcel API, and the hidden
`ServiceManager.checkService`: when an application's lookup is unreachable the
stage reports `BLOCKED`, not a pass.

Started by hand, the application shows three buttons (a strong prompt, a strong
prompt over a Keystore key, and what `BiometricManager` answers) and one line
that says in words how the last one ended (`PromptButtons`). The stages never
use them, and the broadcasts behave the same with or without them.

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

`keys-make` and `keys-check` run on one instance (`--instance`, with the
run's PIN): the keys and a note file in the probe's files are made once, then
read back with no sensor, with the sensor and no host, with the host, after a
restart and after `adb install -r` of the same probe. `pin-change`,
`offline-removal` and `users` change the guest's credentials, enrolment and
users, and leave the PIN and the users as they found them. They drive Settings
and the shell as a person would, so a page or a command the release does not
offer is `BLOCKED` with the words it showed.

Two stages compare against another release and are `BLOCKED` without their
input: `boot-time` against `--baseline-keyguard-seconds` (the keyguard time of
a release without the sensor), and `off` against `--baseline-json` (the result
of the `off` stage on that release). The `prompt`, `hold`, `linkcut` and
`enrol` stages use the SKU's sensor and the responder; `off` boots SKU `none`,
and a control boot of `--control-sku` shows its checks can see a sensor.

## CTest

`android-biometric-host` also registers when `UML_ANDROID_BIOMETRIC_HOST_PROBE`
names the built `andarium-faceid-probe`; it runs the `enrol`, `prompt`, `hold`,
`linkcut`, `staletap` and `faceid` stages against it.

`android-biometric` registers when `UML_ANDROID_BIOMETRIC_RELEASE` and
`UML_ANDROID_BIOMETRIC_PROBE_APK` name a release and the built APK and the
Android macOS launcher is built; `android-biometric-off` and
`android-biometric-boot-time` also need their baseline cache variable. All
three boot Android and are opt-in; `tests/integration/android/CMakeLists.txt`
owns the variables.

The `tooling` tests `android17-biometric-wire`, `android17-biometric-responder`
and `android17-biometric-runner` run without a guest: the codec against the
golden frames and the contract's order rules, the responder over socket pairs
and a loopback listener, and the runner's parsers, verdicts, caller reading,
exit status, launcher command and commands against the probe's source.

## Licences

The probe application and `build-apk.sh` are Apache-2.0, as code built in the
Android tree. The Python under `host/` runs on the Mac,
imports `tools/boot_android.py` and is GPL-2.0-or-later
([licence rule](../../../../LICENSES/README.md)).
