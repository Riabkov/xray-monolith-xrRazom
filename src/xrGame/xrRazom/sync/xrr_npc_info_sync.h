#pragma once
#include <steam/steamnetworkingtypes.h>

struct XrrReader;
struct XrrDown;
class  CGameObject;

// Host → peer replication of NPC info portions under the npcx_ prefix: the
// companion flag and every companion order. Mirrors run no logic, so without it
// a peer's companion UIs and dialog preconditions see nothing.
namespace XrrNpcInfoSync
{
    // Join snapshot, sent behind LOAD_LEVEL with the actor snapshot.
    void send_snapshot(HSteamNetConnection conn, u64 netid);

    // Peer-side; one wire shape for the snapshot and the deltas.
    void handle(XrrDown& c);

    // Applies a set that arrived while the mirror was offline.
    void on_mirror_net_spawn(CGameObject* obj);

    // Online companion mirrors, for the peer's roster readers.
    u32 companion_count();
    u16 companion_id_at(u32 index);

    // NPCs the host flags as companions, online or not, for the companion cap, which
    // the host reads off non_task_companions. Task companions carry the flag but are not
    // in that table, so this can count more than the host, never fewer. A dead record
    // held here is left out.
    u32 companion_known_count();

    void forget(u16 id);
    void reset();
}
