#include "4Peek.h"
#include "4PeekOoxml.h"
#include <shobjidl.h>
#include <wincodec.h>
#include <propsys.h>
#include <string.h>
#include <stdlib.h>

#if defined(_M_IX86) || defined(_M_X64)
#include <emmintrin.h>
#endif

/* BGRA row copy: SSE2 on x86/x64, memcpy elsewhere (WIC already SIMD-decodes). */
static void CopyBGRA_SSE2(BYTE* dst, INT dstStride, const BYTE* src, UINT srcStride, UINT widthBytes, UINT height)
{
    for (UINT y = 0; y < height; ++y) {
        const BYTE* s = src + (size_t)y * srcStride;
        BYTE* d = dst + (size_t)y * dstStride;
#if defined(_M_IX86) || defined(_M_X64)
        UINT x = 0;
        for (; x + 64 <= widthBytes; x += 64) {
            __m128i a = _mm_loadu_si128((const __m128i*)(s + x));
            __m128i b = _mm_loadu_si128((const __m128i*)(s + x + 16));
            __m128i c = _mm_loadu_si128((const __m128i*)(s + x + 32));
            __m128i e = _mm_loadu_si128((const __m128i*)(s + x + 48));
            _mm_storeu_si128((__m128i*)(d + x), a);
            _mm_storeu_si128((__m128i*)(d + x + 16), b);
            _mm_storeu_si128((__m128i*)(d + x + 32), c);
            _mm_storeu_si128((__m128i*)(d + x + 48), e);
        }
        for (; x + 16 <= widthBytes; x += 16)
            _mm_storeu_si128((__m128i*)(d + x), _mm_loadu_si128((const __m128i*)(s + x)));
        for (; x < widthBytes; ++x) d[x] = s[x];
#else
        memcpy(d, s, widthBytes);
#endif
    }
}

#pragma comment(lib, "windowscodecs.lib")

/* ---------- long paths ---------- */

/* \\?\ prefix for Win32 APIs when a path exceeds MAX_PATH. Shell/display
   paths stay human-readable: callers keep the original and prefix on the fly. */
BOOL ToLongPath(const WCHAR* in, WCHAR* out, size_t cch)
{
    size_t n = in ? wcslen(in) : 0;
    if (!n || n >= cch) { if (cch) out[0] = 0; return FALSE; }
    /* Already extended-length */
    if (n >= 4 && in[0] == L'\\' && in[1] == L'\\' && in[2] == L'?' && in[3] == L'\\') {
        memcpy(out, in, (n + 1) * sizeof(WCHAR));
        return TRUE;
    }
    if (n < MAX_PATH) {
        memcpy(out, in, (n + 1) * sizeof(WCHAR));
        return TRUE;
    }
    if (in[0] == L'\\' && in[1] == L'\\') {
        /* UNC \\server\share → \\?\UNC\server\share (skip leading \\) */
        if (n - 2 + 8 >= cch) { out[0] = 0; return FALSE; }
        memcpy(out, L"\\\\?\\UNC\\", 8 * sizeof(WCHAR));
        memcpy(out + 8, in + 2, (n - 1) * sizeof(WCHAR)); /* rest + NUL */
        return TRUE;
    }
    if (n + 4 >= cch) { out[0] = 0; return FALSE; }
    memcpy(out, L"\\\\?\\", 4 * sizeof(WCHAR));
    memcpy(out + 4, in, (n + 1) * sizeof(WCHAR));
    return TRUE;
}


/* ---------- WIC codec probe (once) ---------- */

static WCHAR  g_wicExt[128][16]; /* e.g. ".heic" */
static int    g_wicExtN = 0;
static INIT_ONCE g_wicOnce = INIT_ONCE_STATIC_INIT; /* UI + prefetch threads */

static void WicAddExt(const WCHAR* e)
{
    if (!e || e[0] != L'.' || g_wicExtN >= 128) return;
    for (int i = 0; i < g_wicExtN; ++i)
        if (!_wcsicmp(g_wicExt[i], e)) return;
    wcsncpy_s(g_wicExt[g_wicExtN], e, _TRUNCATE);
    ++g_wicExtN;
}

static void WicProbeCodecs()
{
    g_wicExtN = 0;

    IWICImagingFactory* fac = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&fac))) || !fac)
        return;

    IEnumUnknown* en = nullptr;
    if (SUCCEEDED(fac->CreateComponentEnumerator(WICDecoder, WICComponentEnumerateDefault, &en)) && en) {
        IUnknown* unk = nullptr;
        ULONG got = 0;
        while (en->Next(1, &unk, &got) == S_OK && got) {
            IWICBitmapDecoderInfo* info = nullptr;
            if (SUCCEEDED(unk->QueryInterface(IID_PPV_ARGS(&info))) && info) {
                UINT len = 0;
                info->GetFileExtensions(0, nullptr, &len);
                if (len > 1 && len < 2048) {
                    WCHAR* buf = (WCHAR*)HeapAlloc(GetProcessHeap(), 0, len * sizeof(WCHAR));
                    if (buf && SUCCEEDED(info->GetFileExtensions(len, buf, &len))) {
                        /* ".heic;.heif;.avif;..." */
                        WCHAR* ctx = nullptr;
                        for (WCHAR* tok = wcstok_s(buf, L";", &ctx); tok; tok = wcstok_s(nullptr, L";", &ctx))
                            WicAddExt(tok);
                    }
                    if (buf) HeapFree(GetProcessHeap(), 0, buf);
                }
                info->Release();
            }
            unk->Release();
        }
        en->Release();
    }
    fac->Release();
}

static BOOL WicKnowsExt(const WCHAR* e)
{
    if (!e || !*e) return FALSE;
    InitOnceExecuteOnce(&g_wicOnce, [](PINIT_ONCE, PVOID, PVOID*) -> BOOL {
        WicProbeCodecs();
        return TRUE;
    }, nullptr, nullptr);
    for (int i = 0; i < g_wicExtN; ++i)
        if (!_wcsicmp(g_wicExt[i], e)) return TRUE;
    return FALSE;
}

/* ---------- DetectKind ---------- */

/* Built-in GDI+ / WIC core (always available on Win10+). */
static const WCHAR* coreImg[] = {
    L".png", L".jpg", L".jpeg", L".jpe", L".jfif",
    L".bmp", L".dib", L".gif", L".ico", L".cur",
    L".tif", L".tiff",
    L".webp",                          /* often present via WebP Image Extension / Win11 */
    L".jxr", L".wdp", L".hdp",         /* JPEG XR / HD Photo — native WIC */
    L".dds",                           /* DirectDraw Surface — native WIC */
    L".emf", L".wmf",                  /* GDI+ metafile decoders */
    nullptr
};

BOOL IsImageKindPath(const WCHAR* path)
{
    const WCHAR* e = PathFindExtensionW(path);
    if (!e || !*e) return FALSE;
    for (int i = 0; coreImg[i]; ++i)
        if (!_wcsicmp(e, coreImg[i])) return TRUE;
    /* Store / optional codecs (HEIF, AVIF, RAW, …) — only if WIC lists them. */
    return WicKnowsExt(e);
}

