#include "stdafx.h"
#include "pch_script.h"
#include "xrr_ai_broadcast.h"
#include "xrr_ai_flags.h"
#include "../net/xrr_net_manager.h"
#include "../sync/xrr_alife_send.h"   // ALIFE_NPC_WEAPON_CHANGE send
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"   // xrr_send_monster_control_edge
#include "../sync/xrr_pstor_serialize.h"  // pstor_patch_u16
#include "../core/xrr_perf_stats.h"        // always-on workload counters (docs/plans/perf/10)
#include "../mirror/xrr_mirror_helpers.h"  // xrr_dummy_is_scoped — scope tier

#include "CustomMonster.h"
#include "ai/stalker/ai_stalker.h"
#include "stalker_animation_manager.h"
#include "stalker_animation_pair.h"
#include "stalker_movement_manager_smart_cover.h"
#include "ai/monsters/basemonster/base_monster.h"
#include "ai/monsters/control_animation_base.h"
#include "ai/monsters/control_path_builder_base.h"
#include "ai/monsters/control_manager.h"
#include "ai/monsters/bloodsucker/bloodsucker.h"
#include "ai/monsters/burer/burer.h"
#include "ai/monsters/poltergeist/poltergeist.h"
#include "ai/monsters/telekinesis.h"
#include "ai/monsters/anti_aim_ability.h"
#include "ai_monster_space.h"
#include "stalker_movement_manager_base.h"
#include "CharacterPhysicsSupport.h"
#include "PHMovementControl.h"
#include "Inventory.h"
#include "InventoryOwner.h"
#include "Actor.h"        // xrr_on_weapon_shot: smart_cast<CActor*> to detect the local player
#include "Weapon.h"
#include "Torch.h"        // extract_stalker_state: read NPC head-torch on/off (AI_TORCH)
#include "Level.h"
#include "sight_manager.h"
#include "sight_control_action.h"
#include "../../xrEngine/xr_object_list.h"
#include "object_handler_space.h"
#include "object_handler_planner.h"
#include <cstring>

// Focused AI-sync trace: log host-side derivation for ONE named NPC.
// Empty → disabled.  Set to the substring to match CInventoryOwner::Name().
// Throttled to one line per heartbeat (60 ticks ≈ 2 s) via AiSentState::last_sent_tick.
static const char* XRR_TRACE_NPC_NAME = "";

// Monster locomotion trace — set true to log monster broadcast/apply data.
static const bool XRR_TRACE_MONSTER_LOCO = false;

// Per-tick scaffolds for on_host_tick, file-scope so their capacity — including
// each PeerTx writer's buffer — survives across ticks instead of reallocating at
// up to 60 Hz. Rebuilt from scratch every tick; reset() releases them.
namespace
{
    struct PeerTx { u64 netid; HSteamNetConnection conn; u32 proxy_hid; Fvector pos; Fvector fwd; bool scoped; XrrWriter w; u16 count; };
    struct NpcEntry { u32 host_id; CCustomMonster* mon; bool is_stalker;
                      u32 due_mask; u32 geom_mask; };
}
static xr_vector<PeerTx>   s_tick_tx;
static xr_vector<NpcEntry> s_tick_eligible;
static xr_vector<u32>      s_tick_to_prune;

// ── Constants ─────────────────────────────────────────────────────────────────

static const u32  HEARTBEAT_TICKS = 150;  // force full re-send every ~2 s at 75 fps host
static const float POS_THRESH     = 0.05f; // 5 cm
static const float YAW_THRESH     = 0.035f; // ~2 deg in radians
static const float HEALTH_THRESH  = 1.0f;

// velocity tier thresholds (m/s) — tune against live stalker configs
static const float VEL_WALK  = 0.5f;
static const float VEL_RUN   = 2.5f;
static const float VEL_SPRINT = 4.5f;

// ── FLAGS byte derivation ─────────────────────────────────────────────────────

