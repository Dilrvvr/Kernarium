// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The last lines the host's half of Android's sensor wrote (`BiometricHostEnvironment.trace`), with their times, for
/// a bug report: event names, numbers and reasons only.
public struct BiometricReport: Sendable {
    /// The entry's name in the report's archive.
    public static let name = "andarium/face-id.txt"
    static let capacity = 40

    private var lines: [(at: Date, text: String)] = []

    public init() {}

    /// A line that only repeats the one before it (a layout that changed nothing) is left out.
    public mutating func add(_ text: String, at date: Date = Date()) {
        guard text != lines.last?.text else { return }
        if lines.count == Self.capacity { lines.removeFirst() }
        lines.append((date, text))
    }

    /// Nothing where the sensor was never used. The times are written as Android's log writes them.
    public func entry(timeZone: TimeZone = .current) -> BugReportArchive.Entry? {
        guard !lines.isEmpty else { return nil }
        let stamp = DateFormatter()
        stamp.locale = Locale(identifier: "en_US_POSIX")
        stamp.timeZone = timeZone
        stamp.dateFormat = "MM-dd HH:mm:ss.SSS"
        let text = lines.map { "\(stamp.string(from: $0.at)) \($0.text)\n" }.joined()
        return .init(name: Self.name, data: Data(text.utf8))
    }
}
