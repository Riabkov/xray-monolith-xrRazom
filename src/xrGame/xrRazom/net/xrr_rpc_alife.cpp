#include "stdafx.h"
#include "pch_script.h"
#include "../core/xrr_lua_call.h"
#include "xrr_net_rpc.h"
#include "xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "../mirror/xrr_mirror_apply.h"
#include "../mirror/xrr_mirror_registry.h"
#include "../sync/xrr_item_facts_peer.h"
#include "../sync/xrr_item_join.h"
#include "../sync/xrr_world_objects.h"
#include "../sync/xrr_artifact_sync.h"
#include "../sync/xrr_entity_release.h"
#include "../player/xrr_peer_proxy.h"
#include "../sync/xrr_npc_lock.h"
#include "../core/xrr_perf_stats.h"
#include "Level.h"
#include "ai/stalker/ai_stalker.h"
#include "ai_object_location.h"
#include "entity_alive.h"
#include "CustomMonster.h"
#include "ai_space.h"
#include "level_graph.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife_Monsters.h"

void xrr_handle_peer_npc_hit(XrrReader& rd);
void xrr_handle_peer_actor_hit(XrrReader& rd);

// Also the invalidation edge for every deferred structure keyed on this id: it
// rides the reliable stream ahead of any re-mint of the id.
static void xrr_teardown_mirror(u32 host_id)
{
    auto* mgr = XrrNetManager::get();
    if (!mgr || !g_pGameLevel || host_id > 0xFFFFu) return;

    const u16 id = u16(host_id);
    mgr->drop_npc_inventory(id);
    // Unconditional: a weapon change can be queued for an id whose mirror is
    // still only queued — the branch below then never runs for it.
    mgr->mirrors().cancel_pending_arm(id);

    if (mgr->mirrors().is_mirror_or_corpse(id))
    {
        mgr->mirrors().remove(id);
        mgr->mirrors().drop_pending_setup(id);
        xrr_release_entity(id);
        Msg("[xrRazom] EntityReleased: host=%u", host_id);
    }
    else
    {
        // Despawn beat the queued spawn. Avatars too: one draining after this
        // comes up pinned, with nothing left to release it.
        mgr->mirrors().queued_spawn_released(host_id, true);
    }

    // After the branch above: release_player_dummy drops the mirror entry, so
    // going first would leave the object alive.
    if (const u64 netid = mgr->dummies().peer_netid(host_id))
    {
        Msg("[xrRazom] EntityReleased: avatar host=%u peer=%llu — dropping registration",
            host_id, netid);
        mgr->release_player_dummy(netid);
    }
}

// Not a teardown: the host keeps the entity, so only the CObject goes.
// Releasing here would destroy the loadout.
static void xrr_offline_mirror(u32 host_id)
{
    auto* mgr = XrrNetManager::get();
    if (!mgr || !g_pGameLevel || host_id > 0xFFFFu) return;

    const u16 id = u16(host_id);

    // A dead creature never offlines by distance; forcing one offline lets
    // redundant() release a body the host still holds.
    if (mgr->mirrors().is_corpse(id)) return;

    // The setup waits on net_Find with no deadline: left behind, it would fire
    // pre-offline state at whatever next onlines under this id.
    mgr->drop_npc_inventory(id);
    mgr->mirrors().cancel_pending_arm(id);
    mgr->mirrors().drop_pending_setup(id);

    if (!mgr->mirrors().is_mirror(id))
    {
        // Avatars stay queued: the host keeps the entity.
        mgr->mirrors().queued_spawn_released(host_id, false);
        return;
    }

    mgr->mirrors().forget_attachments(id);

    // objects() is only reachable via the const overload; the CSE is still mutable.
    const CALifeSimulator* ca = ai().get_alife();
    if (!ca) return;
    auto* dyn = smart_cast<CSE_ALifeDynamicObject*>(ca->objects().object(id, true));
    if (!dyn) return;

    if (dyn->m_bOnline)
    {
        const_cast<CALifeSimulator*>(ca)->switch_offline(dyn);
        ++xrr_stats().mir_off;
    }

    // Mirrors are exempt from the peer's native-creature online block, so the
    // peer's a-life would re-online an entity the host stopped broadcasting.
    dyn->can_switch_online(false);

    Msg("[xrRazom] EntityOffline: host=%u (mirror kept)", host_id);
}

