#include "stdafx.h"
#include "pch_script.h"
#include "xrr_peer_mdata.h"
#include "xrr_pstor_serialize.h"
#include "xrr_pstor_types.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_world_entry.h"
#include "../net/xrr_dispatch_ctx.h"
#include "../net/xrr_time_authority.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_lifetime.h"
#include "../ai/xrr_ai_broadcast.h"
#include "../player/xrr_player_manager.h"
#include "../player/xrr_peer_data.h"
#include <algorithm>
#include <cstring>
#include <set>

bool xrr_mdata_push_state(lua_State* L)
{
    lua_getglobal(L, "alife_storage_manager");
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return false; }
    lua_getfield(L, -1, "get_state");
    lua_remove(L, -2);
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return false; }
    if (!xrr_lua_pcall(L, 0, 1, "MData: get_state")) return false;
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return false; }
    return true;
}

namespace
{

constexpr u32 REPORT_PERIOD_MS = 5000;
constexpr u32 TIMING_PERIOD_MS = 60000;

// One below xrr_peer_mdata.script's MAX_DEPTH, which counts the enclosing
// m_data table the assembled blob adds back.
constexpr int MDATA_VALUE_DEPTH = 7;

// SKIPPED is not ABSENT: the sweep learned nothing, so the host keeps its copy.
// Only a key truly nil in m_data is a delete.
enum class KeyEncode { ENCODED, ABSENT, SKIPPED };

// The sweep channel: armed again in each world once the host's blob is applied.
struct PeerMdataWorldState
{
    bool applied = false;
    bool armed   = false;
    xr_vector<xr_string> keys;                        // manifest, read once at arm
    std::map<xr_string, xr_vector<xr_string>> subs;   // key -> travelling sub-keys
    u32  next_ms = 0;
    bool timing_reported = false;
    std::set<xr_string> over_cap;   // keys already reported over cap, until they shrink
    u32  timing_next_ms = 0;
    u32  runs = 0, total_us = 0, max_us = 0, key_max_us = 0;
    xr_string key_max_name;
};
XrrPerWorld<PeerMdataWorldState> s_peer_world_state;

// After a level change's flush the cache is the host's live record, which a
// cross-level move does not resend.
struct PeerMdataSessionState
{
    XrrPstorByteMap cache;   // key -> the bytes the host holds
};
XrrPerSession<PeerMdataSessionState> s_peer_session;

// Reused across sweeps, so a steady-state sweep allocates nothing.
XrrWriter s_scratch;
XrrWriter s_delta;
xr_vector<xr_string> s_emitted;

bool      s_timing  = false;   // xrr_peer_mdata.dump_timing
bool      s_sends   = false;   // xrr_peer_mdata.dump_sends

void read_flags(lua_State* L)
{
    s_timing = s_sends = false;
    lua_getglobal(L, "xrr_peer_mdata");
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return; }
    lua_getfield(L, -1, "dump_timing");
    s_timing = lua_toboolean(L, -1) != 0;
    lua_getfield(L, -2, "dump_sends");
    s_sends = lua_toboolean(L, -1) != 0;
    lua_pop(L, 3);
}

// A sub-filtered key travels as a table of only the listed sub-keys. False
// means none of them is there yet, which says nothing about the host's copy
// and must never reach the wire as a delete.
bool encode_sub_filtered(lua_State* L, int vidx, const xr_vector<xr_string>& subs)
{
    if (!lua_istable(L, vidx)) return false;

    s_scratch.w_u8(PSTOR_TABLE);
    const size_t count_off = s_scratch.buf.size();
    s_scratch.w_u16(0);
    u16 count = 0;
    for (const xr_string& sub : subs)
    {
        lua_pushlstring(L, sub.c_str(), sub.size());
        lua_rawget(L, vidx);
        if (!lua_isnil(L, -1))
        {
            s_scratch.w_u8(PSTOR_STRING);
            pstor_write_lua_str(s_scratch, sub.c_str(), sub.size());
            pstor_write_mdata_value(s_scratch, L, -1, MDATA_VALUE_DEPTH - 1);
            ++count;
        }
        lua_pop(L, 1);
    }
    if (count == 0) return false;
    pstor_patch_u16(s_scratch.buf, count_off, count);
    return true;
}

