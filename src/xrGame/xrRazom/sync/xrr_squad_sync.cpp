#include "stdafx.h"
#include "pch_script.h"
#include "xrr_squad_sync.h"
#include "xrr_pda_sync.h"
#include "xrr_relation_sync.h"
#include "xrr_join_chunk.h"
#include "xrr_entity_release.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_lifetime.h"
#include "script_engine.h"
#include "Level.h"
#include "map_manager.h"
#include "map_location.h"
#include "ai_space.h"
#include "ai_object_location.h"
#include "game_graph.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "Actor.h"
#include "Inventory.h"
#include "inventory_item.h"
#include "character_info.h"
#include "specific_character.h"
#include "relation_registry.h"
#include "string_table.h"
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <string>

// Wire: SQUAD_REGISTRY (reliable) = u8 sub, u16 count x SquadEntry;
// JOIN_SQUAD_REGISTRY (first join only) = u16 count x UPSERT entries.
// An UPSERT ends with u8 n x u16 member srv ids.

namespace XrrSquadSync
{
namespace
{
    constexpr u8 SUB_UPSERT = 1;
    constexpr u8 SUB_MOVE   = 2;
    constexpr u8 SUB_REMOVE = 3;

    constexpr u32   SCAN_INTERVAL_MS   = 2000;  // a-life movement granularity
    constexpr u32   RENDER_INTERVAL_MS = 500;
    constexpr float MOVE_THRESHOLD_SQ  = 100.f; // 10 m — below map-icon resolution

    constexpr pcstr BEACON_SECTION = "xrr_squad_beacon";

    constexpr const char* FACTION_NAMES[] = {
        "stalker",  "bandit",   "csky",     "army",
        "freedom",  "dolg",     "ecolog",   "killer",
        "monolith", "greh",     "renegade", "isg",
        "zombied",  "monster",
    };

    pcstr faction_id_to_name(u8 fac_id)
    {
        if (fac_id < 1 || fac_id > sizeof(FACTION_NAMES) / sizeof(FACTION_NAMES[0])) return "stalker";
        return FACTION_NAMES[fac_id - 1];
    }

    u8 faction_name_to_id(pcstr name)
    {
        if (!name) return 0;
        for (u8 i = 0; i < sizeof(FACTION_NAMES) / sizeof(FACTION_NAMES[0]); ++i)
            if (std::strcmp(name, FACTION_NAMES[i]) == 0) return static_cast<u8>(i + 1);
        return 0;
    }

    struct WarfareSpotEntry { const char* spot; const char* fac; };
    constexpr WarfareSpotEntry WARFARE_SPOTS[] = {
        { "warfare_stalker_spot",  "stalker"  },
        { "warfare_bandit_spot",   "bandit"   },
        { "warfare_csky_spot",     "csky"     },
        { "warfare_army_spot",     "army"     },
        { "warfare_freedom_spot",  "freedom"  },
        { "warfare_duty_spot",     "dolg"     },
        { "warfare_ecolog_spot",   "ecolog"   },
        { "warfare_killer_spot",   "killer"   },
        { "warfare_monolith_spot", "monolith" },
        { "warfare_renegade_spot", "renegade" },
        { "warfare_greh_spot",     "greh"     },
        { "warfare_isg_spot",      "isg"      },
        { "warfare_zombied_spot",  "zombied"  },
    };

    pcstr spot_for_faction(pcstr fac)
    {
        if (!fac) return "warfare_stalker_spot";
        for (const auto& entry : WARFARE_SPOTS)
            if (std::strcmp(entry.fac, fac) == 0) return entry.spot;
        return "warfare_stalker_spot";
    }

    bool valid_gvid(u16 gvid)
    {
        return ai().get_game_graph() && gvid < ai().game_graph().header().vertex_count();
    }

    u32 level_id_of(u16 gvid)
    {
        return ai().game_graph().vertex(gvid)->level_id();
    }

    pcstr strip_actor_prefix(pcstr comm)
    {
        if (!comm) return "stalker";
        constexpr const char* PREFIX = "actor_";
        constexpr size_t PLEN = 6;
        if (std::strncmp(comm, PREFIX, PLEN) == 0 && comm[PLEN] != '\0') return comm + PLEN;
        return comm;
    }

    bool factions_enemy_of(pcstr first, pcstr second)
    {
        return first && second && std::strcmp(first, second) != 0 && xrr_factions_enemies(first, second);
    }

    // Plus warfare's same-faction shortcut.
    bool factions_friend_of(pcstr first, pcstr second)
    {
        if (!first || !second || std::strcmp(first, "none") == 0 || std::strcmp(second, "none") == 0) return false;
        return std::strcmp(first, second) == 0 || xrr_factions_friends(first, second);
    }

    // Vanilla sim_squad_scripted:show() tiers: 2 = own faction, 3 = non-enemy, 0 = none.
    u8 actor_pda_tier()
    {
        CActor* actor = Actor();
        if (!actor) return 0;
        CInventoryItem* pda = actor->inventory().ItemFromSlot(PDA_SLOT);
        if (!pda) return 0;
        pcstr sec = pda->object().cNameSect().c_str();
        if (!sec) return 0;
        if (std::strcmp(sec, "device_pda_2") == 0) return 2;
        if (std::strcmp(sec, "device_pda_3") == 0) return 3;
        return 0;
    }

    // HOST

