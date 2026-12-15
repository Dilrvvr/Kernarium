// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Android's screen reader in the guest: TalkBack, which the system image
/// carries, or another screen reader the person installed. Andarium turns one
/// on and off over adb the way Android's own Accessibility page does: the
/// service joins or leaves the secure setting `enabled_accessibility_services`,
/// and `accessibility_enabled` follows whether any service is left. Every
/// command addresses the foreground user, whom it names (`--user`), and a change
/// reads the service list, edits it and reads it back in one shell command, so
/// a service Android turned on since the host last looked stays on. A guest
/// whose system has no TalkBack offers no switch.
public enum ScreenReader {
    /// The TalkBack builds Andarium recognises, by their service: the
    /// open-source build the system image carries, then Google's own.
    public static let services = [
        "com.android.talkback/com.google.android.marvin.talkback.TalkBackService",
        "com.google.android.marvin.talkback/com.google.android.marvin.talkback.TalkBackService",
    ]

    /// The most a report holds, in bytes: a complete one is a few hundred. A
    /// longer reply is not a report.
    static let maximumReportBytes = 32 * 1024
    /// The most services a list holds, and the longest list and component, as
    /// the report accepts them and the change command accepts a live list.
    static let maximumServices = 64
    static let maximumListLength = 8192
    static let maximumComponentLength = 256

    /// The first words of every command: the foreground user's number, which
    /// the rest names. The command ends here when Android names none, or its
    /// lookup failed (whatever it printed): the user is only digits, at most
    /// nine.
    private static let user = #"user=$(am get-current-user) || exit 1; case "$user" in ''|*[!0-9]*|??????????*) exit 1;; esac"#

    /// What a read and a change end with: the output `parse` reads, which is
    /// these records and no others, in this order: the status of each of the
    /// four commands, the packages `pm list packages` printed (it filters by
    /// substring, one `package:<name>` line each), the values of the settings,
    /// whether Android has finished booting and the terminator. A failing
    /// command is a status, not an empty answer; the terminator says the report
    /// was printed to its end.
    ///
    /// Once Android has booted and a service other than TalkBack is turned on,
    /// the settings are read, then read again a second later, and the later
    /// reading counts: `touch_exploration_enabled` follows a reader's binding,
    /// which a reader that restarts as Android unlocks holds off by up to a
    /// second, and before the boot ends the settings are the last run's. A list
    /// of TalkBack alone or of nothing is read once: TalkBack's own state does
    /// not wait for a binding.
    private static let report = report(settling: false)

    /// The report; where `settling` (a change that turned on a service other
    /// than TalkBack) the reading is repeated, a second apart and at most five
    /// times, until a service explores by touch: a reader that is to start
    /// speaking takes longer than a second to bind where Android is busy.
    private static func report(settling: Bool) -> String {
        let again = settling
            ? #"if [ "$boot" = 1 ]; then w=0; sleep 1; sample; while [ "$touch" != 1 ] && [ $w -lt 4 ]; do w=$((w+1)); sleep 1; sample; done; fi"#
            : #"if [ "$boot" = 1 ]; then sleep 1; sample; fi"#
        return [
            "packages=$(pm list packages --user $user talkback); pm=$?",
            #"boot=$(getprop sys.boot_completed); case "$boot" in 1) ;; *) boot=0;; esac"#,
            "sample() { "
                + "services=$(settings --user $user get secure enabled_accessibility_services); sg=$?; "
                + "enabled=$(settings --user $user get secure accessibility_enabled); ag=$?; "
                + "touch=$(settings --user $user get secure touch_exploration_enabled); tg=$?; }",
            "sample",
            #"case "$services" in ''|null|"# + services.joined(separator: "|") + #") ;; *) "# + again + ";; esac",
            "setup=$(settings --user $user get secure user_setup_complete); ug=$?",
            #"echo "pm=$pm"; echo "sg=$sg"; echo "ag=$ag"; echo "tg=$tg"; echo "ug=$ug""#,
            #"if [ -n "$packages" ]; then printf '%s\n' "$packages"; fi"#,
            #"echo "services=$services"; echo "accessibility=$enabled"; echo "touch=$touch""#,
            #"echo "setup=$setup"; echo "boot=$boot"; echo "end=1""#,
        ].joined(separator: "; ")
    }

