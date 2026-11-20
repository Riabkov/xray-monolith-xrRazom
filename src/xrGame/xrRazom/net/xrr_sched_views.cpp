// The readers of the host's scheduler peer-view cache (XrrNetManager::PeerView):
// distance to the nearest peer, the bone-update anchors, and the per-frame crow set.

#include "stdafx.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_perf_stats.h"
#include "xrr_net_manager.h"
#include "xrr_sched_views.h"
#include "../ai/xrr_ai_broadcast.h"
#include "Level.h"
#include "../../xrEngine/xr_object_list.h"
#include "../../xrEngine/vis_common.h"
#include <algorithm>

float xrr_nearest_peer_dist_sq(const Fvector& pos)
{
    XrrHost* host = xrr_host();
    if (!host) return -1.f;

    const xr_vector<XrrNetManager::PeerView>& pv = host->net.sched_peer_views();
    if (pv.empty()) return -1.f;

    float best = pv[0].pos.distance_to_sqr(pos);
    for (size_t i = 1; i < pv.size(); ++i)
    {
        const float dist_sq = pv[i].pos.distance_to_sqr(pos);
        if (dist_sq < best) best = dist_sq;
    }
    return best;
}

u32 xrr_peer_anchors(XrrPeerAnchor* out, u32 max_count)
{
    XrrHost* host = xrr_host();
    if (!host) return 0;

    const xr_vector<XrrNetManager::PeerView>& pv = host->net.sched_peer_views();
    u32 count = 0;
    for (size_t i = 0; i < pv.size() && count < max_count; ++i)
    {
        out[count].pos    = pv[i].pos;
        out[count].fwd    = pv[i].fwd;
        out[count].scoped = pv[i].scoped;
        ++count;
    }
    return count;
}

float xrr_nearest_actor_distance(const Fvector& obj_pos, float host_actor_dist)
{
    const float peer_sq = xrr_nearest_peer_dist_sq(obj_pos);
    if (peer_sq < 0.f)
        return host_actor_dist;
    const float peer_dist = _sqrt(peer_sq);
    return (peer_dist < host_actor_dist) ? peer_dist : host_actor_dist;
}

// The wedge (on the proxy's body facing) reaches XRR_TX_RADIUS_SQ: a sent NPC the host
// moves only at schedule rate gives the peer nothing new. CalculateBonesThread's
// XRR_PEER_BONES_WEDGE_* must cover it.
static const float XRR_PEER_CROW_CORE_SQ   =  25.f *  25.f;
static const float XRR_PEER_CROW_RADIUS_SQ = 200.f * 200.f;
static const float XRR_PEER_CROW_COS2      = 0.117f;   // cos(70 deg)^2 → ~140 deg wedge (max FOV)
// Unknown facing falls back to a sphere; at the wedge's reach it would crow every direction.
static const float XRR_PEER_CROW_SPHERE_RADIUS_SQ = 100.f * 100.f;

// Scope tier: a long thin sightline while a peer is scoped. Keep in sync with
// XRR_SCOPE_TX_* in xrr_ai_broadcast.h.
static const float XRR_PEER_SCOPE_CROW_RADIUS_SQ = 600.f * 600.f;
static const float XRR_PEER_SCOPE_CROW_COS2      = 0.933f;   // cos(15 deg)^2 → ~30 deg wedge

enum class CrowVerdict : u8 { None, Core, Wedge, Scope };

static CrowVerdict crow_classify(const Fvector& pos, const XrrNetManager::PeerView& view)
{
    Fvector to;
    to.sub(pos, view.pos);
    const float d_sq = to.square_magnitude();
    if (d_sq < XRR_PEER_CROW_CORE_SQ) return CrowVerdict::Core;

    const bool within_normal = (d_sq <= XRR_PEER_CROW_RADIUS_SQ);
    const bool within_scope  = (view.scoped && d_sq <= XRR_PEER_SCOPE_CROW_RADIUS_SQ);
    if (!within_normal && !within_scope) return CrowVerdict::None;

    if (view.fwd.x == 0.f && view.fwd.z == 0.f)
        return (d_sq <= XRR_PEER_CROW_SPHERE_RADIUS_SQ) ? CrowVerdict::Wedge : CrowVerdict::None;

    // fwd is unit-length in XZ, so dot == horiz_dist * cos(angle): compare squared.
    const float dot = to.x * view.fwd.x + to.z * view.fwd.z;
    if (dot <= 0.f) return CrowVerdict::None;
    const float horiz_sq = to.x * to.x + to.z * to.z;

    if (within_normal && dot * dot >= XRR_PEER_CROW_COS2 * horiz_sq)
        return CrowVerdict::Wedge;
    if (within_scope && dot * dot >= XRR_PEER_SCOPE_CROW_COS2 * horiz_sq)
        return CrowVerdict::Scope;
    return CrowVerdict::None;
}

