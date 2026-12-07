#include "stdafx.h"
#include "pch_script.h"
#include <charconv>
#include "xrr_net_manager.h"
#include "xrr_info_filter.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_item_wire.h"
#include "../player/xrr_player_manager.h"
#include "../player/xrr_player_sync.h"
#include "../player/xrr_peer_avatar.h"
#include "../player/xrr_peer_proxy.h"
#include "Level.h"
#include "Actor.h"
#include "InventoryOwner.h"
#include "../sync/xrr_teleport_sync.h"
#include "../sync/xrr_npc_info_sync.h"
#include "../sync/xrr_container_sync.h"
#include "../sync/xrr_container_intent.h"
#include "../sync/xrr_possession.h"
#include "../sync/xrr_mcm_sync.h"
#include "../sync/xrr_pda_sync.h"
#include "../sync/xrr_npc_lock.h"
#include "../sync/xrr_mutant_loot_sync.h"
#include "xrr_rpc_player_sync.h"
#include "xrr_rpc_join.h"
#include "xrr_net_level_change.h"
#include "xrr_world_entry.h"
#include "xrr_rpc_pda.h"
#include "xrr_rpc_world.h"
#include "xrr_time_authority.h"
#include "../sync/xrr_entity_release.h"
#include "../sync/xrr_send_to_peer.h"
#include "../player/xrr_player_roster.h"
#include "../sync/xrr_chat.h"
#include "../sync/xrr_rename_sync.h"
#include "../sync/xrr_achievement_sync.h"
#include "../sync/xrr_route_sync.h"
#include "../sync/xrr_encyclopedia_sync.h"
#include "../sync/xrr_disguise_sync.h"
#include "../sync/xrr_alife_send.h"
#include "xrr_item_intent_send.h"
#include "../sync/xrr_peer_report.h"
#include "../sync/xrr_item_facts_host.h"
#include "../sync/xrr_item_facts.h"
#include "../sync/xrr_world_seed.h"
#include "../sync/xrr_item_se_data.h"
#include "../sync/xrr_world_mdata.h"
#include "../sync/xrr_squad_sync.h"
#include "../sync/xrr_news_i18n.h"
#include "../sync/xrr_wounded.h"
#include "../sync/xrr_relation_sync.h"
#include "ai_space.h"
#include "level_graph.h"
#include "game_level_cross_table.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife.h"
#include <iterator>

void xrr_set_news_sound(LPCSTR sound);
void xrr_tick_wnd_script_register(lua_State* L);

using namespace luabind;

// Locale-portable text: the host packs while its translation journal is fresh,
// the peer unpacks at display time. Unmarked input passes through.
static const char* XRR_I18N_PFX = "XRRI18N1:";

static XrrNetManager* manager() { return XrrNetManager::instance(); }

// XrrNet
static XrrNetManager* lua_XrrNet() { return manager(); }

static bool   lua_IsListening(XrrNetManager* mgr)  { return mgr->is_listening(); }
static bool   lua_IsConnected(XrrNetManager* mgr)   { return mgr->is_connected_to_host(); }
static bool   lua_WillHost(XrrNetManager* mgr)      { return mgr->will_host(); }

static const char* lua_net_pack_i18n_text(XrrNetManager*, pcstr text)
{
    static xr_string out;
    xr_vector<XrrNewsPart> parts;
    XrrNewsI18n::decompile(text ? text : "", parts);
    XrrWriter writer;
    XrrNewsI18n::write_parts(writer, parts);
    out = XRR_I18N_PFX;
    char hx[3];
    for (const u8 byte_value : writer.buf)
    {
        std::snprintf(hx, sizeof(hx), "%02x", byte_value);
        out += hx;
    }
    return out.c_str();
}

static int xrr_hex_nibble(char character)
{
    if (character >= '0' && character <= '9') return character - '0';
    if (character >= 'a' && character <= 'f') return character - 'a' + 10;
    if (character >= 'A' && character <= 'F') return character - 'A' + 10;
    return -1;
}

static const char* lua_net_unpack_i18n_text(XrrNetManager*, pcstr blob)
{
    static xr_string out;
    out = blob ? blob : "";
    const size_t pfx = std::strlen(XRR_I18N_PFX);
    if (out.size() < pfx || 0 != std::strncmp(out.c_str(), XRR_I18N_PFX, pfx))
        return out.c_str();

    xr_vector<u8> bytes;
    bytes.reserve((out.size() - pfx) / 2);
    for (size_t i = pfx; i + 1 < out.size(); i += 2)
    {
        const int hi = xrr_hex_nibble(out[i]);
        const int lo = xrr_hex_nibble(out[i + 1]);
        if (hi < 0 || lo < 0) return out.c_str();
        bytes.push_back(static_cast<u8>((hi << 4) | lo));
    }
    XrrReader rd(bytes.data(), bytes.size());
    xr_vector<XrrNewsPart> parts;
    if (!XrrNewsI18n::read_parts(rd, parts))
        return out.c_str();
    out = XrrNewsI18n::rebuild(parts);
    return out.c_str();
}

// u64 reaches Lua as a decimal string: lua_Number truncates at 53 bits. The
// static buf is safe because luabind copies it before returning.
static const char* lua_GetMySNETID(XrrNetManager* mgr)
{
    static char buf[32];
    snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(mgr->get_my_snetid()));
    return buf;
}

// Stateless: luabind needs a distinct C++ type per Lua class.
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

// Out-of-range sentinel: host_id is a u16 widened to u32, never 0xFFFFFFFF.
static constexpr u32 INVALID_HOST_ID = 0xFFFFFFFFu;

// Heading sentinel for "no look direction"; keeps the luabind arity at 9.
static constexpr float XRR_TP_NO_DIR = 9.0e9f;

static XrrPlayersFacade* lua_XrrPlayers() { return &s_players; }
static XrrMirrorsFacade* lua_XrrMirrors() { return &s_mirrors; }
static XrrAlifeFacade*   lua_XrrAlife()   { return &s_alife; }
static XrrWorldFacade*   lua_XrrWorld()   { return &s_world; }
static XrrMcmFacade*     lua_XrrMcm()     { return &s_mcm; }
static XrrPdaFacade*     lua_XrrPda()     { return &s_pda; }

// XrrMcm
static void   lua_mcm_authority_set_bool  (XrrMcmFacade*, pcstr path, bool value)
                                                  { XrrMcmSync::set_bool(path, value); }
static void   lua_mcm_authority_set_number(XrrMcmFacade*, pcstr path, double value)
                                                  { XrrMcmSync::set_number(path, value); }
static void   lua_mcm_authority_set_string(XrrMcmFacade*, pcstr path, pcstr value)
                                                  { XrrMcmSync::set_string(path, value); }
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

// XrrPda
static void   lua_pda_send_achievement_earned(XrrPdaFacade*, pcstr name)
                                                  { XrrAchievementSync::send_earned(name); }
static bool   lua_pda_is_applying_remote_achievement(XrrPdaFacade*)
                                                  { return XrrAchievementSync::applying_remote(); }

static bool   lua_pda_is_applying_remote_info(XrrPdaFacade*)
                                                  { return xrr_applying_remote_info_portion(); }

static void   lua_pda_send_route_opened(XrrPdaFacade*, pcstr map1, pcstr map2, bool no_msg)
                                                  { XrrRouteSync::send_opened(map1, map2, no_msg); }

static void   lua_pda_send_encyclopedia_unlocked(XrrPdaFacade*, pcstr section)
                                                  { XrrEncyclopediaSync::send_unlocked(section); }

// No caller in our own scripts: the hook a per-mod patch uses to suppress an info portion.
static void   lua_pda_block_info_portion(XrrPdaFacade*, pcstr name)
                                                  { xrr::infofilter::block(name); }

static bool   lua_pda_is_local_info_portion(XrrPdaFacade*, pcstr name)
                                                  { return xrr::infofilter::is_local(name); }

static void lua_pda_send_stat_increment(XrrPdaFacade*, pcstr netid_str, pcstr key, u8 count, s16 rank, s16 rep)
{ if (XrrHost* host = xrr_host()) xrr_pda_send_stat_increment(*host, xrr_str_to_u64(netid_str), key, count, rank, rep); }

