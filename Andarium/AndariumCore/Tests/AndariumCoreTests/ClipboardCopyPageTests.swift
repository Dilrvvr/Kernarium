// SPDX-License-Identifier: GPL-2.0-or-later

import Darwin
import Foundation
import Testing
@testable import AndariumCore

/// The Copy page of the Clipboard setup and its server: what it says, and whom the server answers.
struct ClipboardCopyPageTests {
    private static let port: UInt16 = 51_000
    private static let path = "/0123456789abcdef0123456789abcdef"
    private static let page = Data("<html>page</html>".utf8)

    private func request(
        _ start: String = "GET \(ClipboardCopyPageTests.path) HTTP/1.1",
        headers: [String] = ["Host: 127.0.0.1:\(ClipboardCopyPageTests.port)"]
    ) -> Data {
        Data(([start] + headers + ["", ""]).joined(separator: "\r\n").utf8)
    }

    private func status(_ request: Data) -> String? {
        ClipboardCopyPage.answer(to: request, port: Self.port, path: Self.path, page: Self.page)
            .flatMap { String(data: $0, encoding: .utf8) }?.components(separatedBy: "\r\n").first
    }

    @Test func onlyTheOnePageAskedForByItsOwnAddressIsGiven() throws {
        let host = "Host: 127.0.0.1:\(Self.port)"
        let rows: [(Data, String)] = [
            (request(), "200 OK"),
            (request(headers: [host, "Origin: http://127.0.0.1:\(Self.port)"]), "200 OK"),
            (request(headers: ["hOsT:127.0.0.1:\(Self.port)", "Accept: text/html"]), "200 OK"),
            (request("GET / HTTP/1.1"), "404 Not Found"),
            (request("GET /favicon.ico HTTP/1.1"), "404 Not Found"),
            (request("GET \(Self.path)/ HTTP/1.1"), "404 Not Found"),
            (request("GET \(Self.path)?a HTTP/1.1"), "404 Not Found"),
            (request("POST \(Self.path) HTTP/1.1"), "405 Method Not Allowed"),
            (request("HEAD \(Self.path) HTTP/1.1"), "405 Method Not Allowed"),
            (request(headers: ["Host: localhost:\(Self.port)"]), "403 Forbidden"),
            (request(headers: ["Host: 127.0.0.1:1"]), "403 Forbidden"),
            (request(headers: ["Host: attacker.example:\(Self.port)"]), "403 Forbidden"),
            (request(headers: []), "403 Forbidden"),
            (request(headers: [host, host]), "403 Forbidden"),
            (request(headers: [host, "Origin: http://attacker.example"]), "403 Forbidden"),
            (request(headers: [host, "Origin: null"]), "403 Forbidden"),
            (request(headers: [host, "no colon"]), "400 Bad Request"),
            (request("GET \(Self.path)"), "400 Bad Request"),
            (request("GET \(Self.path) SPDY/3"), "400 Bad Request"),
            (Data(repeating: 65, count: ClipboardCopyPage.requestLimit + 1), "431 Request Header Fields Too Large"),
        ]
        for (request, expected) in rows {
            #expect(
                status(request) == "HTTP/1.1 " + expected, "\(String(data: request.prefix(90), encoding: .utf8) ?? "")")
        }
        // A request that is not whole yet is waited for.
        #expect(status(Data("GET \(Self.path) HTTP/1.1\r\nHost: 127".utf8)) == nil)
        #expect(status(Data()) == nil)
        let given = try #require(
            ClipboardCopyPage.answer(to: request(), port: Self.port, path: Self.path, page: Self.page))
        let text = try #require(String(data: given, encoding: .utf8))
        for header in [
            "Content-Type: text/html; charset=utf-8", "Content-Length: \(Self.page.count)", "Cache-Control: no-store",
            "Connection: close", "Content-Security-Policy: default-src 'none';", "Referrer-Policy: no-referrer",
            "X-Content-Type-Options: nosniff",
        ] {
            #expect(text.contains("\r\n" + header), "\(header)")
        }
        #expect(!text.contains("Access-Control-Allow"), "no other origin may read it")
        #expect(text.hasSuffix("\r\n\r\n<html>page</html>"))
    }

    @Test func thePageSaysItsLanguageAndItsOnlyScriptCopiesTheWord() {
        let html = ClipboardCopyPage.html(line: "Tap <Copy> & \"go\".", button: "Copy", language: "ar")
        #expect(html.hasPrefix("<!doctype html><html lang=\"ar\" dir=\"rtl\">"))
        #expect(html.contains("<h1>Tap &lt;Copy&gt; &amp; &quot;go&quot;.</h1>"))
        #expect(html.contains("<button onclick=\"navigator.clipboard.writeText('Andarium')\">Copy</button>"))
        #expect(html.contains("<title>Andarium</title>"))
        #expect(html.components(separatedBy: "onclick").count == 2 && !html.contains("<script"))
        #expect(
            !html.contains("http://") && !html.contains("https://") && !html.contains("src="), "nothing is fetched")
        #expect(
            ClipboardCopyPage.html(line: "a", button: "b", language: "zh-Hans").contains("dir=\"ltr\""))
    }

    /// One request over a socket of its own, so that the request's lines are the test's. Nil where nothing connects.
    private static func ask(_ address: String, _ port: UInt16, _ request: String) -> String? {
        let family = address.contains(":") ? AF_INET6 : AF_INET
        let descriptor = socket(family, SOCK_STREAM, 0)
        guard descriptor >= 0 else { return nil }
        defer { close(descriptor) }
        var limit = timeval(tv_sec: 5, tv_usec: 0)
        setsockopt(descriptor, SOL_SOCKET, SO_RCVTIMEO, &limit, socklen_t(MemoryLayout<timeval>.size))
        setsockopt(descriptor, SOL_SOCKET, SO_SNDTIMEO, &limit, socklen_t(MemoryLayout<timeval>.size))
        let connected: Int32
        if family == AF_INET {
            var target = sockaddr_in()
            target.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
            target.sin_family = sa_family_t(AF_INET)
            target.sin_port = port.bigEndian
            inet_pton(AF_INET, address, &target.sin_addr)
            connected = withUnsafePointer(to: &target) {
                $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                    connect(descriptor, $0, socklen_t(MemoryLayout<sockaddr_in>.size))
                }
            }
        } else {
            var target = sockaddr_in6()
            target.sin6_len = UInt8(MemoryLayout<sockaddr_in6>.size)
            target.sin6_family = sa_family_t(AF_INET6)
            target.sin6_port = port.bigEndian
            inet_pton(AF_INET6, address, &target.sin6_addr)
            connected = withUnsafePointer(to: &target) {
                $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                    connect(descriptor, $0, socklen_t(MemoryLayout<sockaddr_in6>.size))
                }
            }
        }
        guard connected == 0 else { return nil }
        let bytes = Array(request.utf8)
        guard send(descriptor, bytes, bytes.count, 0) == bytes.count else { return nil }
        var all = Data()
        var buffer = [UInt8](repeating: 0, count: 4096)
        while true {
            let count = recv(descriptor, &buffer, buffer.count, 0)
            guard count > 0 else { break }
            all.append(contentsOf: buffer[0..<count])
        }
        return String(data: all, encoding: .utf8)
    }

    private static func page(_ url: URL, address: String = "127.0.0.1", host: String? = nil) -> String? {
        let port = UInt16(url.port ?? 0)
        return ask(
            address, port, "GET \(url.path) HTTP/1.1\r\nHost: \(host ?? "127.0.0.1:\(port)")\r\n\r\n")
    }

    /// Nothing connects, within a few seconds: a listener goes a moment after it is cancelled.
    private static func gone(_ url: URL) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(10)
        while page(url) != nil {
            guard ContinuousClock.now < deadline else { return false }
            try? await Task.sleep(for: .milliseconds(20))
        }
        return true
    }

    @Test func theServerAnswersOnTheLoopbackAddressAloneAndOnlyWhileItIsUp() async throws {
        let server = ClipboardCopyServer(page: "<p>the page</p>")
        let url = try #require(await server.start())
        defer { server.stop() }
        #expect(url.scheme == "http" && url.host == "127.0.0.1" && url.path.count == 33)
        let answer = try #require(Self.page(url))
        #expect(answer.hasPrefix("HTTP/1.1 200 OK") && answer.hasSuffix("<p>the page</p>"))
        #expect(Self.page(url) != nil, "a reload gets it again")
        #expect(Self.page(url, host: "attacker.example")?.hasPrefix("HTTP/1.1 403") == true)
        #expect(Self.page(url, address: "::1") == nil, "nothing listens but the address it names")
        // Another server is another port or path, and a second start of this one is nothing.
        let other = ClipboardCopyServer(page: "x")
        let second = try #require(await other.start())
        defer { other.stop() }
        #expect(second.path != url.path)
        #expect(await server.start() == nil)
        server.stop()
        #expect(await Self.gone(url))
        #expect(await server.start() == nil, "a stopped server stays stopped")
    }

    @Test func theServerEndsByItselfWhenItsTimeIsOver() async throws {
        let server = ClipboardCopyServer(page: "x", lifetime: .milliseconds(300))
        defer { server.stop() }
        let url = try #require(await server.start())
        #expect(await Self.gone(url))
        #expect(ClipboardCopyServer.lifetime == .seconds(120))
    }

    @Test func aServerStoppedBeforeItIsUpServesNothing() async {
        let server = ClipboardCopyServer(page: "x")
        server.stop()
        #expect(await server.start() == nil)
    }
}
