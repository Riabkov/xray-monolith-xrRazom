#include "stdafx.h"
#include "xrr_mounted_gun_sync.h"
#include "xrr_vehicle_sync.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "Level.h"
#include "Actor.h"
#include "Car.h"
#include "CarWeapon.h"
#include <algorithm>

static constexpr u32 EMIT_PERIOD_MS  = 100;
static constexpr u32 FIRE_TIMEOUT_MS = 1000;
static constexpr u8  FLAG_FIRING     = 0x1;

static xr_vector<u16> s_guns;

// id → time of the last snapshot that had the replayed gun firing.
static xr_hash_map<u16, u32> s_firing;

// Host: guns a peer driver's stream has activated here.
static xr_vector<u16> s_replayed;

static u32       s_emit_accum = 0;
static XrrWriter s_writer;

static CCar* car_of(u16 id)
{
    return g_pGameLevel ? smart_cast<CCar*>(Level().Objects.net_Find(id)) : nullptr;
}

static void cease_fire(u16 id)
{
    if (CCar* car = car_of(id))
        car->Action(CCarWeapon::eWpnFire, 0);
}

static void erase_id(xr_vector<u16>& ids, u16 id)
{
    ids.erase(std::remove(ids.begin(), ids.end(), id), ids.end());
}

static void write_gun(XrrWriter& w, u16 id, bool firing, float heading, float pitch)
{
    w.w_u16(id);
    w.w_u8(firing ? FLAG_FIRING : 0);
    w.w_f32(heading);
    w.w_f32(pitch);
}

// Engine bridge

void xrr_on_car_weapon_spawn(u16 id)
{
    s_guns.push_back(id);
}

void xrr_on_car_weapon_destroy(u16 id)
{
    erase_id(s_guns, id);
    erase_id(s_replayed, id);
    s_firing.erase(id);
}

bool xrr_local_actor_mans(CHolderCustom* holder)
{
    if (!g_pGameLevel || !holder) return false;
    CActor* actor = smart_cast<CActor*>(Level().CurrentEntity());
    if (!actor || actor->Holder() != holder) return false;
    CCar* car = holder->cast_car();
    return !car || car->SeatOf(actor) == 0;
}

// Only actors sit in a car, so on the host any other holder is a remote player's avatar.
bool xrr_car_gun_authority(CHolderCustom* holder)
{
    XrrHost* host = xrr_host();
    if (!host && !xrr_peer()) return true;
    if (xrr_local_actor_mans(holder)) return true;
    return host && holder && !holder->Engaged();
}

u16 xrr_car_gun_shooter(CGameObject* car)
{
    CCar* c = smart_cast<CCar*>(car);
    return c ? c->Initiator() : car->ID();
}

// Network

void xrr_mounted_gun_host_tick(u32 dt_ms, XrrNetManager* mgr)
{
    XrrHost* host = xrr_host();
    if (!host || !host->net.has_active_peers()) return;

    s_emit_accum += dt_ms;
    if (s_emit_accum < EMIT_PERIOD_MS) return;
    s_emit_accum %= EMIT_PERIOD_MS;

    if (!g_pGameLevel || s_guns.empty()) return;

    XrrWriter w;
    w.w_u8(0);  // count placeholder
    u8 count = 0;

    for (u16 id : s_guns)
    {
        CCar* car = car_of(id);
        bool  firing;
        float heading, pitch;
        // A peer driver's gun is relayed from that driver's stream.
        if (!car || !xrr_car_gun_authority(car) || !car->xrr_weapon_state(firing, heading, pitch)) continue;

        write_gun(w, id, firing, heading, pitch);
        if (++count == 0xFF) break;
    }

    if (count == 0) return;
    w.buf[0] = count;
    host->net.send_rpc_all_unreliable(XrrMsgType::MOUNTED_GUN_STATE, w.buf);
}

