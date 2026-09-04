#pragma once
#include "../core/xrr_buf.h"
#include "../net/xrr_net_rpc.h"  // XrrMsgType (queue_edge)
#include <unordered_set>

// Maximum payload size for unreliable bulk messages.
// GNS silently drops unreliable packets over ~1200 bytes on relay connections.
// We use 1100 to leave headroom for headers and future field expansion.
constexpr u32 XRR_BULK_CHUNK_BYTES = 1100;

// Distance-based broadcast bands (squared, in meters²).
constexpr float XRR_BAND_NEAR_SQ  =   50.f *  50.f;   //   0 –  50 m
constexpr float XRR_BAND_MID_SQ   =  100.f * 100.f;   //  50 – 100 m
constexpr float XRR_BAND_FAR_SQ   =  200.f * 200.f;   // 100 – 200 m

// Tick-skip intervals per band: how many ticks between sends.
// Base tick rate = 60 Hz (period 16 ms under normal load; coarser under heavy load).
constexpr u32   XRR_SKIP_NEAR     =  1;   // every tick (~60 Hz)
constexpr u32   XRR_SKIP_MID      =  3;   // every 3rd tick (~20 Hz)
constexpr u32   XRR_SKIP_FAR      =  6;   // every 6th tick (~10 Hz)  — 100-200 m
constexpr u32   XRR_SKIP_VERY_FAR =  8;   // every 8th tick (~7.5 Hz) — >200 m (barely visible
                                          // naked-eye; scoped peers get the scope tier below)

// Per-tick amortization cap: max entities EXTRACTED (+ edge-dispatched) per tick.
// Extraction is the expensive shared pass; per-peer delta+write is cheap on top.
constexpr u32   XRR_AMORT_CAP     = 20;

// ── Per-peer view-relevance LOD (transmission side) ─────────────────────────────
// Each peer receives only the NPCs relevant to ITS position + view-cone, at a rate
// that's high in-cone and reduced (never frozen) out-of-cone. Mirrors the engine's
// frustum-driven update model and the production-side crow bubble. Reuses the same
// cone shape as xrr_peer_wants_crow (core sphere + ~140° horizontal forward wedge),
// measured per receiving peer. The host actor is NOT a viewer here — it renders the
// real NPCs locally and never receives this stream.
constexpr float XRR_TX_CORE_SQ            =  30.f *  30.f;  // always in-cone within 30 m (any dir)
constexpr float XRR_TX_RADIUS_SQ          = 200.f * 200.f;  // cone reach (= FAR band edge)
constexpr float XRR_TX_COS2               = 0.117f;         // cos(70°)^2 → ~140° wedge (as crow)
constexpr u32   XRR_SKIP_OUT_OF_CONE      = 12;             // out-of-cone rate floor (~5 Hz)
constexpr u32   XRR_CONE_LEAVE_GRACE_TICKS = 18;            // hold in-cone ~0.3 s after leaving

// ── Scope tier ──────────────────────────────────────────────────────────────────
// When a peer is scoped/glassing (FLAG_AIM / IsZoomed — covers binoculars and x8/x10
// optics), magnification turns even sub-degree position steps into visible teleports,
// so distant in-scope targets need a near-full rate the distance bands don't give.
// A scoped peer is looking down a thin, long sightline at very few NPCs, so a narrow
// wedge with extended reach is cheap. This OVERRIDES the distance band (and the 200 m
// XRR_TX_RADIUS_SQ reach cap) only for targets inside the scope wedge; everything else
// keeps the cheap default. The host-sim side (xrr_peer_wants_crow) is extended in
// lockstep so the host actually advances these targets per-frame — broadcast rate is
// useless if the host integrates their locomotion at schedule rate (a few Hz).
constexpr float XRR_SCOPE_TX_RADIUS_SQ    = 600.f * 600.f;  // scope sightline reach (x8/x10 + binoc)
constexpr float XRR_SCOPE_TX_COS2         = 0.933f;         // cos(15°)^2 → ~30° wedge (margin over the
                                                           // body-yaw-vs-camera lag; tighten for less cost)
constexpr u32   XRR_SCOPE_SKIP            =  3;             // ~20 Hz in-scope (proven smooth under zoom)

