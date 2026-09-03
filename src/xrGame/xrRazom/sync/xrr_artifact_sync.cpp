#include "stdafx.h"
#include "pch_script.h"
#include "xrr_artifact_sync.h"
#include "xrr_world_items.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "Level.h"
#include "../../xrEngine/xr_object_list.h"
#include "Artefact.h"
#include "PhysicsShellHolder.h"
#include "../../xrphysics/PhysicsShell.h"
#include "../../xrSound/Sound.h"
#include <unordered_set>
#include <unordered_map>

// ── Position correction constants ────────────────────────────────────────────

static constexpr u32   POS_TICK_MS        = 200;   // 5 Hz
static constexpr float CORRECT_THRESHOLD  = 0.1f;  // ignore sub-decimetre jitter
static constexpr float SNAP_THRESHOLD     = 0.5f;  // teleport if drift exceeds half a metre
static constexpr float IMPULSE_STRENGTH   = 20.f;  // correction impulse scalar (0.1–0.5 m window)

static u32 s_pos_accum = 0;

// Live artifact ID registry — populated from CArtefact::net_Spawn, pruned from
// net_Destroy. Picked-up artifacts stay in the set; the emit-time
// H_Parent()/CanBeInvisible() filter in xrr_artifact_pos_host_tick handles
// transient ineligibility, and stale IDs are lazy-GC'd when net_Find is null.
static std::unordered_set<u16> s_known_artifacts;

// Per-artifact last-sent state for the position delta gate (plan 81 W8).
static constexpr float ART_SENT_DELTA_SQ = 0.05f * 0.05f;  // 5 cm — below the peer's CORRECT_THRESHOLD
static constexpr u32   ART_KEEPALIVE_MS  = 2000;           // refresh vs lost unreliable packets + late arrivals
struct ArtSentState { Fvector pos; u16 vertex; u32 last_ms; };
static std::unordered_map<u16, ArtSentState> s_art_sent;

void xrr_artifact_register(u16 local_id)
{
    s_known_artifacts.insert(local_id);
}

void xrr_artifact_unregister(u16 local_id)
{
    s_known_artifacts.erase(local_id);
    s_art_sent.erase(local_id);
}

// ── Reveal echo suppression ─────────────────────────────────────────────────

struct RevealEntry { u16 id; u32 expire; };
static xr_vector<RevealEntry> s_remote_reveals;

bool xrr_is_remote_reveal(u16 local_id)
{
    const u32 now = Device.dwTimeGlobal;
    for (auto it = s_remote_reveals.begin(); it != s_remote_reveals.end(); )
    {
        if (now > it->expire) { it = s_remote_reveals.erase(it); continue; }
        if (it->id == local_id) return true;
        ++it;
    }
    return false;
}

static void mark_remote_reveal(u16 local_id)
{
    for (auto& e : s_remote_reveals)
    {
        if (e.id == local_id) { e.expire = Device.dwTimeGlobal + 6000; return; }
    }
    s_remote_reveals.push_back({ local_id, Device.dwTimeGlobal + 6000 });
}

// ── Beep rate limiter ────────────────────────────────────────────────────────

static u32 s_last_beep_send = 0;
static constexpr u32 BEEP_MIN_INTERVAL_MS = 100;

// ── Beep sound ───────────────────────────────────────────────────────────────

static ref_sound s_beep_snd;
static bool      s_beep_loaded = false;

static void ensure_beep_sound()
{
    if (s_beep_loaded) return;
    // detectors\art_beep1 = the af_sound_* beep Anomaly's own detectors play
    // (items_devices.ltx). The old "detectors\da-2_beep" is a CoP-only asset
    // that does not exist in Anomaly's DBs ("Can't find sound" → silent T13).
    s_beep_snd.create("detectors\\art_beep1", st_Effect, sg_SourceType);
    if (!s_beep_snd._handle())
        Msg("![xrRazom] DETECTOR_BEEP: sound 'detectors\\art_beep1' failed to load — remote beeps will be silent");
    s_beep_loaded = true;
}

// ══════════════════════════════════════════════════════════════════════════════
// Phase C: host-side position broadcast
// ══════════════════════════════════════════════════════════════════════════════

