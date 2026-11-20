#include "stdafx.h"
#include "pch_script.h"
#include "xrr_alife_teleport.h"
#include "xrr_world_seed.h"
#include "xrr_entity_release.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_dispatch_ctx.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "Level.h"
#include "Actor.h"
#include "GameObject.h"
#include "holder_custom.h"
#include "Car.h"
#include "ai_space.h"
#include "game_graph.h"
#include "level_graph.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife.h"

static constexpr u16 NO_ID = u16(-1);

static u16  s_moving         = NO_ID;
static bool s_in_change_hook = false;
static bool s_keep_holder    = false;

static CSE_ALifeDynamicObject* fixture_se(u16 id)
{
    CSE_ALifeDynamicObject* se = ai().alife().objects().object(id, true);
    return xrr_is_world_fixture_se(se) ? se : nullptr;
}

static bool local_actor_holds(u16 id)
{
    CActor* actor = g_pGameLevel ? Actor() : nullptr;
    CHolderCustom* holder = actor ? actor->Holder() : nullptr;
    CGameObject* go = holder ? holder->cast_game_object() : nullptr;
    return go && go->ID() == id;
}

// A PHSkeleton with saved data spawns at its world-space bones, not at o_Position; its
// doors and wheels restore only with them. The bones follow the origin instead.
static void shift_saved_pose(CSE_Abstract* se, const Fvector& from, const Fvector& to)
{
    CSE_PHSkeleton* phs = smart_cast<CSE_PHSkeleton*>(se);
    if (!phs || !phs->_flags.test(CSE_PHSkeleton::flSavedData)) return;
    Fvector delta;
    delta.sub(to, from);
    SPHBonesData& data = phs->saved_bones;
    for (SPHNetState& bone : data.bones)
    {
        bone.position.add(delta);
        bone.previous_position.add(delta);
    }
    // The next save quantizes the bones into this box and would clamp them to the old one.
    Fvector mn, mx;
    mn.add(data.get_min(), delta);
    mx.add(data.get_max(), delta);
    data.set_min_max(mn, mx);
}

static void engine_move(CSE_ALifeDynamicObject* se, u16 gvid, u32 lvid, const Fvector& pos)
{
    // The origin the bones were saved at: a car's saved data carries both. A physic object's
    // carries only the bones, so one displaced before its last save lands off by as much.
    const Fvector from = se->o_Position;
    const_cast<CALifeSimulator*>(ai().get_alife())->teleport_object(se->ID, gvid, lvid, pos);
    shift_saved_pose(se, from, pos);
}

static xr_vector<u8> teleport_payload(u16 id, pcstr section, u16 gvid, u32 lvid, const Fvector& pos)
{
    XrrWriter writer;
    writer.w_u16(id);
    writer.w_str(section);
    writer.w_u16(gvid);
    writer.w_u32(lvid);
    writer.w_vec3(pos);
    return writer.buf;
}

static bool host_teleport(XrrHost& host, u16 id, u16 gvid, u32 lvid, const Fvector& pos)
{
    if (!ai().get_alife()) return false;
    CSE_ALifeDynamicObject* se = fixture_se(id);
    if (!se) return false;

    // A repeat would offline and respawn a live fixture, re-arming a changer around a player
    // standing in it. The echo still goes out: the requester's copy may not be there yet.
    if (se->m_tGraphID != gvid || se->m_tNodeID != lvid || !se->o_Position.similar(pos))
    {
        s_moving = id;
        engine_move(se, gvid, lvid, pos);
        s_moving = NO_ID;
    }

    Msg("[xrRazom][teleport] %s(%u) moved to gvid=%u (%.1f,%.1f,%.1f) — peers follow",
        se->s_name.c_str(), u32(id), u32(gvid), VPUSH(pos));
    // A joiner whose world already exists must not keep the fixture where it was.
    host.net.send_rpc_all_incl_joining(XrrMsgType::ALIFE_TELEPORT,
                                       teleport_payload(id, se->s_name.c_str(), gvid, lvid, pos));
    return true;
}

