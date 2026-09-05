#pragma once
#include <mutex>
#include <queue>
#include <vector>
// xrr_transport.h pulls in steam_api_common.h + isteamnetworkingsockets.h and
// provides our runtime-dispatching SteamNetworkingSockets() forwarder (the plain
// name is unclaimed by Valve's headers when both STEAMAPI and STANDALONELIB
// macros are defined, which is the xrRazom build mode).
#include "xrr_transport.h"

struct lua_State;

// Wire message type (1 byte, prepended by XrrRpcDispatcher::send_*).  Values are
// an internal contract between this build's writers and readers only — never
// persisted, never seen by Lua (dispatch routes to named OnXxx callbacks), so
// the table does not spell them and the compiler assigns them in row order.
enum class XrrMsgType : u8
{
#define XRR_MSG(name, jf, s) name,
#include "xrr_msg_table.h"
#undef XRR_MSG
};

// Hash of the slot table's row order, carried in HELLO.  Two builds whose
// tables differ number the same message differently, so the host rejects such a
// peer before parsing anything.  Nobody maintains this by hand — that is the
// point.  Defined in xrr_net_rpc.cpp.
u32 xrr_msg_table_fingerprint();

// Reason byte for TIME_ADVANCE_REQUEST — debounce key + log tag.
enum XrrTimeAdvanceReason : u8
{
    XRR_TIME_ADV_FAST_TRAVEL = 0x01,
    XRR_TIME_ADV_WAIT_ITEM   = 0x02,  // Wait.script books (GAMMA) — xrr_patch_wait
};

// Sanity bound on a forwarded advance, checked on both ends. Generous on
// purpose: a travel mod's own coefficients decide the real cost, so this only
// has to catch a garbage caller, never a legitimately long trip.
constexpr u16 XRR_TIME_ADV_MAX_MIN = 43200;   // 30 days

// Sub-action byte for PEER_PSTOR.
enum XrrPeerPstorSub : u8
{
    XRR_PSTOR_DELTA         = 0x00,
    XRR_PSTOR_RESTORE       = 0x01,
    XRR_PSTOR_MDATA         = 0x02,
    XRR_PSTOR_MDATA_RESTORE = 0x03,
    // Empty body. Ends the actor snapshot group the host sends behind LOAD_LEVEL;
    // the peer's first-update wait keys on it (xrr_actor_state_before_first_update.md).
    XRR_PSTOR_SNAPSHOT_END  = 0x04,
};

// Sub-action byte for MCM_AUTHORITY.
enum XrrMcmAuthoritySub : u8
{
    XRR_MCM_SNAPSHOT = 0x00,
    XRR_MCM_DELTA    = 0x01,
    XRR_MCM_REMOVE   = 0x02,
};

// Value tag inside an MCM_AUTHORITY entry. MCM values are never tables, so the
// three scalar kinds are the whole vocabulary (deliberately smaller than the
// pstor serializer's).
enum XrrMcmValueTag : u8
{
    XRR_MCM_TAG_BOOL   = 0,
    XRR_MCM_TAG_NUMBER = 1,
    XRR_MCM_TAG_STRING = 2,
};

// Reason byte for ITEM_REMOVE.
enum XrrItemRemoveReason : u8
{
    XRR_ITEM_REMOVE_DESTROY = 0,  // entity genuinely destroyed → peer releases its copy
    XRR_ITEM_REMOVE_OFFLINE = 1,  // switched offline by distance → peer keeps entity AND id
    XRR_ITEM_REMOVE_RETIRE  = 2,  // dropper's local copy is a phantom (drop id not preserved)
    // CONSUME — DESTROY plus the authority to reach an item in the
    // OWNER'S OWN hands, the one holder DESTROY deliberately refuses.
    // The host's quest machinery consumes turn-in items wherever they are, and
    // under shared ids "wherever" includes a peer's own inventory. Emitted only
    // for an AVATAR-held item inside the host's self-closing quest-consume
    // window — see xrr_arm_quest_consume_window.
    XRR_ITEM_REMOVE_CONSUME = 3,
};

// Per-recipient "it's YOU" sentinel, shared by ITEM_MOVE's destination and
// NPC_DIED's killer: both name an avatar that exactly one recipient cannot
// address, and both are rewritten per-recipient by the host. A gift
// recipient cannot resolve its own avatar's host id — avatars are host-side
// entities with no local mirror of oneself — so the host rewrites the
// destination per-recipient, the way vanilla MP flags a spawn
// M_SPAWN_OBJECT_ASPLAYER for exactly one client. The receiving verb maps it
// to the local actor (the deliberate duty-7 carve-out) and sets flCanSave
// TRUE: the peer's own inventory is peer-authoritative and must persist.
// 0xFFFF stays "the world".
static constexpr u16 XRR_ITEM_DEST_SELF = 0xFFFE;