void xrr_artifact_pos_host_tick(u32 dt_ms, XrrNetManager* mgr)
{
    s_pos_accum += dt_ms;
    if (s_pos_accum < POS_TICK_MS) return;
    s_pos_accum -= POS_TICK_MS;

    if (!mgr || !mgr->is_host() || !g_pGameLevel) return;
    if (s_known_artifacts.empty()) return;

    const u32 now = Device.dwTimeGlobal;

    XrrWriter w;
    w.w_u8(0);          // count — patched below (single writer, plan 81 W8)
    u8 count = 0;

    // Walk the registry instead of Level().Objects.  Stale IDs (artifact
    // destroyed mid-tick, or registered but never spawned a CObject) are
    // dropped lazily via the to_erase pass below — net_Destroy's unregister
    // handles the common path.
    xr_vector<u16> to_erase;
    for (u16 id : s_known_artifacts)
    {
        CObject* obj = Level().Objects.net_Find(id);
        if (!obj) { to_erase.push_back(id); continue; }

        CArtefact* af = smart_cast<CArtefact*>(obj);
        if (!af) { to_erase.push_back(id); continue; }

        if (af->H_Parent()) continue;          // picked up — still tracked
        if (!af->CanBeInvisible()) continue;

        const Fvector& p = af->Position();
        const u16 vertex = af->GetPatrolVertexId();

        // Delta gate (plan 81 W8): anomaly-idle artifacts sit still — re-send
        // only on real motion, plus a keepalive so a lost unreliable packet
        // (or a peer that joined between moves) can't strand a stale position.
        // The vertex is compared as well as the position: the peer runs its own
        // FollowByPath, so a re-bind is a course change it must hear about even
        // when the artefact has barely moved yet.
        ArtSentState& sent = s_art_sent[id];
        if (sent.last_ms != 0
            && sent.pos.distance_to_sqr(p) < ART_SENT_DELTA_SQ
            && sent.vertex == vertex
            && now - sent.last_ms < ART_KEEPALIVE_MS)
            continue;
        sent.pos     = p;
        sent.vertex  = vertex;
        sent.last_ms = now;

        w.w_u16(id);
        w.w_f32(p.x);
        w.w_f32(p.y);
        w.w_f32(p.z);
        w.w_u16(vertex);

        ++count;
        if (count == 255) break;
    }

    for (u16 id : to_erase)
    {
        s_known_artifacts.erase(id);
        s_art_sent.erase(id);
    }

    if (count == 0) return;

    w.buf[0] = count;
    mgr->send_rpc_all_unreliable(XrrMsgType::ARTIFACT_POS, w.buf);
}

// ── ID resolution: identity, class-checked ──────────────────────────────────
// Wave 4: the wire id names the same artefact here. The class check is what
// keeps a stray id from moving something that is not an artefact.

static u16 resolve_artifact_id(u32 host_id)
{
    if (host_id > 0xFFFF) return u16(-1);
    CObject* obj = Level().Objects.net_Find(static_cast<u16>(host_id));
    if (obj && smart_cast<CArtefact*>(obj))
        return static_cast<u16>(host_id);
    return u16(-1);
}

// ── Peer-side: receive position corrections ──────────────────────────────────

void xrr_handle_artifact_pos(XrrReader& rd)
{
    if (!g_pGameLevel) return;

    const u8 count = rd.r_u8();

    for (u8 i = 0; i < count; ++i)
    {
        const u16 host_id       = rd.r_u16();
        const float tx          = rd.r_f32();
        const float ty          = rd.r_f32();
        const float tz          = rd.r_f32();
        const u16 host_vertex   = rd.r_u16();

        const u16 local_id = resolve_artifact_id(static_cast<u32>(host_id));
        if (local_id == u16(-1)) continue;

        CObject* obj = Level().Objects.net_Find(local_id);
        if (!obj) continue;

        CArtefact* af = smart_cast<CArtefact*>(obj);
        if (!af) continue;
        if (af->H_Parent()) continue;

        // A parentless artefact can still be shell-less while a container move
        // or release is in flight (the arena gear swap mass-produces these) —
        // and ForceTransform derefs the shell with only a debug VERIFY. Skip
        // the whole correction until the shell exists; the next tick catches up.
        CPhysicsShellHolder* psh = af->cast_physics_shell_holder();
        CPhysicsShell* shell = psh ? psh->PPhysicsShell() : nullptr;
        if (!shell || !shell->isActive()) continue;

        // ── Waypoint sync: redirect to the same patrol vertex as host ─────────
        const bool vertex_changed =
            host_vertex != u16(-1) && af->GetPatrolVertexId() != host_vertex;
        if (vertex_changed)
            af->SyncPatrolVertex(host_vertex);

        // ── Position correction ───────────────────────────────────────────────
        const Fvector& cur = af->Position();
        const float dx = tx - cur.x;
        const float dy = ty - cur.y;
        const float dz = tz - cur.z;
        const float dist_sq = dx * dx + dy * dy + dz * dz;

        if (dist_sq < CORRECT_THRESHOLD * CORRECT_THRESHOLD && !vertex_changed)
            continue;

        if (vertex_changed || dist_sq > SNAP_THRESHOLD * SNAP_THRESHOLD)
        {
            Fmatrix m;
            m.identity();
            m.translate_over(Fvector().set(tx, ty, tz));
            af->ForceTransform(m);
            continue;
        }

        const float inv_dist = 1.f / _sqrt(dist_sq);
        Fvector dir;
        dir.set(dx * inv_dist, dy * inv_dist, dz * inv_dist);
        dir.mul(IMPULSE_STRENGTH);
        shell->applyGravityAccel(dir);
    }
}

// ══════════════════════════════════════════════════════════════════════════════
// Phase D: artifact reveal sync
// ══════════════════════════════════════════════════════════════════════════════

