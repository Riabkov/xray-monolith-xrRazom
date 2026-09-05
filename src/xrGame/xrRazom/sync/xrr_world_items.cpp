#include "stdafx.h"
#include "pch_script.h"
#include "xrr_world_items.h"
#include "xrr_mirror_map.h"
#include "xrr_item_se_data.h"
#include "xrr_item_snapshot.h"  // ITEM_SPAWN payload
#include "xrr_container_sync.h" // xrr_defer_item_props, xrr_spawn_item_with_snapshot
#include "xrr_join_chunk.h"     // JoinBulkChunker (JOIN_WORLD_ITEMS chunking)
#include "xrr_entity_release.h"
#include "xrr_possession.h"     // xrr_note_avatar_item_reject
#include "xrr_pda_sync.h"       // resolve_fact_parent: stash-anchor membership
#include "xrr_trade_sync.h"     // xrr_host_restock_pending
#include "xrr_world_objects.h"  // chained dispatch for non-item dynamic visuals
#include "xrr_world_seed.h"     // deferred se_object blob flush
#include "../core/xrr_engine_bridge.h"  // xrr_is_player_dummy
#include "../net/xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "../mirror/xrr_mirror_registry.h"
#include "../player/xrr_peer_data.h"    // ITEM_STATE apply: PeerInventoryItem diff
#include "../player/xrr_peer_proxy.h"   // host avatar id — the host-actor parent decode
#include "Level.h"
#include "InventoryBox.h"       // creation seam: deliverable-parent classification
#include "InventoryOwner.h"     // refresh_if_container: live-owner arm
#include "Inventory_item.h"
#include "Weapon.h"
#include "WeaponAmmo.h"
#include "Missile.h"            // the non-alife fake missile a thrown bolt flies as
#include "Explosive.h"
#include "entity_alive.h"
#include "GameObject.h"
#include "PhysicsShellHolder.h"
#include "ai_object_location.h"   // spawn_item_into_parent: holder's lvid/gvid
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "level_graph.h"
#include "xrServer_Objects_ALife_Items.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include <algorithm>   // std::remove_if (verb-exemption expiry)

// ── Suppression map ─────────────────────────────────────────────────────────
// Prevents duplicate ITEM_SPAWN when reject + net_Spawn fire for the same
// item, and prevents echo-back to the peer whose DROP / TAKE_GROUND intent
// caused it.

struct WorldItemSuppress
{
    u16  item_id;
    u32  sender_conn;   // 0 = any; non-zero = skip only this peer
    u32  expire_tick;
    bool spawn_only;    // see the header: announced elsewhere, not unannounced
};

static xr_vector<WorldItemSuppress> s_suppress;
static constexpr u32 SUPPRESS_TTL_MS = 2000;

void xrr_suppress_world_item(u16 item_id, u32 sender_conn_or_zero, bool spawn_only)
{
    s_suppress.push_back({ item_id, sender_conn_or_zero,
                           Device.dwTimeGlobal + SUPPRESS_TTL_MS, spawn_only });
}

bool xrr_is_world_item_suppressed(u16 item_id, u32 conn, bool spawn_seam)
{
    u32 now = Device.dwTimeGlobal;
    for (auto it = s_suppress.begin(); it != s_suppress.end(); )
    {
        if (now > it->expire_tick) { it = s_suppress.erase(it); continue; }
        if (it->item_id == item_id && (it->sender_conn == 0 || it->sender_conn == conn)
            && (spawn_seam || !it->spawn_only))
            return true;
        ++it;
    }
    return false;
}

static u32 pop_world_item_exclude(u16 item_id)
{
    u32 now = Device.dwTimeGlobal;
    u32 result = 0;
    for (auto it = s_suppress.begin(); it != s_suppress.end(); )
    {
        if (now > it->expire_tick) { it = s_suppress.erase(it); continue; }
        if (it->item_id == item_id && it->sender_conn != 0)
        {
            result = it->sender_conn;
            it = s_suppress.erase(it);
            break;
        }
        ++it;
    }
    return result;
}

// ── Authoritative-consume arm ───────────────────────────────────────────────
// Upgrades one removal to XRR_ITEM_REMOVE_CONSUME, which an item's owner obeys
// where it refuses DESTROY. A WINDOW, not a per-id mark: quest families remove
// by id from vanilla Lua, so only WHEN is known.
// ⚠ It destroys a player's item with no recourse. Host-only, avatar-parented
// only, self-closing, armed from exactly two sites (the Lua task_callback wrap,
// xrr_consume_party_section). Widening any of those lets the host edit
// inventories that are not its own.
static u32 s_consume_window_until = 0;
static constexpr u32 CONSUME_WINDOW_MS = 2000;

void xrr_arm_quest_consume_window()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;
    s_consume_window_until = Device.dwTimeGlobal + CONSUME_WINDOW_MS;
}

// The cause an avatar-held item's removal should carry. Only the two hooks that
// still know the parent may call it: by broadcast time the engine has already
// rejected the item from its holder, so the SE reads free-standing.
static u8 removal_cause_for(u16 parent_id)
{
    return (Device.dwTimeGlobal <= s_consume_window_until && xrr_is_player_dummy(parent_id))
         ? XRR_ITEM_REMOVE_CONSUME
         : XRR_ITEM_REMOVE_DESTROY;
}

// ── Peer-side identity ──────────────────────────────────────────────────────
// A wire id names the same entity on both machines: every mint adopts the host's
// id (xrr_adopt_host_id). A mint that cannot adopt is visible but identity-less.

// ── Deferred position fixup ────────────────────────────────────────────────
// CGameObject is created asynchronously (queued spawn packet), so position can't
// be overridden right after add_online(). Applied next frame, once it exists.

struct PendingFixup
{
    u16     local_id;
    Fvector pos;        // host position + small offset
    Fvector angle;      // host o_Angle — the same euler net_Spawn orients from
    u32     frame;      // Device.dwFrame when queued
};
static xr_vector<PendingFixup> s_pending_fixups;

static bool is_ground_item_se(CSE_Abstract* se);
static void broadcast_item_spawn(CSE_Abstract* se);
static bool spawn_item_into_parent(const XrrItemSnapshot& snap, u16 item_id, u16 parent_host);
static void drain_pending_creations();
static void reset_creation_diag(const char* reason);
static void reset_state_diag(const char* reason);

// ── Parented ITEM_SPAWN queue ───────────────────────────────────────────────
// An avatar-inventory fact can outrun the avatar mirror it targets by seconds.
// Facts whose parent doesn't resolve yet are parked and retried each tick.
struct PendingParentedSpawn
{
    XrrItemSnapshot snap;
    u16             item_id;
    u16             parent_host;
    u32             deadline;
};
static xr_vector<PendingParentedSpawn> s_pending_parented;
static constexpr u32 PARENTED_SPAWN_TTL_MS = 60000;

// ── Creation-seam queue ─────────────────────────────────────────────────────
// One frame of slack between "the entity exists" and "the fact goes out": both
// seams bake the entity's fields only after alife->spawn_item returns, so a fact
// built inside the seam ships the right id with section-default condition/ammo.
struct PendingCreation { u16 item_id; u16 parent_id; u32 frame; };
static xr_vector<PendingCreation> s_pending_creations;
// How long a queued fact waits for its parent's CObject before the parent counts
// as genuinely offline — the holder-spawns-its-own-gear ordering.
static constexpr u32 XRR_CREATION_PARENT_WAIT_FRAMES = 120;

// ── Deferred reject broadcast (host) ──────────────────────────────────────
// NPC death ejects ALL items (ID_Parent=0xffff), then re-parents non-weapon ones
// back to the corpse within a frame — so broadcast a frame later, if still free.

struct PendingReject
{
    u16 item_id;
    u32 frame;
};
static xr_vector<PendingReject> s_pending_rejects;

// ── Deferred peer reject cleanup ──────────────────────────────────────────
// On the peer, NPC death also rejects items from the local alife. Those are
// duplicates of the host's ITEM_SPAWN — queue them for release next frame.
//
// ⚠ A raw id held across a frame can be freed and re-handed to a different entity
// (class: engine_deferred_id_keyed_queues), making the drain a wrongful destroy.
// The section is carried to detect that, but is only REPORTED, not enforced.
struct PendingPeerDestroy
{
    u16       local_id;
    u16       parent;      // the parent it was rejected from
    u32       frame;       // Device.dwFrame at enqueue
    bool      ours;        // the detach was OUR OWN GE_DESTROY cascade
    xr_string section;     // section at enqueue — the fingerprint half
};
static xr_vector<PendingPeerDestroy> s_pending_peer_destroys;

// Verb exemption. A verb-issued detach produces EXACTLY the signature
// the queue above selects for, so without this the verb undoes itself a frame
// later. One arming covers GE_OWNERSHIP_REJECT and GE_TRADE_SELL alike (both land
// in Process_event_reject) and is consumed on first hit.
struct PeerDestroyExempt { u16 local_id; u32 frame; };
static xr_vector<PeerDestroyExempt> s_peer_destroy_exempt;

// Diag volume caps, per world entry. A fingerprint MISMATCH gets its own budget
// so an ordinary reject flood can never bury it.
static constexpr u32 XRR_PEERDESTROY_MAX_LINES = 64;
static u32 s_pd_enq_logged      = 0;
static u32 s_pd_drain_logged    = 0;
static u32 s_pd_mismatch_logged = 0;
static u32 s_pd_enq_total       = 0;
static u32 s_pd_exempted        = 0;
static u32 s_pd_released        = 0;
static u32 s_pd_mismatch        = 0;
// Cause split: ours = churn xrRazom's own GE_DESTROY cascade created and may
// delete; ext = something else detached it and the queue is doing real work.
static u32 s_pd_enq_ours        = 0;
static u32 s_pd_enq_ext         = 0;
static u32 s_pd_rel_ours        = 0;
static u32 s_pd_rel_ext         = 0;

static void reset_peer_destroy_diag(const char* reason)
{
    if (s_pd_enq_total || s_pd_exempted)
        Msg("[xrRazom][diag] peer-destroy census (%s): enqueued=%u (ours=%u external=%u) "
            "released=%u (ours=%u external=%u) fingerprint_mismatch=%u verb_exempt=%u",
            reason, s_pd_enq_total, s_pd_enq_ours, s_pd_enq_ext,
            s_pd_released, s_pd_rel_ours, s_pd_rel_ext, s_pd_mismatch, s_pd_exempted);
    s_pd_enq_logged = s_pd_drain_logged = s_pd_mismatch_logged = 0;
    s_pd_enq_total  = s_pd_exempted = s_pd_released = s_pd_mismatch = 0;
    s_pd_enq_ours   = s_pd_enq_ext = s_pd_rel_ours = s_pd_rel_ext = 0;
}

void xrr_exempt_peer_destroy(u16 local_id)
{
    s_peer_destroy_exempt.push_back({ local_id, Device.dwFrame });
}

// ── Link-arm census ─────────────────────────────────────────────────────────
// try_link_existing_world_item returns false silently on two of its exits.
static u32 s1_calls        = 0;   // runtime-arm calls (join bulk counted separately)
static u32 s1_no_entity    = 0;   // nothing at that host id -> plain spawn, identity adopts
static u32 s1_sec_mismatch = 0;   // id collision -> refused
static u32 s1_free         = 0;   // present + free-standing -> the ordinary identity link
static u32 s1_parented     = 0;   // present + parented -> the re-parent arm
static u32 s1_verb_ok      = 0;
static u32 s1_no_placement = 0;   // join bulk reached the parented arm
static u32 s1_lines        = 0;
static constexpr u32 XRR_S1_MAX_LINES = 30;

