/*
 * 4PeekHover.cpp — Explorer hover cards (kyosora/HoverPeek style)
 *
 * Hover a file in Explorer: after ~250 ms of stillness (100 ms poll, 8 px
 * jitter is free because we track the item, not the pixel) a non-activating
 * card appears next to the cursor: shell thumbnail + name, type/size, date,
 * folder. Dismissed by moving to another item, leaving Explorer, or a drag.
 * Everything here runs on its own STA thread, so a busy Explorer never stalls
 * the viewer. UI Automation finds the list item (walking up from the text/icon
 * child); the shell view of the active tab maps it to a real path. Hover + Space previews
 * that file even when it is not selected (HoverGetPath).
 */

#include "4Peek.h"
#include "4PeekDraw.h"
#include <exdisp.h>
#include <shobjidl.h>
#include <uiautomation.h>

#define HV_CLASS L"4PeekHoverCard"

struct HoverResult {
    LONG gen;
    int  stage;            /* 0 = instant placeholder, 1 = fresh thumbnail */
    Gdiplus::Bitmap* bmp;
    WCHAR path[LONG_PATH];
};

static HWND   g_hvCard = nullptr;
static HFONT  g_hvFontUi = nullptr;
static HFONT  g_hvFontDim = nullptr;
static HBRUSH g_hvBrushBg = nullptr;
static HBRUSH g_hvBrushBorder = nullptr;
static BackBuffer g_hvBack;
static ScaledBitmap g_hvScaled;
static BOOL   g_hvDark = -1;
static int    g_hvDpi = 96;

static WCHAR  g_hvItem[260] = {};      /* UIA item display name */
static HWND   g_hvRoot = nullptr;      /* Explorer window of that item */
static WCHAR  g_hvPath[LONG_PATH] = {};
static WCHAR  g_hvLine1[192], g_hvLine2[192]; /* type + size, date: read once, not per paint */
static Gdiplus::Bitmap* g_hvBmp = nullptr;
static volatile LONG g_hvGen = 0;
static inline LONG HvGeneration() { return InterlockedCompareExchange(&g_hvGen, 0, 0); }
static int    g_hvTicks = 0;

static HANDLE  g_hvThread = nullptr;
static DWORD   g_hvTid = 0;
static IUIAutomation* g_hvUia = nullptr;      /* cached for the thread's life */
static IShellWindows* g_hvShell = nullptr;

/* the only data shared with the UI thread: file shown on the card */
static SRWLOCK g_hvLock = SRWLOCK_INIT;
static WCHAR   g_hvShared[LONG_PATH] = {};

#define HVM_HIDE (WM_APP + 100)

static void HvPublish(const WCHAR* path)
{
    AcquireSRWLockExclusive(&g_hvLock);
    wcsncpy_s(g_hvShared, path, _TRUNCATE);
    ReleaseSRWLockExclusive(&g_hvLock);
}

/* ---------- diagnostics ---------- */

/* Off unless a file named 4Peek-hover.log sits next to the EXE. */
static WCHAR g_hvLogPath[MAX_PATH];

static void HvLogInit()
{
    if (!GetModuleFileNameW(nullptr, g_hvLogPath, MAX_PATH)
        || !PathRemoveFileSpecW(g_hvLogPath)
        || !PathAppendW(g_hvLogPath, L"4Peek-hover.log")
        || !PathFileExistsW(g_hvLogPath))
        g_hvLogPath[0] = 0;
}

static void HvLog(const WCHAR* fmt, ...)
{
    if (!g_hvLogPath[0]) return;
    FILE* f = nullptr;
    if (_wfopen_s(&f, g_hvLogPath, L"a, ccs=UTF-8") || !f) return;
    va_list ap;
    va_start(ap, fmt);
    vfwprintf(f, fmt, ap);
    va_end(ap);
    fputwc(L'\n', f);
    fclose(f);
}

/* ---------- chrome bits ---------- */

static int HvDpi()
{
    HDC dc = GetDC(nullptr);
    if (!dc) return 96;
    const int dpi = GetDeviceCaps(dc, LOGPIXELSY);
    ReleaseDC(nullptr, dc);
    return dpi > 0 ? dpi : 96;
}

