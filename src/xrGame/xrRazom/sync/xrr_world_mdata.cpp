#include "stdafx.h"
#include "pch_script.h"
#include "xrr_world_mdata.h"
#include "xrr_pstor_serialize.h"
#include "xrr_peer_pstor.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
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

// s_cache holds the bytes peers were last sent — what the rotation diffs against.
bool   s_armed = false;
bool   s_arm_failed = false;
u32    s_next_ms = 0;
size_t s_rot = 0;
xr_vector<xr_string> s_keys;
std::map<xr_string, xr_vector<u8>> s_cache;

// Absent ships as a delete, so a Lua error must not fold into it.
enum class KeyRead { Value, Absent, Failed };

// Reads m_data directly, without firing save_state.
KeyRead encode_live_key(lua_State* L, const xr_string& key, xr_vector<u8>& out)
{
    lua_getglobal(L, "xrr_world_mdata_live_key");
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return KeyRead::Failed; }
    lua_pushlstring(L, key.c_str(), key.size());
    if (!xrr_lua_pcall(L, 1, 1, "WorldMData: live key")) return KeyRead::Failed;

    const bool live = !lua_isnil(L, -1);
    if (live)
    {
        XrrWriter w;
        pstor_write_value(w, L, -1, VALUE_DEPTH);
        out = std::move(w.buf);
    }
    lua_pop(L, 1);
    return live ? KeyRead::Value : KeyRead::Absent;
}

// str key | u32 len | len bytes. Null `bytes` writes len == 0, which the peer nils.
void frame_key(XrrWriter& w, const xr_string& key, const xr_vector<u8>* bytes)
{
    w.w_str(key.c_str());
    const u32 len = bytes ? static_cast<u32>(bytes->size()) : 0;
    w.w_u32(len);
    if (len) w.buf.insert(w.buf.end(), bytes->begin(), bytes->end());
}

// Seeds the cache without sending, or the first rotation would broadcast every key.
void arm(lua_State* L)
{
    s_keys.clear();
    s_cache.clear();
    s_rot = 0;

    if (!xrr_lua_collect_table(L, "xrr_world_mdata_manifest", "WorldMData: manifest"))
    {
        s_arm_failed = true;
        Msg("![xrRazom][WorldMData] manifest unavailable — mirror disabled");
        return;
    }
    const int n = static_cast<int>(lua_objlen(L, -1));
    s_keys.reserve(n > 0 ? n : 0);
    for (int i = 1; i <= n; ++i)
    {
        lua_rawgeti(L, -1, i);
        if (lua_isstring(L, -1))
        {
            size_t klen = 0;
            const char* k = lua_tolstring(L, -1, &klen);
            if (klen && klen <= XRR_PEER_PSTOR_KEY_MAX)
                s_keys.emplace_back(k, klen);
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);

    for (const xr_string& key : s_keys)
    {
        xr_vector<u8> bytes;
        if (encode_live_key(L, key, bytes) == KeyRead::Value)
            s_cache[key] = std::move(bytes);
    }
    s_armed = true;
    Msg("[xrRazom][WorldMData] rotation armed: %u keys", static_cast<u32>(s_keys.size()));
}

bool ensure_armed(lua_State* L)
{
    if (s_armed) return true;
    if (s_arm_failed) return false;
    arm(L);
    return s_armed;
}

bool over_cap(const xr_string& key, size_t len, pcstr context)
{
    if (len <= XRR_PEER_PSTOR_TOTAL_MAX) return false;
    Msg("![xrRazom][WorldMData] %s: '%s' %u B over cap — not sent",
        context, key.c_str(), static_cast<u32>(len));
    return true;
}

void push_if_changed(XrrNetManager* mgr, lua_State* L, const xr_string& key, pcstr context,
                     bool force = false)
{
    xr_vector<u8> bytes;
    const KeyRead read = encode_live_key(L, key, bytes);
    if (read == KeyRead::Failed) return;   // xrr_lua_pcall already named the error
    const bool live = read == KeyRead::Value;
    if (live && over_cap(key, bytes.size(), context)) return;

    auto it = s_cache.find(key);
    const bool had_prev = it != s_cache.end();
    // An absent key with no cache entry stays nothing to say, forced or not.
    if (live ? (!force && had_prev && it->second == bytes) : !had_prev) return;

    XrrWriter w;
    frame_key(w, key, live ? &bytes : nullptr);
    // send_rpc_all would skip a peer between HELLO and CLIENT_READY; the receiver
    // holds the message until its first update either way.
    if (!mgr->send_rpc_all_incl_joining(XrrMsgType::WORLD_MDATA, w.buf))
        return;   // cache only what went out, so a failure retries

    const u32 len = static_cast<u32>(bytes.size());   // 0 B == the key went absent
    if (live) s_cache[key] = std::move(bytes);
    else      s_cache.erase(key);
    Msg("[xrRazom][WorldMData] '%s' -> all (%u B, %s)", key.c_str(), len, context);
}

}  // namespace

