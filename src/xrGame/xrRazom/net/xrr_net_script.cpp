#include "stdafx.h"
#include "pch_script.h"
#include "xrr_net_manager.h"
#include "xrr_info_filter.h"        // BlockInfoPortion (mod extension hook)
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"   // xrr_str_to_u64
#include "../core/xrr_engine_bridge.h"  // xrr_set_peer_dialog_active
#include "../player/xrr_player_manager.h"
#include "../player/xrr_player_sync.h"
#include "../player/xrr_peer_avatar.h"
#include "../player/xrr_peer_proxy.h"     // proxy spawn / release, join sync, host avatar id
#include "Level.h"
#include "Actor.h"
#include "InventoryOwner.h"
#include "../sync/xrr_teleport_sync.h"
#include "../sync/xrr_container_sync.h"
#include "../sync/xrr_possession.h"       // xrr_intent_inflight (Cond_Move veto)
#include "../sync/xrr_mcm_sync.h"        // host-authored MCM overlay (Set*/Overlay* bindings)
#include "../sync/xrr_pda_sync.h"
#include "../sync/xrr_npc_lock.h"
#include "../sync/xrr_mutant_loot_sync.h"  // MUTANT_LOOT senders
#include "xrr_rpc_player_sync.h"          // PEER_ANIM / MONEY_TRANSFER senders
#include "xrr_rpc_join.h"                 // character select / transition notice / difficulty
#include "xrr_net_level_change.h"         // LOAD_LEVEL / SHOW_START writers
#include "xrr_world_entry.h"              // world-entry latches the menu polls
#include "xrr_rpc_pda.h"                  // task / quest / stat / ranking / pda senders
#include "xrr_rpc_world.h"                // interact / door / radio / emission / time / weather senders
#include "../sync/xrr_entity_release.h"  // xrr_release_entity (online-safe teardown)
#include "../sync/xrr_send_to_peer.h"     // xrr_spawn_section_into_actor (arena loadout)
#include "../sync/xrr_chat.h"             // co-op text chat send / input-open flag
#include "../sync/xrr_rename_sync.h"      // mid-session rename request (PLAYER_NAME_CHANGE)
#include "../sync/xrr_achievement_sync.h"  // ACHIEVEMENT_EARNED send
#include "../sync/xrr_route_sync.h"        // ROUTE_OPENED send
#include "../sync/xrr_encyclopedia_sync.h" // ENCYCLOPEDIA_UNLOCKED send
#include "../sync/xrr_disguise_sync.h"    // disguise report / input / suspicion binds
#include "../sync/xrr_alife_send.h"       // JOIN_ARTIFACT_PATHS re-push
#include "xrr_item_intent_send.h"         // ITEM_INTENT give / gift-section binds
#include "../sync/xrr_peer_report.h"      // peer vars, stats / condition setters
#include "../sync/xrr_world_items.h"      // xrr_mark_planted_explosive (mine sync)
#include "../sync/xrr_world_seed.h"       // xrr_mark_se_object_dirty (se_save_var wrap)
#include "../sync/xrr_world_mdata.h"      // xrr_world_mdata_touch (host m_data mirror)
#include "../sync/xrr_squad_sync.h"       // squad-registry task anchor
#include "../sync/xrr_news_i18n.h"        // Pack/UnpackI18nText (locale-portable text blobs)
#include "../sync/xrr_wounded.h"          // wounded flags + rescue kUSE intercept
#include "ai_space.h"
#include "level_graph.h"
#include "game_level_cross_table.h"
#include "alife_simulator.h"         // PinShadow: se lookup for shadow anchors
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife.h"
#include <iterator>  // std::advance for unordered_set iteration in send-to enum

void xrr_set_news_sound(LPCSTR sound);

using namespace luabind;

// ─── Shorthand ────────────────────────────────────────────────────────
static XrrNetManager* M() { return XrrNetManager::instance(); }

// ─── XrrNet() — session / connection singleton ────────────────────────
static XrrNetManager* lua_XrrNet() { return M(); }

static bool   lua_IsListening(XrrNetManager* m)  { return m->is_listening(); }
static bool   lua_IsConnected(XrrNetManager* m)   { return m->is_connected_to_host(); }
static bool   lua_WillHost(XrrNetManager* m)      { return m->will_host(); }

// Locale-portable text blobs for Lua-owned channels: host packs a composed
// string into hex, marker-prefixed xrr_news_i18n parts while the translation
// journal is fresh; peer unpacks at display time. Unmarked input passes through.
static const char* XRR_I18N_PFX = "XRRI18N1:";

static const char* lua_net_pack_i18n_text(XrrNetManager*, pcstr text)
{
    static xr_string out;
    xr_vector<XrrNewsPart> parts;
    XrrNewsI18n::decompile(text ? text : "", parts);
    XrrWriter w;
    XrrNewsI18n::write_parts(w, parts);
    out = XRR_I18N_PFX;
    char hx[3];
    for (const u8 b : w.buf)
    {
        std::snprintf(hx, sizeof(hx), "%02x", b);
        out += hx;
    }
    return out.c_str();
}

static int xrr_hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static const char* lua_net_unpack_i18n_text(XrrNetManager*, pcstr blob)
{
    static xr_string out;
    out = blob ? blob : "";
    const size_t pfx = std::strlen(XRR_I18N_PFX);
    if (out.size() < pfx || 0 != std::strncmp(out.c_str(), XRR_I18N_PFX, pfx))
        return out.c_str();  // not a packed blob — passthrough

    xr_vector<u8> bytes;
    bytes.reserve((out.size() - pfx) / 2);
    for (size_t i = pfx; i + 1 < out.size(); i += 2)
    {
        const int hi = xrr_hex_nibble(out[i]);
        const int lo = xrr_hex_nibble(out[i + 1]);
        if (hi < 0 || lo < 0) return out.c_str();  // corrupt — passthrough
        bytes.push_back(static_cast<u8>((hi << 4) | lo));
    }
    XrrReader rd(bytes.data(), bytes.size());
    xr_vector<XrrNewsPart> parts;
    if (!XrrNewsI18n::read_parts(rd, parts))
        return out.c_str();
    out = XrrNewsI18n::rebuild(parts);
    return out.c_str();
}

// Every u64 surfaced to Lua goes as a decimal string — lua_Number is a double
// and truncates 64-bit IDs at 53 bits. The static buf is safe: luabind copies
// const char* into a Lua string before returning.
static const char* lua_GetMySNETID(XrrNetManager* m)
{
    static char buf[32];
    snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(m->get_my_snetid()));
    return buf;
}

// ─── Facade tags ──────────────────────────────────────────────────────
// Stateless — luabind just needs a distinct C++ type per Lua class.
struct XrrPlayersFacade {};
struct XrrMirrorsFacade {};
struct XrrAlifeFacade   {};
struct XrrWorldFacade   {};
struct XrrMcmFacade     {};
struct XrrPdaFacade     {};

static XrrPlayersFacade s_players;
static XrrMirrorsFacade s_mirrors;
static XrrAlifeFacade   s_alife;
static XrrWorldFacade   s_world;
static XrrMcmFacade     s_mcm;
static XrrPdaFacade     s_pda;

static XrrPlayersFacade* lua_XrrPlayers() { return &s_players; }
static XrrMirrorsFacade* lua_XrrMirrors() { return &s_mirrors; }
static XrrAlifeFacade*   lua_XrrAlife()   { return &s_alife; }
static XrrWorldFacade*   lua_XrrWorld()   { return &s_world; }
static XrrMcmFacade*     lua_XrrMcm()     { return &s_mcm; }
static XrrPdaFacade*     lua_XrrPda()     { return &s_pda; }

// ─── XrrMcm wrappers ──────────────────────────────────────────────────
// Host-authored MCM configuration: Authority* author the map, Flush ships
// everything touched since the last call, Overlay* is the peer's read half. The
// state is XrrMcmSync's own namespace, never the manager's — see xrr_mcm_sync.h.
static void   lua_mcm_authority_set_bool  (XrrMcmFacade*, pcstr path, bool v)
                                                  { XrrMcmSync::set_bool(path, v); }
static void   lua_mcm_authority_set_number(XrrMcmFacade*, pcstr path, double v)
                                                  { XrrMcmSync::set_number(path, v); }
static void   lua_mcm_authority_set_string(XrrMcmFacade*, pcstr path, pcstr v)
                                                  { XrrMcmSync::set_string(path, v); }
static void   lua_mcm_authority_remove    (XrrMcmFacade*, pcstr path)
                                                  { XrrMcmSync::remove(path); }
static void   lua_mcm_authority_flush     (XrrMcmFacade*)
                                                  { XrrMcmSync::flush(); }
static int    lua_mcm_overlay_tag         (XrrMcmFacade*, pcstr path)
                                                  { return XrrMcmSync::overlay_tag(path); }
static bool   lua_mcm_overlay_bool        (XrrMcmFacade*, pcstr path)
                                                  { return XrrMcmSync::overlay_bool(path); }
static double lua_mcm_overlay_number      (XrrMcmFacade*, pcstr path)
                                                  { return XrrMcmSync::overlay_number(path); }
static pcstr  lua_mcm_overlay_string      (XrrMcmFacade*, pcstr path)
                                                  { return XrrMcmSync::overlay_string(path); }

