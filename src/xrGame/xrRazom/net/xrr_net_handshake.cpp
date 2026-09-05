#include "stdafx.h"
#include "pch_script.h"
#include "xrr_net_handshake.h"
#include "xrr_net_manager.h"
#include "xrr_net_rpc.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_buf.h"
#include "../sync/xrr_mcm_sync.h"
#include "../sync/xrr_pstor_essentials.h"  // XrrPstorEssentials::sections_crc
#include "xrr_transport.h"  // forwards SteamNetworkingSockets() to active transport
#include <cstring>   // memcpy — raw spawn-header decode (world fingerprint)
#include <algorithm> // sort — wire-received manifest order is untrusted

// Protocol version. Bump on any wire-format change to an existing message's
// payload — or to HELLO's own shape — so a stale peer install refuses the
// handshake cleanly instead of mis-parsing. Only the message SET needs no
// bump: adding, removing or moving a message is covered by HELLO's
// message-table fingerprint on its own.
static constexpr u8 XRR_PROTOCOL_VERSION = 92;   // 92: actor snapshot behind
                                                 // LOAD_LEVEL + SNAPSHOT_END

// Mod release version (semver-ish display string). Independent of
// XRR_PROTOCOL_VERSION above — this is the human-facing "xrRazom v1.3" tag
// shown in the main-menu/loading-screen brand (string_table.cpp) and sent
// over HELLO as mod_ver (currently informational only; the peer doesn't
// reject on it — proto_ver + config fingerprint already gate compatibility).
static constexpr pcstr XRR_MOD_VERSION = "1.3";

pcstr xrr_mod_version()
{
    return XRR_MOD_VERSION;
}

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

// ── Per-file config manifest ─────────────────────────────────────────────────
// The u32 fingerprint above says the merged configs differ, but not WHERE.
// DLTX already stamps every winning value with the lowercase basename of the
// file it came from (CInifile::Item::filename), so the same pSettings walk can
// be regrouped into per-file CRCs: a manifest the peer ships inside HELLO and
// both sides diff on mismatch, turning "config mismatch 1A2B3C4D" into file
// names in the log. [string_table] is skipped for the same language reason as
// the fingerprint. Cached like the fingerprint — pSettings is immutable.
//
// Reading a diff, by construction:
//  - a missing DLTX mod also shifts attribution of the values it overrode back
//    to their base file, so one absent mod logs both its own ONLY/NOT-HERE
//    line AND DIFFERS lines for the base files it touched — the missing-file
//    line is the actionable one;
//  - basenames are not unique across directories; same-named files accumulate
//    into one entry (deterministically on both sides, so the diff still holds);
//  - sections with zero items feed the fingerprint but no manifest entry, so
//    a mismatch with an empty diff is possible — logged explicitly, since it
//    means the fingerprint itself hashes something the manifest can't name.
struct XrrCfgFileEntry
{
    xr_string name;
    u32       crc;
};

static const xr_vector<XrrCfgFileEntry>& xrr_local_config_manifest()
{
    static xr_vector<XrrCfgFileEntry> s_manifest;
    static bool s_done = false;
    if (s_done)
        return s_manifest;
    s_done = true;

    if (!pSettings)
        return s_manifest;

    xr_map<xr_string, u32> files;
    for (const CInifile::Sect& sect : pSettings->sections())
    {
        pcstr sn = sect.Name.c_str();
        if (sn && xr_strcmp(sn, "string_table") == 0)
            continue;
        for (const CInifile::Item& item : sect.Data)
        {
            pcstr fn = item.filename.c_str();
            u32& crc = files[(fn && *fn) ? fn : "(unknown)"];
            if (sn)
                crc = crc32(sn, (u32)xr_strlen(sn), crc);
            pcstr k = item.first.c_str();
            pcstr v = item.second.c_str();
            if (k)
                crc = crc32(k, (u32)xr_strlen(k), crc);
            if (v)
                crc = crc32(v, (u32)xr_strlen(v), crc);
        }
    }

    s_manifest.reserve(files.size());
    for (const auto& kv : files)
        s_manifest.push_back({ kv.first, kv.second });
    return s_manifest;
}

static void xrr_write_config_manifest(XrrWriter& w)
{
    const auto& man = xrr_local_config_manifest();
    w.w_u32(static_cast<u32>(man.size()));
    for (const auto& e : man)
    {
        w.w_str(e.name.c_str());
        w.w_u32(e.crc);
    }
}

