#include "stdafx.h"
#include "pch_script.h"
#include "../core/xrr_lua_call.h"
#include "xrr_net_rpc.h"
#include "xrr_net_manager.h"
#include "xrr_rpc_join.h"
#include "xrr_rpc_pda.h"
#include "xrr_info_filter.h"
#include "xrr_host_transition.h"
#include "xrr_world_entry.h"
#include "xrr_net_level_change.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "../player/xrr_peer_data.h"
#include "../player/xrr_player_manager.h"
#include "../sync/xrr_join_sync.h"
#include "../sync/xrr_pstor_serialize.h"
#include "../sync/xrr_peer_pstor.h"
#include "../sync/xrr_peer_mdata.h"
#include "../sync/xrr_pda_sync.h"
#include "../sync/xrr_news_i18n.h"
#include "../sync/xrr_destroyable_sync.h"
#include "../core/xrr_id_space.h"
#include "../sync/xrr_possession.h"
#include "../sync/xrr_physics_sync.h"
#include "../sync/xrr_achievement_sync.h"
#include "../sync/xrr_route_sync.h"
#include "../sync/xrr_encyclopedia_sync.h"
#include "../sync/xrr_squad_sync.h"
#include "../sync/xrr_world_seed.h"
#include "Level.h"
#include "actor_defs.h"
#include "Actor.h"
#include "ai_space.h"
#include "script_engine.h"
#include "UIGameSP.h"
#include "ui/UITalkWnd.h"
#include "ai_object_location.h"
#include "../../TorridZone.h"
#include "../../../xrEngine/objectanimator.h"
#include "../../../xrEngine/xr_ioconsole.h"

static XrrWorldEntry s_world_entry;

XrrWorldEntry& xrr_world_entry()  { return s_world_entry; }
void xrr_world_entry_reset()      { s_world_entry.reset(); }

void XrrWorldEntry::reset()
{
    clear_pending_faction();   // else a later SOLO new game inherits the co-op faction
    m_host_eco_tier = 1;       // else the next session's loadout dialog shows this one's tier
    // Consumed only at world-live, which a mid-load disconnect never reaches.
    m_join_died     = false;
    m_join_complete = false;
    // A queued rejoin never booted, so its latch would misreport the next solo
    // new game's fake_start as a lost session.
    if (m_pending_auto_rejoin) m_coop_boot_latch = false;
    m_pending_auto_rejoin     = false;  // else host-quit during a queued rejoin boots an unwanted new game
    m_pending_clock_ms        = 0;      // a SOLO world must not inherit a dead session's clock
    m_await_bundle_since      = 0;
    m_await_bundle            = false;
    m_await_group             = false;
    m_pending_show_connecting = false;
    m_pending_world_sync      = false;
    m_join_bulk_received      = false;
    m_boot_in_flight          = false;
    // Deliberately kept: m_coop_boot_latch (it reports a mid-boot end_session),
    // m_host_auto_attempted (no re-host after a disconnect) and m_shroud_on.
    m_deferred_load_level.clear();
    m_held_actor_state.clear();
}

// Spans the host's whole save load, which on GAMMA routinely runs past 30 s.
static constexpr u32 XRR_AWAIT_BUNDLE_MS = 120000;

void XrrWorldEntry::arm_await_bundle()
{
    const u32 now = Device.TimerAsync();
    m_await_bundle_since = now ? now : 1;
    m_await_bundle       = true;
    m_await_group        = true;
}

bool XrrWorldEntry::await_bundle_expired() const
{
    return m_await_bundle_since && Device.TimerAsync() - m_await_bundle_since >= XRR_AWAIT_BUNDLE_MS;
}

void XrrWorldEntry::drop_held_actor_state(pcstr reason)
{
    if (m_held_actor_state.empty()) return;
    Msg("[xrRazom] actor-state hold: dropped %u held messages (%s)",
        (u32)m_held_actor_state.size(), reason ? reason : "");
    m_held_actor_state.clear();
}

// Stops the engine hook fired by a remote apply from sending straight back out.
static bool s_applying_remote_info_portion = false;

bool xrr_applying_remote_info_portion() { return s_applying_remote_info_portion; }

namespace
{
    struct InfoPortionApplyScope
    {
        InfoPortionApplyScope()  { s_applying_remote_info_portion = true; }
        ~InfoPortionApplyScope() { s_applying_remote_info_portion = false; }
    };
}

// Info-portion deltas

// Set while the peer applies a condlist section whose host-only spawn effect
// also self-latches +info; the host re-derives that info itself.
static bool xrr_peer_suppress_condlist_info()
{
    lua_State* L = ai().script_engine().lua();
    if (!L) return false;
    lua_getglobal(L, "xrr_suppress_condlist_info_sync");
    const bool v = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    return v;
}

// Permanent tracing: a give/disable applied with the talk window open rebuilds
// the dialog question list and breaks in-flight option clicks.
namespace
{
    struct InfoPDiagRec
    {
        u32 win_start      = 0;  // 10s logging window
        u16 win_events     = 0;
        u16 win_logged     = 0;
        u32 osc_start      = 0;  // 5s oscillation window
        u16 osc_events     = 0;
        u32 osc_mute_until = 0;
    };

    bool infop_talk_menu_shown()
    {
        CUIGameSP* ui = smart_cast<CUIGameSP*>(CurrentGameUI());
        return ui && ui->TalkMenu && ui->TalkMenu->IsShown();
    }
}

static void xrr_infoportion_diag_event(pcstr name, bool inbound, bool is_disable)
{
    auto* mgr = XrrNetManager::get();
    if (!mgr || !mgr->has_active_peers()) return;

    static xr_map<shared_str, InfoPDiagRec> s_records;

    const u32 now  = Device.dwTimeGlobal;
    const bool talk = infop_talk_menu_shown();
    InfoPDiagRec& r = s_records[shared_str(name)];

    if (now - r.win_start > 10000)
    {
        if (r.win_events > r.win_logged)
            Msg("[xrRazom] InfoP %s: +%u more in last 10s (log rate-limited)",
                name, u32(r.win_events - r.win_logged));
        r.win_start  = now;
        r.win_events = 0;
        r.win_logged = 0;
    }
    ++r.win_events;
    if (r.win_logged < (talk ? u16(10) : u16(3)))
    {
        ++r.win_logged;
        Msg("[xrRazom] InfoP %s %c%s%s", inbound ? "recv" : "send",
            is_disable ? '-' : '+', name, talk ? " [talk-open]" : "");
    }

    if (now - r.osc_start > 5000)
    {
        r.osc_start  = now;
        r.osc_events = 0;
    }
    ++r.osc_events;
    if (r.osc_events >= 4 && now >= r.osc_mute_until)
    {
        Msg("! [xrRazom] INFO-PORTION OSCILLATION: %s - %u events in 5s; "
            "dialog-click-breaking churn, candidate for BlockInfoPortion or state alignment",
            name, u32(r.osc_events));
        r.osc_mute_until = now + 60000;
    }
}

