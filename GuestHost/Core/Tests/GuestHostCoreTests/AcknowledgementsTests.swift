// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import GuestHostCore
import Testing

struct AcknowledgementsTests {
    @Test func onlyTopLevelProjectsAppearInGroupsAndTheirNoticesStayInOrder() throws {
        let data = Data("""
            {
              "groups": [{"id": "libraries", "title": "Libraries"}],
              "licenses": {"shared": {"title": "License", "text": "Shared licence text."}},
              "projects": [
                {"id": "parent", "group": "libraries", "name": "Parent",
                 "copyright": "Parent contributors", "license": "MIT", "spdx": "MIT",
                 "licenses": ["shared"], "texts": [{"title": "Notice", "text": "Project notice."}]},
                {"id": "child", "group": "libraries", "name": "Child", "parent": "parent",
                 "copyright": "Child contributors", "license": "MIT", "spdx": "MIT",
                 "licenses": ["shared"], "texts": [], "requires_root": true}
              ]
            }
            """.utf8)
        let resource = try Acknowledgements.decode(data)
        let group = try #require(resource.groups.first)
        let parent = try #require(resource.project("parent"))
        #expect(resource.projects(in: group, rootCarried: true).map(\.id) == ["parent"])
        #expect(resource.children(of: parent).isEmpty)
        #expect(resource.children(of: parent, rootCarried: true).map(\.id) == ["child"])
        #expect(resource.blocks(of: parent).map(\.text) == ["Project notice.", "Shared licence text."])
    }
}
