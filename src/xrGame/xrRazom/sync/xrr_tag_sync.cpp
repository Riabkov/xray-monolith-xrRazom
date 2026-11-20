#include "stdafx.h"
#include "pch_script.h"

#include "xrr_tag_sync.h"

#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_buf.h"
#include "../net/xrr_net_manager.h"
#include "../mirror/xrr_mirror_registry.h"
#include "../player/xrr_player_roster.h"

#include "Actor.h"
#include "Level.h"
#include "HUDManager.h"
#include "entity_alive.h"
#include "ai/stalker/ai_stalker.h"
#include "map_manager.h"
#include "map_location.h"
#include "map_sticky_pointers.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"

namespace {

constexpr float SPOT_RETAG_RADIUS = 2.0f;

// Below the floor the pick has no hit yet this frame; beyond the cap a tag
// would be an unreadable speck.
constexpr float MIN_TAG_RANGE = 0.5f;
constexpr float MAX_TAG_RANGE = 400.0f;

constexpr u32 PRESS_DEBOUNCE_MS = 300;

// A new ping's map arrow stays on this long, so an off-screen ping can be found.
constexpr u32 ARROW_MS = 8000;

xr_vector<XrrTag> s_tags;
bool s_arrows_dirty = false;

// The 3D tag's own icons, so a ping reads the same in the world and on the map.
const shared_str& ping_spot_type(const XrrTag& tag)
{
    static const shared_str neutral("xrr_ping_location");
    static const shared_str hostile("xrr_ping_hostile_location");
    return tag.hostile ? hostile : neutral;
}

bool same_target(const XrrTag& first, const XrrTag& second)
{
    if (first.kind != second.kind) return false;
    if (first.kind == 1) return first.host_id == second.host_id;
    return first.level == second.level && first.pos.distance_to(second.pos) < SPOT_RETAG_RADIUS;
}

XrrTag* find_own(u64 owner)
{
    for (auto& tag : s_tags)
        if (tag.owner == owner)
            return &tag;
    return nullptr;
}

// Also re-adds the spot the engine drops when the object is unregistered (a mirror going
// offline), once the se-object is back: a spot without one is dropped on the next update.
void keep_entity_spot(const XrrTag& tag)
{
    CMapManager& mm = Level().MapManager();
    CMapLocation* ml = mm.GetMapLocation(ping_spot_type(tag), tag.host_id);
    if (!ml)
    {
        const CALifeSimulator* alife = ai().get_alife();
        if (!alife || !alife->objects().object(tag.host_id, true))
            return;
        ml = mm.AddObjectLocation(ping_spot_type(tag), tag.host_id);
    }
    pcstr hint = ml->GetHintRaw();
    if (!hint || xr_strcmp(hint, tag.nick.c_str()))
        ml->SetHint(tag.nick.c_str());
}

// A world reload takes every spot with it; a spot tag outlives it.
void keep_map_spot(const XrrTag& tag)
{
    if (tag.kind == 1)
    {
        keep_entity_spot(tag);
        return;
    }
    CMapManager& mm = Level().MapManager();
    if (mm.GetPointLocation(CPointMapLocation::ePing, tag.owner))
        return;
    CPointMapLocation* location = mm.AddPointLocation(ping_spot_type(tag), CPointMapLocation::ePing, tag.owner,
                                               tag.level.c_str(), tag.pos);
    location->SetText(tag.nick.c_str());
}

void remove_map_spot(const XrrTag& tag)
{
    if (!g_pGameLevel) return;
    CMapManager& mm = Level().MapManager();
    if (tag.kind == 1)
        mm.RemoveMapLocation(ping_spot_type(tag), tag.host_id);
    else
        mm.RemovePointLocation(CPointMapLocation::ePing, tag.owner);
}

xr_vector<XrrTag>::iterator erase_tag(xr_vector<XrrTag>::iterator it)
{
    remove_map_spot(*it);
    if (it->arrow_until)
        s_arrows_dirty = true;
    return s_tags.erase(it);
}

void apply_remove(u64 owner)
{
    for (auto it = s_tags.begin(); it != s_tags.end(); ++it)
        if (it->owner == owner)
        {
            erase_tag(it);
            return;
        }
}

void apply_place(XrrTag& tag)
{
    for (auto it = s_tags.begin(); it != s_tags.end();)
    {
        if (it->owner == tag.owner || same_target(*it, tag))
            it = erase_tag(it);
        else
            ++it;
    }
    tag.arrow_until = Device.dwTimeGlobal + ARROW_MS;
    tag.color = xrr_player_color(tag.owner);
    s_arrows_dirty = true;
    s_tags.push_back(tag);
    if (g_pGameLevel)
        keep_map_spot(tag);
}

bool should_drop(const XrrTag& tag, u32 now)
{
    if (tag.expire_at && now >= tag.expire_at)
        return true;
    if (tag.kind != 1)
        return false;
    // An entity that does not resolve right now (mirror not spawned yet, NPC offline)
    // keeps its tag.
    CObject* obj = Level().Objects.net_Find(tag.host_id);
    CEntityAlive* alive = obj ? smart_cast<CEntityAlive*>(obj) : nullptr;
    return alive && !obj->getDestroy() && !alive->g_Alive();
}

void publish_arrows()
{
    s_arrows_dirty = false;
    xr_vector<SStickyPointer> entries;
    for (const XrrTag& tag : s_tags)
    {
        if (!tag.arrow_until)
            continue;
        SStickyPointer pointer;
        if (tag.kind == 1)
        {
            pointer.kind = SStickyPointer::eObject;
            pointer.spot_type = ping_spot_type(tag);
            pointer.object_id = tag.host_id;
        }
        else
        {
            pointer.kind = SStickyPointer::ePoint;
            pointer.point_kind = CPointMapLocation::ePing;
            pointer.point_id = tag.owner;
        }
        pointer.rgb = tag.color;
        entries.push_back(pointer);
    }
    sticky_pointers::publish(sticky_pointers::eSourcePings, std::move(entries), false);
}

xr_vector<u8> remove_payload(u64 owner)
{
    XrrWriter writer;
    writer.w_u8(1);          // op = REMOVE
    writer.w_u64(owner);
    return writer.buf;
}

xr_vector<u8> place_payload(const XrrTag& tag, u16 duration_sec)
{
    XrrWriter writer;
    writer.w_u8(0);          // op = PLACE
    writer.w_u64(tag.owner);
    writer.w_str(tag.nick.c_str());
    writer.w_u8(tag.kind);
    writer.w_u8(tag.hostile);
    writer.w_u16(duration_sec);
    if (tag.kind == 1)
        writer.w_u16(tag.host_id);
    else
    {
        writer.w_str(tag.level.c_str());
        writer.w_vec3(tag.pos);
    }
    return writer.buf;
}

void send_tag(XrrHost& host, const xr_vector<u8>& payload)
{
    host.net.send_rpc_all(XrrMsgType::PLAYER_TAG, payload);
}

void send_tag(XrrPeer& peer, const xr_vector<u8>& payload)
{
    peer.net.send_to_host_reliable(XrrMsgType::PLAYER_TAG, payload);
}

bool debounced()
{
    static u32 s_last_press = 0;
    if (Device.dwTimeGlobal - s_last_press < PRESS_DEBOUNCE_MS) return true;
    s_last_press = Device.dwTimeGlobal;
    return false;
}

XrrTag new_tag(XrrHost& host)
{
    XrrTag tag;
    tag.owner = 0;
    tag.nick  = host.net.get_nickname();
    return tag;
}

XrrTag new_tag(XrrPeer& peer)
{
    XrrTag tag;
    tag.owner = peer.net.get_my_snetid();
    tag.nick  = peer.net.get_nickname();
    return tag;
}

// Applies the tag here and returns what goes out. Tagging your own tag's target
// again takes it down.
xr_vector<u8> commit(XrrTag& tag)
{
    if (XrrTag* own = find_own(tag.owner))
        if (same_target(*own, tag))
        {
            apply_remove(tag.owner);
            return remove_payload(tag.owner);
        }

    // The placer's lifetime governs every machine — it goes out on the wire.
    const u16 duration = (g_xrr_tag_duration > 0) ? u16(g_xrr_tag_duration) : 0;
    tag.expire_at = duration ? Device.dwTimeGlobal + u32(duration) * 1000 : 0;
    apply_place(tag);
    return place_payload(tag, duration);
}

u8 hostile_to_actor(CEntityAlive* alive)
{
    CAI_Stalker* stalker = smart_cast<CAI_Stalker*>(alive);
    return (!stalker || stalker->tfGetRelationType(Actor()) == ALife::eRelationTypeEnemy) ? 1 : 0;
}

} // namespace

