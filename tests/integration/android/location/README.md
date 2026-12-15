# Android location probe

`AndariumLocationProbe` is a foreground application that reads the gps provider
through Android's public `LocationManager` API, with its satellite status and
NMEA listeners, and judges what it receives against the expectation it was
launched with (`fine`, `approximate`, `coarse`, or `none`). It writes
`files/result.json` in its data directory when the run ends; `LocationActivity`
owns the launch extras, permission expectations and listener-order rules.

The tests never read a real location: the sources are the launcher's synthetic
ones. `run_android_gnss_listener.py` drives the `android-gnss-listener` row
against the test-only launcher `uml-darwin-android17-gnss-test`.

Build this directory as an explicit Soong module in the Android workspace
(`m AndariumLocationProbe`), with a temporary source copy at
`test/andarium-location`. It is not a product package and is never installed in
a release image. After exporting the APK, remove that copy and
`system/app/AndariumLocationProbe` below the product output before a release
build; the target-files verifier rejects a release that still holds it.
