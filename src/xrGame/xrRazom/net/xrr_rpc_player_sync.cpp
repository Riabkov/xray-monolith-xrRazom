#include "stdafx.h"
#include "pch_script.h"
#include "xrr_net_rpc.h"
#include "xrr_net_manager.h"
#include "xrr_rpc_player_sync.h"
#include "xrr_rpc_world.h"
#include "../core/xrr_buf.h"
#include "../player/xrr_player_manager.h"
#include "../mirror/xrr_mirror_helpers.h"
#include "../mirror/xrr_mirror_registry.h"
#include "../player/xrr_peer_avatar.h"
#include "../player/xrr_player_sync.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_id_space.h"
#include "../sync/xrr_item_facts_host.h"
#include "../sync/xrr_item_facts.h"
#include "../sync/xrr_tag_sync.h"
#include "../sync/xrr_chat.h"
#include "../sync/xrr_item_snapshot.h"
#include "../sync/xrr_container_sync.h"
#include "../sync/xrr_entity_release.h"
#include "../sync/xrr_possession.h"
#include "../sync/xrr_physics_sync.h"
#include "../sync/xrr_wounded.h"
#include "../ai/xrr_ai_flags.h"
#include "GameObject.h"
#include "Actor.h"
#include "actor_defs.h"
#include "CharacterPhysicsSupport.h"
#include "PHMovementControl.h"
#include "Level.h"
#include "ai_object_location.h"
#include "Inventory.h"
#include "Weapon.h"
#include "WeaponKnife.h"
#include "ai_space.h"
#include "script_engine.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "level_graph.h"
#include "xrServer_Objects_ALife_Items.h"
#include <steam/isteamnetworkingsockets.h>

static void relay_reliable_to_others(XrrHost& host, HSteamNetConnection sender,
                                     const xr_vector<u8>& raw)
{
    host.net.relay_raw_reliable_except(sender, raw);
}

// One-way lag, sizing the avatar's CrPr prediction steps.
static u32 gns_lag_ms(HSteamNetConnection sender)
{
    SteamNetConnectionRealTimeStatus_t status{};
    if (SteamNetworkingSockets()->GetConnectionRealTimeStatus(sender, &status, 0, nullptr) == k_EResultOK
        && status.m_nPing > 0)
    {
        int ping = status.m_nPing;
        if (ping > 400) ping = 400;
        return u32(ping) / 2u;
    }
    return 0;
}

static CObject* resolve_dummy_object(XrrNetManager& net, u64 sender_netid, const char* tag)
{
    auto& logged = xrr_player_sync_state().no_avatar_logged;
    const u16 avatar_id = net.dummies().avatar_id(sender_netid);
    if (avatar_id == u16(-1))
    {
        if (logged.insert({ sender_netid, tag }).second)
            Msg("![xrRazom][player-sync] %s: no avatar for peer=%llu (logged once until it registers)",
                tag, sender_netid);
        return nullptr;
    }

    logged.erase(logged.lower_bound({ sender_netid, nullptr }),
                 logged.lower_bound({ sender_netid + 1, nullptr }));
    return Level().Objects.net_Find(avatar_id);
}

// PLAYER_STATE

struct PlayerStateSample
{
    u64 sender_netid = 0;
    u16 seq  = 0;
    u16 mask = 0;

    Fvector pos{ 0, 0, 0 };
    Fvector vel{ 0, 0, 0 };
    float body_yaw = 0, torso_yaw = 0, torso_pitch = 0, torso_roll = 0;
    float health = 0, radiation = 0;
    u8 flags = 0, slot = 0;
    u32 mstate = 0;
    u8 weapon_state = 0, weapon_substate = 0;
    bool have_vel = false;

    Fvector     phys_lin_vel { 0, 0, 0 };
    Fquaternion phys_quat;
    bool        have_phys = false;

    void read(XrrReader& rd)
    {
        phys_quat.x = phys_quat.y = phys_quat.z = 0.f; phys_quat.w = 1.f;

        sender_netid = rd.r_u64();
        seq  = rd.r_u16();
        mask = rd.r_u16();

        if (mask & AI_POS)
            pos = rd.r_vec3();
        if (mask & AI_YAW)
            body_yaw = rd.r_f32();
        if (mask & AI_AIM)
        {
            torso_yaw = rd.r_f32();
            torso_pitch = rd.r_f32();
        }
        if (mask & AI_HEALTH)
            health = rd.r_f32();
        if (mask & AI_FLAGS)
        {
            flags  = rd.r_u8();
            slot   = rd.r_u8();
            mstate = rd.r_u32();   // PLAYER_STATE-only extension of the AI_FLAGS slice
        }
        if (mask & AI_WEAPON_STATE)
        {
            weapon_state    = rd.r_u8();
            weapon_substate = rd.r_u8();
        }
        if (mask & PLAYER_RADIATION)
            radiation = rd.r_f32();
        if (mask & PLAYER_LEAN)
            torso_roll = rd.r_f32();
        if (mask & PLAYER_VEL)
        {
            vel = rd.r_vec3();
            have_vel = true;
        }
        if (mask & PLAYER_PHYS)
        {
            phys_lin_vel = rd.r_vec3();
            phys_quat    = rd.r_quat();
            have_phys = true;
        }
    }
};

// true = applied to a live avatar; only then is the sample passed on.
static bool apply_player_state(XrrNetManager& net, HSteamNetConnection sender,
                               const PlayerStateSample& s)
{
    CXrrPeerAvatar* avatar = smart_cast<CXrrPeerAvatar*>(
        resolve_dummy_object(net, s.sender_netid, "PLAYER_STATE"));
    // A stale sample is neither applied nor relayed, bar the join seed's weapon state,
    // which no later sample carries.
    if (avatar && !avatar->accept_state_seq(s.seq))
    {
        if ((s.mask & AI_WEAPON_STATE) && avatar->g_Alive())
            avatar->apply_weapon_state(s.weapon_state, s.weapon_substate);
        return false;
    }

    // Before the alive test: the wounded tracker also runs before the avatar spawns.
    if (s.mask & AI_FLAGS)
        xrr_wounded_observe(s.sender_netid, (s.mstate & XRR_MSTATE_WOUNDED) != 0);

    if (!avatar || !avatar->g_Alive()) return false;

    avatar->apply_player_state(s.mask, s.pos, s.body_yaw, s.torso_yaw, s.torso_pitch,
                               s.torso_roll, s.health, s.mstate, s.flags, s.slot,
                               s.have_vel, s.vel,
                               s.have_phys, s.phys_quat, s.phys_lin_vel,
                               gns_lag_ms(sender));
    if (s.mask & AI_WEAPON_STATE)
        avatar->apply_weapon_state(s.weapon_state, s.weapon_substate);
    return true;
}

static void finish_player_state(XrrHost& host, HSteamNetConnection sender,
                                const xr_vector<u8>& raw, const PlayerStateSample& s)
{
    host.net.relay_player_state_to_all_except(sender, raw);

    const xr_string& nick = host.net.get_player_manager()->peer_nickname(s.sender_netid);
    host.net.peer_db().capture_player_state(nick.c_str(), s.mask,
        s.pos, s.body_yaw, s.torso_yaw, s.health, s.radiation);
}

