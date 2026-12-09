#pragma once
#include "xrr_net_rpc.h"
#include "xrCore/_vector3d.h"
#include "xrCore/_stl_extensions.h"

struct PeerPlayerData;
struct XrrReader;
class  XrrNetManager;
struct XrrHost;
struct XrrPeer;

// The host level transition and the world (re)load seam.

// LOAD_LEVEL's role byte, straight after `faction` and always present.
enum XrrLoadKind : u8
{
    // Ordinary transition, or a join: WORLD_CREATE follows on the same stream.
    XRR_LOAD_TRANSITION = 0,

    // Host save load: leave your world now. WORLD_CREATE follows only once the host's
    // target world is loaded (its ids come from that generator). Routes the peer to
    // its fresh-rejoin path, not an engine ChangeLevel.
    XRR_LOAD_SAVE_LOAD_DETACH = 1,
};

// Unless kind is the save-load DETACH, WORLD_CREATE and the actor-state group
// follow. pd is re-keyed onto fresh ids as written; with_cut only on a fresh world build.
// yaw is the arrival heading in o_torso.yaw convention (a level changer's angles.y).
// False once a failed world-cut send has closed the peer's connection.
bool xrr_level_send_load_level(XrrHost& host, u64 peer_netid, pcstr level_name,
                               u32 lvid, u32 gvid,
                               float x, float y, float z, float yaw, pcstr faction,
                               bool with_cut,
                               PeerPlayerData* pd = nullptr,
                               u8 kind = XRR_LOAD_TRANSITION,
                               float health = 1.f);

// The WORLD_CREATE half alone, for a DETACH's destination once the host's world
// is loaded. level_name is for the log only.
bool xrr_level_send_world_create(XrrHost& host, u64 peer_netid, pcstr level_name,
                                 pcstr faction, bool with_cut, PeerPlayerData* pd, float health);

// WORLD_CREATE's head: the lease (u16 n + u16[n]), then the host clock (u64 game
// ms, f32 time factor). Read by both the await step and the handler; false if
// malformed.
bool xrr_read_world_create_head(XrrReader& rd, xr_vector<u16>& lease, u64& host_ms, float& tf);

// game_mode_flags: bit 0 = story_mode; the other new-game modes ride WORLD_CREATE
// eco_tier: host's Progression-difficulty (economy) tier, 1 = easiest
void xrr_level_send_show_start(XrrHost& host, u64 peer_netid, pcstr level_name,
                               u32 lvid, u32 gvid,
                               float x, float y, float z, u8 game_mode_flags, u8 eco_tier);

// Host, before M_LOAD_GAME / M_RELOAD_GAME: a DETACH-only LOAD_LEVEL to peers in
// the save's sidecar, SESSION_RESET (reason=1) to the rest.
void xrr_level_on_host_save_load(pcstr save_name);

// Must run after the load: the bundle mints against the loaded world's generator.
void xrr_level_flush_save_load_notify(XrrHost& host);

// The single PeerDb (re)load point; PeerDb lifetime == world lifetime.
void xrr_level_on_alife_load(XrrNetManager* mgr, pcstr game_name, bool loaded_from_save);

void xrr_level_send_peer_request(XrrPeer& peer, u16 gvid, u32 lvid,
                                 const Fvector& pos, const Fvector& angles);

// True when accepted. Only the "another peer still loading" refusal is reported
// back to `requester_netid`.
bool xrr_level_handle_peer_request(XrrHost& host, u16 gvid, u32 lvid,
                                   const Fvector& pos, const Fvector& angles,
                                   u64 requester_netid);

// True while a peer with a character is not yet live; yields its nickname.
// Peers still on the faction screen never block.
bool xrr_level_any_peer_in_flight(XrrHost& host, xr_string& out_nick);

// The world-start gate (host): a world rebuild arms it; the new world waits paused behind the
// load screen until every peer is in, then the host's prompt dismissal starts every world.
// world_live flags the new world's first pass (any thread); the tick, from tick_host on every
// frame, pauses, waits and shows the prompt; reset releases it at session end.
void xrr_start_gate_arm(pcstr why);
void xrr_start_gate_world_live();
void xrr_start_gate_tick(XrrHost& host, bool live);
void xrr_start_gate_reset();
// No world waiting on a start: a peer that goes live is started at once.
bool xrr_start_gate_open();

// The load screen's status line (the tip-number line); nullptr clears it.
void xrr_level_set_load_status(pcstr text);
