#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build the service against platform signatures and exercise its state machine on a JVM."""

import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET
from pathlib import Path

from jdk_requirement import require_jdk
from speech_platform_stubs import write_stubs

HERE = Path(__file__).resolve().parent
OVERLAY = HERE.parents[2] / "android/lineage-24/overlay"
MODULE = OVERLAY / "speech"
JAVA = MODULE / "src/android/kernarium/speech"
TEST = HERE / "speech/SpeechEngineTest.java"
ADAPTER_TEST = HERE / "speech/SpeechServiceTest.java"
LANGUAGE_TEST = HERE / "speech/SpeechLanguagesTest.java"
CHECKPOINT_TEST = HERE / "speech/SpeechCheckpointTest.java"
WIRE_TEST = HERE / "speech/SpeechWireTest.java"
SESSION_TEST = HERE / "speech/SpeechSessionTest.java"
ABOUT_TEST = HERE / "speech/SpeechAboutTest.java"
VOICE_DATA_TEST = HERE / "speech/SpeechVoiceDataTest.java"
MUTANT_COMPILER = HERE / "speech/CompileSpeechMutants.java"
FIXTURE = HERE / "speech/espeak-locales.txt"
WIRE_FIXTURE = HERE.parents[2] / "tests/unit/andarium/fixtures/speech-golden-frames.txt"
ANDROID = "{http://schemas.android.com/apk/res/android}"
ENGINE = "android.kernarium.speech"
ACTION = "android.intent.action.TTS_SERVICE"
# The folders of the page's texts, each with the language tag it declares for them.
DESCRIPTION_LANGUAGES = {
    "values": "en",
    "values-es": "es",
    "values-ja": "ja",
    "values-zh-rCN": "zh-CN",
    "values-zh-rTW": "zh-TW",
}
ENGINE_SOURCE = "SpeechEngine.java"
SERVICE_SOURCE = "SpeechService.java"
CHUNKS_SOURCE = "SpeechChunks.java"
VOICES_SOURCE = "SpeechVoices.java"
ABOUT_SOURCE = "SpeechAboutActivity.java"
VOICE_DATA_SOURCE = "SpeechVoiceDataActivity.java"
SAMPLE_TEXT_SOURCE = "SpeechSampleTextActivity.java"
FILE_RANGE_SOURCE = "FileRangeForwarder.java"
FILE_RANGE_PATCH = (
    OVERLAY.parent
    / "patches/projects/p0007/series"
    / "TTS-Preserve-range-argument-order-for-file-synthesis.patch"
)
MUTANTS = {
    "file callback puts the frame before text offsets": (
        FILE_RANGE_SOURCE,
        "dispatchOnRangeStart(start, end, markerInFrames)",
        "dispatchOnRangeStart(markerInFrames, start, end)",
    ),
    "include untranslated picker names": (
        "SpeechPickerNames.java",
        " || !translated.contains(languageScript(locale))",
        "",
    ),
    "retain ambiguous picker names": (
        "SpeechPickerNames.java",
        "ambiguous.forEach(names::remove);",
        "",
    ),
    "include pseudo picker names": (
        "SpeechPickerNames.java",
        " || LocaleList.isPseudoLocale(locale)",
        "",
    ),
    "no deadline": (ENGINE_SOURCE, "now >= chunk.deadline && end", "now < 0 && end"),
    "no utterance id check": (ENGINE_SOURCE, " || !chunk.id.equals(id)", ""),
    "no rebuild": (
        ENGINE_SOURCE,
        "connection == Connection.SUSPECT\n                    ||",
        "false\n                    ||",
    ),
    "second terminal call": (
        ENGINE_SOURCE,
        "Outcome outcome = wasCancelled",
        "if (!wasCancelled) output.finished(success);\n        Outcome outcome = wasCancelled",
    ),
    "past 4 MiB": (
        ENGINE_SOURCE,
        "pcm.length >= SpeechChunks.BYTE_LIMIT",
        "pcm.length > SpeechChunks.BYTE_LIMIT",
    ),
    "cross-request stop": (ENGINE_SOURCE, "run.request == request && ", ""),
    "stop before entry ignored": (ENGINE_SOURCE, "if (output.stopped())", "if (false)"),
    "unguarded terminal dispatch": (
        SERVICE_SOURCE,
        "int status = finishSynthesis(callback, success ? TextToSpeech.SUCCESS : TextToSpeech.ERROR_SERVICE);",
        "int status;\n"
        "                        if (success || isSynthesisStopped(callback)) {\n"
        "                            status = finishSynthesis(callback, success ? TextToSpeech.SUCCESS : TextToSpeech.ERROR_SERVICE);\n"
        "                        } else {\n"
        "                            callback.error(TextToSpeech.ERROR_SERVICE);\n"
        "                            status = callback.done();\n"
        "                        }",
    ),
    "started playback failure counted as completed": (
        SERVICE_SOURCE,
        "case TextToSpeech.SUCCESS -> success ? SpeechEngine.Outcome.COMPLETED : SpeechEngine.Outcome.FAILED;",
        "case TextToSpeech.SUCCESS -> SpeechEngine.Outcome.COMPLETED;",
    ),
    "receiver processes transient replacement removal": (
        SERVICE_SOURCE,
        "intent.getBooleanExtra(Intent.EXTRA_REPLACING, false)",
        "false",
    ),
    "receiver loses replacement notification": (
        SERVICE_SOURCE,
        "                    Intent.ACTION_PACKAGE_REPLACED.equals(intent.getAction()));",
        "                    false);",
    ),
    "adapter passes zero pitch": (
        SERVICE_SOURCE,
        "Math.max(1, request.getPitch())",
        "request.getPitch()",
    ),
    "adapter accepts a same-UID caller": (
        SERVICE_SOURCE,
        "request.getCallerUid() == Process.myUid()",
        "false",
    ),
    "queued send not resolved": (
        ENGINE_SOURCE,
        "if (connection != Connection.READY || generation != chunk.generation) {\n                end(chunk, End.INNER_ERROR);",
        "if (connection != Connection.READY || generation != chunk.generation) {",
    ),
    "FIFO worker": (ENGINE_SOURCE, "if (!draining) {", "if (true) {"),
    "cancelled text retained": (
        ENGINE_SOURCE,
        "if (pendingSend != null && pendingSend.chunk() == chunk)",
        "if (false)",
    ),
    "late connection kept": (
        SERVICE_SOURCE,
        "new Handler(Looper.getMainLooper()).post(this::disconnect);",
        "",
    ),
    "caller rate replaced": (
        ENGINE_SOURCE,
        "text, request.locale(), request.rate(),",
        "text, request.locale(), budgetRate(request.rate()),",
    ),
    "no French fallback": (VOICES_SOURCE, 'fallback = "FRA";', 'fallback = "";'),
    "case-sensitive locale": (
        VOICES_SOURCE,
        "getISO3Language().equalsIgnoreCase(language)",
        "getISO3Language().equals(language)",
    ),
    "disable permanently gates retry": (ENGINE_SOURCE, "clock.millis() >= retryAt", "false"),
    "reload ignores replacement": (ENGINE_SOURCE, "replaced || (connection", "(connection"),
    "language reloaded per chunk": (
        SERVICE_SOURCE,
        "if (!locale.equals(loadedLocale))",
        "if (true)",
    ),
    "empty format accepted": (ENGINE_SOURCE, "success && chunk.format != null ?", "success ?"),
    "only the draining chunk can fail the request": (
        ENGINE_SOURCE,
        "if (run != null && run.chunk == chunk)",
        "if (run != null && run.draining == chunk)",
    ),
    "events ignore absolute time": (
        ENGINE_SOURCE,
        "\n                    || deadlineReached(chunk, comparisonTime())",
        "",
    ),
    "no uptime gap rule": (ENGINE_SOURCE, "gap > 2 * CHECK_MILLIS", "gap > Long.MAX_VALUE"),
    "no markup path": (CHUNKS_SOURCE, "if (isMarkup(content))", "if (false)"),
    "plain chunks trimmed": (
        CHUNKS_SOURCE,
        "text.subSequence(offset, end)",
        "text.subSequence(offset, end).toString().trim()",
    ),
    "no marker conversion margin": (
        "SpeechCheckpoint.java",
        "MARKER_MARGIN_MILLIS = 100",
        "MARKER_MARGIN_MILLIS = 0",
    ),
    "skip the first words of a shared position": (
        "SpeechCheckpoint.java",
        "offset = Math.min(offset, marker.start());",
        "offset = offset == Long.MAX_VALUE ? marker.start() : Math.max(offset, marker.start());",
    ),
    "skip a word placed after the one that follows it": (
        "SpeechCheckpoint.java",
        "marker.sample() >= reached",
        "marker.sample() == reached",
    ),
    "start of audio taken as no position": (
        "SpeechCheckpoint.java",
        "offset = Math.min(offset, marker.start());",
        "offset = offset == 0 || offset == Long.MAX_VALUE\n"
        "                        ? marker.start() : Math.min(offset, marker.start());",
    ),
    "one word per position holds the resume point": (
        "SpeechCheckpoint.java",
        "            moved = false;\n"
        "            for (var marker : markers) {\n"
        "                if (marker.start() < offset",
        "            moved = false;\n"
        "            var seen = new java.util.HashSet<Long>();\n"
        "            for (var marker : markers) {\n"
        "                if (seen.add(marker.sample()) && marker.start() < offset",
    ),
    "resume inside a word": (
        "SpeechCheckpoint.java",
        "marker.start() < offset && offset < marker.end()",
        "false",
    ),
    "inner readiness gates the host": (
        ENGINE_SOURCE,
        "if (route.host().serves(hostLocale))",
        "if (route.host().serves(hostLocale) && ready(active))",
    ),
    "resend a zero-progress truncation": (ENGINE_SOURCE, " && start > prior", ""),
    "lose the host checkpoint": (
        ENGINE_SOURCE,
        "start = SpeechChunks.plainStart(prepared.text(), start + result.resume());",
        "start = prior;",
    ),
    "language cut exposes markup": (
        "SpeechChunks.java",
        "start > 0 && startsWithMarkupPrefix(content, start)",
        "false",
    ),
    "empty text eligible for host": ("SpeechText.java", "!text.isEmpty() && ", ""),
    "markup eligible for host": ("SpeechText.java", " && !SpeechChunks.isMarkup(text)", ""),
    "accept reserved kinds": ("SpeechWire.java", "code != 0 && code != 0x80 && ", ""),
    "interpret another major as version one": ("SpeechWire.java", "if (major != 1)", "if (false)"),
    "accept a zero request or chunk": (
        "SpeechWire.java",
        "header.request() != 0 && header.chunk() != 0",
        "true",
    ),
    "skip hello window bounds": (
        "SpeechWire.java",
        "window >= MAX_PCM && window <= WINDOW && (window & 1) == 0",
        "true",
    ),
    "accept odd credit": ("SpeechWire.java", "(consumed & 1) == 0", "true"),
    "accept invalid tags": (
        "SpeechWire.java",
        "TAG.matcher(new String(bytes, StandardCharsets.US_ASCII)).matches()",
        "true",
    ),
    "accept long PCM": ("SpeechWire.java", "count <= MAX_PCM && ", ""),
    "generation checked after unknown skip": (
        "SpeechSession.java",
        'require(header.generation() == generation, "generation");',
        'require(header.kind() == null || header.generation() == generation, "generation");',
    ),
    "empty host completion succeeds": (
        "SpeechSession.java",
        "done.samples() == 0 ? End.FAILED : End.COMPLETE",
        "End.COMPLETE",
    ),
    "discard the loss prefix": (
        "SpeechSession.java",
        "end(open, End.LOSS);",
        "open.pcm.clear();\n            end(open, End.LOSS);",
    ),
    "reject a stopped chunk's ACK": (
        "SpeechSession.java",
        'require(!chunk.acknowledged, "ack_order");',
        'require(!chunk.acknowledged && !chunk.stopped, "ack_order");',
    ),
    "timer fires at the boundary": (
        "SpeechSession.java",
        "now <= chunk.deadline",
        "now < chunk.deadline",
    ),
    "ACK timer never armed": (
        "SpeechSession.java",
        "chunk.deadline = now + ACK_MILLIS + deliveryGap;",
        "chunk.deadline = Long.MAX_VALUE;",
    ),
    "no delivery-gap allowance": (
        "SpeechSession.java",
        "now + FIRST_MILLIS[ack.detail()] + deliveryGap",
        "now + FIRST_MILLIS[ack.detail()]",
    ),
    "no credit timer pause": (
        "SpeechSession.java",
        "chunk.heardPcm = true;\n                chunk.deadline = now + PROGRESS_MILLIS + deliveryGap;\n                if (received - credited == SpeechWire.WINDOW)",
        "chunk.heardPcm = true;\n                chunk.deadline = now + PROGRESS_MILLIS + deliveryGap;\n                if (false)",
    ),
    "stale window bypass": (
        "SpeechSession.java",
        "received - credited + length <= SpeechWire.WINDOW",
        "chunk.stopped || received - credited + length <= SpeechWire.WINDOW",
    ),
    "no range count bound": ("SpeechSession.java", "count < 3", "true"),
    "no range length bound": ("SpeechSession.java", "range.end() <= chunk.textUnits", "true"),
    "range splitting a pair closes": (
        "SpeechSession.java",
        "if (chunk.splitPairs.get(start) || chunk.splitPairs.get((int) range.end())) {\n            return;",
        'if (chunk.splitPairs.get(start) || chunk.splitPairs.get((int) range.end())) {\n            throw new SpeechWire.InvalidFrame("range");',
    ),
    "await old DONE before sending the next chunk": (
        "SpeechSession.java",
        "if (answerMemory + chunk.answerMemory() > ANSWER_MEMORY)",
        "if (!answers.isEmpty())",
    ),
    "write later chunk before output drains": ("SpeechSession.java", " || outputChunk != null", ""),
    "ignore loss from unsent availability crossing": (
        "SpeechSession.java",
        "(available && !writing.chunk.stopped)",
        "!writing.chunk.stopped",
    ),
    "no id overflow guard": ("SpeechSession.java", "request > MAX_ID || number > MAX_ID", "false"),
    "prewarm unadvertised locales": (
        "SpeechSession.java",
        "tag != null && SpeechLanguages.availableFromHost(locale, voices)",
        "tag != null",
    ),
    "no connection clock gap rule": ("SpeechSession.java", "gap > 2000", "gap > Long.MAX_VALUE"),
    "disconnect on two pending answers": (
        "SpeechSession.java",
        "if (answerMemory + chunk.answerMemory() > ANSWER_MEMORY) {",
        'if (answers.size() >= 2) { close("control_queue");',
    ),
    "stopped answer keeps the PCM backing array": (
        "SpeechSession.java",
        "        chunk.pcm = new ArrayDeque<>(0);\n",
        "",
    ),
    "no answer memory bound": (
        "SpeechSession.java",
        "answerMemory + chunk.answerMemory() > ANSWER_MEMORY",
        "false",
    ),
    "unpaired request loads the host locale": (
        ENGINE_SOURCE,
        "return new Request(text, localLocale, rate, pitch, nested);",
        "return new Request(text, locale, rate, pitch, nested);",
    ),
    "unpaired request uses host language routing": (
        ENGINE_SOURCE,
        " || !route.host().paired()",
        "",
    ),
    "drop late ranges with no later PCM": (
        "SpeechSession.java",
        "pcm != null || !ranges.isEmpty()",
        "pcm != null",
    ),
    "late marker does not wake output": (
        "SpeechSession.java",
        "chunk.markers.put(start, range);\n            notifyAll();",
        "chunk.markers.put(start, range);",
    ),
    "withdrawal does not wake finish": (
        "SpeechSession.java",
        "end(chunk, End.REFUSED);\n            notifyAll();",
        "end(chunk, End.REFUSED);",
    ),
    "zero progress uses the highlighted start": (
        ENGINE_SOURCE,
        "int from = prepared.fallbackOffset(start);",
        "int from = prepared.sourceOffset(start);",
    ),
    "positive progress uses the interval boundary": (
        ENGINE_SOURCE,
        "from = prepared.sourceOffset(start);\n                        }",
        "from = prepared.fallbackOffset(start);\n                        }",
    ),
    "truncation forgets the source checkpoint": (
        ENGINE_SOURCE,
        "if (result.end() == SpeechSession.End.TRUNCATED && start > prior) {\n                        continue;",
        "if (result.end() == SpeechSession.End.TRUNCATED && start > prior) {\n"
        "                        from = prepared.fallbackOffset(start);\n                        continue;",
    ),
    "service starts reader before sampling touch exploration": (
        SERVICE_SOURCE,
        "touchExploring = accessibility.isTouchExplorationEnabled();",
        "accessibility.isTouchExplorationEnabled();",
    ),
    "legacy image starts a speech reader": (
        SERVICE_SOURCE,
        'SystemProperties.getInt("ro.kernarium.speech", 0) == 1',
        "true",
    ),
    "drop service prewarm": (
        SERVICE_SOURCE,
        "host.prewarm(SpeechVoices.requested(lang, country, variant));",
        "",
    ),
    "omit host voices from the service": (
        SERVICE_SOURCE,
        "java.util.stream.Stream.concat(inner, fromHost)",
        "inner",
    ),
    "secondary user starts a speech reader": (
        SERVICE_SOURCE,
        "UserHandle.myUserId() == UserHandle.USER_SYSTEM\n                && ",
        "",
    ),
    "drop exact voice priority": (VOICES_SOURCE, "if (locale.equals(requested))", "if (false)"),
    "drop voice script priority": (
        VOICES_SOURCE,
        "if (likelyScript(locale).equals(script))",
        "if (true)",
    ),
    "drop voice country priority": (
        VOICES_SOURCE,
        "locale.getCountry().equalsIgnoreCase(requested.getCountry()) ? 2 : 1",
        "1",
    ),
    "emit legacy Hebrew tag": ("SpeechWire.java", 'case "iw" -> "he";', 'case "iw" -> "iw";'),
    "skip locale normalization at the wire": (
        "SpeechWire.java",
        "new StringBuilder(canonicalLanguage(locale.getLanguage()))",
        "new StringBuilder(locale.getLanguage())",
    ),
    "accept duplicate ACK": (
        "SpeechSession.java",
        'require(!chunk.acknowledged, "ack_order");',
        'require(true, "ack_order");',
    ),
    "first-output credit pause omitted": (
        "SpeechSession.java",
        "if (received - credited == SpeechWire.WINDOW) {\n                        chunk.pausedAt",
        "if (false) {\n                        chunk.pausedAt",
    ),
    "open chunk ignores the credit window": (
        "SpeechSession.java",
        "received - credited + length <= SpeechWire.WINDOW",
        "!chunk.stopped || received - credited + length <= SpeechWire.WINDOW",
    ),
    "send an unclamped host rate": (
        "SpeechSession.java",
        "Math.min(SpeechWire.MAX_RATE, Math.max(SpeechWire.MIN_RATE, rate))",
        "rate",
    ),
    "send an unclamped host pitch": (
        "SpeechSession.java",
        "Math.min(SpeechWire.MAX_PITCH, Math.max(SpeechWire.MIN_PITCH, pitch))",
        "pitch",
    ),
    "idle gaps inflate paused time": (
        "SpeechSession.java",
        "if (gap > 2000 && open != null && open.deadline != Long.MAX_VALUE) {\n            counts.pause(gap);",
        "if (gap > 2000) { counts.pause(gap); }\n        if (gap > 2000 && open != null && open.deadline != Long.MAX_VALUE) {",
    ),
    "reader starts false": (
        "SpeechSession.java",
        "new SpeechWire.Reader(enabled ? 1 : 0)",
        "new SpeechWire.Reader(0)",
    ),
    "reader changes ignored": ("SpeechSession.java", "reader(true);", "return;"),
    "listed language load never prewarms": (
        "SpeechSession.java",
        "if (!closed && !foreign && tag != null && SpeechLanguages.availableFromHost(locale, voices))",
        "if (false)",
    ),
    "finish returns before STOP write": (
        "SpeechSession.java",
        "if (finish && !closed && waitingForStop(owner))",
        "if (false)",
    ),
    "another user reads about host voices": (
        ABOUT_SOURCE,
        "UserHandle.myUserId() == UserHandle.USER_SYSTEM",
        "true",
    ),
    "the system user reads about eSpeak NG alone": (
        ABOUT_SOURCE,
        "UserHandle.myUserId() == UserHandle.USER_SYSTEM",
        "false",
    ),
    "voice data check does not pass": (
        VOICE_DATA_SOURCE,
        "TextToSpeech.Engine.CHECK_VOICE_DATA_PASS",
        "0",
    ),
    "voice data check lists no host voice": (
        VOICE_DATA_SOURCE,
        "SpeechVoices.checkNames(SpeechService.offeredHostVoices(), askedLanguage())",
        "SpeechVoices.checkNames(java.util.List.of(), askedLanguage())",
    ),
    "voice data check names no country": (
        "SpeechVoices.java",
        'language + "-" + locale.getISO3Country()',
        "language",
    ),
    "voice data check lists no language Settings asks about": (
        VOICE_DATA_SOURCE,
        "SpeechVoices.checkNames(SpeechService.offeredHostVoices(), askedLanguage())",
        "SpeechVoices.checkNames(SpeechService.offeredHostVoices(), null)",
    ),
    "voice data check asks about the system's language only": (
        VOICE_DATA_SOURCE,
        "new TtsEngines(this).getLocalePrefForEngine(getPackageName())",
        "SpeechAndroidText.systemLocale()",
    ),
    "voice data check asks about no language where the framework cannot say": (
        VOICE_DATA_SOURCE,
        "return SpeechAndroidText.systemLocale();",
        "return Locale.US;",
    ),
    "voice data check lists a language nothing serves": (
        "SpeechVoices.java",
        "!= -2) { // LANG_NOT_SUPPORTED",
        "!= 99) { // LANG_NOT_SUPPORTED",
    ),
    "voice data check names the asked language without its country": (
        "SpeechVoices.java",
        'name += "-" + asked.getISO3Country();',
        'name += "";',
    ),
    "voice data check names the asked language without its variant": (
        "SpeechVoices.java",
        'name += "-" + asked.getVariant();',
        'name += "";',
    ),
    "voice data check reports a voice it lacks": (
        VOICE_DATA_SOURCE,
        "new ArrayList<>()));",
        'new ArrayList<>(java.util.List.of("eng"))));',
    ),
    "voice data check does not finish": (VOICE_DATA_SOURCE, "        finish();\n", ""),
    "sample text request does not finish": (SAMPLE_TEXT_SOURCE, "        finish();\n", ""),
    "sample text request serves every language": (
        SAMPLE_TEXT_SOURCE,
        "setResult(SpeechVoices.availability(",
        "setResult(0 * SpeechVoices.availability(",
    ),
    "sample text request ignores the host's voices": (
        SAMPLE_TEXT_SOURCE,
        "SpeechService.offeredHostVoices()",
        "java.util.List.of()",
    ),
    "sample text request sends a text of its own": (
        SAMPLE_TEXT_SOURCE,
        "new Intent());",
        'new Intent().putExtra("sampleText", "A sample."));',
    ),
    "paragraph declares no language": (ABOUT_SOURCE, "text.setSpan(", "if (false) text.setSpan("),
    "language covers part of the paragraph": (
        ABOUT_SOURCE,
        "0, text.length(), Spanned",
        "0, 1, Spanned",
    ),
}


