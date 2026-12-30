/* Small RTF writer shared by the DOC, PPT and PPTX converters. */
#pragma once
#include <string>
#include <vector>
#include <cstdio>

/* set by the app (GDI+/WIC): re-encode any picture as a modest JPEG */
typedef bool (*OfficeShrinkFn)(const unsigned char*, size_t, std::string&);
inline OfficeShrinkFn g_officeShrink = nullptr;

struct OfficeRtf {
    std::string body;
    std::vector<unsigned> colors;          /* 0x00BBGGRR */
    std::vector<std::wstring> fonts;
    size_t imageBytes = 0;
    static constexpr size_t BODY_CAP = 24u << 20;

    bool Full() const { return body.size() >= BODY_CAP; }
    void Cmd(const char* c) { body += c; }
    void Num(const char* c, long v) { body += c; body += std::to_string(v); body += ' '; }
    int Color(unsigned bgr)
    {
        for (size_t i = 0; i < colors.size(); ++i) if (colors[i] == bgr) return (int)i + 1;
        if (colors.size() >= 250) return 0;
        colors.push_back(bgr);
        return (int)colors.size();
    }
    static void Esc(std::string& o, wchar_t c)
    {
        if (c == L'\\' || c == L'{' || c == L'}') { o += '\\'; o += (char)c; }
        else if (c == L'\t') o += "\\tab ";
        else if (c >= 32 && c < 127) o += (char)c;
        else if (c >= 127) {
            unsigned long u = (unsigned long)c;
            auto put = [&](unsigned v) { o += "\\u"; o += std::to_string((short)v); o += '?'; };
            if (u > 0xFFFF) { u -= 0x10000; put(0xD800 + (u >> 10)); put(0xDC00 + (u & 0x3FF)); }
            else put((unsigned)u);
        }
    }
    void Text(wchar_t c) { if (!Full()) Esc(body, c); }

