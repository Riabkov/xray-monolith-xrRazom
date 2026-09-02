#include "stdafx.h"
#include "pch_script.h"
#include "xrr_teleport_sync.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"     // XrrMsgType
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_settings.h"    // g_xrr_teleport_radius
#include "Actor.h"
#include "ai_space.h"
#include "game_graph.h"
#include "script_engine.h"
#include "ai_object_location.h"

static constexpr u32   TELEPORT_DEDUP_MS   = 1500;  // ignore repeat applies to ~same dest
static constexpr float TELEPORT_DEDUP_DIST = 2.0f;  // metres

// Dedup state: destination and time_global() of the last applied teleport.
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

static void write_teleport_payload(XrrWriter& w, const Fvector& dest, float heading,
                                   bool has_dir, const Fvector& origin, u16 gvid, float radius)
{
    w.w_f32(dest.x); w.w_f32(dest.y); w.w_f32(dest.z);
    w.w_f32(heading);
    w.w_u8(has_dir ? 1 : 0);
    w.w_f32(origin.x); w.w_f32(origin.y); w.w_f32(origin.z);
    w.w_u16(gvid);
    w.w_f32(radius);
}

void xrr_teleport_apply_filtered(const Fvector& dest, float heading,
                                 bool has_dir, const Fvector& origin, u16 gvid, float radius)
{
    CActor* actor = Actor();
    if (!actor) return;

    // Same-level guard: dest gvid's level must match the local actor's level.
    const GameGraph::_GRAPH_ID n        = ai().game_graph().header().vertex_count();
    const u16                  my_gvid  = actor->ai_location().game_vertex_id();
    if (gvid >= n || my_gvid >= n) return;
    if (ai().game_graph().vertex(gvid)->level_id() !=
        ai().game_graph().vertex(my_gvid)->level_id())
        return;

    // Radius guard (0 = whole level → always in range).
    if (radius > 0.f && actor->Position().distance_to(origin) > radius)
        return;

    // Dedup: absorb info-portion-driven re-fires of the same teleport so a
    // player isn't yanked twice (host + own logic both reaching the effect).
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
    lua_pushnumber(L, heading);
    lua_pushboolean(L, has_dir ? 1 : 0);
    xrr_lua_call_safe(L, "OnTeleportApply", 5);
}

void xrr_teleport_send_all(XrrNetManager* mgr, const Fvector& dest, float heading,
                           bool has_dir, const Fvector& origin, u16 gvid)
{
    if (!mgr->is_host()) return;
    // Party-follow radius in metres (0 = whole level). Carried in the wire so
    // behaviour follows the initiator's setting, not the recipient's.
    const float radius = float(g_xrr_teleport_radius);
    // Host sits at `origin` (its own pre-teleport pos) → applies to itself.
    xrr_teleport_apply_filtered(dest, heading, has_dir, origin, gvid, radius);
    if (mgr->get_player_manager()->peers().empty()) return;
    XrrWriter w;
    write_teleport_payload(w, dest, heading, has_dir, origin, gvid, radius);
    mgr->send_rpc_all(XrrMsgType::TELEPORT_ALL, w.buf);
    Msg("[xrRazom][tp] host TELEPORT_ALL dest=(%.1f,%.1f,%.1f) r=%.0f",
        dest.x, dest.y, dest.z, radius);
}

void xrr_teleport_send_request(XrrNetManager* mgr, const Fvector& dest, float heading,
                               bool has_dir, const Fvector& origin, u16 gvid)
{
    if (mgr->is_host()) return;  // host path is xrr_teleport_send_all
    const float radius = float(g_xrr_teleport_radius);
    XrrWriter w;
    write_teleport_payload(w, dest, heading, has_dir, origin, gvid, radius);
    mgr->send_to_host_reliable(XrrMsgType::PEER_TELEPORT_REQUEST, w.buf);
    Msg("[xrRazom][tp] peer PEER_TELEPORT_REQUEST dest=(%.1f,%.1f,%.1f) r=%.0f",
        dest.x, dest.y, dest.z, radius);
}

void xrr_teleport_handle_request(XrrNetManager* mgr, XrrReader& rd)
{
    if (!mgr->is_host()) return;
    Fvector dest, origin;
    dest.x   = rd.r_f32(); dest.y   = rd.r_f32(); dest.z   = rd.r_f32();
    const float heading  = rd.r_f32();
    const bool  has_dir  = rd.r_u8() != 0;
    origin.x = rd.r_f32(); origin.y = rd.r_f32(); origin.z = rd.r_f32();
    const u16   gvid     = rd.r_u16();
    const float radius   = rd.r_f32();

    // Apply to host-self using the originator's radius (carried in the wire).
    xrr_teleport_apply_filtered(dest, heading, has_dir, origin, gvid, radius);

    // Re-broadcast verbatim to all peers, incl. originator (it suppressed its
    // local move and relies on this echo; dest dist 0 ≤ radius → it applies).
    XrrWriter w;
    write_teleport_payload(w, dest, heading, has_dir, origin, gvid, radius);
    mgr->send_rpc_all(XrrMsgType::TELEPORT_ALL, w.buf);
}
