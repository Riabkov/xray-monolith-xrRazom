#include "stdafx.h"
#include "pch_script.h"
#include "xrr_net_handshake.h"
#include "xrr_net_manager.h"
#include "xrr_net_rpc.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_buf.h"
#include "xrr_transport.h"  // forwards SteamNetworkingSockets() to active transport

// Protocol version. Bump on any wire-format change so a stale peer install
// refuses the handshake cleanly instead of mis-parsing.
//   1: pre-snapshot baseline
//   2: XrrItemSnapshot unifies CONTAINER_*, TRADER_*, ALIFE_NPC_INVENTORY
//   3: JOIN_INTERACTABLES carries xr_logic section name for doors (was bool)
//   4: HELLO carries u32 config fingerprint (mod-mismatch hard reject)
//   5: ALIFE_ONLINE_BULK/ENTITY_ONLINE carry sync-uid; ENTITY_RELEASED host_id+uid
//   6: ALIFE_NPC_STATE_BULK/NPC_SHOTS keyed by sync-uid; STALKER_PLANNER_EDGE u16→u32 uid
//   7: SCRIPT_ANIM/MONSTER_ABILITY keyed by sync-uid; MONSTER_CONTROL_EDGE u16→u32 uid
//   8: WEAPON_CHANGE/NPC_INVENTORY/GRENADE(thrower) keyed by sync-uid; TELE_GRAB monster u16→u32
//   9: NPC_DIED carries host_id+uid (uid drives the recycle-safe client lookup)
//  10: PEER_NPC_KILLED/PEER_NPC_HIT/NPC_HIT_PEER keyed by sync-uid (PEER_NPC_HIT u16→u32)
//  11: peer-autonomous mirror offline — host sends nothing on a-life offline (peer's
//      engine manages mirror online/offline by distance; NPC mirrors spawn unpinned);
//      ENTITY_RELEASED now fires only on a TRUE release() (new CALifeSimulatorBase
//      ::release seam) — corpse cleanup / scripted despawn no longer leak a mirror
//  12: loaded ammo type synced — XrrItemSnapshot/PLAYER_INVENTORY/LOAD_LEVEL gain a
//      per-item ammo_type byte; INV_ITEM_OP adds INV_F_AMMO_TYPE (reload mutate combines
//      AMMO_ELAPSED|AMMO_TYPE)
//  13: WORLD_ITEM_REMOVE / WORLD_OBJECT_REMOVE carry the section fingerprint —
//      peer releases only a section-matched local SE (id-pool collision can no
//      longer destroy an unrelated entity; stale mappings detected and dropped)
//  14: shared PDA encyclopedia — new ENCYCLOPEDIA_UNLOCKED delta +
//      JOIN_ENCYCLOPEDIA bulk (craft recipe/manual notes + articles)
//  15: QUEST_ACCEPT now carries the peer-chosen fetch item (sec + count) so the
//      host adopts it (on_init=setup_fetch_task tasks: lttz_ll_medical_supplies)
//  16: per-item underbarrel-GL byte (gl_grenades) added to PLAYER_INVENTORY /
//      INV_ITEM_OP / LOAD_LEVEL; new PEER_CONDITION (0x89) survival-condition blob
//  17: new ENTITY_OFFLINE (0x8A) — host-authoritative mirror drop on a-life offline
//  18: new PEER_DISGUISE (0x8B) — peer disguise community → host applies to proxy
//  19: RELATION_SYNC gains a trailing per-NPC personal-goodwill section (npc→proxy,
//      applied peer-side as mirror→actor) so mirror crosshair colour matches the host
//  20: new PEER_DISGUISE_INPUT (0x8C) + DISGUISE_EXPOSE (0x8D) — host-authoritative
//      disguise suspicion/exposure against the peer's proxy (disguise co-op v2)
//  21: new DISGUISE_SUSPICION (0x8E) — host → peer suspicion meter feed for the
//      peer's vanilla disguise bar
//  22: new DISGUISE_MIRROR (0x8F) — host → peers, apply a player's disguise community
//      onto other clients' local copies (multi-peer / host-own-disguise cosmetics)
//  23: EMISSION / EMISSION_SYNC_WITH gained trailing inited_time anchor
//      {Y:u16, M,D,h,mi,s:u8} so a mid-surge joiner resumes at the host's exact
//      surge phase (set surge on a specific time) instead of a fresh full surge
//  24: LOAD_LEVEL gained a trailing authoritative-replace byte (after faction).
//      Set only by on_host_save_load — the peer then drops live items the loaded
//      save's bundle doesn't contain, fixing cross-game gear contamination.
//  25: new PEER_FACTION_CHANGE (0x90) — peer → host permanent true-faction change
//      (vanilla set_actor_true_community) → persisted PeerPlayerData::faction + live
//      proxy/other-peer apply; distinct from the runtime-only PEER_DISGUISE swap.
//  26: new HOST_FACTION_SET (0x91) — host → peer command for the DRX faction-change
//      task (drx_sl_change_factions): the host-delegated cf-task's on_complete ran on
//      the host actor; host now suppresses its own change and commands the owning peer.
//  27: new RF_BIND (0x92) — host → peers RF-receiver (item_radio) frequency tables, so
//      the same stash/quest target reads the same frequency on host and peer instead of
//      each machine rolling its own RNG.
//  28: QUEST_FETCH_UPDATE (0x2B) retired — the peer no longer pushes a fetch-item
//      histogram; the host reads party fetch counts directly from peer_db (which
//      already mirrors every peer's full inventory) via XrrAlife():PartyItemCount().
//      Slot 0x2B left reserved.
//  29: new PARTY_ITEM_CONSUME (0x95) — host → peer host-authoritative fetch turn-in
//      removal: when the host completes a <tid>_fetch task, it consumes its own
//      share (vanilla) then instructs each peer to remove exactly its slice of the
//      remainder (computed from peer_db), fixing peer-held fetch items surviving a
//      host turn-in without over-removing a peer's spare copy of a non-unique item.
//  30: Wave-2 chunking + beep identity — CONTAINER_CONTENTS chunked (wire_kind bit
//      0x08 = final chunk; corpse money rides the final chunk only);
//      TRADER_STOCK_RESP chunked (new flags byte after money, bit0 = final chunk);
//      join bulks (TASK/ENTITIES/INTERACTABLES/INFO_PORTIONS/ACTOR_PSTOR/
//      ARTIFACT_PATHS/TORRID_ZONES/STASH_SPOTS/MAP_SPOTS/ANOMALY_ZONES_SYNC)
//      emitted as multiple self-contained [count][entries] chunks;
//      DETECTOR_BEEP payload gains u64 sender_netid (correct proxy with 2+ peers)
//      + host fan-out so peers hear each other's detectors.
//  31: new CORPSE_POSE (0x96) — host-authoritative awake-only ragdoll pose stream
//      so NPC corpses rest in the same place on every machine and react to
//      pushes/shots/grenades; PEER_NPC_HIT gains a dead-target branch (shove the
//      host corpse ragdoll instead of applying damage) for peer bullet reactions.
//  32: new CORPSE_DRAG (0x97) — peer → host corpse-drag relay: the peer's PHCapture
//      grab/release of a mirror corpse makes the host proxy PHCapture/PHRelease the
//      authoritative ragdoll, which drags as the proxy follows and streams back.
//  33: [string_table] skipped in config fingerprint — the section holds the
//      per-install display language + font_prefix (localization.ltx), not addon
//      content, so an English host and a Russian peer no longer hash differently
//      and hard-reject each other as a spurious mod mismatch.
//  34: new SQUAD_REGISTRY (0x98) / JOIN_SQUAD_REGISTRY (0x99) — host-authoritative
//      squad registry sync (UPSERT/MOVE/REMOVE deltas + chunked join snapshot) so
//      peers see every same-level squad's PDA mark with fresh off-bubble positions;
//      replaces the retired faction-spot pipeline (JOIN_FACTION_SPOTS + MAP_SPOT_DELTA
//      FACTION_* handlers dropped, codes reserved).
//  35: SQUAD_REGISTRY / JOIN_SQUAD_REGISTRY UPSERT entry gains a trailing u8 flags
//      byte (bit0 = registered_with_warfare) so peers render warfare-registered
//      squads with the campaign-map rules (whole-map / fog-of-war, no PDA gate,
//      per-peer warfare options) instead of the normal same-level PDA display.
//  36: NPC_LOCK_RESULT grant gains a trailing NPC pstor snapshot (u16 count +
//      key/value entries) so peer-side dialog preconditions (wounded_state,
//      victim_surrender, mod save_var flags) match the host before the talk
//      window builds its phrase list.
//  37: new WPN_STATE_EDGE (0x9A) — one reliable, ordered CWeapon::SwitchState edge
//      for the player's held weapon (reload / GL-toggle / bore) replaces the
//      per-tick AI_WEAPON_STATE reload delta on PLAYER_STATE and the per-equip
//      gl_mode absolute on PLAYER_EQUIPPED; both retire into join-seed absolutes
//      (send_full now sets AI_WEAPON_STATE, gl_mode stays in the equip snapshot).
//  38: WPN_STATE_EDGE additionally carries the held grenade/bolt's eThrowStart /
//      eThrow edges (sub_state = XRR_WSE_SUB_MISSILE sentinel, CMissile::SwitchState
//      relay) so the avatar's throw wind-up + swing start when the sender's do;
//      the FLAG_RELOAD missile-eReady repurpose retires from PLAYER_STATE. Also
//      fixes the GL toggle: eSwitch now relays from the SwitchMode() success
//      branch (not SwitchState's raced idle sample) with the ammo_type byte
//      repurposed as the post-flip gl_mode absolute. Wire shape unchanged, but a
//      37 install would misread a missile edge as a weapon reload (the two state
//      enums collide numerically) and misapply eSwitch toggles — hard-reject.
static constexpr u8 XRR_PROTOCOL_VERSION = 38;