Kind DetectKind(const WCHAR* path)
{
    const WCHAR* e = PathFindExtensionW(path);
    if (!e || !*e) return K_FALLBACK;

    if (IsImageKindPath(path))
        return K_IMAGE;

    /* Private font preview: load into this process only, never install system-wide. */
    if (!_wcsicmp(e, L".otf") || !_wcsicmp(e, L".ttf") ||
        !_wcsicmp(e, L".ttc")) return K_FONT;

    /* drawn by us: no Office / Adobe start-up (the handler stays as fallback) */
    if (!_wcsicmp(e, L".pdf")) return K_PDF;
    if (IsZipListPath(path)) return K_FOLDER; /* Explorer-like listing */
    if (OoxKindForPath(path) != OOX_NONE) return K_TEXT;

    static const WCHAR* txt[] = {
        L".txt", L".log", L".md", L".markdown", L".fb2",
        L".vue", L".svelte", L".proto", L".graphql", L".nim", L".gd", L".qml", L".ino", L".gcode", L".po",
        L".geojson", L".jsonl", L".ndjson", L".kml", L".gpx", L".xsd", L".xsl", L".wsdl", L".cue", L".sfv",
        L".md5", L".sha256", L".inf", L".rc", L".def", L".idl", L".glsl", L".hlsl", L".pro", L".pri", L".csx",
        L".json", L".xml", L".html", L".htm", L".css", L".svg",
        L".ini", L".cfg", L".conf", L".config", L".toml", L".yaml", L".yml",
        L".c", L".cc", L".cpp", L".cxx", L".h", L".hh", L".hpp", L".hxx",
        L".cs", L".py", L".pyw", L".js", L".jsx", L".ts", L".tsx", L".mjs",
        L".rs", L".go", L".java", L".kt", L".kts", L".scala",
        L".rb", L".php", L".lua", L".pl", L".pm", L".r", L".swift",
        L".sql", L".ps1", L".psm1", L".bat", L".cmd", L".sh",
        L".cmake", L".make", L".mk", L".gradle", L".groovy",
        L".vb", L".fs", L".fsx", L".m", L".mm",
        L".srt", L".vtt", L".ass", L".ssa",
        L".gitignore", L".gitattributes", L".gitmodules", L".editorconfig",
        L".dockerfile", L".env", L".properties",
        L".tex", L".bib", L".rst", L".adoc",
        /* new: data, mail and playlist formats Windows shows as plain text */
        L".nfo", L".diz", L".url", L".reg", L".vcf", L".ics",
        L".sln", L".config", L".wxs", L".pem", L".theme", L".desktop", L".contact",
        L".m3u", L".m3u8", L".pls", L".lrc",
        L".diff", L".patch",
        /* new: project and manifest files that are XML / INI variants */
        L".csproj", L".vbproj", L".fsproj", L".props", L".targets",
        L".resx", L".xaml", L".plist", L".manifest", L".htaccess",
        /* new: more source languages (highlighted when a language matches) */
        L".asm", L".inc", L".s", L".pas", L".dpr", L".lpr",
        L".f", L".for", L".f90", L".f95", L".adb", L".ads",
        L".dart", L".jl", L".zig", L".v", L".sv", L".vhd",
        L".clj", L".cljs", L".ex", L".exs", L".erl", L".hrl",
        L".coffee", L".less", L".scss", L".sass", L".pug", L".hbs", L".ejs", L".twig", L".erb",
        L".tf", L".hcl", L".nsi", L".iss",
        L".asp", L".aspx", L".jsp", L".hta", L".t",
        nullptr
    };
    for (int i = 0; txt[i]; ++i)
        if (!_wcsicmp(e, txt[i])) return K_TEXT;

    /* Anything with a registered Windows preview handler (PDF, Office, …). */
    if (HasPreviewHandler(path))
        return K_HANDLER;

    return K_FALLBACK;
}

/* ---------- WIC decode → Gdiplus::Bitmap (scaled) ---------- */

