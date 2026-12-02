// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation

/// Reads that cannot take more memory than they are given, for the files the
/// application keeps of a session.
enum BoundedFile {
    /// The first `limit + 1` bytes of the file at `url`, or fewer when it is
    /// shorter, so that a caller can tell a file of exactly `limit` bytes from
    /// a longer one; nil when it cannot be opened.
    static func read(_ url: URL, limit: Int) -> Data? {
        guard let handle = try? FileHandle(forReadingFrom: url) else { return nil }
        defer { try? handle.close() }
        return (try? handle.read(upToCount: limit + 1)) ?? Data()
    }

    /// `read`, for a file that must be a regular file and nothing the person or
    /// another program put in its place: the name is opened without waiting
    /// for a writer (a pipe at the name is not waited for) and without
    /// following a link, and only what is a regular file is read. Nil for a
    /// link, a pipe, a directory, a device, a name that is absent and a file
    /// that cannot be read.
    static func readRegular(_ url: URL, limit: Int) -> Data? {
        let descriptor = open(url.path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC)
        guard descriptor >= 0 else { return nil }
        defer { close(descriptor) }
        var details = stat()
        guard fstat(descriptor, &details) == 0, (details.st_mode & mode_t(S_IFMT)) == mode_t(S_IFREG) else { return nil }
        var data = Data()
        var buffer = [UInt8](repeating: 0, count: 4096)
        while data.count <= limit {
            let wanted = min(buffer.count, limit + 1 - data.count)
            let count = buffer.withUnsafeMutableBytes { Darwin.read(descriptor, $0.baseAddress, wanted) }
            if count < 0 {
                if errno == EINTR { continue }
                return nil
            }
            if count == 0 { break }
            data.append(contentsOf: buffer.prefix(count))
        }
        return data
    }

    /// The first `limit` bytes of the file as text; a cut that falls inside a
    /// character, and any byte that is not text, becomes U+FFFD.
    static func text(_ url: URL, limit: Int) -> String? {
        read(url, limit: limit).map { String(decoding: $0.prefix(limit), as: UTF8.self) }
    }

    /// The first `limit` bytes of `text` as UTF-8, cut at a character, so that
    /// replacing bytes that were not text, or redacting a path, cannot take a
    /// copy past the bound it was read under.
    static func capped(_ text: String, to limit: Int) -> Data {
        var bytes = Data(text.utf8)
        guard bytes.count > limit else { return bytes }
        bytes = bytes.prefix(limit)
        // Drop a character cut in two.
        while !bytes.isEmpty, String(data: bytes, encoding: .utf8) == nil { bytes.removeLast() }
        return bytes
    }
}
