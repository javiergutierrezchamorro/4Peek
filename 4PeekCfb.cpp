/*
 * 4PeekCfb.cpp — legacy Office extraction (Peekie approach: never start Office).
 * OLE2 compound file reader shared by four formats:
 *   .doc      — Word 97-2003 FIB + CLX piece-table text extraction.
 *   .ppt/.pps — PowerPoint 97 record tree: TextChars/TextBytes atoms.
 *   .xls/.xlt — Excel BIFF5/8 workbook: SST strings, RK/NUMBER/LABEL cells,
 *               XF/FORMAT date detection -> the same Excel grid as XLSX.
 *   .msg      — Outlook message: subject, sender, delivery time, body.
 * Same OoxRead callback as the ZIP reader; self-contained, no Windows API.
 */
#include <map>
#include <algorithm>
#include <cmath>
#include <vector>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <wchar.h>
#include "4PeekRtfOut.h"
#include "4PeekOoxml.h"

namespace {

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int  u32;

static u16 R16(const u8* p) { return (u16)((u16)p[0] | (u16)((u16)p[1] << 8)); }
static u32 R32(const u8* p) { return R16(p) | R16(p + 2) << 16; }
static unsigned long long R64(const u8* p)
{
    return (unsigned long long)R32(p) | (unsigned long long)R32(p + 4) << 32;
}

/* style markers (see 4PeekOoxml.h) */
enum { F_B = 1, F_I = 2, F_U = 4, F_S = 8, F_ACC = 16 };

/* CP1252 -> UTF-16 (single-byte strings legacy formats carry) */
static void Cp1252(std::wstring& o, const u8* s, size_t n)
{
    static const unsigned short hi[32] = {
        0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
        0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
        0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
        0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178
    };
    for (size_t i = 0; i < n; ++i) {
        const u8 c = s[i];
        o += c >= 0x80 && c < 0xA0 ? hi[c - 0x80] : c;
    }
}

static bool AllSpace(const std::wstring& s)
{
    for (wchar_t c : s) if (c > L' ') return false;
    return true;
}

static void PutCfb(std::wstring& o, u32 c)
{
    if (c == '\t') { o += L"    "; return; }
    if (c == '\r' || c == '\n') o += L'\n';
    else if (c >= 0x20) o += (wchar_t)c;
    else if (c == 0) o += L' ';
    else o += L' ';
}

/* ---------- OLE2 compound file ---------- */

struct Cfb {
    OoxRead read; void* ctx; unsigned long long size;
    u32 sec = 512;
    std::vector<u32> fat, miniFat;
    std::vector<u8> mini;
    struct Ent { std::wstring name; u8 type; u32 start; unsigned long long size; };
    std::vector<Ent> ents;

    bool ReadSec(u32 s, void* dst) const
    {
        if (s == 0xFFFFFFFEu || s == 0xFFFFFFFFu) return false;
        const unsigned long long off = ((unsigned long long)s + 1) * sec;
        return off <= size && sec <= size - off && read(ctx, off, dst, sec);
    }

    /* FAT chain into a byte buffer, exactly "bytes" long (rounded to sectors) */
    bool Chain(u32 start, unsigned long long bytes, std::vector<u8>& out) const
    {
        out.clear();
        if (bytes > size || bytes > (unsigned long long)SIZE_MAX - sec) return false;
        if (!bytes) return true;
        if (start == 0xFFFFFFFEu || start == 0xFFFFFFFFu) return false;
        u32 s = start;
        const unsigned long long sectorLimit = size / sec;
        const size_t want = (size_t)bytes;
        const size_t need = (want + sec - 1) / sec; /* whole sectors */
        out.resize(need * sec);                     /* once, not per sector */
        size_t got = 0;
        while (got < need) {
            if (got >= sectorLimit || s >= fat.size()) return false; /* cycle / invalid FAT link */
            /* Office files are mostly unfragmented: read each contiguous run
               with one call instead of one seek+read per 512-byte sector. */
            size_t run = 1;
            while (got + run < need && (size_t)s + run < fat.size() && fat[s + run - 1] == s + (u32)run)
                ++run;
            const unsigned long long off = ((unsigned long long)s + 1) * sec;
            const unsigned long long len = (unsigned long long)run * sec;
            if (off > size || len > size - off || !read(ctx, off, &out[got * sec], (size_t)len))
                return false;
            got += run;
            s = fat[s + run - 1];
            if (s == 0xFFFFFFFEu) break;
            if (s == 0xFFFFFFFFu) return false;
        }
        const bool complete = got >= need;
        out.resize(std::min<size_t>(got * sec, want));
        return complete;
    }

