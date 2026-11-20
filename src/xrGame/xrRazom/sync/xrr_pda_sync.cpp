#include "stdafx.h"
#include "xrr_pda_sync.h"
#include "xrr_pda_detail.h"
#include "xrr_news_i18n.h"
#include "../net/xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_section_placement.h"
#include "Level.h"
#include "map_manager.h"
#include "map_location.h"
#include <string>
#include <unordered_map>

// PDA sync coordinator: lifecycle, Lua-seam dispatch and per-tick routing into
// the per-family spot modules.

namespace XrrPdaSync
{
namespace
{
    // Set while applying a remote delta, so the seam hooks do not echo it back.
    thread_local bool tl_in_remote_apply = false;

    // Process-lifetime: every boot's scripts register the same types again.
    std::unordered_map<std::string, SpotFamily> s_registered;
}

void register_spot_type(pcstr spot_type, SpotFamily family)
{
    if (!spot_type || !*spot_type) return;
    auto res = s_registered.emplace(spot_type, family);
    if (res.second)
        Msg("[xrRazom][PDA] spot type '%s' registered (family %u)", spot_type, u32(family));
    else if (res.first->second != family)
    {
        Msg("![xrRazom][PDA] spot type '%s' re-registered: family %u -> %u",
            spot_type, u32(res.first->second), u32(family));
        res.first->second = family;
    }
}

bool spot_registered_as(pcstr spot_type, SpotFamily family)
{
    if (!spot_type || s_registered.empty()) return false;
    auto it = s_registered.find(spot_type);
    return it != s_registered.end() && it->second == family;
}

void registered_spot_types(SpotFamily family, xr_vector<shared_str>& out)
{
    for (const auto& kv : s_registered)
        if (kv.second == family) out.emplace_back(kv.first.c_str());
}

RemoteApplyScope::RemoteApplyScope()  { tl_in_remote_apply = true;  }
RemoteApplyScope::~RemoteApplyScope() { tl_in_remote_apply = false; }

// Lifecycle

void on_session_start(bool as_host)
{
    Msg("[xrRazom][PDA] session start as_host=%d", as_host ? 1 : 0);
}

void on_session_end()
{
    detail::stash_peer_clear();
    Msg("[xrRazom][PDA] session end");
}

void on_world_reload()
{
    Msg("[xrRazom][PDA] world reload — spot tracking cleared");
}

void update(XrrPeer& peer)
{
    const u32 now = Device.dwTimeGlobal;
    detail::role_tick(peer, now);
    detail::stash_tick(peer);
}

// Lua-seam hooks

void on_lua_spot_added(u16 id, pcstr spot_type, pcstr hint, bool serializable)
{
    if (tl_in_remote_apply) return;

    XrrHost* host = xrr_host();
    if (!host) return;

    if (is_sterrain_spot(spot_type)) { detail::sterrain_host_added(*host, id, spot_type, hint); return; }
    if (is_role_spot(spot_type))     { detail::role_host_added(*host, id, spot_type);     return; }
    if (is_stash_spot(spot_type))    { detail::stash_host_added(*host, id, spot_type, hint); return; }
}

static void host_spot_removed(XrrHost& host, u16 id, pcstr spot_type)
{
    if (is_sterrain_spot(spot_type)) { detail::sterrain_host_removed(host, id, spot_type); return; }
    if (is_role_spot(spot_type))     { detail::role_host_removed(host, id, spot_type);     return; }
    if (is_stash_spot(spot_type))    { detail::stash_host_removed(host, id, spot_type);    return; }
}

static void peer_spot_removed(XrrPeer& peer, u16 id, pcstr spot_type)
{
    if (is_stash_spot(spot_type))
        detail::stash_peer_removed(peer, id, spot_type);
}

void on_lua_spot_removed(u16 id, pcstr spot_type)
{
    if (tl_in_remote_apply) return;

    if (XrrHost* host = xrr_host())
        host_spot_removed(*host, id, spot_type);
    else if (XrrPeer* peer = xrr_peer())
        peer_spot_removed(*peer, id, spot_type);
}

void on_lua_spot_hint_changed(u16 id, pcstr spot_type, pcstr hint)
{
    if (tl_in_remote_apply) return;

    // Vanilla smart terrains and squads call this every update. The family hooks look the
    // id up in their own sent-spot caches before touching the string.
    XrrHost* host = xrr_host();
    if (!host || !host->net.has_active_peers()) return;
    if (!spot_type || !*spot_type) return;

    detail::sterrain_host_hint(*host, id, spot_type, hint);
    detail::stash_host_hint(*host, id, spot_type, hint);
}

void recv_delta_spot_hint(u32 host_id, pcstr spot_type, pcstr hint)
{
    if (!g_pGameLevel) return;
    if (!spot_type || !*spot_type) return;

    const u16 id = static_cast<u16>(host_id);
    CMapLocation* ml = Level().MapManager().GetMapLocation(shared_str(spot_type), id);
    if (!ml)
    {
        if (!detail::stash_parked_hint(host_id, spot_type, hint))
            Msg("[xrRazom][PDA] hint for srv=%u spot=%s dropped: no such spot here", host_id, spot_type);
        return;
    }
    ml->SetHint(hint ? hint : "");
}

void on_entity_died(u16 id)
{
    if (XrrPeer* peer = xrr_peer())
        detail::role_peer_entity_died(*peer, id);
}

// Outbound sends

// MAP_SPOT_DELTA's leading action byte; must match the reader's MAP_SPOT_* values.
namespace {
    constexpr u8 ACT_ROLE_ADD        = 0x01;
    constexpr u8 ACT_ROLE_REMOVE     = 0x02;
    // 0x03 / 0x04: retired faction add/remove, reserved.
    constexpr u8 ACT_STERRAIN_ADD    = 0x05;
    constexpr u8 ACT_STERRAIN_REMOVE = 0x06;
    constexpr u8 ACT_STASH_ADD       = 0x07;
    constexpr u8 ACT_STASH_REMOVE    = 0x08;
    constexpr u8 ACT_SPOT_HINT       = 0x09;
}

void send_sterrain_add(XrrHost& host, u32 server_id, pcstr spot_type,
                       const xr_vector<XrrNewsPart>& hint_parts)
{
    if (!host.net.has_active_peers()) return;
    Msg("[xrRazom][PDA] send STERRAIN_ADD srv=%u spot=%s hint_parts=%u",
        server_id, spot_type ? spot_type : "", (u32)hint_parts.size());
    XrrWriter writer;
    writer.w_u8(ACT_STERRAIN_ADD);
    writer.w_u32(server_id);
    writer.w_str(spot_type ? spot_type : "");
    XrrNewsI18n::write_parts(writer, hint_parts);
    host.net.send_rpc_all(XrrMsgType::MAP_SPOT_DELTA, writer.buf);
}

void send_sterrain_remove(XrrHost& host, u32 server_id, pcstr spot_type)
{
    if (!host.net.has_active_peers()) return;
    Msg("[xrRazom][PDA] send STERRAIN_REMOVE srv=%u spot=%s", server_id, spot_type ? spot_type : "");
    XrrWriter writer;
    writer.w_u8(ACT_STERRAIN_REMOVE);
    writer.w_u32(server_id);
    writer.w_str(spot_type ? spot_type : "");
    host.net.send_rpc_all(XrrMsgType::MAP_SPOT_DELTA, writer.buf);
}

void send_role_add(XrrHost& host, u32 server_id, pcstr spot_type)
{
    if (!host.net.has_active_peers()) return;
    Msg("[xrRazom][PDA] send ROLE_ADD srv=%u spot=%s", server_id, spot_type ? spot_type : "");
    XrrWriter writer;
    writer.w_u8(ACT_ROLE_ADD);
    writer.w_u32(server_id);
    writer.w_str(spot_type ? spot_type : "");
    host.net.send_rpc_all(XrrMsgType::MAP_SPOT_DELTA, writer.buf);
}

void send_role_remove(XrrHost& host, u32 server_id, pcstr spot_type)
{
    if (!host.net.has_active_peers()) return;
    Msg("[xrRazom][PDA] send ROLE_REMOVE srv=%u spot=%s", server_id, spot_type ? spot_type : "");
    XrrWriter writer;
    writer.w_u8(ACT_ROLE_REMOVE);
    writer.w_u32(server_id);
    writer.w_str(spot_type ? spot_type : "");
    host.net.send_rpc_all(XrrMsgType::MAP_SPOT_DELTA, writer.buf);
}

void send_stash_add(XrrHost& host, u32 server_id, pcstr spot_type, pcstr section,
                    float x, float y, float z, u32 lvid, u16 gvid,
                    const xr_vector<XrrNewsPart>& hint_parts)
{
    if (!host.net.has_active_peers()) return;
    Msg("[xrRazom][PDA] send STASH_ADD srv=%u spot=%s section=%s hint_parts=%u",
        server_id, spot_type ? spot_type : "", section ? section : "",
        (u32)hint_parts.size());
    XrrWriter writer;
    writer.w_u8(ACT_STASH_ADD);
    writer.w_u32(server_id);
    writer.w_str(spot_type ? spot_type : "");
    XrrSectionPlacement place;
    place.section = xrr_str_view(section);
    place.pos.set(x, y, z);
    place.lvid = lvid;
    place.gvid = gvid;
    place.write(writer);
    XrrNewsI18n::write_parts(writer, hint_parts);
    host.net.send_rpc_all(XrrMsgType::MAP_SPOT_DELTA, writer.buf);
}

void send_stash_remove(XrrHost& host, u32 server_id, pcstr spot_type, pcstr item_section)
{
    if (!host.net.has_active_peers()) return;
    Msg("[xrRazom][PDA] send STASH_REMOVE srv=%u spot=%s item=%s",
        server_id, spot_type ? spot_type : "", item_section ? item_section : "");
    XrrWriter writer;
    writer.w_u8(ACT_STASH_REMOVE);
    writer.w_u32(server_id);
    writer.w_str(spot_type ? spot_type : "");
    writer.w_str(item_section ? item_section : "");
    host.net.send_rpc_all(XrrMsgType::MAP_SPOT_DELTA, writer.buf);
}

void send_spot_hint(XrrHost& host, u32 server_id, pcstr spot_type,
                    const xr_vector<XrrNewsPart>& hint_parts)
{
    if (!host.net.has_active_peers()) return;
    XrrWriter writer;
    writer.w_u8(ACT_SPOT_HINT);
    writer.w_u32(server_id);
    writer.w_str(spot_type ? spot_type : "");
    XrrNewsI18n::write_parts(writer, hint_parts);
    host.net.send_rpc_all(XrrMsgType::MAP_SPOT_DELTA, writer.buf);
}

void detail::send_peer_stash_remove_up(XrrNetManager& net, u32 host_id, pcstr spot_type)
{
    Msg("[xrRazom][PDA] send PEER_STASH_REMOVE host_id=%u spot=%s", host_id, spot_type ? spot_type : "");
    XrrWriter writer;
    writer.w_u8(ACT_STASH_REMOVE);
    writer.w_u32(host_id);
    writer.w_str(spot_type ? spot_type : "");
    writer.w_str("");
    net.send_to_host_reliable(XrrMsgType::MAP_SPOT_DELTA, writer.buf);
}

void send_peer_stash_remove(u32 host_id, pcstr spot_type)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host()) return;
    detail::send_peer_stash_remove_up(*mgr, host_id, spot_type);
}

