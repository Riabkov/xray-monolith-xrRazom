#include "stdafx.h"
#include "pch_script.h"
#include "xrr_corpse_sync.h"
#include "../core/xrr_perf_stats.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_dispatch_ctx.h"
#include "../net/xrr_host_clock.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_roles.h"
#include "../ai/xrr_ai_broadcast.h"
#include "Level.h"
#include "../../xrEngine/xr_object_list.h"
#include "GameObject.h"
#include "entity_alive.h"
#include "PhysicsShellHolder.h"
#include "CharacterPhysicsSupport.h"
#include "PHMovementControl.h"
#include "../../xrphysics/PhysicsShell.h"
#include "../../xrServerEntities/PHSynchronize.h"

static constexpr u8    CORPSE_FLAG_SETTLED = 0x01;  // the last frame before the corpse goes dormant

static constexpr u32   EMIT_PERIOD_MS  = 33;
static constexpr float POS_DELTA_SQ    = 0.03f * 0.03f;
static constexpr float QUAT_DOT_THR    = 0.9998f;         // ~2 degrees
static constexpr float CULL_RANGE_SQ   = 100.f * 100.f;
static constexpr float SCAN_RANGE_SQ   = 60.f  * 60.f;

static constexpr u16   MAX_ELEMS       = 64;

// About two emit periods: an interval stretched by host-frame quantization or a
// late packet still has its far end buffered.
static constexpr u32   PLAYBACK_DELAY_MS = 70;
// An unfed stream is dropped: resting under the dead band, settled frame lost,
// or its id recycled.
static constexpr u32   STREAM_STALE_MS   = 1000;

static bool pose_moved(const CorpseElemPose& last, const SPHNetState& st)
{
    if (last.pos.distance_to_sqr(st.position) > POS_DELTA_SQ) return true;
    float qdot = last.quat.x * st.quaternion.x + last.quat.y * st.quaternion.y
               + last.quat.z * st.quaternion.z + last.quat.w * st.quaternion.w;
    if (qdot < 0.f) qdot = -qdot;
    return qdot < QUAT_DOT_THR;
}

static bool gather_players(XrrNetManager* mgr, xr_vector<Fvector>& out)
{
    CObject* actor = Level().CurrentEntity();
    if (!actor) return false;
    out.clear();
    out.push_back(actor->Position());
    for (u32 hid : mgr->dummies().ids())
        if (CObject* avatar = Level().Objects.net_Find(static_cast<u16>(hid)))
            out.push_back(avatar->Position());
    return true;
}

// File-scope so their capacity survives across ticks; reset() releases them.
static xr_vector<Fvector>     s_tick_players;
static xr_vector<u16>         s_tick_to_erase;
static xr_vector<SPHNetState> s_tick_states;
static XrrWriter              s_tick_writer;

static float nearest_player_sq(const Fvector& pos, const xr_vector<Fvector>& players)
{
    float best = FLT_MAX;
    for (const Fvector& pp : players)
    {
        const float dist = pp.distance_to_sqr(pos);
        if (dist < best) best = dist;
    }
    return best;
}

