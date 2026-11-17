#include "stdafx.h"
#include "pch_script.h"
#include "xrr_disguise_sync.h"
#include "xrr_relation_sync.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_rpc_pda.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "../player/xrr_player_manager.h"
#include "../ai/xrr_ai_broadcast.h"
#include "../player/xrr_peer_data.h"
#include "Level.h"
#include "Actor.h"
#include "entity.h"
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
#include "ai/stalker/ai_stalker.h"
#include "../../xrEngine/xr_object_list.h"
#include "memory_manager.h"
#include "visual_memory_manager.h"
#include "enemy_manager.h"
#include "script_engine.h"
#include "character_info.h"

// Proxies, like the actor, carry an "actor_<faction>" community; the peer reports
// the bare name.
static bool proxy_community(pcstr bare_community, CHARACTER_COMMUNITY& community)
{
    string128 full;
    strconcat(sizeof(full), full, "actor_", bare_community);
    community.set(full);
    return community.index() >= 0;
}

void xrr_apply_disguise_community(u16 obj_id, pcstr bare_community)
{
    if (!bare_community || !bare_community[0]) return;

    CObject* obj = Level().Objects.net_Find(obj_id);
    CInventoryOwner* iown = smart_cast<CInventoryOwner*>(obj);
    CEntity*         ent  = smart_cast<CEntity*>(obj);
    if (!iown || !ent) return;

    CHARACTER_COMMUNITY community;
    if (!proxy_community(bare_community, community)) return;

    iown->SetCommunity(community.index());
    ent->ChangeTeam(community.team(), ent->g_Squad(), ent->g_Group());
}

void xrr_seed_cse_community(CSE_Abstract* se, pcstr bare_community)
{
    if (!se || !bare_community || !bare_community[0]) return;

    auto* trader   = smart_cast<CSE_ALifeTraderAbstract*>(se);
    auto* creature = smart_cast<CSE_ALifeCreatureAbstract*>(se);
    if (!trader || !creature) return;

    CHARACTER_COMMUNITY community;
    if (!proxy_community(bare_community, community)) return;

    trader->m_community_index = community.index();
    creature->s_team          = community.team();
}

static void host_send_disguise_mirror(XrrHost& host, u64 player_netid, pcstr community);

// The senders ignore their manager argument: every caller passes the singleton
// the accessors read.
void xrr_send_peer_disguise_report(XrrNetManager*, pcstr community, bool is_disguised)
{
    XrrPeer* peer = xrr_peer();
    if (!peer) return;

    XrrWriter w;
    w.w_u8(is_disguised ? 1 : 0);
    w.w_str(community ? community : "");
    peer->net.send_to_host_reliable(XrrMsgType::PEER_DISGUISE, w.buf);
}

void xrr_handle_peer_disguise(XrrReader& rd, HSteamNetConnection sender)
{
    const u8   is_disguised = rd.r_u8();
    XrrStrView comm         = rd.r_str();

    XrrHost* host = xrr_host();
    if (!host) return;

    u64 netid = 0;
    PeerPlayerData* pd = xrr_peer_data_for_conn(&host->net, sender, &netid);
    if (netid == 0) return;

    const xr_string bare(comm.ptr, comm.len);

    // Runtime-only: never write pd->faction, the persisted true faction.
    if (pd)
        pd->disguise_faction = is_disguised ? bare : xr_string();

    const u16 proxy_id = host->net.dummies().avatar_id(netid);
    if (proxy_id != u16(-1) && !bare.empty())
        xrr_apply_disguise_community(proxy_id, bare.c_str());

    host_send_disguise_mirror(*host, netid, bare.c_str());
}

void xrr_send_peer_faction_change(XrrNetManager*, pcstr community)
{
    XrrPeer* peer = xrr_peer();
    if (!peer) return;

    XrrWriter w;
    w.w_str(community ? community : "");
    peer->net.send_to_host_reliable(XrrMsgType::PEER_FACTION_CHANGE, w.buf);
}