static void HvFreeGdi()
{
    g_hvBack.Free();
    g_hvScaled.Drop();
    if (g_hvFontUi)      { DeleteObject(g_hvFontUi);      g_hvFontUi = nullptr; }
    if (g_hvFontDim)     { DeleteObject(g_hvFontDim);     g_hvFontDim = nullptr; }
    if (g_hvBrushBg)     { DeleteObject(g_hvBrushBg);     g_hvBrushBg = nullptr; }
    if (g_hvBrushBorder) { DeleteObject(g_hvBrushBorder); g_hvBrushBorder = nullptr; }
    g_hvDark = -1;
}

static void HvEnsureGdi()
{
    BOOL dark = ThemeDark() ? TRUE : FALSE;
    if (g_hvDark != dark) {
        HvFreeGdi();
        g_hvDark = dark;
    }
    const int dpi = HvDpi();
    if (g_hvDpi != dpi) {
        if (g_hvFontUi)  { DeleteObject(g_hvFontUi);  g_hvFontUi = nullptr; }
        if (g_hvFontDim) { DeleteObject(g_hvFontDim); g_hvFontDim = nullptr; }
        g_hvDpi = dpi;
    }
    if (!g_hvBrushBg)     g_hvBrushBg     = CreateSolidBrush(ThemeBg());
    if (!g_hvBrushBorder) g_hvBrushBorder = CreateSolidBrush(ThemeBorder());
    if (!g_hvFontUi)
        g_hvFontUi = CreateFontW(-MulDiv(14, g_hvDpi, 96), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0,
            DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    if (!g_hvFontDim)
        g_hvFontDim = CreateFontW(-MulDiv(12, g_hvDpi, 96), 0, 0, 0, FW_NORMAL, 0, 0, 0,
            DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
}

/* ---------- shell: view of the Explorer window ---------- */

static IFolderView2* HvViewFromDispatch(IDispatch* disp)
{
    IFolderView2* view = nullptr;
    IServiceProvider* sp = nullptr;
    if (SUCCEEDED(disp->QueryInterface(IID_IServiceProvider, (void**)&sp)) && sp) {
        IShellBrowser* sb = nullptr;
        if (SUCCEEDED(sp->QueryService(SID_STopLevelBrowser, IID_IShellBrowser, (void**)&sb)) && sb) {
            IShellView* psv = nullptr;
            if (SUCCEEDED(sb->QueryActiveShellView(&psv)) && psv) {
                psv->QueryInterface(IID_PPV_ARGS(&view));
                psv->Release();
            }
            sb->Release();
        }
        sp->Release();
    }
    return view;
}

static IFolderView2* HvViewOfWindow(HWND root)
{
    if (!g_hvShell && FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL,
                                              IID_IShellWindows, (void**)&g_hvShell)))
        return nullptr;
    if (!root || !IsWindow(root)) return nullptr;
    WCHAR cls[96] = {};
    if (!GetClassNameW(root, cls, (int)_countof(cls))) return nullptr;
    IFolderView2* view = nullptr;
    IDispatch* disp = nullptr;

    if (!wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW")) {
        VARIANT vEmpty;
        VariantInit(&vEmpty);
        long loc = 0;
        if (SUCCEEDED(g_hvShell->FindWindowSW(&vEmpty, &vEmpty, SWC_DESKTOP, &loc,
                                              SWFO_NEEDDISPATCH, &disp)) && disp) {
            view = HvViewFromDispatch(disp);
            disp->Release();
        }
        return view;
    }

    long count = 0;
    if (FAILED(g_hvShell->get_Count(&count))) { /* Explorer restarted: reconnect next tick */
        g_hvShell->Release();
        g_hvShell = nullptr;
        return nullptr;
    }
    HvLog(L"  shell windows: count=%ld", count);
    for (long i = 0; i < count && !view; ++i) {
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_I4; v.lVal = i;
        disp = nullptr;
        const HRESULT hrItem = g_hvShell->Item(v, &disp);
        if (FAILED(hrItem) || !disp) { HvLog(L"  item %ld: hr=0x%08lX", i, (unsigned long)hrItem); continue; }
        IWebBrowserApp* wba = nullptr;
        if (SUCCEEDED(disp->QueryInterface(IID_IWebBrowserApp, (void**)&wba)) && wba) {
            SHANDLE_PTR hp = 0;
            wba->get_HWND(&hp);
            wba->Release();
            HvLog(L"  shell window %ld: hwnd=0x%p root=0x%p active tab=%d",
                  i, (void*)(HWND)hp, (void*)root, IsActiveTab(disp, root));
            if ((HWND)hp == root && IsActiveTab(disp, root))
                view = HvViewFromDispatch(disp);
        }
        disp->Release();
    }
    return view;
}

