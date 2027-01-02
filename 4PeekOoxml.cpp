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
#include "4PeekLimits.h"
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

/* cell is a plain number (optional sign, digits, one dot, thin separators):
   Excel paints those right-aligned. Same logic the painter used to rescan
   per visible cell per repaint. */
static wchar_t wLo(wchar_t c) { return c >= L'A' && c <= L'Z' ? (wchar_t)(c + 32) : c; }
static int wnicmp(const wchar_t* a, const wchar_t* b, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        const wchar_t ca = wLo(a[i]), cb = wLo(b[i]);
        if (ca != cb) return ca < cb ? -1 : 1;
        if (!ca) return 0;
    }
    return 0;
}

bool OoxCellIsNumber(const wchar_t* s)
{
    if (!s || !*s) return false;
    if (*s == L'-' || *s == L'+') ++s;
    bool dig = false;
    int dots = 0;
    for (; *s; ++s) {
        if (*s >= L'0' && *s <= L'9') { dig = true; continue; }
        if (*s == L'.' && !dots) { dots = 1; continue; }
        if (*s == L',' || *s == L' ') continue;
        if (*s == L'%' && !s[1]) continue;
        return false;
    }
    return dig;
}

/* cell is a bare URL / www-dot / mail address: the painter underlines those.
   Returns the prefix to prepend ("" = as-is, "https://", "mailto:") or
   nullptr when the text is not a link. */
const wchar_t* OoxCellLink(const wchar_t* s, int len)
{
    if (len < 5 || len > 2000) return nullptr;
    int at = -1, dot = -1, colon = -1;
    for (int i = 0; i < len; ++i) {
        const wchar_t c = s[i];
        if (c <= L' ' || c == L'"' || c == L'<' || c == L'>') return nullptr;
        if (c == L'@') { if (at >= 0) at = len; else at = i; }
        else if (c == L'.') dot = i;
        else if (c == L':' && colon < 0) colon = i;
    }
    if (colon > 0) {
        if ((len > 8 && !wnicmp(s, L"https://", 8)) || (len > 7 && !wnicmp(s, L"http://", 7)) ||
            (len > 6 && !wnicmp(s, L"ftp://", 6))) return L"";
        return len > 7 && at > 7 && at < len && dot > at + 1 && dot < len - 1 &&
               !wnicmp(s, L"mailto:", 7) ? L"" : nullptr;
    }
    if (len > 6 && !wnicmp(s, L"www.", 4) && dot > 4 && dot < len - 1) return L"https://";
    return at > 0 && at < len && dot > at + 1 && dot < len - 1 ? L"mailto:" : nullptr;
}

namespace {

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int  u32;
typedef unsigned long long u64;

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
    /* Refill from the source. Fill() runs for every Huffman symbol, so the
       little-endian targets take one wide load instead of a byte loop; the
       final accumulator state is bit-identical (same bytes, same shifts). */
    void Fill()
    {
#if defined(_M_X64) || defined(_M_IX86) || defined(_M_ARM64) || defined(_M_ARM64EC) || \
    defined(__x86_64__) || defined(__i386__) || defined(__aarch64__)
        if (e - p >= 8 && n <= 56) {
            const int k = (64 - n) >> 3;          /* whole bytes of room (1..8) */
            unsigned long long chunk = 0;
            memcpy(&chunk, p, (size_t)k);
            b |= chunk << n;
            p += k;
            n += k * 8;
            return;                                /* n is now in (56, 64] */
        }
#endif
        while (n <= 56 && p < e) { b |= (unsigned long long)*p++ << n; n += 8; }
    }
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
            /* bulk copy: whole bytes already in the accumulator go out in one
               pass (n stays a multiple of 8 here), then a direct append from
               the source — stored blocks can be megabytes */
            const size_t buffered = (size_t)(in.n / 8);
            size_t take = std::min<size_t>({ (size_t)len, buffered, cap - out.size() });
            for (size_t k = 0; k < take; ++k)
                out.push_back((char)((in.b >> (8 * k)) & 0xFF));
            /* take caps at 8 whole bytes (Fill stops at 64 bits): a plain
               >>= 8*take would be a 64-bit shift for take==8 — undefined */
            in.b = take < 8 ? in.b >> (8 * take) : 0;
            in.n -= (int)(8 * take);
            len -= (u32)take;
            const size_t direct = std::min<size_t>({ (size_t)len,
                                                     (size_t)(in.e - in.p), cap - out.size() });
            if (direct) {
                out.append((const char*)in.p, direct);
                in.p += direct;
                len -= (u32)direct;
            }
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
        /* input needed for cap bytes of output: deflate's worst legal case is
           5 input bytes per output byte (1-byte stored blocks), so cap/8 was
           not enough and valid members decoded to an empty string */
        const size_t want = std::min<size_t>((size_t)e.csize, cap + cap / 2 + 65536);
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
    /* the styled painters read \x01..\x10 as style markers: untrusted text
       must not inject bold/italic/strike (bounded to a line, but it lies) */
    if (c < 0x20) c = ' ';
    if (c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) c = 0xFFFD; /* char refs */
    if (sizeof(wchar_t) == 2 && c > 0xFFFF) {
        c -= 0x10000;
        o += (wchar_t)(0xD800 + (c >> 10)); o += (wchar_t)(0xDC00 + (c & 0x3FF));
    } else o += (wchar_t)c;
}