// Published mod API; no caller in our own scripts. target 0 = everyone.
static void lua_pda_send_stat_increment_all(XrrPdaFacade*, pcstr key, u8 count, s16 rank, s16 rep)
{ if (XrrHost* host = xrr_host()) xrr_pda_send_stat_increment(*host, 0, key, count, rank, rep); }

static void lua_pda_send_ranking_request(XrrPdaFacade*, u32 actor_rank)
{ if (XrrPeer* peer = xrr_peer()) xrr_pda_send_ranking_request(*peer, actor_rank); }

static void lua_pda_send_ranking_response(XrrPdaFacade*, u32 conn, pcstr blob, u32 blob_len)
{ xrr_pda_send_ranking_response(conn, blob ? blob : "", blob_len); }

static void lua_pda_send_stash_reveal(XrrPdaFacade*, u32 box_id, pcstr hint)
{ if (XrrPeer* peer = xrr_peer()) xrr_pda_send_stash_reveal(*peer, box_id, hint); }

// family: "object" | "npc" | "stash" — see XrrPdaSync::SpotFamily. Both machines register.
static void lua_pda_register_map_spot(XrrPdaFacade*, pcstr spot_type, pcstr family)
{
    using XrrPdaSync::SpotFamily;
    SpotFamily fam;
    if      (family && 0 == xr_strcmp(family, "object")) fam = SpotFamily::Object;
    else if (family && 0 == xr_strcmp(family, "npc"))    fam = SpotFamily::Npc;
    else if (family && 0 == xr_strcmp(family, "stash"))  fam = SpotFamily::Stash;
    else
    {
        Msg("![xrRazom][PDA] RegisterMapSpot '%s': unknown family '%s' — ignored",
            spot_type ? spot_type : "", family ? family : "");
        return;
    }
    XrrPdaSync::register_spot_type(spot_type, fam);
}

// XrrPlayers
static bool lua_players_is_dummy(XrrPlayersFacade*, u32 id)
{ return manager()->dummies().is_dummy(static_cast<u16>(id)); }

static const char* lua_players_dummy_peer_netid(XrrPlayersFacade*, u32 host_id)
{
    static char buf[32];
    snprintf(buf, sizeof(buf), "%llu",
             static_cast<unsigned long long>(manager()->dummies().peer_netid(host_id)));
    return buf;
}

// The player's own mstate_real as it last arrived: IsMoveState's word for an avatar. 0 if not one.
static u32 lua_players_avatar_move_state(XrrPlayersFacade*, u32 id)
{
    if (!g_pGameLevel) return 0;
    const CXrrPeerAvatar* avatar = smart_cast<CXrrPeerAvatar*>(Level().Objects.net_Find(static_cast<u16>(id)));
    return avatar ? avatar->xrr_wire_mstate() : 0;
}

static int lua_players_peer_avatar_id(XrrPlayersFacade*, pcstr netid_str)
{
    const u16 id = manager()->dummies().avatar_id(xrr_str_to_u64(netid_str));
    return id != u16(-1) ? static_cast<int>(id) : -1;
}

// Host: the connected player's nick (the PeerDb key, any case); "" when unknown.
// Unlike GetPeerNicknameAt it needs no live avatar.
static const char* lua_players_peer_nick_by_netid(XrrPlayersFacade*, pcstr netid_str)
{
    static xr_string nick;
    nick = manager()->get_player_manager()->peer_nickname(xrr_str_to_u64(netid_str));
    return nick.c_str();
}

static const char* lua_players_peer_nick_by_conn(XrrPlayersFacade*, u32 conn)
{
    static xr_string nick;
    nick = manager()->get_player_manager()->peer_nickname_by_conn(static_cast<HSteamNetConnection>(conn));
    return nick.c_str();
}

// "0" when the connection names no peer.
static const char* lua_players_peer_netid_by_conn(XrrPlayersFacade*, u32 conn)
{
    static char buf[32];
    const u64 netid = manager()->get_player_manager()->netid_by_conn(static_cast<HSteamNetConnection>(conn));
    snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(netid));
    return buf;
}

void  xrr_hit_scale_declare(pcstr key, float factor);
float xrr_hit_scale_relayed(pcstr key);

// No-op outside a peer's own mirror hit.
static void lua_players_declare_hit_scale(XrrPlayersFacade*, pcstr key, float factor)
{ xrr_hit_scale_declare(key, factor); }

// 1.0 outside a relayed peer hit, and for a consumer that declared nothing.
static float lua_players_relayed_hit_scale(XrrPlayersFacade*, pcstr key)
{ return xrr_hit_scale_relayed(key); }

static bool lua_players_has_peer_data(XrrPlayersFacade*, pcstr nickname)
{ return manager()->has_peer_data_lua(nickname); }

static bool lua_players_any_peer_beyond(XrrPlayersFacade*, float radius)
{ return manager()->any_peer_proxy_beyond(radius); }

// ids() is an unordered_set: an index names a peer only within one pass.
static u32 lua_players_peer_count(XrrPlayersFacade*)
{
    return static_cast<u32>(manager()->dummies().ids().size());
}

static u32 lua_players_peer_host_id_at(XrrPlayersFacade*, u32 idx_1based)
{
    const auto& ids = manager()->dummies().ids();
    if (idx_1based == 0 || idx_1based > ids.size()) return INVALID_HOST_ID;
    auto it = ids.begin();
    std::advance(it, idx_1based - 1);
    return *it;
}

// 0 on the host itself, so its own list stays guests-only.
static bool lua_players_is_peer_host_at(XrrPlayersFacade* players, u32 idx_1based)
{
    const u32 host_avatar = xrr_proxy_host_avatar_host_id(manager());
    if (host_avatar == 0) return false;
    return lua_players_peer_host_id_at(players, idx_1based) == host_avatar;
}

// ARGB of this player's palette colour; solo and the host are index 0. 0 until the
// host's roster arrives.
static u32 lua_players_my_color(XrrPlayersFacade*)
{
    const bool peer = manager()->is_session_active() && !manager()->is_host();
    return xrr_player_color(peer ? manager()->get_my_snetid() : 0);
}

static const char* lua_players_peer_netid_at(XrrPlayersFacade* players, u32 idx_1based)
{
    static char buf[32];
    const u32 host_id = lua_players_peer_host_id_at(players, idx_1based);
    if (host_id == INVALID_HOST_ID) { buf[0] = '\0'; return buf; }
    snprintf(buf, sizeof(buf), "%llu",
             static_cast<unsigned long long>(manager()->dummies().peer_netid(host_id)));
    return buf;
}

static u32 lua_players_peer_local_id_at(XrrPlayersFacade* players, u32 idx_1based)
{
    const u32 host_id = lua_players_peer_host_id_at(players, idx_1based);
    if (host_id == INVALID_HOST_ID) return 0;
    const u64 netid = manager()->dummies().peer_netid(host_id);
    if (netid == 0) return 0;
    const u16 id = manager()->dummies().avatar_id(netid);
    return (id == u16(-1)) ? 0 : static_cast<u32>(id);
}

static u32 lua_players_peer_local_id_by_conn(XrrPlayersFacade*, u32 conn)
{
    const u64 netid = manager()->get_player_manager()->netid_by_conn(static_cast<HSteamNetConnection>(conn));
    if (netid == 0) return 0;
    const u16 id = manager()->dummies().avatar_id(netid);
    return (id == u16(-1)) ? 0 : static_cast<u32>(id);
}

// A peer's set persists in the host's PeerDb; a host-side set is session-local
// scratch, as the host's own persistent state belongs in the actor pstor.
static void lua_players_set_peer_var(XrrPlayersFacade*, pcstr key, pcstr value)
{
    if (!key || !key[0] || xr_strlen(key) > XRR_PEER_VAR_KEY_MAX)
    {
        Msg("![xrRazom][PeerVar] SetPeerVar: bad key");
        return;
    }
    if (value && xr_strlen(value) > XRR_PEER_VAR_VALUE_MAX)
    {
        Msg("![xrRazom][PeerVar] SetPeerVar('%s'): value over %u bytes — refused", key,
            XRR_PEER_VAR_VALUE_MAX);
        return;
    }
    XrrPeer* const peer = xrr_peer();
    const bool erase   = !value || !value[0];
    if (peer && !erase && !xrr_local_peer_var_fits(key))
    {
        Msg("![xrRazom][PeerVar] SetPeerVar('%s'): %u vars already set — refused", key,
            XRR_PEER_VAR_COUNT_MAX);
        return;
    }
    xrr_local_peer_var_store(key, value ? value : "");
    if (peer)
        xrr_send_peer_var_set(*peer, key, value ? value : "");
}

