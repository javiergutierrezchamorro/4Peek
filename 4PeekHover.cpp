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
static int    g_hvDark = -1; /* tri-state: -1 unknown, 0 light, 1 dark */
static int    g_hvDpi = 96;

static WCHAR  g_hvItem[260] = {};      /* UIA item display name */
static RECT   g_hvRowRect = {};        /* bounding rect of that row (UIA skip) */
static WCHAR  g_hvAlt[260] = {};       /* second candidate name (first text cell) */
static WCHAR  g_hvHint[LONG_PATH] = {};/* path-like column text */
static int    g_hvIndex = -1;
static HWND   g_hvRoot = nullptr;      /* Explorer window of that item */
static WCHAR  g_hvPath[LONG_PATH] = {};
static WCHAR  g_hvLine1[192], g_hvLine2[192]; /* type + size, date: read once, not per paint */
static Gdiplus::Bitmap* g_hvBmp = nullptr;
static volatile LONG g_hvGen = 0;
static inline LONG HvGeneration() { return InterlockedCompareExchange(&g_hvGen, 0, 0); }
static int    g_hvTicks = 0;

static HANDLE  g_hvThread = nullptr;
static HANDLE  g_hvRetired = nullptr; /* thread still draining its last COM call */
static DWORD   g_hvTid = 0;
static HANDLE  g_hvWork = nullptr;    /* thumbnail STA thread, COM up once */
static HANDLE  g_hvWorkRetired = nullptr;
static DWORD   g_hvWorkTid = 0;
static UINT_PTR g_hvTimer = 0;
static UINT    g_hvPeriod = 100; /* adaptive: 100 ms busy, 250 ms idle */
static IUIAutomation* g_hvUia = nullptr;      /* cached for the thread's life */
static IShellWindows* g_hvShell = nullptr;

/* the only data shared with the UI thread: file shown on the card */
static SRWLOCK g_hvLock = SRWLOCK_INIT;
static WCHAR   g_hvShared[LONG_PATH] = {};

#define HVM_HIDE  (WM_APP + 100)
#define HVM_WORK  (WM_APP + 101) /* hover thumbnail job (lp = HoverResult*) */

static void HvQueueWork(HoverResult* r); /* persistent thumbnail STA (below) */

static void HvPublish(const WCHAR* path)
{
    AcquireSRWLockExclusive(&g_hvLock);
    wcsncpy_s(g_hvShared, path, _TRUNCATE);
    ReleaseSRWLockExclusive(&g_hvLock);
}

/* ---------- chrome bits ---------- */

