// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

public enum StartMode: String, Hashable, Codable, Sendable {
    case normal, recovery
}

/// Why a start takes as long as it does. An update is a normal start of a
/// newer Android; the instance on disk decides which a start is
/// (`StartPlan`).
public enum BootKind: Hashable, Sendable {
    case normal, firstStart, upgrade, recovery, restart
}

/// The guest of a virtual machine: Android's data with the processors, memory
/// and capacity it runs with.
public struct Guest: Equatable, Codable, Sendable {
    public var cores: Int
    public var memoryMiB: Int
    public var capacityGiB: Int
    /// A larger capacity that applies when the guest next starts. It exists
    /// only on Home: a start applies it as it is handed to the runtime
    /// (`applyPendingGrowth`).
    public var pendingCapacityGiB: Int?
    public var microphone: Bool
    /// The person's choice to share this device's cameras with the guest, read
    /// when the guest starts and never during a run (`CameraSession`). Off for
    /// a new guest and for one stored before the switch existed.
    public var camera: Bool
    /// The person's choice to share this device's location with the guest's
    /// GNSS receiver. Off for a new guest and for one stored before the
    /// switch existed.
    public var location: Bool
    /// The person's choice to copy text between the guest's clipboard and this
    /// device's, read when the guest starts and never during a run, and only
    /// where automatic sync is offered (`ClipboardFeature`). Off for a new guest and for one stored before the
    /// switch existed.
    public var clipboard: Bool
    /// The person's choice to let Android ask for a fingerprint and have this
    /// device's Face ID answer, read when the guest starts and never during a
    /// run, and only for an image that carries the sensor
    /// (`ReleaseBootOptions.biometric`). Off for a new guest and for one
    /// stored before the switch existed.
    public var faceID: Bool
    /// The person's choice to let the guest play its haptics (Android's
    /// vibrator and haptic feedback) on this device's Taptic Engine. On for
    /// a new guest and for one stored before the switch existed. A game
    /// controller's rumble is the controller's and not governed by it.
    public var haptics: Bool
    /// The person's choice to start Android with root (Magisk), and what the
    /// application keeps beside it (`RootState`). Off for a new guest and for
    /// one stored before the switch existed.
    public var root = RootState()
    /// Whether iCloud and computer backups include the guest's files. Off by
    /// default: the guest is several GiB that Android can set up again.
    public var includeInBackups: Bool
    /// What Android does when Andarium leaves the foreground. Keeps media
    /// playing for a new guest and for one stored before the choice existed.
    public var background: BackgroundMode
    /// The forwards from a port on this device into a port in Android
    /// (`PortForward`), at most 16 and in the order the person made them.
    public var portForwards: [PortForward]
    /// The switch for all of them. On for a new guest and for one stored before
    /// the feature existed; a record that has the list and not the switch reads
    /// off (`PortForwardRecord`).
    public var portForwardingOn: Bool
    /// What the guest remembers of Android's screen reader
    /// (`ScreenReaderChoices`): nothing for a new guest and for one stored
    /// before the card could be declined for good.
    public var screenReader = ScreenReaderChoices()
    /// Whether ADB over network turns itself on at every boot of Android once
    /// USB debugging is on. Off for a new guest and for one stored before the
    /// choice existed.
    public var keepAdbOverNetwork = false
    /// Whether Android's apps find devices on the local network: the guest's
    /// multicast DNS questions about the service types the application lists
    /// are answered. Off for a new guest and for one stored before the choice
    /// existed.
    public var localDiscovery = false

    // Measured when the guest is loaded; never stored.

    /// Data the guest has written: the space its storage occupies.
    public var usedBytes: UInt64 = 0

    private enum CodingKeys: String, CodingKey {
        case cores, memoryMiB, capacityGiB, pendingCapacityGiB, microphone
        case includeInBackups, location, haptics, camera, root, background, clipboard, faceID
        case portForwards, portForwardingOn, screenReader, keepAdbOverNetwork, localDiscovery
    }

