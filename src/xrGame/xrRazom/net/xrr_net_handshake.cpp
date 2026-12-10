#include "stdafx.h"
#include "pch_script.h"
#include "xrr_net_handshake.h"
#include "xrr_net_manager.h"
#include "xrr_net_rpc.h"
#include "xrr_send.h"
#include "xrr_host_transition.h"
#include "../core/xrr_lifetime.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_script_rewrite.h"
#include "../sync/xrr_mcm_sync.h"
#include "../sync/xrr_pstor_essentials.h"
#include "../sync/xrr_rename_sync.h"
#include "xrr_transport.h"
#include "string_table.h"
#include <cstring>
#include <algorithm>

// Bump on any change to an existing message's payload, to which objects a message
// carries, or to HELLO's own shape. The message set needs no bump: HELLO's
// message-table fingerprint covers it.
static constexpr u8 XRR_PROTOCOL_VERSION = 162;

// HELLO_MODS_DIFF's leading byte: which check the host is reporting. The config
// kinds carry the host's manifest, the world kind the host's spawn fingerprint.
enum : u8
{
    XRR_DIFF_CONFIG_REJECTED = 0,
    XRR_DIFF_CONFIG_WAIVED   = 1,
    XRR_DIFF_WORLD_REJECTED  = 2,
};

// XRR_BUILD_TAG is set by the build scripts (lib\xrr-compile.ps1), empty only in a release.
// The host rejects any HELLO whose whole version differs: builds can differ in code
// without a protocol change.
#ifndef XRR_BUILD_TAG
#define XRR_BUILD_TAG ""
#endif
static constexpr pcstr XRR_MOD_VERSION = "1.5" XRR_BUILD_TAG;

pcstr xrr_mod_version()
{
    return XRR_MOD_VERSION;
}

static u32 xrr_crc_str(pcstr text, u32 crc)
{
    return text ? crc32(text, (u32)xr_strlen(text), crc) : crc;
}

static u32 xrr_crc_section(const CInifile::Sect& sect, u32 crc)
{
    crc = xrr_crc_str(sect.Name.c_str(), crc);
    for (const CInifile::Item& item : sect.Data)
    {
        crc = xrr_crc_str(item.first.c_str(), crc);
        crc = xrr_crc_str(item.second.c_str(), crc);
    }
    return crc;
}

// sections() is sorted, so iteration order matches across machines.
static u32 xrr_crc_ini(const CInifile& ini, u32 crc)
{
    for (const CInifile::Sect& sect : ini.sections())
    {
        // The per-install display language; the only language-varying section.
        pcstr sn = sect.Name.c_str();
        if (sn && xr_strcmp(sn, "string_table") == 0)
            continue;
        crc = xrr_crc_section(sect, crc);
    }
    return crc;
}

struct XrrCfgFileEntry
{
    xr_string name;
    u32       crc;
};

// The load-time script rewrites: config read outside pSettings. Hashed parsed, so
// line endings and comments don't count.
static const xr_vector<XrrCfgFileEntry>& xrr_rewrite_files_manifest()
{
    static xr_vector<XrrCfgFileEntry> s_entries;
    static bool s_done = false;
    if (s_done)
        return s_entries;
    s_done = true;

    xr_vector<xr_string> keys;
    xrr_rewrite_file_keys(keys);
    s_entries.reserve(keys.size());
    for (const xr_string& key : keys)
    {
        string_path path;
        FS.update_path(path, "$game_config$", key.c_str());
        s_entries.push_back({ key, xrr_crc_ini(CInifile(path), 0) });
    }
    Msg("[xrRazom][rewrite] %u file(s) folded into the config fingerprint", (u32)s_entries.size());
    return s_entries;
}

