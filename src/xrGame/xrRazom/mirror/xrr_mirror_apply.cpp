#include "stdafx.h"
#include "pch_script.h"
#include "xrr_mirror_apply.h"
#include "xrr_mirror_helpers.h"
#include "../player/xrr_player_lean.h"
#include "../ai/xrr_ai_flags.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_engine_bridge.h"

// Per-tick diagnostic for mirror NPC state apply.  Off by default — flip to
// true for surgical debugging only (writes thousands of lines per minute
// per active monster).  Block at apply_monster_flags() guards on this flag.
static const bool XRR_TRACE_MONSTER_APPLY = false;

namespace {
    std::unordered_map<u16, u8>  s_last_ability;
    std::unordered_map<u16, u32> s_shield_particle_time;
}

void xrr_clear_monster_ability_state()
{
    s_last_ability.clear();
    s_shield_particle_time.clear();
}

void xrr_erase_monster_ability_state(u16 client_id)
{
    s_last_ability.erase(client_id);
    s_shield_particle_time.erase(client_id);
}
#include "CustomMonster.h"
#include "ai/stalker/ai_stalker.h"
#include "ai/stalker/ai_stalker_impl.h"
#include "stalker_movement_manager_smart_cover.h"
#include "stalker_animation_manager.h"
#include "stalker_animation_pair.h"
#include "Inventory.h"
#include "InventoryOwner.h"
#include "Weapon.h"
#include "WeaponMagazined.h"
#include "WeaponKnife.h"
#include "Missile.h"
#include "xr_level_controller.h"
#include "Actor.h"                    // Actor() — XRR_AIM_TARGET_SELF resolve
#include "../xrServerEntities/inventory_space.h"
#include "Level.h"
#include "ai_space.h"                 // ai().get_alife() — reposition offline mirror CSEs
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife.h"   // CSE_Abstract::o_Position
#include "ai_monster_space.h"
#include "ai/monsters/basemonster/base_monster.h"
#include "ai/monsters/control_animation_base.h"
#include "ai/monsters/control_manager_custom.h"
#include "ai/monsters/control_threaten.h"
#include "ai/monsters/bloodsucker/bloodsucker.h"
#include "ai/monsters/burer/burer.h"
#include "ai/monsters/controller/controller.h"
#include "ai/monsters/controller/controller_psy_hit.h"
#include "ai/monsters/poltergeist/poltergeist.h"
#include "../Include/xrRender/KinematicsAnimated.h"
#include "../Include/xrRender/animation_motion.h"
#include "../sync/xrr_mirror_map.h"
#include "../sync/xrr_sync_uid.h"   // xrr_uid_for_host_id (monster control-edge send)
#include "../core/xrr_buf.h"
#include <cstring>
#include <unordered_map>

using namespace MonsterSpace;

// Max entries kept in peer mirror's NET deque. Sized for player sync at
// 50 Hz with the receiver-side speed-derive in CAI_Stalker::UpdateCL using
// up to 5 samples for its velocity window — 12 leaves headroom for bursts
// between CCustomMonster::shedule_Update prune ticks.
static const u32 NET_DEQUE_MAX = 12;

// -----------------------------------------------------------------------------
// Helper: Decode body state from flags
// -----------------------------------------------------------------------------
static EBodyState decode_body_state(u8 flags)
{
    return (flags & FLAG_CROUCH) ? eBodyStateCrouch : eBodyStateStand;
}

// -----------------------------------------------------------------------------
// Helper: Decode mental state from flags bits
// -----------------------------------------------------------------------------
static EMentalState decode_mental_state(u8 flags)
{
    u8 mental_bits = flags & (FLAG_MENTAL_LO | FLAG_MENTAL_HI);
    if (mental_bits == FLAG_MENTAL_LO) return eMentalStateDanger;
    if (mental_bits == FLAG_MENTAL_HI) return eMentalStatePanic;
    return eMentalStateFree;
}

// -----------------------------------------------------------------------------
// Helper: Apply NET deque update for interpolation
// -----------------------------------------------------------------------------
void apply_net_update(CCustomMonster* mon, u16 mask,
    const Fvector& pos, float body_yaw, float torso_yaw, float torso_pitch, float torso_roll, float health,
    u32 timestamp_ms)
{
    if ((mask & (AI_POS | AI_YAW | AI_AIM | PLAYER_LEAN)) && (mask & AI_POS || !mon->NET.empty()))
    {
        // Build the new sample. Fields not in mask fall back to NET.back()
        // when available, otherwise to the monster's current live state.
        // INVARIANT: NET must never be empty, even transiently —
        // CAI_Stalker::net_Export asserts !NET.empty() on the autosave thread.
        const bool has_prev = !mon->NET.empty();
        CCustomMonster::net_update N;
        N.dwTimeStamp   = timestamp_ms;
        N.p_pos         = (mask & AI_POS)    ? pos          : (has_prev ? mon->NET.back().p_pos          : mon->Position());
        N.o_model       = (mask & AI_YAW)    ? body_yaw     : (has_prev ? mon->NET.back().o_model        : 0.f);
        N.o_torso.yaw   = (mask & AI_AIM)    ? torso_yaw    : (has_prev ? mon->NET.back().o_torso.yaw    : 0.f);
        N.o_torso.pitch = (mask & AI_AIM)    ? torso_pitch  : (has_prev ? mon->NET.back().o_torso.pitch  : 0.f);
        N.o_torso.roll  = (mask & PLAYER_LEAN) ? torso_roll : (has_prev ? mon->NET.back().o_torso.roll   : 0.f);
        N.fHealth       = (mask & AI_HEALTH) ? health       : (has_prev ? mon->NET.back().fHealth        : mon->GetfHealth());

        // Discontinuity handling — three triggers:
        //   • fresh-proxy: deque holds only the two engine-seeded entries
        //     (CCustomMonster::net_Spawn pushes 2 same-position samples).
        //   • spatial jump: position delta > 1 m vs newest deque sample
        //     (scripted teleport, vehicle exit, level transition).
        //   • temporal jump: timestamp gap > 200 ms (peer was idle, no
        //     packets, then started moving).
        //
        // Spatial jumps SNAP (overwrite positions) so the proxy doesn't
        // visibly slide across meters. fresh-proxy and temporal jumps
        // COMPRESS timestamps so the engine bracket lerps smoothly from
        // the previously-rendered position to the new one over the compress
        // window. Crucially: never empty NET — CAI_Stalker::net_Export runs
        // on the autosave thread and asserts !empty(), so any transient
        // empty window is a crash race.
        static const float TELEPORT_THRESH_M    = 1.f;
        static const u32   TIME_GAP_THRESH_MS   = 200;
        // Match the engine's render-side lag = NET_Latency (50 ms) so the
        // oldest compressed entry sits at the current render pointer; bracket
        // selection succeeds at packet receipt and slide starts immediately.
        static const u32   COMPRESS_WINDOW_MS   = 110;
        const bool fresh_proxy = mon->NET.size() == 2
            && mon->NET[0].p_pos.distance_to(mon->NET[1].p_pos) < 0.001f;
        const bool spatial_jump = has_prev && (mask & AI_POS)
            && pos.distance_to(mon->NET.back().p_pos) > TELEPORT_THRESH_M;
        const bool temporal_jump = has_prev
            && timestamp_ms > mon->NET.back().dwTimeStamp + TIME_GAP_THRESH_MS;
        if (spatial_jump)
        {
            // Genuine teleport (scripted, vehicle, large position jump).
            // Overwrite all positions to N's so lerp endpoints are equal
            // and the proxy snaps immediately — sliding several meters
            // across the compress window would look unnatural.
            for (auto& entry : mon->NET)
            {
                const u32 ts_keep = entry.dwTimeStamp;
                entry = N;
                entry.dwTimeStamp = ts_keep;
            }
        }
        else if (fresh_proxy || temporal_jump)
        {
            // Compress timestamps into a short window before the new sample
            // so the engine lerps from previously-rendered position to the
            // new packet's position smoothly. Positions are kept; only ts
            // is rewritten (1-ms apart, monotonic).
            const u32 base_ts = (timestamp_ms > COMPRESS_WINDOW_MS)
                ? timestamp_ms - COMPRESS_WINDOW_MS : 0;
            const size_t n = mon->NET.size();
            for (size_t i = 0; i < n; ++i)
                mon->NET[i].dwTimeStamp = base_ts + static_cast<u32>(i);
        }

        if (!mon->NET.empty() && static_cast<u32>(mon->NET.size()) >= NET_DEQUE_MAX)
            mon->NET.pop_front();
        mon->NET.push_back(N);
    }
    else if ((mask & AI_HEALTH) && !mon->NET.empty())
    {
        mon->NET.back().fHealth = health;
    }
}

