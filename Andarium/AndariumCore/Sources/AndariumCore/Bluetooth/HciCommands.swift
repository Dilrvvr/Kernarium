// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What the controller does for a command it handles. The controller's
/// `execute` switches over these; the table below names each opcode's.
enum HciAction: Sendable {
    case reset, setEventMask, setEventMaskPage2, leSetEventMask
    case writeLEHostSupport, writeSimplePairing, writeSecureConnectionsHost
    case readLocalVersion, readLocalCommands, readLocalFeatures, readLocalExtendedFeatures
    case readBufferSize, readBDADDR, leReadBufferSize, leReadFeatures, leReadStates
    case leReadAcceptListSize, leReadAdvertisingTxPower, leRand
    case writeLocalName, readLocalName, writeClassOfDevice, readClassOfDevice
    case writePageTimeout, readPageTimeout, writeScanEnable, readScanEnable
    /// Valid parameters are accepted and have no effect: BR/EDR settings, the
    /// extended inquiry response, the default link policy, event filters, voice
    /// setting, authentication enable, PIN type, host buffer size and flow
    /// control (the controller has no BR/EDR and asks for no host flow control).
    case acceptAndIgnore
    case deleteStoredLinkKey, hostNumberOfCompletedPackets
    case leSetRandomAddress, leSetHostChannelClassification
    case leSetAdvertisingParameters, leSetAdvertisingData, leSetScanResponseData, leSetAdvertisingEnable
    case leSetScanParameters, leSetScanEnable
    case leClearAcceptList, leAddAcceptList, leRemoveAcceptList
    case leCreateConnection, leCreateConnectionCancel
    case disconnect, leConnectionUpdate, leReadRemoteFeatures, readRemoteVersion, readRSSI, leStartEncryption
    case inquiry, inquiryCancel, createConnection, createConnectionCancel
    case remoteNameRequest, remoteNameRequestCancel
    /// A setting of a BR/EDR link: no such link exists.
    case perLinkRefused
}

/// A command the controller handles: its opcode, how it is answered, the
/// parameters it needs and where the Supported Commands bitmap lists it.
public struct HciCommandSpec: Sendable {
    public enum Answer: Sendable {
        /// Command Complete, whose return parameters are `returnLength` bytes
        /// with the status first.
        case complete(returnLength: Int)
        /// Command Status, and the event that follows it.
        case status
    }

    public var opcode: UInt16
    public var name: String
    public var answer: Answer
    /// The fixed parameters: a shorter command is answered with status 0x12.
    public var minimumParameters: Int
    /// The octet and bit of the opcode in Read Local Supported Commands, or nil
    /// for a command the controller answers and does not list.
    public var supported: (octet: Int, bit: Int)?
    let action: HciAction
}

/// The commands the controller handles (Core Specification, Volume 4 Part E,
/// sections 7.1 to 7.8): every one the Android stack sends to start, scan,
/// connect and stop, and the few it may send on the way. The Supported
/// Commands bitmap is generated from this table, so the two cannot drift.
public enum HciCommandTable {
    private static func complete(
        _ opcode: UInt16, _ name: String, _ action: HciAction, params: Int = 0, returns: Int = 1, bit: (Int, Int)?
    ) -> HciCommandSpec {
        HciCommandSpec(
            opcode: opcode, name: name, answer: .complete(returnLength: returns), minimumParameters: params,
            supported: bit.map { (octet: $0.0, bit: $0.1) }, action: action)
    }

    private static func status(
        _ opcode: UInt16, _ name: String, _ action: HciAction, params: Int, bit: (Int, Int)?
    ) -> HciCommandSpec {
        HciCommandSpec(
            opcode: opcode, name: name, answer: .status, minimumParameters: params,
            supported: bit.map { (octet: $0.0, bit: $0.1) }, action: action)
    }

