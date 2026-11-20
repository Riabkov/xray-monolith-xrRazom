#include "stdafx.h"
#include "pch_script.h"
#include "xrr_mirror_apply.h"
#include "xrr_mirror_helpers.h"
#include "../ai/xrr_ai_flags.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_dispatch_ctx.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_perf_stats.h"
#include "../player/xrr_peer_proxy.h"

namespace {
    std::unordered_map<u16, u8>  s_last_ability;
    std::unordered_map<u16, u32> s_shield_particle_time;

    // Stamps are host_ms + offset + J, so dt is the host's send spacing, not jitter. The
    // offset tracks the fastest arrival (creeping 1 ms/s for drift); J, the recent lateness
    // plus a margin, lets a late sample land before the render time passes the last one.
    struct BulkTimeline
    {
        bool valid       { false };
        s64  offset_ms   { 0 };   // min-tracked (peer timeServer − host_ms)
        u32  last_tick   { 0 };   // wire-tick ordering guard (unreliable = reorderable)
        u32  last_creep  { 0 };   // peer time of the last +1 ms drift step
        s64  late_ms     { 0 };   // decaying max of raw − offset_ms
        s64  j_ms        { 0 };
        u32  last_slew   { 0 };   // peer time of the last J / late_ms step
    };
    BulkTimeline s_bulk_tl;
}

void xrr_clear_monster_ability_state()
{
    s_last_ability.clear();
    s_shield_particle_time.clear();
    s_bulk_tl = {};
}

void xrr_erase_monster_ability_state(u16 id)
{
    s_last_ability.erase(id);
    s_shield_particle_time.erase(id);
}
#include "CustomMonster.h"
#include "CharacterPhysicsSupport.h"
#include "PHMovementControl.h"
#include "../../../xrPhysics/PHCharacter.h"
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
#include "Actor.h"
#include "../xrServerEntities/inventory_space.h"
#include "Level.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife.h"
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
#include "ai/monsters/zombie/zombie.h"
#include "../Include/xrRender/KinematicsAnimated.h"
#include "../Include/xrRender/animation_motion.h"
#include "../core/xrr_buf.h"
#include <unordered_map>

using namespace MonsterSpace;

// The stalker mirror derives speed from the last two samples; the rest is headroom
// for bursts between shedule_Update prune ticks.
static const u32 NET_DEQUE_MAX = 12;

// The cap keeps apply_net_update's rebase base (stamp − COMPRESS_WINDOW_MS) behind the
// render time. J moves 1 ms per step: each step changes the dt between stamps, which
// the stalker's speed estimate and the ODE velocity read.
static const s64 XRR_MIRROR_J_MARGIN_MS = 16;   // one host frame
static const s64 XRR_MIRROR_J_MAX_MS    = 60;
static const u32 XRR_MIRROR_J_STEP_MS   = 100;
// The lateness term forgets faster than J slews, or one spike would pin J at the cap.
static const s64 XRR_MIRROR_LATE_DECAY_PER_STEP = 10;

static EBodyState decode_body_state(u8 flags)
{
    return (flags & FLAG_CROUCH) ? eBodyStateCrouch : eBodyStateStand;
}

static EMentalState decode_mental_state(u8 flags)
{
    u8 mental_bits = flags & (FLAG_MENTAL_LO | FLAG_MENTAL_HI);
    if (mental_bits == FLAG_MENTAL_LO) return eMentalStateDanger;
    if (mental_bits == FLAG_MENTAL_HI) return eMentalStatePanic;
    return eMentalStateFree;
}