// CRC32 over the entire merged config (pSettings). Host and peer each compute
// their own; a difference means the two installs run different addon configs,
// which silently desyncs spawns. Computed once — pSettings is immutable after
// engine init. sections() is already sorted deterministically (by section name,
// then by key within a section), so iteration order matches across machines.
// Provenance metadata (filename/depth/insertionIndex) is intentionally excluded.
//
// [string_table] is skipped: it holds the display language + font_prefix (from
// localization.ltx), which the player picks per-install and has nothing to do
// with addon/spawn determinism. The translated text itself lives in
// configs/text/<lang>/*.xml (loaded by CStringTable, not pSettings), so this is
// the only language-varying section in the merged config. Without the skip, an
// English host and a Russian peer would hash differently and hard-reject each
// other as a mod mismatch.
static u32 xrr_local_config_fingerprint()
{
    static bool s_done = false;
    static u32  s_fp   = 0;
    if (s_done)
        return s_fp;

    u32 crc = 0;
    if (pSettings)
    {
        for (const CInifile::Sect& sect : pSettings->sections())
        {
            pcstr sn = sect.Name.c_str();
            if (sn && xr_strcmp(sn, "string_table") == 0)
                continue;
            if (sn)
                crc = crc32(sn, (u32)xr_strlen(sn), crc);
            for (const CInifile::Item& item : sect.Data)
            {
                pcstr k = item.first.c_str();
                pcstr v = item.second.c_str();
                if (k)
                    crc = crc32(k, (u32)xr_strlen(k), crc);
                if (v)
                    crc = crc32(v, (u32)xr_strlen(v), crc);
            }
        }
    }

    s_fp   = crc;
    s_done = true;
    return s_fp;
}