    struct HostSquad
    {
        u32     comm_srv;
        u8      fac_id;
        u16     gvid;
        Fvector pos;
        bool    warfare;      // registered_with_warfare → peer uses campaign-map render
        u32     upsert_tick;  // scan tick of last appearance / comm / fac / warfare / member change
        u32     move_tick;    // scan tick of last gvid / pos change
        u32     members_crc;
        xr_vector<u16> members;
    };

    struct Tombstone { u32 squad; u32 tick; };

    // The scan keeps only a hash of the members, so a pass allocates nothing per squad.
    struct CurSquad { u32 squad; u32 comm; u8 fac; u16 gvid; Fvector pos; bool warfare; u32 members_crc; };

    // Paired with the peer's registry, which survives its LOAD_LEVEL: the catch-up
    // diffs against this, so a host save load keeps it too.
    struct HostSquadSessionState
    {
        std::unordered_map<u32, HostSquad> squads;      // squad_srv → last-sent state
        xr_vector<Tombstone>               removed;     // REMOVEs kept for catch-up
        std::unordered_map<u64, u32>       peer_tick;   // netid → registry tick delivered
        u32                                tick = 0;
        u32                                last_scan_ms = 0;

        // The registry runs to tens of thousands of entries, so the periodic scan walks
        // a chunk per frame. xr_map order lets the lower_bound cursor survive churn.
        xr_vector<CurSquad> partial;
        ALife::_OBJECT_ID   scan_cursor = 0;
        bool                pass_active = false;
    };
    XrrPerSession<HostSquadSessionState> s_host_session;

    constexpr u32 MAX_WIRE_MEMBERS = 255;

    void read_members(u32 squad_id, xr_vector<u16>& out)
    {
        out.clear();
        CSE_Abstract* cse = ai().alife().objects().object(static_cast<ALife::_OBJECT_ID>(squad_id), true);
        auto* squad = smart_cast<CSE_ALifeOnlineOfflineGroup*>(cse);
        if (!squad) return;
        for (const auto& mkv : squad->squad_members())
        {
            if (out.size() == MAX_WIRE_MEMBERS) break;
            out.push_back(static_cast<u16>(mkv.first));
        }
    }

    // Warfare registration is Lua-only state: one bulk read per scan pass.
    void read_warfare_squad_set(std::unordered_set<u32>& out)
    {
        out.clear();
        lua_State* L = ai().script_engine().lua();
        if (!L) return;
        if (!xrr_lua_collect_table(L, "xrr_collect_warfare_squads", "SQD warfare-set"))
            return;
        int idx = 1;
        lua_rawgeti(L, -1, idx++);
        const int count = static_cast<int>(lua_tointeger(L, -1));
        lua_pop(L, 1);
        for (int i = 0; i < count; ++i)
        {
            lua_rawgeti(L, -1, idx++);
            out.insert(static_cast<u32>(lua_tointeger(L, -1)));
            lua_pop(L, 1);
        }
        lua_pop(L, 1);   // the collector's table
    }

    std::unordered_set<u32> s_warfare_ids;

    // Needs a current s_warfare_ids. Monster/zombied squads are skipped: vanilla
    // shows them only on the debug HUD.
    bool classify_squad(CSE_ALifeDynamicObject* se, CurSquad& out)
    {
        if (!se) return false;
        auto* squad = smart_cast<CSE_ALifeOnlineOfflineGroup*>(se);
        if (!squad) return false;
        if (squad->npc_count() == 0) return false;

        pcstr fac_name = nullptr;
        for (const auto& mkv : squad->squad_members())
        {
            if (auto* member = smart_cast<CSE_ALifeTraderAbstract*>(mkv.second->base()))
            {
                pcstr community = member->CommunityName();
                if (community && *community) { fac_name = community; break; }
            }
        }
        if (!fac_name) return false;
        if (std::strcmp(fac_name, "monster") == 0 || std::strcmp(fac_name, "zombied") == 0) return false;
        const u8 fac_id = faction_name_to_id(fac_name);
        if (fac_id == 0) return false;

        // Anchored on the commander like vanilla's spot; the squad SE while there is none.
        const u16 comm = static_cast<u16>(squad->commander_id());
        CSE_ALifeDynamicObject* anchor = se;
        if (CSE_Abstract* cse = ai().alife().objects().object(comm, true))
            if (auto* cdyn = smart_cast<CSE_ALifeDynamicObject*>(cse))
                anchor = cdyn;
        if (!valid_gvid(anchor->m_tGraphID)) return false;

        u32 members_crc = 0;
        for (const auto& mkv : squad->squad_members())
        {
            const u16 mid = static_cast<u16>(mkv.first);
            members_crc = crc32(&mid, sizeof(mid), members_crc);
        }

        out.members_crc = members_crc;
        out.squad   = static_cast<u32>(squad->ID);
        out.comm    = static_cast<u32>(comm);
        out.fac     = fac_id;
        out.gvid    = anchor->m_tGraphID;
        out.pos     = anchor->o_Position;
        out.warfare = s_warfare_ids.count(out.squad) != 0;
        return true;
    }

    // Join path only: one full walk keeps the catch-up diff exact.
    void collect(xr_vector<CurSquad>& out)
    {
        out.clear();
        if (!ai().get_alife()) return;
        read_warfare_squad_set(s_warfare_ids);
        for (const auto& kv : ai().alife().objects().objects())
        {
            CurSquad cs;
            if (classify_squad(kv.second, cs))
                out.push_back(cs);
        }
    }