// originator = Invalid means locally originated.
// include_joining: a joiner's snapshot goes out at LOAD_LEVEL, and it holds these
// in arrival order behind a union-give snapshot, so no delta may be dropped.
static void send_info_portion(XrrNetManager* mgr, pcstr name,
                              HSteamNetConnection originator = k_HSteamNetConnection_Invalid)
{
    if (s_applying_remote_info_portion) return;
    if (!name || !*name) return;
    if (xrr::infofilter::is_local(name)) return;
    if (!mgr->is_host() && xrr_peer_suppress_condlist_info()) return;
    if (originator == k_HSteamNetConnection_Invalid)
        xrr_infoportion_diag_event(name, /*inbound=*/false, /*is_disable=*/false);
    XrrWriter w;
    w.w_u16(1);
    w.w_str(name);
    mgr->route_any_to_any(XrrMsgType::JOIN_INFO_PORTIONS, w.buf, originator,
                          /*include_joining=*/true);
}

static void send_info_portion_disabled(XrrNetManager* mgr, pcstr name,
                                       HSteamNetConnection originator = k_HSteamNetConnection_Invalid)
{
    if (s_applying_remote_info_portion) return;
    if (!name || !*name) return;
    if (xrr::infofilter::is_local(name)) return;
    if (!mgr->is_host() && xrr_peer_suppress_condlist_info()) return;
    if (originator == k_HSteamNetConnection_Invalid)
        xrr_infoportion_diag_event(name, /*inbound=*/false, /*is_disable=*/true);
    XrrWriter w;
    w.w_u16(1);
    w.w_str(name);
    mgr->route_any_to_any(XrrMsgType::INFO_PORTION_DISABLE, w.buf, originator,
                          /*include_joining=*/true);
}

void xrr_on_actor_info_portion(const char* info_id)
{
    if (auto* mgr = XrrNetManager::get())
        send_info_portion(mgr, info_id);
}

void xrr_on_actor_info_portion_disabled(const char* info_id)
{
    if (auto* mgr = XrrNetManager::get())
        send_info_portion_disabled(mgr, info_id);
}

// Returns (applied, count). sender == Invalid is the join bulk: never re-broadcast.
static std::pair<u16, u16>
handle_info_portion_payload(XrrReader& rd, lua_State* L,
                            const char* method_name,
                            HSteamNetConnection sender,
                            bool is_disable)
{
    auto* mgr = XrrNetManager::get();

    lua_getglobal(L, "db");
    lua_getfield(L, -1, "actor");
    lua_remove(L, -2);                                   // stack: actor
    const bool has_actor = !lua_isnil(L, -1);
    bool has_method = false;
    if (has_actor)
    {
        lua_getfield(L, -1, method_name);                // stack: actor, method
        has_method = lua_isfunction(L, -1);
        if (!has_method) lua_pop(L, 1);
    }

    const u16 count = rd.r_u16();

    // Re-broadcast only after the apply scope ends. The views point into the
    // inbound packet, valid for this dispatch.
    xr_vector<XrrStrView> names;
    names.reserve(count);

    u16 applied = 0;
    {
        InfoPortionApplyScope scope;
        for (u16 i = 0; i < count && rd.good(); ++i)
        {
            XrrStrView name = rd.r_str();
            names.push_back(name);
            if (has_method)
            {
                lua_pushvalue(L, -1);                    // method copy
                lua_pushvalue(L, -3);                    // self (actor)
                lua_pushlstring(L, name.ptr, name.len);
                if (xrr_lua_pcall(L, 2, 0, nullptr))
                    ++applied;
            }
        }
    }

    if (has_method) lua_pop(L, 1);                       // method
    lua_pop(L, 1);                                       // actor or nil

    if (count == 1 && !names.empty())
    {
        char diag_buf[256];
        xrr_copy_strview(diag_buf, names[0]);
        xrr_infoportion_diag_event(diag_buf, /*inbound=*/true, is_disable);
    }

    if (mgr && mgr->is_host() && sender != k_HSteamNetConnection_Invalid)
    {
        for (const auto& n : names)
        {
            char buf[256];
            xrr_copy_strview(buf, n);
            if (is_disable)
                send_info_portion_disabled(mgr, buf, sender);
            else
                send_info_portion(mgr, buf, sender);
        }
    }

    return { applied, count };
}

static void handle_join_info_portions(XrrReader& rd, lua_State* L,
                                      HSteamNetConnection sender)
{
    const auto r = handle_info_portion_payload(rd, L, "give_info_portion",
                                               sender, /*is_disable=*/false);
    if (r.second > 1)
        Msg("[xrRazom] JoinInfoPortions: applied %u/%u", r.first, r.second);
}

static void handle_info_portion_disabled(XrrReader& rd, lua_State* L,
                                         HSteamNetConnection sender)
{
    const auto r = handle_info_portion_payload(rd, L, "disable_info_portion",
                                               sender, /*is_disable=*/true);
    if (r.second > 1)
        Msg("[xrRazom] InfoPortionDisable: applied %u/%u", r.first, r.second);
}

static void handle_join_actor_pstor(XrrReader& rd, lua_State* L)
{
    const u16 count = rd.r_u16();
    u16 applied = 0;
    for (u16 i = 0; i < count && rd.good(); ++i)
    {
        XrrStrView key = rd.r_str();
        if (xrr_pstor_apply_host_value(L, key.ptr, key.len, rd))
            ++applied;
    }
    Msg("[xrRazom] JoinActorPstor: applied %u/%u entries", applied, count);
}

// Walks xrr_menu.INSTANCE directly: xrr_net_client.script may not be loaded yet
// when SHOW_START arrives on a reconnect.
static void try_show_faction_ui(lua_State* L)
{
    lua_getglobal(L, "xrr_menu");
    if (lua_istable(L, -1))
    {
        lua_getfield(L, -1, "INSTANCE");
        if (!lua_isnil(L, -1))
        {
            lua_getfield(L, -1, "ShowFactionUI");
            if (lua_isfunction(L, -1))
            {
                lua_pushvalue(L, -2);   // self
                xrr_lua_pcall(L, 1, 0, "ShowFactionUI");
            }
            else lua_pop(L, 1);
        }
        lua_pop(L, 1);  // INSTANCE or nil
    }
    lua_pop(L, 1);  // xrr_menu
}

