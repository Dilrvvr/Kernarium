// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The language a new Android's Setup Wizard starts in: the first of the
/// system's languages in iOS Settings that Android has, as the tag Android
/// itself stores when the person chooses it in the wizard.
///
/// The runtime passes it on the kernel command line
/// (`androidboot.kernarium.language`, `kernarium_runtime_boot.android_language`)
/// and the system image's init fills Android's empty language setting before
/// the framework starts (`android/lineage-24/README.md`, "Language"). Only a
/// guest that has not finished its first start is given one, and the guest
/// takes it only while it is not set up and has no language of its own, so a
/// set-up Android is never changed. The language is the system's, not the
/// per-app language Settings may give Andarium: that one is for Andarium's own
/// screens.
public enum GuestLanguage {
    /// The longest tag the boot request may carry: a three-letter language, a
    /// script and a region (`yue-Hant-HK`) is 11 characters.
    public static let maximumLength = 12

    /// `tag` when it has the form the boot request carries, or nil: a language
    /// of two or three lowercase letters, then optionally a script of four
    /// letters (the first in capitals) and a region of two capital letters or
    /// three digits, joined by hyphens (`en-US`, `zh-Hans-CN`, `es-419`).
    /// Anything else, a space or a quotation mark above all, could not be told
    /// apart from another kernel argument, so the runtime and the guest refuse
    /// it as well (`KernariumGuestLanguage.hpp`).
    public static func bootTag(_ tag: String) -> String? {
        let bytes = Array(tag.utf8)
        guard (2...maximumLength).contains(bytes.count) else { return nil }
        let subtags = bytes.split(separator: UInt8(ascii: "-"), omittingEmptySubsequences: false)
        guard subtags.count <= 3 else { return nil }
        var index = 0
        func take(_ matches: ([UInt8]) -> Bool) -> Bool {
            guard index < subtags.count, matches(Array(subtags[index])) else { return false }
            index += 1
            return true
        }
        let lower: (UInt8) -> Bool = { (UInt8(ascii: "a")...UInt8(ascii: "z")).contains($0) }
        let upper: (UInt8) -> Bool = { (UInt8(ascii: "A")...UInt8(ascii: "Z")).contains($0) }
        let digit: (UInt8) -> Bool = { (UInt8(ascii: "0")...UInt8(ascii: "9")).contains($0) }
        guard take({ (2...3).contains($0.count) && $0.allSatisfy(lower) }) else { return nil }
        _ = take({ $0.count == 4 && upper($0[0]) && $0.dropFirst().allSatisfy(lower) })
        _ = take({ ($0.count == 2 && $0.allSatisfy(upper)) || ($0.count == 3 && $0.allSatisfy(digit)) })
        return index == subtags.count ? tag : nil
    }

    /// The tag the wizard stores for the language iOS names with `languageTag`
    /// (`en`, `zh-Hans-CN`, `ja-JP`, `iw`, `es-419`, ...), or nil when the tag
    /// is not one or Android has no such language: the language, its script and
    /// its region as Android's list has them (`en-US`, `zh-Hant-TW`, `ar-EG`),
    /// and the language alone (`ja`, `he`, `id`) when Android lists it with one
    /// region, as the wizard goes on without asking for one.
    ///
    /// The language and its script come from the tag, the script completed
    /// from what the language usually uses (`zh-HK` is Traditional). The
    /// region is the tag's when Android lists that pair; iOS Settings has a
    /// region of its own that goes with every language (`ja-US`), and the
    /// language's usual region stands in when Android has no such pair.
    /// Spellings the platform has dropped (`iw`, `in`, `tl`, `no`) are
    /// the current ones.
    public static func androidTag(for languageTag: String) -> String? {
        guard let parts = Parts(languageTag), let keys = table.keys(of: parts.language) else { return nil }
        // The script the tag leaves out is the one the language usually uses.
        let script =
            parts.script
            ?? Locale.Language(identifier: parts.identifier).maximalIdentifier.split(separator: "-").dropFirst().first
            .flatMap { $0.count == 4 ? String($0) : nil }
        let key =
            script.map { "\(parts.language)-\($0)" }.flatMap { keys.contains($0) ? $0 : nil }
            ?? (keys.contains(parts.language) ? parts.language : keys[0])
        guard let regions = table.regions[key] else { return nil }
        // The wizard stores the language alone where Android lists one region for it.
        if regions.count == 1 { return key }
        // Latin America's Spanish is Android's es-US, the one it has for it.
        let region = parts.language == "es" && parts.region == "419" ? "US" : parts.region
        return "\(key)-\(region.flatMap { regions.contains($0) ? $0 : nil } ?? regions[0])"
    }