    /* PNG and JPEG only: what RichEdit can show. Other formats (EMF, WMF, BMP,
       GIF, TIFF, …) are re-encoded via g_officeShrink before we reach here. */
    static bool ImageSize(const unsigned char* p, size_t n, unsigned& w, unsigned& h, bool& png)
    {
        if (n > 24 && p[0] == 0x89 && p[1] == 'P' && p[2] == 'N' && p[3] == 'G') {
            png = true;
            w = (unsigned)p[16] << 24 | p[17] << 16 | p[18] << 8 | p[19];
            h = (unsigned)p[20] << 24 | p[21] << 16 | p[22] << 8 | p[23];
            return w && h;
        }
        if (n < 4 || p[0] != 0xFF || p[1] != 0xD8) return false;
        png = false;
        for (size_t i = 2; i + 9 < n; ) {
            if (p[i] != 0xFF) { ++i; continue; }
            const unsigned m = p[i + 1];
            if (m == 0xFF) { ++i; continue; }
            if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
                h = p[i + 5] << 8 | p[i + 6]; w = p[i + 7] << 8 | p[i + 8];
                return w && h;
            }
            i += 2 + ((unsigned)p[i + 2] << 8 | p[i + 3]);
        }
        return false;
    }
    /* True when the buffer is already a PNG or JPEG RichEdit can embed. */
    static bool IsPngOrJpeg(const unsigned char* p, size_t n)
    {
        if (n > 8 && p[0] == 0x89 && p[1] == 'P' && p[2] == 'N' && p[3] == 'G') return true;
        return n > 3 && p[0] == 0xFF && p[1] == 0xD8;
    }
    /* goal size in twips; 0 = from the pixels. Shrunk to fit maxW.
       Always re-encode non-PNG/JPEG (EMF/WMF/BMP common in PPT) so images
       actually appear in the continuous slide view. */
    bool Picture(const unsigned char* p, size_t n, long wTw, long hTw, long maxW)
    {
        unsigned pw = 0, ph = 0; bool png = false;
        std::string shrunk, bmpWrap;
        /* Raw DIB (BI_* header first): legacy Office blips store it WITHOUT a
           BMP file header — wrap one so GDI+/WIC can decode the bitmap. */
        if (!IsPngOrJpeg(p, n) && n > 44) {
            auto rd32 = [&](size_t at) {
                return (unsigned)p[at] | (unsigned)p[at + 1] << 8
                     | (unsigned)p[at + 2] << 16 | (unsigned)p[at + 3] << 24;
            };
            const unsigned bi = rd32(0);
            const long wD = (long)(int)rd32(4), hD = (long)(int)rd32(8);
            const unsigned planes = (unsigned)p[12] | (unsigned)p[13] << 8;
            const unsigned bits = (unsigned)p[14] | (unsigned)p[15] << 8;
            const unsigned comp = rd32(16);
            const unsigned clrUsed = rd32(32);
            if ((bi == 40 || bi == 52 || bi == 56 || bi == 64 || bi == 108 || bi == 124)
                && wD > 0 && wD <= 20000 && hD != 0 && hD > -20000 && hD < 20000
                && planes == 1
                && (bits == 1 || bits == 4 || bits == 8 || bits == 16 || bits == 24 || bits == 32)
                && (comp == 0 || comp == 3)) {
                unsigned clr = clrUsed;
                if (!clr && bits <= 8) clr = 1u << bits;
                const unsigned offBits = 14u + bi + clr * 4u;
                if (offBits < n) {
                    bmpWrap.reserve(14 + n);
                    bmpWrap += 'B'; bmpWrap += 'M';
                    const unsigned fs = (unsigned)(14 + n);
                    for (int i = 0; i < 4; ++i) bmpWrap += (char)(fs >> (8 * i));
                    for (int i = 0; i < 4; ++i) bmpWrap += '\0';
                    for (int i = 0; i < 4; ++i) bmpWrap += (char)(offBits >> (8 * i));
                    bmpWrap.append((const char*)p, n);
                    p = (const unsigned char*)bmpWrap.data();
                    n = bmpWrap.size();
                }
            }
        }
        /* Re-encode when: not PNG/JPEG, larger than 600 KiB, or size unknown. */
        if (!Full() && g_officeShrink && n && n <= (32u << 20) &&
            (!IsPngOrJpeg(p, n) || n > (600u << 10) || !ImageSize(p, n, pw, ph, png))) {
            if (g_officeShrink(p, n, shrunk)) {
                p = (const unsigned char*)shrunk.data();
                n = shrunk.size();
                pw = ph = 0; png = false; /* force re-measure after shrink */
            }
        }
        /* Soft caps: 6 MiB per image, 16 MiB total pictures in one RTF. */
        if (Full() || n > (6u << 20) || imageBytes + n > (16u << 20) ||
            !ImageSize(p, n, pw, ph, png) || pw > 20000 || ph > 20000) return false;
        if (wTw <= 0 || hTw <= 0 || wTw > 100000 || hTw > 100000) { wTw = (long)pw * 15; hTw = (long)ph * 15; }
        if (wTw > maxW) { hTw = (long)((long long)hTw * maxW / wTw); wTw = maxW; }
        imageBytes += n;
        body += png ? "{\\pict\\pngblip" : "{\\pict\\jpegblip";
        Num("\\picw", pw); Num("\\pich", ph); Num("\\picwgoal", wTw); Num("\\pichgoal", hTw);
        /* 256-entry nibble-pair table: two stores per byte, no shifts/masks in the hot loop. */
        static char hx2[256][2];
        static bool hxInit = false;
        if (!hxInit) {
            static const char dig[] = "0123456789abcdef";
            for (int v = 0; v < 256; ++v) {
                hx2[v][0] = dig[v >> 4];
                hx2[v][1] = dig[v & 15];
            }
            hxInit = true;
        }
        const size_t at = body.size();
        body.resize(at + n * 2);
        char* dst = &body[at];
        for (size_t i = 0; i < n; ++i) {
            const char* h = hx2[p[i]];
            dst[i * 2]     = h[0];
            dst[i * 2 + 1] = h[1];
        }
        body += '}';
        return true;
    }
    std::string Finish() const
    {
        std::string o = "{\\rtf1\\ansi\\ansicpg1252\\deff0\\uc1{\\fonttbl{\\f0 Calibri;}";
        for (size_t i = 0; i < fonts.size(); ++i) {
            o += "{\\f" + std::to_string(i + 1) + " ";
            for (wchar_t c : fonts[i]) if (c != L';') Esc(o, c);
            o += ";}";
        }
        o += "}{\\colortbl;";
        for (unsigned c : colors)
            o += "\\red" + std::to_string(c & 255) + "\\green" + std::to_string((c >> 8) & 255) +
                 "\\blue" + std::to_string((c >> 16) & 255) + ";";
        o += "}";
        /* one exact reservation: the body (hex pictures included) is the bulk */
        o.reserve(o.size() + body.size() + 8);
        o += body;
        o += "}";
        return o;
    }
};
