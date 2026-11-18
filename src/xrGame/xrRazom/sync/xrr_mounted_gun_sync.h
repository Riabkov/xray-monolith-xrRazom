#pragma once
#include <steam/steamnetworkingtypes.h>

struct XrrUp;
struct XrrDown;
class  XrrNetManager;
struct XrrHost;

// Car weapons as replays of the machine that fires them: a peer whose actor mans a gun
// streams it to the host, which relays it; the host streams every other active gun.
// Each copy's own CCarWeapon turns the barrel and fires visual-only bullets.

void xrr_mounted_gun_host_tick(XrrHost& host, u32 dt_ms);
// Peer: the gun of the car the local actor holds.
void xrr_mounted_gun_peer_tick(u32 dt_ms, XrrNetManager* mgr);
void xrr_mounted_gun_replay_tick();

void xrr_handle_mounted_gun_state(XrrUp& c);
void xrr_handle_mounted_gun_state(XrrDown& c);

void xrr_mounted_gun_sync_reset();
