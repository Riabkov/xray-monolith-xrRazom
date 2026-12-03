#include "stdafx.h"
#include "pch_script.h"
#include "xrr_item_se_data.h"
#include "xrr_pstor_serialize.h"
#include "xrr_world_seed.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lifetime.h"
#include "../core/xrr_lua_call.h"
#include "../net/xrr_net_manager.h"
#include "../core/xrr_engine_bridge.h"
#include "inventory_item.h"
#include "ai_space.h"
#include "script_engine.h"
#include "Level.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife_Items.h"
#include <algorithm>
#include <cstring>

// Reserved, like the stripped "name": an se_object key spelled this would route
// into the m_data apply instead of se_save_var.
static const char  MDATA_KEY[]  = "m_data";
static const size_t MDATA_KEYLEN = sizeof(MDATA_KEY) - 1;

// A depth, not a flag: an apply nests inside a Lua-bracketed one and must not end it.
static u32 s_applying_depth = 0;

// A prime whose save_state handler threw never completes; past the ceiling the
// join is served without riders rather than hanging.
struct ItemSeDataLevelState
{
    // Not reset at the ceiling: a replayed CLIENT_READY re-asks in the same frame and
    // would start a fresh hold, deferring the join forever.
    u32 mdata_hold_since = 0;
};
static XrrPerLevel<ItemSeDataLevelState> s_level;
static constexpr u32 MDATA_HOLD_MAX_MS = 30000;

// "name" is se_save_var's per-id metadata, which the receiver re-derives.
static bool item_se_strip_key(const char* key, size_t length)
{
    return (length == 4 && std::strncmp(key, "name", 4) == 0);
}

static lua_State* xrr_game_lua()
{
    if (!g_pGameLevel) return nullptr;
    return ai().script_engine().lua();
}

// On success leaves only se_object[id] above the caller's stack.
static bool push_se_object_for_id(lua_State* L, u16 id)
{
    const int base = lua_gettop(L);

    lua_getglobal(L, "alife_storage_manager");          // [asm]
    if (!lua_istable(L, -1)) { lua_settop(L, base); return false; }

    lua_getfield(L, -1, "get_state");                   // [asm, get_state]
    if (!lua_isfunction(L, -1)) { lua_settop(L, base); return false; }
    if (lua_pcall(L, 0, 1, 0) != 0)                     // [asm, state]
    {
        Msg("![xrRazom][se-data] get_state: %s", lua_tostring(L, -1));
        lua_settop(L, base);
        return false;
    }
    if (!lua_istable(L, -1)) { lua_settop(L, base); return false; }

    lua_getfield(L, -1, "se_object");                   // [asm, state, se_object]
    if (!lua_istable(L, -1)) { lua_settop(L, base); return false; }

    lua_pushnumber(L, static_cast<lua_Number>(id));     // [asm, state, se_object, id]
    lua_gettable(L, -2);                                // [asm, state, se_object, se_object[id]]
    if (!lua_istable(L, -1)) { lua_settop(L, base); return false; }

    lua_insert(L, base + 1);                            // [se_object[id], asm, state, se_object]
    lua_settop(L, base + 1);                            // [se_object[id]]
    return true;
}

// Items only: the seed captures fixtures through this same writer.
static u16 write_item_mdata_pair(XrrWriter& writer, lua_State* L, u16 item_id, bool for_cut)
{
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return 0;
    CSE_Abstract* se = alife->objects().object(item_id, true);
    if (!se || !smart_cast<CSE_ALifeItem*>(se)) return 0;

    const int base = lua_gettop(L);
    lua_getglobal(L, "xrr_item_mdata_capture");
    if (!lua_isfunction(L, -1)) { lua_settop(L, base); return 0; }
    lua_pushnumber(L, static_cast<lua_Number>(item_id));
    lua_pushboolean(L, for_cut);
    if (!xrr_lua_pcall(L, 2, 1, "xrr_item_mdata_capture") || !lua_istable(L, -1))
    {
        lua_settop(L, base);
        return 0;
    }

    // The set table spends a level, so its values keep the full depth 8.
    pstor_write_lua_str(writer, MDATA_KEY, MDATA_KEYLEN);
    pstor_write_mdata_value(writer, L, -1, 8 + 1);
    lua_settop(L, base);
    return 1;
}

