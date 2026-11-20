#include "stdafx.h"
#include "pch_script.h"
#include "xrr_teleport_sync.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_dispatch_ctx.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lifetime.h"
#include "../core/xrr_settings.h"
#include "Actor.h"
#include "../xrEngine/CameraBase.h"
#include "ai_space.h"
#include "game_graph.h"
#include "ai_object_location.h"

static constexpr u32   TELEPORT_DEDUP_MS   = 1500;  // ignore repeat applies to ~same dest
static constexpr float TELEPORT_DEDUP_DIST = 2.0f;  // metres

// The last teleport applied here, for the dedup.
struct TeleportSessionState
{
    Fvector last_dest{};
    u32     last_ms{ 0 };
};
static XrrPerSession<TeleportSessionState> s_session;

// Wire form — adjacent on purpose, read them as a diff.

void XrrTeleportWire::write(XrrWriter& writer) const
{
    writer.w_vec3(dest);
    writer.w_f32(heading);
    writer.w_u8(has_dir ? 1 : 0);
    writer.w_vec3(origin);
    writer.w_u16(gvid);
    writer.w_f32(radius);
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

    const GameGraph::_GRAPH_ID vertex_count        = ai().game_graph().header().vertex_count();
    const u16                  my_gvid  = actor->ai_location().game_vertex_id();
    if (gvid >= vertex_count || my_gvid >= vertex_count) return;
    if (ai().game_graph().vertex(gvid)->level_id() !=
        ai().game_graph().vertex(my_gvid)->level_id())
        return;

    // radius 0 = the whole level.
    if (radius > 0.f && actor->Position().distance_to(origin) > radius)
        return;

    // Absorbs info-portion re-fires: host and local logic can both reach the effect.
    const u32 now = Device.dwTimeGlobal;
    TeleportSessionState& session = *s_session;
    if (session.last_ms != 0 && (now - session.last_ms) < TELEPORT_DEDUP_MS &&
        session.last_dest.distance_to(dest) < TELEPORT_DEDUP_DIST)
        return;
    session.last_ms   = now;
    session.last_dest = dest;

    // Spreads a stacked party; kept to ±0.5 m so a spot near a level changer
    // is not nudged across it.
    Fmatrix xf = actor->XFORM();
    xf.c.set(dest.x + ::Random.randF(-0.5f, 0.5f), dest.y, dest.z + ::Random.randF(-0.5f, 0.5f));
    actor->ForceTransform(xf);
    if (tp.has_dir)
        actor->cam_Active()->Set(tp.heading, 0.f, 0.f);
    Msg("[xrRazom][tp] applied dest=(%.1f,%.1f,%.1f)", dest.x, dest.y, dest.z);
}

void xrr_teleport_send_all(const Fvector& dest, float heading,
                           bool has_dir, const Fvector& origin, u16 gvid)
{
    XrrHost* host = xrr_host();
    if (!host) return;
    const XrrTeleportWire tp{ dest, heading, has_dir, origin, gvid,
                              float(g_xrr_teleport_radius) };
    // origin is the host's own position, so the radius gate passes for itself.
    xrr_teleport_apply_filtered(tp);
    if (host->net.get_player_manager()->peers().empty()) return;
    XrrWriter writer;
    tp.write(writer);
    host->net.send_rpc_all(XrrMsgType::TELEPORT_ALL, writer.buf);
    Msg("[xrRazom][tp] host TELEPORT_ALL dest=(%.1f,%.1f,%.1f) r=%.0f",
        dest.x, dest.y, dest.z, tp.radius);
}

void xrr_teleport_send_request(XrrNetManager* mgr, const Fvector& dest, float heading,
                               bool has_dir, const Fvector& origin, u16 gvid)
{
    if (mgr->is_host()) return;
    const XrrTeleportWire tp{ dest, heading, has_dir, origin, gvid,
                              float(g_xrr_teleport_radius) };
    XrrWriter writer;
    tp.write(writer);
    mgr->send_to_host_reliable(XrrMsgType::PEER_TELEPORT_REQUEST, writer.buf);
    Msg("[xrRazom][tp] peer PEER_TELEPORT_REQUEST dest=(%.1f,%.1f,%.1f) r=%.0f",
        dest.x, dest.y, dest.z, tp.radius);
}

void xrr_teleport_handle_request(XrrUp& up)
{
    XrrTeleportWire tp;
    if (!tp.read(up.rd)) return;

    // The peer's overlay can lag the host's switch (a console flip pushes nothing).
    if (!xrr_setting(XRR_SET_SYNC_TELEPORT))
    {
        XrrWriter writer;
        tp.write(writer);
        XrrRpcDispatcher::send_reliable(up.conn, XrrMsgType::TELEPORT_ALL, writer.buf);
        Msg("[xrRazom][tp] PEER_TELEPORT_REQUEST: sync teleport is off on the host — requester moves alone");
        return;
    }
    tp.radius = float(g_xrr_teleport_radius);

    xrr_teleport_apply_filtered(tp);

    // The originator is included: it skipped its local move and waits for this echo.
    XrrWriter writer;
    tp.write(writer);
    up.host.net.send_rpc_all(XrrMsgType::TELEPORT_ALL, writer.buf);
}