    /// The first tag of `languageTags`, the person's languages in order of
    /// preference, that Android has a language for. The ones it lacks are
    /// skipped, and nil means none was found: the guest then starts in
    /// Android's own default.
    public static func firstAndroidTag(in languageTags: [String]) -> String? {
        for tag in languageTags {
            if let found = androidTag(for: tag) { return found }
        }
        return nil
    }

    /// The languages in iOS Settings, in order of preference: the system's
    /// list, `AppleLanguages` of the domain every application shares. An
    /// installed app cannot read that domain as a dictionary
    /// (`persistentDomain(forName:)` is empty there), and `Locale.preferredLanguages`
    /// starts with the language the person gave Andarium alone in Settings,
    /// which says nothing about the guest. Reading the key for any
    /// application gives the system's list in both cases. A phone that gives
    /// no list gets the preferred languages.
    public static func systemLanguages(
        system: @autoclosure () -> Any? = CFPreferencesCopyAppValue(
            "AppleLanguages" as CFString, kCFPreferencesAnyApplication),
        preferred: @autoclosure () -> [String] = Locale.preferredLanguages
    ) -> [String] {
        if let list = system() as? [String], !list.isEmpty { return list }
        return preferred()
    }

    /// The tag to put in the boot request of a start, or nil when the start
    /// carries none. Only a normal start of a guest whose first Android boot
    /// has not been seen to complete does: its first start, or the retry of
    /// one that ended before Android was up (`InstanceFiles.firstBootPending`,
    /// the start's kind then being `.normal`). An update, a restart, a
    /// recovery start and a safe start leave the guest's language to the
    /// guest, and so does every start after the first boot completed. The
    /// system's languages are read only for a start that carries one.
    public static func forStart(
        kind: BootKind, mode: StartMode, firstBootPending: Bool, safeBoot: Bool,
        systemLanguages: @autoclosure () -> [String] = GuestLanguage.systemLanguages()
    ) -> String? {
        guard firstBootPending, mode == .normal, !safeBoot, kind == .firstStart || kind == .normal else { return nil }
        return firstAndroidTag(in: systemLanguages()).flatMap(bootTag)
    }

    /// A language tag taken apart: the language, its script and its region in
    /// the spelling Android uses, and the tag as Foundation reads it.
    private struct Parts {
        var language: String
        var script: String?
        var region: String?

        var identifier: String {
            [language, script, region].compactMap { $0 }.joined(separator: "-")
        }

        /// Nil when `tag` is not a language tag. Keywords (`@calendar=...`),
        /// extensions (`-u-nu-latn`, `-x-private`) and variants are accepted
        /// and dropped: they do not choose a language.
        init?(_ tag: String) {
            let bytes = Array(tag.utf8)
            guard (2...64).contains(bytes.count) else { return nil }
            let withoutKeywords = bytes.prefix { $0 != UInt8(ascii: "@") }
            let subtags = withoutKeywords.split(
                omittingEmptySubsequences: false,
                whereSeparator: { $0 == UInt8(ascii: "-") || $0 == UInt8(ascii: "_") })
            let letter: (UInt8) -> Bool = { ($0 | 0x20 >= UInt8(ascii: "a")) && ($0 | 0x20 <= UInt8(ascii: "z")) }
            let digit: (UInt8) -> Bool = { (UInt8(ascii: "0")...UInt8(ascii: "9")).contains($0) }
            guard subtags.allSatisfy({ (1...8).contains($0.count) && $0.allSatisfy { letter($0) || digit($0) } }),
                let first = subtags.first, (2...3).contains(first.count), first.allSatisfy(letter)
            else { return nil }
            func text(_ subtag: ArraySlice<UInt8>) -> String { String(decoding: subtag, as: UTF8.self) }
            let legacy = ["iw": "he", "in": "id", "ji": "yi", "jw": "jv", "mo": "ro", "tl": "fil", "no": "nb"]
            let spelled = text(first).lowercased()
            language = legacy[spelled] ?? spelled
            var rest = subtags.dropFirst()
            if let next = rest.first, next.count == 4, next.allSatisfy(letter) {
                script = text(next).prefix(1).uppercased() + text(next).dropFirst().lowercased()
                rest = rest.dropFirst()
            }
            if let next = rest.first,
                (next.count == 2 && next.allSatisfy(letter)) || (next.count == 3 && next.allSatisfy(digit))
            {
                region = text(next).uppercased()
                rest = rest.dropFirst()
            }
            // What follows is a variant or an extension: it does not choose the language.
        }
    }