// -----------------------------------------------------------------------------
// Helper: Apply strapped mode to weapon
// -----------------------------------------------------------------------------
void apply_strapped_mode(CAI_Stalker* st, u8 flags, u8 /*slot*/, u16 /*client_id*/)
{
    CWeapon* w = smart_cast<CWeapon*>(st->inventory().ActiveItem());
    if (!w) return;
    // Only strappable weapons may sling — CObjectHandler::weapon_bones THROW3s on a
    // non-strappable weapon asked to attach to the back bones. A non-strappable
    // active weapon stays in hand (want_strap collapses to false).
    const bool want_strap = (flags & FLAG_STRAPPED) != 0 && w->can_be_strapped();
    w->strapped_mode(want_strap);
}

// -----------------------------------------------------------------------------
// Helper: replay `shells` bullet shots on a mirror stalker's active weapon.
// Sole driver of mirror bullet fire — fed by the reliable NPC_SHOTS channel
// (host's per-shell CWeaponMagazined::OnShot). OnShot → PlayAnimShoot runs per
// shell, matching vanilla. Purely visual: mirror bullets deal no damage
// (SendHitAllowed guard) — damage to the peer travels on the authoritative
// NPC_HIT_PEER channel.
//
// The engine's state_Fire fires AT MOST ONE shell per frame (the loop sets
// fShotTimeCounter positive on its first iteration, breaking its own `< 0`
// guard), paced by the weapon's fOneShotTime. Reliable NPC_SHOTS preserves the
// exact shell COUNT and order but not the per-frame TIMING — arrivals bunch
// under network jitter. INVARIANT: never restart an in-flight burst (a
// CMD_STOP + SetQueueSize(N) reset drops queued-but-unemitted shells); extend
// the queue instead — state_Fire keeps firing at the weapon's own rate until
// it catches up, then idles.
//
// Shared by mirror NPCs (NPC_SHOTS), player proxies AND actor-class peer
// avatars (ACTOR_SHOTS) — CInventoryOwner covers everything used, and for an
// avatar the vanilla non-control-actor gate in SendHitAllowed keeps the replay
// bullets damage-free just like the mirror-NPC gate does for stalkers. One
// source of truth (declared in xrr_mirror_helpers.h).
// -----------------------------------------------------------------------------
void fire_mirror_shells(XrrNetManager* mgr, CInventoryOwner* st, u8 shells)
{
    if (shells == 0) return;
    CWeaponMagazined* w = smart_cast<CWeaponMagazined*>(st->inventory().ActiveItem());
    if (!w) return;  // knife / missile / no weapon — those never emit OnShot on the host

    // Underbarrel GL rides this same channel, no special case: gl_mode
    // (PLAYER_EQUIPPED) put the dummy's weapon in grenade mode, the refill
    // below fills the (swapped-in) GL magazine + re-attaches the rocket, and
    // Action(kWPN_FIRE) resolves to a REAL local LaunchGrenade — the grenade
    // flies and explodes here, damage-gated at CExplosive::Explode by the
    // mirror-initiator gates (frag suppression + target-aware blast).

    // Force the magazine to full each shell: the GOAP reload top-up is dead on
    // mirrors and state_Fire halts on an empty magazine, so a backlog built up by
    // bunched arrivals could otherwise run the mag dry mid-replay and drop shots.
    // Mirror ammo is cosmetic (no damage, not shown), so over-topping is free.
    mgr->mirrors().refill_weapon(st, /*force=*/true);

    if (w->IsWorking())
    {
        // Mid-burst: extend the queue so state_Fire keeps firing toward the new
        // total instead of restarting (which would drop un-emitted queued shells).
        w->SetQueueSize(w->GetQueueSize() + static_cast<int>(shells));
    }
    else
    {
        // Fresh burst. Clear a leftover puppet reload first (FireStart bails on
        // eReload). CMD_START → switch2_Fire resets the shot counter to 0.
        if (w->GetState() == CWeapon::eReload)
            w->SetState(CWeapon::eIdle);
        st->inventory().Action(kWPN_FIRE, CMD_STOP);
        w->ForceReadyToFire();
        w->SetQueueSize(static_cast<int>(shells));
        st->inventory().Action(kWPN_FIRE, CMD_START);
    }
}

// One source of truth for both call sites that used to smart_cast<CProxyStalker*>
// (xrr_ai_broadcast.cpp's scope tier, xrr_net_manager.cpp's crow-bubble extension).
// A class-agnostic CInventoryOwner read covers CProxyStalker AND CXrrPeerAvatar
// identically, so this isn't a proxy/avatar dispatch — it's a simplification.
bool xrr_dummy_is_scoped(CObject* dummy)
{
    auto* iown = smart_cast<CInventoryOwner*>(dummy);
    if (!iown) return false;
    auto* w = smart_cast<CWeapon*>(iown->inventory().ActiveItem());
    return w && w->IsZoomed();
}

