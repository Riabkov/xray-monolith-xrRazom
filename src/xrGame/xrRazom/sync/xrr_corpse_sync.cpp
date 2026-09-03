#include "stdafx.h"
#include "pch_script.h"
#include "xrr_corpse_sync.h"
#include "../core/xrr_perf_stats.h"       // scan counters + MISSED soak (plan 3)
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"              // XrrWriter / XrrReader
#include "../core/xrr_engine_bridge.h"   // xrr_is_mirror_corpse (drag relay gate)
#include "../ai/xrr_ai_broadcast.h"      // XRR_BULK_CHUNK_BYTES
#include "Level.h"
#include "../../xrEngine/xr_object_list.h"
#include "GameObject.h"
#include "entity_alive.h"
#include "PhysicsShellHolder.h"
#include "CharacterPhysicsSupport.h"     // proxy movement() for PHCapture drag
#include "PHMovementControl.h"           // PHCaptureObject / PHReleaseObject
#include "../../xrphysics/PhysicsShell.h"
#include "../../xrServerEntities/PHSynchronize.h"

// ── Wire constants ──────────────────────────────────────────────────────────

static constexpr u8    CORPSE_FLAG_SETTLED = 0x01;  // final frame — peer snaps, stays frozen

static constexpr u32   EMIT_PERIOD_MS  = 33;        // ~30 Hz awake stream cap
// Corpse discovery is amortized: a slice of Level().Objects per host tick,
// cursor-wrapped (see scan_for_corpses) — a full pass completes in <48 ticks
// (~0.8 s, within the old 1 Hz latency), replacing the 1 Hz full-o_count() walk
// that spiked over ~thousands of objects in a single frame.
static constexpr float POS_DELTA_SQ    = 0.03f * 0.03f;   // 3 cm root-delta gate
static constexpr float QUAT_DOT_THR    = 0.9998f;         // ~2 degrees
static constexpr float CULL_RANGE_SQ   = 100.f * 100.f;   // drop far corpses (scan re-adds)
static constexpr float SCAN_RANGE_SQ   = 60.f  * 60.f;

static constexpr u16   MAX_ELEMS       = 64;        // sanity cap on skeleton size

// ── Helpers ─────────────────────────────────────────────────────────────────

static bool gather_players(XrrNetManager* mgr, xr_vector<Fvector>& out)
{
    CObject* actor = Level().CurrentEntity();
    if (!actor) return false;
    out.clear();
    out.push_back(actor->Position());
    for (u32 hid : mgr->dummies().host_ids())
        if (CObject* d = Level().Objects.net_Find(static_cast<u16>(hid)))
            out.push_back(d->Position());
    return true;
}

// Per-tick scaffolds for on_host_tick, file-scope so their capacity survives
// across the 30 Hz ticks instead of reallocating each one. Rebuilt from scratch
// every tick; reset() releases them.
static xr_vector<Fvector>     s_tick_players;
static xr_vector<u16>         s_tick_to_erase;
static xr_vector<SPHNetState> s_tick_states;
static XrrWriter              s_tick_writer;

static float nearest_player_sq(const Fvector& p, const xr_vector<Fvector>& players)
{
    float best = FLT_MAX;
    for (const Fvector& pp : players)
    {
        const float d = pp.distance_to_sqr(p);
        if (d < best) best = d;
    }
    return best;
}

// A dead NPC whose ragdoll shell is live.  Player-dummy proxies are excluded —
// their death is driven by PLAYER_DIED, not this channel.
static CEntityAlive* corpse_at(XrrNetManager* mgr, u16 host_id, CPhysicsShell** out_shell,
                               CPhysicsShellHolder** out_psh)
{
    if (mgr->dummies().is_dummy_local(host_id)) return nullptr;
    CObject* obj = Level().Objects.net_Find(host_id);
    CEntityAlive* ea = smart_cast<CEntityAlive*>(obj);
    if (!ea || ea->g_Alive()) return nullptr;
    CPhysicsShellHolder* psh = ea->cast_physics_shell_holder();
    CPhysicsShell* shell = psh ? psh->PPhysicsShell() : nullptr;
    if (!shell || !shell->isActive()) return nullptr;
    if (psh->PHGetSyncItemsNumber() == 0) return nullptr;
    if (out_shell) *out_shell = shell;
    if (out_psh)   *out_psh   = psh;
    return ea;
}

