#include "stdafx.h"
#include "pch_script.h"
#include "xrr_npc_use.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "xrr_wounded.h"
#include "Level.h"
#include "../../xrEngine/xr_object_list.h"
#include "GameObject.h"
#include "entity_alive.h"

// Peer use of a live mirrored monster (the tushkano/rat kick). A mirror's binder
// never ticks, so the peer has no use callback; the host runs its own with the
// proxy as who_use, which keeps the kick's force to one source of truth.

bool xrr_relay_mirror_npc_use(CGameObject* target)
{
    XrrPeer* peer = xrr_peer();
    if (!peer) return false;
    if (!target) return false;

    const u16 tid = static_cast<u16>(target->ID());
    if (!xrr_is_npc_mirror(target)) return false;

    // A corpse's use belongs to MUTANT_LOOT.
    CEntityAlive* alive = smart_cast<CEntityAlive*>(target);
    if (!alive || !alive->g_Alive()) return false;

    // Monsters only: a mirror stalker's use callback IS registered (net_spawn,
    // not update), and running it host-side would open the HOST's talk/loot UI.
    if (!target->cast_base_monster()) return false;

    XrrWriter w;
    w.w_u64(peer->net.get_my_snetid());
    w.w_u16(tid);
    peer->net.send_to_host_reliable(XrrMsgType::PEER_NPC_USE, w.buf);

    Msg("[xrRazom][npc_use] relay use of monster %u to host", tid);
    return true;                                       // caller skips the local use()
}

// CGameObject::use, never the Lua-bound CScriptGameObject::Use — the latter's
// actor-only tail would StartCarBody a CInventoryOwner target, and the proxy
// is CActor-derived.
void xrr_handle_peer_npc_use(XrrReader& rd, HSteamNetConnection sender_conn)
{
    const u64 sender    = rd.r_u64();
    const u16 target_id = rd.r_u16();
    if (!rd.good()) return;

    XrrHost* host = xrr_host();
    if (!host || !g_pGameLevel) return;
    if (!host->net.get_player_manager()->sent_by(sender_conn, sender, "PEER_NPC_USE")) return;

    if (target_id == 0) return;                        // id 0 is the host's own actor

    const u16 proxy_hid = host->net.dummies().avatar_id(sender);
    if (proxy_hid == u16(-1)) return;
    CEntityAlive* proxy = smart_cast<CEntityAlive*>(Level().Objects.net_Find(proxy_hid));
    if (!proxy || !proxy->g_Alive() || xrr_wounded_is_netid(sender)) return;

    // Re-check on the authoritative side: the peer's view of the target can be stale.
    CGameObject* target = smart_cast<CGameObject*>(Level().Objects.net_Find(target_id));
    if (!target || !target->cast_base_monster()) return;
    CEntityAlive* alive = smart_cast<CEntityAlive*>(target);
    if (!alive || !alive->g_Alive()) return;

    Msg("[xrRazom][npc_use] peer %llu uses monster %u via proxy %u", sender, target_id, proxy_hid);
    target->use(proxy);
}
