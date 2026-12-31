/* PPTX -> RTF: every slide with its text, tables, pictures, theme colors,
   fonts and spacing, SmartArt text and cached chart data.
   Included by 4PeekOoxml.cpp (uses its Zip and Xml readers).
   List markers only when the paragraph has a bullet/number property
   (plain left-aligned body text stays unmarked). Notes slides append
   after the body when present. */

/* ---------- theme colors + fonts (ppt/theme/theme1.xml) ---------- */

struct PptTheme {
    std::map<std::string, unsigned> clr; /* dk1 lt1 dk2 lt2 accent1..6 hlink folHlink -> 0xRRGGBB */
    std::string major, minor;            /* major/minor latin typefaces */
};

static void RgbToHsl(unsigned v, double& h, double& s, double& l)
{
    const double r = (v >> 16 & 255) / 255.0, g = (v >> 8 & 255) / 255.0, b = (v & 255) / 255.0;
    const double mx = std::max(r, std::max(g, b)), mn = std::min(r, std::min(g, b));
    l = (mx + mn) / 2;
    if (mx <= mn) { s = 0; h = 0; return; }
    const double d = mx - mn;
    s = l > 0.5 ? d / (2 - mx - mn) : d / (mx + mn);
    if (mx == r) h = (g - b) / d + (g < b ? 6 : 0);
    else if (mx == g) h = (b - r) / d + 2;
    else h = (r - g) / d + 4;
    h *= 60;
}

static unsigned HslToRgb(double h, double s, double l)
{
    h = fmod(h, 360);
    if (h < 0) h += 360;
    auto chan = [](double v) { return (unsigned)(v * 255 + 0.5) & 255; };
    if (s <= 0) { const unsigned v = chan(l); return v << 16 | v << 8 | v; }
    const double q = l < 0.5 ? l * (1 + s) : l + s - l * s;
    const double p = 2 * l - q;
    auto f = [&](double t) {
        if (t < 0) t += 1;
        if (t > 1) t -= 1;
        if (t < 1.0 / 6) return p + (q - p) * 6 * t;
        if (t < 0.5) return q;
        if (t < 2.0 / 3) return p + (q - p) * (2.0 / 3 - t) * 6;
        return p;
    };
    return chan(f(h / 360 + 1.0 / 3)) << 16 | chan(f(h / 360)) << 8 | chan(f(h / 360 - 1.0 / 3));
}

/* ECMA-376 color transforms seen in run properties: shade/tint on the RGB
   channels, lumMod/lumOff on the HSL luminance. Unset values are 0. */
static unsigned ApplyClrMods(unsigned v, double lumMod, double lumOff, double shade, double tint)
{
    if (shade > 0 && shade < 1)
        v = ((unsigned)((v >> 16 & 255) * shade) << 16)
          | ((unsigned)((v >> 8 & 255) * shade) << 8)
          |  (unsigned)((v & 255) * shade);
    if (tint > 0 && tint < 1) {
        auto mix = [&](unsigned c) { return (unsigned)(c + (255 - c) * tint); };
        v = (mix(v >> 16 & 255) << 16) | (mix(v >> 8 & 255) << 8) | mix(v & 255);
    }
    if ((lumMod > 0 && lumMod != 1) || lumOff > 0) {
        double h, s, l;
        RgbToHsl(v, h, s, l);
        l = std::clamp(l * (lumMod > 0 ? lumMod : 1) + lumOff, 0.0, 1.0);
        v = HslToRgb(h, s, l);
    }
    return v;
}

static bool ThemeColor(const PptTheme& th, const std::string& name, unsigned& v)
{
    std::string k = name;
    if (k == "tx1") k = "dk1"; else if (k == "bg1") k = "lt1";
    else if (k == "tx2") k = "dk2"; else if (k == "bg2") k = "lt2";
    const auto it = th.clr.find(k);
    if (it == th.clr.end()) return false;
    v = it->second;
    return true;
}

static void LoadTheme(PptTheme& th, Zip& z)
{
    const std::string s = z.Part("ppt/theme/theme1.xml", 2u << 20);
    if (s.empty()) return;
    static const char* slots[] = { "dk1", "lt1", "dk2", "lt2", "accent1", "accent2",
        "accent3", "accent4", "accent5", "accent6", "hlink", "folHlink" };
    Xml w(s); Tok t;
    std::string slot;      /* clrScheme member being read */
    int font = 0;          /* 1 = majorFont, 2 = minorFont */
    while (w.Next(t)) {
        if (!t.tag) continue;
        if (t.close) {
            if (t.name == "clrScheme" || t.name == "majorFont" || t.name == "minorFont") {
                slot.clear();
                if (t.name != "clrScheme") font = 0;
            } else if (!slot.empty() && t.name == slot) slot.clear();
            continue;
        }
        if (t.name == "clrScheme") continue;
        if (t.name == "majorFont") { font = 1; slot.clear(); continue; }
        if (t.name == "minorFont") { font = 2; slot.clear(); continue; }
        bool isSlot = false;
        for (const char* sl : slots) if (t.name == sl) { isSlot = true; break; }
        if (isSlot && !t.empty) { slot = t.name; continue; }
        if (t.name == "latin" && font) {
            const std::string tf = Attr(t, "typeface");
            if (font == 1) th.major = tf; else th.minor = tf;
            continue;
        }
        if (!slot.empty()) {
            std::string v = Attr(t, "val");
            if (t.name == "sysClr") {
                const std::string last = Attr(t, "lastClr");
                if (last.size() >= 6) v = last;
                else if (v == "window") v = "FFFFFF";
                else v = "000000";
            }
            if (t.name == "srgbClr" || t.name == "sysClr") {
                if (v.size() >= 6) th.clr[slot] = (unsigned)strtoul(v.c_str(), nullptr, 16);
                if (t.empty) slot.clear(); /* self-closing: member done */
            }
        }
    }
}