// -----------------------------------------------------------------------------
// Helper: Apply firing-related edge state for NPC mirrors.
//
// Bullet fire no longer originates here — the host's per-shell OnShot feeds the
// reliable NPC_SHOTS channel and fire_mirror_shells replays the exact count (one
// source of truth, supersedes the FLAG_FIRING/shot_delta/rising-credit model).
// This handles the two cases NPC_SHOTS can't:
//   • Knife: melee stabs emit no OnShot on the host, so drive them off the
//     FLAG_FIRING edge directly.
//   • Reload: puppet the eReload state on the FLAG_RELOAD edge (raw SetState so
//     the weapon's autonomous reload machine never runs and finishes early) and
//     refill the magazine to mirror the host's GOAP reload top-up.
// -----------------------------------------------------------------------------
void apply_firing_state(XrrNetManager* mgr, CAI_Stalker* st, u8 flags, u16 client_id)
{
    auto& last_flags = mgr->mirrors().last_flags();

    u8 prev_flags = last_flags.count(client_id) ? last_flags[client_id] : 0;
    bool was_firing = (prev_flags & FLAG_FIRING) != 0;
    bool now_firing = (flags & FLAG_FIRING) != 0;

    // Knife: discrete stabs have no magazine and no OnShot, so the FLAG_FIRING
    // edge is the only signal we get.
    if (CWeaponKnife* knife = smart_cast<CWeaponKnife*>(st->inventory().ActiveItem()))
    {
        if (!was_firing && now_firing)
        {
            mgr->mirrors().refill_weapon(st);
            st->inventory().Action(kWPN_FIRE, CMD_START);
        }
        else if (was_firing && !now_firing)
        {
            u32 s = knife->GetState();
            if (s == CWeapon::eFire || s == CWeapon::eFire2)
                knife->SwitchState(CWeapon::eIdle);
        }
    }

    bool was_reloading = (prev_flags & FLAG_RELOAD) != 0;
    bool now_reloading = (flags & FLAG_RELOAD) != 0;
    if (!was_reloading && now_reloading)
    {
        if (CMissile* m = smart_cast<CMissile*>(st->inventory().ActiveItem()))
        {
            u32 cur = m->GetState();
            if (cur != CMissile::eIdle)
                m->OnStateSwitch(CMissile::eIdle, cur);
            m->OnStateSwitch(CMissile::eThrowStart, CMissile::eIdle);
            st->animation().torso().make_inactual();
        }
        else
        {
            // Puppet the reload state (raw SetState — see apply_weapon_state_sync)
            // so the weapon's autonomous reload machine doesn't run and finish
            // early. The torso selector animates from this state; the host's
            // substate stream advances the phases in lockstep.
            if (CWeapon* rw = smart_cast<CWeapon*>(st->inventory().ActiveItem()))
            {
                rw->SetState(CWeapon::eReload);
                rw->SetReloadState(CWeapon::eSubstateReloadBegin);
            }
            // Host just started a reload — on the host this refills the magazine (and,
            // with infinite_ammo, tops the ammo box via try_advance_ammo in the GOAP
            // reload action). That planner is dead on the mirror, so mirror its effect
            // directly: force the magazine to full. The host can never fire more than one
            // magazine per burst (reloading drops IsWorking() → FLAG_FIRING breaks), so a
            // full mag entering each burst guarantees the mirror can't run dry first.
            mgr->mirrors().refill_weapon(st, true);
        }
    }
    else if (was_reloading && !now_reloading)
    {
        if (CMissile* m = smart_cast<CMissile*>(st->inventory().ActiveItem()))
        {
            u32 ms = m->GetState();
            if (ms == CMissile::eReady || ms == CMissile::eThrowStart)
            {
                m->OnStateSwitch(CMissile::eIdle, ms);
                st->animation().torso().make_inactual();
            }
        }
        else
        {
            // End the puppet reload — drop straight back to idle so the torso
            // selector leaves the reload phase. No kWPN_RELOAD was ever issued
            // (we set the state raw), so this is a raw reset, not a CMD_STOP.
            // Guard on eReload: an NPC_SHOTS replay (fire_mirror_shells) may have cut
            // the reload and put the weapon in eFire just before this falling edge
            // applied — don't stomp the shot back to idle.
            if (CWeapon* rw = smart_cast<CWeapon*>(st->inventory().ActiveItem()))
                if (rw->GetState() == CWeapon::eReload)
                    rw->SetState(CWeapon::eIdle);
        }
    }

    last_flags[client_id] = flags;
}

// -----------------------------------------------------------------------------
// Helper: Apply stalker flags (body/movement/mental state, strap, firing)
// -----------------------------------------------------------------------------
void apply_stalker_flags(XrrNetManager* mgr, CAI_Stalker* st, u8 flags, u8 slot, u8 vtier, u16 client_id)
{
    EBodyState body = decode_body_state(flags);
    EMentalState mental = decode_mental_state(flags);

    // Unpack airborne state from vtier upper bits (bits 2-3).
    u8 airborne = (vtier >> 2) & 0x03;
    st->animation().set_mirror_airborne(airborne);

    // Use host-side vtier (bits 0-1) for movement type.
    {
        u8 move_tier = vtier & 0x03;
        EMovementType mt = (move_tier == 0) ? eMovementTypeStand :
                           (move_tier == 1) ? eMovementTypeWalk  :
                                              eMovementTypeRun;
        st->movement().set_movement_type(mt);
    }

    auto& last_body   = mgr->mirrors().last_body_state();
    auto& last_mental = mgr->mirrors().last_mental_state();

    auto body_it = last_body.find(client_id);
    if (body_it == last_body.end() || body_it->second != static_cast<u8>(body))
    {
        st->movement().set_body_state(body);
        last_body[client_id] = static_cast<u8>(body);
    }

    // Guard Free+Crouch (invalid combination)
    const bool ms_valid = !(mental == eMentalStateFree && body == eBodyStateCrouch);
    auto ms_it = last_mental.find(client_id);
    if (ms_valid && (ms_it == last_mental.end()
                     || ms_it->second != static_cast<u8>(mental)))
    {
        st->movement().set_mental_state(mental);
        last_mental[client_id] = static_cast<u8>(mental);
    }

    // Apply strapped mode
    apply_strapped_mode(st, flags, slot, client_id);

    // Apply knife / reload edge state (bullet fire is NPC_SHOTS, not here)
    apply_firing_state(mgr, st, flags, client_id);
}

// -----------------------------------------------------------------------------
// Helper: Apply bloodsucker visibility state changes
// -----------------------------------------------------------------------------
static void apply_monster_visibility(CBaseMonster* bm, u8 prev_flags, u8 flags)
{
    static const u8 VIS_MASK = FLAG_MONSTER_VIS_PARTIAL | FLAG_MONSTER_VIS_NONE;
    u8 prev_vis = prev_flags & VIS_MASK;
    u8 now_vis  = flags      & VIS_MASK;
    if (prev_vis == now_vis) return;

    if (auto* bs = smart_cast<CAI_Bloodsucker*>(bm))
    {
        if (now_vis & FLAG_MONSTER_VIS_NONE)
            bs->force_visibility_state(CAI_Bloodsucker::no_visibility);
        else if (now_vis & FLAG_MONSTER_VIS_PARTIAL)
            bs->force_visibility_state(CAI_Bloodsucker::partial_visibility);
        else
            bs->force_visibility_state(CAI_Bloodsucker::full_visibility);
    }
}

