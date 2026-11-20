#include "stdafx.h"
#include "pch_script.h"
#include "xrr_container_intent.h"
#include "xrr_container_sync.h"
#include "../net/xrr_item_intent_send.h"
#include "xrr_entity_release.h"
#include "xrr_item_snapshot.h"
#include "xrr_item_facts.h"
#include "xrr_possession.h"
#include "xrr_trade_sync.h"
#include "xrr_item_facts_host.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_lifetime.h"
#include "Level.h"
#include "../../xrEngine/xr_object_list.h"
#include "Inventory_item.h"
#include "WeaponMagazined.h"
#include "entity_alive.h"
#include "GameObject.h"
#include "InventoryOwner.h"
#include "ai_object_location.h"
#include "xrServer_Objects_ALife_Items.h"

// Suppression map
// The 2 s window also covers a follow-up auto-destruction (item_money → balance).

struct ContainerIntentSessionState
{
    xr_map<u16, u32> suppressed_items;
};
static XrrPerSession<ContainerIntentSessionState> s_session;

void xrr_suppress_if_container(u16 from_id, u16 to_id, u16 item_id)
{
    if (!xrr_host() && !xrr_peer())
        return;

    CObject* from_obj = Level().Objects.net_Find(from_id);
    CObject* to_obj   = Level().Objects.net_Find(to_id);
    if (!from_obj || !to_obj)
        return;

    if (xrr_container_kind(from_obj) != XRR_CONT_NONE || xrr_container_kind(to_obj) != XRR_CONT_NONE)
        s_session->suppressed_items[item_id] = Device.dwTimeGlobal;
}

bool xrr_is_container_transfer(u16 item_id)
{
    xr_map<u16, u32>& suppressed_items = s_session->suppressed_items;
    auto it = suppressed_items.find(item_id);
    if (it != suppressed_items.end())
    {
        if (Device.dwTimeGlobal - it->second < 2000)
            return true;
        suppressed_items.erase(it);
    }
    return false;
}

void xrr_tick_container_suppression()
{
    xr_map<u16, u32>& suppressed_items = s_session->suppressed_items;
    if (!suppressed_items.empty())
    {
        const u32 now = Device.dwTimeGlobal;
        for (auto it = suppressed_items.begin(); it != suppressed_items.end(); )
        {
            if (now - it->second >= 2000)
                it = suppressed_items.erase(it);
            else
                ++it;
        }
    }
}

// Peer PUT intent

static void send_container_put(XrrPeer& peer, XrrIntentContKind kind, u32 container_id,
                               CInventoryItem* itm)
{
    XrrWriter writer;
    writer.w_u8(XRR_INTENT_PUT);
    writer.w_u8(kind);
    writer.w_u32(container_id);   // every container class wears the host's id
    XrrItemSnapshot::from_item(itm).write(writer);

    peer.net.send_to_host_reliable(XrrMsgType::ITEM_INTENT, writer.buf);
}

void xrr_notify_container_move(u16 from_id, u16 to_id, u16 item_id)
{
    // The host's own moves are already ITEM_MOVE facts from the ownership seam.
    XrrPeer* peer = xrr_peer();
    if (!peer)
        return;

    CObject* from_obj = Level().Objects.net_Find(from_id);
    CObject* to_obj   = Level().Objects.net_Find(to_id);
    if (!from_obj || !to_obj)
        return;

    const XrrIntentContKind from_kind = xrr_container_kind(from_obj);
    const XrrIntentContKind to_kind   = xrr_container_kind(to_obj);

    // Only PUTs are sent: a TAKE was already consumed by xrr_route_transfer_item.
    XrrIntentContKind kind;
    if      (from_kind == XRR_CONT_BOX)    return;
    else if (to_kind   == XRR_CONT_BOX)    kind = XRR_CONT_BOX;
    else if (from_kind == XRR_CONT_CORPSE) return;
    else if (to_kind   == XRR_CONT_CORPSE) kind = XRR_CONT_CORPSE;
    else                                   return;

    CObject* item_obj = Level().Objects.net_Find(item_id);
    if (!item_obj) return;
    CInventoryItem* itm = smart_cast<CInventoryItem*>(item_obj);
    if (!itm) return;

    send_container_put(*peer, kind, to_id, itm);
}

// A create into a box or corpse inside the chain window is a lease mint no other
// channel reports; PUT's no-entity arm promotes it on the host. Sent once the client
// object exists, so the snapshot carries what the creating script set.
struct WindowCreate { u16 id; shared_str section; u32 until_frame; };
static constexpr u32 WINDOW_CREATE_WAIT_FRAMES = 120;

