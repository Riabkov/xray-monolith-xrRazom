#include "stdafx.h"
#include "pch_script.h"
#include "xrr_entity_release.h"
#include "xrr_world_seed.h"
#include "xrr_world_rows.h"
#include "../core/xrr_engine_bridge.h"
#include "../net/xrr_net_manager.h"
#include "../mirror/xrr_mirror_registry.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "Level.h"
#include "../../xrEngine/xr_object_list.h"
#include "xrServer.h"
#include "xrMessages.h"
#include "GameObject.h"
#include "InventoryOwner.h"
#include "Inventory.h"
#include "Inventory_item.h"
#include "attachable_item.h"

CSE_Abstract* xrr_server_entity(u16 id)
{
    if (ai().get_alife())
        if (CSE_Abstract* se = ai().alife().objects().object(id, true))
            return se;
    if (g_pGameLevel && Level().Server)
        return Level().Server->ID_to_entity(id);
    return nullptr;
}

// Two frame buckets rather than a timestamped map, so a bulk release pass
// cannot grow the storage.
namespace
{
    u32          s_rel_frame = 0;
    xr_set<u16>  s_rel_now;    // ids xrRazom released on s_rel_frame
    xr_set<u16>  s_rel_prev;   // ... on the frame before that

    void rel_roll()
    {
        const u32 frame = Device.dwFrame;
        if (s_rel_frame == frame) return;
        if (s_rel_frame + 1 == frame)
        {
            s_rel_prev.swap(s_rel_now);
            s_rel_now.clear();
        }
        else
        {
            s_rel_prev.clear();           // a gap: nothing is in flight any more
            s_rel_now.clear();
        }
        s_rel_frame = frame;
    }
}

bool xrr_release_in_flight(u16 id)
{
    rel_roll();
    return s_rel_now.count(id) != 0 || s_rel_prev.count(id) != 0;
}

// An object leaves map_NETID only in the destroy pass that deletes it, so live,
// flagged and queued are one test. A spawn antifreeze still holds would land after
// ours from its stale packet.
bool xrr_client_slots_clear(u16 id)
{
    if (!g_pGameLevel) return true;
    const CObjectList& objs = Level().Objects;
    if (objs.net_Find(id) || Level().PostponedSpawn(id)) return false;
    if (const CALifeSimulator* alife = ai().get_alife())
        if (const CSE_ALifeDynamicObject* se = alife->objects().object(id, true))
            for (const ALife::_OBJECT_ID child : se->children)
                if (objs.net_Find(child)) return false;
    return true;
}

bool xrr_peer_online_waits(u16 id)
{
    if (!xrr_is_peer_session()) return false;

    constexpr u32 ESCAPE_MS = 5000;
    static xr_unordered_map<u16, u32> s_wait_since;
    if (xrr_client_slots_clear(id))
    {
        s_wait_since.erase(id);
        return false;
    }
    const u32 now = Device.dwTimeGlobal;
    const auto it = s_wait_since.find(id);
    // A stale entry from an id no longer visited must not let a recycled id escape.
    if (it == s_wait_since.end() || now - it->second > 2 * ESCAPE_MS)
    {
        s_wait_since[id] = now;
        return true;
    }
    if (now - it->second < ESCAPE_MS) return true;
    Msg("![xrRazom] online gate escape: id=%u still holds a client slot after %u ms",
        u32(id), now - it->second);
    s_wait_since.erase(it);
    return false;
}

bool xrr_peer_blocks_online(u16 id)
{
    XrrPeer* peer = xrr_peer();
    if (!peer)
        return false;
    // Corpses too: the host never re-onlines what it still has online, so a
    // corpse the peer offlined by distance has no other way back.
    if (xrr_host_creature_at(id))
        return false;
    if (peer->net.dummies().is_dummy(id))
        return false;
    return true;
}

// The server half first: a hash probe, where a-life is a tree lookup. An offline
// switch leaves xrServer but keeps the a-life record, so that is no loss.
bool xrr_server_entity_lost(const CObject* obj)
{
    if (!g_pGameLevel || !xrr_session_active()) return false;
    const u16 id = obj->ID();
    const CSE_Abstract* se = Level().Server ? Level().Server->ID_to_entity(id) : nullptr;
    if (!se && ai().get_alife())
        se = ai().alife().objects().object(id, true);
    if (!se) return Level().Server || ai().get_alife();
    return se->s_name != obj->cNameSect();
}

CObject* xrr_live_object(u16 id)
{
    if (!g_pGameLevel) return nullptr;
    CObject* obj = Level().Objects.net_Find(id);
    if (!obj || obj->getDestroy() || xrr_server_entity_lost(obj)) return nullptr;
    return obj;
}

// Peer-side release/destroy ownership gate
// A mod sweep names ids by the hundred: log the first few per frame, count the rest.
namespace
{
    constexpr u32 BLK_NAMED = 3;

