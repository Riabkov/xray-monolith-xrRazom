#include "stdafx.h"
#include "xrr_creation_rows.h"
#include "xrr_host_row.h"
#include "xrr_world_rows.h"
#include "xrr_world_seed.h"
#include "xrr_item_facts.h"
#include "xrr_item_facts_host.h"
#include "xrr_entity_release.h"
#include "xrr_item_facts_peer.h"
#include "xrr_item_snapshot.h"
#include "xrr_possession.h"
#include "xrr_online_bulk.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_send.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_item_wire.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_lifetime.h"
#include "Level.h"
#include "xrServer.h"
#include "xrMessages.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife.h"
#include "xrServer_Objects_ALife_Items.h"
#include "xrServer_Objects_ALife_Monsters.h"

// Host

namespace
{
    struct PendingCreation { u16 id; shared_str section; };
    struct HostCreationRowsWorldState
    {
        // Pushed from the main thread and the game thread, which never overlap; drained on main.
        xr_vector<PendingCreation> pending;
    };
    XrrPerWorld<HostCreationRowsWorldState> s_host_world;

    // A restock or a box fill is hundreds of roots in one host frame.
    constexpr u32 ROOTS_PER_TICK = 128;
    constexpr u32 BATCH_BYTES    = 128 * 1024;

    bool entry_fits(const XrrWriter& entry, CSE_ALifeDynamicObject* top)
    {
        if (entry.buf.size() <= XRR_ONLINE_ENTRY_MAX_BYTES) return true;
        Msg("![xrRazom][creation] id=%u sec=%s is %u B, over the message cap — not sent",
            u32(top->ID), top->s_name.c_str(), u32(entry.buf.size()));
        return false;
    }

    struct DrainStats
    {
        u32 roots = 0, rows = 0, bytes = 0;
        u32 creature = 0, offline_creature = 0, player = 0, other_channel = 0, unsaved = 0,
            withheld = 0, elsewhere = 0, gone = 0;
        u32 second = 0;
    };
    DrainStats s_stats;

    // Climbs through ancestors created in the same pass, so a box and its contents go
    // as one subtree.
    CSE_ALifeDynamicObject* top_of(const CALifeSimulator* alife, CSE_ALifeDynamicObject* se,
                                   const xr_set<u16>& pending)
    {
        while (se->ID_Parent != u16(-1) && pending.count(se->ID_Parent))
        {
            CSE_ALifeDynamicObject* parent = alife->objects().object(se->ID_Parent, true);
            if (!parent || parent->cast_creature_abstract()) break;
            se = parent;
        }
        return se;
    }

    // nullptr: send. Peers hold what the cut gives them, by the same rule.
    pcstr skip_reason(const CALifeSimulator* alife, CSE_ALifeDynamicObject* top, u32& exclude_conn,
                      DrainStats& st)
    {
        if (top->cast_creature_abstract() || smart_cast<CSE_ALifeOnlineOfflineGroup*>(top))
        { ++st.creature; return "creature"; }

        CSE_ALifeDynamicObject* root = top;
        while (root->ID_Parent != u16(-1) && !root->cast_creature_abstract())
        {
            root = alife->objects().object(root->ID_Parent, true);
            if (!root) { ++st.gone; return "parent gone"; }
        }
        if (root->cast_creature_abstract())
        {
            // Player inventories ride ITEM_SPAWN's actor-relative parent.
            if (root->ID == 0 || xrr_is_player_dummy(static_cast<u16>(root->ID)))
            { ++st.player; return "player held"; }
            // Its next online edge carries its subtree.
            if (!root->m_bOnline) { ++st.offline_creature; return "offline creature"; }
        }
        else if (xrr_world_rows_skips_root(root) || root->redundant())
        { ++st.other_channel; return "other channel"; }

        // The cut never gave a peer an unsaved root, so its contents have nowhere to land.
        for (CSE_ALifeDynamicObject* entity : { top, root })
            if (!entity->can_save() && !smart_cast<CSE_ALifeCustomZone*>(entity) && !entity->cast_creature_abstract())
            { ++st.unsaved; return "unsaved"; }

        if (smart_cast<CSE_ALifeItem*>(top))
        {
            if (xrr_item_withheld_from_peers(top->s_name.c_str(), top->ID_Parent))
            { ++st.withheld; return "withheld"; }
            if (!xrr_world_item_route(static_cast<u16>(top->ID), exclude_conn))
            { ++st.elsewhere; return "announced elsewhere"; }
        }
        return nullptr;
    }

