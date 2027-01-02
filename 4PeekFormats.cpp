#include "4Peek.h"
#include "4PeekOoxml.h"
#include "4PeekRtfOut.h"
#include <shobjidl.h>
#include <shlguid.h>
#include <wincodec.h>
#include <propsys.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <stddef.h>
#include <string>
#include <vector>
#include <algorithm>
#include <memory>
#include <sql.h>
#include <sqlext.h>
#if defined(_M_X64) || defined(_M_IX86)
#  include <emmintrin.h>
#elif defined(_M_ARM64)
#  include <arm_neon.h>
#endif

#pragma comment(lib, "odbc32.lib")


#pragma comment(lib, "windowscodecs.lib")

/* First-letter bucket index over a static dotted-extension table. DetectKind
   and friends scanned 20-250 entries case-insensitively per opened file (UI
   thread: open + prefetch + film strip + hover). Lookup folds the first
   letter and scans only that bucket (~1/26th); the final match still uses
   the table's own compare in table order, so first-match-wins semantics are
   byte-identical to the linear scans they replace. Built once per table
   (thread-safe magic static at each call site). */
struct ExtBucketIndex {
    unsigned short begin[27] = {}, count[27] = {};
    std::vector<unsigned short> order;   /* entry indices grouped by bucket */
    ExtBucketIndex(const WCHAR* const* exts, size_t n)
    {
        unsigned short at[27] = {};
        for (size_t i = 0; i < n; ++i) ++at[ExtBucket(exts[i][1])]; /* [1]: past the dot */
        unsigned short run = 0;
        for (unsigned b = 0; b < 27; ++b) {
            begin[b] = run;
            count[b] = at[b];
            run = (unsigned short)(run + at[b]);
        }
        order.resize(n);
        unsigned short cur[27] = {};
        for (size_t i = 0; i < n; ++i) {
            const unsigned b = ExtBucket(exts[i][1]);
            order[begin[b] + cur[b]++] = (unsigned short)i;
        }
    }
    /* first table entry whose ext matches (case-insensitive), or nullptr */
    template <class T>
    const T* Find(const T* table, const WCHAR* ext) const
    {
        const unsigned b = ExtBucket(ext[1]);
        const unsigned short stop = (unsigned short)(begin[b] + count[b]);
        for (unsigned short k = begin[b]; k < stop; ++k)
            if (!_wcsicmp(ext, table[order[k]].ext)) return &table[order[k]];
        return nullptr;
    }
};

/* GdiplusBase defines a class-specific operator new and does not provide the
   std::nothrow placement overload. Keep all Bitmap allocations behind these
   helpers so allocation failure is reported as nullptr without mixing allocators. */
static Gdiplus::Bitmap* NewGdipBitmap(const WCHAR* path) noexcept
{
    if (!path) return nullptr;
    try { return new Gdiplus::Bitmap(path); }
    catch (...) { return nullptr; }
}

Gdiplus::Bitmap* CreateGdipBitmap(INT width, INT height, Gdiplus::PixelFormat format) noexcept
{
    if (width <= 0 || height <= 0) return nullptr;
    try { return new Gdiplus::Bitmap(width, height, format); }
    catch (...) { return nullptr; }
}

/* ---------- long paths ---------- */

/* \\?\ prefix for Win32 APIs when a path exceeds MAX_PATH. Shell/display
   paths stay human-readable: callers keep the original and prefix on the fly. */
BOOL ToLongPath(const WCHAR* in, WCHAR* out, size_t cch)
{
    if (!out || !cch) return FALSE;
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

/* Process-wide WIC factory. Creating it costs a COM activation per call, and
   the decoders ran one CoCreateInstance per image plus another in the EXIF
   pass. The factory object is agile (thread-safe); like GDI+ it lives until
   the process ends. */
static IWICImagingFactory* WicFactory()
{
    static IWICImagingFactory* g_wicFac = nullptr;
    IWICImagingFactory* f = g_wicFac;
    if (f) return f;
    IWICImagingFactory* made = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&made))) || !made)
        return nullptr;
    InterlockedCompareExchangePointer(reinterpret_cast<volatile PVOID*>(&g_wicFac), made, nullptr);
    f = g_wicFac;
    if (f != made) made->Release(); /* another thread won the race */
    return f;
}

static void WicProbeCodecs()
{
    g_wicExtN = 0;

    IWICImagingFactory* fac = WicFactory();
    if (!fac) return;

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
}

static BOOL WicKnowsExt(const WCHAR* e)
{
    if (!e || !*e) return FALSE;
    /* Workers may probe; UI path uses IsImageKindPath (core + prewarmed only). */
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
    L".png", L".apng",
    L".jpg", L".jpeg", L".jpe", L".jfif", L".jfi", L".pjpeg", L".pjp",
    L".bmp", L".dib", L".rle",
    L".gif", L".ico", L".cur",
    L".tif", L".tiff",
    L".webp",
    L".jxr", L".wdp", L".hdp",
    L".jxl",
    L".dds", L".psd", L".psb",
    L".emf", L".wmf",
    L".tga", L".pcx",   /* own decoders: no WIC/GDI+ codec exists */
    L".cbz",   /* comic book ZIP: our decoders flip members as pages */
    nullptr
};

static const ExtBucketIndex& CoreImgIdx()
{
    static const ExtBucketIndex idx = [] {
        size_t n = 0;
        while (coreImg[n]) ++n;
        return ExtBucketIndex(coreImg, n);
    }();
    return idx;
}

BOOL IsImageKindPath(const WCHAR* path)
{
    const WCHAR* e = PathFindExtensionW(path);
    if (!e || !e[0]) return FALSE;
    /* coreImg is a bare pointer list, not {ext,value} pairs: scan its bucket */
    const ExtBucketIndex& idx = CoreImgIdx();
    const unsigned b = ExtBucket(e[1]);
    const unsigned short stop = (unsigned short)(idx.begin[b] + idx.count[b]);
    for (unsigned short k = idx.begin[b]; k < stop; ++k)
        if (!_wcsicmp(e, coreImg[idx.order[k]])) return TRUE;
    /* Optional codecs (HEIF, AVIF, RAW…) — only if WIC lists them. */
    return WicKnowsExt(e);
}

/* Core-only check for UI hot path (never triggers WIC probe). */
BOOL IsCoreImageExt(const WCHAR* path)
{
    const WCHAR* e = PathFindExtensionW(path);
    if (!e || !e[0]) return FALSE;
    const ExtBucketIndex& idx = CoreImgIdx();
    const unsigned b = ExtBucket(e[1]);
    const unsigned short stop = (unsigned short)(idx.begin[b] + idx.count[b]);
    for (unsigned short k = idx.begin[b]; k < stop; ++k)
        if (!_wcsicmp(e, coreImg[idx.order[k]])) return TRUE;
    return FALSE;
}


/* Audio / video: no native decode (no MF graph). Shell properties + thumbnail
   (album art / poster frame) give an Explorer-like details card. */
BOOL IsMediaPath(const WCHAR* path)
{
    const WCHAR* e = PathFindExtensionW(path);
    if (!e || !e[0]) return FALSE;
    static const WCHAR* med[] = {
        /* audio */
        L".mp3", L".wav", L".flac", L".m4a", L".aac", L".ogg", L".oga", L".opus",
        L".wma", L".aiff", L".aif", L".aifc", L".mid", L".midi", L".ape", L".wv",
        L".caf", L".amr", L".ac3", L".dts",
        /* video */
        L".mp4", L".m4v", L".mkv", L".avi", L".mov", L".wmv", L".webm", L".mpg",
        L".mpeg", L".m2ts", L".mts", L".ts", L".3gp", L".3g2", L".flv", L".f4v",
        L".vob", L".ogv", L".asf", L".rm", L".rmvb",
        nullptr
    };
    static const ExtBucketIndex idx = [] {
        size_t n = 0;
        while (med[n]) ++n;
        return ExtBucketIndex(med, n);
    }();
    const unsigned b = ExtBucket(e[1]);
    const unsigned short stop = (unsigned short)(idx.begin[b] + idx.count[b]);
    for (unsigned short k = idx.begin[b]; k < stop; ++k)
        if (!_wcsicmp(e, med[idx.order[k]])) return TRUE;
    return FALSE;
}

void WicPrewarmCodecs()
{
    InitOnceExecuteOnce(&g_wicOnce, [](PINIT_ONCE, PVOID, PVOID*) -> BOOL {
        WicProbeCodecs();
        return TRUE;
    }, nullptr, nullptr);
}

/* Kind-from-extension: one PathFindExtension, then bucketed tables.
   Image / font / pdf / text-ext share the same e; OOX and compound names
   still need the full path (tar.gz, dbf.gz). */
Kind DetectKind(const WCHAR* path)
{
    if (!path || !path[0]) return K_FALLBACK;

    /* Compound extensions before PathFindExtension. */
    const size_t pathLen = wcslen(path);
    if ((pathLen >= 7 && !_wcsicmp(path + pathLen - 7, L".tar.gz")) ||
        (pathLen >= 4 && !_wcsicmp(path + pathLen - 4, L".tgz")) ||
        (pathLen >= 7 && !_wcsicmp(path + pathLen - 7, L".dbf.gz")) ||
        (pathLen >= 9 && !_wcsicmp(path + pathLen - 9, L".dbf.gzip")))
        return K_TEXT;

    const WCHAR* e = PathFindExtensionW(path);
    if (!e || !*e) return K_FALLBACK;

    /* Images: core table + optional WIC (same as IsImageKindPath, e only). */
    {
        const ExtBucketIndex& idx = CoreImgIdx();
        const unsigned b = ExtBucket(e[1]);
        const unsigned short stop = (unsigned short)(idx.begin[b] + idx.count[b]);
        for (unsigned short k = idx.begin[b]; k < stop; ++k)
            if (!_wcsicmp(e, coreImg[idx.order[k]])) return K_IMAGE;
        if (WicKnowsExt(e)) return K_IMAGE;
    }

    /* Fixed kind table (fonts, pdf, a few text aliases) — one bucket scan. */
    static const struct { const WCHAR* ext; Kind k; } fixed[] = {
        { L".otf", K_FONT }, { L".ttf", K_FONT }, { L".ttc", K_FONT }, { L".otc", K_FONT },
        { L".pdf", K_PDF }, { L".ai", K_PDF }, /* Illustrator: PDF-compatible */
        { L".lnk", K_TEXT }, { L".torrent", K_TEXT },
        { L".xps", K_TEXT }, { L".oxps", K_TEXT },
    };
    static const ExtBucketIndex fixedIdx = [] {
        const WCHAR* firsts[_countof(fixed)];
        for (size_t i = 0; i < _countof(fixed); ++i) firsts[i] = fixed[i].ext;
        return ExtBucketIndex(firsts, _countof(fixed));
    }();
    if (const auto* f = fixedIdx.Find(fixed, e))
        return f->k;

    if (IsZipListPath(path)) return K_FOLDER;
    if (OoxKindForPath(path) != OOX_NONE) return K_TEXT;

    static const WCHAR* txt[] = {
        L".txt", L".log", L".md", L".markdown", L".fb2",
        L".vue", L".svelte", L".astro", L".less", L".scss", L".sass", L".proto", L".graphql", L".gql", L".nim", L".gd", L".qml", L".ino", L".gcode", L".po",
        L".geojson", L".jsonl", L".ndjson", L".kml", L".gpx", L".xsd", L".xsl", L".wsdl", L".cue", L".sfv",
        L".md5", L".sha256", L".inf", L".rc", L".def", L".idl", L".glsl", L".hlsl", L".pro", L".pri", L".csx",
        L".json", L".json5", L".jsonc", L".xml", L".html", L".htm", L".xhtml", L".shtml", L".phtml", L".css", L".svg",
        L".ini", L".cfg", L".conf", L".config", L".toml", L".yaml", L".yml", L".properties", L".env", L".nix", L".tf", L".tfvars", L".hcl",
        L".c", L".cc", L".cpp", L".cxx", L".h", L".hh", L".hpp", L".hxx",
        L".cs", L".py", L".pyw", L".js", L".jsx", L".ts", L".tsx", L".mjs",
        L".rs", L".go", L".java", L".kt", L".kts", L".scala", L".sc", L".clj", L".cljs", L".edn", L".ex", L".exs", L".erl", L".hrl", L".hs", L".lhs", L".ml", L".mli",
        L".rb", L".php", L".lua", L".pl", L".pm", L".r", L".swift", L".vb", L".bas", L".cls", L".frm", L".vbs", L".wsf",
        L".sql", L".ps1", L".psm1", L".psd1", L".ps1xml", L".bat", L".cmd", L".sh", L".zsh", L".fish",
        L".cmake", L".make", L".mk", L".mak", L".gradle", L".groovy", L".bzl", L".bazel", L".build",
        L".fs", L".fsx", L".m", L".mm",
        L".srt", L".vtt", L".ass", L".ssa",
        L".gitignore", L".gitattributes", L".gitmodules", L".editorconfig",
        L".dockerfile",
        L".tex", L".bib", L".rst", L".adoc",
        L".nfo", L".diz", L".url", L".reg", L".vcf", L".ics", L".text", L".asc", L".out", L".err", L".trace", L".stacktrace", L".lock", L".rej", L".dockerignore", L".npmrc", L".nvmrc",
        L".sln", L".wxs", L".pem", L".theme", L".desktop", L".contact",
        L".m3u", L".m3u8", L".pls", L".lrc",
        L".diff", L".patch",
        L".csproj", L".vbproj", L".fsproj", L".props", L".targets",
        L".resx", L".xaml", L".plist", L".manifest", L".htaccess",
        L".asm", L".inc", L".s", L".pas", L".dpr",
        L".f", L".for", L".f90", L".f95", L".f03", L".adb", L".ads",
        L".dart", L".jl", L".zig", L".v", L".sv", L".vhd", L".vhdl",
        L".coffee", L".pug", L".hbs", L".ejs", L".twig", L".erb", L".elm", L".purs", L".cr", L".raku", L".d",
        L".nsi", L".iss", L".awk", L".sed", L".rake", L".gemspec",
        L".asp", L".aspx", L".jsp", L".hta", L".t",
        L".cjs", L".mts", L".cts", L".pyi", L".pyx", L".pxd", L".ipynb", L".webmanifest", L".har", L".topojson",
        L".inl", L".ipp", L".tpp", L".ixx", L".cu", L".cuh", L".hlsli", L".vert", L".frag", L".geom", L".tesc", L".tese", L".comp",
        L".bash", L".ksh", L".perl", L".pp", L".lpr", L".bi", L".mdx", L".mdown", L".mkd", L".mkdn", L".org", L".textile",
        L".vcxproj", L".filters", L".axaml", L".fxml", L".storyboard", L".xib", L".nuspec", L".appxmanifest",
        nullptr
    };
    static const ExtBucketIndex txtIdx = [] {
        size_t n = 0;
        while (txt[n]) ++n;
        return ExtBucketIndex(txt, n);
    }();
    {
        const unsigned b = ExtBucket(e[1]);
        const unsigned short stop = (unsigned short)(txtIdx.begin[b] + txtIdx.count[b]);
        for (unsigned short k = txtIdx.begin[b]; k < stop; ++k)
            if (!_wcsicmp(e, txt[txtIdx.order[k]])) return K_TEXT;
    }

    if (HasPreviewHandler(path))
        return K_HANDLER;

    return K_FALLBACK;
}

/* ---------- WIC decode → Gdiplus::Bitmap (scaled) ---------- */

/* New PARGB bitmap, locked for writing with tightly packed top-down rows
   (w * 4 bytes), so decoders write straight into it: no temporary copy of the
   picture. The caller unlocks. */
static Gdiplus::Bitmap* NewLockedPargb(int w, int h, Gdiplus::BitmapData* bd)
{
    GdiplusEnsure();
    Gdiplus::Bitmap* bmp = CreateGdipBitmap(w, h, PixelFormat32bppPARGB);
    const Gdiplus::Rect r(0, 0, w, h);
    if (bmp && bmp->GetLastStatus() == Gdiplus::Ok &&
        bmp->LockBits(&r, Gdiplus::ImageLockModeWrite, PixelFormat32bppPARGB, bd) == Gdiplus::Ok) {
        if (bd->Scan0 && (long long)bd->Stride == (long long)w * 4) return bmp;
        bmp->UnlockBits(bd);
    }
    delete bmp;
    return nullptr;
}

/* The whole file in one sequential read, decoded from memory: the codecs'
   many small reads and seeks no longer reach the disk or the network. */
/* Stream for a WIC decode. Small files are copied into memory (one upfront
   read, no disk latency inside the decode); larger ones stream from disk —
   copying a 64 MB photo into an HGLOBAL first doubled the working set of
   every big-image preview for nothing, WIC buffers file streams itself. */
static IStream* FileToStream(const WCHAR* lp)
{
    IStream* s = nullptr;
    HANDLE h = CreateFileW(lp, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return nullptr;
    LARGE_INTEGER sz = {};
    /* 4 MiB covers typical phone/web photos in one sequential read; larger
       files still stream so a 40 MP RAW does not double the working set. */
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart <= (4 << 20)) {
        if (HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, (SIZE_T)sz.QuadPart)) {
            DWORD got = 0;
            BOOL ok = FALSE;
            if (void* p = GlobalLock(g)) {
                ok = ReadFile(h, p, sz.LowPart, &got, nullptr) && got == sz.LowPart;
                GlobalUnlock(g);
            }
            if (!ok || FAILED(CreateStreamOnHGlobal(g, TRUE, &s))) { GlobalFree(g); s = nullptr; }
        }
        CloseHandle(h);
        return s;
    }
    CloseHandle(h);
    SHCreateStreamOnFileEx(lp, STGM_READ | STGM_SHARE_DENY_NONE, FILE_ATTRIBUTE_NORMAL,
                           FALSE, nullptr, &s);
    return s;
}

/* orientOut: EXIF orientation taken from the already-open frame, so the old
   second decoder + CoCreateInstance per image disappear. */
