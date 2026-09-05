#include "stdafx.h"
#include "pch_script.h"
#include "xrr_peer_pstor.h"
#include "xrr_pstor_serialize.h"
#include "xrr_pstor_essentials.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_world_entry.h"   // SNAPSHOT_END clears the first-update wait
#include "../player/xrr_player_manager.h"
#include "../player/xrr_peer_db.h"
#include "../core/xrr_lua_call.h"
#include "../ai/xrr_ai_broadcast.h"   // XRR_BULK_CHUNK_BYTES
#include "xrr_pstor_types.h"          // PSTOR_* tags (field-set parsing)
#include <map>
#include <set>
#include <cstring>

namespace
{

constexpr u32 REPORT_PERIOD_MS = 5000;

// Session state (file-static, reset by xrr_peer_pstor_reset). Baseline maps
// key → last-reported PSTOR bytes; the reporter stays disarmed until the join
// RESTORE seeds it (§5.6 — a fresh VM's first diff must never read as a mass
// delete of the peer's own PeerDb keys).
bool s_armed = false;
u32  s_next_report_ms = 0;
u32  s_restore_applied = 0;
std::map<xr_string, xr_vector<u8>> s_baseline;

// Host-provenance baseline (§5.3): key → the host's last-delivered PSTOR
// bytes for dual-writer task-id keys. Fields present here are host-owned —
// own-only capture excludes them, and the merge-apply removes ones the host
// dropped since its last delivery.
std::map<xr_string, xr_vector<u8>> s_host_baseline;

// Stage 2 m_data surrogate (§7). The blob arrives in Phase A but is applied at
// the world-ready point, so it waits here in the meantime. s_mdata_armed gates
// the harvest: it flips at the fire, not at receipt, because a peer that left
// before the restore applied would otherwise report its un-restored m_data and
// erase the host's copy.
constexpr int MDATA_DEPTH = 8;
// Depth the full-blob encode leaves each key's VALUE at: pstor_write_value
// spends one level on the enclosing m_data table. The rotation encodes single
// values, so it must start one level down or the same table would serialise to
// different bytes depending on which path produced it.
constexpr int MDATA_VALUE_DEPTH = MDATA_DEPTH - 1;
xr_vector<u8> s_mdata_stash;
bool s_mdata_pending = false;
bool s_mdata_armed   = false;

using ByteMap = std::map<xr_string, xr_vector<u8>>;

// Stage 3 rotation (§7c): the m_data channel's continuous-reliability half.
// One manifest key is re-encoded per reporter tick and diffed against its
// cached bytes; a change re-ships the whole blob, concatenated from the caches
// so the other keys are never re-encoded. Per-tick cost is therefore
// O(largest single key), not O(manifest) — the manifest can grow toward the
// ~83-mod horizon without the main thread noticing, only the refresh window
// (manifest_count × tick) widens.
constexpr char MDATA_META_KEY[] = "__xrr_meta";
xr_vector<xr_string> s_mdata_keys;      // manifest, read once when the rotation arms
ByteMap   s_mdata_cache;                // key → last-shipped PSTOR value bytes
size_t    s_mdata_rot     = 0;
u32       s_mdata_next_ms = 0;
u32       s_mdata_max_us  = 0;          // slowest encode of the current rotation
xr_string s_mdata_max_key;

// ── PSTOR field-set parsing (top level of a serialized table value) ──────────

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

bool skip_pstor_value(XrrReader& rd)
{
    switch (rd.r_u8())
    {
    case PSTOR_NIL:    return rd.good();
    case PSTOR_BOOL:   rd.r_u8();  return rd.good();
    case PSTOR_NUMBER: rd.r_u64(); return rd.good();
    case PSTOR_STRING: rd.r_str(); return rd.good();
    case PSTOR_TABLE:
    {
        const u16 n = rd.r_u16();
        for (u16 i = 0; i < n && rd.good(); ++i)
            if (!skip_pstor_value(rd) || !skip_pstor_value(rd)) return false;
        return rd.good();
    }
    default: return false;
    }
}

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
        if (!skip_pstor_value(rd)) return false;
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

// Push the live pstor value for key (or nil). Stack +1.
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

// The live task-id set (task_manager.get_task_manager().task_info keys) — the
// lifecycle-GC authority: a task-id bucket key whose task is gone stops being
// captured, so the ordinary diff emits its DELETE and the host copy dies too.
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

// Push a table holding only the value's OWN fields — the ones absent from the
// host-provenance baseline for this key (§5.3: own-only by construction; a
// peer overwrite of a host-named field needs no capture, the host wins on
// redelivery). Value table expected at -1; pushes the own-table. Returns the
// own-field count.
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

// Serialize every capturable actor-pstor key: string-keyed, codec-
// representable, within caps. Non-essential keys capture whole; task-id keys
// capture their OWN table fields only (host baseline excluded) and are
// GC'd against the live task registry — a finished task's key simply stops
// being captured, so the diff emits its DELETE and the host copy dies too.
// Other essentials never capture (host redelivers every join). A key over the
// value cap keeps its previous baseline bytes (the host's stored copy stays
// the last good value) instead of reading as a delete.
bool snapshot_capturable(lua_State* L, ByteMap& out, u32& over_cap)
{
    if (!xrr_lua_collect_table(L, "xrr_get_actor_pstor", "PeerPstor: xrr_get_actor_pstor()"))
        return false;

    const std::set<xr_string> live_tasks = live_task_ids(L);

    // GC the host-provenance baseline against the same live-task registry: a
    // repeatable task's completed instance must not poison the next one's
    // merge with a stale "host-owned" field set (§5.3).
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

void send_delta_chunk(XrrNetManager* mgr, XrrWriter& w, size_t count_off, u16& count)
{
    if (count == 0) return;
    pstor_patch_u16(w.buf, count_off, count);
    mgr->send_to_host_reliable(XrrMsgType::PEER_PSTOR, w.buf);
    w.buf.clear();
    w.w_u8(XRR_PSTOR_DELTA);
    w.w_u16(0);
    count = 0;
}

// Host side: flush one RESTORE chunk to a specific connection and re-arm the
// writer for the next one. No-op when count == 0 — the terminator send at the
// end of xrr_peer_pstor_send_restore is a separate, unconditional call.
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
    const size_t count_off = 1;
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
            send_delta_chunk(mgr, w, count_off, count);
    }
    for (const auto& kv : s_baseline)
    {
        if (now.count(kv.first)) continue;
        w.w_str(kv.first.c_str());
        w.w_u16(0);
        ++deleted; ++count;
        if (w.buf.size() > XRR_BULK_CHUNK_BYTES - 256)
            send_delta_chunk(mgr, w, count_off, count);
    }
    send_delta_chunk(mgr, w, count_off, count);

