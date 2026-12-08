// The local player's radio interference: radiation, nearby electric anomalies and an
// emission, sampled four times a second by a stateless zone query, and the emission state
// latched from the EMISSION messages.
#include "stdafx.h"
#include "xrr_voice.h"
#include "xrr_voice_detail.h"

#include "../core/xrr_roles.h"
#include "../core/xrr_settings.h"
#include "xrr_mcm_sync.h"

#include "Level.h"
#include "Actor.h"
#include "ActorCondition.h"
#include "CustomZone.h"

namespace {

constexpr pcstr XRR_RULE_VOICE_INTERFERENCE = "options/xrrazom/xrr_session/voice_interference";

constexpr u32   PASS_PERIOD_MS = 250;
// Electric interference falls to nothing this far from the centre of an anomaly's nearest shape.
constexpr float ELECTRIC_REACH = 15.f;

xr_vector<CObject*> s_nearby;
u32   s_next_pass_ms = 0;
float s_level        = 0.f;
bool  s_surge        = false;
bool  s_psi_storm    = false;

// The ground term is on the HUD's radiation scale, the actor's radio_zone_max_power; zone power
// is divided by the same. GetNearest keeps zones whose bounding sphere reaches the query, so a
// radiation field around the player counts however far its centre is.
float zone_level(CActor& actor)
{
    CActorCondition& condition = actor.conditions();
    const float radiation_scale = condition.GetZoneMaxPower(ALife::infl_rad);
    const bool  scaled = radiation_scale > EPS;

    // In a vehicle the actor's movement character is destroyed and its material index is stale.
    float radiation = 0.f;
    if (scaled && !actor.AlreadyDie() && !actor.Holder())
        radiation = condition.GetInjuriousMaterialDamage() / radiation_scale;

    float electric = 0.f;
    const Fvector position = actor.Position();
    Level().ObjectSpace.GetNearest(s_nearby, position, ELECTRIC_REACH, nullptr);
    for (CObject* object : s_nearby)
    {
        CCustomZone* zone = object->cast_custom_zone();
        if (!zone || zone->getDestroy() || !zone->IsEnabled() || !zone->CFORM()) continue;
        const ALife::EHitType hit_type = zone->GetHitType();
        if (hit_type != ALife::eHitTypeShock && (hit_type != ALife::eHitTypeRadiation || !scaled)) continue;

        float distance = 0.f;
        float radius   = 0.f;
        zone->CalcDistanceTo(position, distance, radius);
        if (hit_type == ALife::eHitTypeShock)
            electric = _max(electric, 1.f - distance / ELECTRIC_REACH);
        else
            radiation = _max(radiation, zone->Power(distance, radius) / radiation_scale);
    }
    s_nearby.clear();

    float level = _max(radiation, electric);
    clamp(level, 0.f, 1.f);
    return level;
}

} // namespace

void xrr_voice_interference_tick()
{
    const u32 now = Device.dwTimeContinual;
    if (s32(now - s_next_pass_ms) < 0) return;
    s_next_pass_ms = now + PASS_PERIOD_MS;

    s_level = 0.f;
    if (!xrr_voice_interference()) return;
    if (s_surge || s_psi_storm)
    {
        s_level = 1.f;
        return;
    }
    CActor* actor = g_pGameLevel ? Actor() : nullptr;
    if (actor && !actor->getDestroy())
        s_level = zone_level(*actor);
}

void xrr_voice_interference_end_session()
{
    s_nearby.clear();
    s_next_pass_ms = 0;
    s_level        = 0.f;
    s_surge        = false;
    s_psi_storm    = false;
}

float xrr_voice_own_interference() { return xrr_voice_interference() ? s_level : 0.f; }

void xrr_voice_set_emission(bool psi_storm, bool active)
{
    (psi_storm ? s_psi_storm : s_surge) = active;
}

bool xrr_voice_interference()
{
    if (xrr_peer() && XrrMcmSync::overlay_tag(XRR_RULE_VOICE_INTERFERENCE) >= 0)
        return XrrMcmSync::overlay_bool(XRR_RULE_VOICE_INTERFERENCE);
    return xrr_setting(XRR_SET_VOICE_INTERFERENCE);
}
