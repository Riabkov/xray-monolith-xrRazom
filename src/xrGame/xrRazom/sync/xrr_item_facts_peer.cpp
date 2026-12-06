#include "stdafx.h"
#include "pch_script.h"
#include "xrr_item_facts_peer.h"
#include "xrr_container_sync.h"
#include "xrr_item_snapshot.h"
#include "xrr_entity_release.h"
#include "xrr_mirror_map.h"
#include "xrr_possession.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_dispatch_ctx.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_lifetime.h"
#include "../core/xrr_id_space.h"
#include "../core/xrr_item_wire.h"
#include "../player/xrr_peer_proxy.h"
#include "Level.h"
#include "GameObject.h"
#include "InventoryOwner.h"
#include "PhysicsShellHolder.h"
#include "../../xrphysics/PhysicsShell.h"
#include "ai_object_location.h"
#include "ai_space.h"
#include "game_graph.h"
#include "level_graph.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife_Items.h"
#include "xrr_creation_rows.h"
#include "xrr_pda_sync.h"
#include "WeaponMagazinedWGrenade.h"

// Handler preamble

// Not the alife registry: the engine's non-alife NPC bolt is lootable with no
// registry row.
static CSE_Abstract* fact_entity(u16 item_id)
{
    if (!g_pGameLevel) return nullptr;
    return xrr_server_entity(item_id);
}

bool xrr_client_spawn_queued(u16 id)
{
    if (!g_pGameLevel || Level().Objects.net_Find(id)) return false;
    const auto* dyn = smart_cast<CSE_ALifeDynamicObject*>(xrr_server_entity(id));
    if (!dyn || !dyn->m_bOnline) return false;
#ifdef SPAWN_ANTIFREEZE
    return Level().SpawnQueued(id);
#else
    return false;
#endif
}

// Our own actor by raw id resolves to None: a gift to us arrives as DEST_SELF, and
// only XRR_PARENT_OWN_ACTOR lands in our actor.
struct FactHolder
{
    u16       id { u16(-1) };
    XrrHolder holder;
    bool      ok() const { return holder.cls != XrrHolderClass::None; }
};

static FactHolder resolve_fact_holder(u16 parent_wire)
{
    FactHolder fact;
    if (!g_pGameLevel) return fact;

    // Decoded here, not at the wire read: the retry drain re-runs this while the
    // host actor's mirror is still missing.
    if (parent_wire == XRR_PARENT_HOST_ACTOR)
    {
        XrrNetManager* mgr = XrrNetManager::get();
        const u32 avatar = mgr ? xrr_proxy_host_avatar_host_id(mgr) : 0;
        if (!avatar) return fact;
        parent_wire = static_cast<u16>(avatar);
    }

    CObject* me = Level().CurrentEntity();
    if (parent_wire == XRR_PARENT_OWN_ACTOR)
    {
        if (!me) return fact;
        fact.id = static_cast<u16>(me->ID());
        fact.holder  = xrr_classify_holder(fact.id);
        return fact;
    }
    if (me && me->ID() == parent_wire) return fact;

    const XrrHolder holder = xrr_classify_holder(parent_wire);
    if (holder.cls == XrrHolderClass::None) return fact;
    fact.id = parent_wire;
    fact.holder  = holder;
    return fact;
}

// An open container panel keeps drawing the list it built at open time. A live
// inventory owner counts too, for the trade window.
static void refresh_if_container(u16 id)
{
    if (id == u16(-1) || !g_pGameLevel) return;
    const XrrHolder holder = xrr_classify_holder(id);
    if (holder.is_container() || (holder.live && smart_cast<CInventoryOwner*>(holder.live)))
        xrr_schedule_container_refresh(id);
}

// Physics placement

// Client-only state (XRR_ROW_*) a copy takes once its client object exists. An offline
// copy waits as long as it lives; the deadline counts online frames only.
// Section-fingerprinted: ids recycle.
struct PendingClientFlags
{
    u16 id; shared_str section; u8 flags; u32 online_frames;
    // Copied off the record when the row is read: once online, this copy's own export
    // rewrites those fields.
    u8 fire_mode; bool gl_mode;
};
static constexpr u32 CLIENT_FLAGS_WAIT_FRAMES = 600;

// The object comes from a queued spawn packet, so its shell cannot be posed at
// add_online time.
struct PendingFixup : XrrDeferred
{
    Fvector pos;
    Fvector angle;   // o_Angle — the same euler net_Spawn orients from
};
static constexpr u32 FIXUP_WAIT_FRAMES = 60;

// An avatar-inventory fact can outrun its mirror by seconds.
struct PendingParentedSpawn : XrrDeferred
{
    XrrItemSnapshot snap;
    u16             parent_wire;   // undecoded: the drain re-runs the sentinel decode
};

struct PendingMove : XrrDeferred
{
    u16              dest;   // 0xFFFF = the world; the host-actor sentinel is decoded at read time
    XrrItemPlacement pl;
    shared_str       section;   // the item's when queued, or when its entity first shows
};

// A state for a copy whose spawn packet was built before the state reached the CSE.
// Replayed in arrival order once the client object exists.
struct PendingState : XrrDeferred
{
    shared_str        section;
    u16               field_mask;
    PeerInventoryItem diff;
};
static constexpr u32 STATE_WAIT_FRAMES = 120;

// A ground spawn whose id claim waits. No deadline: a Wait is an occupant on its way
// out, and a newer fact for the id ends the entry.
struct PendingGroundSpawn
{
    XrrItemSnapshot  snap;
    XrrItemPlacement pl;
    u32              since_ms = 0;
};

struct PeerItemFactsLevelState
{
    xr_vector<PendingClientFlags>   client_flags;
    xr_vector<PendingFixup>         pending_fixups;
    xr_vector<PendingParentedSpawn> pending_parented;
    xr_vector<PendingGroundSpawn>   pending_ground;
    xr_vector<PendingMove>          pending_moves;
    xr_vector<PendingState>         pending_states;
    XrrParkWaitLog                  ground_wait_log;
    u32 move_defer_lines   = 0;
    u32 move_unknown_lines = 0;
};
static XrrPerLevel<PeerItemFactsLevelState> s_peer_level;

void xrr_queue_client_flags(u16 id, u8 set, u8 clear, const XrrWeaponRecord* modes)
{
    CSE_Abstract* se = fact_entity(id);
    if (!se) return;
    u8 fire_mode = 0;
    bool gl_mode = false;
    if (set & XRR_ROW_MODES)
    {
        if (se->cast_item_weapon())
        {
            const XrrWeaponRecord record = modes ? *modes : xrr_read_weapon_record(se);
            fire_mode = record.fire_mode;
            gl_mode   = record.gl_mode;
        }
        else
            set &= u8(~XRR_ROW_MODES);
    }
    for (PendingClientFlags& entry : s_peer_level->client_flags)
    {
        if (entry.id != id) continue;
        entry.flags   = u8((entry.flags & ~clear) | set);
        entry.section = se->s_name;
        if (set & XRR_ROW_MODES) { entry.fire_mode = fire_mode; entry.gl_mode = gl_mode; }
        return;
    }
    if (set)
        s_peer_level->client_flags.push_back({ id, se->s_name, set, 0, fire_mode, gl_mode });
}

