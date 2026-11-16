#pragma once

struct XrrHost;
struct XrrPeer;

// ITEM_INTENT, the send half: what a client tells the host about items it owns
// or touches. The delta ops and ground DROP are statics driven by bridge hooks.

void xrr_item_intent_pickup(XrrPeer& peer, pcstr section, float x, float y, float z,
                            u32 shared_id);

void xrr_host_item_intent_give(XrrHost& host, u64 target_netid, u16 item_id);
void xrr_peer_item_intent_give(XrrPeer& peer, u64 target_netid, u16 item_id);

// A fresh item with no source entity; the recipient spawns its own copy.
void xrr_item_intent_gift_section(XrrHost& host, u64 target_netid, pcstr section,
                                  float condition);

// The local actor fired weapon_id; its magazine is reported at the next FireEnd.
void xrr_note_own_weapon_shot(u16 weapon_id);

// Call at session end: item ids are session-scoped.
void xrr_item_sent_caps_clear();