    /// What to run in the guest's shell to read the state; `parse` reads its
    /// output.
    public static let stateCommand = "\(user); \(report)"

    /// The state from the output of `stateCommand` or `changeCommand`; nil when
    /// the output is not exactly the report they print: a status that is not
    /// zero, a record missing, repeated, out of its place or unknown, a name
    /// that is not a package or a component, a character that is not printable
    /// ASCII, too much, or no terminator. Such a reply is not an answer, and
    /// is never read as on, off or no screen reader. A report whose setting is
    /// empty or `null` is an answer: no service is on.
    public static func parse(_ output: String) -> ScreenReaderState? {
        guard output.utf8.count <= maximumReportBytes,
              output.utf8.allSatisfy({ $0 == 0x0A || (0x20...0x7E).contains($0) }),
              output.hasSuffix("\n") else { return nil }
        var lines = output.split(separator: "\n", omittingEmptySubsequences: false).dropLast()[...]
        func next() -> Substring? { lines.popFirst() }
        func status(_ name: String) -> Bool {
            guard let line = next(), line.hasPrefix(name + "="), line.dropFirst(name.count + 1) == "0" else { return false }
            return true
        }
        guard status("pm"), status("sg"), status("ag"), status("tg"), status("ug") else { return nil }
        var packages = Set<String>()
        var count = 0
        while let line = lines.first, line.hasPrefix("package:") {
            let name = line.dropFirst("package:".count)
            count += 1
            guard count <= maximumServices, isPackage(name) else { return nil }
            packages.insert(String(name))
            lines.removeFirst()
        }
        guard let servicesLine = next(), servicesLine.hasPrefix("services="),
              let enabled = serviceList(String(servicesLine.dropFirst("services=".count))) else { return nil }
        guard let setting = flag(next(), "accessibility"), let touch = flag(next(), "touch"),
              let setup = flag(next(), "setup"), let boot = flag(next(), "boot"),
              next() == "end=1", lines.isEmpty else { return nil }
        let installed = services.first { packages.contains(package(of: $0)) }
        return ScreenReaderState(
            installedService: installed, enabledServices: enabled, accessibilitySetting: setting,
            touchExploration: touch, bootCompleted: boot, setupComplete: setup)
    }

    /// The flag a record holds: `1` is on, `0` and `null` (never written) are
    /// off; nil for any other value, or for another record.
    private static func flag(_ line: Substring?, _ name: String) -> Bool? {
        guard let line, line.hasPrefix(name + "=") else { return nil }
        switch line.dropFirst(name.count + 1) {
        case "1": return true
        case "0", "null": return false
        default: return nil
        }
    }

    /// The state from a finished `stateCommand` or `changeCommand`: nil when
    /// the shell, or a command in it, failed, or its output is not valid UTF-8.
    public static func parse(_ result: ShellResult) -> ScreenReaderState? {
        guard result.exitCode == 0, let text = String(data: result.stdout, encoding: .utf8) else { return nil }
        return parse(text)
    }

    /// The services in the setting's value: `null` or nothing when it was never
    /// written, else colon-separated components, none empty, each a package and
    /// a class (`isComponent`), at most `maximumServices` within
    /// `maximumListLength`. nil for any other value.
    public static func serviceList(_ value: String) -> [String]? {
        guard value.utf8.count <= maximumListLength else { return nil }
        if value == "null" || value.isEmpty { return [] }
        let components = value.split(separator: ":", omittingEmptySubsequences: false)
        guard components.count <= maximumServices, components.allSatisfy(isComponent) else { return nil }
        return components.map(String.init)
    }

