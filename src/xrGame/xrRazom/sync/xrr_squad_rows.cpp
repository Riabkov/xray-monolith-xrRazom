#include "stdafx.h"
#include "pch_script.h"
#include "xrr_squad_rows.h"
#include "xrr_host_row.h"
#include "xrr_online_bulk.h"
#include "xrr_world_rows.h"
#include "xrr_entity_release.h"
#include "../mirror/xrr_mirror_registry.h"
#include "../net/xrr_net_manager.h"
#include "../core/xrr_engine_bridge.h"
#include "Level.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "alife_group_registry.h"
#include "alife_graph_registry.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include <algorithm>
#include <mutex>

using Squad = CSE_ALifeOnlineOfflineGroup;

namespace
{
    Squad* group_at(u16 id)
    {
        const CALifeSimulator* alife = ai().get_alife();
        if (!alife) return nullptr;
        const CALifeGroupRegistry::OBJECTS& groups = alife->groups().objects();
        const auto it = groups.find(id);
        return it != groups.end() ? it->second : nullptr;
    }

    // Host

    // The seam runs on the a-life thread (switching) and the main thread (Lua
    // register_member, remove_npc); the release hook reads the sent set on either.
    std::mutex  s_lock;
    xr_set<u16> s_dirty;
    xr_set<u16> s_sent_online;
    // Every squad an entry went out for: a peer may hold it until its release.
    xr_set<u16> s_held;

    XrrNetManager* host_session()
    {
        XrrHost* host = xrr_host();
        return host ? &host->net : nullptr;
    }

    void write_entry(XrrWriter& writer, Squad* squad)
    {
        writer.w_u8(XRR_ONLINE_SQUAD);
        xrr_write_row_entry(writer, squad);
        writer.w_u8(squad->m_bOnline ? 1 : 0);
    }

    // Peer

    // The row's full member list, linked or not yet held: a member registering
    // later links from it. A member id has one owner, the squad whose row listed
    // it last.
    xr_map<u16, xr_vector<u16>> s_wanted;
    xr_map<u16, u16>            s_owner;

    struct Parked
    {
        xr_vector<u8> entry;
        u32           since_ms = 0;
    };
    xr_map<u16, Parked> s_parked;

    // The online drain's destroy-window escape.
    constexpr u32 PARK_ESCAPE_MS = 5000;

    Squad* held_host_squad(u16 id)
    {
        Squad* squad = group_at(id);
        return xrr_is_host_squad_se(squad) ? squad : nullptr;
    }

    xr_vector<u16> listed(const Squad* squad)
    {
        xr_vector<u16> ids;
        for (const auto& kv : squad->squad_members())
            ids.push_back(kv.first);
        return ids;
    }

    void drop_wanted(u16 squad_id)
    {
        const auto it = s_wanted.find(squad_id);
        if (it == s_wanted.end()) return;
        for (const u16 member : it->second)
        {
            const auto owner = s_owner.find(member);
            if (owner != s_owner.end() && owner->second == squad_id) s_owner.erase(owner);
        }
        s_wanted.erase(it);
    }

    void unlist(u16 squad_id, u16 member)
    {
        const auto it = s_wanted.find(squad_id);
        if (it != s_wanted.end())
            it->second.erase(std::remove(it->second.begin(), it->second.end(), member), it->second.end());
    }

    void set_wanted(u16 squad_id, const xr_vector<u16>& ids)
    {
        drop_wanted(squad_id);
        for (const u16 member : ids)
        {
            const auto owner = s_owner.find(member);
            if (owner != s_owner.end() && owner->second != squad_id) unlist(owner->second, member);
            s_owner[member] = squad_id;
        }
        s_wanted[squad_id] = ids;
    }

    // register_member's first-member copy, without graph().update: the squad stays
    // out of the graph and level registries.
    void follow_commander(Squad* squad)
    {
        const u16 cid = squad->commander_id();
        const CSE_ALifeDynamicObject* commander = cid != u16(-1) ? ai().alife().objects().object(cid, true) : nullptr;
        if (!commander) return;
        squad->o_Position = commander->o_Position;
        squad->m_tNodeID  = commander->m_tNodeID;
        squad->m_tGraphID = commander->m_tGraphID;
    }

