#include "stdafx.h"
#include "EngineThreading.h"
#include "CustomHUD.h"
#include "IGame_Persistent.h"
#include "IGame_Level.h"
#include "Rain.h"
#include "../../xrCDB/ISpatial.h"
#include "../../xrCDB/Frustum.h"
#include "Render.h"
#include "Irenderable.h"
#include "../../Include/xrRender/Kinematics.h"
#include "xrRazom/core/xrr_engine_bridge.h"   // xrRazom: xrr_peer_anchors
#include <unordered_set>

// xrRazom: must cover the peer crow wedge (XRR_PEER_CROW_*): a crowed NPC without bones
// plays IK root motion on frozen bones, and that motion is the streamed position.
// Not `ik_calc_dist`, so retuning that cvar cannot shrink the co-op bubble.
static const float XRR_PEER_BONES_RADIUS       = 100.f;
static const float XRR_PEER_BONES_RADIUS_SQ    = XRR_PEER_BONES_RADIUS * XRR_PEER_BONES_RADIUS;
static const float XRR_PEER_BONES_WEDGE_RADIUS = 200.f;
static const float XRR_PEER_BONES_WEDGE_COS2   = 0.117f;   // cos(70 deg)^2 → ~140 deg wedge
// xrRazom: a scoped peer's sightline, the counterpart of the host camera's
// frustum branch. Keep in sync with XRR_PEER_SCOPE_CROW_* (xrr_mirror_registry.cpp)
// and XRR_SCOPE_TX_* (xrr_ai_broadcast.h).
static const float XRR_PEER_SCOPE_BONES_RADIUS = 600.f;
static const float XRR_PEER_SCOPE_BONES_COS2   = 0.933f;   // cos(15 deg)^2 → ~30 deg wedge

BOOL mt_Scheduler = TRUE;
BOOL mt_SchedulerRT = FALSE;

void XRay::Engine::PreRenderThread()
{
	PROF_WORKER_THREAD();
	PROF_EVENT("Secondary Task 1");

	if (g_pGamePersistent && g_pGamePersistent->pEnvironment && g_pGamePersistent->pEnvironment->eff_Rain)
	{
		PROF_EVENT("CEffect_Rain::UpdateItems");
		g_pGamePersistent->pEnvironment->eff_Rain->UpdateItems();
	}

	if (g_pGamePersistent && Device.ParticleWorkerCallback)
	{
		PROF_EVENT("Process Particles");
		Device.ParticleWorkerCallback();
	}
}

void XRay::Engine::PreRenderPostTransformsThread()
{
    PROF_WORKER_THREAD();
    PROF_EVENT("Secondary Task 1.1");
    {
        PROF_EVENT("seqParallelRender");
        for (auto& it : Device.seqParallelRender)
            it();
    }
}

struct SpatialSnapshot
{
	ISpatialShared ptr;
    IKinematics* pKin;
    float distSq;

    SpatialSnapshot(ISpatialShared _ptr, IKinematics* _pKin, float _distSq) : ptr(_ptr), pKin(_pKin), distSq(_distSq) {};
};

