/*
 * 4PeekRich.inl — documents -> RTF for the native RichEdit view (4PeekDocView.inl).
 * Included by 4PeekOoxml.cpp: reuses its Zip / Xml / Attr / Decode helpers.
 * Keeps what makes a page look like Word: fonts, sizes, colors, alignment,
 * indents, spacing, lists, tables and pictures.
 */

struct RStyle { /* -1 / NOVAL = inherit */
    static const int NOVAL = -100000;
    int b = -1, i = -1, u = -1, s = -1, caps = -1, vert = -1;
    int size = NOVAL, color = NOVAL, high = NOVAL;
    int lineMult = -1; /* RTF: 1 = proportional, 0 = exact */
    std::wstring font;
    int jc = -1, li = NOVAL, ri = NOVAL, fi = NOVAL, sb = NOVAL, sa = NOVAL, line = NOVAL, shade = NOVAL, brk = -1;
    void Over(const RStyle& o) {
#define OV(f, none) if (o.f != none) f = o.f
        OV(b, -1); OV(i, -1); OV(u, -1); OV(s, -1); OV(caps, -1); OV(vert, -1);
        OV(size, NOVAL); OV(color, NOVAL); OV(high, NOVAL); OV(lineMult, -1);
        OV(jc, -1); OV(li, NOVAL); OV(ri, NOVAL); OV(fi, NOVAL); OV(sb, NOVAL); OV(sa, NOVAL);
        OV(line, NOVAL); OV(shade, NOVAL); OV(brk, -1);
#undef OV
        if (!o.font.empty()) font = o.font;
    }
};

struct RtfOut {
    std::string body;
    std::vector<std::wstring> fonts;
    std::vector<int> colors;
    size_t pictBytes = 0;

    RtfOut(const wchar_t* def) { fonts.push_back(def); fonts.push_back(L"Consolas"); fonts.push_back(L"Symbol"); }
    void Num(const char* w, int v) { RtfNum(body, w, v); }
    int Font(const std::wstring& f) {
        if (f.empty()) return 0;
        for (size_t k = 0; k < fonts.size(); ++k) if (fonts[k] == f) return (int)k;
        if (fonts.size() > 60) return 0;
        fonts.push_back(f);
        return (int)fonts.size() - 1;
    }
    int Color(int rgb) {
        if (rgb < 0) return 0;
        for (size_t k = 0; k < colors.size(); ++k) if (colors[k] == rgb) return (int)k + 1;
        if (colors.size() > 250) return 0;
        colors.push_back(rgb);
        return (int)colors.size();
    }
    static void Esc(std::string& o, const std::wstring& t) {
        const size_t n = t.size();
        for (size_t i = 0; i < n;) {
            size_t j = i; /* plain ASCII goes in one block, not char by char */
            while (j < n && t[j] >= 32 && t[j] < 127 && t[j] != L'\\' && t[j] != L'{' && t[j] != L'}') ++j;
            if (j > i) {
                const size_t at = o.size();
                o.resize(at + (j - i));
                char* d = &o[at];
                while (i < j) *d++ = (char)t[i++];
            }
            if (i >= n) break;
            const wchar_t c = t[i++];
            if (c == L'\n') o += "\\line ";           /* paragraphs stay paragraphs */
            else RtfEsc(o, c); /* shared unicode/brace/tab escape (4PeekRtfOut.h) */
        }
    }
    void Para(const RStyle& p) {
        static const char* J[] = { "\\ql", "\\qc", "\\qr", "\\qj" };
        const int N = RStyle::NOVAL;
        body += "\\pard";
        body += J[p.jc < 0 ? 0 : p.jc & 3];
        if (p.li != N) Num("\\li", p.li);
        if (p.ri != N) Num("\\ri", p.ri);
        if (p.fi != N) Num("\\fi", p.fi);
        if (p.sb != N) Num("\\sb", p.sb);
        if (p.sa != N) Num("\\sa", p.sa);
        if (p.line != N && p.line != 240) {
            Num("\\sl", p.line);
            if (p.lineMult >= 0) body += p.lineMult ? "\\slmult1" : "\\slmult0";
        }
        if (p.shade >= 0) Num("\\highlight", Color(p.shade));
        body += ' ';
    }
    void Run(const RStyle& c, const std::wstring& t) { RunTo(body, c, t); }

