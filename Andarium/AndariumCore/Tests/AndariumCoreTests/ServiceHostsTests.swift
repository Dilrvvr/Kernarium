// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

// MARK: Fixtures

/// What `ServiceHosts.command` printed on a guest of this project's own Lineage
/// image, verbatim: 35 process records, none of them with a foreground
/// service, and the importance section, printed twice.
private let guestDump = #"""
  *APP* UID 10045 ProcessRecord{432d45d 1640:com.android.providers.calendar/u0a45}
    currentHostingComponentTypes=0x0 historicalHostingComponentTypes=0x220
  *APP* UID 10114 ProcessRecord{3ddd62d 1812:.adservices/u0a114}
    currentHostingComponentTypes=0x0 historicalHostingComponentTypes=0x20
  *APP* UID 10092 ProcessRecord{5b74d91 1688:com.stevesoltys.seedvault/u0a92}
    currentHostingComponentTypes=0x0 historicalHostingComponentTypes=0x200
  *APP* UID 10048 ProcessRecord{9a77644 1348:com.android.documentsui/u0a48}
    currentHostingComponentTypes=0x0 historicalHostingComponentTypes=0x20
  *APP* UID 10050 ProcessRecord{46e8d04 1498:com.android.externalstorage/u0a50}
    currentHostingComponentTypes=0x0 historicalHostingComponentTypes=0x60
  *APP* UID 10086 ProcessRecord{e3c9252 1871:com.android.messaging/u0a86}
    currentHostingComponentTypes=0x0 historicalHostingComponentTypes=0x220
  *APP* UID 10117 ProcessRecord{9c94a70 1830:com.android.federatedcompute.services/u0a117}
    currentHostingComponentTypes=0x0 historicalHostingComponentTypes=0x20
  *PERS* UID 1000 ProcessRecord{f2eee90 585:system/1000}
    currentHostingComponentTypes=0x243 historicalHostingComponentTypes=0x263
  *APP* UID 10090 ProcessRecord{217e6cb 1073:com.android.launcher3/u0a90}
    currentHostingComponentTypes=0x200 historicalHostingComponentTypes=0x220
  *APP* UID 10093 ProcessRecord{29bc54 1294:org.protonaosp.deviceconfig/u0a93}
    currentHostingComponentTypes=0x0 historicalHostingComponentTypes=0x20
  *APP* UID 10094 ProcessRecord{742e458 1714:com.android.statementservice/u0a94}
    currentHostingComponentTypes=0x0 historicalHostingComponentTypes=0x220
  *APP* UID 10100 ProcessRecord{687e46d 2010:org.calyxos.backup.contacts/u0a100}
    currentHostingComponentTypes=0x0 historicalHostingComponentTypes=0x20
  *APP* UID 10071 ProcessRecord{8979b82 1334:com.android.printspooler/u0a71}
    currentHostingComponentTypes=0x0 historicalHostingComponentTypes=0x200
  *APP* UID 10104 ProcessRecord{9e38fa 1458:com.android.photopicker/u0a104}
    currentHostingComponentTypes=0x0 historicalHostingComponentTypes=0x20
  *PERS* UID 1073 ProcessRecord{2019190 916:com.android.networkstack.process/1073}
    currentHostingComponentTypes=0x202 historicalHostingComponentTypes=0x222
  *APP* UID 10113 ProcessRecord{9dd3339 1977:com.android.rkpdapp/u0a113}
    currentHostingComponentTypes=0x0 historicalHostingComponentTypes=0x220
  *APP* UID 1000 ProcessRecord{b99b460 1432:com.android.keychain/1000}
    currentHostingComponentTypes=0x0 historicalHostingComponentTypes=0x200
  *APP* UID 10114 ProcessRecord{b27271 1797:android.ext.services/u0a114}
    currentHostingComponentTypes=0x200 historicalHostingComponentTypes=0x220
  *APP* UID 1000 ProcessRecord{2f518ab 1654:com.android.localtransport/1000}
    currentHostingComponentTypes=0x0 historicalHostingComponentTypes=0x200
  *APP* UID 10055 ProcessRecord{80bee0f 1965:com.android.packageinstaller/u0a55}
    currentHostingComponentTypes=0x0 historicalHostingComponentTypes=0x20
  *APP* UID 10080 ProcessRecord{2a148ed 1156:com.android.inputmethod.latin/u0a80}
    currentHostingComponentTypes=0x200 historicalHostingComponentTypes=0x220
  *APP* UID 10077 ProcessRecord{444b14b 1773:org.lineageos.etar/u0a77}
    currentHostingComponentTypes=0x0 historicalHostingComponentTypes=0x20
  *APP* UID 10054 ProcessRecord{992caba 1537:com.android.managedprovisioning/u0a54}
    currentHostingComponentTypes=0x0 historicalHostingComponentTypes=0x20
  *APP* UID 10101 ProcessRecord{63854d7 1276:org.lineageos.settingsconfig/u0a101}
    currentHostingComponentTypes=0x0 historicalHostingComponentTypes=0x20
  *APP* UID 1000 ProcessRecord{4240da 982:com.android.settings/1000}
    currentHostingComponentTypes=0x0 historicalHostingComponentTypes=0x220
  *APP* UID 1000 ProcessRecord{d47fab7 1752:org.lineageos.lineageparts/1000}
    currentHostingComponentTypes=0x0 historicalHostingComponentTypes=0x20
  *APP* UID 10089 ProcessRecord{f2e70b3 1201:android.kernarium.edges/u0a89}
    currentHostingComponentTypes=0x0 historicalHostingComponentTypes=0x20
  *APP* UID 1001 ProcessRecord{c1eea1c 1938:com.android.phone/1001}
    currentHostingComponentTypes=0x0 historicalHostingComponentTypes=0x40
  *APP* UID 2000 ProcessRecord{852ef92 1994:com.android.shell/2000}
    currentHostingComponentTypes=0x0 historicalHostingComponentTypes=0x20
  *APP* UID 10103 ProcessRecord{b4e74e0 1312:com.android.providers.media.module/u0a103}
    currentHostingComponentTypes=0x240 historicalHostingComponentTypes=0x260
  *PERS* UID 10096 ProcessRecord{39e591a 848:com.android.systemui/u0a96}
    currentHostingComponentTypes=0x202 historicalHostingComponentTypes=0x262
  *APP* UID 10043 ProcessRecord{fb30107 1557:android.process.acore/u0a43}
    currentHostingComponentTypes=0x0 historicalHostingComponentTypes=0x60
  *APP* UID 10107 ProcessRecord{b18efa6 861:com.android.permissioncontroller/u0a107}
    currentHostingComponentTypes=0x200 historicalHostingComponentTypes=0x220
  *APP* UID 10049 ProcessRecord{792e995 1595:android.process.media/u0a49}
    currentHostingComponentTypes=0x0 historicalHostingComponentTypes=0x260
  *APP* UID 10116 ProcessRecord{1d055c6 1949:com.android.ondevicepersonalization.services/u0a116}
    currentHostingComponentTypes=0x0 historicalHostingComponentTypes=0x20
    PERS #34: pers     F/ /PER  LCMNFUATI  t: 0 585:system/1000 (provider)
        com.android.providers.settings/.SettingsProvider<=Proc{848:com.android.systemui/u0a96}
    PERS #33: pers     F/ /PER  LCMNFUATI  t: 0 848:com.android.systemui/u0a96 (fixed)
    PERS #32: pers     F/ /PER  LCMNFUATI  t: 0 916:com.android.networkstack.process/1073 (fixed)
    Proc # 2: psvc     F/ /PER  LCMNFUATI  t: 0 1312:com.android.providers.media.module/u0a103 (provider)
        com.android.providers.media.module/com.android.providers.media.MediaProvider<=Proc{585:system/1000}
    Proc # 0: fg       T/A/TOP  LCMNFUATI  t: 0 1073:com.android.launcher3/u0a90 (top-activity)
    Proc #17: vis      F/ /BFGS LCMNFUATI  t: 0 1797:android.ext.services/u0a114 (service)
        android.ext.services/.notification.Assistant<=Proc{585:system/1000}
    Proc # 7: vis      F/ /IMPF -------TI  t: 0 861:com.android.permissioncontroller/u0a107 (service)
        com.android.permissioncontroller/.permission.service.PermissionControllerServiceImpl<=Proc{585:system/1000}
    Proc #25: prcp + 1 T/ /IMPB -------TI  t: 0 1156:com.android.inputmethod.latin/u0a80 (service)
        com.android.inputmethod.latin/.LatinIME<=Proc{585:system/1000}
    Proc #31: cch  + 5 b/ /CEM  ---------  t: 0 1276:org.lineageos.settingsconfig/u0a101 (cch-empty)
    Proc #30: cch  + 5 b/ /CEM  ---------  t: 0 1294:org.protonaosp.deviceconfig/u0a93 (cch-empty)
    Proc #26: cch  + 5 b/ /CEM  ---------  t: 0 1201:android.kernarium.edges/u0a89 (cch-empty)
    Proc #24: cch  + 5 b/ /CEM  ---------  t: 0 1537:com.android.managedprovisioning/u0a54 (cch-empty)
    Proc #22: cch  + 5 b/ /CEM  ---------  t: 0 1752:org.lineageos.lineageparts/1000 (cch-empty)
    Proc #21: cch  + 5 b/ /CEM  ---------  t: 0 1773:org.lineageos.etar/u0a77 (cch-empty)
    Proc #20: cch  + 5 b/ /CEM  ---------  t: 0 1812:.adservices/u0a114 (cch-empty)
    Proc #19: cch  + 5 b/ /CEM  ---------  t: 0 1432:com.android.keychain/1000 (cch-empty)
    Proc #18: cch  + 5 b/ /CEM  ---------  t: 0 1830:com.android.federatedcompute.services/u0a117 (cch-empty)
    Proc #16: cch  + 5 b/ /CEM  ---------  t: 0 1714:com.android.statementservice/u0a94 (cch-empty)
    Proc #15: cch  + 5 b/ /CEM  ---------  t: 0 1949:com.android.ondevicepersonalization.services/u0a116 (cch-empty)
    Proc #14: cch  + 5 b/ /CEM  ---------  t: 0 1965:com.android.packageinstaller/u0a55 (cch-empty)
    Proc #13: cch  + 5 b/ /CEM  ---------  t: 0 1994:com.android.shell/2000 (cch-empty)
    Proc #12: cch  + 5 b/ /CEM  ---------  t: 0 2010:org.calyxos.backup.contacts/u0a100 (cch-empty)
    Proc #11: cch  + 5 b/ /CEM  ---------  t: 0 1938:com.android.phone/1001 (cch-empty)
    Proc #10: cch  + 5 b/ /CEM  ---------  t: 0 1871:com.android.messaging/u0a86 (cch-empty)
    Proc # 9: cch  + 5 b/ /CEM  ---------  t: 0 1977:com.android.rkpdapp/u0a113 (cch-empty)
    Proc # 8: cch  + 5 b/ /CEM  ---------  t: 0 1640:com.android.providers.calendar/u0a45 (cch-empty)
    Proc # 6: cch  + 5 b/ /CEM  ---------  t: 0 1595:android.process.media/u0a49 (cch-empty)
    Proc # 5: cch  + 5 b/ /CEM  ---------  t: 0 1498:com.android.externalstorage/u0a50 (cch-empty)
    Proc # 4: cch  + 5 b/ /CEM  ---------  t: 0 1348:com.android.documentsui/u0a48 (cch-empty)
    Proc # 3: cch  + 5 b/ /CEM  ---------  t: 0 1557:android.process.acore/u0a43 (cch-empty)
    Proc # 1: cch  + 5 b/ /CEM  ---------  t: 0 982:com.android.settings/1000 (cch-empty)
    Proc #27: cch  +15 b/ /CEM  ---------  t: 0 1654:com.android.localtransport/1000 (cch-empty)
    Proc #23: cch  +45 b/ /CEM  ---------  t: 0 1688:com.stevesoltys.seedvault/u0a92 (cch-empty)
    Proc #29: cch  +75 b/ /CEM  ---------  t: 0 1334:com.android.printspooler/u0a71 (cch-empty)
    Proc #28: cch  +75 b/ /CEM  ---------  t: 0 1458:com.android.photopicker/u0a104 (cch-empty)
    PERS #34: pers     F/ /PER  LCMNFUATI  t: 0 585:system/1000 (provider)
        com.android.providers.settings/.SettingsProvider<=Proc{848:com.android.systemui/u0a96}
    PERS #33: pers     F/ /PER  LCMNFUATI  t: 0 848:com.android.systemui/u0a96 (fixed)
    PERS #32: pers     F/ /PER  LCMNFUATI  t: 0 916:com.android.networkstack.process/1073 (fixed)
    Proc # 2: psvc     F/ /PER  LCMNFUATI  t: 0 1312:com.android.providers.media.module/u0a103 (provider)
        com.android.providers.media.module/com.android.providers.media.MediaProvider<=Proc{585:system/1000}
    Proc # 0: fg       T/A/TOP  LCMNFUATI  t: 0 1073:com.android.launcher3/u0a90 (top-activity)
    Proc #17: vis      F/ /BFGS LCMNFUATI  t: 0 1797:android.ext.services/u0a114 (service)
        android.ext.services/.notification.Assistant<=Proc{585:system/1000}
    Proc # 7: vis      F/ /IMPF -------TI  t: 0 861:com.android.permissioncontroller/u0a107 (service)
        com.android.permissioncontroller/.permission.service.PermissionControllerServiceImpl<=Proc{585:system/1000}
    Proc #25: prcp + 1 T/ /IMPB -------TI  t: 0 1156:com.android.inputmethod.latin/u0a80 (service)
        com.android.inputmethod.latin/.LatinIME<=Proc{585:system/1000}
    Proc #31: cch  + 5 b/ /CEM  ---------  t: 0 1276:org.lineageos.settingsconfig/u0a101 (cch-empty)
    Proc #30: cch  + 5 b/ /CEM  ---------  t: 0 1294:org.protonaosp.deviceconfig/u0a93 (cch-empty)
    Proc #26: cch  + 5 b/ /CEM  ---------  t: 0 1201:android.kernarium.edges/u0a89 (cch-empty)
    Proc #24: cch  + 5 b/ /CEM  ---------  t: 0 1537:com.android.managedprovisioning/u0a54 (cch-empty)
    Proc #22: cch  + 5 b/ /CEM  ---------  t: 0 1752:org.lineageos.lineageparts/1000 (cch-empty)
    Proc #21: cch  + 5 b/ /CEM  ---------  t: 0 1773:org.lineageos.etar/u0a77 (cch-empty)
    Proc #20: cch  + 5 b/ /CEM  ---------  t: 0 1812:.adservices/u0a114 (cch-empty)
    Proc #19: cch  + 5 b/ /CEM  ---------  t: 0 1432:com.android.keychain/1000 (cch-empty)
    Proc #18: cch  + 5 b/ /CEM  ---------  t: 0 1830:com.android.federatedcompute.services/u0a117 (cch-empty)
    Proc #16: cch  + 5 b/ /CEM  ---------  t: 0 1714:com.android.statementservice/u0a94 (cch-empty)
    Proc #15: cch  + 5 b/ /CEM  ---------  t: 0 1949:com.android.ondevicepersonalization.services/u0a116 (cch-empty)
    Proc #14: cch  + 5 b/ /CEM  ---------  t: 0 1965:com.android.packageinstaller/u0a55 (cch-empty)
    Proc #13: cch  + 5 b/ /CEM  ---------  t: 0 1994:com.android.shell/2000 (cch-empty)
    Proc #12: cch  + 5 b/ /CEM  ---------  t: 0 2010:org.calyxos.backup.contacts/u0a100 (cch-empty)
    Proc #11: cch  + 5 b/ /CEM  ---------  t: 0 1938:com.android.phone/1001 (cch-empty)
    Proc #10: cch  + 5 b/ /CEM  ---------  t: 0 1871:com.android.messaging/u0a86 (cch-empty)
    Proc # 9: cch  + 5 b/ /CEM  ---------  t: 0 1977:com.android.rkpdapp/u0a113 (cch-empty)
    Proc # 8: cch  + 5 b/ /CEM  ---------  t: 0 1640:com.android.providers.calendar/u0a45 (cch-empty)
    Proc # 6: cch  + 5 b/ /CEM  ---------  t: 0 1595:android.process.media/u0a49 (cch-empty)
    Proc # 5: cch  + 5 b/ /CEM  ---------  t: 0 1498:com.android.externalstorage/u0a50 (cch-empty)
    Proc # 4: cch  + 5 b/ /CEM  ---------  t: 0 1348:com.android.documentsui/u0a48 (cch-empty)
    Proc # 3: cch  + 5 b/ /CEM  ---------  t: 0 1557:android.process.acore/u0a43 (cch-empty)
    Proc # 1: cch  + 5 b/ /CEM  ---------  t: 0 982:com.android.settings/1000 (cch-empty)
    Proc #27: cch  +15 b/ /CEM  ---------  t: 0 1654:com.android.localtransport/1000 (cch-empty)
    Proc #23: cch  +45 b/ /CEM  ---------  t: 0 1688:com.stevesoltys.seedvault/u0a92 (cch-empty)
    Proc #29: cch  +75 b/ /CEM  ---------  t: 0 1334:com.android.printspooler/u0a71 (cch-empty)
    Proc #28: cch  +75 b/ /CEM  ---------  t: 0 1458:com.android.photopicker/u0a104 (cch-empty)
