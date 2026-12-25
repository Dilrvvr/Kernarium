// SPDX-License-Identifier: GPL-2.0-or-later

#if !NO_BACKGROUND_MODES

import AndariumCore
import CoreGraphics
import Foundation
import UIKit

/// The media source of an image that carries the media reader tool: the
/// session the tool reports and the picture it sent, and the commands iOS gave.
/// It exists only for an image whose manifest says so
/// (`MediaPassthrough.isOffered`), and a guest run makes one when its media is
/// passed through (`LiveRuntime.beginMedia`).
///
/// The client does the work (`MediaBridgeClient`: the stream over adb, the
/// decoder that holds every bound of the golden frames, the restarts); this
/// class adds the one thing that needs UIKit, the album art as an image. The
/// picture is built from the RGBA bytes as they are, with their exact size
/// (`AlbumArtImage`): the host runs no image decoder on bytes the guest wrote.
final class MediaBridgeChannel: MediaSource, AlbumArtLookup, @unchecked Sendable {
    let client: MediaBridgeClient
    private let lock = NSLock()
    private var cached: (id: UInt32, image: UIImage)?

    /// The tool of the guest `operations` reach: its own adb session, which
    /// lives as long as the tool's stream.
    convenience init(operations: AdbGuestOperations) {
        self.init(client: MediaBridgeClient(
            link: AdbMediaBridgeLink(
                connector: operations.connector, signer: operations.identity?.signer, clock: operations.clock),
            timers: SystemMediaBridgeTimers(clock: operations.clock)))
    }

    init(client: MediaBridgeClient) {
        self.client = client
    }

    func read() async throws -> MediaReading { try await client.read() }

    func send(_ op: AndroidMediaOp, to package: String) async throws -> MediaSendResult {
        try await client.send(op, to: package)
    }

    func observe(_ changed: @escaping @Sendable () -> Void) { client.observe(changed) }

    func reset() {
        lock.withLock { cached = nil }
        client.reset()
    }

    /// The picture the shown session names, as an image, built once. `id` is
    /// the host's token of the picture's frame (`MediaSession.artworkID`): a
    /// new one for every picture taken in the run, so an image is never kept
    /// for another picture that the tool gave the same id, in this stream or
    /// in the next. The client answers only for a picture bound to the session
    /// it shows; when it does not answer (the stream ended, the picture was
    /// refused or replaced), the image held is dropped too.
    func albumArt(id: UInt32) -> UIImage? {
        guard let art = client.artwork(id: id) else {
            lock.withLock { cached = nil }
            return nil
        }
        if let image = lock.withLock({ cached.flatMap { $0.id == id ? $0.image : nil } }) { return image }
        guard let image = AlbumArtImage.make(from: art) else { return nil }
        lock.withLock { cached = (id, image) }
        return image
    }
}

/// An image of the picture the tool sent: straight RGBA8888 through a data
/// provider of the exact size. The bytes are checked again here, for a picture
/// that did not come through the decoder: sides of 1 to 512 and
/// `width * height * 4` bytes, with the arithmetic checked for overflow.
enum AlbumArtImage {
    static func make(from art: MediaBridgeArtwork) -> UIImage? {
        let side = 1...MediaBridgeProtocol.maxArtworkSide
        guard side.contains(art.width), side.contains(art.height) else { return nil }
        let (pixels, overflowArea) = art.width.multipliedReportingOverflow(by: art.height)
        let (bytes, overflowBytes) = pixels.multipliedReportingOverflow(by: 4)
        guard !overflowArea, !overflowBytes, art.rgba.count == bytes else { return nil }
        // The provider owns its own copy: the bytes belong to the client's
        // frame, which the next picture replaces.
        guard let provider = CGDataProvider(data: Data(art.rgba) as CFData),
              let space = CGColorSpace(name: CGColorSpace.sRGB),
              let image = CGImage(
                  width: art.width, height: art.height, bitsPerComponent: 8, bitsPerPixel: 32,
                  bytesPerRow: art.width * 4, space: space,
                  bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.last.rawValue), provider: provider,
                  decode: nil, shouldInterpolate: true, intent: .defaultIntent)
        else { return nil }
        return UIImage(cgImage: image)
    }
}

#endif
