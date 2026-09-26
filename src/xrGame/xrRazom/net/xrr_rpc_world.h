#pragma once
#include "xrr_net_rpc.h"

struct lua_State;
struct XrrReader;
class  XrrNetManager;

// The shared world's messages: interactables, emissions, clock, weather, HUD.

// false = the message is not ours.
bool xrr_dispatch_world_msg(lua_State* L, XrrMsgType type, XrrReader& rd,
                            HSteamNetConnection sender, const xr_vector<u8>& raw);

// Suppresses the host's GAME_NEWS broadcast for news the other side already
// shows for itself. Nests.
struct XrrNewsBroadcastSuppress
{
    XrrNewsBroadcastSuppress();
    ~XrrNewsBroadcastSuppress();
};

// Interactables, doors, radio

void xrr_world_send_interact(XrrNetManager* mgr, u16 obj_id, u8 type, bool state);

// No-op on the host, which releases directly.
void xrr_world_request_entity_despawn(XrrNetManager* mgr, u16 se_id);

void xrr_world_send_use_intent(XrrNetManager* mgr, pcstr verb, u16 obj_id, u8 state, pcstr args);

// Carries the xr_logic section, not a bool: the receiver re-runs switch_to_section
// so the door physics never welds shut out-of-band.
void xrr_world_send_door_state(XrrNetManager* mgr, u16 obj_id, pcstr section);

void xrr_world_send_radio_channel_state(XrrNetManager* mgr, u8 channel, u8 kind, pcstr name);

// Emissions, anomalies, the pulse

void xrr_world_send_emission_psy(XrrNetManager* mgr, bool is_psy, bool active,
                                 u32 y, u32 mo, u32 d, u32 h, u32 mi, u32 s, u32 delta,
                                 u32 ay, u32 amo, u32 ad, u32 ah, u32 ami, u32 as);

void xrr_world_send_anomaly_zones_sync(XrrNetManager* mgr);

// originator = the connection it came from, Invalid when local.
void xrr_world_send_pulse_anomaly(XrrNetManager* mgr, pcstr level, float x, float y, float z,
                                  HSteamNetConnection originator = k_HSteamNetConnection_Invalid);

// Clock and weather

void xrr_world_send_time_changed(XrrNetManager* mgr);
void xrr_world_send_weather_changed(XrrNetManager* mgr, bool changed);

// reason = XrrTimeAdvanceReason. Self-gating.
void xrr_world_send_time_advance_request(XrrNetManager* mgr, u16 minutes, u8 reason);

// HUD, effectors, mines, screen messages

void xrr_world_send_hud_timer(XrrNetManager* mgr, u8 action, pcstr timer_id,
                              pcstr string_id, u8 type, u32 value_ms);
void xrr_world_send_effector(XrrNetManager* mgr, u8 kind, pcstr name, u16 id,
                             u8 loop, float param);

// Self-gating.
void xrr_world_send_mine_plant(XrrNetManager* mgr, pcstr section, u8 mode, u8 delay,
                               float x, float y, float z, u32 lvid, u16 gvid);

// Composed in the peer's locale. C++ senders only; Lua notices use SCRIPT_EVENT.
void xrr_world_send_peer_screen_msg(XrrNetManager* mgr, u64 target_netid, u8 kind, pcstr arg);

// scope 0 = every other player, 1 = the host, 2 = one peer (target = its netid).
// false = not handed to the network.
bool xrr_script_event_send(XrrNetManager* mgr, u8 scope, u64 target, pcstr name, pcstr args);
