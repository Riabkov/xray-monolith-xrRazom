#include "stdafx.h"
#include "pch_script.h"
#include "xrr_disguise_sync.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "../player/xrr_player_manager.h"   // xrr_peer_data_for_proxy / _for_conn
#include "../ai/xrr_ai_broadcast.h"         // alive-NPC registry (disguise evaluator walk)
#include "../player/xrr_peer_data.h"
#include "Level.h"
#include "Actor.h"
#include "entity.h"               // CEntity::ChangeTeam / g_Squad / g_Group (disguise apply)
#include "InventoryOwner.h"
#include "relation_registry.h"
#include "alife_registry_wrappers.h"
#include "relation_registry_defs.h"
#include "character_community.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "alife_graph_registry.h"
#include "alife_graph_registry_inline.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "ai/stalker/ai_stalker.h"          // CAI_Stalker (personal-goodwill walk)
#include "../../xrEngine/xr_object_list.h"  // Level().Objects walk
#include "memory_manager.h"                  // disguise v2 evaluator: NPC vision + enemy pick
#include "visual_memory_manager.h"
#include "enemy_manager.h"
#include "script_engine.h"                   // ai().script_engine().lua() — expose-penalty callout
#include "character_info.h"                  // CCharacterInfo::Community() (NPC community read)

// PEER_DISGUISE: apply a peer's disguise community onto its proxy. The disguise
// effect is just a community swap (vanilla gameplay_disguise.set_comm); NPCs then
// re-evaluate hostility through the relation system, but those NPCs run on the
// HOST against the proxy — so the host must mirror the swap onto it here.

void xrr_apply_disguise_community(u16 obj_id, pcstr bare_community)
{
    if (!bare_community || !bare_community[0]) return;

    CObject* obj = Level().Objects.net_Find(obj_id);
    CInventoryOwner* iown = smart_cast<CInventoryOwner*>(obj);
    CEntity*         ent  = smart_cast<CEntity*>(obj);
    if (!iown || !ent) return;

    // Proxies (like the actor) carry an "actor_<faction>" community; the peer reports
    // the bare name. Replicate SetCharacterCommunity (SetCommunity + ChangeTeam),
    // preserving the proxy's current squad/group.
    string128 full;
    strconcat(sizeof(full), full, "actor_", bare_community);

    CHARACTER_COMMUNITY community;
    community.set(full);
    if (community.index() < 0) return;

    iown->SetCommunity(community.index());
    ent->ChangeTeam(community.team(), ent->g_Squad(), ent->g_Group());
}

// Spawn-time counterpart of xrr_apply_disguise_community, for a proxy CSE not
// online yet: switch_online creates the client CObject asynchronously, so a
// live-entity apply from the spawn call stack always misses. Seeding
// m_community_index/s_team here lets net_Spawn pick the community up natively.
void xrr_seed_cse_community(CSE_Abstract* se, pcstr bare_community)
{
    if (!se || !bare_community || !bare_community[0]) return;

    auto* trader   = smart_cast<CSE_ALifeTraderAbstract*>(se);
    auto* creature = smart_cast<CSE_ALifeCreatureAbstract*>(se);
    if (!trader || !creature) return;

    string128 full;
    strconcat(sizeof(full), full, "actor_", bare_community);

    CHARACTER_COMMUNITY community;
    community.set(full);
    if (community.index() < 0) return;

    trader->m_community_index = community.index();
    creature->s_team          = community.team();
}

void xrr_send_peer_disguise_report(XrrNetManager* mgr, pcstr community, bool is_disguised)
{
    if (mgr->is_host()) return;              // host disguise is native; v2 handles mirrors
    if (!mgr->is_connected_to_host()) return;

    XrrWriter w;
    w.w_u8(is_disguised ? 1 : 0);
    w.w_str(community ? community : "");
    mgr->send_to_host_reliable(XrrMsgType::PEER_DISGUISE, w.buf);
}