// XrrItemSnapshot::apply_to's rules: the index after any upgrade changed the count,
// then the launcher mode, which swaps the canonical magazines.
static void apply_row_modes(CGameObject* go, u8 fire_mode, bool gl_mode)
{
    CWeaponMagazined* mag = smart_cast<CWeaponMagazined*>(go);
    if (!mag) return;
    const int fire_before = mag->HasFireModes() ? mag->GetFireModeIndex() : -1;
    if (mag->HasFireModes() && fire_mode < mag->GetFireModesCount() && mag->GetFireModeIndex() != fire_mode)
        mag->SetFireMode(fire_mode);
    CWeaponMagazinedWGrenade* glw = smart_cast<CWeaponMagazinedWGrenade*>(go);
    const bool gl_before = glw && glw->GetGrenadeLauncherMode();
    if (glw) glw->SetGrenadeLauncherMode(gl_mode);
    const int fire_after = mag->HasFireModes() ? mag->GetFireModeIndex() : -1;
    const bool gl_after = glw && glw->GetGrenadeLauncherMode();
    if (fire_after != fire_before || gl_after != gl_before)
        Msg("[xrRazom] client flags: id=%u sec=%s modes fire=%d gl=%d -> fire=%d gl=%d", u32(go->ID()),
            go->cNameSect().c_str(), fire_before, gl_before ? 1 : 0, fire_after, gl_after ? 1 : 0);
}

static void note_spawn_fixed(u16 id)  { xrr_queue_client_flags(id, XRR_ROW_FIXED, 0); }
static void forget_spawn_fixed(u16 id) { xrr_queue_client_flags(id, 0, XRR_ROW_FIXED); }

void xrr_queue_world_item_fixup(u16 id, const Fvector& pos, const Fvector& angle)
{
    // Placed ON the resting spot, not sunk into it.
    s_peer_level->pending_fixups.push_back({ { id, Device.dwFrame, Device.dwFrame + FIXUP_WAIT_FRAMES },
                                             { pos.x, pos.y + 0.15f, pos.z }, angle });
}

// The host's exact pose, no lift: a pin sits where the host's shell rests.
static void queue_exact_fixup(u16 id, const Fvector& pos, const Fvector& angle)
{
    s_peer_level->pending_fixups.push_back({ { id, Device.dwFrame, Device.dwFrame + FIXUP_WAIT_FRAMES },
                                             pos, angle });
}

static void forget_fixup(u16 id)
{
    xr_vector<PendingFixup>& fixups = s_peer_level->pending_fixups;
    for (auto it = fixups.begin(); it != fixups.end(); )
        it = (it->id == id) ? fixups.erase(it) : it + 1;
}

static void forget_queued_states(u16 id)
{
    xr_vector<PendingState>& states = s_peer_level->pending_states;
    for (auto it = states.begin(); it != states.end(); )
        it = (it->id == id) ? states.erase(it) : it + 1;
}

// setXYZ(o_Angle) as net_Spawn does, so there is no quaternion to mis-convert.
static bool pose_shell(u16 id, const Fvector& pos, const Fvector& angle)
{
    CObject* obj = g_pGameLevel ? Level().Objects.net_Find(id) : nullptr;
    CPhysicsShellHolder* psh = obj ? smart_cast<CPhysicsShellHolder*>(obj) : nullptr;
    if (!psh || !psh->PPhysicsShell()) return false;

    Fmatrix xf;
    xf.setXYZ(angle);
    xf.c = pos;
    psh->XFORM().set(xf);
    psh->PPhysicsShell()->SetGlTransformDynamic(xf);
    return true;
}

// Fix() on every element is the state the host's `fixed` byte measures and what
// the scripted freeze does; CPHObject::Freeze is a different state.
static void fix_shell(CGameObject* go)
{
    CPhysicsShell* sh = xrr_item_shell(go);
    if (!sh) return;
    for (u16 i = 0; i < sh->get_ElementsNumber(); ++i)
        sh->get_ElementByStoreOrder(i)->Fix();
}

static void apply_placement_to_copy(u16 id, const XrrItemPlacement& pl)
{
    CSE_Abstract* se = fact_entity(id);
    CSE_ALifeDynamicObject* dyn = smart_cast<CSE_ALifeDynamicObject*>(se);

    if (!pl.fixed) forget_spawn_fixed(id);
    if (dyn && dyn->m_bOnline)
    {
        // No fixup for a pinned item: the anti-sink lift would float it.
        if (!pl.fixed) { xrr_queue_world_item_fixup(id, pl.pos, pl.angle); return; }

        CObject* obj = Level().Objects.net_Find(id);
        CGameObject* go = obj ? smart_cast<CGameObject*>(obj) : nullptr;
        if (go && xrr_item_shell(go)) fix_shell(go);
        else                          note_spawn_fixed(id);
        return;
    }

    if (!se) return;
    se->o_Angle = pl.angle;
    if (dyn) dyn->o_Position = pl.pos;
    if (pl.fixed) note_spawn_fixed(id);
}

// The one spawn: at the host's id or not at all. `waits`: the id is only still being
// freed, and the caller parks.
static CSE_Abstract* spawn_copy(const XrrItemSnapshot& snap, const Fvector& pos,
                                u32 lvid, u16 gvid, u16 parent_id, bool spawns_online,
                                bool& waits)
{
    waits = false;
    CALifeSimulator* alife = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!alife) return nullptr;

    const XrrIdClaim claim = xrr_claim_host_id(snap.item_id, snap.section.c_str(),
                                               "ItemSpawn", spawns_online);
    waits = claim == XrrIdClaim::Wait;
    if (claim == XrrIdClaim::Refused)
        Msg("![xrRazom] ItemSpawn: id=%u sec=%s parent=%u not claimed here (refused) — not spawned",
            u32(snap.item_id), snap.section.c_str(), u32(parent_id));
    if (claim != XrrIdClaim::Claimed) return nullptr;
    CSE_Abstract* se = xrr_spawn_item_with_snapshot(alife, snap, pos, lvid, gvid, parent_id, snap.item_id);
    if (se) forget_queued_states(static_cast<u16>(se->ID));
    return se;
}

