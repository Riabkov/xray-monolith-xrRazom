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
struct XrrWriter;
struct XrrReader;

struct MirrorWeapon {
    xr_string section;
    u16       item_id{ 0 };
    u8        slot{ 0 };
    u8        addon_state{ 0 };  // m_flagsAddOnState bitfield (scope/silencer/GL)
};

struct MirrorTorch {
    xr_string section;
    u16       item_id{ u16(-1) };
    bool      on{ false };
};

// Last AI_TORCH state applied to a mirror NPC's own torch.
struct NpcTorchState {
    u16  item_id{ u16(-1) };   // 0xFFFF = none held (cached only for off)
    bool on{ false };
};

// A state_mgr_animation {a="<section>"} prop: a pure-visual script_attachment,
// no alife entity. One slot per mirror; a different section replaces it.
struct MirrorProp {
    xr_string section;
};

struct PendingSlotActivate {
    u16  client_id{ 0 };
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

struct PendingTorchSwitch {
    u16  client_id{ 0 };
    bool on{ false };
    u32  deadline_ms{ 0 };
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

    // write() derives npc_flags from host_id and ignores the member.
    void write(XrrWriter& w) const;
    bool read(XrrReader& rd);       // false when the reader ran dry mid-record
};

// No deadline: waits on net_Find as long as it takes, bounded by the despawn
// edges and teardown. A waiting entry deliberately holds the join load screen.
struct PendingMirrorSetup {
    u16       client_id{ 0 };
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

struct SpawnedMirror {
    u16 id;
    u32 frame;   // Device.dwFrame of its net_Spawn
};

// Keyed by sender netid: the netid→client_id mapping may not exist yet. Carries
// the full snapshot, since after a level transition the spawn visual is naked.
struct DeferredPlayerEquipped {
    xr_string visual;
    xr_string weapon_sec;
    u8        active_slot{ 0 };
    xr_string torch_sec;
    u8        lights{ 0 };
    xr_string detector_sec;
    u8        addon_state{ 0 };
    u8        fire_mode{ 0 };
    u8        gl_mode{ 0 };
    u16       weapon_item_id{ u16(-1) };   // 0xFFFF = unknown
    u16       outfit_item_id{ u16(-1) };   // 0xFFFF = slot empty
    u16       helmet_item_id{ u16(-1) };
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
    u32       deadline_ms{ 0 };
};

// Peer-side state for mirror NPCs: membership, weapon/torch/detector/prop
// sub-state, edge-detection caches and the per-tick deferred-action queues.
class MirrorRegistry
{
public:
    MirrorRegistry() = default;

    // Registration / lookup
    bool is_mirror(u16 id) const;
    bool is_corpse(u16 id) const;
    bool is_mirror_or_corpse(u16 id) const { return is_mirror(id) || is_corpse(id); }
    void add(u16 id);
    void remove(u16 id);
    void move_to_dead(u16 id);
    // Keeps every id registered: un-gating a still-live mirror during teardown
    // CTDs. clear() is phase 2, after remove_objects.
    void begin_level_teardown();
    void clear();
    const std::unordered_set<u16>& client_ids() const { return m_client_ids; }
    // Live or dead mirror → its CObject, else nullptr; a wire id this peer does
    // not mirror never reaches an unrelated local object of the same id.
    CObject* resolve_obj(u16 id) const;

    // Mirror weapon
    // force=true tops the magazine up regardless of its current count.
    void refill_weapon(CInventoryOwner* st, bool force = false);
    // Activates an item already in the inventory; never destroys the previous
    // weapon. slot 0 = holster; item_id 0xFFFF/0 = unknown, bind by section.
    void ensure_weapon(u16 client_id, u8 slot, pcstr section, u8 addon_state = 0,
                       u16 item_id = u16(-1));
    void release_weapon(u16 client_id);

    // Drops tracking, destroys nothing; 0xFFFF when no bound entry matched.
    u16 forget_weapon_item(u16 item_id);

    // A-life OFFLINE edge: drops tracking, destroys nothing; an avatar's registry
    // torch is detached but kept.
    void forget_attachments(u16 client_id);

    // Walks every registered mirror — call only on a tick that will log.
    void sample_stats() const;

    // No-op if no weapon is desired yet for this client.
    void rearm(u16 client_id);

    // Never queues: AI_FLAGS arrives up to ~60 Hz, so queueing here would re-run
    // the avatar bolt mint every arm timeout for the mirror's whole life.
    void reconcile_drawn_weapon(u16 client_id) { reconcile_active_weapon(client_id); }

    // GE_DESTROY is async: a queued arm would read the emptied inventory as
    // "weapon missing" and mint a bolt into a dying avatar. m_weapons stays.
    void cancel_pending_arm(u16 client_id);

    void apply_weapon_change(u16 id, u8 slot, pcstr section);

    // Mirror detector
    void ensure_detector(u16 client_id, pcstr section, bool lit);
    void release_detector(u16 client_id);

    // Avatar torch: a peer-minted item, avatars only.
    void ensure_torch(u16 client_id, pcstr section, bool on);
    void release_torch(u16 client_id);
    // Tracking only, no destroy: for a torch some other path is releasing.
    void forget_torch_item(u16 item_id);
    bool is_torch_item(u16 id) const;
    // Detach without GE_DESTROY: CAttachmentOwner::net_Destroy R_ASSERTs an empty
    // attachment list, and the destroy belongs to the level teardown.
    void detach_torch_attachment(u16 client_id);

