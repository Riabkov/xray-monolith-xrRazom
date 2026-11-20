#include "stdafx.h"
#include "pch_script.h"
#include "xrr_world_modes.h"
#include "xrr_peer_mdata.h"
#include "../core/xrr_lua_call.h"
#include <iterator>

namespace
{

struct WorldMode
{
    u8    bit;          // 0: never on a peer
    pcstr predicate;    // vanilla _g.script global; null for the never-on modes
    pcstr state_key;    // m_data field
    pcstr config_key;   // [character_creation] key the predicate reads ahead of state
};

// Azazel would take over a mirror's body, ironman edits the peer's own save files,
// and the timer would run a second cooldown beside the host's save gate.
constexpr WorldMode WORLD_MODES[] = {
    { 0x01, "IsCampfireMode", "enable_campfire_mode",   "new_game_campfire_mode"   },
    { 0x02, "IsSurvivalMode", "enable_survival_mode",   "new_game_survival_mode"   },
    { 0x04, "IsAgonyMode",    "enable_conditions_mode", "new_game_conditions_mode" },
    { 0x08, "IsWarfare",      "enable_warfare_mode",    "new_game_warfare"         },
    { 0,    nullptr,          "enable_azazel_mode",     "new_game_azazel_mode"     },
    { 0,    nullptr,          "enable_timer_mode",      "new_game_timer_mode"      },
    { 0,    nullptr,          "ironman",                "new_game_hardcore_mode"   },
};

bool call_predicate(lua_State* L, pcstr fn)
{
    lua_getglobal(L, fn);
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return false; }
    if (!xrr_lua_pcall(L, 0, 1, fn)) return false;
    const bool on = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    return on;
}

}  // namespace

u8 xrr_world_modes_read(lua_State* L)
{
    u8 modes = 0;
    if (!L) return modes;
    for (const WorldMode& mode : WORLD_MODES)
        if (mode.predicate && call_predicate(L, mode.predicate))
            modes |= mode.bit;
    return modes;
}

void xrr_world_modes_apply(lua_State* L, u8 modes)
{
    if (!L) return;
    if (xrr_mdata_push_state(L))
    {
        for (const WorldMode& mode : WORLD_MODES)
        {
            if (modes & mode.bit) lua_pushboolean(L, 1);
            else               lua_pushnil(L);
            lua_setfield(L, -2, mode.state_key);
        }
        lua_pop(L, 1);
    }

    XrrNewGameKey clears[std::size(WORLD_MODES)];
    for (size_t i = 0; i < std::size(WORLD_MODES); ++i)
        clears[i] = { WORLD_MODES[i].config_key, s8(-1) };
    xrr_new_game_config_write(L, clears, std::size(clears), false);

    Msg("[xrRazom] world modes applied: 0x%02X", modes);
}

void xrr_new_game_config_write(lua_State* L, const XrrNewGameKey* keys, size_t count, bool save)
{
    if (!L) return;
    lua_getglobal(L, "axr_main");
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return; }
    lua_getfield(L, -1, "config");
    if (lua_isnil(L, -1))    { lua_pop(L, 2); return; }
    const int cfg_idx = lua_gettop(L);

    for (size_t i = 0; i < count; ++i)
    {
        lua_getfield(L, cfg_idx, "w_value");
        if (!lua_isfunction(L, -1)) { lua_pop(L, 1); break; }
        lua_pushvalue(L, cfg_idx);
        lua_pushliteral(L, "character_creation");
        lua_pushstring(L, keys[i].key);
        if (keys[i].value < 0)
            xrr_lua_pcall(L, 3, 0, keys[i].key);
        else
        {
            lua_pushboolean(L, keys[i].value);
            xrr_lua_pcall(L, 4, 0, keys[i].key);
        }
    }

    if (save)
    {
        lua_getfield(L, cfg_idx, "save");
        if (lua_isfunction(L, -1))
        {
            lua_pushvalue(L, cfg_idx);
            xrr_lua_pcall(L, 1, 0, "config:save()");
        }
        else lua_pop(L, 1);
    }
    lua_pop(L, 2);  // config, axr_main
}
