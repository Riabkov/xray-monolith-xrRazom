#include "stdafx.h"
#include "xrr_pstor_essentials.h"
#include "xrr_join_sync.h"
#include <cstring>

namespace
{

CInifile* s_task_ini      = nullptr;
// Not thread-safe: warmed on the main thread at net init, before the poll thread
// that sends HELLO exists, and never reset (the task ltx cannot change in-process).
bool      s_ready         = false;
u32       s_sections_crc  = 0;

bool ends_with(const char* k, size_t n, const char* suf, size_t suf_n)
{
    return n >= suf_n && std::memcmp(k + n - suf_n, suf, suf_n) == 0;
}

size_t task_base_len(const char* k, size_t n)
{
    if (ends_with(k, n, "_fetch_count", 12)) return n - 12;
    if (ends_with(k, n, "_fetch", 6))        return n - 6;
    return n;
}

const char* task_base(const char* k, size_t base_len, string256& buf)
{
    if (base_len == 0 || base_len >= sizeof(buf)) return nullptr;
    std::memcpy(buf, k, base_len);
    buf[base_len] = 0;
    return buf;
}

bool task_ltx_has(const char* k, size_t base_len)
{
    if (!s_task_ini) return false;
    string256 base;
    const char* b = task_base(k, base_len, base);
    return b && s_task_ini->section_exist(b);
}

void ensure_ready()
{
    if (s_ready) return;
    s_ready = true;

    // Task ids are its sections; tm_*.ltx arrive through its #includes.
    string_path fname;
    FS.update_path(fname, "$game_config$", "misc\\task\\task_manager.ltx");
    if (FS.exist(fname))
        s_task_ini = xr_new<CInifile>(fname, TRUE);

    // Every CInifile::Load sorts sections(), so the hash order matches across machines.
    if (s_task_ini)
    {
        for (const CInifile::Sect& sect : s_task_ini->sections())
        {
            pcstr sn = sect.Name.c_str();
            if (sn)
                s_sections_crc = crc32(sn, (u32)xr_strlen(sn), s_sections_crc);
        }
    }

    Msg("[xrRazom][PstorEssentials] classifier ready: task ltx %s (sections crc %08x)",
        s_task_ini ? "loaded" : "MISSING", s_sections_crc);
}

const char* const ESSENTIAL_LITERALS[] = {
    "task_target_anomaly",
    "task_target_anomaly_level",
    "task_target_anomaly_analyzed",
    "warfare_escort_task_smart",
    "base_defense_level",
    "zat_b30_days_cnt",
};

// Base Anomaly despite the prefix: drx_sl_* is axr_task_manager's storyline cursor,
// drx_df_*_relations the faction matrix game_relations persists.
struct Family { const char* prefix; const char* suffix; };

const Family ESSENTIAL_FAMILIES[] = {
    { "drx_sl_", nullptr },
    { "drx_df_", "_relations" },
};

bool family_matches(const Family& f, const char* k, size_t n)
{
    const size_t pn = std::strlen(f.prefix);
    const size_t sn = f.suffix ? std::strlen(f.suffix) : 0;
    if (n < pn + sn) return false;
    if (std::memcmp(k, f.prefix, pn) != 0) return false;
    return sn == 0 || ends_with(k, n, f.suffix, sn);
}

} // namespace

namespace XrrPstorEssentials
{

bool is_essential(const char* key, size_t len)
{
    ensure_ready();

    if (task_ltx_has(key, task_base_len(key, len))) return true;
    if (ends_with(key, len, "_target_id", 10)) return true;

    for (const char* lit : ESSENTIAL_LITERALS)
        if (std::strlen(lit) == len && std::memcmp(key, lit, len) == 0) return true;

    for (const Family& f : ESSENTIAL_FAMILIES)
        if (family_matches(f, key, len)) return true;

    return false;
}

bool is_task_id_key(const char* key, size_t len)
{
    ensure_ready();
    return task_ltx_has(key, task_base_len(key, len));
}

size_t task_id_base_len(const char* key, size_t len)
{
    return task_base_len(key, len);
}

bool is_local_task_key(const char* key, size_t len)
{
    ensure_ready();
    const size_t base_len = task_base_len(key, len);
    if (!task_ltx_has(key, base_len)) return false;
    string256 base;
    const char* b = task_base(key, base_len, base);
    return b && XrrJoinSync::xrr_task_is_local(b);
}

u32 sections_crc()
{
    ensure_ready();
    return s_sections_crc;
}

} // namespace XrrPstorEssentials