    /* Word splits one sentence into many runs with the same look (spell check,
       revision ids): they are merged into a single group, so RichEdit parses
       and stores far fewer of them */
    std::string head, lastHead;
    const std::string* lastOut = nullptr;
    size_t lastAt = 0, lastEnd = 0;
    void RunTo(std::string& o, const RStyle& c, const std::wstring& t) {
        if (t.empty()) return;
        head.assign(1, '{');
        RtfNum(head, "\\f", Font(c.font));
        RtfNum(head, "\\fs", c.size > 0 ? c.size : 22);
        if (c.b == 1) head += "\\b";
        if (c.i == 1) head += "\\i";
        if (c.u == 1) head += "\\ul";
        if (c.s == 1) head += "\\strike";
        if (c.caps == 1) head += "\\caps";
        if (c.vert == 1) head += "\\super";
        if (c.vert == 2) head += "\\sub";
        if (c.color >= 0) RtfNum(head, "\\cf", Color(c.color));
        if (c.high >= 0) RtfNum(head, "\\highlight", Color(c.high));
        head += ' ';
        /* self-checking: same buffer, nothing appended since, same header */
        if (lastOut == &o && o.size() == lastEnd && lastEnd > lastAt && o.back() == '}' &&
            head == lastHead && !o.compare(lastAt, head.size(), head)) {
            o.pop_back();
        } else {
            lastAt = o.size();
            o += head;
            lastHead = head;
            lastOut = &o;
        }
        Esc(o, t);
        o += '}';
        lastEnd = o.size();
    }
    /* png / jpeg after re-encoding (EMF/WMF/TIFF arrive via g_officeShrink,
       the same path the DOC/PPT converters use); size in twips */
    struct Ref { int job, w, h; };
    PicJobs pj;
    std::vector<Ref> refs;
    void Picture(std::string d, int w, int h) {
        bool png = d.size() > 24 && !memcmp(d.data(), "\x89PNG", 4);
        bool jpg = d.size() > 4 && (u8)d[0] == 0xFF && (u8)d[1] == 0xD8;
        const unsigned edge = PictureEdge(w, h);
        unsigned pw = 0, ph = 0; bool isPng = false;
        const bool big = (png || jpg) &&
            OfficeRtf::ImageSize((const unsigned char*)d.data(), d.size(), pw, ph, isPng) &&
            (pw > edge + edge / 4 || ph > edge + edge / 4);
        const bool convert = (big || (!png && !jpg)) && g_officeShrink && d.size() <= (32u << 20);
        if (convert) {
            const int job = pj.Add((const unsigned char*)d.data(), d.size(), edge);
            if (job >= 0) {
                PicJobs::Mark(body, refs.size());
                refs.push_back({ job, w, h });
                return;
            }
            std::string shrunk;
            if (g_officeShrink((const unsigned char*)d.data(), d.size(), edge, shrunk)) {
                png = shrunk.size() > 24 && !memcmp(shrunk.data(), "\x89PNG", 4);
                jpg = shrunk.size() > 4 && (u8)shrunk[0] == 0xFF && (u8)shrunk[1] == 0xD8;
                if (png || jpg) d = std::move(shrunk); /* the old bytes were undecodable */
            }
        }
        Emit(body, d, w, h);
    }
    void Emit(std::string& o, const std::string& d, int w, int h) {
        const bool png = d.size() > 24 && !memcmp(d.data(), "\x89PNG", 4);
        const bool jpg = d.size() > 4 && (u8)d[0] == 0xFF && (u8)d[1] == 0xD8;
        if ((!png && !jpg) || pictBytes + d.size() > (8u << 20)) return;
        pictBytes += d.size();
        /* no size given: use the picture's own pixel size at 96 dpi, so the
           page shows the real aspect instead of a 4:3 guess */
        unsigned pw = 0, ph = 0; bool isPng = false;
        OfficeRtf::ImageSize((const unsigned char*)d.data(), d.size(), pw, ph, isPng);
        if (w <= 0) w = (int)std::min<long>(9600, (long)pw * 15);
        if (h <= 0) h = (int)std::min<long>(9600, (long)ph * 15);
        if (w <= 0) w = 4320;
        if (h <= 0) h = (int)((long long)w * 3 / 4);
        if (w > 9600) { h = (int)((long long)h * 9600 / w); w = 9600; }
        o += png ? "{\\pict\\pngblip" : "{\\pict\\jpegblip";
        RtfNum(o, "\\picwgoal", w); RtfNum(o, "\\pichgoal", h); o += ' ';
        const size_t at = o.size();
        o.resize(at + d.size() * 2);
        RtfAppendHex(&o[at], (const unsigned char*)d.data(), d.size());
        o += '}';
    }
    std::string Finish() {
        pj.Run();
        std::string o = "{\\rtf1\\ansi\\uc1\\deff0{\\fonttbl";
        for (size_t k = 0; k < fonts.size(); ++k) {
            o += "{\\f"; RtfDec(o, (long)k); o += ' ';
            Esc(o, fonts[k]);
            o += ";}";
        }
        o += "}{\\colortbl;";
        for (int c : colors) {
            RtfNum(o, "\\red", (c >> 16) & 255);
            RtfNum(o, "\\green", (c >> 8) & 255);
            RtfNum(o, "\\blue", c & 255);
            o += ';';
        }
        o += "}";
        size_t need = o.size() + body.size() + 8; /* one allocation for the copy */
        for (const Ref& f : refs) {
            const PicJobs::Job& j = pj.jobs[(size_t)f.job];
            need += (j.ok ? j.out : j.src).size() * 2 + 96;
        }
        o.reserve(std::min<size_t>(need, body.size() + (17u << 20)));
        PicJobs::Splice(o, body, [&](size_t k) {
            if (k >= refs.size()) return;
            const PicJobs::Job& j = pj.jobs[(size_t)refs[k].job];
            Emit(o, j.ok ? j.out : j.src, refs[k].w, refs[k].h);
        });
        o += "}";
        return o;
    }
};

/* table: cells hold finished RTF fragments, widths in twips */
struct RCell { std::string rtf; int w = 0, span = 1, shade = -1; };
struct RTable {
    std::vector<int> cols;
    std::vector<std::vector<RCell>> rows;
    bool borders = true;
};

static void RtfTable(RtfOut& r, const RTable& t)
{
    size_t maxc = 1;
    for (const auto& row : t.rows) maxc = std::max(maxc, row.size());
    for (const auto& row : t.rows) {
        if (row.empty()) continue;
        r.body += "\\trowd\\trgaph108";
        int x = 0; size_t col = 0;
        for (const RCell& c : row) {
            int w = 0;
            for (int k = 0; k < c.span; ++k, ++col) if (col < t.cols.size()) w += t.cols[col];
            if (w <= 0) w = c.w > 0 ? c.w : (int)(9000 / maxc);
            x += w;
            if (t.borders)
                r.body += "\\clbrdrt\\brdrs\\brdrw10\\clbrdrl\\brdrs\\brdrw10\\clbrdrb\\brdrs\\brdrw10\\clbrdrr\\brdrs\\brdrw10";
            if (c.shade >= 0) r.Num("\\clcbpat", r.Color(c.shade));
            r.Num("\\cellx", x);
        }
        for (const RCell& c : row) {
            std::string s = c.rtf;
            if (s.size() >= 5 && !s.compare(s.size() - 5, 5, "\\par\n")) s.resize(s.size() - 5);
            r.body += s;
            r.body += "\\cell ";
        }
        r.body += "\\row\n";
    }
    r.body += "\\pard ";
}

static int HexRgb(const std::string& v) /* "RRGGBB" or "#RRGGBB"; else NOVAL */
{
    const char* p = v.c_str();
    if (*p == '#') ++p;
    if (strlen(p) != 6) return RStyle::NOVAL;
    char* end = nullptr;
    const long c = strtol(p, &end, 16);
    return *end ? RStyle::NOVAL : (int)c;
}

static std::wstring Wide(const std::string& s)
{
    std::wstring w;
    Decode(w, s.data(), s.size());
    return w;
}

static std::wstring Roman(int n, bool upper)
{
    static const struct { int v; const wchar_t* s; } R[] = { {1000,L"m"},{900,L"cm"},{500,L"d"},{400,L"cd"},{100,L"c"},
        {90,L"xc"},{50,L"l"},{40,L"xl"},{10,L"x"},{9,L"ix"},{5,L"v"},{4,L"iv"},{1,L"i"} };
    std::wstring o;
    for (const auto& r : R) while (n >= r.v && o.size() < 20) { o += r.s; n -= r.v; }
    if (upper) for (auto& c : o) c = (wchar_t)(c - 32);
    return o;
}

/* ---------- DOCX ---------- */

struct DStyle { std::string based; RStyle st; int numId = -1, ilvl = -1; };
struct DLevel { std::string fmt; std::wstring text; int li = 720, hang = 360, start = 1; };

