#include "stdafx.h"
#include "pch_script.h"
#include "xrr_relation_sync.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"      // xrr_is_player_dummy / xrr_proxy_goodwill_fallback
#include "../core/xrr_lua_call.h"
#include "../player/xrr_player_manager.h"
#include "../player/xrr_peer_db.h"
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
#include "xrr_sync_uid.h"                    // xrr_uid_for_host_id (stable wire key for mirror NPCs)

// ── Helper: resolve an inbound sender connection to its PeerDb record ────────
// Shared host-side scaffold of every peer-authored report handler:
// conn → netid → nickname → PeerPlayerData. Returns nullptr when the sender
// is unknown OR has no PeerDb record; out_netid (optional) is 0 only in the
// unknown-sender case, letting callers that also need the netid distinguish.
static PeerPlayerData* peer_data_for_conn(XrrNetManager* mgr, HSteamNetConnection conn,
                                          u64* out_netid = nullptr)
{
    if (out_netid) *out_netid = 0;
    if (!mgr) return nullptr;
    const u64 netid = mgr->get_player_manager()->netid_by_conn(conn);
    if (netid == 0) return nullptr;
    if (out_netid) *out_netid = netid;
    const xr_string nick = mgr->get_player_manager()->peer_nickname(netid);
    return mgr->peer_db().find(nick.c_str());
}

// ── Host-side: snapshot / restore a proxy's relations across its lifetime ─────
// Persisted into PeerPlayerData on release/save and re-applied on the recreated
// proxy on spawn, so a peer's earned goodwill survives level transitions and saves.

void xrr_snapshot_proxy_relations(u16 proxy_id, PeerPlayerData& pd)
{
    pd.relation_community.clear();
    pd.relation_personal.clear();

    // 1. Community goodwill toward the proxy (stored in proxy's own RELATION_DATA).
    const RELATION_DATA* proxy_rel =
        RELATION_REGISTRY::relation_registry().registry().objects_ptr(proxy_id);
    if (proxy_rel)
    {
        for (auto it = proxy_rel->communities.begin(); it != proxy_rel->communities.end(); ++it)
        {
            // Capture POSITIVE (quest-earned) goodwill only. The proxy's per-actor
            // community-goodwill overlay is never negative: enemy hostility is
            // community_to_community's job (the -2000 base matrix), not this overlay —
            // mirroring the host actor, whose overlay sits at 0 for enemy factions.
            // (Persist is also guarded in XrrPeerDb::save for peers not re-snapshotted.)
            if (it->second.Goodwill() > 0)
            {
                PeerCommunityGoodwill cg;
                cg.community_index = static_cast<u8>(it->first);
                cg.goodwill        = it->second.Goodwill();
                pd.relation_community.push_back(cg);
            }
        }
    }

    // 2. Personal goodwill FROM NPCs toward the proxy.
    const u32 n = Level().Objects.o_count();
    for (u32 i = 0; i < n; ++i)
    {
        CObject* o = Level().Objects.o_get_by_iterator(i);
        if (!o) continue;
        CAI_Stalker* st = smart_cast<CAI_Stalker*>(o);
        if (!st || st->ID() == proxy_id) continue;

        const RELATION_DATA* rel =
            RELATION_REGISTRY::relation_registry().registry().objects_ptr(st->ID());
        if (!rel) continue;
        auto pit = rel->personal.find(proxy_id);
        if (pit != rel->personal.end() && pit->second.Goodwill() != 0)
        {
            PeerRelationEntry entry;
            entry.npc_id   = st->ID();
            entry.goodwill = pit->second.Goodwill();
            pd.relation_personal.push_back(entry);
            if (pd.relation_personal.size() >= 128) break;
        }
    }

    // Reputation/rank are NOT snapshotted here — they are peer-authored and kept
    // current in PeerDb by the PEER_PROGRESS report handler. The proxy only holds
    // a seed value, which could lag the peer's live total or drift from the engine
    // combat cascade, so reading it back would persist a stale number.

    Msg("[xrRazom] snapshot_proxy_relations id=%u: community=%u personal=%u",
        proxy_id, pd.relation_community.size(), pd.relation_personal.size());
}

