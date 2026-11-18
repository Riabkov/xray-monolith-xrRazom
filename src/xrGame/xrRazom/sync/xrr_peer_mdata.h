#pragma once
#include "xrr_peer_pstor.h"

struct lua_State;
struct PeerPlayerData;
struct XrrWriter;
class  XrrNetManager;
struct XrrPeer;
struct XrrReader;

// The peer m_data channel: a peer never saves, so vanilla never fires
// save_state / load_state for it and every m_data-backed mod starts empty.
// The manifest in xrr_peer_mdata.script bounds what travels; PEER_PSTOR sub
// 0x02 carries it up as per-key deltas and WORLD_CREATE hands the assembled
// blob back at the next join.

// Manifest values dwarf pstor ones, so this bucket has its own per-key cap.
constexpr u32 XRR_PEER_MDATA_VALUE_MAX = 32 * 1024;

constexpr XrrPstorCaps XRR_PEER_MDATA_CAPS{ XRR_PEER_PSTOR_KEY_MAX, XRR_PEER_MDATA_VALUE_MAX,
                                            XRR_PEER_PSTOR_COUNT_MAX, XRR_PEER_PSTOR_TOTAL_MAX };

// Bounds the ASSEMBLED blob, which adds a tag, length and key per entry: the
// value-sum cap would reject a legitimately full bucket and the gear bundle with it.
constexpr u32 XRR_PEER_MDATA_BLOB_MAX =
    XRR_PEER_PSTOR_TOTAL_MAX + XRR_PEER_PSTOR_COUNT_MAX * (XRR_PEER_PSTOR_KEY_MAX + 8) + 256;

// Push the live m_data table, or nothing on false. A load replaces its identity,
// so callers re-read it rather than cache it.
bool xrr_mdata_push_state(lua_State* L);

// Peer: diffs every manifest key against what the host holds. Never fires
// save_state, which scales with online-NPC count. No-op until the channel arms.
void xrr_peer_mdata_tick(XrrPeer& peer, lua_State* L);

// Peer: a boundary — fire save_state, then sweep, so copy-class keys (rebuilt
// inside save_state, invisible to a live read) reach the host too. Only
// `final` (end_session) earns the error prefix on a skipped boundary.
void xrr_peer_mdata_send(XrrNetManager* mgr, lua_State* L, pcstr reason, bool final = false);

// Peer: the boundary above, then disarm: the new VM's m_data is a fresh
// skeleton until the WORLD_CREATE blob lands, and sweeping that would delete
// the host's every key. The blob re-seeds the cache, except on a cross-level
// move, which sends none and keeps the cache the flush left.
void xrr_peer_mdata_on_level_change(XrrNetManager* mgr, lua_State* L);

// Peer: overlay the blob and fire load_state at world-create, ahead of the
// gear. `at` is the host game time behind the bytes (0 = unknown). Returns
// false — channel stays disarmed — when nothing applied.
bool xrr_peer_mdata_apply(lua_State* L, const xr_vector<u8>& blob, u64 at);

// Peer: the world-ready one-shot behind a world-create apply — the save_state
// prime, then the arm. Called every tick behind the caller's world-live gate.
void xrr_peer_mdata_fire_if_ready(XrrPeer& peer, lua_State* L);

// Host: store one peer delta (PEER_PSTOR sub 0x02).
void xrr_peer_mdata_handle(XrrUp& c);

// Host: concatenate a peer's stored keys into the WORLD_CREATE blob. An empty
// map writes nothing — the peer's apply reads a zero-length blob as its first
// session. The store time travels beside the block, not inside it.
void xrr_peer_mdata_assemble(const PeerPlayerData& pd, XrrWriter& out);

bool xrr_peer_mdata_split_blob(const xr_vector<u8>& bytes, XrrPstorByteMap& out);

void xrr_peer_mdata_reset();