static u16 spawn_ground_copy(const XrrItemSnapshot& snap, const XrrItemPlacement& pl, bool& waits)
{
    waits = false;
    CALifeSimulator* alife = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!alife) return u16(-1);

    CSE_Abstract* se = spawn_copy(snap, pl.pos, pl.lvid, pl.gvid, u16(-1), /*spawns_online=*/true, waits);
    if (!se) return u16(-1);

    // Before going online: net_Spawn does setXYZ(o_Angle); a frame later loses the race.
    se->o_Angle = pl.angle;

    const u16 id = static_cast<u16>(se->ID);
    CSE_ALifeDynamicObject* dyn = smart_cast<CSE_ALifeDynamicObject*>(se);
    if (dyn && !dyn->m_bOnline)
    {
        if (pl.fixed) note_spawn_fixed(id);
        alife->add_online(dyn, true);
        if (!pl.fixed) xrr_queue_world_item_fixup(id, pl.pos, pl.angle);
    }
    return id;
}

// The link arm

enum class LinkOutcome : u8
{
    NoEntity,   // nothing of that section at the id — the caller's spawn claims it
    Linked,     // the copy took the fact, in place or re-parented by the verb
    Blocked,    // the copy at the id refused the verb
};

static u32 s_link_calls     = 0;
static u32 s_link_no_entity = 0;
static u32 s_link_free      = 0;   // present + free-standing: the identity link
static u32 s_link_moved     = 0;   // present + parented: re-parented to the ground
static u32 s_link_mismatch  = 0;   // id collision
static u32 s_link_refused   = 0;   // the verb refused the re-parent
static u32 s_link_lines     = 0;

static void park_world_move(u16 id, const XrrItemPlacement& pl);

static LinkOutcome link_existing_copy(const XrrItemSnapshot& snap, const XrrItemPlacement& pl)
{
    const u16   id      = snap.item_id;
    const char* section = snap.section.c_str();

    ++s_link_calls;
    CSE_Abstract* existing = fact_entity(id);
    if (!existing) { ++s_link_no_entity; return LinkOutcome::NoEntity; }

    // xrr_move_item takes no section, so the section check is this caller's job.
    // The host's id wins: the spawn's claim evicts the local copy.
    if (xr_strcmp(existing->s_name.c_str(), section) != 0)
    {
        ++s_link_mismatch;
        Msg("![xrRazom] WorldItem link: section mismatch id=%u local=%s wire=%s parent=%u",
            id, existing->s_name.c_str(), section, u32(existing->ID_Parent));
        return LinkOutcome::NoEntity;
    }

    const bool parented = existing->ID_Parent != u16(-1);
    if (xrr_log_budget(s_link_lines, 30))
        Msg("[xrRazom][diag] worlditem-link: host=%u sec=%s parent=%u -> %s",
            id, section, u32(existing->ID_Parent),
            parented ? "PARENTED" : "free-standing (identity link)");

    // The verb goes before the bake so a refusal leaves the copy untouched.
    XrrMoveResult result = XrrMoveResult::NoOp;
    const bool thrown = parented && xrr_engine_throws_drop(existing->ID_Parent);
    if (parented)
    {
        result = xrr_move_item(id, 0xFFFFu, &pl.pos, pl.lvid, pl.gvid, /*host_stated=*/true);
        if (result != XrrMoveResult::Applied && result != XrrMoveResult::InFlight)
        {
            ++s_link_refused;   // the verb logged its own reason
            return LinkOutcome::Blocked;
        }
    }

    if (CSE_ALifeInventoryItem* inv = smart_cast<CSE_ALifeInventoryItem*>(existing))
        inv->m_fCondition = snap.condition;

    if (CSE_ALifeItemWeapon* wpn = smart_cast<CSE_ALifeItemWeapon*>(existing))
    {
        xrr_write_weapon_record_normal_layout(existing, snap.ammo_elapsed, snap.ammo_type, snap.gl_grenades);
        wpn->m_addon_flags.assign(snap.addon_state);
        wpn->m_cur_scope = snap.scope_index;
        xrr_queue_scope_section(existing, snap.scope_section);
    }
    else if (CSE_ALifeItemAmmo* am = smart_cast<CSE_ALifeItemAmmo*>(existing))
        am->a_elapsed = snap.ammo_count;   // a box's stack size lives here

    // remaining_uses and upgrades have no CSE write here; the caller defers them.
    if (!parented)
    {
        ++s_link_free;
        apply_placement_to_copy(id, pl);
        return LinkOutcome::Linked;
    }

    // A thrown copy settles by the host's physics stream, not by a stated pose.
    if (result == XrrMoveResult::Applied) { if (!thrown) apply_placement_to_copy(id, pl); }
    else                                  park_world_move(id, pl);
    ++s_link_moved;
    return LinkOutcome::Linked;
}

// Never touches pending_ground, so the drain may call it while iterating.
static u16 place_ground_copy(const XrrItemSnapshot& snap, const XrrItemPlacement& pl, bool& waits)
{
    waits = false;
    const LinkOutcome out = link_existing_copy(snap, pl);

    if (out == LinkOutcome::Blocked)
    {
        Msg("![xrRazom] WorldItem %s(%u): the local copy cannot take this fact — NOT spawning "
            "a second one", snap.section.c_str(), snap.item_id);
        return u16(-1);
    }
    if (out == LinkOutcome::Linked)
    {
        forget_queued_states(snap.item_id);
        return snap.item_id;
    }

    return spawn_ground_copy(snap, pl, waits);
}

static PendingGroundSpawn* parked_ground_spawn(u16 item_id)
{
    for (PendingGroundSpawn& spawn : s_peer_level->pending_ground)
        if (spawn.snap.item_id == item_id) return &spawn;
    return nullptr;
}

static void forget_parked_ground(u16 item_id)
{
    xr_vector<PendingGroundSpawn>& ground = s_peer_level->pending_ground;
    for (auto it = ground.begin(); it != ground.end(); )
        it = (it->snap.item_id == item_id) ? ground.erase(it) : it + 1;
}

u16 xrr_place_ground_item(const XrrItemSnapshot& snap, const XrrItemPlacement& pl)
{
    bool waits = false;
    const u16 id = place_ground_copy(snap, pl, waits);
    if (!waits) return id;

    if (PendingGroundSpawn* parked = parked_ground_spawn(snap.item_id))
    {
        parked->snap = snap;
        parked->pl   = pl;
    }
    else
        s_peer_level->pending_ground.push_back({ snap, pl, Device.dwTimeGlobal });
    Msg("[xrRazom] ItemSpawn: id=%u sec=%s on the ground — id still being freed, parked",
        u32(snap.item_id), snap.section.c_str());
    return u16(-1);
}