    u32 s_blk_frame = 0;
    u32 s_blk_count = 0;

    void blk_roll()
    {
        const u32 frame = Device.dwFrame;
        if (s_blk_frame == frame) return;
        if (s_blk_count > BLK_NAMED)
            Msg("![xrRazom][release] ... %u further blocks that frame", s_blk_count - BLK_NAMED);
        s_blk_frame = frame;
        s_blk_count = 0;
    }

    bool host_owns(CSE_Abstract* se)
    {
        if (!se)                      return false;
        if (se->ID_Parent == 0)       return false;  // the peer's own inventory
        if (se->ID_Parent != u16(-1)) return true;   // inside something that is not the peer's actor

        // Parentless: the host's only if a channel voiced it here. Host-dropped
        // ground items are deliberately not covered.
        return xrr_is_static_world_seed_se(se)      // runtime-minted parentless world objects (not all.spawn)
            || xrr_world_rows_peer_owns(u16(se->ID))
            || xrr_is_host_creature_se(se)
            || xrr_is_host_squad_se(se)
            || xrr_is_player_dummy(u16(se->ID));
    }
}

bool xrr_is_host_owned_entity(u16 id)
{
    if (!xrr_is_peer_session()) return false;
    return host_owns(xrr_server_entity(id));
}

// Refused, not left for the next state push to undo: the aggregation writing it
// also releases the boxes it merged, which are refused. A leaf gate only: a caller
// pairing the write with a create (utils_item.transfer_amount) still gains rounds.
bool xrr_script_ammo_write_refused(u16 id)
{
    if (!xrr_is_host_owned_entity(id)) return false;
    static u32 s_last_ms = 0;
    if (Device.dwTimeGlobal - s_last_ms >= 1000)
    {
        s_last_ms = Device.dwTimeGlobal;
        Msg("[xrRazom] script ammo write on %u refused: its count is streamed from the owner", id);
    }
    return true;
}

bool xrr_script_health_write_refused(u16 id)
{
    if (!xrr_is_remote_authored_or_corpse(g_pGameLevel ? Level().Objects.net_Find(id) : nullptr))
        return false;
    static u32 s_last_ms = 0;
    if (Device.dwTimeGlobal - s_last_ms >= 1000)
    {
        s_last_ms = Device.dwTimeGlobal;
        Msg("[xrRazom] script health write on %u refused: its health is streamed from the owner", id);
    }
    return true;
}

bool xrr_peer_release_blocked_se(CSE_Abstract* se, const char* what)
{
    if (!xrr_is_peer_session()) return false;
    if (!host_owns(se))         return false;

    blk_roll();
    if (++s_blk_count <= BLK_NAMED)
        Msg("![xrRazom][release] %s blocked on peer: id=%u sec=%s parent=%u",
            what ? what : "release", se->ID, se->s_name.c_str(), se->ID_Parent);
    return true;
}

bool xrr_peer_release_blocked(u16 id, const char* what)
{
    if (!xrr_is_peer_session()) return false;
    // A missing server entity is nothing the host can own — the orphan-destroy
    // fallback below must stay reachable.
    return xrr_peer_release_blocked_se(xrr_server_entity(id), what);
}

// Client-side alife-spawn gate. A VM restart doesn't reset this static, so the
// gate also checks for a live peer session.
static bool s_client_create_gate = false;

void xrr_set_client_alife_create_gate(bool armed)
{
    s_client_create_gate = armed;
}

// A mod's new-game initializer creates by the hundred in one frame: name the
// first few, count the rest.
static constexpr u32 CREATE_BLK_NAMED = 3;
static u32 s_create_blk_frame = 0;
static u32 s_create_blk_count = 0;

bool xrr_client_alife_create_blocked(const char* what)
{
    if (!s_client_create_gate) return false;
    XrrPeer* peer = xrr_peer();
    if (!peer) return false;
    if (peer->net.peer_chain_window()) return false;

    if (s_create_blk_frame != Device.dwFrame)
    {
        if (s_create_blk_count > CREATE_BLK_NAMED)
            Msg("!XRR: ... %u further alife() creates blocked that frame",
                s_create_blk_count - CREATE_BLK_NAMED);
        s_create_blk_frame = Device.dwFrame;
        s_create_blk_count = 0;
    }
    if (++s_create_blk_count <= CREATE_BLK_NAMED)
        Msg("!XRR: alife():%s blocked on client", what ? what : "create");
    return true;
}

static void send_destroy_event(u16 id)
{
    NET_Packet packet;
    packet.w_begin(M_EVENT);
    packet.w_u32(Level().timeServer());
    packet.w_u16(GE_DESTROY);
    packet.w_u16(id);
    Level().Send(packet, net_flags(TRUE, TRUE));
}