// A dead NPC whose ragdoll shell is live.  Player-dummy proxies are excluded —
// their death is driven by PLAYER_DIED, not this channel.
static CEntityAlive* corpse_at(XrrNetManager* mgr, u16 host_id, CPhysicsShell** out_shell,
                               CPhysicsShellHolder** out_psh)
{
    if (mgr->dummies().is_dummy(host_id)) return nullptr;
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

// XrrCorpseBroadcast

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
    m_streams.clear();
    xrr_host_clock().reset();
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
    const u32 count = list.o_count();
    if (count == 0) return;

    // A full pass spans <24 emit ticks; an object shifted by list churn mid-pass
    // is caught on the next pass.
    u32 chunk = count / 24 + 1;
    if (chunk < 64) chunk = 64;
    if (chunk > count)  chunk = count;
    xrr_stats().corpse_scan_visited += chunk;

    for (u32 step = 0; step < chunk; ++step)
    {
        if (m_scan_cursor >= count) m_scan_cursor = 0;
        CObject* obj = list.o_get_by_iterator(m_scan_cursor++);
        if (!obj) continue;
        const u16 id = static_cast<u16>(obj->ID());
        if (m_corpses.count(id)) continue;
        if (nearest_player_sq(obj->Position(), players) > SCAN_RANGE_SQ) continue;
        if (!corpse_at(mgr, id, nullptr, nullptr)) continue;

        // Past the backfill window, a discovery that is not a culled re-add is a
        // death-hook gap.
        if (m_first_tick_ms != 0 && Device.dwTimeGlobal - m_first_tick_ms > 60000
            && m_culled.count(id) == 0)
            Msg("[xrr-corpse-scan] MISSED id=%u sect=%s (past backfill window)",
                id, obj->cNameSect().c_str());
        m_culled.erase(id);

        register_corpse(id);
        ++xrr_stats().corpse_scan_added;
    }
}

void XrrCorpseBroadcast::on_host_tick(XrrHost& host, u32 dt_ms)
{
    if (!g_pGameLevel) return;

    if (m_first_tick_ms == 0)
        m_first_tick_ms = Device.dwTimeGlobal;

    m_emit_accum += dt_ms;
    if (m_emit_accum < EMIT_PERIOD_MS) return;
    m_emit_accum -= EMIT_PERIOD_MS;

    // Catches corpses that predate a peer's join or that the death hook missed.
    scan_for_corpses(&host.net);

    if (m_corpses.empty()) return;

    xr_vector<Fvector>& players = s_tick_players;   // cleared by gather_players
    if (!gather_players(&host.net, players)) return;

    const u32 now = Device.dwTimeGlobal;

    XrrWriter& writer = s_tick_writer;
    writer.buf.clear();
    writer.w_u32(now);
    size_t count_off = writer.buf.size();
    writer.w_u16(0);
    u16 count = 0;

    xr_vector<u16>& to_erase = s_tick_to_erase;
    to_erase.clear();
    xr_vector<SPHNetState>& states = s_tick_states;
    states.clear();

    for (auto& kv : m_corpses)
    {
        const u16 host_id = kv.first;
        CorpseEntry& entry = kv.second;

        CPhysicsShell* shell = nullptr;
        CPhysicsShellHolder* psh = nullptr;
        CEntityAlive* ea = corpse_at(&host.net, host_id, &shell, &psh);
        if (!ea) { to_erase.push_back(host_id); continue; }

        if (nearest_player_sq(ea->Position(), players) > CULL_RANGE_SQ)
        {
            m_culled.insert(host_id);
            to_erase.push_back(host_id);
            continue;
        }

        // A body under a sleeping shell is not simulated, so nothing can change.
        if (entry.settled_sent && !entry.awake_prev && !shell->isEnabled())
            continue;

        const u16 ne = psh->PHGetSyncItemsNumber();
        if (ne == 0 || ne > MAX_ELEMS) { to_erase.push_back(host_id); continue; }

        states.clear();
        states.reserve(ne);
        bool awake = false;
        for (u16 i = 0; i < ne; ++i)
        {
            SPHNetState st;
            if (CPHSynchronize* sync_item = psh->PHGetSyncItem(i))
            {
                sync_item->get_State(st);
                if (st.enabled) awake = true;
            }
            states.push_back(st);
        }

        bool emit = false;
        bool settled_flag = false;

        if (awake)
        {
            entry.awake_prev   = true;
            entry.settled_sent = false;
            emit = entry.last_emit_ms == 0 || entry.last_sent.size() != ne;
            for (u16 i = 0; i < ne && !emit; ++i)
                emit = pose_moved(entry.last_sent[i], states[i]);
            if (emit)
            {
                entry.last_sent.resize(ne);
                for (u16 i = 0; i < ne; ++i)
                {
                    entry.last_sent[i].pos  = states[i].position;
                    entry.last_sent[i].quat = states[i].quaternion;
                }
            }
        }
        else
        {
            // Settling edge: one final frame, then dormant.
            if (entry.awake_prev && !entry.settled_sent)
            {
                emit = true;
                settled_flag   = true;
                entry.settled_sent = true;
            }
            entry.awake_prev = false;
        }

        if (!emit) continue;

        const size_t entry_bytes = 4 + static_cast<size_t>(ne) * 16;
        if (count > 0 && writer.buf.size() + entry_bytes > XRR_BULK_CHUNK_BYTES)
        {
            memcpy(writer.buf.data() + count_off, &count, 2);
            host.net.send_rpc_all_unreliable(XrrMsgType::CORPSE_POSE, writer.buf);
            writer.buf.clear();
            writer.w_u32(now);
            count_off = writer.buf.size();
            writer.w_u16(0);
            count = 0;
        }

        writer.w_u16(host_id);
        writer.w_u8(settled_flag ? CORPSE_FLAG_SETTLED : 0u);
        writer.w_u8(static_cast<u8>(ne));
        for (const SPHNetState& st : states)
        {
            writer.w_vec3(st.position);
            writer.w_quat_q8(st.quaternion);
        }
        ++count;
        entry.last_emit_ms = now;
    }

    for (u16 id : to_erase)
        m_corpses.erase(id);

    if (count > 0)
    {
        memcpy(writer.buf.data() + count_off, &count, 2);
        host.net.send_rpc_all_unreliable(XrrMsgType::CORPSE_POSE, writer.buf);
    }
}

