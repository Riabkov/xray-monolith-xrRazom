#pragma once
#include "xrCore/_vector3d.h"
#include "xrCore/_stl_extensions.h"
#include <functional>
#include <unordered_map>
#include <unordered_set>

class CAI_Stalker;
class CInventoryOwner;
class CObject;
class CALifeSimulator;
class CSE_Abstract;
class CSE_ALifeDynamicObject;
struct XrrWriter;
struct XrrReader;
struct XrrHostRow;
struct XrrHost;
struct XrrPeer;
class  XrrNetManager;

// xrr_peer_world()'s lifetime: from the peer's a-life load to the removal of the
// level's objects. The end also forgets every task shadow.
void xrr_peer_world_begin();
void xrr_peer_world_end();

// Task shadows: peer-created records of a task target, offline for good. 0xFFFF on
// failure. Marked and pinned from the registration hook, released by any path.
u16  xrr_create_task_shadow(pcstr section, const Fvector& pos, u32 lvid, u16 gvid);
void xrr_task_shadow_on_added(u16 id);
void xrr_task_shadow_forget(u16 id);

// Wire-id forms. A host creature's record at the id, alive or dead; and a live
// one, read from the object when it is online (its record's health can trail).
bool xrr_host_creature_at(u16 id);
bool xrr_live_host_creature_at(u16 id);

// The record of a host squad on a peer, by class: any squad but a task shadow.
bool xrr_is_host_squad_se(const CSE_Abstract* se);

// True while a host-driven Die() runs for id: that death is not echoed back, and
// every live check reads it as dead already.
bool xrr_host_death_in_flight(u16 id);
class XrrHostDeathScope
{
public:
    explicit XrrHostDeathScope(u16 id);
    ~XrrHostDeathScope();
    XrrHostDeathScope(const XrrHostDeathScope&) = delete;
    XrrHostDeathScope& operator=(const XrrHostDeathScope&) = delete;
private:
    u16 m_prev;
};

// No addon state stated: the item keeps the flags it arrived with. A value the
// m_flagsAddOnState bitfield never takes.
constexpr u8 XRR_ADDONS_UNSTATED = 0xFFu;

struct MirrorWeapon {
    xr_string section;
    u16       item_id{ 0 };
    u8        slot{ 0 };
    u8        addon_state{ XRR_ADDONS_UNSTATED };  // m_flagsAddOnState bitfield (scope/silencer/GL)
};

// Last AI_TORCH state applied to a mirror NPC's own torch.
struct NpcTorchState {
    u16  item_id{ u16(-1) };   // 0xFFFF = none held (cached only for off)
    bool on{ false };
};

struct PendingSlotActivate {
    u16  id{ 0 };
    bool spawned{ false };     // the avatar bolt mint has already run for this arm
    u32  deadline_ms{ 0 };
};

// A WEAPON_CHANGE that outran its mirror's queued spawn. Latest wins; no
// deadline because the change is sent once — cancel_pending_arm drops it.
struct PendingWeaponChange {
    u16       id{ 0 };
    u8        slot{ 0 };
    xr_string section;
};

// Wire record of ALIFE_ENTITY_ONLINE / each ALIFE_ONLINE_BULK entry, and the
// peer's queue entry. One struct so both senders and the reader cannot drift.
struct PendingMirrorSpawn {
    u32       host_id{ 0 };
    xr_string section;
    Fvector   pos{ 0.f, 0.f, 0.f };
    float     yaw{ 0.f };           // body yaw, rotateY convention (same as the AI bulk's AI_YAW)
    u16       gvid{ 0 };
    u32       lvid{ 0 };
    u8        alive{ 0 };
    xr_string weap_sec;
    u8        weap_slot{ 0 };
    xr_string visual;
    xr_string char_name;
    // Raw MonsterSpace enums. Zero is crouch/danger/walk, hence the neutral defaults.
    u8        body_state{ 1 };     // eBodyStateStand
    u8        mental_state{ 1 };   // eMentalStateFree
    u8        movement_type{ 2 };  // eMovementTypeStand
    u8        flags{ 0 };
    u8        planner_state{ 0 };
    u8        invulnerable{ 0 };
    u64       owner_netid{ 0 };     // player dummy netid (planner_state 254 only; 0 for NPCs/monsters)
    xr_string community;            // live community for stalker NPCs ("" elsewhere)
    u8        npc_flags{ 1 };       // initial XrrNpcFlag byte
    // Front of the host stalker's script-animation queue ("" = none), flags as the
    // ALIFE_NPC_SCRIPT_ANIM add edge: a looping clip is added once and never re-sent.
    xr_string script_anim;
    u8        script_anim_flags{ 0 };