// Peer→host only (the sender above no-ops on the host), so this is only ever
// reached on the host, with a peer `sender`.
void xrr_handle_peer_disguise(XrrReader& rd, HSteamNetConnection sender)
{
    const u8   is_disguised = rd.r_u8();
    XrrStrView comm         = rd.r_str();

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    u64 netid = 0;
    PeerPlayerData* pd = xrr_peer_data_for_conn(mgr, sender, &netid);
    if (netid == 0) return;

    const xr_string bare(comm.ptr, comm.len);

    // Record runtime-only — NEVER write pd->faction (the persisted true faction).
    // Empty disguise_faction == not disguised; re-applied on the proxy's next spawn.
    if (pd)
        pd->disguise_faction = is_disguised ? bare : xr_string();

    // Apply onto the live proxy so the host-run NPCs around the peer re-evaluate it.
    const u32 proxy_id = mgr->player_dummy_host_id(netid);
    if (proxy_id != 0 && !bare.empty())
        xrr_apply_disguise_community(static_cast<u16>(proxy_id), bare.c_str());

    // Multi-peer cosmetic: relay to every OTHER peer so their local mirror of this peer
    // shows the same community (carries whatever arrived — disguise faction or, on revert,
    // the true faction). The host's own NPCs already reacted via the proxy apply above.
    xrr_send_disguise_mirror(mgr, netid, bare.c_str());
}

// PEER_FACTION_CHANGE: persist a peer's permanent true-faction change. Unlike a
// disguise (runtime-only), a true-faction change (vanilla set_actor_true_community)
// is permanent — it must update PeerPlayerData::faction so the proxy respawns
// from it after save/load or rejoin. The sidecar already serializes it here.

void xrr_send_peer_faction_change(XrrNetManager* mgr, pcstr community)
{
    if (mgr->is_host()) return;
    if (!mgr->is_connected_to_host()) return;

    XrrWriter w;
    w.w_str(community ? community : "");
    mgr->send_to_host_reliable(XrrMsgType::PEER_FACTION_CHANGE, w.buf);
}

void xrr_handle_peer_faction_change(XrrReader& rd, HSteamNetConnection sender)
{
    XrrStrView comm = rd.r_str();

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    u64 netid = 0;
    PeerPlayerData* pd = xrr_peer_data_for_conn(mgr, sender, &netid);
    if (netid == 0) return;

    const xr_string bare(comm.ptr, comm.len);
    if (bare.empty()) return;
    if (!pd) return;

    if (pd->faction == bare) return;     // idempotent — peer seeds + may resend the same value
    pd->faction = bare;                  // PERSISTED true faction; proxy (re)spawns from this

    // Apply onto the live proxy + mirror to other peers only when the peer isn't
    // disguised right now — a disguise owns the live community until it reverts, and the
    // revert/expose path re-asserts pd->faction (now the new one). When not disguised the
    // disguise poller carries the same change too; this apply is idempotent.
    const u32 proxy_id = mgr->player_dummy_host_id(netid);
    if (proxy_id != 0 && pd->disguise_faction.empty())
    {
        xrr_apply_disguise_community(static_cast<u16>(proxy_id), bare.c_str());
        xrr_send_disguise_mirror(mgr, netid, bare.c_str());
    }
}

// HOST_FACTION_SET: peer applies a host-commanded true-faction change. The host
// redirects a DRX cf-task's faction change here so its own actor stays unchanged;
// Lua applies it via vanilla gameplay_disguise.update_default, and the peer's
// faction poll reports it back through the normal PEER_FACTION_CHANGE path.
void xrr_send_host_faction_set(XrrNetManager* mgr, HSteamNetConnection conn, pcstr community)
{
    if (!mgr->is_host()) return;

    XrrWriter w;
    w.w_str(community ? community : "");
    mgr->send_rpc_to_conn(conn, XrrMsgType::HOST_FACTION_SET, w.buf);
}

void xrr_handle_host_faction_set(XrrReader& rd, lua_State* L)
{
    XrrStrView comm = rd.r_str();
    lua_pushlstring(L, comm.ptr, comm.len);
    xrr_lua_call_safe(L, "OnHostFactionSet", 1);
}

// Disguise v2: host-authoritative suspicion / exposure. The host evaluates
// vanilla's suspicion formula against each disguised proxy: awareness/distance/
// stay_time/best_enemy run host-side (Lua, xrr_patch_disguise) against the real
// NPCs; the actor-owned half (item_factor + spike) arrives via PEER_DISGUISE_INPUT.

void xrr_send_peer_disguise_input(XrrNetManager* mgr, u8 item_factor, u8 spike)
{
    if (mgr->is_host()) return;
    if (!mgr->is_connected_to_host()) return;

    XrrWriter w;
    w.w_u8(item_factor);
    w.w_u8(spike);
    mgr->send_to_host_unreliable(XrrMsgType::PEER_DISGUISE_INPUT, w.buf);
}

