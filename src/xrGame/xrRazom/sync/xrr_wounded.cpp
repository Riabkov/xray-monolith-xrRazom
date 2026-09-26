#include "stdafx.h"
#include "pch_script.h"
#include "xrr_wounded.h"

#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_lua_call.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_rpc_player_sync.h"
#include "../ai/xrr_ai_flags.h"

#include "Actor.h"
#include "ActorCondition.h"
#include "actor_defs.h"
#include "Level.h"
#include "HUDManager.h"
#include "Inventory.h"
#include "inventory_item.h"
#include "ai_space.h"
#include "script_engine.h"

#include <steam/isteamnetworkingsockets.h>
#include <unordered_set>

namespace
{
constexpr float XRR_WND_ENTER_T    = 0.10f;
constexpr float XRR_WND_FLOOR_HP   = 0.10f;  // lethal-clamp landing HP (last_chance_health)
constexpr float XRR_WND_EXIT_T     = 0.20f;  // self-recovery exit (hysteresis vs ENTER_T)
constexpr float XRR_WND_REVIVE_HP  = 0.30f;
constexpr float XRR_WND_REVIVE_RAD = 0.30f;  // radiation ceiling after a rescue (dose is 0..1)
constexpr float XRR_WND_DMG_SCALE  = 0.12f;  // wounded incoming health-damage multiplier
constexpr float XRR_WND_INVUL_S    = 2.0f;
constexpr float XRR_WND_BLEED_OUT_S = 60.f;  // min real seconds a full downed budget lasts
constexpr float XRR_WND_MOVE_SCALE = 0.35f;  // crawl accel factor (tuned against wounded_walk_*)
constexpr u32   XRR_RESCUE_HOLD_MS = 3000;
constexpr float XRR_RESCUE_DIST    = 2.5f;
constexpr u32   XRR_RESCUE_REPLY_TIMEOUT_MS = 5000;
// The crosshair ray slides off a crawling silhouette for a frame or two; without
// this grace the hold resets on every such miss.
constexpr u32   XRR_RESCUE_PICK_GRACE_MS = 400;

const char* const XRR_RESCUE_MEDKITS[] = { "medkit", "medkit_army", "medkit_scientic" };

bool s_wounded = false;   // the LOCAL player
bool s_debug   = false;   // console-armed solo gate (xrr_wounded_debug)
bool s_weapons_blocked = false;   // whether enter_wounded issued the block

// Health the condition pipeline last left; anything lower next tick came from
// outside it. Negative = no baseline to defend.
float s_pipeline_hp = -1.f;

// A hit landed since the last condition tick, so the next external drop is damage,
// not a lethal latch. Spent by that tick whether or not a drop followed.
bool s_hit_credit = false;

// Self owned by enter/exit_wounded, everyone else by xrr_wounded_observe. Drives
// the party-HUD marker and rescue targeting, not the crawl.
std::unordered_set<u64> s_wounded_netids;

// Rescuer-side hold state.
bool  s_key_held            = false;
bool  s_hold_was_valid      = false;
u32   s_hold_start_ms       = 0;
u64   s_hold_target         = 0;
bool  s_request_pending     = false;
u32   s_request_deadline_ms = 0;
u64   s_pick_target         = 0;   // last successful crosshair pick …
u32   s_pick_ok_ms          = 0;   // … and when (XRR_RESCUE_PICK_GRACE_MS)
// Latched when the hold arms: re-derived per frame, a crouch mid-hold would split
// the local and remote poses. Live only while s_hold_was_valid.
pcstr s_gesture_clip        = nullptr;
bool  s_entry_check_pending = false;
XrrRescueHud s_hud;

bool armed()
{
    if (s_debug) return true;
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return false;
    if (mgr->is_host()) return xrr_has_active_peers();
    return true;   // connected peer: host + me >= 2
}

u64 my_netid()
{
    XrrNetManager* mgr = XrrNetManager::get();
    return (mgr && mgr->is_session_active()) ? mgr->get_my_snetid() : 0;
}

// Widen u8 codes to int at the call site: luabind pushes the type it is handed.
template <class... A>
void lua_notify(const char* fn, A... a)
{
    ::luabind::functor<void> f;
    if (ai().script_engine().functor(fn, f)) f(a...);
}

xr_string nick_of(XrrNetManager* mgr, u64 netid)
{
    if (netid == mgr->get_my_snetid())
    {
        pcstr n = mgr->get_nickname();
        return n ? n : "";
    }
    const u16 cid = mgr->dummies().client_id(netid);
    if (cid != u16(-1) && g_pGameLevel)
        if (CInventoryOwner* io = smart_cast<CInventoryOwner*>(Level().Objects.net_Find(cid)))
            if (LPCSTR n = io->Name())
                return n;
    return "?";
}

// Wire

void send_edge(u8 sub, u64 snetid, u8 code, u64 rescuer)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;
    XrrWriter w;
    w.w_u8(sub);
    w.w_u64(snetid);
    w.w_u8(code);
    if (sub == XRR_WND_EXIT) w.w_u64(rescuer);
    mgr->send_up_or_fanout(XrrMsgType::WOUNDED_STATE, w.buf);
}

