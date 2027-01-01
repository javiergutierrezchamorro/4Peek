/*
 * 4PeekViewer.cpp — viewer window
 *
 * 0.3.0: PowerToys Peek-style chrome — custom 48px title bar (icon, file name,
 * "i / n" counter, Open with / Pin / Delete buttons, min-max-close), rounded
 * corners, hover tooltips, auto-size to image, pin keeps size/position + topmost.
 * From the peer projects: clickable film strip (Peekie), pan + zoom-at-cursor +
 * rotate + Ctrl+C copy pixels + Ctrl+L reveal (QuickPeek Nex-Z), EXIF
 * orientation + animated GIF (QuickPeek yunhuaCN), folder card (Zen-Peek /
 * Peek), next-image prefetch (Peekie).
 */

#include "4Peek.h"
#include "4PeekDraw.h"
#include "resource.h"
#include <stdlib.h>
#include <new>
#include <set>
#include <unordered_map>
#include <windowsx.h>
#include <commdlg.h>
#include <richedit.h>
#include <richole.h>
#include <string>

#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "msimg32.lib") /* AlphaBlend */

#define IDT_ANIM 2
#define IDT_HANDLER 3 /* start the preview handler once input is idle */
#define IDT_FIND 4 /* debounce full-buffer find scans while typing */
#define IDT_REVEAL 5 /* deadline for a window kept cloaked while an image decodes */

/* ---------- chrome ids ---------- */
enum { TB_PREV = 1, TB_NEXT, TB_OPEN, TB_PIN, TB_DEL, TB_MIN, TB_MAX, TB_CLOSE };
enum { ZB_OUT = 1, ZB_100, ZB_IN };
enum {
    IDM_OPEN = 100, IDM_PICK, IDM_COPY, IDM_COPYIMG, IDM_ROTL, IDM_ROTR,
    IDM_REVEAL, IDM_DEL, IDM_PIN, IDM_FULL, IDM_WRAP, IDM_FIND, IDM_CLOSE
};

/* Segoe MDL2 Assets glyphs (Peek title-bar iconography) */
static const WCHAR* GlyphOf(int id, BOOL zoomed)
{
    switch (id) {
    case TB_PREV:  return L"\xE76B";
    case TB_NEXT:  return L"\xE76C";
    case TB_OPEN:  return L"\xE8A7";
    case TB_PIN:   return L"\xE718";
    case TB_DEL:   return L"\xE74D";
    case TB_MIN:   return L"\xE921";
    case TB_MAX:   return zoomed ? L"\xE923" : L"\xE922";
    case TB_CLOSE: return L"\xE8BB";
    }
    return L"";
}

/* ---------- content state ---------- */
static Gdiplus::Bitmap* g_bmp = nullptr;
static WCHAR*  g_txt = nullptr;
static size_t  g_txtN = 0;
static int     g_txtH = 0;          /* layout height (rows * lineH) */
/* text layout: logical lines + visual rows (monospace hard-wrap) + states */
static int*   g_lnOff = nullptr;   /* line start offset */
static BYTE*  g_lnState = nullptr; /* tokenizer state at line start */
static int*   g_lnRow = nullptr;   /* first visual row of the line */
static BYTE*  g_lnRowState = nullptr; /* tokenizer state at each visual row */
static int    g_lnRowCap = 0;      /* row-map capacity retained across resizes */
static int    g_lnCap = 0;         /* allocated capacity (pooled across rebuilds) */
static int    g_lnN = 0;           /* 0 = layout dirty/absent */
static int    g_rowsTotal = 0;
static int    g_cpl = 0;           /* chars per visual row (0 = no wrap) */
static int    g_charW = 0, g_lineH = 0;
static int    g_layoutW = 0;
static BOOL   g_layoutDirty = FALSE; /* rebuild exactly once per invalidation */
static const CodeLang* g_code = nullptr;
/* Circular cache of tokenized visible lines — scrolling reuses CodeRuns
   results instead of re-walking every character on each WM_PAINT.
   96 slots ≈ several screens of typical code; large logs still benefit
   because paint only touches visible rows. */
struct CodeRunCacheEntry {
    int line = -1;           /* logical line index */
    int off = 0, len = 0;    /* slice of that line that was tokenized */
    BYTE stIn = 0;           /* state at the start of the slice */
    int nRuns = 0;
    CodeRun runs[64];
};
static CodeRunCacheEntry g_runCache[160];
struct RichRow {
    int off, len;    /* slice of g_txt (markers included) */
    int y, h;        /* vertical placement */
    UINT f0;         /* style state at the slice start (from the layout walk) */
    int c0;
    BYTE kind;       /* 0 body, 1 heading 1, 2 heading 2 */
};
static std::vector<RichRow> g_richRows;
static HFONT g_fontRichCache[3][16];
static OoxSheet* g_sheet = nullptr;  /* parsed spreadsheet -> Excel-look grid */
static WCHAR    g_fmtInfo[160] = {}; /* format-specific tooltip line */
static WCHAR    g_titleExtra[220] = {}; /* secondary title-bar: dims/pages/size… */
static int    g_sheetIdx = 0;        /* active sheet tab */
static int*   g_colW = nullptr;      /* [sheet*60+col] pixel widths (16 x 60) */
static int    g_colN[16] = {};       /* column count per sheet */
static int    g_colWs[16] = {};      /* total pixel width per sheet */
static int    g_shTextH = 0;          /* cell font height, for vertical centring */
static int    g_gridH[16] = {};      /* rows height per sheet (incl. trunc hint) */
static int    g_colX[61] = {};       /* prefix x of the active sheet */
static int    g_shRowH = 0, g_shHeadH = 0, g_shGutW = 0, g_shTabH = 0;
static int    g_selR = -1, g_selC = -1;  /* active cell (Excel-green border) */
/* Ctrl+F */
static BOOL   g_findOn = FALSE;
static WCHAR  g_find[128] = {};
static int    g_findN = 0;
static int*   g_findOff = nullptr;
static int    g_findCap = 0, g_findCount = 0, g_findCur = 0;
static Kind    g_kind = K_NONE;
static double  g_zoom = 1.0;
static int     g_scrollX = 0, g_scrollY = 0;
static BOOL    g_wrap = TRUE;
static PdfDoc* g_pdf = nullptr;
static PdfDoc* g_pfPdf = nullptr;              /* prefetched neighbour */
static WCHAR   g_fullPath[LONG_PATH] = {};     /* F4: this file uses the system handler */
static BOOL    g_loading = FALSE;

static WCHAR   g_dir[LONG_PATH] = {};
static WCHAR** g_files = nullptr;
static int     g_nFiles = 0;
static int     g_capFiles = 0;
static int     g_idx = -1;
/* results posted to the viewer but not pumped yet: a WM_DESTROY discards the
   queued message with its heap payload, so both are drained on teardown.
   Set on the worker right before posting; cleared by the consume handler, or
   freed by ViewerDestroy when the message died with the window. */
struct LoadResult;
struct PfJob;
static LoadResult* volatile g_inFlight = nullptr;    /* WM_CONTENT_READY */
static PfJob* volatile g_pfInFlight = nullptr;       /* WM_PREFETCH_READY */
static BOOL    g_customList = FALSE; /* TRUE: g_files[] hold FULL paths (multi-drop) */
static WCHAR   g_titleCached[MAX_PATH] = {};
static volatile LONG g_loadGen = 0;
static inline LONG LoadGeneration() { return InterlockedCompareExchange(&g_loadGen, 0, 0); }
static FileVersionInfo g_vinfo = {};  /* exe/dll details for the fallback card */
static FileMeta g_meta = {};          /* cached size/date for the current file */
static BOOL  g_privateFontLoaded = FALSE;
static WCHAR g_privateFontPath[LONG_PATH] = {};
static WCHAR g_privateFontFamily[LF_FACESIZE] = {};
static HFONT g_fontSpecimen[5] = {};

static void FontPreviewRelease();
static HFONT FontPreviewFont(int pt);
static void DrawFontPreview(HDC dc, const RECT& cr);

/* folder card (Zen-Peek / Peek) */
/* Explorer-like list shared by folder cards and ZIP/archive listings:
   display strings are cached at load so painting stays a pure blit */
struct ListEntry {
    WCHAR     name[MAX_PATH];
    WCHAR     type[96];
    WCHAR     date[64];
    WCHAR     sizeS[24];
    ULONGLONG size;
    FILETIME  mtime;
    BOOL      isDir;
    int       icon;
};
static ListEntry* g_list = nullptr;
static int     g_listN = 0;
static BOOL    g_listZip = FALSE;
static int     g_listSel = -1;
static int     g_listHot = -1;
static WCHAR   g_zipDir[MAX_PATH] = {};  /* folder shown inside the archive, "a/b/" */
static BOOL    g_fldTrunc = FALSE;
static int     g_fldScroll = 0;
static UINT    g_fldFiles = 0, g_fldDirs = 0;
static WCHAR   g_fldHdr[512] = {};

/* GIF animation (QuickPeek yunhuaCN) */
static UINT* g_animDelays = nullptr;  /* centiseconds per frame */
static UINT  g_animN = 0, g_animI = 0;

/* Peekie prefetch: next image decoded in the background */
struct PfJob {
    LONG gen;
    Kind kind;
    Gdiplus::Bitmap* bmp;
    int exifOrient;
    HBITMAP dib;                /* bmp at its on-screen size */
    int dibW, dibH, fitW, fitH;
    PdfDoc* pdf;
    int pdfW;
    WCHAR* txt;
    size_t txtN;
    WCHAR path[LONG_PATH];
};
static volatile LONG g_pfBusy = 0;
static HBITMAP g_pfDib = nullptr; /* goes with g_pfBmp */
static int g_pfDibW = 0, g_pfDibH = 0;
static int g_navDir = 1; /* last arrow direction: prefetch that neighbour */
static Gdiplus::Bitmap* g_pfBmp = nullptr;
static WCHAR* g_pfTxt = nullptr;
static size_t g_pfTxtN = 0;
static Kind   g_pfKind = K_NONE;
static WCHAR g_pfPath[LONG_PATH] = {};

/* ---------- chrome state ---------- */
static int  g_dpi = 96;
static int  g_tbH = 48;      /* title bar (Peek: 48) */
static int  g_stripH = 30;   /* bottom strip */
static int  g_btnW = 36, g_btnH = 32, g_capW = 46, g_edgeM = 8;
static int  g_framePad = 8;  /* SM_CXFRAME + SM_CXPADDEDBORDER, cached */

/* F11 fullscreen (content only) */
static BOOL g_fs = FALSE;
static WINDOWPLACEMENT g_fsPrev = { sizeof(g_fsPrev) };

/* LayoutTitle cache — hit-testing runs per mouse move, measuring must not */
static int  g_tbCacheW = -1, g_tbCacheDpi = -1, g_tbLang = -1;
static int  g_langVer = 0;

struct TBtn { RECT r; int id; };
static TBtn  g_tb[8];
static int   g_tbN = 0;
static RECT  g_rcTitle = {};

static RECT  g_rcBar = {}, g_rcStrip = {};
struct ZBtn { RECT r; int id; };
static ZBtn  g_zb[3];
static int   g_zbN = 0;
struct Chip { RECT r; int idx; };
static Chip  g_chips[256];
static int   g_chipsN = 0;
static int   g_stripScroll = 0;

static int  g_hotBtn = -1, g_pressBtn = -1, g_hotChip = -1, g_hotZoom = -1;
static BOOL g_tracked = FALSE;
static BOOL g_panning = FALSE;
static POINT g_panPt = {};
static int  g_panX0 = 0, g_panY0 = 0;

/* Peek pin: fixed size/position + always on top */
static BOOL  g_pinned = FALSE;
static RECT  g_pinRect = {};
static RECT  g_imageRect = {};  /* last auto-fitted image placement */
static BOOL  g_sizing = FALSE;  /* interactive move/resize loop */
static RECT  g_moveStart = {};
static BOOL  g_cardNow = FALSE; /* generic card drawn while its details load */
static int   g_handlerDefers = 0; /* warm-up waits before an off-thread handler start */
static BOOL  g_wantHandler = FALSE; /* Load(): the file being loaded wants the IPreviewHandler host */

static BOOL  g_uiHold = FALSE;  /* menu/taskdialog open — suppress auto-close */
static BOOL  g_inShow = FALSE;
static BOOL  g_cloaked = FALSE; /* shown and focused, but not composed yet */
static BOOL  g_layoutReady = FALSE; /* line offsets precomputed on worker */

/* cached GDI — avoid CreateFont/Brush every WM_PAINT */
static HFONT  g_fontText = nullptr;
static HFONT  g_fontCell = nullptr;  /* spreadsheet cells (Calibri 11 pt, Excel look) */
static HFONT  g_fontCellHead = nullptr; /* frozen field names: semibold like Excel */
static HFONT  g_fontCellLink = nullptr; /* same, underlined: URLs and e-mails */
static HFONT  g_fontDoc = nullptr;   /* rich document body (Calibri 12 pt) */
static HFONT  g_fontH1 = nullptr;    /* rich heading 1 */
static HFONT  g_fontH2 = nullptr;    /* rich heading 2 */
static HFONT  g_fontUi = nullptr;
static HFONT  g_fontTip = nullptr; /* title info line: smaller than the name */
static HFONT  g_fontTitle = nullptr;
static HFONT  g_fontStrip = nullptr;
static HFONT  g_fontStripB = nullptr;   /* active sheet tab (bold) */
static HFONT  g_fontGlyph = nullptr;
static HFONT  g_fontCap = nullptr;

static void FontPreviewFontsReset()
{
    for (HFONT& f : g_fontSpecimen)
        if (f) { DeleteObject(f); f = nullptr; }
}

static void FontPreviewRelease()
{
    FontPreviewFontsReset();
    if (g_privateFontLoaded && g_privateFontPath[0])
        RemoveFontResourceExW(g_privateFontPath, FR_PRIVATE, nullptr);
    g_privateFontLoaded = FALSE;
    g_privateFontPath[0] = 0;
    g_privateFontFamily[0] = 0;
}

static HFONT FontPreviewFont(int pt)
{
    static const int sizes[] = { 48, 32, 22, 16, 12 };
    int slot = 4;
    for (int i = 0; i < (int)_countof(sizes); ++i)
        if (sizes[i] == pt) { slot = i; break; }
    const int scaledPt = MaxVal(6, MinVal(96, (int)(pt * g_zoom + 0.5)));
    if (!g_fontSpecimen[slot])
        g_fontSpecimen[slot] = CreateFontW(-MulDiv(scaledPt, g_dpi, 72), 0, 0, 0, FW_NORMAL,
            FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
            g_privateFontFamily[0] ? g_privateFontFamily : L"Segoe UI");
    return g_fontSpecimen[slot] ? g_fontSpecimen[slot] : g_fontDoc;
}

