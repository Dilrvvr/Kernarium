// SPDX-License-Identifier: GPL-2.0-or-later

/// The preview compiles no guest pipelines, so there is no Metal shader cache
/// of a guest's to bound. The device application's own `MetalShaderCache` is in
/// `GuestHost`, which the preview does not carry.
nonisolated enum MetalShaderCache {
    static func removeIfBloatedBeforeFirstUse() {}
}