    void collect_subtree(const CALifeSimulator* alife, CSE_ALifeDynamicObject* se, xr_set<u16>& out)
    {
        out.insert(static_cast<u16>(se->ID));
        for (const ALife::_OBJECT_ID child_id : se->children)
            if (CSE_ALifeDynamicObject* child = alife->objects().object(child_id, true))
                collect_subtree(alife, child, out);
    }

    struct Batch
    {
        XrrWriter body;
        u16       entries = 0;

        void flush(XrrHost& host)
        {
            if (!entries) return;
            XrrWriter writer;
            writer.w_u16(XRR_FIXTURE_DELTA);
            writer.w_u16(entries);
            writer.buf.insert(writer.buf.end(), body.buf.begin(), body.buf.end());
            // A peer not yet cut gets these in its cut.
            xrr_send(host, XrrMsgType::WORLD_FIXTURE, writer.buf);
            body.buf.clear();
            entries = 0;
        }
    };

    void send_single(XrrHost& host, const XrrWriter& entry, u32 exclude_conn)
    {
        XrrWriter writer;
        writer.w_u16(XRR_FIXTURE_DELTA);
        writer.w_u16(1);
        writer.buf.insert(writer.buf.end(), entry.buf.begin(), entry.buf.end());
        const HSteamNetConnection skip = exclude_conn ? static_cast<HSteamNetConnection>(exclude_conn)
                                                      : k_HSteamNetConnection_Invalid;
        xrr_send_except(host, skip, XrrMsgType::WORLD_FIXTURE, writer.buf);
    }

    void log_stats_once_a_second()
    {
        const u32 second = Device.dwTimeGlobal / 1000;
        if (second == s_stats.second) return;
        const DrainStats& stats = s_stats;
        if (stats.roots || stats.creature || stats.offline_creature || stats.player || stats.other_channel || stats.unsaved
            || stats.withheld || stats.elsewhere || stats.gone)
            Msg("[xrRazom][creation] sent %u roots (%u rows, %u B); skipped: creature %u, offline creature %u, "
                "player-held %u, other channel %u, unsaved %u, withheld %u, announced elsewhere %u, parent gone %u",
                stats.roots, stats.rows, stats.bytes, stats.creature, stats.offline_creature, stats.player, stats.other_channel,
                stats.unsaved, stats.withheld, stats.elsewhere, stats.gone);
        s_stats = DrainStats{};
        s_stats.second = second;
    }
}

void xrr_on_alife_object_added(u16 id)
{
    xrr_task_shadow_on_added(id);

    XrrHost* host = xrr_host();
    if (!host || !host->net.has_active_peers()) return;
    const CALifeSimulator* alife = ai().get_alife();
    CSE_Abstract* se = alife ? alife->objects().object(id, true) : nullptr;
    if (se)
        s_host_world->pending.push_back({ id, se->s_name });
}

void xrr_creation_rows_forget(u16 id)
{
    xr_vector<PendingCreation>& pending = s_host_world->pending;
    if (pending.empty()) return;
    pending.erase(std::remove_if(pending.begin(), pending.end(),
                                 [id](const PendingCreation& entry) { return entry.id == id; }),
                  pending.end());
}

bool xrr_creation_rows_pending(u16 id)
{
    for (const PendingCreation& entry : s_host_world->pending)
        if (entry.id == id) return true;
    return false;
}

u32 xrr_creation_rows_pending_in(u16 parent_id)
{
    const xr_vector<PendingCreation>& pending = s_host_world->pending;
    const CALifeSimulator* alife = ai().get_alife();
    if (pending.empty() || !alife) return 0;
    u32 count = 0;
    for (const PendingCreation& entry : pending)
        if (const CSE_Abstract* se = alife->objects().object(entry.id, true))
            if (se->ID_Parent == parent_id) ++count;
    return count;
}

void xrr_creation_rows_forget_subtree(CSE_ALifeDynamicObject* root)
{
    xr_vector<PendingCreation>& pending = s_host_world->pending;
    if (pending.empty() || !root) return;
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;
    xr_set<u16> ids;
    collect_subtree(alife, root, ids);
    pending.erase(std::remove_if(pending.begin(), pending.end(),
                                 [&ids](const PendingCreation& entry) { return ids.count(entry.id) != 0; }),
                  pending.end());
}

