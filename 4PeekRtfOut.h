/* Small RTF writer shared by the DOC, PPT and PPTX converters. */
#pragma once
#include <string>
#include <vector>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <thread>
#include <charconv>
#if defined(_M_X64) || defined(_M_IX86)
#  include <emmintrin.h> /* SSE2: baseline on x64 and modern x86 */
#elif defined(_M_ARM64)
#  include <arm_neon.h>
#endif

/* set by the app (GDI+/WIC): re-encode any picture as a modest JPEG */
/* re-encodes a picture so that its long edge is at most maxEdge pixels */
typedef bool (*OfficeShrinkFn)(const unsigned char*, size_t, unsigned maxEdge, std::string&);
inline OfficeShrinkFn g_officeShrink = nullptr;

/* pixels worth keeping for a picture shown at wTw x hTw twips.
   1.0x the 96-dpi shown size (twips/15): RichEdit rescales every picture on
   every repaint, so a 1.5x buffer multiplied the scroll cost of image-heavy
   decks by ~2.25 without visible benefit at 100%. */
inline unsigned PictureEdge(long wTw, long hTw)
{
    const long px = (wTw > hTw ? wTw : hTw) / 15;
    return px <= 0 || px > 1280 ? 1280u : px < 480 ? 480u : (unsigned)px;
}

/* 256-entry nibble-pair table: two stores per byte, no shifts/masks in the
   hex hot loop. constexpr, so the worker threads that run OfficeRtf::Emit and
   RtfOut::Emit share one immutable table (the lazy-initialized statics used
   to be three mutable copies shared without synchronization). */
struct HexPairTab { char c[256][2]; };
inline constexpr HexPairTab kHexPairs = [] {
    HexPairTab t = {};
    constexpr char dig[] = "0123456789abcdef";
    for (int v = 0; v < 256; ++v) {
        t.c[v][0] = dig[v >> 4];
        t.c[v][1] = dig[v & 15];
    }
    return t;
}();

/* One number emitter shared by both RTF writers (OfficeRtf::NumTo and
   RtfOut::Num/Para used to std::to_string a heap temporary per call —
   thousands per document for \\fs/\\li/\\cf values). */
inline void RtfNum(std::string& o, const char* cmd, long v)
{
    char b[24]; /* to_chars: no format string parsed per \\fs / \\cf / \\u */
    o += cmd;
    o.append(b, std::to_chars(b, b + sizeof(b), v).ptr);
}

/* Append decimal without a command prefix (font indices, bare page numbers). */
inline void RtfDec(std::string& o, long v)
{
    char b[24];
    o.append(b, std::to_chars(b, b + sizeof(b), v).ptr);
}

/* Hex-encode picture bytes into dst (caller reserved 2*n). SIMD on the bulk
   path: every embedded \\pict pays this cost, and a single JPEG in a slide
   deck is already hundreds of KB of source → megabytes of hex ASCII.

   x86/x64: SSE2 (baseline on x64 and all modern x86).
   ARM64:   NEON.
   else:    scalar kHexPairs ×4 unroll.

   Nibble→ASCII without a gather: v + '0' + (v > 9 ? 39 : 0) for lowercase. */