static void DrawFontPreview(HDC dc, const RECT& cr)
{
    const int cw = cr.right - cr.left, ch = cr.bottom - cr.top;
    const double scale = MaxVal(0.4, MinVal(4.0, g_zoom));
    const auto px = [&](int v) { return MulDiv((int)(v * scale + 0.5), g_dpi, 96); };
    const int gap = px(24);
    const int pageW = MinVal(MaxVal(100, cw - gap * 2), px(760));
    const int pageH = MinVal(MaxVal(100, ch - gap * 2), px(900));
    RECT page = { cr.left + (cw - pageW) / 2, cr.top + (ch - pageH) / 2,
                  cr.left + (cw + pageW) / 2, cr.top + (ch + pageH) / 2 };
    HBRUSH white = (HBRUSH)GetStockObject(WHITE_BRUSH);
    FillRect(dc, &page, white);
    FrameRect(dc, &page, (HBRUSH)GetStockObject(GRAY_BRUSH));
    SetBkMode(dc, TRANSPARENT);

    const int x = page.left + px(42);
    const int right = page.right - px(42);
    int y = page.top + px(34);
    WCHAR label[256];
    wcsncpy_s(label, g_privateFontFamily[0] ? g_privateFontFamily : PathFindFileNameW(g_path), _TRUNCATE);
    HFONT old = (HFONT)SelectObject(dc, FontPreviewFont(48));
    SetTextColor(dc, RGB(30, 30, 30));
    RECT r = { x, y, right, y + px(82) };
    DrawTextW(dc, label, -1, &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    SelectObject(dc, old);
    y = r.bottom + px(8);

    old = (HFONT)SelectObject(dc, FontPreviewFont(16));
    SetTextColor(dc, RGB(105, 105, 105));
    const WCHAR* meta = L"OpenType / TrueType font preview  •  Loaded privately by 4Peek";
    TextOutW(dc, x, y, meta, (int)wcslen(meta));
    SelectObject(dc, old);
    y += px(30);
    RECT rule = { x, y, right, y + 1 };
    FillRect(dc, &rule, (HBRUSH)GetStockObject(GRAY_BRUSH));
    y += px(24);

    const WCHAR* samples[] = {
        L"The quick brown fox jumps over the lazy dog.",
        L"Pack my box with five dozen liquor jugs.",
        L"ABCDEFGHIJKLMNÑOPQRSTUVWXYZ",
        L"abcdefghijkmnñopqrstuvwxyz",
        L"0123456789  !?&@#%+-=()[]{}",
        L"ÁÉÍÓÚ  áéíóú  € £ ¥ © ®"
    };
    const int pts[] = { 32, 22, 22, 22, 22, 22 };
    for (int i = 0; i < (int)_countof(samples); ++i) {
        HFONT f = FontPreviewFont(pts[i]);
        old = (HFONT)SelectObject(dc, f);
        SetTextColor(dc, RGB(38, 38, 38));
        RECT sr = { x, y, right, y + px(i < 2 ? 56 : 42) };
        DrawTextW(dc, samples[i], -1, &sr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        SelectObject(dc, old);
        y = sr.bottom + px(6);
        if (y >= page.bottom - px(90)) break;
    }

    y = MaxVal(y + px(8), page.bottom - px(74));
    old = (HFONT)SelectObject(dc, FontPreviewFont(12));
    SetTextColor(dc, RGB(125, 125, 125));
    const WCHAR* foot = PathFindFileNameW(g_path);
    RECT fr = { x, y, right, page.bottom - px(28) };
    DrawTextW(dc, foot, -1, &fr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    SelectObject(dc, old);
}

static HBRUSH g_brBg = nullptr;
static HBRUSH g_brHeadBg = nullptr;
static HBRUSH g_brSelTint = nullptr;   /* header cell of the active row/column */
static HPEN  g_penGrid = nullptr;      /* cached sheet gridlines (hot path) */
static HPEN  g_penSel = nullptr;       /* cached active-cell outline */
static HPEN  g_penBorder = nullptr;    /* cached header/list borders */
static HBRUSH g_brSelFill = nullptr;   /* Excel fill handle */
static HBRUSH g_brRowAlt = nullptr; /* Excel-like alternating data rows */
static HBRUSH g_brHot = nullptr;
static HBRUSH g_brClose = nullptr;
static HBRUSH g_brAccent = nullptr;
static HBRUSH g_brBorder = nullptr;
static HBRUSH g_brFindBg = nullptr;
static HBRUSH g_brFindCur = nullptr;
static HBRUSH g_brFindBar = nullptr;
static int    g_brDark = -1; /* tri-state: -1 unknown, 0 light, 1 dark */
static HICON  g_ico16 = nullptr;
static BOOL   g_ico16Owned = FALSE;
/* Current per-file icons are owned by g_previewIconCache (or shared system
   resources for the lister/default icon); these are non-owning paint handles. */
static HICON  g_fileIconSmall = nullptr;
static HWND   g_anchorMon = nullptr; /* Explorer HWND for monitor */
static HWND   g_tip = nullptr;

/* Reused paint DIB so we do not allocate a full-window bitmap every WM_PAINT. */
static BackBuffer g_back;
static BOOL g_fsBar = FALSE; /* fullscreen: metadata line at the bottom edge */

static BOOL StartHandlerIfNeeded(HWND hwnd); /* TRUE = the handler start was kicked now */
static void QueueCard(const WCHAR* path);
static void RichCacheClear(); /* rich-row segment widths died with the fonts */
static BOOL SheetMode();          /* spreadsheet grid mode (Excel-look painter) */
static BOOL WordLike(const WCHAR* path); /* Word/ODF/RTF: rich document painter */
static void SheetBuildPrefix();   /* prefix x of the active sheet (SheetColAt) */
static void ClampScrolls(HWND hwnd);
static COLORREF SelTint();        /* active header tint (used by EnsurePaintGdi) */

static bool ReadAtFile(void* ctx, unsigned long long off, void* dst, size_t n);
static inline BOOL StyledMark(WCHAR c);  /* style-marker walkers (rich layout) */
static inline void StyledApply(WCHAR c, UINT& f, int& color);
static int RichMeasure(HDC dc, const WCHAR* line, int kind, UINT f0, int color0,
                       int from, int count);
static HFONT RichFont(int kind, UINT f);
static void LayoutTitle(HWND hwnd);
static void LayoutStrip(HWND hwnd);
/* Secondary title-bar line: format-specific facts + size. Built once per
   content change so DrawTitleBar stays allocation-free. */
static void BuildTitleExtra()
{
    g_titleExtra[0] = 0;
    WCHAR parts[4][160] = {};
    int n = 0;
    if (g_fmtInfo[0] && n < 4)
        wcsncpy_s(parts[n++], g_fmtInfo, _TRUNCATE);
    /* Skip on-disk size when fmt already carries it (ZIP "comp → uncomp"). */
    if (g_meta.valid && g_meta.size && !g_listZip
        && !(g_meta.attributes & FILE_ATTRIBUTE_DIRECTORY) && n < 4) {
        WCHAR hs[48];
        FormatSizeW(g_meta.size, hs, _countof(hs));
        /* Prefer "2.3 MB" over the long "2.3 MB (2 412 032 bytes)" form used in tips */
        wcsncpy_s(parts[n++], hs, _TRUNCATE);
    }
    if (g_kind == K_FOLDER && (g_fldFiles || g_fldDirs) && n < 4) {
        swprintf_s(parts[n++], L"%llu %s",
                   (unsigned long long)(g_fldFiles + g_fldDirs), Tr(L"Items"));
    }
    if (!n) return;
    size_t used = 0;
    for (int i = 0; i < n; ++i) {
        if (i) {
            if (used + 3 >= _countof(g_titleExtra)) break;
            g_titleExtra[used++] = L' ';
            g_titleExtra[used++] = 0x2022; /* bullet */
            g_titleExtra[used++] = L' ';
            g_titleExtra[used] = 0;
        }
        wcsncat_s(g_titleExtra, parts[i], _TRUNCATE);
        used = wcslen(g_titleExtra);
    }
}

static void SetTitleIfChanged(HWND hwnd, const WCHAR* name);
static void ContentLoaded(HWND hwnd);
static void TextFreeLayoutPool();
static void TextInvalidateLayout();
static void TextBuildLayout(HWND hwnd);
/* repaint just the title-bar band (hover/press state) and the bottom bar */
static void InvalidateTitleBand(HWND hwnd)
{
    RECT tr = { 0, 0, MaxVal(g_rcBar.right, 1), g_tbH + 1 };
    InvalidateRect(hwnd, &tr, FALSE);
}
static void InvalidateBarIfAny(HWND hwnd)
{
    if (g_rcBar.right > g_rcBar.left) InvalidateRect(hwnd, &g_rcBar, FALSE);
}
static void Load(const WCHAR* path, Gdiplus::Bitmap* preBmp = nullptr,
                 WCHAR* preTxt = nullptr, size_t preTxtN = 0, Kind preKind = K_NONE);

/* ---------- layout metrics ---------- */

/* GetDpiForWindow is only declared for _WIN32_WINNT >= 0x0A00 — resolve it at
   runtime so any toolset builds (same pattern as AboutText's IsWow64Process2). */
static UINT DpiOfWindow(HWND hwnd)
{
    typedef UINT (WINAPI *PFN_GetDpiForWindow)(HWND);
    static PFN_GetDpiForWindow pGet = []() -> PFN_GetDpiForWindow {
        HMODULE u = GetModuleHandleW(L"user32.dll");
        return u ? (PFN_GetDpiForWindow)(void*)GetProcAddress(u, "GetDpiForWindow")
                 : nullptr;
    }();
    if (pGet) {
        UINT d = pGet(hwnd);
        if (d) return d;
    }
    HDC dc = GetDC(hwnd);
    UINT dpi = (UINT)GetDeviceCaps(dc, LOGPIXELSX);
    ReleaseDC(hwnd, dc);
    return dpi ? dpi : 96;
}

static void MetricsUpdate(HWND hwnd)
{
    g_dpi = (int)DpiOfWindow(hwnd);
    g_tbH    = MulDiv(48, g_dpi, 96);
    g_stripH = MulDiv(30, g_dpi, 96);
    g_btnW   = MulDiv(36, g_dpi, 96);
    g_btnH   = MulDiv(32, g_dpi, 96);
    g_capW   = MulDiv(46, g_dpi, 96);
    g_edgeM  = MulDiv(8, g_dpi, 96);
    g_framePad = GetSystemMetrics(SM_CXFRAME) + GetSystemMetrics(SM_CXPADDEDBORDER);
}

static BOOL StripVisible()
{
    if (!g_settings.FilmStrip || g_fs || g_kind == K_NONE) return FALSE;
    /* Do not reserve an empty 30 px footer. Navigation needs it only when
       there are neighbours; otherwise images use it for the zoom controls. */
    if (g_nFiles > 1) return TRUE; /* folders and archives preview too */
    if (!g_loading && (g_kind == K_IMAGE || g_kind == K_HANDLER)) return TRUE;
    return FALSE;
}

static RECT ContentRect(HWND hwnd)
{
    RECT rc; GetClientRect(hwnd, &rc);
    if (g_fs) return rc;
    RECT cr = rc;
    cr.top += g_tbH;
    if (StripVisible()) cr.bottom -= g_stripH;
    if (cr.bottom < cr.top + 1) cr.bottom = cr.top + 1;
    if (cr.right < cr.left + 1) cr.right = cr.left + 1;
    return cr;
}

/* IPreviewHandler host (PDF/Office) — runs on its own thread (4PeekPreview.cpp).
   Start triggers, all coalesced so rapid navigation never queues one DoPreview
   per file: the 600 ms timer armed by Load() (reset on every navigation), a
   finished surrogate warm-up (WM_WARM_READY) and the stale-READY restart.
   The start is further deferred while the icon placeholder is still loading:
   the file's icon is the guaranteed first thing on screen and the preview
   lands 2-3 s later — an order the pipeline enforces, not a cosmetic delay. */
static BOOL StartHandlerIfNeeded(HWND hwnd)
{
    /* g_wantHandler gates the start. PreviewActive used to block forever when
       READY was set but the host stayed hidden — allow a re-POST of OPEN so
       HstOpen can rebuild; PreviewStart no longer drops STARTING/READY. */
    if (!g_wantHandler || !hwnd || !g_path[0]) return FALSE;
    if ((g_loading || PreviewWarmPending()) && ++g_handlerDefers <= 150) {
        SetTimer(hwnd, IDT_HANDLER, 30, nullptr);
        return FALSE;
    }
    RECT rc = ContentRect(hwnd);
    if (rc.right - rc.left < 32 || rc.bottom - rc.top < 32) {
        SetTimer(hwnd, IDT_HANDLER, 50, nullptr);
        return FALSE;
    }
    PreviewStart(hwnd, g_path, &rc, LoadGeneration());
    return TRUE;
}

/* ---------- cached GDI objects ---------- */

/* everything whose colour follows the theme */
static void FreeThemeGdi()
{
    const auto drop = [](auto&... h) { ((DeleteObject(h), h = nullptr), ...); };
    drop(g_brBg, g_brHeadBg, g_brSelTint, g_brSelFill, g_penGrid, g_penSel, g_penBorder,
         g_brRowAlt, g_brHot, g_brClose, g_brAccent, g_brBorder, g_brFindBg, g_brFindCur, g_brFindBar);
    if (g_ico16 && g_ico16Owned) DestroyIcon(g_ico16);
    g_ico16 = nullptr; g_ico16Owned = FALSE;
}

static void EnsurePaintGdi()
{
    const BOOL dark = ThemeDark() ? TRUE : FALSE;
    if (g_brDark != dark) {
        FreeThemeGdi();
        g_brDark = dark;
    }
    if (!g_brBg)     g_brBg     = CreateSolidBrush(ThemeBg());
    if (!g_brHeadBg) g_brHeadBg = CreateSolidBrush(ThemeHeadBg());
    if (!g_brSelTint) g_brSelTint = CreateSolidBrush(SelTint());
    if (!g_brSelFill) g_brSelFill = CreateSolidBrush(ThemeSelBrd());
    if (!g_penGrid)   g_penGrid = CreatePen(PS_SOLID, 1, ThemeGrid());
    if (!g_penSel)    g_penSel = CreatePen(PS_SOLID, MaxVal(1, MulDiv(2, g_dpi, 96)), ThemeSelBrd());
    if (!g_penBorder) g_penBorder = CreatePen(PS_SOLID, 1, ThemeBorder());
    /* Banded rows: soft tint like Excel tables / modern grid views */
    if (!g_brRowAlt) g_brRowAlt = CreateSolidBrush(ThemeDark() ? RGB(38, 38, 38) : RGB(248, 248, 248));
    if (!g_brHot)    g_brHot    = CreateSolidBrush(ThemeHotBg());
    if (!g_brClose)  g_brClose  = CreateSolidBrush(ThemeCloseBg());
    if (!g_brAccent) g_brAccent = CreateSolidBrush(ThemeAccent());
    if (!g_brBorder) g_brBorder = CreateSolidBrush(ThemeBorder());
    if (!g_brFindBg)   g_brFindBg   = CreateSolidBrush(ThemeFindBg());
    if (!g_brFindCur)  g_brFindCur  = CreateSolidBrush(ThemeFindCur());
    if (!g_brFindBar)  g_brFindBar  = CreateSolidBrush(ThemeFindBar());
    if (!g_ico16) {
        const int s = MulDiv(16, g_dpi, 96);
        g_ico16 = (HICON)LoadImageW(g_hInst, MAKEINTRESOURCEW(IDI_4PEEK),
                                    IMAGE_ICON, s, s, LR_DEFAULTCOLOR);
        g_ico16Owned = g_ico16 != nullptr;
        if (!g_ico16) g_ico16 = LoadIconW(nullptr, IDI_APPLICATION); /* shared */
    }
    if (!g_fontText)
        g_fontText = CreateFontW(-MulDiv(15, g_dpi, 96), 0, 0, 0, FW_NORMAL, 0, 0, 0,
            DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, FIXED_PITCH, L"Consolas");
    if (!g_fontCell)
        g_fontCell = CreateFontW(-MulDiv(15, g_dpi, 96), 0, 0, 0, FW_NORMAL, 0, 0, 0,
            DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Calibri"); /* Excel cell font */
    if (!g_fontCellHead)
        g_fontCellHead = CreateFontW(-MulDiv(15, g_dpi, 96), 0, 0, 0, FW_BOLD, 0, 0, 0,
            DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Calibri");
    if (!g_fontCellLink)
        g_fontCellLink = CreateFontW(-MulDiv(15, g_dpi, 96), 0, 0, 0, FW_NORMAL, 0, TRUE, 0,
            DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Calibri");
    if (!g_fontDoc)
        g_fontDoc = CreateFontW(-MulDiv(16, g_dpi, 96), 0, 0, 0, FW_NORMAL, 0, 0, 0,
            DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Calibri");
    if (!g_fontH1)
        g_fontH1 = CreateFontW(-MulDiv(24, g_dpi, 96), 0, 0, 0, FW_BOLD, 0, 0, 0,
            DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Calibri");
    if (!g_fontH2)
        g_fontH2 = CreateFontW(-MulDiv(18, g_dpi, 96), 0, 0, 0, FW_BOLD, 0, 0, 0,
            DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Calibri");
    if (!g_fontUi)
        g_fontUi = CreateFontW(-MulDiv(16, g_dpi, 96), 0, 0, 0, FW_NORMAL, 0, 0, 0,
            DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    if (!g_fontTitle)
        g_fontTitle = CreateFontW(-MulDiv(14, g_dpi, 96), 0, 0, 0, FW_NORMAL, 0, 0, 0,
            DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    if (!g_fontStrip)
        g_fontStrip = CreateFontW(-MulDiv(12, g_dpi, 96), 0, 0, 0, FW_NORMAL, 0, 0, 0,
            DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    /* the title info line must read as secondary: 12 px under the 14 px name */
    if (!g_fontTip)
        g_fontTip = CreateFontW(-MulDiv(12, g_dpi, 96), 0, 0, 0, FW_NORMAL, 0, 0, 0,
            DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    if (!g_fontStripB)
        g_fontStripB = CreateFontW(-MulDiv(12, g_dpi, 96), 0, 0, 0, FW_BOLD, 0, 0, 0,
            DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    if (!g_fontGlyph)
        g_fontGlyph = CreateFontW(-MulDiv(14, g_dpi, 96), 0, 0, 0, FW_NORMAL, 0, 0, 0,
            DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe MDL2 Assets");
    if (!g_fontCap)
        g_fontCap = CreateFontW(-MulDiv(10, g_dpi, 96), 0, 0, 0, FW_NORMAL, 0, 0, 0,
            DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe MDL2 Assets");
}

static void FreePaintGdi()
{
    const auto drop = [](auto&... h) { ((DeleteObject(h), h = nullptr), ...); };
    drop(g_fontText, g_fontCell, g_fontCellHead, g_fontCellLink, g_fontDoc, g_fontH1, g_fontH2, g_fontUi, g_fontTitle,
         g_fontStrip, g_fontTip, g_fontStripB, g_fontGlyph, g_fontCap);
    for (auto& row : g_fontRichCache)
        for (auto& f : row)
            drop(f);
    RichCacheClear(); /* segment widths were measured with the old fonts */
    /* specimen fonts are DPI-scaled too; rebuild them after a monitor change. */
    FontPreviewFontsReset();
    FreeThemeGdi();
    g_brDark = -1;
}

static void InvalidateContent(HWND hwnd);
/* RTF handed over by the load result; the RichEdit stream-in runs on the next
   message pass (see WM_DOC_CREATE) instead of inside WM_CONTENT_READY. Lives
   before 4PeekDocView.inl so DocDestroy can free it on every teardown. */
static char* g_docRtf = nullptr;
static size_t g_docRtfN = 0;
#include "4PeekDocView.inl"

static FileDetails g_det = {};

/* One cache for whatever single picture is on screen (image, handler
   placeholder or card thumbnail). */
#define IDT_SHARP 0x5348
#define IDT_FSBAR 0x4653 /* fullscreen info bar auto-hide */
static ScaledBitmap g_scaled;
/* first-paint DIB handed over by the load worker (DrawImageFast adopts it) */
static HBITMAP g_preDib = nullptr;
static int g_preW = 0, g_preH = 0;
static const Gdiplus::Bitmap* g_preSrc = nullptr;

/* PE header fields of the current EXE/DLL preview (claimed from the worker) */
static PeCardInfo g_pe = {};

static void ImageCacheDrop()
{
    g_scaled.Drop();
    if (g_preDib) { DeleteObject(g_preDib); g_preDib = nullptr; }
    g_preW = g_preH = 0;
    g_preSrc = nullptr;
}

/* draws g_bmp at x,y sized w×h, clipped to cr */
/* Decode edge for the current monitor: native view + modest zoom headroom,
   never more than 2560. Large photos then paint from a already-screen-sized
   DIB instead of resampling multi-MP sources on the UI thread. */
static int ImageDecodeEdge()
{
    int edge = 1920;
    if (g_hwndViewer) {
        HMONITOR mon = MonitorFromWindow(g_hwndViewer, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi = { sizeof(mi) };
        if (GetMonitorInfoW(mon, &mi)) {
            const int mw = mi.rcWork.right - mi.rcWork.left;
            const int mh = mi.rcWork.bottom - mi.rcWork.top;
            edge = MaxVal(mw, mh);
            /* 1.25x headroom for light zoom-in without re-decode */
            edge = MinVal(2560, MaxVal(1280, edge + edge / 4));
        }
    }
    return edge;
}

/* The box AutoFitWindow() will fit the next picture into (0 = it will not). */
static void ImageFitBox(int* w, int* h)
{
    *w = *h = 0;
    HWND hv = g_hwndViewer;
    if (!hv || !g_settings.AutoFitImage || g_pinned || g_fs || IsZoomed(hv) || IsIconic(hv)) return;
    MONITORINFO mi = { sizeof(mi) };
    if (!GetMonitorInfoW(MonitorFromWindow(hv, MONITOR_DEFAULTTONEAREST), &mi)) return;
    *w = (mi.rcWork.right - mi.rcWork.left) * 85 / 100;
    *h = (mi.rcWork.bottom - mi.rcWork.top) * 85 / 100;
}

/* any thread: the picture scaled to its on-screen size */
static void PreScale(Gdiplus::Bitmap* b, int fitW, int fitH, double zoom, HBITMAP* dib, int* w, int* h)
{
    if (!b) return;
    const UINT iw = b->GetWidth(), ih = b->GetHeight();
    if (!iw || !ih) return;
    /* enlargements are stretched at paint time from a 1:1 DIB */
    const double s = fitW > 0 && fitH > 0
        ? MinVal(1.0, MinVal((double)fitW / iw, (double)fitH / ih)) : MinVal(1.0, zoom);
    const int pw = (int)(iw * s), ph = (int)(ih * s);
    if (pw > 0 && ph > 0 && (long long)pw * ph <= 16000000LL && BuildScaledDib(dib, b, pw, ph)) {
        *w = pw; *h = ph;
    }
}

static void DrawImageFast(HDC dc, const RECT& cr, int x, int y, int w, int h)
{
    /* animations change every frame: no cache */
    bool cache = g_animN <= 1;
    /* the worker already built this exact DIB: claim it, no UI resample */
    if (cache && g_preDib && g_preSrc == g_bmp && abs(g_preW - ScaledBitmap::DibEdge(w, g_bmp->GetWidth())) <= 2
        && abs(g_preH - ScaledBitmap::DibEdge(h, g_bmp->GetHeight())) <= 2) {
        g_scaled.Adopt(g_preDib, g_preW, g_preH, g_bmp);
        g_preDib = nullptr;
    }
    /* predicted and painted sizes can differ by a rounding pixel: paint the
       DIB at its own size instead of resampling the picture again */
    if (cache && g_scaled.dib && g_scaled.src == g_bmp
        && abs(g_scaled.w - w) <= 2 && abs(g_scaled.h - h) <= 2) {
        x += (w - g_scaled.w) / 2; y += (h - g_scaled.h) / 2;
        w = g_scaled.w; h = g_scaled.h;
    }
    if (cache && !g_scaled.Matches(g_bmp, w, h)) {
        /* zooming or resizing in quick steps: draw rough now, sharpen when it settles */
        static ULONGLONG last = 0;
        const ULONGLONG now = GetTickCount64();
        if (g_scaled.src == g_bmp && now - last < 90 && g_hwndViewer) {
            cache = false;
            SetTimer(g_hwndViewer, IDT_SHARP, 95, nullptr);
        }
        last = now;
    }
    /* transient frames: one GDI stretch of the cached DIB instead of a full
       GDI+ resample of the source (multi-MP photos zoom smoothly) */
    if (!cache && g_scaled.src == g_bmp && g_scaled.dib) {
        g_scaled.DrawStretched(dc, cr, x, y, w, h);
        return;
    }
    g_scaled.Draw(dc, cr, g_bmp, x, y, w, h, cache);
}

static void FreeContent()
{
    ImageCacheDrop();
    if (g_det.icon) DestroyIcon(g_det.icon);
    memset(&g_det, 0, sizeof(g_det));
    if (g_hwndViewer) KillTimer(g_hwndViewer, IDT_ANIM);
    if (g_hwndViewer) KillTimer(g_hwndViewer, IDT_HANDLER);
    if (g_hwndViewer) KillTimer(g_hwndViewer, IDT_FIND);
    g_cardNow = FALSE;
    PreviewStop();
    DocDestroy();
    FontPreviewRelease();
    g_wantHandler = FALSE;
    delete g_bmp; g_bmp = nullptr;
    PdfClose(g_pdf); g_pdf = nullptr;
    if (g_txt) { HeapFree(GetProcessHeap(), 0, g_txt); g_txt = nullptr; }
    delete g_sheet; g_sheet = nullptr;
    g_sheetIdx = 0; g_selR = g_selC = -1;
    if (g_list) { HeapFree(GetProcessHeap(), 0, g_list); g_list = nullptr; }
    g_listN = 0; g_listSel = g_listHot = -1; g_listZip = FALSE;
    if (g_animDelays) { HeapFree(GetProcessHeap(), 0, g_animDelays); g_animDelays = nullptr; }
    g_txtN = 0; g_txtH = 0;
    g_fmtInfo[0] = 0;
    g_titleExtra[0] = 0;
    TextFreeLayoutPool();
    g_cpl = 0; g_layoutW = 0;
    for (auto& e : g_runCache) e.line = -1;
    g_findOn = FALSE; g_findN = 0; g_findCount = 0; g_findCur = 0;
    HeapFree(GetProcessHeap(), 0, g_findOff); g_findOff = nullptr; g_findCap = 0;
    g_fldScroll = 0; g_fldTrunc = FALSE;
    g_fldFiles = g_fldDirs = 0; g_fldHdr[0] = 0;
    g_animN = g_animI = 0;
    g_zoom = 1.0; g_scrollX = 0; g_scrollY = 0;
    g_stripScroll = 0;
    memset(&g_vinfo, 0, sizeof(g_vinfo));
    memset(&g_meta, 0, sizeof(g_meta));
    g_kind = K_NONE;
}

/* Reused paint DC — Create/Delete per WM_PAINT added up during hover storms */
static HDC     g_memDc = nullptr; /* g_back's DC, for in-place panning */

static void FreeDib()
{
    g_back.Free();
    g_memDc = nullptr;
}

static void PrefetchDrop()
{
    if (g_pfDib) { DeleteObject(g_pfDib); g_pfDib = nullptr; }
    if (g_pfBmp) { delete g_pfBmp; g_pfBmp = nullptr; }
    if (g_pfTxt) { HeapFree(GetProcessHeap(), 0, g_pfTxt); g_pfTxt = nullptr; }
    PdfClose(g_pfPdf); g_pfPdf = nullptr;
    g_pfTxtN = 0; g_pfKind = K_NONE;
    g_pfPath[0] = 0;
}

/* ---------- sibling list (nav) ---------- */

static void FreeFiles()
{
    for (int i = 0; i < g_nFiles; ++i)
        HeapFree(GetProcessHeap(), 0, g_files[i]);
    HeapFree(GetProcessHeap(), 0, g_files);
    g_files = nullptr; g_nFiles = 0; g_capFiles = 0; g_idx = -1;
}

static BOOL PushFile(const WCHAR* name)
{
    if (g_nFiles >= g_capFiles) {
        int nc = g_capFiles ? g_capFiles * 2 : 32;
        /* HeapReAlloc does not accept a null block: first growth must allocate */
        WCHAR** nf = (WCHAR**)(g_files
            ? HeapReAlloc(GetProcessHeap(), 0, g_files, nc * sizeof(WCHAR*))
            : HeapAlloc(GetProcessHeap(), 0, nc * sizeof(WCHAR*)));
        if (!nf) return FALSE;
        g_files = nf; g_capFiles = nc;
    }
    size_t len = wcslen(name) + 1;
    g_files[g_nFiles] = (WCHAR*)HeapAlloc(GetProcessHeap(), 0, len * 2);
    if (!g_files[g_nFiles]) return FALSE;
    memcpy(g_files[g_nFiles], name, len * 2);
    ++g_nFiles;
    return TRUE;
}

/* path of sibling i — folder mode joins g_dir, drop mode stores full paths */
static void FileAt(int i, WCHAR* out, size_t cch)
{
    if (i < 0 || i >= g_nFiles) { out[0] = 0; return; }
    if (g_customList)
        wcsncpy_s(out, cch, g_files[i], _TRUNCATE);
    else
        swprintf_s(out, cch, L"%s%s%s", g_dir,
                   g_dir[0] && g_dir[wcslen(g_dir) - 1] == L'\\' ? L"" : L"\\", g_files[i]);
}

/* anchor may be null — used after a delete to rebuild the strip */
static void CollectDirNamed(const WCHAR* dir, const WCHAR* anchor)
{
    FreeFiles();
    g_customList = FALSE;
    wcsncpy_s(g_dir, dir ? dir : L"", _TRUNCATE);

    WCHAR pat[LONG_PATH + 4] = {};
    if (!ToLongPath(g_dir, pat, LONG_PATH)) return;
    wcsncat_s(pat, L"\\*", _TRUNCATE);
    WIN32_FIND_DATAW fd;
    /* FindExInfoBasic + LARGE_FETCH are Windows 7+; Vista rejects them. On
       Vista the manifest reports the true 6.0, so one check serves both.
       Hand-rolled with VerifyVersionInfoW: the VersionHelpers inline set is
       missing from older SDKs this project still builds with. */
    static const BOOL s_findEx = [] {
        OSVERSIONINFOEXW os = { (DWORD)sizeof(os), 6, 1, 0, 0, { 0 }, 0, 0, 0, 0, 0 };
        DWORDLONG mask = 0;
        VER_SET_CONDITION(mask, VER_MAJORVERSION, VER_GREATER_EQUAL);
        VER_SET_CONDITION(mask, VER_MINORVERSION, VER_GREATER_EQUAL);
        return VerifyVersionInfoW(&os, VER_MAJORVERSION | VER_MINORVERSION, mask) != FALSE;
    }();
    HANDLE h = INVALID_HANDLE_VALUE;
    if (s_findEx)
        h = FindFirstFileExW(pat, FindExInfoBasic, &fd, FindExSearchNameMatch,
                             nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE)
        h = FindFirstFileW(pat, &fd); /* Vista, or the flags were rejected */
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        /* folders and archives stay in the list: arrows and the film strip
           walk into them like any other previewable entry */
        if (!PushFile(fd.cFileName)) break;
        if (g_nFiles >= 20000) break; /* hard cap — nav list */
    } while (FindNextFileW(h, &fd));
    FindClose(h);

    if (g_nFiles > 1) {
        qsort(g_files, (size_t)g_nFiles, sizeof(WCHAR*),
            [](const void* a, const void* b) -> int {
                return _wcsicmp(*(WCHAR* const*)a, *(WCHAR* const*)b);
            });
    }

    if (!anchor) return;
    for (int i = 0; i < g_nFiles; ++i)
        if (!_wcsicmp(g_files[i], anchor)) { g_idx = i; break; }
}

static void CollectDir(const WCHAR* path)
{
    if (path[0] == L':') { FreeFiles(); g_dir[0] = 0; g_customList = FALSE; return; }
    if (g_customList) return; /* keep a dropped file list intact */
    WCHAR dir[LONG_PATH];
    wcsncpy_s(dir, path, _TRUNCATE);
    PathRemoveFileSpecW(dir);
    const WCHAR* name = PathFindFileNameW(path);
    /* arrows stay in the same folder: don't enumerate and sort it on every step */
    if (g_nFiles && !_wcsicmp(dir, g_dir)) {
        if (g_idx >= 0 && g_idx < g_nFiles && !_wcsicmp(g_files[g_idx], name)) return;
        for (int i = 0; i < g_nFiles; ++i)
            if (!_wcsicmp(g_files[i], name)) { g_idx = i; return; }
    }
    CollectDirNamed(dir, name);
}

/* ---------- async load (window first, decode on worker — Peekie) ---------- */

struct LoadResult {
    int fitW, fitH; /* ImageFitBox() at queue time */
    LONG gen;
    Kind kind;
    Gdiplus::Bitmap* bmp;
    HBITMAP preDib;         /* display-size DIB built here; first paint is a blit */
    int     preW, preH;
    PeCardInfo pe;          /* EXE/DLL/SCR header fields for the details card */
    WCHAR* txt;
    size_t txtN;
    WCHAR fmt[160];         /* format-specific tooltip line (dims/pages/...) */
    OoxSheet* sheet;        /* spreadsheets: parsed cell grid */
    char* rtf;              /* K_DOC */
    size_t rtfN;
    int pageTw, marTw;
    FileMeta meta;          /* cached — TipsUpdate/cards stop reopening the file */
    FileVersionInfo vinfo;  /* exe/dll details, filled for FALLBACK */
    FileDetails det;        /* generic card */
    PdfDoc* pdf;
    int pdfW;
    /* text layout precomputed off the UI thread (offsets + tokenizer state) */
    int*  lnOff;
    BYTE* lnState;
    int   lnN;
    int   lnCap;
    WCHAR path[LONG_PATH];
    WCHAR fontFamily[LF_FACESIZE];
    BOOL fontAdded;
    BOOL forceCard; /* QueueCard after failed handler: stay on FALLBACK */
};

static BOOL LoadPrivateFont(const WCHAR* path, WCHAR* family, size_t cch)
{
    if (!path || !*path || !family || cch < LF_FACESIZE) return FALSE;
    family[0] = 0;
    if (!AddFontResourceExW(path, FR_PRIVATE, nullptr)) return FALSE;

    /* GDI+ exposes the family embedded in this exact file; enumerating all GDI
       families could otherwise pick an unrelated installed font alphabetically. */
    Gdiplus::PrivateFontCollection fonts;
    if (fonts.AddFontFile(path) != Gdiplus::Ok) {
        RemoveFontResourceExW(path, FR_PRIVATE, nullptr);
        return FALSE;
    }
    Gdiplus::FontFamily families[8];
    INT found = 0;
    if (fonts.GetFamilies((INT)_countof(families), families, &found) != Gdiplus::Ok || found <= 0 ||
        families[0].GetFamilyName(family, 0) != Gdiplus::Ok || !family[0]) {
        RemoveFontResourceExW(path, FR_PRIVATE, nullptr);
        return FALSE;
    }
    family[LF_FACESIZE - 1] = 0;
    return TRUE;
}

/* One pass over the text: line starts + carried tokenizer state, into buffers
   that may be fresh (worker precompute) or pooled (UI rebuild) — (*pCap) grows
   by doubling, bounded at LN_CAP. FALSE = out of memory / over the cap with
   nothing scanned; *pOff/*pSt then hold whatever buffer was allocated (caller
   keeps it pooled or frees it). No GDI, safe on a worker. */
static BOOL TextScanLines(const CodeLang* lang, const WCHAR* t, size_t txtN,
                          int** pOff, BYTE** pSt, int* pN, int* pCap)
{
    const int LN_CAP = 2000000;
    if (!t || txtN > (size_t)INT_MAX) return FALSE; /* offsets are stored as int */
    int cap = *pCap, n = 0;
    int* off = *pOff;
    BYTE* stt = *pSt;
    if (cap <= 0 || !off || !stt) {
        /* Estimate line count from file size so large logs grow fewer times. */
        cap = (int)MinVal((size_t)65536, MaxVal((size_t)4096, txtN / 40 + 256));
        off = (int*)HeapAlloc(GetProcessHeap(), 0, (size_t)cap * sizeof(int));
        stt = (BYTE*)HeapAlloc(GetProcessHeap(), 0, (size_t)cap);
        if (!off || !stt) {
            HeapFree(GetProcessHeap(), 0, off);
            HeapFree(GetProcessHeap(), 0, stt);
            *pOff = nullptr; *pSt = nullptr; *pN = 0; *pCap = 0;
            return FALSE;
        }
    }
    BYTE st = 0;
    int start = 0;
    for (int i = 0; i <= (int)txtN; ++i) {
        { /* jump to the next line break */
            const WCHAR* nl = i < (int)txtN ? wmemchr(t + i, L'\n', txtN - (size_t)i) : nullptr;
            i = nl ? (int)(nl - t) : (int)txtN;
        }
        {
            if (n >= cap) {
                if (cap >= LN_CAP) break;
                int nc = MinVal(LN_CAP, cap * 2);
                int* no = (int*)HeapReAlloc(GetProcessHeap(), 0, off, (size_t)nc * sizeof(int));
                if (!no) break;
                off = no; /* HeapReAlloc may have moved the block. */
                BYTE* ns = (BYTE*)HeapReAlloc(GetProcessHeap(), 0, stt, (size_t)nc);
                if (!ns) break; /* both arrays still have at least the old cap */
                stt = ns;
                cap = nc;
            }
            off[n] = start;
            stt[n] = st;
            ++n;
            start = i + 1;
            if (i == (int)txtN) break;
            /* strip CR so state machine does not see trailing \r */
            int len = i - off[n - 1];
            if (len > 0 && t[i - 1] == L'\r') --len;
            st = CodeStateAfterLine(lang, t + off[n - 1], len, st);
        }
    }
    *pOff = off; *pSt = stt; *pN = n; *pCap = cap;
    return n > 0;
}

/* Build line-start table + carried tokenizer state off the UI thread. */
static void TextPrecomputeLines(const WCHAR* txt, size_t txtN, const WCHAR* path,
                                int** outOff, BYTE** outSt, int* outN, int* outCap)
{
    *outOff = nullptr; *outSt = nullptr; *outN = 0; *outCap = 0;
    if (!txt || !txtN) return;
    int* off = nullptr;
    BYTE* stt = nullptr;
    int n = 0, cap = 0;
    if (!TextScanLines(CodeLangForPath(path), txt, txtN, &off, &stt, &n, &cap)) {
        HeapFree(GetProcessHeap(), 0, off);
        HeapFree(GetProcessHeap(), 0, stt);
        return;
    }
    *outOff = off; *outSt = stt; *outN = n; *outCap = cap;
}

/* premultiplied ARGB draws several times faster than what the decoders return */
static void ToPargb(Gdiplus::Bitmap** bmp)
{
    Gdiplus::Bitmap* src = *bmp;
    if (!src || src->GetPixelFormat() == PixelFormat32bppPARGB) return;
    const GUID time = Gdiplus::FrameDimensionTime;
    if (src->GetFrameCount(&time) > 1) return; /* animation keeps its frames */
    const UINT wu = src->GetWidth(), hu = src->GetHeight();
    if (!wu || !hu || wu > (UINT)INT_MAX || hu > (UINT)INT_MAX) return;
    const INT w = (INT)wu, h = (INT)hu;
    Gdiplus::Bitmap* dst = CreateGdipBitmap(w, h, PixelFormat32bppPARGB);
    if (!dst || dst->GetLastStatus() != Gdiplus::Ok) { delete dst; return; }
    Gdiplus::Graphics g(dst);
    g.SetCompositingMode(Gdiplus::CompositingModeSourceCopy);
    g.SetInterpolationMode(Gdiplus::InterpolationModeNearestNeighbor);
    if (g.DrawImage(src, Gdiplus::Rect(0, 0, w, h), 0, 0, w, h, Gdiplus::UnitPixel) != Gdiplus::Ok) {
        delete dst;
        return;
    }
    delete src;
    *bmp = dst;
}

static bool QueueViewerWorker(LPTHREAD_START_ROUTINE worker, void* param)
{
    if (QueueUserWorkItem(worker, param, WT_EXECUTELONGFUNCTION)) return true;
    /* QueueUserWorkItem can fail under pool pressure. Never execute a file
       decoder on the UI thread as a fallback. */
    HANDLE thread = CreateThread(nullptr, 0, worker, param, 0, nullptr);
    if (!thread) return false;
    CloseHandle(thread);
    return true;
}

static void FreeLoadResult(LoadResult* r)
{
    if (!r) return;
    if (r->fontAdded) RemoveFontResourceExW(r->path, FR_PRIVATE, nullptr);
    PdfClose(r->pdf);
    if (r->preDib) DeleteObject(r->preDib);
    delete r->bmp;
    delete r->sheet;
    if (r->det.icon) DestroyIcon(r->det.icon);
    if (r->txt) HeapFree(GetProcessHeap(), 0, r->txt);
    if (r->rtf) HeapFree(GetProcessHeap(), 0, r->rtf);
    if (r->lnOff) HeapFree(GetProcessHeap(), 0, r->lnOff);
    if (r->lnState) HeapFree(GetProcessHeap(), 0, r->lnState);
    HeapFree(GetProcessHeap(), 0, r);
}

/* Two-phase load: the worker posts what it can show at once, then asks the
   (possibly slow) Shell thumbnail provider and posts its bitmap to replace it. */
enum { UP_NONE, UP_CARD, UP_IMAGE, UP_DECK };
struct ThumbUp { LONG gen; int mode; Gdiplus::Bitmap* bmp; };

static BOOL IsDeckPath(const WCHAR* path)
{
    const OoxKind k = OoxKindForPath(path);
    return k == OOX_SLIDES || k == OOX_PPT || k == OOX_ODF_SLIDES;
}

/* CBZ: the image viewer flips the ZIP's image members as pages. The page is
   viewer state, so Load/LoadWorker read it and the worker reports the total
   back (single writer per load; an aligned int cannot tear). */
static BOOL IsCbzPath(const WCHAR* path)
{
    const WCHAR* e = PathFindExtensionW(path);
    return e && !_wcsicmp(e, L".cbz");
}
static int g_cbzPage = 0;
static int g_cbzCount = 0;

/* worker thread: owns nothing of the LoadResult, which the UI may have freed */
static void PostSlowThumb(const WCHAR* path, LONG gen, int mode)
{
    if (gen != LoadGeneration()) return; /* already moved on: don't start the provider */
    Gdiplus::Bitmap* bmp = nullptr;
    if (!LoadShellThumbnail(path, &bmp, mode == UP_CARD ? 256 : 1280, TRUE)) return;
    ThumbUp* u = (ThumbUp*)HeapAlloc(GetProcessHeap(), 0, sizeof(ThumbUp));
    HWND viewer = g_hwndViewer;
    if (u) *u = { gen, mode, bmp };
    if (!u || !viewer || gen != LoadGeneration() ||
        !PostMessageW(viewer, WM_THUMB_READY, 0, (LPARAM)u)) {
        delete bmp;
        if (u) HeapFree(GetProcessHeap(), 0, u);
    }
}

static DWORD WINAPI LoadWorker(LPVOID param)
{
    LoadResult* r = (LoadResult*)param;
    /* COM required for WIC / IShellItemImageFactory */
    HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    r->bmp = nullptr;
    r->preDib = nullptr;
    r->preW = r->preH = 0;
    r->txt = nullptr;
    r->txtN = 0;
    r->fmt[0] = 0;
    r->sheet = nullptr;
    r->rtf = nullptr;
    r->lnOff = nullptr; r->lnState = nullptr; r->lnN = 0; r->lnCap = 0;

    Kind want = r->kind;
    int upgrade = UP_NONE;
    if (want == K_PDF && SUCCEEDED(co)) { /* WinRT: multithreaded apartment */
        CoUninitialize();
        co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    }
    if (r->gen != LoadGeneration()) {
        /* superseded while queued (held arrow key): skip every file access */
    } else {
        if (!r->meta.valid) GetFileMeta(r->path, &r->meta);
        /* unknown or missing extension: if the first 4 KB look like text, show
           it as text. Cloud-only files are left alone (no forced download). */
        BOOL plain = FALSE;
        if (want == K_FALLBACK && !IsPePath(r->path) && r->meta.valid && r->meta.size
            && !(r->meta.attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_OFFLINE | 0x00400000u /* RECALL_ON_DATA_ACCESS */)))
            plain = HeadLooksText(r->path);
        /* EXE/DLL/SCR: header fields for the details card (icon + basic
           properties stay; these lines go below them) */
        if (want == K_FALLBACK && IsPePath(r->path))
            LoadPeCard(r->path, &r->pe, r->fmt, _countof(r->fmt));
        if (want == K_FONT) {
            if (LoadPrivateFont(r->path, r->fontFamily, _countof(r->fontFamily))) {
                r->fontAdded = TRUE;
                r->kind = K_FONT;
                const WCHAR* ext = PathFindExtensionW(r->path);
                const WCHAR* type = ext && !_wcsicmp(ext, L".otf") ? L"OpenType" :
                                    ext && !_wcsicmp(ext, L".ttc") ? L"TrueType Collection" : L"TrueType";
                swprintf_s(r->fmt, L"%s font", type);
            } else {
                r->kind = K_FALLBACK;
            }
        } else if (want == K_TEXT) {
            const OoxKind structuredKind = OoxKindForPath(r->path);
            /* PPT/PPTX show every slide in the document view; ODP only has this */
            const BOOL presentation = !DocKindForPath(r->path) &&
                (structuredKind == OOX_SLIDES || structuredKind == OOX_PPT ||
                                      structuredKind == OOX_ODF_SLIDES);
            /* PowerPoint/Impress: shared quick path (cache → package → own
               decoder). The slow Shell provider runs only later as an upgrade
               job so the UI never waits for Office/Impress. */
            BOOL presentationImage = FALSE, deckPending = FALSE;
            if (presentation) {
                presentationImage = LoadQuickThumbnail(r->path, &r->bmp, 1280);
                deckPending = !presentationImage; /* provider: after the text */
            }
            /* no guard here: TXT/DOC/sheet/PPTX all flow through this chain —
               a dangling `if (!presentation && (Doc||Sheet))` in the uploaded
               1.50 tree gated the whole chain and sent TXT/INI/CPP (and PPTX)
               to the fallback card */
            if (presentation && presentationImage) {
                r->kind = K_IMAGE;
            } else if (IsSheetPath(r->path)) {
                r->sheet = new (std::nothrow) OoxSheet();
                if (r->sheet && LoadSheetFile(r->path, r->sheet)) {
                    /* Grid ready — the Excel-look painter needs no text layout. */
                    const int si = 0;
                    const int rows = r->sheet->Rows(si);
                    const int cols = rows ? r->sheet->Cols(si, 0) : 0;
                    const int sheets = (int)r->sheet->names.size();
                    if (sheets > 1)
                        swprintf_s(r->fmt, L"%d × %d · %d sheets", cols, rows, sheets);
                    else
                        swprintf_s(r->fmt, L"%d × %d", cols, rows);
                } else {
                    delete r->sheet;
                    r->sheet = nullptr;
                    /* JSON Lines may contain invalid rows, which are preserved
                       in $raw. Ordinary pretty-printed JSON falls back to text. */
                    const WCHAR* ext = PathFindExtensionW(r->path);
                    if (ext && !_wcsicmp(ext, L".json") &&
                        LoadTextFile(r->path, &r->txt, &r->txtN, r->fmt, _countof(r->fmt))) {
                        r->kind = K_TEXT;
                        TextPrecomputeLines(r->txt, r->txtN, r->path,
                                            &r->lnOff, &r->lnState, &r->lnN, &r->lnCap);
                    } else if (structuredKind == OOX_XLS &&
                               LoadQuickThumbnail(r->path, &r->bmp, 1280)) {
                        /* Uncommon BIFF: show a visual thumbnail rather than a
                           blank fallback (still off the UI thread). */
                        r->kind = K_IMAGE;
                    } else { /* encrypted / damaged: the handler can still try */
                        r->kind = HasPreviewHandler(r->path) ? K_HANDLER : K_FALLBACK;
                    }
                }
            } else if (LoadDocRtf(r->path, &r->rtf, &r->rtfN, &r->pageTw, &r->marTw, r->fmt, _countof(r->fmt))) {
                r->kind = K_DOC;
            } else if (LoadTextFile(r->path, &r->txt, &r->txtN, r->fmt, _countof(r->fmt))) {
                /* Heavy O(n) line scan off the UI thread — first paint stays smooth. */
                TextPrecomputeLines(r->txt, r->txtN, r->path,
                                    &r->lnOff, &r->lnState, &r->lnN, &r->lnCap);
                if (deckPending) upgrade = UP_DECK;
            } else if (deckPending && LoadQuickThumbnail(r->path, &r->bmp, 1280)) {
                r->kind = K_IMAGE; /* no text to show first: just wait */
            } else if (structuredKind == OOX_DOC &&
                       LoadQuickThumbnail(r->path, &r->bmp, 1280)) {
                /* Word 6/95, protected or damaged DOC: visual thumbnail when
                   the native reader cannot parse it. */
                r->kind = K_IMAGE;
            } else /* encrypted / unusual package: the handler can still try */
                r->kind = HasPreviewHandler(r->path) ? K_HANDLER : K_FALLBACK;
        } else if (want == K_PDF) {
            r->pdf = PdfOpen(r->path, r->pdfW);
            if (r->pdf) /* tooltip: page count (+ where content starts) */
            {
                const UINT startPg = PdfStartPage(r->pdf);
                if (startPg > 0)
                    swprintf_s(r->fmt, L"%s: %u \x2022 content from page %u",
                               Tr(L"Pages"), PdfPageCount(r->pdf), startPg + 1);
                else
                    swprintf_s(r->fmt, L"%s: %u", Tr(L"Pages"), PdfPageCount(r->pdf));
            }
            else /* password or damaged */
                r->kind = HasPreviewHandler(r->path) ? K_HANDLER : K_FALLBACK;
        } else if (want == K_IMAGE) {
            /* EXIF only for our own raw decode — shell thumbnails come pre-rotated */
            const WCHAR* ie = PathFindExtensionW(r->path);
            const BOOL icon = !_wcsicmp(ie, L".ico") || !_wcsicmp(ie, L".cur"); /* quick in Shell */
            const BOOL cbz = IsCbzPath(r->path);
            int cbzCount = 0;
            int orient = 0;
            const int edge = ImageDecodeEdge();
            if (icon ? LoadImageFile(r->path, &r->bmp, edge, &orient)
                     : cbz ? LoadCbzPage(r->path, g_cbzPage, &r->bmp, edge, &cbzCount)
                     : LoadImageFileNoShell(r->path, &r->bmp, edge, &orient)) {
                ApplyExifOrientation(orient, r->bmp);
                if (r->bmp) { /* tooltip: dimensions + colour depth (+ page) */
                    swprintf_s(r->fmt, L"%s: %lu \u00D7 %lu \u00B7 %u bpp",
                               Tr(L"Dimensions"),
                               (unsigned long)r->bmp->GetWidth(),
                               (unsigned long)r->bmp->GetHeight(),
                               (unsigned)((r->bmp->GetPixelFormat() >> 8) & 0xFF));
                    if (cbz && cbzCount > 1) {
                        const size_t len = wcslen(r->fmt);
                        if (len < _countof(r->fmt)) /* swprintf_s rejects a zero size */
                            swprintf_s(r->fmt + len, _countof(r->fmt) - len, L" \u00B7 %s %d / %d",
                                       Tr(L"Pages"), g_cbzPage + 1, cbzCount);
                    }
                }
                if (cbz) g_cbzCount = cbzCount;
            }
            else if (!LoadQuickThumbnail(r->path, &r->bmp, 1280)) {
                r->kind = K_FALLBACK; /* details card now, picture when ready */
                upgrade = UP_IMAGE;
            }
            ToPargb(&r->bmp);
            /* Pre-scale to the on-screen size on this worker: the first paint
               becomes one AlphaBlend instead of a UI-thread resample. The
               paint's own formula is mirrored (size * zoom); a resize or zoom
               meanwhile simply mismatches and falls back to the old path. */
            if (r->bmp && g_hwndViewer)
                PreScale(r->bmp, r->fitW, r->fitH, MaxVal(0.4, MinVal(4.0, g_zoom)),
                         &r->preDib, &r->preW, &r->preH);
        } else if (plain && LoadTextFile(r->path, &r->txt, &r->txtN, r->fmt, _countof(r->fmt))) {
            r->kind = K_TEXT;
            TextPrecomputeLines(r->txt, r->txtN, r->path,
                                &r->lnOff, &r->lnState, &r->lnN, &r->lnCap);
        } else if (!r->forceCard &&
                   (want == K_HANDLER ||
                    (want == K_FALLBACK && HasPreviewHandler(r->path)))) {
            /* F4 / DetectKind / FALLBACK with a provider. forceCard (QueueCard
               after a failed DoPreview) must stay on the details card — else
               FAIL→card→HANDLER→FAIL flickers forever. */
            r->kind = K_HANDLER;
            if (!LoadQuickThumbnail(r->path, &r->bmp, 256))
                upgrade = UP_CARD;
        } else if (want == K_FALLBACK && r->meta.valid && r->meta.size
                   && !IsPePath(r->path) /* PE files use the details card */
                   && !(r->meta.attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_OFFLINE | 0x00400000u))
                   && !plain /* same sniff the worker already ran: no second
                                open + 4 KB read before every hex dump */
                   && LoadHexDump(r->path, &r->txt, &r->txtN, r->fmt, _countof(r->fmt))) {
            /* opaque binary without a reader or handler: offset/hex/ASCII of
               the first 8 KiB beats an empty "no preview available" card */
            r->kind = K_TEXT;
            TextPrecomputeLines(r->txt, r->txtN, r->path,
                                &r->lnOff, &r->lnState, &r->lnN, &r->lnCap);
        } else if (want != K_HANDLER) {
            /* generic card: real thumbnail if there is one, plus the details */
            r->kind = K_FALLBACK;
            if (!LoadQuickThumbnail(r->path, &r->bmp, 256))
                upgrade = UP_CARD;
        }
    }
    if (r->gen == LoadGeneration() && (r->kind == K_FALLBACK ||
        (r->kind == K_HANDLER && !r->bmp))) {
        ReadFileVersionInfo(r->path, &r->vinfo);
        ReadFileDetails(r->path, &r->det, &r->meta);
        /* Title/tooltip facts from shell properties when the decoder left fmt empty:
           Duration (audio/video), Dimensions (images via provider), Pages. */
        if (!r->fmt[0] && r->det.n) {
            for (int i = 0; i < r->det.n; ++i) {
                const WCHAR* k = r->det.prop[i].key;
                if (!k) continue;
                if (!wcscmp(k, L"Duration") || !wcscmp(k, L"Dimensions") ||
                    !wcscmp(k, L"Pages")) {
                    swprintf_s(r->fmt, L"%s: %s", Tr(k), r->det.prop[i].val);
                    break;
                }
            }
        }
    }

    /* copy before posting: r belongs to the UI thread afterwards */
    const LONG gen = r->gen;
    WCHAR* slowPath = upgrade != UP_NONE ? _wcsdup(r->path) : nullptr;
    HWND viewer = g_hwndViewer;
    g_inFlight = r; /* consumed by ApplyLoadResult, or drained at teardown */
    if (viewer && PostMessageW(viewer, WM_CONTENT_READY, 0, (LPARAM)r)) {
        /* ownership of the result passes to the UI thread */
        if (slowPath) PostSlowThumb(slowPath, gen, upgrade);
    } else {
        g_inFlight = nullptr;
        FreeLoadResult(r);
    }
    free(slowPath);
    if (SUCCEEDED(co)) CoUninitialize();
    return 0;
}

/* Details card only — never re-enters the IPreviewHandler path. */
static void QueueCard(const WCHAR* path)
{
    LoadResult* r = (LoadResult*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(LoadResult));
    if (!r) return;
    r->gen = LoadGeneration();
    r->kind = K_FALLBACK;
    r->forceCard = TRUE;
    wcsncpy_s(r->path, path, _TRUNCATE);
    g_loading = TRUE;
    g_cardNow = TRUE;
    g_wantHandler = FALSE;
    if (!QueueViewerWorker(LoadWorker, r)) {
        FreeLoadResult(r);
        g_loading = FALSE;
        g_kind = K_FALLBACK;
        ContentLoaded(g_hwndViewer);
    }
}

/* ---------- Peekie prefetch: pre-decode the next image ---------- */

static DWORD WINAPI PrefetchWorker(LPVOID param)
{
    PfJob* j = (PfJob*)param;
    Kind want = j->gen == LoadGeneration() ? DetectKind(j->path) : K_NONE;
    HRESULT co = CoInitializeEx(nullptr, want == K_PDF ? COINIT_MULTITHREADED
                                         : COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    if (j->gen == LoadGeneration()) {
        if (want == K_PDF) {
            WIN32_FILE_ATTRIBUTE_DATA fa;
            WCHAR lp[LONG_PATH];
            /* small ones only: a neighbour must not cost hundreds of MB */
            if (ToLongPath(j->path, lp, LONG_PATH) &&
                GetFileAttributesExW(lp, GetFileExInfoStandard, &fa) && !fa.nFileSizeHigh &&
                fa.nFileSizeLow <= (16u << 20))
                j->pdf = PdfOpen(j->path, j->pdfW);
        } else if (want == K_IMAGE) {
            if (LoadImageFile(j->path, &j->bmp, ImageDecodeEdge(), &j->exifOrient) && j->bmp) { /* same size as a direct load */
                ApplyExifOrientation(j->exifOrient, j->bmp);
                ToPargb(&j->bmp);
                j->kind = K_IMAGE;
                PreScale(j->bmp, j->fitW, j->fitH, 1.0, &j->dib, &j->dibW, &j->dibH);
            } else {
                j->kind = K_NONE;
            }
        } else if (want == K_TEXT && !IsSheetPath(j->path) && !DocKindForPath(j->path) &&
                   !IsDeckPath(j->path)) {
            /* perceived speed: next code/text file paints instantly */
            if (LoadTextFile(j->path, &j->txt, &j->txtN) && j->txtN <= (1u << 20)) {
                j->kind = K_TEXT;
            } else {
                if (j->txt) HeapFree(GetProcessHeap(), 0, j->txt);
                j->txt = nullptr; j->txtN = 0; j->kind = K_NONE;
            }
        }
    }

    /* Always prime the shared thumbnail path for the neighbour so the next
       Space / arrow paints a real image immediately (viewer + hover LRU). */
    WCHAR* warm = nullptr;
    if (j->gen == LoadGeneration()) {
        const DWORD attr = GetFileAttributesW(j->path);
        const DWORD cloud = FILE_ATTRIBUTE_OFFLINE | 0x00400000u /* RECALL_ON_DATA_ACCESS */;
        if (attr != INVALID_FILE_ATTRIBUTES && !(attr & (cloud | FILE_ATTRIBUTE_DIRECTORY))) {
            if (!j->bmp && !j->txt && !j->pdf && DetectKind(j->path) == K_TEXT &&
                DocKindForPath(j->path)) {
                char* rtf = nullptr; size_t n = 0; int pageTw = 0, marTw = 0;
                if (LoadDocRtf(j->path, &rtf, &n, &pageTw, &marTw, nullptr, 0) && rtf)
                    HeapFree(GetProcessHeap(), 0, rtf);
            }
            /* Even when the full image/text/pdf was prefetched, still warm the
               quick thumbnail so hover and the first placeholder stay free. */
            if (!j->bmp) warm = _wcsdup(j->path);
        }
    }

    HWND viewer = g_hwndViewer;
    g_pfInFlight = j;
    if (!(viewer && (j->bmp || j->txt || j->pdf) &&
          PostMessageW(viewer, WM_PREFETCH_READY, 0, (LPARAM)j))) {
        g_pfInFlight = nullptr;
        PdfClose(j->pdf);
        if (j->dib) DeleteObject(j->dib);
        delete j->bmp;
        if (j->txt) HeapFree(GetProcessHeap(), 0, j->txt);
        HeapFree(GetProcessHeap(), 0, j);
    }
    InterlockedExchange(&g_pfBusy, 0);
    if (warm) { /* one at a time, so a hung provider can't pile up threads */
        static volatile LONG warming = 0;
        if (InterlockedCompareExchange(&warming, 1, 0) == 0) {
            Gdiplus::Bitmap* bmp = nullptr;
            /* Shared path: cache → package → own decoder; fills Shell LRU when
               a full provider result is needed later. */
            if (!LoadQuickThumbnail(warm, &bmp, 320))
                LoadShellThumbnail(warm, &bmp, 320, TRUE);
            delete bmp;
            InterlockedExchange(&warming, 0);
        }
        free(warm);
    }
    if (SUCCEEDED(co)) CoUninitialize();
    return 0;
}

static void KickPrefetch()
{
    if (g_kind == K_NONE || g_nFiles < 2 || g_idx < 0) return;
    if (InterlockedCompareExchange(&g_pfBusy, 1, 0) != 0) return;

    int ni = (g_idx + g_navDir + g_nFiles) % g_nFiles;
    WCHAR full[LONG_PATH];
    FileAt(ni, full, LONG_PATH);
    /* folders list instantly from the directory — nothing to prefetch */
    const DWORD attr = GetFileAttributesW(full);
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        InterlockedExchange(&g_pfBusy, 0);
        return;
    }
    if ((g_pfBmp || g_pfTxt || g_pfPdf) && !_wcsicmp(g_pfPath, full)) {
        InterlockedExchange(&g_pfBusy, 0);
        return; /* already cached */
    }

    PfJob* j = (PfJob*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(PfJob));
    if (!j) { InterlockedExchange(&g_pfBusy, 0); return; }
    j->gen = LoadGeneration();
    ImageFitBox(&j->fitW, &j->fitH);
    {
        RECT cr = ContentRect(g_hwndViewer);
        j->pdfW = PdfPageWidth(cr, g_dpi);
    }
    wcsncpy_s(j->path, full, _TRUNCATE);
    if (!QueueViewerWorker(PrefetchWorker, j)) {
        HeapFree(GetProcessHeap(), 0, j);
        InterlockedExchange(&g_pfBusy, 0);
    }
}

/* ---------- GIF frames (QuickPeek yunhuaCN) ---------- */

static void SetupAnim(HWND hwnd)
{
    g_animN = g_animI = 0;
    if (g_animDelays) { HeapFree(GetProcessHeap(), 0, g_animDelays); g_animDelays = nullptr; }
    if (g_kind != K_IMAGE || !g_bmp || !hwnd) return;

    const WCHAR* e = PathFindExtensionW(g_path);
    if (!e || _wcsicmp(e, L".gif")) return;

    GUID dim = Gdiplus::FrameDimensionTime;
    UINT n = g_bmp->GetFrameCount(&dim);
    /* Keep pathological animated files from allocating huge delay tables or
       spending unbounded time in the timer path. Show their first frame. */
    if (n <= 1 || n > 4096 || (size_t)n > SIZE_MAX / sizeof(UINT)) return;

    UINT* delays = (UINT*)HeapAlloc(GetProcessHeap(), 0, (size_t)n * sizeof(UINT));
    if (!delays) return;
    for (UINT i = 0; i < n; ++i) delays[i] = 10; /* 100 ms fallback */

    const size_t valuesBytes = (size_t)n * sizeof(LONG);
    const UINT sz = g_bmp->GetPropertyItemSize(PropertyTagFrameDelay);
    if (sz >= sizeof(Gdiplus::PropertyItem) &&
        (size_t)sz >= sizeof(Gdiplus::PropertyItem) + valuesBytes) {
        Gdiplus::PropertyItem* pi = (Gdiplus::PropertyItem*)HeapAlloc(GetProcessHeap(), 0, sz);
        if (pi && g_bmp->GetPropertyItem(PropertyTagFrameDelay, sz, pi) == Gdiplus::Ok &&
            pi->value && (size_t)pi->length >= valuesBytes) {
            for (UINT i = 0; i < n; ++i) {
                LONG cs = 0;
                memcpy(&cs, (const BYTE*)pi->value + (size_t)i * sizeof(LONG), sizeof(cs));
                if (cs < 2) cs = 2;
                if (cs > 200) cs = 200;
                delays[i] = (UINT)cs;
            }
        }
        if (pi) HeapFree(GetProcessHeap(), 0, pi);
    }

    g_animDelays = delays;
    g_animN = n;
    g_animI = 0;
    SetTimer(hwnd, IDT_ANIM, delays[0] * 10, nullptr);
}

/* ---------- text measurement (scroll clamp) ---------- */

static void TextInvalidateLayout()
{
    /* Keep line offsets/state — only the row map depends on wrap width.
       Full rebuild is reserved for TextFreeLayoutPool / new content. */
    g_rowsTotal = 0;
    g_layoutDirty = TRUE;
    RichCacheClear(); /* rows moved: cached widths belong to the old layout */
}

static void TextFreeLayoutPool()
{
    g_richRows.clear();
    HeapFree(GetProcessHeap(), 0, g_lnOff); g_lnOff = nullptr;
    HeapFree(GetProcessHeap(), 0, g_lnState); g_lnState = nullptr;
    HeapFree(GetProcessHeap(), 0, g_lnRow); g_lnRow = nullptr;
    HeapFree(GetProcessHeap(), 0, g_lnRowState); g_lnRowState = nullptr;
    g_lnRowCap = 0;
    g_lnCap = 0; g_lnN = 0; g_rowsTotal = 0;
    g_layoutReady = FALSE;
}

/* One pass over the text: logical lines, per-line tokenizer state, visual
   rows for the monospace hard-wrap. Paint then touches only visible rows. */
static void TextBuildLayout(HWND hwnd)
{
    g_rowsTotal = 0; g_txtH = 0;
    if (SheetMode()) {
        /* spreadsheet metrics: column widths from the longest cell per column */
        if (!g_colW)
            g_colW = (int*)HeapAlloc(GetProcessHeap(), 0, 16 * 60 * sizeof(int));
        if (!g_colW) { g_layoutDirty = FALSE; return; }
        EnsurePaintGdi();
        HDC dc = GetDC(hwnd);
        HFONT of = (HFONT)SelectObject(dc, g_fontCell);
        TEXTMETRICW tm;
        GetTextMetricsW(dc, &tm);
        g_shRowH = MaxVal(1, tm.tmHeight) + MulDiv(3, g_dpi, 96); /* Excel rows are tight (20 px) */
        g_shHeadH = g_shRowH;
        g_shTextH = tm.tmHeight;
        g_shTabH = MulDiv(26, g_dpi, 96);
        const int capW = MulDiv(240, g_dpi, 96), pad = MulDiv(6, g_dpi, 96);
        const int defW = MulDiv(64, g_dpi, 96); /* Excel default column width */
        int maxRows = 2;
        for (int si = 0; si < (int)g_sheet->names.size(); ++si) maxRows = MaxVal(maxRows, g_sheet->Rows(si) + 1);
        WCHAR num[16];
        swprintf(num, 16, L"%d", maxRows);
        SIZE ns;
        GetTextExtentPoint32W(dc, num, (int)wcslen(num), &ns);
        g_shGutW = MaxVal(MulDiv(30, g_dpi, 96), ns.cx + pad * 2);
        const size_t sheets = MinVal<size_t>(g_sheet->names.size(), 16);
        for (size_t si = 0; si < sheets; ++si) {
            const int rows = g_sheet->Rows((int)si);
            g_colN[si] = MinVal(g_sheet->sheetCols[si], 60);
            /* one cache-friendly pass keeps the widest cell of every column */
            size_t best[60] = {};
            const WCHAR* bestS[60] = {};
            for (int r = 0; r < rows; ++r)
                for (int c = 0; c < g_sheet->Cols((int)si, r) && c < 60; ++c)
                    if ((size_t)g_sheet->Len((int)si, r, c) > best[c]) { best[c] = g_sheet->Len((int)si, r, c); bestS[c] = g_sheet->Cell((int)si, r, c); }
            int total = 0;
            for (int c = 0; c < g_colN[si]; ++c) {
                const WCHAR* bestS2 = bestS[c];
                const size_t bestLen = best[c];
                int w;
                if (!bestS2)
                    w = defW; /* empty columns keep the Excel default width */
                else {
                    WCHAR samp[41];
                    const int len = (int)MinVal<size_t>(bestLen, 40);
                    memcpy(samp, bestS2, (size_t)len * sizeof(WCHAR));
                    samp[len] = 0;
                    SIZE cs;
                    GetTextExtentPoint32W(dc, samp, len, &cs);
                    w = MinVal(cs.cx + pad * 2, capW);
                }
                w = MaxVal(w, MulDiv(30, g_dpi, 96));
                g_colW[si * 60 + c] = w;
                total += w;
            }
            g_colWs[si] = total;
            /* When row 0 is frozen field names, it must not also occupy a
               scrollable body slot — that left a blank band under the header
               (visible on SQLite/CSV with firstRowNames). */
            const int dataRows = (g_sheet->firstRowNames && rows > 0) ? rows - 1 : rows;
            g_gridH[si] = MaxVal(0, dataRows) * g_shRowH
                + (g_sheet->trunc.size() > si && g_sheet->trunc[si] ? g_shRowH : 0);
        }
        SelectObject(dc, of);
        ReleaseDC(hwnd, dc);
        g_layoutDirty = FALSE;
        SheetBuildPrefix();
        ClampScrolls(hwnd);
        return;
    }
    if (WordLike(g_path) && g_txt && g_txtN) {
        /* rich layout: proportional word wrap with per-kind row heights.
           Tokens (words / space runs) are measured on the kind ladder once,
           then greedily packed into visual rows. */
        EnsurePaintGdi();
        HDC dc = GetDC(hwnd);
        HFONT of = (HFONT)SelectObject(dc, g_fontDoc);
        TEXTMETRICW tm;
        GetTextMetricsW(dc, &tm);
        const int pad = MulDiv(12, g_dpi, 96);
        RECT cr = ContentRect(hwnd);
        const int wrapW = MaxVal(64, (cr.right - cr.left) - pad * 2);
        const int rowH = MaxVal(1, tm.tmHeight) + MulDiv(4, g_dpi, 96);
        const int h1H = MaxVal(1, tm.tmHeight) + MulDiv(12, g_dpi, 96);
        const int h2H = MaxVal(1, tm.tmHeight) + MulDiv(9, g_dpi, 96);
        g_richRows.clear();
        g_richRows.reserve(g_lnN + 16);
        struct Tok { int start, len, w; bool space; };
        std::vector<Tok> toks; /* reused across lines: one capacity, no churn */
        int y = 0;
        for (int li = 0; li < g_lnN; ++li) {
            int off = g_lnOff[li];
            int end = (li + 1 < g_lnN) ? g_lnOff[li + 1] - 1 : (int)g_txtN;
            if (end > off && g_txt[end - 1] == L'\r') --end;
            const int len = end - off;
            const BYTE kind = (len && g_txt[off] == L'\x11') ? 1
                            : (len && g_txt[off] == L'\x12') ? 2 : 0;
            int plain = 0;
            for (int k = 0; k < len; ++k) if (!StyledMark(g_txt[off + k])) ++plain;
            if (!plain) { /* blank line: a quiet paragraph gap */
                const int h = MulDiv(10, g_dpi, 96);
                g_richRows.push_back({ off, len, y, h, 0u, 0, (BYTE)0 });
                y += h;
                continue;
            }
            const int lineH = kind == 1 ? h1H : kind == 2 ? h2H : rowH;
            toks.clear();
            UINT f = 0;
            int color = 0;
            for (int i2 = off; i2 < end; ) {
                if (StyledMark(g_txt[i2])) { StyledApply(g_txt[i2], f, color); ++i2; continue; }
                const bool sp = g_txt[i2] == L' ';
                const int a = i2;
                while (i2 < end && !StyledMark(g_txt[i2]) && ((g_txt[i2] == L' ') == sp)) ++i2;
                toks.push_back({ a, i2 - a,
                                 RichMeasure(dc, g_txt, kind, f, color, a, i2 - a), sp });
            }
            int rowStart = -1, rowW = 0, lastEnd = -1, rowC = 0;
            UINT rowF = 0;
            const auto flushRow = [&](int upto) {
                /* rowF/rowC were captured when the row OPENED (state at its
                   first char) — the painter restarts from exactly that */
                g_richRows.push_back({ rowStart, upto - rowStart, y, lineH, rowF, rowC, kind });
                y += lineH;
                rowStart = -1;
                rowW = 0;
            };
            for (const Tok& t : toks) {
                if (!t.space && rowStart >= 0 && rowW + t.w > wrapW && lastEnd > rowStart)
                    flushRow(lastEnd);                 /* word wrap */
                if (!t.space && t.w > wrapW) {         /* long word: char split */
                    UINT pf = 0;
                    int pc = 0;
                    for (int k = off; k < t.start; ++k) /* style at the word */
                        if (StyledMark(g_txt[k])) StyledApply(g_txt[k], pf, pc);
                    for (int k = t.start; k < t.start + t.len; ++k) {
                        if (StyledMark(g_txt[k])) { StyledApply(g_txt[k], pf, pc); continue; }
                        const int cw = RichMeasure(dc, g_txt, kind, pf, pc, k, 1);
                        if (rowStart < 0) { rowStart = k; rowW = 0; rowF = pf; rowC = pc; }
                        if (rowW + cw > wrapW && k > rowStart) {
                            g_richRows.push_back({ rowStart, k - rowStart, y, lineH, rowF, rowC, kind });
                            y += lineH;
                            rowStart = k;
                            rowW = 0;
                            rowF = pf;
                            rowC = pc;
                        }
                        rowW += cw;
                    }
                    lastEnd = t.start + t.len;
                    continue;
                }
                if (rowStart < 0) { rowStart = t.start; lastEnd = rowStart; rowF = f; rowC = color; }
                if (!t.space) lastEnd = t.start + t.len;
                rowW += t.w;
            }
            if (rowStart < 0) rowStart = off;
            g_richRows.push_back({ rowStart, end - rowStart, y, lineH, f, color, kind });
            y += lineH;
            if (kind) g_richRows.back().h += MulDiv(8, g_dpi, 96); /* heading spacing */
        }
        SelectObject(dc, of);
        ReleaseDC(hwnd, dc);
        g_txtH = y;
        g_cpl = 1;            /* rich rows wrap themselves: no horizontal scroll */
        g_layoutW = cr.right - cr.left; /* height-only WM_SIZE must not rebuild this */
        g_layoutDirty = FALSE;
        ClampScrolls(hwnd);
        return;
    }
    if (g_kind != K_TEXT || !g_txt || !g_txtN) {
        g_layoutDirty = FALSE; g_layoutReady = FALSE; return;
    }

    EnsurePaintGdi();
    HDC dc = GetDC(hwnd);
    HFONT of = (HFONT)SelectObject(dc, g_fontText);
    TEXTMETRICW tm;
    GetTextMetricsW(dc, &tm);
    SIZE sz;
    GetTextExtentPoint32W(dc, L"X", 1, &sz);
    SelectObject(dc, of);
    ReleaseDC(hwnd, dc);
    g_charW = MaxVal(1, sz.cx);
    g_lineH = MaxVal(1, tm.tmHeight + tm.tmExternalLeading);

    RECT cr = ContentRect(hwnd);
    g_layoutW = cr.right - cr.left;
    g_cpl = (g_wrap && !IsSheetPath(g_path)) ? MaxVal(8, (g_layoutW - 20) / g_charW) : 0;
    g_code = CodeLangForPath(g_path);

    /* Line table usually arrives precomputed from the worker — only rebuild
       when wrap/resize forced a full invalidate (pooled buffers). */
    if (!g_layoutReady || !g_lnOff || g_lnN <= 0) {
        int* off = g_lnOff;
        BYTE* stt = g_lnState;
        int n = 0, cap = g_lnCap;
        if (!TextScanLines(g_code, g_txt, g_txtN, &off, &stt, &n, &cap)) {
            /* keep whatever buffer came back pooled for the next attempt */
            g_lnOff = off; g_lnState = stt; g_lnCap = cap;
            g_lnN = 0;
            g_layoutDirty = FALSE;
            return;
        }
        g_lnOff = off; g_lnState = stt; g_lnN = n; g_lnCap = cap;
        g_layoutReady = TRUE;
    }

    /* Row map depends on wrap width — always cheap O(lines). */
    int n = g_lnN;
    if (n <= 0 || (size_t)n > SIZE_MAX / sizeof(int)) {
        g_layoutDirty = FALSE;
        return;
    }
    if (n > g_lnRowCap) {
        int newCap = g_lnRowCap ? g_lnRowCap : 1024;
        while (newCap < n && newCap <= INT_MAX / 2) newCap *= 2;
        if (newCap < n) newCap = n;
        int* row = g_lnRow
            ? (int*)HeapReAlloc(GetProcessHeap(), 0, g_lnRow, (size_t)newCap * sizeof(int))
            : (int*)HeapAlloc(GetProcessHeap(), 0, (size_t)newCap * sizeof(int));
        if (!row) { g_layoutDirty = FALSE; return; }
        g_lnRow = row;
        BYTE* rs = g_lnRowState
            ? (BYTE*)HeapReAlloc(GetProcessHeap(), 0, g_lnRowState, (size_t)newCap)
            : (BYTE*)HeapAlloc(GetProcessHeap(), 0, (size_t)newCap);
        if (!rs) { g_layoutDirty = FALSE; return; }
        g_lnRowState = rs;
        g_lnRowCap = newCap;
    }
    int* row = g_lnRow;
    BYTE* rowState = g_lnRowState;
    const BOOL carries = g_cpl && CodeCarriesState(g_code);
    int rows = 0;
    for (int i = 0; i < n && rowState; ++i) {
        int end = (i + 1 < n) ? g_lnOff[i + 1] - 1 : (int)g_txtN;
        if (end > g_lnOff[i] && g_txt[end - 1] == L'\r') --end; /* ignore CR */
        int len = end - g_lnOff[i];
        row[i] = rows;
        const int nRows = g_cpl ? MaxVal(1, (len + g_cpl - 1) / g_cpl) : 1;
        /* wrapped rows need the state at their own start, or continuation rows
           of a string / block comment paint in code colour */
        if (!carries) {
            for (int k = 0; k < nRows; ++k) rowState[rows + k] = g_lnState[i];
        } else {
            BYTE st = g_lnState[i];
            const WCHAR* base = g_txt + g_lnOff[i];
            for (int k = 0; k < nRows; ++k) {
                rowState[rows + k] = st;
                const int cl = MinVal(g_cpl, len - k * g_cpl);
                if (cl > 0) st = CodeStateAfterLine(g_code, base + (size_t)k * g_cpl, cl, st);
            }
        }
        rows += nRows;
    }
    g_rowsTotal = rows;
    g_txtH = rows * g_lineH;
    g_layoutDirty = FALSE;
}

/* prefix x of the active sheet's columns (rebuilt on tab switch) */
static void SheetBuildPrefix()
{
    int x = 0;
    const int n = g_sheetIdx >= 0 && g_sheetIdx < 16 ? g_colN[g_sheetIdx] : 0;
    for (int c = 0; c < n && c < 60; ++c) {
        g_colX[c] = x;
        x += g_colW[g_sheetIdx * 60 + c];
    }
    g_colX[n < 60 ? n : 60] = x;
}

/* column index at a content-relative x */
static int SheetColAt(int x)
{
    const int n = MinVal(g_colN[g_sheetIdx], 60);
    int lo = 0, hi = n - 1, c = 0;
    while (lo <= hi) {
        const int mid = lo + ((hi - lo) >> 1);
        if (g_colX[mid] <= x) { c = mid; lo = mid + 1; }
        else hi = mid - 1;
    }
    return c;
}

/* Ctrl+F matches are appended in cell order, and each sheet owns one
   contiguous run of cells — two binary searches over the match offsets bound
   it (cellOff is ascending, sheetCellStart delimits the sheets) */
static void SheetMatchRun(int sheet, int* first, int* last)
{
    const std::vector<int>& sc = g_sheet->sheetCellStart;
    if (sc.empty()) { *first = *last = 0; return; }
    const int startOff = g_sheet->cellOff[sc[MinVal(sheet, (int)sc.size() - 1)]];
    const int endOff = sheet + 1 < (int)sc.size() ? g_sheet->cellOff[sc[sheet + 1]] : 0x7FFFFFFF;
    int lo = 0, hi = g_findCount;
    while (lo < hi) { const int mid = lo + ((hi - lo) >> 1); if (g_findOff[mid] < startOff) lo = mid + 1; else hi = mid; }
    *first = lo;
    hi = g_findCount;
    while (lo < hi) { const int mid = lo + ((hi - lo) >> 1); if (g_findOff[mid] < endOff) lo = mid + 1; else hi = mid; }
    *last = lo;
}

/* cell that owns a Ctrl+F offset: binary search the offset, then walk the
   per-row cell counts to its sheet/row/col */
static BOOL SheetCellAtOff(int off, int& sheet, int& row, int& col)
{
    const std::vector<int>& vo = g_sheet->cellOff;
    int lo = 0, hi = (int)vo.size() - 1, idx = -1;
    while (lo <= hi) {
        const int mid = lo + ((hi - lo) >> 1);
        if (vo[mid] <= off) { idx = mid; lo = mid + 1; }
        else hi = mid - 1;
    }
    if (idx < 0) return FALSE;
    int s2 = (int)g_sheet->sheetCellStart.size() - 1;
    while (s2 > 0 && g_sheet->sheetCellStart[s2] > idx) --s2;
    int local = idx - g_sheet->sheetCellStart[s2];
    const std::vector<int>& rs = g_sheet->rowStart[s2];
    int r = 0, rh = (int)rs.size() - 2; /* last row starting at or before idx */
    while (r < rh) { const int mid = (r + rh + 1) >> 1; if (rs[mid] <= idx) r = mid; else rh = mid - 1; }
    local = idx - rs[r];
    sheet = s2;
    row = r;
    col = local;
    return TRUE;
}

/* visual row of a text offset (binary search over line starts) */
static int TextOffsetToRow(int off)
{
    if (!g_lnN || !g_lnOff || !g_lnRow) return 0;
    int lo = 0, hi = g_lnN - 1, li = 0;
    while (lo <= hi) {
        const int mid = lo + ((hi - lo) >> 1);
        if (g_lnOff[mid] <= off) { li = mid; lo = mid + 1; }
        else hi = mid - 1;
    }
    int col = off - g_lnOff[li];
    return g_lnRow[li] + (g_cpl ? col / g_cpl : 0);
}

static int TextScrollMax(HWND hwnd)
{
    RECT cr = ContentRect(hwnd);
    int maxH = (cr.bottom - cr.top) - 20;
    return MaxVal(0, g_txtH - MaxVal(1, maxH));
}

/* ---------- zoom / fit / pan helpers ---------- */

/* scrolling/panning/zoom never touch the chrome — repaint just the content */
static void InvalidateContent(HWND hwnd)
{
    RECT cr = ContentRect(hwnd);
    InvalidateRect(hwnd, &cr, FALSE);
}

/* Scroll the content by (dx,dy) with the back buffer: only the revealed band
   repaints (same mechanism as mouse panning). Whole-view invalidation stays
   for jumps (HOME/END, zoom, load) and while the find bar is up (it is drawn
   inside the content rect and must not scroll with it). */
static void ScrollPaintBy(HWND hwnd, int dx, int dy)
{
    if (!dx && !dy) return;
    if (g_findOn) { InvalidateContent(hwnd); return; }
    RECT cr = ContentRect(hwnd);
    if (g_memDc
        && ScrollDC(g_memDc, dx, dy, &cr, &cr, nullptr, nullptr)) {
        ScrollWindowEx(hwnd, dx, dy, &cr, &cr, nullptr, nullptr, SW_INVALIDATE);
        return;
    }
    InvalidateRect(hwnd, &cr, FALSE);
}

static void FitToWindow(HWND hwnd)
{
    if (g_kind == K_FONT) {
        g_zoom = 1.0;
        FontPreviewFontsReset();
        return;
    }
    if (!g_bmp || g_kind != K_IMAGE) return;
    RECT cr = ContentRect(hwnd);
    const int cw = cr.right - cr.left;
    const int ch = cr.bottom - cr.top;
    if (cw < 1 || ch < 1) return;
    const UINT iw = g_bmp->GetWidth(), ih = g_bmp->GetHeight();
    /* Do not reserve an arbitrary 20 px that can turn an image which really
       fits at native size into 99%. ContentRect already excludes the chrome. */
    double z = (iw <= (UINT)cw && ih <= (UINT)ch) ? 1.0
        : MinVal((double)cw / iw, (double)ch / ih);
    if (z > 0.995 && iw <= (UINT)cw && ih <= (UINT)ch) z = 1.0;
    g_zoom = MinVal(1.0, MaxVal(0.05, z)); /* never upscale — '1' = fit */
    g_scrollX = 0; g_scrollY = 0;
}

/* Zoom keeping the point under the cursor fixed (QuickPeek Nex-Z). */
static void ZoomAt(HWND hwnd, double f, int mx, int my)
{
    if (g_kind != K_IMAGE || !g_bmp) return;
    RECT cr = ContentRect(hwnd);
    int cw = cr.right - cr.left, ch = cr.bottom - cr.top;
    double nz = MaxVal(0.05, MinVal(32.0, g_zoom * f));
    if (nz == g_zoom) return;
    f = nz / g_zoom;
    g_scrollX = (int)(f * g_scrollX + (mx - cw / 2.0) * (1 - f));
    g_scrollY = (int)(f * g_scrollY + (my - ch / 2.0) * (1 - f));
    g_zoom = nz;
    InvalidateContent(hwnd);
    InvalidateBarIfAny(hwnd);
}

static void ZoomCenter(HWND hwnd, double f)
{
    if (g_kind == K_HANDLER) { PreviewZoom(f > 1.0 ? 1 : -1); return; }
    if (g_kind == K_DOC) { g_zoom = MaxVal(0.4, MinVal(4.0, g_zoom * f)); DocPlace(hwnd); InvalidateContent(hwnd); return; }
    if (g_kind == K_FONT) {
        g_zoom = MaxVal(0.4, MinVal(4.0, g_zoom * f));
        FontPreviewFontsReset();
        InvalidateContent(hwnd);
        return;
    }
    if (g_kind == K_PDF && g_pdf) { PdfZoom(g_pdf, f, &g_scrollY); InvalidateContent(hwnd); return; }
    RECT cr = ContentRect(hwnd);
    ZoomAt(hwnd, f, (cr.right - cr.left) / 2, (cr.bottom - cr.top) / 2);
}

static void ClampScrolls(HWND hwnd)
{
    if (g_kind == K_TEXT) {
        if (SheetMode()) {
            RECT cr = ContentRect(hwnd);
            const int tabs = g_sheet->names.size() > 1 ? g_shTabH : 0;
            const int maxH = g_gridH[MinVal(g_sheetIdx, 15)]
                           - MaxVal(1, (cr.bottom - cr.top) - g_shHeadH - tabs);
            if (g_scrollY < 0) g_scrollY = 0;
            if (maxH > 0 && g_scrollY > maxH) g_scrollY = maxH;
            const int maxW = MaxVal(0, g_colWs[MinVal(g_sheetIdx, 15)]
                                  - MaxVal(1, (cr.right - cr.left) - g_shGutW));
            g_scrollX = MaxVal(0, MinVal(g_scrollX, maxW));
            return;
        }
        int m = TextScrollMax(hwnd);
        if (g_scrollY < 0) g_scrollY = 0;
        if (g_scrollY > m) g_scrollY = m;
        g_scrollX = g_cpl ? 0 : MaxVal(0, MinVal(g_scrollX, 2600 * g_charW));
        return;
    }
    if (g_kind == K_PDF && g_pdf) {
        RECT cr = ContentRect(hwnd);
        PdfClampScroll(g_pdf, cr, g_dpi, &g_scrollX, &g_scrollY);
        return;
    }
    if (g_kind == K_IMAGE && g_bmp) {
        RECT cr = ContentRect(hwnd);
        int cw = cr.right - cr.left, ch = cr.bottom - cr.top;
        int w = (int)(g_bmp->GetWidth()  * g_zoom);
        int h = (int)(g_bmp->GetHeight() * g_zoom);
        /* allow panning until the image edge meets the content center */
        int maxX = MaxVal(0, (w - cw) / 2 + 8);
        int maxY = MaxVal(0, (h - ch) / 2 + 8);
        if (g_scrollX >  maxX) g_scrollX =  maxX;
        if (g_scrollX < -maxX) g_scrollX = -maxX;
        if (g_scrollY >  maxY) g_scrollY =  maxY;
        if (g_scrollY < -maxY) g_scrollY = -maxY;
    }
}

/* ---------- window size, remembered per monitor ---------- */

static void MonitorKey(const MONITORINFOEXW& mi, WCHAR (&key)[64])
{
    const WCHAR* dev = wcsncmp(mi.szDevice, L"\\\\.\\", 4) ? mi.szDevice : mi.szDevice + 4;
    swprintf_s(key, L"%s_%ldx%ld", dev, mi.rcMonitor.right - mi.rcMonitor.left,
               mi.rcMonitor.bottom - mi.rcMonitor.top);
}

/* centred on the monitor: the size chosen there, else 80 % of it (PowerToys Peek) */
static RECT MonitorWindowRect(HMONITOR mon)
{
    MONITORINFOEXW mi = {};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);
    const int workW = mi.rcWork.right - mi.rcWork.left;
    const int workH = mi.rcWork.bottom - mi.rcWork.top;
    WCHAR key[64];
    MonitorKey(mi, key);
    int w, h;
    if (!MonitorSizeLoad(key, &w, &h)) {
        w = workW * 80 / 100;
        h = workH * 80 / 100;
    }
    w = MinVal(w, workW);
    h = MinVal(h, workH);
    const int x = mi.rcWork.left + (workW - w) / 2;
    const int y = mi.rcWork.top + (workH - h) / 2;
    return RECT{ x, y, x + w, y + h };
}

/* Peek: auto-size the window to the image unless pinned / maximized. */
static void AutoFitWindow(HWND hwnd)
{
    if (!g_settings.AutoFitImage || g_pinned || g_fs || IsZoomed(hwnd) || IsIconic(hwnd)) return;
    if (g_kind != K_IMAGE || !g_bmp) return;
    /* Skip if the window is still at the stable last size and the image fits —
       avoids a visible jump when reopening similar-sized images. */

    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { sizeof(mi) };
    if (!GetMonitorInfoW(mon, &mi)) return;

    const int iw = (int)g_bmp->GetWidth();
    const int ih = (int)g_bmp->GetHeight();
    if (iw < 1 || ih < 1) return;

    int availW = (mi.rcWork.right - mi.rcWork.left) * 85 / 100;
    int availH = (mi.rcWork.bottom - mi.rcWork.top) * 85 / 100;
    const double s = MinVal(1.0, MinVal((double)availW / iw, (double)availH / ih));
    const int cw = MaxVal(1, (int)(iw * s));
    const int ch = MaxVal(1, (int)(ih * s));

    /* Derive the real non-client frame from this HWND. SM_CXFRAME can differ
       from the custom frame after DPI/theme changes; the previous estimate,
       combined with a 15 px early-out tolerance, often left the client area
       a few pixels short and FitToWindow reported 99% instead of 100%. */
    RECT wr = {}, client = {};
    GetWindowRect(hwnd, &wr);
    GetClientRect(hwnd, &client);
    const int ncW = MaxVal(0, (wr.right - wr.left) - (client.right - client.left));
    const int ncH = MaxVal(0, (wr.bottom - wr.top) - (client.bottom - client.top));
    const int footerH = StripVisible() ? g_stripH : 0;
    int w = cw + ncW;
    int h = ch + g_tbH + footerH + ncH;
    w = MaxVal(MulDiv(480, g_dpi, 96), w);
    h = MaxVal(MulDiv(320, g_dpi, 96), h);

    if (abs((wr.right - wr.left) - w) <= 1 && abs((wr.bottom - wr.top) - h) <= 1) {
        FitToWindow(hwnd);
        return;
    }

    int x = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - w) / 2;
    int y = mi.rcWork.top  + ((mi.rcWork.bottom - mi.rcWork.top) - h) / 2;
    SetWindowPos(hwnd, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS);
    g_imageRect = { x, y, x + w, y + h };
    FitToWindow(hwnd);
    if (!g_cloaked && IsWindowVisible(hwnd))
        RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
}

/* ---------- tooltip (Peek hover metadata) ---------- */

static WCHAR g_tipMeta[1024] = {};

static void TipsEnsure(HWND hwnd)
{
    if (g_tip && IsWindow(g_tip)) return;
    g_tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASS, nullptr,
        WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP, 0, 0, 0, 0,
        hwnd, nullptr, g_hInst, nullptr);
    if (!g_tip) return;
    int maxw = MulDiv(360, g_dpi, 96);
    SendMessageW(g_tip, TTM_SETMAXTIPWIDTH, 0, maxw);
    TOOLINFO ti = { sizeof(ti) };
    ti.hwnd = hwnd;
    ti.uFlags = TTF_SUBCLASS;
    /* 20 was the content tooltip, now drawn in the title bar */
    static const int ids[] = { TB_PREV, TB_NEXT, TB_OPEN, TB_PIN, TB_DEL,
                               TB_MIN, TB_MAX, TB_CLOSE, 21, 22 };
    for (int id : ids) {
        ti.uId = id;
        ti.rect = { 0, 0, 0, 0 };
        ti.lpszText = (LPWSTR)L"";
        SendMessageW(g_tip, TTM_ADDTOOL, 0, (LPARAM)&ti);
    }
}

static void TipsUpdate(HWND hwnd)
{
    EnsurePaintGdi();
    LayoutTitle(hwnd);
    LayoutStrip(hwnd);

    /* title-bar info line (was the content tooltip: type, size, modified, path).
       Rebuild only when the file identity or format facts change — TipsUpdate
       runs on every chrome hover and paint, so the expensive FormatDateW/
       GetTypeDescW path must not fire on each mouse move. One line now: the
       title bar draws it under the file name. */
    {
        static WCHAR s_tipPath[LONG_PATH] = {};
        static WCHAR s_tipFmt[160] = {};
        static Kind s_tipKind = K_NONE;
        static int s_tipSheet = -1;
        static LONG s_tipGen = -1;
        const BOOL dirty = (s_tipGen != LoadGeneration())
            || wcscmp(s_tipPath, g_path)
            || wcscmp(s_tipFmt, g_fmtInfo)
            || s_tipKind != g_kind
            || s_tipSheet != g_sheetIdx;
        if (dirty) {
            s_tipGen = LoadGeneration();
            wcsncpy_s(s_tipPath, g_path, _TRUNCATE);
            wcsncpy_s(s_tipFmt, g_fmtInfo, _TRUNCATE);
            s_tipKind = g_kind;
            s_tipSheet = g_sheetIdx;
            if (g_path[0]) {
                const FileMeta& m = g_meta;
                WCHAR szS[64] = L"-", dtS[128] = L"-", tyS[128] = L"-";
                if (m.valid) {
                    FormatSizeW(m.size, szS, 64);
                    FormatDateW(&m.modified, dtS, 128);
                }
                static WCHAR s_tyPath[LONG_PATH], s_ty[128];
                if (wcscmp(s_tyPath, g_path)) {
                    GetTypeDescW(g_path, s_ty, 128);
                    wcsncpy_s(s_tyPath, g_path, _TRUNCATE);
                }
                wcsncpy_s(tyS, s_ty, _TRUNCATE);
                /* facts first, then the path appended bounded: swprintf_s
                   treats an over-long output as an error (very long paths
                   would empty the whole line) */
                if (g_kind == K_FOLDER)
                    swprintf_s(g_tipMeta, L"%llu %s \x2022 ",
                               (unsigned long long)(g_fldFiles + g_fldDirs), Tr(L"Items"));
                else if (g_vinfo.desc[0])
                    swprintf_s(g_tipMeta, L"%s \x2022 %s: %s \x2022 %s: %s \x2022 %s: %s \x2022 ",
                               g_vinfo.desc, Tr(L"Type"), tyS, Tr(L"Size"), szS,
                               Tr(L"Modified"), dtS);
                else
                    swprintf_s(g_tipMeta, L"%s: %s \x2022 %s: %s \x2022 %s: %s \x2022 ",
                               Tr(L"Type"), tyS, Tr(L"Size"), szS,
                               Tr(L"Modified"), dtS);
                wcsncat_s(g_tipMeta, g_path, _TRUNCATE);
                if (g_fmtInfo[0]) {
                    wcsncat_s(g_tipMeta, L" \x2022 ", _TRUNCATE);
                    wcsncat_s(g_tipMeta, g_fmtInfo, _TRUNCATE);
                } else if (g_sheet) {
                    const int si = MinVal(g_sheetIdx, 15);
                    WCHAR shS[160];
                    swprintf_s(shS, L"%s: %d \u00B7 %d \u00D7 %d", Tr(L"Sheets"),
                               (int)g_sheet->names.size(), g_sheet->Rows(si),
                               g_sheet->Rows(si) ? g_sheet->Cols(si, 0) : 0);
                    wcsncat_s(g_tipMeta, L" \x2022 ", _TRUNCATE);
                    wcsncat_s(g_tipMeta, shS, _TRUNCATE);
                }
            } else g_tipMeta[0] = 0;
        }
    }

    if (!g_tip || !IsWindow(g_tip)) return; /* buttons only, from here down */
    TOOLINFO ti = { sizeof(ti) };
    ti.hwnd = hwnd;
    ti.uFlags = TTF_SUBCLASS;
    auto set = [&](int id, RECT r, const WCHAR* t) {
        ti.uId = id;
        ti.rect = r;
        ti.lpszText = (LPWSTR)t;
        SendMessageW(g_tip, TTM_NEWTOOLRECT, 0, (LPARAM)&ti);
        SendMessageW(g_tip, TTM_UPDATETIPTEXT, 0, (LPARAM)&ti);
    };
    /* fullscreen: no chrome, and the content tooltip is gone (title bar) */
    RECT empty = { 0, 0, 0, 0 };
    if (g_fs) {
        set(TB_PREV,  empty, Tr(L"PrevTip"));
        set(TB_NEXT,  empty, Tr(L"NextTip"));
        set(TB_OPEN,  empty, Tr(L"OpenWithTip"));
        set(TB_PIN,   empty, Tr(L"PinTip"));
        set(TB_DEL,   empty, Tr(L"DeleteTip"));
        set(TB_MIN,   empty, Tr(L"MinimizeTip"));
        set(TB_MAX,   empty, Tr(L"MaximizeTip"));
        set(TB_CLOSE, empty, Tr(L"CloseTip"));
        set(21, empty, L"");
        set(22, empty, L"");
        return;
    }
    /* g_tb[] is laid out right→left (close first) — match rects by id */
    auto rt = [](int id) -> RECT {
        for (int i = 0; i < g_tbN; ++i)
            if (g_tb[i].id == id) return g_tb[i].r;
        return RECT{ 0, 0, 0, 0 };
    };
    set(TB_PREV,  rt(TB_PREV),  Tr(L"PrevTip"));
    set(TB_NEXT,  rt(TB_NEXT),  Tr(L"NextTip"));
    set(TB_OPEN,  rt(TB_OPEN),  Tr(L"OpenWithTip"));
    set(TB_PIN,   rt(TB_PIN),   g_pinned ? Tr(L"UnpinTip") : Tr(L"PinTip"));
    set(TB_DEL,   rt(TB_DEL),   Tr(L"DeleteTip"));
    set(TB_MIN,   rt(TB_MIN),   Tr(L"MinimizeTip"));
    set(TB_MAX,   rt(TB_MAX),   IsZoomed(hwnd) ? Tr(L"RestoreTip") : Tr(L"MaximizeTip"));
    set(TB_CLOSE, rt(TB_CLOSE), Tr(L"CloseTip"));
    if (StripVisible() && g_nFiles > 1)
        set(21, g_rcStrip, g_path);
    else
        set(21, empty, L"");
    if (StripVisible() && g_zbN > 0 && g_kind == K_IMAGE) {
        RECT zr = g_zb[0].r;
        zr.right = g_zb[g_zbN - 1].r.right;
        set(22, zr, Tr(L"Zoom100Tip"));
    } else set(22, empty, L"");
}

/* ---------- chrome layout ---------- */

static int MeasureStr(const WCHAR* s, HFONT f)
{
    if (!s || !*s) return 0;
    /* one cached memory DC, process-lifetime on purpose — GetDC/ReleaseDC
       per call showed up in hot paths */
    static HDC dc = nullptr;
    if (!dc) dc = CreateCompatibleDC(nullptr);
    HFONT of = (HFONT)SelectObject(dc, f ? f : (HFONT)GetStockObject(DEFAULT_GUI_FONT));
    SIZE sz = {};
    GetTextExtentPoint32W(dc, s, (int)wcslen(s), &sz);
    SelectObject(dc, of);
    return sz.cx;
}

/* Buttons laid out right→left, Peek order: close, max, min | del, pin, open, next, prev */
static void LayoutTitle(HWND hwnd)
{
    RECT rc; GetClientRect(hwnd, &rc);
    if (g_tbCacheW == rc.right && g_tbCacheDpi == g_dpi && g_tbLang == g_langVer)
        return; /* cached — hit-testing calls this on every mouse move */
    g_tbCacheW = rc.right;
    g_tbCacheDpi = g_dpi;
    g_tbLang = g_langVer;
    EnsurePaintGdi();
    g_tbN = 0;
    int x = rc.right;
    int bh = MinVal(g_btnH, g_tbH);
    int top = (g_tbH - bh) / 2;
    auto add = [&](int id, int w) {
        if (x - w < 0) return;
        g_tb[g_tbN].id = id;
        g_tb[g_tbN].r = { x - w, top, x, top + bh };
        x -= w + MulDiv(2, g_dpi, 96);
        ++g_tbN;
    };
    add(TB_CLOSE, g_capW);
    add(TB_MAX,   g_capW);
    add(TB_MIN,   g_capW);
    x -= MulDiv(6, g_dpi, 96);
    add(TB_DEL,  g_btnW);
    add(TB_PIN,  g_btnW);
    int labW = 0;
    if (rc.right - rc.left >= MulDiv(560, g_dpi, 96))
        labW = MeasureStr(Tr(L"OpenWith"), g_fontTitle);
    add(TB_OPEN, g_btnW + (labW ? labW + MulDiv(6, g_dpi, 96) : 0));
    add(TB_NEXT, g_btnW);
    add(TB_PREV, g_btnW);

    int minX = rc.right;
    for (int i = 0; i < g_tbN; ++i) minX = MinVal(minX, g_tb[i].r.left);
    int tx = MulDiv(40, g_dpi, 96); /* icon 14 + pad */
    g_rcTitle = { tx, 0, MaxVal(tx, minX - MulDiv(8, g_dpi, 96)), g_tbH };
}

/* Bottom strip: film chips left + zoom chip right (Peek zoom control). */
static void LayoutStrip(HWND hwnd)
{
    RECT rc; GetClientRect(hwnd, &rc);
    g_rcBar = { 0, rc.bottom - g_stripH, rc.right, rc.bottom };
    g_rcStrip = g_rcBar;
    g_zbN = 0;
    if (g_kind == K_IMAGE && g_bmp && !g_loading) {
        int w = MulDiv(30, g_dpi, 96);
        int pw = MulDiv(48, g_dpi, 96);
        int bh = MinVal(g_stripH - MulDiv(6, g_dpi, 96), g_stripH);
        int top = g_rcBar.top + (g_stripH - bh) / 2;
        int x = g_rcBar.right - MulDiv(6, g_dpi, 96);
        g_zb[2].id = ZB_IN;  g_zb[2].r = { x - w, top, x, top + bh }; x -= w;
        g_zb[1].id = ZB_100; g_zb[1].r = { x - pw, top, x, top + bh }; x -= pw;
        g_zb[0].id = ZB_OUT; g_zb[0].r = { x - w, top, x, top + bh };
        g_zbN = 3;
        g_rcStrip.right = g_zb[0].r.left - MulDiv(6, g_dpi, 96);
    }
    else if (g_kind == K_HANDLER && !g_loading) { /* no percentage: the handler owns the zoom */
        const int w = MulDiv(30, g_dpi, 96);
        const int bh = g_stripH - MulDiv(6, g_dpi, 96);
        const int top = g_rcBar.top + (g_stripH - bh) / 2;
        const int x = g_rcBar.right - MulDiv(6, g_dpi, 96);
        g_zb[1].id = ZB_IN;  g_zb[1].r = { x - w, top, x, top + bh };
        g_zb[0].id = ZB_OUT; g_zb[0].r = { x - 2 * w, top, x - w, top + bh };
        g_zbN = 2;
        g_rcStrip.right = g_zb[0].r.left - MulDiv(6, g_dpi, 96);
    }
}

static int TitleButtonAt(HWND hwnd, POINT pt)
{
    LayoutTitle(hwnd);
    for (int i = 0; i < g_tbN; ++i)
        if (PtInRect(&g_tb[i].r, pt)) return g_tb[i].id;
    return -1;
}

static int ChipAt(POINT pt)
{
    for (int i = 0; i < g_chipsN; ++i)
        if (PtInRect(&g_chips[i].r, pt)) return g_chips[i].idx;
    return -1;
}

static int ZoomBtnAt(POINT pt)
{
    for (int i = 0; i < g_zbN; ++i)
        if (PtInRect(&g_zb[i].r, pt)) return g_zb[i].id;
    return -1;
}

static BOOL InStrip(POINT pt)
{
    return StripVisible() && PtInRect(&g_rcBar, pt);
}

/* ---------- painting ---------- */

static void FillRoundRect(Gdiplus::Graphics& gx, const RECT& r, int rad, const Gdiplus::Color& c)
{
    Gdiplus::GraphicsPath p;
    int d = rad * 2;
    p.AddArc(r.left, r.top, d, d, 180, 90);
    p.AddArc(r.right - d, r.top, d, d, 270, 90);
    p.AddArc(r.right - d, r.bottom - d, d, d, 0, 90);
    p.AddArc(r.left, r.bottom - d, d, d, 90, 90);
    p.CloseFigure();
    Gdiplus::SolidBrush b(c);
    gx.FillPath(&b, &p);
}

static void DrawGlyph(HDC dc, const RECT& r, const WCHAR* glyph, HFONT f, COLORREF c)
{
    if (!glyph || !glyph[0]) return;
    RECT rr = r; /* DrawTextW takes a mutable LPRECT */
    HFONT of = (HFONT)SelectObject(dc, f);
    COLORREF oc = SetTextColor(dc, c);
    DrawTextW(dc, glyph, -1, &rr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SetTextColor(dc, oc);
    SelectObject(dc, of);
}

static void DrawTitleBar(HDC dc, HWND hwnd)
{
    LayoutTitle(hwnd);
    TipsUpdate(hwnd); /* title info line, cached per generation */
    RECT rc; GetClientRect(hwnd, &rc);
    EnsurePaintGdi();

    /* divider under the title bar */
    RECT div = { 0, g_tbH - 1, rc.right, g_tbH };
    FillRect(dc, &div, g_brBorder);

    /* icon + file name + "i / n" counter (Peek title), upper line */
    int isz = MulDiv(16, g_dpi, 96);
    HICON titleIcon = g_kind == K_FOLDER ? g_ico16 :
        (g_fileIconSmall ? g_fileIconSmall : LoadIconW(nullptr, IDI_APPLICATION));
    DrawIconEx(dc, MulDiv(14, g_dpi, 96), (g_tbH / 2 + 4 - isz) / 2, titleIcon, isz, isz, 0, nullptr, DI_NORMAL);

    if (g_path[0]) {
        HFONT of = (HFONT)SelectObject(dc, g_fontTitle);
        COLORREF ocol = SetTextColor(dc, ThemeFg());
        RECT tr = g_rcTitle;
        tr.bottom = g_tbH / 2 + 4; /* name sits on the upper half; info below */
        const WCHAR* nm = PathFindFileNameW(g_path);
        /* Measure name once per generation/DPI — band repaints on every hover */
        static WCHAR s_mName[MAX_PATH] = {};
        static int s_mW = 0, s_mDpi = 0;
        static LONG s_mGen = -1;
        if (s_mGen != LoadGeneration() || s_mDpi != g_dpi || wcscmp(nm, s_mName) != 0) {
            SIZE sz = {};
            GetTextExtentPoint32W(dc, nm, (int)MinVal(wcslen(nm), (size_t)260), &sz);
            s_mW = sz.cx;
            wcsncpy_s(s_mName, nm, _TRUNCATE);
            s_mDpi = g_dpi;
            s_mGen = LoadGeneration();
        }
        DrawTextW(dc, nm, -1, &tr,
            DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

        /* Counter and format/size facts share the residual title band in dim colour */
        int x = tr.left + s_mW + MulDiv(4, g_dpi, 96);
        SetTextColor(dc, ThemeDim());
        if (g_nFiles > 1 && g_idx >= 0) {
            WCHAR ctr[40];
            swprintf_s(ctr, L"\x2022  %d / %d", g_idx + 1, g_nFiles);
            /* width cached like the name above: the band repaints on hover */
            static WCHAR s_cTxt[40] = {};
            static int s_cW = 0;
            static int s_cDpi = 0;
            static LONG s_cGen = -1;
            if (s_cGen != LoadGeneration() || s_cDpi != g_dpi || wcscmp(ctr, s_cTxt) != 0) {
                SIZE cz = {};
                GetTextExtentPoint32W(dc, ctr, (int)wcslen(ctr), &cz);
                s_cW = cz.cx;
                wcscpy_s(s_cTxt, ctr);
                s_cDpi = g_dpi;
                s_cGen = LoadGeneration();
            }
            RECT cr2 = { x, 0, tr.right, tr.bottom };
            DrawTextW(dc, ctr, -1, &cr2,
                DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            x += s_cW + MulDiv(8, g_dpi, 96);
        }
        if (g_titleExtra[0] && x < tr.right - MulDiv(24, g_dpi, 96)) {
            WCHAR line[240];
            swprintf_s(line, L"\x2022  %s", g_titleExtra);
            RECT cr3 = { x, 0, tr.right, tr.bottom };
            DrawTextW(dc, line, -1, &cr3,
                DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        }
        SetTextColor(dc, ocol);
        SelectObject(dc, of);
    }

    /* line 2 — the old content tooltip (type · size · modified · path) */
    if (!g_fs && g_tipMeta[0]) {
        HFONT of2 = (HFONT)SelectObject(dc, g_fontTip);
        COLORREF oc2 = SetTextColor(dc, ThemeDim());
        RECT ir = { g_rcTitle.left, g_tbH / 2, g_rcTitle.right, g_tbH };
        DrawTextW(dc, g_tipMeta, -1, &ir,
            DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        SetTextColor(dc, oc2);
        SelectObject(dc, of2);
    }

    /* buttons */
    BOOL zoomed = IsZoomed(hwnd);
    for (int i = 0; i < g_tbN; ++i) {
        const TBtn& b = g_tb[i];
        BOOL hot = (g_hotBtn == b.id);
        BOOL press = (g_pressBtn == b.id);
        if (b.id == TB_CLOSE && (hot || press)) {
            FillRect(dc, &b.r, g_brClose);
            DrawGlyph(dc, b.r, GlyphOf(b.id, zoomed), g_fontCap, RGB(255,255,255));
            continue;
        }
        if (hot || press) FillRect(dc, &b.r, g_brHot);
        COLORREF col = ThemeFg();
        if (b.id == TB_PIN && g_pinned) col = ThemeAccent();
        if (b.id == TB_OPEN) {
            int gw = MulDiv(18, g_dpi, 96);
            RECT gr = b.r; gr.right = gr.left + gw;
            DrawGlyph(dc, gr, GlyphOf(b.id, zoomed), g_fontGlyph, col);
            RECT lr = b.r; lr.left = gr.right + MulDiv(2, g_dpi, 96);
            HFONT of = (HFONT)SelectObject(dc, g_fontTitle);
            DrawTextW(dc, Tr(L"OpenWith"), -1, &lr,
                DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            SelectObject(dc, of);
            continue;
        }
        DrawGlyph(dc, b.r, GlyphOf(b.id, zoomed),
            (b.id >= TB_MIN) ? g_fontCap : g_fontGlyph, col);
    }
}

/* Build + paint the film strip chips (Peekie), centered on the current file. */
static void DrawStrip(HDC dc, HWND hwnd)
{
    LayoutStrip(hwnd);
    RECT rc; GetClientRect(hwnd, &rc);
    EnsurePaintGdi();

    RECT div = { 0, g_rcBar.top, rc.right, g_rcBar.top + 1 };
    FillRect(dc, &div, g_brBorder);
    RECT bar = { 0, g_rcBar.top + 1, rc.right, rc.bottom };
    FillRect(dc, &bar, g_brBg);

    /* zoom chip (images — Peek bottom-right zoom control) */
    if (g_zbN > 0) {
        for (int i = 0; i < g_zbN; ++i) {
            BOOL hot = (g_hotZoom == g_zb[i].id);
            if (hot) FillRect(dc, &g_zb[i].r, g_brHot);
            const WCHAR* t = L"+";
            if (g_zb[i].id == ZB_OUT) t = L"\x2212";
            else if (g_zb[i].id == ZB_100) {
                static WCHAR pct[16];
                const int shown = g_zoom >= 0.995 ? 100 : (int)(g_zoom * 100.0 + 0.5);
                swprintf_s(pct, L"%d%%", shown);
                t = pct;
            }
            HFONT of = (HFONT)SelectObject(dc, g_fontStrip);
            COLORREF oc = SetTextColor(dc, hot ? ThemeFg() : ThemeDim());
            DrawTextW(dc, t, -1, &g_zb[i].r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            SetTextColor(dc, oc);
            SelectObject(dc, of);
        }
    }

    /* chips */
    g_chipsN = 0;
    if (g_nFiles > 1 && g_idx >= 0) {
        GdiplusEnsure(); /* Graphics/FillPath need GDI+ even for text folders */
        int ci = MaxVal(0, MinVal(g_nFiles - 1, g_idx + g_stripScroll));
        Gdiplus::Graphics gx(dc);
        int rad = MulDiv(4, g_dpi, 96);
        int chH = g_zbN > 0 ? g_zb[0].r.bottom - g_zb[0].r.top
                            : g_stripH - MulDiv(6, g_dpi, 96);
        int top = g_rcBar.top + (g_stripH - chH) / 2;
        int maxW = MulDiv(160, g_dpi, 96);
        /* Chip widths depend only on the list, the font and the DPI: measure
           once per change instead of per paint — the bar repaints on every
           hover, and GetTextExtentPoint32 per chip showed up on that path.
           The first file's string pointer changes whenever the list is
           re-collected (renames included), which retires stale widths. */
        static std::vector<int> s_chipWs;
        static int s_chipWsDpi = 0;
        static HFONT s_chipWsFont = nullptr;
        static const WCHAR* s_chipWsFirst = nullptr;
        auto chipW = [&](int idx) -> int {
            if ((int)s_chipWs.size() != g_nFiles || s_chipWsDpi != g_dpi
                || s_chipWsFont != g_fontStrip || s_chipWsFirst != g_files[0]) {
                s_chipWs.resize(g_nFiles);
                for (int i = 0; i < g_nFiles; ++i)
                    s_chipWs[i] = MinVal(MeasureStr(PathFindFileNameW(g_files[i]), g_fontStrip)
                                             + MulDiv(18, g_dpi, 96), maxW);
                s_chipWsDpi = g_dpi;
                s_chipWsFont = g_fontStrip;
                s_chipWsFirst = g_files[0];
            }
            return s_chipWs[idx];
        };
        auto drawChip = [&](int idx, RECT r) {
            if (g_chipsN < 256) { g_chips[g_chipsN].r = r; g_chips[g_chipsN].idx = idx; ++g_chipsN; }
            BOOL cur = (idx == g_idx);
            BOOL hot = (g_hotChip == idx);
            if (cur) {
                FillRoundRect(gx, r, rad, Gdiplus::Color(255, GetRValue(ThemeAccent()),
                    GetGValue(ThemeAccent()), GetBValue(ThemeAccent())));
            } else if (hot) {
                FillRoundRect(gx, r, rad, Gdiplus::Color(255, GetRValue(ThemeHotBg()),
                    GetGValue(ThemeHotBg()), GetBValue(ThemeHotBg())));
            }
            HFONT of = (HFONT)SelectObject(dc, g_fontStrip);
            COLORREF oc = SetTextColor(dc, cur ? RGB(255,255,255) : ThemeDim());
            RECT tr = r;
            DrawTextW(dc, PathFindFileNameW(g_files[idx]), -1, &tr,
                DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            SetTextColor(dc, oc);
            SelectObject(dc, of);
        };
        /* center chip first, then expand alternately */
        int w = chipW(ci);
        int mid = (g_rcStrip.left + g_rcStrip.right) / 2;
        RECT r = { mid - w / 2, top, mid - w / 2 + w, top + chH };
        int cl = r.left - MulDiv(6, g_dpi, 96);
        int crr = r.right + MulDiv(6, g_dpi, 96);
        drawChip(ci, r);
        for (int d = 1; d < g_nFiles; ++d) {
            BOOL placed = FALSE;
            int iR = ci + d;
            if (iR < g_nFiles) {
                int wR = chipW(iR);
                if (crr + wR <= g_rcStrip.right - MulDiv(6, g_dpi, 96)) {
                    RECT rr = { crr, top, crr + wR, top + chH };
                    drawChip(iR, rr);
                    crr += wR + MulDiv(6, g_dpi, 96);
                    placed = TRUE;
                }
            }
            int iL = ci - d;
            if (iL >= 0) {
                int wL = chipW(iL);
                if (cl - wL >= g_rcStrip.left + MulDiv(6, g_dpi, 96)) {
                    RECT rl = { cl - wL, top, cl, top + chH };
                    drawChip(iL, rl);
                    cl -= wL + MulDiv(6, g_dpi, 96);
                    placed = TRUE;
                }
            }
            if (!placed) break;
        }
    } else if (g_kind != K_FOLDER) {
        /* single file — show the path (old status-bar info) */
        RECT pr = g_rcStrip;
        pr.left += MulDiv(10, g_dpi, 96);
        pr.right -= MulDiv(10, g_dpi, 96);
        HFONT of = (HFONT)SelectObject(dc, g_fontStrip);
        COLORREF oc = SetTextColor(dc, ThemeDim());
        DrawTextW(dc, g_path, -1, &pr,
            DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_PATH_ELLIPSIS);
        SetTextColor(dc, oc);
        SelectObject(dc, of);
    }
}

#include "4PeekList.inl"

static void DrawFallbackCard(HDC dc, const RECT& cr)
{
    EnsurePaintGdi();
    const int chh = cr.bottom - cr.top;

    /* details rows — Peek/Explorer "file details" card. No I/O here: all of it
       was gathered by the load worker. */
    struct DetailRow { const WCHAR* label; const WCHAR* value; };
    DetailRow rows[44];
    int nRows = 0;
    /* cap: the card must never overflow the window; basics first */
    const int rowCap = MaxVal(9, (chh - MulDiv(28, g_dpi, 96)) / MulDiv(22, g_dpi, 96));
    auto add = [&](const WCHAR* key, const WCHAR* value) {
        if (value && value[0] && nRows < rowCap && nRows < 44)
            { rows[nRows].label = Tr(key); rows[nRows].value = value; ++nRows; }
    };

    static WCHAR szS[96], dtS[128], crS[128], acS[128], atS[160], dir[LONG_PATH]; /* reused — paint is UI-thread only */
    /* six locale/format calls ran on every repaint (resize steps, wheel ticks);
       the values only change per load, so key the cache on generation + meta */
    static LONG s_gen = -1;
    static ULONGLONG s_key = 0;
    const ULONGLONG key = g_meta.valid
        ? (ULONGLONG)g_meta.size
        ^ ((ULONGLONG)g_meta.attributes << 44)
        ^ ((ULONGLONG)g_meta.created.dwLowDateTime << 8)
        ^ ((ULONGLONG)g_meta.modified.dwLowDateTime << 20)
        ^ ((ULONGLONG)g_meta.modified.dwHighDateTime << 32)
        ^ ((ULONGLONG)g_meta.accessed.dwLowDateTime << 4)
        : 0;
    if (s_gen != LoadGeneration() || s_key != key) {
        s_gen = LoadGeneration();
        s_key = key;
        szS[0] = dtS[0] = crS[0] = acS[0] = atS[0] = 0;
        if (g_meta.valid) {
            WCHAR hs[32];
            FormatSizeW(g_meta.size, hs, 32);
            swprintf_s(szS, L"%s (%llu bytes)", hs, (unsigned long long)g_meta.size);
            /* dates and attributes straight from the cached metadata: the card
               paints before the worker's shell details land, and every generic
               file then shows the full set, not only name and size */
            FormatDateW(&g_meta.created, crS, _countof(crS));
            FormatDateW(&g_meta.modified, dtS, _countof(dtS));
            FormatDateW(&g_meta.accessed, acS, _countof(acS));
            static const struct { DWORD bit; const WCHAR* key; } at[] = {
                { FILE_ATTRIBUTE_READONLY,   L"AttrReadOnly" },
                { FILE_ATTRIBUTE_HIDDEN,     L"AttrHidden" },
                { FILE_ATTRIBUTE_SYSTEM,     L"AttrSystem" },
                { FILE_ATTRIBUTE_COMPRESSED, L"AttrCompressed" },
                { FILE_ATTRIBUTE_ENCRYPTED,  L"AttrEncrypted" },
            };
            for (const auto& a : at) {
                if (!(g_meta.attributes & a.bit)) continue;
                if (atS[0]) wcscat_s(atS, _countof(atS), L", ");
                wcscat_s(atS, _countof(atS), Tr(a.key));
            }
        }
        wcsncpy_s(dir, g_path, _TRUNCATE);
        PathRemoveFileSpecW(dir);
    }

    add(L"Name", PathFindFileNameW(g_path));
    add(L"Type", g_det.type);
    add(L"Size", szS);
    add(L"Created", crS[0] ? crS : g_det.created);
    add(L"Modified", dtS);
    add(L"Accessed", acS[0] ? acS : g_det.accessed);
    add(L"Location", dir);
    add(L"Attributes", atS[0] ? atS : g_det.attrs);
    for (int i = 0; i < g_det.n; ++i) add(g_det.prop[i].key, g_det.prop[i].val);
    add(L"Description", g_vinfo.desc);
    add(L"Organization", g_vinfo.company);
    add(L"Product", g_vinfo.product);
    add(L"Version", g_vinfo.version);
    add(L"Copyright", g_vinfo.copyright);
    /* PE header block (EXE/DLL/SCR): machine, security, directories,
       imports/exports, resources, sections with entropy, overlay */
    if (g_pe.valid) {
        add(L"Machine", g_pe.machine);
        add(L"SubSystem", g_pe.subsystem);
        add(L"LinkTime", g_pe.linkTime);
        add(L"Linker", g_pe.linker);
        add(L"EntryPoint", g_pe.entry);
        add(L"ImageSizes", g_pe.sizes);
        add(L"Features", g_pe.features);
        add(L"Directories", g_pe.dirs);
        if (g_pe.runtime[0]) add(L"Runtime", g_pe.runtime);
        add(L"Imports", g_pe.imports);
        add(L"Exports", g_pe.exports);
        add(L"Resources", g_pe.resources);
        add(L"Debug", g_pe.pdb);
        add(L"Sections", g_pe.sections);
        add(L"Overlay", g_pe.overlay);
    }

    const int rowH  = MulDiv(22, g_dpi, 96);
    const int nameH = MulDiv(28, g_dpi, 96);
    const int totalH = nameH + (nRows - 1) * rowH;
    int top = cr.top + (chh - totalH) / 2;
    if (top < cr.top + 4) top = cr.top + 4;

    /* thumbnail if the shell has one, else the type icon */
    const int artX = cr.left + MulDiv(28, g_dpi, 96);
    const int artW = MulDiv(g_bmp ? 160 : 48, g_dpi, 96);
    if (g_bmp) {
        const RECT art = { artX, top, artX + artW, top + artW };
        g_scaled.DrawFit(dc, art, g_bmp, false, true);
    } else if (g_det.icon) {
        DrawIconEx(dc, artX, top, g_det.icon, artW, artW, 0, nullptr, DI_NORMAL);
    }

    /* label + value columns */
    const int textX  = artX + artW + MulDiv(24, g_dpi, 96);
    const int labelW = MulDiv(118, g_dpi, 96);
    const int valR   = MaxVal(textX + labelW + 40, cr.right - MulDiv(24, g_dpi, 96));
    int y = top;
    for (int i = 0; i < nRows; ++i) {
        const int rh = (i == 0) ? nameH : rowH;
        RECT lr = { textX, y, textX + labelW, y + rh };
        RECT vr = { textX + labelW, y, valR, y + rh };
        HFONT of = (HFONT)SelectObject(dc, g_fontStrip);
        COLORREF oc = SetTextColor(dc, ThemeDim());
        DrawTextW(dc, rows[i].label, -1, &lr,
            DT_LEFT | DT_BOTTOM | DT_SINGLELINE | DT_END_ELLIPSIS);
        SelectObject(dc, (i == 0) ? g_fontUi : g_fontStrip);
        SetTextColor(dc, ThemeFg());
        DrawTextW(dc, rows[i].value, -1, &vr,
            DT_LEFT | DT_BOTTOM | DT_SINGLELINE | DT_NOPREFIX | DT_PATH_ELLIPSIS | DT_END_ELLIPSIS);
        SetTextColor(dc, oc);
        SelectObject(dc, of);
        y += rh;
    }
}

/* ---------- Ctrl+F (text) ---------- */
/* case folding: FoldCh from 4Peek.h (shared with the keyword tables) */

static void FindScrollToCurrent(HWND hwnd)
{
    if (!g_findCount) return;
    if (g_hDoc) { DocFindShow(); return; }
    int off = g_findOff[g_findCur];
    if (WordLike(g_path) && !g_richRows.empty()) { /* land on the rich row */
        int lo = 0, hi = (int)g_richRows.size();
        while (lo < hi) {
            const int mid = lo + ((hi - lo) >> 1);
            if (g_richRows[mid].off + g_richRows[mid].len <= off) lo = mid + 1;
            else hi = mid;
        }
        if (lo < (int)g_richRows.size()) {
            RECT cr = ContentRect(hwnd);
            g_scrollY = g_richRows[lo].y - MaxVal(0, ((cr.bottom - cr.top) / 2 - g_richRows[lo].h / 2));
            ClampScrolls(hwnd);
        }
        return;
    }
    if (SheetMode()) {
        int sh, r, c;
        if (!SheetCellAtOff(off, sh, r, c)) return;
        if (sh != g_sheetIdx && sh < 16) { g_sheetIdx = sh; SheetBuildPrefix(); }
        RECT cr = ContentRect(hwnd);
        const int tabs = g_sheet->names.size() > 1 ? g_shTabH : 0;
        const int data0 = g_sheet->firstRowNames ? 1 : 0;
        g_scrollY = (r - data0) * g_shRowH - ((cr.bottom - cr.top - g_shHeadH - tabs) / 2);
        g_scrollX = g_colX[MinVal(c, 60)] - ((cr.right - cr.left - g_shGutW) / 2);
        ClampScrolls(hwnd);
        return;
    }
    if (g_layoutDirty || !g_lnRow || !g_lnN) TextBuildLayout(hwnd);
    if (!g_lnRow || !g_lnN) return;
    int row = TextOffsetToRow(off);
    RECT cr = ContentRect(hwnd);
    int target = row * g_lineH - ((cr.bottom - cr.top) / 2 - 10);
    g_scrollY = target;
    ClampScrolls(hwnd);
}

static void FindRebuild(HWND hwnd)
{
    g_findCount = 0;
    if (g_hDoc) {
        DocPlace(hwnd); /* room for the find bar */
        DocFindCollect();
        if (g_findCur >= g_findCount) g_findCur = g_findCount - 1;
        if (g_findCur < 0) g_findCur = 0;
        FindScrollToCurrent(hwnd);
        InvalidateContent(hwnd);
        return;
    }
    const WCHAR* hay = nullptr;
    size_t hayN = 0;
    if (g_findN && SheetMode() && g_sheet) {
        hay = g_sheet->text.c_str();          /* all cells, NUL-separated */
        hayN = g_sheet->text.size();
    } else if (g_findN && g_txt && g_txtN) {
        hay = g_txt;
        hayN = g_txtN;
    }
    if (hay) {
        /* Pre-fold the first character to reject most positions cheaply;
           retain _wcsnicmp for the full comparison so Windows Unicode case
           semantics remain identical for every query and document. */
        const WCHAR firstNeedle = FoldCh(g_find[0]);
        const BOOL asciiFirst = g_find[0] <= 0x7F;
        const size_t queryN = (size_t)g_findN;
        const size_t scanN = MinVal(hayN, (size_t)(16 << 20));
        const size_t maxMatches = 100000;
        for (size_t i = 0; queryN <= scanN && i <= scanN - queryN; ++i) {
            /* FoldCh is intentionally ASCII-only. Do not filter non-ASCII
               haystack characters: _wcsnicmp can equate Unicode case pairs. */
            if (asciiFirst && hay[i] <= 0x7F && FoldCh(hay[i]) != firstNeedle) continue;
            if (_wcsnicmp(hay + i, g_find, g_findN) == 0) {
                if (g_findCount >= g_findCap) {
                    int nc = g_findCap ? g_findCap * 2 : 4096;
                    int* nf = g_findOff
                        ? (int*)HeapReAlloc(GetProcessHeap(), 0, g_findOff, nc * sizeof(int))
                        : (int*)HeapAlloc(GetProcessHeap(), 0, nc * sizeof(int));
                    if (!nf) break;
                    g_findOff = nf; g_findCap = nc;
                }
                g_findOff[g_findCount++] = (int)i;
                if (g_findCount >= (int)maxMatches) break;
                i += g_findN - 1;
            }
        }
    }
    if (g_findCur >= g_findCount) g_findCur = g_findCount - 1;
    if (g_findCur < 0) g_findCur = 0;
    FindScrollToCurrent(hwnd);
    InvalidateContent(hwnd);
}

static void FindSchedule(HWND hwnd)
{
    KillTimer(hwnd, IDT_FIND);
    /* 80 ms: still debounces rapid typing but feels snappier on short queries. */
    if (!SetTimer(hwnd, IDT_FIND, 80, nullptr)) FindRebuild(hwnd);
}

static void FindNext(HWND hwnd, int dir)
{
    if (!g_findCount) return;
    g_findCur = (g_findCur + dir + g_findCount) % g_findCount;
    FindScrollToCurrent(hwnd);
    InvalidateContent(hwnd);
}

static void FindClose(HWND hwnd)
{
    KillTimer(hwnd, IDT_FIND);
    g_findOn = FALSE;
    g_findCount = 0;
    DocPlace(hwnd);
    InvalidateContent(hwnd);
}

/* ---------- styled text (Word / Excel / PowerPoint / ODF / MSG readers) ----------
   The document readers emit inline style markers (4PeekOoxml.h). The painter
   walks them per segment: monospace bold/italic/underline/strike fonts keep
   the exact column grid, so wrap, scroll and Ctrl+F offsets are unchanged. */

static inline BOOL StyledMark(WCHAR c)
{
    return (c >= L'\x01' && c <= L'\x07') || c == L'\x0B' || c == L'\x0C'
        || c == L'\x0E' || c == L'\x0F' || c == L'\x10'
        || c == L'\x11' || c == L'\x12'; /* line kind: heading 1 / 2 */
}

static inline void StyledApply(WCHAR c, UINT& f, int& color)
{
    switch (c) {
    case 1:    f |= 1u;  break;            /* bold on / off     */
    case 2:    f &= ~1u; break;
    case 3:    f |= 2u;  break;            /* italic on / off   */
    case 4:    f &= ~2u; break;
    case 5:    f |= 4u;  break;            /* underline on/off  */
    case 6:    f &= ~4u; break;
    case 7:    f |= 8u;  break;            /* strike on / off   */
    case 0x0E: f &= ~8u; break;
    case 0x0B: color = 1; break;           /* accent color      */
    case 0x0C: color = 0; break;
    case 0x0F: color = 2; break;           /* dim color         */
    case 0x10: color = 0; break;
    }
}


/* one styled segment at exact column x; *cols advances by painted chars */

/* Segment cache for the rich painter: RichPaintRow measured every segment
   after drawing it, and DrawFindRectsRich re-measured whole prefixes twice
   per find hit — scrolling a Word/ODT/RTF re-measured every visible segment
   every frame. Widths are captured on the first paint of a row; cleared by
   TextInvalidateLayout (re-layout) and FreePaintGdi (fonts, DPI, theme). */
struct RichSeg { int start, len, w; unsigned char fi, col; };
static struct {
    int off = -1, len = -1, kind = -1, c0 = -1, nSeg = 0;
    UINT f0 = 0;
    RichSeg s[24];
} g_richCache[96];
static void RichCacheClear()
{
    for (auto& e : g_richCache) { e.off = -1; e.nSeg = 0; }
}

/* split one styled row into segments (no DC, no measurement) — 0 when the
   row has more runs than the cache holds (caller falls back) */
static int RichSegments(const WCHAR* line, int rowLen, UINT f0, int c0,
                        RichSeg* out, int maxSegs)
{
    UINT f = f0;
    int color = c0;
    int n = 0, seg = -1, segLen = 0;
    unsigned char sf = 0, sc = 0;
    bool over = false;
    const auto flush = [&]() {
        if (!segLen) return;
        if (n >= maxSegs) { segLen = 0; over = true; return; }
        out[n].start = seg;
        out[n].len = segLen;
        out[n].w = 0;
        out[n].fi = sf;
        out[n].col = sc;
        ++n;
        segLen = 0;
    };
    for (int i = 0; i < rowLen; ++i) {
        const WCHAR c = line[i];
        if (StyledMark(c)) { flush(); StyledApply(c, f, color); continue; }
        if (segLen && (f != (UINT)sf || color != sc)) flush();
        if (!segLen) { seg = i; sf = (unsigned char)f; sc = (unsigned char)color; }
        ++segLen;
    }
    flush();
    return over ? 0 : n;
}

static BOOL RichCacheHit(int rowOff, int rowLen, int kind, UINT f0, int c0)
{
    const auto& ce = g_richCache[(size_t)rowOff % 96];
    return ce.off == rowOff && ce.len == rowLen && ce.kind == kind
        && ce.f0 == f0 && ce.c0 == c0 && ce.nSeg > 0;
}

/* pixel width of a rich-row prefix: cached full segments plus one partial
   measurement at the boundary, instead of the whole prefix */
static int RichWidthTo(HDC dc, const WCHAR* line, int rowOff, int rowLen,
                       int kind, UINT f0, int c0, int upto)
{
    if (!RichCacheHit(rowOff, rowLen, kind, f0, c0))
        return RichMeasure(dc, line, kind, f0, c0, rowOff, upto);
    const auto& ce = g_richCache[(size_t)rowOff % 96];
    int w = 0;
    for (int k = 0; k < ce.nSeg; ++k) {
        const RichSeg& s = ce.s[k];
        if (s.start + s.len <= upto) { w += s.w; continue; }
        if (s.start >= upto) break;
        HFONT of = (HFONT)SelectObject(dc, RichFont(kind, s.fi));
        SIZE sz;
        /* segment starts are relative to the row slice; callers may pass the
           whole-buffer pointer with rowOff separately (DrawFindRectsRich) */
        GetTextExtentPoint32W(dc, line + rowOff + s.start, upto - s.start, &sz);
        SelectObject(dc, of);
        w += sz.cx;
        break;
    }
    return w;
}

/* Ctrl+F rects over a rich row: prefixes measured in pixels; matches are
   bounded by two binary searches over their sorted offsets */
static void DrawFindRectsRich(HDC dc, const RECT& cr, const WCHAR* line, int rowOff,
                              int rowLen, int kind, UINT f0, int c0, int y, int h)
{
    if (!g_findCount || !g_findOff) return;
    int lo = 0, hi = g_findCount;
    while (lo < hi) { const int mid = lo + ((hi - lo) >> 1); if (g_findOff[mid] < rowOff) lo = mid + 1; else hi = mid; }
    const int x0 = cr.left + MulDiv(12, g_dpi, 96);
    for (int k = lo; k < g_findCount && g_findOff[k] < rowOff + rowLen; ++k) {
        const int a = g_findOff[k] - rowOff;
        const int b = MinVal(rowLen, g_findOff[k] + g_findN - rowOff);
        if (b <= a) continue;
        RECT rr = { x0 + RichWidthTo(dc, line, rowOff, rowLen, kind, f0, c0, a),
                    y, x0 + RichWidthTo(dc, line, rowOff, rowLen, kind, f0, c0, b),
                    y + h };
        FillRect(dc, &rr, (k == g_findCur) ? g_brFindCur : g_brFindBg);
    }
}

static void DrawFindRects(HDC dc, const RECT& cr, int sliceStart, int len, int y)
{
    if (!g_findCount || !g_findOff) return;
    int lo = 0, hi = g_findCount - 1, first = g_findCount;
    while (lo <= hi) {
        const int mid = lo + ((hi - lo) >> 1);
        if (g_findOff[mid] >= sliceStart) { first = mid; hi = mid - 1; }
        else lo = mid + 1;
    }
    const int end = sliceStart + len;
    const int x0 = cr.left + 10;
    for (int k = first; k < g_findCount && g_findOff[k] < end; ++k) {
        int a = g_findOff[k] - sliceStart;
        if (a < 0) a = 0;
        int b = g_findOff[k] + g_findN - sliceStart;
        if (b > len) b = len;
        if (b <= a) continue;
        RECT rr = { x0 + a * g_charW, y, x0 + b * g_charW, y + g_lineH };
        FillRect(dc, &rr, (k == g_findCur) ? g_brFindCur : g_brFindBg);
    }
}

static void DrawFindBar(HDC dc, const RECT& cr)
{
    const int w = MinVal((cr.right - cr.left) - 20, MulDiv(300, g_dpi, 96));
    const int bh = MulDiv(26, g_dpi, 96);
    RECT r = { cr.left + ((cr.right - cr.left) - w) / 2, cr.top + 4,
               cr.left + ((cr.right - cr.left) - w) / 2 + w, cr.top + 4 + bh };
    FillRect(dc, &r, g_brFindBar);
    FrameRect(dc, &r, g_brBorder);
    WCHAR buf[160];
    if (g_findN) {
        if (g_findCount)
            swprintf_s(buf, L"\x2315 %s \x2014 %d / %d", g_find, g_findCur + 1, g_findCount);
        else
            swprintf_s(buf, L"\x2315 %s \x2014 0", g_find);
    } else {
        wcsncpy_s(buf, Tr(L"FindPh"), _TRUNCATE);
    }
    HFONT of = (HFONT)SelectObject(dc, g_fontStrip);
    COLORREF oc = SetTextColor(dc, ThemeFg());
    DrawTextW(dc, buf, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    SetTextColor(dc, oc);
    SelectObject(dc, of);
}

/* ---------- Excel-look sheet painter (frozen headers, gridlines, tabs) ---------- */

/* grid mode: a parsed spreadsheet drives the painter instead of the text rows */
static BOOL SheetMode()
{
    return g_sheet && g_sheet->names.size() && IsSheetPath(g_path);
}

/* the link text under a client point, or nullptr */
static const WCHAR* SheetLinkAt(HWND hwnd, POINT pt, const WCHAR** prefix)
{
    if (!SheetMode() || g_loading) return nullptr;
    const RECT cr = ContentRect(hwnd);
    const int si = MinVal(g_sheetIdx, 15);
    const int tabs = g_sheet->names.size() > 1 ? g_shTabH : 0;
    const int y = pt.y - cr.top, x = pt.x - cr.left;
    if (y <= g_shHeadH || x <= g_shGutW || y >= cr.bottom - cr.top - tabs || g_shRowH <= 0) return nullptr;
    const int data0 = g_sheet->firstRowNames ? 1 : 0;
    const int r = (y - g_shHeadH + g_scrollY) / g_shRowH + data0;
    const int sx = x - g_shGutW + g_scrollX;
    const int c = SheetColAt(sx);
    if (r < data0 || r >= g_sheet->Rows(si) || c < 0 || c >= g_colN[si]
        || c >= g_sheet->Cols(si, r)) return nullptr;
    const WCHAR* s = g_sheet->Cell(si, r, c);
    const int len = g_sheet->Len(si, r, c);
    *prefix = OoxCellLink(s, len);
    if (!*prefix) return nullptr;
    /* only the text itself is the link: the rest of the cell still selects it.
       WM_SETCURSOR fires per mouse move over the grid — use the cached
       measuring DC instead of a fresh GetDC per move. */
    return sx - g_colX[c] <= MeasureStr(s, g_fontCellLink) + MulDiv(8, g_dpi, 96) ? s : nullptr;
}

/* "A".."Z","AA".. */
static void SheetColName(size_t c, WCHAR* out, size_t cch)
{
    WCHAR buf[8];
    int n = 0;
    ++c;
    while (c && n < 7) { buf[n++] = (WCHAR)(L'A' + (c - 1) % 26); c = (c - 1) / 26; }
    for (int i = 0; i < n && (size_t)i < cch - 1; ++i) out[i] = buf[n - 1 - i];
    out[MinVal(n, (int)cch - 1)] = 0;
}

/* sheet tab at a content-relative x (-1 = none) */
/* regular-font width of each sheet tab, cached per load + DPI: paint and
   hit-test measured all 16 names with two GDI round trips per repaint */
static const SIZE* TabWidths()
{
    static SIZE w[16] = {};
    static unsigned long long gen = 0;
    static int dpi = 0;
    if (gen != g_loadGen || dpi != g_dpi) {
        HDC dc = GetDC(g_hwndViewer);
        HFONT of = dc ? (HFONT)SelectObject(dc, g_fontStrip) : nullptr;
        if (of && g_sheet) {
            const size_t n = g_sheet->names.size() < 16 ? g_sheet->names.size() : 16;
            for (size_t i = 0; i < n; ++i)
                GetTextExtentPoint32W(dc, g_sheet->names[i].c_str(),
                                      (int)g_sheet->names[i].size(), &w[i]);
            SelectObject(dc, of);
        }
        if (dc) ReleaseDC(g_hwndViewer, dc);
        gen = g_loadGen;
        dpi = g_dpi;
    }
    return w;
}

static int SheetTabAt(int x)
{
    if (g_sheet->names.size() <= 1) return -1;
    const SIZE* w = TabWidths();
    int at = 0, hit = -1;
    for (size_t i = 0; i < g_sheet->names.size() && i < 16; ++i) {
        const int tw = w[i].cx + MulDiv(28, g_dpi, 96);
        if (x >= at && x < at + tw) { hit = (int)i; break; }
        at += tw;
    }
    return hit;
}

/* ---------- rich document painter (Word / ODF / RTF) ----------
   The emitters tag heading lines (\x11 / \x12) and format runs (bold,
   italic, ...). Layout wraps by measured pixel width on the proportional
   Calibri ladder, so headings read like headings and paragraphs wrap like
   paragraphs instead of a monospace grid. */


static BOOL WordLike(const WCHAR* path)
{
    const OoxKind k = OoxKindForPath(path);
    return k == OOX_WORD || k == OOX_ODF_TEXT || k == OOX_RTF;
}

/* font ladder: base font per line kind x marker flag combos, cached */

static HFONT RichFont(int kind, UINT f)
{
    if (!g_fontRichCache[kind][f]) {
        LOGFONTW lf;
        if (!GetObjectW(kind == 1 ? g_fontH1 : kind == 2 ? g_fontH2 : g_fontDoc,
                        sizeof(lf), &lf))
            return g_fontDoc;
        if (f & 1) lf.lfWeight = FW_BOLD;
        if (f & 2) lf.lfItalic = TRUE;
        if (f & 4) lf.lfUnderline = TRUE;
        if (f & 8) lf.lfStrikeOut = TRUE;
        g_fontRichCache[kind][f] = CreateFontIndirectW(&lf);
    }
    return g_fontRichCache[kind][f] ? g_fontRichCache[kind][f] : g_fontDoc;
}

/* measured width of the visible chars [from, from+count) of a marked slice */
static int RichMeasure(HDC dc, const WCHAR* line, int kind, UINT f0, int color0,
                       int from, int count)
{
    UINT f = f0;
    int color = color0;
    int w = 0, seg = -1, segLen = 0, sf = 0, sc = 0;
    const auto flush = [&]() {
        if (!segLen) return;
        HFONT of = (HFONT)SelectObject(dc, RichFont(kind, (UINT)sf));
        SIZE sz;
        GetTextExtentPoint32W(dc, line + from + seg, segLen, &sz);
        w += sz.cx;
        SelectObject(dc, of);
        segLen = 0;
    };
    for (int i = 0; i < count; ++i) {
        const WCHAR c = line[from + i];
        if (StyledMark(c)) {
            flush();
            StyledApply(c, f, color);
            continue;
        }
        if (segLen && (f != (UINT)sf || color != sc)) flush();
        if (!segLen) { seg = i; sf = (int)f; sc = color; }
        ++segLen;
    }
    flush();
    return w;
}

/* paint one visual row at pixel y; widths come from the segment cache after
   the first paint of the row */
static void RichPaintRow(HDC dc, const RECT& cr, int y, const WCHAR* line, int rowOff,
                         int rowLen, int kind, UINT f0, int c0)
{
    int x = cr.left + MulDiv(12, g_dpi, 96);
    auto& ce = g_richCache[(size_t)rowOff % 96];
    if (RichCacheHit(rowOff, rowLen, kind, f0, c0)) {
        for (int k = 0; k < ce.nSeg; ++k) {
            const RichSeg& s = ce.s[k];
            HFONT of = (HFONT)SelectObject(dc, RichFont(kind, s.fi));
            SetTextColor(dc, s.col == 1 ? ThemeAccent() : s.col == 2 ? ThemeDim() : ThemeFg());
            TextOutW(dc, x, y, line + s.start, s.len);
            x += s.w;
            SelectObject(dc, of);
        }
        return;
    }
    RichSeg segs[32];
    const int nSeg = RichSegments(line, rowLen, f0, c0, segs, 32);
    if (nSeg <= 0) return;
    for (int k = 0; k < nSeg; ++k) {
        HFONT of = (HFONT)SelectObject(dc, RichFont(kind, segs[k].fi));
        SetTextColor(dc, segs[k].col == 1 ? ThemeAccent() : segs[k].col == 2 ? ThemeDim() : ThemeFg());
        TextOutW(dc, x, y, line + segs[k].start, segs[k].len);
        SIZE sz;
        GetTextExtentPoint32W(dc, line + segs[k].start, segs[k].len, &sz);
        segs[k].w = sz.cx;
        x += sz.cx;
        SelectObject(dc, of);
    }
    if (nSeg <= 24) { /* remember the widths for the next paint of this row */
        ce.off = rowOff; ce.len = rowLen; ce.kind = kind; ce.f0 = f0; ce.c0 = c0; ce.nSeg = nSeg;
        for (int k = 0; k < nSeg; ++k) ce.s[k] = segs[k];
    }
}

/* Excel tints the header cell of the active row/column with the green */
static COLORREF SelTint()
{
    const COLORREF g = ThemeSelBrd(), b = ThemeHeadBg();
    return RGB((GetRValue(g) * 2 + GetRValue(b) * 5) / 7,
               (GetGValue(g) * 2 + GetGValue(b) * 5) / 7,
               (GetBValue(g) * 2 + GetGValue(b) * 5) / 7);
}

static void PaintSheet(HDC mem, HWND hwnd, const RECT& cr, const PAINTSTRUCT& ps)
{
    (void)hwnd;
    /* a failed sheet-layout allocation left the geometry at zero: dividing by
       it would crash the paint path (TextBuildLayout bailed on g_colW) */
    if (g_shRowH <= 0) return;
    const int si = MinVal(g_sheetIdx, 15);
    const int rows = g_sheet->Rows(si);
    /* CSV/TSV: row 1 carries the field names and is pinned as the header */
    const BOOL names = g_sheet->firstRowNames && rows > 0;
    const int data0 = names ? 1 : 0;
    const int dataRows = MaxVal(0, rows - data0);
    const int cols = MinVal(g_colN[MinVal(g_sheetIdx, 15)], 60);
    const int viewW = cr.right - cr.left, viewH = cr.bottom - cr.top;
    const int tabs = g_sheet->names.size() > 1 ? g_shTabH : 0;
    const int bodyH = viewH - g_shHeadH - tabs;
    const int x0 = cr.left + g_shGutW, y0 = cr.top + g_shHeadH;
    const int pad = MulDiv(6, g_dpi, 96);
    const int trunc = g_sheet->trunc.size() > (size_t)g_sheetIdx ? g_sheet->trunc[(size_t)g_sheetIdx] : 0;
    const int rowsPix = dataRows * g_shRowH + (trunc ? g_shRowH : 0);
    /* body Y of a data-row index (header row is frozen, not in the body) */
    auto bodyY = [&](int r) { return y0 + (r - data0) * g_shRowH - g_scrollY; };

    RECT body = { x0, y0, cr.right, cr.bottom - tabs };
    FillRect(mem, &body, g_brBg);

    /* Excel shows the grid across the WHOLE viewport: rows and columns keep
       their letter/number/line past the used range (default width/height).
       Restrict cell work to rows touched by the current invalid rectangle;
       GDI already clips pixels, but without this bounds every cell was still
       formatted and measured on even a one-pixel hover repaint. */
    /* visR* are display-row indices (0 = first data row under the header) */
    const int r1v = (g_scrollY + bodyH) / g_shRowH + 1;
    const int dirtyTop = MaxVal(y0, ps.rcPaint.top);
    const int dirtyBottom = MinVal(cr.bottom - tabs, ps.rcPaint.bottom);
    int visR0 = 0, visR1 = 0;
    if (dirtyBottom > dirtyTop) {
        visR0 = MaxVal(0, (g_scrollY + dirtyTop - y0) / g_shRowH);
        visR1 = MinVal(r1v, (g_scrollY + dirtyBottom - y0 + g_shRowH - 1) / g_shRowH);
    }
    const int r0 = MaxVal(data0, visR0 + data0);
    const int r1 = MinVal(rows, MaxVal(r0, visR1 + data0));
    /* Alternating data-row tint (Excel table / banded rows) */
    if (g_brRowAlt) {
        for (int d = visR0; d < visR1 && d < dataRows; ++d) {
            if ((d & 1) == 0) continue;
            const int y = y0 + d * g_shRowH - g_scrollY;
            RECT rr = { x0, MaxVal(y0, y), cr.right, MinVal(cr.bottom - tabs, y + g_shRowH) };
            if (rr.bottom > rr.top) FillRect(mem, &rr, g_brRowAlt);
        }
    }
    const int c0 = SheetColAt(g_scrollX);
    int c1 = MinVal(cols, SheetColAt(g_scrollX + viewW - g_shGutW) + 2);
    const int defW = MulDiv(64, g_dpi, 96); /* Excel default column width */
    /* screen-space x of the first virtual column, kept (vx advances below in
       the old code and every consumer re-offset it differently) */
    const int vx0 = x0 + g_colX[MinVal(cols, 60)] - g_scrollX;
    int vcols = 0;
    while (vx0 + vcols * defW < cr.right && cols + vcols < 200) ++vcols;

    /* gridlines under everything, across the whole viewport like Excel */
    HGDIOBJ open = SelectObject(mem, g_penGrid);
    const int gridBottom = y0 + MinVal(r1v * g_shRowH, bodyH);
    for (int c = c0; c <= c1 && c <= cols; ++c) {
        const int x = x0 + g_colX[MinVal(c, 60)] - g_scrollX;
        if (x >= x0 && x <= cr.right) { MoveToEx(mem, x, y0, nullptr); LineTo(mem, x, gridBottom); }
    }
    for (int j = 0; j < vcols; ++j) { /* virtual columns past the used range */
        const int xx = vx0 + j * defW;
        if (xx >= x0 && xx <= cr.right) { MoveToEx(mem, xx, y0, nullptr); LineTo(mem, xx, gridBottom); }
    }
    for (int d = visR0; d <= visR1; ++d) {
        const int y = y0 + d * g_shRowH - g_scrollY;
        if (y >= y0 && y <= cr.bottom - tabs) { MoveToEx(mem, x0, y, nullptr); LineTo(mem, cr.right, y); }
    }

    /* Ctrl+F fills: the whole cell is the match (Excel behaviour); matches
       form a contiguous run per sheet, so two binary searches bound the loop */
    if (g_findCount && g_findOff) {
        int mf, ml;
        SheetMatchRun(g_sheetIdx, &mf, &ml);
        for (int k = mf; k < ml; ++k) {
            int sh2, r, c;
            if (!SheetCellAtOff(g_findOff[k], sh2, r, c)) continue;
            if (r < r0 || r >= r1 || c < c0 || c > c1) continue;
            if (names && r == 0) continue;
            const int cx = x0 + g_colX[MinVal(c, 60)] - g_scrollX;
            const int cy = bodyY(r);
            RECT rc = { cx + 1, cy + 1,
                        cx + g_colW[g_sheetIdx * 60 + MinVal(c, 59)] - 1, cy + g_shRowH - 1 };
            FillRect(mem, &rc, (k == g_findCur) ? g_brFindCur : g_brFindBg);
        }
    }

    /* cell text: clipped to the cell, overflowing into empty right neighbours
       exactly like Excel; numbers right-aligned */
    HFONT oF = (HFONT)SelectObject(mem, g_fontCell);
    COLORREF oTxt = SetTextColor(mem, ThemeFg());
    const UINT oAlign = SetTextAlign(mem, TA_TOP | TA_LEFT);
    UINT align = TA_LEFT;
    for (int r = r0; r < r1; ++r) {
        const int y = bodyY(r);
        const int ty = y + (g_shRowH - g_shTextH) / 2;
        for (int c = c0; c < c1 && c < cols; ++c) {
            if (c >= g_sheet->Cols(si, r)) continue;
            const WCHAR* s = g_sheet->Cell(si, r, c);
            const int len = g_sheet->Len(si, r, c);
            if (!len) continue;
            const int cx = x0 + g_colX[c] - g_scrollX;
            int cw = g_colW[g_sheetIdx * 60 + c];
            /* as in Excel, only text spills over empty neighbours; a number stays in its cell */
            /* parse-time flags (OoxSheet::flags): bit0 numeric, bit1 link — the
               painter used to rescan the cell text for both on every repaint */
            const size_t ci = (size_t)g_sheet->rowStart[si][r] + c;
            const unsigned fl = ci < g_sheet->flags.size() ? g_sheet->flags[ci] : 0;
            const UINT a = (fl & 1) ? TA_RIGHT : TA_LEFT;
            for (int c2 = c + 1; a == TA_LEFT && c2 < cols && cx + cw < cr.right &&
                 !g_sheet->Len(si, r, c2); ++c2)
                cw += g_colW[g_sheetIdx * 60 + c2];
            RECT rc = { cx + pad, y, cx + cw - 2, y + g_shRowH };
            if (rc.right <= rc.left) continue;
            if (a != align) { align = a; SetTextAlign(mem, TA_TOP | align); }
            const BOOL link = (fl & 2) != 0;
            if (link) {
                SelectObject(mem, g_fontCellLink);
                SetTextColor(mem, ThemeDark() ? RGB(0x6C, 0xB6, 0xFF) : RGB(0x05, 0x63, 0xC1));
            }
            ExtTextOutW(mem, align == TA_RIGHT ? rc.right : rc.left, ty, ETO_CLIPPED, &rc,
                        s, (UINT)MinVal(len, 1024), nullptr);
            if (link) {
                SelectObject(mem, g_fontCell);
                SetTextColor(mem, ThemeFg());
            }
        }
    }
    SetTextAlign(mem, oAlign);
    SetTextColor(mem, oTxt);

    /* active-cell border (Excel green) */
    if (g_penSel && g_selR >= data0 && g_selR < rows && g_selC >= 0 && g_selC < cols) {
        const int cx = x0 + g_colX[MinVal(g_selC, 60)] - g_scrollX;
        const int cy = bodyY(g_selR);
        const RECT rc = { cx, cy,
                          cx + g_colW[g_sheetIdx * 60 + MinVal(g_selC, 59)], cy + g_shRowH };
        if (rc.bottom > y0 && rc.top < cr.bottom - tabs && rc.right > x0 && rc.left < cr.right) {
            HGDIOBJ oo = SelectObject(mem, g_penSel);
            MoveToEx(mem, rc.left + 1, rc.top + 1, nullptr);     LineTo(mem, rc.right - 1, rc.top + 1);
            MoveToEx(mem, rc.right - 1, rc.top + 1, nullptr);    LineTo(mem, rc.right - 1, rc.bottom - 1);
            MoveToEx(mem, rc.right - 1, rc.bottom - 1, nullptr); LineTo(mem, rc.left + 1, rc.bottom - 1);
            MoveToEx(mem, rc.left + 1, rc.bottom - 1, nullptr);  LineTo(mem, rc.left + 1, rc.top + 1);
            SelectObject(mem, oo);
            RECT hd = { rc.right - MulDiv(7, g_dpi, 96), rc.bottom - MulDiv(7, g_dpi, 96), rc.right, rc.bottom };
            FillRect(mem, &hd, g_brSelFill);
        }
    }

    /* truncation hint: a dim ellipsis row under the last row */
    if (trunc) {
        RECT tr = { x0 + pad, y0 + dataRows * g_shRowH - g_scrollY, cr.right,
                    y0 + rowsPix - g_scrollY };
        HFONT oh = (HFONT)SelectObject(mem, g_fontUi);
        COLORREF oc = SetTextColor(mem, ThemeDim());
        DrawTextW(mem, L"\x2026", -1, &tr, DT_SINGLELINE | DT_VCENTER | DT_LEFT);
        SetTextColor(mem, oc);
        SelectObject(mem, oh);
    }

    /* header band + row-number gutter, frozen — drawn OVER the cells so
       overflowing text never leaks beneath them */
    RECT hbg = { cr.left, cr.top, cr.right, y0 };
    FillRect(mem, &hbg, g_brHeadBg);
    RECT gbg = { cr.left, cr.top, x0, cr.bottom - tabs };
    FillRect(mem, &gbg, g_brHeadBg);

    const BOOL hasSel = g_selR >= 0 && g_selR < rows && g_selC >= 0 && g_selC < cols;
    if (names) { /* field names in the frozen header (CSV/TSV/SQLite) — Excel-bold */
        SelectObject(mem, g_fontCellHead ? g_fontCellHead : g_fontCell);
        SetTextColor(mem, ThemeFg());
        for (int c = c0; c < c1 && c < cols; ++c) {
            if (c >= g_sheet->Cols(si, 0)) continue;
            RECT rc = { x0 + g_colX[c] - g_scrollX + pad, cr.top + 2,
                        x0 + g_colX[c] - g_scrollX + g_colW[g_sheetIdx * 60 + c] - 2, y0 - 2 };
            if (hasSel && c == g_selC) { RECT tr = rc; tr.left -= pad; tr.top -= 2; tr.right += 2; tr.bottom += 2; FillRect(mem, &tr, g_brSelTint); }
            DrawTextW(mem, g_sheet->Cell(si, 0, c), -1, &rc,
                      DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS);
        }
        SelectObject(mem, g_fontCell);
        SetTextColor(mem, ThemeDim());
    } else {
        SelectObject(mem, g_fontCell);
        SetTextColor(mem, ThemeDim());
        WCHAR lbl[8];
        for (int c = c0; c < c1 && c <= cols; ++c) { /* letters continue virtually */
            const int w = c < cols ? g_colW[g_sheetIdx * 60 + c] : defW;
            const int x = c < cols ? x0 + g_colX[c] - g_scrollX : vx0 + (c - cols) * defW;
            if (x > cr.right) break;
            SheetColName(c, lbl, 8);
            RECT rc = { x, cr.top, x + w, y0 };
            if (hasSel && c == g_selC) FillRect(mem, &rc, g_brSelTint);
            DrawTextW(mem, lbl, -1, &rc, DT_SINGLELINE | DT_CENTER | DT_VCENTER);
        }
    }
    WCHAR num[16];
    for (int d = visR0; d < visR1; ++d) { /* display rows; numbers continue virtually */
        const int y = y0 + d * g_shRowH - g_scrollY;
        if (y < y0 || y > cr.bottom - tabs) continue;
        const int r = d + data0;
        swprintf(num, 16, L"%d", names ? r : r + 1);
        RECT rc = { cr.left + 2, y, x0 - 4, y + g_shRowH };
        if (hasSel && r == g_selR) FillRect(mem, &rc, g_brSelTint);
        DrawTextW(mem, num, -1, &rc, DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
    }

    /* header separators (grid pen) + frame (border pen) */
    SelectObject(mem, g_penGrid);
    for (int c = c0 + 1; c <= cols + vcols; ++c) { /* incl. virtual columns */
        const int x = c <= cols ? x0 + g_colX[MinVal(c, 60)] - g_scrollX
                                : vx0 + (c - cols) * defW;
        if (x > x0 && x < cr.right) { MoveToEx(mem, x, cr.top + 3, nullptr); LineTo(mem, x, y0 - 3); }
    }
    for (int r = visR0 + 1; r < visR1; ++r) {
        const int y = y0 + r * g_shRowH - g_scrollY;
        if (y > y0 && y < cr.bottom - tabs) { MoveToEx(mem, cr.left + 3, y, nullptr); LineTo(mem, x0 - 3, y); }
    }
    SelectObject(mem, open);
    open = SelectObject(mem, g_penBorder);
    MoveToEx(mem, cr.left, y0, nullptr);        LineTo(mem, cr.right, y0);
    MoveToEx(mem, x0, cr.top, nullptr);         LineTo(mem, x0, cr.bottom - tabs);
    SelectObject(mem, open);

    /* sheet tabs (Excel: active tab raised with an accent underline) */
    if (g_sheet->names.size() > 1) {
        RECT tb = { cr.left, cr.bottom - tabs, cr.right, cr.bottom };
        FillRect(mem, &tb, g_brHeadBg);
        const SIZE* tw = TabWidths();
        int at = cr.left;
        for (size_t i = 0; i < g_sheet->names.size() && i < 16; ++i) {
            const BOOL act = (int)i == g_sheetIdx;
            SelectObject(mem, act ? g_fontStripB : g_fontStrip); /* active tab: bold */
            int w;
            if (act) {
                SIZE sz; /* bold runs wider: one measure per repaint stays */
                GetTextExtentPoint32W(mem, g_sheet->names[i].c_str(), (int)g_sheet->names[i].size(), &sz);
                w = sz.cx + MulDiv(28, g_dpi, 96);
            } else {
                w = tw[i].cx + MulDiv(28, g_dpi, 96);
            }
            RECT tr = { at, cr.bottom - tabs, at + w, cr.bottom };
            if (act) {
                FillRect(mem, &tr, g_brBg);
                RECT un = { at, cr.bottom - MulDiv(3, g_dpi, 96), at + w, cr.bottom };
                FillRect(mem, &un, g_brAccent);
            }
            SetTextColor(mem, act ? ThemeFg() : ThemeDim());
            RECT tr2 = tr;
            DrawTextW(mem, g_sheet->names[i].c_str(), -1, &tr2,
                      DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_END_ELLIPSIS);
            at += w;
            if (at > cr.right) break;
        }
        SetTextColor(mem, ThemeFg());
    }

    if (g_findOn) DrawFindBar(mem, cr);
    SelectObject(mem, oF);
}

/* Content area only — bars are drawn by Paint() after this. Only called when
   the dirty region actually touches the content area; the ps.rcPaint clip is
   already applied to mem. */
static void PaintContent(HDC mem, HWND hwnd, const RECT& cr, const PAINTSTRUCT& ps)
{
    if (g_loading && !g_cardNow) {
        /* blank until the preview is ready: placeholders only flickered */
    }
    else if (g_kind == K_HANDLER) {
        /* Under the host child, or alone while DoPreview runs. */
        if (PreviewActive()) {
            FillRect(mem, &cr, g_brBg ? g_brBg : (HBRUSH)GetStockObject(WHITE_BRUSH));
        } else if (g_bmp) {
            const int w = (int)(g_bmp->GetWidth()  * g_zoom);
            const int h = (int)(g_bmp->GetHeight() * g_zoom);
            int x = cr.left + ((cr.right - cr.left) - w) / 2 + g_scrollX;
            int y = cr.top  + ((cr.bottom - cr.top) - h) / 2 + g_scrollY;
            DrawImageFast(mem, cr, x, y, w, h);
        } else {
            FillRect(mem, &cr, g_brBg ? g_brBg : (HBRUSH)GetStockObject(WHITE_BRUSH));
            if (g_cardNow) DrawFallbackCard(mem, cr);
            else if (g_fontUi) {
                HFONT of = (HFONT)SelectObject(mem, g_fontUi);
                SetBkMode(mem, TRANSPARENT);
                SetTextColor(mem, ThemeDim());
                RECT tr = cr;
                DrawTextW(mem, L"Loading system preview\u2026", -1, &tr,
                          DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                SelectObject(mem, of);
            }
        }
    }
    else if (g_kind == K_PDF && g_pdf) {
        PdfPaint(g_pdf, mem, cr, g_dpi, &g_scrollX, &g_scrollY, hwnd);
    }
    else if (g_kind == K_FOLDER) {
        DrawList(mem, cr, ps.rcPaint);
    }
    else if (g_kind == K_DOC) { /* the desk behind the RichEdit page */
        SetDCBrushColor(mem, ThemeDark() ? RGB(40, 40, 40) : RGB(230, 230, 230));
        FillRect(mem, &cr, (HBRUSH)GetStockObject(DC_BRUSH));
        if (g_findOn) DrawFindBar(mem, cr);
    }
    else if (g_kind == K_FONT && g_privateFontLoaded) {
        SetDCBrushColor(mem, ThemeDark() ? RGB(40, 40, 40) : RGB(230, 230, 230));
        FillRect(mem, &cr, (HBRUSH)GetStockObject(DC_BRUSH));
        DrawFontPreview(mem, cr);
    }
    else if (g_kind == K_IMAGE && g_bmp) {
        const int w = (int)(g_bmp->GetWidth()  * g_zoom);
        const int h = (int)(g_bmp->GetHeight() * g_zoom);
        int x = cr.left + ((cr.right - cr.left) - w) / 2 + g_scrollX;
        int y = cr.top  + ((cr.bottom - cr.top) - h) / 2 + g_scrollY;
        DrawImageFast(mem, cr, x, y, w, h);
    }
    else if (SheetMode()) {
        if (g_layoutDirty) TextBuildLayout(hwnd);
        PaintSheet(mem, hwnd, cr, ps);
    }
    else if (g_kind == K_TEXT && g_txt && g_txtN > 0 && WordLike(g_path)) {
        if (g_layoutDirty) TextBuildLayout(hwnd);
        if (!g_richRows.empty()) {
            int lo = 0, hi = (int)g_richRows.size(); /* first visible row */
            while (lo < hi) {
                const int mid = lo + ((hi - lo) >> 1);
                if (g_richRows[mid].y + g_richRows[mid].h <= g_scrollY) lo = mid + 1;
                else hi = mid;
            }
            IntersectClipRect(mem, cr.left, cr.top, cr.right, cr.bottom);
            for (int k = lo; k < (int)g_richRows.size(); ++k) {
                const RichRow& rw = g_richRows[k];
                const int y = cr.top + rw.y - g_scrollY;
                if (y >= cr.bottom) break;
                if (y + rw.h < cr.top) continue;
                DrawFindRectsRich(mem, cr, g_txt, rw.off, rw.len, rw.kind, rw.f0, rw.c0, y, rw.h);
                RichPaintRow(mem, cr, y, g_txt + rw.off, rw.off, rw.len, rw.kind, rw.f0, rw.c0);
            }
            if (g_findOn) DrawFindBar(mem, cr);
        } else { /* layout failed: plain blob */
            RECT tr = { cr.left + 10, cr.top + 10 - g_scrollY, cr.right - 10, cr.bottom - 10 };
            DrawTextW(mem, g_txt, -1, &tr, DT_LEFT | DT_TOP | DT_NOPREFIX | DT_NOCLIP);
        }
    }
    else if (g_kind == K_TEXT && g_txt && g_txtN > 0) {
        if (g_layoutDirty) TextBuildLayout(hwnd);
        const int textDc = SaveDC(mem);
        HFONT ofTxt = (HFONT)SelectObject(mem, g_fontText);
        SetTextAlign(mem, TA_TOP | TA_LEFT);
        /* clip so scrolled lines never paint under the title / strip */
        IntersectClipRect(mem, cr.left, cr.top, cr.right, cr.bottom);
        if (g_lnN) {
            const int y0 = cr.top + 10 - g_scrollY;
            int row0 = 0;
            if (y0 < cr.top) row0 = (cr.top - y0) / g_lineH;
            const int rowsVis = (cr.bottom - cr.top) / g_lineH + 2;
            const int maxChars = (g_layoutW - 20 + g_scrollX) / MaxVal(1, g_charW) + 2;
            int li = 0, lo = 0, hi = g_lnN - 1; /* row0 → logical line */
            while (lo <= hi) {
                const int mid = lo + ((hi - lo) >> 1);
                if (g_lnRow[mid] <= row0) { li = mid; lo = mid + 1; }
                else hi = mid - 1;
            }
            for (int r = row0; r < g_rowsTotal && r < row0 + rowsVis; ++r) {
                const int ry = y0 + r * g_lineH;
                if (ry >= ps.rcPaint.bottom) break;
                if (ry + g_lineH < ps.rcPaint.top) continue; /* dirty region only */
                while (li + 1 < g_lnN && g_lnRow[li + 1] <= r) ++li;
                const int off = g_cpl ? (r - g_lnRow[li]) * g_cpl : 0;
                int end = (li + 1 < g_lnN) ? g_lnOff[li + 1] - 1 : (int)g_txtN;
                int len = end - (g_lnOff[li] + off);
                if (len <= 0) continue;
                if (g_cpl && len > g_cpl) len = g_cpl; /* wrapped row: its cpl chars only,
                    never the whole remaining line (a 2 MB minified line cost ~40 MB
                    of tokenize + text-out per frame before this clamp) */
                if (!g_cpl && len > maxChars) len = maxChars;
                const WCHAR* sl = g_txt + g_lnOff[li] + off;
                const int y = y0 + r * g_lineH;
                RECT fr = cr; OffsetRect(&fr, -g_scrollX, 0);
                DrawFindRects(mem, fr, g_lnOff[li] + off, len, y);
                const unsigned slot = (unsigned)li % _countof(g_runCache);
                CodeRunCacheEntry& ce = g_runCache[slot];
                /* tokenizer state at this visual row, computed by the layout
                   walk: continuation rows of a wrapped string / block comment
                   keep their colour regardless of the repaint order */
                BYTE st = (g_lnRowState && r < g_rowsTotal) ? g_lnRowState[r] : g_lnState[li];
                /* Reuse a previously tokenized slice when the same line is
                   still on screen (typical during scroll / partial invalidates). */
                const CodeRun* runs = nullptr;
                int nRuns = 0;
                CodeRun local[64];
                if (ce.line == li && ce.off == off && ce.len == len && ce.stIn == st) {
                    runs = ce.runs;
                    nRuns = ce.nRuns;
                } else {
                    nRuns = CodeRuns(g_code, sl, len, &st, local, 64);
                    runs = local;
                    ce.line = li; ce.off = off; ce.len = len; ce.stIn = st;
                    ce.nRuns = nRuns;
                    for (int k = 0; k < nRuns; ++k) ce.runs[k] = local[k];
                }
                for (int k = 0; k < nRuns; ++k) {
                    COLORREF cc = ThemeFg();
                    switch (runs[k].kind) {
                    case 1: cc = ThemeCodeKw();  break;
                    case 2: cc = ThemeCodeStr(); break;
                    case 3: cc = ThemeCodeCmt(); break;
                    case 4: cc = ThemeCodeNum(); break;
                    case 5: cc = ThemeCodePre(); break;
                    case 6: cc = ThemeCodeAdd(); break;
                    case 7: cc = ThemeCodeDel(); break;
                    }
                    SetTextColor(mem, cc);
                    TextOutW(mem, cr.left + 10 - g_scrollX + runs[k].start * g_charW, y,
                             sl + runs[k].start, runs[k].len);
                }
            }
            if (g_findOn) DrawFindBar(mem, cr);
        } else {
            /* layout failed (OOM) — plain blob fallback */
            RECT tr = { cr.left + 10, cr.top + 10 - g_scrollY, cr.right - 10, cr.bottom - 10 };
            DrawTextW(mem, g_txt, -1, &tr, DT_LEFT | DT_TOP | DT_NOPREFIX | DT_NOCLIP);
        }
        SelectObject(mem, ofTxt);
        SetTextAlign(mem, TA_LEFT | TA_TOP);
        RestoreDC(mem, textDc); /* drop the content clip, keep the dirty one */
    }
    else if (g_path[0]) {
        DrawFallbackCard(mem, cr);
    }
}

static void Paint(HWND hwnd)
{
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd, &ps);
    RECT rc; GetClientRect(hwnd, &rc);
    if (rc.right <= 0 || rc.bottom <= 0) { EndPaint(hwnd, &ps); return; }

    EnsurePaintGdi();

    HDC mem = g_back.Ensure(hdc, rc.right, rc.bottom);
    g_memDc = mem; /* panning scrolls the buffer in place */
    if (!mem) { EndPaint(hwnd, &ps); return; } /* GDI exhausted — skip frame */

    /* draw only what is dirty: hovering a bar no longer rescales the image or
       retokenizes the text (the back buffer keeps everything else) */
    const int saved = SaveDC(mem);
    IntersectClipRect(mem, ps.rcPaint.left, ps.rcPaint.top, ps.rcPaint.right, ps.rcPaint.bottom);
    FillRect(mem, &ps.rcPaint, g_brBg);
    SetBkMode(mem, TRANSPARENT);
    SetTextColor(mem, ThemeFg());

    RECT cr = ContentRect(hwnd);
    if (g_kind == K_TEXT && g_layoutDirty && (g_txt || g_sheet)) TextBuildLayout(hwnd);
    ClampScrolls(hwnd);

    /* When the IPreviewHandler host is live, never paint the content band —
       BitBlt onto the parent would cover the child even with WS_CLIPCHILDREN
       on some paths (full InvalidateRect after READY). */
    const BOOL handlerLive = (g_kind == K_HANDLER && PreviewActive());
    RECT hit;
    if (!handlerLive && IntersectRect(&hit, &cr, &ps.rcPaint))
        PaintContent(mem, hwnd, cr, ps);

    /* fullscreen: the metadata (old tooltip) rides at the bottom edge while
       the cursor moves — re-applied on every dirty band so scrolls never
       erase it */
    if (g_fs && g_fsBar) {
        TipsUpdate(hwnd);
        if (g_tipMeta[0]) {
            const int bh = MulDiv(28, g_dpi, 96);
            RECT bar = { cr.left, cr.bottom - bh, cr.right, cr.bottom };
            RECT vis;
            if (IntersectRect(&vis, &bar, &ps.rcPaint)) {
                FillRect(mem, &bar, g_brBg);
                RECT line = { bar.left, bar.top, bar.right, bar.top + 1 };
                FillRect(mem, &line, g_brBorder);
                SetTextColor(mem, ThemeDim());
                HFONT ofb = (HFONT)SelectObject(mem, g_fontTip);
                DrawTextW(mem, g_tipMeta, -1, &bar,
                    DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                SelectObject(mem, ofb);
            }
        }
    }

    /* bars only repaint when the dirty region actually covers them */
    if (!g_fs && ps.rcPaint.top < g_tbH + 1)
        DrawTitleBar(mem, hwnd);
    if (StripVisible() && ps.rcPaint.bottom > rc.bottom - g_stripH)
        DrawStrip(mem, hwnd);

    RestoreDC(mem, saved);

    /* Blit only the dirty region — hover invalidates just the bars.
       Keep the live preview-host child uncovered. */
    const int savedHdc = SaveDC(hdc);
    if (handlerLive)
        ExcludeClipRect(hdc, cr.left, cr.top, cr.right, cr.bottom);
    BitBlt(hdc, ps.rcPaint.left, ps.rcPaint.top,
           ps.rcPaint.right - ps.rcPaint.left, ps.rcPaint.bottom - ps.rcPaint.top,
           mem, ps.rcPaint.left, ps.rcPaint.top, SRCCOPY);
    RestoreDC(hdc, savedHdc);
    EndPaint(hwnd, &ps);
}

/* ---------- actions ---------- */

static void CopyPathToClipboard(HWND hwnd)
{
    if (!g_path[0] || !OpenClipboard(hwnd)) return;
    EmptyClipboard();
    size_t n = (wcslen(g_path) + 1) * 2;
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, n);
    if (g) {
        void* p = GlobalLock(g);
        if (p) {
            memcpy(p, g_path, n);
            GlobalUnlock(g);
            if (!SetClipboardData(CF_UNICODETEXT, g))
                GlobalFree(g); /* clipboard only owns it on success */
        } else {
            GlobalFree(g);
        }
    }
    CloseClipboard();
}

static void RevealInFolder(HWND hwnd)
{
    if (!g_path[0]) return;
    WCHAR params[LONG_PATH + 16];
    swprintf_s(params, L"/select,\"%s\"", g_path);
    ShellExecuteW(hwnd, L"open", L"explorer.exe", params, nullptr, SW_SHOWNORMAL);
}

static void TogglePin(HWND hwnd)
{
    g_pinned = !g_pinned;
    if (g_pinned && !IsZoomed(hwnd))
        GetWindowRect(hwnd, &g_pinRect);
    TipsUpdate(hwnd);
    InvalidateRect(hwnd, nullptr, FALSE);
}

static void RotateImage(HWND hwnd, BOOL right)
{
    if (g_kind != K_IMAGE || !g_bmp) return;
    /* GIF frames do not survive RotateFlip — stop the animation (non-destructive) */
    if (g_animN) {
        KillTimer(hwnd, IDT_ANIM);
        if (g_animDelays) { HeapFree(GetProcessHeap(), 0, g_animDelays); g_animDelays = nullptr; }
        g_animN = g_animI = 0;
    }
    g_bmp->RotateFlip(right ? Gdiplus::Rotate90FlipNone : Gdiplus::Rotate270FlipNone);
    ImageCacheDrop();
    FitToWindow(hwnd);
    InvalidateContent(hwnd);
}

/* Peek: Del → Recycle Bin, with confirm dialog + "don't warn again" */
static void DeleteCurrent(HWND hwnd)
{
    if (!g_path[0] || g_kind == K_FOLDER) return;

    WCHAR msg[512];
    swprintf_s(msg, Tr(L"DelMsg"), PathFindFileNameW(g_path));
    if (g_settings.ConfirmDelete) {
        INT btn = 0;
        BOOL chk = FALSE;
        TASKDIALOGCONFIG c = {};
        c.cbSize = sizeof(c);
        c.hwndParent = hwnd;
        c.pszWindowTitle = Tr(L"DelTitle");
        c.pszContent = msg;
        c.dwCommonButtons = TDCBF_YES_BUTTON | TDCBF_NO_BUTTON;
        c.pszVerificationText = Tr(L"DontWarn");
        c.pszMainIcon = TD_WARNING_ICON;
        c.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW; /* ESC = No */
        c.nDefaultButton = IDNO;
        g_uiHold = TRUE;
        TaskDialogIndirect(&c, &btn, nullptr, &chk); /* on failure btn stays 0: nothing is deleted */
        g_uiHold = FALSE;
        if (btn != IDYES) return;
        if (chk) { g_settings.ConfirmDelete = 0; SaveSettings(); }
    }

    /* IFileOperation first — the shell parses >260-char paths; the classic
       SHFileOperation stays as fallback */
    BOOL deleted = FALSE;
    {
        IFileOperation* fo = nullptr;
        IShellItem* psi = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL,
                                       IID_PPV_ARGS(&fo))) && fo) {
            fo->SetOperationFlags(FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT);
            if (SUCCEEDED(SHCreateItemFromParsingName(g_path, nullptr, IID_PPV_ARGS(&psi))) && psi) {
                fo->DeleteItem(psi, nullptr);
                if (SUCCEEDED(fo->PerformOperations())) {
                    BOOL aborted = TRUE;
                    fo->GetAnyOperationsAborted(&aborted);
                    deleted = !aborted;
                }
                psi->Release();
            }
            fo->Release();
        }
    }
    if (!deleted) {
        WCHAR from[LONG_PATH + 2] = {};
        wcsncpy_s(from, g_path, _TRUNCATE);
        SHFILEOPSTRUCTW op = {};
        op.hwnd = hwnd;
        op.wFunc = FO_DELETE;
        op.pFrom = from;
        op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT;
        if (SHFileOperationW(&op) != 0 || op.fAnyOperationsAborted) return;
    }
    int oldIdx = g_idx;

    if (g_customList) {
        /* dropped list: remove the entry in place, no folder rescan */
        if (oldIdx >= 0 && oldIdx < g_nFiles) {
            HeapFree(GetProcessHeap(), 0, g_files[oldIdx]);
            memmove(&g_files[oldIdx], &g_files[oldIdx + 1],
                    (size_t)(g_nFiles - oldIdx - 1) * sizeof(WCHAR*));
            --g_nFiles;
        }
        if (g_nFiles == 0) { ViewerHide(); return; }
        g_idx = MaxVal(0, MinVal(oldIdx, g_nFiles - 1));
    } else {
        /* rebuild strip: the next file now sits at the old index */
        CollectDirNamed(g_dir, nullptr);
        if (g_nFiles == 0) { ViewerHide(); return; }
        g_idx = MaxVal(0, MinVal(oldIdx, g_nFiles - 1));
    }
    WCHAR full[LONG_PATH];
    FileAt(g_idx, full, LONG_PATH);
    Load(full);
    SetTitleIfChanged(hwnd, PathFindFileNameW(g_path));
    TipsUpdate(hwnd);
    InvalidateRect(hwnd, nullptr, FALSE);
}

static void ExecButton(HWND hwnd, int id)
{
    switch (id) {
    case TB_PREV:  ViewerNav(-1); break;
    case TB_NEXT:  ViewerNav(+1); break;
    case TB_OPEN:  ShellExecuteW(hwnd, L"open", g_path, nullptr, nullptr, SW_SHOWNORMAL); break;
    case TB_PIN:   TogglePin(hwnd); break;
    case TB_DEL:   DeleteCurrent(hwnd); break;
    case TB_MIN:   ShowWindow(hwnd, SW_MINIMIZE); break;
    case TB_MAX:   SendMessageW(hwnd, WM_SYSCOMMAND,
                      IsZoomed(hwnd) ? SC_RESTORE : SC_MAXIMIZE, 0); break;
    case TB_CLOSE: ViewerHide(); break;
    }
}

static void DoZoomBtn(HWND hwnd, int id)
{
    if (id == ZB_IN) ZoomCenter(hwnd, 1.25);
    else if (id == ZB_OUT) ZoomCenter(hwnd, 1.0 / 1.25);
    else if (id == ZB_100) {
        g_zoom = 1.0; g_scrollX = g_scrollY = 0;
        if (g_kind == K_FONT) FontPreviewFontsReset();
        InvalidateContent(hwnd);
        InvalidateBarIfAny(hwnd);
    }
}

/* Ctrl+O: choose a file manually (dialog starts in the current folder) */
static void PickFileManually(HWND hwnd)
{
    static WCHAR file[LONG_PATH] = {};
    OPENFILENAMEW ofn = { sizeof(ofn) };
    ofn.hwndOwner = hwnd;
    ofn.hInstance = g_hInst;
    /* localized filter, double-NUL terminated */
    static WCHAR filter[160] = {};
    int n = swprintf_s(filter, Tr(L"AllFiles"));
    if (n > 0) {
        wcscpy_s(filter + n + 1, 160 - n - 1, L"*.*");
        filter[n + 4] = 0; /* end of the pattern pair */
        filter[n + 5] = 0; /* final terminator — buffer is static, clear stale data */
    }
    ofn.lpstrFilter = filter;
    ofn.lpstrFile = file;
    ofn.nMaxFile = LONG_PATH;
    ofn.lpstrInitialDir = g_dir[0] ? g_dir : nullptr;
    ofn.lpstrTitle = APP_NAME;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY
              | OFN_NOCHANGEDIR;
    g_uiHold = TRUE; /* the dialog steals focus — keep the preview open */
    BOOL ok = GetOpenFileNameW(&ofn);
    g_uiHold = FALSE;
    if (!ok || !file[0]) return;
    g_customList = FALSE; /* file picker replaces any dropped list */
    Load(file);
    SetTitleIfChanged(hwnd, PathFindFileNameW(g_path));
    InvalidateRect(hwnd, nullptr, FALSE);
}

/* F11: fullscreen — content only, no chrome, previous placement restored */
static void ToggleFullscreen(HWND hwnd)
{
    if (!g_fs) {
        HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi = { sizeof(mi) };
        if (!GetMonitorInfoW(mon, &mi)) return;
        g_fsPrev.length = sizeof(g_fsPrev);
        if (!GetWindowPlacement(hwnd, &g_fsPrev)) return;
        DWORD st = (DWORD)GetWindowLongPtrW(hwnd, GWL_STYLE);
        SetWindowLongPtrW(hwnd, GWL_STYLE,
            st & ~(WS_THICKFRAME | WS_CAPTION | WS_SYSMENU
                   | WS_MINIMIZEBOX | WS_MAXIMIZEBOX));
        g_fs = TRUE;
        SetWindowPos(hwnd, HWND_TOPMOST,
            mi.rcMonitor.left, mi.rcMonitor.top,
            mi.rcMonitor.right - mi.rcMonitor.left,
            mi.rcMonitor.bottom - mi.rcMonitor.top,
            SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
    } else {
        DWORD st = (DWORD)GetWindowLongPtrW(hwnd, GWL_STYLE);
        SetWindowLongPtrW(hwnd, GWL_STYLE,
            st | WS_THICKFRAME | WS_CAPTION | WS_SYSMENU
              | WS_MINIMIZEBOX | WS_MAXIMIZEBOX);
        g_fs = FALSE;
        if (g_fsBar) { g_fsBar = FALSE; KillTimer(hwnd, IDT_FSBAR); }
        SetWindowPlacement(hwnd, &g_fsPrev);
        SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED
            | SWP_NOACTIVATE);
    }
    TipsUpdate(hwnd);
    InvalidateRect(hwnd, nullptr, FALSE);
}

/* ---------- context menu ---------- */

static void ShowContextMenu(HWND hwnd)
{
    POINT pt; GetCursorPos(&pt);
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, L"4Peek");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_OPEN, Tr(L"OpenFile"));
    AppendMenuW(m, MF_STRING, IDM_PICK, Tr(L"PickFile"));
    if (g_kind == K_IMAGE && g_bmp) {
        AppendMenuW(m, MF_STRING, IDM_COPYIMG, Tr(L"CopyImage"));
        AppendMenuW(m, MF_STRING, IDM_ROTL, Tr(L"RotLeft"));
        AppendMenuW(m, MF_STRING, IDM_ROTR, Tr(L"RotRight"));
    }
    AppendMenuW(m, MF_STRING, IDM_COPY, Tr(L"CopyPath"));
    AppendMenuW(m, MF_STRING, IDM_REVEAL, Tr(L"Reveal"));
    if (g_kind != K_FOLDER && g_path[0])
        AppendMenuW(m, MF_STRING, IDM_DEL, Tr(L"Delete"));
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (g_pinned ? MF_CHECKED : 0), IDM_PIN, Tr(L"Pin"));
    AppendMenuW(m, MF_STRING | (g_fs ? MF_CHECKED : 0), IDM_FULL, Tr(L"Fullscreen"));
    if (g_kind == K_TEXT)
        AppendMenuW(m, MF_STRING | (g_wrap ? MF_CHECKED : 0), IDM_WRAP, Tr(L"Wrap"));
    if (g_kind == K_TEXT || g_kind == K_DOC)
        AppendMenuW(m, MF_STRING, IDM_FIND, Tr(L"Find"));
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, Tr(L"KeyClose"));
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, Tr(L"KeyNav"));
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, Tr(L"KeyScroll"));
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, Tr(L"KeyNavAlt"));
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, Tr(L"KeyZoomW"));
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, Tr(L"KeyZoomK"));
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, Tr(L"KeyPan"));
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, Tr(L"KeyCopy"));
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, Tr(L"KeyReveal"));
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, Tr(L"KeyOpen"));
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, Tr(L"KeyDelete"));
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, Tr(L"KeyWrap"));
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, Tr(L"KeyRotate"));
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, Tr(L"KeyFind"));
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, Tr(L"KeyPick"));
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, Tr(L"KeyFull"));
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_CLOSE, Tr(L"Close"));

    g_uiHold = TRUE;
    int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
    g_uiHold = FALSE;
    DestroyMenu(m);
    switch (cmd) {
    case IDM_OPEN:    ShellExecuteW(hwnd, L"open", g_path, nullptr, nullptr, SW_SHOWNORMAL); break;
    case IDM_PICK:    PickFileManually(hwnd); break;
    case IDM_COPY:    CopyPathToClipboard(hwnd); break;
    case IDM_COPYIMG: CopyBitmapToClipboard(hwnd, g_bmp); break;
    case IDM_ROTL:    RotateImage(hwnd, FALSE); break;
    case IDM_ROTR:    RotateImage(hwnd, TRUE); break;
    case IDM_REVEAL:  RevealInFolder(hwnd); break;
    case IDM_DEL:     DeleteCurrent(hwnd); break;
    case IDM_PIN:     TogglePin(hwnd); break;
    case IDM_FULL:    ToggleFullscreen(hwnd); break;
    case IDM_WRAP:    g_wrap = !g_wrap; TextInvalidateLayout(); InvalidateRect(hwnd, nullptr, FALSE); break;
    case IDM_FIND:    g_findOn = TRUE; FindSchedule(hwnd); InvalidateRect(hwnd, nullptr, FALSE); break;
    case IDM_CLOSE:   ViewerHide(); break;
    }
}

