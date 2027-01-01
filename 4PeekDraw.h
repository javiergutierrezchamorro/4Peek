/* Drawing helpers shared by the preview window and the hover card.
   Each user owns its instances (the hover card runs on its own thread). */
#pragma once
#include "4Peek.h"

/* off-screen surface that only grows, so resizing doesn't reallocate each step.
   Padding is 64 px (was 256) to keep memory tighter while still absorbing
   typical resize steps; we still refuse to shrink so rapid size changes do
   not thrash the DIB. */
struct BackBuffer {
    HDC dc = nullptr;
    HBITMAP bmp = nullptr;
    HGDIOBJ old = nullptr;
    int w = 0, h = 0;

    void Free()
    {
        if (dc && old) SelectObject(dc, old);
        if (bmp) DeleteObject(bmp);
        if (dc) DeleteDC(dc);
        dc = nullptr; bmp = nullptr; old = nullptr; w = h = 0;
    }
    HDC Ensure(HDC ref, int cx, int cy)
    {
        /* Reuse if we already cover the request and are not wildly oversized. */
        if (dc && w >= cx && h >= cy && w <= cx * 2 + 64 && h <= cy * 2 + 64) return dc;
        Free();
        /* Align to 64 so small resizes rarely reallocate. */
        const int bw = (cx + 63) & ~63, bh = (cy + 63) & ~63;
        dc = CreateCompatibleDC(ref);
        bmp = dc ? CreateCompatibleBitmap(ref, bw, bh) : nullptr;
        old = bmp ? SelectObject(dc, bmp) : nullptr;
        if (!old || old == HGDI_ERROR) { old = nullptr; Free(); return nullptr; }
        w = bw; h = bh;
        return dc;
    }
};

/* Build the display-size PARGB DIB for a bitmap. Shared by ScaledBitmap and
   the load worker, which pre-builds it so the first paint is a single blit
   instead of a UI-thread resample. Safe on any thread (GDI+ included). */
inline bool BuildScaledDib(HBITMAP* out, Gdiplus::Bitmap* b, int cx, int cy)
{
    *out = nullptr;
    if (!b || cx < 1 || cy < 1) return false;
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = cx; bi.bmiHeader.biHeight = -cy;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!dib || !bits) return false;
    Gdiplus::Bitmap dst(cx, cy, cx * 4, PixelFormat32bppPARGB, (BYTE*)bits);
    Gdiplus::Graphics g(&dst);
    g.SetCompositingMode(Gdiplus::CompositingModeSourceCopy);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    const UINT iw = b->GetWidth(), ih = b->GetHeight();
    /* Prefer bilinear for downscales; nearest for 1:1 / upscales (cheaper). */
    g.SetInterpolationMode((UINT)cx >= iw ? Gdiplus::InterpolationModeNearestNeighbor
                                          : Gdiplus::InterpolationModeBilinear);
    Gdiplus::ImageAttributes edge; /* no dark fringe on the borders */
    edge.SetWrapMode(Gdiplus::WrapModeTileFlipXY);
    if (g.DrawImage(b, Gdiplus::Rect(0, 0, cx, cy), 0, 0, (INT)iw, (INT)ih,
                    Gdiplus::UnitPixel, &edge) != Gdiplus::Ok) {
        DeleteObject(dib);
        return false;
    }
    *out = dib;
    return true;
}

/* One compatible DC per thread for blitting scaled DIBs: Create/Delete per
   frame was the churn the main backbuffer already dropped. The hover card
   paints on its own thread, hence thread_local; it lives for the process. */
inline HDC ScaledDibDc(HDC ref)
{
    thread_local HDC t_dc = nullptr;
    if (!t_dc) t_dc = CreateCompatibleDC(ref);
    return t_dc;
}

/* a picture kept already scaled to its on-screen size: repaints are one blend.
   Transient (cache=false) frames use nearest-neighbour GDI+ and skip the DIB
   so rapid zoom/pan stays responsive; the sharp DIB is rebuilt once motion stops. */
struct ScaledBitmap {
    HBITMAP dib = nullptr;
    int w = 0, h = 0;
    const Gdiplus::Bitmap* src = nullptr;
    bool opaque = false; /* source carries no alpha: the DIB blits as a plain copy */

    /* 24/48bpp RGB and friends; indexed formats can carry transparency even
       though IsAlphaPixelFormat says false (GIF, PNG-8), so they stay blended.
       GetPixelFormat is not const in the GDI+ headers and the PixelFormat
       typedef is not a global name here: take INT. */
    static bool SourceOpaque(const Gdiplus::Bitmap* b)
    {
        if (!b) return false;
        const INT f = (INT)const_cast<Gdiplus::Bitmap*>(b)->GetPixelFormat();
        return !(f & (PixelFormatIndexed | PixelFormatAlpha | PixelFormatPAlpha));
    }

