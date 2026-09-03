#pragma once

class XrrNetManager;

// ITEM_INTENT, the send half: everything a client tells the host about items it
// owns or touches. The delta-inventory ops (ADD / REMOVE / MUTATE) and the ground
// DROP are driven from inside xrr_item_intent_send.cpp — engine-bridge hooks, plus
// the deferred parts pump for the se_object blob — so they are statics there. Only
// these three have a caller outside it. Readers: handle_inv_item_op and the
// ITEM_INTENT switch in xrr_rpc_player_sync.cpp.

// TAKE_GROUND — the local actor picked a world item up. Called from the
// container module, which owns the ground-item lifecycle.
void xrr_item_intent_pickup(XrrNetManager* mgr, pcstr section, float x, float y, float z,
                            u32 shared_id);

// GIVE — the "Send To <Nickname>" RMB menu. Destroys the local copy (the
// alife release emits its own REMOVE so the host's PeerDb stays consistent);
// host routes directly, peer routes via host.
void xrr_item_intent_give(XrrNetManager* mgr, u64 target_netid, u16 item_id);

// GIVE, host-synthesized: delivers a fresh item (section + condition, no source
// entity) down the same leg. The recipient takes the transfer-failed fallback,
// spawns its own copy and reports back with an ADD. Empty nick = quiet grant.
void xrr_item_intent_gift_section(XrrNetManager* mgr, u64 target_netid, pcstr section,
                                  float condition);