const xr_vector<XrrTag>& xrr_tags()
{
    return s_tags;
}

void xrr_tag_keypress()
{
    XrrHost* host = xrr_host();
    XrrPeer* peer = host ? nullptr : xrr_peer();
    if (!host && !peer) return;
    if (!g_pGameLevel) return;
    CActor* actor = Actor();
    if (!actor || !actor->g_Alive()) return;
    if (debounced()) return;

    SPickParam& pp = HUD().GetPick();
    collide::rq_result& RQ = pp.result;
    if (RQ.range < MIN_TAG_RANGE || RQ.range > MAX_TAG_RANGE) return;

    // Anything but a live, host-addressable creature degrades to a spot tag.
    XrrTag tag = host ? new_tag(*host) : new_tag(*peer);
    tag.level = Level().name().c_str();
    tag.pos.mad(pp.defs.start, pp.defs.dir, RQ.range);

    CGameObject*  go    = RQ.O ? smart_cast<CGameObject*>(RQ.O) : nullptr;
    CEntityAlive* alive = go ? smart_cast<CEntityAlive*>(go) : nullptr;
    if (alive && alive->g_Alive() && alive != actor && !xrr_is_player_dummy(alive->ID()))
    {
        // On a peer only a mirror is host-addressable: its id is the host's.
        if (host || xrr_is_npc_mirror(alive))
        {
            tag.host_id = alive->ID();
            tag.kind = 1;
            tag.hostile = hostile_to_actor(alive);
        }
    }

    const xr_vector<u8> payload = commit(tag);
    if (host)
        send_tag(*host, payload);
    else
        send_tag(*peer, payload);
}

