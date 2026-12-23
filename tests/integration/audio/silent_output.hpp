// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/* Nothing these programs play is heard: every mixer a player is connected to
 * from now on sends out silence, and the path before it renders as it did.
 * Call it before the first engine is made, and before any other hook on an
 * engine's connections, which then runs this one. */
void silenceAudioOutput();
