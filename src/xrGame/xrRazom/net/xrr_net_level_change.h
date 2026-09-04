#pragma once
#include "xrr_net_rpc.h"            // XrrMsgType, XrrLoadKind (send_load_level's `kind`)
#include "xrCore/_vector3d.h"       // Fvector — by reference, but the typedef needs the header
#include "xrCore/_stl_extensions.h" // xr_string — the readiness barrier's out-param

struct PeerPlayerData;
class  XrrNetManager;

// The host level transition and the world (re)load seam. Readers and the
// transition object itself live in xrr_net_level_change.cpp; the two LOAD_LEVEL
// writers are filed one TU over, in xrr_net_send_level.cpp, beside the rest of
// the level-transition RPCs.
//
// What stays on XrrNetManager and why: on_host_level_change writes m_game_loaded
// raw (net/xrr_net_manager.cpp's setter is a 77-line five-job body it
// deliberately does not want), and reset_level_state / clear_level_sync_state /
// on_level_objects_removed clear latches and queues with no public route.

// kind (XrrLoadKind) says what this LOAD_LEVEL is for: transition, save-load
// gear bundle, or its DETACH notice. pd is non-const — re-keyed onto fresh
// ids as written; two senders pass pd=nullptr yet still need health kept
// separate (else level change heals to full). with_seed: true only on a fresh world build.
void xrr_level_send_load_level(XrrNetManager* mgr, u64 peer_netid, pcstr level_name,
                               u32 lvid, u32 gvid,
                               float x, float y, float z, pcstr faction,
                               bool with_seed,
                               PeerPlayerData* pd = nullptr,
                               u8 kind = XRR_LOAD_TRANSITION,
                               float health = 1.f);

// game_mode_flags: bit 0 = story_mode, bit 1 = warfare
// eco_tier: host's Progression-difficulty (economy) tier, 1 = easiest
void xrr_level_send_show_start(XrrNetManager* mgr, u64 peer_netid, pcstr level_name,
                               u32 lvid, u32 gvid,
                               float x, float y, float z, u8 game_mode_flags, u8 eco_tier);

// Host-side: called from Level_network_messages.cpp before M_LOAD_GAME /
// M_RELOAD_GAME processing. Loads the target save's .xrr_peers sidecar, sends a
// detach-only LOAD_LEVEL to peers with data in it — the gear bundle rides a
// second, deferred one from xrr_level_flush_save_load_notify — and SESSION_RESET
// (reason=1) to peers without data. Resets state.
void xrr_level_on_host_save_load(XrrNetManager* mgr, pcstr save_name);

// Sends each queued save-load LOAD_LEVEL now that the loaded world owns the
// generator its gear bundle mints against. See XrrPendingSaveLoadNotify.
void xrr_level_flush_save_load_notify(XrrNetManager* mgr);

// PeerDb world seam — THE single (re)load point. Clears PeerDb, re-reads
// the .xrr_peers sidecar (save loads only), re-binds live peer connections.
// Called from CALifeUpdateManager::load (xrr_on_alife_load) on every world
// creation, and from the host save-load. PeerDb lifetime == world lifetime.
void xrr_level_on_alife_load(XrrNetManager* mgr, pcstr game_name, bool loaded_from_save);

// Peer-side: send PEER_LEVEL_REQUEST to host when the peer enters a level
// changer. Suppresses local transition — host will respond with LOAD_LEVEL.
void xrr_level_send_peer_request(XrrNetManager* mgr, u16 gvid, u32 lvid,
                                 const Fvector& pos, const Fvector& angles);

// Host-side: handle incoming PEER_LEVEL_REQUEST by injecting M_CHANGE_LEVEL
// into the engine pipeline (triggers on_host_level_change naturally).
// Returns true when accepted; `requester` is the sender connection. Only the
// "another peer still loading" refusal reports back to it via PEER_SCREEN_MSG;
// the in-flight and invalid-gvid refusals are log lines only.
bool xrr_level_handle_peer_request(XrrNetManager* mgr, u16 gvid, u32 lvid,
                                   const Fvector& pos, const Fvector& angles,
                                   HSteamNetConnection requester);

// Host-side readiness barrier: true when a connected peer has a character
// but hasn't reported CLIENT_READY yet — blocks the host from starting a
// transition or save load out from under it. Peers still on the faction
// screen never block (their join resumes on its own). Yields the first such nickname.
bool xrr_level_any_peer_in_flight(XrrNetManager* mgr, xr_string& out_nick);