// ─── XrrPda wrappers ──────────────────────────────────────────────────
// The actor's own knowledge and record: what it has been granted once and must
// replicate without echoing (achievements, map routes, encyclopedia articles,
// info portions), plus the PDA's statistics, ranking and stash entries.

// Locally-originated earn; suppressed inside a remote-apply scope.
static void   lua_pda_send_achievement_earned(XrrPdaFacade*, pcstr name)
                                                  { XrrAchievementSync::send_earned(M(), name); }
static bool   lua_pda_is_applying_remote_achievement(XrrPdaFacade*)
                                                  { return XrrAchievementSync::applying_remote(); }

// Lets actor_on_info_callback tell a locally-ORIGINATED info from a wire one.
static bool   lua_pda_is_applying_remote_info(XrrPdaFacade*)
                                                  { return xrr_applying_remote_info_portion(); }

// Locally-originated open; no reflexive guard — inbound calls the saved original.
static void   lua_pda_send_route_opened(XrrPdaFacade*, pcstr map1, pcstr map2)
                                                  { XrrRouteSync::send_opened(M(), map1, map2); }

// Locally-originated unlock; no reflexive guard, same as SendRouteOpened.
static void   lua_pda_send_encyclopedia_unlocked(XrrPdaFacade*, pcstr section)
                                                  { XrrEncyclopediaSync::send_unlocked(M(), section); }

// No caller in our own scripts by design: this is the door a per-mod patch uses
// to suppress an info portion without an engine edit. See xrr_info_filter.h.
static void   lua_pda_block_info_portion(XrrPdaFacade*, pcstr name)
                                                  { xrr::infofilter::block(name); }

static void lua_pda_send_stat_increment(XrrPdaFacade*, pcstr netid_str, pcstr key, u8 count, s16 rank, s16 rep)
{ xrr_pda_send_stat_increment(M(), xrr_str_to_u64(netid_str), key, count, rank, rep); }

static void lua_pda_send_stat_increment_all(XrrPdaFacade*, pcstr key, u8 count, s16 rank, s16 rep)
{ xrr_pda_send_stat_increment_all(M(), key, count, rank, rep); }

static void lua_pda_send_ranking_request(XrrPdaFacade*, u32 actor_rank)
{ xrr_pda_send_ranking_request(M(), actor_rank); }

static void lua_pda_send_ranking_response(XrrPdaFacade*, u32 conn, pcstr blob, u32 blob_len)
{ xrr_pda_send_ranking_response(M(), conn, blob ? blob : "", blob_len); }

static void lua_pda_send_info(XrrPdaFacade*, pcstr blob, u32 blob_len)
{
    xrr_pda_send_info(M(), blob ? blob : "", blob_len);
}

static void lua_pda_send_stash_reveal(XrrPdaFacade*, u32 box_id, pcstr spot_type, pcstr hint)
{ xrr_pda_send_stash_reveal(M(), box_id, spot_type, hint); }

// ─── XrrPlayers wrappers ──────────────────────────────────────────────
static void lua_players_spawn_proxy(XrrPlayersFacade*, pcstr peer_netid_str, pcstr nickname,
    pcstr visual, pcstr faction, pcstr weapon_section, u8 active_slot,
    float x, float y, float z, u32 lvid, u32 gvid)
{ xrr_proxy_spawn(M(), xrr_str_to_u64(peer_netid_str), nickname, visual, faction,
                  weapon_section, active_slot, x, y, z, lvid, gvid); }

// Lua passes obj:id() — a LOCAL id, equal to host_id only on the host.
static bool lua_players_is_dummy(XrrPlayersFacade*, u32 local_id)
{ return M()->dummies().is_dummy_local(static_cast<u16>(local_id)); }

static const char* lua_players_dummy_peer_netid(XrrPlayersFacade*, u32 host_id)
{
    static char buf[32];
    snprintf(buf, sizeof(buf), "%llu",
             static_cast<unsigned long long>(M()->dummies().peer_netid(host_id)));
    return buf;
}

static void lua_players_emit_join_sync(XrrPlayersFacade*, pcstr peer_netid_str)
{ xrr_proxy_emit_join_sync_to(M(), xrr_str_to_u64(peer_netid_str)); }

static bool lua_players_has_peer_data(XrrPlayersFacade*, pcstr nickname)
{ return M()->has_peer_data_lua(nickname); }

static bool lua_players_any_peer_beyond(XrrPlayersFacade*, float radius)
{ return M()->any_peer_proxy_beyond(radius); }

// ── Peer enumeration for the inventory "Send To" Lua menu ─────────────
// host_ids() is an unordered_set — index→peer holds only within one pass.

static u32 lua_players_peer_count(XrrPlayersFacade*)
{
    return static_cast<u32>(M()->dummies().host_ids().size());
}

// Out-of-range sentinel: host_id is a u16 widened to u32, never 0xFFFFFFFF.
static constexpr u32 INVALID_HOST_ID = 0xFFFFFFFFu;

static u32 lua_players_peer_host_id_at(XrrPlayersFacade*, u32 idx_1based)
{
    const auto& s = M()->dummies().host_ids();
    if (idx_1based == 0 || idx_1based > s.size()) return INVALID_HOST_ID;
    auto it = s.begin();
    std::advance(it, idx_1based - 1);
    return *it;
}

// Party-HUD leader star; 0 on the host itself, so its own list stays guests-only.
static bool lua_players_is_peer_host_at(XrrPlayersFacade* f, u32 idx_1based)
{
    const u32 host_avatar = xrr_proxy_host_avatar_host_id(M());
    if (host_avatar == 0) return false;
    return lua_players_peer_host_id_at(f, idx_1based) == host_avatar;
}

static const char* lua_players_peer_netid_at(XrrPlayersFacade* f, u32 idx_1based)
{
    static char buf[32];
    const u32 host_id = lua_players_peer_host_id_at(f, idx_1based);
    if (host_id == INVALID_HOST_ID) { buf[0] = '\0'; return buf; }
    snprintf(buf, sizeof(buf), "%llu",
             static_cast<unsigned long long>(M()->dummies().peer_netid(host_id)));
    return buf;
}

static u32 lua_players_peer_local_id_at(XrrPlayersFacade* f, u32 idx_1based)
{
    const u32 host_id = lua_players_peer_host_id_at(f, idx_1based);
    if (host_id == INVALID_HOST_ID) return 0;
    const u64 netid = M()->dummies().peer_netid(host_id);
    if (netid == 0) return 0;
    const u16 cid = M()->dummies().client_id(netid);
    return (cid == u16(-1)) ? 0 : static_cast<u32>(cid);
}

// conn → the ACTING peer's proxy local id (host-side, 0 if unresolved), so
// delegated dialog can aim NPC relation changes at it instead of the host actor.
static u32 lua_players_peer_local_id_by_conn(XrrPlayersFacade*, u32 conn)
{
    const XrrPlayerManager* pm = M()->get_player_manager();
    const u64 netid = pm ? pm->netid_by_conn(static_cast<HSteamNetConnection>(conn)) : 0;
    if (netid == 0) return 0;
    const u16 cid = M()->dummies().client_id(netid);
    return (cid == u16(-1)) ? 0 : static_cast<u32>(cid);
}

// PEER_VAR — per-peer persistent key→value store. Set writes the local mirror
// and, on a peer, reports to the host, which persists it in PeerDb and hands it
// back at the next proxy spawn. Host-side sets are session-local scratch — the
// host's own persistent state belongs in the actor pstor.
static void lua_players_set_peer_var(XrrPlayersFacade*, pcstr key, pcstr value)
{
    if (!key || !key[0] || xr_strlen(key) > 64)
    {
        Msg("![xrRazom][PeerVar] SetPeerVar: bad key");
        return;
    }
    if (value && xr_strlen(value) > 4096)
    {
        Msg("![xrRazom][PeerVar] SetPeerVar('%s'): value over 4096 bytes — refused", key);
        return;
    }
    XrrNetManager* mgr = M();
    xrr_local_peer_var_store(key, value ? value : "");
    if (!mgr->is_host() && mgr->is_session_active())
        xrr_send_peer_var_set(mgr, key, value ? value : "");
}

static pcstr lua_players_get_peer_var(XrrPlayersFacade*, pcstr key)
{
    return xrr_local_peer_var(key);   // luabind copies before the next mutation
}

// Host-side seam over ANY peer's stored vars, keyed by nickname. A write to a
// CONNECTED peer is pushed to its mirror immediately; a disconnected one gets it
// at its next proxy spawn. Last writer wins — plain KV, no merge semantics.
static pcstr lua_players_get_peer_var_of(XrrPlayersFacade*, pcstr nickname, pcstr key)
{
    XrrNetManager* mgr = M();
    if (!mgr->is_host() || !nickname || !key || !key[0]) return "";
    const PeerPlayerData* pd = mgr->peer_db().find(nickname);
    if (!pd) return "";
    auto it = pd->vars.find(key);
    return (it != pd->vars.end()) ? it->second.c_str() : "";
}

