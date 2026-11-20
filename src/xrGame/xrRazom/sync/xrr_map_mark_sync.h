#pragma once
#include <steam/steamnetworkingtypes.h>

class XrrNetManager;
struct XrrUp;
struct XrrDown;
struct XrrHost;
struct XrrPeer;

// MAP_MARK: the host owns the map-mark board (CMapMarkManager). A peer's edits are
// requests; the host applies them, stamping the owner from the connection, and sends
// the result to every peer. A joiner gets the whole board once it is ready.
// FOCUS: owner u64, kind u8, id str — what each player follows; the host stamps the
// owner of a peer's FOCUS and relays it, and every machine marks the others' targets.
enum class XrrMapMarkOp : u8 { UPSERT = 0, REMOVE = 1, SNAPSHOT = 2, FOCUS = 3 };

// Host → one joiner, from sync_join_all.
void xrr_map_mark_send_snapshot(XrrNetManager* mgr, HSteamNetConnection conn);

void xrr_map_mark_receive(XrrUp& up);
void xrr_map_mark_receive(XrrDown& down);

// Every frame: sends this player's focus when it changes, keeps the others' markers on their targets.
void xrr_map_focus_host_update(XrrHost& host);
void xrr_map_focus_peer_update(XrrPeer& peer);
// Host → one joiner, from sync_join_all: every player's focus.
void xrr_map_focus_send_join(XrrNetManager* mgr, HSteamNetConnection conn);
void xrr_map_focus_on_peer_left(XrrNetManager* mgr, u64 netid);
// A player re-announces its focus after every world entry.
void xrr_map_focus_end_level();
void xrr_map_focus_end_session();