/* ---------- load plumbing ---------- */

static void ApplyLoadResult(LoadResult* r)
{
    if (!r) return;
    if (r->gen != LoadGeneration()) {
        FreeLoadResult(r); /* same teardown, including the worker's preDib */
        return;
    }
    g_loading = FALSE;
    g_kind = r->kind;
    if (r->fontAdded) {
        g_privateFontLoaded = TRUE;
        wcsncpy_s(g_privateFontPath, r->path, _TRUNCATE);
        wcsncpy_s(g_privateFontFamily, r->fontFamily, _TRUNCATE);
        r->fontAdded = FALSE; /* ownership transferred to the viewer */
    }
    if (g_bmp != r->bmp) delete g_bmp;
    g_bmp = r->bmp;
    if (g_preDib) { DeleteObject(g_preDib); g_preDib = nullptr; }
    g_preDib = r->preDib; r->preDib = nullptr;
    g_preW = r->preW; g_preH = r->preH; g_preSrc = g_bmp;
    g_pdf = r->pdf;
    if (g_kind == K_PDF && g_pdf)
        g_scrollY = PdfStartScrollY(g_pdf, r->pdfW); /* skip white covers */
    g_txt = r->txt;
    g_txtN = r->txtN;
    wcsncpy_s(g_fmtInfo, r->fmt, _TRUNCATE);
    g_sheet = r->sheet;
    r->sheet = nullptr;
    g_sheetIdx = 0;
    g_selR = g_selC = -1;
    g_vinfo = r->vinfo;
    g_det = r->det;
    g_meta = r->meta;
    g_pe = r->pe;
    BuildTitleExtra();
    if (g_hwndViewer) InvalidateTitleBand(g_hwndViewer);
    /* adopt precomputed text layout from the worker */
    if (r->lnOff && r->lnN > 0) {
        TextFreeLayoutPool();
        g_lnOff = r->lnOff; r->lnOff = nullptr;
        g_lnState = r->lnState; r->lnState = nullptr;
        g_lnN = r->lnN;
        g_lnCap = r->lnCap;
        g_layoutReady = TRUE;
        g_layoutDirty = TRUE; /* still need font metrics + row map on UI */
    } else {
        g_layoutReady = FALSE;
        if (r->lnOff) HeapFree(GetProcessHeap(), 0, r->lnOff);
        if (r->lnState) HeapFree(GetProcessHeap(), 0, r->lnState);
    }
    if (r->rtf) {
        g_docPageTw = r->pageTw; g_docMarTw = r->marTw;
        /* hand the RTF to the next message pass: the placeholder paints now
           (ContentLoaded below), and the stream-in — which decodes every
           picture — stops blocking the UI thread on image-heavy documents */
        g_docRtf = (char*)r->rtf;
        g_docRtfN = r->rtfN;
        r->rtf = nullptr; /* ownership moved; FreeLoadResult's rtf is gone */
        /* a failed post would strand g_docRtf until the next DocDestroy — the
           window is going away, free it here instead */
        if (!g_hwndViewer || !PostMessageW(g_hwndViewer, WM_DOC_CREATE, 0, 0)) {
            HeapFree(GetProcessHeap(), 0, g_docRtf);
            g_docRtf = nullptr;
            g_docRtfN = 0;
        }
    }
    HeapFree(GetProcessHeap(), 0, r);
    /* Native decode failed but a provider exists: try the system handler once.
       forceCard results never land here as K_HANDLER. */
    if (g_kind == K_HANDLER && !g_wantHandler && g_hwndViewer) {
        g_wantHandler = TRUE;
        g_cardNow = FALSE;
        PreviewWarm(g_path);
        SetTimer(g_hwndViewer, IDT_HANDLER, 30, nullptr);
    }
    ContentLoaded(g_hwndViewer);
}

