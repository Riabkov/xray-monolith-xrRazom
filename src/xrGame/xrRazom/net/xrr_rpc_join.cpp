#include "stdafx.h"
#include "pch_script.h"
#include "../core/xrr_lua_call.h"
#include "xrr_net_rpc.h"
#include "xrr_net_manager.h"
#include "xrr_rpc_join.h"
#include "xrr_info_filter.h"          // is_local — the info-portion send-side policy
#include "xrr_host_transition.h"       // TRANSITION_PENDING dedup latch
#include "xrr_world_entry.h"           // the world-entry latches this TU owns
#include "xrr_net_level_change.h"      // LOAD_LEVEL writer + peer level-request handler
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"  // xrr_on_actor_info_portion* definitions
#include "../player/xrr_peer_data.h"    // PeerInventoryItem (character select)
#include "../player/xrr_player_manager.h"  // peers() scan in the difficulty re-push
#include "../sync/xrr_join_sync.h"      // XrrJoinSync::difficulty (the re-push)
#include "../sync/xrr_pstor_serialize.h"
#include "../sync/xrr_peer_pstor.h"
#include "../sync/xrr_item_se_data.h"
#include "../sync/xrr_pda_sync.h"
#include "../sync/xrr_news_i18n.h"
#include "../sync/xrr_destroyable_sync.h"
#include "../core/xrr_id_space.h"    // host_grant_lease
#include "../sync/xrr_possession.h"  // xrr_materialize_avatar_inventory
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
#include "UIGameSP.h"        // infoportion_diag_event: talk-menu-shown check
#include "ui/UITalkWnd.h"    // infoportion_diag_event: talk-menu-shown check
#include "ai_object_location.h"
#include "../../TorridZone.h"
#include "../../../xrEngine/objectanimator.h"

// ── The world-entry machine ───────────────────────────────────────────────────
// Filed here because handle_load_level below is its main writer and reader. The
// object is state only; see xrr_world_entry.h for what deliberately stays on
// XrrNetManager.

static XrrWorldEntry s_world_entry;

XrrWorldEntry& xrr_world_entry()  { return s_world_entry; }
void xrr_world_entry_reset()      { s_world_entry.reset(); }

void XrrWorldEntry::reset()
{
    clear_pending_faction();   // else a later SOLO new game inherits the co-op faction
    m_host_eco_tier = 1;       // else the next session's loadout dialog shows this one's tier
    // An unconsumed join-into-death latch must not outlive the session: the peer
    // can disconnect mid-load, before the kill seam ever sees a live world, and
    // the next actor it owns may be a SOLO one.
    m_join_died     = false;
    m_join_complete = false;
    // A rejoin still QUEUED here never issued its boot, so there's no build for
    // the fake_start latch to report on — drop it, or the next solo new game
    // (which legitimately passes through fake_start) reads as a lost session.
    // A rejoin already consumed leaves the latch armed — the case it exists for.
    if (m_pending_auto_rejoin) m_coop_boot_latch = false;
    m_pending_auto_rejoin     = false;  // else host-quit during a queued rejoin boots an unwanted new game
    m_pending_show_connecting = false;
    m_pending_world_sync      = false;
    m_join_bulk_received      = false;
    m_fresh_rejoin_in_flight  = false;
    m_boot_in_flight          = false;
    // Both halves of the actor-state wait: a later SOLO new game must not stall
    // its first update on a snapshot no host will ever send.
    m_actor_state_pending     = false;
    // Deliberately NOT reset: m_coop_boot_latch beyond the queued-rejoin case above
    // (end_session landing mid-boot is exactly what it reports at the first live frame),
    // m_host_auto_attempted (a mid-game disconnect must not re-host) and m_shroud_on
    // (the manager's shroud_release owns it and runs just before this).
    m_deferred_load_level.clear();
    m_held_actor_state.clear();
}

void XrrWorldEntry::drop_held_actor_state(pcstr reason)
{
    if (m_held_actor_state.empty()) return;
    Msg("[xrRazom] actor-state hold: dropped %u held messages (%s)",
        (u32)m_held_actor_state.size(), reason ? reason : "");
    m_held_actor_state.clear();
}

// ── Join-sync message handlers ────────────────────────────────────────────────

// Reflexive-broadcast guard. While set, the engine-side hook fired during the
// local apply is suppressed, preventing a send straight back to the wire. The
// scope is always entered and left inside one main-tick dispatch, so a plain
// file-static bool suffices — nothing outlives the dispatch to need a reset.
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

// ── Info-portion deltas: the send half ───────────────────────────────────────
// Both senders are file-local. Their two callers are the host re-broadcast in
// handle_info_portion_payload below and the engine-bridge entry points at the
// end of this block; nothing outside this TU sends an info portion.

// True when the PEER applies a condlist section with a host-only spawn effect
// that also self-latches +info (flag set in pick_section, current when
// give_info_portion's sync runs). Lets the peer's restrictor close the host's
// -info gate before its own throttled spawn — limited to these sections only.
static bool xrr_peer_suppress_condlist_info()
{
    lua_State* L = ai().script_engine().lua();
    if (!L) return false;
    lua_getglobal(L, "xrr_suppress_condlist_info_sync");
    const bool v = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    return v;
}

// Permanent, rate-limited tracing of the channel: a give/disable applied while
// the local talk window is open rebuilds the dialog question list and breaks
// in-flight option clicks (esc_skip_angry, xrr_patch_quests.script).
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

