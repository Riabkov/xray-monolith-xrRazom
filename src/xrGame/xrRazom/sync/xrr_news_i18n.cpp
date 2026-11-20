#include "stdafx.h"
#include "xrr_news_i18n.h"
#include "../net/xrr_net_manager.h"
#include "../core/xrr_roles.h"
#include "../core/xrr_buf.h"
#include "string_table.h"
#include "InventoryOwner.h"
#include <algorithm>
#include <utility>
#include <string>
#include <unordered_map>

namespace
{
// News decompiles synchronously with composition, so the ring only has to
// outlast unrelated UI translations in the same frame.

constexpr size_t JOURNAL_SIZE      = 512;
constexpr size_t MIN_FIXED_LEN     = 6;
constexpr size_t MIN_PLAIN_LEN     = 3;    // word-boundary matching keeps "Duty" safe
constexpr size_t MIN_ARG_REF_LEN   = 3;
constexpr size_t MAX_NEWS_PARTS    = 24;   // not MAX_PARTS: SkeletonMotionDefs.h owns that name
constexpr size_t MAX_ARGS          = 12;
constexpr size_t MAX_ARG_SPAN      = 512;  // sanity cap on an extracted arg
constexpr size_t MAX_CANDIDATES    = 160;

struct JournalEntry
{
    shared_str id;
    shared_str value;
};

JournalEntry      s_journal[JOURNAL_SIZE];
size_t            s_journal_head = 0;   // next write slot
xrCriticalSection s_journal_lock;

// Translated display name -> raw name key. Persistent, unlike the ring: NPC
// names translate at load, long before any news composes.

constexpr size_t NAME_MAP_MAX      = 8192;
constexpr size_t MIN_NAME_LEN      = 4;

std::unordered_map<std::string, std::string> s_name_map;
xrCriticalSection                            s_name_lock;

// Read without the lock: decompile() is main-thread only, and the insert path
// touches just the map and s_name_gen.
xr_vector<std::pair<xr_string, xr_string>>   s_name_cache;
size_t                                       s_name_gen        = 0;
size_t                                       s_name_gen_cached = 0;

// Translated text -> id over the whole string table, for text composed before
// the journal existed.
std::unordered_map<std::string, std::string> s_reverse;
shared_str s_reverse_lang;
size_t     s_reverse_size = 0;

void ensure_reverse_index()
{
    STRING_TABLE_DATA* data = CStringTable::getPData();
    if (!data) return;
    if (!s_reverse.empty() && s_reverse_lang == data->m_sLanguage &&
        s_reverse_size == data->m_StringTable.size())
        return;

    s_reverse.clear();
    s_reverse.reserve(data->m_StringTable.size());
    for (const auto& kv : data->m_StringTable)
    {
        if (kv.second.size() < MIN_PLAIN_LEN) continue;
        // Duplicate translations: first id wins; any of them renders the same text.
        s_reverse.emplace(kv.second.c_str(), kv.first.c_str());
    }
    s_reverse_lang = data->m_sLanguage;
    s_reverse_size = data->m_StringTable.size();
}

// chunks = n+1 fixed strings around n placeholders; names[i] = "" for %s
// (_g.strformat) or the key for $key (utils_data.parse_string_keys).

struct TplTokens
{
    xr_vector<xr_string> chunks;
    xr_vector<xr_string> names;
    size_t fixed_len = 0;
};

bool is_key_char(unsigned char character)
{
    return (character >= '0' && character <= '9') || (character >= 'A' && character <= 'Z') ||
           (character >= 'a' && character <= 'z') || character == '_';
}

void tokenize_template(pcstr text, TplTokens& out)
{
    xr_string fixed;
    const char* cursor = text;
    while (*cursor)
    {
        if (cursor[0] == '%' && cursor[1] == 's')
        {
            out.chunks.push_back(fixed);
            out.names.push_back(xr_string());
            fixed.clear();
            cursor += 2;
        }
        else if (cursor[0] == '$' && is_key_char(static_cast<unsigned char>(cursor[1])))
        {
            const char* key_end = cursor + 1;
            while (is_key_char(static_cast<unsigned char>(*key_end))) ++key_end;
            out.chunks.push_back(fixed);
            out.names.push_back(xr_string(cursor + 1, static_cast<u32>(key_end - cursor - 1)));
            fixed.clear();
            cursor = key_end;
        }
        else
        {
            fixed += *cursor++;
        }
    }
    out.chunks.push_back(fixed);
    for (const auto& chunk : out.chunks)
        out.fixed_len += chunk.size();
}

// Stops short templates matching inside words ("Base" in "Database").
// Bytes >= 0x80 count as letters (cp1251).
bool is_wordish(unsigned char character)
{
    return (character >= '0' && character <= '9') || (character >= 'A' && character <= 'Z') ||
           (character >= 'a' && character <= 'z') || character >= 0x80;
}

bool boundary_ok(const xr_string& text, size_t mb, size_t me,
                 bool check_left, bool check_right)
{
    if (check_left && mb > 0 && mb < text.size() &&
        is_wordish(static_cast<unsigned char>(text[mb - 1])) &&
        is_wordish(static_cast<unsigned char>(text[mb])))
        return false;
    if (check_right && me < text.size() && me > 0 &&
        is_wordish(static_cast<unsigned char>(text[me])) &&
        is_wordish(static_cast<unsigned char>(text[me - 1])))
        return false;
    return true;
}

struct MatchArg
{
    xr_string name;
    xr_string value;
};

// The gaps between in-order fixed chunks are the args. Adjacent placeholders
// ("%s%s") are unmatchable and rejected at candidate prep.
bool match_template(const xr_string& text, size_t region_begin, size_t region_end, const TplTokens& tokens,
                    size_t& mb, size_t& me, xr_vector<MatchArg>& args)
{
    const size_t n_chunks = tokens.chunks.size();
    size_t cur;

    if (!tokens.chunks[0].empty())
    {
        const size_t p0 = text.find(tokens.chunks[0], region_begin);
        if (p0 == xr_string::npos || p0 + tokens.chunks[0].size() > region_end) return false;
        mb  = p0;
        cur = p0 + tokens.chunks[0].size();
    }
    else
    {
        // Leading placeholder: the first arg starts at the region boundary.
        mb  = region_begin;
        cur = region_begin;
    }

    for (size_t i = 1; i < n_chunks; ++i)
    {
        const xr_string& chunk = tokens.chunks[i];
        if (chunk.empty())
        {
            // Only legal as the last chunk (trailing placeholder).
            if (i + 1 != n_chunks) return false;
            if (region_end - cur > MAX_ARG_SPAN) return false;
            args.push_back({tokens.names[i - 1], text.substr(cur, region_end - cur)});
            me = region_end;
            return boundary_ok(text, mb, me, !tokens.chunks[0].empty(), false);
        }
        const size_t pi = text.find(chunk, cur);
        if (pi == xr_string::npos || pi + chunk.size() > region_end) return false;
        if (pi - cur > MAX_ARG_SPAN) return false;
        args.push_back({tokens.names[i - 1], text.substr(cur, pi - cur)});
        cur = pi + chunk.size();
    }

    me = cur;
    return boundary_ok(text, mb, me, !tokens.chunks[0].empty(), !tokens.chunks.back().empty());
}

// Glue: "%c[...]" color codes, the literal 2-char "\n" Lua composers embed,
// real newlines and edge spaces.
struct Seg { bool glue; xr_string text; };

bool is_glue_at(const xr_string& text, size_t at, size_t& glue_len)
{
    if (text[at] == '\n' || text[at] == '\r') { glue_len = 1; return true; }
    if (text[at] == '\\' && at + 1 < text.size() && text[at + 1] == 'n') { glue_len = 2; return true; }
    if (text[at] == '%' && at + 2 < text.size() && text[at + 1] == 'c' && text[at + 2] == '[')
    {
        const size_t close = text.find(']', at + 3);
        if (close != xr_string::npos && close - at <= 24) { glue_len = close - at + 1; return true; }
    }
    return false;
}

void segment_split(const xr_string& text, xr_vector<Seg>& out)
{
    auto push = [&out](bool glue, xr_string&& piece) {
        if (piece.empty()) return;
        if (!out.empty() && out.back().glue == glue) { out.back().text += piece; return; }
        out.push_back({glue, std::move(piece)});
    };
    auto flush_content = [&push](xr_string& cur) {
        if (cur.empty()) return;
        const size_t content_begin = cur.find_first_not_of(' ');
        if (content_begin == xr_string::npos) { push(true, std::move(cur)); }
        else
        {
            const size_t content_end = cur.find_last_not_of(' ');
            push(true,  cur.substr(0, content_begin));
            push(false, cur.substr(content_begin, content_end - content_begin + 1));
            push(true,  cur.substr(content_end + 1));
        }
        cur.clear();
    };

    xr_string cur;
    size_t i = 0;
    while (i < text.size())
    {
        size_t gl = 0;
        if (is_glue_at(text, i, gl))
        {
            flush_content(cur);
            push(true, text.substr(i, gl));
            i += gl;
        }
        else
            cur += text[i++];
    }
    flush_content(cur);
}

struct Candidate
{
    shared_str id;
    shared_str value;
    TplTokens  tokens;
};

void collect_candidates(xr_vector<Candidate>& out)
{
    xr_vector<JournalEntry> snap;
    snap.reserve(JOURNAL_SIZE);
    s_journal_lock.Enter();
    for (size_t back_offset = 0; back_offset < JOURNAL_SIZE; ++back_offset)
    {
        const size_t idx = (s_journal_head + JOURNAL_SIZE - 1 - back_offset) % JOURNAL_SIZE;
        if (!s_journal[idx].id.size()) continue;
        snap.push_back(s_journal[idx]);
    }
    s_journal_lock.Leave();

    out.reserve(snap.size() < MAX_CANDIDATES ? snap.size() : MAX_CANDIDATES);
    for (const auto& en : snap)
    {
        if (out.size() >= MAX_CANDIDATES) break;
        bool seen = false;
        for (const auto& existing : out)
            if (existing.id == en.id) { seen = true; break; }
        if (seen) continue;

        Candidate candidate;
        candidate.id    = en.id;
        candidate.value = en.value;
        tokenize_template(candidate.value.c_str(), candidate.tokens);
        const bool plain = candidate.tokens.names.empty();
        if (candidate.tokens.fixed_len < (plain ? MIN_PLAIN_LEN : MIN_FIXED_LEN)) continue;

        // Reject middle empty chunks (adjacent placeholders — ambiguous).
        bool bad = false;
        for (size_t i = 1; i + 1 < candidate.tokens.chunks.size(); ++i)
            if (candidate.tokens.chunks[i].empty()) { bad = true; break; }
        if (bad) continue;

        out.push_back(std::move(candidate));
    }

    // Placeholder-free first (exact, safest), then longest-anchored first.
    std::sort(out.begin(), out.end(), [](const Candidate& first, const Candidate& second) {
        const bool a_plain = first.tokens.names.empty();
        const bool b_plain = second.tokens.names.empty();
        if (a_plain != b_plain) return a_plain;
        return first.tokens.fixed_len > second.tokens.fixed_len;
    });
}

} // namespace