void apply_net_update(CCustomMonster* mon, u16 mask,
    const Fvector& pos, float body_yaw, float torso_yaw, float torso_pitch, float health,
    u32 timestamp_ms)
{
    if ((mask & (AI_POS | AI_YAW | AI_AIM)) && (mask & AI_POS || !mon->NET.empty()))
    {
        // NET must never be empty, even transiently: CAI_Stalker::net_Export
        // asserts !NET.empty() on the autosave thread.
        const bool has_prev = !mon->NET.empty();

        // Reaches back past the render pointer (timeServer - NET_Latency), so the
        // bracket selects on packet receipt.
        static const u32 COMPRESS_WINDOW_MS = 110;

        // The bracket search needs sorted stamps: a small backward step (offset
        // min-snap) is nudged forward; a large one means the peer's timeServer
        // re-synced after a level load, and the whole deque is rebased or it never brackets.
        static const u32 TIMELINE_RESET_MS = 3000;
        if (has_prev && timestamp_ms <= mon->NET.back().dwTimeStamp)
        {
            if (mon->NET.back().dwTimeStamp - timestamp_ms > TIMELINE_RESET_MS)
            {
                const u32 base_ts = (timestamp_ms > COMPRESS_WINDOW_MS)
                    ? timestamp_ms - COMPRESS_WINDOW_MS : 0;
                const size_t count = mon->NET.size();
                for (size_t i = 0; i < count; ++i)
                    mon->NET[i].dwTimeStamp = base_ts + static_cast<u32>(i);
            }
            else
                timestamp_ms = mon->NET.back().dwTimeStamp + 1;
        }

        CCustomMonster::net_update update;
        update.dwTimeStamp   = timestamp_ms;
        update.p_pos         = (mask & AI_POS)    ? pos          : (has_prev ? mon->NET.back().p_pos          : mon->Position());
        update.o_model       = (mask & AI_YAW)    ? body_yaw     : (has_prev ? mon->NET.back().o_model        : 0.f);
        update.o_torso.yaw   = (mask & AI_AIM)    ? torso_yaw    : (has_prev ? mon->NET.back().o_torso.yaw    : 0.f);
        update.o_torso.pitch = (mask & AI_AIM)    ? torso_pitch  : (has_prev ? mon->NET.back().o_torso.pitch  : 0.f);
        update.o_torso.roll  = 0.f;
        update.fHealth       = (mask & AI_HEALTH) ? health       : (has_prev ? mon->NET.back().fHealth        : mon->GetfHealth());

        static const float TELEPORT_THRESH_M    = 1.f;
        static const u32   TIME_GAP_THRESH_MS   = 200;
        // CCustomMonster::net_Spawn seeds two same-position samples.
        const bool fresh_proxy = mon->NET.size() == 2
            && mon->NET[0].p_pos.distance_to(mon->NET[1].p_pos) < 0.001f;
        const bool spatial_jump = has_prev && (mask & AI_POS)
            && pos.distance_to(mon->NET.back().p_pos) > TELEPORT_THRESH_M;
        const bool temporal_jump = has_prev
            && timestamp_ms > mon->NET.back().dwTimeStamp + TIME_GAP_THRESH_MS;
        if (spatial_jump)
        {
            for (auto& entry : mon->NET)
            {
                const u32 ts_keep = entry.dwTimeStamp;
                entry = update;
                entry.dwTimeStamp = ts_keep;
            }
        }
        else if (fresh_proxy || temporal_jump)
        {
            const u32 base_ts = (timestamp_ms > COMPRESS_WINDOW_MS)
                ? timestamp_ms - COMPRESS_WINDOW_MS : 0;
            const size_t count = mon->NET.size();
            for (size_t i = 0; i < count; ++i)
                mon->NET[i].dwTimeStamp = base_ts + static_cast<u32>(i);
        }

        if (!mon->NET.empty() && static_cast<u32>(mon->NET.size()) >= NET_DEQUE_MAX)
            mon->NET.pop_front();
        mon->NET.push_back(update);
    }
    else if ((mask & AI_HEALTH) && !mon->NET.empty())
    {
        mon->NET.back().fHealth = health;
    }
}

void xrr_mirror_follow_capsule(CCustomMonster* mon)
{
    CCharacterPhysicsSupport* cps = mon->character_physics_support();
    if (!cps || !cps->movement()->CharacterExist()) return;
    CPHMovementControl* mc = cps->movement();

    // The stream's own velocity, so a prop the capsule touches takes real momentum. XZ
    // only: overwriting Y each frame cancels gravity, and the disabling tracker then
    // sleeps the body, which stops its contacts.
    const auto& net = mon->NET;
    if (net.size() >= 2)
    {
        const auto& from = net[net.size() - 2];
        const auto& to = net.back();
        CPHCharacter* ch = mc->PHCharacter();
        if (ch && to.dwTimeStamp > from.dwTimeStamp)
        {
            Fvector velocity;
            velocity.sub(to.p_pos, from.p_pos).mul(1000.f / float(to.dwTimeStamp - from.dwTimeStamp));
            ch->SetMaximumVelocity(_sqrt(velocity.x * velocity.x + velocity.z * velocity.z));
            ch->SetAcceleration(Fvector().set(velocity.x * 10.f, 0.f, velocity.z * 10.f));  // |accel| = 10 × max speed
        }
    }
    mc->EnableCharacter();

    // Not TryPosition: its DoCollideObj guard holds the body while any dynamic contact exists.
    mc->SetPosition(mon->Position());
}

