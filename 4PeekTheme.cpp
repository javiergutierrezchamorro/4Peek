#include "4Peek.h"

static BOOL g_dark = FALSE;

void ThemeInit() { ThemeRefresh(); }

void ThemeRefresh()
{
    if (g_settings.Theme == 1) { g_dark = FALSE; return; }
    if (g_settings.Theme == 2) { g_dark = TRUE;  return; }

    DWORD val = 1, cb = sizeof(val);
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        0, KEY_READ, &k) == ERROR_SUCCESS) {
        RegQueryValueExW(k, L"AppsUseLightTheme", nullptr, nullptr, (BYTE*)&val, &cb);
        RegCloseKey(k);
    }
    g_dark = (val == 0);
}

BOOL ThemeDark()   { return g_dark; }
COLORREF ThemeBg() { return g_dark ? RGB(32,32,32) : RGB(255,255,255); }
COLORREF ThemeFg() { return g_dark ? RGB(240,240,240) : RGB(16,16,16); }
/* Peek chrome palette (WinUI subtle-button look) */
COLORREF ThemeAccent()  { return RGB(0,120,215); }                       /* Win accent blue */
COLORREF ThemeDim()     { return g_dark ? RGB(160,160,160) : RGB(110,110,110); }
COLORREF ThemeBorder()  { return g_dark ? RGB(60,60,60) : RGB(220,220,220); }
COLORREF ThemeHotBg()   { return g_dark ? RGB(56,56,56) : RGB(235,235,235); } /* 8-10% overlay */
COLORREF ThemeCloseBg() { return RGB(232,17,35); }                      /* Win11 close hover */

/* Code palette (VS-style: light #A31515 strings, dark #CE9178, ...) */
COLORREF ThemeCodeKw()  { return g_dark ? RGB(86,156,214)  : RGB(0,0,255); }
COLORREF ThemeCodeStr() { return g_dark ? RGB(206,145,120) : RGB(163,21,21); }
COLORREF ThemeCodeCmt() { return g_dark ? RGB(106,153,85)  : RGB(0,128,0); }
COLORREF ThemeCodeNum() { return g_dark ? RGB(181,206,168) : RGB(9,134,88); }
COLORREF ThemeCodePre() { return g_dark ? RGB(197,134,192) : RGB(128,0,128); }
COLORREF ThemeCodeAdd() { return g_dark ? RGB(118,190,130) : RGB(0,128,64); }
COLORREF ThemeCodeDel() { return g_dark ? RGB(231,112,112) : RGB(190,35,35); }
COLORREF ThemeFindBg()  { return g_dark ? RGB(128,116,26)  : RGB(255,238,88); }
COLORREF ThemeFindCur() { return g_dark ? RGB(190,110,40)  : RGB(255,150,60); }
COLORREF ThemeFindBar() { return g_dark ? RGB(45,45,45)    : RGB(245,245,245); }

/* Sheet grid (Excel look: light-gray gridlines, gray header band) */
COLORREF ThemeGrid()    { return g_dark ? RGB(55,55,55)    : RGB(217,217,217); }
COLORREF ThemeHeadBg()  { return g_dark ? RGB(43,43,43)    : RGB(245,245,245); }
COLORREF ThemeSelBrd()  { return RGB(33,115,70); }         /* Excel active-cell green */
