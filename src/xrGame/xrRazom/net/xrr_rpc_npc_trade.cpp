#include "stdafx.h"
#include "pch_script.h"
#include "../core/xrr_lua_call.h"
#include "xrr_net_rpc.h"
#include "xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "../sync/xrr_npc_lock.h"
#include "../sync/xrr_pstor_serialize.h"
#include "../sync/xrr_trade_sync.h"
#include "../sync/xrr_container_sync.h"
#include "../sync/xrr_item_snapshot.h"
#include "../sync/xrr_pda_sync.h"
#include "../sync/xrr_world_items.h"
#include "Level.h"
#include "Actor.h"
#include "InventoryOwner.h"
#include "entity_alive.h"
#include "../player/xrr_player_manager.h"
#include "xrr_rpc_npc_trade.h"
#include "ai_space.h"               // ai().script_engine().lua()
#include "script_engine.h"

// ── Container sync handlers ──────────────────────────────────────────────────

// The avatar of the peer whose intent this is. A trade or container move is a
// possession change, so the host needs somewhere to move its entity to. u16(-1)
// when the peer's avatar has not materialised yet: the intent is still
// honoured, it just degrades to destroy / spawn.
static u16 sender_avatar_id(XrrNetManager* mgr, HSteamNetConnection sender)
{
    if (!mgr || !mgr->is_host()) return u16(-1);
    const u64 netid = mgr->get_player_manager()->netid_by_conn(sender);
    const u32 hid   = netid ? mgr->player_dummy_host_id(netid) : 0;
    return hid ? static_cast<u16>(hid) : u16(-1);
}

// CONTAINER_OPEN — "I am opening this container, send me its contents". One
// message, three prep arms: box loot generation, corpse loot generation,
// NPC_LOCK-gated trader stock. Every arm answers through the same emitter,
// xrr_send_container_snapshot.
static void handle_container_open(lua_State* L, XrrReader& rd, HSteamNetConnection sender)
{
    const u8  kind = rd.r_u8();
    const u32 id32 = rd.r_u32();
    const u16 id   = static_cast<u16>(id32);
    auto* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    if (kind == static_cast<u8>(XrrSnapKind::Npc))
    {
        // The interaction lock arbitrates access to this NPC — taken by the
        // dialog, or by the trade open itself (xrr_trade_acquire_lock). Either
        // way the peer holds it before asking for stock; a request without it
        // is stale.
        if (!xrr_npc_lock_is_held_by(id32, sender))
        {
            Msg("![xrRazom] container_open: peer does not hold lock for npc=%u", id32);
            return;
        }

        // Refresh the trader's stock the way vanilla does for the host actor
        // (trade_manager.update → buy_supplies, self-gated on resupply_time).
        // Vanilla's only trigger is host-actor proximity / dialog, so a trader
        // far from the host actor never restocked and its ruck held only the
        // natural loadout ammo — the peer's trade window came up near-empty.
        lua_pushnumber(L, id32);
        xrr_lua_call_safe(L, "xrr_prepare_trader_stock", 1);

        // If buy_supplies just spawned items they materialize in CInventory a
        // few frames from now — park the response on the restock-diff tick so
        // the peer's first stock is complete (the restock resync brings every
        // other stock recipient up to date on its own tick).
        if (xrr_host_restock_pending(id))
        {
            xrr_host_defer_stock_send(id, sender);
            Msg("[xrRazom] container_open: npc=%u restocking, response deferred", id32);
            return;
        }

        xrr_send_container_snapshot(sender, XrrSnapKind::Npc, id, XRR_SNAP_SOLICITED);
        return;
    }

    if (kind == static_cast<u8>(XrrSnapKind::Corpse))
    {
        lua_pushnumber(L, id);
        xrr_lua_call_safe(L, "xrr_ensure_corpse_loot", 1);
        // Defer: create_release_item spawns items via alife():create()
        // which needs a server update tick to materialize in inventory.
        xrr_schedule_deferred_box_send(sender, id, /*solicited=*/true, /*kind=*/1);
        return;
    }

    // Box (kind==0): run the box-open callback host-side, `who` = the peer's
    // avatar (0 = not materialised yet), so mod loot generators execute where
    // alife spawns work. Third-party listeners on that callback are free to
    // spawn into any box, not just treasures, and they mutate host-global state
    // — xrr_host_dispatch_box_open owns the containment.
    const u16 avatar = sender_avatar_id(mgr, sender);
    lua_pushnumber(L, id);
    lua_pushnumber(L, avatar == u16(-1) ? 0 : avatar);
    if (!xrr_lua_call_safe(L, "xrr_host_dispatch_box_open", 2))
        Msg("![xrRazom] container_open: xrr_host_dispatch_box_open missing — box "
            "%u serves whatever is already inside it", id);

    // A generator that just fired left its items on the CSE but not in the box's
    // live m_items, which is what the snapshot enumerates — poll until the count
    // grows past the pre-creation baseline so the peer is never handed a set
    // that omits them. is_treasure stays an independent trigger: the eager
    // online-time pass can still be materialising loot queued frames before
    // this request.
    const bool is_treasure = xrr_lua_call_bool(L, "xrr_is_treasure_box", id);
    const u32  pending_new = xrr_creations_pending_for_parent(id);
    xrr_schedule_deferred_box_send(sender, id, /*solicited=*/true,
                                   /*kind=*/0, /*poll=*/is_treasure || pending_new > 0,
                                   pending_new);
}

