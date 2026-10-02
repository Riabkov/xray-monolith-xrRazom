#include "stdafx.h"
#include "pch_script.h"
#include "xrr_item_facts_host.h"
#include "xrr_entity_release.h"
#include "xrr_possession.h"
#include "xrr_container_sync.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "Level.h"
#include "GameObject.h"
#include "Inventory_item.h"
#include "Missile.h"
#include "Explosive.h"
#include "../../xrphysics/PhysicsShell.h"
#include "../../xrphysics/IPhysicsShellHolder.h"
#include "ai_space.h"
#include "script_engine.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife_Items.h"

// The g_pGameLevel test is the level-unload guard: facts for the departing
// level's ids would land on peers after their new-level spawn.
static XrrNetManager* host_session()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || !mgr->is_host() || !g_pGameLevel)
        return nullptr;
    return mgr;
}

// Suppression ledger

struct WorldItemSuppress
{
    u16  item_id;
    u32  sender_conn;   // 0 only with spawn_only
    u32  expire_tick;
    bool spawn_only;
};

static xr_vector<WorldItemSuppress> s_suppress;
static constexpr u32 SUPPRESS_TTL_MS = 2000;

void xrr_suppress_world_item(u16 item_id, u32 sender_conn_or_zero, bool spawn_only)
{
    s_suppress.push_back({ item_id, sender_conn_or_zero,
                           Device.dwTimeGlobal + SUPPRESS_TTL_MS, spawn_only });
}

template <class Pred>
static xr_vector<WorldItemSuppress>::iterator find_suppress(u16 item_id, Pred pred)
{
    const u32 now = Device.dwTimeGlobal;
    for (auto it = s_suppress.begin(); it != s_suppress.end(); )
    {
        if (now > it->expire_tick) { it = s_suppress.erase(it); continue; }
        if (it->item_id == item_id && pred(*it)) return it;
        ++it;
    }
    return s_suppress.end();
}

static bool spawn_announced_elsewhere(u16 item_id)
{
    // Sequenced: find_suppress erases expired entries, which moves end().
    const auto it = find_suppress(item_id, [](const WorldItemSuppress& s) { return s.spawn_only; });
    return it != s_suppress.end();
}

static u32 pop_world_item_exclude(u16 item_id)
{
    auto it = find_suppress(item_id, [](const WorldItemSuppress& s) { return s.sender_conn != 0; });
    if (it == s_suppress.end()) return 0;
    const u32 result = it->sender_conn;
    s_suppress.erase(it);
    return result;
}

// A window, not a per-id mark: quest families remove by id from inside vanilla
// Lua, so only WHEN the consume happens is known.
static u32 s_consume_window_until = 0;
static constexpr u32 CONSUME_WINDOW_MS = 2000;

void xrr_arm_quest_consume_window()
{
    if (!host_session()) return;
    s_consume_window_until = Device.dwTimeGlobal + CONSUME_WINDOW_MS;
}

// Only hooks that still know the parent may call this: by broadcast time the
// engine has rejected the item from its holder and the SE reads free-standing.
static u8 removal_cause_for(u16 parent_id)
{
    return (Device.dwTimeGlobal <= s_consume_window_until && xrr_is_player_dummy(parent_id))
         ? XRR_ITEM_REMOVE_CONSUME
         : XRR_ITEM_REMOVE_DESTROY;
}

// Channel membership

// Explosives are the one CSE_ALifeItem vanilla places loose in all.spawn; the peer
// loaded those too, so announcing one would mint a same-id duplicate there. A
// script create carries no spawn id.
bool xrr_item_rides_world_channel(CSE_Abstract* se)
{
    if (!se || se->ID_Parent != u16(-1)) return false;
    if (!smart_cast<CSE_ALifeItem*>(se)) return false;
    if (smart_cast<CSE_ALifeItemExplosive*>(se))
        return se->m_tSpawnID == ALife::_SPAWN_ID(-1);
    return true;
}

static bool is_thrown_bolt_expiring(u16 item_id)
{
    CObject* obj = Level().Objects.net_Find(item_id);
    if (!smart_cast<CMissile*>(obj) || smart_cast<CExplosive*>(obj)) return false;
    CSE_Abstract* se = xrr_server_entity(item_id);
    return se && smart_cast<CSE_ALifeItem*>(se) != nullptr;
}

