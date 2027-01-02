# 4Peek — Instant File Preview for Windows

**Current source version: 1.79**

**Select a file. Press `Space`. Preview it. Press `Space` again to get back to work.**

4Peek brings fast, native file previews directly to Windows Explorer. It opens a lightweight preview window instead of launching the file's associated application, so you can inspect documents, images, code, spreadsheets, archives and more without breaking your workflow.

Built in **C++23 with the Win32 API**, 4Peek is designed to stay lean: a compact native executable, no installer, no .NET or Java runtime, no browser engine and **no third-party runtime dependencies to install**. It uses Windows' own system components where they make sense, and its built-in readers handle many popular formats directly.

[4Peek is open source under the MIT License](LICENSE).

---

## Performance (numbers that matter)

Competitors sell latency and RAM in one line: **qlite** cites medians around
**~40 ms** to a finished preview and **~10 MB** while open; **Peekie** markets a
**sub-1 MB** tray hook. Those claims work because they are specific. 4Peek aims
at the same class of numbers with a native C++ viewer, not a web stack:

| Metric | Design target |
| --- | --- |
| Idle tray RSS | Low single-digit MB (no PDF/WIC prewarm until first use or a quiet minute) |
| First paint | Visible content only — PDF page 0, first sheet rows, GIF frame 0 |
| Neighbour prefetch | ±1 always; ±2 in image folders; image edge ~75% of full decode |
| Image decode | Cap 2048 px long edge (~16 MB RGBA before on-screen PreScale) |
| PDF page cache | Hard ceiling (~72 MiB / 28 slots); dropped when the viewer hides |
| Document RTF cache | ≤4 MiB per entry, 3 slots; sheet row ceiling 1500 |
| Hover card | Debounced ~250–300 ms; thumbnail edge 256 px (never full-res) |
| Shell handler (F4) | One `OPEN` in flight; warm no longer blocks start |

Measure on your machine with the built-in workload (`--pgo-train` / sample
folder) and a simple stopwatch from Space to first non-blank paint. Publish
your medians next to the table above — concrete numbers beat another rare
extension every time.

### Engineering notes

4Peek avoids repeating work in its interactive paths: search is debounced while
typing, spreadsheet painting is restricted to the invalidated rows, image panning
scrolls the existing backbuffer, and keyboard ownership is resolved from one
foreground-window query per hook event. The PDF viewer indexes page heights with
a Fenwick tree so asynchronously discovered page sizes update the long-document
scroll model without rewriting every later page prefix. Decoded PDF page bitmaps
are kept under a bounded cache budget, and the blank-page probe renders at
320 px so it costs a fraction of a full page and stores nothing in the cache.
A normal document still costs exactly one render: page 0 is decoded at display
width first, and the cheap probes only run when that page is blank or flat.
Decoded images are pre-scaled to their on-screen size by the load worker, so
the first paint is a single blend instead of a UI-thread resample. Markdown and
simple HTML are converted to RTF in-process (no WebView2).

## Why 4Peek?

- **Fast by design.** Native code, lazy initialization, asynchronous decoding and rendering paths that do only the work needed for the visible content. Large text files and logs remain responsive because the viewer paints visible rows rather than rebuilding the whole document for every scroll.
- **Small and portable.** Extract the archive and run the matching executable. No setup wizard, service, background runtime or system-wide codec installation is required for the built-in formats.
- **Broad format coverage.** Built-in readers cover Office Open XML, legacy Office files, OpenDocument, PDF, email, ebooks, fonts, text/code, spreadsheets, DBF (including GZIP-compressed DBF), tabular NDJSON, GZIP/TAR archives and images. Windows Preview Handlers and WIC codecs extend coverage when they are installed.
- **A single preview workflow.** Explorer files and files inside supported archives open in the 4Peek window. The associated application is not launched just to inspect a file.
- **Native on every supported architecture.** Separate x86, x64 and ARM64 builds are produced from the same source tree.
- **No format-engine bloat.** 4Peek reuses Windows imaging and preview APIs plus its own readers; it does not bundle LibreOffice, Office, a browser or a large document-conversion runtime. The optional ACCDB reader uses the Windows ODBC API and the Microsoft Access ODBC driver if present; that driver is not bundled.
- **Automatic updates.** The optional updater checks the official GitHub continuous build, stages verified files and applies a newer version on the next launch. Your personal `4Peek.ini` settings are preserved.