void xrr_handle_peer_disguise_input(XrrReader& rd, HSteamNetConnection sender)
{
    const u8 item_factor = rd.r_u8();
    const u8 spike       = rd.r_u8();

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    if (PeerPlayerData* pd = xrr_peer_data_for_conn(mgr, sender))
    {
        pd->disguise_item_factor = item_factor;
        pd->disguise_spike       = spike;
        pd->disguise_input_seen  = true;   // evaluator gate: fresh inputs for this proxy incarnation
    }
}

void xrr_handle_disguise_expose(XrrReader& rd, lua_State* L)
{
    const u8   is_enem = rd.r_u8();
    const s32  rep_hit = rd.r_s32();
    XrrStrView comm    = rd.r_str();

    // Peer-side: run the local half of vanilla expose_actor (revert community, apply
    // the personal reputation hit, show the banner). Lua owns it because set_comm /
    // game_statistics / actor_menu are all Lua — no DLL→Lua→DLL loop (this is a pure
    // host→peer command, the callback does not call back into C++).
    lua_pushboolean(L, is_enem ? 1 : 0);
    lua_pushinteger(L, rep_hit);
    lua_pushlstring(L, comm.ptr, comm.len);
    xrr_lua_call_safe(L, "OnDisguiseExpose", 3);
}

// Peer-side: seed/arm the local disguise state at (re)spawn. Lua owns the apply
// (gameplay_disguise.set_comm + the reporter arm live there); like DISGUISE_EXPOSE
// this is a pure host→peer command — the callback does not call back into C++.
void xrr_send_disguise_restore(XrrNetManager* mgr, u64 peer_netid, pcstr community)
{
    if (!mgr->is_host()) return;

    XrrWriter w;
    w.w_str(community ? community : "");
    mgr->send_rpc_to(peer_netid, XrrMsgType::DISGUISE_RESTORE, w.buf);
}

void xrr_handle_disguise_restore(XrrReader& rd, lua_State* L)
{
    XrrStrView comm = rd.r_str();
    lua_pushlstring(L, comm.ptr, comm.len);
    xrr_lua_call_safe(L, "OnDisguiseRestore", 1);
}

const char* xrr_proxy_disguise_faction(u32 proxy_id)
{
    PeerPlayerData* pd = xrr_peer_data_for_proxy(proxy_id);
    return (pd && !pd->disguise_faction.empty()) ? pd->disguise_faction.c_str() : "";
}

const char* xrr_proxy_true_faction(u32 proxy_id)
{
    PeerPlayerData* pd = xrr_peer_data_for_proxy(proxy_id);
    return (pd && !pd->faction.empty()) ? pd->faction.c_str() : "";
}

u8 xrr_proxy_disguise_item_factor(u32 proxy_id)
{
    PeerPlayerData* pd = xrr_peer_data_for_proxy(proxy_id);
    return pd ? pd->disguise_item_factor : u8(100);
}

u8 xrr_proxy_disguise_spike(u32 proxy_id)
{
    PeerPlayerData* pd = xrr_peer_data_for_proxy(proxy_id);
    return pd ? pd->disguise_spike : u8(0);
}

// DISGUISE_EXPOSE — host tells the owning peer its disguise was seen through. Host
// already reverted the proxy community + applied faction-matrix hits; peer runs the
// LOCAL half of vanilla expose_actor (community revert, reputation hit, banner).
// Reliable — a missed exposure would desync the peer's disguise state from host's.
static void send_disguise_expose(XrrNetManager* mgr, u64 peer_netid, u8 is_enem,
                                 s32 rep_hit, pcstr npc_community)
{
    XrrWriter w;
    w.w_u8(is_enem);
    w.w_s32(rep_hit);
    w.w_str(npc_community ? npc_community : "");
    mgr->send_rpc_to(peer_netid, XrrMsgType::DISGUISE_EXPOSE, w.buf);
}

void xrr_expose_proxy(u16 proxy_id, u8 is_enem, s32 rep_hit, const char* npc_community)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    PeerPlayerData* pd = xrr_peer_data_for_proxy(proxy_id);
    if (!pd) return;

    // Revert the proxy to its true community (drops the disguise) so host-run NPCs
    // re-evaluate it as the real faction, and clear the runtime disguise so a respawn
    // doesn't re-assert it.
    const xr_string true_faction = pd->faction;
    pd->disguise_faction.clear();
    pd->disguise_item_factor = 100;
    pd->disguise_spike       = 0;
    if (!true_faction.empty())
        xrr_apply_disguise_community(proxy_id, true_faction.c_str());

    // Notify the owning peer to run the local half of expose_actor.
    const u64 netid = mgr->player_dummy_peer_netid(proxy_id);
    if (netid != 0)
        send_disguise_expose(mgr, netid, is_enem, rep_hit,
                             npc_community ? npc_community : "");
}

