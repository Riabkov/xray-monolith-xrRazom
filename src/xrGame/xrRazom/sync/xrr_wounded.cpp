#include "stdafx.h"
#include "pch_script.h"
#include "xrr_wounded.h"
#include "xrr_wounded_view.h"

#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_lua_call.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_send.h"
#include "../net/xrr_dispatch_ctx.h"
#include "../net/xrr_rpc_player_sync.h"
#include "../player/xrr_emote.h"
#include "../player/xrr_prop.h"
#include "../player/xrr_peer_avatar.h"
#include "../ai/xrr_ai_flags.h"
#include "xrr_mcm_sync.h"

#include "Actor.h"
#include "ActorCondition.h"
#include "actor_defs.h"
#include "Level.h"
#include "HUDManager.h"
#include "Inventory.h"
#include "inventory_item.h"
#include "ai_space.h"
#include "script_engine.h"
#include "game_cl_single.h"
#include "xr_level_controller.h"

#include <dinput.h>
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
// An armed hold is kept by feet-to-feet distance, which runs longer than the
// eye-to-body pick that armed it.
constexpr float XRR_RESCUE_HOLD_SLACK = 0.5f;

constexpr pcstr XRR_RESCUE_CLIP  = "xrr_leer_rescue_3rd";
constexpr pcstr XRR_RESCUE_SOUND = "xrr_rescue\\xrr_rescue";
constexpr pcstr XRR_RESCUE_PROP  = "xrr_rescue_injector";

struct RescueMedkit { pcstr section; pcstr hud_section; };
const RescueMedkit XRR_RESCUE_MEDKITS[] = {
    { "medkit",          "xrr_rescue_hud" },
    { "medkit_army",     "xrr_rescue_hud_army" },
    { "medkit_scientic", "xrr_rescue_hud_scientific" },
};

bool s_wounded = false;   // the LOCAL player
bool s_debug   = false;   // console-armed solo gate (xrr_wounded_debug)
bool s_weapons_blocked = false;   // whether enter_wounded issued the block
bool s_thd_overridden = false;    // the actor's two-hits-death values hold ours, not vanilla's

// Health the condition pipeline last left; anything lower next tick came from
// outside it. Negative = no baseline to defend.
float s_pipeline_hp = -1.f;

// A hit landed since the last condition tick, so the next external drop is damage,
// not a lethal latch. Spent by that tick whether or not a drop followed.
bool s_hit_credit = false;

// own_edge tracks self. Only xrr_wounded_observe updates remote membership during play.
std::unordered_set<u64> s_wounded_netids;

// Rescuer-side hold state.
bool  s_key_held            = false;
bool  s_hold_was_valid      = false;
u32   s_hold_start_ms       = 0;
u64   s_hold_target         = 0;
pcstr s_hold_medkit         = "";  // latched at begin_hold: the skin shown is the medkit spent
bool  s_request_pending     = false;
u64   s_request_target      = 0;   // the only owner whose grant is accepted, late ones included
pcstr s_request_medkit      = "";  // what that grant costs, whatever the reply names
u32   s_request_deadline_ms = 0;
u64   s_pick_target         = 0;   // last successful crosshair pick …
u32   s_pick_ok_ms          = 0;   // … and when (XRR_RESCUE_PICK_GRACE_MS)
Fvector s_pick_anchor       = {};  // … and the crosshair hit, in the target's frame
bool  s_entry_check_pending = false;
XrrRescueHud s_hud;

// xrr_rescue as this machine sees it. Cached per frame: an overlay read builds
// a string, and armed() runs every condition tick.
bool s_rule_rescue = true;

constexpr pcstr XRR_RULE_RESCUE = "options/xrrazom/xrr_session/rescue";
constexpr pcstr XRR_RULE_MEDKIT = "options/xrrazom/xrr_session/rescue_medkit";

bool peer_rule(XrrPeer&, pcstr overlay_key, u32 mask)
{
    if (XrrMcmSync::overlay_tag(overlay_key) >= 0)
        return XrrMcmSync::overlay_bool(overlay_key);
    return xrr_setting(mask);
}

bool session_rule(XrrHost&, pcstr, u32 mask) { return xrr_setting(mask); }
bool session_rule(XrrPeer& peer, pcstr overlay_key, u32 mask) { return peer_rule(peer, overlay_key, mask); }