## Get started

**Requirements:** Windows 10 or Windows 11. Native x86, x64 and ARM64 builds are available. No administrator rights are needed when you extract 4Peek to a writable folder.

1. Download the ZIP for your Windows architecture from the [GitHub Releases](https://github.com/javiergutierrezchamorro/4Peek/releases) page.
2. Extract it to a folder where you have write permission.
3. Run `4Peek64.exe`, `4Peek32.exe` or `4PeekA64.exe`, as appropriate.
4. Select a file in Explorer and press **Space**.

The 4Peek icon appears in the notification area. Right-click it to open **Options**, check for updates, view About information or quit. Enable **Start with Windows** in Options to launch 4Peek automatically when you sign in.

4Peek is portable: it stores its settings in `4Peek.ini` beside the executable. It does not need to be installed system-wide.

## Preview capabilities

NDJSON and JSONL records are displayed as rows and columns, with object keys mapped to columns and nested values preserved as JSON.

4Peek combines purpose-built readers with Windows-native preview technology. That balance keeps the application light while allowing it to cover a wide range of everyday files.

### Images and fonts

- **Images:** PNG, JPEG/JPG/JFIF, BMP/DIB, GIF (including animation), ICO/CUR, TIFF, WebP, JPEG XR/HD Photo, DDS, PSD (embedded Photoshop thumbnail), EMF and WMF, TGA (uncompressed and RLE, 8–32 bpp, color-mapped) and PCX (24-bit, 256-color and 1-bit). EMF/WMF are played natively by GDI+ into a bitmap rendered at the decode edge, so fit-to-window stays crisp without depending on a Shell thumbnail provider.
- **Comics (CBZ):** a ZIP of images opens like a book in the image viewer — the left/right arrows turn pages (and step to the previous/next file at the ends), the title line reports the page position, and members are ordered naturally so `page2` precedes `page10` even without zero padding. The cover (page 1) feeds hover cards and thumbnails. CBR/RAR archives are not supported (4Peek ships no external decompression libraries).
- **Additional image formats:** HEIF/HEIC, AVIF and camera RAW formats are detected when a compatible Windows Imaging Component (WIC) codec is installed. Availability therefore depends on the codecs present on the PC.
- **Image handling:** EXIF orientation, zoom, fit-to-window, pan, non-destructive rotation, copy image pixels and a folder film strip.
- **Fonts:** OTF, TTF and TTC font files get a live specimen preview. Fonts are loaded privately into 4Peek; they are not installed into Windows.

### Documents and productivity files

- **Word:** DOCX, DOCM, DOTX, DOTM and legacy DOC. OOXML documents use the built-in structured reader; Word 97–2003 DOC files use a native OLE/CFB and piece-table text reader. The built-in reader renders text, styles, headings, lists, tables, links and supported images in the Windows RichEdit view. Complex pagination and advanced layout may differ from Microsoft Word; press **F4** to switch to a registered Windows preview handler when one is available.
- **Rich text and writing:** RTF, Markdown, FB2, ODT, OTT, ODM, OTH and flat OpenDocument text (FODT).
- **Spreadsheets and tables:** XLSX, XLSM, XLTX, XLTM, XLAM, legacy XLS/XLT (BIFF5/8), ODS/OTS, flat ODS (FODS), dBase/FoxPro DBF, GZIP-compressed DBF (`.dbf.gz`/`.dbf.gzip`), NDJSON/JSONL and Access ACCDB/MDB. Legacy XLS uses a native OLE/CFB and BIFF reader. DBF and compressed DBF use a built-in reader and the same Excel-style grid (up to 2,000 records and 60 fields per preview; memo/binary payloads are identified but not expanded). NDJSON maps object keys to columns and each record to a row; `.json` files containing line-delimited records are recognized too, nested values remain JSON and invalid records are retained in a `$raw` column. ACCDB/MDB databases are browsed table by table through the Microsoft Access ODBC driver when that optional, architecture-matched driver is installed; no Access application is launched. Install the Access Database Engine / Microsoft Access ODBC driver matching the 4Peek process architecture (x86, x64 or ARM64, where Microsoft provides it). The driver is not bundled, and database availability depends on the installed ODBC driver.
- **Delimited data:** CSV, TSV, TAB, PSV and DSV. Comma, semicolon, tab and pipe separators are detected automatically; quoted fields are supported.
- **SQLite:** `.sqlite`, `.sqlite3`, `.db` and `.db3` files are read by 4Peek's own reader — no library, just the documented file format (header, table and index b-trees, overflow pages, serial types). One grid per table with the column names parsed from `CREATE TABLE` (quoted identifiers included) and the first 400 rows; `INTEGER PRIMARY KEY` columns filled from the rowid, WITHOUT ROWID tables read through their index b-tree, blobs labelled. The walk is strictly bounds-checked and read-only: nothing is executed against the database.
- **Presentations:** PPTX, PPTM, PPSX, PPSM, POTX, POTM, PPAM and legacy PPT/PPS/POT. The built-in reader shows every slide with its title, body text, lists, tables, speaker notes and pictures — with the real bullet characters, colours and sizes and the actual numbering styles (1., a), A., i., I.) of the deck. ODP/OTP presentations open in the same document view with a "n / total" header per slide. Text colours are resolved through the theme (scheme colours with their luminance/shade/tint transforms), run fonts, underline, strike and capital styles and paragraph line spacing are honoured, and the document page mirrors the real slide size. PPTX decks also show SmartArt diagram text and the cached data of charts (title, series and categories as a table); legacy PPT picks up each picture's real shape size from its anchor. For PPTX/ODF packages, 4Peek also tries the Explorer thumbnail cache and the thumbnail embedded in the package before asking the registered Windows thumbnail provider. Legacy PPT/PPS/POT relies on the Explorer cache or an installed Windows thumbnail provider for its slide image. This gives a fast first-slide visual where a thumbnail is available without bundling PowerPoint. It is not a full slide-deck renderer and falls back to extracted text when no thumbnail source is available.
- **OpenDocument:** ODT/OTT/ODM/OTH, ODS/OTS, ODP/OTP, ODG/OTG and the flat XML variants FODT/FODS/FODP/FODG.
- **PDF:** native page rendering through Windows PDF APIs, continuous scrolling and zoom. Documents that open with a run of blank cover pages stay in the native viewer: cheap low-resolution probes across the whole document (not just the first pages) find the first page with real content, and the system preview handler is only used when the built-in renderer produces no content anywhere.
- **Email:** MSG, EML, MHT and MHTML, including common encoded headers and message bodies. EML/MHT/MHTML render as a document: styled header card, inline images (base64/quoted-printable), nested-message subjects and an attachment table — attachments are identified but never launched; MSG keeps its CFB reader.
- **Ebooks:** EPUB in the document view — OPF metadata (title, author), every spine document as styled text (headings, paragraphs, lists, quotes) and the images each one references; falls back to the reading-order text walk when the package has no usable documents.
- **XPS/OXPS:** the OPC package is walked (package rels → FixedDocumentSequence → FixedDocument → FixedPage) and each page appears in the document view with an "n / total" page frame, like presentations; the document page mirrors the real XPS page width. Phase 2 interleaves text and images by their real vertical position (Glyphs `OriginY`, image-brush `Viewport`), resolves `{StaticResource}` brushes through the page's resource dictionaries, and feeds image parts through the shared picture pipeline. Vector path art (curved geometry, gradients, glyph-index fonts) is not painted yet — that needs a dedicated page painter like the PDF one.

