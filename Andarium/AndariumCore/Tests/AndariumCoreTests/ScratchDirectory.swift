// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// A directory under the temporary directory that goes with its owner, on the
/// pass and on the fail path alike. A fixture that builds one for every test
/// (a rig, a controller's fake) keeps it as a member, so the directory lives
/// as long as the fixture does and is removed when the test lets it go.
///
/// A test whose objects reference each other in a cycle never lets its
/// fixture go, so every directory that is still alive when the process ends
/// is removed then. A process that is killed leaves only the ones alive at
/// that moment.
final class ScratchDirectory: Sendable {
    let url: URL

    /// A fresh directory named `prefix` and a UUID.
    init(_ prefix: String) throws {
        url = FileManager.default.temporaryDirectory
            .appendingPathComponent("\(prefix)\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: url, withIntermediateDirectories: true)
        Registry.shared.add(url)
    }

    deinit {
        try? FileManager.default.removeItem(at: url)
        Registry.shared.remove(url)
    }

    /// The directories alive now; the first one registers the sweep at exit.
    private final class Registry: @unchecked Sendable {
        static let shared = Registry()

        private let lock = NSLock()
        private var alive: Set<URL> = []

        private init() {
            atexit { Registry.shared.sweep() }
        }

        func add(_ url: URL) { lock.withLock { _ = alive.insert(url) } }
        func remove(_ url: URL) { lock.withLock { _ = alive.remove(url) } }

        func sweep() {
            for url in lock.withLock({ alive }) { try? FileManager.default.removeItem(at: url) }
        }
    }
}
