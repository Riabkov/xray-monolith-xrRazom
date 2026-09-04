#include "stdafx.h"
#include "pch_script.h"
#include "xrr_peer_proxy.h"
#include "../net/xrr_net_manager.h"
#include "../sync/xrr_alife_send.h"   // ENTITY_RELEASED send
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_id_space.h"      // host_mint_possession_id (W5 s3)
#include "../ai/xrr_ai_flags.h"
#include "../player/xrr_player_sync.h"  // xrr_player_sync_send_full
#include "../sync/xrr_item_snapshot.h"
#include "../sync/xrr_entity_release.h"
#include "../sync/xrr_container_sync.h"  // xrr_send_container_snapshot (join kind=Npc)
#include "Level.h"
#include "Actor.h"
#include "ai/stalker/ai_stalker.h"
#include "stalker_movement_manager_smart_cover.h"
#include "ai_object_location.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "Inventory.h"
#include "Weapon.h"
#include "InventoryOwner.h"
#include "CustomMonster.h"
#include "ai/monsters/basemonster/base_monster.h"
#include "../sync/xrr_relation_sync.h"  // xrr_snapshot/restore_proxy_relations
#include "../sync/xrr_disguise_sync.h"  // disguise mirror / restore at proxy spawn
#include "../sync/xrr_peer_report.h"    // progress / stats / condition / var restores
#include "ai/monsters/control_animation_base.h"
#include "ai/monsters/bloodsucker/bloodsucker.h"
#include "ai/crow/ai_crow.h"
#include "xrServer.h"
#include "xrServer_Objects_Abstract.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "xrserver_objects_alife.h"
#include "xrMessages.h"
#include "../../xrEngine/xr_object_list.h"
#include "level_graph.h"
#include <cstdio>
#include <cstring>
#include <cmath>

// ── Host-side peer proxy lifecycle + join-time bulk emit ──────────────────────
// Both surfaces depend on proxy_section_for_faction (the per-faction xrr_proxy
// LTX picker), so they live together to keep that helper a translation-unit
// static.

// The host actor's peer-facing id. 0 = not minted yet for this world entry.
// Contract and rationale in xrr_peer_proxy.h. The two functions below are the
// only code that reads or writes it, so the cache sits with them.
static u16 s_host_actor_wire_id = 0;

// Static: bulk_add_host_actor below is the only caller. The drop is exported.
static u16 host_actor_wire_id(XrrNetManager* mgr)
{
    if (s_host_actor_wire_id != 0)
        return s_host_actor_wire_id;
    if (!mgr->is_host() || !g_pGameLevel || !Level().Server)
        return 0;   // caller falls back to the actor's real id (pre-stage-3)

    // Frontier 0 = "resolve it yourself": host_mint_possession_id takes the max
    // across outstanding leases, then the bootstrap watermark. By the time the
    // join bulk is built the joining peer's LOAD_LEVEL lease exists, so the id
    // lands above the peer's frontier and its adopt probe clears.
    const u16 minted = xrr::idspace::host_mint_possession_id();
    if (minted == 0 || minted == u16(-1))
    {
        // Documented as "always returns a live reservation", so this is a
        // should-not-happen. u16(-1) is its actual failure return; 0 is the real
        // actor's id. Do NOT cache either — that would pin the avatar to the
        // fallback for the whole world entry, and retrying next join is free.
        Msg("![xrRazom][idspace][w5] host-actor wire id mint FAILED — avatar falls "
            "back to the relative id 0 this join");
        return 0;
    }
    s_host_actor_wire_id = minted;
    Msg("[xrRazom][idspace][w5] host-actor wire id minted: %u (real actor id stays 0)",
        u32(s_host_actor_wire_id));
    return s_host_actor_wire_id;
}

void xrr_proxy_drop_host_actor_wire_id(const char* reason)
{
    if (!s_host_actor_wire_id)
        return;
    // Dropped, not freed — see the header. The reservation outlives the session
    // on purpose, and freeing one into a rebuilt generator is heap corruption.
    Msg("[xrRazom][idspace][w5] host-actor wire id dropped (%s): %u",
        reason ? reason : "?", u32(s_host_actor_wire_id));
    s_host_actor_wire_id = 0;
}

