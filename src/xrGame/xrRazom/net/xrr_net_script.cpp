#include "stdafx.h"
#include "pch_script.h"
#include "xrr_net_manager.h"
#include "xrr_net_health.h"         // xrr::nethealth::set_show (MCM toggle)
#include "xrr_steam.h"              // xrr_steam_ready (transport==Steam predicate)
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"   // xrr_str_to_u64
#include "../player/xrr_player_manager.h"
#include "../player/xrr_player_sync.h"
#include "../player/xrr_proxy_stalker.h"
#include "../player/xrr_peer_avatar.h"
#include "Level.h"
#include "Actor.h"
#include "InventoryOwner.h"
#include "../sync/xrr_container_sync.h"
#include "../sync/xrr_pda_sync.h"
#include "../sync/xrr_npc_lock.h"
#include "../sync/xrr_mirror_map.h"  // host→local world-item id translation
#include "../sync/xrr_entity_release.h"  // xrr_release_entity (online-safe teardown)
#include "../sync/xrr_send_to_peer.h"     // xrr_spawn_section_into_actor (arena loadout)
#include "../sync/xrr_chat.h"             // co-op text chat send / input-open flag
#include "../sync/xrr_relation_sync.h"    // disguise v2: host-side proxy accessors / expose
#include "../sync/xrr_world_items.h"      // xrr_mark_planted_explosive (mine sync)
#include "../sync/xrr_squad_sync.h"       // squad-registry task anchor (Phase 2)
#include "ai_space.h"
#include "level_graph.h"
#include "game_level_cross_table.h"
#include "alife_simulator.h"         // PinShadow: se lookup for shadow anchors
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife.h"
#include <iterator>  // std::advance for unordered_set iteration in send-to enum

void xrr_set_news_sound(LPCSTR sound);
void xrr_nameplates_set_show(bool on);   // defined in xrRazom/ui/xrr_nameplates.cpp

using namespace luabind;

// ─── Shorthand ────────────────────────────────────────────────────────
static XrrNetManager* M() { return XrrNetManager::instance(); }

// ─── XrrNet() — session / connection singleton ────────────────────────
static XrrNetManager* lua_XrrNet() { return M(); }

static bool   lua_IsListening(XrrNetManager* m)  { return m->get_server()->is_socket_open(); }
static bool   lua_IsConnected(XrrNetManager* m)   { return m->get_client()->is_connected(); }
// True only when the Steam SDK transport came up (overlay/friends P2P available).
// Lua uses this to treat the HostSteam MCM flag as intent, falling back to LAN
// hosting when Steam isn't running.
static bool   lua_IsSteamMode(XrrNetManager*)     { return xrr_steam_ready(); }

// Push the MCM show_name toggle into the nameplate render atomic. Must be
// called from Lua (main thread), never read Lua from the render path — see
// xrr_engine_bridge.h note on xrr_nameplates_set_show.
static void   lua_SetShowNames(XrrNetManager*, bool on) { xrr_nameplates_set_show(on); }

// Push the MCM show_net_health toggle into the connection-health indicator.
// Hides the on-screen warning only — stall detection + log dumps stay active.
static void   lua_SetShowNetHealth(XrrNetManager*, bool on) { xrr::nethealth::set_show(on); }

// Push the MCM ping-tag lifetime (seconds, 0 = until replaced) into
// xrr_tag_sync.cpp.  Read at tag-place time on the main thread.
void xrr_tags_set_duration(int sec);     // defined in xrRazom/sync/xrr_tag_sync.cpp
static void   lua_SetTagDuration(XrrNetManager*, int sec) { xrr_tags_set_duration(sec); }

// Push the MCM chat-sound toggle into xrr_chat.cpp (cached; read on the inbound
// chat path on the main thread).
static void   lua_SetChatSound(XrrNetManager*, bool on) { xrr_chat_set_sound(on); }

// Achievement sync — locally-originated earn.  Lua's
// actor_on_achievement_earned hook (registered in xrr_callbacks.script) calls
// this after vanilla applied its own rewards.  Suppressed inside a remote-apply
// scope by rpc_achievement_earned's m_applying_remote_achievement check.
static void   lua_SendAchievementEarned(XrrNetManager* m, pcstr name)
                                                  { m->rpc_achievement_earned(name); }
static bool   lua_IsApplyingRemoteAchievement(XrrNetManager* m)
                                                  { return m->m_applying_remote_achievement; }

// True while a synced info portion is being applied to the local actor (set by
// the info-portion receive handler's InfoPortionApplyScope). Lets the Lua
// actor_on_info_callback hook tell an info this client ORIGINATED (local dialog/
// action) from one received over the wire — used to attribute restrictor-given
// quest items to the player who triggered them (xrr_patch_quest_story_effects).
static bool   lua_IsApplyingRemoteInfo(XrrNetManager* m)
                                                  { return m->m_applying_remote_info_portion; }

// Route discovery sync — locally-originated open.  xrr_patch_routes.script's
// txr_routes.open_route wrapper calls this after the route was applied locally.
// No reflexive guard: the inbound apply path calls the saved original
// open_route, never the wrapper, so this only fires on genuine local opens.
static void   lua_SendRouteOpened(XrrNetManager* m, pcstr map1, pcstr map2)
                                                  { m->rpc_route_opened(map1, map2); }

// Encyclopedia sync — locally-originated unlock.  xrr_patch_encyclopedia's
// unlock_note/unlock_article wrappers call this after the vanilla original
// returned true (new unlock).  No reflexive guard: the inbound apply path
// calls the saved originals, never the wrappers, so this only fires on
// genuine local unlocks.
static void   lua_SendEncyclopediaUnlocked(XrrNetManager* m, pcstr section)
                                                  { m->rpc_encyclopedia_unlocked(section); }

// All luabind bindings that surface a u64 (steam64) to Lua return it as a
// decimal string — lua_Number truncates 64-bit IDs. See xrr_lua_push_u64_str.
// The static buf is safe because luabind copies const char* into a Lua string
// before returning to Lua land (single-threaded VM, no reentrancy).
static const char* lua_GetMySNETID(XrrNetManager* m)
{
    static char buf[32];
    snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(m->get_my_snetid()));
    return buf;
}

