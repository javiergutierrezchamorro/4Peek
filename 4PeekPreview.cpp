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
/* 32 slots: covers common Office + PDF + image + code associations in one session. */
static struct { WCHAR ext[24]; WCHAR clsid[64]; BOOL ok; } s_clsCache[32];
static int     s_clsNext = 0;

static BOOL ReadDefaultSz(HKEY root, const WCHAR* sub, WCHAR* out, size_t cch)
{
    if (!out || cch < 2 || cch > (MAXDWORD / sizeof(WCHAR))) return FALSE;
    out[0] = 0;
    HKEY k = nullptr;
    if (RegOpenKeyExW(root, sub, 0, KEY_READ, &k) != ERROR_SUCCESS)
        return FALSE;
    DWORD type = 0, cb = (DWORD)(cch * sizeof(WCHAR));
    LONG er = RegQueryValueExW(k, nullptr, nullptr, &type, (LPBYTE)out, &cb);
    RegCloseKey(k);
    if (er != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ) ||
        cb < sizeof(WCHAR) || (cb % sizeof(WCHAR)) != 0 || cb > cch * sizeof(WCHAR)) {
        out[0] = 0;
        return FALSE;
    }
    /* Registry strings are not guaranteed to include the terminating NUL. */
    size_t chars = cb / sizeof(WCHAR);
    if (chars >= cch) chars = cch - 1;
    out[chars] = 0;
    return out[0] != 0;
}

static BOOL GetPreviewHandlerClsidUncached(const WCHAR* path, WCHAR* clsid, size_t cch)
{
    clsid[0] = 0;
    const WCHAR* ext = PathFindExtensionW(path);
    if (!ext || ext[0] != L'.' || wcslen(ext) >= 240) return FALSE;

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
    struct Known { const WCHAR* ext; const WCHAR* id; };
    static const Known known[] = {
        /* Microsoft PDF */
        { L".pdf",  L"{3A84F9C2-6164-485C-A7D9-4B27DDD8ACB6}" },
        { L".pdf",  L"{DC6EFB56-9CFA-464D-8880-44885D7DC193}" },
        /* Office preview handlers (common registrations) */
        { L".docx", L"{84F66100-FF7C-4fb4-B0C0-02CD7FB668FE}" },
        { L".docm", L"{84F66100-FF7C-4fb4-B0C0-02CD7FB668FE}" },
        { L".doc",  L"{84F66100-FF7C-4fb4-B0C0-02CD7FB668FE}" },
        { L".rtf",  L"{84F66100-FF7C-4fb4-B0C0-02CD7FB668FE}" },
        { L".xlsx", L"{00020827-0000-0000-C000-000000000046}" },
        { L".xlsm", L"{00020827-0000-0000-C000-000000000046}" },
        { L".xls",  L"{00020827-0000-0000-C000-000000000046}" },
        { L".csv",  L"{00020827-0000-0000-C000-000000000046}" },
        { L".pptx", L"{65235197-874B-4A07-BDC5-E65EA825B718}" },
        { L".pptm", L"{65235197-874B-4A07-BDC5-E65EA825B718}" },
        { L".ppt",  L"{65235197-874B-4A07-BDC5-E65EA825B718}" },
        { nullptr, nullptr }
    };
    for (int i = 0; known[i].ext; ++i) {
        if (_wcsicmp(ext, known[i].ext)) continue;
        CLSID c;
        if (SUCCEEDED(CLSIDFromString((LPWSTR)known[i].id, &c))) {
            /* Only accept if the COM class is actually registered */
            HKEY k = nullptr;
            WCHAR sub[80];
            swprintf_s(sub, L"CLSID\\%s\\InProcServer32", known[i].id);
            if (RegOpenKeyExW(HKEY_CLASSES_ROOT, sub, 0, KEY_READ, &k) != ERROR_SUCCESS) {
                swprintf_s(sub, L"CLSID\\%s\\LocalServer32", known[i].id);
                if (RegOpenKeyExW(HKEY_CLASSES_ROOT, sub, 0, KEY_READ, &k) != ERROR_SUCCESS)
                    continue;
            }
            RegCloseKey(k);
            wcsncpy_s(clsid, cch, known[i].id, _TRUNCATE);
            return TRUE;
        }
    }
    return FALSE;
}