namespace {

constexpr u8    PLANNER_PLAYER_DUMMY  = 254;  // marker so peer treats this as player avatar
constexpr u8    PLANNER_NPC           = 255;  // generic NPC (real planner state filled by AI broadcast)

// CActor-derived avatar section — the only peer-avatar spawn path.
constexpr pcstr AVATAR_SECTION = "xrr_avatar";

// Faction is ignored: every peer avatar spawns from the one section. The
// parameter stays for the day per-faction avatar communities land.
pcstr proxy_section_for_faction(pcstr /*faction*/)
{
    return AVATAR_SECTION;
}

// Stalker initial AI state for ALIFE_ONLINE_BULK. State stream corrects within ~33ms,
// so accuracy here only matters for the first frame of pose rendering on the peer.
void derive_stalker_initial_state(CAI_Stalker* s, u8& body, u8& mental, u8& movement, u8& flags)
{
    body     = static_cast<u8>(s->movement().body_state());
    mental   = static_cast<u8>(s->movement().mental_state());
    movement = static_cast<u8>(s->movement().movement_type());

    flags = 0;
    if (auto* w = smart_cast<CWeapon*>(s->inventory().ActiveItem()))
    {
        if (w->strapped_mode()) flags |= FLAG_STRAPPED;
        if (w->IsWorking())     flags |= FLAG_FIRING;
    }
}

static void derive_monster_initial_flags(CBaseMonster* m, u8& flags)
{
    flags = 0;
    if (m->anim().is_attacking())
        flags |= FLAG_MONSTER_MELEE;

    if (auto* bs = smart_cast<CAI_Bloodsucker*>(m))
    {
        auto vis = bs->get_visibility_state();
        if (vis == CAI_Bloodsucker::partial_visibility)
            flags |= FLAG_MONSTER_VIS_PARTIAL;
        else if (vis == CAI_Bloodsucker::no_visibility)
            flags |= FLAG_MONSTER_VIS_NONE;
    }
}

// True when the owner holds at least one live item — the join inventory sweep
// skips empty NPCs.
bool has_any_inventory_item(CInventoryOwner* owner)
{
    if (!owner) return false;
    for (PIItem item : owner->inventory().m_all)
        if (item) return true;
    return false;
}

} // namespace

// ── Free-space spawn placement ──────────────────────────────────────────────
// Adjusts spawn position away from the host actor to prevent capsule overlap.
// Tries 8 directions at OFFSET_DIST; falls back to the best candidate.

static constexpr float OVERLAP_DIST  = 1.5f;
static constexpr float OFFSET_DIST   = 2.0f;

static Fvector find_free_spawn_pos(const Fvector& wanted)
{
    CObject* actor = Level().CurrentEntity();
    if (!actor) return wanted;

    const Fvector& actor_pos = actor->Position();
    if (wanted.distance_to_sqr(actor_pos) > OVERLAP_DIST * OVERLAP_DIST)
        return wanted;

    const CLevelGraph& lg = ai().level_graph();

    Fvector best = wanted;
    float   best_dist_sq = 0.f;

    for (int i = 0; i < 8; ++i)
    {
        float angle = float(i) * (PI_MUL_2 / 8.f);
        Fvector candidate;
        candidate.x = wanted.x + OFFSET_DIST * std::cosf(angle);
        candidate.y = wanted.y;
        candidate.z = wanted.z + OFFSET_DIST * std::sinf(angle);

        u32 v = lg.vertex_id(candidate);
        if (!lg.valid_vertex_id(v)) continue;

        float d = candidate.distance_to_sqr(actor_pos);
        if (d > best_dist_sq)
        {
            best = candidate;
            best.y = lg.vertex_position(v).y;
            best_dist_sq = d;
        }
    }

    Msg("[xrRazom] Proxy spawn adjusted: (%.1f,%.1f,%.1f) -> (%.1f,%.1f,%.1f) dist_to_actor=%.1f",
        wanted.x, wanted.y, wanted.z, best.x, best.y, best.z, std::sqrtf(best_dist_sq));
    return best;
}

// ── Join-time bulk: online entities + inventories → single peer ───────────
// Replaces the Lua emit_online_entities_to_peer + send_inventories_to_peer
// pair; walks Level().Objects directly, no per-entity Lua round-trip.
// Inventory packets follow the entity bulk; peer holds them until mirror is online.

// One emitter per entity kind the walk can meet. The two that can decline — an
// unregistered avatar, an absent or dead host actor — report whether they
// emitted; the rest always do. They reach the manager only through its public
// surface, so nothing below needs to be a member.