### Text, source code and data

Preview plain text, logs, configuration files, markup, structured data and a wide range of programming languages. Examples include TXT, LOG, MD, JSON/JSON5/JSONC, JSON Lines (JSONL/NDJSON), XML, HTML, CSS, YAML, TOML, INI, CFG, CSV, SQL, PowerShell, batch, shell scripts, C/C++, C#, Java, JavaScript/TypeScript, Python, Rust, Go, Kotlin, Swift, PHP, Ruby, Lua, Perl, Visual Basic, and many project, manifest, subtitle, playlist and diff formats.

The built-in syntax highlighter is line-based and optimized for large files: it tokenizes only the visible rows while carrying the state needed for block comments, XML/HTML tags, quoted attributes and continued C-family preprocessor directives. It distinguishes C/C++/C# preprocessor lines, keywords, strings, comments and numbers; highlights YAML/TOML keys, CSS properties, XML/HTML element and attribute names, JSON object keys and values; colours added/removed Diff lines; and preserves fenced Markdown code blocks. Additional language tables cover Lua and Perl alongside the existing C/C++, C#, Java, JavaScript/TypeScript, Python, Rust, Go, Kotlin, Swift, PHP, Ruby, SQL, PowerShell, shell, Visual Basic, Pascal and assembly support.

