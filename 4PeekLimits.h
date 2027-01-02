#pragma once

/* Single place for hard ceilings. Tuning performance/RAM without hunting
   magic numbers across TUs. */

/* Images */
#ifndef PEEK_IMAGE_EDGE_MAX
#define PEEK_IMAGE_EDGE_MAX       2048   /* long-edge decode cap (px) */
#endif
#ifndef PEEK_IMAGE_EDGE_MIN
#define PEEK_IMAGE_EDGE_MIN       1024
#endif
#ifndef PEEK_HOVER_THUMB_EDGE
#define PEEK_HOVER_THUMB_EDGE     256    /* hover / prefetch warm thumbs */
#endif
#ifndef PEEK_GIF_MAX_PIXELS
#define PEEK_GIF_MAX_PIXELS       6000000ull  /* ~6 MP ≈ 24 MB RGBA */
#endif
#ifndef PEEK_SHELL_THUMB_LRU
#define PEEK_SHELL_THUMB_LRU      8
#endif

/* Documents / sheets */
#ifndef PEEK_SHEET_MAX_ROWS
#define PEEK_SHEET_MAX_ROWS       1500
#endif
#ifndef PEEK_SHEET_MAX_COLS
#define PEEK_SHEET_MAX_COLS       60
#endif
#ifndef PEEK_DOC_RTF_CACHE_MAX
#define PEEK_DOC_RTF_CACHE_MAX    (4u << 20)  /* per cached RTF entry */
#endif
#ifndef PEEK_DOC_CACHE_SLOTS
#define PEEK_DOC_CACHE_SLOTS      3
#endif

/* PDF */
#ifndef PEEK_PDF_CACHE_MAX
#define PEEK_PDF_CACHE_MAX        (72u << 20)
#endif
#ifndef PEEK_PDF_SLOTS
#define PEEK_PDF_SLOTS            28
#endif

/* Handler / workers */
#ifndef PEEK_HANDLER_LOAD_DEFERS
#define PEEK_HANDLER_LOAD_DEFERS  60
#endif
#ifndef PEEK_MAX_VIEWER_WORKERS
#define PEEK_MAX_VIEWER_WORKERS   3       /* Load + prefetch + thumb-ish */
#endif