// Container intent ops (op consumed by the ITEM_INTENT dispatcher in
// xrr_net_rpc.cpp): TAKE / PUT / DETACH_ADDON / UNLOAD.
void xrr_handle_container_intent(lua_State* L, u8 op, XrrReader& rd, HSteamNetConnection sender)
{
    const u8  kind    = rd.r_u8();
    const u32 cont_id = rd.r_u32();

    // DETACH_ADDON: peer → host request, never relayed. The host runs the
    // vanilla detach; the result reaches every peer through the fact channel.
    if (op == XRR_INTENT_DETACH_ADDON)
    {
        const u8 typ = rd.r_u8();
        XrrItemSnapshot snap;
        if (!snap.read(rd)) return;
        auto* mgr = XrrNetManager::get();
        if (mgr && mgr->is_host())
            xrr_host_container_detach_addon(L, sender, kind, static_cast<u16>(cont_id), typ, snap);
        return;
    }

    // UNLOAD: peer → host request, never relayed. The host runs the vanilla
    // unload (ammo spawns into the container); the result reaches every peer
    // through the fact channel.
    if (op == XRR_INTENT_UNLOAD)
    {
        XrrItemSnapshot snap;
        if (!snap.read(rd)) return;
        auto* mgr = XrrNetManager::get();
        if (mgr && mgr->is_host())
            xrr_host_container_unload(sender, kind, static_cast<u16>(cont_id), snap);
        return;
    }

    // DISASSEMBLE (4c): peer → host request, never relayed. The host runs the
    // vanilla per-class disassembly; parts land in the container (vanilla
    // gives them to the item's parent) and ride the creation facts.
    if (op == XRR_INTENT_DISASSEMBLE)
    {
        const u16  item_id = rd.r_u16();
        XrrStrView sec_sv  = rd.r_str();
        XrrStrView tool_sv = rd.r_str();
        if (!rd.good()) return;
        char sec[128], tool[128];
        xrr_copy_strview(sec, sec_sv);
        xrr_copy_strview(tool, tool_sv);

        auto* mgr = XrrNetManager::get();
        if (!mgr || !mgr->is_host()) return;
        const u64 netid = mgr->get_player_manager()->netid_by_conn(sender);
        const u32 hid   = netid ? mgr->player_dummy_host_id(netid) : 0;
        xrr_host_container_disassemble(L, sender, kind, static_cast<u16>(cont_id),
                                       item_id, sec, tool,
                                       hid ? static_cast<u16>(hid) : u16(-1));
        return;
    }

    // TAKE/PUT are peer → host INTENTS only. The host answers with facts —
    // for a routed TAKE (4b) that includes the SENDER, whose dest-self
    // ITEM_MOVE is its only confirmation; a PUT stays report-style and its
    // sender stays excluded.
    auto* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host())
    {
        Msg("![xrRazom] container intent op %u reached a peer — retired direction, dropped",
            op);
        return;
    }

    // A container move is a possession change, so it needs the avatar of the
    // peer whose intent this is (u16(-1) = not materialised yet — a PUT still
    // degrades inside the apply; a TAKE refuses).
    const u64 netid = mgr->get_player_manager()->netid_by_conn(sender);
    const u32 hid   = netid ? mgr->player_dummy_host_id(netid) : 0;
    const u16 taker_avatar_id = hid ? static_cast<u16>(hid) : u16(-1);

    if (op == XRR_INTENT_TAKE)
    {
        // Frame-coalesced batch: id + section per item.
        const u16 count = rd.r_u16();
        xr_vector<std::pair<u16, xr_string>> items;
        items.reserve(count);
        for (u16 i = 0; i < count && rd.good(); ++i)
        {
            const u16   iid = rd.r_u16();
            XrrStrView  sv  = rd.r_str();
            char sec[128];
            xrr_copy_strview(sec, sv);
            items.emplace_back(iid, sec);
        }
        if (!rd.good() || items.empty()) return;
        xrr_apply_container_take(kind, static_cast<u16>(cont_id), items,
                                 taker_avatar_id, static_cast<u32>(sender));
        return;   // refresh scheduled inside the apply
    }

    XrrItemSnapshot snap;
    if (!snap.read(rd)) return;

    xrr_apply_container_put(kind, static_cast<u16>(cont_id), snap,
                            taker_avatar_id, static_cast<u32>(sender));

    xrr_schedule_container_refresh(static_cast<u16>(cont_id));
}