static int HvDpi()
{
    /* per-paint GetDC + GetDeviceCaps + ReleaseDC was two GDI round trips
       on every poll and paint. GetDpiForSystem is resolved at runtime like
       DpiOfWindow does for GetDpiForWindow: a static import would keep the
       EXE from loading where user32 lacks the export. */
    typedef UINT (WINAPI *PFN_GetDpiForSystem)();
    static PFN_GetDpiForSystem pGet = []() -> PFN_GetDpiForSystem {
        HMODULE u = GetModuleHandleW(L"user32.dll");
        return u ? (PFN_GetDpiForSystem)(void*)GetProcAddress(u, "GetDpiForSystem")
                 : nullptr;
    }();
    if (pGet) {
        const UINT d = pGet();
        if (d) return (int)d;
    }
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
    for (long i = 0; i < count && !view; ++i) {
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_I4; v.lVal = i;
        disp = nullptr;
        const HRESULT hrItem = g_hvShell->Item(v, &disp);
        if (FAILED(hrItem) || !disp) continue;
        IWebBrowserApp* wba = nullptr;
        if (SUCCEEDED(disp->QueryInterface(IID_IWebBrowserApp, (void**)&wba)) && wba) {
            SHANDLE_PTR hp = 0;
            wba->get_HWND(&hp);
            wba->Release();
            if ((HWND)(uintptr_t)hp == root && IsActiveTab(disp, root))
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
    WCHAR first[MAX_PATH];
    wcsncpy_s(first, fd.cFileName, _TRUNCATE); /* fd is reused by FindNextFileW */
    const BOOL many = FindNextFileW(h, &fd);
    FindClose(h);
    if (many) return FALSE;
    /* the first entry was already read: no second enumeration of name.* */
    return _snwprintf_s(out, cch, _TRUNCATE, L"%ls%ls%ls", dir, sep, first) >= 0;
}

/* ---------- other file managers (Everything, Opus, TC, ExtraWindows) ---------- */

/* Content/Tiles/Details builds concatenate the columns into the row name
   ("file.txt  12 KB  25/01/2025 10:00"): keep only the name part. */
static void HvTrimName(WCHAR* item)
{
    if (!item) return;
    for (size_t i = 0; item[i]; ++i) {
        if (item[i] == L'\t') { item[i] = 0; return; }
        if (item[i] == L' ' && item[i + 1] == L' ') { item[i] = 0; return; }
    }
}

/* A column text that is itself an absolute path (UNC or drive): the Everything
   / Opus Path column, or Explorer Details groups that expose the folder. */
static BOOL HvPathLikeText(const WCHAR* s)
{
    if (!s || !s[0]) return FALSE;
    if (s[0] == L'\\' && s[1] == L'\\') return TRUE;                    /* UNC */
    return ((s[0] >= L'A' && s[0] <= L'Z') || (s[0] >= L'a' && s[0] <= L'z'))
        && s[1] == L':' && s[2] == L'\\';                               /* drive */
}

/* dir + display name, accepting a unique "name.*" match for hidden extensions */
static BOOL HvJoinDir(const WCHAR* dir, const WCHAR* name, WCHAR* out, size_t cch)
{
    if (!dir || !dir[0] || !name || !name[0]) return FALSE;
    static WCHAR pat[LONG_PATH + 4]; /* hover thread only */
    const WCHAR* sep = dir[wcslen(dir) - 1] == L'\\' ? L"" : L"\\";
    if (_snwprintf_s(out, cch, _TRUNCATE, L"%ls%ls%ls", dir, sep, name) < 0) return FALSE;
    if (PathFileExistsW(out)) return TRUE;
    if (_snwprintf_s(pat, _countof(pat), _TRUNCATE, L"%ls%ls%ls.*", dir, sep, name) < 0) return FALSE;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    WCHAR first[MAX_PATH];
    wcsncpy_s(first, fd.cFileName, _TRUNCATE); /* fd is reused by FindNextFileW */
    const BOOL many = FindNextFileW(h, &fd);
    FindClose(h);
    if (many) return FALSE;
    return _snwprintf_s(out, cch, _TRUNCATE, L"%ls%ls%ls", dir, sep, first) >= 0;
}

/* Folders seen recently per root window: after one row resolves (Path column,
   title), the neighbours resolve from the same folder without any of that. */
static struct { HWND root; DWORD pid; WCHAR dir[LONG_PATH]; } g_hvDirs[4] = {};
static int g_hvDirsN = 0;

/* the active IFolderView2 of the root we are hovering (hover thread only) */
static struct { HWND root; IFolderView2* view; } g_hvViewCache = {};

/* a closed window must not hand its folder to an HWND reused by another app */
static void HvPruneDirs()
{
    for (int i = 0; i < g_hvDirsN;) {
        const HWND w = g_hvDirs[i].root;
        DWORD wp = 0;
        GetWindowThreadProcessId(w, &wp);
        if (!w || !IsWindow(w) || (wp && wp != g_hvDirs[i].pid)) {
            g_hvDirs[i] = g_hvDirs[--g_hvDirsN];
            continue;
        }
        ++i;
    }
}

static const WCHAR* HvRememberedDir(HWND root)
{
    for (int i = 0; i < g_hvDirsN; ++i)
        if (g_hvDirs[i].root == root) return g_hvDirs[i].dir;
    return nullptr;
}

static void HvRememberDir(HWND root, const WCHAR* file)
{
    WCHAR dir[LONG_PATH];
    wcsncpy_s(dir, file, _TRUNCATE);
    PathRemoveFileSpecW(dir);
    if (!dir[0] || !PathIsDirectoryW(dir)) return;
    DWORD pid = 0;
    GetWindowThreadProcessId(root, &pid);
    int slot = -1;
    for (int i = 0; i < g_hvDirsN; ++i)
        if (g_hvDirs[i].root == root) { slot = i; break; }
    if (slot < 0 && g_hvDirsN < (int)_countof(g_hvDirs)) slot = g_hvDirsN++;
    if (slot < 0) { /* full: reuse the first slot that is free or foreign */
        slot = 0;
        for (int i = 1; i < (int)_countof(g_hvDirs); ++i)
            if (!g_hvDirs[i].dir[0] || !IsWindow(g_hvDirs[i].root)) { slot = i; break; }
    }
    g_hvDirs[slot].root = root;
    g_hvDirs[slot].pid = pid;
    wcsncpy_s(g_hvDirs[slot].dir, dir, _TRUNCATE);
}

/* "C:\dir - Directory Opus 12" / "path - Q-Dir": the first directory-looking
   token that survives as a real folder wins. */
static BOOL HvDirFromTitle(HWND root, WCHAR* out, size_t cch)
{
    WCHAR title[1024];
    if (!root || !GetWindowTextW(root, title, (int)_countof(title))) return FALSE;
    for (size_t i = 0; title[i + 2]; ++i) {
        const BOOL drive = ((title[i] >= L'A' && title[i] <= L'Z')
                            || (title[i] >= L'a' && title[i] <= L'z'))
            && title[i + 1] == L':' && title[i + 2] == L'\\';
        const BOOL unc = title[i] == L'\\' && title[i + 1] == L'\\';
        if (!drive && !unc) continue;
        size_t e = i;
        while (title[e] && !(title[e] == L' ' && title[e + 1] == L'-' && title[e + 2] == L' ')) ++e;
        size_t len = e - i;
        while (len && title[i + len - 1] == L' ') --len;
        if (!len || len >= cch) continue;
        memcpy(out, title + i, len * sizeof(WCHAR));
        out[len] = 0;
        if (PathIsDirectoryW(out)) return TRUE;
    }
    return FALSE;
}

/* No IShellFolderView here. Sources, in order: a path-like column text (the
   Everything/Opus Path column), the folder of the last resolved row in this
   window, and a directory parsed out of the window title. */
static BOOL HvResolveAlt(HWND root, const WCHAR* name, const WCHAR* hint,
                         WCHAR* out, size_t cch)
{
    static WCHAR dir[LONG_PATH]; /* hover thread only */
    if (hint && HvPathLikeText(hint)) {
        if (PathIsDirectoryW(hint)) {
            if (HvJoinDir(hint, name, out, cch)) return TRUE;
        } else if (PathFileExistsW(hint) && wcsncpy_s(out, cch, hint, _TRUNCATE) == 0) {
            HvRememberDir(root, out);
            return TRUE;
        }
    }
    if (const WCHAR* seen = HvRememberedDir(root))
        if (HvJoinDir(seen, name, out, cch)) { HvRememberDir(root, out); return TRUE; }
    if (HvDirFromTitle(root, dir, LONG_PATH) && HvJoinDir(dir, name, out, cch)) {
        HvRememberDir(root, out);
        return TRUE;
    }
    return FALSE;
}

/* The display name may hide the extension, so never build folder + name.
   `index` (Explorer's AutomationId) is tried first and verified; else scan. */
static BOOL HvResolve(HWND root, const WCHAR* name, int index, const WCHAR* hint,
                      WCHAR* out, size_t cch)
{
    if (!out || cch == 0) return FALSE;
    out[0] = 0;
    WCHAR cls[96] = {};
    GetClassNameW(root, cls, (int)_countof(cls));
    const BOOL shell = !wcscmp(cls, L"CabinetWClass") || !wcscmp(cls, L"ExploreWClass")
        || !wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW");
    if (!shell)
        return HvResolveAlt(root, name, hint, out, cch);

    /* the active view of a root is stable while we hover it: HvViewOfWindow
       walks every open Explorer window per resolve (10+ cross-process calls),
       so keep it until the item is no longer found there or the card hides */
    IFolderView2* view = nullptr;
    if (g_hvViewCache.root == root && g_hvViewCache.view && IsWindow(root)) {
        view = g_hvViewCache.view;
    } else {
        if (g_hvViewCache.view) {
            g_hvViewCache.view->Release();
            g_hvViewCache.view = nullptr;
            g_hvViewCache.root = nullptr;
        }
        view = HvViewOfWindow(root);
        if (view) { g_hvViewCache.root = root; g_hvViewCache.view = view; }
    }
    BOOL ok = FALSE;
    if (view) {
        ok = ViewFindItem(view, name, index, out, cch);
        if (!ok) { /* item gone or the tab navigated: next resolve re-acquires */
            view->Release();
            g_hvViewCache.view = nullptr;
            g_hvViewCache.root = nullptr;
        }
    }
    /* second chance: looser window matching (never used for the desktop).
       Only when no view was in hand: a miss on the very view we resolved
       through cannot be fixed by re-enumerating the same windows. */
    if (!ok && !view) ok = ResolveExplorerItemPath(root, name, index, out, cch);
    return ok || HvPathFromTab(root, name, out, cch);
}

/* ---------- item under the cursor (UI Automation) ---------- */

/* Every get_Current call on a remote element is one cross-process call into
   explorer.exe; a hover walk used to pay 20-60 of them serialized. One cache
   request (the five properties a walk reads) turns each Find or parent step
   into a single marshalled batch, and every reader falls back to the Current
   call when the element did not carry the property. The conditions and the
   request live for the whole thread; they used to be rebuilt per walk. */
static IUIAutomationCacheRequest* g_hvCacheReq = nullptr;
static IUIAutomationCondition* g_hvCondName = nullptr; /* AutomationId = System.ItemNameDisplay */
static IUIAutomationCondition* g_hvCondText = nullptr; /* ControlType = Text */
static IUIAutomationCondition* g_hvCondRow = nullptr;  /* ListItem | DataItem | Custom */
static IUIAutomationTreeWalker* g_hvWalker = nullptr;  /* raw walker, thread lifetime */

static void HvUiaFreeShared()
{
    if (g_hvWalker)    { g_hvWalker->Release();    g_hvWalker = nullptr; }
    if (g_hvCondRow)   { g_hvCondRow->Release();   g_hvCondRow = nullptr; }
    if (g_hvCondText)  { g_hvCondText->Release();  g_hvCondText = nullptr; }
    if (g_hvCondName)  { g_hvCondName->Release();  g_hvCondName = nullptr; }
    if (g_hvCacheReq)  { g_hvCacheReq->Release();  g_hvCacheReq = nullptr; }
}

static BOOL HvUiaEnsureShared()
{
    if (g_hvCacheReq && g_hvCondName && g_hvCondText && g_hvCondRow) return TRUE;
    if (!g_hvUia) return FALSE;
    HvUiaFreeShared();
    if (FAILED(g_hvUia->CreateCacheRequest(&g_hvCacheReq)) || !g_hvCacheReq) return FALSE;
    static const PROPERTYID props[] = {
        UIA_NamePropertyId, UIA_ControlTypePropertyId, UIA_AutomationIdPropertyId,
        UIA_BoundingRectanglePropertyId, UIA_ValueValuePropertyId,
        UIA_NativeWindowHandlePropertyId
    };
    for (const PROPERTYID p : props)
        if (FAILED(g_hvCacheReq->AddProperty(p))) { HvUiaFreeShared(); return FALSE; }
    g_hvCacheReq->put_TreeScope(TreeScope_Element);
    {
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_BSTR;
        v.bstrVal = SysAllocString(L"System.ItemNameDisplay");
        if (v.bstrVal) g_hvUia->CreatePropertyCondition(UIA_AutomationIdPropertyId, v, &g_hvCondName);
        VariantClear(&v);
    }
    {
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_I4;
        v.lVal = UIA_TextControlTypeId;
        g_hvUia->CreatePropertyCondition(UIA_ControlTypePropertyId, v, &g_hvCondText);
    }
    {
        IUIAutomationCondition* a = nullptr;
        IUIAutomationCondition* b = nullptr;
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_I4;
        v.lVal = UIA_ListItemControlTypeId;
        g_hvUia->CreatePropertyCondition(UIA_ControlTypePropertyId, v, &a);
        v.lVal = UIA_DataItemControlTypeId;
        g_hvUia->CreatePropertyCondition(UIA_ControlTypePropertyId, v, &b);
        if (a && b) g_hvUia->CreateOrCondition(a, b, &g_hvCondRow);
        if (g_hvCondRow) {
            IUIAutomationCondition* c = nullptr;
            v.lVal = UIA_CustomControlTypeId;
            g_hvUia->CreatePropertyCondition(UIA_ControlTypePropertyId, v, &c);
            if (c) {
                IUIAutomationCondition* wide = nullptr;
                if (SUCCEEDED(g_hvUia->CreateOrCondition(g_hvCondRow, c, &wide)) && wide) {
                    g_hvCondRow->Release(); /* wide holds its own references */
                    g_hvCondRow = wide;
                }
                c->Release();
            }
        } else if (a && b) { /* no OR: fall back to ListItem only */
            g_hvCondRow = a; a = nullptr; /* ownership moved; b released below */
        }
        if (a) a->Release();
        if (b) b->Release();
    }
    return g_hvCacheReq && g_hvCondName && g_hvCondText && g_hvCondRow;
}

static CONTROLTYPEID HvElType(IUIAutomationElement* el)
{
    CONTROLTYPEID t = 0;
    if (FAILED(el->get_CachedControlType(&t)) || !t)
        el->get_CurrentControlType(&t);
    return t;
}

static BOOL HvElName(IUIAutomationElement* el, BSTR* out)
{
    if (SUCCEEDED(el->get_CachedName(out)) && *out && *out[0]) return TRUE;
    return SUCCEEDED(el->get_CurrentName(out)) && *out && *out[0];
}

static BOOL HvElAid(IUIAutomationElement* el, BSTR* out)
{
    if (SUCCEEDED(el->get_CachedAutomationId(out)) && *out && *out[0]) return TRUE;
    return SUCCEEDED(el->get_CurrentAutomationId(out)) && *out && *out[0];
}

static BOOL HvElRect(IUIAutomationElement* el, RECT* rc)
{
    if (SUCCEEDED(el->get_CachedBoundingRectangle(rc))
        && rc->right > rc->left && rc->bottom > rc->top) return TRUE;
    return SUCCEEDED(el->get_CurrentBoundingRectangle(rc))
        && rc->right > rc->left && rc->bottom > rc->top;
}

/* stable per-list key for the miss throttle, read from the cache when the
   element came through the batched fetch */
static DWORD_PTR HvElHwnd(IUIAutomationElement* el)
{
    UIA_HWND uh = {};
    if (FAILED(el->get_CachedNativeWindowHandle(&uh)) || !uh)
        el->get_CurrentNativeWindowHandle(&uh);
    return (DWORD_PTR)uh;
}

/* Value pattern's value (the name cell text), cached first, then current.
   The generic property reads are methods (no get_ prefix): GetCachedPropertyValue. */
static BOOL HvElValue(IUIAutomationElement* el, VARIANT* val)
{
    if (SUCCEEDED(el->GetCachedPropertyValue(UIA_ValueValuePropertyId, val))
        && val->vt == VT_BSTR && val->bstrVal && val->bstrVal[0]) return TRUE;
    VariantClear(val);
    return SUCCEEDED(el->GetCurrentPropertyValue(UIA_ValueValuePropertyId, val))
        && val->vt == VT_BSTR && val->bstrVal && val->bstrVal[0];
}

/* a Find* that rides the cache request when it is up */
static HRESULT HvElFindAll(IUIAutomationElement* el, TreeScope scope,
                           IUIAutomationCondition* cond, IUIAutomationElementArray** out)
{
    if (g_hvCacheReq && SUCCEEDED(el->FindAllBuildCache(scope, cond, g_hvCacheReq, out))) return S_OK;
    return el->FindAll(scope, cond, out);
}

static HRESULT HvElFindFirst(IUIAutomationElement* el, TreeScope scope,
                             IUIAutomationCondition* cond, IUIAutomationElement** out)
{
    /* one call: a cache miss (empty result) must not pay a second subtree
       walk through the uncached FindFirst */
    if (g_hvCacheReq) return el->FindFirstBuildCache(scope, cond, g_hvCacheReq, out);
    return el->FindFirst(scope, cond, out);
}

/* First text descendant of a row: the name cell in Details-like views. */
static BOOL HvFirstTextChild(IUIAutomationElement* row, WCHAR* out, size_t cch, BOOL deep)
{
    BOOL ok = FALSE;
    if (g_hvUia && (g_hvCondText || HvUiaEnsureShared())) {
        IUIAutomationElementArray* texts = nullptr;
        if (SUCCEEDED(HvElFindAll(row, deep ? TreeScope_Descendants : TreeScope_Children,
                                  g_hvCondText, &texts)) && texts) {
            int n = 0;
            texts->get_Length(&n);
            for (int i = 0; i < n && !ok; ++i) {
                IUIAutomationElement* t = nullptr;
                if (FAILED(texts->GetElement(i, &t)) || !t) continue;
                BSTR tn = nullptr;
                if (HvElName(t, &tn) && tn && tn[0]) {
                    wcsncpy_s(out, cch, tn, _TRUNCATE);
                    HvTrimName(out);
                    ok = out[0] != 0;
                }
                SysFreeString(tn);
                t->Release();
            }
            texts->Release();
        }
    }
    return ok;
}

/* Name and view index of a list row. In Details the name has its own cell
   (System.ItemNameDisplay): read it, so no other column can leak into it.
   Falls back to the row Name (column-concatenated builds are trimmed), then
   the Value pattern, then the first text child. `hint` receives a path-like
   column text (other file managers expose the folder there); `alt` the first
   text cell when it differs — a second chance for resolution. */
static BOOL HvRowName(IUIAutomationElement* row, WCHAR* item, size_t icch, int* index,
                      WCHAR* hint, size_t hch, WCHAR* alt, size_t acch)
{
    BOOL ok = FALSE;
    const BOOL shared = HvUiaEnsureShared();
    if (shared) {
        IUIAutomationElement* cell = nullptr;
        /* Children first; some Win11 Details layouts nest the name one level deeper. */
        if (SUCCEEDED(HvElFindFirst(row, TreeScope_Children, g_hvCondName, &cell)) && cell) {
            VARIANT val;
            VariantInit(&val);
            if (HvElValue(cell, &val))
                ok = wcsncpy_s(item, icch, val.bstrVal, _TRUNCATE) == 0;
            if (!ok) {
                BSTR cn = nullptr;
                if (HvElName(cell, &cn) && cn && cn[0])
                    ok = wcsncpy_s(item, icch, cn, _TRUNCATE) == 0;
                SysFreeString(cn);
            }
            VariantClear(&val);
            cell->Release();
        }
        if (!ok) {
            IUIAutomationElement* deep = nullptr;
            if (SUCCEEDED(HvElFindFirst(row, TreeScope_Descendants, g_hvCondName, &deep)) && deep) {
                VARIANT val;
                VariantInit(&val);
                if (HvElValue(deep, &val))
                    ok = wcsncpy_s(item, icch, val.bstrVal, _TRUNCATE) == 0;
                if (!ok) {
                    BSTR cn = nullptr;
                    if (HvElName(deep, &cn) && cn && cn[0])
                        ok = wcsncpy_s(item, icch, cn, _TRUNCATE) == 0;
                    SysFreeString(cn);
                }
                VariantClear(&val);
                deep->Release();
            }
        }
    }
    if (!ok) { /* tiles, icons, list, XAML rows: the row's own name */
        BSTR name = nullptr;
        if (HvElName(row, &name) && name && name[0]) {
            wcsncpy_s(item, icch, name, _TRUNCATE);
            HvTrimName(item);
            ok = item[0] != 0;
        }
        SysFreeString(name);
    }
    if (!ok) {
        VARIANT val;
        VariantInit(&val);
        if (HvElValue(row, &val)) {
            wcsncpy_s(item, icch, val.bstrVal, _TRUNCATE);
            HvTrimName(item);
            ok = item[0] != 0;
        }
        VariantClear(&val);
    }
    if (!ok) ok = HvFirstTextChild(row, item, icch, FALSE);
    /* alt + hint come from one descendant-text scan: the two separate walks
       (FindAll(Text) each, up to 64 round trips) read the same subtree */
    if (alt && acch) alt[0] = 0;
    if (hint && hch) hint[0] = 0;
    if ((alt && acch) || (hint && hch)) {
        IUIAutomationElementArray* texts = nullptr;
        if (g_hvCondText && SUCCEEDED(HvElFindAll(row, TreeScope_Descendants,
                                                  g_hvCondText, &texts)) && texts) {
            int n = 0;
            texts->get_Length(&n);
            for (int i = 0; i < n && i < 32; ++i) {
                IUIAutomationElement* t = nullptr;
                if (FAILED(texts->GetElement(i, &t)) || !t) continue;
                BSTR tn = nullptr;
                if (HvElName(t, &tn) && tn && tn[0]) {
                    if (alt && acch && !alt[0] && _wcsicmp(tn, item)) {
                        wcsncpy_s(alt, acch, tn, _TRUNCATE);
                        HvTrimName(alt); /* HvFirstTextChild trimmed before comparing */
                    }
                    if (hint && hch && HvPathLikeText(tn) && wcslen(tn) > wcslen(hint))
                        wcsncpy_s(hint, hch, tn, _TRUNCATE);
                }
                SysFreeString(tn);
                t->Release();
            }
            texts->Release();
        }
    }
    BSTR aid = nullptr;
    if (ok && HvElAid(row, &aid) && aid && aid[0] >= L'0' && aid[0] <= L'9')
        *index = _wtoi(aid);
    SysFreeString(aid);
    if (ok) {
        /* remember where the row is: polls inside it skip UIA entirely */
        HvElRect(row, &g_hvRowRect);
        if (alt) wcsncpy_s(g_hvAlt, alt, _TRUNCATE); else g_hvAlt[0] = 0;
        if (hint) wcsncpy_s(g_hvHint, hint, _TRUNCATE); else g_hvHint[0] = 0;
        g_hvIndex = *index;
    }
    return ok;
}

/* True for control types that represent a file row in Explorer views. */
static BOOL HvIsFileRowType(CONTROLTYPEID type)
{
    return type == UIA_ListItemControlTypeId
        || type == UIA_DataItemControlTypeId
        || type == UIA_CustomControlTypeId; /* Win11 XAML Details sometimes */
}

/* Details / grouped lists: the hit can be the list or a group between cells.
   One OR condition over the three row types replaces three whole subtree
   enumerations; rows arrive with cached rects, so the point test reads no
   cross-process data. */
static BOOL HvRowAt(IUIAutomationElement* list, POINT pt, WCHAR* item, size_t icch,
                    int* index, WCHAR* hint, size_t hch, WCHAR* alt, size_t acch)
{
    if (!list || !g_hvUia) return FALSE;
    /* blank-area misses re-enumerated up to 400 rows per poll; a miss waits
       1 s. A move onto a real row never reaches here (ElementFromPoint hands
       back the row itself through the climb), so the card path is unaffected. */
    static DWORD_PTR s_list = 0;
    static DWORD s_miss = 0;
    const DWORD_PTR lh = HvElHwnd(list);
    if (lh && lh == s_list && GetTickCount() - s_miss < 1000) return FALSE;
    BOOL ok = FALSE;
    if (HvUiaEnsureShared()) {
        IUIAutomationElementArray* rows = nullptr;
        /* Descendants catch rows nested under Group headers in Details. */
        if (SUCCEEDED(HvElFindAll(list, TreeScope_Descendants, g_hvCondRow, &rows)) && rows) {
            int n = 0;
            rows->get_Length(&n);
            /* Cap: virtualized lists can report thousands of off-screen rows. */
            const int lim = n > 400 ? 400 : n;
            for (int i = 0; i < lim && !ok; ++i) {
                IUIAutomationElement* row = nullptr;
                if (FAILED(rows->GetElement(i, &row)) || !row) continue;
                RECT rc = {};
                if (HvElRect(row, &rc) && PtInRect(&rc, pt))
                    ok = HvRowName(row, item, icch, index, hint, hch, alt, acch);
                row->Release();
            }
            rows->Release();
        }
    }
    if (!ok) {
        s_list = lh;
        s_miss = GetTickCount();
    } else {
        s_list = 0;
    }
    return ok;
}

static BOOL HvItemAtUia(POINT pt, WCHAR* item, size_t icch, int* index, WCHAR* hint, size_t hch, WCHAR* alt, size_t acch)
{
    if (!g_hvUia && FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                            IID_IUIAutomation, (void**)&g_hvUia)))
        return FALSE;
    IUIAutomationElement* el = nullptr;
    /* one batched fetch instead of a per-property Current read on the point */
    if (HvUiaEnsureShared() && FAILED(g_hvUia->ElementFromPointBuildCache(pt, g_hvCacheReq, &el)))
        el = nullptr;
    if (!el && FAILED(g_hvUia->ElementFromPoint(pt, &el))) return FALSE;

    IUIAutomationTreeWalker* walker = g_hvWalker;
    if (!walker) {
        /* Raw walker sees more of the Details-view hierarchy than Control walker. */
        if (FAILED(g_hvUia->get_RawViewWalker(&walker)) || !walker)
            g_hvUia->get_ControlViewWalker(&walker);
        g_hvWalker = walker; /* thread lifetime: released with the shared UIA state */
    }

    BOOL ok = FALSE;
    /* the hit is usually the text, icon or column cell inside the row.
       Depth 16 covers nested XAML / group / cell / text chains in Win11 Details. */
    for (int depth = 0; el && depth < 16 && !ok; ++depth) {
        const CONTROLTYPEID type = HvElType(el);
        if (HvIsFileRowType(type)) {
            ok = HvRowName(el, item, icch, index, hint, hch, alt, acch);
            if (ok) break;
        }
        /* navigation pane / top level: stop climbing into the chrome */
        if (type == UIA_TreeItemControlTypeId || type == UIA_WindowControlTypeId)
            break;
        /* Deep panes are usually shell chrome, not the file list */
        if (type == UIA_PaneControlTypeId && depth > 10)
            break;
        if (type == UIA_ListControlTypeId || type == UIA_GroupControlTypeId
            || type == UIA_TableControlTypeId || type == UIA_DataGridControlTypeId
            || type == UIA_TreeControlTypeId)
            ok = HvRowAt(el, pt, item, icch, index, hint, hch, alt, acch);

        IUIAutomationElement* parent = nullptr;
        if (walker) {
            /* the parent arrives with the cached properties, so the next
               climb step needs no Current read */
            if (g_hvCacheReq && SUCCEEDED(walker->GetParentElementBuildCache(el, g_hvCacheReq, &parent)) && parent) {
                /* cached path */
            } else {
                parent = nullptr;
                walker->GetParentElement(el, &parent);
            }
        }
        el->Release();
        el = parent;
    }
    if (el) el->Release();
    return ok && item[0];
}