    if (changed || deleted || over_cap)
        Msg("[xrRazom][PeerPstor] report(%s): %u keys, %u deleted (%u B)%s",
            reason, changed, deleted, bytes, over_cap ? " — some keys over cap, dropped" : "");
    if (over_cap)
        Msg("![xrRazom][PeerPstor] %u key(s) over cap at capture — not reported", over_cap);

    s_baseline = std::move(now);
}

// ── Host side: store a peer's delta ──────────────────────────────────────────

void handle_delta(XrrNetManager* mgr, XrrReader& rd, HSteamNetConnection sender)
{
    PeerPlayerData* pd = xrr_peer_data_for_conn(mgr, sender);
    if (!pd) return;

    const u16 count = rd.r_u16();
    u16 stored = 0, erased = 0;
    for (u16 i = 0; i < count && rd.good(); ++i)
    {
        XrrStrView key = rd.r_str();
        const u16 len = rd.r_u16();
        if (!rd.good() || key.len == 0 || key.len > XRR_PEER_PSTOR_KEY_MAX
            || len > XRR_PEER_PSTOR_VALUE_MAX)
        {
            Msg("![xrRazom][PeerPstor] %s: malformed entry (key=%u len=%u) — chunk dropped",
                pd->nickname.c_str(), key.len, len);
            return;
        }
        xr_string k(key.ptr, key.len);
        if (len == 0)
        {
            erased += pd->pstor.erase(k) ? 1 : 0;
            continue;
        }
        xr_vector<u8> value(len);
        rd.r_raw(value.data(), len);
        if (!rd.good()) return;

        if (!pd->pstor.count(k) && pd->pstor.size() >= XRR_PEER_PSTOR_COUNT_MAX)
        {
            Msg("![xrRazom][PeerPstor] %s: key '%s' over count cap — dropped",
                pd->nickname.c_str(), k.c_str());
            continue;
        }
        u32 total = static_cast<u32>(len);
        for (const auto& kv : pd->pstor)
            if (kv.first != k) total += static_cast<u32>(kv.second.size());
        if (total > XRR_PEER_PSTOR_TOTAL_MAX)
        {
            Msg("![xrRazom][PeerPstor] %s: key '%s' over bucket cap — dropped",
                pd->nickname.c_str(), k.c_str());
            continue;
        }
        pd->pstor[std::move(k)] = std::move(value);
        ++stored;
    }
    if (stored || erased)
        Msg("[xrRazom][PeerPstor] %s: stored %u keys, %u deleted (%u held)",
            pd->nickname.c_str(), stored, erased, static_cast<u32>(pd->pstor.size()));
}