static bool bulk_add_peer_avatar(XrrNetManager* mgr, CObject* o, u16 host_id, pcstr section,
                                 u64 peer_netid, u32 joining_proxy_id)
{
    // Skip the joining peer's own proxy — the peer doesn't need a mirror
    // of itself. Other peer proxies still need to be emitted.
    if (static_cast<u32>(host_id) == joining_proxy_id) return false;

    const u64 owner_netid = mgr->dummies().peer_netid(host_id);
    if (owner_netid == 0) return false;  // not registered yet — skip

    CGameObject*     go   = smart_cast<CGameObject*>(o);
    CInventoryOwner* iown = smart_cast<CInventoryOwner*>(o);
    if (!go || !iown) return false;

    pcstr weapon_sec  = "";
    if (PIItem item = iown->inventory().ActiveItem())
        weapon_sec = item->object().cNameSect().c_str();
    const u8 active_slot = static_cast<u8>(iown->inventory().GetActiveSlot());
    pcstr visual_name = o->cNameVisual().c_str();
    pcstr char_name = "";
    if (const CALifeSimulator* alife = ai().get_alife())
    {
        CSE_Abstract* se = alife->objects().object(host_id, true);
        if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(se))
            char_name = trader->m_character_name_str.c_str();
    }

    const Fvector& pos  = go->Position();
    const u32      lvid = go->ai_location().level_vertex_id();
    const u16      gvid = go->ai_location().game_vertex_id();

    mgr->online_bulk().add_entity(host_id, section,
                                  pos.x, pos.y, pos.z, xrr_spawn_body_yaw(go),
                                  gvid, lvid, /*alive=*/1,
                                  weapon_sec, active_slot,
                                  visual_name, char_name,
                                  /*body*/1, /*mental*/1, /*movement*/2,
                                  /*flags*/0, PLANNER_PLAYER_DUMMY,
                                  /*invulnerable*/0, owner_netid);

    // Seed this player's community (faction colour) to the joiner: the
    // avatar spawns from the neutral xrr_avatar section and the change-
    // driven DISGUISE_MIRROR broadcast never re-fires for a late joiner.
    // The live proxy community already reflects an active disguise.
    pcstr comm = *iown->CharacterInfo().Community().id();
    if (comm && std::strncmp(comm, "actor_", 6) == 0) comm += 6;
    xrr_send_disguise_mirror_to(mgr, peer_netid, owner_netid, comm);
    return true;
}

static void bulk_add_crow(XrrNetManager* mgr, CAI_Crow* crow)
{
    const Fvector& pos = crow->Position();
    const u8 alive = crow->g_Alive() ? 1 : 0;
    u32 lvid = 0;
    u16 gvid = 0;
    if (CActor* a = smart_cast<CActor*>(Level().CurrentEntity()))
    {
        lvid = a->ai_location().level_vertex_id();
        gvid = a->ai_location().game_vertex_id();
    }
    mgr->online_bulk().add_entity(crow->ID(), crow->cNameSect().c_str(),
                                  pos.x, pos.y, pos.z, xrr_spawn_body_yaw(crow),
                                  gvid, lvid, alive,
                                  "", 0, "", "", 0, 0, 0, 0, 0);
}

static void bulk_add_creature(XrrNetManager* mgr, CObject* o, CCustomMonster* mon,
                              u16 host_id, pcstr section)
{
    const Fvector& pos     = mon->Position();
    const u32      lvid    = mon->ai_location().level_vertex_id();
    const u16      gvid    = mon->ai_location().game_vertex_id();
    const u8       alive   = mon->g_Alive() ? 1 : 0;

    pcstr weapon_sec  = "";
    u8    active_slot = 0;
    pcstr visual_name = "";
    pcstr char_name   = "";
    pcstr community   = "";
    u8    body_state = 0, mental_state = 0, movement_type = 0, flags = 0;
    u8    planner_state  = PLANNER_NPC;
    u8    invulnerable   = mon->invulnerable() ? 1 : 0;

    if (CAI_Stalker* st = smart_cast<CAI_Stalker*>(o))
    {
        // Snapshot the host's *actual* drawn weapon: ActiveItem() is null when
        // stowed (scripted idle/sit/talk), so the mirror must be weaponless too.
        // A strapped rifle is still the active item and carries normally. The
        // spawn-race null is covered by ALIFE_NPC_WEAPON_CHANGE's deferral (MirrorRegistry).
        if (PIItem item = st->inventory().ActiveItem())
            weapon_sec = item->object().cNameSect().c_str();
        active_slot = static_cast<u8>(st->inventory().GetActiveSlot());
        visual_name = o->cNameVisual().c_str();
        // LIVE community, not the section profile — a story faction swap
        // (agent-rescue join) must survive into the joiner's mirror.
        community   = *st->CharacterInfo().Community().id();

        if (const CALifeSimulator* alife = ai().get_alife())
        {
            CSE_Abstract* se = alife->objects().object(host_id, true);
            // Raw name key (string ID / "first:lname" pair), NOT the translated
            // m_character_name — the mirror-spawn apply TranslateName()s it, so
            // each peer resolves the name in its own locale.
            if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(se))
                char_name = trader->m_character_name_str.c_str();
        }

        derive_stalker_initial_state(st, body_state, mental_state, movement_type, flags);
    }
    else if (auto* bm = smart_cast<CBaseMonster*>(o))
    {
        derive_monster_initial_flags(bm, flags);
    }

    mgr->online_bulk().add_entity(host_id, section,
                                  pos.x, pos.y, pos.z, xrr_spawn_body_yaw(mon),
                                  gvid, lvid, alive,
                                  weapon_sec, active_slot,
                                  visual_name, char_name,
                                  body_state, mental_state, movement_type, flags, planner_state,
                                  invulnerable, /*owner_netid*/0, community);
}

