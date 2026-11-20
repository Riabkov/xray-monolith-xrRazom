#pragma once
#include <steam/steamnetworkingtypes.h>

struct XrrReader;
struct XrrUp;
struct XrrDown;
struct XrrHost;
struct XrrPeer;
class  XrrNetManager;

// Car occupancy and motion. Every machine attaches its own actor through vanilla at
// once; the host's seats (CCar::SeatOccupant) are the truth and its VEHICLE_SEAT edges
// seat each remote player's avatar everywhere else. A seated player told another one
// holds its seat, or refused it, ejects itself.
// The machine whose actor drives a car simulates it; the host simulates the ones nobody
// drives. Every other copy is frozen and replays that machine's VEHICLE_STATE stream.
// Health lives on the host, which sends a car's healths on every damage level reached.

class CCar;

void xrr_handle_vehicle_seat(XrrUp& up);
void xrr_handle_vehicle_seat(XrrDown& down);
void xrr_handle_vehicle_state(XrrUp& up);
void xrr_handle_vehicle_state(XrrDown& down);
void xrr_handle_vehicle_damage(XrrReader& rd);

// Every live frame: seats and unseats avatars to match the last edges,
// keeps each car's authority, plays the frozen copies back and streams the rest.
void xrr_vehicle_host_tick(XrrHost& host);
void xrr_vehicle_peer_tick(XrrPeer& peer);

// Each car's pose and damage, then who sits where.
void xrr_vehicle_send_join(HSteamNetConnection conn);

// Host: before the avatar is released.
void xrr_vehicle_on_peer_departed(XrrNetManager* mgr, u64 netid);

// Host: the car that player sits in, any seat; u16(-1) for none.
u16 xrr_vehicle_held_by(XrrNetManager* mgr, u64 netid);

// Every save: records and returns the local actor's passenger seat in a session, for a
// load of that save to resume (xrr_saved_vehicle_seat). seat 0 = none.
void xrr_vehicle_note_saved_seat(u16& car_id, u8& seat);
// Host save load: the seat its sidecar holds, seat 0 = none.
void xrr_vehicle_resume_saved_seat(u16 car_id, u8 seat);

// The sender's avatar is in the car's driver seat.
bool xrr_vehicle_sender_drives(XrrHost& host, u64 sender, CCar* car);

void xrr_vehicle_end_level();
