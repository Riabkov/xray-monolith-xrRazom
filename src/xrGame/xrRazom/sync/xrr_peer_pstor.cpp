#include "stdafx.h"
#include "pch_script.h"
#include "xrr_peer_pstor.h"
#include "xrr_peer_mdata.h"
#include "xrr_pstor_serialize.h"
#include "xrr_pstor_essentials.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_world_entry.h"
#include "../player/xrr_player_manager.h"
#include "../player/xrr_peer_db.h"
#include "../core/xrr_lua_call.h"
#include "../ai/xrr_ai_broadcast.h"
#include "xrr_pstor_types.h"
#include <map>
#include <set>
#include <cstring>

namespace
{

constexpr u32 REPORT_PERIOD_MS = 5000;

// The reporter stays disarmed until the join RESTORE seeds s_baseline: a fresh
// VM's first diff would otherwise read as a mass delete.
bool s_armed = false;
u32  s_next_report_ms = 0;
u32  s_restore_applied = 0;
std::map<xr_string, xr_vector<u8>> s_baseline;

// The host's last delivery per task-id key. Its fields are host-owned: capture
// skips them, and merge-apply removes the ones the host dropped since.
std::map<xr_string, xr_vector<u8>> s_host_baseline;

using ByteMap = XrrPstorByteMap;

// Top-level field set of a serialized table value

struct FieldKey
{
    bool      is_num{ false };
    double    num{ 0 };
    xr_string str;
    bool operator<(const FieldKey& o) const
    {
        if (is_num != o.is_num) return is_num < o.is_num;
        return is_num ? num < o.num : str < o.str;
    }
};

bool parse_top_fields(const xr_vector<u8>& bytes, std::set<FieldKey>& out)
{
    XrrReader rd(bytes.data(), bytes.size());
    if (rd.r_u8() != PSTOR_TABLE) return false;
    const u16 n = rd.r_u16();
    for (u16 i = 0; i < n && rd.good(); ++i)
    {
        FieldKey f;
        const u8 kt = rd.r_u8();
        if (kt == PSTOR_STRING)
        {
            XrrStrView s = rd.r_str();
            f.str.assign(s.ptr, s.len);
        }
        else if (kt == PSTOR_NUMBER)
        {
            const u64 bits = rd.r_u64();
            f.is_num = true;
            std::memcpy(&f.num, &bits, 8);
        }
        else return false;
        if (!pstor_skip_value(rd)) return false;
        out.insert(std::move(f));
    }
    return rd.good();
}

bool stack_field_key(lua_State* L, int idx, FieldKey& f)
{
    const int t = lua_type(L, idx);
    if (t == LUA_TSTRING)
    {
        size_t n = 0;
        const char* s = lua_tolstring(L, idx, &n);
        f.is_num = false;
        f.str.assign(s, n);
        return true;
    }
    if (t == LUA_TNUMBER)
    {
        f.is_num = true;
        f.num = lua_tonumber(L, idx);
        return true;
    }
    return false;
}

void push_live_pstor_value(lua_State* L, const char* key, size_t klen)
{
    if (!xrr_lua_collect_table(L, "xrr_get_actor_pstor", "PeerPstor: live pstor"))
    {
        lua_pushnil(L);
        return;
    }
    lua_pushlstring(L, key, klen);
    lua_rawget(L, -2);
    lua_remove(L, -2);
}

std::set<FieldKey> host_fields_for(const xr_string& key)
{
    std::set<FieldKey> out;
    auto it = s_host_baseline.find(key);
    if (it != s_host_baseline.end())
        parse_top_fields(it->second, out);
    return out;
}

// A task-id key whose task is gone stops being captured, so the ordinary diff
// DELETEs the host's copy too.
std::set<xr_string> live_task_ids(lua_State* L)
{
    std::set<xr_string> out;
    lua_getglobal(L, "task_manager");
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return out; }
    lua_getfield(L, -1, "get_task_manager");
    if (!lua_isfunction(L, -1)) { lua_pop(L, 2); return out; }
    if (!xrr_lua_pcall(L, 0, 1, nullptr)) { lua_pop(L, 1); return out; }
    if (!lua_isnil(L, -1))
    {
        lua_getfield(L, -1, "task_info");
        if (lua_istable(L, -1))
        {
            lua_pushnil(L);
            while (lua_next(L, -2) != 0)
            {
                if (lua_isstring(L, -2))
                {
                    size_t n = 0;
                    const char* s = lua_tolstring(L, -2, &n);
                    out.emplace(s, n);
                }
                lua_pop(L, 1);
            }
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 2);
    return out;
}

// Pushes a table of only the own fields of the value at -1: a host-named field
// needs no capture, the host wins on redelivery.
u32 push_own_fields(lua_State* L, const xr_string& key)
{
    const std::set<FieldKey> host = host_fields_for(key);
    lua_newtable(L);                    // value, own
    u32 n = 0;
    lua_pushnil(L);
    while (lua_next(L, -3) != 0)        // iterate value
    {
        FieldKey f;
        if (stack_field_key(L, -2, f) && !host.count(f))
        {
            lua_pushvalue(L, -2);
            lua_pushvalue(L, -2);
            // stack: value, own, k, v, kcopy, vcopy — own sits at -5
            lua_rawset(L, -5);          // own[k] = v
            ++n;
        }
        lua_pop(L, 1);
    }
    return n;
}

// A key over the value cap keeps its previous baseline bytes, not a delete.
bool snapshot_capturable(lua_State* L, ByteMap& out, u32& over_cap)
{
    if (!xrr_lua_collect_table(L, "xrr_get_actor_pstor", "PeerPstor: xrr_get_actor_pstor()"))
        return false;

    const std::set<xr_string> live_tasks = live_task_ids(L);

    // A repeatable task's finished instance must not leave a stale host-owned
    // field set for the next instance's merge.
    for (auto it = s_host_baseline.begin(); it != s_host_baseline.end(); )
    {
        const xr_string& k = it->first;
        if (XrrPstorEssentials::is_task_id_key(k.c_str(), k.size()))
        {
            const size_t bl = XrrPstorEssentials::task_id_base_len(k.c_str(), k.size());
            if (!live_tasks.count(xr_string(k.c_str(), bl)))
            {
                it = s_host_baseline.erase(it);
                continue;
            }
        }
        ++it;
    }

    lua_pushnil(L);
    while (lua_next(L, -2) != 0)
    {
        if (lua_isstring(L, -2))
        {
            size_t klen = 0;
            const char* key = lua_tolstring(L, -2, &klen);
            const int vt = lua_type(L, -1);
            bool whole = false, own_only = false;
            if (vt != LUA_TFUNCTION && vt != LUA_TUSERDATA && vt != LUA_TTHREAD && klen > 0)
            {
                if (!XrrPstorEssentials::is_essential(key, klen))
                    whole = true;
                else if (vt == LUA_TTABLE
                         && XrrPstorEssentials::is_task_id_key(key, klen))
                {
                    const size_t bl = XrrPstorEssentials::task_id_base_len(key, klen);
                    own_only = live_tasks.count(xr_string(key, bl)) != 0;
                    // dead task → neither captured nor carried: DELETE by diff
                }
            }
            if (whole || own_only)
            {
                xr_string k(key, klen);
                if (klen > XRR_PEER_PSTOR_KEY_MAX || out.size() >= XRR_PEER_PSTOR_COUNT_MAX)
                {
                    ++over_cap;
                }
                else
                {
                    u32 own_n = 1;
                    if (own_only)
                        own_n = push_own_fields(L, k);  // value, own
                    if (own_n == 0)
                    {
                        lua_pop(L, 1);  // empty own-table: nothing peer-authored
                    }
                    else
                    {
                        XrrWriter w;
                        pstor_write_value(w, L, -1, 3);
                        if (own_only) lua_pop(L, 1);    // own-table
                        if (w.buf.size() > XRR_PEER_PSTOR_VALUE_MAX)
                        {
                            ++over_cap;
                            auto prev = s_baseline.find(k);
                            if (prev != s_baseline.end())
                                out.emplace(std::move(k), prev->second);
                        }
                        else
                            out.emplace(std::move(k), std::move(w.buf));
                    }
                }
            }
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);  // pstor table
    return true;
}

void flush_restore_chunk(HSteamNetConnection conn, XrrWriter& w, u16& count, u32& chunks)
{
    if (count == 0) return;
    pstor_patch_u16(w.buf, 1, count);
    XrrRpcDispatcher::send_reliable(conn, XrrMsgType::PEER_PSTOR, w.buf);
    w.buf.clear();
    w.w_u8(XRR_PSTOR_RESTORE);
    w.w_u16(0);
    count = 0;
    ++chunks;
}

void report(XrrNetManager* mgr, lua_State* L, pcstr reason)
{
    ByteMap now;
    u32 over_cap = 0;
    if (!snapshot_capturable(L, now, over_cap))
        return;

    XrrWriter w;
    w.w_u8(XRR_PSTOR_DELTA);
    w.w_u16(0);
    u16 count = 0;
    u32 changed = 0, deleted = 0, bytes = 0;

    for (const auto& kv : now)
    {
        auto it = s_baseline.find(kv.first);
        if (it != s_baseline.end() && it->second == kv.second) continue;
        w.w_str(kv.first.c_str());
        w.w_u16(static_cast<u16>(kv.second.size()));
        w.buf.insert(w.buf.end(), kv.second.begin(), kv.second.end());
        bytes += static_cast<u32>(kv.second.size());
        ++changed; ++count;
        if (w.buf.size() > XRR_BULK_CHUNK_BYTES - 256)
            xrr_pstor_send_delta_chunk(mgr, w, count, XRR_PSTOR_DELTA);
    }
    for (const auto& kv : s_baseline)
    {
        if (now.count(kv.first)) continue;
        w.w_str(kv.first.c_str());
        w.w_u16(0);
        ++deleted; ++count;
        if (w.buf.size() > XRR_BULK_CHUNK_BYTES - 256)
            xrr_pstor_send_delta_chunk(mgr, w, count, XRR_PSTOR_DELTA);
    }
    xrr_pstor_send_delta_chunk(mgr, w, count, XRR_PSTOR_DELTA);

    if (changed || deleted || over_cap)
        Msg("[xrRazom][PeerPstor] report(%s): %u keys, %u deleted (%u B)%s",
            reason, changed, deleted, bytes, over_cap ? " — some keys over cap, dropped" : "");
    if (over_cap)
        Msg("![xrRazom][PeerPstor] %u key(s) over cap at capture — not reported", over_cap);

    s_baseline = std::move(now);
}

void handle_delta(XrrNetManager* mgr, XrrReader& rd, HSteamNetConnection sender)
{
    PeerPlayerData* pd = xrr_peer_data_for_conn(mgr, sender);
    if (!pd) return;

    const XrrPstorCaps caps{ XRR_PEER_PSTOR_KEY_MAX, XRR_PEER_PSTOR_VALUE_MAX,
                             XRR_PEER_PSTOR_COUNT_MAX, XRR_PEER_PSTOR_TOTAL_MAX };
    const XrrPstorStoreStats st =
        xrr_pstor_store_delta_entries(rd, pd->pstor, caps, pd->nickname.c_str(), "PeerPstor");
    if (st.stored || st.erased)
        Msg("[xrRazom][PeerPstor] %s: stored %u keys, %u deleted (%u held)",
            pd->nickname.c_str(), st.stored, st.erased, static_cast<u32>(pd->pstor.size()));
}

// Overlays the peer's own task-id fields onto the already-applied host value,
// leaving host-named fields alone.
bool apply_own_overlay(lua_State* L, const char* key, size_t klen, XrrReader& rd)
{
    push_live_pstor_value(L, key, klen);
    if (!lua_istable(L, -1))
    {
        lua_pop(L, 1);
        return pstor_apply_actor_var(L, key, klen, rd);
    }
    pstor_read_value(rd, L);            // live, own
    if (!lua_istable(L, -1))
    {
        lua_pop(L, 2);
        return false;
    }
    lua_pushnil(L);
    while (lua_next(L, -2) != 0)        // iterate own
    {
        lua_pushvalue(L, -2);
        lua_rawget(L, -5);              // live[k]
        const bool host_has = !lua_isnil(L, -1);
        lua_pop(L, 1);
        if (!host_has)
        {
            lua_pushvalue(L, -2);
            lua_pushvalue(L, -2);
            // stack: live, own, k, v, kcopy, vcopy — live sits at -6
            lua_rawset(L, -6);          // live[k] = v (own-only field survives)
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 2);                      // own, live (mutated in place)
    return true;
}

void handle_restore(XrrReader& rd, lua_State* L)
{
    const u16 count = rd.r_u16();
    if (count == 0)
    {
        s_armed = true;
        s_next_report_ms = 0;
        Msg("[xrRazom][PeerPstor] restore: applied %u keys — reporter armed", s_restore_applied);
        s_restore_applied = 0;
        return;
    }

    for (u16 i = 0; i < count && rd.good(); ++i)
    {
        XrrStrView key = rd.r_str();
        const u16 len = rd.r_u16();
        if (!rd.good() || key.len == 0 || len == 0) return;

        xr_vector<u8> value(len);
        rd.r_raw(value.data(), len);
        if (!rd.good()) return;

        // Applied keys only: an unapplied one (no actor yet) would diff as a
        // delete and erase the host's stored copy.
        XrrReader vr(value.data(), static_cast<u32>(value.size()));
        const bool task_key = XrrPstorEssentials::is_task_id_key(key.ptr, key.len);
        const bool applied = L && (task_key
            ? apply_own_overlay(L, key.ptr, key.len, vr)
            : pstor_apply_actor_var(L, key.ptr, key.len, vr));
        if (applied)
        {
            ++s_restore_applied;
            s_baseline[xr_string(key.ptr, key.len)] = std::move(value);
        }
    }
}

} // namespace

// Public entry points

void xrr_pstor_send_delta_chunk(XrrNetManager* mgr, XrrWriter& w, u16& count, u8 sub)
{
    if (count == 0) return;
    pstor_patch_u16(w.buf, 1, count);
    mgr->send_to_host_reliable(XrrMsgType::PEER_PSTOR, w.buf);
    w.buf.clear();
    w.w_u8(sub);
    w.w_u16(0);
    count = 0;
}

XrrPstorStoreStats xrr_pstor_store_delta_entries(XrrReader& rd, XrrPstorByteMap& map,
                                                 const XrrPstorCaps& caps, pcstr who, pcstr tag)
{
    XrrPstorStoreStats st;
    const u16 count = rd.r_u16();
    for (u16 i = 0; i < count && rd.good(); ++i)
    {
        XrrStrView key = rd.r_str();
        const u16 len = rd.r_u16();
        if (!rd.good() || key.len == 0 || key.len > caps.key_max || len > caps.value_max)
        {
            Msg("![xrRazom][%s] %s: malformed entry (key=%u len=%u) — chunk dropped",
                tag, who, key.len, len);
            return st;
        }
        xr_string k(key.ptr, key.len);
        if (len == 0)
        {
            st.erased += map.erase(k) ? 1 : 0;
            continue;
        }
        xr_vector<u8> value(len);
        rd.r_raw(value.data(), len);
        if (!rd.good()) return st;

        if (!map.count(k) && map.size() >= caps.count_max)
        {
            Msg("![xrRazom][%s] %s: key '%s' over count cap — dropped", tag, who, k.c_str());
            continue;
        }
        u32 total = static_cast<u32>(len);
        for (const auto& kv : map)
            if (kv.first != k) total += static_cast<u32>(kv.second.size());
        if (total > caps.total_max)
        {
            Msg("![xrRazom][%s] %s: key '%s' over bucket cap — dropped", tag, who, k.c_str());
            continue;
        }
        map[std::move(k)] = std::move(value);
        ++st.stored;
    }
    return st;
}

void xrr_peer_pstor_tick(XrrNetManager* mgr, lua_State* L)
{
    if (!mgr || mgr->is_host() || !s_armed || !L) return;
    const u32 now = Device.dwTimeGlobal;
    if (now < s_next_report_ms) return;
    s_next_report_ms = now + REPORT_PERIOD_MS;
    report(mgr, L, "tick");
}

void xrr_peer_pstor_flush(XrrNetManager* mgr, lua_State* L, pcstr reason)
{
    if (!mgr || mgr->is_host() || !s_armed || !L) return;
    report(mgr, L, reason);
}

void xrr_peer_pstor_on_level_change(lua_State* L)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host()) return;
    xrr_peer_pstor_flush(mgr, L, "level change");
    xrr_peer_mdata_on_level_change(mgr, L);
    s_armed = false;
    s_baseline.clear();
    s_host_baseline.clear();
    s_restore_applied = 0;
}

