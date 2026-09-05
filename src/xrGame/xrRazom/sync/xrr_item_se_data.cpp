#include "stdafx.h"
#include "pch_script.h"
#include "xrr_item_se_data.h"
#include "xrr_pstor_serialize.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "../net/xrr_net_manager.h"      // session gate for the capture mint
#include "../core/xrr_engine_bridge.h"   // xrr_is_player_dummy
#include "inventory_item.h"              // the mint's class guard
#include "ai_space.h"
#include "script_engine.h"
#include "Level.h"   // g_pGameLevel
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife_Items.h"   // CSE_ALifeItem: the m_data rider's class gate
#include <cstring>

// Keys on se_object[id] that must NOT follow an item to another machine.
// "name" is se_save_var's own per-id metadata (the SOURCE object's name); the
// receiver re-derives it from its own freshly-spawned entity. Everything else
// (parts/info/unpatched/charges/…) is item-bound state that should travel.
static bool item_se_strip_key(const char* k, size_t n)
{
    return (n == 4 && std::strncmp(k, "name", 4) == 0);
}

static lua_State* xrr_game_lua()
{
    if (!g_pGameLevel) return nullptr;
    return ai().script_engine().lua();
}

// Push alife_storage_manager.get_state().se_object[id] onto the stack.
// On success leaves exactly that table on top and returns true; on any failure
// leaves the stack as it found it and returns false.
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

    // Collapse the scratch: keep only se_object[id].
    lua_insert(L, base + 1);                            // [se_object[id], asm, state, se_object]
    lua_settop(L, base + 1);                            // [se_object[id]]
    return true;
}

// Reserved, like the stripped "name": an se_object key spelled this would route
// into the m_data apply instead of se_save_var.
static const char  MDATA_KEY[]  = "m_data";
static const size_t MDATA_KEYLEN = sizeof(MDATA_KEY) - 1;

// Lua returns the set to write, or nil to state nothing at all. Items only: the
// seed captures fixtures through this same writer, and a fixture never indexes
// an item-keyed table.
static u16 write_item_mdata_pair(XrrWriter& w, lua_State* L, u16 item_id)
{
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return 0;
    CSE_Abstract* se = alife->objects().object(item_id, true);
    if (!se || !smart_cast<CSE_ALifeItem*>(se)) return 0;

    const int base = lua_gettop(L);
    lua_getglobal(L, "xrr_item_mdata_capture");
    if (!lua_isfunction(L, -1)) { lua_settop(L, base); return 0; }
    lua_pushnumber(L, static_cast<lua_Number>(item_id));
    if (!xrr_lua_pcall(L, 1, 1, "xrr_item_mdata_capture") || !lua_istable(L, -1))
    {
        lua_settop(L, base);
        return 0;
    }

    // The set is one level above the values Lua encoded to depth 8, and the
    // writer spends a level per table: 8 here would serialise every value from
    // 7 and turn a value nested 8 deep into a nil the receiver applies as truth.
    pstor_write_lua_str(w, MDATA_KEY, MDATA_KEYLEN);
    pstor_write_value(w, L, -1, 8 + 1);
    lua_settop(L, base);
    return 1;
}

// File-static: xrr_capture_item_se_blob is the only caller now that no channel
// writes a blob inline mid-stream.
static void xrr_write_item_se_data(XrrWriter& w, u16 item_id)
{
    const size_t count_off = w.buf.size();
    w.w_u16(0);

    lua_State* L = xrr_game_lua();
    if (!L) return;

    u16 count = 0;

    // Not an early return on a missing entry: an item can carry riders alone.
    if (push_se_object_for_id(L, item_id))               // [se_object[id]]
    {
        lua_pushnil(L);
        while (lua_next(L, -2) != 0)                     // key @ -2, value @ -1
        {
            // Only string keys (info/parts/unpatched/…). lua_tolstring on a number
            // key would mutate it in place and corrupt lua_next; se_object item keys
            // are all strings, so guard on type first and never convert.
            if (lua_type(L, -2) == LUA_TSTRING)
            {
                size_t klen = 0;
                const char* key = lua_tolstring(L, -2, &klen);
                const int vt = lua_type(L, -1);
                if (!item_se_strip_key(key, klen)
                    && vt != LUA_TFUNCTION && vt != LUA_TUSERDATA && vt != LUA_TTHREAD)
                {
                    pstor_write_lua_str(w, key, klen);
                    pstor_write_value(w, L, -1, 6);      // depth 6: nested PDA "info"
                    ++count;
                }
            }
            lua_pop(L, 1);                               // pop value, keep key for lua_next
        }
        lua_pop(L, 1);                                   // pop se_object[id]
    }

    count += write_item_mdata_pair(w, L, item_id);

    pstor_patch_u16(w.buf, count_off, count);
}