// ── XrrCorpseBroadcast ──────────────────────────────────────────────────────

void XrrCorpseBroadcast::register_corpse(u16 host_id)
{
    if (m_corpses.count(host_id)) return;
    m_corpses[host_id] = CorpseEntry{};
}

void XrrCorpseBroadcast::on_object_removed(u16 host_id)
{
    m_corpses.erase(host_id);
    m_culled.erase(host_id);   // id may recycle — don't let it mask a MISSED
}

void XrrCorpseBroadcast::reset()
{
    m_corpses.clear();
    m_culled.clear();
    m_emit_accum = 0;
    m_scan_cursor = 0;
    m_peer_drag_id = 0;
    m_first_tick_ms = 0;
    s_tick_players.clear();
    s_tick_to_erase.clear();
    s_tick_states.clear();
    s_tick_writer.buf.clear();
}

void XrrCorpseBroadcast::scan_for_corpses(XrrNetManager* mgr)
{
    if (!g_pGameLevel) return;
    xr_vector<Fvector> players;
    if (!gather_players(mgr, players)) return;

    CObjectList& list = Level().Objects;
    const u32 n = list.o_count();
    if (n == 0) return;

    // Amortized: a chunk of the object list per 30 Hz emit tick, cursor-wrapped —
    // full pass in <24 ticks (~0.8 s), no 1 Hz full-list spike. An object shifted
    // by list churn mid-pass is caught the next pass (discovery SLA "within ~1 s").
    u32 chunk = n / 24 + 1;
    if (chunk < 64) chunk = 64;
    if (chunk > n)  chunk = n;
    xrr_stats().corpse_scan_visited += chunk;

    for (u32 c = 0; c < chunk; ++c)
    {
        if (m_scan_cursor >= n) m_scan_cursor = 0;
        CObject* obj = list.o_get_by_iterator(m_scan_cursor++);
        if (!obj) continue;
        const u16 id = static_cast<u16>(obj->ID());
        if (m_corpses.count(id)) continue;
        if (nearest_player_sq(obj->Position(), players) > SCAN_RANGE_SQ) continue;
        if (!corpse_at(mgr, id, nullptr, nullptr)) continue;

        // Plan-3 soak: steady-state corpses should ALL arrive via the death
        // hook (register_corpse from xrr_on_entity_die) or the re-approach of
        // a distance-culled entry (m_culled — by-design, not logged). A scan
        // discovery past the backfill window that is NEITHER is a gap in the
        // death-hook model — log it so the scan can eventually be demoted to
        // join/transition one-shots (docs/plans/perf/30).
        if (m_first_tick_ms != 0 && Device.dwTimeGlobal - m_first_tick_ms > 60000
            && m_culled.count(id) == 0)
            Msg("[xrr-corpse-scan] MISSED id=%u sect=%s (past backfill window)",
                id, obj->cNameSect().c_str());
        m_culled.erase(id);

        register_corpse(id);
        ++xrr_stats().corpse_scan_added;
    }
}