// ─── Facade tags ──────────────────────────────────────────────────────
// Stateless — luabind needs a distinct C++ type per Lua class.
// Methods are free functions whose first param (self) is unused.
struct XrrPlayersFacade {};
struct XrrMirrorsFacade {};
struct XrrAlifeFacade   {};
struct XrrWorldFacade   {};

static XrrPlayersFacade s_players;
static XrrMirrorsFacade s_mirrors;
static XrrAlifeFacade   s_alife;
static XrrWorldFacade   s_world;

static XrrPlayersFacade* lua_XrrPlayers() { return &s_players; }
static XrrMirrorsFacade* lua_XrrMirrors() { return &s_mirrors; }
static XrrAlifeFacade*   lua_XrrAlife()   { return &s_alife; }
static XrrWorldFacade*   lua_XrrWorld()   { return &s_world; }

// ─── XrrPlayers wrappers ──────────────────────────────────────────────
static void lua_players_spawn_proxy(XrrPlayersFacade*, pcstr peer_netid_str, pcstr nickname,
    pcstr visual, pcstr faction, pcstr weapon_section, u8 active_slot,
    float x, float y, float z, u32 lvid, u32 gvid)
{ M()->spawn_peer_proxy(xrr_str_to_u64(peer_netid_str), nickname, visual, faction,
                        weapon_section, active_slot, x, y, z, lvid, gvid); }

static void lua_players_release_proxy(XrrPlayersFacade*, pcstr peer_netid_str)
{ M()->release_peer_proxy(xrr_str_to_u64(peer_netid_str)); }

// Local-id semantics: every Lua call site passes obj:id() (a local id). On
// host, local_id == host_id for proxies so this matches the original
// behaviour; on peer, local_id differs from host_id and only the local-id
// table is populated correctly.
static bool lua_players_is_dummy(XrrPlayersFacade*, u32 local_id)
{ return M()->is_player_dummy_local(static_cast<u16>(local_id)); }

static const char* lua_players_dummy_peer_netid(XrrPlayersFacade*, u32 host_id)
{
    static char buf[32];
    snprintf(buf, sizeof(buf), "%llu",
             static_cast<unsigned long long>(M()->player_dummy_peer_netid(host_id)));
    return buf;
}

static void lua_players_emit_join_sync(XrrPlayersFacade*, pcstr peer_netid_str)
{ M()->emit_join_sync_to(xrr_str_to_u64(peer_netid_str)); }

static bool lua_players_has_peer_data(XrrPlayersFacade*, pcstr nickname)
{ return M()->has_peer_data_lua(nickname); }

static bool lua_players_any_peer_beyond(XrrPlayersFacade*, float radius)
{ return M()->any_peer_proxy_beyond(radius); }

// ── Peer enumeration for the inventory "Send To" Lua menu ─────────────
// XrrPlayerDummyRegistry::host_ids() is an unordered_set so iteration order
// is unstable across rebuilds; for a single Lua "open inventory" the order
// is consistent enough — the script doesn't rely on stable identity, it just
// builds {netid, nickname, cid} tuples for each index 1..count.

static u32 lua_players_peer_count(XrrPlayersFacade*)
{
    return static_cast<u32>(M()->player_dummy_host_ids().size());
}

// Out-of-range sentinel. INVARIANT: host_id == 0 is a VALID id on the peer
// side (the host actor's stable AC_ID is 0, stored as-is in the dummy
// registry) — never use 0 as "not found" here.
static constexpr u32 INVALID_HOST_ID = 0xFFFFFFFFu;

static u32 lua_players_peer_host_id_at(XrrPlayersFacade*, u32 idx_1based)
{
    const auto& s = M()->player_dummy_host_ids();
    if (idx_1based == 0 || idx_1based > s.size()) return INVALID_HOST_ID;
    auto it = s.begin();
    std::advance(it, idx_1based - 1);
    return *it;
}

static const char* lua_players_peer_netid_at(XrrPlayersFacade* f, u32 idx_1based)
{
    static char buf[32];
    const u32 host_id = lua_players_peer_host_id_at(f, idx_1based);
    if (host_id == INVALID_HOST_ID) { buf[0] = '\0'; return buf; }
    snprintf(buf, sizeof(buf), "%llu",
             static_cast<unsigned long long>(M()->player_dummy_peer_netid(host_id)));
    return buf;
}

static u32 lua_players_peer_local_id_at(XrrPlayersFacade* f, u32 idx_1based)
{
    const u32 host_id = lua_players_peer_host_id_at(f, idx_1based);
    if (host_id == INVALID_HOST_ID) return 0;
    const u64 netid = M()->player_dummy_peer_netid(host_id);
    if (netid == 0) return 0;
    const u16 cid = M()->player_dummy_client_id(netid);
    return (cid == u16(-1)) ? 0 : static_cast<u32>(cid);
}

// conn → the peer's proxy local id (host-side). Used by host dialog-delegation
// handlers (xrr_patch_wounded __help_wounded*) to aim NPC relation changes at
// the ACTING peer's proxy instead of the host actor. Returns 0 if unresolved.
static u32 lua_players_peer_local_id_by_conn(XrrPlayersFacade*, u32 conn)
{
    const XrrPlayerManager* pm = M()->get_player_manager();
    const u64 netid = pm ? pm->netid_by_conn(static_cast<HSteamNetConnection>(conn)) : 0;
    if (netid == 0) return 0;
    const u16 cid = M()->player_dummy_client_id(netid);
    return (cid == u16(-1)) ? 0 : static_cast<u32>(cid);
}

// Peer weapon-posture queries for the xr_meet patch (xrr_patch_meet.script).
// Host NPCs evaluating greet / "lower your weapon" reactions against a peer
// dummy need the PEER's synced posture, not the host actor's:
//   safemode  — weapon lowered (B key), synced FLAG_SAFE
//   strapped  — weapon slung on back, synced FLAG_STRAPPED (the dummy keeps the
//               strapped weapon as its active item, so active_item() alone
//               misreports "weapon in hand")
// Dual dispatch (CXrrPeerAvatar OR CProxyStalker) — both classes coexist
// behind the avatar_use_actor_class flag until Stage 4 unhook.
static bool lua_players_proxy_safemode(XrrPlayersFacade*, u32 local_id)
{
    if (!g_pGameLevel) return false;
    CObject* obj = Level().Objects.net_Find(static_cast<u16>(local_id));
    // CActor::is_safemode() covers CXrrPeerAvatar natively (it IS a CActor —
    // the wire write already goes through the same m_bSafemode member).
    if (auto* actor = smart_cast<CActor*>(obj))
        return actor->is_safemode();
    if (auto* proxy = smart_cast<CProxyStalker*>(obj))
        return proxy->xrr_safemode();
    return false;
}