// Bounded by construction — per-name 10s window (3 lines, 10 while the talk window is
// open), excess collapsed to one summary line; oscillation warning at >=4 events in 5s.
static void xrr_infoportion_diag_event(pcstr name, bool inbound, bool is_disable)
{
    // Co-op sessions only — the outbound hook also fires in solo play, where
    // nothing reaches the wire and the log lines would be pure noise.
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

// Single info-portion delta. originator = the connection the change came from
// (Invalid = locally originated); host broadcasts to all peers except originator,
// peer sends to host. Suppressed while InfoPortionApplyScope guards the receive
// handler's local apply. Filtered names: net/xrr_info_filter.h, shared with the join bulk.
//
// include_joining: the pair below are the exception to the is_ready fan-out
// filter. A joining peer's own snapshot now goes out at LOAD_LEVEL, so the whole
// level load is a window in which the filter would silently drop every give and
// disable. The ordering worry the filter exists for does not apply: the peer
// holds these in arrival order until its actor exists, and the snapshot is a
// union give — a delta before it is subsumed, one after it is exactly what the
// peer needs, so `… D1, S, D2 …` replayed in order yields the host's state at D2.
static void send_info_portion(XrrNetManager* mgr, pcstr name,
                              HSteamNetConnection originator = k_HSteamNetConnection_Invalid)
{
    if (s_applying_remote_info_portion) return;  // reflexive guard
    if (!name || !*name) return;
    if (xrr::infofilter::is_local(name)) return;  // per-machine state, never sync
    if (!mgr->is_host() && xrr_peer_suppress_condlist_info()) return;  // host re-derives + sets this latch itself
    if (originator == k_HSteamNetConnection_Invalid)  // locally originated (not host relay)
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
    if (xrr::infofilter::is_local(name)) return;  // per-machine state, never sync
    if (!mgr->is_host() && xrr_peer_suppress_condlist_info()) return;  // host re-derives + sets this latch itself
    if (originator == k_HSteamNetConnection_Invalid)  // locally originated (not host relay)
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

// Shared body for the give and disable receive handlers. Resolves db.actor and
// the requested Lua method once, applies the wire payload under the apply scope
// to suppress reflexive sends, then (host only) re-broadcasts each name to
// every peer except the originator. When sender == k_HSteamNetConnection_Invalid
// the packet came from the bulk-join host→peer path and re-broadcast is skipped.
// Returns (applied, count).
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

    // Collect names up front so we can re-broadcast after the apply scope ends.
    // XrrStrView points into the inbound packet buffer; valid for the lifetime
    // of the dispatch frame, which fully contains this function call.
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

    // Diagnostics: single deltas only — the join bulk (count>1) already logs a
    // batch line below and can't be dialog-breaking churn.
    if (count == 1 && !names.empty())
    {
        char diag_buf[256];
        xrr_copy_strview(diag_buf, names[0]);
        xrr_infoportion_diag_event(diag_buf, /*inbound=*/true, is_disable);
    }

    // Host fan-out: re-broadcast each name to peers, attributing the originator
    // so the originating peer is skipped. Peers never re-broadcast (they have
    // only one connection — the host). Skip when sender is invalid: that path
    // is the join-bulk host→peer broadcast; re-broadcasting would loop.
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

// Used for both bulk-at-join (sender=Invalid) and give-delta (sender = originator).
static void handle_join_info_portions(XrrReader& rd, lua_State* L,
                                      HSteamNetConnection sender)
{
    const auto r = handle_info_portion_payload(rd, L, "give_info_portion",
                                               sender, /*is_disable=*/false);
    // Single-portion deltas are routine and noisy; only log when this carries
    // a real batch (bulk-at-join snapshot, mass replays).
    if (r.second > 1)
        Msg("[xrRazom] JoinInfoPortions: applied %u/%u", r.first, r.second);
}

// Disable-delta receive handler (no bulk-disable path today; sender always
// real). Symmetric to handle_join_info_portions otherwise.
static void handle_info_portion_disabled(XrrReader& rd, lua_State* L,
                                         HSteamNetConnection sender)
{
    const auto r = handle_info_portion_payload(rd, L, "disable_info_portion",
                                               sender, /*is_disable=*/true);
    if (r.second > 1)
        Msg("[xrRazom] InfoPortionDisable: applied %u/%u", r.first, r.second);
}

// Reads each pstor entry from the wire and applies it via the merge-aware
// helper: task-id tables merge field-wise (peer's own fields survive),
// everything else lands as save_var(db.actor, key, value).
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

// Calls xrr_menu.INSTANCE:ShowFactionUI() if the main-menu instance exists.
// xrr_net_client.script may not be loaded when SHOW_START arrives (reconnect path),
// so we navigate the OO hierarchy directly rather than calling a named _G function.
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

// Calls xrr_menu.INSTANCE:StartGame() to trigger engine boot.
// For returning peers who skip faction select — fires the same console command
// chain that the faction UI callback normally triggers.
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

// ── Join message handlers ────────────────────────────────────────────────────

static void handle_load_level(lua_State* L, XrrReader& rd)
{
    XrrStrView level_name = rd.r_str();
    u32        lvid       = rd.r_u32();
    u32        gvid       = rd.r_u32();
    float      x          = rd.r_f32();
    float      y          = rd.r_f32();
    float      z          = rd.r_f32();
    XrrStrView faction    = rd.good() ? rd.r_str() : XrrStrView{};
    // XrrLoadKind (xrr_net_rpc.h). SAVE_LOAD means the bundle that follows is
    // the loaded save's COMPLETE inventory, so try_restore drops live items it
    // does not list — the peer arrives carrying the loadout from the session it
    // loaded OUT of and must not union it onto the loaded save's gear.
    // SAVE_LOAD_DETACH is that same save load's first message: no bundle, sent
    // the moment the host begins loading so the peer stops playing a world that
    // is already gone. Both route to the fresh-rejoin path below.
    const u8 load_kind = rd.good() ? rd.r_u8() : u8(XRR_LOAD_TRANSITION);
    const bool is_save_load  = (load_kind == XRR_LOAD_SAVE_LOAD)
                            || (load_kind == XRR_LOAD_SAVE_LOAD_DETACH);
    const bool auth_replace  = is_save_load;
    // Host-authoritative actor health (seeded onto the actor's CSE by
    // xrr_override_actor_level; zero is valid — the host's died mark). Presence
    // must be tested via rd.ok, not the value: r_f32/r_u8 both yield 0 on an
    // exhausted reader and good() stays true past the end, so a truncated
    // packet would read identically to "dead".
    float join_health = rd.r_f32();
    if (!rd.ok || !(join_health >= 0.f)) join_health = 1.f;

    // ID lease. Always present, count 0 when the host minted none — so the
    // bundle-presence test further down stays "are there bytes left". Stashed,
    // not applied: this generator belongs to the world we are about to tear
    // down. xrr_inject_peer_gear reserves the batch into the NEW one at
    // net_start2, before the peer's first update — the old CLIENT_READY grant
    // could not arrive in time.
    {
        const u16 lease_n = rd.good() ? rd.r_u16() : 0;
        xr_vector<u16> lease_ids;
        lease_ids.reserve(lease_n);
        for (u16 i = 0; i < lease_n && rd.good(); ++i)
            lease_ids.push_back(rd.r_u16());
        if (!lease_ids.empty())
            xrr::idspace::peer_stash_lease(lease_ids.data(), (u32)lease_ids.size());
    }

    // Static live set. Always present like the lease (bit_count 0 on a DETACH).
    // Stashed for the world-create sweep — copied out, the RPC buffer is
    // transient. A malformed block is skipped, never a return: the level
    // change itself must still proceed.
    {
        const u32 bit_count = rd.good() ? rd.r_u32() : 0;
        // 64-bit math: bit_count near UINT_MAX would wrap (bit_count+7)/8 to a
        // tiny byte_count and defeat the length guard.
        const u64 byte_count = (static_cast<u64>(bit_count) + 7) / 8;
        if (rd.good() && static_cast<u64>(rd.end - rd.p) >= byte_count)
        {
            xrr_peer_stash_static_live_set(rd.p, bit_count);
            rd.p += byte_count;
        }
        else if (bit_count)
            Msg("![xrRazom][idspace] LOAD_LEVEL static live set: malformed block — skipped");
    }

    Msg("[xrRazom] LOAD_LEVEL | target=%.*s lvid=%u gvid=%u faction=%.*s",
        (int)level_name.len, level_name.ptr, lvid, gvid,
        (int)faction.len, faction.ptr);

    // Persist in C++ — survives Lua VM restart for pre-game (reconnect) path.
    xr_string level_str(level_name.ptr, level_name.len);
    xr_string faction_str(faction.ptr ? faction.ptr : "", faction.len);
    if (auto* mgr = XrrNetManager::get())
    {
        mgr->pending_join().set(level_str.c_str(), lvid, gvid, x, y, z, join_health);
        xrr_world_entry().set_pending_faction(faction_str.c_str());
        mgr->set_host_directed_level_change(true);

        // Drop per-level state. Mirror NPCs + peer-side player dummies spawn
        // flCanSave=FALSE (never serialized), so the cross-level autosave reload
        // resurrects none and they need no deferred release — the engine's
        // net_Stop/Unload destroys the live CObjects for free.
        mgr->reset_level_state();
        // Bytes REMAINING, not rd.good(): good() is `p <= end`, so it is still
        // true once the last byte is consumed — and a DETACH (or any bundle-less
        // transition) ends exactly there. Entering on good() ran the whole block
        // against an exhausted reader and then armed the pending restore with an
        // empty inventory AND auth_replace=true. Inert today only because every
        // consumer bails on the empty inventory before it ever reads the
        // authoritative flag; one change to that order and a DETACH would wipe
        // the peer's loadout. Test the shape instead of relying on the no-op.
        if (rd.p < rd.end)
        {
            u32 money      = rd.r_u32();
            u16 item_count = rd.r_u16();
            xr_vector<PeerInventoryItem> inv;
            inv.reserve(item_count);
            for (u16 i = 0; i < item_count && rd.good(); ++i)
            {
                PeerInventoryItem it;
                it.peer_item_id = rd.r_u32();   // v4: stable key (echoed back unchanged)
                XrrStrView sec = rd.r_str();
                it.section.assign(sec.ptr, sec.len);
                it.count          = rd.r_u16();
                it.condition      = rd.r_f32();
                it.ammo_elapsed   = rd.r_u16();
                it.ammo_type      = rd.r_u8();
                it.gl_grenades    = rd.r_u8();   // underbarrel GL packed byte
                it.addon_state    = rd.r_u8();
                it.slot           = rd.r_u8();
                it.place          = rd.r_u8();
                it.remaining_uses = rd.r_u8();  // v4
                u8 upg_count = rd.good() ? rd.r_u8() : 0;
                for (u8 ui = 0; ui < upg_count && rd.good(); ++ui)
                {
                    XrrStrView sv = rd.r_str();
                    it.upgrades.emplace_back(sv.ptr, sv.len);
                }
                xrr_read_se_blob_field(rd, it.se_data_blob);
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

            Msg("[xrRazom] LOAD_LEVEL carries inventory: %u items, %u money, armor=%s weapon=%s helmet=%s slot=%u kind=%u",
                item_count, money, armor_sec.c_str(), weapon_sec.c_str(), helmet_sec.c_str(), equip_slot, (u32)load_kind);
            Msg("[xrRazom] LOAD_LEVEL quickslots: [%s] [%s] [%s] [%s]",
                pending_qs[0].c_str(), pending_qs[1].c_str(),
                pending_qs[2].c_str(), pending_qs[3].c_str());
            mgr->pending_restore().set(std::move(inv), money, equip_slot, auth_replace);
            // Only apply quickslots if the peer actually has saved bindings. A fresh
            // character (PEER_CHARACTER_SELECT) carries all-empty quickslots; applying
            // them would overwrite the actor.ltx defaults (medkit/bandage/medkit_army/
            // stimpack) that pda.add_quick_slot_items_on_game_start loads on new-game
            // boot — wiping the F1-F4 bindings. Leave the engine defaults in that case.
            const bool any_qs = !pending_qs[0].empty() || !pending_qs[1].empty()
                             || !pending_qs[2].empty() || !pending_qs[3].empty();
            if (any_qs)
                mgr->pending_restore().set_quickslots(pending_qs);
        }
    }
    XrrPdaSync::invalidate_stale_stash_anchors();
    // Squad registry: drop local anchors/beacons/spots (they die with the old
    // level's a-life + map manager) but KEEP the registry entries — the host
    // resyncs it delta-only via the emit_join_bulk catch-up path on re-ready.
    XrrSquadSync::invalidate_local_anchors();

    // Snapshot before Lua call — OnLoadLevel calls SetGameLoaded(false) which
    // clears the flag, so we can't rely on is_game_loaded() afterwards.
    const bool was_in_game = XrrNetManager::get() && XrrNetManager::get()->is_game_loaded();
    const bool same_level  = was_in_game && g_pGameLevel
                             && level_str == Level().name().c_str();

    // A save-load rejoin takes the fresh path even when the target level
    // differs: the cross-level branch is the engine's ChangeLevel, so the peer
    // keeps its ENTIRE previous world (bootstrap statics plus every id it ever
    // minted/adopted), and the host's gear-id bound (host_mint_possession_id,
    // fresh-world-only) can then collide with any of it. A fresh rebuild
    // restores that bound by construction (occupancy = all.spawn on both
    // machines) and matches auth_replace's own meaning — the bundle IS the
    // save's complete inventory, so nothing from the discarded world should
    // survive. Only xrr_level_on_host_save_load sends the save-load kinds, so an
    // ordinary cross-level transition still takes the cheap ChangeLevel path.
    const bool fresh_rejoin = was_in_game && (same_level || is_save_load);

    // Clear the ChangeLevel ack — OnLoadLevel's cross-level branch sets it back
    // right after issuing ChangeLevel. Read below to decide whether the
    // transition gates stay armed (a swallowed Lua throw must not strand them).
    lua_pushnil(L);
    lua_setglobal(L, "XrrChangeLevelIssued");

    lua_pushlstring(L, level_name.ptr, level_name.len);
    lua_pushnumber(L, static_cast<lua_Number>(lvid));
    lua_pushnumber(L, static_cast<lua_Number>(gvid));
    lua_pushnumber(L, x);
    lua_pushnumber(L, y);
    lua_pushnumber(L, z);
    if (faction.ptr && faction.len > 0)
        lua_pushlstring(L, faction.ptr, faction.len);
    else
        lua_pushliteral(L, "");
    // Lua picks the same branch we do below — it cannot re-derive fresh_rejoin
    // because auth_replace never reached it.
    lua_pushboolean(L, fresh_rejoin ? 1 : 0);
    xrr_lua_call_safe(L, "OnLoadLevel", 8);

    if (auto* mgr = XrrNetManager::get())
    {
        // A snapshot group follows every LOAD_LEVEL, so the binder's first update
        // in the world this one builds waits for its SNAPSHOT_END. Armed on every
        // kind including the DETACH: that one's group is owed and arrives with the
        // host's answer to the peer's CLIENT_READY, i.e. after its actor already
        // spawned — the one path where the wait actually has to wait.
        xrr_world_entry().arm_actor_state_pending();

        if (fresh_rejoin)
        {
            // Fresh rejoin (same-level reload, or ANY save load): Lua deferred a
            // disconnect (no ChangeLevel, no autosave — the peer's autosave
            // captures stale xrRazom state that crashes on reload). After
            // engine restart, main_menu:Update sees
            // ConsumePendingAutoRejoin() and calls StartGame → fresh new game →
            // xrr_override_actor_level moves actor using pending_join data.
            mgr->set_game_loaded(false);          // reset baselines
            mgr->pending_join().set(level_str.c_str(), lvid, gvid, x, y, z,
                                    join_health);  // re-set
            mgr->set_host_directed_level_change(true);
            xrr_world_entry().set_pending_auto_rejoin(true);
            // The world rebuild starts as soon as the menu consumes the
            // auto-rejoin; from here to world-ready, further LOAD_LEVELs are
            // held rather than half-applied into the build.
            xrr_world_entry().arm_boot_in_flight();
            xrr_world_entry().arm_coop_boot_latch();
            // A DETACH is followed by the bundle on a second LOAD_LEVEL that
            // lands while we are already booting; without this it would re-enter
            // the pre-game boot branch below (consume_pending_auto_rejoin has
            // cleared its guard by then) and start a second load. Only the
            // DETACH arms it — a lone SAVE_LOAD (no detach preceding it) still
            // has to be able to boot us from the menu.
            if (load_kind == XRR_LOAD_SAVE_LOAD_DETACH)
            {
                xrr_world_entry().set_fresh_rejoin_in_flight(true);
                // Anything held describes the timeline the host is discarding —
                // a give from a world that no longer exists is not a fact in the
                // loaded one, and a union snapshot could not undo it. Same
                // reasoning as xrr_released_statics_clear on a save load. Gives
                // the host emits AFTER the detach describe the loading timeline
                // and are correctly held.
                xrr_world_entry().drop_held_actor_state("save-load detach");
            }

            // Load-screen hold, same as the cross-level transition branch below:
            // without it, a save load walks the peer into the new world ahead of
            // the host and it watches the world populate (fresh_rejoin is true
            // for any save load, so it takes this branch too). Armed on BOTH
            // LOAD_LEVELs, not just the DETACH, because reset_level_state()
            // above clears the flag every pass — arming only on the DETACH would
            // have the bundle disarm it again; the bundle still lands before the
            // actor's first update, so this stays in time.
            xrr_world_entry().set_pending_world_sync(true);
            Msg("[xrRazom] LOAD_LEVEL | %s — disconnect + fresh rejoin, "
                "load-screen hold armed  game_loaded=%d",
                same_level ? "same-level reload" : "save load (cross-level)",
                (int)mgr->is_game_loaded());
        }
        else if (!was_in_game && !mgr->is_game_loaded())
        {
            // Pre-game only: Lua couldn't call ChangeLevel (no level.present()).
            // Boot the engine from main menu via StartGame.
            // In-game cross-level: ChangeLevel → MakeReconnect handles it.
            //
            // BUT: if a same-level-reload auto-rejoin is already queued, main_menu:
            // Update boots it via ConsumePendingAutoRejoin in this same menu tick
            // (it runs right after gm:Update() drains us). Issuing StartGame here
            // too would queue a second "start server" → a second eStart while the
            // first level boot is in flight → R_ASSERT(0 == g_pGameLevel). Leave
            // the boot to the pending auto-rejoin; the pending_join().set above
            // already refreshed the target with this LOAD_LEVEL's data.
            //
            // Load-screen hold. Every path out of this branch ends with the peer
            // entering the HOST's world, which is exactly what the hold is for,
            // and they all release on the same JOIN_BULK_COMPLETE. It matters
            // most for a save load's SECOND LOAD_LEVEL (the bundle): by then the
            // peer has already cleared game_loaded, so `was_in_game` is false and
            // it lands HERE rather than in the fresh_rejoin branch that armed the
            // hold on the DETACH — and reset_level_state() above has just cleared
            // that arm.
            xrr_world_entry().set_pending_world_sync(true);
            if (xrr_world_entry().fresh_rejoin_in_flight())
            {
                // Roll back the header's host_directed_level_change arm — this
                // path is the one LOAD_LEVEL that never leads to a boot or a
                // ChangeLevel, so nothing ever consumes it. Left set, it would
                // survive into the live world and the peer's next scripted
                // travel would transition LOCALLY instead of forwarding
                // PEER_LEVEL_REQUEST. Same rollback the OnLoadLevel-failure
                // branch below has always done, for the same reason.
                mgr->set_host_directed_level_change(false);
                Msg("[xrRazom] LOAD_LEVEL | gear bundle for a detached rejoin — "
                    "restore armed, no second boot");

                // Wave 5: apply the lease HERE, not at set_game_loaded.
                //
                // The stash normally waits for world-create because on the boot
                // and ChangeLevel paths the generator still belongs to the world
                // being torn down. This branch is the one LOAD_LEVEL that does
                // neither — the peer's world is already built and live (its
                // bootstrap frontier was captured seconds ago), so the generator
                // under us is the one the lease belongs to.
                //
                // Waiting cost the whole Phase A drain: JoinInfoPortions, the
                // task drain and JOIN_PRE_COMPLETE all run at game_loaded=0, and
                // the task drain SPAWNS — shadow anchors and squad beacons. Those
                // mints ran pool-less and walked the peer's own generator straight
                // through the frontier into the host's leased band, which is what
                // put an xrr_squad_beacon on a host item id and cost an adopt
                // fallback. Measured: 10 bootstrap mints at/above the frontier on
                // this path, 0 on the join and transition paths.
                xrr::idspace::peer_apply_stashed_lease();

                // World seed likewise: no world-create follows on this path, so
                // the stash would never apply. The world is live and scripts
                // have already run their (refused) creates, so script-derived
                // state (treasure_manager caches) stays short until the next
                // world build — but the fixtures themselves land now, keeping
                // every id-keyed sync coherent.
                xrr::worldseed::peer_apply_stashed_seed();

                // The static live set is the one stash NOT applied here: the
                // world is live, so a sweep now would release ONLINE ghosts —
                // the doomed-CObject window the world-create sweep exists to
                // avoid. Drop it; the Phase-B catch-up sweeps this path.
                xrr_peer_drop_static_live_set();
            }
            else if (!xrr_world_entry().auto_rejoin_pending())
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
            // In-game cross-level transition: OnLoadLevel(Lua) issued ChangeLevel —
            // confirmed via the XrrChangeLevelIssued ack (set right after the
            // ChangeLevel call, nil'd by us before the pcall). Only then arm the
            // load-screen hold so the new level's "Press Any Key" screen waits
            // until the host's full bulk + mirror spawns land. reset_level_state
            // above already cleared join_bulk_received, so the gate starts closed.
            lua_getglobal(L, "XrrChangeLevelIssued");
            const bool change_level_issued = lua_toboolean(L, -1) != 0;
            lua_pop(L, 1);
            if (change_level_issued)
            {
                xrr_world_entry().set_pending_world_sync(true);
                // No coop-boot latch here: a ChangeLevel from a live world
                // places the actor itself and can never end at fake_start.
                xrr_world_entry().arm_boot_in_flight();
                Msg("[xrRazom] LOAD_LEVEL | cross-level transition — load-screen hold armed");
            }
            else
            {
                // OnLoadLevel threw (or never ran) before reaching ChangeLevel.
                // Roll back the pre-armed gates — leaving them set strands the
                // peer: next genuine level-changer transitions it ALONE,
                // CLIENT_READY is suppressed, PLAYER_STATE frozen.
                mgr->set_host_directed_level_change(false);
                mgr->pending_join().clear();
                // No world build follows — nothing would ever consume the
                // static-live-set stash, and a stale one deletes world objects.
                xrr_peer_drop_static_live_set();
                Msg("! [xrRazom] LOAD_LEVEL | OnLoadLevel did NOT issue ChangeLevel — "
                    "transition gates rolled back (peer stays on %s)",
                    g_pGameLevel ? Level().name().c_str() : "<no level>");
            }
        }
    }
}

// Writes a boolean config value to axr_main.config:character_creation:<key>.
// Assumes axr_main.config is at stack index cfg_idx.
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

// Writes host game-mode flags to axr_main.config so that
// ui_mm_faction_select takes the correct branches (story vs freeplay,
// warfare on/off) when the engine boots the peer's new_game.
// Bit 0 = story_mode, bit 1 = warfare.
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
        // Full health: SHOW_START is a brand-new character, with no PeerDb record
        // to carry one. (LOAD_LEVEL passes the host's stored value instead.)
        mgr->pending_join().set(level_str.c_str(), lvid, gvid, x, y, z, 1.f);
        // Must land before try_show_faction_ui below: the peer loadout dialog reads
        // it (XrrNet():HostEcoTier()) while constructing.
        xrr_world_entry().set_host_eco_tier(eco_tier);
    }

    write_game_mode_config(L, game_flags);
    try_show_faction_ui(L);
}

void xrr_join_send_character_select(XrrNetManager* mgr, pcstr faction, u32 money,
                                    const xr_vector<PeerInventoryItem>& items)
{
    XrrWriter w;
    w.w_u64(mgr->get_my_snetid());       // host resolves this peer's nickname → PeerDb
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

// Host-side: the joining peer submitted its faction/loadout from the new-game menu.
// Build the authoritative PeerPlayerData (faction + money + inventory) from the
// selection, mark the peer as having a character, and reply with LOAD_LEVEL at the
// host's current position so the peer boots straight into the session and restores
// the inventory — the same path reconnect uses. No SHOW_START/StartGame round-trip,
// no vanilla on_game_load new-game character setup on the peer.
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

    u32 synth_id = 1;   // try_restore matches by section, so the key is arbitrary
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
        it.place     = 3;      // eItemPlaceRuck — first cut equips nothing automatically

        // Firearms come loaded: spawn with a full magazine of their default ammo
        // (ammo_type 0 = first ammo_class entry). try_restore writes ammo_elapsed →
        // CSE_ALifeItemWeapon::a_elapsed. Non-firearms have no ammo_mag_size (or 0),
        // so they're left empty. Matches the player expectation of a ready loadout.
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

    // Explicit kind: first-ever character select, so the peer's actor does not
    // exist yet and this synthetic starting bundle is additive by nature.
    // health left at its default — a brand-new character starts at full.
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
        u32        target_id   = rd.r_u32();  // host's current_target; 0 = no target
        XrrStrView shadow_sec  = rd.r_str();   // section for shadow spawn; "" = none
        float      shadow_x    = rd.r_f32();
        float      shadow_y    = rd.r_f32();
        float      shadow_z    = rd.r_f32();
        u32        shadow_lvid = rd.r_u32();
        u16        shadow_gvid = rd.r_u16();
        XrrStrView title       = rd.r_str();   // host's resolved text; "" = host had none
        XrrStrView descr       = rd.r_str();
        lua_pushlstring(L, task_id.ptr, task_id.len);
        lua_pushnumber(L, giver_id);
        lua_pushnumber(L, stage);
        lua_pushnumber(L, target_id);
        lua_pushlstring(L, shadow_sec.ptr, shadow_sec.len);
        lua_pushnumber(L, shadow_x);
        lua_pushnumber(L, shadow_y);
        lua_pushnumber(L, shadow_z);
        lua_pushnumber(L, shadow_lvid);
        lua_pushnumber(L, shadow_gvid);
        lua_pushlstring(L, title.ptr, title.len);
        lua_pushlstring(L, descr.ptr, descr.len);
        xrr_lua_call_safe(L, "OnJoinTask", 12);
    }
}