static void handle_player_state(XrrUp& c)
{
    PlayerStateSample s;
    s.read(c.rd);
    if (!g_pGameLevel) return;

    if (apply_player_state(c.host.net, c.conn, s))
        finish_player_state(c.host, c.conn, c.raw, s);
}

static void handle_player_state(XrrDown& c)
{
    PlayerStateSample s;
    s.read(c.rd);
    if (!g_pGameLevel) return;

    if (!apply_player_state(c.peer.net, c.conn, s)) return;

    // Not while a restore is pending: empty equipment would wipe the host's PeerDb.
    if (!xrr_player_sync_state().sent_initial_full_to_host)
    {
        if (!c.peer.net.pending_restore().has_pending())
        {
            xrr_player_sync_state().sent_initial_full_to_host = true;
            xrr_player_sync_send_full(/*to_netid (unused on peer)*/ 0);
        }
    }
}

// PLAYER_EQUIPPED

struct PlayerEquipped
{
    u64       sender_netid = 0;
    xr_string visual, armor, weapon, helmet;
    u8        active_slot = 0, addon_state = 0, fire_mode_index = 0, gl_mode = 0, lights = 0;
    u16       device_id = 0;
    u16       weapon_item_id = 0, outfit_item_id = 0, helmet_item_id = 0,
              torch_item_id = 0, worn_light_id = 0;

    bool read(XrrReader& rd)
    {
        sender_netid               = rd.r_u64();
        XrrStrView visual_sv       = rd.r_str();
        XrrStrView armor_sv        = rd.r_str();
        XrrStrView weapon_sv       = rd.r_str();
        active_slot                = rd.r_u8();
        addon_state                = rd.r_u8();
        device_id                  = rd.r_u16();
        fire_mode_index            = rd.r_u8();
        gl_mode                    = rd.r_u8();
        lights                     = rd.r_u8();

        // Item ids: 0xFFFF = slot empty. A short packet is dropped whole rather than
        // read as "naked".
        XrrStrView helmet_sv = rd.r_str();
        weapon_item_id       = rd.r_u16();
        outfit_item_id       = rd.r_u16();
        helmet_item_id       = rd.r_u16();
        torch_item_id        = rd.r_u16();
        worn_light_id        = rd.r_u16();
        if (!rd.good())
        {
            Msg("![xrRazom] PLAYER_EQUIPPED from %llu: short packet — dropped", sender_netid);
            return false;
        }
        helmet.assign(helmet_sv.ptr, helmet_sv.len);

        visual.assign(visual_sv.ptr, visual_sv.len);
        armor.assign (armor_sv.ptr,  armor_sv.len);
        weapon.assign(weapon_sv.ptr, weapon_sv.len);
        return true;
    }
};

static void defer_player_equipped(XrrNetManager& net, const PlayerEquipped& e)
{
    net.dummies().defer_player_equipped(e.sender_netid,
        e.visual.c_str(), e.weapon.c_str(), e.active_slot,
        e.lights, e.device_id,
        e.addon_state, e.fire_mode_index, e.gl_mode, e.weapon_item_id,
        e.outfit_item_id, e.helmet_item_id, e.torch_item_id, e.worn_light_id);
}

// false = the sender has no avatar id yet.
static bool apply_player_equipped(XrrNetManager& net, const PlayerEquipped& e)
{
    net.dummies().set_armor(e.sender_netid, e.armor.c_str());

    u16 avatar_id = net.dummies().avatar_id(e.sender_netid);
    if (avatar_id == u16(-1)) return false;

    if (CObject* obj = Level().Objects.net_Find(avatar_id))
    {
        // The setup drain runs after RPC dispatch in the same tick and would
        // replay an older deferred snapshot on top of this one.
        net.dummies().clear_deferred_equipped(e.sender_netid);

        if (CXrrPeerAvatar* avatar = smart_cast<CXrrPeerAvatar*>(obj))
            avatar->apply_equipped(e.visual.c_str(), e.weapon.c_str(),
                                   e.active_slot, e.addon_state,
                                   e.fire_mode_index, e.gl_mode,
                                   e.device_id, e.lights,
                                   e.weapon_item_id, e.outfit_item_id, e.helmet_item_id,
                                   e.torch_item_id, e.worn_light_id);
        else
            Msg("![xrRazom] PLAYER_EQUIPPED: id %u (peer %llu) resolved to non-avatar '%s' — dropped",
                avatar_id, e.sender_netid, obj->cNameSect().c_str());
    }
    else
        defer_player_equipped(net, e);
    return true;
}

static void handle_player_equipped(XrrUp& c)
{
    PlayerEquipped e;
    if (!e.read(c.rd)) return;
    if (!g_pGameLevel) return;

    XrrNetManager& net = c.host.net;
    apply_player_equipped(net, e);

    relay_reliable_to_others(c.host, c.conn, c.raw);

    // The host's world holds the peer's items, so the id names a live object.
    CObject* device = e.device_id != u16(-1) ? Level().Objects.net_Find(e.device_id) : nullptr;
    xr_string nick = net.get_player_manager()->peer_nickname(e.sender_netid);
    net.peer_db().capture_player_equipped(nick.c_str(),
        e.visual.c_str(), e.armor.c_str(), e.helmet.c_str(),
        device ? device->cNameSect().c_str() : "", e.weapon.c_str(),
        e.active_slot, e.addon_state, static_cast<s8>(e.fire_mode_index),
        e.gl_mode, e.weapon_item_id, e.outfit_item_id, e.helmet_item_id, e.lights);
}

static void handle_player_equipped(XrrDown& c)
{
    PlayerEquipped e;
    if (!e.read(c.rd)) return;
    if (!g_pGameLevel) return;

    if (!apply_player_equipped(c.peer.net, e))
        defer_player_equipped(c.peer.net, e);
}

// PLAYER_GRENADE_THROW
struct GrenadeThrowWire
{
    u64        sender_netid;
    u32        grenade_id;
    XrrStrView section;
    Fvector    origin;
    Fvector    velocity;

    void read(XrrReader& rd)
    {
        sender_netid = rd.r_u64();
        grenade_id   = rd.r_u32();
        section      = rd.r_str();
        origin       = rd.r_vec3();
        velocity     = rd.r_vec3();
    }
};

static void handle_player_grenade_throw(XrrDown& c)
{
    GrenadeThrowWire g;
    g.read(c.rd);
    if (!g_pGameLevel) return;

    char sec_buf[128];
    xrr_copy_strview(sec_buf, g.section);

    if (g.sender_netid == c.peer.net.get_my_snetid())
    {
        // Our own throw relayed back: no avatar of ourselves, the swing already played.
        CGameObject* me = smart_cast<CGameObject*>(Level().CurrentEntity());
        if (!me) return;

        PendingPeerGrenade e;
        e.section         = sec_buf;
        e.pos             = g.origin;
        e.vel             = g.velocity;
        e.lvid            = me->ai_location().level_vertex_id();
        e.gvid            = me->ai_location().game_vertex_id();
        e.entity_id       = 0;
        e.initiator_id    = me->ID();
        e.host_grenade_id = g.grenade_id;
        c.peer.net.mirrors().enqueue_grenade(std::move(e));
        return;
    }

    CXrrPeerAvatar* avatar = smart_cast<CXrrPeerAvatar*>(
        resolve_dummy_object(c.peer.net, g.sender_netid, "PLAYER_GRENADE_THROW"));
    if (!avatar) return;

    // Relayed by the host, so grenade_id is the host's id.
    avatar->apply_grenade_throw(sec_buf, g.grenade_id, g.origin, g.velocity);
}