static bool lua_players_set_peer_var_of(XrrPlayersFacade*, pcstr nickname, pcstr key, pcstr value)
{
    XrrNetManager* mgr = M();
    if (!mgr->is_host())
    {
        Msg("![xrRazom][PeerVar] SetPeerVarOf is host-only");
        return false;
    }
    if (!nickname || !key || !key[0] || xr_strlen(key) > XRR_PEER_VAR_KEY_MAX
        || (value && xr_strlen(value) > XRR_PEER_VAR_VALUE_MAX))
    {
        Msg("![xrRazom][PeerVar] SetPeerVarOf: bad key/value");
        return false;
    }
    PeerPlayerData* pd = mgr->peer_db().find(nickname);
    if (!pd)
    {
        Msg("![xrRazom][PeerVar] SetPeerVarOf: no peer record for '%s'", nickname);
        return false;
    }
    const bool empty = !value || !value[0];
    if (empty)
        pd->vars.erase(key);
    else if (pd->vars.count(key) || pd->vars.size() < XRR_PEER_VAR_COUNT_MAX)
        pd->vars[key] = value;
    else
    {
        Msg("![xrRazom][PeerVar] SetPeerVarOf: %s var cap reached, '%s' dropped",
            nickname, key);
        return false;
    }
    if (pd->connected && pd->netid != 0)
        xrr_send_peer_var_push(mgr, pd->netid, key, empty ? "" : value);
    return true;
}

// Host NPCs greeting a peer dummy need the PEER's synced posture, not the host
// actor's. A strapped dummy keeps the slung weapon as its active item, so
// active_item() alone misreports "weapon in hand".
static bool lua_players_proxy_safemode(XrrPlayersFacade*, u32 local_id)
{
    if (!g_pGameLevel) return false;
    CObject* obj = Level().Objects.net_Find(static_cast<u16>(local_id));
    // CXrrPeerAvatar IS a CActor — the wire write lands on the same m_bSafemode.
    auto* actor = smart_cast<CActor*>(obj);
    return actor && actor->is_safemode();
}

static bool lua_players_proxy_strapped(XrrPlayersFacade*, u32 local_id)
{
    if (!g_pGameLevel) return false;
    CObject* obj = Level().Objects.net_Find(static_cast<u16>(local_id));
    auto* avatar = smart_cast<CXrrPeerAvatar*>(obj);
    return avatar && avatar->xrr_weapon_strapped();
}

static void lua_players_send_give_item(XrrPlayersFacade*, pcstr target_netid_str,
                                       u32 item_id)
{
    xrr_item_intent_give(M(), xrr_str_to_u64(target_netid_str),
                             static_cast<u16>(item_id));
}

static void lua_players_send_gift_section(XrrPlayersFacade*, pcstr target_netid_str,
                                          pcstr section, float condition)
{
    xrr_item_intent_gift_section(M(), xrr_str_to_u64(target_netid_str),
                                   section ? section : "", condition);
}

// Clamps to the local actor's balance, deducts and sends in one step; returns
// the amount actually sent (0 = refused: broke, bad target, no session).
static u32 lua_players_send_money(XrrPlayersFacade*, pcstr target_netid_str, u32 amount)
{
    return xrr_player_send_money_transfer(M(), xrr_str_to_u64(target_netid_str), amount);
}

// Host-side: nearest player within max_dist (horizontal XZ) of (x,z) — "" none,
// "host" the host actor, or a decimal netid string for the nearest peer proxy.
static const char* lua_players_nearest_in_range_xz(XrrPlayersFacade*, float x, float z,
                                                   float max_dist)
{
    static char buf[32];
    buf[0] = '\0';
    XrrNetManager* mgr = M();
    if (!mgr || !mgr->is_host() || !g_pGameLevel) return buf;

    const float max_sq = max_dist * max_dist;
    float best_sq    = max_sq;
    bool  found      = false;
    bool  best_host  = false;
    u64   best_netid = 0;
    auto consider = [&](const Fvector& p, bool is_host, u64 netid) {
        const float dx = p.x - x, dz = p.z - z;
        const float d2 = dx * dx + dz * dz;
        if (d2 <= best_sq) { best_sq = d2; found = true; best_host = is_host; best_netid = netid; }
    };

    if (CActor* a = Actor())
        consider(a->Position(), true, 0);

    for (u32 hid : mgr->dummies().host_ids())
    {
        CObject* o = Level().Objects.net_Find(static_cast<u16>(hid));
        if (!o) continue;
        consider(o->Position(), false, mgr->dummies().peer_netid(hid));
    }

    if (!found) return buf;
    if (best_host) { xr_strcpy(buf, sizeof(buf), "host"); return buf; }
    snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(best_netid));
    return buf;
}

static void lua_players_send_peer_screen_msg(XrrPlayersFacade*, pcstr netid_str, int kind, pcstr arg)
{
    xrr_world_send_peer_screen_msg(M(), xrr_str_to_u64(netid_str), static_cast<u8>(kind), arg);
}

static pcstr lua_players_get_peer_faction(XrrPlayersFacade*, pcstr nickname)
{
    const PeerPlayerData* pd = M()->peer_db().find(nickname);
    return (pd && !pd->faction.empty()) ? pd->faction.c_str() : "";
}

// HUD enumeration sources from the local avatar entity, not PeerDb: PeerDb is
// host-only, so a lookup keyed by it returns empty on peers. The avatar exists
// symmetrically on both sides.
static CEntityAlive* resolve_dummy_at_index(XrrPlayersFacade* f, u32 idx_1based)
{
    const u32 host_id = lua_players_peer_host_id_at(f, idx_1based);
    if (host_id == INVALID_HOST_ID || !g_pGameLevel) return nullptr;
    // The avatar wears the host's id on every machine.
    return smart_cast<CEntityAlive*>(Level().Objects.net_Find(static_cast<u16>(host_id)));
}

static const char* lua_players_get_peer_nickname_at(XrrPlayersFacade* f, u32 idx_1based)
{
    static char buf[64];
    buf[0] = '\0';
    CEntityAlive* p = resolve_dummy_at_index(f, idx_1based);
    if (!p) return buf;
    CInventoryOwner* inv = smart_cast<CInventoryOwner*>(p);
    if (!inv) return buf;
    LPCSTR name = inv->Name();
    if (name && name[0])
        strncpy_s(buf, sizeof(buf), name, _TRUNCATE);
    return buf;
}

static float lua_players_get_peer_health_at(XrrPlayersFacade* f, u32 idx_1based)
{
    // Avatar health is owner-authoritative on the entity condition.
    CEntityAlive* p = resolve_dummy_at_index(f, idx_1based);
    return (p && p->g_Alive()) ? p->GetfHealth() : 0.f;
}

// Party-HUD "needs rescue" marker (WOUNDED_STATE edges → wounded netid set).
static bool lua_players_is_peer_wounded_at(XrrPlayersFacade* f, u32 idx_1based)
{
    const u32 host_id = lua_players_peer_host_id_at(f, idx_1based);
    if (host_id == INVALID_HOST_ID) return false;
    const u64 netid = M()->dummies().peer_netid(host_id);
    return netid != 0 && xrr_wounded_is_netid(netid);
}

// Wounded / rescue input glue (xrr_wounded.script key callbacks).
static bool lua_players_is_local_wounded(XrrPlayersFacade*) { return xrr_wounded_local(); }
static bool lua_players_rescue_key_down(XrrPlayersFacade*)  { return xrr_wounded_rescue_key_down(); }
static void lua_players_rescue_key_up(XrrPlayersFacade*)    { xrr_wounded_rescue_key_up(); }

// Equipped outfit section, "" when unknown.
static const char* lua_players_get_peer_outfit_at(XrrPlayersFacade* f, u32 idx_1based)
{
    static char buf[64];
    buf[0] = '\0';
    const u32 host_id = lua_players_peer_host_id_at(f, idx_1based);
    if (host_id == INVALID_HOST_ID) return buf;
    const u64 netid = M()->dummies().peer_netid(host_id);
    if (netid == 0) return buf;
    xr_string sec = M()->dummies().armor(netid);
    if (!sec.empty())
        strncpy_s(buf, sizeof(buf), sec.c_str(), _TRUNCATE);
    return buf;
}

// Bare community for the faction marker colour. Host reads PeerDb; peers have
// none and read the DISGUISE_MIRROR community keyed by netid, so it survives
// the avatar going offline during a transition.
static const char* lua_players_get_peer_faction_at(XrrPlayersFacade* f, u32 idx_1based)
{
    static char buf[64];
    buf[0] = '\0';
    const u32 host_id = lua_players_peer_host_id_at(f, idx_1based);
    if (host_id == INVALID_HOST_ID) return buf;
    const u64 netid = M()->dummies().peer_netid(host_id);
    if (netid == 0) return buf;

    if (M()->is_host())
    {
        const XrrPlayerManager* pm = M()->get_player_manager();
        const xr_string nick = pm ? pm->peer_nickname(netid) : xr_string();
        const PeerPlayerData* pd = nick.empty() ? nullptr : M()->peer_db().find(nick.c_str());
        if (pd && !pd->faction.empty())
            strncpy_s(buf, sizeof(buf), pd->faction.c_str(), _TRUNCATE);
        return buf;
    }

    xr_string comm = M()->dummies().community(netid);
    if (!comm.empty())
        strncpy_s(buf, sizeof(buf), comm.c_str(), _TRUNCATE);
    return buf;
}

