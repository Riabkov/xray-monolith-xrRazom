#pragma once
#include <steam/steamnetworkingtypes.h>

struct XrrDown;
class  XrrNetManager;
struct XrrHost;

// Level ambient music, host-picked: the host broadcasts each track it starts, and
// a peer's CLevelSoundManager plays that track instead of rolling its own. A peer
// joining or re-entering mid-track gets the current one with its elapsed time.

void xrr_level_music_host_tick(XrrHost& host);
void xrr_level_music_send_current(XrrNetManager* mgr, HSteamNetConnection conn);

void xrr_handle_level_music(XrrDown& down);
