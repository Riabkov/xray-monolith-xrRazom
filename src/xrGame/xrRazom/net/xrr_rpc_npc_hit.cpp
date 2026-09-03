#include "stdafx.h"
#include "pch_script.h"
#include "xrr_net_manager.h"
#include "xrr_net_rpc.h"
#include "xrr_rpc_pda.h"                 // STAT_INCREMENT for a peer's monster kill
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"   // xrr_friendly_fire — the host-side PvP gate
#include "../sync/xrr_relation_sync.h"
#include "../player/xrr_peer_avatar.h"   // CXrrPeerAvatar — relayed-hit weapon id
#include "Level.h"
#include "entity_alive.h"
#include "Hit.h"
#include "Actor.h"
#include "Inventory.h"                      // avatar ActiveItem() — relayed-hit weapon id
#include "ActorEffector.h"
#include "CameraEffector.h"
#include "UIGameCustom.h"
#include "../xrEngine/CameraBase.h"
#include "CustomMonster.h"                  // invulnerable() / set_invulnerable_direct() on the host target
#include "CustomZone.h"                     // anomaly-hit filter in xrr_relay_npc_hit_to_peer
#include "ai/stalker/ai_stalker.h"          // CAI_Stalker — classify kill as stalker vs monster
#include "../../xrphysics/PhysicsShell.h"   // CPhysicsShell::applyHit — corpse-shot ragdoll shove

// ── PEER_NPC_HIT host-side handler ───────────────────────────────────────────
// Called from xrr_dispatch_alife_msg when the host receives a PEER_NPC_HIT from
// a peer. Resolves the peer's proxy as the attacker, builds SHit, and calls
// target->Hit() on the host's authoritative NPC so damage, wound state, and the
// faction goodwill cascade (RELATION_REGISTRY::ATTACK) run on the host.
//
// Wire layout (peer → host, reliable):
//   u64  sender_netid   — peer's own Steam netid (resolves to proxy host_id)
//   u16  target_id      — the NPC's id (shared id space: same on both machines)
//   f32  power          — hit damage (post eHitTypeWound_2 fix, pre bone-scale)
//   f32  dir.x/y/z      — world-space hit direction
//   u16  bone_id        — hit bone (BI_NONE = 0xFFFF if unknown)
//   u8   hit_type       — ALife::EHitType ordinal
//   f32  impulse        — physics impulse for ragdoll