BOOL GetPreviewHandlerClsid(const WCHAR* path, WCHAR* clsid, size_t cch)
{
    if (!path || !clsid || cch < 2) return FALSE;
    const WCHAR* ext = PathFindExtensionW(path);
    if (!ext || ext[0] != L'.') return FALSE;
    const size_t extLen = wcslen(ext);
    /* Do not cache truncated extensions: two long suffixes must not alias. */
    if (extLen >= 24) return GetPreviewHandlerClsidUncached(path, clsid, cch);
    WCHAR low[24] = {}; /* folded: .PDF and .pdf share one entry */
    for (size_t i = 0; i < extLen; ++i) low[i] = FoldCh(ext[i]);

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
    auto& slot = s_clsCache[s_clsNext++ % _countof(s_clsCache)];
    wcscpy_s(slot.ext, low);
    slot.ok = ok;
    slot.clsid[0] = 0;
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
    LONG gen;
};

static volatile LONG g_warmBusy = 0;
static volatile LONG g_warmGen = 0;
static CLSID g_warmClsid = {};      /* UI thread only (PreviewWarm) */

static DWORD WINAPI WarmWorker(LPVOID param)
{
    WarmJob* j = (WarmJob*)param;
    const LONG gen = j->gen;
    HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    /* LOCAL_SERVER only: success proves the object lives in a surrogate. We
       instantiate and release it to trigger startup, but deliberately do NOT
       leave LockServer(TRUE) behind: that is an external prevhost.exe lock
       with no reliable process-exit callback to balance it. */
    BOOL warmed = FALSE;
    IClassFactory* cf = nullptr;
    if (SUCCEEDED(co) &&
        SUCCEEDED(CoGetClassObject(j->clsid, CLSCTX_LOCAL_SERVER, nullptr,
                                   IID_IClassFactory, (void**)&cf)) && cf) {
        /* CreateInstance loads the handler DLL into the surrogate. NO
           Initialize here: it parses the document, and the real instance
           would parse the same document again. */
        IPreviewHandler* ph = nullptr;
        if (SUCCEEDED(cf->CreateInstance(nullptr, IID_IPreviewHandler, (void**)&ph)) && ph) {
            warmed = TRUE;
            ph->Release();
        }
        cf->Release();
    }

    HeapFree(GetProcessHeap(), 0, j);
    InterlockedExchange(&g_warmBusy, 0);
    HWND viewer = g_hwndViewer;
    if (viewer) PostMessageW(viewer, WM_WARM_READY, (WPARAM)warmed, (LPARAM)gen);
    if (SUCCEEDED(co)) CoUninitialize();
    return 0;
}

/* Session set of CLSIDs already warmed successfully — more than one type
   (PDF + DOCX + XLSX) can stay warm without re-starting prevhost for each. */
static CLSID g_warmedIds[8] = {};
static int   g_warmedN = 0;

static BOOL AlreadyWarmed(REFCLSID clsid)
{
    for (int i = 0; i < g_warmedN; ++i)
        if (IsEqualCLSID(g_warmedIds[i], clsid)) return TRUE;
    return FALSE;
}

static void RememberWarmed(REFCLSID clsid)
{
    if (AlreadyWarmed(clsid)) return;
    if (g_warmedN < (int)_countof(g_warmedIds))
        g_warmedIds[g_warmedN++] = clsid;
    else {
        /* Ring: drop the oldest. */
        for (int i = 1; i < g_warmedN; ++i) g_warmedIds[i - 1] = g_warmedIds[i];
        g_warmedIds[g_warmedN - 1] = clsid;
    }
}

void PreviewWarm(const WCHAR* path)
{
    if (!path || !path[0]) return;
    WCHAR clsidStr[64];
    if (!GetPreviewHandlerClsid(path, clsidStr, _countof(clsidStr))) return;
    CLSID clsid;
    if (FAILED(CLSIDFromString(clsidStr, &clsid))) return;
    /* Already warmed this handler type this session — skip. */
    if (AlreadyWarmed(clsid)) return;
    if (InterlockedCompareExchange(&g_warmBusy, 1, 0) != 0)
        return; /* one warm-up running: the next navigation retries */
    WarmJob* j = (WarmJob*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(WarmJob));
    if (!j) { InterlockedExchange(&g_warmBusy, 0); return; }
    j->clsid = clsid;
    j->gen = InterlockedIncrement(&g_warmGen);
    if (!QueueUserWorkItem(WarmWorker, j, WT_EXECUTEDEFAULT)) {
        HeapFree(GetProcessHeap(), 0, j);
        InterlockedExchange(&g_warmBusy, 0); /* never run it here — UI thread */
        return;
    }
    /* Completion is reported to the UI thread. A failed surrogate activation
       must remain retryable; merely queueing this work is not success. */
    g_warmClsid = clsid;
}