// As CActor::OnDifficultyChanged loads them.
void restore_two_hits_death(CActor* actor)
{
    string128 sect;
    strconcat(sizeof(sect), sect, "actor_thd_", get_token_name(difficulty_type_token, g_SingleGameDifficulty));
    actor->conditions().LoadTwoHitsDeathParams(sect);
}

bool armed()
{
    if (s_debug) return true;
    if (!s_rule_rescue) return false;
    if (xrr_host()) return xrr_has_active_peers();
    return xrr_peer() != nullptr;   // connected peer: host + me >= 2
}

// Widen u8 codes to int at the call site: luabind pushes the type it is handed.
template <class... Args>
void lua_notify(const char* fn, Args... args)
{
    ::luabind::functor<void> callback;
    if (ai().script_engine().functor(fn, callback)) callback(args...);
}

void notify_wounded_change(u64 netid, bool wounded, u8 reason)
{
    if (!netid) return;
    char id[32];
    snprintf(id, sizeof(id), "%llu", static_cast<unsigned long long>(netid));
    lua_notify("xrr_wounded.on_player_wounded_changed", id, wounded, int(reason));
}

void notify_local_wounded_change(bool wounded, u8 reason)
{
    if (XrrNetManager* net = XrrNetManager::get())
        notify_wounded_change(net->get_my_snetid(), wounded, reason);
}

xr_string nick_of(XrrNetManager& net, u64 netid)
{
    if (netid == net.get_my_snetid())
    {
        pcstr name = net.get_nickname();
        return name ? name : "";
    }
    const u16 avatar_id = net.dummies().avatar_id(netid);
    if (avatar_id != u16(-1) && g_pGameLevel)
        if (CInventoryOwner* io = smart_cast<CInventoryOwner*>(Level().Objects.net_Find(avatar_id)))
            if (LPCSTR name = io->Name())
                return name;
    return "?";
}

// Wire

// Updates our own set entry and returns the edge; empty while we have no netid.
xr_vector<u8> own_edge(XrrNetManager& net, u8 sub, u8 code, u64 rescuer, pcstr name)
{
    const u64 me = net.get_my_snetid();
    if (!me) return {};
    if (sub == XRR_WND_ENTER) s_wounded_netids.insert(me);
    else                      s_wounded_netids.erase(me);
    XrrWriter writer;
    writer.w_u8(sub);
    writer.w_u64(me);
    writer.w_u8(code);
    if (sub == XRR_WND_EXIT)
    {
        writer.w_u64(rescuer);
        if (name[0]) writer.w_str(name);
    }
    return writer.buf;
}

// Solo has no netid and no audience: no set entry, no edge.
void publish_own_edge(u8 sub, u8 code, u64 rescuer, pcstr name = "")
{
    if (XrrHost* host = xrr_host())
    {
        const xr_vector<u8> edge = own_edge(host->net, sub, code, rescuer, name);
        if (!edge.empty()) xrr_send(*host, XrrMsgType::WOUNDED_STATE, edge);
    }
    else if (XrrPeer* peer = xrr_peer())
    {
        const xr_vector<u8> edge = own_edge(peer->net, sub, code, rescuer, name);
        if (!edge.empty()) xrr_send(*peer, XrrMsgType::WOUNDED_STATE, edge);
    }
}

xr_vector<u8> rescue_request_payload(XrrNetManager& net, u64 target, pcstr medkit_sect)
{
    XrrWriter writer;
    writer.w_u8(XRR_WND_RESCUE_REQUEST);
    writer.w_u64(net.get_my_snetid());
    writer.w_u64(target);
    writer.w_str(medkit_sect);
    return writer.buf;
}

void note_rescue_requested(u64 target, pcstr medkit_sect)
{
    s_request_pending     = true;
    s_request_target      = target;
    s_request_medkit      = medkit_sect;
    s_request_deadline_ms = Device.dwTimeGlobal + XRR_RESCUE_REPLY_TIMEOUT_MS;
    Msg("[xrRazom][wounded] RESCUE_REQUEST -> %llu (%s)", target, medkit_sect);
}

void send_rescue_request(XrrHost& host, u64 target, pcstr medkit_sect)
{
    xrr_send_to(host, target, XrrMsgType::WOUNDED_STATE,
                rescue_request_payload(host.net, target, medkit_sect));
    note_rescue_requested(target, medkit_sect);
}

