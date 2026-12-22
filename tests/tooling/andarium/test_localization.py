#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Andarium/scripts/localization.py checks the String Catalogs and syncs them with the code.

The fixture's entries carry every language of Andarium's set: the texts of ja, zh-Hans, zh-Hant, es and ar are
written here, and a language that joined the set after them gets a text made from its English.
The real tree must pass its own check. A small fixture tree (one catalog of
each kind, the project's permission text, one What's New note in each track) passes it, and
each defect the script's header lists is made in the fixture alone and must
be found. `sync` runs Apple's `xcstringstool` on a hand-written
`.stringsdata`, so that part needs a Mac and skips elsewhere.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import copy
import importlib.util
import json
import pathlib
import shutil
import subprocess
import sys
import tempfile
import unittest

REPOSITORY = pathlib.Path(__file__).resolve().parents[3]
SCRIPT = REPOSITORY / "Andarium/scripts/localization.py"
BOUND_SECONDS = 120

NOTE = "Browse the virtual machine’s storage."
JIT_NOTE = "Start with JIT from StikDebug."
BACKGROUND_NOTE = "Pause Android while you are away."
PERMISSION = "Andarium records from the microphone only when you turn on Microphone."
# The languages whose fixture texts are written below.
WRITTEN = ("ja", "zh-Hans", "zh-Hant", "es", "ar")
# The languages the owner chose to add, with the plural categories each has (CLDR).
ONE_FEW_MANY_OTHER = {"one", "few", "many", "other"}
CHOSEN = {
    "ru": ONE_FEW_MANY_OTHER,
    "tr": {"one", "other"},
    "uk": ONE_FEW_MANY_OTHER,
    "de": {"one", "other"},
    "fr": {"one", "many", "other"},
    "vi": {"other"},
    "pt-BR": {"one", "many", "other"},
    "pl": ONE_FEW_MANY_OTHER,
    "ko": {"other"},
}
# The languages whose plural has "other" alone; Spanish has "one" and "other", Arabic all six.
OTHER_ONLY = ("ja", "zh-Hans", "zh-Hant")
ARABIC_CATEGORIES = ("zero", "one", "two", "few", "many", "other")
# What keeps an Arabic line right to left: RIGHT-TO-LEFT MARK before a line that begins with Latin text or a
# placeholder, FIRST STRONG ISOLATE and POP DIRECTIONAL ISOLATE around an argument.
RLM, FSI, PDI = "\u200f", "\u2068", "\u2069"
ISOLATED_PAIR = f"{RLM}{FSI}%1$@{PDI} من {FSI}%2$@{PDI}"
PHRASE = "Open ${target} in ${applicationName}"
APP = "Andarium"
# A word of the fixture's permission texts, in each language.
WORD = {
    "ja": "麦克风",
    "zh-Hans": "麦克风",
    "zh-Hant": "麥克風",
    "es": "micrófono",
    "ar": "الميكروفون",
}
WORD_CONTACTS = {
    "ja": "連絡先",
    "zh-Hans": "联系人",
    "zh-Hant": "聯絡人",
    "es": "contactos",
    "ar": "جهات الاتصال",
}
# The feedback line "That's on purpose. Why": its first words and the table's own "Why", in every language.
CUE = "That\u2019s on purpose. Why"
CUE_FIRST = "That\u2019s on purpose."
CUE_WHY = "Why"
CUE_WORDS = {
    "ja": ("それは意図的です。", "理由"),
    "zh-Hans": ("这是有意为之。", "原因"),
    "zh-Hant": ("這是刻意的。", "原因"),
    "es": ("Eso es a propósito.", "¿Por qué?"),
    "ar": ("هذا مقصود.", "لماذا"),
}
# The languages that write a space between words, and a word to add after the feedback line's last one.
CUE_EXTRA = {"es": "más", "ar": "أيضًا"}
FEEDBACK_KEYS = ("Send feedback", CUE, CUE_FIRST, CUE_WHY)


def load_script():
    spec = importlib.util.spec_from_file_location("localization", SCRIPT)
    module = importlib.util.module_from_spec(spec)
    sys.modules["localization"] = module
    spec.loader.exec_module(module)
    return module


LANGS = load_script().ANDARIUM_LANGUAGES
LATER = tuple(language for language in LANGS if language not in WRITTEN)
# The feedback line's words in a language of LATER.
CUE_WORDS.update(
    {language: (f"{language}: {CUE_FIRST}", f"{language}: {CUE_WHY}") for language in LATER}
)


def unit(value: str, state: str = "translated") -> dict:
    return {"stringUnit": {"state": state, "value": value}}


def tagged(language: str, word: str) -> str:
    """A permission text of the fixture in a language: its tag and a word of the text. Arabic puts its word first,
    so that the line runs right to left."""
    return f"{word} ({language})" if language == "ar" else f"{language}: {word}"


def arabic_plural(text: str = "%lld\u00a0X", **forms: str) -> dict:
    """An Arabic plural: its six categories, each `text` but the forms given."""
    cases = {case: unit(forms.get(case, text)) for case in ARABIC_CATEGORIES}
    return {"variations": {"plural": cases}}


def phrases(*values: str, state: str = "translated") -> dict:
    """An App Shortcut's phrases in one language."""
    return {"stringSet": {"state": state, "values": list(values)}}


def entry(**values: str) -> dict:
    return {"localizations": {lang: unit(values[lang.replace("-", "_")]) for lang in WRITTEN}}


def catalog(strings: dict) -> dict:
    return {"sourceLanguage": "en", "strings": strings, "version": "1.0"}


def cue_strings(**line: str) -> dict:
    """The three strings of the feedback line, as the Feedback table holds them, in every language."""
    lines = {
        language: line.get(language.replace("-", "_"), f"{first} {why}")
        for language, (first, why) in CUE_WORDS.items()
    }
    return {
        CUE: {"localizations": {lang: unit(value) for lang, value in lines.items()}},
        CUE_FIRST: {"localizations": {lang: unit(CUE_WORDS[lang][0]) for lang in CUE_WORDS}},
        CUE_WHY: {"localizations": {lang: unit(CUE_WORDS[lang][1]) for lang in CUE_WORDS}},
    }


def made_from(script, language: str, key: str, english: dict | None) -> dict:
    """A fixture text in a language of LATER: the English, each of its texts marked with the language, so that it
    keeps the names, units and placeholders. A plural has every category the language has."""
    if english is None:
        return unit(f"{language}: {key}")
    if "stringSet" in english:
        return phrases(*(f"{language}: {value}" for value in english["stringSet"]["values"]))
    made = {}
    if "stringUnit" in english:
        made.update(unit(f"{language}: {english['stringUnit']['value']}"))
    if "variations" in english:
        made["variations"] = {}
        for kind, cases in english["variations"].items():
            if kind == "plural":
                cases = {
                    case: cases.get(case, cases["other"])
                    for case in sorted(script.PLURAL_CATEGORIES[language])
                }
            made["variations"][kind] = {
                name: made_from(script, language, key, value) for name, value in cases.items()
            }
    if "substitutions" in english:
        made["substitutions"] = {
            name: {**held, **made_from(script, language, key, held)}
            for name, held in english["substitutions"].items()
        }
    return made


class Tree:
    """A fixture repository: the paths the script reads, with one valid entry in each."""

    def __init__(self, root: pathlib.Path, script) -> None:
        self.root = root
        self.script = script
        self.files = {
            "Localizable": catalog(
                {
                    "Virtual machine": entry(
                        ja="仮想マシン",
                        zh_Hans="虚拟机",
                        zh_Hant="虛擬機器",
                        es="Máquina virtual",
                        ar="الجهاز الافتراضي",
                    ),
                    "%@ of %@": entry(
                        ja="%1$@ / %2$@",
                        zh_Hans="%1$@ / %2$@",
                        zh_Hant="%1$@ / %2$@",
                        es="%1$@ de %2$@",
                        ar=ISOLATED_PAIR,
                    ),
                    "storage.of": {
                        "localizations": {
                            "en": unit("%1$@ of %2$@"),
                            "ja": unit("%1$@ / %2$@"),
                            "zh-Hans": unit("%2$@中的%1$@"),
                            "zh-Hant": unit("%2$@中的%1$@"),
                            "es": unit("%1$@ de %2$@"),
                            "ar": unit(ISOLATED_PAIR),
                        }
                    },
                    "%lld snapshots": {
                        "localizations": {
                            "en": {
                                "variations": {
                                    "plural": {
                                        "one": unit("%lld snapshot"),
                                        "other": unit("%lld snapshots"),
                                    }
                                }
                            },
                            **{
                                lang: {"variations": {"plural": {"other": unit("%lld X")}}}
                                for lang in OTHER_ONLY
                            },
                            "es": {
                                "variations": {
                                    "plural": {"one": unit("%lld X"), "other": unit("%lld Xs")}
                                }
                            },
                            # The forms for none, one and two say their number in words and leave the integer out.
                            "ar": arabic_plural(
                                zero="لا لقطات",
                                one="لقطة واحدة",
                                two="لقطتان",
                                few=f"{RLM}%lld لقطات",
                                many=f"{RLM}%lld لقطة",
                                other=f"{RLM}%lld لقطة",
                            ),
                        }
                    },
                    "Retina": {"shouldTranslate": False},
                }
            ),
            "Background": catalog(
                {
                    "Pause Android": entry(
                        ja="Androidを一時停止",
                        zh_Hans="暂停Android",
                        zh_Hant="暫停Android",
                        es="Pausar Android",
                        ar="إيقاف Android مؤقتًا",
                    )
                }
            ),
            "JIT": catalog(
                {
                    "Preparing JIT": entry(
                        ja="JITを準備中",
                        zh_Hans="正在准备JIT",
                        zh_Hant="正在準備JIT",
                        es="Preparando JIT",
                        ar="جارٍ تحضير JIT",
                    )
                }
            ),
            "Feedback": catalog(
                {
                    "Send feedback": entry(
                        ja="フィードバックを送信",
                        zh_Hans="发送反馈",
                        zh_Hant="傳送回饋",
                        es="Enviar comentarios",
                        ar="إرسال ملاحظات",
                    ),
                    **cue_strings(),
                }
            ),
            "FollowX": catalog(
                {
                    "Follow developer on %@": entry(
                        ja="%@でデベロッパをフォロー",
                        zh_Hans="在%@上关注开发者",
                        zh_Hant="在%@上追蹤開發者",
                        es="Sigue al desarrollador en %@",
                        ar=f"متابعة المطوّر على {FSI}%@{PDI}",
                    )
                }
            ),
            "AppShortcuts": catalog(
                {
                    PHRASE: {
                        "localizations": {
                            "en": phrases(
                                "Open ${target} in ${applicationName}",
                                "Open an Android app in ${applicationName}",
                            ),
                            "ja": phrases(
                                "${applicationName}で${target}を開く",
                                "${applicationName}でAndroidアプリを開く",
                            ),
                            "zh-Hans": phrases(
                                "在${applicationName}中打开${target}",
                                "在${applicationName}中打开Android应用",
                            ),
                            "zh-Hant": phrases(
                                "在${applicationName}中打開${target}",
                                "在${applicationName}中打開Android應用程式",
                            ),
                            "es": phrases(
                                "Abrir ${target} en ${applicationName}",
                                "Abrir una app de Android en ${applicationName}",
                            ),
                            "ar": phrases(
                                "فتح ${target} في ${applicationName}",
                                "فتح تطبيق Android في ${applicationName}",
                            ),
                        }
                    }
                }
            ),
            "AndariumCore": catalog(
                {
                    "Paused": entry(
                        ja="一時停止",
                        zh_Hans="已暂停",
                        zh_Hant="已暫停",
                        es="En pausa",
                        ar="متوقف مؤقتًا",
                    )
                }
            ),
            "GuestHostCore": catalog(
                {
                    "Later": entry(
                        ja="後で",
                        zh_Hans="稍后",
                        zh_Hant="稍後",
                        es="Más tarde",
                        ar="لاحقًا",
                    )
                }
            ),
            "InfoPlist": catalog(
                {
                    "NSMicrophoneUsageDescription": {
                        "localizations": {
                            "en": unit(PERMISSION),
                            **{lang: unit(tagged(lang, WORD.get(lang, "word"))) for lang in LANGS},
                        }
                    }
                }
            ),
            "WhatsNew": catalog(
                {
                    NOTE: {
                        "extractionState": "manual",
                        **entry(
                            ja="ストレージを参照します。",
                            zh_Hans="浏览存储空间。",
                            zh_Hant="瀏覽儲存空間。",
                            es="Explora el almacenamiento de la máquina virtual.",
                            ar="استعراض مساحة تخزين الجهاز الافتراضي.",
                        ),
                    },
                }
            ),
            "WhatsNewBackground": catalog(
                {
                    BACKGROUND_NOTE: {
                        "extractionState": "manual",
                        **entry(
                            ja="離れている間はAndroidを一時停止します。",
                            zh_Hans="离开时暂停Android。",
                            zh_Hant="離開時暫停Android。",
                            es="Android se pausa mientras estás fuera.",
                            ar="يتوقف Android مؤقتًا أثناء غيابك.",
                        ),
                    },
                }
            ),
            "WhatsNewJIT": catalog(
                {
                    JIT_NOTE: {
                        "extractionState": "manual",
                        **entry(
                            ja="JITを使えます。",
                            zh_Hans="可以使用JIT。",
                            zh_Hant="可以使用JIT。",
                            es="Puedes usar JIT.",
                            ar="يمكنك استخدام JIT.",
                        ),
                    },
                }
            ),
        }
        self.english_only = {
            "identical": [{"catalog": "Localizable", "key": "Retina", "reason": "a name"}],
            "required": [
                {"term": "Increased Memory Limit", "reason": "a name"},
                {"term": "Extended Virtual Addressing", "reason": "a name"},
            ],
            "english": [
                {
                    "text": "JIT",
                    "file": "Andarium/Andarium/Shared/Dev.swift",
                    "reason": "development only",
                }
            ],
        }
        self.sources = {"Andarium/Andarium/Shared/Dev.swift": 'Text(verbatim: "JIT")\n'}
        self.whats_new = [{"entries": [{"text": NOTE}]}]
        self.whats_new_background = [{"build": 1, "entries": [{"text": BACKGROUND_NOTE}]}]
        self.whats_new_jit = [{"build": 1, "entries": [{"text": JIT_NOTE}]}]
        supported = ", ".join(f'"{language}"' for language in ("Base", *sorted(LANGS)))
        self.project = (
            f'{{ "localizations": {{ "development": "en", "supported": [ {supported}, ], }},\n'
            '  "targets": [ {\n  "name": "Andarium",\n  "id": "A1",\n  "settings": {\n'
            f'    "INFOPLIST_KEY_NSMicrophoneUsageDescription": "{PERMISSION}"\n  }} }},\n'
            '  { "name": "AndariumPreview",\n    "id": "A2", "settings": {} } ] }\n'
        )

    def with_later_languages(self, held: dict) -> dict:
        """A catalog as it is written: a key that has translations and none in a language of LATER gets one there."""
        held = copy.deepcopy(held)
        for key, value in held["strings"].items():
            localizations = value.get("localizations")
            if localizations is None:
                continue
            english = localizations.get("en")
            # A text every language written here leaves in English, as a name or a label, stays so.
            kept = english or unit(key)
            unchanged = all(localizations.get(language) == kept for language in WRITTEN)
            for language in LATER:
                localizations.setdefault(
                    language,
                    kept if unchanged else made_from(self.script, language, key, english),
                )
        return held

    def write(self) -> pathlib.Path:
        for name, relative in self.script.CATALOGS.items():
            catalog_text = self.with_later_languages(self.files[name])
            self.put(relative, json.dumps(catalog_text, ensure_ascii=False, indent=2))
        self.put(self.script.ENGLISH_ONLY, json.dumps(self.english_only, indent=2))
        self.put(self.script.NOTE_FILES["WhatsNew"], json.dumps(self.whats_new, ensure_ascii=False))
        self.put(
            self.script.NOTE_FILES["WhatsNewBackground"],
            json.dumps(self.whats_new_background, ensure_ascii=False),
        )
        self.put(
            self.script.NOTE_FILES["WhatsNewJIT"],
            json.dumps(self.whats_new_jit, ensure_ascii=False),
        )
        self.put(self.script.PROJECT, self.project)
        for relative, text in self.sources.items():
            self.put(relative, text)
        return self.root

    def put(self, relative: str, text: str) -> None:
        path = self.root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")

    def string(self, catalog_name: str, key: str) -> dict:
        return self.files[catalog_name]["strings"][key]