static void reset_stage1_diag(const char* reason)
{
    if (s1_calls)
        Msg("[xrRazom][diag] worlditem-link census (%s): calls=%u no_entity=%u sec_mismatch=%u "
            "free_standing=%u PARENTED=%u (verb_ok=%u no_placement=%u)",
            reason, s1_calls, s1_no_entity, s1_sec_mismatch, s1_free, s1_parented,
            s1_verb_ok, s1_no_placement);
    s1_calls = s1_no_entity = s1_sec_mismatch = s1_free = 0;
    s1_parented = s1_verb_ok = s1_no_placement = s1_lines = 0;
}

// Consume-on-hit; expired entries are dropped in the same pass. On a peer the
// GE_* events are processed inline, so the reject lands inside the verb's own
// call — the second frame of window is slack, not a requirement.
static bool peer_destroy_exempted(u16 local_id)
{
    bool hit = false;
    const u32 now = Device.dwFrame;
    for (auto it = s_peer_destroy_exempt.begin(); it != s_peer_destroy_exempt.end(); )
    {
        if (now > it->frame + 1) { it = s_peer_destroy_exempt.erase(it); continue; }
        if (!hit && it->local_id == local_id)
        {
            hit = true;
            it  = s_peer_destroy_exempt.erase(it);
            continue;
        }
        ++it;
    }
    return hit;
}

void xrr_queue_world_item_fixup(u16 local_id, const Fvector& pos, const Fvector& angle)
{
    // Same +0.15 lift spawn_ground_item applies: the shell is placed at the
    // resting spot, not sunk into it.
    s_pending_fixups.push_back({ local_id, { pos.x, pos.y + 0.15f, pos.z },
                                 angle, Device.dwFrame });
}

// A CObject created while the level is still precaching (dwPrecacheFrame > 0) is
// never registered by the renderer — present and flagged visible, never drawn. So
// join-bulk items create their SE at join and online it a settle window past load.
struct DeferredOnline { u16 local_id; Fvector pos; Fvector angle; bool fixed; };
static xr_vector<DeferredOnline> s_deferred_online;
static u32 s_postload_frames = 0;
static constexpr u32 POSTLOAD_SETTLE_FRAMES = 120;  // ~2s past precache before onlining

// ── Dynamically-planted explosives (host) ─────────────────────────────────
// Level-static explosive props are excluded from the world-item channel (peers
// own them from all.spawn already), but a runtime-planted mine is alife_create'd
// and absent from that. Tagging it here lets is_ground_item_se pass it through,
// so the peer spawns the _blow at the host's id — otherwise EXPLOSIVE_EXPLODE
// cannot resolve it and the blast is invisible.
static xr_set<u16> s_planted_explosives;

void xrr_mark_planted_explosive(u16 id) { s_planted_explosives.insert(id); }

void xrr_world_items_update()
{
    u32 now = Device.dwFrame;

    // Online the deferred join items once past the load screen — see DeferredOnline.
    if (g_pGameLevel && Device.dwPrecacheFrame == 0)
        ++s_postload_frames;
    else
        s_postload_frames = 0;

    if (!s_deferred_online.empty() && s_postload_frames > POSTLOAD_SETTLE_FRAMES)
    {
        CALifeSimulator* alife = ai().get_alife()
                                     ? const_cast<CALifeSimulator*>(ai().get_alife())
                                     : nullptr;
        if (alife)
        {
            // Spread a large join bulk over frames rather than dozens of CObjects at once.
            constexpr u32 ONLINE_PER_FRAME = 8;
            for (u32 done = 0; done < ONLINE_PER_FRAME && !s_deferred_online.empty(); ++done)
            {
                const DeferredOnline d = s_deferred_online.back();
                s_deferred_online.pop_back();

                // const accessor for the lookup (objects() is protected non-const);
                // the non-const alife is only for add_online below.
                CSE_Abstract* se = ai().get_alife()->objects().object(d.local_id, true);
                CSE_ALifeDynamicObject* dyn = smart_cast<CSE_ALifeDynamicObject*>(se);
                if (dyn && !dyn->m_bOnline)
                {
                    alife->add_online(dyn, true);
                    if (!d.fixed)
                        s_pending_fixups.push_back({ d.local_id,
                                                     {d.pos.x, d.pos.y + 0.15f, d.pos.z},
                                                     d.angle, Device.dwFrame });
                }
            }
        }
    }

    // Sibling channels riding this tick: same cadence, same lifecycle
    // constraints, and the seed flush needs a tick that runs after world-create.
    xrr_world_objects_tick();

    xrr::worldseed::tick();

    // Expire verb exemptions the reject hook never consumed — an arming whose
    // Process_event_reject bailed early produces no reject to prune it, and a
    // surviving entry would swallow a genuine reject for the same id later.
    if (!s_peer_destroy_exempt.empty())
    {
        auto stale = std::remove_if(s_peer_destroy_exempt.begin(), s_peer_destroy_exempt.end(),
            [now](const PeerDestroyExempt& e) { return now > e.frame + 1; });
        s_peer_destroy_exempt.erase(stale, s_peer_destroy_exempt.end());
    }

    // ── Peer: deferred position fixups for synced ground items ──
    if (!s_pending_fixups.empty())
    {
        auto w = s_pending_fixups.begin();
        for (auto r = s_pending_fixups.begin(); r != s_pending_fixups.end(); ++r)
        {
            if (now <= r->frame) { if (w != r) *w = std::move(*r); ++w; continue; }

            CObject* obj = Level().Objects.net_Find(r->local_id);
            CPhysicsShellHolder* psh = obj ? smart_cast<CPhysicsShellHolder*>(obj) : nullptr;
            if (psh && psh->PPhysicsShell())
            {
                // setXYZ from o_Angle, the same call net_Spawn makes: one
                // orientation convention, no physics quaternion to mis-convert.
                Fmatrix xf;
                xf.setXYZ(r->angle);
                xf.c = r->pos;
                psh->XFORM().set(xf);
                psh->PPhysicsShell()->SetGlTransformDynamic(xf);
                continue;
            }

            if (now - r->frame <= 60)
            {
                if (w != r) *w = std::move(*r);
                ++w;
            }
        }
        s_pending_fixups.erase(w, s_pending_fixups.end());
    }

    // ── Peer: parented ITEM_SPAWN facts waiting on their avatar mirror ──
    if (!s_pending_parented.empty())
    {
        auto w2 = s_pending_parented.begin();
        for (auto r = s_pending_parented.begin(); r != s_pending_parented.end(); ++r)
        {
            if (spawn_item_into_parent(r->snap, r->item_id, r->parent_host))
                continue;   // consumed
            if (Device.dwTimeGlobal <= r->deadline)
            {
                if (w2 != r) *w2 = std::move(*r);
                ++w2;
                continue;
            }
            Msg("![xrRazom] ItemSpawn(parent): id=%u sec=%s parent=%u never resolved — "
                "fact dropped (mirror never spawned?)",
                r->item_id, r->snap.section.c_str(), r->parent_host);
        }
        s_pending_parented.erase(w2, s_pending_parented.end());
    }

    // ── Host: creation-seam facts (one frame behind the seam) ──
    drain_pending_creations();

    // ── Host: deferred reject broadcast ──
    if (!s_pending_rejects.empty())
    {
        const CALifeSimulator* alife = ai().get_alife();
        auto w = s_pending_rejects.begin();
        for (auto r = s_pending_rejects.begin(); r != s_pending_rejects.end(); ++r)
        {
            if (now <= r->frame) { if (w != r) *w = std::move(*r); ++w; continue; }

            CSE_Abstract* se = alife ? alife->objects().object(r->item_id, true) : nullptr;
            if (se && is_ground_item_se(se))
                broadcast_item_spawn(se);
        }
        s_pending_rejects.erase(w, s_pending_rejects.end());
    }

    // ── Peer: destroy NPC-rejected items that the host is authoritative over ──
    if (!s_pending_peer_destroys.empty())
    {
        CALifeSimulator* alife = ai().get_alife()
                                     ? const_cast<CALifeSimulator*>(ai().get_alife())
                                     : nullptr;
        auto w = s_pending_peer_destroys.begin();
        for (auto r = s_pending_peer_destroys.begin(); r != s_pending_peer_destroys.end(); ++r)
        {
            if (now <= r->frame) { if (w != r) *w = std::move(*r); ++w; continue; }

            if (alife)
            {
                CSE_Abstract* se = ai().get_alife()->objects().object(r->local_id, true);

                // DIAGNOSTIC ONLY, and deliberately wider than the release
                // decision below: the non-alife NPC bolt is a real server entity
                // with no registry row, which a registry-only lookup calls "gone".
                CSE_Abstract* se_any = se ? se : xrr_server_entity(r->local_id);
                const char* now_sec = se_any ? se_any->s_name.c_str() : "";
                const bool  free_standing = se && se->ID_Parent == u16(-1);
                const bool  mismatch = se_any && !r->section.empty()
                                       && xr_strcmp(now_sec, r->section.c_str()) != 0;

                if (mismatch)
                {
                    ++s_pd_mismatch;
                    if (s_pd_mismatch_logged < XRR_PEERDESTROY_MAX_LINES)
                    {
                        ++s_pd_mismatch_logged;
                        Msg("![xrRazom][diag] peer-destroy FINGERPRINT MISMATCH id=%u enq_sec=%s "
                            "now_sec=%s enq_parent=%u now_parent=%u — the id was recycled under the "
                            "queue. Stage 0 only reports: the release below still runs as before.",
                            r->local_id, r->section.c_str(), now_sec,
                            r->parent, se_any->ID_Parent);
                    }
                }

                if (s_pd_drain_logged < XRR_PEERDESTROY_MAX_LINES)
                {
                    ++s_pd_drain_logged;
                    // `se == nullptr` with `se_any` live is the non-alife bolt,
                    // which the release skips — not a re-parent.
                    const char* verdict = free_standing ? "RELEASE"
                                        : se           ? "kept (re-parented)"
                                        : se_any       ? "kept (not in the alife registry)"
                                                       : "kept (entity gone)";
                    Msg("[xrRazom][diag] peer-destroy DRAIN id=%u enq_sec=%s now_sec=%s "
                        "enq_parent=%u now_parent=%u cause=%s -> %s",
                        r->local_id,
                        r->section.empty() ? "<no-cse>" : r->section.c_str(),
                        se_any ? now_sec : "<gone>",
                        r->parent,
                        se_any ? se_any->ID_Parent : u16(-1),
                        r->ours ? "xrr-release" : "external",
                        verdict);
                }

                // Free-standing only, and through xrr_release_entity: a raw release
                // would orphan the live CObject and recycle its id. The parent test
                // guards re-parenting, not id recycling — see PendingPeerDestroy.
                if (free_standing)
                {
                    ++s_pd_released;
                    if (r->ours) ++s_pd_rel_ours; else ++s_pd_rel_ext;
                    xrr_release_entity(r->local_id);
                }
            }
        }
        s_pending_peer_destroys.erase(w, s_pending_peer_destroys.end());
    }
}

void xrr_world_items_clear()
{
    // Drop the bookkeeping; do NOT release what it names. Every path here ends in
    // a disconnect, so net_Stop/Unload destroys these entities anyway — releasing
    // by hand first does that job early, on ids the player may still be holding.
    xrr_diag_clear_released_ids();
    s_suppress.clear();
    s_consume_window_until = 0;
    s_pending_fixups.clear();
    s_pending_rejects.clear();
    s_pending_peer_destroys.clear();
    s_peer_destroy_exempt.clear();
    s_pending_parented.clear();
    s_pending_creations.clear();
    reset_peer_destroy_diag("session end");
    reset_stage1_diag("session end");
    reset_creation_diag("session end");
    reset_state_diag("session end");
    s_deferred_online.clear();
    s_postload_frames = 0;
    s_planted_explosives.clear();
}

