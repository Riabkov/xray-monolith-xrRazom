#pragma once
#include <deque>
#include <mutex>
#include <vector>
#include "xrr_transport.h"

struct lua_State;

// Values follow table row order: an in-build contract, never persisted or seen by Lua.
enum class XrrMsgType : u8
{
#define XRR_MSG(name, jf, dir, short_name) name,
#include "xrr_msg_table.h"
#undef XRR_MSG
};

// A row's declared direction: UP = peer → host, DOWN = host → peer.
enum class XrrDir : u8 { UP, DOWN, ANY };

// Hash of the slot table's row order, carried in HELLO.
u32 xrr_msg_table_fingerprint();

// Reason byte for TIME_ADVANCE_REQUEST — debounce key + log tag.
enum XrrTimeAdvanceReason : u8
{
    XRR_TIME_ADV_FAST_TRAVEL = 0x01,
    XRR_TIME_ADV_WAIT_ITEM   = 0x02,  // Wait.script books (GAMMA)
};

// Only catches a garbage caller; a travel mod's own coefficients set the real cost.
constexpr u16 XRR_TIME_ADV_MAX_MIN = 43200;   // 30 days

// Sub-action byte for PEER_PSTOR.
enum XrrPeerPstorSub : u8
{
    XRR_PSTOR_DELTA         = 0x00,
    XRR_PSTOR_RESTORE       = 0x01,
    XRR_PSTOR_MDATA         = 0x02,   // the restore direction rides WORLD_CREATE
    // Empty body. Ends the actor snapshot group behind LOAD_LEVEL; the peer's
    // first-update wait keys on it.
    XRR_PSTOR_SNAPSHOT_END  = 0x04,
};

// Sub-action byte for MCM_AUTHORITY.
enum XrrMcmAuthoritySub : u8
{
    XRR_MCM_SNAPSHOT = 0x00,
    XRR_MCM_DELTA    = 0x01,
    XRR_MCM_REMOVE   = 0x02,
};

// Value tag inside an MCM_AUTHORITY entry.
enum XrrMcmValueTag : u8
{
    XRR_MCM_TAG_BOOL   = 0,
    XRR_MCM_TAG_NUMBER = 1,
    XRR_MCM_TAG_STRING = 2,
};

// Reason byte for ITEM_REMOVE; every reason releases the local copy.
enum XrrItemRemoveReason : u8
{
    XRR_ITEM_REMOVE_DESTROY = 0,  // entity genuinely destroyed → peer releases its copy
    XRR_ITEM_REMOVE_RETIRE  = 2,  // dropper's local copy is a phantom (drop id not preserved)
    // A quest turn-in consumed an avatar-held item: DESTROY to the receiver, and no
    // owner echo will come.
    XRR_ITEM_REMOVE_CONSUME = 3,
};

// "It's YOU", for ITEM_MOVE's destination and NPC_DIED's killer: a peer has no local
// object for its own avatar, so the host rewrites that id per recipient. 0xFFFF stays "the world".
static constexpr u16 XRR_ITEM_DEST_SELF = 0xFFFE;

// "The HOST's actor", sent wherever the host names its own actor: id 0 is relative
// (every machine's own actor). Peers resolve it through the dummy registry, where 0
// means "not yet" — refuse it, never decode it back. A raw 0 on the wire is a bug.
static constexpr u16 XRR_PARENT_HOST_ACTOR = 0xFFFD;

// The receiving peer's own actor, on an ITEM_SPAWN the host created inside that
// peer's avatar — the avatar's id names nothing on the owner's machine.
static constexpr u16 XRR_PARENT_OWN_ACTOR = 0xFFFC;

// Op byte for ITEM_INTENT. 0-2 report the peer's own inventory (PeerDb); 3+ are
// verbs whose entity half the host performs.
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
    XRR_INTENT_UNLOAD       = 8,   // a container-held weapon, or one on the ground (kind 2)
    XRR_INTENT_BUY          = 9,
    XRR_INTENT_SELL         = 10,
    XRR_INTENT_GIVE         = 11,  // host relays to the recipient
    XRR_INTENT_DISASSEMBLE  = 12,  // a container-held item
    // A report of a field the peer ALREADY wrote on a container-held item, not a request.
    // Payload: kind u8, cont_id u32, item_id u16, mask u16, then xrr_write_inv_fields.
    XRR_INTENT_CONTAINER_MUTATE = 13,
};

// The `kind` byte after the op on every container ITEM_INTENT. 0/1 match XrrSnapKind
// Box/Corpse but 2 does not: here it is GROUND (UNLOAD only; the id is the weapon's own).
enum XrrIntentContKind : u8 { XRR_CONT_BOX = 0, XRR_CONT_CORPSE = 1, XRR_CONT_GROUND = 2, XRR_CONT_NONE = 0xFF };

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