class CheckTests(unittest.TestCase):
    def setUp(self) -> None:
        self.script = load_script()
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.tree = Tree(pathlib.Path(scratch.name), self.script)

    def problems(self) -> list[str]:
        return self.script.check(self.tree.write())

    def assertFinds(self, text: str, *also: str) -> None:
        """Some problem holds `text` and each of `also`."""
        found = self.problems()
        self.assertTrue(
            any(all(part in problem for part in (text, *also)) for problem in found),
            f"{(text, *also)!r} not reported; got {found}",
        )

    def test_the_real_tree_passes_its_own_check(self) -> None:
        run = subprocess.run(
            [sys.executable, "-B", str(SCRIPT), "check", "--root", str(REPOSITORY)],
            capture_output=True,
            text=True,
            stdin=subprocess.DEVNULL,
            timeout=BOUND_SECONDS,
            check=False,
        )
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertIn("the String Catalogs are complete", run.stdout)

    def test_the_fixture_passes(self) -> None:
        self.assertEqual(self.problems(), [])

    def test_a_missing_language(self) -> None:
        del self.tree.string("Localizable", "Virtual machine")["localizations"]["ja"]
        self.assertFinds("has no ja translation")

    def test_andarium_has_its_five_languages_and_those_of_the_chosen_that_have_arrived(
        self,
    ) -> None:
        languages = self.script.ANDARIUM_LANGUAGES
        self.assertEqual(languages[: len(WRITTEN)], WRITTEN)
        self.assertEqual(len(set(languages)), len(languages))
        self.assertLessEqual(set(languages[len(WRITTEN) :]), set(CHOSEN))
        # Every language of the set, and every one that may join it, has its rules.
        rules = {"en", *WRITTEN, *CHOSEN}
        self.assertEqual(set(self.script.PLURAL_CATEGORIES), rules)
        self.assertEqual(set(self.script.RETIRED_TERMS), rules - {"en"})
        self.assertEqual(self.script.TYPOGRAPHIC_LANGUAGES, tuple(CHOSEN))
        for language, expected in CHOSEN.items():
            with self.subTest(language=language):
                self.assertEqual(self.script.PLURAL_CATEGORIES[language], expected)
        # Arabic has the six categories of CLDR; only the forms for none, one and two may leave the number out.
        self.assertEqual(self.script.PLURAL_CATEGORIES["ar"], set(ARABIC_CATEGORIES))
        self.assertEqual(self.script.NUMBER_IN_WORDS_CATEGORIES, {"ar": {"zero", "one", "two"}})

    def found_in(self, language: str, value, key: str = "Virtual machine") -> list[str]:
        """The problems of a catalog whose one key has `value` as its only translation, in `language`."""
        localization = value if isinstance(value, dict) else unit(value)
        english = (
            {
                "en": {
                    "variations": {
                        "plural": {"one": unit("%lld file"), "other": unit("%lld files")}
                    }
                }
            }
            if "%lld" in key
            else {}
        )
        held = catalog({key: {"localizations": {**english, language: localization}}})
        self.tree.put("One/Localizable.xcstrings", json.dumps(held, ensure_ascii=False))
        problems = self.script.Problems()
        self.script.check_catalog(
            "Localizable",
            self.tree.root / "One/Localizable.xcstrings",
            {"identical": []},
            problems,
            (language,),
        )
        return problems.items

    def test_each_chosen_language_is_asked_for_each_of_its_plural_categories(self) -> None:
        for language, expected in CHOSEN.items():
            complete = {case: unit(f"%lld X {case}") for case in expected}
            plural = {"variations": {"plural": complete}}
            with self.subTest(language=language):
                self.assertEqual(self.found_in(language, plural, "%lld files"), [])
            for case in expected:
                rest = {name: held for name, held in complete.items() if name != case}
                if not rest:
                    continue
                with self.subTest(language=language, without=case):
                    found = self.found_in(language, {"variations": {"plural": rest}}, "%lld files")
                    self.assertEqual(len(found), 1, found)
                    self.assertIn(f"without {case!r}", found[0])
            with self.subTest(language=language, extra="two"):
                extra = {**complete, "two": unit("%lld X two")}
                found = self.found_in(language, {"variations": {"plural": extra}}, "%lld files")
                self.assertEqual(len(found), 1, found)
                self.assertIn("uses the plural category 'two'", found[0])

    def test_portuguese_may_write_a_form_for_zero_and_need_not(self) -> None:
        forms = {case: unit(f"%lld X {case}") for case in ("zero", "one", "many", "other")}
        self.assertEqual(
            self.found_in("pt-BR", {"variations": {"plural": forms}}, "%lld files"), []
        )
        found = self.found_in(
            "de",
            {"variations": {"plural": {c: unit(f"%lld X {c}") for c in ("zero", "one", "other")}}},
            "%lld files",
        )
        self.assertEqual(len(found), 1, found)
        self.assertIn("uses the plural category 'zero'", found[0])

    def test_a_word_a_chosen_glossary_retired(self) -> None:
        for language, value, term in (
            ("ru", "Гость подключён", "гость"),
            ("ru", "Перезапустить гостя?", "гость"),
            ("ru", "Гостевая система", "гостевой"),
            ("ru", "Ты можешь выбрать", "ты"),
            ("ru", "Выбери твой профиль", "ты"),
            ("uk", "Гість", "гість"),
            ("uk", "Перезапустити гостя?", "гість"),
            ("uk", "Гостьова система", "гостьовий"),
            ("uk", "Твій профіль", "ти"),
            ("uk", "Ти можеш", "ти"),
            ("uk", "Бокові кнопки", "бокові (write бічні)"),
            ("tr", "Konuk sistemi", "konuk"),
            ("tr", "Konuğu yeniden başlat", "konuk"),
            ("tr", "Misafir", "misafir"),
            ("tr", "Bunu sen seçtin", "sen"),
            ("tr", "Sanal makina", "makina (write makine)"),
            ("tr", "Yan anahtarlar", "yan anahtar (write yan düğme or yan tuş)"),
            ("de", "Der Gast läuft", "Gast"),
            ("de", "Das Gastsystem", "Gast"),
            ("de", "Alle Gäste", "Gast"),
            ("de", "Tippen Sie auf Weiter", "Sie"),
            ("de", "Das hilft, wenn Sie es brauchen", "Sie"),
            ("de", "Damit bleibt Ihr Speicher frei", "Sie"),
            ("fr", "La machine invitée", "invité"),
            ("fr", "Tu peux le faire", "tu"),
            ("fr", "Voici tes fichiers", "tu"),
            ("vi", "Máy khách", "máy khách"),
            ("vi", "Hệ điều hành khách", "máy khách"),
            ("vi", "Kính gửi Quý khách", "quý khách"),
            ("pt-BR", "Sistema convidado", "convidado"),
            ("pt-BR", "Sistema hóspede", "hóspede"),
            ("pt-BR", "Ecrã inteiro", "ecrã"),
            ("pt-BR", "Abrir ficheiro", "ficheiro"),
            ("pt-BR", "No telemóvel", "telemóvel"),
            ("pt-BR", "Cada utilizador", "utilizador"),
            ("pt-BR", "Palavra-passe", "palavra-passe"),
            ("pt-BR", "Partilhar", "partilhar"),
            ("pl", "Gość", "gość"),
            ("pl", "Uruchom gościa ponownie", "gość"),
            ("pl", "Goście", "gość"),
            ("pl", "System gościnny", "gość"),
            ("pl", "Czy Pan chce kontynuować?", "Pan, Pani"),
            ("pl", "Wybrane przez Panią", "Pan, Pani"),
            ("ko", "게스트를 다시 시작", "게스트"),
            ("ko", "당신의 기기", "당신"),
            ("ko", "가상 기계를 시작", "가상 기계"),
        ):
            with self.subTest(language=language, value=value):
                found = self.found_in(language, value)
                self.assertEqual(len(found), 1, found)
                self.assertTrue(
                    found[0].endswith(f"says {term}, which the glossary retired"), found[0]
                )

    def test_words_that_only_look_like_a_retired_one_are_fine(self) -> None:
        for language, value in (
            ("ru", "Гостиница по ГОСТу"),
            ("ru", "Ваш профиль и тысяча файлов"),
            ("uk", "Ваш профіль: тиша й бічні кнопки"),
            ("tr", "Konuşma, konum ve senkronizasyon"),
            ("tr", "Sanal makine ve yan tuşlar"),
            ("de", "Der Gastgeber. Sie startet gleich."),
            ("de", "Ihr Speicher bleibt frei"),
            ("fr", "Invitation pour vous, tout est prêt"),
            ("vi", "Máy ảo và khách sạn"),
            ("pt-BR", "Compartilhar o arquivo na tela"),
            ("pl", "Panel boczny i panorama"),
            ("ko", "가상 머신을 시작"),
        ):
            with self.subTest(language=language, value=value):
                self.assertEqual(self.found_in(language, value), [])

    def test_a_retired_word_written_with_combining_marks_is_found(self) -> None:
        # NFD: each vowel and then U+0301, the accent on its own.
        decomposed = "Ma\u0301y kha\u0301ch"
        self.assertNotEqual(decomposed, "Máy khách")
        found = self.found_in("vi", decomposed)
        self.assertEqual(len(found), 1, found)
        self.assertIn("says máy khách", found[0])

    def test_a_chosen_language_writes_its_own_quotation_marks(self) -> None:
        for language in CHOSEN:
            for value in ('X "Y" Z', "X 'Y' Z"):
                with self.subTest(language=language, value=value):
                    found = self.found_in(language, value)
                    self.assertEqual(len(found), 1, found)
                    self.assertIn("straight quotation mark or apostrophe", found[0])
            with self.subTest(language=language, value="curly"):
                self.assertEqual(self.found_in(language, "X “Y” „Z“ «W» ’ X"), [])
        # The five written before them are not held to the rule.
        self.assertEqual(self.found_in("es", 'La app "X"'), [])

    def test_a_letter_of_the_neighbouring_alphabet_is_found(self) -> None:
        for language, value, neighbour in (
            ("ru", "Настройки і звук", "Ukrainian"),
            ("uk", "Налаштування ы", "Russian"),
        ):
            with self.subTest(language=language):
                found = self.found_in(language, value)
                self.assertEqual(len(found), 1, found)
                self.assertIn(f"has a {neighbour} letter", found[0])
        self.assertEqual(self.found_in("ru", "Всё это ваше"), [])
        self.assertEqual(self.found_in("uk", "Її налаштування є"), [])

    def test_french_high_punctuation_keeps_to_its_word(self) -> None:
        for value in (
            "Continuer ?",
            "Attention !",
            "Nom : x",
            "Un ; deux",
            "« x »",
            "a « x\u00a0»",
        ):
            with self.subTest(value=value):
                found = self.found_in("fr", value)
                self.assertEqual(len(found), 1, found)
                self.assertIn("ordinary space", found[0])
        for value in (
            "Continuer\u00a0?",
            "Attention\u202f!",
            "Nom\u00a0: x",
            "«\u00a0x\u00a0»",
            "%@:%@",
        ):
            with self.subTest(value=value):
                key = "%@:%@" if value.startswith("%") else "Virtual machine"
                self.assertEqual(self.found_in("fr", value, key), [])
        # Another language's spacing is not French's.
        self.assertEqual(self.found_in("de", "Nom : x"), [])

    def test_a_term_may_carry_a_korean_particle(self) -> None:
        for term, value, keeps in (
            ("Root", "Root를 켜세요", True),
            ("Increased Memory Limit", "Increased Memory Limit을 켜세요", True),
            ("Root", "Rooting", False),
            ("Root", "Rootё", False),
        ):
            with self.subTest(value=value):
                self.assertEqual(self.script.holds_term(term, value), keeps)

    def test_the_notice_may_be_titled_in_turkish(self) -> None:
        notice = "No Google apps"
        for value in ("Google Uygulaması Yok", "Google Uygulamaları Yok", "Google uygulaması yok"):
            with self.subTest(value=value):
                self.assertEqual(self.found_in("tr", value, notice), [])
        for value in ("Google Haritalar Yok", "Google Uygulama Mağazası Yok"):
            with self.subTest(value=value):
                found = self.found_in("tr", value, notice)
                self.assertEqual(len(found), 1, found)
                self.assertIn("names a Google product", found[0])

    def test_a_google_name_in_cyrillic_or_hangul_is_a_google_name(self) -> None:
        for language, value in (
            ("ru", "Нужен гугл"),
            ("uk", "Відео на ютуб"),
            ("ko", "구글 앱"),
            ("ko", "유튜브"),
            ("ko", "플레이 스토어"),
        ):
            with self.subTest(value=value):
                found = self.found_in(language, value)
                self.assertEqual(len(found), 1, found)
                self.assertIn("names a Google product", found[0])

    def test_a_missing_spanish_translation_in_every_catalog(self) -> None:
        for name in self.tree.files:
            with self.subTest(catalog=name):
                self.setUp()
                key = next(
                    key
                    for key, value in self.tree.files[name]["strings"].items()
                    if "localizations" in value
                )
                del self.tree.string(name, key)["localizations"]["es"]
                self.assertFinds("has no es translation")

    def test_a_catalog_of_another_application_keeps_its_own_languages(self) -> None:
        """Deckarium's catalog has ja, zh-Hans and zh-Hant; asking it for es or ar would fail it, and an es or ar
        it carried would be a language its application does not have."""
        path = self.tree.root / "Other/Localizable.xcstrings"
        self.tree.put(
            "Other/Localizable.xcstrings",
            json.dumps(
                catalog(
                    {
                        "Virtual machine": {
                            "localizations": {
                                "ja": unit("仮想マシン"),
                                "zh-Hans": unit("虚拟机"),
                                "zh-Hant": unit("虛擬機器"),
                            }
                        }
                    }
                ),
                ensure_ascii=False,
            ),
        )
        problems = self.script.Problems()
        self.script.check_catalog("Localizable", path, {"identical": []}, problems)
        self.assertEqual(problems.items, [])
        problems = self.script.Problems()
        self.script.check_catalog(
            "Localizable", path, {"identical": []}, problems, self.script.ANDARIUM_LANGUAGES
        )
        missing = self.script.ANDARIUM_LANGUAGES[len(self.script.LANGUAGES) :]
        self.assertEqual(len(problems.items), len(missing), problems.items)
        for language, problem in zip(missing, problems.items, strict=True):
            self.assertIn(f"has no {language} translation", problem)

    def test_a_spanish_value_not_marked_translated(self) -> None:
        self.tree.string("AndariumCore", "Paused")["localizations"]["es"] = unit(
            "En pausa", "needs_review"
        )
        self.assertFinds("(es): is in the state 'needs_review'")

    def test_an_empty_spanish_value(self) -> None:
        self.tree.string("Localizable", "Virtual machine")["localizations"]["es"] = unit(" ")
        self.assertFinds("(es): is empty")

    def test_a_spanish_value_left_in_english(self) -> None:
        self.tree.string("Localizable", "Virtual machine")["localizations"]["es"] = unit(
            "Virtual machine"
        )
        self.assertFinds("(es): is an English form of the key")

    def test_a_spanish_value_that_differs_from_the_english_only_in_case(self) -> None:
        self.tree.string("Localizable", "Virtual machine")["localizations"]["es"] = unit(
            "Virtual Machine"
        )
        self.assertFinds("(es): differs from the English text")

    def test_a_spanish_value_kept_in_english_is_fine_only_on_the_list(self) -> None:
        self.tree.files["Localizable"]["strings"]["Root"] = entry(
            ja="ルート", zh_Hans="根", zh_Hant="根", es="Root", ar="الجذر"
        )
        self.assertFinds("(es): is an English form of the key")
        self.tree.english_only["identical"].append(
            {"catalog": "Localizable", "key": "Root", "reason": "a name"}
        )
        self.assertEqual(self.problems(), [])

    # What every language keeps as the English writes it: the label Root, the unit dpi, Apple's capability names.
    RESTART = "Starting with root didn\u2019t finish. Turn it on again under Root."
    CAPABILITY_NOTE = (
        "Home now warns when Andarium was installed without the Increased Memory Limit capability"
    )

    def keep(self, key: str, term: str, **values: str) -> None:
        """A key of the catalog every language keeps `term` in, on the `required` list, with the translations given."""
        self.tree.files["Localizable"]["strings"][key] = entry(**values)
        self.tree.english_only["required"].append(
            {"catalog": "Localizable", "key": key, "term": term, "reason": "kept"}
        )

    def put_root(self, es: str, ar: str = "Root") -> None:
        self.keep("Root", "Root", ja="Root", zh_Hans="Root", zh_Hant="Root", es=es, ar=ar)
        self.tree.english_only["identical"].append(
            {"catalog": "Localizable", "key": "Root", "reason": "a name"}
        )

    def put_dpi(self, es: str, ar: str = "%lld\u00a0dpi") -> None:
        self.keep(
            "%lld dpi",
            "dpi",
            ja="%lld dpi",
            zh_Hans="%lld dpi",
            zh_Hant="%lld dpi",
            es=es,
            ar=ar,
        )
        self.tree.english_only["identical"].append(
            {"catalog": "Localizable", "key": "%lld dpi", "reason": "a unit"}
        )

    def put_capability_note(
        self, es: str, ar: str = "تنبيه عند غياب إمكانية Increased Memory Limit"
    ) -> None:
        note = self.CAPABILITY_NOTE
        self.tree.files["WhatsNew"]["strings"][note] = {
            "extractionState": "manual",
            **entry(
                ja="Increased Memory Limit機能なしの場合に警告します",
                zh_Hans="缺少Increased Memory Limit功能时提示",
                zh_Hant="缺少Increased Memory Limit功能時提示",
                es=es,
                ar=ar,
            ),
        }
        self.tree.whats_new[0]["entries"].append({"title": NOTE, "text": note})

    def test_the_label_root_is_required_in_every_language(self) -> None:
        self.put_root("Root")
        self.assertEqual(self.problems(), [])
        self.put_root("Raíz")
        self.assertFinds("(es): does not keep 'Root' as the English writes it")
        self.put_root("Root", ar="الجذر")
        self.assertFinds("(ar): does not keep 'Root' as the English writes it")

    def test_the_unit_dpi_is_required_in_every_language(self) -> None:
        self.put_dpi("%lld dpi")
        self.assertEqual(self.problems(), [])
        self.put_dpi("%lld ppp")
        self.assertFinds("(es): does not keep 'dpi' as the English writes it")
        self.put_dpi("%lld dpi", ar="كثافة %lld نقطة")
        self.assertFinds("(ar): does not keep 'dpi' as the English writes it")

    def test_a_capability_name_is_required_wherever_a_value_names_it(self) -> None:
        self.put_capability_note(
            "Inicio avisa si Andarium se instaló sin la capacidad Increased Memory Limit"
        )
        self.assertEqual(self.problems(), [])
        self.put_capability_note(
            "Inicio avisa si Andarium se instaló sin la capacidad Límite de memoria ampliado"
        )
        self.assertFinds("(es): does not keep 'Increased Memory Limit' as the English writes it")
        self.put_capability_note(
            "Inicio avisa si Andarium se instaló sin la capacidad Increased Memory Limit",
            ar="تنبيه عند غياب إمكانية الذاكرة الموسّعة",
        )
        self.assertFinds("(ar): does not keep 'Increased Memory Limit' as the English writes it")
        # The other name, in a key of another catalog.
        self.tree.files["AndariumCore"]["strings"]["Without Extended Virtual Addressing"] = entry(
            ja="Extended Virtual Addressingなし",
            zh_Hans="没有Extended Virtual Addressing",
            zh_Hant="沒有Extended Virtual Addressing",
            es="Sin direccionamiento virtual extendido",
            ar="بدون Extended Virtual Addressing",
        )
        self.assertFinds(
            "(es): does not keep 'Extended Virtual Addressing' as the English writes it"
        )
        self.tree.string("AndariumCore", "Without Extended Virtual Addressing")["localizations"][
            "ar"
        ] = unit("بدون العنونة الافتراضية الموسّعة")
        self.assertFinds(
            "(ar): does not keep 'Extended Virtual Addressing' as the English writes it"
        )
        self.tree.string("AndariumCore", "Without Extended Virtual Addressing")["localizations"][
            "ja"
        ] = unit("アドレス拡張なし")
        self.assertFinds(
            "(ja): does not keep 'Extended Virtual Addressing' as the English writes it"
        )

    def test_the_section_reference_of_the_restart_message_keeps_the_label(self) -> None:
        self.keep(
            self.RESTART,
            "Root",
            ja="rootでの起動が完了しませんでした。“Root”でもう一度オンにできます。",
            zh_Hans="使用Root启动未能完成。你可以在“Root”中重新开启。",
            zh_Hant="使用Root啟動未能完成。你可以在「Root」中重新開啟。",
            es="El inicio con acceso root quedó incompleto. Puedes volver a activarlo en Root.",
            ar="تعذّر إكمال البدء بصلاحيات root. يمكنك تفعيله من جديد ضمن «Root».",
        )
        self.assertEqual(self.problems(), [])
        self.tree.string("Localizable", self.RESTART)["localizations"]["es"] = unit(
            "El inicio con acceso root quedó incompleto. Puedes volver a activarlo en Raíz."
        )
        self.assertFinds("(es): does not keep 'Root' as the English writes it")
        self.tree.string("Localizable", self.RESTART)["localizations"]["ar"] = unit(
            "تعذّر إكمال البدء بصلاحيات root. يمكنك تفعيله من جديد ضمن «الجذر»."
        )
        self.assertFinds("(ar): does not keep 'Root' as the English writes it")

    def test_acceso_root_in_a_spanish_sentence_stays_allowed(self) -> None:
        self.put_root("Root")
        self.tree.files["Localizable"]["strings"]["Root is on"] = entry(
            ja="rootはオンです",
            zh_Hans="Root已开启",
            zh_Hant="Root已開啟",
            es="El acceso root está activado",
            ar="تم تفعيل root",
        )
        self.assertEqual(self.problems(), [])

    def test_a_required_term_is_a_whole_word_not_a_substring(self) -> None:
        for text in ("%lld dpix", "%lld xdpi", "%lld dpi2", "%lld_dpi"):
            with self.subTest(text=text):
                self.setUp()
                self.put_dpi(text)
                self.assertFinds(
                    "(es): does not keep 'dpi' as the English writes it, as a whole word"
                )
        # A term ends where punctuation or spacing does, and may stand against Chinese or Japanese text.
        for text in ("%lld dpi", "%lld dpi.", "Densidad: %lld dpi, o más", "(%lld dpi)"):
            with self.subTest(text=text):
                self.setUp()
                self.put_dpi(text)
                self.assertEqual(self.problems(), [])

    def test_a_longer_name_does_not_hold_a_required_capability_name(self) -> None:
        self.put_capability_note(
            "Inicio avisa si Andarium se instaló sin la capacidad Increased Memory Limit"
        )
        self.assertEqual(self.problems(), [])
        for text in (
            "缺少Increased Memory Limits功能时提示",
            "缺少Increased Memory Limiter功能时提示",
            "缺少Increased Memory Limit2功能时提示",
        ):
            with self.subTest(text=text):
                self.tree.string("WhatsNew", self.CAPABILITY_NOTE)["localizations"]["zh-Hans"] = (
                    unit(text)
                )
                self.assertFinds(
                    "(zh-Hans): does not keep 'Increased Memory Limit' as the English writes it, as a whole word"
                )

    def test_a_label_the_english_is_carries_it_unchanged(self) -> None:
        for text in ("Rootear", "Root access", " Root", "Root "):
            with self.subTest(text=text):
                self.setUp()
                self.put_root(text)
                self.assertFinds(
                    "(es): does not keep 'Root' as the English writes it: the English is that label itself"
                )
        self.setUp()
        self.put_root("Root")
        self.assertEqual(self.problems(), [])

    def test_acceso_root_stays_allowed_beside_the_label_and_does_not_stand_for_it(self) -> None:
        self.keep(
            self.RESTART,
            "Root",
            ja="rootでの起動が完了しませんでした。“Root”でもう一度オンにできます。",
            zh_Hans="使用Root启动未能完成。你可以在“Root”中重新开启。",
            zh_Hant="使用Root啟動未能完成。你可以在「Root」中重新開啟。",
            es="Activa el acceso root en Root si el inicio con acceso root quedó incompleto.",
            ar="فعّل صلاحيات root ضمن «Root» إن تعذّر إكمال البدء بها.",
        )
        self.assertEqual(self.problems(), [])
        self.tree.string("Localizable", self.RESTART)["localizations"]["es"] = unit(
            "Activa el acceso root si el inicio con acceso root quedó incompleto."
        )
        self.assertFinds("(es): does not keep 'Root' as the English writes it")

    CAPABILITY = "Increased Memory Limit"

    def put_device_note(
        self, es_iphone: str, es_other: str = "Instalación completa", **more: dict
    ) -> None:
        """A What's New note that names the capability on the iPhone and says the installation is complete on the
        other devices, in every language, English included; `more` adds a branch to a language."""
        capability = self.CAPABILITY
        languages = {
            "en": (
                f"Home warns when Andarium lacks the {capability} capability",
                "Installation complete",
            ),
            "ja": (f"{capability}機能がない場合に警告します", "インストールが完了しました"),
            "zh-Hans": (f"缺少{capability}功能时提示", "安装完成"),
            "zh-Hant": (f"缺少{capability}功能時提示", "安裝完成"),
            "es": (es_iphone, es_other),
            "ar": (
                f"تنبيه عند غياب إمكانية {capability}",
                "اكتمل التثبيت",
            ),
        }
        note = self.CAPABILITY_NOTE
        self.tree.files["WhatsNew"]["strings"][note] = {
            "extractionState": "manual",
            "localizations": {
                language: self.by_device(
                    iphone=unit(iphone),
                    other=unit(other),
                    **more.get(language.replace("-", "_"), {}),
                )
                for language, (iphone, other) in languages.items()
            },
        }
        self.tree.whats_new[0]["entries"].append({"title": NOTE, "text": note})

    def test_the_capability_name_is_required_only_in_the_variation_whose_english_names_it(
        self,
    ) -> None:
        # The name on the iPhone branch in every language, an installation-complete message on the other branch,
        # English included: the other branch has no name to keep.
        self.put_device_note("Inicio avisa si falta la capacidad Increased Memory Limit")
        self.assertEqual(self.problems(), [])
        # Naming the capability on the other branch as well is allowed, and not required.
        self.setUp()
        self.put_device_note(
            "Inicio avisa si falta la capacidad Increased Memory Limit",
            "Increased Memory Limit instalada",
        )
        self.assertEqual(self.problems(), [])

    def test_removing_the_capability_name_from_a_branch_whose_english_has_it_is_refused(
        self,
    ) -> None:
        self.put_device_note("Inicio avisa si falta la capacidad de memoria ampliada")
        self.assertFinds(
            "(es/device iphone): does not keep 'Increased Memory Limit' as the English writes it"
        )
        self.setUp()
        self.put_device_note("Inicio avisa si falta la capacidad Increased Memory Limit")
        self.tree.string("WhatsNew", self.CAPABILITY_NOTE)["localizations"]["ja"]["variations"][
            "device"
        ]["iphone"] = unit("機能がない場合に警告します")
        self.assertFinds(
            "(ja/device iphone): does not keep 'Increased Memory Limit' as the English writes it"
        )

    def test_a_translated_leaf_with_no_english_branch_is_checked_against_the_plain_english_text(
        self,
    ) -> None:
        # The English varies by device and the key names nothing: a plain translation, and a branch the English
        # has no counterpart of, have the plain text to answer to, which holds no capability name.
        self.tree.files["Localizable"]["strings"]["install.done"] = {
            "localizations": {
                "en": self.by_device(
                    iphone=unit(f"Home warns when Andarium lacks the {self.CAPABILITY} capability"),
                    other=unit("Installation complete"),
                ),
                "ja": unit("インストールが完了しました"),
                "zh-Hans": unit("安装完成"),
                "zh-Hant": unit("安裝完成"),
                "es": unit("Instalación completa"),
                "ar": unit("اكتمل التثبيت"),
            }
        }
        self.assertEqual(self.problems(), [])
        self.tree.string("Localizable", "install.done")["localizations"]["es"] = self.by_device(
            iphone=unit(f"Inicio avisa si falta la capacidad {self.CAPABILITY}"),
            other=unit("Instalación completa"),
            ipad=unit("Instalación completa en iPad"),
        )
        self.assertEqual(self.problems(), [])

    def test_a_branch_the_english_does_not_have_is_held_to_the_plain_english_text(self) -> None:
        # The key names the capability, so its plain English does, and so must a branch with no English counterpart.
        self.put_device_note(
            "Inicio avisa si falta la capacidad Increased Memory Limit",
            es={"ipad": unit("Inicio avisa si falta la capacidad de memoria ampliada")},
        )
        self.assertFinds(
            "(es/device ipad): does not keep 'Increased Memory Limit' as the English writes it"
        )
        self.setUp()
        self.put_device_note(
            "Inicio avisa si falta la capacidad Increased Memory Limit",
            es={"ipad": unit("Inicio avisa si falta la capacidad Increased Memory Limit")},
        )
        self.assertEqual(self.problems(), [])

    def test_a_device_wrapped_translation_keeps_the_terms_of_the_plain_english_plural_it_answers(
        self,
    ) -> None:
        # Only the English "other" names the capability; each device branch of the Spanish "other" answers to it.
        def pair(other: str) -> dict:
            return self.by_plural(one=unit("%lld aplicación"), other=unit(other))

        self.tree.files["Localizable"]["strings"]["%lld apps"] = {
            "localizations": {
                "en": self.by_plural(
                    one=unit("%lld app"), other=unit(f"%lld apps have the {self.CAPABILITY}")
                ),
                **{
                    lang: self.by_plural(other=unit(f"%lld X {self.CAPABILITY}"))
                    for lang in OTHER_ONLY
                },
                "es": self.by_device(
                    iphone=pair(f"%lld aplicaciones con {self.CAPABILITY}"),
                    ipad=pair(f"%lld aplicaciones con {self.CAPABILITY}"),
                ),
                "ar": self.by_device(
                    iphone=arabic_plural(f"%lld\u00a0X {self.CAPABILITY}"),
                    ipad=arabic_plural(f"%lld\u00a0X {self.CAPABILITY}"),
                ),
            }
        }
        self.assertEqual(self.problems(), [])
        self.tree.string("Localizable", "%lld apps")["localizations"]["es"]["variations"]["device"][
            "ipad"
        ] = pair("%lld aplicaciones con memoria ampliada")
        self.assertFinds(
            "(es/device ipad/plural other): does not keep 'Increased Memory Limit' as the English writes it"
        )
        self.tree.string("Localizable", "%lld apps")["localizations"]["ar"]["variations"]["device"][
            "ipad"
        ] = arabic_plural("%lld\u00a0X")
        self.assertFinds(
            "(ar/device ipad/plural other): does not keep 'Increased Memory Limit' as the English writes it"
        )

    def test_a_plural_translation_of_a_plain_english_text_answers_to_that_text(self) -> None:
        # A named key: the English is one plain value that names the capability, the key does not, and the Spanish
        # varies by plural, as the English does not: each case keeps the name the English text holds.
        self.tree.files["Localizable"]["strings"]["files.note"] = {
            "localizations": {
                "en": unit(f"%lld files need the {self.CAPABILITY}"),
                **{lang: unit(f"%lld X {self.CAPABILITY}") for lang in OTHER_ONLY},
                "es": self.by_plural(
                    one=unit(f"%lld archivo necesita {self.CAPABILITY}"),
                    other=unit(f"%lld archivos necesitan {self.CAPABILITY}"),
                ),
                "ar": arabic_plural(f"%lld\u00a0X {self.CAPABILITY}"),
            }
        }
        self.assertEqual(self.problems(), [])
        self.tree.string("Localizable", "files.note")["localizations"]["es"]["variations"][
            "plural"
        ]["other"] = unit("%lld archivos necesitan memoria ampliada")
        self.assertFinds(
            "(es/plural other): does not keep 'Increased Memory Limit' as the English writes it"
        )
        self.tree.string("Localizable", "files.note")["localizations"]["ar"]["variations"][
            "plural"
        ]["few"] = unit("%lld\u00a0X")
        self.assertFinds(
            "(ar/plural few): does not keep 'Increased Memory Limit' as the English writes it"
        )

    def test_a_rule_with_a_malformed_term_or_place_is_reported_and_kept_out_of_the_matching(
        self,
    ) -> None:
        for rule in (
            {"term": 5, "reason": "x"},
            {"term": ["Root"], "reason": "x"},
            {"term": None, "reason": "x"},
            {"term": "", "reason": "x"},
            {"term": True, "reason": "x"},
            {"catalog": ["Localizable"], "key": "Root", "term": "Root", "reason": "x"},
            {"catalog": "Localizable", "key": 5, "term": "Root", "reason": "x"},
            {"catalog": "Localizable", "key": ["Root"], "term": "Root", "reason": "x"},
        ):
            with self.subTest(rule=rule):
                self.setUp()
                self.tree.english_only["required"].append(rule)
                self.assertFinds("a 'required' entry needs a term and a reason")
                # It matches nothing: no value is asked to keep what it names.
                self.assertFalse(
                    any("does not keep" in problem for problem in self.problems()), self.problems()
                )

    def test_a_malformed_rule_does_not_stop_the_valid_ones_from_applying(self) -> None:
        self.tree.english_only["required"].insert(0, {"term": 5, "reason": "x"})
        self.put_capability_note(
            "Inicio avisa si Andarium se instaló sin la capacidad Límite de memoria ampliado"
        )
        self.assertFinds("a 'required' entry needs a term and a reason")
        self.assertFinds("(es): does not keep 'Increased Memory Limit' as the English writes it")

    def test_a_list_that_is_not_a_list_or_an_entry_that_is_not_an_object_is_reported(self) -> None:
        for name in ("identical", "required", "english"):
            with self.subTest(name=name, shape="not a list"):
                self.setUp()
                self.tree.english_only[name] = {"term": "Root", "reason": "x"}
                self.assertFinds(f"the {name!r} list is not a list")
            for entry in ("Root", 5, None, ["Root"], True):
                with self.subTest(name=name, entry=entry):
                    self.setUp()
                    self.tree.english_only[name] = [entry]
                    self.assertFinds(f"an entry of the {name!r} list is not an object: {entry!r}")

    def test_an_identical_or_english_entry_whose_value_is_no_text_is_reported(self) -> None:
        for name, entry, message in (
            (
                "identical",
                {"catalog": "Localizable", "key": ["Retina"], "reason": "x"},
                "an 'identical' entry needs a catalog",
            ),
            (
                "identical",
                {"catalog": ["Localizable"], "key": "Retina", "reason": "x"},
                "an 'identical' entry needs a catalog",
            ),
            (
                "english",
                {"text": 5, "file": "Andarium/Andarium/Shared/Dev.swift", "reason": "x"},
                "an 'english' entry needs text, file and reason",
            ),
            (
                "english",
                {"text": "JIT", "file": ["Dev.swift"], "reason": "x"},
                "an 'english' entry needs text, file and reason",
            ),
        ):
            with self.subTest(name=name, entry=entry):
                self.setUp()
                self.tree.english_only[name].append(entry)
                self.assertFinds(message)

    def test_an_english_only_file_that_is_not_an_object_is_reported(self) -> None:
        self.tree.english_only = ["required"]
        self.assertFinds("english-only.json: is not a JSON object")

    def test_a_required_key_that_is_gone_or_a_malformed_entry(self) -> None:
        self.tree.english_only["required"].append(
            {"catalog": "Localizable", "key": "Gone", "term": "Gone", "reason": "none"}
        )
        self.assertFinds(
            "the `required` list in Andarium/Localization/english-only.json names 'Gone'"
        )
        self.setUp()
        self.tree.english_only["required"].append({"term": "Root"})
        self.assertFinds("a 'required' entry needs a term and a reason")
        self.setUp()
        self.tree.english_only["required"].append({"key": "Root", "term": "Root", "reason": "kept"})
        self.assertFinds("a 'required' entry needs a term and a reason")

    def test_the_real_list_requires_the_label_the_unit_the_restart_message_and_the_capabilities(
        self,
    ) -> None:
        required = json.loads((REPOSITORY / self.script.ENGLISH_ONLY).read_text(encoding="utf-8"))[
            "required"
        ]
        keyed = {
            (entry["catalog"], entry["key"]): entry["term"] for entry in required if "key" in entry
        }
        self.assertEqual(keyed[("Localizable", "Root")], "Root")
        self.assertEqual(keyed[("Localizable", "%lld dpi")], "dpi")
        self.assertEqual(keyed[("Localizable", self.RESTART)], "Root")
        self.assertEqual(
            {entry["term"] for entry in required if "key" not in entry},
            {"Increased Memory Limit", "Extended Virtual Addressing"},
        )

    def test_a_spanish_placeholder_that_is_missing_or_wrong(self) -> None:
        for text in ("%1$@", "%1$@ de %2$d", "%@ de"):
            with self.subTest(text=text):
                self.setUp()
                self.tree.string("Localizable", "%@ of %@")["localizations"]["es"] = unit(text)
                self.assertFinds("(es): its specifiers")
        self.tree.string("Localizable", "%@ of %@")["localizations"]["es"] = unit("%2$@/%@")
        self.assertFinds("mixes positional and plain")

    def test_spanish_may_reorder_its_specifiers_with_positions(self) -> None:
        self.tree.string("Localizable", "%@ of %@")["localizations"]["es"] = unit("%2$@, %1$@")
        self.assertEqual(self.problems(), [])

    def test_an_unescaped_percent_in_a_spanish_value(self) -> None:
        self.tree.string("AndariumCore", "Paused")["localizations"]["es"] = unit(
            "En pausa al 100%."
        )
        self.assertFinds("(es): has a `%` that is not a format specifier")

    def test_a_spanish_percent_sign_in_a_whats_new_note_is_fine_and_a_doubled_one_is_not(
        self,
    ) -> None:
        self.put_percent_note(
            ja="最大100%高速です。",
            zh_Hans="最多快100%。",
            zh_Hant="最多快100%。",
            es="Hasta un 100% más rápido.",
            ar="أسرع بنسبة تصل إلى 100%.",
        )
        self.assertEqual(self.problems(), [])
        self.put_percent_note(
            ja="最大100%高速です。",
            zh_Hans="最多快100%。",
            zh_Hant="最多快100%。",
            es="Hasta un 100%% más rápido.",
            ar="أسرع بنسبة تصل إلى 100%.",
        )
        self.assertFinds("(es): has `%%` in a table that is shown as written")

    def test_a_spanish_plural_category_the_language_does_not_use(self) -> None:
        plural = self.tree.string("Localizable", "%lld snapshots")["localizations"]["es"][
            "variations"
        ]["plural"]
        plural["few"] = unit("%lld Xs")
        self.assertFinds("plural category 'few', which es does not have")

    def test_spanish_many_is_accepted_beside_one_and_other_and_never_required(self) -> None:
        plural = self.tree.string("Localizable", "%lld snapshots")["localizations"]["es"][
            "variations"
        ]["plural"]
        self.assertEqual(self.problems(), [])  # one and other alone are complete
        plural["many"] = unit("%lld Xs de")
        self.assertEqual(self.problems(), [])  # many beside them is Xcode's own CLDR form
        del plural["one"]
        self.assertFinds("(es): has plural variations without 'one'")  # many does not stand for one
        # Only Spanish has it: Japanese and Chinese write "other" alone, and English does not use it.
        self.setUp()
        self.tree.string("Localizable", "%lld snapshots")["localizations"]["ja"]["variations"][
            "plural"
        ]["many"] = unit("%lld X")
        self.assertFinds("plural category 'many', which ja does not have")

    def test_a_spanish_plural_without_other(self) -> None:
        plural = self.tree.string("Localizable", "%lld snapshots")["localizations"]["es"][
            "variations"
        ]["plural"]
        del plural["other"]
        self.assertFinds("(es): has plural variations without 'other'")

    def test_a_spanish_plural_without_one(self) -> None:
        # "1 instantáneas": Spanish has a singular, so a plural without it is a defect.
        plural = self.tree.string("Localizable", "%lld snapshots")["localizations"]["es"][
            "variations"
        ]["plural"]
        del plural["one"]
        self.assertFinds("(es): has plural variations without 'one'")

    def test_a_plain_spanish_string_where_the_english_has_one_and_other(self) -> None:
        self.tree.string("Localizable", "%lld snapshots")["localizations"]["es"] = unit(
            "%lld instantáneas"
        )
        self.assertFinds("(es): has no plural variations, as the English has")

    def test_an_empty_spanish_plural_object(self) -> None:
        self.tree.string("Localizable", "%lld snapshots")["localizations"]["es"] = {
            "variations": {"plural": {}}
        }
        self.assertFinds("(es): has plural variations without 'one', 'other'")

    def test_japanese_and_chinese_may_be_plain_where_the_english_varies(self) -> None:
        # They have no "one": a plain string is one form for every count.
        for language in ("ja", "zh-Hans", "zh-Hant"):
            self.tree.string("Localizable", "%lld snapshots")["localizations"][language] = unit(
                "%lld X"
            )
        self.assertEqual(self.problems(), [])

    def test_an_english_plural_without_one(self) -> None:
        plural = self.tree.string("Localizable", "%lld snapshots")["localizations"]["en"][
            "variations"
        ]["plural"]
        del plural["one"]
        self.assertFinds("(en): has plural variations without 'one'")

    @staticmethod
    def substituted(
        lead: str = "", name: str = "files", argument: int = 1, prefix: str = "", **cases: dict
    ) -> dict:
        """A localization whose count is a substitution (`%#@files@`), as Xcode writes a plural inside a sentence."""
        return {
            "stringUnit": {"state": "translated", "value": f"{prefix}%#@{name}@{lead}"},
            "substitutions": {
                name: {
                    "argNum": argument,
                    "formatSpecifier": "lld",
                    "variations": {"plural": cases},
                }
            },
        }

    @staticmethod
    def by_plural(**cases: dict) -> dict:
        return {"variations": {"plural": cases}}

    @staticmethod
    def by_device(**branches: dict) -> dict:
        return {"variations": {"device": branches}}

    ARABIC_FILES = {
        "zero": "لا ملفات",
        "one": "ملف واحد",
        "two": "ملفان",
        "few": "ملفات",
        "many": "ملفًا",
        "other": "ملف",
    }

    def arabic_substituted(self, name: str = "files", **changes: dict) -> dict:
        """The Arabic of `files.in`: a substitution of six cases, behind U+200F because `%#@` and the name begin it
        with Latin letters."""
        cases = {case: unit(text) for case, text in self.ARABIC_FILES.items()} | changes
        return self.substituted(" في المجموع", name=name, prefix=RLM, **cases)

    def put_files(self, es: dict, ar: dict | None = None) -> None:
        """A key whose count is a substitution in every language, Spanish and Arabic as given."""
        self.tree.files["Localizable"]["strings"]["files.in"] = {
            "localizations": {
                "en": self.substituted(one=unit("file"), other=unit("files")),
                "ja": self.substituted("個", other=unit("ファイル")),
                "zh-Hans": self.substituted("个", other=unit("文件")),
                "zh-Hant": self.substituted("個", other=unit("檔案")),
                "es": es,
                "ar": ar if ar is not None else self.arabic_substituted(),
            }
        }

    def put_selected(self, es: dict, ar: dict | None = None) -> None:
        """The `%lld selected` shape: no English variation of its own, a plural where the language has one."""
        self.tree.files["Localizable"]["strings"]["%lld selected"] = {
            "localizations": {
                **{lang: self.by_plural(other=unit("%lld X")) for lang in OTHER_ONLY},
                "es": es,
                "ar": ar if ar is not None else arabic_plural(),
            }
        }

    def test_a_plural_in_a_substitution_carries_every_category_of_its_language(self) -> None:
        self.put_files(self.substituted(" en total", one=unit("archivo"), other=unit("archivos")))
        self.assertEqual(self.problems(), [])
        del self.tree.string("Localizable", "files.in")["localizations"]["es"]["substitutions"][
            "files"
        ]["variations"]["plural"]["one"]
        self.assertFinds("(es/substitution files): has plural variations without 'one'")
        self.tree.string("Localizable", "files.in")["localizations"]["es"] = unit(
            "archivos en total"
        )
        self.assertFinds("(es/substitution files): has no plural variations, as the English has")

    def test_a_substitution_renamed_with_its_reference_is_the_same_plural(self) -> None:
        # The local name and the `%#@total@` that refers to it change together; argNum, formatSpecifier and both forms stay.
        self.put_files(
            self.substituted(" en total", name="total", one=unit("archivo"), other=unit("archivos"))
        )
        self.assertEqual(self.problems(), [])
        # The renamed plural is walked as the original is.
        del self.tree.string("Localizable", "files.in")["localizations"]["es"]["substitutions"][
            "total"
        ]["variations"]["plural"]["one"]
        self.assertFinds("(es/substitution total): has plural variations without 'one'")

    def test_a_substitution_is_the_argument_it_counts_not_the_name_it_has(self) -> None:
        # The same local name over another argument is no plural of the English's argument.
        self.put_files(
            self.substituted(" en total", argument=2, one=unit("archivo"), other=unit("archivos"))
        )
        self.assertFinds("(es/substitution files): has no plural variations, as the English has")

    def test_a_required_plural_case_that_is_empty_is_refused(self) -> None:
        # "one" is there, as an empty object: the category exists and holds no text.
        self.put_selected(self.by_plural(one={}, other=unit("%lld X")))
        self.assertFinds("(es): has the plural 'one' with no string value")
        self.setUp()
        self.tree.string("Localizable", "%lld snapshots")["localizations"]["es"]["variations"][
            "plural"
        ]["other"] = {}
        self.assertFinds("(es): has the plural 'other' with no string value")
        self.setUp()
        self.put_selected(self.by_plural(one=unit("%lld X"), other=unit("%lld Xs")))
        self.assertEqual(self.problems(), [])

    def test_a_plural_case_that_is_empty_in_the_english_is_refused_too(self) -> None:
        self.tree.string("Localizable", "%lld snapshots")["localizations"]["en"]["variations"][
            "plural"
        ]["one"] = {}
        self.assertFinds("(en): has the plural 'one' with no string value")

    def test_a_device_wrapped_plural_where_one_branch_lacks_a_case_is_refused(self) -> None:
        # The selection plural under each device; the iPhone singular is removed and the other branch is complete.
        complete = self.by_plural(one=unit("%lld X"), other=unit("%lld Xs"))
        self.put_selected(
            self.by_device(iphone=self.by_plural(other=unit("%lld Xs")), other=complete)
        )
        self.assertFinds("(es/device iphone): has plural variations without 'one'")
        self.setUp()
        self.put_selected(self.by_device(iphone=complete, other=self.by_plural(one=unit("%lld X"))))
        self.assertFinds("(es/device other): has plural variations without 'other'")
        self.setUp()
        self.put_selected(
            self.by_device(iphone=complete, other=self.by_plural(one=unit("%lld X"), other={}))
        )
        self.assertFinds("(es/device other): has the plural 'other' with no string value")

    def test_a_device_wrapped_english_plural_is_held_to_its_cases_too(self) -> None:
        self.tree.string("Localizable", "%lld snapshots")["localizations"]["en"] = self.by_device(
            iphone=self.by_plural(other=unit("%lld snapshots")),
            other=self.by_plural(one=unit("%lld snapshot"), other=unit("%lld snapshots")),
        )
        self.assertFinds("(en/device iphone): has plural variations without 'one'")

    def test_a_complete_pair_under_every_device_branch_where_the_english_has_a_plain_plural(
        self,
    ) -> None:
        pair = self.by_plural(one=unit("%lld X"), other=unit("%lld Xs"))
        self.tree.string("Localizable", "%lld snapshots")["localizations"]["es"] = self.by_device(
            iphone=copy.deepcopy(pair), ipad=copy.deepcopy(pair), other=copy.deepcopy(pair)
        )
        self.assertEqual(self.problems(), [])

    def test_a_device_branch_inside_a_plural_case_is_walked_too(self) -> None:
        def both(text: str) -> dict:
            return self.by_device(iphone=unit(text), other=unit(text))

        self.tree.string("Localizable", "%lld snapshots")["localizations"]["es"] = self.by_plural(
            one=both("%lld X"), other=both("%lld Xs")
        )
        self.assertEqual(self.problems(), [])
        # The iPhone has no "one": the other device alone does.
        self.tree.string("Localizable", "%lld snapshots")["localizations"]["es"] = self.by_plural(
            one=self.by_device(other=unit("%lld X")), other=both("%lld Xs")
        )
        self.assertFinds("(es/device iphone): has plural variations without 'one'")

    def test_a_device_wrapped_english_plural_needs_a_plural_where_the_language_has_a_one(
        self,
    ) -> None:
        self.tree.string("Localizable", "%lld snapshots")["localizations"]["en"] = self.by_device(
            iphone=self.by_plural(one=unit("%lld snapshot"), other=unit("%lld snapshots")),
            other=self.by_plural(one=unit("%lld snapshot"), other=unit("%lld snapshots")),
        )
        self.assertEqual(self.problems(), [])
        self.tree.string("Localizable", "%lld snapshots")["localizations"]["es"] = unit(
            "%lld instantáneas"
        )
        self.assertFinds("(es/device iphone): has no plural variations, as the English has")

    def test_a_spanish_word_the_glossary_retired(self) -> None:
        for word in ("computador", "computadora", "invitado", "huésped", "usted"):
            with self.subTest(word=word):
                self.setUp()
                self.tree.string("Localizable", "Virtual machine")["localizations"]["es"] = unit(
                    f"Un {word} de la pantalla"
                )
                self.assertFinds(
                    "(es): says " + ("computador" if word.startswith("computador") else word)
                )

    def test_a_spanish_retired_word_in_any_capitalization(self) -> None:
        # A label or a sentence starts with a capital: "Usted borra", a title "Invitado".
        for text in (
            "Usted borra la máquina virtual",
            "Invitado",
            "Computadora conectada",
            "Huésped",
            "COMPUTADOR",
        ):
            with self.subTest(text=text):
                self.setUp()
                self.tree.string("Localizable", "Virtual machine")["localizations"]["es"] = unit(
                    text
                )
                self.assertFinds("which the glossary retired")

    def test_the_spanish_word_for_the_computer_is_fine(self) -> None:
        self.tree.string("Localizable", "Virtual machine")["localizations"]["es"] = unit(
            "Ordenador"
        )
        self.assertEqual(self.problems(), [])

    def test_a_positional_source_is_compared_by_argument_slot(self) -> None:
        # Slot 1 is the count (`%1$lld`), slot 2 the name (`%2$@`), whatever order the source writes them in.
        source = "%2$@ has %1$lld items"
        problem = self.script.format_problem
        self.assertIsNone(problem(source, "%1$lld elementos en %2$@"))
        self.assertIsNone(problem(source, "%2$@ tiene %1$lld elementos"))
        # Without positions the translation's arguments come in slot order: the count first.
        self.assertIsNone(problem(source, "%lld elementos en %@"))
        self.assertIn(
            "in another order than the source's", problem(source, "%@ tiene %lld elementos") or ""
        )
        self.assertIn(
            "by position) are not those of the source",
            problem(source, "%1$@ tiene %2$lld elementos") or "",
        )

    def test_a_spanish_reorder_that_swaps_the_types_of_the_arguments(self) -> None:
        """The import-conflict alert: the count first (`%lld`), the folder name second (`%@`)."""
        key = "%lld names are already in %@"
        self.tree.files["Localizable"]["strings"][key] = entry(
            ja="%2$@に%1$lld件の名前があります",
            zh_Hans="%2$@中已有%1$lld个名称",
            zh_Hant="%2$@中已有%1$lld個名稱",
            es="%1$lld nombres ya están en %2$@",
            ar=f"{RLM}%1$lld اسمًا مسبقًا في {FSI}%2$@{PDI}",
        )
        self.assertEqual(self.problems(), [])
        # A legal reorder of two arguments of different types passes...
        self.tree.string("Localizable", key)["localizations"]["es"] = unit(
            "En %2$@ ya están %1$lld nombres"
        )
        self.assertEqual(self.problems(), [])
        # ...the same text with the types swapped does not: %1 is the count, not the name.
        self.tree.string("Localizable", key)["localizations"]["es"] = unit(
            "En %2$lld ya están %1$@ nombres"
        )
        self.assertFinds(
            "(es): its specifiers ['@', 'lld'] (by position) are not those of the source ['lld', '@']"
        )
        self.tree.string("Localizable", key)["localizations"]["es"] = unit(
            "%2$lld nombres ya están en %1$@"
        )
        self.assertFinds("(es): its specifiers")
        # Without positions the order of the source is the only one.
        self.tree.string("Localizable", key)["localizations"]["es"] = unit(
            "En %@ ya están %lld nombres"
        )
        self.assertFinds("are in another order than the source's")

    # Arabic (ar): the six plural categories, the retired words, and the marks that keep a line right to left.
    def put_arabic(
        self, text: str, key: str = "Virtual machine", catalog_name: str = "Localizable"
    ) -> None:
        self.tree.string(catalog_name, key)["localizations"]["ar"] = unit(text)

    def arabic_cases(self) -> dict:
        """The Arabic plural cases of the fixture's `%lld snapshots`."""
        localization = self.tree.string("Localizable", "%lld snapshots")["localizations"]["ar"]
        return localization["variations"]["plural"]

    def test_a_missing_arabic_translation_in_every_catalog(self) -> None:
        for name in self.tree.files:
            with self.subTest(catalog=name):
                self.setUp()
                key = next(
                    key
                    for key, value in self.tree.files[name]["strings"].items()
                    if "localizations" in value
                )
                del self.tree.string(name, key)["localizations"]["ar"]
                self.assertFinds("has no ar translation")

    def test_an_arabic_value_not_marked_translated(self) -> None:
        self.tree.string("AndariumCore", "Paused")["localizations"]["ar"] = unit(
            "متوقف مؤقتًا", "needs_review"
        )
        self.assertFinds("(ar): is in the state 'needs_review'")

    def test_an_empty_arabic_value(self) -> None:
        self.put_arabic(" ")
        self.assertFinds("(ar): is empty")

    def test_an_arabic_value_left_in_english(self) -> None:
        self.put_arabic("Virtual machine")
        self.assertFinds("(ar): is an English form of the key")

    def test_an_arabic_value_that_differs_from_the_english_only_in_case(self) -> None:
        self.put_arabic("Virtual Machine")
        self.assertFinds("(ar): differs from the English text")

    def test_an_arabic_value_kept_in_english_is_fine_only_on_the_list(self) -> None:
        self.tree.files["Localizable"]["strings"]["Root"] = entry(
            ja="ルート", zh_Hans="根", zh_Hant="根", es="Raíz", ar="Root"
        )
        self.assertFinds("(ar): is an English form of the key")
        self.tree.english_only["identical"].append(
            {"catalog": "Localizable", "key": "Root", "reason": "a name"}
        )
        self.assertEqual(self.problems(), [])

    def test_an_arabic_placeholder_that_is_missing_or_wrong(self) -> None:
        for text in (
            f"{FSI}%1$@{PDI}",
            f"{RLM}{FSI}%1$@{PDI} من {FSI}%2$d{PDI}",
            f"من {FSI}%@{PDI}",
        ):
            with self.subTest(text=text):
                self.setUp()
                self.put_arabic(text, "%@ of %@")
                self.assertFinds("(ar): its specifiers")
        self.put_arabic(f"{FSI}%2$@{PDI}/{FSI}%@{PDI}", "%@ of %@")
        self.assertFinds("mixes positional and plain")

    def test_arabic_may_reorder_its_specifiers_with_positions(self) -> None:
        self.put_arabic(f"{RLM}{FSI}%2$@{PDI} في {FSI}%1$@{PDI}", "%@ of %@")
        self.assertEqual(self.problems(), [])

    def test_an_arabic_reorder_that_swaps_the_types_of_the_arguments(self) -> None:
        key = "%lld names are already in %@"
        self.tree.files["Localizable"]["strings"][key] = entry(
            ja="%2$@に%1$lld件の名前があります",
            zh_Hans="%2$@中已有%1$lld个名称",
            zh_Hant="%2$@中已有%1$lld個名稱",
            es="%1$lld nombres ya están en %2$@",
            ar=f"{RLM}%1$lld اسمًا مسبقًا في {FSI}%2$@{PDI}",
        )
        self.assertEqual(self.problems(), [])
        # A legal reorder of two arguments of different types passes; the same text with the types swapped does not.
        self.put_arabic(f"في {FSI}%2$@{PDI} توجد %1$lld اسمًا", key)
        self.assertEqual(self.problems(), [])
        self.put_arabic(f"في {FSI}%2$lld{PDI} توجد %1$@ اسمًا", key)
        self.assertFinds(
            "(ar): its specifiers ['@', 'lld'] (by position) are not those of the source ['lld', '@']"
        )

    def test_an_unescaped_percent_in_an_arabic_value(self) -> None:
        self.tree.string("AndariumCore", "Paused")["localizations"]["ar"] = unit(
            "متوقف مؤقتًا عند 100%."
        )
        self.assertFinds("(ar): has a `%` that is not a format specifier")

    def test_an_arabic_percent_sign_in_a_whats_new_note_is_fine_and_a_doubled_one_is_not(
        self,
    ) -> None:
        spanish_text = "Hasta un 100% más rápido."
        chinese_and_japanese = dict(
            ja="最大100%高速です。", zh_Hans="最多快100%。", zh_Hant="最多快100%。"
        )
        self.put_percent_note(**chinese_and_japanese, es=spanish_text, ar="أسرع بنسبة 100%.")
        self.assertEqual(self.problems(), [])
        self.put_percent_note(**chinese_and_japanese, es=spanish_text, ar="أسرع بنسبة 100%%.")
        self.assertFinds("(ar): has `%%` in a table that is shown as written")

    # The plural categories: Arabic has all six, and only the forms for none, one and two may leave the number out.
    def test_an_arabic_plural_with_its_six_categories_passes(self) -> None:
        self.assertEqual(set(self.arabic_cases()), set(ARABIC_CATEGORIES))
        self.assertEqual(self.problems(), [])

    def test_an_arabic_plural_without_a_category_is_refused(self) -> None:
        for case in ARABIC_CATEGORIES:
            with self.subTest(case=case):
                self.setUp()
                del self.arabic_cases()[case]
                self.assertFinds(f"(ar): has plural variations without {case!r}")
        # The two categories of Spanish are not enough.
        self.setUp()
        for case in ("zero", "two", "few", "many"):
            del self.arabic_cases()[case]
        self.assertFinds("(ar): has plural variations without 'few', 'many', 'two', 'zero'")

    def test_an_empty_arabic_plural_object(self) -> None:
        self.tree.string("Localizable", "%lld snapshots")["localizations"]["ar"] = {
            "variations": {"plural": {}}
        }
        self.assertFinds(
            "(ar): has plural variations without 'few', 'many', 'one', 'other', 'two', 'zero'"
        )

    def test_a_plain_arabic_string_where_the_english_has_one_and_other(self) -> None:
        self.tree.string("Localizable", "%lld snapshots")["localizations"]["ar"] = unit(
            f"{RLM}%lld لقطة"
        )
        self.assertFinds("(ar): has no plural variations, as the English has")

    def test_an_arabic_plural_case_that_holds_no_string_is_refused(self) -> None:
        for case in ARABIC_CATEGORIES:
            with self.subTest(case=case):
                self.setUp()
                self.arabic_cases()[case] = {}
                self.assertFinds(f"(ar): has the plural {case!r} with no string value")

    def test_the_categories_zero_two_and_few_belong_to_arabic_alone(self) -> None:
        for language in ("es", "ja", "zh-Hans", "zh-Hant"):
            for case in ("zero", "two", "few"):
                with self.subTest(language=language, case=case):
                    self.setUp()
                    plural = self.tree.string("Localizable", "%lld snapshots")["localizations"][
                        language
                    ]["variations"]["plural"]
                    plural[case] = unit("%lld X")
                    self.assertFinds(f"plural category {case!r}, which {language} does not have")
        self.setUp()
        self.tree.string("Localizable", "%lld snapshots")["localizations"]["en"]["variations"][
            "plural"
        ]["two"] = unit("%lld snapshots")
        self.assertFinds("English has the plural category 'two', which English does not use")

    def test_the_arabic_forms_for_none_one_and_two_may_say_their_number_in_words(self) -> None:
        for case in ("zero", "one", "two"):
            self.assertNotIn("%lld", self.arabic_cases()[case]["stringUnit"]["value"])
        self.assertEqual(self.problems(), [])
        # Keeping the number is as good.
        for case in ("zero", "one", "two"):
            self.arabic_cases()[case] = unit(f"{RLM}%lld لقطة")
        self.assertEqual(self.problems(), [])

    def test_the_arabic_forms_for_few_many_and_other_keep_their_number(self) -> None:
        for case in ("few", "many", "other"):
            with self.subTest(case=case):
                self.setUp()
                self.arabic_cases()[case] = unit("لقطات كثيرة")
                self.assertFinds(
                    f"(ar/plural {case}): its specifiers [] are not those of the source ['lld']"
                )

    def test_an_arabic_form_may_leave_its_number_out_but_not_add_another(self) -> None:
        for case in ("zero", "one", "two"):
            with self.subTest(case=case):
                self.setUp()
                self.arabic_cases()[case] = unit("لقطة %lld %lld")
                self.assertFinds(
                    f"(ar/plural {case}): its specifiers ['lld', 'lld'] are not those of the source ['lld']"
                )

    def test_a_plain_arabic_value_may_not_leave_its_number_out(self) -> None:
        # Only a form of a plural says its number in words: a string with no case has one text for every count.
        self.tree.files["Localizable"]["strings"]["%lld items"] = entry(
            ja="%lld件",
            zh_Hans="%lld项",
            zh_Hant="%lld項",
            es="%lld elementos",
            ar="لا عناصر",
        )
        self.assertFinds("(ar): its specifiers [] are not those of the source ['lld']")
        self.put_arabic(f"{RLM}%lld عنصرًا", "%lld items")
        self.assertEqual(self.problems(), [])

    NAMES = "%lld names are already in %@"

    def put_names(self, **arabic: str) -> None:
        """The import-conflict alert as a plural in every language: a count and a folder name. Arabic's six forms
        are the usual ones but for those given; the forms for none, one and two name the folder alone."""
        folder = f"{FSI}%2$@{PDI}"
        forms = {
            "zero": f"لا أسماء مسبقًا في {folder}",
            "one": f"يوجد اسم واحد مسبقًا في {folder}",
            "two": f"يوجد اسمان مسبقًا في {folder}",
            "few": f"توجد %1$lld أسماء مسبقًا في {folder}",
            "many": f"توجد %1$lld اسمًا مسبقًا في {folder}",
            "other": f"توجد %1$lld اسم مسبقًا في {folder}",
        } | arabic
        self.tree.files["Localizable"]["strings"][self.NAMES] = {
            "localizations": {
                "en": self.by_plural(
                    one=unit("%lld name is already in %@"), other=unit(self.NAMES)
                ),
                "ja": self.by_plural(other=unit("%2$@に%1$lld件の名前があります")),
                "zh-Hans": self.by_plural(other=unit("%2$@中已有%1$lld个名称")),
                "zh-Hant": self.by_plural(other=unit("%2$@中已有%1$lld個名稱")),
                "es": self.by_plural(
                    one=unit("%1$lld nombre ya está en %2$@"),
                    other=unit("%1$lld nombres ya están en %2$@"),
                ),
                "ar": self.by_plural(**{case: unit(text) for case, text in forms.items()}),
            }
        }

    def test_a_two_argument_arabic_form_in_words_may_name_only_the_second_argument(self) -> None:
        self.put_names()
        self.assertEqual(self.problems(), [])
        plural = self.tree.string("Localizable", self.NAMES)["localizations"]["ar"]["variations"][
            "plural"
        ]
        for case in ("zero", "one", "two"):
            self.assertNotIn("%1$", plural[case]["stringUnit"]["value"])
            self.assertIn("%2$@", plural[case]["stringUnit"]["value"])

    def test_a_two_argument_arabic_form_that_names_a_third_argument_is_refused(self) -> None:
        for case in ("zero", "one", "two"):
            with self.subTest(case=case):
                self.setUp()
                self.put_names(**{case: f"يوجد اسم مسبقًا في {FSI}%3$@{PDI}"})
                self.assertFinds(f"(ar/plural {case}): its positions [3] are not 1 to 1")

    def test_a_two_argument_arabic_form_may_leave_out_the_number_not_the_folder(self) -> None:
        for case in ("zero", "one", "two"):
            with self.subTest(case=case):
                self.setUp()
                self.put_names(**{case: "لا أسماء مسبقًا"})
                self.assertFinds(
                    f"(ar/plural {case}): its specifiers [] are not those of the source ['lld', '@']"
                )

    def test_a_form_may_not_put_the_folder_where_the_left_out_number_stood(self) -> None:
        # `%1$@` and a plain `%@` name or read the first argument, which is the integer: that is a crash at run time.
        source = "%lld names are already in %@"
        problem = self.script.format_problem
        self.assertIsNone(problem(source, f"يوجد اسم مسبقًا في {FSI}%2$@{PDI}", True))
        for text in (f"يوجد اسم مسبقًا في {FSI}%1$@{PDI}", f"يوجد اسم مسبقًا في {FSI}%@{PDI}"):
            with self.subTest(text=text):
                self.assertIsNotNone(problem(source, text, True))
        # The number may be left out where no argument follows it.
        self.assertIsNone(problem("%@ has %lld", "%@ has", True))
        self.assertIsNone(problem("%@ has %lld", "%1$@ has", True))

    def test_a_two_argument_arabic_form_for_a_few_may_not_leave_the_number_out(self) -> None:
        for case in ("few", "many", "other"):
            with self.subTest(case=case):
                self.setUp()
                self.put_names(**{case: f"توجد أسماء مسبقًا في {FSI}%2$@{PDI}"})
                self.assertFinds(f"(ar/plural {case}): its positions [2] are not 1 to 1")

    # A plural in a substitution and in a device branch has the six categories too.
    def put_files_everywhere(self) -> None:
        self.put_files(self.substituted(" en total", one=unit("archivo"), other=unit("archivos")))

    def test_an_arabic_plural_in_a_substitution_carries_the_six_categories(self) -> None:
        self.put_files_everywhere()
        self.assertEqual(self.problems(), [])
        for case in ARABIC_CATEGORIES:
            with self.subTest(case=case):
                self.setUp()
                self.put_files_everywhere()
                localization = self.tree.string("Localizable", "files.in")["localizations"]["ar"]
                del localization["substitutions"]["files"]["variations"]["plural"][case]
                self.assertFinds(f"(ar/substitution files): has plural variations without {case!r}")
        self.setUp()
        self.put_files_everywhere()
        self.tree.string("Localizable", "files.in")["localizations"]["ar"] = unit(
            "ملفات في المجموع"
        )
        self.assertFinds("(ar/substitution files): has no plural variations, as the English has")

    def test_an_arabic_substitution_renamed_with_its_reference_is_the_same_plural(self) -> None:
        self.put_files(
            self.substituted(
                " en total", name="total", one=unit("archivo"), other=unit("archivos")
            ),
            self.arabic_substituted(name="total"),
        )
        self.assertEqual(self.problems(), [])
        localization = self.tree.string("Localizable", "files.in")["localizations"]["ar"]
        del localization["substitutions"]["total"]["variations"]["plural"]["few"]
        self.assertFinds("(ar/substitution total): has plural variations without 'few'")

    def test_an_arabic_plural_under_every_device_branch_carries_the_six_categories(self) -> None:
        spanish = self.by_plural(one=unit("%lld X"), other=unit("%lld Xs"))

        def everywhere() -> dict:
            return self.by_device(
                iphone=arabic_plural(), ipad=arabic_plural(), other=arabic_plural()
            )

        self.put_selected(spanish, everywhere())
        self.assertEqual(self.problems(), [])
        for branch in ("iphone", "ipad", "other"):
            with self.subTest(branch=branch):
                self.setUp()
                self.put_selected(spanish, everywhere())
                localization = self.tree.string("Localizable", "%lld selected")["localizations"]
                branches = localization["ar"]["variations"]["device"]
                del branches[branch]["variations"]["plural"]["few"]
                self.assertFinds(f"(ar/device {branch}): has plural variations without 'few'")

    # The glossary: the guest is the virtual machine, a profile is a بيئة, and the text is neutral, with no أنت.
    def test_an_arabic_word_the_glossary_retired(self) -> None:
        for word, term in (
            ("ضيف", "ضيف"),
            ("ضيوف", "ضيف"),
            ("الضيف", "ضيف"),
            ("للضيف", "ضيف"),
            ("بالضيوف", "ضيف"),
            ("والضيف", "ضيف"),
            ("آلة افتراضية", "آلة افتراضية"),
            ("آلات افتراضية", "آلة افتراضية"),
            ("الآلة الافتراضية", "آلة افتراضية"),
            ("ملف شخصي", "ملف شخصي"),
            ("الملف الشخصي", "ملف شخصي"),
            ("ملفات شخصية", "ملف شخصي"),
            ("أنت", "أنت"),
            ("أنتم", "أنت"),
        ):
            with self.subTest(word=word):
                self.setUp()
                self.put_arabic(f"شاشة {word} الحالية")
                self.assertFinds(f"(ar): says {term}, which the glossary retired")

    def test_an_arabic_retired_word_is_found_through_its_marks_and_at_either_end(self) -> None:
        # Vowel marks and the tatweel are not part of the word; a value may begin or end with it.
        for text, term in (
            ("ضَيْف", "ضيف"),
            ("ضيـف", "ضيف"),
            ("أَنْتَ", "أنت"),
            ("مِلَفّ شَخْصِيّ", "ملف شخصي"),
            ("ضيف جديد", "ضيف"),
            ("هذا الضيف", "ضيف"),
        ):
            with self.subTest(text=text):
                self.setUp()
                self.put_arabic(text)
                self.assertFinds(f"(ar): says {term}, which the glossary retired")

    def test_an_arabic_word_that_only_contains_the_letters_of_a_retired_one_is_fine(self) -> None:
        for text in (
            "ضيافة",
            "الضيافة",
            "مضيف",
            "يضيف",
            "الجهاز المضيف",
            "أنتج",
            "ملف",
            "الملف الحالي",
            "بيئة شخصية",
            "الجهاز الافتراضي",
        ):
            with self.subTest(text=text):
                self.setUp()
                self.put_arabic(text)
                self.assertEqual(self.problems(), [])

    def test_a_retired_arabic_word_in_an_app_shortcut_phrase_is_found(self) -> None:
        self.tree.string("AppShortcuts", PHRASE)["localizations"]["ar"] = phrases(
            "فتح ${target} في ${applicationName}", "فتح تطبيق على ضيف في ${applicationName}"
        )
        self.assertFinds("(ar/phrase 2): says ضيف, which the glossary retired")

    # Reading right to left: the line, the arguments, and Arabic's own digits and marks.
    def test_an_arabic_value_that_begins_with_latin_text_or_a_placeholder_needs_the_mark(
        self,
    ) -> None:
        begins = "(ar): begins with Latin text, a digit or a placeholder, so the line would run"
        for text in ("JIT جاهز", "Android متصل", "10 · Android متاح"):
            with self.subTest(text=text):
                self.setUp()
                self.put_arabic(text)
                self.assertFinds(begins)
                self.put_arabic(f"{RLM}{text}")
                self.assertEqual(self.problems(), [])
        # A placeholder is Latin to the line: `lld` begins it.
        self.tree.files["Localizable"]["strings"]["%lld items"] = entry(
            ja="%lld件",
            zh_Hans="%lld项",
            zh_Hant="%lld項",
            es="%lld elementos",
            ar="%lld عنصرًا",
        )
        self.assertFinds(begins)
        self.put_arabic(f"{RLM}%lld عنصرًا", "%lld items")
        self.assertEqual(self.problems(), [])
        # Each form of a plural and a substitution is a line of its own.
        self.arabic_cases()["few"] = unit("%lld لقطات")
        self.assertFinds("(ar/plural few): begins with Latin text")
        self.setUp()
        self.put_files_everywhere()
        value = self.tree.string("Localizable", "files.in")["localizations"]["ar"]["stringUnit"]
        value["value"] = value["value"].removeprefix(RLM)
        self.assertFinds(begins)

    def test_an_argument_of_an_arabic_value_must_be_isolated(self) -> None:
        not_isolated = "that is not isolated between U+2068 and U+2069"
        for text in (
            "متابعة المطوّر على %@",
            f"متابعة المطوّر على {FSI}%@",
            f"متابعة المطوّر على %@{PDI}",
            f"{FSI}متابعة{PDI} المطوّر على %@",
        ):
            with self.subTest(text=text):
                self.setUp()
                self.put_arabic(text, "Follow developer on %@", "FollowX")
                self.assertFinds("(ar): has %@", not_isolated)
        # The second of two arguments is held to it as the first is.
        self.setUp()
        self.put_arabic(f"{RLM}{FSI}%1$@{PDI} من %2$@", "%@ of %@")
        self.assertFinds("(ar): has %2$@", not_isolated)
        self.setUp()
        self.put_arabic(f"{RLM}{FSI}%1$@{PDI} من {FSI}%2$@{PDI}", "%@ of %@")
        self.assertEqual(self.problems(), [])

    def test_an_arabic_value_that_is_just_an_argument_passes(self) -> None:
        for text in ("%@", "%1$@", f"{RLM}%@", f"{FSI}%@{PDI}", f"{RLM}{FSI}%@{PDI}"):
            with self.subTest(text=text):
                self.setUp()
                self.put_arabic(text, "Follow developer on %@", "FollowX")
                self.assertEqual(self.problems(), [])

    def test_a_number_and_a_latin_unit_in_an_arabic_value_must_be_isolated(self) -> None:
        unordered = (
            "has a number and then a Latin unit that is not isolated between U+2068 and U+2069"
        )
        # After Arabic letters the line would show the unit before its number ("MiB 20").
        for text in (
            "الرسائل التي يتجاوز حجمها 20 MiB.",
            "أكثر من 4GiB من الذاكرة",
            f"{RLM}الحد 1.5 GiB أو أكثر",
            f"{FSI}20{PDI} ثم 4 GiB",
        ):
            with self.subTest(text=text):
                self.setUp()
                self.put_arabic(text)
                self.assertFinds("(ar): ", unordered)
        for text in (
            f"الرسائل التي يتجاوز حجمها {FSI}20\u00a0MiB{PDI}.",
            "الحد 20 ميغابايت",
            "نظام iOS 27 beta في الجهاز",
            "الإصدار Android 17 GiB",
            f"{FSI}20{PDI} ثم {FSI}4\u00a0GiB{PDI}",
        ):
            with self.subTest(text=text):
                self.setUp()
                self.put_arabic(text)
                self.assertEqual(self.problems(), [])

    def test_a_number_placeholder_and_a_latin_unit_in_an_arabic_value_must_be_isolated(
        self,
    ) -> None:
        self.tree.string("Localizable", "%lld snapshots")["localizations"]["ar"]["variations"][
            "plural"
        ]["other"] = unit(f"{RLM}%lld GiB من لقطة")
        self.assertFinds("(ar/plural other): has a number and then a Latin unit")
        self.arabic_cases()["other"] = unit(f"{RLM}{FSI}%lld\u00a0GiB{PDI} من لقطة")
        self.assertEqual(self.problems(), [])

    def test_a_number_and_a_latin_unit_in_a_whats_new_note_are_held_to_it_too(self) -> None:
        self.put_percent_note(
            ja="最大100%高速です。",
            zh_Hans="最多快100%。",
            zh_Hant="最多快100%。",
            es="Hasta un 100% más rápido.",
            ar="يعمل بمعدل 120 Hz بسلاسة.",
        )
        self.assertFinds("(ar): has a number and then a Latin unit")
        self.put_percent_note(
            ja="最大100%高速です。",
            zh_Hans="最多快100%。",
            zh_Hant="最多快100%。",
            es="Hasta un 100% más rápido.",
            ar=f"يعمل بمعدل {FSI}120\u00a0Hz{PDI} بسلاسة.",
        )
        self.assertEqual(self.problems(), [])

    def test_a_number_and_its_latin_unit_are_kept_together_by_a_no_break_space(self) -> None:
        apart = "has a number and its Latin unit apart by a space that a line can break at"
        # An ordinary space between a number and its unit lets a line end after the number, in an isolate or not,
        # and in a value with no Arabic letter or with an argument for the number.
        for text in (
            f"الرسائل التي يتجاوز حجمها {FSI}20 MiB{PDI}.",
            "100 MB",
        ):
            with self.subTest(text=text):
                self.setUp()
                self.put_arabic(text)
                self.assertFinds("(ar): ", apart)
        self.setUp()
        self.arabic_cases()["other"] = unit(f"{RLM}{FSI}%lld GiB{PDI} من لقطة")
        self.assertFinds("(ar/plural other): ", apart)
        self.arabic_cases()["other"] = unit(f"{RLM}{FSI}%lld\u00a0GiB{PDI} من لقطة")
        self.assertEqual(self.problems(), [])
        for text in (
            f"الرسائل التي يتجاوز حجمها {FSI}20\u00a0MiB{PDI}.",
            "100\u00a0MB",
            # A number that follows Latin text is part of it, as in "iOS 27 beta".
            "نظام iOS 27 beta في الجهاز",
            "الإصدار Android 17 GiB",
            # A number and an Arabic word or a number alone need no mark.
            "الحد 20 ميغابايت",
            "100",
        ):
            with self.subTest(text=text):
                self.setUp()
                self.put_arabic(text)
                self.assertEqual(self.problems(), [])

    def test_a_latin_name_and_its_argument_are_one_isolated_piece(self) -> None:
        # "iOS" and then an argument: the right-to-left line would show the version before the name, unless the
        # two stand between one pair of isolates.
        together = "has a Latin name and then an argument that are not isolated together"
        for text in (
            f"{RLM}iOS {FSI}%@{PDI} أو أحدث",
            f"{RLM}iOS\u00a0{FSI}%@{PDI} أو أحدث",
        ):
            with self.subTest(text=text):
                self.setUp()
                self.put_arabic(text, "Follow developer on %@", "FollowX")
                self.assertFinds("(ar): ", together)
        for text in (
            f"{RLM}{FSI}iOS\u00a0{FSI}%@{PDI}{PDI} أو أحدث",
            f"{RLM}{FSI}iOS {FSI}%@{PDI}{PDI} أو أحدث",
            f"متابعة المطوّر على {FSI}%@{PDI}",
        ):
            with self.subTest(text=text):
                self.setUp()
                self.put_arabic(text, "Follow developer on %@", "FollowX")
                self.assertEqual(self.problems(), [])

    def test_an_arabic_value_with_no_arabic_letter_is_left_as_it_is(self) -> None:
        # A name or a unit kept as the English writes it: no mark, no isolate and no punctuation rule applies.
        for text in ("Android", 'iOS "17"', "100\u00a0MB, 200\u00a0MB", "JIT; USB?"):
            with self.subTest(text=text):
                self.setUp()
                self.put_arabic(text)
                self.assertEqual(self.problems(), [])

    def test_an_unbalanced_isolate_in_an_arabic_value_is_refused(self) -> None:
        for text in (
            f"الجهاز {FSI}Android",
            f"الجهاز Android{PDI}",
            f"{PDI}الجهاز {FSI}Android",
        ):
            with self.subTest(text=text):
                self.setUp()
                self.put_arabic(text)
                self.assertFinds("(ar): has an isolate (U+2068) that is not closed by U+2069")
        self.put_arabic(f"الجهاز {FSI}Android{PDI}")
        self.assertEqual(self.problems(), [])

    def test_the_legacy_bidi_controls_are_refused_in_an_arabic_value(self) -> None:
        for control in ("‪", "‫", "‬", "‭", "‮", "⁦", "⁧"):
            with self.subTest(control=hex(ord(control))):
                self.setUp()
                self.put_arabic(f"الجهاز {control}Android")
                self.assertFinds("(ar): uses a bidi embedding or override")

    def test_an_arabic_indic_digit_is_refused_and_a_western_one_is_fine(self) -> None:
        for digit in ("٠", "٣", "٩", "۰", "۴", "۹"):
            with self.subTest(digit=hex(ord(digit))):
                self.setUp()
                self.put_arabic(f"الجهاز {digit}")
                self.assertFinds("(ar): has an Arabic-Indic digit")
        self.put_arabic("الجهاز 3")
        self.assertEqual(self.problems(), [])

    def test_a_latin_quotation_mark_around_arabic_is_refused_and_guillemets_are_fine(self) -> None:
        for quote in ('"', "“", "”", "‘", "’"):
            with self.subTest(quote=hex(ord(quote))):
                self.setUp()
                self.put_arabic(f"الجهاز {quote}الافتراضي{quote}")
                self.assertFinds("(ar): has a Latin quotation mark or apostrophe")
        self.put_arabic("الجهاز «الافتراضي»")
        self.assertEqual(self.problems(), [])

    def test_a_half_width_comma_semicolon_or_question_mark_beside_arabic_is_refused(self) -> None:
        for text in (
            "الجهاز, الافتراضي",
            "الجهاز;",
            "هل الجهاز جاهز?",
            "الجهاز Android, الافتراضي",
            "الجهاز Android; الافتراضي",
            "الجهاز Android ?الافتراضي",
        ):
            with self.subTest(text=text):
                self.setUp()
                self.put_arabic(text)
                self.assertFinds("(ar): has a half-width , ; or ? beside Arabic text")
        # Arabic's own marks, and an ASCII one between Latin words, are fine.
        for text in (
            "الجهاز، الافتراضي؛ هل هو جاهز؟",
            "الجهاز Android, iOS",
        ):
            with self.subTest(text=text):
                self.setUp()
                self.put_arabic(text)
                self.assertEqual(self.problems(), [])

    # Google is not named in Arabic either; the notice that Android has no Google apps may write it in Latin letters.
    def test_an_arabic_google_name_is_refused(self) -> None:
        for name in ("جوجل", "غوغل", "يوتيوب", "جيميل", "جي ميل", "ليوتيوب"):
            with self.subTest(name=name):
                self.setUp()
                self.put_arabic(f"تطبيقات {name}")
                self.assertFinds("(ar): names a Google product")

    def test_the_notice_keeps_google_in_latin_letters_in_arabic_too(self) -> None:
        self.put_notice("Localizable")
        self.assertEqual(self.problems(), [])
        self.put_notice("Localizable", {"ar": "تطبيقات جوجل غير مضمّنة عمدًا"})
        self.assertFinds("(ar): names a Google product")

    def test_arabic_app_shortcut_phrases_are_checked_one_by_one(self) -> None:
        self.tree.string("AppShortcuts", PHRASE)["localizations"]["ar"] = phrases(
            "فتح ${target} في ${applicationName}", "Open an Android app in ${applicationName}"
        )
        self.assertFinds("(ar/phrase 2): is an English form of the key")
        self.setUp()
        self.tree.string("AppShortcuts", PHRASE)["localizations"]["ar"] = phrases(
            "فتح ${target} في ${applicationName}",
            "فتح تطبيق Android في ${applicationName}",
            state="new",
        )
        self.assertFinds("(ar/phrase 1): is in the state 'new'")

    def test_a_project_that_does_not_list_a_language_of_andarium(self) -> None:
        for language in ("ar", "es", "ja", "zh-Hans", "zh-Hant"):
            with self.subTest(language=language):
                self.setUp()
                self.tree.project = self.tree.project.replace(f'"{language}", ', "")
                self.assertFinds(f"does not list {language} among its supported localizations")

    def test_a_project_without_a_list_of_localizations(self) -> None:
        self.tree.project = self.tree.project.replace('"supported"', '"other"')
        self.assertFinds('has no "localizations" with a "supported" list')

    def test_a_project_that_lists_a_language_andarium_does_not_have(self) -> None:
        self.tree.project = self.tree.project.replace('"Base", ', '"Base", "it", ')
        self.assertFinds(
            "lists it among its supported localizations, which is no language of Andarium"
        )

    def test_a_project_whose_development_language_is_not_english(self) -> None:
        self.tree.project = self.tree.project.replace('"development": "en"', '"development": "de"')
        self.assertFinds("does not have 'en' as its development language")
        self.tree.project = self.tree.project.replace('"development": "de", ', "")
        self.assertFinds("does not have 'en' as its development language")

    def test_a_project_may_name_base_and_the_development_language(self) -> None:
        self.tree.project = self.tree.project.replace('"Base", ', '"Base", "en", ')
        self.assertEqual(self.problems(), [])

    def test_a_catalog_carrying_a_language_the_application_does_not_have(self) -> None:
        self.tree.string("Localizable", "Virtual machine")["localizations"]["it"] = unit(
            "Macchina virtuale"
        )
        self.assertFinds("has a it translation, which the application does not list")
        # Also where the entry is not translated, or is the application's name.
        self.setUp()
        self.tree.string("InfoPlist", "NSMicrophoneUsageDescription")["localizations"]["it"] = unit(
            "Andarium: microfono"
        )
        self.assertFinds("has a it translation, which the application does not list")
        self.setUp()
        self.tree.files["InfoPlist"]["strings"]["CFBundleName"] = {
            "localizations": {"it": unit(APP)}
        }
        self.assertFinds("has a it translation, which the application does not list")

    def test_a_catalog_of_another_application_may_not_carry_spanish_or_arabic_either(self) -> None:
        path = self.tree.root / "Other/Localizable.xcstrings"
        for language, text in (("es", "Máquina virtual"), ("ar", "الجهاز الافتراضي")):
            with self.subTest(language=language):
                self.tree.put(
                    "Other/Localizable.xcstrings",
                    json.dumps(
                        catalog(
                            {
                                "Virtual machine": {
                                    "localizations": {
                                        "ja": unit("仮想マシン"),
                                        "zh-Hans": unit("虚拟机"),
                                        "zh-Hant": unit("虛擬機器"),
                                        language: unit(text),
                                    }
                                }
                            }
                        ),
                        ensure_ascii=False,
                    ),
                )
                problems = self.script.Problems()
                self.script.check_catalog("Localizable", path, {"identical": []}, problems)
                self.assertEqual(len(problems.items), 1, problems.items)
                self.assertIn(
                    f"has a {language} translation, which the application does not list",
                    problems.items[0],
                )

    def test_a_catalog_file_under_andarium_that_the_script_does_not_list(self) -> None:
        self.tree.put("Andarium/Localization/Extra.xcstrings", json.dumps(catalog({})))
        self.assertFinds(
            "Andarium/Localization/Extra.xcstrings: is a String Catalog that this script does not list"
        )
        self.setUp()
        self.tree.put(
            "Andarium/AndariumCore/Sources/AndariumCore/Resources/More/Other.xcstrings",
            json.dumps(catalog({})),
        )
        self.assertFinds("Other.xcstrings: is a String Catalog that this script does not list")
        self.setUp()
        self.tree.put(
            "GuestHost/Core/Sources/GuestHostCore/Resources/Extra.xcstrings",
            json.dumps(catalog({})),
        )
        self.assertFinds("Extra.xcstrings: is a String Catalog that this script does not list")

    def test_a_catalog_another_application_owns_or_a_build_wrote_is_not_the_scripts(self) -> None:
        self.tree.put("Deckarium/Localization/Localizable.xcstrings", json.dumps(catalog({})))
        self.tree.put(
            "Andarium/AndariumCore/.build/debug/Localizable.xcstrings", json.dumps(catalog({}))
        )
        self.tree.put("Andarium/build/Localizable.xcstrings", json.dumps(catalog({})))
        self.assertEqual(self.problems(), [])

    def test_a_localized_application_name_that_is_empty_or_not_the_name(self) -> None:
        for language, text in (
            *(("es", text) for text in ("", " ", "Andarium Móvil", "Andárium")),
            *(("ar", text) for text in ("", " ", "أندريوم", "Andarium الجوال")),
        ):
            with self.subTest(language=language, text=text):
                self.setUp()
                names = self.tree.files["InfoPlist"]["strings"]
                names["CFBundleDisplayName"] = {
                    "localizations": {"en": unit(APP), language: unit(text)}
                }
                self.assertFinds(
                    f"CFBundleDisplayName' ({language}): is {text!r}, not the name 'Andarium'"
                )
        self.setUp()
        self.tree.files["InfoPlist"]["strings"]["CFBundleName"] = {
            "localizations": {"ja": unit("")}
        }
        self.assertFinds("CFBundleName' (ja): is '', not the name 'Andarium'")

    def test_a_localized_application_name_is_compared_as_supplied(self) -> None:
        for language in ("es", "ar"):
            for text in (" Andarium", "Andarium ", " Andarium ", "Andarium\n", "\tAndarium"):
                with self.subTest(language=language, text=text):
                    self.setUp()
                    names = self.tree.files["InfoPlist"]["strings"]
                    names["CFBundleDisplayName"] = {
                        "localizations": {"en": unit(APP), language: unit(text)}
                    }
                    self.assertFinds(
                        f"CFBundleDisplayName' ({language}): is {text!r}, not the name 'Andarium'"
                    )
                    self.setUp()
                    self.tree.files["InfoPlist"]["strings"]["CFBundleName"] = {
                        "localizations": {language: unit(text)}
                    }
                    self.assertFinds(
                        f"CFBundleName' ({language}): is {text!r}, not the name 'Andarium'"
                    )

    def test_a_localized_application_name_that_is_not_text_is_a_diagnostic(self) -> None:
        for value in (None, 5, True, ["Andarium"], {"name": "Andarium"}):
            with self.subTest(value=value):
                self.setUp()
                names = self.tree.files["InfoPlist"]["strings"]
                names["CFBundleDisplayName"] = {
                    "localizations": {
                        "en": unit(APP),
                        "es": {"stringUnit": {"state": "translated", "value": value}},
                    }
                }
                self.assertFinds(
                    "CFBundleDisplayName' (es): is " + repr(value) + ", not the name 'Andarium'"
                )

    def test_a_value_that_is_not_text_is_a_diagnostic_wherever_the_check_reads_one(self) -> None:
        for value in (None, 5, ["x"]):
            with self.subTest(value=value):
                self.setUp()
                self.tree.string("Localizable", "Virtual machine")["localizations"]["es"] = {
                    "stringUnit": {"state": "translated", "value": value}
                }
                self.assertFinds(
                    "'Virtual machine' (es): has a value that is not text: " + repr(value)
                )
        # An English value of its own, a plural case, a phrase of a set, the Why line.
        self.setUp()
        self.tree.string("Localizable", "storage.of")["localizations"]["en"] = {
            "stringUnit": {"state": "translated", "value": None}
        }
        self.assertFinds("'storage.of' (en): has a value that is not text: None")
        self.setUp()
        self.tree.string("Localizable", "%lld snapshots")["localizations"]["es"]["variations"][
            "plural"
        ]["one"] = {"stringUnit": {"state": "translated", "value": None}}
        self.assertFinds("(es/plural one): has a value that is not text: None")
        self.setUp()
        self.tree.string("AppShortcuts", PHRASE)["localizations"]["es"] = phrases(
            None, "Abrir una app de Android en ${applicationName}"
        )
        self.assertFinds("(es/phrase 1): has a value that is not text: None")
        self.setUp()
        self.put_cue()
        self.tree.string("Feedback", self.CUE)["localizations"]["es"] = {
            "stringUnit": {"state": "translated", "value": 5}
        }
        self.assertFinds("(es): has a value that is not text: 5")
        self.assertFinds("needs 'That\u2019s on purpose.' and 'Why' in the same language")

    def test_an_application_name_every_language_writes_the_same_or_leaves_out_passes(self) -> None:
        names = self.tree.files["InfoPlist"]["strings"]
        names["CFBundleDisplayName"] = {
            "localizations": {lang: unit(APP) for lang in ("en", *LANGS)}
        }
        names["CFBundleName"] = {"shouldTranslate": False}
        self.assertEqual(self.problems(), [])

    # The feedback line "That's on purpose. Why": its first words and the table's own "Why", in every language.
    CUE = CUE
    CUE_FIRST = CUE_FIRST
    CUE_WHY = CUE_WHY
    CUE_WORDS = CUE_WORDS
    CUE_EXTRA = CUE_EXTRA

    def put_cue(self, **line: str) -> None:
        """The three strings of the line, as the Feedback table holds them, in every language."""
        self.tree.files["Feedback"]["strings"].update(cue_strings(**line))

    def test_the_feedback_line_that_is_its_first_words_and_its_why_passes_in_every_language(
        self,
    ) -> None:
        self.put_cue()
        self.assertEqual(self.problems(), [])

    def test_a_feedback_line_that_ends_otherwise_than_the_why_in_any_language(self) -> None:
        for language, (first, why) in self.CUE_WORDS.items():
            with self.subTest(language=language):
                self.setUp()
                self.put_cue(
                    **{
                        language.replace("-", "_"): f"{first} {why} {self.CUE_EXTRA[language]}"
                        if language in self.CUE_EXTRA
                        else f"{first}なぜ"
                    }
                )
                self.assertFinds(f"({language}): is not its first words")

    def test_a_feedback_line_with_text_between_its_first_words_and_its_why(self) -> None:
        for language, (first, why) in self.CUE_WORDS.items():
            with self.subTest(language=language):
                self.setUp()
                self.put_cue(
                    **{
                        language.replace("-", "_"): f"{first} XXX {why}"
                        if language in self.CUE_EXTRA
                        else f"{first}XXX{why}"
                    }
                )
                self.assertFinds(f"({language}): has", "between its first words")

    def test_a_feedback_line_with_a_symbol_between_its_first_words_and_its_why(self) -> None:
        # Spacing and punctuation only, by character class: a symbol is neither, an emoji included.
        for symbol in ("\U0001f642", " \U0001f642 ", "\u00a9", "+", "$", "\u2192", "\u2122"):
            for language, (first, why) in self.CUE_WORDS.items():
                with self.subTest(symbol=symbol, language=language):
                    self.setUp()
                    line = (
                        f"{first}{symbol}{why}"
                        if language not in self.CUE_EXTRA
                        else f"{first} {symbol.strip()} {why}"
                    )
                    self.put_cue(**{language.replace("-", "_"): line})
                    self.assertFinds(
                        f"({language}): has {symbol.strip()!r} between its first words",
                        "where only spacing and punctuation may lie",
                    )

    def test_a_feedback_line_may_have_spacing_or_punctuation_between_its_first_words_and_its_why(
        self,
    ) -> None:
        for separator in (
            "",
            " ",
            "  ",
            " — ",
            "\u00a0",
            "\u2014",
            "\u2026",
            " \u2013 ",
            "\u3001",
            "\uff1a",
            "\u3000",
        ):
            with self.subTest(separator=separator):
                self.setUp()
                self.put_cue(
                    es=f"Eso es a propósito.{separator}¿Por qué?",
                    ar=f"هذا مقصود.{separator}لماذا",
                )
                self.assertEqual(self.problems(), [])

    def test_the_english_line_is_held_to_the_same_rule_where_it_has_a_value_of_its_own(
        self,
    ) -> None:
        self.put_cue()
        self.tree.string("Feedback", self.CUE)["localizations"]["en"] = unit(
            "That\u2019s on purpose. Now Why"
        )
        self.assertFinds("(en): has", "between its first words")

    def test_a_feedback_table_without_the_line_is_a_failure_not_a_skip(self) -> None:
        del self.tree.files["Feedback"]["strings"][self.CUE]
        self.assertFinds("Feedback.xcstrings): has no 'That\u2019s on purpose. Why' line")

    def test_a_feedback_line_that_is_only_its_why(self) -> None:
        for language, line in (("es", "¿Por qué?"), ("ar", "لماذا")):
            with self.subTest(language=language):
                self.setUp()
                self.put_cue(**{language: line})
                self.assertFinds(f"({language}): is not its first words")

    def test_a_feedback_line_shorter_than_its_parts_where_they_overlap(self) -> None:
        # It starts with the first words and ends with the Why, yet is shorter than the two: they share its text.
        for language, line, why in (
            ("es", "Eso es a propósito.", "propósito."),
            ("ar", "هذا مقصود.", "مقصود."),
        ):
            with self.subTest(language=language):
                self.setUp()
                self.put_cue(**{language: line})
                self.tree.string("Feedback", self.CUE_WHY)["localizations"][language] = unit(why)
                self.assertFinds(f"({language}): is not its first words")

    def test_a_feedback_line_that_does_not_start_with_its_first_words(self) -> None:
        for language, line in (("es", "Es a propósito. ¿Por qué?"), ("ar", "إنه مقصود. لماذا")):
            with self.subTest(language=language):
                self.setUp()
                self.put_cue(**{language: line})
                self.assertFinds(f"({language}): is not its first words")

    def test_spanish_and_arabic_why_that_is_not_the_one_the_line_ends_with(self) -> None:
        # The word the code colours is the table's "Why"; a line ending in another form colours nothing.
        for language, why in (("es", "¿Por qué es así?"), ("ar", "لماذا حدث ذلك")):
            with self.subTest(language=language):
                self.setUp()
                self.put_cue()
                self.tree.string("Feedback", self.CUE_WHY)["localizations"][language] = unit(why)
                self.assertFinds(f"({language}): is not its first words")

    def test_a_feedback_line_without_its_why_cannot_be_checked(self) -> None:
        self.put_cue()
        del self.tree.files["Feedback"]["strings"][self.CUE_WHY]
        self.assertFinds("needs 'That\u2019s on purpose.' and 'Why' in the same language")

    def test_a_value_not_marked_translated(self) -> None:
        self.tree.string("AndariumCore", "Paused")["localizations"]["zh-Hant"] = unit(
            "已暫停", "needs_review"
        )
        self.assertFinds("not 'translated'")

    def test_a_new_value(self) -> None:
        self.tree.string("Localizable", "Virtual machine")["localizations"]["zh-Hans"] = unit(
            "虚拟机", "new"
        )
        self.assertFinds("not 'translated'")

    def test_an_empty_value(self) -> None:
        self.tree.string("Localizable", "Virtual machine")["localizations"]["ja"] = unit(" ")
        self.assertFinds("is empty")

    def test_a_stale_key(self) -> None:
        self.tree.string("Localizable", "Virtual machine")["extractionState"] = "stale"
        self.assertFinds("is stale")

    def test_a_missing_format_specifier(self) -> None:
        self.tree.string("Localizable", "%@ of %@")["localizations"]["ja"] = unit("%1$@中")
        self.assertFinds("are not those of the source")

    def test_a_named_key_takes_its_specifiers_from_its_english_value(self) -> None:
        self.tree.string("Localizable", "storage.of")["localizations"]["ja"] = unit("%1$@")
        self.assertFinds("are not those of the source")

    def test_reordered_specifiers_need_positions(self) -> None:
        self.tree.string("Localizable", "%@ of %@")["localizations"]["zh-Hant"] = unit("%2$@/%@")
        self.assertFinds("mixes positional and plain")

    def test_positions_that_skip_a_number(self) -> None:
        self.tree.string("Localizable", "%@ of %@")["localizations"]["ja"] = unit("%1$@/%3$@")
        self.assertFinds("are not 1 to 2")

    def test_a_plural_category_a_language_does_not_have(self) -> None:
        plural = self.tree.string("Localizable", "%lld snapshots")["localizations"]["ja"][
            "variations"
        ]["plural"]
        plural["one"] = unit("%lld X")
        self.assertFinds("plural category 'one', which ja does not have")

    def test_a_plural_without_other(self) -> None:
        plural = self.tree.string("Localizable", "%lld snapshots")["localizations"]["ja"][
            "variations"
        ]["plural"]
        plural["many"] = plural.pop("other")
        self.assertFinds("plural variations without 'other'")

    def test_app_shortcut_phrases_pass_and_each_is_checked(self) -> None:
        self.assertEqual(self.problems(), [])
        self.tree.string("AppShortcuts", PHRASE)["localizations"]["ja"] = phrases(
            "${applicationName}で${target}を開く", "Open an Android app in ${applicationName}"
        )
        self.assertFinds("(ja/phrase 2): is an English form of the key")

    def test_app_shortcut_phrases_not_marked_translated(self) -> None:
        self.tree.string("AppShortcuts", PHRASE)["localizations"]["zh-Hant"] = phrases(
            "在${applicationName}中打開${target}",
            "在${applicationName}中打開Android應用程式",
            state="new",
        )
        self.assertFinds("is in the state 'new'")

    def test_app_shortcut_phrases_missing_a_language(self) -> None:
        del self.tree.string("AppShortcuts", PHRASE)["localizations"]["zh-Hans"]
        self.assertFinds("has no zh-Hans translation")

    def test_a_google_name_in_a_value(self) -> None:
        self.tree.string("Localizable", "Virtual machine")["localizations"]["zh-Hans"] = unit(
            "Google 虚拟机"
        )
        self.assertFinds("names a Google product")

    def test_a_google_name_in_a_key(self) -> None:
        self.tree.files["Localizable"]["strings"]["Open Google Play"] = entry(
            ja="開く", zh_Hans="打开", zh_Hant="開啟", es="Abrir", ar="فتح"
        )
        self.assertFinds("names a Google product")

    def put_notice(self, catalog_name: str, translations: dict[str, str] | None = None) -> str:
        """The no-Google-apps notice's own title in a catalog, as the application carries it."""
        key = "No Google apps" if catalog_name == "Localizable" else "Missing Google apps?"
        self.assertIn(key, self.script.GOOGLE_NOTICE_KEYS[catalog_name])
        values = {
            "ja": "Googleのアプリは意図的に非搭載",
            "zh_Hans": "有意不含Google应用",
            "zh_Hant": "刻意不內建Google應用程式",
            "es": "Las apps de Google no se incluyen a propósito",
            "ar": "تطبيقات Google غير مضمّنة عمدًا",
        }
        values.update(translations or {})
        self.tree.files[catalog_name]["strings"][key] = entry(**values)
        return key

    def test_the_notice_may_name_google_in_every_language(self) -> None:
        for catalog_name in ("Localizable", "Feedback"):
            self.put_notice(catalog_name)
        body = next(
            iter(sorted(self.script.GOOGLE_NOTICE_KEYS["Localizable"] - {"No Google apps"}))
        )
        self.tree.files["Localizable"]["strings"][body] = entry(
            ja="Googleは、自社のアプリとGoogle Play開発者サービスを、認定済みデバイスのメーカーにのみライセンス供与しています。",
            zh_Hans="Google仅向制造商授权其应用和Google Play服务。",
            zh_Hant="Google只向製造商授權其應用程式和Google Play服務。",
            es="Google solo concede licencia de sus apps y de Google Play services a fabricantes de dispositivos certificados.",
            ar="تمنح Google ترخيص تطبيقاتها و Google Play services لمصنّعي الأجهزة المعتمدة فقط.",
        )
        self.assertEqual(self.problems(), [])

    def test_the_notice_names_no_other_google_product(self) -> None:
        self.put_notice("Localizable", {"zh_Hans": "有意不含Google应用"})
        self.assertEqual(self.problems(), [])  # a name the notice may use, with Latin letters
        for name in (
            "Gmail",
            "Play Store",
            "YouTube",
            "google",
            "Google Play Store",
            "Google Play商店",
            "Google Play Protect",
            "Google Maps",
            "Google One",
            "GoogleTV",
            "Google Play",
        ):
            with self.subTest(name=name):
                self.put_notice("Localizable", {"ja": f"{name}は意図的に非搭載"})
                self.assertFinds("names a Google product")

    def test_the_notice_may_name_google_play_services_in_each_language(self) -> None:
        for name in (
            "Google Play services",
            "Google Play服务",
            "Google Play服務",
            "Google Play開発者サービス",
            "Google",
        ):
            with self.subTest(name=name):
                self.put_notice("Localizable", {"ja": f"{name}は意図的に非搭載"})
                self.assertEqual(self.problems(), [])

    def test_the_notice_keeps_google_in_latin_letters(self) -> None:
        self.put_notice("Localizable", {"zh_Hans": "有意不含谷歌应用"})
        self.assertFinds("names a Google product")
        self.put_notice(
            "Localizable",
            {"zh_Hans": "有意不含Google应用", "ja": "グーグルのアプリは意図的に非搭載"},
        )
        self.assertFinds("names a Google product")

    def test_another_key_may_not_name_google_beside_the_notice(self) -> None:
        self.put_notice("Localizable")
        self.tree.files["Localizable"]["strings"]["Open Google Play"] = entry(
            ja="開く", zh_Hans="打开", zh_Hant="開啟", es="Abrir", ar="فتح"
        )
        self.assertFinds("names a Google product")

    def test_another_key_may_not_name_google_beside_the_feedback_notice(self) -> None:
        self.put_notice("Feedback")
        self.tree.files["Feedback"]["strings"]["Open Google Play"] = entry(
            ja="開く", zh_Hans="打开", zh_Hant="開啟", es="Abrir", ar="فتح"
        )
        self.assertFinds("names a Google product")

    def test_the_notice_in_another_catalog_may_not_name_google(self) -> None:
        # The notice's key in another catalog is not the notice.
        key = self.put_notice("Localizable")
        del self.tree.files["Localizable"]["strings"][key]
        self.tree.files["JIT"]["strings"][key] = entry(
            ja="Googleのアプリが見つかりませんか？",
            zh_Hans="找不到Google应用？",
            zh_Hant="找不到Google應用程式？",
            es="¿No encuentras las apps de Google?",
            ar="ألا تجد تطبيقات Google؟",
        )
        self.assertFinds("names a Google product")

    def test_the_feedback_notice_in_another_catalog_may_not_name_google(self) -> None:
        # The Feedback table's key in the Localizable catalog, or the reverse, is not the notice.
        feedback_key = self.put_notice("Feedback")
        del self.tree.files["Feedback"]["strings"][feedback_key]
        self.tree.files["Localizable"]["strings"][feedback_key] = entry(
            ja="Googleのアプリが見つかりませんか？",
            zh_Hans="找不到Google应用？",
            zh_Hant="找不到Google應用程式？",
            es="¿No encuentras las apps de Google?",
            ar="ألا تجد تطبيقات Google؟",
        )
        self.assertFinds("names a Google product")

    def test_english_left_untranslated(self) -> None:
        self.tree.files["Localizable"]["strings"]["Erase virtual machine"] = entry(
            ja="Erase virtual machine",
            zh_Hans="抹掉虚拟机",
            zh_Hant="清除虛擬機器",
            es="Borrar máquina virtual",
            ar="مسح الجهاز الافتراضي",
        )
        self.assertFinds("is an English form of the key")

    def test_a_plural_form_left_in_english(self) -> None:
        plural = self.tree.string("Localizable", "%lld snapshots")["localizations"]["ja"][
            "variations"
        ]["plural"]
        plural["other"] = unit("%lld snapshots")
        self.assertFinds("is an English form of the key")

    def test_a_translation_that_is_the_singular_english_form(self) -> None:
        plural = self.tree.string("Localizable", "%lld snapshots")["localizations"]["zh-Hans"][
            "variations"
        ]["plural"]
        plural["other"] = unit("%lld snapshot")
        self.assertFinds("is an English form of the key")

    def test_a_translation_that_differs_from_the_english_only_in_case(self) -> None:
        self.tree.string("Localizable", "Virtual machine")["localizations"]["ja"] = unit(
            "Virtual Machine"
        )
        self.assertFinds("differs from the English text")

    def test_a_named_key_left_as_its_english_value(self) -> None:
        localizations = self.tree.string("Localizable", "storage.of")["localizations"]
        localizations["en"] = unit("%1$@ out of %2$@")
        localizations["ja"] = unit("%1$@ out of %2$@")
        self.assertFinds("is an English form of the key")

    def test_an_info_plist_value_left_in_english(self) -> None:
        self.tree.string("InfoPlist", "NSMicrophoneUsageDescription")["localizations"]["ja"] = unit(
            PERMISSION
        )
        self.assertFinds("is an English form of the key")

    def test_an_unescaped_percent_in_a_value(self) -> None:
        self.tree.string("AndariumCore", "Paused")["localizations"]["ja"] = unit("100% 一時停止")
        self.assertFinds("write `%%`")

    def test_an_escaped_percent_is_fine(self) -> None:
        self.tree.string("AndariumCore", "Paused")["localizations"]["ja"] = unit("100%%一時停止")
        self.assertEqual(self.problems(), [])

    def test_an_unescaped_percent_in_a_key(self) -> None:
        self.tree.files["AndariumCore"]["strings"]["Up to 100%"] = entry(
            ja="最大100%%",
            zh_Hans="最多100%%",
            zh_Hant="最多100%%",
            es="Hasta un 100%%",
            ar="حتى 100%%",
        )
        self.assertFinds("write `%%`")

    def put_percent_note(self, **values: str) -> None:
        note = "Up to 100% faster."
        self.tree.files["WhatsNew"]["strings"][note] = {
            "extractionState": "manual",
            **entry(**values),
        }
        self.tree.whats_new[0]["entries"].append({"title": NOTE, "text": note})

    def test_a_percent_sign_in_a_whats_new_note_is_fine(self) -> None:
        """The What's New table is shown as written, so its percent sign is not escaped."""
        self.put_percent_note(
            ja="最大100%高速です。",
            zh_Hans="最多快100%。",
            zh_Hant="最多快100%。",
            es="Hasta un 100% más rápido.",
            ar="أسرع بنسبة تصل إلى 100%.",
        )
        self.assertEqual(self.problems(), [])

    def test_an_escaped_percent_in_a_whats_new_note(self) -> None:
        self.put_percent_note(
            ja="最大100%%高速です。",
            zh_Hans="最多快100%。",
            zh_Hant="最多快100%。",
            es="Hasta un 100% más rápido.",
            ar="أسرع بنسبة تصل إلى 100%.",
        )
        self.assertFinds("write `%`")

    def test_a_retired_word_for_the_virtual_machine(self) -> None:
        for language, word in (("zh-Hans", "客户机"), ("zh-Hant", "客體"), ("ja", "ゲスト")):
            with self.subTest(language=language):
                self.setUp()
                self.tree.string("Localizable", "Virtual machine")["localizations"][language] = (
                    unit(f"{word}の画面")
                )
                self.assertFinds("which the glossary retired")

    def test_the_polite_pronoun_in_chinese(self) -> None:
        for language in ("zh-Hans", "zh-Hant"):
            with self.subTest(language=language):
                self.setUp()
                self.tree.string("Localizable", "Virtual machine")["localizations"][language] = (
                    unit("请您等待")
                )
                self.assertFinds("which the glossary retired")

    def test_a_space_between_chinese_and_a_latin_word_or_a_number(self) -> None:
        for text in ("内存 Andarium", "Andarium 内存", "内存 2.5 GiB", "共 %lld 个"):
            with self.subTest(text=text):
                self.setUp()
                self.tree.string("Localizable", "Virtual machine")["localizations"]["zh-Hans"] = (
                    unit(text)
                )
                self.assertFinds("space between Chinese or Japanese text and a Latin word")

    def test_a_number_keeps_the_space_before_its_unit(self) -> None:
        self.tree.string("Localizable", "Virtual machine")["localizations"]["zh-Hans"] = unit(
            "内存2.5 GiB"
        )
        self.assertEqual(self.problems(), [])

    def test_half_width_punctuation_after_chinese_or_japanese(self) -> None:
        for text in ("要抹掉吗?", "好!", "一,二", "仮想マシン;"):
            with self.subTest(text=text):
                self.setUp()
                self.tree.string("Localizable", "Virtual machine")["localizations"]["ja"] = unit(
                    text
                )
                self.assertFinds("half-width")

    def test_the_names_of_the_application_need_no_translation_in_info_plist(self) -> None:
        self.tree.files["InfoPlist"]["strings"]["CFBundleDisplayName"] = {"shouldTranslate": False}
        self.tree.files["InfoPlist"]["strings"]["CFBundleName"] = {"shouldTranslate": False}
        self.assertEqual(self.problems(), [])

    def test_a_missing_jit_catalog(self) -> None:
        self.tree.write()
        (self.tree.root / self.script.CATALOGS["JIT"]).unlink()
        self.assertTrue(
            any("is missing" in problem for problem in self.script.check(self.tree.root))
        )

    def test_a_missing_background_catalog(self) -> None:
        self.tree.write()
        (self.tree.root / self.script.CATALOGS["Background"]).unlink()
        self.assertTrue(
            any("is missing" in problem for problem in self.script.check(self.tree.root))
        )

    def test_a_background_string_without_a_language(self) -> None:
        del self.tree.string("Background", "Pause Android")["localizations"]["es"]
        self.assertFinds("has no es translation")

    def test_a_jit_string_without_a_language(self) -> None:
        del self.tree.string("JIT", "Preparing JIT")["localizations"]["zh-Hant"]
        self.assertFinds("has no zh-Hant translation")

    def test_an_untranslated_key_off_the_list(self) -> None:
        self.tree.files["Localizable"]["strings"]["Metal"] = {"shouldTranslate": False}
        self.assertFinds("is not translated but is not on the list")

    def test_a_list_entry_for_a_key_that_is_gone(self) -> None:
        self.tree.english_only["identical"].append(
            {"catalog": "Localizable", "key": "Gone", "reason": "none"}
        )
        self.assertFinds("names 'Gone'")

    def test_an_english_text_no_longer_in_its_file(self) -> None:
        self.tree.sources["Andarium/Andarium/Shared/Dev.swift"] = "// nothing\n"
        self.assertFinds("is no longer in")

    def test_an_english_text_that_a_catalog_translates(self) -> None:
        self.tree.files["Localizable"]["strings"]["JIT"] = entry(
            ja="JIT",
            zh_Hans="即时编译",
            zh_Hant="即時編譯",
            es="compilación JIT",
            ar="التجميع الفوري JIT",
        )
        self.assertFinds("a catalog translates it")

    def test_a_note_with_the_text_of_an_english_text_translates_nothing(self) -> None:
        self.tree.files["WhatsNew"]["strings"]["JIT"] = entry(
            ja="JIT", zh_Hans="JIT", zh_Hant="JIT", es="JIT", ar="JIT"
        )
        self.tree.whats_new[0]["entries"].append({"title": "JIT", "text": NOTE})
        self.tree.english_only["identical"].append(
            {"catalog": "WhatsNew", "key": "JIT", "reason": "a term"}
        )
        self.assertEqual(self.problems(), [])

    def test_a_permission_text_without_an_entry(self) -> None:
        del self.tree.files["InfoPlist"]["strings"]["NSMicrophoneUsageDescription"]
        self.assertFinds("has no entry for NSMicrophoneUsageDescription")

    def test_a_permission_entry_that_differs_from_the_project(self) -> None:
        self.tree.string("InfoPlist", "NSMicrophoneUsageDescription")["localizations"]["en"] = unit(
            "Something else."
        )
        self.assertFinds("differs from the project's text")

    def test_a_permission_text_of_another_target_is_not_expected(self) -> None:
        self.tree.project = self.tree.project.replace(
            '"settings": {} } ] }',
            f'"settings": {{ "INFOPLIST_KEY_NSCameraUsageDescription": "Camera." }} }} ] }}',
        )
        self.assertEqual(self.problems(), [])

    DEBUG_TEXT = "Andarium uses contacts only when you turn on contacts."

    def with_debug_only_key(
        self, text: str = DEBUG_TEXT, entry_text: str | None = DEBUG_TEXT
    ) -> None:
        """The project sets a permission text for the Debug configuration alone; the catalog has its entry."""
        self.tree.project = self.tree.project.replace(
            '    "INFOPLIST_KEY_NSMicrophoneUsageDescription"',
            f'    "INFOPLIST_KEY_NSContactsUsageDescription[config=Debug]": "{text}",\n'
            '    "INFOPLIST_KEY_NSMicrophoneUsageDescription"',
        )
        if entry_text is not None:
            self.tree.files["InfoPlist"]["strings"]["NSContactsUsageDescription"] = {
                "localizations": {
                    "en": unit(entry_text),
                    **{lang: unit(tagged(lang, WORD_CONTACTS.get(lang, "word"))) for lang in LANGS},
                }
            }

    def test_a_permission_text_of_one_configuration_needs_its_entry_too(self) -> None:
        self.with_debug_only_key()
        self.assertEqual(self.problems(), [])
        self.with_debug_only_key(entry_text=None)
        del self.tree.files["InfoPlist"]["strings"]["NSContactsUsageDescription"]
        self.assertFinds("has no entry for NSContactsUsageDescription")

    def test_a_permission_entry_that_differs_from_the_text_of_one_configuration(self) -> None:
        self.with_debug_only_key(entry_text="Something else.")
        self.assertFinds("NSContactsUsageDescription differs from the project's text")

    def test_every_text_a_key_has_must_be_the_catalogs_english(self) -> None:
        # The key is set for every configuration, and again for one with another text.
        self.tree.project = self.tree.project.replace(
            '    "INFOPLIST_KEY_NSMicrophoneUsageDescription"',
            '    "INFOPLIST_KEY_NSMicrophoneUsageDescription[config=Debug]": "Another text.",\n'
            '    "INFOPLIST_KEY_NSMicrophoneUsageDescription"',
        )
        self.assertFinds("NSMicrophoneUsageDescription differs from the project's text")

    def test_a_catalog_entry_for_a_key_no_configuration_sets_is_refused(self) -> None:
        self.with_debug_only_key()
        self.tree.project = self.tree.project.replace(
            f'    "INFOPLIST_KEY_NSContactsUsageDescription[config=Debug]": "{self.DEBUG_TEXT}",\n',
            "",
        )
        self.assertFinds(
            "NSContactsUsageDescription is not a permission text of the Andarium target"
        )

    def test_a_permission_text_of_one_configuration_in_another_target_is_not_expected(self) -> None:
        self.tree.project = self.tree.project.replace(
            '"settings": {} } ] }',
            '"settings": { "INFOPLIST_KEY_NSContactsUsageDescription[config=Debug]": "Text." } } ] }',
        )
        self.assertEqual(self.problems(), [])

    def test_a_whats_new_note_without_an_entry(self) -> None:
        self.tree.whats_new[0]["entries"].append({"title": "More", "points": ["A new point"]})
        self.assertFinds("has no entry for the note 'A new point'")

    def test_a_whats_new_entry_that_is_no_note(self) -> None:
        self.tree.files["WhatsNew"]["strings"]["Removed note"] = entry(
            ja="a", zh_Hans="b", zh_Hant="c", es="d", ar="e"
        )
        self.assertFinds("is no note of")

    def test_a_missing_notes_file(self) -> None:
        self.tree.write()
        for relative in self.script.NOTE_FILES.values():
            (self.tree.root / relative).unlink()
            self.assertTrue(
                any(
                    relative in problem and "is missing" in problem
                    for problem in self.script.check(self.tree.root)
                )
            )
            self.tree.write()

    def test_a_note_of_the_jit_file_needs_an_entry_in_its_own_table(self) -> None:
        self.tree.whats_new_jit[0]["entries"].append(
            {"title": "More", "points": ["A new JIT point"]}
        )
        self.assertFinds("WhatsNewJIT.xcstrings")
        self.assertFinds("has no entry for the note 'A new JIT point'")

    def test_a_note_of_the_background_file_needs_an_entry_in_its_own_table(self) -> None:
        self.tree.whats_new_background[0]["entries"].append(
            {"title": "More", "points": ["A new background point"]}
        )
        self.assertFinds("WhatsNewBackground.xcstrings")
        self.assertFinds("has no entry for the note 'A new background point'")

    def test_a_background_note_in_the_table_of_the_jit_file_is_no_note_of_it(self) -> None:
        self.tree.files["WhatsNewJIT"]["strings"][BACKGROUND_NOTE] = {
            "extractionState": "manual",
            **entry(ja="a", zh_Hans="b", zh_Hant="c", es="d", ar="e"),
        }
        self.assertFinds("is no note of")

    def test_the_additions_are_set_in_the_order_the_application_sets_them(self) -> None:
        # The background file comes first: an entry of the JIT's file may follow one of its.
        self.assertEqual(self.script.ADDITION_TABLES, ("WhatsNewBackground", "WhatsNewJIT"))
        self.tree.whats_new = [{"build": 1, "entries": [{"id": "speed", "text": NOTE}]}]
        self.tree.whats_new_background[0].update(
            after="speed", entries=[{"id": "away", "text": BACKGROUND_NOTE}]
        )
        self.tree.whats_new_jit[0]["after"] = "away"
        self.assertEqual(self.problems(), [])
        # The other way round the JIT's entry would follow one that does not exist yet.
        self.tree.whats_new_jit[0].update(after="speed")
        self.tree.whats_new_background[0].update(after="jit")
        self.assertFinds("`after` names 'jit'", "build 1")

    def test_a_jit_note_in_the_table_of_the_other_file_is_no_note_of_it(self) -> None:
        self.tree.files["WhatsNew"]["strings"][JIT_NOTE] = {
            "extractionState": "manual",
            **entry(ja="a", zh_Hans="b", zh_Hant="c", es="d", ar="e"),
        }
        self.assertFinds("is no note of")

    def test_a_jit_addition_follows_or_replaces_an_entry_of_its_release(self) -> None:
        self.tree.whats_new = [{"build": 1, "entries": [{"id": "speed", "text": NOTE}]}]
        addition = self.tree.whats_new_jit[0]
        for field in ("after", "replaces"):
            addition[field] = "speed"
            self.assertEqual(self.problems(), [])
            addition[field] = "sped"
            self.assertFinds(f"`{field}` names 'sped'", "build 1")
            del addition[field]
        # An entry of another release is none of this one's.
        addition.update(build=2, replaces="speed")
        self.assertFinds("`replaces` names 'speed'", "build 2")

    def test_the_jit_notes_table_is_shown_as_written(self) -> None:
        note = "JIT does 100%% of the work."
        self.tree.files["WhatsNewJIT"]["strings"][note] = {
            "extractionState": "manual",
            **entry(ja="a", zh_Hans="b", zh_Hant="c", es="d", ar="e"),
        }
        self.tree.whats_new_jit[0]["entries"].append({"title": "More", "text": note})
        self.assertFinds("has `%%` in a table that is shown as written")

    def test_a_catalog_in_another_source_language(self) -> None:
        self.tree.files["AndariumCore"]["sourceLanguage"] = "de"
        self.assertFinds("the source language is 'de'")

    def test_a_missing_catalog(self) -> None:
        self.tree.write()
        (self.tree.root / self.script.CATALOGS["WhatsNew"]).unlink()
        self.assertTrue(
            any("is missing" in problem for problem in self.script.check(self.tree.root))
        )