// A Take-All loops Action_Move over every item in one frame; batching makes it
// one message per container.
struct PendingTakeBatch
{
    XrrIntentContKind kind;
    u32 cont_host_id;
    xr_vector<std::pair<u16, xr_string>> items;
};

struct PeerContainerIntentSessionState
{
    xr_vector<WindowCreate>     window_creates;
    xr_vector<PendingTakeBatch> pending_take_batches;
};
static XrrPerSession<PeerContainerIntentSessionState> s_peer_session;

CSE_Abstract* xrr_note_client_alife_create(CSE_Abstract* se)
{
    if (!se || se->ID_Parent == u16(-1)) return se;
    XrrPeer* peer = xrr_peer();
    if (!peer || !peer->net.peer_chain_window()) return se;
    s_peer_session->window_creates.push_back({ static_cast<u16>(se->ID), se->s_name,
                                               Device.dwFrame + WINDOW_CREATE_WAIT_FRAMES });
    return se;
}

// Section-fingerprinted: the wait can outlast the id's tenant.
static bool window_create_spawn_queued(const WindowCreate& wc)
{
    const CSE_Abstract* se = xrr_server_entity(wc.id);
    return se && se->s_name == wc.section && xrr_client_spawn_queued(wc.id);
}

void xrr_tick_window_creates(XrrPeer& peer)
{
    xr_vector<WindowCreate>& window_creates = s_peer_session->window_creates;
    if (window_creates.empty()) return;
    if (!g_pGameLevel)
    {
        window_creates.clear();
        return;
    }
    for (auto it = window_creates.begin(); it != window_creates.end(); )
    {
        CObject* obj = Level().Objects.net_Find(it->id);
        if (!obj && Device.dwFrame < it->until_frame) { ++it; continue; }
        if (!obj && window_create_spawn_queued(*it))
        {
            it->until_frame = Device.dwFrame + WINDOW_CREATE_WAIT_FRAMES;
            ++it;
            continue;
        }

        CInventoryItem* itm    = obj && !obj->getDestroy() && obj->cNameSect() == it->section
                                     ? smart_cast<CInventoryItem*>(obj) : nullptr;
        CObject*        parent = itm ? obj->H_Parent() : nullptr;
        const XrrIntentContKind kind = parent ? xrr_container_kind(parent) : XRR_CONT_NONE;
        if (kind != XRR_CONT_NONE)
        {
            send_container_put(peer, kind, parent->ID(), itm);
            Msg("[xrRazom][route] PUT intent: chain-window create %s(%u) in cont=%u",
                obj->cNameSect().c_str(), it->id, u32(parent->ID()));
        }
        else if (!obj || obj->cNameSect() != it->section)
            Msg("![xrRazom][route] chain-window create %s(%u) dropped: no client object of that "
                "section, and no spawn queued for it — the host never learns of it",
                it->section.c_str(), u32(it->id));
        it = window_creates.erase(it);
    }
}

// Routing

static void queue_container_take(XrrIntentContKind kind, u32 cont_host_id, u16 item_id, pcstr section)
{
    xr_vector<PendingTakeBatch>& batches = s_peer_session->pending_take_batches;
    for (auto& batch : batches)
        if (batch.kind == kind && batch.cont_host_id == cont_host_id)
        {
            batch.items.emplace_back(item_id, section);
            return;
        }
    PendingTakeBatch batch;
    batch.kind         = kind;
    batch.cont_host_id = cont_host_id;
    batch.items.emplace_back(item_id, section);
    batches.push_back(std::move(batch));
}

void xrr_tick_intent_takes(XrrPeer& peer)
{
    xr_vector<PendingTakeBatch>& batches = s_peer_session->pending_take_batches;
    if (batches.empty()) return;
    for (const auto& batch : batches)
    {
        XrrWriter writer;
        writer.w_u8(XRR_INTENT_TAKE);
        writer.w_u8(batch.kind);
        writer.w_u32(batch.cont_host_id);
        writer.w_u16(static_cast<u16>(batch.items.size()));
        for (const auto& item : batch.items)
        {
            writer.w_u16(item.first);
            writer.w_str(item.second.c_str());
        }
        peer.net.send_to_host_reliable(XrrMsgType::ITEM_INTENT, writer.buf);
        Msg("[xrRazom][route] TAKE intent: cont=%u kind=%u items=%u",
            batch.cont_host_id, batch.kind, static_cast<u32>(batch.items.size()));
    }
    batches.clear();
}