void xrr_send_hello(HSteamNetConnection conn, u64 snetid, pcstr nickname)
{
    XrrWriter w;
    w.w_u8(XRR_PROTOCOL_VERSION);
    w.w_str("0.1.0");       // mod_version
    w.w_u32(0);             // capabilities (reserved)
    w.w_u64(snetid);
    w.w_str(nickname);
    w.w_u32(xrr_local_config_fingerprint());
    XrrRpcDispatcher::send_reliable(conn, XrrMsgType::HELLO, w.buf);
}

void xrr_on_hello_received(lua_State* L, HSteamNetConnection conn,
                            const xr_vector<u8>& raw,
                            XrrNetManager& mgr)
{
    if (raw.size() <= 1)
    {
        Msg("[xrRazom] Empty HELLO from peer — closing");
        SteamNetworkingSockets()->CloseConnection(conn, 0, "bad hello", false);
        return;
    }
    XrrReader rd(raw.data() + 1, raw.size() - 1);

    u8         proto_ver = rd.r_u8();
    XrrStrView mod_ver   = rd.r_str();
    u32        caps      = rd.r_u32();
    u64        peer_id   = rd.r_u64();
    XrrStrView nickname  = rd.r_str();
    u32        cfg_hash  = rd.r_u32();
    (void)mod_ver; (void)caps;

    if (!rd.good())
    {
        Msg("[xrRazom] Malformed HELLO from peer");
        SteamNetworkingSockets()->CloseConnection(conn, 0, "bad hello", false);
        return;
    }
    // Close reasons are string-table TOKENS, not prose — the reason crosses the
    // wire raw, so the PEER translates it (game.translate_string in the menu
    // display paths). Free-text reasons pass through translate_string unchanged.
    if (proto_ver != XRR_PROTOCOL_VERSION)
    {
        Msg("[xrRazom] HELLO rejected: protocol version mismatch (got %u, want %u)",
            proto_ver, XRR_PROTOCOL_VERSION);
        SteamNetworkingSockets()->CloseConnection(conn, 0, "ui_xrr_version_mismatch", false);
        return;
    }
    if (cfg_hash != xrr_local_config_fingerprint())
    {
        Msg("[xrRazom] HELLO rejected: config mismatch (peer=%08x host=%08x)",
            cfg_hash, xrr_local_config_fingerprint());
        SteamNetworkingSockets()->CloseConnection(conn, 0, "ui_xrr_mods_mismatch", false);
        return;
    }

    XrrPlayerManager& players = *mgr.get_player_manager();
    xr_string nick_str(nickname.ptr, nickname.len);

    // Ignore duplicate HELLO from already-registered peer.
    for (const auto& p : players.peers())
    {
        if (p.netid == peer_id)
        {
            Msg("[xrRazom] HELLO from already-known peer %llu (%s) — ignored", peer_id, nick_str.c_str());
            return;
        }
    }

    // max_players is the total slot count including the host, so peers cap at max-1.
    const int cap = mgr.max_players();
    if (cap > 0 && static_cast<int>(players.peers().size()) >= cap - 1)
    {
        Msg("[xrRazom] HELLO rejected: session full (%d peers, max_players=%d)",
            (int)players.peers().size(), cap);
        SteamNetworkingSockets()->CloseConnection(conn, 0, "session full", false);
        return;
    }

    // Reject if nickname is in use by an active peer.
    for (const auto& p : players.peers())
    {
        if (_stricmp(p.nickname.c_str(), nick_str.c_str()) == 0)
        {
            Msg("[xrRazom] HELLO rejected: nickname '%s' already taken", nick_str.c_str());
            SteamNetworkingSockets()->CloseConnection(conn, 0, "nickname taken", false);
            return;
        }
    }
    if (_stricmp(mgr.get_nickname(), nick_str.c_str()) == 0)
    {
        Msg("[xrRazom] HELLO rejected: nickname '%s' matches host", nick_str.c_str());
        SteamNetworkingSockets()->CloseConnection(conn, 0, "nickname taken", false);
        return;
    }

    players.add_peer(peer_id, conn, nick_str.c_str());
    mgr.peer_db().ensure(nick_str.c_str(), peer_id);
    Msg("[xrRazom] HELLO accepted: peer_id=%llu nick=%s", peer_id, nick_str.c_str());

    if (L)
    {
        xrr_lua_push_u64_str(L, peer_id);   // see xrr_lua_call.h — preserves all 64 bits
        lua_pushlstring(L, nickname.ptr, nickname.len);
        xrr_lua_call_safe(L, "OnPlayerConnected", 2);
    }
}