// -----------------------------------------------------------------------------
// Helper: Apply monster jump state machine.
// Returns true if jump is active (caller should skip remaining processing).
// -----------------------------------------------------------------------------
static bool apply_monster_jump(CBaseMonster* /*bm*/, u8 /*prev_flags*/, u8 flags)
{
    // Mirror jump activation + grounding both happen out-of-band via reliable
    // MONSTER_CONTROL_EDGE (MCE_JUMP_BEGIN and MCE_JUMP_GROUND).  This function
    // only reports whether a jump is currently active so the caller can skip
    // locomotion sync (which would visually compete with the jump cycle).
    return (flags & FLAG_MONSTER_JUMP) != 0;
}

// -----------------------------------------------------------------------------
// Helper: Apply special ability animations (shield, gravi, psy, etc.).
// Returns true if an ability is active (caller should skip locomotion).
// -----------------------------------------------------------------------------
static bool apply_monster_ability(CBaseMonster* bm, u8 ability, u8 prev_ability,
                                  u16 client_id)
{
    // Shield particle end edge
    if (prev_ability == MA_BURER_SHIELD && ability != MA_BURER_SHIELD)
    {
        if (auto* burer = smart_cast<CBurer*>(bm))
        {
            if (burer->m_shield_keep_particle)
                burer->CParticlesPlayer::StopParticles(
                    burer->m_shield_keep_particle, BI_NONE, true);
        }
        s_shield_particle_time.erase(client_id);
    }

    if (ability == MA_NONE) return false;

    switch (ability)
    {
    case MA_BURER_SHIELD:
    {
        bm->anim().set_override_animation(eAnimShieldContinue);
        if (auto* burer = smart_cast<CBurer*>(bm))
        {
            if (burer->m_shield_keep_particle)
            {
                u32 now = Device.dwTimeGlobal;
                u32& last = s_shield_particle_time[client_id];
                if (prev_ability != MA_BURER_SHIELD || now >= last + burer->m_shield_keep_particle_period)
                {
                    burer->CParticlesPlayer::StartParticles(
                        burer->m_shield_keep_particle,
                        Fvector().set(0.f, 1.f, 0.f),
                        burer->ID(), -1, true);
                    last = now;
                }
            }
        }
        break;
    }
    case MA_BURER_GRAVI_PREP:
        bm->anim().set_override_animation(eAnimGraviPrepare);
        break;
    case MA_BURER_GRAVI_FIRE:
        bm->anim().set_override_animation(eAnimGraviFire);
        break;
    case MA_BURER_ANTIAIM:
        bm->anim().set_override_animation(eAnimAntiAimAbility);
        break;
    case MA_THREATEN_ANIM:
        // Direct SetCurAnim(eAnimThreaten) by bloodsucker/dog/pseudodog/flesh
        // (separate path from CControlThreaten — that com is handled via
        // MONSTER_CONTROL_EDGE / MCE_THREATEN_* since 2026-05-26).
        bm->anim().set_override_animation(eAnimThreaten);
        break;
    case MA_ATTACK_ON_RUN_L:
        bm->anim().set_override_animation(eAnimAttackOnRunLeft);
        break;
    case MA_ATTACK_ON_RUN_R:
        bm->anim().set_override_animation(eAnimAttackOnRunRight);
        break;
    case MA_BLOODSUCKER_VAMPIRE:
        bm->anim().set_override_animation(eAnimCapturePrepare, 1);
        break;
    // MA_CONTROLLER_PSY_*, MA_RUN_ATTACK, MA_ROTATION_JUMP_L/R and
    // MA_GIGANT_STOMP have no cases here: those control-state visuals sync via
    // MONSTER_CONTROL_EDGE (see xrr_handle_monster_control_edge below). Enum
    // values retained in xrr_ai_flags.h for wire-format compat.
    case MA_POLTER_FLAME:
        break;
    case MA_BURER_TELE:
        bm->anim().set_override_animation(eAnimTelekinesis, 1);
        break;
    case MA_POLTER_TELE:
        break;
    default:
        break;
    }
    return true;
}

// -----------------------------------------------------------------------------
// Helper: Apply locomotion by feeding vanilla SelectAnimation its real inputs.
// Wire format (packed by extract_monster_state in xrr_ai_broadcast.cpp):
//   bits 0-3 : m_tAction (0x0F = ACT_NONE)
//   bits 4-5 : turn state (0=none, 1=run-turn-L, 2=run-turn-R, 3=stand-turn)
//   bit  6   : stand-turn right (only when turn state == 3)
//   bit  7   : reserved
//
// Always runs (even during jumps / abilities). The fields written here are
// pure data that vanilla SelectAnimation reads if/when it runs. The jump
// state machine reads ctrl_data->global.motion directly, separate from
// cur_anim_info, so writing locomotion fields can't affect the jump anim.
//
// Override clearing is gated: ability handlers (Burer shield, Controller
// psy, etc.) legitimately set m_override_animation and must not be stomped.
// -----------------------------------------------------------------------------
static void apply_monster_locomotion(CBaseMonster* bm, u8 /*flags*/, u8 vtier,
                                     bool clear_override)
{
    const u8 act_bits = vtier & 0x0F;
    const u8 ts       = (vtier >> 4) & 0x03;
    const bool sr     = ((vtier >> 6) & 0x01) != 0;

    // 0x0F is the wire sentinel for ACT_NONE on the host. ACT_NONE has no
    // entry in m_tMotions, so feeding it to SelectAnimation would crash —
    // fall back to ACT_STAND_IDLE on the mirror.
    bm->anim().m_tAction =
        (act_bits == 0x0F) ? ACT_STAND_IDLE : static_cast<EAction>(act_bits);
    bm->m_bRunTurnLeft   = (ts == 1);
    bm->m_bRunTurnRight  = (ts == 2);

    // Stand-turn intent: vanilla CControlAnimationBase::SetTurnAnimation()
    // is mirror-aware and reads this field. Writing it once here and re-asserting
    // each AI_FLAGS tick gives us the same persistence as m_bRunTurnLeft/Right —
    // vanilla SelectAnimation re-runs SetTurnAnimation every tick and the synced
    // intent re-applies the stand-turn anim until host clears it.
    bm->xrr_turn_sync = (ts == 3) ? (sr ? 2u : 1u) : 0u;

    if (clear_override)
        xrr_force_clear_override_animation(bm);
}

