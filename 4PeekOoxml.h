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
void OoxGridEmit(std::wstring& o, const OoxGrid& g, size_t maxChars,
                 bool gutter, bool rules);
void OoxGridTrim(OoxGrid& g);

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
    OOX_DOC          /* Word 97-2003 binary document (CFB) */
};

/* documents the RichEdit view renders (4PeekRich.inl) */
enum { DOC_NONE, DOC_DOCX, DOC_ODT, DOC_RTF, DOC_MD, DOC_FB2, DOC_WORD97, DOC_PPT, DOC_PPTX };
bool OoxToRtf(OoxRead read, void* ctx, unsigned long long size, int doc,
              std::string& rtf, int* pageTw, int* marTw,
              int* pages = nullptr);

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
};
bool OoxZipEntries(OoxRead read, void* ctx, unsigned long long size,
                   std::vector<OoxZipEntry>& out);
bool OoxZipMember(OoxRead read, void* ctx, unsigned long long size,
                  const std::wstring& name, std::string& data);
/* Word 97 (formatting, tables, pictures) or PowerPoint 97 (all slides) -> RTF */
bool CfbToRtf(OoxRead read, void* ctx, unsigned long long size, bool presentation,
              std::string& rtf, int* pageTw, int* marTw, int* slides);
bool CfbToText(OoxRead read, void* ctx, unsigned long long size,
               OoxKind kind, size_t maxChars, std::wstring& out);

/* Spreadsheet parsed into cells (painted by the viewer's Excel-style grid).
   "text" joins every cell \n-terminated for Ctrl+F; cellOff/Row/Col/Sheet map
   a match offset back to its cell (row-major, so binary searchable). */
struct OoxSheet {
    std::vector<OoxGrid> grids;      /* one grid per sheet (1 for CSV/TSV) */
    std::vector<std::wstring> names; /* sheet names (1 empty entry for CSV) */
    std::vector<char> trunc;         /* row/column cap hit per sheet */
    bool firstRowNames = false;      /* CSV/TSV: row 1 = field-name header */
    int cellCount = 0;               /* total cells across sheets */
    /* Ctrl+F index — built on demand (OoxEnsureFindText), bounded at 8 M chars:
       a maximal workbook used to hold it up front (~230 MB private bytes) */
    bool findBuilt = false;
    std::wstring text;               /* joined cell text, \n-terminated */
    std::vector<int> cellOff;        /* global cell index -> text offset */
    std::vector<int> sheetCellStart; /* first global cell index of each sheet */
    std::vector<std::vector<int>> rowCells; /* cells per row, per sheet */
};

/* build text + cellOff on the first Ctrl+F (no-op afterwards) */
void OoxEnsureFindText(OoxSheet& s);

bool OoxSheetToGrid(OoxRead read, void* ctx, unsigned long long size,
                    OoxKind kind, OoxSheet& out);      /* OOX_SHEET / ODF_SHEET */
bool CfbSheetToGrid(OoxRead read, void* ctx, unsigned long long size,
                    OoxKind kind, OoxSheet& out);      /* OOX_XLS */
bool OoxCsvToGrid(const WCHAR* text, size_t chars, OoxSheet& out);
bool OoxDbfToGrid(OoxRead read, void* ctx, unsigned long long size, OoxSheet& out);
bool OoxGzipDbfToGrid(OoxRead read, void* ctx, unsigned long long size, OoxSheet& out);
bool OoxNdjsonToGrid(const WCHAR* text, size_t chars, OoxSheet& out);
bool OoxJsonLinesToGrid(const WCHAR* text, size_t chars, OoxSheet& out);

/* append one parsed sheet + its Ctrl+F text (used by the CFB reader too) */
void OoxSheetAdd(OoxSheet& s, const std::wstring& name, OoxGrid& g, bool more);