// Parent/destination sentinel: "the HOST's actor". `0` is a
// RELATIVE id — it names "this machine's actor" on every machine (AC_ID = 0 by
// engine spawn order) — so a bare 0 on the wire is ambiguous by construction:
// a host naming its own actor and a peer reading its own actor produce the
// same number. It bit twice (the gift-to-host swallow, the device_pda
// id collisions). The host substitutes this sentinel wherever it names its own
// actor as a parent, destination or killer; peers resolve it through the dummy
// registry they already have (the host player registers there at host id 0).
// The registry answering 0 means "not yet" — refuse it, never decode it back.
// A raw 0 arriving on the wire is now a bug, and readers say so.
static constexpr u16 XRR_PARENT_HOST_ACTOR = 0xFFFD;

// Op byte for ITEM_INTENT. Ops 0-2 are the peer's reports about its own
// inventory (PeerDb half); 3+ are action verbs whose entity half the host
// performs. Payloads per op are documented at the enum entry.
enum XrrItemIntentOp : u8
{
    XRR_INTENT_ADD          = 0,
    XRR_INTENT_REMOVE       = 1,
    XRR_INTENT_MUTATE       = 2,
    XRR_INTENT_TAKE_GROUND  = 3,   // pick up a free-standing world item
    XRR_INTENT_DROP         = 4,   // drop to the ground
    XRR_INTENT_TAKE         = 5,   // out of a container
    XRR_INTENT_PUT          = 6,   // into a container
    XRR_INTENT_DETACH_ADDON = 7,   // off a container-held weapon
    XRR_INTENT_UNLOAD       = 8,   // a container-held weapon
    XRR_INTENT_BUY          = 9,
    XRR_INTENT_SELL         = 10,
    XRR_INTENT_GIVE         = 11,  // host relays to the recipient
    XRR_INTENT_DISASSEMBLE  = 12,  // a container-held item
};

// Kind byte for MONEY_TRANSFER.
enum XrrMoneyTransferKind : u8
{
    XRR_MONEY_SEND   = 0x00,  // sender → host (→ target)
    XRR_MONEY_REFUND = 0x01,  // host → original sender: target unreachable, credit back
};

// Sub-action byte for PLAYER_NAME_CHANGE.
enum XrrNameChangeSub : u8
{
    XRR_NAME_REQUEST = 0x00,  // peer → host
    XRR_NAME_NOTIFY  = 0x01,  // host → all
    XRR_NAME_REJECT  = 0x02,  // host → requester
};

// LOAD_LEVEL's role byte, written straight after `faction` and always present
// (the inventory block that follows is optional). Widened from a plain
// authoritative-replace bool so a save load can say which of its TWO
// LOAD_LEVELs this is: the reader used to have to infer that from "auth was set
// but no bundle followed", which is exactly the kind of guess a message should
// not require.
enum XrrLoadKind : u8
{
    // Ordinary transition. Bundle present only on a same-level change; the
    // peer's restore is ADDITIVE (it keeps what the engine carried over).
    XRR_LOAD_TRANSITION = 0,

    // Save load, carrying the gear bundle. Authoritative: the bundle IS the
    // loaded save's complete inventory, so the peer drops anything not in it.
    // Also routes the peer to its fresh-rejoin path (handle_load_level's
    // fresh_rejoin) rather than an engine ChangeLevel.
    XRR_LOAD_SAVE_LOAD = 1,

    // Save load, first of two: "leave your world now, the bundle follows".
    // Carries no inventory block. It exists because the bundle cannot be minted
    // until the host's target world is loaded (its ids come from that world's
    // generator), and waiting for that left the peer playing a world the host
    // had already discarded for the length of its own load. Same fresh-rejoin
    // routing as SAVE_LOAD; the bundle arrives on a following SAVE_LOAD while
    // the peer is already rebuilding.
    XRR_LOAD_SAVE_LOAD_DETACH = 2,
};

// Read a LOAD_LEVEL's XrrLoadKind without consuming the message. `raw` is the
// whole frame including the leading XrrMsgType byte. False when the payload
// ends before the kind field. Needed by the peer's boot-in-flight defer, which
// has to route the message before any handler parses it.
bool xrr_peek_load_level_kind(const xr_vector<u8>& raw, u8& out_kind);