void xrr_handle_peer_npc_hit(XrrReader& rd)
{
    if (!g_pGameLevel) return;

    const u64 sender_netid   = rd.r_u64();
    const u16 target_id      = rd.r_u16();   // host id of the NPC the peer shot
    const float power        = rd.r_f32();
    Fvector dir;
    dir.x = rd.r_f32(); dir.y = rd.r_f32(); dir.z = rd.r_f32();
    const u16 bone_id        = rd.r_u16();
    const u8  hit_type_raw   = rd.r_u8();
    const float impulse      = rd.r_f32();

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    // Resolve attacker: peer's host-side proxy stalker.
    const u32 attacker_host_id = mgr->player_dummy_host_id(sender_netid);
    if (attacker_host_id == 0)
    {
        Msg("![xrRazom] PEER_NPC_HIT: no proxy for peer %llu (pre-CLIENT_READY?)", sender_netid);
        return;
    }

    // id 0 is the HOST's own actor — never a peer-hittable NPC (see the
    // matching refusal in PEER_NPC_KILLED).
    if (target_id == 0) return;
    CObject* target_raw = Level().Objects.net_Find(target_id);
    CEntityAlive* target = smart_cast<CEntityAlive*>(target_raw);
    if (!target) return;

    // Corpse branch: the peer shot a dead body. The host owns the ragdoll, so we
    // shove it here and let CORPSE_POSE stream the reaction back. Pure physics —
    // no damage / goodwill / kill-credit (it's already dead). Keeps the live-NPC
    // path below byte-for-byte unchanged.
    if (!target->g_Alive())
    {
        if (CPhysicsShell* shell = target->PPhysicsShell())
            if (shell->isActive())
            {
                const u16 elem = (bone_id == u16(-1)) ? 0 : bone_id;
                Fvector zero; zero.set(0.f, 0.f, 0.f);
                shell->applyHit(zero, dir, impulse, elem, ALife::eHitTypeStrike);
            }
        return;
    }

    // Resolve attacker game object.
    CObject* attacker = Level().Objects.net_Find(static_cast<u16>(attacker_host_id));
    if (!attacker) return;

    // Build SHit. p_in_bone_space is not synced — zero is safe: it is used for
    // wound-placement rendering on the hit entity, not for damage calculation.
    Fvector bone_pos; bone_pos.set(0.f, 0.f, 0.f);
    SHit hit(power, dir, attacker, bone_id, bone_pos,
             impulse, static_cast<ALife::EHitType>(hit_type_raw),
             /*armor_piercing=*/0.f, /*aim_bullet=*/false);

    // The ctor zeroes weaponID, and id 0 is the HOST's actor, not nil — a script
    // reading shit.weapon_id would take it for a weapon. 0xFFFF reads as nil.
    // Strapped keeps the slung weapon as ActiveItem, so it must not count here:
    // a bare-handed melee hit would otherwise carry the rifle's id.
    hit.weaponID = 0xFFFF;
    if (CXrrPeerAvatar* avatar = smart_cast<CXrrPeerAvatar*>(attacker))
        if (!avatar->xrr_weapon_strapped())
            if (PIItem active = avatar->inventory().ActiveItem())
                hit.weaponID = active->object_id();

    // ── Per-attacker invulnerability ─────────────────────────────────────────────
    // Vanilla invulnerability (`[logic] invulnerable = {!actor_true_enemy} true, false`)
    // is per-LOCAL-actor: an important NPC is killable only by someone it considers a
    // true enemy. The host's single m_invulnerable flag only encodes the HOST actor's
    // relation. For a relayed PEER hit we judge against the PEER instead: if the target
    // is invulnerable to the host but the proxy is the target's enemy (the peer provoked
    // it — e.g. attacked its faction), open the engine gate for this one authoritative
    // hit so the peer can provoke-and-kill independently of the host.
    // target->is_relation_enemy(proxy) == `npc:relation(proxy) >= enemy`, the relation
    // clause of actor_true_enemy (xr_conditions.script). Normal (non-protected) NPCs have
    // invulnerable()==false and take the unconditional path.
    CCustomMonster* mon_target  = smart_cast<CCustomMonster*>(target);
    CEntityAlive*   attacker_ea = smart_cast<CEntityAlive*>(attacker);
    const bool host_invuln    = mon_target && mon_target->invulnerable();
    const bool proxy_is_enemy = attacker_ea && target->is_relation_enemy(attacker_ea);

    // Protected NPC that neither the host nor this peer has provoked — drop the hit,
    // exactly as vanilla CCustomMonster::Hit does for a non-true-enemy attacker.
    if (host_invuln && !proxy_is_enemy)
        return;

    // When the peer (but not the host) has provoked it, temporarily open the gate for
    // this authoritative hit. Restored right after; the host's update_invulnerability
    // recomputes the flag from the host-actor relation next tick regardless.
    const bool bypass_gate = host_invuln && proxy_is_enemy;

    if (bypass_gate)
        mon_target->set_invulnerable_direct(false);

    target->Hit(&hit);

    if (bypass_gate && mon_target && target->g_Alive())
        mon_target->set_invulnerable_direct(true);

    // Goodwill cascade fires inside CEntityAlive::Hit → RELATION_REGISTRY::Action(proxy, target, ATTACK).
    // The cascade guard in relation_registry_actions.cpp now recognises proxy players.
    //
    // Rank/rep credit does NOT ride this handler. The ATTACK cascade grants rep
    // per hit, and a lethal hit only flips g_Alive() here — KillEntity → Die →
    // the KILL cascade (rank_kill_points) runs on the victim's NEXT update tick,
    // outside any window this handler could measure. All of it lands on the
    // PROXY over time, and the peer cannot self-credit any of it (its mirror hit
    // path relays-and-returns; mirror deaths are self-Die) — so the periodic
    // PEER_PROGRESS_DELTA tick forwards the proxy's rank/rep drift instead
    // (forward_progress_delta, xrr_relation_sync.cpp).

    // The KILL cascade (when it runs on the victim's update tick) treats the proxy
    // exactly like the host actor: personal goodwill toward the victim's squad + a
    // rank bump, and — like vanilla — NO community-goodwill change (every faction's sympathy is 0.0 in
    // game_relations.ltx, so the sympathy-gated ChangeCommunityGoodwill in
    // RELATION_REGISTRY::Action never fires). We deliberately do NOT add a synthetic
    // community-goodwill penalty here: an earlier build did (-2000 per kill "so the UI
    // reflects the hostility"), which floored the proxy at the -3000 community limit after
    // a couple of kills and baked into the sidecar — a disguised peer then read as hostile
    // to a faction the equally-killing host actor stayed neutral to. Dropping it makes the
    // proxy behave identically to the host actor and to single-player.
    if (!target->g_Alive())
    {
        // Credit the peer's monster-kill COUNTER (PDA Statistics). Count-only:
        // engine rank/rep ride PEER_PROGRESS_DELTA (see above — the KILL cascade
        // hasn't even run yet at this point); the peer's increment_statistic
        // applies the stat's own default (killed_monsters rank=5).
        //
        // Stalker victims are NOT credited here. Their vanilla counter +
        // faction classification (killed_stalkers, killed_stalkers_e/f/n) come
        // from the host's own npc_on_death_callback, which xrr_patch_common
        // wraps to forward the result to the peer — one classifier, vanilla's,
        // so a mod moving game_relations' thresholds moves peer kills too.
        // Monsters have no counterpart there — bind_monster's death_callback
        // owns their counter, and its avatar branch declines the CActor-derived
        // avatar on the same IsStalker gate — so they stay here.
        if (!smart_cast<CAI_Stalker*>(target))
            xrr_pda_send_stat_increment(mgr, sender_netid, "killed_monsters",
                                        1, /*rank_delta=*/0, /*rep_delta=*/0);
    }

    // Sync resulting relation state to the owning peer (coalesced — this
    // handler runs once per bullet under sustained fire).
    xrr_request_relation_sync(static_cast<u16>(attacker_host_id));
}

