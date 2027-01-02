/*
 * 4PeekPdf.cpp — PDF pages drawn by the renderer built into Windows 10+
 * (Windows.Data.Pdf, the Peekie approach): no prevhost.exe, no Adobe, first
 * page in tens of milliseconds. Continuous scroll; only the pages near the
 * viewport are kept. Uses the plain ABI COM interfaces, without C++/WinRT projections.
 */
#include "4Peek.h"
#include <stdarg.h>
#include <roapi.h>
#include <winstring.h>
#include <combaseapi.h>
#include <shcore.h>
#include <asyncinfo.h>
#include <windows.storage.streams.h>
#include <windows.data.pdf.h>
#include <cmath>
#include <new>

/* The WinRT + shcore entry points are resolved with LoadLibrary +
   GetProcAddress: runtimeobject.lib/shcore.lib would put static imports of
   Windows 8+ DLLs in the table (no start on Vista/7/8.0), and /DELAYLOAD
   cannot be carried by a #pragma (LNK4229), so the project file lists nothing
   to delay for these DLLs either — there are simply no imports to delay. */
#pragma comment(lib, "delayimp.lib")

/* Every WinRT/shcore entry point the viewer needs, resolved once. Windows 7
   ships combase.dll without RoInitialize, so LoadLibrary alone is not enough;
   resolving by name also keeps the static import table free of Windows 8+
   DLLs (no /DELAYLOAD dance, no LNK4199, start on Vista/7/8.0 by
   construction). */
struct WinRtApi {
    HRESULT (WINAPI* RoInitialize)(RO_INIT_TYPE);
    void    (WINAPI* RoUninitialize)();
    HRESULT (WINAPI* RoGetActivationFactory)(HSTRING, REFIID, void**);
    HRESULT (WINAPI* RoActivateInstance)(HSTRING, IInspectable**);
    HRESULT (WINAPI* WindowsCreateStringReference)(PCWSTR, UINT32, HSTRING_HEADER*, HSTRING*);
    HRESULT (WINAPI* CreateRandomAccessStreamOverStream)(IStream*, BSOS_OPTIONS, REFIID, void**);
};
static WinRtApi g_rt = {};
static volatile LONG g_rtState = 0; /* 0 unknown, 1 no, 2 yes */

/* T is deduced from the destination pointer */
template<typename T>
static void Resolve(T& fn, HMODULE m, const char* name)
{
    fn = m ? reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(m, name))) : nullptr;
}

static BOOL WinRtAvailable()
{
    const LONG s = InterlockedCompareExchange(&g_rtState, 0, 0);
    if (s) return s == 2;
    BOOL ok = FALSE;
    HMODULE cb = LoadLibraryW(L"combase.dll");
    HMODULE sc = LoadLibraryW(L"shcore.dll");
    if (cb) {
        Resolve(g_rt.RoInitialize, cb, "RoInitialize");
        Resolve(g_rt.RoUninitialize, cb, "RoUninitialize");
        Resolve(g_rt.RoGetActivationFactory, cb, "RoGetActivationFactory");
        Resolve(g_rt.RoActivateInstance, cb, "RoActivateInstance");
        Resolve(g_rt.WindowsCreateStringReference, cb, "WindowsCreateStringReference");
    }
    if (sc)
        Resolve(g_rt.CreateRandomAccessStreamOverStream, sc, "CreateRandomAccessStreamOverStream");
    ok = g_rt.RoInitialize && g_rt.RoUninitialize && g_rt.RoGetActivationFactory
        && g_rt.RoActivateInstance && g_rt.WindowsCreateStringReference
        && g_rt.CreateRandomAccessStreamOverStream;
    if (!ok) g_rt = {};
    InterlockedExchange(&g_rtState, ok ? 2 : 1);
    return ok;
}

namespace Pdf = ABI::Windows::Data::Pdf;
namespace Wf  = ABI::Windows::Foundation;
using ABI::Windows::Storage::Streams::IRandomAccessStream;

#define PDF_SLOTS PEEK_PDF_SLOTS
#define PDF_CACHE_MAX PEEK_PDF_CACHE_MAX
#define PDF_GAP   12
#define PDF_RATIO_BLOCK 64

/* A rendered page: the renderer's BMP kept as an aligned DIB, so painting is a
   plain GDI copy (no codec, no GDI+ surface, no resampling at 1:1). Pages
   rendered to a BMP keep the render HGLOBAL itself (own != nullptr): the
   pixels are used in place instead of copying up to 32 MiB out of it. */
struct PageImg {
    int w, h;
    size_t bytes;                /* pixel bytes, for the cache budget */
    BYTE* bits;                  /* HeapAlloc tail (own == nullptr) or inside the render HGLOBAL */
    union { BITMAPINFO info; BYTE raw[sizeof(BITMAPV5HEADER) + 3 * sizeof(DWORD)]; } hdr;
    HGLOBAL own = nullptr;       /* render HGLOBAL, kept locked for the page lifetime */
};

static void FreePage(PageImg* p)
{
    if (!p) return;
    if (p->own) { GlobalUnlock(p->own); GlobalFree(p->own); }
    HeapFree(GetProcessHeap(), 0, p);
}

struct PdfDoc {
    volatile LONG ref, busy, dead;
    Pdf::IPdfDocument* doc;
    IStream* file;               /* must outlive doc */
    UINT   pages;
    UINT   startPage;            /* first page with rendered content (white covers) */
    float* ratio;                /* height / width per page */
    long long* heightFenwick;    /* block heights + gaps; O(log blocks) page updates */
    UINT ratioBlocks;
    int cachedWidth;             /* width represented by the Fenwick height index */
    long long cachedTotalHeight;
    SRWLOCK lock;                /* guards slots, byte count, ratios and Fenwick index */
    volatile LONG busyPre;       /* read-ahead lane; `busy` is the visible lane */
    volatile LONG flight[2];     /* page + 1 being rendered per lane, 0 = idle */
    size_t cachedBytes;
    struct { int page, width; PageImg* img; } slot[PDF_SLOTS];
    double zoom;                 /* UI thread only */
    volatile LONG lastMs;        /* cost of the last full-width render */
};

/* Completion handler that just signals an event. Polling with Sleep(1) costs a
   whole timer tick (up to 15.6 ms) per async step; this wakes immediately.
   The object owns the event, so a late callback after a timeout is harmless. */