KeyEncode encode_live_key(lua_State* L, int m_idx, const xr_string& key)
{
    s_scratch.buf.clear();

    lua_pushlstring(L, key.c_str(), key.size());
    lua_rawget(L, m_idx);
    if (lua_isnil(L, -1)) { lua_pop(L, 1); return KeyEncode::ABSENT; }

    KeyEncode state = KeyEncode::ENCODED;
    const auto& subs = s_peer_world_state->subs;
    auto sub = subs.find(key);
    if (sub == subs.end())
        pstor_write_mdata_value(s_scratch, L, -1, MDATA_VALUE_DEPTH);
    else if (!encode_sub_filtered(L, lua_gettop(L), sub->second))
        state = KeyEncode::SKIPPED;

    lua_pop(L, 1);
    if (state != KeyEncode::ENCODED) s_scratch.buf.clear();
    return state;
}

// Past a failed chunk nothing more goes, so the host holds a prefix of the sweep.
void emit_entry(XrrPeer& peer, const xr_string& key, const u8* data, u32 len, u16& count,
                size_t& delivered, bool& sent)
{
    if (!sent) return;
    s_delta.w_str(key.c_str());
    s_delta.w_u16(static_cast<u16>(len));
    if (len) s_delta.buf.insert(s_delta.buf.end(), data, data + len);
    ++count;
    s_emitted.push_back(key);
    if (s_delta.buf.size() > XRR_BULK_CHUNK_BYTES - 256)
    {
        sent = xrr_pstor_send_delta_chunk(peer, s_delta, count, XRR_PSTOR_MDATA);
        if (sent) delivered = s_emitted.size();
    }
}

// Also deletes the cache keys the manifest no longer names, so the host's map
// converges on the manifest instead of carrying orphans.
void sweep(XrrPeer& peer, lua_State* L, pcstr reason)
{
    PeerMdataWorldState& world = *s_peer_world_state;
    XrrPstorByteMap& cache = s_peer_session->cache;

    // With no manifest the orphan pass below would read every host-held key as
    // one to delete.
    if (world.keys.empty())
    {
        Msg("![xrRazom][PeerMData] sweep(%s): manifest empty — nothing swept", reason);
        return;
    }
    if (!xrr_mdata_push_state(L))
    {
        Msg("![xrRazom][PeerMData] sweep(%s): m_data unavailable", reason);
        return;
    }
    const int m_idx = lua_gettop(L);

    read_flags(L);

    s_delta.buf.clear();
    s_delta.w_u8(XRR_PSTOR_MDATA);
    s_delta.w_u16(0);
    u16 count = 0;
    u32 changed = 0, deleted = 0, bytes = 0;
    xr_string names;
    bool sent = true;
    s_emitted.clear();
    size_t delivered = 0;

    // Changes stage on a copy the sent chunks are committed from. Copied on the
    // first change, since most sweeps change nothing.
    XrrPstorByteMap next;
    const XrrPstorByteMap* held = &cache;
    auto staged = [&]() -> XrrPstorByteMap&
    {
        if (held == &cache) { next = cache; held = &next; }
        return next;
    };

    for (const auto& kv : cache)
    {
        if (std::find(world.keys.begin(), world.keys.end(), kv.first) != world.keys.end()) continue;
        staged().erase(kv.first);
        emit_entry(peer, kv.first, nullptr, 0, count, delivered, sent);
        names += " -" + kv.first;
        ++deleted;
    }

    u32 total = 0;
    for (const auto& kv : *held) total += static_cast<u32>(kv.second.size());

    for (const xr_string& key : world.keys)
    {
        CTimerBase key_timer;
        key_timer.Start();
        const KeyEncode state = encode_live_key(L, m_idx, key);
        const u32 key_us = u32(key_timer.GetElapsed_sec() * 1000000.f);
        if (key_us > world.key_max_us) { world.key_max_us = key_us; world.key_max_name = key; }
        if (state == KeyEncode::SKIPPED) continue;

        const auto it = held->find(key);
        if (state == KeyEncode::ABSENT)
        {
            if (it == held->end()) continue;
            total -= static_cast<u32>(it->second.size());
            staged().erase(key);
            emit_entry(peer, key, nullptr, 0, count, delivered, sent);
            names += " -" + key;
            ++deleted;
            continue;
        }
        if (it != held->end() && it->second == s_scratch.buf) continue;

        // The cache is what the host holds: a refused entry is never recorded as
        // sent, so it is retried.
        const u32 len = static_cast<u32>(s_scratch.buf.size());
        if (pcstr cap = xrr_pstor_admit(staged(), total, XRR_PEER_MDATA_CAPS, key, s_scratch.buf))
        {
            if (world.over_cap.insert(key).second)
                Msg("![xrRazom][PeerMData] key '%s' over %s cap (%u B) — not reported until it "
                    "fits, the host keeps its last copy", key.c_str(), cap, len);
            continue;
        }
        world.over_cap.erase(key);

        emit_entry(peer, key, s_scratch.buf.data(), len, count, delivered, sent);
        names += " " + key;
        bytes += len;
        ++changed;
    }

    lua_pop(L, 1);   // m_data

    if (sent)
        sent = xrr_pstor_send_delta_chunk(peer, s_delta, count, XRR_PSTOR_MDATA);
    if (sent) delivered = s_emitted.size();
    xrr_pstor_commit_sent(cache, next, s_emitted, delivered);

    // A boundary logs even when nothing moved, telling it from one that never ran.
    const bool boundary = std::strcmp(reason, "tick") != 0;
    if (boundary || deleted || (s_sends && changed) || !sent)
    {
        string128 failed = "";
        if (!sent)
            xr_sprintf(failed, " — send failed, %u of %u entries sent, the rest retried",
                       static_cast<u32>(delivered), changed + deleted);
        Msg("%s[xrRazom][PeerMData] sweep(%s): %u keys, %u deleted (%u B)%s:%s",
            sent ? "" : "!", reason, changed, deleted, bytes, failed, names.c_str());
    }
}