// ── NPC_HIT_PEER peer-side handler ───────────────────────────────────────────
// Called on the peer when the host relays a hit on the peer's player-dummy proxy.
// Applies the hit to the local actor so the peer takes actual damage from NPCs.
//
// Wire layout (host → peer, reliable):
//   u16  attacker_id        — host id of the attacking NPC (0 = none / non-NPC)
//   f32  power              — raw hit power (from original SHit, before invulnerability zeroing)
//   f32  dir.x/y/z          — world-space hit direction
//   u16  bone_id            — hit bone (BI_NONE = 0xFFFF if unknown)
//   u8   hit_type           — ALife::EHitType ordinal
//   f32  impulse            — physics impulse

// ── PEER_ACTOR_HIT handler (PvP) ──────────────────────────────────────────────
// The shooter is always a peer, so the message always arrives at the host first.
// The VICTIM, however, is whichever player's avatar the peer shot — the host in a
// 2-player session, but possibly another peer once there are 3+. The host applies
// the hit to its own actor only when target_netid is its own; otherwise it forwards
// the message verbatim to the owning peer, which applies it locally through this
// same handler. No goodwill cascade between players (per design — PvP is
// intentional friendly fire).
//
// Wire layout (peer → host, then optionally host → victim peer, reliable):
//   u64  sender_netid   — shooter's Steam netid (informational; the relay is trusted)
//   u64  target_netid   — victim player's Steam netid (host snetid when the host is hit)
//   f32  power
//   f32  dir.x/y/z
//   u16  bone_id
//   u8   hit_type
//   f32  impulse