// A peer sends up; the host's handler forwards on the addressee field.
void send_directed(XrrNetManager* mgr, u64 addressee, const xr_vector<u8>& payload)
{
    if (mgr->is_host()) mgr->send_rpc_to(addressee, XrrMsgType::WOUNDED_STATE, payload);
    else                mgr->send_up_or_fanout(XrrMsgType::WOUNDED_STATE, payload);
}

void send_rescue_request(XrrNetManager* mgr, u64 target, pcstr medkit_sect)
{
    XrrWriter w;
    w.w_u8(XRR_WND_RESCUE_REQUEST);
    w.w_u64(mgr->get_my_snetid());
    w.w_u64(target);
    w.w_str(medkit_sect);
    send_directed(mgr, target, w.buf);
    s_request_pending     = true;
    s_request_deadline_ms = Device.dwTimeGlobal + XRR_RESCUE_REPLY_TIMEOUT_MS;
    Msg("[xrRazom][wounded] RESCUE_REQUEST -> %llu (%s)", target, medkit_sect);
}

// Local state machine

void enter_wounded(CActor* actor, u8 cause)
{
    if (s_wounded || !actor) return;
    s_wounded = true;
    actor->m_xrr_wounded = true;
    actor->cam_Set(eacLookAt);
    // The lethal clamp arms this itself, a slide past the threshold does not, and
    // going down at FLOOR_HP leaves no budget for the next burst.
    actor->conditions().xrr_arm_invulnerable(XRR_WND_INVUL_S);

    // SetWeaponHideState is a no-op unless this is the control entity, and an
    // unmatched unblock wraps the u8 slot refcount, locking every slot.
    if (actor->g_Alive() && Level().CurrentControlEntity() == actor)
    {
        actor->SetWeaponHideState(INV_STATE_BLOCK_ALL, true);
        s_weapons_blocked = true;
    }

    if (const u64 me = my_netid())
    {
        s_wounded_netids.insert(me);
        send_edge(XRR_WND_ENTER, me, cause, 0);
    }
    lua_notify("xrr_wounded.on_wounded_enter", int(cause));
    Msg("[xrRazom][wounded] ENTER cause=%u hp=%.3f rad=%.3f", cause,
        actor->conditions().GetHealth(), actor->conditions().GetRadiation());
}

// medkit_sect: the rescuer's consumed medkit on a RESCUED exit. The caller applies
// its engine influence; Lua gets it for mods' own health models.
void exit_wounded(CActor* actor, u8 reason, u64 rescuer, pcstr medkit_sect = "")
{
    if (!s_wounded) return;
    s_wounded = false;
    if (actor)
    {
        actor->m_xrr_wounded = false;
        actor->conditions().xrr_set_last_chance(0.f, 0.f, 0.f);
        // The death flow owns camera and weapon state.
        if (reason != XRR_WREASON_DIED)
        {
            actor->cam_Set(eacFirstEye);
            if (s_weapons_blocked)
                actor->SetWeaponHideState(INV_STATE_BLOCK_ALL, false);
        }
    }
    s_weapons_blocked = false;
    if (const u64 me = my_netid())
    {
        s_wounded_netids.erase(me);
        send_edge(XRR_WND_EXIT, me, reason, rescuer);
    }
    lua_notify("xrr_wounded.on_wounded_exit", int(reason), medkit_sect ? medkit_sect : "");
    Msg("[xrRazom][wounded] EXIT reason=%u", reason);
}