namespace {

static u8 derive_velocity_tier(float v)
{
    if (v < VEL_WALK)   return 0; // idle / stand
    if (v < VEL_RUN)    return 1; // walk
    if (v < VEL_SPRINT) return 2; // run
    return 3;                      // sprint
}

static_assert(eAnimCount < 255, "EMotionAnim must fit in u8");

// `w` is the active weapon (or null) and `vel` the actual velocity, both resolved
// once by extract_stalker_state and shared with it.
static u8 derive_flags_stalker(CAI_Stalker* s, CWeapon* w, float vel)
{
    u8 flags = 0;

    // Strapped bit: computed first and preserved across the scripted short-circuit.
    // Peer needs this even for scripted NPCs so the torso animation selector picks
    // no_object_animation (weapon on back + idle gestures) vs weapon_animation.
    if (w)
    {
        if (w->strapped_mode())
            flags |= FLAG_STRAPPED;
        // Firing bit: check IsWorking() on the active weapon.
        // This runs even for scripted NPCs — a scripted NPC can still fire.
        if (w->IsWorking())
            flags |= FLAG_FIRING;
        if (w->GetState() == CWeapon::eReload)
            flags |= FLAG_RELOAD;
    }

    // Script-driven poses (campfire sit, rest, scripted gestures) run as an animation
    // that overrides body_state() visually but leaves the underlying flag at whatever
    // the pose expects, often Crouch.  Peers can't replay the script anim, so shipping
    // the raw flags would make the mirror render a bare crouch-idle (= "squat").
    // Return just the strapped+firing bits → peer shows plain stand-idle, visually acceptable.
    // NOTE: animation_movement_controlled() is NOT gated here — walking NPCs use the
    // animation movement controller normally; their body/mental state IS the visual truth.
    if (s->bfScriptAnimation())
        return flags;

    if (s->movement().body_state() == MonsterSpace::eBodyStateCrouch)
        flags |= FLAG_CROUCH;
    switch (s->movement().mental_state()) {
        case MonsterSpace::eMentalStateDanger: flags |= FLAG_MENTAL_LO; break;
        case MonsterSpace::eMentalStatePanic:  flags |= FLAG_MENTAL_HI; break;
        default: break; // eMentalStateFree → 00
    }
    u8 tier = derive_velocity_tier(vel);
    if (tier == 2) flags |= FLAG_RUN;
    if (tier == 3) flags |= FLAG_SPRINT;
    return flags;
}

static u8 derive_flags_monster(CBaseMonster* m)
{
    u8 flags = 0;

    const u8 act = m->xrr_action;
    if (act == ControlCom::eControlJump)
    {
        flags |= FLAG_MONSTER_JUMP;
        auto* jc = m->com_man().get_jump_control();
        if (jc && jc->is_in_ground_state())
            flags |= FLAG_MONSTER_JUMP_GROUND;
    }
    else if (act == ControlCom::eControlMeleeJump)
        flags |= FLAG_MONSTER_MELEE;

    if (!(flags & (FLAG_MONSTER_JUMP | FLAG_MONSTER_MELEE)))
    {
        EMotionAnim cur = m->anim().GetCurAnim();
        if (m->anim().is_attacking()
            || cur == eAnimAttack
            || cur == eAnimAttackRun
            || cur == eAnimAttackFromBack
            || cur == eAnimAttackOnRunLeft
            || cur == eAnimAttackOnRunRight)
            flags |= FLAG_MONSTER_MELEE;
    }

    if (auto* bs = smart_cast<CAI_Bloodsucker*>(m))
    {
        auto vis = bs->get_visibility_state();
        if (vis == CAI_Bloodsucker::partial_visibility)
            flags |= FLAG_MONSTER_VIS_PARTIAL;
        else if (vis == CAI_Bloodsucker::no_visibility)
            flags |= FLAG_MONSTER_VIS_NONE;
    }

    return flags;
}

static u8 derive_monster_ability(CBaseMonster* m)
{
    // Hook-set abilities (gravi, psy hit, vampire) take priority.
    if (m->xrr_ability != MA_NONE)
        return m->xrr_ability;

    // 3rd-level controls (jump / rotation-jump / threaten / psy-hit) sync via
    // vanilla-com-on-mirror, carried on MONSTER_CONTROL_EDGE — rising-edge
    // detection lives in extract_and_dispatch_global (last_xrr_action). The
    // ability byte only carries the poll-detected overrides below.

    // Inspectable abilities detected by polling.
    if (auto* burer = smart_cast<CBurer*>(m))
    {
        if (burer->m_shield_active)
            return MA_BURER_SHIELD;
        if (burer->CTelekinesis::is_active() && burer->CTelekinesis::get_objects_count() > 0)
            return MA_BURER_TELE;
    }
    if (auto* aa = m->get_anti_aim())
    {
        if (aa->is_active())
            return MA_BURER_ANTIAIM;
    }
    // Direct SetCurAnim(eAnimThreaten) by bloodsucker (line 467) / dog (269) /
    // pseudodog (165) / flesh (124 via ASP_THREATEN spec_param) — those four
    // monsters bypass CControlThreaten and just play the growl/howl anim
    // directly.  Polling cur_anim catches them all; peer set_override_animation
    // replicates.  (Snork/pseudogigant DO use CControlThreaten with their own
    // motions stand_threaten_0/stand_kick_0 — handled via MCE_THREATEN_BEGIN.)
    if (m->anim().GetCurAnim() == eAnimThreaten)
        return MA_THREATEN_ANIM;

    // CStateMonsterAttackOnRun fires set_override_animation(eAnimAttackOnRun{L|R})
    // from monster_state_attack_on_run_inline.h:553 on every swing.  The override
    // persists until update_attack clears it post-hit; sample it directly here so
    // peer replicates the attack frame via the same override path (matches the
    // MA_THREATEN_ANIM shape above).
    {
        EMotionAnim const ovr = m->anim().get_override_animation();
        if (ovr == eAnimAttackOnRunLeft)  return MA_ATTACK_ON_RUN_L;
        if (ovr == eAnimAttackOnRunRight) return MA_ATTACK_ON_RUN_R;
    }
    if (auto* polter = smart_cast<CPoltergeist*>(m))
    {
        if (polter->CTelekinesis::is_active() && polter->CTelekinesis::get_objects_count() > 0)
            return MA_POLTER_TELE;
    }

    return MA_NONE;
}

static u8 derive_slot_stalker(CAI_Stalker* s)
{
    return static_cast<u8>(s->inventory().GetActiveSlot() & 0xFF);
}

// -----------------------------------------------------------------------------
// Helper: Trace NPC state changes for debugging
// -----------------------------------------------------------------------------
static void trace_npc_state(CAI_Stalker* s, u32 host_id, u32 tick, u8 flags,
                             u8 slot, float velocity, u32 planner_state)
{
    if (!XRR_TRACE_NPC_NAME || !XRR_TRACE_NPC_NAME[0]) return;

    const char* cname = static_cast<CInventoryOwner*>(s)->Name();
    if (!cname || !std::strstr(cname, XRR_TRACE_NPC_NAME)) return;

    CWeapon* w = smart_cast<CWeapon*>(s->inventory().ActiveItem());
    const bool strapped_host = w ? w->strapped_mode() : false;
    const bool can_strap     = w ? w->can_be_strapped() : false;
    const u32  planner_st    = s->CObjectHandler::planner().current_action_state_id();

    static u32 s_last_trace_tick  = 0;
    static u8  s_last_flags       = 0xFF;
    static int s_last_mental      = -1;
    static u32 s_last_planner     = u32(-1);

    const int  cur_mental = (int)s->movement().mental_state();
    const bool changed = (flags != s_last_flags)
                      || (cur_mental != s_last_mental)
                      || (planner_st != s_last_planner);

    if (changed || (tick - s_last_trace_tick >= HEARTBEAT_TICKS))
    {
        s_last_trace_tick  = tick;
        s_last_flags       = flags;
        s_last_mental      = cur_mental;
        s_last_planner     = planner_st;
        Msg("[xrRazom][AI-trace][HOST %s id=%u t=%u] scripted=%d anim_ctrl=%d "
            "body=%d mental=%d move=%d slot=%u vel=%.2f vtier=%u strap=%d "
            "can_strap=%d planner=%u -> flags=0x%02x%s",
            cname, host_id, tick,
            (int)s->bfScriptAnimation(),
            (int)s->animation_movement_controlled(),
            (int)s->movement().body_state(),
            cur_mental,
            (int)s->movement().movement_type(),
            (unsigned)slot, velocity,
            (unsigned)derive_velocity_tier(velocity),
            (int)strapped_host, (int)can_strap,
            (unsigned)planner_st,
            (unsigned)flags,
            changed ? " CHG" : "");
    }
}

} // namespace

// ── State extraction ──────────────────────────────────────────────────────────

struct AiEntityState
{
    Fvector pos          { 0.f, 0.f, 0.f };
    float   body_yaw     { 0.f };
    float   torso_yaw    { 0.f };
    float   torso_pitch  { 0.f };
    float   health       { 0.f };
    float   velocity     { 0.f };
    u8      flags        { 0 };
    u8      slot         { 0xFF };
    u8      vtier        { 0 };
    u8      planner_state{ u8(-1) };
    u8      weapon_state { 0 };
    u8      weapon_substate{ 0 };
    u16     aim_target_host_id { 0xFFFF };
    pcstr   weapon_section{ "" };
    bool    scripted     { false };
    bool    invulnerable { false };
    bool    torch_on     { false };  // stalker head-torch deployed + lit (AI_TORCH)
};