# These change the names the check lists, which the voice data test reads.
VOICE_DATA_NAME_MUTANTS = (
    "voice data check names no country",
    "voice data check lists a language nothing serves",
    "voice data check names the asked language without its country",
    "voice data check names the asked language without its variant",
)

# These two are caught where the host offers voices, in the service's test.
HOST_VOICE_MUTANTS = (
    "voice data check lists no host voice",
    "sample text request ignores the host's voices",
)


def manifest() -> None:
    root = ET.parse(MODULE / "AndroidManifest.xml").getroot()
    assert root.attrib == {"package": ENGINE}
    assert {item.tag for item in root} == {"application", "queries"}
    assert root.find("queries/package").get(ANDROID + "name") == "com.reecedunn.espeak"
    assert root.find("queries/intent/action").get(ANDROID + "name") == ACTION
    app = root.find("application")
    assert app.attrib == {
        ANDROID + "label": "iOS voices",
        ANDROID + "directBootAware": "true",
        ANDROID + "allowBackup": "false",
        ANDROID + "supportsRtl": "true",
    }
    service, voice_data, sample_text, page = list(app)
    assert service.tag == "service"
    assert service.attrib == {
        ANDROID + "name": ".SpeechService",
        ANDROID + "exported": "true",
        ANDROID + "directBootAware": "true",
    }
    filt = service.find("intent-filter")
    assert filt.attrib == {ANDROID + "priority": "-1"}
    assert [action.get(ANDROID + "name") for action in filt.findall("action")] == [ACTION]
    assert service.find("meta-data").attrib == {
        ANDROID + "name": "android.speech.tts",
        ANDROID + "resource": "@xml/tts_engine",
    }
    # Settings' Text-to-speech page asks the engine for its voices and for a sample to play.
    for activity, name, action in (
        (voice_data, ".SpeechVoiceDataActivity", "android.speech.tts.engine.CHECK_TTS_DATA"),
        (sample_text, ".SpeechSampleTextActivity", "android.speech.tts.engine.GET_SAMPLE_TEXT"),
    ):
        assert activity.tag == "activity"
        assert activity.attrib == {
            ANDROID + "name": name,
            ANDROID + "exported": "true",
            ANDROID + "directBootAware": "true",
            ANDROID + "theme": "@android:style/Theme.NoDisplay",
        }
        (filt,) = list(activity)
        assert filt.tag == "intent-filter" and not filt.attrib
        assert [(child.tag, child.get(ANDROID + "name")) for child in filt] == [
            ("action", action),
            ("category", "android.intent.category.DEFAULT"),
        ]
    assert page.tag == "activity" and not list(page)
    assert page.attrib == {
        ANDROID + "name": ".SpeechAboutActivity",
        ANDROID + "exported": "true",
        ANDROID + "directBootAware": "true",
        ANDROID + "theme": "@android:style/Theme.DeviceDefault.Settings",
    }
    engine = ET.parse(MODULE / "res/xml/tts_engine.xml").getroot()
    assert engine.tag == "tts-engine" and not list(engine)
    assert engine.attrib == {ANDROID + "settingsActivity": f"{ENGINE}.SpeechAboutActivity"}