    /// `package/class`: a package name's characters, one slash, then a class
    /// name's (a nested class has `$`).
    static func isComponent(_ value: Substring) -> Bool {
        guard value.utf8.count <= maximumComponentLength else { return false }
        let parts = value.split(separator: "/", omittingEmptySubsequences: false)
        guard parts.count == 2, isPackage(parts[0]), !parts[1].isEmpty else { return false }
        return parts[1].utf8.allSatisfy { $0 == 0x24 || isNameByte($0) }
    }

    static func isPackage(_ value: Substring) -> Bool {
        !value.isEmpty && value.utf8.count <= maximumComponentLength && value.utf8.allSatisfy(isNameByte)
    }

    private static func isNameByte(_ byte: UInt8) -> Bool {
        (0x30...0x39).contains(byte) || (0x41...0x5A).contains(byte) || (0x61...0x7A).contains(byte)
            || byte == 0x5F || byte == 0x2E
    }

    /// The exit status of a change that did not turn on a service because its
    /// package is not installed (`ScreenReaderRefusal.notInstalled`). The
    /// command refuses before it writes anything.
    public static let notInstalledStatus = 3

    /// The command that turns screen reader `services` on or off: the
    /// components of one reader, or TalkBack's own. It reads the setting
    /// itself and refuses, before it writes anything, a list that is not one
    /// (`serviceList`'s rules, checked in the shell, which splits it without
    /// pathname expansion), takes every known TalkBack and each of `services`
    /// out of it, adds `services` at the end when turning on, writes the list
    /// back and `accessibility_enabled` 1 (or deletes the setting and writes 0
    /// when none is left), and ends with the report of `stateCommand`. Turning
    /// off takes out TalkBack and `services` and no other service: `services`
    /// is the other screen reader in use, or TalkBack's own. Turning on a
    /// service other than TalkBack's first lists the packages of its name and
    /// ends with `notInstalledStatus` where the listing, which succeeded, has no
    /// line for the package: Android would keep a component of no package in the
    /// list, out of its own page's reach. A listing that fails fails the
    /// change, and nothing is said of the package. A change that turns on such
    /// a service ends with the report repeated until the service is bound
    /// (`report(settling:)`). It fails when the lookup of the user, the read,
    /// any write or the delete does.
    public static func changeCommand(turningOn on: Bool, services named: [String]) -> String {
        let known = (services + named.filter { !services.contains($0) }).map(shellQuoted).joined(separator: "|")
        let others = named.filter { !services.contains($0) }
        var packages: [String] = []
        for service in others where !packages.contains(package(of: service)) { packages.append(package(of: service)) }
        let installed = on
            ? packages.map {
                "out=$(pm list packages --user $user \(shellQuoted($0))) || exit 1; "
                    + "printf '%s\\n' \"$out\" | grep -qFx \(shellQuoted("package:" + $0)) || exit \(notInstalledStatus); "
            }.joined()
            : ""
        let adding = on ? installed + named.map { ##"list="${list:+$list:}""## + shellQuoted($0) + "; " }.joined() : ""
        let validate = #"case "$s" in */*/*|/*|*/|*[!A-Za-z0-9_./\$]*) exit 1;; */*) ;; *) exit 1;; esac"#
        return [
            user,
            "old=$(settings --user $user get secure enabled_accessibility_services) || exit 1",
            #"case "$old" in null) old=;; esac"#,
            "[ ${#old} -le \(maximumListLength) ] || exit 1",
            #"case "$old" in :*|*:|*::*) exit 1;; esac"#,
            "list=; n=0; ifs=$IFS; set -f; IFS=:",
            "for s in $old; do n=$((n+1)); [ $n -le \(maximumServices) ] || exit 1; \(validate); "
                + #"case "$s" in \#(known)) ;; *) list="${list:+$list:}$s";; esac; done"#,
            "IFS=$ifs; set +f",
            adding
                + #"if [ -n "$list" ]; then "#
                + "settings --user $user put secure enabled_accessibility_services \"$list\" && "
                + "settings --user $user put secure accessibility_enabled 1 || exit 1; else "
                + "settings --user $user delete secure enabled_accessibility_services >/dev/null && "
                + "settings --user $user put secure accessibility_enabled 0 || exit 1; fi",
            report(settling: on && !others.isEmpty),
        ].joined(separator: "; ")
    }

    /// Opens Android's Accessibility page, where TalkBack's own settings and
    /// the other services are.
    public static let settingsCommand =
        "\(user); am start --user $user -a android.settings.ACCESSIBILITY_SETTINGS >/dev/null"

    /// The state a change leaves in a mock guest, which has no shell: the
    /// change command's edit of the list, and a reader bound while `services`
    /// are on.
    public static func state(afterTurningOn on: Bool, services named: [String]? = nil, _ state: ScreenReaderState) -> ScreenReaderState {
        let named = named ?? state.installedService.map { [$0] } ?? []
        var enabled = state.enabledServices.filter { !services.contains($0) && !named.contains($0) }
        if on { enabled += named }
        var after = state
        after.enabledServices = enabled
        after.accessibilitySetting = nil
        after.touchExploration = on && !enabled.isEmpty
        return after
    }

    /// What a guest's error text becomes where a person reads or hears it: no
    /// control or format character (a line break is a space), runs of spaces
    /// made one, and at most `maximumFailureText` characters; nil when nothing
    /// printable is left.
    public static func failureText(_ stderr: Data) -> String? {
        let bytes = stderr.prefix(4096)
        var text = ""
        var lastWasSpace = true
        for scalar in String(decoding: bytes, as: UTF8.self).unicodeScalars {
            let category = scalar.properties.generalCategory
            if scalar.properties.isWhitespace || category == .lineSeparator || category == .paragraphSeparator {
                if !lastWasSpace { text.append(" ") }
                lastWasSpace = true
            } else if category == .control || category == .format || category == .surrogate
                || category == .privateUse || category == .unassigned || scalar == "\u{FFFD}" {
                continue
            } else {
                text.unicodeScalars.append(scalar)
                lastWasSpace = false
            }
        }
        text = text.trimmingCharacters(in: .whitespaces)
        guard !text.isEmpty else { return nil }
        return text.count > maximumFailureText ? String(text.prefix(maximumFailureText)) + "\u{2026}" : text
    }

    static let maximumFailureText = 160

    static func package(of service: String) -> String {
        String(service.prefix { $0 != "/" })
    }

    static func shellQuoted(_ value: String) -> String {
        "'" + value.replacingOccurrences(of: "'", with: "'\\''") + "'"
    }
}

/// Why a change turned nothing on, where the guest said exactly.
public enum ScreenReaderRefusal: Error, Equatable, Sendable {
    /// The package of a service to turn on is not installed
    /// (`ScreenReader.notInstalledStatus`).
    case notInstalled
}

/// Android's screen reader in the guest as Android last reported it.
public struct ScreenReaderState: Equatable, Sendable {
    /// The service of the TalkBack the guest has, from `ScreenReader.services`;
    /// nil when it has none.
    public var installedService: String?
    /// Every accessibility service the guest has turned on, in its order.
    public var enabledServices: [String]
    /// The guest's `accessibility_enabled` as read; nil where it was not read
    /// (a mock guest), which follows the list as a change leaves it.
    public var accessibilitySetting: Bool?
    /// The guest's `touch_exploration_enabled`: on while a service that has
    /// asked to explore by touch is bound, as a screen reader's is and an
    /// accessibility menu's is not. False where it was not read (a mock guest).
    public var touchExploration: Bool
    /// Android had finished booting when this was read. Before that the
    /// settings are the last run's, and what they say of a service being bound
    /// is no answer.
    public var bootCompleted: Bool
    /// The guest's setup wizard has ended (`user_setup_complete` is on); false
    /// while it runs.
    public var setupComplete: Bool

