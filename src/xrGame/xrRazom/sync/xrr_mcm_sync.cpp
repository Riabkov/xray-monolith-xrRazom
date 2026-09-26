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
    bool      b   = false;
    double    n   = 0.0;
    xr_string s;
};

// Host: the values it authors. Peer: the overlay it received.
xr_map<xr_string, McmValue> s_map;

// Host only: keys touched since the last flush().
xr_set<xr_string> s_pending_upsert;
xr_set<xr_string> s_pending_remove;

// Lua's own number → string form (LUAI_NUMFFORMAT), so a host-side number read
// as a string matches what MCM would have stored via tostring().
xr_string number_to_string(double v)
{
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%.14g", v);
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
bool unchanged(pcstr path, const McmValue& v)
{
    // find(), not operator[]: its default entry (STRING "") would match a new "" value.
    const McmValue* e = find(path);
    if (!e || e->tag != v.tag) return false;
    switch (v.tag)
    {
    case XRR_MCM_TAG_BOOL:   return e->b == v.b;
    case XRR_MCM_TAG_NUMBER: return e->n == v.n;
    default:                 return e->s == v.s;
    }
}

void store(pcstr path, const McmValue& v)
{
    if (unchanged(path, v)) return;
    s_map[xr_string(path)] = v;
    mark_upsert(path);
}

void write_entry(XrrWriter& w, const xr_string& path, const McmValue& v)
{
    w.w_str(path.c_str());
    w.w_u8(v.tag);
    switch (v.tag)
    {
    case XRR_MCM_TAG_BOOL:   w.w_bool(v.b); break;
    case XRR_MCM_TAG_NUMBER: w.w_f64(v.n);  break;
    default:                 w.w_str(v.s.c_str()); break;
    }
}

// False on a malformed entry; the caller stops, the stream being unaligned after it.
bool read_entry(XrrReader& rd, xr_string& path, McmValue& v)
{
    v = McmValue();   // callers reuse one value across the loop
    const XrrStrView p = rd.r_str();
    if (!rd.good()) return false;
    path.assign(p.ptr, p.len);

    v.tag = rd.r_u8();
    switch (v.tag)
    {
    case XRR_MCM_TAG_BOOL:   v.b = rd.r_bool(); break;
    case XRR_MCM_TAG_NUMBER: v.n = rd.r_f64();  break;
    case XRR_MCM_TAG_STRING:
    {
        const XrrStrView s = rd.r_str();
        if (!rd.good()) return false;
        v.s.assign(s.ptr, s.len);
        break;
    }
    default:
        Msg("![xrRazom] mcm overlay: unknown value tag %u for '%s'", u32(v.tag), path.c_str());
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
    for (const auto& p : paths)
    {
        if (!csv.empty()) csv += ",";
        csv += p;
    }
    lua_pushstring(L, csv.c_str());
    xrr_lua_call_safe(L, "OnMcmAuthorityDelta", 1);
}

}   // namespace

// Host: authoring

void XrrMcmSync::set_bool(pcstr path, bool v)
{
    if (!path || !*path) return;
    McmValue e;
    e.tag = XRR_MCM_TAG_BOOL;
    e.b   = v;
    store(path, e);
}

void XrrMcmSync::set_number(pcstr path, double v)
{
    if (!path || !*path) return;
    McmValue e;
    e.tag = XRR_MCM_TAG_NUMBER;
    e.n   = v;
    store(path, e);
}

void XrrMcmSync::set_string(pcstr path, pcstr v)
{
    if (!path || !*path) return;
    McmValue e;
    e.tag = XRR_MCM_TAG_STRING;
    e.s   = v ? v : "";
    store(path, e);
}

void XrrMcmSync::remove(pcstr path)
{
    if (!path || !*path) return;
    const xr_string key(path);
    s_map.erase(key);
    s_pending_upsert.erase(key);
    s_pending_remove.insert(key);
}

void XrrMcmSync::flush()
{
    XrrNetManager* mgr = XrrNetManager::get();
    const bool sendable = mgr && mgr->is_host() && mgr->is_session_active();

    if (sendable && !s_pending_upsert.empty())
    {
        XrrWriter w;
        w.w_u8(XRR_MCM_DELTA);
        w.w_u16(u16(s_pending_upsert.size()));
        for (const auto& path : s_pending_upsert)
        {
            auto it = s_map.find(path);
            if (it != s_map.end()) write_entry(w, it->first, it->second);
        }
        // incl_joining: a peer mid-world-build must get the change too, or it
        // diverges; its handler fills the map without a world.
        mgr->send_rpc_all_incl_joining(XrrMsgType::MCM_AUTHORITY, w.buf);
        Msg("[xrRazom] mcm authority: delta %u keys → peers", (u32)s_pending_upsert.size());
    }

    if (sendable && !s_pending_remove.empty())
    {
        XrrWriter w;
        w.w_u8(XRR_MCM_REMOVE);
        w.w_u16(u16(s_pending_remove.size()));
        for (const auto& path : s_pending_remove)
            w.w_str(path.c_str());
        mgr->send_rpc_all_incl_joining(XrrMsgType::MCM_AUTHORITY, w.buf);
        Msg("[xrRazom] mcm authority: remove %u keys → peers", (u32)s_pending_remove.size());
    }

    // Cleared either way: a peer that joins later gets the map itself.
    s_pending_upsert.clear();
    s_pending_remove.clear();
}

void XrrMcmSync::send_snapshot(HSteamNetConnection conn, u64 netid)
{
    XrrWriter w;
    w.w_u8(XRR_MCM_SNAPSHOT);
    w.w_u16(u16(s_map.size()));
    for (const auto& kv : s_map)
        write_entry(w, kv.first, kv.second);

    XrrRpcDispatcher::send_reliable(conn, XrrMsgType::MCM_AUTHORITY, w.buf);
    Msg("[xrRazom] mcm authority: snapshot %u keys → peer %llu", (u32)s_map.size(), netid);
}

// Peer: inbound

void XrrMcmSync::handle(lua_State* L, XrrReader& rd)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (mgr && mgr->is_host())
    {
        Msg("![xrRazom] mcm overlay: MCM_AUTHORITY reached a host — dropped");
        return;
    }

    const u8 sub = rd.r_u8();
    const u16 n  = rd.r_u16();
    if (!rd.good()) return;

    if (sub == XRR_MCM_SNAPSHOT)
    {
        // Parsed aside and swapped in whole: a truncated snapshot must not
        // leave a prefix of the host's set live.
        xr_map<xr_string, McmValue> fresh;
        xr_string path;
        McmValue  v;
        for (u16 i = 0; i < n; ++i)
        {
            if (!read_entry(rd, path, v))
            {
                Msg("![xrRazom] mcm overlay: snapshot truncated at %u/%u — overlay unchanged",
                    u32(i), u32(n));
                return;
            }
            fresh[path] = v;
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
        McmValue   v;
        for (u16 i = 0; i < n; ++i)
        {
            // Upserts, so a prefix is a correct partial apply; still logged.
            if (!read_entry(rd, path, v))
            {
                Msg("![xrRazom] mcm overlay: delta truncated at %u/%u", u32(i), u32(n));
                break;
            }
            s_map[path] = v;
            changed.push_back(path);
        }
        Msg("[xrRazom] mcm overlay: delta applied, %u keys", (u32)changed.size());
        notify(L, changed);
        return;
    }

    if (sub == XRR_MCM_REMOVE)
    {
        xr_vector<xr_string> changed;
        for (u16 i = 0; i < n; ++i)
        {
            const XrrStrView p = rd.r_str();
            if (!rd.good())
            {
                Msg("![xrRazom] mcm overlay: remove truncated at %u/%u", u32(i), u32(n));
                break;
            }
            xr_string path(p.ptr, p.len);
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
    const McmValue* v = find(path);
    return v ? int(v->tag) : -1;
}

bool XrrMcmSync::overlay_bool(pcstr path)
{
    const McmValue* v = find(path);
    if (!v) return false;
    switch (v->tag)
    {
    case XRR_MCM_TAG_BOOL:   return v->b;
    case XRR_MCM_TAG_NUMBER: return v->n != 0.0;
    default:                 return v->s == "true";
    }
}

double XrrMcmSync::overlay_number(pcstr path)
{
    const McmValue* v = find(path);
    if (!v) return 0.0;
    switch (v->tag)
    {
    case XRR_MCM_TAG_BOOL:   return v->b ? 1.0 : 0.0;
    case XRR_MCM_TAG_NUMBER: return v->n;
    default:                 return atof(v->s.c_str());
    }
}

pcstr XrrMcmSync::overlay_string(pcstr path)
{
    // luabind copies the result into a Lua string, so one static buffer suffices.
    static xr_string out;
    const McmValue* v = find(path);
    if (!v) { out.clear(); return out.c_str(); }
    switch (v->tag)
    {
    case XRR_MCM_TAG_BOOL:   out = v->b ? "true" : "false"; break;
    case XRR_MCM_TAG_NUMBER: out = number_to_string(v->n);  break;
    default:                 out = v->s;                    break;
    }
    return out.c_str();
}

void XrrMcmSync::reset()
{
    s_pending_upsert.clear();
    s_pending_remove.clear();
    if (s_map.empty()) return;

    const u32 n = (u32)s_map.size();
    s_map.clear();
    Msg("[xrRazom] mcm overlay: cleared (session end), %u keys", n);
}