void xrr_creation_rows_host_tick()
{
    log_stats_once_a_second();
    xr_vector<PendingCreation>& pending = s_host_world->pending;
    if (pending.empty()) return;

    XrrHost* host = xrr_host();
    const CALifeSimulator* alife = ai().get_alife();
    if (!host || !host->net.has_active_peers() || !alife || !g_pGameLevel)
    {
        pending.clear();
        return;
    }
    // A peer between connect and its cut gets these in the cut.
    if (host->net.ready_conns(k_HSteamNetConnection_Invalid, XrrReach::World).empty())
    {
        pending.clear();
        return;
    }

    xr_set<u16> pending_ids;
    for (const PendingCreation& entry : pending)
        pending_ids.insert(entry.id);

    xr_set<u16> written;
    Batch batch;
    size_t i = 0;
    u32 roots = 0;
    for (; i < pending.size() && roots < ROOTS_PER_TICK; ++i)
    {
        const PendingCreation& queued = pending[i];
        if (written.count(queued.id)) continue;
        CSE_ALifeDynamicObject* se = alife->objects().object(queued.id, true);
        if (!se || se->s_name != queued.section) continue;

        CSE_ALifeDynamicObject* top = top_of(alife, se, pending_ids);
        if (written.count(static_cast<u16>(top->ID))) continue;
        collect_subtree(alife, top, written);

        u32 exclude_conn = 0;
        if (skip_reason(alife, top, exclude_conn, s_stats)) continue;

        XrrWriter entry;
        const u16 rows = xrr_write_creation_rows(entry, top);
        if (!rows) { ++s_stats.unsaved; continue; }
        if (!entry_fits(entry, top)) continue;

        if (exclude_conn)
            send_single(*host, entry, exclude_conn);
        else
        {
            if (batch.body.buf.size() + entry.buf.size() > BATCH_BYTES)
                batch.flush(*host);
            batch.body.buf.insert(batch.body.buf.end(), entry.buf.begin(), entry.buf.end());
            ++batch.entries;
        }
        ++roots;
        s_stats.rows  += rows;
        s_stats.bytes += u32(entry.buf.size());
    }
    batch.flush(*host);
    s_stats.roots += roots;

    pending.erase(pending.begin(), pending.begin() + i);
    if (!written.empty() && !pending.empty())
        pending.erase(std::remove_if(pending.begin(), pending.end(),
                                     [&written](const PendingCreation& entry) { return written.count(entry.id) != 0; }),
                      pending.end());
}

// Peer

void xrr_queue_row_flags(u16 id, u8 flags, const xr_string& scope_section, const XrrWeaponRecord* modes)
{
    xrr_queue_client_flags(id, flags, u8(~flags), modes);
    xrr_queue_scope_section(xrr_server_entity(id), scope_section);
}

namespace
{
    struct HeldState
    {
        u16           id;
        xr_vector<u8> payload;   // one ITEM_STATE body
    };
    enum class WaitsOn : u8 { Settle, Parent, Claim };
    struct ParkedEntry
    {
        u16            id;
        xr_vector<u16> ids;       // every row's, the root first
        xr_vector<u8>  bytes;     // u16 n_rows + rows
        xr_vector<u16> skipped;   // children that never land: released by the host, refused or failed here
        xr_vector<HeldState> states;   // replayed in arrival order once the entry lands
        u32            since_ms = 0;   // its first Wait: an entry is not tried while a level loads
        WaitsOn        waits_on = WaitsOn::Claim;
        u16            waits_id = u16(-1);   // the parent's id, or the id whose claim waits
    };
    // Not declared: peer_drop_pending logs what it drops, also at a rows cut and a boot abort.
    // The host sends a row once, so an entry ends only when it lands, with its root's
    // release, or when its root is refused here.
    xr_vector<ParkedEntry> s_parked;
    XrrParkWaitLog         s_parked_wait_log;

    bool holds(const xr_vector<u16>& ids, u16 id)
    {
        return std::find(ids.begin(), ids.end(), id) != ids.end();
    }

    u32 s_noop_lines = 0, s_drop_lines = 0;
    u32 s_lines_second = 0;

    bool line_budget(u32& lines)
    {
        const u32 second = Device.dwTimeGlobal / 1000;
        if (second != s_lines_second)
        {
            s_lines_second = second;
            s_noop_lines = s_drop_lines = 0;
        }
        return lines++ < 8;
    }

