#include "stdafx.h"
#include "pch_script.h"
#include "xrr_telekinesis_sync.h"
#include "xrr_physics_sync.h"
#include "xrr_mirror_map.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lifetime.h"
#include "Level.h"
#include "../../xrEngine/xr_object_list.h"
#include "PhysicsShellHolder.h"
#include "GameObject.h"
#include "../../xrphysics/PhysicsShell.h"
#include "../../xrServerEntities/PHSynchronize.h"
#include "ai/monsters/telekinesis.h"
#include "ai/monsters/basemonster/base_monster.h"
#include "ai/monsters/burer/burer.h"
#include "ai/monsters/poltergeist/poltergeist.h"
#include "ParticlesPlayer.h"
#include "../../xrphysics/icolisiondamageinfo.h"

struct HostTeleLevelState
{
    xr_hash_map<u16, TeleGrabEntry> grabs;
};
static XrrPerLevel<HostTeleLevelState> s_host_level;

// Emptied by xrr_tele_cleanup_peer_effects, not declared: a default value leaves the effects running.
static xr_hash_map<u16, TelePeerEntry>  s_peer_grabs;

static CPhysicsShellHolder* resolve_psh(u16 id)
{
    CObject* obj = xrr_net_find(id);
    if (!obj) return nullptr;
    CGameObject* go = smart_cast<CGameObject*>(obj);
    if (!go) return nullptr;
    CPhysicsShellHolder* psh = go->cast_physics_shell_holder();
    if (!psh || !psh->PPhysicsShell()) return nullptr;
    return psh;
}

// Wire helpers

// height is unread by the peer: the motion arrives via PHYS_STATE_BULK.
struct XrrTeleGrabWire
{
    u16   object      { 0 };   // grabbed prop; host-canonical id
    u16   monster     { 0 };   // effect source; a mirror on the peer
    u8    monster_type{ 0 };
    float height      { 0.f };

    void write(XrrWriter& writer) const
    {
        writer.w_u16(object);
        writer.w_u16(monster);
        writer.w_u8(monster_type);
        writer.w_f32(height);
    }

    bool read(XrrReader& rd)
    {
        object       = rd.r_u16();
        monster      = rd.r_u16();
        monster_type = rd.r_u8();
        height       = rd.r_f32();
        return rd.good();
    }

    static XrrTeleGrabWire of(u16 object_id, const TeleGrabEntry& entry)
    {
        XrrTeleGrabWire grab;
        grab.object       = object_id;
        grab.monster      = entry.monster_id;
        grab.monster_type = entry.monster_type;
        grab.height       = entry.target_height;
        return grab;
    }
};

static void send_tele_grab_msg(XrrHost& host, const XrrTeleGrabWire& grab)
{
    XrrWriter writer;
    grab.write(writer);
    host.net.send_rpc_all(XrrMsgType::TELE_GRAB, writer.buf);
}

static void send_tele_grab_to(HSteamNetConnection conn, const XrrTeleGrabWire& grab)
{
    XrrWriter writer;
    grab.write(writer);
    XrrRpcDispatcher::send_reliable(conn, XrrMsgType::TELE_GRAB, writer.buf);
}

// fire_mode: 0 = passive drop, 1 = throw; a throw arms the peer's collision-hit override.
// Takes the manager, not XrrHost&: the host tick that also sends it hands over only a manager.
static void send_tele_release_msg(XrrNetManager& net, u16 object_id, u8 fire_mode)
{
    XrrWriter writer;
    writer.w_u16(object_id);
    writer.w_u8(fire_mode);
    net.send_rpc_all(XrrMsgType::TELE_RELEASE, writer.buf);
}

// Host API

void xrr_tele_on_activate(u16 monster_id, u16 object_id, u8 monster_type, float height)
{
    XrrHost* host = xrr_host();
    if (!host || !host->net.has_active_peers()) return;

    TeleGrabEntry& held = s_host_level->grabs[object_id];
    held.monster_id    = monster_id;
    held.monster_type  = monster_type;
    held.target_height = height;

    send_tele_grab_msg(*host, XrrTeleGrabWire::of(object_id, held));
    host->net.phys_broadcast().mark_interesting(object_id);
}