// manifest, sub_filter — both from the one call, so the two can never be read
// a session apart.
void read_manifest(lua_State* L)
{
    lua_getglobal(L, "xrr_peer_mdata_manifest");
    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 1);
        Msg("![xrRazom][PeerMData] manifest unavailable — sweep disabled");
        return;
    }
    if (!xrr_lua_pcall(L, 0, 2, "PeerMData: manifest")) return;

    PeerMdataWorldState& world = *s_peer_world_state;
    if (lua_istable(L, -2))
    {
        const int key_count = static_cast<int>(lua_objlen(L, -2));
        world.keys.reserve(key_count > 0 ? key_count : 0);
        for (int i = 1; i <= key_count; ++i)
        {
            lua_rawgeti(L, -2, i);
            if (lua_type(L, -1) == LUA_TSTRING)
            {
                size_t klen = 0;
                const char* key = lua_tolstring(L, -1, &klen);
                if (klen && klen <= XRR_PEER_PSTOR_KEY_MAX)
                    world.keys.emplace_back(key, klen);
            }
            lua_pop(L, 1);
        }
    }

    if (lua_istable(L, -1))
    {
        lua_pushnil(L);
        while (lua_next(L, -2) != 0)
        {
            // lua_tolstring on a NUMBER key would rewrite it in place and break
            // the traversal — hence the exact type test, not lua_isstring.
            if (lua_type(L, -2) == LUA_TSTRING && lua_istable(L, -1))
            {
                size_t klen = 0;
                const char* key = lua_tolstring(L, -2, &klen);
                xr_vector<xr_string> subs;
                const int sub_count = static_cast<int>(lua_objlen(L, -1));
                for (int i = 1; i <= sub_count; ++i)
                {
                    lua_rawgeti(L, -1, i);
                    if (lua_type(L, -1) == LUA_TSTRING)
                    {
                        size_t sub_len = 0;
                        const char* sub = lua_tolstring(L, -1, &sub_len);
                        if (sub_len) subs.emplace_back(sub, sub_len);
                    }
                    lua_pop(L, 1);
                }
                if (!subs.empty()) world.subs[xr_string(key, klen)] = std::move(subs);
            }
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 2);
}

// Reached only behind a delivered blob: a failed apply leaves the channel
// disarmed. Keeps the cache the apply seeded for the first sweep to diff against.
void arm_channel(lua_State* L)
{
    read_manifest(L);
    PeerMdataWorldState& world = *s_peer_world_state;
    world.armed   = true;
    world.applied = false;
    world.next_ms = 0;
    Msg("[xrRazom][PeerMData] sweep armed: %u manifest keys, %u host-held",
        static_cast<u32>(world.keys.size()), static_cast<u32>(s_peer_session->cache.size()));
}