static pcstr lua_players_get_peer_var(XrrPlayersFacade*, pcstr key)
{
    return xrr_local_peer_var(key);   // luabind copies before the next mutation
}

static pcstr lua_players_get_peer_var_of(XrrPlayersFacade*, pcstr nickname, pcstr key)
{
    XrrNetManager* mgr = manager();
    if (!mgr->is_host() || !nickname || !key || !key[0]) return "";
    const PeerPlayerData* pd = mgr->peer_db().find(nickname);
    if (!pd) return "";
    auto it = pd->vars.find(key);
    return (it != pd->vars.end()) ? it->second.c_str() : "";
}

static bool lua_players_set_peer_var_of(XrrPlayersFacade*, pcstr nickname, pcstr key, pcstr value)
{
    XrrHost* const host = xrr_host();
    if (!host)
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
    PeerPlayerData* pd = host->net.peer_db().find(nickname);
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
        xrr_send_peer_var_push(*host, pd->netid, key, empty ? "" : value);
    return true;
}

static bool lua_players_proxy_safemode(XrrPlayersFacade*, u32 id)
{
    if (!g_pGameLevel) return false;
    CObject* obj = Level().Objects.net_Find(static_cast<u16>(id));
    auto* actor = smart_cast<CActor*>(obj);
    return actor && actor->is_safemode();
}

// A strapped avatar keeps the slung weapon as its active item, so active_item()
// alone misreports a weapon in hand.
static bool lua_players_proxy_strapped(XrrPlayersFacade*, u32 id)
{
    if (!g_pGameLevel) return false;
    CObject* obj = Level().Objects.net_Find(static_cast<u16>(id));
    auto* avatar = smart_cast<CXrrPeerAvatar*>(obj);
    return avatar && avatar->xrr_weapon_strapped();
}

static void lua_players_send_give_item(XrrPlayersFacade*, pcstr target_netid_str,
                                       u32 item_id)
{
    const u64 target = xrr_str_to_u64(target_netid_str);
    const u16 id     = static_cast<u16>(item_id);
    if (XrrHost* host = xrr_host())
        xrr_host_item_intent_give(*host, target, id);
    else if (XrrPeer* peer = xrr_peer())
        xrr_peer_item_intent_give(*peer, target, id);
}

static void lua_players_send_gift_section(XrrPlayersFacade*, pcstr target_netid_str,
                                          pcstr section, float condition)
{
    if (XrrHost* host = xrr_host())
        xrr_item_intent_gift_section(*host, xrr_str_to_u64(target_netid_str),
                                     section ? section : "", condition);
}

static u32 lua_players_send_money(XrrPlayersFacade*, pcstr target_netid_str, u32 amount)
{
    return xrr_player_send_money_transfer(xrr_str_to_u64(target_netid_str), amount);
}

// Host only, living players only. "" = none in range, "host" = the host actor, else the
// peer's netid string.
static const char* lua_players_nearest_in_range_xz(XrrPlayersFacade*, float x, float z,
                                                   float max_dist)
{
    static char buf[32];
    buf[0] = '\0';
    XrrNetManager* mgr = manager();
    if (!mgr || !mgr->is_host() || !g_pGameLevel) return buf;

    const float max_sq = max_dist * max_dist;
    float best_sq    = max_sq;
    bool  found      = false;
    bool  best_host  = false;
    u64   best_netid = 0;
    auto consider = [&](const Fvector& pos, bool is_host, u64 netid) {
        const float dx = pos.x - x, dz = pos.z - z;
        const float d2 = dx * dx + dz * dz;
        if (d2 <= best_sq) { best_sq = d2; found = true; best_host = is_host; best_netid = netid; }
    };

    CActor* actor = Actor();
    if (actor && actor->g_Alive())
        consider(actor->Position(), true, 0);

    for (u32 hid : mgr->dummies().ids())
    {
        CEntityAlive* ea = smart_cast<CEntityAlive*>(Level().Objects.net_Find(static_cast<u16>(hid)));
        if (!ea || !ea->g_Alive()) continue;
        consider(ea->Position(), false, mgr->dummies().peer_netid(hid));
    }

    if (!found) return buf;
    if (best_host) { xr_strcpy(buf, sizeof(buf), "host"); return buf; }
    snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(best_netid));
    return buf;
}

static bool lua_players_any_inside(XrrPlayersFacade*, u32 zone_id)
{ return xrr_players_any_inside(static_cast<u16>(zone_id)); }

static bool lua_players_all_inside(XrrPlayersFacade*, u32 zone_id)
{ return xrr_players_all_inside(static_cast<u16>(zone_id)); }

static float lua_players_nearest_dist_sqr(XrrPlayersFacade*, float x, float y, float z)
{ return xrr_players_nearest_dist_sq(Fvector().set(x, y, z)); }

// target: null/"" = every other player, "host" = the host, otherwise a netid string.
static bool lua_players_send_script_event(XrrPlayersFacade*, pcstr target, pcstr name, pcstr args)
{
    if (!target || !*target)
        return xrr_script_event_send(0, 0, name, args);
    if (0 == xr_strcmp(target, "host"))
        return xrr_script_event_send(1, 0, name, args);

    const u64 netid = xrr_str_to_u64(target);
    if (netid == 0)
    {
        Msg("![xrRazom][evt] refused: target '%s' is not a netid", target);
        return false;
    }
    return xrr_script_event_send(2, netid, name, args);
}

static pcstr lua_players_get_peer_faction(XrrPlayersFacade*, pcstr nickname)
{
    const PeerPlayerData* pd = manager()->peer_db().find(nickname);
    return (pd && !pd->faction.empty()) ? pd->faction.c_str() : "";
}

// The avatar entity, not PeerDb: PeerDb exists on the host only.
static CEntityAlive* resolve_dummy_at_index(XrrPlayersFacade* players, u32 idx_1based)
{
    const u32 host_id = lua_players_peer_host_id_at(players, idx_1based);
    if (host_id == INVALID_HOST_ID || !g_pGameLevel) return nullptr;
    // The avatar wears the host's id on every machine.
    return smart_cast<CEntityAlive*>(Level().Objects.net_Find(static_cast<u16>(host_id)));
}

static const char* lua_players_get_peer_nickname_at(XrrPlayersFacade* players, u32 idx_1based)
{
    static char buf[64];
    buf[0] = '\0';
    CEntityAlive* avatar = resolve_dummy_at_index(players, idx_1based);
    if (!avatar) return buf;
    CInventoryOwner* inv = smart_cast<CInventoryOwner*>(avatar);
    if (!inv) return buf;
    LPCSTR name = inv->Name();
    if (name && name[0])
        strncpy_s(buf, sizeof(buf), name, _TRUNCATE);
    return buf;
}

static float lua_players_get_peer_health_at(XrrPlayersFacade* players, u32 idx_1based)
{
    CEntityAlive* avatar = resolve_dummy_at_index(players, idx_1based);
    return (avatar && avatar->g_Alive()) ? avatar->GetfHealth() : 0.f;
}

static bool lua_players_is_peer_wounded_at(XrrPlayersFacade* players, u32 idx_1based)
{
    const u32 host_id = lua_players_peer_host_id_at(players, idx_1based);
    if (host_id == INVALID_HOST_ID) return false;
    const u64 netid = manager()->dummies().peer_netid(host_id);
    return netid != 0 && xrr_wounded_is_netid(netid);
}

// Lua numbers cannot represent every netid or episode. Parse the entire decimal string.
static bool parse_rescue_id(pcstr text, u64& id)
{
    if (!text || !*text) return false;
    const char* end = text + strlen(text);
    const auto parsed = std::from_chars(text, end, id);
    return parsed.ec == std::errc{} && parsed.ptr == end && id != 0;
}

static bool rescue_target(pcstr text, u64& target)
{
    target = 0;
    return (text && xr_strcmp(text, "local") == 0) || parse_rescue_id(text, target);
}

static pcstr lua_players_wounded_episode(XrrPlayersFacade*, pcstr player)
{
    static char buf[32];
    u64 target;
    const u64 episode = rescue_target(player, target) ? xrr_wounded_episode(target) : 0;
    if (!episode) return "";
    snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(episode));
    return buf;
}

