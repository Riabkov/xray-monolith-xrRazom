#include "stdafx.h"
#include "pch_script.h"
#include "xrr_entity_release.h"
#include "xrr_mirror_map.h"
#include "xrr_world_seed.h"
#include "../core/xrr_engine_bridge.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife.h"
#include "Level.h"
#include "../../xrEngine/xr_object_list.h"
#include "xrServer.h"
#include "xrMessages.h"
#include "GameObject.h"
#include "InventoryOwner.h"
#include "Inventory.h"
#include "Inventory_item.h"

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
        const u32 f = Device.dwFrame;
        if (s_rel_frame == f) return;
        if (s_rel_frame + 1 == f)
        {
            s_rel_prev.swap(s_rel_now);
            s_rel_now.clear();
        }
        else
        {
            s_rel_prev.clear();           // a gap: nothing is in flight any more
            s_rel_now.clear();
        }
        s_rel_frame = f;
    }
}

bool xrr_release_in_flight(u16 id)
{
    rel_roll();
    return s_rel_now.count(id) != 0 || s_rel_prev.count(id) != 0;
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
        const u32 f = Device.dwFrame;
        if (s_blk_frame == f) return;
        if (s_blk_count > BLK_NAMED)
            Msg("![xrRazom][release] ... %u further blocks that frame", s_blk_count - BLK_NAMED);
        s_blk_frame = f;
        s_blk_count = 0;
    }

    bool host_owns(CSE_Abstract* se)
    {
        if (!se)                      return false;
        if (se->ID_Parent == 0)       return false;  // the peer's own inventory
        if (se->ID_Parent != u16(-1)) return true;   // inside something that is not the peer's actor

        // Parentless: the host's only if a channel voiced it here. Host-dropped
        // ground items and helicopters are deliberately not covered.
        return xrr_is_static_world_seed_se(se)      // host world fixtures (seed cargo)
            || xrr_is_mirror_or_corpse(u16(se->ID))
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

void xrr_release_entity(u16 id)
{
    // Recorded BEFORE anything is sent: on a peer, Level().Send dispatches
    // Process_event_destroy (and its GE_OWNERSHIP_REJECT) inline, so marking the
    // id after would be too late for that very reject to see it.
    rel_roll();
    s_rel_now.insert(id);

    // was_online: an online release frees the id a frame before its CObject dies.
    xrr_diag_note_released_id(id, g_pGameLevel && Level().Objects.net_Find(id) != nullptr);

    if (ai().get_alife())
    {
        CSE_Abstract* se = ai().alife().objects().object(id, true);
        if (se)
        {
            CSE_ALifeObject* ao = smart_cast<CSE_ALifeObject*>(se);
            if (ao && ao->m_bOnline && g_pGameLevel)
            {
                // Before the send: its reject clears ID_Parent to 0xFFFF before
                // CALifeSimulatorBase::release's copy of this hook can read it.
                if (!xrr_is_host())
                    xrr_on_alife_actor_item_release(id, se->ID_Parent);

                NET_Packet P;
                P.w_begin(M_EVENT);
                P.w_u32(Level().timeServer());
                P.w_u16(GE_DESTROY);
                P.w_u16(id);
                Level().Send(P, net_flags(TRUE, TRUE));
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
        NET_Packet P;
        P.w_begin(M_EVENT);
        P.w_u32(Level().timeServer());
        P.w_u16(GE_DESTROY);
        P.w_u16(id);
        Level().Send(P, net_flags(TRUE, TRUE));
        return;
    }
    xrr_destroy_client_object(id);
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
            NET_Packet R;
            R.w_begin(M_EVENT);
            R.w_u32(Level().timeServer());
            R.w_u16(GE_OWNERSHIP_REJECT);
            R.w_u16(parent->ID());
            R.w_u16(id);
            Level().Send(R, net_flags(TRUE, TRUE));
        }
        NET_Packet P;
        P.w_begin(M_EVENT);
        P.w_u32(Level().timeServer());
        P.w_u16(GE_DESTROY);
        P.w_u16(id);
        Level().Send(P, net_flags(TRUE, TRUE));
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

    obj->setVisible(FALSE);
    obj->setEnabled(FALSE);
    obj->setDestroy(TRUE);
}