/* Without the shell view: the visible tab's caption is the folder path when
   Explorer shows full paths. A hidden extension must match a single file. */
static BOOL HvPathFromTab(HWND root, const WCHAR* name, WCHAR* out, size_t cch)
{
    HWND tab = FindWindowExW(root, nullptr, L"ShellTabWindowClass", nullptr);
    static WCHAR dir[LONG_PATH], found[LONG_PATH]; /* hover thread only */
    if (!GetWindowTextW(tab ? tab : root, dir, LONG_PATH) || PathIsRelativeW(dir)
        || !PathIsDirectoryW(dir))
        return FALSE;
    const WCHAR* sep = dir[wcslen(dir) - 1] == L'\\' ? L"" : L"\\";
    if (_snwprintf_s(out, cch, _TRUNCATE, L"%ls%ls%ls", dir, sep, name) < 0) return FALSE;
    if (PathFileExistsW(out)) return TRUE;
    if (_snwprintf_s(found, LONG_PATH, _TRUNCATE, L"%ls.*", out) < 0) return FALSE;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(found, &fd);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    const BOOL many = FindNextFileW(h, &fd);
    FindClose(h);
    if (many) return FALSE;
    h = FindFirstFileW(found, &fd);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    FindClose(h);
    return _snwprintf_s(out, cch, _TRUNCATE, L"%ls%ls%ls", dir, sep, fd.cFileName) >= 0;
}

/* The display name may hide the extension, so never build folder + name.
   `index` (Explorer's AutomationId) is tried first and verified; else scan. */
static BOOL HvResolve(HWND root, const WCHAR* name, int index, WCHAR* out, size_t cch)
{
    if (!out || cch == 0) return FALSE;
    out[0] = 0;
    IFolderView2* view = HvViewOfWindow(root);
    BOOL ok = FALSE;
    if (view) {
        ok = ViewFindItem(view, name, index, out, cch);
        view->Release();
    }
    /* second chance: looser window matching (never used for the desktop) */
    return ok || ResolveExplorerItemPath(root, name, index, out, cch)
        || HvPathFromTab(root, name, out, cch);
}

/* ---------- item under the cursor (UI Automation) ---------- */


/* Name and view index of a list row. In Details the name has its own cell
   (System.ItemNameDisplay): read it, so no other column can leak into it. */
static BOOL HvRowName(IUIAutomationElement* row, WCHAR* item, size_t icch, int* index)
{
    BOOL ok = FALSE;
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_BSTR;
    v.bstrVal = SysAllocString(L"System.ItemNameDisplay");
    IUIAutomationCondition* cond = nullptr;
    if (v.bstrVal && SUCCEEDED(g_hvUia->CreatePropertyCondition(UIA_AutomationIdPropertyId, v, &cond)) && cond) {
        IUIAutomationElement* cell = nullptr;
        if (SUCCEEDED(row->FindFirst(TreeScope_Children, cond, &cell)) && cell) {
            VARIANT val;
            VariantInit(&val);
            if (SUCCEEDED(cell->GetCurrentPropertyValue(UIA_ValueValuePropertyId, &val))
                && val.vt == VT_BSTR && val.bstrVal && val.bstrVal[0])
                ok = wcsncpy_s(item, icch, val.bstrVal, _TRUNCATE) == 0;
            VariantClear(&val);
            cell->Release();
        }
        cond->Release();
    }
    VariantClear(&v);
    if (!ok) { /* tiles, icons, list: the row's own name */
        BSTR name = nullptr;
        if (SUCCEEDED(row->get_CurrentName(&name)) && name && name[0])
            ok = wcsncpy_s(item, icch, name, _TRUNCATE) == 0;
        SysFreeString(name);
    }
    BSTR aid = nullptr;
    if (ok && SUCCEEDED(row->get_CurrentAutomationId(&aid)) && aid && aid[0] >= L'0' && aid[0] <= L'9')
        *index = _wtoi(aid);
    SysFreeString(aid);
    return ok;
}

/* Details: the hit can be the list (or a group) itself, between cells.
   Find the row whose rectangle holds the point. */