// The host's handler forwards on the addressee field.
void send_rescue_request(XrrPeer& peer, u64 target, pcstr medkit_sect)
{
    xrr_send(peer, XrrMsgType::WOUNDED_STATE, rescue_request_payload(peer.net, target, medkit_sect));
    note_rescue_requested(target, medkit_sect);
}

// Local state machine

void enter_wounded(CActor* actor, u8 cause)
{
    if (s_wounded || !actor) return;
    s_wounded = true;
    s_key_held = false;
    // Set before the eject: detach_Vehicle skips its fit test for a downed player.
    actor->m_xrr_wounded = true;
    // Ahead of the weapon block, which then holsters the weapon the exit restores.
    actor->use_HolderEx(nullptr, true);
    // The next camera copies the active one's yaw: not an emote's orbit.
    xrr_emote_reset();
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

    publish_own_edge(XRR_WND_ENTER, cause, 0);
    lua_notify("xrr_wounded.on_wounded_enter", int(cause));
    notify_local_wounded_change(true, 0);
    Msg("[xrRazom][wounded] ENTER cause=%u hp=%.3f rad=%.3f", cause,
        actor->conditions().GetHealth(), actor->conditions().GetRadiation());
}

// medkit_sect: the rescuer's consumed medkit on a RESCUED exit. The caller applies
// its engine influence; Lua gets it for mods' own health models.
void exit_wounded(CActor* actor, u8 reason, u64 rescuer, pcstr medkit_sect = "", pcstr name = "")
{
    if (!s_wounded) return;
    s_wounded = false;
    if (actor)
    {
        actor->m_xrr_wounded = false;
        // The death flow owns camera and weapon state.
        if (reason != XRR_WREASON_DIED)
        {
            actor->cam_Set(eacFirstEye);
            if (s_weapons_blocked)
                actor->SetWeaponHideState(INV_STATE_BLOCK_ALL, false);
        }
    }
    s_weapons_blocked = false;
    publish_own_edge(XRR_WND_EXIT, reason, rescuer, name);
    notify_local_wounded_change(false, reason);
    const pcstr section = medkit_sect ? medkit_sect : "";
    if (name[0])
        lua_notify("xrr_wounded.on_wounded_exit", int(reason), section, name);
    else
        lua_notify("xrr_wounded.on_wounded_exit", int(reason), section);
    Msg("[xrRazom][wounded] EXIT reason=%u", reason);
}

// First request wins: the grant exits wounded, so !s_wounded denies the rest.
u8 owner_grants_rescue()
{
    // AlreadyDie(), not g_Alive(): a mod writing absolute health leaves a downed player
    // below zero until the next condition tick, and the RPC pump can land in between.
    return (s_wounded && g_actor && !g_actor->AlreadyDie()) ? 1 : 0;
}

xr_vector<u8> rescue_result_payload(XrrNetManager& net, u64 rescuer, u8 granted, pcstr medkit_sect)
{
    XrrWriter writer;
    writer.w_u8(XRR_WND_RESCUE_RESULT);
    writer.w_u64(net.get_my_snetid());
    writer.w_u64(rescuer);
    writer.w_u8(granted);
    writer.w_str(medkit_sect);
    return writer.buf;
}

// The casualty applies both human and scripted rescues here.
void owner_apply_rescue_answer(u64 rescuer, u8 granted, pcstr medkit_sect, pcstr name = "")
{
    if (name[0])
        Msg("[xrRazom][wounded] SCRIPT_RESCUE by %s -> granted", name);
    else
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
    if (medkit_sect[0]) cond.ApplyItemEffects(medkit_sect);
    Msg("[xrRazom][wounded] REVIVE hp=%.3f rad %.3f -> %.3f", cond.GetHealth(), rad_before,
        cond.GetRadiation());
    exit_wounded(g_actor, XRR_WREASON_RESCUED, rescuer, medkit_sect, name);
}

bool actor_carries(pcstr sect);

// The promised medkit, else the first rescue medkit still carried; "" when none is.
pcstr medkit_to_consume(pcstr promised)
{
    if (actor_carries(promised)) return promised;
    for (const RescueMedkit& mk : XRR_RESCUE_MEDKITS)
        if (actor_carries(mk.section)) return mk.section;
    return "";
}

