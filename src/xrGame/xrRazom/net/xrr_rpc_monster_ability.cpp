#include "stdafx.h"
#include "pch_script.h"
#include "xrr_rpc_monster_ability.h"
#include "../sync/xrr_telekinesis_sync.h"
#include "xrr_net_manager.h"
#include "xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "Level.h"
#include "Actor.h"
#include "Actor_Flags.h"   // GodMode() (ME_CONTROL_POWER_HIT)
#include "Inventory.h"     // CInventory::Action (ME_CONTROL_POWER_HIT disarm)
#include "ActorCondition.h"
#include "CharacterPhysicsSupport.h"
#include "PHMovementControl.h"
#include "HudManager.h"
#include "../xrEngine/CameraBase.h"
#include "CameraEffector.h"
#include "ActorEffector.h"
#include "ai/monsters/controller/controller.h"          // ME_CONTROL_HIT: effector params + head sound
#include "ai/monsters/controller/controller_psy_hit_effector.h"
#include "ai/monsters/burer/burer.h"
#include "ai/monsters/bloodsucker/bloodsucker.h"
#include "ai/monsters/poltergeist/poltergeist.h"
#include "ai/monsters/bloodsucker/bloodsucker_vampire_effector.h"
#include "ai/monsters/ai_monster_utils.h"
#include "ai/monsters/ai_monster_effector.h"
#include "ParticlesPlayer.h"
#include "ParticlesObject.h"
#include "../mirror/xrr_mirror_registry.h"
#include "../sync/xrr_sync_uid.h"   // xrr_uid_for_host_id — never-recycled monster identity
#include "xr_level_controller.h"

// ── Host-side: send ability effect to a specific peer ───────────────────────

void xrr_send_monster_ability_effect(u32 proxy_host_id,
                                     u32 source_host_id,
                                     u8  effect_type,
                                     u8  intensity,
                                     float param1,
                                     float dir_x, float dir_y, float dir_z)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    u64 peer_netid = mgr->player_dummy_peer_netid(proxy_host_id);
    if (peer_netid == 0) return;

    XrrWriter w;
    w.w_u32(xrr_uid_for_host_id(source_host_id));   // never-recycled monster identity
    w.w_u8(effect_type);
    w.w_u8(intensity);
    w.w_f32(param1);
    w.w_f32(dir_x);
    w.w_f32(dir_y);
    w.w_f32(dir_z);

    mgr->send_rpc_to(peer_netid, XrrMsgType::MONSTER_ABILITY_EFFECT, w.buf);
}

void xrr_broadcast_monster_ability_effect(u32 source_host_id,
                                          u8  effect_type,
                                          u8  intensity,
                                          float param1,
                                          float dir_x, float dir_y, float dir_z)
{
    XrrNetManager* mgr = XrrNetManager::get();
    // Session gate: SOLO must not mint uid-map entries for every poltergeist
    // flame/death (same class as the script-anim / control-edge senders).
    if (!mgr || !mgr->is_host() || !mgr->is_session_active()) return;

    XrrWriter w;
    w.w_u32(xrr_uid_for_host_id(source_host_id));   // never-recycled monster identity
    w.w_u8(effect_type);
    w.w_u8(intensity);
    w.w_f32(param1);
    w.w_f32(dir_x);
    w.w_f32(dir_y);
    w.w_f32(dir_z);

    mgr->send_rpc_all(XrrMsgType::MONSTER_ABILITY_EFFECT, w.buf);
}

// Host → specific peer: poltergeist per-peer detection factor.  Thin wrapper over
// the proxy-routed sender; carries the 0..1 factor in param1.  Called from
// CPoltergeist::update_detection on the host.
void xrr_send_polter_detection(u16 source_host_id, u16 proxy_host_id, float factor)
{
    xrr_send_monster_ability_effect(u32(proxy_host_id), u32(source_host_id),
                                    ME_POLTER_DETECT, 0, factor, 0.f, 0.f, 0.f);
}

// ── Peer-side state ─────────────────────────────────────────────────────────

static bool s_psy_hit_active  = false;
static bool s_vampire_active  = false;

// ── Gravi wave projectile simulation ────────────────────────────────────────

struct GraviWaveState
{
    Fvector  from;
    Fvector  dir;
    float    total_dist;
    float    cur_dist;
    float    speed;
    float    step;
    float    next_particle_dist;
    shared_str particle;
    u32      last_time;
};