static BOOL HvItemAt(POINT pt, WCHAR* item, size_t icch, int* index, WCHAR* hint, size_t hch, WCHAR* alt, size_t acch)
{
    if (!item || icch == 0 || !index) return FALSE;
    item[0] = 0;
    *index = -1;
    if (hint && hch) hint[0] = 0;
    if (alt && acch) alt[0] = 0;
    /* UIA covers every view, desktop included. No LVM_* messages: their
       pointers are not marshalled into explorer.exe. */
    return HvItemAtUia(pt, item, icch, index, hint, hch, alt, acch);
}

/* ---------- thumbnail worker ---------- */

/* Two-stage load — the same icon-first order the viewer enforces for PDF/
   Office since the handler round. Stage 0: everything that answers without a
   provider (~0 ms): Explorer's cache, the package's embedded thumbnail, our
   own decoders; on a total miss the ICON-ONLY request answers at once and
   NEVER invokes the thumbnail provider, so the card paints immediately
   instead of showing "…" for the seconds an Adobe/Office provider can spend
   parsing an uncached document. Stage 1: a 256 px thumbnail (enough for the
   card, never full-res) as its own job, so it can never delay stage-0;
   adopted only while the same card is still up (gen unchanged). */
static DWORD WINAPI HvWorker(LPVOID param)
{
    HoverResult* r = (HoverResult*)param;
    HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const LONG gen0 = r->gen;
    BOOL fresh = FALSE; /* cache miss: the fresh-thumbnail job is still pending */
    const int kHoverEdge = PEEK_HOVER_THUMB_EDGE;

    if (SUCCEEDED(co) && gen0 == HvGeneration()) {
        if (r->stage == 0) {
            /* Anything that answers WITHOUT a provider: Explorer's cache, the
               package's own thumbnail (Office/ODF), our decoders (images/PSD).
               The Shell provider is the 1-4 s path and stays a last resort. */
            if (!LoadQuickThumbnail(r->path, &r->bmp, kHoverEdge) ||
                (r->bmp && r->bmp->GetWidth() < 64 && r->bmp->GetHeight() < 64)) {
                delete r->bmp; r->bmp = nullptr;
                LoadShellThumbnail(r->path, &r->bmp, kHoverEdge, FALSE, FALSE, TRUE);
                fresh = TRUE;
            }
        } else { /* stage 1: the fresh thumbnail (provider run possible) */
            LoadShellThumbnail(r->path, &r->bmp, kHoverEdge);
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
            HvQueueWork(u); /* frees the job itself on failure */
        }
    }

    if (SUCCEEDED(co)) CoUninitialize();
    return 0;
}

