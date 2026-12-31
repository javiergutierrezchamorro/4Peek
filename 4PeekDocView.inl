/*
 * 4PeekDocView.inl — Word / ODT / RTF / Markdown / FB2 pages in the RichEdit
 * that ships with Windows (msftedit.dll). Included by 4PeekViewer.cpp.
 * The child is a centered white "page" over a gray desk, like Word.
 */

static HWND g_hDoc = nullptr;
static int  g_docPageTw = 11906, g_docMarTw = 1440;

/* documents are untrusted: never let RichEdit create an OLE object */
struct DocNoOle : IRichEditOleCallback {
    STDMETHODIMP QueryInterface(REFIID, void** p) override { *p = this; return S_OK; }
    STDMETHODIMP_(ULONG) AddRef() override { return 1; }
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    /* RichEdit needs a storage for every picture it reads from RTF */
    STDMETHODIMP GetNewStorage(LPSTORAGE* out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        ILockBytes* bytes = nullptr;
        HRESULT hr = CreateILockBytesOnHGlobal(nullptr, TRUE, &bytes);
        if (FAILED(hr)) return hr;
        hr = StgCreateDocfileOnILockBytes(bytes, STGM_CREATE | STGM_READWRITE | STGM_SHARE_EXCLUSIVE, 0, out);
        bytes->Release();
        return hr;
    }
    STDMETHODIMP GetInPlaceContext(LPOLEINPLACEFRAME*, LPOLEINPLACEUIWINDOW*, LPOLEINPLACEFRAMEINFO) override { return E_FAIL; }
    STDMETHODIMP ShowContainerUI(BOOL) override { return E_FAIL; }
    /* RTF we generate holds only pictures. A .rtf from disk may embed real OLE
       servers: let in nothing but the static picture classes. */
    BOOL ownRtf = FALSE;
    STDMETHODIMP QueryInsertObject(LPCLSID id, LPSTORAGE, LONG) override
    {
        if (ownRtf || !id) return S_OK;
        static const GUID none = {};
        if (IsEqualGUID(*id, none)) return S_OK;
        for (DWORD d : { 0x315u, 0x316u, 0x319u }) { /* StaticMetafile, StaticDib, EnhMetafile */
            const GUID g = { d, 0, 0, { 0xC0, 0, 0, 0, 0, 0, 0, 0x46 } };
            if (IsEqualGUID(*id, g)) return S_OK;
        }
        return E_FAIL;
    }
    STDMETHODIMP DeleteObject(LPOLEOBJECT) override { return S_OK; }
    STDMETHODIMP QueryAcceptData(LPDATAOBJECT, CLIPFORMAT*, DWORD, BOOL, HGLOBAL) override { return E_FAIL; }
    STDMETHODIMP ContextSensitiveHelp(BOOL) override { return E_NOTIMPL; }
    STDMETHODIMP GetClipboardData(CHARRANGE*, DWORD, LPDATAOBJECT*) override { return E_NOTIMPL; }
    STDMETHODIMP GetDragDropEffect(BOOL, DWORD, LPDWORD) override { return E_NOTIMPL; }
    STDMETHODIMP GetContextMenu(WORD, LPOLEOBJECT, CHARRANGE*, HMENU*) override { return E_NOTIMPL; }
};
static DocNoOle g_docNoOle;

/* keys the viewer owns still work after a click inside the page */
static LRESULT CALLBACK DocSubclass(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR)
{
    const HWND parent = GetParent(h);
    const BOOL ctrl = GetKeyState(VK_CONTROL) < 0;
    switch (msg) {
    case WM_KEYDOWN:
        if (!g_findOn && (wp == VK_UP || wp == VK_DOWN || wp == VK_PRIOR || wp == VK_NEXT ||
                          wp == VK_HOME || wp == VK_END)) {
            const WPARAM cmd = wp == VK_UP ? SB_LINEUP : wp == VK_DOWN ? SB_LINEDOWN :
                               wp == VK_PRIOR ? SB_PAGEUP : wp == VK_NEXT ? SB_PAGEDOWN :
                               wp == VK_HOME ? SB_TOP : SB_BOTTOM;
            SendMessageW(h, WM_VSCROLL, cmd, 0);
            return 0;
        }
        if (ctrl && (wp == L'C' || wp == L'A')) {
            CHARRANGE cr = {};
            SendMessageW(h, EM_EXGETSEL, 0, (LPARAM)&cr);
            if (wp == L'A' || cr.cpMax != cr.cpMin) break; /* copy the selected text */
        }
        SendMessageW(parent, msg, wp, lp);
        return 0;
    case WM_SYSKEYDOWN:
        if (wp == VK_LEFT || wp == VK_RIGHT) { SendMessageW(parent, msg, wp, lp); return 0; }
        break;
    case WM_CHAR:
        if (g_findOn) SendMessageW(parent, msg, wp, lp);
        if (wp != 3 && wp != 1) return 0;
        break;
    case WM_MOUSEWHEEL:
        if (ctrl) { SendMessageW(parent, msg, wp, lp); return 0; }
        break;
    case WM_CONTEXTMENU:
    case WM_DROPFILES:
        return SendMessageW(parent, msg, msg == WM_CONTEXTMENU ? (WPARAM)parent : wp, lp);
    }
    return DefSubclassProc(h, msg, wp, lp);
}