    // Landed: the entry's records exist and its held states apply. Ended: they never will.
    enum class Apply : u8 { Landed, Ended, Wait };

    bool read_rows(XrrReader& rd, xr_vector<XrrHostRow>& rows)
    {
        const u16 count = rd.r_u16();
        // A row is at least 8 bytes: a garbage count must not size the allocation.
        if (!count || count > rd.remaining() / 8) return false;
        rows.resize(count);
        for (XrrHostRow& row : rows)
            if (!xrr_host_row_read(rd, row)) return false;
        return true;
    }

    bool parked_holds(u16 id)
    {
        for (const ParkedEntry& entry : s_parked)
            if (holds(entry.ids, id) && !holds(entry.skipped, id)) return true;
        return false;
    }

    void discard_claimed(xr_vector<CSE_ALifeDynamicObject*>& claimed)
    {
        for (CSE_ALifeDynamicObject*& child : claimed)
            if (child) xrr_host_row_discard(child);
        claimed.clear();
    }

    // Item children, parent first, under an offline root: every one is claimed before
    // any registers, so a wait for one holds the whole entry. A child already held stays
    // as it is; one refused here is skipped for good. The id whose claim waits, or
    // u16(-1) once every child is claimed, kept or skipped.
    u16 claim_children(CALifeSimulator* alife, const xr_vector<XrrHostRow>& rows, xr_vector<u16>& skipped,
                       xr_set<u16>& kept, xr_vector<CSE_ALifeDynamicObject*>& claimed)
    {
        claimed.assign(rows.size(), nullptr);
        for (size_t i = 1; i < rows.size(); ++i)
        {
            if (holds(skipped, rows[i].id)) continue;
            if (xrr_server_entity(rows[i].id))
            {
                kept.insert(rows[i].id);
                continue;
            }
            CSE_ALifeDynamicObject* child = xrr_host_row_create(rows[i]);
            pcstr why = !child ? "unreadable"
                      : !kept.count(static_cast<u16>(child->ID_Parent)) ? "parent not registered"
                      : xrr_host_row_claim_id(alife, child);
            if (!why)
            {
                claimed[i] = child;
                kept.insert(rows[i].id);
                continue;
            }
            const bool waits = child && xrr_host_row_claim_waits(why);
            if (child) xrr_host_row_discard(child);
            if (waits)
            {
                discard_claimed(claimed);
                return rows[i].id;
            }
            if (line_budget(s_drop_lines))
                Msg("![xrRazom][creation] child row id=%u not registered — %s", u32(rows[i].id), why);
            skipped.push_back(rows[i].id);
        }
        return u16(-1);
    }

    // register_object attaches an inventory item to its parent's record, so parent first.
    void register_claimed(CALifeSimulator* alife, const xr_vector<XrrHostRow>& rows,
                          xr_vector<CSE_ALifeDynamicObject*>& claimed)
    {
        for (size_t i = 1; i < claimed.size(); ++i)
        {
            if (!claimed[i]) continue;
            xrr_host_row_register(alife, claimed[i]);
            xrr_host_row_store_blob(rows[i].id, rows[i].blob);
            xrr_queue_row_flags(rows[i].id, rows[i].flags, rows[i].scope_section);
        }
        claimed.clear();
    }

    // Vanilla's spawn into an online parent: one packet, never registered first and
    // onlined later (a parent going offline in between asserts on the unknown child).
    // Spawn_Write carries no update data, so the client's entity reads the record's ammo
    // in the normal-mode layout: re-encode it first. A blob's load() switches the mode itself.
    bool spawn_online(CALifeSimulator* alife, CSE_ALifeDynamicObject* row_entity)
    {
        if (row_entity->client_data.empty())
        {
            const XrrWeaponRecord record = xrr_read_weapon_record(row_entity);
            xrr_write_weapon_record_normal_layout(row_entity, record.primary_count, record.primary_type, record.gl_grenades);
        }
        NET_Packet packet;
        row_entity->Spawn_Write(packet, FALSE);
        xrr_host_row_discard(row_entity);
        u16 type;
        packet.r_begin(type);
        ClientID cid;
        cid.set(0xffff);
        return alife->server().Process_spawn(packet, cid) != nullptr;
    }