    // Mirror NPC torch: the host's item in the mirror's inventory. No torch held
    // yet is a no-op; the next entry retries.
    void apply_npc_torch(CAI_Stalker* st, bool on);

    // Mirror prop
    void ensure_prop(u16 client_id, pcstr section, bool attached);
    void release_prop(u16 client_id);

    // Mirror→actor relation: the host's npc→proxy goodwill applied as
    // mirror→actor (crosshair colour). Cached because it can precede the CObject.
    void set_actor_goodwill(u16 id, s32 goodwill);
    void apply_actor_goodwill(u16 client_id);

    // Per-tick drains
    void drain_pending_slot_activations();
    void drain_pending_weapon_changes();
    void drain_pending_torch_switches();
    void drain_pending_grenades();
    using PlayerDummyCallback = std::function<void(u64 netid, u32 host_id, u16 client_id)>;
    void drain_pending_mirror_spawns(u64 inbound_source_netid, const PlayerDummyCallback& on_player_dummy);
    void drain_pending_mirror_setups();

    // Edge-detection caches
    std::unordered_map<u16, u8>& last_flags()        { return m_last_flags; }
    std::unordered_map<u16, u8>& last_body_state()   { return m_last_body_state; }
    std::unordered_map<u16, u8>& last_mental_state() { return m_last_mental_state; }

    // Holds the join/transition load screen until queued mirrors are live.
    bool has_pending_spawns() const { return !m_pending_spawns.empty() || !m_pending_setups.empty(); }

    void enqueue_spawn  (PendingMirrorSpawn  e) { m_pending_spawns.push_back(std::move(e)); }
    void enqueue_grenade(PendingPeerGrenade  e) { m_pending_grenades.push_back(std::move(e)); }

    // Act on the queued entry only. Player dummies are exempt: their lifecycle is
    // PLAYER_DIED / proxy teardown.
    void queued_spawn_died    (u32 host_id);
    void queued_spawn_released(u32 host_id, bool drop_avatars);

    void mark_pending_setup_dead(u16 client_id);
    void drop_pending_setup     (u16 client_id);

    // Every script-anim add (flags & 0x01) or clear (0xFF) edge: a mirror's CObject
    // comes and goes with the peer's distance, and a looped clip's edge is sent once.
    void note_script_anim(u16 id, pcstr name, u8 flags);
    void on_mirror_net_spawn(u16 id);
    void drain_spawned_script_anims();

    void defer_player_equipped(u64 sender_netid, pcstr visual, pcstr weapon_sec,
                               u8 active_slot, pcstr torch_sec, u8 lights,
                               pcstr detector, u8 addon_state, u8 fire_mode, u8 gl_mode,
                               u16 weapon_item_id, u16 outfit_item_id, u16 helmet_item_id);
    const DeferredPlayerEquipped* take_deferred_equipped(u64 netid);
    // A newer live-applied PLAYER_EQUIPPED must drop the deferral, or the setup
    // drain later in the same tick replays the older snapshot over it.
    void clear_deferred_equipped(u64 netid) { m_deferred_equipped.erase(netid); }

private:
    void remove_client(u16 client_id);
    void put_out_npc_torch(u16 client_id);

    void push_mirror_setup(const PendingMirrorSpawn& entry, u16 cid, u64 inbound_netid);
    void set_script_anim(u16 id, pcstr name, u8 flags);

    // Not a fresh spawn: the kept CSE owns this id, so the adopt probe would
    // refuse it and mint an identity-less mirror the host can never name again.
    void reonline_mirror(const PendingMirrorSpawn& entry, CALifeSimulator* a, u64 inbound_netid);

    void defer_weapon_change(u16 id, u8 slot, pcstr section);

    // False while the desired weapon isn't in the inventory yet. Never spawns
    // or destroys.
    bool reconcile_active_weapon(u16 client_id);
    void spawn_weapon_entity(u16 client_id);
    // Held but not yet active: a mint now would be a literal duplicate.
    bool owner_already_holds_desired(u16 client_id) const;
    void queue_arm(u16 client_id);

    std::unordered_set<u16>              m_client_ids;
    std::unordered_set<u16>              m_corpse_ids;

    std::unordered_map<u16, u8>          m_last_flags;
    std::unordered_map<u16, u8>          m_last_body_state;
    std::unordered_map<u16, u8>          m_last_mental_state;

    std::unordered_map<u16, MirrorWeapon> m_weapons;
    std::unordered_map<u16, xr_string>    m_detector_sections;
    std::unordered_map<u16, MirrorTorch>  m_torches;
    std::unordered_map<u16, NpcTorchState> m_npc_torches;
    std::unordered_map<u16, MirrorProp>   m_props;
    std::unordered_map<u16, s32>          m_actor_goodwill;
    std::unordered_map<u16, MirrorScriptAnim> m_script_anims;
    xr_vector<SpawnedMirror>              m_spawned_script_anims;

    xr_vector<PendingSlotActivate>  m_pending_slot_activations;
    xr_vector<PendingWeaponChange>  m_pending_weapon_changes;
    xr_vector<PendingTorchSwitch>   m_pending_torch_switches;
    xr_vector<PendingMirrorSpawn>   m_pending_spawns;
    xr_vector<PendingMirrorSetup>   m_pending_setups;
    xr_vector<PendingPeerGrenade>   m_pending_grenades;

    std::unordered_map<u64, DeferredPlayerEquipped> m_deferred_equipped;
};