// ── NPC lock handlers ────────────────────────────────────────────────────────

// Host-authoritative test: may the peer behind `sender` open dialog with this
// NPC? Alive + per-peer hostility are checked in C++; the vanilla usability rule
// (xr_meet's `use` condlist) is evaluated in Lua with the peer's PROXY
// substituted for the actor, so dist_to_actor_le measures where the peer stands.
// Deliberately NOT IsTalkEnabled(): xr_meet drives it from the HOST actor's
// proximity, so a friendly NPC reads talk-disabled whenever a *peer* is the one
// walking up. The usability half is a CONVERSATION rule, so XRR_LOCK_TALK only —
// trading at range is the point of the mods that open trade without a dialog.
static bool host_can_peer_interact(lua_State* L, u32 npc_host_id,
                                   HSteamNetConnection sender, XrrLockPurpose purpose)
{
    CObject* npc_obj = Level().Objects.net_Find(static_cast<u16>(npc_host_id));
    if (!npc_obj)
    {
        Msg("[xrRazom] peer interact gate: npc %u not found", npc_host_id);
        return false;
    }

    CEntityAlive* npc_ea = smart_cast<CEntityAlive*>(npc_obj);
    if (!npc_ea || !npc_ea->g_Alive())
    {
        Msg("[xrRazom] peer interact gate: npc %u not alive", npc_host_id);
        return false;
    }

    // Per-peer hostility: resolve the requesting peer's proxy stalker and test
    // the NPC's relation to it. CAI_Stalker::tfGetRelationType routes through
    // RELATION_REGISTRY (community + personal goodwill), so an NPC the peer has
    // angered — or one at war with the peer's faction — reads as enemy here even
    // when it stays friendly to the host. Proxy-missing falls through to allow
    // (talk is only attempted when co-located, so the proxy should be online).
    auto* mgr = XrrNetManager::get();
    if (mgr)
    {
        u64 netid = mgr->get_player_manager()->netid_by_conn(sender);
        u32 proxy_hid = (netid != 0) ? mgr->player_dummy_host_id(netid) : 0;
        if (proxy_hid != 0)
        {
            CObject*      proxy_obj = Level().Objects.net_Find(static_cast<u16>(proxy_hid));
            CEntityAlive* proxy_ea  = smart_cast<CEntityAlive*>(proxy_obj);
            if (proxy_ea && npc_ea->is_relation_enemy(proxy_ea))
            {
                Msg("[xrRazom] peer interact gate: npc %u enemy to proxy %u", npc_host_id, proxy_hid);
                return false;
            }

            // Vanilla usability, proxy-as-actor (xrr_patch_meet.script).
            // Missing function / eval error falls through to allow.
            if (proxy_ea && L && purpose == XRR_LOCK_TALK)
            {
                lua_getglobal(L, "xrr_can_peer_talk");
                if (lua_isfunction(L, -1))
                {
                    lua_pushnumber(L, npc_host_id);
                    lua_pushnumber(L, proxy_hid);
                    if (xrr_lua_pcall(L, 2, 1, "NpcLock: xrr_can_peer_talk()"))
                    {
                        const bool ok = lua_toboolean(L, -1) != 0;
                        lua_pop(L, 1);
                        if (!ok) return false;
                    }
                }
                else
                    lua_pop(L, 1);
            }
        }
    }

    return true;
}

