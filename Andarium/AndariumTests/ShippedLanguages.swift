// SPDX-License-Identifier: GPL-2.0-or-later

/// The languages the application ships besides English. A language joins here in the commit that adds its
/// catalogs, so that each test that runs in every language runs in it too.
nonisolated enum ShippedLanguages {
    static let translated = [
        "ja", "zh-Hans", "zh-Hant", "es", "ar", "pt-BR", "ru", "tr", "uk", "de", "fr", "vi", "pl", "ko",
    ]
    static let all = ["en"] + translated
}