void xrr_handle_peer_actor_hit(XrrReader& rd)
{
    if (!g_pGameLevel) return;

    const u64 sender_netid = rd.r_u64();
    const u64 target_netid = rd.r_u64();
    const float power      = rd.r_f32();
    Fvector dir;
    dir.x = rd.r_f32(); dir.y = rd.r_f32(); dir.z = rd.r_f32();
    const u16 bone_id      = rd.r_u16();
    const u8  hit_type_raw = rd.r_u8();
    const float impulse    = rd.r_f32();

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    // The whole friendly-fire rule, in one place. The host sits on every PvP
    // path — peer→host, peer→host→peer, and its own shots through
    // xrr_relay_npc_hit_to_peer — so gating here is complete. A client's own
    // cvar is inert in session (vanilla-MP shape: server rules, client cvars);
    // it only governs the sessions that machine hosts.
    if (mgr->is_host() && !xrr_friendly_fire()) return;

    // Not aimed at us — forward to the victim peer. Without this the host's own
    // actor ate every peer-on-peer bullet in a 3+-player session.
    if (mgr->is_host() && target_netid != mgr->get_my_snetid())
    {
        XrrWriter w;
        w.w_u64(sender_netid);
        w.w_u64(target_netid);
        w.w_f32(power);
        w.w_f32(dir.x); w.w_f32(dir.y); w.w_f32(dir.z);
        w.w_u16(bone_id);
        w.w_u8(hit_type_raw);
        w.w_f32(impulse);
        mgr->send_rpc_to(target_netid, XrrMsgType::PEER_ACTOR_HIT, w.buf);
        return;
    }

    CObject* actor = Level().CurrentEntity();
    CEntityAlive* ea = smart_cast<CEntityAlive*>(actor);
    if (!ea || !ea->g_Alive()) return;

    // Self-attack semantics: pass the local actor as attacker. Skips faction
    // goodwill cascade (Hit short-circuits goodwill when whoID == ID()).
    Fvector bone_pos; bone_pos.set(0.f, 0.f, 0.f);
    SHit hit(power, dir, ea, bone_id, bone_pos,
             impulse, static_cast<ALife::EHitType>(hit_type_raw),
             /*armor_piercing=*/0.f, /*aim_bullet=*/false);
    ea->Hit(&hit);
}

// Replicates the visual effects from CBaseMonster::HitEntity that only run on
// the monster's machine: claw overlay, camera shake, and movement lock.
static void xrr_apply_monster_hit_fx(CActor* actor, float power, const Fvector& hit_dir)
{
    // 1. monster_claws — directional blood/scratch overlay
    if (CurrentGameUI())
    {
        StaticDrawableWrapper* s = CurrentGameUI()->AddCustomStatic("monster_claws", false);
        if (s)
        {
            float h1, p1;
            Device.vCameraDirection.getHP(h1, p1);
            Fvector hd = hit_dir;
            hd.mul(-1);
            float d = -h1 + hd.getH();
            s->wnd()->SetHeading(d);
            Fvector2 wnd_pos = s->wnd()->GetWndPos();
            wnd_pos.y += 400.0f * _cos(d);
            wnd_pos.x += 500.0f * _sin(d);
            s->wnd()->SetWndPos(wnd_pos);
        }
    }

    // 2. effBigMonsterHit — directional camera shake + bloody.ppe postprocess
    CEffectorCam* ce = actor->Cameras().GetCamEffector((ECamEffectorType)effBigMonsterHit);
    if (!ce)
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
        xr_sprintf(sect_name, "effector_monster_hit_%d", id);
        AddEffector(actor, effBigMonsterHit, sect_name, power);
    }

    // 3. Movement lock proportional to damage (max 2 s).
    float time_to_lock = power * 2.f;
    clamp(time_to_lock, 0.f, 2.f);
    actor->lock_accel_for(u32(time_to_lock * 1000.f));
}