static BOOL WicLoadScaled(const WCHAR* path, Gdiplus::Bitmap** out, int maxEdge)
{
    *out = nullptr;

    IWICImagingFactory* fac = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&fac))) || !fac)
        return FALSE;

    WCHAR lp[LONG_PATH];
    ToLongPath(path, lp, LONG_PATH);
    IWICBitmapDecoder* dec = nullptr;
    HRESULT hr = fac->CreateDecoderFromFilename(lp, nullptr, GENERIC_READ,
        WICDecodeMetadataCacheOnDemand, &dec);
    if (FAILED(hr) || !dec) { fac->Release(); return FALSE; }

    IWICBitmapFrameDecode* frame = nullptr;
    if (FAILED(dec->GetFrame(0, &frame)) || !frame) {
        dec->Release(); fac->Release(); return FALSE;
    }

    UINT fw = 0, fh = 0;
    frame->GetSize(&fw, &fh);
    if (fw == 0 || fh == 0) {
        frame->Release(); dec->Release(); fac->Release(); return FALSE;
    }

    UINT dw = fw, dh = fh;
    if (maxEdge > 0 && ((int)fw > maxEdge || (int)fh > maxEdge)) {
        double s = MinVal((double)maxEdge / fw, (double)maxEdge / fh);
        dw = MaxVal(1u, (UINT)(fw * s));
        dh = MaxVal(1u, (UINT)(fh * s));
    }

    IWICBitmapSource* src = frame; /* borrowed; do not Release until end path */
    IWICBitmapScaler* scaler = nullptr;
    IWICFormatConverter* conv = nullptr;
    BOOL ok = FALSE;

    if (dw != fw || dh != fh) {
        if (SUCCEEDED(fac->CreateBitmapScaler(&scaler)) && scaler &&
            SUCCEEDED(scaler->Initialize(frame, dw, dh, WICBitmapInterpolationModeFant)))
            src = scaler;
        else {
            if (scaler) { scaler->Release(); scaler = nullptr; }
            dw = fw; dh = fh;
            src = frame;
        }
    }

    if (SUCCEEDED(fac->CreateFormatConverter(&conv)) && conv &&
        SUCCEEDED(conv->Initialize(src, GUID_WICPixelFormat32bppPBGRA,
            WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {

        const UINT stride = dw * 4;
        const UINT bufSz  = stride * dh;
        BYTE* pixels = (BYTE*)HeapAlloc(GetProcessHeap(), 0, bufSz);
        if (pixels && SUCCEEDED(conv->CopyPixels(nullptr, stride, bufSz, pixels))) {
            /* Gdiplus Bitmap that owns a copy of the pixels. */
            Gdiplus::Bitmap* bmp = new Gdiplus::Bitmap((INT)dw, (INT)dh, PixelFormat32bppPARGB);
            if (bmp && bmp->GetLastStatus() == Gdiplus::Ok) {
                Gdiplus::BitmapData bd = {};
                Gdiplus::Rect r(0, 0, (INT)dw, (INT)dh);
                if (bmp->LockBits(&r, Gdiplus::ImageLockModeWrite, PixelFormat32bppPARGB, &bd) == Gdiplus::Ok) {
                    BYTE* dst = (BYTE*)bd.Scan0;
                    CopyBGRA_SSE2(dst, bd.Stride, pixels, stride, stride, dh);
                    bmp->UnlockBits(&bd);
                    *out = bmp;
                    ok = TRUE;
                } else {
                    delete bmp;
                }
            } else {
                delete bmp;
            }
        }
        if (pixels) HeapFree(GetProcessHeap(), 0, pixels);
    }

    if (conv) conv->Release();
    if (scaler) scaler->Release();
    frame->Release();
    dec->Release();
    fac->Release();
    return ok;
}

/* GDI+ path (BMP/JPEG/PNG/GIF/TIFF/ICO/EMF/WMF/WebP on supported builds). */
static BOOL GdipLoadScaled(const WCHAR* path, Gdiplus::Bitmap** out, int maxEdge)
{
    *out = nullptr;
    GdiplusEnsure();

    WCHAR lp[LONG_PATH];
    ToLongPath(path, lp, LONG_PATH);
    Gdiplus::Bitmap* full = new Gdiplus::Bitmap(lp);
    if (!full || full->GetLastStatus() != Gdiplus::Ok) {
        delete full;
        /* Retry original spelling — GDI+ rejects \\?\ on some builds */
        if (wcscmp(lp, path) != 0) {
            full = new Gdiplus::Bitmap(path);
            if (!full || full->GetLastStatus() != Gdiplus::Ok) {
                delete full;
                return FALSE;
            }
        } else {
            return FALSE;
        }
    }

    const int fw = (int)full->GetWidth();
    const int fh = (int)full->GetHeight();
    if (fw <= 0 || fh <= 0) { delete full; return FALSE; }

    if (maxEdge <= 0 || (fw <= maxEdge && fh <= maxEdge)) {
        *out = full;
        return TRUE;
    }

    const double scale = MinVal((double)maxEdge / fw, (double)maxEdge / fh);
    const int dw = MaxVal(1, (int)(fw * scale));
    const int dh = MaxVal(1, (int)(fh * scale));

    Gdiplus::Bitmap* scaled = new Gdiplus::Bitmap(dw, dh, PixelFormat32bppPARGB);
    if (!scaled || scaled->GetLastStatus() != Gdiplus::Ok) {
        delete scaled;
        *out = full;
        return TRUE;
    }

    Gdiplus::Graphics gfx(scaled);
    gfx.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    gfx.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
    gfx.DrawImage(full, 0, 0, dw, dh);
    delete full;
    *out = scaled;
    return TRUE;
}

/* ---------- shell HBITMAP / HICON → Gdiplus::Bitmap (alpha kept) ---------- */

/* Gdiplus::Bitmap::FromHBITMAP drops the alpha channel of a 32-bpp DIB: shell
   thumbnails and ICONONLY results (exe/folder/zip icons, ICO files, transparent
   page thumbnails) come back with a black box where the transparent pixels
   are. Read the bits and build a premultiplied-ARGB bitmap instead — both the
   shell's GetImage output and icon color bitmaps are premultiplied. */
static BOOL PargbFromBits(int w, int h, const BYTE* bits, size_t stride, Gdiplus::Bitmap** out)
{
    *out = nullptr;
    GdiplusEnsure();
    Gdiplus::Bitmap* bmp = new Gdiplus::Bitmap(w, h, PixelFormat32bppPARGB);
    if (!bmp || bmp->GetLastStatus() != Gdiplus::Ok) { delete bmp; return FALSE; }
    Gdiplus::BitmapData bd = {};
    Gdiplus::Rect r(0, 0, w, h);
    if (bmp->LockBits(&r, Gdiplus::ImageLockModeWrite, PixelFormat32bppPARGB, &bd) == Gdiplus::Ok) {
        for (int y = 0; y < h; ++y)
            memcpy((BYTE*)bd.Scan0 + (size_t)y * bd.Stride, bits + (size_t)y * stride, stride);
        bmp->UnlockBits(&bd);
        *out = bmp;
        return TRUE;
    }
    delete bmp;
    return FALSE;
}

/* 32-bpp top-down copy of any HBITMAP; reports whether the source carries an
   alpha channel (bits stay untouched when it does). */
static BOOL HbitmapBits32(HBITMAP hbmp, int w, int h, BYTE* bits, size_t stride, BOOL* alpha)
{
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth       = w;
    bi.bmiHeader.biHeight      = -h; /* top-down rows */
    bi.bmiHeader.biPlanes      = 1;
    bi.bmiHeader.biBitCount    = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    HDC dc = GetDC(nullptr);
    BOOL got = GetDIBits(dc, hbmp, 0, (UINT)h, bits, &bi, DIB_RGB_COLORS) == h;
    ReleaseDC(nullptr, dc);
    if (!got) return FALSE;
    *alpha = FALSE;
    const size_t n = stride * (size_t)h;
    for (size_t i = 3; i < n; i += 4)
        if (bits[i]) { *alpha = TRUE; break; }
    return TRUE;
}

static BOOL HbitmapToBitmapPargb(HBITMAP hbmp, Gdiplus::Bitmap** out)
{
    *out = nullptr;
    BITMAP bm = {};
    if (!hbmp || !GetObjectW(hbmp, sizeof(bm), &bm)) return FALSE;
    const int w = bm.bmWidth, h = bm.bmHeight < 0 ? -bm.bmHeight : bm.bmHeight;
    if (w < 1 || h < 1 || w > 4096 || h > 4096) return FALSE;

    const size_t stride = (size_t)w * 4;
    BYTE* bits = (BYTE*)HeapAlloc(GetProcessHeap(), 0, stride * (size_t)h);
    if (!bits) return FALSE;

    BOOL alpha = FALSE;
    BOOL ok = HbitmapBits32(hbmp, w, h, bits, stride, &alpha);
    if (ok && !alpha) /* widened 24-bpp content: make it opaque, not black */
        for (size_t i = 3; i < stride * (size_t)h; i += 4) bits[i] = 0xFF;
    if (ok) ok = PargbFromBits(w, h, bits, stride, out);
    HeapFree(GetProcessHeap(), 0, bits);
    return ok;
}

/* HICON → PARGB. 32-bpp icons carry premultiplied alpha in the color bitmap;
   24/16-bpp icons encode transparency in the 1-bpp AND mask (1 = clear).
   Bitmap::FromHICON loses both, which is the black box on .ico previews. */
static BOOL HiconToBitmapPargb(HICON hico, Gdiplus::Bitmap** out)
{
    *out = nullptr;
    ICONINFO ii = {};
    if (!hico || !GetIconInfo(hico, &ii)) return FALSE;

    BOOL ok = FALSE;
    do {
        BITMAP cm = {};
        if (!ii.hbmColor || !GetObjectW(ii.hbmColor, sizeof(cm), &cm)) break;
        const int w = cm.bmWidth, h = cm.bmHeight < 0 ? -cm.bmHeight : cm.bmHeight;
        if (w < 1 || h < 1 || w > 1024 || h > 1024) break;

        const size_t stride = (size_t)w * 4;
        BYTE* bits = (BYTE*)HeapAlloc(GetProcessHeap(), 0, stride * (size_t)h);
        if (!bits) break;

        BOOL alpha = FALSE;
        ok = HbitmapBits32(ii.hbmColor, w, h, bits, stride, &alpha);
        if (ok && !alpha && ii.hbmMask) {
            const size_t mstride = (((size_t)w + 31) / 32) * 4;
            BYTE* mb = (BYTE*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, mstride * (size_t)h);
            if (mb) {
                BITMAPINFO mbi = {};
                mbi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
                mbi.bmiHeader.biWidth       = w;
                mbi.bmiHeader.biHeight      = -h;
                mbi.bmiHeader.biPlanes      = 1;
                mbi.bmiHeader.biBitCount    = 1;
                mbi.bmiHeader.biCompression = BI_RGB;
                HDC dc = GetDC(nullptr);
                if (GetDIBits(dc, ii.hbmMask, 0, (UINT)h, mb, &mbi, DIB_RGB_COLORS) == h) {
                    alpha = TRUE;
                    for (int y = 0; y < h; ++y) {
                        BYTE* row = bits + (size_t)y * stride;
                        const BYTE* mr = mb + (size_t)y * mstride;
                        for (int x = 0; x < w; ++x) {
                            if ((mr[x >> 3] >> (7 - (x & 7))) & 1) { /* transparent */
                                row[x * 4 + 0] = row[x * 4 + 1] =
                                row[x * 4 + 2] = row[x * 4 + 3] = 0;
                            } else {
                                row[x * 4 + 3] = 0xFF;
                            }
                        }
                    }
                }
                ReleaseDC(nullptr, dc);
                HeapFree(GetProcessHeap(), 0, mb);
            }
        }
        if (ok && !alpha)
            for (size_t i = 3; i < stride * (size_t)h; i += 4) bits[i] = 0xFF;
        if (ok) ok = PargbFromBits(w, h, bits, stride, out);
        HeapFree(GetProcessHeap(), 0, bits);
    } while (0);

    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    if (ii.hbmMask)  DeleteObject(ii.hbmMask);
    return ok;
}

/* Multi-size .ico/.cur — GDI+/WIC often fail; extract the best icon frame. */
static BOOL LoadIconFile(const WCHAR* path, Gdiplus::Bitmap** out, int maxEdge)
{
    *out = nullptr;
    GdiplusEnsure();
    const int want = maxEdge > 0 ? MinVal(maxEdge, 256) : 256;

    WCHAR lp[LONG_PATH];
    ToLongPath(path, lp, LONG_PATH);

    HICON hico = nullptr;
    UINT got = PrivateExtractIconsW(lp, 0, want, want, &hico, nullptr, 1, LR_DEFAULTCOLOR);
    if (!got || !hico) {
        hico = (HICON)LoadImageW(nullptr, lp, IMAGE_ICON, want, want,
                                 LR_LOADFROMFILE | LR_DEFAULTSIZE);
    }
    if (!hico) {
        /* Last resort: system association icon via SHGetFileInfo */
        SHFILEINFOW sfi = {};
        if (SHGetFileInfoW(path, 0, &sfi, sizeof(sfi),
                SHGFI_ICON | SHGFI_LARGEICON) && sfi.hIcon) {
            hico = sfi.hIcon;
        }
    }
    if (!hico) return FALSE;

    /* alpha-preserving conversion first — FromHICON paints the black box */
    Gdiplus::Bitmap* bmp = nullptr;
    if (!HiconToBitmapPargb(hico, &bmp))
        bmp = Gdiplus::Bitmap::FromHICON(hico);
    DestroyIcon(hico);
    if (!bmp || bmp->GetLastStatus() != Gdiplus::Ok) {
        delete bmp;
        return FALSE;
    }
    *out = bmp;
    return TRUE;
}

/* Explorer thumbnail cache — fast for PDF/Office/ICO/images (same as shell). */
BOOL LoadShellThumbnail(const WCHAR* path, Gdiplus::Bitmap** out, int maxEdge,
                        BOOL thumbOnly, BOOL cacheOnly, BOOL iconOnly)
{
    *out = nullptr;
    if (!path || !path[0]) return FALSE;

    IShellItem* psi = nullptr;
    if (FAILED(SHCreateItemFromParsingName(path, nullptr, IID_IShellItem, (void**)&psi)) || !psi)
        return FALSE;

    IShellItemImageFactory* fac = nullptr;
    HRESULT hr = psi->QueryInterface(IID_IShellItemImageFactory, (void**)&fac);
    psi->Release();
    if (FAILED(hr) || !fac) return FALSE;

    const int edge = maxEdge > 0 ? maxEdge : 1280;
    SIZE sz = { edge, edge };
    HBITMAP hbmp = nullptr;
    /* BIGGERSIZEOK: allow larger; RESIZETOFIT: fit in box; INCACHEONLY would be faster but may miss.
       iconOnly: SIIGBF_ICONONLY answers at once and NEVER invokes the
       thumbnail provider — a plain request runs the (slow) Office/Adobe
       provider on uncached documents even when only the icon is wanted. */
    DWORD flags = SIIGBF_BIGGERSIZEOK | SIIGBF_RESIZETOFIT
                | (thumbOnly ? SIIGBF_THUMBNAILONLY : 0)
                | (cacheOnly ? SIIGBF_INCACHEONLY : 0);
    if (iconOnly) flags = SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK;
    hr = fac->GetImage(sz, (SIIGBF)flags, &hbmp);
    if ((FAILED(hr) || !hbmp) && !thumbOnly && !iconOnly) {
        /* Smaller / icon-only fallback */
        SIZE sz2 = { 256, 256 };
        hr = fac->GetImage(sz2, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &hbmp);
    }
    fac->Release();
    if (FAILED(hr) || !hbmp) return FALSE;

    GdiplusEnsure();
    /* alpha-preserving conversion — FromHBITMAP drops the alpha channel and
       icons / transparent thumbnails end up on a black box */
    Gdiplus::Bitmap* bmp = nullptr;
    if (!HbitmapToBitmapPargb(hbmp, &bmp))
        bmp = Gdiplus::Bitmap::FromHBITMAP(hbmp, nullptr);
    DeleteObject(hbmp);
    if (!bmp || bmp->GetLastStatus() != Gdiplus::Ok) {
        delete bmp;
        return FALSE;
    }
    *out = bmp;
    return TRUE;
}

BOOL LoadImageFile(const WCHAR* path, Gdiplus::Bitmap** out, int maxEdge)
{
    *out = nullptr;
    const WCHAR* e = PathFindExtensionW(path);

    /* ICO/CUR: dedicated extractor — WIC/GDI+ are unreliable here */
    if (e && (!_wcsicmp(e, L".ico") || !_wcsicmp(e, L".cur"))) {
        if (LoadIconFile(path, out, maxEdge)) return TRUE;
        if (LoadShellThumbnail(path, out, maxEdge > 0 ? maxEdge : 256)) return TRUE;
        return FALSE;
    }

    /* GIF: keep all frames so the viewer can animate (QuickPeek/Peekie).
       Scale only monsters — animating requires the untouched bitmap, and the
       frame size is capped to bound decoded memory (8 MP ≈ 32 MB RGBA). */
    if (e && !_wcsicmp(e, L".gif")) {
        GdiplusEnsure();
        WCHAR lp[LONG_PATH];
        ToLongPath(path, lp, LONG_PATH);
        Gdiplus::Bitmap* full = new Gdiplus::Bitmap(lp);
        if ((!full || full->GetLastStatus() != Gdiplus::Ok) && wcscmp(lp, path) != 0) {
            delete full;
            full = new Gdiplus::Bitmap(path);
        }
        if (full && full->GetLastStatus() == Gdiplus::Ok) {
            const UINT fw = full->GetWidth(), fh = full->GetHeight();
            if (fw > 0 && fh > 0 && fw * fh <= 8000000u) { *out = full; return TRUE; }
            delete full;
        } else {
            delete full;
        }
    }

    /* WIC: HEIC/AVIF/RAW/WebP/JXR/DDS + standard formats when codec present */
    if (WicLoadScaled(path, out, maxEdge))
        return TRUE;
    /* GDI+: JPEG/PNG/GIF/TIFF/BMP/EMF/WMF */
    if (GdipLoadScaled(path, out, maxEdge))
        return TRUE;
    /* Shell thumbnail as last image path */
    return LoadShellThumbnail(path, out, maxEdge > 0 ? maxEdge : 1280);
}

/* Archives rendered as an Explorer-like list (folder card with columns) */
BOOL IsZipListPath(const WCHAR* path)
{
    static const WCHAR* exts[] = {
        L".zip", L".jar", L".apk", L".vsix", L".nupkg", L".whl", L".xpi", L".oxt",
        L".cbz", L".kmz", L".war", L".ear", L".appx", L".msix", L".appxbundle", L".msixbundle",
        L".aab", L".ipa", L".xap", L".pk3",
        nullptr
    };
    const WCHAR* e = PathFindExtensionW(path);
    for (int i = 0; exts[i]; ++i)
        if (!_wcsicmp(e, exts[i])) return TRUE;
    return FALSE;
}

/* Grid-rendered kinds: no word wrap, Shift+wheel scrolls sideways. */
BOOL IsSheetPath(const WCHAR* path)
{
    static const WCHAR* exts[] = {
        L".xlsx", L".xlsm", L".xltx", L".xltm", L".xlam",
        L".xls", L".xlt", L".ods", L".ots", L".csv", L".tsv", nullptr
    };
    const WCHAR* e = PathFindExtensionW(path);
    for (int i = 0; exts[i]; ++i)
        if (!_wcsicmp(e, exts[i])) return TRUE;
    return FALSE;
}

/* Extension -> structured reader kind (OOXML / ODF / ZIP / legacy Office). */
int DocKindForPath(const WCHAR* path)
{
    static const struct { const WCHAR* ext; int k; } t[] = {
        { L".docx", DOC_DOCX }, { L".docm", DOC_DOCX }, { L".dotx", DOC_DOCX }, { L".dotm", DOC_DOCX },
        { L".odt", DOC_ODT }, { L".ott", DOC_ODT }, { L".fodt", DOC_ODT }, { L".odm", DOC_ODT }, { L".oth", DOC_ODT },
        { L".rtf", DOC_RTF }, { L".md", DOC_MD }, { L".markdown", DOC_MD }, { L".fb2", DOC_FB2 },
    };
    const WCHAR* e = PathFindExtensionW(path);
    for (const auto& x : t)
        if (!_wcsicmp(e, x.ext)) return x.k;
    return DOC_NONE;
}

OoxKind OoxKindForPath(const WCHAR* path)
{
    static const struct { const WCHAR* ext; OoxKind k; } t[] = {
        { L".docx", OOX_WORD },  { L".docm", OOX_WORD },  { L".dotx", OOX_WORD },  { L".dotm", OOX_WORD },
        { L".xlsx", OOX_SHEET }, { L".xlsm", OOX_SHEET }, { L".xltx", OOX_SHEET }, { L".xltm", OOX_SHEET }, { L".xlam", OOX_SHEET },
        { L".pptx", OOX_SLIDES },{ L".pptm", OOX_SLIDES },{ L".ppsx", OOX_SLIDES },{ L".ppsm", OOX_SLIDES },
        { L".potx", OOX_SLIDES },{ L".potm", OOX_SLIDES },{ L".ppam", OOX_SLIDES },
        { L".odt", OOX_ODF_TEXT },   { L".ott", OOX_ODF_TEXT },
        { L".odm", OOX_ODF_TEXT },   { L".oth", OOX_ODF_TEXT },
        { L".odc", OOX_ODF_TEXT },   { L".odf", OOX_ODF_TEXT }, /* chart / formula */
        { L".ods", OOX_ODF_SHEET },  { L".ots", OOX_ODF_SHEET },
        { L".odp", OOX_ODF_SLIDES }, { L".otp", OOX_ODF_SLIDES },
        { L".odg", OOX_ODF_SLIDES }, { L".otg", OOX_ODF_SLIDES }, /* drawings: pages */
        { L".fodt", OOX_ODF_TEXT },  { L".fods", OOX_ODF_SHEET },  /* flat XML variants */
        { L".fodp", OOX_ODF_SLIDES },{ L".fodg", OOX_ODF_SLIDES },
        { L".epub", OOX_EPUB },
        { L".ppt", OOX_PPT }, { L".pps", OOX_PPT }, { L".pot", OOX_PPT },
        { L".xls", OOX_XLS }, { L".xlt", OOX_XLS },
            { L".msg", OOX_MSG },
        { L".csv", OOX_CSV }, { L".tsv", OOX_CSV },
        { L".rtf", OOX_RTF },
        { L".eml", OOX_EML }, { L".mht", OOX_EML }, { L".mhtml", OOX_EML },
        { L".tar", OOX_TAR },
    };
    const WCHAR* e = PathFindExtensionW(path);
    for (const auto& x : t)
        if (!_wcsicmp(e, x.ext)) return x.k;
    return OOX_NONE;
}

static bool ReadAt(void* ctx, unsigned long long off, void* dst, size_t n)
{
    LARGE_INTEGER p; p.QuadPart = (LONGLONG)off;
    DWORD got = 0;
    return SetFilePointerEx((HANDLE)ctx, p, nullptr, FILE_BEGIN) &&
           ReadFile((HANDLE)ctx, dst, (DWORD)n, &got, nullptr) && got == n;
}

static BOOL LoadStructured(const WCHAR* path, HANDLE h, unsigned long long size,
                           WCHAR** out, size_t* chars, WCHAR* fmtInfo, size_t fmtCch)
{
    const size_t cap = (size_t)(g_settings.MaxTextBytes > 0 ? g_settings.MaxTextBytes : (4 << 20));
    const OoxKind k = OoxKindForPath(path);
    std::wstring s;
    const bool ok = k == OOX_PPT || k == OOX_MSG
        ? CfbToText(ReadAt, h, size, k, cap, s)
        : OoxmlToText(ReadAt, h, size, k, cap, s);
    if (!ok) return FALSE;
    if (fmtInfo && fmtCch) { /* format-specific tooltip line: Pages / Slides */
        fmtInfo[0] = 0;
        int pages = -1, slides = -1;
        OoxDocProps(ReadAt, h, size, k, &pages, &slides);
        if (pages > 0) swprintf_s(fmtInfo, fmtCch, L"%s: %d", Tr(L"Pages"), pages);
        else if (slides > 0) swprintf_s(fmtInfo, fmtCch, L"%s: %d", Tr(L"Slides"), slides);
    }
    *out = (WCHAR*)HeapAlloc(GetProcessHeap(), 0, (s.size() + 1) * sizeof(WCHAR));
    if (!*out) return FALSE;
    memcpy(*out, s.c_str(), (s.size() + 1) * sizeof(WCHAR));
    *chars = s.size();
    return TRUE;
}

/* BOM / UTF-16 LE / strict UTF-8 / ANSI decode of a raw text buffer; frees buf. */
static BOOL DecodeTextBytes(char* buf, DWORD rd, LONGLONG total, WCHAR** out, size_t* chars)
{
    *out = nullptr; *chars = 0;
    size_t bom = 0;
    if (rd >= 3 && (BYTE)buf[0] == 0xEF && (BYTE)buf[1] == 0xBB && (BYTE)buf[2] == 0xBF)
        bom = 3; /* UTF-8 BOM */
    else if (rd >= 2 && (BYTE)buf[0] == 0xFF && (BYTE)buf[1] == 0xFE) {
        /* UTF-16 LE — copy directly */
        size_t c = (rd - 2) / 2;
        *out = (WCHAR*)HeapAlloc(GetProcessHeap(), 0, (c + 1) * 2);
        if (*out) { memcpy(*out, buf + 2, c * 2); (*out)[c] = 0; *chars = c; }
        HeapFree(GetProcessHeap(), 0, buf);
        return *out != nullptr;
    }

    /* Strict UTF-8 first, ANSI if it fails. One pass: UTF-16 units <= source bytes. */
    {
        const char* src = buf + bom;
        int srcN = (int)(rd - bom);
        /* truncated at the buffer cap: do not let a split sequence look like ANSI */
        if (rd < total && srcN > 0) {
            int k = srcN - 1;
            while (k > 0 && srcN - k < 4 && ((BYTE)src[k] & 0xC0) == 0x80) --k;
            const BYTE lead = (BYTE)src[k];
            const int need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC0 ? 2 : 1;
            if (need > srcN - k) srcN = k;
        }
        if (srcN > 0) {
            *out = (WCHAR*)HeapAlloc(GetProcessHeap(), 0, ((size_t)srcN + 1) * 2);
            if (*out) {
                int c = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, src, srcN, *out, srcN);
                if (c <= 0) c = MultiByteToWideChar(CP_ACP, 0, src, srcN, *out, srcN);
                if (c > 0) { (*out)[c] = 0; *chars = (size_t)c; }
                else { HeapFree(GetProcessHeap(), 0, *out); *out = nullptr; }
            }
        }
    }
    HeapFree(GetProcessHeap(), 0, buf);
    return *out != nullptr;
}

BOOL LoadSheetFile(const WCHAR* path, OoxSheet* s)
{
    if (!s) return FALSE;
    WCHAR lp[LONG_PATH];
    ToLongPath(path, lp, LONG_PATH);
    HANDLE h = CreateFileW(lp, GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart == 0) { CloseHandle(h); return FALSE; }

    const OoxKind k = OoxKindForPath(path);
    BOOL ok = FALSE;
    if (k == OOX_CSV) {
        /* decode as text first (no tab expansion: the tab can be the separator) */
        const int cap = g_settings.MaxTextBytes > 0 ? g_settings.MaxTextBytes : (4 << 20);
        const size_t n = (size_t)MinVal(sz.QuadPart, (LONGLONG)cap);
        char* buf = (char*)HeapAlloc(GetProcessHeap(), 0, n + 2);
        if (buf) {
            DWORD rd = 0;
            for (;;) {
                DWORD chunk = 0;
                if (!ReadFile(h, buf + rd, (DWORD)(n - rd), &chunk, nullptr) || chunk == 0) break;
                rd += chunk;
                if (rd >= n) break;
            }
            buf[rd] = buf[rd + 1] = 0;
            WCHAR* txt = nullptr;
            size_t chars = 0;
            if (DecodeTextBytes(buf, rd, sz.QuadPart, &txt, &chars)) {
                ok = OoxCsvToGrid(txt, chars, *s) ? TRUE : FALSE;
                HeapFree(GetProcessHeap(), 0, txt);
            }
        }
    } else if (k == OOX_SHEET || k == OOX_ODF_SHEET)
        ok = OoxSheetToGrid(ReadAt, h, (unsigned long long)sz.QuadPart, k, *s) ? TRUE : FALSE;
    else if (k == OOX_XLS)
        ok = CfbSheetToGrid(ReadAt, h, (unsigned long long)sz.QuadPart, k, *s) ? TRUE : FALSE;
    CloseHandle(h);
    return ok;
}

BOOL LoadDocRtf(const WCHAR* path, char** out, size_t* n, int* pageTw, int* marTw,
                WCHAR* fmtInfo, size_t fmtCch)
{
    *out = nullptr; *n = 0;
    const int doc = DocKindForPath(path);
    if (!doc) return FALSE;
    WCHAR lp[LONG_PATH];
    ToLongPath(path, lp, LONG_PATH);
    HANDLE h = CreateFileW(lp, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    LARGE_INTEGER sz;
    std::string rtf;
    BOOL ok = GetFileSizeEx(h, &sz) && sz.QuadPart > 0 &&
              OoxToRtf(ReadAt, h, (unsigned long long)sz.QuadPart, doc, rtf, pageTw, marTw);
    if (ok && (doc == DOC_DOCX || doc == DOC_ODT)) {
        int pages = -1, slides = -1;
        OoxDocProps(ReadAt, h, (unsigned long long)sz.QuadPart, OoxKindForPath(path), &pages, &slides);
        if (pages > 0) swprintf_s(fmtInfo, fmtCch, L"%s: %d", Tr(L"Pages"), pages);
    }
    CloseHandle(h);
    if (!ok) return FALSE;
    *out = (char*)HeapAlloc(GetProcessHeap(), 0, rtf.size() + 1);
    if (!*out) return FALSE;
    memcpy(*out, rtf.c_str(), rtf.size() + 1);
    *n = rtf.size();
    return TRUE;
}

BOOL LoadTextFile(const WCHAR* path, WCHAR** out, size_t* chars,
                  WCHAR* fmtInfo, size_t fmtCch)
{
    *out = nullptr; *chars = 0;
    if (fmtInfo && fmtCch) fmtInfo[0] = 0;
    WCHAR lp[LONG_PATH];
    ToLongPath(path, lp, LONG_PATH);
    HANDLE h = CreateFileW(lp, GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return FALSE;

    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart == 0) { CloseHandle(h); return FALSE; }

    if (OoxKindForPath(path) != OOX_NONE && !IsSheetPath(path)) {
        const BOOL ok = LoadStructured(path, h, (unsigned long long)sz.QuadPart, out, chars,
                                       fmtInfo, fmtCch);
        CloseHandle(h);
        return ok;
    }
    if (IsSheetPath(path)) {
        CloseHandle(h);
        return FALSE; /* spreadsheets load through LoadSheetFile (grid) */
    }

    const int cap = g_settings.MaxTextBytes > 0 ? g_settings.MaxTextBytes : (512 << 10);
    size_t n = (size_t)MinVal(sz.QuadPart, (LONGLONG)cap);
    char* buf = (char*)HeapAlloc(GetProcessHeap(), 0, n + 2);
    if (!buf) { CloseHandle(h); return FALSE; }

    /* ReadFile may return short reads (network/slow media) — loop until EOF */
    DWORD rd = 0;
    for (;;) {
        DWORD chunk = 0;
        if (!ReadFile(h, buf + rd, (DWORD)(n - rd), &chunk, nullptr) || chunk == 0) break;
        rd += chunk;
        if (rd >= n) break;
    }
    CloseHandle(h);
    buf[rd] = buf[rd + 1] = 0;

    DecodeTextBytes(buf, rd, sz.QuadPart, out, chars); /* frees buf */

    /* expand tabs to 4 spaces — monospace wrap/search assume 1 char = 1 column */
    if (*out && *chars) {
        size_t tabs = 0;
        for (size_t i = 0; i < *chars; ++i) if ((*out)[i] == L'\t') ++tabs;
        if (tabs) {
            size_t nc = *chars + tabs * 3;
            WCHAR* big = (WCHAR*)HeapAlloc(GetProcessHeap(), 0, (nc + 1) * 2);
            if (big) {
                size_t j = 0;
                for (size_t i = 0; i < *chars; ++i) {
                    if ((*out)[i] == L'\t') {
                        big[j++] = L' '; big[j++] = L' '; big[j++] = L' '; big[j++] = L' ';
                    } else big[j++] = (*out)[i];
                }
                big[j] = 0;
                HeapFree(GetProcessHeap(), 0, *out);
                *out = big; *chars = j;
            }
        }
    }
    return *out != nullptr;
}


void GetFileMeta(const WCHAR* path, FileMeta* m)
{
    memset(m, 0, sizeof(*m));
    WCHAR lp[LONG_PATH];
    ToLongPath(path, lp, LONG_PATH);
    /* one query, no handle: opening the file also woke the antivirus */
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (GetFileAttributesExW(lp, GetFileExInfoStandard, &fa)) {
        m->size = ((ULONGLONG)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
        m->modified = fa.ftLastWriteTime;
        m->valid = TRUE;
    }
}

void ReadFileDetails(const WCHAR* path, FileDetails* d)
{
    memset(d, 0, sizeof(*d));
    GetTypeDescW(path, d->type, _countof(d->type));

    WCHAR lp[LONG_PATH];
    ToLongPath(path, lp, LONG_PATH);
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (GetFileAttributesExW(lp, GetFileExInfoStandard, &fa)) {
        FormatDateW(&fa.ftCreationTime, d->created, _countof(d->created));
        FormatDateW(&fa.ftLastAccessTime, d->accessed, _countof(d->accessed));
        static const struct { DWORD bit; const WCHAR* key; } at[] = {
            { FILE_ATTRIBUTE_READONLY,   L"AttrReadOnly" },
            { FILE_ATTRIBUTE_HIDDEN,     L"AttrHidden" },
            { FILE_ATTRIBUTE_SYSTEM,     L"AttrSystem" },
            { FILE_ATTRIBUTE_COMPRESSED, L"AttrCompressed" },
            { FILE_ATTRIBUTE_ENCRYPTED,  L"AttrEncrypted" },
        };
        for (const auto& a : at) {
            if (!(fa.dwFileAttributes & a.bit)) continue;
            if (d->attrs[0]) wcsncat_s(d->attrs, L", ", _TRUNCATE);
            wcsncat_s(d->attrs, Tr(a.key), _TRUNCATE);
        }
    }

    const WCHAR* e = PathFindExtensionW(path);
    if (!_wcsicmp(e, L".exe") || !_wcsicmp(e, L".dll"))
        PrivateExtractIconsW(path, 0, 48, 48, &d->icon, nullptr, 1, LR_DEFAULTCOLOR);
    if (!d->icon) {
        SHFILEINFOW sfi = {};
        if (SHGetFileInfoW(path, 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_LARGEICON))
            d->icon = sfi.hIcon;
    }

    /* Explorer "Details" properties, when the type has them */
    static const struct { const WCHAR* name; const WCHAR* key; } pr[] = {
        { L"System.Title",              L"Title" },
        { L"System.Author",             L"Author" },
        { L"System.Media.Duration",     L"Duration" },
        { L"System.Image.Dimensions",   L"Dimensions" },
        { L"System.Document.PageCount", L"Pages" },
    };
    IShellItem2* psi = nullptr;
    if (FAILED(SHCreateItemFromParsingName(path, nullptr, IID_PPV_ARGS(&psi))) || !psi) return;
    IPropertyStore* ps = nullptr;
    if (SUCCEEDED(psi->GetPropertyStore(GPS_BESTEFFORT, IID_PPV_ARGS(&ps))) && ps) {
        for (const auto& p : pr) {
            PROPERTYKEY key;
            PROPVARIANT pv;
            PropVariantInit(&pv);
            if (FAILED(PSGetPropertyKeyFromName(p.name, &key)) || FAILED(ps->GetValue(key, &pv))) continue;
            PWSTR txt = nullptr;
            if (pv.vt != VT_EMPTY && SUCCEEDED(PSFormatForDisplayAlloc(key, pv, PDFF_DEFAULT, &txt)) && txt) {
                if (txt[0]) {
                    d->prop[d->n].key = p.key;
                    wcsncpy_s(d->prop[d->n].val, txt, _TRUNCATE);
                    ++d->n;
                }
                CoTaskMemFree(txt);
            }
            PropVariantClear(&pv);
        }
        ps->Release();
    }
    psi->Release();
}

/* ---------- EXIF orientation (QuickPeek yunhuaCN) ---------- */

void ApplyExifOrientation(const WCHAR* path, Gdiplus::Bitmap* bmp)
{
    if (!path || !path[0] || !bmp) return;

    int o = 0;
    /* Cheap WIC metadata read — header only, no re-decode. */
    IWICImagingFactory* fac = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_PPV_ARGS(&fac))) && fac) {
        WCHAR lp[LONG_PATH];
        ToLongPath(path, lp, LONG_PATH);
        IWICBitmapDecoder* dec = nullptr;
        if (SUCCEEDED(fac->CreateDecoderFromFilename(lp, nullptr, GENERIC_READ,
                            WICDecodeMetadataCacheOnDemand, &dec)) && dec) {
            IWICBitmapFrameDecode* frame = nullptr;
            if (SUCCEEDED(dec->GetFrame(0, &frame)) && frame) {
                IWICMetadataQueryReader* qr = nullptr;
                if (SUCCEEDED(frame->GetMetadataQueryReader(&qr)) && qr) {
                    PROPVARIANT pv;
                    PropVariantInit(&pv);
                    if (SUCCEEDED(qr->GetMetadataByName(L"System.Photo.Orientation", &pv))) {
                        if (pv.vt == VT_UI2) o = (int)pv.uiVal;
                        else if (pv.vt == VT_I2) o = (int)pv.iVal;
                        else if (pv.vt == VT_UI4) o = (int)pv.ulVal;
                        PropVariantClear(&pv);
                    }
                    qr->Release();
                }
                frame->Release();
            }
            dec->Release();
        }
        fac->Release();
    }

    /* Fallback: property on the decoded bitmap (unscaled GDI+ path keeps it). */
    if (o <= 0 && bmp) {
        GdiplusEnsure();
        UINT sz = bmp->GetPropertyItemSize(PropertyTagOrientation);
        if (sz >= sizeof(Gdiplus::PropertyItem)) {
            Gdiplus::PropertyItem* pi = (Gdiplus::PropertyItem*)HeapAlloc(GetProcessHeap(), 0, sz);
            if (pi && bmp->GetPropertyItem(PropertyTagOrientation, sz, pi) == Gdiplus::Ok
                && pi->value && pi->length >= 2)
                o = *(SHORT*)pi->value;
            if (pi) HeapFree(GetProcessHeap(), 0, pi);
        }
    }

    if (o < 1 || o > 8) return;
    Gdiplus::RotateFlipType rf;
    switch (o) {
    case 2: rf = Gdiplus::RotateNoneFlipX;  break;
    case 3: rf = Gdiplus::Rotate180FlipNone; break;
    case 4: rf = Gdiplus::RotateNoneFlipY;  break;
    case 5: rf = Gdiplus::Rotate90FlipX;    break;
    case 6: rf = Gdiplus::Rotate90FlipNone; break;
    case 7: rf = Gdiplus::Rotate90FlipY;    break;
    case 8: rf = Gdiplus::Rotate270FlipNone; break;
    default: return;
    }
    bmp->RotateFlip(rf);
}

