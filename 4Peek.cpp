/*
 * 4Peek.cpp — tray window, settings, language, Options/About dialogs
 */

#include "4Peek.h"
#include "resource.h"
#include "4PeekUpdate.h"
#include <time.h>
#include <string.h>
#include <limits.h>

Settings  g_settings = {};
HINSTANCE g_hInst = nullptr;
HWND      g_hwndTray = nullptr;
HWND      g_hwndViewer = nullptr;
static HWND g_hwndOptions = nullptr;
WCHAR     g_path[LONG_PATH] = {};

static ULONG_PTR g_gdiToken = 0;
static volatile LONG g_gdiUp = FALSE;
static NOTIFYICONDATAW g_nid = {};

void GdiplusEnsure()
{
    if (InterlockedCompareExchange(&g_gdiUp, 0, 0)) return;
    /* UI, hover and pool threads reach this concurrently. A failed startup
       leaves INIT_ONCE retryable instead of permanently disabling GDI+. */
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(&once, [](PINIT_ONCE, PVOID, PVOID*) -> BOOL {
        Gdiplus::GdiplusStartupInput gsi;
        if (Gdiplus::GdiplusStartup(&g_gdiToken, &gsi, nullptr) != Gdiplus::Ok)
            return FALSE;
        InterlockedExchange(&g_gdiUp, TRUE);
        return TRUE;
    }, nullptr, nullptr);
}

void TrimWorkingSet()
{
    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
}


struct Str { const WCHAR* k; const WCHAR* v; };
static const Str g_en[] = {
    { L"Quit",        L"Quit" },
    { L"StartupOn",   L"Start with Windows" },
    { L"About",       L"About 4Peek" },
    { L"AboutTxt",    L"4Peek " APP_VERSION L"\nNative spacebar file preview.\nMIT License." },
    { L"Size",        L"Size" },
    { L"Version",     L"Version" },
    { L"Built",       L"Built" },
    { L"Running on",  L"Running on" },
    { L"Compiler",    L"Compiler" },
    { L"Desc",        L"Native spacebar file previewer" },
    { L"OK",          L"OK" },
    /* chrome (PowerToys Peek style title bar) */
    { L"OpenWith",    L"Open with" },
    { L"OpenWithTip", L"Open with the default app (Enter)" },
    { L"Pin",         L"Pin" },
    { L"PinTip",      L"Pin — keeps size and position, always on top" },
    { L"UnpinTip",    L"Unpin — restore automatic size and position" },
    { L"PrevTip",     L"Previous file (\x2190)" },
    { L"NextTip",     L"Next file (\x2192)" },
    { L"DeleteTip",   L"Move to Recycle Bin (Del)" },
    { L"MinimizeTip", L"Minimize" },
    { L"MaximizeTip", L"Maximize" },
    { L"RestoreTip",  L"Restore" },
    { L"CloseTip",    L"Close (Esc)" },
    { L"ZoomInTip",   L"Zoom in (+)" },
    { L"ZoomOutTip",  L"Zoom out (\x2212)" },
    { L"Zoom100Tip",  L"Real size (0) \x2014 double-click: fit (1)" },
    /* keys / context menu */
    { L"Close",       L"Close" },
    { L"OpenFile",    L"Open file" },
    { L"CopyPath",    L"Copy path" },
    { L"CopyImage",   L"Copy image" },
    { L"RotLeft",     L"Rotate left (L)" },
    { L"RotRight",    L"Rotate right (R)" },
    { L"Reveal",      L"Show in folder (Ctrl+L)" },
    { L"Delete",      L"Delete (Del)" },
    { L"Wrap",        L"Wrap text (W)" },
    { L"KeyClose",    L"Space / Esc     Close" },
    { L"KeyNav",      L"Left / Right    Prev / next file" },
    { L"KeyScroll",   L"Up / Down       Scroll" },
    { L"KeyNavAlt",   L"Alt+Left/Right  Prev / next" },
    { L"KeyZoomW",    L"Ctrl+Wheel      Zoom at cursor" },
    { L"KeyZoomK",    L"+ / - / 0 / 1   Zoom in / out / 100% / fit" },
    { L"KeyPan",      L"Drag            Pan image" },
    { L"KeyCopy",     L"Ctrl+C          Copy path or image" },
    { L"KeyReveal",   L"Ctrl+L          Show in folder" },
    { L"KeyOpen",     L"Enter           Open with default app" },
    { L"KeyDelete",   L"Del             Move to Recycle Bin" },
    { L"KeyWrap",     L"W               Wrap text" },
    { L"KeyRotate",   L"L / R           Rotate image" },
    { L"KeyFind",     L"Ctrl+F          Search text (Enter/F3 next)" },
    { L"KeyPick",     L"Ctrl+O          Choose a file" },
    { L"KeyFull",     L"F11             Fullscreen" },
    { L"Fullscreen",  L"Fullscreen (F11)" },
    { L"PickFile",    L"Choose a file (Ctrl+O)" },
    { L"AllFiles",    L"All files" },
    /* delete (Peek) */
    { L"DelTitle",    L"Delete file" },
    { L"DelMsg",      L"Do you want to move \x201C%s\x201D to the Recycle Bin?" },
    { L"DontWarn",    L"Don't show this warning again" },
    /* metadata tooltip / fallback card (Peek) */
    { L"Modified",    L"Modified" },
    { L"Type",        L"Type" },
    { L"Name",        L"Name" },
    { L"Description", L"Description" },
    { L"Organization",L"Organization" },
    { L"Product",     L"Product" },
    { L"Copyright",   L"Copyright" },
    { L"Items",       L"items" },
    { L"ListTrunc",   L"(list truncated \x2014 showing the first %d)" },
    { L"FolderNav",   L"Folder \x2014 %llu files \x2022 %llu folders \x2022 %s" },
    /* tray */
    { L"TopMost",     L"Always on top" },
    { L"ConfirmDel",  L"Confirm before deleting" },
    { L"Language",    L"Language" },
    { L"LangAuto",    L"Automatic" },
    { L"Location", L"Location" },
    { L"Created", L"Created" },
    { L"Accessed", L"Accessed" },
    { L"Attributes", L"Attributes" },
    { L"AttrReadOnly", L"Read-only" },
    { L"AttrHidden", L"Hidden" },
    { L"AttrSystem", L"System" },
    { L"AttrCompressed", L"Compressed" },
    { L"AttrEncrypted", L"Encrypted" },
    { L"Title", L"Title" },
    { L"Author", L"Author" },
    { L"Duration", L"Duration" },
    { L"Dimensions", L"Dimensions" },
    { L"Pages", L"Pages" },
    { L"Sheets", L"Sheets" },
    { L"Slides", L"Slides" },
    /* options dialog */
    { L"Options",     L"Options..." },
    { L"Cancel",      L"Cancel" },
    { L"Theme",       L"Theme" },
    { L"ThemeAuto",   L"Automatic" },
    { L"ThemeLight",  L"Light" },
    { L"ThemeDark",   L"Dark" },
    { L"AutoClose",   L"Close on focus loss" },
    { L"FilmStrip",   L"Film strip (bottom bar)" },
    { L"AutoFitImage",L"Fit window to image" },
    { L"MaxText",     L"Text buffer (KB)" },
    { L"HoverCards",  L"Hover cards over files in Explorer" },
    { L"Find",        L"Search text (Ctrl+F)" },
    { L"FindPh",      L"Type to search \x2026 Enter: next \x2022 Esc: close" },
    { L"NoSelection", L"No file selected in Explorer" },
    { L"ElevatedNote", L"is elevated \x2014 run 4Peek as administrator to preview there" },
    { L"HoverHint",   L"Space \x2014 open preview" },
    { L"TipTheme",    L"Follow Windows, or force light/dark for the preview window, title bar, strip and hover cards." },
    { L"TipLang",     L"Interface language. Automatic follows the system language; English is built in; the others load the matching 4Peek-*.ini next to the EXE." },
    { L"TipMaxText",  L"How many bytes of a text/code file are loaded and shown. Larger files show only the first part. Accepted range: 64-102400 KB." },
    { L"TipTopMost",  L"The preview window stays above all windows while open. Off = normal z-order (it can go behind Explorer when you click it). Pin overrides this per preview." },
    { L"TipAutoClose",L"Hide the preview automatically when it loses focus (click elsewhere or open the file). Same as PowerToys Peek." },
    { L"TipConfirmDel", L"Ask before moving a file to the Recycle Bin with Del. The confirmation dialog can switch itself off via 'don't show again'." },
    { L"TipStrip",    L"Bottom bar with the files of the folder: click a chip to jump to that file, mouse wheel scrolls the strip, current file highlighted." },
    { L"TipAutoFit",  L"Resize the preview window to the image size when it opens, unless pinned or maximized. Limit: 85% of the screen." },
    { L"TipHover",    L"Hover a file in Explorer for ~0.3 s to see a preview card next to the cursor (thumbnail + details). Hover + Space previews that file even if it is not selected." },
    { L"TipStartup",  L"Start 4Peek automatically when you log into Windows (HKCU Run key)." },
    { L"CheckUpdates",L"Check for updates..." },
    { L"UpdateAuto",   L"Check for updates automatically" },
    { L"UpdateNow",    L"Check now" },
    { L"UpdateNever",  L"Last check: never" },
    { L"LastCheck",    L"Last check" },
    { L"UpdateChecking",L"Checking for updates..." },
    { L"TipUpdateAuto",L"Check the official 4Peek GitHub continuous release in the background, at most once every seven days. Updates are staged safely and installed on the next launch." },
    { L"UpdateBusy",   L"An update check is already running." },
    { L"UpdateStaged", L"An update is ready and will be installed when 4Peek restarts." },
    { nullptr, nullptr }
};

#define CAT_MAX 200
#define CAT_LEN 384
static WCHAR g_cat[CAT_MAX][2][CAT_LEN];
static int   g_catN = 0;

/* Tr() ran a linear scan over the whole catalogue + g_en per call — thousands
   of wide-char compares per painted row, hover tooltip and title relayout.
   A sorted pointer index turns each lookup into ~9 compares. Both buffers are
   swapped by one pointer store, so workers that translate mid-scan never see
   a half-built table (the strings themselves live in g_cat / g_en as before).
   g_en carries ~125 entries: CAT_MAX + 200 covers both with headroom. */
struct TrEntry { const WCHAR* k; const WCHAR* v; int rank; };
struct TrTable { int n; TrEntry e[CAT_MAX + 200]; };
static TrTable g_trBuf[2];
static TrTable* volatile g_trIdx = nullptr;

static int __cdecl TrCmp(const void* a, const void* b)
{
    const TrEntry* x = (const TrEntry*)a;
    const TrEntry* y = (const TrEntry*)b;
    const int c = wcscmp(x->k, y->k);
    return c ? c : x->rank - y->rank; /* catalogue wins ties over built-in English */
}