inline void RtfAppendHex(char* dst, const unsigned char* p, size_t n)
{
    size_t i = 0;
#if defined(_M_X64) || defined(_M_IX86)
    /* 8 source bytes → 16 hex chars per iteration */
    for (; i + 8 <= n; i += 8, dst += 16) {
        const __m128i v = _mm_loadl_epi64((const __m128i*)(p + i));
        /* widen to 16-bit so >> 4 is per-byte-safe */
        const __m128i z = _mm_unpacklo_epi8(v, _mm_setzero_si128());
        const __m128i hi = _mm_srli_epi16(z, 4);
        const __m128i lo = _mm_and_si128(z, _mm_set1_epi16(0x000F));
        const __m128i nine = _mm_set1_epi16(9);
        const __m128i zeroCh = _mm_set1_epi16('0');
        const __m128i adj = _mm_set1_epi16(39); /* 'a' - '0' - 10 */
        auto nib = [&](__m128i x) {
            const __m128i gt = _mm_cmpgt_epi16(x, nine);
            return _mm_add_epi16(_mm_add_epi16(x, zeroCh), _mm_and_si128(gt, adj));
        };
        const __m128i ah = nib(hi), al = nib(lo);
        /* interleave hi/lo of each byte: (h0,l0,h1,l1,...) */
        const __m128i a = _mm_unpacklo_epi16(ah, al);
        const __m128i b = _mm_unpackhi_epi16(ah, al);
        _mm_storeu_si128((__m128i*)dst, _mm_packus_epi16(a, b));
    }
#elif defined(_M_ARM64)
    for (; i + 8 <= n; i += 8, dst += 16) {
        const uint8x8_t v = vld1_u8(p + i);
        const uint8x8_t hi = vshr_n_u8(v, 4);
        const uint8x8_t lo = vand_u8(v, vdup_n_u8(0x0F));
        auto nib = [](uint8x8_t x) {
            const uint8x8_t gt = vcgt_u8(x, vdup_n_u8(9));
            /* '0' + nibble + (nibble>9 ? 39 : 0) */
            uint8x8_t r = vadd_u8(x, vdup_n_u8('0'));
            return vadd_u8(r, vand_u8(gt, vdup_n_u8(39)));
        };
        const uint8x8_t ah = nib(hi), al = nib(lo);
        /* zip: h0,l0,h1,l1,... */
        const uint8x8x2_t z = vzip_u8(ah, al);
        vst1_u8((uint8_t*)dst, z.val[0]);
        vst1_u8((uint8_t*)dst + 8, z.val[1]);
    }
#endif
    for (; i + 4 <= n; i += 4, dst += 8) {
        const char* h0 = kHexPairs.c[p[i]];
        const char* h1 = kHexPairs.c[p[i + 1]];
        const char* h2 = kHexPairs.c[p[i + 2]];
        const char* h3 = kHexPairs.c[p[i + 3]];
        dst[0] = h0[0]; dst[1] = h0[1];
        dst[2] = h1[0]; dst[3] = h1[1];
        dst[4] = h2[0]; dst[5] = h2[1];
        dst[6] = h3[0]; dst[7] = h3[1];
    }
    for (; i < n; ++i) {
        const char* h = kHexPairs.c[p[i]];
        *dst++ = h[0];
        *dst++ = h[1];
    }
}

/* Unicode text escape shared by both writers: braces, tab, ASCII, and
   \\uNNNN? with fixed-buffer formatting (and surrogate pairs for astral
   chars). Rich.inl's Esc adds \\line for '\\n' before delegating here. */
inline void RtfEsc(std::string& o, wchar_t c)
{
    if (c == L'\\' || c == L'{' || c == L'}') { o += '\\'; o += (char)c; }
    else if (c == L'\t') o += "\\tab ";
    else if (c >= 32 && c < 127) o += (char)c;
    else if (c >= 127) {
        unsigned long u = (unsigned long)c;
        auto put = [&](unsigned v) {
            char b[16] = { '\\', 'u' };
            char* end = std::to_chars(b + 2, b + sizeof(b) - 1, (int)(short)v).ptr;
            *end++ = '?';
            o.append(b, end);
        };
        if (u > 0xFFFF) { u -= 0x10000; put(0xD800 + (u >> 10)); put(0xDC00 + (u & 0x3FF)); }
        else put((unsigned)u);
    }
}

/* Pictures to re-encode are collected while the document is parsed and then
   converted together on up to 4 threads; a picture repeated on many slides
   (logo, background) is converted once. In the RTF body each one is a
   \x01<n>\x01 mark until Finish() (Esc() never emits control characters). */
struct PicJobs {
    struct Job { std::string src, out; unsigned edge; unsigned long long hash; bool ok; };
    std::vector<Job> jobs;
    size_t bytes = 0;
    static constexpr size_t BYTES_CAP = 96u << 20; /* sources held at once */