void xrr_mirror_monster_resnap(CBaseMonster* monster)
{
    Fvector saved_pos = monster->Position();
    if (!monster->animation_movement_controlled() && monster->m_update_rotation_on_frame)
    {
        monster->XFORM().rotateY(monster->NET_Last.o_model);
        Fmatrix torso_pitch;
        torso_pitch.setHPB(0.f, -monster->NET_Last.o_torso.pitch, 0.f);
        monster->XFORM().mulB_43(torso_pitch);
    }
    monster->XFORM().translate_over(saved_pos);

    xrr_mirror_follow_capsule(monster);
}

void xrr_mirror_turn_animation(CControlAnimationBase* control, CBaseMonster* monster)
{
    const u8 cur_ts = monster->xrr_turn_sync;
    const int motion_before = (int)control->cur_anim_info().get_motion();
    if (cur_ts == 1)
        monster->SetTurnAnimation(true);
    else if (cur_ts == 2)
        monster->SetTurnAnimation(false);
    const int motion_after = (int)control->cur_anim_info().get_motion();

    // Diagnostic: the host's turn did not change the motion.
    if (cur_ts != 0 && motion_before == motion_after)
    {
        static std::unordered_map<u32, u32> s_last_log;
        const u32 oid = (u32)monster->ID();
        const u32 now = Device.dwFrame;
        const u32 last = s_last_log.count(oid) ? s_last_log[oid] : 0;
        if (now - last >= 30)
        {
            s_last_log[oid] = now;
            Msg("[xrRazom][turn-NOOP] id=%u frame=%u sync=%u motion=%d "
                "override=%d (SetCurAnim didn't change motion)",
                oid, now, (unsigned)cur_ts,
                motion_before, (int)control->get_override_animation());
        }
    }
}

void apply_strapped_mode(CAI_Stalker* st, u8 flags)
{
    CWeapon* weapon = smart_cast<CWeapon*>(st->inventory().ActiveItem());
    if (!weapon) return;
    // CObjectHandler::weapon_bones THROW3s on a non-strappable weapon sent to the back bones.
    const bool want_strap = (flags & FLAG_STRAPPED) != 0 && weapon->can_be_strapped();
    weapon->strapped_mode(want_strap);
}

// Replay bullets are damage-free (SendHitAllowed refuses a remote-authored shooter);
// damage travels on its own channel.
void fire_mirror_shells(XrrNetManager* mgr, CInventoryOwner* st, u8 shells)
{
    if (shells == 0) return;
    CWeaponMagazined* weapon = smart_cast<CWeaponMagazined*>(st->inventory().ActiveItem());
    if (!weapon) return;  // knife / missile / no weapon — those never emit OnShot on the host

    // The mirror's GOAP reload is dead and state_Fire halts on an empty magazine;
    // a bunched backlog would otherwise run dry and drop shots.
    mgr->mirrors().refill_weapon(st, /*force=*/true);

    if (weapon->IsWorking())
    {
        // state_Fire emits at most one shell per frame; restarting the burst
        // (CMD_STOP + SetQueueSize) would drop the queued-but-unemitted ones.
        weapon->SetQueueSize(weapon->GetQueueSize() + static_cast<int>(shells));
    }
    else
    {
        // FireStart bails on eReload.
        if (weapon->GetState() == CWeapon::eReload)
            weapon->SetState(CWeapon::eIdle);
        st->inventory().Action(kWPN_FIRE, CMD_STOP);
        weapon->ForceReadyToFire();
        weapon->SetQueueSize(static_cast<int>(shells));
        st->inventory().Action(kWPN_FIRE, CMD_START);
    }
}

bool xrr_dummy_is_scoped(CObject* dummy)
{
    auto* iown = smart_cast<CInventoryOwner*>(dummy);
    if (!iown) return false;
    auto* weapon = smart_cast<CWeapon*>(iown->inventory().ActiveItem());
    return weapon && weapon->IsZoomed();
}