static void lua_players_send_load_level(XrrPlayersFacade*, pcstr netid_str, pcstr level,
    u32 lvid, u32 gvid, float x, float y, float z, pcstr faction)
{
    u64 id = xrr_str_to_u64(netid_str);
    xr_string nick = M()->get_player_manager()->peer_nickname(id);
    // Non-const: send_load_level re-keys the inventory onto freshly minted ids.
    PeerPlayerData* pd = nick.empty() ? nullptr : M()->peer_db().find(nick.c_str());
    Msg("[xrRazom] lua_send_load_level: nick=%s pd=%s inv=%u money=%u armor=%s weapon=%s",
        nick.c_str(), pd ? "yes" : "no",
        pd ? (u32)pd->inventory.size() : 0, pd ? pd->money : 0,
        pd ? pd->armor_section.c_str() : "", pd ? pd->weapon_section.c_str() : "");

    if (pd && !pd->last_level.empty() && xr_strcmp(pd->last_level.c_str(), level) == 0
        && pd->last_pos.square_magnitude() > 0.01f)
    {
        u32 saved_lvid = ai().level_graph().vertex_id(pd->last_pos);
        if (ai().level_graph().valid_vertex_id(saved_lvid))
        {
            x = pd->last_pos.x;
            y = pd->last_pos.y;
            z = pd->last_pos.z;
            lvid = saved_lvid;
            gvid = ai().cross_table().vertex(lvid).game_vertex_id();
            Msg("[xrRazom] lua_send_load_level: overriding pos from PeerDb: (%.1f,%.1f,%.1f) lvid=%u gvid=%u",
                x, y, z, lvid, gvid);
        }
        else
        {
            Msg("[xrRazom] lua_send_load_level: saved pos (%.1f,%.1f,%.1f) has no valid vertex — using actor pos",
                pd->last_pos.x, pd->last_pos.y, pd->last_pos.z);
        }
    }

    // XRR_LOAD_TRANSITION stated explicitly: the returning peer's fresh actor
    // has nothing to reconcile away, so ADDITIVE is the correct semantics.
    xrr_level_send_load_level(M(), id, level, lvid, gvid, x, y, z, faction,
                              /*with_seed=*/true, pd,
                              XRR_LOAD_TRANSITION, pd ? pd->health : 1.f);
}

static void lua_players_send_show_start(XrrPlayersFacade*, pcstr netid_str, pcstr level,
    u32 lvid, u32 gvid, float x, float y, float z, u8 game_mode_flags, u8 eco_tier)
{
    xrr_level_send_show_start(M(), xrr_str_to_u64(netid_str), level, lvid, gvid, x, y, z,
                              game_mode_flags, eco_tier);
}

static void lua_players_send_peer_anim(XrrPlayersFacade*, pcstr motion, float duration, pcstr sound)
{ xrr_player_send_anim(M(), motion, duration, sound); }

static void lua_players_send_peer_anim_item(XrrPlayersFacade*, pcstr motion, float duration, pcstr sound, pcstr item)
{ xrr_player_send_anim_item(M(), motion, duration, sound, item); }

static void lua_players_send_peer_anim_loop_item(XrrPlayersFacade*, pcstr motion, float duration, pcstr sound, pcstr item)
{ xrr_player_send_anim_loop_item(M(), motion, duration, sound, item); }

// Peer → host: faction + loadout from the new-game menu. items_str is
// "section:count,..." — section names carry no ':' or ',', so the split is
// unambiguous. Host replies with LOAD_LEVEL.
static void lua_players_send_character_select(XrrPlayersFacade*, pcstr faction,
                                              u32 money, pcstr items_str)
{
    xr_vector<PeerInventoryItem> items;
    for (const char* p = (items_str ? items_str : ""); *p; )
    {
        const char* comma = strchr(p, ',');
        const char* end   = comma ? comma : (p + xr_strlen(p));
        const char* colon = static_cast<const char*>(memchr(p, ':', end - p));
        if (colon && colon > p)
        {
            PeerInventoryItem it;
            it.section.assign(p, colon - p);
            int cnt = atoi(colon + 1);
            it.count = (cnt > 0) ? static_cast<u16>(cnt) : u16(1);
            items.push_back(std::move(it));
        }
        if (!comma) break;
        p = comma + 1;
    }
    xrr_join_send_character_select(M(), faction ? faction : "stalker", money, items);
}

static void lua_players_send_load_last_save_req(XrrPlayersFacade*)
{ M()->send_peer_load_last_save_request(); }

// Accept-time transition notice; a peer's goes to the host, which relays it on.
static void lua_players_send_transition_pending(XrrPlayersFacade*)
{ xrr_join_notify_transition_pending(M()); }

static void lua_players_force_send_inventory(XrrPlayersFacade*)
{ xrr_player_inventory_send_now(M()); }

static void lua_net_resync_difficulty(XrrNetManager* mgr)
{ xrr_join_resync_difficulty(mgr); }

// True while this peer is still assembling the world it just entered — the
// actor is already live, so anything reading its inventory reads it empty.
static bool lua_net_join_settling(XrrNetManager* mgr)
{ return mgr && (xrr_world_entry().pending_world_sync() || mgr->pending_restore().has_pending()); }

// The world-entry latches the menu polls. Wrappers rather than direct member
// pointers because the state left XrrNetManager for XrrWorldEntry; the bind
// names below are unchanged.
static bool        lua_net_consume_auto_rejoin(XrrNetManager*)   { return xrr_world_entry().consume_pending_auto_rejoin(); }
// True between a LOAD_LEVEL and its snapshot group's SNAPSHOT_END. The binder's
// first update waits on it, so the actor-state readers behind it see the host's
// state and not a new game's (xrr_callbacks.script).
static bool        lua_net_actor_state_pending(XrrNetManager*)   { return xrr_world_entry().actor_state_pending(); }
static bool        lua_net_consume_show_connecting(XrrNetManager*) { return xrr_world_entry().consume_show_connecting(); }
static const char* lua_net_pending_join_faction(XrrNetManager*)  { return xrr_world_entry().pending_faction(); }
static u8          lua_net_host_eco_tier(XrrNetManager*)         { return xrr_world_entry().host_eco_tier(); }

// Co-op text chat — C++ owns the echo, transmission and overlay from here on.
static void lua_players_send_chat(XrrPlayersFacade*, pcstr text)
{ xrr_chat_send(text ? text : ""); }

static void lua_players_set_chat_input_open(XrrPlayersFacade*, bool open)
{ xrr_chat_set_input_open(open); }

// The peer's gameplay_disguise community changed; the host re-applies it to
// that peer's proxy. No-op off a session / on host.
static void lua_players_report_disguise(XrrPlayersFacade*, pcstr community, bool is_disguised)
{ xrr_send_peer_disguise_report(M(), community ? community : "", is_disguised); }

// Permanent true-faction change; the host persists it as PeerPlayerData::faction.
static void lua_players_report_faction_change(XrrPlayersFacade*, pcstr community)
{ xrr_send_peer_faction_change(M(), community ? community : ""); }

// Disguise v2 suspicion inputs (peer→host); the evaluator is xrr_disguise_host_tick.
static void lua_players_report_disguise_input(XrrPlayersFacade*, u32 item_factor, u32 spike)
{ xrr_send_peer_disguise_input(M(), static_cast<u8>(item_factor), static_cast<u8>(spike)); }

// The evaluator's tuning lives in Lua-read MCM; SetDisguiseCfg arms it.
static void lua_players_set_disguise_cfg(XrrPlayersFacade*, float break_point,
                                         float usual_mem, float enemy_mem, float memory_multi)
{ xrr_disguise_set_cfg(break_point, usual_mem, enemy_mem, memory_multi); }

static void lua_players_set_disguise_factors(XrrPlayersFacade*, bool dist_en, float dist_f,
                                             bool stay_en, float stay_f,
                                             bool speed_en, float speed_f)
{ xrr_disguise_set_factors(dist_en, dist_f, stay_en, stay_f, speed_en, speed_f); }

static void lua_players_set_disguise_awareness(XrrPlayersFacade*, float a0, float a1, float a2,
                                               float a3, float a4, float a5)
{ xrr_disguise_set_awareness(a0, a1, a2, a3, a4, a5); }

// Peer reads the host-computed suspicion meter for its proxy (feeds the vanilla bar).
static u32 lua_players_disguise_suspicion(XrrPlayersFacade*)
{ return xrr_peer_disguise_suspicion(); }

// Host's OWN disguise community — cosmetic, so peers' copy of the host matches.
static void lua_players_broadcast_my_disguise(XrrPlayersFacade*, pcstr community)
{ xrr_send_my_disguise(M(), community ? community : ""); }

// ─── XrrMirrors wrappers ──────────────────────────────────────────────
// A mirror wears the host's id — nothing to translate, so callers ask
// membership instead, with no sentinel to misread.
static bool lua_mirrors_is_mirror(XrrMirrorsFacade*, u32 id)
{ return id <= 0xFFFFu && M()->mirrors().is_mirror(static_cast<u16>(id)); }

static bool lua_mirrors_is_mirror_or_corpse(XrrMirrorsFacade*, u32 id)
{ return id <= 0xFFFFu && M()->mirrors().is_mirror_or_corpse(static_cast<u16>(id)); }

// ─── XrrAlife wrappers ───────────────────────────────────────────────
static void lua_alife_request_despawn(XrrAlifeFacade*, u16 se_id)
{ xrr_world_request_entity_despawn(M(), se_id); }

