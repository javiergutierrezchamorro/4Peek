/*
 * 4PeekPdf.cpp — PDF pages drawn by the renderer built into Windows 10+
 * (Windows.Data.Pdf, the Peekie approach): no prevhost.exe, no Adobe, first
 * page in tens of milliseconds. Continuous scroll; only the pages near the
 * viewport are kept. Uses the plain ABI COM interfaces, without C++/WinRT projections.
 */
#include "4Peek.h"
#include <roapi.h>
#include <winstring.h>
#include <combaseapi.h>
#include <shcore.h>
#include <asyncinfo.h>
#include <windows.storage.streams.h>
#include <windows.data.pdf.h>
#include <cmath>

#pragma comment(lib, "runtimeobject.lib")
#pragma comment(lib, "shcore.lib")

namespace Pdf = ABI::Windows::Data::Pdf;
namespace Wf  = ABI::Windows::Foundation;
using ABI::Windows::Storage::Streams::IRandomAccessStream;

#define PDF_SLOTS 6
#define PDF_GAP   12

struct PdfDoc {
    volatile LONG ref, busy, dead;
    Pdf::IPdfDocument* doc;
    IStream* file;               /* must outlive doc */
    UINT   pages;
    float* ratio;                /* height / width per page */
    SRWLOCK lock;                /* guards slot[] and ratio[] */
    struct { int page, width; Gdiplus::Bitmap* bmp; } slot[PDF_SLOTS];
    double zoom;                 /* UI thread only */
};

/* WinRT async -> blocking; only ever called on pool workers */
static BOOL Await(IUnknown* op)
{
    if (!op) return FALSE;
    IAsyncInfo* ai = nullptr;
    if (FAILED(op->QueryInterface(__uuidof(IAsyncInfo), (void**)&ai))) return FALSE;
    AsyncStatus st = AsyncStatus::Started;
    while (SUCCEEDED(ai->get_Status(&st)) && st == AsyncStatus::Started) Sleep(1);
    ai->Release();
    return st == AsyncStatus::Completed;
}

static HRESULT Activate(const WCHAR* cls, REFIID iid, void** out, BOOL factory)
{
    HSTRING_HEADER hh; HSTRING h;
    HRESULT hr = WindowsCreateStringReference(cls, (UINT32)wcslen(cls), &hh, &h);
    if (FAILED(hr)) return hr;
    if (factory) return RoGetActivationFactory(h, iid, out);
    IInspectable* insp = nullptr;
    hr = RoActivateInstance(h, &insp);
    if (FAILED(hr)) return hr;
    hr = insp->QueryInterface(iid, out);
    insp->Release();
    return hr;
}

/* keeps the MTA (and the agile WinRT objects) alive between pool jobs */
static void PinMta()
{
    static volatile LONG state = 0;
    static CO_MTA_USAGE_COOKIE cookie = 0;
    if (InterlockedCompareExchange(&state, 1, 0) != 0) return;
    if (SUCCEEDED(CoIncrementMTAUsage(&cookie))) InterlockedExchange(&state, 2);
    else InterlockedExchange(&state, 0);
}

/* GdiplusBase supplies its own class-specific operator new and does not
   expose the std::nothrow placement overload. Use its matching allocator and
   contain allocation/constructor failures at this boundary. */
static Gdiplus::Bitmap* NewPageBitmap(INT width, INT height, Gdiplus::PixelFormat format) noexcept
{
    try {
        return new Gdiplus::Bitmap(width, height, format);
    } catch (...) {
        return nullptr;
    }
}

