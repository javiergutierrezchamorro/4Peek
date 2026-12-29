/* 4PeekUpdate.cpp — native, self-contained GitHub Releases updater.
   The downloaded release ZIP is decoded by the same OoxZipEntries/OoxZipMember
   implementation used by 4Peek's archive lister; no second ZIP library is added.

   CHECK: fetch this architecture's continuous-release ZIP over HTTPS.
   VERIFY: inspect the PE machine and VERSIONINFO; never accept an equal/older build.
   STAGE: flush the executable and all language catalogues as .tmp, then atomically
          rename to .new. The running image and user settings are never overwritten.
   APPLY: before the UI exists on the next launch, swap the executable with rollback,
          then promote the staged language catalogues. Relaunch the new image.

   Networking is optional and fail-fast. Automatic checks are opt-out and throttled
   to once every seven days; manual checks always bypass the throttle. */
#include "4Peek.h"
#include "4PeekUpdate.h"
#include "4PeekOoxml.h"
#include <winhttp.h>
#include <winver.h>
#include <vector>
#include <string>
#include <cstring>
#include <ctime>
#include <utility>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "version.lib")
#pragma comment(lib, "delayimp.lib")

#if defined(_M_ARM64) || defined(_M_ARM64EC)
#define UPD_ARCH       L"ARM64"
#define UPD_MEMBER     L"4PeekA64.exe"
#define UPD_MACHINE    0xAA64
#elif defined(_M_X64)
#define UPD_ARCH       L"x64"
#define UPD_MEMBER     L"4Peek64.exe"
#define UPD_MACHINE    0x8664
#else
#define UPD_ARCH       L"x86"
#define UPD_MEMBER     L"4Peek32.exe"
#define UPD_MACHINE    0x014c
#endif
#define UPD_HOST       L"github.com"
#define UPD_PATH       L"/javiergutierrezchamorro/4Peek/releases/download/continuous/4Peek-" UPD_ARCH L".zip"
#define UPD_USER_AGENT L"4Peek/" APP_VERSION
#define UPD_MAX_ZIP    (48u * 1024u * 1024u)
#define UPD_MAX_EXE    (32u * 1024u * 1024u)
#define UPD_MAX_INI    (256u * 1024u)
#define UPD_THROTTLE   (7ull * 24ull * 60ull * 60ull)

static volatile LONG s_running = 0;
static volatile PVOID s_notify = nullptr;
static BOOL s_hasUpdate = FALSE;
static BOOL s_applied = FALSE;
static WCHAR s_result[512] = L"No update check has been run.";
static ULONGLONG s_lastCache = 0;
static BOOL s_lastLoaded = FALSE;

struct UpdatePaths {
    WCHAR exe[LONG_PATH] = {};
    WCHAR dir[LONG_PATH] = {};
    WCHAR exeNew[LONG_PATH] = {};
    WCHAR exeTmp[LONG_PATH] = {};
    WCHAR exeOld[LONG_PATH] = {};
};
static UpdatePaths s_paths;

static bool UpdPathsInit()
{
    if (s_paths.exe[0]) return true;
    WCHAR raw[LONG_PATH] = {};
    DWORD n = GetModuleFileNameW(nullptr, raw, ARRAYSIZE(raw));
    if (!n || n >= ARRAYSIZE(raw)) return false;
    if (!ToLongPath(raw, s_paths.exe, ARRAYSIZE(s_paths.exe)))
        lstrcpynW(s_paths.exe, raw, ARRAYSIZE(s_paths.exe));
    lstrcpynW(s_paths.dir, s_paths.exe, ARRAYSIZE(s_paths.dir));
    WCHAR* slash = wcsrchr(s_paths.dir, L'\\');
    if (!slash) return false;
    *slash = 0;
    if (swprintf_s(s_paths.exeNew, L"%s.new", s_paths.exe) < 0 ||
        swprintf_s(s_paths.exeTmp, L"%s.tmp", s_paths.exe) < 0 ||
        swprintf_s(s_paths.exeOld, L"%s.old", s_paths.exe) < 0)
        return false;
    return true;
}

static ULONGLONG UpdNow()
{
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    const ULONGLONG epoch = 116444736000000000ull;
    return u.QuadPart > epoch ? (u.QuadPart - epoch) / 10000000ull : 0;
}

static bool UpdNameEqual(const std::wstring& a, const WCHAR* b)
{
    return _wcsicmp(a.c_str(), b) == 0;
}

