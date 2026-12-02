# Android Bluetooth probe

`AndariumBluetoothProbe` is a foreground application that uses the platform's
own Bluetooth Low Energy client the way an application does, and records what
Android delivers: an LE scan (the scan record's bytes and fields), classic
discovery, a GATT connection (`connectGatt`, MTU, service discovery, reads,
writes with and without response, descriptors, subscriptions by notification
and indication, reliable writes, bursts of writes without response, service
changed, remote RSSI), bonding and an RFCOMM connect. It lists the adapter, the
two Bluetooth features and the scanner, so the same package judges a guest that
has no Bluetooth.

`tests/integration/android/run_android_bluetooth.py` drives it. The harness
sends broadcasts to `org.example.andarium.bluetoothprobe.COMMAND` (the commands
are documented on the activity) and reads `files/state.json` with
`adb exec-out run-as org.example.andarium.bluetoothprobe cat files/state.json`
after a `dump` whose `nonce` it finds in the file. The peripherals are the
ones the package's `andarium-bluetooth-probe` serves over the guest's
Bluetooth stream; no radio is used.

Build it either as an explicit Soong module in the Android workspace
(`m AndariumBluetoothProbe`, with a temporary source copy under `test/`), or
without Soong from the SDK tools in a tree's prebuilts with
`build-apk.sh ANDROID_ROOT OUTPUT_DIR`, which writes only below the output
directory and signs with the AOSP test key. It is not a product package and is
never installed in a release image: after exporting a Soong build's APK, remove
that copy and `system/app/AndariumBluetoothProbe` below the product output
before a release build.