// The host mints the missile and relays the re-stamped packet to every peer, the thrower included.
static void handle_player_grenade_throw(XrrUp& c)
{
    GrenadeThrowWire g;
    g.read(c.rd);
    if (!g_pGameLevel) return;

    XrrNetManager& net          = c.host.net;
    const u64      sender_netid = g.sender_netid;
    const Fvector& origin       = g.origin;
    const Fvector& velocity     = g.velocity;

    char sec_buf[128];
    xrr_copy_strview(sec_buf, g.section);

    CXrrPeerAvatar* avatar = smart_cast<CXrrPeerAvatar*>(
        resolve_dummy_object(net, sender_netid, "PLAYER_GRENADE_THROW"));
    if (!avatar) return;

    // Inbound grenade_id is vestigial on the host: the thrower destroyed its fake.
    avatar->drive_throw_pose(sec_buf);

    // Nothing retries a failure below; the thrower has already spent its missile.
    CALifeSimulator* a = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!a)
    {
        Msg("![xrRazom][grenade] throw by peer %llu (%s) dropped — no a-life; the "
            "thrower's missile is lost", sender_netid, sec_buf);
        return;
    }

    CSE_Abstract* se = a->spawn_item(sec_buf, origin,
                                     avatar->ai_location().level_vertex_id(),
                                     avatar->ai_location().game_vertex_id(),
                                     u16(-1), true);
    if (!se)
    {
        Msg("![xrRazom][grenade] spawn(%s) failed for peer %llu — the thrower's "
            "missile is lost", sec_buf, sender_netid);
        return;
    }

    const u32 host_grenade_id = se->ID;
    // Spawn-only: the relay below is the announcement, but a bolt picked back up
    // still owes peers its ITEM_MOVE.
    xrr_suppress_world_item(se->ID, 0, /*spawn_only=*/true);

    // Matches vanilla's spawn_fake_missile, which never saves a thrown missile.
    if (auto* ao = smart_cast<CSE_ALifeObject*>(se))
        ao->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);

    if (CSE_ALifeDynamicObject* dyn = smart_cast<CSE_ALifeDynamicObject*>(se))
        if (!dyn->m_bOnline)
            a->add_online(dyn, true);

    // entity_id pre-filled: the drain skips the spawn and only activates the throw.
    PendingPeerGrenade e;
    e.section         = sec_buf;
    e.pos             = origin;
    e.vel             = velocity;
    e.lvid            = avatar->ai_location().level_vertex_id();
    e.gvid            = avatar->ai_location().game_vertex_id();
    e.entity_id       = u16(host_grenade_id);
    e.initiator_id    = avatar->ID();
    e.host_grenade_id = 0;
    e.since_ms        = Device.dwTimeGlobal;
    e.since_frame     = Device.dwFrame;
    net.mirrors().enqueue_grenade(std::move(e));

    // raw layout: [type:u8][netid:u64][grenade_id:u32][...]
    {
        xr_vector<u8> relay = c.raw;
        if (relay.size() >= 1 + 8 + 4)
        {
            u8* p = relay.data() + 1 + 8;
            p[0] = u8((host_grenade_id      ) & 0xFF);
            p[1] = u8((host_grenade_id >>  8) & 0xFF);
            p[2] = u8((host_grenade_id >> 16) & 0xFF);
            p[3] = u8((host_grenade_id >> 24) & 0xFF);
        }
        // Excluding no connection reaches the thrower too.
        net.relay_raw_reliable_except(k_HSteamNetConnection_Invalid, relay);
    }
}

// PLAYER_DIED

// false = no avatar for the sender.
static bool apply_player_died(XrrNetManager& net, u64 sender_netid)
{
    CXrrPeerAvatar* avatar = smart_cast<CXrrPeerAvatar*>(
        resolve_dummy_object(net, sender_netid, "PLAYER_DIED"));
    if (!avatar) return false;
    avatar->apply_death();
    return true;
}

static void handle_player_died(XrrUp& c)
{
    u64 sender_netid = c.rd.r_u64();
    if (!g_pGameLevel) return;

    // The sampled health stream stops at the sender's AlreadyDie() latch,
    // so its last value predates the killing blow.
    const xr_string nick = c.host.net.get_player_manager()->peer_nickname(sender_netid);
    if (PeerPlayerData* pd = c.host.net.peer_db().find(nick.c_str()))
        pd->health = 0.f;

    if (apply_player_died(c.host.net, sender_netid))
        relay_reliable_to_others(c.host, c.conn, c.raw);
}

static void handle_player_died(XrrDown& c)
{
    u64 sender_netid = c.rd.r_u64();
    if (!g_pGameLevel) return;

    apply_player_died(c.peer.net, sender_netid);
}

// A peer's drop raises no engine drop callback on the host.
static void raise_peer_item_drop(u16 avatar_id, u16 item_id)
{
    lua_State* L = ai().script_engine().lua();
    lua_pushnumber(L, avatar_id);
    lua_pushnumber(L, item_id);
    if (!xrr_lua_call_safe(L, "xrr_host_on_peer_item_drop", 2))
        Msg("![xrRazom][possess] drop: xrr_host_on_peer_item_drop missing — "
            "item %u dropped with no drop callback", item_id);
}

