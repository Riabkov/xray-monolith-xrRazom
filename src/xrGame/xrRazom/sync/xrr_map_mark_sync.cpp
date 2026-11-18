#include "stdafx.h"
#include "pch_script.h"

#include "xrr_map_mark_sync.h"

#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_lifetime.h"
#include "../core/xrr_roles.h"
#include "../net/xrr_dispatch_ctx.h"
#include "../net/xrr_net_manager.h"
#include "../player/xrr_player_manager.h"
#include "../player/xrr_player_roster.h"

#include "Level.h"
#include "GameTaskDefs.h"
#include "GameTaskManager.h"
#include "GameTask.h"
#include "map_manager.h"
#include "map_location.h"
#include "map_marks.h"
#include "map_sticky_pointers.h"

namespace {

// The owner is written by the host only; a peer's request carries 0 there.
void write_mark(XrrWriter& w, const SMapMark& m)
{
    w.w_u32(m.id);
    w.w_str(m.level.c_str());
    w.w_vec3(m.pos);
    w.w_u8(m.icon);
    w.w_str(m.text.c_str());
    w.w_u64(m.owner);
    w.w_u32(m.argb);
}

bool read_mark(XrrReader& rd, SMapMark& m)
{
    m.id = rd.r_u32();
    const XrrStrView level = rd.r_str();
    m.pos = rd.r_vec3();
    m.icon = rd.r_u8();
    const XrrStrView text = rd.r_str();
    m.owner = rd.r_u64();
    m.argb = rd.r_u32();
    if (!rd.good())
        return false;
    m.level = xr_string(level.ptr, level.len).c_str();
    m.text.assign(text.ptr, text.len);
    return true;
}

XrrWriter op_writer(XrrMapMarkOp op)
{
    XrrWriter w;
    w.w_u8(u8(op));
    return w;
}

void host_handle_request(const XrrUp& c, XrrMapMarkOp op, const SMapMark& m)
{
    const u64 from = c.sender;

    // The owner is whoever placed the mark; an edit keeps it.
    CMapMarkManager& marks = MapMarks();
    if (op == XrrMapMarkOp::REMOVE)
        marks.remove(m.id);
    else if (m.id == 0)
        marks.add(m.level, m.pos, m.icon, m.text.c_str(), m.argb, from);
    else
        marks.change(m.id, m.icon, m.text.c_str(), m.argb);
}

enum EFocusKind : u8 { FOCUS_NONE, FOCUS_TASK, FOCUS_MARK, FOCUS_OBJECT };

// What a player follows. On the wire the id is the task id, or the mark or object id as text.
struct Focus
{
    u8 kind = FOCUS_NONE;
    shared_str task;
    u32 mark = 0;
    u16 object = 0;
    bool operator==(const Focus& o) const
    {
        return kind == o.kind && task == o.task && mark == o.mark && object == o.object;
    }
};

// The other players' focus, by owner (0 = host). Not declared: a peer clears it at a level
// end and every role at a session end, each in its step.
xr_map<u64, Focus> s_focus;

struct MapFocusSessionState
{
    // Owners with a marker on the map, and the arrows last published as (owner, colour).
    xr_vector<u64> shown;
    xr_vector<std::pair<u64, u32>> arrows;
};
XrrPerSession<MapFocusSessionState> s_session;

// A world entry re-announces this player's focus: the last-sent value dies with the level.
struct MapFocusLevelState
{
    Focus sent;
    bool sent_valid = false;
};
XrrPerLevel<MapFocusLevelState> s_level;

shared_str s_seen_task;
u32 s_seen_mark = 0;
u16 s_seen_object = 0;

// Main thread: the game thread, which also writes g_active_task_id, is joined before the
// main thread's frame update.
Focus my_focus()
{
    Focus f;
    if ((f.mark = MapMarks().selected()) != 0)
        f.kind = FOCUS_MARK;
    else if ((f.object = MapMarks().selected_object()) != 0)
        f.kind = FOCUS_OBJECT;
    else if (g_active_task_id.size())
    {
        f.kind = FOCUS_TASK;
        f.task = g_active_task_id;
    }
    return f;
}

XrrWriter focus_writer(u64 owner, const Focus& f)
{
    string16 id;
    xr_sprintf(id, "%u", f.kind == FOCUS_OBJECT ? u32(f.object) : f.mark);
    XrrWriter w = op_writer(XrrMapMarkOp::FOCUS);
    w.w_u64(owner);
    w.w_u8(f.kind);
    w.w_str(f.kind == FOCUS_MARK || f.kind == FOCUS_OBJECT ? id : f.task.c_str());
    return w;
}

// To one joiner (to), or to every ready peer but `except`.
void host_send_focus(XrrHost& host, u64 owner, const Focus& f, HSteamNetConnection to,
                     HSteamNetConnection except = k_HSteamNetConnection_Invalid)
{
    XrrWriter w = focus_writer(owner, f);
    if (to != k_HSteamNetConnection_Invalid)
        host.net.send_rpc_to_conn(to, XrrMsgType::MAP_MARK, w.buf);
    else
        host.net.send_rpc_all_except(except, XrrMsgType::MAP_MARK, w.buf);
}

void send_focus_up(XrrNetManager& net, u64 owner, const Focus& f)
{
    net.send_to_host_reliable(XrrMsgType::MAP_MARK, focus_writer(owner, f).buf);
}

void set_focus(u64 owner, const Focus& f)
{
    if (f.kind == FOCUS_NONE)
        s_focus.erase(owner);
    else
        s_focus[owner] = f;
}

const shared_str& focus_spot_type()
{
    static const shared_str type("xrr_focus_location");
    return type;
}

// The target's level and position this frame: a task spot moves with its object.
bool focus_target(const Focus& f, shared_str& level, Fvector& pos)
{
    if (f.kind == FOCUS_MARK)
    {
        const SMapMark* m = MapMarks().get(f.mark);
        if (!m)
            return false;
        level = m->level;
        pos = m->pos;
        return true;
    }
    if (f.kind == FOCUS_OBJECT)
        return CMapMarkManager::object_point(f.object, level, pos);
    CGameTask* t = Level().GameTaskManager().HasGameTask(f.task, true);
    CMapLocation* ml = t ? t->LinkedMapLocation() : nullptr;
    if (!ml)
        return false;
    level = ml->GetLevelName();
    pos = ml->GetLastPosition();
    return level.size() != 0;
}

// The player's own arrow and selection border already mark it.
bool is_my_target(const Focus& f, bool mark_hides_task)
{
    if (f.kind == FOCUS_MARK)
        return f.mark == MapMarks().selected();
    if (f.kind == FOCUS_OBJECT)
        return f.object == MapMarks().selected_object();
    return !mark_hides_task && f.task == g_active_task_id;
}

// One marker per other player, on its target: the selection frame and an arrow in its
// colour. Two players on one target share one marker, the lower palette index's.
void update_markers()
{
    MapFocusSessionState& session = *s_session;
    if (s_focus.empty() && session.shown.empty())
        return;

    static xr_vector<std::pair<u8, u64>> order;
    static xr_vector<u64> shown;
    static xr_vector<std::pair<u64, u32>> arrows;
    order.clear();
    shown.clear();
    arrows.clear();
    for (const auto& kv : s_focus)
        order.emplace_back(xrr_player_palette_index(kv.first), kv.first);
    std::sort(order.begin(), order.end());

    CMapManager& mm = Level().MapManager();
    const bool mark_hides_task = MapMarks().hides_active_task();
    for (const auto& it : order)
    {
        const u64 owner = it.second;
        const Focus& f = s_focus[owner];
        const u32 color = xrr_player_color(owner);
        shared_str level;
        Fvector pos;
        const bool taken = std::any_of(shown.begin(), shown.end(),
                                       [&f](u64 o) { return s_focus[o] == f; });
        if (!color || taken || is_my_target(f, mark_hides_task) || !focus_target(f, level, pos))
            continue;
        shown.push_back(owner);
        arrows.emplace_back(owner, color);

        CPointMapLocation* l = mm.GetPointLocation(CPointMapLocation::eFocus, owner);
        if (!l)
            l = mm.AddPointLocation(focus_spot_type(), CPointMapLocation::eFocus, owner, level, pos);
        else
            l->SetPoint(level, pos);
        l->SetSpotColor(color);
    }
    for (u64 owner : session.shown)
        if (std::find(shown.begin(), shown.end(), owner) == shown.end())
            mm.RemovePointLocation(CPointMapLocation::eFocus, owner);
    session.shown = shown;

    if (arrows == session.arrows)
        return;
    session.arrows = arrows;
    xr_vector<SStickyPointer> entries;
    for (const auto& a : arrows)
    {
        SStickyPointer p;
        p.point_kind = CPointMapLocation::eFocus;
        p.point_id = a.first;
        p.rgb = a.second;
        entries.push_back(p);
    }
    sticky_pointers::publish(sticky_pointers::eSourceParty, std::move(entries), false);
}

void host_relay_focus(XrrUp& c, const Focus& f)
{
    const u64 from = c.sender;
    set_focus(from, f);
    host_send_focus(c.host, from, f, k_HSteamNetConnection_Invalid, c.conn);
}

bool read_focus(XrrReader& rd, u64& wire_owner, Focus& f)
{
    wire_owner = rd.r_u64();
    f.kind = rd.r_u8();
    const XrrStrView id = rd.r_str();
    if (!rd.good() || f.kind > FOCUS_OBJECT)
        return false;
    const xr_string text(id.ptr, id.len);
    if (f.kind == FOCUS_MARK)
        f.mark = strtoul(text.c_str(), nullptr, 10);
    else if (f.kind == FOCUS_OBJECT)
    {
        const unsigned long object = strtoul(text.c_str(), nullptr, 10);
        if (!object || object >= u16(-1))
            return false;
        f.object = u16(object);
    }
    else if (f.kind == FOCUS_TASK)
        f.task = text.c_str();
    return true;
}

} // namespace