// The medkit is consumed only on a grant, so a rescuer who lost a race keeps it.
void rescuer_handle_result(u64 owner, u8 granted)
{
    if (!owner || owner != s_request_target)
    {
        Msg("![xrRazom][wounded] RESCUE_RESULT from %llu refused: no request to it", owner);
        return;
    }
    const pcstr medkit_sect = s_request_medkit;
    s_request_target  = 0;
    s_request_medkit  = "";
    s_request_pending = false;
    Msg("[xrRazom][wounded] RESCUE_RESULT %s (%s)", granted ? "granted" : "denied", medkit_sect);
    // No section = a medkit-less rescue: nothing was promised, nothing is consumed.
    if (!granted || !medkit_sect[0]) return;
    const pcstr consume = medkit_to_consume(medkit_sect);
    if (!consume[0])
    {
        Msg("![xrRazom][wounded] rescue granted but no medkit left to consume (%s)", medkit_sect);
        return;
    }
    lua_notify("xrr_wounded.on_rescue_granted", consume);
}

void news_remote_enter(XrrNetManager& net, u64 snetid, u8 cause)
{
    (void)cause;
    if (snetid == net.get_my_snetid()) return;   // echo guard
    notify_wounded_change(snetid, true, 0);
    lua_notify("xrr_wounded.on_peer_wounded", nick_of(net, snetid).c_str());
    Msg("[xrRazom][wounded] peer %llu is DOWN", snetid);
}

void news_remote_exit(XrrNetManager& net, u64 snetid, u8 reason, u64 rescuer, pcstr name)
{
    if (snetid == net.get_my_snetid()) return;   // echo guard
    notify_wounded_change(snetid, false, reason);
    const xr_string rescuer_nick = rescuer ? nick_of(net, rescuer) : xr_string(name);
    lua_notify("xrr_wounded.on_peer_recovered",
               nick_of(net, snetid).c_str(), rescuer_nick.c_str(), int(reason));
    Msg("[xrRazom][wounded] peer %llu is UP (reason=%u)", snetid, reason);
}

// Rescuer target detection

// Same HUD pick as level.get_target_obj; 0 unless a wounded teammate is in range.
u64 pick_rescue_target(XrrNetManager& net)
{
    if (!g_pGameLevel || !g_actor || !g_actor->g_Alive()) return 0;

    const SPickParam& pick = HUD().GetPick();
    const collide::rq_result& RQ = pick.result;
    if (!RQ.O || RQ.range > XRR_RESCUE_DIST) return 0;
    CGameObject* go = static_cast<CGameObject*>(RQ.O);
    if (!net.dummies().is_dummy(go->ID())) return 0;
    const u64 netid = net.dummies().peer_netid(go->ID());
    if (!netid || !s_wounded_netids.count(netid)) return 0;
    CEntityAlive* ea = smart_cast<CEntityAlive*>(go);
    if (!ea || !ea->g_Alive()) return 0;
    Fmatrix to_local;
    to_local.invert(go->XFORM());
    to_local.transform_tiny(s_pick_anchor, Fvector().mad(pick.defs.start, pick.defs.dir, RQ.range));
    return netid;
}

// The armed hold's target, by distance: the locked, zoomed camera cannot keep the
// crosshair on a crawling body.
bool hold_target_in_reach(XrrNetManager& net)
{
    if (!g_pGameLevel || !g_actor || !g_actor->g_Alive()) return false;
    if (!s_wounded_netids.count(s_hold_target)) return false;
    const u16 avatar_id = net.dummies().avatar_id(s_hold_target);
    if (avatar_id == u16(-1)) return false;
    CEntityAlive* ea = smart_cast<CEntityAlive*>(Level().Objects.net_Find(avatar_id));
    if (!ea || !ea->g_Alive()) return false;
    return ea->Position().distance_to(g_actor->Position())
        <= XRR_RESCUE_DIST + XRR_RESCUE_HOLD_SLACK;
}

pcstr cheapest_medkit()
{
    if (!g_actor) return nullptr;
    pcstr best = nullptr;
    u32 best_cost = u32(-1);
    for (PIItem item : g_actor->inventory().m_all)
    {
        pcstr sect = item->object().cNameSect().c_str();
        for (const RescueMedkit& mk : XRR_RESCUE_MEDKITS)
        {
            if (0 != xr_strcmp(sect, mk.section)) continue;
            const u32 cost = READ_IF_EXISTS(pSettings, r_u32, sect, "cost", u32(-2));
            if (cost < best_cost) { best_cost = cost; best = mk.section; }
        }
    }
    return best;
}