static void extract_stalker_state(CAI_Stalker* s, AiEntityState& out, u32 host_id, u32 tick,
                                  AiSentState& sent)
{
    out.scripted = s->bfScriptAnimation() || s->animation_movement_controlled();

    PIItem   aw = s->inventory().ActiveItem();
    CWeapon* w  = smart_cast<CWeapon*>(aw);

    // Velocity, read once and shared with derive_flags_stalker. Its gate is the
    // wider of the two consumers' (flags needs it unless script-animated; the
    // wire field additionally suppresses on animation_movement_controlled).
    float vel = 0.f;
    if (!s->bfScriptAnimation())
        if (auto* phys = s->character_physics_support())
            if (auto* mc = phys->movement())
                vel = mc->GetVelocityActual();

    out.flags = derive_flags_stalker(s, w, vel);
    out.slot  = derive_slot_stalker(s);

    // Weapon section for delta detection
    out.weapon_section = aw ? aw->object().cNameSect().c_str() : "";

    // Weapon state machine
    if (w)
    {
        out.weapon_state    = static_cast<u8>(w->GetState() & 0xFF);
        out.weapon_substate = static_cast<u8>(w->GetReloadState() & 0xFF);
    }

    // Planner state + velocity (suppressed for scripted NPCs)
    if (!out.scripted)
    {
        out.planner_state = static_cast<u8>(
            s->CObjectHandler::planner().current_action_state_id() & 0xFF);
        out.velocity = vel;
    }

    // Head-torch on/off. NPCs carry no default torch — sr_light creates+switches
    // device_torch on them at night (attach → CObjectHandler::switch_torch(true)),
    // so torch_active() is true exactly when it's deployed and lit. NVG shares
    // TORCH_SLOT, so the test is smart_cast on the item, not the slot.
    //
    // The CTorch item id is cached in AiSentState (plan 4B): resolve by id and
    // re-validate (still a CTorch, still parented to this stalker); the m_all
    // smart_cast walk runs only when the cache is empty, at most once per
    // HEARTBEAT_TICKS — a dusk-attached torch is picked up within ~2.5 s
    // (cosmetic light-cone latency, self-healed by the wire heartbeat anyway).
    bool torch_scan = false;
    if (sent.torch_item_id != 0)
    {
        CObject* to = Level().Objects.net_Find(sent.torch_item_id);
        CTorch*  t  = to ? smart_cast<CTorch*>(to) : nullptr;
        if (t && t->H_Parent() == s)
            out.torch_on = t->torch_active();
        else
        {
            sent.torch_item_id = 0;      // detached / released / id recycled
            torch_scan = true;
        }
    }
    else if (tick >= sent.torch_next_rescan)
        torch_scan = true;

    if (torch_scan)
    {
        sent.torch_next_rescan = tick + HEARTBEAT_TICKS;
        for (CInventoryItem* it : s->inventory().m_all)
        {
            if (CTorch* t = smart_cast<CTorch*>(it))
            {
                sent.torch_item_id = static_cast<u16>(t->ID());
                out.torch_on = t->torch_active();
                break;
            }
        }
    }

    out.body_yaw    = s->movement().m_body.current.yaw;
    // Aim direction lives on m_head — sight().Exec_Look smooths it toward the
    // target. Reading from m_body would always give body-aligned yaw and ~0
    // pitch, so mirrors looked dead-ahead even when the local NPC was aiming
    // up/down at an elevated target. Receiver applies these to m_head as well
    // (ai_stalker.cpp:1087-1090).
    out.torso_yaw   = s->movement().m_head.current.yaw;
    out.torso_pitch = s->movement().m_head.current.pitch;

    // Aim-target extract: when host is tracking a specific entity, ship the
    // target's host id so the mirror can angle-track it per frame via
    // SetPointLookAngles against the target's live local position.  Falls
    // through to NET_Last.o_torso (wire angles) otherwise.
    //
    // Scripted NPCs skip — peer can't replay scripted aim semantics and the
    // wire angles already reflect whatever the script anim moved the head to.
    if (!out.scripted)
    {
        const CSightControlAction& sa = s->sight().current_action();
        const SightManager::ESightType st = sa.sight_type();
        if (st == SightManager::eSightTypeObject
            || st == SightManager::eSightTypeFireObject)
        {
            // Sight type gate guarantees object pointer is non-null (engine
            // never sets eSightTypeObject without a valid object_to_look).
            out.aim_target_host_id = u16(sa.object().ID());
        }
        // else leave at 0xFFFF — peer falls back to wire angles.
    }

    // vtier derived from movement_type(), NOT from physics velocity.
    // Walking stalkers activate animation_movement_controlled() which was
    // suppressing velocity above, causing vtier=0 (Stand) for all walking NPCs.
    // movement_type() is the authoritative locomotion state on the host.
    if (!s->bfScriptAnimation())
    {
        switch (s->movement().movement_type())
        {
        case MonsterSpace::eMovementTypeWalk: out.vtier = 1; break;
        case MonsterSpace::eMovementTypeRun:  out.vtier = 2; break;
        default:                              out.vtier = 0; break;
        }
    }
    // else scripted: vtier stays 0 (peer shows idle, can't replay script anim)

    // Debug trace
    trace_npc_state(s, host_id, tick, out.flags, out.slot, out.velocity,
                    s->CObjectHandler::planner().current_action_state_id());
}

static void extract_monster_state(CBaseMonster* m, AiEntityState& out)
{
    out.flags = derive_flags_monster(m);
    out.slot  = derive_monster_ability(m);
    if (auto* phys = m->character_physics_support())
        if (auto* mc = phys->movement())
            out.velocity = mc->GetXZVelocityActual();

    // Pack vanilla SelectAnimation inputs into vtier:
    //   bits 0-3 : resolved EAction (ACT_NONE → 0x0F)
    //   bits 4-5 : turn state (0=none, 1=run-turn-L, 2=run-turn-R, 3=stand-turn)
    //   bit  6   : stand-turn right (only meaningful when turn state == 3)
    //   bit  7   : reserved
    //
    // Important: sample the *resolved* action the same way vanilla SelectAnimation
    // does — m_tAction is only the baseline. For a chasing dog, m_tAction stays
    // at ACT_STAND_IDLE (only ever written by script/scripted-state setters); the
    // real running action comes from GetActionFromPath() reading path velocity.
    // Sampling m_tAction alone leaves the peer thinking the dog is standing idle.
    //
    // xrr_turn is set by CBaseMonster::SetTurnAnimation and reset each tick in
    // SelectAnimation; broadcast runs after host's update_frame so the sample
    // reflects the latest decision.
    EAction act = m->anim().m_tAction;
    // xrRazom: m_tAction == ACT_ATTACK is set briefly while a monster swings
    // mid-chase via CStateMonsterAttackMelee::execute -> set_action(ACT_ATTACK).
    // Vanilla path-sampling would overwrite it with ACT_RUN/ACT_WALK so the
    // peer never sees the attack frame.  Prefer ACT_ATTACK when present.
    if (act != ACT_ATTACK
        && m->control().path_builder().is_moving_on_path() && m->path().enabled())
        act = m->anim().GetActionFromPath();
    const u8 act_bits = (act == ACT_NONE) ? 0x0Fu : static_cast<u8>(act & 0x0F);
    u8 ts = 0;
    u8 sr = 0;
    if      (m->m_bRunTurnLeft)   ts = 1;
    else if (m->m_bRunTurnRight)  ts = 2;
    else if (m->xrr_turn != 0)  { ts = 3; sr = (m->xrr_turn == 2) ? 1 : 0; }
    out.vtier = static_cast<u8>(act_bits | (ts << 4) | (sr << 6));
}

void XrrAiBroadcast::reset()
{
    m_sent.clear();
    m_peer_sent.clear();
    m_alive_npcs.clear();
    m_pending_shots.clear();
    m_edge_buf.buf.clear();
    m_edge_count = 0;
    m_alive_npcs_seeded = false;
    m_tick  = 0;
    m_accum = 0;
    m_cursor = 0;
    s_tick_tx.clear();
    s_tick_eligible.clear();
    s_tick_to_prune.clear();
}

