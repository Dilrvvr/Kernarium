// SPDX-License-Identifier: GPL-2.0-or-later

/// A guest process that holds graphics memory, as the runtime reports it.
public struct GraphicsHolder: Equatable, Sendable {
    /// The guest process; 0 for a context whose creator the host cannot tell.
    public var pid: UInt32
    public var contexts: UInt32
    /// What the process's graphics contexts hold of the host GPU's memory.
    public var bytes: UInt64
    /// How long its most recently active context has run no command.
    public var idle: Duration
    /// The process's command name, or an unnamed context's debug name.
    public var name: String

    public init(pid: UInt32, contexts: UInt32 = 1, bytes: UInt64, idle: Duration, name: String) {
        self.pid = pid
        self.contexts = contexts
        self.bytes = bytes
        self.idle = idle
        self.name = name
    }
}

/// The guest's graphics memory budget and who holds it, at one instant.
public struct GraphicsMemoryReading: Equatable, Sendable {
    /// The device memory budget; 0 while the host has none.
    public var budgetBytes: UInt64
    /// What the host process holds against it, memory the drivers keep for
    /// reuse included.
    public var usageBytes: UInt64
    /// What the guest's contexts hold of that, named or not.
    public var contextBytes: UInt64
    /// The refusals the guest was answered with, since its display was made.
    public var refusals: UInt64
    /// Whether the guest's own low-memory killer asks the host for the budget's
    /// holders and ends them itself.
    public var guestReclaims: Bool
    /// The holders that are quiet and large enough to be asked for, largest
    /// first.
    public var holders: [GraphicsHolder]

    public init(
        budgetBytes: UInt64, usageBytes: UInt64, contextBytes: UInt64, refusals: UInt64 = 0,
        guestReclaims: Bool = false, holders: [GraphicsHolder] = []
    ) {
        self.budgetBytes = budgetBytes
        self.usageBytes = usageBytes
        self.contextBytes = contextBytes
        self.refusals = refusals
        self.guestReclaims = guestReclaims
        self.holders = holders
    }
}