    public static let specs: [HciCommandSpec] = [
        // Link control (OGF 1)
        status(0x0401, "Inquiry", .inquiry, params: 5, bit: (0, 0)),
        complete(0x0402, "Inquiry Cancel", .inquiryCancel, bit: (0, 1)),
        status(0x0405, "Create Connection", .createConnection, params: 13, bit: (0, 4)),
        status(0x0406, "Disconnect", .disconnect, params: 3, bit: (0, 5)),
        complete(0x0408, "Create Connection Cancel", .createConnectionCancel, params: 6, returns: 7, bit: (0, 7)),
        status(0x0419, "Remote Name Request", .remoteNameRequest, params: 10, bit: (2, 3)),
        complete(0x041a, "Remote Name Request Cancel", .remoteNameRequestCancel, params: 6, returns: 7, bit: (2, 4)),
        status(0x041d, "Read Remote Version Information", .readRemoteVersion, params: 2, bit: (2, 7)),
        // Link policy (OGF 2)
        complete(0x080d, "Write Link Policy Settings", .perLinkRefused, params: 4, returns: 3, bit: (5, 2)),
        complete(0x080f, "Write Default Link Policy Settings", .acceptAndIgnore, params: 2, bit: (5, 4)),
        // Controller and baseband (OGF 3)
        complete(0x0c01, "Set Event Mask", .setEventMask, params: 8, bit: (5, 6)),
        complete(0x0c03, "Reset", .reset, bit: (5, 7)),
        complete(0x0c05, "Set Event Filter", .acceptAndIgnore, params: 1, bit: (6, 0)),
        complete(0x0c0a, "Write PIN Type", .acceptAndIgnore, params: 1, bit: (6, 3)),
        complete(0x0c12, "Delete Stored Link Key", .deleteStoredLinkKey, params: 7, returns: 3, bit: (6, 7)),
        complete(0x0c13, "Write Local Name", .writeLocalName, params: 248, bit: (7, 0)),
        complete(0x0c14, "Read Local Name", .readLocalName, returns: 249, bit: (7, 1)),
        complete(0x0c17, "Read Page Timeout", .readPageTimeout, returns: 3, bit: (7, 4)),
        complete(0x0c18, "Write Page Timeout", .writePageTimeout, params: 2, bit: (7, 5)),
        complete(0x0c19, "Read Scan Enable", .readScanEnable, returns: 2, bit: (7, 6)),
        complete(0x0c1a, "Write Scan Enable", .writeScanEnable, params: 1, bit: (7, 7)),
        complete(0x0c1c, "Write Page Scan Activity", .acceptAndIgnore, params: 4, bit: (8, 1)),
        complete(0x0c1e, "Write Inquiry Scan Activity", .acceptAndIgnore, params: 4, bit: (8, 3)),
        complete(0x0c20, "Write Authentication Enable", .acceptAndIgnore, params: 1, bit: (8, 5)),
        complete(0x0c23, "Read Class of Device", .readClassOfDevice, returns: 4, bit: (9, 0)),
        complete(0x0c24, "Write Class of Device", .writeClassOfDevice, params: 3, bit: (9, 1)),
        complete(0x0c26, "Write Voice Setting", .acceptAndIgnore, params: 2, bit: (9, 3)),
        complete(0x0c28, "Write Automatic Flush Timeout", .perLinkRefused, params: 4, returns: 3, bit: (9, 5)),
        complete(0x0c31, "Set Controller To Host Flow Control", .acceptAndIgnore, params: 1, bit: (10, 5)),
        complete(0x0c33, "Host Buffer Size", .acceptAndIgnore, params: 7, bit: (10, 6)),
        complete(0x0c35, "Host Number Of Completed Packets", .hostNumberOfCompletedPackets, params: 1, bit: (10, 7)),
        complete(0x0c37, "Write Link Supervision Timeout", .perLinkRefused, params: 4, returns: 3, bit: (11, 1)),
        complete(0x0c3a, "Write Current IAC LAP", .acceptAndIgnore, params: 1, bit: (11, 4)),
        complete(0x0c43, "Write Inquiry Scan Type", .acceptAndIgnore, params: 1, bit: (12, 5)),
        complete(0x0c45, "Write Inquiry Mode", .acceptAndIgnore, params: 1, bit: (12, 7)),
        complete(0x0c47, "Write Page Scan Type", .acceptAndIgnore, params: 1, bit: (13, 1)),
        complete(0x0c52, "Write Extended Inquiry Response", .acceptAndIgnore, params: 241, bit: (17, 1)),
        complete(0x0c56, "Write Simple Pairing Mode", .writeSimplePairing, params: 1, bit: (17, 6)),
        complete(0x0c63, "Set Event Mask Page 2", .setEventMaskPage2, params: 8, bit: (22, 2)),
        complete(0x0c6d, "Write LE Host Support", .writeLEHostSupport, params: 2, bit: (24, 6)),
        // The controller has no Secure Connections: it answers, and does not list the command.
        complete(0x0c7a, "Write Secure Connections Host Support", .writeSecureConnectionsHost, params: 1, bit: nil),
        // Informational (OGF 4)
        complete(0x1001, "Read Local Version Information", .readLocalVersion, returns: 9, bit: (14, 3)),
        // No bit of its own: the command that reads the bitmap.
        complete(0x1002, "Read Local Supported Commands", .readLocalCommands, returns: 65, bit: nil),
        complete(0x1003, "Read Local Supported Features", .readLocalFeatures, returns: 9, bit: (14, 5)),
        complete(0x1004, "Read Local Extended Features", .readLocalExtendedFeatures, params: 1, returns: 11, bit: (14, 6)),
        complete(0x1005, "Read Buffer Size", .readBufferSize, returns: 8, bit: (14, 7)),
        complete(0x1009, "Read BD_ADDR", .readBDADDR, returns: 7, bit: (15, 1)),
        // Status (OGF 5)
        complete(0x1405, "Read RSSI", .readRSSI, params: 2, returns: 4, bit: (15, 5)),
        // LE (OGF 8)
        complete(0x2001, "LE Set Event Mask", .leSetEventMask, params: 8, bit: (25, 0)),
        complete(0x2002, "LE Read Buffer Size [v1]", .leReadBufferSize, returns: 4, bit: (25, 1)),
        complete(0x2003, "LE Read Local Supported Features", .leReadFeatures, returns: 9, bit: (25, 2)),
        complete(0x2005, "LE Set Random Address", .leSetRandomAddress, params: 6, bit: (25, 4)),
        complete(0x2006, "LE Set Advertising Parameters", .leSetAdvertisingParameters, params: 15, bit: (25, 5)),
        complete(0x2007, "LE Read Advertising Physical Channel Tx Power", .leReadAdvertisingTxPower, returns: 2, bit: (25, 6)),
        complete(0x2008, "LE Set Advertising Data", .leSetAdvertisingData, params: 32, bit: (25, 7)),
        complete(0x2009, "LE Set Scan Response Data", .leSetScanResponseData, params: 32, bit: (26, 0)),
        complete(0x200a, "LE Set Advertising Enable", .leSetAdvertisingEnable, params: 1, bit: (26, 1)),
        complete(0x200b, "LE Set Scan Parameters", .leSetScanParameters, params: 7, bit: (26, 2)),
        complete(0x200c, "LE Set Scan Enable", .leSetScanEnable, params: 2, bit: (26, 3)),
        status(0x200d, "LE Create Connection", .leCreateConnection, params: 25, bit: (26, 4)),
        complete(0x200e, "LE Create Connection Cancel", .leCreateConnectionCancel, bit: (26, 5)),
        complete(0x200f, "LE Read Filter Accept List Size", .leReadAcceptListSize, returns: 2, bit: (26, 6)),
        complete(0x2010, "LE Clear Filter Accept List", .leClearAcceptList, bit: (26, 7)),
        complete(0x2011, "LE Add Device To Filter Accept List", .leAddAcceptList, params: 7, bit: (27, 0)),
        complete(0x2012, "LE Remove Device From Filter Accept List", .leRemoveAcceptList, params: 7, bit: (27, 1)),
        status(0x2013, "LE Connection Update", .leConnectionUpdate, params: 14, bit: (27, 2)),
        complete(0x2014, "LE Set Host Channel Classification", .leSetHostChannelClassification, params: 5, bit: (27, 3)),
        status(0x2016, "LE Read Remote Features", .leReadRemoteFeatures, params: 2, bit: (27, 5)),
        complete(0x2018, "LE Rand", .leRand, returns: 9, bit: (27, 7)),
        status(0x2019, "LE Start Encryption", .leStartEncryption, params: 28, bit: (28, 0)),
        complete(0x201c, "LE Read Supported States", .leReadStates, returns: 9, bit: (28, 3)),
    ]