void XrrCorpseBroadcast::on_host_tick(u32 dt_ms, XrrNetManager* mgr)
{
    if (!g_pGameLevel) return;

    if (m_first_tick_ms == 0)
        m_first_tick_ms = Device.dwTimeGlobal;   // scan-soak backfill anchor (plan 3)

    // 30 Hz emit cap — gates the scan AND the awake stream (plan 81 W8: the
    // discovery chunk walk has no business running faster than anything that
    // consumes its results).
    m_emit_accum += dt_ms;
    if (m_emit_accum < EMIT_PERIOD_MS) return;
    m_emit_accum -= EMIT_PERIOD_MS;

    // Discovery: pick up corpses that existed before a peer joined, plus a safety
    // net for any the death hook missed. Amortized across ticks (see
    // scan_for_corpses) — no longer a 1 Hz full-object-list spike.
    scan_for_corpses(mgr);

    if (m_corpses.empty()) return;

    xr_vector<Fvector>& players = s_tick_players;   // cleared by gather_players
    if (!gather_players(mgr, players)) return;

    const u32 now = Device.dwTimeGlobal;

    XrrWriter& w = s_tick_writer;
    w.buf.clear();
    w.w_u32(now);
    size_t count_off = w.buf.size();
    w.w_u16(0);
    u16 count = 0;

    xr_vector<u16>& to_erase = s_tick_to_erase;
    to_erase.clear();
    xr_vector<SPHNetState>& states = s_tick_states;
    states.clear();

    for (auto& kv : m_corpses)
    {
        const u16 host_id = kv.first;
        CorpseEntry& e = kv.second;

        CPhysicsShell* shell = nullptr;
        CPhysicsShellHolder* psh = nullptr;
        CEntityAlive* ea = corpse_at(mgr, host_id, &shell, &psh);
        if (!ea) { to_erase.push_back(host_id); continue; }

        // Distance cull — far corpses stop streaming (scan re-adds on return).
        if (nearest_player_sq(ea->Position(), players) > CULL_RANGE_SQ)
        {
            m_culled.insert(host_id);   // by-design re-add path, not a MISSED case
            to_erase.push_back(host_id);
            continue;
        }

        // Dormant short-circuit (plan 81 W8): after the SETTLED frame, skip the
        // per-element get_State pass while ODE keeps the shell asleep — a body
        // under an inactive shell is not simulated, so nothing can change. A
        // re-wake (host push / shot / grenade) reactivates the shell and resumes
        // the full pass the same tick.
        if (e.settled_sent && !e.awake_prev && !shell->isEnabled())
            continue;

        const u16 ne = psh->PHGetSyncItemsNumber();
        if (ne == 0 || ne > MAX_ELEMS) { to_erase.push_back(host_id); continue; }

        // Collect every element's state up front — one get_State pass drives both
        // the awake/settle decision (any body enabled) and, if we emit, the wire.
        // Cheap enough to run each 33 ms tick for awake corpses; dormant ones are
        // short-circuited above.
        states.clear();
        states.reserve(ne);
        bool awake = false;
        for (u16 i = 0; i < ne; ++i)
        {
            SPHNetState st;
            if (CPHSynchronize* s = psh->PHGetSyncItem(i))
            {
                s->get_State(st);
                if (st.enabled) awake = true;
            }
            states.push_back(st);
        }

        bool emit = false;
        bool settled_flag = false;

        if (awake)
        {
            // Root (element 0) delta gate — skip re-sends of a barely-moving pose.
            const SPHNetState& root = states[0];
            float dpos = e.last_root_pos.distance_to_sqr(root.position);
            float qdot = e.last_root_quat.x * root.quaternion.x
                       + e.last_root_quat.y * root.quaternion.y
                       + e.last_root_quat.z * root.quaternion.z
                       + e.last_root_quat.w * root.quaternion.w;
            if (qdot < 0.f) qdot = -qdot;

            e.awake_prev   = true;
            e.settled_sent = false;
            if (e.last_emit_ms == 0 || dpos > POS_DELTA_SQ || qdot < QUAT_DOT_THR)
            {
                emit = true;
                e.last_root_pos  = root.position;
                e.last_root_quat = root.quaternion;
            }
        }
        else
        {
            // Settling edge — one final authoritative frame, then dormant.
            if (e.awake_prev && !e.settled_sent)
            {
                emit = true;
                settled_flag   = true;
                e.settled_sent = true;
            }
            e.awake_prev = false;
        }

        if (!emit) continue;

        // Chunk flush — keep each datagram under the MTU-safe cap.
        const size_t entry_bytes = 4 + static_cast<size_t>(ne) * 16;
        if (count > 0 && w.buf.size() + entry_bytes > XRR_BULK_CHUNK_BYTES)
        {
            memcpy(w.buf.data() + count_off, &count, 2);
            mgr->send_rpc_all_unreliable(XrrMsgType::CORPSE_POSE, w.buf);
            w.buf.clear();
            w.w_u32(now);
            count_off = w.buf.size();
            w.w_u16(0);
            count = 0;
        }

        w.w_u16(host_id);
        w.w_u8(settled_flag ? CORPSE_FLAG_SETTLED : 0u);
        w.w_u8(static_cast<u8>(ne));
        for (const SPHNetState& st : states)
        {
            w.w_f32(st.position.x);
            w.w_f32(st.position.y);
            w.w_f32(st.position.z);
            w.w_float_q8(st.quaternion.x, -1.f, 1.f);
            w.w_float_q8(st.quaternion.y, -1.f, 1.f);
            w.w_float_q8(st.quaternion.z, -1.f, 1.f);
            w.w_float_q8(st.quaternion.w, -1.f, 1.f);
        }
        ++count;
        e.last_emit_ms = now;
    }

    for (u16 id : to_erase)
        m_corpses.erase(id);

    if (count > 0)
    {
        memcpy(w.buf.data() + count_off, &count, 2);
        mgr->send_rpc_all_unreliable(XrrMsgType::CORPSE_POSE, w.buf);
    }
}