/* One persistent STA thread for the thumbnail jobs: QueueUserWorkItem could
   land on a different pool thread each time, so every card paid two apartment
   bring-ups (stage 0 + stage 1). COM comes up once for the thread's life. */
static DWORD WINAPI HvWorkThread(LPVOID ready)
{
    HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    MSG msg;
    PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE); /* create the queue */
    SetEvent((HANDLE)ready);
    if (SUCCEEDED(co)) {
        while (GetMessageW(&msg, nullptr, 0, 0) > 0)
            if (!msg.hwnd && msg.message == HVM_WORK && msg.lParam)
                HvWorker((HoverResult*)msg.lParam);
        CoUninitialize();
    }
    return 0;
}

/* queue a job; on any failure the job is freed here (never leaked, never
   touched again — ownership rules of HoverResult stay unchanged) */
static volatile LONG g_hvSlow = 0;  /* provider jobs in flight */

static DWORD WINAPI HvSlowJob(LPVOID param)
{
    HvWorker((HoverResult*)param);
    InterlockedDecrement(&g_hvSlow);
    return 0;
}

static void HvQueueWork(HoverResult* r)
{
    if (!r) return;
    if (r->stage) { /* a 1-4 s provider must not delay the next item's card */
        if (InterlockedIncrement(&g_hvSlow) <= 3 &&
            QueueUserWorkItem(HvSlowJob, r, WT_EXECUTELONGFUNCTION)) return;
        InterlockedDecrement(&g_hvSlow);
        HeapFree(GetProcessHeap(), 0, r);
        return;
    }
    if (!g_hvWork || !PostThreadMessageW(g_hvWorkTid, HVM_WORK, 0, (LPARAM)r))
        HeapFree(GetProcessHeap(), 0, r);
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
    /* "?" placeholder like the thumbnail one: on slow UNC shares the stat call
       used to delay the first paint of the card */
    g_hvLine1[0] = L'?'; g_hvLine1[1] = 0;
    g_hvLine2[0] = 0;
    HvPublish(g_hvPath);

    int w = MulDiv(300, g_hvDpi, 96), h = MulDiv(246, g_hvDpi, 96);
    SetWindowPos(g_hvCard, HWND_TOPMOST, x, y, w, h,
                 SWP_SHOWWINDOW | SWP_NOACTIVATE);
    UpdateWindow(g_hvCard); /* placeholder now: the calls below can block on UNC */

    /* metadata after the card is on screen; one repaint when it lands */
    WCHAR tyS[128] = L"?", szS[64] = L"?";
    GetTypeDescW(g_hvPath, tyS, 128);
    FileMeta fm;
    GetFileMeta(g_hvPath, &fm);
    if (fm.valid) {
        FormatSizeW(fm.size, szS, 64);
        FormatDateW(&fm.modified, g_hvLine2, 192);
    }
    swprintf_s(g_hvLine1, L"%s \x2022 %s", tyS, szS);
    InvalidateRect(g_hvCard, nullptr, FALSE);

    HoverResult* j = (HoverResult*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(HoverResult));
    if (!j) return;
    j->gen = HvGeneration();
    wcsncpy_s(j->path, path, _TRUNCATE);
    HvQueueWork(j); /* frees the job itself when the queue is not up */
}

