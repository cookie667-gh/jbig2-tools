#include "jbig2_mq_internal.h"
#include "jbig2_workers.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <vector>

namespace jbig2::detail {
namespace {

// Schwellenwerte für den Seiten-Early-Exit
constexpr uint32_t kMinPageInstances   = 32; // Mind. N geclusterte Glyphen auf der Seite
constexpr uint32_t kMinPageMatchPct    = 35; // Trennt Textseiten (44-76%) sauber von Dither-Scans (9-26%)
constexpr uint32_t kMaxPageRefinedPct  = 88; // Max. % Refinement-Instanzen

struct BBox { uint32_t x0 = 0xFFFFFFFFu, y0 = 0xFFFFFFFFu, x1 = 0, y1 = 0, count = 0; };
struct Run  { uint32_t y, x0, x1, label; }; // halb-offen [x0, x1)

struct Glyph {
    uint32_t page_idx, x, y, w, h, black_cnt;
    uint64_t mask;
    std::array<uint64_t, 72> rows{}; // Bit x = Pixel x (1 = schwarz, 0 = weiß)
};

inline int32_t FloorDiv2(int32_t v) { return (v >= 0) ? (v / 2) : ((v - 1) / 2); }
inline uint32_t RowBit(uint64_t r, int x) {
    return (static_cast<unsigned>(x) < 64u) ? static_cast<uint32_t>((r >> x) & 1u) : 0u;
}

// Template-0 Generic Region ohne TPGDON (rollender Kontext über uint64_t-Zeilen)
void EncodeSymbolBitmapT0(MqEncoder& mq, uint8_t* gb_ctx, const Glyph& g) {
    for (uint32_t y = 0; y < g.h; ++y) {
        const uint64_t r0 = g.rows[y];
        const uint64_t r1 = (y >= 1) ? g.rows[y - 1] : 0u;
        const uint64_t r2 = (y >= 2) ? g.rows[y - 2] : 0u;

        uint32_t c2 = (RowBit(r2, 0) << 2) | (RowBit(r2, 1) << 1) | RowBit(r2, 2);
        uint32_t c1 = (RowBit(r1, 0) << 3) | (RowBit(r1, 1) << 2) | (RowBit(r1, 2) << 1) | RowBit(r1, 3);
        uint32_t c0 = 0;

        for (uint32_t x = 0; x < g.w; ++x) {
            const int d = static_cast<int>((r0 >> x) & 1u);
            mq.EncodeBit(gb_ctx, ((c2 & 0x1Fu) << 11) | ((c1 & 0x7Fu) << 4) | (c0 & 0x0Fu), d);
            c2 = ((c2 << 1) | RowBit(r2, static_cast<int>(x) + 3)) & 0x1Fu;
            c1 = ((c1 << 1) | RowBit(r1, static_cast<int>(x) + 4)) & 0x7Fu;
            c0 = ((c0 << 1) | static_cast<uint32_t>(d)) & 0x0Fu;
        }
    }
}

// ITU-T T.88 6.3.5.3 Figure 13: GRRD Template 1 (10-Bit Kontext, 0 AT-Bytes, 100 % verlustfrei)
void EncodeRefinementT1(MqEncoder& mq, uint8_t* gr_ctx, const Glyph& cur, const Glyph& ref,
                        int ref_dx, int ref_dy) {
    const int rh = static_cast<int>(ref.h);
    for (int y = 0; y < static_cast<int>(cur.h); ++y) {
        const uint64_t c0 = cur.rows[y];
        const uint64_t cp = (y > 0) ? cur.rows[y - 1] : 0u;
        const int ry = y - ref_dy;
        const uint64_t ru = (ry - 1 >= 0 && ry - 1 < rh) ? ref.rows[ry - 1] : 0u;
        const uint64_t rm = (ry     >= 0 && ry     < rh) ? ref.rows[ry]     : 0u;
        const uint64_t rd = (ry + 1 >= 0 && ry + 1 < rh) ? ref.rows[ry + 1] : 0u;

        for (int x = 0; x < static_cast<int>(cur.w); ++x) {
            const int rx = x - ref_dx;
            uint32_t cx = 0;
            cx |= RowBit(cp, x - 1) << 9;
            cx |= RowBit(cp, x)     << 8;
            cx |= RowBit(cp, x + 1) << 7;
            cx |= RowBit(c0, x - 1) << 6;
            cx |= RowBit(ru, rx)     << 5;
            cx |= RowBit(rm, rx - 1) << 4;
            cx |= RowBit(rm, rx)     << 3;
            cx |= RowBit(rm, rx + 1) << 2;
            cx |= RowBit(rd, rx)     << 1;
            cx |= RowBit(rd, rx + 1);
            mq.EncodeBit(gr_ctx, cx, static_cast<int>((c0 >> x) & 1u));
        }
    }
}

// Ultra-schneller 64-Bit-Zeilen-Hamming-Abstand inkl. ±1/±2 px Shift
inline uint32_t HammingShift(const Glyph& a, const Glyph& b, int ref_dx, int ref_dy, uint32_t limit) {
    uint32_t d = 0;
    const int bh = static_cast<int>(b.h);
    for (int y = 0; y < static_cast<int>(a.h); ++y) {
        const int ry = y - ref_dy;
        const uint64_t rb = (ry >= 0 && ry < bh) ? b.rows[ry] : 0u;
        const uint64_t bs = (ref_dx >= 0) ? ((rb << ref_dx) & a.mask) : ((rb >> -ref_dx) & a.mask);
        d += static_cast<uint32_t>(std::popcount(a.rows[y] ^ bs));
        if (d > limit) return d;
    }
    return d;
}

// 64-Bit-Bitmasken-Floodfill: zaehlt umschlossene weisse Loecher (>= 2 px) fuer Topologie-Schutz
uint8_t CountHoles(const Glyph& g) {
    if (g.w < 3 || g.h < 3) return 0;
    std::array<uint64_t, 72> white{};
    std::array<uint64_t, 72> ext{};
    const uint64_t border_x = 1ULL | (1ULL << (g.w - 1u));
    for (uint32_t y = 0; y < g.h; ++y) {
        white[y] = (~g.rows[y]) & g.mask;
        ext[y] = (y == 0 || y + 1u == g.h) ? white[y] : (white[y] & border_x);
    }
    auto expandRow = [](uint64_t m, uint64_t dom) {
        for (;;) {
            const uint64_t next = (m | (m << 1) | (m >> 1)) & dom;
            if (next == m) return m;
            m = next;
        }
    };
    auto flood = [&](std::array<uint64_t, 72>& mask, const std::array<uint64_t, 72>& dom) {
        bool changed = true;
        while (changed) {
            changed = false;
            for (uint32_t y = 0; y < g.h; ++y) {
                uint64_t m = mask[y];
                if (y > 0) m |= mask[y - 1];
                if (y + 1u < g.h) m |= mask[y + 1];
                m &= dom[y];
                if (m != mask[y]) {
                    m = expandRow(m, dom[y]);
                    if (m != mask[y]) { mask[y] = m; changed = true; }
                }
            }
            for (int y = static_cast<int>(g.h) - 1; y >= 0; --y) {
                uint64_t m = mask[y];
                if (y > 0) m |= mask[y - 1];
                if (y + 1 < static_cast<int>(g.h)) m |= mask[y + 1];
                m &= dom[y];
                if (m != mask[y]) {
                    m = expandRow(m, dom[y]);
                    if (m != mask[y]) { mask[y] = m; changed = true; }
                }
            }
        }
    };
    for (uint32_t y = 0; y < g.h; ++y) ext[y] = expandRow(ext[y], white[y]);
    flood(ext, white);

    std::array<uint64_t, 72> rem{};
    uint64_t any_rem = 0;
    for (uint32_t y = 0; y < g.h; ++y) {
        rem[y] = white[y] & ~ext[y];
        any_rem |= rem[y];
    }
    if (!any_rem) return 0;

    uint8_t holes = 0;
    for (uint32_t sy = 0; sy < g.h; ++sy) {
        while (rem[sy]) {
            std::array<uint64_t, 72> comp{};
            comp[sy] = expandRow(rem[sy] & (~rem[sy] + 1ULL), rem[sy]);
            flood(comp, rem);
            uint32_t area = 0;
            for (uint32_t y = 0; y < g.h; ++y) {
                if (comp[y]) {
                    area += static_cast<uint32_t>(std::popcount(comp[y]));
                    rem[y] &= ~comp[y];
                }
            }
            if (area >= 2u && holes < 15u) ++holes;
        }
    }
    return holes;
}

// 4-stufiger LossySafe-Matcher: kein 2x2-XOR-Block, kein 3x3-Cluster (>=4 px), inkl. Ueberhang
bool IsLossySafeMatch(const Glyph& g, const Glyph& p, int ref_dx, int ref_dy,
                      uint32_t max_diff, uint32_t& out_dist) {
    const int ox = (ref_dx < 0) ? -ref_dx : 0;
    const int px_shift = ref_dx + ox;
    if (static_cast<int>(g.w) + ox > 64 || static_cast<int>(p.w) + px_shift > 64) return false;

    const int y_min = std::min(0, ref_dy);
    const int y_max = std::max(static_cast<int>(g.h), static_cast<int>(p.h) + ref_dy);
    uint32_t total = 0;
    uint64_t prev_h2 = 0;
    uint64_t r0 = 0, r1 = 0; uint32_t p0 = 0, p1 = 0;

    auto check3x3 = [](uint64_t a, uint64_t b, uint64_t c) -> bool {
        uint64_t cand = a | b | c;
        while (cand) {
            const uint32_t x = static_cast<uint32_t>(std::countr_zero(cand));
            cand &= cand - 1ULL;
            const uint64_t m3 = (x == 0) ? 3ULL : ((x >= 63u) ? (3ULL << 62) : (7ULL << (x - 1u)));
            const uint32_t cnt = static_cast<uint32_t>(
                std::popcount(a & m3) + std::popcount(b & m3) + std::popcount(c & m3));
            if (cnt >= 5u) return false;
        }
        return true;
    };

    for (int y = y_min; y < y_max; ++y) {
        const uint64_t ga = (y >= 0 && y < static_cast<int>(g.h)) ? (g.rows[y] << ox) : 0ULL;
        const int py = y - ref_dy;
        const uint64_t ps = (py >= 0 && py < static_cast<int>(p.h)) ? (p.rows[py] << px_shift) : 0ULL;
        const uint64_t xr = ga ^ ps;

        const uint32_t pc = static_cast<uint32_t>(std::popcount(xr)); total += pc;
        if (total > max_diff) return false;

        const uint64_t h2 = xr & (xr >> 1);
        if (h2 & prev_h2) return false;
        prev_h2 = h2;

        if (p0 + p1 + pc >= 5u && !check3x3(r0, r1, xr)) return false;
        r0 = r1; r1 = xr; p0 = p1; p1 = pc;
    }
    if (p0 + p1 >= 5u && !check3x3(r0, r1, 0ULL)) return false;
    out_dist = total;
    return true;
}

bool IsDitherLikeRow(uint32_t width, size_t runs, uint32_t singletons) {
    return width >= 256u && uint64_t(singletons) * 100u > uint64_t(width) * 8u &&
           uint64_t(singletons) * 100u >= uint64_t(runs) * 45u;
}

bool IsDitherLikeRow(const Bitmap1bppView& bmp, uint32_t y) {
    const uint8_t* row = bmp.pixels + size_t(y) * bmp.stride;
    const uint32_t bytes = (bmp.width + 7) / 8;
    const unsigned tail = 0xffu & (0xffu << ((8 - bmp.width % 8) % 8));
    const auto black_byte = [&](uint32_t x) {
        return static_cast<unsigned>(row[x] ^ 0xff) & (x + 1 == bytes ? tail : 0xffu);
    };
    unsigned prev = 0, current = black_byte(0);
    uint32_t runs = 0, singletons = 0;
    for (uint32_t x = 0; x < bytes; ++x) {
        const unsigned next = x + 1 < bytes ? black_byte(x + 1) : 0;
        const unsigned left = (current >> 1) | ((prev & 1u) << 7);
        const unsigned right = (current << 1) | (next >> 7);
        const unsigned starts = current & ~left;
        runs += std::popcount(starts);
        singletons += std::popcount(starts & ~right);
        prev = current;
        current = next;
    }
    return IsDitherLikeRow(bmp.width, runs, singletons);
}

bool CanSkipGlyphExtraction(const Bitmap1bppView& bmp) {
    if (bmp.width < 256u) return false;
    const uint32_t samples = std::min(bmp.height, 16u);
    uint32_t noisy = 0;
    for (uint32_t i = 0; i < samples; ++i) {
        const auto row = static_cast<uint32_t>(uint64_t(2 * i + 1) * bmp.height / (2 * samples));
        noisy += IsDitherLikeRow(bmp, row);
    }
    if (noisy * 2u < samples) return false;

    // The sample only triggers this check. A skip needs the same strict
    // majority as the check in the run-labeling pass below.
    noisy = 0;
    for (uint32_t y = 0; y < bmp.height; ++y) {
        noisy += IsDitherLikeRow(bmp, y);
        if (noisy > bmp.height / 2) return true;
        if (noisy + (bmp.height - y - 1) <= bmp.height / 2) return false;
    }
    return false;
}

// Run-Length-basiertes 4-Connected-Component-Labeling ohne Vollbild-Label-Array
void ExtractGlyphsForPage(const Bitmap1bppView& bmp, uint32_t page_idx,
                          std::vector<Run>& runs, std::vector<Glyph>& out) {
    const uint32_t w = bmp.width, h = bmp.height;
    runs.clear();
    if (CanSkipGlyphExtraction(bmp)) return;
    if (runs.capacity() < 65536) runs.reserve(65536);

    std::vector<uint32_t> parent(1, 0);
    std::vector<BBox> boxes(1);
    parent.reserve(8192);
    boxes.reserve(8192);

    auto find = [&](uint32_t x) {
        while (parent[x] != x) { parent[x] = parent[parent[x]]; x = parent[x]; }
        return x;
    };
    auto unite = [&](uint32_t a, uint32_t b) {
        a = find(a); b = find(b);
        if (a != b) { if (a < b) parent[b] = a; else parent[a] = b; }
    };

    const uint32_t full_bytes = w >> 3;
    const uint32_t rem_bits = w & 7u;
    const uint32_t byte_cnt = full_bytes + (rem_bits ? 1u : 0u);
    const uint8_t tail_mask = rem_bits ? static_cast<uint8_t>(0xFFu << (8u - rem_bits)) : 0u;

    size_t prev_beg = 0, prev_end = 0;
    uint32_t dither_rows = 0;

    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* prow = bmp.pixels + static_cast<size_t>(y) * bmp.stride;
        const size_t cur_beg = runs.size();
        bool in_run = false;
        uint32_t run_x0 = 0;

        for (uint32_t bx = 0; bx < byte_cnt; ++bx) {
            uint8_t inv = static_cast<uint8_t>(~prow[bx]);
            if (bx == full_bytes) inv &= tail_mask;

            if (inv == 0u) {
                if (in_run) {
                    runs.push_back({y, run_x0, bx << 3, 0});
                    in_run = false;
                }
                continue;
            }
            if (inv == 0xFFu && bx < full_bytes) {
                if (!in_run) {
                    in_run = true;
                    run_x0 = bx << 3;
                }
                continue;
            }

            const uint32_t bits_in_byte = (bx < full_bytes) ? 8u : rem_bits;
            uint32_t b = 0;
            while (b < bits_in_byte) {
                const uint8_t shifted = static_cast<uint8_t>(inv << b);
                if (!in_run) {
                    if (shifted == 0u) break;
                    const uint32_t z = static_cast<uint32_t>(std::countl_zero(shifted));
                    b += z;
                    if (b >= bits_in_byte) break;
                    in_run = true;
                    run_x0 = (bx << 3) + b;
                } else {
                    const uint32_t o = static_cast<uint32_t>(std::countl_one(shifted));
                    if (b + o >= bits_in_byte) break;
                    b += o;
                    runs.push_back({y, run_x0, (bx << 3) + b, 0});
                    in_run = false;
                }
            }
        }
        if (in_run) {
            runs.push_back({y, run_x0, w, 0});
        }

        const size_t cur_end = runs.size();
        uint32_t row_1px = 0;
        for (size_t ci = cur_beg; ci < cur_end; ++ci) {
            if (runs[ci].x1 - runs[ci].x0 == 1u) row_1px++;
        }
        if (IsDitherLikeRow(w, cur_end - cur_beg, row_1px)) {
            if (++dither_rows > h / 2) {
                return; // >50% der Gesamthoehe sind reine Dither-/Rauschzeilen
            }
        }
        size_t pi = prev_beg;
        for (size_t ci = cur_beg; ci < cur_end; ++ci) {
            Run& cr = runs[ci];
            while (pi < prev_end && runs[pi].x1 <= cr.x0) ++pi;

            uint32_t id = 0;
            size_t pj = pi;
            while (pj < prev_end && runs[pj].x0 < cr.x1) {
                const uint32_t pl = runs[pj].label;
                if (id == 0) {
                    id = pl;
                } else if (id != pl) {
                    unite(id, pl);
                    if (pl < id) id = pl;
                }
                ++pj;
            }
            if (pj > pi) pi = pj - 1;

            if (id == 0) {
                id = static_cast<uint32_t>(parent.size());
                parent.push_back(id);
                boxes.push_back({cr.x0, y, cr.x1 - 1u, y, cr.x1 - cr.x0});
            } else {
                BBox& b = boxes[id];
                if (cr.x0 < b.x0) b.x0 = cr.x0;
                if (cr.x1 - 1u > b.x1) b.x1 = cr.x1 - 1u;
                if (y > b.y1) b.y1 = y;
                b.count += (cr.x1 - cr.x0);
            }
            cr.label = id;
        }
        prev_beg = cur_beg;
        prev_end = cur_end;
    }