static void TrRebuildIndex()
{
    TrTable* t = &g_trBuf[g_trIdx == &g_trBuf[0] ? 1 : 0];
    int n = 0;
    for (int i = 0; i < g_catN && n < (int)_countof(t->e); ++i) {
        t->e[n].k = g_cat[i][0];
        t->e[n].v = g_cat[i][1];
        t->e[n].rank = 0;
        ++n;
    }
    for (const Str* s = g_en; s->k && n < (int)_countof(t->e); ++s) {
        t->e[n].k = s->k;
        t->e[n].v = s->v;
        t->e[n].rank = 1;
        ++n;
    }
    qsort(t->e, n, sizeof(TrEntry), TrCmp);
    t->n = n;
    g_trIdx = t; /* aligned-pointer store: readers see the old or the new table */
}

const WCHAR* Tr(const WCHAR* key)
{
    const TrTable* idx = g_trIdx;
    if (idx) {
        int lo = 0, hi = idx->n - 1;
        while (lo <= hi) {
            const int mid = (lo + hi) >> 1;
            const int c = wcscmp(idx->e[mid].k, key);
            if (c < 0) lo = mid + 1;
            else if (c > 0) hi = mid - 1;
            else {
                int first = mid;
                while (first > 0 && wcscmp(idx->e[first - 1].k, key) == 0) --first; /* catalogue wins ties */
                return idx->e[first].v;
            }
        }
        return key;
    }
    for (int i = 0; i < g_catN; ++i)
        if (wcscmp(g_cat[i][0], key) == 0) return g_cat[i][1];
    for (const Str* s = g_en; s->k; ++s)
        if (wcscmp(s->k, key) == 0) return s->v;
    return key;
}


/* Built-in Spanish if the .ini next to the EXE is missing. */
static void ApplyBuiltinSpanish()
{
    if (g_catN > 0) return;
    if (g_settings.Language == 1) return; /* user forced English */
    if (PRIMARYLANGID(GetUserDefaultUILanguage()) != LANG_SPANISH) return;
    static const Str es[] = {
        { L"Quit",     L"Salir" },
        { L"StartupOn", L"Iniciar con Windows" },
        { L"Built",      L"Compilado" },
        { L"Running on", L"Ejecutándose en" },
        { L"Compiler",   L"Compilador" },
        { L"Desc",       L"Vista previa nativa con la barra espaciadora" },
        { L"OK",         L"Aceptar" },
        { L"About",    L"Acerca de 4Peek" },
        { L"AboutTxt", L"4Peek — vista previa nativa con la barra espaciadora.\nLicencia MIT." },
        { L"Size",     L"Tamaño" },
        { L"Version",  L"Versión" },
        { L"OpenWith",    L"Abrir con" },
        { L"OpenWithTip", L"Abrir con la aplicación predeterminada (Entrar)" },
        { L"Pin",         L"Anclar" },
        { L"PinTip",      L"Anclar — mantiene tamaño y posición, siempre visible" },
        { L"UnpinTip",    L"Desanclar — tamaño y posición automáticos" },
        { L"PrevTip",     L"Archivo anterior (\x2190)" },
        { L"NextTip",     L"Archivo siguiente (\x2192)" },
        { L"DeleteTip",   L"Mover a la papelera (Supr)" },
        { L"MinimizeTip", L"Minimizar" },
        { L"MaximizeTip", L"Maximizar" },
        { L"RestoreTip",  L"Restaurar" },
        { L"CloseTip",    L"Cerrar (Esc)" },
        { L"ZoomInTip",   L"Ampliar (+)" },
        { L"ZoomOutTip",  L"Reducir (\x2212)" },
        { L"Zoom100Tip",  L"Tamaño real (0) \x2014 doble clic: ajustar (1)" },
        { L"Close",       L"Cerrar" },
        { L"OpenFile",    L"Abrir archivo" },
        { L"CopyPath",    L"Copiar ruta" },
        { L"CopyImage",   L"Copiar imagen" },
        { L"RotLeft",     L"Rotar a la izquierda (L)" },
        { L"RotRight",    L"Rotar a la derecha (R)" },
        { L"Reveal",      L"Mostrar en la carpeta (Ctrl+L)" },
        { L"Delete",      L"Eliminar (Supr)" },
        { L"Wrap",        L"Ajuste de línea (W)" },
        { L"KeyClose",    L"Espacio / Esc     Cerrar" },
        { L"KeyNav",      L"Izq / Der       Anterior / siguiente" },
        { L"KeyScroll",   L"Arriba / Abajo  Desplazar" },
        { L"KeyNavAlt",   L"Alt+Izq/Der    Anterior / siguiente" },
        { L"KeyZoomW",    L"Ctrl+Rueda     Zoom en el cursor" },
        { L"KeyZoomK",    L"+ / - / 0 / 1   Ampliar / reducir / 100 % / ajustar" },
        { L"KeyPan",      L"Arrastrar       Desplazar imagen" },
        { L"KeyCopy",     L"Ctrl+C          Copiar ruta o imagen" },
        { L"KeyReveal",   L"Ctrl+L          Mostrar en la carpeta" },
        { L"KeyOpen",     L"Entrar          Abrir con la app predeterminada" },
        { L"KeyDelete",   L"Supr            Mover a la papelera" },
        { L"KeyWrap",     L"W               Ajuste de línea" },
        { L"KeyRotate",   L"L / R           Rotar imagen" },
        { L"KeyFind",     L"Ctrl+F          Buscar texto (Entrar/F3 siguiente)" },
        { L"KeyPick",     L"Ctrl+O          Elegir un archivo" },
        { L"KeyFull",     L"F11             Pantalla completa" },
        { L"Fullscreen",  L"Pantalla completa (F11)" },
        { L"PickFile",    L"Elegir un archivo (Ctrl+O)" },
        { L"AllFiles",    L"Todos los archivos" },
        { L"DelTitle",    L"Eliminar archivo" },
        { L"DelMsg",      L"\xBF Quieres mover \x201C%s\x201D a la papelera de reciclaje?" },
        { L"DontWarn",    L"No volver a mostrar esta advertencia" },
        { L"Modified",    L"Modificado" },
        { L"Type",        L"Tipo" },
        { L"Name",        L"Nombre" },
        { L"Description", L"Descripción" },
        { L"Organization",L"Organización" },
        { L"Product",     L"Producto" },
        { L"Copyright",   L"Copyright" },
        { L"Items",       L"elementos" },
        { L"Location", L"Ubicación" },
        { L"Created", L"Creado" },
        { L"Accessed", L"Último acceso" },
        { L"Attributes", L"Atributos" },
        { L"AttrReadOnly", L"Solo lectura" },
        { L"AttrHidden", L"Oculto" },
        { L"AttrSystem", L"Sistema" },
        { L"AttrCompressed", L"Comprimido" },
        { L"AttrEncrypted", L"Cifrado" },
        { L"Title", L"Título" },
        { L"Author", L"Autor" },
        { L"Duration", L"Duración" },
        { L"Dimensions", L"Dimensiones" },
        { L"Pages", L"Páginas" },
    { L"Sheets", L"Hojas" },
    { L"Slides", L"Diapositivas" },
        { L"ListTrunc",   L"(lista truncada — se muestran los primeros %d)" },
        { L"FolderNav",   L"Carpeta — %llu archivos \x2022 %llu carpetas \x2022 %s" },
        { L"TopMost",     L"Siempre visible" },
        { L"ConfirmDel",  L"Confirmar antes de eliminar" },
        { L"Language",    L"Idioma" },
        { L"LangAuto",    L"Automático" },
        { L"CheckUpdates",L"Buscar actualizaciones..." },
        { L"UpdateAuto",  L"Buscar actualizaciones automáticamente" },
        { L"UpdateNow",   L"Buscar ahora" },
        { L"UpdateNever", L"Última comprobación: nunca" },
        { L"LastCheck",   L"Última comprobación" },
        { L"UpdateChecking",L"Buscando actualizaciones..." },
        { L"UpdateBusy",  L"Ya hay una comprobación de actualizaciones en curso." },
        { L"UpdateStaged",L"Hay una actualización preparada que se instalará al reiniciar 4Peek." },
        { L"TipUpdateAuto",L"Busca en segundo plano las versiones oficiales de GitHub, como máximo cada siete días. Las actualizaciones se preparan de forma segura y se instalan al reiniciar." },
        { L"Options",     L"Opciones..." },
        { L"Cancel",      L"Cancelar" },
        { L"Theme",       L"Tema" },
        { L"ThemeAuto",   L"Automático" },
        { L"ThemeLight",  L"Claro" },
        { L"ThemeDark",   L"Oscuro" },
        { L"AutoClose",   L"Cerrar al perder el foco" },
        { L"FilmStrip",   L"Cinta de archivos (barra inferior)" },
        { L"AutoFitImage",L"Ajustar ventana a la imagen" },
        { L"MaxText",     L"Búfer de texto (KB)" },
        { L"HoverCards",  L"Tarjetas al pasar el ratón en el Explorador" },
        { L"Find",        L"Buscar texto (Ctrl+F)" },
        { L"FindPh",      L"Escribe para buscar \x2026 Entrar: siguiente \x2022 Esc: cerrar" },
        { L"HoverHint",   L"Espacio \x2014 abrir vista previa" },
        { L"TipTheme",    L"Sigue Windows o fuerza claro/oscuro en la ventana de vista previa, la barra de título, la cinta y las tarjetas." },
        { L"TipLang",     L"Idioma de la interfaz. Automático usa el idioma del sistema; el inglés está integrado; los demás cargan el 4Peek-*.ini junto al EXE." },
        { L"TipMaxText",  L"Cuántos bytes de un archivo de texto/código se cargan y muestran. Los archivos mayores muestran solo el principio. Rango admitido: 64-102400 KB." },
        { L"TipTopMost",  L"La ventana de vista previa se mantiene sobre todas las ventanas mientras está abierta. Desactivado = orden Z normal (puede quedar detrás del Explorador al hacer clic). Anclar lo fuerza por vista previa." },
        { L"TipAutoClose",L"Oculta la vista previa automáticamente al perder el foco (clic en otra parte o abrir el archivo). Igual que PowerToys Peek." },
        { L"TipConfirmDel", L"Pregunta antes de mover un archivo a la papelera con Supr. El diálogo puede desactivarse solo con «no volver a mostrar»." },
        { L"TipStrip",    L"Barra inferior con los archivos de la carpeta: clic en un chip para saltar a ese archivo, la rueda la desplaza y el archivo actual queda resaltado." },
        { L"TipAutoFit",  L"Redimensiona la ventana de vista previa al tamaño de la imagen al abrirla, salvo si está anclada o maximizada. Límite: 85 % de la pantalla." },
        { L"TipHover",    L"Al pasar el ratón ~0,3 s sobre un archivo del Explorador se muestra una tarjeta junto al cursor (miniatura + detalles). Espacio la abre en vista previa aunque no esté seleccionada." },
        { L"TipStartup",  L"Inicia 4Peek automáticamente al iniciar sesión en Windows (clave Run de HKCU)." },
        { nullptr, nullptr }
    };
    for (const Str* s = es; s->k && g_catN < CAT_MAX; ++s) {
        wcsncpy_s(g_cat[g_catN][0], CAT_LEN, s->k, _TRUNCATE);
        wcsncpy_s(g_cat[g_catN][1], CAT_LEN, s->v, _TRUNCATE);
        ++g_catN;
    }
}