void xrr_release_ground_item_copy(u16 id)
{
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    CSE_Abstract* se = alife->objects().object(id, true);
    if (!se) return;

    if (se->ID_Parent != u16(-1) || !smart_cast<CSE_ALifeItem*>(se))
    {
        Msg("![xrRazom] WorldItemRemove BLOCKED: local=%u sec=%s parent=%u — not a "
            "free-standing item", id, se->s_name.c_str(), se->ID_Parent);
        return;
    }

    // The peer has no xrServer-event seam for the phys-sync cleanup.
    if (XrrNetManager* mgr = XrrNetManager::get())
        mgr->phys_broadcast().on_object_destroyed(id);

    xrr_release_entity(id);
}

// Parented facts

static constexpr u32 PARENTED_WAIT_FRAMES = 3600;

void xrr_park_parented_spawn(u16 item_id, const XrrItemSnapshot& snap, u16 parent_wire)
{
    s_peer_level->pending_parented.push_back(
        { { item_id, Device.dwFrame, Device.dwFrame + PARENTED_WAIT_FRAMES }, snap, parent_wire });
}

// true = consumed (landed or refused for good); false = park and re-ask.
static bool spawn_item_into_parent(const XrrItemSnapshot& snap, u16 item_id, u16 parent_wire)
{
    if (!ai().get_alife()) return false;

    const FactHolder parent = resolve_fact_holder(parent_wire);

    // An offline holder would stay empty for good if parked, so it gets a CSE spawn;
    // a bolt is the exception below. The host actor's mirror is never offline: a miss
    // there means not ready yet.
    CSE_ALifeDynamicObject* offline =
        (!parent.holder.live && parent.holder.se && !parent.holder.se->m_bOnline && parent_wire != XRR_PARENT_HOST_ACTOR)
            ? parent.holder.se : nullptr;
    if (!parent.ok() || (!parent.holder.live && !offline)) return false;

    // The host's bolt lives one online of its holder, and this fact comes as it
    // starts: the mirror is about to come online, so the bolt waits for it.
    if (offline && xrr_section_is_bolt(snap.section.c_str())) return false;

    // A different section at the id is a squatter: the spawn's claim evicts it.
    CSE_Abstract* held = fact_entity(item_id);
    if (held && xr_strcmp(held->s_name.c_str(), snap.section.c_str()) == 0)
    {
        if (held->ID_Parent == parent.id)
        {
            forget_queued_states(item_id);
            xrr_defer_child_props(item_id, snap, parent.id, parent.holder.live != nullptr);
            refresh_if_container(parent.id);
            return true;
        }

        const u16 from = held->ID_Parent;
        const XrrMoveResult result = xrr_move_item(item_id, parent.id, nullptr, u32(-1), u16(-1),
                                              /*host_stated=*/true);
        if (result == XrrMoveResult::InFlight) return false;
        if (result == XrrMoveResult::Refused)
        {
            Msg("![xrRazom] ItemSpawn(parent): id=%u sec=%s -> %u refused by the verb — the "
                "local copy stays at parent %u", item_id, snap.section.c_str(), parent.id, from);
            return true;
        }

        forget_queued_states(item_id);
        xrr_defer_child_props(item_id, snap, parent.id, parent.holder.live != nullptr);
        refresh_if_container(from);
        refresh_if_container(parent.id);
        return true;
    }

    if (offline)
    {
        bool waits = false;
        CSE_Abstract* se = spawn_copy(snap, offline->o_Position, offline->m_tNodeID,
                                      offline->m_tGraphID, parent.id, /*spawns_online=*/false, waits);
        if (!se)
        {
            if (waits) return false;
            Msg("![xrRazom] ItemSpawn(parent): OFFLINE holder %u spawn FAILED sec=%s",
                parent.id, snap.section.c_str());
            return true;
        }
        const bool deferred = xrr_defer_child_props(static_cast<u16>(se->ID), snap, parent.id,
                                                    /*holder_live=*/false);
        Msg("[xrRazom] ItemSpawn(parent): id=%u sec=%s -> OFFLINE holder %u (%s)",
            item_id, snap.section.c_str(), parent.id, deferred ? "deferred to its online" : "CSE apply");
        return true;
    }

    CGameObject* pgo = parent.holder.live;
    bool waits = false;
    CSE_Abstract* se = spawn_copy(snap, pgo->Position(),
                                  pgo->ai_location().level_vertex_id(),
                                  pgo->ai_location().game_vertex_id(), parent.id,
                                  /*spawns_online=*/true, waits);
    if (!se)
    {
        if (waits) return false;
        Msg("![xrRazom] ItemSpawn(parent): spawn FAILED sec=%s parent=%u",
            snap.section.c_str(), parent.id);
        return true;
    }

    xrr_defer_item_props(static_cast<u16>(se->ID), snap, parent.id);

    // An avatar mirror's equip channel may be waiting on exactly this weapon.
    CObject* me = Level().CurrentEntity();
    if (parent.holder.cls == XrrHolderClass::Player && !(me && me->ID() == parent.id))
        if (XrrNetManager* mgr = XrrNetManager::get())
            mgr->mirrors().rearm(parent.id);

    refresh_if_container(parent.id);
    return true;
}

// Moves

static constexpr u32 MOVE_WAIT_FRAMES = 120;

static shared_str fact_section(u16 item_id)
{
    const CSE_Abstract* se = fact_entity(item_id);
    return se ? se->s_name : shared_str();
}

static void forget_parked_move(u16 id)
{
    xr_vector<PendingMove>& moves = s_peer_level->pending_moves;
    for (auto it = moves.begin(); it != moves.end(); )
    {
        if (it->id == id) it = moves.erase(it);
        else              ++it;
    }
}

static void park_world_move(u16 id, const XrrItemPlacement& pl)
{
    forget_parked_move(id);
    if (xrr_log_budget(s_peer_level->move_defer_lines, 32))
        Msg("[xrRazom][possess] ItemMove %u -> world: in flight — deferred", id);
    s_peer_level->pending_moves.push_back({ { id, Device.dwFrame, Device.dwFrame + MOVE_WAIT_FRAMES },
                                            u16(-1), pl, fact_section(id) });
}

void xrr_release_bolts_of(u16 holder_id)
{
    xr_vector<PendingParentedSpawn>& parented = s_peer_level->pending_parented;
    parented.erase(
        std::remove_if(parented.begin(), parented.end(),
                       [holder_id](const PendingParentedSpawn& spawn)
                       { return spawn.parent_wire == holder_id && xrr_section_is_bolt(spawn.snap.section.c_str()); }),
        parented.end());

    CSE_Abstract* holder = xrr_server_entity(holder_id);
    if (!xrr_is_host_creature_se(holder)) return;
    // A copy: each release edits the holder's children.
    const xr_vector<ALife::_OBJECT_ID> children = holder->children;
    for (const ALife::_OBJECT_ID child_id : children)
        if (CSE_Abstract* se = xrr_server_entity(child_id))
            if (xrr_section_is_bolt(se->s_name.c_str()))
                xrr_release_entity(child_id);
}

