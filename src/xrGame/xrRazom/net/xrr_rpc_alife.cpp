#include "stdafx.h"
#include "pch_script.h"
#include "../core/xrr_lua_call.h"
#include "xrr_net_rpc.h"
#include "xrr_net_manager.h"
#include "xrr_dispatch_ctx.h"
#include "../core/xrr_buf.h"
#include "../mirror/xrr_mirror_apply.h"
#include "../mirror/xrr_mirror_registry.h"
#include "../sync/xrr_item_facts_peer.h"
#include "../sync/xrr_world_objects.h"
#include "../sync/xrr_artifact_sync.h"
#include "../sync/xrr_entity_release.h"
#include "../sync/xrr_squad_rows.h"
#include "../player/xrr_peer_proxy.h"
#include "../sync/xrr_npc_lock.h"
#include "../sync/xrr_npc_info_sync.h"
#include "../sync/xrr_online_bulk.h"
#include "../core/xrr_perf_stats.h"
#include "Level.h"
#include "ai/stalker/ai_stalker.h"
#include "ai/crow/ai_crow.h"
#include "ai_object_location.h"
#include "entity_alive.h"
#include "CustomMonster.h"
#include "ai_space.h"
#include "level_graph.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife_Monsters.h"

void xrr_handle_peer_npc_hit(XrrUp& up);
void xrr_handle_peer_actor_hit_up(XrrUp& up);
void xrr_handle_peer_actor_hit_down(XrrDown& down);

// Also the invalidation edge for every deferred structure keyed on this id: it
// rides the reliable stream ahead of any re-mint of the id.
static void xrr_teardown_mirror(XrrNetManager& net, u32 host_id)
{
    if (!g_pGameLevel || host_id > 0xFFFFu) return;

    const u16 id = u16(host_id);
    const bool registered = xrr_host_creature_at(id);
    XrrNpcInfoSync::forget(id);
    // A listed member this peer never held has no release to forget it.
    xrr::squadrows::peer_forget(id);
    xrr_release_bolts_of(id);

    // A mirror is registered before its queued entry drains, so the entry goes
    // whether or not the mirror exists. Avatars too: one draining after this
    // comes up pinned, with nothing left to release it.
    net.mirrors().queued_spawn_released(host_id, true);

    if (const u64 netid = net.dummies().peer_netid(host_id))
        Msg("[xrRazom] EntityReleased: avatar host=%u peer=%llu — dropping registration",
            host_id, netid);

    net.mirrors().teardown_registered(id);

    if (registered)
        Msg("[xrRazom] EntityReleased: host=%u", host_id);
}

// Not a teardown: the host keeps the entity, so only the CObject goes.
// Releasing here would destroy the loadout.
static void xrr_offline_mirror(XrrNetManager& net, u32 host_id)
{
    if (!g_pGameLevel || host_id > 0xFFFFu) return;

    const u16 id = u16(host_id);
    // A corpse's too, though it stays online here.
    xrr_release_bolts_of(id);

    // A dead creature never offlines by distance; forcing one offline lets
    // redundant() release a body the host still holds.
    if (xrr_host_creature_at(id) && !xrr_live_host_creature_at(id)) return;

    // The setup waits on net_Find with no deadline: left behind, it would fire
    // pre-offline state at whatever next onlines under this id.
    net.mirrors().cancel_pending_arm(id);
    net.mirrors().drop_pending_setup(id);
    // Left queued, the entry would online a mirror the host just offlined.
    // Avatars stay queued: the host keeps the entity.
    net.mirrors().queued_spawn_released(host_id, false);

    if (!xrr_host_creature_at(id))
        return;

    net.mirrors().forget_attachments(id);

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

    // xrr_peer_blocks_online exempts host creatures, so the peer's a-life would
    // re-online one the host stopped broadcasting.
    dyn->can_switch_online(false);

    Msg("[xrRazom] EntityOffline: host=%u (mirror kept)", host_id);
}