static bool bulk_add_host_actor(XrrNetManager* mgr, u64 peer_netid)
{
    CActor* a = smart_cast<CActor*>(Level().CurrentEntity());
    if (!a || !a->g_Alive()) return false;

    const Fvector& pos  = a->Position();
    const u32      lvid = a->ai_location().level_vertex_id();
    const u16      gvid = a->ai_location().game_vertex_id();

    pcstr visual_name = a->cNameVisual().c_str();
    // Must match resolve_avatar_weapon (the PLAYER_EQUIPPED poll baseline):
    // in-hand item, mid-switch weapon, or the slung strapped weapon when
    // holstered. Raw ActiveItem() here shipped a weaponless join-while-
    // holstered dummy, since the poll baseline already held the slung weapon.
    xr_string weapon_sec;
    u8        active_slot = NO_ACTIVE_SLOT;
    xrr_resolve_avatar_weapon_view(a, weapon_sec, active_slot);

    // Use the host's own nickname rather than the actor CSE's
    // m_character_name — the latter is the actor section's default
    // ("Marked One" etc.), not the player's chosen handle.
    pcstr char_name = mgr->get_nickname();

    // Host actor's community is "actor_<faction>" (set by faction-select).
    // Pick the matching proxy section so peer mirror's community lines up
    // with what host-side NPCs already see.
    pcstr host_faction = "";
    if (auto* iown = smart_cast<CInventoryOwner*>(a))
        host_faction = *iown->CharacterInfo().Community().id();

    u8 host_flags = derive_player_flags(a);

    // The host's avatar goes out under its stand-in id, not a->ID() —
    // that is 0, which every receiver reads as its OWN actor. Falls
    // back to the real id if the mint could not run.
    const u16 minted  = host_actor_wire_id(mgr);
    const u16 wire_id = minted ? minted : a->ID();
    mgr->online_bulk().add_entity(wire_id, proxy_section_for_faction(host_faction),
                                  pos.x, pos.y, pos.z, xrr_spawn_body_yaw(a),
                                  gvid, lvid, /*alive=*/1,
                                  weapon_sec.c_str(), active_slot,
                                  visual_name, char_name,
                                  /*body*/1, /*mental*/1, /*movement*/2,
                                  host_flags, PLANNER_PLAYER_DUMMY,
                                  /*invulnerable*/0, /*owner_netid*/mgr->get_my_snetid());

    // Seed the host's own community to the joiner (same rationale as the
    // per-dummy seed above — the host_own_disguise_poll broadcast only
    // fires on change, so a late joiner never receives it).
    pcstr host_comm = host_faction;
    if (host_comm && std::strncmp(host_comm, "actor_", 6) == 0) host_comm += 6;
    xrr_send_disguise_mirror_to(mgr, peer_netid, mgr->get_my_snetid(), host_comm);
    return true;
}