/* Cache Shell type icons by extension. SHGFI_USEFILEATTRIBUTES asks only for
   the registered file-type icon; it does not read the file or wake cloud/AV I/O. */
struct PreviewIconPair { HICON smallIcon = nullptr; HICON largeIcon = nullptr; };
static std::unordered_map<std::wstring, PreviewIconPair> g_previewIconCache;

static void SetViewerFileIcon(HWND hwnd, const WCHAR* path, BOOL lister)
{
    HICON smallIcon = nullptr, largeIcon = nullptr;
    if (lister) {
        /* LoadIcon returns a shared resource handle: theme GDI refreshes may
           destroy g_ico16, so never use that owned paint icon for WM_SETICON. */
        smallIcon = LoadIconW(g_hInst, MAKEINTRESOURCEW(IDI_4PEEK));
        largeIcon = smallIcon;
    } else if (!path || !*path) {
        smallIcon = LoadIconW(nullptr, IDI_APPLICATION);
        largeIcon = smallIcon;
    } else {
        const WCHAR* ext = PathFindExtensionW(path);
        std::wstring key = (ext && *ext) ? ext : L"";
        for (auto& ch : key) ch = FoldCh(ch);
        auto it = g_previewIconCache.find(key);
        if (it == g_previewIconCache.end()) {
            PreviewIconPair pair;
            SHFILEINFOW si = {};
            if (SHGetFileInfoW(path, FILE_ATTRIBUTE_NORMAL, &si, sizeof(si),
                SHGFI_ICON | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES)) pair.smallIcon = si.hIcon;
            si = {};
            if (SHGetFileInfoW(path, FILE_ATTRIBUTE_NORMAL, &si, sizeof(si),
                SHGFI_ICON | SHGFI_LARGEICON | SHGFI_USEFILEATTRIBUTES)) pair.largeIcon = si.hIcon;
            it = g_previewIconCache.emplace(key, pair).first;
        }
        smallIcon = it->second.smallIcon;
        largeIcon = it->second.largeIcon;
        if (!smallIcon) smallIcon = LoadIconW(nullptr, IDI_APPLICATION);
        if (!largeIcon) largeIcon = smallIcon ? smallIcon : LoadIconW(nullptr, IDI_APPLICATION);
    }
    g_fileIconSmall = smallIcon;
    if (hwnd) {
        SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)largeIcon);
        SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)smallIcon);
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

