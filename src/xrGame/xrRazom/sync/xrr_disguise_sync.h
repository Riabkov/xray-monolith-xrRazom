#pragma once

#include <steam/steamnetworkingtypes.h>

struct XrrReader;
class XrrNetManager;
struct lua_State;
class CSE_Abstract;

// Disguise and true-faction identity for a peer's proxy: the peer's community swap
// is mirrored onto its proxy and every other client's copy, and the host scores
// suspicion and exposes the proxy at the break point. The true faction lives here
// too because it writes the same community field.

// Records PeerPlayerData::disguise_faction, which PeerDb saves apart from the true faction.
void xrr_handle_peer_disguise(XrrReader& rd, HSteamNetConnection sender);

// No-op on the host and off a session.
void xrr_send_peer_disguise_report(XrrNetManager* mgr, pcstr community, bool is_disguised);

// Online objects only; a proxy not online yet goes through xrr_seed_cse_community.
void xrr_apply_disguise_community(u16 obj_id, pcstr bare_community);

// Must run before switch_online: the client object is created asynchronously, so a
// live apply from the spawn call stack always misses.
void xrr_seed_cse_community(CSE_Abstract* se, pcstr bare_community);

// Writes the persisted PeerPlayerData::faction, unlike the disguise field.
void xrr_handle_peer_faction_change(XrrReader& rd, HSteamNetConnection sender);

void xrr_send_peer_faction_change(XrrNetManager* mgr, pcstr community);

void xrr_handle_host_faction_set(XrrReader& rd, lua_State* L);

void xrr_send_host_faction_set(XrrNetManager* mgr, u64 peer_netid, pcstr community);

// Host-authoritative suspicion and exposure

void xrr_handle_peer_disguise_input(XrrReader& rd, HSteamNetConnection sender);

void xrr_send_peer_disguise_input(XrrNetManager* mgr, u8 item_factor, u8 spike);

void xrr_handle_disguise_expose(XrrReader& rd, lua_State* L);

// An empty community means not disguised.
void xrr_handle_disguise_restore(XrrReader& rd, lua_State* L);

// Sent at every (re)spawn, empty community included: it arms the peer's disguise
// reporter, so a stale first report can't wipe a restored disguise off the proxy.
void xrr_send_disguise_restore(XrrNetManager* mgr, u64 peer_netid, pcstr community);

// Keyed by the proxy's host-side object id. Factions are bare communities ("" when
// undisguised); item_factor defaults to 100, spike to 0.
const char* xrr_proxy_disguise_faction(u32 proxy_id);
const char* xrr_proxy_true_faction(u32 proxy_id);
u8          xrr_proxy_disguise_item_factor(u32 proxy_id);
u8          xrr_proxy_disguise_spike(u32 proxy_id);

// The relation/goodwill penalty is not applied here; the evaluator runs it in Lua first.
void xrr_expose_proxy(u16 proxy_id, u8 is_enem, const char* npc_community);

// Suspicion meter, 0..100.
void xrr_handle_disguise_suspicion(XrrReader& rd);
u8   xrr_peer_disguise_suspicion();
// Session end: back to the solo meter's 0.
void xrr_disguise_session_reset();

void xrr_send_disguise_suspicion(u16 proxy_id, u8 suspicion);

void xrr_handle_disguise_mirror(XrrReader& rd);

// Every peer except player_netid: a client swaps its own actor community locally.
void xrr_send_disguise_mirror(XrrNetManager* mgr, u64 player_netid, pcstr community);

// Join-time seed: the broadcast above fires only on change.
void xrr_send_disguise_mirror_to(XrrNetManager* mgr, u64 to_netid, u64 player_netid,
                                 pcstr community);

void xrr_send_my_disguise(XrrNetManager* mgr, pcstr community);

// Host suspicion evaluator. The tick no-ops until xrr_disguise_set_cfg has run.
void xrr_disguise_set_cfg(float break_point, float usual_memory_limit,
                          float enemy_memory_limit, float memory_multi);
void xrr_disguise_set_factors(bool distance_en, float distance_factor,
                              bool stay_time_en, float stay_time_factor,
                              bool speed_en, float speed_factor);
void xrr_disguise_set_awareness(float a0, float a1, float a2,
                                float a3, float a4, float a5);

// Call every frame; self-throttles to ~4 Hz.
void xrr_disguise_host_tick();