static void host_send_upsert(XrrHost& host, const SMapMark& m)
{
    XrrWriter w = op_writer(XrrMapMarkOp::UPSERT);
    write_mark(w, m);
    host.net.send_rpc_all(XrrMsgType::MAP_MARK, w.buf);
}

static void host_send_remove(XrrHost& host, u32 id)
{
    XrrWriter w = op_writer(XrrMapMarkOp::REMOVE);
    w.w_u32(id);
    host.net.send_rpc_all(XrrMsgType::MAP_MARK, w.buf);
}

void xrr_map_mark_send_snapshot(XrrNetManager* mgr, HSteamNetConnection conn)
{
    const CMapMarkManager& marks = MapMarks();
    XrrWriter w = op_writer(XrrMapMarkOp::SNAPSHOT);
    w.w_u32(marks.next_id());
    w.w_u16(u16(marks.marks().size()));
    for (const auto& it : marks.marks())
        write_mark(w, it.second);
    mgr->send_rpc_to_conn(conn, XrrMsgType::MAP_MARK, w.buf);
}

// A new mark goes up with id 0.
static void peer_send_request(XrrPeer& peer, const SMapMark& m, bool remove)
{
    XrrWriter w = op_writer(remove ? XrrMapMarkOp::REMOVE : XrrMapMarkOp::UPSERT);
    if (remove)
        w.w_u32(m.id);
    else
    {
        SMapMark req = m;
        req.owner = 0;
        write_mark(w, req);
    }
    peer.net.send_to_host_reliable(XrrMsgType::MAP_MARK, w.buf);
}