/* Paint the final frame while still cloaked, then let DWM compose it: the
   window appears once, already at its size and with its picture. */
static void Reveal(HWND hwnd)
{
    if (!g_cloaked || !hwnd) return;
    g_cloaked = FALSE;
    KillTimer(hwnd, IDT_REVEAL);
    RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
    const BOOL off = FALSE;
    DwmSetWindowAttribute(hwnd, 13 /* DWMWA_CLOAK */, &off, sizeof(off));
}

/* One place for everything that happens once content is on screen. */
static void ContentLoaded(HWND hwnd)
{
    /* a new bitmap may reuse the old address. Only the painted cache: the
       worker's pre-scaled DIB belongs to this content (FreeContent drops it) */
    g_scaled.Drop();
    if (!hwnd) return;
    g_loading = FALSE;
    SetViewerFileIcon(hwnd, g_path, g_kind == K_FOLDER);
    SetupAnim(hwnd);
    if (!g_layoutReady)
        TextInvalidateLayout();
    KickPrefetch();
    AutoFitWindow(hwnd);
    /* IPreviewHandler: the Load() timer is often killed by WM_WARM_READY while
       g_kind is still the temporary K_FALLBACK set during the worker wait.
       Re-arm here once the result is actually K_HANDLER, or the pane stays
       blank forever after F4. */
    if (g_wantHandler && g_kind == K_HANDLER &&
        !PreviewActive() && !PreviewStarting()) {
        SetTimer(hwnd, IDT_HANDLER, 30, nullptr);
    }
    TipsUpdate(hwnd);
    InvalidateRect(hwnd, nullptr, FALSE);
    /* one paint now — avoids a blank frame then a late layout hitch */
    if (g_kind == K_TEXT && (g_txt || g_sheet))
        UpdateWindow(hwnd);
    else if (g_kind == K_HANDLER)
        UpdateWindow(hwnd); /* show placeholder before DoPreview blocks */
    Reveal(hwnd);
}