    // Queue-only, never on the wire: when the drain first found the host id unclaimable,
    // and when it first found an old client object still holding the slots.
    u32       claim_retry_since_ms{ 0 };
    u32       slots_wait_since_ms{ 0 };
    u32       slots_wait_since_frame{ 0 };

    // write() derives npc_flags from host_id and ignores the member.
    void write(XrrWriter& writer) const;
    bool read(XrrReader& rd);       // false when the reader ran dry mid-record

    // The live state a creature's rows do not carry: yaw onward, minus the spawn fields.
    void write_tail(XrrWriter& writer) const;
    bool read_tail(XrrReader& rd);
};

// Leading byte of each ALIFE_ENTITY_ONLINE / ALIFE_ONLINE_BULK entry.
enum XrrOnlineEntryKind : u8
{
    XRR_ONLINE_RECORD = 0,   // PendingMirrorSpawn: avatars, the host actor, crows, psy-dog phantoms
    XRR_ONLINE_ROWS   = 1,   // u16 n, n rows (the creature, then its inventory parent-first), tail
    XRR_ONLINE_SQUAD  = 2,   // the squad's row, then u8 m_bOnline (sync/xrr_squad_rows)
};

enum class XrrRowsApply : u8 { Enqueue, Skip, Malformed };

// No deadline: waits on net_Find as long as it takes, bounded by the despawn
// edges and teardown. A waiting entry deliberately holds the join load screen.
struct PendingMirrorSetup {
    u16       id{ 0 };
    u8        weap_slot{ 0 };
    xr_string weap_sec;
    u8        body_state{ 1 };     // eBodyStateStand
    u8        mental_state{ 1 };   // eMentalStateFree
    u8        movement_type{ 2 };  // eMovementTypeStand
    u8        flags{ 0 };
    u8        planner_state{ 0 };
    u8        invulnerable{ 0 };
    u8        alive{ 1 };           // 0 = corpse-on-join: ragdoll the mirror after setup
    u64       netid{ 0 };           // player dummy netid (planner_state 254 only)
};

// ALIFE_NPC_SCRIPT_ANIM add flag: the clip loops, so it never pops off the host's
// queue and no later edge repeats it.
constexpr u8 XRR_SCRIPT_ANIM_LOOPED = 0x08u;

// The host stalker's current script clip; flags as the ALIFE_NPC_SCRIPT_ANIM add edge.
struct MirrorScriptAnim {
    xr_string name;
    u8        flags{ 0 };
};

// A mirror only ever takes the host's id; it is never minted locally.
enum class MirrorClaim : u8
{
    Adopted,    // the id was free and is now this mirror's (register_mirror: created)
    Present,    // this entity already holds the id
    Retry,      // not free yet; keep the queued entry
    Drop,       // can never be this entity's; drop the queued entry
};

struct SpawnedMirror {
    u16 id;
    u32 frame;   // Device.dwFrame of its net_Spawn
};

struct PendingPeerGrenade {
    xr_string section;
    Fvector   pos;
    Fvector   vel;
    u32       lvid;
    u16       gvid;
    u16       entity_id{ 0 };       // 0 = not spawned yet
    u16       initiator_id{ u16(-1) };  // gates explosion damage
    u32       host_grenade_id{ 0 };    // 0 = no mapping (own throw on host)
    // When entity_id was set: the wait for its client object starts there.
    u32       since_ms{ 0 };
    u32       since_frame{ 0 };
};