void xrr_release_entity(u16 id)
{
    // Recorded BEFORE anything is sent: on a peer, Level().Send dispatches
    // Process_event_destroy (and its GE_OWNERSHIP_REJECT) inline, so marking the
    // id after would be too late for that very reject to see it.
    rel_roll();
    s_rel_now.insert(id);

    if (ai().get_alife())
    {
        CSE_Abstract* se = ai().alife().objects().object(id, true);
        if (se)
        {
            CSE_ALifeObject* ao = smart_cast<CSE_ALifeObject*>(se);
            // A squad never had a client object to answer GE_DESTROY.
            if (ao && ao->m_bOnline && g_pGameLevel && !smart_cast<CSE_ALifeOnlineOfflineGroup*>(se))
            {
                // Before the send: its reject clears ID_Parent to 0xFFFF before
                // CALifeSimulatorBase::release's copy of this hook can read it.
                if (xrr_is_peer_session())
                    xrr_on_alife_actor_item_release(id, se->ID_Parent);

                send_destroy_event(id);
                return;
            }
            const_cast<CALifeSimulator*>(ai().get_alife())->release(se, true);
            return;
        }
    }
    // A live non-alife entity (the spawn_supplies NPC bolt): GE_DESTROY frees its
    // server entity and id, where the orphan path would leak both.
    if (g_pGameLevel && Level().Server && Level().Server->ID_to_entity(id))
    {
        send_destroy_event(id);
        return;
    }
    xrr_destroy_client_object(id);
}

bool xrr_is_own_actor_or_item(u16 id, const CSE_Abstract* se)
{
    CObject* me = g_pGameLevel ? Level().CurrentEntity() : nullptr;
    return id == 0 || (me && (id == me->ID() || (se && se->ID_Parent == me->ID())));
}

bool xrr_release_squatter(u16 id, const char* wire_section, const char* site)
{
    CSE_Abstract* se = xrr_server_entity(id);
    if (!se) return true;
    if (xrr_release_in_flight(id)) return true;

    // Mirrors and avatars have their own teardown; a raw release skips the registry.
    if (xrr_is_own_actor_or_item(id, se) || xrr_is_host_creature_se(se) || xrr_is_player_dummy(id))
    {
        Msg("![xrRazom] %s: id=%u wire=%s vs local %s (parent %u) — id collision, kept",
            site, u32(id), wire_section, se->s_name.c_str(), u32(se->ID_Parent));
        return false;
    }

    Msg("![xrRazom] %s: id=%u wire=%s vs local %s (parent %u) — id collision, releasing "
        "the local squatter", site, u32(id), wire_section, se->s_name.c_str(), u32(se->ID_Parent));
    xrr_release_entity(id);
    return true;
}

void xrr_destroy_client_object(u16 id)
{
    if (!g_pGameLevel) return;
    CObject* obj = Level().Objects.net_Find(id);
    if (!obj) return;

    // GE_DESTROY is already queued; a second teardown of the half-freed object
    // crashes when the stale events are processed.
    if (obj->getDestroy()) return;

    CSE_Abstract* se = (ai().get_alife())
        ? ai().alife().objects().object(id, true)
        : nullptr;

    if (se)
    {
        CObject* parent = obj->H_Parent();
        if (parent)
        {
            NET_Packet packet;
            packet.w_begin(M_EVENT);
            packet.w_u32(Level().timeServer());
            packet.w_u16(GE_OWNERSHIP_REJECT);
            packet.w_u16(parent->ID());
            packet.w_u16(id);
            Level().Send(packet, net_flags(TRUE, TRUE));
        }
        send_destroy_event(id);
        return;
    }

    // Orphan: GE_DESTROY needs a server entity, so tear the object down locally.
    Msg("[xrRazom] force_destroy_object: orphan path id=%u", id);

    if (obj->H_Parent())
    {
        // Out of the parent's inventory first, or it keeps a dangling pointer.
        // just_before_destroy skips gameplay fx, dont_create_shell skips physics.
        CInventoryOwner* io = smart_cast<CInventoryOwner*>(obj->H_Parent());
        CInventoryItem*  ii = smart_cast<CInventoryItem*>(obj);
        CGameObject*     go = smart_cast<CGameObject*>(obj);
        if (io && ii && go && ii->m_pInventory)
            io->inventory().DropItem(go, true, true);

        obj->H_SetParent(NULL, true);
    }

    // setDestroy takes the children down first, and a plain item's net_Destroy does
    // not detach it: the owner's net_Destroy would assert on a still-attached prop.
    if (CInventoryOwner* owner = smart_cast<CInventoryOwner*>(obj))
    {
        const xr_vector<CAttachableItem*> attached = owner->attached_objects();
        for (CAttachableItem* attachable : attached)
            owner->detach(&attachable->item());
    }

    obj->setVisible(FALSE);
    obj->setEnabled(FALSE);
    obj->setDestroy(TRUE);
}