void PreviewWarmComplete(BOOL success, LONG gen)
{
    if (gen != InterlockedCompareExchange(&g_warmGen, 0, 0)) return;
    if (success) RememberWarmed(g_warmClsid);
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

enum { HST_IDLE = 0, HST_STARTING = 1, HST_READY = 2, HST_FAILED = 3, HST_STOPPING = 4 };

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
static volatile LONG    g_hstCoInit = E_PENDING; /* written by STA before ready event */

#define PVM_OPEN   (WM_APP + 20)
#define PVM_RESIZE (WM_APP + 21)
#define PVM_CLOSE  (WM_APP + 22)
#define PVM_SHOW   (WM_APP + 23)
#define PVM_ZOOM   (WM_APP + 24)

static void HstSetState(LONG state) { InterlockedExchange(&g_hstState, state); }
static LONG HstGetState() { return InterlockedCompareExchange(&g_hstState, 0, 0); }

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
    static BOOL registered = FALSE;
    if (!registered) {
        WNDCLASSEXW wc = { sizeof(wc) };
        wc.lpfnWndProc   = HostProc;
        wc.hInstance     = g_hInst;
        wc.lpszClassName = L"4PeekPreviewHost";
        wc.hCursor       = LoadCursor(nullptr, IDC_ARROW);
        registered = RegisterClassExW(&wc) != 0 ||
            GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
        if (!registered) return nullptr;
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
   Eight slots cover the common Office + PDF + image handlers in one session.
   The cache belongs to the host STA and is drained before CoUninitialize. */
struct PreviewFactoryEntry { CLSID id = {}; IClassFactory* cf = nullptr; };
static PreviewFactoryEntry s_factoryCache[8];
static unsigned s_factoryNext = 0;

/* The surrogate may already have exited; Release is still required, while
   LockServer(FALSE) is only a best-effort balancing call. */
static void FactoryDrop(PreviewFactoryEntry& e)
{
    if (!e.cf) return;
    e.cf->LockServer(FALSE);
    e.cf->Release();
    e.cf = nullptr;
}

static IClassFactory* FactoryFor(REFCLSID clsid, BOOL drop = FALSE)
{
    for (auto& c : s_factoryCache) {
        if (!c.cf || !IsEqualCLSID(c.id, clsid)) continue;
        if (!drop) return c.cf;
        FactoryDrop(c);
        return nullptr;
    }
    if (drop) return nullptr;

    IClassFactory* cf = nullptr;
    if (FAILED(CoGetClassObject(clsid, CLSCTX_LOCAL_SERVER, nullptr,
                                IID_IClassFactory, (void**)&cf)) || !cf)
        return nullptr;
    if (FAILED(cf->LockServer(TRUE))) {
        cf->Release();
        return nullptr;
    }
    PreviewFactoryEntry& slot = s_factoryCache[s_factoryNext++ % _countof(s_factoryCache)];
    FactoryDrop(slot);
    slot.id = clsid;
    slot.cf = cf;
    return cf;
}

static void FactoryCacheClear()
{
    for (auto& entry : s_factoryCache) FactoryDrop(entry);
}

static BOOL InitHandler(IPreviewHandler* ph, const WCHAR* path)
{
    /* Office/PDF handlers need an absolute path inside prevhost.exe. */
    WCHAR full[LONG_PATH];
    const WCHAR* use = path;
    DWORD n = GetFullPathNameW(path, LONG_PATH, full, nullptr);
    if (n > 0 && n < LONG_PATH) use = full;

    IInitializeWithFile* iwf = nullptr;
    if (SUCCEEDED(ph->QueryInterface(IID_IInitializeWithFile, (void**)&iwf)) && iwf) {
        HRESULT hr = iwf->Initialize(use, STGM_READ);
        iwf->Release();
        if (SUCCEEDED(hr)) return TRUE;
    }

    IInitializeWithItem* iwi = nullptr;
    if (SUCCEEDED(ph->QueryInterface(IID_IInitializeWithItem, (void**)&iwi)) && iwi) {
        IShellItem* psi = nullptr;
        if (SUCCEEDED(SHCreateItemFromParsingName(use, nullptr, IID_PPV_ARGS(&psi))) && psi) {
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
        if (SUCCEEDED(SHCreateStreamOnFileEx(use, STGM_READ | STGM_SHARE_DENY_NONE,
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
    HstSetState(HST_IDLE);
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
    HstSetState(HST_STARTING);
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

        g_host = CreateHost(j->parent, &area);
        if (!g_host) break;
        /* Office/PDF handlers often refuse to paint into a hidden child; show
           the host before DoPreview. UI still gates acceptance via READY gen. */
        ShowWindow(g_host, SW_SHOWNOACTIVATE);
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
        hr = ph->SetWindow(g_host, &site);
        if (SUCCEEDED(hr)) hr = ph->SetRect(&site);
        if (SUCCEEDED(hr)) hr = ph->DoPreview();
        if (FAILED(hr)) {
            ph->Unload();
            ph->Release();
            break;
        }

        g_handler = ph;
        /* Ensure visible even if the UI READY→PreviewShow path is delayed. */
        ShowWindow(g_host, SW_SHOWNOACTIVATE);
        UpdateWindow(g_host);
        HstSetState(HST_READY);
        if (viewer) PostMessageW(viewer, WM_HANDLER_READY, (WPARAM)j->gen, 0);
        HeapFree(GetProcessHeap(), 0, j);
        return;
    }
    HstTearDown(); /* failures must not leave a hidden child host window */
    HstSetState(HST_FAILED);
    if (viewer) PostMessageW(viewer, WM_HANDLER_FAILED, (WPARAM)j->gen, 0);
    HeapFree(GetProcessHeap(), 0, j);
}

static DWORD WINAPI HstThread(LPVOID param)
{
    HANDLE ready = (HANDLE)param;
    HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    InterlockedExchange(&g_hstCoInit, (LONG)co);
    MSG msg;
    PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE); /* create the queue */
    SetEvent(ready);
    if (FAILED(co)) {
        HstSetState(HST_FAILED);
        return 1;
    }

    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.hwnd) { DispatchMessageW(&msg); continue; }
        switch (msg.message) {
        case PVM_OPEN:   HstOpen((OpenJob*)msg.lParam); break;
        case PVM_RESIZE: HstResize((int)msg.wParam, (int)msg.lParam); break;
        case PVM_CLOSE:  HstClose(); break;
        case PVM_SHOW:
            if (g_host && IsWindow(g_host)) ShowWindow(g_host, SW_SHOWNOACTIVATE);
            break;
        case PVM_ZOOM: {
            if (!g_host || !g_handler) break;
            RECT r;
            if (!GetWindowRect(g_host, &r)) break;
            const POINT center = { (r.left + r.right) / 2, (r.top + r.bottom) / 2 };
            HWND target = g_host;
            for (;;) {
                POINT client = center;
                if (!ScreenToClient(target, &client)) break;
                HWND child = ChildWindowFromPointEx(target, client, CWP_SKIPINVISIBLE | CWP_SKIPDISABLED);
                if (!child || child == target) break;
                target = child;
            }
            PostMessageW(target, WM_MOUSEWHEEL,
                MAKEWPARAM(MK_CONTROL, msg.wParam ? WHEEL_DELTA : (WORD)-WHEEL_DELTA),
                MAKELPARAM(center.x, center.y));
            break;
        }
        }
    }

    HstClose();
    FactoryCacheClear(); /* release COM proxies and LockServer refs on their STA */
    if (SUCCEEDED(co)) CoUninitialize();
    /* Keep STOPPING until the UI observes the thread handle as signaled. This
       prevents a second STA being created while this one is still unwinding. */
    HstSetState(HST_STOPPING);
    return 0;
}

static BOOL HstEnsureThread() /* UI thread */
{
    if (g_hstThread) {
        const DWORD state = WaitForSingleObject(g_hstThread, 0);
        if (state == WAIT_TIMEOUT) return TRUE;
        /* A host thread that exited unexpectedly must not leak its handle. */
        CloseHandle(g_hstThread);
        g_hstThread = nullptr;
        g_hstTid = 0;
    }
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ready) return FALSE;
    InterlockedExchange(&g_hstCoInit, E_PENDING);
    HANDLE t = CreateThread(nullptr, 0, HstThread, ready, 0, &g_hstTid);
    if (!t) { CloseHandle(ready); return FALSE; }
    /* The worker creates its message queue and signals before it can process
       commands. Waiting for that signal prevents a lost first PostThreadMessage. */
    const DWORD wr = WaitForSingleObject(ready, INFINITE);
    CloseHandle(ready);
    if (wr != WAIT_OBJECT_0) {
        PostThreadMessageW(g_hstTid, WM_QUIT, 0, 0);
        WaitForSingleObject(t, 2000);
        CloseHandle(t);
        g_hstTid = 0;
        return FALSE;
    }
    const HRESULT initHr = (HRESULT)InterlockedCompareExchange(&g_hstCoInit, 0, 0);
    if (FAILED(initHr)) {
        WaitForSingleObject(t, INFINITE); /* the thread exits immediately on COM failure */
        CloseHandle(t);
        g_hstTid = 0;
        return FALSE;
    }
    g_hstThread = t;
    return TRUE;
}

/* ---------- public API (UI thread) ---------- */

/* Async open: posts the job and returns at once — the placeholder thumbnail
   keeps painting while the host thread runs CreateInstance + Initialize +
   DoPreview. tag = viewer load generation (stale results are dropped). */
void PreviewStart(HWND parent, const WCHAR* path, const RECT* clientAboveBar, LONG tag)
{
    if (!parent || !path || !path[0] || !clientAboveBar) return;
    /* Recover if the STA host died while its state mirror still said READY. */
    if (g_hstThread) {
        if (WaitForSingleObject(g_hstThread, 0) == WAIT_OBJECT_0) {
            CloseHandle(g_hstThread);
            g_hstThread = nullptr;
            g_hstTid = 0;
            HstSetState(HST_IDLE);
        } else if (HstGetState() == HST_STOPPING) {
            return; /* old STA is still draining; never create a second owner */
        }
    }
    if (HstGetState() == HST_STOPPING) return;

    /* Same path+gen already STARTING/READY: skip (timer/ContentLoaded/WARM
       used to stack many OPEN messages and thrash the host). */
    static WCHAR s_lastPath[LONG_PATH];
    static LONG  s_lastGen = -1;
    const LONG st = HstGetState();
    if ((st == HST_STARTING || st == HST_READY) &&
        s_lastGen == tag && s_lastPath[0] && !_wcsicmp(s_lastPath, path))
        return;

    OpenJob* j = nullptr;
    if (wcslen(path) < LONG_PATH && HstEnsureThread())
        j = (OpenJob*)HeapAlloc(GetProcessHeap(), 0, sizeof(OpenJob));
    if (j) {
        j->parent = parent;
        j->gen = tag;
        j->area = *clientAboveBar;
        wcscpy_s(j->path, path);
        wcsncpy_s(s_lastPath, path, _TRUNCATE);
        s_lastGen = tag;
        HstSetState(HST_STARTING);
        if (PostThreadMessageW(g_hstTid, PVM_OPEN, 0, (LPARAM)j)) return;
        HeapFree(GetProcessHeap(), 0, j);
    }
    HstSetState(HST_FAILED);
    s_lastGen = -1;
    PostMessageW(parent, WM_HANDLER_FAILED, (WPARAM)tag, 0);
}

void PreviewStop()
{
    if (HstGetState() == HST_IDLE) return;
    HstSetState(HST_IDLE);
    if (g_hstThread && g_hstTid) PostThreadMessageW(g_hstTid, PVM_CLOSE, 0, 0);
}

void PreviewShutdown()
{
    HANDLE t = g_hstThread;
    if (!t) return;
    HstSetState(HST_STOPPING);
    if (g_hstTid) PostThreadMessageW(g_hstTid, WM_QUIT, 0, 0);
    const DWORD wait = WaitForSingleObject(t, 2000);
    if (wait == WAIT_OBJECT_0) {
        CloseHandle(t);
        g_hstThread = nullptr;
        g_hstTid = 0;
        HstSetState(HST_IDLE);
    }
    /* On timeout keep the handle and STOPPING state. A later PreviewStart can
       reap it after exit; never orphan a live STA or create a second owner. */
}

void PreviewResize(const RECT* clientAboveBar)
{
    if (!clientAboveBar) return;
    int w = clientAboveBar->right - clientAboveBar->left;
    int h = clientAboveBar->bottom - clientAboveBar->top;
    if (w < 1 || h < 1) return;
    /* FIFO behind any in-flight OPEN: applied right after it completes */
    if (g_hstThread && g_hstTid && HstGetState() != HST_IDLE)
        PostThreadMessageW(g_hstTid, PVM_RESIZE, (WPARAM)w, (LPARAM)h);
}

/* IPreviewHandler has no zoom method: send what the mouse would send. */
void PreviewZoom(int dir)
{
    if (g_hstThread && g_hstTid && HstGetState() == HST_READY)
        PostThreadMessageW(g_hstTid, PVM_ZOOM, (WPARAM)(dir > 0), 0);
}

BOOL PreviewActive()
{
    return HstGetState() == HST_READY;
}

BOOL PreviewStarting()
{
    return HstGetState() == HST_STARTING;
}

/* Show the rendered host window (viewer, on WM_HANDLER_READY). Safe across
   threads: the window lives on the host thread, ShowWindow just flips visibility. */
void PreviewShow()
{
    if (g_hstThread && g_hstTid && HstGetState() == HST_READY)
        PostThreadMessageW(g_hstTid, PVM_SHOW, 0, 0);
}