/* ---------- hover thread ---------- */

static void HvHideNow()
{
    g_hvTicks = 0;
    g_hvItem[0] = 0;
    g_hvRowRect = {};
    g_hvAlt[0] = 0;
    g_hvHint[0] = 0;
    g_hvIndex = -1;
    g_hvRoot = nullptr;
    g_hvPath[0] = 0;
    /* a cached IFolderView2 must not outlive the hover: a tab switch or a
       navigation while hidden would resolve against a stale view */
    if (g_hvViewCache.view) {
        g_hvViewCache.view->Release();
        g_hvViewCache.view = nullptr;
        g_hvViewCache.root = nullptr;
    }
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
    /* Explorer + Desktop + the recognised file managers (Everything, Opus,
       TC, [Settings] ExtraWindows): the card works in all of them. */
    if (wcscmp(cls, L"CabinetWClass") && wcscmp(cls, L"ExploreWClass")
        && wcscmp(cls, L"Progman") && wcscmp(cls, L"WorkerW")
        && !IsAltFileManagerClassName(cls)) {
        HvHideNow();
        return;
    }

    /* Explorer's own infotip is topmost too and appears after ours: stay above.
       A no-op raise still crosses into win32k per tick, so only fire when
       something is actually above the card in the topmost band. */
    if (g_hvCard && IsWindowVisible(g_hvCard) && GetWindow(g_hvCard, GW_HWNDPREV))
        SetWindowPos(g_hvCard, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);

    /* still cursor: card already up, or nothing there -> skip the costly hit-test
       (recheck about once a second in case the view scrolled under it). When the
       cursor rests on a shown card, slow the poll to 250 ms so Explorer keeps
       the UI thread free; snap back to 100 ms on the first move. */
    static POINT s_last = { -1, -1 };
    static int s_still = 0;
    const BOOL still = pt.x == s_last.x && pt.y == s_last.y;
    s_last = pt;
    s_still = still ? s_still + 1 : 0;
    const UINT wantPeriod = (still && g_hvCard && IsWindowVisible(g_hvCard)) ? 250u : 100u;
    if (g_hvTimer && wantPeriod != g_hvPeriod) {
        g_hvPeriod = wantPeriod;
        SetTimer(nullptr, g_hvTimer, g_hvPeriod, nullptr);
    }
    if (still && (g_hvPath[0] || !g_hvItem[0] || g_hvTicks >= 3) && s_still % 10) return;

    WCHAR item[260] = {};
    WCHAR alt[260] = {};
    WCHAR hint[LONG_PATH] = {};
    int index = -1;
    HvPruneDirs();
    BOOL found;
    if (root == g_hvRoot && g_hvItem[0] && PtInRect(&g_hvRowRect, pt)) {
        /* the cursor is still inside the row found earlier: reuse it and skip
           every UIA roundtrip (moving across a Details row stays free) */
        found = TRUE;
        wcsncpy_s(item, g_hvItem, _TRUNCATE);
        wcsncpy_s(alt, g_hvAlt, _TRUNCATE);
        wcsncpy_s(hint, g_hvHint, _TRUNCATE);
        index = g_hvIndex;
    } else {
        found = HvItemAt(pt, item, _countof(item), &index,
                         hint, _countof(hint), alt, _countof(alt));
    }
    if (!found) { HvHideNow(); return; }
    if (root != g_hvRoot || _wcsicmp(item, g_hvItem)) {
        /* another item: restart the dwell timer. Hiding clears the row cache
           HvRowName has just filled for this item: keep it, or the next tick
           repeats the whole UIA walk */
        const RECT row = g_hvRowRect;
        const int rowIndex = g_hvIndex;
        HvHideNow();
        g_hvRowRect = row;
        g_hvIndex = rowIndex;
        wcsncpy_s(g_hvAlt, alt, _TRUNCATE);
        wcsncpy_s(g_hvHint, hint, _TRUNCATE);
        wcsncpy_s(g_hvItem, item, _TRUNCATE);
        g_hvRoot = root;
        g_hvTicks = 1;
        return;
    }
    if (g_hvPath[0]) return; /* already showing it */
    if (++g_hvTicks != 3) return; /* ~250–300 ms debounce at 100 ms poll */

    static WCHAR full[LONG_PATH]; /* hover thread only */
    BOOL resolved = HvResolve(root, item, index, hint, full, _countof(full));
    /* Details builds that concat columns: the first text cell is the name */
    if (!resolved && alt[0] && _wcsicmp(alt, item))
        resolved = HvResolve(root, alt, index, hint, full, _countof(full));
    if (!resolved) {
        /* an elevated manager rejects UIA/input from this process (UIPI):
           surface the reason on the tray tooltip instead of staying silent */
        static HWND s_notedRoot = nullptr;
        WCHAR text[192];
        if (IsAltFileManagerClassName(cls) && root != s_notedRoot
            && ElevatedNote(root, cls, text, _countof(text))) {
            s_notedRoot = root;
            const size_t bytes = (wcslen(text) + 1) * sizeof(WCHAR);
            WCHAR* note = (WCHAR*)HeapAlloc(GetProcessHeap(), 0, bytes);
            if (note) {
                memcpy(note, text, bytes);
                if (!g_hwndTray || !PostMessageW(g_hwndTray, WM_APP_SET_NOTE, 0, (LPARAM)note))
                    HeapFree(GetProcessHeap(), 0, note);
            }
        }
        return;
    }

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
    if (FAILED(co)) return 1; /* COM is required by UIA and ShellWindows */
    g_hvPeriod = 100;
    g_hvTimer = SetTimer(nullptr, 0, g_hvPeriod, nullptr);
    const UINT_PTR timer = g_hvTimer;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!msg.hwnd && msg.message == HVM_HIDE) HvHideNow();
        else if (!msg.hwnd && msg.message == WM_TIMER) {
            HvPoll(); /* nested COM pumps never re-enter this loop */
        }
        else DispatchMessageW(&msg);
    }

    KillTimer(nullptr, timer);
    g_hvTimer = 0;
    HvHideNow();
    if (g_hvCard) DestroyWindow(g_hvCard);
    g_hvCard = nullptr;
    HvFreeGdi();
    if (g_hvShell) { g_hvShell->Release(); g_hvShell = nullptr; }
    HvUiaFreeShared();
    if (g_hvUia) { g_hvUia->Release(); g_hvUia = nullptr; }
    if (SUCCEEDED(co)) CoUninitialize();
    return 0;
}