void xrr_handle_peer_faction_change(XrrReader& rd, HSteamNetConnection sender)
{
    XrrStrView comm = rd.r_str();

    XrrHost* host = xrr_host();
    if (!host) return;

    u64 netid = 0;
    PeerPlayerData* pd = xrr_peer_data_for_conn(&host->net, sender, &netid);
    if (netid == 0) return;

    const xr_string bare(comm.ptr, comm.len);
    if (bare.empty()) return;
    if (!pd) return;

    if (pd->faction == bare) return;
    pd->faction = bare;

    // A disguise owns the live community until its revert, which re-asserts pd->faction.
    const u16 proxy_id = host->net.dummies().avatar_id(netid);
    if (proxy_id != u16(-1) && pd->disguise_faction.empty())
    {
        xrr_apply_disguise_community(proxy_id, bare.c_str());
        host_send_disguise_mirror(*host, netid, bare.c_str());
    }
}

void xrr_send_host_faction_set(XrrNetManager*, u64 peer_netid, pcstr community)
{
    XrrHost* host = xrr_host();
    if (!host) return;

    XrrWriter w;
    w.w_str(community ? community : "");
    host->net.send_rpc_to(peer_netid, XrrMsgType::HOST_FACTION_SET, w.buf);
}

void xrr_handle_host_faction_set(XrrReader& rd, lua_State* L)
{
    XrrStrView comm = rd.r_str();
    lua_pushlstring(L, comm.ptr, comm.len);
    xrr_lua_call_safe(L, "OnHostFactionSet", 1);
}

void xrr_send_peer_disguise_input(XrrNetManager*, u8 item_factor, u8 spike)
{
    XrrPeer* peer = xrr_peer();
    if (!peer) return;

    XrrWriter w;
    w.w_u8(item_factor);
    w.w_u8(spike);
    peer->net.send_to_host_unreliable(XrrMsgType::PEER_DISGUISE_INPUT, w.buf);
}

void xrr_handle_peer_disguise_input(XrrReader& rd, HSteamNetConnection sender)
{
    const u8 item_factor = rd.r_u8();
    const u8 spike       = rd.r_u8();

    XrrHost* host = xrr_host();
    if (!host) return;

    if (PeerPlayerData* pd = xrr_peer_data_for_conn(&host->net, sender))
    {
        pd->disguise_item_factor = item_factor;
        pd->disguise_spike       = spike;
        pd->disguise_input_seen  = true;
    }
}

void xrr_handle_disguise_expose(XrrReader& rd, lua_State* L)
{
    const u8   is_enem = rd.r_u8();
    XrrStrView comm    = rd.r_str();

    lua_pushboolean(L, is_enem ? 1 : 0);
    lua_pushlstring(L, comm.ptr, comm.len);
    xrr_lua_call_safe(L, "OnDisguiseExpose", 2);
}