bool xrr_alife_teleport_host(u16 id, u16 gvid, u32 lvid, const Fvector& pos)
{
    XrrHost* host = xrr_host();
    return host && host_teleport(*host, id, gvid, lvid, pos);
}

bool xrr_alife_teleport_moving(u16 id)
{
    return id == s_moving;
}

static bool peer_teleport(XrrPeer& peer, u16 id, u16 gvid, u32 lvid, const Fvector& pos)
{
    CSE_ALifeDynamicObject* se = fixture_se(id);
    if (!se)
    {
        // A host-owned entity moves only by the host's positions: teleporting a mirror or a
        // host squad here would offline it for good, and a squad would enter the level registry.
        if (!xrr_is_host_owned_entity(id)) return false;
        Msg("[xrRazom][teleport] %u not moved: the host owns it", u32(id));
        return true;
    }

    if (s_in_change_hook)
    {
        // The host moves its own copies on its side of the transition. The car this peer
        // drives into a host-directed one moves here, in the call whose save reseats it.
        if (peer.net.host_directed_level_change() && local_actor_holds(id))
        {
            engine_move(se, gvid, lvid, pos);
            return true;
        }
        Msg("[xrRazom][teleport] %s(%u) not moved: this peer's level change leaves it to the host",
            se->s_name.c_str(), u32(id));
        return true;
    }

    Msg("[xrRazom][teleport] %s(%u) -> gvid=%u: asking the host", se->s_name.c_str(), u32(id), u32(gvid));
    peer.net.send_to_host_reliable(XrrMsgType::ALIFE_TELEPORT,
                                   teleport_payload(id, se->s_name.c_str(), gvid, lvid, pos));
    return true;
}

bool xrr_alife_teleport_routed(u16 id, u16 gvid, u32 lvid, const Fvector& pos)
{
    XrrHost* host = xrr_host();
    XrrPeer* peer = host ? nullptr : xrr_peer();
    if ((!host && !peer) || !ai().get_alife()) return false;
    if (host) return host_teleport(*host, id, gvid, lvid, pos);
    return peer_teleport(*peer, id, gvid, lvid, pos);
}

void xrr_set_level_change_hook_active(bool active)
{
    s_in_change_hook = active;
}

void xrr_alife_teleport_keep_holder()
{
    s_keep_holder = true;
}

void xrr_on_level_change_holder(CSE_ALifeObject* holder, const Fvector& stood_at)
{
    // The carry already moved it and its bones; the stamp would put it under the walkers.
    if (s_keep_holder)
    {
        s_keep_holder = false;
        holder->o_Position = stood_at;
        return;
    }
    if (xrr_session_active()) shift_saved_pose(holder, stood_at, holder->o_Position);
}

// A cross-level move is a transition, which the host runs itself; a request only moves
// a fixture within the host's level.
static void host_on_request(XrrHost& host, CSE_ALifeDynamicObject* se, u16 gvid, u32 lvid,
                            const Fvector& pos)
{
    const u16 id = u16(se->ID);
    const CLevelGraph* lg = ai().get_level_graph();
    if (!lg || ai().game_graph().vertex(gvid)->level_id() != lg->level_id() || !lg->valid_vertex_id(lvid))
    {
        Msg("![xrRazom][teleport] request for %s(%u) refused: gvid=%u lvid=%u is not on the host's level",
            se->s_name.c_str(), u32(id), u32(gvid), lvid);
        return;
    }
    // Offlined under a seated player, the car would drop its driver and passengers.
    CGameObject* go = smart_cast<CGameObject*>(Level().Objects.net_Find(id));
    CHolderCustom* holder = go ? go->cast_holder_custom() : nullptr;
    CCar* car = holder ? holder->cast_car() : nullptr;
    if (car ? car->HasOccupant() : holder && holder->Engaged())
    {
        Msg("![xrRazom][teleport] request for %s(%u) refused: someone sits in it",
            se->s_name.c_str(), u32(id));
        return;
    }
    host_teleport(host, id, gvid, lvid, pos);
}