    void begin_pass()
    {
        HostSquadSessionState& host_state = *s_host_session;
        read_warfare_squad_set(s_warfare_ids);
        host_state.partial.clear();
        host_state.scan_cursor = 0;
        host_state.pass_active = true;
    }

    // Returns true when the pass just completed (partial is the snapshot).
    bool collect_chunk()
    {
        HostSquadSessionState& host_state = *s_host_session;
        const auto& objects = ai().alife().objects().objects();
        const u32 object_count = static_cast<u32>(objects.size());
        u32 chunk = object_count / 64 + 1;      // full pass in <64 frames (~1 s)
        if (chunk < 256) chunk = 256;           // small registries: finish fast

        auto it = objects.lower_bound(host_state.scan_cursor);
        for (; it != objects.end() && chunk > 0; ++it, --chunk)
        {
            CurSquad cs;
            if (classify_squad(it->second, cs))
                host_state.partial.push_back(cs);
        }
        if (it == objects.end())
        {
            host_state.pass_active = false;
            return true;
        }
        host_state.scan_cursor = it->first;
        return false;
    }

    constexpr u8 UPF_WARFARE = 0x01;

    struct SquadEntry
    {
        u32     squad{ 0 };
        u32     comm{ 0 };
        u8      fac{ 0 };
        u16     gvid{ 0 };
        Fvector pos{ 0.f, 0.f, 0.f };
        bool    warfare{ false };
        xr_vector<u16> members;

        void write_upsert(XrrWriter& writer) const
        {
            writer.w_u32(squad);
            writer.w_u32(comm);
            writer.w_u8(fac);
            writer.w_u16(gvid);
            writer.w_vec3(pos);
            writer.w_u8(warfare ? UPF_WARFARE : 0);
            writer.w_u8(static_cast<u8>(members.size()));
            for (u16 member : members)
                writer.w_u16(member);
        }
        bool read_upsert(XrrReader& rd)
        {
            squad   = rd.r_u32();
            comm    = rd.r_u32();
            fac     = rd.r_u8();
            gvid    = rd.r_u16();
            pos     = rd.r_vec3();
            warfare = (rd.r_u8() & UPF_WARFARE) != 0;
            const u8 count = rd.r_u8();
            members.clear();
            for (u8 i = 0; i < count && rd.good(); ++i)
                members.push_back(rd.r_u16());
            return rd.good();
        }

        // Straight from HostSquad: a MOVE never needs the member list copied.
        static void write_move(XrrWriter& writer, u32 squad_id, const HostSquad& host_squad)
        {
            writer.w_u32(squad_id);
            writer.w_u16(host_squad.gvid);
            writer.w_vec3(host_squad.pos);
        }
        bool read_move(XrrReader& rd)
        {
            squad = rd.r_u32();
            gvid  = rd.r_u16();
            pos   = rd.r_vec3();
            return rd.good();
        }

        static SquadEntry of(u32 squad_id, const HostSquad& host_squad)
        {
            SquadEntry entry;
            entry.squad   = squad_id;
            entry.comm    = host_squad.comm_srv;
            entry.fac     = host_squad.fac_id;
            entry.gvid    = host_squad.gvid;
            entry.pos     = host_squad.pos;
            entry.warfare = host_squad.warfare;
            entry.members = host_squad.members;
            return entry;
        }
    };

    void send_delta_batch(XrrHost& host, u8 sub, u16 count, const XrrWriter& body,
                          HSteamNetConnection conn = k_HSteamNetConnection_Invalid)
    {
        if (count == 0) return;
        XrrWriter writer;
        writer.w_u8(sub);
        writer.w_u16(count);
        writer.buf.insert(writer.buf.end(), body.buf.begin(), body.buf.end());
        if (conn == k_HSteamNetConnection_Invalid)
            host.net.send_rpc_all(XrrMsgType::SQUAD_REGISTRY, writer.buf);
        else
            XrrRpcDispatcher::send_reliable(conn, XrrMsgType::SQUAD_REGISTRY, writer.buf);
    }

    void prune_tombstones()
    {
        HostSquadSessionState& host_state = *s_host_session;
        if (host_state.removed.empty() || host_state.peer_tick.empty()) return;
        u32 min_tick = u32(-1);
        for (const auto& kv : host_state.peer_tick)
            if (kv.second < min_tick) min_tick = kv.second;
        host_state.removed.erase(
            std::remove_if(host_state.removed.begin(), host_state.removed.end(),
                           [min_tick](const Tombstone& tombstone) { return tombstone.tick <= min_tick; }),
            host_state.removed.end());
    }