/* Only a flat 4Peek-<locale>.ini member is eligible. No path components. */
static bool UpdIsLocaleName(const std::wstring& n)
{
    const size_t len = n.size();
    if (len < 11 || len > 24 || n.compare(0, 6, L"4Peek-") != 0 ||
        _wcsicmp(n.c_str() + len - 4, L".ini") != 0)
        return false;
    for (size_t i = 6; i < len - 4; ++i) {
        WCHAR c = n[i];
        if (!((c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') ||
              (c >= L'0' && c <= L'9') || c == L'-'))
            return false;
    }
    return true;
}

static void UpdDeleteLocaleStages(const WCHAR* patternSuffix)
{
    WIN32_FIND_DATAW fd;
    WCHAR pattern[LONG_PATH];
    if (swprintf_s(pattern, L"%s\\4Peek-*%s", s_paths.dir, patternSuffix) < 0)
        return;
    HANDLE find = FindFirstFileW(pattern, &fd);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        const std::wstring staged(fd.cFileName);
        if (staged.size() <= 4 || _wcsicmp(staged.c_str() + staged.size() - 4,
                                           patternSuffix + 4) != 0)
            continue;
        const std::wstring base = staged.substr(0, staged.size() - 4);
        if (!UpdIsLocaleName(base)) continue;
        WCHAR path[LONG_PATH];
        if (swprintf_s(path, L"%s\\%s", s_paths.dir, fd.cFileName) >= 0)
            DeleteFileW(path);
    } while (FindNextFileW(find, &fd));
    FindClose(find);
}

static void UpdCleanupLocaleStages()
{
    UpdDeleteLocaleStages(L".ini.new");
    UpdDeleteLocaleStages(L".ini.tmp");
}

static bool UpdPeMachine(const BYTE* p, size_t cb)
{
    if (!p || cb < 0x40 || p[0] != 'M' || p[1] != 'Z') return false;
    const DWORD off = (DWORD)p[0x3c] | ((DWORD)p[0x3d] << 8) |
                      ((DWORD)p[0x3e] << 16) | ((DWORD)p[0x3f] << 24);
    if (off < 0x40 || off > 0x1000 || (size_t)off + 6 > cb) return false;
    return p[off] == 'P' && p[off + 1] == 'E' && !p[off + 2] && !p[off + 3] &&
           ((unsigned)p[off + 4] | ((unsigned)p[off + 5] << 8)) == UPD_MACHINE;
}

/* VERSIONINFO is read from the actual staged file, not trusted from a JSON tag. */
static bool UpdReadVersion(const WCHAR* path, ULONGLONG* quad, WCHAR* text, size_t cch)
{
    if (!path || !path[0] || !quad) return false;
    DWORD ignored = 0;
    const DWORD cb = GetFileVersionInfoSizeW(path, &ignored);
    if (!cb || cb > (1u << 20)) return false;
    try {
        std::vector<BYTE> data(cb);
        if (!GetFileVersionInfoW(path, 0, cb, data.data())) return false;
        VS_FIXEDFILEINFO* fi = nullptr;
        UINT bytes = 0;
        if (!VerQueryValueW(data.data(), L"\\", (LPVOID*)&fi, &bytes) ||
            !fi || bytes < sizeof(VS_FIXEDFILEINFO) || fi->dwSignature != 0xFEEF04BD)
            return false;
        *quad = ((ULONGLONG)fi->dwFileVersionMS << 32) | fi->dwFileVersionLS;
        if (text && cch) {
            swprintf_s(text, cch, L"%u.%u.%u.%u",
                HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS),
                HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS));
        }
        return true;
    } catch (...) {
        return false; /* VERSIONINFO allocation failure must not abort startup */
    }
}

static bool UpdWriteFile(const WCHAR* path, const void* bytes, size_t cb)
{
    if (!path || !bytes || !cb || cb > 0xFFFFFFFFu) return false;
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const BYTE* p = (const BYTE*)bytes;
    size_t left = cb;
    bool ok = true;
    while (left) {
        DWORD ask = (DWORD)(left > 1u << 20 ? 1u << 20 : left);
        DWORD wrote = 0;
        if (!WriteFile(h, p, ask, &wrote, nullptr) || !wrote) { ok = false; break; }
        p += wrote;
        left -= wrote;
    }
    if (ok) ok = FlushFileBuffers(h) != FALSE;
    CloseHandle(h);
    return ok;
}