/* register a typeface in the RTF font table; returns the RTF \f index */
static int RegFont(OfficeRtf& r, const PptTheme& th, std::string tf)
{
    if (tf == "+mj-lt") tf = th.major;
    else if (tf == "+mn-lt") tf = th.minor;
    if (tf.empty() || tf[0] == '+') return 0; /* unresolved theme slot */
    std::wstring w;
    Decode(w, tf.data(), tf.size());
    for (size_t i = 0; i < r.fonts.size(); ++i)
        if (r.fonts[i] == w) return (int)i + 1;
    if (r.fonts.size() >= 40) return 0;
    r.fonts.push_back(w);
    return (int)r.fonts.size();
}

/* append XML text, dropping leading/control whitespace */
static void AppendText(std::wstring& cur, const char* s, size_t n)
{
    std::wstring w;
    Decode(w, s, n);
    for (wchar_t ch : w)
        if (ch > L' ' || (!cur.empty() && ch == L' ')) cur += ch;
}

/* next Target="..." whose value contains "needle"; advances pos */
static bool RelTarget(const std::string& rl, size_t& pos, const char* needle, std::string& out)
{
    const size_t nl = strlen(needle);
    for (;;) {
        const size_t t0 = rl.find(needle, pos);
        if (t0 == std::string::npos) return false;
        pos = t0 + nl;
        const size_t tg = rl.rfind("Target=\"", t0);
        if (tg == std::string::npos || t0 < tg || t0 - tg >= 160) continue;
        const size_t a = tg + 8, b = rl.find('"', a);
        if (b == std::string::npos || b <= a) continue;
        out = rl.substr(a, b - a);
        return true;
    }
}

/* buAutoNum numerals: 0 decimal, 1 alphaLc, 2 alphaUc, 3 romanLc, 4 romanUc */
static std::wstring BuNumeral(int v, int kind)
{
    if (kind == 1 || kind == 2) {
        std::wstring s;
        int x = v;
        do { --x; s.insert(s.begin(), wchar_t((kind == 2 ? L'A' : L'a') + x % 26)); x /= 26; } while (x > 0);
        return s;
    }
    if (kind == 3 || kind == 4) {
        static const int vals[] = { 1000, 900, 500, 400, 100, 90, 50, 40, 10, 9, 5, 4, 1 };
        static const WCHAR* syms[] = { L"M", L"CM", L"D", L"CD", L"C", L"XC", L"L", L"XL",
                                       L"X", L"IX", L"V", L"IV", L"I" };
        std::wstring s;
        int x = std::max(1, v);
        for (int i = 0; i < 13; ++i)
            while (x >= vals[i]) { s += syms[i]; x -= vals[i]; }
        if (kind == 3)
            for (wchar_t& c : s) c = (WCHAR)(c - L'A' + L'a');
        return s;
    }
    return std::to_wstring(v);
}

/* "../diagrams/data1.xml" -> "ppt/diagrams/data1.xml"; slide-relative otherwise */
static std::string RelPartPath(const std::string& tgt, const std::string& slideDir)
{
    std::string np = tgt;
    if (np.compare(0, 3, "../") == 0) np = "ppt/" + np.substr(3);
    else if (!np.empty() && np[0] == '/') np.erase(0, 1);
    else np = slideDir + np;
    return np;
}

/* Text defaults inherited from the slide's layout and master: decks leave
   sizes, colours, alignment and bullets to them far more often than not. */
struct PptLvl {
    long sz = 0;                    /* 1/100 pt */
    signed char b = -1, i = -1;     /* -1 = not said */
    signed char bu = -1;            /* -1 = not said, 0 none, 1 character, 2 number */
    char algn = 0;
    wchar_t ch = 0;                 /* bullet character */
    int color = 0;                  /* BGR, 0 = not said */
    void Fill(const PptLvl& o)      /* the nearer definition wins */
    {
        if (!sz) sz = o.sz;
        if (b < 0) b = o.b;
        if (i < 0) i = o.i;
        if (bu < 0) { bu = o.bu; ch = o.ch; }
        if (!algn) algn = o.algn;
        if (!color) color = o.color;
    }
};

struct PhInh {
    PptLvl lv[9];
    long x = -1, y = -1;            /* position in EMU, for the reading order */
    void Fill(const PhInh& o)
    {
        for (int k = 0; k < 9; ++k) lv[k].Fill(o.lv[k]);
        if (y < 0) { x = o.x; y = o.y; }
    }
};

/* inherited size in hundredths of a point -> RTF half-points */
static long MaxInhFs(long inhSz)
{
    return std::max(16L, std::min(inhSz / 50, 96L));
}

static char PptAlign(const std::string& a)
{
    return a == "ctr" ? 'c' : a == "r" ? 'r' : a == "just" ? 'j' : a == "l" ? 'l' : 0;
}

/* placeholders of a layout or master, plus the master's title and body styles
   ("*title", "*body"). Call with the layout first: it takes precedence. */