    void diff_and_broadcast(XrrHost& host, const xr_vector<CurSquad>& cur)
    {
        HostSquadSessionState& host_state = *s_host_session;
        const u32 tick = ++host_state.tick;

        XrrWriter upserts; u16 n_upsert = 0;
        XrrWriter moves;   u16 n_move   = 0;
        XrrWriter removes; u16 n_remove = 0;

        static std::unordered_map<u32, bool> seen;
        seen.clear();

        for (const CurSquad& current : cur)
        {
            seen[current.squad] = true;
            auto it = host_state.squads.find(current.squad);
            if (it == host_state.squads.end())
            {
                HostSquad entry{ current.comm, current.fac, current.gvid, current.pos, current.warfare,
                                 tick, tick, current.members_crc, {} };
                read_members(current.squad, entry.members);
                SquadEntry::of(current.squad, entry).write_upsert(upserts); ++n_upsert;
                host_state.squads.emplace(current.squad, std::move(entry));
                continue;
            }

            HostSquad& entry = it->second;
            const bool members_changed  = entry.members_crc != current.members_crc;
            const bool identity_changed = (entry.comm_srv != current.comm) || (entry.fac_id != current.fac)
                                       || (entry.warfare != current.warfare) || members_changed;
            const bool moved = (entry.gvid != current.gvid)
                            || (entry.pos.distance_to_sqr(current.pos) > MOVE_THRESHOLD_SQ);
            if (!identity_changed && !moved) continue;

            entry.comm_srv = current.comm; entry.fac_id = current.fac;
            entry.gvid = current.gvid; entry.pos = current.pos;
            entry.warfare = current.warfare;
            if (members_changed)
            {
                entry.members_crc = current.members_crc;
                read_members(current.squad, entry.members);
            }
            if (identity_changed)
            {
                entry.upsert_tick = entry.move_tick = tick;
                SquadEntry::of(current.squad, entry).write_upsert(upserts); ++n_upsert;
            }
            else
            {
                entry.move_tick = tick;
                SquadEntry::write_move(moves, current.squad, entry);
                ++n_move;
            }
        }

        for (auto it = host_state.squads.begin(); it != host_state.squads.end(); )
        {
            if (seen.count(it->first)) { ++it; continue; }
            // The amortized walk can miss an entry through mid-pass churn, and a false
            // REMOVE flickers the spot off every peer's map: re-check before removing.
            if (CSE_Abstract* cse = ai().alife().objects().object(it->first, true))
            {
                CurSquad chk;
                if (classify_squad(smart_cast<CSE_ALifeDynamicObject*>(cse), chk))
                {
                    ++it;
                    continue;
                }
            }
            removes.w_u32(it->first); ++n_remove;
            host_state.removed.push_back({ it->first, tick });
            it = host_state.squads.erase(it);
        }

        if (n_upsert || n_move || n_remove)
        {
            send_delta_batch(host, SUB_UPSERT, n_upsert, upserts);
            send_delta_batch(host, SUB_MOVE,   n_move,   moves);
            send_delta_batch(host, SUB_REMOVE, n_remove, removes);
            Msg("[xrRazom][SQD] scan t=%u: %u upsert / %u move / %u remove (%u tracked)",
                tick, n_upsert, n_move, n_remove, (u32)host_state.squads.size());
        }

        // send_rpc_all reached exactly the ready peers; the rest keep their old tick
        // and get emit_join_bulk's catch-up.
        XrrPlayerManager* pm = host.net.get_player_manager();
        for (const auto& peer : pm->peers())
            if (pm->is_ready(peer.netid) && host_state.peer_tick.count(peer.netid))
                host_state.peer_tick[peer.netid] = tick;

        prune_tombstones();
    }

    // Join path: emit_join_bulk needs the registry folded now. Supersedes an in-flight pass.
    void host_scan(XrrHost& host)
    {
        static xr_vector<CurSquad> cur;
        collect(cur);
        s_host_session->pass_active = false;
        diff_and_broadcast(host, cur);
    }

    // PEER

    struct PeerSquad
    {
        u32     comm_srv;
        u8      fac_id;
        u16     gvid;
        Fvector pos;
        bool    warfare = false;        // registered_with_warfare → campaign-map render
        std::string spot;               // spot type currently shown ("" = none)
        u16     anchor_id = u16(-1);    // local object id the spot sits on
        u16     beacon_id = u16(-1);    // materialized beacon (may be parked)
        u32     task_ref_ms = 0;        // last anchor_for_host_id hit (task riding the anchor)
        xr_vector<u16> members;
    };

    // Survives the peer's LOAD_LEVEL: the host's catch-up sends only what changed since.
    struct PeerSquadSessionState
    {
        std::unordered_map<u32, PeerSquad> registry;        // squad_srv → registry entry
        std::unordered_map<u32, u32>       comm_to_squad;   // comm_srv → squad_srv (reverse index)
        u32 last_render_ms = 0;
    };
    XrrPerSession<PeerSquadSessionState> s_peer_session;

    // A task spot riding the anchor keeps the beacon alive while the mark is hidden.
    // Every check_task pass restamps it via anchor_for_host_id; it lapses once the task moves on.
    constexpr u32 TASK_REF_GRACE_MS = 12000;

    bool task_referenced(const PeerSquad& squad)
    {
        return squad.task_ref_ms != 0 && Device.dwTimeGlobal - squad.task_ref_ms <= TASK_REF_GRACE_MS;
    }

    void hide_spot(PeerSquad& squad)
    {
        if (squad.spot.empty() || squad.anchor_id == u16(-1)) { squad.spot.clear(); squad.anchor_id = u16(-1); return; }
        if (g_pGameLevel)
        {
            const shared_str spot_ss(squad.spot.c_str());
            if (Level().MapManager().HasMapLocation(spot_ss, squad.anchor_id))
            {
                XrrPdaSync::RemoteApplyScope scope;
                Level().MapManager().RemoveMapLocation(spot_ss, squad.anchor_id);
            }
        }
        squad.spot.clear();
        squad.anchor_id = u16(-1);
    }

    void release_beacon(PeerSquad& squad)
    {
        if (squad.beacon_id == u16(-1)) return;
        if (squad.anchor_id == squad.beacon_id)
            hide_spot(squad);
        if (ai().get_alife() && ai().alife().objects().object(squad.beacon_id, true))
            xrr_release_entity(squad.beacon_id);
        squad.beacon_id = u16(-1);
    }

