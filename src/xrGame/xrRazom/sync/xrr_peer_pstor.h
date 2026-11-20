#pragma once
#include <steam/steamnetworkingtypes.h>
#include <map>

struct lua_State;
struct XrrWriter;
class  XrrNetManager;
struct XrrPeer;
struct XrrReader;
struct XrrUp;
struct XrrDown;

// Key → opaque PSTOR-codec bytes, as both PEER_PSTOR buckets store them.
using XrrPstorByteMap = std::map<xr_string, xr_vector<u8>>;

// PEER_PSTOR: the peer's own non-essential actor-pstor keys, held host-side in
// PeerDb and restored at rejoin. Caps are host-enforced and mirrored at capture.
constexpr u32 XRR_PEER_PSTOR_KEY_MAX   = 64;
constexpr u32 XRR_PEER_PSTOR_VALUE_MAX = 4096;
constexpr u32 XRR_PEER_PSTOR_COUNT_MAX = 256;
constexpr u32 XRR_PEER_PSTOR_TOTAL_MAX = 64 * 1024;

// One bucket's limits; the two channels differ only in value_max.
struct XrrPstorCaps
{
    u32 key_max;
    u32 value_max;
    u32 count_max;
    u32 total_max;
};

constexpr XrrPstorCaps XRR_PEER_PSTOR_CAPS{ XRR_PEER_PSTOR_KEY_MAX, XRR_PEER_PSTOR_VALUE_MAX,
                                            XRR_PEER_PSTOR_COUNT_MAX, XRR_PEER_PSTOR_TOTAL_MAX };

void xrr_peer_pstor_tick(XrrPeer& peer, lua_State* L);

// Peer: immediate report, for a clean leave while the link is still up.
void xrr_peer_pstor_flush(XrrNetManager* mgr, lua_State* L, pcstr reason);

// Peer: flush at level-transition start, m_data channel included; the world end
// after it disarms both.
void xrr_peer_pstor_on_level_change(XrrPeer& peer, lua_State* L);

// Host: DELTA and MDATA. Peer: RESTORE and SNAPSHOT_END.
void xrr_peer_pstor_handle(XrrUp& up);
void xrr_peer_pstor_handle(XrrDown& down);

// Host: always ends with a count==0 terminator, so the peer arms even on an empty bucket.
void xrr_peer_pstor_send_restore(HSteamNetConnection conn, u64 netid);

// Task-id table values merge field-wise: host fields win, the peer's own fields
// survive, fields the host dropped are removed. Everything else plain-applies.
bool xrr_pstor_apply_host_value(lua_State* L, const char* key, size_t klen, XrrReader& rd);

// Shared by both PEER_PSTOR buckets

void xrr_pstor_send_delta_chunk(XrrNetManager* mgr, XrrWriter& writer, u16& count, u8 sub);

// Stores value under key unless a cap refuses it, keeping `total` (the sum of
// map's values) current. Returns the refusing cap's name, or nullptr when stored.
// Host store and peer capture both admit through it in wire order, so the
// peer's copy of the map is the host's.
pcstr xrr_pstor_admit(XrrPstorByteMap& map, u32& total, const XrrPstorCaps& caps,
                      const xr_string& key, const xr_vector<u8>& value);

// Host: stores a [key, len, bytes] run from rd into map under caps; len 0
// deletes. who/tag only label the error lines.
struct XrrPstorStoreStats
{
    u16 stored{ 0 };
    u16 erased{ 0 };
};
XrrPstorStoreStats xrr_pstor_store_delta_entries(XrrReader& rd, XrrPstorByteMap& map,
                                                 const XrrPstorCaps& caps, pcstr who, pcstr tag);
