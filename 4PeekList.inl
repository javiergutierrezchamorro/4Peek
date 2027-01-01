/*
 * 4PeekList.inl — folder / archive lister with the Windows 11 Explorer
 * "Details" look: breadcrumb address bar, shell icons, sortable and resizable
 * columns, status bar. Included by 4PeekViewer.cpp.
 */

static void ListNavigate(HWND hwnd, const WCHAR* path); /* defined after Load */
static void LoadZipCard(const WCHAR* path);

/* change folder inside the open archive */
static void ListZipGo(HWND hwnd, const WCHAR* dir, size_t len)
{
    WCHAR d[MAX_PATH];
    /* joined paths can exceed MAX_PATH: an explicit count that does not fit
       trips the CRT invalid-parameter handler instead of truncating */
    wcsncpy_s(d, dir, MinVal(len, (size_t)MAX_PATH - 1));
    wcsncpy_s(g_zipDir, d, _TRUNCATE);
    g_fldScroll = 0;
    LoadZipCard(g_path);
    InvalidateRect(hwnd, nullptr, FALSE);
}

static const int LST_N = 4, LST_MINW = 48;
static int  g_lcW[LST_N] = { 0, 140, 150, 90 }; /* 96-dpi px; [0] = 0: fill the window */
static BOOL g_colLoaded = FALSE;
static int  g_listSX = 0, g_sortCol = 0, g_sortDir = 1;
static int  g_colDrag = -1, g_colDragX = 0, g_colDragW = 0, g_hdrHot = -1, g_crumbHot = -1;
static HIMAGELIST g_sysIcons = nullptr;
static volatile LONG g_zipExtractSeq = 0;

struct ListTypeInfo { int icon; WCHAR type[96]; };
/* Shell type and small-icon indices depend on extension, not on each filename.
   Cache them across folders so a 2,000-entry directory only queries each type once. */
static std::unordered_map<std::wstring, ListTypeInfo> g_listTypeCache;

struct Crumb { WCHAR label[MAX_PATH]; int pathLen, zipLen; RECT rc; };
static Crumb g_crumb[40];
static int   g_crumbN = 0, g_pcIcon = 0;

static int Px(int v) { return MulDiv(v, g_dpi, 96); }

struct ListGeo { int crumbB, hdrB, statusT, rowH, x[LST_N + 1]; };

static ListGeo ListLayout(const RECT& cr)
{
    ListGeo g;
    g.crumbB = cr.top + Px(40);
    g.hdrB = g.crumbB + Px(30);
    g.statusT = cr.bottom - Px(24);
    g.rowH = MaxVal(1, Px(26));
    int w[LST_N], rest = 0;
    for (int i = 1; i < LST_N; ++i) { w[i] = Px(g_lcW[i]); rest += w[i]; }
    w[0] = g_lcW[0] ? Px(g_lcW[0]) : MaxVal(Px(220), (int)(cr.right - cr.left) - rest - Px(24));
    g.x[0] = cr.left + Px(8) - g_listSX;
    for (int i = 0; i < LST_N; ++i) g.x[i + 1] = g.x[i] + w[i];
    return g;
}

static int ListRows(const ListGeo& g) { return MaxVal(1, (g.statusT - g.hdrB) / g.rowH); }

static void ListClamp(HWND hwnd)
{
    const RECT cr = ContentRect(hwnd);
    const ListGeo g = ListLayout(cr);
    g_fldScroll = MaxVal(0, MinVal(g_fldScroll, MaxVal(0, g_listN - ListRows(g))));
    const int total = g.x[LST_N] - g.x[0] + Px(16);
    g_listSX = MaxVal(0, MinVal(g_listSX, MaxVal(0, total - (int)(cr.right - cr.left))));
}

static int ListRowAt(const POINT& pt, const RECT& cr)
{
    const ListGeo g = ListLayout(cr);
    if (pt.y < g.hdrB || pt.y >= g.statusT) return -1;
    const int r = g_fldScroll + (pt.y - g.hdrB) / g.rowH;
    return r >= 0 && r < g_listN ? r : -1;
}

static void ListInvalidateRow(HWND hwnd, int i)
{
    if (i < 0 || !g_list) return;
    const RECT cr = ContentRect(hwnd);
    const ListGeo g = ListLayout(cr);
    const int y = g.hdrB + (i - g_fldScroll) * g.rowH;
    RECT rr = { cr.left, y, cr.right, y + g.rowH };
    InvalidateRect(hwnd, &rr, FALSE);
}