/* ---------- folder preview (Zen-Peek / PowerToys Peek) ---------- */

static int FolderCmp(const void* a, const void* b)
{
    const FolderEntry* x = (const FolderEntry*)a;
    const FolderEntry* y = (const FolderEntry*)b;
    if (x->isDir != y->isDir) return x->isDir ? -1 : 1; /* dirs first */
    return _wcsicmp(x->name, y->name);
}

int CollectFolderEntries(const WCHAR* dir, FolderEntry* out, int cap, BOOL* truncated)
{
    *truncated = FALSE;
    if (!dir || !dir[0]) return 0;
    WCHAR pat[LONG_PATH + 4];
    ToLongPath(dir, pat, LONG_PATH);
    wcsncat_s(pat, L"\\*", _TRUNCATE);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int n = 0;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if (n >= cap) { *truncated = TRUE; break; }
        FolderEntry* e = &out[n];
        wcsncpy_s(e->name, fd.cFileName, _TRUNCATE);
        e->size = ((ULONGLONG)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        e->modified = fd.ftLastWriteTime;
        e->isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? TRUE : FALSE;
        ++n;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (n > 1) qsort(out, (size_t)n, sizeof(FolderEntry), FolderCmp);
    return n;
}

/* ---------- shared formatting helpers ---------- */

void FormatSizeW(ULONGLONG bytes, WCHAR* out, size_t cch)
{
    if (bytes < 1024)          swprintf_s(out, cch, L"%llu B", bytes);
    else if (bytes < 1 << 20)  swprintf_s(out, cch, L"%.1f KB", bytes / 1024.0);
    else if (bytes < 1ULL << 30) swprintf_s(out, cch, L"%.1f MB", bytes / 1048576.0);
    else                       swprintf_s(out, cch, L"%.2f GB", bytes / 1073741824.0);
}

void FormatDateW(const FILETIME* ft, WCHAR* out, size_t cch)
{
    out[0] = 0;
    if (!ft || (!ft->dwLowDateTime && !ft->dwHighDateTime)) return;
    FILETIME lt;
    if (!FileTimeToLocalFileTime(ft, &lt)) return;
    SYSTEMTIME st;
    if (!FileTimeToSystemTime(&lt, &st)) return;
    WCHAR d[64], t[32];
    if (!GetDateFormatW(LOCALE_USER_DEFAULT, DATE_SHORTDATE, &st, nullptr, d, 64)) return;
    if (!GetTimeFormatW(LOCALE_USER_DEFAULT, 0, &st, nullptr, t, 32)) return;
    swprintf_s(out, cch, L"%s %s", d, t);
}

void GetTypeDescW(const WCHAR* path, WCHAR* out, size_t cch)
{
    out[0] = 0;
    SHFILEINFOW sfi = {};
    /* registry lookup by extension: never open the file (cloud, network, antivirus) */
    const DWORD attr = GetFileAttributesW(path);
    if (SHGetFileInfoW(path, attr == INVALID_FILE_ATTRIBUTES ? FILE_ATTRIBUTE_NORMAL : attr,
                       &sfi, sizeof(sfi), SHGFI_TYPENAME | SHGFI_USEFILEATTRIBUTES) && sfi.szTypeName[0]) {
        wcsncpy_s(out, cch, sfi.szTypeName, _TRUNCATE);
        return;
    }
    const WCHAR* e = PathFindExtensionW(path);
    if (e && e[0]) wcsncpy_s(out, cch, e + 1, _TRUNCATE); /* skip the dot */
}

/* ---------- clipboard (QuickPeek Nex-Z: Ctrl+C copies pixels) ---------- */

BOOL CopyBitmapToClipboard(HWND hwnd, Gdiplus::Bitmap* bmp)
{
    if (!hwnd || !bmp) return FALSE;
    GdiplusEnsure();
    Gdiplus::Color bgc(255, GetRValue(ThemeBg()), GetGValue(ThemeBg()), GetBValue(ThemeBg()));
    HBITMAP hb = nullptr;
    if (bmp->GetHBITMAP(bgc, &hb) != Gdiplus::Ok || !hb) return FALSE;

    BITMAP bm = {};
    GetObjectW(hb, sizeof(bm), &bm);
    if (!bm.bmWidth || !bm.bmHeight) { DeleteObject(hb); return FALSE; }

    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = bm.bmWidth;
    bi.bmiHeader.biHeight = -bm.bmHeight; /* top-down */
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    const DWORD bitsSz = (DWORD)(4u * (UINT)bm.bmWidth * (UINT)bm.bmHeight);
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + bitsSz);
    BOOL ok = FALSE;
    if (g) {
        void* p = GlobalLock(g);
        if (p) {
            memcpy(p, &bi.bmiHeader, sizeof(BITMAPINFOHEADER));
            HDC dc = GetDC(hwnd);
            ok = GetDIBits(dc, hb, 0, (UINT)bm.bmHeight,
                           (BYTE*)p + sizeof(BITMAPINFOHEADER), &bi, DIB_RGB_COLORS) != 0;
            ReleaseDC(hwnd, dc);
            GlobalUnlock(g);
        }
        if (ok && OpenClipboard(hwnd)) {
            EmptyClipboard();
            ok = SetClipboardData(CF_DIB, g) != nullptr;
            CloseClipboard();
            if (ok) g = nullptr; /* clipboard owns it now */
        } else ok = FALSE;
        if (g) GlobalFree(g);
    }
    DeleteObject(hb);
    return ok;
}