bool xrr_pstor_apply_host_value(lua_State* L, const char* key, size_t klen, XrrReader& rd)
{
    XrrNetManager* mgr = XrrNetManager::get();
    const bool merge_key = mgr && !mgr->is_host() && L
        && XrrPstorEssentials::is_task_id_key(key, klen)
        && rd.p < rd.end && *rd.p == PSTOR_TABLE;
    if (!merge_key)
        return pstor_apply_actor_var(L, key, klen, rd);

    const u8* val_begin = rd.p;
    push_live_pstor_value(L, key, klen);
    if (!lua_istable(L, -1))
    {
        lua_pop(L, 1);
        const bool ok = pstor_apply_actor_var(L, key, klen, rd);
        if (ok)
            s_host_baseline[xr_string(key, klen)].assign(val_begin, rd.p);
        return ok;
    }

    const xr_string k(key, klen);
    const std::set<FieldKey> prev_fields = host_fields_for(k);

    pstor_read_value(rd, L);            // live, incoming
    u32 host_n = 0, dropped_n = 0, own_kept = 0;
    std::set<FieldKey> incoming_fields;
    lua_pushnil(L);
    while (lua_next(L, -2) != 0)        // iterate incoming
    {
        FieldKey f;
        if (stack_field_key(L, -2, f))
        {
            incoming_fields.insert(std::move(f));
            lua_pushvalue(L, -2);
            lua_pushvalue(L, -2);
            // stack: live, incoming, k, v, kcopy, vcopy — live sits at -6
            lua_rawset(L, -6);          // live[k] = v (host field wins)
            ++host_n;
        }
        lua_pop(L, 1);
    }
    // In the previous delivery but not this one: the host deleted them.
    for (const FieldKey& f : prev_fields)
    {
        if (incoming_fields.count(f)) continue;
        if (f.is_num) lua_pushnumber(L, f.num);
        else          lua_pushlstring(L, f.str.c_str(), f.str.size());
        lua_pushnil(L);
        lua_rawset(L, -4);              // live at -4 under k, nil
        ++dropped_n;
    }
    lua_pushnil(L);
    while (lua_next(L, -3) != 0)        // iterate live (under incoming)
    {
        FieldKey f;
        if (stack_field_key(L, -2, f) && !incoming_fields.count(f))
            ++own_kept;
        lua_pop(L, 1);
    }
    lua_pop(L, 2);                      // incoming, live (mutated in place)

    s_host_baseline[k].assign(val_begin, rd.p);
    Msg("[xrRazom][PeerPstor] task '%s' merged: %u host fields, %u own kept%s",
        k.c_str(), host_n, own_kept,
        dropped_n ? " (host dropped fields removed)" : "");
    return true;
}