void xrr_restore_proxy_relations(u16 new_proxy_id, const PeerPlayerData& pd)
{
    // 1. Restore community goodwill toward the new proxy ID. Skip any negative entry
    //    left in a legacy (pre-clamp) sidecar so a fresh proxy comes up matching the
    //    host's own state (enemy factions at 0, hostility from community_to_community).
    //    Combined with the snapshot >0 guard, this self-heals existing corrupted saves.
    for (const auto& cg : pd.relation_community)
    {
        if (cg.goodwill <= 0) continue;
        RELATION_REGISTRY().SetCommunityGoodwill(
            static_cast<CHARACTER_COMMUNITY_INDEX>(cg.community_index),
            new_proxy_id, cg.goodwill);
    }

    // 2. Restore personal goodwill from NPCs that are still online.
    u32 restored = 0;
    for (const auto& pe : pd.relation_personal)
    {
        CObject* npc = Level().Objects.net_Find(pe.npc_id);
        if (npc)
        {
            RELATION_REGISTRY().SetGoodwill(pe.npc_id, new_proxy_id, pe.goodwill);
            ++restored;
        }
    }
    Msg("[xrRazom] restore_proxy_relations id=%u: community=%u personal=%u/%u",
        new_proxy_id, pd.relation_community.size(), restored, pd.relation_personal.size());
}

// ── Personal-goodwill fallback: a proxy inherits the actor's quest relations ──
// Bridge function, called from RELATION_REGISTRY::GetGoodwill when no explicit
// from→to personal entry exists (see xrr_engine_bridge.h for the full rationale).
// Reads the raw registry map — never calls GetGoodwill — so there is no recursion.

bool xrr_proxy_goodwill_fallback(u16 from, u16 to, int& goodwill)
{
    if (!xrr_is_player_dummy(to)) return false;

    CActor* actor = Actor();
    if (!actor || from == actor->ID()) return false;

    const RELATION_DATA* rel =
        RELATION_REGISTRY::relation_registry().registry().objects_ptr(from);
    if (!rel) return false;

    auto it = rel->personal.find(actor->ID());
    if (it == rel->personal.end()) return false;

    goodwill = it->second.Goodwill();
    return true;
}

// ── Host-side: send relation state to the owning peer ────────────────────────

void xrr_send_relation_sync(u16 proxy_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    u64 peer_netid = mgr->player_dummy_peer_netid(proxy_id);
    if (peer_netid == 0) return;

    // Collect community goodwill entries toward this proxy.
    const RELATION_DATA* proxy_rel =
        RELATION_REGISTRY::relation_registry().registry().objects_ptr(proxy_id);

    XrrWriter w;

    u8 comm_count = 0;
    const size_t count_pos = w.buf.size();
    w.w_u8(0); // placeholder

    if (proxy_rel)
    {
        for (auto it = proxy_rel->communities.begin();
             it != proxy_rel->communities.end() && comm_count < 255; ++it)
        {
            // Positive (quest-earned) goodwill only — never push a negative overlay to
            // the peer's actor. Enemy hostility comes from community_to_community, and
            // a negative overlay is the goodwill-overpenalty corruption we must not
            // propagate (a disguised peer would read as hostile to a faction the host
            // stays neutral to).
            if (it->second.Goodwill() > 0)
            {
                w.w_u8(static_cast<u8>(it->first));
                w.w_s32(it->second.Goodwill());
                ++comm_count;
            }
        }
    }
    w.buf[count_pos] = comm_count;

    // ── Personal goodwill: each NPC's relation toward the proxy ──────────────────
    // The community block above can't carry per-NPC aggro: provoking one stalker
    // drops the victim SQUAD's PERSONAL goodwill toward the proxy (community goodwill
    // is sympathy-gated = 0, so it never moves on a hit). The peer's mirror NPCs never
    // run that cascade locally — CCustomMonster::Hit skips
    // CEntityAlive::Hit (and its RELATION_REGISTRY::Action) for invulnerable mirrors —
    // so the peer's crosshair (HUDRecon GetRelationType) stays neutral over an NPC that
    // is in fact shooting it. Mirror the host-authoritative npc→proxy personal goodwill
    // so the peer can apply it as mirror→actor. Keyed by never-recycled sync-uid; capped
    // to keep the per-hit reliable packet small (only provoked NPCs carry non-zero gw).
    u16 pers_count = 0;
    const size_t pers_pos = w.buf.size();
    w.w_u16(0); // placeholder

    if (g_pGameLevel)
    {
        const u32 n = Level().Objects.o_count();
        for (u32 i = 0; i < n && pers_count < 128; ++i)
        {
            CObject* o = Level().Objects.o_get_by_iterator(i);
            if (!o) continue;
            CAI_Stalker* st = smart_cast<CAI_Stalker*>(o);
            if (!st || st->ID() == proxy_id) continue;

            // Effective goodwill (GetGoodwill), not the raw map entry — so the
            // actor-inherited fallback (xrr_proxy_goodwill_fallback) reaches the
            // peer too: quest NPCs force-set neutral to the actor show a neutral
            // crosshair over the peer's mirrors, matching the host's behaviour.
            const CHARACTER_GOODWILL gw = RELATION_REGISTRY().GetGoodwill(st->ID(), proxy_id);
            if (gw == 0) continue;

            const u32 uid = xrr_uid_for_host_id(st->ID());
            if (uid == 0) continue;
            w.w_u32(uid);
            w.w_s32(gw);
            ++pers_count;
        }
    }
    memcpy(&w.buf[pers_pos], &pers_count, sizeof(u16));

    mgr->send_rpc_to(peer_netid, XrrMsgType::RELATION_SYNC, w.buf);
}