void xrr_map_mark_receive(XrrUp& c)
{
    XrrReader& rd = c.rd;
    const XrrMapMarkOp op = XrrMapMarkOp(rd.r_u8());
    SMapMark m;
    switch (op)
    {
    case XrrMapMarkOp::UPSERT:
        if (!read_mark(rd, m))
            return;
        break;
    case XrrMapMarkOp::REMOVE:
        m.id = rd.r_u32();
        if (!rd.good())
            return;
        break;
    case XrrMapMarkOp::FOCUS:
    {
        u64 wire_owner;
        Focus f;
        if (read_focus(rd, wire_owner, f))
            host_relay_focus(c, f);
        return;
    }
    default:
        Msg("![xrRazom][MapMark] unknown op %u", u32(op));
        return;
    }

    host_handle_request(c, op, m);
}

void xrr_map_mark_receive(XrrDown& c)
{
    XrrReader& rd = c.rd;
    const XrrMapMarkOp op = XrrMapMarkOp(rd.r_u8());
    switch (op)
    {
    case XrrMapMarkOp::UPSERT:
    {
        SMapMark m;
        if (!read_mark(rd, m))
            return;
        MapMarks().apply_upsert(m);
        return;
    }
    case XrrMapMarkOp::REMOVE:
    {
        const u32 id = rd.r_u32();
        if (!rd.good())
            return;
        MapMarks().apply_remove(id);
        return;
    }
    case XrrMapMarkOp::SNAPSHOT:
    {
        const u32 next_id = rd.r_u32();
        const u16 count = rd.r_u16();
        if (!rd.good() || count > CMapMarkManager::max_marks)
        {
            Msg("![xrRazom][MapMark] SNAPSHOT dropped: count %u", u32(count));
            return;
        }
        xr_vector<SMapMark> board(count);
        for (SMapMark& b : board)
            if (!read_mark(rd, b))
            {
                Msg("![xrRazom][MapMark] SNAPSHOT dropped: malformed record");
                return;
            }
        MapMarks().apply_snapshot(next_id, board);
        return;
    }
    case XrrMapMarkOp::FOCUS:
    {
        u64 wire_owner;
        Focus f;
        if (read_focus(rd, wire_owner, f) && wire_owner != c.peer.net.get_my_snetid())
            set_focus(wire_owner, f);
        return;
    }
    default:
        Msg("![xrRazom][MapMark] unknown op %u", u32(op));
        return;
    }
}