// One ALIFE_ENTITY_ONLINE / ALIFE_ONLINE_BULK entry. False: the stream is unreadable
// from here on.
static bool read_online_entry(XrrNetManager& net, XrrReader& rd)
{
    PendingMirrorSpawn entry;
    const u8 kind = rd.r_u8();
    if (kind == XRR_ONLINE_SQUAD)
        return xrr::squadrows::peer_apply(rd);
    if (kind == XRR_ONLINE_ROWS)
    {
        switch (net.mirrors().apply_creature_rows(rd, entry))
        {
        case XrrRowsApply::Malformed: return false;
        case XrrRowsApply::Skip:      return true;
        default:                      break;
        }
    }
    else if (kind != XRR_ONLINE_RECORD || !entry.read(rd))
        return false;

    xrr_npc_flags_apply(static_cast<u16>(entry.host_id), entry.npc_flags);
    // This peer's own avatar record is its actor.
    if (entry.planner_state == XRR_PLANNER_PLAYER_DUMMY && entry.owner_netid == net.get_my_snetid())
        return true;
    net.mirrors().enqueue_spawn(std::move(entry));
    return true;
}

static void handle_online_bulk(XrrDown& down)
{
    u16 count           = down.rd.r_u16();
    u64 bulk_sender     = down.rd.r_u64();

    down.peer.net.online_bulk().set_inbound_source_netid(bulk_sender);
    // Reads past the end return zero, so a truncated bulk would enqueue blank
    // entries into the queue that holds the join load screen up.
    for (u16 i = 0; i < count && down.rd.good(); ++i)
        if (!read_online_entry(down.peer.net, down.rd))
        {
            Msg("![xrRazom] AlifeOnlineBulk: entry %u of %u unreadable — rest dropped", u32(i), u32(count));
            break;
        }
}

static void handle_npc_died(XrrDown& down)
{
    XrrReader& rd = down.rd;
    const u32 host_id   = rd.r_u32();
    const u16 killer_id = rd.r_u16();   // u16(-1) when the host had none
    const Fvector pos = rd.r_vec3();    // where it fell, for an offline mirror
    const u32 lvid = rd.r_u32();
    const u16 gvid = rd.r_u16();
    if (!g_pGameLevel || host_id > 0xFFFFu) return;

    const u16 id = u16(host_id);

    if (!xrr_is_host_creature_se(xrr_server_entity(id)))
    {
        down.peer.net.mirrors().queued_spawn_died(host_id);
        return;
    }

    down.peer.net.mirrors().on_mirror_died(id);

    CObject* obj = Level().Objects.net_Find(id);
    // m_bOnline, not net_Find: a CObject offlined this frame still resolves,
    // and Die() on it skips the health-zero branch, re-onlining it alive.
    if (obj)
        if (const CALifeSimulator* ca = ai().get_alife())
            if (auto* ao = smart_cast<CSE_ALifeObject*>(ca->objects().object(id, true)))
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
                static_cast<u16>(xrr_proxy_host_avatar_host_id(&down.peer.net));
            if (host_avatar)
                killer = Level().Objects.net_Find(host_avatar);
        }
        else
            killer = Level().Objects.net_Find(killer_id);
    }
    if (killer && killer->getDestroy())
        killer = nullptr;

    // The guard keeps the death callback from reporting PEER_NPC_KILLED back
    // for an NPC the host already killed.
    CEntityAlive* ea = smart_cast<CEntityAlive*>(obj);
    if (ea && ea->g_Alive())
    {
        XrrHostDeathScope host_death(id);
        ea->Die(killer ? killer : ea);
    }
    else if (CEntity* ent = smart_cast<CEntity*>(obj))
    {
        // CAI_Crow inherits CEntity, not CEntityAlive.
        if (ent->g_Alive())
        {
            XrrHostDeathScope host_death(id);
            ent->Die(killer ? killer : ent);
        }
    }
    else if (!obj)
    {
        // Zero health so the mirror onlines dead; an offline one also moves to
        // where it fell. Not a mid-spawn one: teleport_object would offline an
        // entity whose CObject is still in the net queue.
        down.peer.net.mirrors().mark_pending_setup_dead(id);
        if (const CALifeSimulator* ca = ai().get_alife())
        {
            CSE_Abstract* se = ca->objects().object(id, true);
            auto* cr = smart_cast<CSE_ALifeCreatureAbstract*>(se);
            if (cr && rd.good() && !cr->m_bOnline
                && ai().game_graph().valid_vertex_id(gvid)
                && ai().game_graph().vertex(gvid)->level_id() == ai().level_graph().level_id())
            {
                const_cast<CALifeSimulator*>(ca)->teleport_object(id, gvid, lvid, pos);
                // A queued online would teleport it back to where it was alive.
                down.peer.net.mirrors().queued_spawn_moved(host_id, pos, lvid, gvid);
            }
            if (cr)
                cr->set_health(0.f);
        }
    }
}