    // Written directly so a beacon can follow its squad cross-level: CMapLocation draws
    // it at o_Position on m_tGraphID's level. teleport_object's graph bookkeeping is
    // moot for an object that never onlines or saves.
    void update_beacon_position(PeerSquad& squad)
    {
        if (squad.beacon_id == u16(-1)) return;
        if (!ai().get_alife() || !valid_gvid(squad.gvid)) return;
        CSE_ALifeDynamicObject* se = nullptr;
        if (CSE_Abstract* abs = ai().alife().objects().object(squad.beacon_id, true))
            se = smart_cast<CSE_ALifeDynamicObject*>(abs);
        if (!se) { squad.beacon_id = u16(-1); return; }

        // Only warfare and task-referenced beacons follow cross-level; render() still
        // hides the mark off-level.
        if (!squad.warfare && !task_referenced(squad) && level_id_of(se->m_tGraphID) != level_id_of(squad.gvid))
        {
            release_beacon(squad);
            return;
        }
        if (se->m_tGraphID == squad.gvid && se->o_Position.similar(squad.pos, 0.5f)) return;
        se->m_tGraphID = squad.gvid;
        se->o_Position = squad.pos;
    }

    // A commander mirror wears comm_srv. Only an online one anchors the mark: an
    // offline commander leaves it on the beacon, which gets MOVE deltas.
    bool commander_mirror_here(u32 comm_srv)
    {
        if (!g_pGameLevel || comm_srv > 0xFFFFu) return false;
        CObject* obj = Level().Objects.net_Find(static_cast<u16>(comm_srv));
        return xrr_is_npc_mirror(obj) && xrr_peer_world_live(obj->cast_entity());
    }

    // Vanilla sim_squad_scripted:get_squad_relation() == "enemy", against this machine's
    // actor. Mirror → actor personal goodwill is replicated; a mirror's rank and reputation
    // are its own roll, so the online-member term can still differ from the host's.
    bool squad_enemy_of_actor(const PeerSquad& squad, pcstr fac, CActor* actor)
    {
        float goodwill = 0.f;
        u32   online   = 0;
        for (u16 id : squad.members)
        {
            CObject* obj = Level().Objects.net_Find(id);
            CInventoryOwner* member = xrr_is_npc_mirror(obj) ? smart_cast<CInventoryOwner*>(obj) : nullptr;
            if (!member) continue;
            goodwill += static_cast<float>(RELATION_REGISTRY().GetAttitude<CInventoryOwner*>(member, actor));
            ++online;
        }
        if (online)
            return goodwill / online <= XRR_FACTION_ENEMIES;

        CHARACTER_COMMUNITY squad_comm;
        squad_comm.set(fac);
        const int relation = RELATION_REGISTRY().GetCommunityGoodwill(squad_comm.index(), actor->ID())
                           + RELATION_REGISTRY().GetCommunityRelation(squad_comm.index(), actor->Community());
        return relation <= XRR_FACTION_ENEMIES;
    }

    u16 ensure_beacon(PeerSquad& squad)
    {
        if (squad.beacon_id != u16(-1))
        {
            if (ai().get_alife() && ai().alife().objects().object(squad.beacon_id, true))
                return squad.beacon_id;
            squad.beacon_id = u16(-1);   // stale (released / level transition)
        }
        const CALifeSimulator* alife_ro = ai().get_alife();
        if (!alife_ro || !valid_gvid(squad.gvid)) return u16(-1);

        CALifeSimulator* alife = const_cast<CALifeSimulator*>(alife_ro);
        CSE_Abstract* se = alife->spawn_item(BEACON_SECTION, squad.pos, 0,
                                             squad.gvid, u16(-1));
        if (!se)
        {
            Msg("![xrRazom][SQD] beacon spawn failed gvid=%u", u32(squad.gvid));
            return u16(-1);
        }
        if (auto* ao = smart_cast<CSE_ALifeObject*>(se))
        {
            // Never onlines, never saved: re-derived from the registry each session.
            ao->can_switch_online(false);
            ao->can_switch_offline(false);
            ao->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);
        }
        squad.beacon_id = static_cast<u16>(se->ID);
        return squad.beacon_id;
    }

    void apply_upsert(SquadEntry& upsert)
    {
        PeerSquadSessionState& peer_state = *s_peer_session;
        const u32 squad = upsert.squad;
        auto old = peer_state.registry.find(squad);
        if (old != peer_state.registry.end())
        {
            if (old->second.comm_srv != upsert.comm)
            {
                auto reverse = peer_state.comm_to_squad.find(old->second.comm_srv);
                if (reverse != peer_state.comm_to_squad.end() && reverse->second == squad)
                    peer_state.comm_to_squad.erase(reverse);
            }
        }
        peer_state.comm_to_squad[upsert.comm] = squad;

        PeerSquad& entry = peer_state.registry[squad];
        entry.comm_srv = upsert.comm;
        entry.fac_id   = upsert.fac;
        entry.gvid     = upsert.gvid;
        entry.pos      = upsert.pos;
        entry.warfare  = upsert.warfare;
        entry.members  = std::move(upsert.members);
        update_beacon_position(entry);
    }