static void PptxCapturePh(const std::string& xml, const PptTheme& th, std::map<std::string, PhInh>& out)
{
    Xml x(xml); Tok t;
    std::string key;
    PhInh cur;
    bool inRun = false;
    int lvl = 0;
    auto store = [&]() {
        if (!key.empty()) out[key].Fill(cur);
        key.clear(); cur = PhInh(); lvl = 0;
    };
    while (x.Next(t)) {
        if (!t.tag) continue;
        const std::string& n = t.name;
        if (t.close) {
            if (n == "rPr" || n == "defRPr") inRun = false;
            else if (n == "sp" || n == "titleStyle" || n == "bodyStyle") store();
            continue;
        }
        PptLvl& L = cur.lv[lvl];
        if (n == "sp") store();
        else if (n == "titleStyle") { store(); key = "*title"; }
        else if (n == "bodyStyle") { store(); key = "*body"; }
        else if (n == "ph") {
            key = Attr(t, "type");
            if (key.empty()) key = "idx" + Attr(t, "idx");
        } else if (n == "off" && cur.y < 0) {
            cur.x = atol(Attr(t, "x").c_str());
            cur.y = atol(Attr(t, "y").c_str());
        } else if (n.size() == 7 && !n.compare(0, 3, "lvl") && !n.compare(4, 3, "pPr")) {
            lvl = std::max(0, std::min(8, n[3] - '1'));
            if (!cur.lv[lvl].algn) cur.lv[lvl].algn = PptAlign(Attr(t, "algn"));
        } else if (n == "pPr") {
            lvl = std::max(0, std::min(8, atoi(Attr(t, "lvl").c_str())));
            if (!cur.lv[lvl].algn) cur.lv[lvl].algn = PptAlign(Attr(t, "algn"));
        } else if (n == "rPr" || n == "defRPr") {
            inRun = !t.empty;
            const std::string bold = Attr(t, "b"), ital = Attr(t, "i");
            if (!L.sz) L.sz = atol(Attr(t, "sz").c_str());
            if (L.b < 0 && !bold.empty()) L.b = bold == "1";
            if (L.i < 0 && !ital.empty()) L.i = ital == "1";
        } else if (n == "buNone" && L.bu < 0) L.bu = 0;
        else if (n == "buAutoNum" && L.bu < 0) L.bu = 2;
        else if (n == "buChar" && L.bu < 0) {
            std::wstring w;
            const std::string v = Attr(t, "char");
            Decode(w, v.data(), v.size());
            L.bu = 1;
            L.ch = w.empty() ? 0 : w[0];
        } else if (inRun && !L.color && (n == "srgbClr" || n == "schemeClr")) {
            unsigned v = 0;
            if (n == "srgbClr") v = (unsigned)strtoul(Attr(t, "val").c_str(), nullptr, 16);
            else if (!ThemeColor(th, Attr(t, "val"), v)) continue;
            if ((v & 0xFFFFFF) != 0xFFFFFF) /* the page is white */
                L.color = (int)((v >> 16 & 255) | (v & 0xFF00) | (v & 255) << 16);
        }
    }
    store();
}