/* Language setting: 0 = automatic, 1 = English, then this table. */
static const struct { const WCHAR* code; const WCHAR* name; } g_langs[] = {
    { L"es",    L"Espa\u00F1ol" },
    { L"de",    L"Deutsch" },
    { L"fr",    L"Fran\u00E7ais" },
    { L"it",    L"Italiano" },
    { L"ja",    L"\u65E5\u672C\u8A9E" },
    { L"ko",    L"\uD55C\uAD6D\uC5B4" },
    { L"nl",    L"Nederlands" },
    { L"pl",    L"Polski" },
    { L"pt-BR", L"Portugu\u00EAs (Brasil)" },
    { L"pt",    L"Portugu\u00EAs" },
    { L"ru",    L"\u0420\u0443\u0441\u0441\u043A\u0438\u0439" },
    { L"uk",    L"\u0423\u043A\u0440\u0430\u0457\u043D\u0441\u044C\u043A\u0430" },
    { L"zh-TW", L"\u7E41\u9AD4\u4E2D\u6587" },
    { L"zh",    L"\u7B80\u4F53\u4E2D\u6587" },
};

void ApplyLanguage()
{
    g_catN = 0;
    /* Zen-Peek style forced pick; 0 = follow the system UI language. */
    if (g_settings.Language == 1) return; /* English (built-in) */

    const WCHAR* code = nullptr;
    if (g_settings.Language >= 2 && g_settings.Language < 2 + (int)_countof(g_langs)) {
        code = g_langs[g_settings.Language - 2].code;
    } else {
        const LANGID lid = GetUserDefaultUILanguage();
        switch (PRIMARYLANGID(lid)) {
        case LANG_SPANISH:    code = L"es"; break;
        case LANG_GERMAN:     code = L"de"; break;
        case LANG_FRENCH:     code = L"fr"; break;
        case LANG_ITALIAN:    code = L"it"; break;
        case LANG_JAPANESE:   code = L"ja"; break;
        case LANG_KOREAN:     code = L"ko"; break;
        case LANG_DUTCH:      code = L"nl"; break;
        case LANG_POLISH:     code = L"pl"; break;
        case LANG_PORTUGUESE: code = SUBLANGID(lid) == SUBLANG_PORTUGUESE_BRAZILIAN ? L"pt-BR" : L"pt"; break;
        case LANG_RUSSIAN:    code = L"ru"; break;
        case LANG_UKRAINIAN:  code = L"uk"; break;
        case LANG_CHINESE: { /* Taiwan, Hong Kong and Macau write Traditional */
            const WORD sub = SUBLANGID(lid);
            code = sub == SUBLANG_CHINESE_TRADITIONAL || sub == SUBLANG_CHINESE_HONGKONG
                   || sub == SUBLANG_CHINESE_MACAU ? L"zh-TW" : L"zh";
            break;
        }
        default: return;
        }
    }
    WCHAR name[32];
    swprintf_s(name, L"4Peek-%s.ini", code);

    /* Always load from the folder of the EXE (not the CWD). */
    WCHAR path[MAX_PATH];
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    PathRemoveFileSpecW(path);
    PathAppendW(path, name);

    /* Language files are UTF-8 (no BOM required). */
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;

    DWORD sz = GetFileSize(h, nullptr);
    if (sz == 0 || sz > 1 << 20) { CloseHandle(h); return; }
    char* raw = (char*)HeapAlloc(GetProcessHeap(), 0, sz + 1);
    if (!raw) { CloseHandle(h); return; }
    DWORD rd = 0;
    BOOL readOk = TRUE;
    while (rd < sz) {
        DWORD got = 0;
        if (!ReadFile(h, raw + rd, sz - rd, &got, nullptr) || !got) { readOk = FALSE; break; }
        rd += got;
    }
    CloseHandle(h);
    if (!readOk) { HeapFree(GetProcessHeap(), 0, raw); return; }
    raw[rd] = 0;

    int wlen = MultiByteToWideChar(CP_UTF8, 0, raw, (int)rd, nullptr, 0);
    WCHAR* wbuf = (WCHAR*)HeapAlloc(GetProcessHeap(), 0, (wlen + 1) * 2);
    if (!wbuf) { HeapFree(GetProcessHeap(), 0, raw); return; }
    MultiByteToWideChar(CP_UTF8, 0, raw, (int)rd, wbuf, wlen);
    wbuf[wlen] = 0;
    HeapFree(GetProcessHeap(), 0, raw);

    WCHAR* ctx = nullptr;
    for (WCHAR* line = wcstok_s(wbuf, L"\r\n", &ctx); line && g_catN < CAT_MAX; line = wcstok_s(nullptr, L"\r\n", &ctx)) {
        if (line[0] == 0 || line[0] == L';' || line[0] == L'[') continue;
        WCHAR* eq = wcschr(line, L'=');
        if (!eq) continue;
        *eq++ = 0;
        /* trim key */
        WCHAR* k = line;
        while (*k == L' ' || *k == L'\t') ++k;
        WCHAR* ke = k + wcslen(k);
        while (ke > k && (ke[-1] == L' ' || ke[-1] == L'\t')) *--ke = 0;
        if (!*k) continue;
        wcsncpy_s(g_cat[g_catN][0], CAT_LEN, k, _TRUNCATE);
        wcsncpy_s(g_cat[g_catN][1], CAT_LEN, eq, _TRUNCATE);
        ++g_catN;
    }
    HeapFree(GetProcessHeap(), 0, wbuf);
}

static void IniPath(WCHAR* out)
{
    GetModuleFileNameW(nullptr, out, MAX_PATH);
    PathRemoveFileSpecW(out);
    PathAppendW(out, L"4Peek.ini");
}

/* One table drives LoadSettings + SaveSettings (same keys, defaults and order). */
static const struct { const WCHAR* key; int* val; int def; } g_setKeys[] = {
    { L"StartWithWindows", &g_settings.StartWithWindows, 0       },
    { L"Theme",            &g_settings.Theme,            0       },
    { L"MaxTextBytes",     &g_settings.MaxTextBytes,     4 << 20 },
    { L"TopMost",          &g_settings.TopMost,          1       },
    { L"AutoClose",        &g_settings.AutoClose,        1       },
    { L"ConfirmDelete",    &g_settings.ConfirmDelete,    1       },
    { L"FilmStrip",        &g_settings.FilmStrip,        1       },
    { L"AutoFitImage",     &g_settings.AutoFitImage,     1       },
    { L"HoverCards",       &g_settings.HoverCards,       1       },
    { L"Language",         &g_settings.Language,         0       },
    { L"UpdateCheck",      &g_settings.UpdateCheck,      1       },
};

void LoadSettings()
{
    WCHAR p[MAX_PATH]; IniPath(p);
    for (const auto& s : g_setKeys)
        *s.val = GetPrivateProfileIntW(L"Settings", s.key, s.def, p);

    /* INI files are user-editable: clamp every persisted value before it can
       influence allocations, window sizes, combo indexes or boolean logic. */
    g_settings.StartWithWindows = !!g_settings.StartWithWindows;
    g_settings.Theme = MaxVal(0, MinVal(2, g_settings.Theme));
    if (g_settings.MaxTextBytes < (64 << 10) || g_settings.MaxTextBytes > (100 << 20))
        g_settings.MaxTextBytes = 4 << 20;
    g_settings.TopMost = !!g_settings.TopMost;
    g_settings.AutoClose = !!g_settings.AutoClose;
    g_settings.ConfirmDelete = !!g_settings.ConfirmDelete;
    g_settings.FilmStrip = !!g_settings.FilmStrip;
    g_settings.AutoFitImage = !!g_settings.AutoFitImage;
    g_settings.HoverCards = !!g_settings.HoverCards;
    g_settings.Language = MaxVal(0, MinVal(1 + (int)_countof(g_langs), g_settings.Language));
    g_settings.UpdateCheck = !!g_settings.UpdateCheck;

    /* extra file-manager window classes for Space + hover (INI-only, no UI) */
    WCHAR extra[512] = {};
    GetPrivateProfileStringW(L"Settings", L"ExtraWindows", L"", extra,
                             (DWORD)_countof(extra), p);
    HookSetExtraWindows(extra);
}

/* lister column widths ([List] in 4Peek.ini), 96-dpi pixels */
void ListColsLoad(int* w, int n)
{
    WCHAR p[MAX_PATH], k[8]; IniPath(p);
    for (int i = 0; i < n; ++i) {
        swprintf_s(k, L"Col%d", i);
        const int v = (int)GetPrivateProfileIntW(L"List", k, w[i], p);
        if (v >= 0 && v <= 2000) w[i] = v;
    }
}

void ListColsSave(const int* w, int n)
{
    WCHAR p[MAX_PATH], k[8], v[16]; IniPath(p);
    for (int i = 0; i < n; ++i) {
        swprintf_s(k, L"Col%d", i);
        swprintf_s(v, L"%d", w[i]);
        WritePrivateProfileStringW(L"List", k, v, p);
    }
}

/* [Monitors] cached: MonitorSizeLoad opened and parsed the whole INI file on
   every viewer open / navigation. Nothing else writes these keys, and
   MonitorSizeSave writes through both the file and the cache. */
#define MON_CACHE 16
static struct { WCHAR key[64]; int w, h, valid; } g_monCache[MON_CACHE];
static SRWLOCK g_monLock = SRWLOCK_INIT;

BOOL MonitorSizeLoad(const WCHAR* key, int* w, int* h)
{
    AcquireSRWLockShared(&g_monLock);
    for (int i = 0; i < MON_CACHE; ++i) {
        if (g_monCache[i].valid && !wcscmp(g_monCache[i].key, key)) {
            *w = g_monCache[i].w;
            *h = g_monCache[i].h;
            ReleaseSRWLockShared(&g_monLock);
            return TRUE;
        }
    }
    ReleaseSRWLockShared(&g_monLock);
    WCHAR p[MAX_PATH], v[32];
    IniPath(p);
    if (!GetPrivateProfileStringW(L"Monitors", key, L"", v, 32, p)) return FALSE;
    WCHAR* endW = nullptr;
    const long width = wcstol(v, &endW, 10);
    if (endW == v || *endW != L'x') return FALSE;
    WCHAR* endH = nullptr;
    const long height = wcstol(endW + 1, &endH, 10);
    if (endH == endW + 1 || *endH || width < 200 || width > 32768 ||
        height < 150 || height > 32768) return FALSE;
    *w = (int)width;
    *h = (int)height;
    AcquireSRWLockExclusive(&g_monLock);
    int slot = 0;
    for (int i = 0; i < MON_CACHE; ++i)
        if (!g_monCache[i].valid || !wcscmp(g_monCache[i].key, key)) { slot = i; break; }
    wcsncpy_s(g_monCache[slot].key, 64, key, _TRUNCATE);
    g_monCache[slot].w = *w;
    g_monCache[slot].h = *h;
    g_monCache[slot].valid = TRUE;
    ReleaseSRWLockExclusive(&g_monLock);
    return TRUE;
}

