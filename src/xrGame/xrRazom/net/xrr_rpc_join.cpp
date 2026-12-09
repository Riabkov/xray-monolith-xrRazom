#include "stdafx.h"
#include "pch_script.h"
#include "../core/xrr_lua_call.h"
#include "xrr_net_rpc.h"
#include "xrr_net_manager.h"
#include "xrr_rpc_join.h"
#include "xrr_send.h"
#include "xrr_rpc_pda.h"
#include "xrr_rpc_world.h"
#include "xrr_info_filter.h"
#include "xrr_host_transition.h"
#include "xrr_world_entry.h"
#include "xrr_net_level_change.h"
#include "xrr_phase.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "../player/xrr_peer_data.h"
#include "../player/xrr_peer_proxy.h"
#include "../player/xrr_player_manager.h"
#include "../sync/xrr_join_sync.h"
#include "../sync/xrr_level_music_sync.h"
#include "../sync/xrr_pstor_serialize.h"
#include "../sync/xrr_peer_pstor.h"
#include "../sync/xrr_peer_mdata.h"
#include "../sync/xrr_peer_report.h"
#include "../sync/xrr_pda_sync.h"
#include "../sync/xrr_news_i18n.h"
#include "../sync/xrr_destroyable_sync.h"
#include "../core/xrr_id_space.h"
#include "../sync/xrr_possession.h"
#include "../sync/xrr_achievement_sync.h"
#include "../sync/xrr_route_sync.h"
#include "../sync/xrr_encyclopedia_sync.h"
#include "../sync/xrr_squad_sync.h"
#include "../sync/xrr_world_seed.h"
#include "../sync/xrr_world_rows.h"
#include "../sync/xrr_world_modes.h"
#include "../sync/xrr_npc_info_sync.h"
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

// Spans the host's whole save load, which on GAMMA routinely runs past 30 s;
// the rest is headroom for slow PCs.
static constexpr u32 XRR_AWAIT_BUNDLE_MS = 180000;

// Stops the engine hook fired by a remote apply from sending straight back out.
static bool s_applying_remote_info_portion = false;

XrrWorldEntry& xrr_world_entry()    { return s_world_entry; }
void xrr_world_entry_end_session()  { s_world_entry.reset(); }

void XrrWorldEntry::reset()
{
    clear_pending_faction();   // else a later SOLO new game inherits the co-op faction
    m_host_eco_tier = 1;       // else the next session's loadout dialog shows this one's tier
    clear_pending_world_modes();  // a SOLO world must not take a dead session's modes
    // Consumed only at world-live, which a mid-load disconnect never reaches.
    m_join_died     = false;
    m_join_health   = 1.f;     // else a later SOLO new game spawns at this session's health
    m_join_relocated = false;  // an unconsumed arm must not seed a later SOLO load
    // A queued rejoin never booted, so its latch would misreport the next solo
    // new game's fake_start as a lost session.
    if (m_pending_auto_rejoin) m_coop_boot_latch = false;
    m_pending_auto_rejoin     = false;  // else host-quit during a queued rejoin boots an unwanted new game
    m_boot_shape              = XrrBootShape::Fresh;
    m_pending_clock_ms        = 0;      // a SOLO world must not inherit a dead session's clock
    m_await_bundle_since      = 0;
    m_await_bundle            = false;
    m_await_group             = false;
    m_pending_show_connecting = false;
    enter(XrrEntryPhase::Idle, "session end");
    // Kept once booted: m_coop_boot_latch (it reports a mid-boot end_session),
    // m_host_auto_attempted (no re-host after a disconnect) and m_shroud_on.
    m_deferred_load_level.clear();
    m_held_actor_state.clear();
    m_progress_restored = false;
    drop_parked_credits("session end");
}

void XrrWorldEntry::enter(XrrEntryPhase next, pcstr why)
{
    if (next == m_phase) return;
    using Phase = XrrEntryPhase;
    static constexpr pcstr names[] = { "Idle", "Booting", "Superseded", "Resetting", "Hold",
                                       "HoldJoined", "HoldBulk", "Live", "LiveUnjoined", "AwaitStart" };
    static constexpr struct { Phase from, to; } legal_edges[] = {
        { Phase::Idle,         Phase::Booting      }, { Phase::Idle,       Phase::Superseded   },
        { Phase::Idle,         Phase::LiveUnjoined },
        { Phase::Booting,      Phase::Hold         }, { Phase::Booting,    Phase::Superseded   },
        { Phase::Booting,      Phase::Resetting    }, { Phase::Booting,    Phase::Idle         },
        { Phase::Superseded,   Phase::Idle         }, { Phase::Superseded, Phase::LiveUnjoined },
        { Phase::Resetting,    Phase::LiveUnjoined }, { Phase::Resetting,  Phase::Idle         },
        { Phase::Hold,         Phase::HoldJoined   }, { Phase::Hold,       Phase::Booting      },
        { Phase::Hold,         Phase::LiveUnjoined }, { Phase::Hold,       Phase::Idle         },
        { Phase::HoldJoined,   Phase::HoldBulk     }, { Phase::HoldJoined, Phase::LiveUnjoined },
        { Phase::HoldJoined,   Phase::Idle         },
        { Phase::HoldBulk,     Phase::Live         }, { Phase::HoldBulk,   Phase::LiveUnjoined },
        { Phase::HoldBulk,     Phase::Idle         }, { Phase::HoldBulk,   Phase::AwaitStart   },
        { Phase::AwaitStart,   Phase::Live         }, { Phase::AwaitStart, Phase::LiveUnjoined },
        { Phase::AwaitStart,   Phase::Idle         }, { Phase::AwaitStart, Phase::Booting      },
        { Phase::Live,         Phase::LiveUnjoined }, { Phase::Live,       Phase::Idle         },
        // A queued rejoin outlives a late first update of the dying world, whose hold a
        // JOIN_PRE_COMPLETE or JOIN_BULK_COMPLETE can advance before the menu consumes it.
        { Phase::HoldJoined,   Phase::Booting      }, { Phase::HoldBulk,   Phase::Booting      },
        { Phase::Live,         Phase::Booting      },
        { Phase::LiveUnjoined, Phase::Booting      }, { Phase::LiveUnjoined, Phase::Live       },
        { Phase::LiveUnjoined, Phase::Resetting    }, { Phase::LiveUnjoined, Phase::Idle       },
    };
    bool legal = false;
    for (const auto& edge : legal_edges)
        legal |= edge.from == m_phase && edge.to == next;
    static constexpr pcstr shape_names[] = { "Fresh", "ChangeLevel", "Rejoin" };
    string64 to;
    if (next == Phase::Booting)
        xr_sprintf(to, "Booting/%s%s", shape_names[(u8)m_boot_shape],
                   m_pending_auto_rejoin ? ", rejoin queued" : "");
    else
        xr_strcpy(to, names[(u8)next]);
    xrr_phase_log("entry", names[(u8)m_phase], to, why, legal);
    m_phase = next;
}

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

