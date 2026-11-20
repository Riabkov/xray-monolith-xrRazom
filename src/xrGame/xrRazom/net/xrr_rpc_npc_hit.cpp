#include "stdafx.h"
#include "pch_script.h"
#include "xrr_net_manager.h"
#include "xrr_rpc_npc_hit.h"
#include "xrr_net_rpc.h"
#include "xrr_dispatch_ctx.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_hit_wire.h"
#include "../core/xrr_engine_bridge.h"
#include "../sync/xrr_relation_sync.h"
#include "Level.h"
#include "entity_alive.h"
#include "Hit.h"
#include "Actor.h"
#include "ActorEffector.h"
#include "CameraEffector.h"
#include "UIGameCustom.h"
#include "../xrEngine/CameraBase.h"
#include "CustomMonster.h"
#include "CustomZone.h"
#include "ai/stalker/ai_stalker.h"
#include "ai/monsters/basemonster/base_monster.h"
#include "memory_manager.h"
#include "hit_memory_manager.h"
#include "script_callback_ex.h"
#include "script_game_object.h"
#include "script_hit.h"
#include "../../xrphysics/PhysicsShell.h"
#include <cmath>

// PEER_NPC_HIT's trailer: the damage factor each before-hit consumer applied on
// the peer, keyed per consumer so the host re-applies it at that consumer alone.
namespace
{
    constexpr u8 MAX_HIT_SCALES = 4;

    struct HitScales
    {
        u32   key[MAX_HIT_SCALES];
        float factor[MAX_HIT_SCALES];
        u8    scale_count = 0;

        void write(XrrWriter& writer) const
        {
            writer.w_u8(scale_count);
            for (u8 i = 0; i < scale_count; ++i)
            {
                writer.w_u32(key[i]);
                writer.w_f32(factor[i]);
            }
        }

        // A factor of 0 is a consumer zeroing the hit and is kept.
        static HitScales read(XrrReader& rd)
        {
            HitScales scales;
            const u8 count = rd.r_u8();
            for (u8 i = 0; i < count && rd.good(); ++i)
            {
                const u32   key    = rd.r_u32();
                const float factor = rd.r_f32();
                if (scales.scale_count == MAX_HIT_SCALES || !std::isfinite(factor) || factor < 0.f) continue;
                scales.key[scales.scale_count]    = key;
                scales.factor[scales.scale_count] = factor;
                ++scales.scale_count;
            }
            return scales;
        }

        int find(u32 key_hash) const
        {
            for (u8 i = 0; i < scale_count; ++i)
                if (key[i] == key_hash) return i;
            return -1;
        }
    };

    HitScales*       s_declared = nullptr;   // peer: current across raise_before_hit
    const HitScales* s_relayed  = nullptr;   // host: current across the relayed Hit()

    u32 scale_key(pcstr key) { return crc32(key, static_cast<u32>(xr_strlen(key))); }
}

void xrr_hit_scale_declare(pcstr key, float factor)
{
    HitScales* scales = s_declared;
    if (!scales || !key) return;

    const u32 key_hash = scale_key(key);
    const int at = scales->find(key_hash);
    if (at >= 0)
    {
        scales->factor[at] *= factor;
        return;
    }
    if (scales->scale_count == MAX_HIT_SCALES)
    {
        Msg("![xrRazom] hit scale '%s' dropped: %u consumers already declared", key, MAX_HIT_SCALES);
        return;
    }
    scales->key[scales->scale_count]    = key_hash;
    scales->factor[scales->scale_count] = factor;
    ++scales->scale_count;
}

float xrr_hit_scale_relayed(pcstr key)
{
    const HitScales* scales = s_relayed;
    if (!scales || !key) return 1.f;
    const int at = scales->find(scale_key(key));
    return at >= 0 ? scales->factor[at] : 1.f;
}