void xrr_world_items_drop_stale_peer_destroys()
{
    // See the header. Every id here belongs to a world that no longer exists.
    // Counters are left alone: the census still reports what the unload enqueued.
    const size_t n = s_pending_peer_destroys.size();
    if (!n) return;
    s_pending_peer_destroys.clear();
    Msg("[xrRazom][diag] peer-destroy purge (level objects removed): dropped %u stale "
        "entries from the dead world", (u32)n);
}

void xrr_world_items_reset_maps()
{
    xrr_diag_clear_released_ids();
    s_suppress.clear();
    s_consume_window_until = 0;
    s_pending_fixups.clear();
    s_pending_rejects.clear();
    s_pending_peer_destroys.clear();
    s_peer_destroy_exempt.clear();
    s_pending_parented.clear();
    s_pending_creations.clear();
    reset_peer_destroy_diag("level transition");
    reset_stage1_diag("level transition");
    reset_creation_diag("level transition");
    reset_state_diag("level transition");
    s_deferred_online.clear();
    s_postload_frames = 0;
    s_planted_explosives.clear();
    xrr_intent_clear_all_inflight();   // pending answers died with the level
}

// ── Helpers ─────────────────────────────────────────────────────────────────

static bool is_ground_item_se(CSE_Abstract* se)
{
    if (!se || se->ID_Parent != u16(-1)) return false;
    if (!smart_cast<CSE_ALifeItem*>(se)) return false;
    // Level-static explosive props ride the explosive-auth channel instead, or
    // this one mints same-ID duplicates on a peer that loaded them from all.spawn.
    // Runtime-planted mines are the exception — see s_planted_explosives.
    if (smart_cast<CSE_ALifeItemExplosive*>(se))
        return s_planted_explosives.count(se->ID) != 0;
    return true;
}

// The one non-alife destroy this channel has to voice: a host-thrown bolt
// expiring on its destroy_time. It flies as the fake missile (no registry record)
// while peers hold a real adopted copy nothing else would ever remove.
static bool is_thrown_bolt_expiring(u16 item_id)
{
    CObject* obj = g_pGameLevel ? Level().Objects.net_Find(item_id) : nullptr;
    if (!smart_cast<CMissile*>(obj) || smart_cast<CExplosive*>(obj)) return false;
    CSE_Abstract* se = xrr_server_entity(item_id);
    return se && smart_cast<CSE_ALifeItem*>(se) != nullptr;
}

// The same rule on the ALIFE arm. Every machine runs the thrown grenade's own
// fuse, so stating the host's detonation would land in the RTT gap and release the
// peer's copy early. flCanSave is the engine's thrown-vs-lootable test.
static bool is_thrown_grenade_detonating(CSE_Abstract* se)
{
    CSE_ALifeObject* ao = se ? smart_cast<CSE_ALifeObject*>(se) : nullptr;
    if (!ao || ao->m_flags.test(CSE_ALifeObject::flCanSave)) return false;
    CObject* obj = g_pGameLevel ? Level().Objects.net_Find(se->ID) : nullptr;
    return smart_cast<CMissile*>(obj) && smart_cast<CExplosive*>(obj);
}

// Host actor or player avatar — the destinations whose held items have NO owning
// reconcile channel, so their destroys must ride ITEM_REMOVE.
static bool parent_is_player(u16 parent_id)
{
    if (xrr_is_player_dummy(parent_id)) return true;
    CObject* me = g_pGameLevel ? Level().CurrentEntity() : nullptr;
    return me && me->ID() == parent_id;
}

// Box or corpse — the container classes every peer mirrors as real entities. A
// live NPC is excluded: the snapshot channel owns its inventory. Falls back to the
// CSE so an offline box's mutations ride the same fact channel.
static bool parent_is_container(u16 parent_id)
{
    if (!g_pGameLevel) return false;
    if (CObject* o = Level().Objects.net_Find(parent_id))
    {
        CEntityAlive* ea = smart_cast<CEntityAlive*>(o);
        return smart_cast<CInventoryBox*>(o) != nullptr || (ea && !ea->g_Alive());
    }
    CSE_Abstract* se = xrr_server_entity(parent_id);
    if (!se) return false;
    if (smart_cast<CSE_ALifeInventoryBox*>(se)) return true;
    CSE_ALifeCreatureAbstract* ca = smart_cast<CSE_ALifeCreatureAbstract*>(se);
    return ca && ca->get_health() <= 0.f;
}

// The only offline parent spawn_item_into_parent can resolve. Narrower than
// parent_is_container, which also answers for a corpse.
static bool parent_is_box_cse(u16 parent_id)
{
    if (!g_pGameLevel) return false;
    return smart_cast<CSE_ALifeInventoryBox*>(xrr_server_entity(parent_id)) != nullptr;
}

// Payload capture for ITEM_SPAWN and the join bulk. Prefers the live object
// (richer: remaining_uses, canonical GL magazines); the SE fallback is what the
// online hook needs, firing before the object registers in Level().Objects.
XrrItemSnapshot xrr_item_snapshot_of_se(CSE_Abstract* se, bool with_se_data)
{
    CObject* obj = g_pGameLevel ? Level().Objects.net_Find(se->ID) : nullptr;
    CInventoryItem* itm = (obj && !obj->getDestroy()) ? smart_cast<CInventoryItem*>(obj) : nullptr;
    if (itm)
        return XrrItemSnapshot::from_item(itm, with_se_data);

    XrrItemSnapshot s;
    s.item_id = static_cast<u16>(se->ID);
    s.section = se->s_name.c_str();
    if (CSE_ALifeInventoryItem* ii = se->cast_inventory_item())
    {
        s.condition = ii->m_fCondition;
        s.upgrades.reserve(ii->m_upgrades.size());
        for (const shared_str& upg : ii->m_upgrades)
            s.upgrades.emplace_back(upg.c_str());
    }
    if (CSE_ALifeItemWeapon* wpn = smart_cast<CSE_ALifeItemWeapon*>(se))
    {
        s.ammo_elapsed = wpn->a_elapsed;
        s.ammo_type    = wpn->ammo_type;
        s.addon_state  = static_cast<u8>(wpn->m_addon_flags.get());
        s.gl_grenades  = wpn->a_elapsed_grenades.pack_to_byte();
    }
    else if (CSE_ALifeItemAmmo* am = smart_cast<CSE_ALifeItemAmmo*>(se))
    {
        s.ammo_count = am->a_elapsed;
    }
    if (with_se_data)
        s.se_data_blob = xrr_capture_item_se_blob(static_cast<u16>(se->ID));
    return s;
}

// Is this item pinned on THIS machine? The mod-facing freeze
// (cphysics_shell_scripted::freeze) is Fix() on every element, so isFixed() is
// that exact state — CPHObject::Freeze / isEnabled answer a different question.
static bool item_is_fixed(u16 id)
{
    if (!g_pGameLevel) return false;
    CObject* obj = Level().Objects.net_Find(id);
    CGameObject* go = obj ? smart_cast<CGameObject*>(obj) : nullptr;
    CPhysicsShellHolder* psh = go ? go->cast_physics_shell_holder() : nullptr;
    CPhysicsShell* sh = psh ? psh->PPhysicsShell() : nullptr;
    if (!sh || !sh->get_ElementsNumber()) return false;
    for (u16 i = 0; i < sh->get_ElementsNumber(); ++i)
        if (!sh->get_ElementByStoreOrder(i)->isFixed()) return false;
    return true;
}

// Peer: ids the host declared pinned. A set rather than a fixup entry because this
// must act INSIDE net_Spawn, before the body takes one simulation step.
static xr_set<u16> s_spawn_fixed;

void xrr_note_item_spawns_fixed(u16 id) { s_spawn_fixed.insert(id); }

// Called from inside CGameObject::net_Spawn: a peer never simulates a
// host-authoritative static prop — "simulate, then pin it back" loses that race.
void xrr_apply_item_spawn_fixed(CGameObject* go)
{
    if (s_spawn_fixed.empty() || !go) return;
    auto it = s_spawn_fixed.find(static_cast<u16>(go->ID()));
    if (it == s_spawn_fixed.end()) return;
    s_spawn_fixed.erase(it);

    CPhysicsShellHolder* psh = go->cast_physics_shell_holder();
    CPhysicsShell* sh = psh ? psh->PPhysicsShell() : nullptr;
    if (!sh) return;
    for (u16 i = 0; i < sh->get_ElementsNumber(); ++i)
        sh->get_ElementByStoreOrder(i)->Fix();
}

// parent 0xFFFF = free-standing in the world. `exclude_conn` skips one peer: a
// sender-scoped suppression entry, or an avatar's own gear kept from its owner.
static void broadcast_item_spawn_to(CSE_Abstract* se, u16 parent, u32 exclude_conn)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || !mgr->is_host()) return;

    // A use-animation prop is born into the actor and gone within the second, so
    // announcing one is pure mirror churn. The REMOVE arm stays un-guarded on
    // purpose: a peer already carrying one must still be told to drop it.
    if (se && xrr_section_is_anim_prop(se->s_name.c_str())) return;

    CSE_ALifeDynamicObject* dyn = smart_cast<CSE_ALifeDynamicObject*>(se);
    const Fvector pos = dyn ? dyn->o_Position : Fvector{0, 0, 0};

    XrrWriter w;
    w.w_u16(static_cast<u16>(se->ID));
    xrr_item_snapshot_of_se(se).write(w);
    // 0 is a RELATIVE id ("this machine's actor") and never goes on the wire —
    // the host actor travels as the sentinel, and readers reject a raw 0.
    w.w_u16(parent == 0 ? XRR_PARENT_HOST_ACTOR : parent);
    w.w_f32(pos.x); w.w_f32(pos.y); w.w_f32(pos.z);
    // o_Angle, not the shell's quaternion: net_Spawn orients from this field.
    const Fvector ang = se->o_Angle;
    w.w_f32(ang.x); w.w_f32(ang.y); w.w_f32(ang.z);
    w.w_u8(item_is_fixed(static_cast<u16>(se->ID)) ? 1u : 0u);
    w.w_u32(dyn ? dyn->m_tNodeID : 0);
    w.w_u16(dyn ? dyn->m_tGraphID : 0);

    if (exclude_conn)
        mgr->send_rpc_all_except(static_cast<HSteamNetConnection>(exclude_conn),
                                 XrrMsgType::ITEM_SPAWN, w.buf);
    else
        mgr->send_rpc_all(XrrMsgType::ITEM_SPAWN, w.buf);
}

static void broadcast_item_spawn(CSE_Abstract* se)
{
    broadcast_item_spawn_to(se, u16(-1), pop_world_item_exclude(se->ID));
}

static u32 avatar_owner_conn(u16 parent_id);

