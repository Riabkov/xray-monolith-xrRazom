#include "stdafx.h"
#include "pch_script.h"
#include "xrr_item_facts_host.h"
#include "xrr_entity_release.h"
#include "xrr_possession.h"
#include "xrr_container_sync.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lifetime.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_id_space.h"
#include "../core/xrr_item_wire.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_send.h"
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
#include "xrr_creation_rows.h"
#include "xrr_world_rows.h"
#include "attachment_owner.h"
#include "ai/stalker/ai_stalker.h"
#include "WeaponMagazinedWGrenade.h"

// The g_pGameLevel test is the level-unload guard: facts for the departing
// level's ids would land on peers after their new-level spawn.
static XrrHost* level_host()
{
    XrrHost* host = xrr_host();
    return host && g_pGameLevel ? host : nullptr;
}

// Suppression ledger

struct WorldItemSuppress
{
    u16  item_id;
    u32  sender_conn;   // 0 only with spawn_only
    u32  expire_tick;
    bool spawn_only;
};

// Deferred-fact queues

// Both creation seams bake the entity's fields only after the mint returns.
struct PendingCreation : XrrDeferred { u16 parent_id; };
// spawn_supplies creates a holder's gear from inside its own spawn, frames before
// the holder's CObject exists.
static constexpr u32 XRR_CREATION_PARENT_WAIT_FRAMES = 120;

// NPC death ejects every item and re-parents the non-weapons onto the corpse
// within the frame, so a reject is re-tested for free-standing a frame later.
struct PendingReject : XrrDeferred {};

struct HostItemFactsLevelState
{
    xr_vector<WorldItemSuppress> suppress;
    // A window, not a per-id mark: quest families remove by id from inside vanilla
    // Lua, so only WHEN the consume happens is known.
    u32 consume_window_until = 0;
    // Ground items peers were sent: their copy outlives the host's offline switch.
    xr_set<u16> announced_ground;
    u32 taken_parented_lines = 0;
};
static XrrPerLevel<HostItemFactsLevelState> s_host_level;

// Objects, not Level: the level ends before the teardown, whose rejects would
// otherwise drain into the next world under ids it may reuse.
struct HostItemFactsObjectsState
{
    xr_vector<PendingCreation> pending_creations;
    xr_vector<PendingReject> pending_rejects;
};
static XrrPerObjects<HostItemFactsObjectsState> s_host_objects;

static constexpr u32 SUPPRESS_TTL_MS = 2000;

static constexpr u32 CONSUME_WINDOW_MS = 2000;

void xrr_suppress_world_item(u16 item_id, u32 sender_conn_or_zero, bool spawn_only)
{
    s_host_level->suppress.push_back({ item_id, sender_conn_or_zero,
                                       Device.dwTimeGlobal + SUPPRESS_TTL_MS, spawn_only });
}

template <class Pred>
static xr_vector<WorldItemSuppress>::iterator find_suppress(u16 item_id, Pred pred)
{
    xr_vector<WorldItemSuppress>& suppress = s_host_level->suppress;
    const u32 now = Device.dwTimeGlobal;
    for (auto it = suppress.begin(); it != suppress.end(); )
    {
        if (now > it->expire_tick) { it = suppress.erase(it); continue; }
        if (it->item_id == item_id && pred(*it)) return it;
        ++it;
    }
    return suppress.end();
}

static bool spawn_announced_elsewhere(u16 item_id)
{
    // Sequenced: find_suppress erases expired entries, which moves end().
    const auto it = find_suppress(item_id, [](const WorldItemSuppress& entry) { return entry.spawn_only; });
    return it != s_host_level->suppress.end();
}

static u32 pop_world_item_exclude(u16 item_id);
static void emit_queued_creation_before_take(XrrHost& host, CSE_Abstract* se);

bool xrr_world_item_route(u16 item_id, u32& exclude_conn)
{
    if (spawn_announced_elsewhere(item_id)) return false;
    exclude_conn = pop_world_item_exclude(item_id);
    return true;
}

static u32 pop_world_item_exclude(u16 item_id)
{
    auto it = find_suppress(item_id, [](const WorldItemSuppress& entry) { return entry.sender_conn != 0; });
    if (it == s_host_level->suppress.end()) return 0;
    const u32 result = it->sender_conn;
    s_host_level->suppress.erase(it);
    return result;
}

void xrr_arm_quest_consume_window()
{
    if (!level_host()) return;
    s_host_level->consume_window_until = Device.dwTimeGlobal + CONSUME_WINDOW_MS;
}