// flCanSave is the engine's thrown-vs-lootable test.
static bool is_thrown_grenade_detonating(CSE_Abstract* se)
{
    CSE_ALifeObject* ao = se ? smart_cast<CSE_ALifeObject*>(se) : nullptr;
    if (!ao || ao->m_flags.test(CSE_ALifeObject::flCanSave)) return false;
    CObject* obj = Level().Objects.net_Find(se->ID);
    return smart_cast<CMissile*>(obj) && smart_cast<CExplosive*>(obj);
}

// Holder classification

// Snapshots only seed a live NPC's inventory; every change after that is a fact.
static bool holder_takes_item_facts(const XrrHolder& h)
{
    return h.cls != XrrHolderClass::None;
}

// A holder being torn down takes its children with it on every machine; per-child
// REMOVEs would race that cascade.
static bool parent_dying(u16 parent_id)
{
    CObject* pobj = Level().Objects.net_Find(parent_id);
    return xrr_release_in_flight(parent_id) || (pobj && pobj->getDestroy());
}

static u32 avatar_owner_conn(u16 parent_id)
{
    XrrNetManager* mgr = host_session();
    if (!mgr || !xrr_is_player_dummy(parent_id)) return 0;

    const u64 netid = mgr->dummies().peer_netid(parent_id);
    if (!netid) return 0;
    const HSteamNetConnection conn = mgr->get_player_manager()->conn_by_netid(netid);
    return conn == k_HSteamNetConnection_Invalid ? 0 : static_cast<u32>(conn);
}

// The mod-facing freeze is Fix() on every element; CPHObject::Freeze / isEnabled
// answer a different question.
bool xrr_item_is_fixed(u16 id)
{
    if (!g_pGameLevel) return false;
    CObject* obj = Level().Objects.net_Find(id);
    CPhysicsShell* sh = xrr_item_shell(obj ? smart_cast<CGameObject*>(obj) : nullptr);
    if (!sh || !sh->get_ElementsNumber()) return false;
    for (u16 i = 0; i < sh->get_ElementsNumber(); ++i)
        if (!sh->get_ElementByStoreOrder(i)->isFixed()) return false;
    return true;
}

// Deferred-fact queues

// Both creation seams bake the entity's fields only after the mint returns.
struct PendingCreation : XrrDeferred { u16 parent_id; };
static xr_vector<PendingCreation> s_pending_creations;
// spawn_supplies creates a holder's gear from inside its own spawn, frames before
// the holder's CObject exists.
static constexpr u32 XRR_CREATION_PARENT_WAIT_FRAMES = 120;

// NPC death ejects every item and re-parents the non-weapons onto the corpse
// within the frame, so a reject is re-tested for free-standing a frame later.
struct PendingReject : XrrDeferred {};
static xr_vector<PendingReject> s_pending_rejects;

// Wire writers

void xrr_write_item_spawn(XrrWriter& w, CSE_Abstract* se, u16 parent_wire)
{
    CSE_ALifeDynamicObject* dyn = smart_cast<CSE_ALifeDynamicObject*>(se);

    w.w_u16(static_cast<u16>(se->ID));
    xrr_item_snapshot_of_se(se).write(w);
    w.w_u16(parent_wire);

    XrrItemPlacement pl;
    if (dyn)
    {
        pl.pos  = dyn->o_Position;
        pl.lvid = dyn->m_tNodeID;
        pl.gvid = dyn->m_tGraphID;
    }
    // o_Angle, not the shell's quaternion: net_Spawn orients from this field.
    pl.angle = se->o_Angle;
    pl.fixed = parent_wire == u16(-1) && xrr_item_is_fixed(static_cast<u16>(se->ID));
    pl.write(w);
}

// An NPC's head torch carries vanilla's anim_item, yet it lasts the night and the
// mirror lights this very item.
static bool is_npc_head_torch(CSE_Abstract* se, u16 parent)
{
    return 0 == xr_strcmp(se->s_name.c_str(), "device_torch")
        && xrr_classify_holder(parent).cls == XrrHolderClass::LiveNpc;
}