// PEER_NPC_HIT, host side: the peer's proxy is the attacker, so damage and the
// goodwill cascade run on the host.
void xrr_handle_peer_npc_hit(XrrUp& up)
{
    if (!g_pGameLevel) return;

    XrrReader& rd = up.rd;
    const u64 sender_netid   = rd.r_u64();
    const u16 target_id      = rd.r_u16();
    const XrrHitWire wire    = XrrHitWire::read(rd);
    const HitScales scales   = HitScales::read(rd);
    if (!rd.good()) return;   // a short read hands back a zero direction

    XrrNetManager& net = up.host.net;
    if (!xrr_sent_by(up, sender_netid, "PEER_NPC_HIT")) return;

    const u16 attacker_host_id = net.dummies().avatar_id(sender_netid);
    if (attacker_host_id == u16(-1))
    {
        Msg("![xrRazom] PEER_NPC_HIT: no proxy for peer %llu (pre-CLIENT_READY?)", sender_netid);
        return;
    }

    // id 0 is the host's own actor.
    if (target_id == 0) return;
    CObject* target_raw = Level().Objects.net_Find(target_id);
    CEntityAlive* target = smart_cast<CEntityAlive*>(target_raw);
    if (!target) return;

    // A shot corpse: the host owns the ragdoll, and CORPSE_POSE streams the shove back.
    if (!target->g_Alive())
    {
        if (CPhysicsShell* shell = target->PPhysicsShell())
            if (shell->isActive())
            {
                const u16 elem = (wire.bone == u16(-1)) ? 0 : wire.bone;
                Fvector zero; zero.set(0.f, 0.f, 0.f);
                shell->applyHit(zero, wire.dir, wire.impulse, elem, ALife::eHitTypeStrike);
            }
        return;
    }

    CObject* attacker = Level().Objects.net_Find(attacker_host_id);
    if (!attacker) return;

    SHit hit = wire.to_shit(attacker);

    // The invulnerable flag encodes only the HOST actor's `actor_true_enemy`
    // relation; a relayed hit is judged against the peer's proxy instead.
    CCustomMonster* mon_target  = smart_cast<CCustomMonster*>(target);
    CEntityAlive*   attacker_ea = smart_cast<CEntityAlive*>(attacker);
    const bool host_invuln    = mon_target && mon_target->invulnerable();
    const bool proxy_is_enemy = attacker_ea && target->is_relation_enemy(attacker_ea);

    // A stalker runs its before-hit listeners ahead of the invulnerability gate,
    // a monster behind it: only the monster's hit is dead on arrival.
    CAI_Stalker* stalker_target = smart_cast<CAI_Stalker*>(target);
    if (host_invuln && !proxy_is_enemy && !stalker_target)
        return;

    const bool bypass_gate = host_invuln && proxy_is_enemy;

    if (bypass_gate)
        mon_target->set_invulnerable_direct(false);

    const float hp_before      = target->GetfHealth();
    const u32   hit_time_before = stalker_target ? stalker_target->memory().hit().last_hit_time() : 0u;

    const HitScales* const outer_scales = s_relayed;
    s_relayed = &scales;
    target->Hit(&hit);
    s_relayed = outer_scales;

    if (bypass_gate && mon_target && target->g_Alive())
        mon_target->set_invulnerable_direct(true);

    // Only an applied hit is echoed. Armour can absorb a stalker's whole loss, so
    // the hit-memory stamp is the witness too. Missed: a second stalker hit in the
    // same tick, and a can_be_harmed=false monster. A hit the invulnerability rule
    // refused is never echoed.
    const bool refused = host_invuln && !bypass_gate;
    const bool applied = !refused && (target->GetfHealth() < hp_before ||
        (stalker_target && stalker_target->memory().hit().last_hit_time() != hit_time_before));

    if (applied)
    {
        // GetHealthLost is valid only here: a refused hit leaves the previous value.
        XrrWriter echo;
        echo.w_u16(target_id);
        echo.w_f32(target->GetfHealth());
        echo.w_f32(_max(target->conditions().GetHealthLost(), 0.f));
        wire.write(echo);
        net.send_rpc_to(sender_netid, XrrMsgType::PEER_NPC_HIT_ECHO, echo.buf);
    }

    // Coalesced: this runs once per bullet under sustained fire.
    xrr_request_relation_sync(attacker_host_id);
}

