#pragma once
// Locale-independent GAME_NEWS. The host journals each translation while
// hosting and decompiles a composed news string into parts (literal,
// string-table ref, NPC name-key ref); each peer rebuilds them in its own
// locale, falling back to the host-rendered span when a ref won't resolve.

#include <cstring>

struct XrrWriter;
struct XrrReader;

struct XrrNewsArg
{
    u8        kind = 0;   // 0 literal, 1 string-table ref, 2 name key
    xr_string name;       // placeholder name ("" = positional %s)
    xr_string text;       // host-rendered value (fallback / literal)
    xr_string id;         // kind != 0 only
};

struct XrrNewsPart
{
    u8        kind = 0;   // 0 literal, 1 string-table ref, 2 name key
    xr_string text;       // literal text, or host-rendered span (ref fallback)
    xr_string id;         // kind != 0 only
    xr_vector<XrrNewsArg> args;  // kind == 1 only
};

namespace XrrNewsI18n
{
    // Always succeeds: unmatched content becomes literal parts.
    void decompile(pcstr raw, xr_vector<XrrNewsPart>& out);

    xr_string rebuild(const xr_vector<XrrNewsPart>& parts);

    void write_parts(XrrWriter& writer, const xr_vector<XrrNewsPart>& parts);
    bool read_parts(XrrReader& rd, xr_vector<XrrNewsPart>& out);
}

// No-op unless hosting.
void xrr_note_translation(const shared_str& str_id, const shared_str& value);

void xrr_note_name_translation(const char* raw_key, const char* translated);
