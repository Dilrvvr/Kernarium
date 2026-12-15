/* SPDX-License-Identifier: Apache-2.0 */

import android.accessibilityservice.AccessibilityService;
import android.accessibilityservice.AccessibilityServiceInfo;
import android.app.UiAutomation;
import android.content.res.Resources;
import android.graphics.Rect;
import android.icu.text.CaseMap;
import android.icu.util.ULocale;
import android.os.HandlerThread;
import android.os.Looper;
import android.os.SystemClock;
import android.text.Spanned;
import android.text.style.LocaleSpan;
import android.view.accessibility.AccessibilityNodeInfo;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.TimeoutException;
import java.util.stream.Collectors;

/** Runs from app_process as the shell on a fresh proof guest. */
public final class LocaleSpeechProbe {
    private static final String WIZARD = "org.lineageos.setupwizard";
    private static final String TITLE_ID = WIZARD + ":id/sud_items_title";
    private static final int MAX_PAGES = 160;
    private static final long CHANGE_MS = 15000;

    // These en-US examples fix the exact text and UTF-16 ranges independently
    // of the wizard's LocaleStore and LocaleHelper calls.
    // The fresh en-US picker must exercise the translated country qualifier.
    private static final Example REQUIRED_QUALIFIED = new Example("", "es-US", "Español (Estados Unidos)",
            "Español (Estados Unidos), Spanish (United States)", 24, 49, true);
    private static final List<Example> EXAMPLES = Arrays.asList(
            new Example("", "en", "English", "English", 7, 0, true),
            new Example("", "en-US", "English (United States)", "English (United States)", 23, 0, true),
            new Example("", "ja", "日本語", "にほんご, Japanese", 4, 14, true),
            new Example("", "ja-JP", "日本語 (日本)", "にほんご (にほん), Japanese (Japan)", 10, 28, false),
            new Example("", "zh-Hans", "简体中文", "简体中文, Simplified Chinese", 4, 24, true),
            new Example("", "zh-Hant", "繁體中文", "繁體中文, Traditional Chinese", 4, 25, true),
            new Example("", "ar", "العربية", "العربية, Arabic", 7, 15, true),
            new Example("", "hi", "हिन्दी", "हिन्दी, Hindi", 6, 13, true),
            new Example("", "th", "ไทย", "ไทย, Thai", 3, 9, true),
            new Example("", "es", "Español", "Español, Spanish", 7, 16, true),
            REQUIRED_QUALIFIED,
            new Example("zh-Hans", "zh-Hans-CN", "中国", "中国, China", 2, 9, true));

    private final UiAutomation automation;
    private final boolean structureOnly;
    private final Locale uiLocale;
    private final Map<String, Set<Locale>> languagesByTitle = new HashMap<>();
    private final Map<Locale, Set<Locale>> regionsByParent = new HashMap<>();
    private final Map<Locale, Set<Locale>> numberingByRegion = new HashMap<>();
    private final Map<String, String> utterances = new HashMap<>();
    private final Set<Example> checkedExamples = new HashSet<>();

    private LocaleSpeechProbe(UiAutomation automation, Resources resources, boolean structureOnly) {
        this.automation = automation;
        this.structureOnly = structureOnly;
        uiLocale = resources.getConfiguration().getLocales().get(0);
        require(Locale.US.equals(uiLocale), "expected en-US resources, got " + uiLocale.toLanguageTag());

        // Read the platform inventory without a settings-provider connection.
        int id = resources.getIdentifier("supported_locales", "array", "android");
        require(id != 0, "could not find the supported locale resource");
        Set<Locale> translated = Arrays.stream(resources.getAssets().getLocales())
                .map(Locale::forLanguageTag).map(LocaleSpeechProbe::languageScript)
                .collect(Collectors.toSet());
        for (String tag : resources.getStringArray(id)) {
            Locale raw = Locale.forLanguageTag(tag);
            if (raw.getCountry().isEmpty() || raw.equals(Locale.forLanguageTag("en-XA"))
                    || raw.equals(Locale.forLanguageTag("ar-XB")) || !translated.contains(languageScript(raw))) {
                continue;
            }
            Locale region = raw.stripExtensions();
            Locale language = parentOf(region);
            regionsByParent.computeIfAbsent(language, unused -> new HashSet<>()).add(region);
            numberingByRegion.computeIfAbsent(region, unused -> new HashSet<>()).add(raw);

            // With a fresh en-US guest and no SIM, the suggested country is US.
            Locale choice = raw.getCountry().equals(uiLocale.getCountry()) ? raw : language;
            languagesByTitle.computeIfAbsent(displayName(choice, choice, false), unused -> new HashSet<>())
                    .add(choice);
        }
    }

