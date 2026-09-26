#pragma once
#include <steam/steamnetworkingtypes.h>

struct XrrReader;
class  XrrNetManager;

// Host-side tracking

struct TeleGrabEntry
{
    u16   monster_id;
    u8    monster_type;   // 0 = burer, 1 = poltergeist
    float target_height;
};

// Peer-side tracking

struct TelePeerEntry
{
    u16  monster_mirror_id;
    u8   monster_type;
    bool effects_active;
};

// Host API

void xrr_tele_on_activate  (u16 monster_id, u16 object_id, u8 monster_type, float height);
void xrr_tele_on_fire_t    (u16 monster_id, u16 object_id,
                             float tx, float ty, float tz, float fire_time);
void xrr_tele_on_deactivate(u16 monster_id);

void xrr_tele_host_tick(XrrNetManager* mgr);
bool xrr_tele_is_grabbed(u16 object_id);
void xrr_tele_mark_grabbed_interesting(XrrNetManager* mgr);

// Peer handlers

void xrr_handle_tele_grab   (XrrReader& rd);
void xrr_handle_tele_release(XrrReader& rd);

// Lifecycle

void xrr_tele_reset();
void xrr_tele_cleanup_peer_effects();

// Join-time bulk

void xrr_send_join_tele_objects(HSteamNetConnection conn, u64 netid);