static BOOL WicLoadScaled(const WCHAR* path, Gdiplus::Bitmap** out, int maxEdge, int* orientOut)
{
    *out = nullptr;
    if (orientOut) *orientOut = 0;
    /* The decoder returns a GDI+ Bitmap, even though the pixels are decoded by
       WIC. Do not rely on an earlier viewer startup path to initialize GDI+. */
    GdiplusEnsure();

    IWICImagingFactory* fac = WicFactory();
    if (!fac) return FALSE;

    WCHAR lp[LONG_PATH];
    if (!ToLongPath(path, lp, LONG_PATH)) return FALSE;
    IWICBitmapDecoder* dec = nullptr;
    HRESULT hr = E_FAIL;
    if (IStream* mem = FileToStream(lp)) {
        hr = fac->CreateDecoderFromStream(mem, nullptr, WICDecodeMetadataCacheOnDemand, &dec);
        mem->Release(); /* the decoder keeps its own reference */
    }
    if (FAILED(hr) || !dec) /* huge file, or a codec that wants the name */
        hr = fac->CreateDecoderFromFilename(lp, nullptr, GENERIC_READ,
            WICDecodeMetadataCacheOnDemand, &dec);
    if (FAILED(hr) || !dec) return FALSE;

    IWICBitmapFrameDecode* frame = nullptr;
    if (FAILED(dec->GetFrame(0, &frame)) || !frame) {
        dec->Release(); return FALSE;
    }

    UINT fw = 0, fh = 0;
    if (FAILED(frame->GetSize(&fw, &fh)) || fw == 0 || fh == 0) {
        frame->Release(); dec->Release(); return FALSE;
    }

    /* EXIF orientation from the same frame: header metadata only. */
    if (orientOut) {
        IWICMetadataQueryReader* qr = nullptr;
        if (SUCCEEDED(frame->GetMetadataQueryReader(&qr)) && qr) {
            PROPVARIANT pv;
            PropVariantInit(&pv);
            if (SUCCEEDED(qr->GetMetadataByName(L"System.Photo.Orientation", &pv))) {
                if (pv.vt == VT_UI2) *orientOut = (int)pv.uiVal;
                else if (pv.vt == VT_I2) *orientOut = (int)pv.iVal;
                else if (pv.vt == VT_UI4) *orientOut = (int)pv.ulVal;
                PropVariantClear(&pv);
            }
            qr->Release();
        }
    }

    UINT dw = fw, dh = fh;
    if (maxEdge > 0 && (fw > (UINT)maxEdge || fh > (UINT)maxEdge)) {
        const double scale = MinVal((double)maxEdge / (double)fw,
                                    (double)maxEdge / (double)fh);
        dw = MaxVal(1u, (UINT)((double)fw * scale));
        dh = MaxVal(1u, (UINT)((double)fh * scale));
    }
    IWICBitmapSource* src = frame; /* borrowed; do not Release until end path */
    IWICBitmapScaler* scaler = nullptr;
    IWICBitmapFlipRotator* rot1 = nullptr;
    IWICBitmapFlipRotator* rot2 = nullptr;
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

    /* EXIF orientation fused into the pipeline: chained flip/rotators replace
       the whole-bitmap RotateFlip pass the caller used to run per photo (and
       give hover cards and prefetch the same rotation for free). Rotations
       swap the output dimensions, so dw/dh follow the transform. */
    const int rot = orientOut ? *orientOut : 0;
    IWICBitmap* whole = nullptr;
    if (rot >= 3 && rot <= 8 && (ULONGLONG)dw * dh <= (64u << 20)) {
        /* A rotator reads its source in small column or reverse-row pieces,
           and a JPEG decoder restarts for each: decode once into memory. */
        IWICFormatConverter* pre = nullptr;
        if (SUCCEEDED(fac->CreateFormatConverter(&pre)) && pre &&
            SUCCEEDED(pre->Initialize(src, GUID_WICPixelFormat32bppPBGRA,
                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)) &&
            SUCCEEDED(fac->CreateBitmapFromSource(pre, WICBitmapCacheOnLoad, &whole)) && whole)
            src = whole;
        if (pre) pre->Release();
    }
    IWICBitmapSource* const upright = src;
    if (rot >= 2 && rot <= 8) {
        auto chain = [&](WICBitmapTransformOptions t) -> BOOL {
            IWICBitmapFlipRotator* f = nullptr;
            if (FAILED(fac->CreateBitmapFlipRotator(&f)) || !f) return FALSE;
            if (FAILED(f->Initialize(src, t))) { f->Release(); return FALSE; }
            src = f;
            if (!rot1) rot1 = f;
            else if (!rot2) rot2 = f;
            return TRUE;
        };
        BOOL applied = TRUE;
        switch (rot) {
        case 2: applied = chain(WICBitmapTransformFlipHorizontal); break;
        case 3: applied = chain(WICBitmapTransformRotate180); break;
        case 4: applied = chain(WICBitmapTransformFlipVertical); break;
        case 5: applied = chain(WICBitmapTransformRotate90) && chain(WICBitmapTransformFlipHorizontal); break;
        case 6: applied = chain(WICBitmapTransformRotate90); break;
        case 7: applied = chain(WICBitmapTransformRotate90) && chain(WICBitmapTransformFlipVertical); break;
        case 8: applied = chain(WICBitmapTransformRotate270); break;
        default: applied = FALSE; break;
        }
        if (applied) {
            if (rot >= 5) { const UINT t = dw; dw = dh; dh = t; } /* 90/270 rotate */
            if (orientOut) *orientOut = 0; /* baked into the pixels */
        } else {
            /* unusable transform: fall back to the caller's RotateFlip */
            if (rot1) { rot1->Release(); rot1 = nullptr; }
            if (rot2) { rot2->Release(); rot2 = nullptr; }
            src = upright;
        }
    }

    /* Calculate only after deciding whether scaling succeeded: the fallback
       dimensions can be much larger than the requested thumbnail. */
    const ULONGLONG stride64 = (ULONGLONG)dw * 4u;
    const ULONGLONG bytes64 = stride64 * (ULONGLONG)dh;
    if (dw <= INT_MAX && dh <= INT_MAX && stride64 <= INT_MAX &&
        bytes64 <= MAXDWORD && bytes64 <= (256ull << 20) &&
        SUCCEEDED(fac->CreateFormatConverter(&conv)) && conv &&
        SUCCEEDED(conv->Initialize(src, GUID_WICPixelFormat32bppPBGRA,
            WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {

        Gdiplus::BitmapData bd = {};
        if (Gdiplus::Bitmap* bmp = NewLockedPargb((int)dw, (int)dh, &bd)) {
            ok = SUCCEEDED(conv->CopyPixels(nullptr, (UINT)stride64, (UINT)bytes64, (BYTE*)bd.Scan0));
            bmp->UnlockBits(&bd);
            if (ok) *out = bmp;
            else delete bmp;
        }
    }

    if (conv) conv->Release();
    if (rot2) rot2->Release();
    if (rot1) rot1->Release();
    if (whole) whole->Release();
    if (scaler) scaler->Release();
    frame->Release();
    dec->Release();
    return ok;
}

/* GDI+ path (BMP/JPEG/PNG/GIF/TIFF/ICO/EMF/WMF/WebP on supported builds). */
static BOOL GdipLoadScaled(const WCHAR* path, Gdiplus::Bitmap** out, int maxEdge)
{
    *out = nullptr;
    GdiplusEnsure();

    WCHAR lp[LONG_PATH];
    if (!ToLongPath(path, lp, LONG_PATH)) return FALSE;
    Gdiplus::Bitmap* full = NewGdipBitmap(lp);
    if (!full || full->GetLastStatus() != Gdiplus::Ok) {
        delete full;
        /* Retry original spelling — GDI+ rejects \\?\ on some builds */
        if (wcscmp(lp, path) != 0) {
            full = NewGdipBitmap(path);
            if (!full || full->GetLastStatus() != Gdiplus::Ok) {
                delete full;
                return FALSE;
            }
        } else {
            return FALSE;
        }
    }

    const UINT fwU = full->GetWidth();
    const UINT fhU = full->GetHeight();
    if (!fwU || !fhU || fwU > (UINT)INT_MAX || fhU > (UINT)INT_MAX ||
        (ULONGLONG)fwU * fhU > (256ull << 20) / 4u) {
        delete full; return FALSE;
    }
    const int fw = (int)fwU;
    const int fh = (int)fhU;

    if (maxEdge <= 0 || (fw <= maxEdge && fh <= maxEdge)) {
        *out = full;
        return TRUE;
    }

    const double scale = MinVal((double)maxEdge / fw, (double)maxEdge / fh);
    const int dw = MaxVal(1, (int)(fw * scale));
    const int dh = MaxVal(1, (int)(fh * scale));

    Gdiplus::Bitmap* scaled = CreateGdipBitmap(dw, dh, PixelFormat32bppPARGB);
    if (!scaled || scaled->GetLastStatus() != Gdiplus::Ok) {
        delete scaled;
        *out = full;
        return TRUE;
    }

    Gdiplus::Graphics gfx(scaled);
    gfx.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    gfx.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
    gfx.DrawImage(full, 0, 0, dw, dh);
    /* a DrawImage copy carries no property items: move the EXIF orientation
       over, or the caller's orientOut sees 0 and photos show rotated */
    UINT psz = full->GetPropertyItemSize(PropertyTagOrientation);
    if (psz) {
        Gdiplus::PropertyItem* pi = (Gdiplus::PropertyItem*)HeapAlloc(GetProcessHeap(), 0, psz);
        if (pi) {
            if (full->GetPropertyItem(PropertyTagOrientation, psz, pi) == Gdiplus::Ok)
                scaled->SetPropertyItem(pi);
            HeapFree(GetProcessHeap(), 0, pi);
        }
    }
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
    if (!bits || stride != (size_t)w * 4u) return FALSE;
    Gdiplus::BitmapData bd = {};
    Gdiplus::Bitmap* bmp = NewLockedPargb(w, h, &bd);
    if (!bmp) return FALSE;
    memcpy(bd.Scan0, bits, stride * (size_t)h);
    bmp->UnlockBits(&bd);
    *out = bmp;
    return TRUE;
}

/* Force every alpha byte to 0xFF on a tightly packed BGRA buffer (stride = w*4).
   OR 0xFF000000 into dword pixels — SSE2 / NEON on the bulk, scalar tail. */
static void ForceOpaqueAlpha(BYTE* bits, size_t nbytes)
{
    size_t i = 0;
#if defined(_M_X64) || defined(_M_IX86)
    const __m128i a = _mm_set1_epi32((int)0xFF000000u);
    for (; i + 16 <= nbytes; i += 16) {
        __m128i v = _mm_loadu_si128((const __m128i*)(bits + i));
        _mm_storeu_si128((__m128i*)(bits + i), _mm_or_si128(v, a));
    }
#elif defined(_M_ARM64)
    const uint32x4_t a = vdupq_n_u32(0xFF000000u);
    for (; i + 16 <= nbytes; i += 16) {
        uint32x4_t v = vld1q_u32((const uint32_t*)(bits + i));
        vst1q_u32((uint32_t*)(bits + i), vorrq_u32(v, a));
    }
#endif
    for (; i + 4 <= nbytes; i += 4)
        bits[i + 3] = 0xFF;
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
    if (!dc) return FALSE;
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
    if (bm.bmHeight == INT_MIN) return FALSE;
    const int w = bm.bmWidth, h = bm.bmHeight < 0 ? -bm.bmHeight : bm.bmHeight;
    if (w < 1 || h < 1 || w > 4096 || h > 4096) return FALSE;

    const size_t stride = (size_t)w * 4;
    Gdiplus::BitmapData bd = {};
    Gdiplus::Bitmap* bmp = NewLockedPargb(w, h, &bd);
    if (!bmp) return FALSE;
    BYTE* bits = (BYTE*)bd.Scan0;
    BOOL alpha = FALSE;
    const BOOL ok = HbitmapBits32(hbmp, w, h, bits, stride, &alpha);
    if (ok && !alpha) /* widened 24-bpp content: make it opaque, not black */
        ForceOpaqueAlpha(bits, stride * (size_t)h);
    bmp->UnlockBits(&bd);
    if (ok) *out = bmp;
    else delete bmp;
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
        if (cm.bmHeight == INT_MIN) break;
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
                if (dc && GetDIBits(dc, ii.hbmMask, 0, (UINT)h, mb, &mbi, DIB_RGB_COLORS) == h) {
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
                if (dc) ReleaseDC(nullptr, dc);
                HeapFree(GetProcessHeap(), 0, mb);
            }
        }
        if (ok && !alpha)
            ForceOpaqueAlpha(bits, stride * (size_t)h);
        if (ok) ok = PargbFromBits(w, h, bits, stride, out);
        HeapFree(GetProcessHeap(), 0, bits);
    } while (0);

    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    if (ii.hbmMask)  DeleteObject(ii.hbmMask);
    return ok;
}

/* Multi-size .ico/.cur — GDI+/WIC often fail; extract the best icon frame. */
static BOOL LoadIconFile(const WCHAR* path, Gdiplus::Bitmap** out, int maxEdge,
                         BOOL allowShellFallback)
{
    *out = nullptr;
    GdiplusEnsure();
    const int want = maxEdge > 0 ? MinVal(maxEdge, 256) : 256;

    WCHAR lp[LONG_PATH];
    if (!ToLongPath(path, lp, LONG_PATH)) return FALSE;

    HICON hico = nullptr;
    UINT got = PrivateExtractIconsW(lp, 0, want, want, &hico, nullptr, 1, LR_DEFAULTCOLOR);
    if (!got || !hico) {
        if (hico) { DestroyIcon(hico); hico = nullptr; }
        hico = (HICON)LoadImageW(nullptr, lp, IMAGE_ICON, want, want,
                                 LR_LOADFROMFILE | LR_DEFAULTSIZE);
    }
    if (!hico && allowShellFallback) {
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

/* Process-local LRU of the last few full (provider-backed) Shell thumbnails.
   Avoids re-invoking Office/Adobe providers when the same file is hovered or
   previewed again within a short window. Cache-only / icon-only requests skip
   this path entirely. */
struct ShellThumbEntry {
    WCHAR path[LONG_PATH];
    int edge;
    Gdiplus::Bitmap* bmp;
    ULONGLONG tick;
    FILETIME written;       /* a modified file must not show its old picture */
};
/* 8 entries: hover storms covered without holding a dozen full thumbs. */
static ShellThumbEntry g_shellThumbLru[PEEK_SHELL_THUMB_LRU] = {};
static SRWLOCK g_shellThumbLock = SRWLOCK_INIT;

static Gdiplus::Bitmap* ShellThumbLruGet(const WCHAR* path, int edge)
{
    WIN32_FILE_ATTRIBUTE_DATA a = {};
    GetFileAttributesExW(path, GetFileExInfoStandard, &a);
    /* exclusive: a GDI+ bitmap cannot be cloned by two threads at once */
    AcquireSRWLockExclusive(&g_shellThumbLock);
    Gdiplus::Bitmap* hit = nullptr;
    for (auto& e : g_shellThumbLru) {
        if (e.bmp && e.edge >= edge && !_wcsicmp(e.path, path)
            && !CompareFileTime(&e.written, &a.ftLastWriteTime)) {
            /* Clone so the caller owns a private copy; the LRU keeps its own. */
            try { hit = e.bmp->Clone(0, 0, (INT)e.bmp->GetWidth(), (INT)e.bmp->GetHeight(),
                                     PixelFormat32bppPARGB); }
            catch (...) { hit = nullptr; }
            if (hit && hit->GetLastStatus() != Gdiplus::Ok) { delete hit; hit = nullptr; }
            e.tick = GetTickCount64();
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_shellThumbLock);
    return hit;
}

static void ShellThumbLruPut(const WCHAR* path, int edge, Gdiplus::Bitmap* src)
{
    if (!src || !path || !*path) return;
    const UINT sw = src->GetWidth(), sh = src->GetHeight();
    /* Skip caching multi-megapixel surfaces — the caller keeps *out; the LRU
       is only for quick re-hover / re-preview of typical 256–1280 thumbs. */
    if (!sw || !sh || (ULONGLONG)sw * sh > 1600000ull) return;
    Gdiplus::Bitmap* copy = nullptr;
    try { copy = src->Clone(0, 0, (INT)sw, (INT)sh, PixelFormat32bppPARGB); }
    catch (...) { copy = nullptr; }
    if (!copy || copy->GetLastStatus() != Gdiplus::Ok) { delete copy; return; }

    AcquireSRWLockExclusive(&g_shellThumbLock);
    int victim = 0;
    ULONGLONG oldest = g_shellThumbLru[0].tick;
    for (int i = 0; i < (int)_countof(g_shellThumbLru); ++i) {
        if (!g_shellThumbLru[i].bmp) { victim = i; break; }
        if (g_shellThumbLru[i].tick < oldest) { oldest = g_shellThumbLru[i].tick; victim = i; }
    }
    delete g_shellThumbLru[victim].bmp;
    g_shellThumbLru[victim].bmp = copy;
    WIN32_FILE_ATTRIBUTE_DATA a = {};
    GetFileAttributesExW(path, GetFileExInfoStandard, &a);
    g_shellThumbLru[victim].written = a.ftLastWriteTime;
    g_shellThumbLru[victim].edge = edge;
    g_shellThumbLru[victim].tick = GetTickCount64();
    wcsncpy_s(g_shellThumbLru[victim].path, path, _TRUNCATE);
    ReleaseSRWLockExclusive(&g_shellThumbLock);
}

/* Files whose provider produced no thumbnail: asking again only repeats the
   wait (Office/Adobe providers can take seconds to fail). */
static ULONGLONG g_thumbFail[32] = {};
static unsigned g_thumbFailNext = 0;

static ULONGLONG ShellThumbKey(const WCHAR* path)
{
    WIN32_FILE_ATTRIBUTE_DATA a = {};
    GetFileAttributesExW(path, GetFileExInfoStandard, &a);
    ULONGLONG k = 1469598103934665603ull; /* FNV-1a */
    for (; *path; ++path) k = (k ^ (ULONGLONG)*path) * 1099511628211ull;
    k = (k ^ a.ftLastWriteTime.dwLowDateTime) * 1099511628211ull;
    k = (k ^ a.ftLastWriteTime.dwHighDateTime) * 1099511628211ull;
    k = (k ^ a.nFileSizeLow) * 1099511628211ull;
    return k ? k : 1;
}

static BOOL ShellThumbFailed(ULONGLONG key)
{
    BOOL hit = FALSE;
    AcquireSRWLockShared(&g_shellThumbLock);
    for (const ULONGLONG k : g_thumbFail) if (k == key) { hit = TRUE; break; }
    ReleaseSRWLockShared(&g_shellThumbLock);
    return hit;
}

static void ShellThumbMarkFailed(ULONGLONG key)
{
    AcquireSRWLockExclusive(&g_shellThumbLock);
    g_thumbFail[g_thumbFailNext++ % _countof(g_thumbFail)] = key;
    ReleaseSRWLockExclusive(&g_shellThumbLock);
}

void ShellThumbCacheClear()
{
    AcquireSRWLockExclusive(&g_shellThumbLock);
    ZeroMemory(g_thumbFail, sizeof(g_thumbFail));
    for (auto& e : g_shellThumbLru) {
        delete e.bmp;
        e.bmp = nullptr;
        e.path[0] = 0;
        e.edge = 0;
        e.tick = 0;
    }
    ReleaseSRWLockExclusive(&g_shellThumbLock);
}

/* Explorer thumbnail cache — fast for PDF/Office/ICO/images (same as shell). */
BOOL LoadShellThumbnail(const WCHAR* path, Gdiplus::Bitmap** out, int maxEdge,
                        BOOL thumbOnly, BOOL cacheOnly, BOOL iconOnly)
{
    if (!out) return FALSE;
    *out = nullptr;
    if (!path || !path[0]) return FALSE;

    const int edge = maxEdge > 0 ? maxEdge : 1280;
    /* Full provider requests: try the process-local LRU first. */
    if (!cacheOnly && !iconOnly) {
        if (Gdiplus::Bitmap* hit = ShellThumbLruGet(path, edge)) {
            *out = hit;
            return TRUE;
        }
    }

    const BOOL provider = thumbOnly && !cacheOnly && !iconOnly;
    const ULONGLONG failKey = provider ? ShellThumbKey(path) : 0;
    if (provider && ShellThumbFailed(failKey)) return FALSE;

    IShellItem* psi = nullptr;
    if (FAILED(SHCreateItemFromParsingName(path, nullptr, IID_IShellItem, (void**)&psi)) || !psi)
        return FALSE;

    IShellItemImageFactory* fac = nullptr;
    HRESULT hr = psi->QueryInterface(IID_IShellItemImageFactory, (void**)&fac);
    psi->Release();
    if (FAILED(hr) || !fac) return FALSE;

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
    BOOL isIcon = iconOnly;
    if ((FAILED(hr) || !hbmp) && !thumbOnly && !iconOnly) {
        isIcon = TRUE;
        /* Smaller / icon-only fallback; release a partially returned bitmap. */
        if (hbmp) { DeleteObject(hbmp); hbmp = nullptr; }
        SIZE sz2 = { 256, 256 };
        hr = fac->GetImage(sz2, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &hbmp);
    }
    fac->Release();
    if (FAILED(hr) || !hbmp) {
        if (hbmp) DeleteObject(hbmp);
        if (provider && hr != E_PENDING) ShellThumbMarkFailed(failKey);
        return FALSE;
    }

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
    /* Remember full provider results so a later hover/preview is free. */
    if (!cacheOnly && !isIcon)
        ShellThumbLruPut(path, edge, bmp);
    *out = bmp;
    return TRUE;
}

static unsigned PsdBE32(const BYTE* p)
{
    return ((unsigned)p[0] << 24) | ((unsigned)p[1] << 16) |
           ((unsigned)p[2] << 8) | (unsigned)p[3];
}

static BOOL PsdReadAt(HANDLE file, ULONGLONG offset, void* dst, DWORD bytes)
{
    LARGE_INTEGER pos; pos.QuadPart = (LONGLONG)offset;
    if (!SetFilePointerEx(file, pos, nullptr, FILE_BEGIN)) return FALSE;
    BYTE* p = (BYTE*)dst;
    DWORD done = 0;
    while (done < bytes) {
        DWORD got = 0;
        if (!ReadFile(file, p + done, bytes - done, &got, nullptr) || !got) return FALSE;
        done += got;
    }
    return TRUE;
}

static bool ImageFileRead(void* ctx, unsigned long long off, void* dst, size_t bytes)
{
    HANDLE file = (HANDLE)ctx;
    BYTE* p = (BYTE*)dst;
    size_t done = 0;
    while (done < bytes) {
        if ((unsigned long long)done > 0x7FFFFFFFFFFFFFFFULL - off) return false;
        const DWORD chunk = (DWORD)MinVal(bytes - done, (size_t)MAXDWORD);
        if (!PsdReadAt(file, off + (unsigned long long)done, p + done, chunk)) return false;
        done += chunk;
    }
    return true;
}

static Gdiplus::Bitmap* DecodeEmbeddedImage(const void* data, size_t bytes, int maxEdge)
{
    if (!data || bytes < 8 || bytes > MAXDWORD) return nullptr;
    GdiplusEnsure();
    IStream* stream = SHCreateMemStream((const BYTE*)data, (UINT)bytes);
    if (!stream) return nullptr;
    Gdiplus::Bitmap* target = nullptr;
    auto scaleInto = [&](UINT sw, UINT sh, auto draw) -> Gdiplus::Bitmap* {
        if (!sw || !sh || sw > 32768 || sh > 32768) return nullptr;
        UINT dw = sw, dh = sh;
        if (maxEdge > 0 && (sw > (UINT)maxEdge || sh > (UINT)maxEdge)) {
            const double scale = MinVal((double)maxEdge / sw, (double)maxEdge / sh);
            dw = MaxVal(1u, (UINT)(sw * scale));
            dh = MaxVal(1u, (UINT)(sh * scale));
        }
        Gdiplus::Bitmap* out = CreateGdipBitmap((INT)dw, (INT)dh, PixelFormat32bppPARGB);
        if (!out || out->GetLastStatus() != Gdiplus::Ok) { delete out; return nullptr; }
        if (!draw(out, dw, dh, sw, sh)) { delete out; return nullptr; }
        return out;
    };
    /* WIC first: it scales JPEG while decoding (DCT), several times faster than
       a full GDI+ decode plus bicubic resample of a camera photo */
    {
        LARGE_INTEGER zero = {};
        stream->Seek(zero, STREAM_SEEK_SET, nullptr);
        IWICImagingFactory* fac = WicFactory();
        if (fac) {
            IWICBitmapDecoder* dec = nullptr;
            if (SUCCEEDED(fac->CreateDecoderFromStream(stream, nullptr,
                    WICDecodeMetadataCacheOnDemand, &dec)) && dec) {
                IWICBitmapFrameDecode* frame = nullptr;
                if (SUCCEEDED(dec->GetFrame(0, &frame)) && frame) {
                    UINT sw = 0, sh = 0;
                    frame->GetSize(&sw, &sh);
                    UINT dw = sw, dh = sh;
                    if (maxEdge > 0 && (sw > (UINT)maxEdge || sh > (UINT)maxEdge)) {
                        const double scale = MinVal((double)maxEdge / sw, (double)maxEdge / sh);
                        dw = MaxVal(1u, (UINT)(sw * scale));
                        dh = MaxVal(1u, (UINT)(sh * scale));
                    }
                    IWICBitmapScaler* scaler = nullptr;
                    IWICBitmapSource* from = frame;
                    if ((dw != sw || dh != sh) && SUCCEEDED(fac->CreateBitmapScaler(&scaler)) && scaler &&
                        SUCCEEDED(scaler->Initialize(frame, dw, dh, WICBitmapInterpolationModeFant)))
                        from = scaler;
                    IWICFormatConverter* conv = nullptr;
                    if (sw && sh && sw <= 32768 && sh <= 32768 && (from != frame || (dw == sw && dh == sh)) &&
                        SUCCEEDED(fac->CreateFormatConverter(&conv)) && conv &&
                        SUCCEEDED(conv->Initialize(from, GUID_WICPixelFormat32bppPBGRA,
                            WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
                        Gdiplus::Bitmap* out = CreateGdipBitmap((INT)dw, (INT)dh, PixelFormat32bppPARGB);
                        Gdiplus::BitmapData bd = {};
                        Gdiplus::Rect r(0, 0, (INT)dw, (INT)dh);
                        if (out && out->GetLastStatus() == Gdiplus::Ok &&
                            out->LockBits(&r, Gdiplus::ImageLockModeWrite, PixelFormat32bppPARGB, &bd) == Gdiplus::Ok) {
                            const UINT cb = (UINT)((ULONGLONG)bd.Stride * dh); /* no 32-bit wrap */
                            const HRESULT hr = conv->CopyPixels(nullptr, bd.Stride, cb, (BYTE*)bd.Scan0);
                            out->UnlockBits(&bd);
                            if (SUCCEEDED(hr)) { target = out; out = nullptr; }
                        }
                        delete out;
                    }
                    if (conv) conv->Release();
                    if (scaler) scaler->Release();
                    frame->Release();
                }
                dec->Release();
            }
        }
    }
    /* GDI+ next: whatever WIC could not take (it always decodes full size) */
    if (!target) {
        LARGE_INTEGER zero = {};
        stream->Seek(zero, STREAM_SEEK_SET, nullptr);
        Gdiplus::Bitmap* source = nullptr;
        try { source = new Gdiplus::Bitmap(stream, FALSE); }
        catch (...) { source = nullptr; }
        if (source && source->GetLastStatus() == Gdiplus::Ok) {
            const UINT sw = source->GetWidth(), sh = source->GetHeight();
            target = scaleInto(sw, sh, [&](Gdiplus::Bitmap* out, UINT dw, UINT dh, UINT sw, UINT sh) {
                Gdiplus::Graphics graphics(out);
                graphics.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
                return graphics.DrawImage(source, Gdiplus::Rect(0, 0, (INT)dw, (INT)dh),
                    0, 0, (INT)sw, (INT)sh, Gdiplus::UnitPixel) == Gdiplus::Ok;
            });
        }
        delete source;
    }
    /* EMF / WMF metafiles (charts, Excel pastes, logos — the common "PPTX with
       no pictures" case): neither GDI+ Bitmap nor WIC decode them, but GDI+
       plays a Metafile into any bitmap. */
    if (!target) {
        LARGE_INTEGER zero = {};
        stream->Seek(zero, STREAM_SEEK_SET, nullptr);
        Gdiplus::Metafile* mf = nullptr;
        try { mf = new Gdiplus::Metafile(stream, FALSE); }
        catch (...) { mf = nullptr; }
        if (mf && mf->GetLastStatus() == Gdiplus::Ok
            && mf->GetType() != Gdiplus::MetafileTypeInvalid) {
            UINT sw = mf->GetWidth(), sh = mf->GetHeight();
            /* metafiles can report 0 (no placeable header): fall back to the
               frame rectangle so charts still rasterize */
            if (!sw || !sh) {
                Gdiplus::RectF frame;
                if (mf->GetBounds(&frame, nullptr) == Gdiplus::Ok
                    && frame.Width > 0.5f && frame.Height > 0.5f) {
                    sw = (UINT)frame.Width;
                    sh = (UINT)frame.Height;
                }
            }
            target = scaleInto(sw, sh, [&](Gdiplus::Bitmap* out, UINT dw, UINT dh,
                                           UINT /*sw*/, UINT /*sh*/) {
                Gdiplus::Graphics g(out);
                g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
                g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
                g.Clear(Gdiplus::Color(255, 255, 255, 255));
                return g.DrawImage(mf, Gdiplus::Rect(0, 0, (INT)dw, (INT)dh)) == Gdiplus::Ok;
            });
        }
        delete mf;
    }
    stream->Release();
    return target;
}

/* OOXML presentation packages often carry docProps/thumbnail.jpeg. Prefer
   that embedded slide image when Explorer's cached thumbnail is unavailable;
   this avoids starting PowerPoint or its preview handler. */
BOOL LoadOoxPackageThumbnail(const WCHAR* path, Gdiplus::Bitmap** out, int maxEdge)
{
    if (!out || !path || !*path) return FALSE;
    *out = nullptr;
    WCHAR lp[LONG_PATH];
    if (!ToLongPath(path, lp, LONG_PATH)) return FALSE;
    HANDLE file = CreateFileW(lp, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS, nullptr);
    if (file == INVALID_HANDLE_VALUE) return FALSE;
    LARGE_INTEGER size = {};
    BOOL ok = FALSE;
    if (GetFileSizeEx(file, &size) && size.QuadPart > 0) {
        try {
            static const WCHAR* names[] = {
                L"docProps/thumbnail.jpeg", L"docProps/thumbnail.png",
                L"Thumbnails/thumbnail.png", L"Thumbnails/thumbnail.jpeg", nullptr
            };
            std::vector<OoxZipEntry> entries;
            std::string bytes;
            /* one central-directory pass for entries + the first candidate;
               the second pass below only runs when the first name missed */
            if (OoxZipEntriesMember(ImageFileRead, file, (unsigned long long)size.QuadPart,
                                    entries, names[0], bytes)) {
                const OoxZipEntry* hit = nullptr;
                for (const WCHAR** name = names; *name && !hit; ++name)
                    for (const OoxZipEntry& entry : entries)
                        if (!_wcsicmp(entry.name.c_str(), *name)
                            && entry.size >= 8 && entry.size <= (16u << 20)) { hit = &entry; break; }
                if (hit && !_wcsicmp(hit->name.c_str(), names[0])
                    && !bytes.empty() && bytes.size() == (size_t)hit->size) {
                    *out = DecodeEmbeddedImage(bytes.data(), bytes.size(), maxEdge);
                    ok = *out != nullptr;
                } else if (hit) {
                    std::string m;
                    if (OoxZipMember(ImageFileRead, file, (unsigned long long)size.QuadPart,
                                     hit->name, m) && m.size() == (size_t)hit->size) {
                        *out = DecodeEmbeddedImage(m.data(), m.size(), maxEdge);
                        ok = *out != nullptr;
                    }
                }
            }
        } catch (...) { ok = FALSE; }
    }
    CloseHandle(file);
    return ok;
}

/* PSD stores a JPEG preview as an Image Resource block (1033/1036). This is
   far cheaper than decoding Photoshop's layered composite and works even
   when Windows has no PSD codec. A normal GDI+ bitmap is returned, so the
   existing image viewer, zoom and film strip need no PSD-specific code. */
static bool ShrinkForRtf(const unsigned char* data, size_t n, unsigned maxEdge, std::string& out)
{
    /* runs on PicJobs threads too; on an STA caller this just fails harmlessly */
    struct Com {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ~Com() { if (SUCCEEDED(hr)) CoUninitialize(); }
    } com;
    Gdiplus::Bitmap* src = DecodeEmbeddedImage(data, n, (int)maxEdge);
    if (!src) return false;
    bool ok = false;
    const INT w = (INT)src->GetWidth(), h = (INT)src->GetHeight();
    Gdiplus::Bitmap* flat = CreateGdipBitmap(w, h, PixelFormat24bppRGB);
    IStream* stream = nullptr;
    if (flat && flat->GetLastStatus() == Gdiplus::Ok &&
        SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &stream))) {
        Gdiplus::Graphics g(flat);
        g.Clear(Gdiplus::Color(255, 255, 255, 255));
        g.DrawImage(src, 0, 0, w, h);
        static const CLSID jpeg = { 0x557cf401, 0x1a04, 0x11d3, { 0x9a, 0x73, 0, 0, 0xf8, 0x1e, 0xf3, 0x2e } };
        /* explicit quality: the GDI+ default (~75) smears slide text */
        Gdiplus::EncoderParameters ep;
        ep.Count = 1;
        ep.Parameter[0].Guid = Gdiplus::EncoderQuality;
        ep.Parameter[0].Type = Gdiplus::EncoderParameterValueTypeLong;
        ep.Parameter[0].NumberOfValues = 1;
        const ULONG q = 85;
        ep.Parameter[0].Value = (void*)&q;
        STATSTG st = {};
        HGLOBAL mem = nullptr;
        if (flat->Save(stream, &jpeg, &ep) == Gdiplus::Ok &&
            SUCCEEDED(stream->Stat(&st, STATFLAG_NONAME)) && st.cbSize.QuadPart > 0 &&
            st.cbSize.QuadPart < (4u << 20) && SUCCEEDED(GetHGlobalFromStream(stream, &mem))) {
            if (const char* p = (const char*)GlobalLock(mem)) {
                try { out.assign(p, (size_t)st.cbSize.QuadPart); ok = true; } catch (...) { }
                GlobalUnlock(mem);
            }
        }
    }
    if (stream) stream->Release();
    delete flat;
    delete src;
    return ok;
}

static BOOL LoadPsdThumbnail(const WCHAR* path, Gdiplus::Bitmap** out, int maxEdge)
{
    if (!out || !path || !*path) return FALSE;
    *out = nullptr;
    WCHAR lp[LONG_PATH];
    if (!ToLongPath(path, lp, LONG_PATH)) return FALSE;
    HANDLE file = CreateFileW(lp, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS, nullptr);
    if (file == INVALID_HANDLE_VALUE) return FALSE;
    LARGE_INTEGER fileSize = {};
    BOOL ok = FALSE;
    do {
        if (!GetFileSizeEx(file, &fileSize) || fileSize.QuadPart < 42) break;
        BYTE head[30] = {};
        if (!PsdReadAt(file, 0, head, sizeof(head)) || memcmp(head, "8BPS", 4) ||
            head[4] != 0 || head[5] != 1) break; /* PSD v1; PSB uses different lengths */
        const ULONGLONG colorLen = PsdBE32(head + 26);
        ULONGLONG pos = 30ull + colorLen;
        if (pos > (ULONGLONG)fileSize.QuadPart - 4) break;
        BYTE lenBuf[4] = {};
        if (!PsdReadAt(file, pos, lenBuf, 4)) break;
        const ULONGLONG resourcesLen = PsdBE32(lenBuf);
        pos += 4;
        if (resourcesLen > (ULONGLONG)fileSize.QuadPart - pos) break;
        const ULONGLONG end = pos + resourcesLen;
        for (unsigned blocks = 0; pos + 12 <= end && blocks < 65536; ++blocks) {
            BYTE bh[7] = {};
            if (!PsdReadAt(file, pos, bh, sizeof(bh))) break;
            if (memcmp(bh, "8BIM", 4) && memcmp(bh, "MeSa", 4)) break;
            const unsigned id = ((unsigned)bh[4] << 8) | bh[5];
            const unsigned nameLen = bh[6];
            const ULONGLONG namePadded = (1ull + nameLen + 1ull) & ~1ull;
            const ULONGLONG sizePos = pos + 6ull + namePadded;
            if (sizePos + 4 > end) break;
            BYTE sizeBuf[4] = {};
            if (!PsdReadAt(file, sizePos, sizeBuf, 4)) break;
            const ULONGLONG dataLen = PsdBE32(sizeBuf);
            const ULONGLONG dataPos = sizePos + 4;
            if (dataLen > end - dataPos) break;
            if ((id == 1033 || id == 1036) && dataLen >= 28) {
                BYTE th[28] = {};
                if (PsdReadAt(file, dataPos, th, sizeof(th))) {
                    const unsigned format = PsdBE32(th);
                    const unsigned width = PsdBE32(th + 4);
                    const unsigned height = PsdBE32(th + 8);
                    const unsigned rowBytes = PsdBE32(th + 12);
                    const unsigned totalSize = PsdBE32(th + 16);
                    const unsigned compressed = PsdBE32(th + 20);
                    const unsigned bitsPerPixel = ((unsigned)th[24] << 8) | th[25];
                    const unsigned planes = ((unsigned)th[26] << 8) | th[27];
                    if (width && height && width <= 32768 && height <= 32768 &&
                        (unsigned long long)width * height <= 16000000ull) {
                        if (format == 1 && compressed >= 4 && compressed <= (32u << 20) &&
                            compressed <= dataLen - 28) {
                            std::vector<BYTE> jpeg;
                            try { jpeg.resize(compressed); }
                            catch (...) { break; }
                            if (!PsdReadAt(file, dataPos + 28, jpeg.data(), compressed)) break;
                            *out = DecodeEmbeddedImage(jpeg.data(), jpeg.size(), maxEdge);
                            ok = *out != nullptr;
                            if (ok) break;
                        } else if (format == 0 && bitsPerPixel == 24 && planes == 1 &&
                                   (unsigned long long)width * height <= 4000000ull &&
                                   rowBytes >= (unsigned long long)width * 3ull &&
                                   (unsigned long long)rowBytes * height <= totalSize &&
                                   totalSize <= dataLen - 28 && totalSize <= (12u << 20)) {
                            /* Photoshop's alternate thumbnail resource stores
                               uncompressed top-down RGB. Convert it once to the
                               same opaque PARGB surface as JPEG thumbnails. */
                            const size_t srcBytes = (size_t)rowBytes * height;
                            const size_t dstStride = (size_t)width * 4u;
                            if (height <= SIZE_MAX / dstStride && srcBytes <= 12u << 20) {
                                std::vector<BYTE> rgb, bgra;
                                try { rgb.resize(srcBytes); bgra.resize(dstStride * height); }
                                catch (...) { break; }
                                if (!PsdReadAt(file, dataPos + 28, rgb.data(), (DWORD)srcBytes)) break;
                                for (unsigned y = 0; y < height; ++y) {
                                    const BYTE* src = rgb.data() + (size_t)y * rowBytes;
                                    BYTE* dst = bgra.data() + (size_t)y * dstStride;
                                    unsigned x = 0;
#if defined(_M_X64) || defined(_M_IX86)
                                    /* 4 RGB triplets → 4 BGRA pixels (16 B out) per step.
                                       Scalar gather of 12 input bytes; store via SSE2. */
                                    for (; x + 4 <= width; x += 4) {
                                        const BYTE* s = src + (size_t)x * 3;
                                        alignas(16) BYTE pix[16] = {
                                            s[2], s[1], s[0], 0xFF,
                                            s[5], s[4], s[3], 0xFF,
                                            s[8], s[7], s[6], 0xFF,
                                            s[11], s[10], s[9], 0xFF
                                        };
                                        _mm_storeu_si128((__m128i*)(dst + (size_t)x * 4),
                                                         _mm_load_si128((const __m128i*)pix));
                                    }
#elif defined(_M_ARM64)
                                    for (; x + 4 <= width; x += 4) {
                                        const BYTE* s = src + (size_t)x * 3;
                                        const uint8_t pix[16] = {
                                            s[2], s[1], s[0], 0xFF,
                                            s[5], s[4], s[3], 0xFF,
                                            s[8], s[7], s[6], 0xFF,
                                            s[11], s[10], s[9], 0xFF
                                        };
                                        vst1q_u8(dst + (size_t)x * 4, vld1q_u8(pix));
                                    }
#endif
                                    for (; x < width; ++x) {
                                        dst[(size_t)x * 4] = src[(size_t)x * 3 + 2];
                                        dst[(size_t)x * 4 + 1] = src[(size_t)x * 3 + 1];
                                        dst[(size_t)x * 4 + 2] = src[(size_t)x * 3];
                                        dst[(size_t)x * 4 + 3] = 0xFF;
                                    }
                                }
                                Gdiplus::Bitmap* raw = nullptr;
                                if (PargbFromBits((int)width, (int)height, bgra.data(), dstStride, &raw)) {
                                    const UINT edge = maxEdge > 0 ? (UINT)maxEdge : 0u;
                                    const UINT largest = std::max(width, height);
                                    if (edge && largest > edge) {
                                        const double scale = (double)edge / largest;
                                        const UINT dw = std::max(1u, (UINT)(width * scale));
                                        const UINT dh = std::max(1u, (UINT)(height * scale));
                                        Gdiplus::Bitmap* scaled = CreateGdipBitmap((INT)dw, (INT)dh, PixelFormat32bppPARGB);
                                        if (scaled && scaled->GetLastStatus() == Gdiplus::Ok) {
                                            Gdiplus::Graphics graphics(scaled);
                                            graphics.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
                                            if (graphics.DrawImage(raw, Gdiplus::Rect(0, 0, (INT)dw, (INT)dh),
                                                0, 0, (INT)width, (INT)height, Gdiplus::UnitPixel) == Gdiplus::Ok) {
                                                delete raw; raw = scaled;
                                            } else { delete scaled; }
                                        } else delete scaled;
                                    }
                                    if (raw && raw->GetLastStatus() == Gdiplus::Ok) { *out = raw; ok = TRUE; }
                                    else delete raw;
                                }
                            }
                            if (ok) break;
                        }
                    }
                }
            }
            pos = dataPos + dataLen + (dataLen & 1ull);
        }
    } while (false);
    CloseHandle(file);
    return ok;
}

/* resample src into a fresh PARGB bitmap of tw x th (quality bicubic) */
static Gdiplus::Bitmap* ScaleGdip(Gdiplus::Bitmap* src, UINT tw, UINT th)
{
    if (!src || !tw || !th) return nullptr;
    Gdiplus::Bitmap* dst = CreateGdipBitmap((INT)tw, (INT)th, PixelFormat32bppPARGB);
    if (!dst || dst->GetLastStatus() != Gdiplus::Ok) { delete dst; return nullptr; }
    Gdiplus::Graphics g(dst);
    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    g.DrawImage(src, Gdiplus::Rect(0, 0, (INT)tw, (INT)th),
                0, 0, (INT)src->GetWidth(), (INT)src->GetHeight(), Gdiplus::UnitPixel);
    if (dst->GetLastStatus() != Gdiplus::Ok) { delete dst; return nullptr; }
    return dst;
}

/* downscale a decoded bitmap to the decode edge; returns src untouched when
   it already fits (caller owns whatever comes back) */
static Gdiplus::Bitmap* FitEdgePargb(Gdiplus::Bitmap* src, int maxEdge)
{
    if (!src || maxEdge <= 0) return src;
    const UINT w = src->GetWidth(), h = src->GetHeight();
    const UINT largest = w > h ? w : h;
    if (largest <= (UINT)maxEdge) return src;
    const double s = (double)maxEdge / largest;
    Gdiplus::Bitmap* dst = ScaleGdip(src,
        std::max<UINT>(1u, (UINT)(w * s + 0.5)), std::max<UINT>(1u, (UINT)(h * s + 0.5)));
    if (!dst) return src;
    delete src;
    return dst;
}

/* ---------- EMF/WMF and CBZ ---------- */

static bool ReadAt(void* ctx, unsigned long long off, void* dst, size_t n); /* below */

/* GDI+ plays metafiles; WIC has no codec for either. Vectors render into a
   bitmap at the decode edge, so fit-to-window stays crisp instead of
   upscaling a 72-dpi raster, and every repaint blits cached pixels. */
static BOOL LoadMetafileRaster(const WCHAR* path, Gdiplus::Bitmap** out, int maxEdge)
{
    GdiplusEnsure();
    WCHAR lp[LONG_PATH];
    if (!ToLongPath(path, lp, LONG_PATH)) return FALSE;
    Gdiplus::Metafile mf(lp);
    if (mf.GetLastStatus() != Gdiplus::Ok) return FALSE;
    const UINT nw = mf.GetWidth(), nh = mf.GetHeight();
    if (!nw || !nh || nw > (1u << 16) || nh > (1u << 16)) return FALSE;
    const UINT edge = maxEdge > 0 ? (UINT)maxEdge : 2048u;
    const double s = (double)edge / (double)(nw > nh ? nw : nh);
    ULONGLONG w = (ULONGLONG)(nw * s + 0.5), h = (ULONGLONG)(nh * s + 0.5);
    if (!w) w = 1;
    if (!h) h = 1;
    if (w * h > 24ull << 20) { /* degenerate shapes cannot blow the bitmap */
        const double k = sqrt((24.0 * 1024.0 * 1024.0) / (double)(w * h));
        w = (ULONGLONG)(w * k) | 1;
        h = (ULONGLONG)(h * k) | 1;
    }
    Gdiplus::Bitmap* bmp = CreateGdipBitmap((INT)w, (INT)h, PixelFormat32bppPARGB);
    if (!bmp || bmp->GetLastStatus() != Gdiplus::Ok) { delete bmp; return FALSE; }
    {
        Gdiplus::Graphics g(bmp);
        g.Clear(Gdiplus::Color(255, 255, 255, 255)); /* metafile art assumes paper */
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
        g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        if (g.DrawImage(&mf, Gdiplus::Rect(0, 0, (INT)w, (INT)h)) != Gdiplus::Ok ||
            bmp->GetLastStatus() != Gdiplus::Ok) {
            delete bmp;
            return FALSE;
        }
    }
    *out = bmp;
    return TRUE;
}

static BOOL CbmImageEntry(const std::wstring& name)
{
    static const WCHAR* exts[] = { L".png", L".jpg", L".jpeg", L".jfif", L".bmp", L".gif", nullptr };
    const WCHAR* e = PathFindExtensionW(name.c_str());
    if (!e || !*e) return FALSE;
    for (int i = 0; exts[i]; ++i)
        if (!_wcsicmp(e, exts[i])) return TRUE;
    return FALSE;
}

/* decode an in-memory image and scale to the decode edge. FromStream keeps
   the stream referenced for the bitmap's lifetime, so the pixels always land
   in a fresh PARGB copy (resampled to the decode edge) and the stream-backed
   source never outlives this function. */
static BOOL DecodeMemImage(const std::string& data, Gdiplus::Bitmap** out, int maxEdge)
{
    GdiplusEnsure();
    if (data.size() < 8 || data.size() > (48u << 20)) return FALSE;
    IStream* st = SHCreateMemStream((const BYTE*)data.data(), (UINT)data.size());
    if (!st) return FALSE;
    Gdiplus::Bitmap* src = Gdiplus::Bitmap::FromStream(st);
    BOOL ok = FALSE;
    if (src && src->GetLastStatus() == Gdiplus::Ok) {
        const UINT w = src->GetWidth(), h = src->GetHeight();
        UINT tw = w, th = h;
        if (maxEdge > 0) {
            const UINT largest = w > h ? w : h;
            if (largest > (UINT)maxEdge) {
                const double s = (double)maxEdge / largest;
                tw = std::max<UINT>(1u, (UINT)(w * s + 0.5));
                th = std::max<UINT>(1u, (UINT)(h * s + 0.5));
            }
        }
        Gdiplus::Bitmap* dst = ScaleGdip(src, tw, th);
        if (dst) { *out = dst; ok = TRUE; }
    }
    delete src;
    st->Release();
    return ok;
}

/* CBZ page decode. Members are filtered to image extensions and ordered
   naturally (StrCmpLogicalW), like Explorer sorts files — zero-padded names
   and plain names both read in the right order. */
BOOL LoadCbzPage(const WCHAR* path, int page, Gdiplus::Bitmap** out, int maxEdge, int* count)
{
    if (count) *count = 0;
    if (!out || !path || !path[0]) return FALSE;
    *out = nullptr;
    WCHAR lp[LONG_PATH];
    if (!ToLongPath(path, lp, LONG_PATH)) return FALSE;
    HANDLE h = CreateFileW(lp, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    BOOL ok = FALSE;
    LARGE_INTEGER sz;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart <= (2ull << 30)) {
        std::vector<OoxZipEntry> entries;
        if (OoxZipEntries(ReadAt, h, (unsigned long long)sz.QuadPart, entries)) {
            std::vector<const OoxZipEntry*> pages;
            for (const OoxZipEntry& e : entries)
                if (!e.isDir && e.size && e.size <= (48u << 20) && CbmImageEntry(e.name))
                    pages.push_back(&e);
            if (pages.size() > 1)
                std::sort(pages.begin(), pages.end(),
                          [](const OoxZipEntry* a, const OoxZipEntry* b) {
                              return StrCmpLogicalW(a->name.c_str(), b->name.c_str()) < 0;
                          });
            if (count) *count = (int)pages.size();
            if (!pages.empty()) {
                if (page < 0) page = 0;
                if (page >= (int)pages.size()) page = (int)pages.size() - 1;
                std::string data;
                if (OoxZipMember(ReadAt, h, (unsigned long long)sz.QuadPart,
                                 pages[(size_t)page]->name, data))
                    ok = DecodeMemImage(data, out, maxEdge);
            }
        }
    }
    CloseHandle(h);
    return ok;
}

/* ---------- TGA and PCX (own decoders; WIC and GDI+ have neither) ---------- */

/* expand one source pixel (cpp bytes) to BGRA; colormapped pixels address
   the pre-expanded map with an absolute index minus cmapFirst, grayscale
   duplicates the channel */
static void TgaPixel(const BYTE* s, unsigned cpp, bool colormapped, bool gray,
                     const BYTE* cmap, unsigned cmapLen, unsigned cmapFirst,
                     BYTE desc, BYTE* dst4)
{
    if (colormapped) {
        const unsigned idx = cpp == 1 ? s[0] : (unsigned)s[0] | (unsigned)s[1] << 8;
        if (idx >= cmapFirst && idx - cmapFirst < cmapLen)
            memcpy(dst4, cmap + (size_t)(idx - cmapFirst) * 4, 4);
        else
            memset(dst4, 0, 4);
        return;
    }
    if (gray || cpp == 1) {
        dst4[0] = dst4[1] = dst4[2] = s[0];
        dst4[3] = 255;
        return;
    }
    dst4[0] = s[0];                                   /* B */
    dst4[1] = s[1];                                   /* G */
    if (cpp == 2) {                                   /* 15/16-bit 5-5-5(-1) */
        const unsigned v = (unsigned)s[0] | (unsigned)s[1] << 8;
        dst4[0] = (BYTE)(v & 0x1F) * 255 / 31;
        dst4[1] = (BYTE)((v >> 5) & 0x1F) * 255 / 31;
        dst4[2] = (BYTE)((v >> 10) & 0x1F) * 255 / 31;
        dst4[3] = 255;                                /* 1-bit alpha: opaque preview */
        return;
    }
    dst4[2] = s[2];                                   /* R */
    /* trust alpha only when declared AND a fourth byte is in bounds
       (24-bpp pixels carry none — callers check src + cpp) */
    dst4[3] = (cpp == 4 && (desc & 0x0F)) ? s[3] : 255;
}

static BOOL LoadTgaFile(const WCHAR* path, Gdiplus::Bitmap** out, int maxEdge)
{
    WCHAR lp[LONG_PATH];
    if (!ToLongPath(path, lp, LONG_PATH)) return FALSE;
    HANDLE h = CreateFileW(lp, GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    BOOL ok = FALSE;
    LARGE_INTEGER sz;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 18 && sz.QuadPart <= (64u << 20)) {
        std::vector<BYTE> f((size_t)sz.QuadPart);
        DWORD got = 0;
        if (ReadFile(h, f.data(), (DWORD)sz.QuadPart, &got, nullptr) && got == f.size()) {
            const BYTE idLen = f[0], cmapType = f[1], imgType = f[2];
            const unsigned cmapFirst = (unsigned)f[3] | (unsigned)f[4] << 8;
            const unsigned cmapLen = (unsigned)f[5] | (unsigned)f[6] << 8;
            const unsigned cmapBpp = f[7];
            const unsigned w = (unsigned)f[12] | (unsigned)f[13] << 8;
            const unsigned hpx = (unsigned)f[14] | (unsigned)f[15] << 8;
            const unsigned bpp = f[16];
            const BYTE desc = f[17];
            do {
                unsigned cpp = 0;
                if (bpp == 8) cpp = 1;
                else if (bpp == 15 || bpp == 16) cpp = 2;
                else if (bpp == 24) cpp = 3;
                else if (bpp == 32) cpp = 4;
                else break;
                const bool colormapped = imgType == 1 || imgType == 9;
                const bool gray = imgType == 3 || imgType == 11;
                if (imgType != 2 && imgType != 3 && imgType != 10 && !colormapped && !gray) break;
                if (colormapped && cpp != 1 && cpp != 2) break;
                if (w < 1 || hpx < 1 || (ULONGLONG)w * hpx > 16ull << 20) break;

                /* The color map follows the ID field for EVERY type (a type 2
                   with a map is legal, it just does not use it), so it is
                   always skipped. Indexed pixels address it with an absolute
                   index minus cmapFirst. */
                size_t at = 18u + idLen;
                std::vector<BYTE> cmap;
                if (cmapType == 1 && cmapLen) {
                    const unsigned ce = cmapBpp >= 32 ? 4 : cmapBpp >= 24 ? 3 : 2;
                    if (at + (size_t)cmapLen * ce > f.size()) break;
                    if (cmapBpp >= 15) {
                        cmap.resize((size_t)cmapLen * 4);
                        for (unsigned i = 0; i < cmapLen; ++i) {
                            const BYTE* e = f.data() + at + (size_t)i * ce;
                            BYTE r, g, b;
                            if (ce == 2) {
                                const unsigned v = (unsigned)e[0] | (unsigned)e[1] << 8;
                                r = (BYTE)((v >> 10) & 0x1F) * 255 / 31;
                                g = (BYTE)((v >> 5) & 0x1F) * 255 / 31;
                                b = (BYTE)(v & 0x1F) * 255 / 31;
                            } else {
                                b = e[0]; g = e[1]; r = e[2];   /* maps are BGR(A) */
                            }
                            cmap[i * 4] = b; cmap[i * 4 + 1] = g;
                            cmap[i * 4 + 2] = r; cmap[i * 4 + 3] = 255;
                        }
                    } else if (colormapped) break;  /* indexable but undecodable map */
                    /* the map follows the ID field for EVERY type: skip its
                       bytes even when this image does not use it */
                    at += (size_t)cmapLen * ce;
                } else if (colormapped) break;

                const bool rle = imgType >= 9;
                const bool topDown = (desc & 0x20) != 0;
                const size_t rowBytes = (size_t)w * 4;
                /* every pixel is written before PargbFromBits runs (decode
                   requires dst == total), so skip zero-filling up to 64 MB */
                const std::unique_ptr<BYTE[]> bgra(new BYTE[rowBytes * (size_t)hpx]);
                BYTE cur[4] = {};
                unsigned rep = 0;
                size_t src = at, dst = 0;
                const size_t total = (size_t)w * hpx;
                auto put = [&](const BYTE* px4) {
                    const size_t row = topDown ? dst / w : hpx - 1 - dst / w;
                    memcpy(&bgra[row * rowBytes + (dst % w) * 4], px4, 4);
                    ++dst;
                };
                while (dst < total) {
                    if (rep) { put(cur); --rep; continue; }
                    if (rle) {
                        if (src + 1 > f.size()) break;
                        const BYTE pkt = f[src++];
                        const unsigned cnt = (unsigned)(pkt & 0x7F) + 1;
                        if (src + cpp > f.size()) break;
                        TgaPixel(f.data() + src, cpp, colormapped, gray,
                                 cmap.data(), cmapLen, cmapFirst, desc, cur);
                        src += cpp;
                        if (pkt & 0x80) {              /* RL packet: repeat */
                            put(cur);
                            rep = cnt - 1;
                            continue;
                        }
                        put(cur);                       /* raw packet: first pixel */
                        for (unsigned k = 1; k < cnt && dst < total; ++k) {
                            if (src + cpp > f.size()) break;
                            TgaPixel(f.data() + src, cpp, colormapped, gray,
                                     cmap.data(), cmapLen, cmapFirst, desc, cur);
                            src += cpp;
                            put(cur);
                        }
                        continue;
                    }
                    if (src + cpp > f.size()) break;
                    TgaPixel(f.data() + src, cpp, colormapped, gray,
                             cmap.data(), cmapLen, cmapFirst, desc, cur);
                    src += cpp;
                    put(cur);
                }
                if (dst == total &&
                    PargbFromBits((int)w, (int)hpx, bgra.get(), rowBytes, out)) {
                    *out = FitEdgePargb(*out, maxEdge);
                    ok = TRUE;
                }
            } while (false);
        }
    }
    CloseHandle(h);
    return ok;
}

static BOOL LoadPcxFile(const WCHAR* path, Gdiplus::Bitmap** out, int maxEdge)
{
    WCHAR lp[LONG_PATH];
    if (!ToLongPath(path, lp, LONG_PATH)) return FALSE;
    HANDLE h = CreateFileW(lp, GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    BOOL ok = FALSE;
    LARGE_INTEGER sz;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 128 && sz.QuadPart <= (64u << 20)) {
        std::vector<BYTE> f((size_t)sz.QuadPart);
        DWORD got = 0;
        if (ReadFile(h, f.data(), (DWORD)sz.QuadPart, &got, nullptr) && got == f.size()) {
            do {
                if (f[0] != 0x0A || f[2] != 1) break;   /* PCX, RLE-encoded */
                const auto le16 = [&f](size_t at) -> unsigned {
                    return (unsigned)f[at] | (unsigned)f[at + 1] << 8;
                };
                const unsigned xmin = le16(4), ymin = le16(6);
                const unsigned xmax = le16(8), ymax = le16(10);
                const unsigned planes = f[65], bpl = le16(66);
                const unsigned w = xmax - xmin + 1, hpx = ymax - ymin + 1;
                const unsigned bpp = f[3];
                /* 8-bpp planes carry w bytes per plane; the (w+7)/8 floor only
                   covers 1-bpp — a short bpl would read past the row buffer */
                const unsigned minBpl = bpp == 8 ? w : (w + 7) / 8;
                if (!w || !hpx || w > 20000 || hpx > 20000 ||
                    (ULONGLONG)w * hpx > 16ull << 20 || bpl < minBpl || bpl > 8192) break;
                const bool rgb24 = planes == 3 && bpp == 8;
                const bool pal8 = planes == 1 && bpp == 8;
                const bool mono = planes == 1 && bpp == 1;
                if (!rgb24 && !pal8 && !mono) break;

                BYTE pal[256][3];
                if (rgb24) {
                    /* rows carry the channels themselves */
                } else if (pal8 && f.size() >= 769 && f[f.size() - 769] == 0x0C) {
                    for (unsigned i = 0; i < 256; ++i) {
                        const size_t at = f.size() - 768 + (size_t)i * 3;
                        pal[i][0] = f[at]; pal[i][1] = f[at + 1]; pal[i][2] = f[at + 2];
                    }
                } else if (mono) {
                    for (unsigned i = 0; i < 16; ++i) {   /* EGA palette in header */
                        pal[i][0] = f[16 + i * 3 + 2];
                        pal[i][1] = f[16 + i * 3 + 1];
                        pal[i][2] = f[16 + i * 3];
                    }
                    for (unsigned i = 16; i < 256; ++i) {
                        pal[i][0] = pal[i][1] = pal[i][2] = (BYTE)i;
                    }
                } else {                                 /* palette missing: gray ramp */
                    for (unsigned i = 0; i < 256; ++i)
                        pal[i][0] = pal[i][1] = pal[i][2] = (BYTE)i;
                }

                /* RLE-decode the whole raster: planes * bpl bytes per row */
                const size_t rowRaw = (size_t)planes * bpl;
                const size_t rawBytes = rowRaw * (size_t)hpx;
                const std::unique_ptr<BYTE[]> raw(new BYTE[rawBytes]);
                size_t src = 128, dst = 0;
                while (dst < rawBytes) {
                    if (src >= f.size()) break;
                    const BYTE b = f[src++];
                    unsigned run = 1;
                    BYTE v = b;
                    if ((b & 0xC0) == 0xC0) {
                        if (src >= f.size()) break;
                        run = (unsigned)(b & 0x3F);
                        v = f[src++];
                    }
                    if (run > rawBytes - dst) run = (unsigned)(rawBytes - dst);
                    memset(&raw[dst], v, run);
                    dst += run;
                }
                if (dst != rawBytes) break;

                const size_t rowBytes = (size_t)w * 4;
                const std::unique_ptr<BYTE[]> bgra(new BYTE[rowBytes * (size_t)hpx]);
                for (unsigned y = 0; y < hpx; ++y) {
                    const BYTE* row = &raw[(size_t)y * rowRaw];
                    BYTE* out4 = &bgra[(size_t)y * rowBytes];
                    if (rgb24) {
                        for (unsigned x = 0; x < w; ++x) {
                            out4[x * 4]     = row[(size_t)2 * bpl + x]; /* B */
                            out4[x * 4 + 1] = row[(size_t)bpl + x];     /* G */
                            out4[x * 4 + 2] = row[x];                   /* R */
                            out4[x * 4 + 3] = 255;
                        }
                    } else if (pal8) {
                        for (unsigned x = 0; x < w; ++x) {
                            out4[x * 4]     = pal[row[x]][2];
                            out4[x * 4 + 1] = pal[row[x]][1];
                            out4[x * 4 + 2] = pal[row[x]][0];
                            out4[x * 4 + 3] = 255;
                        }
                    } else {                                 /* 1-bit */
                        for (unsigned x = 0; x < w; ++x) {
                            const unsigned idx = row[x >> 3] >> (7 - (x & 7)) & 1;
                            out4[x * 4]     = pal[idx][2];
                            out4[x * 4 + 1] = pal[idx][1];
                            out4[x * 4 + 2] = pal[idx][0];
                            out4[x * 4 + 3] = 255;
                        }
                    }
                }
                if (PargbFromBits((int)w, (int)hpx, bgra.get(), rowBytes, out)) {
                    *out = FitEdgePargb(*out, maxEdge);
                    ok = TRUE;
                }
            } while (false);
        }
    }
    CloseHandle(h);
    return ok;
}

static BOOL LoadImageFileInternal(const WCHAR* path, Gdiplus::Bitmap** out,
                                  int maxEdge, BOOL allowShellFallback, int* orientOut = nullptr)
{
    if (!out) return FALSE;
    *out = nullptr;
    if (orientOut) *orientOut = 0;
    if (!path || !path[0]) return FALSE;
    const WCHAR* e = PathFindExtensionW(path);

    /* Photoshop: use its embedded JPEG preview before asking optional codecs
       or Shell. This path reads only the Image Resources section, not layers. */
    if (e && !_wcsicmp(e, L".psd") && LoadPsdThumbnail(path, out, maxEdge)) return TRUE;

    /* ICO/CUR: dedicated extractor — WIC/GDI+ are unreliable here */
    if (e && (!_wcsicmp(e, L".ico") || !_wcsicmp(e, L".cur"))) {
        if (LoadIconFile(path, out, maxEdge, allowShellFallback)) return TRUE;
        if (allowShellFallback && LoadShellThumbnail(path, out, maxEdge > 0 ? maxEdge : 256))
            return TRUE;
        return FALSE;
    }

    /* GIF: keep all frames so the viewer can animate (QuickPeek/Peekie).
       Scale only monsters — animating requires the untouched bitmap, and the
       frame size is capped to bound decoded memory (6 MP ≈ 24 MB RGBA). */
    if (e && !_wcsicmp(e, L".gif")) {
        GdiplusEnsure();
        WCHAR lp[LONG_PATH];
        if (!ToLongPath(path, lp, LONG_PATH)) return FALSE;
        Gdiplus::Bitmap* full = NewGdipBitmap(lp);
        if ((!full || full->GetLastStatus() != Gdiplus::Ok) && wcscmp(lp, path) != 0) {
            delete full;
            full = NewGdipBitmap(path);
        }
        if (full && full->GetLastStatus() == Gdiplus::Ok) {
            const UINT fw = full->GetWidth(), fh = full->GetHeight();
            if (fw > 0 && fh > 0 && (ULONGLONG)fw * (ULONGLONG)fh <= PEEK_GIF_MAX_PIXELS) {
                *out = full;
                return TRUE;
            }
            /* Oversized GIF: keep frame 0 scaled to maxEdge instead of failing. */
            delete full;
            if (WicLoadScaled(path, out, maxEdge, orientOut)) return TRUE;
            if (GdipLoadScaled(path, out, maxEdge)) return TRUE;
        } else {
            delete full;
        }
    }

    /* CBZ: comic book ZIP — the viewer flips members as pages (page 0 here:
       hover cards, PGO training and any non-viewer caller want the cover) */
    if (e && !_wcsicmp(e, L".cbz"))
        return LoadCbzPage(path, 0, out, maxEdge, nullptr);

    /* EMF/WMF: played by GDI+ into a bitmap; fall through to Shell on failure */
    if (e && (!_wcsicmp(e, L".emf") || !_wcsicmp(e, L".wmf")) &&
        LoadMetafileRaster(path, out, maxEdge))
        return TRUE;

    /* TGA/PCX: own decoders — WIC and GDI+ ship no codec for either */
    if (e && !_wcsicmp(e, L".tga") && LoadTgaFile(path, out, maxEdge)) return TRUE;
    if (e && !_wcsicmp(e, L".pcx") && LoadPcxFile(path, out, maxEdge)) return TRUE;

    /* WIC: HEIC/AVIF/RAW/WebP/JXR/DDS + standard formats when codec present */
    if (WicLoadScaled(path, out, maxEdge, orientOut)) return TRUE;
    /* GDI+: JPEG/PNG/GIF/TIFF/BMP/EMF/WMF. The decoded bitmap carries the
       EXIF property itself — no second file open needed. */
    if (GdipLoadScaled(path, out, maxEdge)) {
        if (orientOut && *out) {
            GdiplusEnsure();
            UINT sz = (*out)->GetPropertyItemSize(PropertyTagOrientation);
            if (sz >= sizeof(Gdiplus::PropertyItem)) {
                Gdiplus::PropertyItem* pi = (Gdiplus::PropertyItem*)HeapAlloc(GetProcessHeap(), 0, sz);
                if (pi && (*out)->GetPropertyItem(PropertyTagOrientation, sz, pi) == Gdiplus::Ok &&
                    pi->value && pi->length >= sizeof(SHORT)) {
                    SHORT o = 0;
                    memcpy(&o, pi->value, sizeof(o));
                    *orientOut = (int)o;
                }
                if (pi) HeapFree(GetProcessHeap(), 0, pi);
            }
        }
        return TRUE;
    }
    /* Shell thumbnail is optional: PGO and deterministic local decode skip it. */
    return allowShellFallback
        ? LoadShellThumbnail(path, out, maxEdge > 0 ? maxEdge : 1280)
        : FALSE;
}

BOOL LoadImageFile(const WCHAR* path, Gdiplus::Bitmap** out, int maxEdge, int* exifOrientation)
{
    return LoadImageFileInternal(path, out, maxEdge, TRUE, exifOrientation);
}

BOOL LoadImageFileNoShell(const WCHAR* path, Gdiplus::Bitmap** out, int maxEdge, int* exifOrientation)
{
    return LoadImageFileInternal(path, out, maxEdge, FALSE, exifOrientation);
}

/* Archives rendered as an Explorer-like list (folder card with columns) */
BOOL IsZipListPath(const WCHAR* path)
{
    if (!path || !path[0]) return FALSE;
    static const WCHAR* exts[] = {
        L".zip", L".jar", L".apk", L".vsix", L".nupkg", L".whl", L".xpi", L".oxt",
        L".kmz", L".war", L".ear", L".appx", L".msix", L".appxbundle", L".msixbundle",
        L".aab", L".ipa", L".xap", L".pk3", L".aar", L".egg", L".crx",
        L".3mf", L".kra", L".ora", L".sketch", L".zipx", L".odb",
        L".iso", L".chm",   /* own lister walkers (ISO9660/Joliet, ITSF/PMGL) */
        /* OOXML packages we do not fully render — package listing is free */
        L".vsdx", L".vsdm", L".vstx", L".vstm", L".xlsb", L".thmx",
        nullptr
    };
    const WCHAR* e = PathFindExtensionW(path);
    if (!e || !e[0]) return FALSE;
    static const ExtBucketIndex idx = [] {
        size_t n = 0;
        while (exts[n]) ++n;
        return ExtBucketIndex(exts, n);
    }();
    const unsigned b = ExtBucket(e[1]);
    const unsigned short stop = (unsigned short)(idx.begin[b] + idx.count[b]);
    for (unsigned short k = idx.begin[b]; k < stop; ++k)
        if (!_wcsicmp(e, exts[idx.order[k]])) return TRUE;
    return FALSE;
}

/* Grid-rendered kinds: no word wrap, Shift+wheel scrolls sideways. */
BOOL IsSheetPath(const WCHAR* path)
{
    if (!path || !path[0]) return FALSE;
    static const WCHAR* exts[] = {
        L".xlsx", L".xlsm", L".xltx", L".xltm", L".xlam",
        L".xls", L".xlt", L".xla", L".ods", L".ots", L".fods", L".sxc", L".stc", L".csv", L".tsv", L".tab", L".psv", L".dsv",
        L".dbf", L".accdb", L".mdb", L".ndjson", L".jsonl", L".json",
        L".sqlite", L".sqlite3", L".db", L".db3",
        L".slk", L".dif", nullptr
    };
    const size_t pathLen = wcslen(path);
    if ((pathLen >= 7 && !_wcsicmp(path + pathLen - 7, L".dbf.gz")) ||
        (pathLen >= 9 && !_wcsicmp(path + pathLen - 9, L".dbf.gzip"))) return TRUE;
    const WCHAR* e = PathFindExtensionW(path);
    if (!e || !e[0]) return FALSE;
    static const ExtBucketIndex idx = [] {
        size_t n = 0;
        while (exts[n]) ++n;
        return ExtBucketIndex(exts, n);
    }();
    const unsigned b = ExtBucket(e[1]);
    const unsigned short stop = (unsigned short)(idx.begin[b] + idx.count[b]);
    for (unsigned short k = idx.begin[b]; k < stop; ++k)
        if (!_wcsicmp(e, exts[idx.order[k]])) return TRUE;
    return FALSE;
}

/* Extension -> structured reader kind (OOXML / ODF / ZIP / legacy Office). */
int DocKindForPath(const WCHAR* path)
{
    if (!path || !path[0]) return DOC_NONE;
    static const struct { const WCHAR* ext; int k; } t[] = {
        { L".docx", DOC_DOCX }, { L".docm", DOC_DOCX }, { L".dotx", DOC_DOCX }, { L".dotm", DOC_DOCX },
        { L".odt", DOC_ODT }, { L".ott", DOC_ODT }, { L".fodt", DOC_ODT }, { L".odm", DOC_ODT }, { L".oth", DOC_ODT },
        { L".odp", DOC_ODP }, { L".otp", DOC_ODP }, { L".fodp", DOC_ODP },
        { L".sxw", DOC_ODT }, { L".stw", DOC_ODT }, { L".sxi", DOC_ODP }, { L".sti", DOC_ODP },
        { L".rtf", DOC_RTF }, { L".md", DOC_MD }, { L".markdown", DOC_MD },
        { L".mdown", DOC_MD }, { L".mkd", DOC_MD }, { L".mkdn", DOC_MD }, { L".fb2", DOC_FB2 },
        { L".doc", DOC_WORD97 }, { L".dot", DOC_WORD97 },
        { L".ppt", DOC_PPT }, { L".pps", DOC_PPT }, { L".pot", DOC_PPT },
        { L".pptx", DOC_PPTX }, { L".pptm", DOC_PPTX }, { L".ppsx", DOC_PPTX },
        { L".ppsm", DOC_PPTX }, { L".potx", DOC_PPTX }, { L".potm", DOC_PPTX },
        { L".sldx", DOC_PPTX }, { L".sldm", DOC_PPTX },
        { L".xps", DOC_XPS }, { L".oxps", DOC_XPS },
        { L".epub", DOC_EPUB },
        { L".eml", DOC_EML }, { L".mht", DOC_EML }, { L".mhtml", DOC_EML }, { L".nws", DOC_EML },
    };
    const WCHAR* e = PathFindExtensionW(path);
    if (!e || !e[0]) return DOC_NONE;
    /* the index needs a dense pointer list: build it from the struct table */
    static const ExtBucketIndex idx = [] {
        const WCHAR* firsts[_countof(t)];
        for (size_t i = 0; i < _countof(t); ++i) firsts[i] = t[i].ext;
        return ExtBucketIndex(firsts, _countof(t));
    }();
    if (const auto* x = idx.Find(t, e)) return x->k;
    return DOC_NONE;
}

OoxKind OoxKindForPath(const WCHAR* path)
{
    if (!path || !path[0]) return OOX_NONE;
    /* Compound extensions must be tested before PathFindExtension. */
    const size_t pathLen = wcslen(path);
    if ((pathLen >= 7 && !_wcsicmp(path + pathLen - 7, L".dbf.gz")) ||
        (pathLen >= 9 && !_wcsicmp(path + pathLen - 9, L".dbf.gzip"))) return OOX_DBF_GZ;
    const WCHAR* ext = PathFindExtensionW(path);
    if (!_wcsicmp(ext, L".ndjson") || !_wcsicmp(ext, L".jsonl")) return OOX_NDJSON;
    if (pathLen >= 7 && !_wcsicmp(path + pathLen - 7, L".tar.gz")) return OOX_TGZ;
    if (pathLen >= 4 && !_wcsicmp(path + pathLen - 4, L".tgz")) return OOX_TGZ;
    if (pathLen >= 5 && !_wcsicmp(path + pathLen - 5, L".gzip")) return OOX_GZ;
    if (pathLen >= 3 && !_wcsicmp(path + pathLen - 3, L".gz")) return OOX_GZ;
    static const struct { const WCHAR* ext; OoxKind k; } t[] = {
        { L".docx", OOX_WORD },  { L".docm", OOX_WORD },  { L".dotx", OOX_WORD },  { L".dotm", OOX_WORD },
        { L".xlsx", OOX_SHEET }, { L".xlsm", OOX_SHEET }, { L".xltx", OOX_SHEET }, { L".xltm", OOX_SHEET }, { L".xlam", OOX_SHEET },
        { L".pptx", OOX_SLIDES },{ L".pptm", OOX_SLIDES },{ L".ppsx", OOX_SLIDES },{ L".ppsm", OOX_SLIDES },
        { L".potx", OOX_SLIDES },{ L".potm", OOX_SLIDES },{ L".ppam", OOX_SLIDES },
        { L".sldx", OOX_SLIDES },{ L".sldm", OOX_SLIDES },
        { L".odt", OOX_ODF_TEXT },   { L".ott", OOX_ODF_TEXT },
        { L".odm", OOX_ODF_TEXT },   { L".oth", OOX_ODF_TEXT },
        { L".odc", OOX_ODF_TEXT },   { L".odf", OOX_ODF_TEXT }, /* chart / formula */
        { L".ods", OOX_ODF_SHEET },  { L".ots", OOX_ODF_SHEET },
        { L".odp", OOX_ODF_SLIDES }, { L".otp", OOX_ODF_SLIDES },
        { L".odg", OOX_ODF_SLIDES }, { L".otg", OOX_ODF_SLIDES }, /* drawings: pages */
        { L".fodt", OOX_ODF_TEXT },  { L".fods", OOX_ODF_SHEET },  /* flat XML variants */
        { L".fodp", OOX_ODF_SLIDES },{ L".fodg", OOX_ODF_SLIDES },
        /* OpenOffice.org 1.x / StarOffice: same content.xml layout */
        { L".sxw", OOX_ODF_TEXT },   { L".stw", OOX_ODF_TEXT },   { L".sxg", OOX_ODF_TEXT },
        { L".sxc", OOX_ODF_SHEET },  { L".stc", OOX_ODF_SHEET },
        { L".sxi", OOX_ODF_SLIDES }, { L".sti", OOX_ODF_SLIDES },
        { L".sxd", OOX_ODF_SLIDES }, { L".std", OOX_ODF_SLIDES },
        { L".epub", OOX_EPUB },
        { L".ppt", OOX_PPT }, { L".pps", OOX_PPT }, { L".pot", OOX_PPT }, { L".ppa", OOX_PPT },
        { L".xls", OOX_XLS }, { L".xlt", OOX_XLS }, { L".xla", OOX_XLS },
        { L".doc", OOX_DOC }, { L".dot", OOX_DOC },
        { L".msg", OOX_MSG },
        { L".csv", OOX_CSV }, { L".tsv", OOX_CSV }, { L".tab", OOX_CSV }, { L".psv", OOX_CSV }, { L".dsv", OOX_CSV },
        { L".slk", OOX_CSV }, { L".dif", OOX_CSV },
        { L".rtf", OOX_RTF },
        { L".eml", OOX_EML }, { L".mht", OOX_EML }, { L".mhtml", OOX_EML },
        { L".tar", OOX_TAR }, { L".ova", OOX_TAR }, { L".gem", OOX_TAR },
        { L".crate", OOX_TGZ }, { L".unitypackage", OOX_TGZ },
        { L".dbf", OOX_DBF }, { L".accdb", OOX_ACCDB }, { L".mdb", OOX_ACCDB },
        { L".sqlite", OOX_SQLITE }, { L".sqlite3", OOX_SQLITE },
        { L".db", OOX_SQLITE }, { L".db3", OOX_SQLITE },
        { L".iso", OOX_ISO }, { L".chm", OOX_CHM },
    };
    const WCHAR* e = PathFindExtensionW(path);
    if (!e || !e[0]) return OOX_NONE;
    /* the index needs a dense pointer list: build it from the struct table */
    static const ExtBucketIndex idx = [] {
        const WCHAR* firsts[_countof(t)];
        for (size_t i = 0; i < _countof(t); ++i) firsts[i] = t[i].ext;
        return ExtBucketIndex(firsts, _countof(t));
    }();
    if (const auto* x = idx.Find(t, e)) return x->k;
    return OOX_NONE;
}

/* ZIP/CFB containers make repeated non-sequential reads. Raw formats and
   compressed streams are consumed in order and should not allocate the 256 KiB
   random-read cache. */
static BOOL OoxKindNeedsRandomAccess(OoxKind kind)
{
    switch (kind) {
    case OOX_WORD: case OOX_SHEET: case OOX_SLIDES:
    case OOX_ODF_TEXT: case OOX_ODF_SHEET: case OOX_ODF_SLIDES:
    case OOX_EPUB: case OOX_PPT: case OOX_XLS: case OOX_MSG: case OOX_DOC:
    case OOX_SQLITE: /* b-tree pages are random reads */
        return TRUE;
    default:
        return FALSE;
    }
}

static bool ReadAt(void* ctx, unsigned long long off, void* dst, size_t n)
{
    HANDLE h = (HANDLE)ctx;
    if (!h || h == INVALID_HANDLE_VALUE || (!dst && n) || off > 0x7FFFFFFFFFFFFFFFULL) return false;
    LARGE_INTEGER p; p.QuadPart = (LONGLONG)off;
    if (!SetFilePointerEx(h, p, nullptr, FILE_BEGIN)) return false;
    BYTE* out = (BYTE*)dst;
    size_t done = 0;
    while (done < n) {
        DWORD got = 0;
        DWORD ask = (DWORD)MinVal(n - done, (size_t)MAXDWORD);
        if (!ReadFile(h, out + done, ask, &got, nullptr) || !got) return false;
        done += got;
    }
    return true;
}

static constexpr DWORD kReadCacheBlock = 64u * 1024u;
static constexpr DWORD kReadCacheSlots = 4;

BOOL FileReadCacheInit(FileReadCache* c, HANDLE h, ULONGLONG size)
{
    if (!c || !h || h == INVALID_HANDLE_VALUE) return FALSE;
    ZeroMemory(c, sizeof(*c));
    c->file = h;
    c->size = size;
    c->data = (BYTE*)HeapAlloc(GetProcessHeap(), 0,
                               (SIZE_T)kReadCacheBlock * kReadCacheSlots);
    return c->data != nullptr;
}

void FileReadCacheDestroy(FileReadCache* c)
{
    if (!c) return;
    if (c->data) HeapFree(GetProcessHeap(), 0, c->data);
    ZeroMemory(c, sizeof(*c));
}

bool FileReadAtCached(void* ctx, unsigned long long off, void* dst, size_t n)
{
    FileReadCache* c = (FileReadCache*)ctx;
    if (!c || !c->file || c->file == INVALID_HANDLE_VALUE || (!dst && n)) return false;
    if (!n) return true;
    if (off > c->size || (unsigned long long)n > c->size - off) return false;

    /* Large data blocks are cheaper as one direct read than polluting the cache. */
    if (!c->data || n > kReadCacheBlock * 2u)
        return ReadAt(c->file, off, dst, n);

    BYTE* out = (BYTE*)dst;
    size_t remaining = n;
    while (remaining) {
        const ULONGLONG base = (off / kReadCacheBlock) * kReadCacheBlock;
        const DWORD within = (DWORD)(off - base);
        int slot = -1;
        for (DWORD i = 0; i < kReadCacheSlots; ++i) {
            if (c->length[i] && c->start[i] == base) { slot = (int)i; break; }
        }
        if (slot < 0) {
            slot = 0;
            for (DWORD i = 1; i < kReadCacheSlots; ++i)
                if (!c->length[i] || c->age[i] < c->age[slot]) slot = (int)i;
            const ULONGLONG available = c->size - base;
            const DWORD want = (DWORD)MinVal((ULONGLONG)kReadCacheBlock, available);
            LARGE_INTEGER pos; pos.QuadPart = (LONGLONG)base;
            if (!SetFilePointerEx(c->file, pos, nullptr, FILE_BEGIN)) return FALSE;
            DWORD done = 0;
            while (done < want) {
                DWORD got = 0;
                if (!ReadFile(c->file,
                              c->data + (size_t)slot * kReadCacheBlock + done,
                              want - done, &got, nullptr) || !got) break;
                done += got;
            }
            c->start[slot] = base;
            c->length[slot] = done;
            if (done == 0) return false;
        }
        c->age[slot] = ++c->clock;
        if (within >= c->length[slot]) return false;
        const size_t take = MinVal(remaining, (size_t)(c->length[slot] - within));
        memcpy(out, c->data + (size_t)slot * kReadCacheBlock + within, take);
        out += take;
        off += take;
        remaining -= take;
    }
    return true;
}

static BOOL LoadStructured(const WCHAR* path, HANDLE h, unsigned long long size,
                           WCHAR** out, size_t* chars, WCHAR* fmtInfo, size_t fmtCch)
{
    const size_t cap = (size_t)(g_settings.MaxTextBytes > 0 ? g_settings.MaxTextBytes : (4 << 20));
    const OoxKind k = OoxKindForPath(path);
    FileReadCache cache = {};
    const BOOL cached = OoxKindNeedsRandomAccess(k) && FileReadCacheInit(&cache, h, size);
    void* readCtx = cached ? (void*)&cache : (void*)h;
    auto readFn = cached ? FileReadAtCached : ReadAt;
    std::wstring s;
    int pages = -1, slides = -1;
    const bool ok = k == OOX_PPT || k == OOX_MSG || k == OOX_DOC
        ? CfbToText(readFn, readCtx, size, k, cap, s)
        : OoxmlToText(readFn, readCtx, size, k, cap, s,
                      fmtInfo && fmtCch ? &pages : nullptr,
                      fmtInfo && fmtCch ? &slides : nullptr);
    if (!ok) { if (cached) FileReadCacheDestroy(&cache); return FALSE; }
    if (fmtInfo && fmtCch) { /* format-specific tooltip line: Pages / Slides */
        fmtInfo[0] = 0;
        if (pages > 0) swprintf_s(fmtInfo, fmtCch, L"%s: %d", Tr(L"Pages"), pages);
        else if (slides > 0) swprintf_s(fmtInfo, fmtCch, L"%s: %d", Tr(L"Slides"), slides);
    }
    *out = (WCHAR*)HeapAlloc(GetProcessHeap(), 0, (s.size() + 1) * sizeof(WCHAR));
    if (!*out) { if (cached) FileReadCacheDestroy(&cache); return FALSE; }
    memcpy(*out, s.c_str(), (s.size() + 1) * sizeof(WCHAR));
    *chars = s.size();
    if (cached) FileReadCacheDestroy(&cache);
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
        /* UTF-16 LE — copy directly. Ignore an odd trailing byte on truncation. */
        size_t c = (rd - 2) / 2;
        *out = (WCHAR*)HeapAlloc(GetProcessHeap(), 0, (c + 1) * sizeof(WCHAR));
        if (*out) { memcpy(*out, buf + 2, c * sizeof(WCHAR)); (*out)[c] = 0; *chars = c; }
        HeapFree(GetProcessHeap(), 0, buf);
        return *out != nullptr;
    } else if (rd >= 2 && (BYTE)buf[0] == 0xFE && (BYTE)buf[1] == 0xFF) {
        /* UTF-16 BE — byte-swap into the native UTF-16 representation. */
        size_t c = (rd - 2) / 2;
        *out = (WCHAR*)HeapAlloc(GetProcessHeap(), 0, (c + 1) * sizeof(WCHAR));
        if (*out) {
            const BYTE* src = (const BYTE*)buf + 2;
            for (size_t i = 0; i < c; ++i) (*out)[i] = (WCHAR)(((unsigned)src[i * 2] << 8) | src[i * 2 + 1]);
            (*out)[c] = 0; *chars = c;
        }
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

/* Access databases use the installed Microsoft Access ODBC driver. No ACE DLL
   is bundled: ODBC resolves the driver matching this process architecture. */
static std::vector<SQLWCHAR> OdbcSqlText(const std::wstring& value)
{
    std::vector<SQLWCHAR> result;
    result.reserve(value.size() + 1);
    for (WCHAR c : value) result.push_back((SQLWCHAR)c);
    result.push_back(0);
    return result;
}
static std::wstring OdbcWideText(const SQLWCHAR* value)
{
    std::wstring result;
    if (value) for (; *value; ++value) result.push_back((WCHAR)*value);
    return result;
}

/* the driver list cannot change mid-process: SQLDriversW walks the whole
   odbcinst registry on every .accdb preview, so enumerate once */
static std::vector<std::wstring> g_odbcDrivers;
static BOOL g_odbcDriversDone = FALSE;
static SRWLOCK g_odbcLock = SRWLOCK_INIT;

static BOOL OdbcAccessDrivers(std::vector<std::wstring>& out, SQLHENV env)
{
    AcquireSRWLockShared(&g_odbcLock);
    if (g_odbcDriversDone) {
        out = g_odbcDrivers;
        ReleaseSRWLockShared(&g_odbcLock);
        return TRUE;
    }
    ReleaseSRWLockShared(&g_odbcLock);
    SQLWCHAR desc[512] = {}, attrs[2048] = {};
    SQLSMALLINT descLen = 0, attrsLen = 0;
    SQLRETURN dr = SQLDriversW(env, SQL_FETCH_FIRST, desc, (SQLSMALLINT)_countof(desc),
                               &descLen, attrs, (SQLSMALLINT)_countof(attrs), &attrsLen);
    std::vector<std::wstring> found;
    while (SQL_SUCCEEDED(dr)) {
        desc[_countof(desc) - 1] = 0;
        found.push_back(OdbcWideText(desc));
        dr = SQLDriversW(env, SQL_FETCH_NEXT, desc, (SQLSMALLINT)_countof(desc),
                         &descLen, attrs, (SQLSMALLINT)_countof(attrs), &attrsLen);
    }
    AcquireSRWLockExclusive(&g_odbcLock);
    if (!g_odbcDriversDone) {
        g_odbcDrivers = found;
        g_odbcDriversDone = TRUE;
    }
    out = g_odbcDrivers;
    ReleaseSRWLockExclusive(&g_odbcLock);
    return TRUE;
}

static BOOL OdbcConnectAccess(SQLHENV env, const WCHAR* path, SQLHDBC* connected)
{
    if (!env || !path || !connected) return FALSE;
    *connected = SQL_NULL_HDBC;
    std::vector<std::wstring> all;
    OdbcAccessDrivers(all, env);
    std::vector<std::wstring> drivers;
    for (const auto& d : all)
        if (d.find(L"Microsoft Access Driver") != std::wstring::npos)
            drivers.push_back(d);
    /* Driver enumeration may be unavailable on older Driver Managers. */
    const WCHAR* known[] = {
        L"Microsoft Access Driver (*.mdb, *.accdb)",
        L"Microsoft Access Driver (*.mdb)", nullptr
    };
    for (int i = 0; known[i]; ++i) {
        bool seen = false;
        for (const auto& d : drivers) if (!_wcsicmp(d.c_str(), known[i])) { seen = true; break; }
        if (!seen) drivers.emplace_back(known[i]);
    }

    /* ODBC connection-string values use braces; a literal closing brace is doubled. */
    std::wstring dbq;
    dbq.reserve(wcslen(path) + 32);
    for (const WCHAR* p = path; *p; ++p) { dbq += *p; if (*p == L'}') dbq += L'}'; }
    for (const std::wstring& driver : drivers) {
        /* Build the potentially-allocating connection string before acquiring
           an ODBC handle, so std::bad_alloc cannot leak a live DBC. */
        const std::wstring cs = L"DRIVER={" + driver + L"};DBQ={" + dbq + L"};READONLY=1;";
        std::vector<SQLWCHAR> sqlCs = OdbcSqlText(cs);
        SQLHDBC dbc = SQL_NULL_HDBC;
        if (!SQL_SUCCEEDED(SQLAllocHandle(SQL_HANDLE_DBC, env, &dbc))) continue;
        SQLSetConnectAttr(dbc, SQL_ATTR_LOGIN_TIMEOUT, (SQLPOINTER)(INT_PTR)5, 0);
        SQLSetConnectAttr(dbc, SQL_ATTR_CONNECTION_TIMEOUT, (SQLPOINTER)(INT_PTR)8, 0);
        SQLSetConnectAttr(dbc, SQL_ATTR_ACCESS_MODE, (SQLPOINTER)(INT_PTR)SQL_MODE_READ_ONLY, 0);
        SQLWCHAR outConn[1024] = {};
        SQLSMALLINT outLen = 0;
        const SQLRETURN rc = SQLDriverConnectW(dbc, nullptr, sqlCs.data(), SQL_NTS,
            outConn, (SQLSMALLINT)_countof(outConn), &outLen, SQL_DRIVER_NOPROMPT);
        if (SQL_SUCCEEDED(rc)) { *connected = dbc; return TRUE; }
        SQLDisconnect(dbc);
        SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    }
    return FALSE;
}

/* SQLGetData may return a long value in multiple SQL_SUCCESS_WITH_INFO chunks.
   Bound each cell and the whole sheet while still draining the column so the
   next column can be fetched safely. */
static BOOL OdbcGetWide(SQLHSTMT stmt, SQLUSMALLINT column,
                        std::wstring& value, size_t& budget, BOOL& clipped)
{
    value.clear();
    constexpr size_t CHUNK_CHARS = 1024;
    constexpr size_t CELL_LIMIT = 8192;
    SQLWCHAR chunk[CHUNK_CHARS] = {};
    for (unsigned part = 0; part < 128; ++part) {
        ZeroMemory(chunk, sizeof(chunk));
        SQLLEN indicator = 0;
        const SQLRETURN rc = SQLGetData(stmt, column, SQL_C_WCHAR,
            chunk, (SQLLEN)sizeof(chunk), &indicator);
        if (indicator == SQL_NULL_DATA) { value.clear(); return TRUE; }
        if (rc == SQL_NO_DATA) return TRUE;
        if (!SQL_SUCCEEDED(rc)) return FALSE;
        size_t count = 0;
        while (count < CHUNK_CHARS && chunk[count]) ++count;
        const size_t roomCell = CELL_LIMIT > value.size() ? CELL_LIMIT - value.size() : 0;
        const size_t take = std::min(count, std::min(roomCell, budget));
        if (take) value.append((const WCHAR*)chunk, take);
        budget -= take;
        if (take < count) clipped = TRUE;
        if (rc != SQL_SUCCESS_WITH_INFO) return TRUE;
        if (!count) return TRUE;
        if (!budget || value.size() >= CELL_LIMIT) clipped = TRUE;
        /* Continue draining a truncated cell while budget remains available. */
        if (part == 127) clipped = TRUE;
    }
    return TRUE;
}

static BOOL LoadAccdbOdbc(const WCHAR* path, OoxSheet* out)
{
    if (!path || !out) return FALSE;
    SQLHENV env = SQL_NULL_HENV;
    SQLHDBC dbc = SQL_NULL_HDBC;
    SQLHSTMT stmt = SQL_NULL_HSTMT;
    BOOL ok = FALSE;
    try {
    do {
        if (!SQL_SUCCEEDED(SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, &env))) break;
        if (!SQL_SUCCEEDED(SQLSetEnvAttr(env, SQL_ATTR_ODBC_VERSION, (SQLPOINTER)(INT_PTR)SQL_OV_ODBC3, 0))) break;
        if (!OdbcConnectAccess(env, path, &dbc) || dbc == SQL_NULL_HDBC) break;
        if (!SQL_SUCCEEDED(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt))) break;
        SQLSetStmtAttr(stmt, SQL_ATTR_QUERY_TIMEOUT, (SQLPOINTER)(INT_PTR)12, 0);

        SQLWCHAR tableType[] = { 'T', 'A', 'B', 'L', 'E', 0 };
        if (!SQL_SUCCEEDED(SQLTablesW(stmt, nullptr, 0, nullptr, 0, nullptr, 0,
                                      tableType, SQL_NTS))) break;
        std::vector<std::wstring> tables;
        for (;;) {
            const SQLRETURN tableFetch = SQLFetch(stmt);
            if (tableFetch == SQL_NO_DATA) break;
            if (!SQL_SUCCEEDED(tableFetch)) break;
            SQLWCHAR name[512] = {};
            SQLLEN ind = 0;
            const SQLRETURN rc = SQLGetData(stmt, 3, SQL_C_WCHAR, name, (SQLLEN)sizeof(name), &ind);
            name[_countof(name) - 1] = 0;
            if (!SQL_SUCCEEDED(rc) || ind == SQL_NULL_DATA || !name[0]) continue;
            std::wstring table = OdbcWideText(name);
            if (table.empty() || table[0] == L'~' || !_wcsnicmp(table.c_str(), L"MSys", 4)) continue;
            bool duplicate = false;
            for (const auto& old : tables) if (!_wcsicmp(old.c_str(), table.c_str())) { duplicate = true; break; }
            if (!duplicate && tables.size() < 24) tables.push_back(std::move(table));
        }
        SQLCloseCursor(stmt);
        if (tables.empty()) break;

        size_t used = 0;
        size_t charBudget = 16u << 20; /* hard bound across every table */
        for (const std::wstring& table : tables) {
            if (used >= 16 || !charBudget) break;
            std::wstring query = L"SELECT * FROM [";
            for (WCHAR c : table) { query += c; if (c == L']') query += L']'; }
            query += L"]";
            std::vector<SQLWCHAR> sqlQuery = OdbcSqlText(query);
            if (!SQL_SUCCEEDED(SQLExecDirectW(stmt, sqlQuery.data(), SQL_NTS))) {
                SQLCloseCursor(stmt);
                continue;
            }
            SQLSMALLINT cols = 0;
            if (!SQL_SUCCEEDED(SQLNumResultCols(stmt, &cols)) || cols <= 0) {
                SQLCloseCursor(stmt);
                continue;
            }
            const SQLSMALLINT showCols = (SQLSMALLINT)std::min<int>(cols, 60);
            OoxGrid grid;
            OoxGrid::value_type header;
            BOOL tableClipped = cols > showCols;
            for (SQLSMALLINT c = 1; c <= showCols; ++c) {
                SQLWCHAR colName[256] = {};
                SQLSMALLINT nameLen = 0, dataType = 0, scale = 0, nullable = 0;
                SQLULEN colSize = 0;
                if (SQL_SUCCEEDED(SQLDescribeColW(stmt, (SQLUSMALLINT)c, colName,
                    (SQLSMALLINT)_countof(colName), &nameLen, &dataType, &colSize, &scale, &nullable))) {
                    colName[_countof(colName) - 1] = 0;
                    header.push_back(OdbcWideText(colName));
                } else header.emplace_back(L"Column");
            }
            grid.push_back(std::move(header));
            for (int r = 0; r < 2000; ++r) {
                const SQLRETURN fr = SQLFetch(stmt);
                if (fr == SQL_NO_DATA) break;
                if (!SQL_SUCCEEDED(fr)) { tableClipped = TRUE; break; }
                OoxGrid::value_type row;
                row.reserve(showCols);
                for (SQLSMALLINT c = 1; c <= showCols; ++c) {
                    std::wstring value;
                    if (!OdbcGetWide(stmt, (SQLUSMALLINT)c, value, charBudget, tableClipped))
                        value = L"(unsupported / binary)";
                    row.push_back(std::move(value));
                }
                grid.push_back(std::move(row));
                if (!charBudget) { tableClipped = TRUE; break; }
            }
            if (grid.size() == 2001) tableClipped = TRUE;
            SQLCloseCursor(stmt);
            if (grid.size() > 1) {
                OoxSheetAdd(*out, table, grid, tableClipped);
                ++used;
            }
        }
        out->firstRowNames = true;
        ok = used != 0;
    } while (false);
    } catch (...) {
        ok = FALSE; /* vector/string allocation failures still release every ODBC handle */
    }

    if (stmt != SQL_NULL_HSTMT) SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    if (dbc != SQL_NULL_HDBC) {
        SQLDisconnect(dbc);
        SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    }
    if (env != SQL_NULL_HENV) SQLFreeHandle(SQL_HANDLE_ENV, env);
    return ok;
}

/* Strict, bounded JSON formatter. It preserves every string/number/literal
   token verbatim and changes only insignificant whitespace. Invalid input is
   left untouched rather than being "repaired" into different data. */
class JsonPrettyParser {
    const WCHAR* s;
    size_t n, i = 0, cap;
    std::wstring out;
    bool Add(const WCHAR* p, size_t c) {
        if (c > cap - std::min(cap, out.size())) return false;
        out.append(p, c); return true;
    }
    bool Ch(WCHAR c) { return Add(&c, 1); }
    void Ws() { while (i < n && (s[i] == L' ' || s[i] == L'\t' || s[i] == L'\r' || s[i] == L'\n')) ++i; }
    bool Indent(int d) {
        static const WCHAR spaces[] = L"  ";
        for (int i = 0; i < d; ++i) if (!Add(spaces, 2)) return false;
        return true;
    }
    bool String() {
        if (i >= n || s[i] != L'"') return false;
        const size_t a = i++;
        while (i < n) {
            WCHAR c = s[i++];
            if (c == L'"') return Add(s + a, i - a);
            if (c < 0x20) return false;
            if (c == L'\\') {
                if (i >= n) return false;
                c = s[i++];
                if (c == L'u') {
                    for (int k = 0; k < 4; ++k) {
                        if (i >= n || !((s[i] >= L'0' && s[i] <= L'9') ||
                            (s[i] >= L'a' && s[i] <= L'f') || (s[i] >= L'A' && s[i] <= L'F'))) return false;
                        ++i;
                    }
                } else if (c != L'"' && c != L'\\' && c != L'/' && c != L'b' && c != L'f' &&
                           c != L'n' && c != L'r' && c != L't') return false;
            }
        }
        return false;
    }
    bool Number() {
        const size_t a = i;
        if (i < n && s[i] == L'-') ++i;
        if (i >= n) return false;
        if (s[i] == L'0') ++i;
        else {
            if (s[i] < L'1' || s[i] > L'9') return false;
            while (i < n && s[i] >= L'0' && s[i] <= L'9') ++i;
        }
        if (i < n && s[i] == L'.') {
            ++i; size_t d = i;
            while (i < n && s[i] >= L'0' && s[i] <= L'9') ++i;
            if (i == d) return false;
        }
        if (i < n && (s[i] == L'e' || s[i] == L'E')) {
            ++i; if (i < n && (s[i] == L'+' || s[i] == L'-')) ++i;
            size_t d = i;
            while (i < n && s[i] >= L'0' && s[i] <= L'9') ++i;
            if (i == d) return false;
        }
        return Add(s + a, i - a);
    }
    bool Literal(const WCHAR* v, size_t c) {
        if (c > n - i || wmemcmp(s + i, v, c)) return false;
        const size_t a = i; i += c; return Add(s + a, c);
    }
    bool Value(int depth) {
        if (depth > 128) return false;
        Ws(); if (i >= n) return false;
        const WCHAR c = s[i];
        if (c == L'"') return String();
        if (c == L'{') {
            ++i; Ws(); if (!Ch(L'{')) return false;
            if (i < n && s[i] == L'}') { ++i; return Ch(L'}'); }
            if (!Ch(L'\n')) return false;
            for (;;) {
                Ws(); if (!Indent(depth + 1) || !String()) return false;
                Ws(); if (i >= n || s[i++] != L':' || !Add(L": ", 2) || !Value(depth + 1)) return false;
                Ws(); if (i >= n) return false;
                if (s[i] == L',') { ++i; if (!Add(L",\n", 2)) return false; continue; }
                if (s[i] != L'}') return false;
                ++i; return Ch(L'\n') && Indent(depth) && Ch(L'}');
            }
        }
        if (c == L'[') {
            ++i; Ws(); if (!Ch(L'[')) return false;
            if (i < n && s[i] == L']') { ++i; return Ch(L']'); }
            if (!Ch(L'\n')) return false;
            for (;;) {
                Ws(); if (!Indent(depth + 1) || !Value(depth + 1)) return false;
                Ws(); if (i >= n) return false;
                if (s[i] == L',') { ++i; if (!Add(L",\n", 2)) return false; continue; }
                if (s[i] != L']') return false;
                ++i; return Ch(L'\n') && Indent(depth) && Ch(L']');
            }
        }
        if (c == L't') return Literal(L"true", 4);
        if (c == L'f') return Literal(L"false", 5);
        if (c == L'n') return Literal(L"null", 4);
        return Number();
    }
public:
    JsonPrettyParser(const WCHAR* p, size_t count, size_t limit) : s(p), n(count), cap(limit) {}
    bool Run(std::wstring& result) {
        Ws(); if (!Value(0)) return false;
        Ws(); if (i != n) return false;
        if (!Ch(L'\n')) return false;
        result.swap(out); return true;
    }
};

static bool PrettyOneJson(const WCHAR* p, size_t n, std::wstring& out, size_t cap)
{
    if (!p || !n || n > (4u << 20)) return false;
    JsonPrettyParser parser(p, n, cap);
    return parser.Run(out);
}

static bool PrettyJsonFile(const WCHAR* path, const WCHAR* src, size_t n, std::wstring& out)
{
    const WCHAR* ext = PathFindExtensionW(path);
    const bool ndjson = !_wcsicmp(ext, L".ndjson") || !_wcsicmp(ext, L".jsonl");
    const size_t cap = std::min<size_t>(16u << 20, std::max<size_t>(n + 4096, n * 3));
    if (!ndjson) return PrettyOneJson(src, n, out, cap);
    size_t pos = 0;
    std::wstring result, one;
    result.reserve(std::min<size_t>(cap, n + n / 2));
    while (pos < n && result.size() < cap) {
        size_t end = pos;
        while (end < n && src[end] != L'\n') ++end;
        const size_t rawLen = end - pos;
        size_t len = rawLen;
        if (len && src[pos + len - 1] == L'\r') --len;
        size_t a = pos, b = pos + len;
        while (a < b && (src[a] == L' ' || src[a] == L'\t')) ++a;
        while (b > a && (src[b - 1] == L' ' || src[b - 1] == L'\t')) --b;
        const size_t eol = end < n ? 1 : 0;
        if (a == b) {
            if (rawLen + eol > cap - result.size()) return false;
            result.append(src + pos, rawLen); /* retain blank-line whitespace */
            if (eol) result += L'\n';
        } else {
            one.clear();
            if (PrettyOneJson(src + a, b - a, one, cap - result.size())) {
                if (!eol && !one.empty() && one.back() == L'\n') one.pop_back();
                result += one;
            } else {
                if (rawLen + eol > cap - result.size()) return false;
                result.append(src + pos, rawLen); /* malformed record: byte-for-byte text */
                if (eol) result += L'\n';
            }
        }
        pos = end < n ? end + 1 : end;
    }
    if (pos < n) return false; /* refuse partial transformation on capped input */
    if (result.empty()) return false;
    out.swap(result);
    return true;
}

static void FormatJsonText(const WCHAR* path, WCHAR** text, size_t* chars)
{
    if (!path || !text || !*text || !chars || !*chars) return;
    const WCHAR* ext = PathFindExtensionW(path);
    if (_wcsicmp(ext, L".json") && _wcsicmp(ext, L".geojson") &&
        _wcsicmp(ext, L".jsonl") && _wcsicmp(ext, L".ndjson") &&
        _wcsicmp(ext, L".ipynb") && _wcsicmp(ext, L".webmanifest") &&
        _wcsicmp(ext, L".har") && _wcsicmp(ext, L".topojson")) return;
    try {
        std::wstring formatted;
        if (!PrettyJsonFile(path, *text, *chars, formatted) || formatted.empty()) return;
        WCHAR* fresh = (WCHAR*)HeapAlloc(GetProcessHeap(), 0, (formatted.size() + 1) * sizeof(WCHAR));
        if (!fresh) return;
        memcpy(fresh, formatted.data(), formatted.size() * sizeof(WCHAR));
        fresh[formatted.size()] = 0;
        HeapFree(GetProcessHeap(), 0, *text);
        *text = fresh;
        *chars = formatted.size();
    } catch (...) { /* keep the original byte-faithful text on allocation failure */ }
}

static BOOL ReadExactSequential(HANDLE h, char* dst, size_t bytes)
{
    size_t done = 0;
    while (done < bytes) {
        const DWORD ask = (DWORD)MinVal(bytes - done, (size_t)MAXDWORD);
        DWORD got = 0;
        if (!ReadFile(h, dst + done, ask, &got, nullptr) || !got) return FALSE;
        done += got;
    }
    return TRUE;
}

BOOL LoadSheetFile(const WCHAR* path, OoxSheet* s)
{
    if (!s || !path || !*path) return FALSE;
    const OoxKind k = OoxKindForPath(path);
    /* ODBC owns its own handle; do not open/stat the same ACCDB twice. */
    if (k == OOX_ACCDB) return LoadAccdbOdbc(path, s);
    WCHAR lp[LONG_PATH];
    if (!ToLongPath(path, lp, LONG_PATH)) return FALSE;
    const bool jsonCandidate = k == OOX_NONE && !_wcsicmp(PathFindExtensionW(path), L".json");
    const DWORD scanHint = (k == OOX_DBF_GZ || k == OOX_DBF ||
                            k == OOX_CSV || k == OOX_NDJSON || jsonCandidate)
        ? FILE_FLAG_SEQUENTIAL_SCAN : FILE_FLAG_RANDOM_ACCESS;
    HANDLE h = CreateFileW(lp, GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | scanHint, nullptr);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    LARGE_INTEGER sz = {};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0) { CloseHandle(h); return FALSE; }

    /* Only ZIP/OOXML/CFB need random-read caching. DBF and compressed DBF are
       sequential, while CSV/NDJSON are decoded in one bounded pass. */
    const BOOL wantsCache = k == OOX_SHEET || k == OOX_ODF_SHEET || k == OOX_XLS ||
                            k == OOX_SQLITE;
    FileReadCache cache = {};
    const BOOL cached = wantsCache && FileReadCacheInit(&cache, h, (unsigned long long)sz.QuadPart);
    void* readCtx = cached ? (void*)&cache : (void*)h;
    auto readFn = cached ? FileReadAtCached : ReadAt;
    BOOL ok = FALSE;
    if (k == OOX_DBF_GZ) {
        ok = OoxGzipDbfToGrid(readFn, readCtx, (unsigned long long)sz.QuadPart, *s) ? TRUE : FALSE;
    } else if (k == OOX_DBF) {
        ok = OoxDbfToGrid(readFn, readCtx, (unsigned long long)sz.QuadPart, *s) ? TRUE : FALSE;
    } else if (k == OOX_CSV || k == OOX_NDJSON ||
               (k == OOX_NONE && !_wcsicmp(PathFindExtensionW(path), L".json"))) {
        const int configured = g_settings.MaxTextBytes;
        const size_t cap = (size_t)(configured > 0 ? configured : (4 << 20));
        const size_t n = (size_t)MinVal((ULONGLONG)sz.QuadPart, (ULONGLONG)cap);
        char* buf = (char*)HeapAlloc(GetProcessHeap(), 0, n + 2);
        if (buf) {
            if (ReadExactSequential(h, buf, n)) {
                buf[n] = buf[n + 1] = 0;
                WCHAR* txt = nullptr;
                size_t chars = 0;
                if (DecodeTextBytes(buf, (DWORD)n, sz.QuadPart, &txt, &chars)) {
                    if (k == OOX_CSV) ok = OoxCsvToGrid(txt, chars, *s) ? TRUE : FALSE;
                    else if (k == OOX_NDJSON) ok = OoxNdjsonToGrid(txt, chars, *s) ? TRUE : FALSE;
                    else ok = OoxJsonLinesToGrid(txt, chars, *s) ? TRUE : FALSE;
                    if (ok && (ULONGLONG)n < (ULONGLONG)sz.QuadPart && !s->trunc.empty())
                        s->trunc[0] = 1;
                    HeapFree(GetProcessHeap(), 0, txt);
                    buf = nullptr; /* DecodeTextBytes owns it only on success */
                } else {
                    buf = nullptr; /* DecodeTextBytes frees its input on all paths */
                }
            }
            if (buf) HeapFree(GetProcessHeap(), 0, buf);
        }
    } else if (k == OOX_SHEET || k == OOX_ODF_SHEET)
        ok = OoxSheetToGrid(readFn, readCtx, (unsigned long long)sz.QuadPart, k, *s) ? TRUE : FALSE;
    else if (k == OOX_XLS)
        ok = CfbSheetToGrid(readFn, readCtx, (unsigned long long)sz.QuadPart, k, *s) ? TRUE : FALSE;
    else if (k == OOX_SQLITE)
        ok = OoxSqliteToGrid(readFn, readCtx, (unsigned long long)sz.QuadPart, *s) ? TRUE : FALSE;
    if (cached) FileReadCacheDestroy(&cache);
    CloseHandle(h);
    return ok;
}

/* Last few converted documents. The prefetch worker fills it, so stepping to a
   neighbouring DOC/PPT (or back) skips the whole conversion. */
struct DocCached {
    std::wstring path, info;
    std::string rtf;
    ULONGLONG size = 0, stamp = 0;
    int pageTw = 0, marTw = 0;
};
static DocCached g_docCache[PEEK_DOC_CACHE_SLOTS];
static unsigned g_docCacheNext = 0;
static SRWLOCK g_docCacheLock = SRWLOCK_INIT;

/* idle trim: up to 24 MiB of converted documents go back to the system */
void DocCacheClear()
{
    AcquireSRWLockExclusive(&g_docCacheLock);
    for (auto& c : g_docCache) c = DocCached();
    ReleaseSRWLockExclusive(&g_docCacheLock);
}

static BOOL DocStamp(const WCHAR* lp, ULONGLONG* size, ULONGLONG* stamp)
{
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(lp, GetFileExInfoStandard, &a)) return FALSE;
    *size = (ULONGLONG)a.nFileSizeHigh << 32 | a.nFileSizeLow;
    *stamp = (ULONGLONG)a.ftLastWriteTime.dwHighDateTime << 32 | a.ftLastWriteTime.dwLowDateTime;
    return TRUE;
}

BOOL LoadDocRtf(const WCHAR* path, char** out, size_t* n, int* pageTw, int* marTw,
                WCHAR* fmtInfo, size_t fmtCch)
{
    if (!out || !n || !path || !path[0]) return FALSE;
    *out = nullptr; *n = 0;
    const int doc = DocKindForPath(path);
    if (!doc) return FALSE;
    WCHAR lp[LONG_PATH];
    if (!ToLongPath(path, lp, LONG_PATH)) return FALSE;
    ULONGLONG fileSize = 0, fileStamp = 0;
    const BOOL stamped = DocStamp(lp, &fileSize, &fileStamp);
    if (stamped) {
        BOOL hit = FALSE;
        AcquireSRWLockShared(&g_docCacheLock);
        for (const DocCached& c : g_docCache) {
            if (c.rtf.empty() || c.size != fileSize || c.stamp != fileStamp ||
                _wcsicmp(c.path.c_str(), path)) continue;
            *out = (char*)HeapAlloc(GetProcessHeap(), 0, c.rtf.size() + 1);
            if (*out) {
                memcpy(*out, c.rtf.c_str(), c.rtf.size() + 1);
                *n = c.rtf.size();
                *pageTw = c.pageTw; *marTw = c.marTw;
                if (fmtInfo && fmtCch) wcsncpy_s(fmtInfo, fmtCch, c.info.c_str(), _TRUNCATE);
                hit = TRUE;
            }
            break;
        }
        ReleaseSRWLockShared(&g_docCacheLock);
        if (hit) return TRUE;
    }
    const BOOL deck = doc == DOC_PPT || doc == DOC_PPTX;
    g_officeShrink = ShrinkForRtf;
    const BOOL random = doc == DOC_DOCX || doc == DOC_ODT || doc == DOC_ODP ||
                        doc == DOC_WORD97 || doc == DOC_XPS || doc == DOC_EPUB || deck;
    const DWORD scanHint = random
        ? FILE_FLAG_RANDOM_ACCESS : FILE_FLAG_SEQUENTIAL_SCAN;
    HANDLE h = CreateFileW(lp, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | scanHint, nullptr);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    LARGE_INTEGER sz;
    std::string rtf;
    BOOL ok = GetFileSizeEx(h, &sz) && sz.QuadPart > 0;
    FileReadCache cache = {};
    const BOOL cached = ok && random
        ? FileReadCacheInit(&cache, h, (unsigned long long)sz.QuadPart) : FALSE;
    void* readCtx = cached ? (void*)&cache : (void*)h;
    auto readFn = cached ? FileReadAtCached : ReadAt;
    int pages = -1, pics = -1;
    if (ok) ok = OoxToRtf(readFn, readCtx, (unsigned long long)sz.QuadPart,
                          doc, rtf, pageTw, marTw,
                          random ? &pages : nullptr, deck ? &pics : nullptr);
    if (ok && pages > 0 && fmtInfo && fmtCch)
        swprintf_s(fmtInfo, fmtCch, L"%s: %d", Tr(deck ? L"Slides" : L"Pages"), pages);
    if (cached) FileReadCacheDestroy(&cache);
    CloseHandle(h);
    if (!ok) return FALSE;
    *out = (char*)HeapAlloc(GetProcessHeap(), 0, rtf.size() + 1);
    if (!*out) return FALSE;
    memcpy(*out, rtf.c_str(), rtf.size() + 1);
    *n = rtf.size();
    /* Cache only modest RTF (≤4 MiB): three slots stay under ~12 MiB total. */
    if (stamped && rtf.size() <= PEEK_DOC_RTF_CACHE_MAX) {
        try {
            DocCached c;
            c.path = path; c.size = fileSize; c.stamp = fileStamp;
            c.pageTw = *pageTw; c.marTw = *marTw;
            if (pages > 0) {
                WCHAR info[64];
                swprintf_s(info, _countof(info), L"%s: %d", Tr(deck ? L"Slides" : L"Pages"), pages);
                c.info = info;
            }
            c.rtf.swap(rtf);
            AcquireSRWLockExclusive(&g_docCacheLock);
            g_docCache[g_docCacheNext++ % PEEK_DOC_CACHE_SLOTS] = std::move(c);
            ReleaseSRWLockExclusive(&g_docCacheLock);
        } catch (...) { }
    }
    return TRUE;
}

/* ---------- .lnk / .torrent → synthetic text (no external deps) ---------- */

static BOOL AllocTextCopy(const std::wstring& w, WCHAR** out, size_t* chars)
{
    *out = (WCHAR*)HeapAlloc(GetProcessHeap(), 0, (w.size() + 1) * sizeof(WCHAR));
    if (!*out) return FALSE;
    if (!w.empty()) memcpy(*out, w.data(), w.size() * sizeof(WCHAR));
    (*out)[w.size()] = 0;
    *chars = w.size();
    return TRUE;
}

static BOOL LoadLnkSummary(const WCHAR* path, WCHAR** out, size_t* chars,
                           WCHAR* fmtInfo, size_t fmtCch)
{
    IShellLinkW* sl = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                IID_IShellLinkW, (void**)&sl)) || !sl)
        return FALSE;
    IPersistFile* pf = nullptr;
    BOOL ok = FALSE;
    std::wstring body;
    if (SUCCEEDED(sl->QueryInterface(IID_IPersistFile, (void**)&pf)) && pf) {
        if (SUCCEEDED(pf->Load(path, STGM_READ))) {
            WCHAR target[LONG_PATH] = {}, args[1024] = {}, dir[LONG_PATH] = {}, desc[1024] = {};
            WIN32_FIND_DATAW fd = {};
            sl->GetPath(target, _countof(target), &fd, SLGP_RAWPATH);
            if (!target[0]) sl->GetPath(target, _countof(target), &fd, 0);
            sl->GetArguments(args, _countof(args));
            sl->GetWorkingDirectory(dir, _countof(dir));
            sl->GetDescription(desc, _countof(desc));
            int show = 0; sl->GetShowCmd(&show);
            body.reserve(512);
            body += L"Windows Shortcut (.lnk)\r\n\r\n";
            body += L"Target:\r\n  "; body += target[0] ? target : L"(unresolved)";
            body += L"\r\n";
            if (args[0]) { body += L"\r\nArguments:\r\n  "; body += args; body += L"\r\n"; }
            if (dir[0])  { body += L"\r\nStart in:\r\n  "; body += dir; body += L"\r\n"; }
            if (desc[0]) { body += L"\r\nComment:\r\n  "; body += desc; body += L"\r\n"; }
            if (fd.cFileName[0] || fd.nFileSizeLow || fd.nFileSizeHigh) {
                WCHAR sz[64]; FormatSizeW(((ULONGLONG)fd.nFileSizeHigh << 32) | fd.nFileSizeLow, sz, _countof(sz));
                body += L"\r\nTarget size: "; body += sz; body += L"\r\n";
            }
            ok = AllocTextCopy(body, out, chars);
            if (ok && fmtInfo && fmtCch) wcsncpy_s(fmtInfo, fmtCch, L"Shortcut", _TRUNCATE);
        }
        pf->Release();
    }
    sl->Release();
    return ok;
}