/* ---------- public API (UI thread) ---------- */

/* retired hover threads (poll + thumbnail STA) are reaped on the next toggle */
static void HvReapRetired()
{
    if (g_hvRetired && WaitForSingleObject(g_hvRetired, 0) == WAIT_OBJECT_0) {
        CloseHandle(g_hvRetired);
        g_hvRetired = nullptr;
    }
    if (g_hvWorkRetired && WaitForSingleObject(g_hvWorkRetired, 0) == WAIT_OBJECT_0) {
        CloseHandle(g_hvWorkRetired);
        g_hvWorkRetired = nullptr;
    }
}

static void HoverWorkStart()
{
    if (g_hvWork) return;
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ready) return;
    g_hvWork = CreateThread(nullptr, 0, HvWorkThread, ready, 0, &g_hvWorkTid);
    if (g_hvWork) {
        WaitForSingleObject(ready, INFINITE);
        CloseHandle(ready);
        if (WaitForSingleObject(g_hvWork, 0) == WAIT_OBJECT_0) {
            CloseHandle(g_hvWork);
            g_hvWork = nullptr;
            g_hvWorkTid = 0;
        }
    } else {
        CloseHandle(ready);
    }
}

void HoverHide()
{
    HvPublish(L""); /* Space right after this must not pick the old card */
    if (g_hvThread) PostThreadMessageW(g_hvTid, HVM_HIDE, 0, 0);
}