// ── Peer-side: apply community goodwill to local actor ───────────────────────
// Goodwill only — rank/rep are owned by PEER_PROGRESS (peer-authored), so this
// can no longer clobber the dozen local rank/rep sources the host never sees.

void xrr_handle_relation_sync(XrrReader& rd)
{
    u8 comm_count = rd.r_u8();

    CActor* actor = Actor();
    u16 actor_id = actor ? actor->ID() : u16(-1);

    for (u8 i = 0; i < comm_count; ++i)
    {
        u8  cidx = rd.r_u8();
        s32 gw   = rd.r_s32();
        if (actor)
        {
            RELATION_REGISTRY().SetCommunityGoodwill(
                static_cast<CHARACTER_COMMUNITY_INDEX>(cidx), actor_id, gw);
        }
    }

    // Personal goodwill: host-authoritative npc→proxy relation, applied as mirror→actor
    // so the crosshair (HUDRecon GetRelationType(mirror, actor)) matches the host. A
    // stale (pre-format) sender omits this section; r_u16 reads 0 past the end (XrrReader
    // EOF-safe), so the loop is skipped. set_actor_goodwill caches by sync-uid and applies
    // immediately if the mirror is online — and is replayed when a not-yet-online mirror
    // finishes setup (drain_pending_mirror_setups), which is the join/rejoin case where
    // this RELATION_SYNC arrives before the bulk has spawned the mirrors.
    XrrNetManager* mgr = XrrNetManager::get();
    u16 pers_count = rd.r_u16();
    for (u16 i = 0; i < pers_count; ++i)
    {
        u32 uid = rd.r_u32();
        s32 gw  = rd.r_s32();
        if (mgr) mgr->mirrors().set_actor_goodwill(uid, gw);
    }
}

// ── Host-authoritative goodwill accumulation ─────────────────────────────────

static void apply_goodwill_blob_to_one_proxy(u16 proxy_id, pcstr gw_blob)
{
    // Format mirrors xrr_quest_reward.broadcast: "community:delta,community:delta".
    const char* p = gw_blob;
    while (p && *p)
    {
        const char* comma = strchr(p, ',');
        const char* end   = comma ? comma : (p + xr_strlen(p));

        const char* colon = p;
        while (colon < end && *colon != ':') ++colon;
        if (colon < end)
        {
            string128 comm;
            const size_t name_len = static_cast<size_t>(colon - p);
            if (name_len > 0 && name_len < sizeof(comm))
            {
                memcpy(comm, p, name_len);
                comm[name_len] = 0;

                const s32 delta = atoi(colon + 1);
                if (delta != 0)
                {
                    CHARACTER_COMMUNITY c;
                    c.set(comm);
                    RELATION_REGISTRY().ChangeCommunityGoodwill(c.index(), proxy_id, delta);
                }
            }
        }

        if (!comma) break;
        p = comma + 1;
    }

    xrr_send_relation_sync(proxy_id);
}