bool xrr_map_mark_forward(const SMapMark& m, bool remove)
{
    XrrPeer* peer = xrr_peer();
    // Before the join completes the peer is still in its own world, whose board is its own.
    if (!peer || !peer->net.is_join_complete())
        return false;
    peer_send_request(*peer, m, remove);
    return true;
}

// True with this player's focus when it differs from the last one sent.
static bool take_changed_focus(Focus& mine)
{
    const u32 mark = MapMarks().selected();
    const u16 object = MapMarks().selected_object();
    MapFocusLevelState& level = *s_level;
    if (!level.sent_valid || g_active_task_id != s_seen_task || mark != s_seen_mark || object != s_seen_object)
    {
        s_seen_task = g_active_task_id;
        s_seen_mark = mark;
        s_seen_object = object;
        mine = my_focus();
        if (!level.sent_valid || !(mine == level.sent))
        {
            level.sent = mine;
            level.sent_valid = true;
            return true;
        }
    }
    return false;
}

void xrr_map_focus_host_update(XrrHost& host)
{
    if (!g_pGameLevel)
        return;
    Focus mine;
    if (take_changed_focus(mine))
        host_send_focus(host, 0, mine, k_HSteamNetConnection_Invalid);
    update_markers();
}

void xrr_map_focus_peer_update(XrrPeer& peer)
{
    if (!g_pGameLevel)
        return;
    if (!peer.net.is_join_complete())
        return;
    Focus mine;
    if (take_changed_focus(mine))
        send_focus_up(peer.net, 0, mine);
    update_markers();
}

void xrr_map_focus_send_join(XrrNetManager* mgr, HSteamNetConnection conn)
{
    if (XrrHost* host = xrr_host())
    {
        host_send_focus(*host, 0, my_focus(), conn);
        for (const auto& kv : s_focus)
            host_send_focus(*host, kv.first, kv.second, conn);
        return;
    }
    send_focus_up(*mgr, 0, my_focus());
    for (const auto& kv : s_focus)
        send_focus_up(*mgr, kv.first, kv.second);
}

void xrr_map_focus_on_peer_left(XrrNetManager* mgr, u64 netid)
{
    if (!s_focus.count(netid))
        return;
    set_focus(netid, Focus());
    if (XrrHost* host = xrr_host())
        host_send_focus(*host, netid, Focus(), k_HSteamNetConnection_Invalid);
    else
        send_focus_up(*mgr, netid, Focus());
}

// A peer missed every FOCUS sent while it loaded; the host's join set rebuilds the table.
void xrr_map_focus_end_level()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (mgr && !mgr->is_host())
        s_focus.clear();
}

void xrr_map_focus_end_session()
{
    s_focus.clear();
    if (g_pGameLevel)
        for (u64 owner : s_session->shown)
            Level().MapManager().RemovePointLocation(CPointMapLocation::eFocus, owner);
    sticky_pointers::publish(sticky_pointers::eSourceParty, {}, false);
}

void xrr_on_map_mark_applied(const SMapMark& m, bool removed)
{
    XrrHost* host = xrr_host();
    if (!host)
        return;
    if (removed)
        host_send_remove(*host, m.id);
    else
        host_send_upsert(*host, m);
}