// Knife and reload edges only: bullets arrive on NPC_SHOTS.
void apply_firing_state(XrrNetManager* mgr, CAI_Stalker* st, u8 flags, u16 id)
{
    auto& last_flags = mgr->mirrors().last_flags();

    u8 prev_flags = last_flags.count(id) ? last_flags[id] : 0;
    bool was_firing = (prev_flags & FLAG_FIRING) != 0;
    bool now_firing = (flags & FLAG_FIRING) != 0;

    // A knife emits no OnShot, so the FLAG_FIRING edge is its only signal.
    if (CWeaponKnife* knife = smart_cast<CWeaponKnife*>(st->inventory().ActiveItem()))
    {
        if (!was_firing && now_firing)
        {
            mgr->mirrors().refill_weapon(st);
            st->inventory().Action(kWPN_FIRE, CMD_START);
        }
        else if (was_firing && !now_firing)
        {
            u32 state = knife->GetState();
            if (state == CWeapon::eFire || state == CWeapon::eFire2)
                knife->SwitchState(CWeapon::eIdle);
        }
    }

    bool was_reloading = (prev_flags & FLAG_RELOAD) != 0;
    bool now_reloading = (flags & FLAG_RELOAD) != 0;
    if (!was_reloading && now_reloading)
    {
        if (CMissile* missile = smart_cast<CMissile*>(st->inventory().ActiveItem()))
        {
            u32 cur = missile->GetState();
            if (cur != CMissile::eIdle)
                missile->OnStateSwitch(CMissile::eIdle, cur);
            missile->OnStateSwitch(CMissile::eThrowStart, CMissile::eIdle);
            st->animation().torso().make_inactual();
        }
        else
        {
            if (CWeapon* rw = smart_cast<CWeapon*>(st->inventory().ActiveItem()))
            {
                rw->SetState(CWeapon::eReload);
                rw->SetReloadState(CWeapon::eSubstateReloadBegin);
            }
            // Stands in for the host's GOAP reload top-up, which is dead on the mirror.
            mgr->mirrors().refill_weapon(st, true);
        }
    }
    else if (was_reloading && !now_reloading)
    {
        if (CMissile* missile = smart_cast<CMissile*>(st->inventory().ActiveItem()))
        {
            u32 ms = missile->GetState();
            if (ms == CMissile::eReady || ms == CMissile::eThrowStart)
            {
                missile->OnStateSwitch(CMissile::eIdle, ms);
                st->animation().torso().make_inactual();
            }
        }
        else
        {
            // An NPC_SHOTS replay may already have cut the reload into eFire.
            if (CWeapon* rw = smart_cast<CWeapon*>(st->inventory().ActiveItem()))
                if (rw->GetState() == CWeapon::eReload)
                    rw->SetState(CWeapon::eIdle);
        }
    }

    last_flags[id] = flags;
}

void apply_stalker_flags(XrrNetManager* mgr, CAI_Stalker* st, u8 flags, u8 slot, u8 vtier, u16 id)
{
    EBodyState body = decode_body_state(flags);
    EMentalState mental = decode_mental_state(flags);

    {
        u8 move_tier = vtier & 0x03;
        EMovementType mt = (move_tier == 0) ? eMovementTypeStand :
                           (move_tier == 1) ? eMovementTypeWalk  :
                                              eMovementTypeRun;
        st->movement().set_movement_type(mt);
    }

    st->movement().set_body_state(body);
    // Free+Crouch is an invalid combination.
    if (!(mental == eMentalStateFree && body == eBodyStateCrouch))
        st->movement().set_mental_state(mental);

    apply_strapped_mode(st, flags);

    apply_firing_state(mgr, st, flags, id);

    // GetActiveSlot lags Activate by the hide/draw animation, hence the next-slot check.
    if (slot != st->inventory().GetActiveSlot() && slot != st->inventory().GetNextActiveSlot())
        mgr->mirrors().reconcile_drawn_weapon(id, slot);
}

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

