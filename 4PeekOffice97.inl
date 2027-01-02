/* Word 97-2003 and PowerPoint 97-2003 -> RTF for the document view.
   Included by 4PeekCfb.cpp (uses its Cfb reader). Every offset is checked. */

/* ---------- property modifiers ---------- */

template<class F>
static void Sprms(const u8* p, size_t n, F&& f)
{
    size_t i = 0;
    while (i + 2 <= n) {
        const u16 op = R16(p + i); i += 2;
        size_t len;
        switch (op >> 13) {
        case 0: case 1: len = 1; break;
        case 2: case 4: case 5: len = 2; break;
        case 3: len = 4; break;
        case 7: len = 3; break;
        default:
            if (i >= n) return;
            if (op == 0xD608) { if (i + 2 > n || !R16(p + i)) return; len = (size_t)R16(p + i) + 1; }
            else len = (size_t)p[i] + 1;
        }
        if (len > n - i) return;
        f(op, p + i, len);
        i += len;
    }
}

struct DocChp {
    bool b = false, i = false, s = false, u = false, hidden = false, spec = false;
    int half = 20, ftc = -1, iss = 0;
    unsigned color = 0xFF000000u;          /* auto */
    long pic = -1;
};
struct DocPap {
    int istd = 0, jc = 0, left = 0, first = 0, before = 0, after = 0, itap = 0, ilfo = 0, ilvl = 0;
    bool inTable = false, rowEnd = false;
    std::vector<int> cellx;
};

static void ApplyChp(DocChp& c, const u8* g, size_t n, const DocChp& style)
{
    static const unsigned ico[17] = { 0xFF000000u, 0, 0xFF0000, 0xFFFF00, 0x00FF00, 0xFF00FF, 0x0000FF, 0x00FFFF,
        0xFFFFFF, 0x800000, 0x808000, 0x008000, 0x800080, 0x000080, 0x008080, 0x808080, 0xC0C0C0 };
    auto tog = [](u8 v, bool st) { return v == 0x80 ? st : v == 0x81 ? !st : v != 0; };
    Sprms(g, n, [&](u16 op, const u8* a, size_t len) {
        switch (op) {
        case 0x0835: c.b = tog(a[0], style.b); break;
        case 0x0836: c.i = tog(a[0], style.i); break;
        case 0x0837: c.s = tog(a[0], style.s); break;
        case 0x083C: c.hidden = tog(a[0], style.hidden); break;
        case 0x0855: c.spec = a[0] != 0; break;
        case 0x2A3E: c.u = a[0] != 0; break;
        case 0x2A48: c.iss = a[0]; break;
        case 0x4A43: c.half = R16(a); break;
        case 0x4A4F: c.ftc = R16(a); break;
        case 0x2A42: if (a[0] < 17) c.color = ico[a[0]]; break;
        case 0x6870: if (len >= 4) c.color = a[3] == 0xFF ? 0xFF000000u : (R32(a) & 0xFFFFFF); break;
        case 0x6A03: if (len >= 4) c.pic = (long)R32(a); break;
        }
    });
}

static void ApplyPap(DocPap& p, const u8* g, size_t n)
{
    Sprms(g, n, [&](u16 op, const u8* a, size_t len) {
        const int v = len >= 2 ? (short)R16(a) : a[0];
        switch (op) {
        case 0x2403: case 0x2461: p.jc = a[0]; break;
        case 0x840F: case 0x845E: p.left = v; break;
        case 0x8411: case 0x8460: p.first = v; break;
        case 0xA413: p.before = v; break;
        case 0xA414: p.after = v; break;
        case 0x2416: p.inTable = a[0] != 0; break;
        case 0x2417: p.rowEnd = a[0] != 0; break;
        case 0x6649: if (len >= 4) p.itap = (int)R32(a); break;
        case 0x244C: if (a[0]) p.rowEnd = true; break;
        case 0x460B: p.ilfo = v; break;
        case 0x260A: p.ilvl = a[0]; break;
        case 0xD608:
            if (len >= 3) {
                const size_t cols = a[2];
                if (cols && cols <= 63 && 3 + (cols + 1) * 2 <= len) {
                    p.cellx.clear();
                    const int x0 = (short)R16(a + 3);
                    for (size_t k = 1; k <= cols; ++k) p.cellx.push_back((short)R16(a + 3 + k * 2) - x0);
                }
            }
            break;
        }
    });
}

/* formatted disk pages: runs of file positions sharing a property list */
struct DocRun { u32 fc0, fc1; const u8* g; size_t n; int istd; };