static void ListMoveSel(HWND hwnd, int d)
{
    if (!g_listN) return;
    const int old = g_listSel;
    if (g_listSel < 0) g_listSel = d > 0 ? 0 : g_listN - 1;
    else g_listSel = MaxVal(0, MinVal(g_listN - 1, g_listSel + d));
    const int rows = ListRows(ListLayout(ContentRect(hwnd)));
    const int oldScroll = g_fldScroll;
    if (g_listSel < g_fldScroll) g_fldScroll = g_listSel;
    if (g_listSel >= g_fldScroll + rows) g_fldScroll = g_listSel - rows + 1;
    ListClamp(hwnd);
    if (g_fldScroll != oldScroll)
        InvalidateContent(hwnd); /* scrolled: rows moved under the frozen bands */
    else { /* keyboard walk: two row bands instead of the whole content */
        ListInvalidateRow(hwnd, old);
        ListInvalidateRow(hwnd, g_listSel);
    }
}

static int __cdecl ListCmp(const void* a, const void* b)
{
    const ListEntry* x = (const ListEntry*)a;
    const ListEntry* y = (const ListEntry*)b;
    int c = (int)y->isDir - (int)x->isDir; /* folders first (last when descending) */
    if (!c) {
        if (g_sortCol == 1) c = CompareFileTime(&x->mtime, &y->mtime);
        else if (g_sortCol == 2) c = _wcsicmp(x->type, y->type);
        else if (g_sortCol == 3) c = x->size < y->size ? -1 : x->size > y->size;
        if (!c) c = StrCmpLogicalW(x->name, y->name); /* 2 before 10, like Explorer */
    }
    return c * g_sortDir;
}

static void ListSort()
{
    if (g_listN > 1) qsort(g_list, (size_t)g_listN, sizeof(ListEntry), ListCmp);
}

static void ListDate(const FILETIME* ft, WCHAR* out, int cch)
{
    out[0] = 0;
    FILETIME lt; SYSTEMTIME st;
    if ((!ft->dwLowDateTime && !ft->dwHighDateTime) || !FileTimeToLocalFileTime(ft, &lt) ||
        !FileTimeToSystemTime(&lt, &st)) return;
    WCHAR d[40], t[20];
    if (GetDateFormatW(LOCALE_USER_DEFAULT, DATE_SHORTDATE, &st, nullptr, d, 40) &&
        GetTimeFormatW(LOCALE_USER_DEFAULT, TIME_NOSECONDS, &st, nullptr, t, 20))
        swprintf_s(out, cch, L"%s %s", d, t);
}

/* address bar segments: This PC > drive > folders > [archive] */
static void ListBuildCrumbs()
{
    g_crumbN = 0;
    SHFILEINFOW sfi = {};
    PIDLIST_ABSOLUTE pc = nullptr;
    if (SUCCEEDED(SHGetKnownFolderIDList(FOLDERID_ComputerFolder, 0, nullptr, &pc))) {
        if (SHGetFileInfoW((LPCWSTR)pc, 0, &sfi, sizeof(sfi),
                           SHGFI_PIDL | SHGFI_DISPLAYNAME | SHGFI_SYSICONINDEX | SHGFI_SMALLICON)) {
            g_pcIcon = sfi.iIcon;
            wcsncpy_s(g_crumb[0].label, sfi.szDisplayName, _TRUNCATE);
            g_crumb[0].pathLen = 0;
            g_crumbN = 1;
        }
        CoTaskMemFree(pc);
    }
    const WCHAR* root = PathSkipRootW(g_path);
    int at = 0;
    const int len = (int)wcslen(g_path);
    while (at < len && g_crumbN < 40) {
        int end = at;
        if (!at && root && root > g_path) end = (int)(root - g_path);
        else while (end < len && g_path[end] != L'\\') ++end;
        Crumb& c = g_crumb[g_crumbN];
        c.pathLen = end;
        c.zipLen = 0;
        wcsncpy_s(c.label, g_path + at, MinVal(end - at, MAX_PATH - 1));
        if (!at && c.label[1] == L':') { /* "Label (D:)" */
            if (SHGetFileInfoW(c.label, 0, &sfi, sizeof(sfi), SHGFI_DISPLAYNAME))
                wcsncpy_s(c.label, sfi.szDisplayName, _TRUNCATE);
        } else {
            const size_t l = wcslen(c.label);
            if (l && c.label[l - 1] == L'\\') c.label[l - 1] = 0;
        }
        if (c.label[0]) ++g_crumbN;
        at = end;
        while (at < len && g_path[at] == L'\\') ++at;
    }
    for (int from = 0; g_listZip && g_zipDir[from] && g_crumbN < 40;) {
        int end = from;
        while (g_zipDir[end] && g_zipDir[end] != L'/') ++end;
        Crumb& c = g_crumb[g_crumbN++];
        wcsncpy_s(c.label, g_zipDir + from, end - from);
        c.pathLen = len;
        c.zipLen = end + 1;
        from = end + 1;
    }
}