// xrRazom: CalculateBonesThread's peer half; adds what each peer's sphere and sightline
// admit beyond the host camera's query.
static void xrr_add_peer_bone_spatials(xr_vector<SpatialSnapshot>& spatialsSnapshot)
{
	static XrrPeerAnchor s_xrr_peers[8];
	const u32 xrr_peer_count = xrr_peer_anchors(s_xrr_peers, 8);
	if (xrr_peer_count)
	{
		static std::unordered_set<void*> s_xrr_seen;
		s_xrr_seen.clear();
		s_xrr_seen.reserve(spatialsSnapshot.size());
		for (const auto& snapshot : spatialsSnapshot)
			s_xrr_seen.insert(snapshot.ptr.get());

		const float xrr_fog = g_pGamePersistent->Environment().CurrentEnv->fog_distance;

		static xr_vector<ISpatialShared> xrr_peer_spatials;
		for (u32 pi = 0; pi < xrr_peer_count; ++pi)
		{
			const XrrPeerAnchor& peer = s_xrr_peers[pi];

			// Unknown facing → no cone to build; fall back to the near sphere only
			// (same rule as crow_classify's unknown-facing branch).
			const bool  facing   = (peer.fwd.x != 0.f || peer.fwd.z != 0.f);
			const bool  scoped   = peer.scoped && facing;
			const float scope_reach = scoped ? _min(xrr_fog, XRR_PEER_SCOPE_BONES_RADIUS) : 0.f;
			const float scope_sq = scope_reach * scope_reach;
			const float wedge_sq = facing ? XRR_PEER_BONES_WEDGE_RADIUS * XRR_PEER_BONES_WEDGE_RADIUS : 0.f;
			float       reach    = facing ? XRR_PEER_BONES_WEDGE_RADIUS : XRR_PEER_BONES_RADIUS;
			if (scope_reach > reach) reach = scope_reach;

			g_SpatialSpace->q_sphere(
				xrr_peer_spatials,
				ISpatial_DB::O_ORDERED,
				STYPE_RENDERABLE + STYPE_RENDERABLESHADOW,
				peer.pos,
				reach
			);

			for (ISpatialShared spatial : xrr_peer_spatials)
			{
				if (!spatial || s_xrr_seen.count(spatial.get()))
					continue;   // null, or already admitted by the host camera / an earlier peer

				// Near sphere: any angle. Beyond it, the view wedge or the scoped
				// sightline (sqrt-free horizontal cones, same math as crow_classify).
				// The reach tests also drop q_sphere's box-corner overshoot.
				Fvector to;
				to.sub(spatial->spatial.sphere.P, peer.pos);
				const float d_sq = to.square_magnitude();
				if (d_sq >= XRR_PEER_BONES_RADIUS_SQ)
				{
					const float dot = to.x * peer.fwd.x + to.z * peer.fwd.z;
					if (dot <= 0.f)
						continue;   // behind the peer, or facing unknown
					const float dot_sq   = dot * dot;
					const float horiz_sq = to.x * to.x + to.z * to.z;
					const bool in_wedge = d_sq <= wedge_sq && dot_sq >= XRR_PEER_BONES_WEDGE_COS2 * horiz_sq;
					const bool in_scope = d_sq <= scope_sq && dot_sq >= XRR_PEER_SCOPE_BONES_COS2 * horiz_sq;
					if (!in_wedge && !in_scope)
						continue;
				}

				spatial->spatial_updatesector();

				if
				(
					(spatial->spatial.type & (STYPE_PARTICLE | STYPE_LIGHTSOURCE)) ||
					!(spatial->spatial.type & (STYPE_RENDERABLE | STYPE_RENDERABLESHADOW))
				)
					continue;

				auto renderable = spatial->dcast_Renderable();
				if (!(renderable && renderable->renderable.visual))
					continue;

				IKinematics* pKin = renderable->renderable.visual->dcast_PKinematics();
				if (!pKin)
					continue;

				s_xrr_seen.insert(spatial.get());

				// Keyed by distance to the admitting peer, not to the host camera.
				spatialsSnapshot.emplace_back(spatial, pKin, d_sq);
			}
		}
	}
}

