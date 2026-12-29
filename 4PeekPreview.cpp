/*
 * 4PeekPreview.cpp — host IPreviewHandler (Explorer preview pane).
 * Pattern aligned with MSDN + reliable CLSID resolution via AssocQueryString.
 *
 * Threading: the whole handler lifecycle (CreateInstance → Initialize →
 * DoPreview → Unload) runs on a dedicated STA thread with its own message
 * pump. DoPreview can take seconds on large PDF/Office files — on the
 * viewer's UI thread it froze the window AND kept the placeholder thumbnail
 * (already fetched by the load worker) stuck in the message queue, so the
 * "image first" order never actually showed. The host window is also created
 * hidden and shown only after DoPreview() succeeded, so a half-rendered
 * handler never covers the placeholder image.
 */

#include "4Peek.h"
#include <shobjidl.h>
#include <string.h>

static const WCHAR kPhGuid[] = L"{8895b1c6-b41f-4c1c-a562-0d564250836f}";

/* ---------- CLSID resolution ----------
   DetectKind (workers), PreviewWarm (UI) and PreviewStart all ask for the
   same extension again and again: a session cache per extension (hits and
   misses) keeps the registry walks to once per type. */

static SRWLOCK s_clsLock = SRWLOCK_INIT;
static struct { WCHAR ext[24]; WCHAR clsid[64]; BOOL ok; } s_clsCache[16];
static int     s_clsNext = 0;

static BOOL ReadDefaultSz(HKEY root, const WCHAR* sub, WCHAR* out, size_t cch)
{
    HKEY k = nullptr;
    if (RegOpenKeyExW(root, sub, 0, KEY_READ, &k) != ERROR_SUCCESS)
        return FALSE;
    DWORD type = 0, cb = (DWORD)(cch * sizeof(WCHAR));
    LONG er = RegQueryValueExW(k, nullptr, nullptr, &type, (LPBYTE)out, &cb);
    RegCloseKey(k);
    if (er != ERROR_SUCCESS) return FALSE;
    if (type != REG_SZ && type != REG_EXPAND_SZ) return FALSE;
    return out[0] != 0;
}

static BOOL GetPreviewHandlerClsidUncached(const WCHAR* path, WCHAR* clsid, size_t cch)
{
    clsid[0] = 0;
    const WCHAR* ext = PathFindExtensionW(path);
    if (!ext || ext[0] != L'.') return FALSE;

    /* 1) Official API — most reliable on Win10/11 */
    DWORD n = (DWORD)cch;
    if (SUCCEEDED(AssocQueryStringW(
            ASSOCF_NOTRUNCATE | ASSOCF_INIT_DEFAULTTOSTAR,
            ASSOCSTR_SHELLEXTENSION,
            ext, kPhGuid, clsid, &n)) && clsid[0] == L'{')
        return TRUE;

    WCHAR sub[320], progid[128] = {};

    /* 2) HKCR\.ext\ShellEx\{preview} */
    swprintf_s(sub, L"%s\\ShellEx\\%s", ext, kPhGuid);
    if (ReadDefaultSz(HKEY_CLASSES_ROOT, sub, clsid, cch) && clsid[0] == L'{')
        return TRUE;

    /* 3) ProgID */
    if (ReadDefaultSz(HKEY_CLASSES_ROOT, ext, progid, _countof(progid))) {
        swprintf_s(sub, L"%s\\ShellEx\\%s", progid, kPhGuid);
        if (ReadDefaultSz(HKEY_CLASSES_ROOT, sub, clsid, cch) && clsid[0] == L'{')
            return TRUE;
    }

    /* 4) SystemFileAssociations */
    swprintf_s(sub, L"SystemFileAssociations\\%s\\ShellEx\\%s", ext, kPhGuid);
    if (ReadDefaultSz(HKEY_CLASSES_ROOT, sub, clsid, cch) && clsid[0] == L'{')
        return TRUE;

    /* 5) Known built-in handlers (Win10/11) when association is incomplete */
    if (!_wcsicmp(ext, L".pdf")) {
        /* Microsoft PDF Preview Handler */
        static const WCHAR* pdfIds[] = {
            L"{3A84F9C2-6164-485C-A7D9-4B27DDD8ACB6}",
            L"{DC6EFB56-9CFA-464D-8880-44885D7DC193}",
            nullptr
        };
        for (int i = 0; pdfIds[i]; ++i) {
            CLSID c; if (SUCCEEDED(CLSIDFromString(pdfIds[i], &c))) {
                wcsncpy_s(clsid, cch, pdfIds[i], _TRUNCATE);
                return TRUE;
            }
        }
    }
    return FALSE;
}