bool xrr_route_transfer_item(u16 from_id, u16 to_id, u16 item_id)
{
    if (!xrr_peer()) return false;
    if (xrr_verb_applying()) return false;   // a verb-applied fact IS the answer
    if (!g_pGameLevel) return false;

    // Only takes into my own actor route: PUT / SELL / DROP move the peer's own
    // property, and NPC↔NPC transfers are script logic both machines run.
    CObject* me = Level().CurrentEntity();
    if (!me || to_id != me->ID() || from_id == to_id) return false;

    CObject* from_obj = Level().Objects.net_Find(from_id);
    CObject* item_obj = Level().Objects.net_Find(item_id);
    CInventoryItem* itm = item_obj ? smart_cast<CInventoryItem*>(item_obj) : nullptr;
    if (!from_obj || !itm) return false;

    const XrrIntentContKind kind = xrr_container_kind(from_obj);
    CEntityAlive*    ea = smart_cast<CEntityAlive*>(from_obj);
    CInventoryOwner* io = smart_cast<CInventoryOwner*>(from_obj);
    const bool live_npc = (kind == XRR_CONT_NONE) && ea && io && ea->g_Alive();
    if (kind == XRR_CONT_NONE && !live_npc) return false;

    // Multiclick on an item already on its way out: consume, send nothing.
    if (item_obj->getDestroy()) return true;

    // The answer has not landed; a second intent would contend with ourselves.
    if (xrr_intent_inflight(item_id))
    {
        static u32 s_dup_lines = 0;
        if (s_dup_lines < 20)
        {
            ++s_dup_lines;
            Msg("[xrRazom][route] intent for %s(%u) already in flight — click dropped",
                itm->object().cNameSect().c_str(), item_id);
        }
        return true;
    }

    if (live_npc)
    {
        // A companion loot is a trade buy; the mirror wears the host's id.
        xrr_send_trader_buy(from_id, XrrItemSnapshot::matcher_of(itm));
    }
    else
    {
        queue_container_take(kind, from_id, item_id,
                             itm->object().cNameSect().c_str());
    }
    xrr_intent_mark_inflight(item_id);
    return true;
}

bool xrr_route_ground_pickup(u16 who_id, u16 what_id)
{
    XrrPeer* peer = xrr_peer();
    if (!peer) return false;
    if (xrr_verb_applying()) return false;   // the verb's ground→owner arm
    if (!g_pGameLevel) return false;

    CObject* me = Level().CurrentEntity();
    if (!me || who_id != me->ID()) return false;

    // Peer-local stays local: the actor's engine-spawned system PDA (the host
    // never had it, so it would be unpickable).
    CSE_Abstract* se = xrr_server_entity(what_id);
    if (!se || se->ID_Parent != u16(-1)) return false;
    if (!smart_cast<CSE_ALifeItem*>(se)) return false;
    if (CSE_ALifeItemPDA* pda = smart_cast<CSE_ALifeItemPDA*>(se))
        if (pda->m_original_owner == me->ID()) return false;

    if (xrr_intent_inflight(what_id)) return true;   // answer pending — swallow

    CObject* item_obj = Level().Objects.net_Find(what_id);
    if (!item_obj || item_obj->getDestroy()) return true;

    const Fvector& pos = item_obj->Position();
    xrr_item_intent_pickup(*peer, se->s_name.c_str(), pos.x, pos.y, pos.z,
                                static_cast<u32>(what_id));
    xrr_intent_mark_inflight(what_id);
    Msg("[xrRazom][route] TAKE_GROUND intent: %s(%u)", se->s_name.c_str(), what_id);
    return true;
}

// Host: container TAKE / PUT

// By id alone, never falling back to a section match: an id the host cannot
// honour means "not my entity".
u16 xrr_held_item_by_id(u16 cont_id, u16 item_id, const char* section,
                        const char* channel, bool report_contention,
                        XrrItemResolve* out_cause)
{
    auto fail = [&](XrrItemResolve cause) { if (out_cause) *out_cause = cause; return u16(-1); };
    if (out_cause) *out_cause = XrrItemResolve::Resolved;

    if (item_id == u16(-1)) return fail(XrrItemResolve::NoEntity);

    // Not the alife registry alone: the engine's NPC bolt is a lootable corpse
    // item with a server entity but no registry entry.
    CSE_Abstract* se = xrr_server_entity(item_id);
    if (!se) return fail(XrrItemResolve::NoEntity);

    // Section first, THEN parent: an unrelated entity wearing this id is an id
    // collision, not contention, and must not be counted as one.
    if (section && *section && xr_strcmp(se->s_name.c_str(), section) != 0)
    {
        Msg("![xrRazom][possess] %s: id %u is %s here, sender says %s — id collision, ignored",
            channel, item_id, se->s_name.c_str(), section);
        return fail(XrrItemResolve::Collision);
    }

    if (se->ID_Parent != cont_id)
    {
        if (report_contention)
            xrr_note_possession_contended(channel, item_id, se->s_name.c_str(),
                                          cont_id, se->ID_Parent);
        return fail(XrrItemResolve::Contended);
    }

    CObject* obj = Level().Objects.net_Find(item_id);
    if (!obj || obj->getDestroy()) return fail(XrrItemResolve::Dead);
    return item_id;
}