// ITEM_INTENT DROP: a possession change, not a spawn. The dropper already holds
// the entity, so each arm suppresses its spawn echo.
void xrr_handle_player_item_drop(XrrUp& c)
{
    XrrReader& rd   = c.rd;
    Fvector pos     = rd.r_vec3();   // non-const: xrr_transfer_item takes its address
    u32   lvid      = rd.r_u32();
    u16   gvid      = rd.r_u16();
    u32   shared_id = rd.r_u32();
    if (!rd.good()) return;

    XrrItemSnapshot snap;
    if (!snap.read(rd) || snap.section.empty()) return;

    if (!ai().get_alife()) return;
    XrrNetManager& net = c.host.net;

    const u16 item_id = (shared_id <= 0xFFFFu) ? static_cast<u16>(shared_id) : u16(-1);

    const u64 netid     = c.sender;
    const u16 avatar_id = net.dummies().avatar_id(netid);

    if (item_id != u16(-1) && avatar_id != u16(-1)
        && xrr_avatar_holds_item(avatar_id, item_id, snap.section.c_str()))
    {
        xrr_suppress_world_item(item_id, static_cast<u32>(c.conn));
        if (xrr_transfer_item(item_id, u16(-1), &pos, &snap, lvid, gvid))
        {
            raise_peer_item_drop(avatar_id, item_id);
            return;
        }
        Msg("![xrRazom][possess] drop: %s(%u) is held by avatar %u but the transfer failed — "
            "the paired REMOVE will destroy it and the dropper keeps an untracked copy",
            snap.section.c_str(), item_id, avatar_id);
        return;
    }

    // Identity or nothing: a refused promotion leaves the dropper's copy untracked
    // rather than minting a second entity under a number it cannot reach.
    if (item_id == u16(-1)) return;
    if (xrr_server_entity(item_id))
    {
        xrr_restate_item_to_sender(item_id, snap.section.c_str(), static_cast<u32>(c.conn), "drop");
        return;
    }
    // A host destroy (turn-in consume) drops the PeerDb row and frees the id
    // before the paired REMOVE: an id the sender neither leases nor reports was destroyed.
    const xr_string       nick = net.get_player_manager()->peer_nickname(c.sender);
    const PeerPlayerData* pd   = net.peer_db().find(nick.c_str());
    const bool leased = xrr::idspace::host_lease_owner_of(item_id) == netid;
    if (!leased && !(pd && pd->inventory.count(item_id)))
    {
        Msg("![xrRazom][possess] drop: %s(%u) is neither leased to nor reported by the dropper — "
            "not re-created", snap.section.c_str(), item_id);
        return;
    }
    CSE_Abstract* se = xrr_promote_leased_id(item_id, snap, pos, lvid, gvid);
    if (!se) return;

    // Client-only fields (remaining_uses, GL round) and the se_object blob.
    xrr_defer_item_props(se->ID, snap);

    xrr_suppress_world_item(static_cast<u16>(se->ID), static_cast<u32>(c.conn));
    raise_peer_item_drop(avatar_id, static_cast<u16>(se->ID));
}

// Mods veto pickups from Lua state only the host holds (decoy display tables);
// the peer's own actor_on_item_before_pickup reads an empty copy. An absent hook allows.
static bool peer_pickup_allowed(lua_State* L, u16 avatar_id, u16 item_id)
{
    if (!L) return true;
    lua_getglobal(L, "xrr_host_peer_pickup_allowed");
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return true; }
    lua_pushnumber(L, avatar_id);
    lua_pushnumber(L, item_id);
    if (!xrr_lua_pcall(L, 2, 1, "xrr_host_peer_pickup_allowed")) return true;
    const bool r = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    return r;
}

// ITEM_INTENT TAKE_GROUND arrives before any local take: the ITEM_MOVE this
// handler states IS the picker's take, so every refusal refuses for everyone.
void xrr_handle_player_item_pickup(XrrUp& c)
{
    XrrReader& rd = c.rd;
    XrrStrView section_sv = rd.r_str();
    const Fvector pickup_pos = rd.r_vec3();
    u32 shared_id = rd.r_u32();
    if (!rd.good()) return;

    // objects() is protected on the non-const simulator.
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    char sec_buf[128];
    xrr_copy_strview(sec_buf, section_sv);

    const u64 netid    = c.sender;
    const u16 avatar_h = c.host.net.dummies().avatar_id(netid);

    if (shared_id == 0 || shared_id > 0xFFFFu)
    {
        Msg("![xrRazom][possess] pickup: key %u (%s) is not a shared id — fuzzy arm "
            "retired, ignored", shared_id, sec_buf);
        return;
    }

    CSE_Abstract* se = alife->objects().object(static_cast<u16>(shared_id), true);
    if (!se)
    {
        // spawn_fake_missile puts a thrown missile on the server without registering it in alife.
        se = xrr_server_entity(static_cast<u16>(shared_id));
    }
    if (!se)
    {
        Msg("![xrRazom][possess] pickup: id %u (%s) names nothing here — refused",
            shared_id, sec_buf);
        return;
    }
    if (se->ID_Parent != u16(-1))
    {
        // The winner's ITEM_MOVE already reached the loser; no corrective needed.
        xrr_note_possession_contended("ground-pickup", static_cast<u16>(shared_id),
                                      se->s_name.c_str(), u16(-1), se->ID_Parent);
        return;
    }

    if (!smart_cast<CSE_ALifeItem*>(se)
        || xr_strcmp(se->s_name.c_str(), sec_buf) != 0)
    {
        Msg("![xrRazom][possess] pickup: shared id %u is %s on the host, peer says %s — "
            "id collision, ignored", shared_id, se->s_name.c_str(), sec_buf);
        return;
    }
    CSE_ALifeDynamicObject* best = smart_cast<CSE_ALifeDynamicObject*>(se);
    if (!best) return;

    // Id, class and section can agree by accident: a peer's bootstrap loadout
    // sits on ids the host gave unrelated entities. A genuine pickup is colocated.
    CObject* live = Level().Objects.net_Find(static_cast<u16>(best->ID));
    {
        constexpr float NAMED_ID_MATCH_DIST_SQ = 16.f * 16.f;
        // o_Position is the spawn position and goes stale once the item moves.
        Fvector host_pos = live ? live->Position() : best->o_Position;
        const float   d2 = pickup_pos.distance_to_sqr(host_pos);
        if (d2 > NAMED_ID_MATCH_DIST_SQ)
        {
            Msg("![xrRazom][possess] pickup: shared id %u (%s) sits %.0f m from the "
                "peer's pickup point — id collision, ignored",
                shared_id, sec_buf, _sqrt(d2));
            return;
        }
    }

    // `live` beside m_bOnline: Process_event_ownership validates against live
    // client objects.
    if (avatar_h != u16(-1) && (best->m_bOnline || live))
    {
        if (!peer_pickup_allowed(c.L, avatar_h, static_cast<u16>(best->ID)))
        {
            Msg("[xrRazom][possess] pickup: %s(%u) vetoed by a host pickup hook — refused",
                best->s_name.c_str(), best->ID);
            return;
        }
        if (xrr_peer_take_item(static_cast<u16>(best->ID), avatar_h))
            return;
    }

    Msg("![xrRazom][possess] pickup: %s(%u) not transferable (avatar=%u online=%d live=%d) — "
        "REFUSED, nothing moved anywhere", best->s_name.c_str(), best->ID,
        avatar_h, best->m_bOnline ? 1 : 0, live ? 1 : 0);
}

static void handle_player_inventory(XrrUp& c)
{
    XrrReader& rd  = c.rd;
    u32 money      = rd.r_u32();
    u16 item_count = rd.r_u16();
    xr_vector<PeerInventoryItem> items;
    items.reserve(item_count);
    for (u16 i = 0; i < item_count && rd.good(); ++i)
    {
        PeerInventoryItem item;
        item.read_entry(rd);
        items.push_back(std::move(item));
    }
    xr_string qslots[4];
    for (int i = 0; i < 4 && rd.good(); ++i)
    {
        XrrStrView sv = rd.r_str();
        qslots[i].assign(sv.ptr, sv.len);
    }

    XrrNetManager& net = c.host.net;
    xr_string nick = net.get_player_manager()->peer_nickname(c.sender);
    net.peer_db().store_inventory(nick.c_str(), money, items);
    net.peer_db().capture_quickslots(nick.c_str(), qslots);

    const u64 netid  = c.sender;
    const u16 avatar = net.dummies().avatar_id(netid);
    const PeerPlayerData* pd = net.peer_db().find(nick.c_str());
    if (avatar != u16(-1) && pd)
        xrr_promote_reported_lease_bolts(netid, avatar, *pd,
                                         static_cast<u32>(c.conn));
}

