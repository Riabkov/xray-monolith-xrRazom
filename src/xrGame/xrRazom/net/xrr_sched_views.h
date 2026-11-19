#pragma once

// The crow set's upkeep; its engine-facing readers are in the bridge.

struct XrrHost;

// Rebuild right after refresh_sched_peer_views; clear whenever the views are cleared.
void xrr_crow_set_rebuild(XrrHost& host);
void xrr_crow_set_clear();
