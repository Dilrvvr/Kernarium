// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

/// The glyphs the application draws are public SF Symbols or images of its own asset catalog. SF Symbols has a
/// private glyph for Bluetooth; the Bluetooth row draws its own mark (`BluetoothMark.imageset`) instead.
@Suite struct SymbolNamesTests {
    @Test func noSourceNamesABluetoothSymbol() throws {
        var root = URL(fileURLWithPath: #filePath)
        for _ in 0..<5 { root.deleteLastPathComponent() }
        let sources = root.appending(path: "Andarium/Andarium")
        let files = try #require(FileManager.default.enumerator(at: sources, includingPropertiesForKeys: nil))
            .compactMap { $0 as? URL }.filter { $0.pathExtension == "swift" }
        // A name given to a symbol parameter, or kept in a constant called symbol.
        let patterns = try [
            #"(?:systemName|systemImage|symbol)\s*:\s*"([^"]*)""#,
            #"\w*[sS]ymbol\w*\s*=\s*"([^"]*)""#,
        ].map { try NSRegularExpression(pattern: $0) }
        var names: [String] = []
        for file in files {
            let text = try String(contentsOf: file, encoding: .utf8)
            for pattern in patterns {
                for match in pattern.matches(in: text, range: NSRange(text.startIndex..., in: text)) {
                    if let range = Range(match.range(at: 1), in: text) { names.append(String(text[range])) }
                }
            }
        }
        #expect(names.count > 20, "the scan found \(names.count) symbol names")
        #expect(names.contains("mic.fill"))
        for symbol in names { #expect(!symbol.lowercased().contains("bluetooth"), "\(symbol) is a Bluetooth symbol") }
    }
}