// parent 0xFFFF = free-standing in the world.
static void broadcast_item_spawn_to(CSE_Abstract* se, u16 parent, u32 exclude_conn)
{
    XrrNetManager* mgr = host_session();
    if (!mgr) return;

    // Use-animation props live under a second. The REMOVE arm stays unguarded: a
    // peer already carrying one must still be told to drop it.
    if (xrr_section_is_anim_prop(se->s_name.c_str()) && !is_npc_head_torch(se, parent)) return;

    XrrWriter w;
    // 0 is a RELATIVE id ("this machine's actor"); readers reject a raw 0.
    xrr_write_item_spawn(w, se, parent == 0 ? XRR_PARENT_HOST_ACTOR : parent);

    if (exclude_conn)
        mgr->send_rpc_all_except(static_cast<HSteamNetConnection>(exclude_conn),
                                 XrrMsgType::ITEM_SPAWN, w.buf);
    else
        mgr->send_rpc_all(XrrMsgType::ITEM_SPAWN, w.buf);
}

static void broadcast_item_spawn(CSE_Abstract* se)
{
    broadcast_item_spawn_to(se, u16(-1), pop_world_item_exclude(static_cast<u16>(se->ID)));
}

static void send_item_spawn_to_owner(CSE_Abstract* se, u16 avatar_id)
{
    XrrNetManager* mgr = host_session();
    if (!mgr) return;
    if (xrr_section_is_anim_prop(se->s_name.c_str())) return;
    const u64 netid = mgr->dummies().peer_netid(avatar_id);
    if (!netid) return;

    XrrWriter w;
    xrr_write_item_spawn(w, se, XRR_PARENT_OWN_ACTOR);
    mgr->send_rpc_to(netid, XrrMsgType::ITEM_SPAWN, w.buf);
}

static void broadcast_item_move(u16 item_id, u16 new_parent)
{
    XrrNetManager* mgr = host_session();
    if (!mgr) return;

    const u32 exclude = pop_world_item_exclude(item_id);

    // The spot the item is leaving; only the world arm (0xFFFF) consumes it.
    XrrItemPlacement pl;
    if (const CALifeSimulator* alife = ai().get_alife())
        if (CSE_Abstract* se = alife->objects().object(item_id, true))
        {
            pl.angle = se->o_Angle;
            if (CSE_ALifeDynamicObject* dyn = smart_cast<CSE_ALifeDynamicObject*>(se))
            {
                pl.pos  = dyn->o_Position;
                pl.lvid = dyn->m_tNodeID;
                pl.gvid = dyn->m_tGraphID;
            }
        }
    pl.fixed = xrr_item_is_fixed(item_id);

    auto build = [&](u16 dest)
    {
        XrrWriter w;
        w.w_u16(item_id);
        w.w_u16(dest);
        pl.write(w);
        return w.buf;
    };

    // A peer has no mirror of its own avatar, so its copy says XRR_ITEM_DEST_SELF.
    const u32 owner_conn = avatar_owner_conn(new_parent);
    if (owner_conn)
    {
        const xr_vector<u8> self_buf  = build(XRR_ITEM_DEST_SELF);
        const xr_vector<u8> other_buf = build(new_parent);
        const HSteamNetConnection skip = exclude ? static_cast<HSteamNetConnection>(exclude)
                                                 : k_HSteamNetConnection_Invalid;
        // A copy: ready_conns hands out a scratch buffer no send may outlive.
        const xr_vector<HSteamNetConnection> conns = mgr->ready_conns(skip);
        for (HSteamNetConnection c : conns)
            XrrRpcDispatcher::send_reliable(c, XrrMsgType::ITEM_MOVE,
                static_cast<u32>(c) == owner_conn ? self_buf : other_buf);
        return;
    }

    const xr_vector<u8> buf = build(new_parent == 0 ? XRR_PARENT_HOST_ACTOR : new_parent);
    if (exclude)
        mgr->send_rpc_all_except(static_cast<HSteamNetConnection>(exclude),
                                 XrrMsgType::ITEM_MOVE, buf);
    else
        mgr->send_rpc_all(XrrMsgType::ITEM_MOVE, buf);
}