    /// Android 17's language list: each language, with its script where it
    /// lists more than one, and the regions it lists, the usual one first.
    /// These are the `supported_locales` of the platform's resources, in the
    /// spellings `Locale.toLanguageTag()` gives; the entries with a numbering
    /// system and the pseudo-locales are left out.
    private static let table = Table(
        """
        af:ZA NA
        agq:CM
        ak:GH
        am:ET
        ar:EG AE BH DJ DZ EH ER IL IQ JO KM KW LB LY MA MR OM PS QA SA SD SO SS SY TD TN YE
        as:IN
        asa:TZ
        ast:ES
        az-Cyrl:AZ
        az-Latn:AZ
        bas:CM
        be:BY
        bem:ZM
        bez:TZ
        bg:BG
        bgc:IN
        bho:IN
        blo:BJ
        bm:ML
        bn:BD IN
        bo:CN IN
        br:FR
        brx:IN
        bs-Cyrl:BA
        bs-Latn:BA
        ca:ES AD FR IT
        ce:RU
        ceb:PH
        cgg:UG
        chr:US
        ckb:IQ IR
        cs:CZ
        csw:CA
        cv:RU
        cy:GB
        da:DK GL
        dav:KE
        de:DE AT BE CH IT LI LU
        dje:NE
        doi:IN
        dsb:DE
        dua:CM
        dyo:SN
        dz:BT
        ebu:KE
        ee:GH TG
        el:GR CY
        en:US AE AG AI AS AT AU BB BD BE BI BM BS BW BZ CA CC CH CK CM CO CX CY CZ DE DG DK DM EE ER ES FI \
        FJ FK FM FR GB GD GE GG GH GI GM GS GU GY HK HU ID IE IL IM IN IO IT JE JM JP KE KI KN KY LC LK LR \
        LS LT LV MA MG MH MO MP MS MT MU MV MW MX MY NA NF NG NL NO NR NU NZ PG PH PK PL PN PR PT PW RO RW \
        SA SB SC SD SE SG SH SI SK SL SS SX SZ TC TK TO TT TV TW TZ UA UG UM VC VG VI VU WS ZA ZM ZW
        eo:001
        es:ES AR BO BR BZ CL CO CR CU DO EA EC GQ GT HN IC MX NI PA PE PH PR PY SV US UY VE
        et:EE
        eu:ES
        ewo:CM
        fa:IR AF
        ff-Adlm:GN BF CM GH GM GW LR MR NE NG SL SN
        ff-Latn:SN BF CM GH GM GN GW LR MR NE NG SL
        fi:FI
        fil:PH
        fo:FO DK
        fr:FR BE BF BI BJ BL CA CD CF CG CH CI CM DJ DZ GA GF GN GP GQ HT KM LU MA MC MF MG ML MQ MR MU NC \
        NE PF PM RE RW SC SN SY TD TG TN VU WF YT
        fur:IT
        fy:NL
        ga:IE GB
        gaa:GH
        gd:GB
        gl:ES
        gsw:CH FR LI
        gu:IN
        guz:KE
        gv:IM
        ha:NG GH NE
        haw:US
        he:IL
        hi:IN
        hi-Latn:IN
        hr:HR BA
        hsb:DE
        hu:HU
        hy:AM
        ia:001
        id:ID
        ie:EE
        ig:NG
        ii:CN
        is:IS
        it:IT CH SM VA
        ja:JP
        jgo:CM
        jmc:TZ
        jv:ID
        ka:GE
        kab:DZ
        kam:KE
        kde:TZ
        kea:CV
        kgp:BR
        khq:ML
        ki:KE
        kk:KZ
        kkj:CM
        kl:GL
        kln:KE
        km:KH
        kn:IN
        ko:KR CN KP
        kok-Deva:IN
        kok-Latn:IN
        ks-Arab:IN
        ks-Deva:IN
        ksb:TZ
        ksf:CM
        ksh:DE
        ku-Latn:TR IQ SY
        kw:GB
        kxv-Deva:IN
        kxv-Latn:IN
        kxv-Orya:IN
        kxv-Telu:IN
        ky:KG
        lag:TZ
        lb:LU
        lg:UG
        lij:IT
        lkt:US
        lmo:IT
        ln:CD AO CF CG
        lo:LA
        lt:LT
        lu:CD
        luo:KE
        luy:KE
        lv:LV
        mai:IN
        mas:KE TZ
        mer:KE
        mfe:MU
        mg:MG
        mgh:MZ
        mgo:CM
        mi:NZ
        mk:MK
        ml:IN
        mn:MN
        mni:IN
        mr:IN
        ms:MY BN ID SG
        mt:MT
        my:MM
        mzn:IR
        naq:NA
        nb:NO SJ
        nd:ZW
        nds:DE NL
        ne:NP IN
        nl:NL AW BE BQ CW SR SX
        nn:NO
        nnh:CM
        nqo:GN
        nso:ZA
        nus:SS
        nyn:UG
        oc:FR ES
        om:ET KE
        or:IN
        os:GE RU
        pa-Arab:PK
        pa-Guru:IN
        pcm:NG
        pl:PL
        prg:PL
        ps:AF PK
        pt:BR AO CH CV GQ GW LU MO MZ PT ST TL
        qu:PE BO EC
        raj:IN
        rm:CH
        rn:BI
        ro:RO MD
        rof:TZ
        ru:RU BY EE KG KZ LT LV MD PL UA
        rw:RW
        rwk:TZ
        sa:IN
        sah:RU
        saq:KE
        sat:IN
        sbp:TZ
        sc:IT
        sd-Arab:PK
        sd-Deva:IN
        se:NO FI SE
        seh:MZ
        ses:ML
        sg:CF
        si:LK
        sk:SK
        sl:SI
        smn:FI
        sn:ZW
        so:SO DJ ET KE
        sq:AL MK XK
        sr-Cyrl:RS BA ME XK
        sr-Latn:RS BA ME XK
        st:ZA LS
        su:ID
        sv:SE AX FI
        sw:TZ CD KE UG
        syr:IQ SY
        szl:PL
        ta:IN LK MY SG
        te:IN
        teo:UG KE
        tg:TJ
        th:TH
        ti:ET ER
        tk:TM
        tn:ZA BW
        to:TO
        tr:TR CY
        tt:RU
        twq:NE
        tzm:MA
        ug:CN
        uk:UA
        ur:PK IN
        uz-Arab:AF
        uz-Cyrl:UZ
        uz-Latn:UZ
        vec:IT
        vi:VN
        vmw:MZ
        vun:TZ
        wae:CH
        wo:SN
        xh:ZA
        xnr:IN
        xog:UG
        yav:CM
        yo:NG BJ
        yrl:BR CO VE
        yue-Hans:CN
        yue-Hant:HK CN MO
        za:CN
        zgh:MA
        zh-Hans:CN HK MO MY SG
        zh-Hant:TW HK MO MY
        zu:ZA
        """
    )

    private struct Table {
        /// The keys of each language: the language itself, or one per script.
        private let keysByLanguage: [String: [String]]
        let regions: [String: [String]]

        func keys(of language: String) -> [String]? { keysByLanguage[language] }

        init(_ text: String) {
            var keys: [String: [String]] = [:]
            var regions: [String: [String]] = [:]
            for line in text.split(separator: "\n") {
                let columns = line.split(separator: ":")
                let key = String(columns[0])
                let language = String(key.prefix { $0 != "-" })
                keys[language, default: []].append(key)
                regions[key] = columns[1].split(separator: " ").map(String.init)
            }
            keysByLanguage = keys
            self.regions = regions
        }
    }
}
