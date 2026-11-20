#include "stdafx.h"
#include "xrr_wounded_view.h"

#include "../core/xrr_engine_bridge.h"

#include "Actor.h"
#include "ActorEffector.h"
#include "CustomDevice.h"
#include "Inventory.h"
#include "Level.h"
#include "player_hud.h"
#include "../../xrSound/Sound.h"

namespace
{
constexpr ECamEffectorType XRR_RESCUE_SHAKE_EFF = ECamEffectorType(7788);
constexpr ECamEffectorType XRR_RESCUE_ZOOM_EFF  = ECamEffectorType(7789);

constexpr pcstr XRR_RESCUE_HANDS_ANM = "anm_rescue";
constexpr pcstr XRR_RESCUE_SHAKE_ANM = "camera_effects\\xrr_leer_rescue_cam.anm";
constexpr pcstr XRR_RESCUE_SOUND     = "xrr_rescue\\xrr_rescue";

// Defaults for the rescue_zoom_* keys of the HUD section.
struct ZoomTuning
{
    float max_dist  = 3.f;
    float gap       = 0.6f;   // kept between the camera and the anchor
    float pitch_deg = 25.f;
    float in_s      = 1.f;
    float out_s     = 0.5f;
};

ZoomTuning read_tuning(pcstr sect)
{
    ZoomTuning tuning;
    tuning.max_dist  = READ_IF_EXISTS(pSettings, r_float, sect, "rescue_zoom_max_dist", tuning.max_dist);
    tuning.gap       = READ_IF_EXISTS(pSettings, r_float, sect, "rescue_zoom_gap", tuning.gap);
    tuning.pitch_deg = READ_IF_EXISTS(pSettings, r_float, sect, "rescue_zoom_pitch", tuning.pitch_deg);
    tuning.in_s  = _max(READ_IF_EXISTS(pSettings, r_float, sect, "rescue_zoom_in_time", tuning.in_s), EPS_L);
    tuning.out_s = _max(READ_IF_EXISTS(pSettings, r_float, sect, "rescue_zoom_out_time", tuning.out_s), EPS_L);
    return tuning;
}

bool  s_active       = false;
bool  s_hid_detector = false;

// The zoom effector is owned and deleted by the camera manager; it shares its state
// through these instead of being looked up, since GetCamEffector misses one still
// in the deferred list.
bool       s_zoom_alive   = false;
ZoomTuning s_tune;
u16        s_target_id    = u16(-1);
Fvector    s_anchor_local = {};
Fvector    s_anchor_world = {};   // last seen: the ease-out outlives the target
float      s_phase        = 0.f;  // 0..1, linear in time
float      s_hud_fov      = 0.f;  // 0 = the section sets none

ref_sound s_snd;
bool      s_snd_loaded = false;

float smooth(float fraction) { return fraction * fraction * (3.f - 2.f * fraction); }

CCustomDevice* detector(CActor* actor)
{
    return smart_cast<CCustomDevice*>(actor->inventory().ItemFromSlot(DETECTOR_SLOT));
}

void track_anchor()
{
    if (const CObject* target = Level().Objects.net_Find(s_target_id))
        target->XFORM().transform_tiny(s_anchor_world, s_anchor_local);
}

// Relative to whatever the camera already is, so bobbing, hit shakes and the
// rescue .anm compose with it. The mouse is locked during a hold, so the view
// turns toward the anchor by itself, and back by the same phase on ease-out.
class CXrrRescueZoom : public CEffectorCam
{
public:
    CXrrRescueZoom() : CEffectorCam(XRR_RESCUE_ZOOM_EFF, flt_max) { s_zoom_alive = true; }
    ~CXrrRescueZoom() override
    {
        s_zoom_alive = false;
        s_phase      = 0.f;
    }