static void handle_join_map_spots(lua_State* L, XrrReader& rd)
{
    u16 count = rd.r_u16();
    Msg("[xrRazom][PDA] JOIN_MAP_SPOTS recv: count=%u", count);
    // The bulk mixes role markers (mirror-translated) and sterrain spots
    // (direct-id) — receiver dispatches per entry. Both families now land
    // in C++ XrrPdaSync; the Lua OnJoinMapSpot forwarder is dead.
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
        XrrStrView section = rd.r_str();
        float      x       = rd.r_f32();
        float      y       = rd.r_f32();
        float      z       = rd.r_f32();
        u32        lvid    = rd.r_u32();
        u16        gvid    = rd.r_u16();
        xr_vector<XrrNewsPart> hint_parts;
        if (!XrrNewsI18n::read_parts(rd, hint_parts)) break;
        const xr_string hint = XrrNewsI18n::rebuild(hint_parts);  // this locale
        xrr_copy_strview(spot_buf, spot);
        xrr_copy_strview(sec_buf,  section);
        XrrPdaSync::recv_join_stash_spot(host_id, spot_buf, sec_buf, x, y, z, lvid, gvid, hint.c_str());
    }
}

// Difficulty is a session rule: peer options are blocked by xrr_patch_difficulty,
// so host values are the only source. Re-sends the JOIN_DIFFICULTY blob to every
// ready peer; applied through the same OnJoinDifficulty handler below.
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
    // Peer's virgin frontier block, used by the ID lease below.
    u16        frontier   = rd.good() ? rd.r_u16() : 0;

    auto* mgr = XrrNetManager::get();
    if (!mgr) return;

    // Idempotent per peer: duplicate CLIENT_READY is silently dropped.
    // Pre-checked here (not via sync_join_all's return) because the lease
    // grant must go out FIRST — see below — yet must never re-fire for a
    // duplicate (the peer's old reservations would survive and mass-drop
    // the re-granted ids).
    if (mgr->get_player_manager()->is_ready(snetid))
        return;

    // The reported vertices belong to whatever world the peer actually finished
    // building. Taken at face value they place the avatar at another level's
    // coordinates (design doc §1.2, "avatar far away") and mark a peer ready for
    // a world it is not in. Send it back to ours instead.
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
                // The redirect's LOAD_LEVEL mints this peer's lease, and the
                // mint is bounded by the recorded frontier — without this it
                // would fall back to the host's static watermark and hand out
                // ids the peer's own generator already owns. The frontier this
                // CLIENT_READY carries is valid regardless of which level it
                // came from.
                xrr_note_peer_frontier(snetid, frontier);
                // No bundle, no seed: this is a cross-level ChangeLevel for the
                // peer, so the engine carries its own inventory across and its
                // world-seed entries survive in its transition autosave — the
                // same arm on_host_level_change takes for a cross-level peer.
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

    // Grant the lease BEFORE the join drain so it rides the reliable FIFO
    // ahead of every Phase A/B emit — the peer's drain mints then draw the
    // pool instead of generator-fresh ids. Granting after the drain left every
    // drain mint pool-less: those pre-grant mints (NPC-inventory faction
    // patches etc.) deterministically squatted the id region the host also
    // mints from — the entire "deterministic adopt-fallback" class, plus the
    // refill-grant drops.
    // The peer's own frontier, for THIS session only. The gear mint reads it
    // back at the next LOAD_LEVEL, which runs before that join's lease exists.
    // Recorded before the grant so a reconnect within one session is bounded
    // correctly.
    xrr_note_peer_frontier(snetid, frontier);

    // Before the grant mints anything, take back the ids this peer's gear
    // already occupies on ITS side. On a cross-level transition nothing was
    // minted this join, yet the peer still holds its items at the recorded ids
    // — and the host's generator, rebuilt by its own level load, considers them
    // free. Granting them would hand the peer ids it cannot use (dropped
    // peer-side) and cost the avatar its identity when the inventory
    // materialises. No-op on a fresh join (already reserved).
    xrr_reserve_recorded_gear_ids(snetid);

    // The lease normally rode out on this peer's LOAD_LEVEL, early enough to
    // exist before its world does. Re-granting here would host_free_lease the
    // very ids it is already holding, so only grant when there is no lease
    // for this entry — the peer got here without a LOAD_LEVEL, or the mint
    // found no capacity.
    if (xrr::idspace::host_has_lease(snetid))
        Msg("[xrRazom][idspace] lease: peer %llu already holds its LOAD_LEVEL lease — "
            "CLIENT_READY grant skipped", snetid);
    else
        xrr::idspace::host_grant_lease(snetid, frontier, 2048);

    // Pay an owed actor snapshot — the save-load bundle marked it because the
    // alife-load seam it was flushed from has no host actor to read pstor from.
    // We are game-live here (the level check above already read Actor()), and
    // sending BEFORE sync_join_all puts SNAPSHOT_END ahead of JOIN_PRE_COMPLETE
    // and JOIN_BULK_COMPLETE on the wire — which is what lets the peer treat a
    // bulk-complete with the wait still armed as a host-side bug.
    if (mgr->get_player_manager()->take_snapshot_owed(snetid))
    {
        for (const auto& p : mgr->get_player_manager()->peers())
            if (p.netid == snetid)
            {
                Msg("[xrRazom] HOST: paying owed actor snapshot to peer %llu before Phase A", snetid);
                xrr_send_actor_snapshot(p.conn, snetid, L);
                break;
            }
    }

    // Only proceed to Lua (proxy spawn, tips) when this is the first
    // CLIENT_READY for the peer on this level — prevents double-spawn after
    // transitions (Lua player_ready survives ChangeLevel but C++
    // m_ready_peers is cleared in on_host_level_change).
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

    // For returning peers, on_local_actor_net_spawned fires before
    // on_game_load sets the community, so CLIENT_READY carries the default
    // faction instead of the player's actual one.  Preserve PeerDb value.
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

    xrr_lua_push_u64_str(L, snetid);   // steam64 → string (precision)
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

    // Inventory restore moved to LOAD_LEVEL payload — no separate message needed.

    // §4.4: the avatar exists now (OnClientReady → SpawnPeerProxy above), so
    // give it its REAL inventory — one host entity per PeerDb entry, at the
    // ids the peer restored with. Two provenances, both handled inside: ids
    // minted for this join's LOAD_LEVEL bundle (fresh join / rejoin), and ids
    // carried over untouched from the previous level (cross-level transition —
    // the peer kept its items, so nothing is re-minted and identity holds
    // across the crossing). Corpse loot, MUTATE refresh and death settlement
    // all address this inventory from here on.
    // Queued, not immediate: xrr_proxy_spawn's switch_online only QUEUES the
    // avatar's client object on the game-event queue ("later this frame"), so
    // net_Find is still null right here. The per-tick drain waits for it.
    if (pd)
    {
        const u32 avatar_id = mgr->dummies().host_id(snetid);
        if (avatar_id != 0)
            xrr_queue_avatar_materialize(snetid, static_cast<u16>(avatar_id));
        else
            Msg("![xrRazom][possess] CLIENT_READY: no avatar registered for peer %llu — "
                "gear stays PeerDb-only this session", snetid);
    }

    // Bulk-complete sentinel: ordered AFTER Phase B (sync_join_all, above) AND the
    // mirror-spawn snapshot (EmitJoinSyncTo, fired inside OnClientReady). The peer
    // uses it to release the level-transition load-screen hold once its mirror
    // queue drains. Reaches here only when sync_join_all returned true (first
    // CLIENT_READY for this peer on this level) — the early-return above skips
    // duplicates.
    mgr->send_rpc_to(snetid, XrrMsgType::JOIN_BULK_COMPLETE, xr_vector<u8>{});
    Msg("[xrRazom] HOST: sent JOIN_BULK_COMPLETE to peer %llu", snetid);
}

