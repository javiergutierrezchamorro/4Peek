/*
 * 4PeekCfb.cpp — legacy Office text extraction (Peekie approach: never start
 * Office). OLE2 compound file reader shared by three formats:
 *   .ppt/.pps — PowerPoint 97 record tree: TextChars/TextBytes atoms.
 *   .xls/.xlt — Excel BIFF workbook: SST strings, RK/NUMBER/LABEL cells,
 *               XF/FORMAT date detection -> the same Excel grid as XLSX.
 *   .msg      — Outlook message: subject, sender, delivery time, body.
 * Same OoxRead callback as the ZIP reader; self-contained, no Windows API.
 */
#include "4PeekOoxml.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <wchar.h>
#include <vector>
#include <algorithm>

namespace {

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int  u32;

static u32 R16(const u8* p) { return p[0] | p[1] << 8; }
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
    else if (c >= 0x20 || c == 0) o += (wchar_t)c;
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
        return read(ctx, ((unsigned long long)s + 1) * sec, dst, sec);
    }

    /* FAT chain into a byte buffer, exactly "bytes" long (rounded to sectors) */
    bool Chain(u32 start, unsigned long long bytes, std::vector<u8>& out) const
    {
        out.clear();
        if (bytes && (start == 0xFFFFFFFEu || start == 0xFFFFFFFFu)) return false;
        u32 s = start;
        for (u32 guard = 0; out.size() < bytes; ++guard) {
            if (guard > (1u << 20)) return false; /* FAT loop / absurd length */
            const size_t at = out.size();
            out.resize(at + sec);
            if (!ReadSec(s, &out[at])) return false;
            if (s >= fat.size()) return false;
            s = fat[s];
            if (s == 0xFFFFFFFEu) break;
        }
        out.resize(std::min<size_t>(out.size(), (size_t)bytes));
        return true;
    }

    bool ChainAll(u32 start, std::vector<u8>& out) const /* until ENDOFCHAIN */
    {
        out.clear();
        if (start == 0xFFFFFFFEu || start == 0xFFFFFFFFu) return true;
        u32 s = start;
        for (u32 guard = 0;; ++guard) {
            if (guard > (1u << 20)) return false;
            const size_t at = out.size();
            out.resize(at + sec);
            if (!ReadSec(s, &out[at])) return false;
            if (s >= fat.size()) return false;
            s = fat[s];
            if (s == 0xFFFFFFFEu) break;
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

        for (int i = 0; i < 109 && fat.size() / (sec / 4) < cFat; ++i) {
            const u32 s = R32(h + 0x4C + 4 * i);
            if (s == 0xFFFFFFFFu) break;
            fat.resize(fat.size() + sec / 4);
            if (!ReadSec(s, &fat[fat.size() - sec / 4])) return false;
        }
        while (difStart != 0xFFFFFFFEu && difStart != 0xFFFFFFFFu && cDif--) {
            std::vector<u8> d(sec);
            if (!ReadSec(difStart, d.data())) return false;
            for (u32 i = 0; i + 4 <= sec - 4u; i += 4) {
                const u32 s = R32(d.data() + i);
                if (s == 0xFFFFFFFFu || s == 0xFFFFFFFEu) continue;
                fat.resize(fat.size() + sec / 4);
                if (!ReadSec(s, &fat[fat.size() - sec / 4])) return false;
            }
            difStart = R32(d.data() + sec - 4);
        }
        if (fat.empty()) return false;

        std::vector<u8> dirc;
        if (!ChainAll(dirStart, dirc) || dirc.empty()) return false;
        for (size_t i = 0; i + 128 <= dirc.size(); i += 128) {
            const u8* e = dirc.data() + i;
            Ent en;
            en.type = e[0x43];
            en.start = R32(e + 0x74);
            en.size = R64(e + 0x78);
            const u32 nl = R16(e + 0x40); /* name bytes incl. NUL */
            if (en.type && nl >= 4 && nl <= 64)
                for (u32 k = 0; k + 2 <= nl - 2; k += 2) en.name += (wchar_t)R16(e + k);
            ents.push_back(std::move(en));
        }
        if (ents.empty() || ents[0].type != 5) return false; /* root entry */
        if (ents[0].size) Chain(ents[0].start, ents[0].size, mini);
        if (cMini && miniStart != 0xFFFFFFFEu) {
            std::vector<u8> mf;
            if (Chain(miniStart, (unsigned long long)cMini * sec, mf))
                for (size_t i = 0; i + 4 <= mf.size(); i += 4) miniFat.push_back(R32(mf.data() + i));
        }
        return true;
    }

    bool Stream(const std::wstring& name, std::vector<u8>& out) const
    {
        for (const auto& e : ents)
            if (e.type == 2 && e.name == name && e.size) return ReadEnt(e, out);
        return false;
    }

    bool ReadEnt(const Ent& e, std::vector<u8>& out) const
    {
        if (e.size >= 4096) return Chain(e.start, e.size, out);
        out.clear();
        u32 s = e.start;
        for (u32 guard = 0; out.size() < e.size; ++guard) {
            if (guard > (1u << 20)) return false;
            const unsigned long long off = (unsigned long long)s * 64;
            if (s == 0xFFFFFFFEu || off + 64 > mini.size()) return false;
            const ptrdiff_t mo = (ptrdiff_t)off; /* bounded by mini.size() above */
            out.insert(out.end(), mini.begin() + mo, mini.begin() + mo + 64);
            if (s >= miniFat.size()) return false;
            s = miniFat[s];
        }
        out.resize(std::min<size_t>(out.size(), (size_t)e.size));
        return true;
    }
};