// A HOST world-item id IS the local id, so this answers presence (0xFFFF = absent).
static u16 lua_alife_local_item_by_host(XrrAlifeFacade*, u32 host_id)
{
    if (host_id > 0xFFFF || !g_pGameLevel) return u16(-1);
    const u16 id = static_cast<u16>(host_id);
    if (Level().Objects.net_Find(id)) return id;
    const CALifeSimulator* alife = ai().get_alife();
    if (alife && alife->objects().object(id, true)) return id;
    return u16(-1);
}

// Peer-side: may we forward a pack-up despawn for this id? (0 == not ours)
static u32 lua_alife_stash_host_id(XrrAlifeFacade*, u32 local_id)
{ return XrrPdaSync::is_stash_anchor(static_cast<u16>(local_id)) ? local_id : 0; }

// Peer-side: squad srv id (or its commander's) → local anchor, 0xFFFF when not
// a registry squad. Stamps a task-ref time so render() keeps the beacon alive.
static u16 lua_alife_squad_anchor(XrrAlifeFacade*, u32 host_id)
{ return XrrSquadSync::anchor_for_host_id(host_id); }

// Host-side: gates the task drift re-broadcast — squad targets ride the registry.
static bool lua_alife_host_id_is_squad(XrrAlifeFacade*, u32 host_id)
{ return XrrSquadSync::host_id_is_squad(host_id); }

// Pins a peer-local shadow anchor: never onlines, and never saves — a shadow
// baked into a quicksave resurrects outside the dedup registry as a ghost.
// In C++ because Lua's can_switch_online is missing on several server classes.
static void lua_alife_pin_shadow(XrrAlifeFacade*, u16 se_id)
{
    if (!ai().get_alife()) return;
    CSE_ALifeDynamicObject* se = ai().alife().objects().object(se_id, true);
    if (!se) return;
    se->can_switch_online(false);
    se->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);
}

// ── Host: write a world item's roll onto its server entity ──────────────────
// The engine gives Lua no setter for an OFFLINE item's condition or ammo count,
// which is why game_setup parks its roll until the actor's pickup. These write
// the CSE field net_Spawn reads (and the live object, when there is one). An
// item already announced to peers states the change as ITEM_STATE; one whose
// creation is still queued carries it in the spawn. Refused on a peer: its
// world items are the host's to state.
//
// Not the whole truth for condition: a saved item also carries the client blob
// (CInventoryItem::load re-applies it after net_Spawn) and, above both, the
// vanilla binder tables bind_item restores on its first update. The Lua caller
// writes those; this is the entity half.
static bool host_bake_item(u16 item_id, u16 field, float condition, u16 ammo_count)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (mgr && mgr->is_session_active() && !mgr->is_host()) return false;
    if (!g_pGameLevel) return false;

    CSE_Abstract* se = xrr_server_entity(item_id);
    if (!se || !smart_cast<CSE_ALifeItem*>(se)) return false;
    CObject* obj = Level().Objects.net_Find(item_id);
    CInventoryItem* itm = (obj && !obj->getDestroy()) ? smart_cast<CInventoryItem*>(obj) : nullptr;

    XrrItemSnapshot snap = xrr_item_snapshot_of_se(se, /*with_se_data=*/false);
    if (field == INV_F_CONDITION) snap.condition  = condition;
    else                          snap.ammo_count = ammo_count;
    xrr_apply_item_refresh(se, itm, snap);
    if (itm)
        xrr_broadcast_item_state(item_id, field);
    return true;
}

static bool lua_alife_set_item_condition(XrrAlifeFacade*, u16 item_id, float condition)
{
    clamp(condition, 0.f, 1.f);
    return host_bake_item(item_id, INV_F_CONDITION, condition, 0);
}

static bool lua_alife_set_ammo_count(XrrAlifeFacade*, u16 item_id, u16 count)
{
    return host_bake_item(item_id, INV_F_COUNT, 0.f, count);
}

// title / descr are the host's resolved task_info[id] strings; a Lua nil arrives
// as NULL, which xrr_pda_send_task_update coalesces to "".
static void lua_alife_send_get_task(XrrAlifeFacade*, pcstr task, u32 giver_id, u16 stage,
                                    u32 target_id, pcstr title, pcstr descr)
{ xrr_pda_send_task_update(M(), task, giver_id, stage, target_id, title, descr); }

// Host-side TASK_ENEMY_SPOT: edge sends plus a 5 s keepalive while shown.
static void lua_alife_send_task_enemy_spot(XrrAlifeFacade*, pcstr task_id, bool show, u32 squad_srv_id)
{ xrr_pda_send_task_enemy_spot(M(), task_id, show, squad_srv_id); }

static void lua_alife_send_forced_task_state(XrrAlifeFacade*, pcstr task_id, u8 state)
{ xrr_pda_send_forced_task_state(M(), task_id, state); }

// Keeps the vanilla task generators' db.actor:is_talking() guard agreeing with
// the GetTalkingNpc shim it guards. See xrr_engine_bridge.h.
static void lua_alife_set_peer_dialog_active(XrrAlifeFacade*, bool on)
{ xrr_set_peer_dialog_active(on); }

// Host-side: per-NPC capability bits; C++ dedupes and broadcasts flips (NPC_FLAGS).
static void lua_alife_set_npc_flags(XrrAlifeFacade*, u16 npc_id, bool talkable, bool trader)
{ xrr_npc_flags_set(npc_id, talkable, trader); }

// Peer-side: the replicated trader bit — a mirror runs no xr_logic, so
// vanilla's own is_trader test cannot see the trade line.
static bool lua_alife_is_npc_trader(XrrAlifeFacade*, u16 npc_id)
{ return xrr_npc_is_trader(npc_id); }

// Close releases the interaction lock only when THIS machine took it to open
// trade AND a window actually appeared — a dialog's lock outlives the trade
// window nested in it, and an in-flight one outlives closing some other menu.
static void lua_alife_on_trade_ui_opened(XrrAlifeFacade*)
{ xrr_trade_ui_opened(); }

static void lua_alife_on_trade_ui_closed(XrrAlifeFacade*)
{ xrr_on_trade_ui_closed(); }

static void lua_alife_send_quest_list_request(XrrAlifeFacade*, u32 npc_host_id)
{ xrr_pda_send_quest_list_request(M(), npc_host_id); }

static void lua_alife_send_quest_list_response(XrrAlifeFacade*, u32 conn, u32 npc_host_id, pcstr blob)
{
    size_t len = blob ? strlen(blob) : 0;
    xrr_pda_send_quest_list_response(M(), conn, npc_host_id, blob, len);
}

static void lua_alife_send_quest_accept(XrrAlifeFacade*, pcstr task_id, u32 npc_host_id)
{ xrr_pda_send_quest_accept(M(), task_id, npc_host_id, "", 0); }

// Carries the peer's rolled fetch item so the host adopts it instead of re-rolling.
static void lua_alife_send_quest_accept_fetch(XrrAlifeFacade*, pcstr task_id, u32 npc_host_id,
                                              pcstr fetch_sec, u32 fetch_count)
{ xrr_pda_send_quest_accept(M(), task_id, npc_host_id, fetch_sec, fetch_count); }

static void lua_alife_send_quest_skip(XrrAlifeFacade*, u32 npc_host_id)
{ xrr_pda_send_quest_skip(M(), npc_host_id); }

// HOST_FACTION_SET — commands one peer (by sender conn handle) to change its
// TRUE faction locally, leaving the host's own actor unchanged.
static void lua_alife_send_faction_set(XrrAlifeFacade*, u32 conn, pcstr community)
{ xrr_send_host_faction_set(M(), conn, community ? community : ""); }

static void lua_alife_send_quest_reward(XrrAlifeFacade*, pcstr task_id, s32 money,
                                        pcstr items_blob, pcstr gw_blob)
{ xrr_pda_send_quest_reward(M(), task_id, money, items_blob, gw_blob); }

// HOST: Σ of all CONNECTED peers' holdings of `section` from peer_db (0 off host).
// UNIT: counts uses for a multiuse section, instances otherwise — vanilla
// measures fetch progress in that unit, so instances alone under-report.
// remaining_uses 0 predates the item's eatable state; treated as 1.
static u32 lua_alife_party_item_count(XrrAlifeFacade*, pcstr section)
{
    XrrNetManager* m = M();
    if (!section || !section[0] || !m || !m->is_host()) return 0;
    const bool multiuse = xrr_section_is_multiuse(section);
    u32 total = 0;
    for (const auto& kv : m->peer_db())
    {
        const PeerPlayerData& pd = kv.second;
        if (!pd.connected) continue;
        for (const auto& item_kv : pd.inventory)
        {
            if (xr_strcmp(item_kv.second.section.c_str(), section) != 0) continue;
            if (!multiuse) { ++total; continue; }
            const u8 uses = item_kv.second.remaining_uses;
            total += (uses > 0 ? uses : 1);
        }
    }
    return total;
}

// HOST: distribute a turn-in's remaining consume across the party — `count` is
// what is left after the host's own share. Removals go out by entity id, not by
// section, so no two machines pick a different instance.
static void lua_alife_consume_party_items(XrrAlifeFacade*, pcstr section, u16 count)
{
    xrr_consume_party_section(section, count);
}

// HOST: open the quest-consume window just before a task's on_complete effects.
// Most quest families remove their item by id inside vanilla's own Lua, so
// xrRazom sees only the moment. Self-closing — no close() to leave it latched.
static void lua_alife_arm_quest_consume(XrrAlifeFacade*)
{
    xrr_arm_quest_consume_window();
}