    void apply_move(u32 squad, u16 gvid, const Fvector& pos)
    {
        auto& registry = s_peer_session->registry;
        auto it = registry.find(squad);
        if (it == registry.end()) return;   // pre-snapshot delta — bulk will carry it
        it->second.gvid = gvid;
        it->second.pos  = pos;
        update_beacon_position(it->second);
    }

    void apply_remove(u32 squad)
    {
        PeerSquadSessionState& peer_state = *s_peer_session;
        auto it = peer_state.registry.find(squad);
        if (it == peer_state.registry.end()) return;
        auto reverse = peer_state.comm_to_squad.find(it->second.comm_srv);
        if (reverse != peer_state.comm_to_squad.end() && reverse->second == squad)
            peer_state.comm_to_squad.erase(reverse);
        hide_spot(it->second);
        release_beacon(it->second);
        peer_state.registry.erase(it);
    }

    float dist_xz_sq(const Fvector& first, const Fvector& second)
    {
        const float dx = first.x - second.x, dz = first.z - second.z;
        return dx * dx + dz * dz;
    }

    // This peer's own warfare display options, not synced. Without warfare loaded:
    // whole map, show all.
    void read_warfare_opts(bool& fog, float& fog_dist_sq, bool& hide_unfriendly)
    {
        fog = false; fog_dist_sq = 0.f; hide_unfriendly = false;
        lua_State* L = ai().script_engine().lua();
        if (!L) return;
        if (!xrr_lua_collect_table(L, "xrr_get_warfare_display_opts", "SQD warfare-opts"))
            return;
        lua_rawgeti(L, -1, 1); fog = lua_tonumber(L, -1) != 0; lua_pop(L, 1);
        lua_rawgeti(L, -1, 2); { const float dist = static_cast<float>(lua_tonumber(L, -1));
                                 fog_dist_sq = dist * dist; } lua_pop(L, 1);
        lua_rawgeti(L, -1, 3); hide_unfriendly = lua_tonumber(L, -1) != 0; lua_pop(L, 1);
        lua_pop(L, 1);   // options table
    }

    // A PDA mod that replaces show()'s PDA rule (Milspec) defines this Lua global. The rule
    // is per faction, so one call per faction per pass covers every squad.
    constexpr const char* PDA_RULE_FN = "xrr_squad_pda_shows";

    bool lua_pda_rule_present(lua_State* L)
    {
        if (!L) return false;
        lua_getglobal(L, PDA_RULE_FN);
        const bool present = lua_isfunction(L, -1);
        lua_pop(L, 1);
        return present;
    }

    constexpr u32 PDA_RULE_ERROR_LOG_MS = 30000;

    bool lua_pda_rule_shows(lua_State* L, pcstr fac)
    {
        // A rule that throws fails once per faction every render pass.
        static u32 s_last_error_log_ms = 0;
        const bool log_error = s_last_error_log_ms == 0
                            || Device.dwTimeGlobal - s_last_error_log_ms >= PDA_RULE_ERROR_LOG_MS;

        lua_getglobal(L, PDA_RULE_FN);
        lua_pushstring(L, fac);
        if (!xrr_lua_pcall(L, 1, 1, log_error ? PDA_RULE_FN : nullptr))
        {
            if (log_error) s_last_error_log_ms = Device.dwTimeGlobal;
            return false;
        }
        const bool shows = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
        return shows;
    }

    struct ActorFactionCandidate { u32 level; Fvector pos; };

    // Transliterated from sim_squad_warfare's show(), which has no PDA gate. Relation
    // checks keep vanilla's (squad, actor) order: community relations are directional.
    bool warfare_visible(const PeerSquad& squad, pcstr fac, pcstr my_comm,
                         const Fvector& actor_pos, u32 my_level,
                         bool fog, float fog_dist_sq, bool hide_unfriendly,
                         xr_vector<ActorFactionCandidate>& af_cand, bool& af_cand_built)
    {
        const bool is_friend = factions_friend_of(fac, my_comm);
        const bool is_enemy  = factions_enemy_of(fac, my_comm);
        const u32  s_level   = level_id_of(squad.gvid);

        if (!fog)
            return is_friend || !hide_unfriendly;   // whole map

        bool vis = (s_level == my_level) && (dist_xz_sq(squad.pos, actor_pos) < fog_dist_sq);
        if (!vis)
        {
            // Friendly intel: any actor-faction squad near the target reveals it,
            // registered or not, the target itself included (as vanilla's scan does).
            if (!af_cand_built)
            {
                af_cand_built = true;
                for (const auto& kv : s_peer_session->registry)
                {
                    const PeerSquad& friendly = kv.second;
                    if (!valid_gvid(friendly.gvid)) continue;
                    if (std::strcmp(faction_id_to_name(friendly.fac_id), my_comm) != 0) continue;
                    af_cand.push_back({ level_id_of(friendly.gvid), friendly.pos });
                }
            }
            for (const auto& candidate : af_cand)
            {
                if (candidate.level != s_level) continue;
                if (dist_xz_sq(candidate.pos, squad.pos) < fog_dist_sq) { vis = true; break; }
            }
        }
        if (is_enemy && hide_unfriendly) vis = false;
        return vis;
    }