void xrr_proxy_apply_quest_goodwill(pcstr gw_blob)
{
    if (!gw_blob || !gw_blob[0]) return;
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    for (u32 proxy_id : mgr->player_dummy_host_ids())
        apply_goodwill_blob_to_one_proxy(static_cast<u16>(proxy_id), gw_blob);
}

// ── Peer-side: keep the alife server-entity actor rank/rep current ───────────
// The PDA ranking leaderboard (pda.script: sim:actor():rank()) and other SE-based
// displays read the server-entity rank/rep, which on a normal player is refreshed
// from the client actor on SAVE. The co-op peer never saves its own game, so its
// SE rank stays frozen at the spawn value while the client climbs — the PDA shows
// a stale rank. Mirror the client values onto the SE so the displays match.
void xrr_sync_actor_se_progress(s32 rank, s32 rep)
{
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    // Mirror the client rank/rep onto the canonical actor SE (sim:actor() ==
    // graph().actor()). The peer never saves its own game, so without this its SE
    // rank/rep — read by any se_obj:rank()/reputation() consumer (relations, an
    // un-overridden PDA path) — would stay frozen at the spawn value.
    if (CSE_ALifeCreatureActor* se_actor = alife->graph().actor())
    {
        se_actor->m_rank       = rank;
        se_actor->m_reputation = rep;
    }
}

// ── PEER_PROGRESS: peer-authored rank/rep, host-persisted ────────────────────

void xrr_handle_peer_progress(XrrReader& rd, HSteamNetConnection sender)
{
    const s32 rank = rd.r_s32();
    const s32 rep  = rd.r_s32();

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    if (mgr->is_host())
    {
        // Report from a peer (always absolute): persist into PeerDb (the save sidecar
        // / rejoin seed) and mirror onto the proxy so AI strength + the pre-save
        // snapshot match. PeerDb is written ONLY here — single writer, no race with
        // the host→peer delta forward (which the peer echoes back through this path).
        u64 netid = 0;
        if (PeerPlayerData* pd = peer_data_for_conn(mgr, sender, &netid))
        {
            pd->rank       = rank;
            pd->reputation = rep;
        }
        if (netid == 0) return;

        const u32 proxy_id = mgr->player_dummy_host_id(netid);
        if (proxy_id != 0)
        {
            CObject* obj = Level().Objects.net_Find(static_cast<u16>(proxy_id));
            if (CInventoryOwner* iown = smart_cast<CInventoryOwner*>(obj))
            {
                iown->SetRank(rank);
                iown->SetReputation(rep);
            }
            // Also mirror onto the proxy's SERVER ENTITY — the PDA ranking leaderboard
            // reads se:rank()/reputation() (on_ranking_request), not the client. Spawn
            // seeds it once from pd->rank; without this it freezes at that value while
            // the peer climbs, so the peer sees their own row at a stale rank.
            if (const CALifeSimulator* alife = ai().get_alife())
            {
                CSE_Abstract* se = alife->objects().object(static_cast<u16>(proxy_id), false);
                if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(se))
                {
                    trader->m_rank       = rank;
                    trader->m_reputation = rep;
                }
            }
        }
        return;
    }

    // Peer side: spawn restore — write the persisted rank/rep onto the recreated
    // actor and seed the report baseline (arms reporting; the actor-identity guard
    // in poll_peer_progress keeps it disarmed until this lands).
    CInventoryOwner* iown = smart_cast<CInventoryOwner*>(Actor());
    if (!iown) return;

    iown->SetRank(rank);
    iown->SetReputation(rep);
    xrr_sync_actor_se_progress(rank, rep);  // keep PDA leaderboard current
    mgr->seed_peer_progress_baseline(rank, rep);
}