// CRC32 over the merged pSettings, immutable after engine init.
static u32 xrr_local_config_fingerprint()
{
    static bool s_done = false;
    static u32  s_fp   = 0;
    if (s_done)
        return s_fp;

    u32 crc = 0;
    if (pSettings)
        crc = xrr_crc_ini(*pSettings, crc);

    // The same per-file CRC the manifest carries, so a diff names the file.
    for (const XrrCfgFileEntry& entry : xrr_rewrite_files_manifest())
    {
        crc = xrr_crc_str(entry.name.c_str(), crc);
        crc = crc32(&entry.crc, sizeof(entry.crc), crc);
    }

    s_fp   = crc;
    s_done = true;
    return s_fp;
}

// Per-file config manifest, diffed on a fingerprint mismatch to name the files:
// the ini loader's byte CRC of every file it opened (a DIFFERS line means the
// bytes differ, not that another file took its keys), plus the rewrite files.
static const xr_vector<XrrCfgFileEntry>& xrr_local_config_manifest()
{
    static xr_vector<XrrCfgFileEntry> s_manifest;
    static bool s_done = false;
    if (s_done)
        return s_manifest;
    s_done = true;

    if (pSettings)
    {
        for (const auto& kv : pSettings->loaded_files())
        {
            // Per-install display language, like [string_table] above.
            if (kv.first == "localization.ltx")
                continue;
            s_manifest.push_back({ kv.first, kv.second.crc });
        }
    }
    const auto& rewrites = xrr_rewrite_files_manifest();
    s_manifest.insert(s_manifest.end(), rewrites.begin(), rewrites.end());

    // The differ merges on name order.
    std::sort(s_manifest.begin(), s_manifest.end(),
              [](const XrrCfgFileEntry& first, const XrrCfgFileEntry& second) { return first.name < second.name; });
    return s_manifest;
}

static void xrr_write_config_manifest(XrrWriter& writer)
{
    const auto& man = xrr_local_config_manifest();
    writer.w_u32(static_cast<u32>(man.size()));
    for (const auto& entry : man)
    {
        writer.w_str(entry.name.c_str());
        writer.w_u32(entry.crc);
    }
}

static bool xrr_read_config_manifest(XrrReader& rd, xr_vector<XrrCfgFileEntry>& out)
{
    const u32 count = rd.r_u32();
    if (!rd.good() || count > 65535)
        return false;
    // Parsed pre-auth: reserve only what the payload can encode (>= 6 B per entry).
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
    // The differ needs sorted input; the wire order is untrusted.
    std::sort(out.begin(), out.end(),
              [](const XrrCfgFileEntry& first, const XrrCfgFileEntry& second) { return first.name < second.name; });
    return true;
}

// The archive is named so a player does not compare an MO2 folder copy the
// engine never reads.
struct XrrCfgFileWhere
{
    u32       size;
    xr_string path;
    xr_string archive;  // " [<db path>]", or empty for a loose file
};

static XrrCfgFileWhere xrr_cfg_file_where(const xr_string& key)
{
    XrrCfgFileWhere where;
    where.size = 0;

    bool loaded = false;
    if (pSettings)
    {
        const auto& files = pSettings->loaded_files();
        const auto it = files.find(key);
        if (it != files.end())
        {
            loaded = true;
            where.size = it->second.size;
            where.path = it->second.path.c_str();
        }
    }
    if (!loaded)
    {
        // A rewrite file: its key is the $game_config$-relative path.
        string_path path;
        FS.update_path(path, "$game_config$", key.c_str());
        where.path = path;
    }

    // exist() does not fold case the way r_open() does; unfolded, an archived file reads as loose.
    string_path lower;
    xr_strcpy(lower, sizeof(lower), where.path.c_str());
    xr_strlwr(lower);
    const CLocatorAPI::file* file = FS.exist(lower);
    if (file && !loaded)
        where.size = file->size_real;
    if (file && file->vfs != u32(-1) && file->vfs < FS.m_archives.size())
    {
        where.archive = " [";
        where.archive += FS.m_archives[file->vfs].path.c_str();
        where.archive += "]";
    }
    return where;
}