    // Warfare-registered squads render like warfare's campaign map, the rest like
    // vanilla sim_squad_scripted:show(). A commander role marker suppresses both.
    void render(XrrPeer&)
    {
        // Actor() dereferences Level(), and update() also runs from the main menu.
        if (!g_pGameLevel) return;
        CActor* actor = Actor();
        if (!actor || !ai().get_game_graph()) return;

        const u8 tier = actor_pda_tier();
        lua_State* L = ai().script_engine().lua();
        const bool pda_rule = lua_pda_rule_present(L);
        // fac_id -> 0 not asked yet this pass, 1 hidden, 2 shown.
        u8 pda_verdict[256] = {};

        const u16 actor_gvid = actor->ai_location().game_vertex_id();
        if (!valid_gvid(actor_gvid)) return;
        const u32 my_level = level_id_of(actor_gvid);

        const shared_str my_comm_ss = actor->CharacterInfo().Community().id();
        pcstr my_comm = strip_actor_prefix(my_comm_ss.size() ? *my_comm_ss : "stalker");

        const Fvector actor_pos = actor->Position();

        bool  wf_read = false, wf_fog = false, wf_hide = false;
        float wf_fog_dist_sq = 0.f;

        // Static only to keep its capacity across ticks (main thread only).
        static xr_vector<ActorFactionCandidate> af_cand;
        af_cand.clear();
        bool af_cand_built = false;

        for (auto& kv : s_peer_session->registry)
        {
            PeerSquad& squad = kv.second;
            pcstr fac = faction_id_to_name(squad.fac_id);

            std::string target;
            if (valid_gvid(squad.gvid) && !XrrPdaSync::role_spot_on_srv(squad.comm_srv))
            {
                bool show = false;
                if (squad.warfare)
                {
                    if (!wf_read) { read_warfare_opts(wf_fog, wf_fog_dist_sq, wf_hide); wf_read = true; }
                    show = warfare_visible(squad, fac, my_comm, actor_pos, my_level,
                                           wf_fog, wf_fog_dist_sq, wf_hide,
                                           af_cand, af_cand_built);
                }
                else if (pda_rule && level_id_of(squad.gvid) == my_level)
                {
                    u8& verdict = pda_verdict[squad.fac_id];
                    if (!verdict) verdict = lua_pda_rule_shows(L, fac) ? 2 : 1;
                    show = verdict == 2;
                }
                else if (tier >= 2 && level_id_of(squad.gvid) == my_level)
                {
                    const bool same_comm = std::strcmp(my_comm, fac) == 0;
                    show = (tier == 2 && same_comm) ||
                           (tier == 3 && !squad_enemy_of_actor(squad, fac, actor));
                }
                if (show)
                    target = spot_for_faction(fac);
            }

            u16 desired_anchor = u16(-1);
            if (!target.empty())
            {
                // Vanilla's online/offline split: a live mirror moves smoothly with the
                // AI broadcast, a beacon at scan granularity.
                if (commander_mirror_here(squad.comm_srv))
                    desired_anchor = static_cast<u16>(squad.comm_srv);
                else
                    desired_anchor = ensure_beacon(squad);
                if (desired_anchor == u16(-1))
                    target.clear();
            }

            if (target == squad.spot && (target.empty() || desired_anchor == squad.anchor_id))
                continue;

            hide_spot(squad);
            if (target.empty())
            {
                // ensure_beacon re-materializes it if the mark shows again; a task spot
                // riding it keeps it until the reference lapses.
                if (!task_referenced(squad))
                    release_beacon(squad);
                continue;
            }

            const shared_str spot_ss(target.c_str());
            XrrPdaSync::RemoteApplyScope scope;
            CMapLocation* ml = Level().MapManager().AddMapLocation(spot_ss, desired_anchor);
            if (ml)
            {
                ml->SetSerializable(false);   // re-derived from the registry
                ml->SetHint(*CStringTable().translate(fac));
            }
            squad.spot      = target;
            squad.anchor_id = desired_anchor;
        }
    }
}

void host_update(XrrHost& host)
{
    PROF_EVENT("xrr::squad");
    const u32 now = Device.dwTimeGlobal;
    if (!host.net.has_active_peers()) return;
    if (!g_pGameLevel || !ai().get_alife()) return;

    // The interval gates pass starts; a pass then walks a chunk per frame.
    HostSquadSessionState& host_state = *s_host_session;
    if (host_state.pass_active)
    {
        if (collect_chunk())
            diff_and_broadcast(host, host_state.partial);
        return;
    }
    if (now - host_state.last_scan_ms < SCAN_INTERVAL_MS) return;
    host_state.last_scan_ms = now;
    begin_pass();
    if (collect_chunk())            // small registry: finished in one chunk
        diff_and_broadcast(host, host_state.partial);
}

void peer_update(XrrPeer& peer)
{
    PROF_EVENT("xrr::squad");
    const u32 now = Device.dwTimeGlobal;
    PeerSquadSessionState& peer_state = *s_peer_session;
    if (peer_state.registry.empty()) return;
    if (now - peer_state.last_render_ms < RENDER_INTERVAL_MS) return;
    peer_state.last_render_ms = now;
    render(peer);
}

void end_session()
{
    for (auto& kv : s_peer_session->registry)
    {
        hide_spot(kv.second);
        release_beacon(kv.second);
    }
}

void on_peer_disconnected(u64 netid)
{
    s_host_session->peer_tick.erase(netid);
    prune_tombstones();
}