static void try_start_game(lua_State* L)
{
    lua_getglobal(L, "xrr_menu");
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return; }
    lua_getfield(L, -1, "INSTANCE");
    if (lua_isnil(L, -1))    { lua_pop(L, 2); return; }
    lua_getfield(L, -1, "StartGame");
    if (lua_isfunction(L, -1))
    {
        lua_pushvalue(L, -2);   // self
        xrr_lua_pcall(L, 1, 0, "StartGame");
    }
    else lua_pop(L, 1);
    lua_pop(L, 2);  // INSTANCE + xrr_menu
}

// Vanilla ChangeLevel, so the peer's transition is the vanilla one. True only
// when the call returned: a throw inside it leaves the peer where it is.
static bool lua_change_level(lua_State* L, float x, float y, float z, u32 lvid, u32 gvid)
{
    lua_getglobal(L, "xrr_change_level");
    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 1);
        Msg("! [xrRazom] LOAD_LEVEL | xrr_change_level missing");
        return false;
    }
    lua_pushnumber(L, x);
    lua_pushnumber(L, y);
    lua_pushnumber(L, z);
    lua_pushnumber(L, static_cast<lua_Number>(lvid));
    lua_pushnumber(L, static_cast<lua_Number>(gvid));
    if (!xrr_lua_pcall(L, 5, 1, "xrr_change_level")) return false;
    const bool issued = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    return issued;
}

// Join message handlers

// Stashes everything CLevel::xrr_net_start_world consumes.
static void handle_world_create(XrrReader& rd)
{
    auto* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host()) return;

    // With no build in flight, a stash left behind would be swept into the next world.
    if (!xrr_world_entry().boot_in_flight())
    {
        Msg("! [xrRazom] WORLD_CREATE | no world build in flight — discarded");
        return;
    }

    XrrStrView faction = rd.r_str();
    xr_string faction_str(faction.ptr ? faction.ptr : "", faction.len);
    xrr_world_entry().set_pending_faction(faction_str.c_str());

    // Zero is valid (the host's died mark), so presence is tested via rd.ok: an
    // exhausted reader also yields 0.
    float join_health = rd.r_f32();
    if (!rd.ok || !(join_health >= 0.f)) join_health = 1.f;
    mgr->pending_join().set_health(join_health);

    // Stamped in real time, net of queue residence: the load pump freezes dwTimeGlobal.
    {
        const u64   host_time_ms = rd.r_u64();
        const float host_tf      = rd.r_f32();
        if (rd.ok && host_time_ms)
            xrr_world_entry().set_pending_clock(host_time_ms, host_tf,
                                                Device.TimerAsync() - xrr_msg_queue_wait_ms());
    }

    // ID lease, always present. Stashed, not applied: the current generator
    // belongs to the world about to be torn down.
    {
        const u16 lease_n = rd.good() ? rd.r_u16() : 0;
        xr_vector<u16> lease_ids;
        lease_ids.reserve(lease_n);
        for (u16 i = 0; i < lease_n && rd.good(); ++i)
            lease_ids.push_back(rd.r_u16());
        if (!lease_ids.empty())
            xrr::idspace::peer_stash_lease(lease_ids.data(), (u32)lease_ids.size());
    }

    // Static live set, always present. Malformed is skipped, never a return:
    // the world build must still proceed.
    {
        const u32 bit_count = rd.good() ? rd.r_u32() : 0;
        // 64-bit, or bit_count near UINT_MAX wraps past the length guard.
        const u64 byte_count = (static_cast<u64>(bit_count) + 7) / 8;
        if (rd.good() && static_cast<u64>(rd.end - rd.p) >= byte_count)
        {
            xrr_peer_stash_static_live_set(rd.p, bit_count);
            rd.p += byte_count;
        }
        else if (bit_count)
            Msg("![xrRazom][idspace] WORLD_CREATE static live set: malformed block — skipped");
    }

    // The m_data blob, always present: its delivery arms the harvest. A bad
    // length loses the gear block's position, so the whole bundle is skipped.
    {
        const u32 mdata_len = rd.r_u32();
        if (!rd.ok || mdata_len > XRR_PEER_MDATA_BLOB_MAX || mdata_len > rd.remaining())
        {
            rd.ok = false;
            Msg("![xrRazom][PeerMData] WORLD_CREATE m_data block malformed (len %u) — bundle skipped",
                mdata_len);
        }
        else
        {
            xr_vector<u8> mdata(mdata_len);
            if (mdata_len) rd.r_raw(mdata.data(), mdata_len);
            // Host game time of the newest store behind those bytes; 0 = unknown.
            const u64 mdata_at = rd.r_u64();
            mgr->pending_restore().set_mdata(std::move(mdata), mdata_at);
            Msg("[xrRazom][PeerMData] WORLD_CREATE carries %u B — applied ahead of the gear", mdata_len);
        }
    }

    // Bytes remaining, not rd.good(): good() is `ok && p <= end`, still true exactly
    // where a gear-less transition ends.
    if (rd.ok && rd.p < rd.end)
    {
        u32 money      = rd.r_u32();
        u16 item_count = rd.r_u16();
        xr_vector<PeerInventoryItem> inv;
        inv.reserve(item_count);
        for (u16 i = 0; i < item_count && rd.good(); ++i)
        {
            PeerInventoryItem it;
            it.read_entry(rd);
            inv.push_back(std::move(it));
        }
        xr_string armor_sec, weapon_sec, helmet_sec;
        u8 equip_slot = 0;
        if (rd.good())
        {
            XrrStrView a = rd.r_str(); armor_sec.assign(a.ptr, a.len);
            XrrStrView w = rd.r_str(); weapon_sec.assign(w.ptr, w.len);
            equip_slot = rd.r_u8();
        }
        if (rd.good())
        {
            XrrStrView h = rd.r_str(); helmet_sec.assign(h.ptr, h.len);
        }

        xr_string pending_qs[4];
        for (int i = 0; i < 4 && rd.good(); ++i)
        {
            XrrStrView sv = rd.r_str();
            pending_qs[i].assign(sv.ptr, sv.len);
        }

        Msg("[xrRazom] WORLD_CREATE carries inventory: %u items, %u money, armor=%s weapon=%s helmet=%s slot=%u",
            item_count, money, armor_sec.c_str(), weapon_sec.c_str(), helmet_sec.c_str(), equip_slot);
        Msg("[xrRazom] WORLD_CREATE quickslots: [%s] [%s] [%s] [%s]",
            pending_qs[0].c_str(), pending_qs[1].c_str(),
            pending_qs[2].c_str(), pending_qs[3].c_str());
        mgr->pending_restore().set(std::move(inv), money, equip_slot);
        // A fresh character carries all-empty quickslots, which would wipe the
        // new-game defaults from actor.ltx.
        const bool any_qs = !pending_qs[0].empty() || !pending_qs[1].empty()
                         || !pending_qs[2].empty() || !pending_qs[3].empty();
        if (any_qs)
            mgr->pending_restore().set_quickslots(pending_qs);
    }

    Msg("[xrRazom] WORLD_CREATE | faction=%s health=%.3f — stashed for the world step%s",
        faction_str.c_str(), join_health,
        xrr_world_entry().awaiting_bundle() ? " (boot hold waiting)" : "");
    xrr_world_entry().clear_await_bundle();
}