static void broadcast_item_remove(u16 item_id, u8 reason)
{
    XrrNetManager* mgr = host_session();
    if (!mgr) return;

    const u32 exclude = pop_world_item_exclude(item_id);

    XrrWriter w;
    w.w_u16(item_id);
    w.w_u8(reason);

    if (exclude)
        mgr->send_rpc_all_except(static_cast<HSteamNetConnection>(exclude),
                                 XrrMsgType::ITEM_REMOVE, w.buf);
    else
        mgr->send_rpc_all(XrrMsgType::ITEM_REMOVE, w.buf);
}

// ITEM_STATE

static CSE_Abstract* item_state_target(u16 item_id, u16& field_mask)
{
    if (!host_session()) return nullptr;

    // SLOT / PLACE belong to the equip channel.
    field_mask &= ~u16(INV_F_SLOT | INV_F_PLACE);
    if (!field_mask) return nullptr;

    // The queued spawn carries these fields; peers do not have the entity yet.
    for (const auto& c : s_pending_creations)
        if (c.id == item_id) return nullptr;

    CSE_Abstract* se = xrr_server_entity(item_id);
    if (!se || !smart_cast<CSE_ALifeItem*>(se)) return nullptr;

    if (xrr_section_is_anim_prop(se->s_name.c_str())) return nullptr;
    return se;
}

static void send_item_state(u16 item_id, u16 field_mask, const XrrItemSnapshot& src,
                            u32 exclude_conn)
{
    XrrWriter w;
    w.w_u16(item_id);
    w.w_u16(field_mask);
    xrr_write_inv_fields(w, field_mask, src);

    XrrNetManager* mgr = XrrNetManager::get();   // non-null: item_state_target checked
    if (exclude_conn)
        mgr->send_rpc_all_except(static_cast<HSteamNetConnection>(exclude_conn),
                                 XrrMsgType::ITEM_STATE, w.buf);
    else
        mgr->send_rpc_all(XrrMsgType::ITEM_STATE, w.buf);
}

void xrr_broadcast_item_state(u16 item_id, u16 field_mask, u32 exclude_conn)
{
    CSE_Abstract* se = item_state_target(item_id, field_mask);
    if (!se) return;
    send_item_state(item_id, field_mask,
                    xrr_item_snapshot_of_se(se, (field_mask & INV_F_SE_DATA) != 0),
                    exclude_conn);
}

void xrr_forward_item_state(u16 item_id, u16 field_mask, const XrrItemSnapshot& src,
                            u32 exclude_conn)
{
    if (!item_state_target(item_id, field_mask)) return;
    send_item_state(item_id, field_mask, src, exclude_conn);
}

void xrr_on_item_shell_frozen(CPhysicsShell* shell, bool /*frozen*/)
{
    if (!host_session() || !shell || !shell->get_ElementsNumber()) return;

    IPhysicsShellHolder* holder = shell->get_ElementByStoreOrder(0)->PhysicsRefObject();
    if (!holder) return;
    const u16 id = holder->ObjectID();

    CSE_Abstract* se = xrr_server_entity(id);
    if (!se || se->ID_Parent != u16(-1) || !xrr_item_rides_world_channel(se)) return;
    xrr_broadcast_item_state(id, INV_F_FIXED);
}

// Held-item removal

// Callers have already classified the parent.
static void state_held_item_removal(u16 item_id, u16 parent_id)
{
    if (parent_dying(parent_id)) return;

    // Peers never heard of a still-queued creation: drop it and send no remove.
    for (auto it = s_pending_creations.begin(); it != s_pending_creations.end(); ++it)
        if (it->id == item_id) { s_pending_creations.erase(it); return; }

    const u8 cause = removal_cause_for(parent_id);
    // The peer cannot report a CONSUME back, so the host drops its record here.
    if (cause == XRR_ITEM_REMOVE_CONSUME)
        xrr_forget_avatar_item_by_avatar(parent_id, item_id);
    broadcast_item_remove(item_id, cause);
}

// Host-side seams