// ── Host side: store a peer's m_data blob (§7) ───────────────────────────────
// Opaque bytes — the host never deserialises them; the manifest that produced
// them lives peer-side and only the peer reads them back.

void handle_mdata(XrrNetManager* mgr, XrrReader& rd, HSteamNetConnection sender)
{
    PeerPlayerData* pd = xrr_peer_data_for_conn(mgr, sender);
    if (!pd) return;

    const u32 len = rd.r_u32();
    if (!rd.good()) return;
    if (len > XRR_PEER_PSTOR_TOTAL_MAX)
    {
        Msg("![xrRazom][PeerPstor] %s: mdata blob %u B over cap — dropped",
            pd->nickname.c_str(), len);
        return;
    }
    xr_vector<u8> blob(len);
    if (len) rd.r_raw(blob.data(), len);
    if (!rd.good()) return;

    pd->mdata_blob = std::move(blob);
    Msg("[xrRazom][PeerPstor] %s: mdata stored %u B", pd->nickname.c_str(), len);
}

// ── Peer side: stash the blob, arm the world-ready fire ──────────────────────
// A len == 0 restore is not "nothing happened" — it is a first-time peer, and
// landing it is what lets the fire arm the harvest.

void handle_mdata_restore(XrrReader& rd)
{
    const u32 len = rd.r_u32();
    if (!rd.good() || len > XRR_PEER_PSTOR_TOTAL_MAX)
    {
        Msg("![xrRazom][PeerMData] restore: bad length %u — ignored", len);
        return;
    }
    s_mdata_stash.resize(len);
    if (len) rd.r_raw(s_mdata_stash.data(), len);
    if (!rd.good())
    {
        s_mdata_stash.clear();
        return;
    }
    s_mdata_pending = true;
    Msg("[xrRazom][PeerMData] restore: %u B stashed — fires at world-ready", len);
}

// ── Peer side: own-bucket overlay for task-id keys (§6) ──────────────────────
// The bucket value holds own-only fields; overlay them onto the already-
// applied host value WITHOUT touching host-named fields (host wins). No live
// table yet → the own value stands whole via the plain apply.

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

// ── Peer side: apply the RESTORE, seed the baseline, arm on terminator ───────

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

        // Seed the baseline with the host's exact bytes — APPLIED keys only. A
        // key that failed to apply (no actor yet) must not enter the baseline:
        // absent from the live pstor, it would diff as a delete and erase the
        // host's stored copy. Unseeded, it is simply retried next rejoin.
        // (First re-serialize of a table value may differ in field order and
        // emit one spurious idempotent delta; the baseline self-corrects.)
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