void xrr_send_disguise_restore(XrrNetManager*, u64 peer_netid, pcstr community)
{
    XrrHost* host = xrr_host();
    if (!host) return;

    XrrWriter w;
    w.w_str(community ? community : "");
    host->net.send_rpc_to(peer_netid, XrrMsgType::DISGUISE_RESTORE, w.buf);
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

static void send_disguise_expose(XrrHost& host, u64 peer_netid, u8 is_enem,
                                 pcstr npc_community)
{
    XrrWriter w;
    w.w_u8(is_enem);
    w.w_str(npc_community ? npc_community : "");
    host.net.send_rpc_to(peer_netid, XrrMsgType::DISGUISE_EXPOSE, w.buf);
}

// The relation/goodwill penalty is not applied here; the evaluator runs it in Lua first.
static void host_expose_proxy(XrrHost& host, u16 proxy_id, u8 is_enem, const char* npc_community)
{
    PeerPlayerData* pd = xrr_peer_data_for_proxy(proxy_id);
    if (!pd) return;

    // Cleared so a respawn doesn't re-assert the disguise.
    const xr_string true_faction = pd->faction;
    pd->disguise_faction.clear();
    pd->disguise_item_factor = 100;
    pd->disguise_spike       = 0;
    if (!true_faction.empty())
        xrr_apply_disguise_community(proxy_id, true_faction.c_str());

    const u64 netid = host.net.dummies().peer_netid(proxy_id);
    if (netid != 0)
        send_disguise_expose(host, netid, is_enem, npc_community ? npc_community : "");
}

static u8 g_peer_disguise_suspicion = 0;

void xrr_handle_disguise_suspicion(XrrReader& rd)
{
    g_peer_disguise_suspicion = rd.r_u8();
}

u8 xrr_peer_disguise_suspicion()
{
    return g_peer_disguise_suspicion;
}

void xrr_disguise_session_reset()
{
    g_peer_disguise_suspicion = 0;
}

// Scans peers() for the connection: there is no unreliable send-to-netid lane.
static void host_send_disguise_suspicion(XrrHost& host, u16 proxy_id, u8 suspicion)
{
    const u64 netid = host.net.dummies().peer_netid(proxy_id);
    if (netid == 0) return;

    for (const auto& p : host.net.get_player_manager()->peers())
    {
        if (p.netid != netid) continue;
        XrrWriter w;
        w.w_u8(suspicion);
        host.net.send_rpc_to_conn_unreliable(p.conn, XrrMsgType::DISGUISE_SUSPICION, w.buf);
        return;
    }
}

namespace
{
    struct DisguiseHostCfg
    {
        bool  loaded             = false;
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
    constexpr int   XRR_DISGUISE_ALLY_GW   = 1000;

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
        u64     stat_minute_from = 0;   // game ms; vanilla's last_min_scan
    };

    xr_map<u16, DisguiseProxyMem> s_disguise_mem;
    u32 s_disguise_next_tg = 0;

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

    void disg_push_suspicion(XrrHost& host, u16 proxy_id, DisguiseProxyMem& mem)
    {
        const s32 v = static_cast<s32>(std::floor(mem.highest_value));
        if (v != mem.last_sent)
        {
            mem.last_sent = v;
            host_send_disguise_suspicion(host, proxy_id, static_cast<u8>(v));
        }
    }

    // vanilla increment_disguise_statistic: a minute of game time passed under watch
    void disg_count_watched_minute(XrrHost& host, u16 proxy_id, DisguiseProxyMem& mem)
    {
        const u64 now = Level().GetGameTime();
        if (!mem.stat_minute_from) mem.stat_minute_from = now;
        if (now - mem.stat_minute_from <= 60 * 1000) return;
        mem.stat_minute_from = now;

        const u64 netid = host.net.dummies().peer_netid(proxy_id);
        if (netid) xrr_pda_send_stat_increment(&host.net, netid, "minutes_disguised", 1, 0, 0);
    }

    void disg_unpin_allies(XrrHost& host, u16 proxy_id, DisguiseProxyMem& mem)
    {
        if (!mem.allies_pinned) return;
        mem.allies_pinned = false;
        if (!Level().Objects.net_Find(proxy_id)) return;

        if (CActor* a = Actor())
            RELATION_REGISTRY().SetGoodwill(a->ID(), proxy_id, 0);

        const u32 n = Level().Objects.o_count();
        for (u32 i = 0; i < n; ++i)
        {
            CObject* o = Level().Objects.o_get_by_iterator(i);
            if (!o || host.net.dummies().is_dummy(static_cast<u16>(o->ID()))) continue;
            CAI_Stalker* st = smart_cast<CAI_Stalker*>(o);
            if (!st || !st->g_Alive()) continue;
            CInventoryOwner* io = smart_cast<CInventoryOwner*>(o);
            if (io && io->HasInfo("npcx_is_companion"))
                RELATION_REGISTRY().SetGoodwill(st->ID(), proxy_id, 0);
        }
    }

    // In Lua because the faction-matrix hit needs the game_relations tables.
    void disg_lua_expose_penalty(pcstr comm, pcstr true_faction, bool is_enem)
    {
        lua_State* L = ai().script_engine().lua();
        if (!L) return;
        lua_getglobal(L, "XrrDisguiseExposePenalty");
        if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return; }
        lua_pushstring(L, comm ? comm : "");
        lua_pushstring(L, true_faction ? true_faction : "");
        lua_pushboolean(L, is_enem ? 1 : 0);
        xrr_lua_pcall(L, 3, 0, "XrrDisguiseExposePenalty");
    }

    void disg_host_expose(XrrHost& host, u16 proxy_id, pcstr comm, bool is_enem,
                          pcstr true_faction, DisguiseProxyMem& mem)
    {
        disg_lua_expose_penalty(comm, true_faction, is_enem);

        // Capped at 24h: repeated exposes compound the growth and would overflow the
        // float→u32 cast.
        for (auto& kv : mem.npcs)
        {
            const float grown = kv.second.memo_ms * s_dcfg.memory_multi;
            kv.second.memo_ms = (grown > 86400000.f) ? 86400000u : static_cast<u32>(grown);
        }
        mem.highest_value = 0.f;
        mem.highest_id    = u16(-1);
        disg_push_suspicion(host, proxy_id, mem);

        host_expose_proxy(host, proxy_id, is_enem ? 1 : 0, comm);
        Msg("[xrRazom] disguise expose: proxy=%u caught-by-comm=%s is_enem=%d",
            static_cast<u32>(proxy_id), comm ? comm : "", is_enem ? 1 : 0);
    }

    void disg_cool_and_expire(XrrHost& host, u16 proxy_id, DisguiseProxyMem& mem, u32 now_ms)
    {
        mem.highest_value -= XRR_DISGUISE_SUSP_COOL;
        if (mem.highest_value < 0.f) mem.highest_value = 0.f;
        disg_expire_memory(mem, now_ms);
        disg_push_suspicion(host, proxy_id, mem);
        disg_unpin_allies(host, proxy_id, mem);
        if (mem.highest_value == 0.f && mem.npcs.empty())
            s_disguise_mem.erase(proxy_id);      // mem dangles — caller must not touch it
    }

    void disg_eval_proxy(XrrHost& host, u16 proxy_id, pcstr disg, u32 tg)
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

        const float dt = mem.last_tg ? float(tg - mem.last_tg) / 1000.f : 0.f;
        float speed_mps = 1.f;
        if (mem.has_old_pos && dt > 0.f)
            speed_mps = proxy_pos.distance_to(mem.old_pos) / dt;
        mem.old_pos     = proxy_pos;
        mem.has_old_pos = true;
        mem.last_tg     = tg;

        // Marked before any early expose return so the revert path always unpins.
        if (CActor* a = Actor())
            RELATION_REGISTRY().ForceSetGoodwill(a->ID(), proxy_id, XRR_DISGUISE_ALLY_GW);
        mem.allies_pinned = true;

        pcstr       true_faction = xrr_proxy_true_faction(proxy_id);
        const float item_factor  = static_cast<float>(xrr_proxy_disguise_item_factor(proxy_id));
        const float spike        = static_cast<float>(xrr_proxy_disguise_spike(proxy_id));

        for (const auto& kv : host.net.ai_broadcast().alive_npcs())
        {
            const u16 id = static_cast<u16>(kv.first);
            if (host.net.dummies().is_dummy(id)) continue;
            CObject* o = Level().Objects.net_Find(id);
            if (!o) continue;
            const NpcClass& nc = kv.second;
            // The cached class holds only for the object it was made for: ids get reused.
            CAI_Stalker* st = (nc.classified && nc.obj == o)
                ? (nc.is_stalker ? static_cast<CAI_Stalker*>(nc.mon) : nullptr)
                : smart_cast<CAI_Stalker*>(o);
            if (!st || !st->g_Alive()) continue;
            CInventoryOwner* io = st;

            if (io->HasInfo("npcx_is_companion"))
            {
                // A companion sees through the disguise, even before it has LOS.
                RELATION_REGISTRY().ForceSetGoodwill(id, proxy_id, XRR_DISGUISE_ALLY_GW);
                continue;
            }
            if (!st->memory().visual().visible_now(pgo)) continue;

            pcstr comm = io->CharacterInfo().Community().id().c_str();

            auto it = mem.npcs.find(id);
            if (it == mem.npcs.end())
            {
                DisguiseNpcEntry e;
                e.is_enem = xrr_factions_enemies(true_faction, comm);
                const float limit = e.is_enem ? s_dcfg.enemy_memory_limit
                                              : s_dcfg.usual_memory_limit;
                e.memo_ms   = static_cast<u32>(limit * 1000.f * ::Random.randF(0.8f, 1.2f));
                e.awareness = disg_npc_awareness(st->cNameSect().c_str());
                e.first_seen = tg;
                it = mem.npcs.emplace(id, e).first;
            }
            DisguiseNpcEntry& e = it->second;
            e.last_seen = tg;

            if (!xrr_factions_enemies(disg, comm))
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
                    disg_host_expose(host, proxy_id, comm, e.is_enem, true_faction, mem);
                    return;
                }
                disg_count_watched_minute(host, proxy_id, mem);
            }
        }

        disg_expire_memory(mem, tg);
        disg_push_suspicion(host, proxy_id, mem);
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
    XrrHost* host = xrr_host();
    if (!host) return;
    if (!host->net.has_active_peers())
    {
        if (!s_disguise_mem.empty()) s_disguise_mem.clear();
        return;
    }
    if (!s_dcfg.loaded) return;
    if (!g_pGameLevel) return;

    const u32 tg = Device.dwTimeGlobal;
    if (tg < s_disguise_next_tg) return;
    s_disguise_next_tg = tg + 250;   // ~4 Hz; suspicion accumulates via stay_time, not poll rate

    for (u32 hid : host->net.dummies().ids())
    {
        if (hid == 0xFFFFFFFFu) continue;
        const u16 proxy_id = static_cast<u16>(hid);
        pcstr disg = xrr_proxy_disguise_faction(hid);
        if (disg && disg[0])
        {
            // Wait for this proxy incarnation's first peer input: the load-time default
            // item_factor (100, maximum suspicion) could insta-expose a restored disguise.
            PeerPlayerData* pd = xrr_peer_data_for_proxy(hid);
            if (pd && !pd->disguise_input_seen) continue;
            disg_eval_proxy(*host, proxy_id, disg, tg);
        }
        else
        {
            auto it = s_disguise_mem.find(proxy_id);
            if (it != s_disguise_mem.end())
                disg_cool_and_expire(*host, proxy_id, it->second, tg);
        }
    }
}