void MonitorSizeSave(const WCHAR* key, int w, int h)
{
    WCHAR p[MAX_PATH], v[32];
    IniPath(p);
    swprintf_s(v, L"%dx%d", w, h);
    WritePrivateProfileStringW(L"Monitors", key, v, p);
    AcquireSRWLockExclusive(&g_monLock);
    for (int i = 0; i < MON_CACHE; ++i)
        if (g_monCache[i].valid && !wcscmp(g_monCache[i].key, key)) {
            g_monCache[i].w = w;
            g_monCache[i].h = h;
            break;
        }
    ReleaseSRWLockExclusive(&g_monLock);
}

void SaveSettings()
{
    WCHAR p[MAX_PATH]; IniPath(p);
    for (const auto& s : g_setKeys) {
        WCHAR b[16];
        swprintf_s(b, L"%d", *s.val);
        WritePrivateProfileStringW(L"Settings", s.key, b, p);
    }
}

static BOOL StartupOn()
{
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_READ, &k)) return FALSE;
    DWORD t, cb = 0;
    LONG r = RegQueryValueExW(k, APP_NAME, nullptr, &t, nullptr, &cb);
    RegCloseKey(k);
    return r == ERROR_SUCCESS;
}

static void StartupSet(BOOL on)
{
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_SET_VALUE, &k)) return;
    if (on) {
        WCHAR path[MAX_PATH], cmd[MAX_PATH+4];
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        swprintf_s(cmd, L"\"%s\"", path);
        RegSetValueExW(k, APP_NAME, 0, REG_SZ, (BYTE*)cmd, (DWORD)(wcslen(cmd)+1)*2);
    } else {
        RegDeleteValueW(k, APP_NAME);
    }
    RegCloseKey(k);
    g_settings.StartWithWindows = on ? 1 : 0;
    SaveSettings();
}

/* Information box with the Vista+ TaskDialog look (as in 4Tab). ESC and the
   close button work although there is only one button. */
static HWND g_hwndInfo = nullptr;

static HRESULT CALLBACK TaskInfoProc(HWND h, UINT msg, WPARAM, LPARAM, LONG_PTR)
{
    if (msg == TDN_CREATED) { g_hwndInfo = h; SetForegroundWindow(h); }
    else if (msg == TDN_DESTROYED) g_hwndInfo = nullptr;
    return S_OK;
}

static void TaskInfo(HWND owner, const WCHAR* text)
{
    if (g_hwndInfo) { SetForegroundWindow(g_hwndInfo); return; } /* never stack them */
    const TASKDIALOG_BUTTON ok = { IDOK, Tr(L"OK") };
    TASKDIALOGCONFIG c = {};
    c.cbSize = sizeof(c);
    c.hwndParent = owner && IsWindowVisible(owner) ? owner : nullptr; /* else centre on the monitor */
    c.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | (c.hwndParent ? TDF_POSITION_RELATIVE_TO_WINDOW : 0);
    c.pszWindowTitle = APP_NAME;
    c.pszMainIcon = TD_INFORMATION_ICON;
    c.pszContent = text;
    c.cButtons = 1;
    c.pButtons = &ok;
    c.nDefaultButton = IDOK;
    c.pfCallback = TaskInfoProc;
    TaskDialogIndirect(&c, nullptr, nullptr, nullptr);
}

/* tray-thread only: tooltip note (e.g. "Everything is elevated — …") */
static WCHAR g_trayNote[192] = {};

static void TrayAdd(HWND hwnd)
{
    ZeroMemory(&g_nid, sizeof(g_nid));
    g_trayNote[0] = 0; /* a re-added icon carries no note: let it be set again */
    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAYICON;
    g_nid.hIcon = LoadIconW(g_hInst, MAKEINTRESOURCEW(1));
    if (!g_nid.hIcon) g_nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wcscpy_s(g_nid.szTip, APP_NAME L" " APP_VERSION);
    Shell_NotifyIconW(NIM_ADD, &g_nid);
}