/* one pPr / rPr child element applied to a style */
static void DocxProp(const Tok& t, RStyle& st)
{
    const std::string& n = t.name;
    const std::string val = Attr(t, "w:val");
    if (n == "b") st.b = FlagOn(val);
    else if (n == "i") st.i = FlagOn(val);
    else if (n == "u") st.u = FlagOn(val);
    else if (n == "strike" || n == "dstrike") st.s = FlagOn(val);
    else if (n == "caps") st.caps = FlagOn(val);
    else if (n == "vertAlign") st.vert = val == "superscript" ? 1 : val == "subscript" ? 2 : 0;
    else if (n == "sz") st.size = atoi(val.c_str());
    else if (n == "color") st.color = HexRgb(val);
    else if (n == "highlight")
        st.high = val == "yellow" ? 0xFFFF00 : val == "green" ? 0x00FF00 : val == "cyan" ? 0x00FFFF :
                  val == "magenta" ? 0xFF00FF : val == "red" ? 0xFF0000 : val == "lightGray" ? 0xD3D3D3 :
                  val == "darkBlue" ? 0x00008B : val == "blue" ? 0x0000FF : val == "darkCyan" ? 0x008B8B :
                  val == "darkGreen" ? 0x006400 : val == "darkMagenta" ? 0x8B008B : val == "darkRed" ? 0x8B0000 :
                  val == "darkYellow" ? 0x808000 : val == "darkGray" ? 0xA9A9A9 : val == "black" ? 0x000000 :
                  val == "white" ? 0xFFFFFF : st.high;
    else if (n == "rFonts") {
        std::string f = Attr(t, "w:ascii");
        if (f.empty()) f = Attr(t, "w:hAnsi");
        if (f.empty()) f = Attr(t, "w:eastAsia");
        if (f.empty()) f = Attr(t, "w:cs");
        if (!f.empty()) st.font = Wide(f);
    }
    else if (n == "jc") st.jc = val == "center" ? 1 : val == "right" || val == "end" ? 2 : val == "both" || val == "distribute" ? 3 : 0;
    else if (n == "ind") {
        std::string v = Attr(t, "w:left"); if (v.empty()) v = Attr(t, "w:start");
        if (!v.empty()) st.li = atoi(v.c_str());
        v = Attr(t, "w:right"); if (v.empty()) v = Attr(t, "w:end");
        if (!v.empty()) st.ri = atoi(v.c_str());
        v = Attr(t, "w:firstLine"); if (!v.empty()) st.fi = atoi(v.c_str());
        v = Attr(t, "w:hanging"); if (!v.empty()) st.fi = -atoi(v.c_str());
    } else if (n == "spacing") {
        std::string v = Attr(t, "w:before"); if (!v.empty()) st.sb = atoi(v.c_str());
        v = Attr(t, "w:after"); if (!v.empty()) st.sa = atoi(v.c_str());
        v = Attr(t, "w:line");
        if (!v.empty()) {
            st.line = atoi(v.c_str());
            const std::string rule = Attr(t, "w:lineRule");
            st.lineMult = rule == "exact" || rule == "atLeast" ? 0 : 1;
            /* RTF represents exact spacing with a negative *sl value. */
            if (rule == "exact" && st.line > 0) st.line = -st.line;
        }
    } else if (n == "shd") { const int c = HexRgb(Attr(t, "w:fill")); if (c != RStyle::NOVAL) st.shade = c; }
    else if (n == "pageBreakBefore") st.brk = FlagOn(val);
}

static void DocxThemeFont(const Tok& t, RStyle& st,
                          const std::wstring& body, const std::wstring& heading)
{
    if (t.name != "rFonts" || !st.font.empty()) return;
    std::string th = Attr(t, "w:asciiTheme");
    if (th.empty()) th = Attr(t, "w:hAnsiTheme");
    if (th.empty()) th = Attr(t, "w:eastAsiaTheme");
    if (th.empty()) th = Attr(t, "w:cstheme");
    if (th.empty()) th = Attr(t, "w:csTheme");
    if (!th.empty()) st.font = th.compare(0, 5, "major") ? body : heading;
}