static void DocRuns(const std::vector<u8>& word, const std::vector<u8>& table,
                    u32 fc, u32 lcb, bool para, std::vector<DocRun>& out)
{
    if (lcb < 12 || fc > table.size() || lcb > table.size() - fc) return;
    const size_t pages = (lcb - 4) / 8;
    if (out.capacity() < out.size() + pages) {
        const size_t add = pages < 65536 ? pages : 65536;
        out.reserve(out.size() + add);
    }
    const u8* pns = table.data() + fc + (pages + 1) * 4;
    for (size_t i = 0; i < pages && out.size() < 400000; ++i) {
        const unsigned long long at = (unsigned long long)(R32(pns + i * 4) & 0x3FFFFF) * 512;
        if (at + 512 > word.size()) continue;
        const u8* pg = word.data() + (size_t)at;
        const size_t crun = pg[511], entry = para ? 13 : 1;
        if ((crun + 1) * 4 + crun * entry > 511) continue;
        for (size_t k = 0; k < crun; ++k) {
            DocRun r = { R32(pg + k * 4), R32(pg + k * 4 + 4), nullptr, 0, 0 };
            size_t off = (size_t)pg[(crun + 1) * 4 + k * entry] * 2;
            if (off && off < 511) {
                if (para) {
                    size_t cb = pg[off++], len;
                    if (cb) len = cb * 2 - 1;
                    else { len = off < 511 ? (size_t)pg[off] * 2 : 0; ++off; }
                    if (len >= 2 && off + len <= 511) { r.istd = R16(pg + off); r.g = pg + off + 2; r.n = len - 2; }
                } else {
                    const size_t len = pg[off++];
                    if (off + len <= 511) { r.g = pg + off; r.n = len; }
                }
            }
            out.push_back(r);
        }
    }
    std::sort(out.begin(), out.end(), [](const DocRun& a, const DocRun& b) { return a.fc0 < b.fc0; });
}

static const DocRun* FindRun(const std::vector<DocRun>& v, u32 fc)
{
    auto it = std::upper_bound(v.begin(), v.end(), fc, [](u32 f, const DocRun& r) { return f < r.fc0; });
    if (it == v.begin()) return nullptr;
    --it;
    return fc < it->fc1 ? &*it : nullptr;
}

/* ---------- style sheet ---------- */

struct DocStyle { int base = 0xFFF; const u8* pap = nullptr; size_t papN = 0; const u8* chp = nullptr; size_t chpN = 0; };

static void DocStyles(const std::vector<u8>& t, u32 fc, u32 lcb, std::vector<DocStyle>& out)
{
    if (lcb < 8 || fc > t.size() || lcb > t.size() - fc) return;
    const u8* p = t.data() + fc;
    const size_t cbStshi = R16(p);
    if (cbStshi < 4 || 2 + cbStshi > lcb) return;
    const size_t count = std::min<size_t>(R16(p + 2), 4095), base = R16(p + 4);
    size_t at = 2 + cbStshi;
    for (size_t i = 0; i < count && at + 2 <= lcb; ++i) {
        const size_t cb = R16(p + at); at += 2;
        if (cb > lcb - at) break;
        DocStyle s;
        const u8* d = p + at;
        if (cb >= base + 4 && base >= 6) {
            const int stk = R16(d + 2) & 0xF, cupx = R16(d + 4) & 0xF;
            s.base = R16(d + 2) >> 4;
            size_t o = base;
            o += 2 + ((size_t)R16(d + o) + 1) * 2; /* style name */
            for (int u = 0; u < cupx && o + 2 <= cb; ++u) {
                const size_t len = R16(d + o); o += 2;
                if (len > cb - o) break;
                if (stk == 1 && u == 0) { if (len >= 2) { s.pap = d + o + 2; s.papN = len - 2; } }
                else if ((stk == 1 && u == 1) || (stk == 2 && u == 0)) { s.chp = d + o; s.chpN = len; }
                o += len + (len & 1);
            }
        }
        out.push_back(s);
        at += cb;
    }
}

static void StyleProps(const std::vector<DocStyle>& st, int istd, DocPap* pap, DocChp* chp)
{
    int chain[12], n = 0;
    while (istd >= 0 && istd < (int)st.size() && n < 12) { chain[n++] = istd; istd = st[istd].base; }
    while (n--) {
        const DocStyle& s = st[chain[n]];
        if (pap && s.pap) ApplyPap(*pap, s.pap, s.papN);
        if (chp && s.chp) { const DocChp parent = *chp; ApplyChp(*chp, s.chp, s.chpN, parent); }
    }
}