void xrr_note_translation(const shared_str& str_id, const shared_str& value)
{
    // Records while hosting regardless of peer count: news composed before the
    // first peer joins still needs journaling for the join-bulk capture.
    if (!xrr_host()) return;
    if (value.size() < MIN_PLAIN_LEN) return;
    if (value == str_id)  return;  // untranslated / self-mapping entry

    s_journal_lock.Enter();
    // Dedupe against the most recent few — UI code retranslates the same ids
    // in bursts and would otherwise churn the ring.
    bool dup = false;
    for (size_t back_offset = 1; back_offset <= 8; ++back_offset)
    {
        const size_t idx = (s_journal_head + JOURNAL_SIZE - back_offset) % JOURNAL_SIZE;
        if (s_journal[idx].id == str_id) { dup = true; break; }
    }
    if (!dup)
    {
        s_journal[s_journal_head] = {str_id, value};
        s_journal_head = (s_journal_head + 1) % JOURNAL_SIZE;
    }
    s_journal_lock.Leave();
}

void xrr_note_name_translation(const char* raw_key, const char* translated)
{
    // No peers-active gate: names translate at NPC load, often before the
    // session starts, so the map must fill regardless.
    if (!XrrNetManager::get()) return;
    if (!raw_key || !translated || !*raw_key || !*translated) return;
    if (0 == std::strcmp(raw_key, translated)) return;  // untranslated (nicknames etc.)
    if (std::strlen(translated) < MIN_NAME_LEN) return;

    s_name_lock.Enter();
    if (s_name_map.size() < NAME_MAP_MAX || s_name_map.count(translated))
    {
        s_name_map[translated] = raw_key;
        ++s_name_gen;
    }
    s_name_lock.Leave();
}