static BOOL HvRowAt(IUIAutomationElement* list, POINT pt, WCHAR* item, size_t icch, int* index)
{
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_I4;
    v.lVal = UIA_ListItemControlTypeId;
    IUIAutomationCondition* cond = nullptr;
    if (FAILED(g_hvUia->CreatePropertyCondition(UIA_ControlTypePropertyId, v, &cond)) || !cond)
        return FALSE;
    BOOL ok = FALSE;
    IUIAutomationElementArray* rows = nullptr;
    if (SUCCEEDED(list->FindAll(TreeScope_Children, cond, &rows)) && rows) {
        int n = 0;
        rows->get_Length(&n);
        for (int i = 0; i < n && !ok; ++i) {
            IUIAutomationElement* row = nullptr;
            if (FAILED(rows->GetElement(i, &row)) || !row) continue;
            RECT rc = {};
            if (SUCCEEDED(row->get_CurrentBoundingRectangle(&rc)) && PtInRect(&rc, pt))
                ok = HvRowName(row, item, icch, index);
            row->Release();
        }
        rows->Release();
    }
    cond->Release();
    return ok;
}

static BOOL HvItemAtUia(POINT pt, WCHAR* item, size_t icch, int* index)
{
    if (!g_hvUia && FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                            IID_IUIAutomation, (void**)&g_hvUia)))
        return FALSE;
    IUIAutomationElement* el = nullptr;
    if (FAILED(g_hvUia->ElementFromPoint(pt, &el)) || !el) return FALSE;

    IUIAutomationTreeWalker* walker = nullptr;
    /* Raw walker sees more of the Details-view hierarchy than Control walker. */
    if (FAILED(g_hvUia->get_RawViewWalker(&walker)) || !walker)
        g_hvUia->get_ControlViewWalker(&walker);

    BOOL ok = FALSE;
    /* the hit is usually the text, icon or column cell inside the row */
    for (int depth = 0; el && depth < 8 && !ok; ++depth) {
        CONTROLTYPEID type = 0;
        el->get_CurrentControlType(&type);
        if (g_hvLogPath[0]) {
            BSTR n = nullptr, c = nullptr, a = nullptr;
            el->get_CurrentName(&n);
            el->get_CurrentClassName(&c);
            el->get_CurrentAutomationId(&a);
            HvLog(L"  uia %d: type=%d class=%ls id=%ls name=%ls", depth, (int)type,
                  c ? c : L"", a ? a : L"", n ? n : L"");
            SysFreeString(n); SysFreeString(c); SysFreeString(a);
        }
        if (type == UIA_ListItemControlTypeId || type == UIA_DataItemControlTypeId) {
            ok = HvRowName(el, item, icch, index);
            break;
        }
        if (type == UIA_TreeItemControlTypeId || type == UIA_WindowControlTypeId)
            break; /* navigation pane / top level: not a file in the view */
        if (type == UIA_ListControlTypeId || type == UIA_GroupControlTypeId)
            ok = HvRowAt(el, pt, item, icch, index);

        IUIAutomationElement* parent = nullptr;
        if (walker) walker->GetParentElement(el, &parent);
        el->Release();
        el = parent;
    }
    if (el) el->Release();
    if (walker) walker->Release();
    return ok && item[0];
}

static BOOL HvItemAt(POINT pt, WCHAR* item, size_t icch, int* index)
{
    if (!item || icch == 0 || !index) return FALSE;
    item[0] = 0;
    *index = -1;
    /* UIA covers every view, desktop included. No LVM_* messages: their
       pointers are not marshalled into explorer.exe. */
    return HvItemAtUia(pt, item, icch, index);
}

/* ---------- thumbnail worker ---------- */

/* Two-stage load — the same icon-first order the viewer enforces for PDF/
   Office since the handler round. Stage 0: Explorer's CACHED thumbnail
   (~0 ms); on a miss the ICON-ONLY request answers at once and NEVER invokes
   the thumbnail provider, so the card paints immediately instead of showing
   "…" for the seconds an Adobe/Office provider can spend parsing an
   uncached document. Stage 1: the real 320 px thumbnail (the slow provider
   run) as its own job, so it can never delay the stage-0 result; adopted
   only while the same card is still up (gen unchanged). */