static void FreeList()
{
    if (g_list) { HeapFree(GetProcessHeap(), 0, g_list); g_list = nullptr; }
    g_listN = 0;
    g_listSel = g_listHot = -1;
}

static bool ReadAtFile(void* ctx, unsigned long long off, void* dst, size_t n)
{
    return FileReadAtCached(ctx, off, dst, n);
}

/* Folder card (Zen-Peek / Peek): enumerate up to 256 entries + counts. */
static void LoadFolderCard(const WCHAR* path)
{
    g_listZip = FALSE;
    g_kind = K_FOLDER;
    g_loading = FALSE;
    /* the film strip and the arrows stay live while a folder is previewed:
       the navigation list is this folder's parent, anchored on this folder */
    CollectDir(path);

    const int cap = 2000;
    FolderEntry* fe = (FolderEntry*)HeapAlloc(GetProcessHeap(), 0, /* not zeroed: only used slots are touched */
                                              cap * sizeof(FolderEntry));
    if (!fe) { ContentLoaded(g_hwndViewer); return; }
    const int n = CollectFolderEntries(path, fe, cap, &g_fldTrunc);

    g_list = (ListEntry*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                   MaxVal(n, 1) * sizeof(ListEntry));
    if (!g_list) { HeapFree(GetProcessHeap(), 0, fe); ContentLoaded(g_hwndViewer); return; }
    ULONGLONG bytes = 0;
    g_fldFiles = 0; g_fldDirs = 0;
    for (int i = 0; i < n; ++i) {
        ListEntry* e = &g_list[g_listN];
        wcsncpy_s(e->name, fe[i].name, _TRUNCATE);
        e->size = fe[i].size;
        e->mtime = fe[i].modified;
        e->isDir = fe[i].isDir;
        if (e->isDir) ++g_fldDirs;
        else { ++g_fldFiles; bytes += e->size; }
        ++g_listN;
    }
    HeapFree(GetProcessHeap(), 0, fe);
    WCHAR szS[64];
    FormatSizeW(bytes, szS, 64);
    swprintf_s(g_fldHdr, Tr(L"FolderNav"),
               (unsigned long long)g_fldFiles, (unsigned long long)g_fldDirs, szS);
    if (g_fldTrunc) {
        WCHAR tt[160];
        swprintf_s(tt, Tr(L"ListTrunc"), cap);
        wcsncat_s(g_fldHdr, tt, _TRUNCATE);
    }
    if (bytes)
        swprintf_s(g_fmtInfo, L"%s", szS);
    else
        g_fmtInfo[0] = 0;
    BuildTitleExtra();
    ListPrepare();
    ContentLoaded(g_hwndViewer);
}