template<class Handler, class Op>
struct DoneEvent final : Handler, IAgileObject {
    volatile LONG ref = 1;
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override
    {
        if (!out) return E_POINTER;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(Handler))
            *out = static_cast<Handler*>(this);
        else if (iid == __uuidof(IAgileObject))
            *out = static_cast<IAgileObject*>(this);
        else { *out = nullptr; return E_NOINTERFACE; }
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const LONG n = InterlockedDecrement(&ref);
        if (!n) {
            if (ev) CloseHandle(ev);
            this->~DoneEvent();
            HeapFree(GetProcessHeap(), 0, this);
        }
        return (ULONG)n;
    }
    HRESULT STDMETHODCALLTYPE Invoke(Op*, AsyncStatus) override
    {
        SetEvent(ev);
        return S_OK;
    }
};

/* WinRT async -> blocking; only ever called on pool workers */
template<class Handler, class Op>
static BOOL Await(Op* op, DWORD timeoutMs = 120000)
{
    if (!op) return FALSE;
    IAsyncInfo* ai = nullptr;
    if (FAILED(op->QueryInterface(__uuidof(IAsyncInfo), (void**)&ai))) return FALSE;

    using Done = DoneEvent<Handler, Op>;
    void* mem = HeapAlloc(GetProcessHeap(), 0, sizeof(Done));
    Done* done = mem ? new (mem) Done() : nullptr;
    const BOOL armed = done && done->ev && SUCCEEDED(op->put_Completed(done));

    const ULONGLONG start = GetTickCount64();
    AsyncStatus st = AsyncStatus::Started;
    if (armed) WaitForSingleObject(done->ev, timeoutMs);
    HRESULT hr = S_OK;
    while (SUCCEEDED(hr = ai->get_Status(&st)) && st == AsyncStatus::Started &&
           GetTickCount64() - start < timeoutMs) {
        Sleep(1); /* only if the handler could not be attached */
    }
    const BOOL completed = SUCCEEDED(hr) && st == AsyncStatus::Completed;
    if (!completed && st == AsyncStatus::Started) ai->Cancel();
    /* No Close() here: after it GetResults() is an illegal call, so the document
       never loaded and every PDF fell back to the preview handler. Release
       frees the operation. */
    ai->Release();
    if (done) done->Release();
    return completed;
}

static HRESULT Activate(const WCHAR* cls, REFIID iid, void** out, BOOL factory)
{
    if (!g_rt.RoGetActivationFactory) return E_FAIL; /* Vista/7/8.0 */
    HSTRING_HEADER hh; HSTRING h;
    HRESULT hr = g_rt.WindowsCreateStringReference(cls, (UINT32)wcslen(cls), &hh, &h);
    if (FAILED(hr)) return hr;
    if (factory) return g_rt.RoGetActivationFactory(h, iid, out);
    IInspectable* insp = nullptr;
    hr = g_rt.RoActivateInstance(h, &insp);
    if (FAILED(hr)) return hr;
    hr = insp->QueryInterface(iid, out);
    insp->Release();
    return hr;
}

/* keeps the MTA (and the agile WinRT objects) alive between pool jobs.
   CoIncrementMTAUsage is Windows 8+: resolve it dynamically, Windows 7 and
   Vista simply keep per-thread MTA initialization. */
static void PinMta()
{
    static volatile LONG state = 0;
    static CO_MTA_USAGE_COOKIE cookie = 0;
    if (InterlockedCompareExchange(&state, 1, 0) != 0) return;
    typedef HRESULT (WINAPI *PFN_CoIncrementMTAUsage)(CO_MTA_USAGE_COOKIE*);
    HMODULE cb = LoadLibraryW(L"combase.dll");
    const PFN_CoIncrementMTAUsage p = cb
        ? (PFN_CoIncrementMTAUsage)(void*)GetProcAddress(cb, "CoIncrementMTAUsage")
        : nullptr;
    if (p && SUCCEEDED(p(&cookie))) InterlockedExchange(&state, 2);
    else InterlockedExchange(&state, 0);
}

/* BMP stream -> PageImg. Every length is checked against the stream size. */
static PageImg* PageFromBmp(IStream* mem)
{
    STATSTG stat = {};
    HGLOBAL g = nullptr;
    if (!mem || FAILED(mem->Stat(&stat, STATFLAG_NONAME)) || FAILED(GetHGlobalFromStream(mem, &g)))
        return nullptr;
    const ULONGLONG size = stat.cbSize.QuadPart;
    /* g is never freed here: PageFromGdiplus reads the same HGLOBAL when this
       fast reader fails. On total failure RenderPage frees it; on success the
       PageImg owns it and FreePage unlocks + frees. */
    if (size < sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER)) return nullptr;
    const BYTE* p = (const BYTE*)GlobalLock(g);
    if (!p) return nullptr;

    PageImg* out = nullptr;
    BITMAPFILEHEADER fh; BITMAPINFOHEADER ih;
    memcpy(&fh, p, sizeof(fh));
    memcpy(&ih, p + sizeof(fh), sizeof(ih));
    const LONG h = ih.biHeight < 0 ? -(ih.biHeight + 1) + 1 : ih.biHeight;
    if (fh.bfType == 0x4D42 && ih.biSize >= sizeof(ih) && ih.biSize <= sizeof(BITMAPV5HEADER) &&
        ih.biWidth > 0 && ih.biWidth <= 8192 && h > 0 && h <= 8192 &&
        (ih.biBitCount == 32 || ih.biBitCount == 24) &&
        (ih.biCompression == BI_RGB || ih.biCompression == BI_BITFIELDS)) {
        const size_t stride = (((size_t)ih.biWidth * ih.biBitCount + 31) / 32) * 4;
        const size_t bytes = stride * (size_t)h;
        const size_t head = ih.biSize +
            (ih.biCompression == BI_BITFIELDS && ih.biSize == sizeof(ih) ? 3 * sizeof(DWORD) : 0);
        const size_t headAt = sizeof(fh);
        if (headAt + head <= size && fh.bfOffBits >= headAt + head &&
            fh.bfOffBits <= size && bytes <= size - fh.bfOffBits) {
            /* use the pixels in place: one alloc + one 32 MiB memcpy less per
               page decode, on both lanes. The HGLOBAL stays locked and owned
               by the PageImg until FreePage (the stream itself was created
               with fDeleteOnRelease = FALSE). */
            const size_t base = (sizeof(PageImg) + 15) & ~(size_t)15;
            out = (PageImg*)HeapAlloc(GetProcessHeap(), 0, base);
            if (out) {
                out->w = ih.biWidth;
                out->h = h;
                out->bytes = bytes;
                out->bits = (BYTE*)p + fh.bfOffBits;
                out->own = g;
                memcpy(out->hdr.raw, p + headAt, head);
            }
        }
    }
    if (!out) GlobalUnlock(g);
    return out;
}

