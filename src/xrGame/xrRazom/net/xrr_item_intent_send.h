#pragma once

class XrrNetManager;

// ITEM_INTENT, the send half: what a client tells the host about items it owns
// or touches. The delta ops and ground DROP are statics driven by bridge hooks.

void xrr_item_intent_pickup(XrrNetManager* mgr, pcstr section, float x, float y, float z,
                            u32 shared_id);

void xrr_item_intent_give(XrrNetManager* mgr, u64 target_netid, u16 item_id);

// Host only: a fresh item with no source entity; the recipient spawns its own copy.
void xrr_item_intent_gift_section(XrrNetManager* mgr, u64 target_netid, pcstr section,
                                  float condition);

// Call at session end: item ids are session-scoped.
void xrr_item_condition_cap_clear();