static void peer_apply(CSE_ALifeDynamicObject* se, u16 gvid, u32 lvid, const Fvector& pos)
{
    const u16 id = u16(se->ID);
    // Offlined under the local actor ahead of its own change_level, the car would be saved
    // without its driver; this peer's hook carries it instead.
    if (local_actor_holds(id))
    {
        Msg("[xrRazom][teleport] %s(%u) kept: the local actor sits in it", se->s_name.c_str(), u32(id));
        return;
    }
    if (se->m_tGraphID == gvid && se->m_tNodeID == lvid && se->o_Position.similar(pos)) return;
    // Mid-spawn: the CObject is still in the net queue, and teleport_object would offline it.
    if (se->m_bOnline && !Level().Objects.net_Find(id))
    {
        Msg("![xrRazom][teleport] %s(%u) not moved: still spawning", se->s_name.c_str(), u32(id));
        return;
    }
    engine_move(se, gvid, lvid, pos);
    Msg("[xrRazom][teleport] %s(%u) moved to gvid=%u (%.1f,%.1f,%.1f) as on the host",
        se->s_name.c_str(), u32(id), u32(gvid), VPUSH(pos));
}

void xrr_alife_teleport_heal(u16 id, u16 gvid, u32 lvid, const Fvector& pos)
{
    // A teleport moves a fixture far; a resting prop's copies differ by centimetres.
    static constexpr float HEAL_DIST_SQ = 1.f;
    if (!g_pGameLevel || !ai().get_alife() || gvid >= ai().game_graph().header().vertex_count()) return;
    CSE_ALifeDynamicObject* se = fixture_se(id);
    if (!se) return;
    // Live against live: a physic object's saved bones can stand far from its stale o_Position.
    CObject* obj = Level().Objects.net_Find(id);
    if (!obj) return;
    const Fvector& at = obj->Position();
    if (at.distance_to_sqr(pos) < HEAL_DIST_SQ) return;
    Msg("[xrRazom][teleport] %s(%u) stands %.1f m from the host's copy: catching up",
        se->s_name.c_str(), u32(id), at.distance_to(pos));
    peer_apply(se, gvid, lvid, pos);
}

// host is null on the receiving side. Null when the message moves nothing.
static CSE_ALifeDynamicObject* read_teleport(XrrReader& rd, XrrHost* host, u16& gvid, u32& lvid, Fvector& pos)
{
    const u16        id       = rd.r_u16();
    const XrrStrView wire_sec = rd.r_str();
    gvid = rd.r_u16();
    lvid = rd.r_u32();
    pos  = rd.r_vec3();
    if (!rd.good()) return nullptr;

    // A join-flow message also drains at the menu, with no world to move it in.
    if (!g_pGameLevel || !ai().get_alife()) return nullptr;
    // Host mid-load: the request names the level it left.
    if (host && !host->net.is_game_loaded()) return nullptr;
    // Wire-controlled: vertex() does not bounds-check.
    if (gvid >= ai().game_graph().header().vertex_count()) return nullptr;

    char sec[128];
    xrr_copy_strview(sec, wire_sec);
    CSE_ALifeDynamicObject* se = ai().alife().objects().object(id, true);
    if (!se)
    {
        if (host)
            Msg("![xrRazom][teleport] request for %s(%u) refused: the host has no such object", sec, u32(id));
        return nullptr;
    }
    if (xr_strcmp(se->s_name.c_str(), sec) != 0)
    {
        Msg("![xrRazom][teleport] id=%u wire=%s vs local %s — id collision, skipped",
            u32(id), sec, se->s_name.c_str());
        return nullptr;
    }
    if (!xrr_is_world_fixture_se(se)) return nullptr;
    return se;
}

void xrr_handle_alife_teleport(XrrUp& up)
{
    u16 gvid; u32 lvid; Fvector pos;
    if (CSE_ALifeDynamicObject* se = read_teleport(up.rd, &up.host, gvid, lvid, pos))
        host_on_request(up.host, se, gvid, lvid, pos);
}

void xrr_handle_alife_teleport(XrrDown& down)
{
    u16 gvid; u32 lvid; Fvector pos;
    if (CSE_ALifeDynamicObject* se = read_teleport(down.rd, nullptr, gvid, lvid, pos))
        peer_apply(se, gvid, lvid, pos);
}