static void lua_alife_send_rf_bind(XrrAlifeFacade*, pcstr blob, u32 blob_len)
{ xrr_pda_send_rf_bind(M(), blob ? blob : "", blob_len); }

// ─── XrrWorld wrappers ───────────────────────────────────────────────
static void lua_world_send_interact(XrrWorldFacade*, u16 obj_id, u8 type, bool state)
{ xrr_world_send_interact(M(), obj_id, type, state); }

static void lua_world_send_use_intent(XrrWorldFacade*, pcstr verb, u16 obj_id, u8 state, pcstr args)
{ xrr_world_send_use_intent(M(), verb ? verb : "", obj_id, state, args ? args : ""); }

static void lua_world_send_door_state(XrrWorldFacade*, u16 obj_id, pcstr section)
{ xrr_world_send_door_state(M(), obj_id, section ? section : ""); }

static void lua_world_send_radio_channel_state(XrrWorldFacade*, u32 channel, u32 kind, pcstr name)
{ xrr_world_send_radio_channel_state(M(), static_cast<u8>(channel), static_cast<u8>(kind), name ? name : ""); }

static void lua_world_send_emission_psy(XrrWorldFacade*, bool is_psy, bool active,
                                        u32 y, u32 mo, u32 d, u32 h, u32 mi, u32 s,
                                        u32 delta, u32 ay, u32 amo, u32 ad, u32 ah, u32 ami, u32 as)
{ xrr_world_send_emission_psy(M(), is_psy, active, y, mo, d, h, mi, s, delta, ay, amo, ad, ah, ami, as); }

static void lua_world_send_anomaly_zones(XrrWorldFacade*)
{ xrr_world_send_anomaly_zones_sync(M()); }

static void lua_world_send_artifact_paths(XrrWorldFacade*)
{ xrr_alife_send_artifact_paths(M()); }

static void lua_world_send_pulse_anomaly(XrrWorldFacade*, pcstr level, float x, float y, float z)
{ xrr_world_send_pulse_anomaly(M(), level ? level : "", x, y, z); }

// UI half of the in-flight guard: Cond_Move vetoes a click with no answer yet.
static bool lua_world_item_intent_pending(XrrWorldFacade*, u32 local_id)
{ return xrr_intent_inflight(static_cast<u16>(local_id)); }

static void lua_world_send_weather_changed(XrrWorldFacade*, bool changed)
{ xrr_world_send_weather_changed(M(), changed); }

static void lua_world_send_hud_timer(XrrWorldFacade*, u8 action, pcstr timer_id,
                                     pcstr string_id, u8 type, u32 value_ms)
{ xrr_world_send_hud_timer(M(), action, timer_id ? timer_id : "", string_id ? string_id : "",
                           type, value_ms); }

static void lua_world_send_world_effector(XrrWorldFacade*, u8 kind, pcstr name,
                                          u16 id, u8 loop, float param)
{ xrr_world_send_effector(M(), kind, name ? name : "", id, loop, param); }

static void lua_world_send_peer_stash_deploy(XrrWorldFacade*, pcstr section,
    float x, float y, float z, u32 lvid, u16 gvid, pcstr hint, pcstr spot_type, pcstr item_section)
{ XrrPdaSync::send_peer_stash_deploy(section, x, y, z, lvid, gvid, hint, spot_type, item_section); }

// ── Mines sync (txr_mines.plant_bomb forwarding) ────────────────────────────
static void lua_world_send_peer_mine_plant(XrrWorldFacade*, pcstr section, u8 mode, u8 delay,
                                           float x, float y, float z, u32 lvid, u16 gvid)
{ xrr_world_send_mine_plant(M(), section, mode, delay, x, y, z, lvid, gvid); }

// Host: tag a just-planted mine, before it onlines, so its _blow entity syncs
// through the world-item channel. Level-static explosives stay excluded.
static void lua_world_mark_planted_explosive(XrrWorldFacade*, u32 id)
{ xrr_mark_planted_explosive(static_cast<u16>(id)); }

// The se_save_var wrap's one call: this id's Lua-side per-object store changed.
// C++ self-gates off-session, routes by entity class, and coalesces.
static void lua_world_mark_se_dirty(XrrWorldFacade*, u32 id)
{ xrr_mark_se_object_dirty(static_cast<u16>(id)); }

// C++ self-gates off-session and off-manifest, so callers need no role fork.
static void lua_world_touch_world_mdata(XrrWorldFacade*, pcstr key)
{ xrr_world_mdata_touch(key); }

static void lua_world_broadcast_container(XrrWorldFacade*, u16 id, u8 kind)
{ xrr_broadcast_container_snapshot(id, kind == 1 ? XrrSnapKind::Corpse : XrrSnapKind::Box); }

// Peer → host: solicit authoritative container contents on open. Anomaly's
// ui_inventory opens boxes and corpses from script callbacks, and that UI trips
// the TopInputReceiver guard in CUIGameSP::StartCarBody where the engine-side
// hook lives — so the Lua open seams call in here instead.
static void lua_world_request_container(XrrWorldFacade*, u16 id, u8 kind)
{ xrr_request_container_open(id, kind == 1); }

// Peer → host: detach a weapon addon inside a box/corpse. typ: 0=scope, 1=sil, 2=gl.
static void lua_world_send_container_detach(XrrWorldFacade*, u16 cont_id, u16 wpn_id, u8 typ)
{ xrr_send_container_detach_addon(cont_id, wpn_id, typ); }

// Peer → host: unload a weapon in a box/corpse. Nothing happens locally.
static void lua_world_send_container_unload(XrrWorldFacade*, u16 cont_id, u16 wpn_id)
{ xrr_send_container_unload(cont_id, wpn_id); }

// Peer → host: disassemble in a box/corpse. The peer's half is wear + anim only.
static void lua_world_send_container_disassemble(XrrWorldFacade*, u16 cont_id,
                                                 u16 item_id, pcstr tool_section)
{ xrr_send_container_disassemble(cont_id, item_id, tool_section); }

static void lua_world_send_peer_stash_cleaned(XrrWorldFacade*, u32 host_id)
{ XrrPdaSync::send_peer_stash_remove(host_id, "treasure"); }

// ── Sleep coordination (5m proximity gate + host-authoritative time skip) ──
static void lua_world_send_sleep_request(XrrWorldFacade*, u8 hours)
{ M()->rpc_sleep_request(hours); }

static void lua_world_broadcast_sleep_begin(XrrWorldFacade*, u8 hours)
{ M()->rpc_sleep_begin(hours); }

// ── Time authority (peer action's time cost → shared clock) ──
static void lua_world_arm_time_forward(XrrWorldFacade*, u8 reason)
{ xrr_time_advance_arm(reason); }

static void lua_world_disarm_time_forward(XrrWorldFacade*)
{ xrr_time_advance_disarm(); }

// ── Mutant-corpse loot (host-authoritative virtual loot; MUTANT_LOOT) ──
static bool lua_world_send_mutant_loot_request(XrrWorldFacade*, u32 local_corpse_id)
{ return xrr_mutant_loot_send_request(M(), static_cast<u16>(local_corpse_id)); }

static void lua_world_send_mutant_loot_close(XrrWorldFacade*, u32 local_corpse_id, bool more_loot)
{ xrr_mutant_loot_send_close(M(), static_cast<u16>(local_corpse_id), more_loot); }

static void lua_world_send_mutant_looted_edge(XrrWorldFacade*, u32 host_corpse_id, bool looted)
{ xrr_mutant_loot_send_looted_edge(M(), static_cast<u16>(host_corpse_id), looted); }

// Peer-report blobs: the local player reporting its own persisted state upward,
// the write half of the peer-var pair on this facade. Lua serializes,
// xrr_peer_report.cpp owns arming/gate. Adapters, not direct binds, so luabind's
// this-comes-first convention doesn't fix the domain functions' parameter order.
static void lua_players_set_local_stats_blob(XrrPlayersFacade*, pcstr blob)
{ xrr_peer_stats_set(M(), blob); }

static void lua_players_set_local_condition_blob(XrrPlayersFacade*, pcstr blob)
{ xrr_peer_condition_set(M(), blob); }

// ── Teleport sync (intra-level quest/dialog actor teleport) ──
// The local actor moves only via OnTeleportApply. "No look path" rides a
// sentinel heading (>= 9e9) so luabind arity stays 9, not a separate bool.

static constexpr float XRR_TP_NO_DIR = 9.0e9f;

static void lua_players_send_teleport_all(XrrPlayersFacade*,
    float dx, float dy, float dz, float heading,
    float ox, float oy, float oz, int gvid)
{
    XrrNetManager* mgr = M();
    const bool has_dir = heading < XRR_TP_NO_DIR;
    Fvector dest;   dest.set(dx, dy, dz);
    Fvector origin; origin.set(ox, oy, oz);
    xrr_teleport_send_all(mgr, dest, has_dir ? heading : 0.f, has_dir, origin, (u16)gvid);
}