// -----------------------------------------------------------------------------
// Apply monster flags — dispatches to per-concern helpers
// -----------------------------------------------------------------------------
static void apply_monster_flags(XrrNetManager* mgr, CBaseMonster* bm, u8 flags,
                                 u8 ability, u8 vtier, u16 client_id)
{
    auto& lf = mgr->mirrors().last_flags();
    u8 prev = lf.count(client_id) ? lf[client_id] : 0;
    lf[client_id] = flags;

    if (XRR_TRACE_MONSTER_APPLY)
    {
        EMotionAnim before   = bm->anim().GetCurAnim();
        EMotionAnim ovr      = bm->anim().get_override_animation();
        const u8    act_bits = vtier & 0x0F;
        const u8    ts       = (vtier >> 4) & 0x03;
        const u8    sr       = (vtier >> 6) & 0x01;

        // Edge-trigger per client_id on turn-state changes — keeps the trace
        // useful for diagnosing head-tilt/stand-turn issues without spamming
        // a line per AI_FLAGS apply tick per mirror.
        static std::unordered_map<u16, u8> s_last_ts;
        const u8 prev_ts = s_last_ts.count(client_id) ? s_last_ts[client_id] : 0;
        const bool ts_changed = (ts != prev_ts);
        if (ts_changed) s_last_ts[client_id] = ts;

        const bool now_jump = (flags & FLAG_MONSTER_JUMP) != 0;
        if (ts != 0 || ts_changed || ability != MA_NONE || now_jump)
        {
            Msg("[xrRazom][monster-apply] [%s] id=%u flags=0x%02x vtier=0x%02x "
                "(act=%u ts=%u sr=%u) ability=%u cur_anim=%d override=%d "
                "m_state_atk=%d jump=%d runturn=%d/%d",
                bm->cNameSect().c_str(), (unsigned)client_id, (unsigned)flags,
                (unsigned)vtier, (unsigned)act_bits, (unsigned)ts, (unsigned)sr,
                (unsigned)ability, (int)before, (int)ovr,
                (int)bm->anim().is_attacking(), now_jump ? 1 : 0,
                (int)bm->m_bRunTurnLeft, (int)bm->m_bRunTurnRight);
        }
    }

    apply_monster_visibility(bm, prev, flags);

    // Jump and ability handlers drive the *visible* anim through their own
    // channels (jump state machine writes ctrl_data->global directly; abilities
    // set m_override_animation). But we still need to keep the locomotion
    // fields (m_tAction, m_bRunTurn*, xrr_turn_sync) current so that when those
    // handlers stop, SelectAnimation has fresh inputs to work with — otherwise
    // the post-jump frame uses stale data captured before the jump started.
    apply_monster_jump(bm, prev, flags);

    u8 prev_ability = s_last_ability.count(client_id) ? s_last_ability[client_id] : MA_NONE;
    s_last_ability[client_id] = ability;

    const bool in_ability = apply_monster_ability(bm, ability, prev_ability, client_id);

    // Always update locomotion data. Clear override only when no ability is
    // governing the visible anim — otherwise we'd stomp legitimate overrides
    // (Burer shield, Controller psy, Burer telekinesis, etc.).
    apply_monster_locomotion(bm, flags, vtier, /*clear_override=*/ !in_ability);
}

// -----------------------------------------------------------------------------
// Helper: resolve a wire sync-uid to the mirror's live local CObject.
// Shared scaffold of every reliable mirror-edge handler: uid → client_id via
// the registry (never-recycled, survives host-id reuse) → net_Find. Returns
// nullptr when the mirror isn't mapped or isn't online — callers drop the
// message (host is authoritative; the mirror catches up once it exists).
// -----------------------------------------------------------------------------
static CObject* xrr_resolve_mirror_obj(XrrNetManager* mgr, u32 sync_uid)
{
    if (!mgr || !g_pGameLevel) return nullptr;
    const u16 client_id = mgr->mirrors().client_id_by_uid(sync_uid);
    if (client_id == u16(-1)) return nullptr;
    return Level().Objects.net_Find(client_id);
}

// -----------------------------------------------------------------------------
// Reliable edge handler for STALKER_PLANNER_EDGE (host → all).  Drives the
// mirror's Layer 2 torso animation override (CStalkerAnimationManager::
// set_mirror_planner_state) within one RTT of the host's planner transition
// instead of one bulk-broadcast tick.  Replaces the polled AI_PLANNER_STATE
// bit (now deprecated, kept reserved for mid-version peers).
// Wire: u32 sync_uid, u8 planner_state.
// -----------------------------------------------------------------------------
void xrr_handle_stalker_planner_edge(XrrReader& rd)
{
    u32 sync_uid      = rd.r_u32();   // was u16 host_id; now never-recycled uid
    u8  planner_state = rd.r_u8();
    if (!rd.good()) return;

    CObject* obj = xrr_resolve_mirror_obj(XrrNetManager::get(), sync_uid);
    if (!obj) return;

    CAI_Stalker* st = smart_cast<CAI_Stalker*>(obj);
    if (!st) return;

    st->animation().set_mirror_planner_state(static_cast<u32>(planner_state));
}

// -----------------------------------------------------------------------------
// Helper: Apply weapon state machine sync (reload animations)
// -----------------------------------------------------------------------------
static void apply_weapon_state_sync(CCustomMonster* mon, u8 weapon_state, u8 weapon_substate)
{
    if (weapon_state == 0) return;  // eIdle — handled by the FLAG_RELOAD falling edge

    auto* st = smart_cast<CAI_Stalker*>(mon);
    if (!st) return;
    CWeapon* w = smart_cast<CWeapon*>(st->inventory().ActiveItem());
    if (!w) return;

    if (weapon_state == CWeapon::eReload)
    {
        // Puppet the reload purely for the stalker torso animation selector
        // (stalker_animation_torso.cpp reads GetState()/GetReloadState() each
        // frame to pick the open / repeated-add-cartridge / close phase). These
        // are raw writes — NOT SwitchState — so the weapon's own tri-state reload
        // machine never runs. That machine would otherwise advance via its HUD
        // motion callbacks and, on the force-filled mirror magazine, short-circuit
        // straight to "end" and drop the NPC to idle well before the host finishes
        // its multi-shell reload. Holding the host's substate keeps the mirror's
        // phases in lockstep with the host instead of racing ahead. (Side effect:
        // no per-shell reload SFX on the mirror — visual fidelity is the priority.)
        w->SetState(CWeapon::eReload);
        w->SetReloadState(weapon_substate);
    }
    else if (weapon_state != CWeapon::eIdle)
    {
        // Showing / hiding / switch — a one-shot transition is correct here.
        // Firing is driven separately by apply_firing_state (kWPN_FIRE).
        if (static_cast<u32>(w->GetState()) != static_cast<u32>(weapon_state))
            w->SwitchState(weapon_state);
    }
}

// -----------------------------------------------------------------------------
// Bridge: resolve a host_id to the local CObject* that represents it.
// Tries NPC mirror registry first, player dummy registry second, then identity
// fallback.  Returns nullptr if none resolves.
//
// Used by CAI_Stalker::UpdateCL's per-frame aim override to convert
// AI_AIM_TARGET host ids into live local objects for SetPointLookAngles.
// Does NOT log on failure (called per frame — spam-prone); a failed resolve
// silently falls back to wire angles at the caller.
//
// The receiving peer's OWN proxy resolves through none of the registries (the
// join bulk skips it — no mirror of self — and it is never registered locally),
// so the host substitutes XRR_AIM_TARGET_SELF per receiver in the bulk writer
// and step 0 below maps it to the local actor (doc-100 §9.3.1a).
// -----------------------------------------------------------------------------
CObject* xrr_resolve_aim_target(u16 host_id)
{
    if (host_id == 0xFFFF) return nullptr;

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !g_pGameLevel) return nullptr;

    // 0) SELF sentinel — the host says this NPC is aiming at THIS peer's avatar
    //    (per-receiver substitution in the bulk writer, see XRR_AIM_TARGET_SELF
    //    in xrr_net_rpc.h). The local actor IS that avatar on this side.
    if (host_id == XRR_AIM_TARGET_SELF)
        return Actor();

    // 1) NPC mirror registry — most aim targets are other NPCs the host is shooting.
    u16 cid = mgr->mirrors().client_id(host_id);
    if (cid != u16(-1))
        if (CObject* obj = Level().Objects.net_Find(cid))
            return obj;

    // 2) Player dummy registry — remote peer's avatar in 3+-player sessions.
    cid = mgr->player_dummy_client_id_from_host(host_id);
    if (cid != u16(-1))
        if (CObject* obj = Level().Objects.net_Find(cid))
            return obj;

    // 3) Identity fallback — covers all.spawn-resident squad NPCs the host
    //    didn't runtime-spawn (host_id == client_id on peer).
    return Level().Objects.net_Find(host_id);
}