void xrr_apply_container_take(XrrHost&, u16 cont_id,
                              const xr_vector<std::pair<u16, xr_string>>& items,
                              u16 taker_avatar_id, u32 sender_conn)
{
    CObject* cont_obj = Level().Objects.net_Find(cont_id);
    if (!cont_obj)
    {
        Msg("[xrRazom] container_take: container not found id=%u", cont_id);
        return;
    }

    const bool can_move = taker_avatar_id != u16(-1);
    u32 moved = 0, contended = 0, refused = 0, divergent = 0;

    for (const auto& entry : items)
    {
        XrrItemResolve cause = XrrItemResolve::Resolved;
        const u16 id = xrr_held_item_by_id(cont_id, entry.first,
                                           entry.second.c_str(), "container-take",
                                           /*report_contention=*/true, &cause);
        if (id != u16(-1))
        {
            // The sender predicted nothing, so a failed move refuses, never
            // destroys. xrr_peer_take_item so the peer-take seam fires here too.
            if (can_move && xrr_peer_take_item(id, taker_avatar_id))
            {
                ++moved;
                continue;
            }
            ++refused;
            Msg("![xrRazom][possess] container-take: %s(%u) -> avatar %u REFUSED (%s) "
                "— nothing moved anywhere", entry.second.c_str(), id, taker_avatar_id,
                can_move ? "transfer failed" : "avatar not materialised");
            continue;
        }
        if (cause == XrrItemResolve::Contended)
        {
            ++contended;
            continue;
        }
        ++divergent;
        if (xrr_item_resolve_diverged(cause))
            xrr_restate_item_to_sender(entry.first, entry.second.c_str(), sender_conn, "container-take");
    }

    if (items.size() > 1 || contended || refused || divergent)
        Msg("[xrRazom][possess] container-take batch: cont=%u moved=%u contended=%u "
            "refused=%u divergent=%u", cont_id, moved, contended, refused,
            divergent);
    xrr_schedule_container_refresh(cont_id);
}

void xrr_apply_container_put(XrrHost&, u16 cont_id,
                             const XrrItemSnapshot& snap,
                             u16 taker_avatar_id, u32 sender_conn)
{
    CObject* cont_obj = Level().Objects.net_Find(cont_id);
    if (!cont_obj)
    {
        Msg("[xrRazom] apply_container_put: container not found id=%u", cont_id);
        return;
    }

    // The sender's avatar may not have materialised yet; the put is still honoured.
    const bool can_move = taker_avatar_id != u16(-1);

    CGameObject* go = smart_cast<CGameObject*>(cont_obj);
    Fvector pos  = cont_obj->Position();
    u32     lvid = go ? go->ai_location().level_vertex_id() : 0;
    u16     gvid = go ? go->ai_location().game_vertex_id() : 0;

    // A duplicate PUT finds the item already in the container: refresh its props, nothing else.
    if (snap.item_id != u16(-1))
        if (CSE_Abstract* held = xrr_server_entity(snap.item_id))
            if (held->ID_Parent == cont_id
                && xr_strcmp(held->s_name.c_str(), snap.section.c_str()) == 0)
            {
                xrr_defer_item_props(snap.item_id, snap, cont_id);
                return;
            }

    if (snap.item_id == u16(-1))
    {
        Msg("![xrRazom][possess] container-put: %s named no id — refused, nothing spawned",
            snap.section.c_str());
        return;
    }

    // Arm 1: the avatar holds the entity. Marked before the move, or
    // xrr_on_box_item_added double-claims the ITEM_MOVE.
    if (can_move && xrr_avatar_holds_item(taker_avatar_id, snap.item_id, snap.section.c_str()))
    {
        s_session->suppressed_items[snap.item_id] = Device.dwTimeGlobal;
        if (xrr_transfer_item(snap.item_id, cont_id, nullptr, &snap,
                              u32(-1), u16(-1), sender_conn))
            return;
        Msg("![xrRazom][possess] container-put: %s(%u) avatar %u -> container %u FAILED "
            "— nothing moved anywhere", snap.section.c_str(), snap.item_id,
            taker_avatar_id, cont_id);
        s_session->suppressed_items.erase(snap.item_id);
    }
    else
    {
        if (xrr_server_entity(snap.item_id))
        {
            xrr_restate_item_to_sender(snap.item_id, snap.section.c_str(), sender_conn,
                                       "container-put");
            return;
        }
        // Arm 2: no entity behind the id — the peer minted the item from
        // its lease pool (bolt, craft, unload spill).
        CSE_Abstract* se = xrr_promote_leased_id(snap.item_id, snap, pos, lvid, gvid,
                                                 cont_id);
        if (se)
        {
            xrr_defer_item_props(se->ID, snap, cont_id);
            s_session->suppressed_items[se->ID] = Device.dwTimeGlobal;
            return;
        }
        // Refused: never a fresh spawn under a number the peer can't reach.
    }
}

