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
#include <shlguid.h>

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

/* Shared: hwnd or its root is an Explorer/Desktop window (no process probe). */
BOOL IsShellExplorerHwnd(HWND hwnd)
{
    if (!hwnd) return FALSE;
    WCHAR c[96]; ClassOf(hwnd, c, 96);
    if (!wcscmp(c, L"Shell_TrayWnd") || !wcscmp(c, L"Shell_SecondaryTrayWnd"))
        return FALSE;
    if (IsExplorerClassName(c)) return TRUE;
    HWND root = GetAncestor(hwnd, GA_ROOT);
    if (root && root != hwnd) {
        ClassOf(root, c, 96);
        if (!wcscmp(c, L"Shell_TrayWnd") || !wcscmp(c, L"Shell_SecondaryTrayWnd"))
            return FALSE;
        if (IsExplorerClassName(c)) return TRUE;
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
    static const WCHAR* edits[] = {
        L"Edit", L"RichEdit20W", L"RichEdit50W", L"RICHEDIT60W", L"RichEditD2DPT",
        L"Scintilla", L"TEdit", L"ComboBox", L"SearchEditBoxWrapperClass",
        L"AutoSuggest", L"REComboBox20W",
        /* Windows 11 XAML address bar and search box */
        L"Windows.UI.Input.InputSite.WindowClass", L"Microsoft.UI.Content.DesktopChildSiteBridge", nullptr
    };
    for (int i = 0; edits[i]; ++i)
        if (!_wcsicmp(c, edits[i])) return TRUE;
    return FALSE;
}

/* ---- selection: PeekIt get_all_files_from_dispatch ---- */

static BOOL PathsFromShellBrowser(IShellBrowser* sb, WCHAR* out, size_t cch)
{
    if (!sb) return FALSE;
    IShellView* psv = nullptr;
    if (FAILED(sb->QueryActiveShellView(&psv)) || !psv)
        return FALSE;

    IFolderView* pfv = nullptr;
    BOOL ok = FALSE;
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
   The active tab is the first ShellTabWindowClass child in z-order. */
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

BOOL GetSelectedPath(WCHAR* out, size_t cch)
{
    if (!out || cch == 0) return FALSE;
    out[0] = 0;
    HWND fg = nullptr;
    if (!IsExplorerOrDesktopActive(&fg) || !fg)
        return FALSE;

    HWND target = GetAncestor(fg, GA_ROOT);
    if (!target) target = fg;

    IShellWindows* psw = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL,
                                IID_IShellWindows, (void**)&psw)) || !psw)
        return FALSE;

    /* Desktop first if FG is desktop */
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
            return ok;
        }
    }

    long count = 0;
    psw->get_Count(&count);

    for (long i = 0; i < count; ++i) {
        VARIANT v; VariantInit(&v);
        v.vt = VT_I4; v.lVal = i;
        IDispatch* disp = nullptr;
        if (FAILED(psw->Item(v, &disp)) || !disp) continue;

        HWND hwnd = HwndOfDispatch(disp);
        BOOL match = (hwnd == target || hwnd == fg
            || (hwnd && GetAncestor(hwnd, GA_ROOT) == target));

        /* only the active tab of the foreground window: previewing (and deleting)
           a file selected somewhere else is worse than doing nothing */
        if (match && IsActiveTab(disp, target)) {
            BOOL ok = PathsFromDispatch(disp, out, cch);
            disp->Release();
            psw->Release();
            return ok;
        }
        disp->Release();
    }

    psw->Release();
    return FALSE;
}

/* ---- hook thread ---- */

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

    if (HookIsOpen()) {
        /* Capture the foreground window once. The previous path queried it
           independently in multiple helpers and the zoom branch for every
           candidate key. Keep the exact ownership policy:
           the viewer handles its own keys unless a Preview Handler owns them;
           otherwise only Explorer/Desktop outside an edit control is ours. */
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
            /* only with the viewer focused: in Explorer these are type-ahead */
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
        HWND fg = nullptr;
        if (IsExplorerOrDesktopActive(&fg) && fg && !IsUserTypingText(fg)
            && !IsFullScreenApp(fg)) {
            /* No COM here — UI thread resolves the path (Peekie / PeekIt).
               Don't eat Space if the tray window is already going away. */
            if (PostMessageW(tray, WM_SHOW_PREVIEW, (WPARAM)fg, 0)) {
                s_spaceTaken = TRUE;
                return 1;
            }
        }
    }
    return CallNextHookEx(g_hook, code, wp, lp);
}

static DWORD WINAPI HookThread(LPVOID)
{
    g_hookThread = GetCurrentThreadId();
    g_hook = SetWindowsHookExW(WH_KEYBOARD_LL, LLKey, GetModuleHandleW(nullptr), 0);
    MSG msg;
    PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE); /* ensure PostThreadMessage works */
    if (g_hookReady) SetEvent(g_hookReady);

    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (g_hook) { UnhookWindowsHookEx(g_hook); g_hook = nullptr; }
    g_hookThread = 0;
    return 0;
}

void HookInstall()
{
    if (g_hookThreadH) {
        const DWORD state = WaitForSingleObject(g_hookThreadH, 0);
        if (state == WAIT_TIMEOUT) return;
        CloseHandle(g_hookThreadH);
        g_hookThreadH = nullptr;
        g_hookThread = 0;
    }
    g_hookReady = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_hookReady) return;
    g_hookThreadH = CreateThread(nullptr, 128 * 1024, HookThread, nullptr, 0, nullptr);
    if (g_hookThreadH) {
        /* HIGHEST is plenty for LL-hook message pumping (the hook timeout
           budget is ~300 ms); TIME_CRITICAL would starve multimedia threads. */
        SetThreadPriority(g_hookThreadH, THREAD_PRIORITY_HIGHEST);
        WaitForSingleObject(g_hookReady, INFINITE);
    }
    CloseHandle(g_hookReady);
    g_hookReady = nullptr;
    if (!g_hookThreadH || !g_hook) {
        if (g_hookThreadH) {
            PostThreadMessageW(g_hookThread, WM_QUIT, 0, 0);
            WaitForSingleObject(g_hookThreadH, INFINITE);
            CloseHandle(g_hookThreadH);
            g_hookThreadH = nullptr;
        }
        g_hookThread = 0;
    }
}

void HookNotifyClosed() { InterlockedExchange(&g_open, FALSE); }
void HookSetOpen(BOOL on) { InterlockedExchange(&g_open, on ? TRUE : FALSE); }

void HookUninstall()
{
    InterlockedExchange(&g_open, FALSE);
    if (g_hookThread)
        PostThreadMessageW(g_hookThread, WM_QUIT, 0, 0);
    if (g_hookThreadH) {
        WaitForSingleObject(g_hookThreadH, INFINITE);
        CloseHandle(g_hookThreadH);
        g_hookThreadH = nullptr;
    }
    g_hookThread = 0;
}