static void broadcast_item_move(u16 item_id, u16 new_parent)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || !mgr->is_host()) return;

    u32 exclude = pop_world_item_exclude(item_id);

    // Placement tail: the spot the item is leaving. Consumed only by the world
    // arm (new_parent == 0xFFFF); informational otherwise.
    Fvector pos{0, 0, 0};
    u32 lvid = 0;
    u16 gvid = 0;
    if (const CALifeSimulator* alife = ai().get_alife())
        if (CSE_ALifeDynamicObject* dyn =
                smart_cast<CSE_ALifeDynamicObject*>(alife->objects().object(item_id, true)))
        {
            pos  = dyn->o_Position;
            lvid = dyn->m_tNodeID;
            gvid = dyn->m_tGraphID;
        }

    Fvector mang{0.f, 0.f, 0.f};
    if (const CALifeSimulator* al = ai().get_alife())
        if (CSE_Abstract* mse = al->objects().object(item_id, true))
            mang = mse->o_Angle;
    auto build = [&](u16 dest)
    {
        XrrWriter w;
        w.w_u16(item_id);
        w.w_u16(dest);
        w.w_f32(pos.x); w.w_f32(pos.y); w.w_f32(pos.z);
        w.w_f32(mang.x); w.w_f32(mang.y); w.w_f32(mang.z);
        w.w_u8(item_is_fixed(item_id) ? 1u : 0u);
        w.w_u32(lvid);
        w.w_u16(gvid);
        return w.buf;
    };

    // A move into a peer avatar is per-recipient: with no self-mirror the
    // destination peer cannot resolve its OWN avatar's host id, so it gets
    // XRR_ITEM_DEST_SELF while everyone else gets the real id.
    const u32 owner_conn = avatar_owner_conn(new_parent);
    if (owner_conn)
    {
        const xr_vector<u8> self_buf  = build(XRR_ITEM_DEST_SELF);
        const xr_vector<u8> other_buf = build(new_parent);
        for (const auto& p : mgr->get_player_manager()->peers())
        {
            if (!mgr->get_player_manager()->is_ready(p.netid)) continue;
            if (exclude && static_cast<u32>(p.conn) == exclude) continue;
            XrrRpcDispatcher::send_reliable(p.conn, XrrMsgType::ITEM_MOVE,
                static_cast<u32>(p.conn) == owner_conn ? self_buf : other_buf);
        }
        return;
    }

    // The host actor (id 0 — a RELATIVE id) travels as the sentinel.
    const xr_vector<u8> buf = build(new_parent == 0 ? XRR_PARENT_HOST_ACTOR : new_parent);
    if (exclude)
        mgr->send_rpc_all_except(static_cast<HSteamNetConnection>(exclude),
                                 XrrMsgType::ITEM_MOVE, buf);
    else
        mgr->send_rpc_all(XrrMsgType::ITEM_MOVE, buf);
}

// ── ITEM_STATE ──────────────────────────────────────────────────────────────
// The host→all half of the InvFieldMask pair. An emit site names only the fields
// it touched; the values come from the entity — or, for a forwarded peer
// MUTATE, from the diff as received — never transcribed by the caller.

// The guards both writers share. Returns the entity, or nullptr for nothing to
// send. Strips SLOT / PLACE from the mask in place.
static CSE_Abstract* item_state_target(u16 item_id, u16& field_mask)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || !mgr->is_host()) return nullptr;
    if (!g_pGameLevel) return nullptr;

    // SLOT / PLACE belong to the equip channel — strip them here so no emit
    // site has to remember (the reader strips them too).
    field_mask &= ~u16(INV_F_SLOT | INV_F_PLACE);
    if (!field_mask) return nullptr;

    // A state fact whose CREATION fact is still queued would reach a peer that
    // has no such entity and be refused. The spawn carries these fields anyway.
    for (const auto& c : s_pending_creations)
        if (c.item_id == item_id) return nullptr;

    CSE_Abstract* se = xrr_server_entity(item_id);
    if (!se || !smart_cast<CSE_ALifeItem*>(se)) return nullptr;

    // No peer was told this prop exists (broadcast_item_spawn_to refuses it), so
    // a state fact about it names an entity nobody has.
    if (xrr_section_is_anim_prop(se->s_name.c_str())) return nullptr;
    return se;
}

static void send_item_state(u16 item_id, u16 field_mask, const XrrItemSnapshot& src,
                            u32 exclude_conn)
{
    XrrWriter w;
    w.w_u16(item_id);
    w.w_u16(field_mask);
    xrr_write_inv_fields(w, field_mask, src);

    XrrNetManager* mgr = XrrNetManager::get();   // non-null: item_state_target checked
    if (exclude_conn)
        mgr->send_rpc_all_except(static_cast<HSteamNetConnection>(exclude_conn),
                                 XrrMsgType::ITEM_STATE, w.buf);
    else
        mgr->send_rpc_all(XrrMsgType::ITEM_STATE, w.buf);
}

void xrr_broadcast_item_state(u16 item_id, u16 field_mask, u32 exclude_conn)
{
    CSE_Abstract* se = item_state_target(item_id, field_mask);
    if (!se) return;
    send_item_state(item_id, field_mask,
                    xrr_item_snapshot_of_se(se, (field_mask & INV_F_SE_DATA) != 0),
                    exclude_conn);
}

void xrr_forward_item_state(u16 item_id, u16 field_mask, const XrrItemSnapshot& src,
                            u32 exclude_conn)
{
    if (!item_state_target(item_id, field_mask)) return;
    send_item_state(item_id, field_mask, src, exclude_conn);
}

static void broadcast_item_remove(u16 item_id, u8 reason)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || !mgr->is_host()) return;

    u32 exclude = pop_world_item_exclude(item_id);

    XrrWriter w;
    w.w_u16(item_id);
    w.w_u8(reason);

    if (exclude)
        mgr->send_rpc_all_except(static_cast<HSteamNetConnection>(exclude),
                                 XrrMsgType::ITEM_REMOVE, w.buf);
    else
        mgr->send_rpc_all(XrrMsgType::ITEM_REMOVE, w.buf);
}

// ── Host-side hooks ─────────────────────────────────────────────────────────

void xrr_on_world_item_reject(u16 item_id, u16 parent_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active())
        return;

    // Peer side: local NPC-death drops duplicate the host's ITEM_SPAWN, so queue
    // them for destruction. Non-actor rejects only — the player's own drops stay.
    if (!mgr->is_host())
    {
        if (parent_id != 0 && g_pGameLevel)
        {
            CObject* actor = Level().CurrentEntity();
            if (!actor || actor->ID() != parent_id)
            {
                // A verb-issued detach lands here with exactly this signature,
                // and would undo itself on the next frame's drain.
                if (peer_destroy_exempted(item_id))
                {
                    ++s_pd_exempted;
                    Msg("[xrRazom][possess] peer-destroy EXEMPT id=%u parent=%u — verb-issued move",
                        item_id, parent_id);
                    return;
                }

                // xrr_server_entity, not the registry: the non-alife NPC bolt has
                // no registry row, and would enqueue with an empty fingerprint.
                CSE_Abstract* se = xrr_server_entity(item_id);

                PendingPeerDestroy e;
                e.local_id = item_id;
                e.parent   = parent_id;
                e.frame    = Device.dwFrame;
                // Process_event_reject knows the item and its old parent but NOT
                // who detached it; an in-flight release of the same id is ours.
                e.ours     = xrr_release_in_flight(item_id);
                if (se) e.section = se->s_name.c_str();

                ++s_pd_enq_total;
                if (e.ours) ++s_pd_enq_ours; else ++s_pd_enq_ext;
                if (s_pd_enq_logged < XRR_PEERDESTROY_MAX_LINES)
                {
                    ++s_pd_enq_logged;
                    Msg("[xrRazom][diag] peer-destroy ENQUEUE #%u id=%u sec=%s parent=%u cause=%s",
                        s_pd_enq_total, item_id,
                        e.section.empty() ? "<no-cse>" : e.section.c_str(), parent_id,
                        e.ours ? "xrr-release" : "external");
                }
                s_pending_peer_destroys.push_back(std::move(e));
            }
        }
        return;
    }

    // Death settlement. This is the engine's universal "item left parent"
    // chokepoint, so it also catches vanilla transfer_item looting a dead avatar's
    // corpse. Must run BEFORE the ground-item filter — the item is leaving an
    // inventory, not arriving on the ground.
    xrr_note_avatar_item_reject(item_id, parent_id);

    // Host side: defer by one frame — see PendingReject.
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    CSE_Abstract* se = alife->objects().object(item_id, true);
    if (!is_ground_item_se(se))
        return;

    s_pending_rejects.push_back({ item_id, Device.dwFrame });
}

void xrr_on_world_item_online(u16 item_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || !mgr->is_host()) return;

    if (xrr_is_world_item_suppressed(item_id, 0, /*spawn_seam=*/true))
        return;

    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    CSE_Abstract* se = alife->objects().object(item_id, true);
    if (!is_ground_item_se(se)) return;

    broadcast_item_spawn(se);
}

// ── Creation seams + container arrival ──────────────────────────────────────

// The owner of an avatar parent, as a connection; 0 when not an avatar. A fact
// about a peer's OWN avatar must never reach it — with no self-mirror it would
// park in the retry queue for its full TTL.
static u32 avatar_owner_conn(u16 parent_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->dummies().is_dummy(parent_id)) return 0;

    const u64 netid = mgr->dummies().peer_netid(parent_id);
    if (!netid) return 0;
    for (const auto& p : mgr->get_player_manager()->peers())
        if (p.netid == netid) return static_cast<u32>(p.conn);
    return 0;
}

// Creation census, per world entry. `offline_parent` counts facts with no live
// parent that still do not emit — everything but an offline box.
static u32 s_create_emitted       = 0;
static u32 s_create_restock       = 0;
static u32 s_create_offline_parent= 0;
static u32 s_create_npc_parent    = 0;
static u32 s_create_gone          = 0;
// Every drop path names the fact it dropped: counting without naming cannot say
// WHICH check ate a fact.
static u32 s_create_drop_lines    = 0;
static constexpr u32 XRR_CREATE_MAX_DROP_LINES = 40;

// ITEM_STATE apply census (peer). `refused` = an id that names nothing here, a
// non-item wearing it, or our own actor's copy.
static u32 s_state_applied = 0;
static u32 s_state_refused = 0;
static u32 s_state_parked  = 0;   // merged into a not-yet-materialised spawn
static u32 s_state_lines   = 0;
static constexpr u32 XRR_STATE_MAX_LINES = 40;

static void reset_state_diag(const char* reason)
{
    if (s_state_applied || s_state_refused)
        Msg("[xrRazom][diag] item-state census (%s): applied=%u (parked=%u) refused=%u",
            reason, s_state_applied, s_state_parked, s_state_refused);
    s_state_applied = s_state_refused = s_state_parked = s_state_lines = 0;
}

static void reset_creation_diag(const char* reason)
{
    if (s_create_emitted || s_create_restock || s_create_offline_parent
        || s_create_npc_parent || s_create_gone)
        Msg("[xrRazom][diag] item-creation census (%s): emitted=%u restock_excluded=%u "
            "offline_parent=%u live_npc_parent=%u gone_before_emit=%u",
            reason, s_create_emitted, s_create_restock, s_create_offline_parent,
            s_create_npc_parent, s_create_gone);
    s_create_emitted = s_create_restock = s_create_offline_parent = 0;
    s_create_npc_parent = s_create_gone = s_create_drop_lines = 0;
}

void xrr_on_item_created_in_parent(u16 item_id, u16 parent_id)
{
    if (parent_id == u16(-1)) return;     // free-standing — the online hook owns it

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || !mgr->is_host()) return;
    if (!g_pGameLevel) return;

    s_pending_creations.push_back({ item_id, parent_id, Device.dwFrame });
}

u32 xrr_creations_pending_for_parent(u16 parent_id)
{
    // This frame only: an entry parked waiting for an offline parent can sit in
    // the queue for XRR_CREATION_PARENT_WAIT_FRAMES, and that is old news, not
    // "loot just appeared".
    u32 n = 0;
    for (const auto& c : s_pending_creations)
        if (c.parent_id == parent_id && c.frame == Device.dwFrame) ++n;
    return n;
}

