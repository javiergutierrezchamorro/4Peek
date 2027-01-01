/*
 * 4PeekPicObj.inl — the pictures of the document view as our own OLE objects.
 * RichEdit resampled its pictures on every repaint; these decode once, at the
 * exact device size (WIC, JPEG DCT scaling), when first scrolled into view,
 * and afterwards a repaint is a single BitBlt. UI thread only.
 */
#include <wincodec.h>
#include <math.h>
#include <algorithm>
#pragma comment(lib, "windowscodecs.lib")

static const CLSID CLSID_4PeekPic =
    { 0x6a1d3c52, 0x9b0e, 0x4f7a, { 0x8c, 0x31, 0x4b, 0x2e, 0x71, 0x5d, 0x0a, 0x9f } };

struct PicObject;
static std::vector<PicObject*> g_picObjs;   /* alive objects, for the DIB budget */
static size_t g_picBytes = 0;               /* decoded pixels held */
static ULONG  g_picTick = 0;
static const size_t PIC_BUDGET = 96u << 20; /* off-screen DIBs go first */

struct PicObject : IOleObject, IViewObject2 {
    LONG ref = 1;
    std::string data;        /* PNG / JPEG, as embedded */
    SIZEL extent = {};       /* HIMETRIC */
    HBITMAP dib = nullptr;
    int dw = 0, dh = 0;
    ULONG used = 0;
    bool bad = false;

    PicObject(std::string&& d, long wTw, long hTw) : data(std::move(d))
    {
        extent.cx = MulDiv(wTw, 127, 72); /* twips -> HIMETRIC */
        extent.cy = MulDiv(hTw, 127, 72);
        g_picObjs.push_back(this);
    }
    virtual ~PicObject()
    {
        Drop();
        g_picObjs.erase(std::remove(g_picObjs.begin(), g_picObjs.end(), this), g_picObjs.end());
    }
    void Drop()
    {
        if (!dib) return;
        DeleteObject(dib); dib = nullptr;
        g_picBytes -= (size_t)dw * dh * 4;
        dw = dh = 0;
    }