// Remotely "eats" the rescuer's medkit: CEatableItem::UseBy minus the item.
void apply_medkit_profile(pcstr sect)
{
    if (!sect || !sect[0] || !pSettings->section_exist(sect) || !g_actor) return;
    CActorCondition& cond = g_actor->conditions();
    SMedicineInfluenceValues V;
    V.Load(sect);
    cond.ApplyInfluence(V, sect);
    for (u8 i = 0; i < (u8)eBoostMaxCount; ++i)
    {
        if (pSettings->line_exist(sect, ef_boosters_section_names[i]))
        {
            SBooster B;
            B.Load(sect, (EBoostParams)i);
            cond.ApplyBooster(B, sect);
        }
    }
}

// First request wins: the grant exits wounded, so !s_wounded denies the rest.
void owner_handle_rescue_request(XrrNetManager* mgr, u64 rescuer, pcstr medkit_sect)
{
    // AlreadyDie(), not g_Alive(): a mod writing absolute health leaves a downed player
    // below zero until the next condition tick, and the RPC pump can land in between.
    const u8 granted = (s_wounded && g_actor && !g_actor->AlreadyDie()) ? 1 : 0;

    XrrWriter w;
    w.w_u8(XRR_WND_RESCUE_RESULT);
    w.w_u64(mgr->get_my_snetid());
    w.w_u64(rescuer);
    w.w_u8(granted);
    w.w_str(medkit_sect);
    send_directed(mgr, rescuer, w.buf);
    Msg("[xrRazom][wounded] RESCUE_REQUEST from %llu -> %s", rescuer, granted ? "granted" : "denied");
    if (!granted) return;

    CActorCondition& cond = g_actor->conditions();
    const float rad_before = cond.GetRadiation();
    if (cond.GetHealth() < XRR_WND_REVIVE_HP)
        cond.SetHealth(XRR_WND_REVIVE_HP);
    // Otherwise the bleed that downed the player eats the revive HP back.
    cond.ClearWounds();
    if (cond.GetRadiation() > XRR_WND_REVIVE_RAD)
        cond.SetRadiation(XRR_WND_REVIVE_RAD);
    apply_medkit_profile(medkit_sect);
    Msg("[xrRazom][wounded] REVIVE hp=%.3f rad %.3f -> %.3f", cond.GetHealth(), rad_before,
        cond.GetRadiation());
    exit_wounded(g_actor, XRR_WREASON_RESCUED, rescuer, medkit_sect);
}

// The medkit is consumed only on a grant, so a rescuer who lost a race keeps it.
void rescuer_handle_result(u8 granted, pcstr medkit_sect)
{
    s_request_pending = false;
    Msg("[xrRazom][wounded] RESCUE_RESULT %s (%s)", granted ? "granted" : "denied", medkit_sect);
    if (!granted) return;
    lua_notify("xrr_wounded.on_rescue_granted", medkit_sect);
}

// News only: the wounded set rides PLAYER_STATE, so a lost edge costs one toast.
void news_remote_enter(XrrNetManager* mgr, u64 snetid, u8 cause)
{
    (void)cause;
    if (snetid == mgr->get_my_snetid()) return;   // echo guard
    lua_notify("xrr_wounded.on_peer_wounded", nick_of(mgr, snetid).c_str());
    Msg("[xrRazom][wounded] peer %llu is DOWN", snetid);
}

void news_remote_exit(XrrNetManager* mgr, u64 snetid, u8 reason, u64 rescuer)
{
    if (snetid == mgr->get_my_snetid()) return;   // echo guard
    const xr_string rescuer_nick = rescuer ? nick_of(mgr, rescuer) : xr_string();
    lua_notify("xrr_wounded.on_peer_recovered",
               nick_of(mgr, snetid).c_str(), rescuer_nick.c_str(), int(reason));
    Msg("[xrRazom][wounded] peer %llu is UP (reason=%u)", snetid, reason);
}