// NPC pstor snapshot appended to the lock grant (u16 count + count × [key,
// value]). The peer's mirror never runs binder schemes (AI severed in C++), so
// pstor-based dialog preconditions — wounded_state (wound manager), victim_
// surrender, arbitrary mod save_var flags — are blind there. Snapshotting the
// host's pstor at grant time, before the peer builds its phrase list, covers
// the whole class with one message and no per-tick traffic. Different owner
// than JOIN_ACTOR_PSTOR (an NPC's pstor, not the actor's) — shares only the
// serializer and pstor_strip_key, whose sole remaining caller this is.
static void write_npc_pstor_blob(lua_State* L, u32 npc_host_id, XrrWriter& w)
{
    const size_t count_off = w.buf.size();
    w.w_u16(0);
    u16 count = 0;

    lua_getglobal(L, "xrr_get_npc_pstor");
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return; }
    lua_pushnumber(L, npc_host_id);
    if (!xrr_lua_pcall(L, 1, 1, "NpcLock: xrr_get_npc_pstor()")) return;
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return; }

    lua_pushnil(L);
    while (lua_next(L, -2) != 0)
    {
        // Strict LUA_TSTRING check (not lua_isstring): lua_tolstring on a
        // numeric key would convert it in place and corrupt lua_next.
        if (lua_type(L, -2) == LUA_TSTRING)
        {
            size_t klen = 0;
            const char* key = lua_tolstring(L, -2, &klen);
            const int vt = lua_type(L, -1);
            if (!pstor_strip_key(key, klen) &&
                vt != LUA_TFUNCTION && vt != LUA_TUSERDATA && vt != LUA_TTHREAD)
            {
                pstor_write_lua_str(w, key, klen);
                pstor_write_value(w, L, -1, 3);
                ++count;
            }
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);  // pstor table

    pstor_patch_u16(w.buf, count_off, count);
}

