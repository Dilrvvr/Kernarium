// SPDX-License-Identifier: GPL-2.0-or-later

import GuestHostCore

extension PointerCapture {
    /// Android captured or released the pointer.
    public mutating func androidCaptured(_ captured: Bool) -> Change {
        guestCaptured(captured)
    }
}