bool actor_carries(pcstr sect)
{
    if (!g_actor) return false;
    for (PIItem item : g_actor->inventory().m_all)
        if (0 == xr_strcmp(item->object().cNameSect().c_str(), sect)) return true;
    return false;
}

// "" (the rule waives the medkit) shows the plain injector.
pcstr rescue_hud_section(pcstr medkit)
{
    for (const RescueMedkit& mk : XRR_RESCUE_MEDKITS)
        if (0 == xr_strcmp(medkit, mk.section)) return mk.hud_section;
    return XRR_RESCUE_MEDKITS[0].hud_section;
}

// s_hold_was_valid is written only by these three: it gates the rescuer's input
// and the first-person layer, which a bare clear would strand.
void begin_hold(XrrNetManager& net, u64 target, pcstr medkit, bool first_person)
{
    s_hold_start_ms  = Device.dwTimeGlobal;
    s_hold_target    = target;
    s_hold_medkit    = medkit;
    s_hold_was_valid = true;
    // The remote copy expires exactly as the hold completes, so a rescue needs no
    // explicit stop. The clip is longer than the hold and is cut there.
    xrr_player_send_anim_item(&net, XRR_RESCUE_CLIP, float(XRR_RESCUE_HOLD_MS) / 1000.f,
                              XRR_RESCUE_SOUND, XRR_RESCUE_PROP);
    // Drawn with the body, so in first person at most in its shadow.
    if (g_actor)
        xrr_attach_prop(g_actor, XRR_RESCUE_PROP);
    if (first_person)
        xrr_wounded_view_start(rescue_hud_section(medkit),
                               net.dummies().avatar_id(target), s_pick_anchor);
}

void end_hold()
{
    if (!s_hold_was_valid) return;
    s_hold_was_valid = false;
    if (g_actor)
        xrr_detach_prop(g_actor);
    xrr_wounded_view_stop();
}

// The actor the hold ran on is gone, its prop with it; nothing is undone on the new one.
void forget_hold()
{
    s_hold_was_valid = false;
    xrr_wounded_view_forget();
}

void stop_rescue_gesture(XrrNetManager& net)
{
    if (!s_hold_was_valid) return;
    xrr_player_send_anim_cancel(&net);   // the gesture ends with the hold, not on its deadline
    end_hold();
}

} // namespace

// Public API

bool xrr_wounded_local() { return s_wounded; }

bool xrr_wounded_input_blocked(int key, int action)
{
    if (!s_wounded) return false;
    if (key == DIK_ESCAPE) return false;
    switch (action)
    {
    case kFWD:
    case kBACK:
    case kL_STRAFE:
    case kR_STRAFE:
    case kLEFT:
    case kRIGHT:
    case kUP:
    case kDOWN:
    case kCROUCH:
    case kTORCH:
    case kNIGHT_VISION:
    case kQUIT:
    case kPAUSE:
    case kCONSOLE:
    case kSCREENSHOT:
    case kQUICK_SAVE:
    case kQUICK_LOAD:
    case kXRR_VOICE_PTT:
    case kXRR_CHAT:
    case kXRR_TAG:
        return false;
    default:
        return true;
    }
}

u32 xrr_wounded_rescue_hold_ms() { return XRR_RESCUE_HOLD_MS; }

static bool apply_script_rescue(pcstr name)
{
    if (!xrr_wounded_rule_rescue() || !owner_grants_rescue()) return false;
    owner_apply_rescue_answer(0, 1, "", name);
    return true;
}

bool xrr_wounded_script_rescue(u64 target, pcstr name)
{
    XrrHost* host = xrr_host();
    if (!host || !xrr_has_active_peers() || !xrr_wounded_rule_rescue() ||
        !name || !*name || strlen(name) > 120)
        return false;
    if (!target || target == host->net.get_my_snetid()) return apply_script_rescue(name);
    if (!xrr_wounded_is_netid(target)) return false;

    XrrWriter writer;
    writer.w_u8(XRR_WND_SCRIPT_RESCUE);
    writer.w_str(name);
    return xrr_send_to(*host, target, XrrMsgType::WOUNDED_STATE, writer.buf);
}

bool xrr_is_player_downed(const CEntityAlive* entity)
{
    const CActor* actor = smart_cast<const CActor*>(entity);
    if (!actor) return false;
    if (actor == g_actor) return actor->m_xrr_wounded;
    const CXrrPeerAvatar* av = smart_cast<const CXrrPeerAvatar*>(actor);
    return av && (av->xrr_wire_mstate() & XRR_MSTATE_WOUNDED) != 0;
}