// ── Phase 2: per-stalker inventory ───────────────────────────────────────
// CONTAINER_SNAPSHOT kind=Npc, FULL list: mirror spawns empty and needs the
// equipped weapon + outfit too. Sent immediately; peer queues each set
// until its mirror comes online (npc-inventory queue drains every tick).
static void send_join_inventories(XrrNetManager* mgr, u64 peer_netid, CObjectList& list, u32 n)
{
    HSteamNetConnection join_conn = k_HSteamNetConnection_Invalid;
    for (const auto& p : mgr->get_player_manager()->peers())
        if (p.netid == peer_netid) { join_conn = p.conn; break; }

    if (join_conn == k_HSteamNetConnection_Invalid)
        Msg("![xrRazom] EmitJoinSync: no connected peer %llu — inventory sweep dropped",
            peer_netid);

    u32 inv_count = 0;
    if (join_conn != k_HSteamNetConnection_Invalid)
        for (u32 i = 0; i < n; ++i)
        {
            CObject* o = list.o_get_by_iterator(i);
            if (!o) continue;
            if (smart_cast<CActor*>(o)) continue;

            CAI_Stalker* st = smart_cast<CAI_Stalker*>(o);
            if (!st) continue;

            const u16 host_id = o->ID();
            if (mgr->dummies().is_dummy(host_id)) continue;
            if (std::strncmp(o->cNameSect().c_str(), "stalker_xrr_proxy", 17) == 0) continue;
            if (!has_any_inventory_item(static_cast<CInventoryOwner*>(st))) continue;

            xrr_send_container_snapshot(join_conn, XrrSnapKind::Npc, host_id,
                                        /*flags=*/0, /*npc_full_list=*/true);
            ++inv_count;
        }
    Msg("[xrRazom][Server] EmitJoinSync: inventory for %u stalkers → peer %llu", inv_count, peer_netid);
}

void xrr_proxy_emit_join_sync_to(XrrNetManager* mgr, u64 peer_netid)
{
    if (!mgr->is_host() || !mgr->is_session_active() || !g_pGameLevel) return;

    CObjectList& list = Level().Objects;
    const u32    n    = list.o_count();

    // Joining peer's own proxy host id — skipped from the bulk so the peer
    // doesn't spawn a mirror of itself. Other peer proxies ARE emitted as
    // player-dummies so the joining peer sees existing peers.
    const u32 joining_proxy_id = mgr->dummies().host_id(peer_netid);

    // ── Phase 1: ALIFE_ONLINE_BULK ───────────────────────────────────────────
    mgr->online_bulk().begin(peer_netid);
    u32 bulk_count = 0;

    for (u32 i = 0; i < n; ++i)
    {
        CObject* o = list.o_get_by_iterator(i);
        if (!o) continue;

        const u16 host_id = o->ID();
        pcstr     section = o->cNameSect().c_str();

        // Player-dummy proxies handled BEFORE the class gates below: dummy is
        // CActor-derived (CXrrPeerAvatar), which those gates would silently drop.
        // Section check catches a dummy whose registration hasn't landed yet.
        // Emit with PLANNER_PLAYER_DUMMY + owner_netid so the peer registers it correctly.
        const bool is_dummy =
            mgr->dummies().is_dummy(host_id) ||
            std::strncmp(section, "stalker_xrr_proxy", 17) == 0 ||
            std::strcmp(section, AVATAR_SECTION) == 0;

        if (is_dummy)
        {
            if (bulk_add_peer_avatar(mgr, o, host_id, section, peer_netid, joining_proxy_id))
                ++bulk_count;
            continue;
        }

        // The host's own actor (never a dummy — dummies handled above).
        if (smart_cast<CActor*>(o)) continue;

        if (CAI_Crow* crow = smart_cast<CAI_Crow*>(o))
        {
            bulk_add_crow(mgr, crow);
            ++bulk_count;
            continue;
        }

        CCustomMonster* mon = smart_cast<CCustomMonster*>(o);
        if (!mon) continue;

        bulk_add_creature(mgr, o, mon, host_id, section);
        ++bulk_count;
    }

    // Host actor as a player-dummy proxy entry so the peer sees the host avatar.
    if (bulk_add_host_actor(mgr, peer_netid))
        ++bulk_count;

    mgr->online_bulk().flush();
    Msg("[xrRazom][Server] EmitJoinSync: %u entities → peer %llu", bulk_count, peer_netid);

    send_join_inventories(mgr, peer_netid, list, n);
}

// ── Peer proxy lifecycle (host side) ────────────────────────────────────────
// Spawn: creates the server entity, sets nickname/visual before it goes
// online, registers as a player dummy, queues initial weapon, fires a full
// PLAYER_STATE so the peer doesn't wait ~2s for the heartbeat. Release undoes it.