/* Minimal bencode walk: only string/int/list/dict tokens we need for a card. */
static bool BenStr(const char*& p, const char* end, std::string& s)
{
    if (p >= end || *p < '0' || *p > '9') return false;
    size_t len = 0;
    while (p < end && *p >= '0' && *p <= '9') { len = len * 10 + (size_t)(*p - '0'); if (len > (8u << 20)) return false; ++p; }
    if (p >= end || *p != ':') return false;
    ++p;
    if ((size_t)(end - p) < len) return false;
    s.assign(p, len); p += len;
    return true;
}
static bool BenSkip(const char*& p, const char* end, int depth = 0)
{
    if (p >= end || depth > 32) return false; /* nested lists must not blow the stack */
    if (*p >= '0' && *p <= '9') { /* skip in place: "pieces" can be megabytes */
        size_t len = 0;
        while (p < end && *p >= '0' && *p <= '9') { len = len * 10 + (size_t)(*p - '0'); if (len > (8u << 20)) return false; ++p; }
        if (p >= end || *p != ':' || (size_t)(end - p - 1) < len) return false;
        p += 1 + len;
        return true;
    }
    if (*p == 'i') {
        ++p;
        while (p < end && *p != 'e') ++p;
        if (p >= end) return false; ++p; return true;
    }
    if (*p == 'l' || *p == 'd') {
        const char term = *p; ++p;
        if (term == 'd') {
            while (p < end && *p != 'e') {
                std::string k; if (!BenStr(p, end, k) || !BenSkip(p, end, depth + 1)) return false;
            }
        } else {
            while (p < end && *p != 'e') { if (!BenSkip(p, end, depth + 1)) return false; }
        }
        if (p >= end || *p != 'e') return false; ++p; return true;
    }
    return false;
}
static bool BenInt(const char*& p, const char* end, long long& v)
{
    if (p >= end || *p != 'i') return false;
    ++p; v = 0; bool neg = false;
    if (p < end && *p == '-') { neg = true; ++p; }
    if (p >= end || *p < '0' || *p > '9') return false;
    while (p < end && *p >= '0' && *p <= '9') {
        if (v > (0x7FFFFFFFFFFFFFFFLL - (*p - '0')) / 10) return false; /* no wrap */
        v = v * 10 + (*p - '0'); ++p;
    }
    if (p >= end || *p != 'e') return false; ++p;
    if (neg) v = -v;
    return true;
}

