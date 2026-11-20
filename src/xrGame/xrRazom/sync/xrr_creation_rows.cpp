#include "stdafx.h"
#include "xrr_creation_rows.h"
#include "xrr_host_row.h"
#include "xrr_world_rows.h"
#include "xrr_world_seed.h"
#include "xrr_item_facts.h"
#include "xrr_item_facts_host.h"
#include "xrr_entity_release.h"
#include "xrr_item_facts_peer.h"
#include "xrr_online_bulk.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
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

    XrrNetManager* host_session()
    {
        XrrHost* host = xrr_host();
        return host ? &host->net : nullptr;
    }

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

        void flush(XrrNetManager* mgr)
        {
            if (!entries) return;
            XrrWriter writer;
            writer.w_u16(XRR_FIXTURE_DELTA);
            writer.w_u16(entries);
            writer.buf.insert(writer.buf.end(), body.buf.begin(), body.buf.end());
            // A peer not yet cut gets these in its cut.
            mgr->send_rpc_world(XrrMsgType::WORLD_FIXTURE, writer.buf);
            body.buf.clear();
            entries = 0;
        }
    };

    void send_single(XrrNetManager* mgr, const XrrWriter& entry, u32 exclude_conn)
    {
        XrrWriter writer;
        writer.w_u16(XRR_FIXTURE_DELTA);
        writer.w_u16(1);
        writer.buf.insert(writer.buf.end(), entry.buf.begin(), entry.buf.end());
        const HSteamNetConnection skip = exclude_conn ? static_cast<HSteamNetConnection>(exclude_conn)
                                                      : k_HSteamNetConnection_Invalid;
        mgr->send_rpc_world(XrrMsgType::WORLD_FIXTURE, writer.buf, skip);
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

    XrrNetManager* mgr = host_session();
    if (!mgr || !mgr->has_active_peers()) return;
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

    XrrNetManager* mgr = host_session();
    const CALifeSimulator* alife = ai().get_alife();
    if (!mgr || !mgr->has_active_peers() || !alife || !g_pGameLevel)
    {
        pending.clear();
        return;
    }
    // A peer between connect and its cut gets these in the cut.
    if (mgr->ready_conns(k_HSteamNetConnection_Invalid, XrrReach::World).empty())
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
            send_single(mgr, entry, exclude_conn);
        else
        {
            if (batch.body.buf.size() + entry.buf.size() > BATCH_BYTES)
                batch.flush(mgr);
            batch.body.buf.insert(batch.body.buf.end(), entry.buf.begin(), entry.buf.end());
            ++batch.entries;
        }
        ++roots;
        s_stats.rows  += rows;
        s_stats.bytes += u32(entry.buf.size());
    }
    batch.flush(mgr);
    s_stats.roots += roots;

    pending.erase(pending.begin(), pending.begin() + i);
    if (!written.empty() && !pending.empty())
        pending.erase(std::remove_if(pending.begin(), pending.end(),
                                     [&written](const PendingCreation& entry) { return written.count(entry.id) != 0; }),
                      pending.end());
}

// Peer

namespace
{
    struct ParkedEntry
    {
        u16            id;
        xr_vector<u16> ids;     // every row's, the root first
        xr_vector<u8>  bytes;   // u16 n_rows + rows + flags
        u32           since_ms;
        u32           since_frame;
    };
    // Not declared: peer_drop_pending logs what it drops, also at a rows cut and a boot abort.
    xr_vector<ParkedEntry> s_parked;

    // An entry still waiting after both is lost for good: its id stays held here.
    // The frames keep one long frame from using up the wait.
    constexpr u32 PARK_MS     = 10000;
    constexpr u32 PARK_FRAMES = 120;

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

    // Settle: a fixture waits out the post-load settle; its wait clock does not run.
    enum class Apply : u8 { Done, Wait, Settle };

    bool read_rows(XrrReader& rd, xr_vector<XrrHostRow>& rows, xr_vector<u8>& flags)
    {
        const u16 count = rd.r_u16();
        // A row is at least 7 bytes: a garbage count must not size the allocation.
        if (!count || count > rd.remaining() / 7) return false;
        rows.resize(count);
        for (XrrHostRow& row : rows)
            if (!xrr_host_row_read(rd, row)) return false;
        flags.resize(count);
        for (u8& flag : flags)
            flag = rd.r_u8();
        return rd.good();
    }

    // The client-only state a row's CSE cannot hold, applied once the copy is online.
    // Replaces, never merges: a recycled id must not inherit the last tenant's bits.
    void queue_row_flags(u16 id, u8 flags)
    {
        xrr_queue_client_flags(id, flags, u8(~flags));
    }

    bool parked_holds(u16 id)
    {
        for (const ParkedEntry& entry : s_parked)
            if (std::find(entry.ids.begin(), entry.ids.end(), id) != entry.ids.end()) return true;
        return false;
    }