static void xrr_log_config_manifest_diff(const xr_vector<XrrCfgFileEntry>& remote,
                                         pcstr remote_label)
{
    const auto& local = xrr_local_config_manifest();

    u32 n_differ = 0, n_missing = 0, n_extra = 0, lines = 0;
    constexpr u32 MAX_LINES = 60;  // two unrelated modpacks would flood the log

    size_t i = 0, remote_index = 0;
    while (i < local.size() || remote_index < remote.size())
    {
        int cmp;
        if (i >= local.size())
            cmp = 1;
        else if (remote_index >= remote.size())
            cmp = -1;
        else
            cmp = local[i].name.compare(remote[remote_index].name);

        if (cmp == 0)
        {
            if (local[i].crc != remote[remote_index].crc)
            {
                ++n_differ;
                if (lines < MAX_LINES)
                {
                    ++lines;
                    const XrrCfgFileWhere where = xrr_cfg_file_where(local[i].name);
                    Msg("![xrRazom] cfg-diff: DIFFERS   %s  here %08x %u B, %s %08x — %s%s",
                        local[i].name.c_str(), local[i].crc, where.size,
                        remote_label, remote[remote_index].crc, where.path.c_str(), where.archive.c_str());
                }
            }
            ++i; ++remote_index;
        }
        else if (cmp < 0)
        {
            ++n_extra;
            if (lines < MAX_LINES)
            {
                ++lines;
                const XrrCfgFileWhere where = xrr_cfg_file_where(local[i].name);
                Msg("![xrRazom] cfg-diff: ONLY HERE %s  here %08x %u B (the %s doesn't have it) — %s%s",
                    local[i].name.c_str(), local[i].crc, where.size,
                    remote_label, where.path.c_str(), where.archive.c_str());
            }
            ++i;
        }
        else
        {
            ++n_missing;
            if (lines < MAX_LINES)
            {
                ++lines;
                Msg("![xrRazom] cfg-diff: NOT HERE  %s  %s %08x (the %s has it, this install doesn't)",
                    remote[remote_index].name.c_str(), remote_label, remote[remote_index].crc, remote_label);
            }
            ++remote_index;
        }
    }

    const u32 total = n_differ + n_missing + n_extra;
    if (total > lines)
        Msg("![xrRazom] cfg-diff: ... and %u more (capped at %u lines)", total - lines, MAX_LINES);
    if (total == 0)
        Msg("![xrRazom] cfg-diff: fingerprints differ but every loaded config file is "
            "byte-identical — the merged config differs while no file does, which should "
            "not happen; please report this");
    Msg("![xrRazom] cfg-diff vs %s: %u differ, %u missing here, %u extra here "
        "(%u files here, %u on the %s)",
        remote_label, n_differ, n_missing, n_extra,
        (u32)local.size(), (u32)remote.size(), remote_label);
}

// Everything CALifeSpawnRegistry::load assembles onto all.spawn: spawn_overlays.ltx
// (+ DLTX mods), level packs and per-level *.spawn / *.game fragments, and the
// game.ltx level rows whose offsets it syncs. None of it is in pSettings.
static u32 xrr_spawn_assembly_crc(u32 crc)
{
    string_path overlay;
    FS.update_path(overlay, "$game_config$", "spawn_overlays.ltx");
    if (FS.exist(overlay))
        crc = xrr_crc_ini(CInifile(overlay, TRUE), crc);

    for (pcstr mask : { "*.spawn", "*.game" })
    {
        FS_FileSet files;
        FS.file_list(files, "$game_spawn$", FS_ListFiles, mask);
        for (const auto& entry : files)
        {
            if (!xr_strcmp(entry.name.c_str(), "all.spawn"))
                continue;
            IReader* file = FS.r_open("$game_spawn$", entry.name.c_str());
            if (!file)
                continue;
            crc = xrr_crc_str(entry.name.c_str(), crc);
            crc = crc32(file->pointer(), file->length(), crc);
            FS.r_close(file);
        }
    }

    // Only the keys the spawn assembly reads, so a weather/music edit still joins.
    if (pGameIni && pGameIni->section_exist("levels"))
    {
        for (const CInifile::Item& level : pGameIni->r_section("levels").Data)
        {
            pcstr sect = level.first.c_str();
            crc = xrr_crc_str(sect, crc);
            if (!sect || !pGameIni->section_exist(sect))
                continue;
            for (pcstr key : { "name", "id", "offset" })
                if (pGameIni->line_exist(sect, key))
                    crc = xrr_crc_str(pGameIni->r_string(sect, key), crc);
        }
    }
    return crc;
}