    bool ChainAll(u32 start, std::vector<u8>& out) const /* until ENDOFCHAIN */
    {
        out.clear();
        if (start == 0xFFFFFFFEu || start == 0xFFFFFFFFu) return true;
        u32 s = start;
        const unsigned long long sectorLimit = size / sec;
        constexpr size_t MAX_DIRECTORY_BYTES = 64u << 20;
        for (unsigned long long guard = 0;; ) {
            if (guard >= sectorLimit || s >= fat.size()) return false;
            /* Same contiguous-run coalescing as Chain(): Office streams are
               mostly sequential, so one ReadFile per run beats one per sector. */
            size_t run = 1;
            while (guard + run < sectorLimit && (size_t)s + run < fat.size() &&
                   fat[s + run - 1] == s + (u32)run &&
                   out.size() + (run + 1) * sec <= MAX_DIRECTORY_BYTES)
                ++run;
            const size_t at = out.size();
            if (at > MAX_DIRECTORY_BYTES - run * sec) return false;
            out.resize(at + run * sec);
            const unsigned long long off = ((unsigned long long)s + 1) * sec;
            const unsigned long long len = (unsigned long long)run * sec;
            if (off > size || len > size - off || !read(ctx, off, &out[at], (size_t)len))
                return false;
            guard += run;
            s = fat[s + run - 1];
            if (s == 0xFFFFFFFEu) break;
            if (s == 0xFFFFFFFFu) return false;
        }
        return true;
    }

    bool Open()
    {
        u8 h[512];
        if (size < 512 || !read(ctx, 0, h, 512)) return false;
        if (memcmp(h, "\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1", 8)) return false;
        const u16 sh = R16(h + 0x1E);
        if (sh != 9 && sh != 12) return false;
        sec = 1u << sh;
        if (R16(h + 0x20) != 6) return false; /* mini sector is 64 B */
        const u32 cFat = R32(h + 0x2C), dirStart = R32(h + 0x30);
        const u32 miniStart = R32(h + 0x3C), cMini = R32(h + 0x40);
        u32 difStart = R32(h + 0x44), cDif = R32(h + 0x48);
        const unsigned long long fileSectors = size / sec;
        /* The FAT itself is an attacker-controlled allocation. 64 MiB is far
           beyond normal Office files while keeping 32-bit builds predictable. */
        const u32 maxFatSectors = (64u << 20) / sec;
        if (!cFat || cFat > fileSectors || cFat > maxFatSectors ||
            cDif > fileSectors || cMini > fileSectors || cMini > ((16u << 20) / sec)) return false;

        auto addFatSector = [&](u32 sid) -> bool {
            if (fat.size() / (sec / 4) >= cFat) return true;
            if (sid == 0xFFFFFFFEu || sid == 0xFFFFFFFFu) return false;
            const size_t at = fat.size();
            fat.resize(at + sec / 4);
            return ReadSec(sid, &fat[at]);
        };
        for (int i = 0; i < 109 && fat.size() / (sec / 4) < cFat; ++i) {
            const u32 sid = R32(h + 0x4C + 4 * i);
            if (sid == 0xFFFFFFFFu) break;
            if (!addFatSector(sid)) return false;
        }
        for (u32 difIndex = 0; difIndex < cDif &&
             difStart != 0xFFFFFFFEu && difStart != 0xFFFFFFFFu; ++difIndex) {
            if (difIndex >= fileSectors) return false;
            std::vector<u8> d(sec);
            if (!ReadSec(difStart, d.data())) return false;
            for (u32 i = 0; i + 4 <= sec - 4u && fat.size() / (sec / 4) < cFat; i += 4) {
                const u32 sid = R32(d.data() + i);
                if (sid == 0xFFFFFFFFu) continue;
                if (!addFatSector(sid)) return false;
            }
            difStart = R32(d.data() + sec - 4);
        }
        if (cDif && difStart != 0xFFFFFFFEu && difStart != 0xFFFFFFFFu) return false;
        if (fat.size() / (sec / 4) != cFat) return false;

        std::vector<u8> dirc;
        if (!ChainAll(dirStart, dirc) || dirc.empty()) return false;
        for (size_t i = 0; i + 128 <= dirc.size(); i += 128) {
            const u8* e = dirc.data() + i;
            Ent en;
            /* Directory Object Type is byte 0x42; 0x43 is the colour flag.
               Reading the latter made every root entry look like a stream and
               prevented all legacy DOC/XLS/PPT/MSG files from opening. */
            en.type = e[0x42];
            en.start = R32(e + 0x74);
            en.size = R64(e + 0x78);
            const u32 nl = R16(e + 0x40); /* name bytes incl. NUL */
            if (en.type && nl >= 4 && nl <= 64)
                for (u32 k = 0; k + 2 <= nl - 2; k += 2) en.name += (wchar_t)R16(e + k);
            ents.push_back(std::move(en));
        }
        if (ents.empty() || ents[0].type != 5) return false; /* root entry */
        if (ents[0].size > (128ull << 20)) return false;
        if (ents[0].size && !Chain(ents[0].start, ents[0].size, mini)) return false;
        if (cMini) {
            if (miniStart == 0xFFFFFFFEu || miniStart == 0xFFFFFFFFu) return false;
            std::vector<u8> mf;
            if (!Chain(miniStart, (unsigned long long)cMini * sec, mf)) return false;
            miniFat.reserve(mf.size() / 4);
            for (size_t i = 0; i + 4 <= mf.size(); i += 4) miniFat.push_back(R32(mf.data() + i));
        }
        return true;
    }