// Peer: the mirror corpse a stream plays onto, when its ragdoll can take an
// ne-element pose.  out_gone says the id no longer names a mirror at all.
static CEntityAlive* mirror_corpse_at(XrrNetManager* mgr, u16 id, u16 ne, CPhysicsShell** out_shell,
                                      CPhysicsShellHolder** out_psh, bool* out_gone = nullptr)
{
    // resolve_obj accepts corpses (xrr_is_remote_authored_or_corpse).
    CObject* obj = mgr->mirrors().resolve_obj(id);
    if (out_gone) *out_gone = obj == nullptr;
    CEntityAlive* ea = smart_cast<CEntityAlive*>(obj);
    if (!ea) return nullptr;
    CPhysicsShellHolder* psh = ea->cast_physics_shell_holder();
    CPhysicsShell* shell = psh ? psh->PPhysicsShell() : nullptr;
    if (!shell || !shell->isActive()) return nullptr;

    // Also covers a CORPSE_POSE outrunning NPC_DIED: the still-live mirror
    // has a single sync item.
    if (psh->PHGetSyncItemsNumber() != ne) return nullptr;
    *out_shell = shell;
    *out_psh   = psh;
    return ea;
}

static void apply_corpse_pose(CPhysicsShellHolder* psh, CPhysicsShell* shell,
                              const CorpseSnap& from, const CorpseSnap& to, float fraction)
{
    const u16 ne = static_cast<u16>(from.elems.size());
    for (u16 i = 0; i < ne; ++i)
    {
        CPHSynchronize* sync_item = psh->PHGetSyncItem(i);
        if (!sync_item) continue;
        SPHNetState st;
        st.position.lerp(from.elems[i].pos, to.elems[i].pos, fraction);
        st.quaternion.slerp(from.elems[i].quat, to.elems[i].quat, fraction);
        st.previous_position   = st.position;
        st.previous_quaternion = st.quaternion;
        st.linear_vel.set(0.f, 0.f, 0.f);
        st.angular_vel.set(0.f, 0.f, 0.f);
        st.force.set(0.f, 0.f, 0.f);
        st.torque.set(0.f, 0.f, 0.f);
        st.enabled = false;   // disables the body: no local ODE fights the playback
        sync_item->set_State(st);
    }

    if (shell->isFullActive())
        shell->GetGlobalTransformDynamic(&psh->XFORM());
}