static void xrr_write_item_se_data(XrrWriter& writer, u16 item_id, bool for_cut)
{
    const size_t count_off = writer.buf.size();
    writer.w_u16(0);

    lua_State* L = xrr_game_lua();
    if (!L) return;

    u16 count = 0;

    // Not an early return on a missing entry: an item can carry riders alone.
    if (push_se_object_for_id(L, item_id))               // [se_object[id]]
    {
        lua_pushnil(L);
        while (lua_next(L, -2) != 0)                     // key @ -2, value @ -1
        {
            // Type-check first: lua_tolstring on a number key converts it in place
            // and corrupts lua_next.
            if (lua_type(L, -2) == LUA_TSTRING)
            {
                size_t klen = 0;
                const char* key = lua_tolstring(L, -2, &klen);
                const int vt = lua_type(L, -1);
                if (!item_se_strip_key(key, klen)
                    && vt != LUA_TFUNCTION && vt != LUA_TUSERDATA && vt != LUA_TTHREAD)
                {
                    pstor_write_lua_str(writer, key, klen);
                    pstor_write_value(writer, L, -1, 6);      // depth 6: nested PDA "info"
                    ++count;
                }
            }
            lua_pop(L, 1);                               // pop value, keep key for lua_next
        }
        lua_pop(L, 1);                                   // pop se_object[id]
    }

    count += write_item_mdata_pair(writer, L, item_id, for_cut);

    pstor_patch_u16(writer.buf, count_off, count);
}

bool xrr_se_apply_in_progress() { return s_applying_depth != 0; }
void xrr_se_apply_enter() { ++s_applying_depth; }
void xrr_se_apply_leave() { if (s_applying_depth) --s_applying_depth; }

namespace
{
    struct ApplyingGuard
    {
        ApplyingGuard() { xrr_se_apply_enter(); }
        ~ApplyingGuard() { xrr_se_apply_leave(); }
    };
}

static bool is_mdata_key(const XrrStrView& key)
{
    return key.len == MDATA_KEYLEN && std::memcmp(key.ptr, MDATA_KEY, MDATA_KEYLEN) == 0;
}

// The m_data pair's byte range, key included.
static bool find_mdata_pair(const xr_vector<u8>& blob, size_t& begin, size_t& end)
{
    if (blob.empty()) return false;
    XrrReader rd(blob.data(), blob.size());
    const u16 count = rd.r_u16();
    for (u16 i = 0; i < count && rd.good(); ++i)
    {
        const size_t at = size_t(rd.cursor - blob.data());
        const XrrStrView key = rd.r_str();
        if (!rd.good() || !pstor_skip_value(rd)) return false;
        if (is_mdata_key(key))
        {
            begin = at;
            end   = size_t(rd.cursor - blob.data());
            return true;
        }
    }
    return false;
}

bool xrr_se_blob_states_mdata(const xr_vector<u8>& blob)
{
    size_t begin = 0, end = 0;
    return find_mdata_pair(blob, begin, end);
}

void xrr_se_blob_keep_mdata(xr_vector<u8>& incoming, const xr_vector<u8>& stored)
{
    size_t begin = 0, end = 0;
    if (xrr_se_blob_states_mdata(incoming) || !find_mdata_pair(stored, begin, end)) return;
    if (incoming.empty())
        incoming.assign(2, 0);   // count 0
    XrrReader rd(incoming.data(), incoming.size());
    const u16 count = rd.r_u16();
    incoming.insert(incoming.end(), stored.begin() + begin, stored.begin() + end);
    pstor_patch_u16(incoming, 0, u16(count + 1));
}

