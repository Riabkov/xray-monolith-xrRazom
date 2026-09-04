#pragma once
#include "xrCore/_vector3d.h"
#include "xrCore/_stl_extensions.h"
#include <cstring>
#include <map>
#include <unordered_map>

struct PeerInventoryItem
{
    u32       peer_item_id{ 0 }; // peer-side CGameObject::ID() — stable key on this peer
    xr_string section;
    u16       count{ 1 };        // stack size (ammo boxes), 1 for normal items
    float     condition{ 1.f };  // [0..1]
    u16       ammo_elapsed{ 0 }; // loaded magazine (weapons only, 0 otherwise)
    u8        ammo_type{ 0 };    // loaded ammo index (CWeapon::m_ammoType)
    u8        gl_grenades{ 0 };  // underbarrel GL: packed (type<<6 | count), 0 = empty/none
                                 // — mirrors CSE_ALifeItemWeapon::a_elapsed_grenades
    u8        addon_state{ 0 };  // scope/silencer/GL bitfield
    u8        slot{ 0xFF };      // inventory slot (0xFF = ruck/unslotted)
    u8        place{ 0 };        // eItemPlace: 0=undefined, 1=slot, 2=belt, 3=ruck
    u8        remaining_uses{ 0 }; // CEatableItem::m_iRemainingUses (food/toolkits)
    xr_vector<xr_string> upgrades; // installed upgrade section names
    // Opaque per-item Lua se_object blob (parts/PDA-info/disguise/…), already
    // serialized (xrr_capture_item_se_blob). Empty for items with no se_object
    // data. Re-applied at restore via XrrItemSnapshot::apply_se_data_to_cse.
    xr_vector<u8> se_data_blob;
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
    xr_string  faction;            // TRUE faction — set at character-select / join,
                                   // persisted (sidecar). The proxy spawns from this.

    // Active disguise override (PEER_DISGUISE). Bare community the peer is
    // currently disguised as (e.g. "dolg"); empty = not disguised. Re-applied onto
    // the proxy on (re)spawn and pushed back to the owning peer via DISGUISE_RESTORE.
    // Serialized (sidecar v10) as a SEPARATE field — `faction` stays the true one,
    // so a disguise can never bake in as the peer's true faction. Cleared by an
    // un-disguise/revert report (community == true faction) and on expose.
    xr_string  disguise_faction;

    // Runtime-only disguise suspicion inputs (PEER_DISGUISE_INPUT, v2). The peer
    // reports the actor-owned half of vanilla's suspicion formula while disguised;
    // the host's evaluator (xrr_patch_disguise host branch) reads these per proxy.
    // NOT serialized — re-reported at 1 Hz. disguise_item_factor is 100 − weighted-
    // average of the six examinate_* values; disguise_spike is the transient
    // sudden-action bump (0/15/30). disguise_input_seen gates the host evaluator:
    // false until the first PEER_DISGUISE_INPUT of the current proxy incarnation,
    // so a restored disguise can't be judged on the stale default item_factor (100
    // = max equipment suspicion → insta-expose right after a save-load). Cleared
    // at proxy spawn (xrr_proxy_spawn).
    u8         disguise_item_factor{ 100 };
    u8         disguise_spike{ 0 };
    bool       disguise_input_seen{ false };

    // Runtime-only PEER_PROGRESS_DELTA baseline: the proxy's rank/rep at the
    // last host→peer delta forward (or last PEER_PROGRESS write). The engine
    // cascades land per-hit ATTACK rep and per-kill (deferred to the victim's
    // next update tick) KILL rank/rep on the PROXY — the peer can't run any of
    // it locally — so the host periodically forwards proxy_now − base.
    // NOT serialized; invalid until re-seeded each proxy incarnation
    // (xrr_proxy_spawn) so a restored rank can't diff against a stale base.
    s32        fwd_rank_base{ 0 };
    s32        fwd_rep_base{ 0 };
    bool       fwd_base_valid{ false };