"""#

/// The same command on that guest while its calendar app (Etar) runs a
/// foreground service that the shell started for it: only that process's lines.
private let ownServiceDump = #"""
  *APP* UID 10077 ProcessRecord{444b14b 1773:org.lineageos.etar/u0a77}
    currentHostingComponentTypes=0x100 historicalHostingComponentTypes=0x120
    mHasForegroundServices=true forcingToImportant=null
    Proc #13: prcp     F/S/FGS  ---NFU-TI  t: 0 1773:org.lineageos.etar/u0a77 (fg-service)
    Proc #13: prcp     F/S/FGS  ---NFU-TI  t: 0 1773:org.lineageos.etar/u0a77 (fg-service)
"""#

/// One process, as the command prints it: its record, its line of the
/// importance section and the line that names where its importance comes from.
private func record(
    pid: UInt32, name: String = "com.example.app", uid: String = "u0a128", types: String = "0x200",
    flagged: Bool? = nil, source: String? = "2256:com.example.app/u0a128"
) -> String {
    var lines = [
        "  *APP* UID 10128 ProcessRecord{4a1c2d3 \(pid):\(name)/\(uid)}",
        "    currentHostingComponentTypes=\(types) historicalHostingComponentTypes=0x220",
    ]
    if let flagged { lines.append("    mHasForegroundServices=\(flagged) forcingToImportant=null") }
    lines.append("    Proc #24: prcp     F/ /FGS  ---NFUATI  t: 0 \(pid):\(name)/\(uid) (service)")
    if let source { lines.append("        com.example.app/.Service<=Proc{\(source)}") }
    return lines.joined(separator: "\n")
}

struct ServiceHostsTests {
    /// Red: a filter that keeps another line, or one that takes something the
    /// guest says into the command.
    @Test func theCommandIsOneFixedFilter() {
        #expect(
            ServiceHosts.command
                == #"dumpsys activity processes | grep -E '^  \*[A-Z]+\* UID|mHasForegroundServices=|currentHostingComponentTypes=|^    (Proc|PERS) *#|<=Proc\{'"#)
    }

    /// Red: a record not read, a hosting bit taken for another, or a source
    /// attributed to the wrong process.
    @Test func theRecordsOfAGuestsDumpAreRead() throws {
        let hosts = try #require(ServiceHosts.parse(guestDump))
        #expect(hosts.count == 35)
        #expect(hosts.values.allSatisfy { !$0.runsForegroundService }, "a process runs a foreground service on an idle guest")
        // Processes whose importance comes from the system's process (uid 1000):
        // an extension service, the permission controller, the keyboard, the
        // media provider.
        for pid: UInt32 in [1797, 861, 1156, 1312] {
            #expect(hosts[pid]?.source == ServiceHosts.Source(pid: 585, name: "system", uid: "1000"), "pid \(pid)")
        }
        // The system's own process gets its importance from the status bar's.
        #expect(hosts[585]?.source == ServiceHosts.Source(pid: 848, name: "com.android.systemui", uid: "u0a96"))
        // The first record, and one the importance section does not list.
        #expect(hosts[1640] == ServiceHosts.Host(runsForegroundService: false, source: nil))
        #expect(hosts.values.filter { $0.source != nil }.count == 5)
    }

    /// Red: a process with a foreground service of its own is not read as one.
    @Test func aProcessWithItsOwnForegroundServiceIsRead() throws {
        let hosts = try #require(ServiceHosts.parse(ownServiceDump))
        #expect(hosts[1773] == ServiceHosts.Host(runsForegroundService: true, source: nil))
        // Either marker alone says so, and neither says nothing.
        let bit = try #require(ServiceHosts.parse(record(pid: 77, types: "0x100", flagged: nil)))
        #expect(bit[77]?.runsForegroundService == true, "the hosting bit alone")
        let line = try #require(ServiceHosts.parse(record(pid: 77, types: "0x200", flagged: true)))
        #expect(line[77]?.runsForegroundService == true, "the foreground-services line alone")
        let neither = try #require(ServiceHosts.parse(record(pid: 77, types: "0x260", flagged: false)))
        #expect(neither[77]?.runsForegroundService == false)
        let bare = try #require(ServiceHosts.parse(record(pid: 77, types: "0x0")))
        #expect(bare[77]?.runsForegroundService == false)
    }

    /// Red: a dump the parser cannot read is taken for one of no services.
    @Test func aDumpThatIsNotUnderstoodHoldsNoRecord() throws {
        #expect(ServiceHosts.parse("") == nil, "an empty dump")
        #expect(ServiceHosts.parse("Permission Denial: can't dump activity") == nil, "a refusal")
        #expect(ServiceHosts.parse("  *APP* UID 10128 ProcessRecord{4a1c2d3 77:com.example.app/u0a128}") == nil, "a record with no hosting line")
        #expect(ServiceHosts.parse(record(pid: 77, types: "0xZZ")) == nil, "types that are not hex")
        #expect(ServiceHosts.parse(record(pid: 77, types: "512")) == nil, "types with no 0x")
        let twice = record(pid: 77).replacingOccurrences(
            of: "    Proc #24", with: "    currentHostingComponentTypes=0x100\n    Proc #24")
        #expect(ServiceHosts.parse(twice) == nil, "two hosting lines")
        let maybe = record(pid: 77, flagged: nil).replacingOccurrences(
            of: "    Proc #24", with: "    mHasForegroundServices=maybe\n    Proc #24")
        #expect(ServiceHosts.parse(maybe) == nil, "a foreground-services line that says neither")
        let claimed = record(pid: 77) + "\n" + record(pid: 77)
        #expect(ServiceHosts.parse(claimed) == nil, "a pid that two records claim")
        // A record that is not known leaves the others known.
        let mixed = try #require(ServiceHosts.parse(record(pid: 77) + "\n" + record(pid: 78, types: "0xZZ")))
        #expect(mixed[77] != nil && mixed[78] == nil)
    }

    /// Red: the source taken from the wrong line: a later print of the
    /// section, a line that is not right after the process's own, or one that
    /// names no uid.
    @Test func theSourceIsTheLineRightAfterTheFirstListing() throws {
        let first = try #require(ServiceHosts.parse(record(pid: 77, source: "2256:com.example.app/u0a128")))
        #expect(first[77]?.source == ServiceHosts.Source(pid: 2256, name: "com.example.app", uid: "u0a128"))
        // The first print counts: the second one is cut short.
        let head = record(pid: 77, source: "2256:com.example.app/u0a128")
        let cut = head + "\n    Proc #24: prcp     F/ /FGS  ---NFUATI  t: 0 77:com.example.app/u0a128 (service)"
        #expect(ServiceHosts.parse(cut)?[77]?.source == ServiceHosts.Source(pid: 2256, name: "com.example.app", uid: "u0a128"), "a later print replaced the first")
        // The first print names none: a later one does not make one.
        let none = record(pid: 77, source: nil) + "\n    Proc #24: prcp     F/ /FGS  ---NFUATI  t: 0 77:com.example.app/u0a128 (service)\n        com.example.app/.Service<=Proc{2256:com.example.app/u0a128}"
        #expect(ServiceHosts.parse(none)?[77]?.source == nil, "a later print gave the process a source")
        // Only the line right after counts.
        let apart = record(pid: 77, source: nil) + "\n    Proc #25: cch  + 5 b/ /CEM  ---------  t: 0 78:com.example.other/u0a129 (cch-empty)\n        x<=Proc{2256:com.example.app/u0a128}"
        #expect(ServiceHosts.parse(apart)?[77]?.source == nil)
        // A source that names no process or no uid is none.
        #expect(ServiceHosts.parse(record(pid: 77, source: "abc"))?[77]?.source == nil)
        #expect(ServiceHosts.parse(record(pid: 77, source: "2256:com.example.app"))?[77]?.source == nil)
        #expect(ServiceHosts.parse(record(pid: 77, source: "2256:com.example.app/"))?[77]?.source == nil)
    }

    /// A dump of the records of `records` and an importance section that
    /// prints each of `prints` as the dump does: the processes in order, each
    /// with the line that names its source.
    private func dump(records: [UInt32], prints: [[(pid: UInt32, source: String?)]]) -> String {
        var lines: [String] = []
        for pid in records {
            lines.append("  *APP* UID 10128 ProcessRecord{4a1c2d3 \(pid):com.example.app/u0a128}")
            lines.append("    currentHostingComponentTypes=0x200 historicalHostingComponentTypes=0x220")
        }
        for print in prints {
            for entry in print {
                lines.append("    Proc #24: prcp     F/ /FGS  ---NFUATI  t: 0 \(entry.pid):com.example.app/u0a128 (service)")
                if let source = entry.source { lines.append("        com.example.app/.Service<=Proc{\(source)}") }
            }
        }
        return lines.joined(separator: "\n")
    }

    /// Red: a process listed twice in one print keeps the source of its first
    /// listing, which a process name that holds a line break can forge: it is
    /// known to nobody, whatever the two listings say. Two identical prints are
    /// the dump's own shape.
    @Test func aProcessListedTwiceInOnePrintIsUnknown() throws {
        let own = "2256:com.example.app/u0a128"
        let forged = "501:com.example.app/u0a128"
        let system = "585:system/1000"
        let identical = [(UInt32(78), String?.none), (77, own), (77, own)]
        let doubled = try #require(ServiceHosts.parse(dump(records: [77, 78], prints: [identical, identical])))
        #expect(doubled[77] == nil, "a process listed twice in a print was known")
        #expect(doubled[78] != nil, "another process of the dump was lost with it")
        // The forged listing comes first, the real one (the system's) after it.
        let forgery = [(UInt32(78), String?.none), (77, forged), (77, system)]
        let forging = try #require(ServiceHosts.parse(dump(records: [77, 78], prints: [forgery, [(78, nil), (77, system)]])))
        #expect(forging[77] == nil, "the forged listing gave the process a source")
        // Control: the dump's own two identical prints.
        let plain = [(UInt32(78), String?.none), (77, own)]
        let hosts = try #require(ServiceHosts.parse(dump(records: [77, 78], prints: [plain, plain])))
        #expect(hosts[77]?.source == ServiceHosts.Source(pid: 2256, name: "com.example.app", uid: "u0a128"))
    }

    /// Red: two prints that name different sources for a process give it the
    /// first one's.
    @Test func printsThatNameDifferentSourcesLeaveTheProcessUnknown() throws {
        let own = "2256:com.example.app/u0a128"
        let system = "585:system/1000"
        let hosts = try #require(
            ServiceHosts.parse(dump(records: [77, 78], prints: [[(78, nil), (77, own)], [(78, nil), (77, system)]])))
        #expect(hosts[77] == nil, "the first print's source was taken")
        #expect(hosts[78] != nil)
        let reversed = try #require(
            ServiceHosts.parse(dump(records: [77, 78], prints: [[(78, nil), (77, system)], [(78, nil), (77, own)]])))
        #expect(reversed[77] == nil, "the last print's source was taken")
        // A print that does not name the source (cut short) is not a different one.
        let cut = try #require(
            ServiceHosts.parse(dump(records: [77, 78], prints: [[(78, nil), (77, own)], [(78, nil), (77, nil)]])))
        #expect(cut[77]?.source?.pid == 2256)
    }
}