// Single-chunk-per-peer-per-tick invariant: the receive-side thinning keeps only the
// last few ALIFE_NPC_STATE_BULK per sender per frame (XRR_AI_BULK_KEEP in
// xrr_net_rpc.cpp), so a peer's per-tick payload must still fit in one chunk.
// Worst-case write_state_wire entry (all delta bits) is 42 B → round to 48.
// Header = u32 tick + u32 host_ms + u16 count = 10 B.
constexpr u32   XRR_MAX_ENTRY_BYTES       = 48;
static_assert(XRR_AMORT_CAP * XRR_MAX_ENTRY_BYTES + 10 <= XRR_BULK_CHUNK_BYTES,
              "AI bulk must fit one chunk/peer/tick (receive-side thinning drops older chunks)");

// Per-(entity, peer) snapshot of the last state transmitted to ONE peer. Drives that
// peer's delta mask (only changed fields go on its wire), its view-LOD throttle +
// heartbeat, and the cone hysteresis. Stored in m_peer_sent[host_id][netid].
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
    u16     aim_target_host_id { 0xFFFF }; // last transmitted CSightAction target host_id
                                           // (0xFFFF = sight non-object-typed / cleared)
    u32     last_sent_tick { 0 };      // heartbeat anchor (real wire sends only)
    // Eligibility-throttle anchor: advanced on every delta check (send or clean
    // mask==0 skip), so an unchanged NPC leaves the eligibility pool for a full
    // band interval instead of being re-extracted every tick. Kept separate from
    // last_sent_tick — advancing that on clean checks would silence the heartbeat.
    u32     last_checked_tick { 0 };
    // View-cone leave-grace anchor: last tick the geometric cone test was true
    // (0 = never in cone). relevance_skip keeps the entity "in" for
    // XRR_CONE_LEAVE_GRACE_TICKS after it leaves, so a fast peer turn doesn't clip
    // an NPC mid-stream.
    u32     last_in_tick   { 0 };
};

// Per-entity (NOT per-peer) baseline for the things computed/sent ONCE per entity:
// reliable rising-edge messages and weapon-change detection. Stored in
// m_sent[host_id]. Kept separate from PeerSentState so edges fire exactly once.
struct AiSentState
{
    u8        planner_state   { u8(-1) }; // STALKER_PLANNER_EDGE rising-edge baseline (u8(-1)=unknown)
    u8        last_xrr_action { 0 };      // CBaseMonster::xrr_action — monster control-edge baseline
    xr_string last_weapon_section;        // weapon-change detection baseline
    // Torch cache: id of this stalker's CTorch inventory item (0 = none found).
    // Replaces the per-tick smart_cast walk over inventory().m_all. Resolved by
    // net_Find + re-validated (still a CTorch, still parented to this stalker);
    // while empty, re-scanned only every HEARTBEAT_TICKS — sr_light attaching a
    // torch at dusk is seen within ~2.5 s (AI_TORCH is a cosmetic light cone).
    u16       torch_item_id     { 0 };
    u32       torch_next_rescan { 0 };
};

class CObject;

// Per-entity classification, resolved ONCE per entity lifetime (audit plan 4A).
// `obj` is the raw pointer the classification was made for: it is NEVER
// dereferenced directly — each tick the fresh net_Find result is compared
// against it, and on mismatch (id recycled / object recreated) the entry is
// re-classified. Only after that pointer-equality check may `mon` be used.
struct NpcClass
{
    CObject*              obj        { nullptr };
    class CCustomMonster* mon        { nullptr };  // null after classify → not stalker/monster
    bool                  is_stalker { false };
    bool                  is_proxy   { false };    // "stalker_xrr_proxy" section
    bool                  classified { false };
};

// Defined in xrr_ai_broadcast.cpp — the per-tick extracted state for one entity,
// passed from the once-per-entity extract+edge pass to the per-peer delta/write pass.
struct AiEntityState;

// Host-side broadcast loop: capped at ~60 Hz (16 ms period under normal load;
// 33 / 66 ms under heavy / extreme NPC×peer load). Per-peer view-relevance LOD then
// decides, for each peer, which NPCs to include and at what rate (high in its view
// cone, reduced out-of-cone). Each peer receives its own ALIFE_NPC_STATE_BULK packet.
//
// Called from XrrNetManager::update() — host side only.
class XrrAiBroadcast
{
public:
    XrrAiBroadcast() = default;

    // Advance by dt_ms milliseconds.  Emits a bulk packet when the period elapses.
    void on_host_tick(u32 dt_ms, class XrrNetManager* mgr);

    // Forget all cached state (e.g. on level transition).
    void reset();

    // Remove cached state for a single entity (death / offline).
    // Also erases the entity from m_alive_npcs — the scan loop's registry —
    // so the existing xrr_on_entity_die call site doesn't need a second hook.
    void prune_entity(u32 host_id);