static xr_vector<GraviWaveState> s_active_waves;

// ── Timed looped-particle cleanup ──────────────────────────────────────────

struct TimedParticle
{
    CParticlesObject* ps;
    u32               destroy_time;
};

static xr_vector<TimedParticle> s_timed_particles;

static ref_sound s_tube_start;
static ref_sound s_tube_pull;
static ref_sound s_tube_hit_left;
static ref_sound s_tube_hit_right;

static void ensure_tube_sounds()
{
    if (!s_tube_start._handle())
    {
        s_tube_start.create("monsters\\controller\\controller_first_hit", st_Effect, sg_SourceType);
        s_tube_pull.create("monsters\\controller\\controller_whoosh", st_Effect, sg_SourceType);
        s_tube_hit_left.create("monsters\\controller\\controller_final_hit_l", st_Effect, sg_SourceType);
        s_tube_hit_right.create("monsters\\controller\\controller_final_hit_r", st_Effect, sg_SourceType);
    }
}

static void stop_tube_sounds()
{
    if (s_tube_start._feedback())    s_tube_start.stop();
    if (s_tube_pull._feedback())     s_tube_pull.stop();
    if (s_tube_hit_left._feedback()) s_tube_hit_left.stop();
    if (s_tube_hit_right._feedback()) s_tube_hit_right.stop();
}

static void cleanup_psy_hit()
{
    if (!s_psy_hit_active) return;
    s_psy_hit_active = false;

    stop_tube_sounds();

    if (!Actor()) return;

    HUD().SetRenderable(true);

    Actor()->Cameras().RemoveCamEffector(eCEControllerPsyHit);

    NET_Packet P;
    Actor()->u_EventGen(P, GEG_PLAYER_WEAPON_HIDE_STATE, Actor()->ID());
    P.w_u16(INV_STATE_BLOCK_ALL);
    P.w_u8(u8(false));
    Actor()->u_EventSend(P);
}

static void cleanup_vampire()
{
    if (!s_vampire_active) return;
    s_vampire_active = false;

    if (!Actor()) return;

    HUD().SetRenderable(true);
    Actor()->set_inventory_disabled(false);

    Actor()->Cameras().RemoveCamEffector(eCEVampire);

    NET_Packet P;
    Actor()->u_EventGen(P, GEG_PLAYER_WEAPON_HIDE_STATE, Actor()->ID());
    P.w_u16(INV_STATE_BLOCK_ALL);
    P.w_u8(u8(false));
    Actor()->u_EventSend(P);
}

// ── Peer-side: receive and apply ────────────────────────────────────────────