// Lua xrr_item_mdata_ready, with no join hold around it. A throwing predicate is logged
// by the pcall and counts as ready, for the same reason as the hold's ceiling.
static bool mdata_primed(lua_State* L)
{
    const int base = lua_gettop(L);
    lua_getglobal(L, "xrr_item_mdata_ready");
    if (!lua_isfunction(L, -1)) { lua_settop(L, base); return true; }
    const bool ready = !xrr_lua_pcall(L, 0, 1, "xrr_item_mdata_ready")
                    || lua_toboolean(L, -1) != 0;
    lua_settop(L, base);
    return ready;
}

// Called inside the apply guard, so what a handler derives with se_save_var stays local.
// Lua holds the notice until its m_data prime has run.
static void raise_item_data_applied(lua_State* L, u16 item_id)
{
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife || !smart_cast<CSE_ALifeItem*>(alife->objects().object(item_id, true))) return;
    lua_pushnumber(L, static_cast<lua_Number>(item_id));
    xrr_lua_call_safe(L, "xrr_raise_item_data_applied", 1);
}

static bool is_item_id(u16 id)
{
    const CALifeSimulator* alife = ai().get_alife();
    return alife && smart_cast<CSE_ALifeItem*>(alife->objects().object(id, true));
}

static void drop_se_keys_except(lua_State* L, u16 id, const xr_vector<xr_string>& kept);

void xrr_read_item_se_data(XrrReader& rd, u16 new_item_id, XrrSeHalves halves)
{
    const u16 count = rd.r_u16();
    if (count == 0) return;

    lua_State* L = xrr_game_lua();
    if (!L)
    {
        Msg("![xrRazom][se-data] apply for id=%u skipped: no lua_State", new_item_id);
        return;
    }

    // u16(-1) consumes without applying: a reader must be able to skip its own field.
    const bool apply      = (new_item_id != u16(-1));
    const bool apply_se   = apply && halves != XrrSeHalves::MdataOnly;
    const bool apply_mdata = apply && halves != XrrSeHalves::SeOnly;
    // Creature and fixture blobs through this reader keep merging.
    const bool replaces_se = apply_se && is_item_id(new_item_id);
    xr_vector<xr_string> received;
    bool stated_mdata = false;
    ApplyingGuard applying;

    for (u16 i = 0; i < count; ++i)
    {
        XrrStrView key = rd.r_str();
        pstor_read_value(rd, L);                         // pushes value @ -1 — always, to drain

        if (apply && is_mdata_key(key))
        {
            if (!apply_mdata)
            {
                lua_pop(L, 1);
                continue;
            }
            stated_mdata = true;
            lua_getglobal(L, "xrr_item_mdata_apply");    // [set, fn]
            if (lua_isfunction(L, -1))
            {
                lua_pushnumber(L, static_cast<lua_Number>(new_item_id));
                lua_pushvalue(L, -3);                    // the set (copy)
                xrr_lua_pcall(L, 2, 0, "xrr_item_mdata_apply");
            }
            else
            {
                lua_pop(L, 1);                           // not a fn
            }
        }
        else if (apply_se)
        {
            if (replaces_se) received.emplace_back(key.ptr, key.len);
            lua_getglobal(L, "se_save_var");             // [value, se_save_var]
            if (lua_isfunction(L, -1))
            {
                lua_pushnumber(L, static_cast<lua_Number>(new_item_id));
                lua_pushnil(L);                          // name (se_save_var re-derives)
                lua_pushlstring(L, key.ptr, key.len);
                lua_pushvalue(L, -5);                    // the value (copy)
                xrr_lua_pcall(L, 4, 0, "se_save_var apply");
            }
            else
            {
                lua_pop(L, 1);                           // se_save_var (not a fn)
            }
        }
        lua_pop(L, 1);                                   // value
    }

    // After the writes, so a hold_voice filter still saw each key's previous value.
    if (replaces_se)
        drop_se_keys_except(L, new_item_id, received);

    if (stated_mdata)
        xrr::worldseed::forget_pending_blob(new_item_id);

    // A build pass without the m_data half is announced by its second pass.
    if (apply_mdata)
        raise_item_data_applied(L, new_item_id);
}