/* ---------- PowerPoint 97: record tree walk for the text atoms ---------- */

static void PptWalk(const u8* p, size_t n, size_t maxChars, std::wstring& out, bool& first)
{
    size_t i = 0;
    while (i + 8 <= n && out.size() < maxChars) {
        const u16 vi = R16(p + i);
        const u32 type = R16(p + i + 2), len = R32(p + i + 4);
        if ((unsigned long long)len > n - i - 8) break;
        const u8* body = p + i + 8;
        if ((vi & 0x000F) == 0x000F) { /* container record: recurse */
            PptWalk(body, len, maxChars, out, first);
        } else if (type == 0x0FA0 || type == 0x0FA8) { /* TextChars / TextBytes */
            std::wstring t;
            if (type == 0x0FA0)
                for (u32 k = 0; k + 2 <= len; k += 2) PutCfb(t, R16(body + k));
            else
                Cp1252(t, body, len);
            while (!t.empty() && (t.back() == L'\n' || t.back() == L' ')) t.pop_back();
            if (!AllSpace(t)) {
                if (!first) out += L'\n';
                out += t;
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
    bool U16(u16& v) { u8 a, b; if (!U8(a) || !U8(b)) return false; v = a | b << 8; return true; }
    bool U32(u32& v) { u16 a, b; if (!U16(a) || !U16(b)) return false; v = a | (u32)b << 16; return true; }
    bool Skip(size_t n) { u8 t; while (n--) if (!U8(t)) return false; return true; }
};

/* one BIFF string; newlines become spaces so lines stay whole.
   SST strings carry a 16-bit char count, LABEL/FORMAT strings an 8-bit one. */
static bool SstStr(Sst& s, std::wstring& o, bool sst16)
{
    u16 cch; u8 fl;
    if (sst16 ? !s.U16(cch) : !s.U8((u8&)cch)) return false;
    if (!s.U8(fl)) return false;
    cch &= sst16 ? 0xFFFF : 0x00FF;
    bool wide = (fl & 1) != 0;
    u16 rich = 0; u32 ext = 0;
    if (fl & 8) { if (!s.U16(rich)) return false; }
    if (fl & 4) { if (!s.U32(ext)) return false; }
    s.inChars = true;
    for (u16 k = 0; k < cch; ++k) {
        if (s.fresh) { u8 f2; if (!s.U8(f2)) return false; wide = (f2 & 1) != 0; s.fresh = false; }
        if (wide) { u16 c; if (!s.U16(c)) return false; PutCfb(o, c); }
        else { u8 c; if (!s.U8(c)) return false; PutCfb(o, c); }
    }
    s.inChars = false;
    s.fresh = false;
    return s.Skip((size_t)rich * 4 + ext);
}

/* serial day -> y/m/d (days_from_civil inverse; 1900 Excel epoch) */
static void Date(double v, std::wstring& o)
{
    wchar_t b[40];
    const long days = (long)v;
    const int mins = (int)((v - days) * 1440 + 0.5);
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

static bool IsDateFormat(const std::string& f)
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
        code.assign((const char*)p + 1, std::min<size_t>(p[0], n - 1));
        return;
    }
    if (n < 2) return;
    const u8 cch = std::min<u8>(p[0], (u8)(n - 2));
    const bool wide = (p[1] & 1) != 0;
    if (wide)
        for (u8 k = 0; k < cch && 2 + (size_t)2 * k < n; ++k)
            code += (char)(R16(p + 2 + 2 * k) & 0xFF);
    else
        code.assign((const char*)p + 2, cch);
}

static const size_t MAX_ROWS = 2000, MAX_COLS = 60;

static bool XlsGrid(const std::vector<u8>& s, OoxSheet& out)
{
    std::vector<std::wstring> sst, names;
    std::vector<int> xfmt;
    std::vector<std::pair<int, std::string>> fmts;
    bool biff8 = true, d1904 = false, inSheet = false, more = false;
    size_t named = 0;
    std::wstring curName;
    OoxGrid g;

    auto SetCell = [&](size_t rw, size_t col, const std::wstring& v) {
        if (rw >= MAX_ROWS || col >= MAX_COLS) { more = true; return; }
        if (g.size() <= rw) g.resize(rw + 1);
        auto& r = g[rw];
        if (r.size() <= col) r.resize(col + 1);
        r[col] = v;
    };
    auto NumStr = [&](double d, u32 xf) -> std::wstring {
        const int id = xf < xfmt.size() ? xfmt[xf] : 0;
        bool isDate = (id >= 14 && id <= 22) || (id >= 45 && id <= 47);
        if (!isDate)
            for (const auto& f : fmts)
                if (f.first == id) { isDate = IsDateFormat(f.second); break; }
        if (isDate && d >= 0 && d < 2958466) {
            std::wstring o;
            Date(d + (d1904 ? 1462 : 0), o);
            return o;
        }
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
            const u8 cch = std::min<u8>(p[0], (u8)(n - 1));
            Cp1252(v, p + 1, cch);
            return;
        }
        Sst one;
        one.p.emplace_back(p, n);
        SstStr(one, v, false);
    };

    size_t i = 0;
    while (i + 4 <= s.size()) {
        const u16 id = R16(s.data() + i), len = R16(s.data() + i + 2);
        if ((unsigned long long)len > s.size() - i - 4) break;
        const u8* b = s.data() + i + 4;
        switch (id) {
        case 0x0809: { /* BOF: workbook globals vs a sheet substream */
            if (len < 4) break;
            const u16 dt = R16(b + 2);
            if (dt == 0x0005) break; /* globals */
            if (out.grids.size() >= 16) { more = true; break; } /* sheet cap */
            if (inSheet) FlushSheet();
            inSheet = true;
            if (dt == 0x0010) curName = named < names.size() ? names[named] : std::wstring();
            ++named; /* charts / macro sheets also take a BOUNDSHEET slot */
            break;
        }
        case 0x000A: /* EOF */
            if (inSheet) { FlushSheet(); inSheet = false; }
            break;
        case 0x0022: /* 1904 date system */
            if (len >= 2) d1904 = R16(b) != 0;
            break;
        case 0x0085: /* BOUNDSHEET: sheet name in stream order */
            if (len >= 8) { /* lbPlyPos(4) grbit(1) st(1) cch(1) flags(1) name */
                const u8 cch = std::min<u8>(b[6], (u8)(len - 8));
                std::wstring nm;
                if (b[7] & 1) for (u8 k = 0; k < cch; ++k) nm += (wchar_t)R16(b + 8 + 2 * k);
                else Cp1252(nm, b + 8, cch);
                names.push_back(nm);
            }
            break;
        case 0x00E0: /* XF: iFormat at bytes 2-3 */
            if (len >= 4) xfmt.push_back((int)R16(b + 2));
            break;
        case 0x041E: /* FORMAT: custom number format code */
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
                sst.push_back(v);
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
            if (len >= 14) {
                double d;
                memcpy(&d, b + 6, 8);
                SetCell(R16(b), R16(b + 2), NumStr(d, R16(b + 4)));
            }
            break;
        case 0x027E: /* RK */
            if (len >= 10)
                SetCell(R16(b), R16(b + 2), NumStr(RkVal(R32(b + 6)), R16(b + 4)));
            break;
        case 0x00BD: /* MULRK */
            if (len >= 8) {
                const u16 rw = R16(b);
                int c = (int)R16(b + 2);
                for (size_t o = 4; o + 6 <= (size_t)len - 2; o += 6, ++c)
                    SetCell(rw, (size_t)c, NumStr(RkVal(R32(b + o + 2)), R16(b + o)));
            }
            break;
        case 0x0205: /* BOOLERR */
            if (len >= 8 && !b[7])
                SetCell(R16(b), R16(b + 2), b[6] ? L"TRUE" : L"FALSE");
            break;
        case 0x0006: /* FORMULA: cached constant result */
            if (len >= 14 && b[12] == 0xFF && b[13] == 0xFF && b[6] == 1)
                SetCell(R16(b), R16(b + 2), b[8] ? L"TRUE" : L"FALSE");
            break;
        case 0x0207: /* STRING: cached result of the last string formula */
            if (len >= 3) {
                std::wstring v;
                BiffStr(b, len, v);
                SetCell(R16(b), R16(b + 2), v);
            }
            break;
        }
        i += 4 + len;
    }
    if (inSheet) FlushSheet();
    return !out.grids.empty();
}

/* ---------- Outlook .msg ---------- */

/* property text stream (UTF-16 or CP1252) with \r\n collapsed to \n */
static void MsgText(std::wstring& v, const u8* s, size_t n, bool wide)
{
    auto put = [&v](u32 c) {
        if (c == '\r') return;
        if (c == '\t') { v += L"    "; return; }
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
    auto prop = [&](const char* tag) -> std::wstring {
        wchar_t nm[40];
        for (int wide = 1; wide >= 0; --wide) {
            swprintf(nm, 40, L"__substg1.0_%hs%04X", tag, wide ? 0x001F : 0x001E);
            std::vector<u8> s;
            if (!c.Stream(nm, s)) continue;
            std::wstring v;
            MsgText(v, s.data(), s.size(), wide != 0);
            while (!v.empty() && (v.back() == L'\n' || v.back() == L' ')) v.pop_back();
            if (!AllSpace(v)) return v;
        }
        return std::wstring();
    };
    auto propBin = [&](const char* tag) -> unsigned long long {
        wchar_t nm[40];
        swprintf(nm, 40, L"__substg1.0_%hs0007", tag);
        std::vector<u8> s;
        if (!c.Stream(nm, s) || s.size() < 8) return 0;
        return R64(s.data());
    };

    const std::wstring subj = prop("0037"); /* subject as the title line */
    if (!subj.empty()) {
        out += L'\x0B';
        out += L'\x01';
        out += subj;
        out += L'\x02';
        out += L'\x0C';
        out += L'\n';
        ok = true;
    }
    if (out.size() < maxChars) {
        const std::wstring from = prop("0C1A"); /* sender name */
        if (!from.empty()) { out += from; out += L'\n'; ok = true; }
    }
    if (out.size() < maxChars) {
        const unsigned long long ft = propBin("0E06"); /* delivery time */
        if (ft) {
            std::wstring d;
            FtDate(ft, d);
            out += d;
            out += L'\n';
            ok = true;
        }
    }
    if (out.size() < maxChars) {
        const std::wstring body = prop("1000");
        if (!body.empty()) {
            out += L'\n';
            out += body;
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
        if (kind < OOX_PPT || kind > OOX_MSG) return false;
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
        } else if (kind == OOX_MSG)
            ok = Msg(c, maxChars, out);
        if (!ok) return false;
        if (out.size() > maxChars) out.resize(maxChars);
        while (!out.empty() && out.front() == L'\n') out.erase(out.begin());
        while (!out.empty() && out.back() == L'\n') out.pop_back();
        if (out.empty()) out = L"\n";
        return true;
    } catch (...) { return false; } /* out of memory: let the handler try */
}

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
