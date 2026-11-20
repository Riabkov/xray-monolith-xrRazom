#pragma once
#include <steam/steamnetworkingtypes.h>

struct XrrReader;
struct lua_State;

// Host-authored MCM values (MCM_AUTHORITY), one `path → tagged value` map: the
// host's authored set, or on a peer the overlay answering axr_main.config:r_value.
// In C++ because the snapshot lands before the peer's game VM exists.
namespace XrrMcmSync
{
    // Host: upsert and mark pending for flush(). Safe with no session.
    void set_bool  (pcstr path, bool   value);
    void set_number(pcstr path, double value);
    void set_string(pcstr path, pcstr  value);

    // Host: this key is no longer authored — the peer reverts to its own value.
    void remove(pcstr path);

    // Without a live host session it sends nothing but still clears the pending set.
    void flush();

    // Host: sent even when empty — that is the peer's "nothing authored" signal.
    void send_snapshot(HSteamNetConnection conn, u64 netid);

    // Peer. L may be null, or the menu VM at snapshot time; only DELTA and
    // REMOVE fire Lua callbacks, once a world exists.
    void handle(lua_State* L, XrrReader& rd);

    // -1 when the key isn't authored.
    int    overlay_tag   (pcstr path);
    bool   overlay_bool  (pcstr path);
    double overlay_number(pcstr path);
    pcstr  overlay_string(pcstr path);

    // Peer session end. Never call it host-side: the host's map is its authored
    // data, and nothing re-collects it mid-world.
    void end_session();
}