// Name, visual and rank/reputation, which the CSE must carry BEFORE it goes
// online: CharacterInfo().Init() runs during net_Spawn and reads them off the
// trader, and the SetRank / SetReputation setters need a CObject that does not
// exist yet. Community is the other pre-online write — the caller seeds it.
static void seed_proxy_cse(CSE_Abstract* se, pcstr nickname, pcstr visual,
                           const PeerPlayerData* pd)
{
    // Character name so the host UI shows the peer's nickname.
    if (nickname && nickname[0])
    {
        if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(se))
        {
            trader->m_character_name_str = nickname;
            trader->m_character_name     = TranslateName(nickname);
        }
    }

    // Visual, so the proxy comes online wearing the peer's selected outfit
    // instead of the section default.
    if (visual && visual[0])
    {
        if (auto* sev = smart_cast<CSE_Visual*>(se))
            sev->set_visual(visual, false);
    }

    if (pd)
    {
        if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(se))
        {
            if (pd->reputation != 0) trader->m_reputation = pd->reputation;
            if (pd->rank != 0)       trader->m_rank       = pd->rank;
        }
    }
}

// Priority: active disguise, then persisted true faction (PEER_FACTION_CHANGE
// keeps it current), then whatever CLIENT_READY supplied. Never null — callers
// index [0] unchecked. Aliases pd's strings, and the caller still reads it after
// switch_online has run Lua, so a handler rewriting those would dangle it.
static pcstr resolve_proxy_community(const PeerPlayerData* pd, pcstr faction)
{
    if (pd && !pd->disguise_faction.empty())
        return pd->disguise_faction.c_str();

    pcstr true_faction = (pd && !pd->faction.empty()) ? pd->faction.c_str() : faction;
    if (true_faction && std::strncmp(true_faction, "actor_", 6) == 0)
        true_faction += 6;
    return true_faction ? true_faction : "";
}

// Three things the proxy needs the moment it exists: online now, excluded from
// the host's save, and pinned so a-life can never switch it back offline.
static void pin_proxy_online(CALifeSimulator* alife, CSE_Abstract* se)
{
    // Force online immediately — on revisited levels the alife update loop has
    // 100+ entities queued from the level-load burst; the avatar would sit behind
    // them for seconds, dropping every PLAYER_STATE packet. switch_online here
    // triggers Process_spawn same-frame, so the CObject exists before the next RPC.
    if (auto* dyn = smart_cast<CSE_ALifeDynamicObject*>(se))
        alife->switch_online(dyn);

    // Proxies re-sync from the peer every level — never persist one into a host
    // save. Clearing flCanSave (after switch_online, so save-path only, never the
    // create() m_bALifeControl branch) excludes it from serialization; same
    // treatment as mirror NPCs (xrr_mirror_spawn).
    if (auto* ao = smart_cast<CSE_ALifeObject*>(se))
        ao->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);

    // Pin the proxy online: position is authoritative from the owning peer
    // (PLAYER_STATE), so the host's a-life switch must never take it offline —
    // that would drop PLAYER_STATE (net_Find null) and freeze/resurrect the
    // avatar from stale CSE. release_player_dummy + GE_DESTROY tear it down directly.
    if (auto* dyn = smart_cast<CSE_ALifeDynamicObject*>(se))
    {
        dyn->can_switch_offline(false);
        dyn->can_switch_online(false);
    }
}