/* any BMP layout the fast reader does not take: let GDI+ decode it */
static PageImg* PageFromGdiplus(IStream* mem)
{
    LARGE_INTEGER zero = {};
    if (!mem || FAILED(mem->Seek(zero, STREAM_SEEK_SET, nullptr))) return nullptr;
    GdiplusEnsure();
    Gdiplus::Bitmap src(mem);
    if (src.GetLastStatus() != Gdiplus::Ok) return nullptr;
    const UINT w = src.GetWidth(), h = src.GetHeight();
    if (!w || !h || w > 8192 || h > 8192) return nullptr;
    const size_t base = (sizeof(PageImg) + 15) & ~(size_t)15;
    const size_t bytes = (size_t)w * h * 4;
    PageImg* p = (PageImg*)HeapAlloc(GetProcessHeap(), 0, base + bytes);
    if (!p) return nullptr;
    p->w = (int)w; p->h = (int)h; p->bytes = bytes; p->bits = (BYTE*)p + base; p->own = nullptr;
    ZeroMemory(&p->hdr, sizeof(p->hdr));
    BITMAPINFOHEADER& ih = p->hdr.info.bmiHeader;
    ih.biSize = sizeof(ih); ih.biWidth = (LONG)w; ih.biHeight = -(LONG)h;
    ih.biPlanes = 1; ih.biBitCount = 32; ih.biCompression = BI_RGB;
    Gdiplus::BitmapData bd = {};
    bd.Width = w; bd.Height = h; bd.Stride = (INT)(w * 4);
    bd.PixelFormat = PixelFormat32bppRGB; bd.Scan0 = p->bits;
    Gdiplus::Rect r(0, 0, (INT)w, (INT)h);
    if (src.LockBits(&r, Gdiplus::ImageLockModeRead | Gdiplus::ImageLockModeUserInputBuf,
                     PixelFormat32bppRGB, &bd) != Gdiplus::Ok) { FreePage(p); return nullptr; }
    src.UnlockBits(&bd);
    return p;
}

/* stand-in for a damaged page */
static PageImg* BlankPage()
{
    const size_t base = (sizeof(PageImg) + 15) & ~(size_t)15;
    PageImg* p = (PageImg*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, base + 4);
    if (!p) return nullptr;
    p->w = p->h = 1;
    p->bytes = 4;
    p->bits = (BYTE*)p + base;
    p->own = nullptr; /* HEAP_ZERO_MEMORY covers it; kept explicit */
    memset(p->bits, 0xFF, 4);
    BITMAPINFOHEADER& ih = p->hdr.info.bmiHeader;
    ih.biSize = sizeof(ih); ih.biWidth = 1; ih.biHeight = 1;
    ih.biPlanes = 1; ih.biBitCount = 32; ih.biCompression = BI_RGB;
    return p;
}

/* Sample a dense grid of pixels and look for a flat surface. Windows.Data.Pdf
   "succeeds" on encrypted/unusual files with a surface where every sampled
   pixel is the same value; a real page always moves the sampled luminance
   range — even a lone page number does. No ink-percentage rule: sparse pages
   are real content and must open in our viewer, not in the slow handler. */
static BOOL PageIsMostlyBlank(const PageImg* p)
{
    if (!p || !p->bits || p->w < 1 || p->h < 1) return TRUE;
    const int bpp = p->hdr.info.bmiHeader.biBitCount;
    if (bpp != 24 && bpp != 32) return FALSE;
    const size_t stride = (((size_t)p->w * bpp + 31) / 32) * 4;
    /* Coarser grid (32) is enough to detect uniform covers; fewer samples
       on the first-page probe that runs before the viewer paints. */
    const int stepX = MaxVal(1, p->w / 32);
    const int stepY = MaxVal(1, p->h / 32);
    int total = 0, lo = 255, hi = 0;
    for (int y = 0; y < p->h; y += stepY) {
        const BYTE* row = p->bits + (size_t)y * stride;
        /* bottom-up DIBs: still fine for sampling uniformity */
        for (int x = 0; x < p->w; x += stepX) {
            const BYTE* px = row + (size_t)x * (bpp / 8);
            const int lum = (px[2] * 77 + px[1] * 151 + px[0] * 28) >> 8;
            if (lum < lo) lo = lum;
            if (lum > hi) hi = lum;
            ++total;
        }
    }
    return !total || hi - lo <= 8;
}