static void handle_npc_lock(lua_State* L, XrrReader& rd, HSteamNetConnection sender)
{
    u32 npc_host_id = rd.r_u32();
    auto* mgr = XrrNetManager::get();
    if (!mgr) return;

    // Host path: process the lock request.
    if (mgr->is_host())
    {
        // What the peer wants the NPC for — the gate below differs. The
        // host→peer broadcast at the tail carries no purpose byte, and never
        // reaches this branch.
        const auto purpose = static_cast<XrrLockPurpose>(rd.r_u8());

        // xrRazom: gate the grant on genuine talkability for THIS peer (see
        // host_can_peer_interact). Without this gate the peer talk path is
        // gateless: RunTalkDialog takes the request-sent branch before OfferTalk,
        // and ResumeTalkDialog opens the window with no alive/relation check.
        if (!host_can_peer_interact(L, npc_host_id, sender, purpose))
        {
            XrrWriter wr;
            wr.w_u32(npc_host_id);
            wr.w_u8(2);  // 2 = refused: not talkable / hostile to this peer
            mgr->send_rpc_to_conn(sender, XrrMsgType::NPC_LOCK_RESULT, wr.buf);
            Msg("[xrRazom] handle_npc_lock HOST: talk REFUSED npc_host_id=%u (not talkable / hostile to peer)", npc_host_id);

            // Vanilla answers a use-press on a non-talkable NPC with snd_on_use
            // ("go talk to the leader"). A peer's press reaches the host only as
            // this refused request, so fire the line here with the peer's proxy
            // as the actor — sound replication carries it back. Nobody pressed
            // use for a trade request, so it stays silent.
            const u64 netid     = mgr->get_player_manager()->netid_by_conn(sender);
            const u32 proxy_hid = (netid != 0) ? mgr->player_dummy_host_id(netid) : 0;
            if (proxy_hid != 0 && purpose == XRR_LOCK_TALK)
            {
                lua_pushnumber(L, npc_host_id);
                lua_pushnumber(L, proxy_hid);
                xrr_lua_call_safe(L, "xrr_on_peer_npc_talk_refused", 2);
            }
            return;
        }

        bool granted = xrr_npc_lock_try(npc_host_id, sender);

        Msg("[xrRazom] handle_npc_lock HOST: npc_host_id=%u granted=%s", npc_host_id, granted ? "yes" : "no");

        XrrWriter wr;
        wr.w_u32(npc_host_id);
        wr.w_u8(granted ? 1 : 0);
        if (granted)
            write_npc_pstor_blob(L, npc_host_id, wr);
        mgr->send_rpc_to_conn(sender, XrrMsgType::NPC_LOCK_RESULT, wr.buf);

        if (granted)
        {
            // Mark busy locally (host).
            xrr_npc_busy_add(static_cast<u16>(npc_host_id));

            // Disable talk on host's NPC.
            CObject* obj = Level().Objects.net_Find(static_cast<u16>(npc_host_id));
            if (obj)
            {
                CInventoryOwner* owner = smart_cast<CInventoryOwner*>(obj);
                if (owner)
                {
                    owner->DisableTalk();
                    owner->DisableTrade();
                }
            }

            // Broadcast to OTHER peers so they disable talk on their local copy.
            XrrWriter bcast;
            bcast.w_u32(npc_host_id);
            mgr->send_rpc_all_except(sender, XrrMsgType::NPC_LOCK, bcast.buf);

            // A peer talking to this NPC counts as its "first meet" — vanilla
            // sets after_first_meet only via the host actor's own dialog use
            // (xr_meet.notify_on_use), so without this the xr_meet threat
            // reaction ("lower your weapon") never clears for armed peers. A
            // trade lock is not a meeting — the peer may be a level away.
            if (purpose == XRR_LOCK_TALK)
            {
                lua_pushnumber(L, npc_host_id);
                xrr_lua_call_safe(L, "xrr_on_peer_npc_talk", 1);
            }
        }
        return;
    }

    // Peer path: received broadcast from host — another peer/host locked this NPC.
    // The mirror wears the host's id, so the id IS the local id.
    const u16 local_id = static_cast<u16>(npc_host_id);

    xrr_npc_busy_add(local_id);

    CObject* obj = Level().Objects.net_Find(local_id);
    if (obj)
    {
        CInventoryOwner* owner = smart_cast<CInventoryOwner*>(obj);
        if (owner)
        {
            owner->DisableTalk();
            owner->DisableTrade();
            Msg("[xrRazom] handle_npc_lock PEER: disabled talk on local_id=%u (host_id=%u)", local_id, npc_host_id);
        }
    }
}