// A newer fact supersedes a parked spawn, which would otherwise land later and pull
// the item back (the host avatar spawns seconds late).
static void drop_parked_spawn(u16 item_id)
{
    xr_vector<PendingParentedSpawn>& parented = s_peer_level->pending_parented;
    for (auto it = parented.begin(); it != parented.end(); )
        it = (it->id == item_id) ? parented.erase(it) : it + 1;
    forget_parked_ground(item_id);
}

// The join bundle's host-actor items wait in pending_parented for the avatar's
// mirror, so a move of one lands on the parked spawn instead of a missing entity.
static bool retarget_parked_spawn(u16 item_id, u16 dest, const XrrItemPlacement& pl)
{
    const u16 parent_wire = (dest == XRR_ITEM_DEST_SELF) ? XRR_PARENT_OWN_ACTOR : dest;
    if (PendingGroundSpawn* ground = parked_ground_spawn(item_id))
    {
        if (dest == u16(-1))
        {
            ground->pl = pl;
            return true;
        }
        const XrrItemSnapshot snap = std::move(ground->snap);
        forget_parked_ground(item_id);
        xrr_park_parented_spawn(item_id, snap, parent_wire);
        return true;
    }

    xr_vector<PendingParentedSpawn>& parented = s_peer_level->pending_parented;
    auto it = std::find_if(parented.begin(), parented.end(),
                           [item_id](const PendingParentedSpawn& spawn) { return spawn.id == item_id; });
    if (it == parented.end()) return false;

    if (dest != u16(-1))
    {
        it->parent_wire = parent_wire;
        return true;
    }

    const XrrItemSnapshot snap = std::move(it->snap);
    parented.erase(it);
    const u16 id = xrr_place_ground_item(snap, pl);
    if (id != u16(-1))
        xrr_defer_item_props(id, snap);
    return true;
}

// A ground move survives a cross-level LOAD_LEVEL, so it can name a level this peer left.
static bool placement_on_this_level(const XrrItemPlacement& pl)
{
    const CGameGraph* game_graph = ai().get_game_graph();
    if (!game_graph || !ai().get_level_graph() || !game_graph->valid_vertex_id(pl.gvid)) return true;
    return game_graph->vertex(pl.gvid)->level_id() == ai().level_graph().level_id();
}

// No `dest == ID_Parent` shortcut: DEST_SELF resolves inside the verb, which owns
// the no-op verdict.
static XrrMoveResult apply_item_move(const PendingMove& pending)
{
    u16 dest = pending.dest;
    if (dest == XRR_PARENT_HOST_ACTOR)
    {
        // The avatar's mirror spawn waits out precache; facts don't.
        const FactHolder holder = resolve_fact_holder(dest);
        if (!holder.ok()) return XrrMoveResult::InFlight;
        dest = holder.id;
    }

    // Routine: the host also announces moves of items this peer never held. Into a
    // holder this peer has, though, the item should have been here too.
    CSE_Abstract* cur = fact_entity(pending.id);
    // Its creation row is still waiting here (a claim or a client slot).
    if (!cur && xrr::creationrows::peer_parked(pending.id)) return XrrMoveResult::InFlight;
    if (!cur)
    {
        const bool dest_here = dest == XRR_ITEM_DEST_SELF
            || (dest != u16(-1) && resolve_fact_holder(dest).ok());
        if (dest_here && xrr_log_budget(s_peer_level->move_unknown_lines))
            Msg("![xrRazom] ItemMove %u -> %u: no local copy, though the destination "
                "exists here — divergence, fact dropped", pending.id, dest);
        return XrrMoveResult::Refused;
    }

    const u16  from     = cur->ID_Parent;
    const bool to_world = (dest == u16(-1));

    // The host grounded it on that level: this level's copy goes, as a RETIRE would.
    CObject* me = Level().CurrentEntity();
    if (to_world && me && from == me->ID() && !placement_on_this_level(pending.pl))
    {
        Msg("[xrRazom][possess] ItemMove %u -> ground of a level this peer left — own copy retired",
            pending.id);
        xrr_release_entity(pending.id);
        return XrrMoveResult::Applied;
    }

    const bool thrown = to_world && xrr_engine_throws_drop(from);
    const XrrMoveResult res = to_world
        ? xrr_move_item(pending.id, 0xFFFFu, &pending.pl.pos, pending.pl.lvid, pending.pl.gvid, /*host_stated=*/true)
        : xrr_move_item(pending.id, dest, nullptr, u32(-1), u16(-1), /*host_stated=*/true);

    if (res == XrrMoveResult::Refused)
    {
        // Nothing is released: the host's next fact about this id lands on the copy we keep.
        Msg("![xrRazom] ItemMove %u -> %u: refused by the verb — local copy kept (parent %u)",
            pending.id, dest, from);
        return res;
    }
    if (res == XrrMoveResult::InFlight) return res;

    if (res == XrrMoveResult::Applied) refresh_if_container(from);
    if (to_world)
    {
        // A no-op is a copy this peer grounded itself (a reject the drop route lets through,
        // an activating artefact in flight): its own pose stands. So does a thrown one's.
        if (res == XrrMoveResult::Applied && !thrown) apply_placement_to_copy(pending.id, pending.pl);
        return res;
    }
    if (res != XrrMoveResult::Applied) return res;

    forget_spawn_fixed(pending.id);   // a later drop must fall, not freeze
    if (CSE_Abstract* moved = fact_entity(pending.id))
        refresh_if_container(moved->ID_Parent);   // the LOCAL parent the verb resolved
    return res;
}

// ITEM_STATE

static u32 s_state_applied = 0;
static u32 s_state_refused = 0;
static u32 s_state_parked  = 0;   // merged into a not-yet-materialised spawn
static u32 s_state_held    = 0;   // kept with a parked creation row; its replay counts again
static u32 s_state_queued  = 0;   // replayed once the client spawn lands
static u32 s_state_lines   = 0;
static u32 s_queued_lines  = 0;

// The engine built the spawn packet at the online edge, so the client object comes up
// without a state written to the CSE since.
static bool online_without_client(u16 id, CSE_Abstract* se)
{
    const auto* dyn = smart_cast<CSE_ALifeDynamicObject*>(se);
    if (!dyn || !dyn->m_bOnline) return false;
    CObject* obj = Level().Objects.net_Find(id);
    return !obj || obj->getDestroy();
}