void xrr_tele_on_fire_t(u16 monster_id, u16 object_id,
                         float tx, float ty, float tz, float fire_time)
{
    (void)tx; (void)ty; (void)tz; (void)fire_time;

    XrrHost* host = xrr_host();
    if (!host || !host->net.has_active_peers()) return;

    s_host_level->grabs.erase(object_id);
    send_tele_release_msg(host->net, object_id, 1);
}

void xrr_tele_on_deactivate(u16 monster_id)
{
    XrrHost* host = xrr_host();
    if (!host || !host->net.has_active_peers()) return;

    xr_hash_map<u16, TeleGrabEntry>& grabs = s_host_level->grabs;
    xr_vector<u16> to_release;
    for (const auto& kv : grabs)
    {
        if (kv.second.monster_id == monster_id)
            to_release.push_back(kv.first);
    }
    for (u16 oid : to_release)
    {
        send_tele_release_msg(host->net, oid, 0);
        grabs.erase(oid);
    }
}

// Host tick safety net

void xrr_tele_host_tick(XrrNetManager* mgr)
{
    xr_hash_map<u16, TeleGrabEntry>& grabs = s_host_level->grabs;
    if (grabs.empty()) return;

    xr_vector<u16> stale;
    for (const auto& kv : grabs)
    {
        u16 oid = kv.first;
        u16 mid = kv.second.monster_id;

        CObject* obj = Level().Objects.net_Find(oid);
        if (!obj || obj->getDestroy())
        {
            stale.push_back(oid);
            continue;
        }

        CPhysicsShellHolder* psh = resolve_psh(oid);
        if (!psh)
        {
            stale.push_back(oid);
            continue;
        }

        CObject* mon = Level().Objects.net_Find(mid);
        if (!mon || mon->getDestroy())
        {
            stale.push_back(oid);
            continue;
        }

        CTelekinesis* tk = smart_cast<CTelekinesis*>(mon);
        if (!tk || !tk->is_active_object(psh))
            stale.push_back(oid);
    }

    for (u16 oid : stale)
    {
        send_tele_release_msg(*mgr, oid, 0);
        grabs.erase(oid);
    }
}

bool xrr_tele_is_grabbed(u16 object_id)
{
    return s_host_level->grabs.count(object_id) > 0;
}

void xrr_tele_mark_grabbed_interesting(XrrNetManager* mgr)
{
    for (const auto& kv : s_host_level->grabs)
        mgr->phys_broadcast().mark_interesting(kv.first);
}

// Peer handlers

// A mirror's schedule is cut, so the monster never attaches its own collision-hit
// callback on the peer; these stand in for it on a throw.

// Without the fraction override a slow poltergeist arc deals near-zero damage.
struct PeerPoltergeistCollisionCallback : public ICollisionHitCallback
{
    CObject* m_initiator;
    float    m_damage_fraction;
    bool     m_done = false;

    PeerPoltergeistCollisionCallback(CObject* initiator, float damage_fraction)
        : m_initiator(initiator), m_damage_fraction(damage_fraction)
    {}

    void call(CObject*& obj, float min_cs, float max_cs, float& cs, float& hl,
              ICollisionDamageInfo* di) override
    {
        (void)max_cs;
        if (m_done) return;
        m_done = true;

        obj = nullptr;
        if (cs > min_cs * 0.5f)
        {
            hl  = m_damage_fraction;
            obj = m_initiator;
        }
        di->SetInitiated();
    }
};

// Attribution only: the generic fallback already deals a burer throw's damage.
struct PeerBurerCollisionCallback : public ICollisionHitCallback
{
    CObject* m_initiator;
    bool     m_done = false;

    PeerBurerCollisionCallback(CObject* initiator) : m_initiator(initiator) {}

