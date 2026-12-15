// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The projects and licenses listed in an app's bundled Acknowledgements.json.
public struct Acknowledgements: Decodable, Sendable {
    public struct Group: Decodable, Identifiable, Sendable {
        public let id: String
        public let title: String
    }

    /// A license text shared by projects.
    public struct License: Decodable, Sendable {
        public let title: String
        public let text: String
    }

    /// A text a project carries itself, with a heading when it has several.
    public struct Notice: Decodable, Sendable {
        public let title: String?
        public let text: String
        public let requiresFramework: String?

        private enum CodingKeys: String, CodingKey {
            case title, text
            case requiresFramework = "requires_framework"
        }
    }

    public struct Project: Decodable, Identifiable, Hashable, Sendable {
        public let id: String
        public let group: String
        public let name: String
        /// The holders, without the symbol or "Copyright".
        public let copyright: String
        /// How the license reads in a list ("MIT License").
        public let license: String
        /// Its SPDX expression.
        public let spdx: String
        /// Identifiers into `Acknowledgements.licenses`.
        public let licenses: [String]
        public let texts: [Notice]
        /// The project whose page opens this one, which the list of projects
        /// then leaves out: its notices belong to what that project covers.
        public let parent: String?
        /// The framework the app must embed for this project to be shown.
        public let requiresFramework: String?
        /// Whether the bundled guest release must carry root to show this project.
        public let requiresRoot: Bool?

        private enum CodingKeys: String, CodingKey {
            case id, group, name, copyright, license, spdx, licenses, texts, parent
            case requiresFramework = "requires_framework"
            case requiresRoot = "requires_root"
        }

        public static func == (lhs: Project, rhs: Project) -> Bool { lhs.id == rhs.id }
        public func hash(into hasher: inout Hasher) { hasher.combine(id) }
    }

    /// One heading and text on a project's license page.
    public struct Block: Identifiable, Sendable {
        public let id: Int
        public let title: String?
        public let text: String
    }

    public let groups: [Group]
    public let licenses: [String: License]
    public let projects: [Project]

    /// Whether the app in `bundle` embeds `framework`.
    public static func carries(_ framework: String, in bundle: Bundle = .main) -> Bool {
        guard let frameworks = bundle.privateFrameworksURL else { return false }
        return FileManager.default.fileExists(
            atPath: frameworks.appendingPathComponent("\(framework).framework").path)
    }

    /// Whether this build shows a project: one that needs a framework is shown
    /// only by an app that embeds it, and one that needs root only where the
    /// release the app carries has it.
    public func isShown(_ project: Project, in bundle: Bundle = .main, rootCarried: Bool = false) -> Bool {
        if project.requiresRoot == true, !rootCarried { return false }
        guard let framework = project.requiresFramework else { return true }
        return Self.carries(framework, in: bundle)
    }

    /// The projects the list shows under a group: those a page does not open.
    public func projects(in group: Group, in bundle: Bundle = .main, rootCarried: Bool = false) -> [Project] {
        projects.filter {
            $0.group == group.id && $0.parent == nil && isShown($0, in: bundle, rootCarried: rootCarried)
        }
    }

    /// The projects a project's own page opens, in the resource's order.
    public func children(of project: Project, in bundle: Bundle = .main, rootCarried: Bool = false) -> [Project] {
        projects.filter { $0.parent == project.id && isShown($0, in: bundle, rootCarried: rootCarried) }
    }

    public func project(_ id: String) -> Project? {
        projects.first { $0.id == id }
    }

    /// The texts of a project's page, its own first, then the shared ones.
    public func blocks(of project: Project, in bundle: Bundle = .main) -> [Block] {
        let required = Set(project.texts.compactMap(\.requiresFramework))
        let embedded = required.filter { Self.carries($0, in: bundle) }
        var blocks = project.texts
            .filter { $0.requiresFramework.map(embedded.contains) ?? true }
            .map { (title: $0.title, text: $0.text) }
        for id in project.licenses {
            if let license = licenses[id] { blocks.append((title: license.title, text: license.text)) }
        }
        return blocks.enumerated().map { Block(id: $0.offset, title: $0.element.title, text: $0.element.text) }
    }

    public static let empty = Acknowledgements(groups: [], licenses: [:], projects: [])

    /// The app's own, read once.
    public static let bundled = load()

    public static func decode(_ data: Data) throws -> Acknowledgements {
        try JSONDecoder().decode(Acknowledgements.self, from: data)
    }

    /// The acknowledgements in a bundle; empty if the resource is missing.
    public static func load(from bundle: Bundle = .main) -> Acknowledgements {
        guard let url = bundle.url(forResource: "Acknowledgements", withExtension: "json"),
              let data = try? Data(contentsOf: url),
              let decoded = try? decode(data)
        else {
            assertionFailure("Acknowledgements.json is missing or unreadable")
            return .empty
        }
        return decoded
    }
}