// REJECT reason codes (cross into Lua as plain numbers — keep in step with the
// REJECT_REASON_STR table in xrr_net_client.script).
enum XrrNameChangeReason : u8
{
    XRR_NAME_TAKEN_ACTIVE  = 0,  // an active peer already uses the name
    XRR_NAME_TAKEN_HOST    = 1,  // the host uses the name
    XRR_NAME_TAKEN_OFFLINE = 2,  // an offline peer_db entry owns the name
    XRR_NAME_INVALID       = 3,  // empty after sanitize
    XRR_NAME_OK            = 0xFF,  // internal: validation passed (never on the wire)
};

// Sub-action byte for TRANSITION_PENDING.
enum XrrTransitionNotice : u8
{
    XRR_TRANSITION_NOTICE_PENDING = 0x00,  // a transition was accepted: fade + lock input
    XRR_TRANSITION_NOTICE_CANCEL  = 0x01,  // host refused it after announcing: release the fade
};

// Sub-action byte for MUTANT_LOOT.
enum XrrMutantLootSub : u8
{
    XRR_MLOOT_REQUEST = 0x00,  // peer → host
    XRR_MLOOT_STATE   = 0x01,  // host → requesting peer
    XRR_MLOOT_CLOSE   = 0x02,  // peer → host
    XRR_MLOOT_LOOTED  = 0x03,  // host → all peers
};

// Reason byte on ITEM_INTENT REMOVE. Telemetry +
// settlement input: the host's decision to destroy the avatar-held entity is
// taken from the entity's PARENT (still this peer's avatar → destroy), not
// from this byte — a channel that already re-homed the entity (Stage 2-4
// transfers) leaves it parented elsewhere, so the same test stops destroying
// with no edit. The byte names WHY the peer's copy went away.
enum XrrInvRemoveReason : u8
{
    XRR_INV_RM_CONSUMED    = 0,  // eatable husk / addon absorbed into a weapon
    XRR_INV_RM_DEPLETED    = 1,  // emptied ammo box, degraded-to-zero, alife release
    XRR_INV_RM_TRANSFERRED = 2,  // moved to another owner (drop / container / trade / gift)
};

// Field-mask bits for ITEM_INTENT MUTATE payload.
// Only fields whose bit is set are present in the wire after (op, peer_item_id, mask).
// Mirrored verbatim in XrrPeerDb::on_item_mutate so the bit values are the wire.
enum InvFieldMask : u16
{
    INV_F_CONDITION      = 0x0001,  // f32 — peer-side current condition
    INV_F_COUNT          = 0x0002,  // u16 — CWeaponAmmo box stack
    INV_F_AMMO_ELAPSED   = 0x0004,  // u16 — CWeaponMagazined loaded magazine
    INV_F_ADDON_STATE    = 0x0008,  // u8  — scope/silencer/GL bitfield
    INV_F_SLOT           = 0x0010,  // u8  — inventory slot (0xFF unslotted)
    INV_F_PLACE          = 0x0020,  // u8  — eItemPlace
    INV_F_REMAINING_USES = 0x0040,  // u8  — CEatableItem uses
    INV_F_UPGRADES       = 0x0080,  // u8 cnt + sz-prefixed string[] — full list resend
    INV_F_AMMO_TYPE      = 0x0100,  // u8  — CWeapon::m_ammoType (loaded ammo index)
    INV_F_SE_DATA        = 0x0200,  // flag-gated se_object blob (parts/…); deferred
                                    // resync after a discrete condition write — see
                                    // xrr_tick_pending_parts_resync. Read LAST.
    INV_F_GL_GRENADES    = 0x0400,  // u8  — underbarrel GL packed byte (type<<6 | count).
                                    // Read immediately after AMMO_TYPE and BEFORE the
                                    // variable-length SE_DATA blob, despite the higher
                                    // bit value — no message ever combines GL + SE_DATA.
};

// Action codes for MONSTER_CONTROL_EDGE (the `action` byte).  Only JUMP_BEGIN,
// ROT_JUMP_BEGIN and FAKE_DEATH_BEGIN carry a meaningful `arg`; the rest send arg=0.
enum MonsterControlEdge : u8
{
    MCE_JUMP_BEGIN       = 0,  // arg = entry_state (cur<<4)|prev (EStateAnimJump)
    MCE_JUMP_GROUND      = 1,  // arg unused
    MCE_JUMP_END         = 2,  // arg unused
    MCE_ROT_JUMP_BEGIN   = 3,  // arg = flags: bit0 right, bit1 eStopAtOnce, bit2 eRotateOnce
    MCE_ROT_JUMP_END     = 4,  // arg unused
    MCE_PSY_HIT_BEGIN    = 5,  // arg unused
    MCE_PSY_HIT_END      = 6,  // arg unused
    MCE_THREATEN_BEGIN   = 7,  // arg unused
    MCE_THREATEN_END     = 8,  // arg unused
    MCE_FAKE_DEATH_BEGIN = 9,  // arg = zombie anim_triple_death variant index (0..3)
    MCE_FAKE_DEATH_END   = 10, // arg unused
};

