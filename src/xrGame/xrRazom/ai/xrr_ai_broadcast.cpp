#include "stdafx.h"
#include "pch_script.h"
#include "xrr_ai_broadcast.h"
#include "xrr_ai_flags.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_item_intent_send.h"
#include "../sync/xrr_alife_send.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "../sync/xrr_pstor_serialize.h"
#include "../core/xrr_perf_stats.h"
#include "../mirror/xrr_mirror_helpers.h"
#include "../mirror/xrr_mirror_apply.h"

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
#include "Actor.h"
#include "Weapon.h"
#include "Torch.h"
#include "Level.h"
#include "sight_manager.h"
#include "sight_control_action.h"
#include "../../xrEngine/xr_object_list.h"
#include "object_handler_space.h"
#include "object_handler_planner.h"

// File-scope so their capacity, writer buffers included, survives across ticks.
namespace
{
    struct PeerTx { u64 netid; HSteamNetConnection conn; u32 proxy_hid; Fvector pos; Fvector fwd; bool scoped; XrrWriter writer; u16 count; };
    // fresh: due for a peer with no baseline yet (infinitely late). late: the
    // largest finite lateness over its due peers, the tie-break among fresh ones.
    struct NpcEntry { u32 host_id; CCustomMonster* mon; bool is_stalker;
                      u32 due_mask; u32 geom_mask; bool fresh; float late; };
}
static xr_vector<PeerTx>   s_tick_tx;
static xr_vector<NpcEntry> s_tick_eligible;
static xr_vector<u32>      s_tick_to_prune;

static const u32  HEARTBEAT_TICKS = 150;  // forced full re-send interval
static const float POS_THRESH     = 0.05f; // 5 cm
static const float YAW_THRESH     = 0.035f; // ~2 deg in radians
static const float HEALTH_THRESH  = 0.01f;  // GetfHealth() is normalized 0..1

namespace {

static_assert(eAnimCount < 255, "EMotionAnim must fit in u8");

static u8 derive_flags_stalker(CAI_Stalker* stalker, CWeapon* weapon)
{
    u8 flags = 0;

    // Before the scripted short-circuit: the peer's torso selector needs the
    // weapon bits to pick no_object_animation vs weapon_animation.
    if (weapon)
    {
        if (weapon->strapped_mode())
            flags |= FLAG_STRAPPED;
        if (weapon->IsWorking())
            flags |= FLAG_FIRING;
        if (weapon->GetState() == CWeapon::eReload)
            flags |= FLAG_RELOAD;
    }

    // Peers can't replay a script anim, and the body flags under one (often Crouch)
    // would render a bare squat. animation_movement_controlled() is deliberately
    // not gated: walking NPCs use it normally.
    if (stalker->bfScriptAnimation())
        return flags;

    if (stalker->movement().body_state() == MonsterSpace::eBodyStateCrouch)
        flags |= FLAG_CROUCH;
    switch (stalker->movement().mental_state()) {
        case MonsterSpace::eMentalStateDanger: flags |= FLAG_MENTAL_LO; break;
        case MonsterSpace::eMentalStatePanic:  flags |= FLAG_MENTAL_HI; break;
        default: break; // eMentalStateFree → 00
    }
    return flags;
}

static u8 derive_flags_monster(CBaseMonster* monster)
{
    u8 flags = 0;

    if (auto* bs = smart_cast<CAI_Bloodsucker*>(monster))
    {
        auto vis = bs->get_visibility_state();
        if (vis == CAI_Bloodsucker::partial_visibility)
            flags |= FLAG_MONSTER_VIS_PARTIAL;
        else if (vis == CAI_Bloodsucker::no_visibility)
            flags |= FLAG_MONSTER_VIS_NONE;
    }

    return flags;
}

static u8 derive_monster_ability(CBaseMonster* monster)
{
    if (monster->xrr_ability != MA_NONE)
        return monster->xrr_ability;

    // 3rd-level controls ride MONSTER_CONTROL_EDGE; only polled overrides go here.
    if (auto* burer = smart_cast<CBurer*>(monster))
    {
        if (burer->m_shield_active)
            return MA_BURER_SHIELD;
        if (burer->CTelekinesis::is_active() && burer->CTelekinesis::get_objects_count() > 0)
            return MA_BURER_TELE;
    }
    if (auto* aa = monster->get_anti_aim())
    {
        if (aa->is_active())
            return MA_BURER_ANTIAIM;
    }
    // Bloodsucker, dog, pseudodog and flesh play eAnimThreaten directly,
    // bypassing CControlThreaten.
    if (monster->anim().GetCurAnim() == eAnimThreaten)
        return MA_THREATEN_ANIM;

    // The attack-on-run override persists until update_attack clears it post-hit.
    {
        EMotionAnim const ovr = monster->anim().get_override_animation();
        if (ovr == eAnimAttackOnRunLeft)  return MA_ATTACK_ON_RUN_L;
        if (ovr == eAnimAttackOnRunRight) return MA_ATTACK_ON_RUN_R;
    }
    if (auto* polter = smart_cast<CPoltergeist*>(monster))
    {
        if (polter->CTelekinesis::is_active() && polter->CTelekinesis::get_objects_count() > 0)
            return MA_POLTER_TELE;
    }

    return MA_NONE;
}

static u8 derive_slot_stalker(CAI_Stalker* stalker)
{
    return static_cast<u8>(stalker->inventory().GetActiveSlot() & 0xFF);
}

} // namespace

