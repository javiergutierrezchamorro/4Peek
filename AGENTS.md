# AGENTS.md — 4Peek

## Overview

Native Windows spacebar file previewer. C++23 / Win32, flat layout like 4Tab.
1.00 adds PowerToys Peek-style chrome (custom title bar, pin, delete, tooltips,
auto-fit), features from Peekie / QuickPeek / Zen-Peek / HoverPeek (film strip,
prefetch, EXIF, GIF, folder card, pan/rotate/copy, fullscreen, hover cards),
drag & drop onto the preview, a tray Options dialog with tooltips, long-path
support (\?\ where needed, IFileOperation delete), 4More-language syntax
highlighting and Ctrl+F over visible-row text rendering.

## Layout (everything at root)

```
4Peek.cpp / .h
4PeekHook.cpp        — LL hook, selection, fullscreen guard
4PeekViewer.cpp      — chrome, film strip, zoom, pan, tooltips, delete,
                       Explorer-like lister (folders + ZIPs), Excel-look
                       sheet painter (PaintSheet)
4PeekFormats.cpp     — codecs, EXIF, folder entries, formatting, clipboard
4PeekPreview.cpp     — IPreviewHandler host
4PeekOoxml.cpp       — DOCX/PPTX/ODF/EPUB/ZIP/RTF/EML/TAR text + sheet grids
4PeekCfb.cpp         — OLE2 compound files: XLS (BIFF8) grids, PPT 97, MSG
4PeekHover.cpp       — Explorer hover cards (UIA + shell folder, HoverPeek style)
4PeekCode.cpp        — syntax highlighting tables/tokenizer (languages from 4More)
4PeekTheme.cpp       — light/dark palette (incl. chrome colors)
4Peek.rc / .manifest / .ico / resource.h
4Peek.ini            — settings (TopMost, AutoClose, ConfirmDelete, FilmStrip, …)
4Peek-es.ini  4Peek-de.ini  4Peek-fr.ini
4Peek.sln / 4Peek.vcxproj
_DoIt.bat
.github/workflows/build.yml
```

## Codegen (from 4Tab)

- stdcpp23, CompileAsCpp
- Release: MultiThreaded CRT, MaxSpeed, /Ob3 /Gw /Zc:inline, LTCG
- /OPT:REF /OPT:ICF=3 /FILEALIGN:512
- SSE2 floor on Win32, no CFG on Release

## Rules

- static functions, g_ globals, 4-space indent
- Hot path never blocks on I/O (decode on workers; COM inside workers only)
- New UI strings → all 4Peek-*.ini catalogues (en lives in 4Peek.cpp g_en)
- Viewer chrome: everything is custom-drawn; WM_NCCALCSIZE strips the frame —
  keep WM_NCHITTEST + LayoutTitle in sync when touching the title bar
