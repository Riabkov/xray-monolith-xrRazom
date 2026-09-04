#include "stdafx.h"
#include "pch_script.h"

#include "xrr_tag_sync.h"

#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_buf.h"
#include "../net/xrr_net_manager.h"
#include "../mirror/xrr_mirror_registry.h"

#include "Actor.h"
#include "Level.h"
#include "HUDManager.h"
#include "entity_alive.h"
#include "ai/stalker/ai_stalker.h"

namespace {

// Same-spot radius: a press at a point this close to an existing spot tag is a
// re-tag (own tag → toggle off, someone else's → replace).
constexpr float SPOT_RETAG_RADIUS = 2.0f;

// Crosshair pick sanity window.  Below the floor the pick is degenerate (no
// hit yet this frame); above the cap a tag would be an unreadable speck.
constexpr float MIN_TAG_RANGE = 0.5f;
constexpr float MAX_TAG_RANGE = 400.0f;

// Repeat-press debounce (reliable channel — don't let a key-bounce double-send).
constexpr u32 PRESS_DEBOUNCE_MS = 300;

xr_vector<XrrTag> s_tags;

XrrTag* find_own(u64 owner)
{
    for (auto& t : s_tags)
        if (t.owner == owner)
            return &t;
    return nullptr;
}

void apply_remove(u64 owner)
{
    for (auto it = s_tags.begin(); it != s_tags.end(); ++it)
        if (it->owner == owner)
        {
            s_tags.erase(it);
            return;
        }
}

// One tag per owner + one tag per target (entity id, or spot within radius):
// drop both before inserting the new tag.
void apply_place(XrrTag& tag)
{
    auto same_target = [&tag](const XrrTag& t) {
        if (t.kind != tag.kind) return false;
        if (tag.kind == 1) return t.host_id == tag.host_id;
        return t.pos.distance_to(tag.pos) < SPOT_RETAG_RADIUS;
    };
    for (auto it = s_tags.begin(); it != s_tags.end();)
    {
        if (it->owner == tag.owner || same_target(*it))
            it = s_tags.erase(it);
        else
            ++it;
    }
    s_tags.push_back(tag);
}

void send_remove(XrrNetManager* mgr, u64 owner)
{
    XrrWriter w;
    w.w_u8(1);          // op = REMOVE
    w.w_u64(owner);
    mgr->route_any_to_any(XrrMsgType::PLAYER_TAG, w.buf);
}

void send_place(XrrNetManager* mgr, const XrrTag& tag, u16 duration_sec)
{
    XrrWriter w;
    w.w_u8(0);          // op = PLACE
    w.w_u64(tag.owner);
    w.w_str(tag.nick.c_str());
    w.w_u8(tag.kind);
    w.w_u8(tag.hostile);
    w.w_u16(duration_sec);
    if (tag.kind == 1)
        w.w_u16(tag.host_id);
    else
    {
        w.w_str(Level().name().c_str());
        w.w_f32(tag.pos.x);
        w.w_f32(tag.pos.y);
        w.w_f32(tag.pos.z);
    }
    mgr->route_any_to_any(XrrMsgType::PLAYER_TAG, w.buf);
}

} // namespace

xr_vector<XrrTag>& xrr_tags()
{
    return s_tags;
}