static void DocFonts(const std::vector<u8>& t, u32 fc, u32 lcb, std::vector<std::wstring>& out)
{
    if (lcb < 4 || fc > t.size() || lcb > t.size() - fc) return;
    const u8* p = t.data() + fc;
    const size_t count = std::min<size_t>(R16(p), 200);
    size_t at = 4;
    for (size_t i = 0; i < count && at < lcb; ++i) {
        const size_t cb = p[at++];
        if (cb > lcb - at) break;
        std::wstring name;
        for (size_t k = 40; k + 2 <= cb; k += 2) { /* FFN fixed header is 40 bytes; the
            UTF-16 name starts at 40 (39 read the header pad and shifted every char) */
            const u16 c = R16(p + at + k);
            if (!c) break;
            name += (wchar_t)c;
        }
        out.push_back(name);
        at += cb;
    }
}

/* ---------- pictures (OfficeArt blips) ---------- */

/* The record type (0xF018..0xF02A: EMF/WMF/PICT/JPEG/PNG/DIB/GIF/TIFF builds)
   only narrows the search; the bytes decide. One or two UIDs + tag precede the
   image. PNG/JPEG/GIF go as-is; EMF/WMF are rasterized by g_officeShrink. */
static bool BlipBytes(const u8* p, size_t n, const u8*& img, size_t& len)
{
    for (const size_t skip : { (size_t)17, (size_t)33 }) {
        if (n <= skip) break;
        const u8* d = p + skip;
        const size_t m = n - skip;
        if (m > 24 && d[0] == 0x89 && d[1] == 'P' && d[2] == 'N' && d[3] == 'G') {
            img = d; len = m; return true;
        }
        if (m > 4 && d[0] == 0xFF && d[1] == 0xD8 && d[2] == 0xFF) {
            img = d; len = m; return true;
        }
        if (m > 14 && d[0] == 'G' && d[1] == 'I' && d[2] == 'F' && d[3] == '8') {
            img = d; len = m; return true;
        }
        /* EMF: iType==1 with a sane header size. WMF: mtType 1/2, header 9. */
        if (m > 44 && R32(d) == 1 && R32(d + 4) >= 40 && R32(d + 4) <= m) {
            img = d; len = m; return true;
        }
        if (m > 22 && R16(d) >= 1 && R16(d) <= 2 && R16(d + 2) == 9) {
            img = d; len = m; return true;
        }
    }
    return false;
}

/* first decodable blip inside a record tree */
static bool FindBlip(const u8* p, size_t n, const u8*& img, size_t& len, int depth = 0)
{
    size_t i = 0;
    while (depth < 16 && i + 8 <= n) {
        const u16 vi = R16(p + i), type = R16(p + i + 2);
        const size_t cb = R32(p + i + 4);
        /* Oversize/corrupt length: stop this level; a parent caller may still
           find a valid blip in a sibling branch. */
        if (cb > n - i - 8) break;
        const u8* body = p + i + 8;
        if (type >= 0xF018 && type <= 0xF02A) {
            if (BlipBytes(body, cb, img, len)) return true;
        } else if (type == 0xF007) { /* FBSE with the blip embedded */
            /* nameLen sits at 33; the blip follows the name (some writers pad
               two bytes) — try both, the magic sniff decides */
            if (cb > 34) {
                const size_t nameN = body[33];
                /* MS-ODRAW FBSE: cbName at 33, 3 unused bytes, then the blip:
                   the record starts at 37 + cbName (34 was never right) */
                for (const size_t at : { 37u + nameN, 34u + nameN }) {
                    if (at < cb && FindBlip(body + at, cb - at, img, len, depth + 1)) return true;
                }
            }
        } else if ((vi & 0xF) == 0xF) {
            if (FindBlip(body, cb, img, len, depth + 1)) return true;
        }
        i += 8 + cb;
    }
    return false;
}

static void DocPicture(OfficeRtf& r, const std::vector<u8>& data, long at, long maxW)
{
    if (at < 0 || (size_t)at + 68 > data.size()) return;
    const u8* p = data.data() + at;
    const size_t lcb = R32(p), cbHeader = R16(p + 4);
    if (cbHeader < 36 || lcb <= cbHeader || lcb > data.size() - at) return;
    size_t start = cbHeader;
    if (R16(p + 6) == 0x66 && start < lcb) start += 1u + p[start]; /* linked picture name */
    const u8* img = nullptr; size_t len = 0;
    if (start >= lcb || !FindBlip(p + start, lcb - start, img, len)) return;
    /* 64-bit intermediate: goal x scale can overflow a 32-bit long on Win32 */
    const long w = (long)((long long)R16(p + 28) * R16(p + 32) / 1000);
    const long h = (long)((long long)R16(p + 30) * R16(p + 34) / 1000);
    r.Picture(img, len, w, h, maxW);
}