    private static Locale parentOf(Locale locale) {
        return new Locale.Builder().setLocale(locale.stripExtensions()).setRegion("").build();
    }

    private static Locale languageScript(Locale locale) {
        return parentOf(ULocale.addLikelySubtags(ULocale.forLocale(locale.stripExtensions())).toLocale());
    }

    private static String displayName(Locale locale, Locale display, boolean country) {
        ULocale displayLocale = ULocale.forLocale(display);
        if (country) {
            String tag = locale.toLanguageTag();
            String name = ULocale.getDisplayCountry(tag, displayLocale);
            return locale.getUnicodeLocaleType("nu") == null ? name
                    : name + " (" + ULocale.getDisplayKeywordValue(tag, "numbers", displayLocale) + ")";
        }

        String tag = locale.stripExtensions().toLanguageTag();
        String language = locale.getLanguage();
        boolean dialect = language.equals("fa") || language.equals("ro") || language.equals("zh");
        String name = dialect ? ULocale.getDisplayNameWithDialect(tag, displayLocale)
                : ULocale.getDisplayName(tag, displayLocale);
        return CaseMap.toTitle().wholeString().noLowercase().apply(display, null, name);
    }

    private Set<Locale> children(Locale locale) {
        if (locale.getCountry().isEmpty()) {
            return regionsByParent.getOrDefault(locale, Collections.emptySet());
        }
        return numberingByRegion.getOrDefault(locale.stripExtensions(), Collections.emptySet());
    }

    private Locale resolveTitle(Locale parent, String title) {
        Set<Locale> candidates = parent == null ? languagesByTitle.getOrDefault(title, Collections.emptySet())
                : children(parent).stream().filter(locale -> displayName(locale, locale, true).equals(title))
                        .collect(Collectors.toSet());
        require(candidates.size() == 1, "title does not identify one selectable locale under "
                + parent + ": " + title + " / " + candidates);
        return candidates.iterator().next();
    }

    private static final class Example {
        final String parent;
        final String tag;
        final String title;
        final String speech;
        final int nativeEnd;
        final int speechEnd;
        final boolean required;

        Example(String parent, String tag, String title, String speech,
                int nativeEnd, int speechEnd, boolean required) {
            this.parent = parent;
            this.tag = tag;
            this.title = title;
            this.speech = speech;
            this.nativeEnd = nativeEnd;
            this.speechEnd = speechEnd;
            this.required = required;
        }
    }

    private static final class RowSpeech {
        final String nativeName;
        final String uiName;

        RowSpeech(String nativeName, String uiName) {
            this.nativeName = nativeName;
            this.uiName = uiName;
        }
    }

    private RowSpeech checkRow(Locale parent, Locale locale, String title, CharSequence speech) {
        require(speech instanceof Spanned, "locale row has no spanned description: " + title);
        Spanned text = (Spanned) speech;
        LocaleSpan[] spans = text.getSpans(0, text.length(), LocaleSpan.class);
        require(spans.length == 1 || spans.length == 2, "unexpected span count: " + title);
        // Span order returned by Spanned need not be its text order.
        LocaleSpan first = text.getSpanStart(spans[0]) == 0 ? spans[0] : spans[spans.length - 1];
        int nativeEnd = text.getSpanEnd(first);
        require(text.getSpanStart(first) == 0 && nativeEnd > 0 && nativeEnd <= text.length(),
                "native span is missing or out of bounds: " + title);
        require(first.getLocales().size() == 1, "native span must name one locale: " + title);
        require(locale.equals(first.getLocales().get(0)), "wrong native locale for " + title
                + ": expected " + locale.toLanguageTag() + ", got " + first.getLocales().get(0).toLanguageTag());
        boolean country = parent != null;
        boolean needsAlternative = !displayName(locale, locale, country)
                .equalsIgnoreCase(displayName(locale, uiLocale, country));
        require(spans.length == (needsAlternative ? 2 : 1),
                (needsAlternative ? "missing" : "unexpected") + " UI-language alternative: " + title);

        String nativeSpeech = text.subSequence(0, nativeEnd).toString();
        String uiSpeech = "";
        if (spans.length == 1) {
            require(nativeEnd == text.length(), "unspanned text after the native name: " + title);
        } else {
            LocaleSpan second = first == spans[0] ? spans[1] : spans[0];
            int start = text.getSpanStart(second);
            require(start == nativeEnd + 2 && start < text.length() && text.getSpanEnd(second) == text.length(),
                    "UI span is missing, out of order or out of bounds: " + title);
            require(", ".contentEquals(text.subSequence(nativeEnd, start)), "missing name separator: " + title);
            require(second.getLocales().size() == 1 && Locale.US.equals(second.getLocales().get(0)),
                    "UI span must use en-US: " + title);
            uiSpeech = text.subSequence(start, text.length()).toString();
            require(!title.equalsIgnoreCase(uiSpeech), "repeated name: " + title);
        }

        String parentTag = parent == null ? "" : parent.toLanguageTag();
        String tag = locale.toLanguageTag();
        for (Example example : EXAMPLES) {
            if (example.parent.equals(parentTag) && example.tag.equals(tag)) {
                require(example.title.equals(title) && example.speech.contentEquals(text)
                                && example.nativeEnd == nativeEnd
                                && example.speechEnd == (spans.length == 1 ? 0 : text.length()),
                        "unexpected fixed example " + tag + ": " + title + " / " + text);
                checkedExamples.add(example);
                return new RowSpeech(nativeSpeech, uiSpeech);
            }
        }
        require(title.equals(nativeSpeech), "native speech loses visible title information: " + title + " / " + text);
        return new RowSpeech(nativeSpeech, uiSpeech);
    }