/* everything painting needs, computed once per load */
static void ListPrepare()
{
    if (!g_colLoaded) { ListColsLoad(g_lcW, LST_N); g_colLoaded = TRUE; }
    g_listSX = 0; g_sortCol = 0; g_sortDir = 1; g_hdrHot = g_crumbHot = -1; g_colDrag = -1;
    for (int i = 0; i < g_listN; ++i) {
        ListEntry& e = g_list[i];
        std::wstring key(1, e.isDir ? L'D' : L'F');
        const WCHAR* ext = e.isDir ? L"" : PathFindExtensionW(e.name);
        if (ext && *ext) {
            key += ext;
            CharLowerBuffW(&key[1], (DWORD)(key.size() - 1));
        }
        auto it = g_listTypeCache.find(key);
        if (it == g_listTypeCache.end()) {
            SHFILEINFOW sfi = {};
            WCHAR sample[MAX_PATH] = {};
            if (e.isDir) {
                wcscpy_s(sample, L"folder");
            } else {
                wcscpy_s(sample, L"file");
                if (ext && *ext) wcsncat_s(sample, ext, _TRUNCATE);
            }
            g_sysIcons = (HIMAGELIST)SHGetFileInfoW(sample,
                e.isDir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL, &sfi, sizeof(sfi),
                SHGFI_USEFILEATTRIBUTES | SHGFI_SYSICONINDEX | SHGFI_SMALLICON | SHGFI_TYPENAME);
            ListTypeInfo info = {};
            info.icon = sfi.iIcon;
            wcsncpy_s(info.type, sfi.szTypeName, _TRUNCATE);
            it = g_listTypeCache.emplace(key, info).first;
        }
        e.icon = it->second.icon;
        wcsncpy_s(e.type, it->second.type, _TRUNCATE);
        ListDate(&e.mtime, e.date, _countof(e.date));
        e.sizeS[0] = 0;
        if (!e.isDir) StrFormatByteSizeW((LONGLONG)e.size, e.sizeS, _countof(e.sizeS));
    }
    ListSort();
    ListBuildCrumbs();
}

/* ZIP members are extracted to %TEMP%\4Peek\<pid>_<n>. Remove the ones older
   than a day: a newer one may still be open in another program. */