static void handle_load_level(lua_State* L, XrrReader& rd)
{
    // Host → peer only: on the host it would issue a disconnect.
    {
        auto* mgr = XrrNetManager::get();
        if (!mgr || mgr->is_host()) return;
    }

    XrrStrView level_name = rd.r_str();
    u32        lvid       = rd.r_u32();
    u32        gvid       = rd.r_u32();
    float      x          = rd.r_f32();
    float      y          = rd.r_f32();
    float      z          = rd.r_f32();
    // A DETACH is the host's save load starting: rebuild and wait in the boot
    // hold for the WORLD_CREATE minted against the loaded save.
    const u8 load_kind = rd.good() ? rd.r_u8() : u8(XRR_LOAD_TRANSITION);
    const bool is_save_load = (load_kind == XRR_LOAD_SAVE_LOAD_DETACH);

    Msg("[xrRazom] LOAD_LEVEL | target=%.*s lvid=%u gvid=%u kind=%u",
        (int)level_name.len, level_name.ptr, lvid, gvid, (u32)load_kind);

    // Kept in C++: it must survive the Lua VM restart.
    xr_string level_str(level_name.ptr, level_name.len);
    if (auto* mgr = XrrNetManager::get())
    {
        mgr->pending_join().set(level_str.c_str(), lvid, gvid, x, y, z);
        mgr->set_host_directed_level_change(true);

        // The host's PEER_LIVE barrier should make this impossible. A dead actor
        // sends PEER_LIVE with its restore pending by design, hence g_Alive().
        CActor* actor = g_pGameLevel ? Actor() : nullptr;
        if (mgr->pending_restore().has_pending() && actor && actor->g_Alive())
            Msg("! [xrRazom] LOAD_LEVEL | the gear restore is still pending — the host let a "
                "transition through before PEER_LIVE; money and slots will not survive it");

        mgr->reset_level_state();

        // Every LOAD_LEVEL has a WORLD_CREATE and an actor-state group behind it;
        // the one branch that builds no world disarms this below.
        xrr_world_entry().arm_await_bundle();
    }
    XrrPdaSync::invalidate_stale_stash_anchors();
    // Registry entries are kept: the host resyncs them delta-only on re-ready.
    XrrSquadSync::invalidate_local_anchors();

    // The level's task bulk re-seeds the shadows.
    lua_pushlstring(L, level_name.ptr, level_name.len);
    xrr_lua_call_safe(L, "xrr_release_level_shadows", 1);

    // Not level.present(): that is already true inside a boot, before any world exists.
    const bool was_in_game = XrrNetManager::get() && XrrNetManager::get()->is_game_loaded();
    const bool same_level  = was_in_game && g_pGameLevel
                             && level_str == Level().name().c_str();

    // A save load rebuilds even cross-level: ChangeLevel keeps every id the peer
    // ever minted, and the host's fresh-world gear-id bound would collide with them.
    const bool fresh_rejoin = was_in_game && (same_level || is_save_load);

    if (auto* mgr = XrrNetManager::get())
    {
        if (fresh_rejoin)
        {
            // No ChangeLevel: its autosave captures stale xrRazom state that
            // crashes on reload. Execute only defers the disconnect to the event pump.
            Console->Execute("disconnect");
            mgr->set_game_loaded(false);
            mgr->pending_join().set(level_str.c_str(), lvid, gvid, x, y, z);
            mgr->set_host_directed_level_change(true);
            xrr_world_entry().set_pending_auto_rejoin(true);
            xrr_world_entry().arm_boot_in_flight();
            xrr_world_entry().arm_coop_boot_latch();
            // The queued backlog describes the world this message discards.
            xrr_msg_queue_drop_preceding();
            if (load_kind == XRR_LOAD_SAVE_LOAD_DETACH)
            {
                // Held gives belong to the discarded timeline; a union snapshot
                // could not undo them.
                xrr_world_entry().drop_held_actor_state("save-load detach");
            }

            xrr_world_entry().set_pending_world_sync(true);
            Msg("[xrRazom] LOAD_LEVEL | %s — disconnect + fresh rejoin, "
                "load-screen hold armed  game_loaded=%d",
                same_level ? "same-level reload" : "save load (cross-level)",
                (int)mgr->is_game_loaded());
        }
        else if (!was_in_game && !mgr->is_game_loaded())
        {
            xrr_world_entry().set_pending_world_sync(true);
            // A queued auto-rejoin boots in this same menu tick; a second StartGame
            // would start a second level boot and trip R_ASSERT(0 == g_pGameLevel).
            if (!xrr_world_entry().auto_rejoin_pending())
            {
                xrr_world_entry().arm_boot_in_flight();
                xrr_world_entry().arm_coop_boot_latch();
                try_start_game(L);
            }
            else
                Msg("[xrRazom] LOAD_LEVEL | pre-game boot skipped — auto-rejoin already pending");
        }
        else if (was_in_game && !fresh_rejoin)
        {
            if (lua_change_level(L, x, y, z, lvid, gvid))
            {
                // Only after the call returned: a refused one leaves the peer
                // playing this world.
                mgr->set_game_loaded(false);
                xrr_world_entry().set_pending_world_sync(true);
                // No coop-boot latch: a ChangeLevel from a live world never ends at fake_start.
                xrr_world_entry().arm_boot_in_flight();
                xrr_msg_queue_drop_preceding();
                Msg("[xrRazom] LOAD_LEVEL | cross-level transition — load-screen hold armed");
            }
            else
            {
                // Left armed, these gates make the next changer transition the
                // peer alone with CLIENT_READY suppressed.
                mgr->set_host_directed_level_change(false);
                mgr->pending_join().clear();
                xrr_world_entry().clear_await_bundle();
                xrr_world_entry().clear_await_group();
                Msg("! [xrRazom] LOAD_LEVEL | ChangeLevel not issued — "
                    "transition gates rolled back (peer stays on %s)",
                    g_pGameLevel ? Level().name().c_str() : "<no level>");
            }
        }
    }
}