// Read on the host only: the host's value alone decides whether PvP damage lands.
static bool xrr_friendly_fire()
{
    XrrNetManager* mgr = XrrNetManager::get();
    return mgr && mgr->friendly_fire();
}

static void apply_actor_hit(const XrrHitWire& wire)
{
    CObject* actor = Level().CurrentEntity();
    CEntityAlive* ea = smart_cast<CEntityAlive*>(actor);
    if (!ea || !ea->g_Alive()) return;

    // Self as attacker: Hit skips the goodwill cascade when whoID == ID().
    SHit hit = wire.to_shit(ea);
    ea->Hit(&hit);
}

// PEER_ACTOR_HIT (PvP): arrives at the host first; the host forwards it to the
// victim's peer unless the victim is the host.
void xrr_handle_peer_actor_hit_up(XrrUp& up)
{
    if (!g_pGameLevel) return;

    const u64 sender_netid = up.rd.r_u64();
    const u64 target_netid = up.rd.r_u64();
    const XrrHitWire wire  = XrrHitWire::read(up.rd);
    if (!up.rd.good()) return;

    // The host sits on every PvP path, so its cvar is the whole friendly-fire rule.
    if (!xrr_friendly_fire()) return;

    if (target_netid != up.host.net.get_my_snetid())
    {
        XrrWriter writer;
        writer.w_u64(sender_netid);
        writer.w_u64(target_netid);
        wire.write(writer);
        up.host.net.send_rpc_to(target_netid, XrrMsgType::PEER_ACTOR_HIT, writer.buf);
        return;
    }

    apply_actor_hit(wire);
}

void xrr_handle_peer_actor_hit_down(XrrDown& down)
{
    if (!g_pGameLevel) return;

    down.rd.r_u64();   // attacker
    down.rd.r_u64();   // target
    const XrrHitWire wire = XrrHitWire::read(down.rd);
    if (!down.rd.good()) return;

    apply_actor_hit(wire);
}

// The CBaseMonster::HitEntity effects that only run on the monster's machine.
static void xrr_apply_monster_hit_fx(CActor* actor, const CObject* monster, float power,
                                     const Fvector& hit_dir)
{
    if (CurrentGameUI())
    {
        StaticDrawableWrapper* claws = CurrentGameUI()->AddCustomStatic("monster_claws", false);
        if (claws)
        {
            float h1, p1;
            Device.vCameraDirection.getHP(h1, p1);
            Fvector hd = hit_dir;
            hd.mul(-1);
            float heading = -h1 + hd.getH();
            claws->wnd()->SetHeading(heading);
            Fvector2 wnd_pos = claws->wnd()->GetWndPos();
            wnd_pos.y += 400.0f * _cos(heading);
            wnd_pos.x += 500.0f * _sin(heading);
            claws->wnd()->SetWndPos(wnd_pos);
        }
    }

    CEffectorCam* ce = actor->Cameras().GetCamEffector((ECamEffectorType)effBigMonsterHit);
    const shared_str& monster_sect = monster->cNameSect();
    if (!ce && pSettings->line_exist(monster_sect, "actor_hit_effect"))
    {
        Fvector cam_pos, cam_dir, cam_norm;
        actor->cam_Active()->Get(cam_pos, cam_dir, cam_norm);
        cam_dir.normalize_safe();

        Fvector ndir = hit_dir;
        ndir.normalize_safe();

        float ang_diff = angle_difference(cam_dir.getH(), ndir.getH());
        Fvector cp;
        cp.crossproduct(cam_dir, ndir);
        bool bUp = (cp.y > 0.0f);

        int id = -1;
        float _s1 = PI_DIV_8;
        float _s2 = _s1 + PI_DIV_4;
        float _s3 = _s2 + PI_DIV_4;
        float _s4 = _s3 + PI_DIV_4;

        if (ang_diff <= _s1)                          id = 2;
        else if (ang_diff > _s1 && ang_diff <= _s2)   id = bUp ? 5 : 7;
        else if (ang_diff > _s2 && ang_diff <= _s3)   id = bUp ? 3 : 1;
        else if (ang_diff > _s3 && ang_diff <= _s4)   id = bUp ? 4 : 6;
        else                                          id = 0;

        string64 sect_name;
        xr_sprintf(sect_name, "%s_%d", pSettings->r_string(monster_sect, "actor_hit_effect"), id);
        AddEffector(actor, effBigMonsterHit, sect_name, power);
    }

    actor->lock_accel_from_monster_hit(power);
}