/* UTF-8 + XML entities */
static void Decode(std::wstring& o, const char* s, size_t n)
{
    for (size_t i = 0; i < n;) {
        size_t j = i; /* most text is printable ASCII: append it in one block */
        while (j < n && (u8)s[j] >= 0x20 && (u8)s[j] < 0x80 && s[j] != '&') ++j;
        if (j > i) {
            o.append(s + i, s + j);
            if ((i = j) >= n) break;
        }
        u32 c = (u8)s[i++];
        if (c == '&') {
            const char* z = (const char*)memchr(s + i, ';', std::min<size_t>(n - i, 10));
            if (z) {
                const std::string e(s + i, z);
                c = e == "amp" ? '&' : e == "lt" ? '<' : e == "gt" ? '>' : e == "quot" ? '"' : e == "apos" ? '\'' :
                /* prose entities HTML/EPUB texts are full of (plain-text view too) */
                /* Latin-1 letters: Western prose in EPUB/EML/HTML */
                e == "aacute" ? 0xE1u : e == "eacute" ? 0xE9u : e == "iacute" ? 0xEDu :
                e == "oacute" ? 0xF3u : e == "uacute" ? 0xFAu : e == "ntilde" ? 0xF1u :
                e == "Ntilde" ? 0xD1u : e == "agrave" ? 0xE0u : e == "egrave" ? 0xE8u :
                e == "ecirc" ? 0xEAu : e == "euml" ? 0xEBu : e == "iuml" ? 0xEFu :
                e == "ocirc" ? 0xF4u : e == "ugrave" ? 0xF9u : e == "uuml" ? 0xFCu :
                e == "ouml" ? 0xF6u : e == "auml" ? 0xE4u : e == "szlig" ? 0xDFu :
                e == "ccedil" ? 0xE7u : e == "Aacute" ? 0xC1u : e == "Eacute" ? 0xC9u :
                e == "Iacute" ? 0xCDu : e == "Oacute" ? 0xD3u : e == "Uacute" ? 0xDAu :
                e == "nbsp" ? 0xA0u : e == "mdash" ? 0x2014u : e == "ndash" ? 0x2013u :
                e == "lsquo" ? 0x2018u : e == "rsquo" ? 0x2019u : e == "ldquo" ? 0x201Cu :
                e == "rdquo" ? 0x201Du : e == "hellip" ? 0x2026u : e == "bull" ? 0x2022u :
                e == "copy" ? 0xA9u : e == "reg" ? 0xAEu : e == "trade" ? 0x2122u :
                e == "euro" ? 0x20ACu : e == "pound" ? 0xA3u : e == "yen" ? 0xA5u :
                e == "middot" ? 0xB7u : e == "laquo" ? 0xABu : e == "raquo" ? 0xBBu :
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
    bool packed = true;
    for (auto& r : g) {
        rs.push_back(n);
        cols = std::max(cols, (int)r.size());
        for (auto& c : r) {
            /* cell offsets are int: the caps multiply out just under 2^31 —
               stop packing before any future cap change could wrap them */
            if (s.text.size() > (size_t)0x7FFFFFF0 - (c.size() + 2)) {
                packed = false;
                break;
            }
            s.cellOff.push_back((int)s.text.size());
            s.text.append(c.c_str()); /* up to the first NUL, as it is painted */
            s.text += L'\0';
            /* classify once at parse time: the painter reads one byte instead
               of rescanning the cell text on every repaint */
            const unsigned char num = OoxCellIsNumber(c.c_str()) ? 1 : 0;
            const unsigned char lnk = OoxCellLink(c.c_str(), (int)c.size()) ? 2 : 0;
            s.flags.push_back((unsigned char)(num | lnk));
            ++n;
        }
        if (!packed) break;
        std::vector<std::wstring>().swap(r);
    }
    rs.push_back(n);
    s.cellOff.push_back((int)s.text.size());
    s.rowStart.push_back(std::move(rs));
    s.sheetCols.push_back(cols);
    s.names.push_back(name);
    s.trunc.push_back(more || !packed ? 1 : 0);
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
        else if (n == "tr") { if (grid.size() < PEEK_SHEET_MAX_ROWS) grid.push_back(row); row.clear(); }
        else if (n == "tbl" && tables && !--tables) {
            EmitGrid(out, grid, maxChars, false, false);
            out += L'\n';
            grid.clear();
        }
    }
    return true;
}

/* ---------- Excel ---------- */

static const size_t MAX_ROWS = PEEK_SHEET_MAX_ROWS, MAX_COLS = PEEK_SHEET_MAX_COLS;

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
    std::vector<signed char> pct; /* per xf: decimals of a % format, -1 = none */
    {
        const std::string s2 = z.Part("xl/styles.xml", 4u << 20);
        Xml x(s2); std::vector<int> own; bool xfs = false;
        std::unordered_map<int, int> ownPct;
        while (x.Next(t)) {
            if (!t.tag) continue;
            if (t.name == "cellXfs") xfs = !t.close;
            else if (t.name == "numFmt" && !t.close) {
                const std::string code = Attr(t, "formatCode");
                if (IsDateFormat(code)) own.push_back(atoi(Attr(t, "numFmtId").c_str()));
                else if (code.find('%') != std::string::npos) {
                    int dec = 0;
                    size_t at = code.find('.');
                    if (at != std::string::npos)
                        while (++at < code.size() && (code[at] == '0' || code[at] == '#') && dec < 9) ++dec;
                    ownPct[atoi(Attr(t, "numFmtId").c_str())] = dec;
                }
            } else if (xfs && t.name == "xf" && !t.close) {
                const int id = atoi(Attr(t, "numFmtId").c_str());
                dates.push_back((id >= 14 && id <= 22) || (id >= 45 && id <= 47) ||
                                std::find(own.begin(), own.end(), id) != own.end());
                const auto p = ownPct.find(id);
                pct.push_back((signed char)(id == 9 ? 0 : id == 10 ? 2 : p != ownPct.end() ? p->second : -1));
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
                    else if (style < pct.size() && pct[style] >= 0 && std::isfinite(d) && std::fabs(d) < 1e12) {
                        wchar_t b[48]; swprintf(b, 48, L"%.*f%%", (int)pct[style], d * 100.0); cellv = b;
                    } else if (val.find(L'.') != std::wstring::npos) {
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
        /* notes nest paragraphs inside a paragraph; binary-data is the
           base64 of flat-ODF pictures */
        if (n == "annotation" || n == "tracked-changes" || n == "note-body" || n == "binary-data") {
            if (!t.empty) skip += t.close ? -1 : 1;
            continue;
        }
        if (skip) continue;
        if (!t.close) {
            if (text && n == "s") para.append(std::max(1, std::min(200, atoi(Attr(t, "text:c").c_str()))), L' ');
            else if (text && n == "tab") para += L"    ";
            else if (text && n == "line-break") para += L' ';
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
                if (t.empty && tables) row.push_back(cell); /* <table:table-cell/> */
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
        else if (n == "table-cell" || n == "covered-table-cell") {
            if (tables) row.push_back(cell); /* covered cells push an empty slot */
            cell.clear();
            cellv = false;
        }
        else if (n == "table-row") {
            if (tables && !row.empty() && grid.size() < MAX_ROWS) grid.push_back(row);
            row.clear();
        }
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
    int repCell = 0, repRow = 0; /* repeat attrs live on the OPEN tag only */
    bool cellv = false, inTable = false;
    int sheets = 0, skip = 0;
    while (x.Next(t)) {
        const std::string& n = t.name;
        if (!t.tag) {
            if (cellv && !skip) Decode(cell, t.s, t.n);
            continue;
        }
        /* cell comments (author, date, text) are not cell content */
        if (n == "annotation" || n == "binary-data") {
            if (!t.empty) skip += t.close ? -1 : 1;
            continue;
        }
        if (skip) continue;
        if (!t.close) {
            if (cellv && (n == "s" || n == "tab" || n == "line-break"))
                cell.append(n == "s" ? std::max(1, std::min(200, atoi(Attr(t, "text:c").c_str()))) : 1, L' ');
            else if (cellv && n == "p" && !cell.empty()) cell += L' '; /* multi-line cell */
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
            else if (inTable && n == "table-row") {
                /* self-closing rows reach only this branch: clear and reset
                   here too, or a previous repRow over-repeats the next push */
                row.clear();
                repRow = t.empty ? 0 : std::min(8, atoi(Attr(t, "table:number-rows-repeated").c_str()));
            }
            else if (inTable && (n == "table-cell" || n == "covered-table-cell")) {
                cell.clear();
                cellv = n == "table-cell";
                vtype = Attr(t, "office:value-type");
                vnum = Attr(t, "office:value");
                vdate = Attr(t, "office:date-value");
                vbool = Attr(t, "office:boolean-value");
                repCell = atoi(Attr(t, "table:number-columns-repeated").c_str());
                if (t.empty) { /* <table:table-cell/> has no end tag: keep the column */
                    const int rep = std::max(1, std::min(64, repCell));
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
            else if (cellv && vtype == "percentage" && cell.empty() && !vnum.empty()) {
                /* the stored value is a fraction (0.25); prefer the shown text */
                wchar_t b[40];
                swprintf(b, 40, L"%.10g%%", strtod(vnum.c_str(), nullptr) * 100.0);
                v = b;
            }
            else { v = cell; if (v.size() > 1024) v.resize(1024); }
            int rep = repCell; /* the close tag carries no attributes */
            if (v.empty()) rep = std::min(rep, 1);
            if (rep > 64) rep = 64;
            for (int r = 0; r < std::max(rep, 1) && (int)row.size() < (int)MAX_COLS; ++r) row.push_back(v);
            repCell = 0;
            cellv = false;
        }
        else if (n == "table-row") {
            const int rep = repRow;
            if (grid.size() < MAX_ROWS)
                for (int r = 0; r < std::max(std::min(rep, 8), 1) && grid.size() < MAX_ROWS; ++r) grid.push_back(row);
            repRow = 0;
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
    o += c >= 0x80 && c < 0xA0 ? hi[c - 0x80]
       : c < 0x20 ? L' '                    /* the styled painters read \x01..\x10 */
       : (wchar_t)c;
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
            if (c >= 0x20 && c < 0x80) { /* plain ASCII run: one append */
                size_t e = i + 1;
                const size_t stop = i + std::min<size_t>((size_t)cap - i, maxChars - out.size());
                while (e < stop && p[e] >= 0x20 && p[e] < 0x80 &&
                       p[e] != '\\' && p[e] != '{' && p[e] != '}') ++e;
                out.append(p + i, p + e);
                i = e;
                continue;
            }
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
            /* RTF parameters are 16-bit signed: stop the arithmetic at 9 digits
               and just consume any further ones (no signed-overflow UB) */
            while (i < cap && p[i] >= '0' && p[i] <= '9') {
                if (v < 100000000L) v = v * 10 + (p[i] - '0');
                ++i;
            }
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

/* byte -> sextet, -1 = not base64 (skipped) */
struct B64Table {
    signed char v[256];
    constexpr B64Table() : v()
    {
        for (int c = 0; c < 256; ++c) v[c] = -1;
        for (int c = 0; c < 26; ++c) { v['A' + c] = (signed char)c; v['a' + c] = (signed char)(26 + c); }
        for (int c = 0; c < 10; ++c) v['0' + c] = (signed char)(52 + c);
        v['+'] = 62; v['/'] = 63;
    }
};
static constexpr B64Table kB64;

static std::string B64(const u8* s, size_t n)
{
    std::string o;
    o.reserve(n / 4 * 3 + 3);
    u32 val = 0;
    int bits = 0;
    for (size_t i = 0; i < n; ++i) {
        const int d = kB64.v[s[i]];
        if (d < 0) {
            if (s[i] == '=') break;
            continue;
        }
        val = val << 6 | (u32)d;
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
                /* prose entities HTML/EPUB texts are full of (plain-text view too) */
                e == "nbsp" ? 0xA0u : e == "mdash" ? 0x2014u : e == "ndash" ? 0x2013u :
                e == "lsquo" ? 0x2018u : e == "rsquo" ? 0x2019u : e == "ldquo" ? 0x201Cu :
                e == "rdquo" ? 0x201Du : e == "hellip" ? 0x2026u : e == "bull" ? 0x2022u :
                e == "copy" ? 0xA9u : e == "reg" ? 0xAEu : e == "trade" ? 0x2122u :
                e == "middot" ? 0xB7u : e == "laquo" ? 0xABu : e == "raquo" ? 0xBBu :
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
        if (c < 0x20) c = ' ';                    /* no style-marker injection */
        if (c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) c = 0xFFFD;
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
        if (c1 == std::string::npos) { Decode(o, v.data() + a, v.size() - a); break; }
        const size_t c2 = v.find('?', c1 + 1);
        if (c2 == std::string::npos) { Decode(o, v.data() + a, v.size() - a); break; }
        const size_t e = v.find("?=", c2 + 1);
        if (e == std::string::npos) { Decode(o, v.data() + a, v.size() - a); break; }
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

/* multipart walker shared by the text and document views of EML/MHT:
   recurses into nested multiparts and hands every LEAF part to
   cb(partHeaders, body, bodyLen, disposition). */
template <class Cb>
static void MimeWalk(const std::string& hdrs, const u8* body, size_t bn, int depth, Cb&& cb)
{
    if (depth > 4) return;
    const std::string ctype = MimeHdr(hdrs, "Content-Type");
    /* the disposition check is left to the consumer: the text view skips
       attachments, the document view lists them */
    if (_strnicmp(ctype.c_str(), "multipart/", 10) != 0) {
        cb(hdrs, body, bn, MimeHdr(hdrs, "Content-Disposition"));
        return;
    }
    const std::string bnd = MimeParam(ctype, "boundary");
    if (bnd.empty()) return;
    const std::string dash = "--" + bnd;
    const size_t dl = dash.size();
    size_t pos = 0;
    std::string subH;
    size_t subB = 0;
    bool open = false;
    while (pos < bn) {
        const u8* nl = (const u8*)memchr(body + pos, '\n', bn - pos);
        const size_t e = nl ? (size_t)(nl - body) + 1 : bn;
        if (bn - pos >= dl && !memcmp(body + pos, dash.data(), dl)) {
            /* subB can sit behind pos when the header scan swallowed the next
               boundary line (adjacent boundaries, no blank line between):
               pos - subB would wrap size_t and hand the leaf a huge length */
            const size_t partLen = pos > subB ? pos - subB : 0;
            if (open) MimeWalk(subH, body + subB, partLen, depth + 1, cb);
            if (bn - pos >= dl + 2 && body[pos + dl] == '-' && body[pos + dl + 1] == '-') {
                open = false; /* the last part was just emitted: the trailing
                                 pass below must not repeat it */
                break;        /* closing boundary */
            }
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
    if (open) MimeWalk(subH, body + subB, bn > subB ? bn - subB : 0, depth + 1, cb);
}

/* the plain-text view: same walker, one leaf renderer */
static void MimePart(const std::string& hdrs, const u8* body, size_t bn,
                     int depth, size_t maxChars, std::wstring& out, bool* got)
{
    MimeWalk(hdrs, body, bn, 0, [&](const std::string& h, const u8* b, size_t n,
                                    const std::string& dispo) {
        if (out.size() >= maxChars) return;
        if (dispo.find("attachment") != std::string::npos) return;
        MimeLeaf(h, b, n, maxChars, out, got);
    });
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
        if (h[124] & 0x80) {            /* GNU base-256 (large files): high bit
                                          set, remaining 11 bytes big-endian */
            if (h[125] & 0x80) return false; /* ≥ 2^63: nothing real is this big */
            for (int k = 1; k < 12; ++k) sz = sz << 8 | (unsigned char)h[124 + k];
        } else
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
    /* one exact reservation: a 10:1 gzip of 64 MiB input otherwise grows
       std::string through ~28 reallocation copies (up to 128 MB churn) */
    out.reserve(std::min<size_t>(cap + 1, deflateBytes * 10));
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

/* ---------- SQLite (own reader: no library, header + b-tree walk) ---------- */

/* One sheet per table: row 1 carries the column names from CREATE TABLE,
   then the first rows. The file format is stable and documented (header,
   serial types, table/index b-trees, overflow pages), so a bounded walk
   replaces the ~1 MiB library: random reads go through the shared cache and
   every offset is checked, so a damaged file cannot walk off the buffer. */

struct SqDb {
    OoxRead read; void* ctx; unsigned long long size;
    u32 page = 0;          /* page size in bytes */
    u32 usable = 0;        /* page - reserved */
    u8 enc = 1;            /* 1 UTF-8, 2 UTF-16le, 3 UTF-16be */
    std::vector<std::vector<u8>> lvl; /* one page buffer per walk depth: a
        parent keeps iterating its page while children read theirs */
    std::vector<u8> ovf;   /* overflow hops (sequential, one payload at a time) */

    bool Open()
    {
        u8 h[100];
        if (size < 512 || !read(ctx, 0, h, 100)) return false;
        if (memcmp(h, "SQLite format 3\0", 16)) return false;
        u32 ps = (u32)h[16] << 8 | h[17];
        if (ps == 1) ps = 65536;
        if (ps < 512 || ps > 65536 || (ps & (ps - 1)) != 0) return false;
        page = ps;
        const u32 res = h[20];
        usable = ps - (res <= 255 && ps - res >= 480 ? res : 0);
        const u32 e = (u32)h[56] << 24 | h[57] << 16 | h[58] << 8 | h[59];
        enc = e == 2 ? 2 : e == 3 ? 3 : 1;
        return true;
    }
    const u8* Page(u32 no, size_t level) /* 1-based; nullptr when out of range */
    {
        if (!no) return nullptr;
        const unsigned long long off = (unsigned long long)(no - 1) * page;
        if (off + page > size) return nullptr;
        if (lvl.size() < level + 1) lvl.resize(level + 1);
        std::vector<u8>& b = lvl[level];
        if (b.size() != page) b.resize(page);
        if (!read(ctx, off, b.data(), page)) return nullptr;
        return b.data();
    }
    const u8* OvfPage(u32 no)
    {
        if (!no) return nullptr;
        const unsigned long long off = (unsigned long long)(no - 1) * page;
        if (off + page > size) return nullptr;
        if (ovf.size() != page) ovf.resize(page);
        if (!read(ctx, off, ovf.data(), page)) return nullptr;
        return ovf.data();
    }
};

/* SQLite varint: 1-9 bytes, high bit continues, the 9th byte contributes 8 */
static wchar_t SqLow(wchar_t c) { return c >= L'A' && c <= L'Z' ? (wchar_t)(c + 32) : c; }

static bool SqVarint(const u8* p, size_t left, size_t& used, unsigned long long& v)
{
    /* the byte counter must advance INSIDE the loop: a return from the body
       skips the for-increment, which left "used" short by one and desynced
       every parse built on it */
    v = 0; used = 0;
    for (int i = 0; i < 8 && left; ++i) {
        v = v << 7 | (p[i] & 0x7F);
        ++used;
        --left;
        if (!(p[i] & 0x80)) return true;
    }
    if (!left) return false;
    v = v << 8 | p[8];
    ++used;
    return true;
}

static void SqText(std::wstring& o, const u8* p, size_t n, u8 enc)
{
    if (enc == 1) { Decode(o, (const char*)p, n); return; }
    for (size_t i = 0; i + 1 < n; i += 2) {
        const unsigned c = enc == 2 ? (unsigned)p[i] | (unsigned)p[i + 1] << 8
                                    : (unsigned)p[i] << 8 | p[i + 1];
        if (sizeof(wchar_t) == 2 || c <= 0xFFFF) o += (wchar_t)c;
        else { /* UTF-16 base plane on a 4-byte wchar build */
            const unsigned v = c - 0x10000;
            o += (wchar_t)(0xD800 + (v >> 10));
            o += (wchar_t)(0xDC00 + (v & 0x3FF));
        }
    }
}

/* one record -> cells (serial types; NULL empty, blobs labelled) */
static bool SqRowCells(SqDb& db, const u8* rec, size_t rn,
                       std::vector<std::wstring>& row, size_t maxCols)
{
    size_t used = 0; unsigned long long hdr = 0;
    if (!SqVarint(rec, rn, used, hdr) || hdr < used || hdr > rn) {
        return false;
    }
    const size_t body = (size_t)hdr;
    std::vector<unsigned long long> st;
    for (size_t h = used; h < body; ) {
        unsigned long long s = 0; size_t u2 = 0;
        if (!SqVarint(rec + h, body - h, u2, s) || s == 10 || s == 11) {
            return false;
        }
        h += u2;
        st.push_back(s);
        if (st.size() > maxCols) {
            return false;
        }
    }
    size_t at = body;
    for (unsigned long long s : st) {
        std::wstring cell;
        bool okc = true;
        if (s >= 1 && s <= 6) {
            static const int bw[7] = { 0, 1, 2, 3, 4, 6, 8 };
            const int nb = bw[s];
            if (at + (size_t)nb > rn) {
                okc = false;
            }
            else {
                long long v = (signed char)rec[at];
                for (int k = 1; k < nb; ++k) v = v << 8 | rec[at + k];
                wchar_t b[32];
                swprintf(b, 32, L"%lld", v);
                cell = b;
                at += (size_t)nb;
            }
        } else if (s == 7) {
            if (at + 8 > rn) okc = false;
            else {
                unsigned long long bits = 0;
                for (int k = 0; k < 8; ++k) bits = bits << 8 | rec[at + k];
                double d; memcpy(&d, &bits, 8);
                wchar_t b[48];
                swprintf(b, 48, L"%g", d);
                cell = b;
                at += 8;
            }
        } else if (s == 8) { cell = L"0"; }
        else if (s == 9) { cell = L"1"; }
        else if (s >= 12) {
            const size_t nb = (size_t)((s - (s & 1 ? 13 : 12)) / 2);
            if (at + nb > rn) {
                okc = false;
            }
            else if (s & 1) SqText(cell, rec + at, nb, db.enc);
            else {
                wchar_t b[40];
                swprintf(b, 40, L"[blob %llu B]", (unsigned long long)nb);
                cell = b;
            }
            at += nb;
        }
        if (!okc) return false;
        row.push_back(std::move(cell));
    }
    return true;
}

/* full cell payload, overflow pages followed (isIndex: index-page formula) */
static bool SqPayload(SqDb& db, const u8* pg, size_t at, unsigned long long plen,
                      bool isIndex, std::string& out)
{
    const unsigned long long X = isIndex ? ((unsigned long long)(db.usable - 12) * 64 / 255) - 23
                                         : db.usable - 35;
    const unsigned long long M = ((unsigned long long)(db.usable - 12) * 32 / 255) - 23;
    size_t local;
    if (plen <= X) local = (size_t)plen;
    else {
        const unsigned long long K = M + ((plen - M) % (db.usable - 4));
        local = (size_t)(K <= X ? K : M);
    }
    if (at + local > db.page) return false;
    out.assign((const char*)pg + at, local);
    unsigned long long got = local;
    u32 next = at + local + 4 <= db.page
        ? (u32)pg[at + local] << 24 | (u32)pg[at + local + 1] << 16 |
          (u32)pg[at + local + 2] << 8 | pg[at + local + 3]
        : 0;
    for (int hops = 0; got < plen && next; ++hops) {
        if (hops > 200000) return false;
        const u8* op = db.OvfPage(next);
        if (!op) return false;
        next = (u32)op[0] << 24 | (u32)op[1] << 16 | (u32)op[2] << 8 | op[3];
        const size_t chunk = (size_t)std::min<unsigned long long>(db.usable - 4, plen - got);
        if (4 + chunk > db.page) return false;
        out.append((const char*)op + 4, chunk);
        got += chunk;
    }
    return got == plen;
}

/* in-order walk of a b-tree; emit(row, rowid) returns false to stop early */
template <class F> static bool SqWalk(SqDb& db, u32 page, bool isIndex, F& emit,
                                      int depth, unsigned long long& visits)
{
    if (depth > 30 || ++visits > 250000) return false;
    const u8* pg = db.Page(page, (size_t)depth);
    if (!pg) return false;
    const size_t ho = page == 1 ? 100 : 0;
    const u8* hdr = pg + ho;
    const u8 type = hdr[0];
    if (isIndex ? (type != 0x0A && type != 0x02) : (type != 0x0D && type != 0x05)) return false;
    const bool leaf = type == 0x0D || type == 0x0A;
    const u32 nCell = (u32)hdr[3] << 8 | hdr[4];
    const size_t ptrAt = ho + (leaf ? 8u : 12u);
    if ((size_t)ptrAt + 2u * nCell > db.page) return false;
    if (!leaf) {
        for (u32 i = 0; i < nCell; ++i) {
            const u32 off = (u32)hdr[12 + 2 * i] << 8 | hdr[12 + 2 * i + 1];
            if (off + 4 > db.page) return false;
            const u32 child = (u32)pg[off] << 24 | (u32)pg[off + 1] << 16 |
                              (u32)pg[off + 2] << 8 | pg[off + 3];
            if (!SqWalk(db, child, isIndex, emit, depth + 1, visits)) return false;
        }
        const u32 right = (u32)hdr[8] << 24 | (u32)hdr[9] << 16 |
                          (u32)hdr[10] << 8 | hdr[11];
        return SqWalk(db, right, isIndex, emit, depth + 1, visits);
    }
    for (u32 i = 0; i < nCell; ++i) {
        const u32 off = (u32)hdr[8 + 2 * i] << 8 | hdr[8 + 2 * i + 1];
        if (off >= db.page) return false;
        size_t at = off, u1 = 0, u2 = 0;
        unsigned long long plen = 0, rowid = 0;
        if (!SqVarint(pg + at, db.page - at, u1, plen)) return false;
        at += u1;
        if (isIndex) rowid = 0;
        else {
            if (!SqVarint(pg + at, db.page - at, u2, rowid)) return false;
            at += u2;
        }
        if (plen > (64u << 20)) return false;
        std::string rec;
        if (!SqPayload(db, pg, at, plen, isIndex, rec)) return false;
        if (!emit((const u8*)rec.data(), rec.size(), (long long)rowid)) return true;
    }
    return true;
}

/* columns from CREATE TABLE: top-level defs, quoted ids, IPK column index */
static void SqColumnsFromSql(const std::wstring& sql,
                             std::vector<std::wstring>& cols, int& ipk)
{
    ipk = -1;
    const size_t open = sql.find(L'(');
    if (open == std::wstring::npos) return;
    size_t j = open + 1;
    wchar_t q = 0;
    int depth = 1;
    for (; j < sql.size(); ++j) {
        const wchar_t c = sql[j];
        if (q) { if (c == q) q = 0; continue; }
        if (c == L'\'' || c == L'"' || c == L'`') { q = c; continue; }
        if (c == L'[') { q = L']'; continue; }
        if (c == L'(') ++depth;
        else if (c == L')' && !--depth) break;
    }
    /* split the body on top-level commas */
    std::vector<std::wstring> defs;
    {
        std::wstring cur;
        q = 0; depth = 0;
        for (size_t i = open + 1; i < j; ++i) {
            const wchar_t c = sql[i];
            if (q) { cur += c; if (c == q) q = 0; continue; }
            if (c == L'\'' || c == L'"' || c == L'`') { q = c; cur += c; continue; }
            if (c == L'[') { q = L']'; cur += c; continue; }
            if (c == L'(') ++depth;
            else if (c == L')') --depth;
            else if (c == L',' && !depth) { defs.push_back(std::move(cur)); cur.clear(); continue; }
            cur += c;
        }
        defs.push_back(std::move(cur));
    }
    static const WCHAR* kw[] = { L"primary", L"unique", L"check", L"foreign", L"constraint" };
    for (std::wstring& d : defs) {
        size_t a = 0;
        while (a < d.size() && (d[a] == L' ' || d[a] == L'\t' || d[a] == L'\r' || d[a] == L'\n')) ++a;
        if (a >= d.size()) continue;
        /* table-level constraints have no column */
        {
            std::wstring low;
            for (size_t i = a; i < d.size() && i < a + 12; ++i) low += SqLow(d[i]);
            bool isKw = false;
            for (const WCHAR* k : kw) {
                const size_t kl = wcslen(k);
                if (!_wcsnicmp(low.c_str(), k, kl) &&
                    (low.size() <= kl || !iswalnum((wint_t)low[kl]))) { isKw = true; break; }
            }
            if (isKw) continue;
        }
        std::wstring name;
        wchar_t cq = 0;
        if (d[a] == L'"' || d[a] == L'`' || d[a] == L'\'') {
            cq = d[a] == L'\'' ? L'\'' : d[a];
            ++a;
            for (; a < d.size(); ++a) {
                if (d[a] == cq) {
                    if (a + 1 < d.size() && d[a + 1] == cq) { name += cq; ++a; continue; }
                    ++a; break;
                }
                name += d[a];
            }
        } else if (d[a] == L'[') {
            ++a;
            for (; a < d.size() && d[a] != L']'; ++a) name += d[a];
            if (a < d.size()) ++a;
        } else {
            for (; a < d.size() && (iswalnum((wint_t)d[a]) || d[a] == L'_' || d[a] == L'$' ||
                                    (unsigned)d[a] >= 0x80); ++a) name += d[a];
        }
        if (name.empty()) continue;
        /* INTEGER PRIMARY KEY hides the rowid: the record stores NULL there */
        {
            std::wstring low;
            for (wchar_t c : d) low += SqLow(c);
            if (ipk < 0 && low.find(L"integer") != std::wstring::npos &&
                low.find(L"primary key") != std::wstring::npos)
                ipk = (int)cols.size();
        }
        cols.push_back(std::move(name));
        if (cols.size() >= 64) return;
    }
}

/* ---------- ISO9660 / Joliet and CHM: one walk feeds the lister and the text ---------- */

/* ISO: sector 2048, PVD at LBA 16, Joliet SVD at LBA 17 (UCS-2 names). Files
   are stored plainly, so a member is just an extent; directory names carry a
   trailing '/', like ZIP members. Collect() fills the lister's entry vector;
   with a target it instead reports the member's extent. */
static bool IsoWalk(OoxRead read, void* ctx, unsigned long long size, bool joliet,
                    u32 lba, u64 bytes, int depth, const std::wstring& prefix,
                    std::vector<OoxZipEntry>* out, const std::wstring* target,
                    unsigned long long* foundOff, unsigned long long* foundLen)
{
    const u32 SEC = 2048;
    if (depth > 8 || (out && out->size() >= 4000)) return true;
    if (!lba || !bytes || bytes > (32u << 20) ||
        (unsigned long long)lba * SEC + bytes > size) return true;
    std::vector<u8> dir((size_t)bytes);
    if (!read(ctx, (unsigned long long)lba * SEC, dir.data(), dir.size())) return true;
    size_t at = 0;
    while (at + 34 <= dir.size() && (!out || out->size() < 4000)) {
        const u8 len = dir[at];
        if (!len) { /* records never cross a sector boundary */
            at = ((at + SEC) / SEC) * SEC;
            if (at + 1 >= dir.size()) break;
            continue;
        }
        if (at + len > dir.size()) break;
        const u8* rec = dir.data() + at;
        const u8 nameLen = rec[32];
        if (at + 33 + nameLen > dir.size()) break;
        const u32 ext = (u32)rec[2] | (u32)rec[3] << 8 | (u32)rec[4] << 16 | (u32)rec[5] << 24;
        const u64 fsize = (u64)rec[10] | (u64)rec[11] << 8 |
                          (u64)rec[12] << 16 | (u64)rec[13] << 24;
        const u8 flags = rec[25];
        std::wstring name;
        if (joliet) {
            for (unsigned i = 0; i + 1 < nameLen; i += 2)
                name += (wchar_t)((unsigned)rec[33 + i] << 8 | rec[33 + i + 1]);
        } else {
            for (unsigned i = 0; i < nameLen; ++i) name += (wchar_t)rec[33 + i];
        }
        bool dot = false;
        if (nameLen == 1 && rec[33] <= 1) dot = true;          /* "." ".." */
        else if (joliet && nameLen == 8) {
            /* UCS-2 dot record: 00 2E 00 00 … (or 00 2E 00 2E …) then NULs */
            const unsigned first = (unsigned)rec[33] << 8 | rec[34];
            if (first <= 1) {
                unsigned i = 2;
                while (i < 8 && rec[33 + i] == 0 && rec[34 + i] == 0) i += 2;
                dot = i == 8;
            }
        }
        at += len;
        if (dot || name.empty()) continue;
        const bool isDir = (flags & 2) != 0;
        if (!isDir) {
            const size_t semi = name.find(L';');               /* drop ";1" */
            if (semi != std::wstring::npos) name.resize(semi);
        }
        const std::wstring full = prefix + name + (isDir ? L"/" : L"");
        if (target && !isDir && _wcsicmp(full.c_str(), target->c_str()) == 0) {
            *foundOff = (unsigned long long)ext * SEC;
            *foundLen = fsize;
            return false;                                      /* found: stop */
        }
        if (out) {
            OoxZipEntry e;
            e.name = full;
            e.size = isDir ? 0 : fsize;
            e.isDir = isDir;
            e.enc = false;
            out->push_back(std::move(e));
        }
        if (isDir &&
            !IsoWalk(read, ctx, size, joliet, ext, fsize, depth + 1, full, out,
                     target, foundOff, foundLen))
            return false; /* found (or read-stopped): bubble it up */
    }
    return true;
}

static bool IsoRoot(OoxRead read, void* ctx, unsigned long long size, bool& joliet,
                    u32& rootLba, u64& rootSize)
{
    const u32 SEC = 2048;
    if (size < 18ull * SEC) return false;
    u8 pvd[SEC], svd[SEC];
    if (!read(ctx, 16ull * SEC, pvd, SEC)) return false;
    if (pvd[0] != 1 || memcmp(pvd + 1, "CD001", 5)) return false;
    joliet = false;
    if (read(ctx, 17ull * SEC, svd, SEC) &&
        svd[0] == 2 && !memcmp(svd + 1, "CD001", 5) &&
        (svd[88] == '%' && (svd[90] == '@' || svd[90] == 'C' || svd[90] == 'E')))
        joliet = true;
    const u8* vd = joliet ? svd : pvd;
    rootLba = (u32)vd[158] | (u32)vd[159] << 8 | (u32)vd[160] << 16 | (u32)vd[161] << 24;
    rootSize = (u64)vd[166] | (u64)vd[167] << 8 | (u64)vd[168] << 16 | (u64)vd[169] << 24;
    return rootLba != 0;
}

/* CHM (ITSF): the directory itself is uncompressed; topics under section 1
   are LZX-compressed and listed with enc=true until the decompressor is
   validated against a real-world file. All integers are big-endian. */
static bool ChmParse(OoxRead read, void* ctx, unsigned long long size,
                     std::vector<OoxZipEntry>* out, const std::wstring* target,
                     unsigned long long* foundOff, unsigned long long* foundLen)
{
    u8 h[0x64];
    if (size < sizeof(h) || !read(ctx, 0, h, sizeof(h))) return false;
    if (memcmp(h, "ITSF", 4)) return false;
    const auto be32 = [](const u8* p) -> u32 {
        return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3];
    };
    const auto be64 = [](const u8* p) -> unsigned long long {
        unsigned long long v = 0;
        for (int i = 0; i < 8; ++i) v = v << 8 | p[i];
        return v;
    };
    const u32 version = be32(h + 4);
    const unsigned long long dirOff = be64(h + 0x4C);
    const unsigned long long dirLen = be64(h + 0x54);
    if (version < 2 || version > 3 || !dirOff || dirLen < 0x1000 ||
        dirOff + dirLen > size) return false;
    const unsigned long long dataOff = version == 3 ? be64(h + 0x5C) : dirOff + dirLen;
    if (dataOff > size) return false;

    u8 itsp[0x40];
    if (!read(ctx, dirOff, itsp, sizeof(itsp))) return false;
    if (memcmp(itsp, "ITSP", 4)) return false;
    const u32 chunkLen = be32(itsp + 8);
    const u32 firstPmgl = be32(itsp + 0x18);
    const u32 totalChunks = be32(itsp + 0x20);
    if (chunkLen < 0x1000 || chunkLen > (64u << 10) ||
        firstPmgl == 0xFFFFFFFFu || totalChunks > 100000 ||
        dirOff + (unsigned long long)firstPmgl * chunkLen + chunkLen > size) return false;

    size_t entries = 0;
    u32 chunk = firstPmgl;
    for (u32 guard = 0; chunk != 0xFFFFFFFFu && guard < 100000; ++guard) {
        if (chunk >= totalChunks) break;
        const unsigned long long at = dirOff + (unsigned long long)chunk * chunkLen;
        if (at + chunkLen > dirOff + dirLen || at + chunkLen > size) break;
        std::vector<u8> c((size_t)chunkLen);
        if (!read(ctx, at, c.data(), c.size())) break;
        if (memcmp(c.data(), "PMGL", 4)) break;
        const u32 freeSpace = be32(c.data() + 4);
        const u32 next = be32(c.data() + 0x10);
        size_t end = (size_t)chunkLen;
        if (freeSpace < end) end -= freeSpace;
        else break;
        size_t cur = 0x14;
        while (cur + 1 < end) {
            size_t nameLen = c[cur++];
            if (nameLen == 0) continue;                     /* pad byte */
            if (nameLen == 0xFF) {                          /* long name */
                if (cur + 2 > end) break;
                nameLen = (size_t)c[cur] << 8 | c[cur + 1];
                cur += 2;
            }
            if (cur + nameLen > end) break;
            std::wstring name;
            Decode(name, (const char*)c.data() + cur, nameLen);
            cur += nameLen;
            if (cur + 17 > end) break;                      /* section + off + len */
            const u8 section = c[cur];
            const unsigned long long off = be64(c.data() + cur + 1);
            const unsigned long long fsize = be64(c.data() + cur + 9);
            cur += 17;
            if (name.empty()) continue;
            if (name[0] == L'/') name.erase(0, 1);          /* package root */
            if (name.empty()) continue;
            const bool isDir = name.back() == L'/';
            if (target && !isDir && _wcsicmp(name.c_str(), target->c_str()) == 0) {
                if (section) return false;                  /* LZX: not yet */
                *foundOff = dataOff + off;
                *foundLen = fsize;
                return true;                                /* found */
            }
            if (out) {
                if (name[0] == L'#' || name[0] == L'$') continue; /* metadata */
                if (out->size() >= 8000) break;
                OoxZipEntry e;
                e.name = name;
                e.size = isDir ? 0 : fsize;
                e.isDir = isDir;
                e.enc = section != 0;
                out->push_back(std::move(e));
                ++entries;
            }
        }
        chunk = next;
    }
    return !target && entries > 0;
}

static bool IsoList(OoxRead read, void* ctx, unsigned long long size,
                    size_t maxChars, std::wstring& out)
{
    bool joliet; u32 lba; u64 rs;
    if (!IsoRoot(read, ctx, size, joliet, lba, rs)) return false;
    std::vector<OoxZipEntry> v;
    IsoWalk(read, ctx, size, joliet, lba, rs, 0, L"", &v, nullptr, nullptr, nullptr);
    if (v.empty()) return false;
    std::wstring list;
    for (const OoxZipEntry& e : v) {
        if (list.size() >= maxChars) break;
        list += e.name;
        if (!e.isDir) list += L" " + std::to_wstring(e.size);
        list += L"\n";
    }
    if (list.empty()) return false;
    out.swap(list);
    return true;
}

static bool ChmList(OoxRead read, void* ctx, unsigned long long size,
                    size_t maxChars, std::wstring& out)
{
    std::vector<OoxZipEntry> v;
    if (!ChmParse(read, ctx, size, &v, nullptr, nullptr, nullptr)) return false;
    std::wstring list;
    for (const OoxZipEntry& e : v) {
        if (list.size() >= maxChars) break;
        list += e.name;
        if (!e.isDir) list += L" " + std::to_wstring(e.size) + (e.enc ? L" [LZX]" : L"");
        list += L"\n";
    }
    if (list.empty()) return false;
    out.swap(list);
    return true;
}

#include "4PeekRich.inl"
#include "4PeekPptx.inl"

/* ---------- XPS / OXPS (phase 1: text per page) ---------- */

/* OPC part path from a Source attribute: package-absolute ("/a/b") stays at
   the root, relative targets resolve against the referencing part's folder,
   and "../" climbs it (the PPTX helper instead maps ../ onto "ppt/", which
   is wrong here). */
static std::string XpsPartPath(const std::string& tgt, const std::string& baseDir)
{
    std::string p = tgt;
    for (char& c : p) if (c == '\\') c = '/';
    while (!p.empty() && p[0] == '/') p.erase(0, 1);
    if (tgt.size() && tgt[0] == '/') return p; /* was package-absolute */
    if (p.compare(0, 3, "../") != 0) return baseDir + p;
    std::string cur = baseDir, rest = p;
    while (rest.compare(0, 3, "../") == 0) {
        rest = rest.substr(3);
        if (cur.size() <= 1) return rest;
        const size_t pos = cur.rfind('/', cur.size() - 2);
        if (pos == std::string::npos) return rest;
        cur = cur.substr(0, pos + 1);
    }
    return cur + rest;
}

/* "a,b,c,d,e,f" affine matrix, as in RenderTransform */
struct XpsM {
    double a = 1, b = 0, c = 0, d = 1, e = 0, f = 0;
    /* this applied after the inner (child) matrix */
    XpsM Of(const XpsM& m) const
    {
        return { a * m.a + c * m.b, b * m.a + d * m.b, a * m.c + c * m.d, b * m.c + d * m.d,
                 a * m.e + c * m.f + e, b * m.e + d * m.f + f };
    }
};

static bool XpsNumbers(const std::string& s, double* v, int want)
{
    const char* at = s.c_str();
    for (int i = 0; i < want; ++i) {
        while (*at == ' ' || *at == ',') ++at;
        char* end = nullptr;
        v[i] = strtod(at, &end);
        if (end == at) return false;
        at = end;
    }
    return true;
}

static XpsM XpsMatrix(const std::string& s)
{
    double v[6];
    if (!XpsNumbers(s, v, 6)) return XpsM();
    return { v[0], v[1], v[2], v[3], v[4], v[5] };
}

/* XPS parts may be stored interleaved ("part/[0].piece" ... "[n].last.piece")
   and may be UTF-16 */
static std::string XpsPart(Zip& z, const std::string& name, size_t cap)
{
    std::string r = z.Part(name.c_str(), cap);
    if (r.empty()) {
        for (int i = 0; i < 4096 && r.size() < cap; ++i) {
            char piece[32];
            snprintf(piece, sizeof(piece), "/[%d]", i);
            const std::string base = name + piece;
            int at = z.Find((base + ".piece").c_str(), base.size() + 6);
            const bool last = at < 0;
            if (last) at = z.Find((base + ".last.piece").c_str(), base.size() + 11);
            if (at < 0) break;
            r += z.PartAt(at, cap - r.size());
            if (last) break;
        }
    }
    return r;
}

static std::string XpsXmlPart(Zip& z, const std::string& name, size_t cap)
{
    std::string r = XpsPart(z, name, cap);
    if (r.size() < 2 || !(((u8)r[0] == 0xFF && (u8)r[1] == 0xFE) || ((u8)r[0] == 0xFE && (u8)r[1] == 0xFF)))
        return r;
    const bool be = (u8)r[0] == 0xFE;
    std::string o;
    o.reserve(r.size() / 2);
    for (size_t i = 2; i + 1 < r.size(); i += 2) {
        unsigned c = be ? (u8)r[i] << 8 | (u8)r[i + 1] : (u8)r[i + 1] << 8 | (u8)r[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 3 < r.size()) {
            const unsigned lo = be ? (u8)r[i + 2] << 8 | (u8)r[i + 3] : (u8)r[i + 3] << 8 | (u8)r[i + 2];
            if (lo >= 0xDC00 && lo < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00); i += 2; }
        }
        if (c < 0x80) o += (char)c;
        else if (c < 0x800) { o += (char)(0xC0 | c >> 6); o += (char)(0x80 | (c & 63)); }
        else if (c < 0x10000) { o += (char)(0xE0 | c >> 12); o += (char)(0x80 | ((c >> 6) & 63)); o += (char)(0x80 | (c & 63)); }
        else { o += (char)(0xF0 | c >> 18); o += (char)(0x80 | ((c >> 12) & 63)); o += (char)(0x80 | ((c >> 6) & 63)); o += (char)(0x80 | (c & 63)); }
    }
    return o;
}

/* family name and style of an embedded font */
struct XpsFont { std::wstring family; bool bold = false, italic = false; };

static XpsFont XpsReadFont(Zip& z, const std::string& path)
{
    XpsFont out;
    std::string d = XpsPart(z, path, 8u << 20);
    if (d.size() < 64) return out;
    /* .odttf: the first 32 bytes are XORed with the GUID of the file name,
       its 16 bytes taken backwards (ECMA-388 9.1.7.3) */
    const size_t slash = path.rfind('/');
    if (path.size() > 6 && (path.find(".odttf") != std::string::npos || path.find(".ODTTF") != std::string::npos)) {
        u8 key[16]; int n = 0, hi = -1;
        for (size_t i = slash == std::string::npos ? 0 : slash + 1; i < path.size() && path[i] != '.' && n < 16; ++i) {
            const char ch = path[i];
            const int v = ch >= '0' && ch <= '9' ? ch - '0' : (ch | 32) >= 'a' && (ch | 32) <= 'f' ? (ch | 32) - 'a' + 10 : -1;
            if (v < 0) continue;
            if (hi < 0) hi = v; else { key[n++] = (u8)(hi << 4 | v); hi = -1; }
        }
        if (n != 16) return out;
        for (int i = 0; i < 32; ++i) d[i] ^= (char)key[15 - i % 16];
    }
    const u8* p = (const u8*)d.data();
    const size_t size = d.size();
    auto be16 = [&](size_t at) { return at + 2 <= size ? (unsigned)(p[at] << 8 | p[at + 1]) : 0u; };
    auto be32 = [&](size_t at) { return (size_t)((unsigned long)be16(at) << 16 | be16(at + 2)); };
    if (be32(0) != 0x00010000 && be32(0) != 0x4F54544F /* OTTO */) return out;
    const unsigned tables = be16(4);
    for (unsigned t = 0; t < tables && 12 + (size_t)t * 16 + 16 <= size; ++t) {
        const size_t rec = 12 + (size_t)t * 16, off = be32(rec + 8);
        if (off >= size) continue;
        if (!memcmp(p + rec, "OS/2", 4)) {
            const unsigned sel = be16(off + 62);
            out.italic = (sel & 1) != 0;
            out.bold = (sel & 32) != 0 || be16(off + 4) >= 600;
        } else if (!memcmp(p + rec, "name", 4)) {
            const unsigned count = be16(off + 2);
            const size_t strings = off + be16(off + 4);
            for (unsigned k = 0; k < count && k < 256; ++k) {
                const size_t r = off + 6 + (size_t)k * 12;
                if (be16(r) != 3 || be16(r + 6) != 1) continue; /* Windows, family */
                const size_t len = be16(r + 8), at = strings + be16(r + 10);
                if (at + len > size) continue;
                out.family.clear();
                for (size_t i = 0; i + 1 < len && i < 128; i += 2) out.family += (wchar_t)be16(at + i);
                break;
            }
        }
    }
    return out;
}

/* XPS is OPC (ZIP): _rels/.rels points at the FixedDocumentSequence, whose
   DocumentReference entries point at FixedDocuments, whose PageContent
   entries point at FixedPages. Each page is rebuilt as flowing text that keeps
   its layout: Glyphs runs on one baseline form a paragraph, indented to where
   the line starts, with tab stops for columns; Canvas / Glyphs transforms are
   applied; the embedded fonts give family, bold and italic. Image brushes are
   placed by their vertical position ({StaticResource} through the page's
   ResourceDictionary). Vector Path art is not drawn. */
static bool XpsRtf(Zip& z, std::string& rtf, int* pageTw, int* marTw, int* pages)
{
    if (!z.Open()) return false;
    std::string seqPart;
    const std::string rootRels = XpsXmlPart(z, "_rels/.rels", 1u << 20);
    if (!rootRels.empty()) {
        Tok t; Xml x(rootRels);
        while (x.Next(t)) {
            if (!t.tag || t.close || t.name != "Relationship") continue;
            if (Attr(t, "Type").find("fixedrepresentation") == std::string::npos) continue;
            std::string tgt = Attr(t, "Target");
            while (!tgt.empty() && (tgt[0] == '/' || tgt[0] == '\\')) tgt.erase(0, 1);
            for (char& c : tgt) if (c == '\\') c = '/';
            seqPart = tgt;
            break;
        }
    }
    if (seqPart.empty()) { /* OXPS and nonstandard writers: first .fdseq part */
        for (size_t i = 0; i < z.idx.size(); ++i) {
            const char* n = z.idx[i].name;
            const size_t nl = z.idx[i].nl;
            if (nl > 6 && !memcmp(n + nl - 6, ".fdseq", 6)) { seqPart.assign(n, nl); break; }
        }
    }
    if (seqPart.empty()) return false;
    const size_t sSlash = seqPart.rfind('/');
    const std::string seqDir = sSlash == std::string::npos ? std::string() : seqPart.substr(0, sSlash + 1);

    const std::string seqXml = XpsXmlPart(z, seqPart, 4u << 20);
    if (seqXml.empty()) return false;

    struct XpsItem {
        double x = 0, y = 0;          /* page position, 1/96 in */
        double em = 12;               /* FontRenderingEmSize, 1/96 in */
        bool img = false, bold = false, italic = false;
        bool colored = false;         /* explicit Fill other than black */
        unsigned fill = 0;            /* 0x00BBGGRR */
        int font = 0;                 /* RTF font number */
        std::wstring text;            /* text run */
        std::string src;              /* image part path (resolved) */
        double w = 0, h = 0;          /* image viewport, 1/96 in */
    };

    /* first pass: page parts in document order, so headers can show "n / total" */
    std::vector<std::pair<std::string, std::string>> pageParts; /* path, dir */
    Tok t; Xml x(seqXml);
    while (x.Next(t)) {
        if (!t.tag || t.close || t.name != "DocumentReference") continue;
        const std::string fxd = XpsPartPath(Attr(t, "Source"), seqDir);
        if (fxd.empty()) continue;
        const std::string fx = XpsXmlPart(z, fxd, 4u << 20);
        if (fx.empty()) continue;
        const size_t fSlash = fxd.rfind('/');
        const std::string fxdDir = fSlash == std::string::npos ? std::string() : fxd.substr(0, fSlash + 1);
        Tok p; Xml px(fx);
        while (px.Next(p)) {
            if (!p.tag || p.close || p.name != "PageContent") continue;
            const std::string pagePath = XpsPartPath(Attr(p, "Source"), fxdDir);
            if (pagePath.empty() || pageParts.size() >= 512) continue;
            const size_t pSlash = pagePath.rfind('/');
            pageParts.push_back({ pagePath, pSlash == std::string::npos ? std::string()
                                                : pagePath.substr(0, pSlash + 1) });
        }
    }
    if (pageParts.empty()) return false;

    OfficeRtf r;
    std::map<std::string, std::pair<XpsFont, int>> fonts; /* by part: style, RTF number */
    *pageTw = 11906; *marTw = 720;
    int emitted = 0;
    for (size_t pi = 0; pi < pageParts.size() && !r.Full(); ++pi) {
        const std::string pg = XpsXmlPart(z, pageParts[pi].first, 12u << 20);
        if (pg.empty()) continue;
        const std::string& pageDir = pageParts[pi].second;

        std::vector<XpsItem> items;
        std::map<std::string, XpsItem> dict; /* StaticResource image brushes */
        std::vector<XpsM> canvas(1);
        bool inFill = false, inCanvasXform = false;
        int dictDepth = 0;
        auto place = [&](XpsItem& it, const XpsM& m) { /* into page coordinates */
            const double px = it.x, py = it.y;
            it.x = m.a * px + m.c * py + m.e;
            it.y = m.b * px + m.d * py + m.f;
            it.em *= sqrt(m.c * m.c + m.d * m.d);
            it.w *= sqrt(m.a * m.a + m.b * m.b);
            it.h *= sqrt(m.c * m.c + m.d * m.d);
        };
        Tok g; Xml gx(pg);
        while (gx.Next(g) && items.size() < 20000) {
            if (!g.tag) continue;
            if (g.close) {
                if (g.name == "ResourceDictionary" && dictDepth) --dictDepth;
                else if (g.name == "Path.Fill") inFill = false;
                else if (g.name == "Canvas" && canvas.size() > 1) canvas.pop_back();
                else if (g.name == "Canvas.RenderTransform") inCanvasXform = false;
                continue;
            }
            if (g.name == "ResourceDictionary") { if (!g.empty) ++dictDepth; continue; }
            if (g.name == "Path.Fill") { inFill = !g.empty; continue; }
            if (g.name == "Canvas") {
                if (!g.empty && canvas.size() < 64)
                    canvas.push_back(canvas.back().Of(XpsMatrix(Attr(g, "RenderTransform"))));
                continue;
            }
            if (g.name == "Canvas.RenderTransform") { inCanvasXform = !g.empty; continue; }
            if (g.name == "MatrixTransform" && inCanvasXform) {
                canvas.back() = canvas.back().Of(XpsMatrix(Attr(g, "Matrix")));
                continue;
            }
            if (g.name == "FixedPage") {
                if (pi == 0) { /* the page mirrors the real XPS page width */
                    const std::string w = Attr(g, "Width");
                    const double wpx = w.empty() ? 0 : strtod(w.c_str(), nullptr);
                    if (wpx > 100 && wpx < 5000) *pageTw = (int)(wpx * 15);
                }
                continue;
            }
            if (g.name == "Glyphs") {
                std::string uni = Attr(g, "UnicodeString");
                if (uni.compare(0, 2, "{}") == 0) uni.erase(0, 2); /* XAML escape */
                if (uni.empty()) continue; /* Indices-only runs carry no text */
                XpsItem it;
                it.x = strtod(Attr(g, "OriginX").c_str(), nullptr);
                it.y = strtod(Attr(g, "OriginY").c_str(), nullptr);
                const double em = strtod(Attr(g, "FontRenderingEmSize").c_str(), nullptr);
                if (em > 1 && em <= 300) it.em = em;
                const std::string uri = Attr(g, "FontUri");
                if (!uri.empty() && uri[0] != '{') {
                    const std::string part = XpsPartPath(uri.substr(0, uri.find('#')), pageDir);
                    auto hit = fonts.find(part);
                    if (hit == fonts.end() && fonts.size() < 64) {
                        XpsFont f = XpsReadFont(z, part);
                        int num = 0;
                        if (!f.family.empty()) {
                            for (size_t k = 0; k < r.fonts.size() && !num; ++k)
                                if (r.fonts[k] == f.family) num = (int)k + 1;
                            if (!num) { r.fonts.push_back(f.family); num = (int)r.fonts.size(); }
                        }
                        hit = fonts.emplace(part, std::make_pair(std::move(f), num)).first;
                    }
                    if (hit != fonts.end()) {
                        it.bold = hit->second.first.bold;
                        it.italic = hit->second.first.italic;
                        it.font = hit->second.second;
                    }
                }
                const std::string sim = Attr(g, "StyleSimulations");
                if (sim.find("Bold") != std::string::npos) it.bold = true;
                if (sim.find("Italic") != std::string::npos) it.italic = true;
                const std::string fill = Attr(g, "Fill");   /* "#AARRGGBB" or "#RRGGBB" */
                if ((fill.size() == 7 || fill.size() == 9) && fill[0] == '#') {
                    const unsigned long v = strtoul(fill.c_str() + 1, nullptr, 16);
                    const unsigned a = fill.size() == 9 ? (unsigned)(v >> 24) : 255;
                    const unsigned rgb = (unsigned)(v & 0xFFFFFF);
                    if (a && rgb) {
                        it.colored = true;
                        it.fill = (rgb & 255) << 16 | (rgb & 0xFF00) | rgb >> 16;
                    }
                }
                place(it, canvas.back().Of(XpsMatrix(Attr(g, "RenderTransform"))));
                Decode(it.text, uni.data(), uni.size());
                items.push_back(std::move(it));
                continue;
            }
            if (g.name == "ImageBrush") {
                XpsItem it;
                it.img = true;
                std::string src = Attr(g, "ImageSource");
                double v[4];
                if (XpsNumbers(Attr(g, "Viewport"), v, 4)) { it.x = v[0]; it.y = v[1]; it.w = v[2]; it.h = v[3]; }
                if (dictDepth) { /* dictionary brush: resolve on demand */
                    std::string key = Attr(g, "Key");
                    if (key.empty()) key = Attr(g, "x:Key");
                    if (!key.empty() && !src.empty()) { it.src = src; dict[key] = std::move(it); }
                    continue;
                }
                if (!inFill) continue; /* opacity masks and stray brushes wait */
                if (src.empty() || it.w <= 0 || it.h <= 0) continue;
                it.src = XpsPartPath(src, pageDir);
                place(it, canvas.back());
                items.push_back(std::move(it));
                continue;
            }
            if (g.name == "Path") { /* Fill="{StaticResource key}" */
                const std::string fill = Attr(g, "Fill");
                if (fill.compare(0, 16, "{StaticResource ") != 0 || fill.back() != '}') continue;
                const auto hit = dict.find(fill.substr(16, fill.size() - 17));
                if (hit == dict.end()) continue;
                XpsItem it = hit->second;
                it.src = XpsPartPath(it.src, pageDir);
                place(it, canvas.back().Of(XpsMatrix(Attr(g, "RenderTransform"))));
                if (it.w > 0 && it.h > 0) items.push_back(std::move(it));
                continue;
            }
        }
        std::stable_sort(items.begin(), items.end(),
                         [](const XpsItem& a, const XpsItem& b) { return a.y < b.y; });
        /* runs within a third of the em of each other share a line: order each
           line left to right */
        std::vector<size_t> lines; /* first item of each line */
        for (size_t i = 0; i < items.size(); ++i)
            if (!i || items[i].img || items[i - 1].img || items[i].y - items[i - 1].y > items[i].em * 0.33)
                lines.push_back(i);
        lines.push_back(items.size());
        double left = 1e9; /* the page's own left margin maps onto ours */
        for (size_t k = 0; k + 1 < lines.size(); ++k) {
            std::stable_sort(items.begin() + lines[k], items.begin() + lines[k + 1],
                             [](const XpsItem& a, const XpsItem& b) { return a.x < b.x; });
            if (!items[lines[k]].img) left = std::min(left, std::max(0.0, items[lines[k]].x));
        }
        if (left == 1e9) left = 0;

        if (emitted) r.Cmd("\\page ");
        ++emitted;
        /* Canvas-style page frame like the slide deck, so each page reads
           as one unit in the continuous document view ("n / total" too) */
        r.Cmd("\\pard\\sa120\\brdrt\\brdrs\\brdrw15\\brdrl\\brdrs\\brdrw15\\brdrr\\brdrs\\brdrw15\\brdrb\\brdrs\\brdrw15\\fs16 ");
        {
            std::string hdr;
            RtfDec(hdr, (long)(pi + 1));
            hdr += " / ";
            RtfDec(hdr, (long)pageParts.size());
            hdr += "\\par\n";
            r.Cmd(hdr.c_str());
        }
        const long maxW = *pageTw - 2 * *marTw;
        double prevY = -1, prevEm = 0;
        for (size_t k = 0; k + 1 < lines.size() && !r.Full(); ++k) {
            const XpsItem& first = items[lines[k]];
            if (first.img) {
                const std::string img = XpsPart(z, first.src, 12u << 20);
                r.Cmd("\\pard\\sa80 ");
                if (!img.empty() && r.Picture((const unsigned char*)img.data(), img.size(),
                                              (long)(first.w * 15), (long)(first.h * 15), maxW))
                    r.Cmd("\\par\n");
                else /* JXR (WDPEncoded), missing part or decoder miss */
                    r.Cmd("\\i\\fs16 [image]\\i0\\par\n");
                prevY = -1;
                continue;
            }
            /* a gap wider than the text before it can explain starts a column */
            std::vector<long> tabAt(lines[k + 1] - lines[k], -1);
            double end = first.x;
            for (size_t i = lines[k]; i < lines[k + 1]; ++i) {
                const XpsItem& it = items[i];
                if (i > lines[k] && it.x - end > it.em * 1.5)
                    tabAt[i - lines[k]] = std::min((long)((it.x - left) * 15), maxW - 300);
                end = std::max(end, it.x + it.text.size() * it.em * 0.5);
            }
            const long indent = std::max(0L, std::min((long)((first.x - left) * 15), maxW * 3 / 4));
            r.Cmd("\\pard");
            r.Num("\\li", indent);
            /* a vertical jump beyond a line-and-a-half is a paragraph gap */
            if (prevY >= 0 && first.y - prevY > std::max(prevEm, first.em) * 1.6) r.Num("\\sb", 160);
            for (const long tx : tabAt) if (tx > indent) r.Num("\\tx", tx);
            for (size_t i = lines[k]; i < lines[k + 1]; ++i) {
                const XpsItem& it = items[i];
                if (i > lines[k]) {
                    const std::wstring& before = items[i - 1].text;
                    if (tabAt[i - lines[k]] > indent) r.Cmd("\\tab ");
                    else if (!before.empty() && before.back() != L' ' && !it.text.empty() && it.text[0] != L' ')
                        r.Cmd(" ");
                }
                const int fsHalf = std::max(12, std::min(240, (int)(it.em * 1.5 + 0.5)));
                r.Cmd("{");
                r.Num("\\f", it.font);
                r.Num("\\fs", fsHalf);
                if (it.bold) r.Cmd("\\b ");
                if (it.italic) r.Cmd("\\i ");
                if (it.colored) r.Num("\\cf", r.Color(it.fill));
                for (wchar_t c : it.text) r.Text(c);
                r.Cmd("}");
            }
            r.Cmd("\\par\n");
            prevY = first.y; prevEm = first.em;
        }
    }
    if (!emitted) return false;
    rtf = r.Finish();
    if (pages) *pages = emitted;
    return true;
}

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

/* exported (4PeekFormats.cpp links it): the SQLite helpers above live in the
   anonymous namespace and stay visible from here */
bool OoxSqliteToGrid(OoxRead read, void* ctx, unsigned long long size, OoxSheet& out)
{
    try {
        SqDb db;
        db.read = read; db.ctx = ctx; db.size = size;
        if (!db.Open()) return false;
        struct Tbl { std::wstring name; u32 root; bool isIndex; std::vector<std::wstring> cols; int ipk; };
        std::vector<Tbl> tbls;
        unsigned long long visits = 0;
        auto schema = [&](const u8* rec, size_t rn, long long) -> bool {
            std::vector<std::wstring> row;
            if (!SqRowCells(db, rec, rn, row, 8) || row.size() < 5) {
                return true;
            }
            if (row[0] != L"table" || row[1].rfind(L"sqlite_", 0) == 0) return true;
            const u32 root = row[3] == L"0" ? 0 : (u32)_wtol(row[3].c_str());
            if (!root) return true; /* virtual table: no b-tree of its own */
            Tbl t;
            t.name = row[1];
            t.root = root;
            /* OvfPage, not Page(level 0): this peek runs while the schema
               walk is still iterating page 1, which lives in lvl[0] */
            const u8* pg = db.OvfPage(root);
            const u8 ty = pg ? pg[root == 1 ? 100 : 0] : 0;
            t.isIndex = ty == 0x02 || ty == 0x0A; /* WITHOUT ROWID */
            SqColumnsFromSql(row[4], t.cols, t.ipk);
            if (t.cols.empty()) t.cols.push_back(L"rowid");
            tbls.push_back(std::move(t));
            return tbls.size() < 48;
        };
        if (!SqWalk(db, 1, false, schema, 0, visits)) return tbls.size() > 0;

        for (const Tbl& t : tbls) {
            Grid g;
            g.push_back(t.cols);
            visits = 0;
            auto rows = [&](const u8* rec, size_t rn, long long rowid) -> bool {
                std::vector<std::wstring> row;
                if (SqRowCells(db, rec, rn, row, 64)) {
                    if (row.size() > 64) row.resize(64);
                    if (t.ipk >= 0 && t.ipk < (int)row.size() && row[t.ipk].empty() && rowid > 0)
                        row[t.ipk] = std::to_wstring(rowid);
                    /* Skip fully empty data rows (avoids a blank line under column names). */
                    bool any = false;
                    for (const auto& c : row) { if (!c.empty()) { any = true; break; } }
                    if (any || g.size() == 1)
                        g.push_back(std::move(row));
                }
                return g.size() < 401; /* header + 400 rows */
            };
            const bool walked = SqWalk(db, t.root, t.isIndex, rows, 0, visits);
            AddSheet(out, t.name, g, !walked || g.size() >= 401);
            if (out.names.size() >= 48) break;
        }
        out.firstRowNames = true;
        return !out.names.empty();
    } catch (...) { return false; }
}

/* lister entries + stored-member location for ISO/CHM (4PeekList.inl) */
bool OoxIsoEntries(OoxRead read, void* ctx, unsigned long long size,
                   std::vector<OoxZipEntry>& out)
{
    try {
        bool joliet; u32 lba; u64 rs;
        if (!IsoRoot(read, ctx, size, joliet, lba, rs)) return false;
        IsoWalk(read, ctx, size, joliet, lba, rs, 0, L"", &out, nullptr, nullptr, nullptr);
        return !out.empty();
    } catch (...) { return false; }
}

bool OoxChmEntries(OoxRead read, void* ctx, unsigned long long size,
                   std::vector<OoxZipEntry>& out)
{
    try { return ChmParse(read, ctx, size, &out, nullptr, nullptr, nullptr); }
    catch (...) { return false; }
}

bool OoxIsoLocate(OoxRead read, void* ctx, unsigned long long size,
                  const std::wstring& name, unsigned long long* off,
                  unsigned long long* len)
{
    try {
        bool joliet; u32 lba; u64 rs;
        if (!IsoRoot(read, ctx, size, joliet, lba, rs)) return false;
        std::wstring target = name;
        for (wchar_t& c : target) if (c == L'\\') c = L'/';
        unsigned long long fo = 0, fl = 0;
        /* IsoWalk reports "found" with false */
        if (!IsoWalk(read, ctx, size, joliet, lba, rs, 0, L"", nullptr,
                     &target, &fo, &fl)) {
            *off = fo; *len = fl;
            return true;
        }
        return false;
    } catch (...) { return false; }
}

bool OoxChmLocate(OoxRead read, void* ctx, unsigned long long size,
                  const std::wstring& name, unsigned long long* off,
                  unsigned long long* len)
{
    try {
        unsigned long long fo = 0, fl = 0;
        if (ChmParse(read, ctx, size, nullptr, &name, &fo, &fl)) {
            *off = fo; *len = fl;
            return true;
        }
        return false;
    } catch (...) { return false; }
}

static bool DocPropsFromZip(Zip& z, OoxKind kind, int* pages, int* slides);

/* ---------- EPUB as a document: metadata, styled text and images ---------- */

/* ZIP-member path resolved against the folder of the referring document
   ("../" segments climb, leading '/' is package-root). EPUB hrefs arrive
   percent-escaped: the caller unescapes before resolving. */
static std::string ZipResolve(const std::string& base, const std::string& href)
{
    if (href.empty()) return href;
    if (href[0] == '/') return href.substr(1);
    std::string cur = base, rest = href;
    while (rest.compare(0, 3, "../") == 0) {
        rest = rest.substr(3);
        if (cur.size() < 2) { cur.clear(); break; }
        const size_t slash = cur.rfind('/', cur.size() - 2);
        if (slash == std::string::npos) { cur.clear(); break; }
        cur = cur.substr(0, slash + 1);
    }
    return cur + rest;
}

/* RichEdit document view of an EPUB: OPF metadata as a title block, then
   every spine document as styled text (headings, paragraphs, lists, tables
   flattened to rows) with the images each one references. The document
   requires valid XHTML, so the shared XML scanner parses it directly. */
static bool EpubRtf(Zip& z, std::string& rtf, int* pageTw, int* marTw, int* pics)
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

    std::wstring title, creator;
    std::vector<std::pair<std::string, std::string>> man; /* id, href */
    std::vector<std::string> spine;
    {
        Xml x(od); Tok t;
        bool inSpine = false, inTitle = false, inCreator = false;
        while (x.Next(t)) {
            if (!t.tag) {
                if (inTitle && title.empty()) Decode(title, t.s, t.n);
                else if (inCreator && creator.empty()) Decode(creator, t.s, t.n);
                continue;
            }
            const std::string& n = t.name;
            if (t.close) { inTitle = inCreator = false; if (n == "spine") inSpine = false; continue; }
            if (n == "dc:title" || n == "title") inTitle = !t.empty;
            else if (n == "dc:creator" || n == "creator") inCreator = !t.empty;
            else if (n == "spine") inSpine = !t.empty;
            else if (n == "item") man.emplace_back(Attr(t, "id"), Attr(t, "href"));
            else if (inSpine && n == "itemref") spine.push_back(Attr(t, "idref"));
        }
    }
    std::string base; /* OPF folder, what manifest hrefs resolve against */
    const size_t sl = opf.rfind('/');
    if (sl != std::string::npos) base = opf.substr(0, sl + 1);
    std::unordered_map<std::string, std::string> manById;
    manById.reserve(man.size());
    for (auto& m : man) manById[m.first] = std::move(m.second);

    RtfOut r(L"Georgia");
    const size_t bodyCap = (24u << 20);
    const RStyle headStyle = [&] { RStyle st; st.b = 1; return st; }();
    if (!title.empty()) {
        RStyle t = headStyle; t.size = 36; t.jc = 1;
        r.Para(t); r.Run(t, title);
        r.body += "\\par\\n";
    }
    if (!creator.empty()) {
        RStyle c; c.jc = 1; c.color = 0x555555; c.size = 22;
        r.Para(c); r.Run(c, creator);
        r.body += "\\par\\n";
    }

    int docs = 0, paras = 0;
    for (const auto& id : spine) {
        if (docs >= 16 || paras >= 6000 || r.body.size() >= bodyCap) break;
        std::string href;
        {
            const auto hit = manById.find(id);
            if (hit != manById.end()) href = hit->second;
        }
        if (href.empty()) continue;
        UrlUnescape(href);
        const size_t dot = href.rfind('.');
        if (dot == std::string::npos ||
            (_stricmp(href.c_str() + dot, ".xhtml") && _stricmp(href.c_str() + dot, ".html") &&
             _stricmp(href.c_str() + dot, ".htm")))
            continue;
        const std::string docPath = ZipResolve(base, href);
        const std::string xml = z.Part(docPath.c_str(), 2u << 20);
        if (xml.empty() || !memchr(xml.data(), '<', std::min<size_t>(xml.size(), 4096)))
            continue;
        ++docs;
        std::string docDir;
        {
            const size_t dsl = docPath.rfind('/');
            if (dsl != std::string::npos) docDir = docPath.substr(0, dsl + 1);
        }
        /* per-document state */
        int head = 0, b = 0, i = 0, li = 0, quote = 0;
        bool inP = false;
        std::wstring run;
        RStyle cur; /* style of the open paragraph */
        auto flushRun = [&] {
            if (run.empty()) return;
            RStyle st = cur;
            st.b = b > 0 || st.b == 1; st.i = i > 0 || st.i == 1;
            r.Run(st, run);
            run.clear();
        };
        auto closeP = [&] {
            flushRun();
            r.body += "\\par\\n";
            ++paras;
            inP = false;
            head = 0;
        };
        Xml x(xml); Tok t;
        while (x.Next(t) && paras < 6000 && r.body.size() < bodyCap) {
            if (!t.tag) {
                if (inP || head || li || quote) Decode(run, t.s, t.n);
                continue;
            }
            const std::string& n = t.name;
            if (t.close) {
                if (n == "b" || n == "strong") { if (b) --b; flushRun(); }
                else if (n == "i" || n == "em") { if (i) --i; flushRun(); }
                else if (n == "p" || n == "h1" || n == "h2" || n == "h3" ||
                         n == "h4" || n == "h5" || n == "h6" || n == "li" || n == "blockquote") {
                    if (n == "li") { if (li) --li; }
                    if (n == "blockquote") { if (quote) --quote; }
                    closeP();
                }
                else if (n == "td") run += L"  ";
                continue;
            }
            if (n == "img") {
                flushRun();
                std::string src = Attr(t, "src");
                if (src.empty()) src = Attr(t, "xlink:href");
                if (!src.empty()) {
                    UrlUnescape(src);
                    const std::string part = ZipResolve(docDir, src);
                    const std::string img = z.Part(part.c_str(), 6u << 20);
                    if (!img.empty()) {
                        r.body += "\\pard\\qc ";
                        r.Picture(std::move(img), 0, 0);
                        if (pics) ++*pics;
                        r.body += "\\par\\n";
                    }
                }
                continue;
            }
            if (n == "br") { flushRun(); r.body += "\\line "; continue; }
            if (n == "hr") { flushRun(); r.body += "\\pard\\brdrb\\brdrs\\brdrw10\\sa120\\par\\n"; continue; }
            if (n == "b" || n == "strong") { flushRun(); ++b; continue; }
            if (n == "i" || n == "em") { flushRun(); ++i; continue; }
            if (n == "li") { flushRun(); ++li; }
            else if (n == "blockquote") { flushRun(); ++quote; }
            else if (n == "td" || n == "tr") { flushRun(); if (inP) closeP(); }
            if (n.size() == 2 && n[0] == 'h' && n[1] >= '1' && n[1] <= '6') {
                flushRun();
                if (inP) closeP();
                head = n[1] - '0';
            } else if (n == "p") {
                flushRun();
                if (inP) closeP();
                head = 0;
            }
            /* open the paragraph context these elements live in */
            if (inP || head || li || quote) {
                cur = RStyle();
                if (head) { cur.b = 1; cur.size = head == 1 ? 36 : head == 2 ? 30 : head == 3 ? 26 : 24; cur.sb = 160; }
                if (li) { cur.li = 360 * (li > 9 ? 9 : li); cur.fi = -240; }
                if (quote) { cur.li = 480; cur.ri = 480; cur.color = 0x59636E; }
                r.Para(cur);
                if (li && !inP) { RStyle m; m.color = 0x333333; r.Run(m, L"\x2022  "); }
                inP = true;
                run.clear();
            }
        }
        flushRun();
        if (inP) closeP();
        r.body += "\\pard\\sa200\\par\\n"; /* chapter gap */
    }
    if (!docs) return false;
    rtf = r.Finish();
    return true;
}

/* ---------- EML / MHT as a document: headers, inline images, attachments ---------- */

struct EmlAtt { std::wstring name; unsigned long long size; std::string type; };

static bool EmlRtf(OoxRead read, void* ctx, unsigned long long size,
                   std::string& rtf, int* pageTw, int* marTw, int* pics)
{
    const unsigned long long cap64 = std::min<unsigned long long>(size, 8u << 20);
    if (cap64 < 8) return false;
    const size_t cap = (size_t)cap64;
    std::unique_ptr<u8[]> buf(new u8[cap]); /* default-init: read() fills it */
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

    /* Segoe UI matches Outlook reading-pane chrome */
    RtfOut r(L"Segoe UI");
    const RStyle lbl = [&] { RStyle st; st.b = 1; st.color = 0x666666; st.size = 17; return st; }();
    const RStyle val = [&] { RStyle st; st.size = 19; return st; }();
    const RStyle fromVal = [&] { RStyle st; st.b = 1; st.size = 19; return st; }();
    {
        const std::string subject = MimeHdr(hdrs, "Subject");
        if (!subject.empty()) {
            RStyle st; st.b = 1; st.size = 32; st.sb = 40; st.sa = 100;
            r.Para(st);
            r.Run(st, Rfc2047(subject));
            r.body += "\\par\\n";
        }
        struct H { const char* key; const wchar_t* label; bool emphasize; };
        static const H hs[] = {
            { "From", L"From", true },
            { "To", L"To", false },
            { "Cc", L"Cc", false },
            { "Bcc", L"Bcc", false },
            { "Date", L"Sent", false },
            { "Reply-To", L"Reply-To", false },
        };
        for (const H& h : hs) {
            const std::string v = MimeHdr(hdrs, h.key);
            if (v.empty()) continue;
            r.Para(lbl);
            r.Run(lbl, std::wstring(h.label) + L":\t");
            r.Run(h.emphasize ? fromVal : val, Rfc2047(v));
            r.body += "\\par\\n";
        }
        r.body += "\\pard\\brdrb\\brdrs\\brdrw10\\brdrcf0\\sa240\\par\\n";
    }

    std::vector<EmlAtt> atts;
    int imgs = 0;
    if (pics) *pics = 0; /* exact count, not the -1 "unknown" sentinel */
    const RStyle bodyStyle = [&] { RStyle st; st.size = 22; st.sa = 60; return st; }();
    MimeWalk(hdrs, body, bn, 0, [&](const std::string& h, const u8* b, size_t n,
                                    const std::string& dispo) {
        const std::string ctype = MimeHdr(h, "Content-Type");
        const std::string cte = MimeHdr(h, "Content-Transfer-Encoding");
        std::string raw;
        if (_strnicmp(cte.c_str(), "base64", 6) == 0) raw = B64(b, n);
        else if (_strnicmp(cte.c_str(), "quoted-printable", 16) == 0) raw = QP(b, n);
        else raw.assign((const char*)b, std::min<size_t>(n, (size_t)(2u << 20)));

        /* an attachment-marked part is listed whatever its type is */
        if (dispo.find("attachment") != std::string::npos) {
            std::wstring fn = Rfc2047(MimeParam(dispo, "filename"));
            if (fn.empty()) fn = Rfc2047(MimeParam(ctype, "name"));
            if (atts.size() < 64) {
                EmlAtt a;
                a.name = fn.empty() ? std::wstring(L"attachment") : fn;
                a.size = raw.size();
                a.type = ctype;
                atts.push_back(std::move(a));
            }
            return;
        }
        if (_strnicmp(ctype.c_str(), "image/", 6) == 0 && imgs < 12) {
            r.Picture(std::move(raw), 0, 0);
            ++imgs;
            if (pics) ++*pics;
            r.body += "\\par\\n";
            return;
        }
        if (_strnicmp(ctype.c_str(), "message/rfc822", 14) == 0) {
            /* nested message: surface its subject, not its raw bytes */
            size_t nh = n;
            for (size_t i2 = 0; i2 + 1 < n; ++i2) {
                if (b[i2] != '\n') continue;
                if (b[i2 + 1] == '\n') { nh = i2 + 2; break; }
                if (b[i2 + 1] == '\r' && i2 + 2 < n && b[i2 + 2] == '\n') { nh = i2 + 3; break; }
            }
            std::string nhdrs((const char*)b, std::min(nh, n));
            const std::wstring sub = Rfc2047(MimeHdr(nhdrs, "Subject"));
            r.Para(lbl);
            r.Run(lbl, L"\x21B3 ");
            r.Run(lbl, sub);
            r.body += "\\par\\n";
            return;
        }
        const bool isHtml = _strnicmp(ctype.c_str(), "text/html", 9) == 0;
        const bool isText = ctype.empty() || _strnicmp(ctype.c_str(), "text/", 5) == 0;
        if (!isHtml && !isText) {
            /* anything else: list as an attachment */
            std::wstring fn = Rfc2047(MimeParam(MimeHdr(h, "Content-Disposition"), "filename"));
            if (fn.empty()) fn = Rfc2047(MimeParam(ctype, "name"));
            if (atts.size() < 64) {
                EmlAtt a;
                a.name = fn.empty() ? std::wstring(L"attachment") : fn;
                a.size = raw.size();
                a.type = ctype;
                atts.push_back(std::move(a));
            }
            return;
        }
        std::wstring w;
        if (isHtml) {
            if (!memchr(raw.data(), '<', std::min<size_t>(raw.size(), 4096))) return;
            HtmlText(raw, w, 1u << 20);
        } else {
            const std::string cset = MimeParam(ctype, "charset");
            if (cset.empty() || _stricmp(cset.c_str(), "utf-8") == 0 ||
                _stricmp(cset.c_str(), "utf8") == 0 || _stricmp(cset.c_str(), "us-ascii") == 0)
                DecodeNl(w, raw.data(), raw.size());
            else
                for (size_t i2 = 0; i2 < raw.size(); ++i2) {
                    const u8 c = raw[i2];
                    if (c == '\r') continue;
                    if (c == '\n') { w += L'\n'; continue; }
                    RtfByte(w, c);
                }
            if (w.size() > (1u << 20)) w.resize(1u << 20);
        }
        if (w.empty()) return;
        r.Para(bodyStyle);
        r.Run(bodyStyle, w); /* embedded \n -> \line (RtfOut::Esc) */
        r.body += "\\par\\n";
    });

    /* attachments: Outlook-style section under the body */
    if (!atts.empty()) {
        r.body += "\\pard\\sa80\\par\\n";
        RStyle attHdr; attHdr.b = 1; attHdr.size = 20; attHdr.color = 0x5B5B5B; attHdr.sb = 120;
        r.Para(attHdr);
        {
            wchar_t title[64];
            swprintf(title, 64, L"Attachments (%d)", (int)atts.size());
            r.Run(attHdr, title);
        }
        r.body += "\\par\\n";
        r.body += "\\trowd\\trgaph108 ";
        long right = 0;
        for (int k = 0; k < 3; ++k) {
            r.body += "\\clbrdrt\\brdrs\\brdrw10\\clbrdrl\\brdrs\\brdrw10\\clbrdrb\\brdrs\\brdrw10\\clbrdrr\\brdrs\\brdrw10 ";
            right += k == 0 ? 5200 : k == 1 ? 1800 : 3300;
            r.Num("\\cellx", right);
        }
        r.body += "\\pard\\intbl\\row\\pard\n";
        for (const EmlAtt& a : atts) {
            std::wstring sizeW;
            HumanSize(a.size, sizeW);
            r.body += "\\pard\\intbl ";
            r.Esc(r.body, a.name);
            r.body += "\\cell ";
            r.Esc(r.body, sizeW);
            r.body += "\\cell ";
            r.Esc(r.body, std::wstring(a.type.begin(), a.type.end()));
            r.body += "\\cell\\row\\pard\n";
        }
        r.body += "\\pard\\sa120\n";
    }
    rtf = r.Finish();
    return true;
}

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
        if (doc == DOC_XPS) {
            int n = -1;
            if (!z.Open() || !XpsRtf(z, rtf, pageTw, marTw, &n)) return false;
            if (pages) *pages = n;
            return true;
        }
        if (doc == DOC_EPUB) {
            int p = 0;
            if (!z.Open() || !EpubRtf(z, rtf, pageTw, marTw, &p)) return false;
            if (pics) *pics = p;
            return true;
        }
        if (doc == DOC_EML) return EmlRtf(read, ctx, size, rtf, pageTw, marTw, pics);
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
        if (doc == DOC_ODT || doc == DOC_ODP) /* flat .fodt / .fodp */
            return OdtRtf(std::string(), d, nullptr, rtf, pageTw, marTw, doc == DOC_ODP);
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
        } else if (kind == OOX_RTF || kind == OOX_EML || kind == OOX_TAR ||
                   kind == OOX_ISO || kind == OOX_CHM) {
            /* raw formats with no container (or listings over their own layout) */
            ok = kind == OOX_RTF ? RtfText(read, ctx, size, maxChars, out)
               : kind == OOX_EML ? EmlText(read, ctx, size, maxChars, out)
               : kind == OOX_TAR ? TarList(read, ctx, size, maxChars, out)
               : kind == OOX_ISO ? IsoList(read, ctx, size, maxChars, out)
               : ChmList(read, ctx, size, maxChars, out);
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

/* central-directory index -> OoxZipEntry list (shared by all three entries
   entry points; names decode as UTF-8 or fall back to CP1252 bytes) */
static void AppendZipEntries(const Zip& z, std::vector<OoxZipEntry>& out)
{
    out.reserve(out.size() + z.idx.size());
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
}

bool OoxZipEntries(OoxRead read, void* ctx, unsigned long long size,
                   std::vector<OoxZipEntry>& out)
{
    try {
        Zip z;
        z.read = read; z.ctx = ctx; z.size = size;
        z.withName = false; /* listings never look members up by name */
        if (!z.Open()) return false;
        AppendZipEntries(z, out);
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
        AppendZipEntries(*z, out);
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
        AppendZipEntries(z, out);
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
        const u32 maxRows = (u32)MAX_ROWS, maxCols = (u32)MAX_COLS;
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