// Rescuer target detection

// Same HUD pick as level.get_target_obj; 0 unless a wounded teammate is in range.
u64 pick_rescue_target()
{
    if (!g_pGameLevel || !g_actor || !g_actor->g_Alive()) return 0;
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return 0;

    collide::rq_result& RQ = HUD().GetPick().result;
    if (!RQ.O || RQ.range > XRR_RESCUE_DIST) return 0;
    CGameObject* go = static_cast<CGameObject*>(RQ.O);
    if (!mgr->dummies().is_dummy_local(go->ID())) return 0;
    const u64 netid = mgr->dummies().peer_netid(go->ID());
    if (!netid || !s_wounded_netids.count(netid)) return 0;
    CEntityAlive* ea = smart_cast<CEntityAlive*>(go);
    if (!ea || !ea->g_Alive()) return 0;
    return netid;
}

pcstr cheapest_medkit()
{
    if (!g_actor) return nullptr;
    pcstr best = nullptr;
    u32 best_cost = u32(-1);
    for (PIItem item : g_actor->inventory().m_all)
    {
        pcstr sect = item->object().cNameSect().c_str();
        for (pcstr mk : XRR_RESCUE_MEDKITS)
        {
            if (0 != xr_strcmp(sect, mk)) continue;
            const u32 cost = READ_IF_EXISTS(pSettings, r_u32, sect, "cost", u32(-2));
            if (cost < best_cost) { best_cost = cost; best = mk; }
        }
    }
    return best;
}

// Rescuer gesture

// One full-body clip feeds PEER_ANIM and the local M_full seam, so the pose matches
// everywhere. Vanilla never wires dinamit_0, so it is free to use.
pcstr pick_gesture_clip()
{
    return (g_actor && (g_actor->MovingState() & mcCrouch)) ? "dinamit_1" : "dinamit_0";
}

void stop_rescue_gesture(XrrNetManager* mgr)
{
    if (!s_hold_was_valid) return;
    s_hold_was_valid = false;
    xrr_player_send_anim_cancel(mgr);   // the gesture ends with the hold, not on its deadline
}

} // namespace

// Public API

bool xrr_wounded_local() { return s_wounded; }

bool xrr_wounded_is_netid(u64 netid) { return s_wounded_netids.count(netid) != 0; }

void xrr_wounded_notify_death(CGameObject* victim)
{
    if (!s_wounded || !victim || victim != static_cast<CGameObject*>(g_actor)) return;
    exit_wounded(g_actor, XRR_WREASON_DIED, 0);
}

void xrr_wounded_session_reset()
{
    s_wounded_netids.clear();
    s_key_held = s_hold_was_valid = s_request_pending = false;
    s_pick_target = 0;
    s_hud = {};
    if (s_wounded)
        exit_wounded(g_actor, XRR_WREASON_GATE, 0);
}

// Forgotten, not undone: SetWeaponHideState(false) on the fresh actor would
// underflow its slot refcount to 255 and lock every slot.
void xrr_wounded_on_local_actor_spawn()
{
    s_key_held = s_hold_was_valid = s_request_pending = false;
    s_pick_target = 0;
    s_hud = {};
    s_weapons_blocked = false;   // fresh inventory, nothing of ours blocked in it
    s_pipeline_hp = -1.f;        // the loaded HP is nobody's drop
    s_hit_credit  = false;
    // PLAYER_STATE refills this within a tick or two; no re-seed needed.
    s_wounded_netids.clear();

    s_entry_check_pending = true;

    if (!s_wounded) return;
    s_wounded = false;
    // No news edge: nobody recovered, and a still-low HP re-enters via the entry check.
    lua_notify("xrr_wounded.on_wounded_exit", int(XRR_WREASON_GATE), "");
    Msg("[xrRazom][wounded] local actor recreated — state re-derived from the loaded HP");
}

void xrr_wounded_on_peer_left(u64 netid)
{
    s_wounded_netids.erase(netid);
}

