#pragma once
#include <steam/steamnetworkingtypes.h>

struct XrrReader;

void xrr_send_join_world_items(HSteamNetConnection conn, u64 netid);
void xrr_send_join_player_items(HSteamNetConnection conn, u64 joiner_netid);
void xrr_send_join_explosives_auth(HSteamNetConnection conn, u64 netid);
void xrr_handle_join_world_items(XrrReader& rd);
void xrr_handle_join_explosives_auth(XrrReader& rd);
