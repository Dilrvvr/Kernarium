// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// The Profiles sheet: one tree per profile, the one in use first; what each
/// root says and VoiceOver reads; the folding of long trees; the unreadable
/// list and a profile being deleted; and the screen itself.
/// SwiftUI publishes its accessibility elements only while application
/// accessibility is on (the Simulator preference
/// `ApplicationAccessibilityEnabled`); a run without it finds none and fails.
@Suite(.serialized)
@MainActor
final class ProfilesScreenTests {
    // The model of a test adopts the process's App Intent hub, which the suites
    // of Add to Home Screen replace: these take turns with them (`AndroidAppsHubLock`).
    init() async { await AndroidAppsHubLock.shared.acquire() }
    deinit { Task { await AndroidAppsHubLock.shared.release() } }

    private func items(_ count: Int, prefix: String = "s") -> [SnapshotSummary] {
        (0..<count).map { SnapshotSample.item("\(prefix)\($0)", ago: Double($0 + 1)) }
    }

    // MARK: The trees

    @Test func theProfileInUseComesFirstThenTheOthersAsTheChoicesAreListed() async throws {
        let home = try ProfilesTestHome(["Games", "Work"], inUse: "Work")
        defer { home.remove() }
        await home.read()
        let defaultName = VirtualMachineWords.defaultName
        #expect(home.model.profiles.trees.map(\.name) == ["Work", defaultName, "Games"])
        #expect(home.model.profiles.trees.map(\.standing) == [.inUse, .other, .other])
        home.machines.choose(home.id("Games"))
        #expect(home.model.profiles.trees.map(\.standing) == [.inUse, .other, .chosen])
        // Choosing the one in use again takes the choice back.
        home.machines.choose(home.id("Work"))
        #expect(home.model.profiles.trees.map(\.standing) == [.inUse, .other, .other])
    }