// Delta-mask bits for ALIFE_NPC_STATE_BULK entries.
// Only fields whose bit is set are present in the wire payload after (host_id, mask).
enum AiStateMask : u16
{
    AI_POS          = 0x0001,  // position changed > threshold
    AI_YAW          = 0x0002,  // body (model) yaw changed
    AI_AIM          = 0x0004,  // torso yaw or pitch changed
    AI_HEALTH       = 0x0008,  // health changed
    AI_FLAGS        = 0x0010,  // body_state_flags / active_slot / velocity_tier changed.
                               // PLAYER_STATE extends this slice with a trailing u32 mstate
                               // (full actor Moving() bitfield) consumed by the proxy's ported
                               // g_SetAnimation body driver. NPC bulk's AI_FLAGS slice is
                               // unchanged (3 bytes) — separate writer/reader.
    AI_TORCH         = 0x0020, // stalker-only: NPC head-torch on/off (u8 0/1). Reuses the
                               // freed AI_DEAD bit. NPCs have no default torch — sr_light
                               // CREATES device_torch on them at night, so the join inventory
                               // snapshot can't carry it; this delta channel does. Peer drives
                               // MirrorRegistry::ensure_torch/release_torch (Slot + enable(true)
                               // + Switch) so the dynamic-light cone is bone-positioned.
    // AI_ANIM = 0x0040 — REMOVED: MotionID is engine-instance-local, not portable to peer.
    //                    Crashes with _Xrange when played on separately-loaded skeleton.
    //                    Semantic-key approach used instead (AI_PLANNER_STATE).
    AI_PLANNER_STATE = 0x0080, // DEPRECATED — superseded by reliable STALKER_PLANNER_EDGE.
                               // Bit kept reserved so mid-version peers' bulk payloads
                               // decode cleanly.
    AI_WEAPON_STATE  = 0x0100, // weapon state machine (eReload, eFire, etc.) + reload substate
    PLAYER_RADIATION = 0x0200, // player-specific: radiation level (f32)
    PLAYER_LEAN      = 0x0400, // player-specific: torso roll (Q/E peek lean) — f32 radians
    AI_INVULN        = 0x0800, // NPC invulnerability flag (u8 0/1) — mirrors engine invulnerable()
    PLAYER_SHOTS     = 0x1000, // RETIRED — kept reserved (do not reuse the bit).
                               // Was the sampled shots-fired delta on PLAYER_STATE / NPC bulk.
                               // ALL bullet fire (player + NPC) now uses the reliable per-shell
                               // ACTOR_SHOTS / NPC_SHOTS commands. Neither stream sets this bit.
    PLAYER_VEL       = 0x2000, // player-specific: peer's commanded acceleration (NET_SavedAccel,
                               // Fvector f32×3 — wire field name kept for legacy; semantic is accel)
    PLAYER_PHYS      = 0x4000, // player-specific: SPHNetState slice for the predicted-state
                               // pipeline — linear_vel (f32×3) + quaternion (f32×4).  Consumed
                               // by CXrrPeerAvatar::apply_player_state's net_update_A (CActorMP's
                               // native NET_A/CrPr pipeline), which sources SPHNetState.position
                               // from AI_POS and collapses previous_position onto it.
    AI_AIM_TARGET    = 0x8000, // stalker-only: u16 host_id of CSightAction target object
                               // (sentinel 0xFFFF = clear).  Sent on edge only (target
                               // changed or cleared).  Peer overrides head yaw/pitch
                               // per frame via sight().SetPointLookAngles against the
                               // target's live position.  Body yaw stays under wire-angle
                               // control; only head/aim is overridden.
};

// AI_AIM_TARGET sentinel: the aim target is the RECEIVING peer's own avatar.
// A peer has no local object for its own proxy (the join bulk skips it — no
// mirror of yourself — and it is never in the local dummy registry), so the raw
// proxy host id is unresolvable exactly when an NPC aims at that peer, and the
// mirror fell back to bulk-rate wire angles instead of per-frame tracking.
// The host substitutes this value per receiver in the bulk
// writer; xrr_resolve_aim_target maps it to the local Actor(). Older peers that
// don't know the sentinel fail resolve and keep the previous wire-angle
// fallback, so the change is degradation-safe. 0xFFFF stays "no object target".
constexpr u16 XRR_AIM_TARGET_SELF = 0xFFFE;