@unittest.skipUnless(shutil.which("xcrun"), "xcstringstool is part of Xcode")
class SyncTests(unittest.TestCase):
    def setUp(self) -> None:
        self.script = load_script()
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.scratch = pathlib.Path(scratch.name)
        self.tree = Tree(self.scratch / "tree", self.script)
        self.source = "Andarium/Andarium/Shared/Home.swift"
        self.tree.sources[self.source] = "// strings are extracted from here\n"
        self.root = self.tree.write()
        self.data = self.scratch / "build" / "Home.stringsdata"

    def extract(
        self,
        *keys: str,
        jit: tuple[str, ...] = ("Preparing JIT",),
        background: tuple[str, ...] = ("Pause Android",),
        feedback: tuple[str, ...] = FEEDBACK_KEYS,
        follow: tuple[str, ...] = ("Follow developer on %@",),
        shortcuts: tuple[str, ...] = (PHRASE,),
    ) -> None:
        self.data.parent.mkdir(parents=True, exist_ok=True)

        def table(texts: tuple[str, ...]) -> list[dict]:
            return [
                {"comment": "", "key": key, "location": {"startingColumn": 1, "startingLine": 1}}
                for key in texts
            ]

        body = {
            "source": str(self.root / self.source),
            "tables": {
                "Localizable": table(keys),
                "JIT": table(jit),
                "Background": table(background),
                "Feedback": table(feedback),
                "FollowX": table(follow),
                "AppShortcuts": [
                    {
                        "key": key,
                        "location": {"startingColumn": 1, "startingLine": 1},
                        "values": [key, "Open an Android app in ${applicationName}"]
                        if key == PHRASE
                        else [key],
                    }
                    for key in shortcuts
                ],
            },
            "version": 1,
        }
        self.data.write_text(json.dumps(body), encoding="utf-8")

    def sync(self, *extra: str) -> list[str]:
        return self.script.sync(self.root, [self.data.parent], "--check" in extra)

    def catalog(self) -> dict:
        return json.loads(
            (self.root / self.script.CATALOGS["Localizable"]).read_text(encoding="utf-8")
        )["strings"]

    def test_a_new_string_is_added_untranslated_and_the_check_then_fails(self) -> None:
        self.extract(
            "Virtual machine",
            "%@ of %@",
            "%lld snapshots",
            "Retina",
            "storage.of",
            "Erase virtual machine",
        )
        problems = self.sync("--check")
        self.assertEqual(len(problems), 1, problems)
        self.assertIn("1 to add ['Erase virtual machine']", problems[0])
        self.assertNotIn("Erase virtual machine", self.catalog(), "--check must change nothing")
        self.assertEqual(self.sync(), [])
        self.assertNotIn("localizations", self.catalog()["Erase virtual machine"])
        self.assertEqual(self.sync("--check"), [])
        self.assertTrue(
            any("has no ja translation" in problem for problem in self.script.check(self.root))
        )

    def test_a_string_the_code_dropped_becomes_stale(self) -> None:
        self.extract("Virtual machine", "%@ of %@", "Retina", "storage.of")
        self.assertEqual(self.sync(), [])
        self.assertEqual(self.catalog()["%lld snapshots"].get("extractionState"), "stale")
        self.assertTrue(any("is stale" in problem for problem in self.script.check(self.root)))

    def test_a_tree_in_step_has_nothing_to_change(self) -> None:
        self.extract("Virtual machine", "%@ of %@", "%lld snapshots", "Retina", "storage.of")
        self.assertEqual(self.sync("--check"), [])

    def test_a_jit_string_of_the_development_build_is_in_step(self) -> None:
        self.extract("Virtual machine", "%@ of %@", "%lld snapshots", "Retina", "storage.of")
        self.assertEqual(self.sync("--check"), [])

    def test_a_missing_jit_string_is_found(self) -> None:
        self.extract(
            "Virtual machine",
            "%@ of %@",
            "%lld snapshots",
            "Retina",
            "storage.of",
            jit=("Preparing JIT", "A new JIT text"),
        )
        problems = self.sync("--check")
        self.assertEqual(len(problems), 1, problems)
        self.assertIn("JIT: is out of step with the code: 1 to add ['A new JIT text']", problems[0])

    def test_a_feedback_string_of_the_arranged_build_is_in_step(self) -> None:
        self.extract("Virtual machine", "%@ of %@", "%lld snapshots", "Retina", "storage.of")
        self.assertEqual(self.sync("--check"), [])

    def test_a_missing_feedback_string_is_found(self) -> None:
        self.extract(
            "Virtual machine",
            "%@ of %@",
            "%lld snapshots",
            "Retina",
            "storage.of",
            feedback=(*FEEDBACK_KEYS, "A new feedback text"),
        )
        problems = self.sync("--check")
        self.assertEqual(len(problems), 1, problems)
        self.assertIn(
            "Feedback: is out of step with the code: 1 to add ['A new feedback text']", problems[0]
        )

    def test_a_development_build_without_send_feedback_is_refused_not_read_as_stale(self) -> None:
        self.extract(
            "Virtual machine", "%@ of %@", "%lld snapshots", "Retina", "storage.of", feedback=()
        )
        problems = self.sync("--check")
        self.assertEqual(len(problems), 1, problems)
        self.assertIn(
            "Feedback: has no extracted strings: build with FEEDBACK_ADDRESS=feedback@example.com",
            problems[0],
        )

    def test_a_follow_x_string_of_the_arranged_build_is_in_step(self) -> None:
        self.extract("Virtual machine", "%@ of %@", "%lld snapshots", "Retina", "storage.of")
        self.assertEqual(self.sync("--check"), [])

    def test_a_missing_follow_x_string_is_found(self) -> None:
        self.extract(
            "Virtual machine",
            "%@ of %@",
            "%lld snapshots",
            "Retina",
            "storage.of",
            follow=("Follow developer on %@", "A new row text"),
        )
        problems = self.sync("--check")
        self.assertEqual(len(problems), 1, problems)
        self.assertIn(
            "FollowX: is out of step with the code: 1 to add ['A new row text']", problems[0]
        )

    def test_a_development_build_without_the_row_is_refused_not_read_as_stale(self) -> None:
        self.extract(
            "Virtual machine", "%@ of %@", "%lld snapshots", "Retina", "storage.of", follow=()
        )
        problems = self.sync("--check")
        self.assertEqual(len(problems), 1, problems)
        self.assertIn(
            "FollowX: has no extracted strings: build with FOLLOW_X_HANDLE=example_handle",
            problems[0],
        )

    def test_an_app_shortcut_phrase_of_the_arranged_build_is_in_step(self) -> None:
        self.extract("Virtual machine", "%@ of %@", "%lld snapshots", "Retina", "storage.of")
        self.assertEqual(self.sync("--check"), [])

    def test_a_missing_app_shortcut_phrase_is_found(self) -> None:
        self.extract(
            "Virtual machine",
            "%@ of %@",
            "%lld snapshots",
            "Retina",
            "storage.of",
            shortcuts=(PHRASE, "Close ${target} in ${applicationName}"),
        )
        problems = self.sync("--check")
        self.assertEqual(len(problems), 1, problems)
        self.assertIn(
            "AppShortcuts: is out of step with the code: 1 to add ['Close ${target} in ${applicationName}']",
            problems[0],
        )

    def test_an_empty_key_is_refused_with_its_place_and_reaches_no_catalog(self) -> None:
        self.extract("Virtual machine", "%@ of %@", "%lld snapshots", "Retina", "storage.of", "")
        for extra in (("--check",), ()):
            problems = self.sync(*extra)
            self.assertEqual(len(problems), 1, problems)
            self.assertIn(f"empty string key at {self.source}:1", problems[0])
        self.assertNotIn("", self.catalog(), "a sync wrote the empty key into the catalog")

    def test_a_build_without_extracted_strings(self) -> None:
        empty = self.scratch / "empty"
        empty.mkdir()
        problems = self.script.sync(self.root, [empty], True)
        self.assertEqual(len(problems), 1)
        self.assertIn("no .stringsdata", problems[0])


if __name__ == "__main__":
    unittest.main()
