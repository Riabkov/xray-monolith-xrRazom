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
void write_mark(XrrWriter& writer, const SMapMark& mark)
{
    writer.w_u32(mark.id);
    writer.w_str(mark.level.c_str());
    writer.w_vec3(mark.pos);
    writer.w_u8(mark.icon);
    writer.w_str(mark.text.c_str());
    writer.w_u64(mark.owner);
    writer.w_u32(mark.argb);
}

bool read_mark(XrrReader& rd, SMapMark& mark)
{
    mark.id = rd.r_u32();
    const XrrStrView level = rd.r_str();
    mark.pos = rd.r_vec3();
    mark.icon = rd.r_u8();
    const XrrStrView text = rd.r_str();
    mark.owner = rd.r_u64();
    mark.argb = rd.r_u32();
    if (!rd.good())
        return false;
    mark.level = xr_string(level.ptr, level.len).c_str();
    mark.text.assign(text.ptr, text.len);
    return true;
}

XrrWriter op_writer(XrrMapMarkOp op)
{
    XrrWriter writer;
    writer.w_u8(u8(op));
    return writer;
}

void host_handle_request(const XrrUp& up, XrrMapMarkOp op, const SMapMark& mark)
{
    const u64 from = up.sender;

    // The owner is whoever placed the mark; an edit keeps it.
    CMapMarkManager& marks = MapMarks();
    if (op == XrrMapMarkOp::REMOVE)
        marks.remove(mark.id);
    else if (mark.id == 0)
        marks.add(mark.level, mark.pos, mark.icon, mark.text.c_str(), mark.argb, from);
    else
        marks.change(mark.id, mark.icon, mark.text.c_str(), mark.argb);
}

enum EFocusKind : u8 { FOCUS_NONE, FOCUS_TASK, FOCUS_MARK, FOCUS_OBJECT };