static bool lua_players_proxy_strapped(XrrPlayersFacade*, u32 local_id)
{
    if (!g_pGameLevel) return false;
    CObject* obj = Level().Objects.net_Find(static_cast<u16>(local_id));
    if (auto* avatar = smart_cast<CXrrPeerAvatar*>(obj))
        return avatar->xrr_weapon_strapped();
    if (auto* proxy = smart_cast<CProxyStalker*>(obj))
        return proxy->xrr_weapon_strapped();
    return false;
}

static void lua_players_send_give_item(XrrPlayersFacade*, pcstr target_netid_str,
                                       u32 item_id)
{
    M()->send_peer_give_item(xrr_str_to_u64(target_netid_str),
                             static_cast<u16>(item_id));
}

// Warfare capture proximity (host-side). Returns the nearest player within
// max_dist (horizontal XZ) of (x,z): "" none, "host" the host actor, or a
// decimal netid string for the nearest peer proxy. The warfare auto-capture
// override (xrr_patch_warfare) uses this so a peer standing on an unowned base
// triggers / sustains the capture the same as the host actor does.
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

    for (u32 hid : mgr->player_dummy_host_ids())
    {
        const u16 cid = mgr->player_dummy_client_id_from_host(hid);
        if (cid == u16(-1)) continue;
        CObject* o = Level().Objects.net_Find(cid);
        if (!o) continue;
        consider(o->Position(), false, mgr->player_dummy_peer_netid(hid));
    }

    if (!found) return buf;
    if (best_host) { xr_strcpy(buf, sizeof(buf), "host"); return buf; }
    snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(best_netid));
    return buf;
}

static void lua_players_send_warfare_tip(XrrPlayersFacade*, pcstr netid_str, pcstr text)
{
    M()->rpc_warfare_tip(xrr_str_to_u64(netid_str), text);
}

static pcstr lua_players_get_peer_faction(XrrPlayersFacade*, pcstr nickname)
{
    const PeerPlayerData* pd = M()->peer_db().find(nickname);
    return (pd && !pd->faction.empty()) ? pd->faction.c_str() : "";
}

// HUD enumeration — sources data from the local avatar entity, not PeerDb.
// XrrPlayerManager::peers() is host-only (xrr_player_sync.cpp:334-336)
// and PeerDb writes also only happen host-side (xrr_rpc_player_sync.cpp:229),
// so any nickname/health lookup keyed by PeerDb returns empty on peers. The
// avatar entity, by contrast, exists symmetrically on both sides with
// CInventoryOwner::m_game_name populated at spawn. CEntityAlive-level so both
// avatar classes (CProxyStalker / CXrrPeerAvatar) resolve.
static CEntityAlive* resolve_dummy_at_index(XrrPlayersFacade* f, u32 idx_1based)
{
    const u32 host_id = lua_players_peer_host_id_at(f, idx_1based);
    if (host_id == INVALID_HOST_ID) return nullptr;
    const u16 cid = M()->player_dummy_client_id_from_host(host_id);
    if (cid == u16(-1) || !g_pGameLevel) return nullptr;
    return smart_cast<CEntityAlive*>(Level().Objects.net_Find(cid));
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
    // Avatar health is owner-authoritative on the entity condition (SetfHealth
    // in handle_player_state), so GetfHealth() is the single source of truth.
    CEntityAlive* p = resolve_dummy_at_index(f, idx_1based);
    return (p && p->g_Alive()) ? p->GetfHealth() : 0.f;
}

static void lua_players_send_load_level(XrrPlayersFacade*, pcstr netid_str, pcstr level,
    u32 lvid, u32 gvid, float x, float y, float z, pcstr faction)
{
    u64 id = xrr_str_to_u64(netid_str);
    xr_string nick = M()->get_player_manager()->peer_nickname(id);
    const PeerPlayerData* pd = nick.empty() ? nullptr : M()->peer_db().find(nick.c_str());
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

    M()->send_load_level(id, level, lvid, gvid, x, y, z, faction, pd);
}

static void lua_players_send_show_start(XrrPlayersFacade*, pcstr netid_str, pcstr level,
    u32 lvid, u32 gvid, float x, float y, float z, u8 game_mode_flags)
{
    M()->send_show_start(xrr_str_to_u64(netid_str), level, lvid, gvid, x, y, z, game_mode_flags);
}

static void lua_players_send_peer_anim(XrrPlayersFacade*, pcstr motion, float duration, pcstr sound)
{ M()->rpc_peer_anim(motion, duration, sound); }

static void lua_players_send_peer_anim_item(XrrPlayersFacade*, pcstr motion, float duration, pcstr sound, pcstr item)
{ M()->rpc_peer_anim_item(motion, duration, sound, item); }

static void lua_players_send_peer_anim_loop_item(XrrPlayersFacade*, pcstr motion, float duration, pcstr sound, pcstr item)
{ M()->rpc_peer_anim_loop_item(motion, duration, sound, item); }

// Peer → host: submit faction + loadout from the new-game menu.
// items_str is the expanded item list "section:count,section:count,..." (the menu
// already ammo-expands weapons). Section names contain no ':' or ',', so the split
// is unambiguous. The host builds the authoritative PeerPlayerData and replies with
// LOAD_LEVEL — see handle_peer_character_select.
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
    M()->send_character_select(faction ? faction : "stalker", money, items);
}

static void lua_players_send_quicksave_req(XrrPlayersFacade*)
{ M()->send_peer_quicksave_request(); }

static void lua_players_send_load_last_save_req(XrrPlayersFacade*)
{ M()->send_peer_load_last_save_request(); }

static void lua_players_force_send_inventory(XrrPlayersFacade*)
{ xrr_player_inventory_send_now(M()); }

// Co-op text chat — Lua input box (xrr_chat.script) hands the submitted line
// here; C++ owns the echo, transmission and overlay (no inbound Lua callback).
static void lua_players_send_chat(XrrPlayersFacade*, pcstr text)
{ xrr_chat_send(text ? text : ""); }