void xrr_on_world_item_reject(u16 item_id, u16 parent_id)
{
    if (!host_session()) return;

    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    CSE_Abstract* se = alife->objects().object(item_id, true);
    if (!xrr_item_rides_world_channel(se)) return;

    // Offline limbo on its way to release; the offline hook already stated the removal.
    const CSE_ALifeObject* ao = smart_cast<CSE_ALifeObject*>(se);
    if (ao && !ao->m_bOnline
        && xrr_classify_holder(parent_id).cls == XrrHolderClass::Player)
        return;

    s_pending_rejects.push_back({ { item_id, Device.dwFrame, Device.dwFrame + 1 } });
}

void xrr_on_world_item_online(u16 item_id)
{
    if (!host_session()) return;

    if (spawn_announced_elsewhere(item_id)) return;

    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    CSE_Abstract* se = alife->objects().object(item_id, true);
    if (!xrr_item_rides_world_channel(se)) return;

    broadcast_item_spawn(se);
}

static u32 s_taken_parented_lines = 0;

void xrr_on_world_item_taken(u16 item_id, u16 new_parent)
{
    XrrNetManager* mgr = host_session();
    if (!mgr) return;

    // A surviving settled entry would stop a re-drop near the old spot from being re-tracked.
    mgr->phys_broadcast().on_object_destroyed(item_id);

    // Not the registry: the non-alife NPC bolt is a lootable item with no registry row.
    CSE_Abstract* se = xrr_server_entity(item_id);
    if (!se || !smart_cast<CSE_ALifeItem*>(se)) return;

    if (se->ID_Parent != u16(-1))
    {
        if (xrr_log_budget(s_taken_parented_lines))
            Msg("![xrRazom] ItemTaken %u -> %u: reads parented to %u here, no reject ran "
                "first — fact dropped, this is a divergence",
                item_id, new_parent, u32(se->ID_Parent));
        return;
    }

    broadcast_item_move(item_id, new_parent);
}

void xrr_on_world_item_offline(u16 item_id)
{
    XrrNetManager* mgr = host_session();
    if (!mgr) return;

    mgr->phys_broadcast().on_object_destroyed(item_id);

    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    CSE_Abstract* se = alife->objects().object(item_id, true);

    // The last hook that sees a script-offlined held item still held: the reject
    // and release that follow see it free-standing.
    if (se && se->ID_Parent != u16(-1) && smart_cast<CSE_ALifeItem*>(se)
        && xrr_classify_holder(se->ID_Parent).cls == XrrHolderClass::Player)
    {
        state_held_item_removal(item_id, se->ID_Parent);
        return;
    }

    if (xrr_item_rides_world_channel(se))
        broadcast_item_remove(item_id, XRR_ITEM_REMOVE_OFFLINE);
}

void xrr_on_world_item_destroy(u16 item_id, u16 parent_at_destroy)
{
    XrrNetManager* mgr = host_session();
    if (!mgr) return;

    mgr->phys_broadcast().on_object_destroyed(item_id);

    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    CSE_Abstract* se = alife->objects().object(item_id, true);

    if (parent_at_destroy == u16(-1))
    {
        if (xrr_item_rides_world_channel(se))
        {
            if (!is_thrown_grenade_detonating(se))       // every machine runs its own fuse
                broadcast_item_remove(item_id, XRR_ITEM_REMOVE_DESTROY);
        }
        // The host's thrown bolt has no alife record; its expiry is the only thing
        // that ends the peers' adopted copy.
        else if (is_thrown_bolt_expiring(item_id))
            broadcast_item_remove(item_id, XRR_ITEM_REMOVE_DESTROY);
    }
    else if (se && smart_cast<CSE_ALifeItem*>(se)
             && holder_takes_item_facts(xrr_classify_holder(parent_at_destroy)))
        state_held_item_removal(item_id, parent_at_destroy);
}

void xrr_on_item_created_in_parent(u16 item_id, u16 parent_id)
{
    if (parent_id == u16(-1)) return;     // the online hook owns it
    if (!host_session()) return;

    s_pending_creations.push_back({ { item_id, Device.dwFrame,
                                      Device.dwFrame + XRR_CREATION_PARENT_WAIT_FRAMES },
                                    parent_id });
}