static bool DocxRtf(Zip& z, std::string& rtf, int* pageTw, int* marTw)
{
    const std::string doc = z.Part("word/document.xml", 24u << 20);
    if (doc.empty()) return false;
    const std::string rels = z.Part("word/_rels/document.xml.rels", 1u << 20);

    /* rels parsed once: the per-image scan re-tokenized the same XML per
       <a:blip> (O(images × rels) on the load worker) */
    std::unordered_map<std::string, std::pair<std::string, bool>> relMap;
    {
        Xml x(rels); Tok t;
        while (x.Next(t))
            if (t.tag && !t.close && t.name == "Relationship")
                relMap.emplace(Attr(t, "Id"),
                               std::make_pair(Attr(t, "Target"), Attr(t, "TargetMode") == "External"));
    }
    auto zipRel = [&relMap](const std::string& id) -> std::string {
        const auto it = relMap.find(id);
        if (it == relMap.end() || it->second.second) return std::string(); /* missing or TargetMode="External" */
        const std::string& g = it->second.first;
        if (!g.empty() && g[0] == '/') return g.substr(1);
        return "word/" + g;
    };

    /* theme fonts, document defaults and named styles */
    std::wstring body = L"Calibri", heading = L"Calibri Light";
    {
        const std::string th = z.Part("word/theme/theme1.xml", 1u << 20);
        Xml x(th); Tok t; int which = 0;
        while (x.Next(t)) {
            if (!t.tag || t.close) continue;
            if (t.name == "majorFont") which = 1;
            else if (t.name == "minorFont") which = 2;
            else if (t.name == "latin" && which) {
                const std::string f = Attr(t, "typeface");
                if (!f.empty()) (which == 1 ? heading : body) = Wide(f);
                which = 0;
            }
        }
    }
    std::map<std::string, DStyle> styles;
    RStyle defs;
    std::string defPara;
    defs.size = 22;
    {
        const std::string s = z.Part("word/styles.xml", 8u << 20);
        Xml x(s); Tok t; DStyle* cur = nullptr; bool inDefs = false, inTbl = false;
        while (x.Next(t)) {
            if (!t.tag) continue;
            const std::string& n = t.name;
            if (n == "docDefaults") inDefs = !t.close;
            else if (n == "tblStylePr") inTbl = !t.close && !t.empty;
            else if (n == "style") {
                cur = nullptr;
                if (!t.close) {
                    const std::string id = Attr(t, "w:styleId");
                    cur = &styles[id];
                    if (Attr(t, "w:default") == "1" && Attr(t, "w:type") == "paragraph") defPara = id;
                }
            } else if (!t.close && !inTbl) {
                if (cur && n == "basedOn") cur->based = Attr(t, "w:val");
                else if (cur && n == "numId") cur->numId = atoi(Attr(t, "w:val").c_str());
                else if (cur && n == "ilvl") cur->ilvl = atoi(Attr(t, "w:val").c_str());
                else if (cur) {
                    DocxProp(t, cur->st);
                    DocxThemeFont(t, cur->st, body, heading);
                } else if (inDefs) {
                    DocxProp(t, defs);
                    DocxThemeFont(t, defs, body, heading);
                }
            }
        }
    }
    if (defs.font.empty()) defs.font = body;
    auto resolve = [&](const std::string& id, RStyle& out, int* numId, int* ilvl) {
        std::vector<const DStyle*> chain;
        std::string k = id;
        for (int d = 0; d < 12 && !k.empty(); ++d) {
            auto it = styles.find(k);
            if (it == styles.end()) break;
            chain.push_back(&it->second);
            k = it->second.based;
        }
        for (size_t i = chain.size(); i-- > 0;) {
            out.Over(chain[i]->st);
            if (numId && chain[i]->numId >= 0) *numId = chain[i]->numId;
            if (ilvl && chain[i]->ilvl >= 0) *ilvl = chain[i]->ilvl;
        }
    };

    /* list definitions */
    std::map<int, std::vector<DLevel>> abs;
    std::map<int, int> nums;
    std::map<int, std::vector<int>> counters;
    {
        const std::string s = z.Part("word/numbering.xml", 4u << 20);
        Xml x(s); Tok t; int a = -1, lv = -1, num = -1;
        while (x.Next(t)) {
            if (!t.tag || t.close) continue;
            const std::string& n = t.name;
            if (n == "abstractNum") { a = atoi(Attr(t, "w:abstractNumId").c_str()); abs[a].resize(9); lv = -1; }
            else if (n == "lvl") lv = std::min(8, std::max(0, atoi(Attr(t, "w:ilvl").c_str())));
            else if (n == "num") num = atoi(Attr(t, "w:numId").c_str());
            else if (n == "abstractNumId" && num >= 0) nums[num] = atoi(Attr(t, "w:val").c_str());
            else if (a >= 0 && lv >= 0 && num < 0) {
                DLevel& l = abs[a][lv];
                if (n == "numFmt") l.fmt = Attr(t, "w:val");
                else if (n == "lvlText") l.text = Wide(Attr(t, "w:val"));
                else if (n == "start") l.start = atoi(Attr(t, "w:val").c_str());
                else if (n == "ind") { RStyle st; DocxProp(t, st); if (st.li != RStyle::NOVAL) l.li = st.li; if (st.fi != RStyle::NOVAL) l.hang = -st.fi; }
            }
        }
    }

    RtfOut r(body.c_str());
    int pw = 11906, ml = 1440;
    std::vector<RTable> tables; /* stack: only the outermost is laid out */
    std::string para;           /* runs of the open paragraph */
    RStyle pst, rst, direct;
    std::string pStyleId;
    int numId = -1, ilvl = -1, skip = 0, picW = 0, picH = 0, parasOut = 0;
    bool inPPr = false, inRPr = false, inText = false, inDel = false, inRun = false, inHyperlink = false, styled = false;
    auto paraStyle = [&]() {
        if (styled) return;
        styled = true;
        pst = defs;
        int sn = -1, sl = -1;
        resolve(pStyleId.empty() ? defPara : pStyleId, pst, &sn, &sl);
        if (numId < 0) numId = sn;
        if (ilvl < 0) ilvl = sl < 0 ? 0 : sl;
    };

    /* a text box nests w:p inside w:p: park the anchoring paragraph */
    struct Held {
        std::string para, pStyleId;
        RStyle pst, rst, direct;
        int numId, ilvl;
        bool styled, inRun, inHyperlink;
    };
    std::vector<Held> held;
    int depth = 0;
    std::wstring run;

    Xml x(doc); Tok t;
    while (x.Next(t) && r.body.size() + para.size() < (24u << 20) && parasOut < 6000) {
        if (!t.tag) {
            if (inText && !skip && !inDel) {
                run.clear(); /* keeps its capacity: no allocation per text node */
                Decode(run, t.s, t.n);
                r.RunTo(para, rst, run);
            }
            continue;
        }
        const std::string& n = t.name;
        if (n == "Fallback") { if (!t.empty) skip += t.close ? -1 : 1; continue; }
        if (skip) continue;
        const bool open = !t.close;
        if (n == "p") {
            if (open) {
                if (depth > 0 && held.size() < 16)
                    held.push_back({ para, pStyleId, pst, rst, direct, numId, ilvl, styled, inRun, inHyperlink });
                para.clear(); pStyleId.clear(); direct = RStyle(); numId = ilvl = -1; styled = false;
            }
            if (open && !t.empty) { ++depth; continue; }
            if (!open && depth > 0) --depth;
            paraStyle();
            RStyle p = pst;
            std::wstring label;
            DLevel lvl;
            auto it = nums.find(numId);
            if (numId > 0 && it != nums.end() && abs.count(it->second)) {
                const std::vector<DLevel>& L = abs[it->second];
                const int lv = std::min(8, std::max(0, ilvl));
                lvl = L[lv];
                std::vector<int>& c = counters[it->second];
                if (c.empty()) { c.resize(9); for (int k = 0; k < 9; ++k) c[k] = L[k].start - 1; }
                ++c[lv];
                for (int k = lv + 1; k < 9; ++k) c[k] = L[k].start - 1;
                if (lvl.fmt == "bullet") {
                    const wchar_t g = lvl.text.empty() ? 0x2022 : lvl.text[0];
                    /* Symbol / Wingdings private-use glyphs -> plain Unicode */
                    label = g >= 0xF000 ? (g == 0xF0A7 ? L"\x25AA" : g == 0xF0D8 ? L"\x27A2" : g == 0xF0FC ? L"\x2713" : L"\x2022")
                                        : std::wstring(1, g == L'o' ? (wchar_t)0x25E6 : g);
                } else if (lvl.fmt != "none") {
                    for (size_t k = 0; k < lvl.text.size(); ++k) {
                        if (lvl.text[k] != L'%' || k + 1 >= lvl.text.size()) { label += lvl.text[k]; continue; }
                        const int d = lvl.text[++k] - L'1';
                        if (d < 0 || d > 8) continue;
                        const int v = std::max(1, c[d]);
                        const std::string& f = L[d].fmt;
                        if (f == "lowerLetter") label += (wchar_t)(L'a' + (v - 1) % 26);
                        else if (f == "upperLetter") label += (wchar_t)(L'A' + (v - 1) % 26);
                        else if (f == "lowerRoman") label += Roman(v, false);
                        else if (f == "upperRoman") label += Roman(v, true);
                        else label += std::to_wstring(v);
                    }
                }
                if (direct.li == RStyle::NOVAL) p.li = lvl.li;
                if (direct.fi == RStyle::NOVAL) p.fi = -lvl.hang;
            }
            if (p.brk == 1) r.body += "\\pard\\par\n";
            const size_t paraStart = r.body.size();
            r.Para(p);
            if (!label.empty()) {
                RStyle lc = p; lc.u = lc.i = 0;
                r.Run(lc, label + L"\t");
            }
            if (para.empty()) r.Run(p, L" "); /* empty paragraph keeps its height */
            r.body += para;
            para.clear();
            r.body += "\\par\n";
            ++parasOut;
            if (!tables.empty()) { /* move into the open cell */
                auto& rows = tables.back().rows;
                if (!rows.empty() && !rows.back().empty()) {
                    std::string s = r.body.substr(paraStart);
                    s.insert(5, "\\intbl"); /* right after \pard */
                    rows.back().back().rtf += s;
                }
                r.body.resize(paraStart);
            }
            if (depth > 0 && !held.empty() && held.size() >= (size_t)depth) {
                Held& h = held.back();
                para = std::move(h.para); pStyleId = std::move(h.pStyleId);
                pst = h.pst; rst = h.rst; direct = h.direct;
                numId = h.numId; ilvl = h.ilvl;
                styled = h.styled; inRun = h.inRun; inHyperlink = h.inHyperlink;
                held.pop_back();
            }
        }
        else if (n == "pPr") inPPr = open && !t.empty;
        else if (n == "rPr") {
            inRPr = open && !t.empty && inRun;
        }
        else if (n == "r") {
            inRun = open && !t.empty;
            if (inRun) {
                paraStyle(); rst = pst; rst.shade = -1;
                if (inHyperlink) { rst.u = 1; rst.color = 0x0563C1; }
            }
        }
        else if (n == "t") { inText = open && !t.empty; }
        else if (n == "hyperlink") inHyperlink = open && !t.empty;
        else if (n == "del") inDel = open && !t.empty;
        else if (!open) {
            if (n == "tbl" && !tables.empty()) {
                RTable done = tables.back();
                tables.pop_back();
                if (tables.empty()) RtfTable(r, done);
                else if (!tables.back().rows.empty() && !tables.back().rows.back().empty())
                    for (auto& row : done.rows) for (auto& c : row) tables.back().rows.back().back().rtf += c.rtf;
            }
            else if (n == "drawing" || n == "pict") picW = picH = 0;
        }
        else if (inPPr && n == "pStyle") pStyleId = Attr(t, "w:val");
        else if (inPPr && n == "numId") numId = atoi(Attr(t, "w:val").c_str());
        else if (inPPr && n == "ilvl") ilvl = atoi(Attr(t, "w:val").c_str());
        else if (inPPr && !inRPr && (n == "jc" || n == "ind" || n == "spacing" || n == "shd" || n == "pageBreakBefore")) {
            paraStyle(); /* pStyle comes first in pPr */
            DocxProp(t, pst); DocxProp(t, direct);
        }
        else if (inRPr && n == "rStyle") resolve(Attr(t, "w:val"), rst, nullptr, nullptr);
        else if (inRPr) {
            DocxProp(t, rst);
            DocxThemeFont(t, rst, body, heading);
        }
        else if (n == "tab" && inRun) para += "\\tab ";
        else if (n == "br" && inRun) {
            const std::string type = Attr(t, "w:type");
            para += type == "page" ? "\\page " : type == "column" ? "\\column " : "\\line ";
        }
        else if (n == "cr" && inRun) para += "\\line ";
        else if (n == "lastRenderedPageBreak") para += "\\page ";
        else if (n == "noBreakHyphen" && inRun) para += "\\_";
        else if (n == "softHyphen" && inRun) para += "\\-";
        else if (n == "extent") { picW = (int)(atoll(Attr(t, "cx").c_str()) / 635); picH = (int)(atoll(Attr(t, "cy").c_str()) / 635); }
        else if (n == "blip" || n == "imagedata") {
            const std::string part = zipRel(Attr(t, n == "blip" ? "r:embed" : "r:id"));
            if (!part.empty()) {
                std::string keep; keep.swap(r.body);
                r.Picture(z.Part(part.c_str(), 6u << 20), picW, picH);
                para += r.body;
                r.body.swap(keep);
            }
        }
        else if (n == "tbl" && !t.empty) { tables.push_back(RTable()); tables.back().borders = false; }
        else if (!tables.empty() && n == "tblStyle") tables.back().borders = Attr(t, "w:val") != "TableNormal";
        else if (!tables.empty() && n == "tblBorders") tables.back().borders = true;
        else if (!tables.empty() && n == "gridCol") tables.back().cols.push_back(atoi(Attr(t, "w:w").c_str()));
        else if (!tables.empty() && n == "tr") tables.back().rows.emplace_back();
        else if (!tables.empty() && n == "tc" && !tables.back().rows.empty()) tables.back().rows.back().emplace_back();
        else if (!tables.empty() && (n == "gridSpan" || n == "shd") && !tables.back().rows.empty() && !tables.back().rows.back().empty()) {
            RCell& c = tables.back().rows.back().back();
            if (n == "gridSpan") c.span = std::max(1, std::min(63, atoi(Attr(t, "w:val").c_str())));
            else { const int v = HexRgb(Attr(t, "w:fill")); if (v != RStyle::NOVAL) c.shade = v; }
        }
        else if (n == "pgSz") { const int v = atoi(Attr(t, "w:w").c_str()); if (v > 3000) pw = v; }
        else if (n == "pgMar") ml = atoi(Attr(t, "w:left").c_str());
    }
    rtf = r.Finish();
    *pageTw = pw; *marTw = ml;
    return true;
}