// Also an NPC_EDGE_BATCH entry.
void xrr_handle_npc_weapon_change(XrrDown& down)
{
    u16        npc_id = down.rd.r_u16();
    XrrStrView sec    = down.rd.r_str();
    u8         slot   = down.rd.r_u8();
    xr_string sec_str(sec.ptr, sec.len);
    down.peer.net.mirrors().apply_weapon_change(npc_id, slot, sec_str.c_str());
}

static void handle_grenade_throw(XrrDown& down)
{
    u16        thrower_id      = down.rd.r_u16();
    u32        host_grenade_id = down.rd.r_u32();
    XrrStrView section         = down.rd.r_str();
    const Fvector origin   = down.rd.r_vec3();
    const Fvector velocity = down.rd.r_vec3();

    CAI_Stalker* st = smart_cast<CAI_Stalker*>(down.peer.net.mirrors().resolve_obj(thrower_id));
    if (!st)
    {
        Msg("![xrRazom] GRENADE_THROW: no stalker mirror for thrower id=%u", thrower_id);
        return;
    }

    char sec_buf[128];
    xrr_copy_strview(sec_buf, section);

    PendingPeerGrenade grenade;
    grenade.section         = sec_buf;
    grenade.pos             = origin;
    grenade.vel             = velocity;
    grenade.lvid            = st->ai_location().level_vertex_id();
    grenade.gvid            = st->ai_location().game_vertex_id();
    grenade.entity_id       = 0;
    grenade.initiator_id    = st->ID();
    grenade.host_grenade_id = host_grenade_id;
    down.peer.net.mirrors().enqueue_grenade(std::move(grenade));
}

static void host_npc_killed(XrrUp& up)
{
    u64 sender_netid = up.rd.r_u64();
    u16 npc_id       = up.rd.r_u16();

    // id 0 is the host's own actor, never peer-killable.
    if (!g_pGameLevel || npc_id == 0) return;

    CObject* obj = Level().Objects.net_Find(npc_id);
    // A crow mirrors like an NPC but is a CEntity, not a CEntityAlive.
    CEntity* victim = smart_cast<CEntity*>(obj);
    if (!victim || (!smart_cast<CEntityAlive*>(obj) && !smart_cast<CAI_Crow*>(obj)))
        return;
    if (!victim->g_Alive()) return;

    if (CCustomMonster* npc = smart_cast<CCustomMonster*>(obj))
        if (npc->invulnerable()) return;

    // The peer's proxy as killer, for the faction goodwill cascade. With no
    // avatar the victim is its own killer, so nobody is penalised.
    CObject* killer_obj = nullptr;
    const u16 killer_id = up.host.net.dummies().avatar_id(sender_netid);
    if (killer_id != u16(-1))
        killer_obj = Level().Objects.net_Find(killer_id);

    victim->Die(killer_obj ? killer_obj : victim);
}

static void handle_artifact_paths(XrrDown& down)
{
    lua_State* L = down.L;
    const u16 count = down.rd.r_u16();
    for (u16 i = 0; i < count; ++i)
    {
        XrrArtifactPathWire entry;
        if (!entry.read(down.rd)) break;   // truncated packet

        if (entry.host_id > 0xFFFF) continue;
        const u16 id = static_cast<u16>(entry.host_id);
        if (!g_pGameLevel || !Level().Objects.net_Find(id)) continue;

        char path_buf[256];
        xrr_copy_strview(path_buf, entry.path);

        lua_getglobal(L, "OnArtifactPath");
        if (lua_isfunction(L, -1))
        {
            lua_pushnumber(L, id);
            lua_pushstring(L, path_buf);
            lua_pushnumber(L, entry.waypoint);
            lua_pushnumber(L, entry.force_xz);
            lua_pushnumber(L, entry.force_y);
            xrr_lua_pcall(L, 5, 0, "OnArtifactPath");
        }
        else
            lua_pop(L, 1);
    }
}