// Classify one object into `nc`, once per entity lifetime. nc.obj records the
// exact pointer the verdict was made for — callers re-validate by pointer
// equality against a fresh net_Find before trusting nc.mon (see NpcClass).
static void classify_npc(CObject* obj, NpcClass& nc)
{
    nc.obj        = obj;
    nc.mon        = nullptr;
    nc.is_stalker = false;
    nc.is_proxy   = false;
    if (CAI_Stalker* s = smart_cast<CAI_Stalker*>(obj))        { nc.mon = s;  nc.is_stalker = true; }
    else if (CBaseMonster* bm = smart_cast<CBaseMonster*>(obj)) { nc.mon = bm; }
    if (nc.mon)
        nc.is_proxy = std::strncmp(nc.mon->cNameSect().c_str(), "stalker_xrr_proxy", 17) == 0;
    nc.classified = true;
}

void XrrAiBroadcast::backfill_alive_npcs(XrrNetManager* mgr)
{
    if (!g_pGameLevel) return;
    CObjectList& list = Level().Objects;
    const u32 n = list.o_count();
    u32 added = 0;
    for (u32 i = 0; i < n; ++i)
    {
        CObject* obj = list.o_get_by_iterator(i);
        if (!obj || !obj->Local()) continue;
        if (mgr->dummies().is_dummy_local(static_cast<u16>(obj->ID()))) continue;
        if (!smart_cast<CAI_Stalker*>(obj) && !smart_cast<CBaseMonster*>(obj))
            continue;
        NpcClass& nc = m_alive_npcs[static_cast<u32>(obj->ID())];
        if (!nc.classified)
        {
            classify_npc(obj, nc);
            ++added;
        }
    }
    Msg("[xrRazom][ai-bcast] backfill seeded %u alive NPCs", added);
}

void XrrAiBroadcast::prune_entity(u32 host_id)
{
    m_sent.erase(host_id);
    m_peer_sent.erase(host_id);
    m_alive_npcs.erase(host_id);
}

void XrrAiBroadcast::prune_peer(u64 netid)
{
    // Drop this peer's per-entity baselines across every tracked entity. Frees memory
    // on disconnect and guards against a reused netid inheriting a stale baseline.
    for (auto& kv : m_peer_sent)
        kv.second.erase(netid);
}

void XrrAiBroadcast::add_alive_npc(u32 host_id)
{
    m_alive_npcs[host_id];  // insert unclassified — the scan classifies on first visit
}

// ── Per-shell shot replication (reliable NPC_SHOTS) ─────────────────────────────
// Shots are discrete edge events, not continuous state — so they ride their own
// reliable, un-gated channel instead of the lossy view-LOD bulk. The host's
// CWeaponMagazined::OnShot hook (xrr_on_weapon_shot) bumps a per-NPC counter here;
// flush_npc_shots coalesces a tick's worth into one reliable broadcast.

void XrrAiBroadcast::note_npc_shot(u32 host_id)
{
    ++m_pending_shots[host_id];
}

void XrrAiBroadcast::flush_npc_shots(XrrNetManager* mgr)
{
    if (m_pending_shots.empty()) return;

    XrrWriter w;
    w.w_u16(static_cast<u16>(m_pending_shots.size()));
    for (const auto& kv : m_pending_shots)
    {
        w.w_u16(static_cast<u16>(kv.first));
        // Coalesced count clamps to u8. A single tick can't realistically fire >255
        // shells; the clamp is a wire-format guard, not an expected path.
        w.w_u8(kv.second > 255u ? u8(255) : static_cast<u8>(kv.second));
    }
    mgr->send_rpc_all(XrrMsgType::NPC_SHOTS, w.buf);
    m_pending_shots.clear();
}

// ── NPC_EDGE_BATCH (audit item 11) ───────────────────────────────────────────
// Coalesces a tick's worth of MONSTER_CONTROL_EDGE / STALKER_PLANNER_EDGE /
// ALIFE_NPC_WEAPON_CHANGE sends into one reliable message, same shape as the
// NPC_SHOTS coalescing above.

void XrrAiBroadcast::queue_edge(XrrMsgType inner, const xr_vector<u8>& payload)
{
    // Pre-flush (not post-append) so a tick that would overflow the cap still
    // ships the earlier entries in order, then starts a fresh buffer for this
    // one — flush never has to split a single entry across two sends.
    if (m_edge_count == 0xFFFF || m_edge_buf.buf.size() + 3 + payload.size() > 32 * 1024)
        flush_edges(XrrNetManager::get());

    if (m_edge_buf.buf.empty())
        m_edge_buf.w_u16(0);   // entry-count placeholder, patched in flush_edges

    m_edge_buf.w_u8(static_cast<u8>(inner));
    m_edge_buf.w_u16(static_cast<u16>(payload.size()));
    m_edge_buf.w_raw(payload.data(), static_cast<u16>(payload.size()));
    ++m_edge_count;
}

void XrrAiBroadcast::flush_edges(XrrNetManager* mgr)
{
    if (m_edge_count == 0) return;
    if (!mgr) return;  // reset() clears the accumulator on session teardown

    VERIFY(m_edge_buf.buf.size() >= 2);            // queue_edge writes the placeholder first
    m_edge_buf.buf[0] = u8(m_edge_count);          // patch the placeholder
    m_edge_buf.buf[1] = u8(m_edge_count >> 8);
    mgr->send_rpc_all(XrrMsgType::NPC_EDGE_BATCH, m_edge_buf.buf);

    m_edge_buf.buf.clear();   // capacity survives — the next tick reuses it
    m_edge_count = 0;
}

// Engine bridge: per-shell hook from CWeaponMagazined::OnShot. Routes one shell to
// the matching reliable channel (see header). The local actor is the only CActor
// on this machine, so smart_cast<CActor*> cleanly separates "my player's shot"
// (ACTOR_SHOTS, host or peer) from "a host NPC's shot" (NPC_SHOTS, host only).
// Peer-proxy avatars (player dummies) replaying remote fire are excluded from both
// — their OnShot is a replay, not an origin.
void xrr_on_weapon_shot(CGameObject* parent)
{
    if (!parent) return;
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    // Local actor (the player): own per-shell fire → ACTOR_SHOTS.
    // IDENTITY test, not class: the peer AVATAR is a CActor too, and its
    // replayed shells re-enter this hook — the old class test rebroadcast
    // them as our own shots, the other side replayed those, and the echo
    // sustained itself as continuous fire on every player dummy.
    if (CActor* pA = smart_cast<CActor*>(parent))
    {
        if (pA == Actor())
            mgr->note_actor_shot();
        return;
    }

    // Host-owned NPC stalker → NPC_SHOTS (host-only, needs a peer to send to).
    if (!mgr->is_host() || !mgr->has_active_peers()) return;
    if (!smart_cast<CAI_Stalker*>(parent)) return;          // monsters don't fire guns
    if (mgr->dummies().is_dummy_local(static_cast<u16>(parent->ID()))) return;  // proxy replay

    mgr->ai_broadcast().note_npc_shot(parent->ID());
}