/* ---------- version resource (exe/dll "Details" tab) ---------- */

#pragma comment(lib, "version.lib")

struct LangCodePage { WORD lang; WORD code; };

static BOOL VerString(const BYTE* data, const WCHAR* field, WCHAR* out, size_t cch)
{
    LangCodePage* t = nullptr;
    UINT tl = 0;
    if (!VerQueryValueW(data, L"\\VarFileInfo\\Translation", (void**)&t, &tl)
        || !t || tl < sizeof(LangCodePage))
        return FALSE;

    WCHAR sub[160];
    WCHAR* val = nullptr;
    UINT vl = 0;
    swprintf_s(sub, L"\\StringFileInfo\\%04x%04x\\%s", t[0].lang, t[0].code, field);
    if (VerQueryValueW(data, sub, (void**)&val, &vl) && val && val[0]) {
        wcsncpy_s(out, cch, val, _TRUNCATE);
        return TRUE;
    }
    /* common English/neutral blocks when the first translation lacks the field */
    static const WCHAR* fb[] = { L"040904b0", L"040904e4", L"04090409" };
    for (int i = 0; i < 3; ++i) {
        swprintf_s(sub, L"\\StringFileInfo\\%s\\%s", fb[i], field);
        if (VerQueryValueW(data, sub, (void**)&val, &vl) && val && val[0]) {
            wcsncpy_s(out, cch, val, _TRUNCATE);
            return TRUE;
        }
    }
    return FALSE;
}