    /* decoded pictures are all PARGB; photos have alpha 255 everywhere */
    static bool DibOpaque(HBITMAP d)
    {
        DIBSECTION ds;
        if (!GetObjectW(d, sizeof(ds), &ds) || !ds.dsBm.bmBits) return false;
        const DWORD* px = (const DWORD*)ds.dsBm.bmBits;
        for (size_t n = (size_t)ds.dsBm.bmWidth * (size_t)abs(ds.dsBm.bmHeight); n; --n, ++px)
            if (*px < 0xFF000000u) return false;
        return true;
    }
    void Drop()
    {
        if (dib) DeleteObject(dib);
        dib = nullptr; src = nullptr; w = h = 0; opaque = false;
    }
    /* the cached DIB never exceeds the picture: enlarging is a stretch of it */
    static int DibEdge(int shown, UINT native) { return MinVal(shown, (int)native); }
    bool Matches(Gdiplus::Bitmap* b, int cx, int cy) const
    {
        return dib && src == b && w == DibEdge(cx, b->GetWidth()) && h == DibEdge(cy, b->GetHeight());
    }
    /* claim a DIB built elsewhere (the load worker) */
    void Adopt(HBITMAP d, int cx, int cy, const Gdiplus::Bitmap* b)
    {
        Drop();
        dib = d; w = cx; h = cy; src = b; SetOpaque(b, d);
    }
    bool Build(Gdiplus::Bitmap* b, int cx, int cy)
    {
        Drop();
        HBITMAP d = nullptr;
        if (!BuildScaledDib(&d, b, cx, cy)) return false;
        dib = d; w = cx; h = cy; src = b; SetOpaque(b, d);
        return true;
    }
    /* SourceOpaque (24/48-bpp RGB and friends) already proves the DIB is
       opaque: skip the full-pixel alpha scan (up to 16 MP of reads on the
       paint thread before every first blit) */
    void SetOpaque(const Gdiplus::Bitmap* b, HBITMAP d)
    {
        opaque = SourceOpaque(b) ? true : DibOpaque(d);
    }
    /* cache=false: nearest-neighbour straight from the source, for transient frames */
    void Draw(HDC dc, const RECT& clip, Gdiplus::Bitmap* b, int x, int y, int cx, int cy, bool cache = true)
    {
        if (!b || cx < 1 || cy < 1) return;
        const int dw = DibEdge(cx, b->GetWidth()), dh = DibEdge(cy, b->GetHeight());
        /* 16 MP cap keeps the scaled DIB under ~64 MiB. */
        if (cache && (long long)dw * dh <= 16000000LL && (Matches(b, cx, cy) || Build(b, dw, dh))) {
            HDC mem = ScaledDibDc(dc);
            if (mem) {
                const HGDIOBJ prev = SelectObject(mem, dib);
                const RECT all = { x, y, x + cx, y + cy };
                RECT v;
                if (IntersectRect(&v, &all, &clip)) {
                    if (opaque && dw == cx && dh == cy) {
                        /* alpha is 255 everywhere: a plain copy, no per-pixel
                           source-over math (a 2560x1440 photo blended ~3.7M
                           pixels per repaint) */
                        BitBlt(dc, v.left, v.top, v.right - v.left, v.bottom - v.top,
                               mem, v.left - x, v.top - y, SRCCOPY);
                    } else {
                        const BLENDFUNCTION bf = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
                        if (dw == cx && dh == cy)
                            AlphaBlend(dc, v.left, v.top, v.right - v.left, v.bottom - v.top,
                                       mem, v.left - x, v.top - y, v.right - v.left, v.bottom - v.top, bf);
                        else if (opaque) { /* enlarged, no alpha: one stretch, as DrawStretched */
                            const int saved = SaveDC(dc);
                            IntersectClipRect(dc, v.left, v.top, v.right, v.bottom);
                            const int oldMode = SetStretchBltMode(dc, COLORONCOLOR);
                            StretchBlt(dc, x, y, cx, cy, mem, 0, 0, dw, dh, SRCCOPY);
                            SetStretchBltMode(dc, oldMode);
                            RestoreDC(dc, saved);
                        } else { /* enlarged with alpha: GDI clips to what shows */
                            const int saved = SaveDC(dc);
                            IntersectClipRect(dc, v.left, v.top, v.right, v.bottom);
                            SetStretchBltMode(dc, COLORONCOLOR);
                            AlphaBlend(dc, x, y, cx, cy, mem, 0, 0, dw, dh, bf);
                            RestoreDC(dc, saved);
                        }
                    }
                }
                SelectObject(mem, prev);
                return;
            }
        }
        GdiplusEnsure();
        Gdiplus::Graphics g(dc);
        g.SetClip(Gdiplus::Rect(clip.left, clip.top, MaxVal(0, (int)(clip.right - clip.left)),
                                MaxVal(0, (int)(clip.bottom - clip.top))));
        g.SetInterpolationMode(Gdiplus::InterpolationModeNearestNeighbor);
        g.DrawImage(b, x, y, cx, cy);
    }
    /* transient frames during zoom/pan: stretch the already-scaled DIB with
       one GDI blit instead of resampling the whole source bitmap per step */
    void DrawStretched(HDC dc, const RECT& clip, int x, int y, int cx, int cy)
    {
        if (!dib || cx < 1 || cy < 1) return;
        HDC mem = ScaledDibDc(dc);
        if (!mem) return;
        const HGDIOBJ prev = SelectObject(mem, dib);
        const int saved = SaveDC(dc);
        IntersectClipRect(dc, clip.left, clip.top, clip.right, clip.bottom);
        const int oldMode = SetStretchBltMode(dc, COLORONCOLOR);
        StretchBlt(dc, x, y, cx, cy, mem, 0, 0, w, h, SRCCOPY);
        SetStretchBltMode(dc, oldMode);
        RestoreDC(dc, saved);
        SelectObject(mem, prev);
    }
    /* centred inside box, keeping the aspect ratio */
    void DrawFit(HDC dc, const RECT& box, Gdiplus::Bitmap* b, bool upscale, bool top = false)
    {
        if (!b || !b->GetWidth() || !b->GetHeight()) return;
        const int bw = box.right - box.left, bh = box.bottom - box.top;
        double s = MinVal((double)bw / b->GetWidth(), (double)bh / b->GetHeight());
        if (!upscale) s = MinVal(1.0, s);
        const int cx = MaxVal(1, (int)(b->GetWidth() * s)), cy = MaxVal(1, (int)(b->GetHeight() * s));
        Draw(dc, box, b, box.left + (bw - cx) / 2, top ? box.top : box.top + (bh - cy) / 2, cx, cy);
    }
};