// ── Peer side: the fire-free m_data rotation (§7c) ───────────────────────────

// One manifest key's live value, encoded as the full-blob writer would encode
// it. The Lua side reads m_data directly, so nothing here fires the save_state
// registry. False = the key is absent, which the caller treats as a delete.
bool encode_live_key(lua_State* L, const xr_string& key, xr_vector<u8>& out)
{
    lua_getglobal(L, "xrr_peer_mdata_live_key");
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return false; }
    lua_pushlstring(L, key.c_str(), key.size());
    if (!xrr_lua_pcall(L, 1, 1, "PeerMData: live key")) return false;

    const bool live = !lua_isnil(L, -1);
    if (live)
    {
        XrrWriter w;
        pstor_write_value(w, L, -1, MDATA_VALUE_DEPTH);
        out = std::move(w.buf);
    }
    lua_pop(L, 1);
    return live;
}

// Record each top-level key's value bytes from an assembled blob, so a boundary
// harvest re-seeds the caches with exactly what the host now holds. The stamp
// is skipped deliberately: it is re-made at every assembly, and caching it
// would make the next visit to every key read as changed.
bool split_mdata_blob(const xr_vector<u8>& bytes, ByteMap& out)
{
    XrrReader rd(bytes.data(), bytes.size());
    if (rd.r_u8() != PSTOR_TABLE) return false;
    const u16 n = rd.r_u16();
    for (u16 i = 0; i < n && rd.good(); ++i)
    {
        if (rd.r_u8() != PSTOR_STRING) return false;
        const XrrStrView k = rd.r_str();
        if (!rd.good()) return false;
        xr_string key(k.ptr, k.len);
        const u8* value_begin = rd.p;
        if (!skip_pstor_value(rd)) return false;
        if (key != MDATA_META_KEY)
            out[std::move(key)].assign(value_begin, rd.p);
    }
    return rd.good();
}

// Concatenate the cached bytes into a whole blob — no key is re-encoded — and
// append the capture stamp, which lives only here and never in a cache entry
// (§7c: diff on pre-stamp bytes, always).
void assemble_mdata_blob(XrrWriter& body, lua_State* L, pcstr reason)
{
    body.w_u8(PSTOR_TABLE);
    const size_t count_off = body.buf.size();
    body.w_u16(0);
    u16 count = 0;

    for (const auto& kv : s_mdata_cache)
    {
        body.w_u8(PSTOR_STRING);
        pstor_write_lua_str(body, kv.first.c_str(), kv.first.size());
        body.buf.insert(body.buf.end(), kv.second.begin(), kv.second.end());
        ++count;
    }

    lua_getglobal(L, "xrr_peer_mdata_stamp");
    if (!lua_isfunction(L, -1))
        lua_pop(L, 1);
    else
    {
        lua_pushstring(L, reason);
        if (xrr_lua_pcall(L, 1, 1, "PeerMData: stamp"))
        {
            body.w_u8(PSTOR_STRING);
            pstor_write_lua_str(body, MDATA_META_KEY, sizeof(MDATA_META_KEY) - 1);
            pstor_write_value(body, L, -1, MDATA_VALUE_DEPTH);
            lua_pop(L, 1);
            ++count;
        }
    }

    pstor_patch_u16(body.buf, count_off, count);
}

// Frame an assembled body as sub 0x02 and ship it. Over-cap is loud and keeps
// the caches: the host's stored copy stays the last good one.
bool ship_mdata_blob(XrrNetManager* mgr, const xr_vector<u8>& body, pcstr context)
{
    const u32 len = static_cast<u32>(body.size());
    if (len > XRR_PEER_PSTOR_TOTAL_MAX)
    {
        Msg("![xrRazom][PeerMData] %s: blob %u B over cap — not reported", context, len);
        return false;
    }
    XrrWriter w;
    w.w_u8(XRR_PSTOR_MDATA);
    w.w_u32(len);
    w.buf.insert(w.buf.end(), body.begin(), body.end());
    mgr->send_to_host_reliable(XrrMsgType::PEER_PSTOR, w.buf);
    return true;
}