void ReadFileVersionInfo(const WCHAR* path, FileVersionInfo* vi)
{
    memset(vi, 0, sizeof(*vi));
    WCHAR lp[LONG_PATH];
    ToLongPath(path, lp, LONG_PATH); /* long paths need the \\?\ spelling */
    DWORD h = 0;
    DWORD sz = GetFileVersionInfoSizeW(lp, &h); /* no version resource / absurd block */
    if (!sz || sz > (1u << 20)) return;

    BYTE* data = (BYTE*)HeapAlloc(GetProcessHeap(), 0, sz);
    if (!data) return;
    if (GetFileVersionInfoW(lp, 0, sz, data)) {
        BOOL any = FALSE;
        if (VerString(data, L"FileDescription", vi->desc, 192)) any = TRUE;
        if (VerString(data, L"CompanyName",     vi->company, 192)) any = TRUE;
        if (VerString(data, L"ProductName",     vi->product, 192)) any = TRUE;
        if (VerString(data, L"LegalCopyright",  vi->copyright, 192)) any = TRUE;
        if (VerString(data, L"FileVersion",     vi->version, 64)) any = TRUE;
        else {
            VS_FIXEDFILEINFO* ffi = nullptr;
            UINT vlen = 0;
            if (VerQueryValueW(data, L"\\", (void**)&ffi, &vlen)
                && ffi && vlen >= sizeof(VS_FIXEDFILEINFO)) {
                swprintf_s(vi->version, L"%u.%u.%u.%u",
                    HIWORD(ffi->dwFileVersionMS), LOWORD(ffi->dwFileVersionMS),
                    HIWORD(ffi->dwFileVersionLS), LOWORD(ffi->dwFileVersionLS));
                any = TRUE;
            }
        }
        vi->valid = any;
    }
    HeapFree(GetProcessHeap(), 0, data);
}