JSON documents are automatically pretty-printed when they contain valid JSON; object keys, string values, numbers and literals receive distinct syntax colours. NDJSON/JSONL uses the spreadsheet-style grid rather than a plain-text view: object keys become columns, each line becomes a row, nested values are retained as compact JSON, and invalid lines are preserved in `$raw`. Multi-line `.json` files are promoted to the grid when their content is recognizably line-delimited; ordinary pretty-printed JSON stays in the text viewer. LF, CRLF and CR record separators are accepted. JSONC and JSON5 retain their source layout and use comment-aware highlighting. Unknown plain-text extensions can also be inspected through Windows' registered preview support where available.

### Folders and archives

- **Executables:** EXE, DLL, SCR and other PE files (SYS, OCX, CPL, DRV, EFI, MUI, FON, PYD, ...) show the Explorer-style details card — icon, dates, version resource — enriched with a PE header block below it: machine and subsystem, link time, linker, entry point, security flags, named data directories, .NET flavour, imports and exports, resources, the PDB path, the section list with permissions and sampled entropy, and any overlay appended after the last section.
- **Opaque binaries:** files without a reader (.bin/.dat/.sav/.pak and similar) show a hex dump of the first 8 KiB with offsets and an ASCII gutter in the text view.
- **Folders:** an Explorer-style listing with breadcrumbs, file/folder counts, sortable and resizable columns, Shell icons and metadata.
- **ZIP-compatible packages:** ZIP, JAR, APK, VSIX, NUPKG, WHL, XPI, OXT, KMZ, WAR, EAR, APPX/MSIX families, AAB, IPA, XAP and other supported ZIP containers. (CBZ opens in the image viewer instead — see Comics above.)
- **TAR and GZIP:** TAR archive content listing; standalone GZ/GZIP files are decompressed for text preview. TGZ and TAR.GZ archives are decompressed with the built-in ZIP-family DEFLATE engine and passed directly to the existing TAR lister. Decompression is memory-bounded (64 MiB input/output ceiling for archive previews) and validates the GZIP header and trailer checksum when the full payload fits.
- **ISO images:** ISO9660/Joliet images open in the Explorer-like archive lister (folders, columns, member opening with direct extent streaming), preferring the Joliet UCS-2 name tree when present.
- **CHM help files:** the same archive lister over the ITSF directory — folder navigation, entry sizes, system metadata hidden; LZX-compressed topics are listed and marked but their extraction is pending decompressor validation.
- **Archive navigation:** move into folders, go back and preview members without extracting the archive to a user-visible location. Selected members are extracted to a private temporary area and passed through the normal 4Peek preview pipeline.
- **Long paths:** extended-length Windows paths are handled by the file and preview pipeline.

### Windows Preview Handlers

When Windows has a registered `IPreviewHandler` for a file type, 4Peek can host that handler in its preview window. Press **F4** to switch between 4Peek's built-in reader and the system handler where both are available. This can add support for formats supplied by Microsoft Office, PDF products and other installed applications without bundling those products into 4Peek. Handler availability and fidelity depend on the software installed on the PC.

For image formats, Windows Imaging Component (WIC) codecs provide a similar extension point. Optional codecs can add image formats without changing 4Peek itself.

---

## Preview window and workflow

The preview window is designed to feel at home on modern Windows:

- A compact title bar with the file name, position in the folder and familiar window controls.
- **Open with** to launch the file only when you explicitly choose to.
- **Pin** to keep the preview's size and position and hold it above other windows.
- Automatic image sizing with DPI-aware frame measurements, file-type-specific window icons and dark/light theme, Windows 11 rounded corners and metadata tooltips.
- A clickable film strip for quick navigation through neighbouring files — including folders and archive packages, which the left/right arrows open like any other entry.
- Drag and drop: one dropped file opens directly; multiple dropped files become a navigation list.
- Hover cards in Explorer show a thumbnail and file details; hover and press Space to preview even when the file is not selected.
- Delete moves a file to the Recycle Bin, with an optional confirmation.
- Folder and archive listers keep browsing inside the preview workflow.

## Keyboard shortcuts