    public init(
        installedService: String?, enabledServices: [String], accessibilitySetting: Bool? = nil,
        touchExploration: Bool = false, bootCompleted: Bool = true, setupComplete: Bool = true
    ) {
        self.installedService = installedService
        self.enabledServices = enabledServices
        self.accessibilitySetting = accessibilitySetting
        self.touchExploration = touchExploration
        self.bootCompleted = bootCompleted
        self.setupComplete = setupComplete
    }

    /// `accessibility_enabled` is on: the guest binds its services.
    var accessibilityIsEnabled: Bool { accessibilitySetting ?? !enabledServices.isEmpty }

    /// `accessibility_enabled` agrees with the list: on exactly while a service
    /// is in it, as the change command leaves both. A write that failed half
    /// way leaves them apart.
    public var isConsistent: Bool { accessibilityIsEnabled == !enabledServices.isEmpty }

    /// TalkBack is installed, in the list and accessibility is enabled. A list
    /// that names it while accessibility is off is not "on".
    public var talkBackIsOn: Bool {
        guard let installedService else { return false }
        return accessibilityIsEnabled && enabledServices.contains(installedService)
    }

    /// The services turned on that are not TalkBack: another screen reader, or
    /// a service that is not one. Components are matched whole: a class name
    /// alone does not say whose a service is.
    public var otherServices: [String] { enabledServices.filter { !ScreenReader.services.contains($0) } }