def engine_page() -> None:
    """The page is one paragraph with nothing to press, in each language it is written in."""
    layout = ET.parse(MODULE / "res/layout/speech_about.xml").getroot()
    assert layout.tag == "ScrollView" and layout.get(ANDROID + "fitsSystemWindows") == "true"
    (paragraph,) = list(layout)
    assert paragraph.tag == "TextView" and not list(paragraph)
    assert paragraph.get(ANDROID + "id") == "@+id/speech_about_text"
    # The activity chooses the text for its Android user.
    assert paragraph.get(ANDROID + "text") is None
    for name in ("autoLink", "textIsSelectable", "onClick", "clickable", "focusable"):
        assert paragraph.get(ANDROID + name) is None
    assert sorted(path.parent.name for path in MODULE.glob("res/values*/*.xml")) == sorted(
        DESCRIPTION_LANGUAGES
    )
    for folder, language in DESCRIPTION_LANGUAGES.items():
        strings = list(ET.parse(MODULE / "res" / folder / "strings.xml").getroot())
        assert [(string.tag, string.attrib) for string in strings] == [
            ("string", {"name": "speech_about_description"}),
            ("string", {"name": "speech_about_other_user"}),
            ("string", {"name": "speech_about_language", "translatable": "false"}),
        ], folder
        # aapt2 rejects a quote that is not escaped.
        assert all(
            not list(string) and string.text and re.search(r"(?<!\\)['\"]", string.text) is None
            for string in strings
        ), folder
        assert strings[2].text == language, folder