    // Process_spawn writes the client object's packet from the entity, so the held record
    // fields go onto it first. SE_DATA, the pin and ATTACHED land with the replay.
    void bake_held_states(const xr_vector<HeldState>& states, const xr_vector<CSE_ALifeDynamicObject*>& ents)
    {
        for (const HeldState& state : states)
        {
            const auto entity = std::find_if(ents.begin(), ents.end(), [&state](const CSE_ALifeDynamicObject* row_entity)
                                             { return row_entity && row_entity->ID == state.id; });
            if (entity == ents.end()) continue;
            XrrReader rd(state.payload.data(), state.payload.size());
            rd.r_u16();
            const u16 field_mask = rd.r_u16();
            PeerInventoryItem diff{};
            if (!rd.good() || !xrr_read_inv_fields(rd, field_mask, diff)) continue;
            XrrItemSnapshot snap = xrr_item_snapshot_of_se(*entity, /*with_se_data=*/false);
            xrr_merge_inv_fields(field_mask, diff, snap);
            snap.stated_mask = field_mask;
            snap.bake_into_cse(*entity);
        }
    }

    // Every row is claimed before the first spawn: a claim takes no id, and a wait for
    // one row holds the whole entry instead of dropping that child.
    Apply spawn_entry_online(CALifeSimulator* alife, const xr_vector<XrrHostRow>& rows, xr_vector<u16>& skipped,
                             const xr_vector<HeldState>& states, CSE_ALifeDynamicObject* root, u16 parent,
                             u16& waits_id)
    {
        const u16 id = static_cast<u16>(root->ID);
        const shared_str section = root->s_name;

        xr_vector<CSE_ALifeDynamicObject*> ents(rows.size(), nullptr);
        ents[0] = root;
        const auto discard_all = [&ents]
        {
            for (CSE_ALifeDynamicObject* entity : ents)
                if (entity) xrr_host_row_discard(entity);
        };
        for (size_t i = 0; i < rows.size(); ++i)
        {
            if (i) ents[i] = xrr_host_row_create(rows[i]);
            // A skipped child, and whatever it held.
            if (i && (holds(skipped, rows[i].id)
                      || (ents[i] && holds(skipped, static_cast<u16>(ents[i]->ID_Parent)))))
            {
                if (!holds(skipped, rows[i].id)) skipped.push_back(rows[i].id);
                if (ents[i]) xrr_host_row_discard(ents[i]);
                ents[i] = nullptr;
                continue;
            }
            pcstr why = !ents[i] ? "unreadable" : xrr_host_row_claim_id(alife, ents[i], /*spawns_online=*/true);
            if (!why) continue;
            if (ents[i] && xrr_host_row_claim_waits(why))
            {
                discard_all();
                waits_id = rows[i].id;
                return Apply::Wait;
            }
            if (!i)
            {
                Msg("![xrRazom][creation] id=%u sec=%s not taken — %s", u32(id), section.c_str(), why);
                discard_all();
                return Apply::Ended;
            }
            if (line_budget(s_drop_lines))
                Msg("![xrRazom][creation] child row id=%u of %u not spawned — %s",
                    u32(rows[i].id), u32(id), why);
            if (ents[i]) xrr_host_row_discard(ents[i]);
            ents[i] = nullptr;
            skipped.push_back(rows[i].id);
        }

        // Taken before anything re-encodes the records, which clears their grenade mode.
        xr_vector<XrrWeaponRecord> modes(ents.size());
        for (size_t i = 0; i < ents.size(); ++i)
            if (ents[i]) modes[i] = xrr_read_weapon_record(ents[i]);
        bake_held_states(states, ents);
        ents[0] = nullptr;
        if (!spawn_online(alife, root))
        {
            Msg("![xrRazom][creation] id=%u sec=%s spawn into online parent %u FAILED",
                u32(id), section.c_str(), u32(parent));
            discard_all();
            return Apply::Ended;
        }
        xrr_host_row_store_blob(id, rows[0].blob);
        xrr_queue_row_flags(id, rows[0].flags, rows[0].scope_section, &modes[0]);
        u32 children = 0;
        for (size_t i = 1; i < rows.size(); ++i)
        {
            CSE_ALifeDynamicObject* child = ents[i];
            ents[i] = nullptr;
            if (!child) continue;
            if (!spawn_online(alife, child))
            {
                if (line_budget(s_drop_lines))
                    Msg("![xrRazom][creation] child row id=%u of %u not spawned — spawn failed",
                        u32(rows[i].id), u32(id));
                skipped.push_back(rows[i].id);
                continue;
            }
            xrr_host_row_store_blob(rows[i].id, rows[i].blob);
            xrr_queue_row_flags(rows[i].id, rows[i].flags, rows[i].scope_section, &modes[i]);
            ++children;
        }
        Msg("[xrRazom][creation] created online: id=%u sec=%s into %u, %u children",
            u32(id), section.c_str(), u32(parent), children);
        return Apply::Landed;
    }

