#include "stdafx.h"
#include "pch_script.h"
#include "xrr_rpc_monster_ability.h"
#include "../sync/xrr_telekinesis_sync.h"
#include "xrr_net_manager.h"
#include "xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "Level.h"
#include "Actor.h"
#include "Actor_Flags.h"
#include "Inventory.h"
#include "ActorCondition.h"
#include "CharacterPhysicsSupport.h"
#include "PHMovementControl.h"
#include "HudManager.h"
#include "../xrEngine/CameraBase.h"
#include "CameraEffector.h"
#include "ActorEffector.h"
#include "ai/monsters/controller/controller.h"
#include "ai/monsters/controller/controller_psy_hit_effector.h"
#include "ai/monsters/burer/burer.h"
#include "ai/monsters/bloodsucker/bloodsucker.h"
#include "ai/monsters/poltergeist/poltergeist.h"
#include "ai/monsters/pseudogigant/pseudo_gigant.h"
#include "ai/monsters/bloodsucker/bloodsucker_vampire_effector.h"
#include "ai/monsters/ai_monster_utils.h"
#include "ai/monsters/ai_monster_effector.h"
#include "ParticlesPlayer.h"
#include "ParticlesObject.h"
#include "../Include/xrRender/Kinematics.h"
#include "../mirror/xrr_mirror_registry.h"
#include "xr_level_controller.h"

// param1 and dir are four floats whose meaning is the sub-action's; the names
// are the common case, not a contract.
struct XrrMonsterAbilityWire
{
    u16     source     { 0 };   // host id of the source; a mirror on the peer
    u8      effect_type{ 0 };
    float   param1     { 0.f };
    Fvector dir        { 0.f, 0.f, 0.f };

    static XrrMonsterAbilityWire from(u32 source_host_id, u8 effect_type,
                                      float param1, float dir_x, float dir_y, float dir_z)
    {
        XrrMonsterAbilityWire fx;
        fx.source      = static_cast<u16>(source_host_id);
        fx.effect_type = effect_type;
        fx.param1      = param1;
        fx.dir.set(dir_x, dir_y, dir_z);
        return fx;
    }

    void write(XrrWriter& w) const
    {
        w.w_u16(source);
        w.w_u8(effect_type);
        w.w_f32(param1);
        w.w_vec3(dir);
    }

    bool read(XrrReader& rd)
    {
        source      = rd.r_u16();
        effect_type = rd.r_u8();
        param1      = rd.r_f32();
        dir         = rd.r_vec3();
        return rd.good();
    }
};

void xrr_send_monster_ability_effect(u32 proxy_host_id,
                                     u32 source_host_id,
                                     u8  effect_type,
                                     float param1,
                                     float dir_x, float dir_y, float dir_z)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    u64 peer_netid = mgr->dummies().peer_netid(proxy_host_id);
    if (peer_netid == 0) return;

    XrrWriter w;
    XrrMonsterAbilityWire::from(source_host_id, effect_type,
                                param1, dir_x, dir_y, dir_z).write(w);
    mgr->send_rpc_to(peer_netid, XrrMsgType::MONSTER_ABILITY_EFFECT, w.buf);
}

void xrr_broadcast_monster_ability_effect(u32 source_host_id,
                                          u8  effect_type,
                                          float param1,
                                          float dir_x, float dir_y, float dir_z)
{
    XrrNetManager* mgr = XrrNetManager::get();
    // Session gate: is_host() is true in solo, and solo must not broadcast.
    if (!mgr || !mgr->is_host() || !mgr->is_session_active()) return;

    XrrWriter w;
    XrrMonsterAbilityWire::from(source_host_id, effect_type,
                                param1, dir_x, dir_y, dir_z).write(w);
    mgr->send_rpc_all(XrrMsgType::MONSTER_ABILITY_EFFECT, w.buf);
}