BOOL GetPreviewHandlerClsid(const WCHAR* path, WCHAR* clsid, size_t cch)
{
    const WCHAR* ext = PathFindExtensionW(path);
    if (!ext || ext[0] != L'.') return FALSE;
    WCHAR low[24] = {}; /* folded: .PDF and .pdf share one entry */
    for (int i = 0; i < 23 && ext[i]; ++i) low[i] = FoldCh(ext[i]);

    AcquireSRWLockShared(&s_clsLock);
    for (auto& c : s_clsCache) {
        if (c.ext[0] && !wcscmp(c.ext, low)) {
            const BOOL ok = c.ok;
            if (ok) wcsncpy_s(clsid, cch, c.clsid, _TRUNCATE);
            ReleaseSRWLockShared(&s_clsLock);
            return ok;
        }
    }
    ReleaseSRWLockShared(&s_clsLock);

    const BOOL ok = GetPreviewHandlerClsidUncached(path, clsid, cch);
    AcquireSRWLockExclusive(&s_clsLock);
    auto& slot = s_clsCache[s_clsNext++ % 16];
    wcscpy_s(slot.ext, low);
    slot.ok = ok;
    if (ok) wcsncpy_s(slot.clsid, clsid, _TRUNCATE);
    ReleaseSRWLockExclusive(&s_clsLock);
    return ok;
}

BOOL HasPreviewHandler(const WCHAR* path)
{
    WCHAR id[64];
    return GetPreviewHandlerClsid(path, id, _countof(id));
}

/* ---------- warm-up: start the surrogate off the UI thread ----------

   DoPreview must run on the thread that owns the host window (handlers create
   their child windows there), so the FIRST preview of a type pays surrogate
   start-up + handler DLL load. This worker does exactly that ahead of time,
   in parallel with the placeholder thumbnail, and posts WM_WARM_READY when
   done; the real host thread then starts the actual handler against an
   already-running prevhost.exe. */

struct WarmJob {
    CLSID clsid;
};

static volatile LONG g_warmBusy = 0;
static CLSID g_warmClsid = {};      /* UI thread only (PreviewWarm) */
static BOOL  g_warmClsidOk = FALSE; /* UI thread only (PreviewWarm) */

static DWORD WINAPI WarmWorker(LPVOID param)
{
    WarmJob* j = (WarmJob*)param;
    HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    /* LOCAL_SERVER only: success proves the object lives in a surrogate, so
       its proxies die with this thread and nothing is shared with the host
       thread. In-proc DLLs start in microseconds and need no warm-up. */
    IClassFactory* cf = nullptr;
    if (SUCCEEDED(CoGetClassObject(j->clsid, CLSCTX_LOCAL_SERVER, nullptr,
                                   IID_IClassFactory, (void**)&cf)) && cf) {
        /* Server-side lock: keeps prevhost.exe alive even though this thread
           and its proxies go away (same policy as FactoryFor on the host side). */
        cf->LockServer(TRUE);
        /* CreateInstance loads the handler DLL into the surrogate — that is
           the whole point. NO Initialize here: it parses the document, and
           the real instance would parse the SAME document again (large
           PDF/Office files paid the full parse twice). DoPreview stays the
           only pass over the file. */
        IPreviewHandler* ph = nullptr;
        if (SUCCEEDED(cf->CreateInstance(nullptr, IID_IPreviewHandler, (void**)&ph)) && ph)
            ph->Release();
        cf->Release(); /* the server-side lock stays — surrogate stays warm */
    }

    HeapFree(GetProcessHeap(), 0, j);
    InterlockedExchange(&g_warmBusy, 0);
    HWND viewer = g_hwndViewer;
    if (viewer) PostMessageW(viewer, WM_WARM_READY, 0, 0);
    if (SUCCEEDED(co)) CoUninitialize();
    return 0;
}