static BOOL LoadTorrentSummary(const WCHAR* path, WCHAR** out, size_t* chars,
                               WCHAR* fmtInfo, size_t fmtCch)
{
    WCHAR lp[LONG_PATH];
    if (!ToLongPath(path, lp, LONG_PATH)) return FALSE;
    HANDLE h = CreateFileW(lp, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    LARGE_INTEGER sz = {};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > (4ll << 20)) {
        CloseHandle(h); return FALSE;
    }
    std::string raw((size_t)sz.QuadPart, '\0');
    DWORD got = 0;
    BOOL rd = ReadFile(h, &raw[0], (DWORD)raw.size(), &got, nullptr);
    CloseHandle(h);
    if (!rd || got < 2 || raw[0] != 'd') return FALSE;
    raw.resize(got);
    const char* p = raw.data();
    const char* end = raw.data() + raw.size();
    ++p; /* 'd' */
    std::string announce, name;
    long long length = -1, pieceLen = -1;
    int fileCount = 0;
    std::wstring body;
    body += L"BitTorrent metainfo (.torrent)\r\n\r\n";
    while (p < end && *p != 'e') {
        std::string key;
        if (!BenStr(p, end, key)) break;
        if (key == "announce") {
            std::string v; if (!BenStr(p, end, v)) break;
            announce = v;
        } else if (key == "info") {
            if (p >= end || *p != 'd') { BenSkip(p, end); continue; }
            ++p;
            while (p < end && *p != 'e') {
                std::string ik;
                if (!BenStr(p, end, ik)) break;
                if (ik == "name") {
                    std::string v; if (!BenStr(p, end, v)) break;
                    name = v;
                } else if (ik == "length") {
                    if (!BenInt(p, end, length)) break;
                } else if (ik == "piece length") {
                    if (!BenInt(p, end, pieceLen)) break;
                } else if (ik == "files") {
                    if (p >= end || *p != 'l') { BenSkip(p, end); continue; }
                    ++p;
                    while (p < end && *p != 'e') {
                        if (*p == 'd') {
                            ++p; ++fileCount;
                            while (p < end && *p != 'e') {
                                std::string fk; if (!BenStr(p, end, fk) || !BenSkip(p, end)) break;
                            }
                            if (p < end && *p == 'e') ++p;
                        } else if (!BenSkip(p, end)) break;
                    }
                    if (p < end && *p == 'e') ++p;
                } else if (!BenSkip(p, end)) break;
            }
            if (p < end && *p == 'e') ++p;
        } else if (!BenSkip(p, end)) break;
    }
    auto utf8 = [](const std::string& s) -> std::wstring {
        if (s.empty()) return {};
        int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
        if (n <= 0) n = MultiByteToWideChar(CP_ACP, 0, s.data(), (int)s.size(), nullptr, 0);
        std::wstring w(n > 0 ? n : 0, 0);
        if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
        if (w.empty() && !s.empty()) {
            n = MultiByteToWideChar(CP_ACP, 0, s.data(), (int)s.size(), nullptr, 0);
            w.resize(n > 0 ? n : 0);
            if (n > 0) MultiByteToWideChar(CP_ACP, 0, s.data(), (int)s.size(), &w[0], n);
        }
        return w;
    };
    if (!name.empty()) { body += L"Name:\r\n  "; body += utf8(name); body += L"\r\n"; }
    if (!announce.empty()) { body += L"\r\nAnnounce:\r\n  "; body += utf8(announce); body += L"\r\n"; }
    if (length >= 0) {
        WCHAR szBuf[64]; FormatSizeW((ULONGLONG)length, szBuf, _countof(szBuf));
        body += L"\r\nSize: "; body += szBuf; body += L"\r\n";
    }
    if (fileCount > 0) {
        WCHAR nbuf[32]; swprintf_s(nbuf, L"%d", fileCount);
        body += L"Files: "; body += nbuf; body += L"\r\n";
    }
    if (pieceLen > 0) {
        WCHAR szBuf[64]; FormatSizeW((ULONGLONG)pieceLen, szBuf, _countof(szBuf));
        body += L"Piece length: "; body += szBuf; body += L"\r\n";
    }
    if (!AllocTextCopy(body, out, chars)) return FALSE;
    if (fmtInfo && fmtCch) wcsncpy_s(fmtInfo, fmtCch, L"Torrent", _TRUNCATE);
    return TRUE;
}