bool apply_blob(lua_State* L, const xr_vector<u8>& blob, u64 at)
{
    const u32 len = static_cast<u32>(blob.size());
    XrrReader rd(blob.data(), blob.size());
    pstor_read_value(rd, L);
    if (!lua_istable(L, -1))
    {
        lua_pop(L, 1);
        Msg("![xrRazom][PeerMData] load: blob did not decode to a table (%u B)", len);
        return false;
    }

    lua_getglobal(L, "xrr_peer_mdata_apply");
    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 2);
        Msg("![xrRazom][PeerMData] load: xrr_peer_mdata_apply missing — %u B dropped", len);
        return false;
    }
    lua_insert(L, -2);                  // fn, surrogate
    if (!xrr_lua_pcall(L, 1, 1, "PeerMData: apply")) return false;

    const u32 keys = static_cast<u32>(lua_tonumber(L, -1));
    lua_pop(L, 1);

    // Both clocks are the host's game time; the peer's is synced to it.
    const u64 now = xrr_game_time_now_ms();
    if (at && now > at)
        Msg("[xrRazom][PeerMData] load: applied %u keys (%u B), stored %u s of game time ago",
            keys, len, static_cast<u32>((now - at) / 1000));
    else
        Msg("[xrRazom][PeerMData] load: applied %u keys (%u B)", keys, len);
    return true;
}

} // namespace

// Peer

void xrr_peer_mdata_tick(XrrPeer& peer, lua_State* L)
{
    PeerMdataWorldState& world = *s_peer_world_state;
    if (!world.armed || !L || world.keys.empty()) return;
    const u32 now = Device.dwTimeGlobal;
    if (now < world.next_ms) return;
    world.next_ms = now + REPORT_PERIOD_MS;

    CTimerBase sweep_timer;
    sweep_timer.Start();
    sweep(peer, L, "tick");
    const u32 us = u32(sweep_timer.GetElapsed_sec() * 1000000.f);

    // On its own clock, never off a send: an UNCHANGED sweep's cost is the number
    // that matters. The first report is unconditional.
    ++world.runs;
    world.total_us += us;
    if (us > world.max_us) world.max_us = us;
    if (!world.timing_next_ms) { world.timing_next_ms = now + TIMING_PERIOD_MS; return; }
    if (now < world.timing_next_ms) return;
    world.timing_next_ms = now + TIMING_PERIOD_MS;
    if (s_timing || !world.timing_reported)
        Msg("[xrRazom][PeerMData] sweep: %u runs, max %uus, avg %uus (slowest key '%s' %uus)",
            world.runs, world.max_us, world.runs ? world.total_us / world.runs : 0,
            world.key_max_name.c_str(), world.key_max_us);
    world.timing_reported = true;
    world.runs = world.total_us = world.max_us = world.key_max_us = 0;
    world.key_max_name.clear();
}

void xrr_peer_mdata_send(XrrPeer& peer, lua_State* L, pcstr reason, bool final)
{
    if (!L) return;
    // save_state bodies read the level; without one, level.name() is an AV pcall cannot catch.
    pcstr const skip = !s_peer_world_state->armed ? "not armed"
                     : !xrr_world_ready()         ? "no live world"
                                                  : nullptr;
    if (skip)
    {
        // Only a skipped LAST boundary is an error: the next join re-applies the
        // host's old keys over live state.
        if (peer.net.is_session_active())
            Msg("%s[xrRazom][PeerMData] save skipped (%s): %s",
                final ? "!" : "", reason, skip);
        return;
    }

    if (!xrr_lua_call_safe(L, "xrr_peer_mdata_prime", 0))
        Msg("![xrRazom][PeerMData] prime failed (%s) — copy-class keys stay at their last fire",
            reason);
    sweep(peer, L, reason);
}

void xrr_peer_mdata_on_level_change(XrrPeer& peer, lua_State* L)
{
    xrr_peer_mdata_send(peer, L, "level change");
}