// Not send_rpc_all: it has no per-message exclusion and skips peers still joining.
static void host_send_disguise_mirror(XrrHost& host, u64 player_netid, pcstr community)
{
    XrrWriter w;
    w.w_u64(player_netid);
    w.w_str(community ? community : "");
    for (const auto& p : host.net.get_player_manager()->peers())
    {
        if (p.netid == player_netid) continue;
        host.net.send_rpc_to_conn(p.conn, XrrMsgType::DISGUISE_MIRROR, w.buf);
    }
}

void xrr_send_disguise_mirror(XrrNetManager*, u64 player_netid, pcstr community)
{
    if (XrrHost* host = xrr_host())
        host_send_disguise_mirror(*host, player_netid, community);
}

void xrr_send_disguise_mirror_to(XrrNetManager*, u64 to_netid, u64 player_netid,
                                 pcstr community)
{
    XrrHost* host = xrr_host();
    if (!host) return;
    if (!community || !community[0]) return;

    XrrWriter w;
    w.w_u64(player_netid);
    w.w_str(community);
    host->net.send_rpc_to(to_netid, XrrMsgType::DISGUISE_MIRROR, w.buf);
}

void xrr_send_my_disguise(XrrNetManager*, pcstr community)
{
    XrrHost* host = xrr_host();
    if (!host) return;
    host_send_disguise_mirror(*host, host->net.get_my_snetid(), community);
}

void xrr_handle_disguise_mirror(XrrReader& rd)
{
    const u64  player_netid = rd.r_u64();
    XrrStrView comm         = rd.r_str();

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host()) return;

    const xr_string bare(comm.ptr, comm.len);
    if (bare.empty()) return;

    // Stored per netid even without a local avatar: the join seed can land before the
    // avatars spawn, and the party HUD reads this map rather than the entity.
    mgr->dummies().set_community(player_netid, bare.c_str());

    const u16 avatar_id = mgr->dummies().avatar_id(player_netid);
    if (avatar_id == u16(-1)) return;
    if (CActor* a = Actor(); a && a->ID() == avatar_id) return;

    xrr_apply_disguise_community(avatar_id, bare.c_str());
}
