/*
 * 4PeekHook.cpp
 *
 * Based on what actually works in:
 *  - PeekIt:   is_explorer (class/root/explorer.exe) + IFolderView SVGIO_SELECTION
 *  - QuickPeek (yunhuaCN): match shell browser by GetAncestor(GA_ROOT)
 *  - Peekie:   never do slow COM inside the LL hook; dedicated hook thread
 */

#include "4Peek.h"
#include <exdisp.h>
#include <shobjidl.h>
#include <shlobj.h>
#include <shlguid.h>
#include <uiautomation.h>
#include <shldisp.h>
#include <WinInet.h>
#pragma comment(lib, "wininet.lib")
#pragma comment(lib, "ole32.lib")
#include <ole2.h>

static HHOOK   g_hook = nullptr;

static volatile LONG g_open = FALSE;
static inline BOOL HookIsOpen() { return InterlockedCompareExchange(&g_open, 0, 0) != 0; }
static DWORD   g_hookThread = 0;
static HANDLE  g_hookReady = nullptr;
static HANDLE  g_hookThreadH = nullptr; /* join on uninstall */

static void ClassOf(HWND hwnd, WCHAR* out, int cch)
{
    out[0] = 0;
    if (hwnd) GetClassNameW(hwnd, out, cch);
}

static BOOL IsExplorerClassName(const WCHAR* c)
{
    return !wcscmp(c, L"CabinetWClass") || !wcscmp(c, L"ExploreWClass")
        || !wcscmp(c, L"Progman") || !wcscmp(c, L"WorkerW")
        || !wcscmp(c, L"#32770"); /* common file dialogs — optional */
}

/* File managers where Space should preview the selection and hover cards
   should appear. Explorer is the primary target; Everything and a few others
   expose CF_HDROP on Ctrl+C. The user can extend the list without rebuilding:
   [Settings] ExtraWindows=class1;class2 (window class names, case-insensitive). */
static WCHAR g_extraWindows[512] = {};

void HookSetExtraWindows(const WCHAR* csv)
{
    wcsncpy_s(g_extraWindows, csv ? csv : L"", _TRUNCATE);
    /* trim + ';' separators, empty segments dropped */
    WCHAR clean[512] = {};
    size_t o = 0;
    for (size_t i = 0; g_extraWindows[i] && o + 1 < _countof(clean); ++i) {
        const WCHAR c = g_extraWindows[i];
        if (c == L';' || (c >= L'0' && c <= L'9') || (c >= L'A' && c <= L'Z')
            || (c >= L'a' && c <= L'z') || c == L'.' || c == L'_'
            || (unsigned)c > 0x7F || c == L' ' || c == L'-')
            clean[o++] = c == L' ' ? L';' : c;
    }
    clean[o] = 0;
    wcsncpy_s(g_extraWindows, clean, _TRUNCATE);
}

BOOL IsAltFileManagerClassName(const WCHAR* c)
{
    if (!c || !c[0]) return FALSE;
    if (!_wcsicmp(c, L"EVERYTHING")) return TRUE;
    /* Directory Opus lister */
    if (!_wcsicmp(c, L"dopus.lister")) return TRUE;
    /* Total Commander */
    if (!_wcsicmp(c, L"TTOTAL_CMD")) return TRUE;
    const WCHAR* p = g_extraWindows;
    while (p && *p) {
        WCHAR one[64];
        size_t n = 0;
        while (*p == L';') ++p;
        while (p[n] && p[n] != L';' && n + 1 < _countof(one)) ++n;
        if (!n) break;
        memcpy(one, p, n * sizeof(WCHAR));
        one[n] = 0;
        p += n;
        if (!_wcsicmp(c, one)) return TRUE;
    }
    return FALSE;
}

static BOOL IsPreviewableClassName(const WCHAR* c)
{
    return IsExplorerClassName(c) || IsAltFileManagerClassName(c);
}

/* ---- integrity checks: UIPI blocks SendInput / WM_COMMAND / UIA from a
   lower-integrity process into an elevated one, so Space and the hover card
   can never reach an elevated Everything/TC — surface that instead of
   failing silently ---- */

BOOL SelfIsElevated()
{
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return FALSE;
    TOKEN_ELEVATION el = {};
    DWORD got = 0;
    const BOOL high = GetTokenInformation(tok, TokenElevation, &el, sizeof(el), &got)
        && el.TokenIsElevated;
    CloseHandle(tok);
    return high;
}