static PageImg* RenderPage(PdfDoc* d, UINT index, int width, float* ratio)
{
    if (!d || !d->doc || !ratio || width < 1) return nullptr;
    PageImg* out = nullptr;
    Pdf::IPdfPage* page = nullptr;
    Pdf::IPdfPageRenderOptions* opt = nullptr;
    IStream* mem = nullptr;
    IRandomAccessStream* ras = nullptr;
    Wf::IAsyncAction* act = nullptr;
    Wf::Size sz = {};
    if (SUCCEEDED(d->doc->GetPage(index, &page)) && page &&
        SUCCEEDED(page->get_Size(&sz)) && std::isfinite(sz.Width) && std::isfinite(sz.Height) &&
        sz.Width > 0 && sz.Height > 0) {
        double aspect = (double)sz.Height / (double)sz.Width;
        if (!std::isfinite(aspect) || aspect <= 0.0) aspect = 1.414;
        aspect = MaxVal(0.1, MinVal(8.0, aspect));
        *ratio = (float)aspect;

        int targetW = MinVal(width, 8192);
        int targetH = MaxVal(1, MinVal(6000, (int)(targetW * aspect)));
        /* Bound decoded page surfaces to 8 MP (~32 MiB), even for unusually
           large paper sizes or a high zoom setting. Drawing scales the bitmap. */
        const double pixels = (double)targetW * targetH;
        if (pixels > 8000000.0) {
            const double scale = std::sqrt(8000000.0 / pixels);
            targetW = MaxVal(1, (int)(targetW * scale));
            targetH = MaxVal(1, (int)(targetH * scale));
        }
        static const GUID bmpEncoder =
            { 0x69be8bb4, 0xd66d, 0x47c8, { 0x86, 0x5a, 0xed, 0x15, 0x89, 0x43, 0x37, 0x82 } };
        if (SUCCEEDED(Activate(RuntimeClass_Windows_Data_Pdf_PdfPageRenderOptions,
                               __uuidof(Pdf::IPdfPageRenderOptions), (void**)&opt, FALSE)) && opt &&
            SUCCEEDED(CreateStreamOnHGlobal(nullptr, FALSE, &mem)) && mem &&
            g_rt.CreateRandomAccessStreamOverStream &&
            SUCCEEDED(g_rt.CreateRandomAccessStreamOverStream(mem, BSOS_DEFAULT,
                               __uuidof(IRandomAccessStream), (void**)&ras)) && ras &&
            SUCCEEDED(opt->put_DestinationWidth((UINT32)targetW)) &&
            SUCCEEDED(opt->put_DestinationHeight((UINT32)targetH)) &&
            SUCCEEDED(opt->put_BitmapEncoderId(bmpEncoder)) &&
            SUCCEEDED(page->RenderWithOptionsToStreamAsync(ras, opt, &act)) &&
            Await<Wf::IAsyncActionCompletedHandler>(act, 30000))
        {
            out = PageFromBmp(mem);
            if (!out) out = PageFromGdiplus(mem);
        }
    }
    if (act) act->Release();
    if (ras) ras->Release();
    if (mem) {
        HGLOBAL g = nullptr;
        if (SUCCEEDED(GetHGlobalFromStream(mem, &g)) && g && (!out || !out->own))
            GlobalFree(g); /* no PageImg adopted it (fast reader failed, GDI+
                              fallback copied the pixels out, or both failed) */
        mem->Release();
    }
    if (opt) opt->Release();
    if (page) page->Release();
    return out;
}

static void PdfRelease(PdfDoc* d)
{
    if (!d || InterlockedDecrement(&d->ref)) return;
    for (auto& s : d->slot) { FreePage(s.img); s.img = nullptr; }
    if (d->doc) d->doc->Release();
    if (d->file) d->file->Release();
    HeapFree(GetProcessHeap(), 0, d->ratio);
    HeapFree(GetProcessHeap(), 0, d->heightFenwick);
    HeapFree(GetProcessHeap(), 0, d);
}

UINT PdfPageCount(PdfDoc* d)
{
    return d ? d->pages : 0;
}

/* first page with rendered content (tooltip: "content from page N") */
UINT PdfStartPage(PdfDoc* d)
{
    return d ? d->startPage : 0;
}

/* Scroll offset (zoom 1, before the first paint) that shows the first content
   page. Uses the probe ratios; PdfPaint rebuilds the same layout from them. */
int PdfStartScrollY(PdfDoc* d, int w)
{
    if (!d || !d->ratio || d->startPage <= 0) return 0;
    AcquireSRWLockShared(&d->lock);
    long long y = PDF_GAP;
    const UINT n = MinVal(d->startPage, d->pages);
    for (UINT i = 0; i < n; ++i)
        y += (long long)MaxVal(1, (int)((double)MaxVal(50, w) * (double)d->ratio[i])) + PDF_GAP;
    ReleaseSRWLockShared(&d->lock);
    return (int)MinVal((long long)INT_MAX, y);
}

/* UI thread, on unload: in-flight renders stop notifying */
void PdfClose(PdfDoc* d)
{
    if (!d) return;
    InterlockedExchange(&d->dead, 1);
    PdfRelease(d);
}