void XrrWorldEntry::set_progress_restored(bool value, pcstr why)
{
    if (value == m_progress_restored) return;
    m_progress_restored = value;
    Msg("[xrRazom][credit] progress latch %s (%s), %u parked", value ? "set" : "cleared",
        why ? why : "", (u32)m_parked_credits.size());
}

void XrrWorldEntry::drop_parked_credits(pcstr reason)
{
    if (m_parked_credits.empty()) return;
    Msg("! [xrRazom][credit] dropped %u parked credits (%s)", (u32)m_parked_credits.size(),
        reason ? reason : "");
    m_parked_credits.clear();
}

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
    const bool suppressed = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    return suppressed;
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
    InfoPDiagRec& record = s_records[shared_str(name)];

    if (now - record.win_start > 10000)
    {
        if (record.win_events > record.win_logged)
            Msg("[xrRazom] InfoP %s: +%u more in last 10s (log rate-limited)",
                name, u32(record.win_events - record.win_logged));
        record.win_start  = now;
        record.win_events = 0;
        record.win_logged = 0;
    }
    ++record.win_events;
    if (record.win_logged < (talk ? u16(10) : u16(3)))
    {
        ++record.win_logged;
        Msg("[xrRazom] InfoP %s %c%s%s", inbound ? "recv" : "send",
            is_disable ? '-' : '+', name, talk ? " [talk-open]" : "");
    }

    if (now - record.osc_start > 5000)
    {
        record.osc_start  = now;
        record.osc_events = 0;
    }
    ++record.osc_events;
    if (record.osc_events >= 4 && now >= record.osc_mute_until)
    {
        Msg("! [xrRazom] INFO-PORTION OSCILLATION: %s - %u events in 5s; "
            "dialog-click-breaking churn, candidate for BlockInfoPortion or state alignment",
            name, u32(record.osc_events));
        record.osc_mute_until = now + 60000;
    }
}

// originator = Invalid means locally originated. The rows reach joining peers: a
// joiner's snapshot goes out at LOAD_LEVEL, and it holds these in arrival order
// behind a union-give snapshot, so no delta may be dropped.
static void send_info_portion(XrrNetManager* mgr, pcstr name,
                              HSteamNetConnection originator = k_HSteamNetConnection_Invalid)
{
    if (s_applying_remote_info_portion) return;
    if (!name || !*name) return;
    if (xrr::infofilter::is_local(name)) return;
    if (!mgr->is_host() && xrr_peer_suppress_condlist_info()) return;
    if (originator == k_HSteamNetConnection_Invalid)
        xrr_infoportion_diag_event(name, /*inbound=*/false, /*is_disable=*/false);
    XrrWriter writer;
    writer.w_u16(1);
    writer.w_str(name);
    xrr_send_any(XrrMsgType::JOIN_INFO_PORTIONS, writer.buf, originator);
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
    XrrWriter writer;
    writer.w_u16(1);
    writer.w_str(name);
    xrr_send_any(XrrMsgType::INFO_PORTION_DISABLE, writer.buf, originator);
}

static void xrr_on_actor_info_portion(const char* info_id)
{
    if (auto* mgr = XrrNetManager::get())
        send_info_portion(mgr, info_id);
}

static void xrr_on_actor_info_portion_disabled(const char* info_id)
{
    if (auto* mgr = XrrNetManager::get())
        send_info_portion_disabled(mgr, info_id);
}

void xrr_on_info_changed(u16 owner_id, bool is_actor, const char* info_id, bool add)
{
    if (is_actor)
    {
        if (add)
            xrr_on_actor_info_portion(info_id);
        else
            xrr_on_actor_info_portion_disabled(info_id);
    }
    else
        xrr_on_npc_info_portion(owner_id, info_id, add);
}

// Returns (applied, count); names gets every name read. The views point into the
// inbound packet, valid for this dispatch.
static std::pair<u16, u16>
handle_info_portion_payload(XrrReader& rd, lua_State* L,
                            const char* method_name,
                            bool is_disable,
                            xr_vector<XrrStrView>& names)
{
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

    return { applied, count };
}

// Runs after the apply scope has ended: the senders are muted inside it.
static void host_rebroadcast_info_portions(XrrUp& up, const xr_vector<XrrStrView>& names,
                                           bool is_disable)
{
    for (const auto& name : names)
    {
        char buf[256];
        xrr_copy_strview(buf, name);
        if (is_disable)
            send_info_portion_disabled(&up.host.net, buf, up.conn);
        else
            send_info_portion(&up.host.net, buf, up.conn);
    }
}

static void handle_join_info_portions(XrrUp& up)
{
    xr_vector<XrrStrView> names;
    const auto result = handle_info_portion_payload(up.rd, up.L, "give_info_portion",
                                               /*is_disable=*/false, names);
    host_rebroadcast_info_portions(up, names, /*is_disable=*/false);
    if (result.second > 1)
        Msg("[xrRazom] JoinInfoPortions: applied %u/%u", result.first, result.second);
}

static void handle_join_info_portions(XrrDown& down)
{
    xr_vector<XrrStrView> names;
    const auto result = handle_info_portion_payload(down.rd, down.L, "give_info_portion",
                                               /*is_disable=*/false, names);
    if (result.second > 1)
        Msg("[xrRazom] JoinInfoPortions: applied %u/%u", result.first, result.second);
}