static Gdiplus::Bitmap* RenderPage(PdfDoc* d, UINT index, int width, float* ratio)
{
    if (!d || !d->doc || !ratio || width < 1) return nullptr;
    Gdiplus::Bitmap* out = nullptr;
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
            SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &mem)) && mem &&
            SUCCEEDED(CreateRandomAccessStreamOverStream(mem, BSOS_DEFAULT,
                               __uuidof(IRandomAccessStream), (void**)&ras)) && ras &&
            SUCCEEDED(opt->put_DestinationWidth((UINT32)targetW)) &&
            SUCCEEDED(opt->put_DestinationHeight((UINT32)targetH)) &&
            SUCCEEDED(opt->put_BitmapEncoderId(bmpEncoder)) &&
            SUCCEEDED(page->RenderWithOptionsToStreamAsync(ras, opt, &act)) && Await(act)) {
            LARGE_INTEGER zero = {};
            if (SUCCEEDED(mem->Seek(zero, STREAM_SEEK_SET, nullptr))) {
                GdiplusEnsure();
                Gdiplus::Bitmap src(mem);
                if (src.GetLastStatus() == Gdiplus::Ok && src.GetWidth() && src.GetHeight()) {
                    out = NewPageBitmap((INT)src.GetWidth(),
                        (INT)src.GetHeight(), PixelFormat32bppPARGB);
                    if (out && out->GetLastStatus() == Gdiplus::Ok) {
                        Gdiplus::Graphics g(out);
                        if (g.GetLastStatus() != Gdiplus::Ok ||
                            g.DrawImage(&src, 0, 0, (INT)src.GetWidth(), (INT)src.GetHeight()) != Gdiplus::Ok) {
                            delete out;
                            out = nullptr;
                        }
                    } else {
                        delete out;
                        out = nullptr;
                    }
                }
            }
        }
    }
    if (act) act->Release();
    if (ras) ras->Release();
    if (mem) mem->Release();
    if (opt) opt->Release();
    if (page) page->Release();
    return out;
}

void PdfRelease(PdfDoc* d)
{
    if (!d || InterlockedDecrement(&d->ref)) return;
    for (auto& s : d->slot) delete s.bmp;
    if (d->doc) d->doc->Release();
    if (d->file) d->file->Release();
    HeapFree(GetProcessHeap(), 0, d->ratio);
    HeapFree(GetProcessHeap(), 0, d);
}

/* UI thread, on unload: in-flight renders stop notifying */
UINT PdfPageCount(PdfDoc* d)
{
    return d ? d->pages : 0;
}

void PdfClose(PdfDoc* d)
{
    if (!d) return;
    InterlockedExchange(&d->dead, 1);
    PdfRelease(d);
}

PdfDoc* PdfOpen(const WCHAR* path, int width)
{
    PinMta();
    PdfDoc* d = (PdfDoc*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(PdfDoc));
    if (!d) return nullptr;
    d->ref = 1; d->zoom = 1.0;
    InitializeSRWLock(&d->lock);

    /* Up to 96 MB the file goes to memory: no handle stays open, so Delete and
       rename keep working while it is on screen. Larger ones stream. */
    WCHAR lp[LONG_PATH];
    if (!ToLongPath(path, lp, LONG_PATH)) { PdfRelease(d); return nullptr; }
    HANDLE h = CreateFileW(lp, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    LARGE_INTEGER sz = {};
    if (h != INVALID_HANDLE_VALUE && GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart <= (96 << 20) &&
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
    } else if (sz.QuadPart > (96 << 20))
        SHCreateStreamOnFileEx(lp, STGM_READ | STGM_SHARE_DENY_NONE, 0, FALSE, nullptr, &d->file);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);

    Pdf::IPdfDocumentStatics* st = nullptr;
    IRandomAccessStream* ras = nullptr;
    Wf::IAsyncOperation<Pdf::PdfDocument*>* op = nullptr;
    if (d->file &&
        SUCCEEDED(CreateRandomAccessStreamOverStream(d->file, BSOS_DEFAULT, __uuidof(IRandomAccessStream), (void**)&ras)) &&
        SUCCEEDED(Activate(RuntimeClass_Windows_Data_Pdf_PdfDocument,
                           __uuidof(Pdf::IPdfDocumentStatics), (void**)&st, TRUE)) &&
        SUCCEEDED(st->LoadFromStreamAsync(ras, &op)) && Await(op))  /* fails on password */
        op->GetResults(&d->doc);
    if (op) op->Release();
    if (st) st->Release();
    if (ras) ras->Release();

    if (d->doc && SUCCEEDED(d->doc->get_PageCount(&d->pages)) &&
        d->pages > 0 && d->pages <= 100000) {
        d->ratio = (float*)HeapAlloc(GetProcessHeap(), 0, (size_t)d->pages * sizeof(float));
        float r = 1.414f;
        Gdiplus::Bitmap* first = d->ratio ? RenderPage(d, 0, MaxVal(100, MinVal(width, 8192)), &r) : nullptr;
        if (first) {
            for (UINT i = 0; i < d->pages; ++i) d->ratio[i] = r;
            d->slot[0].page = 0; d->slot[0].width = width; d->slot[0].bmp = first;
            return d;
        }
    }
    PdfRelease(d);
    return nullptr;
}