PdfDoc* PdfOpen(const WCHAR* path, int width)
{
    if (!WinRtAvailable()) return nullptr; /* Vista/7/8.0: preview handler */
    PinMta();
    PdfDoc* d = (PdfDoc*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(PdfDoc));
    if (!d) return nullptr;
    d->ref = 1; d->zoom = 1.0;
    for (auto& slot : d->slot) slot.page = -1;
    InitializeSRWLock(&d->lock);

    /* Keep modest PDFs in memory so their random-access stream has no disk
       latency and the source can be renamed. Larger PDFs stream from disk to
       avoid duplicating tens of megabytes in the process heap. */
    WCHAR lp[LONG_PATH];
    if (!ToLongPath(path, lp, LONG_PATH)) { PdfRelease(d); return nullptr; }
    HANDLE h = CreateFileW(lp, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    LARGE_INTEGER sz = {};
    if (h != INVALID_HANDLE_VALUE && GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart <= (8 << 20) &&
        SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &d->file))) {
        ULARGE_INTEGER n; n.QuadPart = sz.QuadPart;
        HGLOBAL g = nullptr;
        DWORD got = 0, total = 0;
        if (SUCCEEDED(d->file->SetSize(n)) && SUCCEEDED(GetHGlobalFromStream(d->file, &g))) {
            if (BYTE* p = (BYTE*)GlobalLock(g)) {
                while (total < n.LowPart && ReadFile(h, p + total, n.LowPart - total, &got, nullptr) && got)
                    total += got;
                GlobalUnlock(g);
            }
        }
        if (total != n.LowPart) { d->file->Release(); d->file = nullptr; }
    }
    /* If the in-memory stream could not be allocated or filled, fall back to
       a file-backed stream even for a small PDF rather than failing preview. */
    if (!d->file && h != INVALID_HANDLE_VALUE && sz.QuadPart > 0)
        SHCreateStreamOnFileEx(lp, STGM_READ | STGM_SHARE_DENY_NONE, 0, FALSE, nullptr, &d->file);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);

    Pdf::IPdfDocumentStatics* st = nullptr;
    IRandomAccessStream* ras = nullptr;
    Wf::IAsyncOperation<Pdf::PdfDocument*>* op = nullptr;
    if (d->file &&
        g_rt.CreateRandomAccessStreamOverStream &&
        SUCCEEDED(g_rt.CreateRandomAccessStreamOverStream(d->file, BSOS_DEFAULT, __uuidof(IRandomAccessStream), (void**)&ras)) &&
        SUCCEEDED(Activate(RuntimeClass_Windows_Data_Pdf_PdfDocument,
                           __uuidof(Pdf::IPdfDocumentStatics), (void**)&st, TRUE)) &&
        SUCCEEDED(st->LoadFromStreamAsync(ras, &op)) &&
        Await<Wf::IAsyncOperationCompletedHandler<Pdf::PdfDocument*>>(op))  /* fails on password */
        op->GetResults(&d->doc);
    if (op) op->Release();
    if (st) st->Release();
    if (ras) ras->Release();

    if (!(d->doc && SUCCEEDED(d->doc->get_PageCount(&d->pages)) &&
          d->pages > 0 && d->pages <= 100000)) {
        PdfRelease(d);
        return nullptr;
    }
    d->ratioBlocks = (d->pages + PDF_RATIO_BLOCK - 1) / PDF_RATIO_BLOCK;
    d->ratio = (float*)HeapAlloc(GetProcessHeap(), 0, (size_t)d->pages * sizeof(float));
    d->heightFenwick = (long long*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
        ((size_t)d->ratioBlocks + 1) * sizeof(long long));
    if (!d->ratio || !d->heightFenwick) {
        PdfRelease(d);
        return nullptr;
    }
    for (UINT i = 0; i < d->pages; ++i) d->ratio[i] = 1.414f;
    /* Match PdfPaint's render-width cap so the first page is reusable
       immediately instead of being decoded again after the first paint. */
    const int firstWidth = MinVal(MaxVal(100, width), 2200);

    /* Common case first: page 0 at display width — exactly the render the
       first paint needs, so a normal document costs one render, like before
       the probing existed. Covers and scanned prefaces legitimately open with
       a run of blank pages, while Windows.Data.Pdf answers an encrypted or
       unusual file with a flat surface for EVERY page; the flat probe catches
       that. Blank/flat pages continue with cheap low-resolution probes, in
       order first, then positions sampled across the whole document, and only
       then does the preview fall back to the system handler. */
    int failures = 0;
    BOOL content = FALSE;
    float r = 0;
    PageImg* pg = RenderPage(d, 0, firstWidth, &r);
    if (pg) {
        d->ratio[0] = r;
        if (!PageIsMostlyBlank(pg)) {
            d->startPage = 0;
            content = TRUE;
            if (d->cachedBytes + pg->bytes <= PDF_CACHE_MAX) {
                d->slot[0] = { 0, firstWidth, pg };
                d->cachedBytes += pg->bytes;
                pg = nullptr;
            }
        }
        FreePage(pg); /* blank covers are not worth cache space */
    } else
        ++failures;

    if (!content) {
        UINT pos[15];
        UINT nPos = 0;
        for (UINT i = 1; i < MinVal(d->pages, 8u) && nPos < _countof(pos); ++i)
            pos[nPos++] = i;
        if (d->pages > 8) {
            const UINT cand[] = {
                d->pages / 4, d->pages / 2, d->pages * 3 / 4, d->pages - 1,
                d->pages / 8, d->pages * 3 / 8, d->pages * 5 / 8, d->pages * 7 / 8 };
            for (const UINT c : cand) {
                if (c < 8 || c >= d->pages || nPos >= _countof(pos)) continue;
                BOOL dup = FALSE;
                for (UINT k = 0; k < nPos && !dup; ++k) dup = pos[k] == c;
                if (!dup) pos[nPos++] = c;
            }
        }
        const int probeW = MinVal(firstWidth, 320); /* blankness needs no detail */
        for (UINT k = 0; k < nPos && !content; ++k) {
            const UINT i = pos[k];
            float r2 = 0;
            PageImg* p2 = RenderPage(d, i, probeW, &r2);
            if (!p2) {
                if (++failures >= 6) break; /* GetPage keeps failing: broken */
                continue;
            }
            d->ratio[i] = r2;
            if (!PageIsMostlyBlank(p2)) {
                d->startPage = i;
                content = TRUE;
            }
            FreePage(p2); /* tiny probes are not worth cache space */
        }
        if (content && d->startPage > 0) {
            /* the first content page at display width for the first paint */
            float r3 = 0;
            PageImg* p3 = RenderPage(d, d->startPage, firstWidth, &r3);
            if (p3) {
                d->ratio[d->startPage] = r3;
                if (d->cachedBytes + p3->bytes <= PDF_CACHE_MAX) {
                    for (auto& slot : d->slot) {
                        if (slot.img) continue;
                        slot = { (int)d->startPage, firstWidth, p3 };
                        d->cachedBytes += p3->bytes;
                        p3 = nullptr;
                        break;
                    }
                }
                FreePage(p3); /* kept nullptr when stored above */
            }
        }
    }
    if (content) return d;
    PdfRelease(d);
    return nullptr;
}

struct PageJob { PdfDoc* d; int page, width; HWND notify; BOOL pre; };

static void PdfDropSlot(PdfDoc* d, int index)
{
    auto& slot = d->slot[index];
    if (slot.img) {
        d->cachedBytes -= slot.img->bytes;
        FreePage(slot.img);
    }
    slot = { -1, 0, nullptr };
}

/* Fenwick prefix of page heights plus inter-page gaps. One page-ratio update
   touches O(log blocks) nodes instead of rewriting every later prefix block. */
static long long PdfBlockPrefix(const PdfDoc* d, UINT count)
{
    long long sum = 0;
    for (UINT i = count; i; i &= i - 1) sum += d->heightFenwick[i];
    return sum;
}