static void handle_info_portion_disabled(XrrUp& up)
{
    xr_vector<XrrStrView> names;
    const auto result = handle_info_portion_payload(up.rd, up.L, "disable_info_portion",
                                               /*is_disable=*/true, names);
    host_rebroadcast_info_portions(up, names, /*is_disable=*/true);
    if (result.second > 1)
        Msg("[xrRazom] InfoPortionDisable: applied %u/%u", result.first, result.second);
}

static void handle_info_portion_disabled(XrrDown& down)
{
    xr_vector<XrrStrView> names;
    const auto result = handle_info_portion_payload(down.rd, down.L, "disable_info_portion",
                                               /*is_disable=*/true, names);
    if (result.second > 1)
        Msg("[xrRazom] InfoPortionDisable: applied %u/%u", result.first, result.second);
}

static void handle_join_actor_pstor(XrrDown& down)
{
    lua_State* L  = down.L;
    XrrReader& rd = down.rd;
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
static bool lua_change_level(lua_State* L, float x, float y, float z, float yaw, u32 lvid, u32 gvid)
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
    lua_pushnumber(L, yaw);
    if (!xrr_lua_pcall(L, 6, 1, "xrr_change_level")) return false;
    const bool issued = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    return issued;
}

// Join message handlers

// Stashes everything CLevel::xrr_net_start_world consumes.
static void handle_world_create(XrrDown& down)
{
    XrrNetManager* const mgr = &down.peer.net;
    XrrReader& rd = down.rd;

    // With no build in flight, a stash left behind would be swept into the next world.
    if (!xrr_world_entry().booting())
    {
        Msg("! [xrRazom] WORLD_CREATE | no world build in flight — discarded");
        return;
    }
    xrr::worldrows::peer_note_world_create();

    // Stamped net of queue residence, since the load pump freezes dwTimeGlobal. A
    // malformed head clears rd.ok: every field below falls back to its default.
    {
        xr_vector<u16> lease;
        u64   host_time_ms = 0;
        float host_tf      = 1.f;
        if (xrr_read_world_create_head(rd, lease, host_time_ms, host_tf))
        {
            if (!lease.empty())
                xrr::idspace::peer_stash_lease(lease.data(), (u32)lease.size());
            if (host_time_ms)
                xrr_world_entry().set_pending_clock(host_time_ms, host_tf,
                                                    Device.TimerAsync() - xrr_msg_queue_wait_ms());
        }
        else
            Msg("![xrRazom][idspace] WORLD_CREATE head (lease + clock): malformed — bundle skipped");
    }

    XrrStrView faction = rd.r_str();
    xr_string faction_str(faction.ptr ? faction.ptr : "", faction.len);
    xrr_world_entry().set_pending_faction(faction_str.c_str());

    // Zero is valid (the host's died mark), so presence is tested via rd.ok: an
    // exhausted reader also yields 0.
    float join_health = rd.r_f32();
    if (!rd.ok || !(join_health >= 0.f)) join_health = 1.f;
    xrr_world_entry().set_join_health(join_health);

    // Unreadable still stashes all-off: the apply's forced-off modes must hold.
    const u8 world_modes = rd.r_u8();
    xrr_world_entry().set_pending_world_modes(rd.ok ? world_modes : u8(0));

    // The m_data blob, always present: its delivery lets the sweep arm. A bad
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

    // A gear-less transition ends here; good() would still be true.
    if (rd.ok && rd.cursor < rd.end)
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
        XrrStrView armor = rd.r_str();
        XrrStrView weapon = rd.r_str();
        const xr_string armor_sec(armor.ptr, armor.len), weapon_sec(weapon.ptr, weapon.len);
        const u8 equip_slot = rd.r_u8();
        XrrStrView helmet = rd.r_str();
        const xr_string helmet_sec(helmet.ptr, helmet.len);

        xr_string pending_qs[4];
        for (int i = 0; i < 4; ++i)
        {
            XrrStrView sv = rd.r_str();
            pending_qs[i].assign(sv.ptr, sv.len);
        }
        const u8 lights = rd.r_u8();

        Msg("[xrRazom] WORLD_CREATE carries inventory: %u items, %u money, armor=%s weapon=%s helmet=%s slot=%u",
            item_count, money, armor_sec.c_str(), weapon_sec.c_str(), helmet_sec.c_str(), equip_slot);
        Msg("[xrRazom] WORLD_CREATE quickslots: [%s] [%s] [%s] [%s]",
            pending_qs[0].c_str(), pending_qs[1].c_str(),
            pending_qs[2].c_str(), pending_qs[3].c_str());
        mgr->pending_restore().set(std::move(inv), money, equip_slot, lights);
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

static void handle_load_level(XrrDown& down)
{
    XrrNetManager* const mgr = &down.peer.net;
    lua_State* L  = down.L;
    XrrReader& rd = down.rd;

    XrrStrView level_name = rd.r_str();
    u32        lvid       = rd.r_u32();
    u32        gvid       = rd.r_u32();
    float      x          = rd.r_f32();
    float      y          = rd.r_f32();
    float      z          = rd.r_f32();
    // A DETACH is the host's save load starting: rebuild and wait in the boot
    // hold for the WORLD_CREATE minted against the loaded save.
    const u8 load_kind = rd.r_u8();
    const float yaw    = rd.r_f32();
    const bool is_save_load = (load_kind == XRR_LOAD_SAVE_LOAD_DETACH);

    Msg("[xrRazom] LOAD_LEVEL | target=%.*s lvid=%u gvid=%u kind=%u yaw=%.2f",
        (int)level_name.len, level_name.ptr, lvid, gvid, (u32)load_kind, yaw);

    // Kept in C++: it must survive the Lua VM restart.
    xr_string level_str(level_name.ptr, level_name.len);
    mgr->pending_join().set(level_str.c_str(), lvid, gvid, x, y, z, yaw);
    mgr->set_host_directed_level_change(true);

    // Transitions and save loads wait for PEER_LIVE, a CLIENT_READY redirect does not.
    // A dead actor sends PEER_LIVE with its restore pending by design, hence g_Alive().
    CActor* actor = g_pGameLevel ? Actor() : nullptr;
    if (mgr->pending_restore().has_pending() && actor && actor->g_Alive())
        Msg("! [xrRazom] LOAD_LEVEL | the gear restore is still pending — "
            "money and slots will not survive it");

    // The money and rank this world earned since the last poll; the restore at the
    // next CLIENT_READY, which this report precedes on the wire, would set the older ones.
    if (mgr->is_game_loaded())
        xrr_peer_progress_flush(down.peer);

    // Every boot that expects a bundle starts here, so an id-space latch or a
    // world cut left by a boot that failed before its world step dies here too.
    mgr->end_world("level transition", "LOAD_LEVEL");
    xrr_world_entry().enter(xrr_world_entry().booting() ? XrrEntryPhase::Resetting
                            : mgr->is_game_loaded()     ? XrrEntryPhase::LiveUnjoined
                                                        : XrrEntryPhase::Idle, "LOAD_LEVEL teardown");

    // Held messages describe the world this one replaces, which the snapshot
    // behind it covers; a union snapshot could not undo a held give.
    xrr_world_entry().drop_held_actor_state("LOAD_LEVEL");
    const bool was_restored = xrr_world_entry().progress_restored();
    xrr_world_entry().set_progress_restored(false, "LOAD_LEVEL");

    // Every LOAD_LEVEL has a WORLD_CREATE and an actor-state group behind it;
    // the one branch that builds no world disarms this below.
    xrr_world_entry().arm_await_bundle();
    xrr_world_entry().set_boot_shape(XrrBootShape::Fresh);

    XrrPdaSync::invalidate_stale_stash_anchors();
    // Registry entries are kept: the host resyncs them delta-only on re-ready.
    XrrSquadSync::invalidate_local_anchors();

    // The level's task bulk re-seeds the shadows.
    lua_pushlstring(L, level_name.ptr, level_name.len);
    xrr_lua_call_safe(L, "xrr_release_level_shadows", 1);

    // Not level.present(): that is already true inside a boot, before any world exists.
    const bool was_in_game = mgr->is_game_loaded();
    const bool same_level  = was_in_game && g_pGameLevel
                             && level_str == Level().name().c_str();

    // A save load rebuilds even cross-level: ChangeLevel keeps every id the peer
    // ever minted, and the host's fresh-world gear-id bound would collide with them.
    const bool fresh_rejoin = was_in_game && (same_level || is_save_load);

    if (fresh_rejoin)
    {
        // No ChangeLevel: its autosave captures stale xrRazom state that
        // crashes on reload. Execute only defers the disconnect to the event pump.
        Console->Execute("disconnect");
        mgr->leave_live_world("LOAD_LEVEL: rejoin");
        xrr_world_entry().set_boot_shape(XrrBootShape::Rejoin);
        xrr_world_entry().set_pending_auto_rejoin(true);
        xrr_world_entry().arm_coop_boot_latch();
        xrr::worldrows::peer_arm_expected();
        // The queued backlog describes the world this message discards.
        xrr_msg_queue_drop_preceding(false);
        // A save load's credits belong to the timeline it discards.
        if (is_save_load)
            xrr_world_entry().drop_parked_credits("save load");

        xrr_world_entry().enter(XrrEntryPhase::Booting, same_level ? "LOAD_LEVEL: same-level reload"
                                                                   : "LOAD_LEVEL: save load");
        Msg("[xrRazom] LOAD_LEVEL | %s — disconnect + fresh rejoin, "
            "load-screen hold armed  game_loaded=%d",
            same_level ? "same-level reload" : "save load (cross-level)",
            (int)mgr->is_game_loaded());
    }
    else if (!was_in_game && !mgr->is_game_loaded())
    {
        // Superseded with a rejoin queued: the hold is armed, but no boot of its own.
        xrr_world_entry().enter(xrr_world_entry().auto_rejoin_pending() ? XrrEntryPhase::Superseded
                                                                        : XrrEntryPhase::Booting,
                                "LOAD_LEVEL: new game");
        xrr::worldrows::peer_arm_expected();
        // A queued auto-rejoin boots in this same menu tick; a second StartGame
        // would start a second level boot and trip R_ASSERT(0 == g_pGameLevel).
        if (!xrr_world_entry().auto_rejoin_pending())
        {
            xrr_world_entry().arm_coop_boot_latch();
            try_start_game(L);
        }
        else
            Msg("[xrRazom] LOAD_LEVEL | pre-game boot skipped — auto-rejoin already pending");
    }
    else if (was_in_game && !fresh_rejoin)
    {
        // The RESTORE was minted before this peer's level-change flush reached
        // the host; a refused ChangeLevel keeps the live pstor, which is newer too.
        xrr_world_entry().set_boot_shape(XrrBootShape::ChangeLevel);
        if (lua_change_level(L, x, y, z, yaw, lvid, gvid))
        {
            // Only after the call returned: a refused one leaves the peer
            // playing this world.
            mgr->leave_live_world("LOAD_LEVEL: ChangeLevel");
            // change_level places the actor; a kept target would hold back the
            // CLIENT_READY of its net_Spawn.
            mgr->pending_join().clear();
            // No coop-boot latch: a ChangeLevel from a live world never ends at fake_start.
            xrr_world_entry().enter(XrrEntryPhase::Booting, "LOAD_LEVEL: ChangeLevel");
            // The reload keeps this world: its deltas still apply, after it.
            xrr_msg_queue_drop_preceding(true);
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
            // Its WORLD_CREATE is discarded with no boot in flight, so this
            // re-arms the m_data sweep the level-change flush disarmed.
            xrr_peer_mdata_apply(L, xr_vector<u8>(), 0);
            // The world the peer stays in keeps the restore it already had.
            xrr_world_entry().set_progress_restored(was_restored, "ChangeLevel not issued");
            Msg("! [xrRazom] LOAD_LEVEL | ChangeLevel not issued — "
                "transition gates rolled back (peer stays on %s)",
                g_pGameLevel ? Level().name().c_str() : "<no level>");
        }
    }
}

// ui_mm_faction_select reads it when the peer's new_game boots.
static void write_game_mode_config(lua_State* L, u8 flags)
{
    const XrrNewGameKey story{ "new_game_story_mode", s8((flags & 0x01) != 0) };
    xrr_new_game_config_write(L, &story, 1, true);
    Msg("[xrRazom] SHOW_START | wrote game_mode_flags=0x%02X to axr_main.config", flags);
}

static void handle_show_start(XrrDown& down)
{
    lua_State* L  = down.L;
    XrrReader& rd = down.rd;
    XrrStrView level_name = rd.r_str();
    u32        lvid       = rd.r_u32();
    u32        gvid       = rd.r_u32();
    float      x          = rd.r_f32();
    float      y          = rd.r_f32();
    float      z          = rd.r_f32();
    u8         game_flags = rd.r_u8();
    u8         eco_tier   = rd.r_u8();
    if (!eco_tier) eco_tier = 1;    // zero → easiest tier

    Msg("[xrRazom] SHOW_START | target=%.*s lvid=%u gvid=%u game_mode_flags=0x%02X eco_tier=%u",
        (int)level_name.len, level_name.ptr, lvid, gvid, game_flags, eco_tier);

    xr_string level_str(level_name.ptr, level_name.len);
    down.peer.net.pending_join().set(level_str.c_str(), lvid, gvid, x, y, z, 0.f);
    xrr_world_entry().set_join_health(1.f);
    // Before try_show_faction_ui: the loadout dialog reads it while constructing.
    xrr_world_entry().set_host_eco_tier(eco_tier);

    write_game_mode_config(L, game_flags);
    try_show_faction_ui(L);
}

void xrr_join_send_character_select(XrrPeer& peer, pcstr faction, u32 money,
                                    const xr_vector<PeerInventoryItem>& items)
{
    XrrWriter writer;
    writer.w_u64(peer.net.get_my_snetid());
    writer.w_str(faction ? faction : "stalker");
    writer.w_u32(money);
    writer.w_u16(static_cast<u16>(items.size()));
    for (const auto& it : items)
    {
        writer.w_str(it.section.c_str());
        writer.w_u16(it.count);
    }
    xrr_send(peer, XrrMsgType::PEER_CHARACTER_SELECT, writer.buf);
    Msg("[xrRazom] Sent PEER_CHARACTER_SELECT: faction=%s money=%u items=%u",
        faction ? faction : "stalker", money, (u32)items.size());
}

// Replies with LOAD_LEVEL, the reconnect path: the peer runs no vanilla new-game
// character setup.
static void handle_peer_character_select(XrrUp& up)
{
    lua_State* L  = up.L;
    XrrReader& rd = up.rd;
    u64        snetid  = rd.r_u64();
    XrrStrView faction = rd.r_str();
    u32        money   = rd.r_u32();
    u16        count   = rd.r_u16();
    if (!xrr_sent_by(up, snetid, "PEER_CHARACTER_SELECT")) return;

    // The world is being replaced: its join would be cut from the old world, and its lease
    // minted after the load freed every lease, from a generator about to die.
    if (!xrr_host_transition().settled())
    {
        xrr_host_transition().defer_client_ready(up.conn, up.raw);
        Msg("[xrRazom] PEER_CHARACTER_SELECT from peer %llu held until the world is replaced", snetid);
        return;
    }

    XrrNetManager* const mgr = &up.host.net;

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
    pd.faction         = faction_str;
    pd.money           = money;
    pd.has_character   = true;
    pd.fresh_character = true;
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

    if (!xrr_level_send_load_level(up.host, snetid, Level().name().c_str(), lvid, gvid,
                                   pos.x, pos.y, pos.z, host_actor->Orientation().yaw,
                                   pd.faction.c_str(),
                                   /*with_cut=*/true, &pd,
                                   XRR_LOAD_TRANSITION))
        return;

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

// A peer never runs vanilla's new-game equipment step (xrr_patch_client stubs
// it), so starter items a mod adds there are granted to the avatar from here.
static void fire_peer_new_character(XrrHost& host, lua_State* L, u64 netid)
{
    const xr_string nick = host.net.get_player_manager()->peer_nickname(netid);
    PeerPlayerData* pd = host.net.peer_db().find(nick.c_str());
    if (!pd || !pd->fresh_character) return;

    // The flag waits for the next world entry's PEER_LIVE. A PEER_LIVE replayed behind its
    // CLIENT_READY runs in the frame the avatar was spawned, before it is online.
    const u16 avatar_id = host.net.dummies().avatar_id(netid);
    if (avatar_id == u16(-1) || !Level().Objects.net_Find(avatar_id)) return;
    pd->fresh_character = false;

    lua_pushnumber(L, avatar_id);
    if (!xrr_lua_call_safe(L, "xrr_host_on_peer_new_character", 1))
        Msg("![xrRazom] xrr_host_on_peer_new_character missing/failed for '%s'", nick.c_str());
}

static void handle_join_task_bulk(XrrDown& down)
{
    lua_State* L  = down.L;
    XrrReader& rd = down.rd;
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

static void handle_join_map_spots(XrrDown& down)
{
    XrrReader& rd = down.rd;
    u16 count = rd.r_u16();
    Msg("[xrRazom][PDA] JOIN_MAP_SPOTS recv: count=%u", count);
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
            XrrPdaSync::recv_join_sterrain(down.peer.net,spot_buf, server_id, hint.c_str());
        else if (XrrPdaSync::is_role_spot(spot_buf))
            XrrPdaSync::recv_join_role_marker(spot_buf, server_id);
        else
            Msg("[xrRazom][PDA] JOIN_MAP_SPOTS unknown family spot=%s id=%u", spot_buf, server_id);
    }
}

static void handle_join_stash_spots(XrrDown& down)
{
    XrrReader& rd = down.rd;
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
        XrrPdaSync::recv_stash_add(host_id, spot_buf, sec_buf, hint.c_str());
    }
}

void xrr_join_resync_difficulty()
{
    XrrHost* host = xrr_host();
    if (!host) return;
    lua_State* const L = host->net.lua_state();
    if (!L) return;
    XrrPlayerManager* players = host->net.get_player_manager();
    for (const auto& info : players->peers())
        if (players->is_ready(info.netid))
            XrrJoinSync::difficulty(info.conn, info.netid, L);
}

static void handle_join_difficulty(XrrDown& down)
{
    pstor_read_value(down.rd, down.L);  // diff_game table
    pstor_read_value(down.rd, down.L);  // diff_eco table
    pstor_read_value(down.rd, down.L);  // trader_buy_condition_override (number or nil)
    xrr_lua_call_safe(down.L, "OnJoinDifficulty", 3);
}

static void handle_join_interactables(XrrDown& down)
{
    XrrReader& rd = down.rd;
    u16 count = rd.r_u16();
    for (u16 i = 0; i < count; ++i)
    {
        u16  obj_id = rd.r_u16();
        u8   kind   = rd.r_u8();
        bool on     = rd.r_bool();
        if (!rd.good()) break;
        if (kind == 0) xrr_world_apply_campfire(obj_id, on);
    }
}

static void handle_client_ready(XrrUp& up)
{
    lua_State* L  = up.L;
    XrrReader& rd = up.rd;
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
    s32        reputation = rd.r_s32();
    s32        rank       = rd.r_s32();

    if (!xrr_sent_by(up, snetid, "CLIENT_READY")) return;

    XrrNetManager* const mgr = &up.host.net;

    // Checked here, not via sync_join_all: the lease grant below must never
    // re-fire for a duplicate.
    if (mgr->get_player_manager()->is_ready(snetid))
        return;

    // A peer that finished building another level's world is sent back to ours.
    CActor* host_actor = Actor();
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
                // No bundle, no seed: a cross-level ChangeLevel carries both across.
                xrr_level_send_load_level(up.host, snetid, host_level, hlvid, hgvid,
                                          hpos.x, hpos.y, hpos.z, host_actor->Orientation().yaw,
                                          rpd->faction.c_str(),
                                          /*with_cut=*/false, nullptr,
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

    // Before the grant mints: it must not hand the peer an id its gear holds.
    xrr_reserve_recorded_gear_ids(snetid);

    // A peer whose WORLD_CREATE carried no lease gets one here; a re-grant would
    // free the ids it holds.
    if (xrr::idspace::host_has_lease(snetid))
        Msg("[xrRazom][idspace] lease: peer %llu already holds its LOAD_LEVEL lease — "
            "CLIENT_READY grant skipped", snetid);
    else
        xrr::idspace::host_grant_lease(snetid, xrr::idspace::LEASE_INITIAL);

    // The ready set is cleared per level and alone gates the proxy spawn.
    if (!mgr->get_player_manager()->sync_join_all(up.host, snetid, L))
        return;

    // A ready peer reports its live world, even one the redirect limit left where it is.
    u32 dropped = 0;
    if (mgr->get_player_manager()->end_report_discard(snetid, dropped))
        Msg("! [xrRazom] HOST: peer %llu ready off the loaded level — report discard ended "
            "(%u dropped)", snetid, dropped);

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

    const xr_string visual_sec(visual.ptr, visual.len);
    const xr_string weapon_sec(weapon.ptr, weapon.len);

    if (pd)
    {
        pd->has_character  = true;
        pd->faction        = effective_faction;
        pd->visual         = visual_sec;
        pd->weapon_section = weapon_sec;
        pd->active_slot    = slot;
        // Only a character created since its last world entry has no rank in its record yet;
        // a returning one's last window rides the level-change PEER_PROGRESS flush.
        const bool new_character = pd->fresh_character || !is_returning;
        if (new_character)
        {
            if (reputation != 0) pd->reputation = reputation;
            if (rank != 0)       pd->rank       = rank;
        }
        Msg("[xrRazom][progress] CLIENT_READY rank=%d rep=%d %s -> record rank=%d rep=%d",
            rank, reputation, new_character ? "taken (new character)" : "ignored",
            pd->rank, pd->reputation);
        if (g_pGameLevel)
            pd->last_level = Level().name().c_str();
    }

    Msg("[xrRazom][Server] Client ready: id=%llu visual=%s faction=%s pos=(%.2f,%.2f,%.2f) "
        "lvid=%u gvid=%u weapon=%s slot=%u returning=%d",
        snetid, visual_sec.c_str(), effective_faction.c_str(), x, y, z, lvid, gvid,
        weapon_sec.c_str(), u32(slot), int(is_returning));

    // The creatures go before the avatar, and both before Lua's own join work.
    xrr_proxy_emit_join_sync_to(snetid);
    xrr_proxy_spawn(snetid, nick.c_str(), visual_sec.c_str(), effective_faction.c_str(),
                    weapon_sec.c_str(), slot, x, y, z, lvid, gvid);

    // Kept in C++: the host's Lua VM is rebuilt at every world entry.
    const bool first_ready = mgr->get_player_manager()->mark_ever_ready(snetid);
    xrr_lua_push_u64_str(L, snetid);
    lua_pushstring(L, nick.c_str());
    lua_pushboolean(L, first_ready ? 1 : 0);
    xrr_lua_call_safe(L, "OnClientReady", 3);

    // Queued: the avatar spawned above is online no earlier than the next frame, when
    // CLevel::OnFrame takes its spawn event, so net_Find is still null here.
    if (pd)
    {
        const u16 avatar_id = mgr->dummies().avatar_id(snetid);
        if (avatar_id != u16(-1))
            xrr_queue_avatar_materialize(snetid, avatar_id);
        else
            Msg("![xrRazom][possess] CLIENT_READY: no avatar registered for peer %llu — "
                "gear stays PeerDb-only this session", snetid);
    }

    // Must follow both Phase B and the join emit above.
    xrr_send_to(up.host, snetid, XrrMsgType::JOIN_BULK_COMPLETE, xr_vector<u8>{});
    Msg("[xrRazom] HOST: sent JOIN_BULK_COMPLETE to peer %llu", snetid);
}

// Ends Phase A and marks the join complete; held with the actor state, it replays behind
// the first update's phase edge and ahead of the binder's first update.
static void handle_join_pre_complete(XrrDown& down)
{
    Msg("[xrRazom] JOIN_PRE_COMPLETE received  live=%d  level=%s",
        (int)down.peer.net.is_game_loaded(),
        g_pGameLevel ? Level().name().c_str() : "none");
    XrrWorldEntry& entry = xrr_world_entry();
    if (!entry.joined())
        entry.enter(entry.behind_load_screen() ? XrrEntryPhase::HoldJoined : XrrEntryPhase::Live,
                    "JOIN_PRE_COMPLETE");
    xrr_lua_call_safe(down.L, "OnJoinPreComplete", 0);
}

// With a drained mirror-spawn queue, releases the load-screen hold.
static void handle_join_bulk_complete(XrrDown& down)
{
    XrrWorldEntry& entry = xrr_world_entry();
    Msg("[xrRazom] JOIN_BULK_COMPLETE received  pending_world_sync=%d  has_pending_spawns=%d",
        (int)entry.behind_load_screen(),
        (int)down.peer.net.mirrors().has_pending_spawns());
    // Outside a boot (a refused ChangeLevel, a SESSION_RESET) it is a stale one, ignored.
    if (!entry.bulk_landed() && (entry.behind_load_screen() || entry.booting()))
        entry.enter(XrrEntryPhase::HoldBulk, "JOIN_BULK_COMPLETE");
}

static void handle_join_torrid_zones(XrrDown& down)
{
    XrrReader& rd = down.rd;
    if (!g_pGameLevel) return;

    // The host's phases are as of its send; this is the arrival on the
    // Device.dwTimeGlobal clock.
    const u32 queue_wait_ms = xrr_msg_queue_wait_ms();
    const u32 recv_time     = Device.TimerAsync() - queue_wait_ms;

    const u16 count = rd.r_u16();
    u16 applied = 0;

    for (u16 i = 0; i < count; ++i)
    {
        const u16 object_id = rd.r_u16();
        const float host_phase  = rd.r_f32();
        const u8 flags      = rd.r_u8();
        if (!rd.good()) break;

        if (!(flags & 1u)) continue;

        CObject* obj = Level().Objects.net_Find(object_id);
        if (!obj) continue;

        CTorridZone* tz = smart_cast<CTorridZone*>(obj);
        if (!tz) continue;

        CObjectAnimator* anim = tz->animator();
        if (!anim || !anim->IsPlaying()) continue;

        // The local animator stands at its last update, whichever side of this
        // dispatch that fell on.
        const u32 anim_time = tz->animator_time() ? tz->animator_time() : Device.dwTimeGlobal;
        const s32 shift_ms  = s32(anim_time - recv_time);
        const float local_t = XrrJoinSync::torrid_phase_shifted(anim, host_phase, shift_ms);

        anim->Seek(local_t);
        anim->Update(0.f);
        tz->XFORM().set(anim->XFORM());
        ++applied;

        const SAnimParams& params = anim->anim_param();
        Msg("[xrRazom] JOIN_TORRID_ZONES: id=%u host %.2fs %+d ms -> %.2fs of a %.2fs loop",
            u32(object_id), host_phase, shift_ms, local_t, params.max_t - params.min_t);
    }

    Msg("[xrRazom] JOIN_TORRID_ZONES: %u/%u applied (%u ms since arrival)",
        applied, count, queue_wait_ms);
}

void xrr_join_notify_transition_pending(HSteamNetConnection originator)
{
    XrrWriter writer;
    writer.w_u8(XRR_TRANSITION_NOTICE_PENDING);
    xrr_send_any(XrrMsgType::TRANSITION_PENDING, writer.buf, originator);
    // So on_host_level_change does not announce this transition a second time.
    xrr_host_transition().mark_notice_sent(originator);
}

// Leaves the latch to the caller, which consumed it to learn a notice went out.
void xrr_join_notify_transition_cancel(XrrHost& host)
{
    XrrWriter writer;
    writer.w_u8(XRR_TRANSITION_NOTICE_CANCEL);
    xrr_send(host, XrrMsgType::TRANSITION_PENDING, writer.buf);
}

// A peer whose CLIENT_READY was redirected, or never handled, reports another world: it stays
// not live, so the in-flight barrier keeps counting it.
static void handle_peer_live(XrrUp& up)
{
    XrrPlayerManager* const players = up.host.net.get_player_manager();
    if (!players->is_ready(up.sender))
    {
        Msg("[xrRazom] HOST: PEER_LIVE from peer %llu dropped — not ready in this world", up.sender);
        return;
    }
    players->mark_live(up.sender);
    Msg("[xrRazom] HOST: peer %llu is live — transitions and save loads no longer wait on it",
        up.sender);
    fire_peer_new_character(up.host, up.L, up.sender);
    xrr_level_music_send_current(up.conn);
    // A peer that comes into a world already running (a join, a late peer, xrr_wait_for_players
    // off) starts at its own key press.
    if (xrr_start_gate_open())
        xrr_join_send_world_start(up.host, up.sender, true);
}

void xrr_join_send_world_start(XrrHost& host, u64 netid, bool peer_prompt)
{
    XrrWriter writer;
    writer.w_u8(peer_prompt ? 1 : 0);
    xrr_send_to(host, netid, XrrMsgType::WORLD_START, writer.buf);
    Msg("[xrRazom] HOST: sent WORLD_START to peer %llu (own prompt=%d)", netid, peer_prompt ? 1 : 0);
}

// Set by each WORLD_START: whether this peer's load screen shows the "Press Any Key" prompt.
static bool s_world_start_prompt = false;

bool xrr_peer_skips_load_prompt()
{
    return xrr_peer_world() && !s_world_start_prompt;
}

// The host has started its world: the world held in AwaitStart is let in, and game_loaded
// drops the load screen on its next call. Anywhere else it is stale (a teardown since, or a
// world that never held) and ignored.
static void handle_world_start(XrrDown& down)
{
    const bool prompt = down.rd.r_u8() != 0;
    if (!down.rd.good()) return;
    XrrWorldEntry& entry = xrr_world_entry();
    if (!entry.awaiting_start())
    {
        Msg("[xrRazom] WORLD_START ignored — not awaiting the start");
        return;
    }
    s_world_start_prompt = prompt;
    entry.enter(XrrEntryPhase::Live, "WORLD_START");
    down.peer.net.shroud_release("world start");
}

static void handle_peer_level_request(XrrUp& up)
{
    XrrReader& rd = up.rd;
    u16     gvid = rd.r_u16();
    u32     lvid = rd.r_u32();
    const Fvector pos    = rd.r_vec3();
    const Fvector angles = rd.r_vec3();
    if (!rd.good()) return;
    if (xrr_level_handle_peer_request(up.host, gvid, lvid, pos, angles, up.sender))
    {
        // Not to the requester: its LOAD_LEVEL is already out, so the
        // notice would land after its reload and leave a stuck fade.
        xrr_join_notify_transition_pending(up.conn);
        // The transition has run and consumed its notice; this send re-latched it.
        xrr_host_transition().consume_notice_sent();
        xrr_lua_call_safe(up.L, "OnTransitionPending", 0);
        return;
    }

    // A transition in flight reloads everyone anyway, so there only the latch is cleared.
    XrrHostTransition& tr = xrr_host_transition();
    if (tr.in_flight())
    {
        tr.consume_notice_sent();
        return;
    }
    // A notice another player's accept raised still has its own transition coming.
    if (tr.consume_notice_sent_by(up.conn))
    {
        xrr_join_notify_transition_cancel(up.host);
        xrr_lua_call_safe(up.L, "OnTransitionCancel", 0);
    }
}

// A cancel only travels host -> peer, so the host takes only PENDING.
static void handle_transition_pending(XrrUp& up)
{
    const u8 notice = up.rd.r_u8();
    if (!up.rd.good()) return;
    if (notice == XRR_TRANSITION_NOTICE_CANCEL)
    {
        Msg("![xrRazom][RPC] %s sub %u has no case on the %s — dropped",
            "TRANSITION_PENDING", (u32)notice, "host");
        return;
    }
    xrr_join_notify_transition_pending(up.conn);
    xrr_lua_call_safe(up.L, "OnTransitionPending", 0);
}

static void handle_transition_pending(XrrDown& down)
{
    const u8 notice = down.rd.r_u8();
    if (!down.rd.good()) return;
    if (notice == XRR_TRANSITION_NOTICE_CANCEL)
        xrr_lua_call_safe(down.L, "OnTransitionCancel", 0);
    else
        xrr_lua_call_safe(down.L, "OnTransitionPending", 0);
}

bool xrr_dispatch_join_up(XrrMsgType type, XrrUp& up)
{
    switch (type)
    {
    case XrrMsgType::PEER_CHARACTER_SELECT: handle_peer_character_select(up); return true;
    case XrrMsgType::JOIN_INFO_PORTIONS:    handle_join_info_portions(up); return true;
    case XrrMsgType::INFO_PORTION_DISABLE:  handle_info_portion_disabled(up); return true;
    case XrrMsgType::CLIENT_READY:          handle_client_ready(up); return true;
    case XrrMsgType::PEER_LIVE:             handle_peer_live(up); return true;
    case XrrMsgType::PEER_LEVEL_REQUEST:    handle_peer_level_request(up); return true;
    case XrrMsgType::TRANSITION_PENDING:    handle_transition_pending(up); return true;
    default: return false;
    }
}

bool xrr_dispatch_join_down(XrrMsgType type, XrrDown& down)
{
    switch (type)
    {
    case XrrMsgType::LOAD_LEVEL:
        // Last own-pstor flush before the transition tears the VM down.
        xrr_peer_pstor_on_level_change(down.peer, down.L);
        handle_load_level(down);
        return true;
    case XrrMsgType::SHOW_START:             handle_show_start(down); return true;
    case XrrMsgType::JOIN_TASK_BULK:         handle_join_task_bulk(down); return true;
    case XrrMsgType::JOIN_MAP_SPOTS:         handle_join_map_spots(down); return true;
    case XrrMsgType::JOIN_SQUAD_REGISTRY:    XrrSquadSync::recv_join_chunk(down.rd); return true;
    case XrrMsgType::WORLD_ROWS:
        xrr::worldrows::peer_handle(down.rd, GetTickCount() - xrr_msg_queue_wait_ms());
        return true;
    case XrrMsgType::JOIN_STASH_SPOTS:       handle_join_stash_spots(down); return true;
    case XrrMsgType::JOIN_DIFFICULTY:        handle_join_difficulty(down); return true;
    case XrrMsgType::JOIN_INTERACTABLES:     handle_join_interactables(down); return true;
    case XrrMsgType::JOIN_INFO_PORTIONS:     handle_join_info_portions(down); return true;
    case XrrMsgType::INFO_PORTION_DISABLE:   handle_info_portion_disabled(down); return true;
    case XrrMsgType::JOIN_ACTOR_PSTOR:       handle_join_actor_pstor(down); return true;
    case XrrMsgType::WORLD_CREATE:           handle_world_create(down); return true;
    case XrrMsgType::JOIN_PRE_COMPLETE:      handle_join_pre_complete(down); return true;
    case XrrMsgType::JOIN_BULK_COMPLETE:     handle_join_bulk_complete(down); return true;
    case XrrMsgType::WORLD_START:            handle_world_start(down); return true;
    case XrrMsgType::JOIN_DESTROYED_OBJECTS: xrr_handle_join_destroyed_objects(down.rd); return true;
    case XrrMsgType::TRANSITION_PENDING:     handle_transition_pending(down); return true;
    case XrrMsgType::JOIN_TORRID_ZONES:      handle_join_torrid_zones(down); return true;
    case XrrMsgType::JOIN_ACHIEVEMENTS:      XrrAchievementSync::handle_join_bulk(down.rd, down.L); return true;
    case XrrMsgType::JOIN_ROUTES:            XrrRouteSync::handle_join_bulk(down.rd, down.L); return true;
    case XrrMsgType::JOIN_ENCYCLOPEDIA:      XrrEncyclopediaSync::handle_join_bulk(down.rd, down.L); return true;
    default: return false;
    }
}
