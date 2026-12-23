// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Network

/// The page with one Copy button, for the guided setup's first paste where nothing was copied: text copied in
/// Safari's view counts as another application's, so reading it makes iOS ask, and only then has Settings the row
/// "Paste from Other Apps". No copy made by the application, its share sheet or a web view of its own does that.
public enum ClipboardCopyPage {
    /// What the button copies, and the page's title: a name, not translated.
    public static let word = "Andarium"

    /// The page in `language`: one line and the button, in the sheet's colors, and no script but the button's.
    public static func html(line: String, button: String, language: String) -> String {
        let rightToLeft = Locale.Language(identifier: language).characterDirection == .rightToLeft
        return """
            <!doctype html><html lang="\(escaped(language))" dir="\(rightToLeft ? "rtl" : "ltr")"><meta charset="utf-8">
            <meta name="viewport" content="width=device-width, initial-scale=1, viewport-fit=cover">
            <meta name="color-scheme" content="light dark"><title>\(word)</title>
            <style>
            :root { --page: #ffffff; --accent: #1A7C78 }
            @media (prefers-color-scheme: dark) { :root { --page: #1c1c1e; --accent: #24948F } }
            body { font: -apple-system-body; background: var(--page); margin: 0; min-height: 80vh; display: flex;
              flex-direction: column; align-items: center; justify-content: center; gap: 28px; padding: 0 28px }
            h1 { font: -apple-system-title2; font-weight: 700; text-align: center; margin: 0; max-width: 22em }
            button { font: -apple-system-headline; color: #fff; background: var(--accent); border: 0;
              border-radius: 999px; min-height: 54px; width: 100%; max-width: 440px }
            </style>
            <h1>\(escaped(line))</h1>
            <button onclick="navigator.clipboard.writeText('\(word)')">\(escaped(button))</button></html>
            """
    }

    private static func escaped(_ text: String) -> String {
        text.replacingOccurrences(of: "&", with: "&amp;").replacingOccurrences(of: "<", with: "&lt;")
            .replacingOccurrences(of: ">", with: "&gt;").replacingOccurrences(of: "\"", with: "&quot;")
    }

    /// The most a request may take.
    static let requestLimit = 8192

    /// What a request gets, or nil while it is not whole. Only a GET of `path` made to this server's own address,
    /// from no other origin, gets the page.
    static func answer(to request: Data, port: UInt16, path: String, page: Data) -> Data? {
        guard request.count <= requestLimit else { return reply("431 Request Header Fields Too Large") }
        guard let end = request.range(of: Data("\r\n\r\n".utf8)) else { return nil }
        guard let head = String(data: request[request.startIndex..<end.lowerBound], encoding: .utf8) else {
            return reply("400 Bad Request")
        }
        var lines = head.components(separatedBy: "\r\n")
        let start = lines.removeFirst().components(separatedBy: " ")
        guard start.count == 3, start[2].hasPrefix("HTTP/1.") else { return reply("400 Bad Request") }
        var hosts: [String] = []
        var origins: [String] = []
        for line in lines {
            guard let colon = line.firstIndex(of: ":") else { return reply("400 Bad Request") }
            let value = line[line.index(after: colon)...].trimmingCharacters(in: .whitespaces)
            switch line[..<colon].lowercased() {
            case "host": hosts.append(value)
            case "origin": origins.append(value)
            default: break
            }
        }
        let authority = "127.0.0.1:\(port)"
        guard hosts == [authority], origins.allSatisfy({ $0 == "http://\(authority)" }) else {
            return reply("403 Forbidden")
        }
        guard start[0] == "GET" else { return reply("405 Method Not Allowed") }
        guard start[1] == path else { return reply("404 Not Found") }
        return reply(
            "200 OK", body: page,
            headers: [
                "Content-Type: text/html; charset=utf-8",
                "Content-Security-Policy: default-src 'none'; style-src 'unsafe-inline'; "
                    + "script-src 'unsafe-inline'; base-uri 'none'; form-action 'none'; frame-ancestors 'none'",
                "Referrer-Policy: no-referrer",
                "X-Content-Type-Options: nosniff",
            ])
    }

    private static func reply(_ status: String, body: Data = Data(), headers: [String] = []) -> Data {
        let all =
            ["HTTP/1.1 \(status)"] + headers
            + ["Content-Length: \(body.count)", "Cache-Control: no-store", "Connection: close", "", ""]
        return Data(all.joined(separator: "\r\n").utf8) + body
    }
}

