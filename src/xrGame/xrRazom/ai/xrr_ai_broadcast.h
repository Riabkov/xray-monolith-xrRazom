#pragma once
#include "../core/xrr_buf.h"
#include "../net/xrr_net_rpc.h"
#include <unordered_set>

// One UDP packet: an unreliable message that fragments is lost whole if any fragment drops.
constexpr u32 XRR_BULK_CHUNK_BYTES = 1100;

// Distance bands, squared metres.
constexpr float XRR_BAND_NEAR_SQ  =   50.f *  50.f;   //   0 –  50 m
constexpr float XRR_BAND_MID_SQ   =  100.f * 100.f;   //  50 – 100 m
constexpr float XRR_BAND_FAR_SQ   =  200.f * 200.f;   // 100 – 200 m

// Ticks between sends per band, at a ~60 Hz base tick.
constexpr u32   XRR_SKIP_NEAR     =  1;   // every tick (~60 Hz)
constexpr u32   XRR_SKIP_MID      =  3;   // every 3rd tick (~20 Hz)
constexpr u32   XRR_SKIP_FAR      =  6;   // every 6th tick (~10 Hz)  — 100-200 m
constexpr u32   XRR_SKIP_VERY_FAR =  8;   // every 8th tick (~7.5 Hz) — >200 m

// Max entities extracted (+ edge-dispatched) per tick.
constexpr u32   XRR_AMORT_CAP     = 20;

// Per-peer view-relevance LOD: the same cone shape as xrr_peer_wants_crow,
// measured per receiving peer. Out-of-cone NPCs are throttled, never frozen.
constexpr float XRR_TX_CORE_SQ            =  30.f *  30.f;  // always in-cone within 30 m (any dir)
constexpr float XRR_TX_RADIUS_SQ          = 200.f * 200.f;  // cone reach (= FAR band edge)
constexpr float XRR_TX_COS2               = 0.117f;         // cos(70°)^2 → ~140° wedge (as crow)
constexpr u32   XRR_SKIP_OUT_OF_CONE      = 12;             // out-of-cone rate floor (~5 Hz)
constexpr u32   XRR_CONE_LEAVE_GRACE_TICKS = 18;            // hold in-cone ~0.3 s after leaving

// Scope tier: for targets inside a zoomed peer's wedge it overrides the distance
// band and reach. xrr_peer_wants_crow must widen in lockstep, or the host still
// advances those targets at schedule rate and the extra sends carry nothing new.
constexpr float XRR_SCOPE_TX_RADIUS_SQ    = 600.f * 600.f;  // scope sightline reach (x8/x10 + binoc)
constexpr float XRR_SCOPE_TX_COS2         = 0.933f;         // cos(15°)^2; margin for body yaw lagging the camera
constexpr u32   XRR_SCOPE_SKIP            =  3;             // ~20 Hz in-scope

// Receive-side thinning keeps only the last few bulks per sender per frame, so a
// peer's per-tick payload must fit one chunk. Worst-case entry is 41 B; the
// header (u32 tick, u32 host_ms, u16 count) is 10 B.
constexpr u32   XRR_MAX_ENTRY_BYTES       = 48;
static_assert(XRR_AMORT_CAP * XRR_MAX_ENTRY_BYTES + 10 <= XRR_BULK_CHUNK_BYTES,
              "AI bulk must fit one chunk/peer/tick (receive-side thinning drops older chunks)");