void reset_mdata_rotation()
{
    s_mdata_keys.clear();
    s_mdata_cache.clear();
    s_mdata_rot     = 0;
    s_mdata_next_ms = 0;
    s_mdata_max_us  = 0;
    s_mdata_max_key.clear();
}

// Arm the rotation at world-ready: read the manifest once, then cache every
// key's current bytes WITHOUT sending. Seeding against post-fire reality is
// what stops the first rotation from emitting one send per manifest key.
void seed_mdata_rotation(lua_State* L)
{
    reset_mdata_rotation();

    if (!xrr_lua_collect_table(L, "xrr_peer_mdata_manifest", "PeerMData: manifest"))
    {
        Msg("![xrRazom][PeerMData] manifest unavailable — rotation disabled");
        return;
    }
    const int n = static_cast<int>(lua_objlen(L, -1));
    s_mdata_keys.reserve(n > 0 ? n : 0);
    for (int i = 1; i <= n; ++i)
    {
        lua_rawgeti(L, -1, i);
        if (lua_isstring(L, -1))
        {
            size_t klen = 0;
            const char* k = lua_tolstring(L, -1, &klen);
            if (klen && klen <= XRR_PEER_PSTOR_KEY_MAX)
                s_mdata_keys.emplace_back(k, klen);
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);

    for (const xr_string& key : s_mdata_keys)
    {
        xr_vector<u8> bytes;
        if (encode_live_key(L, key, bytes))
            s_mdata_cache[key] = std::move(bytes);
    }
    Msg("[xrRazom][PeerMData] rotation armed: %u/%u manifest keys live",
        static_cast<u32>(s_mdata_cache.size()), static_cast<u32>(s_mdata_keys.size()));
}

bool mdata_dump_timing(lua_State* L)
{
    lua_getglobal(L, "xrr_peer_mdata");
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return false; }
    lua_getfield(L, -1, "dump_timing");
    const bool on = lua_toboolean(L, -1) != 0;
    lua_pop(L, 2);
    return on;
}

// Decode the stashed blob and hand it to the Lua overlay (which fires
// save_state, then load_state).
void apply_stashed_mdata(lua_State* L, u32 len)
{
    XrrReader rd(s_mdata_stash.data(), s_mdata_stash.size());
    pstor_read_value(rd, L);
    s_mdata_stash.clear();
    if (!lua_istable(L, -1))
    {
        lua_pop(L, 1);
        Msg("![xrRazom][PeerMData] load: blob did not decode to a table (%u B)", len);
        return;
    }

    lua_getglobal(L, "xrr_peer_mdata_apply");
    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 2);
        Msg("![xrRazom][PeerMData] load: xrr_peer_mdata_apply missing — %u B dropped", len);
        return;
    }
    lua_insert(L, -2);                  // fn, surrogate
    if (!xrr_lua_pcall(L, 1, 1, "PeerMData: apply")) return;

    const u32 keys = static_cast<u32>(lua_tonumber(L, -1));
    lua_pop(L, 1);
    Msg("[xrRazom][PeerMData] load: applied %u keys (%u B)", keys, len);
}

} // namespace