    bool Stream(const std::wstring& name, std::vector<u8>& out,
                size_t maxBytes = 128u << 20) const
    {
        for (const auto& e : ents)
            if (e.type == 2 && e.name == name && e.size) return ReadEnt(e, out, maxBytes);
        return false;
    }

    bool ReadEnt(const Ent& e, std::vector<u8>& out,
                 size_t maxBytes = 128u << 20) const
    {
        out.clear();
        if (e.size > (unsigned long long)SIZE_MAX || !maxBytes) return false;
        const size_t want = (size_t)std::min<unsigned long long>(e.size, maxBytes);
        if (!want) return false;
        if (e.size >= 4096) return Chain(e.start, want, out);
        u32 s = e.start;
        out.reserve(out.size() + want); /* 2M+ single inserts copied the whole
                                           buffer on every capacity doubling */
        for (u32 guard = 0; out.size() < want; ++guard) {
            if (guard >= ((1u << 21) + 1u) || s >= miniFat.size()) return false;
            const unsigned long long off = (unsigned long long)s * 64;
            if (s == 0xFFFFFFFEu || s == 0xFFFFFFFFu || off + 64 > mini.size()) return false;
            const ptrdiff_t mo = (ptrdiff_t)off; /* bounded by mini.size() above */
            out.insert(out.end(), mini.begin() + mo, mini.begin() + mo + 64);
            s = miniFat[s];
        }
        out.resize(std::min<size_t>(out.size(), want));
        return true;
    }
};

/* ---------- Word 97-2003 binary DOC: FIB + CLX piece table ---------- */

static bool WordDocText(const Cfb& c, size_t maxChars, std::wstring& out)
{
    std::vector<u8> word, table;
    if (!c.Stream(L"WordDocument", word) || word.size() < 64) return false;
    {
        const u16 sig = R16(word.data());
        /* 0xA5EC = Word 97+, 0xA5DC = Word 6/95 (piece table often still BIFF-like) */
        if (sig != 0xA5EC && sig != 0xA5DC) return false;
    }
    const u16 flags = R16(word.data() + 10);
    if (flags & 0x0100u) return false; /* fEncrypted */
    if (flags & 0x8000u) return false; /* fObfuscated */
    const std::wstring tableName = (flags & 0x0200u) ? L"1Table" : L"0Table";
    if (!c.Stream(tableName, table, 32u << 20)) return false;

    /* FibRgW, FibRgLw and FibRgFcLcb are length-prefixed. The CLX pair is
       entry 33 in FibRgFcLcb97; calculate it from the actual FIB counts. */
    size_t pos = 32;
    if (pos + 2 > word.size()) return false;
    const u16 csw = R16(word.data() + pos); pos += 2;
    if ((size_t)csw > (word.size() - pos) / 2) return false;
    pos += (size_t)csw * 2;
    if (pos + 2 > word.size()) return false;
    const u16 cslw = R16(word.data() + pos); pos += 2;
    if ((size_t)cslw > (word.size() - pos) / 4) return false;
    pos += (size_t)cslw * 4;
    if (pos + 2 > word.size()) return false;
    const u16 cbRgFcLcb = R16(word.data() + pos); pos += 2;
    if (cbRgFcLcb <= 33 || (size_t)cbRgFcLcb > (word.size() - pos) / 8) return false;
    const u32 fcClx = R32(word.data() + pos + 33u * 8u);
    const u32 lcbClx = R32(word.data() + pos + 33u * 8u + 4);
    if (!lcbClx || lcbClx > table.size() || fcClx > table.size() - lcbClx) return false;

    size_t clx = fcClx;
    const size_t clxEnd = clx + lcbClx;
    while (clx < clxEnd && table[clx] == 0x01) { /* Prc: type + u16 length + grpprl */
        if (clxEnd - clx < 3) return false;
        const u16 cb = R16(table.data() + clx + 1);
        if ((size_t)cb > clxEnd - clx - 3) return false;
        clx += 3u + cb;
    }
    if (clxEnd - clx < 5 || table[clx] != 0x02) return false; /* Pcdt */
    const u32 plcLen = R32(table.data() + clx + 1);
    clx += 5;
    if (plcLen < 16 || plcLen > clxEnd - clx || ((plcLen - 4) % 12) != 0) return false;
    const size_t pieces = (plcLen - 4) / 12;
    if (!pieces || pieces > 1000000) return false;
    const u8* plc = table.data() + clx;
    const size_t pcdBase = (pieces + 1) * 4;
    out.reserve(std::min<size_t>(maxChars, 1u << 20));
    for (size_t i = 0; i < pieces && out.size() < maxChars; ++i) {
        const u32 cp0 = R32(plc + i * 4);
        const u32 cp1 = R32(plc + (i + 1) * 4);
        if (cp1 < cp0) return false;
        const size_t chars = (size_t)(cp1 - cp0);
        const u8* pcd = plc + pcdBase + i * 8;
        const u32 fcRaw = R32(pcd + 2);
        const bool compressed = (fcRaw & 0x40000000u) != 0;
        const u32 fc = fcRaw & 0x3FFFFFFFu;
        const unsigned long long byteOff = compressed ? (unsigned long long)(fc / 2u) : fc;
        const size_t take = std::min(chars, maxChars - out.size());
        const unsigned long long bytes = (unsigned long long)take * (compressed ? 1ull : 2ull);
        if (byteOff > word.size() || bytes > word.size() - byteOff) return false;
        const u8* src = word.data() + (size_t)byteOff;
        if (compressed) Cp1252(out, src, take);
        else for (size_t k = 0; k < take; ++k) PutCfb(out, R16(src + k * 2));
        if (out.size() >= maxChars) break;
    }
    { /* scan once: erase(begin()) memmoves the whole capped buffer per char
         (the quadratic trim TrimOuterLf already fixed in 4PeekOoxml.cpp) */
        size_t first = 0;
        const size_t n = out.size();
        while (first < n && (out[first] == L'\n' || out[first] == L' ')) ++first;
        if (first) out.erase(0, first);
    }
    while (!out.empty() && (out.back() == L'\n' || out.back() == L' ')) out.pop_back();
    return !out.empty();
}

/* ---------- PowerPoint 97: record tree walk for the text atoms ---------- */

static void PptWalk(const u8* p, size_t n, size_t maxChars, std::wstring& out, bool& first, unsigned depth = 0)
{
    if (!p || depth > 64 || out.size() >= maxChars) return;
    size_t i = 0;
    while (i + 8 <= n && out.size() < maxChars) {
        const u16 vi = R16(p + i);
        const u32 type = R16(p + i + 2), len = R32(p + i + 4);
        if ((unsigned long long)len > n - i - 8) break;
        const u8* body = p + i + 8;
        if ((vi & 0x000F) == 0x000F) { /* container record: recurse */
            PptWalk(body, len, maxChars, out, first, depth + 1);
        } else if (type == 0x0FA0 || type == 0x0FA8 || type == 0x0FD9) {
            /* TextCharsAtom / TextBytesAtom / CString (often UTF-16) */
            std::wstring t;
            const size_t remaining = maxChars - out.size();
            const bool wide = (type == 0x0FA0) || (type == 0x0FD9 && (len % 2) == 0);
            const size_t take = std::min<size_t>(len, remaining * (wide ? 2u : 1u));
            if (wide)
                for (size_t k = 0; k + 2 <= take; k += 2) PutCfb(t, R16(body + k));
            else
                Cp1252(t, body, take);
            while (!t.empty() && (t.back() == L'\n' || t.back() == L' ')) t.pop_back();
            if (!AllSpace(t)) {
                if (!first && out.size() < maxChars) out += L'\n';
                const size_t room = maxChars - out.size();
                out.append(t, 0, std::min(room, t.size()));
                first = false;
            }
        }
        i += 8 + len;
    }
}

/* ---------- Excel BIFF: shared strings (SST) with CONTINUE records ---------- */

struct Sst {
    std::vector<std::pair<const u8*, size_t>> p; /* SST body + CONTINUE bodies */
    size_t ci = 0, co = 0;
    bool fresh = false;   /* just crossed into a new part */
    bool inChars = false; /* boundary flags byte only applies to char data */