static bool xrr_read_config_manifest(XrrReader& rd, xr_vector<XrrCfgFileEntry>& out)
{
    const u32 count = rd.r_u32();
    // Sanity bound — a config tree has a few thousand files, not millions.
    if (!rd.good() || count > 65535)
        return false;
    // Bound the reserve by what the payload could actually encode (≥6 B per
    // entry: u16 name length + u32 crc) — `count` alone is wire-controlled and
    // this parses pre-auth, so it must not commit a large allocation on its own.
    const u32 plausible = static_cast<u32>(rd.remaining() / 6);
    out.reserve(count < plausible ? count : plausible);
    for (u32 i = 0; i < count; ++i)
    {
        XrrStrView name = rd.r_str();
        const u32  crc  = rd.r_u32();
        if (!rd.good())
            return false;
        out.push_back({ xr_string(name.ptr, name.len), crc });
    }
    // The differ merges two sorted lists; the local manifest is map-sorted by
    // construction, the remote order is wire-controlled — sort, don't trust it.
    std::sort(out.begin(), out.end(),
              [](const XrrCfgFileEntry& a, const XrrCfgFileEntry& b) { return a.name < b.name; });
    return true;
}

// Log the per-file differences between this install's manifest and a remote
// one. Wording is relative to THIS machine, so the same function reads
// correctly in both the host's log (remote_label="peer") and the peer's
// (remote_label="host").
static void xrr_log_config_manifest_diff(const xr_vector<XrrCfgFileEntry>& remote,
                                         pcstr remote_label)
{
    const auto& local = xrr_local_config_manifest();

    u32 n_differ = 0, n_missing = 0, n_extra = 0, lines = 0;
    constexpr u32 MAX_LINES = 60;  // two unrelated modpacks would flood the log

    size_t i = 0, j = 0;
    while (i < local.size() || j < remote.size())
    {
        int cmp;
        if (i >= local.size())
            cmp = 1;
        else if (j >= remote.size())
            cmp = -1;
        else
            cmp = local[i].name.compare(remote[j].name);

        if (cmp == 0)
        {
            if (local[i].crc != remote[j].crc)
            {
                ++n_differ;
                if (lines < MAX_LINES)
                {
                    ++lines;
                    Msg("![xrRazom] cfg-diff: DIFFERS   %s", local[i].name.c_str());
                }
            }
            ++i; ++j;
        }
        else if (cmp < 0)
        {
            ++n_extra;
            if (lines < MAX_LINES)
            {
                ++lines;
                Msg("![xrRazom] cfg-diff: ONLY HERE %s (the %s doesn't have it)",
                    local[i].name.c_str(), remote_label);
            }
            ++i;
        }
        else
        {
            ++n_missing;
            if (lines < MAX_LINES)
            {
                ++lines;
                Msg("![xrRazom] cfg-diff: NOT HERE  %s (the %s has it, this install doesn't)",
                    remote[j].name.c_str(), remote_label);
            }
            ++j;
        }
    }

    const u32 total = n_differ + n_missing + n_extra;
    if (total > lines)
        Msg("![xrRazom] cfg-diff: ... and %u more (capped at %u lines)", total - lines, MAX_LINES);
    if (total == 0)
        Msg("![xrRazom] cfg-diff: fingerprints differ but no per-file difference found — "
            "the mismatch comes from config data the manifest can't attribute to a file "
            "(e.g. an item-less section); please report this");
    Msg("![xrRazom] cfg-diff vs %s: %u differ, %u missing here, %u extra here "
        "(%u files here, %u on the %s)",
        remote_label, n_differ, n_missing, n_extra,
        (u32)local.size(), (u32)remote.size(), remote_label);
}