bool xrr_dispatch_alife_up(XrrMsgType type, XrrUp& up)
{
    switch (type)
    {
    case XrrMsgType::PEER_NPC_KILLED:
        host_npc_killed(up);
        return true;
    case XrrMsgType::PEER_NPC_HIT:
        xrr_handle_peer_npc_hit(up);
        return true;
    case XrrMsgType::PEER_ACTOR_HIT:
        xrr_handle_peer_actor_hit_up(up);
        return true;
    case XrrMsgType::ARTIFACT_REVEAL:
        xrr_handle_artifact_reveal_up(up);
        return true;
    case XrrMsgType::DETECTOR_BEEP:
        xrr_handle_detector_beep_up(up);
        return true;
    default:
        return false;
    }
}

bool xrr_dispatch_alife_down(XrrMsgType type, XrrDown& down)
{
    switch (type)
    {
    case XrrMsgType::ALIFE_ONLINE_BULK:
        handle_online_bulk(down);
        return true;
    case XrrMsgType::ALIFE_ENTITY_ONLINE:
        if (!read_online_entry(down.peer.net, down.rd))
            Msg("![xrRazom] AlifeEntityOnline: entry unreadable — dropped");
        return true;
    case XrrMsgType::ENTITY_RELEASED:
        xrr_teardown_mirror(down.peer.net, down.rd.r_u32());
        return true;
    case XrrMsgType::ENTITY_OFFLINE:
        xrr_offline_mirror(down.peer.net, down.rd.r_u32());
        return true;
    case XrrMsgType::NPC_DIED:
        handle_npc_died(down);
        return true;
    case XrrMsgType::ALIFE_NPC_WEAPON_CHANGE:
        xrr_handle_npc_weapon_change(down);
        return true;
    case XrrMsgType::GRENADE_THROW:
        handle_grenade_throw(down);
        return true;
    case XrrMsgType::PEER_ACTOR_HIT:
        xrr_handle_peer_actor_hit_down(down);
        return true;
    case XrrMsgType::ALIFE_NPC_STATE_BULK:
        xrr_apply_npc_state_bulk(down);
        return true;
    case XrrMsgType::ALIFE_NPC_SCRIPT_ANIM:
        xrr_apply_npc_script_anim(down);
        return true;
    case XrrMsgType::NPC_SHOTS:
        xrr_apply_npc_shots(down);
        return true;
    case XrrMsgType::ITEM_SPAWN:
        xrr_handle_item_spawn(down.rd);
        return true;
    case XrrMsgType::ITEM_MOVE:
        xrr_handle_item_move(down.rd);
        return true;
    case XrrMsgType::ITEM_REMOVE:
        xrr_handle_item_remove(down);
        return true;
    case XrrMsgType::ITEM_STATE:
        xrr_handle_item_state(down.rd);
        return true;
    case XrrMsgType::WORLD_OBJECT_SPAWN:
        xrr_handle_world_object_spawn(down.rd);
        return true;
    case XrrMsgType::WORLD_OBJECT_REMOVE:
        xrr_handle_world_object_remove(down.rd);
        return true;
    case XrrMsgType::JOIN_ARTIFACT_PATHS:
        handle_artifact_paths(down);
        return true;
    case XrrMsgType::ARTIFACT_POS:
        xrr_handle_artifact_pos(down.rd);
        return true;
    case XrrMsgType::ARTIFACT_REVEAL:
        xrr_handle_artifact_reveal_down(down);
        return true;
    case XrrMsgType::DETECTOR_BEEP:
        xrr_handle_detector_beep_down(down);
        return true;
    default:
        return false;
    }
}