void HoverDestroy()
{
    HvReapRetired();
    if (!g_hvThread) return;
    /* kill card state from here instead of joining: the hover thread lives in
       blocking cross-process calls (UIA, network shares), and WM_QUIT is only
       read when the current one returns — a 3 s join froze the viewer UI */
    InterlockedIncrement(&g_hvGen);                 /* in-flight results go stale */
    if (g_hvCard) ShowWindow(g_hvCard, SW_HIDE);    /* cross-thread hide: no card after this */
    PostThreadMessageW(g_hvTid, WM_QUIT, 0, 0);
    if (WaitForSingleObject(g_hvThread, 0) == WAIT_OBJECT_0) {
        CloseHandle(g_hvThread);
        g_hvThread = nullptr;
        g_hvTid = 0;
        return;
    }
    /* still inside a blocking call: retire the handle and reap it on a later
       call, instead of orphaning a live thread */
    g_hvRetired = g_hvThread;
    g_hvThread = nullptr;
    g_hvTid = 0;
    /* the thumbnail STA thread gets the same treatment */
    if (g_hvWork) {
        PostThreadMessageW(g_hvWorkTid, WM_QUIT, 0, 0);
        if (WaitForSingleObject(g_hvWork, 0) == WAIT_OBJECT_0) {
            CloseHandle(g_hvWork);
        } else {
            g_hvWorkRetired = g_hvWork;
        }
        g_hvWork = nullptr;
        g_hvWorkTid = 0;
    }
}

/* Pure thread toggle — settings belong to the caller (Options dialog).
   It used to also write g_settings.HoverCards, which forced the Options
   dialog to re-read the checkbox after every disable. */
void HoverSetEnabled(BOOL on)
{
    if (!on) { HoverDestroy(); return; }
    HvReapRetired();
    if (g_hvRetired) {
        /* the retired thread may still be inside its last poll (a blocking
           UIA call): two HvPoll threads would race on the shared card state —
           give it a bounded chance to exit before starting fresh */
        WaitForSingleObject(g_hvRetired, 250);
        HvReapRetired();
    }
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
    HoverWorkStart();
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