    // A peer loading a level holds every entry.
    bool world_ready()
    {
        return ai().get_alife() && g_pGameLevel && !Device.dwPrecacheFrame;
    }

    Apply apply_entry(ParkedEntry& entry)
    {
        CALifeSimulator* alife = const_cast<CALifeSimulator*>(ai().get_alife());
        const CALifeSimulator* ca = alife;
        xr_vector<u16>& skipped = entry.skipped;

        XrrReader rd(entry.bytes.data(), entry.bytes.size());
        xr_vector<XrrHostRow> rows;
        if (!read_rows(rd, rows)) return Apply::Ended;   // checked at receipt

        CSE_ALifeDynamicObject* root = xrr_host_row_create(rows[0]);
        if (!root)
        {
            Msg("![xrRazom][creation] row id=%u unreadable — dropped", u32(rows[0].id));
            return Apply::Ended;
        }
        // A light whose CObject is born before the settle stays dark all session. Items
        // land at once, so a fact naming one finds it.
        if (!smart_cast<CSE_ALifeItem*>(root) && !xrr::worldseed::peer_settled())
        {
            xrr_host_row_discard(root);
            entry.waits_on = WaitsOn::Settle;
            return Apply::Wait;
        }
        const u16 id = static_cast<u16>(root->ID);
        const shared_str section = root->s_name;
        const u16 parent_of_row = static_cast<u16>(root->ID_Parent);

        // The peer's own newer prediction, or a duplicate announcement: never overwritten.
        // A fixture's se_object state is still the host's; an item's may be the peer's newer one.
        if (CSE_Abstract* existing = xrr_server_entity(id))
        {
            if (existing->s_name == section)
            {
                if (!smart_cast<CSE_ALifeItem*>(existing))
                    xrr_host_row_store_blob(id, rows[0].blob);
                const u16 held_parent = existing->ID_Parent;
                xrr_host_row_discard(root);
                // A root already held may still lack the contents. Only an offline one
                // takes them as records.
                const auto* held = smart_cast<CSE_ALifeDynamicObject*>(ca->objects().object(id, true));
                xr_set<u16> kept;
                kept.insert(id);
                if (rows.size() > 1 && held && !held->m_bOnline)
                {
                    xr_vector<CSE_ALifeDynamicObject*> children;
                    entry.waits_id = claim_children(alife, rows, skipped, kept, children);
                    if (entry.waits_id != u16(-1))
                    {
                        entry.waits_on = WaitsOn::Claim;
                        return Apply::Wait;
                    }
                    register_claimed(alife, rows, children);
                }
                if (held_parent != parent_of_row)
                    Msg("![xrRazom][creation] id=%u sec=%s held under parent %u, the host's is %u",
                        u32(id), section.c_str(), u32(held_parent), u32(parent_of_row));
                else if (line_budget(s_noop_lines))
                    Msg("[xrRazom][creation] id=%u sec=%s already held — kept; %u of %u children held (%u skipped)",
                        u32(id), section.c_str(), u32(kept.size() - 1), u32(rows.size() - 1), u32(skipped.size()));
                return Apply::Landed;
            }
        }

        const u16 parent = static_cast<u16>(root->ID_Parent);
        CSE_ALifeDynamicObject* prec = parent != u16(-1) ? ca->objects().object(parent, true) : nullptr;
        if (parent != u16(-1) && !prec)
        {
            xrr_host_row_discard(root);
            if (parked_holds(parent))
            {
                entry.waits_on = WaitsOn::Parent;
                entry.waits_id = parent;
                return Apply::Wait;
            }
            if (line_budget(s_drop_lines))
                Msg("[xrRazom][creation] id=%u sec=%s dropped — parent %u not held here",
                    u32(id), section.c_str(), u32(parent));
            return Apply::Ended;
        }

        entry.waits_on = WaitsOn::Claim;
        if (prec && prec->m_bOnline)
            return spawn_entry_online(alife, rows, skipped, entry.states, root, parent, entry.waits_id);

        if (pcstr why = xrr_host_row_claim_id(alife, root))
        {
            xrr_host_row_discard(root);
            entry.waits_id = id;
            if (xrr_host_row_claim_waits(why)) return Apply::Wait;
            Msg("![xrRazom][creation] id=%u sec=%s not taken — %s", u32(id), section.c_str(), why);
            return Apply::Ended;
        }
        xr_set<u16> kept;
        kept.insert(id);
        xr_vector<CSE_ALifeDynamicObject*> children;
        entry.waits_id = claim_children(alife, rows, skipped, kept, children);
        if (entry.waits_id != u16(-1))
        {
            xrr_host_row_discard(root);
            return Apply::Wait;
        }

        xrr_host_row_register(alife, root);
        xrr_host_row_store_blob(id, rows[0].blob);
        xrr_queue_row_flags(id, rows[0].flags, rows[0].scope_section);
        if (parent == u16(-1) && !smart_cast<CSE_ALifeItem*>(root))
            xrr_world_rows_note_owned(id, section);
        register_claimed(alife, rows, children);
        Msg("[xrRazom][creation] created: id=%u sec=%s parent=%u, %u children (%u skipped)",
            u32(id), section.c_str(), u32(parent), u32(kept.size() - 1), u32(skipped.size()));
        return Apply::Landed;
    }
}