// The peer's rejoin is a fresh new_game on its side, so everything it used to
// own has to be pushed back at it here. A RESTORE also ARMS the matching
// periodic reporter, which is why an empty blob is still worth sending.
static void restore_peer_session_state(XrrNetManager* mgr, u64 peer_netid, u16 proxy_id,
                                       PeerPlayerData* pd, pcstr applied_comm)
{
    // Restore persisted community/personal relations for the new proxy ID.
    if (pd)
    {
        xrr_restore_proxy_relations(proxy_id, *pd);
        // Record the avatar's entity id on the PeerDb record. Consumers match
        // on it (spawn_weapon_entity's PeerDb enrichment — the
        // corpse-weapon bake). mark_disconnected zeroes it with the rest of
        // the lifecycle fields.
        pd->proxy_host_id = proxy_id;
    }

    // Mirror the seeded community (disguise or true faction) to OTHER peers'
    // local copies right away — their avatar respawns from the neutral section
    // and the on-change rebroadcast the owner's first PEER_DISGUISE used to give
    // is gone. DISGUISE_RESTORE arming seeds the reporter so no echo report fires.
    if (applied_comm[0])
        xrr_send_disguise_mirror(mgr, peer_netid, applied_comm);

    // Push disguise back onto the peer's recreated actor: rejoin is a fresh
    // new_game seeded with the TRUE faction, so without this the local half
    // never survives transition/save-load. Always send, even empty — it ARMS
    // the peer's PEER_DISGUISE reporter, so its first report won't wipe this restore.
    xrr_send_disguise_restore(mgr, peer_netid,
                              pd ? pd->disguise_faction.c_str() : "");

    // The suspicion inputs the evaluator holds are from the previous proxy
    // incarnation (or the load-time default item_factor=100 = max equipment
    // suspicion). Gate the evaluator off this proxy until the peer's first fresh
    // PEER_DISGUISE_INPUT report of this incarnation.
    if (pd)
        pd->disguise_input_seen = false;

    // New incarnation: progress-delta baseline must re-seed lazily (first delta
    // tick) against the LIVE post-Init rank/rep, not the CSE values seeded before
    // the spawn (CharacterInfo::Init leaves those at NO_RANK/unset until
    // InitSpecificCharacter fills them) — seeding early would ship
    // live_rank - NO_RANK as fake earned progress.
    if (pd)
        pd->fwd_base_valid = false;

    // The c2c matrix feeds every relation the peer computes; ship the host's live
    // state (ltx defaults + the playthrough's set_community_relation history)
    // ahead of the goodwill sync on the same reliable stream, so the peer's
    // crosshair math matches host behaviour from the first frame.
    xrr_send_community_relations_snapshot(peer_netid);

    // Sync current community goodwill to the peer so its faction UI is correct.
    xrr_send_relation_sync(proxy_id);

    // Restore the peer's persisted rank/reputation onto its recreated actor.
    // Rank/rep are peer-authored (a dozen local game_statistics sources the host
    // never sees), so they live in PeerDb and are seeded here — not via the
    // continuous RELATION_SYNC, which would clobber the live value mid-session.
    if (pd)
        xrr_send_peer_progress_restore(mgr, peer_netid, pd->rank, pd->reputation);

    // Restore the peer's persisted PDA game_statistics counts onto its recreated
    // actor's game_statistics tables (peer-authored, same rationale as rank/rep).
    // Sent even for an empty blob: xrr_peer_stats_set stays disarmed until this
    // RESTORE seeds its baseline.
    if (pd)
        xrr_send_peer_stats_restore(mgr, peer_netid, pd->stats_blob.c_str());

    // Restore the peer's persisted survival condition (satiety/thirst/sleep) onto
    // its recreated actor. Same arming contract — xrr_peer_condition_set stays
    // disarmed until this RESTORE seeds it.
    if (pd)
        xrr_send_peer_condition_restore(mgr, peer_netid, pd->condition_blob.c_str());

    // Hand the peer its persisted vars back (PEER_VAR) — its local mirror died
    // with the previous session's Lua VM. One message per var; nothing to arm,
    // Lua polls the mirror on demand.
    if (pd)
        for (const auto& var : pd->vars)
            xrr_send_peer_var_push(mgr, peer_netid, var.first.c_str(), var.second.c_str());

    // Seed the party-HUD portrait source from the persisted outfit — the live
    // PLAYER_EQUIPPED that would otherwise populate it only fires on change.
    if (pd)
        mgr->dummies().set_armor(peer_netid, pd->armor_section.c_str());

    // Push host's current actor state immediately — peer renders the host avatar
    // at the correct pose without waiting for the ~2s heartbeat.
    xrr_player_sync_send_full(mgr, peer_netid);
}