    private List<AccessibilityNodeInfo> titles() {
        AccessibilityNodeInfo root = automation.getRootInActiveWindow();
        if (root == null || !WIZARD.contentEquals(root.getPackageName())) {
            return Collections.emptyList();
        }
        return root.findAccessibilityNodeInfosByViewId(TITLE_ID).stream()
                .filter(node -> node.isVisibleToUser() && node.getText() != null && node.getText().length() > 0)
                .collect(Collectors.toList());
    }

    private static List<String> viewport(List<AccessibilityNodeInfo> titles) {
        List<String> positions = new ArrayList<>();
        Rect bounds = new Rect();
        for (AccessibilityNodeInfo title : titles) {
            title.getBoundsInScreen(bounds);
            positions.add(title.getText() + " " + bounds.toShortString());
        }
        return positions;
    }

    private List<AccessibilityNodeInfo> changedFrom(List<String> before) {
        long deadline = SystemClock.uptimeMillis() + CHANGE_MS;
        do {
            List<AccessibilityNodeInfo> titles = titles();
            if (!titles.isEmpty() && !viewport(titles).equals(before)) {
                try {
                    automation.waitForIdle(300, 5000);
                } catch (TimeoutException error) {
                    throw new AssertionError("locale list did not settle", error);
                }
                titles = titles();
                if (!titles.isEmpty() && !viewport(titles).equals(before)) {
                    return titles;
                }
            }
            SystemClock.sleep(100);
        } while (SystemClock.uptimeMillis() < deadline);
        throw new AssertionError("no locale list change from " + before);
    }

    private static AccessibilityNodeInfo ancestor(AccessibilityNodeInfo node, boolean scroll) {
        while (node != null && !(scroll ? node.isScrollable() : node.isClickable())) {
            node = node.getParent();
        }
        return node;
    }

    // A null target checks a complete list. A target opens a verified child list.
    private Set<Locale> scan(Locale parent, Locale target) {
        Set<Locale> seen = new LinkedHashSet<>();
        Set<Locale> rejected = new HashSet<>();
        List<AccessibilityNodeInfo> titles = changedFrom(Collections.emptyList());
        for (int page = 0; page < MAX_PAGES; page++) {
            List<String> before = viewport(titles);
            for (AccessibilityNodeInfo node : titles) {
                String label = node.getText().toString();
                Locale locale = resolveTitle(parent, label);
                AccessibilityNodeInfo row = ancestor(node, false);
                require(row != null, "locale row is not clickable: " + label);
                if (locale.equals(target)) {
                    require(parent == null && children(locale).size() > 1,
                            "refusing to activate terminal locale " + locale.toLanguageTag());
                    require(row.performAction(AccessibilityNodeInfo.ACTION_CLICK), "could not open " + label);
                    changedFrom(before);
                    return seen;
                }
                if (target != null || !seen.add(locale)) {
                    continue;
                }
                String parentTag = parent == null ? "" : parent.toLanguageTag();
                String tag = locale.toLanguageTag();
                if (structureOnly) {
                    System.out.printf("LOCALE STRUCTURE ROW\t%s\t%s\t%s%n", parentTag, tag, label);
                    continue;
                }
                System.out.printf("LOCALE SPEECH OBSERVED\t%s\t%s%n", parentTag, label);
                CharSequence speech = row.getContentDescription();
                try {
                    RowSpeech spoken = checkRow(parent, locale, label, speech);
                    String other = utterances.putIfAbsent(speech.toString(), label);
                    require(other == null || label.equals(other),
                            "different titles have identical speech: " + other + " / " + label);
                    System.out.printf("LOCALE SPEECH ROW\t%s\t%s\t%s\t%s\ten-US\t%s%n",
                            parentTag, tag, label, spoken.nativeName, spoken.uiName);
                } catch (AssertionError error) {
                    rejected.add(locale);
                    System.out.println("LOCALE SPEECH ASSERTION: " + error.getMessage());
                }
            }
            AccessibilityNodeInfo list = ancestor(titles.get(0), true);
            if (list == null || !list.performAction(AccessibilityNodeInfo.ACTION_SCROLL_FORWARD)) {
                require(target == null, "could not find " + target);
                require(rejected.isEmpty(),
                        rejected.size() + " of " + seen.size() + " observed rows failed speech assertions");
                return seen;
            }
            titles = changedFrom(before);
        }
        throw new AssertionError("locale list exceeded " + MAX_PAGES + " pages");
    }