/* ---------- OpenDocument text ---------- */

static int Twips(const std::string& v) /* "2.5cm" -> twips; NOVAL if empty / percent */
{
    if (v.empty() || v.back() == '%') return RStyle::NOVAL;
    char* end = nullptr;
    const double d = strtod(v.c_str(), &end);
    const std::string u = end;
    return (int)(d * (u == "cm" ? 567.0 : u == "mm" ? 56.7 : u == "in" ? 1440.0 : u == "pt" ? 20.0 : 15.0));
}

struct OStyle { std::string parent; RStyle st; int colW = 0, listNum = 0; };

static void OdfProp(const Tok& t, OStyle& o)
{
    RStyle& s = o.st;
    std::string v;
    const bool legacy = t.name == "properties"; /* OpenOffice.org 1.x */
    if (t.name == "text-properties" || legacy) {
        if (!(v = Attr(t, "fo:font-weight")).empty()) s.b = v == "bold" || atoi(v.c_str()) >= 600;
        if (!(v = Attr(t, "fo:font-style")).empty()) s.i = v != "normal";
        if (!(v = Attr(t, "style:text-underline-style")).empty()) s.u = v != "none";
        if (!(v = Attr(t, "style:text-line-through-style")).empty()) s.s = v != "none";
        if (!(v = Attr(t, "style:text-position")).empty()) s.vert = v.find("super") == 0 ? 1 : v.find("sub") == 0 ? 2 : 0;
        v = Attr(t, "fo:font-size");
        if (!v.empty() && v.back() != '%') s.size = Twips(v) / 10;
        if (!(v = Attr(t, "fo:color")).empty()) s.color = HexRgb(v);
        if (!(v = Attr(t, "fo:background-color")).empty()) s.high = HexRgb(v);
        v = Attr(t, "style:font-name");
        if (v.empty()) v = Attr(t, "fo:font-family");
        if (!v.empty()) {
            if (v[0] == '\'') v = v.substr(1, v.size() - 2);
            s.font = Wide(v);
        }
    }
    if (t.name == "paragraph-properties" || legacy) {
        if (!(v = Attr(t, "fo:text-align")).empty())
            s.jc = v == "center" ? 1 : v == "end" || v == "right" ? 2 : v == "justify" ? 3 : 0;
        s.li = Twips(Attr(t, "fo:margin-left"));
        s.ri = Twips(Attr(t, "fo:margin-right"));
        s.sb = Twips(Attr(t, "fo:margin-top"));
        s.sa = Twips(Attr(t, "fo:margin-bottom"));
        s.fi = Twips(Attr(t, "fo:text-indent"));
        v = Attr(t, "fo:line-height");
        if (!v.empty() && v != "normal") {
            if (v.back() == '%') {
                const int pct = atoi(v.c_str());
                if (pct > 0 && pct <= 1000) { s.line = 240 * pct / 100; s.lineMult = 1; }
            } else {
                const int tw = Twips(v);
                if (tw > 0 && tw != RStyle::NOVAL) { s.line = -tw; s.lineMult = 0; }
            }
        }
        if (!(v = Attr(t, "fo:background-color")).empty()) s.shade = HexRgb(v);
        if (Attr(t, "fo:break-before") == "page") s.brk = 1;
    }
    if (t.name == "table-column-properties" || legacy) {
        const int w = Twips(Attr(t, "style:column-width"));
        if (w != RStyle::NOVAL) o.colW = w;
    }
}