static void lua_players_send_teleport_request(XrrPlayersFacade*,
    float dx, float dy, float dz, float heading,
    float ox, float oy, float oz, int gvid)
{
    XrrNetManager* mgr = M();
    const bool has_dir = heading < XRR_TP_NO_DIR;
    Fvector dest;   dest.set(dx, dy, dz);
    Fvector origin; origin.set(ox, oy, oz);
    xrr_teleport_send_request(mgr, dest, has_dir ? heading : 0.f, has_dir, origin, (u16)gvid);
}

// Client-side alife-spawn gate — impl in xrr_mirror_registry.cpp.
void xrr_set_client_alife_create_gate(bool armed);
void xrr_set_client_alife_create_bypass(bool allow);

static void lua_net_set_client_create_gate(XrrNetManager*, bool armed)
{ xrr_set_client_alife_create_gate(armed); }

static void lua_net_set_client_create_bypass(XrrNetManager*, bool allow)
{ xrr_set_client_alife_create_bypass(allow); }

// Peer-session ownership gate on the two global teardown verbs. _G.alife_release
// routes through xrr_release_entity, so these thunks — not alife():release — are
// the door most script code reaches.
static void lua_gated_force_destroy_object(u16 id)
{
    if (xrr_peer_release_blocked(id, "xrr_force_destroy_object")) return;
    xrr_force_destroy_object(id);
}

static void lua_gated_release_entity(u16 id)
{
    if (xrr_peer_release_blocked(id, "xrr_release_entity")) return;
    xrr_release_entity(id);
}

// ═══════════════════════════════════════════════════════════════════════

// Message handler for the pcall below: runs AT the error site, while the frames
// inside fn are still on the stack, so the logged traceback reaches into
// news_manager / treasure_manager instead of starting after the unwind. Returns
// the error object untouched, so an enclosing script pcall still catches it.
static int news_scope_traceback(lua_State* L)
{
    // lua_tostring would convert a number error object in place; leave it alone.
    const char* msg = lua_type(L, 1) == LUA_TSTRING ? lua_tostring(L, 1) : luaL_typename(L, 1);
    luaL_traceback(L, L, msg, 1);
    // One Msg per line: Msg formats into a 2 KB buffer, a deep stack overflows it.
    for (const char* p = lua_tostring(L, -1); p && *p; )
    {
        const char* nl = std::strchr(p, '\n');
        Msg("![xrRazom][news] %.*s", nl ? (int)(nl - p) : (int)std::strlen(p), p);
        p = nl ? nl + 1 : nullptr;
    }
    lua_settop(L, 1);
    return 1;
}

// xrr_without_news_broadcast(fn, ...) -> fn's results. Runs fn(...) with the
// host's GAME_NEWS auto-broadcast suppressed, for news the other side already
// shows for itself. A raw lua_CFunction, not a luabind def: it forwards varargs
// and multiple returns. A non-callable fn fails inside the pcall, as a bare call would.
static int lua_without_news_broadcast(lua_State* L)
{
    luaL_checkany(L, 1);                                  // raises before any scope exists

    // LuaJIT's lua_pushvalue grows the stack itself (incr_top); stock Lua 5.1
    // only asserts, so a port here would need lua_checkstack for 2+nargs.
    const int nargs = lua_gettop(L) - 1;
    lua_pushcfunction(L, &news_scope_traceback);
    const int errfunc = lua_gettop(L);
    lua_pushvalue(L, 1);                                  // fn above the handler
    for (int i = 0; i < nargs; ++i)
        lua_pushvalue(L, 2 + i);

    // lua_error MUST stay outside this block. x64 builds LuaJIT with
    // LJ_UNWIND_EXT and this project with /EH-, so a Lua error is a foreign SEH
    // exception MSVC runs no destructor for: raising inside would skip
    // ~XrrNewsBroadcastSuppress and pin news off for the process, silently.
    int status;
    {
        XrrNewsBroadcastSuppress scope;
        status = lua_pcall(L, nargs, LUA_MULTRET, errfunc);
    }
    if (status != 0)
        return lua_error(L);                              // error object is on top

    return lua_gettop(L) - errfunc;                       // whatever fn returned
}