    private void check() {
        Set<Locale> languages = scan(null, null);
        Set<Locale> expectedLanguages = languagesByTitle.values().stream().flatMap(Set::stream)
                .collect(Collectors.toSet());
        require(expectedLanguages.equals(languages), "incomplete language list: expected "
                + expectedLanguages.size() + ", got " + languages.size());
        rewind();
        int regionLists = 0;
        int regionRows = 0;
        for (Locale language : languages) {
            Set<Locale> expected = children(language);
            if (expected.size() <= 1) {
                continue;
            }
            scan(null, language);
            Set<Locale> regions = scan(language, null);
            require(expected.equals(regions), "incomplete regions for " + language.toLanguageTag()
                    + ": expected " + expected + ", got " + regions);
            List<String> before = viewport(titles());
            require(automation.performGlobalAction(AccessibilityService.GLOBAL_ACTION_BACK),
                    "could not return from " + language.toLanguageTag());
            changedFrom(before);
            regionLists++;
            regionRows += regions.size();
        }
        if (!structureOnly) {
            for (Example example : EXAMPLES) {
                require(!example.required || checkedExamples.contains(example),
                        "missing fixed example " + example.tag);
            }
        }
        require(regionLists > 0, "the locale catalog has no expandable languages");
        System.out.printf("LOCALE %s PASS: %d language rows, %d region rows in %d lists%n",
                structureOnly ? "STRUCTURE" : "SPEECH", languages.size(), regionRows, regionLists);
    }

    private void rewind() {
        List<AccessibilityNodeInfo> titles = changedFrom(Collections.emptyList());
        for (int page = 0; page < MAX_PAGES; page++) {
            AccessibilityNodeInfo list = ancestor(titles.get(0), true);
            if (list == null || !list.performAction(AccessibilityNodeInfo.ACTION_SCROLL_BACKWARD)) {
                return;
            }
            titles = changedFrom(viewport(titles));
        }
        throw new AssertionError("could not return to the top of the language list");
    }

    private static void require(boolean condition, String message) {
        if (!condition) {
            throw new AssertionError(message);
        }
    }

    public static void main(String[] args) {
        try {
            require(args.length == 0 || (args.length == 1 && args[0].equals("--structure-only")),
                    "usage: LocaleSpeechProbe [--structure-only]");
            run(args.length == 1);
        } catch (Exception | AssertionError error) {
            // RuntimeInit otherwise reports an uncaught app_process exception
            // to logcat and adb may only receive "Killed".
            error.printStackTrace(System.err);
            System.out.println("LOCALE SPEECH FAIL: " + error.getMessage());
            System.exit(1);
        }
    }

    private static void run(boolean structureOnly) throws Exception {
        System.out.println("LOCALE " + (structureOnly ? "STRUCTURE" : "SPEECH")
                + " START: connecting UiAutomation");
        // AccessibilityInteractionClient needs the main looper even though
        // UiAutomation dispatches its callbacks on the receiver thread.
        Looper.prepareMainLooper();
        HandlerThread receiver = new HandlerThread("locale-speech");
        receiver.start();
        UiAutomation automation = null;
        boolean connected = false;
        try {
            Class<?> connectionType = Class.forName("android.app.IUiAutomationConnection");
            Object connection = Class.forName("android.app.UiAutomationConnection").getConstructor().newInstance();
            automation = UiAutomation.class.getConstructor(Looper.class, connectionType)
                    .newInstance(receiver.getLooper(), connection);
            UiAutomation.class.getMethod("connect").invoke(automation);
            connected = true;
            AccessibilityServiceInfo info = automation.getServiceInfo();
            info.flags |= AccessibilityServiceInfo.FLAG_REPORT_VIEW_IDS;
            automation.setServiceInfo(info);
            System.out.println("LOCALE SPEECH READY: reading the active wizard");
            new LocaleSpeechProbe(automation, Resources.getSystem(), structureOnly).check();
        } finally {
            try {
                if (connected) {
                    UiAutomation.class.getMethod("disconnect").invoke(automation);
                }
            } finally {
                receiver.quitSafely();
            }
        }
    }
}