static void log_creation_drop(const PendingCreation& c, CSE_Abstract* se, const char* why)
{
    if (s_create_drop_lines >= XRR_CREATE_MAX_DROP_LINES) return;
    ++s_create_drop_lines;
    Msg("[xrRazom][diag] item-creation DROP id=%u sec=%s parent=%u (now %d) — %s",
        c.item_id, se ? se->s_name.c_str() : "<no-cse>", c.parent_id,
        se ? int(se->ID_Parent) : -1, why);
}

// Drained one frame after the seam fired — see PendingCreation.
static void drain_pending_creations()
{
    if (s_pending_creations.empty()) return;

    const u32 now = Device.dwFrame;

    auto w = s_pending_creations.begin();
    for (auto r = s_pending_creations.begin(); r != s_pending_creations.end(); ++r)
    {
        if (now <= r->frame) { if (w != r) *w = std::move(*r); ++w; continue; }

        // xrr_server_entity, NOT the alife registry: an item created client-side
        // into a container (an unload spill, a detached addon) is a real server
        // entity with no registry row.
        CSE_Abstract* se = xrr_server_entity(r->item_id);
        if (!se || !smart_cast<CSE_ALifeItem*>(se) || se->ID_Parent != r->parent_id)
        {
            ++s_create_gone;   // destroyed, or already re-homed by its own channel
            log_creation_drop(*r, se, !se ? "no server entity"
                                    : !smart_cast<CSE_ALifeItem*>(se) ? "not an item"
                                    : "re-parented before the emit");
            continue;
        }

        // A trader restock is a wholesale replacement (buy_supplies destroys the
        // ruck and respawns it); a stream of creation facts over that reopens
        // ADOPT-OVER-RELEASED. CONTAINER_SNAPSHOT kind=NPC owns restocks.
        if (xrr_host_restock_pending(r->parent_id))
        {
            ++s_create_restock;
            log_creation_drop(*r, se, "trader restock in progress");
            continue;
        }

        // "Not online YET" is not "offline": spawn_supplies creates a holder's gear
        // from inside the holder's own spawn, frames before its CObject exists —
        // and the CSE, which exists from frame one, would call it offline.
        CObject* pobj = Level().Objects.net_Find(r->parent_id);
        if (!pobj && now - r->frame <= XRR_CREATION_PARENT_WAIT_FRAMES)
        {
            if (w != r) *w = std::move(*r);
            ++w;
            continue;
        }

        // Emit only what the peer's spawn arm can resolve, or the fact parks until
        // its TTL: a live player/box/corpse, or failing that a box CSE.
        const bool deliverable = pobj
            ? (parent_is_player(r->parent_id) || parent_is_container(r->parent_id))
            : parent_is_box_cse(r->parent_id);
        if (!deliverable)
        {
            if (pobj)
            {
                ++s_create_npc_parent;
                log_creation_drop(*r, se, "parent is a live NPC (snapshot channel owns it)");
            }
            else
            {
                ++s_create_offline_parent;
                log_creation_drop(*r, se, "parent never came online");
            }
            continue;
        }

        // Already announced by another channel this frame (a container PUT arm
        // that spawned the entity itself, a gift materialization).
        if (xrr_is_world_item_suppressed(r->item_id, 0, /*spawn_seam=*/true))
        {
            ++s_create_gone;
            log_creation_drop(*r, se, "another channel already claimed it");
            continue;
        }

        ++s_create_emitted;
        broadcast_item_spawn_to(se, r->parent_id, avatar_owner_conn(r->parent_id));
    }
    s_pending_creations.erase(w, s_pending_creations.end());
}

void xrr_on_host_alife_item_release(u16 item_id, u16 parent_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || !mgr->is_host()) return;
    if (!g_pGameLevel || parent_id == u16(-1)) return;

    CSE_Abstract* se = xrr_server_entity(item_id);
    if (!se || !smart_cast<CSE_ALifeItem*>(se)) return;

    if (!parent_is_player(parent_id) && !parent_is_container(parent_id)) return;

    // Same cascade guard the destroy hook uses: a holder being torn down takes
    // its children with it on every machine, so per-child REMOVEs race it.
    CObject* pobj = Level().Objects.net_Find(parent_id);
    const bool parent_dying = xrr_release_in_flight(parent_id)
                           || (pobj && pobj->getDestroy());
    if (parent_dying || xrr_is_world_item_suppressed(item_id)) return;

    // A queued creation fact for this id would announce an entity that is about
    // to stop existing — drop both rather than emit a spawn/remove pair.
    for (auto it = s_pending_creations.begin(); it != s_pending_creations.end(); ++it)
        if (it->item_id == item_id) { s_pending_creations.erase(it); return; }

    const u8 cause = removal_cause_for(parent_id);
    // Stating CONSUME means "gone everywhere", so the host's own record of the
    // item must go with it. The peer cannot report this one back to us.
    if (cause == XRR_ITEM_REMOVE_CONSUME)
        xrr_forget_avatar_item_by_avatar(parent_id, item_id);
    broadcast_item_remove(item_id, cause);
}

void xrr_on_container_item_arrived(u16 container_id, u16 item_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || !mgr->is_host()) return;
    if (!g_pGameLevel) return;

    // Creation seams announce creations, ownership seams announce moves. An
    // entity created into this container is already queued as a SPAWN.
    for (const auto& c : s_pending_creations)
        if (c.item_id == item_id) return;

    // Another channel is mid-announcement for this id; its owner tells the peers.
    if (xrr_is_world_item_suppressed(item_id)) return;

    // xrr_server_entity, not the registry — same reason as the creation drain.
    CSE_Abstract* se = xrr_server_entity(item_id);
    if (!se || !smart_cast<CSE_ALifeItem*>(se)) return;

    broadcast_item_move(item_id, container_id);
}

void xrr_on_world_item_taken(u16 item_id, u16 new_parent)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || !mgr->is_host()) return;
    if (!g_pGameLevel) return;

    // Purge phys-sync state unconditionally: a pickup doesn't destroy the object,
    // so a surviving m_settled entry would stop a re-drop near the old resting
    // spot (within SETTLED_DISPLACED) from ever being re-tracked.
    mgr->phys_broadcast().on_object_destroyed(item_id);

    // Never announced → never move. Spawn-only entries (the host-side thrown
    // missile) do not reach here: peers learned of that item from
    // PLAYER_GRENADE_THROW, so a take of it is news they need.
    if (xrr_is_world_item_suppressed(item_id)) return;

    // xrr_server_entity, not the registry: the non-alife NPC bolt is a real,
    // lootable corpse item with a server entity but no registry row.
    CSE_Abstract* se = xrr_server_entity(item_id);
    if (!se || se->ID_Parent != u16(-1)) return;
    if (!smart_cast<CSE_ALifeItem*>(se)) return;

    // A pickup is a parent change, not a removal — the peer re-parents its live
    // entity through the verb and the id survives.
    broadcast_item_move(item_id, new_parent);
}

void xrr_on_world_item_offline(u16 item_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || !mgr->is_host())
    {
        xrr_on_world_object_offline(item_id);  // safe no-op when not host
        return;
    }

    // Level-unload switch-offline flood guard: a volley of removes for the
    // departing level's ids would land on peers after their new-level spawn.
    if (!g_pGameLevel) return;

    mgr->phys_broadcast().on_object_destroyed(item_id);

    const CALifeSimulator* alife = ai().get_alife();
    if (!alife)
    {
        xrr_on_world_object_offline(item_id);
        return;
    }

    CSE_Abstract* se = alife->objects().object(item_id, true);
    if (is_ground_item_se(se))
    {
        if (!xrr_is_world_item_suppressed(item_id))  // never announced → never remove
            broadcast_item_remove(item_id, XRR_ITEM_REMOVE_OFFLINE);
    }
    else
        xrr_on_world_object_offline(item_id);
}

void xrr_on_world_item_destroy(u16 item_id, u16 parent_at_destroy)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || !mgr->is_host())
    {
        xrr_on_world_object_destroy(item_id);
        return;
    }

    // Level-unload teardown guard — see xrr_on_world_item_offline.
    if (!g_pGameLevel) return;

    mgr->phys_broadcast().on_object_destroyed(item_id);

    const CALifeSimulator* alife = ai().get_alife();
    if (!alife)
    {
        xrr_on_world_object_destroy(item_id);
        return;
    }

    // Every arm keys on parent_at_destroy, NOT the entity's ID_Parent: the engine
    // rejected the item from its holder just before this hook, so the SE always
    // reads free-standing and ID_Parent would misroute every held-item destroy.
    CSE_Abstract* se = alife->objects().object(item_id, true);
    if (parent_at_destroy == u16(-1))
    {
        if (is_ground_item_se(se)
            && !is_thrown_grenade_detonating(se)      // it goes off on its own everywhere
            && !xrr_is_world_item_suppressed(item_id))  // never announced → never remove
            broadcast_item_remove(item_id, XRR_ITEM_REMOVE_DESTROY);
        else if (!is_ground_item_se(se))
        {
            // The host's own thrown bolt has no alife record, so the arm above
            // cannot see it — yet its destroy_time is the only thing that ever
            // ends the peers' adopted copy. Deliberately narrow.
            if (is_thrown_bolt_expiring(item_id))
                broadcast_item_remove(item_id, XRR_ITEM_REMOVE_DESTROY);
            xrr_on_world_object_destroy(item_id);
        }
    }
    else if (se && smart_cast<CSE_ALifeItem*>(se)
             && (parent_is_player(parent_at_destroy)
                 || parent_is_container(parent_at_destroy)))
    {
        // An item destroyed inside a player or a box/corpse — peers hold live
        // copies of both and nothing else reports those destroys. Live NPCs stay
        // out: the snapshot channel owns that inventory. Avatar TEARDOWN is
        // excluded too, being one recursive cascade ENTITY_RELEASED already
        // mirrors; the avatar's own in-flight release discriminates it.
        CObject* pobj = Level().Objects.net_Find(parent_at_destroy);
        const bool parent_dying = xrr_release_in_flight(parent_at_destroy)
                               || (pobj && pobj->getDestroy());
        if (!parent_dying && !xrr_is_world_item_suppressed(item_id))
        {
            const u8 cause = removal_cause_for(parent_at_destroy);
            if (cause == XRR_ITEM_REMOVE_CONSUME)
                xrr_forget_avatar_item_by_avatar(parent_at_destroy, item_id);
            broadcast_item_remove(item_id, cause);
        }
    }
}

// ── Join bulk ───────────────────────────────────────────────────────────────