// Before applying a new state once the copy is no longer awaiting a client spawn:
// replay queued states onto a live object first so they never land over the newer
// fact, or discard them if the entity is offline, released, or wears another section.
static void flush_queued_states(u16 id, CSE_Abstract* se)
{
    xr_vector<PendingState>& states = s_peer_level->pending_states;
    if (states.empty()) return;

    CObject* obj = (se && g_pGameLevel) ? Level().Objects.net_Find(id) : nullptr;
    const bool live = obj && !obj->getDestroy();

    // Extract first: xrr_apply_item_state can run Lua hooks.
    xr_vector<PendingState> due;
    for (auto it = states.begin(); it != states.end(); )
    {
        if (it->id != id) { ++it; continue; }
        if (live && se->s_name == it->section)
            due.push_back(std::move(*it));
        it = states.erase(it);
    }
    for (const PendingState& pending : due)
        xrr_apply_item_state(pending.id, pending.field_mask, pending.diff);
}

static void apply_queued_states()
{
    xrr_drain_deferred(s_peer_level->pending_states, "item-state", [](PendingState& pending, bool)
    {
        CSE_Abstract* se = fact_entity(pending.id);
        if (!se || se->s_name != pending.section) return true;
        if (CObject* obj = Level().Objects.net_Find(pending.id); obj && !obj->getDestroy())
        {
            xrr_apply_item_state(pending.id, pending.field_mask, pending.diff);
            return true;
        }
        // Gone offline: the CSE already holds the state.
        if (!online_without_client(pending.id, se)) return true;
        if (xrr_client_spawn_queued(pending.id))
            pending.deadline = Device.dwFrame + STATE_WAIT_FRAMES;
        return false;
    });
}

// A parented park of another section than the entity at the id is the id's next tenant,
// so, as a parked ground spawn, it is the id's newest fact.
static bool parked_parented_other_tenant(u16 item_id)
{
    const CSE_Abstract* present = fact_entity(item_id);
    if (!present) return false;
    for (const auto& spawn : s_peer_level->pending_parented)
        if (spawn.id == item_id)
            return xr_strcmp(spawn.snap.section.c_str(), present->s_name.c_str()) != 0;
    return false;
}

static bool merge_into_parked_parented(u16 item_id, u16 field_mask, const PeerInventoryItem& diff)
{
    if (field_mask == INV_F_FIXED) return false;   // a parented snapshot has nowhere to put a pin
    for (auto& spawn : s_peer_level->pending_parented)
    {
        if (spawn.id != item_id) continue;
        xrr_merge_inv_fields(field_mask, diff, spawn.snap);
        return true;
    }
    return false;
}

// A parked spawn has no entity yet, so its state facts merge into it. The snapshot has
// no pin field: a ground spawn takes the pin as its placement.
static bool merge_into_parked(u16 item_id, u16 field_mask, const PeerInventoryItem& diff)
{
    if (PendingGroundSpawn* ground = parked_ground_spawn(item_id))
    {
        xrr_merge_inv_fields(field_mask, diff, ground->snap);
        if (field_mask & INV_F_FIXED)
        {
            ground->pl.fixed = diff.fixed;
            if (diff.fixed)
            {
                ground->pl.pos   = diff.fixed_pos;
                ground->pl.angle = diff.fixed_angle;
            }
        }
        ++s_state_parked;
        return true;
    }
    const bool merged = merge_into_parked_parented(item_id, field_mask, diff);
    if (merged) ++s_state_parked;
    return merged;
}

// A host script freeze after the spawn. The anti-sink lift is dropped: it would
// float the pin.
static bool apply_item_pinned(u16 id, const PeerInventoryItem& diff)
{
    if (!smart_cast<CSE_ALifeItem*>(fact_entity(id))) return false;

    forget_fixup(id);
    CObject* obj = Level().Objects.net_Find(id);
    CGameObject* go = obj ? smart_cast<CGameObject*>(obj) : nullptr;
    if (diff.fixed)
    {
        if (pose_shell(id, diff.fixed_pos, diff.fixed_angle))
        {
            fix_shell(go);
            return true;
        }
        // An offline copy onlines at its CSE pose; a fixup would expire long before.
        auto* dyn = smart_cast<CSE_ALifeDynamicObject*>(fact_entity(id));
        if (dyn && !dyn->m_bOnline && dyn->ID_Parent == u16(-1))
        {
            dyn->o_Position = diff.fixed_pos;
            dyn->o_Angle    = diff.fixed_angle;
        }
        else
            queue_exact_fixup(id, diff.fixed_pos, diff.fixed_angle);   // drained before the pin
        note_spawn_fixed(id);
        return true;
    }
    forget_spawn_fixed(id);
    if (CPhysicsShell* sh = go ? xrr_item_shell(go) : nullptr)
        for (u16 i = 0; i < sh->get_ElementsNumber(); ++i)
            sh->get_ElementByStoreOrder(i)->ReleaseFixed();
    return true;
}

// Fact handlers

void xrr_handle_item_spawn(XrrReader& rd)
{
    const u16 item_id = rd.r_u16();
    XrrItemSnapshot snap;
    if (!snap.read(rd)) return;
    const u16 parent = rd.r_u16();
    XrrItemPlacement pl;
    pl.read(rd);
    if (!rd.good() || snap.section.empty()) return;

    if (parent == 0)
    {
        Msg("![xrRazom] ItemSpawn %s(%u): raw 0 parent on the wire — retired encoding, dropped",
            snap.section.c_str(), item_id);
        return;
    }

    if (parent != u16(-1))
    {
        forget_parked_ground(item_id);
        if (!spawn_item_into_parent(snap, item_id, parent))
            xrr_park_parented_spawn(item_id, snap, parent);
        return;
    }

    drop_parked_spawn(item_id);
    const u16 id = xrr_place_ground_item(snap, pl);
    if (id == u16(-1)) return;

    xrr_defer_item_props(id, snap);
}

void xrr_handle_item_move(XrrReader& rd)
{
    const u16 item_id = rd.r_u16();
    u16       dest    = rd.r_u16();
    XrrItemPlacement pl;
    pl.read(rd);
    if (!rd.good() || !g_pGameLevel) return;

    xrr_intent_clear_inflight(item_id);

    if (dest == 0)
    {
        Msg("![xrRazom] ItemMove %u: raw 0 dest on the wire — retired encoding, dropped",
            item_id);
        return;
    }
    xrr_apply_host_move(item_id, dest, pl);
}

void xrr_apply_host_move(u16 item_id, u16 dest, const XrrItemPlacement& pl)
{
    forget_parked_move(item_id);
    if (retarget_parked_spawn(item_id, dest, pl)) return;

    const u32 wait = (dest == XRR_PARENT_HOST_ACTOR) ? PARENTED_WAIT_FRAMES : MOVE_WAIT_FRAMES;
    const PendingMove mv{ { item_id, Device.dwFrame, Device.dwFrame + wait }, dest, pl,
                         fact_section(item_id) };
    if (apply_item_move(mv) != XrrMoveResult::InFlight) return;

    if (xrr_log_budget(s_peer_level->move_defer_lines, 32))
        Msg("[xrRazom][possess] ItemMove %u -> %u: in flight — deferred", item_id, dest);
    s_peer_level->pending_moves.push_back(mv);
}