// The assembled world: a divergent spawn makes id N mean a different object on
// each machine. Read from the files so a peer at the main menu can compute it;
// 0 = all.spawn unreadable, which disables the check rather than rejecting.
static u32 xrr_local_spawn_fingerprint()
{
    static bool s_done = false;
    static u32  s_fp   = 0;
    if (s_done)
        return s_fp;
    s_done = true;

    // Anomaly always boots, and reloads saves, with the spawn named "all".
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
        // Raw, not CALifeSpawnHeader::load: its version R_ASSERT2 would CTD on an
        // older engine's all.spawn. u32 version, GUID, graph GUID, u32 count, u32 levels.
        constexpr u32 HEADER_BYTES = 4 + 16 + 16 + 4 + 4;
        if (chunk->length() >= (int)HEADER_BYTES)
        {
            const u8* header = static_cast<const u8*>(chunk->pointer());
            const u32 base = crc32(header, HEADER_BYTES, 0);
            s_fp = xrr_spawn_assembly_crc(base);

            u32 version = 0, count = 0, levels = 0;
            std::memcpy(&version, header,      sizeof(version));
            std::memcpy(&count,   header + 36, sizeof(count));
            std::memcpy(&levels,  header + 40, sizeof(levels));
            Msg("[xrRazom] spawn fingerprint: %08x (all.spawn %08x: version %u, %u spawn points, %u levels)",
                s_fp, base, version, count, levels);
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
    XrrWriter writer;
    writer.w_u8(XRR_PROTOCOL_VERSION);
    writer.w_str(XRR_MOD_VERSION);
    writer.w_u32(0);             // capabilities (reserved)
    writer.w_u64(snetid);
    writer.w_str(nickname);
    writer.w_u32(xrr_local_config_fingerprint());
    writer.w_u32(xrr_msg_table_fingerprint());
    writer.w_u32(XrrPstorEssentials::sections_crc());  // task ltx is outside pSettings
    writer.w_u32(xrr_local_spawn_fingerprint());
    xrr_write_config_manifest(writer);  // ~tens of KB
    XrrRpcDispatcher::send_reliable(conn, XrrMsgType::HELLO, writer.buf);
}

void xrr_handshake_log_identity()
{
    Msg("[xrRazom] mod v%s, protocol %u", XRR_MOD_VERSION, XRR_PROTOCOL_VERSION);
    Msg("[xrRazom] config fingerprint: %08x (%u files in manifest)",
        xrr_local_config_fingerprint(), (u32)xrr_local_config_manifest().size());
    Msg("[xrRazom] message table fingerprint: %08x", xrr_msg_table_fingerprint());
    XrrPstorEssentials::sections_crc();
    xrr_local_spawn_fingerprint();
}

void xrr_on_mods_diff_received(const xr_vector<u8>& raw)
{
    if (raw.size() <= 1)
        return;
    XrrReader rd(raw.data() + 1, raw.size() - 1);
    const u8 kind = rd.r_u8();
    if (kind == XRR_DIFF_WORLD_REJECTED)
    {
        const u32 host_spawn = rd.r_u32();
        if (!rd.good())
        {
            Msg("![xrRazom] HELLO_MODS_DIFF: malformed world fingerprint");
            return;
        }
        Msg("![xrRazom] host rejected the join: world (all.spawn, spawn overlays/packs, game.ltx levels) "
            "mismatch (here=%08x host=%08x) — compare the 'spawn fingerprint:' line in both logs",
            xrr_local_spawn_fingerprint(), host_spawn);
        return;
    }
    const bool waived = kind == XRR_DIFF_CONFIG_WAIVED;
    xr_vector<XrrCfgFileEntry> host_manifest;
    if (!xrr_read_config_manifest(rd, host_manifest) || !rd.good())
    {
        Msg("![xrRazom] HELLO_MODS_DIFF: malformed manifest");
        return;
    }
    if (waived)
        Msg("![xrRazom] host WAIVED the mod check (xrr_skip_mod_check): UNSUPPORTED session — "
            "differences vs the host:");
    else
        Msg("![xrRazom] host rejected the join: mod config mismatch — differences vs the host:");
    xrr_log_config_manifest_diff(host_manifest, "host");
}

static void answer_hello(lua_State* L, HSteamNetConnection conn,
                         const xr_vector<u8>& raw,
                         XrrNetManager& mgr)
{
    // An unreadable HELLO comes from a skewed build, so the player gets the version wording.
    if (raw.size() <= 1)
    {
        Msg("[xrRazom] Empty HELLO from peer — closing");
        SteamNetworkingSockets()->CloseConnection(conn, 0, "ui_xrr_version_mismatch", false);
        return;
    }
    XrrReader rd(raw.data() + 1, raw.size() - 1);
    const STRING_VALUE unknown_nick = CStringTable().translate("ui_xrr_join_unknown_player");

    // Gated on the leading byte alone: the rest is the other build's wire format.
    u8 proto_ver = rd.r_u8();
    if (proto_ver != XRR_PROTOCOL_VERSION)
    {
        Msg("[xrRazom] HELLO rejected: protocol version mismatch (got %u, want %u)",
            proto_ver, XRR_PROTOCOL_VERSION);
        mgr.queue_join_notice(unknown_nick.c_str(), "reject", "ui_xrr_version_mismatch");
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
        SteamNetworkingSockets()->CloseConnection(conn, 0, "ui_xrr_version_mismatch", false);
        return;
    }

    xr_string nick_str(nickname.ptr, nickname.len);
    pcstr notice_nick = nick_str.empty() ? unknown_nick.c_str() : nick_str.c_str();

    // To the player a slot-table skew is a version skew, so it gets that wording.
    if (tbl_hash != xrr_msg_table_fingerprint())
    {
        Msg("[xrRazom] HELLO rejected: message table mismatch (peer=%08x host=%08x)",
            tbl_hash, xrr_msg_table_fingerprint());
        mgr.queue_join_notice(notice_nick, "reject", "ui_xrr_version_mismatch");
        SteamNetworkingSockets()->CloseConnection(conn, 0, "ui_xrr_version_mismatch", false);
        return;
    }

    if (mod_ver.len != xr_strlen(XRR_MOD_VERSION) || std::memcmp(mod_ver.ptr, XRR_MOD_VERSION, mod_ver.len) != 0)
    {
        Msg("[xrRazom] HELLO rejected: build mismatch (peer=%.*s host=%s)",
            (int)mod_ver.len, mod_ver.ptr, XRR_MOD_VERSION);
        mgr.queue_join_notice(notice_nick, "reject", "ui_xrr_version_mismatch");
        SteamNetworkingSockets()->CloseConnection(conn, 0, "ui_xrr_version_mismatch", false);
        return;
    }

    if (cfg_hash != xrr_local_config_fingerprint())
    {
        // Waived or not, both logs carry the diff, so an unsupported session is
        // recognisable from either machine's report.
        const bool waived = xrr_setting(XRR_SET_SKIP_MOD_CHECK);
        if (waived)
            Msg("![xrRazom] HELLO: config mismatch IGNORED (peer=%08x host=%08x) — "
                "xrr_skip_mod_check is on; UNSUPPORTED session, diff follows",
                cfg_hash, xrr_local_config_fingerprint());
        else
            Msg("[xrRazom] HELLO rejected: config mismatch (peer=%08x host=%08x) — diff follows",
                cfg_hash, xrr_local_config_fingerprint());
        xrr_log_config_manifest_diff(peer_manifest, "peer");

        XrrWriter writer;
        writer.w_u8(waived ? XRR_DIFF_CONFIG_WAIVED : XRR_DIFF_CONFIG_REJECTED);
        xrr_write_config_manifest(writer);
        xrr_send_to_conn(conn, XrrMsgType::HELLO_MODS_DIFF, writer.buf);
        if (!waived)
        {
            // Linger so the diff flushes before the connection dies.
            mgr.queue_join_notice(notice_nick, "reject", "ui_xrr_mods_mismatch");
            SteamNetworkingSockets()->CloseConnection(conn, 0, "ui_xrr_mods_mismatch", true);
            return;
        }
    }
    const u32 host_task_crc = XrrPstorEssentials::sections_crc();
    if (task_ltx_crc != host_task_crc)
    {
        Msg("[xrRazom] HELLO rejected: task-ltx mismatch (peer=%08x host=%08x)",
            task_ltx_crc, host_task_crc);
        mgr.queue_join_notice(notice_nick, "reject", "ui_xrr_mods_mismatch");
        SteamNetworkingSockets()->CloseConnection(conn, 0, "ui_xrr_mods_mismatch", false);
        return;
    }
    // Its own reason: no addon toggle fixes a spawn-file divergence.
    const u32 host_spawn = xrr_local_spawn_fingerprint();
    if (!spawn_hash || !host_spawn)
        Msg("![xrRazom] HELLO: world check SKIPPED (peer=%08x host=%08x — one side could not read all.spawn)",
            spawn_hash, host_spawn);
    else if (spawn_hash != host_spawn)
    {
        Msg("[xrRazom] HELLO rejected: world (all.spawn, spawn overlays/packs, game.ltx levels) mismatch (peer=%08x host=%08x)",
            spawn_hash, host_spawn);
        XrrWriter writer;
        writer.w_u8(XRR_DIFF_WORLD_REJECTED);
        writer.w_u32(host_spawn);
        xrr_send_to_conn(conn, XrrMsgType::HELLO_MODS_DIFF, writer.buf);
        // Linger so the fingerprint flushes before the connection dies.
        mgr.queue_join_notice(notice_nick, "reject", "ui_xrr_world_mismatch");
        SteamNetworkingSockets()->CloseConnection(conn, 0, "ui_xrr_world_mismatch", true);
        return;
    }

    XrrPlayerManager& players = *mgr.get_player_manager();

    // A cloned install copies the persistent LAN id (appdata\xrrazom_lan_id.bin);
    // accepted, the peer would hang on the connecting screen.
    if (peer_id == mgr.get_my_snetid())
    {
        Msg("[xrRazom] HELLO rejected: peer id %llu is the host's own id (cloned install)", peer_id);
        mgr.queue_join_notice(notice_nick, "reject", "ui_xrr_duplicate_identity");
        SteamNetworkingSockets()->CloseConnection(conn, 0, "ui_xrr_duplicate_identity", false);
        return;
    }

    for (const auto& info : players.peers())
    {
        if (info.netid == peer_id)
        {
            Msg("[xrRazom] HELLO from already-known peer %llu (%s) — ignored", peer_id, nick_str.c_str());
            return;
        }
    }

    // max_players does not count the host.
    const int cap = mgr.max_players();
    if (cap > 0 && static_cast<int>(players.peers().size()) >= cap)
    {
        Msg("[xrRazom] HELLO rejected: session full (%d peers, max_players=%d)",
            (int)players.peers().size(), cap);
        mgr.queue_join_notice(notice_nick, "reject", "ui_xrr_session_full");
        SteamNetworkingSockets()->CloseConnection(conn, 0, "ui_xrr_session_full", false);
        return;
    }

    // A peer sanitizes its own name, so a difference is a stale or hand-edited
    // install; "Bob " would pass the taken check as a look-alike of "Bob".
    if (nick_str.empty() || xrr_sanitize_player_name(nick_str.c_str()) != nick_str)
    {
        Msg("[xrRazom] HELLO rejected: nickname '%s' is not in canonical form", nick_str.c_str());
        mgr.queue_join_notice(notice_nick, "reject", "ui_xrr_nickname_taken");
        SteamNetworkingSockets()->CloseConnection(conn, 0, "ui_xrr_nickname_taken", false);
        return;
    }
    for (const auto& info : players.peers())
    {
        if (_stricmp(info.nickname.c_str(), nick_str.c_str()) == 0)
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

    // Before the Lua notify, which leads to SHOW_START: the join's fresh Lua VM
    // must already have the MCM values when its mods read them at module load.
    XrrMcmSync::send_snapshot(conn, peer_id);

    if (L)
    {
        xrr_lua_push_u64_str(L, peer_id);
        lua_pushlstring(L, nickname.ptr, nickname.len);
        xrr_lua_call_safe(L, "OnPlayerConnected", 2);
    }
}

// One per connection, its connection left open.
static XrrPerSession<xr_vector<XrrRawMessage>> s_held_hellos;
static bool                                    s_test_hold_hello = false;

// Null when the host can answer a HELLO, else why not. The answer is served from the
// live world (level, actor, PeerDb, id generator and leases), so that world must exist
// and no save load or transition may be replacing it.
static pcstr hello_wait_reason(const XrrNetManager& mgr)
{
    if (s_test_hold_hello)                      return "test hold";
    if (!xrr_host_transition().settled())       return "the host's world is being replaced";
    if (!mgr.is_game_loaded() || !xrr_world_ready()) return "the host has no live level";
    return nullptr;
}

void xrr_on_hello_received(lua_State* L, HSteamNetConnection conn,
                            const xr_vector<u8>& raw,
                            XrrNetManager& mgr)
{
    const pcstr reason = hello_wait_reason(mgr);
    if (!reason)
    {
        answer_hello(L, conn, raw, mgr);
        return;
    }
    xr_vector<XrrRawMessage>& held = *s_held_hellos;
    auto same = std::find_if(held.begin(), held.end(),
                             [conn](const XrrRawMessage& msg) { return msg.sender == conn; });
    if (same != held.end())
        same->data = raw;
    else
        held.push_back(XrrRawMessage{ conn, raw });
    Msg("[xrRazom] HELLO held: conn=%u — %s", conn, reason);
}

void xrr_release_held_hellos(lua_State* L, XrrNetManager& mgr)
{
    if (s_held_hellos->empty() || hello_wait_reason(mgr))
        return;
    // Swapped out first: an answer can end the session, which clears the list.
    xr_vector<XrrRawMessage> held;
    held.swap(*s_held_hellos);
    for (const XrrRawMessage& msg : held)
    {
        Msg("[xrRazom] HELLO released: conn=%u — the host's world is live", msg.sender);
        answer_hello(L, msg.sender, msg.data, mgr);
    }
}

void xrr_drop_held_hello(HSteamNetConnection conn)
{
    xr_vector<XrrRawMessage>& held = *s_held_hellos;
    auto same = std::find_if(held.begin(), held.end(),
                             [conn](const XrrRawMessage& msg) { return msg.sender == conn; });
    if (same == held.end())
        return;
    held.erase(same);
    Msg("[xrRazom] HELLO released: conn=%u — dropped, the connection closed while it was held", conn);
}

void xrr_test_hold_hello_cmd(pcstr args)
{
    int value = 0;
    if (args) sscanf(args, "%d", &value);
    s_test_hold_hello = value != 0;
    Msg("[xrRazom][test] HELLO hold %s", s_test_hold_hello ? "on" : "off");
}