void xrr_world_mdata_tick(XrrNetManager* mgr, lua_State* L)
{
    // Host alone: nothing to mirror, and the join push re-reads live anyway.
    if (!mgr || !mgr->is_host() || !L || !mgr->has_active_peers()) return;
    if (!ensure_armed(L) || s_keys.empty()) return;

    const u32 now = Device.dwTimeGlobal;
    if (now < s_next_ms) return;
    s_next_ms = now + REPORT_PERIOD_MS;

    const xr_string& key = s_keys[s_rot];
    if (++s_rot >= s_keys.size()) s_rot = 0;

    push_if_changed(mgr, L, key, "rotation");
}

void xrr_world_mdata_touch(pcstr key)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host() || !mgr->has_active_peers()) return;
    if (!key || !key[0]) return;   // luabind hands a Lua nil through as NULL

    lua_State* L = ai().script_engine().lua();
    const bool was_armed = s_armed;
    if (!L || !ensure_armed(L)) return;

    // An unlisted key is a caller typo, not a key to start mirroring.
    const xr_string k(key);
    if (std::find(s_keys.begin(), s_keys.end(), k) == s_keys.end())
    {
        Msg("![xrRazom][WorldMData] touch '%s': not on the manifest — ignored", key);
        return;
    }
    // Arming just now seeded the cache with this very value: the diff would be clean.
    push_if_changed(mgr, L, k, "touch", !was_armed);
}

void xrr_world_mdata_send_join(HSteamNetConnection conn, lua_State* L)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host() || !L) return;
    if (!ensure_armed(L)) return;

    u32 sent = 0;
    for (const xr_string& key : s_keys)
    {
        xr_vector<u8> bytes;
        const KeyRead read = encode_live_key(L, key, bytes);
        if (read == KeyRead::Failed) continue;
        const bool live = read == KeyRead::Value;
        if (live && over_cap(key, bytes.size(), "join")) continue;

        // Absent still goes: len == 0 clears a rejoining peer's stale entry.
        XrrWriter w;
        frame_key(w, key, live ? &bytes : nullptr);
        XrrRpcDispatcher::send_reliable(conn, XrrMsgType::WORLD_MDATA, w.buf);
        ++sent;
    }
    // s_cache is left alone: it tracks what already-connected peers hold, and a
    // single-peer push would make the next rotation diff clean.
    Msg("[xrRazom][WorldMData] join push -> peer: %u keys", sent);
}

void xrr_world_mdata_handle(XrrReader& rd, lua_State* L)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host() || !L) return;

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

void xrr_world_mdata_reset()
{
    s_armed = false;
    s_arm_failed = false;
    s_next_ms = 0;
    s_rot = 0;
    s_keys.clear();
    s_cache.clear();
}
