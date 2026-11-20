#include "stdafx.h"
#include "pch_script.h"
#include "xrr_world_mdata.h"
#include "xrr_pstor_serialize.h"
#include "xrr_peer_mdata.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_lifetime.h"
#include "../core/xrr_lua_call.h"
#include "ai_space.h"
#include "script_engine.h"
#include <map>
#include <algorithm>

namespace
{

constexpr u32 REPORT_PERIOD_MS = 5000;

// Must match MAX_DEPTH in xrr_world_mdata.script.
constexpr int VALUE_DEPTH = 8;

struct HostWorldMdataSessionState
{
    bool   armed = false;
    bool   arm_failed = false;
    u32    next_ms = 0;
    size_t next_key_index = 0;
    xr_vector<xr_string> keys;
    // The bytes peers were last sent: what the rotation diffs against.
    XrrPstorByteMap cache;
};
XrrPerSession<HostWorldMdataSessionState> s_host_session;

// Absent ships as a delete, so an unreadable m_data must not fold into it.
enum class KeyRead { Value, Absent, Failed };

// Reads m_data directly, without firing save_state.
KeyRead encode_live_key(lua_State* L, const xr_string& key, xr_vector<u8>& out)
{
    if (!xrr_mdata_push_state(L)) return KeyRead::Failed;
    lua_pushlstring(L, key.c_str(), key.size());
    lua_rawget(L, -2);

    const bool live = !lua_isnil(L, -1);
    if (live)
    {
        XrrWriter writer;
        pstor_write_mdata_value(writer, L, -1, VALUE_DEPTH);
        out = std::move(writer.buf);
    }
    lua_pop(L, 2);
    return live ? KeyRead::Value : KeyRead::Absent;
}

// str key | u32 len | len bytes. Null `bytes` writes len == 0, which the peer nils.
void frame_key(XrrWriter& writer, const xr_string& key, const xr_vector<u8>* bytes)
{
    writer.w_str(key.c_str());
    const u32 len = bytes ? static_cast<u32>(bytes->size()) : 0;
    writer.w_u32(len);
    if (len) writer.buf.insert(writer.buf.end(), bytes->begin(), bytes->end());
}

// Seeds the cache without sending, or the first rotation would broadcast every key.
void arm(lua_State* L)
{
    HostWorldMdataSessionState& session = *s_host_session;
    session.keys.clear();
    session.cache.clear();
    session.next_key_index = 0;

    if (!xrr_lua_collect_table(L, "xrr_world_mdata_manifest", "WorldMData: manifest"))
    {
        session.arm_failed = true;
        Msg("![xrRazom][WorldMData] manifest unavailable — mirror disabled");
        return;
    }
    const int key_count = static_cast<int>(lua_objlen(L, -1));
    session.keys.reserve(key_count > 0 ? key_count : 0);
    for (int i = 1; i <= key_count; ++i)
    {
        lua_rawgeti(L, -1, i);
        if (lua_isstring(L, -1))
        {
            size_t klen = 0;
            const char* key_chars = lua_tolstring(L, -1, &klen);
            if (klen && klen <= XRR_PEER_PSTOR_KEY_MAX)
                session.keys.emplace_back(key_chars, klen);
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);

    for (const xr_string& key : session.keys)
    {
        xr_vector<u8> bytes;
        if (encode_live_key(L, key, bytes) == KeyRead::Value)
            session.cache[key] = std::move(bytes);
    }
    session.armed = true;
    Msg("[xrRazom][WorldMData] rotation armed: %u keys", static_cast<u32>(session.keys.size()));
}

bool ensure_armed(lua_State* L)
{
    const HostWorldMdataSessionState& session = *s_host_session;
    if (session.armed) return true;
    if (session.arm_failed) return false;
    arm(L);
    return session.armed;
}

bool over_cap(const xr_string& key, size_t len, pcstr context)
{
    if (len <= XRR_PEER_PSTOR_TOTAL_MAX) return false;
    Msg("![xrRazom][WorldMData] %s: '%s' %u B over cap — not sent",
        context, key.c_str(), static_cast<u32>(len));
    return true;
}

void push_if_changed(XrrHost& host, lua_State* L, const xr_string& key, pcstr context,
                     bool force = false)
{
    xr_vector<u8> bytes;
    const KeyRead read = encode_live_key(L, key, bytes);
    if (read == KeyRead::Failed) return;   // xrr_lua_pcall already named the error
    const bool live = read == KeyRead::Value;
    if (live && over_cap(key, bytes.size(), context)) return;

    XrrPstorByteMap& cache = s_host_session->cache;
    auto it = cache.find(key);
    const bool had_prev = it != cache.end();
    // An absent key with no cache entry stays nothing to say, forced or not.
    if (live ? (!force && had_prev && it->second == bytes) : !had_prev) return;

    XrrWriter writer;
    frame_key(writer, key, live ? &bytes : nullptr);
    // send_rpc_all would skip a peer between HELLO and CLIENT_READY; the receiver
    // holds the message until its first update either way.
    if (!host.net.send_rpc_all_incl_joining(XrrMsgType::WORLD_MDATA, writer.buf))
        return;   // cache only what went out, so a failure retries

    const u32 len = static_cast<u32>(bytes.size());   // 0 B == the key went absent
    if (live) cache[key] = std::move(bytes);
    else      cache.erase(key);
    Msg("[xrRazom][WorldMData] '%s' -> all (%u B, %s)", key.c_str(), len, context);
}

}  // namespace

void xrr_world_mdata_tick(XrrHost& host, lua_State* L)
{
    // Host alone: nothing to mirror, and the join push re-reads live anyway.
    if (!L || !host.net.has_active_peers()) return;
    HostWorldMdataSessionState& session = *s_host_session;
    if (!ensure_armed(L) || session.keys.empty()) return;

    const u32 now = Device.dwTimeGlobal;
    if (now < session.next_ms) return;
    session.next_ms = now + REPORT_PERIOD_MS;

    const xr_string& key = session.keys[session.next_key_index];
    if (++session.next_key_index >= session.keys.size()) session.next_key_index = 0;

    push_if_changed(host, L, key, "rotation");
}

void xrr_world_mdata_touch(pcstr key)
{
    XrrHost* host = xrr_host();
    if (!host || !host->net.has_active_peers()) return;
    if (!key || !key[0]) return;   // luabind hands a Lua nil through as NULL

    lua_State* L = ai().script_engine().lua();
    const bool was_armed = s_host_session->armed;
    if (!L || !ensure_armed(L)) return;

    // An unlisted key is a caller typo, not a key to start mirroring.
    const xr_string touched(key);
    const xr_vector<xr_string>& keys = s_host_session->keys;
    if (std::find(keys.begin(), keys.end(), touched) == keys.end())
    {
        Msg("![xrRazom][WorldMData] touch '%s': not on the manifest — ignored", key);
        return;
    }
    // Arming just now seeded the cache with this very value: the diff would be clean.
    push_if_changed(*host, L, touched, "touch", !was_armed);
}

void xrr_world_mdata_send_join(HSteamNetConnection conn, lua_State* L)
{
    if (!xrr_host() || !L) return;
    if (!ensure_armed(L)) return;

    u32 sent = 0;
    for (const xr_string& key : s_host_session->keys)
    {
        xr_vector<u8> bytes;
        const KeyRead read = encode_live_key(L, key, bytes);
        if (read == KeyRead::Failed) continue;
        const bool live = read == KeyRead::Value;
        if (live && over_cap(key, bytes.size(), "join")) continue;

        // Absent still goes: len == 0 clears a rejoining peer's stale entry.
        XrrWriter writer;
        frame_key(writer, key, live ? &bytes : nullptr);
        XrrRpcDispatcher::send_reliable(conn, XrrMsgType::WORLD_MDATA, writer.buf);
        ++sent;
    }
    // The cache is left alone: it tracks what already-connected peers hold, and a
    // single-peer push would make the next rotation diff clean.
    Msg("[xrRazom][WorldMData] join push -> peer: %u keys", sent);
}

void xrr_world_mdata_handle(XrrReader& rd, lua_State* L)
{
    if (!L) return;

    const XrrStrView key = rd.r_str();
    if (!rd.good() || !key.len || key.len > XRR_PEER_PSTOR_KEY_MAX) return;
    const u32 len = rd.r_u32();
    if (!rd.good() || len > XRR_PEER_PSTOR_TOTAL_MAX)
    {
        Msg("![xrRazom][WorldMData] '%.*s': bad length %u — ignored",
            int(key.len), key.ptr, len);
        return;
    }

    lua_getglobal(L, "xrr_world_mdata_apply");
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return; }
    lua_pushlstring(L, key.ptr, key.len);
    if (len) pstor_read_value(rd, L);
    else     lua_pushnil(L);
    if (!rd.good()) { lua_pop(L, 3); return; }
    if (!xrr_lua_pcall(L, 2, 0, "WorldMData: apply")) return;

    Msg("[xrRazom][WorldMData] apply '%.*s' (%u B)", int(key.len), key.ptr, len);
}