static void handle_npc_lock_result(lua_State* L, XrrReader& rd)
{
    u32 npc_host_id = rd.r_u32();
    u8  result      = rd.r_u8();
    auto* mgr = XrrNetManager::get();
    if (!mgr) return;

    Msg("[xrRazom] handle_npc_lock_result PEER: npc_host_id=%u result=%s",
        npc_host_id, (result == 1) ? "GRANTED" : (result == 2) ? "REFUSED" : "BUSY");

    // The pending entry can have moved on since the request. Acting on a stale
    // grant would route by the CURRENT purpose — resuming a dialog the host has
    // not granted, or soliciting the wrong trader stock. Hand it back instead.
    if (npc_host_id != xrr_pending_npc_lock_host_id())
    {
        Msg("[xrRazom] handle_npc_lock_result: stale grant for npc=%u (we now want %u) — returning it",
            npc_host_id, xrr_pending_npc_lock_host_id());
        if (result == 1)
            xrr_send_npc_unlock(npc_host_id);
        return;
    }

    if (result == 1)
    {
        // Install the NPC pstor snapshot appended to the grant (see
        // write_npc_pstor_blob) into the local mirror's storage BEFORE resuming
        // the dialog, so the phrase list is built against the host's state
        // (wounded_state, victim_surrender, mod save_var flags).
        if (rd.good())
        {
            const u16 lid = static_cast<u16>(npc_host_id);

            const u16 count = rd.r_u16();
            u16 applied = 0;
            for (u16 i = 0; rd.good() && i < count; ++i)
            {
                XrrStrView key = rd.r_str();
                pstor_read_value(rd, L);                   // pushes value
                lua_getglobal(L, "xrr_install_npc_pstor_var");
                if (lua_isfunction(L, -1))
                {
                    lua_pushnumber(L, lid);
                    lua_pushlstring(L, key.ptr, key.len);
                    lua_pushvalue(L, -4);                  // value copy
                    if (xrr_lua_pcall(L, 3, 0, "xrr_install_npc_pstor_var"))
                        ++applied;
                }
                else
                    lua_pop(L, 1);                         // non-function global
                lua_pop(L, 1);                             // value
            }
            if (count)
                Msg("[xrRazom] NPC_LOCK_RESULT: npc pstor snapshot %u/%u vars -> local_id=%u",
                    applied, count, lid);
        }

        // Resume whatever asked for it: a dialog request reopens the talk
        // window, a trade request has no dialog and picks the open back up.
        if (xrr_pending_npc_lock_purpose() == XRR_LOCK_TRADE)
        {
            xrr_trade_lock_granted();
            xrr_trade_open_after_lock(static_cast<u16>(npc_host_id));
        }
        else if (g_pGameLevel)
        {
            CActor* actor = smart_cast<CActor*>(Level().CurrentEntity());
            if (actor)
                actor->ResumeTalkDialog();
        }
    }
    else if (result == 2)
    {
        // Refused: the NPC is genuinely not talkable for us (dead, in a
        // scripted/combat state, or hostile to this peer). Just drop the
        // pending request — pressing use does nothing, like any NPC you can't
        // talk to in vanilla. No "busy" tip (that's a different situation).
        xrr_clear_pending_npc_lock();
    }
    else
    {
        xrr_clear_pending_npc_lock();
        // Denied because another player holds the dialog lock — show "NPC busy".
        xrr_lua_call_safe(L, "xrr_on_npc_lock_denied", 0);
    }
}

static void xrr_enable_npc_talk(u32 npc_host_id)
{
    const u16 local_id = static_cast<u16>(npc_host_id);

    xrr_npc_busy_remove(local_id);

    CObject* obj = Level().Objects.net_Find(local_id);
    if (obj)
    {
        CInventoryOwner* owner = smart_cast<CInventoryOwner*>(obj);
        if (owner)
        {
            owner->EnableTalk();
            owner->EnableTrade();
            Msg("[xrRazom] NPC_UNLOCK: re-enabled talk on local_id=%u (host_id=%u)", local_id, npc_host_id);
        }
    }
}

// Host-side full unlock for one NPC — see xrr_npc_lock.h. The lock-map entry is
// usually already gone (the disconnect path erased it via release_all); the
// release here is idempotent and just guards against other callers.
void xrr_host_force_unlock_npc(u32 npc_host_id)
{
    auto* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    xrr_npc_lock_release(npc_host_id);
    xrr_host_forget_trade_lock(static_cast<u16>(npc_host_id));
    xrr_enable_npc_talk(npc_host_id);  // clears busy + EnableTalk/Trade on host copy

    // Tell every remaining peer to re-enable talk on its mirror of this NPC.
    xrr_send_npc_unlock(npc_host_id);  // host → send_rpc_all
    Msg("[xrRazom] xrr_host_force_unlock_npc: NPC %u unlocked after peer drop", npc_host_id);
}