void xrr_apply_monster_ability_effect(XrrReader& rd)
{
    if (!Actor() || !Actor()->g_Alive()) return;

    u32 source_uid   = rd.r_u32();   // never-recycled monster identity (was source_host_id)
    u8  effect_type  = rd.r_u8();
    u8  intensity    = rd.r_u8();
    f32 param1       = rd.r_f32();
    f32 dir_x        = rd.r_f32();
    f32 dir_y        = rd.r_f32();
    f32 dir_z        = rd.r_f32();

    switch (effect_type)
    {
    case ME_GRAVI_HIT:
    {
        Fvector dir = { dir_x, dir_y, dir_z };
        float impulse = param1;

        XrrNetManager* mgr = XrrNetManager::get();
        if (mgr)
        {
            u16 mirror_id = mgr->mirrors().client_id_by_uid(source_uid);
            CObject* src = (mirror_id != u16(-1)) ? Level().Objects.net_Find(mirror_id) : nullptr;
            CBurer* burer = src ? smart_cast<CBurer*>(src) : nullptr;
            if (burer && burer->particle_gravi_wave)
            {
                Fvector from = burer->Position();
                from.y += 0.5f;
                Fvector to = Actor()->Position();
                to.y += 0.5f;
                Fvector wave_dir;
                wave_dir.sub(to, from);
                float dist = wave_dir.magnitude();
                if (dist > 0.1f)
                {
                    wave_dir.div(dist);
                    GraviWaveState ws;
                    ws.from          = from;
                    ws.dir           = wave_dir;
                    ws.total_dist    = dist;
                    ws.cur_dist      = 0.f;
                    ws.speed         = burer->m_gravi.speed;
                    ws.step          = burer->m_gravi.step;
                    ws.next_particle_dist = 0.f;
                    ws.particle      = burer->particle_gravi_wave;
                    ws.last_time     = Device.dwTimeGlobal;
                    s_active_waves.push_back(ws);
                }
            }
        }

        if (auto* phys = Actor()->character_physics_support())
            if (auto* mc = phys->movement())
                mc->ApplyImpulse(dir, Actor()->GetMass() * impulse);
        break;
    }

    case ME_PSY_START:
    {
        s_psy_hit_active = true;

        // Block weapons
        NET_Packet P;
        Actor()->u_EventGen(P, GEG_PLAYER_WEAPON_HIDE_STATE, Actor()->ID());
        P.w_u16(INV_STATE_BLOCK_ALL);
        P.w_u8(u8(true));
        Actor()->u_EventSend(P);

        // Camera effector: pull toward controller position (sent via dir)
        Fvector src_pos  = Actor()->cam_Active()->vPosition;
        Fvector tgt_pos  = { dir_x, dir_y, dir_z };

        float const actor_psy_immunity = Actor()->conditions().GetHitImmunity(
            ALife::eHitTypeTelepatic);

        Fvector pull_dir;
        pull_dir.sub(tgt_pos, src_pos);
        float dist = pull_dir.magnitude();
        pull_dir.normalize();
        Fvector eff_tgt;
        eff_tgt.mad(src_pos, pull_dir, 0.01f + actor_psy_immunity * (dist - 4.8f));

        float base_fov = g_fov;
        float dest_fov = g_fov - (g_fov - 10.f) * actor_psy_immunity;

        float duration = param1;
        if (duration < 0.5f) duration = 3.f;

        Actor()->Cameras().AddCamEffector(
            xr_new<CControllerPsyHitCamEffector>(
                eCEControllerPsyHit, src_pos, eff_tgt, duration,
                base_fov, dest_fov));

        // Physics impulse
        Fvector impulse_dir;
        impulse_dir.sub(src_pos, tgt_pos);
        impulse_dir.normalize();
        float h, p;
        impulse_dir.getHP(h, p);
        impulse_dir.setHP(h, p + PI_DIV_3);
        if (auto* phys = Actor()->character_physics_support())
            if (auto* mc = phys->movement())
                mc->ApplyImpulse(impulse_dir, Actor()->GetMass() * 530.f);

        HUD().SetRenderable(false);

        ensure_tube_sounds();
        s_tube_start.play_at_pos(Actor(), Fvector().set(0.f, 0.f, 0.f), sm_2D);
        s_tube_pull.play_at_pos(Actor(), Fvector().set(0.f, 0.f, 0.f), sm_2D);
        break;
    }

    case ME_PSY_END:
        cleanup_psy_hit();
        ensure_tube_sounds();
        s_tube_hit_left.play_at_pos(Actor(), Fvector().set(-1.f, 0.f, 1.f), sm_2D);
        s_tube_hit_right.play_at_pos(Actor(), Fvector().set(1.f, 0.f, 1.f), sm_2D);
        break;

    case ME_VAMPIRE_START:
    {
        s_vampire_active = true;

        NET_Packet P;
        Actor()->u_EventGen(P, GEG_PLAYER_WEAPON_HIDE_STATE, Actor()->ID());
        P.w_u16(INV_STATE_BLOCK_ALL);
        P.w_u8(u8(true));
        Actor()->u_EventSend(P);

        HUD().SetRenderable(false);
        Actor()->set_inventory_disabled(true);

        XrrNetManager* mgr = XrrNetManager::get();
        if (mgr)
        {
            u16 mirror_id = mgr->mirrors().client_id_by_uid(source_uid);
            CObject* src = (mirror_id != u16(-1)) ? Level().Objects.net_Find(mirror_id) : nullptr;
            CAI_Bloodsucker* bs = src ? smart_cast<CAI_Bloodsucker*>(src) : nullptr;
            if (bs)
            {
                Fvector bs_head = get_head_position(bs);
                Fvector actor_head = get_head_position(Actor());
                Actor()->Cameras().AddCamEffector(
                    xr_new<CVampireCameraEffector>(6.0f, bs_head, actor_head));
                Actor()->Cameras().AddPPEffector(
                    xr_new<CVampirePPEffector>(bs->pp_vampire_effector, 6.0f));
            }
        }
        break;
    }

    case ME_VAMPIRE_END:
        cleanup_vampire();
        break;

    case ME_GRAVI_PREPARE:
    {
        XrrNetManager* mgr = XrrNetManager::get();
        if (mgr)
        {
            u16 mirror_id = mgr->mirrors().client_id_by_uid(source_uid);
            CObject* src = (mirror_id != u16(-1)) ? Level().Objects.net_Find(mirror_id) : nullptr;
            CBurer* burer = src ? smart_cast<CBurer*>(src) : nullptr;
            if (burer && burer->particle_gravi_prepare)
            {
                Actor()->CParticlesPlayer::StartParticles(
                    burer->particle_gravi_prepare,
                    Fvector().set(0.0f, 0.1f, 0.0f),
                    Actor()->ID());
            }
        }
        break;
    }

    case ME_GRAVI_PREPARE_END:
    {
        XrrNetManager* mgr = XrrNetManager::get();
        if (mgr)
        {
            u16 mirror_id = mgr->mirrors().client_id_by_uid(source_uid);
            CObject* src = (mirror_id != u16(-1)) ? Level().Objects.net_Find(mirror_id) : nullptr;
            CBurer* burer = src ? smart_cast<CBurer*>(src) : nullptr;
            if (burer && burer->particle_gravi_prepare)
            {
                Actor()->CParticlesPlayer::StopParticles(
                    burer->particle_gravi_prepare, BI_NONE, true);
            }
        }
        break;
    }

    case ME_CONTROL_HIT:
    {
        // Controller melee psy-shock landed on OUR avatar: replay control_hit()'s
        // local-actor FX block (camera shake + PP effector + in-head sound) on
        // this peer's screen, reading the params off the local controller mirror.
        XrrNetManager* mgr = XrrNetManager::get();
        if (!mgr) break;

        u16 mirror_id = mgr->mirrors().client_id_by_uid(source_uid);
        CObject* src = (mirror_id != u16(-1)) ? Level().Objects.net_Find(mirror_id) : nullptr;
        CController* ctrl = src ? smart_cast<CController*>(src) : nullptr;
        if (!ctrl) break;

        const SAttackEffector& e = ctrl->xrr_control_hit_effector();
        Actor()->Cameras().AddCamEffector(xr_new<CMonsterEffectorHit>(
            e.ce_time, e.ce_amplitude, e.ce_period_number, e.ce_power));
        Actor()->Cameras().AddPPEffector(xr_new<CMonsterEffector>(
            e.ppi, e.time, e.time_attack, e.time_release));

        Fvector pos = Actor()->Position();
        pos.y += 1.5f;
        ref_sound& snd = ctrl->xrr_control_hit_sound();
        if (snd._feedback()) snd.stop();
        snd.play_at_pos(Actor(), pos);
        break;
    }

    case ME_CONTROL_POWER_HIT:
    {
        // Controller melee stamina drain + disarm (HitEntity's local-actor block)
        // applied to OUR actor: power/inventory are local state, the host relays
        // param1 = the controller's m_stamina_hit and we replay the vanilla block.
        if (GodMode()) break;
        const float stamina_hit = param1;
        Actor()->conditions().PowerHit(stamina_hit, false);
        if (Actor()->conditions().GetPower() < stamina_hit)
        {
            if (!Actor()->inventory().Action((u16)kDROP, CMD_STOP))
                Actor()->g_PerformDrop();
        }
        break;
    }

    case ME_STOMP_HIT:
    {
        float hv = param1;
        clamp(hv, 0.f, 1.f);
        if (hv < 0.01f) break;

        Actor()->Cameras().AddCamEffector(
            xr_new<CMonsterEffectorHit>(0.5f, 1.5f * hv, 3.0f, 1.0f * hv));

        SPPInfo ppi;
        ppi.duality.h     = 0.02f;
        ppi.duality.v     = 0.02f;
        ppi.gray           = 0.5f;
        ppi.blur           = 0.5f;
        ppi.noise.intensity = 0.5f;
        ppi.noise.grain     = 1.0f;
        ppi.noise.fps       = 30.f;
        ppi.color_base.set(0.7f, 0.7f, 0.7f);
        ppi.color_gray.set(0.5f, 0.5f, 0.5f);
        ppi.color_add.set(0.0f, 0.0f, 0.0f);
        Actor()->Cameras().AddPPEffector(
            xr_new<CMonsterEffector>(ppi, 1.0f, 0.3f, 0.5f, hv));

        if (Actor()->cam_Active())
        {
            Actor()->cam_Active()->Move(Random.randI(2) ? kRIGHT : kLEFT, Random.randF(0.3f * hv));
            Actor()->cam_Active()->Move(Random.randI(2) ? kUP : kDOWN,    Random.randF(0.3f * hv));
        }

        Actor()->lock_accel_for(2000);

        // Impact sound at the monster's position
        {
            XrrNetManager* mgr = XrrNetManager::get();
            if (mgr)
            {
                u16 mirror_id = mgr->mirrors().client_id_by_uid(source_uid);
                CObject* src = (mirror_id != u16(-1)) ? Level().Objects.net_Find(mirror_id) : nullptr;
                if (src)
                {
                    LPCSTR sect = src->cNameSect().c_str();
                    if (pSettings->line_exist(sect, "sound_threaten_hit"))
                    {
                        static ref_sound s_stomp_hit;
                        s_stomp_hit.create(pSettings->r_string(sect, "sound_threaten_hit"), st_Effect, sg_SourceType);
                        s_stomp_hit.play_at_pos(src, src->Position());
                    }
                }
            }
        }
        break;
    }

    case ME_POLTER_FLAME:
    {
        Fvector flame_pos = { param1, dir_x, dir_y };
        Fvector flame_dir;
        flame_dir.sub(Actor()->Position(), flame_pos);
        float flame_mag = flame_dir.magnitude();
        if (flame_mag > 0.01f)
            flame_dir.div(flame_mag);
        else
            flame_dir.set(0.f, 1.f, 0.f);

        LPCSTR fire_particle = nullptr;
        LPCSTR prep_particle = nullptr;
        u32 fire_duration = 6000;
        XrrNetManager* mgr = XrrNetManager::get();
        if (mgr)
        {
            u16 mirror_id = mgr->mirrors().client_id_by_uid(source_uid);
            CObject* src = (mirror_id != u16(-1)) ? Level().Objects.net_Find(mirror_id) : nullptr;
            if (src)
            {
                LPCSTR sect = src->cNameSect().c_str();
                if (pSettings->line_exist(sect, "flame_particles_fire"))
                    fire_particle = pSettings->r_string(sect, "flame_particles_fire");
                if (pSettings->line_exist(sect, "flame_particles_prepare"))
                    prep_particle = pSettings->r_string(sect, "flame_particles_prepare");
                if (pSettings->line_exist(sect, "flame_fire_time_delay"))
                    fire_duration = pSettings->r_u32(sect, "flame_fire_time_delay") +
                                    pSettings->r_u32(sect, "flame_fire_time_play");

            }
        }

        Fmatrix xf;
        xf.identity();
        xf.k.set(flame_dir);
        Fvector::generate_orthonormal_basis_normalized(xf.k, xf.j, xf.i);
        xf.translate_over(flame_pos);

        if (prep_particle)
        {
            CParticlesObject* ps = CParticlesObject::Create(prep_particle, TRUE);
            ps->SetXFORM(xf);
            ps->Play(false);
        }
        if (fire_particle)
        {
            CParticlesObject* ps = CParticlesObject::Create(fire_particle, FALSE);
            ps->SetXFORM(xf);
            ps->Play(false);
            TimedParticle tp;
            tp.ps = ps;
            tp.destroy_time = Device.dwTimeGlobal + fire_duration;
            s_timed_particles.push_back(tp);
        }
        break;
    }

    case ME_POLTER_DEATH:
    {
        LPCSTR death_particle = nullptr;
        // pos is the host's authoritative death location (m_current_position +
        // target_height, packed by CPolterSpecialAbility::on_die). Use it as-is — the
        // mirror is only consulted for the particle SECTION, never the position. An
        // invisible poltergeist tracks m_current_position separately from its streamed
        // Position(), so deriving the spot from src->Position() put the blood burst
        // somewhere other than where the peer actually killed it.
        Fvector pos = { param1, dir_x, dir_y };
        XrrNetManager* mgr = XrrNetManager::get();
        if (mgr)
        {
            u16 mirror_id = mgr->mirrors().client_id_by_uid(source_uid);
            CObject* src = (mirror_id != u16(-1)) ? Level().Objects.net_Find(mirror_id) : nullptr;
            if (src)
            {
                LPCSTR sect = src->cNameSect().c_str();
                if (pSettings->line_exist(sect, "Particles_Death"))
                    death_particle = pSettings->r_string(sect, "Particles_Death");
            }
        }

        if (death_particle)
        {
            Fmatrix xf;
            xf.identity();
            xf.k.set(0.f, 1.f, 0.f);
            Fvector::generate_orthonormal_basis_normalized(xf.k, xf.j, xf.i);
            xf.translate_over(pos);

            CParticlesObject* ps = CParticlesObject::Create(death_particle, TRUE);
            ps->SetXFORM(xf);
            ps->Play(false);
        }
        break;
    }

    case ME_POLTER_DETECT:
    {
        // Host-authoritative per-peer detection factor for this poltergeist.  Store it
        // on the mirror; its update_detection (mirror branch) applies the screen tint +
        // radar visibility to THIS peer's local actor using the same vanilla machinery
        // the host uses for itself.  Single source of truth — the mirror never
        // self-accumulates detection (it's AI-gated, so it would otherwise be wrong).
        XrrNetManager* mgr = XrrNetManager::get();
        if (mgr)
        {
            u16 mirror_id = mgr->mirrors().client_id_by_uid(source_uid);
            CObject* src = (mirror_id != u16(-1)) ? Level().Objects.net_Find(mirror_id) : nullptr;
            if (CPoltergeist* polter = smart_cast<CPoltergeist*>(src))
                polter->xrr_set_detection_factor(param1);
        }
        break;
    }

    case ME_PSYDOG_AURA_ON:
    case ME_PSYDOG_AURA_OFF:
        break;

    default:
        Msg("[xrRazom][RPC] Unknown monster ability effect type 0x%02X", effect_type);
        break;
    }
}