// Distance-band skip interval (ticks between sends) for one entity↔peer distance.
static u32 skip_interval_for_dist_sq(float dist_sq)
{
    if (dist_sq <= XRR_BAND_NEAR_SQ)  return XRR_SKIP_NEAR;
    if (dist_sq <= XRR_BAND_MID_SQ)   return XRR_SKIP_MID;
    if (dist_sq <= XRR_BAND_FAR_SQ)   return XRR_SKIP_FAR;
    return XRR_SKIP_VERY_FAR;
}

// Per-peer view-relevance → send-interval (skip ticks). Combines the distance band
// with the peer's view cone (core sphere any-direction + ~140° forward wedge — the
// same shape as xrr_peer_wants_crow). In-cone uses the raw distance band; out-of-cone
// clamps to a reduced floor (XRR_SKIP_OUT_OF_CONE) so motion the peer can't see still
// trickles (never freezes — keeps the delta baseline valid + bounds catch-up snap).
// `prior_in_tick` is the peer-state's last_in_tick (0 = never in cone) for leave-grace;
// `out_geom_in` returns the raw geometric test so the caller can refresh last_in_tick.
static u32 relevance_skip(const Fvector& npc, const Fvector& peer_pos,
                          const Fvector& peer_fwd, bool scoped, u32 tick,
                          u32 prior_in_tick, bool& out_geom_in)
{
    Fvector to; to.sub(npc, peer_pos);
    const float d_sq = to.square_magnitude();

    bool geom_in;
    if (d_sq < XRR_TX_CORE_SQ)                       geom_in = true;   // close: any direction
    else if (d_sq > XRR_TX_RADIUS_SQ)                geom_in = false;  // beyond reach
    else if (peer_fwd.x == 0.f && peer_fwd.z == 0.f) geom_in = true;   // unknown facing → don't under-send
    else
    {
        const float dot = to.x * peer_fwd.x + to.z * peer_fwd.z;       // horiz_dist * cos(angle)
        if (dot <= 0.f) geom_in = false;                                // behind the peer
        else { const float horiz_sq = to.x * to.x + to.z * to.z;
               geom_in = (dot * dot >= XRR_TX_COS2 * horiz_sq); }
    }
    out_geom_in = geom_in;

    const bool in_grace = (prior_in_tick != 0)
                       && (tick - prior_in_tick <= XRR_CONE_LEAVE_GRACE_TICKS);
    const u32 tier = skip_interval_for_dist_sq(d_sq);
    u32 skip = (geom_in || in_grace) ? tier : _max(tier, XRR_SKIP_OUT_OF_CONE);

    // Scope tier: a thin, long wedge along the peer's aim, overriding the distance
    // band + the 200 m reach cap so magnified distant targets stay near-full rate.
    // Cheap — a scoped peer's sightline holds very few NPCs. (min: never slow a target
    // the distance band already rates faster, e.g. a NEAR-band target seen through ADS.)
    if (scoped && d_sq <= XRR_SCOPE_TX_RADIUS_SQ
        && !(peer_fwd.x == 0.f && peer_fwd.z == 0.f))
    {
        const float dot = to.x * peer_fwd.x + to.z * peer_fwd.z;
        if (dot > 0.f)
        {
            const float horiz_sq = to.x * to.x + to.z * to.z;
            if (dot * dot >= XRR_SCOPE_TX_COS2 * horiz_sq)
                skip = _min(skip, XRR_SCOPE_SKIP);
        }
    }
    return skip;
}

// ── Delta mask computation ────────────────────────────────────────────────────

static u16 compute_delta_mask(const AiEntityState& cur, const PeerSentState& prev,
                                bool is_new, bool is_stalker)
{
    u16 mask = 0;

    if (is_new || cur.vtier > 0 || cur.pos.distance_to(prev.pos) > POS_THRESH)
        mask |= AI_POS;

    // Pair AI_YAW/AI_AIM with AI_POS
    if (mask & AI_POS)
        mask |= AI_YAW | AI_AIM;

    if (is_new || std::fabsf(cur.body_yaw - prev.body_yaw) > YAW_THRESH)
        mask |= AI_YAW;
    if (is_new || std::fabsf(cur.torso_yaw - prev.torso_yaw) > YAW_THRESH
              || std::fabsf(cur.torso_pitch - prev.torso_pitch) > YAW_THRESH)
        mask |= AI_AIM;
    if (is_new || std::fabsf(cur.health - prev.health) > HEALTH_THRESH)
        mask |= AI_HEALTH;
    if (is_new || cur.flags != prev.flags || cur.slot != prev.slot || cur.vtier != prev.velocity_tier)
        mask |= AI_FLAGS;
    // Piggyback AI_FLAGS on every position send for moving NPCs so newly-joined
    // peers receive the current vtier without waiting for a 0→N transition.
    if ((mask & AI_POS) && cur.vtier > 0)
        mask |= AI_FLAGS;
    u8 cur_invuln = cur.invulnerable ? 1u : 0u;
    if (is_new || cur_invuln != prev.invulnerable)
        mask |= AI_INVULN;
    // AI_PLANNER_STATE deprecated — superseded by reliable STALKER_PLANNER_EDGE
    // dispatched from extract_and_dispatch_global's rising-edge block.
    if (is_stalker && (is_new || cur.weapon_state != prev.weapon_state
                     || cur.weapon_substate != prev.weapon_substate))
        mask |= AI_WEAPON_STATE;
    if (is_stalker && (is_new || cur.aim_target_host_id != prev.aim_target_host_id))
        mask |= AI_AIM_TARGET;
    if (is_stalker && (is_new || (cur.torch_on ? 1u : 0u) != prev.torch_on))
        mask |= AI_TORCH;
    // NPC bullet fire is no longer carried here — it moved to the reliable
    // per-shell NPC_SHOTS channel. PLAYER_SHOTS never appears on this stream.

    return mask;
}

// ── Wire serialization ─────────────────────────────────────────────────────────

static void write_state_wire(XrrWriter& w, u16 npc_id, u16 mask, const AiEntityState& cur)
{
    w.w_u16(npc_id);
    w.w_u16(mask);

    if (mask & AI_POS)
    {
        w.w_f32(cur.pos.x);
        w.w_f32(cur.pos.y);
        w.w_f32(cur.pos.z);
    }
    if (mask & AI_YAW)
        w.w_f32(cur.body_yaw);
    if (mask & AI_AIM)
    {
        w.w_f32(cur.torso_yaw);
        w.w_f32(cur.torso_pitch);
    }
    if (mask & AI_HEALTH)
        w.w_f32(cur.health);
    if (mask & AI_FLAGS)
    {
        w.w_u8(cur.flags);
        w.w_u8(cur.slot);
        w.w_u8(cur.vtier);
    }
    // AI_PLANNER_STATE wire write retired with the deprecation — see
    // STALKER_PLANNER_EDGE in xrr_net_rpc.h.
    if (mask & AI_WEAPON_STATE)
    {
        w.w_u8(cur.weapon_state);
        w.w_u8(cur.weapon_substate);
    }
    if (mask & AI_INVULN)
        w.w_u8(cur.invulnerable ? 1u : 0u);
    if (mask & AI_TORCH)
        w.w_u8(cur.torch_on ? 1u : 0u);
    if (mask & AI_AIM_TARGET)
        w.w_u16(cur.aim_target_host_id);
    // PLAYER_SHOTS is never set on this stream anymore — NPC bullet fire moved to
    // the reliable NPC_SHOTS channel. No trailing shot field.
}