static bool lua_players_script_rescue(XrrPlayersFacade*, pcstr player, pcstr token, pcstr name)
{
    u64 target, episode;
    return rescue_target(player, target) && parse_rescue_id(token, episode) &&
        xrr_wounded_script_rescue(target, episode, name);
}

static u32 lua_players_rescue_hold_ms(XrrPlayersFacade*) { return xrr_wounded_rescue_hold_ms(); }

static bool lua_players_is_local_wounded(XrrPlayersFacade*) { return xrr_wounded_local(); }
static bool lua_players_rescue_key_down(XrrPlayersFacade*)  { return xrr_wounded_rescue_key_down(); }
static void lua_players_rescue_key_up(XrrPlayersFacade*)    { xrr_wounded_rescue_key_up(); }
static bool lua_players_rescue_enabled(XrrPlayersFacade*)   { return xrr_wounded_rule_rescue(); }
static bool lua_players_rescue_needs_medkit(XrrPlayersFacade*) { return xrr_wounded_rule_medkit(); }

static const char* lua_players_get_peer_outfit_at(XrrPlayersFacade* players, u32 idx_1based)
{
    static char buf[64];
    buf[0] = '\0';
    const u32 host_id = lua_players_peer_host_id_at(players, idx_1based);
    if (host_id == INVALID_HOST_ID) return buf;
    const u64 netid = manager()->dummies().peer_netid(host_id);
    if (netid == 0) return buf;
    xr_string sec = manager()->dummies().armor(netid);
    if (!sec.empty())
        strncpy_s(buf, sizeof(buf), sec.c_str(), _TRUNCATE);
    return buf;
}

// Peers have no PeerDb; the netid-keyed community survives the avatar going
// offline during a transition.
static const char* lua_players_get_peer_faction_at(XrrPlayersFacade* players, u32 idx_1based)
{
    static char buf[64];
    buf[0] = '\0';
    const u32 host_id = lua_players_peer_host_id_at(players, idx_1based);
    if (host_id == INVALID_HOST_ID) return buf;
    const u64 netid = manager()->dummies().peer_netid(host_id);
    if (netid == 0) return buf;

    if (manager()->is_host())
    {
        const xr_string nick = manager()->get_player_manager()->peer_nickname(netid);
        const PeerPlayerData* pd = nick.empty() ? nullptr : manager()->peer_db().find(nick.c_str());
        if (pd && !pd->faction.empty())
            strncpy_s(buf, sizeof(buf), pd->faction.c_str(), _TRUNCATE);
        return buf;
    }

    xr_string comm = manager()->dummies().community(netid);
    if (!comm.empty())
        strncpy_s(buf, sizeof(buf), comm.c_str(), _TRUNCATE);
    return buf;
}

static void lua_players_send_load_level(XrrPlayersFacade*, pcstr netid_str, pcstr level,
    u32 lvid, u32 gvid, float x, float y, float z, pcstr faction)
{
    u64 id = xrr_str_to_u64(netid_str);
    xr_string nick = manager()->get_player_manager()->peer_nickname(id);
    // Non-const: send_load_level re-keys the inventory onto freshly minted ids.
    PeerPlayerData* pd = nick.empty() ? nullptr : manager()->peer_db().find(nick.c_str());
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

    // The returning peer's fresh actor has nothing to reconcile away.
    if (XrrHost* host = xrr_host())
        xrr_level_send_load_level(*host, id, level, lvid, gvid, x, y, z, /*yaw=*/0.f, faction,
                                  /*with_cut=*/true, pd,
                                  XRR_LOAD_TRANSITION, pd ? pd->health : 1.f);
}

static void lua_players_send_show_start(XrrPlayersFacade*, pcstr netid_str, pcstr level,
    u32 lvid, u32 gvid, float x, float y, float z, u8 game_mode_flags, u8 eco_tier)
{
    if (XrrHost* host = xrr_host())
        xrr_level_send_show_start(*host, xrr_str_to_u64(netid_str), level, lvid, gvid, x, y, z,
                                  game_mode_flags, eco_tier);
}

static void lua_players_send_peer_anim(XrrPlayersFacade*, pcstr motion, float duration, pcstr sound)
{ xrr_player_send_anim(manager(), motion, duration, sound); }

static void lua_players_send_peer_anim_item(XrrPlayersFacade*, pcstr motion, float duration, pcstr sound, pcstr item)
{ xrr_player_send_anim_item(manager(), motion, duration, sound, item); }

static void lua_players_send_peer_anim_loop_item(XrrPlayersFacade*, pcstr motion, float duration, pcstr sound, pcstr item)
{ xrr_player_send_anim_loop_item(manager(), motion, duration, sound, item); }

// edge: 0 = enter, 1 = confirm, 2 = exit (XrrGestureEdge).
static void lua_players_send_peer_gesture(XrrPlayersFacade*, pcstr base, u32 edge)
{
    if (!base || !base[0] || edge > u32(XrrGestureEdge::Exit))
    {
        Msg("![xrRazom][peer-anim] SendPeerGesture('%s', %u) rejected", base ? base : "", edge);
        return;
    }
    xrr_player_send_phased(manager(), base, XrrGestureEdge(edge));
    xrr_player_local_gesture_edge(base, xrr_phased_flags(XrrGestureEdge(edge)));
}

static void lua_players_note_vetoed_use(XrrPlayersFacade*, pcstr section)
{ xrr_player_note_vetoed_use(section); }

static void lua_players_set_worn_light(XrrPlayersFacade*, u16 item_id)
{ xrr_player_set_worn_light(item_id); }

// items_str is "section:count,..."; section names carry no ':' or ','.
static void lua_players_send_character_select(XrrPlayersFacade*, pcstr faction,
                                              u32 money, pcstr items_str)
{
    xr_vector<PeerInventoryItem> items;
    for (const char* cursor = (items_str ? items_str : ""); *cursor; )
    {
        const char* comma = strchr(cursor, ',');
        const char* end   = comma ? comma : (cursor + xr_strlen(cursor));
        const char* colon = static_cast<const char*>(memchr(cursor, ':', end - cursor));
        if (colon && colon > cursor)
        {
            PeerInventoryItem it;
            it.section.assign(cursor, colon - cursor);
            int cnt = atoi(colon + 1);
            it.count = (cnt > 0) ? static_cast<u16>(cnt) : u16(1);
            items.push_back(std::move(it));
        }
        if (!comma) break;
        cursor = comma + 1;
    }
    if (XrrPeer* peer = xrr_peer())
        xrr_join_send_character_select(*peer, faction ? faction : "stalker", money, items);
}

static void lua_players_send_load_last_save_req(XrrPlayersFacade*)
{ manager()->send_peer_load_last_save_request(); }

static void lua_players_send_transition_pending(XrrPlayersFacade*)
{ xrr_join_notify_transition_pending(); }

static void lua_players_force_send_inventory(XrrPlayersFacade*)
{
    if (XrrPeer* peer = xrr_peer())
        xrr_player_inventory_send_now(*peer);
}

static void lua_net_resync_difficulty(XrrNetManager*)
{ xrr_join_resync_difficulty(); }

// The actor is already live while this holds, but its inventory still reads empty.
static bool lua_net_join_settling(XrrNetManager* mgr)
{ return mgr && (xrr_world_entry().behind_load_screen() || mgr->pending_restore().has_pending()); }

static bool        lua_net_consume_auto_rejoin(XrrNetManager*)   { return xrr_world_entry().consume_pending_auto_rejoin(); }
static bool        lua_net_consume_show_connecting(XrrNetManager*) { return xrr_world_entry().consume_show_connecting(); }
static const char* lua_net_pending_join_faction(XrrNetManager*)  { return xrr_world_entry().pending_faction(); }
static u8          lua_net_host_eco_tier(XrrNetManager*)         { return xrr_world_entry().host_eco_tier(); }

static void lua_players_send_chat(XrrPlayersFacade*, pcstr text)
{ xrr_chat_send(text ? text : ""); }

static void lua_players_set_chat_input_open(XrrPlayersFacade*, bool open)
{ xrr_chat_set_input_open(open); }

static void lua_players_report_disguise(XrrPlayersFacade*, pcstr community, bool is_disguised)
{ xrr_send_peer_disguise_report(community ? community : "", is_disguised); }

