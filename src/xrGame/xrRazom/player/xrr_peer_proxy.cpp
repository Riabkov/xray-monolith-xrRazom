#include "stdafx.h"
#include "pch_script.h"
#include "../net/xrr_net_manager.h"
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
// Contract and rationale in xrr_net_manager.h. The two functions below are the
// only code that reads or writes it, so the cache sits with them.
static u16 s_host_actor_wire_id = 0;

u16 XrrNetManager::host_actor_wire_id()
{
    if (s_host_actor_wire_id != 0)
        return s_host_actor_wire_id;
    if (!is_host() || !g_pGameLevel || !Level().Server)
        return 0;   // caller falls back to the actor's real id (pre-stage-3)

    // Frontier 0 = "resolve it yourself": host_mint_possession_id takes the max
    // across outstanding leases, then the bootstrap watermark. By the time the
    // join bulk is built the joining peer's LOAD_LEVEL lease exists, so the id
    // lands above the peer's frontier and its adopt probe clears.
    const u16 minted = xrr::idspace::host_mint_possession_id();
    if (minted == 0)
    {
        // Documented as "always returns a live reservation", so this is a
        // should-not-happen. Do NOT cache it: caching 0 would silently pin the
        // avatar to the fallback for the whole world entry, and retrying next
        // join is free.
        Msg("![xrRazom][idspace][w5] host-actor wire id mint FAILED — avatar falls "
            "back to the relative id 0 this join");
        return 0;
    }
    s_host_actor_wire_id = minted;
    Msg("[xrRazom][idspace][w5] host-actor wire id minted: %u (real actor id stays 0)",
        u32(s_host_actor_wire_id));
    return s_host_actor_wire_id;
}

void XrrNetManager::drop_host_actor_wire_id(const char* reason)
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

// ── Join-time bulk: online entities + inventories → single peer ───────────────
// Replaces the Lua emit_online_entities_to_peer + send_inventories_to_peer pair
// from xrr_net_server.script. Walks Level().Objects directly so there's no
// per-entity Lua round-trip. Inventory packets are sent immediately after the
// entity bulk; the peer's drain_pending_inventories holds them until each
// mirror is online.

