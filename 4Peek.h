#pragma once

/* Target Win10+ so WM_DPICHANGED / DWM attributes are declared even when the
   toolset defaults to an older WINVER (C3861 otherwise). */
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WINVER
#define WINVER 0x0A00
#endif

/* WIN32_LEAN_AND_MEAN and NOMINMAX come from the project preprocessor defs (like 4Tab). */
#include <windows.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <shlobj.h>
#include <objbase.h>
#include <stdio.h>
#include <commctrl.h>
#include <gdiplus.h>
#include <dwmapi.h>

/* Structured-document kinds + readers (4PeekOoxml.cpp / 4PeekCfb.cpp) */
#include "4PeekOoxml.h"

/* Two-type helpers: RECT members are LONG, literals are int — a single-type
   template fails deduction on MSVC (C2672). The common type comes from the
   conditional operator's usual arithmetic conversions evaluated inside
   decltype (never actually compared there), so a mixed size_t/int call
   compares in size_t — exactly what the raw a<b did, minus the C4018. */
template<typename T, typename U> static inline auto MinVal(T a, U b)
{
    typedef decltype(true ? (T)a : (U)b) C;
    return (C)a < (C)b ? (C)a : (C)b;
}
template<typename T, typename U> static inline auto MaxVal(T a, U b)
{
    typedef decltype(true ? (T)a : (U)b) C;
    return (C)a > (C)b ? (C)a : (C)b;
}

/* ASCII case fold shared by every case-insensitive scan (keyword tables in
   4PeekCode.cpp, Ctrl+F in 4PeekViewer.cpp): one definition, no TU-local dupes. */
static inline WCHAR FoldCh(WCHAR c) { return (c >= L'A' && c <= L'Z') ? (WCHAR)(c + 32) : c; }

/* First-letter bucket of an extension (26 letters + other): shared by the
   bucketed extension tables in 4PeekFormats.cpp and the language lists in
   4PeekCode.cpp. Callers index begin[27]/count[27] arrays with this. */
static inline unsigned ExtBucket(WCHAR c)
{
    c = FoldCh(c);
    return c >= L'a' && c <= L'z' ? (unsigned)(c - L'a') : 26;
}

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "uiautomationcore.lib")
#pragma comment(lib, "propsys.lib")

/* Older toolsets' dwmapi.h lacks the Win10/11 attribute ids (values are stable). */
#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMWA_BORDER_COLOR
#define DWMWA_BORDER_COLOR 34
#endif

#define APP_VERSION     L"1.79"
#define APP_NAME        L"4Peek"
#define APP_AUTHOR      L"Javier Guti\u00E9rrez Chamorro"
#define APP_YEAR        L"2026"
#if defined(_M_ARM64)
#define APP_ARCH        L"ARM64"
#elif defined(_M_X64)
#define APP_ARCH        L"x64"
#else
#define APP_ARCH        L"x86"
#endif
#define LONG_PATH       32768  /* Win32 max path with the \\?\ prefix */

#include "4PeekLimits.h"
#define APP_MUTEX       L"Local\\4Peek_SingleInstance"
#define APP_CLASS_TRAY  L"4PeekTray"
#define APP_CLASS_VIEW  L"4PeekViewer"

#define WM_TRAYICON     (WM_APP + 1)
#define WM_SHOW_PREVIEW (WM_APP + 2)
#define WM_HIDE_PREVIEW (WM_APP + 3)
#define WM_NAV_FILE     (WM_APP + 4)
#define WM_CONTENT_READY (WM_APP + 5)  /* async image/text load finished */
#define WM_PREFETCH_READY (WM_APP + 6) /* neighbor image pre-decoded (Peekie) */
#define WM_HOVER_READY  (WM_APP + 7)   /* hover-card thumbnail decoded */
#define WM_ZOOM_PREVIEW (WM_APP + 8)   /* hook: +/- while a preview handler is up (wp = +1/-1) */
#define WM_WARM_READY   (WM_APP + 9)   /* preview-handler surrogate warm-up finished (4PeekPreview.cpp) */
#define WM_HANDLER_READY  (WM_APP + 10) /* host thread: preview handler up (wp = load tag) */
#define WM_HANDLER_FAILED (WM_APP + 11) /* host thread: handler start failed (wp = load tag) */