BOOL LoadTextFile(const WCHAR* path, WCHAR** out, size_t* chars,
                  WCHAR* fmtInfo, size_t fmtCch)
{
    if (!out || !chars || !path || !path[0]) return FALSE;
    *out = nullptr; *chars = 0;
    if (fmtInfo && fmtCch) fmtInfo[0] = 0;
    const WCHAR* ext = PathFindExtensionW(path);
    if (ext && !_wcsicmp(ext, L".lnk"))
        return LoadLnkSummary(path, out, chars, fmtInfo, fmtCch);
    if (ext && !_wcsicmp(ext, L".torrent"))
        return LoadTorrentSummary(path, out, chars, fmtInfo, fmtCch);
    WCHAR lp[LONG_PATH];
    if (!ToLongPath(path, lp, LONG_PATH)) return FALSE;
    const OoxKind kind = OoxKindForPath(path);
    const DWORD scanHint = OoxKindNeedsRandomAccess(kind)
        ? FILE_FLAG_RANDOM_ACCESS : FILE_FLAG_SEQUENTIAL_SCAN;
    HANDLE h = CreateFileW(lp, GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | scanHint, nullptr);
    if (h == INVALID_HANDLE_VALUE) return FALSE;

    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart == 0) { CloseHandle(h); return FALSE; }

    if (kind != OOX_NONE && !IsSheetPath(path)) {
        const BOOL ok = LoadStructured(path, h, (unsigned long long)sz.QuadPart, out, chars,
                                       fmtInfo, fmtCch);
        CloseHandle(h);
        return ok;
    }
    if (IsSheetPath(path) && _wcsicmp(PathFindExtensionW(path), L".json")) {
        CloseHandle(h);
        return FALSE; /* tabular formats load through LoadSheetFile (grid) */
    }

    const int cap = g_settings.MaxTextBytes > 0 ? g_settings.MaxTextBytes : (512 << 10);
    size_t n = (size_t)MinVal(sz.QuadPart, (LONGLONG)cap);
    char* buf = (char*)HeapAlloc(GetProcessHeap(), 0, n + 2);
    if (!buf) { CloseHandle(h); return FALSE; }

    const BOOL readOk = ReadExactSequential(h, buf, n);
    CloseHandle(h);
    if (!readOk) { HeapFree(GetProcessHeap(), 0, buf); return FALSE; }
    buf[n] = buf[n + 1] = 0;

    DecodeTextBytes(buf, (DWORD)n, sz.QuadPart, out, chars); /* frees buf */
    FormatJsonText(path, out, chars);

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
    if (!m) return;
    memset(m, 0, sizeof(*m));
    WCHAR lp[LONG_PATH];
    if (!ToLongPath(path, lp, LONG_PATH)) return;
    /* one query, no handle: opening the file also woke the antivirus */
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (GetFileAttributesExW(lp, GetFileExInfoStandard, &fa)) {
        m->size = ((ULONGLONG)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
        m->created = fa.ftCreationTime;
        m->accessed = fa.ftLastAccessTime;
        m->modified = fa.ftLastWriteTime;
        m->attributes = fa.dwFileAttributes;
        m->valid = TRUE;
    }
}