/* ---------- Word ---------- */

static bool WordRtf(const Cfb& c, std::string& out, int* pageTw, int* marTw)
{
    std::vector<u8> word, table, data;
    if (!c.Stream(L"WordDocument", word, 48u << 20) || word.size() < 256) return false;
    {
        const u16 sig = R16(word.data());
        if (sig != 0xA5EC && sig != 0xA5DC) return false;
    }
    const u16 flags = R16(word.data() + 10);
    if (flags & 0x0100u) return false; /* fEncrypted */
    if (flags & 0x8000u) return false; /* fObfuscated */
    if (!c.Stream((flags & 0x0200u) ? L"1Table" : L"0Table", table, 32u << 20)) return false;
    c.Stream(L"Data", data, 48u << 20);

    size_t pos = 32;
    const size_t csw = R16(word.data() + pos); pos += 2 + csw * 2;
    if (pos + 2 > word.size()) return false;
    const size_t cslw = R16(word.data() + pos); pos += 2;
    if (pos + cslw * 4 + 2 > word.size()) return false;
    /* FibRgLw97: [3]=ccpText [4]=ccpFtn [5]=ccpHdd (headers/footers story) */
    const u32 ccpText = cslw > 3 ? R32(word.data() + pos + 12) : 0;
    const u32 ccpFtn  = cslw > 4 ? R32(word.data() + pos + 16) : 0;
    const u32 ccpHdd  = cslw > 5 ? R32(word.data() + pos + 20) : 0;
    pos += cslw * 4;
    const size_t pairs = R16(word.data() + pos); pos += 2;
    if (pairs <= 33 || pos + pairs * 8 > word.size()) return false;
    auto Fc = [&](int i) { return R32(word.data() + pos + i * 8); };
    auto Lcb = [&](int i) { return R32(word.data() + pos + i * 8 + 4); };

    std::vector<DocStyle> styles;
    std::vector<DocRun> chpx, papx;
    OfficeRtf r;
    DocStyles(table, Fc(1), Lcb(1), styles);
    DocRuns(word, table, Fc(12), Lcb(12), false, chpx);
    DocRuns(word, table, Fc(13), Lcb(13), true, papx);
    DocFonts(table, Fc(15), Lcb(15), r.fonts);

    /* piece table */
    size_t clx = Fc(33);
    const size_t lc = Lcb(33);
    if (!lc || clx > table.size() || lc > table.size() - clx) return false;
    const size_t end = clx + lc;
    while (clx + 3 <= end && table[clx] == 0x01) clx += 3u + R16(table.data() + clx + 1);
    if (clx + 5 > end || table[clx] != 0x02) return false;
    const u32 plcLen = R32(table.data() + clx + 1);
    clx += 5;
    if (plcLen < 16 || plcLen > end - clx) return false;
    const size_t pieces = (plcLen - 4) / 12;
    const u8* plc = table.data() + clx;

    const long maxW = 9000;
    *pageTw = 11906; *marTw = 1134;

    struct Ch { wchar_t c; u32 fc; };
    std::vector<Ch> para;
    std::vector<std::pair<std::string, bool>> row; /* cell RTF */
    std::string cell;
    int field = 0; u32 codeMask = 0;               /* bit per field level: in its instructions */
    int listNum[9] = {};                           /* 1-based counter per list level */

    auto Runs = [&](const DocChp& base) {
        const DocRun* last = nullptr;   /* run currently emitted */
        const DocRun* cached = nullptr; /* FindRun memo: fcs ascend within a
           piece and long stretches share one run, so re-query only when the
           fc leaves the cached run's range */
        DocChp chp;
        bool open = false, have = false;
        for (const Ch& ch : para) {
            if (!cached || ch.fc < cached->fc0 || ch.fc >= cached->fc1)
                cached = FindRun(chpx, ch.fc);
            const DocRun* run = cached;
            if (!have || run != last) {
                have = true; last = run;
                chp = base;
                if (run && run->g) {
                    Sprms(run->g, run->n, [&](u16 op, const u8* a, size_t) { /* character style first */
                        if (op == 0x4A30) StyleProps(styles, R16(a), nullptr, &chp);
                    });
                    const DocChp st = chp;
                    ApplyChp(chp, run->g, run->n, st);
                }
                if (open) r.Cmd("}");
                r.Cmd("{");
                open = true;
                r.Num("\\fs", std::max(4, std::min(chp.half, 400)));
                if (chp.ftc >= 0 && chp.ftc < (int)r.fonts.size()) r.Num("\\f", chp.ftc + 1);
                if (chp.b) r.Cmd("\\b ");
                if (chp.i) r.Cmd("\\i ");
                if (chp.u) r.Cmd("\\ul ");
                if (chp.s) r.Cmd("\\strike ");
                if (chp.iss == 1) r.Cmd("\\super ");
                if (chp.iss == 2) r.Cmd("\\sub ");
                if (!(chp.color & 0xFF000000u)) r.Num("\\cf", r.Color(chp.color));
            }
            if (chp.hidden) continue;
            if (ch.c == 0x01) { if (chp.spec) DocPicture(r, data, chp.pic, maxW); }
            else if (ch.c == 0x0B) r.Cmd("\\line ");
            else if (ch.c == 0x1E) r.Text(L'-');
            else if (ch.c >= 32 || ch.c == 9) r.Text(ch.c);
        }
        if (open) r.Cmd("}");
    };

    auto EndPara = [&](wchar_t mark, u32 fc) {
        const DocRun* pr = FindRun(papx, fc);
        DocPap pap;
        DocChp base;
        pap.istd = pr ? pr->istd : 0;
        StyleProps(styles, pap.istd, &pap, &base);
        if (pr && pr->g) ApplyPap(pap, pr->g, pr->n);

        if (pap.inTable && pap.rowEnd) { /* the row's properties arrive last */
            const size_t cols = row.size();
            /* Nested tables (itap > 1): keep cells as indented paragraphs —
               RichEdit handles one nesting level; deeper stays readable text. */
            if (cols && pap.itap > 1) {
                for (auto& s : row) {
                    r.Cmd("\\pard\\li360 ");
                    r.body += s.first;
                    r.Cmd("\\par\n");
                }
                row.clear();
                cell.clear();
                return;
            }
            if (cols) {
                r.Cmd("\\trowd\\trgaph108 ");
                for (size_t k = 0; k < cols; ++k) {
                    r.Cmd("\\clbrdrt\\brdrs\\brdrw10\\clbrdrl\\brdrs\\brdrw10\\clbrdrb\\brdrs\\brdrw10\\clbrdrr\\brdrs\\brdrw10 ");
                    r.Num("\\cellx", k < pap.cellx.size() ? pap.cellx[k] : (long)(maxW * (k + 1) / cols));
                }
                for (auto& s : row) { r.body += s.first; r.Cmd("\\cell "); }
                r.Cmd("\\row\n");
                row.clear();
            }
            cell.clear();
            return;
        }

        std::string saved;
        saved.swap(r.body);
        r.Cmd("\\pard ");
        if (pap.inTable) r.Cmd("\\intbl ");
        r.Cmd(pap.jc == 1 ? "\\qc " : pap.jc == 2 ? "\\qr " : pap.jc == 3 ? "\\qj " : "\\ql ");
        if (pap.ilfo > 0) {
            const int lvl = std::max(0, std::min(pap.ilvl, 8));
            r.Num("\\li", pap.left > 0 ? pap.left : 720 * (lvl + 1));
            r.Num("\\fi", -360);
        } else {
            if (pap.left) r.Num("\\li", pap.left);
            if (pap.first) r.Num("\\fi", pap.first);
            memset(listNum, 0, sizeof(listNum)); /* leaving a list resets counters */
        }
        if (pap.before > 0) r.Num("\\sb", pap.before);
        if (pap.after > 0) r.Num("\\sa", pap.after);
        if (pap.ilfo > 0) {
            const int lvl = std::max(0, std::min(pap.ilvl, 8));
            for (int i = lvl + 1; i < 9; ++i) listNum[i] = 0;
            ++listNum[lvl];
            /* Without a full PlfLst parse: even levels numbered, odd bulleted.
               Matches typical Word outline (1 / • / a / •). */
            if ((lvl % 2) == 0) {
                char mark[24];
                if (lvl == 2) {
                    const int n = (listNum[lvl] - 1) % 26;
                    snprintf(mark, sizeof(mark), "%c.", 'a' + n);
                } else {
                    snprintf(mark, sizeof(mark), "%d.", listNum[lvl]);
                }
                r.Cmd("{\\fs20 ");
                for (const char* q = mark; *q; ++q) OfficeRtf::Esc(r.body, (wchar_t)(unsigned char)*q);
                r.Cmd("\\tab }");
            } else {
                r.Cmd("{\\fs20 \\u8226?\\tab }");
            }
        }
        Runs(base);
        std::string mine;
        mine.swap(r.body);
        r.body.swap(saved);
        if (pap.inTable && mark == 0x07) { row.emplace_back(cell + mine, true); cell.clear(); }
        else if (pap.inTable) cell += mine + "\\par ";
        else { r.body += mine; r.Cmd("\\par\\n"); }
    };

    /* Emit a CP range [cpLo, cpHi) through the piece table. Field codes stay
       suppressed so only result text is shown (PAGE, DATE, REF, …). */
    auto EmitRange = [&](u32 cpLo, u32 cpHi) {
        if (cpHi <= cpLo) return;
        u32 lastFc = 0;
        for (size_t i = 0; i < pieces && !r.Full(); ++i) {
            const u32 p0 = R32(plc + i * 4), p1 = R32(plc + i * 4 + 4);
            const u32 a0 = std::max(p0, cpLo), a1 = std::min(p1, cpHi);
            if (a1 <= a0) continue;
            const u32 raw = R32(plc + (pieces + 1) * 4 + i * 8 + 2);
            const bool one = (raw & 0x40000000u) != 0;
            const u32 fcBase = one ? (raw & 0x3FFFFFFFu) / 2 : raw & 0x3FFFFFFFu;
            const size_t step = one ? 1 : 2;
            const u32 skip = a0 - p0;
            const u32 count = a1 - a0;
            const u32 fc = fcBase + skip * (u32)step;
            if ((unsigned long long)fc + (unsigned long long)count * step > word.size()) return;
            for (u32 k = 0; k < count && !r.Full(); ++k) {
                const u32 at = fc + k * (u32)step;
                wchar_t ch;
                if (one) {
                    const u8 b = word[at];
                    if (b >= 0x80 && b < 0xA0) { std::wstring w; Cp1252(w, &b, 1); ch = w.empty() ? L'?' : w[0]; }
                    else ch = b;
                } else ch = R16(word.data() + at);
                lastFc = at;
                /* 0x13 field begin / 0x14 separator / 0x15 end — keep result only */
                if (ch == 0x13) { if (field < 31) codeMask |= 1u << field; ++field; continue; }
                if (ch == 0x14) { if (field > 0 && field <= 31) codeMask &= ~(1u << (field - 1)); continue; }
                if (ch == 0x15) { if (field > 0) { --field; if (field < 31) codeMask &= ~(1u << field); } continue; }
                if (codeMask) continue;
                if (ch == 0x0D || ch == 0x07 || ch == 0x0C) { EndPara(ch, at); para.clear(); }
                else if (para.size() < 200000) para.push_back({ ch, at });
            }
        }
        if (!para.empty()) { EndPara(0x0D, lastFc); para.clear(); }
        field = 0; codeMask = 0;
        memset(listNum, 0, sizeof(listNum));
    };

    /* Main document story */
    EmitRange(0, ccpText ? ccpText : 0xFFFFFFFFu);

    /* Headers and footers live in the Hdd story (after footnotes). Emit them
       under a light separator so PAGE/DATE fields and running heads are visible
       without interleaving into the body. Cap to keep previews snappy. */
    if (ccpHdd && !r.Full()) {
        const u32 h0 = ccpText + ccpFtn;
        const u32 h1 = h0 + std::min(ccpHdd, 8000u);
        if (h1 > h0) {
            r.Cmd("\\pard\\sa120\\sb240\\b\\fs20 ");
            for (wchar_t ch : std::wstring(L"—— Headers / Footers ——"))
                OfficeRtf::Esc(r.body, ch);
            r.Cmd("\\b0\\par\\n");
            EmitRange(h0, h1);
        }
    }

    if (r.body.empty()) return false;
    out = r.Finish();
    return true;
}

