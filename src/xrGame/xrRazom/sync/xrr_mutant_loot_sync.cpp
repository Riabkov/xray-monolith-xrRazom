#include "stdafx.h"
#include "pch_script.h"
#include "xrr_mutant_loot_sync.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_dispatch_ctx.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "xrr_pstor_types.h"
#include "xrr_pstor_serialize.h"
#include "../player/xrr_player_manager.h"
#include "ai_space.h"
#include "script_engine.h"

// MUTANT_LOOT: host-locked loot from a dead mutant. The host open-locks the corpse
// and returns its stored remainder; a fresh corpse is rolled by the peer's vanilla
// code, so the looter's own hunt kit applies. The table itself is Lua-owned.
// The sends keep their manager parameter for the Lua binds and ask the role themselves.

bool xrr_mutant_loot_send_request(u16 corpse_id)
{
    XrrPeer* peer = xrr_peer();
    if (!peer) return false;
    if (!xrr_host_creature_at(corpse_id)) return false;
    XrrWriter writer;
    writer.w_u8(XRR_MLOOT_REQUEST);
    writer.w_u16(corpse_id);
    peer->net.send_to_host_reliable(XrrMsgType::MUTANT_LOOT, writer.buf);
    return true;
}

void xrr_mutant_loot_send_close(u16 corpse_id, bool more_loot)
{
    XrrPeer* peer = xrr_peer();
    if (!peer) return;
    if (!xrr_host_creature_at(corpse_id)) return;
    lua_State* L = ai().script_engine().lua();
    if (!L) return;

    XrrWriter writer;
    writer.w_u8(XRR_MLOOT_CLOSE);
    writer.w_u16(corpse_id);
    writer.w_u8(more_loot ? 1 : 0);

    lua_getglobal(L, "xrr_get_mutant_close_table");
    if (lua_isfunction(L, -1) && lua_pcall(L, 0, 1, 0) == 0)
    {
        pstor_write_value(writer, L, -1, 3);
        lua_pop(L, 1);
    }
    else
    {
        lua_pop(L, 1);          // non-function or pcall error string
        writer.w_u8(PSTOR_NIL);
    }
    peer->net.send_to_host_reliable(XrrMsgType::MUTANT_LOOT, writer.buf);
}

void xrr_mutant_loot_send_looted_edge(u16 host_corpse_id, bool looted)
{
    XrrHost* host = xrr_host();
    if (!host) return;
    XrrWriter writer;
    writer.w_u8(XRR_MLOOT_LOOTED);
    writer.w_u16(host_corpse_id);
    writer.w_u8(looted ? 1 : 0);
    host->net.send_rpc_all(XrrMsgType::MUTANT_LOOT, writer.buf);
}

void xrr_handle_mutant_loot(XrrUp& up)
{
    lua_State* L  = up.L;
    XrrReader& rd = up.rd;
    const u8 sub = rd.r_u8();

    switch (sub)
    {
    case XRR_MLOOT_REQUEST:   // take lock + roll, reply STATE to sender
    {
        const u16 host_id = rd.r_u16();
        const u64 netid   = up.sender;

        lua_getglobal(L, "OnMutantLootRequest");
        if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return; }
        lua_pushnumber(L, host_id);
        xrr_lua_push_u64_str(L, netid);
        if (lua_pcall(L, 2, 2, 0) != 0)
        {
            Msg("[xrRazom] Lua error in OnMutantLootRequest: %s", lua_tostring(L, -1));
            lua_pop(L, 1);
            return;
        }
        // stack: verdict (number), loot table (or nil)
        const u8 verdict = static_cast<u8>(lua_tonumber(L, -2));
        XrrWriter writer;
        writer.w_u8(XRR_MLOOT_STATE);
        writer.w_u16(host_id);
        writer.w_u8(verdict);
        if (verdict == 0)
            pstor_write_value(writer, L, -1, 3);
        lua_pop(L, 2);
        up.host.net.send_rpc_to_conn(up.conn, XrrMsgType::MUTANT_LOOT, writer.buf);
        return;
    }
    case XRR_MLOOT_CLOSE:     // write remaining table back, release lock
    {
        const u16 host_id = rd.r_u16();
        const u8  more    = rd.r_u8();
        const u64 netid   = up.sender;
        lua_pushnumber(L, host_id);
        lua_pushboolean(L, more != 0);
        pstor_read_value(rd, L);   // remaining loot table (or nil)
        xrr_lua_push_u64_str(L, netid);
        xrr_lua_call_safe(L, "OnMutantLootClose", 4);
        return;
    }
    default:
        Msg("![xrRazom] MUTANT_LOOT: unknown sub-action %u", sub);
        return;
    }
}

void xrr_handle_mutant_loot(XrrDown& down)
{
    lua_State* L  = down.L;
    XrrReader& rd = down.rd;
    const u8 sub = rd.r_u8();

    switch (sub)
    {
    case XRR_MLOOT_STATE:     // verdict + table for our pending open
    {
        const u16 host_id = rd.r_u16();
        const u8  verdict = rd.r_u8();
        if (!xrr_host_creature_at(host_id))
        {
            Msg("![xrRazom] MUTANT_LOOT state: no local mirror for host_id=%u", host_id);
            return;
        }
        lua_pushnumber(L, host_id);
        lua_pushnumber(L, verdict);
        int nargs = 2;
        if (verdict == 0)
        {
            pstor_read_value(rd, L);
            ++nargs;
        }
        xrr_lua_call_safe(L, "OnMutantLootState", nargs);
        return;
    }
    case XRR_MLOOT_LOOTED:    // mirror the host's looted-flag edge
    {
        const u16 host_id = rd.r_u16();
        const u8  looted  = rd.r_u8();
        if (!xrr_host_creature_at(host_id)) return;   // not mirrored here (e.g. released)
        lua_pushnumber(L, host_id);
        lua_pushboolean(L, looted != 0);
        xrr_lua_call_safe(L, "OnMutantLootedEdge", 2);
        return;
    }
    default:
        Msg("![xrRazom] MUTANT_LOOT: unknown sub-action %u", sub);
        return;
    }
}