// Peer-side state for mirror NPCs, no membership. Torch sub-state and edge caches are objects
// state (end_objects calls clear()); the weapon tracking and the per-tick deferred-action
// queues, avatars' too, are level state (end_level calls begin_level_teardown()).
class MirrorRegistry
{
public:
    MirrorRegistry() = default;

    // Drops every per-id state of the id and releases its children.
    void remove(u16 id);
    // A mirror's death, host-driven or local, before its Die(): drops the per-id
    // state a live mirror needs. Idempotent.
    void on_mirror_died(u16 id);
    // Releases a registered mirror, corpse or avatar and every deferral keyed on it.
    // Never touches the spawn queue, so the spawn drain may call it.
    void teardown_registered(u16 id);
    // Non-dummy entries only: creates the CSE at the host id and registers it,
    // held offline. Never touches the spawn queue.
    MirrorClaim register_mirror(const PendingMirrorSpawn& entry);
    void begin_level_teardown();
    void clear();
    // Live or dead mirror, or avatar → its CObject, else nullptr; a wire id this
    // peer does not mirror never reaches an unrelated local object of the same id.
    CObject* resolve_obj(u16 id) const;

    // Mirror weapon
    // force=true tops the magazine up regardless of its current count.
    void refill_weapon(CInventoryOwner* st, bool force = false);
    // Activates an item already in the inventory; never destroys the previous
    // weapon. slot 0 = holster; item_id 0xFFFF/0 = unknown, bind by section.
    void ensure_weapon(u16 id, u8 slot, pcstr section,
                       u8 addon_state = XRR_ADDONS_UNSTATED, u16 item_id = u16(-1));

    // A-life OFFLINE edge: drops tracking, destroys nothing.
    void forget_attachments(u16 id);

    // Walks the level's objects — call only on a tick that will log.
    void sample_stats() const;

    // No-op unless a weapon is still pending for this id.
    void rearm(u16 id);

    // AI_FLAGS slot convergence. Never queues: AI_FLAGS arrives up to ~60 Hz, so
    // queueing here would re-run the avatar bolt mint every arm timeout.
    void reconcile_drawn_weapon(u16 id, u8 slot);

    // GE_DESTROY is async: a queued arm would read the emptied inventory as
    // "weapon missing" and mint a bolt into a dying avatar. m_weapons stays.
    void cancel_pending_arm(u16 id);

    void apply_weapon_change(u16 id, u8 slot, pcstr section);

    // Mirror NPC torch: the host's item in the mirror's inventory. No torch held
    // yet is a no-op; the next entry retries.
    void apply_npc_torch(CAI_Stalker* st, bool on);

    // Mirror→actor relation: the host's npc→proxy goodwill applied as
    // mirror→actor (crosshair colour). Cached because it can precede the CObject.
    void set_actor_goodwill(u16 id, s32 goodwill);
    void apply_actor_goodwill(u16 id);

    // Per-tick drains
    void drain_pending_slot_activations();
    void drain_pending_weapon_changes();
    void drain_pending_grenades(XrrHost& host);
    void drain_pending_grenades(XrrPeer& peer);
    using PlayerDummyCallback = std::function<void(u64 netid, u16 id)>;
    void drain_pending_mirror_spawns(XrrNetManager& net, u64 inbound_source_netid,
                                     const PlayerDummyCallback& on_player_dummy);
    void drain_pending_mirror_setups(XrrNetManager& net);

    // Edge-detection caches
    std::unordered_map<u16, u8>& last_flags()        { return m_last_flags; }

    // Holds the join/transition load screen until queued mirrors are live.
    bool has_pending_spawns() const { return !m_pending_spawns.empty() || !m_pending_setups.empty(); }

    // Dispatch only. Newest wins for the id, avatar or not: the host releases an id
    // before re-minting it, and two stale entries would tear each other down every
    // drain. Registers a non-avatar entry's mirror; a Drop is not queued.
    void enqueue_spawn  (PendingMirrorSpawn  entry);
    void enqueue_grenade(PendingPeerGrenade  grenade) { m_pending_grenades.push_back(std::move(grenade)); }