static void handle_npc_unlock(lua_State* /*L*/, XrrReader& rd, HSteamNetConnection sender)
{
    u32 npc_host_id = rd.r_u32();
    auto* mgr = XrrNetManager::get();
    if (!mgr) return;

    if (mgr->is_host())
    {
        xrr_npc_lock_release(npc_host_id);
        xrr_enable_npc_talk(npc_host_id);

        XrrWriter w;
        w.w_u32(npc_host_id);
        mgr->send_rpc_all_except(sender, XrrMsgType::NPC_UNLOCK, w.buf);
    }
    else
    {
        // Peer received broadcast — re-enable talk locally, and let go of our
        // own claim if this was it, or the NPC reads talkable while
        // xrr_talk_peer_request still refuses every F-press on it.
        xrr_enable_npc_talk(npc_host_id);
        xrr_peer_forget_lock(npc_host_id);
    }
}

// ── Trader sync handlers ─────────────────────────────────────────────────────

// Trader intent ops BUY / SELL (op consumed by the ITEM_INTENT dispatcher).
// PeerDb tracking: trader transactions fire CActor::OnItemTake on the peer, so
// xrr_on_actor_item_take emits ITEM_INTENT ADD with full state — no direct
// PeerDb call here.
void xrr_handle_trader_intent(u8 op, XrrReader& rd, HSteamNetConnection sender)
{
    u32 npc_host_id = rd.r_u32();
    XrrItemSnapshot snap;
    if (!snap.read(rd)) return;

    const u16 avatar = sender_avatar_id(XrrNetManager::get(), sender);
    if (op == XRR_INTENT_BUY)
        xrr_host_process_buy(npc_host_id, snap, sender, avatar);
    else
        xrr_host_process_sell(npc_host_id, snap, sender, avatar);
}

// ── MUTANT_LOOT — host-authoritative mutant-corpse loot ──────────────────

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
────
// Wire spec in xrr_net_rpc.h. Host logic lives in Lua (xrr_net_server.script:
// OnMutantLootRequest/OnMutantLootClose — it drives vanilla ui_mutant_loot
// state); peer logic in xrr_net_client/xrr_patch_client. This handler only
// marshals ids (host↔local mapping, same policy as container sync) and the
// pstor loot-table blob.
static void handle_mutant_loot(lua_State* L, XrrReader& rd, HSteamNetConnection sender)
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

// NPC_FLAGS — host-computed per-NPC capability edge (talkable / trader).
// Peer stores the byte; xrr_npc_talk_allowed and xrr_npc_is_trader read it.
static void handle_npc_flags(XrrReader& rd)
{
    const u32 npc_host_id = rd.r_u32();
    const u8  flags       = rd.r_u8();
    auto* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host()) return;
    xrr_npc_flags_apply(static_cast<u16>(npc_host_id), flags);
}

// ── Dispatcher ───────────────────────────────────────────────────────────────

bool xrr_dispatch_npc_trade_msg(lua_State* L, XrrMsgType type, XrrReader& rd,
                                HSteamNetConnection sender)
{
    switch (type)
    {
    case XrrMsgType::MUTANT_LOOT:         handle_mutant_loot(L, rd, sender); return true;
    case XrrMsgType::CONTAINER_OPEN:      handle_container_open(L, rd, sender); return true;
    case XrrMsgType::CONTAINER_SNAPSHOT:  xrr_receive_container_snapshot(L, rd); return true;
    case XrrMsgType::NPC_LOCK:            handle_npc_lock(L, rd, sender); return true;
    case XrrMsgType::NPC_LOCK_RESULT:     handle_npc_lock_result(L, rd); return true;
    case XrrMsgType::NPC_UNLOCK:          handle_npc_unlock(L, rd, sender); return true;
    case XrrMsgType::NPC_FLAGS:           handle_npc_flags(rd); return true;
    default: return false;
    }
}