static void write_config_bool(lua_State* L, int cfg_idx, const char* key, bool value)
{
    lua_getfield(L, cfg_idx, "w_value");
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return; }
    lua_pushvalue(L, cfg_idx);                      // self (config)
    lua_pushliteral(L, "character_creation");
    lua_pushstring(L, key);
    lua_pushboolean(L, value ? 1 : 0);
    xrr_lua_pcall(L, 4, 0, key);
}

// ui_mm_faction_select reads these when the peer's new_game boots.
static void write_game_mode_config(lua_State* L, u8 flags)
{
    lua_getglobal(L, "axr_main");
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return; }
    lua_getfield(L, -1, "config");
    if (lua_isnil(L, -1))    { lua_pop(L, 2); return; }

    const int cfg_idx = lua_gettop(L);
    write_config_bool(L, cfg_idx, "new_game_story_mode", (flags & 0x01) != 0);
    write_config_bool(L, cfg_idx, "new_game_warfare",    (flags & 0x02) != 0);

    lua_getfield(L, cfg_idx, "save");
    if (lua_isfunction(L, -1))
    {
        lua_pushvalue(L, cfg_idx);  // self
        xrr_lua_pcall(L, 1, 0, "config:save()");
    }
    else lua_pop(L, 1);
    lua_pop(L, 2);  // config, axr_main
    Msg("[xrRazom] SHOW_START | wrote game_mode_flags=0x%02X to axr_main.config", flags);
}

static void handle_show_start(lua_State* L, XrrReader& rd)
{
    XrrStrView level_name = rd.r_str();
    u32        lvid       = rd.r_u32();
    u32        gvid       = rd.r_u32();
    float      x          = rd.r_f32();
    float      y          = rd.r_f32();
    float      z          = rd.r_f32();
    u8         game_flags = rd.good() ? rd.r_u8() : u8(0);
    u8         eco_tier   = rd.good() ? rd.r_u8() : u8(0);
    if (!eco_tier) eco_tier = 1;    // byte absent or zero → easiest tier

    Msg("[xrRazom] SHOW_START | target=%.*s lvid=%u gvid=%u game_mode_flags=0x%02X eco_tier=%u",
        (int)level_name.len, level_name.ptr, lvid, gvid, game_flags, eco_tier);

    xr_string level_str(level_name.ptr, level_name.len);
    if (auto* mgr = XrrNetManager::get())
    {
        mgr->pending_join().set(level_str.c_str(), lvid, gvid, x, y, z);
        mgr->pending_join().set_health(1.f);
        // Before try_show_faction_ui: the loadout dialog reads it while constructing.
        xrr_world_entry().set_host_eco_tier(eco_tier);
    }

    write_game_mode_config(L, game_flags);
    try_show_faction_ui(L);
}

void xrr_join_send_character_select(XrrNetManager* mgr, pcstr faction, u32 money,
                                    const xr_vector<PeerInventoryItem>& items)
{
    XrrWriter w;
    w.w_u64(mgr->get_my_snetid());
    w.w_str(faction ? faction : "stalker");
    w.w_u32(money);
    w.w_u16(static_cast<u16>(items.size()));
    for (const auto& it : items)
    {
        w.w_str(it.section.c_str());
        w.w_u16(it.count);
    }
    mgr->send_to_host_reliable(XrrMsgType::PEER_CHARACTER_SELECT, w.buf);
    Msg("[xrRazom] Sent PEER_CHARACTER_SELECT: faction=%s money=%u items=%u",
        faction ? faction : "stalker", money, (u32)items.size());
}

// Replies with LOAD_LEVEL, the reconnect path: the peer runs no vanilla new-game
// character setup.
static void handle_peer_character_select(lua_State* L, XrrReader& rd)
{
    u64        snetid  = rd.r_u64();
    XrrStrView faction = rd.r_str();
    u32        money   = rd.r_u32();
    u16        count   = rd.r_u16();

    auto* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    CActor* host_actor = Actor();
    if (!g_pGameLevel || !host_actor)
    {
        Msg("![xrRazom] PEER_CHARACTER_SELECT ignored — host not in a live level");
        return;
    }

    xr_string nick = mgr->get_player_manager()->peer_nickname(snetid);
    if (nick.empty())
    {
        Msg("![xrRazom] PEER_CHARACTER_SELECT from unknown peer %llu — ignored", snetid);
        return;
    }

    xr_string faction_str;
    if (faction.ptr && faction.len > 0) faction_str.assign(faction.ptr, faction.len);
    else                                faction_str = "stalker";

    PeerPlayerData& pd = mgr->peer_db().ensure(nick.c_str(), snetid);
    pd.faction       = faction_str;
    pd.money         = money;
    pd.has_character  = true;
    pd.inventory.clear();

    u32 synth_id = 0x10000;   // above every u16 id: the serve mints them all
    for (u16 i = 0; i < count && rd.good(); ++i)
    {
        XrrStrView sec = rd.r_str();
        u16        cnt = rd.r_u16();
        if (sec.len == 0) continue;

        PeerInventoryItem it;
        it.peer_item_id = synth_id;
        it.section.assign(sec.ptr, sec.len);
        it.count     = cnt ? cnt : u16(1);
        it.condition = 1.f;
        it.slot      = 0xFF;   // unslotted
        it.place     = 3;      // eItemPlaceRuck

        // Firearms come loaded with their first ammo_class entry.
        if (pSettings->line_exist(it.section.c_str(), "ammo_mag_size"))
        {
            u32 mag = pSettings->r_u32(it.section.c_str(), "ammo_mag_size");
            if (mag > 0)
            {
                it.ammo_elapsed = static_cast<u16>(mag);
                it.ammo_type    = 0;
            }
        }
        pd.inventory.emplace(synth_id, std::move(it));
        ++synth_id;
    }

    const Fvector& pos = host_actor->Position();
    u32 lvid = host_actor->ai_location().level_vertex_id();
    u32 gvid = static_cast<u32>(host_actor->ai_location().game_vertex_id());

    xrr_level_send_load_level(mgr, snetid, Level().name().c_str(), lvid, gvid,
                              pos.x, pos.y, pos.z, pd.faction.c_str(),
                              /*with_seed=*/true, &pd,
                              XRR_LOAD_TRANSITION);

    Msg("[xrRazom] PEER_CHARACTER_SELECT: nick=%s faction=%s money=%u items=%u -> LOAD_LEVEL",
        nick.c_str(), pd.faction.c_str(), money, (u32)pd.inventory.size());

    if (L)
    {
        lua_pushstring(L, nick.c_str());
        lua_pushstring(L, "char");
        lua_pushstring(L, pd.faction.c_str());
        xrr_lua_call_safe(L, "OnJoinNotice", 3);
    }
}