// The ADDITIVE half of the world channel: links or spawns, never releases —
// destructive ground reconciliation is class-split across STATIC_LIVE_SET /
// JOIN_EXPLOSIVES_AUTH / ITEM_REMOVE. With no surplus sweep to run, every chunk is
// a complete statement, hence no FINAL flag and no terminator.
// Wire: one XrrItemSnapshot + placement per entry.
void xrr_send_join_world_items(u32 conn_as_u32, u64 netid)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    HSteamNetConnection conn = static_cast<HSteamNetConnection>(conn_as_u32);
    JoinBulkChunker c(conn, XrrMsgType::JOIN_WORLD_ITEMS);
    u32 diag_lines = 0;

    const auto& objects = alife->objects().objects();
    for (const auto& kv : objects)
    {
        CSE_ALifeDynamicObject* obj = kv.second;
        if (!obj || !obj->m_bOnline) continue;
        // The channel's own membership predicate, not an open-coded class test: a
        // level-static explosive barrel is a genuine CSE_ALifeItem the peer owns.
        if (!is_ground_item_se(obj)) continue;

        // A use-animation prop standing in the world is a leftover from an old
        // save, and items_anm_dummy has no cform — shipping one hands every peer a
        // crash inherited from the host's save.
        if (xrr_section_is_anim_prop(obj->s_name.c_str())) continue;

        c.next_entry();
        const XrrItemSnapshot snap = xrr_item_snapshot_of_se(obj);
        snap.write(c.w);
        c.w.w_f32(obj->o_Position.x);
        c.w.w_f32(obj->o_Position.y);
        c.w.w_f32(obj->o_Position.z);
        c.w.w_f32(obj->o_Angle.x);
        c.w.w_f32(obj->o_Angle.y);
        c.w.w_f32(obj->o_Angle.z);
        c.w.w_u8(item_is_fixed(static_cast<u16>(obj->ID)) ? 1u : 0u);
        c.w.w_u32(obj->m_tNodeID);
        c.w.w_u16(obj->m_tGraphID);

        if ((snap.remaining_uses > 0 || snap.gl_grenades > 0) && diag_lines < 20)
        {
            ++diag_lines;
            Msg("[xrRazom][diag] join-item OUT id=%u sec=%s uses=%u gl=0x%02X "
                "ammo=%u/%u", snap.item_id, snap.section.c_str(),
                snap.remaining_uses, snap.gl_grenades,
                snap.ammo_elapsed, snap.ammo_count);
        }
    }

    const u32 total = c.finish();
    Msg("[xrRazom] JoinWorldItems: %u items in %u chunk(s) -> peer %llu",
        total, c.chunks(), netid);
}

// ── Player-inventory replication ────────────────────────────────────────────
// Vanilla MP's model: every client gets every other player's full inventory, one
// ITEM_SPAWN(parent = the player's id) per held item. Real entities at shared
// ids, which is what lets a gift or a drop re-parent an entity everyone owns.

// One ITEM_SPAWN payload per held item of `player_id`. device_torch is skipped:
// the mirror torch registry seats its own peer-local one.
static u32 build_player_item_facts(u16 player_id, xr_vector<xr_vector<u8>>& out)
{
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return 0;

    CSE_Abstract* pse = alife->objects().object(player_id, true);
    if (!pse) return 0;

    CSE_ALifeDynamicObject* pdyn = smart_cast<CSE_ALifeDynamicObject*>(pse);
    const Fvector pos = pdyn ? pdyn->o_Position : Fvector{0, 0, 0};
    const u32 lvid = pdyn ? pdyn->m_tNodeID  : 0;
    const u16 gvid = pdyn ? pdyn->m_tGraphID : 0;

    u32 n = 0;
    for (u16 child_id : pse->children)
    {
        CSE_Abstract* cse = alife->objects().object(child_id, true);
        if (!cse || !smart_cast<CSE_ALifeItem*>(cse)) continue;
        if (xr_strcmp(cse->s_name.c_str(), "device_torch") == 0) continue;

        XrrWriter w;
        w.w_u16(child_id);
        xrr_item_snapshot_of_se(cse).write(w);
        // player_id 0 = the host actor — a RELATIVE id, sentinel on the wire.
        w.w_u16(player_id == 0 ? XRR_PARENT_HOST_ACTOR : player_id);
        w.w_f32(pos.x); w.w_f32(pos.y); w.w_f32(pos.z);
        w.w_f32(cse->o_Angle.x);
        w.w_f32(cse->o_Angle.y);
        w.w_f32(cse->o_Angle.z);
        w.w_u8(item_is_fixed(child_id) ? 1u : 0u);
        w.w_u32(lvid);
        w.w_u16(gvid);
        out.push_back(std::move(w.buf));
        ++n;
    }
    return n;
}

// Join: every player's held items to the joining peer — the host actor plus every
// avatar EXCEPT the joiner's own, which is just its own inventory reflected back.
void xrr_send_join_player_items(u32 conn_as_u32, u64 joiner_netid)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;
    if (!g_pGameLevel) return;

    xr_vector<u16> players;
    if (CObject* actor = Level().CurrentEntity())
        players.push_back(static_cast<u16>(actor->ID()));
    for (const auto& p : mgr->get_player_manager()->peers())
    {
        if (p.netid == joiner_netid) continue;
        const u32 avatar_h = mgr->dummies().host_id(p.netid);
        if (avatar_h) players.push_back(static_cast<u16>(avatar_h));
    }

    HSteamNetConnection conn = static_cast<HSteamNetConnection>(conn_as_u32);
    u32 total = 0;
    for (u16 pid : players)
    {
        xr_vector<xr_vector<u8>> facts;
        build_player_item_facts(pid, facts);
        for (auto& buf : facts)
            XrrRpcDispatcher::send_reliable(conn, XrrMsgType::ITEM_SPAWN, buf);
        total += static_cast<u32>(facts.size());
    }
    Msg("[xrRazom] JoinPlayerItems: %u items across %u players -> peer %llu",
        total, static_cast<u32>(players.size()), joiner_netid);
}

// No post-join re-broadcast: every gear entity announces itself once through a
// creation seam. The JOIN dump above covers only what predates the peer's join.

// ── Peer-side handlers ──────────────────────────────────────────────────────

// Defined in alife_simulator_script.cpp
extern CSE_Abstract* CALifeSimulator__spawn_item2(
    CALifeSimulator* self, LPCSTR section, const Fvector& position,
    u32 level_vertex_id, GameGraph::_GRAPH_ID game_vertex_id,
    ALife::_OBJECT_ID id_parent);

// Returns the new local item id, or u16(-1) on failure. defer_online postpones
// add_online past the load screen — see s_deferred_online.
static u16 spawn_ground_item(const XrrItemSnapshot& snap,
                              float x, float y, float z, const Fvector& angle,
                              bool fixed, u32 lvid, u16 gvid,
                              bool defer_online = false)
{
    CALifeSimulator* alife = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!alife) return u16(-1);

    const Fvector pos{x, y, z};
    // Adopt the host's ID when free locally; 0xffff falls back to a fresh mint
    // that carries NO identity — present and lootable, but unnameable by the host.
    const u16 adopt = xrr_adopt_host_id(snap.item_id, snap.section.c_str());

    // Keep the shared bake: it maps the ammo fields by CLASS (ammo_count for a box,
    // ammo_elapsed for a magazine), where writing ammo_elapsed into both births a
    // dropped ammo box with a count of 0. gl_grenades and remaining_uses are
    // deliberately unbaked — no CSE home; the deferred apply_to owns them.
    CSE_Abstract* se = xrr_spawn_item_with_snapshot(alife, snap, pos, lvid, gvid,
                                                    u16(-1), adopt);
    if (!se) return u16(-1);

    // Host-authoritative ground mirror — never serialize into the peer's save
    // (same flCanSave policy as mirrors/proxies/stashes): a saved copy resurrects
    // as an untracked ghost. xrr_on_object_net_spawn repairs the live CObject's
    // cached m_server_flags so CGrenade::Useful keeps vanilla behaviour, and
    // xrr_on_actor_item_take restores the SE flag on pickup.
    if (CSE_ALifeObject* ao = smart_cast<CSE_ALifeObject*>(se))
        ao->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);

    // Orient the CSE before it goes online: net_Spawn does setXYZ(o_Angle), so the
    // object is BORN in the host's pose. Correcting a frame later loses the race.
    se->o_Angle = angle;

    // Declared before add_online so the net_Spawn seam can pin the shell the
    // moment it exists — the body never gets a tick to fall in.
    if (fixed) xrr_note_item_spawns_fixed(static_cast<u16>(se->ID));

    CSE_ALifeDynamicObject* dyn = smart_cast<CSE_ALifeDynamicObject*>(se);
    if (dyn && !dyn->m_bOnline)
    {
        if (defer_online)
            // Postpone the CObject creation until the peer is past load.
            s_deferred_online.push_back({ static_cast<u16>(se->ID), Fvector{x, y, z},
                                          angle, fixed });
        else
        {
            alife->add_online(dyn, true);
            // A pinned item needs no fixup — the CSE already has the host's exact
            // pose, and the +0.15 anti-sink lift would only float it.
            if (!fixed)
                s_pending_fixups.push_back({ se->ID, {x, y + 0.15f, z}, angle,
                                             Device.dwFrame });
        }
    }

    return static_cast<u16>(se->ID);
}

static void release_ground_item(u16 local_id)
{
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    CSE_Abstract* se = alife->objects().object(local_id, true);
    if (!se) return;

    // Channel-ownership guard: `local_id` is a raw host id and may name an
    // unrelated local entity. Release only a free-standing item-class SE
    // (explosives included — the auth reconcile releases through here).
    if (se->ID_Parent != u16(-1) || !smart_cast<CSE_ALifeItem*>(se))
    {
        Msg("![xrRazom] WorldItemRemove BLOCKED: local=%u sec=%s parent=%u — not a free-standing item",
            local_id, se->s_name.c_str(), se->ID_Parent);
        return;
    }

    // Peer-side phys-sync cleanup: the host's hook runs from xrServer events and
    // the peer has no equivalent. Idempotent for items.
    if (XrrNetManager* mgr = XrrNetManager::get())
        mgr->phys_broadcast().on_object_destroyed(local_id);

    xrr_release_entity(local_id);
}

// True when host_item_id already names a matching local entity: its mutable state
// is updated in place and the caller must NOT mint a second one. False on no
// entity or a section mismatch — the caller spawns instead. `move_to` (non-null)
// turns a PARENTED local copy from a refusal into a re-parent.
static bool try_link_existing_world_item(const XrrItemSnapshot& snap,
                                          const Fvector* move_to = nullptr,
                                          u32 move_lvid = u32(-1), u16 move_gvid = u16(-1))
{
    const u16   host_item_id = snap.item_id;
    const char* section      = snap.section.c_str();

    // xrr_server_entity, not the alife registry — the non-alife NPC bolt has no
    // registry row, and the verb resolves that way internally.
    ++s1_calls;
    CSE_Abstract* existing = xrr_server_entity(host_item_id);
    if (!existing) { ++s1_no_entity; return false; }

    // ID-collision guard, and it must stay above the parent test: xrr_move_item
    // takes no section, so checking the wire section is this caller's job.
    if (xr_strcmp(existing->s_name.c_str(), section) != 0)
    {
        ++s1_sec_mismatch;
        Msg("![xrRazom] WorldItem link: section mismatch id=%u local=%s wire=%s parent=%u",
            host_item_id, existing->s_name.c_str(), section, u32(existing->ID_Parent));
        return false;
    }

    if (existing->ID_Parent == u16(-1)) ++s1_free; else ++s1_parented;
    if (s1_lines < XRR_S1_MAX_LINES)
    {
        ++s1_lines;
        Msg("[xrRazom][diag] worlditem-link: host=%u sec=%s parent=%u -> %s",
            host_item_id, section, u32(existing->ID_Parent),
            existing->ID_Parent == u16(-1) ? "free-standing (identity link)"
                                           : "PARENTED (stage 1 arm)");
    }

    if (existing->ID_Parent != u16(-1))
    {
        // The host says this item is on the ground and we hold it parented — move
        // it, rather than minting a second entity for an id we own. The verb does
        // the whole job; repeating any part here (a second physics fixup) fights it.
        if (!move_to) { ++s1_no_placement; return false; }  // join bulk — see the caller
        if (!xrr_move_item(host_item_id, 0xFFFFu, move_to, move_lvid, move_gvid,
                           /*host_stated=*/true))
            return false;                                  // the verb logged its own reason
        ++s1_verb_ok;
    }

    if (CSE_ALifeInventoryItem* inv = smart_cast<CSE_ALifeInventoryItem*>(existing))
        inv->m_fCondition = snap.condition;

    if (CSE_ALifeItemWeapon* wpn = smart_cast<CSE_ALifeItemWeapon*>(existing))
    {
        wpn->set_ammo_elapsed(snap.ammo_elapsed);
        wpn->ammo_type = snap.ammo_type;
        wpn->m_addon_flags.assign(snap.addon_state);
    }
    else if (CSE_ALifeItemAmmo* am = smart_cast<CSE_ALifeItemAmmo*>(existing))
    {
        // ammo_count, not ammo_elapsed — a box's stack size lives in the former.
        am->a_elapsed = snap.ammo_count;
    }

    // The client-only fields (remaining_uses, the live GL magazine, the client
    // upgrade install) are the CALLER's job via xrr_defer_item_props — the CSE
    // cannot hold them and this arm's object may already be online.
    return true;
}