    /* The dedup scan used to memcmp every prior job: a deck with 200
       five-megabyte pictures walked tens of GB before the conversion even
       started. One FNV-1a pass (1–2 GB/s) buckets candidates; memcmp only
       runs on hash+size matches, so worst case stays near one byte pass. */
    static unsigned long long SrcHash(const unsigned char* p, size_t n)
    {
        /* 8 bytes per step: only buckets candidates, memcmp confirms */
        unsigned long long h = 1469598103934665603ull;
        size_t i = 0;
        for (; i + 8 <= n; i += 8) {
            unsigned long long v;
            memcpy(&v, p + i, 8);
            h ^= v; h *= 1099511628211ull; h ^= h >> 29;
        }
        for (; i < n; ++i) { h ^= p[i]; h *= 1099511628211ull; }
        return h;
    }

    /* job index, or -1 when the caller must convert it itself */
    int Add(const unsigned char* p, size_t n, unsigned edge)
    {
        const unsigned long long h = SrcHash(p, n);
        for (size_t i = 0; i < jobs.size(); ++i)
            if (jobs[i].edge == edge && jobs[i].hash == h &&
                jobs[i].src.size() == n && !memcmp(jobs[i].src.data(), p, n))
                return (int)i;
        if (jobs.size() >= 2000 || bytes + n > BYTES_CAP) return -1;
        jobs.push_back({ std::string((const char*)p, n), std::string(), edge, h, false });
        bytes += n;
        return (int)jobs.size() - 1;
    }
    void Run()
    {
        std::atomic<size_t> next{ 0 };
        auto work = [&] {
            for (size_t i; (i = next.fetch_add(1)) < jobs.size(); ) {
                Job& j = jobs[i];
                try {
                    j.ok = g_officeShrink &&
                        g_officeShrink((const unsigned char*)j.src.data(), j.src.size(), j.edge, j.out);
                } catch (...) { j.ok = false; }
            }
        };
        unsigned n = std::thread::hardware_concurrency();
        if (n > 4) n = 4;
        std::vector<std::thread> pool;
        pool.reserve(4);
        try {
            for (unsigned i = 1; i < n && i < jobs.size(); ++i) pool.emplace_back(work);
        } catch (...) { } /* fewer threads: this one takes the rest */
        work();
        for (auto& t : pool) t.join();
    }
    static void Mark(std::string& body, size_t ref)
    {
        body += '\x01';
        RtfDec(body, (long)ref);
        body += '\x01';
    }
    /* append body to o, calling emit(ref) at each mark */
    template <class F> static void Splice(std::string& o, const std::string& body, F emit)
    {
        size_t done = 0, at;
        while ((at = body.find('\x01', done)) != std::string::npos) {
            const size_t end = body.find('\x01', at + 1);
            if (end == std::string::npos) break;
            o.append(body, done, at - done);
            emit((size_t)strtoul(body.c_str() + at + 1, nullptr, 10));
            done = end + 1;
        }
        o.append(body, done, std::string::npos);
    }
};

struct OfficeRtf {
    struct Ref { int job; long w, h, maxW; };
    PicJobs pj;
    std::vector<Ref> refs;
    int* picCount = nullptr; /* reduced for pictures that fail in Finish() */
    std::string body;
    std::vector<unsigned> colors;          /* 0x00BBGGRR */
    std::vector<std::wstring> fonts;
    size_t imageBytes = 0;
    static constexpr size_t BODY_CAP = 24u << 20;