// True while an ability owns the override animation.
static bool apply_monster_ability(CBaseMonster* bm, u8 ability, u8 prev_ability,
                                  u16 id)
{
    if (prev_ability == MA_BURER_SHIELD && ability != MA_BURER_SHIELD)
    {
        if (auto* burer = smart_cast<CBurer*>(bm))
        {
            if (burer->m_shield_keep_particle)
                burer->CParticlesPlayer::StopParticles(
                    burer->m_shield_keep_particle, BI_NONE, true);
        }
        s_shield_particle_time.erase(id);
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
                u32& last = s_shield_particle_time[id];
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
        // A direct SetCurAnim(eAnimThreaten), not the CControlThreaten com.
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

// vtier: bits 0-3 m_tAction (0x0F = ACT_NONE), bits 4-5 turn state
// (0 none, 1 run-turn-L, 2 run-turn-R, 3 stand-turn), bit 6 stand-turn right.
static void apply_monster_locomotion(CBaseMonster* bm, u8 vtier, bool clear_override)
{
    const u8 act_bits = vtier & 0x0F;
    const u8 ts       = (vtier >> 4) & 0x03;
    const bool sr     = ((vtier >> 6) & 0x01) != 0;

    // ACT_NONE has no m_tMotions entry; SelectAnimation would crash on it.
    bm->anim().m_tAction =
        (act_bits == 0x0F) ? ACT_STAND_IDLE : static_cast<EAction>(act_bits);
    bm->m_bRunTurnLeft   = (ts == 1);
    bm->m_bRunTurnRight  = (ts == 2);

    bm->xrr_turn_sync = (ts == 3) ? (sr ? 2u : 1u) : 0u;

    if (clear_override)
        xrr_force_clear_override_animation(bm);
}

static void apply_monster_flags(XrrNetManager* mgr, CBaseMonster* bm, u8 flags,
                                 u8 ability, u8 vtier, u16 id)
{
    auto& lf = mgr->mirrors().last_flags();
    u8 prev = lf.count(id) ? lf[id] : 0;
    lf[id] = flags;

    apply_monster_visibility(bm, prev, flags);

    u8 prev_ability = s_last_ability.count(id) ? s_last_ability[id] : MA_NONE;
    s_last_ability[id] = ability;

    const bool in_ability = apply_monster_ability(bm, ability, prev_ability, id);

    // Locomotion inputs stay current even during a jump or ability, so
    // SelectAnimation has fresh data the frame they end.
    apply_monster_locomotion(bm, vtier, /*clear_override=*/ !in_ability);
}

void xrr_handle_stalker_planner_edge(XrrDown& down)
{
    XrrReader& rd = down.rd;
    u16 npc_id        = rd.r_u16();
    u8  planner_state = rd.r_u8();
    if (!rd.good()) return;

    CObject* obj = down.peer.net.mirrors().resolve_obj(npc_id);
    if (!obj) return;

    CAI_Stalker* st = smart_cast<CAI_Stalker*>(obj);
    if (!st) return;

    st->animation().set_mirror_planner_state(static_cast<u32>(planner_state));
}

static void apply_weapon_state_sync(CCustomMonster* mon, u8 weapon_state, u8 weapon_substate)
{
    if (weapon_state == 0) return;  // eIdle — handled by the FLAG_RELOAD falling edge

    auto* st = smart_cast<CAI_Stalker*>(mon);
    if (!st) return;
    CWeapon* weapon = smart_cast<CWeapon*>(st->inventory().ActiveItem());
    if (!weapon) return;

    if (weapon_state == CWeapon::eReload)
    {
        // Raw writes for the torso animation selector, not SwitchState: the weapon's
        // own reload machine would finish at once on the force-filled magazine.
        // Cost: switch2_Reload never runs, so the mirror plays no reload sound.
        weapon->SetState(CWeapon::eReload);
        weapon->SetReloadState(weapon_substate);
    }
    else if (weapon_state != CWeapon::eIdle)
    {
        if (static_cast<u32>(weapon->GetState()) != static_cast<u32>(weapon_state))
            weapon->SwitchState(weapon_state);
    }
}

// Called per frame: must not log on failure.
CObject* xrr_resolve_aim_target(u16 host_id)
{
    // A raw 0 would name this peer's own actor.
    if (host_id == 0xFFFF || host_id == 0) return nullptr;

    if (!g_pGameLevel) return nullptr;

    // This peer has no mirror of its own avatar; the host substitutes SELF per receiver.
    if (host_id == XRR_AIM_TARGET_SELF)
        return Actor();

    if (host_id == XRR_PARENT_HOST_ACTOR)
    {
        XrrNetManager* mgr = XrrNetManager::get();
        // 0 = the host avatar is not registered yet.
        const u32 avatar = mgr ? xrr_proxy_host_avatar_host_id(mgr) : 0;
        return avatar ? Level().Objects.net_Find(avatar) : nullptr;
    }

    return Level().Objects.net_Find(host_id);
}

void xrr_apply_npc_state_bulk(XrrDown& down)
{
    XrrNetManager* const mgr = &down.peer.net;
    XrrReader& rd = down.rd;
    if (!g_pGameLevel) return;

    u32 server_tick = rd.r_u32();
    u32 host_ms     = rd.r_u32();   // host timeServer at sample time
    u16 count       = rd.r_u16();

    // Unreliable channel: drop reordered packets whole. A large backward jump is the
    // host's tick counter resetting on level transition and is accepted; the clock
    // offset survives it.
    if (s_bulk_tl.valid)
    {
        const u32 last = s_bulk_tl.last_tick;
        if (server_tick == last) return;                          // duplicate
        if (server_tick < last && last - server_tick < 10000) return;  // reordered stale
    }
    s_bulk_tl.last_tick = server_tick;

    const u32 now_ms = Level().timeServer();
    const s64 raw    = s64(now_ms) - s64(host_ms);
    if (!s_bulk_tl.valid)
    {
        s_bulk_tl.valid      = true;
        s_bulk_tl.offset_ms  = raw;
        s_bulk_tl.last_creep = now_ms;
        s_bulk_tl.late_ms    = 0;
        s_bulk_tl.j_ms       = XRR_MIRROR_J_MARGIN_MS;   // no stamps yet, so no slew needed
        s_bulk_tl.last_slew  = now_ms;
    }
    else if (raw < s_bulk_tl.offset_ms)
        s_bulk_tl.offset_ms = raw;
    else if (raw - s_bulk_tl.offset_ms > 3000)
    {
        // Host clock stalled or a long outage: creeping 1 ms/s would leave stamps
        // seconds in the past, so rebaseline.
        s_bulk_tl.offset_ms  = raw;
        s_bulk_tl.last_creep = now_ms;
        s_bulk_tl.late_ms    = 0;
    }
    else if (now_ms - s_bulk_tl.last_creep >= 1000)
    {
        ++s_bulk_tl.offset_ms;
        s_bulk_tl.last_creep = now_ms;
    }

    // A creep step can leave the offset 1 ms above raw.
    const s64 late = _max(s64(0), raw - s_bulk_tl.offset_ms);
    if (late > s_bulk_tl.late_ms) s_bulk_tl.late_ms = late;
    if (const s64 steps = s64((now_ms - s_bulk_tl.last_slew) / XRR_MIRROR_J_STEP_MS))
    {
        s_bulk_tl.last_slew += u32(steps) * XRR_MIRROR_J_STEP_MS;
        s_bulk_tl.late_ms = _max(late, s_bulk_tl.late_ms - steps * XRR_MIRROR_LATE_DECAY_PER_STEP);
        const s64 target = _min(s_bulk_tl.late_ms + XRR_MIRROR_J_MARGIN_MS, XRR_MIRROR_J_MAX_MS);
        s_bulk_tl.j_ms += _max(-steps, _min(steps, target - s_bulk_tl.j_ms));
    }
    xrr_stats().mir_j_ms = u32(s_bulk_tl.j_ms);

    const u32 stamp_ms = static_cast<u32>(s64(host_ms) + s_bulk_tl.offset_ms + s_bulk_tl.j_ms);

    for (u16 i = 0; i < count; ++i)
    {
        u16 npc_id = rd.r_u16();
        u16 mask   = rd.r_u16();

        // Every present field is read even when the entry is skipped.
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

        if (mask & AI_POS)   { pos = rd.r_vec3(); }
        if (mask & AI_YAW)   { body_yaw = rd.r_f32(); }
        if (mask & AI_AIM)   { torso_yaw = rd.r_f32(); torso_pitch = rd.r_f32(); }
        if (mask & AI_HEALTH){ health = rd.r_f32(); }
        if (mask & AI_FLAGS)         { flags = rd.r_u8(); slot = rd.r_u8(); vtier = rd.r_u8(); }
        if (mask & AI_WEAPON_STATE)  { weapon_state = rd.r_u8(); weapon_substate = rd.r_u8(); }
        if (mask & AI_INVULN)        { invulnerable = rd.r_u8(); }
        if (mask & AI_TORCH)         { torch_on = rd.r_u8(); has_torch = true; }
        if (mask & AI_AIM_TARGET)    { aim_target_host_id = rd.r_u16(); }

        CObject* obj = Level().Objects.net_Find(npc_id);
        if (!obj)
        {
            // Offline here but online on the host: keep the CSE positioned so it onlines
            // at the right spot. Position only, never AI/anim/health state on an offline entity.
            if ((mask & AI_POS) && xrr_host_creature_at(npc_id))
                if (const CALifeSimulator* ca = ai().get_alife())
                    if (CSE_Abstract* se = ca->objects().object(npc_id, true))
                        se->o_Position = pos;
            continue;
        }

        // An id this peer does not mirror must never reach a local object that wears it.
        if (obj->getDestroy() || !xrr_is_npc_mirror(obj)) continue;

        CCustomMonster* mon = smart_cast<CCustomMonster*>(obj);
        if (!mon) continue;

        // Underrun: the render time already passed the newest sample although the
        // buffer spans this spacing, so lateness, not a slow tier, made the mirror hold.
        if ((mask & (AI_POS | AI_YAW | AI_AIM)) && !mon->NET.empty())
        {
            const u32 newest = mon->NET.back().dwTimeStamp;
            if (stamp_ms > newest && stamp_ms - newest <= NET_Latency + u32(s_bulk_tl.j_ms)
                && newest + NET_Latency < now_ms)
                ++xrr_stats().mir_underruns;
        }

        apply_net_update(mon, mask, pos, body_yaw, torso_yaw, torso_pitch, health, stamp_ms);

        // Only UpdateCL moves the XFORM from the deque, and it does not run for a dormant
        // mirror or one stuck after a level transition (stale m_dwCurrentTime). Pushing
        // raw position onto an UpdateCL-driven mirror twitches it one frame ahead of the lerp.
        const u32  now_dev = Device.dwTimeGlobal;
        // For a mirror only UpdateCL stamps m_dwCurrentTime: shedule_Update returns before its stamp.
        const bool updatecl_stale = (now_dev < mon->m_dwCurrentTime)          // garbage/unset stamp
            || (now_dev - mon->m_dwCurrentTime > 500);
        if ((mask & AI_POS) && mon->g_Alive() && !mon->animation_movement_controlled()
            && (!mon->processing_enabled() || updatecl_stale))
        {
            // rotateY rebuilds the whole matrix, so it must precede translate_over.
            if (mask & AI_YAW)
                mon->XFORM().rotateY(body_yaw);
            mon->XFORM().translate_over(pos);
            mon->spatial_move();

            // The poltergeist's distortion particle is re-anchored only in its UpdateCL.
            if (auto* polter = smart_cast<CPoltergeist*>(mon))
                polter->ability()->update_frame();
        }

        // A pre-death bulk can arrive after the reliable NPC_DIED and would revive the
        // corpse; nothing corrects it later, since the host stops broadcasting the dead.
        if ((mask & AI_HEALTH) && mon->g_Alive())
            mon->SetfHealth(health);

        if (mask & AI_FLAGS)
        {
            if (auto* st = smart_cast<CAI_Stalker*>(mon))
                apply_stalker_flags(mgr, st, flags, slot, vtier, npc_id);
            else if (auto* bm = smart_cast<CBaseMonster*>(mon))
                // Monsters have no weapon slots; the slot byte carries the ability code.
                apply_monster_flags(mgr, bm, flags, /*ability=*/slot, vtier, npc_id);
        }

        if (mask & AI_WEAPON_STATE)
            apply_weapon_state_sync(mon, weapon_state, weapon_substate);

        // The local setter refuses every write on a mirror.
        if (mask & AI_INVULN)
            mon->set_invulnerable_direct(invulnerable != 0);

        if ((mask & AI_AIM_TARGET) != 0)
        {
            if (auto* st = smart_cast<CAI_Stalker*>(mon))
                st->m_xrr_aim_target_host_id = aim_target_host_id;
            else if (auto* bm = smart_cast<CBaseMonster*>(mon))
                bm->xrr_enemy_host_id = aim_target_host_id;
        }

        // Alive only, as for health: a pre-death bulk would relight the corpse's torch.
        if (has_torch && mon->g_Alive())
            if (auto* st = smart_cast<CAI_Stalker*>(mon))
                mgr->mirrors().apply_npc_torch(st, torch_on != 0);
    }
}

void xrr_apply_npc_shots(XrrDown& down)
{
    XrrNetManager* const mgr = &down.peer.net;
    XrrReader& rd = down.rd;
    if (!g_pGameLevel) return;

    u16 count = rd.r_u16();
    for (u16 i = 0; i < count; ++i)
    {
        u16 npc_id = rd.r_u16();
        u8  shells = rd.r_u8();
        if (!rd.good()) return;

        CObject* obj = mgr->mirrors().resolve_obj(npc_id);
        if (!obj) continue;

        CAI_Stalker* st = smart_cast<CAI_Stalker*>(obj);
        if (!st || !st->g_Alive()) continue;

        fire_mirror_shells(mgr, st, shells);
    }
}

void xrr_mirror_add_script_anim(CAI_Stalker* st, pcstr anim, bool hand_usage, bool use_movement_ctrl)
{
    // A dormant mirror never pops its queue, so appending would build a backlog
    // it chews through on wake; the latest add is the host's current clip.
    if (!st->processing_enabled())
        st->animation().clear_script_animations();

    st->animation().add_script_animation(anim, hand_usage, use_movement_ctrl);
}

void xrr_apply_npc_script_anim(XrrDown& down)
{
    XrrNetManager* const mgr = &down.peer.net;
    XrrReader& rd = down.rd;
    if (!g_pGameLevel) return;

    u16 npc_id   = rd.r_u16();
    u8  flags    = rd.r_u8();
    u8  name_len = rd.r_u8();

    char anim_name[256] = {};
    if (name_len > 0) rd.r_raw(anim_name, name_len);

    mgr->mirrors().note_script_anim(npc_id, anim_name, flags);

    CObject* obj = mgr->mirrors().resolve_obj(npc_id);
    if (!obj) return;

    CAI_Stalker* st = smart_cast<CAI_Stalker*>(obj);
    if (!st || !st->g_Alive()) return;

    // flags sentinel: 0xFF clears all.
    if (flags == 0xFFu)
    {
        st->animation().clear_script_animations();
        return;
    }

    const bool is_add_anim       = (flags & 0x01) != 0;
    const bool mix_in_or_hand    = (flags & 0x02) != 0;
    const bool use_movement_ctrl = (flags & 0x04) != 0;

    if (is_add_anim)
    {
        xrr_mirror_add_script_anim(st, anim_name, mix_in_or_hand, use_movement_ctrl);
    }
    else
    {
        IKinematicsAnimated* sa = smart_cast<IKinematicsAnimated*>(st->Visual());
        if (sa)
        {
            MotionID motion = sa->ID_Cycle_Safe(anim_name);
            if (motion)
                sa->PlayCycle(motion, (BOOL)mix_in_or_hand);
        }
    }
}

// Monster control-state edge (MONSTER_CONTROL_EDGE)

void xrr_send_monster_control_edge(u16 host_id, u8 action, u8 arg)
{
    XrrHost* host = xrr_host();
    if (!host) return;
    XrrWriter writer;
    writer.w_u16(host_id);
    writer.w_u8(action);
    writer.w_u8(arg);
    host->net.ai_broadcast().queue_edge(*host, XrrMsgType::MONSTER_CONTROL_EDGE, writer.buf);
}

void xrr_send_monster_jump_ground      (u16 id) { xrr_send_monster_control_edge(id, MCE_JUMP_GROUND); }
void xrr_send_monster_jump_end         (u16 id) { xrr_send_monster_control_edge(id, MCE_JUMP_END); }
void xrr_send_monster_rotation_jump_end(u16 id) { xrr_send_monster_control_edge(id, MCE_ROT_JUMP_END); }
void xrr_send_monster_psy_hit_end      (u16 id) { xrr_send_monster_control_edge(id, MCE_PSY_HIT_END); }
void xrr_send_monster_threaten_end     (u16 id) { xrr_send_monster_control_edge(id, MCE_THREATEN_END); }
void xrr_send_zombie_fake_death_begin  (u16 id, u8 triple_idx) { xrr_send_monster_control_edge(id, MCE_FAKE_DEATH_BEGIN, triple_idx); }
void xrr_send_zombie_fake_death_end    (u16 id) { xrr_send_monster_control_edge(id, MCE_FAKE_DEATH_END); }

// Each falling edge checks its control still owns eControlAnimation, so a duplicate
// or late edge cannot end a control that a fresh BEGIN started.
void xrr_handle_monster_control_edge(XrrDown& down)
{
    XrrReader& rd = down.rd;
    const u16 npc_id = rd.r_u16();
    const u8  action = rd.r_u8();
    const u8  arg    = rd.r_u8();
    if (!rd.good()) return;

    CObject* obj = down.peer.net.mirrors().resolve_obj(npc_id);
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
    case MCE_FAKE_DEATH_BEGIN:
    {
        CZombie* zombie = smart_cast<CZombie*>(obj);
        if (!zombie) return;
        // No move().stop(): mirror position is host-streamed.
        zombie->com_man().ta_activate(
            zombie->anim_triple_death[arg % FAKE_DEATH_TYPES_COUNT]);
        break;
    }
    case MCE_FAKE_DEATH_END:
    {
        CZombie* zombie = smart_cast<CZombie*>(obj);
        if (!zombie) return;
        // fake_death_stand_up's own ta_is_active scan is this edge's capturer guard.
        zombie->fake_death_stand_up();
        break;
    }
    default:
        Msg("[xrRazom][RPC] MONSTER_CONTROL_EDGE unknown action=%u", action);
        break;
    }
}