static void DocDestroy()
{
    /* a pending deferred stream-in belongs to a document that is going away */
    if (g_docRtf) { HeapFree(GetProcessHeap(), 0, g_docRtf); g_docRtf = nullptr; }
    g_docRtfN = 0;
    if (g_hDoc) { DestroyWindow(g_hDoc); g_hDoc = nullptr; }
}

/* page width, margins and zoom follow the window */
static void DocPlace(HWND hwnd)
{
    if (!g_hDoc) return;
    const RECT cr = ContentRect(hwnd);
    const double z = MaxVal(0.4, MinVal(4.0, g_zoom));
    const int gap = MulDiv(12, g_dpi, 96), sb = GetSystemMetrics(SM_CXVSCROLL);
    const int top = cr.top + gap + (g_findOn ? MulDiv(32, g_dpi, 96) : 0);
    const int page = (int)(MulDiv(g_docPageTw, g_dpi, 1440) * z) + sb;
    const int w = MaxVal(50, MinVal(page, (int)(cr.right - cr.left) - 2 * gap));
    MoveWindow(g_hDoc, cr.left + (cr.right - cr.left - w) / 2, top, w, MaxVal(20, (int)cr.bottom - top), TRUE);
    RECT in; GetClientRect(g_hDoc, &in);
    const int m = MaxVal(gap, MinVal((int)(MulDiv(g_docMarTw, g_dpi, 1440) * z), (int)in.right / 10));
    in.left += m; in.right -= m; in.top += gap;
    SendMessageW(g_hDoc, EM_SETRECT, 0, (LPARAM)&in);
    SendMessageW(g_hDoc, EM_SETZOOM, (WPARAM)(int)(z * 100), 100);
}

struct DocStream { const char* p; size_t left; };

static DWORD CALLBACK DocStreamIn(DWORD_PTR cookie, LPBYTE buf, LONG cb, LONG* done)
{
    DocStream* s = (DocStream*)cookie;
    const size_t n = MinVal((size_t)cb, s->left);
    memcpy(buf, s->p, n);
    s->p += n; s->left -= n;
    *done = (LONG)n;
    return 0;
}