bool xrr_wounded_is_netid(u64 netid)
{
    if (!s_wounded_netids.count(netid)) return false;
    XrrNetManager* net = XrrNetManager::get();
    if (!net || !g_pGameLevel || netid == net->get_my_snetid()) return true;
    const u16 id = net->dummies().avatar_id(netid);
    const CEntityAlive* avatar = id == u16(-1) ? nullptr : smart_cast<CEntityAlive*>(Level().Objects.net_Find(id));
    return !avatar || avatar->g_Alive();
}

bool xrr_wounded_rule_rescue()
{
    XrrPeer* peer = xrr_peer();
    return peer ? peer_rule(*peer, XRR_RULE_RESCUE, XRR_SET_RESCUE) : xrr_setting(XRR_SET_RESCUE);
}

bool xrr_wounded_rule_medkit()
{
    XrrPeer* peer = xrr_peer();
    return peer ? peer_rule(*peer, XRR_RULE_MEDKIT, XRR_SET_RESCUE_MEDKIT)
                : xrr_setting(XRR_SET_RESCUE_MEDKIT);
}

void xrr_wounded_notify_death(CGameObject* victim)
{
    if (!s_wounded || !victim || victim != static_cast<CGameObject*>(g_actor)) return;
    exit_wounded(g_actor, XRR_WREASON_DIED, 0);
}

void xrr_wounded_end_session()
{
    s_wounded_netids.clear();
    end_hold();
    s_key_held = s_request_pending = false;
    s_request_target = 0;
    s_pick_target = 0;
    s_hud = {};
    if (s_wounded)
        exit_wounded(g_actor, XRR_WREASON_GATE, 0);
}

// Forgotten, not undone: SetWeaponHideState(false) on the fresh actor would
// underflow its slot refcount to 255 and lock every slot.
void xrr_wounded_on_local_actor_spawn()
{
    forget_hold();
    s_key_held = s_request_pending = false;
    s_request_target = 0;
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
    notify_local_wounded_change(false, XRR_WREASON_GATE);
    lua_notify("xrr_wounded.on_wounded_exit", int(XRR_WREASON_GATE), "");
    Msg("[xrRazom][wounded] local actor recreated — state re-derived from the loaded HP");
}

void xrr_wounded_on_peer_left(u64 netid)
{
    if (s_wounded_netids.erase(netid))
        notify_wounded_change(netid, false, XRR_WREASON_GATE);
}

void xrr_wounded_observe(u64 netid, bool wounded)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || netid == mgr->get_my_snetid()) return;   // s_wounded owns our own
    if (wounded) s_wounded_netids.insert(netid);
    else         s_wounded_netids.erase(netid);
}

template <class Role>
static void rescue_frame(Role& role)
{
    XrrNetManager& net = role.net;

    s_rule_rescue = session_rule(role, XRR_RULE_RESCUE, XRR_SET_RESCUE);

    if (s_request_pending && Device.dwTimeGlobal > s_request_deadline_ms)
        s_request_pending = false;   // owner never answered — allow a new hold

    if (s_wounded) { s_key_held = false; stop_rescue_gesture(net); return; }

    u64 target = 0;
    if (s_hold_was_valid)
    {
        if (hold_target_in_reach(net)) target = s_hold_target;
    }
    else if ((target = pick_rescue_target(net)) != 0)
    {
        s_pick_target = target;
        s_pick_ok_ms  = Device.dwTimeGlobal;
    }
    else if (s_pick_target && Device.dwTimeGlobal - s_pick_ok_ms <= XRR_RESCUE_PICK_GRACE_MS)
        target = s_pick_target;          // ride out a momentary pick miss
    else
        s_pick_target = 0;

    // "" = the rule waives the medkit: none is spent or applied, even if carried.
    // An armed hold keeps its medkit; losing that one breaks the hold.
    pcstr medkit = nullptr;
    if (target && s_hold_was_valid)
        medkit = (!s_hold_medkit[0] || actor_carries(s_hold_medkit)) ? s_hold_medkit : nullptr;
    else if (target)
        medkit = session_rule(role, XRR_RULE_MEDKIT, XRR_SET_RESCUE_MEDKIT) ? cheapest_medkit() : "";
    s_hud.valid_target = target != 0;
    s_hud.has_medkit   = medkit != nullptr;

    if (!s_key_held || !target || !medkit || s_request_pending)
    {
        stop_rescue_gesture(net);   // any break resets progress
        return;
    }

    if (!s_hold_was_valid)
    {
        // A busy hand (reload, another script anim) delays the arm; F is still held,
        // so the hold starts the frame it frees up.
        const bool first_person = g_actor && g_actor->active_cam() == eacFirstEye;
        if (first_person && !xrr_wounded_view_can_start()) return;
        begin_hold(net, target, medkit, first_person);
    }

    const u32 held_ms = Device.dwTimeGlobal - s_hold_start_ms;
    s_hud.progress = held_ms >= XRR_RESCUE_HOLD_MS ? 1.f
                   : float(held_ms) / float(XRR_RESCUE_HOLD_MS);

    if (held_ms >= XRR_RESCUE_HOLD_MS)
    {
        send_rescue_request(role, target, medkit);
        s_key_held     = false;   // one request per hold
        end_hold();               // the remote copy runs out its own deadline
        s_hud.progress = 0.f;
    }
}