void XrrNetManager::emit_join_sync_to(u64 peer_netid)
{
    if (!is_host() || !is_session_active() || !g_pGameLevel) return;

    CObjectList& list = Level().Objects;
    const u32    n    = list.o_count();

    // Joining peer's own proxy host id — skipped from the bulk so the peer
    // doesn't spawn a mirror of itself. Other peer proxies ARE emitted as
    // player-dummies so the joining peer sees existing peers.
    const u32 joining_proxy_id = player_dummy_host_id(peer_netid);

    // ── Phase 1: ALIFE_ONLINE_BULK ───────────────────────────────────────────
    m_online_bulk.begin(peer_netid);
    u32 bulk_count = 0;

    for (u32 i = 0; i < n; ++i)
    {
        CObject* o = list.o_get_by_iterator(i);
        if (!o) continue;

        const u16 host_id = o->ID();
        pcstr     section = o->cNameSect().c_str();

        // Player-dummy proxy entries (other peers' avatars) — handled BEFORE the
        // class gates below: the dummy is CActor-derived (CXrrPeerAvatar), which
        // the CActor skip / CCustomMonster gate would silently drop from the
        // bulk. is_player_dummy is ID-based; the section check catches a dummy
        // whose registration hasn't landed yet. Emit with PLANNER_PLAYER_DUMMY +
        // owner_netid so the joining peer registers each dummy under the correct
        // peer netid.
        const bool is_dummy =
            is_player_dummy(host_id) ||
            std::strncmp(section, "stalker_xrr_proxy", 17) == 0 ||
            std::strcmp(section, AVATAR_SECTION) == 0;

        if (is_dummy)
        {
            // Skip the joining peer's own proxy — the peer doesn't need a mirror
            // of itself. Other peer proxies still need to be emitted.
            if (static_cast<u32>(host_id) == joining_proxy_id) continue;

            const u64 owner_netid = player_dummy_peer_netid(host_id);
            if (owner_netid == 0) continue;  // not registered yet — skip

            CGameObject*     go   = smart_cast<CGameObject*>(o);
            CInventoryOwner* iown = smart_cast<CInventoryOwner*>(o);
            if (!go || !iown) continue;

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

            m_online_bulk.add_entity(host_id, section,
                                     pos.x, pos.y, pos.z, xrr_spawn_body_yaw(go),
                                     gvid, lvid, /*alive=*/1,
                                     weapon_sec, active_slot,
                                     visual_name, char_name,
                                     /*body*/1, /*mental*/1, /*movement*/2,
                                     /*flags*/0, PLANNER_PLAYER_DUMMY,
                                     /*invulnerable*/0, owner_netid);
            ++bulk_count;

            // Seed this player's community (faction colour) to the joiner: the
            // avatar spawns from the neutral xrr_avatar section and the change-
            // driven DISGUISE_MIRROR broadcast never re-fires for a late joiner.
            // The live proxy community already reflects an active disguise.
            pcstr comm = *iown->CharacterInfo().Community().id();
            if (comm && std::strncmp(comm, "actor_", 6) == 0) comm += 6;
            rpc_disguise_mirror_to(peer_netid, owner_netid, comm);
            continue;
        }

        // The host's own actor (never a dummy — dummies handled above).
        if (smart_cast<CActor*>(o)) continue;

        if (CAI_Crow* crow = smart_cast<CAI_Crow*>(o))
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
            m_online_bulk.add_entity(o->ID(), o->cNameSect().c_str(),
                                     pos.x, pos.y, pos.z, xrr_spawn_body_yaw(o),
                                     gvid, lvid, alive,
                                     "", 0, "", "", 0, 0, 0, 0, 0);
            ++bulk_count;
            continue;
        }

        CCustomMonster* mon = smart_cast<CCustomMonster*>(o);
        if (!mon) continue;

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
            // Snapshot the host NPC's *actual* drawn weapon. ActiveItem() is null
            // when the host has stowed its weapon (scripted idle/sit/talk) — those
            // NPCs render no weapon on the host, so the mirror must be weaponless too.
            // A relaxed stalker that strapped its rifle is still the active item (in
            // strapped pose), so it reads non-null here and is carried normally.
            // The transient null of a fresh-spawned NPC mid-draw is covered by the
            // runtime ALIFE_NPC_WEAPON_CHANGE, which now survives the spawn race via
            // the host-id-keyed deferral (MirrorRegistry::apply_weapon_change).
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

        m_online_bulk.add_entity(host_id, section,
                                 pos.x, pos.y, pos.z, xrr_spawn_body_yaw(mon),
                                 gvid, lvid, alive,
                                 weapon_sec, active_slot,
                                 visual_name, char_name,
                                 body_state, mental_state, movement_type, flags, planner_state,
                                 invulnerable, /*owner_netid*/0, community);
        ++bulk_count;
    }

    // Host actor as a player-dummy proxy entry so the peer sees the host avatar.
    if (CActor* a = smart_cast<CActor*>(Level().CurrentEntity()))
    {
        if (a->g_Alive())
        {
            const Fvector& pos  = a->Position();
            const u32      lvid = a->ai_location().level_vertex_id();
            const u16      gvid = a->ai_location().game_vertex_id();

            pcstr visual_name = a->cNameVisual().c_str();
            // Weapon via the SAME resolution the PLAYER_EQUIPPED poll baseline
            // uses (resolve_avatar_weapon): in-hand weapon/grenade, incoming
            // weapon mid-switch, or — when holstered — the last-held strappable
            // weapon slung on the back. PDA filtering lives inside the resolver
            // (its pose flows through the detector channel; see 88676ef7).
            // Reading ActiveItem() raw here shipped a weaponless entry on a
            // join-while-holstered, while the host's poll baseline already held
            // the slung weapon — so the host's later re-draw of that same
            // weapon changed nothing in the poll and no PLAYER_EQUIPPED fired:
            // the joiner's host-dummy stood empty-handed until a real switch.
            xr_string weapon_sec;
            u8        active_slot = NO_ACTIVE_SLOT;
            xrr_resolve_avatar_weapon_view(a, weapon_sec, active_slot);

            // Use the host's own nickname rather than the actor CSE's
            // m_character_name — the latter is the actor section's default
            // ("Marked One" etc.), not the player's chosen handle.
            pcstr char_name = get_nickname();

            // Host actor's community is "actor_<faction>" (set by faction-select).
            // Pick the matching proxy section so peer mirror's community lines up
            // with what host-side NPCs already see.
            pcstr host_faction = "";
            if (auto* iown = smart_cast<CInventoryOwner*>(a))
                host_faction = *iown->CharacterInfo().Community().id();

            u8 host_flags = derive_player_flags(a);

            // Wave 5 stage 3: the host's avatar goes out under its stand-in id,
            // not a->ID() — that is 0, which every receiver reads as its OWN
            // actor. Falls back to the real id if the mint could not run, which
            // is exactly the pre-stage-3 behaviour.
            const u16 minted  = host_actor_wire_id();
            const u16 wire_id = minted ? minted : a->ID();
            m_online_bulk.add_entity(wire_id, proxy_section_for_faction(host_faction),
                                     pos.x, pos.y, pos.z, xrr_spawn_body_yaw(a),
                                     gvid, lvid, /*alive=*/1,
                                     weapon_sec.c_str(), active_slot,
                                     visual_name, char_name,
                                     /*body*/1, /*mental*/1, /*movement*/2,
                                     host_flags, PLANNER_PLAYER_DUMMY,
                                     /*invulnerable*/0, /*owner_netid*/get_my_snetid());
            ++bulk_count;

            // Seed the host's own community to the joiner (same rationale as the
            // per-dummy seed above — the host_own_disguise_poll broadcast only
            // fires on change, so a late joiner never receives it).
            pcstr host_comm = host_faction;
            if (host_comm && std::strncmp(host_comm, "actor_", 6) == 0) host_comm += 6;
            rpc_disguise_mirror_to(peer_netid, get_my_snetid(), host_comm);
        }
    }

    m_online_bulk.flush();
    Msg("[xrRazom][Server] EmitJoinSync: %u entities → peer %llu", bulk_count, peer_netid);

    // ── Phase 2: per-stalker inventory ───────────────────────────────────────
    // CONTAINER_SNAPSHOT kind=Npc, FULL list (m_all): the mirror spawns empty
    // and must receive the equipped weapon + outfit too. Sent immediately; the
    // peer queues each set until its mirror is online (the npc-inventory queue
    // drains every tick).
    HSteamNetConnection join_conn = k_HSteamNetConnection_Invalid;
    for (const auto& p : m_players.peers())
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
            if (is_player_dummy(host_id)) continue;
            if (std::strncmp(o->cNameSect().c_str(), "stalker_xrr_proxy", 17) == 0) continue;
            if (!has_any_inventory_item(static_cast<CInventoryOwner*>(st))) continue;

            xrr_send_container_snapshot(join_conn, XrrSnapKind::Npc, host_id,
                                        /*flags=*/0, /*npc_full_list=*/true);
            ++inv_count;
        }
    Msg("[xrRazom][Server] EmitJoinSync: inventory for %u stalkers → peer %llu", inv_count, peer_netid);
}