static void handle_request_inventory(XrrDown& c)
{
    xrr_player_inventory_send_now(&c.peer.net);
}

static u32 s_inv_remove_noop_lines = 0;

// ITEM_INTENT ADD / REMOVE / MUTATE; the dispatcher has already consumed op.
void xrr_handle_inv_item_op(u8 op, XrrUp& c)
{
    XrrReader& rd = c.rd;
    const u32 pid = rd.r_u32();
    if (!rd.good()) return;

    XrrNetManager* mgr = &c.host.net;
    const HSteamNetConnection sender = c.conn;

    xr_string nick = mgr->get_player_manager()->peer_nickname(c.sender);

    // avatar_id is u16(-1) before CLIENT_READY; the entity half is then skipped.
    const u64 sender_netid = c.sender;
    const u16 avatar_id    = mgr->dummies().avatar_id(sender_netid);
    const u16 item_id      = (pid <= 0xFFFFu) ? static_cast<u16>(pid) : u16(-1);

    switch (op)
    {
    case 0:  // ADD
    {
        XrrItemSnapshot snap;
        if (!snap.read(rd)) return;
        const u8 slot  = rd.r_u8();
        const u8 place = rd.r_u8();
        if (!rd.good()) return;

        const PeerInventoryItem it = xrr_peer_item_from_snapshot(pid, snap, slot, place);
        mgr->peer_db().on_item_add(nick.c_str(), pid, it);
        if (item_id != u16(-1) && avatar_id != u16(-1))
        {
            // The sender is excluded from the creation fact: it predicted the
            // item, and the echo would carry a snapshot older than its MUTATEs.
            if (xrr_avatar_holds_item(avatar_id, item_id, snap.section.c_str()))
                snap.apply_se_data_to_cse(item_id);
            else if (!xrr_section_is_bolt(snap.section.c_str())
                     && xrr_promote_peer_item_into_avatar(sender_netid, avatar_id, item_id, snap))
                xrr_suppress_world_item(item_id, static_cast<u32>(sender));
        }
        break;
    }
    case 1:  // REMOVE
    {
        const u8 reason = rd.r_u8();
        if (item_id != u16(-1))
        {
            // REMOVE carries no section; the sender's own ADD recorded one. A copy:
            // the release below erases that row.
            xr_string section;
            if (const PeerPlayerData* pd = mgr->peer_db().find(nick.c_str()))
                if (const auto row = pd->inventory.find(pid); row != pd->inventory.end())
                    section = row->second.section;

            // A no-op is expected when a preceding intent already re-homed the
            // entity, but only this line tells it from a stale id.
            if (!xrr_destroy_avatar_item(avatar_id, item_id, reason, section.c_str())
                && avatar_id != u16(-1)
                && xrr_log_budget(s_inv_remove_noop_lines, 40))
            {
                CSE_Abstract* se = xrr_server_entity(item_id);
                Msg("[xrRazom][diag] InvRemove no-op: '%s' id=%u reason=%u — avatar %u does not "
                    "hold it (entity %s, parent %d)", nick.c_str(), item_id, (u32)reason,
                    avatar_id, se ? se->s_name.c_str() : "<none>", se ? int(se->ID_Parent) : -1);
            }
        }
        mgr->peer_db().on_item_remove(nick.c_str(), pid);
        break;
    }
    case 2:  // MUTATE
    {
        const u16 mask = rd.r_u16();
        if (!rd.good()) return;

        PeerInventoryItem diff{};
        if (!xrr_read_inv_fields(rd, mask, diff)) return;

        PeerPlayerData* pd = mgr->peer_db().find(nick.c_str());
        const bool unknown = pd && pd->inventory.find(pid) == pd->inventory.end();
        if (unknown)
        {
            // CInventory::Take fires MUTATE(SLOT|PLACE) before OnItemTake's ADD,
            // which restates those fields; anything else is real drift.
            if (0 == (mask & ~u16(INV_F_SLOT | INV_F_PLACE | INV_F_SE_DATA)))
                return;

            // The peer owns this state, so it restates it wholesale.
            static std::unordered_map<HSteamNetConnection, u32> s_last_recover_ms;
            static std::unordered_map<HSteamNetConnection, u32> s_suppressed;
            const u32 now = Device.dwTimeGlobal;
            u32& last = s_last_recover_ms[sender];
            u32& hidden = s_suppressed[sender];
            if (last == 0 || (now - last) >= 5000)
            {
                last = now;
                mgr->send_rpc_to_conn(sender, XrrMsgType::REQUEST_INVENTORY, xr_vector<u8>{});
                Msg("[xrRazom][INV] MUTATE for unknown pid=%u mask=0x%03X from '%s' — "
                    "REQUEST_INVENTORY (drift recovery, %u suppressed since the last)",
                    pid, u32(mask), nick.c_str(), hidden);
                hidden = 0;
            }
            else
                ++hidden;
            return;
        }

        mgr->peer_db().on_item_mutate(nick.c_str(), pid, mask, diff);
        if (item_id != u16(-1))
        {
            xrr_mutate_avatar_item(avatar_id, item_id, mask, diff);

            // Forwarded as received: the host's own capture could restate a set
            // the mirror never took.
            XrrItemSnapshot fwd;
            xrr_merge_inv_fields(mask, diff, fwd);
            xrr_forward_item_state(item_id, mask, fwd, static_cast<u32>(sender));
        }
        break;
    }
    default:
        Msg("! [xrRazom][INV] ITEM_INTENT from '%s' with unknown op=%u pid=%u",
            nick.c_str(), (u32)op, pid);
        break;
    }
}

static void handle_player_quickslots(XrrUp& c)
{
    xr_string slots[4];
    for (int i = 0; i < 4 && c.rd.good(); ++i)
    {
        XrrStrView sv = c.rd.r_str();
        slots[i].assign(sv.ptr, sv.len);
    }
    xr_string nick = c.host.net.get_player_manager()->peer_nickname(c.sender);
    c.host.net.peer_db().capture_quickslots(nick.c_str(), slots);
    Msg("[xrRazom] PLAYER_QUICKSLOTS from %s: [%s] [%s] [%s] [%s]",
        nick.c_str(), slots[0].c_str(), slots[1].c_str(),
        slots[2].c_str(), slots[3].c_str());
}

// PEER_ANIM

// The same set send_rpc_all would pick.
static bool any_ready_peer(XrrNetManager* mgr)
{
    XrrPlayerManager* players = mgr->get_player_manager();
    for (const auto& p : players->peers())
        if (players->is_ready(p.netid)) return true;
    return false;
}