void ReadFileDetails(const WCHAR* path, FileDetails* d, const FileMeta* meta)
{
    if (!d) return;
    memset(d, 0, sizeof(*d));
    if (!path || !path[0]) return;
    GetTypeDescW(path, d->type, _countof(d->type));

    WCHAR lp[LONG_PATH] = {};
    const BOOL havePath = ToLongPath(path, lp, LONG_PATH);
    WIN32_FILE_ATTRIBUTE_DATA fa = {};
    BOOL haveAttrs = FALSE;
    if (meta && meta->valid) {
        fa.ftCreationTime = meta->created;
        fa.ftLastAccessTime = meta->accessed;
        fa.ftLastWriteTime = meta->modified;
        fa.dwFileAttributes = meta->attributes;
        haveAttrs = TRUE;
    } else if (havePath) haveAttrs = GetFileAttributesExW(lp, GetFileExInfoStandard, &fa);
    if (haveAttrs) {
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
        if (SHGetFileInfoW(path, FILE_ATTRIBUTE_NORMAL, &sfi, sizeof(sfi),
                           SHGFI_ICON | SHGFI_LARGEICON | SHGFI_USEFILEATTRIBUTES))
            d->icon = sfi.hIcon;
    }

    /* Explorer "Details" properties, when the type has them */
    static const struct { const WCHAR* name; const WCHAR* key; } pr[] = {
        { L"System.Title",                  L"Title" },
        { L"System.Author",                 L"Author" },
        { L"System.Media.Duration",         L"Duration" },
        { L"System.Music.Artist",           L"Artist" },
        { L"System.Music.AlbumTitle",       L"Album" },
        { L"System.Music.Genre",            L"Genre" },
        { L"System.Audio.SampleRate",       L"SampleRate" },
        { L"System.Audio.ChannelCount",     L"Channels" },
        { L"System.Audio.EncodingBitrate",  L"Bitrate" },
        { L"System.Video.FrameWidth",       L"VideoWidth" },
        { L"System.Video.FrameHeight",      L"VideoHeight" },
        { L"System.Video.FrameRate",        L"FrameRate" },
        { L"System.Video.EncodingBitrate",  L"VideoBitrate" },
        { L"System.Image.Dimensions",       L"Dimensions" },
        { L"System.Document.PageCount",     L"Pages" },
        { L"System.Comment",                L"Comment" },
    };
    IShellItem2* psi = nullptr;
    if (FAILED(SHCreateItemFromParsingName(path, nullptr, IID_PPV_ARGS(&psi))) || !psi) return;
    IPropertyStore* ps = nullptr;
    if (SUCCEEDED(psi->GetPropertyStore(GPS_BESTEFFORT, IID_PPV_ARGS(&ps))) && ps) {
        for (const auto& p : pr) {
            PROPERTYKEY key;
            PROPVARIANT pv;
            PropVariantInit(&pv);
            if (SUCCEEDED(PSGetPropertyKeyFromName(p.name, &key)) &&
                SUCCEEDED(ps->GetValue(key, &pv))) {
                PWSTR txt = nullptr;
                if (pv.vt != VT_EMPTY &&
                    SUCCEEDED(PSFormatForDisplayAlloc(key, pv, PDFF_DEFAULT, &txt)) && txt) {
                    if (txt[0] && d->n < (int)_countof(d->prop)) {
                        d->prop[d->n].key = p.key;
                        wcsncpy_s(d->prop[d->n].val, txt, _TRUNCATE);
                        ++d->n;
                    }
                }
                if (txt) CoTaskMemFree(txt);
            }
            PropVariantClear(&pv);
        }
        ps->Release();
    }
    psi->Release();
}