// ── Public entry points ──────────────────────────────────────────────────────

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
    xrr_peer_mdata_send(mgr, L, "level change");
    // Disarmed until the rejoin's RESTORE re-seeds the baseline — the fresh
    // VM's near-empty pstor must never diff as a mass delete. The m_data
    // surrogate disarms for the same reason: the new VM's m_data is a fresh
    // skeleton until the rejoin's blob lands and fires.
    s_armed = false;
    s_baseline.clear();
    s_host_baseline.clear();
    s_restore_applied = 0;
    s_mdata_stash.clear();
    s_mdata_pending = false;
    s_mdata_armed   = false;
    reset_mdata_rotation();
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
        // No local table to merge into — plain replace, but still record the
        // delivery as the provenance baseline.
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
    // Host-deleted fields: in the previous delivery, absent from this one —
    // host-owned and host-deleted, so they leave the local table too (§6).
    for (const FieldKey& f : prev_fields)
    {
        if (incoming_fields.count(f)) continue;
        if (f.is_num) lua_pushnumber(L, f.num);
        else          lua_pushlstring(L, f.str.c_str(), f.str.size());
        lua_pushnil(L);
        lua_rawset(L, -4);              // live at -4 under k, nil
        ++dropped_n;
    }
    // Own fields that survived the merge (gate G1/G4's log evidence).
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
        handle_mdata(mgr, rd, sender);
    else if (sub == XRR_PSTOR_MDATA_RESTORE && !mgr->is_host())
        handle_mdata_restore(rd);
    else if (sub == XRR_PSTOR_SNAPSHOT_END && !mgr->is_host())
    {
        // A re-clear, not the clear. dispatch_typed releases the wait where
        // SNAPSHOT_END is HELD, and the gate is closed on every path the group
        // is sent on — false from the peer's OnLoadLevel until the binder's
        // first update flips it, and the owed group answers a CLIENT_READY sent
        // from the actor's net_Spawn. So this normally runs at the replay, with
        // the flag already down, and stands alone only for a group that finds
        // the dispatch gate open.
        xrr_world_entry().clear_actor_state_pending();
        Msg("[xrRazom] SNAPSHOT_END received — actor snapshot complete");
    }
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
    s_mdata_stash.clear();
    s_mdata_pending = false;
    s_mdata_armed   = false;
    reset_mdata_rotation();
}

// ── Stage 2: the m_data surrogate (§7) ───────────────────────────────────────

void xrr_peer_mdata_send(XrrNetManager* mgr, lua_State* L, pcstr reason, bool final)
{
    if (!mgr || mgr->is_host() || !L) return;
    if (!s_mdata_armed)
    {
        // A skipped LAST harvest is the §7b rollback shape: the host keeps its
        // old blob and the next join re-applies it over live state. Only the
        // final boundary earns the error prefix — the level-change call is
        // structurally unarmed on both the join-side and leave-side
        // ChangeLevel, and an alarm that fires every session carries nothing.
        // Session-gated so a solo quit stays silent either way.
        if (mgr->is_session_active())
            Msg("%s[xrRazom][PeerMData] save skipped (%s): not armed",
                final ? "!" : "", reason);
        return;
    }

    lua_getglobal(L, "xrr_peer_mdata_collect");
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return; }
    lua_pushstring(L, reason);
    if (!xrr_lua_pcall(L, 1, 1, "PeerMData: collect")) return;
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return; }

    XrrWriter body;
    pstor_write_value(body, L, -1, MDATA_DEPTH);
    lua_pop(L, 1);

    if (!ship_mdata_blob(mgr, body.buf, reason)) return;
    Msg("[xrRazom][PeerMData] save: %u B (%s)", static_cast<u32>(body.buf.size()), reason);

    // The rotation resumes from this snapshot instead of re-discovering it one
    // key at a time — every cache entry now matches what the host holds. Only
    // committed whole: a half-parsed split would ship blobs missing keys, and
    // the host stores what it is sent.
    ByteMap fresh;
    if (split_mdata_blob(body.buf, fresh))
    {
        s_mdata_cache = std::move(fresh);
        s_mdata_rot = 0;
    }
    else
        Msg("![xrRazom][PeerMData] save(%s): blob did not split — rotation cache kept", reason);
}