    BOOL ProcessCam(SCamEffectorInfo& info) override
    {
        const float dt = Device.fTimeDelta;
        s_phase = s_active ? _min(s_phase + dt / s_tune.in_s, 1.f)
                           : _max(s_phase - dt / s_tune.out_s, 0.f);
        if (!s_active && s_phase <= 0.f) return FALSE;

        track_anchor();
        const float ease = smooth(s_phase);
        Fvector to_anchor = Fvector().sub(s_anchor_world, info.p);
        const float dist = to_anchor.magnitude();

        Fvector dir = info.d;
        Fvector up_dir = info.n;
        if (dist > EPS_L)
        {
            Fvector aim = Fvector().lerp(info.d, to_anchor.div(dist), ease);
            Fvector right = Fvector().crossproduct(info.n, aim);
            if (right.square_magnitude() > EPS)
            {
                dir = aim.normalize();
                info.r = right.normalize();
                up_dir.crossproduct(dir, info.r);
            }
        }
        info.p.mad(dir, clampr(dist - s_tune.gap, 0.f, s_tune.max_dist) * ease);

        // Pitch up about the camera's right axis.
        const float angle = deg2rad(s_tune.pitch_deg) * ease;
        const float cos_angle = _cos(angle);
        const float sin_angle = _sin(angle);
        info.d.mul(dir, cos_angle).mad(up_dir, sin_angle);
        info.n.mul(up_dir, cos_angle).mad(dir, -sin_angle);
        return TRUE;
    }
};

void stop_hands_and_sound()
{
    if (g_player_hud && g_player_hud->script_anim_part != u8(-1))
        g_player_hud->StopScriptAnim();
    if (s_snd._feedback())
        s_snd.stop();
}

} // namespace

bool xrr_wounded_view_can_start()
{
    return g_player_hud && g_player_hud->allow_script_anim();
}

void xrr_wounded_view_start(pcstr hud_section, u16 target_id, const Fvector& anchor)
{
    CActor* actor = g_actor;
    if (!actor || !g_player_hud || s_active) return;
    s_active = true;

    // The detector shares the left hand with the clip.
    if (CCustomDevice* dev = detector(actor))
        if (dev->GetState() != CHUDState::eHidden)
        {
            dev->ForceHide();
            s_hid_detector = true;
        }

    g_player_hud->script_anim_play(1, hud_section, XRR_RESCUE_HANDS_ANM, false, 1.f);
    s_hud_fov = READ_IF_EXISTS(pSettings, r_float, hud_section, "hud_fov", 0.f);

    if (!s_snd_loaded)
    {
        s_snd.create(XRR_RESCUE_SOUND, st_Effect, sg_SourceType);
        s_snd_loaded = true;
    }
    if (s_snd._handle())
        s_snd.play(nullptr, sm_2D);

    CAnimatorCamEffector* shake = xr_new<CAnimatorCamEffector>();
    shake->SetType(XRR_RESCUE_SHAKE_EFF);
    shake->SetCyclic(false);
    shake->Start(XRR_RESCUE_SHAKE_ANM);
    actor->Cameras().AddCamEffector(shake);

    // Added after the shake: relative effectors are push-fronted, so the zoom runs
    // first and the shake lands on the zoomed camera. A re-arm during the ease-out
    // keeps the live one, so the camera climbs back from where it is.
    s_tune         = read_tuning(hud_section);
    s_target_id    = target_id;
    s_anchor_local = anchor;
    // Without a target, an anchor at the gap aims straight ahead and pushes nothing.
    s_anchor_world.mad(Device.vCameraPosition, Device.vCameraDirection, s_tune.gap);
    track_anchor();
    if (!s_zoom_alive)
        actor->Cameras().AddCamEffector(xr_new<CXrrRescueZoom>());
}

void xrr_wounded_view_stop()
{
    if (!s_active) return;
    s_active = false;
    stop_hands_and_sound();

    CActor* actor = g_actor;
    if (actor)
        actor->Cameras().RemoveCamEffector(XRR_RESCUE_SHAKE_EFF);
    // After the clip stops: allow_activation refuses the device while it runs.
    if (s_hid_detector && actor && actor->g_Alive())
        if (CCustomDevice* dev = detector(actor))
            if (dev->GetState() == CHUDState::eHidden)
                dev->ShowDevice(true);
    s_hid_detector = false;
}

void xrr_wounded_view_forget()
{
    stop_hands_and_sound();   // g_player_hud outlives the actor
    s_active       = false;
    s_hid_detector = false;
    s_zoom_alive   = false;
    s_target_id    = u16(-1);
    s_phase        = 0.f;
}

void xrr_wounded_view_release_sound()
{
    if (!s_snd_loaded) return;
    s_snd.destroy();
    s_snd_loaded = false;
}

float xrr_wounded_rescue_hud_fov(CActor* actor, float fov)
{
    if (s_phase <= 0.f || s_hud_fov <= 0.f || actor != g_actor) return fov;
    return fov + (s_hud_fov - fov) * smooth(s_phase);
}