/* ---------- EXIF orientation (QuickPeek yunhuaCN) ---------- */

/* rotate a decoded bitmap per EXIF orientation; <=1 or >8 means "none" */
void ApplyExifOrientation(int orientation, Gdiplus::Bitmap* bmp)
{
    if (!bmp || orientation < 2 || orientation > 8) return;
    Gdiplus::RotateFlipType rf;
    switch (orientation) {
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

/* path variant for callers that decoded elsewhere: one cheap metadata read */
void ApplyExifOrientation(const WCHAR* path, Gdiplus::Bitmap* bmp)
{
    if (!path || !path[0] || !bmp) return;
    int o = 0;
    IWICImagingFactory* fac = WicFactory();
    if (fac) {
        WCHAR lp[LONG_PATH];
        IWICBitmapDecoder* dec = nullptr;
        if (ToLongPath(path, lp, LONG_PATH) &&
            SUCCEEDED(fac->CreateDecoderFromFilename(lp, nullptr, GENERIC_READ,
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
    }
    /* Fallback: property on the decoded bitmap (unscaled GDI+ path keeps it). */
    if (o < 1 || o > 8) {
        GdiplusEnsure();
        UINT sz = bmp->GetPropertyItemSize(PropertyTagOrientation);
        if (sz >= sizeof(Gdiplus::PropertyItem)) {
            Gdiplus::PropertyItem* pi = (Gdiplus::PropertyItem*)HeapAlloc(GetProcessHeap(), 0, sz);
            if (pi && bmp->GetPropertyItem(PropertyTagOrientation, sz, pi) == Gdiplus::Ok &&
                pi->value && pi->length >= sizeof(SHORT)) {
                SHORT orientation = 0;
                memcpy(&orientation, pi->value, sizeof(orientation));
                o = (int)orientation;
            }
            if (pi) HeapFree(GetProcessHeap(), 0, pi);
        }
    }
    ApplyExifOrientation(o, bmp);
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
    if (truncated) *truncated = FALSE;
    if (!dir || !dir[0] || !out || cap <= 0) return 0;
    WCHAR pat[LONG_PATH + 4];
    if (!ToLongPath(dir, pat, _countof(pat))) return 0;
    size_t pathChars = wcslen(pat);
    while (pathChars && (pat[pathChars - 1] == L'\\' || pat[pathChars - 1] == L'/'))
        pat[--pathChars] = 0;
    if (pathChars + 2 >= _countof(pat)) return 0;
    pat[pathChars++] = L'\\';
    pat[pathChars++] = L'*';
    pat[pathChars] = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int n = 0;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if (n >= cap) { if (truncated) *truncated = TRUE; break; }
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

/* swprintf prints '.' in the C locale, so "1.5 MB" ignored the region
   format (de: 1,5 MB · nl: 1,5 MB · en: 1.5 MB). LOCALE_SDECIMAL is read
   into the inactive buffer and published with one aligned-pointer store —
   FormatSizeW runs on every paint/hover thread, so the fast path reads the
   pointer with no lock and never sees a half-written separator. */
static WCHAR g_decSepBuf[2][8] = { L".", L"." };
static const WCHAR* volatile g_decSep = g_decSepBuf[0];

void LocaleCacheRefresh(void)
{
    /* FormatSizeW's fast path never initializes lazily: keep the default in
       both buffers so the very first call before any refresh is correct too. */
    const WCHAR* cur = g_decSep;
    WCHAR* other = g_decSepBuf[cur == g_decSepBuf[0] ? 1 : 0];
    other[0] = L'.';
    other[1] = 0;
    if (!GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_SDECIMAL, other, 8) || !other[0]) {
        other[0] = L'.';
        other[1] = 0;
    }
    g_decSep = other; /* publish: aligned-pointer store, readers see old or new */
}

void FormatSizeW(ULONGLONG bytes, WCHAR* out, size_t cch)
{
    if (bytes < 1024) { swprintf_s(out, cch, L"%llu B", bytes); return; }
    double div; int dig; const WCHAR* unit;
    if (bytes < 1 << 20)         { div = 1024.0;       dig = 1; unit = L"KB"; }
    else if (bytes < 1ULL << 30) { div = 1048576.0;    dig = 1; unit = L"MB"; }
    else                         { div = 1073741824.0; dig = 2; unit = L"GB"; }
    const WCHAR* const sep = g_decSep;
    if (sep[0] == L'.' && !sep[1]) { /* C-locale twin: plain path */
        swprintf_s(out, cch, L"%.*f %s", dig, bytes / div, unit);
        return;
    }
    WCHAR raw[40];
    swprintf_s(raw, _countof(raw), L"%.*f", dig, bytes / div);
    const WCHAR* dot = wcschr(raw, L'.');
    if (dot) swprintf_s(out, cch, L"%.*s%s %s", (int)(dot - raw), raw, sep, unit);
    else     swprintf_s(out, cch, L"%s %s", raw, unit);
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
    if (!path || !path[0] || !cch) return;
    /* Extension-keyed LRU: SHGetFileInfo with USEFILEATTRIBUTES is a registry
       walk — cheap per call, but TipsUpdate/cards hit it often while paging.
       The lock keeps the insert path (memmove shift) off the read path: this
       runs on paint and worker threads at once. */
    const WCHAR* e = PathFindExtensionW(path);
    static struct { WCHAR ext[32]; WCHAR desc[128]; } cache[32] = {};
    static int cacheN = 0;
    static SRWLOCK s_lock = SRWLOCK_INIT;
    if (e && e[0] && e[0] == L'.') {
        AcquireSRWLockShared(&s_lock);
        for (int i = 0; i < cacheN; ++i) {
            if (!_wcsicmp(cache[i].ext, e)) {
                wcsncpy_s(out, cch, cache[i].desc, _TRUNCATE);
                ReleaseSRWLockShared(&s_lock);
                return;
            }
        }
        ReleaseSRWLockShared(&s_lock);
    }
    SHFILEINFOW sfi = {};
    /* Registry lookup by extension only: do not touch the actual file again. */
    if (SHGetFileInfoW(path, FILE_ATTRIBUTE_NORMAL,
                       &sfi, sizeof(sfi), SHGFI_TYPENAME | SHGFI_USEFILEATTRIBUTES) && sfi.szTypeName[0]) {
        wcsncpy_s(out, cch, sfi.szTypeName, _TRUNCATE);
        if (e && e[0] == L'.' && wcslen(e) < 32) {
            AcquireSRWLockExclusive(&s_lock);
            if (cacheN >= 32) {
                memmove(&cache[0], &cache[1], sizeof(cache[0]) * 31);
                cacheN = 31;
            }
            wcsncpy_s(cache[cacheN].ext, e, _TRUNCATE);
            wcsncpy_s(cache[cacheN].desc, sfi.szTypeName, _TRUNCATE);
            ++cacheN;
            ReleaseSRWLockExclusive(&s_lock);
        }
        return;
    }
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
    if (GetObjectW(hb, sizeof(bm), &bm) != sizeof(bm) ||
        bm.bmWidth <= 0 || bm.bmHeight <= 0 ||
        (ULONGLONG)bm.bmWidth * (ULONGLONG)bm.bmHeight > (64ull << 20) / 4u) {
        DeleteObject(hb); return FALSE;
    }

    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = bm.bmWidth;
    bi.bmiHeader.biHeight = -bm.bmHeight; /* top-down */
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    const ULONGLONG bitsSz64 = 4ull * (ULONGLONG)bm.bmWidth * (ULONGLONG)bm.bmHeight;
    if (bitsSz64 > MAXDWORD || bitsSz64 > SIZE_MAX - sizeof(BITMAPINFOHEADER)) {
        DeleteObject(hb); return FALSE;
    }
    const SIZE_T dibSize = sizeof(BITMAPINFOHEADER) + (SIZE_T)bitsSz64;
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, dibSize);
    BOOL ok = FALSE;
    if (g) {
        void* p = GlobalLock(g);
        if (p) {
            memcpy(p, &bi.bmiHeader, sizeof(BITMAPINFOHEADER));
            HDC dc = GetDC(hwnd);
            if (dc) {
                ok = GetDIBits(dc, hb, 0, (UINT)bm.bmHeight,
                               (BYTE*)p + sizeof(BITMAPINFOHEADER), &bi, DIB_RGB_COLORS) == bm.bmHeight;
                ReleaseDC(hwnd, dc);
            }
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

/* ---------- PE header report (.exe/.dll/…) ---------- */

BOOL IsPePath(const WCHAR* path)
{
    static const WCHAR* exts[] = {
        L".exe", L".dll", L".sys", L".ocx", L".cpl", L".scr", L".drv",
        L".mui", L".ax", L".acm", L".tlb", L".efi", L".mun", L".fon",
        L".pyd", L".node", nullptr
    };
    const WCHAR* e = PathFindExtensionW(path);
    if (!e || !*e) return FALSE;
    for (int i = 0; exts[i]; ++i)
        if (!_wcsicmp(e, exts[i])) return TRUE;
    return FALSE;
}

static BOOL PeReadAt(HANDLE h, DWORD off, void* dst, DWORD n)
{
    LARGE_INTEGER pos; pos.QuadPart = off;
    DWORD got = 0;
    if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) return FALSE;
    return ReadFile(h, dst, n, &got, nullptr) && got == n;
}

/* PE header fields for the EXE/DLL/SCR details card: the card already shows
   the icon, dates and the version resource; these fields go below them.
   Same parsing as the old text report (all offset fixes included), but the
   output lands in a struct the painter can lay out. */
BOOL LoadPeCard(const WCHAR* path, PeCardInfo* out, WCHAR* fmt, size_t fmtCch)
{
    if (!out || !path || !path[0]) return FALSE;
    memset(out, 0, sizeof(*out));
    WCHAR lp[LONG_PATH];
    if (!ToLongPath(path, lp, LONG_PATH)) return FALSE;
    HANDLE h = CreateFileW(lp, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    BOOL ok = FALSE;
    DWORD head = 0;
    BYTE* buf = nullptr;
    LARGE_INTEGER sz = {};
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 64 && sz.QuadPart <= (2u << 30)) {
        /* 32 KiB: packers push the section table past the old 16 KiB window */
        head = (DWORD)MinVal<LONGLONG>(sz.QuadPart, 32768);
        buf = (BYTE*)HeapAlloc(GetProcessHeap(), 0, head);
        DWORD got = 0;
        if (buf && ReadFile(h, buf, head, &got, nullptr) && got >= 64
            && buf[0] == 'M' && buf[1] == 'Z') {
            const DWORD peAt = *(const DWORD*)(buf + 0x3C);
            if (got < 248 || peAt > got - 248 || *(const DWORD*)(buf + peAt) != 0x00004550u) {
                /* not a valid PE image */
            } else {
                const WORD machine   = *(const WORD*)(buf + peAt + 4);
                const WORD nSections = *(const WORD*)(buf + peAt + 6);
                const DWORD stamp    = *(const DWORD*)(buf + peAt + 8);
                const WORD optSize   = *(const WORD*)(buf + peAt + 20);
                const WORD coffChar  = *(const WORD*)(buf + peAt + 22);
                const BYTE* opt = buf + peAt + 24;
                if (optSize >= 70 && (const BYTE*)opt + optSize <= buf + got
                    && (*(const WORD*)(opt) == 0x10B || *(const WORD*)(opt) == 0x20B)) {
                    const BOOL plus = *(const WORD*)opt == 0x20B;
                    const WORD linkerMaj = opt[2], linkerMin = opt[3];
                    const DWORD sizeCode = *(const DWORD*)(opt + 4);
                    const DWORD entry    = *(const DWORD*)(opt + 16);
                    const ULONGLONG base = plus ? *(const ULONGLONG*)(opt + 24)
                                                : *(const DWORD*)(opt + 28);
                    const WORD osMaj  = *(const WORD*)(opt + 40);
                    const WORD osMin  = *(const WORD*)(opt + 42);
                    const WORD subMaj = *(const WORD*)(opt + 48);
                    const WORD subMin = *(const WORD*)(opt + 50);
                    const WORD subsystem = *(const WORD*)(opt + 68);
                    const WORD dllChar   = *(const WORD*)(opt + 70);
                    DWORD dirRva[16] = {}, dirSz[16] = {};
                    DWORD rvaN = plus ? *(const DWORD*)(opt + 108) : *(const DWORD*)(opt + 92);
                    const BYTE* dirs = opt + (plus ? 112 : 96);
                    if (rvaN > 16) rvaN = 16;
                    if (optSize >= (plus ? 112u : 96u)
                        && (const BYTE*)dirs + (size_t)rvaN * 8 <= buf + got) {
                        for (DWORD i = 0; i < rvaN; ++i) {
                            dirRva[i] = *(const DWORD*)(dirs + i * 8);
                            dirSz[i]  = *(const DWORD*)(dirs + i * 8 + 4);
                        }
                    } else rvaN = 0;

                    struct { DWORD va, vsz, raw, rptr, ch; char name[9]; } sec[32] = {};
                    WORD nSec = nSections;
                    if (nSec > 32) nSec = 32;
                    const BYTE* sh = opt + optSize;
                    if ((const BYTE*)sh + (size_t)nSec * 40 > buf + got) nSec = 0;
                    for (WORD i = 0; i < nSec; ++i) {
                        memcpy(sec[i].name, sh + (size_t)i * 40, 8);
                        sec[i].name[8] = 0;
                        sec[i].vsz  = *(const DWORD*)(sh + (size_t)i * 40 + 8);
                        sec[i].va   = *(const DWORD*)(sh + (size_t)i * 40 + 12);
                        sec[i].raw  = *(const DWORD*)(sh + (size_t)i * 40 + 16);
                        sec[i].rptr = *(const DWORD*)(sh + (size_t)i * 40 + 20);
                        sec[i].ch   = *(const DWORD*)(sh + (size_t)i * 40 + 36);
                    }
                    auto rvaToRaw = [&](DWORD rva) -> long long {
                        if (rva < (nSec ? sec[0].va : 0) && rva < 16384) return rva;
                        for (WORD i = 0; i < nSec; ++i)
                            if (rva >= sec[i].va && rva < sec[i].va + MaxVal(1, sec[i].vsz))
                                return (long long)rva - sec[i].va + sec[i].rptr;
                        return -1;
                    };
                    auto put = [&](WCHAR* dst, size_t cch, const WCHAR* f, ...) {
                        va_list ap;
                        va_start(ap, f);
                        _vsnwprintf_s(dst, cch, _TRUNCATE, f, ap);
                        va_end(ap);
                    };

                    const WCHAR* mach = L"?";
                    if (machine == 0x014C) mach = L"x86 (PE32)";
                    else if (machine == 0x8664) mach = plus ? L"x64 (PE32+)" : L"x64 (PE32)";
                    else if (machine == 0xAA64) mach = L"ARM64 (PE32+)";
                    else if (machine == 0x01C4) mach = L"ARM (PE32)";
                    else if (machine == 0x01C0) mach = L"ARM (legacy)";
                    else if (machine == 0x0200) mach = L"IA-64 (PE32+)";
                    else if (machine == 0x5032) mach = L"RISC-V 64 (PE32+)";
                    else if (machine == 0x5064) mach = L"LoongArch 64 (PE32+)";
                    const WCHAR* sub = L"?";
                    switch (subsystem) {
                    case 1: sub = L"Native"; break;
                    case 2: sub = L"GUI"; break;
                    case 3: sub = L"Console"; break;
                    case 9: sub = L"Windows CE"; break;
                    case 10: sub = L"EFI application"; break;
                    case 11: sub = L"EFI boot driver"; break;
                    case 12: sub = L"EFI runtime driver"; break;
                    case 13: sub = L"EFI ROM"; break;
                    case 14: sub = L"Xbox"; break;
                    }

                    put(out->machine, _countof(out->machine), L"0x%04X \x2022 %ls", machine, mach);
                    put(out->subsystem, _countof(out->subsystem),
                        L"%ls %u.%u", sub, subMaj, subMin);
                    FILETIME ft, local;
                    SYSTEMTIME st = {};
                    const LONGLONG ll = (LONGLONG)stamp * 10000000LL + 116444736000000000LL;
                    ft.dwLowDateTime = (DWORD)ll; ft.dwHighDateTime = (DWORD)(ll >> 32);
                    if (stamp && FileTimeToLocalFileTime(&ft, &local) && FileTimeToSystemTime(&local, &st))
                        put(out->linkTime, _countof(out->linkTime),
                            L"%04u-%02u-%02u %02u:%02u", st.wYear, st.wMonth, st.wDay,
                            st.wHour, st.wMinute);
                    else
                        wcscpy_s(out->linkTime, _countof(out->linkTime), L"not stamped");
                    put(out->linker, _countof(out->linker), L"%u.%u \x2022 Windows %u.%u",
                        linkerMaj, linkerMin, osMaj, osMin);
                    put(out->entry, _countof(out->entry), L"RVA 0x%X \x2022 base 0x%0*llX",
                        entry, plus ? 16 : 8, (unsigned long long)base);
                    {
                        DWORD sizeInit = 0, sizeImage = 0;
                        if (optSize >= 12) sizeInit = *(const DWORD*)(opt + 8);
                        if (optSize >= 60) sizeImage = *(const DWORD*)(opt + 56);
                        WCHAR a[32], b[32];
                        FormatSizeW(sizeCode, a, 32);
                        FormatSizeW(sizeInit, b, 32);
                        put(out->sizes, _countof(out->sizes),
                            L"code %ls \x2022 data %ls \x2022 image 0x%X", a, b, sizeImage);
                    }
                    {
                        wchar_t* p = out->features;
                        size_t left = _countof(out->features);
                        auto app = [&](const WCHAR* w) {
                            const size_t n = wcslen(w);
                            if (left > n + 3) { wcscpy_s(p, left, w); p += n; left -= n; }
                        };
                        app(L"");
                        if (coffChar & 0x2000) app(L"DLL ");
                        if (coffChar & 0x0020) app(L"LargeAddress ");
                        if (dllChar & 0x0040) app(L"ASLR ");
                        if (dllChar & 0x0100) app(L"DEP ");
                        if (dllChar & 0x0020) app(L"HighEntropyVA ");
                        if (dllChar & 0x4000) app(L"CFG ");
                        if (dllChar & 0x0400) app(L"no-SEH ");
                        if (dllChar & 0x1000) app(L"AppContainer ");
                        if (dllChar & 0x8000) app(L"TerminalServer ");
                        if (out->features[0] == 0) wcscpy_s(out->features, _countof(out->features), L"none");
                    }

                    /* data directories: name the meaningful ones */
                    if (rvaN) {
                        static const struct { int idx; const WCHAR* n; } dirNames[] = {
                            { 0, L"export" }, { 1, L"import" }, { 2, L"resources" },
                            { 3, L"exception" }, { 4, L"certificate" }, { 5, L"relocations" },
                            { 6, L"debug" }, { 9, L"TLS" }, { 10, L"load config" },
                            { 12, L"IAT" }, { 13, L"delay imports" }, { 14, L".NET" },
                        };
                        wchar_t* p = out->dirs;
                        size_t left = _countof(out->dirs);
                        int shownD = 0;
                        for (const auto& dn : dirNames) {
                            if (dn.idx >= (int)rvaN || (!dirRva[dn.idx] && !dirSz[dn.idx])) continue;
                            if (shownD >= 8) break;
                            const size_t n = wcslen(dn.n);
                            if (left > n + 3) {
                                if (shownD) { wcscpy_s(p, left, L", "); p += 2; left -= 2; }
                                wcscpy_s(p, left, dn.n); p += n; left -= n;
                                ++shownD;
                            }
                        }
                    }
                    if (rvaN >= 5 && dirSz[4]) {
                        wchar_t* p = out->features + wcslen(out->features);
                        const size_t left = _countof(out->features) - wcslen(out->features);
                        if (left > 20) wcscpy_s(p, left, L" \x2022 Signed");
                    }

                    /* .NET: CLR version + architecture flavour from the flags */
                    if (rvaN >= 15 && dirRva[14]) {
                        const long long at = rvaToRaw(dirRva[14]);
                        BYTE ch[24] = {};
                        if (at >= 0 && at + 24 <= (long long)sz.QuadPart && dirSz[14] >= 20
                            && PeReadAt(h, (DWORD)at, ch, 24)) {
                            const DWORD clrFlags = *(const DWORD*)(ch + 16);
                            put(out->runtime, _countof(out->runtime), L".NET CLR %u.%u%ls",
                                *(const WORD*)(ch + 2), *(const WORD*)(ch + 4),
                                clrFlags & 0x2 ? L", x86" : clrFlags & 0x8 ? L", AnyCPU 32-bit" : L"");
                        }
                    }

                    /* imports */
                    if (rvaN >= 2 && dirRva[1]) {
                        const long long at = rvaToRaw(dirRva[1]);
                        DWORD dllN = 0, fnN = 0;
                        WCHAR names[10][36] = {};
                        if (at >= 0) {
                            for (DWORD i = 0; i < 64; ++i) {
                                DWORD d[5];
                                if (!PeReadAt(h, (DWORD)at + i * 20, d, 20)) break;
                                if (!d[3]) break; /* terminator */
                                const long long nat = rvaToRaw(d[3]);
                                BYTE nm[52] = {};
                                if (nat < 0 || !PeReadAt(h, (DWORD)nat, nm, 50)) break;
                                nm[50] = 0;
                                ++dllN;
                                if (dllN <= 10)
                                    MultiByteToWideChar(CP_UTF8, 0, (const char*)nm, -1,
                                                        names[dllN - 1], 36);
                                DWORD thunk = d[0] ? d[0] : d[4];
                                const long long tat = rvaToRaw(thunk);
                                if (tat < 0 || tat + 4096 > (long long)sz.QuadPart) continue;
                                BYTE th[4096];
                                DWORD cap = (DWORD)MinVal<LONGLONG>(sz.QuadPart - tat, 4096);
                                cap -= cap % (plus ? 8 : 4);
                                if (cap && PeReadAt(h, (DWORD)tat, th, cap)) {
                                    const int es = plus ? 8 : 4;
                                    for (DWORD k = 0; k + es <= cap; k += es) {
                                        const ULONGLONG v = plus
                                            ? *(const ULONGLONG*)(th + k)
                                            : *(const DWORD*)(th + k);
                                        if (!v) break;
                                        if (plus ? (v >> 63) : (v >> 31)) continue; /* ordinal */
                                        ++fnN;
                                    }
                                }
                            }
                        }
                        if (dllN) {
                            put(out->imports, _countof(out->imports),
                                L"%lu modules / %lu functions", (unsigned long)dllN, (unsigned long)fnN);
                            wchar_t* p = out->imports + wcslen(out->imports);
                            size_t left = _countof(out->imports) - wcslen(out->imports);
                            for (DWORD i = 0; i < 10 && names[i][0] && left > 2; ++i) {
                                const size_t n = wcslen(names[i]);
                                if (left > n + 2) { *p++ = L' '; --left; wcscpy_s(p, left, names[i]); p += n; left -= n; }
                            }
                        }
                    }

                    /* delayed imports: modules only */
                    if (rvaN >= 14 && dirRva[13]) {
                        const long long at = rvaToRaw(dirRva[13]);
                        DWORD delayN = 0;
                        if (at >= 0)
                            for (DWORD i = 0; i < 64; ++i) {
                                BYTE dd[32] = {};
                                if (!PeReadAt(h, (DWORD)at + i * 32, dd, 32)) break;
                                if (!*(const DWORD*)(dd + 4) && !*(const DWORD*)(dd + 12)
                                    && !*(const DWORD*)(dd + 16)) break;
                                ++delayN;
                            }
                        if (delayN) {
                            wchar_t* p = out->dirs + wcslen(out->dirs);
                            const size_t left = _countof(out->dirs) - wcslen(out->dirs);
                            WCHAR one[32];
                            swprintf_s(one, L"%lu delay", (unsigned long)delayN);
                            if (left > wcslen(one) + 3) { wcscpy_s(p, left, L", "); wcscat_s(p, left, one); }
                        }
                    }

                    /* exports */
                    if (rvaN >= 1 && dirRva[0]) {
                        const long long at = rvaToRaw(dirRva[0]);
                        BYTE ed[40];
                        if (at >= 0 && PeReadAt(h, (DWORD)at, ed, 40)) {
                            const DWORD nameRva = *(const DWORD*)(ed + 12);
                            char self[64] = {};
                            if (nameRva) {
                                const long long nat = rvaToRaw(nameRva);
                                if (nat >= 0) PeReadAt(h, (DWORD)nat, self, 60);
                            }
                            if (self[0])
                                put(out->exports, _countof(out->exports),
                                    L"%lu functions as %hs", *(const DWORD*)(ed + 20), self);
                            else
                                put(out->exports, _countof(out->exports), L"%lu functions",
                                    *(const DWORD*)(ed + 20));
                        }
                    }

                    /* resources: types + entries, named when known */
                    if (rvaN >= 3 && dirRva[2]) {
                        const long long at = rvaToRaw(dirRva[2]);
                        int types = 0, leaves = 0;
                        BYTE rd[16] = {};
                        if (at >= 0 && at + 16 <= (long long)sz.QuadPart
                            && PeReadAt(h, (DWORD)at, rd, 16)) {
                            const int nTop = (int)(rd[12] | rd[13] << 8) + (int)(rd[14] | rd[15] << 8);
                            if (nTop > 0 && nTop <= 64) {
                                static const struct { WORD id; const WCHAR* n; } resNames[] = {
                                    { 1, L"cursors" }, { 2, L"bitmaps" }, { 3, L"icons" },
                                    { 4, L"menus" }, { 5, L"dialogs" }, { 6, L"string tables" },
                                    { 8, L"fonts" }, { 9, L"accelerators" }, { 11, L"message tables" },
                                    { 12, L"cursor groups" }, { 14, L"icon groups" },
                                    { 16, L"version" }, { 23, L"HTML" }, { 24, L"manifest" },
                                };
                                WCHAR list[64] = {};
                                for (int i = 0; i < nTop; ++i) {
                                    BYTE e[8] = {};
                                    if (!PeReadAt(h, (DWORD)at + 16 + i * 8, e, 8)) break;
                                    ++types;
                                    const WORD id = (WORD)(e[0] | e[1] << 8);
                                    if (!(e[0] & 0x80) && wcslen(list) < 40) {
                                        for (const auto& rn : resNames)
                                            if (rn.id == id) {
                                                wcscat_s(list, L", ");
                                                wcscat_s(list, rn.n);
                                                break;
                                            }
                                    }
                                    const DWORD off = *(const DWORD*)(e + 4);
                                    if (!(off & 0x80000000u)) { ++leaves; continue; }
                                    const long long sub2 = rvaToRaw(dirRva[2] + (off & 0x7FFFFFFFu));
                                    BYTE rd2[16] = {};
                                    if (sub2 < 0 || sub2 + 16 > (long long)sz.QuadPart
                                        || !PeReadAt(h, (DWORD)sub2, rd2, 16)) continue;
                                    const int nName = (int)(rd2[12] | rd2[13] << 8)
                                                    + (int)(rd2[14] | rd2[15] << 8);
                                    leaves += MinVal(nName, 4096);
                                }
                                put(out->resources, _countof(out->resources),
                                    L"%d types / %d entries%ls%ls", types, leaves,
                                    list[0] ? L": " : L"", list[0] ? list + 2 : L"");
                            }
                        }
                    }

                    /* debug directory: the PDB tells where the binary was built */
                    if (rvaN >= 7 && dirRva[6]) {
                        const long long at = rvaToRaw(dirRva[6]);
                        const DWORD n = MinVal<DWORD>(dirSz[6] / 28, 32);
                        for (DWORD i = 0; i < n; ++i) {
                            BYTE dd[28] = {};
                            if (!PeReadAt(h, (DWORD)at + i * 28, dd, 28)) break;
                            const DWORD type  = *(const DWORD*)(dd + 12);
                            const DWORD dSize = *(const DWORD*)(dd + 16);
                            const DWORD dPtr  = *(const DWORD*)(dd + 24);
                            if (type != 2 || !dSize
                                || (ULONGLONG)dPtr + dSize > (ULONGLONG)sz.QuadPart) continue;
                            BYTE cv[300] = {};
                            const DWORD cb = MinVal<DWORD>(dSize, 296);
                            if (!PeReadAt(h, dPtr, cv, cb)) continue;
                            const char* pdb = nullptr;
                            if (cb > 26 && !memcmp(cv, "RSDS", 4)) pdb = (const char*)cv + 24;
                            else if (cb > 18 && !memcmp(cv, "NB10", 4)) pdb = (const char*)cv + 16;
                            if (!pdb || !pdb[0]) continue;
                            const char* base = pdb;
                            for (const char* q = pdb; *q && q < (const char*)cv + cb; ++q)
                                if (*q == '\\' || *q == '/') base = q + 1;
                            MultiByteToWideChar(CP_UTF8, 0, base, -1,
                                                out->pdb, (int)_countof(out->pdb));
                            break;
                        }
                    }

                    /* sections: one compact line, entropy sampled from raw data */
                    if (nSec) {
                        BYTE samp[65536];
                        wchar_t* p = out->sections;
                        size_t left = _countof(out->sections);
                        for (WORD i = 0; i < nSec && i < 10 && left > 2; ++i) {
                            char nm[9];
                            memcpy(nm, sec[i].name, 8); nm[8] = 0;
                            WCHAR a[32], one[72];
                            FormatSizeW(sec[i].vsz ? sec[i].vsz : sec[i].raw, a, 32);
                            WCHAR ent[16] = L"";
                            if (sec[i].raw >= 512 && sec[i].rptr
                                && (ULONGLONG)sec[i].rptr + 512 <= (ULONGLONG)sz.QuadPart) {
                                const DWORD nRead = MinVal<DWORD>(sec[i].raw, (DWORD)sizeof(samp));
                                DWORD hist[256] = {};
                                double e = 0;
                                if (PeReadAt(h, sec[i].rptr, samp, nRead)) {
                                    for (DWORD k = 0; k < nRead; ++k) ++hist[samp[k]];
                                    for (int v = 0; v < 256; ++v) {
                                        if (!hist[v]) continue;
                                        const double pr = (double)hist[v] / (double)nRead;
                                        e -= pr * log2(pr);
                                    }
                                    swprintf_s(ent, L" %.1f", e);
                                }
                            }
                            _snwprintf_s(one, _TRUNCATE, L"%hs %ls %lc%lc%lc%ls", nm, a,
                                         sec[i].ch & 0x40000000u ? L'r' : L'-',
                                         sec[i].ch & 0x80000000u ? L'w' : L'-',
                                         sec[i].ch & 0x20000000u ? L'x' : L'-', ent);
                            const size_t n = wcslen(one);
                            if (left > n + 4) {
                                if (i) { wcscpy_s(p, left, L" \x2022 "); p += 3; left -= 3; }
                                wcscpy_s(p, left, one); p += n; left -= n;
                            }
                        }
                        if (nSections > 10 && left > 2) wcscpy_s(p, left, L" \x2026");
                    }

                    /* overlay: bytes appended after the last section's raw data
                       (64-bit math: a crafted section table must not wrap) */
                    {
                        ULONGLONG endRaw = 0;
                        for (WORD i = 0; i < nSec; ++i)
                            endRaw = MaxVal(endRaw, (ULONGLONG)sec[i].rptr + sec[i].raw);
                        ULONGLONG ov = 0;
                        if (nSec && (ULONGLONG)endRaw < (ULONGLONG)sz.QuadPart)
                            ov = (ULONGLONG)sz.QuadPart - endRaw;
                        /* the certificate also sits at EOF and is not payload */
                        if (ov && rvaN >= 5 && dirSz[4]
                            && (ULONGLONG)dirRva[4] + dirSz[4] == (ULONGLONG)sz.QuadPart
                            && (ULONGLONG)dirRva[4] >= endRaw)
                            ov = (ULONGLONG)dirRva[4] - endRaw;
                        if (ov > 0) {
                            WCHAR a[32];
                            FormatSizeW(ov, a, 32);
                            put(out->overlay, _countof(out->overlay), L"%ls appended", a);
                        }
                    }
                    if (fmt && fmtCch)
                        _snwprintf_s(fmt, fmtCch, _TRUNCATE,
                                     L"PE \x2022 %ls \x2022 %ls \x2022 %u %hs",
                                     mach, sub, (unsigned)nSections,
                                     nSections == 1 ? "section" : "sections");
                    out->valid = TRUE;
                    ok = TRUE;
                }
            }
        }
        if (buf) HeapFree(GetProcessHeap(), 0, buf);
    }
    CloseHandle(h);
    return ok;
}

/* ---------- head sniff + hex dump for unknown binary files ---------- */

/* TRUE when the first 4 KB read like UTF-16 or byte text. Shared by the
   worker's "unknown extension" path and the hex-dump decision. */
BOOL HeadLooksText(const WCHAR* path)
{
    WCHAR lp[LONG_PATH];
    if (!ToLongPath(path, lp, LONG_PATH)) return FALSE;
    HANDLE h = CreateFileW(lp, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    BYTE head[4096];
    DWORD got = 0;
    BOOL text = FALSE;
    if (ReadFile(h, head, sizeof(head), &got, nullptr) && got) {
        text = TRUE;
        const BOOL utf16 = got >= 2 && ((head[0] == 0xFF && head[1] == 0xFE) || (head[0] == 0xFE && head[1] == 0xFF));
        for (DWORD i = 0; !utf16 && i < got; ++i)
            if (head[i] < 32 && head[i] != '\t' && head[i] != '\n' && head[i] != '\r' && head[i] != '\f' && head[i] != 27) {
                text = FALSE;
                break;
            }
    }
    CloseHandle(h);
    return text;
}

/* First 8 KiB as an offset/hex/ASCII table in the (monospace) text view.
   Gives .bin/.dat/.sav/.pak and similar opaque files something useful where
   the fallback card only said "no preview available". */
BOOL LoadHexDump(const WCHAR* path, WCHAR** out, size_t* outN, WCHAR* fmt, size_t fmtCch)
{
    if (!out || !outN || !path || !path[0]) return FALSE;
    *out = nullptr; *outN = 0;
    WCHAR lp[LONG_PATH];
    if (!ToLongPath(path, lp, LONG_PATH)) return FALSE;
    HANDLE h = CreateFileW(lp, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    BOOL ok = FALSE;
    LARGE_INTEGER sz = {};
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0) {
        BYTE data[8192];
        const DWORD n = (DWORD)MinVal<LONGLONG>(sz.QuadPart, sizeof(data));
        DWORD got = 0;
        if (ReadFile(h, data, n, &got, nullptr) && got >= 16) {
            static const WCHAR* hx = L"0123456789ABCDEF";
            std::wstring t;
            WCHAR a[32], b[32];
            FormatSizeW((ULONGLONG)got, a, 32);
            FormatSizeW((ULONGLONG)sz.QuadPart, b, 32);
            t += L"Hex dump \x2014 first ";
            t += a;
            t += L" of ";
            t += b;
            t += L"\n  offsets in hex \x2022 16 bytes per row \x2022 ASCII at the right\n\n";
            t.reserve(t.size() + (size_t)(got / 16 + 1) * 78 + 64);
            for (DWORD row = 0; row < got; row += 16) {
                WCHAR ln[96];
                WCHAR* p = ln;
                for (int k = 7; k >= 0; --k) *p++ = hx[(row >> (k * 4)) & 15];
                *p++ = L' '; *p++ = L' ';
                for (DWORD k = 0; k < 16; ++k) {
                    if (row + k < got) {
                        const BYTE v = data[row + k];
                        *p++ = hx[v >> 4]; *p++ = hx[v & 15];
                    } else { *p++ = L' '; *p++ = L' '; }
                    *p++ = k == 7 ? L'\x2013' : L' ';
                }
                *p++ = L' '; *p++ = L' ';
                for (DWORD k = 0; k < 16 && row + k < got; ++k) {
                    const BYTE v = data[row + k];
                    *p++ = v >= 32 && v < 127 ? (WCHAR)v : L'\x00B7';
                }
                *p = 0;
                t += ln;
                t += L'\n';
            }
            ok = AllocTextCopy(t, out, outN);
            if (ok && fmt && fmtCch)
                _snwprintf_s(fmt, fmtCch, _TRUNCATE, L"Hex dump \x2022 %ls", a);
        }
    }
    CloseHandle(h);
    return ok;
}

void ReadFileVersionInfo(const WCHAR* path, FileVersionInfo* vi)
{
    memset(vi, 0, sizeof(*vi));
    WCHAR lp[LONG_PATH];
    if (!ToLongPath(path, lp, LONG_PATH)) return; /* long paths need the \\?\ spelling */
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

/* Shared thumbnail order used by both the preview window and hover cards.
   1. Explorer cache only (near-zero cost, never runs a provider).
   2. Package-embedded thumbnail (OOXML/ODF docProps or Thumbnails/).
   3. Own image decoders (WIC/GDI+/PSD/ICO) without Shell.
   4. Leave *out as the best so far (may be a small cache hit). Caller may
      then request a full provider thumbnail on a background job.
   Never invokes the slow Office/Adobe thumbnail provider. */
BOOL LoadQuickThumbnail(const WCHAR* path, Gdiplus::Bitmap** out, int maxEdge)
{
    if (!path || !out) return FALSE;
    *out = nullptr;
    const int edge = maxEdge > 0 ? maxEdge : 320;

    /* 0. Our own LRU: no Shell round trip at all. */
    if (Gdiplus::Bitmap* hit = ShellThumbLruGet(path, edge)) {
        *out = hit;
        return TRUE;
    }

    /* 1. Cache-only Shell thumbnail — never starts a provider. */
    if (LoadShellThumbnail(path, out, edge, TRUE, TRUE) && *out) {
        /* Accept if reasonably sharp for the requested edge. */
        if ((int)(*out)->GetWidth() * 5 >= edge * 4 ||
            (int)(*out)->GetHeight() * 5 >= edge * 4)
            return TRUE;
    }

    Gdiplus::Bitmap* own = nullptr;
    const DWORD attr = GetFileAttributesW(path);
    const DWORD cloud = FILE_ATTRIBUTE_OFFLINE | 0x00400000u /* RECALL_ON_DATA_ACCESS */;
    if (attr != INVALID_FILE_ATTRIBUTES && !(attr & (cloud | FILE_ATTRIBUTE_DIRECTORY))) {
        const WCHAR* e = PathFindExtensionW(path);
        /* 2. Embedded package thumbnail (PPTX/DOCX/ODP/…). */
        if (OoxKindForPath(path) != OOX_NONE)
            LoadOoxPackageThumbnail(path, &own, edge);
        /* 3. Own decoders for images / PSD. */
        if (!own && e && (!_wcsicmp(e, L".psd") || IsImageKindPath(path)))
            LoadImageFileNoShell(path, &own, edge);
    }
    if (own) {
        /* hover-sized results: the next visit to this item costs no decode
           (bigger requests must still reach the provider upgrade) */
        if (edge <= 512) ShellThumbLruPut(path, edge, own);
        delete *out;
        *out = own;
        return TRUE;
    }
    return *out != nullptr;
}
