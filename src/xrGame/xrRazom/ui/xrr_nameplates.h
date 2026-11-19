#pragma once

// The render path must read this atomic snapshot, never the setting: OnRender
// runs concurrently with the alife secondary thread.
void xrr_nameplates_set_show(bool on);