// NPC_HIT_PEER: a hit on this peer's proxy, applied to the local actor. Power is
// as the original SHit carried it, before invulnerability zeroing.
void xrr_handle_npc_hit_peer(XrrDown& down)
{
    XrrReader& rd = down.rd;
    const u16   attacker_id      = rd.r_u16();   // 0 = no / non-NPC attacker
    const XrrHitWire wire        = XrrHitWire::read(rd);
    if (!rd.good()) return;

    if (!g_pGameLevel) return;

    CObject* actor = Level().CurrentEntity();
    CEntityAlive* ea = smart_cast<CEntityAlive*>(actor);
    if (!ea || !ea->g_Alive()) return;

    CObject* attacker = nullptr;
    if (attacker_id != 0)
        attacker = down.peer.net.mirrors().resolve_obj(attacker_id);
    if (!attacker) attacker = ea;  // self fallback: damage applies, no cascade

    SHit hit = wire.to_shit(attacker);
    ea->Hit(&hit);

    // Vanilla raises these only from CBaseMonster::HitEntity with draw_hit_marks, and
    // every such call is a Wound with the monster as its own weapon.
    if (static_cast<ALife::EHitType>(wire.hit_type) == ALife::eHitTypeWound
        && wire.weapon == attacker_id
        && smart_cast<CBaseMonster*>(attacker))
    {
        CActor* local_actor = smart_cast<CActor*>(ea);
        if (local_actor) xrr_apply_monster_hit_fx(local_actor, attacker, wire.power, wire.dir);
    }
}

// PEER_NPC_HIT_ECHO: damage is the host's, so the mirror only takes the health
// and raises eHit the way vanilla's stalker and monster sites do.
void xrr_handle_peer_npc_hit_echo(XrrReader& rd)
{
    const u16 target_id   = rd.r_u16();
    const float health    = rd.r_f32();
    const float lost      = rd.r_f32();
    const XrrHitWire wire = XrrHitWire::read(rd);
    if (!rd.good() || !g_pGameLevel) return;

    CObject* target = Level().Objects.net_Find(target_id);
    if (!xrr_is_npc_mirror(target)) return;

    CCustomMonster* victim = smart_cast<CCustomMonster*>(target);
    CGameObject* who = smart_cast<CGameObject*>(Level().CurrentEntity());
    if (!victim || !victim->g_Alive() || !who) return;

    // Only lowered: the NPC stream may be newer. Kept above zero: NPC_DIED calls
    // Die() only on a mirror that is still g_Alive().
    if (health < victim->GetfHealth())
        victim->SetfHealth(_max(health, EPS));

    const bool stalker = smart_cast<CAI_Stalker*>(victim) != nullptr;
    if (!stalker && (wire.bone == BI_NONE || health <= 0.f)) return;

    // CEntity::Hit gives a monster's eHit the health lost and the direction
    // inverted into the victim's frame; a stalker's gets the raw hit.
    float amount = 100.f * wire.power;
    Fvector dir  = wire.dir;
    if (!stalker)
    {
        amount = lost;
        Fmatrix inv;
        inv.invert(victim->XFORM());
        inv.transform_dir(dir, wire.dir);
        dir.invert();
    }

    victim->callback(GameObject::eHit)(
        victim->lua_game_object(),
        amount,
        dir,
        who->lua_game_object(),
        static_cast<s16>(wire.bone));
}