// What a player follows. On the wire the id is the task id, or the mark or object id as text.
struct Focus
{
    u8 kind = FOCUS_NONE;
    shared_str task;
    u32 mark = 0;
    u16 object = 0;
    bool operator==(const Focus& other) const
    {
        return kind == other.kind && task == other.task && mark == other.mark && object == other.object;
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
    Focus focus;
    if ((focus.mark = MapMarks().selected()) != 0)
        focus.kind = FOCUS_MARK;
    else if ((focus.object = MapMarks().selected_object()) != 0)
        focus.kind = FOCUS_OBJECT;
    else if (g_active_task_id.size())
    {
        focus.kind = FOCUS_TASK;
        focus.task = g_active_task_id;
    }
    return focus;
}

XrrWriter focus_writer(u64 owner, const Focus& focus)
{
    string16 id;
    xr_sprintf(id, "%u", focus.kind == FOCUS_OBJECT ? u32(focus.object) : focus.mark);
    XrrWriter writer = op_writer(XrrMapMarkOp::FOCUS);
    writer.w_u64(owner);
    writer.w_u8(focus.kind);
    writer.w_str(focus.kind == FOCUS_MARK || focus.kind == FOCUS_OBJECT ? id : focus.task.c_str());
    return writer;
}

// To one joiner (to), or to every ready peer but `except`.
void host_send_focus(XrrHost& host, u64 owner, const Focus& focus, HSteamNetConnection to,
                     HSteamNetConnection except = k_HSteamNetConnection_Invalid)
{
    XrrWriter writer = focus_writer(owner, focus);
    if (to != k_HSteamNetConnection_Invalid)
        host.net.send_rpc_to_conn(to, XrrMsgType::MAP_MARK, writer.buf);
    else
        host.net.send_rpc_all_except(except, XrrMsgType::MAP_MARK, writer.buf);
}

void send_focus_up(XrrNetManager& net, u64 owner, const Focus& focus)
{
    net.send_to_host_reliable(XrrMsgType::MAP_MARK, focus_writer(owner, focus).buf);
}

void set_focus(u64 owner, const Focus& focus)
{
    if (focus.kind == FOCUS_NONE)
        s_focus.erase(owner);
    else
        s_focus[owner] = focus;
}

const shared_str& focus_spot_type()
{
    static const shared_str type("xrr_focus_location");
    return type;
}

// The target's level and position this frame: a task spot moves with its object.
bool focus_target(const Focus& focus, shared_str& level, Fvector& pos)
{
    if (focus.kind == FOCUS_MARK)
    {
        const SMapMark* mark = MapMarks().get(focus.mark);
        if (!mark)
            return false;
        level = mark->level;
        pos = mark->pos;
        return true;
    }
    if (focus.kind == FOCUS_OBJECT)
        return CMapMarkManager::object_point(focus.object, level, pos);
    CGameTask* task = Level().GameTaskManager().HasGameTask(focus.task, true);
    CMapLocation* ml = task ? task->LinkedMapLocation() : nullptr;
    if (!ml)
        return false;
    level = ml->GetLevelName();
    pos = ml->GetLastPosition();
    return level.size() != 0;
}

// The player's own arrow and selection border already mark it.
bool is_my_target(const Focus& focus, bool mark_hides_task)
{
    if (focus.kind == FOCUS_MARK)
        return focus.mark == MapMarks().selected();
    if (focus.kind == FOCUS_OBJECT)
        return focus.object == MapMarks().selected_object();
    return !mark_hides_task && focus.task == g_active_task_id;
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
        const Focus& focus = s_focus[owner];
        const u32 color = xrr_player_color(owner);
        shared_str level;
        Fvector pos;
        const bool taken = std::any_of(shown.begin(), shown.end(),
                                       [&focus](u64 shown_owner) { return s_focus[shown_owner] == focus; });
        if (!color || taken || is_my_target(focus, mark_hides_task) || !focus_target(focus, level, pos))
            continue;
        shown.push_back(owner);
        arrows.emplace_back(owner, color);

        CPointMapLocation* location = mm.GetPointLocation(CPointMapLocation::eFocus, owner);
        if (!location)
            location = mm.AddPointLocation(focus_spot_type(), CPointMapLocation::eFocus, owner, level, pos);
        else
            location->SetPoint(level, pos);
        location->SetSpotColor(color);
    }
    for (u64 owner : session.shown)
        if (std::find(shown.begin(), shown.end(), owner) == shown.end())
            mm.RemovePointLocation(CPointMapLocation::eFocus, owner);
    session.shown = shown;

    if (arrows == session.arrows)
        return;
    session.arrows = arrows;
    xr_vector<SStickyPointer> entries;
    for (const auto& arrow : arrows)
    {
        SStickyPointer pointer;
        pointer.point_kind = CPointMapLocation::eFocus;
        pointer.point_id = arrow.first;
        pointer.rgb = arrow.second;
        entries.push_back(pointer);
    }
    sticky_pointers::publish(sticky_pointers::eSourceParty, std::move(entries), false);
}

void host_relay_focus(XrrUp& up, const Focus& focus)
{
    const u64 from = up.sender;
    set_focus(from, focus);
    host_send_focus(up.host, from, focus, k_HSteamNetConnection_Invalid, up.conn);
}

bool read_focus(XrrReader& rd, u64& wire_owner, Focus& focus)
{
    wire_owner = rd.r_u64();
    focus.kind = rd.r_u8();
    const XrrStrView id = rd.r_str();
    if (!rd.good() || focus.kind > FOCUS_OBJECT)
        return false;
    const xr_string text(id.ptr, id.len);
    if (focus.kind == FOCUS_MARK)
        focus.mark = strtoul(text.c_str(), nullptr, 10);
    else if (focus.kind == FOCUS_OBJECT)
    {
        const unsigned long object = strtoul(text.c_str(), nullptr, 10);
        if (!object || object >= u16(-1))
            return false;
        focus.object = u16(object);
    }
    else if (focus.kind == FOCUS_TASK)
        focus.task = text.c_str();
    return true;
}

} // namespace