    // Dispatch only, at an XRR_ONLINE_ROWS entry past its kind byte: creates the
    // creature's record from its rows, or refreshes the offline one kept since its
    // last online, and fills `out` for enqueue_spawn. Never onlines anything.
    XrrRowsApply apply_creature_rows(XrrReader& rd, PendingMirrorSpawn& out);

    // Act on the queued entry only. Player dummies are exempt (their lifecycle is
    // PLAYER_DIED / proxy teardown), except a release with drop_avatars.
    void queued_spawn_died    (u32 host_id);
    void queued_spawn_moved   (u32 host_id, const Fvector& pos, u32 lvid, u16 gvid);
    void queued_spawn_released(u32 host_id, bool drop_avatars);
    // A non-avatar spawn entry is still queued for this id.
    bool awaiting_online(u16 id) const;

    void mark_pending_setup_dead(u16 id);
    void drop_pending_setup     (u16 id);

    // Every script-anim add (flags & 0x01) or clear (0xFF) edge: a mirror's CObject
    // comes and goes with the peer's distance, and a looped clip's edge is sent once.
    void note_script_anim(u16 id, pcstr name, u8 flags);
    void on_mirror_net_spawn(u16 id);
    void drain_spawned_script_anims();

private:
    void put_out_npc_torch(u16 id);

    // The role's own work on a thrown grenade's object runs in on_thrown.
    void drain_grenades(const std::function<void(CObject* obj, u16 id)>& on_thrown,
                        xr_vector<u16>& expired);

    void push_mirror_setup(const PendingMirrorSpawn& entry, u16 id, u64 inbound_netid);
    void set_script_anim(u16 id, pcstr name, u8 flags);

    // True when it switched the mirror online.
    bool reonline_mirror(const PendingMirrorSpawn& entry, CALifeSimulator* alife, u64 inbound_netid);

    // A mirror, corpse or avatar is registered at the id.
    bool holds_id(u16 id) const;
    // Same section on a registered id, and for an avatar the same owner. Liveness
    // is no part of it: a host kill during the join turns this entity into a
    // corpse under an alive entry.
    bool holds_entity(const PendingMirrorSpawn& entry) const;
    MirrorClaim claim_host_id(const PendingMirrorSpawn& entry);
    CSE_Abstract* create_mirror_cse(const PendingMirrorSpawn& entry, CALifeSimulator* alife);

    // The pins, before register_object: on_register's mod hooks already see a
    // record that never goes online or into a save on its own.
    void adopt_row(CSE_ALifeDynamicObject* se);
    // Probes the id, evicts a non-own squatter, registers; a root is adopted first.
    // The reason on failure, which leaves obj unregistered.
    pcstr register_row(CALifeSimulator* alife, CSE_ALifeDynamicObject* obj, bool root);
    void refresh_from_rows(CALifeSimulator* alife, CSE_ALifeDynamicObject* rec,
                           const xr_vector<XrrHostRow>& rows, bool alive);

    void defer_weapon_change(u16 id, u8 slot, pcstr section);

    // False while the desired weapon isn't in the inventory yet; true drops the
    // entry. Never spawns or destroys.
    bool reconcile_active_weapon(u16 id);
    void spawn_weapon_entity(u16 id);
    // Held but not yet active: a mint now would be a literal duplicate.
    bool owner_already_holds_desired(u16 id) const;
    void queue_arm(u16 id);
    bool arm_queued(u16 id) const;

    std::unordered_map<u16, u8>          m_last_flags;

    // The wanted weapon until it is drawn; the inventory is the record after that.
    std::unordered_map<u16, MirrorWeapon> m_weapons;
    std::unordered_map<u16, NpcTorchState> m_npc_torches;
    std::unordered_map<u16, s32>          m_actor_goodwill;
    std::unordered_map<u16, MirrorScriptAnim> m_script_anims;
    xr_vector<SpawnedMirror>              m_spawned_script_anims;

    xr_vector<PendingSlotActivate>  m_pending_slot_activations;
    xr_vector<PendingWeaponChange>  m_pending_weapon_changes;
    xr_vector<PendingMirrorSpawn>   m_pending_spawns;
    xr_vector<PendingMirrorSetup>   m_pending_setups;
    xr_vector<PendingPeerGrenade>   m_pending_grenades;
};