static DWORD WINAPI HvWorker(LPVOID param)
{
    HoverResult* r = (HoverResult*)param;
    HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const LONG gen0 = r->gen;
    BOOL fresh = FALSE; /* cache miss: the fresh-thumbnail job is still pending */

    if (SUCCEEDED(co) && gen0 == HvGeneration()) {
        if (r->stage == 0) {
            LoadShellThumbnail(r->path, &r->bmp, 320, TRUE, TRUE);
            if (r->bmp && !(r->bmp->GetWidth() < 256 && r->bmp->GetHeight() < 256)) {
                /* good cached thumbnail — first paint is ready */
            } else {
                delete r->bmp; r->bmp = nullptr;
                LoadShellThumbnail(r->path, &r->bmp, 320, FALSE, FALSE, TRUE);
                fresh = TRUE;
            }
        } else { /* stage 1: the fresh thumbnail (provider run possible) */
            LoadShellThumbnail(r->path, &r->bmp, 320);
        }
    }

    /* Keep a private path copy: a successful PostMessage transfers r to the
       UI thread, while a failed/no-result path frees it. Never touch r after
       either ownership transfer. */
    WCHAR nextPath[LONG_PATH] = {};
    if (fresh) wcsncpy_s(nextPath, r->path, _TRUNCATE);
    HWND card = g_hvCard;
    BOOL transferred = FALSE;
    if (card && r->bmp)
        transferred = PostMessageW(card, WM_HOVER_READY, 0, (LPARAM)r);
    if (!transferred) {
        delete r->bmp;
        HeapFree(GetProcessHeap(), 0, r);
    }

    /* The slower provider-backed thumbnail is independent of the first paint. */
    if (fresh && nextPath[0] && gen0 == HvGeneration()) {
        HoverResult* u = (HoverResult*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                                 sizeof(HoverResult));
        if (u) {
            u->gen = gen0;
            u->stage = 1;
            wcscpy_s(u->path, nextPath);
            if (!QueueUserWorkItem(HvWorker, u, WT_EXECUTEDEFAULT))
                HvWorker(u); /* still on a worker thread, never the UI thread */
        }
    }

    if (SUCCEEDED(co)) CoUninitialize();
    return 0;
}

/* ---------- card window ---------- */