#define WM_PDF_PAGE     (WM_APP + 12)  /* 4PeekPdf.cpp: a page finished rendering */
#define WM_THUMB_READY  (WM_APP + 13)  /* slow Shell thumbnail, after the quick result */
#define WM_APP_SET_NOTE (WM_APP + 14)  /* hover thread: tray tooltip note (lp = heap string) */
#define WM_DOC_CREATE   (WM_APP + 15)  /* stream the pending RTF into the RichEdit (g_docRtf) */

#define ID_TRAY_QUIT    1001
#define ID_TRAY_ABOUT   1003
#define ID_TRAY_OPTIONS 1006  /* bold default menu item + tray double-click */
#define IDT_IDLE_TRIM   1

struct Settings {
    int StartWithWindows;
    int Theme;          /* 0=auto 1=light 2=dark */
    int MaxTextBytes;   /* default 4 MB — enough for code/logs, caps WS */
    int TopMost;        /* 1 = viewer always on top when not pinned (Peek setting) */
    int AutoClose;      /* 1 = hide when the window loses focus (Peek) */
    int ConfirmDelete;  /* 1 = confirm before moving to Recycle Bin (Peek) */
    int FilmStrip;      /* 1 = clickable file strip in the bottom bar (Peekie) */
    int AutoFitImage;   /* 1 = resize window to the image (Peek) */
    int HoverCards;     /* 1 = preview card when hovering files in Explorer (HoverPeek) */
    int Language;       /* 0=auto 1=en 2=es 3=de 4=fr (Zen-Peek style picker) */
    int UpdateCheck;    /* 1 = check GitHub continuous releases automatically */
};

extern Settings  g_settings;
extern HINSTANCE g_hInst;
extern HWND      g_hwndTray;
extern HWND      g_hwndViewer;
extern WCHAR     g_path[LONG_PATH];

void LoadSettings();
void SaveSettings();
/* window size the user chose on each monitor ([Monitors] in 4Peek.ini) */
BOOL MonitorSizeLoad(const WCHAR* key, int* w, int* h);
void MonitorSizeSave(const WCHAR* key, int w, int h);
const WCHAR* Tr(const WCHAR* key);
void ApplyLanguage();

BOOL GetSelectedPath(WCHAR* out, size_t cch);
BOOL ViewFindItem(IFolderView2* view, const WCHAR* name, int index, WCHAR* out, size_t cch);
BOOL ResolveExplorerItemPath(HWND root, const WCHAR* name, int index, WCHAR* out, size_t cch);
/* TRUE if hwnd (or its GA_ROOT) is Explorer / Desktop shell. */
BOOL IsShellExplorerHwnd(HWND hwnd);
/* non-Explorer file managers (Everything, DOpus, TC, [Settings] ExtraWindows) */
BOOL IsAltFileManagerClassName(const WCHAR* cls);
void HookSetExtraWindows(const WCHAR* csv);
/* UIPI: a lower-integrity process cannot reach an elevated one (input, UIA).
   Fills the tray note when hwnd outranks us. */
BOOL ElevatedNote(HWND hwnd, const WCHAR* cls, WCHAR* out, size_t cch);
/* tray tooltip note (e.g. "Everything is elevated — run 4Peek as admin") */
void TraySetNote(const WCHAR* note);
/* PE header report for EXE/DLL previews */
BOOL IsPePath(const WCHAR* path);
/* header fields shown on the details card (icon + basic properties + these) */
struct PeCardInfo {
    WCHAR machine[48];    /* x64 (PE32+) */
    WCHAR subsystem[24];
    WCHAR linkTime[64];
    WCHAR linker[24];
    WCHAR entry[56];      /* "RVA 0x1400 • base 0x140000000" */
    WCHAR sizes[72];      /* "code 12 KiB • image 0x1A000" */
    WCHAR features[128];
    WCHAR dirs[128];
    WCHAR runtime[56];
    WCHAR imports[152];   /* "3 modules / 128 functions: a.dll b.dll" */
    WCHAR exports[88];
    WCHAR resources[104];
    WCHAR pdb[64];
    WCHAR sections[208];  /* ".text 148 KiB rwx 6.2 • ..." */
    WCHAR overlay[56];
    BOOL  valid;
};
BOOL LoadPeCard(const WCHAR* path, PeCardInfo* out, WCHAR* fmt = nullptr, size_t fmtCch = 0);
/* TRUE when the first 4 KB read like text (worker: unknown-extension sniff) */
BOOL HeadLooksText(const WCHAR* path);
/* offset/hex/ASCII table of the first 8 KiB — unknown opaque binaries */
BOOL LoadHexDump(const WCHAR* path, WCHAR** out, size_t* outN, WCHAR* fmt, size_t fmtCch);
BOOL GetSelectedPathViaClipboard(WCHAR* out, size_t cch);
/* Windows 11 tabs: is this IShellWindows entry the visible tab of frame root? */
BOOL IsActiveTab(IDispatch* disp, HWND root);
void HookInstall();
void HookUninstall();
void HookSetOpen(BOOL on);