void xrr_handle_item_remove(XrrDown& down)
{
    const u16 item_id = down.rd.r_u16();
    const u8  reason  = down.rd.r_u8();
    if (!down.rd.good() || !g_pGameLevel) return;

    xrr_intent_clear_inflight(item_id);

    forget_parked_move(item_id);
    forget_queued_states(item_id);
    xrr::creationrows::peer_forget(item_id);
    XrrPdaSync::forget_stash_object(item_id);
    drop_parked_spawn(item_id);
    down.peer.net.mirrors().drop_waiting_grenade(item_id);

    CSE_Abstract* se = fact_entity(item_id);
    if (!se) return;

    if (se->ID_Parent == u16(-1))
    {
        xrr_release_ground_item_copy(item_id);
        return;
    }

    // Released wherever it sits, our own inventory included: the host decided from the
    // authoritative view, and a second opinion from this laggier side can only drop a
    // true fact.
    const u16 holder = se->ID_Parent;
    if (!smart_cast<CSE_ALifeItem*>(se))
    {
        // A removal only names an item on the host, so this is a divergence.
        Msg("![xrRazom] ItemRemove: id=%u names %s (parent %u) here, not an item — kept",
            item_id, se->s_name.c_str(), holder);
        return;
    }

    CObject* me = Level().CurrentEntity();
    Msg("[xrRazom] ItemRemove: id=%u sec=%s destroyed inside %u reason=%u%s — releasing "
        "the local copy", item_id, se->s_name.c_str(), holder, reason,
        (me && holder == me->ID()) ? " (OUR OWN inventory — host-stated)" : "");
    down.peer.net.phys_broadcast().on_object_destroyed(item_id);
    xrr_release_entity(item_id);
    refresh_if_container(holder);
}

void xrr_handle_item_state(XrrReader& rd)
{
    const u8* payload    = rd.cursor;
    const u16 item_id    = rd.r_u16();
    const u16 field_mask = rd.r_u16();
    if (!rd.good()) return;

    PeerInventoryItem diff{};
    if (!xrr_read_inv_fields(rd, field_mask, diff)) return;

    // A parked ground spawn, or a parented one of another section, is the id's newest fact,
    // so it wins over an entity still at the id: that is the old tenant on its way out.
    if ((!fact_entity(item_id) || parked_ground_spawn(item_id) || parked_parented_other_tenant(item_id))
        && merge_into_parked(item_id, field_mask, diff))
    {
        ++s_state_applied;
        if (xrr_log_budget(s_state_lines, 40))
            Msg("[xrRazom][diag] ItemState id=%u mask=0x%03X -> merged into a parked spawn", item_id, field_mask);
        return;
    }
    if (xrr::creationrows::peer_hold_item_state(item_id, payload, size_t(rd.cursor - payload)))
    {
        ++s_state_held;
        if (xrr_log_budget(s_state_lines, 40))
            Msg("[xrRazom][diag] ItemState id=%u mask=0x%03X -> held with its parked row", item_id, field_mask);
        return;
    }

    if (field_mask == INV_F_FIXED)
    {
        const bool pinned = apply_item_pinned(item_id, diff);
        if (pinned) ++s_state_applied; else ++s_state_refused;
        if (!pinned || xrr_log_budget(s_state_lines, 40))
            Msg("[xrRazom][diag] ItemState id=%u pin=%d -> %s", item_id, diff.fixed ? 1 : 0,
                pinned ? "applied" : "refused");
        return;
    }

    // An attach that lands before the copy's client object would otherwise be lost; a
    // detach also clears one a row queued.
    if ((field_mask & INV_F_ATTACHED) && fact_entity(item_id))
        xrr_queue_client_flags(item_id, diff.attached ? XRR_ROW_ATTACHED : 0,
                               diff.attached ? 0 : XRR_ROW_ATTACHED);

    // If the copy is no longer awaiting a client spawn, flush any states queued for it
    // before this fact lands so an older replay never overwrites it.
    if (!s_peer_level->pending_states.empty())
        if (CSE_Abstract* pre = fact_entity(item_id); !online_without_client(item_id, pre))
            flush_queued_states(item_id, pre);

    // Never re-parents: parentage is the verb's alone.
    bool applied = xrr_apply_item_state(item_id, field_mask, diff);
    // A parented spawn parked over the entity lands later with its own snapshot, which
    // must not be older than this state.
    if (applied) merge_into_parked_parented(item_id, field_mask, diff);
    const bool parked = !applied && merge_into_parked(item_id, field_mask, diff);
    if (parked) applied = true;

    if (applied) ++s_state_applied; else ++s_state_refused;

    CSE_Abstract* se = fact_entity(item_id);
    refresh_if_container(se ? se->ID_Parent : u16(-1));

    // SE_DATA lands on the CSE and ATTACHED has its own queue: neither needs a client replay.
    const u16 replay_mask = field_mask & ~u16(INV_F_SE_DATA | INV_F_ATTACHED);
    const bool queued = applied && !parked && replay_mask
        && online_without_client(item_id, se);
    if (queued)
    {
        ++s_state_queued;
        s_peer_level->pending_states.push_back(
            { { item_id, Device.dwFrame, Device.dwFrame + STATE_WAIT_FRAMES }, se->s_name, replay_mask, diff });
    }

    if (!applied || (queued ? xrr_log_budget(s_queued_lines, 40)
                            : xrr_log_budget(s_state_lines, 40)))
        Msg("[xrRazom][diag] ItemState id=%u mask=0x%03X sec=%s parent=%u -> %s",
            item_id, field_mask,
            se ? se->s_name.c_str() : "<none>",
            se ? se->ID_Parent : u16(-1),
            parked ? "merged into a parked spawn" : queued ? "applied, queued for the client spawn"
                   : applied ? "applied" : "refused");
}

// Lifecycle

static void print_link_census(const char* reason)
{
    if (s_link_calls)
        Msg("[xrRazom][diag] worlditem-link census (%s): calls=%u no_entity=%u linked=%u "
            "(free=%u verb_moved=%u) blocked=%u (mismatch=%u verb_refused=%u)",
            reason, s_link_calls, s_link_no_entity, s_link_free + s_link_moved,
            s_link_free, s_link_moved,
            s_link_mismatch + s_link_refused,
            s_link_mismatch, s_link_refused);

    s_link_calls = s_link_no_entity = s_link_free = s_link_moved = 0;
    s_link_mismatch = s_link_refused = s_link_lines = 0;
}

