// SPDX-License-Identifier: GPL-2.0-or-later
package com.kernarium.media;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Paths;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/** The golden frames file (tests/unit/andarium/fixtures/media-bridge-golden-frames.txt), read. */
final class Golden {
    /** One vector: `name: key=value ... => hex`, or `name: hex`. */
    static final class Vector {
        final String name;
        final Map<String, String> fields;
        final byte[] bytes;

        Vector(String name, Map<String, String> fields, byte[] bytes) {
            this.name = name;
            this.fields = fields;
            this.bytes = bytes;
        }

        String field(String key) {
            String value = fields.get(key);
            if (value == null) {
                throw new AssertionError(name + " has no field " + key);
            }
            return value;
        }

        /** A text field: the hex of UTF-8 bytes, or "-" for none. */
        String text(String key) {
            return new String(Check.fromHex(field(key)), StandardCharsets.UTF_8);
        }
    }

    private Golden() {}

    static List<Vector> read() throws IOException {
        String path = System.getProperty("media.golden");
        if (path == null) {
            throw new AssertionError("-Dmedia.golden names the golden frames file");
        }
        List<Vector> vectors = new ArrayList<>();
        for (String line : Files.readAllLines(Paths.get(path), StandardCharsets.UTF_8)) {
            if (line.isEmpty() || line.startsWith("#")) {
                continue;
            }
            int colon = line.indexOf(": ");
            String name = line.substring(0, colon);
            String rest = line.substring(colon + 2);
            Map<String, String> fields = new LinkedHashMap<>();
            String hex = rest;
            int arrow = rest.indexOf(" => ");
            if (arrow >= 0) {
                hex = rest.substring(arrow + 4);
                for (String token : rest.substring(0, arrow).split(" ")) {
                    int equals = token.indexOf('=');
                    fields.put(token.substring(0, equals), token.substring(equals + 1));
                }
            }
            vectors.add(new Vector(name, fields, Check.fromHex(hex)));
        }
        return vectors;
    }
}
