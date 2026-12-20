#pragma once

// Emotes: gestures picked from the wheel (xrr_emotes.script). One plays through the local
// phased gesture and shows the player in third person for as long as that gesture runs.

// base: a phased clip family or a single clip. sound may be empty.
void xrr_emote_start(pcstr base, pcstr sound);

// Returns to first person once the gesture is over, whatever ended it.
void xrr_emote_frame();

// Call before the local gesture state is dropped.
void xrr_emote_reset();
