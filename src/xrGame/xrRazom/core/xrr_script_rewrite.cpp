// Exact-string source rewrites applied as a script or require module loads,
// driven by $game_config$\xrr_rewrites\*.ltx: one section per script namespace or
// module name, quoted from_N / to_N pairs. Built for a mod's literal `id() == 0`
// player test, which no identity swap can rebind.
#include "stdafx.h"
#include "pch_script.h"
#include "xrr_engine_bridge.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace
{
struct Rewrite { std::string from, to; };

std::unordered_map<std::string, std::vector<Rewrite>> g_rewrites;
bool g_loaded = false;

std::string lowered(const char* s)
{
    std::string r = s ? s : "";
    for (char& c : r) c = (char)tolower((unsigned char)c);
    return r;
}

// CInifile stores a valueless `key =` as a null shared_str, so c_str() is null there.
std::string str_or_empty(const char* s) { return s ? s : ""; }

void load_rewrites()
{
    g_loaded = true;
    auto* files = FS.file_list_open("$game_config$", "xrr_rewrites\\", FS_RootOnly | FS_ListFiles);
    if (!files) return;
    for (auto it = files->begin(); it != files->end(); ++it)
    {
        const char* name = *it;
        std::string ln = lowered(name);
        if (ln.size() < 4 || ln.compare(ln.size() - 4, 4, ".ltx") != 0) continue;

        string_path path;
        FS.update_path(path, "$game_config$", (xr_string("xrr_rewrites\\") + name).c_str());
        CInifile ini(path);

        for (const CInifile::Sect& sect : ini.sections())
        {
            // from_N / to_N pair up by N; Data is sorted by key, not by N.
            std::map<int, Rewrite> pairs;
            for (const auto& item : sect.Data)
            {
                const char* key = item.first.c_str();
                int idx = 0;
                if (sscanf(key, "from_%d", &idx) == 1)
                    pairs[idx].from = str_or_empty(ini.r_string_wb(sect.Name, key).c_str());
                else if (sscanf(key, "to_%d", &idx) == 1)
                    pairs[idx].to = str_or_empty(ini.r_string_wb(sect.Name, key).c_str());
            }
            std::vector<Rewrite> sites;
            for (auto& p : pairs)
            {
                // A `to` may not add lines, so script error line numbers still match the file.
                if (p.second.from.empty() || p.second.to.empty() || p.second.to.find('\n') != std::string::npos)
                {
                    Msg("[xrRazom][rewrite] INSTALL FAILED: %s pair %d is empty or multi-line; section dropped",
                        sect.Name.c_str(), p.first);
                    sites.clear();
                    break;
                }
                sites.push_back(p.second);
            }
            if (sites.empty()) continue;
            std::vector<Rewrite>& all = g_rewrites[lowered(sect.Name.c_str())];
            all.insert(all.end(), sites.begin(), sites.end());
            Msg("[xrRazom][rewrite] %s: %u site(s) registered from %s", sect.Name.c_str(), (unsigned)sites.size(), name);
        }
    }
    FS.file_list_close(files);
}

const std::vector<Rewrite>* sites_for(const char* name)
{
    if (!g_loaded) load_rewrites();
    auto it = g_rewrites.find(lowered(name));
    return it == g_rewrites.end() ? nullptr : &it->second;
}

// All-or-nothing: on false `out` is partial and the caller loads the original.
bool apply_rewrites(const std::vector<Rewrite>& sites, const char* label, const char* src, size_t len, std::string& out)
{
    out.assign(src, len);
    for (const Rewrite& rw : sites)
    {
        size_t a = out.find(rw.from);
        if (a == std::string::npos)
        {
            Msg("[xrRazom][rewrite] INSTALL FAILED: %s lacks '%s'; file runs untouched", label, rw.from.c_str());
            return false;
        }
        if (out.find(rw.from, a + rw.from.size()) != std::string::npos)
        {
            Msg("[xrRazom][rewrite] INSTALL FAILED: %s matches '%s' more than once; file runs untouched", label, rw.from.c_str());
            return false;
        }
        out.replace(a, rw.from.size(), rw.to);
    }
    Msg("[xrRazom][rewrite] %s: %u site(s) rewritten", label, (unsigned)sites.size());
    return true;
}

// The stock Lua searcher's package.path walk.
bool read_module_source(lua_State* L, const char* modname, std::string& path_out, std::string& src_out)
{
    lua_getglobal(L, "package");
    lua_getfield(L, -1, "path");
    std::string templates = lua_tostring(L, -1) ? lua_tostring(L, -1) : "";
    lua_pop(L, 2);

    std::string rel = modname;
    for (char& c : rel) if (c == '.') c = '\\';

    size_t pos = 0;
    while (pos <= templates.size())
    {
        size_t end = templates.find(';', pos);
        if (end == std::string::npos) end = templates.size();
        std::string path = templates.substr(pos, end - pos);
        pos = end + 1;
        if (path.empty()) continue;
        for (size_t q = path.find('?'); q != std::string::npos; q = path.find('?', q + rel.size()))
            path.replace(q, 1, rel);

        FILE* f = fopen(path.c_str(), "rb");
        if (!f) continue;
        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        fseek(f, 0, SEEK_SET);
        src_out.resize(size > 0 ? (size_t)size : 0);
        size_t got = src_out.empty() ? 0 : fread(&src_out[0], 1, src_out.size(), f);
        fclose(f);
        src_out.resize(got);
        path_out = path;
        return true;
    }
    return false;
}

int searcher(lua_State* L)
{
    const char* modname = luaL_checkstring(L, 1);
    const std::vector<Rewrite>* sites = sites_for(modname);
    if (!sites) return 0;

    std::string path, src, out;
    if (!read_module_source(L, modname, path, src))
    {
        Msg("[xrRazom][rewrite] INSTALL FAILED: %s not found on package.path", modname);
        return 0;
    }
    if (!apply_rewrites(*sites, modname, src.data(), src.size(), out)) return 0;

    std::string chunkname = "@" + path;
    if (luaL_loadbuffer(L, out.data(), out.size(), chunkname.c_str()) != 0)
    {
        Msg("[xrRazom][rewrite] INSTALL FAILED: %s rewritten source does not compile: %s", modname, lua_tostring(L, -1));
        lua_pop(L, 1);
        return 0;
    }
    return 1;
}
} // namespace