// ── Peer proxy lifecycle (host side) ──────────────────────────────────────────
// Spawn: creates the server entity, sets nickname/visual on the CSE before it
// goes online, registers it as a player dummy, queues the initial weapon, and
// fires a full PLAYER_STATE so the peer doesn't wait up to ~2s for the heartbeat.
// Release: tears all of the above down on disconnect.

void XrrNetManager::spawn_peer_proxy(u64 peer_netid, pcstr nickname, pcstr visual,
                                     pcstr faction, pcstr weapon_section, u8 active_slot,
                                     float x, float y, float z, u32 lvid, u32 gvid)
{
    if (!is_host() || !is_session_active() || !g_pGameLevel) return;

    CALifeSimulator* alife = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!alife) return;

    pcstr proxy_section = proxy_section_for_faction(faction);

    Fvector pos; pos.set(x, y, z);
    pos = find_free_spawn_pos(pos);
    lvid = ai().level_graph().vertex_id(pos);

    // Wave 5 stage 3 tail: bound the proxy's id so OTHER peers can adopt it. An
    // unbounded fresh mint lands wherever the host's generator happens to be,
    // which on a mature host includes another peer's bootstrap statics — peer B
    // mirroring peer A's avatar would then fall back to an identity-less mint.
    // Two machines never show it: a peer only mirrors the HOST's avatar.
    // host_mint_possession_id bounds above the max frontier across ALL leases,
    // which is the bound this needs — the id must clear every connected peer.
    //
    // It returns a RESERVATION, and PerformIDgen on a taken id is an R_ASSERT,
    // so free it and re-take it through the requested path — the
    // xrr_promote_leased_id dance, safe for the same reason: both statements run
    // on the host main tick with nothing in between, and the free goes back into
    // the generator that just minted it (freeing across a REBUILT one is what
    // corrupts the block lists). Failure returns u16(-1), not 0 — the wrong
    // sentinel test here would FreeID the invalid marker itself.
    const u16  want    = xrr::idspace::host_mint_possession_id();
    const bool bounded = (want != u16(-1));
    if (bounded)
        Level().Server->FreeID(want, 0);
    CSE_Abstract* se = alife->spawn_item(proxy_section, pos, lvid, gvid,
                                         ALife::_OBJECT_ID(-1), true,
                                         bounded ? want : u16(-1));
    if (!se)
    {
        Msg("![xrRazom][Server] spawn_peer_proxy: alife create failed for peer %llu", peer_netid);
        return;
    }

    const u16 proxy_id = se->ID;

    // Set character name on the trader CSE so the host UI shows the peer's nickname.
    if (nickname && nickname[0])
    {
        if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(se))
        {
            trader->m_character_name_str = nickname;
            trader->m_character_name     = TranslateName(nickname);
        }
    }

    // Set visual on the CSE before net_Spawn so the proxy comes online wearing
    // the peer's selected outfit instead of the section default.
    if (visual && visual[0])
    {
        if (auto* sev = smart_cast<CSE_Visual*>(se))
            sev->set_visual(visual, false);
    }

    // Set rep/rank on the SE entity BEFORE switch_online so that
    // CharacterInfo().Init(pTrader) during net_Spawn picks up the correct
    // values. SetReputation/SetRank need the CObject which doesn't exist yet.
    PeerPlayerData* pd = m_peer_db.find(nickname);
    if (pd)
    {
        if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(se))
        {
            if (pd->reputation != 0) trader->m_reputation = pd->reputation;
            if (pd->rank != 0)       trader->m_rank       = pd->rank;
        }
    }

    // Seed the community on the CSE — MUST happen before switch_online, like rep/rank
    // above, so CharacterInfo().Init picks it up during net_Spawn. The xrr_avatar
    // section is faction-neutral (character_profile actor_stalker), so an un-seeded
    // proxy reads as Loner to the host's target UI and relation checks. A live-entity
    // apply from this call stack always misses: the client CObject spawns via the
    // game-event queue, later this frame. Priority: still-active disguise (sidecar
    // v10 — covers save/load, transition and an early PEER_DISGUISE alike), then the
    // persisted true faction (PEER_FACTION_CHANGE keeps it current), then the
    // CLIENT_READY-supplied one.
    pcstr applied_comm = "";
    if (pd && !pd->disguise_faction.empty())
        applied_comm = pd->disguise_faction.c_str();
    else
    {
        pcstr true_faction = (pd && !pd->faction.empty()) ? pd->faction.c_str() : faction;
        if (true_faction && std::strncmp(true_faction, "actor_", 6) == 0)
            true_faction += 6;
        if (true_faction) applied_comm = true_faction;
    }
    if (applied_comm[0])
        xrr_seed_cse_community(se, applied_comm);

    register_player_dummy(peer_netid, proxy_id, proxy_id);

    if (weapon_section && weapon_section[0] && active_slot > 0)
        register_proxy_spawn_weapon(proxy_id, active_slot, weapon_section);

    // Force online immediately — on revisited levels the alife update loop has
    // 100+ entities queued for switch_online from the level load burst.  The avatar
    // would sit behind them for several seconds, dropping every PLAYER_STATE packet
    // in the meantime. Calling switch_online here triggers Process_spawn in the
    // same frame, so the CObject exists before the next RPC dispatch.
    if (auto* dyn = smart_cast<CSE_ALifeDynamicObject*>(se))
        alife->switch_online(dyn);

    // Proxies are re-synced from the peer on every level — never persist one into
    // a host save. Clearing flCanSave (after switch_online, so it's save-path only,
    // never the create() m_bALifeControl branch) excludes the proxy + its child
    // subtree from serialization, so a transition autosave / manual save reload
    // resurrects no stale proxy. Same treatment as mirror NPCs (xrr_mirror_spawn);
    // the engine's net_Stop/Unload frees the live CObject on quit/transition.
    if (auto* ao = smart_cast<CSE_ALifeObject*>(se))
        ao->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);

    // Pin the proxy online: its position is authoritative from the owning peer
    // (PLAYER_STATE), so the host's own a-life switch must never take it offline
    // when the host actor wanders — that would drop PLAYER_STATE (net_Find null)
    // and let the avatar freeze / resurrect from stale CSE. The per-player bubble
    // already keeps it online (the proxy sits at its peer's position), but pinning
    // removes the dependency on that distance math for the avatars. Same treatment
    // as mirror NPCs (xrr_mirror_spawn). release_player_dummy + GE_DESTROY tear it
    // down directly, not via a switch.
    if (auto* dyn = smart_cast<CSE_ALifeDynamicObject*>(se))
    {
        dyn->can_switch_offline(false);
        dyn->can_switch_online(false);
    }

    // Restore persisted community/personal relations for the new proxy ID.
    if (pd)
    {
        xrr_restore_proxy_relations(proxy_id, *pd);
        // Record the avatar's entity id on the PeerDb record. Consumers match
        // on it (spawn_weapon_entity's PeerDb enrichment — the proto-53
        // corpse-weapon bake). mark_disconnected zeroes it with the rest of
        // the lifecycle fields.
        pd->proxy_host_id = proxy_id;
    }

    // Mirror the seeded community (disguise or true faction) to the OTHER peers'
    // local copies of this player right away. Their avatar copy respawns from the
    // neutral section, and the on-change rebroadcast the owner's first PEER_DISGUISE
    // report used to provide is gone — the DISGUISE_RESTORE arming seeds the
    // reporter so no echo report fires.
    if (applied_comm[0])
        rpc_disguise_mirror(peer_netid, applied_comm);

    // Push the disguise back onto the peer's recreated actor: a peer rejoin is a
    // fresh new_game seeded with the TRUE faction, so without this the local half
    // of the disguise (live community + gameplay_disguise is_disguised) never
    // survives a transition or save-load. Always send — even empty — so the peer
    // ARMS its PEER_DISGUISE reporter (disarmed until this arrives, keeping its
    // first report from wiping the just-restored proxy community above).
    rpc_disguise_restore(peer_netid,
                         pd ? pd->disguise_faction.c_str() : "");

    // The suspicion inputs the evaluator holds are from the previous proxy
    // incarnation (or the load-time default item_factor=100 = max equipment
    // suspicion). Gate the evaluator off this proxy until the peer's first fresh
    // PEER_DISGUISE_INPUT report of this incarnation.
    if (pd)
        pd->disguise_input_seen = false;

    // New proxy incarnation: the progress-delta baseline must re-seed against
    // THIS object's rank/rep (lazily, first delta tick) — diffing against the
    // previous incarnation's base would forward the restore as earned progress.
    //
    // Lazily, and NOT from the CSE values seeded above: those are only an input
    // to CCharacterInfo::Init, which hands an unset rank (the m_rank == NO_RANK
    // a fresh pd->rank == 0 leaves in place) to InitSpecificCharacter to fill
    // from the profile's RankDef. Seeding the baseline off the CSE therefore
    // anchors it to a large negative sentinel, and the first delta tick ships
    // live_rank - NO_RANK to the peer as earned progress. The live value only
    // exists after net_Spawn, so the first tick that can read it is the first
    // place the baseline can be taken.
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
        rpc_peer_progress_restore(peer_netid, pd->rank, pd->reputation);

    // Restore the peer's persisted PDA game_statistics counts onto its recreated
    // actor's game_statistics tables (peer-authored, same rationale as rank/rep).
    // Always send — even an empty blob — so the peer ARMS its periodic reporter
    // (xrr_set_local_stats_blob stays disarmed until this RESTORE seeds the baseline).
    if (pd)
        rpc_peer_stats_restore(peer_netid, pd->stats_blob.c_str());

    // Restore the peer's persisted survival condition (satiety/thirst/sleep) onto its
    // recreated actor. Always send — even an empty blob — so the peer ARMS its periodic
    // reporter (xrr_set_local_condition_blob stays disarmed until this RESTORE seeds it).
    if (pd)
        rpc_peer_condition_restore(peer_netid, pd->condition_blob.c_str());

    // Hand the peer its persisted vars back (PEER_VAR) — its local mirror died
    // with the previous session's Lua VM. One message per var; nothing to arm,
    // Lua polls the mirror on demand.
    if (pd)
        for (const auto& var : pd->vars)
            rpc_peer_var_push(peer_netid, var.first.c_str(), var.second.c_str());

    // Seed the party-HUD portrait source from the persisted outfit — the live
    // PLAYER_EQUIPPED that would otherwise populate it only fires on change.
    if (pd)
        set_player_dummy_armor(peer_netid, pd->armor_section.c_str());

    // Push host's current actor state immediately — peer renders the host avatar
    // at the correct pose without waiting for the ~2s heartbeat.
    xrr_player_sync_send_full(this, peer_netid);

    Msg("[xrRazom][Server] Spawned peer proxy id=%u nick=%s section=%s comm=%s for peer %llu",
        proxy_id, nickname ? nickname : "?", proxy_section,
        applied_comm[0] ? applied_comm : "(none)", peer_netid);
}