// Avatars are kept out of the stomp's object blast, so this is their only stomp.
// The target is sent regardless of range, as vanilla does: past dist_max the
// value clamps to zero but the slowdown still lands.
void xrr_on_pseudogiant_stomp(u16 gigant_id, const Fvector& pos,
                              float kick_damage, float dist_max, u16 target_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host() || !mgr->is_session_active() || !g_pGameLevel) return;

    for (const u32 proxy_id : mgr->dummies().host_ids())
    {
        CObject* avatar = Level().Objects.net_Find(static_cast<u16>(proxy_id));
        if (!avatar) continue;

        const float d = avatar->Position().distance_to(pos);
        if (d >= dist_max && proxy_id != target_id) continue;

        float hv = kick_damage - kick_damage * d / dist_max;
        clamp(hv, 0.f, 1.f);
        xrr_send_monster_ability_effect(proxy_id, gigant_id, ME_STOMP_HIT, hv, 0.f, 0.f, 0.f);
    }
}

void xrr_send_polter_detection(u16 source_host_id, u16 proxy_host_id, float factor)
{
    xrr_send_monster_ability_effect(u32(proxy_host_id), u32(source_host_id),
                                    ME_POLTER_DETECT, factor, 0.f, 0.f, 0.f);
}

static bool s_psy_hit_active  = false;
static bool s_vampire_active  = false;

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

// `to` is vanilla's target_pos, already lifted 0.5 m. The wave itself is
// host-simulated; this draws only its particle trail.
static void launch_gravi_wave(CBurer& burer, const Fvector& to)
{
    if (!burer.particle_gravi_wave) return;

    Fvector from = burer.Position();
    from.y += 0.5f;
    Fvector wave_dir;
    wave_dir.sub(to, from);
    const float dist = wave_dir.magnitude();
    if (dist <= 0.1f) return;
    wave_dir.div(dist);

    GraviWaveState ws;
    ws.from               = from;
    ws.dir                = wave_dir;
    ws.total_dist         = dist;
    ws.cur_dist           = 0.f;
    ws.speed              = burer.m_gravi.speed;
    ws.step               = burer.m_gravi.step;
    ws.next_particle_dist = 0.f;
    ws.particle           = burer.particle_gravi_wave;
    ws.last_time          = Device.dwTimeGlobal;
    s_active_waves.push_back(ws);
}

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

