/*
 * 4PeekOoxml.cpp — structured documents -> styled text (Peekie approach: never
 * start Office, read the file). ZIP-based packages: OOXML (Word/Excel/
 * PowerPoint), ODF (OpenDocument), EPUB and plain ZIP listings. The same raw
 * DEFLATE core also handles GZIP/TGZ; TAR and DBF are parsed natively. Every
 * part is bounded, so large files cannot consume unbounded preview memory.
 * Text carries inline style markers (see 4PeekOoxml.h); the viewer's
 * styled painter restarts marker state at every line, so nothing leaks.
 */
#include "4PeekOoxml.h"
#include "4PeekRtfOut.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <ctype.h>
#include <wchar.h>
#if !defined(_WIN32)
#include <strings.h>
#define _stricmp strcasecmp
#define _strnicmp strncasecmp
#endif
#include <vector>
#include <algorithm>
#include <cmath>
#include <map>
#include <array>
#include <unordered_map>
#include <memory>

namespace {

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int  u32;

/* ---------- style markers + run flags ---------- */

enum { F_B = 1, F_I = 2, F_U = 4, F_S = 8, F_ACC = 16, F_DIM = 32 };

static const struct { UINT bit; wchar_t on, off; } MKP[] = {
    { F_B,   L'\x01', L'\x02' }, { F_I,   L'\x03', L'\x04' },
    { F_U,   L'\x05', L'\x06' }, { F_S,   L'\x07', L'\x0E' },
    { F_ACC, L'\x0B', L'\x0C' }, { F_DIM, L'\x0F', L'\x10' },
};

/* emit the toggles that move the current style to "want" */
static void StyleTo(std::wstring& o, UINT want, UINT& cur)
{
    for (const auto& m : MKP)
        if ((want ^ cur) & m.bit) o += (want & m.bit) ? m.on : m.off;
    cur = want;
}

/* visible characters of a marked-up string (wrap width, heading rules) */
static size_t PlainLen(const std::wstring& s)
{
    size_t n = 0;
    for (wchar_t c : s) if (c > 0x10) ++n;
    return n;
}

/* ---------- inflate (RFC 1951), table driven ---------- */

struct Bits {
    const u8* p; const u8* e; unsigned long long b = 0; int n = 0;
    void Fill() { while (n <= 56 && p < e) { b |= (unsigned long long)*p++ << n; n += 8; } }
    bool Take(int k, u32& value) {
        if (k < 0 || k > 24) return false;
        Fill();
        if (n < k) return false;
        value = k ? (u32)(b & ((1ull << k) - 1)) : 0;
        b >>= k; n -= k;
        return true;
    }
    bool Align() {
        const int skip = n & 7;
        u32 ignored = 0;
        return Take(skip, ignored);
    }
};

struct Huff {
    std::vector<unsigned short> t; /* sym << 4 | len */
    int max = 0;
    bool Build(const u8* len, int n) {
        int cnt[16] = {}, next[16] = {};
        for (int i = 0; i < n; ++i) ++cnt[len[i]];
        cnt[0] = 0; max = 0;
        for (int l = 1, code = 0; l < 16; ++l) {
            code = (code + cnt[l - 1]) << 1; next[l] = code;
            if (cnt[l]) max = l;
            if (code + cnt[l] > (1 << l)) return false; /* over-subscribed */
        }
        if (!max) max = 1;
        t.assign((size_t)1 << max, 0);
        for (int s = 0; s < n; ++s) {
            const int l = len[s];
            if (!l) continue;
            int c = next[l]++, r = 0;
            for (int i = 0; i < l; ++i) r |= ((c >> i) & 1) << (l - 1 - i);
            for (int i = r; i < (1 << max); i += 1 << l) t[i] = (unsigned short)(s << 4 | l);
        }
        return true;
    }
    int Get(Bits& in) const {
        in.Fill();
        if (!in.n) return -1;
        const unsigned short v = t[in.b & (((u32)1 << max) - 1)];
        const int l = v & 15;
        if (!l || l > in.n) return -1;
        in.b >>= l; in.n -= l;
        return v >> 4;
    }
};

/* stops quietly at cap: a truncated part is still shown */
static bool Inflate(const u8* src, size_t n, std::string& out, size_t cap)
{
    static const unsigned short lb[29] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
    static const u8 le[29] = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
    static const unsigned short db[30] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
    static const u8 de[30] = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};
    static const u8 order[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
    if ((!src && n) || !cap) return false;
    Bits in{ src, src + n };
    Huff lit, dist;
    for (;;) {
        u32 last = 0, type = 0;
        if (!in.Take(1, last) || !in.Take(2, type)) return false;
        if (type == 0) {
            if (!in.Align()) return false;
            u32 len = 0, nlen = 0;
            if (!in.Take(16, len) || !in.Take(16, nlen) || (len ^ 0xFFFFu) != nlen)
                return false;
            while (len-- && out.size() < cap) {
                u32 byte = 0;
                if (!in.Take(8, byte)) return false;
                out.push_back((char)byte);
            }
        } else if (type == 1 || type == 2) {
            u8 l[320] = {};
            int nl = 288, nd = 30;
            if (type == 1) {
                for (int i = 0; i < 288; ++i) l[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
                for (int i = 0; i < 30; ++i) l[288 + i] = 5;
            } else {
                u32 value = 0;
                if (!in.Take(5, value)) return false;
                nl = (int)value + 257;
                if (!in.Take(5, value)) return false;
                nd = (int)value + 1;
                if (!in.Take(4, value)) return false;
                const int nc = (int)value + 4;
                u8 cl[19] = {};
                for (int i = 0; i < nc; ++i) {
                    if (!in.Take(3, value)) return false;
                    cl[order[i]] = (u8)value;
                }
                Huff h;
                if (nl > 286 || nd > 30 || !h.Build(cl, 19)) return false;
                for (int i = 0; i < nl + nd;) {
                    const int sym = h.Get(in);
                    if (sym < 0) return false;
                    if (sym < 16) { l[i++] = (u8)sym; continue; }
                    if (sym == 16 && !i) return false;
                    const u8 v = sym == 16 ? l[i - 1] : 0;
                    int rep = 0;
                    if (sym == 16) { if (!in.Take(2, value)) return false; rep = 3 + (int)value; }
                    else if (sym == 17) { if (!in.Take(3, value)) return false; rep = 3 + (int)value; }
                    else if (sym == 18) { if (!in.Take(7, value)) return false; rep = 11 + (int)value; }
                    else return false;
                    if (i + rep > nl + nd) return false;
                    while (rep--) l[i++] = v;
                }
            }
            if (!lit.Build(l, nl) || !dist.Build(l + nl, nd)) return false;
            while (out.size() < cap) {
                int sym = lit.Get(in);
                if (sym < 0) return false;
                if (sym < 256) { out.push_back((char)sym); continue; }
                if (sym == 256) break;
                if ((sym -= 257) >= 29) return false;
                u32 extra = 0;
                if (!in.Take(le[sym], extra)) return false;
                const size_t len = lb[sym] + extra;
                const int dsym = dist.Get(in);
                if (dsym < 0 || dsym >= 30) return false;
                if (!in.Take(de[dsym], extra)) return false;
                const size_t back = db[dsym] + extra;
                if (back > out.size()) return false;
                const size_t copy = std::min(len, cap - out.size());
                /* LZ77 match copy: one write pass instead of a per-byte
                   push_back (most output bytes are matches). Reads stay
                   ahead of writes for self-overlapping refs (back < copy). */
                const size_t base = out.size();
                out.resize(base + copy);
                const char* s = out.data() + (base - back);
                char* d = &out[base];
                if (back >= copy) memcpy(d, s, copy);
                else for (size_t j = 0; j < copy; ++j) d[j] = s[j];
                if (copy != len) return true; /* exact output cap reached mid-match */
            }
        } else {
            return false;
        }
        if (last || out.size() >= cap) return true;
    }
}

/* ---------- ZIP (central directory indexed once, stored + deflate) ---------- */

static u32 R16(const u8* p) { return p[0] | p[1] << 8; }
static u32 R32(const u8* p) { return R16(p) | R16(p + 2) << 16; }

struct Zip {
    OoxRead read; void* ctx; unsigned long long size;
    std::vector<u8> dir;
    struct Ent {
        u32 method, off;
        unsigned long long csize, usize;
        const char* name;
        u32 nl;
        bool utf8;
        unsigned short dosTime, dosDate;
    };
    std::vector<Ent> idx; /* central-directory records; name storage lives in dir */
    std::unordered_map<std::string, int> byName; /* O(1) average part lookup */
    bool withName = true; /* listings never Find: skip the string map entirely */

    bool Open() {
        const size_t n = (size_t)std::min<unsigned long long>(size, 65557);
        if (n < 22) return false;
        std::vector<u8> t(n);
        if (!read(ctx, size - n, t.data(), n)) return false;
        for (size_t i = n - 22 + 1; i-- > 0;) {
            if (R32(&t[i]) != 0x06054b50) continue;
            const u32 cd = R32(&t[i + 12]), off = R32(&t[i + 16]);
            if (off == 0xFFFFFFFFu || cd > (16u << 20) || (unsigned long long)off + cd > size) return false;
            if (!cd) return false;
            dir.resize(cd);
            if (!read(ctx, off, dir.data(), cd)) return false;
            BuildIdx();
            return true;
        }
        return false;
    }

    void BuildIdx() {
        idx.clear();
        byName.clear();
        idx.reserve(dir.size() / 64);
        if (withName) byName.reserve(dir.size() / 64);
        for (size_t i = 0; i + 46 <= dir.size();) {
            if (R32(&dir[i]) != 0x02014b50) break;
            const u8* h = &dir[i];
            const u32 nl = R16(h + 28);
            if (i + 46 + nl > dir.size()) break;
            if (!(R16(h + 8) & 1) && nl) { /* skip encrypted */
                Ent e;
                e.method = R16(h + 10);
                e.csize = R32(h + 20);
                e.usize = R32(h + 24);
                e.off = R32(h + 42);
                e.name = (const char*)h + 46;
                e.nl = nl;
                e.utf8 = (R16(h + 8) & 0x800) != 0;
                e.dosTime = (unsigned short)R16(h + 12);
                e.dosDate = (unsigned short)R16(h + 14);
                const int ei = (int)idx.size();
                idx.push_back(e);
                /* Keep the first duplicate, matching the previous linear Find. */
                if (withName) byName.emplace(std::string(e.name, e.nl), ei);
            }
            i += 46 + nl + R16(h + 30) + R16(h + 32);
        }
    }

    int Find(const char* name, size_t n) const {
        const auto it = byName.find(std::string(name, n));
        return it == byName.end() ? -1 : it->second;
    }

    /* "" when missing or unreadable */
    std::string Part(const char* name, size_t cap) {
        const int i = Find(name, strlen(name));
        return i < 0 ? std::string() : PartAt(i, cap);
    }

    std::string PartAt(int ei, size_t cap) {
        std::string out;
        const Ent& e = idx[ei];
        u8 lh[30];
        if (!read(ctx, e.off, lh, 30) || R32(lh) != 0x04034b50) return out;
        const unsigned long long data = (unsigned long long)e.off + 30 + R16(lh + 26) + R16(lh + 28);
        /* deflate never needs more input than this for cap bytes of output */
        const size_t want = std::min<size_t>((size_t)e.csize, cap + cap / 8 + 1024);
        if (data + want > size) return out;
        if (e.method == 0) { /* stored: straight into the output — no buffer
                                memset, no second copy (media parts are big) */
            out.resize(std::min(want, cap));
            if (!out.empty() && !read(ctx, data, &out[0], out.size())) out.clear();
            return out;
        }
        /* default-init input: read() fills every byte, value-init would
           memset up to 24 MB first (vector<u8> in(want + 1)) */
        std::unique_ptr<u8[]> in(new u8[want + 1]);
        if (!read(ctx, data, in.get(), want)) return out;
        out.reserve(std::min<size_t>((size_t)e.usize, cap) + 258); /* usize is a hint; cap bounds it */
        if (e.method != 8 || !Inflate(in.get(), want, out, cap)) out.clear();
        return out;
    }
};

/* ---------- XML pull scanner ---------- */

struct Tok {
    const char* s; size_t n;      /* tag body without < >, or raw text */
    bool tag, close, empty;
    std::string name;             /* local name, prefix stripped */
};

struct Xml {
    const char* p; const char* e;
    explicit Xml(const std::string& s) : p(s.data()), e(s.data() + s.size()) {}
    bool Next(Tok& t) {
        if (p >= e) return false;
        if (*p != '<') {
            const char* q = (const char*)memchr(p, '<', e - p);
            if (!q) q = e;
            t.tag = false; t.s = p; t.n = q - p; p = q;
            return true;
        }
        const char* q = p + 1;
        for (char quote = 0; q < e && (quote || *q != '>'); ++q) {
            if (quote) { if (*q == quote) quote = 0; }
            else if (*q == '"' || *q == '\'') quote = *q;
        }
        if (q >= e) return false;
        const char* s = p + 1;
        p = q + 1;
        t.tag = true;
        t.close = *s == '/'; if (t.close) ++s;
        t.empty = q > s && q[-1] == '/';
        const char* a = s;
        while (a < q && *a != ' ' && *a != '/' && *a != '\r' && *a != '\n' && *a != '\t') ++a;
        const char* c = s;
        for (const char* k = s; k < a; ++k) if (*k == ':') c = k + 1;
        t.name.assign(c, a); t.s = s; t.n = q - s;
        return true;
    }
};

/* attribute value by exact qualified name, e.g. "w:val", "r:id" */
static std::string Attr(const Tok& t, const char* name)
{
    const size_t n = strlen(name);
    for (size_t i = 1; i + n + 2 <= t.n; ++i) {
        const char c = t.s[i - 1];
        if ((c == ' ' || c == '\n' || c == '\t' || c == '\r') && !memcmp(t.s + i, name, n) && t.s[i + n] == '=') {
            const char q = t.s[i + n + 1];
            const char* v = t.s + i + n + 2;
            const char* z = (const char*)memchr(v, q, t.s + t.n - v);
            return z ? std::string(v, z) : std::string();
        }
    }
    return std::string();
}

static void Put(std::wstring& o, u32 c)
{
    if (c == '\t') { o += L"    "; return; }
    if (c == '\r' || c == '\n') c = ' ';
    if (sizeof(wchar_t) == 2 && c > 0xFFFF) {
        c -= 0x10000;
        o += (wchar_t)(0xD800 + (c >> 10)); o += (wchar_t)(0xDC00 + (c & 0x3FF));
    } else o += (wchar_t)c;
}

/* UTF-8 + XML entities */
static void Decode(std::wstring& o, const char* s, size_t n)
{
    for (size_t i = 0; i < n;) {
        u32 c = (u8)s[i++];
        if (c == '&') {
            const char* z = (const char*)memchr(s + i, ';', std::min<size_t>(n - i, 10));
            if (z) {
                const std::string e(s + i, z);
                c = e == "amp" ? '&' : e == "lt" ? '<' : e == "gt" ? '>' : e == "quot" ? '"' : e == "apos" ? '\'' :
                    e.size() > 1 && e[0] == '#' ? (u32)strtoul(e.c_str() + (e[1] == 'x' ? 2 : 1), nullptr, e[1] == 'x' ? 16 : 10) : '?';
                i = z - s + 1;
            }
        } else if (c >= 0xC0) {
            const int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : 1;
            c &= 0x3F >> more;
            for (int k = 0; k < more && i < n; ++k) c = c << 6 | ((u8)s[i++] & 0x3F);
        }
        Put(o, c);
    }
}

static const size_t WRAP = 100;

/* word wrap with hanging indent */
static void Emit(std::wstring& o, const std::wstring& first, const std::wstring& text)
{
    const size_t room = WRAP - std::min<size_t>(PlainLen(first), WRAP / 2);
    size_t at = 0;
    /* last-space memo, scanned forward: rfind re-walks the whole prefix every
       line, quadratic for space-free paragraphs (URLs, code, hashes) */
    size_t scanned = 0, lastSp = std::wstring::npos;
    do {
        size_t len = text.size() - at;
        if (len > room) {
            const size_t upto = std::min(at + room + 1, text.size()); /* rfind saw at+room too */
            while (scanned < upto) { if (text[scanned++] == L' ') lastSp = scanned - 1; }
            len = lastSp != std::wstring::npos && lastSp > at ? lastSp - at : room;
        }
        o += at ? std::wstring(PlainLen(first), L' ') : first;
        o.append(text, at, len); o += L'\n';
        at += len;
        while (at < text.size() && text[at] == L' ') ++at;
    } while (at < text.size());
}

typedef OoxGrid Grid;

/* drop trailing all-empty rows/columns: the grid keeps only the used range */
static void TrimGrid(Grid& g)
{
    while (!g.empty() && g.back().empty()) g.pop_back();
    size_t keep = 0;
    for (auto& r : g) {
        size_t k = r.size();
        while (k && r[k - 1].empty()) --k;
        keep = std::max(keep, k);
    }
    for (auto& r : g)
        if (r.size() > keep) r.resize(keep);
    while (!g.empty() && g.back().empty()) g.pop_back(); /* rows that only had blank cells */
}

/* "A".."Z","AA".. — 0-based column index */
static void ColName(size_t c, std::wstring& s)
{
    ++c;
    while (c) { s.insert(s.begin(), (wchar_t)(L'A' + (c - 1) % 26)); c = (c - 1) / 26; }
}

/* Sheet grid. gutter: row numbers + bold column letters + rules between rows
   (Excel look). Word tables: vertical separators only, like before. Cell text
   is capped at 40 columns. */
static void EmitGrid(std::wstring& o, const Grid& g, size_t maxChars,
                     bool gutter, bool rules)
{
    std::vector<size_t> w;
    for (auto& r : g) {
        if (r.size() > w.size()) w.resize(r.size(), 0);
        for (size_t c = 0; c < r.size(); ++c)
            w[c] = std::max(w[c], std::min<size_t>(r[c].size(), 40));
    }
    if (w.empty()) return;

    size_t gw = 0;
    if (gutter) {
        for (size_t n = g.size(); n; n /= 10) ++gw;
        if (gw < 2) gw = 2;
        for (size_t c = 0; c < w.size(); ++c) {
            std::wstring L; ColName(c, L);
            if (L.size() > w[c]) w[c] = L.size();
        }
    }

    std::wstring sep;
    if (rules) {
        if (gutter) { sep.append(gw, L'\x2500'); sep += L' '; sep += L'\x253C'; }
        for (size_t c = 0; c < w.size(); ++c) {
            if (c) sep += L'\x253C';
            sep += L' ';
            sep.append(w[c] + 2, L'\x2500');
            sep += L' ';
        }
    }

    for (size_t ri = 0; ri < g.size() && o.size() < maxChars; ++ri) {
        const auto& r = g[ri];
        if (gutter) {
            const std::wstring num = std::to_wstring(ri + 1);
            o.append(gw - num.size(), L' ');
            o += num;
            o += L' ';
            o += L'\x2502';
        }
        for (size_t c = 0; c < w.size(); ++c) {
            static const std::wstring emp;
            const std::wstring& s = c < r.size() ? r[c] : emp;
            if (c) o += L'\x2502';
            o += L' ';
            if (s.size() > 40) { o.append(s, 0, 39); o += L'\x2026'; }
            else o += s;
            o.append(w[c] - std::min<size_t>(s.size(), 40), L' ');
            o += L' ';
        }
        o += L'\n';
        if (rules) {
            if (o.size() >= maxChars) return;
            o += sep;
            o += L'\n';
        }
    }
}

static void EmitDim(std::wstring& o, wchar_t c)
{
    o += L'\x0F';
    o += c;
    o += L'\x10';
}

/* pack one parsed sheet into the shared text block; each row of the source
   grid is released as soon as it is copied */
static void AddSheet(OoxSheet& s, const std::wstring& name, Grid& g, bool more)
{
    TrimGrid(g);
    size_t cells = 0, chars = 0;
    for (auto& r : g) { cells += r.size(); for (auto& c : r) chars += c.size() + 1; }
    int n = s.cellOff.empty() ? 0 : (int)s.cellOff.size() - 1;
    if (!s.cellOff.empty()) s.cellOff.pop_back(); /* end sentinel */
    s.sheetCellStart.push_back(n);
    s.text.reserve(s.text.size() + chars);
    s.cellOff.reserve(s.cellOff.size() + cells + 1);
    std::vector<int> rs;
    rs.reserve(g.size() + 1);
    int cols = 0;
    for (auto& r : g) {
        rs.push_back(n);
        cols = std::max(cols, (int)r.size());
        for (auto& c : r) {
            s.cellOff.push_back((int)s.text.size());
            s.text.append(c.c_str()); /* up to the first NUL, as it is painted */
            s.text += L'\0';
            ++n;
        }
        std::vector<std::wstring>().swap(r);
    }
    rs.push_back(n);
    s.cellOff.push_back((int)s.text.size());
    s.rowStart.push_back(std::move(rs));
    s.sheetCols.push_back(cols);
    s.names.push_back(name);
    s.trunc.push_back(more ? 1 : 0);
    Grid().swap(g);
}



/* ---------- Word ---------- */

/* w:val of b/i/u/strike: attribute absent = on */
static bool FlagOn(const std::string& v)
{
    return !(v == "0" || v == "false" || v == "none" || v == "off");
}

static bool Docx(Zip& z, size_t maxChars, std::wstring& out)
{
    const std::string doc = z.Part("word/document.xml", 24u << 20);
    if (doc.empty()) return false;
    Xml x(doc); Tok t;
    std::wstring para, cell;
    Grid grid; std::vector<std::wstring> row;
    int tables = 0, head = 0, level = -1, skip = 0, link = 0;
    bool text = false, apply = false, inRun = false, inRPr = false, inDel = false;
    UINT rf = 0, cur = 0; /* run flags / style currently emitted */
    while (out.size() < maxChars && x.Next(t)) {
        if (!t.tag) {
            if (text && !skip && !inDel) {
                if (apply) {
                    if (head && para.empty()) para += (head == 1 ? L'\x11' : L'\x12');
                    StyleTo(para, rf | (link ? F_U | F_ACC : 0) | (head ? F_B | F_ACC : 0), cur);
                    apply = false;
                }
                Decode(para, t.s, t.n);
            }
            continue;
        }
        const std::string& n = t.name;
        if (n == "Fallback") { if (!t.empty) skip += t.close ? -1 : 1; continue; } /* text boxes twice */
        if (skip) continue;
        if (!t.close) {
            if (n == "del") inDel = !t.empty; /* tracked-change deletions */
            else if (n == "t") { text = !t.empty; apply = true; }
            else if (n == "tab" && Attr(t, "w:val").empty()) para += L"    "; /* not a tab stop definition */
            else if (n == "br") para += L' ';
            else if (n == "r" && !t.empty) { inRun = true; rf = 0; }
            else if (n == "rPr") inRPr = inRun && !t.empty;
            else if (inRPr && n == "b") { if (FlagOn(Attr(t, "w:val"))) rf |= F_B; }
            else if (inRPr && n == "i") { if (FlagOn(Attr(t, "w:val"))) rf |= F_I; }
            else if (inRPr && n == "u") { if (FlagOn(Attr(t, "w:val"))) rf |= F_U; }
            else if (inRPr && n == "strike") { if (FlagOn(Attr(t, "w:val"))) rf |= F_S; }
            else if (n == "hyperlink" && !t.empty) ++link;
            else if (n == "pStyle") {
                std::string s = Attr(t, "w:val");
                for (char& c : s) if (c >= 'A' && c <= 'Z') c += 32;
                /* "ttulo" = Spanish Word style ids drop the accent */
                if (s == "title" || s == "ttulo" || s == "puesto") head = 1;
                else if (s.find("heading") == 0 || s.find("ttulo") == 0 || s.find("titre") == 0 || s.find("berschrift") == 0)
                    head = s.back() == '1' ? 1 : 2;
                else if (s.find("list") != std::string::npos && level < 0) level = 0;
            }
            else if (n == "numPr") { if (level < 0) level = 0; }
            else if (n == "ilvl") level = std::min(8, atoi(Attr(t, "w:val").c_str()));
            else if (n == "tbl" && !t.empty) ++tables;
            if (!(n == "p" && t.empty)) continue;
        }
        if (n == "t") text = false;
        else if (n == "del") inDel = false;
        else if (n == "r") { inRun = false; rf = 0; apply = false; }
        else if (n == "rPr") inRPr = false;
        else if (n == "hyperlink") { if (link) --link; }
        else if (n == "p") {
            if (tables) { if (!cell.empty() && !para.empty()) cell += L' '; cell += para; }
            else if (para.empty()) { if (!out.empty() && !(out.size() > 1 && out[out.size() - 2] == L'\n')) out += L'\n'; }
            else {
                if (head && !out.empty()) out += L'\n';
                Emit(out, level >= 0 && !head ? std::wstring(2 * level, L' ') + L"\x2022 " : std::wstring(), para);
                if (level < 0) out += L'\n';
            }
            StyleTo(out, 0, cur);
            para.clear(); head = 0; level = -1;
        }
        else if (n == "tc") { row.push_back(cell); cell.clear(); }
        else if (n == "tr") { if (grid.size() < 2000) grid.push_back(row); row.clear(); }
        else if (n == "tbl" && tables && !--tables) {
            EmitGrid(out, grid, maxChars, false, false);
            out += L'\n';
            grid.clear();
        }
    }
    return true;
}

/* ---------- Excel ---------- */

static const size_t MAX_ROWS = 2000, MAX_COLS = 60;

/* serial day -> y/m/d (days_from_civil inverse) */
static void Date(double v, std::wstring& o)
{
    wchar_t b[40];
    const long days = (long)v;
    const int mins = (int)((v - (double)days) * 1440.0 + 0.5);
    if (days > 0) {
        const long a = days - 25569 + 719468;
        const long era = a / 146097, doe = a - era * 146097;
        const long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
        const long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
        const long mp = (5 * doy + 2) / 153;
        const int d = (int)(doy - (153 * mp + 2) / 5 + 1), m = (int)(mp < 10 ? mp + 3 : mp - 9);
        swprintf(b, 40, L"%02d/%02d/%04d", d, m, (int)(yoe + era * 400 + (m <= 2)));
        o += b;
        if (!mins) return;
        o += L' ';
    }
    swprintf(b, 40, L"%02d:%02d", mins / 60 % 24, mins % 60);
    o += b;
}


/* relationship target for an r:id inside a package part */
static std::string RelsTarget(const std::string& rl, const std::string& id)
{
    std::string part;
    if (rl.empty() || id.empty()) return part;
    Xml r(rl); Tok k;
    while (r.Next(k))
        if (k.tag && !k.close && k.name == "Relationship" && Attr(k, "Id") == id) { part = Attr(k, "Target"); break; }
    return part;
}

/* whole rels part parsed once: decks look up many r:ids per file and the
   per-id form re-tokenized the same XML every time. First Id wins, like
   the scan above. */
static std::unordered_map<std::string, std::string> RelsMap(const std::string& rl)
{
    std::unordered_map<std::string, std::string> m;
    if (rl.empty()) return m;
    m.reserve(64);
    Xml r(rl); Tok k;
    while (r.Next(k))
        if (k.tag && !k.close && k.name == "Relationship") {
            const std::string id = Attr(k, "Id");
            if (!id.empty()) m.emplace(std::move(id), Attr(k, "Target"));
        }
    return m;
}

static bool XlsxGrid(Zip& z, OoxSheet& s)
{
    Tok t;
    const std::string wb = z.Part("xl/workbook.xml", 1u << 20), rl = z.Part("xl/_rels/workbook.xml.rels", 1u << 20);
    if (wb.empty()) return false;

    std::vector<std::wstring> ss;
    {
        const std::string s2 = z.Part("xl/sharedStrings.xml", 8u << 20);
        Xml x(s2); std::wstring cur; bool text = false, hint = false;
        while (x.Next(t)) {
            if (!t.tag) { if (text && !hint) Decode(cur, t.s, t.n); continue; }
            if (t.name == "t") text = !t.close && !t.empty;
            else if (t.name == "rPh") hint = !t.close && !t.empty;
            else if (t.name == "si" && (t.close || t.empty)) { ss.push_back(cur); cur.clear(); }
        }
    }
    std::vector<bool> dates;
    {
        const std::string s2 = z.Part("xl/styles.xml", 4u << 20);
        Xml x(s2); std::vector<int> own; bool xfs = false;
        while (x.Next(t)) {
            if (!t.tag) continue;
            if (t.name == "cellXfs") xfs = !t.close;
            else if (t.name == "numFmt" && !t.close) {
                if (IsDateFormat(Attr(t, "formatCode"))) own.push_back(atoi(Attr(t, "numFmtId").c_str()));
            } else if (xfs && t.name == "xf" && !t.close) {
                const int id = atoi(Attr(t, "numFmtId").c_str());
                dates.push_back((id >= 14 && id <= 22) || (id >= 45 && id <= 47) ||
                                std::find(own.begin(), own.end(), id) != own.end());
            }
        }
    }

    Xml w(wb);
    int sheets = 0;
    while (sheets < 16 && w.Next(t)) {
        if (!t.tag || t.close || t.name != "sheet") continue;
        const std::string id = Attr(t, "r:id"), name = Attr(t, "name");
        std::string part = RelsTarget(rl, id);
        if (part.empty()) continue;
        if (part[0] == '/') part.erase(0, 1);
        else part = "xl/" + part;
        const std::string s2 = z.Part(part.c_str(), 6u << 20);
        if (s2.empty()) continue;
        ++sheets;

        Grid g; std::wstring val; std::string type;
        size_t col = 0, next = 0, style = 0; bool in = false, more = false;
        Xml x(s2); Tok c;
        while (x.Next(c)) {
            if (!c.tag) { if (in) Decode(val, c.s, c.n); continue; }
            if (c.name == "row" && !c.close) {
                const size_t num = (size_t)atoi(Attr(c, "r").c_str());
                if (g.size() >= MAX_ROWS || num > MAX_ROWS) { more = true; break; }
                while (num && g.size() + 1 < num) g.emplace_back();
                g.emplace_back(); next = 0;
            } else if (c.name == "c" && !c.close) {
                const std::string at = Attr(c, "r");
                col = 0;
                for (char q : at) { if (q < 'A' || q > 'Z' || col > MAX_COLS) break; col = col * 26 + (q - 'A' + 1); }
                col = col ? col - 1 : next;
                next = col + 1;
                type = Attr(c, "t"); style = (size_t)atoi(Attr(c, "s").c_str()); val.clear();
            } else if (c.name == "v" || c.name == "t") {
                in = !c.close && !c.empty;
            } else if (c.name == "c" && !g.empty() && col < MAX_COLS && !val.empty()) {
                std::wstring cellv;
                if (type == "s") {
                    const size_t i = (size_t)wcstoul(val.c_str(), nullptr, 10);
                    if (i < ss.size()) cellv = ss[i];
                } else if (type == "b") cellv = val == L"1" ? L"TRUE" : L"FALSE";
                else if (type.empty() || type == "n") {
                    const double d = wcstod(val.c_str(), nullptr);
                    if (style < dates.size() && dates[style] && d >= 0 && d < 2958466) Date(d, cellv);
                    else if (val.find(L'.') != std::wstring::npos) {
                        wchar_t b[40]; swprintf(b, 40, L"%.10g", d); cellv = b;
                    } else cellv = val;
                } else cellv = val;
                if (cellv.size() > 1024) cellv.resize(1024);
                auto& row = g.back();
                if (row.size() <= col) row.resize(col + 1);
                row[col] = cellv;
                val.clear();
            }
        }
        std::wstring wname;
        Decode(wname, name.data(), name.size());
        AddSheet(s, wname, g, more);
    }
    return sheets > 0;
}

/* ---------- PowerPoint (pptx) ---------- */

/* one slide: title placeholder text in accent, body paragraphs as bullets */
static void SlideText(const std::string& s, std::wstring& out, size_t maxChars)
{
    Xml x(s); Tok t;
    std::wstring para;
    bool text = false, title = false;
    UINT cur = 0;
    while (out.size() < maxChars && x.Next(t)) {
        if (!t.tag) {
            if (text) {
                if (title) StyleTo(para, F_B | F_ACC, cur);
                Decode(para, t.s, t.n);
            }
            continue;
        }
        const std::string& n = t.name;
        if (!t.close) {
            if (n == "ph") {
                const std::string ty = Attr(t, "type");
                title = ty == "title" || ty == "ctrTitle";
            }
            else if (n == "sp" && !t.empty) title = false;
            else if (n == "t" || n == "fld") text = !t.empty; /* a:t and a:fld */
            else if (n == "br") para += L' ';
            if (!(n == "p" && t.empty)) continue;
        }
        if (n == "t" || n == "fld") text = false;
        else if (n == "p") {
            if (!para.empty()) {
                if (title)
                    Emit(out, std::wstring(), para);
                else
                    Emit(out, L"  \x2022 ", para);
                out += L'\n';
                StyleTo(out, 0, cur);
            }
            para.clear();
        }
    }
}

static bool Pptx(Zip& z, size_t maxChars, std::wstring& out)
{
    const std::string wb = z.Part("ppt/presentation.xml", 1u << 20);
    const std::string rl = z.Part("ppt/_rels/presentation.xml.rels", 1u << 20);
    if (wb.empty()) return false;
    Xml w(wb); Tok t;
    int slides = 0;
    while (out.size() < maxChars && slides < 48 && w.Next(t)) {
        if (!t.tag || t.close || t.name != "sldId") continue;
        const std::string part0 = RelsTarget(rl, Attr(t, "r:id"));
        if (part0.empty()) continue;
        std::string part = part0;
        if (part[0] == '/') part.erase(0, 1);
        else part = "ppt/" + part;
        const std::string s = z.Part(part.c_str(), 2u << 20);
        if (s.empty()) continue;
        ++slides;
        wchar_t cap[24];
        swprintf(cap, 24, L"\x2550\x2550 %d \x2550\x2550", slides);
        out += L'\x0B';
        out += cap;
        out += L'\x0C';
        out += L'\n';
        SlideText(s, out, maxChars);
        out += L'\n';
    }
    return slides > 0;
}

/* ---------- OpenDocument (odt / ods / odp) ---------- */

static void IsoDate(std::wstring& o, const std::string& v) /* 2024-01-31T10:30:00 */
{
    if (v.size() < 10) return;
    auto sub = [&](size_t pos, size_t n) {
        for (size_t i = pos; i < v.size() && i < pos + n; ++i) o += (wchar_t)(u8)v[i];
    };
    sub(8, 2); o += L'/';
    sub(5, 2); o += L'/';
    sub(0, 4);
    if (v.size() >= 16 && v[10] == 'T') {
        o += L' ';
        sub(11, 5);
    }
}

/* content.xml of a package — or the whole file for flat ODF (.fodt/.fods/.fodp) */
static bool OdfContent(Zip& z, OoxRead read, void* ctx, unsigned long long size, std::string& doc)
{
    if (z.dir.size()) { /* a valid zip container */
        doc = z.Part("content.xml", 24u << 20);
        return !doc.empty();
    }
    if (size < 12 || size > (24u << 20)) return false;
    doc.resize((size_t)size);
    return read(ctx, 0, doc.data(), doc.size()) && !doc.empty();
}

/* OpenDocument text / presentations (odt, odp, ... + flat) -> styled text */
static bool OdfText(const std::string& doc, bool slides, size_t maxChars, std::wstring& out)
{
    Xml x(doc); Tok t;
    std::wstring para, cell;
    Grid grid; std::vector<std::wstring> row;
    int tables = 0, level = -1, head = 0, skip = 0, lists = 0, pages = 0;
    bool text = false, cellv = false, any = false;
    UINT cur = 0;
    while (out.size() < maxChars && x.Next(t)) {
        if (!t.tag) {
            if (text && !skip && (cellv || !tables)) {
                if (head && para.empty()) para += (head == 1 ? L'\x11' : L'\x12');
                if (head) StyleTo(para, F_B | F_ACC, cur);
                Decode(para, t.s, t.n);
            }
            continue;
        }
        const std::string& n = t.name;
        if (n == "annotation" || n == "tracked-changes") { if (!t.empty) skip += t.close ? -1 : 1; continue; }
        if (skip) continue;
        if (!t.close) {
            if (n == "p" && !t.empty) text = true;
            else if (n == "h" && !t.empty) {
                text = true;
                head = std::max(1, atoi(Attr(t, "text:outline-level").c_str()));
                if (head > 2) head = 2;
            }
            else if (n == "list" && !t.empty) ++lists;
            else if (n == "list-item" && !t.empty) level = std::max(0, lists - 1);
            else if (n == "page" && !t.empty && slides) {
                ++pages;
                wchar_t cap[24];
                swprintf(cap, 24, L"\x2550\x2550 %d \x2550\x2550", pages);
                out += L'\x0B'; out += cap; out += L'\x0C'; out += L'\n';
            }
            else if (n == "table" && !t.empty) { ++tables; cellv = false; }
            else if (n == "table-row" && !t.empty) row.clear();
            else if (n == "table-cell" || n == "covered-table-cell") {
                cell.clear();
                cellv = n == "table-cell";
                text = false;
            }
            if (!(n == "p" && t.empty)) continue; /* <text:p/> = empty para/cell */
        }
        if (n == "p" || n == "h") {
            text = false;
            if (tables && cellv) {
                if (!cell.empty() && !para.empty()) cell += L' ';
                cell += para;
                cur = 0;
            } else if (!tables) {
                if (para.empty()) { if (!out.empty() && !(out.size() > 1 && out[out.size() - 2] == L'\n')) out += L'\n'; }
                else {
                    if (head && !out.empty()) out += L'\n';
                    Emit(out, level >= 0 && !head && !slides ? std::wstring(2 * level, L' ') + L"\u2022 " : std::wstring(), para);
                    if (level < 0 && !slides) out += L'\n';
                    StyleTo(out, 0, cur);
                    any = true;
                }
            }
            para.clear(); head = 0;
        }
        else if (n == "list" && lists) --lists;
        else if (n == "table-cell" || n == "covered-table-cell") cellv = false;
        else if (n == "table-row") row.clear();
        else if (n == "table" && tables && !--tables) {
            if (!grid.empty()) {
                EmitGrid(out, grid, maxChars, false, false);
                out += L'\n';
                any = true;
            }
            grid.clear();
        }
    }
    return any || pages > 0;
}

/* OpenDocument sheet (ods/ots + flat) -> cell grid */
static bool OdfSheet(const std::string& doc, OoxSheet& s)
{
    Xml x(doc); Tok t;
    Grid grid; std::vector<std::wstring> row;
    std::wstring cell, curName;
    std::string vtype, vnum, vdate, vbool;
    bool cellv = false, inTable = false;
    int sheets = 0;
    while (x.Next(t)) {
        const std::string& n = t.name;
        if (!t.tag) {
            if (cellv) Decode(cell, t.s, t.n);
            continue;
        }
        if (!t.close) {
            if (n == "table" && !inTable && s.names.size() >= 16) return sheets > 0;
            if (n == "table" && !inTable) {
                inTable = true;
                grid.clear(); row.clear(); curName.clear();
                const std::string name = Attr(t, "table:name");
                Decode(curName, name.data(), name.size());
                ++sheets;
                if (t.empty) { /* <table:table/>: empty sheet */
                    AddSheet(s, curName, grid, false);
                    inTable = false;
                }
            }
            else if (inTable && n == "table-row" && !t.empty) row.clear();
            else if (inTable && (n == "table-cell" || n == "covered-table-cell")) {
                cell.clear();
                cellv = n == "table-cell";
                vtype = Attr(t, "office:value-type");
                vnum = Attr(t, "office:value");
                vdate = Attr(t, "office:date-value");
                vbool = Attr(t, "office:boolean-value");
                if (t.empty) { /* <table:table-cell/> has no end tag: keep the column */
                    const int rep = std::max(1, std::min(64, atoi(Attr(t, "table:number-columns-repeated").c_str())));
                    for (int r = 0; r < rep && (int)row.size() < (int)MAX_COLS; ++r) row.emplace_back();
                    cellv = false;
                }
            }
            continue;
        }
        if (!inTable) continue;
        if (n == "table-cell" || n == "covered-table-cell") {
            std::wstring v;
            if (cellv && vtype == "float" && !vnum.empty()) v.assign(vnum.begin(), vnum.end());
            else if (cellv && vtype == "date" && !vdate.empty()) IsoDate(v, vdate);
            else if (cellv && vtype == "boolean") v = vbool == "true" ? L"TRUE" : L"FALSE";
            else if (cellv && vtype == "percentage" && !vnum.empty()) { v.assign(vnum.begin(), vnum.end()); v += L'%'; }
            else { v = cell; if (v.size() > 1024) v.resize(1024); }
            int rep = atoi(Attr(t, "table:number-columns-repeated").c_str());
            if (v.empty()) rep = std::min(rep, 1);
            if (rep > 64) rep = 64;
            for (int r = 0; r < std::max(rep, 1) && (int)row.size() < (int)MAX_COLS; ++r) row.push_back(v);
            cellv = false;
        }
        else if (n == "table-row") {
            const int rep = atoi(Attr(t, "table:number-rows-repeated").c_str());
            if (grid.size() < MAX_ROWS)
                for (int r = 0; r < std::max(std::min(rep, 8), 1) && grid.size() < MAX_ROWS; ++r) grid.push_back(row);
            row.clear();
        }
        else if (n == "table") {
            AddSheet(s, curName, grid, grid.size() >= MAX_ROWS);
            inTable = false;
        }
    }
    return sheets > 0;
}

/* ---------- NDJSON / JSONL ---------- */

class JsonLineParser {
    const WCHAR* s;
    size_t n, i = 0;
    bool clipped = false;

    void Ws() { while (i < n && (s[i] == L' ' || s[i] == L'\t' || s[i] == L'\r' || s[i] == L'\n')) ++i; }
    bool Hex4(u32& v)
    {
        if (n - i < 4) return false;
        v = 0;
        for (int k = 0; k < 4; ++k) {
            const WCHAR c = s[i++];
            v <<= 4;
            if (c >= L'0' && c <= L'9') v |= (u32)(c - L'0');
            else if (c >= L'a' && c <= L'f') v |= (u32)(c - L'a' + 10);
            else if (c >= L'A' && c <= L'F') v |= (u32)(c - L'A' + 10);
            else return false;
        }
        return true;
    }
    static void AppendCodePoint(std::wstring& out, u32 cp)
    {
        if (sizeof(wchar_t) == 2 && cp > 0xFFFF) {
            cp -= 0x10000;
            out += (wchar_t)(0xD800 + (cp >> 10));
            out += (wchar_t)(0xDC00 + (cp & 0x3FF));
        } else out += (wchar_t)cp;
    }
    bool String(std::wstring& out)
    {
        if (i >= n || s[i++] != L'"') return false;
        out.clear();
        while (i < n) {
            WCHAR c = s[i++];
            if (c == L'"') return true;
            if (c < 0x20) return false;
            if (c != L'\\') { if (out.size() < 1024) out += c; else clipped = true; continue; }
            if (i >= n) return false;
            c = s[i++];
            switch (c) {
            case L'"': case L'\\': case L'/': if (out.size() < 1024) out += c; else clipped = true; break;
            case L'b': if (out.size() < 1024) out += L'\b'; else clipped = true; break;
            case L'f': if (out.size() < 1024) out += L'\f'; else clipped = true; break;
            case L'n': if (out.size() < 1024) out += L'\n'; else clipped = true; break;
            case L'r': if (out.size() < 1024) out += L'\r'; else clipped = true; break;
            case L't': if (out.size() < 1024) out += L'\t'; else clipped = true; break;
            case L'u': {
                u32 cp = 0;
                if (!Hex4(cp)) return false;
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    if (n - i < 6 || s[i] != L'\\' || s[i + 1] != L'u') return false;
                    i += 2;
                    u32 lo = 0;
                    if (!Hex4(lo) || lo < 0xDC00 || lo > 0xDFFF) return false;
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) return false;
                if (out.size() < 1024) AppendCodePoint(out, cp); else clipped = true;
                break;
            }
            default: return false;
            }
        }
        return false;
    }
    bool Number()
    {
        if (i < n && s[i] == L'-') ++i;
        if (i >= n) return false;
        if (s[i] == L'0') ++i;
        else {
            if (s[i] < L'1' || s[i] > L'9') return false;
            while (i < n && s[i] >= L'0' && s[i] <= L'9') ++i;
        }
        if (i < n && s[i] == L'.') {
            ++i; const size_t a = i;
            while (i < n && s[i] >= L'0' && s[i] <= L'9') ++i;
            if (i == a) return false;
        }
        if (i < n && (s[i] == L'e' || s[i] == L'E')) {
            ++i;
            if (i < n && (s[i] == L'+' || s[i] == L'-')) ++i;
            const size_t a = i;
            while (i < n && s[i] >= L'0' && s[i] <= L'9') ++i;
            if (i == a) return false;
        }
        return true;
    }
    bool Literal(const WCHAR* p, size_t count)
    {
        if (count > n - i || wmemcmp(s + i, p, count)) return false;
        i += count; return true;
    }
    bool Value(std::wstring& out, int depth)
    {
        Ws();
        if (i >= n || depth > 64) return false;
        const size_t a = i;
        const WCHAR c = s[i];
        if (c == L'"') return String(out);
        if (c == L'{' || c == L'[') {
            if (!Composite(depth)) return false;
            const size_t take = std::min<size_t>(i - a, 1024);
            out.assign(s + a, take); /* keep nested JSON intact as a compact cell value */
            if (take != i - a) clipped = true;
            return true;
        }
        bool ok = false;
        if (c == L't') ok = Literal(L"true", 4);
        else if (c == L'f') ok = Literal(L"false", 5);
        else if (c == L'n') ok = Literal(L"null", 4);
        else ok = Number();
        if (!ok) return false;
        const size_t take = std::min<size_t>(i - a, 1024);
        out.assign(s + a, take);
        if (take != i - a) clipped = true;
        return true;
    }
    bool Composite(int depth)
    {
        if (depth > 64 || i >= n) return false;
        const WCHAR open = s[i++];
        const WCHAR close = open == L'{' ? L'}' : L']';
        Ws();
        if (i < n && s[i] == close) { ++i; return true; }
        if (open == L'{') {
            for (;;) {
                std::wstring key, value;
                Ws(); if (!String(key)) return false;
                Ws(); if (i >= n || s[i++] != L':') return false;
                if (!Value(value, depth + 1)) return false;
                Ws(); if (i >= n) return false;
                if (s[i] == close) { ++i; return true; }
                if (s[i++] != L',') return false;
            }
        }
        for (;;) {
            std::wstring value;
            if (!Value(value, depth + 1)) return false;
            Ws(); if (i >= n) return false;
            if (s[i] == close) { ++i; return true; }
            if (s[i++] != L',') return false;
        }
    }
public:
    JsonLineParser(const WCHAR* text, size_t chars) : s(text), n(chars) {}

    bool Parse(std::vector<std::pair<std::wstring, std::wstring>>& fields, bool& truncated)
    {
        truncated = false;
        Ws();
        if (i >= n) return false;
        if (s[i] == L'{') {
            ++i; Ws();
            if (i < n && s[i] == L'}') { ++i; fields.emplace_back(L"$value", L"{}"); }
            else for (;;) {
                std::wstring key, value;
                Ws(); if (!String(key)) return false;
                Ws(); if (i >= n || s[i++] != L':') return false;
                if (!Value(value, 1)) return false;
                if (key.empty()) key = L"(empty key)";
                bool replaced = false;
                for (auto& f : fields) if (f.first == key) { f.second = std::move(value); replaced = true; break; }
                if (!replaced) {
                    if (fields.size() < MAX_COLS) fields.emplace_back(std::move(key), std::move(value));
                    else truncated = true;
                }
                Ws(); if (i >= n) return false;
                if (s[i] == L'}') { ++i; break; }
                if (s[i++] != L',') return false;
            }
        } else {
            std::wstring value;
            if (!Value(value, 0)) return false;
            fields.emplace_back(L"$value", std::move(value));
        }
        Ws();
        if (i != n) return false;
        truncated = truncated || clipped;
        return true;
    }
};

static bool NdjsonToGrid(const WCHAR* text, size_t chars, OoxSheet& sheet)
{
    if (!text || !chars) return false;
    struct Record {
        std::vector<std::pair<std::wstring, std::wstring>> fields;
    };
    std::vector<Record> records;
    records.reserve(std::min<size_t>(MAX_ROWS, 256));
    std::vector<std::wstring> headers;
    std::unordered_map<std::wstring, size_t> column;
    column.reserve(MAX_COLS);
    bool more = false;
    size_t pos = 0;
    while (pos < chars && records.size() < MAX_ROWS) {
        size_t end = pos;
        while (end < chars && text[end] != L'\n' && text[end] != L'\r') ++end;
        size_t a = pos, b = end;
        while (a < b && (text[a] == L' ' || text[a] == L'\t')) ++a;
        while (b > a && (text[b - 1] == L' ' || text[b - 1] == L'\t')) --b;
        if (a < b) {
            Record record;
            bool recordTruncated = false;
            JsonLineParser parser(text + a, b - a);
            if (!parser.Parse(record.fields, recordTruncated)) {
                record.fields.clear();
                const size_t rawChars = b - a;
                const size_t keepChars = std::min<size_t>(rawChars, 1024);
                std::wstring raw(text + a, keepChars);
                if (keepChars < rawChars) recordTruncated = true;
                record.fields.emplace_back(L"$raw", std::move(raw));
            }
            more = more || recordTruncated;
            for (const auto& f : record.fields) {
                auto it = column.find(f.first);
                if (it == column.end()) {
                    if (headers.size() >= MAX_COLS) { more = true; continue; }
                    const size_t index = headers.size();
                    headers.push_back(f.first);
                    column.emplace(headers.back(), index);
                }
            }
            records.push_back(std::move(record));
        }
        pos = end < chars ? end + ((text[end] == L'\r' && end + 1 < chars && text[end + 1] == L'\n') ? 2u : 1u) : end;
    }
    if (pos < chars) more = true;
    if (records.empty()) return false;
    if (headers.empty()) { headers.push_back(L"$value"); column.emplace(headers.back(), 0); }

    Grid grid;
    grid.reserve(records.size() + 1);
    grid.push_back(std::move(headers));
    const size_t columnCount = grid.front().size();
    for (Record& rec : records) {
        Grid::value_type row(columnCount);
        for (auto& f : rec.fields) {
            const auto it = column.find(f.first);
            if (it != column.end()) row[it->second] = std::move(f.second);
        }
        grid.push_back(std::move(row));
    }
    sheet.firstRowNames = true;
    AddSheet(sheet, L"NDJSON", grid, more);
    return !sheet.names.empty();
}

/* ---------- CSV / TSV ---------- */

static bool CsvToGrid(const WCHAR* t, size_t n, OoxSheet& s)
{
    if (!t || !n) return false;
    /* separator sniff on the first line: comma, semicolon, tab or pipe. */
    int commas = 0, semis = 0, tabs = 0, pipes = 0;
    for (size_t i = 0; i < n && t[i] != L'\n' && t[i] != L'\r'; ++i) {
        if (t[i] == L',') ++commas;
        else if (t[i] == L';') ++semis;
        else if (t[i] == L'\t') ++tabs;
        else if (t[i] == L'|') ++pipes;
    }
    WCHAR sep = L',';
    if (tabs > commas && tabs >= semis && tabs >= pipes) sep = L'\t';
    else if (semis > commas && semis >= tabs && semis >= pipes) sep = L';';
    else if (pipes > commas && pipes >= tabs && pipes >= semis) sep = L'|';

    Grid g;
    g.emplace_back();
    std::wstring cell;
    bool quote = false, more = false;
    auto endCell = [&](bool endRow) {
        auto& r = g.back();
        if ((int)r.size() < (int)MAX_COLS) r.push_back(cell);
        else if (!cell.empty()) more = true;
        cell.clear();
        if (endRow) {
            if (g.size() >= MAX_ROWS) { more = true; return false; }
            g.emplace_back();
        }
        return true;
    };
    for (size_t k = 0; k < n; ++k) {
        const WCHAR c = t[k];
        if (quote) {
            if (c == L'"') {
                if (k + 1 < n && t[k + 1] == L'"') { if (cell.size() < 1024) cell += L'"'; ++k; }
                else quote = false;
            } else if (c == L'\n' || c == L'\r') { if (cell.size() < 1024) cell += L' '; }
            else if (cell.size() < 1024) cell += c;
            continue;
        }
        if (c == L'"' && cell.empty()) { quote = true; continue; }
        if (c == sep) { if (!endCell(false)) break; continue; }
        if (c == L'\n' || c == L'\r') {
            if (c == L'\r' && k + 1 < n && t[k + 1] == L'\n') ++k;
            if (!endCell(true)) break;
            continue;
        }
        if (cell.size() < 1024) cell += c;
    }
    if (!cell.empty() || !g.back().empty()) endCell(false); /* flush the trailing cell */
    while (!g.empty() && g.back().empty()) g.pop_back();
    if (g.empty()) return false;
    s.firstRowNames = true;
    AddSheet(s, std::wstring(), g, more);
    return true;
}

/* ---------- RTF (Word / WordPad interchange) ---------- */

static void HtmlText(const std::string& s, std::wstring& out, size_t maxChars);

/* CP1252 byte -> UTF-16 (same table as the CFB reader carries) */
static void RtfByte(std::wstring& o, u8 c)
{
    static const unsigned short hi[32] = {
        0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
        0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
        0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
        0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178
    };
    o += c >= 0x80 && c < 0xA0 ? hi[c - 0x80] : (wchar_t)c;
}

static u32 HexV(u8 c)
{
    if (c >= '0' && c <= '9') return c - '0';
    return (c | 0x20) - 'a' + 10;
}

/* Groups, control words, \uN and \'hh -> styled text. Destinations such as
   {\fonttbl} are skipped whole, and \b/\i/\ul/\strike ride the same markers
   as the DOCX reader, so the viewer paints RTF formatted at no extra cost. */
static bool RtfText(OoxRead read, void* ctx, unsigned long long size,
                    size_t maxChars, std::wstring& out)
{
    const unsigned long long cap = std::min<unsigned long long>(size, 8u << 20);
    if (cap < 6) return false;
    /* default-init: read() overwrites every byte, value-init memsets 8 MiB first */
    std::unique_ptr<u8[]> buf(new u8[(size_t)cap + 1]);
    if (!read(ctx, 0, buf.get(), (size_t)cap)) return false;
    if (memcmp(buf.get(), "{\\rtf", 5)) return false;
    const u8* p = buf.get();

    UINT cur = 0;                     /* style currently emitted */
    std::vector<UINT> st;             /* group style stack */
    std::vector<u8> skipG;            /* per group: skipped destination */
    int skipN = 0;                    /* how many of those enclose us */
    int ucSkip = 1, pend = 0;         /* \ucN fallback bytes after \uN */
    size_t i = 1;                     /* \rtfN is parsed like any control word */
    while (i < cap && out.size() < maxChars) {
        const u8 c = p[i];
        if (c == '{' || c == '}') {
            if (c == '{') { st.push_back(cur); skipG.push_back(0); }
            else {
                if (st.size()) { cur = st.back(); st.pop_back(); }
                if (skipG.size()) { if (skipG.back()) --skipN; skipG.pop_back(); }
            }
            ++i;
            continue;
        }
        if (c != '\\') {
            if (skipN || pend) { if (pend) --pend; ++i; continue; }
            if (c != '\r' && c != '\n') RtfByte(out, c);
            ++i;
            continue;
        }
        ++i;
        if (i >= cap) break;
        const u8 k = p[i];
        if (k == '\'') {              /* \'hh */
            if (i + 2 < cap && isxdigit(p[i + 1]) && isxdigit(p[i + 2])) {
                if (!skipN && !pend)
                    RtfByte(out, (u8)((HexV(p[i + 1]) << 4) | HexV(p[i + 2])));
                else if (pend) --pend;
                i += 3;
            } else ++i;
            continue;
        }
        if (k == '*') {               /* {\*unknown destination}: skip the group */
            if (skipG.size() && !skipG.back()) { skipG.back() = 1; ++skipN; }
            ++i;
            continue;
        }
        if (!isalpha(k)) {            /* control symbol */
            if (!skipN && !pend) {
                if (k == '\\' || k == '{' || k == '}') out += (wchar_t)k;
                else if (k == '~') out += L' ';
                else if (k == '_') out += L'-';
            }
            ++i;
            continue;
        }
        char w[24];
        int wn = 0;
        while (i < cap && isalpha(p[i]) && wn < 23) w[wn++] = (char)p[i++];
        w[wn] = 0;
        bool hasP = false;
        long param = 0;
        if (i < cap && (p[i] == '-' || (p[i] >= '0' && p[i] <= '9'))) {
            hasP = true;
            const bool neg = p[i] == '-';
            i += neg ? 1 : 0;
            long v = 0;
            while (i < cap && p[i] >= '0' && p[i] <= '9') { v = v * 10 + (p[i] - '0'); ++i; }
            param = neg ? -v : v;
        }
        if (i < cap && p[i] == ' ') ++i;

        if (!strcmp(w, "fonttbl") || !strcmp(w, "colortbl") || !strcmp(w, "stylesheet")
            || !strcmp(w, "info") || !strcmp(w, "pict") || !strcmp(w, "object")
            || !strcmp(w, "themedata") || !strcmp(w, "listtable") || !strcmp(w, "listoverridetable")
            || !strcmp(w, "rsidtbl") || !strcmp(w, "generator") || !strcmp(w, "xmlnstbl")
            || !strcmp(w, "latentstyles") || !strcmp(w, "datastore")) {
            if (skipG.size() && !skipG.back()) { skipG.back() = 1; ++skipN; }
            continue;
        }
        if (!strcmp(w, "par") || !strcmp(w, "line") || !strcmp(w, "sect") || !strcmp(w, "page")) {
            if (!skipN) out += L'\n';
            continue;
        }
        if (!strcmp(w, "tab")) {
            if (!skipN) out += L"    ";
            continue;
        }
        if (!strcmp(w, "endash") || !strcmp(w, "emdash")) {
            if (!skipN) out += L'-';
            continue;
        }
        if (!strcmp(w, "u")) {
            if (!skipN && hasP) {
                long v = param;
                if (v < 0) v += 65536;    /* \u carries a signed 16-bit value */
                Put(out, (u32)v);
            }
            pend = ucSkip;
            continue;
        }
        if (!strcmp(w, "uc")) { ucSkip = hasP ? (int)param : 1; continue; }
        if (!strcmp(w, "bin")) { i += (size_t)std::max<long>(0, hasP ? param : 0); continue; }
        if (!strcmp(w, "plain") || !strcmp(w, "pard")) {
            if (!skipN) StyleTo(out, 0, cur);
            continue;
        }
        UINT bit = 0;
        bool on = true;
        if (!strcmp(w, "b")) bit = F_B;
        else if (!strcmp(w, "i")) bit = F_I;
        else if (!strcmp(w, "ul")) bit = F_U;
        else if (!strcmp(w, "ulnone")) { bit = F_U; on = false; }
        else if (!strcmp(w, "strike")) bit = F_S;
        else continue;
        if (hasP && !param) on = false;      /* \b0, \i0, ... turn it off */
        if (!skipN) {
            const UINT want = on ? (cur | bit) : (cur & ~bit);
            StyleTo(out, want, cur);   /* emits the toggle markers */
        }
    }
    StyleTo(out, 0, cur);
    return !out.empty();
}

/* ---------- EML / MHT (MIME) ---------- */

static std::string B64(const u8* s, size_t n)
{
    static const char* T = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string o;
    int val = 0, bits = 0;
    for (size_t i = 0; i < n; ++i) {
        const u8 c = s[i];
        if (c == '=') break;
        if (c == '\r' || c == '\n' || c == ' ' || c == '\t') continue;
        const char* q = (const char*)memchr(T, c, 64);
        if (!q) continue;
        val = (val << 6) | (int)(q - T);
        bits += 6;
        if (bits >= 8) { bits -= 8; o.push_back((char)((val >> bits) & 0xFF)); }
    }
    return o;
}

static std::string QP(const u8* s, size_t n)
{
    std::string o;
    for (size_t i = 0; i < n; ++i) {
        const u8 c = s[i];
        if (c == '=' && i + 2 < n && isxdigit(s[i + 1]) && isxdigit(s[i + 2])) {
            o.push_back((char)((HexV(s[i + 1]) << 4) | HexV(s[i + 2])));
            i += 2;
        } else if (c == '=' && i + 1 < n && (s[i + 1] == '\n' || s[i + 1] == '\r')) {
            if (s[i + 1] == '\r' && i + 2 < n && s[i + 2] == '\n') ++i;
            ++i;                          /* soft line break */
        } else o.push_back((char)c);
    }
    return o;
}

/* same as Decode but keeps real line breaks (mail bodies) */
static void DecodeNl(std::wstring& o, const char* s, size_t n)
{
    for (size_t i = 0; i < n;) {
        u32 c = (u8)s[i++];
        if (c == '&') {
            const char* z = (const char*)memchr(s + i, ';', std::min<size_t>(n - i, 10));
            if (z) {
                const std::string e(s + i, z);
                c = e == "amp" ? '&' : e == "lt" ? '<' : e == "gt" ? '>' : e == "quot" ? '"' : e == "apos" ? '\'' :
                    e.size() > 1 && e[0] == '#' ? (u32)strtoul(e.c_str() + (e[1] == 'x' ? 2 : 1), nullptr, e[1] == 'x' ? 16 : 10) : '?';
                i = z - s + 1;
            }
        } else if (c >= 0xC0) {
            const int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : 1;
            c &= 0x3F >> more;
            for (int k = 0; k < more && i < n; ++k) c = c << 6 | ((u8)s[i++] & 0x3F);
        }
        if (c == '\r') continue;
        if (c == '\t') { o += L"    "; continue; }
        if (c == '\n') { o += L'\n'; continue; }
        if (c < 0x20) c = ' ';
        o += (wchar_t)c;
    }
}

/* RFC 2047 =?charset?B/Q?text?= runs inside header values */
static std::wstring Rfc2047(const std::string& v)
{
    std::wstring o;
    size_t i = 0;
    while (i < v.size()) {
        const size_t a = v.find("=?", i);
        if (a == std::string::npos) { Decode(o, v.data() + i, v.size() - i); break; }
        Decode(o, v.data() + i, a - i);
        const size_t c1 = v.find('?', a + 2);
        if (c1 == std::string::npos) break;
        const size_t c2 = v.find('?', c1 + 1);
        if (c2 == std::string::npos) break;
        const size_t e = v.find("?=", c2 + 1);
        if (e == std::string::npos) break;
        const std::string enc = v.substr(c1 + 1, c2 - c1 - 1);
        std::string raw = v.substr(c2 + 1, e - c2 - 1);
        std::string dec;
        if (enc == "B" || enc == "b") dec = B64((const u8*)raw.data(), raw.size());
        else if (enc == "Q" || enc == "q") {
            for (char& ch : raw) if (ch == '_') ch = ' ';
            dec = QP((const u8*)raw.data(), raw.size());
        }
        const bool utf8 = _strnicmp(v.c_str() + a + 2, "utf-8", 5) == 0;
        if (utf8) Decode(o, dec.data(), dec.size());
        else for (size_t k = 0; k < dec.size(); ++k) RtfByte(o, (u8)dec[k]);
        i = e + 2;
    }
    return o;
}

/* lowercased-insensitive header value with folded continuation lines */
static std::string MimeHdr(const std::string& hdrs, const char* name)
{
    const size_t nl = strlen(name);
    size_t i = 0;
    while (i < hdrs.size()) {
        const size_t e = std::min(hdrs.find('\n', i), hdrs.size());
        if (hdrs.size() - i > nl && !_strnicmp(hdrs.c_str() + i, name, nl) && hdrs[i + nl] == ':') {
            std::string v(hdrs, i + nl + 1, e - i - nl - 1);
            size_t a = 0;                       /* trim both ends */
            while (a < v.size() && (v[a] == ' ' || v[a] == '\t')) ++a;
            v.erase(0, a);
            while (!v.empty() && (v.back() == '\r' || v.back() == ' ' || v.back() == '\t')) v.pop_back();
            size_t j = e + 1;         /* folding: continuations start with a space */
            while (j < hdrs.size() && (hdrs[j] == ' ' || hdrs[j] == '\t')) {
                const size_t e2 = std::min(hdrs.find('\n', j), hdrs.size());
                v.append(hdrs, j, e2 - j);
                j = e2 + 1;
            }
            return v;
        }
        i = e + 1;
    }
    return std::string();
}

static std::string MimeParam(const std::string& v, const char* name)
{
    const std::string needle = std::string(name) + '=';
    for (size_t i = 0; i + needle.size() <= v.size(); ++i) {
        if (_strnicmp(v.c_str() + i, needle.c_str(), needle.size())) continue;
        size_t a = i + needle.size();
        if (a < v.size() && (v[a] == '"' || v[a] == '\'')) {
            const char q = v[a++];
            const size_t e = v.find(q, a);
            if (e == std::string::npos) break;
            return v.substr(a, e - a);
        }
        const size_t e = std::min(v.find(';', a), v.size());
        return v.substr(a, e - a);
    }
    return std::string();
}

static void MimeLeaf(const std::string& hdrs, const u8* body, size_t bn,
                     size_t maxChars, std::wstring& out, bool* got)
{
    const std::string ctype = MimeHdr(hdrs, "Content-Type");
    const std::string dispo = MimeHdr(hdrs, "Content-Disposition");
    const std::string cte = MimeHdr(hdrs, "Content-Transfer-Encoding");
    if (dispo.find("attachment") != std::string::npos) return;

    std::string raw;
    if (_strnicmp(cte.c_str(), "base64", 6) == 0) raw = B64(body, bn);
    else if (_strnicmp(cte.c_str(), "quoted-printable", 16) == 0) raw = QP(body, bn);
    else raw.assign((const char*)body, std::min<size_t>(bn, (size_t)(2u << 20)));

    if (_strnicmp(ctype.c_str(), "text/html", 9) == 0) {
        if (!memchr(raw.data(), '<', std::min<size_t>(raw.size(), 4096))) return;
        HtmlText(raw, out, maxChars);
        *got = true;
        return;
    }
    if (ctype.empty() || _strnicmp(ctype.c_str(), "text/", 5) == 0
        || _strnicmp(ctype.c_str(), "message/", 8) == 0) {
        const std::string cset = MimeParam(ctype, "charset");
        if (_stricmp(cset.c_str(), "utf-8") == 0 || _stricmp(cset.c_str(), "utf8") == 0
            || _stricmp(cset.c_str(), "us-ascii") == 0)
            DecodeNl(out, raw.data(), raw.size()); /* paragraphs stay paragraphs */
        else
            for (size_t i = 0; i < raw.size() && out.size() < maxChars; ++i) {
                const u8 c = raw[i];
                if (c == '\r') continue;
                if (c == '\n') { out += L'\n'; continue; }
                RtfByte(out, c);
            }
        *got = true;
    }
}

/* multipart bodies: split on boundary lines and recurse into each part */
static void MimePart(const std::string& hdrs, const u8* body, size_t bn,
                     int depth, size_t maxChars, std::wstring& out, bool* got)
{
    if (depth > 4 || out.size() >= maxChars) return;
    const std::string ctype = MimeHdr(hdrs, "Content-Type");
    const std::string dispo = MimeHdr(hdrs, "Content-Disposition");
    if (dispo.find("attachment") != std::string::npos) return;

    if (_strnicmp(ctype.c_str(), "multipart/", 10) == 0) {
        const std::string bnd = MimeParam(ctype, "boundary");
        if (bnd.empty()) return;
        const std::string dash = "--" + bnd;
        const size_t dl = dash.size();
        size_t pos = 0;
        std::string subH;
        size_t subB = 0;
        bool open = false;
        while (pos < bn && out.size() < maxChars) {
            const u8* nl = (const u8*)memchr(body + pos, '\n', bn - pos);
            const size_t e = nl ? (size_t)(nl - body) + 1 : bn;
            if (bn - pos >= dl && !memcmp(body + pos, dash.data(), dl)) {
                if (open) MimePart(subH, body + subB, pos - subB, depth + 1, maxChars, out, got);
                if (bn - pos >= dl + 2 && body[pos + dl] == '-' && body[pos + dl + 1] == '-')
                    break;                    /* closing boundary */
                size_t h = pos + dl;
                if (h < bn && body[h] == '\r') ++h;
                if (h < bn && body[h] == '\n') ++h;
                subH.clear();
                subB = bn;
                for (size_t k = h; k < bn; ) {
                    const u8* n2 = (const u8*)memchr(body + k, '\n', bn - k);
                    const size_t e2 = n2 ? (size_t)(n2 - body) + 1 : bn;
                    if (e2 - k <= 2) { subB = e2; break; } /* blank line */
                    subH.append((const char*)body + k, e2 - k);
                    k = e2;
                }
                if (subH.empty()) subB = h;
                open = true;
            }
            pos = e;
        }
        if (open) MimePart(subH, body + subB, bn > subB ? bn - subB : 0, depth + 1, maxChars, out, got);
        return;
    }
    MimeLeaf(hdrs, body, bn, maxChars, out, got);
}

static bool EmlText(OoxRead read, void* ctx, unsigned long long size,
                    size_t maxChars, std::wstring& out)
{
    const unsigned long long cap64 = std::min<unsigned long long>(size, 8u << 20);
    if (cap64 < 8) return false;
    /* The cap is bounded to 8 MiB, so the conversion is safe on Win32 and x64. */
    const size_t cap = static_cast<size_t>(cap64);
    /* default-init: read() overwrites every byte */
    std::unique_ptr<u8[]> buf(new u8[cap]);
    if (!read(ctx, 0, buf.get(), cap)) return false;

    /* headers end at the first blank line */
    size_t hb = cap;
    for (size_t i = 0; i + 1 < cap; ++i) {
        if (buf[i] != '\n') continue;
        if (buf[i + 1] == '\n') { hb = i + 2; break; }
        if (buf[i + 1] == '\r' && i + 2 < cap && buf[i + 2] == '\n') { hb = i + 3; break; }
    }
    std::string hdrs((const char*)buf.get(), hb);
    const u8* body = buf.get() + hb;
    const size_t bn = cap - hb;

    bool got = false;
    const std::string subject = MimeHdr(hdrs, "Subject");
    if (!subject.empty()) {
        out += L'\x0B';
        out += L'\x01';
        out += Rfc2047(subject);
        out += L'\x02';
        out += L'\x0C';
        out += L'\n';
        got = true;
    }
    if (out.size() < maxChars) {
        const std::string from = MimeHdr(hdrs, "From");
        if (!from.empty()) { out += Rfc2047(from); out += L'\n'; got = true; }
    }
    if (out.size() < maxChars) {
        const std::string date = MimeHdr(hdrs, "Date");
        if (!date.empty()) { Decode(out, date.data(), date.size()); out += L'\n'; }
    }
    if (out.size() < maxChars) {
        out += L'\n';
        MimePart(hdrs, body, bn, 0, maxChars, out, &got);
    }
    return got;
}

/* ---------- TAR (content listing, ustar/GNU) ---------- */

static void HumanSize(unsigned long long b, std::wstring& o); /* defined below */

static bool TarList(OoxRead read, void* ctx, unsigned long long size,
                    size_t maxChars, std::wstring& out)
{
    unsigned long long off = 0;
    UINT n = 0;
    std::wstring longName;
    while (off + 512 <= size && n < 400) {
        u8 h[512];
        if (!read(ctx, off, h, 512)) break;
        off += 512;
        if (h[0] == 0) break;             /* end-of-archive marker */
        char name[101];
        memcpy(name, h, 100);
        name[100] = 0;
        const char type = h[156] ? (char)h[156] : '0';
        unsigned long long sz = 0;
        for (int k = 0; k < 12 && h[124 + k] >= '0' && h[124 + k] <= '7'; ++k)
            sz = sz * 8 + (unsigned long long)(h[124 + k] - '0');
        if (sz > ~0ull - 511) return false;
        const unsigned long long data = ((sz + 511) / 512) * 512;
        if (data > size - off) break; /* truncated member / corrupt size */
        if (type == 'L') {                /* GNU long name: data holds the name */
            std::vector<u8> d((size_t)std::min<unsigned long long>(sz, 4096));
            if (read(ctx, off, d.data(), (unsigned)d.size())) {
                longName.clear();
                Decode(longName, (const char*)d.data(), d.size());
                const size_t z = longName.find(L'\0');
                if (z != std::wstring::npos) longName.resize(z);
            }
            off += data;
            continue;
        }
        if (type == 'x' || type == 'g') { off += data; continue; } /* pax headers */
        if (type == '0' || type == '5') {
            if (out.size() >= maxChars) break;
            const std::wstring nm = longName.size() ? longName
                                  : [&] { std::wstring t; Decode(t, name, strlen(name)); return t; }();
            out += nm;
            std::wstring szW;
            HumanSize(type == '5' ? 0 : sz, szW);
            out += L"  ";
            out += L'\x0F';
            out += szW;
            out += L'\x10';
            out += L'\n';
            ++n;
        }
        longName.clear();
        off += data;
    }
    if (n >= 400 && off + 512 <= size) { EmitDim(out, L'\x2026'); out += L'\n'; }
    return n > 0;
}

/* ---------- GZIP (RFC 1952) — reuse the ZIP raw-DEFLATE decoder ---------- */

struct MemBytes { const char* p; size_t n; };
static bool MemRead(void* ctx, unsigned long long off, void* dst, size_t n)
{
    const MemBytes* m = (const MemBytes*)ctx;
    if (!m || off > m->n || n > m->n - (size_t)off) return false;
    if (n) memcpy(dst, m->p + (size_t)off, n);
    return true;
}

static u32 GzCrc32(const char* p, size_t n)
{
    static const std::array<u32, 256> table = [] {
        std::array<u32, 256> t{};
        for (u32 i = 0; i < 256; ++i) {
            u32 c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? (c >> 1) ^ 0xEDB88320u : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    u32 c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) c = table[(c ^ (u8)p[i]) & 255] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

/* One RFC 1952 member. Output is bounded; when capped, the preview is a
   deliberate prefix and the trailer checksum cannot be checked. */
static bool GzipInflate(OoxRead read, void* ctx, unsigned long long size,
                        size_t cap, std::string& out, bool* wasTruncated = nullptr)
{
    out.clear();
    if (wasTruncated) *wasTruncated = false;
    if (!read || size < 18 || size > (64ull << 20) || !cap) return false;
    const size_t n = (size_t)size;
    /* default-init: read() fills every byte; vector value-init memsets up to 64 MiB */
    std::unique_ptr<u8[]> in(new u8[n]);
    if (!read(ctx, 0, in.get(), n)) return false;
    if (in[0] != 0x1F || in[1] != 0x8B || in[2] != 8 || (in[3] & 0xE0)) return false;
    const u8 flags = in[3];
    size_t at = 10;
    if (flags & 4) {
        if (at + 2 > n - 8) return false;
        const size_t extra = R16(in.get() + at); at += 2;
        if (extra > n - 8 - at) return false;
        at += extra;
    }
    auto skipString = [&]() {
        while (at < n - 8 && in[at]) ++at;
        if (at >= n - 8) return false;
        ++at;
        return true;
    };
    if ((flags & 8) && !skipString()) return false;
    if ((flags & 16) && !skipString()) return false;
    if (flags & 2) {
        if (at + 2 > n - 8 || (u16)GzCrc32((const char*)in.get(), at) != R16(in.get() + at)) return false;
        at += 2;
    }
    if (at >= n - 8) return false;
    const size_t deflateBytes = n - 8 - at;
    if (!Inflate(in.get() + at, deflateBytes, out, cap + 1)) return false;
    const bool truncated = out.size() > cap;
    if (wasTruncated) *wasTruncated = truncated;
    if (truncated) out.resize(cap);
    else {
        const u32 crc = R32(in.get() + n - 8);
        const u32 isize = R32(in.get() + n - 4);
        if ((u32)out.size() != isize || GzCrc32(out.data(), out.size()) != crc) return false;
    }
    return true;
}

static bool IsTarBytes(const std::string& s)
{
    return s.size() >= 512 && !memcmp(s.data() + 257, "ustar", 5);
}

static bool LooksTextPayload(const std::string& s)
{
    if (s.size() >= 2 && (((u8)s[0] == 0xFF && (u8)s[1] == 0xFE) ||
                          ((u8)s[0] == 0xFE && (u8)s[1] == 0xFF))) return true;
    const size_t n = std::min<size_t>(s.size(), 4096);
    if (!n) return true;
    size_t bad = 0;
    for (size_t i = 0; i < n; ++i) {
        const u8 c = (u8)s[i];
        if (c == 0 || (c < 0x09) || (c > 0x0D && c < 0x20)) ++bad;
    }
    return bad <= std::max<size_t>(1, n / 50);
}

static bool GzValidUtf8(const char* p, size_t n)
{
    for (size_t i = 0; i < n;) {
        const u8 a = (u8)p[i++];
        if (a < 0x80) continue;
        if (a >= 0xC2 && a <= 0xDF) {
            if (i >= n || ((u8)p[i++] & 0xC0) != 0x80) return false;
        } else if (a >= 0xE0 && a <= 0xEF) {
            if (i + 1 >= n) return false;
            const u8 b = (u8)p[i++], c = (u8)p[i++];
            if ((c & 0xC0) != 0x80 ||
                (a == 0xE0 ? (b < 0xA0 || b > 0xBF) :
                 a == 0xED ? (b < 0x80 || b > 0x9F) : ((b & 0xC0) != 0x80))) return false;
        } else if (a >= 0xF0 && a <= 0xF4) {
            if (i + 2 >= n) return false;
            const u8 b = (u8)p[i++], c = (u8)p[i++], d = (u8)p[i++];
            if ((c & 0xC0) != 0x80 || (d & 0xC0) != 0x80 ||
                (a == 0xF0 ? (b < 0x90 || b > 0xBF) :
                 a == 0xF4 ? (b < 0x80 || b > 0x8F) : ((b & 0xC0) != 0x80))) return false;
        } else return false;
    }
    return true;
}

static void GzAppendChar(std::wstring& out, u32 c)
{
    if (c == '\r') return;
    if (c == '\n') { out += L'\n'; return; }
    if (c == '\t') { out += L"    "; return; }
    if (c < 0x20) c = L' ';
    if (sizeof(wchar_t) == 2 && c > 0xFFFF) {
        c -= 0x10000;
        out += (wchar_t)(0xD800 + (c >> 10));
        out += (wchar_t)(0xDC00 + (c & 0x3FF));
    } else out += (wchar_t)c;
}

/* Decode common GZIP text encodings without pulling in a conversion library:
   UTF-8 (strict), UTF-16 LE/BE by BOM, then Windows-1252 for legacy text. */
static void DecodeRawText(std::wstring& out, const char* p, size_t n)
{
    if (n >= 2 && (((u8)p[0] == 0xFF && (u8)p[1] == 0xFE) ||
                   ((u8)p[0] == 0xFE && (u8)p[1] == 0xFF))) {
        const bool be = (u8)p[0] == 0xFE;
        for (size_t i = 2; i + 1 < n; i += 2) {
            u32 c = be ? ((u8)p[i] << 8) | (u8)p[i + 1]
                       : (u8)p[i] | ((u8)p[i + 1] << 8);
            if (c >= 0xD800 && c <= 0xDBFF && i + 3 < n) {
                const u32 lo = be ? ((u8)p[i + 2] << 8) | (u8)p[i + 3]
                                  : (u8)p[i + 2] | ((u8)p[i + 3] << 8);
                if (lo >= 0xDC00 && lo <= 0xDFFF) {
                    c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
                    i += 2;
                } else c = 0xFFFD;
            } else if (c >= 0xD800 && c <= 0xDFFF) c = 0xFFFD;
            GzAppendChar(out, c);
        }
        return;
    }
    size_t i = n >= 3 && (u8)p[0] == 0xEF && (u8)p[1] == 0xBB && (u8)p[2] == 0xBF ? 3 : 0;
    const bool utf8 = GzValidUtf8(p + i, n - i);
    static const u16 cp1252[32] = {
        0x20AC,0x0081,0x201A,0x0192,0x201E,0x2026,0x2020,0x2021,
        0x02C6,0x2030,0x0160,0x2039,0x0152,0x008D,0x017D,0x008F,
        0x0090,0x2018,0x2019,0x201C,0x201D,0x2022,0x2013,0x2014,
        0x02DC,0x2122,0x0161,0x203A,0x0153,0x009D,0x017E,0x0178
    };
    if (!utf8) {
        for (; i < n; ++i) {
            u32 c = (u8)p[i];
            if (c >= 0x80 && c < 0xA0) c = cp1252[c - 0x80];
            GzAppendChar(out, c);
        }
        return;
    }
    while (i < n) {
        u32 c = (u8)p[i++];
        if (c >= 0xC2) {
            const int more = c < 0xE0 ? 1 : c < 0xF0 ? 2 : 3;
            u32 v = c & (more == 1 ? 0x1F : more == 2 ? 0x0F : 0x07);
            for (int k = 0; k < more; ++k) v = (v << 6) | ((u8)p[i++] & 0x3F);
            c = v;
        }
        GzAppendChar(out, c);
    }
}

/* ---------- ZIP family: content listing ---------- */

static void HumanSize(unsigned long long b, std::wstring& o)
{
    wchar_t buf[32];
    if (b < 1024)             swprintf(buf, 32, L"%llu B", b);
    else if (b < (1ull << 20))    swprintf(buf, 32, L"%.1f KB", (double)b / 1024.0);
    else if (b < 1ull << 30)  swprintf(buf, 32, L"%.1f MB", (double)b / 1048576.0);
    else                      swprintf(buf, 32, L"%.2f GB", (double)b / 1073741824.0);
    o += buf;
}

/* ---------- EPUB: text of the reading order ---------- */

/* XHTML/HTML -> text; style/script/head/svg subtrees are skipped */
static void HtmlText(const std::string& s, std::wstring& out, size_t maxChars)
{
    Xml x(s); Tok t;
    int skip = 0;
    while (out.size() < maxChars && x.Next(t)) {
        if (!t.tag) { if (!skip) Decode(out, t.s, t.n); continue; }
        const std::string& n = t.name;
        if (n == "style" || n == "script" || n == "head" || n == "svg") {
            if (!t.empty) skip += t.close ? -1 : 1;
            continue;
        }
        if (skip) continue;
        if (t.close || t.empty) {
            if (n == "p" || n == "div" || n == "br" || n == "li" || n == "tr" ||
                (n.size() == 2 && n[0] == 'h' && n[1] >= '1' && n[1] <= '6'))
                out += L'\n';
        } else {
            if (n == "p" || n == "div" || n == "br" || n == "li" || n == "tr" ||
                (n.size() == 2 && n[0] == 'h' && n[1] >= '1' && n[1] <= '6'))
                out += L'\n';
        }
    }
}

static void UrlUnescape(std::string& s)
{
    for (size_t i = 0; i + 2 < s.size(); ++i)
        if (s[i] == '%' && isxdigit((u8)s[i + 1]) && isxdigit((u8)s[i + 2])) {
            const char hex[3] = { s[i + 1], s[i + 2], 0 };
            s.replace(i, 3, 1, (char)strtoul(hex, nullptr, 16));
        }
}

static bool Epub(Zip& z, size_t maxChars, std::wstring& out)
{
    const std::string cont = z.Part("META-INF/container.xml", 64u << 10);
    if (cont.empty()) return false;
    std::string opf;
    {
        Xml x(cont); Tok t;
        while (x.Next(t))
            if (t.tag && !t.close && t.name == "rootfile") { opf = Attr(t, "full-path"); break; }
    }
    if (opf.empty()) return false;
    const std::string od = z.Part(opf.c_str(), 1u << 20);
    if (od.empty()) return false;

    std::vector<std::pair<std::string, std::string>> man; /* id, href */
    std::vector<std::string> spine;
    {
        Xml x(od); Tok t;
        bool inSpine = false;
        while (x.Next(t)) {
            if (!t.tag) continue;
            const std::string& n = t.name;
            if (!t.close && n == "item") man.emplace_back(Attr(t, "id"), Attr(t, "href"));
            else if (n == "spine") inSpine = !t.close && !t.empty;
            else if (inSpine && !t.close && n == "itemref") spine.push_back(Attr(t, "idref"));
        }
    }
    std::string base;
    const size_t sl = opf.rfind('/');
    if (sl != std::string::npos) base = opf.substr(0, sl + 1);

    /* manifest lookup by id: the linear rescan per spine entry is O(spine×man) */
    std::unordered_map<std::string, std::string> manById;
    manById.reserve(man.size());
    for (auto& m : man) manById[m.first] = std::move(m.second); /* last wins, as before */

    int docs = 0;
    for (const auto& id : spine) {
        if (docs >= 8 || out.size() >= maxChars) break;
        std::string href;
        const auto hit = manById.find(id);
        if (hit != manById.end()) href = hit->second;
        if (href.empty()) continue;
        UrlUnescape(href);
        const size_t dot = href.rfind('.');
        if (dot == std::string::npos ||
            (_stricmp(href.c_str() + dot, ".xhtml") && _stricmp(href.c_str() + dot, ".html") && _stricmp(href.c_str() + dot, ".htm")))
            continue;
        const std::string s = z.Part((base + href).c_str(), 2u << 20);
        if (s.empty() || !memchr(s.data(), '<', std::min<size_t>(s.size(), 4096)))
            continue; /* not a document (cover images etc.) */
        ++docs;
        HtmlText(s, out, maxChars);
    }
    return docs > 0;
}

#include "4PeekRich.inl"
#include "4PeekPptx.inl"

/* Remove leading/trailing LF markers in one pass. Repeated erase(begin())
   shifted the whole document for every leading blank line (quadratic on files
   beginning with long blank runs). */
static void TrimOuterLf(std::wstring& text)
{
    size_t first = 0, last = text.size();
    while (first < last && text[first] == L'\n') ++first;
    while (last > first && text[last - 1] == L'\n') --last;
    if (first) text.erase(0, first);
    text.resize(last - first);
    if (text.empty()) text = L"\n";
}

} /* namespace */

static bool DocPropsFromZip(Zip& z, OoxKind kind, int* pages, int* slides);

/* shared with the CFB reader (4PeekCfb.cpp) and the word/odf text tables */
bool OoxToRtf(OoxRead read, void* ctx, unsigned long long size, int doc,
              std::string& rtf, int* pageTw, int* marTw, int* pages, int* pics)
{
    try {
        *pageTw = 11906; *marTw = 1440;
        if (pages) *pages = -1;
        if (pics) *pics = -1;
        Zip z;
        z.read = read; z.ctx = ctx; z.size = size;
        if (doc == DOC_DOCX) {
            if (!z.Open() || !DocxRtf(z, rtf, pageTw, marTw)) return false;
            if (pages) DocPropsFromZip(z, OOX_WORD, pages, nullptr);
            return true;
        }
        if (doc == DOC_PPTX) {
            int n = -1, p = 0;
            if (!z.Open() || !PptxRtf(z, rtf, pageTw, marTw, &n, &p)) return false;
            if (pages) *pages = n;
            if (pics) *pics = p;
            return true;
        }
        if (doc == DOC_WORD97 || doc == DOC_PPT) {
            /* a .doc that is really RTF is common */
            char head[5] = {};
            if (doc == DOC_WORD97 && size > 5 && size <= (24u << 20) && read(ctx, 0, head, 5) &&
                !memcmp(head, "{\\rtf", 5)) {
                std::string d((size_t)size, 0);
                if (!read(ctx, 0, d.data(), d.size())) return false;
                RtfNeutralize(d, pageTw, marTw);
                rtf.swap(d);
                return true;
            }
            return CfbToRtf(read, ctx, size, doc == DOC_PPT, rtf, pageTw, marTw, pages, pics);
        }
        if ((doc == DOC_ODT || doc == DOC_ODP) && z.Open()) {
            const std::string c = z.Part("content.xml", 24u << 20);
            const bool ok = !c.empty() && OdtRtf(z.Part("styles.xml", 8u << 20), c, &z, rtf, pageTw, marTw,
                                                 doc == DOC_ODP);
            if (ok && pages)
                DocPropsFromZip(z, doc == DOC_ODP ? OOX_ODF_SLIDES : OOX_ODF_TEXT, pages, nullptr);
            return ok;
        }
        if (!size || size > (24u << 20)) return false;
        std::string d((size_t)size, 0);
        if (!read(ctx, 0, d.data(), d.size())) return false;
        if (doc == DOC_ODT) return OdtRtf(std::string(), d, nullptr, rtf, pageTw, marTw, false);
        if (doc == DOC_FB2) return Fb2Rtf(d, rtf);
        if (doc == DOC_MD) return MarkdownRtf(d, rtf);
        if (d.compare(0, 5, "{\\rtf")) return false;
        RtfNeutralize(d, pageTw, marTw);
        rtf.swap(d);
        return true;
    } catch (...) { return false; }
}

bool IsDateFormat(const std::string& f)
{
    bool quoted = false, br = false;
    for (size_t i = 0; i < f.size(); ++i) {
        const char c = f[i];
        if (c == '\\') { ++i; continue; }
        if (c == '&') { i = f.find(';', i); if (i == std::string::npos) break; continue; }
        if (c == '"') quoted = !quoted;
        else if (c == '[') br = true;
        else if (c == ']') br = false;
        else if (!quoted && !br && strchr("ymdhsYMDHS", c)) return true;
    }
    return false;
}

void OoxSheetAdd(OoxSheet& s, const std::wstring& name, OoxGrid& g, bool more)
{
    AddSheet(s, name, g, more);
}


bool OoxmlToText(OoxRead read, void* ctx, unsigned long long size,
                 OoxKind kind, size_t maxChars, std::wstring& out,
                 int* pages, int* slides)
{
    try {
        if (pages) *pages = -1;
        if (slides) *slides = -1;
        if (kind <= OOX_NONE) return false;
        bool ok = false;
        if (kind == OOX_GZ || kind == OOX_TGZ) {
            std::string expanded;
            const size_t cap = kind == OOX_TGZ ? (64u << 20)
                : std::min<size_t>(64u << 20, std::max<size_t>(1u << 20, maxChars * 3));
            if (!GzipInflate(read, ctx, size, cap, expanded)) return false;
            if (kind == OOX_TGZ && !IsTarBytes(expanded)) return false;
            if (IsTarBytes(expanded)) {
                MemBytes mem{ expanded.data(), expanded.size() };
                ok = TarList(MemRead, &mem, mem.n, maxChars, out);
            } else {
                if (!LooksTextPayload(expanded)) return false;
                DecodeRawText(out, expanded.data(), expanded.size());
                ok = !out.empty();
            }
            if (!ok) return false;
            if (out.size() > maxChars) out.resize(maxChars);
            TrimOuterLf(out);
            return true;
        } else if (kind == OOX_RTF || kind == OOX_EML || kind == OOX_TAR) {
            /* raw formats with no container */
            ok = kind == OOX_RTF ? RtfText(read, ctx, size, maxChars, out)
               : kind == OOX_EML ? EmlText(read, ctx, size, maxChars, out)
               : TarList(read, ctx, size, maxChars, out);
            if (!ok) return false;
            if (out.size() > maxChars) out.resize(maxChars);
            TrimOuterLf(out);
            return true;
        }
        Zip z;
        z.read = read; z.ctx = ctx; z.size = size;
        bool zipped = false;
        if (kind == OOX_ODF_TEXT || kind == OOX_ODF_SLIDES) {
            std::string doc;
            zipped = z.Open();
            if (zipped) doc = z.Part("content.xml", 24u << 20);
            else if (!OdfContent(z, read, ctx, size, doc)) return false; /* flat ODF */
            if (doc.empty()) return false;
            ok = OdfText(doc, kind == OOX_ODF_SLIDES, maxChars, out);
        } else {
            if (!z.Open()) return false;
            zipped = true;
            switch (kind) {
            case OOX_WORD:    ok = Docx(z, maxChars, out); break;
            case OOX_SLIDES:  ok = Pptx(z, maxChars, out); break;
            case OOX_EPUB:    ok = Epub(z, maxChars, out); break;
            default: return false;
            }
        }
        if (!ok) return false;
        if (zipped && (pages || slides) &&
            (kind == OOX_WORD || kind == OOX_SLIDES ||
             kind == OOX_ODF_TEXT || kind == OOX_ODF_SLIDES))
            DocPropsFromZip(z, kind, pages, slides);
        if (out.size() > maxChars) out.resize(maxChars);
        TrimOuterLf(out);
        return true;
    } catch (...) { return false; } /* out of memory: let the handler try */
}

/* Read optional page/slide metadata from the already-open ZIP directory.
   Keeping this on the parser's existing Zip object avoids reparsing the
   central directory and reopening the same file a second time. */
static bool DocPropsFromZip(Zip& z, OoxKind kind, int* pages, int* slides)
{
    try {
        if (pages) *pages = -1;
        if (slides) *slides = -1;
        std::string doc;
        if (kind == OOX_ODF_TEXT || kind == OOX_ODF_SHEET || kind == OOX_ODF_SLIDES) {
            doc = z.Part("meta.xml", 1u << 20);
            if (doc.empty()) return false;
            Xml x(doc); Tok t;
            bool inPc = false;
            while (x.Next(t)) {
                if (!t.tag) {
                    if (inPc && pages) *pages = atoi(std::string(t.s, t.n).c_str());
                    continue;
                }
                if (t.name == "page-count") inPc = !t.close && !t.empty;
            }
            return pages && *pages > 0;
        }
        doc = z.Part("docProps/app.xml", 1u << 20);
        if (doc.empty()) return false;
        Xml x(doc); Tok t;
        bool inP = false, inS = false;
        while (x.Next(t)) {
            if (!t.tag) {
                if (inP && pages) *pages = atoi(std::string(t.s, t.n).c_str());
                else if (inS && slides) *slides = atoi(std::string(t.s, t.n).c_str());
                continue;
            }
            if (t.name == "Pages") inP = !t.close && !t.empty;
            else if (t.name == "Slides") inS = !t.close && !t.empty;
        }
        return true;
    } catch (...) { return false; }
}

/* wide -> narrow UTF-8 for member lookup by name */
static std::string Utf8Of(const std::wstring& w)
{
    std::string o;
    for (wchar_t c : w) {
        if (c < 0x80) o += (char)c;
        else if (c < 0x800) { o += (char)(0xC0 | c >> 6); o += (char)(0x80 | (c & 0x3F)); }
        else { o += (char)(0xE0 | c >> 12); o += (char)(0x80 | ((c >> 6) & 0x3F)); o += (char)(0x80 | (c & 0x3F)); }
    }
    return o;
}

bool OoxZipEntries(OoxRead read, void* ctx, unsigned long long size,
                   std::vector<OoxZipEntry>& out)
{
    try {
        Zip z;
        z.read = read; z.ctx = ctx; z.size = size;
        z.withName = false; /* listings never look members up by name */
        if (!z.Open()) return false;
        out.reserve(z.idx.size());
        for (const auto& e : z.idx) {
            OoxZipEntry x{}; /* isDir must start false */
            if (e.utf8) Decode(x.name, e.name, e.nl);
            else for (u32 k = 0; k < e.nl; ++k) x.name += (wchar_t)(u8)e.name[k];
            while (!x.name.empty() && (x.name.back() == L'/' || x.name.back() == L'\\')) {
                x.isDir = true;
                x.name.pop_back();
            }
            x.size = e.usize;
            x.dosTime = e.dosTime;
            x.dosDate = e.dosDate;
            out.push_back(std::move(x));
        }
        return true;
    } catch (...) { return false; }
}

/* One open archive kept for the Explorer-like lister (UI thread): the listing
   and every member extraction used to re-read the central directory per call.
   Keyed by path + size; the reader is re-bound per call, so callers may open
   and close their own handles freely. Worker threads keep using the plain
   functions above. */
static Zip g_uiZip;
static std::wstring g_uiZipPath;
static unsigned long long g_uiZipSize = 0;
static bool g_uiZipOk = false;

static Zip* ZipForUi(const WCHAR* path, OoxRead read, void* ctx, unsigned long long size)
{
    if (g_uiZipOk && g_uiZipPath == path && g_uiZipSize == size) {
        g_uiZip.read = read;
        g_uiZip.ctx = ctx;
        return &g_uiZip;
    }
    g_uiZipOk = false;
    g_uiZip = Zip();
    g_uiZip.read = read; g_uiZip.ctx = ctx; g_uiZip.size = size;
    if (!g_uiZip.Open()) return nullptr;
    g_uiZipPath = path;
    g_uiZipSize = size;
    g_uiZipOk = true;
    return &g_uiZip;
}

bool OoxZipEntriesPath(const WCHAR* path, OoxRead read, void* ctx, unsigned long long size,
                       std::vector<OoxZipEntry>& out)
{
    out.clear();
    try {
        Zip* z = ZipForUi(path, read, ctx, size);
        if (!z) return false;
        out.reserve(z->idx.size());
        for (const auto& e : z->idx) {
            OoxZipEntry x{}; /* isDir must start false */
            if (e.utf8) Decode(x.name, e.name, e.nl);
            else for (u32 k = 0; k < e.nl; ++k) x.name += (wchar_t)(u8)e.name[k];
            while (!x.name.empty() && (x.name.back() == L'/' || x.name.back() == L'\\')) {
                x.isDir = true;
                x.name.pop_back();
            }
            x.size = e.usize;
            x.dosTime = e.dosTime;
            x.dosDate = e.dosDate;
            out.push_back(std::move(x));
        }
        return true;
    } catch (...) { return false; }
}

/* entries + one member's bytes in a single central-directory pass: the package
   thumbnail path used to build the whole directory twice per opened file.
   data stays empty when the member is absent, empty or oversized. */
bool OoxZipEntriesMember(OoxRead read, void* ctx, unsigned long long size,
                         std::vector<OoxZipEntry>& out,
                         const std::wstring& member, std::string& data)
{
    out.clear();
    data.clear();
    try {
        Zip z;
        z.read = read; z.ctx = ctx; z.size = size;
        if (!z.Open()) return false;
        out.reserve(z.idx.size());
        for (const auto& e : z.idx) {
            OoxZipEntry x{}; /* isDir must start false */
            if (e.utf8) Decode(x.name, e.name, e.nl);
            else for (u32 k = 0; k < e.nl; ++k) x.name += (wchar_t)(u8)e.name[k];
            while (!x.name.empty() && (x.name.back() == L'/' || x.name.back() == L'\\')) {
                x.isDir = true;
                x.name.pop_back();
            }
            x.size = e.usize;
            x.dosTime = e.dosTime;
            x.dosDate = e.dosDate;
            out.push_back(std::move(x));
        }
        const std::string utf = Utf8Of(member);
        const int ei = z.Find(utf.c_str(), utf.size());
        if (ei < 0) return true;
        const Zip::Ent& entry = z.idx[ei];
        if (entry.usize > (256ull << 20)) return true;
        if (entry.usize == 0) { data.clear(); return true; }
        data = z.PartAt(ei, (size_t)entry.usize);
        return true;
    } catch (...) { return false; }
}

bool OoxZipMember(OoxRead read, void* ctx, unsigned long long size,
                  const std::wstring& name, std::string& data)
{
    try {
        Zip z;
        z.read = read; z.ctx = ctx; z.size = size;
        if (!z.Open()) return false;
        const std::string utf = Utf8Of(name);
        const int ei = z.Find(utf.c_str(), utf.size());
        if (ei < 0) return false;
        const Zip::Ent& entry = z.idx[ei];
        /* Bound decompression and size_t conversion; callers use this for files. */
        if (entry.usize > (256ull << 20)) return false;
        /* Empty members need no inflate/read call (some ReadAt callbacks reject n=0). */
        if (entry.usize == 0) { data.clear(); return true; }
        data = z.PartAt(ei, (size_t)entry.usize); /* cap on uncompressed bytes */
        return data.size() == (size_t)entry.usize;
    } catch (...) { return false; }
}

/* member bytes through the shared UI-thread archive (see ZipForUi) */
bool OoxZipMemberPath(const WCHAR* path, OoxRead read, void* ctx, unsigned long long size,
                      const std::wstring& name, std::string& data)
{
    data.clear();
    try {
        Zip* z = ZipForUi(path, read, ctx, size);
        if (!z) return false;
        const std::string utf = Utf8Of(name);
        const int ei = z->Find(utf.c_str(), utf.size());
        if (ei < 0) return false;
        const Zip::Ent& entry = z->idx[ei];
        if (entry.usize > (256ull << 20)) return false;
        if (entry.usize == 0) { data.clear(); return true; }
        data = z->PartAt(ei, (size_t)entry.usize);
        return data.size() == (size_t)entry.usize;
    } catch (...) { return false; }
}

bool OoxSheetToGrid(OoxRead read, void* ctx, unsigned long long size,
                    OoxKind kind, OoxSheet& out)
{
    try {
        if (kind != OOX_SHEET && kind != OOX_ODF_SHEET) return false;
        Zip z;
        z.read = read; z.ctx = ctx; z.size = size;
        bool ok = false;
        if (kind == OOX_SHEET) {
            if (!z.Open()) return false;
            ok = XlsxGrid(z, out);
        } else {
            std::string doc;
            if (z.Open()) doc = z.Part("content.xml", 24u << 20);
            else if (!OdfContent(z, read, ctx, size, doc)) return false; /* flat ODF */
            if (doc.empty()) return false;
            ok = OdfSheet(doc, out);
        }
        return ok && !out.names.empty();
    } catch (...) { return false; }
}

bool OoxDbfToGrid(OoxRead read, void* ctx, unsigned long long size, OoxSheet& out)
{
    try {
        if (!read || size < 33 || size > (512ull << 20)) return false;
        u8 h[32];
        if (!read(ctx, 0, h, sizeof(h))) return false;
        const u32 recordCount = R32(h + 4);
        const u32 headerLen = R16(h + 8);
        const u32 recordLen = R16(h + 10);
        if (headerLen < 33 || headerLen > size || recordLen < 2 || recordLen > 65535) return false;
        const u32 maxRows = 2000, maxCols = (u32)MAX_COLS;
        std::vector<u8> header(headerLen);
        if (!read(ctx, 0, header.data(), header.size())) return false;
        struct Field { std::wstring name; char type; u16 len; u16 dec; u32 off; };
        std::vector<Field> fields;
        bool fieldsTruncated = false;
        u32 fieldOff = 1;
        size_t descriptorPos = 32;
        for (; descriptorPos + 32 <= header.size() && fields.size() < maxCols;) {
            size_t p = descriptorPos;
            if (header[p] == 0x0D) break;
            const u8* d = header.data() + p;
            size_t nn = 0; while (nn < 11 && d[nn]) ++nn;
            if (!nn) break;
            Field f{};
            for (size_t i = 0; i < nn; ++i) f.name += (wchar_t)d[i]; /* ASCII field names */
            f.type = (char)d[11];
            if (f.type >= 'a' && f.type <= 'z') f.type = (char)(f.type - 'a' + 'A');
            f.len = d[16]; f.dec = d[17]; f.off = fieldOff;
            if (!f.len || fieldOff + f.len > recordLen) return false;
            fieldOff += f.len;
            fields.push_back(std::move(f));
            descriptorPos += 32;
        }
        if (fields.size() == maxCols && descriptorPos + 32 <= header.size() && header[descriptorPos] != 0x0D)
            fieldsTruncated = true;
        if (fields.empty() || fieldOff > recordLen) return false;
        const u32 rows = std::min<u32>(recordCount, maxRows);
        const unsigned long long avail = size > headerLen ? size - headerLen : 0;
        const unsigned long long maxBytesRows = (32ull << 20) / recordLen;
        const u32 fitRows = (u32)std::min<unsigned long long>(rows, std::min<unsigned long long>(avail / recordLen, maxBytesRows));
        /* One bounded sequential read is faster than a seek/read per record. Empty tables still show their schema. */
        const size_t dataBytes = (size_t)fitRows * recordLen;
        std::vector<u8> records(dataBytes);
        if (dataBytes && !read(ctx, headerLen, records.data(), records.size())) return false;
        Grid grid;
        grid.reserve((size_t)fitRows + 1);
        Grid::value_type names;
        for (const Field& f : fields) names.push_back(f.name);
        grid.push_back(std::move(names));
        auto trim = [](const u8* p, size_t n) {
            while (n && (p[n - 1] == ' ' || p[n - 1] == 0)) --n;
            size_t a = 0; while (a < n && (p[a] == ' ' || p[a] == 0)) ++a;
            return std::string((const char*)p + a, n - a);
        };
        auto cp1252 = [](const std::string& v) {
            static const unsigned short hi[32] = { 0x20AC,0x0081,0x201A,0x0192,0x201E,0x2026,0x2020,0x2021,0x02C6,0x2030,0x0160,0x2039,0x0152,0x008D,0x017D,0x008F,0x0090,0x2018,0x2019,0x201C,0x201D,0x2022,0x2013,0x2014,0x02DC,0x2122,0x0161,0x203A,0x0153,0x009D,0x017E,0x0178 };
            std::wstring w; w.reserve(v.size());
            for (u8 c : v) w += c >= 0x80 && c < 0xA0 ? hi[c - 0x80] : c;
            return w;
        };
        for (u32 r = 0; r < fitRows; ++r) {
            const u8* rec = records.data() + (size_t)r * recordLen;
            if (rec[0] == '*') continue; /* deleted DBF record */
            Grid::value_type row; row.reserve(fields.size());
            for (const Field& f : fields) {
                const u8* v = rec + f.off;
                std::wstring cell;
                switch (f.type) {
                case 'D': {
                    const std::string x = trim(v, f.len);
                    if (x.size() == 8) { cell.assign(x.begin(), x.begin() + 4); cell += L"-"; cell.append(x.begin() + 4, x.begin() + 6); cell += L"-"; cell.append(x.begin() + 6, x.end()); }
                    else cell = cp1252(x);
                    break;
                }
                case 'L': {
                    const char c = (char)v[0];
                    cell = (c == 'T' || c == 't' || c == 'Y' || c == 'y') ? L"True" :
                           (c == 'F' || c == 'f' || c == 'N' || c == 'n') ? L"False" : L"";
                    break;
                }
                case 'I': case '+': {
                    if (f.len == 4) { const int x = (int)R32(v); wchar_t b[32]; swprintf(b, 32, L"%d", x); cell = b; }
                    else cell = cp1252(trim(v, f.len));
                    break;
                }
                case 'Y': {
                    if (f.len == 8) {
                        const long long x = (long long)((unsigned long long)R32(v) | (unsigned long long)R32(v + 4) << 32);
                        wchar_t b[48]; swprintf(b, 48, L"%.4f", (double)x / 10000.0); cell = b;
                    } else cell = cp1252(trim(v, f.len));
                    break;
                }
                case 'B': {
                    if (f.len == 8) { double x; memcpy(&x, v, 8); if (x == x) { wchar_t b[64]; swprintf(b, 64, L"%.15g", x); cell = b; } }
                    else cell = cp1252(trim(v, f.len));
                    break;
                }
                case 'T': case '@': { /* FoxPro datetime: Julian day + milliseconds */
                    if (f.len == 8) {
                        const u32 jd = R32(v), ms = R32(v + 4);
                        if (jd && ms < 86400000u) {
                            long long l = (long long)jd + 68569;
                            const long long n = 4 * l / 146097;
                            l -= (146097 * n + 3) / 4;
                            const long long i = 4000 * (l + 1) / 1461001;
                            l = l - 1461 * i / 4 + 31;
                            const long long j = 80 * l / 2447;
                            const unsigned day = (unsigned)(l - 2447 * j / 80);
                            l = j / 11;
                            const unsigned month = (unsigned)(j + 2 - 12 * l);
                            const unsigned year = (unsigned)(100 * (n - 49) + i + l);
                            const unsigned hour = ms / 3600000u;
                            const unsigned minute = (ms / 60000u) % 60u;
                            const unsigned second = (ms / 1000u) % 60u;
                            const unsigned milli = ms % 1000u;
                            wchar_t b[64];
                            swprintf(b, 64, L"%04u-%02u-%02u %02u:%02u:%02u.%03u",
                                     year, month, day, hour, minute, second, milli);
                            cell = b;
                        }
                    } else cell = L"(datetime)";
                    break;
                }
                case 'V': case 'Q': cell = L"(variable-length field)"; break;
                case '0': cell = L"(null flags)"; break;
                case 'M': case 'G': case 'P': case 'W':
                    cell = trim(v, f.len).empty() ? L"" : L"(memo / binary)";
                    break;
                default:
                    cell = cp1252(trim(v, f.len));
                    break;
                }
                if (cell.size() > 1024) cell.resize(1024);
                row.push_back(std::move(cell));
            }
            grid.push_back(std::move(row));
        }
        if (grid.empty()) return false; /* an empty DBF still has a useful field header */
        out.firstRowNames = true;
        AddSheet(out, L"DBF", grid, recordCount > fitRows || fieldsTruncated);
        return true;
    } catch (...) { return false; }
}

bool OoxCsvToGrid(const WCHAR* text, size_t chars, OoxSheet& out)
{
    try { return CsvToGrid(text, chars, out); } catch (...) { return false; }
}

bool OoxNdjsonToGrid(const WCHAR* text, size_t chars, OoxSheet& out)
{
    try { return NdjsonToGrid(text, chars, out); } catch (...) { return false; }
}

/* A .json file can in practice contain JSON Lines despite its extension.
   Require multiple non-empty physical lines and either a valid first record
   or at least two valid records. Invalid lines are deliberately allowed after
   detection: NdjsonToGrid preserves them in $raw instead of discarding rows.
   Pretty-printed JSON normally starts with an incomplete "{" / "[" line and
   therefore remains in the source-text viewer. */
bool OoxJsonLinesToGrid(const WCHAR* text, size_t chars, OoxSheet& out)
{
    try {
        if (!text || !chars) return false;
        size_t pos = 0, records = 0, valid = 0;
        bool firstValid = false;
        while (pos < chars) {
            size_t end = pos;
            while (end < chars && text[end] != L'\n' && text[end] != L'\r') ++end;
            size_t a = pos, b = end;
            while (a < b && (text[a] == L' ' || text[a] == L'\t')) ++a;
            while (b > a && (text[b - 1] == L' ' || text[b - 1] == L'\t')) --b;
            if (a < b) {
                ++records;
                JsonLineParser parser(text + a, b - a);
                std::vector<std::pair<std::wstring, std::wstring>> fields;
                bool clipped = false;
                const bool lineValid = parser.Parse(fields, clipped);
                if (records == 1) firstValid = lineValid;
                if (lineValid) ++valid;
                if (records >= 2 && valid >= 2) break;
            }
            pos = end < chars ? end + ((text[end] == L'\r' && end + 1 < chars && text[end + 1] == L'\n') ? 2u : 1u) : end;
        }
        if (records < 2 || (!firstValid && valid < 2)) return false;
        return NdjsonToGrid(text, chars, out);
    } catch (...) { return false; }
}

bool OoxGzipDbfToGrid(OoxRead read, void* ctx, unsigned long long size, OoxSheet& out)
{
    try {
        /* The GZIP decoder accepts at most 64 MiB compressed; cap expansion at
           128 MiB so a small .gz cannot allocate unbounded memory. */
        std::string expanded;
        bool truncated = false;
        if (!GzipInflate(read, ctx, size, 128u << 20, expanded, &truncated) || truncated) return false;
        /* DBF versions vary; let the DBF header parser validate the payload. */
        if (expanded.size() < 33) return false;
        MemBytes mem{ expanded.data(), expanded.size() };
        return OoxDbfToGrid(MemRead, &mem, (unsigned long long)mem.n, out);
    } catch (...) { return false; }
}