// ── Peer handler: apply streamed corpse pose ────────────────────────────────
//
// Vanilla CPHSkeleton::RestoreNetState pattern: set each element's saved state
// and refresh the render XFORM.  set_State(enabled=false) DISABLES each body
// (PHElementNetState.cpp), so the mirror ragdoll is frozen at the host pose and
// holds it between broadcasts — no local ODE fights the playback, and after the
// SETTLED frame it stays put with zero further traffic.  A re-wake on the host
// resumes the stream and the frozen mirror snaps to each new pose.

void xrr_handle_corpse_pose(XrrReader& rd)
{
    if (!g_pGameLevel) return;
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    const u32 server_ms = rd.r_u32(); (void)server_ms;
    const u16 count = rd.r_u16();

    for (u16 c = 0; c < count; ++c)
    {
        const u16 corpse_id = rd.r_u16();
        const u8  flags     = rd.r_u8();  (void)flags;
        const u16 ne        = rd.r_u8();

        // Read the whole entry FIRST so the reader stays aligned even when the
        // corpse can't be resolved/applied on this peer.
        if (ne > MAX_ELEMS) { rd.ok = false; return; }
        Fvector     epos[MAX_ELEMS];
        Fquaternion equat[MAX_ELEMS];
        for (u16 i = 0; i < ne; ++i)
        {
            epos[i].x = rd.r_f32();
            epos[i].y = rd.r_f32();
            epos[i].z = rd.r_f32();
            equat[i].x = rd.r_float_q8(-1.f, 1.f);
            equat[i].y = rd.r_float_q8(-1.f, 1.f);
            equat[i].z = rd.r_float_q8(-1.f, 1.f);
            equat[i].w = rd.r_float_q8(-1.f, 1.f);
        }
        if (!rd.good()) return;

        // Membership first — resolve_obj covers the corpse set the mirror moved into.
        CEntityAlive* ea = smart_cast<CEntityAlive*>(mgr->mirrors().resolve_obj(corpse_id));
        if (!ea) continue;
        CPhysicsShellHolder* psh = ea->cast_physics_shell_holder();
        CPhysicsShell* shell = psh ? psh->PPhysicsShell() : nullptr;
        if (!shell || !shell->isActive()) continue;

        // Skeleton-count guard — mirrors RestoreNetState's saved-bones check.
        // Also protects the ordering race where a CORPSE_POSE outruns the mirror's
        // NPC_DIED ragdoll (still a live character = single sync item).
        if (psh->PHGetSyncItemsNumber() != ne) continue;

        for (u16 i = 0; i < ne; ++i)
        {
            CPHSynchronize* s = psh->PHGetSyncItem(i);
            if (!s) continue;
            SPHNetState st;
            st.position            = epos[i];
            st.previous_position   = epos[i];
            st.quaternion          = equat[i];
            st.previous_quaternion = equat[i];
            st.linear_vel.set(0.f, 0.f, 0.f);
            st.angular_vel.set(0.f, 0.f, 0.f);
            st.force.set(0.f, 0.f, 0.f);
            st.torque.set(0.f, 0.f, 0.f);
            st.enabled = false;   // freeze — host is the only authority for this ragdoll
            s->set_State(st);
        }

        if (shell->isFullActive())
            shell->GetGlobalTransformDynamic(&psh->XFORM());
    }
}