void PreviewWarm(const WCHAR* path)
{
    if (!path || !path[0]) return;
    WCHAR clsidStr[64];
    if (!GetPreviewHandlerClsid(path, clsidStr, _countof(clsidStr))) return;
    CLSID clsid;
    if (FAILED(CLSIDFromString(clsidStr, &clsid))) return;
    /* the surrogate is kept alive once warmed (server-side factory lock):
       one warm-up per handler type is enough for the whole session */
    if (g_warmClsidOk && IsEqualCLSID(g_warmClsid, clsid)) return;
    if (InterlockedCompareExchange(&g_warmBusy, 1, 0) != 0)
        return; /* one warm-up running: the next navigation retries */
    g_warmClsid = clsid;
    g_warmClsidOk = TRUE;

    WarmJob* j = (WarmJob*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(WarmJob));
    if (!j) { InterlockedExchange(&g_warmBusy, 0); return; }
    j->clsid = clsid;
    if (!QueueUserWorkItem(WarmWorker, j, WT_EXECUTEDEFAULT)) {
        HeapFree(GetProcessHeap(), 0, j);
        InterlockedExchange(&g_warmBusy, 0); /* never run it here — UI thread */
    }
}

BOOL PreviewWarmPending()
{
    return g_warmBusy != 0;
}

/* ---------- handler host thread ----------
   One STA thread owns g_host + g_handler for the whole process. Commands
   arrive as thread messages; everything named Hst* runs on it. The UI thread
   sees only a LONG-sized state mirror:
   IDLE nothing · STARTING an OPEN is queued or DoPreview is running ·
   READY handler active · FAILED last open failed. */

enum { HST_IDLE = 0, HST_STARTING = 1, HST_READY = 2, HST_FAILED = 3 };

struct OpenJob {
    HWND  parent;
    LONG  gen;               /* viewer load tag: stale results are dropped */
    RECT  area;
    WCHAR path[LONG_PATH];
};

static IPreviewHandler* g_handler = nullptr;   /* host thread only */
static HWND             g_host    = nullptr;   /* host thread only */
static HANDLE           g_hstThread = nullptr; /* UI thread only */
static DWORD            g_hstTid  = 0;         /* UI thread only */
static volatile LONG    g_hstState = HST_IDLE; /* both sides, LONG-sized writes */

#define PVM_OPEN   (WM_APP + 20)
#define PVM_RESIZE (WM_APP + 21)
#define PVM_CLOSE  (WM_APP + 22)

static LRESULT CALLBACK HostProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps; BeginPaint(hwnd, &ps); EndPaint(hwnd, &ps);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static HWND CreateHost(HWND parent, const RECT* pr)
{
    static BOOL reg = FALSE;
    if (!reg) {
        WNDCLASSEXW wc = { sizeof(wc) };
        wc.lpfnWndProc   = HostProc;
        wc.hInstance     = g_hInst;
        wc.lpszClassName = L"4PeekPreviewHost";
        wc.hCursor       = LoadCursor(nullptr, IDC_ARROW);
        RegisterClassExW(&wc);
        reg = TRUE;
    }
    /* No WS_VISIBLE: shown only after DoPreview() succeeded, so a blank or
       half-rendered handler never covers the placeholder thumbnail. */
    return CreateWindowExW(
        WS_EX_NOPARENTNOTIFY,
        L"4PeekPreviewHost", nullptr,
        WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
        pr->left, pr->top, pr->right - pr->left, pr->bottom - pr->top,
        parent, nullptr, g_hInst, nullptr);
}