static void print_state_census(const char* reason)
{
    if (s_state_applied || s_state_refused || s_state_held)
        Msg("[xrRazom][diag] item-state census (%s): applied=%u (parked=%u, queued for client spawn=%u) "
            "held=%u refused=%u", reason, s_state_applied, s_state_parked, s_state_queued,
            s_state_held, s_state_refused);

    s_state_applied = s_state_refused = s_state_parked = s_state_held = s_state_queued = 0;
    s_state_lines = s_queued_lines = 0;
}

void xrr_item_facts_peer_tick()
{
    xrr_drain_deferred(s_peer_level->pending_fixups, "item-fixup", [](PendingFixup& fixup, bool)
    {
        return pose_shell(fixup.id, fixup.pos, fixup.angle);
    });

    xrr_drain_deferred(s_peer_level->pending_parented, "item-spawn(parent)",
                       [](PendingParentedSpawn& spawn, bool last)
    {
        if (spawn_item_into_parent(spawn.snap, spawn.id, spawn.parent_wire)) return true;
        if (!last) return false;
        Msg("![xrRazom] ItemSpawn(parent): id=%u sec=%s parent=%u never landed — fact "
            "dropped (holder never resolved, or the copy never came online)",
            spawn.id, spawn.snap.section.c_str(), spawn.parent_wire);
        return true;
    });

    // Only an entity of the spawn's own section gets the link: another section is the
    // occupant still leaving, and the link would log its mismatch every tick.
    xr_vector<PendingGroundSpawn>& ground = s_peer_level->pending_ground;
    for (size_t i = 0; i < ground.size(); )
    {
        bool waits = false;
        const CSE_Abstract* occupant = fact_entity(ground[i].snap.item_id);
        const u16 id = occupant && !xr_strcmp(occupant->s_name.c_str(), ground[i].snap.section.c_str())
            ? place_ground_copy(ground[i].snap, ground[i].pl, waits)
            : spawn_ground_copy(ground[i].snap, ground[i].pl, waits);
        if (waits) { ++i; continue; }

        const XrrItemSnapshot snap = std::move(ground[i].snap);
        ground.erase(ground.begin() + i);
        if (id != u16(-1)) xrr_defer_item_props(id, snap);
    }
    if (!ground.empty() && s_peer_level->ground_wait_log.due(ground.front().since_ms))
    {
        const PendingGroundSpawn& oldest = ground.front();
        string256 cause;
        Msg("![xrRazom] ItemSpawn: id=%u sec=%s still waiting after %u s on %s (%u ground spawns waiting)",
            u32(oldest.snap.item_id), oldest.snap.section.c_str(), (Device.dwTimeGlobal - oldest.since_ms) / 1000,
            xrr_claim_wait_cause(oldest.snap.item_id, cause), u32(ground.size()));
    }

    xrr_drain_deferred(s_peer_level->pending_moves, "item-move", [](PendingMove& pending, bool last)
    {
        if (apply_item_move(pending) != XrrMoveResult::InFlight) return true;
        // Re-armed while the row is parked: it waits as long as the row does.
        if (!fact_entity(pending.id) && xrr::creationrows::peer_parked(pending.id))
        {
            pending.deadline = Device.dwFrame + MOVE_WAIT_FRAMES;
            return false;
        }
        if (!last) return false;
        // The verb waits on the item's client object or the destination's. The section
        // stops the hold from passing to the id's next tenant.
        if (CSE_Abstract* se = fact_entity(pending.id))
        {
            if (!pending.section.size()) pending.section = se->s_name;
            const FactHolder dest = resolve_fact_holder(pending.dest);
            if (se->s_name == pending.section
                && (xrr_client_spawn_queued(pending.id) || (dest.ok() && xrr_client_spawn_queued(dest.id))))
            {
                pending.deadline = Device.dwFrame + MOVE_WAIT_FRAMES;
                return false;
            }
        }
        if (pending.dest == XRR_PARENT_HOST_ACTOR && !resolve_fact_holder(pending.dest).ok())
        {
            Msg("![xrRazom] ItemMove %u: the host actor's avatar mirror never registered — "
                "fact dropped", pending.id);
            return true;
        }
        CSE_Abstract* se = xrr_server_entity(pending.id);
        Msg("![xrRazom][possess] ItemMove %u -> %u: online with no client object after %u "
            "frames (CSE parent %u) — fact dropped, this is a divergence",
            pending.id, pending.dest, Device.dwFrame - pending.queued, se ? se->ID_Parent : u16(-1));
        return true;
    });

    apply_queued_states();

    // CPhysicItem::net_Spawn builds the shell after the net_Spawn seam fires, so the
    // first tick with a shell is the earliest a pin can act.
    xr_vector<PendingClientFlags>& client_flags = s_peer_level->client_flags;
    for (auto it = client_flags.begin(); it != client_flags.end();)
    {
        CSE_Abstract* se = fact_entity(it->id);
        const auto* dyn = smart_cast<CSE_ALifeDynamicObject*>(se);
        if (!se || se->s_name != it->section || !it->flags) { it = client_flags.erase(it); continue; }
        if (!dyn || !dyn->m_bOnline) { ++it; continue; }

        CObject* obj = g_pGameLevel ? Level().Objects.net_Find(it->id) : nullptr;
        CGameObject* go = obj ? smart_cast<CGameObject*>(obj) : nullptr;
        bool done = go != nullptr;
        if (go && (it->flags & XRR_ROW_FIXED))
        {
            if (xrr_item_shell(go)) fix_shell(go);
            else                    done = false;
        }
        if (go && (it->flags & XRR_ROW_ATTACHED))
            if (CInventoryItem* itm = smart_cast<CInventoryItem*>(go))
            {
                const CInventoryOwner* owner = smart_cast<CInventoryOwner*>(go->H_Parent());
                const bool was_attached = owner && owner->attached(itm);
                xrr_apply_mirror_item_attached(itm, true);
                if (!was_attached)
                    Msg("[xrRazom] client flags: id=%u sec=%s attach to %u -> attached=%d", u32(it->id),
                        it->section.c_str(), go->H_Parent() ? u32(go->H_Parent()->ID()) : u32(-1),
                        owner && owner->attached(itm) ? 1 : 0);
            }
        if (go && (it->flags & XRR_ROW_MODES))
        {
            apply_row_modes(go, it->fire_mode, it->gl_mode);
            it->flags &= u8(~XRR_ROW_MODES);
        }

        if (!done && (++it->online_frames <= CLIENT_FLAGS_WAIT_FRAMES || xrr_client_spawn_queued(it->id)))
        { ++it; continue; }
        if (!done)
            Msg("![xrRazom] client flags 0x%02X for id=%u sec=%s: no client object or shell after %u "
                "online frames — dropped", u32(it->flags), u32(it->id), it->section.c_str(),
                it->online_frames);
        it = client_flags.erase(it);
    }
}

void xrr_item_facts_peer_end_level(const char* reason)
{
    print_link_census(reason);
    print_state_census(reason);
}