void xrr_wounded_observe(u64 netid, bool wounded)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || netid == mgr->get_my_snetid()) return;   // s_wounded owns our own
    if (wounded) s_wounded_netids.insert(netid);
    else         s_wounded_netids.erase(netid);
}

void xrr_wounded_frame(lua_State* /*L*/)
{
    s_hud = {};
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active())
    {
        s_key_held = s_request_pending = s_hold_was_valid = false;
        s_pick_target = 0;
        return;
    }

    if (s_request_pending && Device.dwTimeGlobal > s_request_deadline_ms)
        s_request_pending = false;   // owner never answered — allow a new hold

    if (s_wounded) { s_key_held = false; stop_rescue_gesture(mgr); return; }

    u64 target = pick_rescue_target();
    if (target)
    {
        s_pick_target = target;
        s_pick_ok_ms  = Device.dwTimeGlobal;
    }
    else if (s_pick_target && Device.dwTimeGlobal - s_pick_ok_ms <= XRR_RESCUE_PICK_GRACE_MS)
        target = s_pick_target;          // ride out a momentary pick miss
    else
        s_pick_target = 0;

    pcstr medkit = target ? cheapest_medkit() : nullptr;
    s_hud.valid_target = target != 0;
    s_hud.has_medkit   = medkit != nullptr;

    if (!s_key_held || !target || !medkit || s_request_pending)
    {
        stop_rescue_gesture(mgr);   // any break resets progress
        return;
    }

    if (!s_hold_was_valid || s_hold_target != target)
    {
        s_hold_start_ms  = Device.dwTimeGlobal;
        s_hold_target    = target;
        s_hold_was_valid = true;
        // The remote copy expires exactly as the hold completes, so a rescue
        // needs no explicit stop.
        s_gesture_clip = pick_gesture_clip();
        xrr_player_send_anim_item(mgr, s_gesture_clip,
                                  float(XRR_RESCUE_HOLD_MS) / 1000.f, "", medkit);
    }

    const u32 held_ms = Device.dwTimeGlobal - s_hold_start_ms;
    s_hud.progress = held_ms >= XRR_RESCUE_HOLD_MS ? 1.f
                   : float(held_ms) / float(XRR_RESCUE_HOLD_MS);

    if (held_ms >= XRR_RESCUE_HOLD_MS)
    {
        send_rescue_request(mgr, target, medkit);
        s_key_held       = false;   // one request per hold
        s_hold_was_valid = false;   // the remote copy runs out its own deadline
        s_hud.progress   = 0.f;
    }
}

void xrr_wounded_handle_msg(XrrReader& rd, u32 sender_conn, const xr_vector<u8>& raw)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    const u8 sub = rd.r_u8();
    if (!rd.good()) return;
    switch (sub)
    {
    case XRR_WND_ENTER:
    {
        const u64 snetid = rd.r_u64();
        const u8  cause  = rd.r_u8();
        if (!rd.good()) return;
        if (mgr->is_host())
            mgr->relay_raw_reliable_except(sender_conn, raw);
        news_remote_enter(mgr, snetid, cause);
        return;
    }
    case XRR_WND_EXIT:
    {
        const u64 snetid  = rd.r_u64();
        const u8  reason  = rd.r_u8();
        const u64 rescuer = rd.r_u64();
        if (!rd.good()) return;
        if (mgr->is_host())
            mgr->relay_raw_reliable_except(sender_conn, raw);
        news_remote_exit(mgr, snetid, reason, rescuer);
        return;
    }
    case XRR_WND_RESCUE_REQUEST:
    {
        const u64 rescuer = rd.r_u64();
        const u64 target  = rd.r_u64();
        char sect[64];
        xrr_copy_strview(sect, rd.r_str());
        if (!rd.good()) return;
        if (target != mgr->get_my_snetid())
        {
            if (mgr->is_host())   // forward to the wounded player's machine
            {
                xr_vector<u8> payload;
                payload.assign(raw.begin() + 1, raw.end());
                mgr->send_rpc_to(target, XrrMsgType::WOUNDED_STATE, payload);
            }
            return;
        }
        owner_handle_rescue_request(mgr, rescuer, sect);
        return;
    }
    case XRR_WND_RESCUE_RESULT:
    {
        rd.r_u64();                          // target (the sender/owner)
        const u64 rescuer = rd.r_u64();
        const u8  granted = rd.r_u8();
        char sect[64];
        xrr_copy_strview(sect, rd.r_str());
        if (!rd.good()) return;
        if (rescuer != mgr->get_my_snetid())
        {
            if (mgr->is_host())   // forward to the rescuer's machine
            {
                xr_vector<u8> payload;
                payload.assign(raw.begin() + 1, raw.end());
                mgr->send_rpc_to(rescuer, XrrMsgType::WOUNDED_STATE, payload);
            }
            return;
        }
        rescuer_handle_result(granted, sect);
        return;
    }
    default:
        Msg("![xrRazom][wounded] unknown WOUNDED_STATE sub %u", sub);
    }
}