// ── Cache update ──────────────────────────────────────────────────────────────

// Per-peer cache update. Only the per-(entity,peer) wire fields; the entity-global
// baselines (planner_state, shot-delta ammo/weapon) are updated once in
// extract_and_dispatch_global, not here.
static void update_cache(PeerSentState& prev, const AiEntityState& cur, u32 tick)
{
    prev.pos            = cur.pos;
    prev.body_yaw       = cur.body_yaw;
    prev.torso_yaw      = cur.torso_yaw;
    prev.torso_pitch    = cur.torso_pitch;
    prev.health         = cur.health;
    prev.flags          = cur.flags;
    prev.slot           = cur.slot;
    prev.velocity_tier  = cur.vtier;
    prev.weapon_state   = cur.weapon_state;
    prev.weapon_substate = cur.weapon_substate;
    prev.invulnerable   = cur.invulnerable ? 1u : 0u;
    prev.torch_on       = cur.torch_on ? 1u : 0u;
    prev.aim_target_host_id = cur.aim_target_host_id;
    prev.last_sent_tick    = tick;
    prev.last_checked_tick = tick;
}

// ── Main entity write ─────────────────────────────────────────────────────────

void XrrAiBroadcast::extract_and_dispatch_global(XrrNetManager* mgr, u32 host_id,
                                                 CCustomMonster* mon, bool is_stalker,
                                                 AiEntityState& cur)
{
    // Entity-global baseline (edges / torch cache / weapon-change). Fetched
    // BEFORE extraction because extract_stalker_state reads/writes the torch
    // cache on it.
    AiSentState& prev = m_sent[host_id];

    // ── Extract current state — the EXPENSIVE pass, done ONCE per entity per tick.
    // Peer-independent; every due peer reuses this in the per-peer delta below.
    cur.health       = mon->GetfHealth();
    cur.invulnerable = mon->invulnerable() != 0;
    cur.pos          = mon->Position();

    CBaseMonster* bm = is_stalker ? nullptr : smart_cast<CBaseMonster*>(mon);

    if (is_stalker)
    {
        CAI_Stalker* s = static_cast<CAI_Stalker*>(mon);
        extract_stalker_state(s, cur, host_id, m_tick, prev);
    }
    else
    {
        if (bm)
            extract_monster_state(bm, cur);

        // Read heading from XFORM directly (safe — no sub-system dependency).
        // getHPB returns h = -yaw; negate to get the value rotateY() expects.
        {
            float h, p, b;
            mon->XFORM().getHPB(h, p, b);
            cur.body_yaw    = -h;
            cur.torso_yaw   = cur.body_yaw;
            cur.torso_pitch = 0.f;
        }

        if (XRR_TRACE_MONSTER_LOCO && bm)
        {
            const bool has_atk  = (cur.flags & FLAG_MONSTER_MELEE) != 0;
            const bool has_jump = (cur.flags & FLAG_MONSTER_JUMP)  != 0;
            const u8   act3     = bm->xrr_action;
            const u8   trn      = bm->xrr_turn;
            const u8   act_bits = cur.vtier & 0x0F;
            const u8   ts       = (cur.vtier >> 4) & 0x03;
            const u8   sr       = (cur.vtier >> 6) & 0x01;
            static u32 s_mon_trace_tick = 0;
            static u32 s_mon_trace_id   = 0;
            // Edge-trigger on turn-state changes per NPC so we don't miss
            // brief ts=1/2 windows during arc turns (shedule cadence is ~100ms,
            // 30-tick throttle would skip most of them).
            static std::unordered_map<u32, u8> s_mon_trace_last_ts;
            const u8 prev_ts = s_mon_trace_last_ts.count(host_id)
                             ? s_mon_trace_last_ts[host_id] : 0;
            const bool ts_changed = (ts != prev_ts);
            if (ts_changed) s_mon_trace_last_ts[host_id] = ts;

            if (has_atk || has_jump || act3 != 0 || ts != 0 || ts_changed
                || m_tick - s_mon_trace_tick >= 30 || host_id != s_mon_trace_id)
            {
                s_mon_trace_tick = m_tick;
                s_mon_trace_id   = host_id;
                Msg("[xrRazom][monster-bcast] id=%u vel=%.2f vtier=0x%02x "
                    "(act=%u ts=%u sr=%u) flags=0x%02x ctl_act=%u trn=%u",
                    host_id, cur.velocity, (unsigned)cur.vtier,
                    (unsigned)act_bits, (unsigned)ts, (unsigned)sr,
                    (unsigned)cur.flags, (unsigned)act3, (unsigned)trn);
            }
        }
    }

    // ── Reliable rising-edge dispatch — fired ONCE per entity, broadcast to ALL
    // peers (NOT view-gated).  Tracked through prev.last_xrr_action so chain
    // transitions (e.g. Jump→RotationJump) compare against the previous value.
    // FLAG_MONSTER_JUMP ⟺ xrr_action == eControlJump, so the jump edge folds into
    // the same act_now/act_prev comparison (was a separate prev.flags test, which
    // is no longer entity-global).
    if (!is_stalker)
    {
        const u8 act_now  = bm ? bm->xrr_action : u8(0);
        const u8 act_prev = prev.last_xrr_action;

        if (bm && XrrNetManager::get() && act_now != act_prev)
        {
            // CControlJump: ship the host's resolved entry state so the peer mirror
            // runs vanilla CControlJump through prepare→glide→ground on its own.
            if (act_now == ControlCom::eControlJump)
            {
                auto* jc = bm->com_man().get_jump_control();
                if (jc)
                {
                    const u8 entry = u8((jc->get_anim_state_current_u8() & 0x0F) << 4)
                                   | u8( jc->get_anim_state_prev_u8()    & 0x0F);
                    xrr_send_monster_control_edge(u16(host_id), MCE_JUMP_BEGIN, entry);
                }
            }
            // CControlRotationJump (180° decel-turn): ship side + flags.
            else if (act_now == ControlCom::eControlRotationJump)
            {
                auto* jc_rot = bm->com_man().get_rotation_jump_control();
                if (jc_rot)
                {
                    const u32 jf = jc_rot->setup_data().flags.flags;
                    u8 flags = 0;
                    if (bm->xrr_rotation_right)                              flags |= 0x01;
                    if (jf & SControlRotationJumpData::eStopAtOnce)          flags |= 0x02;
                    if (jf & SControlRotationJumpData::eRotateOnce)          flags |= 0x04;
                    xrr_send_monster_control_edge(u16(host_id), MCE_ROT_JUMP_BEGIN, flags);
                }
            }
            // CControllerPsyHit (4-stage psy attack): no params — stage progression
            // is internal via eventAnimationEnd on the mirror (eComCustom1 slot).
            else if (act_now == ControlCom::eComCustom1)
            {
                xrr_send_monster_control_edge(u16(host_id), MCE_PSY_HIT_BEGIN);
            }
            // CControlThreaten (snork growl, pseudogigant ground stomp): no params —
            // peer's mirror pulls m_threaten_anim / m_threaten_time from its com_man.
            else if (act_now == ControlCom::eControlThreaten)
            {
                xrr_send_monster_control_edge(u16(host_id), MCE_THREATEN_BEGIN);
            }
        }

        prev.last_xrr_action = act_now;
    }

    // Stalker planner-state rising-edge → mirror Layer 2 torso animation override.
    // Reliable, all peers; entity-global baseline so it fires exactly once.
    if (is_stalker
        && cur.planner_state != prev.planner_state
        && cur.planner_state != u8(-1))
    {
        if (XrrNetManager::get())
        {
            XrrWriter pw;
            pw.w_u16(static_cast<u16>(host_id));
            pw.w_u8(cur.planner_state);
            queue_edge(XrrMsgType::STALKER_PLANNER_EDGE, pw.buf);
        }
        prev.planner_state = cur.planner_state;
    }

    if (is_stalker)
    {
        // Weapon-change (reliable, all peers) — once per extracted stalker.
        // The baseline starts empty, so a stalker's FIRST extraction ships the
        // weapon it is holding instead of adopting it silently. That first send
        // is the only thing that arms a mirror for an NPC which comes online
        // beside a peer: xrr_broadcast_entity_online samples ActiveItem() during
        // net_Spawn, before the engine has drawn anything, so its weap_sec is
        // empty and the spawn-time ensure_weapon is skipped. Adopting left such
        // a mirror empty-handed until the host NPC happened to switch weapons.
        // Redundant when the spawn entry did carry one — ensure_weapon no-ops on
        // a weapon already desired and active. An NPC holding nothing extracts
        // "", matches the baseline, and still sends nothing.
        if (xr_strcmp(cur.weapon_section, prev.last_weapon_section.c_str()) != 0)
        {
            xrr_alife_send_npc_weapon_change(mgr, host_id, cur.weapon_section, cur.slot);
            prev.last_weapon_section = cur.weapon_section;
        }

        // Bullet fire ships per-shell on the reliable NPC_SHOTS channel
        // (xrr_on_weapon_shot → flush_npc_shots), never on this bulk stream.
    }
}

