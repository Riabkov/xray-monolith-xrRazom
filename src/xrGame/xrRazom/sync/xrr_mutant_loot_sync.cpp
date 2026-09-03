#include "stdafx.h"
#include "pch_script.h"
#include "xrr_mutant_loot_sync.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "xrr_pstor_types.h"       // PSTOR_NIL
#include "xrr_pstor_serialize.h"
#include "../player/xrr_player_manager.h"
#include "ai_space.h"               // ai().script_engine().lua()
#include "script_engine.h"

// MUTANT_LOOT — host-authoritative loot from a dead mutant.
//
// A peer opening a mutant corpse does not roll its own loot: it asks the host,
// which takes an open-lock on the corpse, rolls the table once and sends it
// back, so two peers looting the same carcass cannot duplicate it. The table
// itself is Lua-owned on both ends (host: xrr_net_server.script's
// OnMutantLootRequest/OnMutantLootClose driving vanilla ui_mutant_loot; peer:
// xrr_net_client / xrr_patch_client) — this module only marshals ids and the
// pstor blob, and mirrors the corpse's looted flag when it flips host-side.
//
// Sub-actions (XRR_MLOOT_*, wire spec in xrr_net_rpc.h): REQUEST / STATE for
// the open handshake, CLOSE for the write-back, LOOTED for the flag edge.

bool xrr_mutant_loot_send_request(XrrNetManager* mgr, u16 local_corpse_id)
{
    if (mgr->is_host() || !mgr->is_session_active()) return false;
    if (!mgr->mirrors().is_mirror_or_corpse(local_corpse_id)) return false;
    XrrWriter w;
    w.w_u8(XRR_MLOOT_REQUEST);
    w.w_u16(local_corpse_id);
    mgr->send_to_host_reliable(XrrMsgType::MUTANT_LOOT, w.buf);
    return true;
}

void xrr_mutant_loot_send_close(XrrNetManager* mgr, u16 local_corpse_id, bool more_loot)
{
    if (mgr->is_host() || !mgr->is_session_active()) return;
    if (!mgr->mirrors().is_mirror_or_corpse(local_corpse_id)) return;
    lua_State* L = ai().script_engine().lua();
    if (!L) return;

    XrrWriter w;
    w.w_u8(XRR_MLOOT_CLOSE);
    w.w_u16(local_corpse_id);
    w.w_u8(more_loot ? 1 : 0);

    lua_getglobal(L, "xrr_get_mutant_close_table");
    if (lua_isfunction(L, -1) && lua_pcall(L, 0, 1, 0) == 0)
    {
        pstor_write_value(w, L, -1, 3);
        lua_pop(L, 1);
    }
    else
    {
        lua_pop(L, 1);          // non-function or pcall error string
        w.w_u8(PSTOR_NIL);
    }
    mgr->send_to_host_reliable(XrrMsgType::MUTANT_LOOT, w.buf);
}

void xrr_mutant_loot_send_looted_edge(XrrNetManager* mgr, u16 host_corpse_id, bool looted)
{
    if (!mgr->is_host() || !mgr->is_session_active()) return;
    XrrWriter w;
    w.w_u8(XRR_MLOOT_LOOTED);
    w.w_u16(host_corpse_id);
    w.w_u8(looted ? 1 : 0);
    mgr->send_rpc_all(XrrMsgType::MUTANT_LOOT, w.buf);
}

// Wire spec in xrr_net_rpc.h. Host logic lives in Lua (xrr_net_server.script:
// OnMutantLootRequest/OnMutantLootClose — it drives vanilla ui_mutant_loot
// state); peer logic in xrr_net_client/xrr_patch_client. This handler only
// marshals ids (host↔local mapping, same policy as container sync) and the
// pstor loot-table blob.
void xrr_handle_mutant_loot(lua_State* L, XrrReader& rd, HSteamNetConnection sender)
{
    const u8 sub = rd.r_u8();
    auto* mgr = XrrNetManager::get();
    if (!mgr) return;

    switch (sub)
    {
    case XRR_MLOOT_REQUEST:   // host: take lock + roll, reply STATE to sender
    {
        if (!mgr->is_host()) return;
        const u16 host_id = rd.r_u16();
        const u64 netid   = mgr->get_player_manager()->netid_by_conn(sender);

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
        XrrWriter w;
        w.w_u8(XRR_MLOOT_STATE);
        w.w_u16(host_id);
        w.w_u8(verdict);
        if (verdict == 0)
            pstor_write_value(w, L, -1, 3);
        lua_pop(L, 2);
        mgr->send_rpc_to_conn(sender, XrrMsgType::MUTANT_LOOT, w.buf);
        return;
    }
    case XRR_MLOOT_STATE:     // peer: verdict + table for our pending open
    {
        if (mgr->is_host()) return;
        const u16 host_id = rd.r_u16();
        const u8  verdict = rd.r_u8();
        if (!mgr->mirrors().is_mirror_or_corpse(host_id))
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
    case XRR_MLOOT_CLOSE:     // host: write remaining table back, release lock
    {
        if (!mgr->is_host()) return;
        const u16 host_id = rd.r_u16();
        const u8  more    = rd.r_u8();
        const u64 netid   = mgr->get_player_manager()->netid_by_conn(sender);
        lua_pushnumber(L, host_id);
        lua_pushboolean(L, more != 0);
        pstor_read_value(rd, L);   // remaining loot table (or nil)
        xrr_lua_push_u64_str(L, netid);
        xrr_lua_call_safe(L, "OnMutantLootClose", 4);
        return;
    }
    case XRR_MLOOT_LOOTED:    // peer: mirror the host's looted-flag edge
    {
        if (mgr->is_host()) return;
        const u16 host_id = rd.r_u16();
        const u8  looted  = rd.r_u8();
        if (!mgr->mirrors().is_mirror_or_corpse(host_id)) return;   // not mirrored here (e.g. released)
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