static void ZipTempPurge()
{
    WCHAR tmp[MAX_PATH], root[MAX_PATH], pat[MAX_PATH], dir[MAX_PATH], file[MAX_PATH];
    if (!GetTempPathW(_countof(tmp), tmp) || !PathCombineW(root, tmp, L"4Peek") ||
        !PathCombineW(pat, root, L"*")) return;
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    const ULONGLONG limit = (((ULONGLONG)now.dwHighDateTime << 32) | now.dwLowDateTime) - 864000000000ull;
    WIN32_FIND_DATAW d, f;
    const HANDLE hd = FindFirstFileW(pat, &d);
    if (hd == INVALID_HANDLE_VALUE) return;
    do {
        const ULONGLONG t = ((ULONGLONG)d.ftLastWriteTime.dwHighDateTime << 32) | d.ftLastWriteTime.dwLowDateTime;
        /* plain directories only: never follow a junction out of the folder */
        if (!(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
            || d.cFileName[0] == L'.' || t > limit || !PathCombineW(dir, root, d.cFileName)
            || !PathCombineW(pat, dir, L"*")) continue;
        const HANDLE hf = FindFirstFileW(pat, &f);
        if (hf != INVALID_HANDLE_VALUE) {
            do {
                if (!(f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && PathCombineW(file, dir, f.cFileName))
                    DeleteFileW(file);
            } while (FindNextFileW(hf, &f));
            FindClose(hf);
        }
        RemoveDirectoryW(dir);
    } while (FindNextFileW(hd, &d));
    FindClose(hd);
}

/* stored members (ISO extents, CHM section 0) stream to disk in 1 MiB
   chunks instead of paying a full-member memory copy */
static BOOL StreamExtentToFile(HANDLE h, unsigned long long off,
                               unsigned long long len, const WCHAR* dst)
{
    HANDLE f = CreateFileW(dst, GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                           FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (f == INVALID_HANDLE_VALUE) return FALSE;
    LARGE_INTEGER p; p.QuadPart = (LONGLONG)off;
    BOOL ok = SetFilePointerEx(h, p, nullptr, FILE_BEGIN) != 0;
    BYTE* buf = ok ? (BYTE*)HeapAlloc(GetProcessHeap(), 0, 1u << 20) : nullptr;
    ok = ok && buf;
    unsigned long long done = 0;
    while (ok && done < len) {
        const DWORD ask = (DWORD)MinVal(len - done, (ULONGLONG)(1u << 20));
        DWORD got = 0, written = 0;
        ok = ReadFile(h, buf, ask, &got, nullptr) && got == ask &&
             WriteFile(f, buf, got, &written, nullptr) && written == got;
        done += got;
    }
    HeapFree(GetProcessHeap(), 0, buf);
    CloseHandle(f);
    if (!ok) DeleteFileW(dst);
    return ok;
}

/* Open a list row inside 4Peek. ZIP members are extracted to a private,
   uniquely named temporary directory so the normal preview pipeline can read
   the original extension without launching the associated application. */

static void OpenListItem(HWND hwnd, int i)
{
    if (!g_list || i < 0 || i >= g_listN) return;
    const ListEntry& e = g_list[i];
    if (!g_listZip) {
        WCHAR p[LONG_PATH];
        wcsncpy_s(p, g_path, _TRUNCATE);
        const size_t baseLen = wcslen(p), nameLen = wcslen(e.name);
        const BOOL addSlash = baseLen && p[baseLen - 1] != L'\\' && p[baseLen - 1] != L'/';
        if (baseLen + (addSlash ? 1u : 0u) + nameLen >= _countof(p)) return;
        size_t at = baseLen;
        if (addSlash) p[at++] = L'\\';
        memcpy(p + at, e.name, (nameLen + 1) * sizeof(WCHAR));
        ListNavigate(hwnd, p);
        return;
    }

    const std::wstring member = std::wstring(g_zipDir) + e.name;
    if (e.isDir) {
        const std::wstring d = member + L'/';
        ListZipGo(hwnd, d.c_str(), d.size());
        return;
    }
    if (e.size > (256ull << 20)) return;

    WCHAR tmp[MAX_PATH], root[MAX_PATH], dir[MAX_PATH], dst[MAX_PATH], name[MAX_PATH];
    if (!GetTempPathW(_countof(tmp), tmp)) return;
    if (!PathCombineW(root, tmp, L"4Peek")) return;
    if (!CreateDirectoryW(root, nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return;

    BOOL madeDir = FALSE;
    for (int attempt = 0; attempt < 32; ++attempt) {
        const LONG seq = InterlockedIncrement(&g_zipExtractSeq);
        swprintf_s(dir, L"%s\\%lu_%ld", root, GetCurrentProcessId(), seq);
        if (CreateDirectoryW(dir, nullptr)) { madeDir = TRUE; break; }
        if (GetLastError() != ERROR_ALREADY_EXISTS) return;
    }
    if (!madeDir) return;

    const WCHAR* baseName = PathFindFileNameW(e.name);
    wcsncpy_s(name, baseName && *baseName ? baseName : L"archive-item", _TRUNCATE);
    for (WCHAR* ch = name; *ch; ++ch)
        if (*ch < 32 || wcschr(L"<>:\"/\\|?*", *ch)) *ch = L'_';
    size_t nameLen = wcslen(name);
    while (nameLen && (name[nameLen - 1] == L'.' || name[nameLen - 1] == L' '))
        name[--nameLen] = 0;
    if (!nameLen || !wcscmp(name, L".") || !wcscmp(name, L".."))
        wcscpy_s(name, L"archive-item");

    /* Windows reserves DOS device basenames even when an extension is present. */
    size_t stemLen = 0;
    while (stemLen < nameLen && name[stemLen] != L'.') ++stemLen;
    while (stemLen && (name[stemLen - 1] == L'.' || name[stemLen - 1] == L' ')) --stemLen;
    WCHAR stem[16] = {};
    if (stemLen < _countof(stem)) memcpy(stem, name, stemLen * sizeof(WCHAR));
    const BOOL numberedDevice = stemLen == 4 && stem[3] >= L'1' && stem[3] <= L'9' &&
        (!_wcsnicmp(stem, L"COM", 3) || !_wcsnicmp(stem, L"LPT", 3));
    const BOOL reservedDevice = numberedDevice || !_wcsicmp(stem, L"CON") ||
        !_wcsicmp(stem, L"PRN") || !_wcsicmp(stem, L"AUX") || !_wcsicmp(stem, L"NUL");
    if (reservedDevice) {
        if (nameLen < _countof(name) - 1) {
            memmove(name + 1, name, (nameLen + 1) * sizeof(WCHAR));
            name[0] = L'_';
        } else {
            wcscpy_s(name, L"archive-item");
        }
    }
    if (!PathCombineW(dst, dir, name)) { RemoveDirectoryW(dir); return; }

    WCHAR lp[LONG_PATH];
    ToLongPath(g_path, lp, LONG_PATH);
    HANDLE h = CreateFileW(lp, GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) { RemoveDirectoryW(dir); return; }
    std::string data;
    LARGE_INTEGER sz;
    BOOL ok = FALSE;
    const WCHAR* arcExt = PathFindExtensionW(g_path);
    const BOOL isoArc = arcExt && !_wcsicmp(arcExt, L".iso");
    const BOOL chmArc = arcExt && !_wcsicmp(arcExt, L".chm");
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0) {
        if (isoArc || chmArc) {
            unsigned long long off = 0, len = 0;
            ok = (isoArc ? OoxIsoLocate(ReadAtFile, h, (unsigned long long)sz.QuadPart, member, &off, &len)
                         : OoxChmLocate(ReadAtFile, h, (unsigned long long)sz.QuadPart, member, &off, &len))
                 && len <= (256ull << 20);
            if (ok) ok = StreamExtentToFile(h, off, len, dst);
            CloseHandle(h);
            if (!ok) RemoveDirectoryW(dir);
            else ListNavigate(hwnd, dst);
            return;
        }
        ok = OoxZipMemberPath(g_path, ReadAtFile, h, (unsigned long long)sz.QuadPart, member, data) ? TRUE : FALSE;
    }
    CloseHandle(h);
    if (!ok || data.size() > MAXDWORD) {
        RemoveDirectoryW(dir);
        return;
    }

    HANDLE f = CreateFileW(dst, GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                           FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (f == INVALID_HANDLE_VALUE) { RemoveDirectoryW(dir); return; }
    DWORD written = 0;
    const DWORD dataSize = (DWORD)data.size();
    const BOOL writeOk = !dataSize ||
        (WriteFile(f, data.data(), dataSize, &written, nullptr) && written == dataSize);
    CloseHandle(f);
    if (!writeOk) {
        DeleteFileW(dst);
        RemoveDirectoryW(dir);
        return;
    }
    ListNavigate(hwnd, dst);
}

static void Fill(HDC dc, int l, int t, int r, int b, COLORREF c)
{
    RECT rc = { l, t, r, b };
    SetDCBrushColor(dc, c);
    FillRect(dc, &rc, (HBRUSH)GetStockObject(DC_BRUSH));
}

static void Text(HDC dc, const WCHAR* s, int l, int t, int r, int b, COLORREF c, UINT fmt = DT_LEFT)
{
    if (r <= l) return;
    RECT rc = { l, t, r, b };
    SetTextColor(dc, c);
    DrawTextW(dc, s, -1, &rc, fmt | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
}

static void DrawList(HDC dc, const RECT& cr, const RECT& dirty)
{
    EnsurePaintGdi();
    ListClamp(g_hwndViewer);
    const ListGeo g = ListLayout(cr);
    const BOOL dark = ThemeDark();
    const COLORREF bg   = dark ? RGB(25, 25, 25)    : RGB(255, 255, 255);
    const COLORREF fg   = dark ? RGB(240, 240, 240) : RGB(25, 25, 25);
    const COLORREF dim  = dark ? RGB(170, 170, 170) : RGB(109, 109, 109);
    const COLORREF line = dark ? RGB(61, 61, 61)    : RGB(229, 229, 229);
    const COLORREF hot  = dark ? RGB(45, 45, 45)    : RGB(229, 243, 255);
    const COLORREF sel  = dark ? RGB(77, 77, 77)    : RGB(204, 232, 255);
    const COLORREF bar  = dark ? RGB(32, 32, 32)    : RGB(249, 249, 249);
    const int saved = SaveDC(dc);
    IntersectClipRect(dc, cr.left, cr.top, cr.right, cr.bottom);
    SelectObject(dc, g_fontStrip);
    SetBkMode(dc, TRANSPARENT);
    Fill(dc, cr.left, cr.top, cr.right, cr.bottom, bg);
    const int ic = GetSystemMetrics(SM_CXSMICON);

    /* address bar: leading segments collapse into "…" when it does not fit */
    Fill(dc, cr.left, cr.top, cr.right, g.crumbB, bar);
    Fill(dc, cr.left, g.crumbB - 1, cr.right, g.crumbB, line);
    /* crumb widths cached: hot-tracking a row repainted them per paint.
       Labels rewrite in place on navigate, so the cached text is kept too. */
    static int s_wd[40], s_n = -1, s_dpi = 0;
    static WCHAR s_lbl[40][MAX_PATH];
    if (s_n != g_crumbN || s_dpi != g_dpi) {
        s_n = g_crumbN;
        s_dpi = g_dpi;
        for (int i = 0; i < g_crumbN; ++i) {
            SIZE s;
            GetTextExtentPoint32W(dc, g_crumb[i].label, (int)wcslen(g_crumb[i].label), &s);
            s_wd[i] = MinVal((int)s.cx, Px(220)) + Px(12);
            wcsncpy_s(s_lbl[i], MAX_PATH, g_crumb[i].label, _TRUNCATE);
        }
    } else {
        for (int i = 0; i < g_crumbN; ++i)
            if (wcscmp(s_lbl[i], g_crumb[i].label) != 0) {
                SIZE s;
                GetTextExtentPoint32W(dc, g_crumb[i].label, (int)wcslen(g_crumb[i].label), &s);
                s_wd[i] = MinVal((int)s.cx, Px(220)) + Px(12);
                wcsncpy_s(s_lbl[i], MAX_PATH, g_crumb[i].label, _TRUNCATE);
            }
    }
    int wd[40], total = 0, first = g_crumbN > 1 ? 1 : 0;
    for (int i = 0; i < g_crumbN; ++i) {
        wd[i] = s_wd[i];
        if (i >= first) total += wd[i] + Px(18);
    }
    int x = cr.left + Px(12);
    const int cy = (cr.top + g.crumbB) / 2;
    if (g_sysIcons) ImageList_Draw(g_sysIcons, g_pcIcon, dc, x, cy - ic / 2, ILD_TRANSPARENT);
    x += ic + Px(6);
    BOOL cut = FALSE;
    while (first < g_crumbN - 1 && x + total + Px(30) > cr.right) { total -= wd[first] + Px(18); ++first; cut = TRUE; }
    for (int i = 0; i < g_crumbN; ++i) SetRectEmpty(&g_crumb[i].rc);
    if (cut) { Text(dc, L"\x203A  \x2026", x, cr.top, x + Px(34), g.crumbB, dim); x += Px(34); }
    for (int i = first; i < g_crumbN; ++i) {
        Text(dc, L"\x203A", x, cr.top, x + Px(18), g.crumbB, dim, DT_CENTER);
        x += Px(18);
        SetRect(&g_crumb[i].rc, x, cy - Px(13), MinVal(x + wd[i], (int)cr.right - Px(4)), cy + Px(13));
        if (i == g_crumbHot) Fill(dc, g_crumb[i].rc.left, g_crumb[i].rc.top, g_crumb[i].rc.right, g_crumb[i].rc.bottom, hot);
        Text(dc, g_crumb[i].label, x + Px(6), cr.top, g_crumb[i].rc.right - Px(4), g.crumbB, fg);
        x += wd[i];
    }

    /* column header */
    const WCHAR* names[LST_N] = { Tr(L"Name"), Tr(L"Modified"), Tr(L"Type"), Tr(L"Size") };
    for (int i = 0; i < LST_N; ++i) {
        if (i == g_hdrHot) Fill(dc, g.x[i], g.crumbB, g.x[i + 1] - 1, g.hdrB, hot);
        Text(dc, names[i], g.x[i] + Px(8), g.crumbB, g.x[i + 1] - Px(6), g.hdrB, dim);
        Fill(dc, g.x[i + 1] - 1, g.crumbB, g.x[i + 1], g.hdrB, line);
        if (i == g_sortCol) /* chevron, centered at the top edge */
            Text(dc, g_sortDir > 0 ? L"\x02C4" : L"\x02C5", g.x[i], g.crumbB - Px(2),
                 g.x[i + 1], g.crumbB + Px(10), dim, DT_CENTER);
    }

    /* rows: bounded to the dirty band like PaintSheet — a hot-track change
       used to issue image + 4 text draws per visible row for the clipper */
    IntersectClipRect(dc, cr.left, g.hdrB, cr.right, g.statusT);
    for (int i = g_fldScroll; g_list && i < g_listN; ++i) {
        const int y = g.hdrB + (i - g_fldScroll) * g.rowH, b = y + g.rowH;
        if (y >= g.statusT) break;
        if (b < dirty.top || y > dirty.bottom) continue; /* outside the repaint */
        const ListEntry& e = g_list[i];
        if (i == g_listSel || i == g_listHot)
            Fill(dc, g.x[0], y + 1, g.x[LST_N], b, i == g_listSel ? sel : hot);
        if (g_sysIcons) ImageList_Draw(g_sysIcons, e.icon, dc, g.x[0] + Px(8), y + (g.rowH - ic) / 2, ILD_TRANSPARENT);
        Text(dc, e.name, g.x[0] + Px(14) + ic, y, g.x[1] - Px(8), b, fg);
        Text(dc, e.date, g.x[1] + Px(8), y, g.x[2] - Px(8), b, dim);
        Text(dc, e.type, g.x[2] + Px(8), y, g.x[3] - Px(8), b, dim);
        Text(dc, e.sizeS, g.x[3] + Px(8), y, g.x[4] - Px(10), b, dim, DT_RIGHT);
    }
    /* scroll position indicator */
    const int rows = ListRows(g);
    if (g_listN > rows) {
        const int track = g.statusT - g.hdrB, th = MaxVal(Px(24), MulDiv(track, rows, g_listN));
        const int ty = g.hdrB + MulDiv(track - th, g_fldScroll, g_listN - rows);
        Fill(dc, cr.right - Px(6), ty, cr.right - Px(2), ty + th, RGB(150, 150, 150));
    }
    RestoreDC(dc, saved);

    /* status bar */
    const int s2 = SaveDC(dc);
    SelectObject(dc, g_fontStrip);
    SetBkMode(dc, TRANSPARENT);
    Fill(dc, cr.left, g.statusT, cr.right, cr.bottom, bar);
    Fill(dc, cr.left, g.statusT, cr.right, g.statusT + 1, line);
    Text(dc, g_fldHdr, cr.left + Px(10), g.statusT, cr.right - Px(10), cr.bottom, dim);
    RestoreDC(dc, s2);
}

/* column whose right edge is under the pointer (header only), else -1 */
static int ListSepAt(const POINT& pt, const ListGeo& g)
{
    if (pt.y < g.crumbB || pt.y >= g.hdrB) return -1;
    for (int i = 0; i < LST_N; ++i)
        if (abs(pt.x - g.x[i + 1]) <= Px(5)) return i;
    return -1;
}

static int ListCrumbAt(const POINT& pt)
{
    for (int i = 0; i < g_crumbN; ++i)
        if (g_crumb[i].pathLen && PtInRect(&g_crumb[i].rc, pt)) return i;
    return -1;
}

static BOOL ListSetCursor(HWND hwnd)
{
    POINT pt;
    GetCursorPos(&pt);
    ScreenToClient(hwnd, &pt);
    const RECT cr = ContentRect(hwnd);
    if (g_colDrag < 0 && ListSepAt(pt, ListLayout(cr)) < 0) return FALSE;
    SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
    return TRUE;
}

static void ListMouseDown(HWND hwnd, const POINT& pt)
{
    const RECT cr = ContentRect(hwnd);
    const ListGeo g = ListLayout(cr);
    const int sep = ListSepAt(pt, g);
    if (sep >= 0) {
        g_colDrag = sep;
        g_colDragX = pt.x;
        g_colDragW = MulDiv(g.x[sep + 1] - g.x[sep], 96, g_dpi);
        SetCapture(hwnd);
        return;
    }
    const int c = ListCrumbAt(pt);
    if (c >= 0) {
        if (g_crumb[c].zipLen) ListZipGo(hwnd, g_zipDir, g_crumb[c].zipLen);
        else {
            static WCHAR p[LONG_PATH];
            wcsncpy_s(p, g_path, g_crumb[c].pathLen);
            ListNavigate(hwnd, p);
        }
        return;
    }
    if (pt.y >= g.crumbB && pt.y < g.hdrB) {
        for (int i = 0; i < LST_N; ++i)
            if (pt.x >= g.x[i] && pt.x < g.x[i + 1]) {
                g_sortDir = g_sortCol == i ? -g_sortDir : 1;
                g_sortCol = i;
                ListSort();
                g_listSel = g_listHot = -1;
                InvalidateContent(hwnd);
            }
        return;
    }
    const int r = ListRowAt(pt, cr);
    if (r >= 0 && r != g_listSel) { /* two row bands, not the whole content */
        const int old = g_listSel;
        g_listSel = r;
        ListInvalidateRow(hwnd, old);
        ListInvalidateRow(hwnd, r);
    }
}

static void ListMouseMove(HWND hwnd, const POINT& pt)
{
    if (g_colDrag >= 0) {
        g_lcW[g_colDrag] = MaxVal(LST_MINW, MinVal(2000, g_colDragW + MulDiv(pt.x - g_colDragX, 96, g_dpi)));
        ListClamp(hwnd);
        InvalidateContent(hwnd);
        return;
    }
    const RECT cr = ContentRect(hwnd);
    const ListGeo g = ListLayout(cr);
    int h = -1;
    if (pt.y >= g.crumbB && pt.y < g.hdrB)
        for (int i = 0; i < LST_N; ++i)
            if (pt.x >= g.x[i] && pt.x < g.x[i + 1]) h = i;
    const int c = ListCrumbAt(pt), r = ListRowAt(pt, cr);
    if (h != g_hdrHot || c != g_crumbHot) {
        g_hdrHot = h; g_crumbHot = c;
        InvalidateContent(hwnd);
    }
    if (r != g_listHot) {
        ListInvalidateRow(hwnd, g_listHot);
        g_listHot = r;
        ListInvalidateRow(hwnd, g_listHot);
    }
}

static void ListDragEnd()
{
    if (g_colDrag < 0) return;
    g_colDrag = -1;
    ListColsSave(g_lcW, LST_N);
    if (GetCapture() == g_hwndViewer) ReleaseCapture();
}

static void ListDblClk(HWND hwnd, const POINT& pt)
{
    const RECT cr = ContentRect(hwnd);
    const int sep = ListSepAt(pt, ListLayout(cr));
    if (sep >= 0) { /* auto-fit the column to its widest text */
        HDC dc = GetDC(hwnd);
        HGDIOBJ of = SelectObject(dc, g_fontStrip);
        int best = 0;
        for (int i = 0; i < g_listN; ++i) {
            const ListEntry& e = g_list[i];
            const WCHAR* s = sep == 0 ? e.name : sep == 1 ? e.date : sep == 2 ? e.type : e.sizeS;
            SIZE z;
            GetTextExtentPoint32W(dc, s, (int)wcslen(s), &z);
            best = MaxVal(best, (int)z.cx);
        }
        SelectObject(dc, of);
        ReleaseDC(hwnd, dc);
        g_lcW[sep] = MaxVal(LST_MINW, MulDiv(best, 96, g_dpi) + (sep ? 22 : 50));
        ListColsSave(g_lcW, LST_N);
        ListClamp(hwnd);
        InvalidateContent(hwnd);
        return;
    }
    const int r = ListRowAt(pt, cr);
    if (r >= 0) OpenListItem(hwnd, r);
}

/* scroll only the rows band (crumbs/header/status stay put): the back buffer
   and the window pixels shift in place, the revealed band repaints — same
   mechanism as ScrollPaintBy, which the text/PDF/sheet views already use */
static void ListScrollPaint(HWND hwnd, const ListGeo& g, int dx, int dy)
{
    if (!dx && !dy) return;
    RECT cr = ContentRect(hwnd);
    RECT rows = { cr.left, g.hdrB, cr.right, g.statusT };
    if (g_memDc && ScrollDC(g_memDc, dx, dy, &rows, &rows, nullptr, nullptr)) {
        ScrollWindowEx(hwnd, dx, dy, &rows, &rows, nullptr, nullptr, SW_INVALIDATE);
        /* the scroll indicator is position-dependent: repaint its column */
        RECT ind = { rows.right - Px(6), rows.top, rows.right, rows.bottom };
        InvalidateRect(hwnd, &ind, FALSE);
        return;
    }
    InvalidateContent(hwnd);
}

static void ListWheel(HWND hwnd, int delta, BOOL sideways)
{
    const RECT cr = ContentRect(hwnd);
    const ListGeo g = ListLayout(cr);
    const int oldSX = g_listSX, oldScroll = g_fldScroll;
    if (sideways) g_listSX += delta > 0 ? -Px(60) : Px(60);
    else g_fldScroll += delta > 0 ? -3 : 3;
    ListClamp(hwnd);
    ListScrollPaint(hwnd, g, oldSX - g_listSX, (oldScroll - g_fldScroll) * g.rowH);
}

static void ListGoUp(HWND hwnd)
{
    if (g_listZip && g_zipDir[0]) {
        size_t n = wcslen(g_zipDir) - 1;
        while (n && g_zipDir[n - 1] != L'/') --n;
        ListZipGo(hwnd, g_zipDir, n);
        return;
    }
    static WCHAR p[LONG_PATH];
    wcsncpy_s(p, g_path, _TRUNCATE);
    PathRemoveBackslashW(p);
    if (PathRemoveFileSpecW(p)) ListNavigate(hwnd, p);
}
