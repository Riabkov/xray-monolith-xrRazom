#include "stdafx.h"
#include "pch_script.h"
#include "xrr_mcm_sync.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "Level.h"
#include <cstdio>

namespace
{

struct McmValue
{
    u8        tag = XRR_MCM_TAG_STRING;
    bool      flag   = false;
    double    number   = 0.0;
    xr_string text;
};

// Host: the values it authors. Peer: the overlay it received.
xr_map<xr_string, McmValue> s_map;

// Host only: keys touched since the last flush().
xr_set<xr_string> s_pending_upsert;
xr_set<xr_string> s_pending_remove;

// Lua's own number → string form (LUAI_NUMFFORMAT), so a host-side number read
// as a string matches what MCM would have stored via tostring().
xr_string number_to_string(double value)
{
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%.14g", value);
    return xr_string(buf);
}

const McmValue* find(pcstr path)
{
    if (!path || !*path) return nullptr;
    auto it = s_map.find(xr_string(path));
    return it == s_map.end() ? nullptr : &it->second;
}

void mark_upsert(pcstr path)
{
    s_pending_upsert.insert(xr_string(path));
    s_pending_remove.erase(xr_string(path));
}

// The host re-pushes its whole set on every level load; only a real change is sent.
bool unchanged(pcstr path, const McmValue& value)
{
    // find(), not operator[]: its default entry (STRING "") would match a new "" value.
    const McmValue* stored = find(path);
    if (!stored || stored->tag != value.tag) return false;
    switch (value.tag)
    {
    case XRR_MCM_TAG_BOOL:   return stored->flag == value.flag;
    case XRR_MCM_TAG_NUMBER: return stored->number == value.number;
    default:                 return stored->text == value.text;
    }
}

void store(pcstr path, const McmValue& value)
{
    if (unchanged(path, value)) return;
    s_map[xr_string(path)] = value;
    mark_upsert(path);
}

void write_entry(XrrWriter& writer, const xr_string& path, const McmValue& value)
{
    writer.w_str(path.c_str());
    writer.w_u8(value.tag);
    switch (value.tag)
    {
    case XRR_MCM_TAG_BOOL:   writer.w_bool(value.flag); break;
    case XRR_MCM_TAG_NUMBER: writer.w_f64(value.number);  break;
    default:                 writer.w_str(value.text.c_str()); break;
    }
}

// False on a malformed entry; the caller stops, the stream being unaligned after it.
bool read_entry(XrrReader& rd, xr_string& path, McmValue& value)
{
    value = McmValue();   // callers reuse one value across the loop
    const XrrStrView path_view = rd.r_str();
    if (!rd.good()) return false;
    path.assign(path_view.ptr, path_view.len);

    value.tag = rd.r_u8();
    switch (value.tag)
    {
    case XRR_MCM_TAG_BOOL:   value.flag = rd.r_bool(); break;
    case XRR_MCM_TAG_NUMBER: value.number = rd.r_f64();  break;
    case XRR_MCM_TAG_STRING:
    {
        const XrrStrView text_view = rd.r_str();
        if (!rd.good()) return false;
        value.text.assign(text_view.ptr, text_view.len);
        break;
    }
    default:
        Msg("![xrRazom] mcm overlay: unknown value tag %u for '%s'", u32(value.tag), path.c_str());
        return false;
    }
    return rd.good();
}

// Gated on the join gate, not just a world: a delta can land mid-Phase-A, when
// mod settings callbacks must not fire yet.
void notify(lua_State* L, const xr_vector<xr_string>& paths)
{
    if (!L || paths.empty() || !g_pGameLevel) return;
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_game_loaded()) return;

    xr_string csv;
    for (const auto& path : paths)
    {
        if (!csv.empty()) csv += ",";
        csv += path;
    }
    lua_pushstring(L, csv.c_str());
    xrr_lua_call_safe(L, "OnMcmAuthorityDelta", 1);
}

}   // namespace

// Host: authoring

void XrrMcmSync::set_bool(pcstr path, bool value)
{
    if (!path || !*path) return;
    McmValue entry;
    entry.tag = XRR_MCM_TAG_BOOL;
    entry.flag   = value;
    store(path, entry);
}

void XrrMcmSync::set_number(pcstr path, double value)
{
    if (!path || !*path) return;
    McmValue entry;
    entry.tag = XRR_MCM_TAG_NUMBER;
    entry.number   = value;
    store(path, entry);
}

void XrrMcmSync::set_string(pcstr path, pcstr value)
{
    if (!path || !*path) return;
    McmValue entry;
    entry.tag = XRR_MCM_TAG_STRING;
    entry.text   = value ? value : "";
    store(path, entry);
}

void XrrMcmSync::remove(pcstr path)
{
    if (!path || !*path) return;
    const xr_string key(path);
    s_map.erase(key);
    s_pending_upsert.erase(key);
    s_pending_remove.insert(key);
}

static void host_send_pending(XrrHost& host)
{
    if (!s_pending_upsert.empty())
    {
        XrrWriter writer;
        writer.w_u8(XRR_MCM_DELTA);
        writer.w_u16(u16(s_pending_upsert.size()));
        for (const auto& path : s_pending_upsert)
        {
            auto it = s_map.find(path);
            if (it != s_map.end()) write_entry(writer, it->first, it->second);
        }
        // incl_joining: a peer mid-world-build must get the change too, or it
        // diverges; its handler fills the map without a world.
        host.net.send_rpc_all_incl_joining(XrrMsgType::MCM_AUTHORITY, writer.buf);
        Msg("[xrRazom] mcm authority: delta %u keys → peers", (u32)s_pending_upsert.size());
    }

    if (!s_pending_remove.empty())
    {
        XrrWriter writer;
        writer.w_u8(XRR_MCM_REMOVE);
        writer.w_u16(u16(s_pending_remove.size()));
        for (const auto& path : s_pending_remove)
            writer.w_str(path.c_str());
        host.net.send_rpc_all_incl_joining(XrrMsgType::MCM_AUTHORITY, writer.buf);
        Msg("[xrRazom] mcm authority: remove %u keys → peers", (u32)s_pending_remove.size());
    }
}