// ── Tick rate selection ───────────────────────────────────────────────────────

u32 XrrAiBroadcast::target_period_ms(u32 registry_size, u32 peer_count) const
{
    // Load is the size of the registry the sweep walks — not the due set, and not
    // the post-filter live count. The period gates the WHOLE tick, and its
    // dominant cost is Phase A.5: an uncapped O(entries x peers) net_Find +
    // relevance pass that pays for every entry it visits, including the ones it
    // then filters out (offline, dead, proxy). Metering on any narrower set reads
    // a dense map as idle and pins the period at 16 ms, running that sweep ~4x
    // more often on exactly the crowd the throttle exists to protect.
    u32 load = registry_size * peer_count;
    if (load > 600) return 66;  // ~15 Hz — extreme load
    if (load > 300) return 33;  // ~30 Hz — heavy load
    return 16;                  // ~60 Hz cap — NEAR band ceiling, independent of host FPS
}

// ── Main tick ─────────────────────────────────────────────────────────────────

void XrrAiBroadcast::on_host_tick(u32 dt_ms, XrrNetManager* mgr)
{
    if (!g_pGameLevel) return;
    if (!mgr->has_active_peers()) return;

    auto* pm = mgr->get_player_manager();
    const u32 peer_count = static_cast<u32>(pm->peers().size());
    if (peer_count == 0) return;

    // One-shot backfill on first eligible tick — picks up NPCs that came online
    // before start_host (the xrr_on_object_net_spawn add path is no-op until the
    // session is active). Subsequent NPC spawns enter via the regular hook.
    if (!m_alive_npcs_seeded)
    {
        backfill_alive_npcs(mgr);
        m_alive_npcs_seeded = true;
    }

    m_accum += dt_ms;
    // Registry size read live, not a prior-tick snapshot: it is maintained by the
    // spawn/despawn hooks, so it already names what this tick's sweep will walk.
    const u32 period =
        target_period_ms(static_cast<u32>(m_alive_npcs.size()), peer_count);
    if (m_accum < period) return;
    m_accum -= period;
    ++m_tick;

    // A.5 scan cost feeds the always-on counters (two QPC reads per broadcast
    // tick — noise). Successor of the removed XRR_PROBE_AI_PERF probe.
    CTimerBase scan_timer;
    scan_timer.Start();

    // ── Phase A: per-tick transmit list — one entry per READY peer (position +
    // facing, its own writer + entry count). The host actor is NOT a viewer here:
    // transmission relevance is per receiving peer, and the host never receives
    // this stream. fwd is the proxy body facing flattened to XZ (camera-yaw proxy);
    // zero when degenerate (relevance then treats it as in-cone, never under-sends).
    xr_vector<PeerTx>& tx = s_tick_tx;   // slot-reused: writer buffers stay warm
    u32 ntx = 0;
    // Host sample clock, captured once per broadcast tick. The peer maps its NET
    // deque timestamps onto this timeline (xrr_apply_npc_state_bulk) so network
    // jitter / frame quantization at the receiver doesn't distort inter-sample dt.
    const u32 host_ms = Level().timeServer();
    for (const auto& p : pm->peers())
    {
        if (!pm->is_ready(p.netid)) continue;
        const u32 hid = mgr->dummies().host_id(p.netid);
        if (hid == 0) continue;                                // proxy not registered yet
        CObject* dummy = Level().Objects.net_Find(static_cast<u16>(hid));
        if (!dummy) continue;

        if (ntx == tx.size()) tx.emplace_back();
        PeerTx& t = tx[ntx++];
        t.netid = p.netid;
        t.conn  = p.conn;
        t.proxy_hid = hid;   // this receiver's own avatar — AIM_TARGET_SELF substitution
        t.pos   = dummy->Position();
        Fvector dir = dummy->Direction(); dir.y = 0.f;
        const float dm = dir.magnitude();
        if (dm > EPS_S) dir.div(dm); else dir.set(0.f, 0.f, 0.f);
        t.fwd   = dir;
        t.scoped = xrr_dummy_is_scoped(dummy);
        t.w.buf.clear();                                       // reuse keeps capacity
        t.w.w_u32(m_tick);
        t.w.w_u32(host_ms);                                    // sender timeline (see above)
        t.w.w_u16(0);                                          // entry count patched in Phase D
        t.count = 0;
    }
    if (ntx == 0) return;
    if (tx.size() > ntx) tx.resize(ntx);                       // a peer left — drop its slot

    // ── Phase A.5: scan the alive-NPC registry. Prune stale ids; mark a live NPC
    // eligible if it's due for >=1 peer (per-peer relevance + throttle). Keeps the
    // amortization budget focused on entities some peer actually needs to see.
    // Classification (smart_casts + proxy strncmp) is cached in NpcClass and only
    // re-run when the net_Find pointer changes (id recycled / object recreated).
    // due_mask/geom_mask (bit i = tx[i]) carry the per-peer relevance verdicts to
    // Phase C so relevance_skip runs once per (NPC, peer) per tick, not twice.
    VERIFY(tx.size() <= 32);  // masks are u32 — peers are single digits in practice
    if (tx.size() > 32) tx.resize(32);   // release insurance: a shift past bit 31 is UB
                                         // (unreachable while xrr_max_players caps at 4)
    xr_vector<NpcEntry>& eligible = s_tick_eligible;
    eligible.clear();
    eligible.reserve(m_alive_npcs.size());

    xr_vector<u32>& to_prune = s_tick_to_prune;
    to_prune.clear();
    u32 npc_count = 0;

    for (auto& kv : m_alive_npcs)
    {
        const u32 host_id = kv.first;
        NpcClass& nc = kv.second;

        CObject* obj = Level().Objects.net_Find(static_cast<u16>(host_id));
        if (!obj) { to_prune.push_back(host_id); continue; }
        if (!obj->Local()) continue;
        if (mgr->dummies().is_dummy_local(static_cast<u16>(host_id))) continue;

        if (!nc.classified || nc.obj != obj)
            classify_npc(obj, nc);
        if (!nc.mon) { to_prune.push_back(host_id); continue; }
        if (nc.is_proxy) continue;
        CCustomMonster* mon = nc.mon;
        if (!mon->g_Alive() || mon->NET.empty()) continue;

        ++npc_count;

        const Fvector npc_pos = mon->Position();
        auto eit = m_peer_sent.find(host_id);
        u32 due_mask = 0, geom_mask = 0;
        for (size_t pi = 0; pi < tx.size(); ++pi)
        {
            const PeerTx& t = tx[pi];
            PeerSentState* ps = nullptr;
            if (eit != m_peer_sent.end())
            {
                auto j = eit->second.find(t.netid);
                if (j != eit->second.end()) ps = &j->second;
            }
            bool geom_in = false;
            const u32 skip = relevance_skip(npc_pos, t.pos, t.fwd, t.scoped, m_tick,
                                            ps ? ps->last_in_tick : 0u, geom_in);
            if (geom_in) geom_mask |= (1u << pi);
            if (ps == nullptr || (m_tick - ps->last_checked_tick >= skip))
                due_mask |= (1u << pi);
            // Leave-grace anchor. Stamped here, where the cone verdict is
            // computed for every NPC every tick — not on the due path, which
            // would let a band-parked NPC age out of its own grace window while
            // it sat in the peer's cone the whole time.
            if (geom_in && ps) ps->last_in_tick = m_tick;
        }
        if (due_mask)
            eligible.push_back({ host_id, mon, nc.is_stalker, due_mask, geom_mask });
    }

    // Full prune, not just m_alive_npcs: a stale m_sent/m_peer_sent baseline
    // surviving here would make a reused id look like a known entity (wrong
    // first delta / suppressed weapon-change edge) besides leaking the maps.
    for (u32 h : to_prune)
        prune_entity(h);

    {
        XrrPerfStats& st = xrr_stats();
        st.bcast_npc      = npc_count;
        st.bcast_eligible = static_cast<u32>(eligible.size());
        st.bcast_scan_us  = u32(scan_timer.GetElapsed_sec() * 1000000.f);
    }
    if (eligible.empty())
        return;

    // ── Phase B + C: amortized over `eligible` (round-robin cursor). Extract +
    // edge-dispatch ONCE per entity (B), then for each peer it's due for, compute
    // the delta vs THAT peer's baseline and append to its writer (C).
    if (m_cursor >= eligible.size()) m_cursor = 0;
    const u32 total = static_cast<u32>(eligible.size());
    u32 emitted = 0;

    for (u32 idx = 0; idx < total && emitted < XRR_AMORT_CAP; ++idx)
    {
        const NpcEntry& e = eligible[(m_cursor + idx) % total];

        AiEntityState cur;
        extract_and_dispatch_global(mgr, e.host_id, e.mon, e.is_stalker, cur);
        ++emitted;

        auto& peer_map = m_peer_sent[e.host_id];
        for (size_t pi = 0; pi < tx.size(); ++pi)
        {
            PeerTx& t = tx[pi];
            // Per-peer relevance + throttle: verdicts carried from Phase A.5 via
            // due/geom masks (nothing that feeds relevance_skip mutates between
            // the phases within one tick — keep it that way).
            if (!(e.due_mask & (1u << pi))) continue;         // not due this peer
            const bool is_new = (peer_map.find(t.netid) == peer_map.end());

            PeerSentState& ps = peer_map[t.netid];           // create-on-miss → is_new full mask
            // Seeds the grace anchor for an entry that did not exist during
            // Phase A.5 (which stamps every pre-existing one).
            if (is_new && (e.geom_mask & (1u << pi))) ps.last_in_tick = m_tick;

            // Per-receiver aim-target substitution (doc-100 §9.3.1a): when this NPC
            // is aiming at THIS receiver's own avatar, ship XRR_AIM_TARGET_SELF —
            // the raw proxy id resolves to nothing on that peer (no mirror of self),
            // which silently dropped per-frame aim tracking exactly for NPCs
            // engaging the peer. Other receivers still get the raw id (their dummy
            // registry resolves it). cur is shared across peers, so mutate + restore
            // on every exit path; the substituted value also lands in update_cache,
            // keeping next tick's delta compare consistent per peer.
            const u16 saved_aim = cur.aim_target_host_id;
            if (saved_aim != 0xFFFF && static_cast<u32>(saved_aim) == t.proxy_hid)
                cur.aim_target_host_id = XRR_AIM_TARGET_SELF;

            u16 mask = compute_delta_mask(cur, ps, is_new, e.is_stalker);
            if (mask == 0)
            {
                if (m_tick - ps.last_sent_tick < HEARTBEAT_TICKS)
                {
                    // Clean check: nothing changed, heartbeat not due. Advance the
                    // eligibility anchor so this (NPC, peer) is not re-extracted
                    // until its band interval elapses — the skip bands now gate
                    // extraction CPU, not just bytes. A change right after this
                    // check ships at the next check, i.e. at the same cadence a
                    // moving NPC's sends already use (NEAR band = every tick).
                    ps.last_checked_tick = m_tick;
                    cur.aim_target_host_id = saved_aim;
                    continue;                                    // per-peer heartbeat
                }
                mask = AI_POS | AI_YAW | AI_AIM | AI_HEALTH | AI_FLAGS;
                if (e.is_stalker) mask |= AI_TORCH;  // self-heal a dropped torch on/off edge
            }

            // Single-chunk-per-peer invariant (the coalescer drops earlier chunks).
            // Guaranteed by the static_assert in the header; belt-and-suspenders stop.
            if (t.w.buf.size() + XRR_MAX_ENTRY_BYTES > XRR_BULK_CHUNK_BYTES)
            {
                cur.aim_target_host_id = saved_aim;
                continue;
            }

            write_state_wire(t.w, static_cast<u16>(e.host_id), mask, cur);
            update_cache(ps, cur, m_tick);
            cur.aim_target_host_id = saved_aim;
            ++t.count;
        }
    }
    m_cursor = (m_cursor + emitted) % total;

    // ── Phase D: flush each peer's packet (unreliable, per connection).
    for (PeerTx& t : tx)
    {
        if (t.count == 0) continue;
        pstor_patch_u16(t.w.buf, 8, t.count);   // count sits after u32 tick + u32 host_ms
        mgr->send_rpc_to_conn_unreliable(t.conn, XrrMsgType::ALIFE_NPC_STATE_BULK, t.w.buf);
    }

    xrr_stats().bcast_emitted = emitted;
}