/* Holding the class factory keeps the surrogate (prevhost.exe) and its loaded
   libraries alive, so only the first preview of a type pays the start-up.
   Used exclusively by the host thread — no locking needed. */
static IClassFactory* FactoryFor(REFCLSID clsid, BOOL drop = FALSE)
{
    static struct { CLSID id; IClassFactory* cf; } cache[4];
    static int next = 0;
    for (auto& c : cache)
        if (c.cf && IsEqualCLSID(c.id, clsid)) {
            if (!drop) return c.cf;
            c.cf->Release(); /* the surrogate died: forget the dead proxy */
            c.cf = nullptr;
            return nullptr;
        }
    if (drop) return nullptr;
    IClassFactory* cf = nullptr;
    if (FAILED(CoGetClassObject(clsid, CLSCTX_LOCAL_SERVER, nullptr, IID_IClassFactory, (void**)&cf)) || !cf)
        return nullptr;
    cf->LockServer(TRUE); /* a bare reference does not keep the process alive */
    auto& slot = cache[next++ % 4];
    if (slot.cf) { slot.cf->LockServer(FALSE); slot.cf->Release(); }
    slot.id = clsid;
    slot.cf = cf;
    return cf;
}

static BOOL InitHandler(IPreviewHandler* ph, const WCHAR* path)
{
    /* Out-of-process handlers read whatever we hand them through a proxy: an
       item or a stream keeps the object in THIS process, so every read hops
       cross-process back to the UI thread — what makes large PDFs and Office
       documents crawl. A path is the only mode with zero round-trips: the
       handler opens the file itself inside prevhost.exe. In-process handlers
       support all modes equally, so trying the file first is free. */
    IInitializeWithFile* iwf = nullptr;
    if (SUCCEEDED(ph->QueryInterface(IID_IInitializeWithFile, (void**)&iwf)) && iwf) {
        HRESULT hr = iwf->Initialize(path, STGM_READ);
        iwf->Release();
        if (SUCCEEDED(hr)) return TRUE;
    }

    IInitializeWithItem* iwi = nullptr;
    if (SUCCEEDED(ph->QueryInterface(IID_IInitializeWithItem, (void**)&iwi)) && iwi) {
        IShellItem* psi = nullptr;
        if (SUCCEEDED(SHCreateItemFromParsingName(path, nullptr, IID_PPV_ARGS(&psi))) && psi) {
            HRESULT hr = iwi->Initialize(psi, STGM_READ);
            psi->Release();
            iwi->Release();
            if (SUCCEEDED(hr)) return TRUE;
        } else {
            iwi->Release();
        }
    }

    IInitializeWithStream* iws = nullptr;
    if (SUCCEEDED(ph->QueryInterface(IID_IInitializeWithStream, (void**)&iws)) && iws) {
        IStream* stm = nullptr;
        if (SUCCEEDED(SHCreateStreamOnFileEx(path, STGM_READ | STGM_SHARE_DENY_NONE,
                                             0, FALSE, nullptr, &stm)) && stm) {
            HRESULT hr = iws->Initialize(stm, STGM_READ);
            stm->Release();
            iws->Release();
            if (SUCCEEDED(hr)) return TRUE;
        } else {
            iws->Release();
        }
    }
    return FALSE;
}

/* --- host thread --- */

static void HstTearDown()
{
    if (g_handler) {
        g_handler->Unload();
        g_handler->Release();
        g_handler = nullptr;
    }
    if (g_host) {
        /* IsWindow: the viewer HWND may already be gone (idle trim) and taken
           its children with it */
        if (IsWindow(g_host)) DestroyWindow(g_host);
        g_host = nullptr;
    }
}

static void HstClose()
{
    HstTearDown();
    g_hstState = HST_IDLE;
}

