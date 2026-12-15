// SPDX-License-Identifier: GPL-2.0-or-later

import UIKit

/// Where the preview sends an address the application would open in another
/// app (`-recordOpenedAddress YES`): an alert, "Opened address", that holds the
/// address as its message. A test reads it, and the Simulator opens no page.
@MainActor
enum OpenedAddressProbe {
    static let title = "Opened address"

    static func install(on model: AppModel) {
        model.openAddress = { show($0) }
    }

    private static func show(_ address: URL) {
        var top: UIViewController?
        for case let scene as UIWindowScene in UIApplication.shared.connectedScenes {
            for window in scene.windows where window.isKeyWindow || top == nil {
                top = window.rootViewController
                while let next = top?.presentedViewController { top = next }
            }
        }
        guard let top else { return }
        let alert = UIAlertController(title: title, message: address.absoluteString, preferredStyle: .alert)
        alert.addAction(UIAlertAction(title: "OK", style: .default))
        top.present(alert, animated: false)
    }
}