    @Test func aRootSaysWhereItsProfileStandsAndHowManySnapshotsItHas() async throws {
        let home = try ProfilesTestHome(["Games", "Travel", "Work"], inUse: "Work", snapshots: items(2))
        defer { home.remove() }
        let trees = { home.model.profiles.trees }
        // Before anything is read, only where each stands is said.
        #expect(trees().map { $0.line(total: nil) } == [VirtualMachineWords.inUse, "", "", ""])
        home.others.hold(items(3), of: home.id("Games"))
        home.others.hold(items(1), of: home.id("Travel"))
        home.machines.choose(home.id("Travel"))
        await home.read()
        let total = try #require(home.model.snapshots.total)
        let inUse = "In use\u{00A0}\u{00B7} \(SnapshotWords.homeSubtitle(count: 2, total: total))"
        #expect(trees().map { $0.line(total: total) } == [
            inUse, "No snapshots", "3 snapshots", "Chosen for next start\u{00A0}\u{00B7} 1 snapshot",
        ])
        #expect(trees()[0].spoken(total: total, locale: Locale(identifier: "en_US"))
            == "Work, In use, \(SnapshotWords.homeSubtitle(count: 2, total: total))")
        #expect(trees()[0].spoken(total: total, locale: Locale(identifier: "ja_JP"))
            == "Work\u{3001}In use\u{3001}\(SnapshotWords.homeSubtitle(count: 2, total: total))")
    }

    @Test func aTreeInUseFoldsPastEightToSixAndAnyOtherPastThreeToOne() {
        let shown = { ProfileTree.shown(of: $0, inUse: $1, unfolded: $2) }
        #expect([0, 1, 8, 9, 24].map { shown($0, true, false) } == [0, 1, 8, 6, 6])
        #expect([0, 1, 3, 4, 24].map { shown($0, false, false) } == [0, 1, 3, 1, 1])
        #expect([9, 24].map { shown($0, true, true) } == [9, 24])
        #expect([4, 24].map { shown($0, false, true) } == [4, 24])
    }

    @Test func unfoldingLastsUntilTheSheetCloses() async throws {
        let home = try ProfilesTestHome(["Games"])
        defer { home.remove() }
        let games = ProfileKey(id: home.id("Games"))
        home.model.profiles.unfold(games)
        #expect(home.model.profiles.unfolded == [games])
        home.model.profiles.closed()
        #expect(home.model.profiles.unfolded.isEmpty)
    }

    @Test func aListThatCannotBeReadShowsOnlyTheProfileInUse() async throws {
        let home = try ProfilesTestHome(["Games", "Work"], inUse: "Work")
        defer { home.remove() }
        // A file where the folder of virtual machines is: nothing can be listed.
        let guests = home.root.appendingPathComponent("Guests")
        try FileManager.default.removeItem(at: guests)
        try Data().write(to: guests)
        home.machines.refresh()
        #expect(!home.machines.isReadable)
        await home.read()
        #expect(home.model.profiles.trees.map(\.name) == ["Work"])
        #expect(home.model.profiles.trees.map(\.standing) == [.inUse])
    }

    @Test func aProfileBeingDeletedLosesItsTreeAndIsNamedAfterTheOthers() async throws {
        let home = try ProfilesTestHome(["Games", "Travel"])
        defer { home.remove() }
        await home.read()
        let travel = try #require(home.made["Travel"])
        home.machines.requestDelete(travel)
        home.machines.confirmDelete()
        #expect(home.machines.deleting == travel)
        #expect(!home.model.profiles.trees.map(\.name).contains("Travel"))
        #expect(await ScreenTree.eventuallyTrue { !home.machines.isDeleting })
        #expect(home.machines.deleting == nil)
        #expect(home.model.profiles.trees.map(\.name) == [VirtualMachineWords.defaultName, "Games"])
    }

    @Test func aSnapshotOperationThatFailsIsToldInTheSheet() async throws {
        let home = try ProfilesTestHome(snapshots: items(1))
        defer { home.remove() }
        home.model.sheet = .profiles
        await home.read()
        home.driver.nextRefusal = .busy
        await home.model.snapshots.delete(home.model.snapshots.items[0].id)
        #expect(home.model.snapshots.problem != nil)
        #expect(home.model.alert == nil)
    }

    // MARK: Home's row

    @Test func homesRowNamesTheProfileInUseItsSnapshotsAndTheNextStart() {
        let row = { (snapshots: String?, next: String?, readable: Bool) in
            ProfilesSummary(inUse: "Work", snapshots: snapshots, next: next, isReadable: readable)
        }
        let english = Locale(identifier: "en_US")
        // Not yet read: the line holds its height and says nothing.
        #expect(row(nil, nil, true).line == "\u{00A0}")
        #expect(row(nil, nil, true).note == nil)
        #expect(row(nil, nil, true).spoken(locale: english) == "Profiles")
        #expect(row(nil, "Games", true).spoken(locale: english) == "Profiles, Next start: Games")
        #expect(row("No snapshots", nil, true).line == "Work\u{00A0}\u{00B7} No snapshots")
        let pending = row("5 snapshots", "Games", true)
        #expect(pending.note?.text == "Next start: Games" && pending.note?.accented == true)
        #expect(pending.spoken(locale: english) == "Profiles, Work\u{00A0}\u{00B7} 5 snapshots, Next start: Games")
        #expect(pending.spoken(locale: Locale(identifier: "zh_CN"))
            == "Profiles\u{3001}Work\u{00A0}\u{00B7} 5 snapshots\u{3001}Next start: Games")
        // A list that cannot be read says so in the choice's place.
        let unreadable = row("No snapshots", "Games", false)
        #expect(unreadable.note?.text == VirtualMachineWords.unreadable && unreadable.note?.accented == false)
    }

    @Test func homeHasOneProfilesRowInPlaceOfSnapshotsWhereThereAreProfiles() async throws {
        let home = try ProfilesTestHome(["Games", "Work"], inUse: "Work", snapshots: items(2))
        defer { home.remove() }
        home.machines.choose(home.id("Games"))
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let screen = ScreenTree.host(ScrollView { SystemSection() }, model: home.model, in: lease)
        let manage = { ScreenTree.element(labelled: ProfileWords.manage, in: screen.view) }
        let said = {
            ScreenTree.labels(in: screen.view).first {
                $0.hasPrefix("Profiles, Work\u{00A0}\u{00B7} 2 snapshots") && $0.hasSuffix(", Next start: Games")
            }
        }
        #expect(await ScreenTree.eventuallyTrue { manage() != nil && said() != nil },
            "labels \(ScreenTree.labels(in: screen.view))")
        #expect(ScreenTree.element(labelled: SnapshotWords.manageAccessibility, in: screen.view) == nil)
        #expect(ScreenTree.labels(in: screen.view).contains(ProfileWords.eachHasItsOwn))
        #expect(manage()?.accessibilityActivate() == true)
        #expect(home.model.sheet == .profiles)
    }

    @Test func homeWithoutProfilesKeepsTheSnapshotsRow() async throws {
        let home = try ProfilesTestHome(snapshots: items(2))
        defer { home.remove() }
        home.model.machines = nil
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let screen = ScreenTree.host(ScrollView { SystemSection() }, model: home.model, in: lease)
        #expect(await ScreenTree.eventuallyTrue {
            ScreenTree.element(labelled: SnapshotWords.manageAccessibility, in: screen.view) != nil
        }, "labels \(ScreenTree.labels(in: screen.view))")
        #expect(ScreenTree.element(labelled: ProfileWords.manage, in: screen.view) == nil)
        #expect(!ScreenTree.labels(in: screen.view).contains(ProfileWords.eachHasItsOwn))
    }

    @Test func theRootCardsTakeOpensTheProfilesSheetAndAsksForAName() async throws {
        let home = try ProfilesTestHome(snapshots: items(1))
        defer { home.remove() }
        home.model.takeSnapshotBeforeRootedUpdate()
        #expect(home.model.sheet == .profiles)
        let lease = try await HostWindow.take()
        defer { lease.give() }
        _ = ScreenTree.host(ProfilesSheet(), model: home.model, in: lease)
        #expect(await ScreenTree.eventuallyTrue { home.model.snapshots.taking })
    }

    // MARK: The actions

    @Test func aRootsActionsSayWhatCanBeDoneWithItsProfileAndWhyNot() async throws {
        let home = try ProfilesTestHome(["Games", "Travel", "Work"], inUse: "Work")
        defer { home.remove() }
        let actions = { (name: String) throws -> ProfileActions in
            let tree = try #require(home.model.profiles.trees.first { $0.name == name })
            return home.model.profiles.actions(for: tree)
        }
        let defaultName = VirtualMachineWords.defaultName
        #expect(try actions("Work") == ProfileActions(message: ProfileWords.inUseStays))
        #expect(!(try actions("Work")).offersAnything)
        #expect(try actions("Games") == ProfileActions(use: true, delete: home.made["Games"]))
        // The ordinary one is never deleted.
        #expect(try actions(defaultName) == ProfileActions(use: true))
        home.machines.choose(home.id("Games"))
        // It says why itself, in its root (`ProfileTree.reason`).
        #expect(try actions("Games") == ProfileActions())
        #expect(!(try actions("Games")).offersAnything)
        // With a choice pending, the one in use can take it back.
        #expect(try actions("Work") == ProfileActions(use: true, message: ProfileWords.inUseStays))
        #expect(try actions("Travel") == ProfileActions(use: true, delete: home.made["Travel"]))
        // No delete starts while one runs.
        home.machines.requestDelete(try #require(home.made["Travel"]))
        home.machines.confirmDelete()
        #expect(try actions(defaultName) == ProfileActions(use: true))
        home.machines.choose(home.id("Work"))
        #expect(try actions("Games") == ProfileActions(use: true))
        #expect(await ScreenTree.eventuallyTrue { !home.machines.isDeleting })
    }

    @Test func anotherProfilesSnapshotIsDeletedFromItsOwnFolderAndOnlyWhereThatFolderAllows() async throws {
        let home = try ProfilesTestHome(["Games", "Travel"])
        defer { home.remove() }
        home.others.hold(items(2, prefix: "g"), of: home.id("Games"))
        home.others.hold(items(1, prefix: "t"), of: home.id("Travel"), unfinishedRestore: true)
        home.model.sheet = .profiles
        await home.read()
        let profiles = home.model.profiles
        let games = ProfileKey(id: home.id("Games"))
        #expect(profiles.canDeleteSnapshot(of: games))
        #expect(!profiles.canDeleteSnapshot(of: ProfileKey(id: home.id("Travel"))), "a restore did not finish there")

        let held = try #require(profiles.others[games]?.items)
        let first = OtherSnapshot(profile: games, profileName: "Games", item: held[0])
        await profiles.delete(first)
        #expect(home.others.removals == [FakeProfileSnapshots.Removal(snapshot: held[0].id, machine: home.id("Games"))])
        #expect(profiles.others[games]?.items.map(\.id) == [held[1].id])
        #expect(home.model.snapshots.problem == nil)
        #expect(home.driver.log.allSatisfy { !$0.contains("delete") }, "the profile in use was touched")

        // A refusal is told in the sheet, and the snapshot stays.
        home.others.refuseDeletes(.missing)
        await profiles.delete(OtherSnapshot(profile: games, profileName: "Games", item: held[1]))
        let problem = try #require(home.model.snapshots.problem)
        #expect(problem.title == SnapshotWords.problemTitle(.delete))
        #expect(!problem.message.isEmpty && home.model.alert == nil)
        #expect(profiles.others[games]?.items.map(\.id) == [held[1].id])

        // Nothing of any profile is deleted while a profile is.
        home.machines.requestDelete(try #require(home.made["Travel"]))
        home.machines.confirmDelete()
        #expect(!profiles.canDeleteSnapshot(of: games))
        #expect(await ScreenTree.eventuallyTrue { !home.machines.isDeleting })
    }

    @Test func aSnapshotDeleteUnderWayWaitsAndBlocksAnotherAndItsProfilesDelete() async throws {
        let home = try ProfilesTestHome(["Games"])
        defer { home.remove() }
        home.others.hold(items(2, prefix: "g"), of: home.id("Games"))
        await home.read()
        let profiles = home.model.profiles
        let games = ProfileKey(id: home.id("Games"))
        let held = try #require(profiles.others[games]?.items)
        let first = OtherSnapshot(profile: games, profileName: "Games", item: held[0])
        let second = OtherSnapshot(profile: games, profileName: "Games", item: held[1])
        let gamesTree = { try #require(profiles.trees.first { $0.id == games }) }
        #expect(try profiles.actions(for: gamesTree()).delete == home.made["Games"])

        home.others.holdDeletes()
        let running = Task { await profiles.delete(first) }
        #expect(await ScreenTree.eventuallyTrue { profiles.deletingSnapshot == first })
        #expect(await ScreenTree.eventuallyTrue { home.others.deleteCalls == 1 })
        // Neither a second delete of the row, nor another of the profile, nor the profile's own.
        #expect(!profiles.canDeleteSnapshot(of: games))
        // They are tasks: a delete that was not refused would wait with the first, not fail.
        let again = Task {
            await profiles.delete(first)
            await profiles.delete(second)
        }
        try await Task.sleep(for: .milliseconds(300))
        #expect(home.others.deleteCalls == 1)
        #expect(try profiles.actions(for: gamesTree()).delete == nil)
        #expect(try profiles.actions(for: gamesTree()).use)

        home.others.releaseDeletes()
        await again.value
        await running.value
        #expect(profiles.deletingSnapshot == nil)
        #expect(home.others.removals == [FakeProfileSnapshots.Removal(snapshot: held[0].id, machine: home.id("Games"))])
        #expect(profiles.others[games]?.items.map(\.id) == [held[1].id])
        #expect(profiles.canDeleteSnapshot(of: games))
        #expect(try profiles.actions(for: gamesTree()).delete == home.made["Games"])
    }

    @Test func theRowOfASnapshotBeingDeletedWaitsOnTheScreen() async throws {
        let home = try ProfilesTestHome(["Games"])
        defer { home.remove() }
        home.others.hold(items(1, prefix: "theirs"), of: home.id("Games"))
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let screen = ScreenTree.host(ProfilesSheet(), model: home.model, in: lease)
        let games = ProfileKey(id: home.id("Games"))
        let waiting = {
            ScreenTree.nodes(in: screen.view).first { $0.accessibilityValue == ProfileWords.deleting }
        }
        #expect(await ScreenTree.eventuallyTrue { home.model.profiles.others[games] != nil && waiting() == nil },
            "labels \(ScreenTree.labels(in: screen.view))")
        let item = try #require(home.model.profiles.others[games]?.items.first)
        home.others.holdDeletes()
        let running = Task {
            await home.model.profiles.delete(OtherSnapshot(profile: games, profileName: "Games", item: item))
        }
        #expect(await ScreenTree.eventuallyTrue { waiting() != nil }, "labels \(ScreenTree.labels(in: screen.view))")
        #expect(waiting()?.accessibilityTraits.contains(.notEnabled) == true)
        // A delete that fails leaves the row where it was, and no longer waiting.
        home.others.refuseDeletes(.busy)
        home.others.releaseDeletes()
        await running.value
        let title = SnapshotWords.title(of: item)
        let back = {
            ScreenTree.nodes(in: screen.view).first { $0.accessibilityLabel?.hasPrefix(title) == true }
        }
        #expect(await ScreenTree.eventuallyTrue { waiting() == nil && back() != nil },
            "still \(String(describing: waiting())) back \(String(describing: back()))")
        #expect(back()?.accessibilityTraits.contains(.notEnabled) == false)
    }

    @Test func aRootThatOffersNothingIsNoButtonAndTheChosenOneSaysWhyInItsLabelNotItsHint() async throws {
        let home = try ProfilesTestHome(["Games", "Work"], inUse: "Work")
        defer { home.remove() }
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let screen = ScreenTree.host(ProfilesSheet(), model: home.model, in: lease)
        let root = { (name: String) in
            ScreenTree.nodes(in: screen.view).first {
                $0.accessibilityTraits.contains(.header) && $0.accessibilityLabel?.hasPrefix(name + ", ") == true
            }
        }
        // The profile in use, with nothing pending: nothing to open.
        #expect(await ScreenTree.eventuallyTrue { root("Work") != nil && root("Games") != nil },
            "labels \(ScreenTree.labels(in: screen.view))")
        #expect(root("Work")?.accessibilityTraits.contains(.button) == false)
        #expect(root("Work")?.accessibilityHint == ProfileWords.inUseStays)
        // Another one offers to be chosen: a button, with no hint to say.
        #expect(root("Games")?.accessibilityTraits.contains(.button) == true)
        #expect(root("Games")?.accessibilityHint?.isEmpty ?? true)
        // The one chosen offers nothing and says why in its line, which its label reads once; the one in use can
        // take the choice back.
        home.machines.choose(home.id("Games"))
        #expect(await ScreenTree.eventuallyTrue { root("Games")?.accessibilityTraits.contains(.button) == false })
        let chosen = try #require(root("Games")?.accessibilityLabel)
        #expect(chosen.hasSuffix(ProfileWords.chosenCannotBeDeleted), "label \(chosen)")
        #expect(chosen.components(separatedBy: ProfileWords.chosenCannotBeDeleted).count == 2)
        #expect(root("Games")?.accessibilityHint?.isEmpty ?? true)
        // The one in use says only "In use": no line of its own.
        #expect(root("Work")?.accessibilityLabel?.contains(ProfileWords.chosenCannotBeDeleted) == false)
        #expect(root("Work")?.accessibilityTraits.contains(.button) == true)
        #expect(root("Work")?.accessibilityHint?.isEmpty ?? true)
    }

    @Test func aProfileWithoutSnapshotsSaysSoOnceInItsRoot() async throws {
        let home = try ProfilesTestHome(["Games"])
        defer { home.remove() }
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let screen = ScreenTree.host(ProfilesSheet(), model: home.model, in: lease)
        #expect(await ScreenTree.eventuallyTrue {
            ScreenTree.labels(in: screen.view).contains("Games, \(ProfileWords.noSnapshots)")
        }, "labels \(ScreenTree.labels(in: screen.view))")
        #expect(!ScreenTree.labels(in: screen.view).contains(ProfileWords.noSnapshots))
    }

    @Test func takeSnapshotIsARowOfTheTreeInUseAndAsksForAName() async throws {
        let home = try ProfilesTestHome(["Games"], snapshots: items(1, prefix: "mine"))
        defer { home.remove() }
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let screen = ScreenTree.host(ProfilesSheet(), model: home.model, in: lease)
        let take = { ScreenTree.element(labelled: SnapshotWords.take, in: screen.view) }
        #expect(await ScreenTree.eventuallyTrue {
            home.model.snapshots.total != nil && take()?.accessibilityTraits.contains(.notEnabled) == false
        }, "labels \(ScreenTree.labels(in: screen.view))")
        #expect(!home.model.snapshots.taking)
        #expect(take()?.accessibilityActivate() == true)
        #expect(await ScreenTree.eventuallyTrue { home.model.snapshots.taking })
    }

    @Test func aTakeThatIsRefusedIsDrawnOffWithItsReason() async throws {
        let home = try ProfilesTestHome(snapshots: items(1, prefix: "mine"))
        defer { home.remove() }
        home.driver.createRefusal = .notShutDown
        let reason = try #require(SnapshotWords.takeReason(.notShutDown))
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let screen = ScreenTree.host(ProfilesSheet(), model: home.model, in: lease)
        let take = { ScreenTree.element(labelled: SnapshotWords.take, in: screen.view) }
        // The reason is the value, which VoiceOver says whether it reads hints or not, and the hint says nothing.
        #expect(await ScreenTree.eventuallyTrue { take()?.accessibilityValue == reason },
            "labels \(ScreenTree.labels(in: screen.view))")
        #expect(take()?.accessibilityTraits.contains(.notEnabled) == true)
        #expect(take()?.accessibilityHint?.isEmpty ?? true)
    }

    @Test func onlyTheProfileChosenForTheNextStartHasALineSayingWhyItStays() {
        func tree(_ standing: ProfileTree.Standing) -> ProfileTree {
            ProfileTree(id: ProfileKey(id: nil), name: "Games", standing: standing, snapshots: [])
        }
        let english = Locale(identifier: "en")
        #expect(tree(.chosen).reason == "Can\u{2019}t be deleted while chosen. Choose another profile first.")
        #expect(tree(.inUse).reason == nil && tree(.other).reason == nil)
        // VoiceOver reads it with the root, after what the root says of the profile.
        #expect(tree(.chosen).spoken(total: nil, locale: english)
            == "Games, Chosen for next start, No snapshots, \(ProfileWords.chosenCannotBeDeleted)")
        #expect(tree(.inUse).spoken(total: nil, locale: english) == "Games, In use, No snapshots")
        #expect(tree(.other).spoken(total: nil, locale: english) == "Games, No snapshots")
    }

    @Test func theQuestionAboutASnapshotOfAnotherProfileNamesTheSnapshotAndTheProfile() {
        let named = SnapshotSample.item("Before r20", release: "20261108-los24-r18")
        let unnamed = SnapshotSample.item("")
        #expect(ProfileWords.deleteSnapshot(named, from: "Work") == "Delete \u{201C}Before r20\u{201D} from \u{201C}Work\u{201D}?")
        // Where it has no name, the date stands for it, as on its row.
        #expect(ProfileWords.deleteSnapshot(unnamed, from: "Work")
            == "Delete \u{201C}\(SnapshotWords.taken(unnamed.created))\u{201D} from \u{201C}Work\u{201D}?")
    }

    // MARK: The first-launch screen

    @Test func theFirstLaunchCapsuleNamesTheProfileInUseAndOpensTheSheet() async throws {
        // Shown with only the ordinary one too.
        let home = try ProfilesTestHome()
        defer { home.remove() }
        #expect(ProfileLaunchCapsule.footnote(home.machines) == VirtualMachineWords.inUse)
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let screen = ScreenTree.host(ProfileLaunchCapsule(), model: home.model, in: lease)
        let capsule = { ScreenTree.element(labelled: home.machines.spoken, in: screen.view) }
        #expect(await ScreenTree.eventuallyTrue { capsule() != nil }, "labels \(ScreenTree.labels(in: screen.view))")
        #expect(capsule()?.accessibilityHint == ProfileWords.manage)
        #expect(capsule()?.accessibilityActivate() == true)
        #expect(home.model.sheet == .profiles)
    }

    @Test func theFirstLaunchCapsulesFootnoteSaysTheNextStartOrThatTheListCannotBeRead() throws {
        let home = try ProfilesTestHome(["Games"])
        defer { home.remove() }
        home.machines.choose(home.id("Games"))
        #expect(ProfileLaunchCapsule.footnote(home.machines)
            == "\(VirtualMachineWords.inUse)\u{00A0}\u{00B7} \(VirtualMachineWords.nextStart("Games"))")
        let guests = home.root.appendingPathComponent("Guests")
        try FileManager.default.removeItem(at: guests)
        try Data().write(to: guests)
        home.machines.refresh()
        #expect(ProfileLaunchCapsule.footnote(home.machines) == VirtualMachineWords.unreadable)
    }

    // MARK: An icon of another profile's app

    @Test func theIconCardChoosesTheProfileThatHasTheApp() async throws {
        let home = try ProfilesTestHome(["Games"])
        defer { home.remove() }
        home.machines.elsewhere = .init(app: "Maps", id: home.id("Games"), profile: "Games")
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let screen = ScreenTree.host(ProfileIconCard(), model: home.model, in: lease)
        // The card's words and its button are one element, as every card's are: from iOS 27 the button is read
        // with the words, before it is a custom action of that element.
        let words = [
            ProfileWords.isElsewhere(app: "Maps", profile: "Games"), ProfileWords.chooseThenReopen("Games"),
        ].map(\.keepingTogether).joined(separator: ", ")
        let choose = ProfileWords.choose("Games")
        let offered = words + ", " + choose
        let card = { () -> NSObject? in
            ScreenTree.nodes(in: screen.view).first {
                $0.accessibilityLabel == offered
                    || ($0.accessibilityLabel == words && ScreenTree.actionNamed(choose, of: $0) != nil)
            }
        }
        let showed = {
            "labels \(ScreenTree.labels(in: screen.view)), custom actions "
                + "\(ScreenTree.nodes(in: screen.view).compactMap { $0.accessibilityCustomActions?.map(\.name) })"
        }
        #expect(await ScreenTree.eventuallyTrue { card() != nil }, "\(showed())")
        #expect(card().map { ScreenTree.press(choose, on: $0) } == true)
        #expect(home.machines.nextName == "Games" && home.machines.choiceAlert?.next == "Games")
        #expect(home.machines.elsewhere == nil)

        // Chosen already: the card's text is the one sentence that says it is chosen and to reopen, and it
        // offers nothing to tap but its close.
        #expect(ProfileWords.alreadyChosen == "Already chosen for the next start. Close and reopen Andarium.")
        home.machines.elsewhere = .init(app: "Maps", id: home.id("Games"), profile: "Games")
        let left = [
            ProfileWords.isElsewhere(app: "Maps", profile: "Games"), ProfileWords.alreadyChosen,
        ].map(\.keepingTogether).joined(separator: ", ")
        #expect(await ScreenTree.eventuallyTrue {
            ScreenTree.element(labelled: left, in: screen.view) != nil && card() == nil
        }, "\(showed())")
        #expect(!ScreenTree.labels(in: screen.view).contains { $0.contains(ProfileWords.chooseThenReopen("Games").keepingTogether) })
        #expect(!ScreenTree.labels(in: screen.view).contains { $0.contains(choose) })
        #expect(ScreenTree.nodes(in: screen.view).allSatisfy { ScreenTree.actionNamed(choose, of: $0) == nil })
        // Not the Profiles row's sentence, which names the profile to start (`ProfileNotes`, once on Home).
        #expect(!ScreenTree.labels(in: screen.view).contains { $0.contains(VirtualMachineWords.reopen(to: "Games").keepingTogether) })
        let close = try #require(ScreenTree.element(labelled: String(localized: "Dismiss"), in: screen.view))
        #expect(close.accessibilityActivate())
        #expect(home.machines.elsewhere == nil)
    }

    @Test func theIconCardGoesWithAProfileThatIsNoMoreThere() throws {
        let home = try ProfilesTestHome(["Games"])
        defer { home.remove() }
        let games = home.id("Games")
        home.machines.elsewhere = .init(app: "Maps", id: games, profile: "Games")
        home.machines.refresh()
        #expect(home.machines.elsewhere != nil)
        try FileManager.default.removeItem(
            at: VirtualMachineStore(root: home.root.appendingPathComponent("Guests")).directory(of: games))
        home.machines.refresh()
        #expect(home.machines.elsewhere == nil)
    }

    // MARK: Naming a new one

    @Test func theNameSheetSaysWhyANameCannotBeUsedAndCreateAsksToReopen() async throws {
        let home = try ProfilesTestHome(["Games"])
        defer { home.remove() }
        home.model.sheet = .profiles
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let screen = ScreenTree.host(ProfilesSheet(), model: home.model, in: lease)
        let shown = { ScreenTree.top(over: screen) }
        let create = { ScreenTree.control(labelled: "Create", in: shown().view) }
        let says = { (words: String) in ScreenTree.labels(in: shown().view).contains { $0.contains(words) } }

        home.machines.beginCreate()
        #expect(await ScreenTree.eventuallyTrue {
            says(VirtualMachineWords.tooLong) && says(ProfileWords.eachHasItsOwn) && create() != nil
        }, "labels \(ScreenTree.labels(in: shown().view))")
        #expect(create()?.accessibilityTraits.contains(.notEnabled) == true)
        home.machines.draft = "games"
        #expect(await ScreenTree.eventuallyTrue { says(VirtualMachineWords.exists) },
            "labels \(ScreenTree.labels(in: shown().view))")
        #expect(create()?.accessibilityTraits.contains(.notEnabled) == true)
        home.machines.draft = "Music"
        #expect(await ScreenTree.eventuallyTrue { create()?.accessibilityTraits.contains(.notEnabled) == false })
        #expect(create()?.accessibilityActivate() == true)

        // The sheet closes and the choice's alert comes over the Profiles sheet.
        #expect(await ScreenTree.eventuallyTrue { shown() is UIAlertController }, "over it \(shown())")
        #expect(shown().title == String(localized: "Close and reopen Andarium"))
        #expect(home.machines.nextName == "Music" && !home.machines.creating)
        screen.dismiss(animated: false)
    }

    @Test func aNameTooLongInBytesIsToldTooLongThoughTheCountIsUnderTheLimit() throws {
        let home = try ProfilesTestHome(["Games"])
        defer { home.remove() }
        let machines = home.machines
        // Seven characters of 25 bytes each: 175 bytes, where 160 is the most.
        machines.draft = String(repeating: "\u{1F468}\u{200D}\u{1F469}\u{200D}\u{1F467}\u{200D}\u{1F466}", count: 7)
        #expect(VirtualMachineName.trimmed(machines.draft).count == 7)
        #expect(machines.isDraftTooLong && machines.draftRefusal == VirtualMachineWords.tooLong && !machines.canCreate)
        machines.draft = String(repeating: "a", count: VirtualMachineName.maximumLength + 1)
        #expect(machines.isDraftTooLong)
        machines.draft = String(repeating: "a", count: VirtualMachineName.maximumLength)
        #expect(!machines.isDraftTooLong && machines.canCreate)
        machines.draft = ""
        #expect(!machines.isDraftTooLong)
        machines.draft = "games"
        #expect(!machines.isDraftTooLong && machines.draftRefusal == VirtualMachineWords.exists)
    }

    @Test func theJointKeepsItsDotWithTheWordBeforeWhereALanguageBreaksAtSpaces() {
        #expect(ProfileWords.joined("In use", "No snapshots", language: "en") == "In use\u{00A0}\u{00B7} No snapshots")
        #expect(ProfileWords.joined("In use", "No snapshots", language: "es") == "In use\u{00A0}\u{00B7} No snapshots")
        // Arabic breaks at spaces.
        #expect(
            ProfileWords.joined("قيد الاستخدام", "لا توجد لقطات", language: "ar")
                == "قيد الاستخدام\u{00A0}\u{00B7} لا توجد لقطات")
        // Chinese and Japanese break between any two characters.
        #expect(ProfileWords.joined("使用中", "无快照", language: "zh-Hans") == "使用中 \u{00B7} 无快照")
        #expect(ProfileWords.joined("使用中", "なし", language: "ja") == "使用中 \u{00B7} なし")
    }

    @Test func aCreateTheStoreRefusesSaysSoOverTheProfilesSheet() async throws {
        let home = try ProfilesTestHome()
        defer { home.remove() }
        home.model.sheet = .profiles
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let screen = ScreenTree.host(ProfilesSheet(), model: home.model, in: lease)
        let shown = { ScreenTree.top(over: screen) }
        home.machines.beginCreate()
        #expect(await ScreenTree.eventuallyTrue { shown() !== screen })
        // Made behind the list's back.
        _ = try VirtualMachineStore(root: home.root.appendingPathComponent("Guests")).create(name: "Work")
        home.machines.draft = "Work"
        home.machines.create()
        #expect(await ScreenTree.eventuallyTrue { shown() is UIAlertController }, "over it \(shown())")
        #expect(shown().title == String(localized: "The profile could not be created"))
        screen.dismiss(animated: false)
    }

    /// A choice in a dialog asks its question in an alert, which has to come
    /// up while the dialog goes.
    @Test func theDialogsOfARootAndOfAnotherSnapshotLeadToTheirAlerts() async throws {
        let home = try ProfilesTestHome(["Games"])
        defer { home.remove() }
        home.others.hold(items(1, prefix: "theirs"), of: home.id("Games"))
        home.model.sheet = .profiles
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let screen = ScreenTree.host(ProfilesSheet(), model: home.model, in: lease)
        let shown = { ScreenTree.top(over: screen) }
        // Waits for `label` on top of the sheet, then activates it.
        func tap(_ label: String, starting: Bool = false, without: String? = nil) async throws {
            let found = await ScreenTree.eventually {
                ScreenTree.nodes(in: shown().view).first {
                    let spoken = $0.accessibilityLabel ?? ""
                    return (starting ? spoken.hasPrefix(label) : spoken == label) && !(without.map(spoken.contains) ?? false)
                }
            }
            let node = try #require(found, "no \(label) in \(ScreenTree.labels(in: shown().view))")
            #expect(ScreenTree.activate(node, over: shown()), "\(label) does not act")
        }
        func alert(titled title: String) async -> Bool {
            await ScreenTree.eventuallyTrue {
                (shown() as? UIAlertController)?.preferredStyle == .alert && shown().title == title
            }
        }

        try await tap("Games, ", starting: true)
        try await tap(ProfileWords.chooseForNextStart)
        #expect(await alert(titled: String(localized: "Close and reopen Andarium")), "over it \(shown())")
        try await tap("OK")
        #expect(await ScreenTree.eventuallyTrue { shown() === screen })

        // Chosen now: back to another to delete it.
        home.machines.choose(nil)
        try await tap("Games, ", starting: true, without: VirtualMachineWords.chosenForNextStart)
        try await tap(ProfileWords.deleteProfile)
        #expect(await alert(titled: String(localized: "Delete \u{201C}Games\u{201D}?")), "over it \(shown())")
        try await tap("Cancel")
        #expect(await ScreenTree.eventuallyTrue { shown() === screen })

        let item = try #require(home.model.profiles.others[ProfileKey(id: home.id("Games"))]?.items.first)
        try await tap(SnapshotWords.title(of: item), starting: true)
        try await tap(String(localized: "Delete\u{2026}"))
        #expect(await alert(titled: ProfileWords.deleteSnapshot(item, from: "Games")), "over it \(shown())")
        try await tap("Delete")
        #expect(await ScreenTree.eventuallyTrue { !home.others.removals.isEmpty })
        screen.dismiss(animated: false)
    }

    // MARK: The screen

    @Test func theSheetDrawsTheTreesWithTheirRowsAndFooters() async throws {
        let home = try ProfilesTestHome(["Games"], snapshots: items(2, prefix: "mine"))
        defer { home.remove() }
        home.others.hold(items(4, prefix: "theirs"), of: home.id("Games"))
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let screen = ScreenTree.host(ProfilesSheet(), model: home.model, in: lease)
        let showAll = ProfileWords.showAll(4)
        // Both readings are in: the one of the profile in use and the others'.
        let rows = { (prefix: String) in
            Set(ScreenTree.labels(in: screen.view).filter { $0.hasPrefix(prefix) }).count
        }
        #expect(await ScreenTree.eventuallyTrue {
            ScreenTree.element(labelled: showAll, in: screen.view) != nil && rows("mine") == 2
        }, "labels \(ScreenTree.labels(in: screen.view))")
        let labels = ScreenTree.labels(in: screen.view)
        for expected in [
            ProfileWords.otherSnapshots(of: "Games"), ProfileWords.eachHasItsOwn, SnapshotWords.spaceLink,
        ] {
            #expect(labels.contains(expected), "missing \(expected) in \(labels)")
        }
        // The profile in use comes first, and its root is a heading.
        let roots = ScreenTree.nodes(in: screen.view).filter { $0.accessibilityTraits.contains(.header) }
            .compactMap(\.accessibilityLabel)
        #expect(roots.first { $0.hasPrefix(VirtualMachineWords.defaultName) }?.contains(VirtualMachineWords.inUse) == true,
            "headings \(roots)")
        #expect(roots.contains("Games, 4 snapshots"), "headings \(roots)")
        // Folded: one of the other profile's four, then all of them.
        #expect(rows("theirs") == 1, "labels \(labels)")
        let button = try #require(ScreenTree.element(labelled: showAll, in: screen.view))
        #expect(button.accessibilityActivate())
        // A list taller than its window draws only the rows near it (a folding iPhone's cover is shorter than
        // this sheet), so the four are gathered a page at a time.
        var theirs = Set<String>()
        #expect(await ScreenTree.eventuallyTrue {
            theirs.formUnion(ScreenTree.labels(in: screen.view).filter { $0.hasPrefix("theirs") })
            if theirs.count < 4 { _ = ScreenTree.scrollAPage(in: screen.view) }
            return theirs.count == 4
        }, "rows \(theirs)")
    }
}