static bool OdtRtf(const std::string& styleDoc, const std::string& doc, Zip* z, std::string& rtf, int* pageTw, int* marTw, bool slides = true)
{
    std::map<std::string, OStyle> styles;
    OStyle defs;
    int pw = 11906, ml = 1134;
    for (const std::string* src : { &styleDoc, &doc }) {
        Xml x(*src); Tok t; OStyle* cur = nullptr;
        while (x.Next(t)) {
            if (!t.tag) continue;
            const std::string& n = t.name;
            if (n == "body" && !t.close) break;
            if (n == "style" || n == "default-style" || n == "list-style") {
                cur = nullptr;
                if (t.close) continue;
                if (n == "default-style") { if (Attr(t, "style:family") == "paragraph") cur = &defs; }
                else {
                    cur = &styles[Attr(t, "style:name")];
                    cur->parent = Attr(t, "style:parent-style-name");
                }
                if (t.empty) cur = nullptr;
            } else if (cur && !t.close) {
                if (n == "list-level-style-number" && Attr(t, "text:level") == "1") cur->listNum = 1;
                else OdfProp(t, *cur);
            } else if (n == "page-layout-properties" && !t.close) {
                const int w = Twips(Attr(t, "fo:page-width")), m = Twips(Attr(t, "fo:margin-left"));
                if (w > 3000) pw = w;
                if (m != RStyle::NOVAL) ml = m;
            }
        }
    }
    auto resolve = [&](const std::string& id, RStyle& out) {
        std::vector<const RStyle*> chain;
        std::string k = id;
        for (int d = 0; d < 12 && !k.empty(); ++d) {
            auto it = styles.find(k);
            if (it == styles.end()) break;
            chain.push_back(&it->second.st);
            k = it->second.parent;
        }
        for (size_t i = chain.size(); i-- > 0;) out.Over(*chain[i]);
    };

    if (defs.st.size <= 0) defs.st.size = 24;
    if (defs.st.font.empty()) defs.st.font = L"Liberation Serif";
    /* presentations (ODP): one separator per draw:page, like the PPTX view.
       The count needs a full pass over content.xml before the first header —
       text documents never carry draw:page, so they skip the pass entirely. */
    int pagesTotal = 0, pageIdx = 0;
    if (slides) {
        Xml c(doc); Tok ct;
        while (c.Next(ct))
            if (ct.tag && !ct.close && ct.name == "page") ++pagesTotal;
    }
    RtfOut r(L"Times New Roman");
    std::vector<RStyle> spans;
    std::vector<RTable> tables;
    std::vector<int> listNums;
    int counters[10] = {}, skip = 0, frameW = 0, frameH = 0, paras = 0;
    std::string frameStyle; /* presentation style of the open frame */
    std::wstring marker;    /* slide bullet waiting for the size of its text */
    size_t slideAt = 0, titleAt = 0;
    char frameCls = 0; /* presentation:class: 'T' title, 'S' subtitle */
    bool inBody = false, inPara = false, bullet = false;
    size_t paraAt = 0;
    std::vector<std::vector<RStyle>> outer; /* paragraphs around a nested one */
    std::wstring notes, cite;
    bool inNote = false, inCite = false;
    Xml x(doc); Tok t;
    while (x.Next(t) && r.body.size() < (24u << 20) && paras < 6000) {
        if (!t.tag) {
            if (inNote) {
                if (!skip && notes.size() < 65536) Decode(notes, t.s, t.n);
                continue;
            }
            if (inPara && !skip && !spans.empty()) {
                std::wstring w;
                Decode(w, t.s, t.n);
                if (inCite) {
                    cite = w;
                    RStyle up = spans.back();
                    up.vert = 1;
                    r.Run(up, w);
                    continue;
                }
                if (!marker.empty() && !w.empty()) { r.Run(spans.back(), marker); marker.clear(); }
                r.Run(spans.back(), w);
            }
            continue;
        }
        const std::string& n = t.name;
        const bool open = !t.close;
        if (n == "body") inBody = open;
        if (!inBody) continue;
        if (n == "annotation" || n == "tracked-changes" || n == "binary-data") {
            if (!t.empty) skip += open ? 1 : -1;
            continue;
        }
        if (skip) continue;
        if (n == "note-citation") { inCite = open && !t.empty; continue; }
        if (n == "note-body" && !t.empty) {
            inNote = open;
            if (open && notes.size() < 65536) { notes += L"\n[" + cite + L"] "; cite.clear(); }
            continue;
        }
        if (inNote) continue;
        if (n == "page" && open && pagesTotal > 1) {
            /* slide header: "n / total" over a rule, same look as the PPTX view */
            ++pageIdx;
            r.body += "\\pard\\sb240\\sa120\\brdrb\\brdrs\\brdrw10\\fs18 ";
            RtfDec(r.body, pageIdx);
            r.body += " / ";
            RtfDec(r.body, pagesTotal);
            r.body += "\\par\n";
        }
        if (n == "page" && open) slideAt = r.body.size();
        if (n == "p" || n == "h") {
            if (open && inPara) { /* text box anchored inside a paragraph */
                if (t.empty) continue;
                r.body += "\\par\n";
                if (!tables.empty()) {
                    auto& rows = tables.back().rows;
                    if (!rows.empty() && !rows.back().empty()) rows.back().back().rtf += r.body.substr(paraAt);
                    r.body.resize(paraAt);
                }
                outer.push_back(spans);
                inPara = false;
            }
            if (open) {
                RStyle p = defs.st;
                if (n == "h") {
                    const int lv = std::max(1, atoi(Attr(t, "text:outline-level").c_str()));
                    p.b = 1; p.size = lv == 1 ? 36 : lv == 2 ? 32 : 28; p.sb = 240; p.sa = 120;
                }
                if (frameCls == 'T' && p.size <= 28) { p.size = 72; p.b = 1; }
                else if (frameCls == 'S' && p.size <= 24) { p.size = 44; p.i = 1; }
                /* slide text takes size and colour from the frame's
                   presentation style; list depth selects outline1..9 */
                if (!frameStyle.empty()) {
                    std::string fs = frameStyle;
                    const auto st = styles.find(fs);
                    if (st != styles.end() && listNums.size() > 1) {
                        const std::string& par = st->second.parent;
                        const size_t at = par.rfind("outline");
                        if (at != std::string::npos) {
                            resolve(fs, p);
                            char lvl[8];
                            snprintf(lvl, sizeof(lvl), "%zu",
                                     std::min<size_t>(listNums.size(), 9));
                            fs = par.substr(0, at + 7) + lvl;
                        }
                    }
                    resolve(fs, p);
                }
                resolve(Attr(t, "text:style-name"), p);
                if (!listNums.empty()) {
                    const int lv = (int)std::min<size_t>(listNums.size(), 9);
                    p.li = 360 * lv; p.fi = -360;
                }
                if (p.brk == 1) r.body += "\\pard\\par\n";
                paraAt = r.body.size();
                r.Para(p);
                if (!tables.empty()) r.body += "\\intbl ";
                /* a bare <text:list-item> outside any <text:list> must not
                   read the empty list stack (fuzzer-found OOB read) */
                if (bullet && !listNums.empty()) {
                    const int lv = (int)std::min<size_t>(listNums.size(), 9);
                    marker = listNums.back() ? std::to_wstring(++counters[lv]) + L".\t" : std::wstring(L"\x2022\t");
                    if (frameStyle.empty()) { r.Run(p, marker); marker.clear(); }
                    bullet = false;
                }
                spans.assign(1, p);
                inPara = !t.empty;
                if (t.empty) r.Run(p, L" ");
            }
            if (!open || t.empty) {
                inPara = false;
                marker.clear(); /* an empty slide paragraph shows no bullet */
                r.body += "\\par\n";
                ++paras;
                if (!tables.empty()) {
                    auto& rows = tables.back().rows;
                    if (!rows.empty() && !rows.back().empty()) rows.back().back().rtf += r.body.substr(paraAt);
                    r.body.resize(paraAt);
                }
                if (!open && !outer.empty()) { /* resume the anchoring paragraph */
                    spans = std::move(outer.back());
                    outer.pop_back();
                    paraAt = r.body.size();
                    r.Para(spans.front());
                    if (!tables.empty()) r.body += "\\intbl ";
                    inPara = true;
                }
            }
        }
        else if (n == "span" || n == "a") {
            if (open && !t.empty && !spans.empty()) {
                RStyle s = spans.back();
                if (n == "a") { s.u = 1; s.color = 0x0563C1; }
                resolve(Attr(t, "text:style-name"), s);
                spans.push_back(s);
            } else if (!open && spans.size() > 1) spans.pop_back();
        }
        else if (!open) {
            if (n == "frame") {
                /* the title goes first, wherever it sits in the z-order */
                if (frameCls == 'T' && tables.empty() && titleAt > slideAt && titleAt < r.body.size())
                    std::rotate(r.body.begin() + slideAt, r.body.begin() + titleAt, r.body.end());
                frameCls = 0; frameStyle.clear();
            }
            else if (n == "list" && !listNums.empty()) listNums.pop_back();
            else if (n == "table" && !tables.empty()) {
                RTable done = tables.back();
                tables.pop_back();
                if (tables.empty()) RtfTable(r, done);
            }
        }
        else if (inPara && n == "s" && !spans.empty())
            r.Run(spans.back(), std::wstring(std::max(1, std::min(200, atoi(Attr(t, "text:c").c_str()))), L' '));
        else if (inPara && n == "tab") r.body += "\\tab ";
        else if (inPara && n == "line-break") r.body += "\\line ";
        else if (n == "list" && !t.empty) {
            int num = listNums.empty() ? 0 : listNums.back();
            auto it = styles.find(Attr(t, "text:style-name"));
            if (it != styles.end()) num = it->second.listNum;
            if (listNums.empty() && Attr(t, "text:continue-numbering") != "true") memset(counters, 0, sizeof(counters));
            listNums.push_back(num);
        }
        else if (n == "list-item") bullet = true;
        else if (n == "frame") {
            frameW = Twips(Attr(t, "svg:width")); frameH = Twips(Attr(t, "svg:height"));
            /* presentation frames: title/subtitle placeholders look like the
               slide does in Impress/PowerPoint instead of body size */
            const std::string pc = Attr(t, "presentation:class");
            frameCls = pc == "title" || pc == "ctrTitle" ? 'T' : pc == "subtitle" ? 'S' : 0;
            frameStyle = Attr(t, "presentation:style-name");
            titleAt = r.body.size();
            if (t.empty) { frameCls = 0; frameStyle.clear(); }
        }
        else if (n == "image" && z) {
            const std::string href = Attr(t, "xlink:href");
            if (!href.empty()) {
                const bool loose = !inPara;
                if (loose) r.Para(defs.st);
                r.Picture(z->Part(href.c_str(), 6u << 20), frameW, frameH);
                if (loose) r.body += "\\par\n";
            }
        }
        else if (n == "table" && !t.empty) tables.push_back(RTable());
        else if (!tables.empty() && n == "table-column") {
            auto it = styles.find(Attr(t, "table:style-name"));
            const int w = it != styles.end() ? it->second.colW : 0;
            const int rep = std::max(1, std::min(63, atoi(Attr(t, "table:number-columns-repeated").c_str())));
            for (int k = 0; k < rep && tables.back().cols.size() < 63; ++k) tables.back().cols.push_back(w);
        }
        else if (!tables.empty() && n == "table-row") tables.back().rows.emplace_back();
        else if (!tables.empty() && n == "table-cell" && !tables.back().rows.empty()) {
            RCell c;
            c.span = std::max(1, std::min(63, atoi(Attr(t, "table:number-columns-spanned").c_str())));
            tables.back().rows.back().push_back(c);
        }
    }
    if (!notes.empty()) {
        RStyle p = defs.st;
        p.size = 18;
        size_t at = 1; /* notes starts with a newline */
        r.body += "\\pard\\sb240\\brdrt\\brdrs\\brdrw10\\par\n";
        while (at < notes.size()) {
            size_t end = notes.find(L'\n', at);
            if (end == std::wstring::npos) end = notes.size();
            r.Para(p);
            r.Run(p, notes.substr(at, end - at));
            r.body += "\\par\n";
            at = end + 1;
        }
    }
    rtf = r.Finish();
    *pageTw = pw; *marTw = ml;
    return true;
}