// ── PEER_STATS: peer-authored PDA game_statistics counts, host-persisted ─────

void xrr_handle_peer_stats(XrrReader& rd, HSteamNetConnection sender, lua_State* L)
{
    XrrStrView blob = rd.r_str();

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    if (mgr->is_host())
    {
        // Report from a peer: persist the opaque blob into PeerDb (single writer,
        // same discipline as PEER_PROGRESS). Restored verbatim on the peer's next
        // spawn; the format is the Lua collector's private contract.
        if (PeerPlayerData* pd = peer_data_for_conn(mgr, sender))
            pd->stats_blob.assign(blob.ptr, blob.len);
        return;
    }

    // Peer side: spawn restore — apply the persisted counts onto game_statistics (the
    // Lua applier SETs, never increments) and seed the report baseline so the periodic
    // push only ships genuine post-restore changes, never the fresh-default zeros of a
    // recreated actor.
    const xr_string blob_str(blob.ptr, blob.len);
    lua_pushlstring(L, blob.ptr, blob.len);
    xrr_lua_call_safe(L, "OnPeerStatsRestore", 1);
    mgr->seed_peer_stats_baseline(blob_str.c_str());
}

// ── PEER_CONDITION: peer-authored survival condition, host-persisted ─────────

void xrr_handle_peer_condition(XrrReader& rd, HSteamNetConnection sender, lua_State* L)
{
    XrrStrView blob = rd.r_str();

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    if (mgr->is_host())
    {
        // Report from a peer: persist the opaque blob into PeerDb (single writer).
        // Restored verbatim on the peer's next spawn; the format is the Lua
        // collector's private contract.
        if (PeerPlayerData* pd = peer_data_for_conn(mgr, sender))
            pd->condition_blob.assign(blob.ptr, blob.len);
        return;
    }

    // Peer side: spawn restore — apply satiety/thirst/sleep onto the recreated actor
    // (Lua applier SETs the levels; checkpoints re-baseline to now) and seed the
    // report baseline so the periodic push only ships genuine post-restore changes,
    // never the fresh-default values of a recreated actor.
    const xr_string blob_str(blob.ptr, blob.len);
    lua_pushlstring(L, blob.ptr, blob.len);
    xrr_lua_call_safe(L, "OnPeerConditionRestore", 1);
    mgr->seed_peer_condition_baseline(blob_str.c_str());
}

// ── PEER_DISGUISE: apply a peer's disguise community onto its proxy ───────────
// The disguise EFFECT is just a community swap (vanilla gameplay_disguise.set_comm
// → set_character_community); after it, each NPC's own brain re-evaluates hostility
// through the engine relation system. For a peer, those NPCs run on the HOST against
// the peer's proxy, so the host must mirror the swap onto the proxy. This is the C++
// equivalent of CScriptGameObject::SetCharacterCommunity, applied to the proxy.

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

// Host-side handler. v1 is peer→host only (rpc_peer_disguise_report no-ops on the
// host), so this is only reached on the host with a peer `sender`.
void xrr_handle_peer_disguise(XrrReader& rd, HSteamNetConnection sender)
{
    const u8   is_disguised = rd.r_u8();
    XrrStrView comm         = rd.r_str();

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    u64 netid = 0;
    PeerPlayerData* pd = peer_data_for_conn(mgr, sender, &netid);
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
    mgr->rpc_disguise_mirror(netid, bare.c_str());
}

// ── PEER_FACTION_CHANGE: persist a peer's permanent true-faction change ───────
// A disguise (PEER_DISGUISE) is a temporary live-community swap stored runtime-only.
// A true-faction change (vanilla set_actor_true_community, fired by a faction-leader
// task/dialog) is permanent — it must update the PERSISTED PeerPlayerData::faction so
// the proxy respawns from it after save/load, level transition or rejoin. The sidecar
// already serializes `faction`, so writing it here is the whole persistence story.

void xrr_handle_peer_faction_change(XrrReader& rd, HSteamNetConnection sender)
{
    XrrStrView comm = rd.r_str();

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    u64 netid = 0;
    PeerPlayerData* pd = peer_data_for_conn(mgr, sender, &netid);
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
        mgr->rpc_disguise_mirror(netid, bare.c_str());
    }
}