static void HvPaint(HWND hwnd)
{
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd, &ps);
    HvEnsureGdi();
    if (!g_hvBrushBg || !g_hvBrushBorder || !g_hvFontUi || !g_hvFontDim) {
        EndPaint(hwnd, &ps);
        return;
    }
    RECT rc; GetClientRect(hwnd, &rc);
    if (rc.right <= 0 || rc.bottom <= 0) { EndPaint(hwnd, &ps); return; }

    HDC mem = g_hvBack.Ensure(hdc, rc.right, rc.bottom);
    if (!mem) { EndPaint(hwnd, &ps); return; } /* GDI exhausted */
    FillRect(mem, &rc, g_hvBrushBg);
    SetBkMode(mem, TRANSPARENT);

    const int m = MulDiv(10, g_hvDpi, 96);
    const int thumbH = MulDiv(132, g_hvDpi, 96);
    RECT ta = { m, m, rc.right - m, m + thumbH };

    GdiplusEnsure();
    if (g_hvBmp) {
        g_hvScaled.DrawFit(mem, ta, g_hvBmp, true);
    } else {
        HFONT of = (HFONT)SelectObject(mem, g_hvFontDim);
        COLORREF oc = SetTextColor(mem, ThemeDim());
        DrawTextW(mem, L"\x2026", -1, &ta, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SetTextColor(mem, oc);
        SelectObject(mem, of);
    }
    FrameRect(mem, &ta, g_hvBrushBorder);

    int y = ta.bottom + MulDiv(6, g_hvDpi, 96);
    RECT nr = { m, y, rc.right - m, y + MulDiv(22, g_hvDpi, 96) };
    HFONT of = (HFONT)SelectObject(mem, g_hvFontUi);
    COLORREF oc = SetTextColor(mem, ThemeFg());
    DrawTextW(mem, PathFindFileNameW(g_hvPath), -1, &nr,
        DT_LEFT | DT_BOTTOM | DT_SINGLELINE | DT_END_ELLIPSIS);
    SelectObject(mem, g_hvFontDim);
    SetTextColor(mem, ThemeDim());

    y = nr.bottom + MulDiv(4, g_hvDpi, 96);
    RECT mr = { m, y, rc.right - m, y + MulDiv(18, g_hvDpi, 96) };
    DrawTextW(mem, g_hvLine1, -1, &mr, DT_LEFT | DT_BOTTOM | DT_SINGLELINE | DT_END_ELLIPSIS);

    y = mr.bottom + MulDiv(3, g_hvDpi, 96);
    RECT mr2 = { m, y, rc.right - m, y + MulDiv(18, g_hvDpi, 96) };
    DrawTextW(mem, g_hvLine2, -1, &mr2, DT_LEFT | DT_BOTTOM | DT_SINGLELINE | DT_END_ELLIPSIS);

    WCHAR dir[MAX_PATH];
    wcsncpy_s(dir, g_hvPath, _TRUNCATE);
    PathRemoveFileSpecW(dir);
    y = mr2.bottom + MulDiv(3, g_hvDpi, 96);
    RECT mr3 = { m, y, rc.right - m, y + MulDiv(18, g_hvDpi, 96) };
    DrawTextW(mem, dir, -1, &mr3, DT_LEFT | DT_BOTTOM | DT_SINGLELINE | DT_PATH_ELLIPSIS);

    RECT hr = { m, rc.bottom - MulDiv(20, g_hvDpi, 96), rc.right - m, rc.bottom - MulDiv(6, g_hvDpi, 96) };
    DrawTextW(mem, Tr(L"HoverHint"), -1, &hr,
        DT_RIGHT | DT_BOTTOM | DT_SINGLELINE | DT_END_ELLIPSIS);

    SetTextColor(mem, oc);
    SelectObject(mem, of);

    BitBlt(hdc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
    EndPaint(hwnd, &ps);
}

static LRESULT CALLBACK HvProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_PAINT: HvPaint(hwnd); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_HOVER_READY: {
        HoverResult* r = (HoverResult*)lp;
        if (r->gen == HvGeneration() && r->bmp) {
            g_hvScaled.Drop();
            delete g_hvBmp;
            g_hvBmp = r->bmp;
            InvalidateRect(hwnd, nullptr, FALSE);
        } else {
            delete r->bmp;
        }
        HeapFree(GetProcessHeap(), 0, r);
        return 0;
    }
    case WM_RBUTTONUP: PostThreadMessageW(g_hvTid, HVM_HIDE, 0, 0); return 0;
    case WM_DESTROY:
        g_hvScaled.Drop();
        delete g_hvBmp;
        g_hvBmp = nullptr;
        g_hvCard = nullptr;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void HvShow(int x, int y, const WCHAR* path)
{
    HvEnsureGdi(); /* sync DPI + theme before sizing the card */
    static BOOL registered = FALSE;
    if (!registered) {
        WNDCLASSEXW wc = { sizeof(wc) };
        wc.lpfnWndProc   = HvProc;
        wc.hInstance     = g_hInst;
        wc.lpszClassName = HV_CLASS;
        wc.hCursor       = LoadCursor(nullptr, IDC_ARROW);
        registered = RegisterClassExW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
        if (!registered) return;
    }
    if (!g_hvCard || !IsWindow(g_hvCard)) {
        g_hvCard = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            HV_CLASS, nullptr, WS_POPUP, 0, 0, 10, 10,
            nullptr, nullptr, g_hInst, nullptr);
        if (g_hvCard) {
            DWORD pref = 2; /* DWMWCP_ROUND — Win11 rounded corners */
            DwmSetWindowAttribute(g_hvCard, DWMWA_WINDOW_CORNER_PREFERENCE, &pref, sizeof(pref));
        }
    }
    if (!g_hvCard) return;

    InterlockedIncrement(&g_hvGen);
    g_hvScaled.Drop();
    delete g_hvBmp;
    g_hvBmp = nullptr;
    wcsncpy_s(g_hvPath, path, _TRUNCATE);
    WCHAR tyS[128] = L"?", szS[64] = L"?";
    GetTypeDescW(g_hvPath, tyS, 128);
    FileMeta fm;
    GetFileMeta(g_hvPath, &fm);
    g_hvLine2[0] = 0;
    if (fm.valid) {
        FormatSizeW(fm.size, szS, 64);
        FormatDateW(&fm.modified, g_hvLine2, 192);
    }
    swprintf_s(g_hvLine1, L"%s \x2022 %s", tyS, szS);
    HvPublish(g_hvPath);

    int w = MulDiv(300, g_hvDpi, 96), h = MulDiv(246, g_hvDpi, 96);
    SetWindowPos(g_hvCard, HWND_TOPMOST, x, y, w, h,
                 SWP_SHOWWINDOW | SWP_NOACTIVATE);

    HoverResult* j = (HoverResult*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(HoverResult));
    if (!j) return;
    j->gen = HvGeneration();
    wcsncpy_s(j->path, path, _TRUNCATE);
    if (!QueueUserWorkItem(HvWorker, j, WT_EXECUTEDEFAULT)) {
        /* Keep the Explorer poll responsive under thread-pool pressure. */
        HeapFree(GetProcessHeap(), 0, j);
    }
}