XrrRescueHud xrr_wounded_rescue_hud() { return s_hud; }

bool xrr_wounded_rescue_key_down()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || s_wounded) return false;
    if (!pick_rescue_target()) return false;
    // Swallow even without a medkit — the prompt explains, and F must not
    // fall through to a corpse search under the downed teammate.
    s_key_held       = true;
    s_hold_was_valid = false;
    return true;
}

void xrr_wounded_rescue_key_up()
{
    // The next frame tears the hold down, gesture included.
    s_key_held = false;
}

// Engine-bridge seams

void xrr_wounded_note_hit(CActor* actor)
{
    if (actor == g_actor) s_hit_credit = true;
}

void xrr_wounded_on_external_health(CActor* actor)
{
    if (!actor || actor != g_actor) return;   // the LOCAL player only, never avatars

    const bool from_hit = s_hit_credit;
    s_hit_credit = false;

    CActorCondition& cond = actor->conditions();
    const float hp         = cond.GetHealth();
    const float sanctioned = s_pipeline_hp;
    s_pipeline_hp = hp;

    if (sanctioned < 0.f || hp >= sanctioned || !armed()) return;
    if (actor->AlreadyDie()) return;   // CEntity::Die writes -1 itself

    if (s_wounded)
    {
        // A lethal latch (health re-asserted to -1/0 every tick) has no dt to cap, so
        // it is refused; a drop with a hit behind it is damage, at the staged-path rate.
        const float landed = from_hit
            ? _max(sanctioned - (sanctioned - hp) * XRR_WND_DMG_SCALE, 0.f)
            : sanctioned;
        cond.SetHealth(landed);
        s_pipeline_hp = landed;
        return;
    }

    if (hp > XRR_WND_ENTER_T) return;   // scripted damage, still on our feet

    // Same landing the last-chance clamp gives an equivalent staged hit.
    cond.SetHealth(XRR_WND_FLOOR_HP);
    s_pipeline_hp = XRR_WND_FLOOR_HP;
    enter_wounded(actor, hp > 0.f ? XRR_WCAUSE_THRESHOLD : XRR_WCAUSE_LETHAL_CLAMP);
}

void xrr_wounded_on_condition_update(CActor* actor, float prev_health, float new_health)
{
    if (!actor || actor != g_actor) return;   // the LOCAL player only, never avatars

    s_pipeline_hp = new_health;

    const bool arm        = armed();
    const bool clamp_live = arm && !s_wounded;
    // Re-asserted every tick: armed exactly while a lethal hit must wound, vanilla
    // zero otherwise, so a wounded player can still die.
    actor->conditions().xrr_set_last_chance(clamp_live ? XRR_WND_ENTER_T  : 0.f,
                                            clamp_live ? XRR_WND_FLOOR_HP : 0.f,
                                            clamp_live ? XRR_WND_INVUL_S  : 0.f);

    if (s_wounded)
    {
        if (!arm)                         { exit_wounded(actor, XRR_WREASON_GATE, 0); return; }
        if (new_health >= XRR_WND_EXIT_T) { exit_wounded(actor, XRR_WREASON_SELF, 0); return; }
        return;
    }

    // The falling-edge test can't see a player already down in the loaded world. Held,
    // not consumed, while !arm: after a save load the peers reconnect gradually.
    if (s_entry_check_pending && new_health > 0.f)
    {
        if (new_health > XRR_WND_ENTER_T)
            s_entry_check_pending = false;
        else if (arm)
        {
            s_entry_check_pending = false;
            enter_wounded(actor, XRR_WCAUSE_THRESHOLD);
            return;
        }
    }

    if (arm && new_health > 0.f && prev_health > XRR_WND_ENTER_T && new_health <= XRR_WND_ENTER_T)
        enter_wounded(actor, fsimilar(new_health, XRR_WND_FLOOR_HP) ? XRR_WCAUSE_LETHAL_CLAMP
                                                                    : XRR_WCAUSE_THRESHOLD);
}