    void pin(Squad* squad)
    {
        squad->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);
        squad->can_switch_online(false);
        squad->can_switch_offline(false);
        squad->m_story_id = INVALID_STORY_ID;
    }

    // STATE_Read's null members must never reach the destructor.
    void discard(Squad* squad)
    {
        squad->xrr_peer_unlink_members();
        xrr_host_row_discard(squad);
    }

    void park(u16 id, const u8* raw, size_t len, u32 since_ms)
    {
        Parked& parked = s_parked[id];
        parked.entry.assign(raw, raw + len);
        parked.since_ms = since_ms;
    }

    // Unlinked first: STATE_Read re-inserts every listed id with a null pointer, and
    // the insert overwrites a linked one. False leaves it unlinked, to be replaced.
    bool refresh(Squad* squad, const XrrHostRow& row, bool online)
    {
        squad->xrr_peer_unlink_members();
        if (!xrr_host_row_read_in_place(row, squad))
            return false;
        const xr_vector<u16> ids = listed(squad);
        set_wanted(row.id, ids);
        const u32 count = squad->xrr_peer_link_members(ids);
        pin(squad);
        follow_commander(squad);
        squad->m_bOnline = online;
        Msg("[xrRazom][rows] squad refreshed: id=%u sec=%s %s, %u of %u linked",
            u32(row.id), squad->s_name.c_str(), online ? "online" : "offline", count, u32(ids.size()));
        return true;
    }

    void create(CALifeSimulator* alife, Squad* squad, bool online, const u8* raw, size_t raw_len, u32 since_ms)
    {
        const u16 id = static_cast<u16>(squad->ID);
        pin(squad);
        // The claim runs before the link: releasing a squatter runs Lua while members
        // would name an unregistered squad.
        if (pcstr why = xrr_host_row_claim_id(alife, squad))
        {
            discard(squad);
            if (xrr_host_row_claim_waits(why))
                park(id, raw, raw_len, since_ms);
            else
                Msg("![xrRazom][rows] squad row id=%u not registered — %s", u32(id), why);
            return;
        }
        const xr_vector<u16> ids = listed(squad);
        const u32 count = squad->xrr_peer_link_members(ids);
        if (!count)
        {
            discard(squad);
            return;
        }
        // Nothing runs between the link and groups().add inside register_object.
        xrr_host_row_register(alife, squad);
        follow_commander(squad);
        squad->m_bOnline = online;
        set_wanted(id, ids);
        Msg("[xrRazom][rows] squad created: id=%u sec=%s %s, %u of %u linked",
            u32(id), squad->s_name.c_str(), online ? "online" : "offline", count, u32(ids.size()));
    }

    void apply(const XrrHostRow& row, bool online, const u8* raw, size_t raw_len, u32 since_ms)
    {
        CALifeSimulator* alife = const_cast<CALifeSimulator*>(ai().get_alife());
        // With no level registry graph().add would park the squad in m_temp, and from
        // there it would enter the level registry.
        if (!alife || !g_pGameLevel || !alife->graph().level_exists())
        {
            Msg("![xrRazom][rows] squad row id=%u arrived with no level — dropped", u32(row.id));
            return;
        }
        s_parked.erase(row.id);

        Squad* held = held_host_squad(row.id);
        if (held && refresh(held, row, online)) return;

        CSE_ALifeDynamicObject* se = xrr_host_row_create(row);
        Squad* fresh = smart_cast<Squad*>(se);
        if (!fresh)
        {
            if (se) xrr_host_row_discard(se);
            // A held squad stays, unlinked by the failed refresh; it must not relink later.
            if (held) drop_wanted(row.id);
            Msg("![xrRazom][rows] squad row id=%u unreadable — dropped", u32(row.id));
            return;
        }
        if (held)
        {
            Msg("![xrRazom][rows] squad row id=%u sec=%s: the squad here is %s — released",
                u32(row.id), fresh->s_name.c_str(), held->s_name.c_str());
            xrr_release_entity(row.id);
        }
        create(alife, fresh, online, raw, raw_len, since_ms);
    }
}

void xrr_on_alife_squad_changed(u16 squad_id)
{
    XrrNetManager* mgr = host_session();
    if (!mgr || !mgr->has_active_peers()) return;
    std::lock_guard<std::mutex> lk(s_lock);
    s_dirty.insert(squad_id);
}