static void host_send_upsert(XrrHost& host, const SMapMark& mark)
{
    XrrWriter writer = op_writer(XrrMapMarkOp::UPSERT);
    write_mark(writer, mark);
    host.net.send_rpc_all(XrrMsgType::MAP_MARK, writer.buf);
}

static void host_send_remove(XrrHost& host, u32 id)
{
    XrrWriter writer = op_writer(XrrMapMarkOp::REMOVE);
    writer.w_u32(id);
    host.net.send_rpc_all(XrrMsgType::MAP_MARK, writer.buf);
}

void xrr_map_mark_send_snapshot(XrrNetManager* mgr, HSteamNetConnection conn)
{
    const CMapMarkManager& marks = MapMarks();
    XrrWriter writer = op_writer(XrrMapMarkOp::SNAPSHOT);
    writer.w_u32(marks.next_id());
    writer.w_u16(u16(marks.marks().size()));
    for (const auto& it : marks.marks())
        write_mark(writer, it.second);
    mgr->send_rpc_to_conn(conn, XrrMsgType::MAP_MARK, writer.buf);
}

// A new mark goes up with id 0.
static void peer_send_request(XrrPeer& peer, const SMapMark& mark, bool remove)
{
    XrrWriter writer = op_writer(remove ? XrrMapMarkOp::REMOVE : XrrMapMarkOp::UPSERT);
    if (remove)
        writer.w_u32(mark.id);
    else
    {
        SMapMark req = mark;
        req.owner = 0;
        write_mark(writer, req);
    }
    peer.net.send_to_host_reliable(XrrMsgType::MAP_MARK, writer.buf);
}

void xrr_map_mark_receive(XrrUp& up)
{
    XrrReader& rd = up.rd;
    const XrrMapMarkOp op = XrrMapMarkOp(rd.r_u8());
    SMapMark mark;
    switch (op)
    {
    case XrrMapMarkOp::UPSERT:
        if (!read_mark(rd, mark))
            return;
        break;
    case XrrMapMarkOp::REMOVE:
        mark.id = rd.r_u32();
        if (!rd.good())
            return;
        break;
    case XrrMapMarkOp::FOCUS:
    {
        u64 wire_owner;
        Focus focus;
        if (read_focus(rd, wire_owner, focus))
            host_relay_focus(up, focus);
        return;
    }
    default:
        Msg("![xrRazom][MapMark] unknown op %u", u32(op));
        return;
    }

    host_handle_request(up, op, mark);
}

void xrr_map_mark_receive(XrrDown& down)
{
    XrrReader& rd = down.rd;
    const XrrMapMarkOp op = XrrMapMarkOp(rd.r_u8());
    switch (op)
    {
    case XrrMapMarkOp::UPSERT:
    {
        SMapMark mark;
        if (!read_mark(rd, mark))
            return;
        MapMarks().apply_upsert(mark);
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
        for (SMapMark& record : board)
            if (!read_mark(rd, record))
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
        Focus focus;
        if (read_focus(rd, wire_owner, focus) && wire_owner != down.peer.net.get_my_snetid())
            set_focus(wire_owner, focus);
        return;
    }
    default:
        Msg("![xrRazom][MapMark] unknown op %u", u32(op));
        return;
    }
}

bool xrr_map_mark_forward(const SMapMark& mark, bool remove)
{
    XrrPeer* peer = xrr_peer();
    // Before the join completes the peer is still in its own world, whose board is its own.
    if (!peer || !peer->net.is_join_complete())
        return false;
    peer_send_request(*peer, mark, remove);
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

void xrr_on_map_mark_applied(const SMapMark& mark, bool removed)
{
    XrrHost* host = xrr_host();
    if (!host)
        return;
    if (removed)
        host_send_remove(*host, mark.id);
    else
        host_send_upsert(*host, mark);
}