static void lua_players_set_chat_input_open(XrrPlayersFacade*, bool open)
{ xrr_chat_set_input_open(open); }

// Disguise — the peer's gameplay_disguise community changed (xrr_patch_disguise
// poller). Reports the bare community to apply now + the disguised flag; C++ relays
// to the host, which re-applies it to the peer's proxy. No-op off a session / on host.
static void lua_players_report_disguise(XrrPlayersFacade*, pcstr community, bool is_disguised)
{ M()->rpc_peer_disguise_report(community ? community : "", is_disguised); }

// PEER_FACTION_CHANGE — peer reports a permanent true-faction change (the host persists
// it as PeerPlayerData::faction). Peer-only; the send no-ops on host / off a session.
static void lua_players_report_faction_change(XrrPlayersFacade*, pcstr community)
{ M()->rpc_peer_faction_change(community ? community : ""); }

// Disguise v2 — actor-owned suspicion inputs (peer→host) + host-side proxy accessors
// and exposure trigger used by the host suspicion evaluator (xrr_patch_disguise host
// branch). The getters resolve PeerPlayerData from a proxy's host-side object id.
static void lua_players_report_disguise_input(XrrPlayersFacade*, u32 item_factor, u32 spike)
{ M()->rpc_peer_disguise_input(static_cast<u8>(item_factor), static_cast<u8>(spike)); }

static const char* lua_players_proxy_disguise_faction(XrrPlayersFacade*, u32 proxy_id)
{ return xrr_proxy_disguise_faction(proxy_id); }

static const char* lua_players_proxy_true_faction(XrrPlayersFacade*, u32 proxy_id)
{ return xrr_proxy_true_faction(proxy_id); }

static u32 lua_players_proxy_disguise_item_factor(XrrPlayersFacade*, u32 proxy_id)
{ return xrr_proxy_disguise_item_factor(proxy_id); }

static u32 lua_players_proxy_disguise_spike(XrrPlayersFacade*, u32 proxy_id)
{ return xrr_proxy_disguise_spike(proxy_id); }

static void lua_players_expose_proxy(XrrPlayersFacade*, u32 proxy_id, bool is_enem,
                                     s32 rep_hit, pcstr npc_community)
{ xrr_expose_proxy(static_cast<u16>(proxy_id), is_enem ? 1 : 0, rep_hit,
                   npc_community ? npc_community : ""); }

// Host pushes a proxy's suspicion meter to its owning peer (Lua evaluator sends on change).
static void lua_players_send_disguise_suspicion(XrrPlayersFacade*, u32 proxy_id, u32 suspicion)
{ xrr_send_disguise_suspicion(static_cast<u16>(proxy_id), static_cast<u8>(suspicion)); }

// Peer reads the host-computed suspicion meter for its proxy (feeds the vanilla bar).
static u32 lua_players_disguise_suspicion(XrrPlayersFacade*)
{ return xrr_peer_disguise_suspicion(); }

// Host broadcasts its OWN disguise community to peers so their local copy of the host
// shows the disguise faction (multi-peer cosmetic; the host's own NPCs are native).
static void lua_players_broadcast_my_disguise(XrrPlayersFacade*, pcstr community)
{ M()->rpc_broadcast_my_disguise(community ? community : ""); }

// ─── XrrMirrors wrappers ──────────────────────────────────────────────
static void lua_mirrors_remove(XrrMirrorsFacade*, u32 host_id)
{ M()->mirrors().remove(host_id); }

static u16 lua_mirrors_client_id(XrrMirrorsFacade*, u32 host_id)
{ return M()->mirrors().client_id(host_id); }

static u16 lua_mirrors_client_id_including_dead(XrrMirrorsFacade*, u32 host_id)
{ return M()->mirrors().client_id_including_dead(host_id); }

static u32 lua_mirrors_host_id(XrrMirrorsFacade*, u16 client_id)
{ return M()->mirrors().host_id(client_id); }

// ─── XrrAlife wrappers ───────────────────────────────────────────────
static void lua_alife_request_despawn(XrrAlifeFacade*, u16 se_id)
{ M()->request_entity_despawn(se_id); }

static u16 lua_alife_server_to_local(XrrAlifeFacade*, u16 local_id)
{ return M()->get_server_id_by_local_id(local_id); }

static u16 lua_alife_local_by_server(XrrAlifeFacade*, u16 server_id)
{ return M()->get_local_id_by_server_id(server_id); }

// Peer-side: translate a HOST world-item id into this peer's local alife id via
// the shared world-item mirror map (host runtime-spawned items get a fresh local
// id on the peer).  Returns 0xFFFF when the host id isn't mapped.  Used by task
// target resolution so a quest marker that names a host item id (e.g. the
// "Recover the tracking device" device) anchors on the peer's local copy.
static u16 lua_alife_local_item_by_host(XrrAlifeFacade*, u32 host_id)
{ return xrr_host_to_local_item_id(host_id); }

// Peer-side: translate a local stash-anchor id (a deployed sleeping-bag / tent
// bed the stash channel materialized) back to its host server id, so the peer
// can forward a pack-up despawn to the host. Stash anchors live in the stash
// channel's s_tracked map, not the world-item mirror map — GetServerIDByLocalID
// (player proxies) and GetLocalItemIDByHostID (world items) both miss them.
// Returns 0 when the id isn't a tracked stash anchor.
static u32 lua_alife_stash_host_id(XrrAlifeFacade*, u32 local_id)
{ return XrrPdaSync::stash_host_id(static_cast<u16>(local_id)); }

// Peer-side: squad-registry task anchor (Phase 2). host_id = squad srv id or
// its commander's srv id → local anchor (commander mirror or on-demand
// beacon); 0xFFFF when not a registry squad. Stamps a task-reference time so
// render() keeps the beacon alive while a task rides it.
static u16 lua_alife_squad_anchor(XrrAlifeFacade*, u32 host_id)
{ return XrrSquadSync::anchor_for_host_id(host_id); }

// Host-side: is this srv id a tracked squad (or its commander)? Gates the
// task drift re-broadcast — squad targets are tracked via the registry.
static bool lua_alife_host_id_is_squad(XrrAlifeFacade*, u32 host_id)
{ return XrrSquadSync::host_id_is_squad(host_id); }

