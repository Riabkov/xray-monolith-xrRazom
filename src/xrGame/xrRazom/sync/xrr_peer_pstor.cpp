#include "stdafx.h"
#include "pch_script.h"
#include "xrr_peer_pstor.h"
#include "xrr_peer_mdata.h"
#include "xrr_pstor_serialize.h"
#include "xrr_pstor_essentials.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_world_entry.h"
#include "../net/xrr_dispatch_ctx.h"
#include "../player/xrr_player_manager.h"
#include "../player/xrr_peer_db.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_roles.h"
#include "../core/xrr_lifetime.h"
#include "../ai/xrr_ai_broadcast.h"
#include "xrr_pstor_types.h"
#include <map>
#include <set>
#include <cstring>

namespace
{

constexpr u32 REPORT_PERIOD_MS = 5000;

struct PeerPstorWorldState
{
    // The reporter stays disarmed until the join RESTORE seeds the baseline: a fresh
    // VM's first diff would otherwise read as a mass delete.
    bool armed = false;
    u32  restore_applied = 0;
    XrrPstorByteMap baseline;
    std::set<xr_string> refused;   // keys already logged as refused at capture
    u32  count_refused = 0;        // new keys past the count cap at the last report

    // The host's last delivery per task-id key. Its fields are host-owned: capture
    // skips them, and merge-apply removes the ones the host dropped since.
    XrrPstorByteMap host_baseline;
};
XrrPerWorld<PeerPstorWorldState> s_peer_world_state;

struct PeerPstorSessionState
{
    u32 next_report_ms = 0;
};
XrrPerSession<PeerPstorSessionState> s_peer_session;

// Top-level field set of a serialized table value

struct FieldKey
{
    bool      is_num{ false };
    double    num{ 0 };
    xr_string str;
    bool operator<(const FieldKey& other) const
    {
        if (is_num != other.is_num) return is_num < other.is_num;
        return is_num ? num < other.num : str < other.str;
    }
};

bool parse_top_fields(const xr_vector<u8>& bytes, std::set<FieldKey>& out)
{
    XrrReader rd(bytes.data(), bytes.size());
    if (rd.r_u8() != PSTOR_TABLE) return false;
    const u16 count = rd.r_u16();
    for (u16 i = 0; i < count && rd.good(); ++i)
    {
        FieldKey field;
        const u8 kt = rd.r_u8();
        if (kt == PSTOR_STRING)
        {
            XrrStrView text = rd.r_str();
            field.str.assign(text.ptr, text.len);
        }
        else if (kt == PSTOR_NUMBER)
        {
            const u64 bits = rd.r_u64();
            field.is_num = true;
            std::memcpy(&field.num, &bits, 8);
        }
        else return false;
        if (!pstor_skip_value(rd)) return false;
        out.insert(std::move(field));
    }
    return rd.good();
}

bool stack_field_key(lua_State* L, int idx, FieldKey& field)
{
    const int type = lua_type(L, idx);
    if (type == LUA_TSTRING)
    {
        size_t len = 0;
        const char* text = lua_tolstring(L, idx, &len);
        field.is_num = false;
        field.str.assign(text, len);
        return true;
    }
    if (type == LUA_TNUMBER)
    {
        field.is_num = true;
        field.num = lua_tonumber(L, idx);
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
    const XrrPstorByteMap& host_baseline = s_peer_world_state->host_baseline;
    auto it = host_baseline.find(key);
    if (it != host_baseline.end())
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
                    size_t len = 0;
                    const char* text = lua_tolstring(L, -2, &len);
                    out.emplace(text, len);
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
    u32 count = 0;
    lua_pushnil(L);
    while (lua_next(L, -3) != 0)        // iterate value
    {
        FieldKey field;
        if (stack_field_key(L, -2, field) && !host.count(field))
        {
            lua_pushvalue(L, -2);
            lua_pushvalue(L, -2);
            // stack: value, own, k, v, kcopy, vcopy — own sits at -5
            lua_rawset(L, -5);          // own[k] = v
            ++count;
        }
        lua_pop(L, 1);
    }
    return count;
}

enum class Capture { WHOLE, OWN_FIELDS };

// Names every capturable key, sorted, and leaves the pstor table pushed.
bool collect_capturable(lua_State* L, std::map<xr_string, Capture>& out)
{
    if (!xrr_lua_collect_table(L, "xrr_get_actor_pstor", "PeerPstor: xrr_get_actor_pstor()"))
        return false;

    const std::set<xr_string> live_tasks = live_task_ids(L);

    // A repeatable task's finished instance must not leave a stale host-owned
    // field set for the next instance's merge.
    XrrPstorByteMap& host_baseline = s_peer_world_state->host_baseline;
    for (auto it = host_baseline.begin(); it != host_baseline.end(); )
    {
        const xr_string& key = it->first;
        if (XrrPstorEssentials::is_task_id_key(key.c_str(), key.size()))
        {
            const size_t base_len = XrrPstorEssentials::task_id_base_len(key.c_str(), key.size());
            if (!live_tasks.count(xr_string(key.c_str(), base_len)))
            {
                it = host_baseline.erase(it);
                continue;
            }
        }
        ++it;
    }

    lua_pushnil(L);
    while (lua_next(L, -2) != 0)
    {
        const int vt = lua_type(L, -1);
        if (lua_type(L, -2) == LUA_TSTRING
            && vt != LUA_TFUNCTION && vt != LUA_TUSERDATA && vt != LUA_TTHREAD)
        {
            size_t klen = 0;
            const char* key = lua_tolstring(L, -2, &klen);
            if (klen && !XrrPstorEssentials::is_essential(key, klen))
                out.emplace(xr_string(key, klen), Capture::WHOLE);
            // A dead task's key is not captured, so the diff deletes the host's copy.
            else if (klen && vt == LUA_TTABLE && XrrPstorEssentials::is_task_id_key(key, klen)
                     && live_tasks.count(xr_string(key, XrrPstorEssentials::task_id_base_len(key, klen))))
                out.emplace(xr_string(key, klen), Capture::OWN_FIELDS);
        }
        lua_pop(L, 1);
    }
    return true;
}

// False when an own-fields key has no field of the peer's: nothing to capture.
bool encode_capture(lua_State* L, int tbl, const xr_string& key, Capture kind, xr_vector<u8>& out)
{
    lua_pushlstring(L, key.c_str(), key.size());
    lua_rawget(L, tbl);
    bool any = true;
    if (kind == Capture::OWN_FIELDS)
        any = push_own_fields(L, key) != 0;     // value, own
    if (any)
    {
        XrrWriter writer;
        pstor_write_value(writer, L, -1, 3);
        out = std::move(writer.buf);
    }
    lua_pop(L, kind == Capture::OWN_FIELDS ? 2 : 1);
    return any;
}

void note_refused(const xr_string& key, pcstr cap, bool held)
{
    if (s_peer_world_state->refused.insert(key).second)
        Msg("![xrRazom][PeerPstor] key '%s' over %s cap at capture — %s", key.c_str(), cap,
            held ? "not reported, the host keeps its last copy" : "not stored");
}

void flush_restore_chunk(HSteamNetConnection conn, XrrWriter& writer, u16& count, u32& chunks)
{
    if (count == 0) return;
    pstor_patch_u16(writer.buf, 1, count);
    XrrRpcDispatcher::send_reliable(conn, XrrMsgType::PEER_PSTOR, writer.buf);
    writer.buf.clear();
    writer.w_u8(XRR_PSTOR_RESTORE);
    writer.w_u16(0);
    count = 0;
    ++chunks;
}

// Admits in the order it emits: deletes, then the baseline's keys, then new keys
// sorted, so the next baseline is what the host will hold whatever lua_next's order.
void report(XrrNetManager* mgr, lua_State* L, pcstr reason)
{
    std::map<xr_string, Capture> names;
    if (!collect_capturable(L, names))
        return;
    const int tbl = lua_gettop(L);

    XrrWriter writer;
    writer.w_u8(XRR_PSTOR_DELTA);
    writer.w_u16(0);
    u16 count = 0;
    u32 changed = 0, deleted = 0, bytes = 0;
    auto emit = [&](const xr_string& key, const xr_vector<u8>& value)
    {
        writer.w_str(key.c_str());
        writer.w_u16(static_cast<u16>(value.size()));
        writer.buf.insert(writer.buf.end(), value.begin(), value.end());
        ++count;
        if (writer.buf.size() > XRR_BULK_CHUNK_BYTES - 256)
            xrr_pstor_send_delta_chunk(mgr, writer, count, XRR_PSTOR_DELTA);
    };

    PeerPstorWorldState& world = *s_peer_world_state;
    XrrPstorByteMap next = world.baseline;
    u32 total = 0;
    for (const auto& kv : next) total += static_cast<u32>(kv.second.size());

    xr_vector<std::pair<xr_string, xr_vector<u8>>> updates;
    for (const auto& kv : world.baseline)
    {
        const auto named = names.find(kv.first);
        xr_vector<u8> value;
        if (named != names.end() && encode_capture(L, tbl, kv.first, named->second, value))
        {
            if (value != kv.second) updates.emplace_back(kv.first, std::move(value));
            continue;
        }
        total -= static_cast<u32>(kv.second.size());
        next.erase(kv.first);
        emit(kv.first, xr_vector<u8>());
        ++deleted;
    }

    // A refused update keeps its previous bytes on both sides, never a delete.
    for (const auto& update : updates)
    {
        if (pcstr cap = xrr_pstor_admit(next, total, XRR_PEER_PSTOR_CAPS, update.first, update.second))
        {
            note_refused(update.first, cap, true);
            continue;
        }
        world.refused.erase(update.first);
        emit(update.first, update.second);
        bytes += static_cast<u32>(update.second.size());
        ++changed;
    }

    u32 count_refused = 0;
    for (const auto& named : names)
    {
        if (world.baseline.count(named.first)) continue;
        if (next.size() >= XRR_PEER_PSTOR_COUNT_MAX) { ++count_refused; continue; }
        xr_vector<u8> value;
        if (!encode_capture(L, tbl, named.first, named.second, value)) continue;
        if (pcstr cap = xrr_pstor_admit(next, total, XRR_PEER_PSTOR_CAPS, named.first, value))
        {
            note_refused(named.first, cap, false);
            continue;
        }
        world.refused.erase(named.first);
        emit(named.first, value);
        bytes += static_cast<u32>(value.size());
        ++changed;
    }
    lua_pop(L, 1);  // pstor table
    xrr_pstor_send_delta_chunk(mgr, writer, count, XRR_PSTOR_DELTA);

    if (changed || deleted)
        Msg("[xrRazom][PeerPstor] report(%s): %u keys, %u deleted (%u B, %u held)",
            reason, changed, deleted, bytes, static_cast<u32>(next.size()));
    if (count_refused != world.count_refused && count_refused)
        Msg("![xrRazom][PeerPstor] %u new key(s) over the %u-key cap at capture — not stored",
            count_refused, XRR_PEER_PSTOR_COUNT_MAX);
    world.count_refused = count_refused;

    world.baseline = std::move(next);
}

void handle_delta(XrrUp& up)
{
    PeerPlayerData* pd = xrr_peer_data_for(up.host, up.sender);
    if (!pd) return;

    const XrrPstorStoreStats st = xrr_pstor_store_delta_entries(
        up.rd, pd->pstor, XRR_PEER_PSTOR_CAPS, pd->nickname.c_str(), "PeerPstor");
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
    PeerPstorWorldState& world = *s_peer_world_state;
    const bool keep_own = xrr_world_entry().keeps_own_world();
    const u16 count = rd.r_u16();
    if (count == 0)
    {
        world.armed = true;
        s_peer_session->next_report_ms = 0;
        Msg("[xrRazom][PeerPstor] restore: %s %u keys — reporter armed",
            keep_own ? "kept own pstor over" : "applied", world.restore_applied);
        world.restore_applied = 0;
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

        // The host's bytes as baseline: the first report then sends it the live
        // values, and deletes what the peer dropped.
        if (keep_own)
        {
            ++world.restore_applied;
            world.baseline[xr_string(key.ptr, key.len)] = std::move(value);
            continue;
        }

        // Applied keys only: an unapplied one (no actor yet) would diff as a
        // delete and erase the host's stored copy.
        XrrReader vr(value.data(), static_cast<u32>(value.size()));
        const bool task_key = XrrPstorEssentials::is_task_id_key(key.ptr, key.len);
        const bool applied = L && (task_key
            ? apply_own_overlay(L, key.ptr, key.len, vr)
            : pstor_apply_actor_var(L, key.ptr, key.len, vr));
        if (applied)
        {
            ++world.restore_applied;
            world.baseline[xr_string(key.ptr, key.len)] = std::move(value);
        }
    }
}

} // namespace

// Public entry points

void xrr_pstor_send_delta_chunk(XrrNetManager* mgr, XrrWriter& writer, u16& count, u8 sub)
{
    if (count == 0) return;
    pstor_patch_u16(writer.buf, 1, count);
    mgr->send_to_host_reliable(XrrMsgType::PEER_PSTOR, writer.buf);
    writer.buf.clear();
    writer.w_u8(sub);
    writer.w_u16(0);
    count = 0;
}

pcstr xrr_pstor_admit(XrrPstorByteMap& map, u32& total, const XrrPstorCaps& caps,
                      const xr_string& key, const xr_vector<u8>& value)
{
    const u32 len = static_cast<u32>(value.size());
    if (key.empty() || key.size() > caps.key_max) return "key name";
    if (len > caps.value_max) return "value";
    const auto it = map.find(key);
    if (it == map.end() && map.size() >= caps.count_max) return "count";
    const u32 prev = it != map.end() ? static_cast<u32>(it->second.size()) : 0;
    if (total - prev + len > caps.total_max) return "bucket";
    total = total - prev + len;
    if (it != map.end()) it->second = value;
    else                 map.emplace(key, value);
    return nullptr;
}

XrrPstorStoreStats xrr_pstor_store_delta_entries(XrrReader& rd, XrrPstorByteMap& map,
                                                 const XrrPstorCaps& caps, pcstr who, pcstr tag)
{
    XrrPstorStoreStats st;
    u32 total = 0;
    for (const auto& kv : map) total += static_cast<u32>(kv.second.size());

    const u16 count = rd.r_u16();
    for (u16 i = 0; i < count && rd.good(); ++i)
    {
        XrrStrView key = rd.r_str();
        const u16 len = rd.r_u16();
        if (!rd.good() || key.len == 0)
        {
            Msg("![xrRazom][%s] %s: malformed entry (key=%u len=%u) — chunk dropped",
                tag, who, key.len, len);
            return st;
        }
        xr_string key_string(key.ptr, key.len);
        if (len == 0)
        {
            const auto it = map.find(key_string);
            if (it == map.end()) continue;
            total -= static_cast<u32>(it->second.size());
            map.erase(it);
            ++st.erased;
            continue;
        }
        xr_vector<u8> value(len);
        rd.r_raw(value.data(), len);
        if (!rd.good()) return st;

        if (pcstr cap = xrr_pstor_admit(map, total, caps, key_string, value))
        {
            Msg("![xrRazom][%s] %s: key '%s' over %s cap — dropped", tag, who, key_string.c_str(), cap);
            continue;
        }
        ++st.stored;
    }
    return st;
}

void xrr_peer_pstor_tick(XrrPeer& peer, lua_State* L)
{
    if (!s_peer_world_state->armed || !L) return;
    const u32 now = Device.dwTimeGlobal;
    u32& next_report_ms = s_peer_session->next_report_ms;
    if (now < next_report_ms) return;
    next_report_ms = now + REPORT_PERIOD_MS;
    report(&peer.net, L, "tick");
}

void xrr_peer_pstor_flush(XrrNetManager* mgr, lua_State* L, pcstr reason)
{
    if (!mgr || mgr->is_host() || !s_peer_world_state->armed || !L) return;
    report(mgr, L, reason);
}

void xrr_peer_pstor_on_level_change(XrrPeer& peer, lua_State* L)
{
    xrr_peer_pstor_flush(&peer.net, L, "level change");
    xrr_peer_mdata_on_level_change(peer, L);
}

bool xrr_pstor_apply_host_value(lua_State* L, const char* key, size_t klen, XrrReader& rd)
{
    XrrNetManager* mgr = XrrNetManager::get();
    const bool merge_key = mgr && !mgr->is_host() && L
        && XrrPstorEssentials::is_task_id_key(key, klen)
        && rd.cursor < rd.end && *rd.cursor == PSTOR_TABLE;
    if (!merge_key)
        return pstor_apply_actor_var(L, key, klen, rd);

    const u8* val_begin = rd.cursor;
    push_live_pstor_value(L, key, klen);
    if (!lua_istable(L, -1))
    {
        lua_pop(L, 1);
        const bool ok = pstor_apply_actor_var(L, key, klen, rd);
        if (ok)
            s_peer_world_state->host_baseline[xr_string(key, klen)].assign(val_begin, rd.cursor);
        return ok;
    }

    const xr_string key_name(key, klen);
    const std::set<FieldKey> prev_fields = host_fields_for(key_name);

    pstor_read_value(rd, L);            // live, incoming
    u32 host_n = 0, dropped_n = 0, own_kept = 0;
    std::set<FieldKey> incoming_fields;
    lua_pushnil(L);
    while (lua_next(L, -2) != 0)        // iterate incoming
    {
        FieldKey field;
        if (stack_field_key(L, -2, field))
        {
            incoming_fields.insert(std::move(field));
            lua_pushvalue(L, -2);
            lua_pushvalue(L, -2);
            // stack: live, incoming, k, v, kcopy, vcopy — live sits at -6
            lua_rawset(L, -6);          // live[k] = v (host field wins)
            ++host_n;
        }
        lua_pop(L, 1);
    }
    // In the previous delivery but not this one: the host deleted them.
    for (const FieldKey& field : prev_fields)
    {
        if (incoming_fields.count(field)) continue;
        if (field.is_num) lua_pushnumber(L, field.num);
        else          lua_pushlstring(L, field.str.c_str(), field.str.size());
        lua_pushnil(L);
        lua_rawset(L, -4);              // live at -4 under k, nil
        ++dropped_n;
    }
    lua_pushnil(L);
    while (lua_next(L, -3) != 0)        // iterate live (under incoming)
    {
        FieldKey field;
        if (stack_field_key(L, -2, field) && !incoming_fields.count(field))
            ++own_kept;
        lua_pop(L, 1);
    }
    lua_pop(L, 2);                      // incoming, live (mutated in place)

    s_peer_world_state->host_baseline[key_name].assign(val_begin, rd.cursor);
    Msg("[xrRazom][PeerPstor] task '%s' merged: %u host fields, %u own kept%s",
        key_name.c_str(), host_n, own_kept,
        dropped_n ? " (host dropped fields removed)" : "");
    return true;
}

void xrr_peer_pstor_handle(XrrUp& up)
{
    const u8 sub = up.rd.r_u8();
    if (!up.rd.good()) return;

    switch (sub)
    {
    case XRR_PSTOR_DELTA: handle_delta(up); return;
    case XRR_PSTOR_MDATA: xrr_peer_mdata_handle(up); return;
    default:
        Msg("![xrRazom][RPC] %s sub %u has no case on the %s — dropped", "PEER_PSTOR", sub, "host");
        return;
    }
}

void xrr_peer_pstor_handle(XrrDown& down)
{
    const u8 sub = down.rd.r_u8();
    if (!down.rd.good()) return;

    switch (sub)
    {
    case XRR_PSTOR_RESTORE: handle_restore(down.rd, down.L); return;
    case XRR_PSTOR_SNAPSHOT_END:
        Msg("[xrRazom] SNAPSHOT_END received — actor snapshot complete");
        return;
    default:
        Msg("![xrRazom][RPC] %s sub %u has no case on the %s — dropped", "PEER_PSTOR", sub, "peer");
        return;
    }
}

void xrr_peer_pstor_send_restore(HSteamNetConnection conn, u64 netid)
{
    XrrHost* host = xrr_host();
    if (!host) return;
    const xr_string nick = host->net.get_player_manager()->peer_nickname(netid);
    const PeerPlayerData* pd = host->net.peer_db().find(nick.c_str());

    XrrWriter writer;
    writer.w_u8(XRR_PSTOR_RESTORE);
    writer.w_u16(0);
    u16 count = 0;
    u32 chunks = 0, total = 0;

    if (pd)
    {
        for (const auto& kv : pd->pstor)
        {
            writer.w_str(kv.first.c_str());
            writer.w_u16(static_cast<u16>(kv.second.size()));
            writer.buf.insert(writer.buf.end(), kv.second.begin(), kv.second.end());
            ++count; ++total;
            if (writer.buf.size() > XRR_BULK_CHUNK_BYTES - 256)
                flush_restore_chunk(conn, writer, count, chunks);
        }
    }
    flush_restore_chunk(conn, writer, count, chunks);
    // Terminator — always, even for an empty bucket, so the reporter arms.
    XrrRpcDispatcher::send_reliable(conn, XrrMsgType::PEER_PSTOR, writer.buf);

    if (total)
        Msg("[xrRazom][PeerPstor] restore → %s: %u keys (%u chunks)",
            nick.c_str(), total, chunks);
}