    // Item children, parent first, under an offline root this peer holds; register_object
    // attaches an inventory item to its parent's record. A child already held stays as it is.
    u32 register_children(CALifeSimulator* alife, const xr_vector<XrrHostRow>& rows,
                          const xr_vector<u8>& flags, xr_set<u16>& kept)
    {
        u32 dropped = 0;
        for (size_t i = 1; i < rows.size(); ++i)
        {
            if (xrr_server_entity(rows[i].id))
            {
                kept.insert(rows[i].id);
                continue;
            }
            CSE_ALifeDynamicObject* child = xrr_host_row_create(rows[i]);
            pcstr why = !child ? "unreadable"
                      : !kept.count(static_cast<u16>(child->ID_Parent)) ? "parent not registered"
                      : xrr_host_row_claim_id(alife, child);
            if (why)
            {
                if (line_budget(s_drop_lines))
                    Msg("![xrRazom][creation] child row id=%u %s not registered — %s",
                        u32(rows[i].id), child ? child->s_name.c_str() : "?", why);
                if (child) xrr_host_row_discard(child);
                ++dropped;
                continue;
            }
            xrr_host_row_register(alife, child);
            kept.insert(static_cast<u16>(child->ID));
            xrr_host_row_store_blob(static_cast<u16>(child->ID), rows[i].blob);
            queue_row_flags(rows[i].id, flags[i]);
        }
        return dropped;
    }

    // Vanilla's spawn into an online parent: one packet, never registered first and
    // onlined later (a parent going offline in between asserts on the unknown child).
    bool spawn_online(CALifeSimulator* alife, CSE_ALifeDynamicObject* row_entity)
    {
        NET_Packet packet;
        row_entity->Spawn_Write(packet, FALSE);
        xrr_host_row_discard(row_entity);
        u16 type;
        packet.r_begin(type);
        ClientID cid;
        cid.set(0xffff);
        return alife->server().Process_spawn(packet, cid) != nullptr;
    }