void XRay::Engine::CalculateBonesThread()
{
	PROF_WORKER_THREAD();
	PROF_EVENT("CalculateBones");

	if (!g_SpatialSpace) return;
	if (Device.Paused()) return;
	if (!psDeviceFlags.test(rsDrawDynamic)) return;
	if (!g_pGameLevel || !g_pGameLevel->bReady) return;
	if (!g_pGameLevel->CurrentEntity()) return;

	static CFrustum ViewBase;
	ViewBase.CreateFromMatrix(Device.mFullTransform_saved, FRUSTUM_P_LRTB | FRUSTUM_P_FAR);

	static xr_vector<ISpatialShared> spatials = {};
    spatials.clear();
	g_SpatialSpace->q_sphere(
		spatials,
		ISpatial_DB::O_ORDERED,
		STYPE_RENDERABLE + STYPE_RENDERABLESHADOW + STYPE_PARTICLE + STYPE_LIGHTSOURCE,
		Device.vCameraPosition_saved,
		g_pGamePersistent->Environment().CurrentEnv->fog_distance
	);

	static xr_vector<SpatialSnapshot> spatialsSnapshot;
	spatialsSnapshot.clear();
	{
		for (ISpatialShared spatial : spatials)
		{
			if (!spatial)
				continue;

            float distSq = Device.vCameraPosition_saved.distance_to_sqr(spatial->spatial.sphere.P);
			if (!ViewBase.testSphere_dirty(spatial->spatial.sphere.P, spatial->spatial.sphere.R))
			{
				if (distSq > 62500.f)//250 m
					continue;
			}
				
			spatial->spatial_updatesector();

            if
            (
                (spatial->spatial.type & (STYPE_PARTICLE | STYPE_LIGHTSOURCE)) ||
                !(spatial->spatial.type & (STYPE_RENDERABLE | STYPE_RENDERABLESHADOW))
            )
                continue;

            auto renderable = spatial->dcast_Renderable();
            if (!(renderable && renderable->renderable.visual))
                continue;

            IKinematics* pKin = renderable->renderable.visual->dcast_PKinematics();
            if (!pKin)
                continue;

			spatialsSnapshot.emplace_back(spatial, pKin, distSq);
		}
	}

	// xrRazom: the query above centres on the host camera, but host bones feed AI
	// (eye, aim, IK root motion) in every direction, so each peer gets an any-angle
	// sphere, plus a sightline while scoped. A peer's screen never reads host bones.
	xrr_add_peer_bone_spatials(spatialsSnapshot);

	static auto sortFunc = [](const SpatialSnapshot& _1, const SpatialSnapshot& _2) noexcept
	{
		return _1.distSq < _2.distSq;
	};
	std::sort(spatialsSnapshot.begin(), spatialsSnapshot.end(), sortFunc);

    for (const auto& snapshot : spatialsSnapshot)
        snapshot.pKin->CalculateBones(TRUE);
}

extern BOOL psLua_ParallelGC;
int psLua_ParallelGC_CallAmount = 25;
void XRay::Engine::GameThread()
{
	PROF_WORKER_THREAD();
	PROF_EVENT("Secondary Task 2");

	// we has granted permission to execute
	if (g_hud)
	{
		PROF_EVENT("g_hud OnFrameMT");
		g_hud->OnFrameMT();
	}

	if (g_pGameLevel && g_pGameLevel->bReady)
	{
		PROF_EVENT("SoundEvent_Dispatch");
		g_pGameLevel->SoundEvent_Dispatch();
	}

	if (!Device.Paused())
	{
		if (mt_Scheduler)
		{
			PROF_EVENT("Sheduler Deferred");
            if (mt_SchedulerRT)
            {
                ::Engine.Sheduler.Update();
            }
            else
            {
                ::Engine.Sheduler.UpdateDeferred();
                ::Engine.Sheduler.UpdateFinalize();
            }
		}
	}

	{
		PROF_EVENT("seqParallel");
		for (u32 pit = 0; pit < Device.seqParallel.size(); pit++)
			Device.seqParallel[pit]();
		Device.seqParallel.clear();
	}

    // demonized: While Renderer prepares frame and GPU renders it, use time opportunity to repeatedly call Lua GC with small step value
    // Reduces stutters since less work will be done in main GC step or no work at all
    static auto LuaGC = []()
    {
        PROF_EVENT("seqLuaGC");
        // Do at least once
        do
        {
            Device.LuaGCCount++;
            if (Device.LuaGC() == 1) // 1 informs that GC cycle is complete
            {
                Device.LuaGCDone = true;
                break;
            }

        } while (Device.isRendering && Device.LuaGCCount < psLua_ParallelGC_CallAmount);
    };
    if (psLua_ParallelGC && Device.LuaGC)
        Device.secondary_tasks.run(LuaGC);

	{
		PROF_EVENT("seqFrameMT");
		Device.seqFrameMT.Process(rp_Frame);
	}
}