// Reason byte on ITEM_INTENT REMOVE. The host decides whether to destroy from the
// entity's PARENT (still this peer's avatar), never from this byte.
enum XrrInvRemoveReason : u8
{
    XRR_INV_RM_CONSUMED    = 0,  // eatable husk / addon absorbed into a weapon
    XRR_INV_RM_DEPLETED    = 1,  // emptied ammo box, degraded-to-zero, alife release
    XRR_INV_RM_TRANSFERRED = 2,  // moved to another owner (drop / container / trade / gift)
};

// Field-mask bits for the ITEM_INTENT MUTATE payload; the values are wire format.
// Only fields whose bit is set follow (op, peer_item_id, mask).
enum InvFieldMask : u16
{
    INV_F_CONDITION      = 0x0001,  // f32 — peer-side current condition
    INV_F_COUNT          = 0x0002,  // u16 — CWeaponAmmo box stack
    INV_F_AMMO_ELAPSED   = 0x0004,  // u16 — CWeaponMagazined loaded magazine
    INV_F_ADDON_STATE    = 0x0008,  // u8 addon_state (scope/silencer/GL bits)
                                    // + u8 scope_index (which optic the scope bit means)
    INV_F_SLOT           = 0x0010,  // u8  — inventory slot (0xFF unslotted)
    INV_F_PLACE          = 0x0020,  // u8  — eItemPlace
    INV_F_REMAINING_USES = 0x0040,  // u8  — CEatableItem uses
    INV_F_UPGRADES       = 0x0080,  // u8 cnt + sz-prefixed string[] — full list resend
    INV_F_AMMO_TYPE      = 0x0100,  // u8  — CWeapon::m_ammoType (loaded ammo index)
    INV_F_SE_DATA        = 0x0200,  // flag-gated se_object blob (parts/…). Read LAST.
    INV_F_GL_GRENADES    = 0x0400,  // u8  — underbarrel GL packed byte (type<<6 | count).
                                    // Read right after AMMO_TYPE, before SE_DATA.
    INV_F_FIXED          = 0x0800,  // u8  — physics shell pinned; when set, the host's pose
                                    // follows (pos + euler, 6 f32). Host → all only, alone
                                    // in its mask. Read after GL_GRENADES, before SE_DATA.
    INV_F_ATTACHED       = 0x1000,  // u8  — bone-attached to its owner (CAttachableItem).
                                    // Host → peer only, applied to a mirror NPC's item.
                                    // Read after FIXED, before SE_DATA.
};

// Action codes for MONSTER_CONTROL_EDGE (the `action` byte).  Only JUMP_BEGIN,
// ROT_JUMP_BEGIN and FAKE_DEATH_BEGIN carry a meaningful `arg`; the rest send arg=0.
enum MonsterControlEdge : u8
{
    MCE_JUMP_BEGIN       = 0,  // arg = entry_state (cur<<4)|prev (EStateAnimJump)
    MCE_JUMP_GROUND      = 1,
    MCE_JUMP_END         = 2,
    MCE_ROT_JUMP_BEGIN   = 3,  // arg = flags: bit0 right, bit1 eStopAtOnce, bit2 eRotateOnce
    MCE_ROT_JUMP_END     = 4,
    MCE_PSY_HIT_BEGIN    = 5,
    MCE_PSY_HIT_END      = 6,
    MCE_THREATEN_BEGIN   = 7,
    MCE_THREATEN_END     = 8,
    MCE_FAKE_DEATH_BEGIN = 9,  // arg = zombie anim_triple_death variant index (0..3)
    MCE_FAKE_DEATH_END   = 10,
};

// Delta-mask bits for ALIFE_NPC_STATE_BULK entries.
// Only fields whose bit is set are present in the wire payload after (host_id, mask).
enum AiStateMask : u16
{
    AI_POS          = 0x0001,  // position changed > threshold
    AI_YAW          = 0x0002,  // body (model) yaw changed
    AI_AIM          = 0x0004,  // torso yaw or pitch changed
    AI_HEALTH       = 0x0008,  // health changed
    AI_FLAGS        = 0x0010,  // NPC bulk: body_state_flags / active_slot / velocity_tier (3 bytes).
                               // PLAYER_STATE: flags / slot / u32 mstate (actor Moving() bitfield).
    AI_TORCH         = 0x0020, // stalker-only: head-torch lit (u8 0/1), in every stalker entry.
                               // The peer lights the mirror's own torch, the host's item.
    AI_WEAPON_STATE  = 0x0100, // weapon state machine (eReload, eFire, etc.) + reload substate
    PLAYER_RADIATION = 0x0200, // player-specific: radiation level (f32)
    PLAYER_LEAN      = 0x0400, // player-specific: torso roll (Q/E peek lean) — f32 radians
    AI_INVULN        = 0x0800, // NPC invulnerability flag (u8 0/1) — mirrors engine invulnerable()
    PLAYER_VEL       = 0x2000, // player-specific: commanded acceleration despite the name
                               // (NET_SavedAccel, f32×3)
    PLAYER_PHYS      = 0x4000, // player-specific: SPHNetState linear_vel (f32×3) + quaternion
                               // (f32×4); position comes from AI_POS.
    AI_AIM_TARGET    = 0x8000, // u16 host_id (0xFFFF = clear; the host actor as XRR_PARENT_HOST_ACTOR).
                               // Stalker: the CSightAction target, edge only; overrides head/aim,
                               // not body yaw. Monster: the current enemy, in every entry.
};