void xrr_handle_npc_hit_peer(lua_State* /*L*/, XrrReader& rd)
{
    const u16   attacker_id      = rd.r_u16();   // 0 = no / non-NPC attacker
    const float power            = rd.r_f32();
    Fvector dir;
    dir.x = rd.r_f32(); dir.y = rd.r_f32(); dir.z = rd.r_f32();
    const u16   bone_id          = rd.r_u16();
    const u8    hit_type_raw     = rd.r_u8();
    const float impulse          = rd.r_f32();

    if (!g_pGameLevel) return;

    CObject* actor = Level().CurrentEntity();
    CEntityAlive* ea = smart_cast<CEntityAlive*>(actor);
    if (!ea || !ea->g_Alive()) return;

    // Resolve mirror NPC as attacker so RELATION_REGISTRY cascade fires correctly.
    CObject* attacker = nullptr;
    XrrNetManager* mgr = XrrNetManager::get();
    if (mgr && attacker_id != 0)
        attacker = mgr->mirrors().resolve_obj(attacker_id);
    if (!attacker) attacker = ea;  // self fallback: damage applies, no cascade

    Fvector bone_pos; bone_pos.set(0.f, 0.f, 0.f);
    SHit hit(power, dir, attacker, bone_id, bone_pos,
             impulse, static_cast<ALife::EHitType>(hit_type_raw), 0.f, false);
    ea->Hit(&hit);

    // Monster melee uses eHitTypeWound; skip the FX for bullet/explosion/radiation hits.
    const ALife::EHitType ht = static_cast<ALife::EHitType>(hit_type_raw);
    if (ht == ALife::eHitTypeWound || ht == ALife::eHitTypeStrike)
    {
        CActor* a = smart_cast<CActor*>(ea);
        if (a) xrr_apply_monster_hit_fx(a, power, dir);
    }
}

// ── PEER_NPC_HIT send (peer side) ─────────────────────────────────────────────
// Called from CAI_Stalker::Hit / CBaseMonster::Hit (mirror branch) BEFORE the
// invulnerability gate. Guards ensure we only fire when running as a peer (non-host)
// that just hit a mirror NPC with the local actor as the attacker.

void xrr_send_peer_npc_hit(u16 target_client_id, const SHit& hit)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host() || !mgr->is_session_active()) return;

    // Must be a mirror NPC or a mirror corpse — not a player dummy (those are
    // peer avatars, not NPCs). A corpse is no longer in is_mirror() after
    // move_to_dead, but a shot on a dead body still relays to the host, which
    // shoves the authoritative ragdoll (CORPSE_POSE echoes the reaction back).
    if (!mgr->mirrors().is_mirror_or_corpse(target_client_id)) return;
    if (mgr->is_player_dummy_local(target_client_id)) return;

    // Attacker must be the local actor (not another NPC or an explosion).
    if (!g_pGameLevel) return;
    CObject* local_actor = Level().CurrentEntity();
    if (!local_actor || hit.who != local_actor) return;

    XrrWriter w;
    w.w_u64(mgr->get_my_snetid());          // sender netid → host resolves peer proxy
    w.w_u16(target_client_id);              // shared id space: the host's id for this NPC
    w.w_f32(hit.power);
    w.w_f32(hit.dir.x); w.w_f32(hit.dir.y); w.w_f32(hit.dir.z);
    w.w_u16(hit.boneID);
    w.w_u8(static_cast<u8>(hit.hit_type));
    w.w_f32(hit.impulse);

    mgr->send_to_host_reliable(XrrMsgType::PEER_NPC_HIT, w.buf);
}

// ── PEER_ACTOR_HIT send (peer side, PvP) ──────────────────────────────────────
// Called from CXrrPeerAvatar::Hit alongside xrr_send_peer_npc_hit. Mirror function
// for player-dummy targets: when the peer's local actor lands a hit on another
// player's avatar on the peer's machine, relays the hit up to the host, which
// gates it on the session FF rule and then applies it to its own actor or
// forwards it to the victim peer. Reported unconditionally — the host decides.