bool xrr_peer_mdata_apply(lua_State* L, const xr_vector<u8>& blob, u64 at)
{
    if (!L) return false;
    // No save_state prime ahead of the overlay: at world-create there is no
    // actor for those bodies to read.
    const bool kept = xrr_world_entry().keeps_own_world();
    if (blob.empty())
        Msg("[xrRazom][PeerMData] load: empty blob — nothing to overlay%s",
            kept ? ", host-held cache kept" : "");
    else if (!apply_blob(L, blob, at))
        return false;   // not applied, so never armed — the host keeps its copy

    // Seeded from the host's own key set, not a re-encode of live state: only
    // that lets the first sweep after arming delete a key a mod nil'd while the
    // channel was down. Seeded here — XrrPendingRestore drops the bytes on return.
    if (!kept)
    {
        XrrPstorByteMap& cache = s_peer_session->cache;
        cache.clear();
        if (!blob.empty() && !xrr_peer_mdata_split_blob(blob, cache))
        {
            cache.clear();
            Msg("![xrRazom][PeerMData] load: blob did not split — the first sweep re-sends every key");
        }
    }

    // Latched even with nothing applied: a first-time peer's own session is
    // what the channel exists to capture.
    s_peer_world_state->applied = true;
    return true;
}

void xrr_peer_mdata_fire_if_ready(XrrPeer&, lua_State* L)
{
    if (!L) return;
    if (s_peer_world_state->armed || !s_peer_world_state->applied) return;
    if (!xrr_lua_call_safe(L, "xrr_peer_mdata_prime", 0))
        Msg("![xrRazom][PeerMData] prime failed — the sweep reads a stale m_data");
    arm_channel(L);
}

// Host

void xrr_peer_mdata_handle(XrrUp& up)
{
    PeerPlayerData* pd = xrr_peer_data_for(up.host, up.sender);
    if (!pd) return;

    const size_t held_before = pd->mdata.size();
    const XrrPstorStoreStats st = xrr_pstor_store_delta_entries(
        up.rd, pd->mdata, XRR_PEER_MDATA_CAPS, pd->nickname.c_str(), "PeerMData");
    // Plain 5 s updates repeat the peer's own send line; only a shape change logs.
    if (st.erased || pd->mdata.size() != held_before)
        Msg("[xrRazom][PeerMData] %s: stored %u keys, %u deleted (%u held)",
            pd->nickname.c_str(), st.stored, st.erased, static_cast<u32>(pd->mdata.size()));

    // 0 means no alife is up, exactly when a departing peer's level-change delta
    // can land; it must not overwrite a real stamp.
    const u64 now = xrr_game_time_now_ms();
    if (now) pd->mdata_at = now;
}

void xrr_peer_mdata_assemble(const PeerPlayerData& pd, XrrWriter& out)
{
    if (pd.mdata.empty()) return;

    out.w_u8(PSTOR_TABLE);
    const size_t count_off = out.buf.size();
    out.w_u16(0);
    u16 count = 0;

    for (const auto& kv : pd.mdata)
    {
        out.w_u8(PSTOR_STRING);
        pstor_write_lua_str(out, kv.first.c_str(), kv.first.size());
        out.buf.insert(out.buf.end(), kv.second.begin(), kv.second.end());
        ++count;
    }

    pstor_patch_u16(out.buf, count_off, count);
}

bool xrr_peer_mdata_split_blob(const xr_vector<u8>& bytes, XrrPstorByteMap& out)
{
    // A v12/v13 sidecar's blob still carries the store stamp this channel once
    // wrote into it; it is not one of the peer's keys.
    constexpr pcstr LEGACY_STAMP_KEY = "__xrr_meta";

    if (bytes.empty()) return false;

    XrrReader rd(bytes.data(), bytes.size());
    if (rd.r_u8() != PSTOR_TABLE) return false;
    const u16 count = rd.r_u16();
    for (u16 i = 0; i < count && rd.good(); ++i)
    {
        if (rd.r_u8() != PSTOR_STRING) return false;
        const XrrStrView key_view = rd.r_str();
        if (!rd.good()) return false;
        xr_string key(key_view.ptr, key_view.len);
        const u8* value_begin = rd.cursor;
        if (!pstor_skip_value(rd)) return false;
        if (key != LEGACY_STAMP_KEY)
            out[std::move(key)].assign(value_begin, rd.cursor);
    }
    return rd.good();
}