// ── Spawn-file (world) fingerprint ───────────────────────────────────────────
// all.spawn isn't covered by the config fingerprint above, yet both machines
// build their static world from it; a divergent file makes id N silently mean
// a different object on each machine (every adopt falls back, unexplained).
// Hashed from the spawn header (version + both GUIDs + counts), the same
// fields CALifeSpawnRegistry::load already validates a save's GUID against.
//
// Read from the file, not a loaded registry, so the peer — at the main menu,
// no alife yet — can compute it before sending HELLO. Fails open: an
// unreadable file yields 0 and only disables the check (loud log); this is a
// mismatch detector, not an entitlement gate.
static u32 xrr_local_spawn_fingerprint()
{
    static bool s_done = false;
    static u32  s_fp   = 0;
    if (s_done)
        return s_fp;
    s_done = true;

    // "all" is the spawn name Anomaly always boots with — the menu issues
    // `start server(all/single/alife/new)` — and it is what a save reload
    // resolves to as well.
    string_path file_name;
    if (!FS.exist(file_name, "$game_spawn$", "all", ".spawn"))
    {
        Msg("![xrRazom] spawn fingerprint: all.spawn not found — world check DISABLED");
        return 0;
    }

    IReader* file = FS.r_open(file_name);
    if (!file)
    {
        Msg("![xrRazom] spawn fingerprint: cannot open %s — world check DISABLED", file_name);
        return 0;
    }

    if (IReader* chunk = file->open_chunk(0))
    {
        // Read raw, not via CALifeSpawnHeader::load — its version check is an
        // R_ASSERT2 (live in release) that would CTD a peer on an older
        // engine's all.spawn instead of failing the handshake cleanly.
        //
        // Layout (alife_spawn_registry_header.cpp): u32 version, xrGUID guid,
        // xrGUID graph_guid, u32 count, u32 level_count = 44 bytes.
        constexpr u32 HEADER_BYTES = 4 + 16 + 16 + 4 + 4;
        if (chunk->length() >= (int)HEADER_BYTES)
        {
            const u8* p = static_cast<const u8*>(chunk->pointer());
            s_fp = crc32(p, HEADER_BYTES, 0);

            u32 version = 0, count = 0, levels = 0;
            std::memcpy(&version, p,      sizeof(version));
            std::memcpy(&count,   p + 36, sizeof(count));
            std::memcpy(&levels,  p + 40, sizeof(levels));
            Msg("[xrRazom] spawn fingerprint: %08x (version %u, %u spawn points, %u levels)",
                s_fp, version, count, levels);
        }
        else
            Msg("![xrRazom] spawn fingerprint: header chunk is %d bytes, expected >= %u "
                "— world check DISABLED", chunk->length(), HEADER_BYTES);
        chunk->close();
    }
    else
        Msg("![xrRazom] spawn fingerprint: %s has no header chunk — world check DISABLED",
            file_name);

    FS.r_close(file);
    return s_fp;
}

void xrr_send_hello(HSteamNetConnection conn, u64 snetid, pcstr nickname)
{
    XrrWriter w;
    w.w_u8(XRR_PROTOCOL_VERSION);
    w.w_str(XRR_MOD_VERSION);  // mod_version
    w.w_u32(0);             // capabilities (reserved)
    w.w_u64(snetid);
    w.w_str(nickname);
    w.w_u32(xrr_local_config_fingerprint());
    w.w_u32(xrr_msg_table_fingerprint());  // slot-table row order — it IS the wire values
    w.w_u32(XrrPstorEssentials::sections_crc());  // task-ltx view — not covered by the fingerprint above
    w.w_u32(xrr_local_spawn_fingerprint());
    xrr_write_config_manifest(w);  // ~tens of KB, once per join attempt
    XrrRpcDispatcher::send_reliable(conn, XrrMsgType::HELLO, w.buf);
}

void xrr_handshake_log_identity()
{
    Msg("[xrRazom] mod v%s, protocol %u", XRR_MOD_VERSION, XRR_PROTOCOL_VERSION);
    Msg("[xrRazom] config fingerprint: %08x (%u files in manifest)",
        xrr_local_config_fingerprint(), (u32)xrr_local_config_manifest().size());
    Msg("[xrRazom] message table fingerprint: %08x", xrr_msg_table_fingerprint());
    XrrPstorEssentials::sections_crc();  // logs its own line
    xrr_local_spawn_fingerprint();  // logs its own line
}