void xrr_proxy_spawn(XrrNetManager* mgr, u64 peer_netid, pcstr nickname, pcstr visual,
                     pcstr faction, pcstr weapon_section, u8 active_slot,
                     float x, float y, float z, u32 lvid, u32 gvid)
{
    if (!mgr->is_host() || !mgr->is_session_active() || !g_pGameLevel) return;

    CALifeSimulator* alife = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!alife) return;

    pcstr proxy_section = proxy_section_for_faction(faction);

    Fvector pos; pos.set(x, y, z);
    pos = find_free_spawn_pos(pos);
    lvid = ai().level_graph().vertex_id(pos);

    // Bound the proxy's id so OTHER peers can adopt it — an unbounded mint could
    // land on another peer's bootstrap statics. Returns a RESERVATION (taking a
    // taken id is R_ASSERT); free+re-take runs same-tick. Failure is u16(-1),
    // NOT 0, despite the declaration claiming it always returns a live one.
    const u16  want    = xrr::idspace::host_mint_possession_id();
    const bool bounded = (want != u16(-1));
    if (bounded)
        Level().Server->FreeID(want, 0);
    CSE_Abstract* se = alife->spawn_item(proxy_section, pos, lvid, gvid,
                                         ALife::_OBJECT_ID(-1), true,
                                         bounded ? want : u16(-1));
    if (!se)
    {
        Msg("![xrRazom][Server] xrr_proxy_spawn: alife create failed for peer %llu", peer_netid);
        return;
    }

    const u16 proxy_id = se->ID;

    PeerPlayerData* pd = mgr->peer_db().find(nickname);
    seed_proxy_cse(se, nickname, visual, pd);

    // Seed community on the CSE — MUST happen before switch_online (like rep/rank
    // inside seed_proxy_cse) so CharacterInfo().Init picks it up; xrr_avatar is
    // faction-neutral, so unseeded reads as Loner.
    pcstr applied_comm = resolve_proxy_community(pd, faction);
    if (applied_comm[0])
        xrr_seed_cse_community(se, applied_comm);

    mgr->register_player_dummy(peer_netid, proxy_id, proxy_id);

    if (weapon_section && weapon_section[0] && active_slot > 0)
        mgr->dummies().register_proxy_weapon(proxy_id, active_slot, weapon_section);

    pin_proxy_online(alife, se);
    restore_peer_session_state(mgr, peer_netid, proxy_id, pd, applied_comm);

    Msg("[xrRazom][Server] Spawned peer proxy id=%u nick=%s section=%s comm=%s for peer %llu",
        proxy_id, nickname ? nickname : "?", proxy_section,
        applied_comm[0] ? applied_comm : "(none)", peer_netid);
}

void xrr_proxy_release(XrrNetManager* mgr, u64 peer_netid)
{
    if (!mgr->is_host()) return;

    const u32 host_id = mgr->dummies().host_id(peer_netid);
    if (host_id == 0)
    {
        // No proxy was registered (peer disconnected before reaching CLIENT_READY).
        mgr->release_player_dummy(peer_netid);  // idempotent — clears any partial state
        return;
    }

    // Snapshot proxy relations before destroying the entity.
    xr_string nick = mgr->get_player_manager()->peer_nickname(peer_netid);
    PeerPlayerData* pd = mgr->peer_db().find(nick.c_str());
    if (pd && g_pGameLevel)
    {
        xrr_snapshot_proxy_relations(static_cast<u16>(host_id), *pd);
        xrr_absorb_proxy_progress_drift(static_cast<u16>(host_id), *pd);
    }
    else
        Msg("![xrRazom] xrr_proxy_release: cannot snapshot relations — nick='%s' pd=%p level=%p",
            nick.c_str(), pd, g_pGameLevel);

    // Release the alife server entity: xrr_release_entity sends GE_DESTROY for an
    // online proxy (engine recursively destroys inventory children before parent),
    // or alife->release when offline. A raw alife->release on an online proxy is a
    // no-op here — the proxy stays in the world and its id gets recycled under it.
    if (const CALifeSimulator* ca = ai().get_alife())
    {
        if (ca->objects().object(static_cast<u16>(host_id), true))
            xrr_release_entity(static_cast<u16>(host_id));
    }

    // Notify peers so their mirror copies of this proxy go away too.
    xrr_alife_send_entity_released(mgr, host_id);

    // Drop the player-dummy registration and any queued initial weapon.
    mgr->release_player_dummy(peer_netid);
    u8 dummy_slot; xr_string dummy_sec;
    mgr->dummies().consume_proxy_weapon(static_cast<u16>(host_id), dummy_slot, dummy_sec);

    Msg("[xrRazom][Server] Released peer proxy id=%u for peer %llu", host_id, peer_netid);
}

// Snapshot every live proxy's relations into PeerDb, called right before the
// sidecar is serialized (host save), so a mid-session save persists current
// reputation/rank/goodwill instead of stale values from the last
// xrr_proxy_release — without this, save→reload re-seeds from last-disconnect state.
void xrr_proxy_snapshot_all_relations(XrrNetManager* mgr)
{
    if (!mgr->is_host() || !g_pGameLevel) return;

    for (const auto& peer : mgr->get_player_manager()->peers())
    {
        const u32 host_id = mgr->dummies().host_id(peer.netid);
        if (host_id == 0) continue;
        PeerPlayerData* pd = mgr->peer_db().find(peer.nickname.c_str());
        if (pd)
            xrr_snapshot_proxy_relations(static_cast<u16>(host_id), *pd);
    }
}

u32 xrr_proxy_host_avatar_host_id(const XrrNetManager* mgr)
{
    const u64 h = mgr->online_bulk().inbound_source_netid();
    return h ? mgr->dummies().host_id(h) : 0;
}
