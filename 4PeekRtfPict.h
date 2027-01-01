/*
 * 4PeekRtfPict.h — lifts the PNG/JPEG \pict groups out of an RTF stream.
 * Each one becomes a text mark (@@4pkN@@) so RichEdit never parses the hex nor
 * keeps (and rescales) the picture itself. Plain C++, no Windows types.
 */
#pragma once
#include <string>
#include <string_view>
#include <vector>
#include <cstdlib>

struct RtfPict { std::string data; long w = 0, h = 0; /* shown size, twips */ };

/* byte -> nibble; 0x10 = ignored (line breaks...), 0x20 = '{' '}' '\\' */
struct RtfHexTable {
    unsigned char v[256];
    constexpr RtfHexTable() : v()
    {
        for (int c = 0; c < 256; ++c) v[c] = 0x10;
        for (int c = 0; c < 10; ++c) v['0' + c] = (unsigned char)c;
        for (int c = 0; c < 6; ++c) v['a' + c] = v['A' + c] = (unsigned char)(10 + c);
        v['{'] = v['}'] = v['\\'] = 0x20;
    }
};
inline constexpr RtfHexTable kRtfHex;

/* decodes one run of hex text up to the next group or control word; `hi` is
   the pending high nibble (-1 none). Returns the index where it stopped. */
inline size_t RtfHexRun(const char* rtf, size_t i, size_t n, int& hi, std::string& data)
{
    const unsigned char* p = (const unsigned char*)rtf;
    unsigned char out[4096];
    size_t o = 0;
    while (i < n) {
        if (hi < 0 && i + 1 < n) { /* the usual case: a whole pair */
            const unsigned a = kRtfHex.v[p[i]], b = kRtfHex.v[p[i + 1]];
            if ((a | b) < 16) {
                out[o++] = (unsigned char)(a << 4 | b);
                i += 2;
                if (o == sizeof(out)) { data.append((const char*)out, o); o = 0; }
                continue;
            }
        }
        const unsigned d = kRtfHex.v[p[i]];
        if (d == 0x20) break;
        ++i;
        if (d > 15) continue;
        if (hi < 0) { hi = (int)d; continue; }
        out[o++] = (unsigned char)((unsigned)hi << 4 | d);
        hi = -1;
        if (o == sizeof(out)) { data.append((const char*)out, o); o = 0; }
    }
    data.append((const char*)out, o);
    return i;
}

/* `lean` receives the stream with marks; it stays empty when nothing was lifted */
inline void RtfLiftPictures(const char* rtf, size_t n, std::string& lean, std::vector<RtfPict>& pics)
{
    const std::string_view all(rtf, n);
    size_t done = 0, at = 0;
    while (pics.size() < 2000 && (at = all.find("{\\pict", at)) != std::string_view::npos) {
        size_t i = at + 6;
        if (i >= n || (rtf[i] >= 'a' && rtf[i] <= 'z')) { at = i; continue; } /* \picture... */
        long picw = 0, pich = 0, wg = 0, hg = 0, sx = 100, sy = 100;
        bool raster = false, bin = false;
        int depth = 1, hi = -1;
        std::string data;
        while (i < n && depth) {
            const char c = rtf[i];
            if (c == '{') { ++depth; ++i; continue; }
            if (c == '}') { --depth; ++i; continue; }
            if (c == '\\') {
                size_t k = ++i;
                while (k < n && ((rtf[k] | 32) >= 'a' && (rtf[k] | 32) <= 'z')) ++k;
                if (k == i) { ++i; continue; } /* control symbol: \{ \} \\ \* */
                const std::string_view word(rtf + i, k - i);
                long v = 0; bool neg = false;
                if (k < n && rtf[k] == '-') { neg = true; ++k; }
                while (k < n && rtf[k] >= '0' && rtf[k] <= '9') { if (v < 100000000) v = v * 10 + (rtf[k] - '0'); ++k; }
                if (neg) v = -v;
                if (k < n && rtf[k] == ' ') ++k;
                i = k;
                if (word == "bin") { bin = true; i += v > 0 ? (size_t)v : 0; }
                else if (depth != 1) continue; /* picprop, blipuid... */
                else if (word == "pngblip" || word == "jpegblip") raster = true;
                else if (word == "picw") picw = v;
                else if (word == "pich") pich = v;
                else if (word == "picwgoal") wg = v;
                else if (word == "pichgoal") hg = v;
                else if (word == "picscalex") sx = v;
                else if (word == "picscaley") sy = v;
                continue;
            }
            if (depth == 1 && raster) {
                if (data.empty()) {
                    const size_t e = all.find('}', i);
                    if (e != std::string_view::npos) data.reserve((e - i) / 2 + 1);
                }
                i = RtfHexRun(rtf, i, n, hi, data); /* c is hex or filler: advances */
                continue;
            }
            ++i;
        }
        if (depth) break; /* truncated group */
        if (!wg) wg = picw * 15; /* raster blips: \picw is in pixels */
        if (!hg) hg = pich * 15;
        if (raster && !bin && !data.empty() && wg > 0 && hg > 0 && wg < 200000 && hg < 200000 &&
            sx > 0 && sx <= 1000 && sy > 0 && sy <= 1000) {
            lean.append(rtf + done, at - done);
            {
                char mark[32];
                snprintf(mark, sizeof(mark), "@@4pk%zu@@", pics.size());
                lean += mark;
            }
            pics.push_back({ std::move(data), (long)((long long)wg * sx / 100), (long)((long long)hg * sy / 100) });
            done = i;
        }
        at = i;
    }
    if (!pics.empty()) lean.append(rtf + done, n - done);
}