struct PageJob { PdfDoc* d; int page, width; HWND notify; };

static DWORD WINAPI PageWorker(LPVOID param)
{
    PageJob j = *(PageJob*)param;
    HeapFree(GetProcessHeap(), 0, param);
    const HRESULT ro = RoInitialize(RO_INIT_MULTITHREADED);
    float r = 0;
    Gdiplus::Bitmap* bmp = nullptr;
    if (SUCCEEDED(ro)) {
        try {
            if (InterlockedCompareExchange(&j.d->dead, 0, 0) == 0)
                bmp = RenderPage(j.d, (UINT)j.page, j.width, &r);
            if (!bmp && InterlockedCompareExchange(&j.d->dead, 0, 0) == 0) {
                /* A damaged page gets one cached blank tile; a COM-init or
                   activation failure must not masquerade as a valid page. */
                GdiplusEnsure();
                bmp = NewPageBitmap(1, 1, PixelFormat32bppPARGB);
                if (bmp && bmp->GetLastStatus() == Gdiplus::Ok)
                    Gdiplus::Graphics(bmp).Clear(Gdiplus::Color(255, 255, 255, 255));
                else { delete bmp; bmp = nullptr; }
                AcquireSRWLockShared(&j.d->lock);
                r = j.d->ratio[j.page];
                ReleaseSRWLockShared(&j.d->lock);
            }
        } catch (...) { delete bmp; bmp = nullptr; }
    }
    if (bmp) {
        AcquireSRWLockExclusive(&j.d->lock);
        /* big pages: keep only the neighbourhood */
        const int reach = j.width > 1200 ? 2 : PDF_SLOTS;
        for (auto& s : j.d->slot)
            if (s.bmp && abs(s.page - j.page) > reach) { delete s.bmp; s.bmp = nullptr; }
        int victim = 0, worst = -1;
        for (int i = 0; i < PDF_SLOTS; ++i) { /* same page, empty, else farthest */
            auto& s = j.d->slot[i];
            const int far_ = !s.bmp ? 1000000 : s.page == j.page ? 2000000 : abs(s.page - j.page);
            if (far_ > worst) { worst = far_; victim = i; }
        }
        delete j.d->slot[victim].bmp;
        j.d->slot[victim] = { j.page, j.width, bmp };
        j.d->ratio[j.page] = r;
        ReleaseSRWLockExclusive(&j.d->lock);
    }
    InterlockedExchange(&j.d->busy, 0);
    if (bmp && InterlockedCompareExchange(&j.d->dead, 0, 0) == 0) PostMessageW(j.notify, WM_PDF_PAGE, 0, 0);
    PdfRelease(j.d);
    if (SUCCEEDED(ro)) RoUninitialize();
    return 0;
}