void GdiplusEnsure();
/* No GdiplusRelease on purpose: pool workers may decode at any moment, and
   shutting GDI+ down under them crashed the process (see ViewerHide). */

HWND ViewerCreate();
void ViewerShow(const WCHAR* path);
void ViewerZoom(int dir);
void ViewerSetAnchor(HWND explorerHwnd);
void ViewerHide();
void ViewerNav(int delta);
void ViewerDestroy();   /* free window + content (idle trim) */
void ViewerOnLanguageChanged();

void ThemeRefresh();
BOOL ThemeDark();
COLORREF ThemeBg();
COLORREF ThemeFg();
COLORREF ThemeAccent();   /* Peek-style selection blue */
COLORREF ThemeDim();      /* secondary text */
COLORREF ThemeBorder();   /* window + divider line */
COLORREF ThemeHotBg();    /* hover overlay on chrome buttons */
COLORREF ThemeCloseBg();  /* close-button hover red (Win11) */
COLORREF ThemeCodeKw();   /* syntax: keywords / tags */
COLORREF ThemeCodeStr();  /* syntax: strings */
COLORREF ThemeCodeCmt();  /* syntax: comments */
COLORREF ThemeCodeNum();  /* syntax: numbers / ini keys / $vars */
COLORREF ThemeCodePre();  /* syntax: preprocessor directives */
COLORREF ThemeCodeAdd();  /* syntax: diff additions */
COLORREF ThemeCodeDel();  /* syntax: diff deletions */
COLORREF ThemeFindBg();   /* Ctrl+F match background */
COLORREF ThemeFindCur();  /* Ctrl+F current match */
COLORREF ThemeFindBar();  /* Ctrl+F bar background */
COLORREF ThemeGrid();     /* sheet gridlines (Excel gray) */
COLORREF ThemeHeadBg();   /* sheet header band / tab strip */
COLORREF ThemeSelBrd();   /* active-cell selection border */

enum Kind { K_NONE, K_IMAGE, K_TEXT, K_HANDLER, K_FALLBACK, K_FOLDER, K_PDF, K_DOC, K_FONT };
int DocKindForPath(const WCHAR* path); /* DOC_NONE unless the RichEdit view renders it */
/* document -> RTF (HeapAlloc'd); workers only */
BOOL LoadDocRtf(const WCHAR* path, char** out, size_t* n, int* pageTw, int* marTw,
                WCHAR* fmtInfo, size_t fmtCch);
void ListColsLoad(int* w, int n);
void ListColsSave(const int* w, int n);
struct FileMeta {
    ULONGLONG size;
    FILETIME  created, accessed, modified;
    DWORD     attributes;
    BOOL      valid;
};

/* Small random-read cache for ZIP/OOXML/CFB parsers. A parser commonly asks
   for many tiny pieces at unrelated offsets. Four 64 KiB windows coalesce
   those requests into a handful of sequential ReadFile calls. The cache is
   per-load and worker-local; it is never shared between threads. */
struct FileReadCache {
    HANDLE file;
    ULONGLONG size, clock;
    BYTE* data;              /* 4 x 64 KiB, allocated only for structured loads */
    ULONGLONG start[4];
    DWORD length[4];
    ULONGLONG age[4];
};
BOOL FileReadCacheInit(FileReadCache* cache, HANDLE file, ULONGLONG size);
void FileReadCacheDestroy(FileReadCache* cache);
bool FileReadAtCached(void* ctx, unsigned long long offset, void* dst, size_t bytes);
Kind DetectKind(const WCHAR* path);
/* Image by extension only (core decoders + installed WIC codecs): no registry
   handler probe, so it is safe on the UI thread at open time. TRUE is exactly
   "DetectKind would answer K_IMAGE". */