// Empty payload. Sentinel that ends Phase A of the join sync — peer's
// first-update gate opens once this fires.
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

// Empty payload. Sent by the host after the FULL join bulk (Phase B +
// EmitJoinSyncTo's mirror-spawn snapshot). Combined with a drained mirror-spawn
// queue this is the peer's "world ready" signal that releases the level-transition
// load-screen hold (see XrrNetManager::world_sync_ready / xrr_should_hold_load).
static void handle_join_bulk_complete(lua_State* /*L*/, XrrReader& /*rd*/)
{
    auto* mgr = XrrNetManager::get();
    Msg("[xrRazom] JOIN_BULK_COMPLETE received  pending_world_sync=%d  has_pending_spawns=%d",
        mgr ? (int)xrr_world_entry().pending_world_sync() : -1,
        mgr ? (int)mgr->mirrors().has_pending_spawns() : -1);
    if (!mgr) return;
    xrr_world_entry().mark_join_bulk_received();

    // SNAPSHOT_END precedes JOIN_BULK_COMPLETE on the wire for every peer on
    // every path (the group rides behind LOAD_LEVEL, or is paid before Phase A),
    // so arriving here with the wait still armed means the host sent no group at
    // all — e.g. it skipped the save-load bundle on a PeerDb miss and then
    // answered CLIENT_READY. Release rather than hang: the peer enters
    // snapshot-less, as it does today on that path.
    if (xrr_world_entry().actor_state_pending())
    {
        xrr_world_entry().clear_actor_state_pending();
        Msg("![xrRazom] actor-state wait released by JOIN_BULK_COMPLETE — host sent no SNAPSHOT_END");
    }
}