static DWORD WINAPI PageWorker(LPVOID param)
{
    PageJob j = *(PageJob*)param;
    HeapFree(GetProcessHeap(), 0, param);
    const HRESULT ro = g_rt.RoInitialize ? g_rt.RoInitialize(RO_INIT_MULTITHREADED) : E_FAIL;
    float r = 0;
    BOOL stored = FALSE;
    PageImg* bmp = nullptr;
    if (SUCCEEDED(ro)) {
        try {
            if (InterlockedCompareExchange(&j.d->dead, 0, 0) == 0) {
                const DWORD t0 = GetTickCount();
                bmp = RenderPage(j.d, (UINT)j.page, j.width, &r);
                if (bmp && j.width > 500) InterlockedExchange(&j.d->lastMs, (LONG)(GetTickCount() - t0));
            }
            if (!bmp && InterlockedCompareExchange(&j.d->dead, 0, 0) == 0) {
                /* A damaged page gets one cached blank tile; a COM-init or
                   activation failure must not masquerade as a valid page. */
                bmp = BlankPage();
                AcquireSRWLockShared(&j.d->lock);
                r = j.d->ratio[j.page];
                ReleaseSRWLockShared(&j.d->lock);
            }
        } catch (...) { FreePage(bmp); bmp = nullptr; }
    }
    if (bmp) {
        AcquireSRWLockExclusive(&j.d->lock);
        if (InterlockedCompareExchange(&j.d->dead, 0, 0) == 0) {
            const size_t bytes = bmp->bytes;
            /* Replace a prior width of this page before looking for a victim. */
            int victim = -1;
            for (int i = 0; i < PDF_SLOTS; ++i) {
                if (j.d->slot[i].img && j.d->slot[i].page == j.page) {
                    victim = i;
                    PdfDropSlot(j.d, i);
                    break;
                }
            }
            while (bytes <= PDF_CACHE_MAX && j.d->cachedBytes + bytes > PDF_CACHE_MAX) {
                int farthest = -1, distance = -1;
                for (int i = 0; i < PDF_SLOTS; ++i) {
                    const auto& slot = j.d->slot[i];
                    if (!slot.img || slot.page == j.page) continue;
                    const int d = abs(slot.page - j.page);
                    if (d > distance) { distance = d; farthest = i; }
                }
                if (farthest < 0) break;
                PdfDropSlot(j.d, farthest);
                if (victim < 0) victim = farthest;
            }
            if (bytes <= PDF_CACHE_MAX && j.d->cachedBytes + bytes <= PDF_CACHE_MAX) {
                if (victim < 0) {
                    for (int i = 0; i < PDF_SLOTS; ++i)
                        if (!j.d->slot[i].img) { victim = i; break; }
                }
                if (victim < 0) {
                    int farthest = 0, distance = -1;
                    for (int i = 0; i < PDF_SLOTS; ++i) {
                        const int d = abs(j.d->slot[i].page - j.page);
                        if (d > distance) { distance = d; farthest = i; }
                    }
                    victim = farthest;
                    PdfDropSlot(j.d, victim);
                }
                j.d->slot[victim] = { j.page, j.width, bmp };
                j.d->cachedBytes += bytes;
                bmp = nullptr; /* ownership transferred to the page cache */
                stored = TRUE;
            }
            const float oldRatio = j.d->ratio[j.page];
            j.d->ratio[j.page] = r;
            if (j.d->cachedWidth > 0) {
                const int oldHeight = MaxVal(1, (int)((double)j.d->cachedWidth * (double)oldRatio));
                const int newHeight = MaxVal(1, (int)((double)j.d->cachedWidth * (double)r));
                const long long delta = (long long)newHeight - oldHeight;
                if (delta) {
                    j.d->cachedTotalHeight += delta;
                    const UINT block = (UINT)j.page / PDF_RATIO_BLOCK + 1;
                    for (UINT b = block; b <= j.d->ratioBlocks; b += b & (0u - b))
                        j.d->heightFenwick[b] += delta;
                }
            }
        }
        ReleaseSRWLockExclusive(&j.d->lock);
    }
    FreePage(bmp); /* remains owned here when the document was closed or cache is full */
    InterlockedExchange(&j.d->flight[j.pre ? 1 : 0], 0);
    InterlockedExchange(j.pre ? &j.d->busyPre : &j.d->busy, 0);
    if (stored && InterlockedCompareExchange(&j.d->dead, 0, 0) == 0)
        PostMessageW(j.notify, WM_PDF_PAGE, 0, 0);
    PdfRelease(j.d);
    if (SUCCEEDED(ro) && g_rt.RoUninitialize) g_rt.RoUninitialize();
    return 0;
}

/* Two lanes, one render each: a visible page never queues behind the
   read-ahead (and vice versa), so PgDn answers with the next page already
   warming while the current one renders. */
static void QueuePage(PdfDoc* d, int page, int width, HWND notify, BOOL pre)
{
    if (!d || InterlockedCompareExchange(&d->dead, 0, 0) != 0) return;
    volatile LONG* lane = pre ? &d->busyPre : &d->busy;
    /* never render one page twice: the other lane may already be on it */
    if (InterlockedCompareExchange(&d->flight[pre ? 0 : 1], 0, 0) == page + 1) return;
    if (InterlockedCompareExchange(lane, 1, 0)) return;
    InterlockedExchange(&d->flight[pre ? 1 : 0], page + 1);
    PageJob* j = (PageJob*)HeapAlloc(GetProcessHeap(), 0, sizeof(PageJob));
    if (j) {
        *j = { d, page, width, notify, pre };
        InterlockedIncrement(&d->ref);
        if (QueueUserWorkItem(PageWorker, j, WT_EXECUTELONGFUNCTION)) return;
        HeapFree(GetProcessHeap(), 0, j);
        InterlockedExchange(&d->flight[pre ? 1 : 0], 0);
        /* Drop the worker reference only after resetting the lane. PdfClose
           may have released the owner's reference while this job was pending. */
        InterlockedExchange(lane, 0);
        PdfRelease(d);
        return;
    }
    InterlockedExchange(&d->flight[pre ? 1 : 0], 0);
    InterlockedExchange(lane, 0);
}

int PdfPageWidth(const RECT& cr, int dpi)
{
    return MaxVal(100, MinVal(cr.right - cr.left - 32, MulDiv(960, dpi, 96)));
}

void PdfZoom(PdfDoc* d, double f, int* scrollY)
{
    if (!d || !scrollY || !std::isfinite(f) || f <= 0.0) return;
    const double z = MaxVal(0.4, MinVal(4.0, d->zoom * f));
    const double scaled = (double)*scrollY * (z / d->zoom);
    *scrollY = (int)MaxVal(0.0, MinVal((double)INT_MAX, scaled));
    d->zoom = z;
}