BOOL IsImageKindPath(const WCHAR* path);
BOOL IsMediaPath(const WCHAR* path);  /* audio/video: shell card + thumb */
BOOL IsCoreImageExt(const WCHAR* path);
void WicPrewarmCodecs();
BOOL HasPreviewHandler(const WCHAR* path);
BOOL GetPreviewHandlerClsid(const WCHAR* path, WCHAR* clsid, size_t cch);
/* IPreviewHandler host on its own STA thread — the UI never blocks:
   PreviewStart posts the job and returns immediately while CreateInstance,
   Initialize and DoPreview run off-thread; WM_HANDLER_READY / WM_HANDLER_FAILED
   report the outcome (wp = tag). The host window stays hidden until DoPreview
   succeeded, so the placeholder thumbnail paints first. */
void PreviewStart(HWND parent, const WCHAR* path, const RECT* clientAboveBar, LONG tag);
void PreviewStop();      /* async unload — the content area repaints itself */
void PreviewShutdown();  /* WM_DESTROY: stop the host thread (bounded wait) */
BOOL PreviewActive();
BOOL PreviewStarting();  /* TRUE while an OPEN is queued or DoPreview is running */
void PreviewShow();      /* show the rendered host window (WM_HANDLER_READY) */
void PreviewResize(const RECT* clientAboveBar); /* forwarded to the host thread */
void PreviewZoom(int dir);          /* Ctrl+wheel to the handler's window */
/* Warm-up (PDF/Office): start the handler's surrogate + DLL on a worker while
   the placeholder paints; posts WM_WARM_READY when done. "path" may be a real
   file or a bare extension (L".pdf") — only its extension is read. */
void PreviewWarm(const WCHAR* path); /* no-op: host OPEN creates the handler */
void PreviewWarmComplete(BOOL success, LONG gen);
BOOL PreviewWarmPending();          /* always FALSE since warm path retired */
/* maxEdge: decode so the longest side is <= maxEdge (0 = full size) */
BOOL LoadImageFile(const WCHAR* path, Gdiplus::Bitmap** out, int maxEdge, int* exifOrientation = nullptr);
BOOL LoadImageFileNoShell(const WCHAR* path, Gdiplus::Bitmap** out, int maxEdge, int* exifOrientation = nullptr);
/* CBZ (comic book ZIP): decode page `page` (0-based, clamped) of the image
   members; *count receives the page total when non-null. */
BOOL LoadCbzPage(const WCHAR* path, int page, Gdiplus::Bitmap** out, int maxEdge, int* count);
/* Everything that yields a picture without starting a Shell provider:
   Explorer's cache, the file's own package/embedded thumbnail, our decoders.
   Same source order for the preview window and the hover card. */
BOOL LoadQuickThumbnail(const WCHAR* path, Gdiplus::Bitmap** out, int maxEdge);
BOOL LoadOoxPackageThumbnail(const WCHAR* path, Gdiplus::Bitmap** out, int maxEdge);
/* Allocate GDI+ bitmaps through GdiplusBase's class allocator. Returns nullptr
   on invalid dimensions or allocation/construction failure. */
Gdiplus::Bitmap* CreateGdipBitmap(INT width, INT height, Gdiplus::PixelFormat format) noexcept;
/* thumbOnly: fail instead of returning the file-type icon */
BOOL LoadShellThumbnail(const WCHAR* path, Gdiplus::Bitmap** out, int maxEdge, BOOL thumbOnly = FALSE, BOOL cacheOnly = FALSE, BOOL iconOnly = FALSE);
void ShellThumbCacheClear(); /* drop process-local provider LRU (bitmaps) */
void DocCacheClear();
void GetFileMeta(const WCHAR* path, FileMeta* m);

/* Generic preview card: everything gathered on the worker, paint does no I/O. */
struct FileDetails {
    HICON icon;            /* owned by the holder */
    WCHAR type[128];
    WCHAR created[64], accessed[64], attrs[128];
    int   n;               /* shell properties present */
    struct { const WCHAR* key; WCHAR val[160]; } prop[5];
};
void ReadFileDetails(const WCHAR* path, FileDetails* d, const FileMeta* meta = nullptr);
BOOL LoadTextFile(const WCHAR* path, WCHAR** out, size_t* chars,
                  WCHAR* fmtInfo = nullptr, size_t fmtCch = 0);
/* Spreadsheets and tables (XLSX/XLS/ODS/CSV/TSV/DBF/SQLite): parse into the
   cell grid the viewer paints with the Excel look (4PeekFormats.cpp). */
BOOL LoadSheetFile(const WCHAR* path, OoxSheet* out);

/* QuickPeek (yunhuaCN): honor the EXIF orientation flag before first paint.
   The (int, bmp) overload applies a value already read during the decode —
   the normal path now costs no second file open. */