u32 xrr_rewrite_files_fingerprint(u32 crc)
{
    auto* files = FS.file_list_open("$game_config$", "xrr_rewrites\\", FS_RootOnly | FS_ListFiles);
    if (!files) return crc;
    std::vector<std::string> names;
    for (auto it = files->begin(); it != files->end(); ++it)
    {
        std::string ln = lowered(*it);
        if (ln.size() >= 4 && ln.compare(ln.size() - 4, 4, ".ltx") == 0)
            names.push_back(ln);
    }
    FS.file_list_close(files);
    std::sort(names.begin(), names.end());

    for (const std::string& n : names)
    {
        string_path path;
        FS.update_path(path, "$game_config$", (xr_string("xrr_rewrites\\") + n.c_str()).c_str());
        IReader* r = FS.r_open(path);
        if (!r) continue;
        crc = crc32(n.c_str(), (u32)n.size(), crc);
        crc = crc32(r->pointer(), (u32)r->length(), crc);
        FS.r_close(r);
    }
    Msg("[xrRazom][rewrite] %u file(s) folded into the config fingerprint", (unsigned)names.size());
    return crc;
}

bool xrr_rewrite_script_source(const char* ns_name, const char* src, size_t len, std::string& out)
{
    const std::vector<Rewrite>* sites = sites_for(ns_name);
    return sites && apply_rewrites(*sites, ns_name, src, len, out);
}

void xrr_install_lua_rewrite_searcher(lua_State* L)
{
    if (!g_loaded) load_rewrites();
    if (g_rewrites.empty()) return;

    lua_getglobal(L, "package");
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return; }
    lua_getfield(L, -1, "loaders");
    if (!lua_istable(L, -1)) { lua_pop(L, 2); return; }

    // table.insert(package.loaders, 2, searcher): after preload, before the Lua file loader.
    int n = (int)lua_objlen(L, -1);
    for (int i = n; i >= 2; --i)
    {
        lua_rawgeti(L, -1, i);
        lua_rawseti(L, -2, i + 1);
    }
    lua_pushcfunction(L, searcher);
    lua_rawseti(L, -2, 2);
    lua_pop(L, 2);
}