void XrrCorpseBroadcast::push_pose(u16 id, u32 host_ms, bool settled, u16 ne,
                                   const Fvector* pos, const Fquaternion* quat)
{
    CorpseStream& stream = m_streams[id];
    if (stream.count > 0)
    {
        if (stream.snaps[0].elems.size() != ne)
            stream = CorpseStream{};
        else if (xrr_ms_diff(host_ms, stream.snaps[stream.count - 1].host_ms) <= 0)
            return;   // duplicate or reordered
    }

    if (stream.count == CorpseStream::RING)
        std::rotate(stream.snaps, stream.snaps + 1, stream.snaps + CorpseStream::RING);
    else
        ++stream.count;

    CorpseSnap& snap = stream.snaps[stream.count - 1];
    snap.host_ms = host_ms;
    snap.settled = settled;
    snap.elems.resize(ne);
    for (u16 i = 0; i < ne; ++i)
    {
        snap.elems[i].pos  = pos[i];
        snap.elems[i].quat = quat[i];
    }
    stream.last_arrival_ms = Device.dwTimeGlobal;
}

void XrrCorpseBroadcast::on_peer_tick(XrrPeer& peer)
{
    if (m_streams.empty() || !xrr_host_clock().valid() || !g_pGameLevel) return;

    const u32 now = Device.dwTimeGlobal;
    const u32 render_ms = xrr_host_clock().host_now(now) - PLAYBACK_DELAY_MS;

    for (auto it = m_streams.begin(); it != m_streams.end(); )
    {
        CorpseStream& stream = it->second;
        const CorpseSnap& newest = stream.snaps[stream.count - 1];

        // Before the resolve: an unapplicable id may be a recycled live mirror,
        // whose later corpse must not blend out of this one's pose.
        if (now - stream.last_arrival_ms > STREAM_STALE_MS)
        {
            it = m_streams.erase(it);
            continue;
        }

        CPhysicsShell* shell = nullptr;
        CPhysicsShellHolder* psh = nullptr;
        bool gone = false;
        if (!mirror_corpse_at(&peer.net, it->first, static_cast<u16>(newest.elems.size()),
                              &shell, &psh, &gone))
        {
            if (gone) it = m_streams.erase(it);
            else      ++it;
            continue;
        }

        const XrrBracket br = xrr_bracket_playback(render_ms, stream.count,
            [&stream](u8 index) { return stream.snaps[index].host_ms; });
        const CorpseSnap& snap = stream.snaps[br.from];

        if (!br.hold())
        {
            apply_corpse_pose(psh, shell, snap, stream.snaps[br.to], br.fraction);
            stream.holding = false;
        }
        else if (!stream.holding || stream.hold_ms != snap.host_ms)
        {
            apply_corpse_pose(psh, shell, snap, snap, 0.f);
            stream.holding = true;
            stream.hold_ms = snap.host_ms;
        }

        if (&snap == &newest && newest.settled) it = m_streams.erase(it);
        else                                 ++it;
    }
}

void xrr_handle_corpse_pose(XrrDown& down)
{
    if (!g_pGameLevel) return;
    XrrNetManager* mgr = &down.peer.net;
    XrrReader& rd = down.rd;

    const u32 server_ms = rd.r_u32();
    const u16 count = rd.r_u16();
    if (!rd.good()) return;

    XrrCorpseBroadcast& cb = mgr->corpse_broadcast();
    xrr_host_clock().observe(server_ms);

    for (u16 entry_index = 0; entry_index < count; ++entry_index)
    {
        const u16 corpse_id = rd.r_u16();
        const u8  flags     = rd.r_u8();
        const u16 ne        = rd.r_u8();

        // Read the whole entry FIRST so the reader stays aligned even when the
        // corpse can't be resolved/applied on this peer.
        if (ne > MAX_ELEMS) { rd.ok = false; return; }
        Fvector     epos[MAX_ELEMS];
        Fquaternion equat[MAX_ELEMS];
        for (u16 i = 0; i < ne; ++i)
        {
            epos[i]  = rd.r_vec3();
            equat[i] = rd.r_quat_q8();
        }
        if (!rd.good()) return;

        CPhysicsShell* shell = nullptr;
        CPhysicsShellHolder* psh = nullptr;
        if (!mirror_corpse_at(mgr, corpse_id, ne, &shell, &psh)) continue;

        cb.push_pose(corpse_id, server_ms, (flags & CORPSE_FLAG_SETTLED) != 0, ne, epos, equat);
    }
}