| Shortcut | Action |
|---|---|
| `Space` / `Esc` / `Ctrl+W` | Open or close the preview |
| `←` / `→` | Previous or next file in the folder |
| `↑` / `↓` | Scroll the content |
| `Alt+←` / `Alt+→` | Previous or next file when the content uses arrow keys |
| `Enter` | Open the selected lister item in 4Peek; otherwise use the default application |
| Mouse wheel | Scroll content or the film strip |
| `Ctrl+Wheel` | Zoom at the cursor |
| `+` / `−` / `0` / `1` | Zoom in, zoom out, 100% or fit |
| Drag on an image | Pan |
| Double-click an image | Toggle fit and 100% |
| `L` / `R` | Rotate an image left or right |
| `Ctrl+C` | Copy the path or image pixels |
| `Ctrl+L` | Show the file in its folder |
| `Ctrl+O` | Choose a file manually |
| `F4` | Switch to/from a registered Windows Preview Handler |
| `Shift+Wheel` | Scroll sideways in spreadsheets and zoomed PDFs |
| `F11` | Toggle fullscreen |
| `W` | Toggle text wrapping |
| `Ctrl+F` | Search text; `Enter`/`F3` next, `Shift+Enter` previous |
| `Del` | Move the file to the Recycle Bin |

## Options and automatic updates

The tray **Options** dialog exposes the main behaviour and appearance settings: theme, language, text buffer size, always-on-top, automatic close, delete confirmation, preview tooltips, film strip, image fitting, hover cards and startup with Windows.

The **Check for updates automatically** option is enabled by default. 4Peek checks the official architecture-specific GitHub continuous release in the background, no more than once every seven days. You can also choose **Check for updates** from the tray menu or press **Check now** in Options.

The updater uses Windows WinHTTP and 4Peek's existing ZIP reader. It checks the executable architecture and Windows version resource, refuses equal or older versions, stages the executable and language catalogues as temporary files, and installs them on the next launch. The user's `4Peek.ini` is not replaced. Network access is only used for an update check; 4Peek does not require an online connection for normal previewing.

## Compatibility

4Peek targets Windows 10 and Windows 11. The WinRT/shcore DLLs are
delay-loaded with an entry-point probe, so the executable starts on Windows
Vista, 7 and 8.0 as well: there the built-in PDF renderer (Windows.Data.Pdf,
8.1+) is skipped and PDF previews go through the registered preview handler,
`CoIncrementMTAUsage` is resolved dynamically, and folder enumeration falls
back to classic `FindFirstFile` on Vista. Hover cards use UIA, so they need
Windows 7 or newer. Windows 8.1 runs everything except the DWM dark-mode
attribute and per-monitor DPI. Compiling with `/arch:AVX` on x64 was evaluated
and rejected: it would drop pre-2011 CPUs for no measurable gain, since the
heavy pixel work runs inside WIC/GDI+/Windows codecs.

File managers other than Explorer are supported by window class: Everything,
Directory Opus and Total Commander are built in, and other applications (for
example SpeedCommander, which has no stable public class name) can be added
with `[Settings] ExtraWindows=class1;class2` in 4Peek.ini. When the manager
runs elevated, 4Peek must run elevated too — UIPI blocks the selection read
and the hover UIA queries otherwise, and 4Peek says so in its tray tooltip
instead of failing silently.

## Build from source

- Visual Studio 2022/2026 with the C++ desktop workload and Windows 10 SDK.
- C++23.
- Build x86, x64 or ARM64 from `4Peek.sln`:

```bat
msbuild 4Peek.sln /p:Configuration=Release /p:Platform=x64
```

Release builds use the static Visual C++ runtime and whole-program optimization (`/GL` + `/LTCG`), with profile-guided optimization in GitHub Actions. The PGO workload is local and deterministic: it exercises text decoding/tokenization, WIC/GDI+ image decoding and folder enumeration without invoking third-party Shell thumbnail providers. The instrumented application creates its PGD when it runs, so CI validates the non-empty PGD and PGC files **after** the training run. `VCPROFILE_PATH` pins PGC output beside the PGD. Training has a three-minute hard timeout; on failure, the last active stage is preserved in `4Peek.pgo-stage` and printed by CI. The CI builds and publishes x86, x64 and ARM64 ZIP packages from the same source tree.

## License

MIT. See [LICENSE](LICENSE).