// Set while the loop below re-stores remote keys through se_save_var. The
// se_save_var wrap marks every write dirty, and a mark on an apply would voice
// the sender's own state back at it — one flag at the one apply site closes
// every echo class (join restore, ITEM_STATE, MUTATE, snapshot blob, seed).
static bool s_applying = false;

bool xrr_se_apply_in_progress() { return s_applying; }

namespace
{
    // Save/restore rather than a plain clear: cheap, and it cannot turn a
    // nested apply into a hole the wrap would voice through.
    struct ApplyingGuard
    {
        const bool prev;
        ApplyingGuard() : prev(s_applying) { s_applying = true; }
        ~ApplyingGuard() { s_applying = prev; }
    };
}

static bool is_mdata_key(const XrrStrView& k)
{
    return k.len == MDATA_KEYLEN && std::memcmp(k.ptr, MDATA_KEY, MDATA_KEYLEN) == 0;
}

void xrr_read_item_se_data(XrrReader& rd, u16 new_item_id)
{
    const u16 count = rd.r_u16();
    if (count == 0) return;

    lua_State* L = xrr_game_lua();
    if (!L)
    {
        // Can't deserialise without Lua. This path always runs in-game (spawn
        // handlers), so this is defensive only — bail rather than misread.
        Msg("![xrRazom][se-data] apply for id=%u skipped: no lua_State", new_item_id);
        return;
    }

    // id == u16(-1) means "consume but don't apply" — see the header: no caller
    // uses it since the join bulk stopped carrying blobs inline, but a reader
    // that cannot skip its own field is a trap, so the mode stays.
    const bool apply = (new_item_id != u16(-1));
    ApplyingGuard applying;

    for (u16 i = 0; i < count; ++i)
    {
        XrrStrView key = rd.r_str();
        pstor_read_value(rd, L);                         // pushes value @ -1 — always, to drain

        if (apply && is_mdata_key(key))
        {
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
        else if (apply)
        {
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
}

// Clear the data keys of se_object[id] — the table itself and its "name" key
// survive. Nil-ing the whole entry instead would manufacture a state the host
// never has: vanilla's own delete (se_save_var(id,…,nil)) leaves the table
// alive with its name and only drops the data key, and mod binders index
// se_load_var's table with no nil guard (Hideout Furniture's
// bind_light_furniture reads get_data(id).is_on every tick), so an absent table
// on the peer is a crash the host never sees. "name" is exactly what the
// capture strips, which makes this the writer's inverse.
static void clear_se_object_for_id(lua_State* L, u16 id)
{
    const int base = lua_gettop(L);
    if (!push_se_object_for_id(L, id)) return;   // no table — nothing to clear

    lua_pushnil(L);
    while (lua_next(L, -2) != 0)                 // [tbl, key, value]
    {
        lua_pop(L, 1);                           // [tbl, key] — key drives lua_next
        // Type-check before converting: lua_tolstring on a number key would
        // mutate it in place and corrupt the traversal (same rule as the writer).
        if (lua_type(L, -1) != LUA_TSTRING) continue;

        size_t klen = 0;
        const char* key = lua_tolstring(L, -1, &klen);
        if (item_se_strip_key(key, klen)) continue;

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
        clear_se_object_for_id(L, id);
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

// The prime is a save_state fire across every mod's handler; one that throws
// leaves the module un-primed for good, and that host's own quicksave is
// broken the same way. Holding every join on it would be a silent hang, so the
// hold has a ceiling: past it the join is served without riders — the
// pre-hold behaviour — and says so. Well above an honest load: a GAMMA
// save-load leaves the host un-primed for ~9 s of loading screen alone.
static u32 s_mdata_hold_since = 0;
static constexpr u32 MDATA_HOLD_MAX_MS = 30000;

bool xrr_item_mdata_ready()
{
    lua_State* L = xrr_game_lua();
    if (!L) return false;

    const int base = lua_gettop(L);
    lua_getglobal(L, "xrr_item_mdata_ready");
    if (!lua_isfunction(L, -1)) { lua_settop(L, base); return true; }
    // A throwing predicate is logged by the pcall and counts as ready, for the
    // same reason as the ceiling.
    const bool ready = !xrr_lua_pcall(L, 0, 1, "xrr_item_mdata_ready")
                    || lua_toboolean(L, -1) != 0;
    lua_settop(L, base);

    if (ready) { s_mdata_hold_since = 0; return true; }
    const u32 now = Device.dwTimeGlobal;
    if (!s_mdata_hold_since) s_mdata_hold_since = now;
    if (now - s_mdata_hold_since < MDATA_HOLD_MAX_MS) return false;
    Msg("![xrRazom][ItemMData] prime still pending after %u ms — serving the join "
        "without riders", now - s_mdata_hold_since);
    return true;
}

// True when se_object[id] already carries a per-part condition table. A missing
// se_object entry counts as "no table" — the mint below is exactly what fills it.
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

// Vanilla mints an item's parts table lazily — whoever LOOKS at it first rolls
// the dice. Under co-op the look can happen on a machine that does not own the
// item, so evaluation follows ownership: the owner mints, on the look, and
// receivers take the table off the wire instead of improvising one (consumers
// index get_parts_con unguarded). Only a MISSING table is minted — re-rolling
// is the owner's own UI seam. Design: docs/plans/xrr_parts_ownership.md §3.
void xrr_mint_parts_on_look(u16 item_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    // Evaluation reads the live object's section and condition, so an offline
    // entity has nothing to mint from.
    CObject* obj = g_pGameLevel ? Level().Objects.net_Find(item_id) : nullptr;
    if (!obj) return;

    // Parts are inventory state. evaluate_parts reads obj:condition() BEFORE it
    // consults con_parts_list, so a non-item is not a quiet no-op there — it is
    // a GetCondition engine error per call.
    CInventoryItem* itm = smart_cast<CInventoryItem*>(obj);
    if (!itm) return;

    // A peer avatar's inventory is that peer's to roll. The peer's own blob
    // lands on those items at every ADD and SE_DATA mutate, and minting here
    // would be exactly the second source of truth this design removes. The
    // peer's mirror of the rule is the evaluate_parts ownership gate in
    // xrr_patch_client.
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

    // An item whose section has no con_parts_list passes through evaluate_parts
    // untouched, so only a real mint says so — a rare, one-per-item event. The
    // condition is named because the roll is derived from it: a value that reads
    // full on loot that should be damaged means the roll was taken before the
    // spawner finished writing it, which parts mods then freeze permanently.
    if (se_object_has_parts(L, item_id))
        Msg("[xrRazom][parts] minted on look id=%u sec=%s con=%.2f",
            u32(item_id), obj->cNameSect().c_str(), itm->GetCondition());
}

xr_vector<u8> xrr_capture_item_se_blob(u16 item_id)
{
    XrrWriter w;
    xrr_write_item_se_data(w, item_id);
    // Writer always emits the 2-byte count; >2 bytes means real entries follow.
    if (w.buf.size() > 2)
        return std::move(w.buf);
    return {};
}

u32 xrr_se_blob_shape_crc(const xr_vector<u8>& blob)
{
    if (blob.empty()) return 0;

    XrrReader     rd(blob.data(), blob.size());
    xr_vector<u8> shape;
    shape.reserve(blob.size());

    // The blob's own framing, from xrr_write_item_se_data: a count, then a raw
    // key string and a pstor value per entry. The key is copied whole for the
    // same reason a numeric table key is — it is identity, not magnitude.
    const u16 count = rd.r_u16();
    bool ok = rd.good();
    for (u16 i = 0; i < count && ok; ++i)
    {
        const XrrStrView key = rd.r_str();
        if (!rd.good()) { ok = false; break; }
        shape.push_back(u8(key.len));
        shape.push_back(u8(key.len >> 8));
        const auto* b = reinterpret_cast<const u8*>(key.ptr);
        shape.insert(shape.end(), b, b + key.len);
        ok = pstor_copy_value_shape(rd, shape);
    }

    if (!ok || rd.remaining() != 0)
        return crc32(blob.data(), u32(blob.size()));
    return crc32(shape.data(), u32(shape.size()));
}

void xrr_write_se_blob_field(XrrWriter& w, const xr_vector<u8>& blob)
{
    if (blob.empty())
    {
        w.w_u8(0);
        return;
    }
    w.w_u8(1);
    w.w_u16(static_cast<u16>(blob.size()));
    w.buf.insert(w.buf.end(), blob.begin(), blob.end());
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
    const u8* b = reinterpret_cast<const u8*>(raw.ptr);
    out.assign(b, b + raw.len);
    return true;
}