static void HstResize(int w, int h)
{
    if (!g_host || !g_handler || w < 1 || h < 1) return;
    SetWindowPos(g_host, nullptr, 0, 0, w, h, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    RECT site = { 0, 0, w, h };
    g_handler->SetRect(&site);
}

static void HstOpen(OpenJob* j)
{
    HWND viewer = g_hwndViewer;
    HstTearDown(); /* replaces any running handler (serialized on this thread) */
    g_hstState = HST_STARTING;
    for (;;) { /* break = fail */
        WCHAR clsidStr[64];
        if (!GetPreviewHandlerClsid(j->path, clsidStr, _countof(clsidStr)))
            break;
        CLSID clsid;
        if (FAILED(CLSIDFromString(clsidStr, &clsid)))
            break;

        RECT area = j->area;
        if (area.right - area.left < 32 || area.bottom - area.top < 32)
            break;

        /* Parent must be visible before DoPreview (many handlers require it). */
        if (!IsWindow(j->parent)) break;
        if (!IsWindowVisible(j->parent))
            ShowWindow(j->parent, SW_SHOWNOACTIVATE);

        g_host = CreateHost(j->parent, &area); /* hidden until rendered */
        if (!g_host) break;
        UpdateWindow(g_host);

        IPreviewHandler* ph = nullptr;
        /* LOCAL_SERVER first: most handlers run in prevhost.exe surrogate */
        HRESULT hr = E_FAIL;
        if (IClassFactory* cf = FactoryFor(clsid)) {
            hr = cf->CreateInstance(nullptr, IID_IPreviewHandler, (void**)&ph);
            if (FAILED(hr)) FactoryFor(clsid, TRUE);
        }
        if (FAILED(hr) || !ph) /* stale factory (surrogate died) or in-proc handler */
            hr = CoCreateInstance(clsid, nullptr, CLSCTX_LOCAL_SERVER,
                                  IID_IPreviewHandler, (void**)&ph);
        if (FAILED(hr) || !ph)
            hr = CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_IPreviewHandler, (void**)&ph);
        if (FAILED(hr) || !ph) break;

        if (!InitHandler(ph, j->path)) {
            ph->Release();
            break;
        }

        RECT site = { 0, 0, area.right - area.left, area.bottom - area.top };
        ph->SetWindow(g_host, &site);
        ph->SetRect(&site);

        hr = ph->DoPreview();
        if (FAILED(hr)) {
            ph->Unload();
            ph->Release();
            break;
        }

        g_handler = ph;
        /* NOT shown here: the viewer calls PreviewShow() when it accepts this
           READY — a handler that finished while another file is current is
           never visible, so old content cannot flash over the placeholder. */
        g_hstState = HST_READY;
        if (viewer) PostMessageW(viewer, WM_HANDLER_READY, (WPARAM)j->gen, 0);
        HeapFree(GetProcessHeap(), 0, j);
        return;
    }
    g_hstState = HST_FAILED;
    if (viewer) PostMessageW(viewer, WM_HANDLER_FAILED, (WPARAM)j->gen, 0);
    HeapFree(GetProcessHeap(), 0, j);
}

static DWORD WINAPI HstThread(LPVOID param)
{
    HANDLE ready = (HANDLE)param;
    HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    MSG msg;
    PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE); /* create the queue */
    SetEvent(ready);

    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.hwnd) { DispatchMessageW(&msg); continue; }
        switch (msg.message) {
        case PVM_OPEN:   HstOpen((OpenJob*)msg.lParam); break;
        case PVM_RESIZE: HstResize((int)msg.wParam, (int)msg.lParam); break;
        case PVM_CLOSE:  HstClose(); break;
        }
    }

    HstClose();
    if (SUCCEEDED(co)) CoUninitialize();
    return 0;
}

static BOOL HstEnsureThread() /* UI thread */
{
    if (g_hstThread && WaitForSingleObject(g_hstThread, 0) != WAIT_OBJECT_0)
        return TRUE;
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ready) return FALSE;
    HANDLE t = CreateThread(nullptr, 0, HstThread, ready, 0, &g_hstTid);
    if (!t) { CloseHandle(ready); return FALSE; }
    g_hstThread = t;
    WaitForSingleObject(ready, 3000);
    CloseHandle(ready);
    return TRUE;
}