bool xrr_dispatch_alife_msg(lua_State* L, XrrMsgType type, XrrReader& rd)
{
    switch (type)
    {
    case XrrMsgType::ALIFE_ONLINE_BULK:
    {
        u16 count           = rd.r_u16();
        u64 bulk_sender     = rd.r_u64();
        auto* mgr = XrrNetManager::get();
        if (!mgr) return true;

        mgr->online_bulk().set_inbound_source_netid(bulk_sender);
        const u64 my_netid = mgr->get_my_snetid();
        // Reads past the end return zero, so a truncated bulk would enqueue blank
        // entries into the queue that holds the join load screen up.
        for (u16 i = 0; i < count && rd.good(); ++i)
        {
            PendingMirrorSpawn entry;
            if (!entry.read(rd)) break;
            xrr_npc_flags_apply(static_cast<u16>(entry.host_id), entry.npc_flags);
            // 254 = player dummy; this peer's own is its actor.
            if (entry.planner_state == 254 && entry.owner_netid == my_netid)
                continue;
            mgr->mirrors().enqueue_spawn(std::move(entry));
        }
        return true;
    }
    case XrrMsgType::ALIFE_ENTITY_ONLINE:
    {
        auto* mgr = XrrNetManager::get();
        if (!mgr) return true;

        PendingMirrorSpawn entry;
        if (!entry.read(rd)) return true;
        xrr_npc_flags_apply(static_cast<u16>(entry.host_id), entry.npc_flags);
        if (entry.planner_state == 254 && entry.owner_netid == mgr->get_my_snetid())
            return true;
        mgr->mirrors().enqueue_spawn(std::move(entry));
        return true;
    }
    case XrrMsgType::ENTITY_RELEASED:
    {
        xrr_teardown_mirror(rd.r_u32());
        return true;
    }
    case XrrMsgType::ENTITY_OFFLINE:
    {
        xrr_offline_mirror(rd.r_u32());
        return true;
    }
    case XrrMsgType::NPC_DIED:
    {
        const u32 host_id   = rd.r_u32();
        const u16 killer_id = rd.r_u16();   // u16(-1) when the host had none
        const Fvector pos = rd.r_vec3();    // where it fell, for an offline mirror
        const u32 lvid = rd.r_u32();
        const u16 gvid = rd.r_u16();
        auto* mgr = XrrNetManager::get();
        if (!mgr || !g_pGameLevel || host_id > 0xFFFFu) return true;

        const u16 client_id = u16(host_id);

        // A pending live-inventory snapshot applied after the death facts would
        // re-file the ejected weapon into the corpse.
        mgr->drop_npc_inventory(client_id);

        if (!mgr->mirrors().is_mirror_or_corpse(client_id))
        {
            mgr->mirrors().queued_spawn_died(host_id);
            return true;
        }

        // Before Die, so the death callback does not report PEER_NPC_KILLED back
        // for an NPC the host already killed.
        mgr->mirrors().move_to_dead(client_id);

        CObject* obj = Level().Objects.net_Find(client_id);
        // m_bOnline, not net_Find: a CObject offlined this frame still resolves,
        // and Die() on it skips the health-zero branch, re-onlining it alive.
        if (obj)
            if (const CALifeSimulator* ca = ai().get_alife())
                if (auto* ao = smart_cast<CSE_ALifeObject*>(ca->objects().object(client_id, true)))
                    if (!ao->m_bOnline)
                        obj = nullptr;

        // Die() dereferences the killer, hence the victim fallback. A raw 0 is
        // refused: it names this machine's actor, and a truncated payload reads 0.
        CObject* killer = nullptr;
        if (rd.good() && killer_id != u16(-1) && killer_id != 0)
        {
            if (killer_id == XRR_ITEM_DEST_SELF)
                killer = Level().CurrentEntity();
            else if (killer_id == XRR_PARENT_HOST_ACTOR)
            {
                // 0 = host avatar not registered yet; decoding it would name
                // this peer's own actor.
                const u16 host_avatar =
                    static_cast<u16>(xrr_proxy_host_avatar_host_id(mgr));
                if (host_avatar)
                    killer = Level().Objects.net_Find(host_avatar);
            }
            else
                killer = Level().Objects.net_Find(killer_id);
        }
        if (killer && killer->getDestroy())
            killer = nullptr;

        CEntityAlive* ea = smart_cast<CEntityAlive*>(obj);
        if (ea && ea->g_Alive())
        {
            ea->Die(killer ? killer : ea);
        }
        else if (CEntity* ent = smart_cast<CEntity*>(obj))
        {
            // CAI_Crow inherits CEntity, not CEntityAlive.
            if (ent->g_Alive())
                ent->Die(killer ? killer : ent);
        }
        else if (!obj)
        {
            // Zero health so the mirror onlines dead; an offline one also moves to
            // where it fell. Not a mid-spawn one: teleport_object would offline an
            // entity whose CObject is still in the net queue.
            mgr->mirrors().mark_pending_setup_dead(client_id);
            if (const CALifeSimulator* ca = ai().get_alife())
            {
                CSE_Abstract* se = ca->objects().object(client_id, true);
                auto* cr = smart_cast<CSE_ALifeCreatureAbstract*>(se);
                if (cr && rd.good() && !cr->m_bOnline
                    && ai().game_graph().valid_vertex_id(gvid)
                    && ai().game_graph().vertex(gvid)->level_id() == ai().level_graph().level_id())
                    const_cast<CALifeSimulator*>(ca)->teleport_object(client_id, gvid, lvid, pos);
                if (cr)
                    cr->set_health(0.f);
            }
        }
        return true;
    }
    case XrrMsgType::ALIFE_NPC_WEAPON_CHANGE:
    {
        u16        npc_id = rd.r_u16();
        XrrStrView sec    = rd.r_str();
        u8         slot   = rd.r_u8();
        if (auto* mgr = XrrNetManager::get())
        {
            xr_string sec_str(sec.ptr, sec.len);
            mgr->mirrors().apply_weapon_change(npc_id, slot, sec_str.c_str());
        }
        return true;
    }
    case XrrMsgType::GRENADE_THROW:
    {
        u16        thrower_id      = rd.r_u16();
        u32        host_grenade_id = rd.r_u32();
        XrrStrView section         = rd.r_str();
        const Fvector origin   = rd.r_vec3();
        const Fvector velocity = rd.r_vec3();

        auto* mgr = XrrNetManager::get();
        if (!mgr) return true;

        CAI_Stalker* st = smart_cast<CAI_Stalker*>(mgr->mirrors().resolve_obj(thrower_id));
        if (!st)
        {
            Msg("![xrRazom] GRENADE_THROW: no stalker mirror for thrower id=%u", thrower_id);
            return true;
        }

        char sec_buf[128];
        xrr_copy_strview(sec_buf, section);

        PendingPeerGrenade e;
        e.section         = sec_buf;
        e.pos             = origin;
        e.vel             = velocity;
        e.lvid            = st->ai_location().level_vertex_id();
        e.gvid            = st->ai_location().game_vertex_id();
        e.entity_id       = 0;
        e.initiator_id    = st->ID();
        e.host_grenade_id = host_grenade_id;
        e.deadline_ms     = 0;
        mgr->mirrors().enqueue_grenade(std::move(e));
        return true;
    }
    case XrrMsgType::PEER_NPC_KILLED:
    {
        u64 sender_netid = rd.r_u64();
        u16 npc_id       = rd.r_u16();

        // id 0 is the host's own actor, never peer-killable.
        if (!g_pGameLevel || npc_id == 0) return true;

        CObject* obj = Level().Objects.net_Find(npc_id);
        CEntityAlive* ea = smart_cast<CEntityAlive*>(obj);
        if (!ea || !ea->g_Alive()) return true;

        if (CCustomMonster* npc = smart_cast<CCustomMonster*>(obj))
            if (npc->invulnerable()) return true;

        // The peer's proxy as killer, for the faction goodwill cascade.
        CObject* killer_obj = nullptr;
        if (auto* mgr = XrrNetManager::get())
        {
            u32 killer_id = mgr->dummies().host_id(sender_netid);
            if (killer_id != 0)
                killer_obj = Level().Objects.net_Find(static_cast<u16>(killer_id));
        }
        if (!killer_obj)
            killer_obj = Level().CurrentControlEntity();

        ea->Die(killer_obj ? killer_obj : ea);
        return true;
    }
    case XrrMsgType::PEER_NPC_HIT:
        xrr_handle_peer_npc_hit(rd);
        return true;
    case XrrMsgType::PEER_ACTOR_HIT:
        xrr_handle_peer_actor_hit(rd);
        return true;
    case XrrMsgType::ALIFE_NPC_STATE_BULK:
        xrr_apply_npc_state_bulk(L, rd);
        return true;
    case XrrMsgType::ALIFE_NPC_SCRIPT_ANIM:
        xrr_apply_npc_script_anim(rd);
        return true;
    case XrrMsgType::NPC_SHOTS:
        xrr_apply_npc_shots(rd);
        return true;
    case XrrMsgType::ITEM_SPAWN:
        xrr_handle_item_spawn(rd);
        return true;
    case XrrMsgType::ITEM_MOVE:
        xrr_handle_item_move(rd);
        return true;
    case XrrMsgType::ITEM_REMOVE:
        xrr_handle_item_remove(rd);
        return true;
    case XrrMsgType::ITEM_STATE:
        xrr_handle_item_state(rd);
        return true;
    case XrrMsgType::JOIN_WORLD_ITEMS:
        xrr_handle_join_world_items(rd);
        return true;
    case XrrMsgType::JOIN_EXPLOSIVES_AUTH:
        xrr_handle_join_explosives_auth(rd);
        return true;
    case XrrMsgType::WORLD_OBJECT_SPAWN:
        xrr_handle_world_object_spawn(rd);
        return true;
    case XrrMsgType::WORLD_OBJECT_REMOVE:
        xrr_handle_world_object_remove(rd);
        return true;
        return true;
    case XrrMsgType::JOIN_ARTIFACT_PATHS:
    {
        const u16 count = rd.r_u16();
        for (u16 i = 0; i < count; ++i)
        {
            XrrArtifactPathWire e;
            if (!e.read(rd)) break;   // truncated packet

            if (e.host_id > 0xFFFF) continue;
            const u16 local_id = static_cast<u16>(e.host_id);
            if (!g_pGameLevel || !Level().Objects.net_Find(local_id)) continue;

            char path_buf[256];
            xrr_copy_strview(path_buf, e.path);

            lua_getglobal(L, "OnArtifactPath");
            if (lua_isfunction(L, -1))
            {
                lua_pushnumber(L, local_id);
                lua_pushstring(L, path_buf);
                lua_pushnumber(L, e.waypoint);
                lua_pushnumber(L, e.force_xz);
                lua_pushnumber(L, e.force_y);
                xrr_lua_pcall(L, 5, 0, "OnArtifactPath");
            }
            else
                lua_pop(L, 1);
        }
        return true;
    }
    case XrrMsgType::ARTIFACT_POS:
        xrr_handle_artifact_pos(rd);
        return true;
    case XrrMsgType::ARTIFACT_REVEAL:
        xrr_handle_artifact_reveal(rd);
        return true;
    case XrrMsgType::DETECTOR_BEEP:
        xrr_handle_detector_beep(rd);
        return true;
    default:
        return false;
    }
}