/* ZIP family: same list, entries straight from the central directory */
static void LoadZipCard(const WCHAR* path)
{
    g_kind = K_FOLDER;
    g_loading = FALSE;
    g_listZip = TRUE;
    FreeList();

    WCHAR lp[LONG_PATH];
    ToLongPath(path, lp, LONG_PATH);
    HANDLE h = CreateFileW(lp, GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS, nullptr);
    /* ISO/CHM feed the very same lister shape as ZIP (OoxZipEntry); only the
       walker differs */
    const WCHAR* arcExt = PathFindExtensionW(path);
    const BOOL isoArc = arcExt && !_wcsicmp(arcExt, L".iso");
    const BOOL chmArc = arcExt && !_wcsicmp(arcExt, L".chm");
    std::vector<OoxZipEntry> v;
    if (h != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER sz;
        if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0) {
            FileReadCache cache = {};
            if (FileReadCacheInit(&cache, h, (unsigned long long)sz.QuadPart)) {
                if (isoArc) OoxIsoEntries(ReadAtFile, &cache, (unsigned long long)sz.QuadPart, v);
                else if (chmArc) OoxChmEntries(ReadAtFile, &cache, (unsigned long long)sz.QuadPart, v);
                else OoxZipEntriesPath(path, ReadAtFile, &cache, (unsigned long long)sz.QuadPart, v);
                FileReadCacheDestroy(&cache);
            } else {
                /* Allocation failure: retain correct behaviour without caching. */
                auto raw = [](void* c, unsigned long long off, void* dst, size_t n) -> bool {
                    LARGE_INTEGER p; p.QuadPart = (LONGLONG)off;
                    if (!SetFilePointerEx((HANDLE)c, p, nullptr, FILE_BEGIN)) return false;
                    BYTE* b = (BYTE*)dst; size_t done = 0;
                    while (done < n) { DWORD got = 0; DWORD ask = (DWORD)MinVal(n - done, (size_t)MAXDWORD);
                        if (!ReadFile((HANDLE)c, b + done, ask, &got, nullptr) || !got) return false; done += got; }
                    return true;
                };
                if (isoArc) OoxIsoEntries(raw, h, (unsigned long long)sz.QuadPart, v);
                else if (chmArc) OoxChmEntries(raw, h, (unsigned long long)sz.QuadPart, v);
                else OoxZipEntriesPath(path, raw, h, (unsigned long long)sz.QuadPart, v);
            }
        }
        CloseHandle(h);
    }
    if (v.empty()) { g_kind = K_FALLBACK; QueueCard(path); return; }

    const int cap = 2000;
    g_list = (ListEntry*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                   MinVal(v.size(), (size_t)cap) * sizeof(ListEntry));
    if (!g_list) { ContentLoaded(g_hwndViewer); return; }
    ULONGLONG bytes = 0;          /* listed children (header) */
    ULONGLONG archBytes = 0;      /* whole archive uncompressed (title bar) */
    for (size_t i = 0; i < v.size(); ++i)
        if (!v[i].isDir) archBytes += v[i].size;
    g_fldFiles = 0; g_fldDirs = 0;
    /* only the direct children of g_zipDir; folders may have no entry of their own */
    const size_t pl = wcslen(g_zipDir);
    std::set<std::wstring> seen;
    BOOL more = FALSE;
    for (size_t i = 0; i < v.size(); ++i) {
        if (v[i].name.compare(0, pl, g_zipDir) || v[i].name.size() <= pl) continue;
        std::wstring n = v[i].name.substr(pl);
        const size_t slash = n.find(L'/');
        const BOOL dir = slash != std::wstring::npos || v[i].isDir;
        if (slash != std::wstring::npos) n.resize(slash);
        if (n.empty() || (dir && !seen.insert(n).second)) continue;
        if (g_listN >= cap) { more = TRUE; break; }
        ListEntry* e = &g_list[g_listN];
        e->isDir = dir;
        wcsncpy_s(e->name, n.c_str(), _TRUNCATE);
        e->size = dir ? 0 : v[i].size;
        DosDateTimeToFileTime(v[i].dosDate, v[i].dosTime, &e->mtime);
        if (e->isDir) ++g_fldDirs;
        else { ++g_fldFiles; bytes += e->size; }
        ++g_listN;
    }

    swprintf_s(g_fldHdr, L"%llu %s", (unsigned long long)g_listN, Tr(L"Items"));
    if (more) {
        WCHAR tt[160];
        swprintf_s(tt, Tr(L"ListTrunc"), cap);
        wcsncat_s(g_fldHdr, tt, _TRUNCATE);
    }
    /* Archive: compressed (on-disk) + uncompressed total of listed members */
    {
        WCHAR comp[48] = {}, uncomp[48] = {};
        if (g_meta.valid && g_meta.size) FormatSizeW(g_meta.size, comp, _countof(comp));
        if (archBytes) FormatSizeW(archBytes, uncomp, _countof(uncomp));
        if (comp[0] && uncomp[0])
            swprintf_s(g_fmtInfo, L"%s \u2192 %s", comp, uncomp);
        else if (uncomp[0])
            swprintf_s(g_fmtInfo, L"%s", uncomp);
        else if (comp[0])
            wcsncpy_s(g_fmtInfo, comp, _TRUNCATE);
        else
            g_fmtInfo[0] = 0;
    }
    BuildTitleExtra();
    ListPrepare();
    ContentLoaded(g_hwndViewer);
}