/* ---------- FictionBook (fb2) ---------- */

static bool Fb2Rtf(const std::string& d, std::string& rtf)
{
    RtfOut r(L"Georgia");
    Xml x(d); Tok t;
    RStyle base; base.size = 23;
    int title = 0, bold = 0, ital = 0, skip = 0;
    bool inP = false;
    while (x.Next(t) && r.body.size() < (4u << 20)) {
        if (!t.tag) {
            if (inP && !skip) {
                std::wstring w; Decode(w, t.s, t.n);
                RStyle s = base;
                s.b = title || bold; s.i = ital > 0; if (title) s.size = 32;
                r.Run(s, w);
            }
            continue;
        }
        const std::string& n = t.name;
        const int d1 = t.empty ? 0 : t.close ? -1 : 1;
        if (n == "binary" || n == "description") skip += d1;
        else if (n == "title") title += d1;
        else if (n == "strong") bold += d1;
        else if (n == "emphasis") ital += d1;
        else if (!skip && (n == "p" || n == "v")) {
            if (d1 > 0) {
                RStyle p; p.jc = title ? 1 : 3; p.sa = 120; if (!title) p.fi = 360;
                r.Para(p); inP = true;
            } else { if (inP) r.body += "\\par\n"; inP = false; }
        } else if (!skip && n == "empty-line") r.body += "\\par\n";
    }
    rtf = r.Finish();
    return true;
}

/* ---------- Markdown ---------- */