u32 xrr_creations_pending_for_parent(u16 parent_id)
{
    u32 n = 0;
    for (const auto& c : s_pending_creations)
        if (c.parent_id == parent_id && c.queued == Device.dwFrame) ++n;
    return n;
}

bool xrr_has_pending_creations(u16 parent_id)
{
    for (const auto& c : s_pending_creations)
        if (c.parent_id == parent_id) return true;
    return false;
}

void xrr_on_host_alife_item_release(u16 item_id, u16 parent_id)
{
    if (!host_session()) return;
    if (parent_id == u16(-1)) return;

    CSE_Abstract* se = xrr_server_entity(item_id);
    if (!se || !smart_cast<CSE_ALifeItem*>(se)) return;

    if (!holder_takes_item_facts(xrr_classify_holder(parent_id))) return;

    state_held_item_removal(item_id, parent_id);
}

void xrr_on_container_item_arrived(u16 container_id, u16 item_id)
{
    if (!host_session()) return;

    for (const auto& c : s_pending_creations)
        if (c.id == item_id) return;

    CSE_Abstract* se = xrr_server_entity(item_id);
    if (!se || !smart_cast<CSE_ALifeItem*>(se)) return;

    broadcast_item_move(item_id, container_id);
}

// Creation drain

// Creation census, per world entry.
static u32 s_create_emitted        = 0;
static u32 s_create_offline_parent = 0;
static u32 s_create_non_holder     = 0;
static u32 s_create_in_snapshot    = 0;
static u32 s_create_gone           = 0;
static u32 s_create_drop_lines     = 0;

static void log_creation_drop(const PendingCreation& c, CSE_Abstract* se, const char* why)
{
    if (!xrr_log_budget(s_create_drop_lines, 40)) return;
    Msg("[xrRazom][diag] item-creation DROP id=%u sec=%s parent=%u (now %d) — %s",
        u32(c.id), se ? se->s_name.c_str() : "<no-cse>", u32(c.parent_id),
        se ? int(se->ID_Parent) : -1, why);
}

static void reset_creation_diag(const char* reason)
{
    if (s_create_emitted || s_create_offline_parent || s_create_non_holder
        || s_create_in_snapshot || s_create_gone)
        Msg("[xrRazom][diag] item-creation census (%s): emitted=%u offline_parent=%u "
            "non_holder_parent=%u carried_by_snapshot=%u gone_before_emit=%u",
            reason, s_create_emitted, s_create_offline_parent, s_create_non_holder,
            s_create_in_snapshot, s_create_gone);
    s_create_emitted = s_create_offline_parent = s_create_non_holder = 0;
    s_create_in_snapshot = s_create_gone = s_create_drop_lines = 0;
}

static bool apply_pending_creation(PendingCreation& c, bool last)
{
    // Not the registry: an item created client-side into a container (unload
    // spill, detached addon) has a server entity but no registry row.
    CSE_Abstract* se = xrr_server_entity(c.id);
    if (!se || !smart_cast<CSE_ALifeItem*>(se) || se->ID_Parent != c.parent_id)
    {
        ++s_create_gone;
        log_creation_drop(c, se, !se ? "no server entity"
                                : !smart_cast<CSE_ALifeItem*>(se) ? "not an item"
                                : "re-parented before the emit");
        return true;
    }

    // "Not online YET" is not "offline".
    const XrrHolder h = xrr_classify_holder(c.parent_id);
    if (!h.live && !last) return false;

    // Offline, only a box CSE is a parent the peer's spawn arm can seat.
    if (!h.live && h.cls != XrrHolderClass::Box)
    {
        ++s_create_offline_parent;
        log_creation_drop(c, se, "parent never came online");
        return true;
    }
    if (!holder_takes_item_facts(h))
    {
        ++s_create_non_holder;
        log_creation_drop(c, se, "parent is not an item holder");
        return true;
    }

    // A pending seed snapshot only dedupes: it enumerates the inventory when it
    // fires, so an item not seated yet is waited for, never skipped.
    if (h.cls == XrrHolderClass::LiveNpc && xrr_npc_snapshot_pending(c.parent_id))
    {
        CObject* obj = Level().Objects.net_Find(c.id);
        CInventoryItem* itm = obj ? smart_cast<CInventoryItem*>(obj) : nullptr;
        if (itm && !itm->IsInvalid() && obj->H_Parent() == h.live)
        {
            ++s_create_in_snapshot;
            pop_world_item_exclude(c.id);   // unpopped, it would swallow a later fact
            return true;
        }
        if (!last) return false;
    }

    ++s_create_emitted;
    // Pop even when the owner is excluded instead: an unpopped entry would swallow
    // a later MOVE or REMOVE for the id.
    const u32 popped = pop_world_item_exclude(c.id);
    const u32 owner  = avatar_owner_conn(c.parent_id);
    broadcast_item_spawn_to(se, c.parent_id, owner ? owner : popped);
    if (owner && owner != popped)
        send_item_spawn_to_owner(se, c.parent_id);
    return true;
}