// Container addon detach (ITEM_INTENT DETACH_ADDON)

static void peer_send_container_detach_addon(XrrPeer& peer, u16 cont_id, u16 wpn_id, u8 typ)
{
    CObject* cont_obj = Level().Objects.net_Find(cont_id);
    const XrrIntentContKind kind = cont_obj ? xrr_container_kind(cont_obj) : XRR_CONT_NONE;
    if (kind == XRR_CONT_NONE)
    {
        Msg("[xrRazom] container_detach: id=%u is not a container", cont_id);
        return;
    }

    CObject* wpn_obj = Level().Objects.net_Find(wpn_id);
    CInventoryItem* itm = wpn_obj ? smart_cast<CInventoryItem*>(wpn_obj) : nullptr;
    if (!itm)
        return;

    if (wpn_obj->getDestroy())
        return;

    XrrWriter writer;
    writer.w_u8(XRR_INTENT_DETACH_ADDON);
    writer.w_u8(kind);
    writer.w_u32(cont_id);
    writer.w_u8(typ);
    XrrItemSnapshot::matcher_of(itm).write(writer);
    peer.net.send_to_host_reliable(XrrMsgType::ITEM_INTENT, writer.buf);

    // No optimistic local removal: the answer (ITEM_STATE, or REMOVE + SPAWN for
    // a section swap) is about this very entity.
    xrr_schedule_container_refresh(cont_id);
}

void xrr_send_container_detach_addon(u16 cont_id, u16 wpn_id, u8 typ)
{
    if (XrrPeer* peer = xrr_peer())
        peer_send_container_detach_addon(*peer, cont_id, wpn_id, typ);
}

// Container-held field report (ITEM_INTENT CONTAINER_MUTATE)

void xrr_send_container_mutate(u16 cont_id, u16 item_id, u16 mask)
{
    XrrPeer* peer = xrr_peer();
    if (!peer)
        return;

    CObject* cont_obj = Level().Objects.net_Find(cont_id);
    const XrrIntentContKind kind = cont_obj ? xrr_container_kind(cont_obj) : XRR_CONT_NONE;
    if (kind == XRR_CONT_NONE)
    {
        Msg("[xrRazom] container_mutate: id=%u is not a container", cont_id);
        return;
    }

    CObject* obj = Level().Objects.net_Find(item_id);
    CInventoryItem* itm = obj ? smart_cast<CInventoryItem*>(obj) : nullptr;
    if (!itm || obj->getDestroy())
        return;

    XrrWriter writer;
    writer.w_u8(XRR_INTENT_CONTAINER_MUTATE);
    writer.w_u8(kind);
    writer.w_u32(cont_id);
    writer.w_u16(item_id);
    writer.w_u16(mask);
    // se_object capture runs Lua — gated on the mask naming it.
    xrr_write_inv_fields(writer, mask,
        XrrItemSnapshot::from_item(itm, /*with_se_data=*/(mask & INV_F_SE_DATA) != 0));
    peer->net.send_to_host_reliable(XrrMsgType::ITEM_INTENT, writer.buf);
}