void xrr_send_peer_actor_hit(u16 target_client_id, const SHit& hit)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host() || !mgr->is_session_active()) return;

    // Target must be a player dummy on this peer — the host's avatar, or (3+
    // players) another peer's.
    if (!mgr->is_player_dummy_local(target_client_id)) return;

    // Attacker must be the local actor (not another NPC, not a hit relay).
    if (!g_pGameLevel) return;
    CObject* local_actor = Level().CurrentEntity();
    if (!local_actor || hit.who != local_actor) return;

    // Which player owns this avatar. The host routes on this: without it every
    // peer-on-peer hit landed on the host's actor. netid_to_client is the only
    // peer-side owner map (XrrPlayerManager::peers() is host-only) and holds at
    // most MaxPlayers entries, so the scan is trivial.
    u64 target_netid = 0;
    for (const auto& kv : mgr->player_dummy_netid_to_client())
        if (kv.second == target_client_id) { target_netid = kv.first; break; }
    if (target_netid == 0) return;          // unowned avatar — nowhere to route

    XrrWriter w;
    w.w_u64(mgr->get_my_snetid());          // sender netid → host identifies which peer hit it
    w.w_u64(target_netid);                  // victim netid → host routes to the right actor
    w.w_f32(hit.power);
    w.w_f32(hit.dir.x); w.w_f32(hit.dir.y); w.w_f32(hit.dir.z);
    w.w_u16(hit.boneID);
    w.w_u8(static_cast<u8>(hit.hit_type));
    w.w_f32(hit.impulse);

    mgr->send_to_host_reliable(XrrMsgType::PEER_ACTOR_HIT, w.buf);
}

// ── NPC_HIT_PEER send (host side) ─────────────────────────────────────────────
// Called from CCustomMonster::Hit before the invulnerability gate. Guards ensure
// we only fire on the host when an NPC hit lands on a player-dummy proxy.

void xrr_relay_npc_hit_to_peer(u16 target_local_id, const SHit& hit)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host() || !mgr->is_session_active()) return;

    // Target must be a player dummy (the peer's proxy stalker on the host).
    if (!mgr->is_player_dummy_local(target_local_id)) return;

    // Anomaly hits are NOT relayed: zones are synced, so the peer's local actor
    // already runs the authoritative vanilla zone path (pull/blowout with actor
    // semantics + suit/artifact immunities). Relaying the proxy's copy would
    // double the damage — and for CMincer zones (whirligig/galantine) it leaks
    // the per-tick NPC-only pull damage (CMincer::AffectPullAlife exempts only
    // CActor), insta-killing the peer the moment the anomaly captures the proxy.
    if (smart_cast<CCustomZone*>(hit.who)) return;

    // PvP: actor→proxy hits relay only when FF is on. Otherwise drop them so
    // the host's actor can't damage another player. (NPC→proxy hits always
    // relay so vanilla NPCs still threaten remote players.)
    if (!g_pGameLevel) return;
    CObject* local_actor = Level().CurrentEntity();
    if (hit.who == local_actor && !xrr_friendly_fire()) return;

    // On the host, local_id == host_id for spawned objects.
    const u32 proxy_host_id    = static_cast<u32>(target_local_id);
    const u32 attacker_host_id = hit.who ? static_cast<u32>(hit.who->ID()) : 0u;

    // [rel-dbg] an NPC shooting a proxy is the symptom under investigation — log
    // the attitude the attacker holds toward it (throttled per pair inside).
    if (attacker_host_id != 0)
        xrr_debug_log_npc_attitude(static_cast<u16>(attacker_host_id), target_local_id);

    // No-op if the proxy is not a registered dummy.
    const u64 peer_netid = mgr->player_dummy_peer_netid(proxy_host_id);
    if (peer_netid == 0) return;

    XrrWriter w;
    w.w_u16(static_cast<u16>(attacker_host_id));   // 0 = no / non-NPC attacker
    w.w_f32(hit.power);
    w.w_f32(hit.dir.x); w.w_f32(hit.dir.y); w.w_f32(hit.dir.z);
    w.w_u16(hit.boneID);
    w.w_u8(static_cast<u8>(hit.hit_type));
    w.w_f32(hit.impulse);
    mgr->send_rpc_to(peer_netid, XrrMsgType::NPC_HIT_PEER, w.buf);
}