static void handle_join_task_bulk(lua_State* L, XrrReader& rd)
{
    u16 count = rd.r_u16();
    for (u16 i = 0; i < count; ++i)
    {
        XrrStrView task_id     = rd.r_str();
        u32        giver_id    = rd.r_u32();
        u16        stage       = rd.r_u16();
        u32        target_id   = rd.r_u32();  // 0 = no target
        XrrSectionPlacement shadow;   // "" section = no shadow possible
        shadow.read(rd);
        XrrStrView title       = rd.r_str();   // "" = host had none
        XrrStrView descr       = rd.r_str();
        lua_pushlstring(L, task_id.ptr, task_id.len);
        lua_pushnumber(L, giver_id);
        lua_pushnumber(L, stage);
        lua_pushnumber(L, target_id);
        xrr_lua_push_section_placement(L, shadow);
        lua_pushlstring(L, title.ptr, title.len);
        lua_pushlstring(L, descr.ptr, descr.len);
        xrr_lua_call_safe(L, "OnJoinTask", 12);
    }
}

static void handle_join_map_spots(lua_State* L, XrrReader& rd)
{
    u16 count = rd.r_u16();
    Msg("[xrRazom][PDA] JOIN_MAP_SPOTS recv: count=%u", count);
    (void)L;
    char spot_buf[128];
    for (u16 i = 0; i < count; ++i)
    {
        XrrStrView spot_type = rd.r_str();
        u32        server_id = rd.r_u32();
        xr_vector<XrrNewsPart> hint_parts;
        if (!XrrNewsI18n::read_parts(rd, hint_parts)) break;
        const xr_string hint = XrrNewsI18n::rebuild(hint_parts);  // this locale
        xrr_copy_strview(spot_buf, spot_type);
        if (XrrPdaSync::is_sterrain_spot(spot_buf))
            XrrPdaSync::recv_join_sterrain(spot_buf, server_id, hint.c_str());
        else if (XrrPdaSync::is_role_spot(spot_buf))
            XrrPdaSync::recv_join_role_marker(spot_buf, server_id);
        else
            Msg("[xrRazom][PDA] JOIN_MAP_SPOTS unknown family spot=%s id=%u", spot_buf, server_id);
    }
}

static void handle_join_stash_spots(lua_State* /*L*/, XrrReader& rd)
{
    u16 count = rd.r_u16();
    Msg("[xrRazom][PDA] JOIN_STASH_SPOTS recv: count=%u", count);
    char spot_buf[128], sec_buf[128];
    for (u16 i = 0; i < count; ++i)
    {
        u32        host_id = rd.r_u32();
        XrrStrView spot    = rd.r_str();
        XrrSectionPlacement place;
        place.read(rd);
        xr_vector<XrrNewsPart> hint_parts;
        if (!XrrNewsI18n::read_parts(rd, hint_parts)) break;
        const xr_string hint = XrrNewsI18n::rebuild(hint_parts);  // this locale
        xrr_copy_strview(spot_buf, spot);
        xrr_copy_strview(sec_buf,  place.section);
        XrrPdaSync::recv_join_stash_spot(host_id, spot_buf, sec_buf,
                                         place.pos.x, place.pos.y, place.pos.z,
                                         place.lvid, place.gvid, hint.c_str());
    }
}

void xrr_join_resync_difficulty(XrrNetManager* mgr)
{
    if (!mgr->is_host() || !mgr->is_session_active()) return;
    lua_State* const L = mgr->lua_state();
    if (!L) return;
    XrrPlayerManager* players = mgr->get_player_manager();
    for (const auto& p : players->peers())
        if (players->is_ready(p.netid))
            XrrJoinSync::difficulty(p.conn, p.netid, L);
}

static void handle_join_difficulty(lua_State* L, XrrReader& rd)
{
    pstor_read_value(rd, L);  // diff_game table
    pstor_read_value(rd, L);  // diff_eco table
    pstor_read_value(rd, L);  // trader_buy_condition_override (number or nil)
    xrr_lua_call_safe(L, "OnJoinDifficulty", 3);
}

static void handle_join_interactables(lua_State* L, XrrReader& rd)
{
    u16 count = rd.r_u16();
    for (u16 i = 0; i < count; ++i)
    {
        u16 obj_id = rd.r_u16();
        u8  t      = rd.r_u8();

        lua_pushnumber(L, obj_id);
        lua_pushnumber(L, t);
        if (t == 1)
        {
            XrrStrView sv = rd.r_str();
            lua_pushlstring(L, sv.ptr, sv.len);
        }
        else
        {
            lua_pushboolean(L, rd.r_bool() ? 1 : 0);
        }
        xrr_lua_call_safe(L, "OnJoinInteractable", 3);
    }
}