void xrr_host_container_detach_addon(XrrHost&, lua_State* L, HSteamNetConnection sender,
                                     XrrIntentContKind kind, u16 cont_id,
                                     u8 typ, const XrrItemSnapshot& snap)
{
    CObject* cont_obj = Level().Objects.net_Find(cont_id);
    if (!cont_obj)
    {
        Msg("[xrRazom] container_detach: container not found id=%u", cont_id);
        return;
    }

    XrrItemResolve cause = XrrItemResolve::Resolved;
    const u16 wpn_id = xrr_held_item_by_id(cont_id, snap.item_id, snap.section.c_str(),
                                           "container-detach",
                                           /*report_contention=*/true, &cause);
    static const char* const typ_names[] = { "scope", "sil", "gl" };

    if (wpn_id == u16(-1) || typ > 2)
    {
        Msg("![xrRazom] container_detach: no match for [%s] typ=%u in id=%u (cause %u)",
            snap.section.c_str(), typ, cont_id, u32(cause));
        if (typ <= 2 && xrr_item_resolve_diverged(cause))
            xrr_restate_item_to_sender(snap.item_id, snap.section.c_str(),
                                       static_cast<u32>(sender), "container-detach");
        return;
    }

    lua_pushnumber(L, wpn_id);
    lua_pushstring(L, typ_names[typ]);
    if (!xrr_lua_call_safe(L, "xrr_host_on_container_detach", 2))
    {
        Msg("[xrRazom] container_detach: xrr_host_on_container_detach missing/failed");
        return;
    }

    // The host's own open panel never saw this mutation.
    xrr_schedule_container_refresh(cont_id);
}

// Container weapon unload (ITEM_INTENT UNLOAD)

static void peer_send_container_unload(XrrPeer& peer, u16 cont_id, u16 wpn_id)
{
    CObject* cont_obj = Level().Objects.net_Find(cont_id);
    const XrrIntentContKind kind = cont_obj ? xrr_container_kind(cont_obj) : XRR_CONT_NONE;
    if (kind == XRR_CONT_NONE)
    {
        Msg("[xrRazom] container_unload: id=%u is not a container", cont_id);
        return;
    }

    CObject* wpn_obj = Level().Objects.net_Find(wpn_id);
    CInventoryItem*   itm = wpn_obj ? smart_cast<CInventoryItem*>(wpn_obj) : nullptr;
    CWeaponMagazined* wm  = wpn_obj ? smart_cast<CWeaponMagazined*>(wpn_obj) : nullptr;
    if (!itm || !wm)
        return;
    if (wpn_obj->getDestroy())
        return;
    if (wm->GetAmmoElapsed() <= 0)
        return;

    XrrWriter writer;
    writer.w_u8(XRR_INTENT_UNLOAD);
    writer.w_u8(kind);
    writer.w_u32(cont_id);
    XrrItemSnapshot::matcher_of(itm).write(writer);
    peer.net.send_to_host_reliable(XrrMsgType::ITEM_INTENT, writer.buf);

    // No optimistic local unload; the ITEM_STATE answer refreshes the open panel.
}

void xrr_send_container_unload(u16 cont_id, u16 wpn_id)
{
    if (XrrPeer* peer = xrr_peer())
        peer_send_container_unload(*peer, cont_id, wpn_id);
}

// The host only empties its copy of a ground weapon and states the count; the
// rounds are the requester's to mint.
static void send_ground_unload(XrrPeer& peer, CGameObject* wpn)
{
    CInventoryItem*   itm = smart_cast<CInventoryItem*>(wpn);
    CWeaponMagazined* wm  = smart_cast<CWeaponMagazined*>(wpn);
    if (!itm || !wm || wpn->getDestroy() || wm->GetAmmoElapsed() <= 0) return;

    XrrWriter writer;
    writer.w_u8(XRR_INTENT_UNLOAD);
    writer.w_u8(XRR_CONT_GROUND);
    writer.w_u32(wpn->ID());
    XrrItemSnapshot::matcher_of(itm).write(writer);
    peer.net.send_to_host_reliable(XrrMsgType::ITEM_INTENT, writer.buf);
}

// Routes the unload only, not what the caller wanted it for: a caller pairing it
// with another host-owned mutation (WPO's field strip) must route that itself.
bool xrr_route_weapon_unload(CGameObject* wpn)
{
    if (!wpn) return false;
    XrrPeer* peer = xrr_peer();
    if (!peer) return false;
    const u16 id = u16(wpn->ID());

    CObject* parent = wpn->H_Parent();
    if (!parent)
    {
        if (!xrr_item_rides_world_channel(xrr_server_entity(id))) return false;
        send_ground_unload(*peer, wpn);
        Msg("[xrRazom][route] UNLOAD intent: weapon=%u on the ground", id);
        return true;
    }

    if (!xrr_is_host_owned_entity(id)) return false;   // the peer's own inventory

    // Only a box or corpse has an unload channel; a live NPC's weapon is refused.
    const bool routed = xrr_container_kind(parent) != XRR_CONT_NONE;
    if (routed)
        peer_send_container_unload(*peer, u16(parent->ID()), id);

    static u32 s_last_ms = 0;
    if (Device.dwTimeGlobal - s_last_ms >= 1000)
    {
        s_last_ms = Device.dwTimeGlobal;
        if (routed)
            Msg("[xrRazom][route] UNLOAD intent: weapon=%u (script thunk)", id);
        else
            Msg("[xrRazom][route] UNLOAD refused: weapon=%u held by live %u", id, u32(parent->ID()));
    }
    return true;
}