    bool Decode(int cx, int cy)
    {
        static IWICImagingFactory* fac = nullptr;
        if (!fac && FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                            IID_IWICImagingFactory, (void**)&fac))) return false;
        Drop();
        IStream* mem = SHCreateMemStream((const BYTE*)data.data(), (UINT)data.size());
        if (!mem) return false;
        IWICBitmapDecoder* dec = nullptr;
        IWICBitmapFrameDecode* frame = nullptr;
        IWICBitmapScaler* scaler = nullptr;
        IWICFormatConverter* conv = nullptr;
        bool ok = false;
        UINT fw = 0, fh = 0;
        if (SUCCEEDED(fac->CreateDecoderFromStream(mem, nullptr, WICDecodeMetadataCacheOnDemand, &dec)) &&
            SUCCEEDED(dec->GetFrame(0, &frame)) && SUCCEEDED(frame->GetSize(&fw, &fh))) {
            IWICBitmapSource* src = frame;
            /* scaler directly on the frame: the JPEG codec scales while decoding */
            if ((fw != (UINT)cx || fh != (UINT)cy) && SUCCEEDED(fac->CreateBitmapScaler(&scaler)) &&
                SUCCEEDED(scaler->Initialize(frame, cx, cy, WICBitmapInterpolationModeFant)))
                src = scaler;
            UINT sw = 0, sh = 0;
            if (SUCCEEDED(src->GetSize(&sw, &sh)) && sw == (UINT)cx && sh == (UINT)cy &&
                SUCCEEDED(fac->CreateFormatConverter(&conv)) &&
                SUCCEEDED(conv->Initialize(src, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                                           nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
                BITMAPINFO bi = {};
                bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
                bi.bmiHeader.biWidth = cx; bi.bmiHeader.biHeight = -cy;
                bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
                void* bits = nullptr;
                dib = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
                ok = dib && SUCCEEDED(conv->CopyPixels(nullptr, cx * 4, cx * 4 * cy, (BYTE*)bits));
                if (ok && data[0] != (char)0xFF) { /* alpha over the white page, once */
                    DWORD* px = (DWORD*)bits;
                    for (size_t k = (size_t)cx * cy; k; --k, ++px) {
                        const DWORD a = *px >> 24;
                        if (a != 255) *px += (255 - a) * 0x01010101u;
                    }
                }
            }
        }
        if (conv) conv->Release();
        if (scaler) scaler->Release();
        if (frame) frame->Release();
        if (dec) dec->Release();
        mem->Release();
        if (!ok) { if (dib) DeleteObject(dib); dib = nullptr; return false; }
        dw = cx; dh = cy;
        g_picBytes += (size_t)cx * cy * 4;
        while (g_picBytes > PIC_BUDGET) {
            PicObject* old = nullptr;
            for (PicObject* p : g_picObjs)
                if (p != this && p->dib && (!old || p->used < old->used)) old = p;
            if (!old) break;
            old->Drop();
        }
        return true;
    }

    /* IUnknown */
    STDMETHODIMP QueryInterface(REFIID id, void** out) override
    {
        if (!out) return E_POINTER;
        if (IsEqualIID(id, IID_IUnknown) || IsEqualIID(id, IID_IOleObject)) *out = (IOleObject*)this;
        else if (IsEqualIID(id, IID_IViewObject) || IsEqualIID(id, IID_IViewObject2)) *out = (IViewObject2*)this;
        else { *out = nullptr; return E_NOINTERFACE; }
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref); }
    STDMETHODIMP_(ULONG) Release() override
    {
        const ULONG r = InterlockedDecrement(&ref);
        if (!r) delete this;
        return r;
    }

    /* IViewObject2 */
    STDMETHODIMP Draw(DWORD aspect, LONG, void*, DVTARGETDEVICE*, HDC, HDC hdc, LPCRECTL b, LPCRECTL,
                      BOOL (STDMETHODCALLTYPE*)(ULONG_PTR), ULONG_PTR) override
    {
        if (aspect != DVASPECT_CONTENT) return DV_E_DVASPECT;
        if (!b) return E_INVALIDARG;
        const RECT r = { b->left, b->top, b->right, b->bottom };
        const int w = r.right - r.left, h = r.bottom - r.top;
        if (w <= 0 || h <= 0 || !RectVisible(hdc, &r)) return S_OK;
        int cx = w, cy = h;
        if ((long long)cx * cy > 12000000) { /* huge zoom: stretch a smaller DIB */
            const double s = sqrt(12000000.0 / ((double)w * h));
            cx = MaxVal(1, (int)(w * s)); cy = MaxVal(1, (int)(h * s));
        }
        used = ++g_picTick;
        if (!bad && (!dib || dw != cx || dh != cy)) bad = !Decode(cx, cy);
        HDC mem = dib ? ScaledDibDc(hdc) : nullptr;
        if (!mem) { FillRect(hdc, &r, (HBRUSH)GetStockObject(LTGRAY_BRUSH)); return S_OK; }
        const HGDIOBJ prev = SelectObject(mem, dib);
        if (dw == w && dh == h) BitBlt(hdc, r.left, r.top, w, h, mem, 0, 0, SRCCOPY);
        else {
            const int mode = SetStretchBltMode(hdc, COLORONCOLOR);
            StretchBlt(hdc, r.left, r.top, w, h, mem, 0, 0, dw, dh, SRCCOPY);
            SetStretchBltMode(hdc, mode);
        }
        SelectObject(mem, prev);
        return S_OK;
    }
    STDMETHODIMP GetColorSet(DWORD, LONG, void*, DVTARGETDEVICE*, HDC, LOGPALETTE**) override { return E_NOTIMPL; }
    STDMETHODIMP Freeze(DWORD, LONG, void*, DWORD*) override { return E_NOTIMPL; }
    STDMETHODIMP Unfreeze(DWORD) override { return E_NOTIMPL; }
    STDMETHODIMP SetAdvise(DWORD, DWORD, IAdviseSink*) override { return S_OK; }
    STDMETHODIMP GetAdvise(DWORD*, DWORD*, IAdviseSink**) override { return E_NOTIMPL; }
    STDMETHODIMP GetExtent(DWORD, LONG, DVTARGETDEVICE*, LPSIZEL s) override
    {
        if (!s) return E_POINTER;
        *s = extent;
        return S_OK;
    }

    /* IOleObject: a static picture, nothing to activate or persist */
    STDMETHODIMP SetClientSite(IOleClientSite*) override { return S_OK; }
    STDMETHODIMP GetClientSite(IOleClientSite** s) override { if (s) *s = nullptr; return S_OK; }
    STDMETHODIMP SetHostNames(LPCOLESTR, LPCOLESTR) override { return S_OK; }
    STDMETHODIMP Close(DWORD) override { return S_OK; }
    STDMETHODIMP SetMoniker(DWORD, IMoniker*) override { return E_NOTIMPL; }
    STDMETHODIMP GetMoniker(DWORD, DWORD, IMoniker**) override { return E_NOTIMPL; }
    STDMETHODIMP InitFromData(IDataObject*, BOOL, DWORD) override { return E_NOTIMPL; }
    STDMETHODIMP GetClipboardData(DWORD, IDataObject**) override { return E_NOTIMPL; }
    STDMETHODIMP DoVerb(LONG, LPMSG, IOleClientSite*, LONG, HWND, LPCRECT) override { return E_NOTIMPL; }
    STDMETHODIMP EnumVerbs(IEnumOLEVERB**) override { return E_NOTIMPL; }
    STDMETHODIMP Update() override { return S_OK; }
    STDMETHODIMP IsUpToDate() override { return S_OK; }
    STDMETHODIMP GetUserClassID(CLSID* c) override { if (c) *c = CLSID_4PeekPic; return S_OK; }
    STDMETHODIMP GetUserType(DWORD, LPOLESTR*) override { return E_NOTIMPL; }
    STDMETHODIMP SetExtent(DWORD, SIZEL*) override { return E_NOTIMPL; }
    STDMETHODIMP GetExtent(DWORD, SIZEL* s) override
    {
        if (!s) return E_POINTER;
        *s = extent;
        return S_OK;
    }
    STDMETHODIMP Advise(IAdviseSink*, DWORD*) override { return E_NOTIMPL; }
    STDMETHODIMP Unadvise(DWORD) override { return E_NOTIMPL; }
    STDMETHODIMP EnumAdvise(IEnumSTATDATA**) override { return E_NOTIMPL; }
    STDMETHODIMP GetMiscStatus(DWORD, DWORD* s) override { if (s) *s = 0; return S_OK; }
    STDMETHODIMP SetColorScheme(LOGPALETTE*) override { return E_NOTIMPL; }
};

/* replaces the current selection with the picture; `d` survives a failure */
static bool PicInsert(HWND edit, IRichEditOle* ole, IRichEditOleCallback* storage, std::string& d, long wTw, long hTw)
{
    IOleClientSite* site = nullptr;
    IStorage* stg = nullptr;
    if (!ole || FAILED(ole->GetClientSite(&site)) || !site) return false;
    storage->GetNewStorage(&stg);
    PicObject* pic = new PicObject(std::move(d), wTw, hTw);
    SendMessageW(edit, EM_REPLACESEL, FALSE, (LPARAM)L"");
    REOBJECT ro = {};
    ro.cbStruct = sizeof(ro);
    ro.cp = REO_CP_SELECTION;
    ro.clsid = CLSID_4PeekPic;
    ro.poleobj = pic;
    ro.pstg = stg;
    ro.polesite = site;
    ro.sizel = pic->extent;
    ro.dvaspect = DVASPECT_CONTENT;
    const bool ok = SUCCEEDED(ole->InsertObject(&ro));
    if (!ok) d = std::move(pic->data);
    pic->Release();
    if (stg) stg->Release();
    site->Release();
    return ok;
}