void xrr_wounded_host_frame(XrrHost& host)
{
    s_hud = {};
    rescue_frame(host);
}

void xrr_wounded_peer_frame(XrrPeer& peer)
{
    s_hud = {};
    rescue_frame(peer);
}

static bool read_script_name(XrrReader& rd, char (&name)[121])
{
    const XrrStrView view = rd.r_str();
    if (!rd.good() || !view.len || view.len >= sizeof(name) || memchr(view.ptr, 0, view.len)) return false;
    xrr_copy_strview(name, view);
    return rd.remaining() == 0;
}

static bool read_rescue_request(XrrReader& rd, u64& rescuer, u64& target, char (&sect)[64])
{
    rescuer = rd.r_u64();
    target  = rd.r_u64();
    xrr_copy_strview(sect, rd.r_str());
    return rd.good();
}

static bool read_rescue_result(XrrReader& rd, u64& owner, u64& rescuer, u8& granted, char (&sect)[64])
{
    owner   = rd.r_u64();
    rescuer = rd.r_u64();
    granted = rd.r_u8();
    xrr_copy_strview(sect, rd.r_str());
    return rd.good();
}

// The directed subs are forwarded on their addressee field.
static void forward_to(XrrHost& host, u64 netid, const xr_vector<u8>& raw)
{
    xr_vector<u8> payload;
    payload.assign(raw.begin() + 1, raw.end());
    xrr_send_to(host, netid, XrrMsgType::WOUNDED_STATE, payload);
}

void xrr_wounded_handle_msg(XrrUp& up)
{
    XrrReader& rd = up.rd;
    XrrNetManager& net = up.host.net;

    const u8 sub = rd.r_u8();
    if (!rd.good()) return;
    switch (sub)
    {
    case XRR_WND_ENTER:
    {
        const u64 snetid = rd.r_u64();
        const u8  cause  = rd.r_u8();
        if (!rd.good()) return;
        if (!xrr_sent_by(up, snetid, "WOUNDED_STATE ENTER")) return;
        xrr_relay(up.host, up.conn, up.raw);
        news_remote_enter(net, snetid, cause);
        return;
    }
    case XRR_WND_EXIT:
    {
        const u64 snetid  = rd.r_u64();
        const u8  reason  = rd.r_u8();
        const u64 rescuer = rd.r_u64();
        char name[121] = {};
        if (!rd.good()) return;
        if (rd.remaining() && (reason != XRR_WREASON_RESCUED || rescuer || !read_script_name(rd, name))) return;
        if (!xrr_sent_by(up, snetid, "WOUNDED_STATE EXIT")) return;
        xrr_relay(up.host, up.conn, up.raw);
        news_remote_exit(net, snetid, reason, rescuer, name);
        return;
    }
    case XRR_WND_RESCUE_REQUEST:
    {
        u64 rescuer, target;
        char sect[64];
        if (!read_rescue_request(rd, rescuer, target, sect)) return;
        if (!xrr_sent_by(up, rescuer, "RESCUE_REQUEST")) return;
        if (target != net.get_my_snetid())
        {
            forward_to(up.host, target, up.raw);
            return;
        }
        const u8 granted = owner_grants_rescue();
        const xr_vector<u8> answer = rescue_result_payload(net, rescuer, granted, sect);
        xrr_send_to(up.host, rescuer, XrrMsgType::WOUNDED_STATE, answer);
        owner_apply_rescue_answer(rescuer, granted, sect);
        return;
    }
    case XRR_WND_RESCUE_RESULT:
    {
        u64 owner, rescuer;
        u8 granted;
        char sect[64];
        if (!read_rescue_result(rd, owner, rescuer, granted, sect)) return;
        if (!xrr_sent_by(up, owner, "RESCUE_RESULT")) return;
        if (rescuer != net.get_my_snetid())
        {
            forward_to(up.host, rescuer, up.raw);
            return;
        }
        rescuer_handle_result(owner, granted);
        return;
    }
    default:
        Msg("![xrRazom][wounded] unknown WOUNDED_STATE sub %u", sub);
    }
}

