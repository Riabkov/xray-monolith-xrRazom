#include "stdafx.h"
#include "pch_script.h"
#include "xrr_pstor_serialize.h"
#include "xrr_pstor_types.h"
#include "../core/xrr_lua_call.h"
#include "../player/xrr_player_manager.h"
#include <cstring>

// Writer-side utilities

void pstor_patch_u16(xr_vector<u8>& buf, size_t offset, u16 value)
{
    buf[offset]     = u8(value);
    buf[offset + 1] = u8(value >> 8);
}

void pstor_write_lua_str(XrrWriter& writer, const char* text, size_t len)
{
    u16 wire_len = static_cast<u16>(len);
    writer.w_u16(wire_len);
    const auto* bytes = reinterpret_cast<const u8*>(text);
    writer.buf.insert(writer.buf.end(), bytes, bytes + wire_len);
}

// Writer: Lua → wire

bool pstor_strip_key(const char* key, size_t len)
{
    if (len >= 10 && std::memcmp(key, "xrr_local_", 10) == 0) return true;

    // Own-machine-derived vanilla keys with no meaning on the receiving side.
    static const char* const LOCAL_KEYS[] = {
        "grw_in_water", "heli_enemy_flag", "itm_sleepbag_id",
        "force_all_talk", "s_kill_count",
    };
    for (const char* lk : LOCAL_KEYS)
        if (std::strlen(lk) == len && std::memcmp(key, lk, len) == 0) return true;

    static const char OWNER[] = "_owner_net_id";
    if (len >= sizeof(OWNER)-1 && std::memcmp(key + len - (sizeof(OWNER)-1), OWNER, sizeof(OWNER)-1) == 0)
        return true;
    if (len >= 6  && std::memcmp(key, "debug_", 6) == 0) return true;
    if (len >= 13 && std::memcmp(key, "disable_debug", 13) == 0) return true;
    if (len >= 5 && std::memcmp(key, "drug_", 5) == 0 &&
        len >= 11 && std::memcmp(key + len - 11, "_expiration", 11) == 0) return true;
    if (len >= 10 && std::memcmp(key, "companion_", 10) == 0) return true;
    if (len == 21 && std::memcmp(key, "task_companion_slot_1", 21) == 0) return true;
    return false;
}

static void write_table(XrrWriter& writer, lua_State* L, int idx, int depth_left, bool ctime_aware);

void pstor_write_value(XrrWriter& writer, lua_State* L, int idx, int depth_left)
{
    if (idx < 0) idx = lua_gettop(L) + 1 + idx;

    switch (lua_type(L, idx))
    {
    case LUA_TBOOLEAN:
        writer.w_u8(PSTOR_BOOL);
        writer.w_bool(lua_toboolean(L, idx) != 0);
        break;
    case LUA_TNUMBER:
    {
        writer.w_u8(PSTOR_NUMBER);
        double value = lua_tonumber(L, idx);
        u64 bits;
        std::memcpy(&bits, &value, 8);
        writer.w_u64(bits);
        break;
    }
    case LUA_TSTRING:
    {
        size_t len = 0;
        const char* text = lua_tolstring(L, idx, &len);
        writer.w_u8(PSTOR_STRING);
        pstor_write_lua_str(writer, text, len);
        break;
    }
    case LUA_TTABLE:
        if (depth_left <= 0) writer.w_u8(PSTOR_NIL);
        else                 write_table(writer, L, idx, depth_left, false);
        break;
    default:
        writer.w_u8(PSTOR_NIL);
        break;
    }
}

// Writer: the m_data variant (CTime-aware)

static const char MDATA_CTIME_TAG[] = "__xrr_ctime";

// luabind gives every bound class one shared instance metatable; the class name
// is the identity.
static bool value_is_ctime(lua_State* L, int idx)
{
    luabind::detail::object_rep* rep = luabind::detail::is_class_object(L, idx);
    return rep && rep->crep() && std::strcmp(rep->crep()->name(), "CTime") == 0;
}