void xrr_peer_mdata_tick(XrrNetManager* mgr, lua_State* L)
{
    if (!mgr || mgr->is_host() || !s_mdata_armed || !L || s_mdata_keys.empty()) return;
    const u32 now = Device.dwTimeGlobal;
    if (now < s_mdata_next_ms) return;
    s_mdata_next_ms = now + REPORT_PERIOD_MS;

    const xr_string& key = s_mdata_keys[s_mdata_rot];
    const bool wrapped = ++s_mdata_rot >= s_mdata_keys.size();
    if (wrapped) s_mdata_rot = 0;

    CTimerBase encode_timer;
    encode_timer.Start();
    xr_vector<u8> bytes;
    const bool live = encode_live_key(L, key, bytes);
    const u32 us = u32(encode_timer.GetElapsed_sec() * 1000000.f);
    if (us > s_mdata_max_us) { s_mdata_max_us = us; s_mdata_max_key = key; }

    auto it = s_mdata_cache.find(key);
    const bool had_prev = it != s_mdata_cache.end();
    xr_vector<u8> prev_bytes;
    if (had_prev) prev_bytes = it->second;

    bool changed;
    if (!live)
    {
        changed = had_prev;
        if (changed) s_mdata_cache.erase(key);
    }
    else
    {
        changed = !had_prev || it->second != bytes;
        if (changed) s_mdata_cache[key] = std::move(bytes);
    }

    if (changed)
    {
        XrrWriter body;
        assemble_mdata_blob(body, L, "tick");
        if (ship_mdata_blob(mgr, body.buf, "tick"))
            Msg("[xrRazom][PeerMData] tick: '%s' %uus, %u B",
                key.c_str(), us, static_cast<u32>(body.buf.size()));
        else
        {
            // Ship rejected (over cap): the cache commit above got ahead of the
            // send — roll this key back so the next visit re-diffs as changed
            // and retries, instead of the failed send being recorded as sent.
            if (had_prev) s_mdata_cache[key] = std::move(prev_bytes);
            else          s_mdata_cache.erase(key);
        }
    }

    if (wrapped)
    {
        if (s_mdata_max_us && mdata_dump_timing(L))
            Msg("[xrRazom][PeerMData] rot: max '%s' %uus", s_mdata_max_key.c_str(), s_mdata_max_us);
        s_mdata_max_us = 0;
        s_mdata_max_key.clear();
    }
}

void xrr_peer_mdata_fire_if_ready(XrrNetManager* mgr, lua_State* L)
{
    if (!mgr || mgr->is_host() || !s_mdata_pending || !L) return;
    s_mdata_pending = false;
    // Armed even with nothing to apply: a first-time peer has no stored blob,
    // and its session's state is exactly what the harvest exists to capture.
    s_mdata_armed = true;

    const u32 len = static_cast<u32>(s_mdata_stash.size());
    if (len == 0)
    {
        // A first-time peer applies nothing, so nothing has fired save_state and
        // its m_data is an unpopulated skeleton — the live read below would see
        // an empty table and no mod would have aliased its state into it yet.
        // One fire here, the same one a restoring peer pays inside apply(),
        // closes that gap at the earliest possible point (§7c).
        if (!xrr_lua_call_safe(L, "xrr_peer_mdata_prime", 0))
            Msg("![xrRazom][PeerMData] prime failed — first session reads an empty m_data");
        Msg("[xrRazom][PeerMData] load: no stored blob — harvest armed");
    }
    else
        apply_stashed_mdata(L, len);

    // Unconditional, including the apply's error paths: without a seeded cache
    // the rotation self-gates off and the channel silently reverts to
    // boundary-only.
    seed_mdata_rotation(L);
}

void xrr_peer_mdata_send_restore(HSteamNetConnection conn, u64 netid)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;
    const xr_string nick = mgr->get_player_manager()->peer_nickname(netid);
    const PeerPlayerData* pd = mgr->peer_db().find(nick.c_str());
    const u32 len = pd ? static_cast<u32>(pd->mdata_blob.size()) : 0;

    XrrWriter w;
    w.w_u8(XRR_PSTOR_MDATA_RESTORE);
    w.w_u32(len);
    if (len)
        w.buf.insert(w.buf.end(), pd->mdata_blob.begin(), pd->mdata_blob.end());
    XrrRpcDispatcher::send_reliable(conn, XrrMsgType::PEER_PSTOR, w.buf);

    Msg("[xrRazom][PeerMData] restore → %s: %u B", nick.c_str(), len);
}