/* ---------- PowerPoint: every slide, text and pictures ---------- */

struct PptRec { u16 vi, type; const u8* body; size_t n; };

static bool PptAt(const std::vector<u8>& d, size_t at, PptRec& r)
{
    if (at > d.size() || d.size() - at < 8) return false;
    r = { R16(&d[at]), R16(&d[at + 2]), d.data() + at + 8, R32(&d[at + 4]) };
    return r.n <= d.size() - at - 8;
}

template<class F>
static void PptTree(const u8* p, size_t n, F&& f, int depth = 0)
{
    size_t i = 0;
    while (depth < 32 && i + 8 <= n) {
        const u16 vi = R16(p + i), type = R16(p + i + 2);
        const size_t cb = R32(p + i + 4);
        if (cb > n - i - 8) break;
        f(vi, type, p + i + 8, cb);
        if ((vi & 0xF) == 0xF) PptTree(p + i + 8, cb, f, depth + 1);
        i += 8 + cb;
    }
}

static void PptPara(OfficeRtf& r, const std::wstring& text, bool title)
{
    /* PowerPoint's master defaults: titles 44 pt, first body level 28 pt —
       the old 18/12 pt looked nothing like the real deck */
    size_t a = 0;
    while (a <= text.size()) {
        size_t b = text.find(L'\n', a);
        if (b == std::wstring::npos) b = text.size();
        if (b > a) {
            r.Cmd(title ? "\\pard\\sa120\\b\\fs88 " : "\\pard\\li360\\fi-240\\sa60\\fs56 \\u8226?\\tab ");
            for (size_t k = a; k < b; ++k) r.Text(text[k]);
            r.Cmd("\\b0\\par\\n");
        }
        a = b + 1;
    }
}