static void write_table(XrrWriter& writer, lua_State* L, int idx, int depth_left, bool ctime_aware)
{
    writer.w_u8(PSTOR_TABLE);
    const size_t count_offset = writer.buf.size();
    writer.w_u16(0);

    u16 count = 0;
    lua_pushnil(L);
    while (lua_next(L, idx) != 0)
    {
        const int kt = lua_type(L, -2);
        const int vt = lua_type(L, -1);
        const bool value_ok = vt != LUA_TFUNCTION && vt != LUA_TTHREAD &&
            (vt != LUA_TUSERDATA || (ctime_aware && value_is_ctime(L, lua_gettop(L))));
        if ((kt == LUA_TSTRING || kt == LUA_TNUMBER) && value_ok)
        {
            pstor_write_value(writer, L, -2, depth_left);
            if (ctime_aware) pstor_write_mdata_value(writer, L, -1, depth_left - 1);
            else             pstor_write_value(writer, L, -1, depth_left - 1);
            ++count;
        }
        lua_pop(L, 1);
    }
    pstor_patch_u16(writer.buf, count_offset, count);
}

// CTime's fields are reachable only through ct:get(), so Lua does the split.
static void write_ctime_tag(XrrWriter& writer, lua_State* L, int idx, int depth_left)
{
    lua_getglobal(L, "utils_data");
    if (!lua_istable(L, -1)) { lua_pop(L, 1); writer.w_u8(PSTOR_NIL); return; }
    lua_getfield(L, -1, "CTime_to_table");
    lua_remove(L, -2);
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); writer.w_u8(PSTOR_NIL); return; }
    lua_pushvalue(L, idx);
    if (!xrr_lua_pcall(L, 1, 1, "PStor: CTime_to_table")) { writer.w_u8(PSTOR_NIL); return; }
    if (!lua_istable(L, -1)) { lua_pop(L, 1); writer.w_u8(PSTOR_NIL); return; }

    writer.w_u8(PSTOR_TABLE);
    writer.w_u16(1);
    writer.w_u8(PSTOR_STRING);
    pstor_write_lua_str(writer, MDATA_CTIME_TAG, sizeof(MDATA_CTIME_TAG) - 1);
    pstor_write_value(writer, L, -1, depth_left - 1);
    lua_pop(L, 1);
}

void pstor_write_mdata_value(XrrWriter& writer, lua_State* L, int idx, int depth_left)
{
    if (idx < 0) idx = lua_gettop(L) + 1 + idx;

    if (lua_type(L, idx) == LUA_TUSERDATA)
    {
        if (depth_left <= 0 || !value_is_ctime(L, idx)) writer.w_u8(PSTOR_NIL);
        else                                            write_ctime_tag(writer, L, idx, depth_left);
        return;
    }
    if (lua_type(L, idx) != LUA_TTABLE || depth_left <= 0)
    {
        pstor_write_value(writer, L, idx, depth_left);
        return;
    }

    write_table(writer, L, idx, depth_left, true);
}

// Reader: wire → Lua

// A loose bound above any depth our writers emit: a stream this side did not
// write must not recurse unbounded.
static constexpr int PSTOR_SHAPE_MAX_DEPTH = 16;

static bool skip_value(XrrReader& rd, int depth_left)
{
    switch (rd.r_u8())
    {
    case PSTOR_NIL:    return rd.good();
    case PSTOR_BOOL:   rd.r_u8();  return rd.good();
    case PSTOR_NUMBER: rd.r_u64(); return rd.good();
    case PSTOR_STRING: rd.r_str(); return rd.good();
    case PSTOR_TABLE:
    {
        if (depth_left <= 0) return false;
        const u16 count = rd.r_u16();
        for (u16 i = 0; i < count && rd.good(); ++i)
            if (!skip_value(rd, depth_left) || !skip_value(rd, depth_left - 1)) return false;
        return rd.good();
    }
    default: return false;
    }
}

bool pstor_skip_value(XrrReader& rd)
{
    return skip_value(rd, PSTOR_SHAPE_MAX_DEPTH);
}