static bool PptxRtf(Zip& z, std::string& rtf, int* pageTw, int* marTw, int* count, int* pics = nullptr)
{
    const std::string pres = z.Part("ppt/presentation.xml", 2u << 20);
    const std::string prel = z.Part("ppt/_rels/presentation.xml.rels", 2u << 20);
    if (pres.empty()) return false;
    /* presentation rels parsed once: one RelsTarget per sldId re-tokenized
       the same XML up to 500 times */
    const std::unordered_map<std::string, std::string> prelMap = RelsMap(prel);
    std::vector<std::string> parts;
    {
        Xml w(pres); Tok t;
        while (parts.size() < 500 && w.Next(t)) {
            if (!t.tag || t.close || t.name != "sldId") continue;
            const auto hit = prelMap.find(Attr(t, "r:id"));
            std::string p = hit != prelMap.end() ? hit->second : std::string();
            if (p.empty()) continue;
            if (p[0] == '/') p.erase(0, 1); else p = "ppt/" + p;
            parts.push_back(p);
        }
    }
    if (parts.empty()) return false;

    OfficeRtf r;
    r.picCount = pics;
    /* per-call layout/master cache: decks reuse one layout for every slide,
       so each slide paid a re-inflate + re-parse of the same parts. Local by
       design: PptxCapturePh bakes theme colors in and workers run concurrently. */
    std::map<std::string, std::map<std::string, PhInh>> inhCache;
    long slideCx = 12192000; /* EMU; pictures keep their share of the slide width */
    {
        Xml w(pres); Tok t;
        while (w.Next(t))
            if (t.tag && !t.close && t.name == "sldSz") {
                const long cx = atol(Attr(t, "cx").c_str());
                if (cx > 0) slideCx = cx;
                break;
            }
    }
    /* the page mirrors the slide size (1 twip = 635 EMU), like PowerPoint */
    *pageTw = (int)std::min(57600L, std::max(7200L, slideCx / 635));
    *marTw = 720;
    const long maxW = *pageTw - 2 * *marTw;
    PptTheme th;
    LoadTheme(th, z);

    for (size_t s = 0; s < parts.size() && !r.Full(); ++s) {
        /* Canvas-style slide frame: page break between slides so each one
           starts on a clean "lienzo" matching the deck aspect (pageTw).
           Border + light fill approximate the PowerPoint stage without a
           full shape painter (shapes still flow as RTF in reading order). */
        if (s) r.Cmd("\\page ");
        r.Cmd("\\pard\\sa80\\brdrt\\brdrs\\brdrw15\\brdrl\\brdrs\\brdrw15\\brdrr\\brdrs\\brdrw15\\brdrb\\brdrs\\brdrw15\\fs16\\cf1 ");
        r.Num("", (long)(s + 1));
        r.Cmd(" / ");
        r.Num("", (long)parts.size());
        r.Cmd("\\par\\pard\\sa120\n");
        const std::string xml = z.Part(parts[s].c_str(), 4u << 20);
        const size_t slash = parts[s].rfind('/');
        if (xml.empty() || slash == std::string::npos) continue;
        const std::string rels = z.Part((parts[s].substr(0, slash) + "/_rels" + parts[s].substr(slash) + ".rels").c_str(), 1u << 20);
        const std::unordered_map<std::string, std::string> relsMap = RelsMap(rels);
        const std::string slideDir = parts[s].substr(0, slash + 1); /* ppt/slides/ */

        /* inherited placeholder defaults: the slide's layout, then its master.
           Layout/master pairs repeat across slides — inflate + parse them
           once per layout (PptxCapturePh's Fill keeps the nearer definition,
           so layout-then-master is deterministic and cacheable). */
        std::map<std::string, PhInh> inh;
        {
            size_t rp = 0;
            std::string tgt;
            if (RelTarget(rels, rp, "slideLayouts", tgt)) {
                const std::string layPart = RelPartPath(tgt, slideDir);
                const auto ic = inhCache.find(layPart);
                if (ic != inhCache.end())
                    inh = ic->second;
                else {
                    PptxCapturePh(z.Part(layPart.c_str(), 4u << 20), th, inh);
                    const size_t ls = layPart.rfind('/');
                    if (ls != std::string::npos) {
                        const std::string lrels = z.Part(
                            (layPart.substr(0, ls) + "/_rels" + layPart.substr(ls) + ".rels").c_str(), 1u << 20);
                        size_t rp2 = 0;
                        std::string tgt2;
                        if (RelTarget(lrels, rp2, "slideMasters", tgt2))
                            PptxCapturePh(z.Part(RelPartPath(tgt2, layPart.substr(0, ls + 1)).c_str(),
                                                 4u << 20), th, inh);
                    }
                    inhCache[layPart] = inh;
                }
            }
        }

        std::vector<std::string> shown; /* one copy per slide */
        /* Resolve a relationship Target to ZIP member bytes. Generators
           disagree on relative paths (../media/, media/, /ppt/media/). */
        auto loadMedia = [&](const std::string& id) -> std::string {
            const auto hit = relsMap.find(id);
            std::string p = hit != relsMap.end() ? hit->second : std::string();
            if (p.empty()) return {};
            while (!p.empty() && (p[0] == '/' || p[0] == '\\')) p.erase(0, 1);
            for (char& c : p) if (c == '\\') c = '/';
            std::string base = parts[s].substr(0, slash + 1); /* ppt/slides/ */
            std::string rest = p, cur = base;
            while (rest.size() >= 3 && rest.compare(0, 3, "../") == 0) {
                rest = rest.substr(3);
                if (cur.size() <= 1) { cur.clear(); break; }
                size_t pos = cur.size() >= 2 ? cur.rfind('/', cur.size() - 2) : std::string::npos;
                if (pos == std::string::npos) { cur.clear(); break; }
                cur = cur.substr(0, pos + 1);
            }
            const std::string primary = cur.empty() ? rest : (cur + rest);
            const size_t slashName = p.rfind('/');
            const std::string fname = slashName == std::string::npos ? p : p.substr(slashName + 1);
            const std::string cands[] = {
                primary,
                std::string("ppt/media/") + fname,
                std::string("ppt/") + rest,
                base + p,
                p
            };
            for (const std::string& c : cands) {
                if (c.empty()) continue;
                std::string img = z.Part(c.c_str(), 12u << 20);
                if (!img.empty()) return img;
            }
            /* Linked image (r:link, TargetMode="External"): corporate decks
               reference files outside the package. Read them straight from
               disk when the target is an absolute path. */
            if (p.size() > 3
                && ((p[1] == ':' && (p[2] == '\\' || p[2] == '/'))
                    || (p[0] == '\\' && p[1] == '\\'))) {
                std::string win = p;
                for (char& c : win) if (c == '/') c = '\\';
                FILE* f = nullptr;
#ifdef _MSC_VER
                if (fopen_s(&f, win.c_str(), "rb") != 0) f = nullptr;
#else
                f = fopen(win.c_str(), "rb");
#endif
                if (f) {
                    std::string img;
                    char buf[65536];
                    size_t got;
                    while (img.size() < (12u << 20) && (got = fread(buf, 1, sizeof(buf), f)) > 0)
                        img.append(buf, got);
                    fclose(f);
                    if (img.size() > 8 && img.size() <= (12u << 20)) return img;
                }
            }
            return {};
        };
        auto emit = [&](const std::string& id, long w, long h) {
            if (std::find(shown.begin(), shown.end(), id) != shown.end()) return;
            shown.push_back(id);
            const std::string img = loadMedia(id);
            r.Cmd("\\pard\\qc ");
            if (!img.empty()
                && r.Picture((const unsigned char*)img.data(), img.size(), w, h, maxW)) {
                if (pics) ++*pics;
                r.Cmd("\\par\\n");
            } else {
                /* Do not drop the image silently: mark the gap so the slide
                   still shows that a picture was present (EMF/WMF/decoder miss). */
                r.Cmd("\\i\\fs16 [image]\\i0\\par\\n");
            }
        };
        bool inBullet = false;
        Xml x(xml); Tok t;
        bool title = false, subShape = false, inText = false, inPara = false, inRpr = false,
             inPic = false, inCell = false;
        PhInh eff;                    /* inherited by the current shape */
        int bSet = 0, iSet = 0;       /* the run says bold / italic itself */
        /* shapes are re-ordered top-down, left-right: the XML order is the
           z-order, which often puts the title last */
        struct Seg { size_t at; long x, y, phX, phY; bool title; };
        std::vector<Seg> segs;
        int group = 0;
        int lvl = 0; char algn = 'l';
        /* 0 = plain, 1 = bullet, 2 = numbered */
        int listKind = 0;
        int numAtLvl[9] = {};
        /* real bullet properties: char, colour, size and numbering style */
        std::wstring buCh;
        int buColor = 0, buSz = 0, buNumKind = 0;
        wchar_t buPre = 0, buSuf = L'.';
        long sz = 0, picW = 0, picH = 0;
        bool b = false, it = false, u = false, strike = false, caps = false, cellBold = false;
        int color = 0, font = 0;
        /* scheme color in progress + its transforms */
        bool inScheme = false;
        std::string schemeName;
        double lumMod = 0, lumOff = 0, shade = 0, tint = 0;
        /* paragraph spacing state: 0 none, 1 pPr, 2 spcBef, 3 spcAft, 4 lnSpc */
        int inPP = 0, inBuClr = 0;
        long slPct = 0, slPts = 0, spBef = 0, spAft = 0;
        /* table state: first row bold when tblPr firstRow="1" */
        int tblRow = 0;
        bool tblHdr = false;
        std::string link, run, picId, row;
        std::vector<long> grid;
        int cells = 0;
        while (!r.Full() && x.Next(t)) {
            if (!t.tag) {
                if (inText) {
                    const PptLvl& L = eff.lv[lvl];
                    std::wstring w;
                    Decode(w, t.s, t.n);
                    const long defSz = L.sz ? MaxInhFs(L.sz) : title ? 88L : 36L;
                    run += '{';
                    run += "\\fs" + std::to_string(sz ? std::max(16L, std::min(sz / 50, 96L)) : defSz);
                    if (bSet ? b : cellBold || L.b == 1 || (title && !L.sz)) run += "\\b";
                    if (iSet ? it : L.i == 1 || (subShape && !L.sz)) run += "\\i";
                    if (!color && L.color) run += "\\cf" + std::to_string(r.Color((unsigned)L.color));
                    if (color) run += "\\cf" + std::to_string(color);
                    if (font) run += "\\f" + std::to_string(font);
                    if (u || strike || caps) {
                        if (u) run += "\\ul";
                        if (strike) run += "\\strike";
                        if (caps) run += "\\caps";
                        run += ' ';
                    }
                    if (!link.empty()) { /* hyperlink run: underline + link blue */
                        run += "\\cf" + std::to_string(r.Color(0xAD4506u));
                    }
                    run += ' ';
                    for (wchar_t ch : w) OfficeRtf::Esc(run, ch);
                    run += '}';
                }
                continue;
            }
            const std::string& n = t.name;
            /* paragraph defaults of the current level */
            auto levelDefaults = [&]() {
                const PptLvl& L = eff.lv[lvl];
                algn = L.algn ? L.algn : 'l';
                listKind = L.bu > 0 ? L.bu : 0;
                buCh.assign(L.ch ? 1 : 0, L.ch);
            };
            if (!t.close) {
                if (!group && (n == "sp" || n == "pic" || n == "graphicFrame" || n == "grpSp" || n == "cxnSp"))
                    segs.push_back({ r.body.size(), 0, -1, 0, -1, false });
                if (n == "grpSp" && !t.empty) ++group;
                if (n == "off" && !segs.empty() && segs.back().y < 0) {
                    segs.back().x = atol(Attr(t, "x").c_str());
                    segs.back().y = atol(Attr(t, "y").c_str());
                }
                if (n == "sp" || n == "graphicFrame" || n == "pic") {
                    /* tables and text boxes inherit nothing from the shape before */
                    title = false; subShape = false; eff = PhInh();
                    memset(numAtLvl, 0, sizeof(numAtLvl));
                }
                else if (n == "ph") {
                    const std::string ty = Attr(t, "type");
                    title = ty == "title" || ty == "ctrTitle";
                    subShape = ty == "subTitle";
                    /* own placeholder first, then what it derives from */
                    auto take = [&](const std::string& k) {
                        const auto f = inh.find(k);
                        if (f != inh.end()) eff.Fill(f->second);
                    };
                    const bool body = ty.empty() || ty == "body" || ty == "obj" || subShape;
                    eff = PhInh();
                    take(ty.empty() ? "idx" + Attr(t, "idx") : ty);
                    if (ty == "ctrTitle") take("title");
                    if (subShape) for (PptLvl& L : eff.lv) if (L.bu < 0) L.bu = 0;
                    if (body) { take("body"); take("*body"); }
                    if (title) { take("title"); take("*title"); }
                    if (!segs.empty()) {
                        segs.back().title = title;
                        segs.back().phX = eff.x; segs.back().phY = eff.y;
                    }
                }
                else if (n == "p") {
                    inPara = !t.empty; lvl = 0; levelDefaults(); run.clear();
                    slPct = slPts = spBef = spAft = 0;
                    buColor = 0; buSz = 0; buNumKind = 0;
                    buPre = 0; buSuf = L'.';
                }
                else if (n == "pPr" && inPara) {
                    lvl = std::max(0, std::min(8, atoi(Attr(t, "lvl").c_str())));
                    levelDefaults();
                    if (const char a = PptAlign(Attr(t, "algn"))) algn = a;
                    inPP = 1;
                }
                else if (inPP == 1 && n == "lnSpc") inPP = 4;
                else if (inPP == 1 && n == "spcBef") inPP = 2;
                else if (inPP == 1 && n == "spcAft") inPP = 3;
                else if (inPP == 4 && n == "spcPct") slPct = atol(Attr(t, "val").c_str());
                else if (inPP == 4 && n == "spcPts") slPts = atol(Attr(t, "val").c_str());
                else if (inPP == 2 && n == "spcPts") spBef = atol(Attr(t, "val").c_str());
                else if (inPP == 3 && n == "spcPts") spAft = atol(Attr(t, "val").c_str());
                else if (n == "buNone") listKind = 0;
                else if (n == "buChar") {
                    const std::string c = Attr(t, "char");
                    if (!c.empty()) Decode(buCh, c.data(), c.size());
                    listKind = 1;
                }
                else if (n == "buFont" || n == "buBlip") listKind = 1;
                else if (n == "buAutoNum") {
                    listKind = 2;
                    const std::string ty = Attr(t, "type");
                    if (ty.find("alpha") != std::string::npos)
                        buNumKind = ty.find("Uc") != std::string::npos ? 2 : 1;
                    else if (ty.find("roman") != std::string::npos)
                        buNumKind = ty.find("Uc") != std::string::npos ? 4 : 3;
                    if (ty.find("ParenR") != std::string::npos) buSuf = L')';
                    else if (ty.find("ParenBoth") != std::string::npos) { buPre = L'('; buSuf = L')'; }
                    else if (ty.find("Dash") != std::string::npos) buSuf = L'-';
                }
                else if (n == "buClr" && inPP == 1 && !t.empty) inBuClr = 1;
                else if (inBuClr && n == "srgbClr") {
                    const unsigned v = (unsigned)strtoul(Attr(t, "val").c_str(), nullptr, 16);
                    if ((v & 0xFFFFFF) != 0xFFFFFF)
                        buColor = r.Color((v >> 16 & 255) | (v & 0xFF00) | (v & 255) << 16);
                }
                else if (n == "buSzPct") buSz = std::max(0, std::min(400, atoi(Attr(t, "val").c_str()) / 1000));
                else if (n == "buSzPts") buSz = std::max(0, std::min(4000, atoi(Attr(t, "val").c_str()) / 100 * 2));
                else if (n == "r" || n == "fld") {
                    sz = 0; b = it = u = strike = caps = false; color = 0; font = 0; link.clear();
                    bSet = iSet = 0;
                }
                else if (n == "rPr") {
                    inRpr = !t.empty;
                    sz = atol(Attr(t, "sz").c_str());
                    b = Attr(t, "b") == "1"; it = Attr(t, "i") == "1";
                    bSet = !Attr(t, "b").empty(); iSet = !Attr(t, "i").empty();
                    const std::string uv = Attr(t, "u");
                    u = uv == "sng" || uv == "dbl" || uv == "heavy";
                    strike = Attr(t, "strike") == "sng" || Attr(t, "strike") == "dbl";
                    caps = Attr(t, "cap") == "all";
                    font = 0;
                }
                else if (n == "schemeClr" && inRpr && !t.empty) {
                    schemeName = Attr(t, "val");
                    lumMod = lumOff = shade = tint = 0;
                    inScheme = true;
                }
                else if (inScheme && n == "lumMod") lumMod = atol(Attr(t, "val").c_str()) / 100000.0;
                else if (inScheme && n == "lumOff") lumOff = atol(Attr(t, "val").c_str()) / 100000.0;
                else if (inScheme && n == "shade") shade = atol(Attr(t, "val").c_str()) / 100000.0;
                else if (inScheme && n == "tint") tint = atol(Attr(t, "val").c_str()) / 100000.0;
                else if (n == "latin" && inRpr) font = RegFont(r, th, Attr(t, "typeface"));
                else if (n == "hlinkClick" && inRpr) {
                    const auto hHit = relsMap.find(Attr(t, "r:id"));
                    link = hHit != relsMap.end() ? hHit->second : std::string(); /* style only */
                }
                else if (n == "srgbClr" && inRpr) {
                    const unsigned v = (unsigned)strtoul(Attr(t, "val").c_str(), nullptr, 16);
                    if ((v & 0xFFFFFF) != 0xFFFFFF)
                        color = r.Color((v >> 16 & 255) | (v & 0xFF00) | (v & 255) << 16);
                }
                else if (n == "t") inText = !t.empty;
                else if (n == "br") run += "\\line ";
                else if (n == "pic") { inPic = true; picId.clear(); picW = picH = 0; }
                else if (n == "buBlip") inBullet = !t.empty;
                else if (n == "blip" && inPic) {
                    picId = Attr(t, "r:embed");
                    if (picId.empty()) picId = Attr(t, "r:link"); /* linked image */
                }
                else if (n == "blip" && !inBullet) {
                    std::string id = Attr(t, "r:embed");
                    if (id.empty()) id = Attr(t, "r:link");
                    emit(id, 0, 0);
                }
                else if (n == "ext" && inPic) {
                    const long cx = atol(Attr(t, "cx").c_str()), cy = atol(Attr(t, "cy").c_str());
                    if (cx > 0 && cy > 0) {
                        picW = (long)((long long)cx * maxW / slideCx);
                        picH = (long)((long long)cy * maxW / slideCx);
                    }
                }
                else if (n == "tbl") { grid.clear(); tblRow = 0; tblHdr = false; }
                else if (n == "gridCol") grid.push_back(atol(Attr(t, "w").c_str()));
                else if (n == "tblPr") tblHdr = Attr(t, "firstRow") == "1";
                else if (n == "tr") { row.clear(); cells = 0; ++tblRow; cellBold = tblHdr && tblRow == 1; }
                else if (n == "tc") inCell = true;
                continue;
            }
            if (n == "t") inText = false;
            else if (n == "grpSp") { if (group) --group; }
            else if (n == "rPr") { inRpr = false; inScheme = false; }
            else if (n == "tbl") { cellBold = false; tblHdr = false; }
            else if (n == "schemeClr" && inScheme) {
                inScheme = false;
                unsigned v = 0;
                if (ThemeColor(th, schemeName, v)) {
                    v = ApplyClrMods(v, lumMod, lumOff, shade, tint);
                    /* near-white stays default: the page is white */
                    if ((v >> 16 & 255) < 240 || (v >> 8 & 255) < 240 || (v & 255) < 240)
                        color = r.Color((v >> 16 & 255) | (v & 0xFF00) | (v & 255) << 16);
                }
            }
            else if (n == "pPr") inPP = 0;
            else if (n == "buClr") inBuClr = 0;
            else if (n == "lnSpc" || n == "spcBef" || n == "spcAft") inPP = 1;
            else if (n == "p") {
                inPara = false;
                if (inCell) { row += run; row += ' '; }
                else if (!run.empty()) {
                    r.Cmd("\\pard\\sa60 ");
                    if (algn == 'c') r.Cmd("\\qc ");
                    else if (algn == 'r') r.Cmd("\\qr ");
                    else if (algn == 'j') r.Cmd("\\qj ");
                    if (title) r.Cmd("\\sa120 ");
                    if (slPct > 0) { /* lnSpc percentage: 100 % = \sl240\slmult1 */
                        r.Num("\\sl", std::max(12L, slPct / 1000L * 12L / 5L));
                        r.Cmd("\\slmult1 ");
                    } else if (slPts > 0) { /* exact line spacing, 1/100 pt */
                        r.Num("\\sl", std::max(12L, slPts / 5L));
                        r.Cmd("\\slmult0 ");
                    }
                    if (spBef > 0) r.Num("\\sb", std::max(1L, spBef / 5L));
                    if (spAft > 0) r.Num("\\sa", std::max(1L, spAft / 5L));
                    if (listKind == 1 || listKind == 2) {
                        r.Num("\\li", 360 + lvl * 360); r.Num("\\fi", -240);
                        const long base = eff.lv[lvl].sz ? MaxInhFs(eff.lv[lvl].sz) : title ? 88L : 36L;
                        const long bfs = std::max(8L, buSz ? base * buSz / 100 : base);
                        r.Cmd("{");
                        if (buColor) r.Num("\\cf", buColor);
                        r.Num("\\fs", bfs);
                        r.Cmd(" ");
                        if (listKind == 1) {
                            if (!buCh.empty()) for (wchar_t ch : buCh) OfficeRtf::Esc(r.body, ch);
                            else r.Cmd("\\u8226?");
                        } else {
                            for (int i = lvl + 1; i < 9; ++i) numAtLvl[i] = 0;
                            ++numAtLvl[lvl];
                            if (buPre) OfficeRtf::Esc(r.body, buPre);
                            for (wchar_t ch : BuNumeral(numAtLvl[lvl], buNumKind))
                                OfficeRtf::Esc(r.body, ch);
                            OfficeRtf::Esc(r.body, buSuf);
                        }
                        r.Cmd("\\tab }");
                    }
                    r.body += run;
                    r.Cmd("\\par\\n");
                }
                run.clear();
            }
            else if (n == "tc") { inCell = false; row += "\\cell "; ++cells; }
            else if (n == "tr" && cells) {
                r.Cmd("\\pard\\trowd\\trgaph108 ");
                long total = 0, right = 0;
                for (long w : grid) total += std::max(0L, w);
                for (int k = 0; k < cells; ++k) {
                    long w = k < (int)grid.size() && total > 0
                        ? (long)((long long)std::max(0L, grid[k]) * std::min(total, maxW) / total)
                        : maxW / cells;
                    right += w;
                    r.Cmd("\\clbrdrt\\brdrs\\brdrw10\\clbrdrl\\brdrs\\brdrw10\\clbrdrb\\brdrs\\brdrw10\\clbrdrr\\brdrs\\brdrw10 ");
                    r.Num("\\cellx", right);
                }
                r.Cmd("\\pard\\intbl ");
                r.body += row;
                r.Cmd("\\row\\pard\n");
            }
            else if (n == "pic") { inPic = false; emit(picId, picW, picH); }
            else if (n == "buBlip") inBullet = false;
        }

        if (segs.size() > 1) {
            long prevX = 0, prevY = 0;
            for (Seg& g : segs) {
                if (g.y < 0) { g.x = g.phX; g.y = g.phY; }
                if (g.title) g.y = -1;
                else if (g.y < 0) { g.x = prevX; g.y = prevY; } /* unknown: stays put */
                if (g.y >= 0) { prevX = g.x; prevY = g.y; }
            }
            std::vector<size_t> order(segs.size());
            for (size_t k = 0; k < order.size(); ++k) order[k] = k;
            std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
                return segs[a].y != segs[b].y ? segs[a].y < segs[b].y : segs[a].x < segs[b].x;
            });
            std::string sorted;
            sorted.reserve(r.body.size() - segs[0].at);
            for (size_t k : order)
                sorted.append(r.body, segs[k].at,
                              (k + 1 < segs.size() ? segs[k + 1].at : r.body.size()) - segs[k].at);
            r.body.replace(segs[0].at, std::string::npos, sorted);
        }

        /* SmartArt: the diagram data part holds the shape texts. */
        if (!r.Full()) {
            size_t rp = 0;
            std::string tgt;
            while (RelTarget(rels, rp, "diagrams/data", tgt) && !r.Full()) {
                const std::string np = RelPartPath(tgt, slideDir);
                if (std::find(shown.begin(), shown.end(), np) != shown.end()) continue;
                shown.push_back(np);
                const std::string dp = z.Part(np.c_str(), 2u << 20);
                Xml dx(dp); Tok dt;
                bool inP = false;
                std::wstring cur;
                while (!r.Full() && dx.Next(dt)) {
                    if (!dt.tag) {
                        if (inP && cur.size() < 2000) AppendText(cur, dt.s, dt.n);
                    } else if (dt.name == "p") {
                        if (dt.close) {
                            if (!cur.empty()) {
                                r.Cmd("\\pard\\li360\\fi-240\\sa40\\fs22 ");
                                for (wchar_t ch : cur) OfficeRtf::Esc(r.body, ch);
                                r.Cmd("\\par\\n");
                            }
                            cur.clear();
                            inP = false;
                        } else if (!dt.empty) { inP = true; cur.clear(); }
                    }
                }
            }
        }

        /* Charts: cached title, series names and point values as a table. */
        if (!r.Full()) {
            size_t rp = 0;
            std::string tgt;
            while (RelTarget(rels, rp, "charts/chart", tgt) && !r.Full()) {
                const std::string np = RelPartPath(tgt, slideDir);
                if (std::find(shown.begin(), shown.end(), np) != shown.end()) continue;
                shown.push_back(np);
                const std::string cp = z.Part(np.c_str(), 4u << 20);
                if (cp.empty()) continue;
                Xml cx(cp); Tok ct;
                std::wstring cTitle;
                bool inTitle = false, vNext = false;
                int sec = 0;                       /* 1 tx, 2 cat, 3 val */
                std::vector<std::wstring> names;   /* one per series */
                std::vector<std::vector<std::wstring>> vals;
                std::vector<std::wstring> cats;
                while (cx.Next(ct)) {
                    if (!ct.tag) {
                        if (inTitle && cTitle.size() < 300) AppendText(cTitle, ct.s, ct.n);
                        else if (vNext && sec) {
                            std::wstring w;
                            AppendText(w, ct.s, ct.n);
                            if (sec == 1) {
                                if (!w.empty() && names.size() == vals.size()
                                    && (names.empty() || names.back().empty()))
                                    names.back() = w;
                            } else if (sec == 2) {
                                /* categories from the first series only */
                                if (names.size() == 1 && cats.size() < 100 && !w.empty())
                                    cats.push_back(w);
                            } else if (sec == 3 && !vals.empty()
                                       && vals.back().size() < 100 && !w.empty())
                                vals.back().push_back(w);
                        }
                        vNext = false;
                        continue;
                    }
                    if (ct.close) {
                        if (ct.name == "title") inTitle = false;
                        else if (ct.name == "tx" || ct.name == "cat" || ct.name == "val") sec = 0;
                        continue;
                    }
                    if (ct.name == "title") inTitle = true;
                    else if (ct.name == "ser" && !ct.empty) {
                        if (names.size() < 8) { names.emplace_back(); vals.emplace_back(); }
                        sec = 0;
                    }
                    else if (ct.name == "tx") sec = 1;
                    else if (ct.name == "cat") sec = 2;
                    else if (ct.name == "val") sec = 3;
                    else if (ct.name == "v") vNext = true;
                }
                if (cTitle.size() > 300) cTitle.resize(300);
                if (!cTitle.empty()) {
                    r.Cmd("\\pard\\sa60\\b\\fs22 ");
                    for (wchar_t ch : cTitle) OfficeRtf::Esc(r.body, ch);
                    r.Cmd("\\b0\\par\\n");
                }
                /* drop series without a name and without values */
                while (!names.empty() && names.back().empty()
                       && (vals.empty() || vals.back().empty())) {
                    names.pop_back();
                    if (!vals.empty()) vals.pop_back();
                }
                if (!names.empty()) {
                    const size_t nCols = names.size() + 1;
                    size_t nRows = cats.size();
                    for (const auto& sv : vals) nRows = std::max(nRows, sv.size());
                    nRows = std::min(nRows, (size_t)60);
                    if (nRows) {
                        auto row2 = [&](const std::vector<std::wstring>& cells, bool hdr) {
                            r.Cmd("\\trowd\\trgaph108 ");
                            long right = 0;
                            const long colW = std::max(1L, maxW / (long)nCols);
                            for (size_t k = 0; k < nCols; ++k) {
                                r.Cmd("\\clbrdrt\\brdrs\\brdrw10\\clbrdrl\\brdrs\\brdrw10\\clbrdrb\\brdrs\\brdrw10\\clbrdrr\\brdrs\\brdrw10 ");
                                right += colW;
                                r.Num("\\cellx", right);
                            }
                            r.Cmd("\\pard\\intbl\\fs20");
                            if (hdr) r.Cmd("\\b");
                            r.Cmd(" ");
                            for (size_t k = 0; k < nCols; ++k) {
                                if (k < cells.size()) {
                                    if (hdr && k && names[k - 1].empty()) r.Cmd("Series");
                                    for (wchar_t ch : cells[k]) OfficeRtf::Esc(r.body, ch);
                                }
                                r.Cmd("\\cell ");
                            }
                            if (hdr) r.Cmd("\\b0");
                            r.Cmd("\\row\\pard\n");
                        };
                        std::vector<std::wstring> head;
                        head.emplace_back();
                        for (size_t k = 0; k < names.size(); ++k) head.push_back(names[k]);
                        row2(head, true);
                        for (size_t rowI = 0; rowI < nRows && !r.Full(); ++rowI) {
                            std::vector<std::wstring> cells2;
                            cells2.push_back(rowI < cats.size() ? cats[rowI] : std::wstring());
                            for (const auto& sv : vals)
                                cells2.push_back(rowI < sv.size() ? sv[rowI] : std::wstring());
                            row2(cells2, false);
                        }
                    }
                }
            }
        }

        /* Speaker notes: notesSlide target in the slide .rels. */
        if (!r.Full() && !rels.empty()) {
            size_t pos = 0;
            while (pos < rels.size()) {
                const size_t t0 = rels.find("notesSlide", pos);
                if (t0 == std::string::npos) break;
                const size_t tg = rels.rfind("Target=\"", t0);
                if (tg != std::string::npos && t0 > tg && t0 - tg < 160) {
                    const size_t a = tg + 8, b = rels.find('"', a);
                    if (b != std::string::npos && b > a) {
                        std::string np = rels.substr(a, b - a);
                        if (np.compare(0, 3, "../") == 0) np = "ppt/" + np.substr(3);
                        else if (!np.empty() && np[0] == '/') np.erase(0, 1);
                        else np = parts[s].substr(0, slash + 1) + np;
                        const std::string nx = z.Part(np.c_str(), 2u << 20);
                        if (!nx.empty()) {
                            r.Cmd("\\pard\\sa60\\i\\fs16 ");
                            Xml nxm(nx); Tok nt;
                            bool inT = false;
                            while (!r.Full() && nxm.Next(nt)) {
                                if (!nt.tag && inT) {
                                    std::wstring w; Decode(w, nt.s, nt.n);
                                    for (wchar_t ch : w) OfficeRtf::Esc(r.body, ch);
                                } else if (nt.tag && nt.name == "t") inT = !nt.close && !nt.empty;
                            }
                            r.Cmd("\\i0\\par\\n");
                        }
                        break;
                    }
                }
                pos = t0 + 10;
            }
        }
    }
    if (count) *count = (int)parts.size();
    rtf = r.Finish();
    return true;
}