/* ---------- public API (UI thread) ---------- */

/* Async open: posts the job and returns at once — the placeholder thumbnail
   keeps painting while the host thread runs CreateInstance + Initialize +
   DoPreview. tag = viewer load generation (stale results are dropped). */
void PreviewStart(HWND parent, const WCHAR* path, const RECT* clientAboveBar, LONG tag)
{
    if (!parent || !path || !path[0] || !clientAboveBar) return;
    if (g_hstState == HST_STARTING || g_hstState == HST_READY) return;
    if (!HstEnsureThread()) {
        g_hstState = HST_FAILED;
        PostMessageW(parent, WM_HANDLER_FAILED, (WPARAM)tag, 0);
        return;
    }
    OpenJob* j = (OpenJob*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(OpenJob));
    if (!j) {
        g_hstState = HST_FAILED;
        PostMessageW(parent, WM_HANDLER_FAILED, (WPARAM)tag, 0);
        return;
    }
    j->parent = parent;
    j->gen = tag;
    j->area = *clientAboveBar;
    wcsncpy_s(j->path, path, _TRUNCATE);
    g_hstState = HST_STARTING;
    if (!PostThreadMessageW(g_hstTid, PVM_OPEN, 0, (LPARAM)j)) {
        HeapFree(GetProcessHeap(), 0, j);
        g_hstState = HST_FAILED;
        PostMessageW(parent, WM_HANDLER_FAILED, (WPARAM)tag, 0);
    }
}

void PreviewStop()
{
    if (g_hstState == HST_IDLE) return;
    g_hstState = HST_IDLE;
    PostThreadMessageW(g_hstTid, PVM_CLOSE, 0, 0);
}

void PreviewShutdown()
{
    HANDLE t = g_hstThread;
    if (!t) return;
    PostThreadMessageW(g_hstTid, WM_QUIT, 0, 0);
    WaitForSingleObject(t, 2000);
    CloseHandle(t);
    g_hstThread = nullptr;
    g_hstTid = 0;
}

void PreviewResize(const RECT* clientAboveBar)
{
    if (!clientAboveBar) return;
    int w = clientAboveBar->right - clientAboveBar->left;
    int h = clientAboveBar->bottom - clientAboveBar->top;
    if (w < 1 || h < 1) return;
    /* FIFO behind any in-flight OPEN: applied right after it completes */
    PostThreadMessageW(g_hstTid, PVM_RESIZE, (WPARAM)w, (LPARAM)h);
}

/* IPreviewHandler has no zoom method: send what the mouse would send. */
void PreviewZoom(int dir)
{
    if (!g_host) return;
    RECT r;
    GetWindowRect(g_host, &r);
    const POINT c = { (r.left + r.right) / 2, (r.top + r.bottom) / 2 };
    HWND target = g_host;
    for (;;) { /* deepest window under the centre (other process) */
        POINT p = c;
        ScreenToClient(target, &p);
        HWND child = ChildWindowFromPointEx(target, p, CWP_SKIPINVISIBLE | CWP_SKIPDISABLED);
        if (!child || child == target) break;
        target = child;
    }
    PostMessageW(target, WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL, dir > 0 ? WHEEL_DELTA : -WHEEL_DELTA),
                 MAKELPARAM(c.x, c.y));
}

BOOL PreviewActive()
{
    return g_hstState == HST_READY;
}

BOOL PreviewStarting()
{
    return g_hstState == HST_STARTING;
}

/* Show the rendered host window (viewer, on WM_HANDLER_READY). Safe across
   threads: the window lives on the host thread, ShowWindow just flips visibility. */
void PreviewShow()
{
    if (g_host && IsWindow(g_host))
        ShowWindow(g_host, SW_SHOWNOACTIVATE);
}