static void handle_client_ready(lua_State* L, XrrReader& rd)
{
    u64        snetid  = rd.r_u64();
    XrrStrView visual  = rd.r_str();
    XrrStrView faction = rd.r_str();
    float      x       = rd.r_f32();
    float      y       = rd.r_f32();
    float      z       = rd.r_f32();
    u32        lvid    = rd.r_u32();
    u32        gvid    = rd.r_u32();
    XrrStrView weapon  = rd.r_str();
    u8         slot    = rd.r_u8();
    s32        reputation = rd.good() ? rd.r_s32() : 0;
    s32        rank       = rd.good() ? rd.r_s32() : 0;
    u16        frontier   = rd.good() ? rd.r_u16() : 0;

    auto* mgr = XrrNetManager::get();
    if (!mgr) return;

    // Checked here, not via sync_join_all: the lease grant below must never
    // re-fire for a duplicate.
    if (mgr->get_player_manager()->is_ready(snetid))
        return;

    // A peer that finished building another level's world is sent back to ours.
    CActor* host_actor = mgr->is_host() ? Actor() : nullptr;
    if (host_actor && g_pGameLevel)
    {
        const CGameGraph::CVertex* gv =
            (gvid < ai().game_graph().header().vertex_count())
                ? ai().game_graph().vertex(static_cast<u16>(gvid)) : nullptr;
        LPCSTR peer_level = gv
            ? *ai().game_graph().header().level(gv->level_id()).name() : "<invalid gvid>";
        LPCSTR host_level = Level().name().c_str();

        if (0 != xr_strcmp(peer_level, host_level))
        {
            xr_string rnick = mgr->get_player_manager()->peer_nickname(snetid);
            PeerPlayerData* rpd = mgr->peer_db().find(rnick.c_str());
            const u8 tries = xrr_host_transition().redirects(snetid);
            if (rpd && rpd->has_character && tries < 3)
            {
                xrr_host_transition().note_redirect(snetid);
                Msg("! [xrRazom] CLIENT_READY from '%s' on level '%s' but host is on '%s' "
                    "— redirect #%u", rnick.c_str(), peer_level, host_level, (u32)tries + 1);

                const Fvector& hpos = host_actor->Position();
                const u32 hlvid = host_actor->ai_location().level_vertex_id();
                const u32 hgvid = static_cast<u32>(host_actor->ai_location().game_vertex_id());
                // The redirect's lease mint is bounded by this frontier; without
                // it, it would hand out ids the peer's generator already owns.
                xrr_note_peer_frontier(snetid, frontier);
                // No bundle, no seed: a cross-level ChangeLevel carries both across.
                xrr_level_send_load_level(mgr, snetid, host_level, hlvid, hgvid,
                                          hpos.x, hpos.y, hpos.z, rpd->faction.c_str(),
                                          /*with_seed=*/false, nullptr,
                                          XRR_LOAD_TRANSITION, rpd->health);
                return;
            }
            Msg("! [xrRazom] CLIENT_READY from '%s' on level '%s' but host is on '%s' "
                "— NOT redirecting (redirects=%u has_character=%d); handling as-is",
                rnick.c_str(), peer_level, host_level, (u32)tries,
                (int)(rpd && rpd->has_character));
        }
        xrr_host_transition().clear_redirects(snetid);
    }

    // Before the grant, so a reconnect within this session is bounded by it.
    xrr_note_peer_frontier(snetid, frontier);

    // Before the grant mints: it must not hand the peer an id its gear holds.
    xrr_reserve_recorded_gear_ids(snetid);

    // Before the join drain, so its mints draw the pool. A re-grant would free
    // the ids the peer holds.
    if (xrr::idspace::host_has_lease(snetid))
        Msg("[xrRazom][idspace] lease: peer %llu already holds its LOAD_LEVEL lease — "
            "CLIENT_READY grant skipped", snetid);
    else
        xrr::idspace::host_grant_lease(snetid, frontier, xrr::idspace::LEASE_INITIAL);

    // Lua's player_ready survives ChangeLevel; the C++ ready set is the one
    // cleared per level, so it alone gates the proxy spawn.
    if (!mgr->get_player_manager()->sync_join_all(snetid, L))
        return;

    bool is_returning = false;
    xr_string nick = mgr->get_player_manager()->peer_nickname(snetid);
    PeerPlayerData* pd = mgr->peer_db().find(nick.c_str());

    if (pd && pd->has_character)
    {
        is_returning = true;
        if (g_pGameLevel && pd->last_level == Level().name().c_str())
        {
            x = pd->last_pos.x;
            y = pd->last_pos.y;
            z = pd->last_pos.z;
        }
    }

    // A returning peer reports before on_game_load sets its community, so its
    // CLIENT_READY carries the default faction.
    xr_string effective_faction;
    if (is_returning && pd && !pd->faction.empty())
        effective_faction = pd->faction;
    else
        effective_faction = xr_string(faction.ptr, faction.len);

    if (pd)
    {
        pd->has_character  = true;
        pd->faction        = effective_faction;
        pd->visual         = xr_string(visual.ptr, visual.len);
        pd->weapon_section = xr_string(weapon.ptr, weapon.len);
        pd->active_slot    = slot;
        if (reputation != 0) pd->reputation = reputation;
        if (rank != 0)       pd->rank       = rank;
        if (g_pGameLevel)
            pd->last_level = Level().name().c_str();
    }

    xrr_lua_push_u64_str(L, snetid);
    lua_pushlstring(L, visual.ptr, visual.len);
    lua_pushlstring(L, effective_faction.c_str(), effective_faction.size());
    lua_pushnumber(L, x);
    lua_pushnumber(L, y);
    lua_pushnumber(L, z);
    lua_pushnumber(L, static_cast<lua_Number>(lvid));
    lua_pushnumber(L, static_cast<lua_Number>(gvid));
    lua_pushlstring(L, weapon.ptr, weapon.len);
    lua_pushnumber(L, slot);
    lua_pushboolean(L, is_returning);
    lua_pushstring(L, nick.c_str());
    xrr_lua_call_safe(L, "OnClientReady", 12);

    // Queued: the avatar OnClientReady just spawned only goes online later this
    // frame, so net_Find is still null here.
    if (pd)
    {
        const u32 avatar_id = mgr->dummies().host_id(snetid);
        if (avatar_id != 0)
            xrr_queue_avatar_materialize(snetid, static_cast<u16>(avatar_id));
        else
            Msg("![xrRazom][possess] CLIENT_READY: no avatar registered for peer %llu — "
                "gear stays PeerDb-only this session", snetid);
    }

    // Must follow both Phase B and the mirror-spawn snapshot OnClientReady emitted.
    mgr->send_rpc_to(snetid, XrrMsgType::JOIN_BULK_COMPLETE, xr_vector<u8>{});
    Msg("[xrRazom] HOST: sent JOIN_BULK_COMPLETE to peer %llu", snetid);
}

// Ends Phase A; opens the peer's first-update gate.
static void handle_join_pre_complete(lua_State* L, XrrReader& /*rd*/)
{
    auto* mgr = XrrNetManager::get();
    Msg("[xrRazom] JOIN_PRE_COMPLETE received  game_loaded=%d  level=%s",
        mgr ? (int)mgr->is_game_loaded() : -1,
        g_pGameLevel ? Level().name().c_str() : "none");
    if (mgr)
        xrr_world_entry().mark_join_complete();
    xrr_lua_call_safe(L, "OnJoinPreComplete", 0);
}

// With a drained mirror-spawn queue, releases the load-screen hold.
static void handle_join_bulk_complete(lua_State* /*L*/, XrrReader& /*rd*/)
{
    auto* mgr = XrrNetManager::get();
    Msg("[xrRazom] JOIN_BULK_COMPLETE received  pending_world_sync=%d  has_pending_spawns=%d",
        mgr ? (int)xrr_world_entry().pending_world_sync() : -1,
        mgr ? (int)mgr->mirrors().has_pending_spawns() : -1);
    if (!mgr) return;
    xrr_world_entry().mark_join_bulk_received();
}