    // Root-Kompression & O(Komponenten)-BBox-Merge
    for (uint32_t i = 1; i < parent.size(); ++i) {
        const uint32_t r = parent[parent[i]];
        parent[i] = r;
        if (r != i && boxes[i].count > 0) {
            BBox& dst = boxes[r];
            const BBox& src = boxes[i];
            if (src.x0 < dst.x0) dst.x0 = src.x0;
            if (src.x1 > dst.x1) dst.x1 = src.x1;
            if (src.y0 < dst.y0) dst.y0 = src.y0;
            if (src.y1 > dst.y1) dst.y1 = src.y1;
            dst.count += src.count;
            boxes[i].count = 0;
        }
    }

    // Überlebende Buchstaben-Kandidaten voranlegen
    std::vector<uint32_t> root_to_out(boxes.size(), 0xFFFFFFFFu);
    for (uint32_t r = 1; r < boxes.size(); ++r) {
        const BBox& b = boxes[r];
        if (b.count < 22) continue;
        const uint32_t bw = b.x1 - b.x0 + 1;
        const uint32_t bh = b.y1 - b.y0 + 1;
        if (bw < 6 || bw > 64 || bh < 8 || bh > 72 || bw * bh < 72) continue;

        root_to_out[r] = static_cast<uint32_t>(out.size());
        out.push_back(Glyph{
            page_idx, b.x0, b.y0, bw, bh, b.count,
            (bw == 64u) ? ~uint64_t{0} : ((uint64_t{1} << bw) - 1u), {}
        });
    }