struct XrrRawMessage
{
    HSteamNetConnection     sender;
    xr_vector<u8>           data;
    u32                     recv_ms = 0;    // GetTickCount() at enqueue (main thread)
};

// Real milliseconds the message currently being dispatched spent waiting in the
// inbound queue. Main-thread only, meaningful inside a handler; 0 for a
// synthesised dispatch that never sat in the queue (HELLO). Lets a handler
// carrying an absolute host-side timestamp credit the sender's clock for the
// wait instead of applying a value that went stale in the backlog.
u32 xrr_msg_queue_wait_ms();

// Thread-safe inbound message queue.
// Both ends run on the main thread: enqueue() from pull_inbound_messages() inside
// update(), dispatch_pending() from the main game tick, which dispatches to Lua.
// The mutex predates that and is kept: the GNS poll thread is one refactor away
// from feeding the queue directly.
class XrrRpcDispatcher
{
public:
    void enqueue(HSteamNetConnection sender, const void* data, u32 size);
    void dispatch_pending(lua_State* L);
    // Drain only join-flow messages (SHOW_START, LOAD_LEVEL, SESSION_RESET)
    // from the queue, re-queuing everything else.  Called before the
    // game-loaded gate so the peer can join from the main menu.
    void dispatch_pending_join(lua_State* L);
    void flush();
    // Drop every queued (and budget-deferred) message of one type. Used to
    // discard level-scoped requests (PEER_LEVEL_REQUEST) that a host transition
    // made stale but that survived the load in the inbound queue.
    void purge_type(XrrMsgType type);
    u32  queue_size() const { std::lock_guard<std::mutex> lk(m_mutex); return (u32)m_queue.size() + (u32)m_deferred.size(); }

    // Called from dispatch_pending — exposed for XrrNetManager to call directly for HELLO
    void dispatch_one(lua_State* L, HSteamNetConnection sender, const xr_vector<u8>& raw,
                      u32 recv_ms = 0);

    // Outbound helpers — called from XrrNetManager RPC methods.
    // The reliable pair returns whether GNS accepted the message. A failed
    // reliable send is a DROP, not a retry, so an edge-triggered sender (one
    // that records "peers have this now" and then stays quiet) must be able to
    // re-arm instead of trusting its own bookkeeping. Callers that have nothing
    // to re-arm ignore the result, as they always have.
    static bool send_reliable(HSteamNetConnection conn, XrrMsgType type,
                              const xr_vector<u8>& payload);
    // Unreliable single-connection send — per-peer counterpart to send_reliable,
    // used by the per-peer AI bulk broadcast.
    static void send_unreliable(HSteamNetConnection conn, XrrMsgType type,
                                const xr_vector<u8>& payload);
    // False if ANY recipient's send failed — a partial fanout is a failure for
    // re-arming purposes, and re-sending to a peer that already got it is a
    // no-op for every idempotent channel.
    static bool broadcast_reliable(const xr_vector<HSteamNetConnection>& peers,
                                   XrrMsgType type, const xr_vector<u8>& payload);
    static void broadcast_unreliable(const xr_vector<HSteamNetConnection>& peers,
                                     XrrMsgType type, const xr_vector<u8>& payload);

private:
    // Shared body of send_reliable and the broadcast fan-out: the invalid-conn
    // check, the stats record, the send, and the drop-never-retry failure log.
    // Takes the framed packet so the fan-out still builds it once.
    static bool send_reliable_pkt(HSteamNetConnection conn, XrrMsgType type,
                                  const xr_vector<u8>& pkt, u32 payload_bytes);

    mutable std::mutex          m_mutex;
    std::queue<XrrRawMessage>   m_queue;
    // Guarded by m_mutex. Armed by enqueue() when a join-flow-candidate type
    // lands; lets dispatch_pending_join early-out in steady state instead of
    // re-splicing the whole queue every frame.
    bool                        m_join_flow_pending{ false };

    // Guarded by m_mutex. A world-gated candidate (STATIC_LIVE_SET) is parked
    // in m_queue waiting for ai().get_alife(). Kept separate from
    // m_join_flow_pending so the parked message re-arms only a cheap world
    // check per frame, not the full swap-and-resplice, during the peer's
    // world-build window.
    bool                        m_world_gated_pending{ false };

    // Messages deferred from previous frame's budget-limited dispatch.
    xr_vector<XrrRawMessage>    m_deferred;
};
