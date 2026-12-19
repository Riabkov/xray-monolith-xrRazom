#pragma once
#include "xrCore/_vector3d.h"
#include "xrCore/_stl_extensions.h"
#include "../net/xrr_host_clock.h"
#include <cstring>
#include <map>
#include <set>
#include <unordered_map>

struct XrrWriter;
struct XrrReader;

// A fire_mode / gl_mode no one stated; the weapon keeps the mode it has.
constexpr u8 XRR_WPN_MODE_UNSTATED = 0xFF;

constexpr u8 XRR_PALETTE_NONE = 0xFF;

struct PeerInventoryItem
{
    u32       peer_item_id{ 0 }; // the item's entity id, shared by host and peer
    xr_string section;
    u16       count{ 1 };        // stack size (ammo boxes), 1 for normal items
    float     condition{ 1.f };  // [0..1]
    u16       ammo_elapsed{ 0 }; // loaded magazine (weapons only, 0 otherwise)
    u8        ammo_type{ 0 };    // loaded ammo index (CWeapon::m_ammoType)
    u8        gl_grenades{ 0 };  // underbarrel GL: packed (type<<6 | count), 0 = empty/none
    u8        addon_state{ 0 };  // scope/silencer/GL bitfield
    u8        scope_index{ 0 };  // which optic the scope bit means (CWeapon::m_cur_scope)
    xr_string scope_section;     // the list entry scope_index names (xrr_scope_section)
    u8        fire_mode{ XRR_WPN_MODE_UNSTATED }; // CWeaponMagazined::m_iCurFireMode
    u8        gl_mode{ XRR_WPN_MODE_UNSTATED };   // 1 = underbarrel GL selected
    u8        slot{ 0xFF };      // inventory slot (0xFF = ruck/unslotted)
    u8        place{ 0 };        // eItemPlace: 0=undefined, 1=slot, 2=belt, 3=ruck
    u8        remaining_uses{ 0 }; // CEatableItem::m_iRemainingUses (food/toolkits)
    xr_vector<xr_string> upgrades;
    // Opaque, already-serialized Lua se_object blob; empty when the item has none.
    xr_vector<u8> se_data_blob;
    // The item's instance record as CSE_InstanceRecord::write bytes; empty = no record.
    xr_vector<u8> instance_record;
    // Field-mask form only (INV_F_FIXED): the shell is pinned at the host's exact pose.
    bool      fixed{ false };
    Fvector   fixed_pos  { 0.f, 0.f, 0.f };
    Fvector   fixed_angle{ 0.f, 0.f, 0.f };
    // Field-mask form only (INV_F_ATTACHED, host → peer): never persisted.
    bool      attached{ false };

    // Entry form (PLAYER_INVENTORY, WORLD_CREATE): every field except fixed* and attached.
    void write_entry(XrrWriter& writer) const;
    bool read_entry(XrrReader& rd);   // false when the reader ran dry mid-entry
};

struct PeerRelationEntry
{
    u16 npc_id;
    s32 goodwill;
};

struct PeerCommunityGoodwill
{
    u8  community_index;
    s32 goodwill;
};

struct PeerPlayerData
{
    // Identity (immutable after first join; primary key is lowercase nickname)
    xr_string  nickname;
    u64        netid{ 0 };
    xr_string  faction;            // the true faction; the proxy spawns from it

    // Bare community the peer is disguised as; empty = none. Kept apart from
    // `faction` so a disguise can never bake in as the true one.
    xr_string  disguise_faction;

    // Runtime-only suspicion inputs. The default item_factor of 100 is maximum
    // suspicion, so the evaluator waits for disguise_input.seen (reset per proxy
    // incarnation) instead of judging a restored disguise on it.
    u8           disguise_item_factor{ 100 };
    u8           disguise_spike{ 0 };
    XrrStampGate disguise_input;

    // Runtime-only baseline the host forwards proxy_now − base against; reseeded
    // each proxy incarnation so a restored rank never diffs against a stale base.
    s32        fwd_rank_base{ 0 };
    s32        fwd_rep_base{ 0 };
    bool       fwd_base_valid{ false };

    // Equipment (from PLAYER_EQUIPPED)
    xr_string  visual;
    xr_string  armor_section;
    xr_string  helmet_section;
    xr_string  detector_section;
    xr_string  weapon_section;
    u8         active_slot{ 0 };
    u8         addon_state{ 0 };
    // PLAYER_EQUIPPED lights bits. A torch's light lives in its CSE update state,
    // which a restored item record does not carry.
    u8         lights{ 0 };

    // Position (from PLAYER_STATE)
    xr_string  last_level;
    Fvector    last_pos{ 0, 0, 0 };
    float      last_yaw{ 0 };
    float      last_aim_yaw{ 0 };

    // Vitals (from PLAYER_STATE)
    float      health{ 1.f };
    float      radiation{ 0.f };

    // Keyed by peer_item_id
    std::unordered_map<u32, PeerInventoryItem> inventory;
    // Generator marks for `inventory` ids no entity holds. In-memory only: a mark
    // belongs to one generator, so every alife load forgets it, never frees it.
    std::set<u16> reserved;
    // Cross-level transition: the peer re-mints its bolts from its own save under
    // new ids, so the recorded ones name nothing until its next inventory report.
    bool       bolts_await_report{ false };
    u32        money{ 0 };

    // Consumable quickslots (section names)
    xr_string  quick_slots[4];

    s32        reputation{ 0 };
    s32        rank{ 0 };

    // Opaque peer-authored PDA statistics blob; empty until the peer first reports.
    xr_string  stats_blob;

    // Opaque peer-authored survival-condition blob. Restore-authoritative, unlike
    // the live-HUD health/radiation above; empty until the peer first reports.
    xr_string  condition_blob;

    // Relation snapshot (persists across reconnect / level transition)
    xr_vector<PeerRelationEntry>     relation_personal;   // NPCs' personal goodwill toward proxy
    xr_vector<PeerCommunityGoodwill> relation_community;  // community goodwill toward proxy

    // Peer-authored opaque key→value store: the host stores and echoes, never interprets.
    std::map<xr_string, xr_string> vars;

    // Peer-authored pstor keys, each serialized with the PSTOR codec (depth 3); opaque here.
    std::map<xr_string, xr_vector<u8>> pstor;
    // Peer-authored m_data manifest keys, per key; opaque here.
    std::map<xr_string, xr_vector<u8>> mdata;
    // Host game time of the newest mdata store; 0 = unknown.
    u64 mdata_at{ 0 };

    // Index into the player colour palette, kept so a rejoiner keeps its colour.
    u8         palette_index{ XRR_PALETTE_NONE };

    // Lifecycle
    bool       connected{ false };
    bool       has_character{ false };
    // Created at character select, not yet live in the world; never saved.
    bool       fresh_character{ false };
    u32        proxy_host_id{ 0 };
    u64        last_seen{ 0 };   // host game time (ms) last connected; orders the gear re-take
};