// ── HOST_FACTION_SET: peer applies a host-commanded true-faction change ───────
// Peer-side. The host redirected a DRX cf-task's faction change here (so the host's
// own actor stays unchanged). Hand the community to Lua, which applies it via vanilla
// gameplay_disguise.update_default; the peer's faction poll then reports it back so the
// host persists + proxies + mirrors through the normal PEER_FACTION_CHANGE path.
void xrr_handle_host_faction_set(XrrReader& rd, lua_State* L)
{
    XrrStrView comm = rd.r_str();
    lua_pushlstring(L, comm.ptr, comm.len);
    xrr_lua_call_safe(L, "OnHostFactionSet", 1);
}

// ── Disguise v2: host-authoritative suspicion / exposure ─────────────────────
// The host evaluates vanilla's suspicion formula against each disguised proxy. The
// per-NPC half (awareness/distance/stay_time/best_enemy) and speed run host-side in
// Lua (xrr_patch_disguise) against the real host NPCs that see the proxy; the
// actor-owned half (item_factor + spike) arrives here via PEER_DISGUISE_INPUT.

static PeerPlayerData* peer_data_for_proxy(u32 proxy_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return nullptr;
    const u64 netid = mgr->player_dummy_peer_netid(proxy_id);
    if (netid == 0) return nullptr;
    const xr_string nick = mgr->get_player_manager()->peer_nickname(netid);
    return mgr->peer_db().find(nick.c_str());
}

void xrr_handle_peer_disguise_input(XrrReader& rd, HSteamNetConnection sender)
{
    const u8 item_factor = rd.r_u8();
    const u8 spike       = rd.r_u8();

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    if (PeerPlayerData* pd = peer_data_for_conn(mgr, sender))
    {
        pd->disguise_item_factor = item_factor;
        pd->disguise_spike       = spike;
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

const char* xrr_proxy_disguise_faction(u32 proxy_id)
{
    PeerPlayerData* pd = peer_data_for_proxy(proxy_id);
    return (pd && !pd->disguise_faction.empty()) ? pd->disguise_faction.c_str() : "";
}

const char* xrr_proxy_true_faction(u32 proxy_id)
{
    PeerPlayerData* pd = peer_data_for_proxy(proxy_id);
    return (pd && !pd->faction.empty()) ? pd->faction.c_str() : "";
}

u8 xrr_proxy_disguise_item_factor(u32 proxy_id)
{
    PeerPlayerData* pd = peer_data_for_proxy(proxy_id);
    return pd ? pd->disguise_item_factor : u8(100);
}

u8 xrr_proxy_disguise_spike(u32 proxy_id)
{
    PeerPlayerData* pd = peer_data_for_proxy(proxy_id);
    return pd ? pd->disguise_spike : u8(0);
}

void xrr_expose_proxy(u16 proxy_id, u8 is_enem, s32 rep_hit, const char* npc_community)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    PeerPlayerData* pd = peer_data_for_proxy(proxy_id);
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
        mgr->rpc_disguise_expose(netid, is_enem, rep_hit,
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

void xrr_send_disguise_suspicion(u16 proxy_id, u8 suspicion)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;
    const u64 netid = mgr->player_dummy_peer_netid(proxy_id);
    if (netid != 0)
        mgr->rpc_disguise_suspicion(netid, suspicion);
}

void xrr_handle_disguise_mirror(XrrReader& rd)
{
    const u64  player_netid = rd.r_u64();
    XrrStrView comm         = rd.r_str();

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host()) return;   // host→peer only

    // Map the player's netid to this client's local copy of that player (the
    // peer avatar). u16(-1) = not mirrored here; never our own actor.
    const u16 local_id = mgr->player_dummy_client_id(player_netid);
    if (local_id == u16(-1)) return;
    if (CActor* a = Actor(); a && a->ID() == local_id) return;

    const xr_string bare(comm.ptr, comm.len);
    if (!bare.empty())
        xrr_apply_disguise_community(local_id, bare.c_str());
}