void xrr::squadrows::host_flush(XrrHost& host)
{
    if (!ai().get_alife()) return;
    xr_set<u16> dirty;
    {
        std::lock_guard<std::mutex> lk(s_lock);
        if (s_dirty.empty()) return;
        dirty.swap(s_dirty);
    }
    for (const u16 id : dirty)
    {
        Squad* squad = group_at(id);
        if (!squad) continue;
        const bool online = squad->m_bOnline;
        {
            // Recorded whether or not a peer is ready: a superset is harmless.
            std::lock_guard<std::mutex> lk(s_lock);
            if (online)
                s_sent_online.insert(id);
            else if (!s_sent_online.erase(id))
                continue;   // no peer holds a member of a squad never sent online
            s_held.insert(id);
        }
        XrrWriter writer;
        write_entry(writer, squad);
        host.net.send_rpc_all(XrrMsgType::ALIFE_ENTITY_ONLINE, writer.buf);
        Msg("[xrRazom][rows] squad sent: id=%u sec=%s %s, %u members, %u B", u32(id),
            squad->s_name.c_str(), online ? "online" : "offline", squad->npc_count(), u32(writer.buf.size()));
    }
}

u32 xrr::squadrows::host_add_join_bulk(OnlineBulkAccumulator& bulk)
{
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return 0;
    u32 count = 0;
    for (const auto& kv : alife->groups().objects())
    {
        Squad* squad = kv.second;
        if (!squad->m_bOnline) continue;
        XrrWriter writer;
        write_entry(writer, squad);
        bulk.add_entry(writer);
        {
            std::lock_guard<std::mutex> lk(s_lock);
            s_sent_online.insert(kv.first);
            s_held.insert(kv.first);
        }
        ++count;
    }
    return count;
}

bool xrr::squadrows::host_held(u16 id)
{
    std::lock_guard<std::mutex> lk(s_lock);
    return s_held.count(id) != 0;
}

void xrr::squadrows::host_forget(u16 id)
{
    std::lock_guard<std::mutex> lk(s_lock);
    s_dirty.erase(id);
    s_sent_online.erase(id);
    s_held.erase(id);
}

bool xrr::squadrows::peer_apply(XrrReader& rd)
{
    const u8* begin = rd.cursor;
    XrrHostRow row;
    if (!xrr_host_row_read(rd, row)) return false;
    const bool online = rd.r_u8() != 0;
    if (!rd.good()) return false;
    apply(row, online, begin, size_t(rd.cursor - begin), Device.dwTimeGlobal);
    return true;
}

void xrr::squadrows::peer_member_registered(u16 id)
{
    const auto owner = s_owner.find(id);
    if (owner == s_owner.end()) return;
    const u16 squad_id = owner->second;
    Squad* squad = held_host_squad(squad_id);
    const auto wanted = s_wanted.find(squad_id);
    if (!squad || wanted == s_wanted.end()) return;
    const u32 count = squad->xrr_peer_link_members(wanted->second);
    follow_commander(squad);
    Msg("[xrRazom][rows] squad %u: late member %u linked, %u of %u", u32(squad_id), u32(id), count,
        u32(wanted->second.size()));
}

void xrr::squadrows::peer_tick()
{
    if (s_parked.empty()) return;
    xr_map<u16, Parked> parked;
    parked.swap(s_parked);
    const u32 now = Device.dwTimeGlobal;
    for (const auto& kv : parked)
    {
        const Parked& parked_entry = kv.second;
        XrrReader rd(parked_entry.entry.data(), parked_entry.entry.size());
        XrrHostRow row;
        if (!xrr_host_row_read(rd, row)) continue;
        const bool online = rd.r_u8() != 0;
        apply(row, online, parked_entry.entry.data(), parked_entry.entry.size(), parked_entry.since_ms);

        const auto again = s_parked.find(kv.first);
        if (again != s_parked.end() && now - again->second.since_ms > PARK_ESCAPE_MS)
        {
            Msg("![xrRazom][rows] squad row id=%u: the id was still taken after %u ms — dropped",
                u32(kv.first), now - again->second.since_ms);
            s_parked.erase(again);
        }
    }
}

void xrr::squadrows::peer_forget(u16 id)
{
    s_parked.erase(id);
    drop_wanted(id);
    const auto owner = s_owner.find(id);
    if (owner == s_owner.end()) return;
    unlist(owner->second, id);
    s_owner.erase(owner);
}

void xrr::squadrows::host_clear()
{
    std::lock_guard<std::mutex> lk(s_lock);
    s_dirty.clear();
    s_sent_online.clear();
    s_held.clear();
}

void xrr::squadrows::peer_clear()
{
    s_wanted.clear();
    s_owner.clear();
    s_parked.clear();
}

void xrr::squadrows::clear()
{
    host_clear();
    peer_clear();
}