// The host actor as a PARENT id on this peer: its avatar mirror. Decoding the
// sentinel back to 0 would resolve to the peer's OWN actor and be refused.
// Returns 0 = not resolvable yet; the caller parks the fact, it does not act.
static u16 host_actor_parent_id()
{
    XrrNetManager* mgr = XrrNetManager::get();
    return mgr ? static_cast<u16>(xrr_proxy_host_avatar_host_id(mgr)) : 0;
}

// Ids are shared, so this resolves presence, not a value. The registry questions
// only set from_registry, which exempts a parent from the class filter below.
static u16 resolve_fact_parent(u16 parent_host)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !g_pGameLevel) return u16(-1);

    // The host actor travels as the sentinel. Decoded HERE, not at the wire read,
    // because this is the arm the retry drain re-runs — a decode at the read would
    // drop the fact for good while the mirror is still missing.
    if (parent_host == XRR_PARENT_HOST_ACTOR)
    {
        parent_host = host_actor_parent_id();
        if (!parent_host) return u16(-1);
    }

    const u16  local         = parent_host;
    const bool from_registry = mgr->dummies().is_dummy(parent_host)            // peer avatar
                            || mgr->mirrors().is_mirror_or_corpse(parent_host) // NPC mirror / corpse
                            || XrrPdaSync::is_stash_anchor(parent_host);       // deployed anchor

    CObject* o = Level().Objects.net_Find(local);
    if (!o || o->getDestroy()) return u16(-1);

    // A parent no registry claims is legitimate (a level-static box, a shared-id
    // static NPC), but one that cannot hold an item at all is a malformed fact.
    if (!from_registry
        && !smart_cast<CInventoryBox*>(o) && !smart_cast<CEntityAlive*>(o))
        return u16(-1);

    // Our own actor is never a fact destination — the peer owns its own inventory.
    // A gift to us arrives as ITEM_MOVE(DEST_SELF); the verb owns that carve-out.
    CObject* me = Level().CurrentEntity();
    if (me && me->ID() == local) return u16(-1);

    return local;
}

// Peer: a fact changed what is inside a container. NOTHING else re-reads an OPEN
// container UI — the panel keeps drawing the list it built at open time.
static void refresh_if_container(u16 local_id)
{
    if (local_id == u16(-1) || !g_pGameLevel) return;
    CObject* o = Level().Objects.net_Find(local_id);
    if (!o) return;
    // Box, corpse — and a LIVE inventory owner too, for the open trade window.
    // The Lua on_container_ui_refresh handles both panes and no-ops when closed.
    CEntityAlive* ea = smart_cast<CEntityAlive*>(o);
    if (smart_cast<CInventoryBox*>(o)
        || (ea && (!ea->g_Alive() || smart_cast<CInventoryOwner*>(o))))
        xrr_schedule_container_refresh(local_id);
}

// Returns true when the fact is CONSUMED (spawned, refreshed, or refused for
// a terminal reason); false = parent not ready, caller should park/keep it.
static bool spawn_item_into_parent(const XrrItemSnapshot& snap, u16 item_id, u16 parent_host)
{
    CALifeSimulator* alife = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!alife) return false;

    const u16 parent_local = resolve_fact_parent(parent_host);

    // resolve_fact_parent requires a LIVE parent, so an offline box arrives with no
    // local id and parking it would leave the peer reading that box empty. The
    // host-actor sentinel is excluded: its mirror is never offline, so a miss there
    // really is "not ready yet".
    CSE_ALifeInventoryBox* offline_box = nullptr;
    if (parent_local == u16(-1) && parent_host != XRR_PARENT_HOST_ACTOR)
    {
        CSE_ALifeInventoryBox* box = smart_cast<CSE_ALifeInventoryBox*>(xrr_server_entity(parent_host));
        if (box && !box->m_bOnline) offline_box = box;
    }
    if (parent_local == u16(-1) && !offline_box) return false;

    // Duplicate guard (a MOVE beat the dump, or this is a resend): same identity →
    // refresh only; a section mismatch is an id collision and is dropped loudly.
    if (CSE_Abstract* held = xrr_server_entity(item_id))
    {
        if (xr_strcmp(held->s_name.c_str(), snap.section.c_str()) == 0)
        {
            xrr_defer_item_props(item_id, snap);
            refresh_if_container(parent_local);
            return true;
        }
        Msg("![xrRazom] ItemSpawn(parent): id=%u wire=%s vs local %s — id collision, dropped",
            item_id, snap.section.c_str(), held->s_name.c_str());
        return true;
    }

    if (offline_box)
    {
        const u16 adopt = xrr_adopt_host_id(item_id, snap.section.c_str());
        CSE_Abstract* se = xrr_spawn_item_with_snapshot(alife, snap, offline_box->o_Position,
                                                        offline_box->m_tNodeID, offline_box->m_tGraphID,
                                                        parent_host, adopt);
        if (!se)
        {
            Msg("![xrRazom] ItemSpawn(parent): OFFLINE box %u spawn FAILED sec=%s",
                parent_host, snap.section.c_str());
            return true;
        }
        if (CSE_ALifeObject* ao = smart_cast<CSE_ALifeObject*>(se))
            ao->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);
        // No xrr_defer_item_props: an offline child has no client object coming,
        // so the entry could only sit until its deadline. The se blob has a CSE
        // home and goes straight on.
        snap.apply_se_data_to_cse(static_cast<u16>(se->ID));
        Msg("[xrRazom] ItemSpawn(parent): id=%u sec=%s -> OFFLINE box %u (CSE apply)",
            item_id, snap.section.c_str(), parent_host);
        return true;
    }

    CObject* po = Level().Objects.net_Find(parent_local);
    CGameObject* pgo = po ? smart_cast<CGameObject*>(po) : nullptr;
    if (!pgo) return false;

    const Fvector pos  = po->Position();
    const u32     lvid = pgo->ai_location().level_vertex_id();
    const u16     gvid = pgo->ai_location().game_vertex_id();

    const u16 adopt = xrr_adopt_host_id(item_id, snap.section.c_str());
    CSE_Abstract* se = xrr_spawn_item_with_snapshot(alife, snap, pos, lvid, gvid,
                                                    parent_local, adopt);
    if (!se)
    {
        Msg("![xrRazom] ItemSpawn(parent): spawn FAILED sec=%s parent=%u",
            snap.section.c_str(), parent_local);
        return true;
    }

    // Mirror-held state is host-authoritative — never into the peer's save.
    if (CSE_ALifeObject* ao = smart_cast<CSE_ALifeObject*>(se))
        ao->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);

    xrr_defer_item_props(se->ID, snap, parent_local);

    // The equip channel may be waiting on exactly this weapon: an avatar mirror
    // may not fall back to a minted stand-in, so re-run its arm now.
    if (XrrNetManager* mgr = XrrNetManager::get())
        if (mgr->dummies().is_dummy_local(parent_local))
            mgr->mirrors().rearm(parent_local);

    refresh_if_container(parent_local);
    return true;
}

void xrr_handle_item_spawn(XrrReader& rd)
{
    const u16 host_item_id = rd.r_u16();
    XrrItemSnapshot snap;
    if (!snap.read(rd)) return;
    u16 parent = rd.r_u16();
    const float x = rd.r_f32(), y = rd.r_f32(), z = rd.r_f32();
    Fvector angle;
    angle.x = rd.r_f32(); angle.y = rd.r_f32(); angle.z = rd.r_f32();
    const bool fixed = rd.r_u8() != 0;
    const u32 lvid = rd.r_u32();
    const u16 gvid = rd.r_u16();
    if (!rd.good() || snap.section.empty()) return;

    // The host actor arrives as the sentinel and is carried UNDECODED into the
    // parented arm — resolve_fact_parent does the decode, so the fact can be
    // parked for retry while the join bulk still owes this peer that mirror.
    if (parent == 0)
    {
        Msg("![xrRazom] ItemSpawn %s(%u): raw 0 parent on the wire — retired encoding, dropped",
            snap.section.c_str(), host_item_id);
        return;
    }

    if (parent != u16(-1))
    {
        if (!spawn_item_into_parent(snap, host_item_id, parent))
            s_pending_parented.push_back({ std::move(snap), host_item_id, parent,
                                           Device.dwTimeGlobal + PARENTED_SPAWN_TTL_MS });
        return;
    }

    // try_link IS the recycled-id staleness guard (entity present at the id +
    // section match); a mismatch falls through to a fresh spawn. Passing the
    // placement also lets it move a parented copy to the ground.
    u16 local_id;
    const Fvector wire_pos{ x, y, z };
    if (try_link_existing_world_item(snap, &wire_pos, lvid, gvid))
        local_id = host_item_id;                                 // identity-link or verb-moved
    else
        local_id = spawn_ground_item(snap, x, y, z, angle, fixed, lvid, gvid);

    if (local_id == u16(-1)) return;

    // Client-only snapshot fields (remaining_uses, GL round) + the se_object
    // blob: no CSE representation, so the bake cannot carry them. Deferred
    // because the spawn arm's object is not online yet.
    xrr_defer_item_props(local_id, snap);
}

void xrr_handle_item_move(XrrReader& rd)
{
    const u16 host_item_id = rd.r_u16();
    u16 new_parent         = rd.r_u16();
    const float x = rd.r_f32(), y = rd.r_f32(), z = rd.r_f32();
    Fvector angle;
    angle.x = rd.r_f32(); angle.y = rd.r_f32(); angle.z = rd.r_f32();
    const bool fixed = rd.r_u8() != 0;
    const u32 lvid = rd.r_u32();
    const u16 gvid = rd.r_u16();
    if (!rd.good() || !g_pGameLevel) return;

    // Any move fact about an id answers (or pre-empts) a pending intent on it.
    xrr_intent_clear_inflight(host_item_id);

    // The host actor arrives as the sentinel. With no retry queue here an
    // unresolvable avatar is a dropped fact — acceptable, since a move presupposes
    // a session past Phase A. XRR_ITEM_DEST_SELF passes through to the verb.
    if (new_parent == XRR_PARENT_HOST_ACTOR)
    {
        new_parent = host_actor_parent_id();
        if (!new_parent)
        {
            Msg("![xrRazom] ItemMove %u: host actor's avatar mirror is not registered "
                "— fact dropped", host_item_id);
            return;
        }
    }
    else if (new_parent == 0)
    {
        Msg("![xrRazom] ItemMove %u: raw 0 dest on the wire — retired encoding, dropped",
            host_item_id);
        return;
    }

    // Nothing at that id → nothing to move. Routine: the host also announces moves
    // of items this peer never held, which the owning channel's adopt-spawn covers.
    CSE_Abstract* cur = xrr_server_entity(host_item_id);
    if (!cur)
        return;

    // No raw `new_parent == cur->ID_Parent` shortcut: the sentinel and DEST_SELF
    // resolve only inside the verb, which runs its own post-resolution test.

    // The container the item is LEAVING: an open panel has to lose it now, not
    // on reopen.
    const u16 old_parent_local = cur->ID_Parent;

    // The verb is the ONLY parent-writing path. It refuses and changes nothing
    // on failure, logging its own reason.
    const Fvector pos{ x, y, z };
    if (new_parent == u16(-1))
    {
        if (xrr_move_item(host_item_id, 0xFFFFu, &pos, lvid, gvid, /*host_stated=*/true))
        {
            // The move places the item; only the fixup poses it. A pinned one is
            // skipped for the same reason as at spawn — the lift would float it.
            if (!fixed)
                xrr_queue_world_item_fixup(host_item_id, pos, angle);
            refresh_if_container(old_parent_local);
        }
        return;
    }
    if (xrr_move_item(host_item_id, new_parent, nullptr,
                      u32(-1), u16(-1), /*host_stated=*/true))
    {
        refresh_if_container(old_parent_local);
        if (CSE_Abstract* moved = xrr_server_entity(host_item_id))
            refresh_if_container(moved->ID_Parent);   // the LOCAL parent the verb resolved
        return;
    }

    // Refused (offline destination, CanTakeItem, dest is our own actor, …). Release
    // a free-standing copy so no ghost ground item survives an item the host has
    // already handed to an owner; a parented copy is left to its owning channel.
    CSE_Abstract* se = xrr_server_entity(host_item_id);
    if (se && se->ID_Parent == u16(-1) && smart_cast<CSE_ALifeItem*>(se))
    {
        Msg("[xrRazom][possess] ItemMove %u -> %u refused by the verb — releasing the "
            "free-standing local copy (pre-split pickup semantics)",
            host_item_id, new_parent);
        release_ground_item(host_item_id);
    }
}

