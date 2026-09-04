#pragma once
#include "xrr_net_rpc.h"   // XrrMsgType

struct lua_State;
struct XrrReader;
class  XrrNetManager;

// The shared world: interactables and use verbs, doors, the radio clock,
// emissions and anomaly zones, time and weather, the pulse strike, HUD timers
// and effectors, planted mines and per-peer screen messages. Readers live in
// xrr_rpc_world.cpp.
//
// Two of the domain's senders are not here. GAME_NEWS is a static: its only
// caller is the per-tick flush in that TU. SOUND folded into its engine-bridge
// entry point, xrr_on_npc_sound_play in sync/xrr_sound_send.cpp.

// Inbound dispatch for this domain's rows; false = the message is not ours.
bool xrr_dispatch_world_msg(lua_State* L, XrrMsgType type, XrrReader& rd,
                            HSteamNetConnection sender, const xr_vector<u8>& raw);

// Suppresses the host's GAME_NEWS auto-broadcast for its lifetime. For news a
// Lua path generates that the other side already shows for itself — without it
// the host echoes a duplicate line. Lua reaches this through the
// xrr_without_news_broadcast() global, never by toggling a flag. Nests.
struct XrrNewsBroadcastSuppress
{
    XrrNewsBroadcastSuppress();
    ~XrrNewsBroadcastSuppress();
};

// ── Interactables, doors, radio ──────────────────────────────────────────────

void xrr_world_send_interact(XrrNetManager* mgr, u16 obj_id, u8 type, bool state);

// DESPAWN_REQUEST — peer asks the host to drop a server entity it cannot
// release itself. No-op on the host, which releases directly.
void xrr_world_request_entity_despawn(XrrNetManager* mgr, u16 se_id);

// WORLD_USE_INTENT — peer -> host use-verb envelope; the verb string routes
// through the host-side registry in xrr_use_intent.script (see xrr_net_rpc.h).
void xrr_world_send_use_intent(XrrNetManager* mgr, pcstr verb, u16 obj_id, u8 state, pcstr args);

// Runtime door state — carries the active xr_logic section name (not a bool); the
// receiver re-runs switch_to_section so st.closed/active_section stay authoritative
// and the door physics never welds shut out-of-band. See DOOR_STATE in xrr_net_rpc.h.
void xrr_world_send_door_state(XrrNetManager* mgr, u16 obj_id, pcstr section);

// Zone FM channel clock — one transition (see RADIO_CHANNEL_STATE).
void xrr_world_send_radio_channel_state(XrrNetManager* mgr, u8 channel, u8 kind, pcstr name);

// ── Emissions, anomalies, the pulse ──────────────────────────────────────────

void xrr_world_send_emission_psy(XrrNetManager* mgr, bool is_psy, bool active,
                                 u32 y, u32 mo, u32 d, u32 h, u32 mi, u32 s, u32 delta,
                                 u32 ay, u32 amo, u32 ad, u32 ah, u32 ami, u32 as);

// Host -> peers, whole-table refresh built from the Lua zone-state collector.
// No-op on peer / with no peers / no lua state.
void xrr_world_send_anomaly_zones_sync(XrrNetManager* mgr);

// "The Pulse" sky-thunderbolt strike. originator = the connection it came from
// (Invalid = locally originated). Recipients replay it locally (level + proximity
// gated in Lua), so there is no reflexive guard.
void xrr_world_send_pulse_anomaly(XrrNetManager* mgr, pcstr level, float x, float y, float z,
                                  HSteamNetConnection originator = k_HSteamNetConnection_Invalid);

// ── Clock and weather ────────────────────────────────────────────────────────

// Reads the host's own alife time manager; nothing to pass in.
void xrr_world_send_time_changed(XrrNetManager* mgr);
void xrr_world_send_weather_changed(XrrNetManager* mgr, bool changed);

// Peer -> host: forward a peer action's time cost to the shared clock
// (reason = XrrTimeAdvanceReason). Self-gating.
void xrr_world_send_time_advance_request(XrrNetManager* mgr, u16 minutes, u8 reason);

// ── HUD, effectors, mines, screen messages ───────────────────────────────────

void xrr_world_send_hud_timer(XrrNetManager* mgr, u8 action, pcstr timer_id,
                              pcstr string_id, u8 type, u32 value_ms);
void xrr_world_send_effector(XrrNetManager* mgr, u8 kind, pcstr name, u16 id,
                             u8 loop, float param);

// Peer -> host forward of txr_mines.plant_bomb. Self-gating.
void xrr_world_send_mine_plant(XrrNetManager* mgr, pcstr section, u8 mode, u8 delay,
                               float x, float y, float z, u32 lvid, u16 gvid);

// Host -> one peer: a canned screen message (kind + argument). Host-only.
void xrr_world_send_peer_screen_msg(XrrNetManager* mgr, u64 target_netid, u8 kind, pcstr arg);