    void call(CObject*& obj, float min_cs, float /*max_cs*/, float& cs, float& /*hl*/,
              ICollisionDamageInfo* di) override
    {
        if (m_done) return;
        m_done = true;

        obj = nullptr;
        if (cs > min_cs * 0.5f)
            obj = m_initiator;

        di->SetInitiated();
    }
};

static void peer_stop_effects(u16 id, const TelePeerEntry& entry)
{
    if (!entry.effects_active) return;

    CPhysicsShellHolder* psh = resolve_psh(id);
    if (!psh) return;

    if (entry.monster_type == 0)
    {
        CParticlesPlayer* PP = smart_cast<CParticlesPlayer*>(psh);
        if (PP)
        {
            CObject* mon = Level().Objects.net_Find(entry.monster_mirror_id);
            CBurer* burer = mon ? smart_cast<CBurer*>(mon) : nullptr;
            if (burer && burer->particle_tele_object)
                PP->StopParticles(burer->particle_tele_object, BI_NONE, true);
        }
    }
}

void xrr_handle_tele_grab(XrrReader& rd)
{
    XrrTeleGrabWire grab;
    if (!grab.read(rd)) return;

    // No body-state writes, here or on release: waking the body lets peer ODE fight
    // the PHYS_STATE_BULK playback.
    CPhysicsShellHolder* psh = resolve_psh(grab.object);
    if (!psh) return;

    const u16 monster_mirror = xrr_host_creature_at(grab.monster) ? grab.monster : u16(-1);

    TelePeerEntry entry = {};
    entry.monster_mirror_id = monster_mirror;
    entry.monster_type      = grab.monster_type;
    entry.effects_active    = false;

    if (grab.monster_type == 0 && monster_mirror != u16(-1))
    {
        CObject* mon = Level().Objects.net_Find(monster_mirror);
        CBurer* burer = mon ? smart_cast<CBurer*>(mon) : nullptr;
        if (burer && burer->particle_tele_object)
        {
            CParticlesPlayer* PP = smart_cast<CParticlesPlayer*>(psh);
            if (PP)
            {
                PP->StartParticles(burer->particle_tele_object,
                                   Fvector().set(0.f, 0.1f, 0.f), psh->ID());
                entry.effects_active = true;
            }
        }
    }

    s_peer_grabs[grab.object] = entry;
}

void xrr_handle_tele_release(XrrReader& rd)
{
    u16 object_id = rd.r_u16();
    u8  fire_mode = rd.r_u8();

    if (!rd.good()) return;

    auto it = s_peer_grabs.find(object_id);
    if (it != s_peer_grabs.end())
    {
        if (fire_mode == 1)
        {
            CObject* mon = Level().Objects.net_Find(it->second.monster_mirror_id);
            CPhysicsShellHolder* psh = resolve_psh(object_id);

            if (it->second.monster_type == 1)   // poltergeist
            {
                CPoltergeist* polter = mon ? smart_cast<CPoltergeist*>(mon) : nullptr;
                CPolterTele* tele = polter ? smart_cast<CPolterTele*>(polter->ability()) : nullptr;
                if (tele && psh)
                {
                    psh->set_collision_hit_callback(
                        xr_new<PeerPoltergeistCollisionCallback>(polter, tele->collision_damage_fraction()));
                }
            }
            else if (it->second.monster_type == 0)   // burer
            {
                if (mon && psh)
                    psh->set_collision_hit_callback(xr_new<PeerBurerCollisionCallback>(mon));
            }
        }

        peer_stop_effects(object_id, it->second);
        s_peer_grabs.erase(it);
    }
}

// Lifecycle

void xrr_tele_cleanup_peer_effects()
{
    for (const auto& kv : s_peer_grabs)
        peer_stop_effects(kv.first, kv.second);
    s_peer_grabs.clear();
}

// Join-time bulk

void xrr_send_join_tele_objects(HSteamNetConnection conn, u64 netid)
{
    for (const auto& kv : s_host_level->grabs)
        send_tele_grab_to(conn, XrrTeleGrabWire::of(kv.first, kv.second));
}