void xrr_tick_gravi_waves()
{
    u32 now = Device.dwTimeGlobal;

    for (int i = static_cast<int>(s_active_waves.size()) - 1; i >= 0; --i)
    {
        GraviWaveState& ws = s_active_waves[i];
        u32 dt = now - ws.last_time;
        if (dt == 0) continue;
        ws.last_time = now;

        float advance = ws.speed * float(dt) / 1000.f;
        ws.cur_dist += advance;

        while (ws.next_particle_dist <= ws.cur_dist && ws.next_particle_dist <= ws.total_dist)
        {
            Fvector p;
            p.mad(ws.from, ws.dir, ws.next_particle_dist);
            Fmatrix xf;
            xf.identity();
            xf.k.set(ws.dir);
            Fvector::generate_orthonormal_basis_normalized(xf.k, xf.j, xf.i);
            xf.translate_over(p);
            CParticlesObject* ps = CParticlesObject::Create(*ws.particle, TRUE);
            ps->SetXFORM(xf);
            ps->Play(false);
            ws.next_particle_dist += ws.step;
        }

        if (ws.cur_dist >= ws.total_dist)
        {
            s_active_waves.erase(s_active_waves.begin() + i);
        }
    }

    for (int j = static_cast<int>(s_timed_particles.size()) - 1; j >= 0; --j)
    {
        if (now >= s_timed_particles[j].destroy_time)
        {
            CParticlesObject::Destroy(s_timed_particles[j].ps);
            s_timed_particles.erase(s_timed_particles.begin() + j);
        }
    }
}

void xrr_cleanup_monster_ability_effects()
{
    cleanup_psy_hit();
    cleanup_vampire();
    s_active_waves.clear();
    for (auto& tp : s_timed_particles)
        CParticlesObject::Destroy(tp.ps);
    s_timed_particles.clear();
    xrr_tele_cleanup_peer_effects();
}

// ── Bridge functions for bloodsucker vampire (called from template code) ────

void xrr_on_vampire_start(u16 target_id, u16 source_id)
{
    xrr_send_monster_ability_effect(u32(target_id), u32(source_id), ME_VAMPIRE_START, 0, 0.f, 0.f, 0.f, 0.f);
}

void xrr_on_vampire_end(u16 target_id, u16 source_id)
{
    xrr_send_monster_ability_effect(u32(target_id), u32(source_id), ME_VAMPIRE_END, 0, 0.f, 0.f, 0.f, 0.f);
}