/* ---------- hover thread ---------- */

static void HvHideNow()
{
    g_hvTicks = 0;
    g_hvItem[0] = 0;
    g_hvRoot = nullptr;
    g_hvPath[0] = 0;
    HvPublish(L"");
    if (g_hvCard && IsWindowVisible(g_hvCard))
        ShowWindow(g_hvCard, SW_HIDE);
    g_hvScaled.Drop();
    delete g_hvBmp;
    g_hvBmp = nullptr;
    InterlockedIncrement(&g_hvGen);
}

static void HvPoll()
{
    if (g_hwndViewer && IsWindowVisible(g_hwndViewer)) { HvHideNow(); return; }
    if ((GetAsyncKeyState(VK_LBUTTON) | GetAsyncKeyState(VK_RBUTTON)) & 0x8000) { HvHideNow(); return; }

    POINT pt;
    if (!GetCursorPos(&pt)) return;
    HWND under = WindowFromPoint(pt);
    if (!under) { HvHideNow(); return; }
    if (under == g_hvCard) return; /* over our own card */

    WCHAR cls[96] = {};
    if (!GetClassNameW(under, cls, (int)_countof(cls))) { HvHideNow(); return; }
    /* Explorer's infotip (classic or XAML) over the item: keep what we have */
    if (!wcscmp(cls, L"tooltips_class32") || !wcscmp(cls, L"Xaml_WindowedPopupClass")) return;

    HWND root = GetAncestor(under, GA_ROOT);
    if (!root) { HvHideNow(); return; }
    cls[0] = 0;
    if (!GetClassNameW(root, cls, (int)_countof(cls))) { HvHideNow(); return; }
    if (wcscmp(cls, L"CabinetWClass") && wcscmp(cls, L"Progman") && wcscmp(cls, L"WorkerW")) {
        HvHideNow();
        return;
    }

    /* Explorer's own infotip is topmost too and appears after ours: stay above */
    if (g_hvCard && IsWindowVisible(g_hvCard))
        SetWindowPos(g_hvCard, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);

    /* still cursor: card already up, or nothing there -> skip the costly hit-test
       (recheck about once a second in case the view scrolled under it) */
    static POINT s_last = { -1, -1 };
    static int s_still = 0;
    const BOOL still = pt.x == s_last.x && pt.y == s_last.y;
    s_last = pt;
    s_still = still ? s_still + 1 : 0;
    if (still && (g_hvPath[0] || !g_hvItem[0] || g_hvTicks >= 3) && s_still % 10) return;

    WCHAR item[260] = {};
    int index = -1;
    const BOOL found = HvItemAt(pt, item, _countof(item), &index);
    HvLog(L"poll (%ld,%ld) under=0x%p root=%ls found=%d index=%d item=%ls",
          pt.x, pt.y, (void*)under, cls, found, index, item);
    if (!found) { HvHideNow(); return; }
    if (root != g_hvRoot || _wcsicmp(item, g_hvItem)) {
        /* another item: restart the dwell timer (hide first, it clears these) */
        HvHideNow();
        wcsncpy_s(g_hvItem, item, _TRUNCATE);
        g_hvRoot = root;
        g_hvTicks = 1;
        return;
    }
    if (g_hvPath[0]) return; /* already showing it */
    if (++g_hvTicks != 3) return; /* ~250 ms at 100 ms poll; one attempt per item */

    static WCHAR full[LONG_PATH]; /* hover thread only */
    const BOOL resolved = HvResolve(root, item, index, full, _countof(full));
    HvLog(L"resolve=%d path=%ls", resolved, resolved ? full : L"");
    if (!resolved) return;

    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { sizeof(mi) };
    if (!mon || !GetMonitorInfoW(mon, &mi)) return;
    HvEnsureGdi();
    int w = MulDiv(300, g_hvDpi, 96), h = MulDiv(246, g_hvDpi, 96);
    int x = pt.x + MulDiv(18, g_hvDpi, 96);
    int yy = pt.y + MulDiv(20, g_hvDpi, 96);
    if (x + w > mi.rcWork.right)  x = pt.x - w - MulDiv(18, g_hvDpi, 96);
    if (yy + h > mi.rcWork.bottom) yy = pt.y - h - MulDiv(12, g_hvDpi, 96);
    if (x < mi.rcWork.left)  x = mi.rcWork.left;
    if (yy < mi.rcWork.top)  yy = mi.rcWork.top;
    HvShow(x, yy, full);
}