void xrr_mounted_gun_peer_tick(u32 dt_ms, XrrNetManager* mgr)
{
    s_emit_accum += dt_ms;
    if (s_emit_accum < EMIT_PERIOD_MS) return;
    s_emit_accum %= EMIT_PERIOD_MS;

    CActor* actor = Actor();
    CHolderCustom* holder = actor ? actor->Holder() : nullptr;
    CCar* car = holder ? holder->cast_car() : nullptr;
    bool  firing;
    float heading, pitch;
    if (!car || car->SeatOf(actor) != 0 || !car->xrr_weapon_state(firing, heading, pitch)) return;

    s_writer.buf.clear();
    s_writer.w_u8(1);
    write_gun(s_writer, car->ID(), firing, heading, pitch);
    mgr->send_to_host_unreliable(XrrMsgType::MOUNTED_GUN_STATE, s_writer.buf);
}

void xrr_handle_mounted_gun_state(XrrReader& rd, HSteamNetConnection sender, const xr_vector<u8>& raw)
{
    const u8 count = rd.r_u8();
    XrrNetManager* mgr = XrrNetManager::get();
    if (!rd.good() || !mgr || !g_pGameLevel) return;

    // A snapshot that sat in the queue through a level load would start a burst
    // the shooter finished seconds ago.
    if (xrr_msg_queue_wait_ms() > FIRE_TIMEOUT_MS) return;

    XrrHost* const host = xrr_host();
    const u32      now  = Device.dwTimeGlobal;
    for (u8 i = 0; i < count; ++i)
    {
        const u16   id      = rd.r_u16();
        const bool  firing  = (rd.r_u8() & FLAG_FIRING) != 0;
        const float heading = rd.r_f32();
        const float pitch   = rd.r_f32();
        if (!rd.good()) return;

        CCar* car = car_of(id);
        // Host: only the player driving that car aims its gun; a lost seat race ends here.
        if (host && (!car || !xrr_vehicle_sender_drives(&host->net, sender, car))) return;
        // The replay tick hands a gun this machine now owns back to it.
        if (!car || xrr_car_gun_authority(car)) continue;

        car->Action(CCarWeapon::eWpnActivate, 1);
        car->SetParam(CCarWeapon::eWpnDesiredDir, Fvector2().set(heading, pitch));
        car->Action(CCarWeapon::eWpnFire, firing ? 1 : 0);

        if (firing) s_firing[id] = now;
        else        s_firing.erase(id);
        if (host && std::find(s_replayed.begin(), s_replayed.end(), id) == s_replayed.end())
            s_replayed.push_back(id);
    }

    if (host) host->net.relay_player_state_to_all_except(sender, raw);
}

// Both sides, every live frame. A replayed gun the stream went quiet on stops firing and
// stays active, so its barrel finishes turning to the last direction given.
void xrr_mounted_gun_replay_tick()
{
    // Host: the driver left or the host actor took the seat. Off, or the host's stream
    // would carry the driver's last word over whatever the driver's own copy now shows.
    for (size_t i = 0; i < s_replayed.size();)
    {
        const u16 id = s_replayed[i];
        CCar* car = car_of(id);
        if (car && !xrr_car_gun_authority(car)) { ++i; continue; }
        if (car) car->Action(CCarWeapon::eWpnActivate, 0);
        s_firing.erase(id);
        s_replayed.erase(s_replayed.begin() + i);
    }

    const u32 now = Device.dwTimeGlobal;
    for (auto it = s_firing.begin(); it != s_firing.end();)
    {
        CCar* car = car_of(it->first);
        // Peer: the local actor took the seat; one stop, then the trigger is the player's.
        if (car && now - it->second <= FIRE_TIMEOUT_MS && !xrr_car_gun_authority(car)) { ++it; continue; }
        if (car) car->Action(CCarWeapon::eWpnFire, 0);
        it = s_firing.erase(it);
    }
}

void xrr_mounted_gun_sync_reset()
{
    for (u16 id : s_replayed)
        if (CCar* car = car_of(id)) car->Action(CCarWeapon::eWpnActivate, 0);
    for (auto& kv : s_firing)
        cease_fire(kv.first);
    s_firing.clear();
    s_replayed.clear();
    s_emit_accum = 0;
}
