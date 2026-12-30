/* PPTX -> RTF: every slide with its text, tables and pictures.
   Included by 4PeekOoxml.cpp (uses its Zip and Xml readers).
   List markers only when the paragraph has a bullet/number property
   (plain left-aligned body text stays unmarked). Notes slides append
   after the body when present. */

static bool PptxRtf(Zip& z, std::string& rtf, int* pageTw, int* marTw, int* count)
{
    const std::string pres = z.Part("ppt/presentation.xml", 2u << 20);
    const std::string prel = z.Part("ppt/_rels/presentation.xml.rels", 2u << 20);
    if (pres.empty()) return false;
    std::vector<std::string> parts;
    {
        Xml w(pres); Tok t;
        while (parts.size() < 500 && w.Next(t)) {
            if (!t.tag || t.close || t.name != "sldId") continue;
            std::string p = RelsTarget(prel, Attr(t, "r:id"));
            if (p.empty()) continue;
            if (p[0] == '/') p.erase(0, 1); else p = "ppt/" + p;
            parts.push_back(p);
        }
    }
    if (parts.empty()) return false;

    OfficeRtf r;
    *pageTw = 12240; *marTw = 720;
    const long maxW = 9000;
    for (size_t s = 0; s < parts.size() && !r.Full(); ++s) {
        r.Cmd("\\pard\\sb240\\sa120\\brdrb\\brdrs\\brdrw10\\fs18 ");
        r.Num("", (long)(s + 1));
        r.Cmd("/ ");
        r.Num("", (long)parts.size());
        r.Cmd("\\par\n");
        const std::string xml = z.Part(parts[s].c_str(), 4u << 20);
        const size_t slash = parts[s].rfind('/');
        if (xml.empty() || slash == std::string::npos) continue;
        const std::string rels = z.Part((parts[s].substr(0, slash) + "/_rels" + parts[s].substr(slash) + ".rels").c_str(), 1u << 20);

        std::vector<std::string> shown; /* one copy per slide */
        auto emit = [&](const std::string& id, long w, long h) {
            std::string p = RelsTarget(rels, id);
            if (p.empty()) return;
            if (p.compare(0, 3, "../") == 0) p = "ppt/" + p.substr(3);
            else if (p[0] == '/') p.erase(0, 1);
            else p = parts[s].substr(0, slash + 1) + p;
            if (std::find(shown.begin(), shown.end(), p) != shown.end()) return;
            shown.push_back(p);
            /* Cap embedded media reads: RTF re-encodes to JPEG ≤6 MiB anyway. */
            const std::string img = z.Part(p.c_str(), 12u << 20);
            r.Cmd("\\pard\\qc ");
            if (r.Picture((const unsigned char*)img.data(), img.size(), w, h, maxW)) r.Cmd("\\par\n");
        };
        bool inBullet = false;
        Xml x(xml); Tok t;
        bool title = false, inText = false, inPara = false, inRpr = false, inPic = false, inCell = false;
        int lvl = 0; char algn = 'l';
        /* 0 = plain, 1 = bullet, 2 = numbered */
        int listKind = 0;
        int numAtLvl[9] = {};
        long sz = 0, picW = 0, picH = 0;
        bool b = false, it = false; int color = 0;
        std::string run, picId, row;
        std::vector<long> grid;
        int cells = 0;
        while (!r.Full() && x.Next(t)) {
            if (!t.tag) {
                if (inText) {
                    std::wstring w;
                    Decode(w, t.s, t.n);
                    run += '{';
                    run += "\\fs" + std::to_string(sz ? std::max(16L, std::min(sz / 50, 96L)) : title ? 36L : 24L);
                    if (b || (title && !sz)) run += "\\b";
                    if (it) run += "\\i";
                    if (color) run += "\\cf" + std::to_string(color);
                    run += ' ';
                    for (wchar_t ch : w) OfficeRtf::Esc(run, ch);
                    run += '}';
                }
                continue;
            }
            const std::string& n = t.name;
            if (!t.close) {
                if (n == "sp") title = false;
                else if (n == "ph") {
                    const std::string ty = Attr(t, "type");
                    title = ty == "title" || ty == "ctrTitle";
                }
                else if (n == "p") { inPara = !t.empty; lvl = 0; algn = 'l'; listKind = 0; run.clear(); }
                else if (n == "pPr" && inPara) {
                    lvl = std::max(0, std::min(8, atoi(Attr(t, "lvl").c_str())));
                    const std::string a = Attr(t, "algn");
                    algn = a == "ctr" ? 'c' : a == "r" ? 'r' : 'l';
                }
                else if (n == "buNone") listKind = 0;
                else if (n == "buChar" || n == "buFont" || n == "buBlip") listKind = 1;
                else if (n == "buAutoNum") listKind = 2;
                else if (n == "r" || n == "fld") { sz = 0; b = it = false; color = 0; }
                else if (n == "rPr") {
                    inRpr = !t.empty;
                    sz = atol(Attr(t, "sz").c_str());
                    b = Attr(t, "b") == "1"; it = Attr(t, "i") == "1";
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
                else if (n == "blip" && inPic) picId = Attr(t, "r:embed");
                else if (n == "blip" && !inBullet) emit(Attr(t, "r:embed"), 0, 0);
                else if (n == "ext" && inPic) {
                    const long cx = atol(Attr(t, "cx").c_str()), cy = atol(Attr(t, "cy").c_str());
                    if (cx > 0 && cy > 0) { picW = cx / 635; picH = cy / 635; }
                }
                else if (n == "tbl") grid.clear();
                else if (n == "gridCol") grid.push_back(atol(Attr(t, "w").c_str()) / 635);
                else if (n == "tr") { row.clear(); cells = 0; }
                else if (n == "tc") inCell = true;
                continue;
            }
            if (n == "t") inText = false;
            else if (n == "rPr") inRpr = false;
            else if (n == "p") {
                inPara = false;
                if (inCell) { row += run; row += ' '; }
                else if (!run.empty()) {
                    r.Cmd("\\pard\\sa60 ");
                    if (algn == 'c') r.Cmd("\\qc ");
                    else if (algn == 'r') r.Cmd("\\qr ");
                    if (title) r.Cmd("\\sa120 ");
                    else if (listKind == 1) {
                        r.Num("\\li", 360 + lvl * 360); r.Num("\\fi", -240);
                        r.Cmd("{\\fs20 \\u8226?\\tab }");
                    } else if (listKind == 2) {
                        for (int i = lvl + 1; i < 9; ++i) numAtLvl[i] = 0;
                        ++numAtLvl[lvl];
                        r.Num("\\li", 360 + lvl * 360); r.Num("\\fi", -240);
                        r.Cmd("{\\fs20 ");
                        r.Num("", numAtLvl[lvl]);
                        r.Cmd(".\\tab }");
                    }
                    r.body += run;
                    r.Cmd("\\par\n");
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
                            r.Cmd("\\i0\\par\n");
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