/* Same clamp PdfPaint applies, for keyboard HOME/END without waiting for paint. */
void PdfClampScroll(PdfDoc* d, const RECT& cr, int dpi, int* scrollX, int* scrollY)
{
    if (!d || !scrollX || !scrollY || !d->ratio || !d->heightFenwick || !d->pages) return;
    const int cw = cr.right - cr.left, ch = cr.bottom - cr.top;
    const int w = MaxVal(50, (int)(PdfPageWidth(cr, dpi) * d->zoom));
    AcquireSRWLockShared(&d->lock);
    const long long total = d->cachedWidth == w ? d->cachedTotalHeight
        : (long long)PDF_GAP + (long long)d->pages * (PDF_GAP + MaxVal(1, (int)((double)w * 1.414)));
    ReleaseSRWLockShared(&d->lock);
    const long long scrollMax = MaxVal(0LL, total - ch);
    const int maxY = (int)MinVal((long long)INT_MAX, scrollMax);
    const int maxX = MaxVal(0, (w - cw) / 2 + PDF_GAP);
    *scrollY = MaxVal(0, MinVal(*scrollY, maxY));
    *scrollX = MaxVal(-maxX, MinVal(*scrollX, maxX));
}

/* clamps *scrollX / *scrollY, draws the visible pages, asks for missing ones */
void PdfPaint(PdfDoc* d, HDC dc, const RECT& cr, int dpi, int* scrollX, int* scrollY, HWND notify)
{
    if (!d || !dc || !scrollX || !scrollY || !notify || !d->ratio ||
        !d->heightFenwick || !d->pages || !d->ratioBlocks) return;
    const int cw = cr.right - cr.left, ch = cr.bottom - cr.top;
    const int w = MaxVal(50, (int)(PdfPageWidth(cr, dpi) * d->zoom));
    const int renderW = MinVal(w, 2200); /* RenderPage additionally caps at 8 MP */

    /* The height table is rebuilt only when the viewport/zoom width changes.
       Page workers update it incrementally as real page ratios arrive, so
       normal scrolling never scans the full document. */
    AcquireSRWLockExclusive(&d->lock);
    if (d->cachedWidth != w) {
        ZeroMemory(d->heightFenwick, ((size_t)d->ratioBlocks + 1) * sizeof(long long));
        for (UINT block = 0; block < d->ratioBlocks; ++block) {
            const UINT begin = block * PDF_RATIO_BLOCK;
            const UINT end = MinVal(d->pages, begin + PDF_RATIO_BLOCK);
            long long weight = (long long)(end - begin) * PDF_GAP;
            for (UINT i = begin; i < end; ++i)
                weight += MaxVal(1, (int)((double)w * (double)d->ratio[i]));
            for (UINT node = block + 1; node <= d->ratioBlocks; node += node & (0u - node))
                d->heightFenwick[node] += weight;
        }
        d->cachedWidth = w;
        d->cachedTotalHeight = (long long)PDF_GAP + PdfBlockPrefix(d, d->ratioBlocks);
    }
    ReleaseSRWLockExclusive(&d->lock);

    /* Painting only reads page ratios, prefix sums and bitmap slots. Keep a
       shared lock while using those pointers so a worker can render the next
       page concurrently with GDI+ drawing. */
    AcquireSRWLockShared(&d->lock);
    const long long total = d->cachedTotalHeight;
    const long long scrollMax = MaxVal(0LL, total - ch);
    const int maxY = (int)MinVal((long long)INT_MAX, scrollMax);
    const int maxX = MaxVal(0, (w - cw) / 2 + PDF_GAP);
    *scrollY = MaxVal(0, MinVal(*scrollY, maxY));
    *scrollX = MaxVal(-maxX, MinVal(*scrollX, maxX));

    /* Find the first page whose bottom is below the scroll position. The
       previous implementation walked every page on every WM_PAINT (up to
       100,000 pages); Fenwick prefixes reduce lookup to O(log^2 blocks) plus
       the pages that can intersect the viewport. */
    UINT lo = 0, hi = d->ratioBlocks;
    while (lo < hi) {
        const UINT mid = lo + (hi - lo) / 2;
        const long long bottom = PdfBlockPrefix(d, mid + 1);
        if (bottom > *scrollY) hi = mid;
        else lo = mid + 1;
    }

    int want = -1, after = -1, before = -1, shown = 0;
    int want2 = -1;          /* second visible page still to render */
    size_t shownBytes = 0;   /* cache used by what is on screen */
    BOOL wantBlank = FALSE;  /* the wanted page has nothing to show yet */
    float afterRatio = 0, beforeRatio = 0;
    if (lo < d->ratioBlocks) {
        const UINT firstPage = lo * PDF_RATIO_BLOCK;
        const int x = cr.left + (cw - w) / 2 + *scrollX;
        long long y = (long long)cr.top + PDF_GAP + PdfBlockPrefix(d, lo) - *scrollY;
        const int saved = SaveDC(dc);
        IntersectClipRect(dc, cr.left, cr.top, cr.right, cr.bottom);
        const HBRUSH paper = (HBRUSH)GetStockObject(WHITE_BRUSH);
        for (UINT i = firstPage; i < d->pages; ++i) {
            const int h = MaxVal(1, (int)((double)w * (double)d->ratio[i]));
            const long long pageBottom = y + h;
            const BOOL visible = pageBottom > cr.top && y < cr.bottom;
            if (visible || (y >= cr.bottom && after < 0)) {
                const PageImg* bmp = nullptr; int have = 0;
                for (auto& slot : d->slot) {
                    if (slot.img && slot.page == (int)i) { bmp = slot.img; have = slot.width; break; }
                }
                if (visible) {
                    if (before < 0 && (int)i > 0) {
                        before = (int)i - 1;
                        beforeRatio = d->ratio[before];
                    }
                    const int drawY = (int)y; /* visible implies it fits the client RECT range */
                    if (bmp) {
                        /* 1 px of float rounding must not turn a copy into a resample */
                        const BOOL exact = abs(w - bmp->w) <= 1 && abs(h - bmp->h) <= 1;
                        /* a stale width (zoom in progress) is drawn fast; the final one smooth */
                        if (!exact && have == renderW) {
                            SetStretchBltMode(dc, HALFTONE);
                            SetBrushOrgEx(dc, 0, 0, nullptr);
                        } else
                            SetStretchBltMode(dc, COLORONCOLOR);
                        StretchDIBits(dc, x, drawY, exact ? bmp->w : w, exact ? bmp->h : h,
                                      0, 0, bmp->w, bmp->h, bmp->bits, &bmp->hdr.info,
                                      DIB_RGB_COLORS, SRCCOPY);
                        ++shown;
                        shownBytes += bmp->bytes;
                    } else {
                        const RECT pr = { x, drawY, x + w, drawY + h };
                        FillRect(dc, &pr, paper);
                    }
                    if (have != renderW) {
                        if (want < 0) { want = (int)i; wantBlank = !bmp; }
                        else if (want2 < 0) want2 = (int)i;
                    }
                } else {
                    after = have == renderW ? (int)d->pages : (int)i;
                    afterRatio = d->ratio[i];
                }
            }
            y = pageBottom + PDF_GAP;
            if (y >= cr.bottom && after >= 0) break;
        }
        RestoreDC(dc, saved);
    }
    ReleaseSRWLockShared(&d->lock);
    /* The second lane works at the same time as the visible one: first on
       another visible page, else on the neighbour the user is scrolling to.
       Read ahead only if it fits next to the visible pages: otherwise it
       evicts one of them, which is re-rendered, which evicts the read-ahead. */
    static int s_lastScrollY = 0;
    static bool s_goUp = false; /* a repaint without movement keeps the direction */
    if (*scrollY != s_lastScrollY) s_goUp = *scrollY < s_lastScrollY;
    s_lastScrollY = *scrollY;
    int next = want2;
    if (next < 0 && shown < PDF_SLOTS) {
        int candidate = -1;
        float candRatio = 0;
        if (s_goUp && before >= 0) { candidate = before; candRatio = beforeRatio; }
        else if (after >= 0 && after < (int)d->pages) { candidate = after; candRatio = afterRatio; }
        else if (before >= 0) { candidate = before; candRatio = beforeRatio; }
        if (candidate >= 0) {
            /* a cached neighbour needs no render (QueuePage would redo it) */
            BOOL cached = FALSE;
            AcquireSRWLockShared(&d->lock);
            for (const auto& slot : d->slot)
                if (slot.img && slot.page == candidate && slot.width == renderW) cached = TRUE;
            ReleaseSRWLockShared(&d->lock);
            const double px = (double)renderW * (double)renderW * (double)candRatio;
            const size_t est = (size_t)(MinVal(px, 8000000.0) * 4.0);
            const size_t pending = want >= 0 ? est : 0; /* visible page still to come */
            if (!cached && shownBytes + pending + est <= PDF_CACHE_MAX) next = candidate;
        }
    }
    /* heavy pages (scans, vector art): a blank page gets a quick 40 % render
       first; its repaint then asks for the sharp one */
    int askW = renderW;
    if (wantBlank && renderW > 500 && InterlockedCompareExchange(&d->lastMs, 0, 0) > 150)
        askW = renderW * 2 / 5;
    if (want >= 0) QueuePage(d, want, askW, notify, FALSE);
    if (next >= 0) QueuePage(d, next, renderW, notify, TRUE);
}