    static let byOpcode: [UInt16: HciCommandSpec] = Dictionary(uniqueKeysWithValues: specs.map { ($0.opcode, $0) })

    /// The 64-octet Supported Commands bitmap: one bit for each handled
    /// command that has one.
    public static let supportedBitmap: [UInt8] = {
        var bitmap = [UInt8](repeating: 0, count: 64)
        for spec in specs {
            if let position = spec.supported { bitmap[position.octet] |= 1 << UInt8(position.bit) }
        }
        return bitmap
    }()

    /// The opcodes whose response in the stack's own packet definitions is a
    /// Command Status (the 56 of them, whose result comes in a later event). A
    /// typed sender of one of these aborts on any other answer type, and a
    /// sender of any other opcode expects Command Complete. Vendor commands
    /// (OGF 0x3F) are answered by Command Status too; see `answersWithStatus`.
    static let statusOpcodes: Set<UInt16> = [
        // Link control
        0x0291, 0x0401, 0x0405, 0x0406, 0x0407, 0x0409, 0x040a, 0x040f, 0x0411, 0x0413, 0x0415, 0x0417, 0x0419,
        0x041b, 0x041c, 0x041d, 0x041f, 0x0428, 0x0429, 0x042a, 0x043d, 0x043e,
        // Link policy
        0x0801, 0x0803, 0x0804, 0x0805, 0x0806, 0x0807, 0x080b, 0x0810,
        // Controller and baseband: Refresh Encryption Key, Enhanced Flush
        0x0c53, 0x0c5f,
        // LE
        0x200d, 0x2013, 0x2016, 0x2019, 0x2025, 0x2026, 0x2032, 0x2043, 0x2044, 0x205e, 0x2064, 0x2066, 0x2068,
        0x206a, 0x206b, 0x206d, 0x2077, 0x207e, 0x208a, 0x208c, 0x208e, 0x2090, 0x2094, 0x2096,
    ]

    /// Whether an opcode the controller does not handle is answered with
    /// Command Status (0x01, Unknown HCI Command) instead of Command Complete.
    public static func answersWithStatus(_ opcode: UInt16) -> Bool {
        opcode >> 10 == 0x3f || statusOpcodes.contains(opcode)
    }
}
