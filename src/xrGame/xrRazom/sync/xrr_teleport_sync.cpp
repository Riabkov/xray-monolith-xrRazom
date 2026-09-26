#include "stdafx.h"
#include "pch_script.h"
#include "xrr_teleport_sync.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_settings.h"
#include "Actor.h"
#include "ai_space.h"
#include "game_graph.h"
#include "script_engine.h"
#include "ai_object_location.h"

static constexpr u32   TELEPORT_DEDUP_MS   = 1500;  // ignore repeat applies to ~same dest
static constexpr float TELEPORT_DEDUP_DIST = 2.0f;  // metres

struct TeleportDedup
{
    Fvector dest{};
    u32     ms{ 0 };
};
static TeleportDedup s_dedup;

void xrr_teleport_sync_reset()
{
    s_dedup = TeleportDedup{};
}

// Wire form — adjacent on purpose, read them as a diff.

void XrrTeleportWire::write(XrrWriter& w) const
{
    w.w_vec3(dest);
    w.w_f32(heading);
    w.w_u8(has_dir ? 1 : 0);
    w.w_vec3(origin);
    w.w_u16(gvid);
    w.w_f32(radius);
}

bool XrrTeleportWire::read(XrrReader& rd)
{
    dest    = rd.r_vec3();
    heading = rd.r_f32();
    has_dir = rd.r_u8() != 0;
    origin  = rd.r_vec3();
    gvid    = rd.r_u16();
    radius  = rd.r_f32();
    return rd.good();
}

void xrr_teleport_apply_filtered(const XrrTeleportWire& tp)
{
    const Fvector& dest   = tp.dest;
    const Fvector& origin = tp.origin;
    const u16      gvid   = tp.gvid;
    const float    radius = tp.radius;
    CActor* actor = Actor();
    if (!actor) return;

    const GameGraph::_GRAPH_ID n        = ai().game_graph().header().vertex_count();
    const u16                  my_gvid  = actor->ai_location().game_vertex_id();
    if (gvid >= n || my_gvid >= n) return;
    if (ai().game_graph().vertex(gvid)->level_id() !=
        ai().game_graph().vertex(my_gvid)->level_id())
        return;

    // radius 0 = the whole level.
    if (radius > 0.f && actor->Position().distance_to(origin) > radius)
        return;

    // Absorbs info-portion re-fires: host and local logic can both reach the effect.
    const u32 now = Device.dwTimeGlobal;
    if (s_dedup.ms != 0 && (now - s_dedup.ms) < TELEPORT_DEDUP_MS &&
        s_dedup.dest.distance_to(dest) < TELEPORT_DEDUP_DIST)
        return;
    s_dedup.ms   = now;
    s_dedup.dest = dest;

    lua_State* L = ai().script_engine().lua();
    if (!L) return;
    lua_pushnumber(L, dest.x);
    lua_pushnumber(L, dest.y);
    lua_pushnumber(L, dest.z);
    lua_pushnumber(L, tp.heading);
    lua_pushboolean(L, tp.has_dir ? 1 : 0);
    xrr_lua_call_safe(L, "OnTeleportApply", 5);
}

void xrr_teleport_send_all(XrrNetManager* mgr, const Fvector& dest, float heading,
                           bool has_dir, const Fvector& origin, u16 gvid)
{
    if (!mgr->is_host()) return;
    const XrrTeleportWire tp{ dest, heading, has_dir, origin, gvid,
                              float(g_xrr_teleport_radius) };
    // origin is the host's own position, so the radius gate passes for itself.
    xrr_teleport_apply_filtered(tp);
    if (mgr->get_player_manager()->peers().empty()) return;
    XrrWriter w;
    tp.write(w);
    mgr->send_rpc_all(XrrMsgType::TELEPORT_ALL, w.buf);
    Msg("[xrRazom][tp] host TELEPORT_ALL dest=(%.1f,%.1f,%.1f) r=%.0f",
        dest.x, dest.y, dest.z, tp.radius);
}

void xrr_teleport_send_request(XrrNetManager* mgr, const Fvector& dest, float heading,
                               bool has_dir, const Fvector& origin, u16 gvid)
{
    if (mgr->is_host()) return;
    const XrrTeleportWire tp{ dest, heading, has_dir, origin, gvid,
                              float(g_xrr_teleport_radius) };
    XrrWriter w;
    tp.write(w);
    mgr->send_to_host_reliable(XrrMsgType::PEER_TELEPORT_REQUEST, w.buf);
    Msg("[xrRazom][tp] peer PEER_TELEPORT_REQUEST dest=(%.1f,%.1f,%.1f) r=%.0f",
        dest.x, dest.y, dest.z, tp.radius);
}

void xrr_teleport_handle_request(XrrNetManager* mgr, XrrReader& rd)
{
    if (!mgr->is_host()) return;
    XrrTeleportWire tp;
    if (!tp.read(rd)) return;

    xrr_teleport_apply_filtered(tp);

    // The originator is included: it skipped its local move and waits for this echo.
    XrrWriter w;
    tp.write(w);
    mgr->send_rpc_all(XrrMsgType::TELEPORT_ALL, w.buf);
}