// Single luabind entry point, so script_engine_export.cpp needs no internals.
// Seven classes are bound here; XrrNetManager is one of them, which is why this
// is a free function and not the engine's usual T::script_register member.
void xrr_script_register(lua_State* L)
{
    module(L)
    [
        // ── XrrNet() — session / connection ───────────────────────────
        class_<XrrNetManager>("XrrNetType")
            .def("IsHost",                   &XrrNetManager::is_host)
            .def("IsListening",              &lua_IsListening)
            .def("IsConnected",              &lua_IsConnected)
            .def("WillHost",                 &lua_WillHost)
            .def("GetNickName",              &XrrNetManager::get_nickname)
            .def("JoinSettling",             &lua_net_join_settling)
            .def("GetMySNETID",              &lua_GetMySNETID)
            .def("Connect",                  &XrrNetManager::connect)
            .def("SetGameLoaded",            &XrrNetManager::set_game_loaded)
            .def("PackI18nText",             &lua_net_pack_i18n_text)
            .def("UnpackI18nText",           &lua_net_unpack_i18n_text)
            .def("ResyncDifficulty",         &lua_net_resync_difficulty)
            .def("Update",                   &XrrNetManager::tick)
            .def("EndSession",               &XrrNetManager::end_session)
            .def("ConsumePendingAutoRejoin", &lua_net_consume_auto_rejoin)
            .def("ActorStatePending",        &lua_net_actor_state_pending)
            .def("ConsumeShowConnecting",    &lua_net_consume_show_connecting)
            .def("SetPendingError",          &XrrNetManager::set_pending_error)
            .def("PendingError",             &XrrNetManager::pending_error)
            .def("ClearPendingError",        &XrrNetManager::clear_pending_error)
            .def("SetClientCreateGate",      &lua_net_set_client_create_gate)
            .def("SetClientCreateBypass",    &lua_net_set_client_create_bypass)
            .def("PendingJoinFaction",       &lua_net_pending_join_faction)
            .def("HostEcoTier",              &lua_net_host_eco_tier),

        // ── XrrPlayers() — player proxy / peer data / animation ──────
        class_<XrrPlayersFacade>("XrrPlayersType")
            .def("SpawnPeerProxy",               &lua_players_spawn_proxy)
            .def("IsPlayerDummy",                &lua_players_is_dummy)
            .def("PlayerDummyPeerNetid",         &lua_players_dummy_peer_netid)
            .def("EmitJoinSyncTo",               &lua_players_emit_join_sync)
            .def("HasPeerData",                  &lua_players_has_peer_data)
            .def("AnyPeerBeyond",                &lua_players_any_peer_beyond)
            .def("GetPeerFaction",               &lua_players_get_peer_faction)
            .def("GetPeerFactionAt",             &lua_players_get_peer_faction_at)
            .def("SendLoadLevel",                &lua_players_send_load_level)
            .def("SendShowStart",                &lua_players_send_show_start)
            .def("SendPeerAnim",                 &lua_players_send_peer_anim)
            .def("SendPeerAnimItem",             &lua_players_send_peer_anim_item)
            .def("SendPeerAnimLoopItem",         &lua_players_send_peer_anim_loop_item)
            .def("SendCharacterSelect",          &lua_players_send_character_select)
            .def("SendPeerLoadLastSaveRequest",  &lua_players_send_load_last_save_req)
            .def("SendTransitionPending",        &lua_players_send_transition_pending)
            .def("ForceSendInventorySnapshot",   &lua_players_force_send_inventory)
            .def("SendChat",                     &lua_players_send_chat)
            .def("SetChatInputOpen",             &lua_players_set_chat_input_open)
            .def("ReportDisguise",               &lua_players_report_disguise)
            .def("ReportFactionChange",          &lua_players_report_faction_change)
            // Disguise v2 — host-authoritative suspicion / exposure
            .def("ReportDisguiseInput",          &lua_players_report_disguise_input)
            .def("DisguiseSuspicion",            &lua_players_disguise_suspicion)
            .def("SetDisguiseCfg",               &lua_players_set_disguise_cfg)
            .def("SetDisguiseFactors",           &lua_players_set_disguise_factors)
            .def("SetDisguiseAwareness",         &lua_players_set_disguise_awareness)
            .def("BroadcastMyDisguise",          &lua_players_broadcast_my_disguise)
            // "Send To" inventory submenu (Tronex UIInventory monkey-patch)
            .def("GetPeerCount",                 &lua_players_peer_count)
            .def("GetPeerNetidAt",               &lua_players_peer_netid_at)
            .def("GetPeerLocalIdAt",             &lua_players_peer_local_id_at)
            .def("GetPeerLocalIdByConn",         &lua_players_peer_local_id_by_conn)
            .def("GetPeerNicknameAt",            &lua_players_get_peer_nickname_at)
            .def("GetPeerHealthAt",              &lua_players_get_peer_health_at)
            .def("IsPeerWoundedAt",              &lua_players_is_peer_wounded_at)
            .def("IsLocalWounded",               &lua_players_is_local_wounded)
            .def("RescueKeyDown",                &lua_players_rescue_key_down)
            .def("RescueKeyUp",                  &lua_players_rescue_key_up)
            .def("GetPeerOutfitAt",              &lua_players_get_peer_outfit_at)
            .def("IsPeerHostAt",                 &lua_players_is_peer_host_at)
            // PEER_VAR persistent per-peer key→value store
            .def("SetPeerVar",                   &lua_players_set_peer_var)
            .def("GetPeerVar",                   &lua_players_get_peer_var)
            .def("SetPeerVarOf",                 &lua_players_set_peer_var_of)
            .def("GetPeerVarOf",                 &lua_players_get_peer_var_of)
            .def("SendGiveItem",                 &lua_players_send_give_item)
            .def("SendGiftSection",              &lua_players_send_gift_section)
            .def("SendMoneyTransfer",            &lua_players_send_money)
            // NPC-reaction (xr_meet) peer posture queries
            .def("IsProxySafemode",              &lua_players_proxy_safemode)
            .def("IsProxyWeaponStrapped",        &lua_players_proxy_strapped)
            .def("NearestPlayerInRangeXZ",       &lua_players_nearest_in_range_xz)
            // Host → one peer: kind + opaque arg, composed peer-side
            .def("SendPeerScreenMsg",            &lua_players_send_peer_screen_msg)
            // The local player's own persisted state.
            .def("SetLocalStatsBlob",            &lua_players_set_local_stats_blob)
            .def("SetLocalConditionBlob",        &lua_players_set_local_condition_blob)
            // Party movement: All is the host's fan-out, Request the peer's ask.
            .def("SendTeleportAll",              &lua_players_send_teleport_all)
            .def("SendTeleportRequest",          &lua_players_send_teleport_request),

        // ── XrrMirrors() — mirror NPC registry ───────────────────────
        class_<XrrMirrorsFacade>("XrrMirrorsType")
            .def("IsMirror",         &lua_mirrors_is_mirror)
            .def("IsMirrorOrCorpse", &lua_mirrors_is_mirror_or_corpse),

        // ── XrrAlife() — entity lifecycle / ID mapping ───────────────
        class_<XrrAlifeFacade>("XrrAlifeType")
            .def("RequestEntityDespawn",  &lua_alife_request_despawn)
            .def("GetLocalItemIDByHostID", &lua_alife_local_item_by_host)
            .def("StashHostId",           &lua_alife_stash_host_id)
            .def("SquadAnchor",           &lua_alife_squad_anchor)
            .def("HostIdIsSquad",         &lua_alife_host_id_is_squad)
            .def("PinShadow",             &lua_alife_pin_shadow)
            .def("SetItemCondition",      &lua_alife_set_item_condition)
            .def("SetAmmoCount",          &lua_alife_set_ammo_count)
            .def("SendGetTask",              &lua_alife_send_get_task)
            .def("SendTaskEnemySpot",        &lua_alife_send_task_enemy_spot)
            .def("SendForcedTaskState",      &lua_alife_send_forced_task_state)
            .def("SetPeerDialogActive",      &lua_alife_set_peer_dialog_active)
            .def("SetNpcFlags",              &lua_alife_set_npc_flags)
            .def("IsNpcTrader",              &lua_alife_is_npc_trader)
            .def("OnTradeUiOpened",          &lua_alife_on_trade_ui_opened)
            .def("OnTradeUiClosed",          &lua_alife_on_trade_ui_closed)
            .def("SendQuestListRequest",     &lua_alife_send_quest_list_request)
            .def("SendQuestListResponse",    &lua_alife_send_quest_list_response)
            .def("SendQuestAccept",          &lua_alife_send_quest_accept)
            .def("SendQuestAcceptFetch",     &lua_alife_send_quest_accept_fetch)
            .def("SendQuestSkip",            &lua_alife_send_quest_skip)
            .def("SendFactionSet",           &lua_alife_send_faction_set)
            .def("SendQuestReward",          &lua_alife_send_quest_reward)
            .def("PartyItemCount",           &lua_alife_party_item_count)
            .def("ConsumePartyItems",        &lua_alife_consume_party_items)
            .def("ArmQuestConsume",          &lua_alife_arm_quest_consume)
            .def("SendRfBind",               &lua_alife_send_rf_bind),

        // ── XrrWorld() — world state sync RPCs ───────────────────────
        class_<XrrWorldFacade>("XrrWorldType")
            .def("SendInteract",             &lua_world_send_interact)
            .def("SendUseIntent",            &lua_world_send_use_intent)
            .def("SendDoorState",            &lua_world_send_door_state)
            .def("SendRadioChannelState",    &lua_world_send_radio_channel_state)
            .def("SendEmissionPsy",          &lua_world_send_emission_psy)
            .def("SendAnomalyZonesSync",     &lua_world_send_anomaly_zones)
            .def("SendArtifactPathsSync",    &lua_world_send_artifact_paths)
            .def("SendPulseAnomaly",         &lua_world_send_pulse_anomaly)
            .def("SendWeatherChanged",       &lua_world_send_weather_changed)
            .def("SendHudTimer",             &lua_world_send_hud_timer)
            .def("SendWorldEffector",        &lua_world_send_world_effector)
            .def("SendPeerStashDeploy",      &lua_world_send_peer_stash_deploy)
            .def("SendPeerStashCleaned",     &lua_world_send_peer_stash_cleaned)
            .def("BroadcastContainerContents", &lua_world_broadcast_container)
            .def("RequestContainerContents", &lua_world_request_container)
            .def("SendContainerDetach",      &lua_world_send_container_detach)
            .def("SendContainerUnload",      &lua_world_send_container_unload)
            .def("SendContainerDisassemble", &lua_world_send_container_disassemble)
            .def("IsItemIntentPending",      &lua_world_item_intent_pending)
            .def("SendPeerMinePlant",        &lua_world_send_peer_mine_plant)
            .def("MarkPlantedExplosive",     &lua_world_mark_planted_explosive)
            .def("MarkSeObjectDirty",        &lua_world_mark_se_dirty)
            .def("TouchWorldMData",          &lua_world_touch_world_mdata)
            .def("SendSleepRequest",         &lua_world_send_sleep_request)
            .def("BroadcastSleepBegin",      &lua_world_broadcast_sleep_begin)
            .def("ArmTimeForward",           &lua_world_arm_time_forward)
            .def("DisarmTimeForward",        &lua_world_disarm_time_forward)
            .def("SendMutantLootRequest",    &lua_world_send_mutant_loot_request)
            .def("SendMutantLootClose",      &lua_world_send_mutant_loot_close)
            .def("SendMutantLootedEdge",     &lua_world_send_mutant_looted_edge),

        // ── XrrPda() — the actor's own knowledge and record ──────────
        class_<XrrPdaFacade>("XrrPdaType")
            .def("SendAchievementEarned",       &lua_pda_send_achievement_earned)
            .def("IsApplyingRemoteAchievement", &lua_pda_is_applying_remote_achievement)
            .def("IsApplyingRemoteInfo",        &lua_pda_is_applying_remote_info)
            .def("SendRouteOpened",             &lua_pda_send_route_opened)
            .def("SendEncyclopediaUnlocked",    &lua_pda_send_encyclopedia_unlocked)
            .def("BlockInfoPortion",            &lua_pda_block_info_portion)
            .def("SendStatIncrement",           &lua_pda_send_stat_increment)
            .def("SendStatIncrementAll",        &lua_pda_send_stat_increment_all)
            .def("SendRankingRequest",          &lua_pda_send_ranking_request)
            .def("SendRankingResponse",         &lua_pda_send_ranking_response)
            .def("SendPdaInfo",                 &lua_pda_send_info)
            .def("SendPdaStashReveal",          &lua_pda_send_stash_reveal),

        // ── XrrMcm() — host-authored MCM settings ────────────────────
        class_<XrrMcmFacade>("XrrMcmType")
            .def("AuthoritySetBool",   &lua_mcm_authority_set_bool)
            .def("AuthoritySetNumber", &lua_mcm_authority_set_number)
            .def("AuthoritySetString", &lua_mcm_authority_set_string)
            .def("AuthorityRemove",    &lua_mcm_authority_remove)
            .def("AuthorityFlush",     &lua_mcm_authority_flush)
            .def("OverlayTag",         &lua_mcm_overlay_tag)
            .def("OverlayBool",        &lua_mcm_overlay_bool)
            .def("OverlayNumber",      &lua_mcm_overlay_number)
            .def("OverlayString",      &lua_mcm_overlay_string),

        // ── Global accessors ─────────────────────────────────────────
        def("XrrNet",     &lua_XrrNet),
        def("XrrPlayers", &lua_XrrPlayers),
        def("XrrMirrors", &lua_XrrMirrors),
        def("XrrAlife",   &lua_XrrAlife),
        def("XrrWorld",   &lua_XrrWorld),
        def("XrrMcm",     &lua_XrrMcm),
        def("XrrPda",     &lua_XrrPda),
        // xrr_release_direct is the ungated alias, for peer-local entities.
        def("xrr_force_destroy_object",       &lua_gated_force_destroy_object),
        def("xrr_release_entity",             &lua_gated_release_entity),
        def("xrr_release_direct",             &xrr_release_entity),
        def("xrr_is_host_owned",              &xrr_is_host_owned_entity),
        def("xrr_set_news_sound",             &xrr_set_news_sound),
        def("xrr_pending_npc_lock_host_id",   &xrr_pending_npc_lock_host_id),
        def("xrr_spawn_actor_item",           &xrr_spawn_section_into_actor)
    ];

    // Outside the module block: luabind's def() cannot carry a raw
    // lua_CFunction, and this one needs varargs + multret.
    lua_register(L, "xrr_without_news_broadcast", &lua_without_news_broadcast);
}