/* One tiny render, so the graphics device and the font stack that the first
   page would otherwise create are already there. */
static void WarmRender(Pdf::IPdfDocumentStatics* st)
{
    static const char pdf[] =
        "%PDF-1.4\n"
        "1 0 obj\n"
        "<</Type/Catalog/Pages 2 0 R>>\n"
        "endobj\n"
        "2 0 obj\n"
        "<</Type/Pages/Kids[3 0 R]/Count 1>>\n"
        "endobj\n"
        "3 0 obj\n"
        "<</Type/Page/Parent 2 0 R/MediaBox[0 0 72 72]/Resources<</Font<</F 4 0 R>>>>/Contents 5 0 R>>\n"
        "endobj\n"
        "4 0 obj\n"
        "<</Type/Font/Subtype/Type1/BaseFont/Helvetica>>\n"
        "endobj\n"
        "5 0 obj\n"
        "<</Length 30>>\n"
        "stream\n"
        "BT /F 12 Tf 8 30 Td (a) Tj ET\n"
        "endstream\n"
        "endobj\n"
        "xref\n"
        "0 6\n"
        "0000000000 65535 f \n"
        "0000000009 00000 n \n"
        "0000000054 00000 n \n"
        "0000000105 00000 n \n"
        "0000000214 00000 n \n"
        "0000000277 00000 n \n"
        "trailer\n"
        "<</Size 6/Root 1 0 R>>\n"
        "startxref\n"
        "354\n"
        "%%EOF\n";
    PdfDoc d = {};
    IStream* file = SHCreateMemStream((const BYTE*)pdf, (UINT)(sizeof(pdf) - 1));
    IRandomAccessStream* ras = nullptr;
    Wf::IAsyncOperation<Pdf::PdfDocument*>* op = nullptr;
    if (file && g_rt.CreateRandomAccessStreamOverStream &&
        SUCCEEDED(g_rt.CreateRandomAccessStreamOverStream(file, BSOS_DEFAULT, __uuidof(IRandomAccessStream), (void**)&ras)) &&
        SUCCEEDED(st->LoadFromStreamAsync(ras, &op)) &&
        Await<Wf::IAsyncOperationCompletedHandler<Pdf::PdfDocument*>>(op, 10000))
        op->GetResults(&d.doc);
    if (d.doc) {
        float ratio = 0;
        FreePage(RenderPage(&d, 0, 64, &ratio));
        d.doc->Release();
    }
    if (op) op->Release();
    if (ras) ras->Release();
    if (file) file->Release();
}

/* loads Windows.Data.Pdf.dll ahead of the first Space */
static DWORD WINAPI WarmPdf(LPVOID)
{
    PinMta();
    const HRESULT ro = g_rt.RoInitialize ? g_rt.RoInitialize(RO_INIT_MULTITHREADED) : E_FAIL;
    Pdf::IPdfDocumentStatics* st = nullptr;
    if (SUCCEEDED(Activate(RuntimeClass_Windows_Data_Pdf_PdfDocument,
                           __uuidof(Pdf::IPdfDocumentStatics), (void**)&st, TRUE)) && st) {
        GdiplusEnsure();
        WarmRender(st);
        st->Release();
    }
    GdiplusEnsure();
    if (SUCCEEDED(ro) && g_rt.RoUninitialize) g_rt.RoUninitialize();
    return 0;
}

void PdfWarm()
{
    if (!WinRtAvailable()) return; /* nothing to warm without WinRT */
    QueueUserWorkItem(WarmPdf, nullptr, WT_EXECUTEDEFAULT);
}