void xrr::creationrows::peer_handle(XrrReader& rd)
{
    const u16 entries = rd.r_u16();
    for (u16 entry_index = 0; entry_index < entries && rd.good(); ++entry_index)
    {
        const u8* start = rd.cursor;
        xr_vector<XrrHostRow> rows;
        if (!read_rows(rd, rows))
        {
            Msg("![xrRazom][creation] entry %u/%u malformed — the rest of the message dropped",
                u32(entry_index + 1), u32(entries));
            return;
        }
        ParkedEntry pe;
        pe.id = rows[0].id;
        for (const XrrHostRow& row : rows)
            pe.ids.push_back(row.id);
        pe.bytes.assign(start, rd.cursor);
        s_parked.push_back(std::move(pe));
    }
    peer_tick();
}

// Every entry: a duplicate announcement parks a second one for the same rows.
void xrr::creationrows::peer_forget(u16 id)
{
    const auto roots = std::remove_if(s_parked.begin(), s_parked.end(),
                                      [id](const ParkedEntry& entry) { return entry.id == id; });
    if (roots != s_parked.end())
    {
        Msg("[xrRazom][creation] id=%u released by the host before it landed — dropped", u32(id));
        s_parked.erase(roots, s_parked.end());
    }
    for (ParkedEntry& entry : s_parked)
    {
        if (!holds(entry.ids, id) || holds(entry.skipped, id)) continue;
        Msg("[xrRazom][creation] child id=%u of %u released by the host before it landed", u32(id), u32(entry.id));
        entry.skipped.push_back(id);
        // The id's next tenant must not take this one's state.
        entry.states.erase(std::remove_if(entry.states.begin(), entry.states.end(),
                                          [id](const HeldState& state) { return state.id == id; }),
                           entry.states.end());
    }
}

namespace
{
    // Only the spawn packet names a row's section, so the row is built to read it.
    shared_str row_section(const xr_vector<XrrHostRow>& rows, u16 id)
    {
        for (const XrrHostRow& row : rows)
        {
            if (row.id != id) continue;
            CSE_ALifeDynamicObject* row_entity = xrr_host_row_create(row);
            if (!row_entity) return shared_str();
            const shared_str section = row_entity->s_name;
            xrr_host_row_discard(row_entity);
            return section;
        }
        return shared_str();
    }

    // The entity at `id` is its row's own object and stays: with the root held here as
    // its row's section, the entry lands through "already held — kept", which leaves
    // every held entity as it is. A root not held lands through spawns that replace it.
    bool keeps_own_object(const ParkedEntry& entry, u16 id)
    {
        const CSE_Abstract* root = xrr_server_entity(entry.id);
        const CSE_Abstract* held = xrr_server_entity(id);
        if (!root || !held || xrr_release_in_flight(entry.id) || xrr_release_in_flight(id)) return false;
        XrrReader rd(entry.bytes.data(), entry.bytes.size());
        xr_vector<XrrHostRow> rows;
        if (!read_rows(rd, rows) || root->s_name != row_section(rows, entry.id)) return false;
        return id == entry.id || held->s_name == row_section(rows, id);
    }