void xrr_apply_monster_ability_effect(XrrReader& rd)
{
    if (!Actor() || !Actor()->g_Alive()) return;

    XrrMonsterAbilityWire fx;
    if (!fx.read(rd)) return;

    switch (fx.effect_type)
    {
    case ME_GRAVI_WAVE:
    {
        // Broadcast at launch; the hit, if any, arrives as ME_GRAVI_HIT.
        XrrNetManager* mgr = XrrNetManager::get();
        CObject* src = mgr ? mgr->mirrors().resolve_obj(fx.source) : nullptr;
        if (CBurer* burer = src ? smart_cast<CBurer*>(src) : nullptr)
            launch_gravi_wave(*burer, fx.dir);
        break;
    }

    case ME_GRAVI_HIT:
    {
        if (auto* phys = Actor()->character_physics_support())
            if (auto* mc = phys->movement())
                mc->ApplyImpulse(fx.dir, Actor()->GetMass() * fx.param1);
        break;
    }

    case ME_PSY_START:
    {
        s_psy_hit_active = true;

        NET_Packet P;
        Actor()->u_EventGen(P, GEG_PLAYER_WEAPON_HIDE_STATE, Actor()->ID());
        P.w_u16(INV_STATE_BLOCK_ALL);
        P.w_u8(u8(true));
        Actor()->u_EventSend(P);

        // dir carries the controller position.
        Fvector src_pos  = Actor()->cam_Active()->vPosition;
        Fvector tgt_pos  = fx.dir;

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

        float duration = fx.param1;
        if (duration < 0.5f) duration = 3.f;

        Actor()->Cameras().AddCamEffector(
            xr_new<CControllerPsyHitCamEffector>(
                eCEControllerPsyHit, src_pos, eff_tgt, duration,
                base_fov, dest_fov));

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
            CObject* src = mgr->mirrors().resolve_obj(fx.source);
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
            CObject* src = mgr->mirrors().resolve_obj(fx.source);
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
            CObject* src = mgr->mirrors().resolve_obj(fx.source);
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
        // control_hit()'s local-actor FX, with params read off the local mirror.
        XrrNetManager* mgr = XrrNetManager::get();
        if (!mgr) break;

        CObject* src = mgr->mirrors().resolve_obj(fx.source);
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
        // param1 = the controller's m_stamina_hit.
        if (GodMode()) break;
        const float stamina_hit = fx.param1;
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
        // The whole stomp, damage included, run as vanilla's player block on the
        // local mirror so the jump test runs where the jump happens.
        CActor* actor = Actor();
        float hv = fx.param1;
        clamp(hv, 0.f, 1.f);

        XrrNetManager* mgr = XrrNetManager::get();
        CObject* src = mgr ? mgr->mirrors().resolve_obj(fx.source) : nullptr;
        if (CPseudoGigant* gigant = src ? smart_cast<CPseudoGigant*>(src) : nullptr)
        {
            // Ahead of the jump test, as vanilla: a player in the air still hears it.
            Fvector snd_pos = gigant->Position();
            snd_pos.y += 0.1f;
            gigant->xrr_threaten_hit_sound().play_at_pos(gigant, snd_pos);
            gigant->stomp_player(actor, hv);
            break;
        }

        // No mirror here, but the host applied nothing: land the bare hit.
        if ((actor->MovingState() & ACTOR_DEFS::mcJump) != 0) break;
        Fvector dir;      dir.set(0.f, 1.f, 0.f);
        Fvector bone_pos; bone_pos.set(0.f, 0.f, 0.f);
        SHit hit(hv, dir, actor,
                 smart_cast<IKinematics*>(actor->Visual())->LL_GetBoneRoot(), bone_pos,
                 80.f * actor->character_physics_support()->movement()->GetMass(),
                 ALife::eHitTypeStrike, 0.f, false);
        actor->Hit(&hit);
        break;
    }

    case ME_POLTER_FLAME:
    {
        Fvector flame_pos = { fx.param1, fx.dir.x, fx.dir.y };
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
            CObject* src = mgr->mirrors().resolve_obj(fx.source);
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
        // The host's spot, never the mirror's: an invisible poltergeist's
        // m_current_position differs from its streamed Position().
        Fvector pos = { fx.param1, fx.dir.x, fx.dir.y };
        XrrNetManager* mgr = XrrNetManager::get();
        if (mgr)
        {
            CObject* src = mgr->mirrors().resolve_obj(fx.source);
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
        // The mirror never self-accumulates detection: it is AI-gated.
        XrrNetManager* mgr = XrrNetManager::get();
        if (mgr)
        {
            CObject* src = mgr->mirrors().resolve_obj(fx.source);
            if (CPoltergeist* polter = smart_cast<CPoltergeist*>(src))
                polter->xrr_set_detection_factor(fx.param1);
        }
        break;
    }

    case ME_PSYDOG_AURA_ON:
    case ME_PSYDOG_AURA_OFF:
        break;

    default:
        Msg("[xrRazom][RPC] Unknown monster ability effect type 0x%02X", fx.effect_type);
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
    // Drop, never Destroy: at level teardown remove_objects() has already
    // destroyed every particle we created (remove_on_game_load).
    s_timed_particles.clear();
    xrr_tele_cleanup_peer_effects();
}

void xrr_on_vampire_start(u16 target_id, u16 source_id)
{
    xrr_send_monster_ability_effect(u32(target_id), u32(source_id), ME_VAMPIRE_START, 0.f, 0.f, 0.f, 0.f);
}

void xrr_on_vampire_end(u16 target_id, u16 source_id)
{
    xrr_send_monster_ability_effect(u32(target_id), u32(source_id), ME_VAMPIRE_END, 0.f, 0.f, 0.f, 0.f);
}