void ApplyExifOrientation(int orientation, Gdiplus::Bitmap* bmp);
void ApplyExifOrientation(const WCHAR* path, Gdiplus::Bitmap* bmp);

/* Zen-Peek / Peek folder preview: enumerated entries, dirs first. */
struct FolderEntry {
    WCHAR     name[MAX_PATH];
    ULONGLONG size;
    FILETIME  modified;
    BOOL      isDir;
};
int CollectFolderEntries(const WCHAR* dir, FolderEntry* out, int cap, BOOL* truncated);

/* Formatting helpers (fallback card, tooltips, folder list). */
void FormatSizeW(ULONGLONG bytes, WCHAR* out, size_t cch);
void FormatDateW(const FILETIME* ft, WCHAR* out, size_t cch);
void GetTypeDescW(const WCHAR* path, WCHAR* out, size_t cch);
/* drop cached locale bits (WM_SETTINGCHANGE): FormatSizeW's decimal point */
void LocaleCacheRefresh(void);

/* QuickPeek (Nex-Z): Ctrl+C copies image pixels (CF_DIB). */
BOOL CopyBitmapToClipboard(HWND hwnd, Gdiplus::Bitmap* bmp);

/* VS_VERSIONINFO fields (Explorer "Details" tab) for exe/dll fallback cards. */
struct FileVersionInfo {
    WCHAR desc[192];       /* FileDescription */
    WCHAR company[192];    /* CompanyName */
    WCHAR product[192];    /* ProductName */
    WCHAR copyright[192];  /* LegalCopyright */
    WCHAR version[64];     /* FileVersion (string) or numeric */
    BOOL  valid;
};
void ReadFileVersionInfo(const WCHAR* path, FileVersionInfo* vi);

/* Explorer hover cards (kyosora/HoverPeek style — 4PeekHover.cpp) */
void HoverSetEnabled(BOOL on);      /* start/stop the hover thread */
BOOL HoverGetPath(WCHAR* out, size_t cch); /* hovered file (for Space) */
void HoverHide();
void HoverDestroy();                /* stop the thread (process exit) */

/* Long paths: \\?\ prefix when a path exceeds MAX_PATH (4PeekFormats.cpp) */
BOOL ToLongPath(const WCHAR* in, WCHAR* out, size_t cch);

/* Syntax highlighting (4PeekCode.cpp, languages/keywords from 4More) */
struct CodeLang;
struct CodeRun { int start; int len; BYTE kind; }; /* 0 code 1 kw 2 str 3 cmt 4 num 5 preproc 6 add 7 del */
const CodeLang* CodeLangForPath(const WCHAR* path);
BYTE CodeStateAfterLine(const CodeLang* lang, const WCHAR* s, int len, BYTE in);
/* TRUE when tokenizer state can differ across a line (strings, block comments,
   tags, fences, directives): wrapped-row painting needs a state per row then */
BOOL CodeCarriesState(const CodeLang* lang);
int  CodeRuns(const CodeLang* lang, const WCHAR* s, int len, BYTE* state,
              CodeRun* runs, int maxRuns);

void TrimWorkingSet();

/* DOCX / XLSX / PPTX / ODF / legacy Office read directly.
   OoxKindForPath: OOX_NONE or the reader kind for the extension.
   IsSheetPath: renders as a grid — never word-wrapped (viewer).
   IsZipListPath: archives shown as an Explorer-like list (K_FOLDER). */
OoxKind OoxKindForPath(const WCHAR* path);
BOOL IsSheetPath(const WCHAR* path);
BOOL IsZipListPath(const WCHAR* path);

/* Native PDF view (4PeekPdf.cpp). PdfOpen blocks: workers only. */
struct PdfDoc;
PdfDoc* PdfOpen(const WCHAR* path, int pageWidth);
UINT PdfPageCount(PdfDoc* d); /* 0 when unknown */
UINT PdfStartPage(PdfDoc* d);  /* first page with rendered content */
/* scroll offset that shows the first content page (white covers skipped) */
int  PdfStartScrollY(PdfDoc* d, int pageWidth);
void PdfClose(PdfDoc* d);
int  PdfPageWidth(const RECT& cr, int dpi);
void PdfZoom(PdfDoc* d, double f, int* scrollY);
void PdfClampScroll(PdfDoc* d, const RECT& cr, int dpi, int* scrollX, int* scrollY);
void PdfPaint(PdfDoc* d, HDC dc, const RECT& cr, int dpi, int* scrollX, int* scrollY, HWND notify);
void PdfWarm();