def file_range_forwarder() -> str:
    # Run the framework patch's actual dispatch statement against the service's
    # callback model. The file synthesis dispatcher takes start, end, frame.
    (dispatch,) = [
        line[1:].strip()
        for line in FILE_RANGE_PATCH.read_text().splitlines()
        if line.startswith("+") and "mDispatcher.dispatchOnRangeStart(" in line
    ]
    return f"""package android.kernarium.speech;
final class FileRangeForwarder {{
    interface Dispatcher {{
        void dispatchOnRangeStart(int start, int end, int frame);
    }}
    static void deliver(Dispatcher mDispatcher, int markerInFrames, int start, int end) {{
        {dispatch}
    }}
}}
"""


def run(tools: dict[str, str], root: Path) -> None:
    stubs = write_stubs(root / "stubs")
    sources = sorted(JAVA.glob("*.java"))
    forwarder = root / FILE_RANGE_SOURCE
    forwarder.write_text(file_range_forwarder())
    classes = root / "classes"
    javac = [tools["javac"], "-J-Xmx160m", "--release", "17", "-Xlint:all", "-Werror"]
    subprocess.run(
        [
            *javac,
            "-d",
            classes,
            *sources,
            *stubs,
            forwarder,
            TEST,
            ADAPTER_TEST,
            LANGUAGE_TEST,
            CHECKPOINT_TEST,
            WIRE_TEST,
            SESSION_TEST,
            ABOUT_TEST,
            VOICE_DATA_TEST,
        ],
        check=True,
        timeout=20,
    )
    java = [tools["java"], "-Xmx128m", "-cp"]
    entry = ["android.kernarium.speech.SpeechEngineTest", FIXTURE]
    language_entry = ["android.kernarium.speech.SpeechLanguagesTest"]
    checkpoint_entry = ["android.kernarium.speech.SpeechCheckpointTest"]
    wire_entry = ["android.kernarium.speech.SpeechWireTest", WIRE_FIXTURE]
    java_wire = [java[0], "-Djava.locale.useOldISOCodes=true", *java[1:]]
    session_entry = ["android.kernarium.speech.SpeechSessionTest", WIRE_FIXTURE]
    about_entry = ["android.kernarium.speech.SpeechAboutTest"]
    voice_data_entry = ["android.kernarium.speech.SpeechVoiceDataTest"]
    # The seven unmutated tests are independent JVM runs; four run at once.
    runs = [
        (java, entry, 12),
        (java, language_entry, 8),
        (java, checkpoint_entry, 8),
        (java_wire, wire_entry, 8),
        (java, session_entry, 8),
        (java, about_entry, 8),
        (java, voice_data_entry, 8),
    ]
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        for _ in pool.map(
            lambda run: subprocess.run([*run[0], classes, *run[1]], check=True, timeout=run[2]),
            runs,
        ):
            pass
    targets = {
        "SpeechCheckpoint.java": checkpoint_entry,
        "SpeechText.java": language_entry,
        "SpeechPickerNames.java": language_entry,
        "SpeechWire.java": wire_entry,
        "SpeechSession.java": session_entry,
        ABOUT_SOURCE: about_entry,
        VOICE_DATA_SOURCE: voice_data_entry,
        SAMPLE_TEXT_SOURCE: voice_data_entry,
    }

    mutants = {}
    for index, (label, (name, original, replacement)) in enumerate(MUTANTS.items()):
        source = (forwarder if name == FILE_RANGE_SOURCE else JAVA / name).read_text()
        if source.count(original) != 1:
            raise ValueError(f"cannot apply mutant {label!r} exactly once")
        mutant_dir = root / f"mutant-{index}"
        mutant_dir.mkdir()
        mutant = mutant_dir / name
        mutant.write_text(source.replace(original, replacement))
        mutants[label] = mutant

    # Reuse the compiler JVM. Each mutant runs in its own JVM and classpath.
    subprocess.run(
        [tools["java"], "-Xmx160m", MUTANT_COMPILER, classes, *mutants.values()],
        check=True,
        timeout=45,
    )

    def reject(item: tuple[str, Path]) -> str:
        label, mutant = item
        voice_ranking = label in (
            "drop exact voice priority",
            "drop voice script priority",
            "drop voice country priority",
        )
        target = (
            language_entry
            if voice_ranking or label == "language cut exposes markup"
            else voice_data_entry
            if label in VOICE_DATA_NAME_MUTANTS
            else entry
            if label in HOST_VOICE_MUTANTS
            else targets.get(mutant.name, entry)
        )
        vm = java_wire if target is wire_entry else java
        result = subprocess.run(
            [*vm, os.pathsep.join(map(str, (mutant.parent, classes))), *target],
            text=True,
            capture_output=True,
            timeout=10,
        )
        if result.returncode != 1 or "AssertionError" not in result.stderr:
            raise ValueError(f"mutant {label!r} was not rejected by an assertion: {result.stderr}")
        if (
            label == "unguarded terminal dispatch"
            and "engine did not reach terminal boundary" not in result.stderr
        ):
            raise ValueError(f"mutant {label!r} failed before the stop barrier: {result.stderr}")
        return label

    # Each mutant runs in a JVM of its own and none depends on another, so four run at once.
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        for label in pool.map(reject, mutants.items()):
            print(f"PASS rejected mutant: {label}", flush=True)


def main() -> int:
    tools = require_jdk("speech engine")
    try:
        manifest()
        engine_page()
        assert all("elapsedRealtime" not in path.read_text() for path in JAVA.glob("*.java"))
        assert "SystemClock.uptimeMillis()" in (JAVA / SERVICE_SOURCE).read_text()
        with tempfile.TemporaryDirectory(prefix="speech-engine-") as temp:
            run(tools, Path(temp))
    except (AssertionError, OSError, ValueError, subprocess.SubprocessError, RuntimeError) as exc:
        print(f"speech engine test failed: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
