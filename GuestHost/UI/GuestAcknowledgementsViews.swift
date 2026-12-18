// SPDX-License-Identifier: GPL-2.0-or-later

import GuestHostCore
import SwiftUI

/// The list of projects, grouped, ending with the line about names and marks.
struct GuestAcknowledgementsView<Destination: Hashable>: View {
    let acknowledgements: Acknowledgements
    var bundle: Bundle = .main
    var rootCarried = false
    let title: Text
    let footer: Text?
    let heading: (Acknowledgements.Group) -> String
    let destination: (String) -> Destination

    var body: some View {
        List {
            ForEach(acknowledgements.groups) { group in
                let projects = acknowledgements.projects(in: group, in: bundle, rootCarried: rootCarried)
                Section {
                    ForEach(projects) { project in
                        NavigationLink(value: destination(project.id)) {
                            VStack(alignment: .leading, spacing: 2) {
                                Text(project.name)
                                Text(project.license)
                                    .font(.footnote)
                                    .foregroundStyle(.secondary)
                            }
                            .padding(.vertical, 2)
                        }
                    }
                } header: {
                    Text(heading(group))
                } footer: {
                    if let footer, group.id == acknowledgements.groups.last?.id {
                        footer
                            .padding(.top, 8)
                    }
                }
            }
        }
        .navigationTitle(title)
        .navigationBarTitleDisplayMode(.inline)
    }
}

/// One project: who holds the copyright, the license, and its full text.
struct GuestLicenseView<Destination: Hashable, Unavailable: View>: View {
    let projectID: String
    let acknowledgements: Acknowledgements
    var bundle: Bundle = .main
    var rootCarried = false
    let copyrightLabel: String
    let licenseLabel: String
    let projectName: (Acknowledgements.Project) -> String
    let introduction: (Acknowledgements.Project) -> String?
    let destination: (String) -> Destination
    let unavailable: Unavailable

    var body: some View {
        ScrollView {
            if let project = acknowledgements.project(projectID),
               acknowledgements.isShown(project, in: bundle, rootCarried: rootCarried)
            {
                VStack(alignment: .leading, spacing: 22) {
                    summary(project)
                    ForEach(acknowledgements.children(of: project, in: bundle, rootCarried: rootCarried)) { child in
                        childLink(child)
                    }
                    ForEach(acknowledgements.blocks(of: project)) { block in
                        VStack(alignment: .leading, spacing: 10) {
                            if let title = block.title {
                                Text(title).font(.headline)
                                    .accessibilityAddTraits(.isHeader)
                            }
                            ForEach(Array(paragraphs(block.text).enumerated()), id: \.offset) { _, paragraph in
                                Text(verbatim: paragraph)
                                    .font(.footnote)
                                    .fixedSize(horizontal: false, vertical: true)
                            }
                        }
                        // A license is an English document: it starts at the left, as it does in every language.
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .environment(\.layoutDirection, .leftToRight)
                    }
                }
                .textSelection(.enabled)
                .frame(maxWidth: .infinity, alignment: .leading)
                .padding(.horizontal, 20)
                .padding(.vertical, 16)
            } else {
                unavailable
            }
        }
        .background(Color(.systemGroupedBackground))
        .navigationTitle(acknowledgements.project(projectID).map(projectName) ?? licenseLabel)
        .navigationBarTitleDisplayMode(.inline)
    }

    private func summary(_ project: Acknowledgements.Project) -> some View {
        VStack(alignment: .leading, spacing: 14) {
            if !project.copyright.isEmpty {
                field(copyrightLabel, "© \(project.copyright)")
            }
            field(licenseLabel, project.license)
        }
        .padding(16)
        .frame(maxWidth: .infinity, alignment: .leading)
        .background(Color(.secondarySystemGroupedBackground), in: .rect(cornerRadius: 20))
    }

    /// What a project covers that has notices of its own: a paragraph and the
    /// row that opens them.
    private func childLink(_ child: Acknowledgements.Project) -> some View {
        VStack(alignment: .leading, spacing: 12) {
            if let introduction = introduction(child) {
                Text(introduction)
                    .font(.footnote)
                    .fixedSize(horizontal: false, vertical: true)
            }
            NavigationLink(value: destination(child.id)) {
                HStack {
                    Text(projectName(child))
                    Spacer()
                    Image(systemName: "chevron.forward")
                        .font(.footnote.weight(.semibold))
                        .foregroundStyle(.tertiary)
                        .accessibilityHidden(true)
                }
                .padding(16)
                .frame(maxWidth: .infinity, alignment: .leading)
                .background(Color(.secondarySystemGroupedBackground), in: .rect(cornerRadius: 20))
            }
            .buttonStyle(.plain)
        }
    }

    private func field(_ title: String, _ value: String) -> some View {
        VStack(alignment: .leading, spacing: 2) {
            Text(title)
                .font(.footnote)
                .foregroundStyle(.secondary)
            Text(value)
                .font(.subheadline)
        }
        .accessibilityElement(children: .combine)
    }

    private func paragraphs(_ text: String) -> [String] {
        text.components(separatedBy: "\n\n")
    }
}