// Only hooks that still know the parent may call this: by broadcast time the
// engine has rejected the item from its holder and the SE reads free-standing.
static u8 removal_cause_for(u16 parent_id)
{
    return (Device.dwTimeGlobal <= s_host_level->consume_window_until && xrr_is_player_dummy(parent_id))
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

// flCanSave is the engine's thrown-vs-lootable test.
static bool is_thrown_grenade_detonating(CSE_Abstract* se)
{
    CSE_ALifeObject* ao = se ? smart_cast<CSE_ALifeObject*>(se) : nullptr;
    if (!ao || ao->m_flags.test(CSE_ALifeObject::flCanSave)) return false;
    CObject* obj = Level().Objects.net_Find(se->ID);
    return smart_cast<CMissile*>(obj) && smart_cast<CExplosive*>(obj);
}

// Holder classification

// Every holder class takes facts: a live NPC's inventory reaches a peer with its rows,
// and every change after that is a fact.
static bool holder_takes_item_facts(const XrrHolder& holder)
{
    return holder.cls != XrrHolderClass::None;
}

// A holder being torn down takes its children with it on every machine; per-child
// REMOVEs would race that cascade.
static bool parent_dying(u16 parent_id)
{
    CObject* pobj = Level().Objects.net_Find(parent_id);
    return xrr_release_in_flight(parent_id) || (pobj && pobj->getDestroy());
}

static u32 avatar_owner_conn(XrrHost& host, u16 parent_id)
{
    if (!xrr_is_player_dummy(parent_id)) return 0;

    const u64 netid = host.net.dummies().peer_netid(parent_id);
    if (!netid) return 0;
    const HSteamNetConnection conn = host.net.get_player_manager()->conn_by_netid(netid);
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

// The object's default is the last mode, the record's 0, so only a live weapon states one:
// a copy of an item never online here keeps the default, as this machine's own does.
static bool weapon_off_default_modes(CObject* obj)
{
    CWeaponMagazined* mag = smart_cast<CWeaponMagazined*>(obj);
    if (!mag) return false;
    if (mag->HasFireModes() && u32(mag->GetFireModeIndex()) + 1 != mag->GetFireModesCount())
        return true;
    const CWeaponMagazinedWGrenade* glw = smart_cast<CWeaponMagazinedWGrenade*>(obj);
    return glw && glw->GetGrenadeLauncherMode();
}

u8 xrr_creation_row_flags(u16 id)
{
    CObject* obj = g_pGameLevel ? Level().Objects.net_Find(id) : nullptr;
    if (!obj) return 0;
    CInventoryItem* itm = smart_cast<CInventoryItem*>(obj);
    if (!itm) return 0;
    const u8 modes = weapon_off_default_modes(obj) ? XRR_ROW_MODES : 0;
    CObject* parent = obj->H_Parent();
    if (!parent)
        return u8(modes | (xrr_item_is_fixed(id) ? XRR_ROW_FIXED : 0));
    const CAttachmentOwner* owner = smart_cast<const CAttachmentOwner*>(parent);
    return u8(modes | ((owner && smart_cast<CAI_Stalker*>(parent) && owner->attached(itm)) ? XRR_ROW_ATTACHED : 0));
}

// Wire writers

void xrr_write_item_spawn(XrrWriter& writer, CSE_Abstract* se, u16 parent_wire)
{
    CSE_ALifeDynamicObject* dyn = smart_cast<CSE_ALifeDynamicObject*>(se);

    writer.w_u16(static_cast<u16>(se->ID));
    xrr_item_snapshot_of_se(se).write(writer);
    writer.w_u16(parent_wire);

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
    pl.write(writer);
}

bool xrr_item_withheld_from_peers(pcstr section, u16 parent)
{
    return xrr_section_is_transient(section)
        || (parent == u16(-1) && !xrr_section_has_cform(section));
}

static void send_item_fact(XrrHost& host, XrrMsgType type, const xr_vector<u8>& buf,
                           u32 exclude_conn, XrrReach reach)
{
    const HSteamNetConnection skip = exclude_conn ? static_cast<HSteamNetConnection>(exclude_conn)
                                                  : k_HSteamNetConnection_Invalid;
    xrr_send_reach(host, reach, type, buf, skip);
}

// parent 0xFFFF = free-standing in the world.
static void broadcast_item_spawn_to(XrrHost& host, CSE_Abstract* se, u16 parent,
                                    u32 exclude_conn, XrrReach reach)
{
    // The REMOVE arm stays unguarded: a peer already carrying one must still drop it.
    if (xrr_item_withheld_from_peers(se->s_name.c_str(), parent)) return;
    // A peer holding the id in an actor throws its copy; the stream brings it to rest here.
    if (parent == u16(-1))
    {
        s_host_level->announced_ground.insert(static_cast<u16>(se->ID));
        if (!xrr_item_is_fixed(static_cast<u16>(se->ID)))
            host.net.phys_broadcast().mark_interesting(static_cast<u16>(se->ID), /*loose_item=*/true);
    }

    XrrWriter writer;
    // 0 is a RELATIVE id ("this machine's actor"); readers reject a raw 0.
    xrr_write_item_spawn(writer, se, parent == 0 ? XRR_PARENT_HOST_ACTOR : parent);

    send_item_fact(host, XrrMsgType::ITEM_SPAWN, writer.buf, exclude_conn, reach);
}

static void broadcast_item_spawn(XrrHost& host, CSE_Abstract* se, XrrReach reach)
{
    broadcast_item_spawn_to(host, se, u16(-1), pop_world_item_exclude(static_cast<u16>(se->ID)), reach);
}

static void send_item_spawn_to_owner(XrrHost& host, CSE_Abstract* se, u16 avatar_id)
{
    if (xrr_item_withheld_from_peers(se->s_name.c_str(), avatar_id)) return;
    const u64 netid = host.net.dummies().peer_netid(avatar_id);
    if (!netid) return;

    XrrWriter writer;
    xrr_write_item_spawn(writer, se, XRR_PARENT_OWN_ACTOR);
    xrr_send_to(host, netid, XrrMsgType::ITEM_SPAWN, writer.buf);
}

void xrr_send_unrowed_children_to(u64 netid, u16 holder_id)
{
    XrrHost* host = level_host();
    const CALifeSimulator* alife = ai().get_alife();
    CSE_Abstract* holder = xrr_server_entity(holder_id);
    if (!host || !alife || !holder) return;

    for (const ALife::_OBJECT_ID child_id : holder->children)
    {
        // write_creature_children's rule, inverted: a registered saved child rode the rows.
        const CSE_ALifeDynamicObject* rec = alife->objects().object(child_id, true);
        if (rec && rec->can_save()) continue;
        CSE_Abstract* se = xrr_server_entity(child_id);
        if (!se || !smart_cast<CSE_ALifeItem*>(se)) continue;
        if (xrr_item_withheld_from_peers(se->s_name.c_str(), holder_id)) continue;

        XrrWriter writer;
        xrr_write_item_spawn(writer, se, holder_id);
        xrr_send_to(*host, netid, XrrMsgType::ITEM_SPAWN, writer.buf);
    }
}

// The CSE's pose; only the world arm (0xFFFF) of a MOVE consumes it.
static XrrItemPlacement item_placement(u16 item_id)
{
    XrrItemPlacement pl;
    // Not the registry alone: an unsaved item would ride with a zero pose and level.
    if (CSE_Abstract* se = xrr_server_entity(item_id))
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
    return pl;
}

static xr_vector<u8> item_move_payload(u16 item_id, u16 dest, const XrrItemPlacement& pl)
{
    XrrWriter writer;
    writer.w_u16(item_id);
    writer.w_u16(dest);
    pl.write(writer);
    return writer.buf;
}

static void broadcast_item_move(XrrHost& host, u16 item_id, u16 new_parent)
{
    const u32 exclude = pop_world_item_exclude(item_id);
    const XrrItemPlacement pl = item_placement(item_id);
    auto build = [&](u16 dest) { return item_move_payload(item_id, dest, pl); };

    // A peer has no mirror of its own avatar, so its copy says XRR_ITEM_DEST_SELF.
    const u32 owner_conn = avatar_owner_conn(host, new_parent);
    if (owner_conn)
    {
        const xr_vector<u8> self_buf  = build(XRR_ITEM_DEST_SELF);
        const xr_vector<u8> other_buf = build(new_parent);
        const HSteamNetConnection skip = exclude ? static_cast<HSteamNetConnection>(exclude)
                                                 : k_HSteamNetConnection_Invalid;
        // A copy: ready_conns hands out a scratch buffer no send may outlive.
        const xr_vector<HSteamNetConnection> conns = host.net.ready_conns(skip, XrrReach::World);
        for (HSteamNetConnection conn : conns)
            xrr_send_world_to_conn(host, conn, XrrMsgType::ITEM_MOVE,
                static_cast<u32>(conn) == owner_conn ? self_buf : other_buf);
        return;
    }

    const xr_vector<u8> buf = build(new_parent == 0 ? XRR_PARENT_HOST_ACTOR : new_parent);
    send_item_fact(host, XrrMsgType::ITEM_MOVE, buf, exclude, XrrReach::World);
}

static void broadcast_item_remove(XrrHost& host, u16 item_id, u8 reason)
{
    const u32 exclude = pop_world_item_exclude(item_id);

    XrrWriter writer;
    writer.w_u16(item_id);
    writer.w_u8(reason);

    send_item_fact(host, XrrMsgType::ITEM_REMOVE, writer.buf, exclude, XrrReach::World);
}

void xrr_forget_sender_item_row(u32 sender_conn, u16 item_id)
{
    XrrHost* host = xrr_host();
    if (!host || !sender_conn) return;
    XrrPlayerManager* players = host->net.get_player_manager();
    const u64 netid = players->netid_by_conn(static_cast<HSteamNetConnection>(sender_conn));
    if (netid)
        host->net.peer_db().on_item_remove(players->peer_nickname(netid).c_str(), item_id);
}

// The sender's own gear with no entity yet: its avatar is not materialised in this world,
// and the record's mark holds the id.
static bool sender_gear_unmaterialised(XrrHost& host, HSteamNetConnection conn, u16 item_id, pcstr section)
{
    XrrPlayerManager* players = host.net.get_player_manager();
    const u64 netid = players->netid_by_conn(conn);
    const PeerPlayerData* pd = netid ? host.net.peer_db().find(players->peer_nickname(netid).c_str()) : nullptr;
    if (!pd || !pd->reserved.count(item_id)) return false;
    const auto row = pd->inventory.find(item_id);
    return row != pd->inventory.end() && section && xr_strcmp(row->second.section.c_str(), section) == 0;
}

// A MOVE names no section, so only a same-section copy is moved; any other copy at
// the id is the sender's phantom.
bool xrr_restate_item_to_sender(u16 item_id, pcstr wire_section, u32 sender_conn, pcstr seam)
{
    XrrHost* host = level_host();
    if (!host || !sender_conn)
    {
        Msg("![xrRazom][possess] %s: id %u not restated — no level or sender", seam, item_id);
        return false;
    }
    const HSteamNetConnection conn = static_cast<HSteamNetConnection>(sender_conn);

    CSE_Abstract* se = xrr_server_entity(item_id);
    if (se && wire_section && xr_strcmp(se->s_name.c_str(), wire_section) == 0)
    {
        const u16 parent = se->ID_Parent;
        const u16 dest = parent == 0 ? XRR_PARENT_HOST_ACTOR
                       : (parent != u16(-1) && avatar_owner_conn(*host, parent) == sender_conn) ? XRR_ITEM_DEST_SELF
                       : parent;
        xrr_send_to_conn(conn, XrrMsgType::ITEM_MOVE,
                         item_move_payload(item_id, dest, item_placement(item_id)));
        // A copy the sender's actor drops for this is thrown; the stream brings it to rest here.
        if (parent == u16(-1))
            host->net.phys_broadcast().mark_interesting(item_id, /*loose_item=*/true);
        Msg("![xrRazom][possess] %s: id %u (%s) is at parent %d on the host — restated to the sender",
            seam, item_id, wire_section, int(parent));
        return dest == XRR_ITEM_DEST_SELF;
    }
    if (!se && sender_gear_unmaterialised(*host, conn, item_id, wire_section))
    {
        xrr_send_to_conn(conn, XrrMsgType::ITEM_MOVE,
                         item_move_payload(item_id, XRR_ITEM_DEST_SELF, XrrItemPlacement()));
        Msg("![xrRazom][possess] %s: id %u (%s) is the sender's gear, not materialised yet — stays the sender's",
            seam, item_id, wire_section);
        return true;
    }

    XrrWriter writer;
    writer.w_u16(item_id);
    writer.w_u8(XRR_ITEM_REMOVE_RETIRE);
    xrr_send_to_conn(conn, XrrMsgType::ITEM_REMOVE, writer.buf);
    Msg("![xrRazom][possess] %s: id %u (%s) is %s on the host — the sender's copy retired",
        seam, item_id, wire_section ? wire_section : "?",
        se ? se->s_name.c_str() : "absent");
    return false;
}

void xrr_answer_drop_to_sender(u16 item_id, u32 sender_conn)
{
    if (!level_host() || !sender_conn)
    {
        Msg("![xrRazom][possess] drop: id %u grounded with no level or sender — unanswered", item_id);
        return;
    }
    xrr_send_to_conn(static_cast<HSteamNetConnection>(sender_conn), XrrMsgType::ITEM_MOVE,
                     item_move_payload(item_id, u16(-1), item_placement(item_id)));
    Msg("[xrRazom][possess] drop: id %u grounded — answered to the sender", item_id);
}

void xrr_put_back_item_to_sender(const XrrItemSnapshot& snap, u32 sender_conn, pcstr seam)
{
    XrrHost* host = level_host();
    CSE_Abstract* se = xrr_server_entity(snap.item_id);
    const bool in_sender = host && sender_conn && se && se->ID_Parent != u16(-1)
        && xr_strcmp(se->s_name.c_str(), snap.section.c_str()) == 0
        && avatar_owner_conn(*host, se->ID_Parent) == sender_conn
        && !xrr_item_withheld_from_peers(snap.section.c_str(), se->ID_Parent);
    if (!in_sender)
    {
        if (!xrr_restate_item_to_sender(snap.item_id, snap.section.c_str(), sender_conn, seam))
            xrr_forget_sender_item_row(sender_conn, snap.item_id);
        return;
    }

    // A spawn, not a move: the sender's copy may have gone down with its copy of the
    // target. The sender's own snapshot, since the host's capture lacks its m_data.
    XrrWriter writer;
    writer.w_u16(snap.item_id);
    snap.write(writer);
    writer.w_u16(XRR_PARENT_OWN_ACTOR);
    XrrItemPlacement().write(writer);
    xrr_send_to_conn(static_cast<HSteamNetConnection>(sender_conn), XrrMsgType::ITEM_SPAWN, writer.buf);
    Msg("![xrRazom][possess] %s: id %u (%s) is still in the sender's avatar on the host — "
        "put back to the sender", seam, snap.item_id, snap.section.c_str());
}

// ITEM_STATE

static bool creation_queued(u16 item_id)
{
    if (xrr_creation_rows_pending(item_id)) return true;
    for (const auto& creation : s_host_objects->pending_creations)
        if (creation.id == item_id) return true;
    return false;
}

// A ground item the rows don't carry reaches peers as a ground ITEM_SPAWN, which
// needs its client object; until one has gone out, the next carries these fields.
static bool unannounced_ground_item(CSE_Abstract* se)
{
    if (se->ID_Parent != u16(-1)) return false;
    CSE_ALifeDynamicObject* dyn = smart_cast<CSE_ALifeDynamicObject*>(se);
    if (dyn && xrr_rows_carry_root(dyn)) return false;
    if (s_host_level->announced_ground.count(static_cast<u16>(se->ID))) return false;
    CObject* obj = Level().Objects.net_Find(se->ID);
    return !obj || obj->getDestroy();
}

static CSE_Abstract* item_state_target(u16 item_id, u16& field_mask)
{
    if (!g_pGameLevel) return nullptr;

    // SLOT / PLACE belong to the equip channel.
    field_mask &= ~u16(INV_F_SLOT | INV_F_PLACE);
    if (!field_mask) return nullptr;

    // Peers do not hold the entity yet, and the fact that will announce it carries
    // these fields.
    if (creation_queued(item_id)) return nullptr;

    CSE_Abstract* se = xrr_server_entity(item_id);
    if (!se || !smart_cast<CSE_ALifeItem*>(se)) return nullptr;
    if (unannounced_ground_item(se)) return nullptr;

    if (xrr_item_withheld_from_peers(se->s_name.c_str(), se->ID_Parent)) return nullptr;
    return se;
}

// Items under a root the rows skip reach a peer only with its join bulk, which
// already carries their live values: a world-only peer has nothing to apply this to.
static XrrReach item_state_reach(u16 item_id)
{
    CSE_Abstract* root = xrr_server_entity(item_id);
    while (root && root->ID_Parent != u16(-1))
        root = xrr_server_entity(root->ID_Parent);
    if (!root) return XrrReach::Ready;
    CSE_ALifeDynamicObject* dyn = smart_cast<CSE_ALifeDynamicObject*>(root);
    return dyn && xrr_world_rows_skips_root(dyn) ? XrrReach::Ready : XrrReach::World;
}

static void send_item_state(XrrHost& host, u16 item_id, u16 field_mask,
                            const XrrItemSnapshot& src, u32 exclude_conn)
{
    XrrWriter writer;
    writer.w_u16(item_id);
    writer.w_u16(field_mask);
    xrr_write_inv_fields(writer, field_mask, src);

    send_item_fact(host, XrrMsgType::ITEM_STATE, writer.buf, exclude_conn, item_state_reach(item_id));
}

static void host_broadcast_item_state(XrrHost& host, u16 item_id, u16 field_mask,
                                      u32 exclude_conn)
{
    CSE_Abstract* se = item_state_target(item_id, field_mask);
    if (!se) return;
    send_item_state(host, item_id, field_mask,
                    xrr_item_snapshot_of_se(se, (field_mask & INV_F_SE_DATA) != 0),
                    exclude_conn);
}

void xrr_broadcast_item_state(u16 item_id, u16 field_mask, u32 exclude_conn)
{
    XrrHost* host = xrr_host();
    if (!host) return;
    host_broadcast_item_state(*host, item_id, field_mask, exclude_conn);
}

void xrr_test_state_cmd(pcstr args)
{
    static const struct { pcstr name; u16 bit; } fields[] = {
        { "condition", INV_F_CONDITION }, { "count", INV_F_COUNT }, { "ammo", INV_F_AMMO_ELAPSED },
        { "ammo_type", INV_F_AMMO_TYPE }, { "addons", INV_F_ADDON_STATE }, { "uses", INV_F_REMAINING_USES },
        { "upgrades", INV_F_UPGRADES }, { "gl", INV_F_GL_GRENADES }, { "instance", INV_F_INSTANCE },
    };
    string512 text = "";
    if (args) xr_strcpy(text, args);
    char* token = strtok(text, " ");
    CSE_Abstract* se = token ? xrr_server_entity(u16(atoi(token))) : nullptr;
    if (!xrr_host() || !se || !se->cast_inventory_item())
    {
        Msg("![xrRazom][test] xrr_test_state <item id> [field ...] [set_ammo=N] [set_gl=N] [set_gl_type=N] "
            "[set_addons=N]: needs a hosted session and an item");
        return;
    }
    const u16 id = u16(se->ID);
    CObject* obj = Level().Objects.net_Find(id);
    CInventoryItem* itm = (obj && !obj->getDestroy()) ? smart_cast<CInventoryItem*>(obj) : nullptr;
    XrrItemSnapshot snap = xrr_item_snapshot_of_se(se, /*with_se_data=*/false);
    u16 mask = 0;
    snap.stated_mask = 0;
    int gl_count = snap.gl_grenades & 0x3F, gl_type = snap.gl_grenades >> 6, value = 0;
    while ((token = strtok(nullptr, " ")) != nullptr)
    {
        if (sscanf(token, "set_ammo=%d", &value) == 1)
        { snap.ammo_elapsed = u16(value); snap.stated_mask |= INV_F_AMMO_ELAPSED; }
        else if (sscanf(token, "set_gl=%d", &value) == 1)      { gl_count = value; snap.stated_mask |= INV_F_GL_GRENADES; }
        else if (sscanf(token, "set_gl_type=%d", &value) == 1) { gl_type = value; snap.stated_mask |= INV_F_GL_GRENADES; }
        else if (sscanf(token, "set_addons=%d", &value) == 1)
        { snap.addon_state = u8(value); snap.stated_mask |= INV_F_ADDON_STATE; }
        else
            for (const auto& field : fields)
                if (!xr_strcmp(token, field.name)) mask |= field.bit;
    }
    if (!mask)
        for (const auto& field : fields) mask |= field.bit;
    // The real record write and live apply, so a test exercises the encode.
    const bool set = snap.stated_mask != 0;
    if (set)
    {
        snap.gl_grenades = gl_type >= 0 && gl_type < 4 ? u8((gl_type << 6) | (gl_count & 0x3F)) : u8(0);
        xrr_apply_item_refresh(se, itm, snap);
    }
    Msg("[xrRazom][test] state id=%u sec=%s mask=0x%04X%s%s", u32(id), se->s_name.c_str(), u32(mask),
        itm ? " live" : " record", set ? " (set)" : "");
    xrr_broadcast_item_state(id, mask);
}

void xrr_forward_item_state(u16 item_id, u16 field_mask, const XrrItemSnapshot& src,
                            u32 exclude_conn)
{
    XrrHost* host = xrr_host();
    if (!host || !item_state_target(item_id, field_mask)) return;
    send_item_state(*host, item_id, field_mask, src, exclude_conn);
}

void xrr_on_item_shell_frozen(CPhysicsShell* shell, bool /*frozen*/)
{
    XrrHost* host = level_host();
    if (!host || !shell || !shell->get_ElementsNumber()) return;

    IPhysicsShellHolder* holder = shell->get_ElementByStoreOrder(0)->PhysicsRefObject();
    if (!holder) return;
    const u16 id = holder->ObjectID();

    CSE_Abstract* se = xrr_server_entity(id);
    if (!se || se->ID_Parent != u16(-1) || !xrr_item_rides_world_channel(se)) return;
    host_broadcast_item_state(*host, id, INV_F_FIXED, 0);
}

// Held-item removal

// Callers have already classified the parent.
static void state_held_item_removal(XrrHost& host, u16 item_id, u16 parent_id)
{
    if (parent_dying(parent_id)) return;

    // Peers never heard of a still-queued creation: drop it and send no remove.
    xr_vector<PendingCreation>& creations = s_host_objects->pending_creations;
    for (auto it = creations.begin(); it != creations.end(); ++it)
        if (it->id == item_id) { creations.erase(it); return; }

    // Dropped here, not on the peer's echo: a DROP already in flight from that peer
    // re-creates an id its record still lists.
    xrr_forget_avatar_item_by_avatar(parent_id, item_id);
    broadcast_item_remove(host, item_id, removal_cause_for(parent_id));
}

// Host-side seams

void xrr_on_world_item_reject(u16 item_id, u16 parent_id)
{
    if (!level_host()) return;

    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    // An unsaved item (bolt class) has no registry row; peers know it from its creation
    // fact, which only a holder parent gets. A thrown fake missile leaves a missile, no holder.
    CSE_Abstract* se = alife->objects().object(item_id, true);
    if (!se && holder_takes_item_facts(xrr_classify_holder(parent_id)))
        se = xrr_server_entity(item_id);
    if (!xrr_item_rides_world_channel(se)) return;

    // Offline limbo on its way to release; the offline hook already stated the removal.
    const CSE_ALifeObject* ao = smart_cast<CSE_ALifeObject*>(se);
    if (ao && !ao->m_bOnline
        && xrr_classify_holder(parent_id).cls == XrrHolderClass::Player)
        return;

    s_host_objects->pending_rejects.push_back({ { item_id, Device.dwFrame, Device.dwFrame + 1 } });
}

// Only for what the rows don't carry (an unsaved ground item): peers hold the rest.
void xrr_on_world_item_online(u16 item_id)
{
    XrrHost* host = level_host();
    if (!host) return;
    if (spawn_announced_elsewhere(item_id))
    {
        s_host_level->announced_ground.insert(item_id);
        return;
    }

    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    CSE_ALifeDynamicObject* se = alife->objects().object(item_id, true);
    if (!xrr_item_rides_world_channel(se) || xrr_rows_carry_root(se)) return;

    broadcast_item_spawn(*host, se, XrrReach::World);
}

void xrr_on_world_item_taken(u16 item_id, u16 new_parent)
{
    XrrHost* host = level_host();
    if (!host) return;

    // A surviving settled entry would stop a re-drop near the old spot from being re-tracked.
    host->net.phys_broadcast().on_object_destroyed(item_id);

    // Not the registry: the non-alife NPC bolt is a lootable item with no registry row.
    CSE_Abstract* se = xrr_server_entity(item_id);
    if (!se || !smart_cast<CSE_ALifeItem*>(se)) return;

    if (se->ID_Parent != u16(-1))
    {
        if (xrr_log_budget(s_host_level->taken_parented_lines))
            Msg("![xrRazom] ItemTaken %u -> %u: reads parented to %u here, no reject ran "
                "first — fact dropped, this is a divergence",
                item_id, new_parent, u32(se->ID_Parent));
        return;
    }

    emit_queued_creation_before_take(*host, se);
    broadcast_item_move(*host, item_id, new_parent);
}

void xrr_on_world_item_offline(u16 item_id)
{
    XrrHost* host = level_host();
    if (!host) return;

    host->net.phys_broadcast().on_object_destroyed(item_id);

    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    CSE_Abstract* se = alife->objects().object(item_id, true);

    // The last hook that sees a script-offlined held item still held: the reject
    // and release that follow see it free-standing.
    if (se && se->ID_Parent != u16(-1) && smart_cast<CSE_ALifeItem*>(se)
        && xrr_classify_holder(se->ID_Parent).cls == XrrHolderClass::Player)
        state_held_item_removal(*host, item_id, se->ID_Parent);
}

void xrr_on_world_item_destroy(u16 item_id, u16 parent_at_destroy)
{
    XrrHost* host = level_host();
    if (!host) return;

    host->net.phys_broadcast().on_object_destroyed(item_id);
    s_host_level->announced_ground.erase(item_id);

    if (!ai().get_alife()) return;

    if (parent_at_destroy == u16(-1))
    {
        // Not the registry: a thrown bolt or a dropped unsaved item has no row, and its
        // destroy is the only thing that ends the peers' copy.
        CSE_Abstract* ground = xrr_server_entity(item_id);
        if (xrr_item_rides_world_channel(ground) && !is_thrown_grenade_detonating(ground))
            broadcast_item_remove(*host, item_id, XRR_ITEM_REMOVE_DESTROY);   // a fuse runs everywhere
        return;
    }

    // Not the registry either: an NPC's bolt is held with no row, and the reject queued
    // ahead of this destroy drains after the entity is gone.
    CSE_Abstract* se = xrr_server_entity(item_id);
    if (se && smart_cast<CSE_ALifeItem*>(se)
             && holder_takes_item_facts(xrr_classify_holder(parent_at_destroy)))
        state_held_item_removal(*host, item_id, parent_at_destroy);
}

// Creation rows carry every registered, saved item outside a player; this fact is left
// with player inventories (actor-relative parents), items the registry never holds (the
// NPC bolt, an item spawned into a monster) and registered unsaved ones (a scripted bolt).
void xrr_on_item_created_in_parent(u16 item_id, u16 parent_id)
{
    if (!level_host()) return;
    if (parent_id == u16(-1)) return;

    const CALifeSimulator* alife = ai().get_alife();
    const CSE_ALifeDynamicObject* rec = alife ? alife->objects().object(item_id, true) : nullptr;
    if (rec && rec->can_save() && xrr_classify_holder(parent_id).cls != XrrHolderClass::Player)
        return;

    s_host_objects->pending_creations.push_back({ { item_id, Device.dwFrame,
                                                  Device.dwFrame + XRR_CREATION_PARENT_WAIT_FRAMES },
                                                parent_id });
}

u32 xrr_creations_pending_for_parent(u16 parent_id)
{
    u32 count = xrr_creation_rows_pending_in(parent_id);
    for (const auto& creation : s_host_objects->pending_creations)
        if (creation.parent_id == parent_id && creation.queued == Device.dwFrame) ++count;
    return count;
}

bool xrr_has_pending_creations(u16 parent_id)
{
    if (xrr_creation_rows_pending_in(parent_id)) return true;
    for (const auto& creation : s_host_objects->pending_creations)
        if (creation.parent_id == parent_id) return true;
    return false;
}

void xrr_on_host_alife_item_release(u16 item_id, u16 parent_id)
{
    XrrHost* host = level_host();
    if (!host) return;
    // An offline release never reaches xrr_on_world_item_destroy.
    s_host_level->announced_ground.erase(item_id);
    if (parent_id == u16(-1)) return;

    CSE_Abstract* se = xrr_server_entity(item_id);
    if (!se || !smart_cast<CSE_ALifeItem*>(se)) return;

    if (!holder_takes_item_facts(xrr_classify_holder(parent_id))) return;

    state_held_item_removal(*host, item_id, parent_id);
}

void xrr_on_container_item_arrived(u16 container_id, u16 item_id)
{
    XrrHost* host = level_host();
    if (!host) return;

    // A row still queued is written under the new parent.
    if (creation_queued(item_id)) return;

    CSE_Abstract* se = xrr_server_entity(item_id);
    if (!se || !smart_cast<CSE_ALifeItem*>(se)) return;

    broadcast_item_move(*host, item_id, container_id);
}

// Creation drain

// Creation census, per world entry.
static u32 s_create_emitted        = 0;
static u32 s_create_offline_parent = 0;
static u32 s_create_non_holder     = 0;
static u32 s_create_gone           = 0;
static u32 s_create_drop_lines     = 0;

static void log_creation_drop(const PendingCreation& creation, CSE_Abstract* se, const char* why)
{
    if (!xrr_log_budget(s_create_drop_lines, 40)) return;
    Msg("[xrRazom][diag] item-creation DROP id=%u sec=%s parent=%u (now %d) — %s",
        u32(creation.id), se ? se->s_name.c_str() : "<no-cse>", u32(creation.parent_id),
        se ? int(se->ID_Parent) : -1, why);
}

static void reset_creation_diag(const char* reason)
{
    if (s_create_emitted || s_create_offline_parent || s_create_non_holder || s_create_gone)
        Msg("[xrRazom][diag] item-creation census (%s): emitted=%u offline_parent=%u "
            "non_holder_parent=%u gone_before_emit=%u",
            reason, s_create_emitted, s_create_offline_parent, s_create_non_holder, s_create_gone);
    s_create_emitted = s_create_offline_parent = s_create_non_holder = 0;
    s_create_gone = s_create_drop_lines = 0;
}

static void emit_creation(XrrHost* host, CSE_Abstract* se, u16 parent_id)
{
    ++s_create_emitted;
    // Pop even when the owner is excluded instead: an unpopped entry would swallow
    // a later MOVE or REMOVE for the id.
    const u32 popped = pop_world_item_exclude(static_cast<u16>(se->ID));
    if (!host) return;
    const u32 owner  = avatar_owner_conn(*host, parent_id);
    broadcast_item_spawn_to(*host, se, parent_id, owner ? owner : popped, XrrReach::World);
    if (owner && owner != popped)
        send_item_spawn_to_owner(*host, se, parent_id);
}

static bool apply_pending_creation(XrrHost* host, PendingCreation& creation, bool last)
{
    // Not the registry: an item created client-side into a container (unload
    // spill, detached addon) has a server entity but no registry row.
    CSE_Abstract* se = xrr_server_entity(creation.id);
    if (!se || !smart_cast<CSE_ALifeItem*>(se) || se->ID_Parent != creation.parent_id)
    {
        ++s_create_gone;
        log_creation_drop(creation, se, !se ? "no server entity"
                                : !smart_cast<CSE_ALifeItem*>(se) ? "not an item"
                                : "re-parented before the emit");
        return true;
    }

    // Player holders and the unregistered class's spawning holders are live by now.
    const XrrHolder holder = xrr_classify_holder(creation.parent_id);
    if (!holder.live && !last) return false;
    if (!holder.live && xrr_client_spawn_queued(creation.parent_id))
    {
        creation.deadline = Device.dwFrame + XRR_CREATION_PARENT_WAIT_FRAMES;
        return false;
    }
    if (!holder.live)
    {
        ++s_create_offline_parent;
        log_creation_drop(creation, se, holder.se && holder.se->m_bOnline ? "parent online, but no live client object"
                                                         : "parent never came online");
        return true;
    }
    if (!holder_takes_item_facts(holder))
    {
        ++s_create_non_holder;
        log_creation_drop(creation, se, "parent is not an item holder");
        return true;
    }

    emit_creation(host, se, creation.parent_id);
    return true;
}

// Peers must hold the id before the take's MOVE, so a creation still queued goes out
// first, under the parent it was made in.
static void emit_queued_creation_before_take(XrrHost& host, CSE_Abstract* se)
{
    xr_vector<PendingCreation>& creations = s_host_objects->pending_creations;
    for (auto it = creations.begin(); it != creations.end(); ++it)
    {
        if (it->id != se->ID) continue;
        const XrrHolder holder = xrr_classify_holder(it->parent_id);
        if (!holder.live || !holder_takes_item_facts(holder)) return;
        const u16 parent_id = it->parent_id;
        creations.erase(it);
        emit_creation(&host, se, parent_id);
        return;
    }
}

// Rounds spilled into a box may MERGE into an existing ammo box, which fires no
// engine event; hence COUNT over every ammo item there.
void xrr_on_weapon_magazine_unloaded(CGameObject* wpn)
{
    XrrHost* host = xrr_host();
    if (!host || !wpn) return;

    CObject* parent = wpn->H_Parent();
    if (!parent)
    {
        if (xrr_item_rides_world_channel(xrr_server_entity(static_cast<u16>(wpn->ID()))))
            host_broadcast_item_state(*host, static_cast<u16>(wpn->ID()),
                                      INV_F_AMMO_ELAPSED | INV_F_AMMO_TYPE, 0);
        return;
    }
    const u8 kind = static_cast<u8>(xrr_container_kind(parent));
    if (kind == XRR_CONT_NONE) return;
    const u16 cont_id = static_cast<u16>(parent->ID());

    host_broadcast_item_state(*host, static_cast<u16>(wpn->ID()),
                              INV_F_AMMO_ELAPSED | INV_F_AMMO_TYPE, 0);

    const CALifeSimulator* alife = ai().get_alife();
    CSE_Abstract* cse = alife ? alife->objects().object(cont_id, true) : nullptr;
    if (!cse) return;
    for (u16 child_id : cse->children)
    {
        CSE_Abstract* child = alife->objects().object(child_id, true);
        if (child && smart_cast<CSE_ALifeItemAmmo*>(child))
            host_broadcast_item_state(*host, child_id, INV_F_COUNT, 0);
    }
}

void xrr_item_facts_host_tick(XrrHost& host_ref)
{
    // Without a level the queues still drain and pop the ledger; only the sends go.
    XrrHost* host = g_pGameLevel ? &host_ref : nullptr;

    xrr_drain_deferred(s_host_objects->pending_creations, "ItemSpawn(creation)",
        [host](PendingCreation& creation, bool last) { return apply_pending_creation(host, creation, last); });

    xrr_drain_deferred(s_host_objects->pending_rejects, "ItemSpawn(reject)",
        [host](PendingReject& reject, bool /*last*/)
    {
        // Not the registry: the enqueue admitted unsaved items too.
        CSE_Abstract* se = xrr_server_entity(reject.id);
        // World: the rows drop creature subtrees, so an item leaving one is new to a joiner.
        if (se && xrr_item_rides_world_channel(se))
        {
            const u32 exclude = pop_world_item_exclude(static_cast<u16>(se->ID));
            if (host)
                broadcast_item_spawn_to(*host, se, u16(-1), exclude, XrrReach::World);
        }
        return true;   // one attempt
    });
}

void xrr_item_facts_host_end_level(const char* reason)
{
    reset_creation_diag(reason);
}