static void MdInline(RtfOut& r, RStyle st, const std::wstring& s)
{
    std::wstring run;
    auto flush = [&]() { r.Run(st, run); run.clear(); };
    bool code = false;
    for (size_t i = 0; i < s.size(); ++i) {
        const wchar_t c = s[i];
        if (c == L'`') {
            flush(); code = !code;
            st.font = code ? L"Consolas" : L"";
            st.high = code ? 0xEFF1F3 : RStyle::NOVAL;
        } else if (code) run += c;
        else if (c == L'\\' && i + 1 < s.size() && wcschr(L"\\`*_[]#", s[i + 1])) run += s[++i];
        else if ((c == L'*' || c == L'_') && i + 1 < s.size() && s[i + 1] == c) { flush(); st.b = st.b == 1 ? 0 : 1; ++i; }
        else if (c == L'*') { flush(); st.i = st.i == 1 ? 0 : 1; }
        else if (c == L'~' && i + 1 < s.size() && s[i + 1] == L'~') { flush(); st.s = st.s == 1 ? 0 : 1; ++i; }
        else if (c == L'!' && i + 1 < s.size() && s[i + 1] == L'[') {
            /* ![alt](url) — show alt text in italics, no network fetch */
            const size_t close = s.find(L"](", i + 2);
            const size_t end = close == std::wstring::npos ? close : s.find(L')', close);
            if (end == std::wstring::npos) { run += c; continue; }
            flush();
            RStyle im = st; im.i = 1; im.color = 0x59636E;
            r.Run(im, s.substr(i + 2, close - (i + 2)));
            i = end;
        } else if (c == L'[') { /* [text](url) -> underlined text */
            const size_t close = s.find(L"](", i), end = close == std::wstring::npos ? close : s.find(L')', close);
            if (end == std::wstring::npos) { run += c; continue; }
            flush();
            RStyle l = st; l.u = 1; l.color = 0x0969DA;
            r.Run(l, s.substr(i + 1, close - i - 1));
            i = end;
        } else run += c;
    }
    flush();
}

static bool MarkdownRtf(const std::string& d, std::string& rtf)
{
    RtfOut r(L"Segoe UI");
    std::wstring all;
    for (size_t at = d.compare(0, 3, "\xEF\xBB\xBF") ? 0 : 3; at < d.size();) { /* raw UTF-8: no XML entities */
        u32 c = (u8)d[at++];
        if (c >= 0xC0) {
            const int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : 1;
            c &= 0x3F >> more;
            for (int k = 0; k < more && at < d.size(); ++k) c = c << 6 | ((u8)d[at++] & 0x3F);
        }
        if (c == '\n') all += L'\n';
        else if (c == '\t') all += L'\t';
        else if (c >= 32) Put(all, c);
    }
    RStyle base; base.size = 21;
    RTable table;
    bool fence = false;
    std::wstring pending; /* soft-wrapped paragraph */
    auto para = [&](const RStyle& p, const RStyle& c, const std::wstring& label, const std::wstring& text) {
        r.Para(p);
        if (!label.empty()) r.Run(c, label);
        MdInline(r, c, text);
        r.body += "\\par\n";
    };
    auto flush = [&]() {
        if (!table.rows.empty()) { RtfTable(r, table); table.rows.clear(); r.body += "\\pard\\fs14\\par\n"; }
        if (pending.empty()) return;
        RStyle p; p.sa = 160;
        para(p, base, L"", pending);
        pending.clear();
    };
    for (size_t at = 0; at < all.size() && r.body.size() < (4u << 20);) {
        size_t nl = all.find(L'\n', at);
        if (nl == std::wstring::npos) nl = all.size();
        const std::wstring line = all.substr(at, nl - at);
        at = nl + 1;
        size_t ind = 0;
        while (ind < line.size() && (line[ind] == L' ' || line[ind] == L'\t')) ++ind;
        std::wstring s = line.substr(ind);
        if (s.compare(0, 3, L"```") == 0 || s.compare(0, 3, L"~~~") == 0) { flush(); fence = !fence; continue; }
        if (fence) {
            RStyle p; p.li = 240; p.shade = 0xF6F8FA;
            RStyle c = base; c.font = L"Consolas"; c.size = 19;
            r.Para(p); r.Run(c, line.empty() ? std::wstring(L" ") : line); r.body += "\\par\n";
            continue;
        }
        if (s.empty()) { flush(); continue; }
        size_t h = 0;
        while (h < s.size() && s[h] == L'#') ++h;
        size_t d0 = 0;
        while (d0 < s.size() && s[d0] >= L'0' && s[d0] <= L'9') ++d0;
        if (h && h <= 6 && h < s.size() && s[h] == L' ') {
            flush();
            RStyle p; p.sb = 240; p.sa = 120;
            RStyle c = base; c.b = 1; c.size = h == 1 ? 40 : h == 2 ? 32 : h == 3 ? 27 : 22;
            para(p, c, L"", s.substr(h + 1));
        } else if (s == L"---" || s == L"***" || s == L"___") {
            flush();
            RStyle p; p.jc = 1; RStyle c = base; c.color = 0xB0B0B0;
            para(p, c, L"", std::wstring(30, (wchar_t)0x2500));
        } else if (s.size() > 1 && (s[0] == L'-' || s[0] == L'*' || s[0] == L'+') && s[1] == L' ') {
            flush();
            RStyle p; p.li = 360 + (int)ind * 180; p.fi = -270;
            std::wstring text = s.substr(2), mark = L"\x2022\t";
            if (text.compare(0, 4, L"[ ] ") == 0) { mark = L"\x2610\t"; text.erase(0, 4); }
            else if (text.compare(0, 4, L"[x] ") == 0) { mark = L"\x2611\t"; text.erase(0, 4); }
            para(p, base, mark, text);
        } else if (d0 && d0 + 1 < s.size() && s[d0] == L'.' && s[d0 + 1] == L' ') {
            flush();
            RStyle p; p.li = 360 + (int)ind * 180; p.fi = -360;
            para(p, base, s.substr(0, d0 + 1) + L"\t", s.substr(d0 + 2));
        } else if (s[0] == L'>') {
            flush();
            RStyle p; p.li = 360; p.sa = 80;
            RStyle c = base; c.color = 0x59636E;
            para(p, c, L"", s.substr(s.size() > 1 && s[1] == L' ' ? 2 : 1));
        } else if (s[0] == L'|') {
            if (!pending.empty()) flush();
            if (s.find_first_not_of(L"|-: ") == std::wstring::npos) continue;
            table.rows.emplace_back();
            for (size_t from = 1; from < s.size();) {
                size_t bar = s.find(L'|', from);
                if (bar == std::wstring::npos) bar = s.size();
                RCell cell;
                std::string keep; keep.swap(r.body);
                RStyle p; r.Para(p); r.body += "\\intbl ";
                RStyle c = base; if (table.rows.size() == 1) c.b = 1;
                MdInline(r, c, s.substr(from, bar - from));
                cell.rtf = r.body; r.body.swap(keep);
                if (table.rows.back().size() < 63) table.rows.back().push_back(cell);
                from = bar + 1;
            }
        } else {
            if (!table.rows.empty()) flush();
            if (!pending.empty()) pending += L' ';
            pending += s;
        }
    }
    flush();
    rtf = r.Finish();
    return true;
}

/* RTF goes to RichEdit untouched, except embedded OLE objects: their groups
   become unknown ignorable destinations (never instantiated from a preview). */
static void RtfNeutralize(std::string& s, int* pageTw, int* marTw)
{
    for (size_t at = 0; (at = s.find("\\obj", at)) != std::string::npos; at += 4) {
        size_t n = 0;
        while (n < at && s[at - 1 - n] == '\\') ++n;
        if (!(n & 1)) s.replace(at, 4, "\\*\\z");
    }
    size_t p = s.find("\\paperw");
    if (p != std::string::npos) { const int v = atoi(s.c_str() + p + 7); if (v > 3000) *pageTw = v; }
    p = s.find("\\margl");
    if (p != std::string::npos) *marTw = atoi(s.c_str() + p + 6);
}