    bool Full() const { return body.size() >= BODY_CAP; }
    void Cmd(const char* c) { body += c; }
    void Num(const char* c, long v) { RtfNum(body, c, v); body += ' '; }
    int Color(unsigned bgr)
    {
        for (size_t i = 0; i < colors.size(); ++i) if (colors[i] == bgr) return (int)i + 1;
        if (colors.size() >= 250) return 0;
        colors.push_back(bgr);
        return (int)colors.size();
    }
    static void Esc(std::string& o, wchar_t c)
    {
        RtfEsc(o, c); /* shared with RtfOut (Rich.inl): one unicode path */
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
        /* RichEdit rescales a picture on every repaint, so keep it close to the
           shown size (1.5 x the 96 dpi pixels). Also re-encode when: not
           PNG/JPEG, larger than 600 KiB, or size unknown. */
        const long shownTw = wTw > 0 && wTw < maxW ? wTw : maxW;
        const unsigned edge = PictureEdge(shownTw, hTw > 0 && wTw > 0 ? (long)((long long)hTw * shownTw / wTw) : 0);
        if (!Full() && g_officeShrink && n && n <= (32u << 20) &&
            (!IsPngOrJpeg(p, n) || n > (600u << 10) || !ImageSize(p, n, pw, ph, png)
             /* a light file is decoded at screen size by the view itself:
                re-encoding it here only delayed the first paint */
             || ((pw > edge || ph > edge) &&
                 (n > (200u << 10) || (unsigned long long)pw * ph > 4000000)))) {
            const int job = pj.Add(p, n, edge);
            if (job >= 0) {
                PicJobs::Mark(body, refs.size());
                refs.push_back({ job, wTw, hTw, maxW });
                return true;
            }
            /* queue full: convert inline. If even that fails, try half the
               edge before handing RichEdit the original blip — it rescales
               whatever it gets on every repaint, and a 20-megapixel source
               is what made scroll crawl on image-heavy decks. */
            if (!g_officeShrink(p, n, edge, shrunk) && edge > 480)
                g_officeShrink(p, n, edge / 2, shrunk);
            if (!shrunk.empty()) {
                p = (const unsigned char*)shrunk.data();
                n = shrunk.size();
                pw = ph = 0; png = false; /* force re-measure after shrink */
            }
        }
        return Emit(body, p, n, wTw, hTw, maxW);
    }
    bool Emit(std::string& o, const unsigned char* p, size_t n, long wTw, long hTw, long maxW)
    {
        unsigned pw = 0, ph = 0; bool png = false;
        /* Soft caps: 6 MiB per image, 16 MiB total, and at most ~10 MP in a
           picture that slipped through unshrunk (msftedit keeps it as a DIB
           and rescales it on every repaint; 10 MP is already a 40 MiB RGBA). */
        if (n > (6u << 20) || imageBytes + n > (16u << 20) ||
            !ImageSize(p, n, pw, ph, png) || pw > 20000 || ph > 20000 ||
            (unsigned long long)pw * ph > 10ull << 20) return false;
        if (wTw <= 0 || hTw <= 0 || wTw > 100000 || hTw > 100000) { wTw = (long)pw * 15; hTw = (long)ph * 15; }
        if (wTw > maxW) { hTw = (long)((long long)hTw * maxW / wTw); wTw = maxW; }
        imageBytes += n;
        o += png ? "{\\pict\\pngblip" : "{\\pict\\jpegblip";
        NumTo(o, "\\picw", pw); NumTo(o, "\\pich", ph); NumTo(o, "\\picwgoal", wTw); NumTo(o, "\\pichgoal", hTw);
        const size_t at = o.size();
        o.resize(at + n * 2);
        RtfAppendHex(&o[at], p, n);
        o += '}';
        return true;
    }
    static void NumTo(std::string& o, const char* c, long v) { RtfNum(o, c, v); o += ' '; }
    std::string Finish()
    {
        pj.Run();
        std::string o = "{\\rtf1\\ansi\\ansicpg1252\\deff0\\uc1{\\fonttbl{\\f0 Calibri;}";
        for (size_t i = 0; i < fonts.size(); ++i) {
            o += "{\\f"; RtfDec(o, (long)i + 1); o += ' ';
            for (wchar_t c : fonts[i]) if (c != L';') Esc(o, c);
            o += ";}";
        }
        o += "}{\\colortbl;";
        for (unsigned c : colors) {
            RtfNum(o, "\\red", (long)(c & 255));
            RtfNum(o, "\\green", (long)((c >> 8) & 255));
            RtfNum(o, "\\blue", (long)((c >> 16) & 255));
            o += ';';
        }
        o += "}";
        /* one exact reservation: the body (hex pictures included) is the bulk */
        o.reserve(o.size() + body.size() + 8);
        PicJobs::Splice(o, body, [&](size_t k) {
            if (k >= refs.size()) return;
            const Ref& f = refs[k];
            const PicJobs::Job& j = pj.jobs[(size_t)f.job];
            const std::string& img = j.ok ? j.out : j.src;
            if (!Emit(o, (const unsigned char*)img.data(), img.size(), f.w, f.h, f.maxW)) {
                o += "\\i [image]\\i0 ";
                if (picCount && *picCount > 0) --*picCount;
            }
        });
        o += "}";
        return o;
    }
};