bool xrr_route_container_addon_detach(CWeaponMagazined* wpn, pcstr addon_section)
{
    if (!wpn || !addon_section) return false;
    CObject* parent = wpn->H_Parent();
    if (!parent) return false;
    XrrPeer* peer = xrr_peer();
    if (!peer) return false;
    const u16 id = u16(wpn->ID());
    if (!xrr_is_host_owned_entity(id)) return false;   // the peer's own inventory

    // A live holder has no detach channel: refused, like unload.
    if (xrr_container_kind(parent) == XRR_CONT_NONE)
    {
        Msg("[xrRazom][route] DETACH_ADDON refused: weapon=%u held by live %u", id, u32(parent->ID()));
        return true;
    }

    // The same tests CanDetach makes, so a refused detach is refused here, not
    // sent. Is*Attached also says yes to a permanent addon; the status check does not.
    const auto attachable = [](ALife::EWeaponAddonStatus status) { return status == ALife::eAddonAttachable; };
    u8 typ = 0xFF;
    if (attachable(wpn->get_SilencerStatus()) && wpn->IsSilencerAttached()
        && !xr_strcmp(wpn->GetSilencerName().c_str(), addon_section))
        typ = 1;
    else if (attachable(wpn->get_GrenadeLauncherStatus()) && wpn->IsGrenadeLauncherAttached()
        && !xr_strcmp(wpn->GetGrenadeLauncherName().c_str(), addon_section))
        typ = 2;
    else if (attachable(wpn->get_ScopeStatus()) && wpn->IsScopeAttached()
        && !xr_strcmp(wpn->GetScopeName().c_str(), addon_section))
        typ = 0;
    if (typ == 0xFF) return false;   // not this weapon's addon: let CanDetach say no

    peer_send_container_detach_addon(*peer, u16(parent->ID()), id, typ);
    Msg("[xrRazom][route] DETACH_ADDON intent: weapon=%u addon=%s (script thunk)",
        id, addon_section);
    return true;
}

void xrr_host_container_unload(XrrHost&, HSteamNetConnection sender, XrrIntentContKind kind,
                               u16 cont_id, const XrrItemSnapshot& snap)
{
    if (kind == XRR_CONT_GROUND)
    {
        CObject* obj = Level().Objects.net_Find(cont_id);
        CWeaponMagazined* wm = smart_cast<CWeaponMagazined*>(obj);
        if (!wm || wm->H_Parent())
        {
            Msg("[xrRazom] ground_unload: id=%u is not a weapon on the ground here", cont_id);
            return;
        }
        Msg("[xrRazom] ground_unload: [%s] id=%u ammo=%d", snap.section.c_str(), cont_id,
            wm->GetAmmoElapsed());
        // Discard, never spawn: SpawnAmmo parents the rounds to a holder this
        // weapon has not got.
        wm->UnloadMagazine(false);
        xrr_on_weapon_magazine_unloaded(wm);
        return;
    }

    CObject* cont_obj = Level().Objects.net_Find(cont_id);
    if (!cont_obj)
    {
        Msg("[xrRazom] container_unload: container not found id=%u", cont_id);
        return;
    }

    XrrItemResolve cause = XrrItemResolve::Resolved;
    const u16 wpn_id = xrr_held_item_by_id(cont_id, snap.item_id, snap.section.c_str(),
                                           "container-unload",
                                           /*report_contention=*/true, &cause);
    CObject* wpn_obj = (wpn_id != u16(-1)) ? Level().Objects.net_Find(wpn_id) : nullptr;
    CWeaponMagazined* wm = wpn_obj ? smart_cast<CWeaponMagazined*>(wpn_obj) : nullptr;
    if (!wm)
    {
        Msg("![xrRazom] container_unload: no match for [%s] in id=%u (cause %u)",
            snap.section.c_str(), cont_id, u32(cause));
        if (wpn_id == u16(-1) && xrr_item_resolve_diverged(cause))
            xrr_restate_item_to_sender(snap.item_id, snap.section.c_str(),
                                       static_cast<u32>(sender), "container-unload");
        return;
    }

    Msg("[xrRazom] container_unload: [%s] id=%u ammo=%d in cont=%u",
        snap.section.c_str(), wpn_id, wm->GetAmmoElapsed(), cont_id);
    wm->UnloadMagazine(true);   // ammo lands in the container

    xrr_on_weapon_magazine_unloaded(wm);

    // The host's own open panel never saw this mutation.
    xrr_schedule_container_refresh(cont_id);
}