void xrr_wounded_scale_staged_hit(CActor* actor, float delta_before, float& delta_staged)
{
    if (!s_wounded || actor != g_actor) return;
    const float inc = delta_staged - delta_before;
    if (inc >= 0.f) return;   // scale damage only, never a heal
    delta_staged = delta_before + inc * XRR_WND_DMG_SCALE;
}

void xrr_wounded_clamp_bleed(CObject* obj, float dt, float& bleeding_speed)
{
    if (!s_wounded || obj != g_actor) return;
    bleeding_speed *= XRR_WND_DMG_SCALE;

    // Scaling alone still bleeds out in seconds at max. The cap is in real seconds:
    // raising time_factor must not shrink the rescue window.
    const float tf = Level().GetGameTimeFactor();
    if (tf <= 0.f) return;
    const float cap = XRR_WND_FLOOR_HP * (dt / tf) / XRR_WND_BLEED_OUT_S;
    if (bleeding_speed > cap) bleeding_speed = cap;
}

pcstr xrr_wounded_full_body_clip(CActor* actor, u32 mstate)
{
    if (!actor) return nullptr;

    if (actor == g_actor)
    {
        // Lets the rescuer see their own gesture in third person; everyone else gets
        // it via PEER_ANIM, which is checked ahead of this seam.
        if (s_hold_was_valid) return s_gesture_clip;
        if (!s_wounded) return nullptr;
    }
    // The wounded bit rides the movement word that picks the crawl direction, so
    // state and pose arrive in one packet.
    else if (!(mstate & XRR_MSTATE_WOUNDED))
        return nullptr;

    // Clips of the curated xrr_wounded.omf; xrMPE's unprefixed copies live in OMFs
    // no actor visual references.
    if (mstate & mcFwd)     return "xrr_wounded_walk_fwd";
    if (mstate & mcBack)    return "xrr_wounded_walk_back";
    if (mstate & mcLStrafe) return "xrr_wounded_walk_l";
    if (mstate & mcRStrafe) return "xrr_wounded_walk_r";
    return "xrr_wounded_idle";
}

float xrr_wounded_move_scale() { return XRR_WND_MOVE_SCALE; }

// No deadline needed: every exit from a hold clears s_hold_was_valid, the
// world-reload seam included.
bool xrr_wounded_rescue_locks_move(CActor* actor)
{
    return actor == g_actor && s_hold_was_valid;
}

void xrr_wounded_debug_cmd(const char* args)
{
    if (args && 0 == xr_strcmp(args, "on"))    { s_debug = true;  Msg("[xrRazom][wounded] debug gate ON");  return; }
    if (args && 0 == xr_strcmp(args, "off"))   { s_debug = false; Msg("[xrRazom][wounded] debug gate OFF"); return; }
    if (args && 0 == xr_strcmp(args, "enter"))
    {
        s_debug = true;   // arm too, else the next condition tick gate-exits
        if (g_actor) enter_wounded(g_actor, XRR_WCAUSE_THRESHOLD);
        return;
    }
    if (args && 0 == xr_strcmp(args, "exit"))  { exit_wounded(g_actor, XRR_WREASON_SELF, 0); return; }
    Msg("[xrRazom][wounded] usage: xrr_wounded_debug <on|off|enter|exit>  (debug=%d wounded=%d)",
        s_debug ? 1 : 0, s_wounded ? 1 : 0);
}