    public init(
        cores: Int, memoryMiB: Int, capacityGiB: Int, pendingCapacityGiB: Int? = nil,
        microphone: Bool = false, includeInBackups: Bool = false,
        location: Bool = false, haptics: Bool = true, camera: Bool = false, root: RootState = RootState(),
        background: BackgroundMode = .default, clipboard: Bool = false, faceID: Bool = false,
        portForwards: [PortForward] = [], portForwardingOn: Bool = true, screenReader: ScreenReaderChoices = ScreenReaderChoices(),
        usedBytes: UInt64 = 0
    ) {
        self.cores = cores
        self.memoryMiB = memoryMiB
        self.capacityGiB = capacityGiB
        self.pendingCapacityGiB = pendingCapacityGiB
        self.microphone = microphone
        self.location = location
        self.clipboard = clipboard
        self.faceID = faceID
        self.haptics = haptics
        self.camera = camera
        self.root = root
        self.includeInBackups = includeInBackups
        self.background = background
        self.portForwards = portForwards
        self.portForwardingOn = portForwardingOn
        self.screenReader = screenReader
        self.usedBytes = usedBytes
    }

    public init(from decoder: Decoder) throws {
        let values = try decoder.container(keyedBy: CodingKeys.self)
        cores = try values.decode(Int.self, forKey: .cores)
        memoryMiB = try values.decode(Int.self, forKey: .memoryMiB)
        capacityGiB = try values.decode(Int.self, forKey: .capacityGiB)
        pendingCapacityGiB = try values.decodeIfPresent(Int.self, forKey: .pendingCapacityGiB)
        microphone = try values.decode(Bool.self, forKey: .microphone)
        location = try values.decodeIfPresent(Bool.self, forKey: .location) ?? false
        clipboard = try values.decodeIfPresent(Bool.self, forKey: .clipboard) ?? false
        // A value of another kind is no choice: it reads off.
        faceID = (try? values.decodeIfPresent(Bool.self, forKey: .faceID)) ?? false
        includeInBackups = try values.decode(Bool.self, forKey: .includeInBackups)
        haptics = try values.decodeIfPresent(Bool.self, forKey: .haptics) ?? true
        camera = try values.decodeIfPresent(Bool.self, forKey: .camera) ?? false
        root = try values.decodeIfPresent(RootState.self, forKey: .root) ?? RootState()
        // A stored value of another kind, or a mode this version does not
        // know, is no choice: the guest takes the default rather than fail to
        // load.
        background = (try? values.decodeIfPresent(BackgroundMode.self, forKey: .background)) ?? .default
        // The forwards are read entry by entry and the switch for all by its own
        // rule: neither key can fail the guest's load (`PortForwardRecord`).
        let entries = (try? values.decodeIfPresent([PortForwardRecord.Entry].self, forKey: .portForwards)) ?? nil
        var switchValue: Bool?
        if values.contains(.portForwardingOn) {
            switchValue = (try? values.decode(Bool.self, forKey: .portForwardingOn)) ?? false
        }
        (portForwards, portForwardingOn) = PortForwardRecord.resolve(
            entries: (entries ?? []).map(\.forward), listKeyPresent: values.contains(.portForwards), switchValue: switchValue)
        screenReader = (try? values.decodeIfPresent(ScreenReaderChoices.self, forKey: .screenReader)) ?? ScreenReaderChoices()
        keepAdbOverNetwork = (try? values.decodeIfPresent(Bool.self, forKey: .keepAdbOverNetwork)) ?? false
        localDiscovery = (try? values.decodeIfPresent(Bool.self, forKey: .localDiscovery)) ?? false
    }

    public var usedGiB: Double { Double(usedBytes) / Double(Limits.bytesPerGiB) }

    /// The capacity the next start runs with.
    public var effectiveCapacityGiB: Int { pendingCapacityGiB ?? capacityGiB }