static bool PptRtf(const Cfb& c, std::string& out, int* pageTw, int* marTw, int* slides, int* picsOut = nullptr)
{
    std::vector<u8> d, pics;
    if (!c.Stream(L"PowerPoint Document", d)) return false;
    c.Stream(L"Pictures", pics);

    std::map<u32, u32> persist;            /* id -> stream offset, later edits win */
    std::vector<u32> ids;                  /* slides in show order */
    std::vector<std::vector<std::pair<bool, std::wstring>>> outline;
    std::vector<u32> blips;                /* picture store: offsets into Pictures */
    ids.reserve(64);
    blips.reserve(32);
    long slidePtW = 0;                     /* slide width in points, from DocumentAtom */
    int textType = 1; bool slideList = false;
    for (size_t at = 0; at + 8 <= d.size(); ) {
        PptRec top;
        if (!PptAt(d, at, top)) break;
        if (top.type == 0x1772) {          /* PersistDirectoryAtom */
            for (size_t i = 0; i + 4 <= top.n; ) {
                const u32 head = R32(top.body + i); i += 4;
                const u32 first = head & 0xFFFFF, count = head >> 20;
                for (u32 k = 0; k < count && i + 4 <= top.n; ++k, i += 4) persist[first + k] = R32(top.body + i);
            }
        } else if (top.type == 0x03E8) {   /* Document: slide list and picture store */
            ids.clear(); outline.clear(); blips.clear();
            size_t i = 0;
            while (i + 8 <= top.n) {
                const u16 vi = R16(top.body + i), type = R16(top.body + i + 2);
                const size_t cb = R32(top.body + i + 4);
                if (cb > top.n - i - 8) break;
                const u8* body = top.body + i + 8;
                slideList = type == 0x0FF0 && (vi >> 4) == 0;
                if (type == 0x03E9 && (vi & 0xF) != 0xF && cb >= 8) {
                    /* DocumentAtom: slide width/height in points; a few
                       writers use master units (1/576 in, 8 per point) */
                    const long x = (long)(int)R32(body), y = (long)(int)R32(body + 4);
                    long px = 0;
                    if (x >= 72 && x <= 10080 && y >= 72 && y <= 10080) px = x;
                    else if (x > 10080 && x <= 80640 && y >= 576 && y <= 80640) px = x / 8;
                    if (px) slidePtW = px;
                } else if (slideList) {
                    PptTree(body, cb, [&](u16, u16 t, const u8* b, size_t n) {
                        if (t == 0x03F3 && n >= 4 && ids.size() < 500) { ids.push_back(R32(b)); outline.emplace_back(); textType = 1; }
                        else if (t == 0x0F9F && n >= 4) textType = (int)R32(b);
                        else if ((t == 0x0FA0 || t == 0x0FA8) && !outline.empty()) {
                            std::wstring s;
                            if (t == 0x0FA0) for (size_t k = 0; k + 2 <= n; k += 2) PutCfb(s, R16(b + k));
                            else Cp1252(s, b, n);
                            outline.back().emplace_back(textType == 0 || textType == 6, s);
                        }
                    });
                } else if (type == 0x040B || type == 0xF000) { /* drawing group */
                    PptTree(body, cb, [&](u16, u16 t, const u8* b, size_t n) {
                        if (t == 0xF007 && blips.size() < 4000) blips.push_back(n >= 32 ? R32(b + 28) : 0xFFFFFFFFu);
                    });
                }
                i += 8 + cb;
            }
        }
        at += 8 + top.n;
    }
    if (ids.empty()) return false;

    OfficeRtf r;
    r.picCount = picsOut;
    /* the page mirrors the slide size (20 twips per point), like PowerPoint */
    *pageTw = slidePtW ? (int)std::min(57600L, slidePtW * 20) : 12240;
    *marTw = 720;
    const long maxW = *pageTw - 1440;
    for (size_t s = 0; s < ids.size() && !r.Full(); ++s) {
        /* Canvas-style slide frame (matches PPTX): page break + stage border. */
        if (s) r.Cmd("\\page ");
        r.Cmd("\\pard\\sa80\\brdrt\\brdrs\\brdrw15\\brdrl\\brdrs\\brdrw15\\brdrr\\brdrs\\brdrw15\\brdrb\\brdrs\\brdrw15\\fs16 ");
        r.Num("", (long)(s + 1));
        r.Cmd(" / ");
        r.Num("", (long)ids.size());
        r.Cmd("\\par\\pard\\sa120\n");
        for (const auto& t : outline[s]) PptPara(r, t.second, t.first);

        PptRec slide;
        const auto it = persist.find(ids[s]);
        if (it == persist.end() || !PptAt(d, it->second, slide) || slide.type != 0x03EE) continue;
        std::vector<u32> shown;
        int kind = 1; /* TextHeaderAtom: 0 and 6 are titles */
        /* last ClientAnchor of the current shape: the box in master units
           (1/576 in, so 8 units = 1 point). Field order varies by writer. */
        bool aOk = false;
        short a0 = 0, a1 = 0, a2 = 0, a3 = 0;
        PptTree(slide.body, slide.n, [&](u16 vi, u16 t, const u8* b, size_t n) {
            if (t == 0x0F9F && n >= 4) kind = (int)R32(b);
            else if (t == 0x0FA0 || t == 0x0FA8) { /* free text boxes live in the slide itself */
                std::wstring x;
                if (t == 0x0FA0) for (size_t k = 0; k + 2 <= n; k += 2) PutCfb(x, R16(b + k));
                else Cp1252(x, b, n);
                PptPara(r, x, kind == 0 || kind == 6);
                kind = 1;
            } else if (t == 0xF00A && (vi & 0xF) != 0xF) aOk = false; /* new shape */
            else if (t == 0xF010 && n >= 8 && (vi & 0xF) != 0xF) {    /* ClientAnchor */
                a0 = (short)R16(b); a1 = (short)R16(b + 2);
                a2 = (short)R16(b + 4); a3 = (short)R16(b + 6);
                aOk = true;
            } else if (t == 0xF00B) {          /* shape properties: 0x104 = picture */
                const size_t props = std::min<size_t>(vi >> 4, n / 6);
                for (size_t k = 0; k < props; ++k) {
                    const u16 pid = R16(b + k * 6) & 0x3FFF;
                    if (pid != 0x104 && pid != 0x186) continue; /* picture, or picture fill */
                    const u32 idx = R32(b + k * 6 + 2);
                    if (!idx || idx > blips.size() || blips[idx - 1] >= pics.size()) continue;
                    if (std::find(shown.begin(), shown.end(), idx) != shown.end()) continue;
                    shown.push_back(idx);
                    const size_t off = blips[idx - 1];
                    const u8* img = nullptr; size_t len = 0;
                    if (FindBlip(pics.data() + off, pics.size() - off, img, len)) {
                        /* Real shape size when the anchor is usable: pick the
                           (width, height) pairing whose aspect matches the
                           bitmap — also covers flipped/rotated shapes. */
                        long wTw = 0, hTw = 0;
                        unsigned pw = 0, ph = 0; bool png2 = false;
                        if (aOk && OfficeRtf::ImageSize(img, len, pw, ph, png2) && pw && ph) {
                            const int c1 = abs(a2 - a1), c2 = abs(a3 - a0);
                            const int c3 = abs(a3 - a1), c4 = abs(a2 - a0);
                            const double target = (double)pw / (double)ph;
                            const double da = c2 ? fabs((double)c1 / c2 - target) : 1e9;
                            const double db = c4 ? fabs((double)c3 / c4 - target) : 1e9;
                            const long wU = da <= db ? c1 : c3, hU = da <= db ? c2 : c4;
                            if (wU > 0 && hU > 0) { wTw = wU * 20 / 8; hTw = hU * 20 / 8; }
                        }
                        r.Cmd("\\pard\\qc ");
                        if (r.Picture(img, len, wTw, hTw, maxW)) { if (picsOut) ++*picsOut; r.Cmd("\\par\\n"); }
                    }
                }
            }
        });
    }
    if (slides) *slides = (int)ids.size();
    out = r.Finish();
    return true;
}

bool CfbToRtf(OoxRead read, void* ctx, unsigned long long size, bool presentation,
              std::string& rtf, int* pageTw, int* marTw, int* slides, int* pics)
{
    try {
        Cfb c;
        c.read = read; c.ctx = ctx; c.size = size;
        if (!c.Open()) return false;
        return presentation ? PptRtf(c, rtf, pageTw, marTw, slides, pics)
                            : WordRtf(c, rtf, pageTw, marTw);
    } catch (...) { return false; }
}