struct PeerSentState
{
    Fvector pos;
    float   body_yaw    { 0.f };
    float   torso_yaw   { 0.f };
    float   torso_pitch { 0.f };
    float   health      { 0.f };
    u8      flags       { 0 };   // body_state_flags byte
    u8      slot        { 0xFF };
    u8      velocity_tier{ 0 };
    u8      invulnerable  { 0 };       // last transmitted invulnerable() state
    u8      weapon_state  { 0 };       // CWeapon::EWeaponStates (eIdle, eReload, eFire, etc.)
    u8      weapon_substate { 0 };     // CWeapon::EWeaponSubStates (reload begin/process/end)
    u8      torch_on        { 0 };     // last transmitted head-torch on/off (stalker-only, AI_TORCH)
    u16     aim_target_host_id { 0xFFFF }; // 0xFFFF = no object-typed sight target
    u32     last_sent_tick { 0 };      // heartbeat anchor (real wire sends only)
    // Advanced on every delta check, sent or not. Kept apart from last_sent_tick,
    // which advancing on clean checks would silence the heartbeat.
    u32     last_checked_tick { 0 };
    // Last tick the cone test was true (0 = never); anchors the cone leave grace.
    u32     last_in_tick   { 0 };
};

// Per entity, not per peer, so edges fire exactly once.
struct AiSentState
{
    u8        planner_state   { u8(-1) }; // STALKER_PLANNER_EDGE rising-edge baseline (u8(-1)=unknown)
    u8        last_xrr_action { 0 };      // CBaseMonster::xrr_action — monster control-edge baseline
    xr_string last_weapon_section;        // weapon-change detection baseline
    // 0 = no torch; while 0, rescanned only every HEARTBEAT_TICKS.
    u16       torch_item_id     { 0 };
    u32       torch_next_rescan { 0 };
};

class CObject;

// `obj` is never dereferenced: it is compared with each tick's fresh net_Find
// result, and a mismatch (id recycled) re-classifies. Use `mon` only after that check.
struct NpcClass
{
    CObject*              obj        { nullptr };
    class CCustomMonster* mon        { nullptr };  // null after classify → not stalker/monster
    bool                  is_stalker { false };
    bool                  is_proxy   { false };    // "stalker_xrr_proxy" section
    bool                  classified { false };
};

struct AiEntityState;

// Host side only; each peer gets its own ALIFE_NPC_STATE_BULK.
class XrrAiBroadcast
{
public:
    XrrAiBroadcast() = default;

    void on_host_tick(u32 dt_ms, class XrrNetManager* mgr);

    void reset();

    // Also drops the entity from the scan registry.
    void prune_entity(u32 host_id);

    // Must run on disconnect: a rejoin can reuse the netid.
    void prune_peer(u64 netid);

    // Callers must keep player dummies out.
    void add_alive_npc(u32 host_id);

    void note_npc_shot(u32 host_id);

    // Every host tick, independent of the view-gated bulk cadence.
    void flush_npc_shots(class XrrNetManager* mgr);

    // Coalesces the tick's MONSTER_CONTROL_EDGE / STALKER_PLANNER_EDGE /
    // ALIFE_NPC_WEAPON_CHANGE into one NPC_EDGE_BATCH. No gating: callers decide.
    void queue_edge(XrrMsgType inner, const xr_vector<u8>& payload);
    void flush_edges(class XrrNetManager* mgr);

    const xr_hash_map<u32, NpcClass>& alive_npcs() const { return m_alive_npcs; }

private:
    u32 target_period_ms(u32 registry_size, u32 peer_count) const;

    void extract_and_dispatch_global(class XrrNetManager* mgr, u32 host_id,
                                     class CCustomMonster* mon, bool is_stalker,
                                     AiEntityState& cur);

    // Seeds NPCs that came online before the session started.
    void backfill_alive_npcs(class XrrNetManager* mgr);

    xr_hash_map<u32, AiSentState>  m_sent;
    // m_peer_sent[host_id][peer netid]
    xr_hash_map<u32, xr_hash_map<u64, PeerSentState>> m_peer_sent;
    xr_hash_map<u32, NpcClass>     m_alive_npcs;
    xr_hash_map<u32, u32>          m_pending_shots;
    // Held in final wire order: a u16 count placeholder patched at flush, then
    // { u8 inner, u16 len, bytes } entries. m_edge_count is the wire count.
    XrrWriter                      m_edge_buf;
    u16                            m_edge_count { 0 };
    bool                           m_alive_npcs_seeded { false };
    u32                            m_tick  { 0 };
    u32                            m_accum { 0 };
    u32                            m_cursor { 0 };
};