namespace XrrNewsI18n
{

void decompile(pcstr raw, xr_vector<XrrNewsPart>& out)
{
    out.clear();
    const xr_string source(raw ? raw : "");
    if (source.empty()) return;

    XrrNewsPart whole;
    whole.kind = 0;
    whole.text = source;
    out.push_back(whole);

    xr_vector<Candidate> cands;
    collect_candidates(cands);

    for (const auto& candidate : cands)
    {
        if (out.size() >= MAX_NEWS_PARTS) break;
        for (size_t pi = 0; pi < out.size() && out.size() < MAX_NEWS_PARTS; /*in body*/)
        {
            XrrNewsPart& part = out[pi];
            if (part.kind != 0 || part.text.empty()) { ++pi; continue; }

            size_t mb = 0, me = 0;
            xr_vector<MatchArg> margs;
            if (!match_template(part.text, 0, part.text.size(), candidate.tokens, mb, me, margs) ||
                me <= mb || margs.size() > MAX_ARGS)
            {
                ++pi;
                continue;
            }

            XrrNewsPart ref;
            ref.kind = 1;
            ref.id   = candidate.id.c_str();
            ref.text = part.text.substr(mb, me - mb);  // host span = total fallback
            for (auto& ma : margs)
            {
                XrrNewsArg arg;
                arg.kind = 0;
                arg.name = ma.name;
                arg.text = ma.value;
                ref.args.push_back(std::move(arg));
            }

            const xr_string pre  = part.text.substr(0, mb);
            const xr_string post = part.text.substr(me);

            xr_vector<XrrNewsPart> repl;
            if (!pre.empty())  { XrrNewsPart piece; piece.kind = 0; piece.text = pre;  repl.push_back(std::move(piece)); }
            repl.push_back(std::move(ref));
            if (!post.empty()) { XrrNewsPart piece; piece.kind = 0; piece.text = post; repl.push_back(std::move(piece)); }

            out.erase(out.begin() + pi);
            out.insert(out.begin() + pi, repl.begin(), repl.end());
            // Don't advance: the pre-literal may hold another occurrence. Each
            // match strictly shrinks literal spans, so this terminates.
        }
    }

    // Name pass: split NPC display names out as kind-2 refs, after the
    // template passes so string-table refs win overlapping spans.
    s_name_lock.Enter();
    if (s_name_gen_cached != s_name_gen)
    {
        s_name_cache.clear();
        s_name_cache.reserve(s_name_map.size());
        for (const auto& kv : s_name_map)
            s_name_cache.push_back({xr_string(kv.first.c_str()), xr_string(kv.second.c_str())});
        std::sort(s_name_cache.begin(), s_name_cache.end(),
                  [](const auto& first, const auto& second) { return first.first.size() > second.first.size(); });
        s_name_gen_cached = s_name_gen;
    }
    s_name_lock.Leave();

    for (const auto& nm : s_name_cache)
    {
        if (out.size() >= MAX_NEWS_PARTS) break;
        for (size_t pi = 0; pi < out.size() && out.size() < MAX_NEWS_PARTS; /*in body*/)
        {
            XrrNewsPart& part = out[pi];
            if (part.kind != 0 || part.text.size() < nm.first.size()) { ++pi; continue; }

            const size_t mb = part.text.find(nm.first);
            const size_t me = (mb == xr_string::npos) ? 0 : mb + nm.first.size();
            if (mb == xr_string::npos || !boundary_ok(part.text, mb, me, true, true))
            {
                ++pi;
                continue;
            }

            XrrNewsPart ref;
            ref.kind = 2;
            ref.id   = nm.second;
            ref.text = part.text.substr(mb, me - mb);

            const xr_string pre  = part.text.substr(0, mb);
            const xr_string post = part.text.substr(me);

            xr_vector<XrrNewsPart> repl;
            if (!pre.empty())  { XrrNewsPart piece; piece.kind = 0; piece.text = pre;  repl.push_back(std::move(piece)); }
            repl.push_back(std::move(ref));
            if (!post.empty()) { XrrNewsPart piece; piece.kind = 0; piece.text = post; repl.push_back(std::move(piece)); }

            out.erase(out.begin() + pi);
            out.insert(out.begin() + pi, repl.begin(), repl.end());
            // Don't advance — same rationale as the template loop.
        }
    }

    // Segment pass: exact reverse-table lookups on the remaining literals,
    // catching text translated before the journal existed.
    ensure_reverse_index();
    if (!s_reverse.empty())
    {
        for (size_t pi = 0; pi < out.size(); ++pi)
        {
            if (out[pi].kind != 0 || out[pi].text.size() < MIN_PLAIN_LEN) continue;

            xr_vector<Seg> segs;
            segment_split(out[pi].text, segs);

            xr_vector<XrrNewsPart> repl;
            size_t hits = 0;
            for (auto& sg : segs)
            {
                bool matched = false;
                if (!sg.glue && sg.text.size() >= MIN_PLAIN_LEN)
                {
                    const auto it = s_reverse.find(std::string(sg.text.c_str()));
                    if (it != s_reverse.end())
                    {
                        XrrNewsPart hit;
                        hit.kind = 1;
                        hit.id   = it->second.c_str();
                        hit.text = sg.text;
                        repl.push_back(std::move(hit));
                        ++hits;
                        matched = true;
                    }
                }
                if (!matched)
                {
                    if (!repl.empty() && repl.back().kind == 0)
                        repl.back().text += sg.text;   // merge adjacent literals
                    else
                    {
                        XrrNewsPart literal;
                        literal.kind = 0;
                        literal.text = sg.text;
                        repl.push_back(std::move(literal));
                    }
                }
            }
            if (hits == 0) continue;
            if (out.size() - 1 + repl.size() > MAX_NEWS_PARTS + 8) continue;  // wire cap
            out.erase(out.begin() + pi);
            out.insert(out.begin() + pi, repl.begin(), repl.end());
            pi += repl.size() - 1;
        }
    }

    // Final pass: promote template args that exactly equal a recent
    // translation (kind 1) or a recorded NPC display name (kind 2).
    for (auto& part : out)
    {
        if (part.kind != 1) continue;
        for (auto& arg : part.args)
        {
            if (arg.text.size() < MIN_ARG_REF_LEN) continue;
            for (const auto& candidate : cands)
            {
                if (arg.text == candidate.value.c_str())
                {
                    arg.kind = 1;
                    arg.id   = candidate.id.c_str();
                    break;
                }
            }
            if (arg.kind != 0) continue;
            for (const auto& nm : s_name_cache)
            {
                if (arg.text == nm.first)
                {
                    arg.kind = 2;
                    arg.id   = nm.second;
                    break;
                }
            }
        }
    }
}

// TranslateName's pair path R_ASSERTs on the ':' item count — never feed it
// unvalidated wire data.
static bool name_key_safe(const xr_string& id)
{
    if (id.find(":lname_") == xr_string::npos) return true;  // plain translate path
    return std::count(id.begin(), id.end(), ':') == 1;
}

static xr_string translate_name_key(const xr_string& id, const xr_string& fallback)
{
    if (!id.empty() && name_key_safe(id))
    {
        xr_string value = TranslateName(id.c_str());
        if (!value.empty() && value != id)
            return value;
    }
    return fallback;
}

static xr_string rebuild_arg(const XrrNewsArg& arg)
{
    if (arg.kind == 1 && !arg.id.empty())
    {
        STRING_VALUE value = CStringTable().translate(arg.id.c_str());
        if (value.size() && 0 != xr_strcmp(value.c_str(), arg.id.c_str()))
            return xr_string(value.c_str());
    }
    if (arg.kind == 2)
        return translate_name_key(arg.id, arg.text);
    return arg.text;
}

static bool rebuild_ref(const XrrNewsPart& part, xr_string& out)
{
    STRING_VALUE tpl = CStringTable().translate(part.id.c_str());
    if (!tpl.size() || 0 == xr_strcmp(tpl.c_str(), part.id.c_str()))
        return false;  // id unknown locally — use host span

    TplTokens tokens;
    tokenize_template(tpl.c_str(), tokens);

    xr_vector<u8> used(part.args.size(), 0);
    xr_string res;
    for (size_t i = 0; i < tokens.names.size(); ++i)
    {
        res += tokens.chunks[i];
        const XrrNewsArg* arg = nullptr;
        if (!tokens.names[i].empty())
        {
            // Named token: match by name (locales may reorder $keys).
            for (size_t arg_index = 0; arg_index < part.args.size(); ++arg_index)
                if (!used[arg_index] && part.args[arg_index].name == tokens.names[i]) { arg = &part.args[arg_index]; used[arg_index] = true; break; }
        }
        else
        {
            // Positional %s: next unused positional arg.
            for (size_t arg_index = 0; arg_index < part.args.size(); ++arg_index)
                if (!used[arg_index] && part.args[arg_index].name.empty()) { arg = &part.args[arg_index]; used[arg_index] = true; break; }
        }
        if (!arg)
            return false;  // local template expects more args than we carry
        res += rebuild_arg(*arg);
    }
    res += tokens.chunks.back();

    out = res;
    return true;
}

xr_string rebuild(const xr_vector<XrrNewsPart>& parts)
{
    xr_string out;
    for (const auto& part : parts)
    {
        if (part.kind == 1)
        {
            xr_string rebuilt;
            if (rebuild_ref(part, rebuilt)) { out += rebuilt; continue; }
        }
        else if (part.kind == 2)
        {
            out += translate_name_key(part.id, part.text);
            continue;
        }
        out += part.text;  // literal, or host-rendered fallback span
    }
    return out;
}

void write_parts(XrrWriter& writer, const xr_vector<XrrNewsPart>& parts)
{
    // decompile() bounds its output well below these caps; the clamps guard
    // the u8 wire fields against any future caller that doesn't.
    const size_t n_parts = parts.size() < MAX_NEWS_PARTS + 8 ? parts.size() : MAX_NEWS_PARTS + 8;
    writer.w_u8(static_cast<u8>(n_parts));
    for (size_t i = 0; i < n_parts; ++i)
    {
        const XrrNewsPart& part = parts[i];
        writer.w_u8(part.kind);
        writer.w_str(part.text.c_str());
        if (part.kind != 0)
            writer.w_str(part.id.c_str());
        if (part.kind == 1)
        {
            const size_t n_args = part.args.size() < MAX_ARGS + 4 ? part.args.size() : MAX_ARGS + 4;
            writer.w_u8(static_cast<u8>(n_args));
            for (size_t arg_index = 0; arg_index < n_args; ++arg_index)
            {
                const XrrNewsArg& arg = part.args[arg_index];
                writer.w_u8(arg.kind);
                writer.w_str(arg.name.c_str());
                writer.w_str(arg.text.c_str());
                if (arg.kind != 0)
                    writer.w_str(arg.id.c_str());
            }
        }
    }
}

bool read_parts(XrrReader& rd, xr_vector<XrrNewsPart>& out)
{
    out.clear();
    const u8 count = rd.r_u8();
    if (!rd.good() || count > MAX_NEWS_PARTS + 8) return false;
    out.reserve(count);
    for (u8 i = 0; i < count; ++i)
    {
        XrrNewsPart part;
        part.kind = rd.r_u8();
        if (part.kind > 2) return false;  // framing depends on kind — reject unknown
        XrrStrView text = rd.r_str();
        part.text.assign(text.ptr, text.len);
        if (part.kind != 0)
        {
            XrrStrView id = rd.r_str();
            part.id.assign(id.ptr, id.len);
        }
        if (part.kind == 1)
        {
            const u8 argc = rd.r_u8();
            if (!rd.good() || argc > MAX_ARGS + 4) return false;
            part.args.reserve(argc);
            for (u8 arg_index = 0; arg_index < argc; ++arg_index)
            {
                XrrNewsArg arg;
                arg.kind = rd.r_u8();
                if (arg.kind > 2) return false;
                XrrStrView name = rd.r_str();
                XrrStrView val  = rd.r_str();
                arg.name.assign(name.ptr, name.len);
                arg.text.assign(val.ptr, val.len);
                if (arg.kind != 0)
                {
                    XrrStrView aid = rd.r_str();
                    arg.id.assign(aid.ptr, aid.len);
                }
                part.args.push_back(std::move(arg));
            }
        }
        if (!rd.good()) return false;
        out.push_back(std::move(part));
    }
    return rd.good();
}

} // namespace XrrNewsI18n