    bool U8(u8& v) {
        for (;;) {
            if (ci >= p.size()) return false;
            if (co >= p[ci].second) {
                ++ci; co = 0;
                fresh = inChars;
                continue;
            }
            v = p[ci].first[co++];
            return true;
        }
    }
    bool U16(u16& v) { u8 a, b; if (!U8(a) || !U8(b)) return false; v = (u16)((u16)a | (u16)((u16)b << 8)); return true; }
    bool U32(u32& v) { u16 a, b; if (!U16(a) || !U16(b)) return false; v = a | (u32)b << 16; return true; }
    /* part-wise: a crafted 4 GB rich/ext tail must not walk one U8 call per
       byte through every CONTINUE part */
    bool Skip(size_t n) {
        while (n) {
            if (ci >= p.size()) return false;
            if (co >= p[ci].second) { ++ci; co = 0; fresh = inChars; continue; }
            const size_t step = std::min(n, p[ci].second - co);
            co += step;
            n -= step;
        }
        return true;
    }
};

/* one BIFF string; newlines become spaces so lines stay whole.
   SST strings carry a 16-bit char count, LABEL/FORMAT strings an 8-bit one. */
static bool SstStr(Sst& s, std::wstring& o, bool sst16)
{
    u16 cch = 0; u8 fl = 0;
    if (sst16) {
        if (!s.U16(cch)) return false;
    } else {
        u8 count = 0;
        if (!s.U8(count)) return false;
        cch = count;
    }
    if (!s.U8(fl)) return false;
    cch &= sst16 ? 0xFFFF : 0x00FF;
    bool wide = (fl & 1) != 0;
    u16 rich = 0; u32 ext = 0;
    if (fl & 8) { if (!s.U16(rich)) return false; }
    if (fl & 4) { if (!s.U32(ext)) return false; }
    s.inChars = true;
    u16 first = 0;
    const size_t need = (size_t)cch * (wide ? 2u : 1u);
    if (!s.fresh && s.ci < s.p.size() && need <= s.p[s.ci].second - s.co) {
        const u8* src = s.p[s.ci].first + s.co;
        o.reserve(o.size() + cch);
        if (wide) for (u16 k = 0; k < cch; ++k) PutCfb(o, R16(src + k * 2u));
        else      for (u16 k = 0; k < cch; ++k) PutCfb(o, src[k]);
        s.co += need;
        first = cch;
    }
    for (u16 k = first; k < cch; ++k) {
        if (s.fresh) { u8 f2; if (!s.U8(f2)) return false; wide = (f2 & 1) != 0; s.fresh = false; }
        if (wide) { u16 c; if (!s.U16(c)) return false; PutCfb(o, c); }
        else { u8 c; if (!s.U8(c)) return false; PutCfb(o, c); }
    }
    s.inChars = false;
    s.fresh = false;
    const unsigned long long tail = (unsigned long long)rich * 4ull + ext;
    if (tail > SIZE_MAX) return false;
    return s.Skip((size_t)tail);
}

/* serial day -> y/m/d (days_from_civil inverse; 1900 Excel epoch) */
static void Date(double v, std::wstring& o)
{
    wchar_t b[40];
    const long days = (long)v;
    const int mins = (int)((v - (double)days) * 1440.0 + 0.5);
    if (days > 0) {
        /* Excel preserves the fictitious 1900-02-29. Shift serials 1..59
           forward once when translating to the Gregorian calendar. */
        const long serial = days < 60 ? days + 1 : days;
        const long a = serial - 25569 + 719468;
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

/* RK cell value: bit0 = /100; bit1 set = 30-bit int, clear = IEEE double top */
static double RkVal(u32 rk)
{
    double d;
    if (rk & 0x02)
        d = (double)((int)rk >> 2);
    else {
        const unsigned long long t = (unsigned long long)(rk & 0xFFFFFFFCu) << 32;
        memcpy(&d, &t, 8);
    }
    if (rk & 0x01) d /= 100.0;
    return d;
}

/* FORMAT record string -> code (BIFF8: cch + flags; BIFF5: cch + raw) */
static void SstStr2Code(const u8* p, size_t n, std::string& code, bool biff8)
{
    if (!biff8) {
        if (!n) return;
        const size_t count = std::min<size_t>(p[0], n - 1);
        code.assign((const char*)p + 1, count);
        return;
    }
    /* BIFF8 FORMAT stores XLUnicodeString: cch is a WORD, followed by
       grbit and then the characters. The old byte-count parser treated the
       high byte of cch as grbit and shifted every format string by one. */
    if (n < 3) return;
    const size_t count = std::min<size_t>(R16(p), (p[2] & 1) ? (n - 3) / 2 : n - 3);
    const bool wide = (p[2] & 1) != 0;
    if (wide) {
        code.reserve(count);
        for (size_t k = 0; k < count; ++k) {
            const u16 ch = R16(p + 3 + k * 2);
            code += ch <= 0x7Fu ? (char)ch : '?';
        }
    } else {
        code.assign((const char*)p + 3, count);
    }
}

static const size_t MAX_ROWS = 2000, MAX_COLS = 60;

static bool XlsGrid(const std::vector<u8>& s, OoxSheet& out)
{
    std::vector<std::wstring> sst, names;
    std::vector<int> xfmt;
    std::vector<std::pair<int, std::string>> fmts;
    bool biff8 = true, d1904 = false, inSheet = false, more = false;
    size_t named = 0;
    size_t formulaRow = 0, formulaCol = 0;
    bool formulaStringPending = false;
    std::wstring curName;
    OoxGrid g;

    auto SetCell = [&](size_t rw, size_t col, const std::wstring& v) {
        if (rw >= MAX_ROWS || col >= MAX_COLS) { more = true; return; }
        if (g.size() <= rw) g.resize(rw + 1);
        auto& r = g[rw];
        if (r.size() <= col) r.resize(col + 1);
        r[col] = v;
    };
    /* FALSE (and flags truncation) for cells past the grid caps, so big sheets
       don't pay for formatting values that are thrown away */
    auto Fits = [&](size_t rw, size_t col) {
        if (rw < MAX_ROWS && col < MAX_COLS) return true;
        more = true;
        return false;
    };
    /* per-XF date verdicts: XF + FORMAT records precede the first sheet's
       cells in the globals substream, so the memo is settled once a cell
       first asks (the XLSX reader keeps the same per-XF vector) */
    std::vector<signed char> xfDate;
    auto NumStr = [&](double d, u32 xf) -> std::wstring {
        if (xf >= xfDate.size())
            xfDate.resize(std::max(xfmt.size(), (size_t)xf + 1), -1);
        signed char& m = xfDate[xf];
        if (m < 0) {
            const int id = xf < xfmt.size() ? xfmt[xf] : 0;
            bool isDate = (id >= 14 && id <= 22) || (id >= 45 && id <= 47);
            if (!isDate)
                for (const auto& f : fmts)
                    if (f.first == id) { isDate = IsDateFormat(f.second); break; }
            m = isDate ? 1 : 0;
        }
        const bool isDate = m != 0;
        if (isDate && d >= 0 && d < 2958466) {
            std::wstring o;
            Date(d + (d1904 ? 1462 : 0), o);
            return o;
        }
        /* integers are the common case and need no printf */
        if (d > -1e10 && d < 1e10 && d != 0.0 && d == (double)(long long)d)
            return std::to_wstring((long long)d);
        wchar_t b[40];
        swprintf(b, 40, L"%.10g", d);
        return b;
    };
    auto FlushSheet = [&]() {
        OoxSheetAdd(out, curName, g, more);
        g.clear(); more = false;
    };
    auto BiffStr = [&](const u8* p, size_t n, std::wstring& v) {
        if (!biff8) { /* BIFF5: cch byte + raw bytes */
            if (!n) return;
            /* length in size_t: a u8 cast truncated record bodies > 255 */
            const size_t cch = std::min<size_t>(p[0], n - 1);
            Cp1252(v, p + 1, cch);
            return;
        }
        Sst one;
        one.p.emplace_back(p, n);
        SstStr(one, v, true);
    };

    size_t i = 0;
    while (i + 4 <= s.size()) {
        const u16 id = R16(s.data() + i), len = R16(s.data() + i + 2);
        if ((unsigned long long)len > s.size() - i - 4) break;
        const u8* b = s.data() + i + 4;
        if (id != 0x0207 && id != 0x0006) formulaStringPending = false;
        switch (id) {
        case 0x0809: { /* BOF: workbook globals vs a sheet substream */
            if (len < 4) break;
            biff8 = R16(b) >= 0x0600;
            const u16 dt = R16(b + 2);
            if (dt == 0x0005) break; /* globals */
            if (inSheet) FlushSheet();
            inSheet = dt == 0x0010; /* only worksheet substreams form grids */
            curName.clear();
            if (inSheet && named < names.size()) curName = names[named];
            ++named; /* chart / macro sheets also consume a BOUNDSHEET slot */
            if (out.names.size() >= 16) { more = true; inSheet = false; }
            formulaStringPending = false;
            break;
        }
        case 0x000A: /* EOF */
            if (inSheet) { FlushSheet(); inSheet = false; }
            break;
        case 0x0022: /* 1904 date system */
            if (len >= 2) d1904 = R16(b) != 0;
            break;
        case 0x0085: /* BOUNDSHEET: sheet name in stream order */
            if (len >= (biff8 ? 8u : 7u)) {
                const size_t nameAt = biff8 ? 8u : 7u;
                const bool wide = biff8 && (b[7] & 1) != 0;
                const size_t avail = (size_t)len - nameAt;
                const size_t cch = std::min<size_t>(b[6], wide ? avail / 2 : avail);
                std::wstring nm;
                if (wide) for (size_t k = 0; k < cch; ++k) nm += (wchar_t)R16(b + nameAt + 2 * k);
                else Cp1252(nm, b + nameAt, cch);
                names.push_back(nm);
            }
            break;
        case 0x00E0: /* XF: iFormat at bytes 2-3 */
            if (len >= 4) xfmt.push_back((int)R16(b + 2));
            break;
        case 0x041E: /* FORMAT: custom number format code */
        case 0x001E: /* older BIFF versions */
            if (len >= 3) {
                std::string code;
                SstStr2Code(b + 2, len - 2, code, biff8);
                fmts.emplace_back((int)R16(b), code);
            }
            break;
        case 0x00FC: { /* SST (+ CONTINUE records that split strings) */
            if (len < 8) break;
            Sst ss;
            ss.p.emplace_back(b, len);
            size_t j = i + 4 + len;
            while (j + 4 <= s.size() && R16(s.data() + j) == 0x003C) {
                const u16 len2 = R16(s.data() + j + 2);
                if ((unsigned long long)len2 > s.size() - j - 4) break;
                ss.p.emplace_back(s.data() + j + 4, len2);
                j += 4 + len2;
            }
            const u32 cst = R32(ss.p[0].first + 4);
            ss.ci = 0; ss.co = 8;
            for (u32 k = 0; k < cst && ss.ci < ss.p.size(); ++k) {
                std::wstring v;
                if (!SstStr(ss, v, true)) break;
                sst.push_back(std::move(v));
            }
            i = j; /* past the CONTINUE records too */
            continue;
        }
        case 0x00FD: /* LABELSST */
            if (len >= 10) {
                const size_t isst = R32(b + 6);
                SetCell(R16(b), R16(b + 2), isst < sst.size() ? sst[isst] : std::wstring());
            }
            break;
        case 0x0204: /* LABEL */
            if (len >= 7) {
                std::wstring v;
                BiffStr(b + 6, len - 6, v);
                SetCell(R16(b), R16(b + 2), v);
            }
            break;
        case 0x0203: /* NUMBER */
            if (len >= 14 && Fits(R16(b), R16(b + 2))) {
                double d;
                memcpy(&d, b + 6, 8);
                SetCell(R16(b), R16(b + 2), NumStr(d, R16(b + 4)));
            }
            break;
        case 0x027E: /* RK */
            if (len >= 10 && Fits(R16(b), R16(b + 2)))
                SetCell(R16(b), R16(b + 2), NumStr(RkVal(R32(b + 6)), R16(b + 4)));
            break;
        case 0x00BD: /* MULRK */
            if (len >= 8) {
                const u16 rw = R16(b);
                int c = (int)R16(b + 2);
                for (size_t o = 4; o + 6 <= (size_t)len - 2; o += 6, ++c)
                    if (Fits(rw, (size_t)c)) SetCell(rw, (size_t)c, NumStr(RkVal(R32(b + o + 2)), R16(b + o)));
            }
            break;
        case 0x0205: /* BOOLERR */
            if (len >= 8 && !b[7])
                SetCell(R16(b), R16(b + 2), b[6] ? L"TRUE" : L"FALSE");
            break;
        case 0x0006: /* FORMULA: cached numeric / special result */
            formulaStringPending = false;
            if (len >= 14) {
                const size_t rw = R16(b), col = R16(b + 2);
                if (b[6] == 0xFF && b[7] == 0xFF) {
                    switch (b[8]) { /* special cached result type */
                    case 0: formulaRow = rw; formulaCol = col; formulaStringPending = true; break; /* next STRING */
                    case 1: SetCell(rw, col, b[9] ? L"TRUE" : L"FALSE"); break;
                    case 2: SetCell(rw, col, L"#VALUE!"); break;
                    case 3: SetCell(rw, col, L""); break;
                    }
                } else if (Fits(rw, col)) {
                    double value = 0;
                    memcpy(&value, b + 6, sizeof(value));
                    SetCell(rw, col, NumStr(value, R16(b + 4)));
                }
            }
            break;
        case 0x0207: /* STRING: XLUnicodeRichExtendedString for the preceding formula */
            if (formulaStringPending && len >= (biff8 ? 2u : 1u)) {
                std::wstring v;
                if (biff8) {
                    Sst one;
                    one.p.emplace_back(b, len);
                    SstStr(one, v, true); /* STRING uses a 16-bit character count */
                } else BiffStr(b, len, v);
                SetCell(formulaRow, formulaCol, v);
                formulaStringPending = false;
            }
            break;
        }
        i += 4 + len;
    }
    if (inSheet) FlushSheet();
    return !out.names.empty();
}

/* ---------- Outlook .msg ---------- */

/* property text stream (UTF-16 or CP1252) with \r\n collapsed to \n */
static void MsgText(std::wstring& v, const u8* s, size_t n, bool wide, size_t maxChars)
{
    auto put = [&v, maxChars](u32 c) {
        if (v.size() >= maxChars || c == '\r') return;
        if (c == '\t') {
            const size_t add = std::min<size_t>(4, maxChars - v.size());
            v.append(add, L' '); return;
        }
        if (c < 0x20 && c != '\n') c = ' ';
        v += (wchar_t)c;
    };
    if (wide)
        for (size_t i = 0; i + 2 <= n; i += 2) put(R16(s + i));
    else
        for (size_t i = 0; i < n; ++i) put(s[i]);
}

/* FILETIME (100 ns since 1601) -> dd/mm/yyyy hh:mm */
static void FtDate(unsigned long long t, std::wstring& o)
{
    const unsigned long long secs = t / 10000000ull;
    /* FILETIME outside years 1601..9999 is malformed; long is 32-bit on Win32. */
    if (secs > 253402300799ull) return;
    const long days = (long)(secs / 86400ull) - 134774; /* -> 1970 epoch */
    const int mins = (int)(secs % 86400ull) / 60;
    const long a = days + 719468;
    const long era = a / 146097, doe = a - era * 146097;
    const long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const long mp = (5 * doy + 2) / 153;
    wchar_t b[40];
    swprintf(b, 40, L"%02d/%02d/%04d %02d:%02d",
             (int)(doy - (153 * mp + 2) / 5 + 1), (int)(mp < 10 ? mp + 3 : mp - 9),
             (int)(yoe + era * 400 + (mp < 10 ? 0 : 1)), mins / 60, mins % 60);
    o += b;
}

static bool Msg(const Cfb& c, size_t maxChars, std::wstring& out)
{
    bool ok = false;
    auto prop = [&](const char* tag, size_t charCap) -> std::wstring {
        wchar_t nm[40];
        const size_t byteCap = charCap > (SIZE_MAX - 2) / 2 ? SIZE_MAX : charCap * 2 + 2;
        for (int wide = 1; wide >= 0; --wide) {
            swprintf(nm, 40, L"__substg1.0_%hs%04X", tag, wide ? 0x001F : 0x001E);
            std::vector<u8> s;
            if (!c.Stream(nm, s, byteCap)) continue;
            std::wstring v;
            MsgText(v, s.data(), s.size(), wide != 0, charCap);
            while (!v.empty() && (v.back() == L'\n' || v.back() == L' ')) v.pop_back();
            if (!AllSpace(v)) return v;
        }
        return std::wstring();
    };
    auto propBin = [&](const char* tag) -> unsigned long long {
        wchar_t nm[40];
        /* PidTagMessageDeliveryTime is PT_SYSTIME (0x0040), not PT_APPTIME:
           the 0007 suffix matched no stream and the line never showed */
        swprintf(nm, 40, L"__substg1.0_%hs0040", tag);
        std::vector<u8> s;
        if (!c.Stream(nm, s) || s.size() < 8) return 0;
        return R64(s.data());
    };

    const std::wstring subj = prop("0037", maxChars); /* subject as the title line */
    auto append = [&](const std::wstring& value, size_t reserveTail) {
        if (out.size() >= maxChars || reserveTail >= maxChars - out.size()) return;
        out.append(value, 0, std::min(value.size(), maxChars - out.size() - reserveTail));
    };
    auto line = [&](const wchar_t* label, const std::wstring& value) {
        if (value.empty() || out.size() >= maxChars) return;
        append(label, value.size() + 2);
        append(value, 1);
        append(std::wstring(1, L'\n'), 0);
        ok = true;
    };
    if (!subj.empty()) {
        append(std::wstring(1, L'\x0B'), 1);
        append(std::wstring(1, L'\x01'), 1);
        append(subj, 3);
        append(std::wstring(1, L'\x02'), 2);
        append(std::wstring(1, L'\x0C'), 1);
        append(std::wstring(1, L'\n'), 0);
        ok = true;
    }
    /* Outlook reading-pane field order */
    line(L"From:\t", prop("0C1A", maxChars));
    line(L"To:\t", prop("0E04", maxChars));
    line(L"Cc:\t", prop("0E03", maxChars));
    if (out.size() < maxChars) {
        const unsigned long long ft = propBin("0E06");
        if (ft) {
            std::wstring d;
            FtDate(ft, d);
            line(L"Sent:\t", d);
        }
    }
    if (out.size() < maxChars) {
        const std::wstring body = prop("1000", maxChars - out.size());
        if (!body.empty()) {
            append(std::wstring(1, L'\n'), body.size());
            append(body, 0);
            ok = true;
        }
    }
    return ok;
}

} /* namespace */

bool CfbToText(OoxRead read, void* ctx, unsigned long long size,
               OoxKind kind, size_t maxChars, std::wstring& out)
{
    try {
        if (kind != OOX_PPT && kind != OOX_MSG && kind != OOX_DOC) return false;
        Cfb c;
        c.read = read; c.ctx = ctx; c.size = size;
        if (!c.Open()) return false;
        bool ok = false;
        std::vector<u8> s;
        if (kind == OOX_PPT) {
            if (c.Stream(L"PowerPoint Document", s)) {
                bool first = true;
                PptWalk(s.data(), s.size(), maxChars, out, first);
                ok = !out.empty();
            }
        } else if (kind == OOX_DOC)
            ok = WordDocText(c, maxChars, out);
        else if (kind == OOX_MSG)
            ok = Msg(c, maxChars, out);
        if (!ok) return false;
        if (out.size() > maxChars) out.resize(maxChars);
        { /* scan once: erase(begin()) is quadratic on the capped buffer */
            size_t first = 0;
            const size_t n = out.size();
            while (first < n && out[first] == L'\n') ++first;
            if (first) out.erase(0, first);
        }
        while (!out.empty() && out.back() == L'\n') out.pop_back();
        if (out.empty()) out = L"\n";
        return true;
    } catch (...) { return false; } /* out of memory: let the handler try */
}

#include "4PeekOffice97.inl"

/* Excel workbook -> cell grid (the viewer paints it like a real sheet) */
bool CfbSheetToGrid(OoxRead read, void* ctx, unsigned long long size,
                    OoxKind kind, OoxSheet& out)
{
    try {
        if (kind != OOX_XLS) return false;
        Cfb c;
        c.read = read; c.ctx = ctx; c.size = size;
        if (!c.Open()) return false;
        std::vector<u8> sb;
        if (!c.Stream(L"Workbook", sb) && !c.Stream(L"Book", sb)) return false;
        return XlsGrid(sb, out);
    } catch (...) { return false; }
}