static void lua_players_report_faction_change(XrrPlayersFacade*, pcstr community)
{ xrr_send_peer_faction_change(community ? community : ""); }

static void lua_players_report_disguise_input(XrrPlayersFacade*, u32 item_factor, u32 spike)
{ xrr_send_peer_disguise_input(static_cast<u8>(item_factor), static_cast<u8>(spike)); }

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

static u32 lua_players_disguise_suspicion(XrrPlayersFacade*)
{ return xrr_peer_disguise_suspicion(); }

static void lua_players_broadcast_my_disguise(XrrPlayersFacade*, pcstr community)
{ xrr_send_my_disguise(community ? community : ""); }

// XrrMirrors
// CompanionCount() snapshots the roster that CompanionIdAt(0..count-1) indexes.
static u32 lua_mirrors_companion_count(XrrMirrorsFacade*)
{ return XrrNpcInfoSync::companion_count(); }

static u32 lua_mirrors_companion_id_at(XrrMirrorsFacade*, u32 index)
{ return XrrNpcInfoSync::companion_id_at(index); }

static u32 lua_mirrors_companion_known_count(XrrMirrorsFacade*)
{ return XrrNpcInfoSync::companion_known_count(); }

// XrrAlife
static void lua_alife_request_despawn(XrrAlifeFacade*, u16 se_id)
{ if (XrrPeer* peer = xrr_peer()) xrr_world_request_entity_despawn(*peer, se_id); }

// Ids are shared, so this answers presence only (0xFFFF = absent).
static u16 lua_alife_local_item_by_host(XrrAlifeFacade*, u32 host_id)
{
    if (host_id > 0xFFFF || !g_pGameLevel) return u16(-1);
    const u16 id = static_cast<u16>(host_id);
    if (Level().Objects.net_Find(id)) return id;
    const CALifeSimulator* alife = ai().get_alife();
    if (alife && alife->objects().object(id, true)) return id;
    return u16(-1);
}

// 0 = not a stash anchor.
static u32 lua_alife_stash_host_id(XrrAlifeFacade*, u32 id)
{ return XrrPdaSync::is_stash_anchor(static_cast<u16>(id)) ? id : 0; }

// 0xFFFF when not a registry squad. Stamps a task-ref time that keeps the beacon alive.
static u16 lua_alife_squad_anchor(XrrAlifeFacade*, u32 host_id)
{ return XrrSquadSync::anchor_for_host_id(host_id); }

static bool lua_alife_host_id_is_squad(XrrAlifeFacade*, u32 host_id)
{ return XrrSquadSync::host_id_is_squad(host_id); }

static bool lua_alife_is_tracked_squad(XrrAlifeFacade*, u16 squad_id)
{ return XrrSquadSync::is_tracked_squad(squad_id); }

// A saved shadow resurrects outside the dedup registry. In C++ because Lua's
// can_switch_online is missing on several server classes.
// 65535 on failure.
static u16 lua_alife_create_shadow(XrrAlifeFacade*, pcstr section, const Fvector& pos, u32 lvid, u16 gvid)
{
    return xrr_create_task_shadow(section, pos, lvid, gvid);
}

// Lua has no setter for an OFFLINE item's condition or ammo count. Condition is
// only the entity half: the client blob and bind_item's table override it, and
// the Lua caller writes those.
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
    snap.stated_mask = field;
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

// A Lua nil title / descr arrives as NULL; the sender coalesces it to "".
static void lua_alife_send_get_task(XrrAlifeFacade*, pcstr task, u32 giver_id, u16 stage,
                                    u32 target_id, pcstr title, pcstr descr)
{ if (XrrHost* host = xrr_host()) xrr_pda_send_task_update(*host, task, giver_id, stage, target_id, title, descr); }

static void lua_alife_send_task_enemy_spot(XrrAlifeFacade*, pcstr task_id, bool show, u32 squad_srv_id)
{ if (XrrHost* host = xrr_host()) xrr_pda_send_task_enemy_spot(*host, task_id, show, squad_srv_id); }

static void lua_alife_send_forced_task_state(XrrAlifeFacade*, pcstr task_id, u8 state)
{ xrr_pda_send_forced_task_state(manager(), task_id, state); }

static void lua_alife_set_peer_dialog_active(XrrAlifeFacade*, bool on)
{ xrr_set_peer_dialog_active(on); }

static void lua_alife_set_npc_flags(XrrAlifeFacade*, u16 npc_id, bool talkable, bool trader)
{ if (XrrHost* host = xrr_host()) xrr_npc_flags_set(*host, npc_id, talkable, trader); }

// A mirror runs no xr_logic, so vanilla's is_trader test cannot see the trade line.
static bool lua_alife_is_npc_trader(XrrAlifeFacade*, u16 npc_id)
{ XrrPeer* peer = xrr_peer(); return peer && xrr_npc_is_trader(*peer, npc_id); }

static void lua_alife_on_trade_ui_opened(XrrAlifeFacade*)
{ xrr_trade_ui_opened(); }

static void lua_alife_on_trade_ui_closed(XrrAlifeFacade*)
{ xrr_on_trade_ui_closed(); }

static void lua_alife_send_quest_list_request(XrrAlifeFacade*, u32 npc_host_id)
{ if (XrrPeer* peer = xrr_peer()) xrr_pda_send_quest_list_request(*peer, npc_host_id); }

static void lua_alife_send_quest_list_response(XrrAlifeFacade*, u32 conn, u32 npc_host_id, pcstr blob)
{
    size_t len = blob ? strlen(blob) : 0;
    xrr_pda_send_quest_list_response(conn, npc_host_id, blob, len);
}

static void lua_alife_send_quest_accept(XrrAlifeFacade*, pcstr task_id, u32 npc_host_id)
{ if (XrrPeer* peer = xrr_peer()) xrr_pda_send_quest_accept(*peer, task_id, npc_host_id, "", 0); }

static void lua_alife_send_quest_accept_fetch(XrrAlifeFacade*, pcstr task_id, u32 npc_host_id,
                                              pcstr fetch_sec, u32 fetch_count)
{ if (XrrPeer* peer = xrr_peer()) xrr_pda_send_quest_accept(*peer, task_id, npc_host_id, fetch_sec, fetch_count); }

static void lua_alife_send_quest_skip(XrrAlifeFacade*, u32 npc_host_id)
{ if (XrrPeer* peer = xrr_peer()) xrr_pda_send_quest_skip(*peer, npc_host_id); }

// By netid: a connection handle names no one after its peer reconnects.
static void lua_alife_send_faction_set_to(XrrAlifeFacade*, pcstr netid_str, pcstr community)
{ xrr_send_host_faction_set(xrr_str_to_u64(netid_str), community ? community : ""); }

static void lua_alife_send_quest_reward(XrrAlifeFacade*, pcstr task_id, s32 money,
                                        pcstr items_blob)
{ if (XrrHost* host = xrr_host()) xrr_pda_send_quest_reward(*host, task_id, money, items_blob); }