static DWORD WINAPI HvThread(LPVOID ready)
{
    HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    MSG msg;
    PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE); /* create the queue */
    SetEvent((HANDLE)ready);
    HvLogInit();
    HvLog(L"--- 4Peek %ls hover, COM=0x%08lX", APP_VERSION, (unsigned long)co);
    HANDLE token = nullptr;
    TOKEN_ELEVATION el = {};
    DWORD got = 0;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        GetTokenInformation(token, TokenElevation, &el, sizeof(el), &got);
        CloseHandle(token);
    }
    HvLog(L"elevated=%lu", el.TokenIsElevated);
    if (FAILED(co)) return 1; /* COM is required by UIA and ShellWindows */
    const UINT_PTR timer = SetTimer(nullptr, 0, 100, nullptr);
    BOOL busy = FALSE; /* COM calls pump messages: never nest a poll */

    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!msg.hwnd && msg.message == HVM_HIDE) HvHideNow();
        else if (!msg.hwnd && msg.message == WM_TIMER) {
            if (!busy) { busy = TRUE; HvPoll(); busy = FALSE; }
        }
        else DispatchMessageW(&msg);
    }

    KillTimer(nullptr, timer);
    HvHideNow();
    if (g_hvCard) DestroyWindow(g_hvCard);
    g_hvCard = nullptr;
    HvFreeGdi();
    if (g_hvShell) { g_hvShell->Release(); g_hvShell = nullptr; }
    if (g_hvUia) { g_hvUia->Release(); g_hvUia = nullptr; }
    if (SUCCEEDED(co)) CoUninitialize();
    return 0;
}

/* ---------- public API (UI thread) ---------- */

void HoverHide()
{
    HvPublish(L""); /* Space right after this must not pick the old card */
    if (g_hvThread) PostThreadMessageW(g_hvTid, HVM_HIDE, 0, 0);
}

void HoverDestroy()
{
    if (!g_hvThread) return;
    PostThreadMessageW(g_hvTid, WM_QUIT, 0, 0);
    if (WaitForSingleObject(g_hvThread, 3000) == WAIT_OBJECT_0) {
        CloseHandle(g_hvThread);
        g_hvThread = nullptr;
        g_hvTid = 0;
    }
    /* On timeout keep the handle: HoverSetEnabled can reap it once the COM
       call returns, instead of orphaning a live thread. */
}

/* Pure thread toggle — settings belong to the caller (Options dialog).
   It used to also write g_settings.HoverCards, which forced the Options
   dialog to re-read the checkbox after every disable. */
void HoverSetEnabled(BOOL on)
{
    if (!on) { HoverDestroy(); return; }
    if (g_hvThread) {
        if (WaitForSingleObject(g_hvThread, 0) == WAIT_TIMEOUT) return;
        CloseHandle(g_hvThread);
        g_hvThread = nullptr;
        g_hvTid = 0;
    }
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ready) return;
    g_hvThread = CreateThread(nullptr, 0, HvThread, ready, 0, &g_hvTid);
    if (g_hvThread) {
        WaitForSingleObject(ready, INFINITE);
        CloseHandle(ready);
        if (WaitForSingleObject(g_hvThread, 0) == WAIT_OBJECT_0) {
            CloseHandle(g_hvThread);
            g_hvThread = nullptr;
            g_hvTid = 0;
        }
    } else {
        CloseHandle(ready);
    }
}

BOOL HoverGetPath(WCHAR* out, size_t cch)
{
    if (!out || cch == 0) return FALSE;
    AcquireSRWLockShared(&g_hvLock);
    BOOL ok = g_hvShared[0] != 0;
    if (ok && wcsncpy_s(out, cch, g_hvShared, _TRUNCATE) != 0) {
        out[0] = 0;
        ok = FALSE;
    }
    ReleaseSRWLockShared(&g_hvLock);
    return ok;
}