void xrr_peer_pstor_handle(XrrReader& rd, HSteamNetConnection sender, lua_State* L)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    const u8 sub = rd.r_u8();
    if (!rd.good()) return;

    if (sub == XRR_PSTOR_DELTA && mgr->is_host())
        handle_delta(mgr, rd, sender);
    else if (sub == XRR_PSTOR_RESTORE && !mgr->is_host())
        handle_restore(rd, L);
    else if (sub == XRR_PSTOR_MDATA && mgr->is_host())
        xrr_peer_mdata_handle(mgr, rd, sender);
    else if (sub == XRR_PSTOR_SNAPSHOT_END && !mgr->is_host())
        Msg("[xrRazom] SNAPSHOT_END received — actor snapshot complete");
}

void xrr_peer_pstor_send_restore(HSteamNetConnection conn, u64 netid)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;
    const xr_string nick = mgr->get_player_manager()->peer_nickname(netid);
    const PeerPlayerData* pd = mgr->peer_db().find(nick.c_str());

    XrrWriter w;
    w.w_u8(XRR_PSTOR_RESTORE);
    w.w_u16(0);
    u16 count = 0;
    u32 chunks = 0, total = 0;

    if (pd)
    {
        for (const auto& kv : pd->pstor)
        {
            w.w_str(kv.first.c_str());
            w.w_u16(static_cast<u16>(kv.second.size()));
            w.buf.insert(w.buf.end(), kv.second.begin(), kv.second.end());
            ++count; ++total;
            if (w.buf.size() > XRR_BULK_CHUNK_BYTES - 256)
                flush_restore_chunk(conn, w, count, chunks);
        }
    }
    flush_restore_chunk(conn, w, count, chunks);
    // Terminator — always, even for an empty bucket, so the reporter arms.
    XrrRpcDispatcher::send_reliable(conn, XrrMsgType::PEER_PSTOR, w.buf);

    if (total)
        Msg("[xrRazom][PeerPstor] restore → %s: %u keys (%u chunks)",
            nick.c_str(), total, chunks);
}

void xrr_peer_pstor_reset()
{
    s_armed = false;
    s_next_report_ms = 0;
    s_restore_applied = 0;
    s_baseline.clear();
    s_host_baseline.clear();
    xrr_peer_mdata_reset();
}