// AI_AIM_TARGET sentinel: the receiving peer's own avatar, which has no local object
// there; the host substitutes it per receiver. 0xFFFF stays "no object target".
constexpr u16 XRR_AIM_TARGET_SELF = 0xFFFE;

struct XrrRawMessage
{
    HSteamNetConnection     sender;
    xr_vector<u8>           data;
    u32                     recv_ms = 0;    // GetTickCount() clock, when the transport received it
    u32                     seq     = 0;    // arrival order, 1-based; 0 = never queued
};

// Ms since the transport received the message being dispatched, socket buffer and
// inbound queue alike; 0 for a synthesised dispatch (HELLO). Main-thread only,
// meaningful inside a handler.
u32 xrr_msg_queue_wait_ms();

// Drop every queued message that preceded the one being dispatched: the queue has no
// level generation, so LOAD_LEVEL uses this to keep the old world's backlog out of the next.
// keep_world: a ChangeLevel keeps its world, so the world-subscribed families survive.
void xrr_msg_queue_drop_preceding(bool keep_world);

// Both queue ends currently run on the main thread; the mutex is kept for a poll-thread producer.
class XrrRpcDispatcher
{
public:
    void enqueue(HSteamNetConnection sender, const void* data, u32 size, u32 recv_ms);
    void dispatch_pending(lua_State* L);
    // Runs before the game-loaded gate so the peer can join from the main menu.
    void dispatch_pending_join(lua_State* L);
    void flush();
    // Queued and budget-deferred alike.
    void purge_type(XrrMsgType type);
    u32  queue_size() const { std::lock_guard<std::mutex> lk(m_mutex); return (u32)m_queue.size() + (u32)m_deferred.size(); }

    // Read-only, in arrival order and above the drop watermark: the first queued
    // WORLD_CREATE, LOAD_LEVEL or SESSION_RESET, its payload copied out without
    // the type byte. False when none is queued.
    bool peek_boot_message(XrrMsgType& type, xr_vector<u8>& payload) const;

    // Removes, in the same order and above the watermark, every WORLD_ROWS ahead
    // of the first WORLD_CREATE, LOAD_LEVEL or SESSION_RESET: what follows one of
    // those belongs to the next boot.
    void take_boot_cut(xr_vector<XrrRawMessage>& out);

    // A boot aborted for a newer LOAD_LEVEL: front goes back ahead of the queue,
    // what preceded that LOAD_LEVEL is dropped, and the menu's join pump runs.
    void requeue_superseded_boot(xr_vector<XrrRawMessage>& front);

    // seq 0 marks a synthesised dispatch (HELLO), which is never a drop watermark.
    void dispatch_one(lua_State* L, HSteamNetConnection sender, const xr_vector<u8>& raw,
                      u32 recv_ms = 0, u32 seq = 0);

    // A failed reliable send is a DROP, not a retry: an edge-triggered sender must
    // re-arm on false instead of trusting its own bookkeeping.
    static bool send_reliable(HSteamNetConnection conn, XrrMsgType type,
                              const xr_vector<u8>& payload);
    // no_nagle: send now instead of waiting to coalesce with later messages.
    static void send_unreliable(HSteamNetConnection conn, XrrMsgType type,
                                const xr_vector<u8>& payload, bool no_nagle = false);
    // False if ANY recipient's send failed.
    static bool broadcast_reliable(const xr_vector<HSteamNetConnection>& peers,
                                   XrrMsgType type, const xr_vector<u8>& payload);
    static void broadcast_unreliable(const xr_vector<HSteamNetConnection>& peers,
                                     XrrMsgType type, const xr_vector<u8>& payload);

private:
    static bool send_reliable_pkt(HSteamNetConnection conn, XrrMsgType type,
                                  const xr_vector<u8>& pkt, u32 payload_bytes);

    mutable std::mutex          m_mutex;
    std::deque<XrrRawMessage>   m_queue;
    u32                         m_next_seq{ 0 };   // guarded by m_mutex; stamps XrrRawMessage::seq
    // Guarded by m_mutex. Set when a join-flow candidate lands, so dispatch_pending_join
    // can skip the swap-and-resplice in steady state.
    bool                        m_join_flow_pending{ false };

    // Left over from the previous frame's budget-limited dispatch.
    xr_vector<XrrRawMessage>    m_deferred;
};