static void lua_alife_peer_npc_killed(XrrAlifeFacade*, u32 host_id)
{ M()->rpc_peer_npc_killed(host_id); }

// Pins a peer-local shadow anchor (xrr_create_shadow_npc): never switches
// online (it's an invisible map-spot anchor, not a real entity) and never
// saves (a shadow baked into a peer quicksave resurrects outside the dedup
// registry as an untracked ghost). Done in C++ on the CSE base because the
// Lua can_switch_online binding is missing on several server-class luabind
// hierarchies (the quest-item shadow for "Recover stolen monolith equipment"
// threw "attempt to call method 'can_switch_online' (a nil value)", aborting
// the whole task handler).
static void lua_alife_pin_shadow(XrrAlifeFacade*, u16 se_id)
{
    if (!ai().get_alife()) return;
    CSE_ALifeDynamicObject* se = ai().alife().objects().object(se_id, true);
    if (!se) return;
    se->can_switch_online(false);
    se->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);
}

static void lua_alife_send_get_task(XrrAlifeFacade*, pcstr task, u32 giver_id, u16 stage, u32 target_id)
{ M()->rpc_get_task(task, giver_id, stage, target_id); }

static void lua_alife_send_forced_task_state(XrrAlifeFacade*, pcstr task_id, u8 state)
{ M()->rpc_forced_task_state(task_id, state); }

static void lua_alife_send_quest_list_request(XrrAlifeFacade*, u32 npc_host_id)
{ M()->rpc_quest_list_request(npc_host_id); }

static void lua_alife_send_quest_list_response(XrrAlifeFacade*, u32 conn, u32 npc_host_id, pcstr blob)
{
    size_t len = blob ? strlen(blob) : 0;
    M()->rpc_quest_list_response(conn, npc_host_id, blob, len);
}

static void lua_alife_send_quest_accept(XrrAlifeFacade*, pcstr task_id, u32 npc_host_id)
{ M()->rpc_quest_accept(task_id, npc_host_id, "", 0); }

// Same as SendQuestAccept but carries the peer's randomly-chosen fetch item so the
// host adopts it instead of re-rolling (shared-journal item agreement).
static void lua_alife_send_quest_accept_fetch(XrrAlifeFacade*, pcstr task_id, u32 npc_host_id,
                                              pcstr fetch_sec, u32 fetch_count)
{ M()->rpc_quest_accept(task_id, npc_host_id, fetch_sec, fetch_count); }

static void lua_alife_send_quest_skip(XrrAlifeFacade*, u32 npc_host_id)
{ M()->rpc_quest_skip(npc_host_id); }

// HOST_FACTION_SET — host commands one peer (by its OnQuestAccept sender conn, a u32
// connection handle) to change its TRUE faction locally. Used by the DRX cf-task
// redirect so the host's own actor stays unchanged. Host-only (rpc no-ops otherwise).
static void lua_alife_send_faction_set(XrrAlifeFacade*, u32 conn, pcstr community)
{ M()->rpc_host_faction_set(conn, community ? community : ""); }

static void lua_alife_send_quest_reward(XrrAlifeFacade*, pcstr task_id, s32 money,
                                        pcstr items_blob, pcstr gw_blob)
{ M()->rpc_quest_reward(task_id, money, items_blob, gw_blob); }

// HOST: Σ of all CONNECTED peers' holdings of `section`, read straight from the
// C++ peer_db. peer_db already mirrors every peer's FULL inventory (unfiltered
// PLAYER_INVENTORY snapshot + INV_ITEM_OP take/drop deltas, quest items included),
// so the host counts party fetch items directly instead of the peer pushing a
// duplicate histogram over the (now-retired) QUEST_FETCH_UPDATE channel. Counts
// one per item instance — matches Lua get_personal_item_count for every
// non-multiuse fetch section (ammo included: both count 1 per box). Returns 0 off
// the host (peer_db is host-only) and for callers that pass an empty section.
static u32 lua_alife_party_item_count(XrrAlifeFacade*, pcstr section)
{
    XrrNetManager* m = M();
    if (!section || !section[0] || !m || !m->is_host()) return 0;
    u32 total = 0;
    for (const auto& kv : m->peer_db())
    {
        const PeerPlayerData& pd = kv.second;
        if (!pd.connected) continue;
        for (const auto& item_kv : pd.inventory)
            if (xr_strcmp(item_kv.second.section.c_str(), section) == 0) ++total;
    }
    return total;
}

// HOST: distribute a fetch turn-in's remaining consume across peers. The host has
// already removed its own share; `count` is what's left to pull from the party.
// Walk connected peers and, for each holding `section`, send it a
// PARTY_ITEM_CONSUME for exactly its slice (capped at what peer_db says it holds),
// host-first until `count` is satisfied — so a peer's spare copy of a non-unique
// item is never over-removed. peer_db drives the per-peer counts (same store
// PartyItemCount reads). No-op off the host / empty section / zero count.
static void lua_alife_consume_party_items(XrrAlifeFacade*, pcstr section, u16 count)
{
    XrrNetManager* m = M();
    if (!section || !section[0] || !m || !m->is_host() || count == 0) return;
    u16 remaining = count;
    for (const auto& kv : m->peer_db())
    {
        if (remaining == 0) break;
        const PeerPlayerData& pd = kv.second;
        if (!pd.connected) continue;
        u16 have = 0;
        for (const auto& item_kv : pd.inventory)
            if (xr_strcmp(item_kv.second.section.c_str(), section) == 0) ++have;
        if (have == 0) continue;
        const u16 take = have < remaining ? have : remaining;
        m->rpc_party_item_consume(pd.netid, section, take);
        remaining -= take;
    }
}

static void lua_alife_send_stat_increment(XrrAlifeFacade*, pcstr netid_str, pcstr key, u8 count, s16 rank, s16 rep)
{ M()->rpc_stat_increment(xrr_str_to_u64(netid_str), key, count, rank, rep); }

static void lua_alife_send_stat_increment_all(XrrAlifeFacade*, pcstr key, u8 count, s16 rank, s16 rep)
{ M()->rpc_stat_increment_all(key, count, rank, rep); }