// ── Torrid zone (walking anomaly) animation seek ────────────────────────────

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

// ── TRANSITION_PENDING ───────────────────────────────────────────────────────
// Accept-time "a level transition is coming" notice and its retraction, told apart
// by the sub-action byte. Host fans out except the originator; peer sends up to the
// host, which relays + fades itself. Receive half: inline in the dispatcher below.

void xrr_join_notify_transition_pending(XrrNetManager* mgr, HSteamNetConnection originator)
{
    XrrWriter w;
    w.w_u8(XRR_TRANSITION_NOTICE_PENDING);
    mgr->route_any_to_any(XrrMsgType::TRANSITION_PENDING, w.buf, originator);
    // Latch so on_host_level_change's seam C skips re-notifying for a transition
    // whose accept-time seam (A: Lua wrap / B: PEER_LEVEL_REQUEST) already fired.
    xrr_host_transition().mark_notice_sent();
}

// No latch to touch: the abort that follows this clears it, and a retraction
// announces nothing for the next transition to dedup against.
void xrr_join_notify_transition_cancel(XrrNetManager* mgr)
{
    XrrWriter w;
    w.w_u8(XRR_TRANSITION_NOTICE_CANCEL);
    mgr->route_any_to_any(XrrMsgType::TRANSITION_PENDING, w.buf, k_HSteamNetConnection_Invalid);
}

