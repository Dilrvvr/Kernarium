#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Build the instrumentation APK with the Android source tree's pinned SDK.
set -euo pipefail
here=$(CDPATH= cd -- "$(dirname "$0")" && pwd -P)
root=$(CDPATH= cd -- "${1:?Android source tree}" && pwd -P)
mkdir -p "${2:?output directory}"
out=$(CDPATH= cd -- "$2" && pwd -P)
case "$out/" in "$root/"*)
	echo "output directory must be outside the Android tree" >&2; exit 2
	;;
esac

sdk=$root/prebuilts/sdk
tools=$sdk/tools/linux
jdk=$root/prebuilts/jdk/jdk21/linux-x86/bin
android=$sdk/current/public/android.jar
key=$root/build/make/target/product/security/testkey
work=$(mktemp -d "$out/.speech.XXXXXXXX")
trap 'rm -rf -- "$work"' EXIT
mkdir "$work/classes" "$work/dex"
"$jdk/javac" --release 17 -Xlint:all -Werror -cp "$android" -d "$work/classes" "$here/SpeechProbe.java"
classes=()
while IFS= read -r -d '' class; do
	classes+=("$class")
done < <(find "$work/classes" -name '*.class' -print0)
"$jdk/java" -cp "$root/prebuilts/r8/r8.jar" com.android.tools.r8.D8 --lib "$android" \
	--min-api 33 --release --output "$work/dex" "${classes[@]}"
"$tools/bin/aapt2" link --manifest "$here/AndroidManifest.xml" -I "$android" \
	--min-sdk-version 33 --target-sdk-version 36 -o "$work/unsigned.apk"
(CDPATH= cd -- "$work/dex" && zip -q "$work/unsigned.apk" classes.dex)
"$tools/bin/zipalign" -f -p 4 "$work/unsigned.apk" "$work/aligned.apk"
"$jdk/java" -jar "$tools/lib/apksigner.jar" sign --key "$key.pk8" --cert "$key.x509.pem" \
	--v4-signing-enabled false --out "$out/AndariumSpeechProbe.apk" "$work/aligned.apk"
"$jdk/java" -jar "$tools/lib/apksigner.jar" verify "$out/AndariumSpeechProbe.apk"