static void send_peer_anim(XrrNetManager* mgr, pcstr motion, u8 flags, float duration,
                           pcstr sound, pcstr item_section)
{
    XrrWriter w;
    w.w_u64(mgr->get_my_snetid());
    w.w_str(motion);
    w.w_u8(flags);
    w.w_f32(duration);
    w.w_str(sound ? sound : "");
    w.w_str(item_section ? item_section : "");

    // No ack on this channel: this line is the only send record.
    const char* drop = mgr->is_host()
        ? (any_ready_peer(mgr)             ? "" : " [DROPPED: no ready peer]")
        : (mgr->is_connected_to_host()     ? "" : " [DROPPED: not connected]");
    Msg("%s[xrRazom][peer-anim] send '%s' flags=0x%02X dur=%.2f item='%s' snd='%s'%s",
        drop[0] ? "!" : "", motion ? motion : "", (u32)flags, duration,
        item_section ? item_section : "", sound ? sound : "", drop);

    mgr->send_up_or_fanout(XrrMsgType::PEER_ANIM, w.buf);
}

void xrr_player_send_anim(XrrNetManager* mgr, pcstr motion, float duration, pcstr sound)
{
    send_peer_anim(mgr, motion, 0x01u | 0x02u, duration, sound, "");
}

void xrr_player_send_anim_item(XrrNetManager* mgr, pcstr motion, float duration, pcstr sound, pcstr item)
{
    send_peer_anim(mgr, motion, 0x01u | 0x02u, duration, sound, item);
}

// 0x10: a full-body clip played as a torso-only overlay, so the legs keep moving.
void xrr_player_send_anim_torso_item(XrrNetManager* mgr, pcstr motion, float duration, pcstr sound, pcstr item)
{
    send_peer_anim(mgr, motion, 0x01u | 0x02u | 0x10u, duration, sound, item);
}

void xrr_player_send_anim_loop_item(XrrNetManager* mgr, pcstr motion, float duration, pcstr sound, pcstr item)
{
    send_peer_anim(mgr, motion, 0x01u | 0x02u | 0x04u, duration, sound, item);
}

// 0x08: abort the held gesture and drop its prop, for gestures that end on an event.
void xrr_player_send_anim_cancel(XrrNetManager* mgr)
{
    send_peer_anim(mgr, "", 0x08u, 0.f, "", "");
}

void xrr_player_send_phased(XrrNetManager* mgr, pcstr base, XrrGestureEdge edge)
{
    send_peer_anim(mgr, base, xrr_phased_flags(edge), 0.f, "", "");
}

// false = no live avatar for the sender.
static bool apply_peer_anim(XrrNetManager& net, XrrReader& rd)
{
    u64        sender_netid = rd.r_u64();
    XrrStrView motion      = rd.r_str();
    u8         flags        = rd.r_u8();
    float      duration     = rd.r_f32();
    XrrStrView sound        = rd.r_str();
    XrrStrView item_sv     = rd.r_str();

    if (!g_pGameLevel) return false;

    CXrrPeerAvatar* avatar = smart_cast<CXrrPeerAvatar*>(
        resolve_dummy_object(net, sender_netid, "PEER_ANIM"));
    if (!avatar || !avatar->g_Alive())
    {
        Msg("![xrRazom][peer-anim] recv '%.*s' from %llu dropped - avatar %s",
            (int)motion.len, motion.ptr, sender_netid, avatar ? "dead" : "missing");
        return false;
    }

    char motion_buf[128];
    xrr_copy_strview(motion_buf, motion);

    char item_buf[128];
    xrr_copy_strview(item_buf, item_sv);

    avatar->play_use_anim(motion_buf, flags, duration, item_buf);

    if (sound.len > 0)
    {
        const xr_string sound_name(sound.ptr, sound.len);
        xrr_world_play_sound_at(sound_name.c_str(), avatar->Position(), avatar->ID());
    }
    return true;
}

static void handle_peer_anim(XrrUp& c)
{
    if (apply_peer_anim(c.host.net, c.rd))
        relay_reliable_to_others(c.host, c.conn, c.raw);
}

static void handle_peer_anim(XrrDown& c)
{
    apply_peer_anim(c.peer.net, c.rd);
}

// PEER_PUSH: applied only to an AFK actor; the next PLAYER_STATE carries the displacement.
static void apply_peer_push(float dx, float dz)
{
    if (!xrr_player_sync_is_afk()) return;

    CActor* actor = smart_cast<CActor*>(Level().CurrentViewEntity());
    if (!actor || !actor->g_Alive()) return;
    if (actor->Holder()) return;                                // in vehicle
    if (actor->MovingState() & (mcClimb | mcJump | mcFall)) return;

    // Nominally a unit horizontal vector.
    const float mag = std::sqrtf(dx * dx + dz * dz);
    if (mag < 0.01f || mag > 2.0f) return;

    // PHSimpleCharacter::ApplyAcceleration normalises AddControlVel to one frame
    // of walking force, so the direction is re-fed every tick for this long.
    constexpr u32 PUSH_RESIDUAL_MS = 250;

    auto& st = xrr_player_sync_state();
    const float inv = 1.0f / mag;
    st.push_residual_dir.set(dx * inv, 0.f, dz * inv);
    st.push_residual_ms = PUSH_RESIDUAL_MS;
}

static void handle_peer_push(XrrUp& c)
{
    const u64   target_netid = c.rd.r_u64();
    const float dx           = c.rd.r_f32();
    const float dz           = c.rd.r_f32();

    if (!g_pGameLevel) return;

    if (target_netid != c.host.net.get_my_snetid())
    {
        XrrWriter w;
        w.w_u64(target_netid);
        w.w_f32(dx);
        w.w_f32(dz);
        c.host.net.send_rpc_to(target_netid, XrrMsgType::PEER_PUSH, w.buf);
        return;
    }
    apply_peer_push(dx, dz);
}

static void handle_peer_push(XrrDown& c)
{
    const u64   target_netid = c.rd.r_u64();
    const float dx           = c.rd.r_f32();
    const float dz           = c.rd.r_f32();

    if (!g_pGameLevel) return;

    if (target_netid != c.peer.net.get_my_snetid()) return;
    apply_peer_push(dx, dz);
}

// MONEY_TRANSFER. nick is borrowed from the local nickname or the message
// buffer, both of which outlive the write.
struct XrrMoneyWire
{
    u8         kind         { XRR_MONEY_SEND };
    u64        sender_netid { 0 };   // 0 = host
    u64        target_netid { 0 };
    XrrStrView nick         { "", 0 };  // sender's display name; empty on a refund
    u32        amount       { 0 };

    void write(XrrWriter& w) const
    {
        w.w_u8(kind);
        w.w_u64(sender_netid);
        w.w_u64(target_netid);
        w.w_str(nick);
        w.w_u32(amount);
    }

    bool read(XrrReader& rd)
    {
        kind         = rd.r_u8();
        sender_netid = rd.r_u64();
        target_netid = rd.r_u64();
        nick         = rd.r_str();
        amount       = rd.r_u32();
        return rd.good();
    }
};