/// Serves `ClipboardCopyPage` to this device alone: on the loopback address, at a random port and path, that page
/// and nothing else, until it is stopped or its time is over.
public final class ClipboardCopyServer: @unchecked Sendable {
    /// How long the page is served when nobody stops it.
    public static let lifetime = Duration.seconds(120)

    private let page: Data
    private let path: String
    private let lifetime: Duration
    private let queue = DispatchQueue(label: "andarium.clipboard.page")
    // Confined to `queue`.
    private var listener: NWListener?
    private var connections: [ObjectIdentifier: NWConnection] = [:]
    private var waiting: CheckedContinuation<URL?, Never>?
    private var stopped = false

    /// More than a browser opens for one page.
    private static let connectionLimit = 8
    /// The listener is up within this, or not at all.
    private static let startLimit = 2.0

    public init(page: String, lifetime: Duration = ClipboardCopyServer.lifetime) {
        self.page = Data(page.utf8)
        self.lifetime = lifetime
        var random = SystemRandomNumberGenerator()
        path = "/" + (0..<2).map { _ in String(format: "%016llx", random.next() as UInt64) }.joined()
    }

    /// The page's address once it is served; nil where it cannot be. One server serves once.
    public func start() async -> URL? {
        await withCheckedContinuation { continuation in
            queue.async { [self] in
                guard !self.stopped, self.listener == nil else { return continuation.resume(returning: nil) }
                let parameters = NWParameters.tcp
                parameters.requiredLocalEndpoint = .hostPort(host: "127.0.0.1", port: .any)
                guard let listener = try? NWListener(using: parameters) else {
                    return continuation.resume(returning: nil)
                }
                self.listener = listener
                self.waiting = continuation
                listener.stateUpdateHandler = { [weak self] state in self?.changed(state) }
                listener.newConnectionHandler = { [weak self] connection in self?.accept(connection) }
                listener.start(queue: self.queue)
                self.queue.asyncAfter(deadline: .now() + Self.startLimit) { [weak self] in
                    if self?.waiting != nil { self?.end() }
                }
            }
        }
    }

    public func stop() {
        queue.async { self.end() }
    }

    private func end() {
        stopped = true
        listener?.cancel()
        listener = nil
        for connection in connections.values { connection.cancel() }
        connections = [:]
        waiting?.resume(returning: nil)
        waiting = nil
    }

    private func changed(_ state: NWListener.State) {
        switch state {
        case .ready:
            guard let port = listener?.port?.rawValue,
                let url = URL(string: "http://127.0.0.1:\(port)\(path)")
            else { return end() }
            waiting?.resume(returning: url)
            waiting = nil
            let seconds = Double(lifetime.components.seconds) + Double(lifetime.components.attoseconds) / 1e18
            queue.asyncAfter(deadline: .now() + seconds) { [weak self] in self?.end() }
        case .failed, .waiting:
            end()
        case .setup, .cancelled:
            break
        @unknown default:
            break
        }
    }

    private func accept(_ connection: NWConnection) {
        guard !stopped, connections.count < Self.connectionLimit, let port = listener?.port?.rawValue else {
            return connection.cancel()
        }
        connections[ObjectIdentifier(connection)] = connection
        connection.stateUpdateHandler = { [weak self, weak connection] state in
            switch state {
            case .failed, .cancelled:
                if let connection { self?.connections[ObjectIdentifier(connection)] = nil }
            default: break
            }
        }
        connection.start(queue: queue)
        receive(connection, port: port, so: Data())
    }

    private func receive(_ connection: NWConnection, port: UInt16, so received: Data) {
        connection.receive(minimumIncompleteLength: 1, maximumLength: ClipboardCopyPage.requestLimit) {
            [weak self] data, _, complete, error in
            guard let self else { return connection.cancel() }
            var request = received
            if let data { request.append(data) }
            if let answer = ClipboardCopyPage.answer(to: request, port: port, path: path, page: page) {
                connection.send(content: answer, completion: .contentProcessed { _ in connection.cancel() })
            } else if complete || error != nil {
                connection.cancel()
            } else {
                receive(connection, port: port, so: request)
            }
        }
    }
}