    // Drop all per-(entity,peer) baselines for a peer that disconnected. Frees the
    // inner-map entries across every entity and guards against netid reuse on rejoin.
    // Called from the disconnect path (xrr_proxy_release / remove_peer).
    void prune_peer(u64 netid);

    // Add a host-local NPC (CAI_Stalker / CBaseMonster) to the scan registry.
    // Called from xrr_on_object_net_spawn for the "regular NPC" branch.
    // Player dummies are filtered out at the call site so they never enter.
    void add_alive_npc(u32 host_id);

    // Accumulate one fired shell for a host-owned NPC (called from xrr_on_weapon_shot
    // via CWeaponMagazined::OnShot). Coalesced per tick; flushed by flush_npc_shots.
    void note_npc_shot(u32 host_id);

    // Broadcast the accumulated per-NPC shell counts as a single reliable NPC_SHOTS
    // message to all peers, then clear. Called every host tick from
    // XrrNetManager::update (independent of the view-gated AI bulk cadence — shots
    // are discrete edge events, not throttled state). No-op when nothing fired.
    void flush_npc_shots(class XrrNetManager* mgr);

    // NPC_EDGE_BATCH (audit item 11): per-tick coalescing for the three reliable
    // per-NPC edge families — MONSTER_CONTROL_EDGE, STALKER_PLANNER_EDGE,
    // ALIFE_NPC_WEAPON_CHANGE. Call sites that used to send_rpc_all one of those
    // three directly now call queue_edge with the same XrrMsgType + payload;
    // flush_edges coalesces whatever queued this tick into one reliable send.
    // Same host-gating discipline as flush_npc_shots — queue_edge does no gating
    // of its own, it only accumulates what its callers already decided to send.
    void queue_edge(XrrMsgType inner, const xr_vector<u8>& payload);
    void flush_edges(class XrrNetManager* mgr);

    // Read-only view of the alive-NPC registry (host_id → cached classification).
    // Consumed by the per-frame crow-set rebuild (xrr_crow_set_rebuild) so the
    // sim-side bubble iterates the same population the broadcast tracks.
    const xr_hash_map<u32, NpcClass>& alive_npcs() const { return m_alive_npcs; }

private:
    u32 target_period_ms(u32 registry_size, u32 peer_count) const;

    // Once per entity per tick: extract state into `cur`, fire the reliable rising-edge
    // messages (jump / monster-control / planner) + run weapon-change detection
    // against the entity-global baseline (m_sent[host_id]). Peer-independent.
    void extract_and_dispatch_global(class XrrNetManager* mgr, u32 host_id,
                                     class CCustomMonster* mon, bool is_stalker,
                                     AiEntityState& cur);

    // One-shot backfill: scan Level().Objects to seed m_alive_npcs with NPCs
    // that came online before session-start (and therefore missed the
    // xrr_on_object_net_spawn add path, which gates on is_session_active).
    // Runs lazily on the first on_host_tick after reset.
    void backfill_alive_npcs(class XrrNetManager* mgr);

    // Entity-global baselines (edges / weapon-change), keyed host_id.
    xr_hash_map<u32, AiSentState>  m_sent;
    // Per-(entity, peer) delta baselines, keyed m_peer_sent[host_id][peer-netid].
    xr_hash_map<u32, xr_hash_map<u64, PeerSentState>> m_peer_sent;
    // Alive-NPC registry with once-per-lifetime classification (see NpcClass).
    xr_hash_map<u32, NpcClass>     m_alive_npcs;
    // Per-NPC shells fired since the last flush_npc_shots (host_id → count).
    // Filled by note_npc_shot from the per-shell OnShot hook, drained each tick.
    xr_hash_map<u32, u32>          m_pending_shots;
    // NPC_EDGE_BATCH accumulator, held in final wire order: a u16 entry-count
    // placeholder patched by flush_edges, then the pre-framed
    // { u8 inner, u16 len, bytes } entries queue_edge appends. Assembling the
    // message in place is what keeps a busy tick free of per-edge writers and of
    // a second full copy at flush. m_edge_count doubles as the wire entry_count,
    // so the flush never needs a tally pass.
    XrrWriter                      m_edge_buf;
    u16                            m_edge_count { 0 };
    bool                           m_alive_npcs_seeded { false };
    u32                            m_tick  { 0 };
    u32                            m_accum { 0 };
    u32                            m_cursor { 0 };
};