// The hitter's half of the before-hit functor (impact FX, perks, XP). The
// CScriptHit is discarded: every mutation and veto is the host's.
static void raise_before_hit(CGameObject* victim, const SHit& hit)
{
    CCustomMonster* creature = smart_cast<CCustomMonster*>(victim);
    if (!creature || !creature->g_Alive()) return;
    if (!smart_cast<const CGameObject*>(hit.who)) return;   // CScriptHit derefs it

    pcstr name = smart_cast<CAI_Stalker*>(victim) ? "_G.CAI_Stalker__BeforeHitCallback"
                                                  : "_G.CBaseMonster__BeforeHitCallback";
    luabind::functor<bool> funct;
    if (!ai().script_engine().functor(name, funct)) return;

    CScriptHit lua_hit(&hit);
    funct(victim->lua_game_object(), &lua_hit, hit.boneID);
}

// PEER_NPC_HIT send. Runs ahead of the mirror's own invulnerability gate: the
// host arbitrates that against the peer.
void xrr_on_mirror_hit(CGameObject* victim, const SHit& hit)
{
    XrrPeer* peer = xrr_peer();
    if (!peer) return;

    const u16 target_id = victim->ID();

    // Corpses too: the host shoves the authoritative ragdoll.
    if (!xrr_is_npc_mirror(victim)) return;

    if (!g_pGameLevel) return;
    CObject* local_actor = Level().CurrentEntity();
    if (!local_actor || hit.who != local_actor) return;

    // The outer buffer is restored so a hit issued from inside the chain cannot clobber it.
    HitScales scales;
    HitScales* const outer_scales = s_declared;
    s_declared = &scales;
    raise_before_hit(victim, hit);
    s_declared = outer_scales;

    XrrWriter writer;
    writer.w_u64(peer->net.get_my_snetid());
    writer.w_u16(target_id);
    XrrHitWire::from(hit).write(writer);
    scales.write(writer);

    peer->net.send_to_host_reliable(XrrMsgType::PEER_NPC_HIT, writer.buf);
}

// Reported unconditionally: the friendly-fire rule is the host's to apply.
void xrr_send_peer_actor_hit(u16 target_id, const SHit& hit)
{
    XrrPeer* peer = xrr_peer();
    if (!peer) return;

    if (!peer->net.dummies().is_dummy(target_id)) return;

    if (!g_pGameLevel) return;
    CObject* local_actor = Level().CurrentEntity();
    if (!local_actor || hit.who != local_actor) return;

    // netid_to_id is the only owner map a peer has.
    u64 target_netid = 0;
    for (const auto& kv : peer->net.dummies().netid_to_id())
        if (kv.second == target_id) { target_netid = kv.first; break; }
    if (target_netid == 0) return;

    XrrWriter writer;
    writer.w_u64(peer->net.get_my_snetid());
    writer.w_u64(target_netid);
    XrrHitWire::from(hit).write(writer);

    peer->net.send_to_host_reliable(XrrMsgType::PEER_ACTOR_HIT, writer.buf);
}

// NPC_HIT_PEER send: the player the proxy stands for takes the hit.
void xrr_relay_npc_hit_to_peer(u16 proxy_id, const SHit& hit)
{
    XrrHost* host = xrr_host();
    if (!host) return;

    if (!host->net.dummies().is_dummy(proxy_id)) return;

    // The peer's actor already runs the synced zone itself; relaying would double
    // the damage.
    if (smart_cast<CCustomZone*>(hit.who)) return;

    if (!g_pGameLevel) return;
    CObject* local_actor = Level().CurrentEntity();
    if (hit.who == local_actor && !xrr_friendly_fire()) return;

    const u32 attacker_id = hit.who ? static_cast<u32>(hit.who->ID()) : 0u;

    if (attacker_id != 0)
        xrr_debug_log_npc_attitude(static_cast<u16>(attacker_id), proxy_id);

    const u64 peer_netid = host->net.dummies().peer_netid(proxy_id);
    if (peer_netid == 0) return;

    XrrWriter writer;
    writer.w_u16(static_cast<u16>(attacker_id));   // 0 = no / non-NPC attacker
    XrrHitWire::from(hit).write(writer);
    host->net.send_rpc_to(peer_netid, XrrMsgType::NPC_HIT_PEER, writer.buf);
}