// Rounds spilled into a box may MERGE into an existing ammo box, which fires no
// engine event; hence COUNT over every ammo item there.
void xrr_on_weapon_magazine_unloaded(CGameObject* wpn)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host() || !mgr->is_session_active() || !wpn) return;

    CObject* parent = wpn->H_Parent();
    if (!parent)
    {
        if (xrr_item_rides_world_channel(xrr_server_entity(static_cast<u16>(wpn->ID()))))
            xrr_broadcast_item_state(static_cast<u16>(wpn->ID()),
                                     INV_F_AMMO_ELAPSED | INV_F_AMMO_TYPE);
        return;
    }
    const u8 kind = static_cast<u8>(xrr_container_kind(parent));
    if (kind == XRR_CONT_NONE) return;
    const u16 cont_id = static_cast<u16>(parent->ID());

    xrr_broadcast_item_state(static_cast<u16>(wpn->ID()),
                             INV_F_AMMO_ELAPSED | INV_F_AMMO_TYPE);

    const CALifeSimulator* alife = ai().get_alife();
    CSE_Abstract* cse = alife ? alife->objects().object(cont_id, true) : nullptr;
    if (!cse) return;
    for (u16 child_id : cse->children)
    {
        CSE_Abstract* c = alife->objects().object(child_id, true);
        if (c && smart_cast<CSE_ALifeItemAmmo*>(c))
            xrr_broadcast_item_state(child_id, INV_F_COUNT);
    }
}

// Eager box loot

// Drained on the tick: spawning children while the box is mid-net_Spawn is unsafe.
static constexpr u32 EAGER_BOX_LOOT_PER_TICK = 6;

static xr_set<u16> s_pending_box_loot;

void xrr_mark_box_pending_loot(u16 box_id)
{
    s_pending_box_loot.insert(box_id);
}

void xrr_tick_pending_box_loot()
{
    if (s_pending_box_loot.empty()) return;
    if (!g_pGameLevel) return;

    u32  done = 0;
    auto it   = s_pending_box_loot.begin();
    while (it != s_pending_box_loot.end() && done < EAGER_BOX_LOOT_PER_TICK)
    {
        xrr_lua_call_bool(ai().script_engine().lua(), "xrr_ensure_box_loot", *it);
        it = s_pending_box_loot.erase(it);
        ++done;
    }
}

void xrr_item_facts_host_tick()
{
    xrr_drain_deferred(s_pending_creations, "ItemSpawn(creation)", apply_pending_creation);

    xrr_drain_deferred(s_pending_rejects, "ItemSpawn(reject)",
        [](PendingReject& r, bool /*last*/)
    {
        const CALifeSimulator* alife = ai().get_alife();
        CSE_Abstract* se = alife ? alife->objects().object(r.id, true) : nullptr;
        if (se && xrr_item_rides_world_channel(se))
            broadcast_item_spawn(se);
        return true;   // one attempt
    });
}

void xrr_item_facts_host_clear(const char* reason)
{
    s_suppress.clear();
    s_consume_window_until = 0;
    s_pending_creations.clear();
    s_pending_rejects.clear();
    s_pending_box_loot.clear();
    s_taken_parented_lines = 0;
    reset_creation_diag(reason);
}