static void QueuePage(PdfDoc* d, int page, int width, HWND notify)
{
    if (!d || InterlockedCompareExchange(&d->dead, 0, 0) != 0 || InterlockedCompareExchange(&d->busy, 1, 0)) return; /* one at a time */
    PageJob* j = (PageJob*)HeapAlloc(GetProcessHeap(), 0, sizeof(PageJob));
    if (j) {
        *j = { d, page, width, notify };
        InterlockedIncrement(&d->ref);
        if (QueueUserWorkItem(PageWorker, j, WT_EXECUTEDEFAULT)) return;
        InterlockedDecrement(&d->ref);
        HeapFree(GetProcessHeap(), 0, j);
    }
    InterlockedExchange(&d->busy, 0);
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

/* clamps *scrollX / *scrollY, draws the visible pages, asks for missing ones */
void PdfPaint(PdfDoc* d, HDC dc, const RECT& cr, int dpi, int* scrollX, int* scrollY, HWND notify)
{
    if (!d || !dc || !scrollX || !scrollY || !notify || !d->ratio || !d->pages) return;
    const int cw = cr.right - cr.left, ch = cr.bottom - cr.top;
    const int w = MaxVal(50, (int)(PdfPageWidth(cr, dpi) * d->zoom));
    const int renderW = MinVal(w, 2200); /* RenderPage additionally caps at 8 MP */

    AcquireSRWLockShared(&d->lock);
    long long total = PDF_GAP;
    for (UINT i = 0; i < d->pages; ++i) total += (int)(w * d->ratio[i]) + PDF_GAP;
    const long long scrollMax = MaxVal(0LL, total - ch);
    const int maxY = (int)MinVal((long long)INT_MAX, scrollMax);
    const int maxX = MaxVal(0, (w - cw) / 2 + PDF_GAP);
    *scrollY = MaxVal(0, MinVal(*scrollY, maxY));
    *scrollX = MaxVal(-maxX, MinVal(*scrollX, maxX));

    const int x = cr.left + (cw - w) / 2 + *scrollX;
    long long y = (long long)cr.top + PDF_GAP - *scrollY;
    int want = -1, after = -1;
    Gdiplus::Graphics g(dc);
    g.SetClip(Gdiplus::Rect(cr.left, cr.top, cw, ch));
    g.SetInterpolationMode(Gdiplus::InterpolationModeBilinear);
    Gdiplus::SolidBrush paper(Gdiplus::Color(255, 255, 255, 255));
    for (UINT i = 0; i < d->pages; ++i) {
        const int h = (int)(w * d->ratio[i]);
        const long long pageBottom = y + h;
        const BOOL visible = pageBottom > cr.top && y < cr.bottom;
        if (visible || (y >= cr.bottom && after < 0)) {
            Gdiplus::Bitmap* bmp = nullptr; int have = 0;
            for (auto& s : d->slot)
                if (s.bmp && s.page == (int)i) { bmp = s.bmp; have = s.width; }
            if (visible) {
                const int drawY = (int)y; /* visible implies it fits the client RECT range */
                if (bmp) g.DrawImage(bmp, x, drawY, w, h); /* old width: scaled until re-rendered */
                else g.FillRectangle(&paper, x, drawY, w, h);
                if (have != renderW && want < 0) want = (int)i;
            } else {
                after = have == renderW ? (int)d->pages : (int)i; /* pre-render the next page */
            }
        }
        y = pageBottom + PDF_GAP;
        if (y >= cr.bottom && after >= 0) break;
    }
    ReleaseSRWLockShared(&d->lock);
    if (want < 0 && after >= 0 && after < (int)d->pages) want = after;
    if (want >= 0) QueuePage(d, want, renderW, notify);
}

/* loads Windows.Data.Pdf.dll ahead of the first Space */
static DWORD WINAPI WarmPdf(LPVOID)
{
    PinMta();
    const HRESULT ro = RoInitialize(RO_INIT_MULTITHREADED);
    Pdf::IPdfDocumentStatics* st = nullptr;
    if (SUCCEEDED(Activate(RuntimeClass_Windows_Data_Pdf_PdfDocument,
                           __uuidof(Pdf::IPdfDocumentStatics), (void**)&st, TRUE)) && st)
        st->Release();
    GdiplusEnsure();
    if (SUCCEEDED(ro)) RoUninitialize();
    return 0;
}

void PdfWarm()
{
    QueueUserWorkItem(WarmPdf, nullptr, WT_EXECUTEDEFAULT);
}