// ── Reset ───────────────────────────────────────────────────────────────────

void xrr_corpse_sync_reset()
{
    if (XrrNetManager* mgr = XrrNetManager::get())
        mgr->corpse_broadcast().reset();
}

// ── Corpse drag (peer relay → host proxy PHCapture) ─────────────────────────
//
// The peer's mirror corpse is host-authoritative playback, so the peer can't drag
// it locally. Instead the peer relays its grab/release, and the host makes that
// peer's PROXY PHCapture/PHRelease the authoritative ragdoll. The proxy drags it as
// it follows the peer, and the motion streams back to everyone via CORPSE_POSE.

bool xrr_corpse_drag_capture(CPhysicsShellHolder* obj, u16 element)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host() || !mgr->is_session_active()) return false;
    if (!obj) return false;

    const u16 cid = static_cast<u16>(obj->ID());
    if (!xrr_is_mirror_corpse(cid)) return false;      // not a corpse mirror → native capture

    mgr->corpse_broadcast().set_peer_drag(cid);        // remember for the release toggle

    XrrWriter w;
    w.w_u64(mgr->get_my_snetid());
    w.w_u16(cid);
    w.w_u8(1);                                          // grab
    w.w_u16(element);
    mgr->send_to_host_reliable(XrrMsgType::CORPSE_DRAG, w.buf);
    return true;                                        // caller skips the local capture
}

bool xrr_corpse_drag_release()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host() || !mgr->is_session_active()) return false;

    const u16 corpse_id = mgr->corpse_broadcast().peer_drag_id();
    if (corpse_id == 0) return false;                   // wasn't drag-relaying a corpse

    mgr->corpse_broadcast().clear_peer_drag();

    XrrWriter w;
    w.w_u64(mgr->get_my_snetid());
    w.w_u16(corpse_id);
    w.w_u8(0);                                          // release
    w.w_u16(0);
    mgr->send_to_host_reliable(XrrMsgType::CORPSE_DRAG, w.buf);
    return true;
}

// Host: apply a peer's corpse-drag relay by capturing/releasing the authoritative
// ragdoll with that peer's proxy movement control.
void xrr_handle_corpse_drag(XrrReader& rd)
{
    const u64 sender    = rd.r_u64();
    const u16 corpse_id = rd.r_u16();
    const u8  action    = rd.r_u8();
    const u16 element   = rd.r_u16();
    if (!rd.good()) return;

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host() || !g_pGameLevel) return;

    const u32 proxy_hid = mgr->dummies().host_id(sender);
    if (proxy_hid == 0) return;
    CEntityAlive* proxy = smart_cast<CEntityAlive*>(Level().Objects.net_Find(static_cast<u16>(proxy_hid)));
    if (!proxy) return;
    CCharacterPhysicsSupport* cps = proxy->character_physics_support();
    CPHMovementControl* mc = cps ? cps->movement() : nullptr;
    if (!mc || !mc->CharacterExist()) return;

    if (action == 0)   // release
    {
        if (mc->PHCapture())
            mc->PHReleaseObject();
        return;
    }

    // Grab — resolve the authoritative corpse and PHCapture it with the proxy.
    CEntityAlive* corpse = smart_cast<CEntityAlive*>(Level().Objects.net_Find(corpse_id));
    if (!corpse || corpse->g_Alive()) return;
    CPhysicsShellHolder* cpsh = corpse->cast_physics_shell_holder();
    if (!cpsh || !cpsh->PPhysicsShell() || !cpsh->PPhysicsShell()->isActive()) return;

    if (mc->PHCapture())
        mc->PHReleaseObject();          // drop any prior capture first
    mc->PHCaptureObject(cpsh, element);
}