struct AiEntityState
{
    Fvector pos          { 0.f, 0.f, 0.f };
    float   body_yaw     { 0.f };
    float   torso_yaw    { 0.f };
    float   torso_pitch  { 0.f };
    float   health       { 0.f };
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

static void extract_stalker_state(CAI_Stalker* stalker, AiEntityState& out, u32 tick,
                                  AiSentState& sent)
{
    out.scripted = stalker->bfScriptAnimation() || stalker->animation_movement_controlled();

    PIItem   aw = stalker->inventory().ActiveItem();
    CWeapon* weapon  = smart_cast<CWeapon*>(aw);

    out.flags = derive_flags_stalker(stalker, weapon);
    out.slot  = derive_slot_stalker(stalker);

    out.weapon_section = aw ? aw->object().cNameSect().c_str() : "";

    if (weapon)
    {
        out.weapon_state    = static_cast<u8>(weapon->GetState() & 0xFF);
        out.weapon_substate = static_cast<u8>(weapon->GetReloadState() & 0xFF);
    }

    if (!out.scripted)
    {
        out.planner_state = static_cast<u8>(
            stalker->CObjectHandler::planner().current_action_state_id() & 0xFF);
    }

    // Found by section, as sr_light picks it: NVG shares TORCH_SLOT, and stock or
    // looted headlamps are CTorch too.
    bool torch_scan = false;
    if (sent.torch_item_id != 0)
    {
        CObject* to = Level().Objects.net_Find(sent.torch_item_id);
        CTorch*  torch  = to ? smart_cast<CTorch*>(to) : nullptr;
        if (torch && torch->H_Parent() == stalker)
            out.torch_on = torch->torch_active();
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
        for (CInventoryItem* it : stalker->inventory().m_all)
        {
            CTorch* torch = smart_cast<CTorch*>(it);
            if (torch && 0 == xr_strcmp(torch->cNameSect().c_str(), "device_torch"))
            {
                sent.torch_item_id = static_cast<u16>(torch->ID());
                out.torch_on = torch->torch_active();
                break;
            }
        }
    }

    out.body_yaw    = stalker->movement().m_body.current.yaw;
    // Aim lives on m_head, which sight smooths toward the target; m_body gives
    // body-aligned yaw and ~0 pitch.
    out.torso_yaw   = stalker->movement().m_head.current.yaw;
    out.torso_pitch = stalker->movement().m_head.current.pitch;

    // A tracked target's id lets the mirror angle-track it live. Scripted NPCs
    // skip: the wire angles already follow the script's head motion.
    if (!out.scripted)
    {
        const CSightControlAction& sa = stalker->sight().current_action();
        const SightManager::ESightType st = sa.sight_type();
        if (st == SightManager::eSightTypeObject
            || st == SightManager::eSightTypeFireObject)
        {
            // The engine never sets an object sight type without object_to_look.
            out.aim_target_host_id = u16(sa.object().ID());
        }
    }

    // From movement_type(), not velocity: walking NPCs are
    // animation_movement_controlled, which suppresses their physics velocity.
    if (!stalker->bfScriptAnimation())
    {
        switch (stalker->movement().movement_type())
        {
        case MonsterSpace::eMovementTypeWalk: out.vtier = 1; break;
        case MonsterSpace::eMovementTypeRun:  out.vtier = 2; break;
        default:                              out.vtier = 0; break;
        }
    }
}

static void extract_monster_state(CBaseMonster* monster, AiEntityState& out)
{
    out.flags = derive_flags_monster(monster);
    out.slot  = derive_monster_ability(monster);

    // vtier: bits 0-3 resolved EAction (ACT_NONE → 0x0F), bits 4-5 turn state
    // (0 none, 1 run-turn-L, 2 run-turn-R, 3 stand-turn), bit 6 stand-turn right.
    // Resolved as SelectAnimation does: a chasing dog's m_tAction stays idle.
    EAction act = monster->anim().m_tAction;
    // ACT_ATTACK is set only briefly mid-chase; path sampling would overwrite it.
    if (act != ACT_ATTACK
        && monster->control().path_builder().is_moving_on_path() && monster->path().enabled())
        act = monster->anim().GetActionFromPath();
    const u8 act_bits = (act == ACT_NONE) ? 0x0Fu : static_cast<u8>(act & 0x0F);
    u8 ts = 0;
    u8 sr = 0;
    if      (monster->m_bRunTurnLeft)   ts = 1;
    else if (monster->m_bRunTurnRight)  ts = 2;
    else if (monster->xrr_turn != 0)  { ts = 3; sr = (monster->xrr_turn == 2) ? 1 : 0; }
    out.vtier = static_cast<u8>(act_bits | (ts << 4) | (sr << 6));

    // The mirror's script get_enemy() reads this.
    if (monster->g_Alive())
        if (CEntity* enemy = monster->GetCurrentEnemy())
            out.aim_target_host_id = static_cast<u16>(enemy->ID());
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
    s_tick_tx.clear();
    s_tick_eligible.clear();
    s_tick_to_prune.clear();
}

static void classify_npc(CObject* obj, NpcClass& nc)
{
    nc.obj        = obj;
    nc.mon        = nullptr;
    nc.is_stalker = false;
    if (CAI_Stalker* stalker = smart_cast<CAI_Stalker*>(obj))        { nc.mon = stalker;  nc.is_stalker = true; }
    else if (CBaseMonster* bm = smart_cast<CBaseMonster*>(obj)) { nc.mon = bm; }
    nc.classified = true;
}

void XrrAiBroadcast::backfill_alive_npcs(XrrNetManager* mgr)
{
    if (!g_pGameLevel) return;
    CObjectList& list = Level().Objects;
    const u32 count = list.o_count();
    u32 added = 0;
    for (u32 i = 0; i < count; ++i)
    {
        CObject* obj = list.o_get_by_iterator(i);
        if (!obj || !obj->Local()) continue;
        if (mgr->dummies().is_dummy(static_cast<u16>(obj->ID()))) continue;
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
    for (auto& kv : m_peer_sent)
        kv.second.erase(netid);
}

void XrrAiBroadcast::add_alive_npc(u32 host_id)
{
    m_alive_npcs[host_id];  // the scan classifies it on first visit
}

void XrrAiBroadcast::note_npc_shot(u32 host_id)
{
    ++m_pending_shots[host_id];
}

void XrrAiBroadcast::flush_npc_shots(XrrHost& host)
{
    if (m_pending_shots.empty()) return;

    XrrWriter writer;
    writer.w_u16(static_cast<u16>(m_pending_shots.size()));
    for (const auto& kv : m_pending_shots)
    {
        writer.w_u16(static_cast<u16>(kv.first));
        writer.w_u8(kv.second > 255u ? u8(255) : static_cast<u8>(kv.second));
    }
    host.net.send_rpc_all(XrrMsgType::NPC_SHOTS, writer.buf);
    m_pending_shots.clear();
}

void XrrAiBroadcast::queue_edge(XrrHost& host, XrrMsgType inner, const xr_vector<u8>& payload)
{
    // flush_host_npc_edges sends nothing without peers, and a joiner takes its bulk instead.
    if (host.net.get_player_manager()->peers().empty()) return;

    // Pre-flush, so an entry is never split across two sends.
    if (m_edge_count == 0xFFFF || m_edge_buf.buf.size() + 3 + payload.size() > 32 * 1024)
        flush_edges(host);

    if (m_edge_buf.buf.empty())
        m_edge_buf.w_u16(0);   // entry-count placeholder, patched in flush_edges

    m_edge_buf.w_u8(static_cast<u8>(inner));
    m_edge_buf.w_u16(static_cast<u16>(payload.size()));
    m_edge_buf.w_raw(payload.data(), static_cast<u16>(payload.size()));
    ++m_edge_count;
}

void XrrAiBroadcast::flush_edges(XrrHost& host)
{
    if (m_edge_count == 0) return;

    VERIFY(m_edge_buf.buf.size() >= 2);            // queue_edge writes the placeholder first
    m_edge_buf.buf[0] = u8(m_edge_count);          // patch the placeholder
    m_edge_buf.buf[1] = u8(m_edge_count >> 8);
    host.net.send_rpc_all(XrrMsgType::NPC_EDGE_BATCH, m_edge_buf.buf);

    m_edge_buf.buf.clear();   // capacity survives — the next tick reuses it
    m_edge_count = 0;
}

// Player dummies replaying remote fire re-enter here too; a replay is never an origin.
void xrr_on_weapon_shot(CGameObject* parent)
{
    if (!parent) return;
    XrrHost* host = xrr_host();
    XrrPeer* peer = host ? nullptr : xrr_peer();
    if (!host && !peer) return;

    // Identity, not class: peer avatars are CActors too.
    if (CActor* pA = smart_cast<CActor*>(parent))
    {
        if (pA == Actor())
        {
            // Carries the HUD-pose and user-setting (g_aimpos/g_firepos) inputs
            // no receiver can rebuild.
            Fvector fire_pos, fire_dir;
            pA->g_fireParams(nullptr, fire_pos, fire_dir);
            (host ? host->net : peer->net).note_actor_shot(fire_pos, fire_dir);
            if (PIItem active = pA->inventory().ActiveItem())
                xrr_note_own_weapon_shot(active->object().ID());
        }
        return;
    }

    if (!host || !host->net.has_active_peers()) return;
    if (!smart_cast<CAI_Stalker*>(parent)) return;          // monsters don't fire guns
    if (host->net.dummies().is_dummy(static_cast<u16>(parent->ID()))) return;  // proxy replay

    host->net.ai_broadcast().note_npc_shot(parent->ID());
}

static bool peer_has_room(const PeerTx& peer_tx)
{
    return peer_tx.writer.buf.size() + XRR_MAX_ENTRY_BYTES <= XRR_BULK_CHUNK_BYTES;
}

static u32 skip_interval_for_dist_sq(float dist_sq)
{
    if (dist_sq <= XRR_BAND_NEAR_SQ)  return XRR_SKIP_NEAR;
    if (dist_sq <= XRR_BAND_MID_SQ)   return XRR_SKIP_MID;
    if (dist_sq <= XRR_BAND_FAR_SQ)   return XRR_SKIP_FAR;
    return XRR_SKIP_VERY_FAR;
}

// Out-of-cone NPCs still trickle at XRR_SKIP_OUT_OF_CONE so the delta baseline
// stays valid. out_geom_in is the raw cone test, leave grace excluded.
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

    // min: never slow a target the distance band already rates faster.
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

static u16 compute_delta_mask(const AiEntityState& cur, const PeerSentState& prev,
                                bool is_new, bool is_stalker)
{
    u16 mask = 0;

    if (is_new || cur.vtier > 0 || cur.pos.distance_to(prev.pos) > POS_THRESH)
        mask |= AI_POS;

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
    // So a newly joined peer gets vtier without waiting for a 0→N transition.
    if ((mask & AI_POS) && cur.vtier > 0)
        mask |= AI_FLAGS;
    u8 cur_invuln = cur.invulnerable ? 1u : 0u;
    if (is_new || cur_invuln != prev.invulnerable)
        mask |= AI_INVULN;
    if (is_stalker && (is_new || cur.weapon_state != prev.weapon_state
                     || cur.weapon_substate != prev.weapon_substate))
        mask |= AI_WEAPON_STATE;
    if (is_new || cur.aim_target_host_id != prev.aim_target_host_id)
        mask |= AI_AIM_TARGET;
    if (is_stalker && (is_new || (cur.torch_on ? 1u : 0u) != prev.torch_on))
        mask |= AI_TORCH;

    return mask;
}

static void write_state_wire(XrrWriter& writer, u16 npc_id, u16 mask, const AiEntityState& cur)
{
    writer.w_u16(npc_id);
    writer.w_u16(mask);

    if (mask & AI_POS)
        writer.w_vec3(cur.pos);
    if (mask & AI_YAW)
        writer.w_f32(cur.body_yaw);
    if (mask & AI_AIM)
    {
        writer.w_f32(cur.torso_yaw);
        writer.w_f32(cur.torso_pitch);
    }
    if (mask & AI_HEALTH)
        writer.w_f32(cur.health);
    if (mask & AI_FLAGS)
    {
        writer.w_u8(cur.flags);
        writer.w_u8(cur.slot);
        writer.w_u8(cur.vtier);
    }
    if (mask & AI_WEAPON_STATE)
    {
        writer.w_u8(cur.weapon_state);
        writer.w_u8(cur.weapon_substate);
    }
    if (mask & AI_INVULN)
        writer.w_u8(cur.invulnerable ? 1u : 0u);
    if (mask & AI_TORCH)
        writer.w_u8(cur.torch_on ? 1u : 0u);
    if (mask & AI_AIM_TARGET)
        writer.w_u16(cur.aim_target_host_id);
}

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

void XrrAiBroadcast::extract_and_dispatch_global(XrrHost& host, u32 host_id,
                                                 CCustomMonster* mon, bool is_stalker,
                                                 AiEntityState& cur)
{
    // Before extraction: extract_stalker_state updates the torch cache on it.
    AiSentState& prev = m_sent[host_id];

    cur.health       = mon->GetfHealth();
    cur.invulnerable = mon->invulnerable() != 0;
    cur.pos          = mon->Position();

    CBaseMonster* bm = is_stalker ? nullptr : smart_cast<CBaseMonster*>(mon);

    if (is_stalker)
    {
        CAI_Stalker* stalker = static_cast<CAI_Stalker*>(mon);
        extract_stalker_state(stalker, cur, m_tick, prev);
    }
    else
    {
        if (bm)
            extract_monster_state(bm, cur);

        // getHPB returns heading = -yaw.
        {
            float heading, pitch, bank;
            mon->XFORM().getHPB(heading, pitch, bank);
            cur.body_yaw    = -heading;
            cur.torso_yaw   = cur.body_yaw;
            cur.torso_pitch = 0.f;
        }
    }

    // Reliable edges to all peers, not view-gated.
    if (!is_stalker)
    {
        const u8 act_now  = bm ? bm->xrr_action : u8(0);
        const u8 act_prev = prev.last_xrr_action;

        if (bm && act_now != act_prev)
        {
            // The mirror runs vanilla CControlJump itself from the resolved entry state.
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
            // CControllerPsyHit: the mirror advances its stages on eventAnimationEnd.
            else if (act_now == ControlCom::eComCustom1)
            {
                xrr_send_monster_control_edge(u16(host_id), MCE_PSY_HIT_BEGIN);
            }
            // The mirror reads m_threaten_anim / m_threaten_time from its own com_man.
            else if (act_now == ControlCom::eControlThreaten)
            {
                xrr_send_monster_control_edge(u16(host_id), MCE_THREATEN_BEGIN);
            }
        }

        prev.last_xrr_action = act_now;
    }

    // Drives the mirror's torso animation override.
    if (is_stalker
        && cur.planner_state != prev.planner_state
        && cur.planner_state != u8(-1))
    {
        XrrWriter pw;
        pw.w_u16(static_cast<u16>(host_id));
        pw.w_u8(cur.planner_state);
        queue_edge(host, XrrMsgType::STALKER_PLANNER_EDGE, pw.buf);
        prev.planner_state = cur.planner_state;
    }

    if (is_stalker)
    {
        // The empty baseline makes the first extraction ship the held weapon: the
        // spawn entry samples ActiveItem() before the engine draws anything, so
        // this send is what arms a mirror that comes online beside a peer.
        if (xr_strcmp(cur.weapon_section, prev.last_weapon_section.c_str()) != 0)
        {
            xrr_alife_send_npc_weapon_change(host, host_id, cur.weapon_section, cur.slot);
            prev.last_weapon_section = cur.weapon_section;
        }
    }
}

// One tick per call at most, so below 62.5 FPS the tick is the frame. The carry is
// capped at one period, or a backlog would tick every frame once FPS recovers.
static constexpr u32 XRR_TICK_PERIOD_MS = 16;

void XrrAiBroadcast::on_host_tick(XrrHost& host, u32 dt_ms)
{
    if (!g_pGameLevel) return;
    if (!host.net.has_active_peers()) return;

    auto* pm = host.net.get_player_manager();
    const u32 peer_count = static_cast<u32>(pm->peers().size());
    if (peer_count == 0) return;

    if (!m_alive_npcs_seeded)
    {
        backfill_alive_npcs(&host.net);
        m_alive_npcs_seeded = true;
    }

    m_accum += dt_ms;
    if (m_accum < XRR_TICK_PERIOD_MS) return;
    m_accum = _min(m_accum - XRR_TICK_PERIOD_MS, XRR_TICK_PERIOD_MS);
    ++m_tick;

    CTimerBase scan_timer;
    scan_timer.Start();

    // One transmit entry per ready peer.
    xr_vector<PeerTx>& tx = s_tick_tx;   // slot-reused: writer buffers stay warm
    u32 ntx = 0;
    // The peer maps its NET timestamps onto this timeline, so receive jitter
    // doesn't distort inter-sample dt.
    const u32 host_ms = Level().timeServer();
    for (const auto& peer : pm->peers())
    {
        if (!pm->is_ready(peer.netid)) continue;
        const u16 hid = host.net.dummies().avatar_id(peer.netid);
        if (hid == u16(-1)) continue;                          // proxy not registered yet
        CObject* dummy = Level().Objects.net_Find(hid);
        if (!dummy) continue;

        if (ntx == tx.size()) tx.emplace_back();
        PeerTx& peer_tx = tx[ntx++];
        peer_tx.netid = peer.netid;
        peer_tx.conn  = peer.conn;
        peer_tx.proxy_hid = hid;   // this receiver's own avatar — AIM_TARGET_SELF substitution
        peer_tx.pos   = dummy->Position();
        Fvector dir = dummy->Direction(); dir.y = 0.f;
        const float dm = dir.magnitude();
        if (dm > EPS_S) dir.div(dm); else dir.set(0.f, 0.f, 0.f);
        peer_tx.fwd   = dir;
        peer_tx.scoped = xrr_dummy_is_scoped(dummy);
        peer_tx.writer.buf.clear();                                       // reuse keeps capacity
        peer_tx.writer.w_u32(m_tick);
        peer_tx.writer.w_u32(host_ms);                                    // sender timeline
        peer_tx.writer.w_u16(0);                                          // entry count, patched at flush
        peer_tx.count = 0;
    }
    if (ntx == 0) return;
    if (tx.size() > ntx) tx.resize(ntx);                       // a peer left — drop its slot

    // Registry sweep: prune stale ids, keep NPCs due for at least one peer.
    // due_mask/geom_mask (bit i = tx[i]) carry the verdicts to the send loop so
    // relevance_skip runs once per (NPC, peer) per tick.
    VERIFY(tx.size() <= 32);  // masks are u32
    if (tx.size() > 32) tx.resize(32);   // release insurance: a shift past bit 31 is UB
    xr_vector<NpcEntry>& eligible = s_tick_eligible;
    eligible.clear();
    eligible.reserve(m_alive_npcs.size());

    xr_vector<u32>& to_prune = s_tick_to_prune;
    to_prune.clear();
    u32 npc_count = 0;
    float late_sum = 0.f, late_max = 0.f;
    u32 late_n = 0;

    for (auto& kv : m_alive_npcs)
    {
        const u32 host_id = kv.first;
        NpcClass& nc = kv.second;

        CObject* obj = Level().Objects.net_Find(static_cast<u16>(host_id));
        if (!obj) { to_prune.push_back(host_id); continue; }
        if (!obj->Local()) continue;
        if (host.net.dummies().is_dummy(static_cast<u16>(host_id))) continue;

        if (!nc.classified || nc.obj != obj)
            classify_npc(obj, nc);
        if (!nc.mon) { to_prune.push_back(host_id); continue; }
        CCustomMonster* mon = nc.mon;
        if (!mon->g_Alive() || mon->NET.empty()) continue;

        ++npc_count;

        const Fvector npc_pos = mon->Position();
        auto eit = m_peer_sent.find(host_id);
        u32 due_mask = 0, geom_mask = 0;
        bool fresh = false;
        float npc_late = 0.f;
        for (size_t pi = 0; pi < tx.size(); ++pi)
        {
            const PeerTx& peer_tx = tx[pi];
            PeerSentState* ps = nullptr;
            if (eit != m_peer_sent.end())
            {
                auto found = eit->second.find(peer_tx.netid);
                if (found != eit->second.end()) ps = &found->second;
            }
            bool geom_in = false;
            const u32 skip = relevance_skip(npc_pos, peer_tx.pos, peer_tx.fwd, peer_tx.scoped, m_tick,
                                            ps ? ps->last_in_tick : 0u, geom_in);
            if (geom_in) geom_mask |= (1u << pi);
            if (ps == nullptr)
            {
                due_mask |= (1u << pi);
                fresh = true;
            }
            else if (m_tick - ps->last_checked_tick >= skip)
            {
                due_mask |= (1u << pi);
                const float late = float(m_tick - ps->last_checked_tick) / float(skip);
                npc_late  = _max(npc_late, late);
                late_sum += late;
                late_max  = _max(late_max, late);
                ++late_n;
            }
            // Stamped here, not on the due path, or a band-parked NPC would age
            // out of its grace while sitting in the cone.
            if (geom_in && ps) ps->last_in_tick = m_tick;
        }
        if (due_mask)
            eligible.push_back({ host_id, mon, nc.is_stalker, due_mask, geom_mask, fresh, npc_late });
    }

    // Full prune: a surviving baseline would make a reused id look like a known entity.
    for (u32 pruned_id : to_prune)
        prune_entity(pruned_id);

    {
        XrrPerfStats& st = xrr_stats();
        st.bcast_npc      = npc_count;
        st.bcast_eligible = static_cast<u32>(eligible.size());
        st.bcast_scan_us  = u32(scan_timer.GetElapsed_sec() * 1000000.f);
        st.bcast_late_sum += late_sum;
        st.bcast_late_max  = _max(st.bcast_late_max, late_max);
        st.bcast_late_n   += late_n;
    }
    if (eligible.empty())
        return;

    CTimerBase extract_timer;
    extract_timer.Start();

    // Latest first, by each NPC's own interval, so overload slows every tier alike;
    // one order serves all peers, so with several it is the NPC's worst peer's.
    // Fresh pairs lead; finite lateness keeps the other peers' order through a join.
    std::sort(eligible.begin(), eligible.end(), [](const NpcEntry& first, const NpcEntry& second)
    {
        if (first.fresh != second.fresh) return first.fresh;
        return first.late > second.late;
    });

    u32 emitted = 0;
    for (const NpcEntry& entry : eligible)
    {
        if (emitted >= XRR_EXTRACT_CEIL) break;

        // Due only for full peers: left untouched, it stays due and grows later.
        bool room = false;
        for (size_t pi = 0; pi < tx.size() && !room; ++pi)
            room = (entry.due_mask & (1u << pi)) && peer_has_room(tx[pi]);
        if (!room) continue;

        AiEntityState cur;
        extract_and_dispatch_global(host, entry.host_id, entry.mon, entry.is_stalker, cur);
        ++emitted;
        // id 0 is every machine's own actor.
        if (cur.aim_target_host_id == 0)
            cur.aim_target_host_id = XRR_PARENT_HOST_ACTOR;

        auto& peer_map = m_peer_sent[entry.host_id];
        for (size_t pi = 0; pi < tx.size(); ++pi)
        {
            PeerTx& peer_tx = tx[pi];
            // Nothing feeding relevance_skip may mutate between the sweep and here.
            if (!(entry.due_mask & (1u << pi))) continue;         // not due this peer
            // Before the create-on-miss: a skip there would leave a zeroed
            // baseline, and the full first send would never happen.
            if (!peer_has_room(peer_tx)) continue;
            const bool is_new = (peer_map.find(peer_tx.netid) == peer_map.end());

            PeerSentState& ps = peer_map[peer_tx.netid];           // create-on-miss → is_new full mask
            // The sweep stamped only entries that already existed.
            if (is_new && (entry.geom_mask & (1u << pi))) ps.last_in_tick = m_tick;

            // A receiver has no mirror of its own avatar, so an aim at it ships as
            // XRR_AIM_TARGET_SELF. cur is shared across peers: restore on every exit.
            const u16 saved_aim = cur.aim_target_host_id;
            if (saved_aim != 0xFFFF && static_cast<u32>(saved_aim) == peer_tx.proxy_hid)
                cur.aim_target_host_id = XRR_AIM_TARGET_SELF;

            u16 mask = compute_delta_mask(cur, ps, is_new, entry.is_stalker);
            if (mask == 0)
            {
                if (m_tick - ps.last_sent_tick < HEARTBEAT_TICKS)
                {
                    // Keeps this (NPC, peer) out of extraction until its band
                    // interval elapses.
                    ps.last_checked_tick = m_tick;
                    cur.aim_target_host_id = saved_aim;
                    continue;                                    // per-peer heartbeat
                }
                mask = AI_POS | AI_YAW | AI_AIM | AI_HEALTH | AI_FLAGS;
            }
            // The bulk is unreliable: an edge-only bit is lost with its packet.
            if (entry.is_stalker) mask |= AI_TORCH;
            else              mask |= AI_AIM_TARGET;

            write_state_wire(peer_tx.writer, static_cast<u16>(entry.host_id), mask, cur);
            update_cache(ps, cur, m_tick);
            cur.aim_target_host_id = saved_aim;
            ++peer_tx.count;
        }
    }
    {
        XrrPerfStats& st = xrr_stats();
        const u32 extract_us = u32(extract_timer.GetElapsed_sec() * 1000000.f);
        st.bcast_extract_us_sum += extract_us;
        st.bcast_extract_us_max  = _max(st.bcast_extract_us_max, extract_us);
        ++st.bcast_extract_ticks;
    }

    // NoNagle: sent this frame instead of held to coalesce with later messages.
    u32 bytes_max = 0;
    for (PeerTx& peer_tx : tx)
    {
        if (peer_tx.count == 0) continue;
        pstor_patch_u16(peer_tx.writer.buf, 8, peer_tx.count);   // count sits after u32 tick + u32 host_ms
        bytes_max = _max(bytes_max, static_cast<u32>(peer_tx.writer.buf.size()));
        host.net.send_rpc_to_conn_unreliable(peer_tx.conn, XrrMsgType::ALIFE_NPC_STATE_BULK, peer_tx.writer.buf,
                                             /*no_nagle=*/true);
    }

    XrrPerfStats& st = xrr_stats();
    st.bcast_emitted   = emitted;
    st.bcast_bytes_max = _max(st.bcast_bytes_max, bytes_max);
}