// The host's own sends have no refund leg, so the target is checked before deducting.
static u32 host_send_money(XrrHost& host, CActor* actor, u32 have, u64 target_netid, u32 amount)
{
    if (target_netid == 0 || target_netid == host.net.get_my_snetid())
    {
        Msg("![xrRazom][money] host send-to-self ignored");
        return 0;
    }
    const XrrPlayerManager::PeerInfo* target = nullptr;
    for (const auto& p : host.net.get_player_manager()->peers())
        if (p.netid == target_netid) { target = &p; break; }
    if (!target)
    {
        Msg("![xrRazom][money] send: peer %llu not connected — nothing sent", target_netid);
        return 0;
    }

    actor->set_money(have - amount, true);

    XrrMoneyWire m;                 // sender_netid stays 0: the host is sending
    m.target_netid = target_netid;
    m.nick         = xrr_str_view(host.net.get_nickname());
    m.amount       = amount;

    XrrWriter w;
    m.write(w);
    host.net.send_rpc_to_conn(target->conn, XrrMsgType::MONEY_TRANSFER, w.buf);
    Msg("[xrRazom][money] sent %u to peer %llu (host sender)", amount, target_netid);
    return amount;
}

static u32 peer_send_money(XrrPeer& peer, CActor* actor, u32 have, u64 target_netid, u32 amount)
{
    actor->set_money(have - amount, true);

    XrrMoneyWire m;
    m.sender_netid = peer.net.get_my_snetid();
    m.target_netid = target_netid;
    m.nick         = xrr_str_view(peer.net.get_nickname());
    m.amount       = amount;

    XrrWriter w;
    m.write(w);
    peer.net.send_to_host_reliable(XrrMsgType::MONEY_TRANSFER, w.buf);
    Msg("[xrRazom][money] sent %u to %llu (via host)", amount, target_netid);
    return amount;
}

u32 xrr_player_send_money_transfer(u64 target_netid, u32 amount)
{
    XrrHost* host = xrr_host();
    XrrPeer* peer = host ? nullptr : xrr_peer();
    if ((!host && !peer) || !g_pGameLevel) return 0;
    if (amount == 0) return 0;

    CActor* actor = smart_cast<CActor*>(Level().CurrentEntity());
    if (!actor) return 0;

    const u32 have = actor->get_money();
    if (have == 0) return 0;
    if (amount > have) amount = have;   // overdraft sends everything

    return host ? host_send_money(*host, actor, have, target_netid, amount)
                : peer_send_money(*peer, actor, have, target_netid, amount);
}

static void credit_local_actor_money(u32 amount)
{
    CActor* actor = g_pGameLevel ? smart_cast<CActor*>(Level().CurrentEntity()) : nullptr;
    if (!actor)
    {
        Msg("![xrRazom][money] credit: no local actor — %u lost", amount);
        return;
    }
    const u32 room = u32(-1) - actor->get_money();
    actor->set_money(actor->get_money() + (amount < room ? amount : room), true);
}

static void receive_money(lua_State* L, const XrrMoneyWire& m)
{
    credit_local_actor_money(m.amount);
    if (L)
    {
        lua_pushlstring(L, m.nick.ptr, m.nick.len);
        lua_pushnumber(L, m.amount);
        xrr_lua_call_safe(L, "OnMoneyReceived", 2);
    }
    Msg("[xrRazom][money] received %u from %llu", m.amount, m.sender_netid);
}

static void host_money_send(XrrUp& c, const XrrMoneyWire& m)
{
    XrrNetManager& net = c.host.net;
    if (m.target_netid == 0 || m.target_netid == net.get_my_snetid())
    {
        receive_money(c.L, m);
        return;
    }

    for (const auto& p : net.get_player_manager()->peers())
    {
        if (p.netid != m.target_netid) continue;
        XrrWriter w;
        m.write(w);
        net.send_rpc_to_conn(p.conn, XrrMsgType::MONEY_TRANSFER, w.buf);
        Msg("[xrRazom][money] relayed %u: %llu -> %llu",
            m.amount, m.sender_netid, m.target_netid);
        return;
    }

    // Target left between the sender's confirm and this receipt.
    XrrMoneyWire back;
    back.kind         = XRR_MONEY_REFUND;
    back.target_netid = m.target_netid;
    back.amount       = m.amount;

    XrrWriter w;
    back.write(w);
    net.send_rpc_to_conn(c.conn, XrrMsgType::MONEY_TRANSFER, w.buf);
    Msg("![xrRazom][money] target %llu not connected — refunded %u to %llu",
        m.target_netid, m.amount, m.sender_netid);
}

static void handle_money_transfer(XrrUp& c)
{
    XrrMoneyWire m;
    if (!m.read(c.rd) || m.amount == 0) return;

    // A refund only travels host -> peer.
    if (m.kind == XRR_MONEY_REFUND)
    {
        Msg("![xrRazom][RPC] %s sub %u has no case on the %s — dropped", "MONEY_XFER", u32(m.kind), "host");
        return;
    }
    host_money_send(c, m);
}

static void handle_money_transfer(XrrDown& c)
{
    XrrMoneyWire m;
    if (!m.read(c.rd) || m.amount == 0) return;

    lua_State* L = c.L;
    if (m.kind != XRR_MONEY_REFUND)
    {
        receive_money(L, m);
        return;
    }
    credit_local_actor_money(m.amount);
    if (L)
    {
        lua_pushnumber(L, m.amount);
        xrr_lua_call_safe(L, "OnMoneyRefunded", 1);
    }
    Msg("[xrRazom][money] refunded %u (target %llu unreachable)", m.amount, m.target_netid);
}

struct ActorShotsWire
{
    u64     sender_netid;
    u8      shells;
    Fvector fire_pos;
    Fvector fire_dir;

    bool read(XrrReader& rd)
    {
        sender_netid = rd.r_u64();
        shells       = rd.r_u8();
        fire_pos     = rd.r_vec3();
        fire_dir     = rd.r_vec3();
        return rd.good();
    }
};

static void apply_actor_shots(XrrNetManager* mgr, const ActorShotsWire& s)
{
    const u64     sender_netid = s.sender_netid;
    const u8      shells       = s.shells;
    const Fvector& fire_pos    = s.fire_pos;
    const Fvector& fire_dir    = s.fire_dir;

    CObject* dummy_obj = resolve_dummy_object(*mgr, sender_netid, "ACTOR_SHOTS");
    CEntityAlive* ea = smart_cast<CEntityAlive*>(dummy_obj);
    if (!ea || !ea->g_Alive()) return;
    CInventoryOwner* io = smart_cast<CInventoryOwner*>(dummy_obj);
    if (!io) return;

    if (CXrrPeerAvatar* avatar = smart_cast<CXrrPeerAvatar*>(dummy_obj))
        avatar->set_shot_ray(fire_pos, fire_dir);

    fire_mirror_shells(mgr, io, shells);
}

// Relayed before the apply, so the apply's own hit and death sends reach peers after the shots.
static void handle_actor_shots(XrrUp& c)
{
    ActorShotsWire s;
    if (!s.read(c.rd)) return;
    if (!g_pGameLevel) return;

    relay_reliable_to_others(c.host, c.conn, c.raw);
    apply_actor_shots(&c.host.net, s);
}