    // Every row is claimed before the first spawn: a claim takes no id, and a wait for
    // one row holds the whole entry instead of dropping that child.
    Apply spawn_entry_online(CALifeSimulator* alife, const xr_vector<XrrHostRow>& rows,
                             const xr_vector<u8>& flags, CSE_ALifeDynamicObject* root, u16 parent)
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
            pcstr why = !ents[i] ? "unreadable" : xrr_host_row_claim_id(alife, ents[i], /*spawns_online=*/true);
            if (!why) continue;
            if (ents[i] && xrr_host_row_claim_waits(why))
            {
                discard_all();
                return Apply::Wait;
            }
            if (!i)
            {
                Msg("![xrRazom][creation] id=%u sec=%s not taken — %s", u32(id), section.c_str(), why);
                discard_all();
                return Apply::Done;
            }
            if (line_budget(s_drop_lines))
                Msg("![xrRazom][creation] child row id=%u of %u not spawned — %s",
                    u32(rows[i].id), u32(id), why);
            if (ents[i]) xrr_host_row_discard(ents[i]);
            ents[i] = nullptr;
        }

        ents[0] = nullptr;
        if (!spawn_online(alife, root))
        {
            Msg("![xrRazom][creation] id=%u sec=%s spawn into online parent %u FAILED",
                u32(id), section.c_str(), u32(parent));
            discard_all();
            return Apply::Done;
        }
        xrr_host_row_store_blob(id, rows[0].blob);
        queue_row_flags(id, flags[0]);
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
                continue;
            }
            xrr_host_row_store_blob(rows[i].id, rows[i].blob);
            queue_row_flags(rows[i].id, flags[i]);
            ++children;
        }
        Msg("[xrRazom][creation] created online: id=%u sec=%s into %u, %u children",
            u32(id), section.c_str(), u32(parent), children);
        return Apply::Done;
    }

    // A peer loading a level holds every entry, and their wait clocks with them.
    bool world_ready()
    {
        return ai().get_alife() && g_pGameLevel && !Device.dwPrecacheFrame;
    }

    Apply apply_entry(const xr_vector<u8>& bytes)
    {
        CALifeSimulator* alife = const_cast<CALifeSimulator*>(ai().get_alife());
        const CALifeSimulator* ca = alife;

        XrrReader rd(bytes.data(), bytes.size());
        xr_vector<XrrHostRow> rows;
        xr_vector<u8> flags;
        if (!read_rows(rd, rows, flags)) return Apply::Done;   // checked at receipt

        CSE_ALifeDynamicObject* root = xrr_host_row_create(rows[0]);
        if (!root)
        {
            Msg("![xrRazom][creation] row id=%u unreadable — dropped", u32(rows[0].id));
            return Apply::Done;
        }
        // A light whose CObject is born before the settle stays dark all session. Items
        // land at once, so a fact naming one finds it.
        if (!smart_cast<CSE_ALifeItem*>(root) && !xrr::worldseed::peer_settled())
        {
            xrr_host_row_discard(root);
            return Apply::Settle;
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
                u32 dropped = 0;
                xr_set<u16> kept;
                kept.insert(id);
                if (rows.size() > 1 && held && !held->m_bOnline)
                    dropped = register_children(alife, rows, flags, kept);
                if (held_parent != parent_of_row)
                    Msg("![xrRazom][creation] id=%u sec=%s held under parent %u, the host's is %u",
                        u32(id), section.c_str(), u32(held_parent), u32(parent_of_row));
                else if (line_budget(s_noop_lines))
                    Msg("[xrRazom][creation] id=%u sec=%s already held — kept; %u of %u children held (%u dropped)",
                        u32(id), section.c_str(), u32(kept.size() - 1), u32(rows.size() - 1), dropped);
                return Apply::Done;
            }
        }

        const u16 parent = static_cast<u16>(root->ID_Parent);
        CSE_ALifeDynamicObject* prec = parent != u16(-1) ? ca->objects().object(parent, true) : nullptr;
        if (parent != u16(-1) && !prec)
        {
            xrr_host_row_discard(root);
            if (parked_holds(parent))
                return xrr::worldseed::peer_settled() ? Apply::Wait : Apply::Settle;
            if (line_budget(s_drop_lines))
                Msg("[xrRazom][creation] id=%u sec=%s dropped — parent %u not held here",
                    u32(id), section.c_str(), u32(parent));
            return Apply::Done;
        }

        if (prec && prec->m_bOnline)
            return spawn_entry_online(alife, rows, flags, root, parent);

        if (pcstr why = xrr_host_row_claim_id(alife, root))
        {
            xrr_host_row_discard(root);
            if (xrr_host_row_claim_waits(why)) return Apply::Wait;
            Msg("![xrRazom][creation] id=%u sec=%s not taken — %s", u32(id), section.c_str(), why);
            return Apply::Done;
        }

        xrr_host_row_register(alife, root);
        xrr_host_row_store_blob(id, rows[0].blob);
        queue_row_flags(id, flags[0]);
        if (parent == u16(-1) && !smart_cast<CSE_ALifeItem*>(root))
            xrr_world_rows_note_owned(id, section);
        xr_set<u16> kept;
        kept.insert(id);
        const u32 dropped = register_children(alife, rows, flags, kept);
        Msg("[xrRazom][creation] created: id=%u sec=%s parent=%u, %u children (%u dropped)",
            u32(id), section.c_str(), u32(parent), u32(kept.size() - 1), dropped);
        return Apply::Done;
    }
}

void xrr::creationrows::peer_handle(XrrReader& rd)
{
    const u16 entries = rd.r_u16();
    for (u16 entry_index = 0; entry_index < entries && rd.good(); ++entry_index)
    {
        const u8* start = rd.cursor;
        xr_vector<XrrHostRow> rows;
        xr_vector<u8> flags;
        if (!read_rows(rd, rows, flags))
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
        pe.since_ms    = 0;
        pe.since_frame = 0;
        s_parked.push_back(std::move(pe));
    }
    peer_tick();
}

void xrr::creationrows::peer_forget(u16 id)
{
    for (auto it = s_parked.begin(); it != s_parked.end(); ++it)
    {
        if (it->id != id) continue;
        Msg("[xrRazom][creation] id=%u released by the host before it landed — dropped", u32(id));
        s_parked.erase(it);
        return;
    }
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
    const u32 now = Device.dwTimeGlobal;
    // In arrival order: a parent's entry is applied before its child's.
    for (size_t i = 0; i < s_parked.size();)
    {
        ParkedEntry& pe = s_parked[i];
        const Apply outcome = apply_entry(pe.bytes);
        if (outcome == Apply::Done)
        {
            s_parked.erase(s_parked.begin() + i);
            continue;
        }
        if (outcome == Apply::Settle) { ++i; continue; }
        if (!pe.since_ms)
        {
            pe.since_ms    = now;
            pe.since_frame = Device.dwFrame;
        }
        if (now - pe.since_ms > PARK_MS && Device.dwFrame - pe.since_frame > PARK_FRAMES)
        {
            Msg("![xrRazom][creation] id=%u still waiting after %u ms, %u frames — dropped",
                u32(pe.id), now - pe.since_ms, Device.dwFrame - pe.since_frame);
            s_parked.erase(s_parked.begin() + i);
            continue;
        }
        ++i;
    }
}

bool xrr::creationrows::peer_parked(u16 id)
{
    return parked_holds(id);
}