static void lua_alife_send_ranking_request(XrrAlifeFacade*, u32 actor_rank)
{ M()->rpc_ranking_request(actor_rank); }

static void lua_alife_send_ranking_response(XrrAlifeFacade*, u32 conn, pcstr blob, u32 blob_len)
{ M()->rpc_ranking_response(conn, blob ? blob : "", blob_len); }

static void lua_alife_send_pda_info(XrrAlifeFacade*, pcstr blob, u32 blob_len)
{
    M()->rpc_pda_info(blob ? blob : "", blob_len);
}

static void lua_alife_send_pda_action(XrrAlifeFacade*, u32 host_item_id, u8 msg_index, u8 action_type)
{ M()->rpc_pda_action(host_item_id, msg_index, action_type); }

static void lua_alife_send_rf_bind(XrrAlifeFacade*, pcstr blob, u32 blob_len)
{ M()->rpc_rf_bind(blob ? blob : "", blob_len); }

// ─── XrrWorld wrappers ───────────────────────────────────────────────
static void lua_world_send_interact(XrrWorldFacade*, u16 obj_id, u8 type, bool state)
{ M()->rpc_interact(obj_id, type, state); }

static void lua_world_send_door_state(XrrWorldFacade*, u16 obj_id, pcstr section)
{ M()->rpc_door_state(obj_id, section ? section : ""); }

static void lua_world_send_emission_psy(XrrWorldFacade*, bool is_psy, bool active,
                                        u32 y, u32 mo, u32 d, u32 h, u32 mi, u32 s)
{ M()->rpc_emission_psy(is_psy, active, y, mo, d, h, mi, s); }

static void lua_world_send_anomaly_zones(XrrWorldFacade*)
{ M()->rpc_anomaly_zones_sync(); }

static void lua_world_send_artifact_paths(XrrWorldFacade*)
{ M()->rpc_artifact_paths_sync(); }

static void lua_world_send_pulse_anomaly(XrrWorldFacade*, pcstr level, float x, float y, float z)
{ M()->rpc_pulse_anomaly(level ? level : "", x, y, z); }

static void lua_world_send_time_changed(XrrWorldFacade*)
{ M()->rpc_time_changed(); }

static void lua_world_send_weather_changed(XrrWorldFacade*, bool changed)
{ M()->rpc_weather_changed(changed); }

static void lua_world_send_hud_timer(XrrWorldFacade*, u8 action, pcstr timer_id,
                                     pcstr string_id, u8 type, u32 value_ms)
{ M()->rpc_hud_timer(action, timer_id ? timer_id : "", string_id ? string_id : "",
                     type, value_ms); }

static void lua_world_send_world_effector(XrrWorldFacade*, u8 kind, pcstr name,
                                          u16 id, u8 loop, float param)
{ M()->rpc_world_effector(kind, name ? name : "", id, loop, param); }

static void lua_world_send_peer_stash_deploy(XrrWorldFacade*, pcstr section,
    float x, float y, float z, u32 lvid, u16 gvid, pcstr hint, pcstr spot_type, pcstr item_section)
{ XrrPdaSync::send_peer_stash_deploy(section, x, y, z, lvid, gvid, hint, spot_type, item_section); }

// ── Mines sync (txr_mines.plant_bomb forwarding + per-mine metadata broadcast) ──
static void lua_world_send_peer_mine_plant(XrrWorldFacade*, pcstr section, u8 mode, u8 delay,
                                           float x, float y, float z, u32 lvid, u16 gvid)
{ M()->rpc_peer_mine_plant(section, mode, delay, x, y, z, lvid, gvid); }

static void lua_world_send_mine_sync(XrrWorldFacade*, u32 server_id, float exp_time, u8 mode)
{ M()->rpc_mine_sync(server_id, exp_time, mode); }

static void lua_world_send_mine_sync_to(XrrWorldFacade*, pcstr netid_str,
                                        u32 server_id, float exp_time, u8 mode)
{ M()->rpc_mine_sync_to(xrr_str_to_u64(netid_str), server_id, exp_time, mode); }

// Host: tag a just-planted mine so its _blow entity syncs through the world-item
// channel (level-static explosives stay excluded). Called before the mine onlines.
static void lua_world_mark_planted_explosive(XrrWorldFacade*, u32 id)
{ xrr_mark_planted_explosive(static_cast<u16>(id)); }

static void lua_world_broadcast_container(XrrWorldFacade*, u16 id, u8 kind)
{ xrr_broadcast_container_contents(id, kind); }

static void lua_world_send_peer_stash_cleaned(XrrWorldFacade*, u32 host_id)
{ XrrPdaSync::send_peer_stash_remove(host_id, "treasure"); }

// ── Sleep coordination (5m proximity gate + host-authoritative time skip) ──
static void lua_world_send_sleep_request(XrrWorldFacade*, u8 hours)
{ M()->rpc_sleep_request(hours); }

static void lua_world_broadcast_sleep_begin(XrrWorldFacade*, u8 hours)
{ M()->rpc_sleep_begin(hours); }

// ── Teleport sync (intra-level quest/dialog actor teleport) ──
// Patched xr_effects.teleport_actor resolves dest/heading from the patrol path,
// reads origin = current actor pos + gvid, then routes here. The local actor is
// moved only by OnTeleportApply (fired from apply_teleport_filtered).
// "No look path" is encoded as a sentinel heading (>= 9e9) so the luabind arity
// stays at the proven 9 (object + 8) instead of needing a separate bool arg.
static constexpr float XRR_TP_NO_DIR = 9.0e9f;

static void lua_net_send_teleport_all(XrrNetManager* mgr,
    float dx, float dy, float dz, float heading,
    float ox, float oy, float oz, int gvid)
{
    if (!mgr) return;
    const bool has_dir = heading < XRR_TP_NO_DIR;
    Fvector dest;   dest.set(dx, dy, dz);
    Fvector origin; origin.set(ox, oy, oz);
    mgr->send_teleport_all(dest, has_dir ? heading : 0.f, has_dir, origin, (u16)gvid);
}

static void lua_net_send_teleport_request(XrrNetManager* mgr,
    float dx, float dy, float dz, float heading,
    float ox, float oy, float oz, int gvid)
{
    if (!mgr) return;
    const bool has_dir = heading < XRR_TP_NO_DIR;
    Fvector dest;   dest.set(dx, dy, dz);
    Fvector origin; origin.set(ox, oy, oz);
    mgr->send_teleport_request(dest, has_dir ? heading : 0.f, has_dir, origin, (u16)gvid);
}

