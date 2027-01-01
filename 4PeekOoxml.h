#pragma once
/* Structured documents -> styled plain text. No Windows API, no third-party
   code: the caller supplies random access to the file, only the needed parts
   are read. Two readers share the callback + kind:

   4PeekOoxml.cpp — ZIP-based packages (OOXML, ODF, EPUB), ZIP/TAR/GZIP
                     listings and DBF table decoding.
   4PeekCfb.cpp   — OLE2 compound files (DOC/PPT/XLS/MSG) with record scans.

   Text carries inline style markers (1 control char, stripped by the viewer's
   styled painter): \x01 bold on  \x02 bold off   \x03 italic on  \x04 off
   \x05 underline on  \x06 off  \x07 strike on  \x0E off  \x0B accent color on
   \x0C off  \x0F dim on  \x10 off. The emitter always balances them inside a
   line, so the marker-free text and the find offsets stay aligned. */
#include <stddef.h>
#include <string>
#include <vector>

typedef unsigned int UINT;   /* same as windows.h; identical typedef is legal */
typedef wchar_t WCHAR;       /* ditto */

typedef bool (*OoxRead)(void* ctx, unsigned long long off, void* dst, size_t n);

typedef std::vector<std::vector<std::wstring>> OoxGrid;

/* shared sheet helpers (Excel-style grid used by XLSX, XLS, ODS and CSV) */
/* number format code shows a date/time (XLS and XLSX) */
bool IsDateFormat(const std::string& f);

enum OoxKind {
    OOX_NONE = 0,
    OOX_WORD,        /* docx docm dotx dotm            */
    OOX_SHEET,       /* xlsx xlsm xltx xltm xlam       */
    OOX_SLIDES,      /* pptx pptm ppsx ppsm potx potm  */
    OOX_ODF_TEXT,    /* odt ott odm oth odc odf + flat */
    OOX_ODF_SHEET,   /* ods ots + flat                 */
    OOX_ODF_SLIDES,  /* odp otp odg otg + flat         */

    OOX_EPUB,        /* epub: first spine documents    */
    OOX_PPT,         /* ppt pps pot (CFB, PowerPoint 97) */
    OOX_XLS,         /* xls xlt (CFB, BIFF5/8)          */
    OOX_MSG,         /* msg  (CFB, Outlook message)    */
    OOX_CSV,         /* csv tsv: parsed into a sheet   */
    OOX_RTF,         /* rtf: styled text (own parser)  */
    OOX_EML,         /* eml mht mhtml: MIME text       */
    OOX_TAR,         /* tar: content listing           */
    OOX_GZ,          /* gzip: decompressed text / tar  */
    OOX_TGZ,         /* tgz / tar.gz: gzip-compressed TAR listing */
    OOX_DBF,         /* dBase / FoxPro DBF table       */
    OOX_DBF_GZ,      /* gzip-compressed DBF table      */
    OOX_NDJSON,      /* newline-delimited JSON grid    */
    OOX_ACCDB,       /* Access database (ODBC provider) */
    OOX_SQLITE,      /* sqlite/sqlite3/db/db3: own b-tree reader */
    OOX_ISO,         /* iso: ISO9660/Joliet content listing */
    OOX_CHM,         /* chm: directory listing (LZX content pending) */
    OOX_DOC          /* Word 97-2003 binary document (CFB) */
};

/* documents the RichEdit view renders (4PeekRich.inl) */
enum { DOC_NONE, DOC_DOCX, DOC_ODT, DOC_RTF, DOC_MD, DOC_FB2, DOC_WORD97, DOC_PPT, DOC_PPTX, DOC_ODP, DOC_XPS, DOC_EPUB, DOC_EML };
bool OoxToRtf(OoxRead read, void* ctx, unsigned long long size, int doc,
              std::string& rtf, int* pageTw, int* marTw,
              int* pages = nullptr, int* pics = nullptr);

/* false = not a readable package (encrypted, ZIP64, damaged, wrong kind) */
bool OoxmlToText(OoxRead read, void* ctx, unsigned long long size,
                 OoxKind kind, size_t maxChars, std::wstring& out,
                 int* pages = nullptr, int* slides = nullptr);

/* ZIP directory -> entries (name, size, DOS timestamp) for the Explorer-like
   lister; members can be extracted whole for opening */
struct OoxZipEntry {
    std::wstring name;
    unsigned long long size;
    unsigned short dosTime, dosDate;
    bool isDir;
    bool enc;            /* CHM LZX members: listed, not extractable yet */
};
bool OoxZipEntries(OoxRead read, void* ctx, unsigned long long size,
                   std::vector<OoxZipEntry>& out);
bool OoxZipMember(OoxRead read, void* ctx, unsigned long long size,
                  const std::wstring& name, std::string& data);
/* ISO9660/Joliet and CHM: same entry shape for the Explorer-like lister
   (names are full paths, directories carry a trailing '/'); Locate returns
   the on-disk offset+length of a stored member so callers can stream it */