static bool UpdStageBytes(const WCHAR* dstNew, const void* bytes, size_t cb)
{
    WCHAR tmp[LONG_PATH];
    const size_t n = wcslen(dstNew);
    if (n < 5 || n + 1 >= ARRAYSIZE(tmp) || _wcsicmp(dstNew + n - 4, L".new"))
        return false;
    lstrcpynW(tmp, dstNew, ARRAYSIZE(tmp));
    memcpy(tmp + n - 4, L".tmp", sizeof(WCHAR) * 5);
    if (!UpdWriteFile(tmp, bytes, cb)) { DeleteFileW(tmp); return false; }
    if (!MoveFileExW(tmp, dstNew, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp);
        return false;
    }
    return true;
}

struct UpdateZipMemory { const BYTE* p; size_t cb; };
static bool UpdZipRead(void* ctx, unsigned long long off, void* dst, size_t cb)
{
    const UpdateZipMemory* m = (const UpdateZipMemory*)ctx;
    if (!m || off > m->cb || cb > m->cb - (size_t)off) return false;
    if (cb) memcpy(dst, m->p + (size_t)off, cb);
    return true;
}

struct HttpHandles {
    HINTERNET session = nullptr, connection = nullptr, request = nullptr;
    ~HttpHandles() {
        if (request) WinHttpCloseHandle(request);
        if (connection) WinHttpCloseHandle(connection);
        if (session) WinHttpCloseHandle(session);
    }
};

static bool UpdFetch(std::vector<BYTE>& body)
{
    HttpHandles h;
    h.session = WinHttpOpen(UPD_USER_AGENT, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!h.session) return false;
    WinHttpSetTimeouts(h.session, 3000, 5000, 10000, 10000);
    DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    if (!WinHttpSetOption(h.session, WINHTTP_OPTION_REDIRECT_POLICY,
                          &redirectPolicy, sizeof(redirectPolicy))) return false;
    h.connection = WinHttpConnect(h.session, UPD_HOST, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!h.connection) return false;
    h.request = WinHttpOpenRequest(h.connection, L"GET", UPD_PATH, nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!h.request || !WinHttpSendRequest(h.request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
        WINHTTP_NO_REQUEST_DATA, 0, 0, 0) || !WinHttpReceiveResponse(h.request, nullptr))
        return false;
    DWORD status = 0, statusBytes = sizeof(status);
    if (!WinHttpQueryHeaders(h.request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusBytes, WINHTTP_NO_HEADER_INDEX) || status != 200)
        return false;

    for (;;) {
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(h.request, &available)) return false;
        if (!available) break;
        if (available > UPD_MAX_ZIP || body.size() > UPD_MAX_ZIP - available) return false;
        const size_t old = body.size();
        body.resize(old + available);
        DWORD got = 0;
        if (!WinHttpReadData(h.request, body.data() + old, available, &got) || !got) return false;
        body.resize(old + got);
    }
    return !body.empty();
}