static void handle_join_torrid_zones(XrrReader& rd)
{
    if (!g_pGameLevel) return;

    const u16 count = rd.r_u16();
    u16 applied = 0;

    for (u16 i = 0; i < count; ++i)
    {
        const u16 object_id = rd.r_u16();
        const float t       = rd.r_f32();
        const u8 flags      = rd.r_u8();
        if (!rd.good()) break;

        if (!(flags & 1u)) continue;

        CObject* obj = Level().Objects.net_Find(object_id);
        if (!obj) continue;

        CTorridZone* tz = smart_cast<CTorridZone*>(obj);
        if (!tz) continue;

        CObjectAnimator* anim = tz->animator();
        if (!anim || !anim->IsPlaying()) continue;

        anim->Seek(t);
        anim->Update(0.f);
        tz->XFORM().set(anim->XFORM());
        ++applied;
    }

    Msg("[xrRazom] JOIN_TORRID_ZONES: %u/%u applied", applied, count);
}

void xrr_join_notify_transition_pending(XrrNetManager* mgr, HSteamNetConnection originator)
{
    XrrWriter w;
    w.w_u8(XRR_TRANSITION_NOTICE_PENDING);
    mgr->route_any_to_any(XrrMsgType::TRANSITION_PENDING, w.buf, originator);
    // So on_host_level_change does not announce this transition a second time.
    xrr_host_transition().mark_notice_sent();
}

// No latch to touch: the abort that follows clears it.
void xrr_join_notify_transition_cancel(XrrNetManager* mgr)
{
    XrrWriter w;
    w.w_u8(XRR_TRANSITION_NOTICE_CANCEL);
    mgr->route_any_to_any(XrrMsgType::TRANSITION_PENDING, w.buf, k_HSteamNetConnection_Invalid);
}

bool xrr_dispatch_join_msg(lua_State* L, XrrMsgType type, XrrReader& rd, HSteamNetConnection sender)
{
    switch (type)
    {
    case XrrMsgType::LOAD_LEVEL:
        // Last own-pstor flush before the transition tears the VM down.
        xrr_peer_pstor_on_level_change(L);
        handle_load_level(L, rd);
        return true;

    case XrrMsgType::SHOW_START:
        handle_show_start(L, rd);
        return true;

    case XrrMsgType::PEER_CHARACTER_SELECT:
        handle_peer_character_select(L, rd);
        return true;

    case XrrMsgType::JOIN_TASK_BULK:
        handle_join_task_bulk(L, rd);
        return true;

    case XrrMsgType::JOIN_MAP_SPOTS:
        handle_join_map_spots(L, rd);
        return true;

    case XrrMsgType::JOIN_SQUAD_REGISTRY:
        XrrSquadSync::recv_join_chunk(rd);
        return true;

    case XrrMsgType::JOIN_WORLD_SEED:
        xrr::worldseed::peer_stash_chunk(rd);
        return true;

    case XrrMsgType::JOIN_STASH_SPOTS:
        handle_join_stash_spots(L, rd);
        return true;

    case XrrMsgType::JOIN_DIFFICULTY:
        handle_join_difficulty(L, rd);
        return true;

    case XrrMsgType::JOIN_INTERACTABLES:
        handle_join_interactables(L, rd);
        return true;

    case XrrMsgType::JOIN_INFO_PORTIONS:
        handle_join_info_portions(rd, L, sender);
        return true;

    case XrrMsgType::INFO_PORTION_DISABLE:
        handle_info_portion_disabled(rd, L, sender);
        return true;

    case XrrMsgType::JOIN_ACTOR_PSTOR:
        handle_join_actor_pstor(rd, L);
        return true;

    case XrrMsgType::WORLD_CREATE:
        handle_world_create(rd);
        return true;

    case XrrMsgType::CLIENT_READY:
        handle_client_ready(L, rd);
        return true;

    case XrrMsgType::PEER_LIVE:
        if (auto* mgr = XrrNetManager::get(); mgr && mgr->is_host())
        {
            const u64 netid = mgr->get_player_manager()->netid_by_conn(sender);
            if (netid)
            {
                mgr->get_player_manager()->mark_live(netid);
                Msg("[xrRazom] HOST: peer %llu is live — transitions and save loads no longer wait on it",
                    netid);
            }
        }
        return true;

    case XrrMsgType::JOIN_PRE_COMPLETE:
        handle_join_pre_complete(L, rd);
        return true;

    case XrrMsgType::JOIN_BULK_COMPLETE:
        handle_join_bulk_complete(L, rd);
        return true;

    case XrrMsgType::JOIN_DESTROYED_OBJECTS:
        xrr_handle_join_destroyed_objects(rd);
        return true;

    case XrrMsgType::JOIN_PHYS_OBJECTS:
        xrr_handle_join_phys_objects(rd);
        return true;

    case XrrMsgType::PEER_LEVEL_REQUEST:
        {
            u16     gvid = rd.r_u16();
            u32     lvid = rd.r_u32();
            const Fvector pos    = rd.r_vec3();
            const Fvector angles = rd.r_vec3();
            if (!rd.good()) return true;
            if (auto* mgr = XrrNetManager::get())
            {
                if (xrr_level_handle_peer_request(mgr, gvid, lvid, pos, angles, sender))
                {
                    // Not to the requester: its LOAD_LEVEL is already out, so the
                    // notice would land after its reload and leave a stuck fade.
                    xrr_join_notify_transition_pending(mgr, sender);
                    xrr_lua_call_safe(L, "OnTransitionPending", 0);
                }
            }
        }
        return true;

    case XrrMsgType::TRANSITION_PENDING:
        {
            const u8 notice = rd.r_u8();
            if (!rd.good()) return true;
            if (auto* mgr = XrrNetManager::get())
            {
                // A cancel only travels host -> peer, so it is never relayed.
                if (notice == XRR_TRANSITION_NOTICE_CANCEL)
                {
                    xrr_lua_call_safe(L, "OnTransitionCancel", 0);
                    return true;
                }
                if (mgr->is_host())
                    xrr_join_notify_transition_pending(mgr, sender);
                xrr_lua_call_safe(L, "OnTransitionPending", 0);
            }
        }
        return true;

    case XrrMsgType::JOIN_TORRID_ZONES:
        handle_join_torrid_zones(rd);
        return true;

    case XrrMsgType::JOIN_ACHIEVEMENTS:
        XrrAchievementSync::handle_join_bulk(rd, L);
        return true;

    case XrrMsgType::JOIN_ROUTES:
        XrrRouteSync::handle_join_bulk(rd, L);
        return true;

    case XrrMsgType::JOIN_ENCYCLOPEDIA:
        XrrEncyclopediaSync::handle_join_bulk(rd, L);
        return true;

    default:
        return false;
    }
}