// Data keys only; the table and its "name" survive: mod binders (Hideout
// Furniture) index se_load_var's table with no nil guard.
static void drop_se_keys_except(lua_State* L, u16 id, const xr_vector<xr_string>& kept)
{
    const int base = lua_gettop(L);
    if (!push_se_object_for_id(L, id)) return;

    lua_pushnil(L);
    while (lua_next(L, -2) != 0)                 // [tbl, key, value]
    {
        // The writer never sends these, so their absence from a blob is no delete.
        const int vt = lua_type(L, -1);
        lua_pop(L, 1);                           // [tbl, key] — key drives lua_next
        if (vt == LUA_TFUNCTION || vt == LUA_TUSERDATA || vt == LUA_TTHREAD) continue;
        // Type-check before converting: lua_tolstring on a number key would
        // mutate it in place and corrupt the traversal (same rule as the writer).
        if (lua_type(L, -1) != LUA_TSTRING) continue;

        size_t klen = 0;
        const char* key = lua_tolstring(L, -1, &klen);
        if (item_se_strip_key(key, klen)) continue;
        if (std::find_if(kept.begin(), kept.end(), [key, klen](const xr_string& name)
                         { return name.size() == klen && std::memcmp(name.data(), key, klen) == 0; })
            != kept.end())
            continue;

        lua_pushvalue(L, -1);                    // [tbl, key, key]
        lua_pushnil(L);                          // [tbl, key, key, nil]
        lua_settable(L, -4);                     // tbl[key] = nil — clearing an
                                                 // existing field mid-next is defined
    }

    lua_settop(L, base);
}

void xrr_apply_se_blob_replace(XrrReader& rd, u16 id)
{
    if (lua_State* L = xrr_game_lua())
        drop_se_keys_except(L, id, {});
    xrr_read_item_se_data(rd, id);
}

bool xrr_se_data_ready()
{
    lua_State* L = xrr_game_lua();
    if (!L) return false;
    if (!Level().CurrentEntity()) return false;   // world built, save load done

    const int base = lua_gettop(L);
    bool ok = false;

    lua_getglobal(L, "se_save_var");
    const bool has_setter = lua_isfunction(L, -1);
    lua_pop(L, 1);

    if (has_setter)
    {
        lua_getglobal(L, "alife_storage_manager");
        if (lua_istable(L, -1))
        {
            lua_getfield(L, -1, "get_state");
            if (lua_isfunction(L, -1) && lua_pcall(L, 0, 1, 0) == 0 && lua_istable(L, -1))
            {
                lua_getfield(L, -1, "se_object");
                ok = lua_istable(L, -1) != 0;
            }
        }
    }

    lua_settop(L, base);
    return ok;
}

bool xrr_item_mdata_ready()
{
    lua_State* L = xrr_game_lua();
    if (!L) return false;

    const bool ready = mdata_primed(L);
    u32& hold_since = s_level->mdata_hold_since;
    if (ready) { hold_since = 0; return true; }
    const u32 now = Device.dwTimeGlobal;
    if (!hold_since) hold_since = now;
    if (now - hold_since < MDATA_HOLD_MAX_MS) return false;
    Msg("![xrRazom][ItemMData] prime still pending after %u ms — serving the join "
        "without riders", now - hold_since);
    return true;
}

static bool se_object_has_parts(lua_State* L, u16 id)
{
    const int base = lua_gettop(L);
    bool has = false;
    if (push_se_object_for_id(L, id))
    {
        lua_getfield(L, -1, "parts");
        has = !lua_isnil(L, -1);
    }
    lua_settop(L, base);
    return has;
}