// ═══════════════════════════════════════════════════════════════════════

// Engine-bridge: single luabind registration entry point so
// script_engine_export.cpp needs no xrRazom internals.
void xrr_script_register(lua_State* L)
{
    XrrNetManager::script_register(L);
}

void XrrNetManager::script_register(lua_State* L)
{
    module(L)
    [
        // ── XrrNet() — session / connection ───────────────────────────
        class_<XrrNetManager>("XrrNetType")
            .def("IsHost",                   &XrrNetManager::is_host)
            .def("IsListening",              &lua_IsListening)
            .def("IsConnected",              &lua_IsConnected)
            .def("IsSteamMode",              &lua_IsSteamMode)
            .def("GetNickName",              &XrrNetManager::get_nickname)
            .def("SetNickName",              &XrrNetManager::set_nickname)
            .def("GetMySNETID",              &lua_GetMySNETID)
            .def("StartHost",                &XrrNetManager::start_host)
            .def("StartHostLAN",             &XrrNetManager::start_host_lan)
            .def("StartHostAuto",            &XrrNetManager::start_host_auto)
            .def("SetHostAutoConfig",        &XrrNetManager::set_host_auto_config)
            .def("Connect",                  &XrrNetManager::connect)
            .def("SetGameLoaded",            &XrrNetManager::set_game_loaded)
            .def("SetMaxPlayers",            &XrrNetManager::set_max_players)
            .def("SetFriendFire",            &XrrNetManager::set_friendly_fire)
            .def("SetDrawPlayerMarks",       &XrrNetManager::set_draw_player_marks)
            .def("SetShowNames",             &lua_SetShowNames)
            .def("SetShowNetHealth",         &lua_SetShowNetHealth)
            .def("SetTagDuration",           &lua_SetTagDuration)
            .def("SetChatSound",             &lua_SetChatSound)
            .def("SetNewsBroadcast",         &XrrNetManager::set_news_broadcast)
            .def("SetTeleportRadius",        &XrrNetManager::set_teleport_radius)
            .def("SendTeleportAll",          &lua_net_send_teleport_all)
            .def("SendTeleportRequest",      &lua_net_send_teleport_request)
            .def("Update",                   &XrrNetManager::tick)
            .def("EndSession",               &XrrNetManager::end_session)
            .def("ConsumePendingAutoRejoin", &XrrNetManager::consume_pending_auto_rejoin)
            .def("ConsumeShowConnecting",    &XrrNetManager::consume_show_connecting)
            .def("SetPendingError",          &XrrNetManager::set_pending_error)
            .def("PendingError",             &XrrNetManager::pending_error)
            .def("ClearPendingError",        &XrrNetManager::clear_pending_error)
            .def("BlockInfoPortion",         &XrrNetManager::block_info_portion)
            .def("PendingJoinFaction",       &XrrNetManager::pending_join_faction)
            .def("SendAchievementEarned",       &lua_SendAchievementEarned)
            .def("IsApplyingRemoteAchievement", &lua_IsApplyingRemoteAchievement)
            .def("IsApplyingRemoteInfo",        &lua_IsApplyingRemoteInfo)
            .def("SendRouteOpened",             &lua_SendRouteOpened)
            .def("SendEncyclopediaUnlocked",    &lua_SendEncyclopediaUnlocked)
            .def("SetLocalStatsBlob",           &XrrNetManager::set_local_stats_blob)
            .def("SetLocalConditionBlob",       &XrrNetManager::set_local_condition_blob),

        // ── XrrPlayers() — player proxy / peer data / animation ──────
        class_<XrrPlayersFacade>("XrrPlayersType")
            .def("SpawnPeerProxy",               &lua_players_spawn_proxy)
            .def("ReleasePeerProxy",             &lua_players_release_proxy)
            .def("IsPlayerDummy",                &lua_players_is_dummy)
            .def("PlayerDummyPeerNetid",         &lua_players_dummy_peer_netid)
            .def("EmitJoinSyncTo",               &lua_players_emit_join_sync)
            .def("HasPeerData",                  &lua_players_has_peer_data)
            .def("AnyPeerBeyond",                &lua_players_any_peer_beyond)
            .def("GetPeerFaction",               &lua_players_get_peer_faction)
            .def("SendLoadLevel",                &lua_players_send_load_level)
            .def("SendShowStart",                &lua_players_send_show_start)
            .def("SendPeerAnim",                 &lua_players_send_peer_anim)
            .def("SendPeerAnimItem",             &lua_players_send_peer_anim_item)
            .def("SendPeerAnimLoopItem",         &lua_players_send_peer_anim_loop_item)
            .def("SendCharacterSelect",          &lua_players_send_character_select)
            .def("SendPeerQuicksaveRequest",     &lua_players_send_quicksave_req)
            .def("SendPeerLoadLastSaveRequest",  &lua_players_send_load_last_save_req)
            .def("ForceSendInventorySnapshot",   &lua_players_force_send_inventory)
            .def("SendChat",                     &lua_players_send_chat)
            .def("SetChatInputOpen",             &lua_players_set_chat_input_open)
            .def("ReportDisguise",               &lua_players_report_disguise)
            .def("ReportFactionChange",          &lua_players_report_faction_change)
            // Disguise v2 — host-authoritative suspicion / exposure
            .def("ReportDisguiseInput",          &lua_players_report_disguise_input)
            .def("ProxyDisguiseFaction",         &lua_players_proxy_disguise_faction)
            .def("ProxyTrueFaction",             &lua_players_proxy_true_faction)
            .def("ProxyDisguiseItemFactor",      &lua_players_proxy_disguise_item_factor)
            .def("ProxyDisguiseSpike",           &lua_players_proxy_disguise_spike)
            .def("ExposeProxy",                  &lua_players_expose_proxy)
            .def("SendDisguiseSuspicion",        &lua_players_send_disguise_suspicion)
            .def("DisguiseSuspicion",            &lua_players_disguise_suspicion)
            .def("BroadcastMyDisguise",          &lua_players_broadcast_my_disguise)
            // Proxy host-id enumeration (host-side) — the disguise evaluator keys all
            // its per-proxy accessors on host_id (= the proxy's object id on the host).
            .def("GetPeerHostIdAt",              &lua_players_peer_host_id_at)
            // "Send To" inventory submenu (Tronex UIInventory monkey-patch)
            .def("GetPeerCount",                 &lua_players_peer_count)
            .def("GetPeerNetidAt",               &lua_players_peer_netid_at)
            .def("GetPeerLocalIdAt",             &lua_players_peer_local_id_at)
            .def("GetPeerLocalIdByConn",         &lua_players_peer_local_id_by_conn)
            .def("GetPeerNicknameAt",            &lua_players_get_peer_nickname_at)
            .def("GetPeerHealthAt",              &lua_players_get_peer_health_at)
            .def("SendGiveItem",                 &lua_players_send_give_item)
            // NPC-reaction (xr_meet) peer posture queries (xrr_patch_meet)
            .def("IsProxySafemode",              &lua_players_proxy_safemode)
            .def("IsProxyWeaponStrapped",        &lua_players_proxy_strapped)
            // Warfare auto-capture (host-side multi-actor proximity + peer tip)
            .def("NearestPlayerInRangeXZ",       &lua_players_nearest_in_range_xz)
            .def("SendWarfareTip",               &lua_players_send_warfare_tip),

        // ── XrrMirrors() — mirror NPC registry ───────────────────────
        class_<XrrMirrorsFacade>("XrrMirrorsType")
            .def("Remove",    &lua_mirrors_remove)
            .def("ClientId",  &lua_mirrors_client_id)
            .def("ClientIdIncludingDead", &lua_mirrors_client_id_including_dead)
            .def("HostId",    &lua_mirrors_host_id),

        // ── XrrAlife() — entity lifecycle / ID mapping ───────────────
        class_<XrrAlifeFacade>("XrrAlifeType")
            .def("RequestEntityDespawn",  &lua_alife_request_despawn)
            .def("GetServerIDByLocalID",  &lua_alife_server_to_local)
            .def("GetLocalIDByServerID",  &lua_alife_local_by_server)
            .def("GetLocalItemIDByHostID", &lua_alife_local_item_by_host)
            .def("StashHostId",           &lua_alife_stash_host_id)
            .def("SquadAnchor",           &lua_alife_squad_anchor)
            .def("HostIdIsSquad",         &lua_alife_host_id_is_squad)
            .def("PinShadow",             &lua_alife_pin_shadow)
            .def("SendPeerNpcKilled",     &lua_alife_peer_npc_killed)
            .def("SendGetTask",              &lua_alife_send_get_task)
            .def("SendForcedTaskState",      &lua_alife_send_forced_task_state)
            .def("SendQuestListRequest",     &lua_alife_send_quest_list_request)
            .def("SendQuestListResponse",    &lua_alife_send_quest_list_response)
            .def("SendQuestAccept",          &lua_alife_send_quest_accept)
            .def("SendQuestAcceptFetch",     &lua_alife_send_quest_accept_fetch)
            .def("SendQuestSkip",            &lua_alife_send_quest_skip)
            .def("SendFactionSet",           &lua_alife_send_faction_set)
            .def("SendQuestReward",          &lua_alife_send_quest_reward)
            .def("PartyItemCount",           &lua_alife_party_item_count)
            .def("ConsumePartyItems",        &lua_alife_consume_party_items)
            .def("SendStatIncrement",        &lua_alife_send_stat_increment)
            .def("SendStatIncrementAll",     &lua_alife_send_stat_increment_all)
            .def("SendRankingRequest",       &lua_alife_send_ranking_request)
            .def("SendRankingResponse",      &lua_alife_send_ranking_response)
            .def("SendPdaInfo",              &lua_alife_send_pda_info)
            .def("SendPdaAction",            &lua_alife_send_pda_action)
            .def("SendRfBind",               &lua_alife_send_rf_bind),

        // ── XrrWorld() — world state sync RPCs ───────────────────────
        class_<XrrWorldFacade>("XrrWorldType")
            .def("SendInteract",             &lua_world_send_interact)
            .def("SendDoorState",            &lua_world_send_door_state)
            .def("SendEmissionPsy",          &lua_world_send_emission_psy)
            .def("SendAnomalyZonesSync",     &lua_world_send_anomaly_zones)
            .def("SendArtifactPathsSync",    &lua_world_send_artifact_paths)
            .def("SendPulseAnomaly",         &lua_world_send_pulse_anomaly)
            .def("SendTimeChanged",          &lua_world_send_time_changed)
            .def("SendWeatherChanged",       &lua_world_send_weather_changed)
            .def("SendHudTimer",             &lua_world_send_hud_timer)
            .def("SendWorldEffector",        &lua_world_send_world_effector)
            .def("SendPeerStashDeploy",      &lua_world_send_peer_stash_deploy)
            .def("SendPeerStashCleaned",     &lua_world_send_peer_stash_cleaned)
            .def("BroadcastContainerContents", &lua_world_broadcast_container)
            .def("SendPeerMinePlant",        &lua_world_send_peer_mine_plant)
            .def("SendMineSync",             &lua_world_send_mine_sync)
            .def("SendMineSyncTo",           &lua_world_send_mine_sync_to)
            .def("MarkPlantedExplosive",     &lua_world_mark_planted_explosive)
            .def("SendSleepRequest",         &lua_world_send_sleep_request)
            .def("BroadcastSleepBegin",      &lua_world_broadcast_sleep_begin),

        // ── Global accessors ─────────────────────────────────────────
        def("XrrNet",     &lua_XrrNet),
        def("XrrPlayers", &lua_XrrPlayers),
        def("XrrMirrors", &lua_XrrMirrors),
        def("XrrAlife",   &lua_XrrAlife),
        def("XrrWorld",   &lua_XrrWorld),
        def("xrr_force_destroy_object",       static_cast<void(*)(u16)>(&xrr_force_destroy_object)),
        def("xrr_release_entity",             &xrr_release_entity),
        def("xrr_set_news_sound",             &xrr_set_news_sound),
        def("xrr_pending_npc_lock_host_id",   &xrr_pending_npc_lock_host_id),
        def("xrr_spawn_actor_item",           &xrr_spawn_section_into_actor)
    ];
}