    /// Another screen reader than TalkBack is on: a service other than
    /// TalkBack is turned on and bound with a request to explore by touch.
    /// Before Android has booted nothing is said of it.
    public var otherReaderIsOn: Bool {
        bootCompleted && accessibilityIsEnabled && touchExploration && !otherServices.isEmpty
    }

    /// A screen reader is on, TalkBack or another: what the person's Android
    /// runs, and the one answer to "is Android's screen reader on" the display,
    /// the card, the switch and the side keys give.
    public var isOn: Bool { talkBackIsOn || otherReaderIsOn }

    /// The services turned on and bound without a request to explore by touch,
    /// with no TalkBack to account for the request: none of them is a reader.
    var isBoundWithoutReader: Bool {
        bootCompleted && accessibilityIsEnabled && !touchExploration && !otherServices.isEmpty
    }

    /// The other screen reader in use, as its components (one package's): the
    /// ones `recorded` names while they are turned on; else, while a reader is
    /// on and no TalkBack runs beside it, the services not among `notReaders`
    /// where they are all of one package, or, where every other service was
    /// seen not to explore by touch and they are all of one package, those
    /// (a service that was seen not to explore by touch and now does is the
    /// reader). Empty where it cannot be told: none is on,
    /// TalkBack is the one, or services of several packages could be the
    /// reader and none is the recorded one.
    public func readerInUse(recorded: [String], notReaders: [String] = []) -> [String] {
        let others = otherServices
        let remembered = others.filter(recorded.contains)
        if !remembered.isEmpty { return remembered }
        guard otherReaderIsOn, !talkBackIsOn else { return [] }
        let unknown = others.filter { !notReaders.contains($0) }
        let candidates = unknown.isEmpty && Set(others.map(ScreenReader.package(of:))).count == 1 ? others : unknown
        return Set(candidates.map(ScreenReader.package(of:))).count == 1 ? candidates : []
    }

    /// A screen reader is on and the switch cannot say which service to take
    /// out: no TalkBack, and several services on that could be the reader.
    public func readerIsUnknown(recorded: [String], notReaders: [String] = []) -> Bool {
        isOn && !talkBackIsOn && readerInUse(recorded: recorded, notReaders: notReaders).isEmpty
    }

    public var isInstalled: Bool { installedService != nil }
}