void xrr_tag_place_from_map(const char* level_name, const Fvector& pos, u16 object_id)
{
    XrrHost* host = xrr_host();
    XrrPeer* peer = host ? nullptr : xrr_peer();
    if (!host && !peer) return;
    if (!g_pGameLevel || !level_name) return;
    if (debounced()) return;

    XrrTag tag = host ? new_tag(*host) : new_tag(*peer);
    tag.level = level_name;
    tag.pos = pos;
    tag.map_only = xr_strcmp(level_name, Level().name().c_str()) != 0;

    // The in-world key's rule: only a live, host-addressable creature is an entity tag.
    CObject* obj = object_id != u16(-1) ? Level().Objects.net_Find(object_id) : nullptr;
    CEntityAlive* alive = obj ? smart_cast<CEntityAlive*>(obj) : nullptr;
    if (alive && alive->g_Alive() && alive != Actor() && !xrr_is_player_dummy(object_id) &&
        (host || xrr_is_npc_mirror(obj)))
    {
        tag.kind = 1;
        tag.host_id = object_id;
        tag.hostile = hostile_to_actor(alive);
        tag.map_only = false;
    }

    const xr_vector<u8> payload = commit(tag);
    if (host)
        send_tag(*host, payload);
    else
        send_tag(*peer, payload);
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

    if (tag.kind == 1)
    {
        tag.host_id = rd.r_u16();
    }
    else
    {
        XrrStrView lvl = rd.r_str();
        tag.pos = rd.r_vec3();
        tag.level.assign(lvl.ptr, lvl.len);
    }
    if (!rd.good()) return false;

    // Spot coords belong to the tagger's level: elsewhere the tag is a map spot only.
    if (tag.kind == 0)
        tag.map_only = !g_pGameLevel || xr_strcmp(Level().name().c_str(), tag.level.c_str()) != 0;

    // From local receive time: host and peer clocks are not comparable.
    tag.expire_at = duration ? Device.dwTimeGlobal + u32(duration) * 1000 : 0;
    apply_place(tag);
    return true;
}

void xrr_tag_update()
{
    if (!g_pGameLevel || (s_tags.empty() && !s_arrows_dirty)) return;

    const u32 now = Device.dwTimeGlobal;
    for (auto it = s_tags.begin(); it != s_tags.end();)
    {
        if (should_drop(*it, now))
        {
            it = erase_tag(it);
            continue;
        }
        if (it->arrow_until && now >= it->arrow_until)
        {
            it->arrow_until = 0;
            s_arrows_dirty = true;
        }
        const u32 color = xrr_player_color(it->owner);
        if (color != it->color)
        {
            it->color = color;
            if (it->arrow_until)
                s_arrows_dirty = true;
        }
        if (it->kind == 0)
            it->map_only = xr_strcmp(it->level.c_str(), Level().name().c_str()) != 0;
        keep_map_spot(*it);
        ++it;
    }
    if (s_arrows_dirty)
        publish_arrows();
}

void xrr_tags_end_level()
{
    for (auto it = s_tags.begin(); it != s_tags.end();)
        it = it->kind == 1 ? erase_tag(it) : std::next(it);
    xrr_tag_render_destroy();
}

void xrr_tags_end_session()
{
    for (const XrrTag& tag : s_tags)
        remove_map_spot(tag);
    s_tags.clear();
    publish_arrows();
    xrr_tag_render_destroy();
}