namespace {
    // Sorted vector, rebuilt per frame: keeps its capacity, so no allocations.
    xr_vector<u16> s_crow_set;
}

void xrr_crow_set_clear()
{
    if (!s_crow_set.empty()) s_crow_set.clear();
    XrrPerfStats& st = xrr_stats();
    st.crow_forced = 0;
    st.crow_core = st.crow_wedge = st.crow_scope = st.crow_dummy = 0;
    st.crow_vanilla = 0;
    st.crow_peak = st.crow_wedge_peak = 0;
}

void xrr_crow_set_rebuild(XrrHost& host)
{
    s_crow_set.clear();
    if (!g_pGameLevel) return;
    const xr_vector<XrrNetManager::PeerView>& pv = host.net.sched_peer_views();
    if (pv.empty()) return;

    // Player dummies are always members; their held weapons crow via owner id.
    for (u32 hid : host.net.dummies().ids())
        s_crow_set.push_back(static_cast<u16>(hid));
    const u32 n_dummy = static_cast<u32>(s_crow_set.size());

    u32 n_core = 0, n_wedge = 0, n_scope = 0;
    u32 n_vanilla = 0;
    const size_t np = pv.size();

    for (const auto& kv : host.net.ai_broadcast().alive_npcs())
    {
        const u16 id = static_cast<u16>(kv.first);
        if (std::find(s_crow_set.begin(), s_crow_set.begin() + n_dummy, id)
            != s_crow_set.begin() + n_dummy) continue;
        CObject* obj = Level().Objects.net_Find(id);
        if (!obj) continue;
        const Fvector pos = obj->Position();

        // Diagnostic only: would vanilla's CROW_RADIUS / CROW_RADIUS2 rules crow it?
        if (g_xrr_perf_probe)
        {
            const float cam_sq = Device.vCameraPosition.distance_to_sqr(pos);
            if (cam_sq < 30.f * 30.f
                || (obj->Visual() && obj->Visual()->getVisData().hom_frame + 2 > Device.dwFrame
                    && cam_sq < 60.f * 60.f))
                ++n_vanilla;
        }

        for (size_t i = 0; i < np; ++i)
        {
            const CrowVerdict cv = crow_classify(pos, pv[i]);
            if (cv == CrowVerdict::None) continue;

            s_crow_set.push_back(id);
            if      (cv == CrowVerdict::Core)  ++n_core;
            else if (cv == CrowVerdict::Scope) ++n_scope;
            else                               ++n_wedge;
            break;
        }
    }
    std::sort(s_crow_set.begin(), s_crow_set.end());

    XrrPerfStats& st = xrr_stats();
    st.crow_forced = static_cast<u32>(s_crow_set.size());
    st.crow_core   = n_core;
    st.crow_wedge  = n_wedge;
    st.crow_scope  = n_scope;
    st.crow_vanilla = n_vanilla;
    st.crow_dummy  = n_dummy;
    if (st.crow_forced > st.crow_peak)       st.crow_peak = st.crow_forced;
    if (n_wedge        > st.crow_wedge_peak) st.crow_wedge_peak = n_wedge;
}

bool xrr_peer_wants_crow_id(u16 id)
{
    return !s_crow_set.empty()
        && std::binary_search(s_crow_set.begin(), s_crow_set.end(), id);
}

void xrr_stat_sched_bubble_hit()
{
    ++xrr_stats().sched_bubble_hits;
}