void XrrMcmSync::flush()
{
    if (XrrHost* host = xrr_host()) host_send_pending(*host);

    // Cleared either way: a peer that joins later gets the map itself.
    s_pending_upsert.clear();
    s_pending_remove.clear();
}

void XrrMcmSync::send_snapshot(HSteamNetConnection conn, u64 netid)
{
    XrrWriter writer;
    writer.w_u8(XRR_MCM_SNAPSHOT);
    writer.w_u16(u16(s_map.size()));
    for (const auto& kv : s_map)
        write_entry(writer, kv.first, kv.second);

    XrrRpcDispatcher::send_reliable(conn, XrrMsgType::MCM_AUTHORITY, writer.buf);
    Msg("[xrRazom] mcm authority: snapshot %u keys → peer %llu", (u32)s_map.size(), netid);
}

// Peer: inbound

void XrrMcmSync::handle(lua_State* L, XrrReader& rd)
{
    const u8 sub = rd.r_u8();
    const u16 count  = rd.r_u16();
    if (!rd.good()) return;

    if (sub == XRR_MCM_SNAPSHOT)
    {
        // Parsed aside and swapped in whole: a truncated snapshot must not
        // leave a prefix of the host's set live.
        xr_map<xr_string, McmValue> fresh;
        xr_string path;
        McmValue  value;
        for (u16 i = 0; i < count; ++i)
        {
            if (!read_entry(rd, path, value))
            {
                Msg("![xrRazom] mcm overlay: snapshot truncated at %u/%u — overlay unchanged",
                    u32(i), u32(count));
                return;
            }
            fresh[path] = value;
        }
        s_map.swap(fresh);
        // No callbacks: this arrives at the main menu, before the game VM exists.
        Msg("[xrRazom] mcm overlay: snapshot applied, %u keys", (u32)s_map.size());
        return;
    }

    if (sub == XRR_MCM_DELTA)
    {
        xr_vector<xr_string> changed;
        xr_string  path;
        McmValue   value;
        for (u16 i = 0; i < count; ++i)
        {
            // Upserts, so a prefix is a correct partial apply; still logged.
            if (!read_entry(rd, path, value))
            {
                Msg("![xrRazom] mcm overlay: delta truncated at %u/%u", u32(i), u32(count));
                break;
            }
            s_map[path] = value;
            changed.push_back(path);
        }
        Msg("[xrRazom] mcm overlay: delta applied, %u keys", (u32)changed.size());
        notify(L, changed);
        return;
    }

    if (sub == XRR_MCM_REMOVE)
    {
        xr_vector<xr_string> changed;
        for (u16 i = 0; i < count; ++i)
        {
            const XrrStrView path_view = rd.r_str();
            if (!rd.good())
            {
                Msg("![xrRazom] mcm overlay: remove truncated at %u/%u", u32(i), u32(count));
                break;
            }
            xr_string path(path_view.ptr, path_view.len);
            if (s_map.erase(path) > 0) changed.push_back(path);
        }
        Msg("[xrRazom] mcm overlay: remove applied, %u keys", (u32)changed.size());
        notify(L, changed);
        return;
    }

    Msg("![xrRazom] mcm overlay: unknown MCM_AUTHORITY sub-action %u", u32(sub));
}

// Peer: overlay read path

int XrrMcmSync::overlay_tag(pcstr path)
{
    const McmValue* value = find(path);
    return value ? int(value->tag) : -1;
}

bool XrrMcmSync::overlay_bool(pcstr path)
{
    const McmValue* value = find(path);
    if (!value) return false;
    switch (value->tag)
    {
    case XRR_MCM_TAG_BOOL:   return value->flag;
    case XRR_MCM_TAG_NUMBER: return value->number != 0.0;
    default:                 return value->text == "true";
    }
}

double XrrMcmSync::overlay_number(pcstr path)
{
    const McmValue* value = find(path);
    if (!value) return 0.0;
    switch (value->tag)
    {
    case XRR_MCM_TAG_BOOL:   return value->flag ? 1.0 : 0.0;
    case XRR_MCM_TAG_NUMBER: return value->number;
    default:                 return atof(value->text.c_str());
    }
}

pcstr XrrMcmSync::overlay_string(pcstr path)
{
    // luabind copies the result into a Lua string, so one static buffer suffices.
    static xr_string out;
    const McmValue* value = find(path);
    if (!value) { out.clear(); return out.c_str(); }
    switch (value->tag)
    {
    case XRR_MCM_TAG_BOOL:   out = value->flag ? "true" : "false"; break;
    case XRR_MCM_TAG_NUMBER: out = number_to_string(value->number);  break;
    default:                 out = value->text;                    break;
    }
    return out.c_str();
}

void XrrMcmSync::end_session()
{
    s_pending_upsert.clear();
    s_pending_remove.clear();
    if (s_map.empty()) return;

    const u32 key_count = (u32)s_map.size();
    s_map.clear();
    Msg("[xrRazom] mcm overlay: cleared (session end), %u keys", key_count);
}