// Container-item disassembly (ITEM_INTENT DISASSEMBLE)

void xrr_send_container_disassemble(u16 cont_id, u16 item_id,
                                    pcstr tool_section)
{
    XrrPeer* peer = xrr_peer();
    if (!peer)
        return;

    CObject* cont_obj = Level().Objects.net_Find(cont_id);
    const XrrIntentContKind kind = cont_obj ? xrr_container_kind(cont_obj) : XRR_CONT_NONE;
    if (kind == XRR_CONT_NONE)
    {
        Msg("[xrRazom] container_disassemble: id=%u is not a container", cont_id);
        return;
    }

    CObject* item_obj = Level().Objects.net_Find(item_id);
    CInventoryItem* itm = item_obj ? smart_cast<CInventoryItem*>(item_obj) : nullptr;
    if (!itm || item_obj->getDestroy())
        return;
    if (xrr_intent_inflight(item_id))
        return;   // answer pending (a take, or a previous disassemble) — swallow

    XrrWriter writer;
    writer.w_u8(XRR_INTENT_DISASSEMBLE);
    writer.w_u8(kind);
    writer.w_u32(cont_id);
    writer.w_u16(item_id);
    writer.w_str(itm->object().cNameSect().c_str());
    writer.w_str(tool_section ? tool_section : "");
    peer->net.send_to_host_reliable(XrrMsgType::ITEM_INTENT, writer.buf);

    xrr_intent_mark_inflight(item_id);
    Msg("[xrRazom][route] DISASSEMBLE intent: %s(%u) in cont=%u tool=%s",
        itm->object().cNameSect().c_str(), item_id, cont_id,
        tool_section ? tool_section : "<none>");
}

void xrr_host_container_disassemble(XrrHost&, lua_State* L, HSteamNetConnection sender,
                                    XrrIntentContKind kind, u16 cont_id, u16 item_id,
                                    pcstr section, pcstr tool_section,
                                    u16 avatar_id)
{
    CObject* cont_obj = Level().Objects.net_Find(cont_id);
    if (!cont_obj)
    {
        Msg("[xrRazom] container_disassemble: container not found id=%u", cont_id);
        return;
    }

    XrrItemResolve cause = XrrItemResolve::Resolved;
    const u16 obj_id = xrr_held_item_by_id(cont_id, item_id, section,
                                           "container-disassemble",
                                           /*report_contention=*/true, &cause);
    if (obj_id == u16(-1))
    {
        Msg("![xrRazom] container_disassemble: no match for [%s] id=%u in cont=%u (cause %u)",
            section, item_id, cont_id, u32(cause));
        if (xrr_item_resolve_diverged(cause))
            xrr_restate_item_to_sender(item_id, section, static_cast<u32>(sender),
                                       "container-disassemble");
        return;
    }

    // Not func_disassembly: its Alt-warning gate would veto a remote request on
    // the host's own MCM setting.
    lua_pushnumber(L, obj_id);
    lua_pushstring(L, tool_section ? tool_section : "");
    lua_pushnumber(L, avatar_id);
    if (!xrr_lua_call_safe(L, "xrr_host_on_container_disassemble", 3))
    {
        Msg("![xrRazom] container_disassemble: xrr_host_on_container_disassemble "
            "missing/failed");
        return;
    }

    // The parts spawn on a time event (delay 0 for remote runs); a refresh before
    // they materialise makes the host reopen the panel.
    xrr_schedule_container_refresh(cont_id, 1000);
}

// Host-side container ARRIVAL hooks

void xrr_on_box_item_added(u16 box_id, u16 item_id)
{
    if (!xrr_host()) return;

    // The PUT arm already stated this arrival.
    if (xrr_is_container_transfer(item_id)) return;

    xrr_on_container_item_arrived(box_id, item_id);
}

// Corpses only: an arrival into a live NPC already goes out through
// xrr_on_world_item_taken, so opening this would send every MOVE twice.
void xrr_on_npc_item_added(u16 npc_id, u16 item_id)
{
    if (!xrr_host()) return;
    if (!g_pGameLevel) return;

    CObject* owner = Level().Objects.net_Find(npc_id);
    if (!owner || xrr_container_kind(owner) != XRR_CONT_CORPSE) return;

    if (xrr_is_container_transfer(item_id)) return;

    xrr_on_container_item_arrived(npc_id, item_id);
}
