<!-- SPDX-License-Identifier: Apache-2.0 -->

# Setup Wizard speech probe

The `android-locale-speech` integration row checks the visible titles, spoken
text order, deduplication, and locale spans for every language and each
selectable region list on an unsigned proof image. It reads the
`AccessibilityNodeInfo` objects through UiAutomation because XML dumps lose
the spans. It uses the guest's supported locale resource for region coverage
and fixed en-US examples for exact speech, including the required
country-qualified Spanish suggestion.

Build the probe with the Android SDK's public `android.jar` and `d8`. Run
these commands from this directory with an empty output directory available.

```sh
javac --release 8 -classpath "$ANDROID_JAR" -d "$OUTPUT" LocaleSpeechProbe.java
d8 --min-api 24 --lib "$ANDROID_JAR" --output "$OUTPUT" "$OUTPUT"/LocaleSpeechProbe*.class
```

Configure the [Android integration preset](../../../../docs/testing.md#opt-in-android-guest-suites)
with the proof directory as `UML_ANDROID_LOCALE_SPEECH_RELEASE` and the resulting
`classes.dex` as `UML_ANDROID_LOCALE_SPEECH_PROBE`. Run
`ctest --test-dir .build/presets/macos-android17 -R '^android-locale-speech$' --no-tests=error --output-on-failure`
from the repository root.

For traversal and counts on the accepted image, run
`run_android_oobe.py --locale-structure-probe "$OUTPUT/classes.dex"`.