void xrr_on_mods_diff_received(const xr_vector<u8>& raw)
{
    if (raw.size() <= 1)
        return;
    XrrReader rd(raw.data() + 1, raw.size() - 1);
    xr_vector<XrrCfgFileEntry> host_manifest;
    if (!xrr_read_config_manifest(rd, host_manifest) || !rd.good())
    {
        Msg("![xrRazom] HELLO_MODS_DIFF: malformed manifest");
        return;
    }
    Msg("![xrRazom] host rejected the join: mod config mismatch — differences vs the host:");
    xrr_log_config_manifest_diff(host_manifest, "host");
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

    // Close reasons are string-table TOKENS, not prose — the reason crosses the
    // wire raw, so the PEER translates it (game.translate_string in the menu
    // display paths). Free-text reasons pass through translate_string unchanged.

    // Version gate runs on the leading byte alone: everything after it is that
    // build's wire format, so parsing a stale HELLO to the end would misreport
    // a version skew as "malformed".
    u8 proto_ver = rd.r_u8();
    if (proto_ver != XRR_PROTOCOL_VERSION)
    {
        Msg("[xrRazom] HELLO rejected: protocol version mismatch (got %u, want %u)",
            proto_ver, XRR_PROTOCOL_VERSION);
        // Placeholder nick: the rest of the HELLO is the stale build's wire
        // format, so the nickname cannot be parsed here — the host still wants
        // to know somebody with the wrong version tried to join.
        mgr.queue_join_notice("player", "reject", "ui_xrr_version_mismatch");
        SteamNetworkingSockets()->CloseConnection(conn, 0, "ui_xrr_version_mismatch", false);
        return;
    }

    XrrStrView mod_ver   = rd.r_str();
    u32        caps      = rd.r_u32();
    u64        peer_id   = rd.r_u64();
    XrrStrView nickname  = rd.r_str();
    u32        cfg_hash  = rd.r_u32();
    u32        tbl_hash  = rd.r_u32();
    u32        task_ltx_crc = rd.r_u32();
    u32        spawn_hash = rd.r_u32();
    xr_vector<XrrCfgFileEntry> peer_manifest;
    const bool manifest_ok = xrr_read_config_manifest(rd, peer_manifest);
    (void)caps;

    if (!rd.good() || !manifest_ok)
    {
        Msg("[xrRazom] Malformed HELLO from peer");
        SteamNetworkingSockets()->CloseConnection(conn, 0, "bad hello", false);
        return;
    }

    xr_string nick_str(nickname.ptr, nickname.len);
    // Host-local notice text only — an unnamed peer still deserves a tip.
    pcstr notice_nick = nick_str.empty() ? "player" : nick_str.c_str();

    // Slot-table skew. The version byte above only moves when someone bumps it;
    // this one is derived from the table itself, so a build that added or moved
    // a message cannot forget it. Every message after HELLO would be numbered
    // differently, so there is nothing safe to do but refuse — and the peer
    // needs the same wording it gets for a version skew, because from where the
    // player sits that is exactly what this is.
    if (tbl_hash != xrr_msg_table_fingerprint())
    {
        Msg("[xrRazom] HELLO rejected: message table mismatch (peer=%08x host=%08x)",
            tbl_hash, xrr_msg_table_fingerprint());
        mgr.queue_join_notice(notice_nick, "reject", "ui_xrr_version_mismatch");
        SteamNetworkingSockets()->CloseConnection(conn, 0, "ui_xrr_version_mismatch", false);
        return;
    }

    if (cfg_hash != xrr_local_config_fingerprint())
    {
        Msg("[xrRazom] HELLO rejected: config mismatch (peer=%08x host=%08x) — diff follows",
            cfg_hash, xrr_local_config_fingerprint());
        xrr_log_config_manifest_diff(peer_manifest, "peer");

        // Mirror the diff into the peer's log too: send our manifest back and
        // close with linger so the reliable message flushes before the
        // connection dies. The peer consumes it at receive time (see
        // xrr_on_mods_diff_received).
        XrrWriter w;
        xrr_write_config_manifest(w);
        XrrRpcDispatcher::send_reliable(conn, XrrMsgType::HELLO_MODS_DIFF, w.buf);
        mgr.queue_join_notice(notice_nick, "reject", "ui_xrr_mods_mismatch");
        SteamNetworkingSockets()->CloseConnection(conn, 0, "ui_xrr_mods_mismatch", true);
        return;
    }
    // task_manager.ltx (+ tm_*/mod_task_manager_* overlays) isn't part of
    // pSettings, so it's invisible to cfg_hash above — a mismatch here is still
    // a mod mismatch from the player's perspective, so it reuses that reason
    // string rather than minting a new locale key. See XrrPstorEssentials::
    // sections_crc (xrr_pstor_essentials.cpp) for what's hashed.
    const u32 host_task_crc = XrrPstorEssentials::sections_crc();
    if (task_ltx_crc != host_task_crc)
    {
        Msg("[xrRazom] HELLO rejected: task-ltx mismatch (peer=%08x host=%08x)",
            task_ltx_crc, host_task_crc);
        mgr.queue_join_notice(notice_nick, "reject", "ui_xrr_mods_mismatch");
        SteamNetworkingSockets()->CloseConnection(conn, 0, "ui_xrr_mods_mismatch", false);
        return;
    }
    // Separate rejection reason from the config mismatch: the remedy differs —
    // no addon toggle fixes a spawn-file divergence, it needs the same build.
    const u32 host_spawn = xrr_local_spawn_fingerprint();
    if (!spawn_hash || !host_spawn)
        Msg("![xrRazom] HELLO: world check SKIPPED (peer=%08x host=%08x — one side could not read all.spawn)",
            spawn_hash, host_spawn);
    else if (spawn_hash != host_spawn)
    {
        Msg("[xrRazom] HELLO rejected: world (all.spawn) mismatch (peer=%08x host=%08x)",
            spawn_hash, host_spawn);
        mgr.queue_join_notice(notice_nick, "reject", "ui_xrr_world_mismatch");
        SteamNetworkingSockets()->CloseConnection(conn, 0, "ui_xrr_world_mismatch", false);
        return;
    }

    XrrPlayerManager& players = *mgr.get_player_manager();

    // A peer claiming the host's own id is a cloned install: in GNS (no-Steam)
    // mode the identity lives in appdata\xrrazom_lan_id.bin, which a
    // copy-the-whole-install setup duplicates. Accepting it strands the peer —
    // every "is this me?" test downstream answers yes, so the host never sends
    // the join bundle and the peer sits on the connecting screen forever.
    if (peer_id == mgr.get_my_snetid())
    {
        Msg("[xrRazom] HELLO rejected: peer id %llu is the host's own id (cloned install)", peer_id);
        mgr.queue_join_notice(notice_nick, "reject", "ui_xrr_duplicate_identity");
        SteamNetworkingSockets()->CloseConnection(conn, 0, "ui_xrr_duplicate_identity", false);
        return;
    }

    // Ignore duplicate HELLO from already-registered peer.
    for (const auto& p : players.peers())
    {
        if (p.netid == peer_id)
        {
            Msg("[xrRazom] HELLO from already-known peer %llu (%s) — ignored", peer_id, nick_str.c_str());
            return;
        }
    }

    // max_players is the peer slot count (the host is not counted), so peers cap at max.
    const int cap = mgr.max_players();
    if (cap > 0 && static_cast<int>(players.peers().size()) >= cap)
    {
        Msg("[xrRazom] HELLO rejected: session full (%d peers, max_players=%d)",
            (int)players.peers().size(), cap);
        mgr.queue_join_notice(notice_nick, "reject", "ui_xrr_session_full");
        SteamNetworkingSockets()->CloseConnection(conn, 0, "ui_xrr_session_full", false);
        return;
    }

    // Reject if nickname is in use by an active peer.
    for (const auto& p : players.peers())
    {
        if (_stricmp(p.nickname.c_str(), nick_str.c_str()) == 0)
        {
            Msg("[xrRazom] HELLO rejected: nickname '%s' already taken", nick_str.c_str());
            mgr.queue_join_notice(notice_nick, "reject", "ui_xrr_nickname_taken");
            SteamNetworkingSockets()->CloseConnection(conn, 0, "ui_xrr_nickname_taken", false);
            return;
        }
    }
    if (_stricmp(mgr.get_nickname(), nick_str.c_str()) == 0)
    {
        Msg("[xrRazom] HELLO rejected: nickname '%s' matches host", nick_str.c_str());
        mgr.queue_join_notice(notice_nick, "reject", "ui_xrr_nickname_taken");
        SteamNetworkingSockets()->CloseConnection(conn, 0, "ui_xrr_nickname_taken", false);
        return;
    }

    players.add_peer(peer_id, conn, nick_str.c_str());
    mgr.peer_db().ensure(nick_str.c_str(), peer_id);
    Msg("[xrRazom] HELLO accepted: peer_id=%llu nick=%s mod=v%.*s",
        peer_id, nick_str.c_str(), (int)mod_ver.len, mod_ver.ptr);

    // Host-authored MCM values, before the Lua notify below — that one leads to
    // SHOW_START, and on the single ordered reliable stream the snapshot must
    // reach the peer's C++ while it is still at the menu, so the join's fresh
    // Lua VM already has them when its mods read at module load.
    XrrMcmSync::send_snapshot(conn, peer_id);

    if (L)
    {
        xrr_lua_push_u64_str(L, peer_id);   // see xrr_lua_call.h — preserves all 64 bits
        lua_pushlstring(L, nickname.ptr, nickname.len);
        xrr_lua_call_safe(L, "OnPlayerConnected", 2);
    }
}