void XrrNetManager::release_peer_proxy(u64 peer_netid)
{
    if (!is_host()) return;

    const u32 host_id = player_dummy_host_id(peer_netid);
    if (host_id == 0)
    {
        // No proxy was registered (peer disconnected before reaching CLIENT_READY).
        release_player_dummy(peer_netid);  // idempotent — clears any partial state
        return;
    }

    // Snapshot proxy relations before destroying the entity.
    xr_string nick = get_player_manager()->peer_nickname(peer_netid);
    PeerPlayerData* pd = m_peer_db.find(nick.c_str());
    if (pd && g_pGameLevel)
    {
        xrr_snapshot_proxy_relations(static_cast<u16>(host_id), *pd);
        xrr_absorb_proxy_progress_drift(static_cast<u16>(host_id), *pd);
    }
    else
        Msg("![xrRazom] release_peer_proxy: cannot snapshot relations — nick='%s' pd=%p level=%p",
            nick.c_str(), pd, g_pGameLevel);

    // Release the alife server entity. xrr_release_entity sends GE_DESTROY for the
    // online proxy (engine recursively rejects + destroys its inventory children
    // before the parent), or alife->release when offline. A raw alife->release on
    // an online proxy is a no-op for our needs — the proxy wouldn't leave the world
    // and its id would be recycled under the live CObject.
    if (const CALifeSimulator* ca = ai().get_alife())
    {
        if (ca->objects().object(static_cast<u16>(host_id), true))
            xrr_release_entity(static_cast<u16>(host_id));
    }

    // Notify peers so their mirror copies of this proxy go away too.
    rpc_entity_released(host_id);

    // Drop the player-dummy registration and any queued initial weapon.
    release_player_dummy(peer_netid);
    u8 dummy_slot; xr_string dummy_sec;
    consume_proxy_spawn_weapon(static_cast<u16>(host_id), dummy_slot, dummy_sec);

    Msg("[xrRazom][Server] Released peer proxy id=%u for peer %llu", host_id, peer_netid);
}

// Snapshot every live proxy's relations into PeerDb. Called right before the
// sidecar is serialized (host save) so a mid-session save persists current
// reputation/rank/goodwill instead of the stale values left from the last
// release_peer_proxy. Without this, a save→reload re-seeds peers from a snapshot
// taken whenever they last disconnected.
void XrrNetManager::snapshot_all_proxy_relations()
{
    if (!is_host() || !g_pGameLevel) return;

    for (const auto& peer : get_player_manager()->peers())
    {
        const u32 host_id = player_dummy_host_id(peer.netid);
        if (host_id == 0) continue;
        PeerPlayerData* pd = m_peer_db.find(peer.nickname.c_str());
        if (pd)
            xrr_snapshot_proxy_relations(static_cast<u16>(host_id), *pd);
    }
}