static void Load(const WCHAR* path, Gdiplus::Bitmap* preBmp,
                 WCHAR* preTxt, size_t preTxtN, Kind preKind)
{
    InterlockedIncrement(&g_loadGen);
    FreeContent();
    g_loading = TRUE;
    PdfDoc* prePdf = nullptr; /* adopted from g_pfPdf below for PDF neighbors */

    /* the ownership of the prefetch result moved here with the call: every
       early return below must free it or one decoded image + text leak */
    auto dropPre = [&]() {
        if (prePdf) { PdfClose(prePdf); prePdf = nullptr; }
        delete preBmp; preBmp = nullptr;
        if (preTxt) { HeapFree(GetProcessHeap(), 0, preTxt); preTxt = nullptr; }
        preKind = K_NONE;
    };

    if (!path || !path[0]) { dropPre(); g_loading = FALSE; return; }
    /* comic ZIP: the page position only survives when the same file reloads */
    if (_wcsicmp(path, g_path)) g_cbzPage = 0;
    wcsncpy_s(g_path, path, _TRUNCATE);

    WCHAR lpa[LONG_PATH];
    if (!ToLongPath(path, lpa, LONG_PATH)) {
        dropPre();
        g_kind = K_FALLBACK;
        g_loading = FALSE;
        if (g_hwndViewer) InvalidateRect(g_hwndViewer, nullptr, FALSE);
        return;
    }
    WIN32_FILE_ATTRIBUTE_DATA fa = {};
    const BOOL haveMeta = GetFileAttributesExW(lpa, GetFileExInfoStandard, &fa);
    const DWORD attr = haveMeta ? fa.dwFileAttributes : INVALID_FILE_ATTRIBUTES;
    if (!haveMeta) {
        dropPre();
        g_kind = K_FALLBACK;
        g_loading = FALSE;
        if (g_hwndViewer) InvalidateRect(g_hwndViewer, nullptr, FALSE);
        return;
    }
    FileMeta currentMeta = {};
    currentMeta.size = ((ULONGLONG)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
    currentMeta.created = fa.ftCreationTime;
    currentMeta.accessed = fa.ftLastAccessTime;
    currentMeta.modified = fa.ftLastWriteTime;
    currentMeta.attributes = fa.dwFileAttributes;
    currentMeta.valid = TRUE;
    g_meta = currentMeta;

    const BOOL isLister = (attr & FILE_ATTRIBUTE_DIRECTORY) || IsZipListPath(path);
    SetViewerFileIcon(g_hwndViewer, path, isLister);
    if (attr & FILE_ATTRIBUTE_DIRECTORY) {
        dropPre();
        LoadFolderCard(path);
        return;
    }
    if (IsZipListPath(path)) {
        dropPre();
        CollectDir(path);
        g_zipDir[0] = 0;
        LoadZipCard(path);
        return;
    }

    Kind kind = DetectKind(path);
    if (_wcsicmp(path, g_fullPath)) g_fullPath[0] = 0;
    else if (HasPreviewHandler(path)) kind = K_HANDLER;
    g_handlerDefers = 0;
    g_wantHandler = (kind == K_HANDLER);

    /* Handler formats (PDF/Office): start the surrogate + handler DLL on a
       worker NOW, in parallel with the placeholder thumbnail — the real host
       start then finds prevhost.exe already running, and the first preview of
       a type no longer pays start-up synchronously on the UI thread. */
    if (kind == K_HANDLER) PreviewWarm(path);

    /* Text and documents: the large per-monitor size. Sized before
       decoding so the content is laid out only once. */
    HWND hv = g_hwndViewer;
    if ((kind == K_TEXT || kind == K_HANDLER || kind == K_PDF || kind == K_FONT) && hv && !g_pinned && !g_fs && !IsZoomed(hv) && !IsIconic(hv)) {
        const RECT wr = MonitorWindowRect(MonitorFromWindow(hv, MONITOR_DEFAULTTONEAREST));
        SetWindowPos(hv, nullptr, wr.left, wr.top, wr.right - wr.left, wr.bottom - wr.top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }

    /* Handler start: almost at once for a single step; while an arrow is held
       it waits, so one DoPreview per file is never queued (FreeContent kills
       the timer on every navigation). */
    static ULONGLONG lastLoad = 0;
    const ULONGLONG now = GetTickCount64();
    if (g_wantHandler && hv)
        SetTimer(hv, IDT_HANDLER, now - lastLoad < 300 ? 450 : 35, nullptr);
    lastLoad = now;

    /* Peekie cache hit: the prefetched neighbor is already decoded */
    if (kind == K_PDF && g_pfPdf && !_wcsicmp(g_pfPath, path)) {
        prePdf = g_pfPdf; g_pfPdf = nullptr; g_pfPath[0] = 0; preKind = K_PDF;
    }
    if (preBmp || preTxt || prePdf) {
        g_pdf = prePdf;
        g_kind = preKind;
        if (g_kind == K_PDF && g_pdf) {
            /* same width formula the real load uses (r does not exist yet) */
            RECT cr = { 0, 0, 900, 700 };
            if (hv) { MetricsUpdate(hv); cr = ContentRect(hv); }
            g_scrollY = PdfStartScrollY(g_pdf, PdfPageWidth(cr, g_dpi));
        }
        g_bmp = preBmp;
        if (preBmp && g_pfDib) { /* FreeContent() above emptied g_preDib */
            g_preDib = g_pfDib; g_preW = g_pfDibW; g_preH = g_pfDibH; g_preSrc = preBmp;
        } else if (g_pfDib) DeleteObject(g_pfDib);
        g_pfDib = nullptr;
        g_txt = preTxt;
        g_txtN = preTxtN;
        g_pfBmp = nullptr;
        g_pfTxt = nullptr;
        g_pfTxtN = 0;
        g_pfKind = K_NONE;
        g_pfPath[0] = 0;
        g_meta = currentMeta; /* same stat as the file-kind check above */
        ContentLoaded(g_hwndViewer);
        return;
    }

    LoadResult* r = (LoadResult*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(LoadResult));
    if (!r) {
        g_kind = kind;
        g_loading = FALSE;
        return;
    }
    r->gen = LoadGeneration();
    r->kind = kind;
    r->meta = currentMeta;
    ImageFitBox(&r->fitW, &r->fitH);
    if (kind == K_PDF) {
        RECT cr = { 0, 0, 900, 700 };
        if (hv) { MetricsUpdate(hv); cr = ContentRect(hv); }
        r->pdfW = PdfPageWidth(cr, g_dpi);
    }
    wcsncpy_s(r->path, path, _TRUNCATE);

    /* the content area stays blank until the worker finishes */
    g_kind = K_FALLBACK;

    /* Queue the decode first (restores the 1.17 order): a slow folder
       enumeration (network share, 20k-entry dir) no longer delays the worker
       or the first paint. The strip fills right after, before the paint. */
    CollectDir(path);
    if (!QueueViewerWorker(LoadWorker, r)) {
        FreeLoadResult(r);
        g_loading = FALSE;
        g_kind = K_FALLBACK;
        ContentLoaded(g_hwndViewer);
    }
}

static void SetTitleIfChanged(HWND hwnd, const WCHAR* name)
{
    if (!name) name = APP_NAME;
    if (!wcscmp(g_titleCached, name)) return;
    wcsncpy_s(g_titleCached, name, _TRUNCATE);
    /* Avoid NC flash: lock window while changing caption */
    SendMessageW(hwnd, WM_SETREDRAW, FALSE, 0);
    SetWindowTextW(hwnd, name);
    SendMessageW(hwnd, WM_SETREDRAW, TRUE, 0);
    RedrawWindow(hwnd, nullptr, nullptr, RDW_FRAME | RDW_INVALIDATE);
}

/* Folder lister callback: keep navigation inside 4Peek instead of launching
   the associated application. Copy first because callers may pass g_path or a
   buffer that Load() invalidates while rebuilding the preview state. */
static void ListNavigate(HWND hwnd, const WCHAR* path)
{
    if (!hwnd || !path || !path[0]) return;
    WCHAR target[LONG_PATH];
    wcsncpy_s(target, path, _TRUNCATE);
    g_customList = FALSE;
    Load(target);
    SetTitleIfChanged(hwnd, PathFindFileNameW(g_path));
    TipsUpdate(hwnd);
    InvalidateRect(hwnd, nullptr, FALSE);
}

/* ---------- window procedure ---------- */

static void ApplyDwm(HWND hwnd)
{
    BOOL dark = ThemeDark();
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    DWORD pref = 2; /* DWMWCP_ROUND — Peek/Win11 rounded corners */
    DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &pref, sizeof(pref));
    COLORREF bc = ThemeBorder();
    DwmSetWindowAttribute(hwnd, DWMWA_BORDER_COLOR, &bc, sizeof(bc));
}

static void JumpTo(HWND hwnd, int idx)
{
    if (idx < 0 || idx >= g_nFiles || idx == g_idx) return;
    g_idx = idx;
    g_stripScroll = 0;
    WCHAR full[LONG_PATH];
    FileAt(idx, full, LONG_PATH);
    Load(full);
    SetTitleIfChanged(hwnd, PathFindFileNameW(g_path));
    InvalidateRect(hwnd, nullptr, FALSE);
}

static LRESULT CALLBACK ViewProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE:
        MetricsUpdate(hwnd);
        ApplyDwm(hwnd);
        TipsEnsure(hwnd);
        DragAcceptFiles(hwnd, TRUE); /* drop files onto the preview */
        return 0;

    case WM_DROPFILES: {
        HDROP h = (HDROP)wp;
        UINT n = DragQueryFileW(h, (UINT)-1, nullptr, 0);
        if (n <= 1) {
            WCHAR f[LONG_PATH] = {};
            if (n == 1 && DragQueryFileW(h, 0, f, LONG_PATH)) {
                g_customList = FALSE; /* single file: keep its folder context */
                Load(f);
                SetTitleIfChanged(hwnd, PathFindFileNameW(g_path));
            }
            DragFinish(h);
            return 0;
        }
        /* several files: they become the navigation list (full paths) */
        FreeFiles();
        g_customList = TRUE;
        g_dir[0] = 0;
        for (UINT i = 0; i < n && g_nFiles < 256; ++i) {
            WCHAR f[LONG_PATH] = {};
            if (!DragQueryFileW(h, i, f, LONG_PATH)) continue;
            WCHAR fl[LONG_PATH];
            ToLongPath(f, fl, LONG_PATH);
            if (GetFileAttributesW(fl) == INVALID_FILE_ATTRIBUTES) continue;
            PushFile(f);
        }
        DragFinish(h);
        if (!g_nFiles) { g_customList = FALSE; return 0; }
        qsort(g_files, (size_t)g_nFiles, sizeof(WCHAR*),
            [](const void* a, const void* b) -> int {
                return _wcsicmp(PathFindFileNameW(*(WCHAR* const*)a),
                                PathFindFileNameW(*(WCHAR* const*)b));
            });
        g_idx = 0;
        g_stripScroll = 0;
        WCHAR first[LONG_PATH];
        FileAt(0, first, LONG_PATH);
        Load(first);
        SetTitleIfChanged(hwnd, PathFindFileNameW(g_path));
        return 0;
    }

    case WM_PAINT: Paint(hwnd); return 0;
    case WM_ERASEBKGND: return 1;

    /* Peek-style frameless chrome: keep THICKFRAME behavior, own the client */
    case WM_NCCALCSIZE:
        if (!wp) break;
        if (IsZoomed(hwnd)) {
            RECT* r = &((NCCALCSIZE_PARAMS*)lp)->rgrc[0];
            r->left += g_framePad; r->top += g_framePad;
            r->right -= g_framePad; r->bottom -= g_framePad;
        }
        return 0;

    case WM_NCHITTEST: {
        if (IsIconic(hwnd)) break;
        POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        RECT wr; GetWindowRect(hwnd, &wr);
        if (!PtInRect(&wr, pt)) break;
        ScreenToClient(hwnd, &pt);
        RECT cl; GetClientRect(hwnd, &cl);
        if (pt.x < cl.left || pt.y < cl.top || pt.x >= cl.right || pt.y >= cl.bottom)
            break;
        if (g_fs) return HTCLIENT; /* fullscreen: no edges, no drag */
        if (!IsZoomed(hwnd)) {
            const int m = g_edgeM;
            BOOL left = pt.x < m, right = pt.x >= cl.right - m;
            BOOL top = pt.y < m, bottom = pt.y >= cl.bottom - m;
            if (top && left)    return HTTOPLEFT;
            if (top && right)   return HTTOPRIGHT;
            if (bottom && left) return HTBOTTOMLEFT;
            if (bottom && right)return HTBOTTOMRIGHT;
            if (left)   return HTLEFT;
            if (right)  return HTRIGHT;
            if (top)    return HTTOP;
            if (bottom) return HTBOTTOM;
        }
        if (pt.y < g_tbH)
            return TitleButtonAt(hwnd, pt) > 0 ? HTCLIENT : HTCAPTION;
        return HTCLIENT;
    }

    case WM_GETMINMAXINFO: {
        MINMAXINFO* mmi = (MINMAXINFO*)lp;
        mmi->ptMinTrackSize.x = MulDiv(480, g_dpi, 96); /* Peek minimum */
        mmi->ptMinTrackSize.y = MulDiv(320, g_dpi, 96);
        return 0;
    }

    case WM_DPICHANGED: {
        MetricsUpdate(hwnd);
        FreePaintGdi();
        TextInvalidateLayout();
        ApplyDwm(hwnd);
        /* While opening, ViewerShow already sized for the target monitor: the
           suggested rectangle is the OLD size rescaled. */
        if (!g_inShow) {
            RECT* sugg = (RECT*)lp;
            SetWindowPos(hwnd, nullptr, sugg->left, sugg->top,
                         sugg->right - sugg->left, sugg->bottom - sugg->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_ENTERSIZEMOVE:
        g_sizing = TRUE;
        GetWindowRect(hwnd, &g_moveStart);
        return 0;

    case WM_EXITSIZEMOVE: {
        g_sizing = FALSE;
        RECT now;
        GetWindowRect(hwnd, &now);
        const int w = now.right - now.left, h = now.bottom - now.top;
        const BOOL resized = w != g_moveStart.right - g_moveStart.left || h != g_moveStart.bottom - g_moveStart.top;
        /* auto-fitted images size themselves: not a preference for documents */
        if (resized && !g_fs && !IsZoomed(hwnd) && !(g_kind == K_IMAGE && g_settings.AutoFitImage)) {
            MONITORINFOEXW mi = {};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) {
                WCHAR key[64];
                MonitorKey(mi, key);
                MonitorSizeSave(key, w, h);
            }
        }
        if (PreviewActive()) {
            RECT rc = ContentRect(hwnd);
            PreviewResize(&rc);
        }
        TipsUpdate(hwnd);
        return 0;
    }

    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT && g_kind == K_FOLDER && ListSetCursor(hwnd)) return TRUE;
        if (LOWORD(lp) == HTCLIENT && SheetMode()) {
            POINT pt;
            const WCHAR* prefix = nullptr;
            if (GetCursorPos(&pt) && ScreenToClient(hwnd, &pt) && SheetLinkAt(hwnd, pt, &prefix)) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
        }
        break;

    case WM_MOUSEHWHEEL:
        if (g_kind == K_FOLDER) ListWheel(hwnd, -GET_WHEEL_DELTA_WPARAM(wp), TRUE);
        return 0;

    case WM_SIZE:
        DocPlace(hwnd);
        if (PreviewActive() && !g_sizing) { /* cross-process relayout: once, at the end */
            RECT rc = ContentRect(hwnd);
            PreviewResize(&rc);
        }
        LayoutTitle(hwnd);
        LayoutStrip(hwnd);
        /* text height depends on content width — re-measure after a resize.
           Sheets wrap nothing: their column layout never depends on width, so
           a resize must not force the all-cells rescan. And the rich branch
           now records g_layoutW too: until it did, every height-only resize
           step re-wrapped the whole document on the UI thread. */
        if (g_kind == K_TEXT && !SheetMode()) {
            RECT cr2 = ContentRect(hwnd);
            if ((cr2.right - cr2.left) != g_layoutW) TextInvalidateLayout();
        }
        if (!g_sizing) TipsUpdate(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;

    case WM_SETTINGCHANGE:
        ThemeRefresh();
        FreePaintGdi();
        TextInvalidateLayout();
        ApplyDwm(hwnd);
        LayoutTitle(hwnd);
        LayoutStrip(hwnd);
        if (PreviewActive()) {
            RECT rc = ContentRect(hwnd);
            PreviewResize(&rc); /* bars may have toggled — re-host the handler */
        }
        TipsUpdate(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;

    /* Peek: auto-close when the window loses focus (unless a menu is up) */
    case WM_ACTIVATE:
        if (LOWORD(wp) == WA_INACTIVE && g_settings.AutoClose && !g_uiHold && !g_inShow)
            ViewerHide();
        return 0;

    case WM_TIMER:
        if (wp == IDT_REVEAL) { Reveal(hwnd); return 0; }
        if (wp == IDT_SHARP) { KillTimer(hwnd, IDT_SHARP); InvalidateContent(hwnd); return 0; }
        if (wp == IDT_FSBAR) {
            KillTimer(hwnd, IDT_FSBAR);
            if (g_fsBar) { g_fsBar = FALSE; InvalidateContent(hwnd); }
            return 0;
        }
        if (wp == IDT_ANIM && g_animN > 1 && g_bmp && g_animDelays) {
            g_animI = (g_animI + 1) % g_animN;
            GUID dim = Gdiplus::FrameDimensionTime;
            g_bmp->SelectActiveFrame(&dim, g_animI);
            SetTimer(hwnd, IDT_ANIM, g_animDelays[g_animI] * 10, nullptr);
            InvalidateContent(hwnd);
        }
        else if (wp == IDT_FIND) {
            KillTimer(hwnd, IDT_FIND);
            FindRebuild(hwnd);
        }
        else if (wp == IDT_HANDLER) {
            KillTimer(hwnd, IDT_HANDLER);
            UpdateWindow(hwnd); /* thumbnail on screen before the slow part */
            /* only the real start invalidates: deferred ticks painted a full
               window 150 times for a screen that never changed */
            if (StartHandlerIfNeeded(hwnd))
                InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;

    case WM_KEYDOWN: {
        BOOL ctrl = (GetKeyState(VK_CONTROL) < 0);
        if (g_findOn && (g_kind == K_TEXT || g_kind == K_DOC)) { /* find bar eats the keyboard */
            switch (wp) {
            case VK_ESCAPE: FindClose(hwnd); return 0;
            case VK_BACK:
                if (g_findN) { g_find[--g_findN] = 0; FindSchedule(hwnd); }
                return 0;
            case VK_RETURN:
            case VK_F3:
                KillTimer(hwnd, IDT_FIND);
                FindRebuild(hwnd);
                FindNext(hwnd, GetKeyState(VK_SHIFT) < 0 ? -1 : 1);
                return 0;
            default:
                if (!ctrl) return 0; /* typing arrives as WM_CHAR */
                break;
            }
        }
        switch (wp) {
        case VK_ESCAPE: ViewerHide(); break;
        case VK_SPACE: if (!(lp & 0x40000000)) ViewerHide(); break; /* ignore autorepeat */
        case VK_LEFT:
        case VK_RIGHT: {
            int steps = 1;
            MSG m;
            while (PeekMessageW(&m, hwnd, WM_KEYDOWN, WM_KEYDOWN, PM_NOREMOVE) && m.wParam == wp) {
                PeekMessageW(&m, hwnd, WM_KEYDOWN, WM_KEYDOWN, PM_REMOVE);
                ++steps;
            }
            /* in a folder/zip lister the arrows walk the parent directory's
               entries exactly like they do while viewing an image */
            ViewerNav(wp == VK_LEFT ? -steps : steps);
            break;
        }
        case VK_UP:
        case VK_DOWN: {
            int steps = 1;
            MSG m;
            while (PeekMessageW(&m, hwnd, WM_KEYDOWN, WM_KEYDOWN, PM_NOREMOVE) && m.wParam == wp) {
                PeekMessageW(&m, hwnd, WM_KEYDOWN, WM_KEYDOWN, PM_REMOVE);
                ++steps;
            }
            /* a comic ZIP reads like a book: the reading keys turn pages,
               exactly like they scroll a PDF; past the ends they move on to
               the neighbouring file */
            if (g_kind == K_IMAGE && IsCbzPath(g_path)) {
                const int np = g_cbzPage + (wp == VK_DOWN ? steps : -steps);
                if (np < 0 || (g_cbzCount > 0 && np >= g_cbzCount))
                    ViewerNav(wp == VK_DOWN ? steps : -steps);
                else {
                    g_cbzPage = np;
                    Load(g_path); /* same file, next page */
                }
                break;
            }
            if (g_kind == K_FOLDER) {
                for (int i = 0; i < steps; ++i) ListMoveSel(hwnd, wp == VK_UP ? -1 : 1);
            } else if (g_hDoc) {
                DocScrollKey(g_hDoc, wp, steps);
            } else {
                const int oldY = g_scrollY;
                const int dir = (g_kind == K_TEXT || g_kind == K_PDF) ? -1 : 1;
                g_scrollY += (wp == VK_UP ? 40 : -40) * steps * dir;
                ClampScrolls(hwnd);
                ScrollPaintBy(hwnd, 0, oldY - g_scrollY);
            }
            break;
        }
        case VK_BACK: if (g_kind == K_FOLDER) ListGoUp(hwnd); break;
        case VK_PRIOR:
        case VK_NEXT: {
            int pages = 1;
            MSG m;
            while (PeekMessageW(&m, hwnd, WM_KEYDOWN, WM_KEYDOWN, PM_NOREMOVE) && m.wParam == wp) {
                PeekMessageW(&m, hwnd, WM_KEYDOWN, WM_KEYDOWN, PM_REMOVE);
                ++pages;
            }
            if (g_hDoc) { DocScrollKey(g_hDoc, wp, pages); break; }
            /* comic ZIP: PgUp/PgDn turn pages like PDF's page scroll */
            if (g_kind == K_IMAGE && IsCbzPath(g_path)) {
                const int np = g_cbzPage + (wp == VK_NEXT ? pages : -pages);
                if (np < 0 || (g_cbzCount > 0 && np >= g_cbzCount))
                    ViewerNav(wp == VK_NEXT ? pages : -pages);
                else {
                    g_cbzPage = np;
                    Load(g_path);
                }
                break;
            }
            const int page = (ContentRect(hwnd).bottom - ContentRect(hwnd).top) - 40;
            const int oldY = g_scrollY;
            const int dir = (g_kind == K_TEXT || g_kind == K_PDF) ? -1 : 1;
            g_scrollY += page * pages * (wp == VK_PRIOR ? dir : -dir);
            ClampScrolls(hwnd);
            ScrollPaintBy(hwnd, 0, oldY - g_scrollY);
            break;
        }
        case VK_HOME:
        case VK_END: {
            /* Coalesce autorepeat: HOME/END are absolute, so one action is enough. */
            MSG m;
            while (PeekMessageW(&m, hwnd, WM_KEYDOWN, WM_KEYDOWN, PM_NOREMOVE) && m.wParam == wp)
                PeekMessageW(&m, hwnd, WM_KEYDOWN, WM_KEYDOWN, PM_REMOVE);
            if (g_kind == K_FOLDER && g_listN) {
                ListMoveSel(hwnd, wp == VK_HOME ? -g_listN : g_listN);
                break;
            }
            if (g_hDoc) {
                SendMessageW(g_hDoc, WM_VSCROLL, wp == VK_HOME ? SB_TOP : SB_BOTTOM, 0);
                break;
            }
            if (wp == VK_HOME) {
                g_scrollY = 0; g_scrollX = 0;
            } else {
                /* Scroll to the absolute bottom for text/PDF/sheet/image. */
                g_scrollY = 0x3FFFFFFF;
            }
            ClampScrolls(hwnd);
            InvalidateContent(hwnd);
            break;
        }
        case VK_DELETE: DeleteCurrent(hwnd); break;
        case VK_RETURN:
            if (g_kind == K_FOLDER && g_listSel >= 0) OpenListItem(hwnd, g_listSel);
            else ShellExecuteW(hwnd, L"open", g_path, nullptr, nullptr, SW_SHOWNORMAL);
            break;
        case VK_OEM_PLUS: case VK_ADD:      ZoomCenter(hwnd, 1.25); break;
        case VK_OEM_MINUS: case VK_SUBTRACT: ZoomCenter(hwnd, 1.0 / 1.25); break;
        case L'0': g_zoom = 1.0; g_scrollX = g_scrollY = 0;
            if (g_kind == K_FONT) FontPreviewFontsReset();
            DocPlace(hwnd);
            InvalidateContent(hwnd);
            InvalidateBarIfAny(hwnd);
            break;
        case L'1': FitToWindow(hwnd); InvalidateContent(hwnd); break;
        case L'C':
            if (ctrl) {
                if (g_kind == K_IMAGE && g_bmp) CopyBitmapToClipboard(hwnd, g_bmp);
                else {
                    CHARRANGE s = {};
                    if (g_hDoc) SendMessageW(g_hDoc, EM_EXGETSEL, 0, (LPARAM)&s);
                    if (s.cpMax != s.cpMin) SendMessageW(g_hDoc, WM_COPY, 0, 0);
                    else CopyPathToClipboard(hwnd);
                }
            }
            break;
        case L'F':
            if (ctrl && (g_kind == K_TEXT || g_kind == K_DOC)) {
                g_findOn = TRUE;
                FindSchedule(hwnd);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            break;
        case L'L':
            if (ctrl) RevealInFolder(hwnd);
            else RotateImage(hwnd, FALSE);
            break;
        case L'R':
            if (!ctrl) RotateImage(hwnd, TRUE);
            break;
        case L'O':
            if (ctrl) PickFileManually(hwnd);
            break;
        case L'W':
            if (ctrl) { ViewerHide(); break; }
            if (SheetMode()) break; /* the grid never wraps */
            g_wrap = !g_wrap;
            TextInvalidateLayout();
            InvalidateRect(hwnd, nullptr, FALSE);
            break;
        case VK_F11:
            ToggleFullscreen(hwnd);
            break;
        case VK_F4: /* toggle full-fidelity IPreviewHandler for ANY format that
                       has a Shell preview provider (Office, PDF, images with
                       a codec handler, CAD, mail, …). Restricted lists used
                       to leave many files stuck on our hex/text fallback. */
            if (g_path[0] && HasPreviewHandler(g_path)) {
                static WCHAR again[LONG_PATH];
                wcsncpy_s(again, g_path, _TRUNCATE);
                if (!_wcsicmp(g_fullPath, again)) g_fullPath[0] = 0;
                else wcsncpy_s(g_fullPath, again, _TRUNCATE);
                Load(again);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            break;
        }
        return 0;
    }

    case WM_SYSKEYDOWN: /* Alt+Left/Right: the hook no longer takes keys from our window */
        if (wp == VK_UP && g_kind == K_FOLDER) { ListGoUp(hwnd); return 0; }
        if (wp == VK_LEFT)  { ViewerNav(-1); return 0; }
        if (wp == VK_RIGHT) { ViewerNav(+1); return 0; }
        break;

    case WM_CHAR:
        /* virtual-key codes are not characters ('.', '-', accents...) */
        if (g_findOn && (g_kind == K_TEXT || g_kind == K_DOC) && wp >= 0x20 && wp != 0x7F && g_findN < 126) {
            g_find[g_findN++] = (WCHAR)wp;
            g_find[g_findN] = 0;
            FindSchedule(hwnd);
        }
        return 0;

    case WM_MOUSEWHEEL: {
        POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ScreenToClient(hwnd, &pt);
        int d = GET_WHEEL_DELTA_WPARAM(wp);
        /* Coalesce queued wheel messages so a fast spin is one ScrollPaintBy
           instead of N full scrolls (PDF/text stay responsive). */
        {
            MSG m;
            while (PeekMessageW(&m, hwnd, WM_MOUSEWHEEL, WM_MOUSEWHEEL, PM_NOREMOVE)) {
                /* LOWORD carries key flags; HIWORD is the delta we accumulate */
                if (LOWORD(m.wParam) != LOWORD(wp)) break;
                PeekMessageW(&m, hwnd, WM_MOUSEWHEEL, WM_MOUSEWHEEL, PM_REMOVE);
                d += GET_WHEEL_DELTA_WPARAM(m.wParam);
            }
        }
        if (InStrip(pt)) {
            g_stripScroll += (d > 0 ? -2 : 2);
            int m = g_nFiles - 1 - g_idx;
            g_stripScroll = MaxVal(-g_idx, MinVal(m, g_stripScroll));
            /* the strip is a bottom band: repainting the whole client also
               re-blended the image or re-tokenized the visible text per tick */
            InvalidateRect(hwnd, &g_rcBar, FALSE);
            return 0;
        }
        if (g_kind == K_DOC && g_hDoc) {
            if (GetKeyState(VK_CONTROL) < 0) {
                ZoomCenter(hwnd, pow(1.1, d / 120.0));
                return 0;
            }
            /* proportional to the delta (already coalesced above), so touchpads
               scroll finely and a fast spin costs one repaint */
            DocScrollBy(g_hDoc, -MulDiv(d, MulDiv(100, g_dpi, 96), WHEEL_DELTA));
            return 0;
        }
        if (GetKeyState(VK_CONTROL) < 0 && g_kind == K_PDF) {
            ZoomCenter(hwnd, pow(1.15, d / 120.0));
            return 0;
        }
        if (GetKeyState(VK_SHIFT) < 0 && (g_kind == K_TEXT || g_kind == K_PDF)) { /* sideways */
            const int oldX = g_scrollX;
            g_scrollX -= d; /* by the real delta: touchpads, fast spins */
            ClampScrolls(hwnd);
            ScrollPaintBy(hwnd, oldX - g_scrollX, 0);
            return 0;
        }
        if (GetKeyState(VK_CONTROL) < 0 && g_kind == K_IMAGE && g_bmp) {
            RECT cr = ContentRect(hwnd);
            ZoomAt(hwnd, pow(1.1, d / 120.0), pt.x - cr.left, pt.y - cr.top);
            return 0;
        }
        if (g_kind == K_FOLDER) {
            ListWheel(hwnd, d, GetKeyState(VK_SHIFT) < 0);
            return 0;
        }
        const int oldY = g_scrollY;
        g_scrollY += g_kind == K_TEXT || g_kind == K_PDF ? -d : d; /* text offset grows downwards */
        ClampScrolls(hwnd);
        ScrollPaintBy(hwnd, 0, oldY - g_scrollY);
        return 0;
    }

    case WM_MOUSEMOVE: {
        if (!g_tracked) {
            TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, hwnd, 0 };
            TrackMouseEvent(&tme);
            g_tracked = TRUE;
        }
        POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (g_panning) {
            const int oldX = g_scrollX, oldY = g_scrollY;
            g_scrollX = g_panX0 + (pt.x - g_panPt.x);
            g_scrollY = g_panY0 + (pt.y - g_panPt.y);
            ClampScrolls(hwnd);
            const int dx = oldX - g_scrollX;
            const int dy = oldY - g_scrollY;
            if ((dx || dy) && g_memDc) {
                RECT cr = ContentRect(hwnd);
                if (ScrollDC(g_memDc, dx, dy, &cr, &cr, nullptr, nullptr))
                    ScrollWindowEx(hwnd, dx, dy, &cr, &cr, nullptr, nullptr, SW_INVALIDATE);
                else
                    InvalidateRect(hwnd, &cr, FALSE);
            } else if (dx || dy) {
                InvalidateContent(hwnd);
            }
            return 0;
        }
        if (g_fs) { /* the info bar shows while the cursor moves, hides idle */
            const RECT cr = ContentRect(hwnd);
            if (pt.x >= cr.left && pt.x < cr.right && pt.y >= cr.top && pt.y < cr.bottom) {
                if (!g_fsBar) { g_fsBar = TRUE; InvalidateContent(hwnd); }
                SetTimer(hwnd, IDT_FSBAR, 1500, nullptr);
            }
        }
        int hb = (pt.y < g_tbH && !g_fs) ? TitleButtonAt(hwnd, pt) : -1;
        int hc = -1, hz = -1;
        if (InStrip(pt)) {
            hc = ChipAt(pt);
            if (hc < 0) hz = ZoomBtnAt(pt);
        }
        /* repaint only the bar the cursor touched — not the whole window */
        if (hb != g_hotBtn) {
            g_hotBtn = hb;
            InvalidateTitleBand(hwnd);
        }
        if (hc != g_hotChip || hz != g_hotZoom) {
            g_hotChip = hc; g_hotZoom = hz;
            InvalidateBarIfAny(hwnd);
        }
        if (g_kind == K_FOLDER) ListMouseMove(hwnd, pt);
        return 0;
    }

    case WM_MOUSELEAVE: {
        g_tracked = FALSE;
        g_hotBtn = -1; g_hotChip = -1; g_hotZoom = -1;
        if (g_listHot >= 0) { ListInvalidateRow(hwnd, g_listHot); g_listHot = -1; }
        if (g_hdrHot >= 0 || g_crumbHot >= 0) { g_hdrHot = g_crumbHot = -1; InvalidateContent(hwnd); }
        InvalidateTitleBand(hwnd);
        InvalidateBarIfAny(hwnd);
        if (g_fsBar) { g_fsBar = FALSE; KillTimer(hwnd, IDT_FSBAR); InvalidateContent(hwnd); }
        return 0;
    }

    case WM_LBUTTONDOWN: {
        POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (pt.y < g_tbH && !g_fs) {
            int b = TitleButtonAt(hwnd, pt);
            if (b > 0) {
                g_pressBtn = b;
                InvalidateTitleBand(hwnd);
            }
            return 0;
        }
        if (InStrip(pt)) {
            int chip = ChipAt(pt);
            if (chip >= 0) { JumpTo(hwnd, chip); return 0; }
            int zb = ZoomBtnAt(pt);
            if (zb > 0) DoZoomBtn(hwnd, zb);
            return 0;
        }
        if (g_kind == K_FOLDER) {
            ListMouseDown(hwnd, pt);
            return 0;
        }
        if (SheetMode()) {
            RECT cr = ContentRect(hwnd);
            const int viewH = cr.bottom - cr.top;
            const int tabs = g_sheet->names.size() > 1 ? g_shTabH : 0;
            const int y = pt.y - cr.top, x = pt.x - cr.left;
            if (tabs && y >= viewH - tabs) { /* sheet tabs */
                const int t = SheetTabAt(x);
                if (t >= 0 && t != g_sheetIdx) {
                    g_sheetIdx = t;
                    SheetBuildPrefix();
                    ClampScrolls(hwnd);
                    InvalidateContent(hwnd);
                }
                return 0;
            }
            if (y > g_shHeadH && x > g_shGutW && y < viewH - tabs) {
                if (g_shRowH <= 0) return 0; /* layout never ran: nothing to hit */
                const BOOL names2 = g_sheet->firstRowNames;
                const int data0 = names2 ? 1 : 0;
                const int r = (y - g_shHeadH + g_scrollY) / g_shRowH + data0;
                const int c = SheetColAt(x - g_shGutW + g_scrollX);
                const WCHAR* prefix = nullptr;
                if (const WCHAR* link = SheetLinkAt(hwnd, pt, &prefix)) {
                    WCHAR url[2048];
                    _snwprintf_s(url, _TRUNCATE, L"%ls%ls", prefix, link);
                    ShellExecuteW(hwnd, L"open", url, nullptr, nullptr, SW_SHOWNORMAL);
                }
                if (r >= data0 && r < g_sheet->Rows(MinVal(g_sheetIdx, 15))
                    && c < g_colN[MinVal(g_sheetIdx, 15)]) {
                    g_selR = r;
                    g_selC = c;
                    InvalidateContent(hwnd);
                }
                return 0;
            }
            return 0;
        }
        if (g_kind == K_IMAGE && g_bmp) {
            /* QuickPeek Nex-Z: drag to pan a zoomed image */
            g_panning = TRUE;
            g_panPt = pt;
            g_panX0 = g_scrollX;
            g_panY0 = g_scrollY;
            SetCapture(hwnd);
        }
        return 0;
    }

    case WM_LBUTTONUP: {
        ListDragEnd();
        if (g_panning) {
            g_panning = FALSE;
            if (GetCapture() == hwnd) ReleaseCapture();
            return 0;
        }
        if (g_pressBtn > 0) {
            POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            int b = (pt.y < g_tbH && !g_fs) ? TitleButtonAt(hwnd, pt) : -1;
            int pressed = g_pressBtn;
            g_pressBtn = -1;
            if (b == pressed) ExecButton(hwnd, b);
            InvalidateTitleBand(hwnd);
        }
        return 0;
    }

    case WM_CAPTURECHANGED:
        g_panning = FALSE;
        ListDragEnd();
        return 0;

    case WM_LBUTTONDBLCLK:
        if (g_kind == K_FOLDER) {
            POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            ListDblClk(hwnd, pt);
            return 0;
        }
        if (g_kind == K_IMAGE && g_bmp) {
            if (g_zoom == 1.0) FitToWindow(hwnd);
            else { g_zoom = 1.0; g_scrollX = g_scrollY = 0; }
            InvalidateContent(hwnd);
        }
        return 0;

    case WM_CONTEXTMENU:
        ShowContextMenu(hwnd);
        return 0;

    case WM_RBUTTONUP: {
        POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ClientToScreen(hwnd, &pt);
        SendMessageW(hwnd, WM_CONTEXTMENU, (WPARAM)hwnd, MAKELPARAM(pt.x, pt.y));
        return 0;
    }

    case WM_CONTENT_READY:
        g_inFlight = nullptr; /* single load lane: this result was tracked */
        ApplyLoadResult((LoadResult*)lp);
        return 0;

    case WM_DOC_CREATE: {
        /* deferred RTF stream-in (EM_STREAMIN decodes every picture): the
           viewer showed the placeholder frame first, input stayed live */
        char* rtf = g_docRtf;
        g_docRtf = nullptr;
        if (rtf) {
            if (!DocCreate(hwnd, rtf, g_docRtfN)) g_kind = K_FALLBACK;
            HeapFree(GetProcessHeap(), 0, rtf);
            if (g_kind == K_FALLBACK) InvalidateContent(hwnd);
        }
        return 0;
    }

    case WM_THUMB_READY: {
        ThumbUp* u = (ThumbUp*)lp;
        if (u->gen == LoadGeneration() && !g_loading) {
            if (u->mode == UP_CARD && (g_kind == K_FALLBACK || g_kind == K_HANDLER)) {
                delete g_bmp; g_bmp = u->bmp; u->bmp = nullptr;
                InvalidateContent(hwnd);
            } else if (u->mode == UP_IMAGE && g_kind == K_FALLBACK) {
                delete g_bmp; g_bmp = u->bmp; u->bmp = nullptr;
                g_kind = K_IMAGE;
                ContentLoaded(hwnd);
            } else if (u->mode == UP_DECK && g_kind == K_TEXT &&
                       !g_findOn && !g_scrollX && !g_scrollY) { /* not while being read */
                if (g_txt) { HeapFree(GetProcessHeap(), 0, g_txt); g_txt = nullptr; }
                g_txtN = 0;
                TextFreeLayoutPool();
                delete g_bmp; g_bmp = u->bmp; u->bmp = nullptr;
                g_kind = K_IMAGE;
                ContentLoaded(hwnd);
            }
        }
        delete u->bmp;
        HeapFree(GetProcessHeap(), 0, u);
        return 0;
    }

    case WM_WARM_READY:
        /* surrogate warm-up finished: start a handler that was waiting for it */
        PreviewWarmComplete(wp != 0, (LONG)lp);
        /* Do not require g_kind == K_HANDLER: during Load the UI still holds the
           temporary K_FALLBACK until the worker posts. g_wantHandler is the
           authoritative flag (set in Load for F4 / native-fail handover). */
        if (g_wantHandler && !PreviewActive()) {
            if (g_loading) {
                /* worker still running: keep deferring via the timer */
                SetTimer(hwnd, IDT_HANDLER, 30, nullptr);
            } else {
                KillTimer(hwnd, IDT_HANDLER);
                UpdateWindow(hwnd);
                StartHandlerIfNeeded(hwnd);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }
        return 0;

    case WM_HANDLER_READY:
        if ((LONG)wp == LoadGeneration()) {
            g_cardNow = FALSE;
            PreviewShow();
            RECT rc = ContentRect(hwnd);
            PreviewResize(&rc);
            PreviewShow();
            /* Invalidate chrome only — validating the content band keeps the
               host pixels; a full invalidate used to blit white over it. */
            RECT client; GetClientRect(hwnd, &client);
            ValidateRect(hwnd, &rc);
            if (rc.top > 0) {
                RECT top = { client.left, client.top, client.right, rc.top };
                InvalidateRect(hwnd, &top, FALSE);
            }
            if (rc.bottom < client.bottom) {
                RECT bot = { client.left, rc.bottom, client.right, client.bottom };
                InvalidateRect(hwnd, &bot, FALSE);
            }
        } else if (!PreviewStarting()) {
            PreviewStop();
            StartHandlerIfNeeded(hwnd);
        }
        return 0;

    case WM_HANDLER_FAILED:
        /* DoPreview failed. Prefer native 4Peek view when one exists; only the
           forceCard details UI when DetectKind itself is HANDLER/FALLBACK
           (otherwise FAIL→Load→HANDLER→FAIL would loop). */
        if ((LONG)wp == LoadGeneration() && (g_kind == K_HANDLER || g_wantHandler)) {
            g_wantHandler = FALSE;
            g_fullPath[0] = 0;
            g_cardNow = FALSE;
            const Kind nk = g_path[0] ? DetectKind(g_path) : K_FALLBACK;
            if (nk == K_HANDLER || nk == K_FALLBACK || !g_path[0]) {
                g_kind = K_FALLBACK;
                QueueCard(g_path[0] ? g_path : L"");
            } else {
                Load(g_path); /* K_TEXT / IMAGE / PDF / DOC … native path */
            }
        }
        return 0;

    case WM_PDF_PAGE:
        InvalidateContent(hwnd);
        return 0;

    case WM_PREFETCH_READY: {
        PfJob* r = (PfJob*)lp;
        g_pfInFlight = nullptr;
        if (r->gen == LoadGeneration() && (r->bmp || r->txt || r->pdf)) {
            PdfClose(g_pfPdf); g_pfPdf = r->pdf;
            if (g_pfBmp) { delete g_pfBmp; g_pfBmp = nullptr; }
            if (g_pfTxt) { HeapFree(GetProcessHeap(), 0, g_pfTxt); g_pfTxt = nullptr; }
            g_pfBmp = r->bmp;
            if (g_pfDib) DeleteObject(g_pfDib);
            g_pfDib = r->dib; g_pfDibW = r->dibW; g_pfDibH = r->dibH;
            g_pfTxt = r->txt;
            g_pfTxtN = r->txtN;
            g_pfKind = r->kind;
            wcsncpy_s(g_pfPath, r->path, _TRUNCATE);
        } else {
            PdfClose(r->pdf);
            if (r->dib) DeleteObject(r->dib);
            delete r->bmp;
            if (r->txt) HeapFree(GetProcessHeap(), 0, r->txt);
        }
        HeapFree(GetProcessHeap(), 0, r);
        return 0;
    }

    case WM_CLOSE:
        ViewerHide(); /* also cancels pending loads and arms the idle trim */
        return 0;

    case WM_DESTROY:
        FreeContent(); FreeFiles(); FreeDib();
        g_tip = nullptr;
        g_hwndViewer = nullptr;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

/* ---------- public API ---------- */

HWND ViewerCreate()
{
    static BOOL registered = FALSE;
    HICON hIcon = LoadIconW(g_hInst, MAKEINTRESOURCEW(IDI_4PEEK));
    if (!hIcon) hIcon = LoadIconW(nullptr, IDI_APPLICATION);

    if (!registered) {
        WNDCLASSEXW wc = { sizeof(wc) };
        wc.lpfnWndProc   = ViewProc;
        wc.hInstance     = g_hInst;
        wc.hCursor       = LoadCursor(nullptr, IDC_ARROW);
        wc.hIcon         = hIcon;
        wc.hIconSm       = hIcon;
        wc.lpszClassName = APP_CLASS_VIEW;
        wc.style         = CS_DBLCLKS;
        wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
        if (RegisterClassExW(&wc)) registered = TRUE;
        else if (GetLastError() == ERROR_CLASS_ALREADY_EXISTS) registered = TRUE;
        else return nullptr;
    }

    /* Frameless-capable: THICKFRAME keeps resize/snap/Aero, WM_NCCALCSIZE
       removes the standard caption — we draw Peek's own title bar. */
    HWND hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_APPWINDOW,
        APP_CLASS_VIEW, APP_NAME,
        WS_POPUP | WS_THICKFRAME | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN /* don't paint over the handler */
            | WS_MINIMIZEBOX | WS_MAXIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, 880, 660,
        nullptr, nullptr, g_hInst, nullptr);
    if (hwnd) { /* no DWM fade-in: the window is there with the key press */
        const BOOL off = TRUE;
        DwmSetWindowAttribute(hwnd, 3 /* DWMWA_TRANSITIONS_FORCEDISABLED */, &off, sizeof(off));
    }
    if (hwnd && hIcon) {
        SendMessageW(hwnd, WM_SETICON, ICON_BIG,   (LPARAM)hIcon);
        SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)hIcon);
    }
    return hwnd;
}

void ViewerSetAnchor(HWND hwnd)
{
    g_anchorMon = hwnd;
}

void ViewerShow(const WCHAR* path)
{
    if (!path || !path[0]) return;
    if (!g_hwndViewer) g_hwndViewer = ViewerCreate();
    if (!g_hwndViewer) return;
    HWND hwnd = g_hwndViewer;
    g_inShow = TRUE;

    if (g_fs) ToggleFullscreen(hwnd);

    g_customList = FALSE;
    KillTimer(g_hwndTray, IDT_IDLE_TRIM);

    HWND anchor = g_anchorMon;
    if (!anchor || !IsWindow(anchor))
        anchor = GetForegroundWindow();
    HMONITOR mon = MonitorFromWindow(anchor ? anchor : hwnd, MONITOR_DEFAULTTONEAREST);
    RECT wr;
    if (g_pinned && g_pinRect.right > g_pinRect.left)
        wr = g_pinRect;
    else if (g_settings.AutoFitImage && g_imageRect.right > g_imageRect.left
             && MonitorFromRect(&g_imageRect, MONITOR_DEFAULTTONEAREST) == mon
             && IsCoreImageExt(path)) /* no WIC probe on UI thread */
        wr = g_imageRect;
    else
        wr = MonitorWindowRect(mon);
    const int x = wr.left, y = wr.top, w = wr.right - wr.left, h = wr.bottom - wr.top;

    SetTitleIfChanged(hwnd, PathFindFileNameW(path));

    HWND after = (g_pinned || g_settings.TopMost) ? HWND_TOPMOST : HWND_NOTOPMOST;
    /* Show immediately — before icon/shell/load work. A hidden window is
       cloaked until its first frame is painted: no blank/white flash. */
    BOOL cloak = !IsWindowVisible(hwnd);
    if (cloak)
        DwmSetWindowAttribute(hwnd, 13 /* DWMWA_CLOAK */, &cloak, sizeof(cloak));
    SetWindowPos(hwnd, after, x, y, w, h, SWP_SHOWWINDOW | SWP_NOCOPYBITS);
    ShowWindow(hwnd, SW_SHOW);
    /* An image that will resize the window stays cloaked until it is decoded
       (or 350 ms, so a slow file still gets a window quickly). */
    if (cloak && g_settings.AutoFitImage && !g_pinned && IsCoreImageExt(path)) {
        g_cloaked = TRUE;
        SetTimer(hwnd, IDT_REVEAL, 350, nullptr);
        cloak = FALSE; /* Reveal() removes it */
    }
    if (cloak) {
        SetViewerFileIcon(hwnd, path, FALSE);
        RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
        cloak = FALSE;
        DwmSetWindowAttribute(hwnd, 13 /* DWMWA_CLOAK */, &cloak, sizeof(cloak));
    }

    HWND fg = GetForegroundWindow();
    DWORD fgTid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
    DWORD myTid = GetCurrentThreadId();
    if (fgTid && fgTid != myTid)
        AttachThreadInput(fgTid, myTid, TRUE);
    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);
    SetActiveWindow(hwnd);
    SetFocus(hwnd);
    if (fgTid && fgTid != myTid)
        AttachThreadInput(fgTid, myTid, FALSE);

    SetViewerFileIcon(hwnd, path, FALSE);
    Load(path);
    TipsUpdate(hwnd);
    g_inShow = FALSE;
    InvalidateRect(hwnd, nullptr, FALSE);
}

void ViewerZoom(int dir)
{
    if (g_hwndViewer && PreviewActive()) PreviewZoom(dir);
}

void ViewerHide()
{
    /* Discard in-flight decodes now; their results must not be applied or
       deleted against a torn-down state (quick Space / Alt+F4 toggles). */
    InterlockedIncrement(&g_loadGen);
    g_titleCached[0] = 0;
    g_hotBtn = -1; g_pressBtn = -1; g_hotChip = -1; g_hotZoom = -1;
    g_panning = FALSE;
    if (g_hwndViewer) ShowWindow(g_hwndViewer, SW_HIDE);
    if (g_cloaked) { /* closed before the picture arrived */
        g_cloaked = FALSE;
        KillTimer(g_hwndViewer, IDT_REVEAL);
        const BOOL off = FALSE;
        DwmSetWindowAttribute(g_hwndViewer, 13 /* DWMWA_CLOAK */, &off, sizeof(off));
    }
    HookSetOpen(FALSE); /* before unloading a handler, which can take a while */
    FreeContent();
    FreeFiles();
    g_customList = FALSE;
    FreeDib();
    /* NOTE: GDI+ stays resident once started — a pool worker may still be
       decoding when the window hides. GdiplusShutdown here is exactly what
       killed the process on a quick Space/Alt+F4 (AV inside Gdiplus.dll),
       taking the tray + hook with it so a new Space did nothing. */
    /* Drop the prefetch cache too — up to ~6 MB back immediately (idle trim
       destroys the rest of the window 10 min later). */
    PrefetchDrop();
    g_fullPath[0] = 0;
    g_fileIconSmall = nullptr;
    /* After 10 min idle (reopening stays warm until then), destroy the HWND and trim the working set (Peekie). */
    if (g_hwndTray)
        SetTimer(g_hwndTray, IDT_IDLE_TRIM, 600000, nullptr);
}

void ViewerDestroy()
{
    InterlockedIncrement(&g_loadGen); /* same in-flight discipline as hide */
    /* a queued WM_CONTENT_READY / WM_PREFETCH_READY dies with the window:
       free the payload it was carrying, or the decode leaks wholesale */
    if (LoadResult* r = (LoadResult*)InterlockedExchangePointer(
            (PVOID volatile*)&g_inFlight, nullptr))
        FreeLoadResult(r);
    if (PfJob* j = (PfJob*)InterlockedExchangePointer(
            (PVOID volatile*)&g_pfInFlight, nullptr)) {
        PdfClose(j->pdf);
        if (j->dib) DeleteObject(j->dib);
        delete j->bmp;
        if (j->txt) HeapFree(GetProcessHeap(), 0, j->txt);
        HeapFree(GetProcessHeap(), 0, j);
    }
    FreeContent();
    FreeFiles();
    FreeDib();
    FreePaintGdi();
    ShellThumbCacheClear();
    DocCacheClear();
    ZipTempPurge();
    g_pinned = FALSE;
    PrefetchDrop();
    if (g_hwndViewer) {
        DestroyWindow(g_hwndViewer);
        g_hwndViewer = nullptr;
    }
    for (auto& entry : g_previewIconCache) {
        if (entry.second.smallIcon) DestroyIcon(entry.second.smallIcon);
        if (entry.second.largeIcon && entry.second.largeIcon != entry.second.smallIcon) DestroyIcon(entry.second.largeIcon);
    }
    g_previewIconCache.clear();
    g_fileIconSmall = nullptr;
    /* No GdiplusRelease here — see ViewerHide (process exit reclaims GDI+). */
    TrimWorkingSet();
}

void ViewerOnLanguageChanged()
{
    if (!g_hwndViewer) return;
    ++g_langVer; /* invalidates the LayoutTitle cache (button label width) */
    TipsUpdate(g_hwndViewer);
    InvalidateRect(g_hwndViewer, nullptr, FALSE);
}

void ViewerNav(int delta)
{
    if (g_nFiles == 0 || g_idx < 0 || !g_hwndViewer) return;
    HWND hwnd = g_hwndViewer;
    g_navDir = delta < 0 ? -1 : 1;
    int ni = ((g_idx + delta) % g_nFiles + g_nFiles) % g_nFiles;
    WCHAR full[LONG_PATH];
    FileAt(ni, full, LONG_PATH);

    /* Peekie: the prefetched neighbor paints instantly (image or text) */
    if ((g_pfBmp || g_pfTxt || g_pfPdf) && !_wcsicmp(g_pfPath, full)) {
        Gdiplus::Bitmap* preBmp = g_pfBmp;
        WCHAR* preTxt = g_pfTxt;
        size_t preTxtN = g_pfTxtN;
        Kind preKind = g_pfKind;
        g_pfBmp = nullptr; g_pfTxt = nullptr; g_pfTxtN = 0; g_pfKind = K_NONE;
        g_idx = ni;
        g_stripScroll = 0;
        Load(full, preBmp, preTxt, preTxtN, preKind); /* consumes the cache */
        SetTitleIfChanged(hwnd, PathFindFileNameW(g_path));
        return;
    }

    g_idx = ni;
    g_stripScroll = 0;
    Load(full);
    SetTitleIfChanged(hwnd, PathFindFileNameW(g_path));
    InvalidateRect(hwnd, nullptr, FALSE);
    UpdateWindow(hwnd);
}
