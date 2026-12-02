// SPDX-License-Identifier: GPL-2.0-or-later
package android.kernarium.edges;

import java.util.ArrayList;
import java.util.Collections;
import java.util.List;

/** What the stand-ins of the platform were asked, in order. */
public final class Recorder {
    private Recorder() {
    }

    public static final List<String> EVENTS = Collections.synchronizedList(new ArrayList<>());

    public static void add(String event) {
        EVENTS.add(event);
    }
}