static DWORD WINAPI UpdThreadProc(LPVOID parameter)
{
    const BOOL manual = (BOOL)(INT_PTR)parameter;
    BOOL answered = FALSE;
    s_hasUpdate = FALSE;
    lstrcpynW(s_result, L"The update check failed (network or server error).", ARRAYSIZE(s_result));
    try {
        std::vector<BYTE> zip;
        if (!UpdFetch(zip)) goto done;
        answered = TRUE;
        {
            UpdateZipMemory mem = { zip.data(), zip.size() };
            std::vector<OoxZipEntry> entries;
            if (!OoxZipEntries(UpdZipRead, &mem, mem.cb, entries)) {
                lstrcpynW(s_result, L"The update package is invalid or damaged.", ARRAYSIZE(s_result));
                goto done;
            }
            int exeCount = 0;
            int localeCount = 0;
            unsigned long long exeSize = 0;
            for (const auto& e : entries) {
                if (e.isDir) continue;
                if (UpdNameEqual(e.name, UPD_MEMBER)) { ++exeCount; exeSize = e.size; }
                if (UpdIsLocaleName(e.name)) ++localeCount;
            }
            if (exeCount != 1 || localeCount < 1 || localeCount > 64 ||
                exeSize == 0 || exeSize > UPD_MAX_EXE) {
                lstrcpynW(s_result, L"The update package is missing files for this architecture or its language catalogues.", ARRAYSIZE(s_result));
                goto done;
            }
            std::string exeData;
            if (!OoxZipMember(UpdZipRead, &mem, mem.cb, UPD_MEMBER, exeData) ||
                exeData.empty() || exeData.size() > UPD_MAX_EXE ||
                !UpdPeMachine((const BYTE*)exeData.data(), exeData.size())) {
                lstrcpynW(s_result, L"The downloaded executable failed its architecture/PE validation.", ARRAYSIZE(s_result));
                goto done;
            }
            ULONGLONG localVersion = 0;
            WCHAR localText[32] = {};
            if (!UpdReadVersion(s_paths.exe, &localVersion, localText, ARRAYSIZE(localText))) {
                lstrcpynW(s_result, L"Could not read the installed 4Peek version information.", ARRAYSIZE(s_result));
                goto done;
            }
            /* Stage the executable temporarily so Windows can parse its VERSIONINFO. */
            if (!UpdWriteFile(s_paths.exeTmp, exeData.data(), exeData.size())) {
                lstrcpynW(s_result, L"Could not write the update (the 4Peek folder may be read-only).", ARRAYSIZE(s_result));
                goto done;
            }
            ULONGLONG remoteVersion = 0;
            WCHAR remoteText[32] = {};
            if (!UpdReadVersion(s_paths.exeTmp, &remoteVersion, remoteText, ARRAYSIZE(remoteText))) {
                DeleteFileW(s_paths.exeTmp);
                lstrcpynW(s_result, L"The downloaded executable has no valid version resource.", ARRAYSIZE(s_result));
                goto done;
            }
            if (remoteVersion <= localVersion) {
                DeleteFileW(s_paths.exeTmp);
                swprintf_s(s_result, L"4Peek is up to date (installed version %s).", localText);
                goto done;
            }

            std::vector<std::pair<std::wstring, std::string>> locales;
            locales.reserve((size_t)localeCount);
            for (const auto& e : entries) {
                if (e.isDir || !UpdIsLocaleName(e.name)) continue;
                for (const auto& old : locales) {
                    if (_wcsicmp(old.first.c_str(), e.name.c_str()) == 0) {
                        DeleteFileW(s_paths.exeTmp);
                        lstrcpynW(s_result, L"The update contains duplicate language catalogues.", ARRAYSIZE(s_result));
                        goto done;
                    }
                }
                std::string bytes;
                if (e.size == 0 || e.size > UPD_MAX_INI ||
                    !OoxZipMember(UpdZipRead, &mem, mem.cb, e.name, bytes) ||
                    bytes.empty() || bytes.size() > UPD_MAX_INI) {
                    DeleteFileW(s_paths.exeTmp);
                    lstrcpynW(s_result, L"A language catalogue in the update is invalid.", ARRAYSIZE(s_result));
                    goto done;
                }
                locales.emplace_back(e.name, std::move(bytes));
            }

            /* Stage every catalogue first. The EXE .new is the commit marker and is
               published last, so startup can never apply a half-staged update. */
            for (const auto& item : locales) {
                WCHAR dst[LONG_PATH];
                if (swprintf_s(dst, L"%s\\%s.new", s_paths.dir, item.first.c_str()) < 0 ||
                    !UpdStageBytes(dst, item.second.data(), item.second.size())) {
                    UpdCleanupLocaleStages();
                    DeleteFileW(s_paths.exeTmp);
                    lstrcpynW(s_result, L"Could not stage all update files; no update was committed.", ARRAYSIZE(s_result));
                    goto done;
                }
            }
            if (!MoveFileExW(s_paths.exeTmp, s_paths.exeNew,
                             MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                UpdCleanupLocaleStages();
                DeleteFileW(s_paths.exeTmp);
                lstrcpynW(s_result, L"Could not stage the executable update.", ARRAYSIZE(s_result));
                goto done;
            }
            s_hasUpdate = TRUE;
            swprintf_s(s_result, L"Version %s is ready. Restart 4Peek to install the update.", remoteText);
        }
    } catch (...) {
        DeleteFileW(s_paths.exeTmp);
        if (!s_hasUpdate) UpdCleanupLocaleStages();
        lstrcpynW(s_result, L"The update could not be processed (not enough memory or invalid data).", ARRAYSIZE(s_result));
    }

done:
    {
        HWND notify = (HWND)InterlockedCompareExchangePointer(&s_notify, nullptr, nullptr);
        if (!notify || !PostMessageW(notify, WM_APP_UPDATE_DONE, (WPARAM)manual, (LPARAM)answered))
            InterlockedExchange(&s_running, 0);
    }
    return 0;
}

void UpdateSetNotifyWindow(HWND hwnd)
{
    InterlockedExchangePointer(&s_notify, hwnd);
}

BOOL UpdateStart(BOOL manual)
{
    if (!UpdPathsInit()) {
        lstrcpynW(s_result, L"Could not locate the 4Peek installation folder.", ARRAYSIZE(s_result));
        return FALSE;
    }
    if (GetFileAttributesW(s_paths.exeNew) != INVALID_FILE_ATTRIBUTES) {
        lstrcpynW(s_result, L"A downloaded update is ready. Restart 4Peek to install it.", ARRAYSIZE(s_result));
        return FALSE;
    }
    if (!manual && !UpdateAutoDue()) return FALSE;
    if (InterlockedCompareExchange(&s_running, 1, 0) != 0) return FALSE;
    s_hasUpdate = FALSE;
    lstrcpynW(s_result, L"Checking for updates...", ARRAYSIZE(s_result));
    HANDLE thread = CreateThread(nullptr, 0, UpdThreadProc, (LPVOID)(INT_PTR)(manual ? 1 : 0), 0, nullptr);
    if (!thread) {
        InterlockedExchange(&s_running, 0);
        lstrcpynW(s_result, L"Could not start the update check.", ARRAYSIZE(s_result));
        return FALSE;
    }
    CloseHandle(thread);
    return TRUE;
}

BOOL UpdateIsRunning() { return InterlockedCompareExchange(&s_running, 0, 0) != 0; }
BOOL UpdateHasStagedUpdate() { return s_hasUpdate || (UpdPathsInit() && GetFileAttributesW(s_paths.exeNew) != INVALID_FILE_ATTRIBUTES); }
const WCHAR* UpdateGetResult() { return s_result; }

ULONGLONG UpdateLastCheckTime()
{
    if (!s_lastLoaded) {
        WCHAR ini[LONG_PATH], value[32] = L"0";
        const DWORD got = GetModuleFileNameW(nullptr, ini, ARRAYSIZE(ini));
        if (!got || got >= ARRAYSIZE(ini)) { s_lastLoaded = TRUE; return 0; }
        WCHAR* slash = wcsrchr(ini, L'\\');
        if (slash) {
            *slash = 0;
            wcscat_s(ini, L"\\4Peek.ini");
            GetPrivateProfileStringW(L"Settings", L"LastUpdateCheck", L"0", value, ARRAYSIZE(value), ini);
            s_lastCache = _wtoi64(value) > 0 ? (ULONGLONG)_wtoi64(value) : 0;
        }
        s_lastLoaded = TRUE;
    }
    return s_lastCache;
}

BOOL UpdateAutoDue()
{
    if (!g_settings.UpdateCheck) return FALSE;
    const ULONGLONG last = UpdateLastCheckTime();
    const ULONGLONG now = UpdNow();
    return !last || last > now || now - last >= UPD_THROTTLE;
}

void UpdateNoteCheckDone(BOOL answered)
{
    InterlockedExchange(&s_running, 0);
    if (!answered) return; /* network failures do not consume the 7-day interval */
    const ULONGLONG now = UpdNow();
    WCHAR ini[LONG_PATH], value[32];
    const DWORD got = GetModuleFileNameW(nullptr, ini, ARRAYSIZE(ini));
    if (!got || got >= ARRAYSIZE(ini)) return;
    WCHAR* slash = wcsrchr(ini, L'\\');
    if (!slash) return;
    *slash = 0;
    wcscat_s(ini, L"\\4Peek.ini");
    swprintf_s(value, L"%llu", now);
    WritePrivateProfileStringW(L"Settings", L"LastUpdateCheck", value, ini);
    s_lastCache = now;
    s_lastLoaded = TRUE;
}

/* Promote only a strictly newer, correctly built image. On any failed rename the
   old executable is restored; language files are applied only after the EXE swap. */
void UpdateApplyStaged()
{
    if (!UpdPathsInit()) return;
    DeleteFileW(s_paths.exeOld); /* retire the previous rollback image if possible */
    if (GetFileAttributesW(s_paths.exeNew) == INVALID_FILE_ATTRIBUTES) {
        DeleteFileW(s_paths.exeTmp);
        UpdCleanupLocaleStages(); /* no EXE commit marker: discard abandoned catalogue stages */
        return;
    }
    ULONGLONG currentVersion = 0, newVersion = 0;
    if (!UpdReadVersion(s_paths.exe, &currentVersion, nullptr, 0) ||
        !UpdReadVersion(s_paths.exeNew, &newVersion, nullptr, 0) ||
        newVersion <= currentVersion) {
        DeleteFileW(s_paths.exeNew);
        DeleteFileW(s_paths.exeTmp);
        UpdCleanupLocaleStages();
        return;
    }
    /* Validate the actual staged file's PE machine before swapping it in. */
    HANDLE h = CreateFileW(s_paths.exeNew, GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    bool peOk = false;
    if (h != INVALID_HANDLE_VALUE) {
        BYTE head[0x1006] = {};
        DWORD got = 0;
        if (ReadFile(h, head, sizeof(head), &got, nullptr) && got >= 0x40)
            peOk = UpdPeMachine(head, got);
        CloseHandle(h);
    }
    if (!peOk) { DeleteFileW(s_paths.exeNew); UpdCleanupLocaleStages(); return; }

    if (!MoveFileExW(s_paths.exe, s_paths.exeOld, 0))
        return; /* AV/indexer may temporarily hold the current executable */
    if (!MoveFileExW(s_paths.exeNew, s_paths.exe, MOVEFILE_WRITE_THROUGH)) {
        MoveFileExW(s_paths.exeOld, s_paths.exe, MOVEFILE_REPLACE_EXISTING);
        return;
    }
    s_applied = TRUE;

    WIN32_FIND_DATAW fd;
    WCHAR pattern[LONG_PATH];
    if (swprintf_s(pattern, L"%s\\4Peek-*.ini.new", s_paths.dir) >= 0) {
        HANDLE find = FindFirstFileW(pattern, &fd);
        if (find != INVALID_HANDLE_VALUE) {
            do {
                const std::wstring staged(fd.cFileName);
                if (staged.size() <= 4 || _wcsicmp(staged.c_str() + staged.size() - 4, L".new")) continue;
                const std::wstring name = staged.substr(0, staged.size() - 4);
                if (!UpdIsLocaleName(name)) continue;
                WCHAR src[LONG_PATH], dst[LONG_PATH];
                if (swprintf_s(src, L"%s\\%s", s_paths.dir, fd.cFileName) < 0) continue;
                lstrcpynW(dst, src, ARRAYSIZE(dst));
                const size_t n = wcslen(dst);
                if (n > 4 && _wcsicmp(dst + n - 4, L".new") == 0) {
                    dst[n - 4] = 0;
                    MoveFileExW(src, dst, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
                }
            } while (FindNextFileW(find, &fd));
            FindClose(find);
        }
    }
    if (swprintf_s(pattern, L"%s\\4Peek-*.ini.tmp", s_paths.dir) >= 0) {
        HANDLE find = FindFirstFileW(pattern, &fd);
        if (find != INVALID_HANDLE_VALUE) {
            do {
                const std::wstring staged(fd.cFileName);
                if (staged.size() <= 4 || _wcsicmp(staged.c_str() + staged.size() - 4, L".tmp")) continue;
                if (!UpdIsLocaleName(staged.substr(0, staged.size() - 4))) continue;
                WCHAR tmp[LONG_PATH];
                if (swprintf_s(tmp, L"%s\\%s", s_paths.dir, fd.cFileName) >= 0) DeleteFileW(tmp);
            } while (FindNextFileW(find, &fd));
            FindClose(find);
        }
    }
    DeleteFileW(s_paths.exeTmp);
}

BOOL UpdateRestartIfApplied()
{
    if (!s_applied) return FALSE;
    WCHAR command[LONG_PATH] = {};
    WCHAR current[LONG_PATH] = {};
    lstrcpynW(command, GetCommandLineW(), ARRAYSIZE(command));
    const DWORD n = GetModuleFileNameW(nullptr, current, ARRAYSIZE(current));
    if (!n || n >= ARRAYSIZE(current)) return FALSE;
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi = {};
    if (CreateProcessW(current, command, nullptr, nullptr, FALSE, 0, nullptr,
                       s_paths.dir, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return TRUE;
    }
    /* The replacement could not be launched; restore the old image on disk. */
    WCHAR failed[LONG_PATH];
    if (swprintf_s(failed, L"%s.failed", s_paths.exe) >= 0) {
        MoveFileExW(s_paths.exe, failed, MOVEFILE_REPLACE_EXISTING);
        MoveFileExW(s_paths.exeOld, s_paths.exe, MOVEFILE_REPLACE_EXISTING);
        DeleteFileW(failed);
    }
    s_applied = FALSE;
    return FALSE;
}