static BOOL DocCreate(HWND hwnd, const char* rtf, size_t n)
{
    /* LOAD_LIBRARY_SEARCH_SYSTEM32 is a Windows 8+ flag: Vista and 7 fall
       back to the standard search (msftedit.dll lives in System32 anyway). */
    static HMODULE msftedit = [] {
        HMODULE m = LoadLibraryExW(L"msftedit.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!m) m = LoadLibraryW(L"msftedit.dll");
        return m;
    }();
    DocDestroy();
    if (!msftedit || !rtf) return FALSE;
    g_hDoc = CreateWindowExW(0, L"RICHEDIT50W", L"",
        WS_CHILD | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_NOHIDESEL,
        0, 0, 100, 100, hwnd, nullptr, g_hInst, nullptr);
    if (!g_hDoc) return FALSE;
    const int kind = DocKindForPath(g_path);
    g_docNoOle.ownRtf = kind != DOC_RTF && kind != DOC_WORD97; /* a .doc may really be RTF */
    SendMessageW(g_hDoc, EM_SETOLECALLBACK, 0, (LPARAM)&g_docNoOle);
    SendMessageW(g_hDoc, EM_SETBKGNDCOLOR, 0, RGB(255, 255, 255));
    SendMessageW(g_hDoc, EM_EXLIMITTEXT, 0, 0x7FFFFFF);
    SendMessageW(g_hDoc, EM_SETTARGETDEVICE, 0, 0); /* wrap to the window */
    SendMessageW(g_hDoc, EM_SETUNDOLIMIT, 0, 0); /* read-only: no undo copy of the stream */
    SetWindowSubclass(g_hDoc, DocSubclass, 1, 0);
    RevokeDragDrop(g_hDoc);
    DragAcceptFiles(g_hDoc, TRUE);
    DocPlace(hwnd); /* width first: the text is laid out once */
    /* msftedit does not reliably draw \pict\pngblip / jpegblip coming from RTF:
       swap each one for a text mark, then insert the real picture there with
       EM_INSERTIMAGE (Windows 8+). RichEdit also has no hex left to parse. */
    struct Pic { std::string data; long w, h; };
    std::vector<Pic> pics;
    std::string lean;
    if (g_docNoOle.ownRtf) {
        const std::string_view all(rtf, n);
        size_t done = 0, at = 0;
        while ((at = all.find("{\\pict\\", at)) != std::string_view::npos) {
            const size_t wg = all.find("\\picwgoal", at), hg = all.find("\\pichgoal", at), end = all.find('}', at);
            if (end == std::string_view::npos) break;
            if (wg == std::string_view::npos || hg == std::string_view::npos || wg > end || hg > end) { at = end; continue; }
            Pic p = { std::string(), atol(rtf + wg + 9), atol(rtf + hg + 9) };
            size_t i = all.find(' ', hg + 9); /* the hex run follows the \pichgoal value */
            if (i == std::string_view::npos || i > end) i = end;
            while (i < end && rtf[i] == ' ') ++i;
            p.data.resize((end - i) / 2);
            for (size_t k = 0; k < p.data.size(); ++k) {
                const int a = rtf[i + k * 2], b = rtf[i + k * 2 + 1];
                p.data[k] = (char)(((a <= '9' ? a - '0' : a - 'a' + 10) << 4) | (b <= '9' ? b - '0' : b - 'a' + 10));
            }
            lean.append(rtf + done, at - done);
            lean += "@@4pk" + std::to_string(pics.size()) + "@@";
            pics.push_back(std::move(p));
            done = at = end + 1;
        }
        if (!pics.empty()) lean.append(rtf + done, n - done);
    }
    DocStream s = { pics.empty() ? rtf : lean.data(), pics.empty() ? n : lean.size() };
    EDITSTREAM es = { (DWORD_PTR)&s, 0, DocStreamIn };
    SendMessageW(g_hDoc, EM_STREAMIN, SF_RTF, (LPARAM)&es);
    if (!pics.empty()) {
        /* same layout as RICHEDIT_IMAGE_PARAMETERS */
        struct { LONG xWidth, yHeight, Ascent, Type; LPCWSTR alt; IStream* stream; } ip;
        SendMessageW(g_hDoc, EM_SETREADONLY, FALSE, 0);
        LONG from = 0;
        for (size_t k = 0; k < pics.size(); ++k) {
            WCHAR mark[24];
            swprintf_s(mark, L"@@4pk%u@@", (unsigned)k);
            FINDTEXTEXW f = {};
            f.chrg.cpMin = from; f.chrg.cpMax = -1;
            f.lpstrText = mark;
            if (SendMessageW(g_hDoc, EM_FINDTEXTEXW, FR_DOWN, (LPARAM)&f) < 0) continue;
            from = f.chrgText.cpMin;
            SendMessageW(g_hDoc, EM_EXSETSEL, 0, (LPARAM)&f.chrgText);
            ip.xWidth = MulDiv(pics[k].w, 127, 72); /* twips -> HIMETRIC */
            ip.yHeight = MulDiv(pics[k].h, 127, 72);
            ip.Ascent = ip.yHeight;
            ip.Type = TA_BASELINE;
            ip.alt = L"";
            ip.stream = SHCreateMemStream((const BYTE*)pics[k].data.data(), (UINT)pics[k].data.size());
            if (!ip.stream || SendMessageW(g_hDoc, WM_USER + 314 /* EM_INSERTIMAGE */, 0, (LPARAM)&ip) != S_OK)
                SendMessageW(g_hDoc, EM_REPLACESEL, FALSE, (LPARAM)L"[image]");
            if (ip.stream) ip.stream->Release();
            std::string().swap(pics[k].data);
        }
        SendMessageW(g_hDoc, EM_SETREADONLY, TRUE, 0);
    }
    CHARRANGE top = { 0, 0 };
    SendMessageW(g_hDoc, EM_EXSETSEL, 0, (LPARAM)&top);
    SendMessageW(g_hDoc, WM_VSCROLL, SB_TOP, 0);
    ShowWindow(g_hDoc, SW_SHOWNA);
    return TRUE;
}

/* Ctrl+F: match positions are RichEdit character indexes */
static void DocFindCollect()
{
    g_findCount = 0;
    if (!g_findN) return;
    FINDTEXTEXW f = {};
    f.chrg.cpMin = 0; f.chrg.cpMax = -1;
    f.lpstrText = g_find;
    while (g_findCount < 10000 && SendMessageW(g_hDoc, EM_FINDTEXTEXW, FR_DOWN, (LPARAM)&f) >= 0) {
        if (g_findCount >= g_findCap) {
            const int nc = g_findCap ? g_findCap * 2 : 4096;
            int* nf = g_findOff ? (int*)HeapReAlloc(GetProcessHeap(), 0, g_findOff, nc * sizeof(int))
                                : (int*)HeapAlloc(GetProcessHeap(), 0, nc * sizeof(int));
            if (!nf) break;
            g_findOff = nf; g_findCap = nc;
        }
        g_findOff[g_findCount++] = f.chrgText.cpMin;
        f.chrg.cpMin = f.chrgText.cpMax;
    }
}

static void DocFindShow()
{
    if (!g_findCount) return;
    const CHARRANGE r = { g_findOff[g_findCur], g_findOff[g_findCur] + g_findN };
    SendMessageW(g_hDoc, EM_EXSETSEL, 0, (LPARAM)&r);
    SendMessageW(g_hDoc, EM_SCROLLCARET, 0, 0);
}
