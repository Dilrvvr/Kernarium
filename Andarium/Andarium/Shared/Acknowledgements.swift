// SPDX-License-Identifier: GPL-2.0-or-later

import GuestHostCore
import SwiftUI

/// A page of Info that a navigation path or a launch can open directly.
enum InfoPage: Hashable {
    case acknowledgements
    case license(String)
    case whatsNew

    /// The pages to push, in order, to land on this one.
    var trail: [InfoPage] {
        switch self {
        case .acknowledgements: [.acknowledgements]
        case .whatsNew: [.whatsNew]
        case .license: [.acknowledgements, self]
        }
    }
}

typealias Acknowledgements = GuestHostCore.Acknowledgements

extension Acknowledgements {
    /// The framework that holds the machine code translated from the Android
    /// system's libraries.
    static let aotFramework = "UmlArm64Aot"
}

extension Acknowledgements.Group {
    /// The group's heading in the person's language. The JSON's own title is
    /// English and stays for a group this build has no translation for.
    var heading: String {
        switch id {
        case "system":
            String(localized: "Operating system", comment: "Heading of the group of Acknowledgements with Android, LineageOS and Linux.")
        case "graphics":
            String(localized: "Graphics", comment: "Heading of the group of Acknowledgements with the graphics software.")
        case "libraries":
            String(localized: "Libraries", comment: "Heading of the group of Acknowledgements with the software libraries Andarium uses.")
        default: title
        }
    }
}

extension Acknowledgements.Project {
    /// The name in the person's language. The JSON's own is English and stays
    /// for a project this build has no translation for.
    var displayName: String {
        switch id {
        case "aot-libraries":
            String(localized: "Translated system libraries", comment: "Title of the page of notices, and of the row that opens it, for the Android system libraries that Andarium translates to machine code ahead of time.")
        default: name
        }
    }

    /// The paragraph a parent's page puts before the row that opens this
    /// project.
    var introduction: String? {
        switch id {
        case "aot-libraries":
            String(localized: "Andarium contains machine code translated from the libraries of the Android system it runs, so that those libraries start and run faster. The translated code is derived from the original libraries and stays under their licences: Apache License 2.0 for the Android Open Source Project and LineageOS, and the BSD, MIT, zlib and other licences of the libraries they include. Every notice that applies to a translated library is listed under Translated system libraries.", comment: "Paragraph on the Android Open Source Project page of Acknowledgements about the translated system libraries. The last words are the title of the row below it, Translated system libraries.")
        default: nil
        }
    }
}

/// The project's groups and trademark line in Andarium's catalog.
struct AcknowledgementsView: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        GuestAcknowledgementsView(
            acknowledgements: .bundled, rootCarried: model.rootAvailable,
            title: Text("Acknowledgements"),
            footer: Text("Android, LineageOS, Linux and the other names and marks here belong to their owners. They identify the software built into Andarium and imply no endorsement."),
            heading: \.heading, destination: InfoPage.license
        )
    }
}

struct LicenseView: View {
    @Environment(AppModel.self) private var model
    let projectID: String

    var body: some View {
        GuestLicenseView(
            projectID: projectID, acknowledgements: .bundled, rootCarried: model.rootAvailable,
            copyrightLabel: String(localized: "Copyright"), licenseLabel: String(localized: "License"),
            projectName: \.displayName, introduction: \.introduction,
            destination: InfoPage.license,
            unavailable: ContentUnavailableView("No license", systemImage: "doc.text")
        )
    }
}