// Peer-side cache of the host-computed suspicion meter for this peer's own proxy. A peer
// has exactly one proxy (itself), so a single value suffices. Read by the peer's vanilla
// disguise-bar override (xrr_patch_disguise) via the DisguiseSuspicion binding.
static u8 g_peer_disguise_suspicion = 0;

void xrr_handle_disguise_suspicion(XrrReader& rd)
{
    g_peer_disguise_suspicion = rd.r_u8();
}

u8 xrr_peer_disguise_suspicion()
{
    return g_peer_disguise_suspicion;
}

// Unreliable + sent only on change: a dropped sample just delays one bar step (the
// bar slides toward the target anyway). Addressed by connection because there is no
// send_rpc_to_*_unreliable lane — the peers() scan below is that lane's stand-in.
void xrr_send_disguise_suspicion(u16 proxy_id, u8 suspicion)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;
    const u64 netid = mgr->player_dummy_peer_netid(proxy_id);
    if (netid == 0) return;

    for (const auto& p : mgr->get_player_manager()->peers())
    {
        if (p.netid != netid) continue;
        XrrWriter w;
        w.w_u8(suspicion);
        mgr->send_rpc_to_conn_unreliable(p.conn, XrrMsgType::DISGUISE_SUSPICION, w.buf);
        return;
    }
}

// Host suspicion evaluator. An O(proxies x stalkers) sweep, so it self-throttles
// to ~4 Hz and gates on host + peers + config. The faction-matrix penalty stays
// in Lua (XrrDisguiseExposePenalty): there is no C++ relation table to run it on.

namespace
{
    struct DisguiseHostCfg
    {
        bool  loaded             = false;   // set by the Lua config push
        float break_point        = 90.f;
        float usual_memory_limit = 10.f;
        float enemy_memory_limit = 30.f;
        float memory_multi       = 10.f;
        bool  distance_en        = true;  float distance_factor  = 5.f;
        bool  stay_time_en       = true;  float stay_time_factor = 20.f;
        bool  speed_en           = true;  float speed_factor     = 1.f;
        float awareness[6]       = { 1.f, 1.f, 1.f, 1.1f, 1.2f, 1.3f };
    };
    DisguiseHostCfg s_dcfg;

    constexpr float XRR_DISGUISE_SUSP_COOL = 5.f;     // per-tick meter cooldown
    constexpr int   XRR_DISGUISE_ALLY_GW   = 1000;    // ally-exemption pin
    constexpr int   XRR_FACTION_ENEMIES    = -1000;   // game_relations.ENEMIES

    struct DisguiseNpcEntry
    {
        bool  is_enem    = false;
        float awareness  = 1.f;
        u32   memo_ms    = 0;    // memory window (multiplied ×memory_multi on expose)
        u32   first_seen = 0;
        u32   last_seen  = 0;
    };

    struct DisguiseProxyMem
    {
        xr_map<u16, DisguiseNpcEntry> npcs;
        float   highest_value = 0.f;
        u16     highest_id    = u16(-1);
        bool    has_old_pos   = false;
        Fvector old_pos       = {};
        u32     last_tg       = 0;
        s32     last_sent     = -1;
        bool    allies_pinned = false;
    };

    xr_map<u16, DisguiseProxyMem> s_disguise_mem;
    u32 s_disguise_next_tg = 0;

    // vanilla game_relations.is_factions_enemies
    bool disg_factions_enemies(pcstr a, pcstr b)
    {
        if (!a || !a[0] || !b || !b[0]) return false;
        if (std::strcmp(a, "none") == 0 || std::strcmp(b, "none") == 0) return false;
        CHARACTER_COMMUNITY ca; ca.set(a);
        CHARACTER_COMMUNITY cb; cb.set(b);
        if (ca.index() < 0 || cb.index() < 0) return false;
        return RELATION_REGISTRY().GetCommunityRelation(ca.index(), cb.index()) <= XRR_FACTION_ENEMIES;
    }

