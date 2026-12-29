# 4Peek — Spacebar File Preview for Windows

**Select a file in Explorer, press Space, see it. Press Space again, gone.**

Native C++23 / Win32. No .NET, no runtime, no installer.  
One source tree → x86 / x64 / ARM64. Same engineering culture as [4Tab](https://github.com/javiergutierrezchamorro/4Tab).

## Install

1. Extract the ZIP anywhere.
2. Run `4Peek64.exe` (or the matching binary).
3. Tray icon appears. Select a file → **Space**.

Right-click tray → **Start with Windows** if you want it at login.

## The window (PowerToys Peek style)

- Custom title bar: app icon, file name, **3 / 12** position counter, and buttons —
  **Open with** (Enter), **Pin**, **Delete**, minimize / maximize / close.
- **Pin** keeps the window size and position for later previews and keeps it on top.
- The window **auto-sizes to the image** when opened (unless pinned). Min 480×320.
- Rounded corners (Windows 11), dark/light theme, hover tooltips with file metadata.
- **Del** moves the file to the Recycle Bin (confirm dialog, "don't ask again" option),
  then previews the next file.
- Clickable **film strip** at the bottom (all files in the folder; wheel scrolls it),
  plus a zoom control **− / % / +** for images.
- **Drag & drop**: drop one file to preview it (keeping its folder context);
  drop several and they become the navigation list (film strip shows them all).
- **Hover cards** (like [HoverPeek](https://github.com/kyosora/HoverPeek)): rest the
  mouse ~0.3 s on a file in Explorer and a card with thumbnail + details appears
  next to the cursor. **Hover + Space** previews that file even if it's not selected.
- **Tray → Options...** (bold, also on double-click): every setting from
  `4Peek.ini` in one dialog, each with a detailed tooltip.
- Folder preview: file/folder counts, total size and a name / size / date list.
- Settings in `4Peek.ini` **and** in tray → Options: `Theme`, `Language`, `MaxTextBytes`,
  `TopMost`, `AutoClose`, `ConfirmDelete`, `PreviewTooltip`, `FilmStrip`, `AutoFitImage`,
  `HoverCards`.

## Keys

| Key | Action |
|-----|--------|
| Space / Esc / Ctrl+W | Open / close |
| ← → | Prev / next file in folder |
| ↑ ↓ | Scroll content |
| Alt+← → | Prev / next (inside content that uses arrows) |
| Enter | Open selected item in the lister; otherwise use the default app |
| Wheel / Ctrl+Wheel | Scroll / zoom at cursor |
| + / − / 0 / 1 | Zoom in / out / 100 % / fit |
| Drag (image) | Pan |
| Double-click (image) | Fit ↔ 100 % |
| L / R | Rotate image left / right (non-destructive) |
| Ctrl+C | Copy path — or the image pixels for pictures |
| Ctrl+L | Show the file in its folder |
| Ctrl+O | Choose a file manually (dialog opens in the current folder) |
| F4 | PDF / Word / Excel / PowerPoint: switch to the system preview handler (full layout) and back |
| Shift+Wheel | Scroll sideways (spreadsheets, zoomed PDF) |
| F11 | Fullscreen (content only; F11 again to restore) |
| W | Toggle word-wrap (text) |
| Ctrl+F | Search in text: type, Enter/F3 next, Shift+Enter prev, Esc close |
| Del | Move to Recycle Bin |

## What it opens

- **Images** — png, jpg, bmp, gif (animated), ico, tif, webp, heic/avif/raw via installed
  WIC codecs; EXIF orientation is honored
- **RTF** — styled preview (bold, italic, underline, strike-through) without
  Word or WordPad
- **EML / MHT** — e-mail messages: RFC 2047 headers, base64 and
  quoted-printable bodies, attachments skipped
- **TAR** — content listing
- **Text** — txt, log, md, csv, json, xml, ini, 140+ source and data extensions
  (code, .reg, .url, .vcf, .ics, .diff, .nfo, playlists…) with **syntax
  highlighting** (23 languages, keyword/comment/string/number colors based on
  [4More](https://github.com/javiergutierrezchamorro/4More)) rendered
  visible-rows-only, so multi-MB logs scroll smoothly
- **Folders and ZIP family** — Windows 11 Explorer "Details" look: breadcrumb
  path bar, shell icons, sortable and resizable columns (double-click a separator
  to auto-fit), folder navigation also inside archives (Backspace / Alt+Up).
  Double-click a file to preview it inside 4Peek; archive members are extracted
  privately and sent through the same preview pipeline, never launched externally.
- **Word / ODT / RTF / Markdown / FB2** — page view in the Windows RichEdit:
  fonts, sizes, colors, alignment, paragraph spacing, line spacing, lists, tables,
  hyperlinks and pictures; DOCX/DOCM/DOTX/DOTM and ODT/OTT templates; Ctrl+wheel
  zoom, Ctrl+F. F4 switches to the installed system preview handler for full layout.
- **OTF / TTF / TTC fonts** — live specimen page rendered with the font loaded
  privately into 4Peek (it is not installed system-wide); zoomable character samples.
- **PDF** — rendered natively (Windows.Data.Pdf): continuous scroll, Ctrl+wheel zoom
- **XLSX / XLSM / XLTX / XLTM / XLAM + XLS / XLT + ODS** — a real Excel-look
  grid: frozen column letters and row numbers, gray gridlines, sheet tabs,
  click to select a cell, text overflowing into empty neighbours like Excel;
  dates detected from the cell formats; first 16 sheets, 2000 rows × 60
  columns each; Shift+wheel scrolls sideways
- **CSV / TSV** — the same grid with the field names pinned as the header
  (comma, semicolon or tab auto-detected, quoted fields supported)
- **PPTX / PPSX / POTX / PPTM / PPSM / POTM / PPAM + PPT / PPS / POT** — text
  of every slide (title + bullets), no Office needed
- **ODF (LibreOffice / OpenDocument)** — ODT/OTT/ODM/OTH, ODS/OTS, ODP/OTP/
  ODG/OTG and the flat variants FODT/FODS/FODP/FODG
- **MSG** — Outlook messages: subject, sender, delivery time and body
- **EPUB** — text of the reading order
- **Preview handlers** — anything with a registered Windows preview handler;
  **F4** switches any document to it (full layout) and back
- **Everything else** — details card: name, type, size, modified date, plus
  description, organization, product, version and copyright for exe/dll
  (read from the version resource, like the Explorer Details tab)
- **Long paths** (>260 chars) work end to end: `\?\` spelling for file I/O,
  IFileOperation for Recycle-Bin deletes, shell-item thumbnails

## Build

Visual Studio 2022/2026, C++23, Windows 10 SDK:

```bat
msbuild 4Peek.sln /p:Configuration=Release /p:Platform=x64
```

Release uses the same codegen policy as 4Tab: static CRT, `/O2 /Ob3 /Gw /GL /LTCG`, `/OPT:REF /OPT:ICF=3 /FILEALIGN:512`.

## License

MIT.