    // Einziger linearer Pass über alle Runs: 64-Bit-Zeilenmasken in O(1) setzen
    for (const Run& r : runs) {
        const uint32_t oi = root_to_out[parent[r.label]];
        if (oi == 0xFFFFFFFFu) continue;
        Glyph& g = out[oi];
        const uint32_t shift = r.x0 - g.x;
        const uint32_t len = r.x1 - r.x0;
        const uint64_t m = (len == 64u) ? ~uint64_t{0} : (((uint64_t{1} << len) - 1u) << shift);
        g.rows[r.y - g.y] |= m;
    }
}

} // namespace

DocumentSymbolPlan BuildDocumentSymbolPlan(std::span<const Bitmap1bppView> pages, bool lossy_safe, size_t budget) {
    DocumentSymbolPlan plan;
    if (pages.empty()) return plan;

    // 1. Parallele Run-Length-CCL-Extraktion pro Seite (mit thread-lokalem Runs-Puffer)
    std::vector<std::vector<Glyph>> page_glyphs(pages.size());
    ParallelForWithScratch(pages.size(), budget, [&] {
        return [&, runs = std::vector<Run>{}](size_t p) mutable {
            page_glyphs[p].reserve(1500);
            ExtractGlyphsForPage(pages[p], static_cast<uint32_t>(p), runs, page_glyphs[p]);
        };
    });

    // Deterministisches Zusammenführen in strikter Seitenreihenfolge
    std::vector<uint32_t> page_total_glyphs(pages.size(), 0);
    size_t total_glyph_cnt = 0;
    for (size_t p = 0; p < pages.size(); ++p) {
        page_total_glyphs[p] = static_cast<uint32_t>(page_glyphs[p].size());
        total_glyph_cnt += page_glyphs[p].size();
    }
    if (total_glyph_cnt < 12) return plan;

    std::vector<Glyph> glyphs;
    glyphs.reserve(total_glyph_cnt);
    for (size_t p = 0; p < pages.size(); ++p) {
        glyphs.insert(glyphs.end(), page_glyphs[p].begin(), page_glyphs[p].end());
        page_glyphs[p].clear();
        page_glyphs[p].shrink_to_fit();
    }
    // 2. Symbol-Clustering über alle Seiten
    struct Member { uint32_t glyph_idx; bool refined; int8_t rdx; int8_t rdy; };
    struct Group { uint32_t proto_idx; std::vector<Member> members; uint32_t exact_cnt = 1; };
    std::vector<Group> groups;
    groups.reserve(glyphs.size() / 2 + 16);

    std::vector<std::vector<uint32_t>> buckets(73 * 65);
    auto bidx = [](uint32_t w, uint32_t h) { return h * 65u + w; };
    constexpr std::array<std::pair<int8_t, int8_t>, 4> kExtraShifts = {{{-1,0}, {1,0}, {0,-1}, {0,1}}};

    std::vector<uint8_t> glyph_holes;
    if (lossy_safe) {
        glyph_holes.resize(glyphs.size());
        ParallelFor((glyphs.size() + 255u) / 256u, budget, [&](size_t blk) { const size_t s = blk * 256u, e = std::min(glyphs.size(), s + 256u); for (size_t hi = s; hi < e; ++hi) glyph_holes[hi] = (glyphs[hi].w >= 10u && glyphs[hi].h >= 12u) ? CountHoles(glyphs[hi]) : 0u; });
    }

    for (uint32_t i = 0; i < glyphs.size(); ++i) {
        const Glyph& g = glyphs[i];
        const bool small_exact_only = lossy_safe && (g.w < 10u || g.h < 12u);
        const uint32_t max_diff = small_exact_only ? 0u :
            (lossy_safe ? std::min<uint32_t>(32u, std::max<uint32_t>(4u, (g.w * g.h) / 12u))
                        : std::min<uint32_t>(14u, std::max<uint32_t>(2u, (g.w * g.h) / 16u)));
        uint32_t best_gid = 0xFFFFFFFFu;
        uint32_t best_dist = max_diff + 1u;
        int8_t best_rdx = 0, best_rdy = 0;

        const uint32_t h_lo = (g.h > 8) ? g.h - 1 : g.h;
        const uint32_t h_hi = (g.h < 72) ? g.h + 1 : g.h;
        const uint32_t w_lo = (g.w > 6) ? g.w - 1 : g.w;
        const uint32_t w_hi = (g.w < 64) ? g.w + 1 : g.w;

        for (uint32_t bh = h_lo; bh <= h_hi && best_dist > 0; ++bh) {
            for (uint32_t bw = w_lo; bw <= w_hi && best_dist > 0; ++bw) {
                for (uint32_t gid : buckets[bidx(bw, bh)]) {
                    const uint32_t pidx = groups[gid].proto_idx;
                    const Glyph& p = glyphs[pidx];
                    const bool pair_exact_only = small_exact_only || (lossy_safe && (p.w < 10u || p.h < 12u));
                    if (pair_exact_only && (p.w != g.w || p.h != g.h)) continue;
                    if (lossy_safe && glyph_holes[i] != glyph_holes[pidx]) continue;
                    const uint32_t cnt_diff = (g.black_cnt > p.black_cnt) ? (g.black_cnt - p.black_cnt) : (p.black_cnt - g.black_cnt);
                    if (cnt_diff >= best_dist) continue;

                    const int base_dx = FloorDiv2(static_cast<int32_t>(g.w) - static_cast<int32_t>(p.w));
                    const int base_dy = FloorDiv2(static_cast<int32_t>(g.h) - static_cast<int32_t>(p.h));
                    if (!lossy_safe) {
                        const uint32_t d0 = HammingShift(g, p, base_dx, base_dy, std::max(best_dist - 1u, max_diff * 2u));
                        if (d0 < best_dist) {
                            best_dist = d0; best_gid = gid; best_rdx = 0; best_rdy = 0;
                            if (d0 == 0) break;
                        }
                        if (d0 <= max_diff * 2u && best_dist > 1u) {
                            for (auto [sdx, sdy] : kExtraShifts) {
                                const uint32_t d = HammingShift(g, p, base_dx + sdx, base_dy + sdy, best_dist - 1u);
                                if (d < best_dist) {
                                    best_dist = d; best_gid = gid; best_rdx = sdx; best_rdy = sdy;
                                    if (d == 0) break;
                                }
                            }
                        }
                    } else {
                        auto fitsPage = [&](int dx, int dy) { const int32_t nx = static_cast<int32_t>(g.x) + dx, ny = static_cast<int32_t>(g.y) + dy; return nx >= 0 && ny >= 0 && nx + static_cast<int32_t>(p.w) <= static_cast<int32_t>(pages[g.page_idx].width) && ny + static_cast<int32_t>(p.h) <= static_cast<int32_t>(pages[g.page_idx].height); }; if (pair_exact_only) { if (std::memcmp(g.rows.data(), p.rows.data(), g.h * sizeof(uint64_t)) == 0) { best_dist = 0; best_gid = gid; best_rdx = 0; best_rdy = 0; break; } continue; } uint32_t d0 = 0; if (fitsPage(base_dx, base_dy) && IsLossySafeMatch(g, p, base_dx, base_dy, best_dist - 1u, d0)) {
                            best_dist = d0; best_gid = gid; best_rdx = 0; best_rdy = 0;
                            if (d0 == 0) break;
                        }
                        if (!pair_exact_only && best_dist > 1u) {
                            const uint32_t coarse = HammingShift(g, p, base_dx, base_dy, max_diff * 2u);
                            if (coarse <= max_diff * 2u) {
                                for (auto [sdx, sdy] : kExtraShifts) {
                                    uint32_t d = 0;
                                    if (fitsPage(base_dx + sdx, base_dy + sdy) && IsLossySafeMatch(g, p, base_dx + sdx, base_dy + sdy, best_dist - 1u, d)) {
                                        best_dist = d; best_gid = gid; best_rdx = sdx; best_rdy = sdy;
                                        if (d == 0) break;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        if (best_gid != 0xFFFFFFFFu) {
            const Glyph& p = glyphs[groups[best_gid].proto_idx];
            const bool is_exact = (best_dist == 0 && p.w == g.w && p.h == g.h && best_rdx == 0 && best_rdy == 0);
            groups[best_gid].members.push_back({i, !is_exact, best_rdx, best_rdy});
            if (is_exact) groups[best_gid].exact_cnt++;
        } else {
            const uint32_t gid = static_cast<uint32_t>(groups.size());
            groups.push_back({i, {{i, false, 0, 0}}, 1});
            buckets[bidx(g.w, g.h)].push_back(gid);
        }
    }
    // 3. Early-Exit pro Seite direkt nach dem Clustering
    std::vector<uint32_t> cand_groups;
    cand_groups.reserve(groups.size());
    std::vector<uint32_t> page_matched(pages.size(), 0);
    std::vector<uint32_t> page_refined(pages.size(), 0);

    for (uint32_t gi = 0; gi < groups.size(); ++gi) {
        const auto& grp = groups[gi];
        if (grp.members.size() >= 3 || (grp.members.size() == 2 && (lossy_safe || grp.exact_cnt == 2))) {
            cand_groups.push_back(gi);
            for (const Member& m : grp.members) {
                const uint32_t p = glyphs[m.glyph_idx].page_idx;
                page_matched[p]++;
                if (m.refined) page_refined[p]++;
            }
        }
    }
    if (cand_groups.size() < 2) return plan;

    std::vector<uint8_t> page_active(pages.size(), 0);
    uint32_t active_page_cnt = 0;
    for (size_t p = 0; p < pages.size(); ++p) {
        if (page_matched[p] < kMinPageInstances) continue;
        if (page_total_glyphs[p] == 0) continue;
        if (page_matched[p] * 100u < page_total_glyphs[p] * kMinPageMatchPct) continue;
        if (!lossy_safe && page_refined[p] * 100u > page_matched[p] * kMaxPageRefinedPct) continue;
        page_active[p] = 1;
        active_page_cnt++;
    }
    if (active_page_cnt == 0) return plan;

    // 4. Bereinigtes Global-Dict: nur Gruppen behalten, die auf aktiven Seiten tragen
    std::vector<uint32_t> active_groups;
    active_groups.reserve(cand_groups.size());
    uint32_t total_instances = 0;
    for (uint32_t gi : cand_groups) {
        const auto& grp = groups[gi];
        uint32_t act_cnt = 0;
        uint32_t act_exact = 0;
        for (const Member& m : grp.members) {
            if (page_active[glyphs[m.glyph_idx].page_idx]) {
                act_cnt++;
                if (!m.refined) act_exact++;
            }
        }
        if (act_cnt >= 3 || (act_cnt == 2 && (lossy_safe || act_exact == 2))) {
            active_groups.push_back(gi);
            total_instances += act_cnt;
        }
    }
    if (active_groups.size() < 2 || total_instances < 20) return plan;

    std::sort(active_groups.begin(), active_groups.end(), [&](uint32_t a, uint32_t b) {
        const Glyph& ga = glyphs[groups[a].proto_idx];
        const Glyph& gb = glyphs[groups[b].proto_idx];
        return (ga.h != gb.h) ? (ga.h < gb.h) : (ga.w < gb.w);
    });

    struct Instance { uint32_t x, y_bot, w, sym_id, glyph_idx; bool refined; int8_t rdx, rdy; };
    std::vector<std::vector<Instance>> page_insts(pages.size());
    std::vector<uint32_t> dict_proto_indices;
    dict_proto_indices.reserve(active_groups.size());

    for (uint32_t sym_id = 0; sym_id < active_groups.size(); ++sym_id) {
        const Group& grp = groups[active_groups[sym_id]];
        dict_proto_indices.push_back(grp.proto_idx);
        for (const Member& m : grp.members) {
            const Glyph& g = glyphs[m.glyph_idx];
            if (!page_active[g.page_idx]) continue;
            page_insts[g.page_idx].push_back({g.x, g.y + g.h - 1u, g.w, sym_id, m.glyph_idx, m.refined, m.rdx, m.rdy});
        }
    }

    // Aktive Seiten final bestimmen (sequenziell -> kein vector<bool>-Data-Race!)
    std::vector<size_t> active_pages;
    active_pages.reserve(active_page_cnt);
    plan.text_payloads.resize(pages.size());
    plan.residuals.resize(pages.size());
    plan.page_has_text.assign(pages.size(), false);
    for (size_t p = 0; p < pages.size(); ++p) {
        if (page_active[p] && page_insts[p].size() >= 8) {
            plan.page_has_text[p] = true;
            active_pages.push_back(p);
        }
    }
    if (active_pages.empty()) return plan;

    // 5. Globales Symbol Dictionary (Segment 0 Payload)
    const uint32_t num_syms = static_cast<uint32_t>(dict_proto_indices.size());
    std::vector<uint8_t> gb_ctx(65536, 0);
    ArithIntCtx iadh, iadw, iaex;
    MqEncoder mq_sd(num_syms * 16 + 256);

    uint32_t hc_height = 0;
    size_t idx = 0;
    while (idx < num_syms) {
        const uint32_t h_cur = glyphs[dict_proto_indices[idx]].h;
        iadh.Encode(mq_sd, static_cast<int32_t>(h_cur - hc_height));
        hc_height = h_cur;
        uint32_t sym_w = 0;
        while (idx < num_syms && glyphs[dict_proto_indices[idx]].h == hc_height) {
            const Glyph& g = glyphs[dict_proto_indices[idx]];
            iadw.Encode(mq_sd, static_cast<int32_t>(g.w) - static_cast<int32_t>(sym_w));
            sym_w = g.w;
            EncodeSymbolBitmapT0(mq_sd, gb_ctx.data(), g);
            ++idx;
        }
        iadw.EncodeOOB(mq_sd);
    }
    iaex.Encode(mq_sd, 0);
    iaex.Encode(mq_sd, static_cast<int32_t>(num_syms));
    const auto sd_bytes = mq_sd.Finish();

    plan.dict_payload.reserve(18u + sd_bytes.size());
    PushBE16(plan.dict_payload, 0x0000);
    const int8_t sdat[8] = { 3, -1, -3, -1, 2, -2, -2, -2 };
    for (int8_t v : sdat) plan.dict_payload.push_back(static_cast<uint8_t>(v));
    PushBE32(plan.dict_payload, num_syms);
    PushBE32(plan.dict_payload, num_syms);
    plan.dict_payload.insert(plan.dict_payload.end(), sd_bytes.begin(), sd_bytes.end());
    // 6. Parallele Text Regions & Residual-Bitmaps für aktive Seiten
    constexpr int32_t kStrips = 8;
    ParallelFor(active_pages.size(), budget, [&](size_t ap_idx) {
        const size_t p = active_pages[ap_idx];
        auto& insts = page_insts[p];

        plan.residuals[p].assign(pages[p].pixels, pages[p].pixels + static_cast<size_t>(pages[p].stride) * pages[p].height);
        for (const Instance& inst : insts) {
            const Glyph& g = glyphs[inst.glyph_idx];
            for (uint32_t yy = 0; yy < g.h; ++yy) {
                uint8_t* dst = plan.residuals[p].data() + static_cast<size_t>(g.y + yy) * pages[p].stride;
                uint64_t bits = g.rows[yy];
                while (bits) {
                    const uint32_t xx = static_cast<uint32_t>(std::countr_zero(bits));
                    bits &= bits - 1u;
                    const uint32_t px = g.x + xx;
                    dst[px >> 3] |= static_cast<uint8_t>(1u << (7u - (px & 7u)));
                }
            }
        }

        if (lossy_safe) {
            for (Instance& inst : insts) {
                const Glyph& cur = glyphs[inst.glyph_idx];
                const Glyph& ref = glyphs[dict_proto_indices[inst.sym_id]];
                const int32_t dx = FloorDiv2(static_cast<int32_t>(cur.w) - static_cast<int32_t>(ref.w)) + inst.rdx;
                const int32_t dy = FloorDiv2(static_cast<int32_t>(cur.h) - static_cast<int32_t>(ref.h)) + inst.rdy;
                const int32_t max_x = std::max<int32_t>(0, static_cast<int32_t>(pages[p].width) - static_cast<int32_t>(ref.w));
                const int32_t max_y = std::max<int32_t>(0, static_cast<int32_t>(pages[p].height) - static_cast<int32_t>(ref.h));
                const int32_t nx = std::clamp<int32_t>(static_cast<int32_t>(cur.x) + dx, 0, max_x);
                const int32_t ny = std::clamp<int32_t>(static_cast<int32_t>(cur.y) + dy, 0, max_y);
                inst.x = static_cast<uint32_t>(nx);
                inst.y_bot = static_cast<uint32_t>(ny + static_cast<int32_t>(ref.h) - 1);
                inst.w = ref.w;
                inst.refined = false;
            }
        }

        std::sort(insts.begin(), insts.end(), [](const Instance& a, const Instance& b) {
            const uint32_t sa = a.y_bot / kStrips, sb = b.y_bot / kStrips;
            if (sa != sb) return sa < sb;
            return (a.x != b.x) ? (a.x < b.x) : (a.y_bot < b.y_bot);
        });

        ArithIntCtx iadt, iafs, iads, iait, iari, iardw, iardh, iardx, iardy;
        ArithIaidCtx iaid(num_syms);
        std::array<uint8_t, 1024> gr_ctx{};
        MqEncoder mq_tr(insts.size() * 8 + 256);

        auto emitInstance = [&](const Instance& inst, int32_t strip_y0) {
            iait.Encode(mq_tr, static_cast<int32_t>(inst.y_bot) - strip_y0);
            iaid.Encode(mq_tr, inst.sym_id);
            if (lossy_safe) return;
            iari.Encode(mq_tr, inst.refined ? 1 : 0);
            if (inst.refined) {
                const Glyph& cur = glyphs[inst.glyph_idx];
                const Glyph& ref = glyphs[dict_proto_indices[inst.sym_id]];
                const int32_t dw = static_cast<int32_t>(cur.w) - static_cast<int32_t>(ref.w);
                const int32_t dh = static_cast<int32_t>(cur.h) - static_cast<int32_t>(ref.h);
                iardw.Encode(mq_tr, dw);
                iardh.Encode(mq_tr, dh);
                iardx.Encode(mq_tr, inst.rdx);
                iardy.Encode(mq_tr, inst.rdy);
                EncodeRefinementT1(mq_tr, gr_ctx.data(), cur, ref,
                                   FloorDiv2(dw) + inst.rdx, FloorDiv2(dh) + inst.rdy);
            }
        };

        iadt.Encode(mq_tr, 0);
        int32_t strip_idx = 0, firsts = 0;
        size_t ii = 0;
        while (ii < insts.size()) {
            const int32_t cur_strip = static_cast<int32_t>(insts[ii].y_bot / kStrips);
            iadt.Encode(mq_tr, cur_strip - strip_idx);
            strip_idx = cur_strip;
            const int32_t strip_y0 = cur_strip * kStrips;

            const Instance& first = insts[ii++];
            const int32_t dfs = static_cast<int32_t>(first.x) - firsts;
            iafs.Encode(mq_tr, dfs);
            firsts += dfs;
            int32_t curs = firsts;
            emitInstance(first, strip_y0);
            curs += static_cast<int32_t>(first.w) - 1;

            while (ii < insts.size() && static_cast<int32_t>(insts[ii].y_bot / kStrips) == cur_strip) {
                const Instance& inst = insts[ii++];
                iads.Encode(mq_tr, static_cast<int32_t>(inst.x) - curs);
                curs = static_cast<int32_t>(inst.x);
                emitInstance(inst, strip_y0);
                curs += static_cast<int32_t>(inst.w) - 1;
            }
            iads.EncodeOOB(mq_tr);
        }
        const auto tr_bytes = mq_tr.Finish();

        auto& tp = plan.text_payloads[p];
        tp.reserve(23u + tr_bytes.size());
        PushBE32(tp, pages[p].width); PushBE32(tp, pages[p].height);
        PushBE32(tp, 0); PushBE32(tp, 0);
        tp.push_back(0x00);    // CombOp = OR
        PushBE16(tp, lossy_safe ? 0x000C : 0x800E); // SBREFINE=0 (LossySafe) vs. SBREFINE=1+GRRD T1 (Lossless)
        PushBE32(tp, static_cast<uint32_t>(insts.size()));
        tp.insert(tp.end(), tr_bytes.begin(), tr_bytes.end());
    });
    plan.valid = true;
    return plan;
}

} // namespace jbig2::detail