void xrr_on_artifact_revealed(u16 local_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    if (xrr_is_remote_reveal(local_id)) return;

    // Wave 4: identity on both sides. This widens the peer's reveal slightly —
    // it used to bail on any artefact with no map row, which was every
    // identity-linked all.spawn one, so a peer's reveal of those never left the
    // machine. The host resolves the id or drops it; there is nothing to guess.
    XrrWriter w;
    w.w_u32(local_id);

    mgr->send_up_or_fanout(XrrMsgType::ARTIFACT_REVEAL, w.buf);
}

void xrr_handle_artifact_reveal(XrrReader& rd)
{
    if (!g_pGameLevel) return;

    const u32 host_id = rd.r_u32();

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    u16 local_id;
    if (mgr->is_host())
        local_id = static_cast<u16>(host_id);
    else
    {
        local_id = resolve_artifact_id(host_id);
        if (local_id == u16(-1)) return;
    }

    mark_remote_reveal(local_id);

    CObject* obj = Level().Objects.net_Find(local_id);
    if (!obj) return;

    CArtefact* af = smart_cast<CArtefact*>(obj);
    if (!af) return;

    af->SwitchVisibility(true);
}

// ── Periodic reveal keepalive (called from UpdateOnFrame while visible) ──────

static u32 s_last_reveal_ping = 0;
static constexpr u32 REVEAL_PING_MS = 500;

void xrr_reveal_keepalive(u16 local_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    const u32 now = Device.dwTimeGlobal;
    if (now - s_last_reveal_ping < REVEAL_PING_MS) return;
    s_last_reveal_ping = now;

    XrrWriter w;
    w.w_u32(local_id);   // Wave 4: identity on both sides

    if (mgr->is_host())
        mgr->send_rpc_all_unreliable(XrrMsgType::ARTIFACT_REVEAL, w.buf);
    else
        mgr->send_to_host_unreliable(XrrMsgType::ARTIFACT_REVEAL, w.buf);
}

// ══════════════════════════════════════════════════════════════════════════════
// Phase E: detector beep sync
// ══════════════════════════════════════════════════════════════════════════════

void xrr_on_detector_beep()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    const u32 now = Device.dwTimeGlobal;
    if (now - s_last_beep_send < BEEP_MIN_INTERVAL_MS) return;
    s_last_beep_send = now;

    // Sender netid in the payload: the receiver must resolve THIS player's
    // proxy — "first online dummy" plays the beep at the wrong proxy with
    // 2+ peers. Same identity convention as the PLAYER_* family.
    XrrWriter w;
    w.w_u64(mgr->get_my_snetid());

    if (mgr->is_host())
        mgr->send_rpc_all_unreliable(XrrMsgType::DETECTOR_BEEP, w.buf);
    else
        mgr->send_to_host_unreliable(XrrMsgType::DETECTOR_BEEP, w.buf);
}

void xrr_handle_detector_beep(XrrReader& rd)
{
    if (!g_pGameLevel) return;

    const u64 sender_netid = rd.r_u64();
    if (!rd.good()) return;

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    // Host fan-out: relay to the other peers so they hear each other's
    // detectors. Payload already carries the sender netid — same shape on
    // every hop, no re-stamp needed.
    if (mgr->is_host())
    {
        XrrWriter relay;
        relay.w_u64(sender_netid);
        for (const auto& p : mgr->get_player_manager()->peers())
        {
            if (p.netid == sender_netid) continue;
            XrrRpcDispatcher::send_unreliable(p.conn, XrrMsgType::DETECTOR_BEEP, relay.buf);
        }
    }

    // Resolve the sender's own proxy (host-side proxy id on the host, local
    // dummy mirror id on a peer).
    const u16 cid = mgr->dummies().client_id(sender_netid);
    if (cid == u16(-1))
    {
        Msg("![xrRazom] DETECTOR_BEEP: no dummy mapping for netid=%llu", sender_netid);
        return;
    }
    CObject* dummy = Level().Objects.net_Find(cid);
    if (!dummy)
    {
        Msg("![xrRazom] DETECTOR_BEEP: dummy %u offline (netid=%llu)", cid, sender_netid);
        return;
    }
    const Fvector proxy_pos = dummy->Position();

    CObject* actor = Level().CurrentEntity();
    if (!actor) return;

    const float dist_sq = actor->Position().distance_to_sqr(proxy_pos);
    if (dist_sq > 30.f * 30.f) return;

    ensure_beep_sound();
    if (s_beep_snd._handle())
        s_beep_snd.play_at_pos(nullptr, proxy_pos, 0);
}

// ══════════════════════════════════════════════════════════════════════════════
// Lifecycle
// ══════════════════════════════════════════════════════════════════════════════

void xrr_artifact_sync_clear()
{
    s_pos_accum = 0;
    s_remote_reveals.clear();
    s_known_artifacts.clear();
    s_art_sent.clear();
    s_last_beep_send = 0;
    s_last_reveal_ping = 0;

    if (s_beep_loaded)
    {
        s_beep_snd.destroy();
        s_beep_loaded = false;
    }
}