// Counts uses for a multiuse section, the unit vanilla measures fetch progress
// in. remaining_uses 0 predates the item's eatable state and counts as 1.
static u32 lua_alife_party_item_count(XrrAlifeFacade*, pcstr section)
{
    XrrNetManager* mgr = manager();
    if (!section || !section[0] || !mgr || !mgr->is_host()) return 0;
    const bool multiuse = xrr_section_is_multiuse(section);
    u32 total = 0;
    for (const auto& kv : mgr->peer_db())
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

// Disconnected peers count: their records are what a rejoin re-creates, and
// between a host load and the rejoin the record is all that exists of the item.
static bool lua_alife_peer_record_holds(XrrAlifeFacade*, u32 item_id, pcstr section)
{
    XrrNetManager* mgr = manager();
    if (!section || !section[0] || !mgr || !mgr->is_host()) return false;
    for (const auto& kv : mgr->peer_db())
    {
        auto it = kv.second.inventory.find(item_id);
        if (it != kv.second.inventory.end() && it->second.section == section) return true;
    }
    return false;
}

// count is what is left after the host's own share.
static void lua_alife_consume_party_items(XrrAlifeFacade*, pcstr section, u16 count)
{
    xrr_consume_party_section(section, count);
}

static u16 lua_alife_gather_party_items(XrrAlifeFacade*, pcstr section, u16 count)
{
    return xrr_gather_party_section(section, count);
}

// Arm just before a task's on_complete effects. Self-closing.
static void lua_alife_arm_quest_consume(XrrAlifeFacade*)
{
    xrr_arm_quest_consume_window();
}

static void lua_alife_send_rf_bind(XrrAlifeFacade*, pcstr blob, u32 blob_len)
{ if (XrrHost* host = xrr_host()) xrr_pda_send_rf_bind(*host, blob ? blob : "", blob_len); }

// XrrWorld
static void lua_world_begin_own_goodwill(XrrWorldFacade*) { xrr_own_goodwill_enter(); }
static void lua_world_end_own_goodwill(XrrWorldFacade*)   { xrr_own_goodwill_leave(); }
static void lua_world_begin_se_apply(XrrWorldFacade*)     { xrr_se_apply_enter(); }
static void lua_world_end_se_apply(XrrWorldFacade*)       { xrr_se_apply_leave(); }

static void lua_world_send_interact(XrrWorldFacade*, u16 obj_id, u8 type, bool state)
{ xrr_world_send_interact(obj_id, type, state); }

static void lua_world_send_use_intent(XrrWorldFacade*, pcstr verb, u32 obj_id, u8 state, pcstr args)
{ if (XrrPeer* peer = xrr_peer()) xrr_world_send_use_intent(*peer, verb ? verb : "", obj_id, state, args ? args : ""); }

static void lua_world_send_logic_section(XrrWorldFacade*, u16 obj_id, pcstr section)
{ xrr_world_send_logic_section(obj_id, section ? section : ""); }

static void lua_world_send_restrictor_effect(XrrWorldFacade*, u16 target_avatar, u16 restrictor_id,
                                             u8 effect, pcstr args)
{ xrr_world_send_restrictor_effect(target_avatar, restrictor_id, effect, args ? args : ""); }

static void lua_world_send_restrictor_effect_to(XrrWorldFacade*, pcstr netid_str, u16 restrictor_id,
                                                u8 effect, pcstr args)
{ xrr_world_send_restrictor_effect_to(xrr_str_to_u64(netid_str), restrictor_id, effect, args ? args : ""); }

static void lua_world_send_radio_channel_state(XrrWorldFacade*, u32 channel, u32 kind, pcstr name)
{ if (XrrHost* host = xrr_host()) xrr_world_send_radio_channel_state(*host, static_cast<u8>(channel), static_cast<u8>(kind), name ? name : ""); }

static void lua_world_send_emission_psy(XrrWorldFacade*, bool is_psy, bool active,
                                        u32 year, u32 month, u32 day, u32 hour, u32 minute, u32 second,
                                        u32 delta, u32 ay, u32 amo, u32 ad, u32 ah, u32 ami, u32 as)
{ if (XrrHost* host = xrr_host()) xrr_world_send_emission_psy(*host, is_psy, active, year, month, day, hour, minute, second, delta, ay, amo, ad, ah, ami, as); }

static void lua_world_send_anomaly_zones(XrrWorldFacade*)
{ xrr_world_send_anomaly_zones_sync(); }

static void lua_world_send_artifact_paths(XrrWorldFacade*)
{ xrr_alife_send_artifact_paths(); }

static void lua_world_send_pulse_anomaly(XrrWorldFacade*, pcstr level, float x, float y, float z)
{ xrr_world_send_pulse_anomaly(level ? level : "", x, y, z); }

static bool lua_world_item_intent_pending(XrrWorldFacade*, u32 id)
{ return xrr_intent_inflight(static_cast<u16>(id)); }

static void lua_world_send_weather_changed(XrrWorldFacade*, bool changed)
{ if (XrrHost* host = xrr_host()) xrr_world_send_weather_changed(*host, changed); }

static void lua_world_send_world_effector(XrrWorldFacade*, u8 kind, pcstr name,
                                          u16 id, u8 loop, float param)
{ xrr_world_send_effector(kind, name ? name : "", id, loop, param); }

static void lua_world_send_peer_stash_deploy(XrrWorldFacade*, pcstr section,
    float x, float y, float z, u32 lvid, u16 gvid, pcstr hint, pcstr spot_type, pcstr item_section)
{ XrrPdaSync::send_peer_stash_deploy(section, x, y, z, lvid, gvid, hint, spot_type, item_section); }

static void lua_world_send_peer_mine_plant(XrrWorldFacade*, pcstr section, u8 mode, u8 delay,
                                           float x, float y, float z, u32 lvid, u16 gvid)
{ xrr_world_send_mine_plant(section, mode, delay, x, y, z, lvid, gvid); }

static void lua_world_mark_se_dirty(XrrWorldFacade*, u32 id)
{ xrr_mark_se_object_dirty(static_cast<u16>(id)); }

static void lua_world_touch_world_mdata(XrrWorldFacade*, pcstr key)
{ xrr_world_mdata_touch(key); }

// Called from Lua because ui_inventory's open trips the TopInputReceiver guard
// in CUIGameSP::StartCarBody, where an engine-side hook would sit.
static void lua_world_request_container(XrrWorldFacade*, u16 id, u8 kind)
{ xrr_request_container_open(id, kind == 1); }

// typ: 0=scope, 1=silencer, 2=GL.
static void lua_world_send_container_detach(XrrWorldFacade*, u16 cont_id, u16 wpn_id, u8 typ)
{ xrr_send_container_detach_addon(cont_id, wpn_id, typ); }

static void lua_world_send_container_unload(XrrWorldFacade*, u16 cont_id, u16 wpn_id)
{ xrr_send_container_unload(cont_id, wpn_id); }

static void lua_world_send_container_disassemble(XrrWorldFacade*, u16 cont_id,
                                                 u16 item_id, pcstr tool_section)
{ xrr_send_container_disassemble(cont_id, item_id, tool_section); }

static void lua_world_send_peer_stash_cleaned(XrrWorldFacade*, u32 host_id)
{ XrrPdaSync::send_peer_stash_remove(host_id, "treasure"); }

static void lua_world_send_sleep_request(XrrWorldFacade*, u8 hours)
{ manager()->rpc_sleep_request(hours); }

static void lua_world_broadcast_sleep_begin(XrrWorldFacade*, u8 hours)
{ manager()->rpc_sleep_begin(hours); }

static void lua_world_arm_time_forward(XrrWorldFacade*, u8 reason)
{ xrr_time_advance_arm(reason); }

static void lua_world_disarm_time_forward(XrrWorldFacade*)
{ xrr_time_advance_disarm(); }

static bool lua_world_send_mutant_loot_request(XrrWorldFacade*, u32 corpse_id)
{ return xrr_mutant_loot_send_request(static_cast<u16>(corpse_id)); }

static void lua_world_send_mutant_loot_close(XrrWorldFacade*, u32 corpse_id, bool more_loot)
{ xrr_mutant_loot_send_close(static_cast<u16>(corpse_id), more_loot); }

static void lua_world_send_mutant_looted_edge(XrrWorldFacade*, u32 host_corpse_id, bool looted)
{ xrr_mutant_loot_send_looted_edge(static_cast<u16>(host_corpse_id), looted); }

static void lua_players_set_local_stats_blob(XrrPlayersFacade*, pcstr blob)
{ xrr_peer_stats_set(blob); }

static void lua_players_set_local_condition_blob(XrrPlayersFacade*, pcstr blob)
{ xrr_peer_condition_set(blob); }

static void lua_players_send_teleport_all(XrrPlayersFacade*,
    float dx, float dy, float dz, float heading,
    float ox, float oy, float oz, int gvid)
{
    const bool has_dir = heading < XRR_TP_NO_DIR;
    Fvector dest;   dest.set(dx, dy, dz);
    Fvector origin; origin.set(ox, oy, oz);
    xrr_teleport_send_all(dest, has_dir ? heading : 0.f, has_dir, origin, (u16)gvid);
}

static void lua_players_send_teleport_request(XrrPlayersFacade*,
    float dx, float dy, float dz, float heading,
    float ox, float oy, float oz, int gvid)
{
    XrrPeer* const peer = xrr_peer();
    if (!peer) return;
    const bool has_dir = heading < XRR_TP_NO_DIR;
    Fvector dest;   dest.set(dx, dy, dz);
    Fvector origin; origin.set(ox, oy, oz);
    xrr_teleport_send_request(*peer, dest, has_dir ? heading : 0.f, has_dir, origin, (u16)gvid);
}

// Mod API since v1.3, kept as a no-op for one release: the peer session arms the gate.
static void lua_net_set_client_create_gate(XrrNetManager*, bool)
{
    static bool s_warned = false;
    if (s_warned) return;
    s_warned = true;
    Msg("[xrRazom] deprecated: XrrNet():SetClientCreateGate() does nothing - the peer session arms the create gate");
}

// _G.alife_release routes through xrr_release_entity, so these gates, not
// alife():release, are what most script teardown reaches.
static void lua_gated_force_destroy_object(u16 id)
{
    if (xrr_peer_release_blocked(id, "xrr_force_destroy_object")) return;
    xrr_destroy_client_object(id);
}

static void lua_gated_release_entity(u16 id)
{
    if (xrr_peer_release_blocked(id, "xrr_release_entity")) return;
    xrr_release_entity(id);
}

// Runs at the error site, before the unwind, so the traceback reaches into fn.
// Returns the error object untouched for any enclosing pcall.
static int news_scope_traceback(lua_State* L)
{
    // lua_tostring would convert a number error object in place; leave it alone.
    const char* msg = lua_type(L, 1) == LUA_TSTRING ? lua_tostring(L, 1) : luaL_typename(L, 1);
    luaL_traceback(L, L, msg, 1);
    // One Msg per line: Msg formats into a 2 KB buffer, a deep stack overflows it.
    for (const char* cursor = lua_tostring(L, -1); cursor && *cursor; )
    {
        const char* nl = std::strchr(cursor, '\n');
        Msg("![xrRazom][news] %.*s", nl ? (int)(nl - cursor) : (int)std::strlen(cursor), cursor);
        cursor = nl ? nl + 1 : nullptr;
    }
    lua_settop(L, 1);
    return 1;
}

// xrr_without_news_broadcast / xrr_with_news_broadcast(fn, ...) -> fn's results, run
// inside the news scope. Raw lua_CFunctions: they forward varargs and multret. The
// traceback is upvalue 1, so a call allocates nothing.
template <class Scope>
static int lua_news_scope(lua_State* L)
{
    luaL_checkany(L, 1);                                  // raises before any scope exists

    // Relies on LuaJIT's lua_pushvalue growing the stack; stock Lua 5.1 would
    // need lua_checkstack here.
    const int nargs = lua_gettop(L) - 1;
    lua_pushvalue(L, lua_upvalueindex(1));
    const int errfunc = lua_gettop(L);
    lua_pushvalue(L, 1);
    for (int i = 0; i < nargs; ++i)
        lua_pushvalue(L, 2 + i);

    // lua_error must stay outside this block: under /EH- a Lua error is a foreign
    // SEH exception that skips destructors, pinning news off for the process.
    int status;
    {
        Scope scope;
        status = lua_pcall(L, nargs, LUA_MULTRET, errfunc);
    }
    if (status != 0)
        return lua_error(L);

    return lua_gettop(L) - errfunc;
}

static void register_news_scope(lua_State* L, pcstr name, lua_CFunction fn)
{
    lua_pushcfunction(L, &news_scope_traceback);
    lua_pushcclosure(L, fn, 1);
    lua_setglobal(L, name);
}

// xrr_share_news_from(script_name | fn): the host broadcasts news raised with any
// frame of that script, or of that function, on the Lua stack.
static int lua_share_news_from(lua_State* L)
{
    if (lua_type(L, 1) == LUA_TSTRING)
    {
        xrr_news_share_script(lua_tostring(L, 1));
        return 0;
    }
    if (lua_type(L, 1) == LUA_TFUNCTION)
    {
        lua_Debug ar;
        lua_pushvalue(L, 1);
        if (lua_getinfo(L, ">S", &ar) && ar.source && xr_strcmp(ar.what, "C"))
        {
            xrr_news_share_function(ar.source, ar.linedefined);
            return 0;
        }
    }
    Msg("![xrRazom][news] shared origin refused: %s", luaL_typename(L, 1));
    return 0;
}

// Raw, not luabind: CreateTimeEvent asks on every call.
static int lua_news_share_scope_open(lua_State* L)
{
    lua_pushboolean(L, xrr_news_share_scope_open());
    return 1;
}

void xrr_script_register(lua_State* L)
{
    module(L)
    [
        class_<XrrNetManager>("XrrNetType")
            .def("IsHost",                   &XrrNetManager::is_host)
            .def("IsPeering",                &XrrNetManager::is_peering)
            .def("IsListening",              &lua_IsListening)
            .def("IsConnected",              &lua_IsConnected)
            .def("WillHost",                 &lua_WillHost)
            .def("GetNickName",              &XrrNetManager::get_nickname)
            .def("JoinSettling",             &lua_net_join_settling)
            .def("GetMySNETID",              &lua_GetMySNETID)
            .def("Connect",                  &XrrNetManager::connect)
            .def("IsGameLoaded",             &XrrNetManager::is_game_loaded)
            .def("PackI18nText",             &lua_net_pack_i18n_text)
            .def("UnpackI18nText",           &lua_net_unpack_i18n_text)
            .def("ResyncDifficulty",         &lua_net_resync_difficulty)
            .def("Update",                   &XrrNetManager::tick)
            .def("EndSession",               &XrrNetManager::end_session)
            .def("ConsumePendingAutoRejoin", &lua_net_consume_auto_rejoin)
            .def("ConsumeShowConnecting",    &lua_net_consume_show_connecting)
            .def("SetPendingError",          &XrrNetManager::set_pending_error)
            .def("PendingError",             &XrrNetManager::pending_error)
            .def("ClearPendingError",        &XrrNetManager::clear_pending_error)
            .def("SetClientCreateGate",      &lua_net_set_client_create_gate)
            .def("SetPeerChainWindow",       &XrrNetManager::set_peer_chain_window)
            .def("PeerChainWindow",          &XrrNetManager::peer_chain_window)
            .def("PendingJoinFaction",       &lua_net_pending_join_faction)
            .def("HostEcoTier",              &lua_net_host_eco_tier),

        class_<XrrPlayersFacade>("XrrPlayersType")
            .def("IsPlayerDummy",                &lua_players_is_dummy)
            .def("PlayerDummyPeerNetid",         &lua_players_dummy_peer_netid)
            .def("PeerAvatarId",                 &lua_players_peer_avatar_id)
            .def("AvatarMoveState",              &lua_players_avatar_move_state)
            .def("PeerNickByNetid",              &lua_players_peer_nick_by_netid)
            .def("PeerNickByConn",               &lua_players_peer_nick_by_conn)
            .def("PeerNetidByConn",              &lua_players_peer_netid_by_conn)
            .def("DeclareHitScale",              &lua_players_declare_hit_scale)
            .def("RelayedHitScale",              &lua_players_relayed_hit_scale)
            .def("HasPeerData",                  &lua_players_has_peer_data)
            .def("AnyPeerBeyond",                &lua_players_any_peer_beyond)
            .def("GetPeerFaction",               &lua_players_get_peer_faction)
            .def("GetPeerFactionAt",             &lua_players_get_peer_faction_at)
            .def("SendLoadLevel",                &lua_players_send_load_level)
            .def("SendShowStart",                &lua_players_send_show_start)
            .def("SendPeerAnim",                 &lua_players_send_peer_anim)
            .def("SendPeerAnimItem",             &lua_players_send_peer_anim_item)
            .def("SendPeerAnimLoopItem",         &lua_players_send_peer_anim_loop_item)
            .def("SendPeerGesture",              &lua_players_send_peer_gesture)
            .def("NoteVetoedUse",                &lua_players_note_vetoed_use)
            .def("SetWornLight",                 &lua_players_set_worn_light)
            .def("SendCharacterSelect",          &lua_players_send_character_select)
            .def("SendPeerLoadLastSaveRequest",  &lua_players_send_load_last_save_req)
            .def("SendTransitionPending",        &lua_players_send_transition_pending)
            .def("ForceSendInventorySnapshot",   &lua_players_force_send_inventory)
            .def("SendChat",                     &lua_players_send_chat)
            .def("SetChatInputOpen",             &lua_players_set_chat_input_open)
            .def("ReportDisguise",               &lua_players_report_disguise)
            .def("ReportFactionChange",          &lua_players_report_faction_change)
            .def("ReportDisguiseInput",          &lua_players_report_disguise_input)
            .def("DisguiseSuspicion",            &lua_players_disguise_suspicion)
            .def("SetDisguiseCfg",               &lua_players_set_disguise_cfg)
            .def("SetDisguiseFactors",           &lua_players_set_disguise_factors)
            .def("SetDisguiseAwareness",         &lua_players_set_disguise_awareness)
            .def("BroadcastMyDisguise",          &lua_players_broadcast_my_disguise)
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
            .def("GetWoundedEpisode",            &lua_players_wounded_episode)
            .def("RequestScriptedRescue",        &lua_players_script_rescue)
            .def("GetRescueHoldMs",              &lua_players_rescue_hold_ms)
            .def("RescueEnabled",                &lua_players_rescue_enabled)
            .def("RescueNeedsMedkit",            &lua_players_rescue_needs_medkit)
            .def("GetPeerOutfitAt",              &lua_players_get_peer_outfit_at)
            .def("IsPeerHostAt",                 &lua_players_is_peer_host_at)
            .def("MyColor",                      &lua_players_my_color)
            .def("SetPeerVar",                   &lua_players_set_peer_var)
            .def("GetPeerVar",                   &lua_players_get_peer_var)
            .def("SetPeerVarOf",                 &lua_players_set_peer_var_of)
            .def("GetPeerVarOf",                 &lua_players_get_peer_var_of)
            .def("SendGiveItem",                 &lua_players_send_give_item)
            .def("SendGiftSection",              &lua_players_send_gift_section)
            .def("SendMoneyTransfer",            &lua_players_send_money)
            .def("IsProxySafemode",              &lua_players_proxy_safemode)
            .def("IsProxyWeaponStrapped",        &lua_players_proxy_strapped)
            .def("NearestPlayerInRangeXZ",       &lua_players_nearest_in_range_xz)
            .def("AnyPlayerInside",              &lua_players_any_inside)
            .def("AllPlayersInside",             &lua_players_all_inside)
            .def("NearestPlayerDistSqr",         &lua_players_nearest_dist_sqr)
            .def("SendScriptEvent",              &lua_players_send_script_event)
            .def("SetLocalStatsBlob",            &lua_players_set_local_stats_blob)
            .def("SetLocalConditionBlob",        &lua_players_set_local_condition_blob)
            // All is the host's fan-out, Request the peer's ask.
            .def("SendTeleportAll",              &lua_players_send_teleport_all)
            .def("SendTeleportRequest",          &lua_players_send_teleport_request),

        class_<XrrMirrorsFacade>("XrrMirrorsType")
            .def("CompanionCount",      &lua_mirrors_companion_count)
            .def("CompanionIdAt",       &lua_mirrors_companion_id_at)
            .def("CompanionKnownCount", &lua_mirrors_companion_known_count),

        class_<XrrAlifeFacade>("XrrAlifeType")
            .def("RequestEntityDespawn",  &lua_alife_request_despawn)
            .def("GetLocalItemIDByHostID", &lua_alife_local_item_by_host)
            .def("StashHostId",           &lua_alife_stash_host_id)
            .def("SquadAnchor",           &lua_alife_squad_anchor)
            .def("HostIdIsSquad",         &lua_alife_host_id_is_squad)
            .def("IsTrackedSquad",        &lua_alife_is_tracked_squad)
            .def("CreateShadow",          &lua_alife_create_shadow)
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
            .def("SendFactionSetTo",         &lua_alife_send_faction_set_to)
            .def("SendQuestReward",          &lua_alife_send_quest_reward)
            .def("PartyItemCount",           &lua_alife_party_item_count)
            .def("PeerRecordHolds",          &lua_alife_peer_record_holds)
            .def("ConsumePartyItems",        &lua_alife_consume_party_items)
            .def("GatherPartyItems",         &lua_alife_gather_party_items)
            .def("ArmQuestConsume",          &lua_alife_arm_quest_consume)
            .def("SendRfBind",               &lua_alife_send_rf_bind),

        class_<XrrWorldFacade>("XrrWorldType")
            .def("BeginOwnGoodwill",         &lua_world_begin_own_goodwill)
            .def("EndOwnGoodwill",           &lua_world_end_own_goodwill)
            .def("BeginSeApply",             &lua_world_begin_se_apply)
            .def("EndSeApply",               &lua_world_end_se_apply)
            .def("SendInteract",             &lua_world_send_interact)
            .def("SendUseIntent",            &lua_world_send_use_intent)
            .def("SendLogicSection",         &lua_world_send_logic_section)
            .def("SendRestrictorEffect",     &lua_world_send_restrictor_effect)
            .def("SendRestrictorEffectTo",   &lua_world_send_restrictor_effect_to)
            .def("SendRadioChannelState",    &lua_world_send_radio_channel_state)
            .def("SendEmissionPsy",          &lua_world_send_emission_psy)
            .def("SendAnomalyZonesSync",     &lua_world_send_anomaly_zones)
            .def("SendArtifactPathsSync",    &lua_world_send_artifact_paths)
            .def("SendPulseAnomaly",         &lua_world_send_pulse_anomaly)
            .def("SendWeatherChanged",       &lua_world_send_weather_changed)
            .def("SendWorldEffector",        &lua_world_send_world_effector)
            .def("SendPeerStashDeploy",      &lua_world_send_peer_stash_deploy)
            .def("SendPeerStashCleaned",     &lua_world_send_peer_stash_cleaned)
            .def("RequestContainerContents", &lua_world_request_container)
            .def("SendContainerDetach",      &lua_world_send_container_detach)
            .def("SendContainerUnload",      &lua_world_send_container_unload)
            .def("SendContainerDisassemble", &lua_world_send_container_disassemble)
            .def("IsItemIntentPending",      &lua_world_item_intent_pending)
            .def("SendPeerMinePlant",        &lua_world_send_peer_mine_plant)
            .def("MarkSeObjectDirty",        &lua_world_mark_se_dirty)
            .def("TouchWorldMData",          &lua_world_touch_world_mdata)
            .def("SendSleepRequest",         &lua_world_send_sleep_request)
            .def("BroadcastSleepBegin",      &lua_world_broadcast_sleep_begin)
            .def("ArmTimeForward",           &lua_world_arm_time_forward)
            .def("DisarmTimeForward",        &lua_world_disarm_time_forward)
            .def("SendMutantLootRequest",    &lua_world_send_mutant_loot_request)
            .def("SendMutantLootClose",      &lua_world_send_mutant_loot_close)
            .def("SendMutantLootedEdge",     &lua_world_send_mutant_looted_edge),

        class_<XrrPdaFacade>("XrrPdaType")
            .def("SendAchievementEarned",       &lua_pda_send_achievement_earned)
            .def("IsApplyingRemoteAchievement", &lua_pda_is_applying_remote_achievement)
            .def("IsApplyingRemoteInfo",        &lua_pda_is_applying_remote_info)
            .def("SendRouteOpened",             &lua_pda_send_route_opened)
            .def("SendEncyclopediaUnlocked",    &lua_pda_send_encyclopedia_unlocked)
            .def("BlockInfoPortion",            &lua_pda_block_info_portion)
            .def("IsLocalInfoPortion",          &lua_pda_is_local_info_portion)
            .def("SendStatIncrement",           &lua_pda_send_stat_increment)
            .def("SendStatIncrementAll",        &lua_pda_send_stat_increment_all)
            .def("SendRankingRequest",          &lua_pda_send_ranking_request)
            .def("SendRankingResponse",         &lua_pda_send_ranking_response)
            .def("SendPdaStashReveal",          &lua_pda_send_stash_reveal)
            .def("RegisterMapSpot",             &lua_pda_register_map_spot),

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

    register_news_scope(L, "xrr_without_news_broadcast", &lua_news_scope<XrrNewsBroadcastSuppress>);
    register_news_scope(L, "xrr_with_news_broadcast",    &lua_news_scope<XrrNewsBroadcastShare>);
    lua_register(L, "xrr_share_news_from", &lua_share_news_from);
    lua_register(L, "xrr_news_share_scope_open", &lua_news_share_scope_open);
    xrr_news_origins_clear();
    xrr_tick_wnd_script_register(L);
}