    /// That capacity in bytes, for screens that state sizes beside the host's
    /// own figures.
    public var effectiveCapacityBytes: UInt64 { UInt64(max(effectiveCapacityGiB, 0)) * Limits.bytesPerGiB }

    /// What is left of the current capacity, never below zero.
    public var freeBytes: UInt64 {
        let capacity = UInt64(max(capacityGiB, 0)) * Limits.bytesPerGiB
        return capacity > usedBytes ? capacity - usedBytes : 0
    }

    /// Storage only grows, up to the largest capacity there is.
    public var canGrow: Bool { effectiveCapacityGiB < Limits.capacityRangeGiB.upperBound }

    /// Resize: storage only grows, and the growth waits for the next start.
    /// Choosing the current capacity again cancels a growth not yet applied;
    /// once a start has been handed to the runtime the growth is applied and
    /// there is nothing left to cancel.
    /// `maximum` is the largest the carried system accepts, when that is
    /// below the range's.
    public mutating func setCapacity(_ value: Int, maximum: Int = Limits.capacityRangeGiB.upperBound) {
        let value = min(max(value, capacityGiB), min(maximum, Limits.capacityRangeGiB.upperBound))
        pendingCapacityGiB = value > capacityGiB ? value : nil
    }

    /// A start is handed to the runtime, which grows the data disk to the
    /// capacity the start carries, whatever the boot kind and however the
    /// start ends. The growth applies here, so the capacity the guest records
    /// is never below its disk's. Returns the capacity it grew from, or nil
    /// when nothing was pending.
    @discardableResult
    public mutating func applyPendingGrowth() -> Int? {
        guard let pending = pendingCapacityGiB else { return nil }
        let before = capacityGiB
        capacityGiB = pending
        pendingCapacityGiB = nil
        return before
    }

    /// The same choices with nothing in it: what Android's own factory reset
    /// leaves behind.
    public var erased: Guest {
        var guest = self
        guest.capacityGiB = effectiveCapacityGiB
        guest.pendingCapacityGiB = nil
        guest.usedBytes = 0
        // The data held the Magisk app and what it was given: the choice stays
        // and the application's memory of them goes.
        guest.root.attention = nil
        guest.root.dataDiskReplaced()
        // The data held the screen reader the person installed: the choices
        // about it go with it.
        guest.screenReader = ScreenReaderChoices()
        // USB debugging is off again in a new Android.
        guest.keepAdbOverNetwork = false
        return guest
    }

    /// A new guest with the host's choices, so setting one up asks for neither:
    /// every vCPU the host offers (its processors, at most the count the
    /// memory budget is measured for), the default memory at that count, the
    /// default capacity.
    public static func fresh(on host: HostDevice) -> Guest {
        Guest(
            cores: host.processorCount,
            memoryMiB: host.memory.defaultMemoryMiB(vCPUs: host.processorCount),
            capacityGiB: Limits.defaultCapacityGiB
        )
    }

    /// The processor ruler's choice. Each added vCPU holds more of the
    /// process's memory, so raising the count takes memory above the new
    /// bound down to it; lowering the count leaves memory as it is.
    public mutating func setCores(_ count: Int, on host: HostDevice) {
        let raised = count > cores
        cores = count
        if raised { memoryMiB = min(memoryMiB, host.memory.maximumMiB(vCPUs: count)) }
    }

    /// The memory this guest loads with: a stored size below the minimum or
    /// above the bound of its vCPU count, or off the steps, comes to the
    /// nearest allowed size. A stored size of zero is none (a guest set up
    /// where no size could start, `TwoDiskStorage.save`) and takes the host's
    /// default for its vCPU count; where no size can start, zero.
    public func memoryWithinBound(on host: HostDevice) -> Guest {
        var guest = self
        let size = memoryMiB > 0 ? memoryMiB : host.memory.defaultMemoryMiB(vCPUs: cores)
        guest.memoryMiB = host.memory.clamped(size, vCPUs: cores)
        return guest
    }
}