void xrr_corpse_end_level()
{
    if (XrrNetManager* mgr = XrrNetManager::get())
        mgr->corpse_broadcast().reset();
}

// Corpse drag: the peer's corpse is playback, so the host drags it with the
// peer's proxy and the motion streams back as CORPSE_POSE.

// Who is dragging what. action 1 = grab, and element names the bone taken;
// 0 = release, and element is unused.
struct XrrCorpseDragWire
{
    u64 sender { 0 };
    u16 corpse { 0 };
    u8  action { 0 };
    u16 element{ 0 };

    void write(XrrWriter& writer) const
    {
        writer.w_u64(sender);
        writer.w_u16(corpse);
        writer.w_u8(action);
        writer.w_u16(element);
    }

    bool read(XrrReader& rd)
    {
        sender  = rd.r_u64();
        corpse  = rd.r_u16();
        action  = rd.r_u8();
        element = rd.r_u16();
        return rd.good();
    }
};

static void send_corpse_drag(XrrPeer& peer, u16 corpse_id, u8 action, u16 element)
{
    XrrCorpseDragWire drag;
    drag.sender  = peer.net.get_my_snetid();
    drag.corpse  = corpse_id;
    drag.action  = action;
    drag.element = element;

    XrrWriter writer;
    drag.write(writer);
    peer.net.send_to_host_reliable(XrrMsgType::CORPSE_DRAG, writer.buf);
}

bool xrr_corpse_drag_capture(CPhysicsShellHolder* obj, u16 element)
{
    XrrPeer* peer = xrr_peer();
    if (!peer) return false;
    if (!obj) return false;

    const u16 corpse_id = static_cast<u16>(obj->ID());
    // Not a mirror corpse: native capture.
    if (!xrr_is_npc_mirror(obj) || xrr_peer_world_live(obj->cast_entity())) return false;

    peer->net.corpse_broadcast().set_peer_drag(corpse_id);

    send_corpse_drag(*peer, corpse_id, 1, element);
    return true;                                        // caller skips the local capture
}

bool xrr_corpse_drag_release()
{
    XrrPeer* peer = xrr_peer();
    if (!peer) return false;

    const u16 corpse_id = peer->net.corpse_broadcast().peer_drag_id();
    if (corpse_id == 0) return false;

    peer->net.corpse_broadcast().clear_peer_drag();

    send_corpse_drag(*peer, corpse_id, 0, 0);
    return true;
}

void xrr_handle_corpse_drag(XrrUp& up)
{
    XrrCorpseDragWire drag;
    if (!drag.read(up.rd)) return;

    if (!g_pGameLevel) return;

    const u16 proxy_hid = up.host.net.dummies().avatar_id(drag.sender);
    if (proxy_hid == u16(-1)) return;
    CEntityAlive* proxy = smart_cast<CEntityAlive*>(Level().Objects.net_Find(proxy_hid));
    if (!proxy) return;
    CCharacterPhysicsSupport* cps = proxy->character_physics_support();
    CPHMovementControl* mc = cps ? cps->movement() : nullptr;
    if (!mc || !mc->CharacterExist()) return;

    if (drag.action == 0)
    {
        if (mc->PHCapture())
            mc->PHReleaseObject();
        return;
    }

    CEntityAlive* corpse = smart_cast<CEntityAlive*>(Level().Objects.net_Find(drag.corpse));
    if (!corpse || corpse->g_Alive()) return;
    CPhysicsShellHolder* cpsh = corpse->cast_physics_shell_holder();
    if (!cpsh || !cpsh->PPhysicsShell() || !cpsh->PPhysicsShell()->isActive()) return;

    if (mc->PHCapture())
        mc->PHReleaseObject();
    mc->PHCaptureObject(cpsh, drag.element);
}