    // vanilla gameplay_disguise.get_npc_awareness — first "_N" substring wins
    float disg_npc_awareness(pcstr sec)
    {
        if (!sec) return 1.f;
        static const char* keys[6] = { "_0", "_1", "_2", "_3", "_4", "_5" };
        for (int i = 0; i < 6; ++i)
            if (std::strstr(sec, keys[i])) return s_dcfg.awareness[i];
        return 1.f;
    }

    float disg_exam_distance(const Fvector& proxy_pos, const Fvector& npc_pos)
    {
        if (!s_dcfg.distance_en) return 1.f;
        float d = proxy_pos.distance_to(npc_pos);
        if (d < 1.f) d = 1.f;
        return (d < s_dcfg.distance_factor) ? (s_dcfg.distance_factor / d) : 1.f;
    }

    float disg_exam_stay_time(u32 first_ms, u32 last_ms)
    {
        if (!s_dcfg.stay_time_en) return 1.f;
        const float stay = float(last_ms - first_ms) / 1000.f;
        return (stay > s_dcfg.stay_time_factor) ? (stay / s_dcfg.stay_time_factor) : 1.f;
    }

    float disg_exam_speed(float speed_mps)
    {
        if (!s_dcfg.speed_en) return 1.f;
        const float s = (speed_mps > 1.f && speed_mps < 10.f) ? std::floor(speed_mps) : 1.f;
        return ((9.f + s) / 10.f) * s_dcfg.speed_factor;
    }

    s32 disg_calc_suspicion(CAI_Stalker* npc, u16 proxy_id, float awareness,
                            float item_factor, float spike, float stay, float dist, float speed)
    {
        const CEntityAlive* be = npc->memory().enemy().selected();
        const float discount = (be && be->ID() != proxy_id) ? 50.f : 0.f;
        float susp = awareness * (stay * dist * speed) * item_factor + spike - discount;
        if (susp < 1.f)   susp = 1.f;
        if (susp > 100.f) susp = 100.f;
        return static_cast<s32>(std::floor(susp));
    }

    void disg_expire_memory(DisguiseProxyMem& mem, u32 now_ms)
    {
        for (auto it = mem.npcs.begin(); it != mem.npcs.end(); )
        {
            if (now_ms - it->second.last_seen > it->second.memo_ms)
            {
                if (it->first == mem.highest_id)
                {
                    mem.highest_value = 0.f;
                    mem.highest_id    = u16(-1);
                }
                it = mem.npcs.erase(it);
            }
            else
                ++it;
        }
        if (mem.highest_value < 0.f)   mem.highest_value = 0.f;
        if (mem.highest_value > 100.f) mem.highest_value = 100.f;
        if (mem.highest_value == 0.f)  mem.highest_id = u16(-1);
    }

    // Feed the owning peer's vanilla disguise bar with the host-computed meter (on change).
    void disg_push_suspicion(u16 proxy_id, DisguiseProxyMem& mem)
    {
        const s32 v = static_cast<s32>(std::floor(mem.highest_value));
        if (v != mem.last_sent)
        {
            mem.last_sent = v;
            xrr_send_disguise_suspicion(proxy_id, static_cast<u8>(v));
        }
    }

    // Ally-exemption revert: unpin the host actor's + companions' forced goodwill
    // once the proxy is no longer disguised, letting the true (friendly) community
    // govern again.
    void disg_unpin_allies(XrrNetManager* mgr, u16 proxy_id, DisguiseProxyMem& mem)
    {
        if (!mem.allies_pinned) return;
        mem.allies_pinned = false;
        if (!Level().Objects.net_Find(proxy_id)) return;   // proxy already gone

        if (CActor* a = Actor())
            RELATION_REGISTRY().SetGoodwill(a->ID(), proxy_id, 0);

        const u32 n = Level().Objects.o_count();
        for (u32 i = 0; i < n; ++i)
        {
            CObject* o = Level().Objects.o_get_by_iterator(i);
            if (!o || mgr->is_player_dummy_local(static_cast<u16>(o->ID()))) continue;
            CAI_Stalker* st = smart_cast<CAI_Stalker*>(o);
            if (!st || !st->g_Alive()) continue;
            CInventoryOwner* io = smart_cast<CInventoryOwner*>(o);
            if (io && io->HasInfo("npcx_is_companion"))
                RELATION_REGISTRY().SetGoodwill(st->ID(), proxy_id, 0);
        }
    }