void xrr_tag_keypress()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;
    if (!g_pGameLevel) return;
    CActor* actor = Actor();
    if (!actor || !actor->g_Alive()) return;

    static u32 s_last_press = 0;
    if (Device.dwTimeGlobal - s_last_press < PRESS_DEBOUNCE_MS) return;
    s_last_press = Device.dwTimeGlobal;

    // Per-frame camera pick — the same source level.get_target_obj() reads.
    SPickParam& pp = HUD().GetPick();
    collide::rq_result& RQ = pp.result;
    if (RQ.range < MIN_TAG_RANGE || RQ.range > MAX_TAG_RANGE) return;

    // Entity target: a live NPC/monster that resolves to a host-space id.
    // Anything else (geometry, items, corpses, player proxies, unmapped
    // locals) degrades to a spot tag at the ray hit point.
    u8  kind     = 0;
    u8  hostile  = 0;
    u16 host_id  = 0;
    Fvector pos;
    pos.mad(pp.defs.start, pp.defs.dir, RQ.range);

    CGameObject*  go    = RQ.O ? smart_cast<CGameObject*>(RQ.O) : nullptr;
    CEntityAlive* alive = go ? smart_cast<CEntityAlive*>(go) : nullptr;
    if (alive && alive->g_Alive() && alive != actor && !xrr_is_player_dummy(alive->ID()))
    {
        // On a peer only a live mirror is host-addressable; its id IS the host's
        // (wave 5). A peer-local entity has no id the host would recognise.
        if (mgr->is_host() || mgr->mirrors().is_mirror(alive->ID()))
        {
            host_id = alive->ID();
            kind = 1;
            // Stalkers: red only when actually our enemy.  Everything that
            // isn't a stalker (mutants) is hostile by definition.
            CAI_Stalker* stalker = smart_cast<CAI_Stalker*>(alive);
            hostile = (!stalker ||
                       stalker->tfGetRelationType(actor) == ALife::eRelationTypeEnemy)
                          ? 1 : 0;
        }
    }

    const u64 owner = mgr->is_host() ? 0 : mgr->get_my_snetid();

    // Toggle: pressing on your own current target removes the tag.
    if (XrrTag* own = find_own(owner))
    {
        const bool same = (own->kind == kind) &&
                          (kind == 1 ? own->host_id == host_id
                                     : own->pos.distance_to(pos) < SPOT_RETAG_RADIUS);
        if (same)
        {
            apply_remove(owner);
            send_remove(mgr, owner);
            return;
        }
    }

    XrrTag tag;
    tag.owner   = owner;
    tag.nick    = mgr->get_nickname();
    tag.kind    = kind;
    tag.hostile = hostile;
    tag.host_id = host_id;
    tag.pos     = pos;
    // The placer's lifetime governs every machine — it goes out on the wire.
    const u16 duration = (g_xrr_tag_duration > 0) ? u16(g_xrr_tag_duration) : 0;
    tag.expire_at = duration ? Device.dwTimeGlobal + u32(duration) * 1000 : 0;

    apply_place(tag);
    send_place(mgr, tag, duration);
}

bool xrr_tag_apply_wire(XrrReader& rd)
{
    const u8  op    = rd.r_u8();
    const u64 owner = rd.r_u64();
    if (!rd.good()) return false;

    if (op == 1)    // REMOVE
    {
        apply_remove(owner);
        return true;
    }
    if (op != 0) return false;

    XrrTag tag;
    tag.owner = owner;
    XrrStrView nick = rd.r_str();
    tag.nick.assign(nick.ptr, nick.len);
    tag.kind    = rd.r_u8();
    tag.hostile = rd.r_u8();
    const u16 duration = rd.r_u16();

    bool on_this_level = true;
    if (tag.kind == 1)
    {
        tag.host_id = rd.r_u16();
    }
    else
    {
        XrrStrView lvl = rd.r_str();
        tag.pos.x = rd.r_f32();
        tag.pos.y = rd.r_f32();
        tag.pos.z = rd.r_f32();
        if (!rd.good()) return false;
        // Spot tags are world coordinates of the tagger's level — drop the
        // local apply when we're elsewhere (host still relays; see dispatch).
        xr_string lvl_s(lvl.ptr, lvl.len);
        on_this_level = g_pGameLevel && 0 == xr_strcmp(Level().name().c_str(), lvl_s.c_str());
    }
    if (!rd.good()) return false;

    if (on_this_level)
    {
        // Expiry restarts from local receive time — host/peer clocks never
        // compare; the ±RTT drift is invisible at tag lifetimes.
        tag.expire_at = duration ? Device.dwTimeGlobal + u32(duration) * 1000 : 0;
        apply_place(tag);
    }
    return true;
}

void xrr_tags_clear()
{
    s_tags.clear();
    xrr_tag_render_destroy();
}