BOOL WindowIsElevated(HWND hwnd)
{
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (!pid) return FALSE;
    HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hp) return FALSE;
    HANDLE tok = nullptr;
    if (!OpenProcessToken(hp, TOKEN_QUERY, &tok)) {
        CloseHandle(hp);
        /* a lower-IL caller cannot open the token of a higher-IL process */
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    TOKEN_ELEVATION el = {};
    DWORD got = 0;
    const BOOL high = GetTokenInformation(tok, TokenElevation, &el, sizeof(el), &got)
        && el.TokenIsElevated;
    CloseHandle(tok);
    CloseHandle(hp);
    return high;
}

const WCHAR* AltManagerLabel(const WCHAR* cls)
{
    if (!_wcsicmp(cls, L"EVERYTHING")) return L"Everything";
    if (!_wcsicmp(cls, L"TTOTAL_CMD")) return L"Total Commander";
    if (!_wcsicmp(cls, L"dopus.lister")) return L"Directory Opus";
    return cls;
}

/* app + note on the tray tooltip; empty string clears */
void TraySetNote(const WCHAR* note)
{
    extern void TrayNoteApply(const WCHAR* note); /* 4Peek.cpp, tray thread */
    TrayNoteApply(note);
}

/* Shared: hwnd or its root is an Explorer/Desktop window (no process probe). */
BOOL IsShellExplorerHwnd(HWND hwnd)
{
    if (!hwnd) return FALSE;
    WCHAR c[96]; ClassOf(hwnd, c, 96);
    if (!wcscmp(c, L"Shell_TrayWnd") || !wcscmp(c, L"Shell_SecondaryTrayWnd"))
        return FALSE;
    if (IsPreviewableClassName(c)) return TRUE;
    HWND root = GetAncestor(hwnd, GA_ROOT);
    if (root && root != hwnd) {
        ClassOf(root, c, 96);
        if (!wcscmp(c, L"Shell_TrayWnd") || !wcscmp(c, L"Shell_SecondaryTrayWnd"))
            return FALSE;
        if (IsPreviewableClassName(c)) return TRUE;
    }
    return FALSE;
}

/* PeekIt: Explorer / Desktop = class, root class, or explorer.exe process.
   Split the HWND-only test so the low-level keyboard hook can reuse its one
   GetForegroundWindow() result instead of querying it again on every key. */
static BOOL IsExplorerOrDesktopHwnd(HWND fg)
{
    if (!fg) return FALSE;
    if (IsShellExplorerHwnd(fg)) return TRUE;

    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (!pid) return FALSE;
    static thread_local DWORD s_pid = 0;
    static thread_local BOOL s_isShell = FALSE;
    if (pid == s_pid) return s_isShell;
    HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hp) { s_pid = pid; s_isShell = FALSE; return FALSE; }
    WCHAR path[MAX_PATH] = {};
    DWORD n = MAX_PATH;
    BOOL ok = QueryFullProcessImageNameW(hp, 0, path, &n);
    CloseHandle(hp);
    if (!ok) { s_pid = pid; s_isShell = FALSE; return FALSE; }
    const WCHAR* base = PathFindFileNameW(path);
    s_pid = pid;
    s_isShell = base && !_wcsicmp(base, L"explorer.exe");
    return s_isShell;
}

static BOOL IsExplorerOrDesktopActive(HWND* outFg)
{
    HWND fg = GetForegroundWindow();
    if (outFg) *outFg = fg;
    return IsExplorerOrDesktopHwnd(fg);
}

static BOOL IsUserTypingText(HWND fg)
{
    GUITHREADINFO gi = { sizeof(gi) };
    if (!GetGUIThreadInfo(GetWindowThreadProcessId(fg, nullptr), &gi) || !gi.hwndFocus)
        return FALSE;
    WCHAR c[96]; ClassOf(gi.hwndFocus, c, 96);
    /* Only real edit controls. Win11 Explorer often focuses
       Microsoft.UI.Content.DesktopChildSiteBridge for the *file list* too —
       treating that as "typing" made Space do nothing. */
    static const WCHAR* edits[] = {
        L"Edit", L"RichEdit20W", L"RichEdit50W", L"RICHEDIT60W", L"RichEditD2DPT",
        L"Scintilla", L"TEdit", L"ComboBox", L"SearchEditBoxWrapperClass",
        L"AutoSuggest", L"REComboBox20W",
        nullptr
    };
    for (int i = 0; edits[i]; ++i)
        if (!_wcsicmp(c, edits[i])) return TRUE;
    return FALSE;
}

/* ---- selection: PeekIt get_all_files_from_dispatch ---- */