    u16 state_mask(const xr_vector<u8>& payload)
    {
        XrrReader rd(payload.data(), payload.size());
        rd.r_u16();
        return rd.r_u16();
    }
}

bool xrr::creationrows::peer_hold_item_state(u16 id, const u8* payload, size_t size)
{
    for (ParkedEntry& entry : s_parked)
    {
        if (!holds(entry.ids, id) || holds(entry.skipped, id)) continue;
        const auto for_id = [id](const HeldState& state) { return state.id == id; };
        if (keeps_own_object(entry, id))
        {
            // The id's earlier held states go first, so the caller's newer one lands last.
            xr_vector<HeldState> earlier;
            std::copy_if(entry.states.begin(), entry.states.end(), std::back_inserter(earlier), for_id);
            entry.states.erase(std::remove_if(entry.states.begin(), entry.states.end(), for_id), entry.states.end());
            for (const HeldState& state : earlier)
            {
                XrrReader rd(state.payload.data(), state.payload.size());
                xrr_handle_item_state(rd);
            }
            return false;
        }
        // A later state carrying all of an earlier one's fields overwrites them, except
        // SE_DATA: its keys merge into the record, so a key only the earlier one has
        // would survive. A merged payload would not round-trip: a pin routes alone.
        HeldState held{ id, {} };
        held.payload.assign(payload, payload + size);
        const u16 mask = state_mask(held.payload);
        entry.states.erase(std::remove_if(entry.states.begin(), entry.states.end(),
                                          [&for_id, mask](const HeldState& state)
                                          {
                                              const u16 earlier = state_mask(state.payload);
                                              return for_id(state) && !(earlier & INV_F_SE_DATA) && !(earlier & ~mask);
                                          }),
                           entry.states.end());
        entry.states.push_back(std::move(held));
        return true;
    }
    return false;
}

void xrr::creationrows::peer_drop_pending()
{
    if (!s_parked.empty())
        Msg("[xrRazom][creation] dropping %u parked entries", u32(s_parked.size()));
    s_parked.clear();
}

void xrr::creationrows::peer_tick()
{
    if (s_parked.empty() || !world_ready()) return;
    // In arrival order: a parent's entry is applied before its child's.
    for (size_t i = 0; i < s_parked.size();)
    {
        const Apply outcome = apply_entry(s_parked[i]);
        if (outcome == Apply::Wait)
        {
            if (!s_parked[i].since_ms) s_parked[i].since_ms = Device.dwTimeGlobal;
            ++i;
            continue;
        }
        // The entry leaves first: a held state then finds the record, not the park.
        const ParkedEntry entry = std::move(s_parked[i]);
        s_parked.erase(s_parked.begin() + i);
        if (outcome == Apply::Ended)
        {
            if (!entry.states.empty() && line_budget(s_drop_lines))
                Msg("[xrRazom][creation] id=%u never landed — %u held states discarded",
                    u32(entry.id), u32(entry.states.size()));
            continue;
        }
        for (const HeldState& state : entry.states)
        {
            if (holds(entry.skipped, state.id)) continue;
            XrrReader rd(state.payload.data(), state.payload.size());
            xrr_handle_item_state(rd);
        }
    }
    // Entries wait in arrival order, so the front has waited longest.
    if (s_parked.empty() || !s_parked.front().since_ms || !s_parked_wait_log.due(s_parked.front().since_ms)) return;
    const ParkedEntry& oldest = s_parked.front();
    string256 cause;
    switch (oldest.waits_on)
    {
    case WaitsOn::Settle: xr_strcpy(cause, "the settle"); break;
    case WaitsOn::Parent: xr_sprintf(cause, "the row of its parent id=%u", u32(oldest.waits_id)); break;
    case WaitsOn::Claim:  xrr_claim_wait_cause(oldest.waits_id, cause); break;
    }
    XrrReader rd(oldest.bytes.data(), oldest.bytes.size());
    xr_vector<XrrHostRow> rows;
    const shared_str section = read_rows(rd, rows) ? row_section(rows, oldest.id) : shared_str();
    Msg("![xrRazom][creation] id=%u sec=%s still waiting after %u s on %s (%u entries waiting)",
        u32(oldest.id), section.size() ? section.c_str() : "?", (Device.dwTimeGlobal - oldest.since_ms) / 1000,
        cause, u32(s_parked.size()));
}

bool xrr::creationrows::peer_parked(u16 id)
{
    return parked_holds(id);
}