// ── Join message dispatcher ──────────────────────────────────────────────────

bool xrr_dispatch_join_msg(lua_State* L, XrrMsgType type, XrrReader& rd, HSteamNetConnection sender)
{
    switch (type)
    {
    case XrrMsgType::LOAD_LEVEL:
        // Peer: last own-pstor delta + disarm before the transition tears the
        // VM down (§5.3 forced flush; re-armed by the rejoin's RESTORE).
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

    case XrrMsgType::CLIENT_READY:
        handle_client_ready(L, rd);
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
            Fvector pos, angles;
            pos.x    = rd.r_f32(); pos.y    = rd.r_f32(); pos.z    = rd.r_f32();
            angles.x = rd.r_f32(); angles.y = rd.r_f32(); angles.z = rd.r_f32();
            if (!rd.good()) return true;
            if (auto* mgr = XrrNetManager::get())
            {
                if (xrr_level_handle_peer_request(mgr, gvid, lvid, pos, angles, sender))
                {
                    // Seam B: fade + input-lock the OTHER players until LOAD_LEVEL
                    // lands — the other peers plus the host itself. Fires for
                    // EVERY accepted peer request: for Lua-seamed accepts
                    // (ChangeLevel wrap / ui_sr_teleport OnMsgOk) this duplicates
                    // the accept-time notice ~3s later — harmless, receivers
                    // early-out on transition_fade_on — and it is the ONLY seam
                    // for a peer's silent/engine changers (no Lua runs there).
                    // EXCLUDE the requester: it gets its LOAD_LEVEL back within a
                    // few ms and reloads immediately, so a notice sent to it lands
                    // AFTER it has already arrived in the new level -> a spurious
                    // stuck fade that only the 15s timeout clears.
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
                // A cancel only ever travels host → peer, so it is never relayed
                // and never reaches the seam-C dedup latch.
                if (notice == XRR_TRANSITION_NOTICE_CANCEL)
                {
                    xrr_lua_call_safe(L, "OnTransitionCancel", 0);
                    return true;
                }
                // Peer-accepted transition notice: fan out to the other peers
                // (the originator keeps its native accept treatment), then
                // fade + input-lock this machine too.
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
        return false;  // not a join message
    }
}