void TraySetNote(const WCHAR* note)
{
    if (!note) note = L"";
    if (!wcscmp(note, g_trayNote)) return;
    wcsncpy_s(g_trayNote, note, _TRUNCATE);
    WCHAR tip[128];
    if (g_trayNote[0])
        _snwprintf_s(tip, _countof(tip), _TRUNCATE, L"%ls %ls \x2014 %ls",
                     APP_NAME, APP_VERSION, g_trayNote);
    else
        swprintf_s(tip, L"%ls %ls", APP_NAME, APP_VERSION);
    g_nid.uFlags |= NIF_TIP;
    wcsncpy_s(g_nid.szTip, tip, _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

static void TrayDel() { Shell_NotifyIconW(NIM_DELETE, &g_nid); }


#if defined(_MSC_VER)
#if _MSC_VER >= 1950
#define VS_NAME L"Visual Studio 2026"
#elif _MSC_VER >= 1930
#define VS_NAME L"Visual Studio 2022"
#elif _MSC_VER >= 1920
#define VS_NAME L"Visual Studio 2019"
#else
#define VS_NAME L"Visual Studio"
#endif
#endif

static void AboutText(HWND h)
{
    /* __DATE__/__TIME__ are narrow; expand to wide at runtime */
    char builtA[64]; wsprintfA(builtA, "%s %s", __DATE__, __TIME__);
    WCHAR built[64]; MultiByteToWideChar(CP_ACP, 0, builtA, -1, built, 64);
    WCHAR b[256], host[96] = L"", os[96], cc[128];
    USHORT pm = 0, nm = 0;

    typedef BOOL (WINAPI *PFN_IsWow64Process2)(HANDLE, USHORT*, USHORT*);
    typedef LONG (WINAPI *PFN_RtlGetVersion)(OSVERSIONINFOW*);
    auto pIW2 = (PFN_IsWow64Process2)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "IsWow64Process2");
    auto pRGV = (PFN_RtlGetVersion)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");

    if (pIW2 && pIW2(GetCurrentProcess(), &pm, &nm)) {
        if (nm == 0xAA64 && wcscmp(APP_ARCH, L"ARM64")) /* IMAGE_FILE_MACHINE_ARM64 */
            swprintf_s(host, L" (%s)", L"emulated on ARM64");
        else if (pm != 0)
            swprintf_s(host, L" (%s)", L"32-bit on 64-bit Windows");
    }
    swprintf_s(b, L"%s %s \x2014 %s%s", Tr(L"Version"), APP_VERSION, APP_ARCH, host);
    SetDlgItemTextW(h, IDC_ABOUT_VER, b);
    SetDlgItemTextW(h, IDC_ABOUT_DESC, Tr(L"Desc"));
    swprintf_s(b, L"Copyright \xA9 %s %s", APP_YEAR, APP_AUTHOR);
    SetDlgItemTextW(h, IDC_ABOUT_COPY, b);

    OSVERSIONINFOW vi = { sizeof(vi) };
    if (pRGV && pRGV(&vi) == 0)
        swprintf_s(os, L"Windows %d (build %lu)", vi.dwBuildNumber >= 22000 ? 11 : (int)vi.dwMajorVersion, vi.dwBuildNumber);
    else
        wcscpy_s(os, L"Windows");

#if defined(_MSC_VER)
    swprintf_s(cc, L"Microsoft Visual C++ %d.%02d (%s)", _MSC_VER / 100, _MSC_VER % 100, VS_NAME);
#else
    wcscpy_s(cc, L"unknown");
#endif
    swprintf_s(b, L"%s: %s\r\n%s: %s", Tr(L"Built"), built, Tr(L"Running on"), os);
    SetDlgItemTextW(h, IDC_ABOUT_SYS, b);
    SetDlgItemTextW(h, IDC_ABOUT_RENDERER, L"GDI+ / WIC");
    swprintf_s(b, L"%s: %s", Tr(L"Compiler"), cc);
    SetDlgItemTextW(h, IDC_ABOUT_CC, b);

    SetDlgItemTextW(h, IDOK, Tr(L"OK"));
    SetWindowTextW(h, Tr(L"About"));
}

static INT_PTR CALLBACK AboutProc(HWND h, UINT msg, WPARAM wp, LPARAM)
{
    switch (msg) {
    case WM_INITDIALOG: {
        SendMessageW(h, WM_SETICON, ICON_BIG, (LPARAM)LoadIconW(g_hInst, MAKEINTRESOURCEW(IDI_4PEEK)));
        AboutText(h);
        /* Dark title bar when system is dark (Win10 1809+) */
        BOOL dark = ThemeDark();
        DwmSetWindowAttribute(h, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK || LOWORD(wp) == IDCANCEL) {
            EndDialog(h, LOWORD(wp));
            return TRUE;
        }
        break;
    }
    return FALSE;
}

/* ---------- Options dialog (all 4Peek.ini settings + per-control tooltips) ---------- */

static HWND g_optTip = nullptr;

static void OptionsAddTip(HWND h, int id, const WCHAR* tipKey)
{
    if (!g_optTip) return;
    TOOLINFO ti = { sizeof(ti) };
    ti.hwnd = h;
    ti.uFlags = TTF_SUBCLASS | TTF_IDISHWND;
    ti.uId = (UINT_PTR)GetDlgItem(h, id);
    ti.lpszText = (LPWSTR)Tr(tipKey);
    if (ti.uId) SendMessageW(g_optTip, TTM_ADDTOOL, 0, (LPARAM)&ti);
}

static void OptionsUpdateStatus(HWND h)
{
    if (!h || !IsWindow(h)) return;
    if (UpdateIsRunning()) {
        SetDlgItemTextW(h, IDC_OPT_UPDATE_STATUS, Tr(L"UpdateChecking"));
        return;
    }
    if (UpdateHasStagedUpdate()) {
        SetDlgItemTextW(h, IDC_OPT_UPDATE_STATUS, Tr(L"UpdateStaged"));
        return;
    }
    const ULONGLONG stamp = UpdateLastCheckTime();
    if (!stamp) {
        SetDlgItemTextW(h, IDC_OPT_UPDATE_STATUS, Tr(L"UpdateNever"));
        return;
    }
    /* UpdNow stores UTC seconds; FormatDateW renders date + time in the
       user's locale (DATE_SHORTDATE + GetTimeFormatW), same as everywhere
       else — the old "%04d-%02d-%02d %02d:%02d" ignored the local format.
       It returns void: an empty string is its failure sign. */
    ULARGE_INTEGER ft64;
    ft64.QuadPart = ((ULONGLONG)stamp + 11644473600ULL) * 10000000ULL;
    const FILETIME ft = { ft64.LowPart, ft64.HighPart };
    WCHAR when[128];
    FormatDateW(&ft, when, _countof(when));
    if (!when[0]) {
        SetDlgItemTextW(h, IDC_OPT_UPDATE_STATUS, Tr(L"UpdateNever"));
        return;
    }
    WCHAR b[192];
    swprintf_s(b, L"%s: %s", Tr(L"LastCheck"), when);
    SetDlgItemTextW(h, IDC_OPT_UPDATE_STATUS, b);
}

static INT_PTR CALLBACK OptionsProc(HWND h, UINT msg, WPARAM wp, LPARAM)
{
    switch (msg) {
    case WM_INITDIALOG: {
        SendMessageW(h, WM_SETICON, ICON_BIG, (LPARAM)LoadIconW(g_hInst, MAKEINTRESOURCEW(IDI_4PEEK)));
        SetWindowTextW(h, Tr(L"Options"));
        BOOL dark = ThemeDark();
        DwmSetWindowAttribute(h, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));

        /* labels */
        SetDlgItemTextW(h, IDC_OPT_THEME_L, Tr(L"Theme"));
        SetDlgItemTextW(h, IDC_OPT_LANG_L, Tr(L"Language"));
        SetDlgItemTextW(h, IDC_OPT_MAXTEXT_L, Tr(L"MaxText"));
        /* combos */
        HWND c = GetDlgItem(h, IDC_OPT_THEME);
        SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)Tr(L"ThemeAuto"));
        SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)Tr(L"ThemeLight"));
        SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)Tr(L"ThemeDark"));
        SendMessageW(c, CB_SETCURSEL, (WPARAM)MaxVal(0, MinVal(2, g_settings.Theme)), 0);
        c = GetDlgItem(h, IDC_OPT_LANG);
        SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)Tr(L"LangAuto"));
        SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)L"English");
        for (const auto& l : g_langs)
            SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)l.name);
        SendMessageW(c, CB_SETCURSEL, (WPARAM)MaxVal(0, MinVal(1 + (int)_countof(g_langs), g_settings.Language)), 0);
        WCHAR kb[16];
        swprintf_s(kb, L"%d", g_settings.MaxTextBytes / 1024);
        SetDlgItemTextW(h, IDC_OPT_MAXTEXT, kb);
        /* checkboxes */
        SetDlgItemTextW(h, IDC_OPT_TOPMOST, Tr(L"TopMost"));
        SetDlgItemTextW(h, IDC_OPT_AUTOCLOSE, Tr(L"AutoClose"));
        SetDlgItemTextW(h, IDC_OPT_CONFIRMDEL, Tr(L"ConfirmDel"));
        SetDlgItemTextW(h, IDC_OPT_STRIP, Tr(L"FilmStrip"));
        SetDlgItemTextW(h, IDC_OPT_AUTOFIT, Tr(L"AutoFitImage"));
        SetDlgItemTextW(h, IDC_OPT_HOVER, Tr(L"HoverCards"));
        SetDlgItemTextW(h, IDC_OPT_STARTUP, Tr(L"StartupOn"));
        SetDlgItemTextW(h, IDC_OPT_UPDATE, Tr(L"UpdateAuto"));
        SetDlgItemTextW(h, IDC_OPT_UPDATE_NOW, Tr(L"UpdateNow"));
        CheckDlgButton(h, IDC_OPT_UPDATE, g_settings.UpdateCheck ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(h, IDC_OPT_TOPMOST,     g_settings.TopMost ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(h, IDC_OPT_AUTOCLOSE,   g_settings.AutoClose ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(h, IDC_OPT_CONFIRMDEL,  g_settings.ConfirmDelete ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(h, IDC_OPT_STRIP,       g_settings.FilmStrip ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(h, IDC_OPT_AUTOFIT,     g_settings.AutoFitImage ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(h, IDC_OPT_HOVER,       g_settings.HoverCards ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(h, IDC_OPT_STARTUP,     StartupOn() ? BST_CHECKED : BST_UNCHECKED);
        SetDlgItemTextW(h, IDOK, Tr(L"OK"));
        SetDlgItemTextW(h, IDCANCEL, Tr(L"Cancel"));

        /* per-control tooltips (detailed descriptions of every option) */
        g_optTip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASS, nullptr,
            WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP, 0, 0, 0, 0, h, nullptr, g_hInst, nullptr);
        if (g_optTip) {
            HDC dc = GetDC(h);
            const int dpi = dc ? GetDeviceCaps(dc, LOGPIXELSX) : 96;
            if (dc) ReleaseDC(h, dc);
            SendMessageW(g_optTip, TTM_SETMAXTIPWIDTH, 0, MulDiv(300, dpi > 0 ? dpi : 96, 96));
        }
        OptionsAddTip(h, IDC_OPT_THEME,      L"TipTheme");
        OptionsAddTip(h, IDC_OPT_LANG,       L"TipLang");
        OptionsAddTip(h, IDC_OPT_MAXTEXT,    L"TipMaxText");
        OptionsAddTip(h, IDC_OPT_TOPMOST,    L"TipTopMost");
        OptionsAddTip(h, IDC_OPT_AUTOCLOSE,  L"TipAutoClose");
        OptionsAddTip(h, IDC_OPT_CONFIRMDEL, L"TipConfirmDel");
        OptionsAddTip(h, IDC_OPT_STRIP,      L"TipStrip");
        OptionsAddTip(h, IDC_OPT_AUTOFIT,    L"TipAutoFit");
        OptionsAddTip(h, IDC_OPT_HOVER,      L"TipHover");
        OptionsAddTip(h, IDC_OPT_STARTUP,    L"TipStartup");
        OptionsAddTip(h, IDC_OPT_UPDATE,     L"TipUpdateAuto");
        g_hwndOptions = h;
        OptionsUpdateStatus(h);
        return TRUE;
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDOK: {
            g_settings.Theme = (int)SendDlgItemMessageW(h, IDC_OPT_THEME, CB_GETCURSEL, 0, 0);
            g_settings.Language = (int)SendDlgItemMessageW(h, IDC_OPT_LANG, CB_GETCURSEL, 0, 0);
            WCHAR kb[16] = {};
            GetDlgItemTextW(h, IDC_OPT_MAXTEXT, kb, 16);
            int v = _wtoi(kb);
            if (v >= 64 && v <= 102400) g_settings.MaxTextBytes = v * 1024;
            g_settings.TopMost        = IsDlgButtonChecked(h, IDC_OPT_TOPMOST) ? 1 : 0;
            g_settings.AutoClose      = IsDlgButtonChecked(h, IDC_OPT_AUTOCLOSE) ? 1 : 0;
            g_settings.ConfirmDelete  = IsDlgButtonChecked(h, IDC_OPT_CONFIRMDEL) ? 1 : 0;
            g_settings.FilmStrip      = IsDlgButtonChecked(h, IDC_OPT_STRIP) ? 1 : 0;
            g_settings.AutoFitImage   = IsDlgButtonChecked(h, IDC_OPT_AUTOFIT) ? 1 : 0;
            g_settings.HoverCards     = IsDlgButtonChecked(h, IDC_OPT_HOVER) ? 1 : 0;
            g_settings.UpdateCheck    = IsDlgButtonChecked(h, IDC_OPT_UPDATE) ? 1 : 0;
            BOOL startup = IsDlgButtonChecked(h, IDC_OPT_STARTUP) ? TRUE : FALSE;
            if (startup != StartupOn()) StartupSet(startup);
            SaveSettings();
            if (g_settings.UpdateCheck && UpdateAutoDue()) UpdateStart(FALSE);
            HoverSetEnabled(FALSE); /* stop the hover thread while the catalog is rebuilt */
            ApplyLanguage();
            ApplyBuiltinSpanish();
            TrRebuildIndex(); /* every ApplyLanguage exit path, incl. early returns */
            ViewerOnLanguageChanged(); /* remeasure the title-bar buttons in the new language */
            ThemeRefresh();
            if (g_hwndViewer) {
                /* repaint + re-host handler + topmost, all in one broadcast */
                SendMessageW(g_hwndViewer, WM_SETTINGCHANGE, 0, (LPARAM)L"4PeekOptions");
                HWND after = g_settings.TopMost ? HWND_TOPMOST : HWND_NOTOPMOST;
                SetWindowPos(g_hwndViewer, after, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
            HoverSetEnabled(g_settings.HoverCards);
            EndDialog(h, IDOK);
            return TRUE;
        }
        case IDC_OPT_UPDATE_NOW:
            if (!UpdateStart(TRUE)) {
                SetDlgItemTextW(h, IDC_OPT_UPDATE_STATUS,
                    UpdateIsRunning() ? Tr(L"UpdateBusy") : UpdateGetResult());
            } else {
                OptionsUpdateStatus(h);
            }
            return TRUE;
        case IDCANCEL:
            EndDialog(h, IDCANCEL);
            return TRUE;
        }
        break;
    case WM_DESTROY:
        g_hwndOptions = nullptr;
        g_optTip = nullptr;
        break;
    }
    return FALSE;
}

static void TrayMenu(HWND hwnd)
{
    HMENU m = CreatePopupMenu();
    if (!m) return;
    POINT pt = {};
    GetCursorPos(&pt);
    /* default item: bold, also opened by double-clicking the tray icon */
    AppendMenuW(m, MF_STRING, ID_TRAY_OPTIONS, Tr(L"Options"));
    SetMenuDefaultItem(m, ID_TRAY_OPTIONS, FALSE); /* AppendMenu ignores MF_DEFAULT */
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_TRAY_UPDATE_CHECK, Tr(L"CheckUpdates"));
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_TRAY_ABOUT, Tr(L"About"));
    AppendMenuW(m, MF_STRING, ID_TRAY_QUIT,  Tr(L"Quit"));
    SetForegroundWindow(hwnd);
    TrackPopupMenu(m, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
    PostMessageW(hwnd, WM_NULL, 0, 0); /* next click outside dismisses the menu */
    DestroyMenu(m);
}

static LRESULT CALLBACK TrayProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    static UINT s_taskbarCreated = 0;
    if (s_taskbarCreated && msg == s_taskbarCreated) { TrayAdd(hwnd); return 0; } /* Explorer restarted */

    switch (msg) {
    case WM_CREATE:
        g_hwndTray = hwnd;   /* BEFORE hook: hook posts to g_hwndTray */
        s_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
        TrayAdd(hwnd);
        HookInstall(); /* same thread as the main message pump */
        return 0;
    case WM_TRAYICON:
        if (lp == WM_RBUTTONUP) TrayMenu(hwnd);
        /* double-click = the bold default item: Options */
        else if (lp == WM_LBUTTONDBLCLK)
            PostMessageW(hwnd, WM_COMMAND, MAKEWPARAM(ID_TRAY_OPTIONS, 0), 0);
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case ID_TRAY_QUIT:    DestroyWindow(hwnd); break;
        case ID_TRAY_OPTIONS:
            /* a second double-click on the tray must not stack dialogs */
            if (g_hwndOptions) SetForegroundWindow(g_hwndOptions);
            else DialogBoxParamW(g_hInst, MAKEINTRESOURCEW(IDD_OPTIONSBOX), hwnd, OptionsProc, 0);
            break;
        case ID_TRAY_UPDATE_CHECK:
            if (!UpdateStart(TRUE))
                TaskInfo(hwnd, UpdateIsRunning() ? Tr(L"UpdateBusy") : UpdateGetResult());
            break;
        case ID_TRAY_ABOUT:
            DialogBoxParamW(g_hInst, MAKEINTRESOURCEW(IDD_ABOUTBOX), hwnd, AboutProc, 0);
            break;
        }
        return 0;
    case WM_APP_UPDATE_DONE: {
        const BOOL manual = wp ? TRUE : FALSE;
        const BOOL answered = lp ? TRUE : FALSE;
        UpdateNoteCheckDone(answered);
        OptionsUpdateStatus(g_hwndOptions);
        if (manual || UpdateHasStagedUpdate())
            TaskInfo(g_hwndOptions ? g_hwndOptions : hwnd, UpdateGetResult());
        return 0;
    }
        case WM_SHOW_PREVIEW: {
        /* wParam = Explorer HWND at Space time (monitor anchor) */
        ViewerSetAnchor((HWND)wp);
        WCHAR path[LONG_PATH] = {};
        BOOL have = HoverGetPath(path, _countof(path));
        if (!have)
            have = GetSelectedPath(path, _countof(path));
        if (!have) {
            /* give Explorer a moment without freezing the LL keyboard hook:
               it only runs while this thread peeks messages, and Sleep(30)
               left every keystroke in the system waiting behind it */
            const ULONGLONG until = GetTickCount64() + 30;
            MSG m;
            do {
                MsgWaitForMultipleObjects(0, nullptr, FALSE, 30, QS_ALLINPUT);
                PeekMessageW(&m, nullptr, 0, 0, PM_NOREMOVE);
            } while (GetTickCount64() < until);
            have = GetSelectedPath(path, _countof(path));
        }
        if (!have)
            have = GetSelectedPathViaClipboard(path, _countof(path));
        if (have && path[0]) {
            wcsncpy_s(g_path, path, _TRUNCATE);
            HookSetOpen(TRUE);
            HoverHide();
            ViewerShow(g_path);
            TraySetNote(L""); /* preview worked: any stale elevation note goes */
        } else {
            HookSetOpen(FALSE);
        }
        return 0;
    }
    case WM_APP_SET_NOTE: {
        /* hover thread: heap-allocated tooltip note (empty string clears) */
        WCHAR* note = (WCHAR*)lp;
        if (note) {
            TraySetNote(note);
            HeapFree(GetProcessHeap(), 0, note);
        }
        return 0;
    }
    case WM_HIDE_PREVIEW:
        ViewerHide(); HookSetOpen(FALSE); return 0;
    case WM_ZOOM_PREVIEW:
        ViewerZoom((int)wp); return 0;

    case WM_NAV_FILE: {
        /* a held arrow queues faster than files load: add them up */
        int steps = (int)wp;
        MSG m;
        while (PeekMessageW(&m, hwnd, WM_NAV_FILE, WM_NAV_FILE, PM_REMOVE)) steps += (int)m.wParam;
        if (steps) ViewerNav(steps);
        return 0;
    }
    case WM_TIMER:
        if (wp == IDT_IDLE_TRIM) {
            KillTimer(hwnd, IDT_IDLE_TRIM);
            ViewerDestroy();
        }
        return 0;
    case WM_SETTINGCHANGE:
        LocaleCacheRefresh(); /* the user may have changed region formats */
        ThemeRefresh(); return 0;
    case WM_DESTROY:
        KillTimer(hwnd, IDT_IDLE_TRIM);
        HoverDestroy();
        ViewerDestroy();
        PreviewShutdown();
        UpdateSetNotifyWindow(nullptr); /* don't post to a destroyed HWND */
        HookUninstall(); TrayDel(); PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

/* --pgo-train: deterministic, offline PGO workload.  Deliberately avoids
   third-party Shell thumbnail providers: an IPreview/thumbnail extension can
   block indefinitely on a hosted runner and is not required to train the
   built-in decode/layout/tokenize paths.  The workflow also enforces a hard
   process timeout and prints the last completed stage on failure. */
static void PgoStage(const char* stage)
{
    HANDLE h = CreateFileW(L"4Peek.pgo-stage", GENERIC_WRITE, FILE_SHARE_READ,
                           nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    const DWORD bytes = (DWORD)strlen(stage);
    WriteFile(h, stage, bytes, &written, nullptr);
    FlushFileBuffers(h);
    CloseHandle(h);
}

static BOOL TrainWrite(const WCHAR* dir, const char* name, const char* data)
{
    WCHAR p[MAX_PATH], wname[MAX_PATH];
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1, wname, _countof(wname)))
        return FALSE;
    if (swprintf_s(p, L"%s\\%s", dir, wname) < 0) return FALSE;
    HANDLE h = CreateFileW(p, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    const size_t len = strlen(data);
    DWORD written = 0;
    const BOOL ok = len <= MAXDWORD && WriteFile(h, data, (DWORD)len, &written, nullptr) &&
                    written == (DWORD)len;
    CloseHandle(h);
    return ok;
}

static void PgoCleanup(const WCHAR* dir)
{
    static const WCHAR* files[] = {
        L"train.cpp", L"train.py", L"train.json", L"train.ini", L"train.html",
        L"train.ps1", L"train.sql", L"train.log", L"train.md", L"train.txt",
        L"train.bmp", nullptr
    };
    WCHAR p[MAX_PATH];
    for (int i = 0; files[i]; ++i) {
        if (swprintf_s(p, L"%s\\%s", dir, files[i]) >= 0) DeleteFileW(p);
    }
    RemoveDirectoryW(dir);
}

static void PgoPump(DWORD ms)
{
    const ULONGLONG until = GetTickCount64() + ms;
    for (;;) {
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        const ULONGLONG now = GetTickCount64();
        if (now >= until) break;
        MsgWaitForMultipleObjects(0, nullptr, FALSE, (DWORD)(until - now), QS_ALLINPUT);
    }
}

/* one line per sample: did the native reader take it? CI prints the file.
   MAX_PATH * 3 held every ANSI name but a 259-char CJK name needs up to
   778 UTF-8 bytes, and the conversion silently failed there (empty name). */
static void PgoReport(HANDLE report, const WCHAR* name, BOOL ok)
{
    if (report == INVALID_HANDLE_VALUE) return;
    char line[1024 + 16], utf[1024] = {};
    WideCharToMultiByte(CP_UTF8, 0, name, -1, utf, sizeof(utf) - 1, nullptr, nullptr);
    const int n = sprintf_s(line, "%s %s\r\n", ok ? "ok  " : "FAIL", utf);
    DWORD written = 0;
    if (n > 0) WriteFile(report, line, (DWORD)n, &written, nullptr);
}

/* The real viewer over one sample of each format (folder pgo/): decoders,
   ZIP/XML/CFB readers, layout, painting, scrolling and navigation. Code the
   training never runs is built for SIZE by /USEPROFILE, so what is missing
   here ends up slower than in a plain Release build. */
static BOOL PgoViewer(const WCHAR* samples)
{
    WCHAR pat[MAX_PATH], first[MAX_PATH] = {};
    if (swprintf_s(pat, L"%s\\*", samples) < 0) return FALSE;
    HANDLE report = CreateFileW(L"4Peek.pgo-report", GENERIC_WRITE, FILE_SHARE_READ,
                                nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileW(pat, &fd);
    int files = 0;
    if (find != INVALID_HANDLE_VALUE) {
        do {
            WCHAR p[MAX_PATH];
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.' ||
                swprintf_s(p, L"%s\\%s", samples, fd.cFileName) < 0) continue;
            if (!first[0] || _wcsicmp(p, first) < 0) wcscpy_s(first, p);
            ++files;
            BOOL ok = TRUE; /* PDF, GIF and the rest are only checked by eye */
            if (DocKindForPath(p)) {
                char* rtf = nullptr; size_t n = 0; int pageTw = 0, marTw = 0;
                ok = LoadDocRtf(p, &rtf, &n, &pageTw, &marTw, nullptr, 0) && rtf;
                if (rtf) HeapFree(GetProcessHeap(), 0, rtf);
                DocCacheClear(); /* the viewer converts it again */
            } else if (IsSheetPath(p)) {
                OoxSheet sheet;
                ok = LoadSheetFile(p, &sheet);
            } else if (OoxKindForPath(p) != OOX_NONE) {
                /* listings (ISO/CHM/…) load through the text path */
                WCHAR* t = nullptr; size_t n = 0;
                ok = LoadTextFile(p, &t, &n, nullptr, 0) && t;
                if (t) HeapFree(GetProcessHeap(), 0, t);
            } else if (IsCoreImageExt(p)) {
                Gdiplus::Bitmap* image = nullptr;
                ok = LoadImageFileNoShell(p, &image, 1920) && image;
                delete image;
            }
            PgoReport(report, fd.cFileName, ok);
        } while (FindNextFileW(find, &fd));
        FindClose(find);
    }
    if (report != INVALID_HANDLE_VALUE) CloseHandle(report);
    if (!files) return FALSE;

    g_hInst = GetModuleHandleW(nullptr); /* wWinMain has not set it yet */
    LoadSettings();
    g_settings.AutoClose = FALSE; /* a runner may never give us the focus */
    ApplyLanguage();
    ApplyBuiltinSpanish();
    TrRebuildIndex();
    ThemeRefresh();
    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES };
    InitCommonControlsEx(&icc);
    PgoStage("viewer: opening samples");
    ViewerShow(first);
    /* two laps: cold, then with prefetch and caches warm */
    for (int i = 0; i < files * 2; ++i) {
        PgoPump(900);
        HWND v = FindWindowW(APP_CLASS_VIEW, nullptr);
        if (!v) return FALSE;
        static const WPARAM keys[] = { VK_DOWN, VK_DOWN, VK_NEXT, VK_NEXT, VK_END, VK_HOME,
                                       VK_OEM_PLUS, VK_OEM_PLUS, VK_OEM_MINUS, L'1' };
        for (WPARAM key : keys) {
            SendMessageW(v, WM_KEYDOWN, key, 0);
            UpdateWindow(v);
            PgoPump(15);
        }
        ViewerNav(1);
    }
    PgoStage("viewer: closing");
    ViewerHide();
    ViewerDestroy();
    PgoPump(1500); /* let the workers finish before the counters are written */
    return TRUE;
}

static int PgoTrain()
{
    /* Pin .pgc output next to the instrumented EXE / PGD. The workflow also
       sets VCPROFILE_PATH; reinforcing it in-process avoids cases where the
       child environment is incomplete or the loader resets it. */
    {
        WCHAR exeDir[MAX_PATH];
        if (GetModuleFileNameW(nullptr, exeDir, MAX_PATH)) {
            PathRemoveFileSpecW(exeDir);
            SetEnvironmentVariableW(L"VCPROFILE_PATH", exeDir);
            SetCurrentDirectoryW(exeDir);
        }
    }

    const char* currentStage = "initializing COM";
    PgoStage(currentStage);
    /* as wWinMain: the RichEdit pages need OLE for their pictures */
    const HRESULT co = OleInitialize(nullptr);
    if (FAILED(co)) return 1;

    currentStage = "creating temporary sample directory";
    PgoStage(currentStage);
    WCHAR tmp[MAX_PATH] = {}, dir[MAX_PATH] = {};
    const DWORD tempLen = GetTempPathW(_countof(tmp), tmp);
    if (!tempLen || tempLen >= _countof(tmp) ||
        !GetTempFileNameW(tmp, L"4PK", 0, dir)) {
        OleUninitialize();
        return 1;
    }
    /* GetTempFileName creates a file; replace it with a private unique folder. */
    if (!DeleteFileW(dir) || !CreateDirectoryW(dir, nullptr)) {
        DeleteFileW(dir);
        OleUninitialize();
        return 1;
    }

    static const char* samples[] = {
        "train.cpp", "// C++ sample\nint main(int argc, char** argv) {\n  /* block\n"
        "   comment */\n  const char* s = \"hello\\tworld\";\n  double v = 3.14e-2;\n"
        "  for (int i = 0; i < 100; ++i) if (i % 2 == 0) continue;\n  return 0;\n}\n",
        "train.py", "# python sample\ndef main():\n  d = {1: 'a', 2: None}\n"
        "  for k in range(10):\n    print(k, True)\n\nmain()\n",
        "train.json", "{\"ok\": true, \"n\": 42, \"list\": [1, 2.5, null, \"s\"]}\n",
        "train.ini", "[Section]\nKey=Value\nFlag=true\n; comment\n# also comment\n",
        "train.html", "<!doctype html>\n<html><body class=\"x\"><!-- c -->\n<p>hi</p></body></html>\n",
        "train.ps1", "# powershell\nfunction f { param($x) $true }\nf -x 1\n",
        "train.sql", "SELECT * FROM t WHERE a = 1 AND b LIKE 'x%'; -- done\n",
        "train.log", "2026-12-29 INFO boot ok\n2026-12-29 WARN low disk\n"
                     "2026-12-29 ERROR failed\n2026-12-29 DEBUG details\n",
        "train.md", "# Title\n\nSome **bold** and `code` text.\n\n- item\n",
        "train.txt", "plain text with\ttabs and\nmany lines of filler for the wrap path\n",
        nullptr
    };
    BOOL ok = TRUE;
    currentStage = "writing local text samples";
    PgoStage(currentStage);
    for (int si = 0; samples[si] && ok; si += 2)
        ok = TrainWrite(dir, samples[si], samples[si + 1]);

    static const WCHAR* textFiles[] = {
        L"train.cpp", L"train.py", L"train.json", L"train.ini", L"train.html",
        L"train.ps1", L"train.sql", L"train.log", L"train.md", L"train.txt", nullptr
    };
    if (ok) {
        currentStage = "text decoding, layout and syntax tokenization";
        PgoStage(currentStage);
        DWORD tokenChecksum = 0;
        for (int ti = 0; textFiles[ti] && ok; ++ti) {
            WCHAR p[MAX_PATH];
            if (swprintf_s(p, L"%s\\%s", dir, textFiles[ti]) < 0) { ok = FALSE; break; }
            WCHAR* txt = nullptr;
            size_t n = 0;
            if (!LoadTextFile(p, &txt, &n)) { ok = FALSE; break; }
            const CodeLang* lang = CodeLangForPath(p);
            BYTE state = 0;
            size_t lineStart = 0;
            for (size_t i = 0; i <= n; ++i) {
                if (i == n || txt[i] == L'\n') {
                    const size_t lineLen = i - lineStart;
                    if (lineLen <= INT_MAX) {
                        state = CodeStateAfterLine(lang, txt + lineStart, (int)lineLen, state);
                        tokenChecksum += state;
                    }
                    lineStart = i + 1;
                }
            }
            CodeRun runs[64];
            for (size_t sl = 0; sl + 80 <= n; sl += 80) {
                BYTE localState = 0;
                const int runCount = CodeRuns(lang, txt + sl, 80, &localState, runs, _countof(runs));
                if (runCount < 0 || runCount > (int)_countof(runs)) { ok = FALSE; break; }
                for (int ri = 0; ri < runCount; ++ri)
                    tokenChecksum += (DWORD)runs[ri].len + runs[ri].kind;
                tokenChecksum += localState;
            }
            HeapFree(GetProcessHeap(), 0, txt);
            if (DetectKind(p) != K_TEXT) ok = FALSE;
        }
        if (!tokenChecksum) ok = FALSE;
    }

    if (ok) {
        /* The PGO entry point runs before normal application startup. WIC
           returns GDI+ Bitmap objects, so initialize GDI+ explicitly here. */
        currentStage = "initializing GDI+";
        PgoStage(currentStage);
        GdiplusEnsure();
        if (!InterlockedCompareExchange(&g_gdiUp, 0, 0)) ok = FALSE;
    }

    if (ok) {
        currentStage = "local image decode, scaling and rotation";
        PgoStage(currentStage);
        const int W = 1280, H = 960, rowBytes = W * 3;
        const DWORD dataSize = (DWORD)(rowBytes * H + 54);
        BYTE* bmp = (BYTE*)HeapAlloc(GetProcessHeap(), 0, dataSize);
        if (!bmp) ok = FALSE;
        if (bmp) {
            DWORD fileSize = dataSize, pixelOffset = 54, infoSize = 40;
            DWORD imageSize = (DWORD)(rowBytes * H);
            WORD planes = 1, bpp = 24;
            memset(bmp, 0, dataSize);
            memcpy(bmp, "BM", 2);
            memcpy(bmp + 2, &fileSize, sizeof(fileSize));
            memcpy(bmp + 10, &pixelOffset, sizeof(pixelOffset));
            memcpy(bmp + 14, &infoSize, sizeof(infoSize));
            memcpy(bmp + 18, &W, sizeof(W));
            memcpy(bmp + 22, &H, sizeof(H));
            memcpy(bmp + 26, &planes, sizeof(planes));
            memcpy(bmp + 28, &bpp, sizeof(bpp));
            memcpy(bmp + 34, &imageSize, sizeof(imageSize));
            for (int y = 0; y < H; ++y) {
                for (int x = 0; x < W; ++x) {
                    BYTE* px = bmp + 54 + (size_t)y * (size_t)rowBytes + (size_t)x * 3u;
                    px[0] = (BYTE)(x * 255 / W);
                    px[1] = (BYTE)(y * 255 / H);
                    px[2] = (BYTE)(x ^ y);
                }
            }
            WCHAR p[MAX_PATH];
            if (swprintf_s(p, L"%s\\train.bmp", dir) < 0) ok = FALSE;
            if (ok) {
                HANDLE h = CreateFileW(p, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                       FILE_ATTRIBUTE_NORMAL, nullptr);
                if (h == INVALID_HANDLE_VALUE) ok = FALSE;
                else {
                    DWORD written = 0;
                    ok = WriteFile(h, bmp, dataSize, &written, nullptr) && written == dataSize;
                    CloseHandle(h);
                }
            }
            HeapFree(GetProcessHeap(), 0, bmp);
            if (ok) {
                Gdiplus::Bitmap* image = nullptr;
                ok = LoadImageFileNoShell(p, &image, 640) && image;
                if (image) {
                    const Gdiplus::Status rotateStatus = image->RotateFlip(Gdiplus::Rotate90FlipNone);
                    Gdiplus::Color black(255, 0, 0, 0);
                    HBITMAP hbmp = nullptr;
                    const Gdiplus::Status bitmapStatus = image->GetHBITMAP(black, &hbmp);
                    if (hbmp) DeleteObject(hbmp);
                    if (rotateStatus != Gdiplus::Ok || bitmapStatus != Gdiplus::Ok || !hbmp)
                        ok = FALSE;
                    delete image;
                }
            }
        }
    }

    if (ok) {
        currentStage = "folder enumeration and formatting";
        PgoStage(currentStage);
        FolderEntry* entries = (FolderEntry*)HeapAlloc(GetProcessHeap(), 0,
                                                         64 * sizeof(FolderEntry));
        if (!entries) ok = FALSE;
        else {
            const int entryCount = CollectFolderEntries(dir, entries, 64, nullptr);
            if (entryCount <= 0 || !entries[0].name[0]) ok = FALSE;
            HeapFree(GetProcessHeap(), 0, entries);
        }
        WCHAR p[MAX_PATH];
        if (swprintf_s(p, L"%s\\train.cpp", dir) < 0) ok = FALSE;
        if (ok) {
            FileMeta meta = {};
            GetFileMeta(p, &meta);
            WCHAR sizeText[64], dateText[128];
            if (!meta.valid) ok = FALSE;
            LocaleCacheRefresh(); /* FormatSizeW no longer initializes lazily */
            for (int i = 0; i < 256 && ok; ++i) {
                FormatSizeW((ULONGLONG)i * 987654321ULL, sizeText, _countof(sizeText));
                FormatDateW(&meta.modified, dateText, _countof(dateText));
            }
            if (!sizeText[0] || !dateText[0]) ok = FALSE;
        }
    }

    if (ok) {
        /* set by the workflow; a local run without it keeps the short set */
        WCHAR samplesDir[MAX_PATH];
        const DWORD len = GetEnvironmentVariableW(L"PEEK_PGO_SAMPLES", samplesDir, _countof(samplesDir));
        if (len && len < _countof(samplesDir)) {
            currentStage = "viewer over the format samples";
            PgoStage(currentStage);
            ok = PgoViewer(samplesDir);
        }
    }

    /* Write the profile NOW instead of trusting the exit path: modern pgort
       merges the counters straight into the PGD at a clean exit and may leave
       no per-run .pgc at all, and any teardown hiccup would lose the whole
       run. The sweep lands in the working directory (beside the PGD) under
       the "4Peek*" name /USEPROFILE merges. PgoAutoSweep lives in pgort140.dll,
       which only loads in /GENPROFILE builds — resolve it at run time so the
       plain and optimized builds link without the PGO runtime at all.
       PgoAutoSweep is void (see <pgobootrun.h> / MSVC docs). Treating it as
       returning unsigned produced the spurious "ret=4294967295" and blocked
       the 4Peek.pgo-swept marker on every modern MSVC 14.5x run. Success is
       decided by whether a .pgc actually appeared (or the workflow's own
       PGD-timestamp / marker checks). */
    PgoStage("writing PGO profile");
    typedef void (__cdecl* PgoSweepFn)(const char*);
    bool sweptOk = false;
    char sweepHow[160] = "module not loaded";
    char exeA[MAX_PATH] = "4Peek"; /* profile name of the embedded PGD */
    {
        WCHAR exeW[MAX_PATH];
        if (GetModuleFileNameW(nullptr, exeW, MAX_PATH)) {
            WCHAR* base = PathFindFileNameW(exeW); /* "4Peek.exe" */
            if (base && base[0]) {
                PathRemoveExtensionW(base); /* "4Peek" */
                if (WideCharToMultiByte(CP_ACP, 0, base, -1, exeA, sizeof(exeA), nullptr, nullptr) == 0)
                    strcpy_s(exeA, "4Peek");
            }
        }
        HMODULE pg = GetModuleHandleW(L"pgort140.dll");
        if (!pg) pg = LoadLibraryW(L"pgort140.dll");
        if (pg) {
            /* MSVC 14.3x–14.5x: name is PogoAutoSweepA. Newer toolsets have
               renamed/relocated the export; walk the PE export table for any
               symbol containing "Sweep" (case-insensitive) as a fallback. */
            static const char* const kSweepNames[] = {
                "PogoAutoSweepA", "PogoAutoSweepW", "PogoAutoSweep",
                "PgoAutoSweepA",  "PgoAutoSweep",   "PogoAutoSweepA@4",
                "_PogoAutoSweepA", "_PogoAutoSweepA@4",
            };
            PgoSweepFn sweep = nullptr;
            char foundName[96] = {};
            for (const char* nm : kSweepNames) {
                if (FARPROC p = GetProcAddress(pg, nm)) {
                    sweep = reinterpret_cast<PgoSweepFn>(reinterpret_cast<void*>(p));
                    strcpy_s(foundName, nm);
                    break;
                }
            }
            if (!sweep) {
                /* Parse export directory of the loaded module. */
                BYTE* base = reinterpret_cast<BYTE*>(pg);
                auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
                if (dos->e_magic == IMAGE_DOS_SIGNATURE) {
                    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
                    if (nt->Signature == IMAGE_NT_SIGNATURE) {
                        const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
                        if (dir.VirtualAddress && dir.Size) {
                            auto exp = reinterpret_cast<IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
                            auto names = reinterpret_cast<DWORD*>(base + exp->AddressOfNames);
                            auto ords  = reinterpret_cast<WORD*>(base + exp->AddressOfNameOrdinals);
                            auto funcs = reinterpret_cast<DWORD*>(base + exp->AddressOfFunctions);
                            for (DWORD i = 0; i < exp->NumberOfNames; ++i) {
                                const char* nm = reinterpret_cast<const char*>(base + names[i]);
                                /* match *Sweep* or *sweep* without CRT strcasestr */
                                bool hit = false;
                                for (const char* p = nm; *p; ++p) {
                                    if ((p[0] == 'S' || p[0] == 's') &&
                                        (p[1] == 'w' || p[1] == 'W') &&
                                        (p[2] == 'e' || p[2] == 'E') &&
                                        (p[3] == 'e' || p[3] == 'E') &&
                                        (p[4] == 'p' || p[4] == 'P')) {
                                        hit = true; break;
                                    }
                                }
                                if (!hit) continue;
                                FARPROC p = reinterpret_cast<FARPROC>(base + funcs[ords[i]]);
                                if (!p) continue;
                                sweep = reinterpret_cast<PgoSweepFn>(reinterpret_cast<void*>(p));
                                strcpy_s(foundName, nm);
                                break;
                            }
                            if (!sweep) {
                                /* List a few export names into the diagnostic for CI. */
                                char sample[120] = "exports:";
                                size_t used = strlen(sample);
                                for (DWORD i = 0; i < exp->NumberOfNames && used + 20 < sizeof(sample); ++i) {
                                    const char* nm = reinterpret_cast<const char*>(base + names[i]);
                                    size_t ln = strlen(nm);
                                    if (ln > 16) ln = 16;
                                    sample[used++] = ' ';
                                    memcpy(sample + used, nm, ln);
                                    used += ln;
                                    sample[used] = 0;
                                }
                                strcpy_s(sweepHow, sample);
                            }
                        }
                    }
                }
            }
            if (sweep) {
                static const char* names[] = { "4Peek", exeA, "" };
                for (int i = 0; i < 3; ++i)
                    sweep(names[i]);
                sweptOk = true;
                bool sawPgc = false;
                WIN32_FIND_DATAW fd;
                HANDLE hFind = FindFirstFileW(L"*.pgc", &fd);
                if (hFind != INVALID_HANDLE_VALUE) {
                    do {
                        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                            fd.nFileSizeLow > 0) {
                            sawPgc = true;
                            break;
                        }
                    } while (FindNextFileW(hFind, &fd));
                    FindClose(hFind);
                }
                _snprintf_s(sweepHow, sizeof(sweepHow), _TRUNCATE,
                            "%s(\"%s\") ok%s", foundName, names[0],
                            sawPgc ? " +pgc" : " (pgc at exit)");
            } else if (sweepHow[0] == 'm' /* still "module..." or set above */) {
                if (strncmp(sweepHow, "exports:", 8) != 0)
                    strcpy_s(sweepHow, "no Sweep export in pgort140");
            }
        }
    }
    {
        HANDLE rep = CreateFileW(L"4Peek.pgo-report", FILE_APPEND_DATA,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                 OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (rep != INVALID_HANDLE_VALUE) {
            char line[160];
            const int n = _snprintf_s(line, sizeof(line), _TRUNCATE,
                                      "sweep %s (%s)\r\n",
                                      sweptOk ? "ok" : "FAILED", sweepHow);
            DWORD put = 0;
            if (n > 0) {
                SetFilePointer(rep, 0, nullptr, FILE_END);
                WriteFile(rep, line, (DWORD)n, &put, nullptr);
            }
            CloseHandle(rep);
        }
        if (sweptOk) {
            /* Workflow treats this marker as a trustworthy "profile data written"
               signal when no .pgc is left or the PGD timestamp is ambiguous. */
            HANDLE m = CreateFileW(L"4Peek.pgo-swept", GENERIC_WRITE, FILE_SHARE_READ,
                                   nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
            if (m != INVALID_HANDLE_VALUE) CloseHandle(m);
        }
    }
    PgoStage("cleaning training samples");
    PgoCleanup(dir);
    PgoStage("uninitializing COM");
    OleUninitialize();
    /* Preserve the failing phase for CI diagnostics. A successful run removes
       the marker so stale state can never be mistaken for a future failure. */
    if (ok) DeleteFileW(L"4Peek.pgo-stage");
    else PgoStage(currentStage);
    return ok ? 0 : 1;
}

static DWORD WINAPI WicWarmWorker(LPVOID)
{
    WicPrewarmCodecs();
    return 0;
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR cmdLine, int)
{
    if (cmdLine) {
        while (*cmdLine == L' ' || *cmdLine == L'\t') ++cmdLine;
        if (!wcscmp(cmdLine, L"--pgo-train")) return PgoTrain();
    }

    UpdateApplyStaged();
    if (UpdateRestartIfApplied()) return 0;

    HANDLE mtx = CreateMutexW(nullptr, TRUE, APP_MUTEX);
    if (!mtx) return 1;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        /* Another instance owns the tray. Activate it; do not leave a silent no-op. */
        HWND existing = FindWindowW(APP_CLASS_TRAY, nullptr);
        if (existing) {
            PostMessageW(existing, WM_COMMAND, MAKEWPARAM(ID_TRAY_OPTIONS, 0), 0);
        }
        CloseHandle(mtx);
        return 0;
    }

    g_hInst = hInst;
    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES };
    InitCommonControlsEx(&icc);
    /* OleInitialize, NOT CoInitializeEx(COINIT_DISABLE_OLE1DDE): the RichEdit
       document view embeds RTF \pict objects through the OLE static-object
       path (OleCreateStaticFromData / OLESTREAM conversion), which the
       DISABLE_OLE1DDE flag switches off — every slide/DOC image then vanished
       while the text kept working. OleInitialize is the proper host init for
       a process that hosts RichEdit (STA + OLE1/DDE compatibility layer). */
    const HRESULT mainCo = OleInitialize(nullptr);
    if (FAILED(mainCo)) { CloseHandle(mtx); return 1; }
    /* GDI+ starts lazily on first image — keeps idle tray WS low. */

    LoadSettings();
    LocaleCacheRefresh(); /* the decimal separator before any WM_SETTINGCHANGE */
    ApplyLanguage();
    ApplyBuiltinSpanish();
    TrRebuildIndex(); /* after both: ApplyLanguage early-returns for English */
    ThemeRefresh();

    WNDCLASSEXW wc = { sizeof(wc) };
    wc.lpfnWndProc   = TrayProc;
    wc.hInstance     = hInst;
    wc.lpszClassName = APP_CLASS_TRAY;
    RegisterClassExW(&wc);

    /* hidden top-level, not HWND_MESSAGE: broadcasts (TaskbarCreated, theme) must arrive */
    g_hwndTray = CreateWindowExW(WS_EX_TOOLWINDOW, APP_CLASS_TRAY, APP_NAME,
        WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, hInst, nullptr);
    if (!g_hwndTray) {
        if (SUCCEEDED(mainCo)) OleUninitialize();
        if (mtx) CloseHandle(mtx);
        return 1;
    }
    UpdateSetNotifyWindow(g_hwndTray);
    if (UpdateAutoDue()) UpdateStart(FALSE); /* throttled background check; never blocks startup */
    /* Hover on unless the user disabled it in Options (default is on). */
    HoverSetEnabled(g_settings.HoverCards);
    /* Prewarm (yunhuaCN/QuickPeek, peekie): boot the PDF preview surrogate in
       the background NOW, so the first PDF peek skips its start-up entirely. */
    PdfWarm(); /* native renderer: no prevhost.exe needed for PDF */
    /* Optional image codecs off the UI thread so the first Space is not the
       first WIC CreateComponentEnumerator. */
    QueueUserWorkItem(WicWarmWorker, nullptr, WT_EXECUTEDEFAULT);
    /* Viewer is created on first Space — not at startup. */
    TrimWorkingSet();

    MSG msg;
    BOOL messageResult = FALSE;
    while ((messageResult = GetMessageW(&msg, nullptr, 0, 0)) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    /* GdiplusRelease is intentionally not called: pool workers may still be
       decoding at quit time — the OS reclaims GDI+ with the process. */
    if (SUCCEEDED(mainCo)) OleUninitialize();
    if (mtx) CloseHandle(mtx);
    return 0;
}