static void handle_actor_shots(XrrDown& c)
{
    ActorShotsWire s;
    if (!s.read(c.rd)) return;
    if (!g_pGameLevel) return;

    apply_actor_shots(&c.peer.net, s);
}

// WPN_STATE_EDGE. Shares PLAYER_EQUIPPED's reliable ordered lane, so an equip
// and its state edge cannot reorder.
void xrr_send_local_weapon_state_edge(u8 S, u8 sub_state, u8 ammo_type,
                                      u8 ammo_elapsed, u8 set_next)
{
    XrrHost* host = xrr_host();
    XrrPeer* peer = host ? nullptr : xrr_peer();
    if (!host && !peer) return;
    XrrNetManager& net = host ? host->net : peer->net;

    XrrWriter w;
    w.w_u64(net.get_my_snetid());
    w.w_u8(S);
    w.w_u8(sub_state);
    w.w_u8(ammo_type);
    w.w_u8(ammo_elapsed);
    w.w_u8(set_next);
    net.send_up_or_fanout(XrrMsgType::WPN_STATE_EDGE, w.buf);
}

void xrr_on_weapon_state_switch(CWeapon* weapon, u32 next_state)
{
    const u32 cur = weapon->GetState();   // state being left
    bool relay_edge;
    switch (next_state)
    {
    case CWeapon::eReload:
    case CWeapon::eBore:    relay_edge = true;                         break;
    case CWeapon::eIdle:    relay_edge = (cur == CWeapon::eReload);    break;
    case CWeapon::eFire:
    case CWeapon::eFire2:   relay_edge = smart_cast<CWeaponKnife*>(weapon) != nullptr; break;
    default:                relay_edge = false;                        break;
    }
    if (relay_edge && weapon->ParentIsLocalActor() &&
        smart_cast<CActor*>(weapon->H_Parent())->inventory().ActiveItem() == weapon)
    {
        xrr_send_local_weapon_state_edge(u8(next_state), u8(weapon->m_sub_state), weapon->m_ammoType,
                                         u8(weapon->GetAmmoElapsed() & 0xff),
                                         weapon->m_set_next_ammoType_on_reload);
    }
}
struct WeaponEdgeWire
{
    u64 sender_netid;
    u8  S;
    u8  sub_state;
    u8  ammo_type;   // for eSwitch: the post-flip GL mode

    bool read(XrrReader& rd)
    {
        sender_netid = rd.r_u64();
        S            = rd.r_u8();
        sub_state    = rd.r_u8();
        ammo_type    = rd.r_u8();
        rd.r_u8();   // ammo_elapsed
        rd.r_u8();   // set_next
        return rd.good();
    }
};

static void apply_weapon_state_edge(XrrNetManager& net, const WeaponEdgeWire& e)
{
    CXrrPeerAvatar* avatar = smart_cast<CXrrPeerAvatar*>(
        resolve_dummy_object(net, e.sender_netid, "WPN_STATE_EDGE"));
    if (!avatar || !avatar->g_Alive()) return;

    avatar->apply_weapon_edge(e.S, e.sub_state, e.ammo_type);
}

static void handle_weapon_state_edge(XrrUp& c)
{
    WeaponEdgeWire e;
    if (!e.read(c.rd)) return;
    if (!g_pGameLevel) return;

    relay_reliable_to_others(c.host, c.conn, c.raw);
    apply_weapon_state_edge(c.host.net, e);
}

static void handle_weapon_state_edge(XrrDown& c)
{
    WeaponEdgeWire e;
    if (!e.read(c.rd)) return;
    if (!g_pGameLevel) return;

    apply_weapon_state_edge(c.peer.net, e);
}

static void handle_player_tag(XrrUp& c)
{
    if (!xrr_tag_apply_wire(c.rd)) return;
    relay_reliable_to_others(c.host, c.conn, c.raw);
}

static void handle_player_tag(XrrDown& c)
{
    xrr_tag_apply_wire(c.rd);
}

static void handle_player_chat(XrrUp& c)
{
    if (!xrr_chat_apply_wire(c.rd)) return;
    relay_reliable_to_others(c.host, c.conn, c.raw);
}

static void handle_player_chat(XrrDown& c)
{
    xrr_chat_apply_wire(c.rd);
}

bool xrr_dispatch_player_sync_up(XrrMsgType type, XrrUp& c)
{
    switch (type)
    {
    case XrrMsgType::PLAYER_STATE:          handle_player_state(c);         return true;
    case XrrMsgType::PLAYER_EQUIPPED:       handle_player_equipped(c);      return true;
    case XrrMsgType::PLAYER_GRENADE_THROW:  handle_player_grenade_throw(c); return true;
    case XrrMsgType::PLAYER_DIED:           handle_player_died(c);          return true;
    case XrrMsgType::PLAYER_INVENTORY:      handle_player_inventory(c);     return true;
    case XrrMsgType::PLAYER_QUICKSLOTS:     handle_player_quickslots(c);    return true;
    case XrrMsgType::PEER_ANIM:             handle_peer_anim(c);            return true;
    case XrrMsgType::PEER_PUSH:             handle_peer_push(c);            return true;
    case XrrMsgType::MONEY_TRANSFER:        handle_money_transfer(c);       return true;
    case XrrMsgType::ACTOR_SHOTS:           handle_actor_shots(c);          return true;
    case XrrMsgType::WPN_STATE_EDGE:        handle_weapon_state_edge(c);    return true;
    case XrrMsgType::PLAYER_TAG:            handle_player_tag(c);           return true;
    case XrrMsgType::PLAYER_CHAT:           handle_player_chat(c);          return true;
    default:                                return false;
    }
}

bool xrr_dispatch_player_sync_down(XrrMsgType type, XrrDown& c)
{
    switch (type)
    {
    case XrrMsgType::PLAYER_STATE:          handle_player_state(c);         return true;
    case XrrMsgType::PLAYER_EQUIPPED:       handle_player_equipped(c);      return true;
    case XrrMsgType::PLAYER_GRENADE_THROW:  handle_player_grenade_throw(c); return true;
    case XrrMsgType::PLAYER_DIED:           handle_player_died(c);          return true;
    case XrrMsgType::REQUEST_INVENTORY:     handle_request_inventory(c);    return true;
    case XrrMsgType::PEER_ANIM:             handle_peer_anim(c);            return true;
    case XrrMsgType::PEER_PUSH:             handle_peer_push(c);            return true;
    case XrrMsgType::MONEY_TRANSFER:        handle_money_transfer(c);       return true;
    case XrrMsgType::ACTOR_SHOTS:           handle_actor_shots(c);          return true;
    case XrrMsgType::WPN_STATE_EDGE:        handle_weapon_state_edge(c);    return true;
    case XrrMsgType::PLAYER_TAG:            handle_player_tag(c);           return true;
    case XrrMsgType::PLAYER_CHAT:           handle_player_chat(c);          return true;
    default:                                return false;
    }
}