    // Faction-matrix relation/goodwill hits live in Lua (game_relations tables);
    // returns the reputation hit xrr_expose_proxy forwards to the owning peer.
    s32 disg_lua_expose_penalty(pcstr comm, pcstr true_faction, bool is_enem)
    {
        lua_State* L = ai().script_engine().lua();
        if (!L) return 0;
        lua_getglobal(L, "XrrDisguiseExposePenalty");
        if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return 0; }
        lua_pushstring(L, comm ? comm : "");
        lua_pushstring(L, true_faction ? true_faction : "");
        lua_pushboolean(L, is_enem ? 1 : 0);
        if (!xrr_lua_pcall(L, 3, 1, "XrrDisguiseExposePenalty")) return 0;
        const s32 rep_hit = static_cast<s32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        return rep_hit;
    }

    void disg_host_expose(u16 proxy_id, pcstr comm, bool is_enem, pcstr true_faction,
                          DisguiseProxyMem& mem)
    {
        const s32 rep_hit = disg_lua_expose_penalty(comm, true_faction, is_enem);

        // Long-term memory: keep watchers remembering this proxy (re-disguise stays
        // exposed while remembered — the evaluator re-fires expose immediately if
        // still seen). Capped at 24h: repeated exposes multiply ×memory_multi each
        // time and would overflow u32 (UB on the float→u32 cast) in a long session.
        for (auto& kv : mem.npcs)
        {
            const float grown = kv.second.memo_ms * s_dcfg.memory_multi;
            kv.second.memo_ms = (grown > 86400000.f) ? 86400000u : static_cast<u32>(grown);
        }
        mem.highest_value = 0.f;
        mem.highest_id    = u16(-1);
        disg_push_suspicion(proxy_id, mem);   // drop the peer's bar to empty on exposure

        // Revert the proxy community + tell the owning peer to run the local half.
        xrr_expose_proxy(proxy_id, is_enem ? 1 : 0, rep_hit, comm);
        Msg("[xrRazom] disguise expose: proxy=%u caught-by-comm=%s is_enem=%d rep_hit=%d",
            static_cast<u32>(proxy_id), comm ? comm : "", is_enem ? 1 : 0, rep_hit);
    }

    void disg_cool_and_expire(XrrNetManager* mgr, u16 proxy_id, DisguiseProxyMem& mem, u32 now_ms)
    {
        mem.highest_value -= XRR_DISGUISE_SUSP_COOL;
        if (mem.highest_value < 0.f) mem.highest_value = 0.f;
        disg_expire_memory(mem, now_ms);
        disg_push_suspicion(proxy_id, mem);
        disg_unpin_allies(mgr, proxy_id, mem);   // proxy no longer disguised
        if (mem.highest_value == 0.f && mem.npcs.empty())
            s_disguise_mem.erase(proxy_id);      // mem dangles — caller must not touch it
    }

    void disg_eval_proxy(XrrNetManager* mgr, u16 proxy_id, pcstr disg, u32 tg)
    {
        CObject*      po  = Level().Objects.net_Find(proxy_id);
        CGameObject*  pgo = po ? smart_cast<CGameObject*>(po) : nullptr;
        CEntityAlive* pea = po ? smart_cast<CEntityAlive*>(po) : nullptr;
        if (!pgo || !pea || !pea->g_Alive())
        {
            s_disguise_mem.erase(proxy_id);
            return;
        }

        DisguiseProxyMem& mem = s_disguise_mem[proxy_id];
        const Fvector proxy_pos = po->Position();

        // speed: derive from the proxy's own movement (host owns the proxy transform)
        const float dt = mem.last_tg ? float(tg - mem.last_tg) / 1000.f : 0.f;
        float speed_mps = 1.f;
        if (mem.has_old_pos && dt > 0.f)
            speed_mps = proxy_pos.distance_to(mem.old_pos) / dt;
        mem.old_pos     = proxy_pos;
        mem.has_old_pos = true;
        mem.last_tg     = tg;

        // Ally-exemption: the host player sees through the disguise (companions are
        // pinned in the loop below). Marked before any early expose return so the
        // revert path always unpins.
        if (CActor* a = Actor())
            RELATION_REGISTRY().ForceSetGoodwill(a->ID(), proxy_id, XRR_DISGUISE_ALLY_GW);
        mem.allies_pinned = true;

        pcstr       true_faction = xrr_proxy_true_faction(proxy_id);
        const float item_factor  = static_cast<float>(xrr_proxy_disguise_item_factor(proxy_id));
        const float spike        = static_cast<float>(xrr_proxy_disguise_spike(proxy_id));

        // Iterate the AI broadcaster's alive-NPC registry instead of all of
        // Level().Objects: same stalker population (dummies never enter it,
        // monsters filtered by the cached classification) but a fraction of
        // the entries and no per-object smart_cast chain.
        for (const auto& kv : mgr->ai_broadcast().alive_npcs())
        {
            const u16 id = static_cast<u16>(kv.first);
            if (mgr->is_player_dummy_local(id)) continue;   // skip all proxies (incl. self)
            CObject* o = Level().Objects.net_Find(id);
            if (!o) continue;
            const NpcClass& nc = kv.second;
            // The cached classification is only trusted for the pointer it was
            // made for (id reuse recreates the object) — cast directly on
            // mismatch instead of mutating the broadcaster's cache from here.
            CAI_Stalker* st = (nc.classified && nc.obj == o)
                ? (nc.is_stalker ? static_cast<CAI_Stalker*>(nc.mon) : nullptr)
                : smart_cast<CAI_Stalker*>(o);
            if (!st || !st->g_Alive()) continue;
            CInventoryOwner* io = st;   // CAI_Stalker is-a CInventoryOwner

            if (io->HasInfo("npcx_is_companion"))
            {
                // Ally-exemption: a companion sees through the disguise (friendly
                // regardless of community, even before it has LOS) and never builds
                // suspicion.
                RELATION_REGISTRY().ForceSetGoodwill(id, proxy_id, XRR_DISGUISE_ALLY_GW);
                continue;
            }
            if (!st->memory().visual().visible_now(pgo)) continue;

            pcstr comm = io->CharacterInfo().Community().id().c_str();

            auto it = mem.npcs.find(id);
            if (it == mem.npcs.end())
            {
                DisguiseNpcEntry e;
                e.is_enem = disg_factions_enemies(true_faction, comm);
                const float limit = e.is_enem ? s_dcfg.enemy_memory_limit
                                              : s_dcfg.usual_memory_limit;
                e.memo_ms   = static_cast<u32>(limit * 1000.f * ::Random.randF(0.8f, 1.2f));
                e.awareness = disg_npc_awareness(st->cNameSect().c_str());
                e.first_seen = tg;
                it = mem.npcs.emplace(id, e).first;
            }
            DisguiseNpcEntry& e = it->second;
            e.last_seen = tg;

            // Only suspicious if the NPC isn't already a natural enemy of the disguise.
            if (!disg_factions_enemies(disg, comm))
            {
                const float stay  = disg_exam_stay_time(e.first_seen, e.last_seen);
                const float dist  = disg_exam_distance(proxy_pos, o->Position());
                const float speed = disg_exam_speed(speed_mps);
                const s32   susp  = disg_calc_suspicion(st, proxy_id, e.awareness,
                                                        item_factor, spike, stay, dist, speed);

                if (float(susp) > mem.highest_value)
                {
                    mem.highest_value = float(susp);
                    mem.highest_id    = id;
                }
                else if (id == mem.highest_id && float(susp) < mem.highest_value)
                    mem.highest_value -= XRR_DISGUISE_SUSP_COOL;

                if (mem.highest_value > s_dcfg.break_point)
                {
                    disg_host_expose(proxy_id, comm, e.is_enem, true_faction, mem);
                    return;
                }
            }
        }

        disg_expire_memory(mem, tg);
        disg_push_suspicion(proxy_id, mem);
    }
} // namespace