bool pstor_apply_actor_var(lua_State* L, const char* key, size_t klen, XrrReader& rd)
{
    lua_getglobal(L, "save_var");
    lua_getglobal(L, "db");
    if (!lua_isfunction(L, -2) || !lua_istable(L, -1))
    {
        lua_pop(L, 2);
        pstor_read_value(rd, L);
        lua_pop(L, 1);
        return false;
    }
    lua_getfield(L, -1, "actor");
    lua_remove(L, -2);                  // stack: save_var, db.actor
    lua_pushlstring(L, key, klen);
    pstor_read_value(rd, L);            // stack: save_var, db.actor, key, value
    if (lua_isnil(L, -3) || lua_isnil(L, -1))
    {
        lua_pop(L, 4);
        return false;
    }
    return xrr_lua_pcall(L, 3, 0, nullptr);
}

void pstor_read_value(XrrReader& rd, lua_State* L)
{
    if (!rd.good()) { lua_pushnil(L); return; }

    const u8 tag = rd.r_u8();
    switch (tag)
    {
    case PSTOR_BOOL:
        lua_pushboolean(L, rd.r_u8() != 0);
        break;
    case PSTOR_NUMBER:
    {
        u64 bits = rd.r_u64();
        double value; std::memcpy(&value, &bits, 8);
        lua_pushnumber(L, value);
        break;
    }
    case PSTOR_STRING:
    {
        XrrStrView text = rd.r_str();
        lua_pushlstring(L, text.ptr, text.len);
        break;
    }
    case PSTOR_TABLE:
    {
        const u16 count = rd.r_u16();
        lua_createtable(L, 0, count);
        for (u16 i = 0; i < count && rd.good(); ++i)
        {
            const u8 kt = rd.r_u8();
            if (kt == PSTOR_STRING)
            {
                XrrStrView ks = rd.r_str();
                lua_pushlstring(L, ks.ptr, ks.len);
            }
            else if (kt == PSTOR_NUMBER)
            {
                u64 bits = rd.r_u64(); double number; std::memcpy(&number, &bits, 8);
                lua_pushnumber(L, number);
            }
            else
            {
                lua_pushnil(L);
                pstor_read_value(rd, L);
                lua_pop(L, 2);
                break;
            }
            pstor_read_value(rd, L);
            if (!lua_isnil(L, -2))
                lua_rawset(L, -3);
            else
                lua_pop(L, 2);
        }
        break;
    }
    default:
        lua_pushnil(L);
        break;
    }
}

// Reader: wire → shape

static void shape_put_u16(xr_vector<u8>& out, u16 value)
{
    out.push_back(u8(value));
    out.push_back(u8(value >> 8));
}

// Spends depth_left as the writer does: a level per table, keys at the parent's.
static bool copy_value_shape(XrrReader& rd, xr_vector<u8>& out, bool is_key, int depth_left)
{
    const u8 tag = rd.r_u8();
    if (!rd.good()) return false;
    out.push_back(tag);

    switch (tag)
    {
    case PSTOR_NIL:
        return true;
    case PSTOR_BOOL:
        out.push_back(rd.r_u8());
        return rd.good();
    case PSTOR_NUMBER:
    {
        const u64 bits = rd.r_u64();
        if (!rd.good()) return false;
        if (is_key)
            for (int i = 0; i < 8; ++i) out.push_back(u8(bits >> (i * 8)));
        return true;
    }
    case PSTOR_STRING:
    {
        const XrrStrView text = rd.r_str();
        if (!rd.good()) return false;
        shape_put_u16(out, text.len);
        const auto* bytes = reinterpret_cast<const u8*>(text.ptr);
        out.insert(out.end(), bytes, bytes + text.len);
        return true;
    }
    case PSTOR_TABLE:
    {
        if (depth_left <= 0) return false;
        const u16 count = rd.r_u16();
        if (!rd.good()) return false;
        shape_put_u16(out, count);
        for (u16 i = 0; i < count; ++i)
            if (!copy_value_shape(rd, out, true, depth_left)
                || !copy_value_shape(rd, out, false, depth_left - 1))
                return false;
        return true;
    }
    default:
        return false;
    }
}

bool pstor_copy_value_shape(XrrReader& rd, xr_vector<u8>& out)
{
    return copy_value_shape(rd, out, false, PSTOR_SHAPE_MAX_DEPTH);
}