void emit_join_bulk(HSteamNetConnection conn, u64 netid)
{
    XrrHost* host = xrr_host();
    if (!host || !ai().get_alife()) return;

    // Read before host_scan(): a re-joining peer is already ready again, so the scan
    // would advance its tick and leave the catch-up below empty.
    HostSquadSessionState& host_state = *s_host_session;
    auto pt = host_state.peer_tick.find(netid);
    const bool have_prev = (pt != host_state.peer_tick.end());
    const u32  since     = have_prev ? pt->second : 0u;

    host_scan(*host);
    host_state.last_scan_ms = Device.dwTimeGlobal;

    if (have_prev)
    {
        // Level-transition re-join: the peer's registry survived.
        XrrWriter upserts; u16 n_upsert = 0;
        XrrWriter moves;   u16 n_move   = 0;
        XrrWriter removes; u16 n_remove = 0;

        for (const auto& kv : host_state.squads)
        {
            const HostSquad& entry = kv.second;
            if (entry.upsert_tick > since)
            {
                SquadEntry::of(kv.first, entry).write_upsert(upserts); ++n_upsert;
            }
            else if (entry.move_tick > since)
            {
                SquadEntry::write_move(moves, kv.first, entry);
                ++n_move;
            }
        }
        for (const Tombstone& tombstone : host_state.removed)
            if (tombstone.tick > since) { removes.w_u32(tombstone.squad); ++n_remove; }

        send_delta_batch(*host, SUB_UPSERT, n_upsert, upserts, conn);
        send_delta_batch(*host, SUB_MOVE,   n_move,   moves,   conn);
        send_delta_batch(*host, SUB_REMOVE, n_remove, removes, conn);

        host_state.peer_tick[netid] = host_state.tick;
        Msg("[xrRazom][SQD] catch-up (since t=%u): %u upsert / %u move / %u remove -> peer %llu",
            since, n_upsert, n_move, n_remove, netid);
        return;
    }

    JoinBulkChunker chunker(conn, XrrMsgType::JOIN_SQUAD_REGISTRY);
    for (const auto& kv : host_state.squads)
    {
        chunker.next_entry();
        SquadEntry::of(kv.first, kv.second).write_upsert(chunker.writer);
    }
    const u32 total = chunker.finish();
    host_state.peer_tick[netid] = host_state.tick;
    Msg("[xrRazom][SQD] join bulk: %u squads (%u chunks) -> peer %llu",
        total, chunker.chunks(), netid);
}

void recv_join_chunk(XrrReader& rd)
{
    const u16 count = rd.r_u16();
    for (u16 i = 0; i < count && rd.good(); ++i)
    {
        SquadEntry upsert;
        if (!upsert.read_upsert(rd)) break;
        apply_upsert(upsert);
    }
    Msg("[xrRazom][SQD] join chunk: %u squads (%u tracked)", count,
        (u32)s_peer_session->registry.size());
}

void recv_delta(XrrReader& rd)
{
    const u8  sub   = rd.r_u8();
    const u16 count = rd.r_u16();
    for (u16 i = 0; i < count && rd.good(); ++i)
    {
        switch (sub)
        {
        case SUB_UPSERT:
        {
            SquadEntry upsert;
            if (!upsert.read_upsert(rd)) return;
            apply_upsert(upsert);
            break;
        }
        case SUB_MOVE:
        {
            SquadEntry move;
            if (!move.read_move(rd)) return;
            apply_move(move.squad, move.gvid, move.pos);
            break;
        }
        case SUB_REMOVE:
            apply_remove(rd.r_u32());
            break;
        default:
            Msg("![xrRazom][SQD] unknown sub-action 0x%02X", sub);
            return;
        }
    }
}

u16 anchor_for_host_id(u32 host_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host() || !ai().get_alife()) return u16(-1);

    // The host re-anchors squad task targets to the commander, so host_id may be either.
    PeerSquadSessionState& peer_state = *s_peer_session;
    auto it = peer_state.registry.find(host_id);
    if (it == peer_state.registry.end())
    {
        auto reverse = peer_state.comm_to_squad.find(host_id);
        if (reverse == peer_state.comm_to_squad.end()) return u16(-1);
        it = peer_state.registry.find(reverse->second);
        if (it == peer_state.registry.end()) return u16(-1);
    }
    PeerSquad& entry = it->second;

    // Independent of the mark's show decision: a task may target a hidden squad.
    u16 anchor = u16(-1);
    if (commander_mirror_here(entry.comm_srv))
        anchor = static_cast<u16>(entry.comm_srv);
    else
        anchor = ensure_beacon(entry);

    if (anchor != u16(-1))
    {
        // Logs acquisitions only, not the per-check_task restamp.
        if (!task_referenced(entry))
            Msg("[xrRazom][SQD] task anchor host=%u -> squad %u anchor %u",
                host_id, it->first, u32(anchor));
        entry.task_ref_ms = Device.dwTimeGlobal;
    }
    return anchor;
}

bool host_id_is_squad(u32 host_id)
{
    if (!xrr_host()) return false;
    const auto& squads = s_host_session->squads;
    if (squads.count(host_id)) return true;
    // Linear: called only from the task drift path, seconds apart.
    for (const auto& kv : squads)
        if (kv.second.comm_srv == host_id) return true;
    return false;
}

bool is_tracked_squad(u16 squad_id)
{
    return s_peer_session->registry.count(squad_id) != 0;
}

void invalidate_local_anchors()
{
    for (auto& kv : s_peer_session->registry)
    {
        PeerSquad& entry = kv.second;
        entry.spot.clear();
        entry.anchor_id = u16(-1);
        entry.beacon_id = u16(-1);
    }
}

}  // namespace XrrSquadSync