// -----------------------------------------------------------------------------
// Main: Apply bulk NPC state updates from host
// -----------------------------------------------------------------------------
void xrr_apply_npc_state_bulk(lua_State* L, XrrReader& rd)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !g_pGameLevel) return;  // level gone (main-menu path) — discard

    [[maybe_unused]] u32 server_tick = rd.r_u32();
    u16 count = rd.r_u16();

    for (u16 i = 0; i < count; ++i)
    {
        u32 sync_uid = rd.r_u32();
        u16 mask     = rd.r_u16();

        // Read all present fields (must happen even if we can't apply them,
        // so the reader position advances correctly).
        Fvector pos       { 0.f, 0.f, 0.f };
        float   body_yaw  { 0.f };
        float   torso_yaw { 0.f }, torso_pitch { 0.f };
        float   health    { 0.f };
        u8      flags     { 0 }, slot { 0xFF }, vtier { 0 };
        u8      weapon_state { 0 }, weapon_substate { 0 };
        u8      invulnerable { 0 };
        u8      torch_on  { 0 };
        bool    has_torch { false };
        u16     aim_target_host_id { 0xFFFF };

        if (mask & AI_POS)   { pos.x = rd.r_f32(); pos.y = rd.r_f32(); pos.z = rd.r_f32(); }
        if (mask & AI_YAW)   { body_yaw = rd.r_f32(); }
        if (mask & AI_AIM)   { torso_yaw = rd.r_f32(); torso_pitch = rd.r_f32(); }
        if (mask & AI_HEALTH){ health = rd.r_f32(); }
        if (mask & AI_FLAGS)         { flags = rd.r_u8(); slot = rd.r_u8(); vtier = rd.r_u8(); }
        // AI_PLANNER_STATE deprecated — driven by reliable STALKER_PLANNER_EDGE now.
        // Bit shouldn't appear on the wire from a same-version host; nothing to skip.
        if (mask & AI_WEAPON_STATE)  { weapon_state = rd.r_u8(); weapon_substate = rd.r_u8(); }
        if (mask & AI_INVULN)        { invulnerable = rd.r_u8(); }
        if (mask & AI_TORCH)         { torch_on = rd.r_u8(); has_torch = true; }
        if (mask & AI_AIM_TARGET)    { aim_target_host_id = rd.r_u16(); }
        // PLAYER_SHOTS no longer rides this stream — NPC bullet fire moved to the
        // reliable NPC_SHOTS channel (xrr_apply_npc_shots). The host never sets the
        // bit on ALIFE_NPC_STATE_BULK now, so there is nothing to read here.

        // Resolve sync-uid → client_id (never-recycled; survives host-id reuse)
        u16 client_id = mgr->mirrors().client_id_by_uid(sync_uid);
        if (client_id == u16(-1)) continue;

        CObject* obj = Level().Objects.net_Find(client_id);
        if (!obj)
        {
            // The mirror exists but is OFFLINE on this peer — the peer's own a-life
            // switched its CObject out by distance (peer-autonomous model). The host
            // still streams this NPC's position to us (it's online on the host, near
            // some player), so keep the OFFLINE CSE positioned from that stream: when
            // the peer approaches, the engine onlines the mirror at the CORRECT spot
            // instead of a frozen one — this closes the missing-NPC-on-travel gap.
            //
            // POSITION ONLY — never push AI / anim / health / weapon state onto an
            // offline entity. That is the online↔offline data-separation invariant the
            // model requires; the net_Find result IS the online/offline tag here, so
            // the two paths can never cross.
            if (mask & AI_POS)
                if (const CALifeSimulator* ca = ai().get_alife())
                    if (CSE_Abstract* se = ca->objects().object(client_id, true))
                        se->o_Position = pos;
            continue;
        }

        CCustomMonster* mon = smart_cast<CCustomMonster*>(obj);
        if (!mon) continue;

        // Apply NET deque update for interpolation. AI broadcast is already 20 Hz
        // throttled at the sender, so receive-time stamping is acceptable here;
        // PLAYER_STATE uses an explicit translated send-time instead.
        // NPCs don't lean — pass roll=0; PLAYER_LEAN is never set in AI broadcast.
        apply_net_update(mon, mask, pos, body_yaw, torso_yaw, torso_pitch, 0.f, health,
                         Level().timeServer());

        // Keep the mirror TRANSFORM tracking the stream even when the engine has
        // the object dormant: UpdateCL (which applies the NET deque to the XFORM)
        // is skipped when processing_enabled() is false, so an off-camera mirror
        // would freeze at its spawn point while the deque advances. Push the
        // streamed position straight to the XFORM + spatial DB here in the apply
        // path (always runs), which also relocates the mirror back into
        // processing range; on-camera, UpdateCL overwrites this same-frame with
        // the smooth lerp — no jitter. Guarded like the engine's own
        // translate_over (alive + not anim-movement-controlled, which owns the XFORM).
        if ((mask & AI_POS) && mon->g_Alive() && !mon->animation_movement_controlled())
        {
            mon->XFORM().translate_over(pos);
            mon->spatial_move();

            // Poltergeist's visible distortion is a CParticlesObject re-anchored to
            // the body only in CPoltergeist::UpdateCL (ability()->update_frame()),
            // which is gated by processing_enabled(). An out-of-processing-range
            // mirror keeps tracking the host via the XFORM push above (body stays
            // ray-pickable) but the particle freezes — the only visible artifact,
            // since the poltergeist mesh is invisible. Re-anchor it here, in the
            // always-running apply path, so the distortion follows the streamed
            // body at packet rate regardless of UpdateCL gating. On-camera, UpdateCL
            // still runs and smooths it — both just SetXFORM the same transform.
            if (auto* polter = smart_cast<CPoltergeist*>(mon))
                polter->ability()->update_frame();
        }

        // Install upper-body bone callbacks so the mirror tilts its spine when
        // aiming in danger state instead of only rotating its head. Idempotent
        // and self-heals once kinematics is loaded; same callbacks used for
        // player dummies (lean is always 0 here, only the danger-state pitch
        // contribution is used).
        xrr_install_player_lean(obj);

        // Apply health directly (for HUD indicators). Guard on g_Alive(): the
        // reliable NPC_DIED already ran Die() → SetfHealth(-1) and built the
        // corpse, but THIS bulk packet is unreliable, and a copy captured
        // pre-death (positive health) can arrive AFTER it. Unguarded,
        // SetfHealth(health) writes that stale value back — g_Alive() is just
        // GetfHealth()>0, so the visually-dead ragdoll reports alive again. The
        // host has already pruned this NPC from the broadcast set, so nothing
        // ever corrects it (e.g. a dead karlik keeps reading alive() and so its
        // peer-side phantom spawner never stops). Host death is final; never
        // raise a corpse's health. A genuinely-live mirror is g_Alive()==true
        // here, so its normal health stream is unaffected.
        if ((mask & AI_HEALTH) && mon->g_Alive())
            mon->SetfHealth(health);

        // Apply entity-specific flags
        if (mask & AI_FLAGS)
        {
            if (auto* st = smart_cast<CAI_Stalker*>(mon))
                apply_stalker_flags(mgr, st, flags, slot, vtier, client_id);
            else if (auto* bm = smart_cast<CBaseMonster*>(mon))
                // For monsters the wire "slot" byte carries the ability code
                // (monsters have no weapon slots) — see extract_monster_state.
                apply_monster_flags(mgr, bm, flags, /*ability=*/slot, vtier, client_id);
        }

        // Planner state now driven by reliable STALKER_PLANNER_EDGE
        // (xrr_handle_stalker_planner_edge above); no bulk-tick apply.

        // Apply weapon state machine sync
        if (mask & AI_WEAPON_STATE)
            apply_weapon_state_sync(mon, weapon_state, weapon_substate);

        // Apply invulnerability — propagates the host's authoritative flag so the
        // mirror tracks it exactly. set_invulnerable_direct bypasses the local setter,
        // which now blocks ALL local writes on mirrors (both directions) so the peer's
        // own stalker_generic.update_invulnerability can't fight this value.
        if (mask & AI_INVULN)
            mon->set_invulnerable_direct(invulnerable != 0);

        // AI_AIM_TARGET — cache the host's sight-action target on the mirror
        // stalker.  Per-frame head-angle override happens in CAI_Stalker::UpdateCL
        // via xrr_resolve_aim_target (see xrr_engine_bridge.h).
        if ((mask & AI_AIM_TARGET) != 0)
        {
            if (auto* st = smart_cast<CAI_Stalker*>(mon))
                st->m_xrr_aim_target_host_id = aim_target_host_id;
        }

        // AI_TORCH — head-torch on/off. NPCs carry no default torch; sr_light creates
        // device_torch on the host at night, so the mirror owns it through the registry:
        // ensure_torch does Slot + enable(true) + Switch (the enable(true) bone-binds the
        // torch so UpdateCL positions the dynamic-light CONE at the head — the missing
        // piece that left the inventory-snapshot torch glowing but coneless). release_torch
        // removes it on the off edge so no dark gadget lingers by day. Sole owner of the
        // mirror NPC torch — device_torch is excluded from the inventory snapshot
        // (xrr_npc_inventory.cpp) so there's never a second, unattached one.
        if (has_torch && smart_cast<CAI_Stalker*>(mon))
        {
            if (torch_on) mgr->mirrors().ensure_torch(client_id, "device_torch", true);
            else          mgr->mirrors().release_torch(client_id);
        }
    }
}