void xrr_disguise_set_cfg(float break_point, float usual_memory_limit,
                          float enemy_memory_limit, float memory_multi)
{
    s_dcfg.break_point        = break_point;
    s_dcfg.usual_memory_limit = usual_memory_limit;
    s_dcfg.enemy_memory_limit = enemy_memory_limit;
    s_dcfg.memory_multi       = memory_multi;
    s_dcfg.loaded             = true;
}

void xrr_disguise_set_factors(bool distance_en, float distance_factor,
                              bool stay_time_en, float stay_time_factor,
                              bool speed_en, float speed_factor)
{
    s_dcfg.distance_en      = distance_en;
    s_dcfg.distance_factor  = distance_factor;
    s_dcfg.stay_time_en     = stay_time_en;
    s_dcfg.stay_time_factor = stay_time_factor;
    s_dcfg.speed_en         = speed_en;
    s_dcfg.speed_factor     = speed_factor;
}

void xrr_disguise_set_awareness(float a0, float a1, float a2, float a3, float a4, float a5)
{
    s_dcfg.awareness[0] = a0; s_dcfg.awareness[1] = a1; s_dcfg.awareness[2] = a2;
    s_dcfg.awareness[3] = a3; s_dcfg.awareness[4] = a4; s_dcfg.awareness[5] = a5;
}

