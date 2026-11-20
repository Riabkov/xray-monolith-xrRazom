// Which player an engine ability or sight check aims at: the local actor and, on
// the host, the live avatars.

#include "stdafx.h"
#include "../core/xrr_engine_bridge.h"
#include "../net/xrr_net_manager.h"
#include "xrr_player_dummy_registry.h"
#include "Level.h"
#include "../../xrEngine/xr_object_list.h"
#include "Actor.h"
#include "entity_alive.h"
#include "actor_memory.h"
#include "visual_memory_manager.h"
#include "memory_manager.h"
#include "enemy_manager.h"
#include "ai/monsters/basemonster/base_monster.h"
#include "ai/monsters/monster_enemy_memory.h"

CEntityAlive* xrr_find_nearest_proxy(const Fvector& pos, float max_dist)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return nullptr;

    const auto& ids = mgr->dummies().ids();
    if (ids.empty()) return nullptr;

    CEntityAlive* best = nullptr;
    float best_dist_sq = max_dist * max_dist;

    for (u32 host_id : ids)
    {
        CObject* obj = Level().Objects.net_Find(u16(host_id));
        if (!obj) continue;
        CEntityAlive* ea = smart_cast<CEntityAlive*>(obj);
        if (!ea || !ea->g_Alive()) continue;
        float d_sq = pos.distance_to_sqr(ea->Position());
        if (d_sq < best_dist_sq)
        {
            best_dist_sq = d_sq;
            best = ea;
        }
    }
    return best;
}

// The local actor, and on the host every live avatar: a peer's mirrors never pick the
// host's avatar themselves.
static u32 live_players(CEntityAlive** out, u32 cap)
{
    u32 n = 0;
    if (g_actor && g_actor->g_Alive() && n < cap) out[n++] = g_actor;
    XrrHost* host = xrr_host();
    if (!host) return n;
    for (u32 host_id : host->net.dummies().ids())
    {
        if (n >= cap) break;
        CEntityAlive* ea = smart_cast<CEntityAlive*>(Level().Objects.net_Find(u16(host_id)));
        if (ea && ea->g_Alive()) out[n++] = ea;
    }
    return n;
}

static const u32 XRR_MAX_PLAYERS = 17;

bool xrr_any_player_sees(const CGameObject* obj)
{
    CEntityAlive* players[XRR_MAX_PLAYERS];
    const u32 n = live_players(players, XRR_MAX_PLAYERS);
    for (u32 i = 0; i < n; ++i)
    {
        const CActor* a = smart_cast<const CActor*>(players[i]);
        if (a && a->memory().visual().visible_now(obj)) return true;
    }
    return false;
}

void xrr_add_avatar_enemies(CMonsterEnemyMemory* memory, CBaseMonster* monster, float feel_enemy_max_distance)
{
    u16 dummy_ids[16];
    const u32 dummy_count = xrr_player_dummy_ids(dummy_ids, 16);
    for (u32 i = 0; i < dummy_count; ++i)
    {
        CObject* obj = Level().Objects.net_Find(dummy_ids[i]);
        if (!obj) continue;
        CActor* proxy = smart_cast<CActor*>(obj);
        if (!proxy || !proxy->g_Alive()) continue;

        float const xz_dist = monster->Position().distance_to_xz(proxy->Position());
        float const y_dist = _abs(monster->Position().y - proxy->Position().y);

        if (xz_dist < feel_enemy_max_distance &&
            y_dist < 10 &&
            monster->memory().enemy().is_useful(proxy) &&
            proxy->memory().visual().visible_now(monster))
        {
            memory->add_enemy(proxy);
        }
    }
}

const CEntityAlive* xrr_pick_player_target(const CEntityAlive* current_enemy, const Fvector& from,
                                           bool (*qualifies)(const CEntityAlive*, void*), void* ctx)
{
    CEntityAlive* players[XRR_MAX_PLAYERS];
    const u32 n = live_players(players, XRR_MAX_PLAYERS);

    for (u32 i = 0; i < n; ++i)
        if (players[i] == current_enemy && !xrr_is_player_downed(players[i]) && qualifies(players[i], ctx))
            return current_enemy;

    const CEntityAlive* standing = nullptr;
    const CEntityAlive* downed = nullptr;
    float standing_d = flt_max, downed_d = flt_max;
    for (u32 i = 0; i < n; ++i)
    {
        if (!qualifies(players[i], ctx)) continue;
        const float d = from.distance_to_sqr(players[i]->Position());
        if (xrr_is_player_downed(players[i]))
        {
            if (d < downed_d) { downed_d = d; downed = players[i]; }
        }
        else if (d < standing_d)
        {
            standing_d = d;
            standing = players[i];
        }
    }
    return standing ? standing : downed;
}