// -----------------------------------------------------------------------------
// Apply host-owned NPC weapon fire (NPC_SHOTS). Reliable, host→all, per-tick
// coalesced. Sole driver of mirror bullet fire — replaces the lossy shot_delta
// sampling that rode the unreliable, view-gated ALIFE_NPC_STATE_BULK.
// Wire: u16 count, count × { u32 sync_uid, u8 shells }.
// -----------------------------------------------------------------------------
void xrr_apply_npc_shots(XrrReader& rd)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !g_pGameLevel) return;

    u16 count = rd.r_u16();
    for (u16 i = 0; i < count; ++i)
    {
        u32 sync_uid = rd.r_u32();
        u8  shells   = rd.r_u8();
        if (!rd.good()) return;

        // Mirror not spawned yet (unmapped) → drop. Host is authoritative; a
        // missed shell is purely cosmetic and the mirror catches up on the next
        // burst once it exists.
        CObject* obj = xrr_resolve_mirror_obj(mgr, sync_uid);
        if (!obj) continue;

        CAI_Stalker* st = smart_cast<CAI_Stalker*>(obj);
        if (!st || !st->g_Alive()) continue;

        fire_mirror_shells(mgr, st, shells);
    }
}

// -----------------------------------------------------------------------------
// Apply script animation to mirror NPC
// -----------------------------------------------------------------------------
void xrr_apply_npc_script_anim(XrrReader& rd)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !g_pGameLevel) return;

    u32 sync_uid = rd.r_u32();
    u8  flags    = rd.r_u8();
    u8  name_len = rd.r_u8();

    char anim_name[256] = {};
    if (name_len > 0) rd.r_raw(anim_name, name_len);

    CObject* obj = xrr_resolve_mirror_obj(mgr, sync_uid);
    if (!obj) return;
    const u16 client_id = static_cast<u16>(obj->ID());

    CAI_Stalker* st = smart_cast<CAI_Stalker*>(obj);
    if (!st || !st->g_Alive()) return;

    auto* io = smart_cast<CInventoryOwner*>(st);
    const char* npc_name = io ? io->Name() : "";
    const bool trace = npc_name && std::strstr(npc_name, "Fanatic");

    // Handle clear sentinel (flags = 0xFF)
    if (flags == 0xFFu)
    {
        st->animation().clear_script_animations();
        if (trace)
            Msg("[xrRazom][AI-trace][PEER SCRIPT_ANIM clear %s id=%u]", npc_name, client_id);
        return;
    }

    // Prop attach/detach sentinels (0xFE = attach, 0xFD = detach).  `anim_name`
    // carries the prop's ltx section (guitar_a, vodka, anim_binoc, hand_radio).
    // Spawns a local cosmetic inventory item if missing, then drives
    // CAttachableItem::enable so the visual appears on the mirror's hand bone.
    if (flags == 0xFEu || flags == 0xFDu)
    {
        const bool attached = (flags == 0xFEu);
        extern bool g_xrr_trace_prop_sync;
        if (g_xrr_trace_prop_sync)
            Msg("[xrRazom][prop] PEER recv uid=%u client=%u sec=%s %s",
                sync_uid, (unsigned)client_id, anim_name,
                attached ? "ATTACH" : "DETACH");
        mgr->mirrors().ensure_prop(client_id, anim_name, attached);
        return;
    }

    const bool is_add_anim       = (flags & 0x01) != 0;
    const bool mix_in_or_hand    = (flags & 0x02) != 0;
    const bool use_movement_ctrl = (flags & 0x04) != 0;

    if (is_add_anim)
    {
        st->animation().add_script_animation(anim_name, mix_in_or_hand, use_movement_ctrl);
        if (trace)
            Msg("[xrRazom][AI-trace][PEER SCRIPT_ANIM add %s id=%u] anim=%s hand=%d move_ctrl=%d",
                npc_name, client_id, anim_name, (int)mix_in_or_hand, (int)use_movement_ctrl);
    }
    else
    {
        IKinematicsAnimated* sa = smart_cast<IKinematicsAnimated*>(st->Visual());
        if (sa)
        {
            MotionID m = sa->ID_Cycle_Safe(anim_name);
            if (m)
            {
                sa->PlayCycle(m, (BOOL)mix_in_or_hand);
                if (trace)
                    Msg("[xrRazom][AI-trace][PEER SCRIPT_ANIM play_cycle %s id=%u] anim=%s mix=%d",
                        npc_name, client_id, anim_name, (int)mix_in_or_hand);
            }
        }
    }
}