    // Equipment (from PLAYER_EQUIPPED)
    xr_string  visual;
    xr_string  armor_section;
    xr_string  helmet_section;
    xr_string  detector_section;
    xr_string  torch_section;
    xr_string  weapon_section;
    u8         active_slot{ 0 };
    u8         addon_state{ 0 };
    s8         fire_mode{ 0 };
    u8         gl_mode{ 0 };

    // Position (from PLAYER_STATE)
    xr_string  last_level;
    Fvector    last_pos{ 0, 0, 0 };
    float      last_yaw{ 0 };
    float      last_aim_yaw{ 0 };

    // Vitals (from PLAYER_STATE)
    float      health{ 1.f };
    float      radiation{ 0.f };

    // Inventory (ID-keyed map; key is peer-side CGameObject::ID()).
    // Maintained by delta RPCs (ITEM_INTENT) and rebuilt from PLAYER_INVENTORY
    // snapshot on first-join, recovery, and post-level-transition rekey.
    std::unordered_map<u32, PeerInventoryItem> inventory;
    u32        money{ 0 };

    // Consumable quickslots (section names, max 4)
    xr_string  quick_slots[4];

    // Reputation / rank (from peer's actual state)
    s32        reputation{ 0 };
    s32        rank{ 0 };

    // PDA game_statistics counts blob (opaque Lua-serialized string from
    // xrr_collect_stats_blob: killed_monsters, boxes_smashed, level_changes, … plus the
    // visited-level set). Peer-authored, persisted so the Statistics tab survives the
    // peer's level transitions / rejoins. Empty until the peer first reports.
    xr_string  stats_blob;

    // Opaque peer-authored survival-condition blob: engine satiety (hunger) +
    // Lua last_drink (thirst) + last_sleep (sleepiness) + active consumable boosters
    // (CActorCondition::m_booster_influences — the timed food/med/drug effects) +
    // vitals (health/radiation) + open wounds (bleeding). The PLAYER_STATE-derived
    // health/radiation fields above stay the live-HUD view; THIS blob is the
    // restore-authoritative copy.
    // Faithful restore on rejoin/transition — the fresh new-game actor resets all of
    // these to defaults, so without this the peer returns hunger/thirst/sleep at zero
    // and loses any in-progress booster. Format is the Lua collector's private contract
    // (xrr_collect_condition_blob / OnPeerConditionRestore). Empty until the peer first
    // reports.
    xr_string  condition_blob;

    // Relation snapshot (persists across reconnect / level transition)
    xr_vector<PeerRelationEntry>     relation_personal;   // NPCs' personal goodwill toward proxy
    xr_vector<PeerCommunityGoodwill> relation_community;  // community goodwill toward proxy

    // Peer vars (PEER_VAR): small peer-authored key→value store for xrRazom Lua
    // state that must survive rejoin and the host's save/load (sidecar v11).
    // Opaque strings — each consumer owns its own key and payload format; the
    // host stores and echoes, never interprets. First user: the arena gear
    // deposit record ("arena_deposit"). Capped in the handler (key/value length,
    // entry count) so a misbehaving peer can't bloat the sidecar.
    std::map<xr_string, xr_string> vars;

    // Peer-authored actor-pstor bucket (PEER_PSTOR, sidecar v12): every
    // non-essential pstor key the peer's own scripts wrote, serialized per-key
    // with the PSTOR codec (depth 3, same as the join path). Host stores bytes
    // opaquely and echoes them back in Phase A at rejoin; the peer owns the
    // content. Caps in xrr_peer_pstor.h.
    std::map<xr_string, xr_vector<u8>> pstor;
    // Stage 2 (§7): manifest-filtered m_data blob. Serialized in v12 (empty
    // until stage 2 ships) so the layout never needs a v13.
    xr_vector<u8> mdata_blob;

    // Lifecycle
    bool       connected{ false };
    bool       has_character{ false };
    u32        proxy_host_id{ 0 };
};