void xrr_mint_parts_on_look(u16 item_id)
{
    if (!xrr_host() && !xrr_peer()) return;

    // Evaluation reads the live object's condition; an offline entity has none.
    CObject* obj = g_pGameLevel ? Level().Objects.net_Find(item_id) : nullptr;
    if (!obj) return;

    // evaluate_parts reads obj:condition() before consulting con_parts_list, so
    // a non-item raises a GetCondition engine error per call.
    CInventoryItem* itm = smart_cast<CInventoryItem*>(obj);
    if (!itm) return;

    // A peer avatar's inventory is that peer's to roll — minting here would be
    // a second source of truth alongside the peer's own blob-driven writes.
    CObject* parent = obj->H_Parent();
    if (parent && xrr_is_player_dummy(parent->ID())) return;

    if (!xrr_se_data_ready()) return;

    lua_State* L = xrr_game_lua();
    if (!L) return;
    if (se_object_has_parts(L, item_id)) return;

    const int base = lua_gettop(L);
    lua_getglobal(L, "xrr_evaluate_parts_for_capture");
    if (!lua_isfunction(L, -1)) { lua_settop(L, base); return; }
    lua_pushnumber(L, static_cast<lua_Number>(item_id));
    xrr_lua_pcall(L, 1, 0, "xrr_evaluate_parts_for_capture");
    lua_settop(L, base);

    // Full condition on loot that should be damaged means the roll ran too early.
    if (se_object_has_parts(L, item_id))
        Msg("[xrRazom][parts] minted on look id=%u sec=%s con=%.2f",
            u32(item_id), obj->cNameSect().c_str(), itm->GetCondition());
}

xr_vector<u8> xrr_capture_item_se_blob(u16 item_id, bool for_cut)
{
    XrrWriter writer;
    xrr_write_item_se_data(writer, item_id, for_cut);
    // Writer always emits the 2-byte count; >2 bytes means real entries follow.
    if (writer.buf.size() > 2)
        return std::move(writer.buf);
    return {};
}

u32 xrr_se_blob_shape_crc(const xr_vector<u8>& blob)
{
    if (blob.empty()) return 0;

    XrrReader     rd(blob.data(), blob.size());
    xr_vector<u8> shape;
    shape.reserve(blob.size());

    // Keys are copied whole: identity, not magnitude.
    const u16 count = rd.r_u16();
    bool ok = rd.good();
    for (u16 i = 0; i < count && ok; ++i)
    {
        const XrrStrView key = rd.r_str();
        if (!rd.good()) { ok = false; break; }
        shape.push_back(u8(key.len));
        shape.push_back(u8(key.len >> 8));
        const auto* bytes = reinterpret_cast<const u8*>(key.ptr);
        shape.insert(shape.end(), bytes, bytes + key.len);
        ok = pstor_copy_value_shape(rd, shape);
    }

    if (!ok || rd.remaining() != 0)
        return crc32(blob.data(), u32(blob.size()));
    return crc32(shape.data(), u32(shape.size()));
}

void xrr_write_se_blob_field(XrrWriter& writer, const xr_vector<u8>& blob)
{
    if (blob.empty())
    {
        writer.w_u8(0);
        return;
    }
    writer.w_u8(1);
    writer.w_u16(static_cast<u16>(blob.size()));
    writer.buf.insert(writer.buf.end(), blob.begin(), blob.end());
}

bool xrr_read_se_blob_field(XrrReader& rd, xr_vector<u8>& out)
{
    out.clear();
    const u8 has = rd.r_u8();
    if (!rd.good()) return false;
    if (!has) return true;
    const u16 len = rd.r_u16();
    if (!rd.good()) return false;
    XrrStrView raw = rd.r_str_raw(len);
    if (!rd.good()) return false;
    const u8* bytes = reinterpret_cast<const u8*>(raw.ptr);
    out.assign(bytes, bytes + raw.len);
    return true;
}