void xrr_wounded_handle_msg(XrrDown& down)
{
    XrrReader& rd = down.rd;
    XrrNetManager& net = down.peer.net;

    const u8 sub = rd.r_u8();
    if (!rd.good()) return;
    switch (sub)
    {
    case XRR_WND_SCRIPT_RESCUE: // only the host can send this directed command
    {
        char name[121];
        if (read_script_name(rd, name)) apply_script_rescue(name);
        return;
    }
    case XRR_WND_ENTER:
    {
        const u64 snetid = rd.r_u64();
        const u8  cause  = rd.r_u8();
        if (!rd.good()) return;
        news_remote_enter(net, snetid, cause);
        return;
    }
    case XRR_WND_EXIT:
    {
        const u64 snetid  = rd.r_u64();
        const u8  reason  = rd.r_u8();
        const u64 rescuer = rd.r_u64();
        char name[121] = {};
        if (!rd.good()) return;
        if (rd.remaining() && (reason != XRR_WREASON_RESCUED || rescuer || !read_script_name(rd, name))) return;
        news_remote_exit(net, snetid, reason, rescuer, name);
        return;
    }
    case XRR_WND_RESCUE_REQUEST:
    {
        u64 rescuer, target;
        char sect[64];
        if (!read_rescue_request(rd, rescuer, target, sect)) return;
        if (target != net.get_my_snetid()) return;
        const u8 granted = owner_grants_rescue();
        const xr_vector<u8> answer = rescue_result_payload(net, rescuer, granted, sect);
        // Up to the host, which forwards on the addressee field.
        xrr_send(down.peer, XrrMsgType::WOUNDED_STATE, answer);
        owner_apply_rescue_answer(rescuer, granted, sect);
        return;
    }
    case XRR_WND_RESCUE_RESULT:
    {
        u64 owner, rescuer;
        u8 granted;
        char sect[64];
        if (!read_rescue_result(rd, owner, rescuer, granted, sect)) return;
        if (rescuer != net.get_my_snetid()) return;
        rescuer_handle_result(owner, granted);
        return;
    }
    default:
        Msg("![xrRazom][wounded] unknown WOUNDED_STATE sub %u", sub);
    }
}

XrrRescueHud xrr_wounded_rescue_hud() { return s_hud; }

bool xrr_wounded_rescue_key_down()
{
    XrrHost* const host = xrr_host();
    XrrPeer* const peer = host ? nullptr : xrr_peer();
    if ((!host && !peer) || s_wounded) return false;
    XrrNetManager& net = host ? host->net : peer->net;
    if (!pick_rescue_target(net)) return false;
    // Swallow even without a medkit — the prompt explains, and F must not
    // fall through to a corpse search under the downed teammate.
    s_key_held = true;
    stop_rescue_gesture(net);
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
    // Armed: the clamp while a lethal hit must wound, zero while down so a wounded player
    // can still die, re-asserted every tick over a difficulty reload. Unarmed: vanilla's.
    if (arm)
    {
        actor->conditions().xrr_set_last_chance(clamp_live ? XRR_WND_ENTER_T  : 0.f,
                                                clamp_live ? XRR_WND_FLOOR_HP : 0.f,
                                                clamp_live ? XRR_WND_INVUL_S  : 0.f);
        s_thd_overridden = true;
    }
    else if (s_thd_overridden)
    {
        restore_two_hits_death(actor);
        s_thd_overridden = false;
    }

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
        if (s_hold_was_valid) return XRR_RESCUE_CLIP;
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
bool xrr_wounded_rescue_locks_input(CActor* actor)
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