void xrr_disguise_host_tick()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;
    if (!mgr->has_active_peers())
    {
        // Session drained — drop stale per-proxy memory (proxies are released with
        // their peers; alive-checks would clear entries lazily, this is just tidy).
        if (!s_disguise_mem.empty()) s_disguise_mem.clear();
        return;
    }
    if (!s_dcfg.loaded) return;   // Lua pushes the config on its first host tick
    if (!g_pGameLevel) return;

    const u32 tg = Device.dwTimeGlobal;
    if (tg < s_disguise_next_tg) return;
    s_disguise_next_tg = tg + 250;   // ~4 Hz; suspicion accumulates via stay_time, not poll rate

    for (u32 hid : mgr->player_dummy_host_ids())
    {
        if (hid == 0xFFFFFFFFu) continue;
        const u16 proxy_id = static_cast<u16>(hid);
        pcstr disg = xrr_proxy_disguise_faction(hid);
        if (disg && disg[0])
        {
            // Hold evaluation until the peer's first PEER_DISGUISE_INPUT of this
            // proxy incarnation (~1 s after spawn): a restored disguise would
            // otherwise be judged on the load-time default item_factor (100 =
            // max equipment suspicion) and could insta-expose right at rejoin.
            PeerPlayerData* pd = xrr_peer_data_for_proxy(hid);
            if (pd && !pd->disguise_input_seen) continue;
            disg_eval_proxy(mgr, proxy_id, disg, tg);
        }
        else
        {
            auto it = s_disguise_mem.find(proxy_id);
            if (it != s_disguise_mem.end())
                disg_cool_and_expire(mgr, proxy_id, it->second, tg);
        }
    }
}

// Reliable + on-change only (a dropped one would leave a stale faction colour).
// Excludes player_netid: a client never mirrors its own disguise (its actor
// community is swapped locally by vanilla). The loop is deliberate — send_rpc_all
// has no per-message exclusion and would drop peers still joining.
void xrr_send_disguise_mirror(XrrNetManager* mgr, u64 player_netid, pcstr community)
{
    if (!mgr->is_host()) return;

    XrrWriter w;
    w.w_u64(player_netid);
    w.w_str(community ? community : "");
    for (const auto& p : mgr->get_player_manager()->peers())
    {
        if (p.netid == player_netid) continue;
        mgr->send_rpc_to_conn(p.conn, XrrMsgType::DISGUISE_MIRROR, w.buf);
    }
}

void xrr_send_disguise_mirror_to(XrrNetManager* mgr, u64 to_netid, u64 player_netid,
                                 pcstr community)
{
    if (!mgr->is_host()) return;
    if (!community || !community[0]) return;

    XrrWriter w;
    w.w_u64(player_netid);
    w.w_str(community);
    mgr->send_rpc_to(to_netid, XrrMsgType::DISGUISE_MIRROR, w.buf);
}

void xrr_send_my_disguise(XrrNetManager* mgr, pcstr community)
{
    if (!mgr->is_host()) return;
    xrr_send_disguise_mirror(mgr, mgr->get_my_snetid(), community);
}

void xrr_handle_disguise_mirror(XrrReader& rd)
{
    const u64  player_netid = rd.r_u64();
    XrrStrView comm         = rd.r_str();

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host()) return;   // host→peer only

    const xr_string bare(comm.ptr, comm.len);
    if (bare.empty()) return;

    // Retain per netid regardless of whether the local avatar copy exists yet —
    // the join seed (xrr_send_disguise_mirror_to) can land before the ALIFE bulk
    // avatars spawn, and the party HUD reads this map (GetPeerFactionAt), not
    // the entity, so it also survives the avatar going offline on a transition.
    mgr->set_player_dummy_community(player_netid, bare.c_str());

    // Map the player's netid to this client's local copy of that player (the
    // peer avatar). u16(-1) = not mirrored here; never our own actor.
    const u16 local_id = mgr->player_dummy_client_id(player_netid);
    if (local_id == u16(-1)) return;
    if (CActor* a = Actor(); a && a->ID() == local_id) return;

    xrr_apply_disguise_community(local_id, bare.c_str());
}