bool OoxIsoEntries(OoxRead read, void* ctx, unsigned long long size,
                   std::vector<OoxZipEntry>& out);
bool OoxChmEntries(OoxRead read, void* ctx, unsigned long long size,
                   std::vector<OoxZipEntry>& out);
bool OoxIsoLocate(OoxRead read, void* ctx, unsigned long long size,
                  const std::wstring& name, unsigned long long* off,
                  unsigned long long* len);
bool OoxChmLocate(OoxRead read, void* ctx, unsigned long long size,
                  const std::wstring& name, unsigned long long* off,
                  unsigned long long* len);
bool OoxZipEntriesMember(OoxRead read, void* ctx, unsigned long long size,
                         std::vector<OoxZipEntry>& out,
                         const std::wstring& member, std::string& data);
/* UI-thread lister variants: one open archive shared across the listing and
   every member extraction (path + size keyed; readers re-bound per call) */
bool OoxZipEntriesPath(const WCHAR* path, OoxRead read, void* ctx, unsigned long long size,
                       std::vector<OoxZipEntry>& out);
bool OoxZipMemberPath(const WCHAR* path, OoxRead read, void* ctx, unsigned long long size,
                      const std::wstring& name, std::string& data);
/* Word 97 (formatting, tables, pictures) or PowerPoint 97 (all slides) -> RTF */
bool CfbToRtf(OoxRead read, void* ctx, unsigned long long size, bool presentation,
              std::string& rtf, int* pageTw, int* marTw, int* slides, int* pics = nullptr);
bool CfbToText(OoxRead read, void* ctx, unsigned long long size,
               OoxKind kind, size_t maxChars, std::wstring& out);

/* Spreadsheet parsed into cells (painted by the viewer's Excel-style grid).
   Readers fill an OoxGrid per sheet; adding it here packs every cell into one
   NUL-terminated block (4 B + text per cell instead of one std::wstring each).
   That block is also the Ctrl+F haystack: no second copy is ever built. */
struct OoxSheet {
    std::wstring text;               /* every cell of every sheet, NUL-terminated */
    std::vector<int> cellOff;        /* cell index -> text offset, plus end sentinel */
    std::vector<int> sheetCellStart; /* first global cell index of each sheet */
    std::vector<std::vector<int>> rowStart; /* per sheet: first cell of each row, plus end */
    std::vector<int> sheetCols;      /* widest row of each sheet */
    std::vector<std::wstring> names; /* sheet names (1 empty entry for CSV) */
    std::vector<char> trunc;         /* row/column cap hit per sheet */
    std::vector<unsigned char> flags; /* per global cell: bit0 numeric, bit1 link.
        Filled by AddSheet at parse time so the painter reads one byte instead
        of rescanning every visible cell's text per repaint. */
    bool firstRowNames = false;      /* CSV/TSV: row 1 = field-name header */

    int Rows(int s) const { return (int)rowStart[s].size() - 1; }
    int Cols(int s, int r) const { return rowStart[s][r + 1] - rowStart[s][r]; }
    /* "" past the end of a short row */
    const WCHAR* Cell(int s, int r, int c) const { return c < Cols(s, r) ? text.data() + cellOff[rowStart[s][r] + c] : L""; }
    int Len(int s, int r, int c) const { const int i = rowStart[s][r] + c; return c < Cols(s, r) ? cellOff[i + 1] - cellOff[i] - 1 : 0; }
};

bool OoxSheetToGrid(OoxRead read, void* ctx, unsigned long long size,
                    OoxKind kind, OoxSheet& out);      /* OOX_SHEET / ODF_SHEET */
bool CfbSheetToGrid(OoxRead read, void* ctx, unsigned long long size,
                    OoxKind kind, OoxSheet& out);      /* OOX_XLS */
bool OoxCsvToGrid(const WCHAR* text, size_t chars, OoxSheet& out);
bool OoxDbfToGrid(OoxRead read, void* ctx, unsigned long long size, OoxSheet& out);
bool OoxGzipDbfToGrid(OoxRead read, void* ctx, unsigned long long size, OoxSheet& out);
bool OoxNdjsonToGrid(const WCHAR* text, size_t chars, OoxSheet& out);
bool OoxJsonLinesToGrid(const WCHAR* text, size_t chars, OoxSheet& out);
/* SQLite file (own reader: header + b-tree walk, no library): one sheet per
   table, column names as row 1, first rows of each table */
bool OoxSqliteToGrid(OoxRead read, void* ctx, unsigned long long size, OoxSheet& out);

/* append one parsed sheet + its Ctrl+F text (used by the CFB reader too) */
void OoxSheetAdd(OoxSheet& s, const std::wstring& name, OoxGrid& g, bool more);

/* cell classifiers shared by the painter and the hover/click paths (pure
   string logic, no Windows types). OoxCellLink returns the URL prefix to
   prepend ("" = as-is, "https://", "mailto:") or nullptr when not a link. */
bool OoxCellIsNumber(const wchar_t* s);
const wchar_t* OoxCellLink(const wchar_t* s, int len);