void send_peer_stash_deploy(pcstr section, float x, float y, float z,
                            u32 lvid, u16 gvid, pcstr hint,
                            pcstr spot_type, pcstr item_section)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host()) return;
    Msg("[xrRazom][PDA] send PEER_STASH_DEPLOY section=%s spot=%s item=%s pos=(%.1f,%.1f,%.1f) lvid=%u",
        section ? section : "", spot_type ? spot_type : "",
        item_section ? item_section : "", x, y, z, lvid);
    XrrWriter writer;
    XrrSectionPlacement place;
    place.section = xrr_str_view(section);
    place.pos.set(x, y, z);
    place.lvid = lvid;
    place.gvid = gvid;
    place.write(writer);
    writer.w_str(hint ? hint : "");
    writer.w_str(spot_type ? spot_type : "treasure");
    writer.w_str(item_section ? item_section : "");
    mgr->send_to_host_reliable(XrrMsgType::PEER_STASH_DEPLOY, writer.buf);
}

}  // namespace XrrPdaSync

// Engine-bridge shims

void xrr_on_lua_spot_added(u16 id, pcstr spot_type, pcstr hint, bool serializable)
{ XrrPdaSync::on_lua_spot_added(id, spot_type, hint, serializable); }

void xrr_on_lua_spot_removed(u16 id, pcstr spot_type)
{ XrrPdaSync::on_lua_spot_removed(id, spot_type); }

void xrr_on_lua_spot_hint_changed(u16 id, pcstr spot_type, pcstr hint)
{ XrrPdaSync::on_lua_spot_hint_changed(id, spot_type, hint); }