void xrr_handle_item_remove(XrrReader& rd)
{
    const u16 host_item_id = rd.r_u16();
    const u8  reason       = rd.r_u8();
    if (!rd.good() || !g_pGameLevel) return;

    xrr_intent_clear_inflight(host_item_id);   // see xrr_handle_item_move

    if (reason == XRR_ITEM_REMOVE_OFFLINE)
    {
        // Offline is not destruction: the entity AND its id stay, so a later
        // re-online arrives as ITEM_SPAWN and identity-links back onto this copy.
        Msg("[xrRazom] ItemRemove: id=%u went offline on the host — kept (id not freed)",
            host_item_id);
        return;
    }

    CSE_Abstract* se = xrr_server_entity(host_item_id);
    if (!se) return;

    if (se->ID_Parent == u16(-1))
    {
        // release_ground_item re-checks class + free-standing (channel-ownership
        // guard) and does the phys-sync cleanup.
        release_ground_item(host_item_id);
        return;
    }

    // DESTROY of a held copy. Two holder classes qualify, the same two the destroy
    // hook emits for: a player avatar mirror and a box/corpse. Never a live NPC
    // (the snapshot channel owns that inventory), and — for a plain DESTROY —
    // never our own actor, whose inventory is peer-authoritative. CONSUME is the
    // one carve-out, on the same rule as a host-stated gift: the host stating a
    // fact about our inventory is authority, not prediction.
    if ((reason == XRR_ITEM_REMOVE_DESTROY || reason == XRR_ITEM_REMOVE_CONSUME)
        && smart_cast<CSE_ALifeItem*>(se))
    {
        XrrNetManager* mgr = XrrNetManager::get();
        CObject* me = Level().CurrentEntity();
        const u16 holder = se->ID_Parent;
        const bool own_actor = me && holder == me->ID();
        const bool ours_to_release = mgr && me
                                  && (own_actor
                                      ? reason == XRR_ITEM_REMOVE_CONSUME
                                      : (mgr->dummies().is_dummy_local(holder)
                                         || parent_is_container(holder)));
        if (ours_to_release)
        {
            Msg("[xrRazom] ItemRemove: id=%u sec=%s destroyed inside %u%s — releasing "
                "the mirror copy", host_item_id, se->s_name.c_str(), holder,
                own_actor ? " (OUR OWN actor — host-stated CONSUME)" : "");
            mgr->phys_broadcast().on_object_destroyed(host_item_id);
            xrr_release_entity(host_item_id);
            refresh_if_container(holder);   // an open panel must lose it now
            return;
        }
    }

    Msg("[xrRazom] ItemRemove: id=%u sec=%s parent=%u reason=%u — parented copy left to "
        "its owning channel", host_item_id, se->s_name.c_str(), se->ID_Parent, reason);
}

void xrr_handle_item_state(XrrReader& rd)
{
    const u16 host_item_id = rd.r_u16();
    const u16 field_mask   = rd.r_u16();
    if (!rd.good()) return;

    PeerInventoryItem diff{};
    if (!xrr_read_inv_fields(rd, field_mask, diff)) return;

    // Never re-parents — parentage is the verb's alone. The apply owns its own
    // class guard and its refusal of our own actor's items.
    bool applied = xrr_apply_item_state(host_item_id, field_mask, diff);
    bool parked  = false;

    // Not here YET is not not ours: while a parented ITEM_SPAWN waits in the
    // retry queue, every state fact for it would refuse against an entity that
    // does not exist. Merge into the parked fact so it materialises current.
    if (!applied)
    {
        for (auto& p : s_pending_parented)
        {
            if (p.item_id != host_item_id) continue;
            xrr_merge_inv_fields(field_mask, diff, p.snap);
            applied = parked = true;
            ++s_state_parked;
            break;
        }
    }

    if (applied) ++s_state_applied; else ++s_state_refused;

    // An ammo count or an addon bitfield that changed inside an OPEN box/corpse
    // is only visible once the panel re-reads it.
    if (CSE_Abstract* changed = xrr_server_entity(host_item_id))
        refresh_if_container(changed->ID_Parent);

    // A REFUSAL is always named; the cap applies only to the applied stream.
    if (!applied || s_state_lines < XRR_STATE_MAX_LINES)
    {
        ++s_state_lines;
        CSE_Abstract* se = xrr_server_entity(host_item_id);
        Msg("[xrRazom][diag] ItemState id=%u mask=0x%03X sec=%s parent=%u -> %s",
            host_item_id, field_mask,
            se ? se->s_name.c_str() : "<none>",
            se ? se->ID_Parent : u16(-1),
            parked ? "merged into a parked spawn"
                   : applied ? "applied" : "refused");
    }
}

// A join item's add_online is postponed past precache and drained a few per frame,
// while xrr_defer_item_props measures its deadline from the queue call, mid-load.
// The 2 s default would expire on EVERY entry, silently, before its object existed.
static constexpr u32 JOIN_ITEM_PROPS_DEADLINE_MS = 120000;

void xrr_handle_join_world_items(XrrReader& rd)
{
    const u16 count = rd.r_u16();
    u16 linked = 0, spawned = 0, failed = 0, diag_lines = 0;

    for (u16 i = 0; i < count; ++i)
    {
        XrrItemSnapshot snap;
        // A short read costs alignment for every entry behind it, so abandon this
        // chunk; the rest of the bulk is self-contained and applies anyway.
        if (!snap.read(rd)) break;
        const float x = rd.r_f32(), y = rd.r_f32(), z = rd.r_f32();
        Fvector angle;
        angle.x = rd.r_f32(); angle.y = rd.r_f32(); angle.z = rd.r_f32();
        const bool fixed = rd.r_u8() != 0;
        const u32   lvid = rd.r_u32();
        const u16   gvid = rd.r_u16();
        if (!rd.good() || snap.section.empty()) break;

        u16 local_id;
        // No verb on the join bulk (no `move_to`): add_online is deferred past
        // precache, so the source CObject usually doesn't exist and the verb would
        // refuse. This bulk stays additive — parentage disagreements at join belong
        // to the corpse/container reconcile.
        if (try_link_existing_world_item(snap))
        {
            local_id = snap.item_id;
            ++linked;
        }
        else
        {
            local_id = spawn_ground_item(snap, x, y, z, angle, fixed, lvid, gvid, /*defer_online=*/true);
            if (local_id != u16(-1)) ++spawned;
        }

        if (local_id == u16(-1)) { ++failed; continue; }

        // The post-online half: remaining_uses, the live GL magazine, the client
        // upgrade install + InitAddons, and the se_object blob onto the CSE
        // (which exists already — only its onlining is deferred).
        xrr_defer_item_props(local_id, snap, u16(-1), JOIN_ITEM_PROPS_DEADLINE_MS);

        if ((snap.remaining_uses > 0 || snap.gl_grenades > 0) && diag_lines < 8)
        {
            ++diag_lines;
            Msg("[xrRazom][diag] join-item IN host=%u local=%u sec=%s uses=%u gl=0x%02X "
                "ammo=%u/%u -> %s", snap.item_id, local_id, snap.section.c_str(),
                snap.remaining_uses, snap.gl_grenades, snap.ammo_elapsed, snap.ammo_count,
                local_id == snap.item_id ? "identity" : "re-minted");
        }
    }

    Msg("[xrRazom] JoinWorldItems: received %u items (linked=%u spawned=%u failed=%u)",
        count, linked, spawned, failed);
}

// ── Explosive-prop authoritative reconciliation ───────────────────────────
// Sent at every join + level transition: the host snapshots every independent
// CSE_ALifeItemExplosive, the peer releases any local one not in it. Explosives
// specifically because they are the only CSE_ALifeItem subclass vanilla places
// loose in all.spawn — the only class where both sides load identical copies that
// can drift when the host removes one out-of-band.

void xrr_send_join_explosives_auth(HSteamNetConnection conn, u64 netid)
{
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    XrrWriter ids_buf;
    u16 count = 0;

    const auto& objects = alife->objects().objects();
    for (const auto& kv : objects)
    {
        CSE_Abstract* se = kv.second;
        if (!se || se->ID_Parent != u16(-1)) continue;
        if (!smart_cast<CSE_ALifeItemExplosive*>(se)) continue;
        // Runtime-planted mines are world-item-managed, not all.spawn props —
        // their own channel owns their lifecycle.
        if (s_planted_explosives.count(se->ID)) continue;
        ids_buf.w_u16(static_cast<u16>(se->ID));
        ++count;
    }

    XrrWriter w;
    w.w_u16(count);
    if (count > 0)
        w.buf.insert(w.buf.end(), ids_buf.buf.begin(), ids_buf.buf.end());

    XrrRpcDispatcher::send_reliable(conn, XrrMsgType::JOIN_EXPLOSIVES_AUTH, w.buf);
    Msg("[xrRazom] JoinExplosivesAuth: %u IDs -> peer %llu", count, netid);
}

void xrr_handle_join_explosives_auth(XrrReader& rd)
{
    const u16 count = rd.r_u16();

    xr_set<u16> host_set;
    for (u16 i = 0; i < count; ++i)
        host_set.insert(rd.r_u16());

    if (!g_pGameLevel) return;

    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    // Collect IDs to release in a separate pass — release_ground_item dispatches
    // GE_DESTROY / alife->release(), either of which mutates the alife object
    // table we're iterating.
    xr_vector<u16> to_release;
    const auto& objects = alife->objects().objects();
    for (const auto& kv : objects)
    {
        CSE_Abstract* se = kv.second;
        if (!se || se->ID_Parent != u16(-1)) continue;
        if (!smart_cast<CSE_ALifeItemExplosive*>(se)) continue;
        const u16 id = static_cast<u16>(se->ID);
        // Ids are shared, so a mirror the host still has is already in host_set;
        // no separate mirror-skip is needed.
        if (host_set.count(id)) continue;
        to_release.push_back(id);
    }

    for (u16 id : to_release)
        release_ground_item(id);

    Msg("[xrRazom] JoinExplosivesAuth: host set=%u local released=%u",
        static_cast<u32>(host_set.size()), static_cast<u32>(to_release.size()));
}