static BOOL PathFromShellItem(IShellItem* psi, WCHAR* out, size_t cch)
{
    if (!psi || !out || !cch) return FALSE;
    out[0] = 0;
    PWSTR path = nullptr;
    if (SUCCEEDED(psi->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path && path[0]) {
        wcsncpy_s(out, cch, path, _TRUNCATE);
        CoTaskMemFree(path);
        return TRUE;
    }
    if (path) CoTaskMemFree(path);
    path = nullptr;
    if (SUCCEEDED(psi->GetDisplayName(SIGDN_DESKTOPABSOLUTEPARSING, &path)) && path && path[0]) {
        wcsncpy_s(out, cch, path, _TRUNCATE);
        CoTaskMemFree(path);
        return TRUE;
    }
    if (path) CoTaskMemFree(path);
    return FALSE;
}

static BOOL PathFromDataObject(IDataObject* dao, WCHAR* out, size_t cch)
{
    if (!dao || !out || !cch) return FALSE;
    out[0] = 0;
    FORMATETC fe = { (CLIPFORMAT)RegisterClipboardFormatW(CFSTR_SHELLIDLIST), nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
    STGMEDIUM stg = {};
    if (FAILED(dao->GetData(&fe, &stg)) || !stg.hGlobal) {
        fe.cfFormat = CF_HDROP;
        if (FAILED(dao->GetData(&fe, &stg)) || !stg.hGlobal) return FALSE;
        HDROP drop = (HDROP)GlobalLock(stg.hGlobal);
        BOOL ok = FALSE;
        if (drop) {
            if (DragQueryFileW(drop, 0, out, (UINT)cch) > 0) ok = TRUE;
            GlobalUnlock(stg.hGlobal);
        }
        ReleaseStgMedium(&stg);
        return ok;
    }
    CIDA* pida = (CIDA*)GlobalLock(stg.hGlobal);
    BOOL ok = FALSE;
    if (pida && pida->cidl >= 1) {
        ITEMIDLIST* folder = (ITEMIDLIST*)((BYTE*)pida + pida->aoffset[0]);
        ITEMIDLIST* item   = (ITEMIDLIST*)((BYTE*)pida + pida->aoffset[1]);
        PIDLIST_ABSOLUTE full = ILCombine(folder, item);
        if (full) {
            IShellItem* psi = nullptr;
            if (SUCCEEDED(SHCreateItemFromIDList(full, IID_PPV_ARGS(&psi))) && psi) {
                PWSTR path = nullptr;
                if (SUCCEEDED(psi->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path && path[0]) {
                    ok = (wcsncpy_s(out, cch, path, _TRUNCATE) == 0);
                    CoTaskMemFree(path);
                }
                if (!ok) {
                    path = nullptr;
                    if (SUCCEEDED(psi->GetDisplayName(SIGDN_DESKTOPABSOLUTEPARSING, &path)) && path && path[0]) {
                        ok = (wcsncpy_s(out, cch, path, _TRUNCATE) == 0);
                        CoTaskMemFree(path);
                    }
                }
                psi->Release();
            }
            CoTaskMemFree(full);
        }
    }
    if (pida) GlobalUnlock(stg.hGlobal);
    ReleaseStgMedium(&stg);
    return ok;
}

static BOOL PathsFromShellBrowser(IShellBrowser* sb, WCHAR* out, size_t cch)
{
    if (!sb) return FALSE;
    IShellView* psv = nullptr;
    if (FAILED(sb->QueryActiveShellView(&psv)) || !psv)
        return FALSE;

    BOOL ok = FALSE;
    /* 1) Original: IFolderView + SVGIO_SELECTION */
    IFolderView* pfv = nullptr;
    if (SUCCEEDED(psv->QueryInterface(IID_IFolderView, (void**)&pfv)) && pfv) {
        IShellItemArray* psia = nullptr;
        if (SUCCEEDED(pfv->Items(SVGIO_SELECTION, IID_PPV_ARGS(&psia))) && psia) {
            DWORD n = 0;
            psia->GetCount(&n);
            if (n >= 1) {
                IShellItem* psi = nullptr;
                if (SUCCEEDED(psia->GetItemAt(0, &psi)) && psi) {
                    PWSTR path = nullptr;
                    if (SUCCEEDED(psi->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path && path[0])
                        ok = (wcsncpy_s(out, cch, path, _TRUNCATE) == 0);
                    if (path) CoTaskMemFree(path);
                    if (!ok) {
                        path = nullptr;
                        if (SUCCEEDED(psi->GetDisplayName(SIGDN_DESKTOPABSOLUTEPARSING, &path)) && path && path[0])
                            ok = (wcsncpy_s(out, cch, path, _TRUNCATE) == 0);
                        if (path) CoTaskMemFree(path);
                    }
                    psi->Release();
                }
            }
            psia->Release();
        }
        pfv->Release();
    }
    /* 2) QuickLook: IDataObject selection (works when IFolderView is empty) */
    if (!ok) {
        IDataObject* dao = nullptr;
        if (SUCCEEDED(psv->GetItemObject(SVGIO_SELECTION, IID_IDataObject, (void**)&dao)) && dao) {
            ok = PathFromDataObject(dao, out, cch);
            dao->Release();
        }
    }
    psv->Release();
    return ok;
}

static BOOL PathsFromDispatch(IDispatch* disp, WCHAR* out, size_t cch)
{
    if (!disp) return FALSE;
    IServiceProvider* sp = nullptr;
    if (FAILED(disp->QueryInterface(IID_IServiceProvider, (void**)&sp)) || !sp)
        return FALSE;
    IShellBrowser* sb = nullptr;
    HRESULT hr = sp->QueryService(SID_STopLevelBrowser, IID_IShellBrowser, (void**)&sb);
    sp->Release();
    if (FAILED(hr) || !sb) return FALSE;
    BOOL ok = PathsFromShellBrowser(sb, out, cch);
    sb->Release();
    return ok;
}

static HWND HwndOfDispatch(IDispatch* disp)
{
    IWebBrowserApp* wba = nullptr;
    if (FAILED(disp->QueryInterface(IID_IWebBrowserApp, (void**)&wba)) || !wba)
        return nullptr;
    SHANDLE_PTR hp = 0;
    wba->get_HWND(&hp);
    wba->Release();
    return (HWND)hp;
}

/* Windows 11 tabs: one IShellWindows entry per tab, all with the same frame HWND.
   The active tab is the first ShellTabWindowClass child in z-order. (ORIGINAL) */
BOOL IsActiveTab(IDispatch* disp, HWND root)
{
    HWND active = FindWindowExW(root, nullptr, L"ShellTabWindowClass", nullptr);
    if (!active) return TRUE; /* no tabs */
    BOOL ok = TRUE;
    IServiceProvider* sp = nullptr;
    if (SUCCEEDED(disp->QueryInterface(IID_IServiceProvider, (void**)&sp)) && sp) {
        IShellBrowser* sb = nullptr;
        if (SUCCEEDED(sp->QueryService(SID_STopLevelBrowser, IID_IShellBrowser, (void**)&sb)) && sb) {
            HWND tab = nullptr;
            if (SUCCEEDED(sb->GetWindow(&tab))) ok = (tab == active);
            sb->Release();
        }
        sp->Release();
    }
    return ok;
}

/* Item `i` of the view, if `name` is its display name or its file name
   (the list and the shell may disagree about showing the extension). */
static BOOL ViewItemIs(IFolderView2* view, int i, const WCHAR* name, WCHAR* out, size_t cch)
{
    IShellItem* psi = nullptr;
    if (FAILED(view->GetItem(i, IID_PPV_ARGS(&psi))) || !psi) return FALSE;
    PWSTR disp = nullptr, path = nullptr;
    psi->GetDisplayName(SIGDN_NORMALDISPLAY, &disp);
    BOOL same = disp && !_wcsicmp(disp, name);
    BOOL ok = FALSE;
    if (SUCCEEDED(psi->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
        if (same || !_wcsicmp(PathFindFileNameW(path), name))
            ok = wcsncpy_s(out, cch, path, _TRUNCATE) == 0;
        CoTaskMemFree(path);
    }
    if (disp) CoTaskMemFree(disp);
    psi->Release();
    return ok;
}

/* `index` (Explorer's AutomationId) first, so two files that only differ in a
   hidden extension resolve to the right one; else scan. Exact names only. */
BOOL ViewFindItem(IFolderView2* view, const WCHAR* name, int index, WCHAR* out, size_t cch)
{
    if (!view || !name || !name[0] || !out || !cch) return FALSE;
    int n = 0;
    view->ItemCount(SVGIO_ALLVIEW, &n);
    if (index >= 0 && index < n && ViewItemIs(view, index, name, out, cch)) return TRUE;
    for (int i = 0; i < MinVal(n, 3000); ++i)
        if (ViewItemIs(view, i, name, out, cch)) return TRUE;
    return FALSE;
}

BOOL ResolveExplorerItemPath(HWND root, const WCHAR* name, int index, WCHAR* out, size_t cch)
{
    if (!out || cch == 0) return FALSE;
    out[0] = 0;
    if (!root || !IsWindow(root) || !name || !name[0]) return FALSE;

    HWND target = GetAncestor(root, GA_ROOT);
    if (!target) target = root;

    IShellWindows* psw = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL,
                                IID_IShellWindows, (void**)&psw)) || !psw)
        return FALSE;

    long count = 0;
    psw->get_Count(&count);

    HWND hwndTab = FindWindowExW(target, nullptr, L"ShellTabWindowClass", nullptr);

    BOOL seenActive = FALSE;
    for (int pass = 0; pass < 2 && !seenActive; ++pass)
    for (long i = 0; i < count; ++i) {
        VARIANT v; VariantInit(&v);
        v.vt = VT_I4; v.lVal = i;
        IDispatch* disp = nullptr;
        if (FAILED(psw->Item(v, &disp)) || !disp) continue;

        HWND hwnd = HwndOfDispatch(disp);
        HWND browserHwnd = nullptr;
        IServiceProvider* sp = nullptr;
        IShellBrowser* sb = nullptr;
        if (SUCCEEDED(disp->QueryInterface(IID_IServiceProvider, (void**)&sp)) && sp) {
            if (SUCCEEDED(sp->QueryService(SID_STopLevelBrowser, IID_IShellBrowser, (void**)&sb)) && sb)
                sb->GetWindow(&browserHwnd);
        }

        BOOL match = hwnd == target || hwnd == root
            || (hwnd && GetAncestor(hwnd, GA_ROOT) == target)
            || browserHwnd == target || browserHwnd == root
            || (hwndTab && browserHwnd == hwndTab);
        /* Windows 11 tabs share the frame: the visible one first */
        if (match && pass == 0) {
            match = IsActiveTab(disp, target);
            if (match) seenActive = TRUE;
        }

        if (!match) {
            if (sb) sb->Release();
            if (sp) sp->Release();
            disp->Release();
            continue;
        }

        BOOL ok = FALSE;
        if (!sb && sp) {
            sp->QueryService(SID_STopLevelBrowser, IID_IShellBrowser, (void**)&sb);
        }
        if (sb) {
            IShellView* psv = nullptr;
            if (SUCCEEDED(sb->QueryActiveShellView(&psv)) && psv) {
                IFolderView2* fv2 = nullptr;
                if (SUCCEEDED(psv->QueryInterface(IID_IFolderView2, (void**)&fv2)) && fv2) {
                    ok = ViewFindItem(fv2, name, index, out, cch);
                    fv2->Release();
                }
                psv->Release();
            }
            sb->Release();
        }
        if (sp) sp->Release();
        disp->Release();
        if (ok) {
            psw->Release();
            return TRUE;
        }
    }
    psw->Release();
    return FALSE;
}

BOOL GetSelectedPath(WCHAR* out, size_t cch)
{
    if (!out || cch == 0) return FALSE;
    out[0] = 0;

    HWND fg = GetForegroundWindow();
    if (!fg) return FALSE;
    HWND target = GetAncestor(fg, GA_ROOT);
    if (!target) target = fg;

    /* Everything / Opus / TC: no IShellWindows. Use the clipboard path that
       the Space handler already falls back to, but try it here first so the
       primary GetSelectedPath call succeeds without a retry delay. */
    {
        WCHAR cls[96]; ClassOf(target, cls, 96);
        if (IsAltFileManagerClassName(cls))
            return GetSelectedPathViaClipboard(out, cch);
    }

    IShellWindows* psw = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL,
                                  IID_IShellWindows, (void**)&psw);
    if (FAILED(hr) || !psw) {
        return FALSE;
    }

    long count = 0;
    psw->get_Count(&count);
    if (count <= 0) {
        psw->Release();
        return FALSE;
    }

    WCHAR cls[96]; ClassOf(target, cls, 96);
    if (!wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW")) {
        VARIANT vEmpty; VariantInit(&vEmpty);
        long loc = 0;
        IDispatch* desk = nullptr;
        if (SUCCEEDED(psw->FindWindowSW(&vEmpty, &vEmpty, SWC_DESKTOP, &loc,
                                        SWFO_NEEDDISPATCH, &desk)) && desk) {
            BOOL ok = PathsFromDispatch(desk, out, cch);
            desk->Release();
            psw->Release();
            return ok && out[0];
        }
    }

    HWND hwndTab = FindWindowExW(target, nullptr, L"ShellTabWindowClass", nullptr);

    BOOL seenActive = FALSE;
    for (int pass = 0; pass < 2 && !seenActive; ++pass)
    for (long i = 0; i < count; ++i) {
        VARIANT v; VariantInit(&v);
        v.vt = VT_I4; v.lVal = i;
        IDispatch* disp = nullptr;
        if (FAILED(psw->Item(v, &disp)) || !disp) continue;

        HWND hwnd = HwndOfDispatch(disp);
        BOOL matchHwnd = (hwnd == target || hwnd == fg
            || (hwnd && GetAncestor(hwnd, GA_ROOT) == target));

        HWND browserHwnd = nullptr;
        IServiceProvider* sp = nullptr;
        IShellBrowser* sb = nullptr;
        if (SUCCEEDED(disp->QueryInterface(IID_IServiceProvider, (void**)&sp)) && sp) {
            if (SUCCEEDED(sp->QueryService(SID_STopLevelBrowser, IID_IShellBrowser, (void**)&sb)) && sb)
                sb->GetWindow(&browserHwnd);
        }
        BOOL matchTab = browserHwnd && (browserHwnd == target || browserHwnd == fg
            || (hwndTab && browserHwnd == hwndTab));

        if (!matchHwnd && !matchTab) {
            if (sb) sb->Release();
            if (sp) sp->Release();
            disp->Release();
            continue;
        }
        /* never take the selection of a hidden tab while the visible one is known */
        if (pass == 0) {
            if (!IsActiveTab(disp, target)) {
                if (sb) sb->Release();
                if (sp) sp->Release();
                disp->Release();
                continue;
            }
            seenActive = TRUE;
        }

        BOOL ok = FALSE;
        if (sb) { ok = PathsFromShellBrowser(sb, out, cch); sb->Release(); }
        if (sp) sp->Release();
        if (!ok) ok = PathsFromDispatch(disp, out, cch);
        disp->Release();
        if (ok && out[0]) {
            psw->Release();
            return TRUE;
        }
    }

    psw->Release();
    return FALSE;
}

/* Fallback when the shell view cannot be queried: ask Explorer to copy the
   selection. Only a clipboard written after our Ctrl+C counts. Plain text that
   was there before is put back. */
BOOL GetSelectedPathViaClipboard(WCHAR* out, size_t cch)
{
    if (!out || cch == 0) return FALSE;
    out[0] = 0;
    HWND fg = GetForegroundWindow();
    if (!fg) return FALSE;
    WCHAR cls[96]; ClassOf(fg, cls, 96);
    if (!IsPreviewableClassName(cls))
        return FALSE;

    HGLOBAL saved = nullptr;
    if (OpenClipboard(g_hwndTray)) {
        HANDLE text = GetClipboardData(CF_UNICODETEXT);
        const SIZE_T bytes = text ? GlobalSize(text) : 0;
        const void* src = bytes ? GlobalLock(text) : nullptr;
        if (src) {
            saved = GlobalAlloc(GMEM_MOVEABLE, bytes);
            void* dst = saved ? GlobalLock(saved) : nullptr;
            if (dst) { memcpy(dst, src, bytes); GlobalUnlock(saved); }
            GlobalUnlock(text);
        }
        CloseClipboard();
    }

    const DWORD before = GetClipboardSequenceNumber();
    HWND cmdTo = nullptr; /* Total Commander: internal command, not Ctrl+C */
    {
        WCHAR cls[96]; ClassOf(fg, cls, 96);
        if (!_wcsicmp(cls, L"TTOTAL_CMD")) cmdTo = fg;
    }
    if (cmdTo) {
        /* cm_CopyFullNamesToClip (2018): Ctrl+C copies names WITHOUT paths
           there, so the plain fallback can never resolve them. */
        PostMessageW(cmdTo, WM_COMMAND, MAKEWPARAM(2018, 0), 0);
    } else {
        INPUT inputs[4] = {};
        for (int i = 0; i < 4; ++i) inputs[i].type = INPUT_KEYBOARD;
        inputs[0].ki.wVk = VK_CONTROL;
        inputs[1].ki.wVk = 'C';
        inputs[2].ki.wVk = 'C'; inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;
        inputs[3].ki.wVk = VK_CONTROL; inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(4, inputs, sizeof(INPUT));
    }

    BOOL ok = FALSE;
    const ULONGLONG until = GetTickCount64() + 400;
    while (!ok && GetTickCount64() < until) {
        /* serve only sent messages: the keyboard hook lives on this thread */
        MSG m;
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 20, QS_SENDMESSAGE);
        PeekMessageW(&m, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
        if (GetClipboardSequenceNumber() == before || !OpenClipboard(g_hwndTray)) continue;
        HDROP drop = (HDROP)GetClipboardData(CF_HDROP);
        ok = drop && DragQueryFileW(drop, 0, out, (UINT)cch) > 0;
        /* Everything often puts a single path (or multi-line list) as text. */
        if (!ok) {
            HANDLE text = GetClipboardData(CF_UNICODETEXT);
            const WCHAR* s = text ? (const WCHAR*)GlobalLock(text) : nullptr;
            if (s && s[0]) {
                for (size_t line = 0; s[line] && !ok; ) {
                    WCHAR buf[LONG_PATH];
                    size_t i = 0;
                    while (s[line + i] && s[line + i] != L'\r' && s[line + i] != L'\n'
                           && i + 1 < LONG_PATH) {
                        buf[i] = s[line + i]; ++i;
                    }
                    buf[i] = 0;
                    /* stop after the final line even without a newline */
                    const WCHAR nl = s[line + i];
                    if (buf[0] && (PathFileExistsW(buf) || PathIsUNCW(buf)))
                        ok = wcsncpy_s(out, cch, buf, _TRUNCATE) == 0;
                    if (!nl) break;
                    line += i + (nl == L'\r' && s[line + i + 1] == L'\n' ? 2 : 1);
                }
            }
            if (text) GlobalUnlock(text);
        }
        CloseClipboard();
    }
    /* put the user's clipboard back on every exit path, not only success:
       a failed Ctrl+C must not eat it (1.37 regression) */
    if (saved && OpenClipboard(g_hwndTray)) {
        EmptyClipboard();
        if (SetClipboardData(CF_UNICODETEXT, saved)) saved = nullptr;
        CloseClipboard();
    }
    if (saved) GlobalFree(saved);
    if (ok) {
        TraySetNote(L"");
    } else if (!SelfIsElevated() && WindowIsElevated(fg)) {
        /* keystrokes never reach an elevated target from here (UIPI): say so */
        WCHAR note[160];
        swprintf_s(note, L"%ls %ls", AltManagerLabel(cls), Tr(L"ElevatedNote"));
        TraySetNote(note);
    }
    return ok;
}

/* QuickPeek (yunhuaCN): a fullscreen game/app/presentation must not lose its
   Space keystroke. The desktop (Progman/WorkerW) covers the monitor too but is
   allowed. */
static BOOL IsFullScreenApp(HWND fg)
{
    WCHAR c[96]; ClassOf(fg, c, 96);
    if (!wcscmp(c, L"Progman") || !wcscmp(c, L"WorkerW")) return FALSE;
    HMONITOR mon = MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
    if (!mon) return FALSE;
    MONITORINFO mi = { sizeof(mi) };
    if (!GetMonitorInfoW(mon, &mi)) return FALSE;
    RECT r;
    if (!GetWindowRect(fg, &r)) return FALSE;
    return EqualRect(&r, &mi.rcMonitor);
}

static LRESULT CALLBACK LLKey(int code, WPARAM wp, LPARAM lp)
{
    if (code != HC_ACTION)
        return CallNextHookEx(g_hook, code, wp, lp);

    auto* ks = (KBDLLHOOKSTRUCT*)lp;
    const DWORD vk = ks->vkCode;
    /* every keystroke in the system passes here: leave at once if it is not ours */
    const int zoom = vk == VK_OEM_PLUS || vk == VK_ADD ? 1 : vk == VK_OEM_MINUS || vk == VK_SUBTRACT ? -1 : 0;
    if (vk != VK_SPACE && vk != VK_ESCAPE && vk != VK_LEFT && vk != VK_RIGHT && !(zoom && HookIsOpen() && PreviewActive()))
        return CallNextHookEx(g_hook, code, wp, lp);
    if (ks->flags & LLKHF_INJECTED)
        return CallNextHookEx(g_hook, code, wp, lp);

    static BOOL s_spaceTaken = FALSE; /* we ate the press: eat repeats and release */
    const BOOL down = (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN);
    if (!down) {
        if (vk == VK_SPACE && s_spaceTaken) { s_spaceTaken = FALSE; return 1; }
        return CallNextHookEx(g_hook, code, wp, lp);
    }

    HWND tray = g_hwndTray;
    if (!tray)
        return CallNextHookEx(g_hook, code, wp, lp);
    if (vk == VK_SPACE && s_spaceTaken) {
        if (GetAsyncKeyState(VK_SPACE) & 0x8000) return 1; /* autorepeat */
        s_spaceTaken = FALSE; /* the release got lost (lock screen, UAC) */
    }

    /* Ctrl+Space, Win+Space, Alt+Space... belong to Windows and Explorer.
       Alt+Left/Right stays: it navigates the preview. */
    if (GetAsyncKeyState(VK_CONTROL) < 0 || GetAsyncKeyState(VK_LWIN) < 0 || GetAsyncKeyState(VK_RWIN) < 0
        || (vk == VK_SPACE && (GetAsyncKeyState(VK_MENU) < 0 || GetAsyncKeyState(VK_SHIFT) < 0)))
        return CallNextHookEx(g_hook, code, wp, lp);

    /* Stale "open" flag (viewer crashed / never shown) must not trap Space in hide-only mode. */
    if (HookIsOpen() && !(g_hwndViewer && IsWindowVisible(g_hwndViewer)))
        HookSetOpen(FALSE);

    if (HookIsOpen()) {
        HWND fg = GetForegroundWindow();
        const BOOL viewerFocused = g_hwndViewer && fg == g_hwndViewer;
        if (viewerFocused) {
            if (!PreviewActive()) return CallNextHookEx(g_hook, code, wp, lp);
        } else {
            HWND shellFg = fg;
            if (!IsExplorerOrDesktopHwnd(shellFg) || !shellFg || IsUserTypingText(shellFg))
                return CallNextHookEx(g_hook, code, wp, lp);
        }
        if (zoom) {
            if (!viewerFocused)
                return CallNextHookEx(g_hook, code, wp, lp);
            if (!PostMessageW(tray, WM_ZOOM_PREVIEW, (WPARAM)zoom, 0))
                return CallNextHookEx(g_hook, code, wp, lp);
        } else if (vk == VK_SPACE) {
            if (!PostMessageW(tray, WM_HIDE_PREVIEW, 0, 0))
                return CallNextHookEx(g_hook, code, wp, lp);
            s_spaceTaken = TRUE;
        } else if (vk == VK_ESCAPE) {
            if (!PostMessageW(tray, WM_HIDE_PREVIEW, 0, 0))
                return CallNextHookEx(g_hook, code, wp, lp);
        } else if (!PostMessageW(tray, WM_NAV_FILE, (WPARAM)(vk == VK_LEFT ? -1 : 1), 0)) {
            return CallNextHookEx(g_hook, code, wp, lp);
        }
        return 1;
    }

    if (vk == VK_SPACE) {
        HWND fg = GetForegroundWindow();
        if (fg && IsExplorerOrDesktopHwnd(fg)) {
            if (!IsUserTypingText(fg)) {
                /* Always queue the preview request; tip updates on the tray thread. */
                PostMessageW(tray, WM_SHOW_PREVIEW, (WPARAM)fg, 0);
                s_spaceTaken = TRUE;
                return 1;
            }
        }
    }
    return CallNextHookEx(g_hook, code, wp, lp);
}

/* Install on the tray UI thread (same thread that pumps GetMessage in wWinMain).
   A dedicated hook thread was fragile: if it stalled past the LL-hook timeout,
   Windows silently dropped the hook and Space went straight to Explorer. */
void HookInstall()
{
    if (g_hook) return;
    g_hook = SetWindowsHookExW(WH_KEYBOARD_LL, LLKey, GetModuleHandleW(nullptr), 0);
    if (g_hookThreadH) {
        if (g_hookThread) PostThreadMessageW(g_hookThread, WM_QUIT, 0, 0);
        WaitForSingleObject(g_hookThreadH, 500);
        CloseHandle(g_hookThreadH);
        g_hookThreadH = nullptr;
        g_hookThread = 0;
    }
}

BOOL HookIsInstalled() { return g_hook != nullptr; }
void HookNotifyClosed() { InterlockedExchange(&g_open, FALSE); }
void HookSetOpen(BOOL on) { InterlockedExchange(&g_open, on ? TRUE : FALSE); }

void HookUninstall()
{
    InterlockedExchange(&g_open, FALSE);
    if (g_hook) {
        UnhookWindowsHookEx(g_hook);
        g_hook = nullptr;
    }
    if (g_hookThread) {
        PostThreadMessageW(g_hookThread, WM_QUIT, 0, 0);
        g_hookThread = 0;
    }
    if (g_hookThreadH) {
        WaitForSingleObject(g_hookThreadH, 1000);
        CloseHandle(g_hookThreadH);
        g_hookThreadH = nullptr;
    }
}