// ── Monster control-state edge (MONSTER_CONTROL_EDGE) ────────────────────────
// One sender + one handler for every rising/falling control-state edge on a
// mutant mirror.  Host detects the edge and broadcasts; peer resolves the
// mirror once, then drives the matching vanilla CControl* so the engine's own
// eventAnimationEnd plumbing runs the animation.  Action codes: MonsterControlEdge.

// Shared host→all sender.  The engine-bridge falling-edge senders below delegate
// here; xrr_ai_broadcast.cpp calls it directly for the rising edges.
void xrr_send_monster_control_edge(u16 host_id, u8 action, u8 arg)
{
    XrrNetManager* mgr = XrrNetManager::get();
    // Session gate (not just is_host): SOLO must not mint uid-map entries for
    // every mutant jump/psy/threaten edge (is_host() is true in solo).
    if (!mgr || !mgr->is_host() || !mgr->is_session_active()) return;
    XrrWriter w;
    w.w_u32(xrr_uid_for_host_id(host_id));   // was u16 host_id; uid is u32 (reader matches)
    w.w_u8(action);
    w.w_u8(arg);
    mgr->send_rpc_all(XrrMsgType::MONSTER_CONTROL_EDGE, w.buf);
}

// Engine-bridge falling-edge senders — signatures unchanged so the vanilla
// control chokepoints (CControlJump::grounding/stop, CControlRotationJump /
// CControllerPsyHit / CControlThreaten ::notify_end/deactivate) keep calling
// them verbatim.
void xrr_send_monster_jump_ground      (u16 id) { xrr_send_monster_control_edge(id, MCE_JUMP_GROUND); }
void xrr_send_monster_jump_end         (u16 id) { xrr_send_monster_control_edge(id, MCE_JUMP_END); }
void xrr_send_monster_rotation_jump_end(u16 id) { xrr_send_monster_control_edge(id, MCE_ROT_JUMP_END); }
void xrr_send_monster_psy_hit_end      (u16 id) { xrr_send_monster_control_edge(id, MCE_PSY_HIT_END); }
void xrr_send_monster_threaten_end     (u16 id) { xrr_send_monster_control_edge(id, MCE_THREATEN_END); }

// Peer-side replay.  Resolve the mirror once (MirrorRegistry sync-uid → client_id,
// same as ALIFE_NPC_STATE_BULK apply), then per-action smart_cast + capturer
// guard + the exact vanilla call the former nine xrr_handle_monster_* handlers
// used.  The capturer guard (jc owns eControlAnimation) protects every falling
// edge against double-fire and against arrival after a fresh BEGIN replaced
// state — a single miss only briefly parks the mirror until the next activation.
void xrr_handle_monster_control_edge(XrrReader& rd)
{
    const u32 sync_uid = rd.r_u32();   // was u16 host_id; now never-recycled uid
    const u8  action   = rd.r_u8();
    const u8  arg      = rd.r_u8();
    if (!rd.good()) return;

    CObject* obj = xrr_resolve_mirror_obj(XrrNetManager::get(), sync_uid);
    if (!obj) return;

    switch (action)
    {
    case MCE_JUMP_BEGIN:
    {
        CBaseMonster* bm = smart_cast<CBaseMonster*>(obj);
        if (!bm) return;
        // arg = entry_state = (cur << 4) | prev (4-bit EStateAnimJump each)
        bm->com_man().mirror_jump((arg >> 4) & 0x0F, arg & 0x0F);
        break;
    }
    case MCE_JUMP_GROUND:
    {
        CBaseMonster* bm = smart_cast<CBaseMonster*>(obj);
        if (!bm) return;
        auto* jc = bm->com_man().get_jump_control();
        if (!jc) return;
        if (bm->control().get_capturer(ControlCom::eControlAnimation) != jc) return;
        jc->grounding();
        break;
    }
    case MCE_JUMP_END:
    {
        CBaseMonster* bm = smart_cast<CBaseMonster*>(obj);
        if (!bm) return;
        auto* jc = bm->com_man().get_jump_control();
        if (!jc) return;
        if (bm->control().get_capturer(ControlCom::eControlAnimation) != jc) return;
        jc->stop();
        break;
    }
    case MCE_ROT_JUMP_BEGIN:
    {
        CBaseMonster* bm = smart_cast<CBaseMonster*>(obj);
        if (!bm) return;
        // arg flags: bit0 right_side, bit1 eStopAtOnce, bit2 eRotateOnce
        bm->com_man().mirror_rotation_jump(arg);
        break;
    }
    case MCE_ROT_JUMP_END:
    {
        CBaseMonster* bm = smart_cast<CBaseMonster*>(obj);
        if (!bm) return;
        auto* jc_rot = bm->com_man().get_rotation_jump_control();
        if (!jc_rot) return;
        if (bm->control().get_capturer(ControlCom::eControlAnimation) != jc_rot) return;
        jc_rot->notify_end();
        break;
    }
    case MCE_PSY_HIT_BEGIN:
    {
        CController* ctrl = smart_cast<CController*>(obj);
        if (!ctrl || !ctrl->m_psy_hit) return;
        ctrl->m_psy_hit->mirror_activate();
        break;
    }
    case MCE_PSY_HIT_END:
    {
        CController* ctrl = smart_cast<CController*>(obj);
        if (!ctrl || !ctrl->m_psy_hit) return;
        if (ctrl->control().get_capturer(ControlCom::eControlAnimation) != ctrl->m_psy_hit) return;
        ctrl->control().deactivate(ctrl->m_psy_hit);
        break;
    }
    case MCE_THREATEN_BEGIN:
    {
        CBaseMonster* bm = smart_cast<CBaseMonster*>(obj);
        if (!bm) return;
        bm->com_man().mirror_threaten();
        break;
    }
    case MCE_THREATEN_END:
    {
        CBaseMonster* bm = smart_cast<CBaseMonster*>(obj);
        if (!bm) return;
        auto* jc_thr = bm->com_man().get_threaten_control();
        if (!jc_thr) return;
        if (bm->control().get_capturer(ControlCom::eControlAnimation) != jc_thr) return;
        jc_thr->notify_end();
        break;
    }
    default:
        Msg("[xrRazom][RPC] MONSTER_CONTROL_EDGE unknown action=%u", action);
        break;
    }
}
