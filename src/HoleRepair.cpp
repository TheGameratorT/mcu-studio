// SPDX-License-Identifier: GPL-3.0-only
// Part of MCU Studio. See LICENSE and THIRD-PARTY-NOTICES.md.

#include "HoleRepair.h"

#include <QCoreApplication>
#include <QFile>
#include <QHash>
#include <QMap>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>

#include <algorithm>
#include <climits>
#include <cstring>
#include <functional>
#include <limits>
#include <numeric>

#include "AiFill.h"
#include "DctEdge.h"
#include "JpegRepair.h"
#include "JpegStructure.h"
#include "Progressive.h"
#include "ReferenceFill.h"

namespace holes {
namespace {

QString tr(const char *text)
{
    return QCoreApplication::translate("holes", text);
}

constexpr double kMaxSlopeShift = 8;  // sample levels the slope may move a DC fit: see fitDc
constexpr int kBeam = 4;            // counts per hole scored jointly with the next hole
// shortcut: 12 covers the longest junk lead seen (11 in 75 holes) with one to spare; a longer one shows as
// garbage. Upgrade when a start rule tells junk from data (bead claude-nqh.3).
constexpr int kLeadDrop = 12;       // MCUs at each segment's start treated as lost: see dropLead
constexpr double kLowMargin = 1.5;  // estimated counts with a smaller margin are flagged
constexpr double kWrapColor = 64;  // sample levels of colour-jump mismatch that double the wrap cue: see wrapEvidence
constexpr int kMaxRefineMoves = 50;  // run shifts the second pass makes at most
constexpr int kMaxRefineRun = 30;    // holes one run shift may span
constexpr double kSearchMargin = 1.5; // the preview search: how clearly its best match must stand out
constexpr double kRowTie = 1e-6;     // joint rows: cost per row moved, so that a tie keeps the first pass's count
constexpr qsizetype kMergeGap = 512; // bytes between holes below which they are one

double median(QVector<double> v)
{
    if (v.isEmpty())
        return 0;
    std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
    return v[v.size() / 2];
}

// Fills the pixels of the MCUs in `mask` by interpolating, column by column,
// between the intact rows above and below each run of them. The boundary
// rows are averaged over two lines and lightly blurred, so their noise is not
// drawn out into streaks. (Interpolating along slants found by matching the
// two rows was tried: no better by error against the originals, and it
// fanned out over noise; see bead claude-nqh.3.2.)
void interpolate(jr::Samples &img, const QByteArray &mask, int mcusX, int mcuW, int mcuH)
{
    const int Wd = img.width, Ht = img.height;
    const auto missing = [&](int x, int y) { return mask.at(qsizetype(y / mcuH) * mcusX + x / mcuW) != 0; };
    // Line y and the one beyond it (away from the gap), blurred over 3
    // columns, skipping columns that are lost themselves.
    const auto boundary = [&](int x, int y, int away, int ch) {
        const int y2 = std::clamp(y + away, 0, Ht - 1);
        double v = 0, w = 0;
        for (int k = -1; k <= 1; ++k) {
            const int xx = std::clamp(x + k, 0, Wd - 1);
            if (k && missing(xx, y))
                continue;
            const double wk = k ? 1.0 : 2.0;
            v += wk * (img.pixel(xx, y)[ch] + img.pixel(xx, y2)[ch]);
            w += 2 * wk;
        }
        return v / w;
    };
    for (int x = 0; x < Wd; ++x)
        for (int y = 0; y < Ht;) {
            if (!missing(x, y)) {
                ++y;
                continue;
            }
            const int top = y - 1;
            int bot = y;
            while (bot < Ht && missing(x, bot))
                ++bot;
            for (int ch = 0; ch < 3; ++ch) {
                const double a = top >= 0 ? boundary(x, top, -1, ch) : -1;
                const double b = bot < Ht ? boundary(x, bot, +1, ch) : -1;
                for (int yy = y; yy < bot; ++yy) {
                    const double t = double(yy - top) / double(bot - top);
                    const double v = a >= 0 && b >= 0 ? (1 - t) * a + t * b : a >= 0 ? a : b >= 0 ? b : 128;
                    img.pixel(x, yy)[ch] = quint8(std::clamp(int(v + 0.5), 0, 255));
                }
            }
            y = bot;
        }
}

// The fill op for the MCUs in `mask`: their interpolated pixels, quantized with
// the file's own tables.
std::optional<jr::Op> fillOp(const QByteArray &jpeg, const jr::Info &info, const QByteArray &mask, int count,
                             QString *error)
{
    auto rgb = jr::decodeRgb(jpeg, error);
    if (!rgb)
        return std::nullopt;
    interpolate(*rgb, mask, info.mcusX, info.mcuWidth, info.mcuHeight);
    int rmin = info.mcusY, rmax = -1;
    for (int r = 0; r < info.mcusY; ++r)
        for (int c = 0; c < info.mcusX; ++c)
            if (mask.at(qsizetype(r) * info.mcusX + c)) {
                rmin = std::min(rmin, r);
                rmax = std::max(rmax, r);
            }
    if (rmax < 0)
        return std::nullopt;
    // The MCU rows holding the selection, padded to whole MCUs by repeating
    // the picture's last column and row, as an encoder pads.
    jr::Samples sub;
    sub.width = info.mcusX * info.mcuWidth;
    sub.height = (rmax - rmin + 1) * info.mcuHeight;
    sub.data.resize(qsizetype(sub.width) * sub.height * 3);
    for (int y = 0; y < sub.height; ++y)
        for (int x = 0; x < sub.width; ++x) {
            const int sx = std::min(x, rgb->width - 1);
            const int sy = std::min(rmin * info.mcuHeight + y, rgb->height - 1);
            std::copy(rgb->pixel(sx, sy), rgb->pixel(sx, sy) + 3, sub.pixel(x, y));
        }
    const auto patch = jr::quantizePatch(jpeg, sub, error);
    if (!patch)
        return std::nullopt;
    const qsizetype perMcu = patch->coefsPerMcu() * qsizetype(sizeof(qint16));
    QByteArray payload;
    payload.reserve(perMcu * count);
    for (int r = rmin; r <= rmax; ++r)
        for (int c = 0; c < info.mcusX; ++c) {
            if (!mask.at(qsizetype(r) * info.mcusX + c))
                continue;
            const qint16 *src = patch->mcu(r - rmin, c);
            if (!src) {
                if (error)
                    *error = tr("The quantized patch is missing an MCU.");
                return std::nullopt;
            }
            payload.append(reinterpret_cast<const char *>(src), perMcu);
        }
    return jr::Op::fillScope(jr::Scope::mask(mask, info.mcusY, info.mcusX), std::move(payload), count);
}

// Samples along one edge of component `c` of an MCU, left to
// right at the component's own resolution.
QVector<double> edgeRow(const jr::Coefs &cf, const jr::Info &info, const QVector<quint16> &q, int mcu, int c,
                        dctedge::Edge edge)
{
    int off = 0;
    for (int k = 0; k < c; ++k)
        off += info.hSamp[k] * info.vSamp[k];
    const int h = info.hSamp[c], v = info.vSamp[c];
    const bool horiz = edge == dctedge::Top || edge == dctedge::Bottom;
    const int fixed = edge == dctedge::Top ? 0 : edge == dctedge::Bottom ? v - 1 : edge == dctedge::Left ? 0 : h - 1;
    const int len = horiz ? h : v;
    QVector<double> out(len * 8);
    for (int b = 0; b < len; ++b) {
        const int blk = horiz ? fixed * h + b : b * h + fixed;
        dctedge::samples(cf.mcu(mcu) + qsizetype(off + blk) * 64, q.constData() + c * 64, edge, out.data() + b * 8);
    }
    return out;
}

} // namespace

QVector<Hole> readSidecar(const QString &path, QString *error)
{
    QVector<Hole> out;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (error)
            *error = tr("Cannot read %1.").arg(path);
        return out;
    }
    const QJsonArray arr = QJsonDocument::fromJson(f.readAll()).object().value(QStringLiteral("holes")).toArray();
    for (const auto &v : arr) {
        const QJsonArray h = v.toArray();
        if (h.size() >= 2)
            out.append(Hole{qsizetype(h.at(0).toDouble()), qsizetype(h.at(1).toDouble())});
    }
    return out;
}

namespace {

// The picture as the repair lays it out, over the coefficients of the stream
// with every hole cut: which cut-stream MCU lands at each final position.
struct Layout {
    const jr::Coefs &cf;
    jr::Info info;
    QVector<quint16> q;
    const bitstream::Map &cutMap;
    int W = 0;
    QVector<int> src;   // final position -> cut-stream MCU, -1 lost (or not placed yet)
    QVector<int> seg;   // final position -> segment, -1 lost
    QVector<std::array<int, 4>> delta; // per segment: DC offset per component, quantized
    // With an embedded preview: per final position its mean Y, Cb, Cr, and per
    // cut-stream MCU the same from its DC terms (up to the segment's offset);
    // empty without one. pvBias: what the first segment, the one placed
    // without an offset, reads above the preview.
    QVector<std::array<float, 3>> pv, lv;
    std::array<double, 3> pvBias{0, 0, 0};
    Cues cues;

    QVector<double> edge(int cutMcu, int c, dctedge::Edge e) const { return edgeRow(cf, info, q, cutMcu, c, e); }
    // The nearest placed MCU above final position `pos`, -1 if none.
    int above(int pos) const
    {
        int a = pos - W;
        while (a >= 0 && src[a] < 0)
            a -= W;
        return a;
    }
    // The nearest placed MCU below, or -1. Only restart intervals are placed
    // ahead of the segment being fitted; otherwise the rows below are empty.
    int below(int pos) const
    {
        int b = pos + W;
        while (b < src.size() && src[b] < 0)
            b += W;
        return b < src.size() ? b : -1;
    }
    double bits(int cutMcu) const { return cutMap.mcus.value(cutMcu).bits; }
};

double meanAbsDiff(const QVector<double> &a, const QVector<double> &b)
{
    double s = 0;
    for (int i = 0; i < a.size(); ++i)
        s += std::abs(a[i] - b[i]);
    return a.isEmpty() ? 0 : s / a.size();
}

// A cue's factor (lower is better, about 1 typical) under its weight: 0 leaves it out.
double weigh(double f, double w)
{
    return w == 1 ? f : w == 0 ? 1 : std::pow(f, w);
}
double bitsFactor(const Layout &L, double bitErr)
{
    return weigh(1 + 20 * bitErr, L.cues.bits);
}

// How far a segment of `len` cut-stream MCUs from `ct`, placed with its first
// MCU at final position `at`, differs from the preview in mean level: per
// component the mean absolute difference, its median (the segment's unknown
// DC offset) taken out, summed. It sees rows, which the edge cues do not.
// -1 without a preview or with too few MCUs inside the picture.
double previewCost(const Layout &L, int at, int ct, int len, double minShare = 0)
{
    if (L.pv.isEmpty() || len <= kLeadDrop)
        return -1;
    const int nc = std::min(L.info.numComponents, 3), step = std::max(1, (len - kLeadDrop) / 256);
    double cost = 0;
    for (int c = 0; c < nc; ++c) {
        QVector<double> d;
        int tried = 0;
        for (int t = kLeadDrop; t < len; t += step, ++tried)
            if (at + t >= 0 && at + t < L.pv.size() && L.pv[at + t][0] >= 0)
                d.append(L.lv[ct + t][c] - L.pv[at + t][c]);
        if (d.size() < 32 || d.size() < minShare * tried)
            return -1;
        const double m = median(d);
        double sum = 0;
        for (double x : std::as_const(d))
            sum += std::abs(x - m);
        cost += sum / d.size();
    }
    return cost;
}

struct Choice {
    int missing = -1;
    double margin = 0;     // runner-up score over the best
    QVector<double> score; // per candidate count, lower is better
    QVector<int> best;     // candidate counts, best first
    QVector<double> col;   // per column class: the edge cues' factor, lower is better
    double pvMed = -1;     // the preview cue's median over the plausible counts, -1 without
    int bitsBest = -1, pvBest = -1, edgeClass = -1; // each cue alone (see Outcome)
    double pvMargin = 0;
    QString why;
};

// The wrap seam, per column class c (the segment placed at final pos + c):
// the pair of the segment's MCUs that would straddle the picture's right
// edge. Where that is the true row end, the pair often meets with a hard edge
// none of its neighbours have, and the colour jump across it is the jump from
// the picture's right edge to its left in the placed rows nearby (each side
// corrected by its segment's DC offset; the segment's own unknown offset
// cancels in the jump). Lower is better, -1 where no pair is past the
// segment's lead. Unlike the level cue it does not lean on the row above
// being placed right, and unlike the row break it needs no full row. Rows of
// segment `self` (the one scored, once placed) are no reference.
QVector<double> wrapEvidence(const Layout &L, int pos, int ct, int len, int self = -1)
{
    const int W = L.W, nc = std::min(L.info.numComponents, 3);
    QVector<double> out(W, -1);
    if (len < kLeadDrop + 2)
        return out;
    // Per pair (t, t+1) of the segment: seam strength and per-component jump.
    QVector<double> seam(len, -1);
    QVector<std::array<double, 3>> jump(len);
    const auto mean = [](const QVector<double> &v) {
        return v.isEmpty() ? 0.0 : std::accumulate(v.begin(), v.end(), 0.0) / v.size();
    };
    for (int t = kLeadDrop; t + 1 < len; ++t) {
        seam[t] = 0;
        for (int j = 0; j < nc; ++j) {
            const QVector<double> r = L.edge(ct + t, j, dctedge::Right), l = L.edge(ct + t + 1, j, dctedge::Left);
            seam[t] += meanAbsDiff(r, l);
            jump[t][j] = mean(r) - mean(l);
        }
    }
    // The right-edge-to-left-edge jump of placed rows near final row r, from
    // the stream-adjacent pairs (r', W-1) | (r'+1, 0).
    const auto level = [&](int p, int j, dctedge::Edge e) {
        return mean(L.edge(L.src[p], j, e)) + L.delta[L.seg[p]][j] * (L.q[j * 64] / 8.0);
    };
    const int rows = L.src.size() / W;
    const auto reference = [&](int r, std::array<double, 3> *ref) {
        int n = 0;
        std::array<double, 3> sum{0, 0, 0};
        for (int d = 1; d <= 6 && n < 3; ++d)
            for (const int rr : {r - d, r + d}) {
                const int a = rr * W + W - 1, b = (rr + 1) * W;
                if (rr < 0 || rr + 1 >= rows || n >= 3 || L.src[a] < 0 || L.src[b] < 0 || L.seg[a] < 0 || L.seg[b] < 0
                    || L.seg[a] == self || L.seg[b] == self)
                    continue;
                for (int j = 0; j < nc; ++j)
                    sum[j] += level(a, j, dctedge::Right) - level(b, j, dctedge::Left);
                ++n;
            }
        for (int j = 0; j < nc; ++j)
            (*ref)[j] = n ? sum[j] / n : 0;
        return n > 0;
    };
    for (int c = 0; c < W; ++c) {
        double sum = 0;
        int n = 0;
        for (int t = ((W - 1 - (pos + c)) % W + W) % W; t + 1 < len; t += W) {
            if (seam[t] < 0)
                continue;
            QVector<double> around;
            for (int o = -3; o <= 3; ++o)
                if (o && t + o >= 0 && t + o < len && seam[t + o] >= 0)
                    around.append(seam[t + o]);
            const double typical = around.size() >= 2 ? median(around) : seam[t];
            // A hard edge counts only as far as its colours match the
            // picture's edges: object edges are everywhere, and a true row
            // end need not be one.
            const double contrast = std::clamp(seam[t] / std::max(1e-9, typical), 1.0, 4.0);
            double f = 1;
            std::array<double, 3> ref;
            if (reference((pos + c + t) / W, &ref)) {
                double d = 0;
                for (int j = 0; j < nc; ++j)
                    d += std::abs(jump[t][j] - ref[j]);
                f = (1 + d / kWrapColor) / (1 + (contrast - 1) * std::exp(-d / kWrapColor));
            }
            sum += f;
            ++n;
        }
        if (n)
            out[c] = sum / n;
    }
    return out;
}

// The bits cue: each of M MCUs lost from final position `pos` costs about
// what the MCUs above and below it in its column cost (below: the segment of
// `len` cut-stream MCUs from `ct` placed after them); how far their sum is
// from the `cutBits` the hole held, as a fraction. One MCU on each side says
// little about rows that change (a line of text, an object's edge): each
// side is the mean of the 3x2 MCUs around it. Built once for counts up to
// `maxM`, so trying every count stays linear in each.
// shortcut: neighbours past the picture's left or right edge come from the
// other side, rare enough to leave.
struct BitModel {
    const Layout &L;
    int pos, ct, len;
    qint64 cutBits;
    QVector<double> up;  // per lost position: mean bits of the rows above
    QVector<int> upAt;   // per lost position: the nearest placed row above, -1 none
    QVector<double> down; // per segment MCU t < W: mean bits around it, in its first two rows
    BitModel(const Layout &l, int pos_, int ct_, int len_, qint64 cutBits_, int maxM)
        : L(l), pos(pos_), ct(ct_), len(len_), cutBits(cutBits_), up(maxM), upAt(maxM, -1), down(std::min(len_, l.W))
    {
        const int total = int(L.src.size());
        for (int i = 0; i < maxM; ++i) {
            const int p = pos + i;
            upAt[i] = L.above(p);
            if (upAt[i] < 0)
                continue;
            double sum = 0;
            int n = 0;
            for (int d = -1; d <= 1; ++d) {
                if (p + d < 0 || p + d >= total)
                    continue;
                for (int a = L.above(p + d), r = 0; a >= 0 && r < 2; a = L.above(a), ++r)
                    sum += L.bits(L.src[a]), ++n;
            }
            up[i] = n ? sum / n : 0;
        }
        for (int t = 0; t < down.size(); ++t) {
            double sum = 0;
            int n = 0;
            for (int r = 0; r < 2; ++r)
                for (int d = -1; d <= 1; ++d)
                    if (const int u = t + d + r * L.W; u >= 0 && u < len)
                        sum += L.bits(ct + u), ++n;
            down[t] = n ? sum / n : 0;
        }
    }
    double error(int M) const
    {
        const int W = L.W;
        double pred = 0;
        for (int p = pos; p < pos + M; ++p) {
            const int a = upAt[p - pos];
            int b = p + W;
            while (b < pos + M)
                b += W;
            const int t = b - (pos + M);
            const bool ha = a >= 0, hb = t < down.size();
            const double va = ha ? up[p - pos] : 0, vb = hb ? down[t] : 0;
            pred += ha && hb ? (va * (b - p) + vb * (p - a)) / double(b - a) : ha ? va : hb ? vb : 0.0;
        }
        return std::abs(pred / double(std::max<qint64>(1, cutBits)) - 1);
    }
};

double bitError(const Layout &L, int pos, int ct, int len, qint64 cutBits, int M)
{
    return BitModel(L, pos, ct, len, cutBits, M).error(M);
}

// How many MCUs went missing before a segment of `len` cut-stream MCUs from
// `ct`, given the lost run starts at final position `pos`, the cut held
// `cutBits` bits, and at most `maxM` fit. Three cues:
//  - level: the segment's first row continues the nearest placed row above
//    it (across the lost rows; luma, offset fitted). Sees the column only.
//  - row break: where the segment wraps to a new row, the right edge of the
//    picture meets the left, and the seam peaks. Sees the column only.
//  - bits: each lost position costs about what the MCUs above and below it
//    in its column cost; the total has to match the cut. Sees the rows.
Choice chooseMissing(const Layout &L, int pos, int ct, int len, qint64 cutBits, int maxM)
{
    const int W = L.W;
    Choice out;
    if (maxM < 0)
        return out;
    // Level, per column class.
    QVector<QVector<double>> top(std::min(len, W));
    for (int t = 0; t < top.size(); ++t)
        top[t] = L.edge(ct + t, 0, dctedge::Top);
    QVector<double> level(W, -1);
    for (int c = 0; c < W; ++c) {
        QVector<double> d;
        for (int t = kLeadDrop; t < top.size(); ++t) {
            const int a = L.above(pos + c + t);
            if (a < 0)
                continue;
            const QVector<double> b = L.edge(L.src[a], 0, dctedge::Bottom);
            for (int x = 0; x < b.size(); ++x)
                d.append(top[t][x] - b[x]);
        }
        if (d.size() < 64)
            continue;
        const double m = median(d);
        double s = 0;
        for (double x : d)
            s += std::abs(x - m);
        level[c] = s / d.size();
    }
    // Row break, per column class. The first pairs are skipped: a junk MCU
    // at the start of the segment seams badly with anything.
    const int rows = std::min(len / W, 24);
    QVector<double> breakAt(W, -1);
    if (rows > 0) {
        QVector<double> prof(W, 0.0);
        QVector<int> num(W, 0);
        for (int t = 3; t + 1 < rows * W; ++t) {
            prof[t % W] += meanAbsDiff(L.edge(ct + t + 1, 0, dctedge::Left), L.edge(ct + t, 0, dctedge::Right));
            num[t % W] += 1;
        }
        QVector<double> v;
        for (int i = 0; i < W; ++i)
            if (num[i])
                v.append(prof[i] /= num[i]);
        const double med = std::max(1e-9, median(v));
        for (int c = 0; c < W; ++c) {
            const int t = ((W - 1 - (pos + c) % W) % W + W) % W; // the pair that straddles the row end
            if (num[t])
                breakAt[c] = med / std::max(1e-9, prof[t]);
        }
    }
    const QVector<double> wrapAt = wrapEvidence(L, pos, ct, len);
    QVector<double> lv, bk, wr;
    for (int c = 0; c < W; ++c) {
        if (level[c] >= 0)
            lv.append(level[c]);
        if (breakAt[c] >= 0)
            bk.append(breakAt[c]);
        if (wrapAt[c] >= 0)
            wr.append(wrapAt[c]);
    }
    const double lvMed = std::max(1e-9, median(lv)), bkMed = std::max(1e-9, median(bk)),
                 wrMed = std::max(1e-9, median(wr));
    out.col.resize(W);
    for (int c = 0; c < W; ++c)
        out.col[c] = weigh(level[c] >= 0 ? level[c] / lvMed : 1, L.cues.level)
            * weigh(breakAt[c] >= 0 ? breakAt[c] / bkMed : 1, L.cues.breaks)
            * weigh(wrapAt[c] >= 0 ? wrapAt[c] / wrMed : 1, L.cues.wrap);
    const BitModel bits(L, pos, ct, len, cutBits, maxM);
    QVector<double> bitErr(maxM + 1), pv(maxM + 1, -1), pvAll(maxM + 1, -1);
    QVector<double> pvs;
    for (int M = 0; M <= maxM; ++M) {
        bitErr[M] = bits.error(M);
        // Over every count, for comparing the cues and for the search; half
        // the segment at least inside the preview, so that costs compare.
        if (!L.pv.isEmpty())
            pvAll[M] = previewCost(L, pos + M, ct, len, 0.5);
    }
    // Each cue alone.
    for (int M = 0; M <= maxM; ++M)
        if (out.bitsBest < 0 || bitErr[M] < bitErr[out.bitsBest])
            out.bitsBest = M;
    for (int c = 0; c < W; ++c)
        if (out.edgeClass < 0 || out.col[c] < out.col[out.edgeClass])
            out.edgeClass = c;
    for (int M = 0; M <= maxM; ++M)
        if (pvAll[M] >= 0 && (out.pvBest < 0 || pvAll[M] < pvAll[out.pvBest]))
            out.pvBest = M;
    if (out.pvBest >= 0) {
        double second = -1;
        for (int M = 0; M <= maxM; ++M)
            if (pvAll[M] >= 0 && std::abs(M - out.pvBest) > W && (second < 0 || pvAll[M] < second))
                second = pvAll[M];
        out.pvMargin = second < 0 ? 99 : second / std::max(1e-9, pvAll[out.pvBest]);
    }
    // The preview where the bits make a count plausible: they rule out the
    // rest anyway. With the search, everywhere once its best match stands
    // out (more than a row away nothing comes close): then it is rarely wrong.
    const bool searching = L.cues.search && out.pvMargin >= kSearchMargin;
    for (int M = 0; M <= maxM; ++M)
        if (L.cues.preview > 0 && !L.pv.isEmpty() && (searching || bitErr[M] < 0.5)
            && (pv[M] = searching ? pvAll[M] : previewCost(L, pos + M, ct, len)) >= 0)
            pvs.append(pv[M]);
    if (!pvs.isEmpty())
        out.pvMed = std::max(1e-9, median(pvs));
    QVector<QPair<double, int>> score;
    for (int M = 0; M <= maxM; ++M)
        score.append(
            {out.col[M % W] * bitsFactor(L, bitErr[M]) * (pv[M] >= 0 ? weigh(pv[M] / out.pvMed, L.cues.preview) : 1), M});
    out.score.resize(maxM + 1);
    for (const auto &sc : score)
        out.score[sc.second] = sc.first;
    std::sort(score.begin(), score.end());
    for (const auto &sc : score)
        out.best.append(sc.second);
    out.missing = score[0].second;
    out.margin = score.size() > 1 ? score[1].first / std::max(1e-12, score[0].first) : 99;
    out.why = QStringLiteral("estimated %1 (margin %2, runner-up %3)")
                  .arg(out.missing)
                  .arg(out.margin, 0, 'f', 2)
                  .arg(score.value(1).second);
    return out;
}

// Marks the first MCUs of a segment as lost. A tail start found by
// convergence can sit a few bits early: it decodes a few MCUs of garbage
// (seen: 1 to 11 in 75 holes), then lands on the true boundaries, so the
// garbage stands where the real MCUs stood. Only its AC coefficients are
// wrong (the DC chain gives it the right DC), and neither seams, DC nor a
// stricter convergence rule told it apart reliably, so the first kLeadDrop
// MCUs are filled with the rest instead: a few real MCUs more to fill, and
// garbage left standing only past that.
int dropLead(Layout &L, int start, int len)
{
    const int n = std::min(len, kLeadDrop);
    for (int t = 0; t < n; ++t)
        L.src[start + t] = -1, L.seg[start + t] = -1;
    return n;
}

// DC offsets for segment `s` placed at final [start, start + len): per
// component, the step between its first row's top edge and the bottom edge of
// the nearest placed row above, in quantized DC units. Across lost rows the
// picture keeps changing, so the row above is carried over the gap along the
// mean of the two sides' vertical slopes (each MCU's bottom edge minus its
// top), and the median over all samples is taken.
void fitDc(Layout &L, int s, int start, int len)
{
    for (int c = 0; c < L.info.numComponents && c < 4; ++c) {
        const double step = L.q[c * 64] / 8.0; // sample levels per DC unit
        // With a preview, its levels: absolute, so no error is carried down
        // from segment to segment the way the edge fit carries it.
        QVector<double> fromPv;
        if (c < 3 && !L.pv.isEmpty())
            for (int t = kLeadDrop; t < len; t += std::max(1, (len - kLeadDrop) / 512))
                if (L.src[start + t] >= 0 && L.pv[start + t][0] >= 0)
                    fromPv.append(L.pv[start + t][c] + L.pvBias[c] - L.lv[L.src[start + t]][c]);
        if (fromPv.size() >= 64)
            L.delta[s][c] = int(std::lround(median(fromPv) / step));
        else {
            const int h = L.info.vSamp[c] * 8;      // the component's samples per MCU, vertically
            QVector<double> d, flat;
            for (int t = 0; t < std::min(len, L.W); ++t) {
                const int p = start + t;
                if (L.src[p] < 0)
                    continue;
                const int a = L.above(p);
                if (a < 0 || L.seg[a] < 0 || L.seg[a] == s)
                    continue;
                const QVector<double> ut = L.edge(L.src[p], c, dctedge::Top), ub = L.edge(L.src[p], c, dctedge::Bottom);
                const QVector<double> at = L.edge(L.src[a], c, dctedge::Top), ab = L.edge(L.src[a], c, dctedge::Bottom);
                const double shift = L.delta[L.seg[a]][c] * step;
                // From the row above's last sample line to ours; slopes say little
                // beyond a couple of rows, so the extrapolation stops there.
                const double dist = std::min(double((p - a) / L.W - 1) * h + 1, 2.0 * h + 1);
                for (int x = 0; x < ut.size(); ++x) {
                    const double slope = ((ab[x] - at[x]) + (ub[x] - ut[x])) / (2.0 * (h - 1));
                    d.append(ut[x] - (ab[x] + shift + slope * dist));
                    flat.append(ut[x] - (ab[x] + shift));
                }
            }
            // The same from the row below, where one is placed: our bottom line
            // against its top line.
            for (int t = std::max(0, len - L.W); t < len; ++t) {
                const int p = start + t;
                if (L.src[p] < 0)
                    continue;
                const int b = L.below(p);
                if (b < 0 || L.seg[b] < 0 || L.seg[b] == s)
                    continue;
                const QVector<double> ut = L.edge(L.src[p], c, dctedge::Top), ub = L.edge(L.src[p], c, dctedge::Bottom);
                const QVector<double> bt = L.edge(L.src[b], c, dctedge::Top), bb = L.edge(L.src[b], c, dctedge::Bottom);
                const double shift = L.delta[L.seg[b]][c] * step;
                const double dist = std::min(double((b - p) / L.W - 1) * h + 1, 2.0 * h + 1);
                for (int x = 0; x < ub.size(); ++x) {
                    const double slope = ((bb[x] - bt[x]) + (ub[x] - ut[x])) / (2.0 * (h - 1));
                    d.append(ub[x] - (bt[x] + shift - slope * dist));
                    flat.append(ub[x] - (bt[x] + shift));
                }
            }
            // An object edge in the rows next to the gap makes a slope that does
            // not continue across it: where the two fits disagree widely, the
            // plain level match is the safer one.
            double off = median(d);
            if (std::abs(off - median(flat)) > kMaxSlopeShift)
                off = median(flat);
            L.delta[s][c] = d.isEmpty() ? 0 : -int(std::lround(off / step));
        }
        // No offset may take a DC past what 8-bit samples allow (a segment
        // placed wrong can fit a huge one): the encoder refuses such a file.
        int off0 = 0, lo = INT_MAX, hi = INT_MIN;
        for (int k = 0; k < c; ++k)
            off0 += L.info.hSamp[k] * L.info.vSamp[k];
        // Over the MCUs it keeps: the lead dropped as lost is junk, filled
        // over, and one wild DC there would pull the whole segment.
        for (int t = 0; t < len; ++t)
            if (L.src[start + t] >= 0)
                for (int b = 0; b < L.info.hSamp[c] * L.info.vSamp[c]; ++b) {
                    const int dc = L.cf.mcu(L.src[start + t])[qsizetype(off0 + b) * 64];
                    lo = std::min(lo, dc), hi = std::max(hi, dc);
                }
        const int q0 = std::max(1, int(L.q[c * 64]));
        if (lo <= hi)
            L.delta[s][c] = std::clamp(L.delta[s][c], std::min(-1024 / q0 - lo, 1016 / q0 - hi),
                                       1016 / q0 - hi);
    }
}

// The preview's mean Y, Cb, Cr over each MCU of the picture, from 4x4
// bilinear samples; the preview shows `region` of the frame (in its pixels),
// and an MCU it does not cover gets Y -1. Kept apart from the alignment the
// reference fill does: that scales the preview to the full picture, and only
// means are wanted here.
// shortcut: assumes three components are YCbCr (Adobe RGB JPEGs are rare);
// upgrade if one turns up.
QVector<std::array<float, 3>> previewGrid(const QImage &img, QRectF region, const jr::Info &info)
{
    const double sx = img.width() / region.width(), sy = img.height() / region.height();
    const auto px = [&](double x, double y, int ch) {
        x = std::clamp(x - 0.5, 0.0, img.width() - 1.0), y = std::clamp(y - 0.5, 0.0, img.height() - 1.0);
        const int x0 = int(x), y0 = int(y), x1 = std::min(x0 + 1, img.width() - 1), y1 = std::min(y0 + 1, img.height() - 1);
        const double fx = x - x0, fy = y - y0;
        const auto at = [&](int xx, int yy) { return double(img.constScanLine(yy)[xx * 3 + ch]); };
        return (at(x0, y0) * (1 - fx) + at(x1, y0) * fx) * (1 - fy) + (at(x0, y1) * (1 - fx) + at(x1, y1) * fx) * fy;
    };
    QVector<std::array<float, 3>> out(info.mcuCount(), {-1, 0, 0});
    for (int m = 0; m < out.size(); ++m) {
        const int mx = m % info.mcusX, my = m / info.mcusX;
        const QRectF mcu(mx * info.mcuWidth, my * info.mcuHeight, info.mcuWidth, info.mcuHeight);
        if (!region.contains(mcu.intersected(QRectF(0, 0, info.width, info.height))))
            continue;
        double rgb[3] = {0, 0, 0};
        for (int j = 0; j < 4; ++j)
            for (int i = 0; i < 4; ++i) {
                const double x = (std::min(mcu.x() + (i + 0.5) / 4 * mcu.width(), info.width - 0.5) - region.x()) * sx;
                const double y = (std::min(mcu.y() + (j + 0.5) / 4 * mcu.height(), info.height - 0.5) - region.y()) * sy;
                for (int ch = 0; ch < 3; ++ch)
                    rgb[ch] += px(x, y, ch) / 16;
            }
        const double r = rgb[0], g = rgb[1], b = rgb[2];
        out[m] = {float(0.299 * r + 0.587 * g + 0.114 * b), float(128 - 0.168736 * r - 0.331264 * g + 0.5 * b),
                  float(128 + 0.5 * r - 0.418688 * g - 0.081312 * b)};
    }
    return out;
}

// The largest embedded JPEG (Exif thumbnail, maker-note preview, MPF image)
// that no hole touches. One of another shape than the frame is either padded
// with black bars (cropped off) or shows the frame's middle (phones cut a
// 16:9 photo down to a 4:3 thumbnail). Whether it really shows this picture
// is for the caller to check.
Preview locatePreview(const QByteArray &jpeg, const QVector<Hole> &holes, int width, int height)
{
    Preview best;
    if (width <= 0 || height <= 0)
        return best;
    const double aspect = double(width) / height;
    for (const jpegfile::Embedded &e : jpegfile::embeddedJpegs(jpeg)) {
        if (e.width <= 0 || e.height <= 0 || qint64(e.width) * e.height <= qint64(best.image.width()) * best.image.height()
            || std::any_of(holes.begin(), holes.end(), [&](const Hole &h) {
                   return h.offset < e.offset + e.length && e.offset < h.offset + h.length;
               }))
            continue;
        QImage img = QImage::fromData(jpeg.mid(e.offset, e.length), "JPEG").convertToFormat(QImage::Format_RGB888);
        if (img.isNull())
            continue;
        QRectF region(0, 0, width, height);
        const double own = double(img.width()) / img.height();
        if (std::abs(own - aspect) > 0.02 * aspect) {
            const bool tall = own < aspect;
            const int w = tall ? img.width() : int(std::lround(img.height() * aspect));
            const int h = tall ? int(std::lround(img.width() / aspect)) : img.height();
            const QRect content((img.width() - w) / 2, (img.height() - h) / 2, w, h);
            // Every pixel outside the content (trimmed by 2 for the JPEG
            // ringing at the seam) near black: bars.
            bool bars = true;
            for (int y = 0; y < img.height() && bars; ++y)
                for (int x = 0; x < img.width() && bars; ++x)
                    if (!content.adjusted(-2, -2, 2, 2).contains(x, y)) {
                        const uchar *q = img.constScanLine(y) + 3 * x;
                        bars = q[0] < 24 && q[1] < 24 && q[2] < 24;
                    }
            if (bars)
                img = img.copy(content);
            else if (tall) // the middle of the frame, its full height
                region = QRectF((width - height * own) / 2, 0, height * own, height);
            else
                region = QRectF(0, (height - width / own) / 2, width, width / own);
        }
        best = {img, region};
    }
    return best;
}

// Whether the header defines every quantization and Huffman table its frame
// and scan header use. The repair itself never needs them, but the file it
// writes does (and libjpeg-turbo silently substitutes standard Huffman tables).
bool tablesComplete(const QByteArray &jpeg, const jpegfile::Structure &s)
{
    const auto *d = reinterpret_cast<const quint8 *>(jpeg.constData());
    QSet<int> dqt, dht; // slot; class << 4 | slot
    const jpegfile::Segment *sof = nullptr, *sos = nullptr;
    for (const jpegfile::Segment &g : s.segments) {
        const quint8 *p = d + g.dataOffset, *end = p + g.dataLength;
        if (g.marker == 0xDB)
            for (; p < end; p += 1 + ((*p >> 4) ? 128 : 64))
                dqt.insert(*p & 15);
        else if (g.marker == 0xC4)
            for (; p + 17 <= end; p += 17 + std::accumulate(p + 1, p + 17, 0))
                dht.insert(*p);
        else if (g.offset == s.frameOffset)
            sof = &g;
        else if (g.marker == 0xDA && !sos)
            sos = &g;
    }
    if (!sof || !sos || sof->dataLength < 6 || sos->dataLength < 1)
        return false;
    const quint8 *f = d + sof->dataOffset, *c = d + sos->dataOffset;
    for (int i = 0; i < f[5] && 6 + 3 * i + 2 < sof->dataLength; ++i)
        if (!dqt.contains(f[6 + 3 * i + 2]))
            return false;
    for (int i = 0; i < c[0] && 1 + 2 * i + 1 < sos->dataLength; ++i) {
        const quint8 t = c[1 + 2 * i + 1];
        if (!dht.contains(t >> 4) || !dht.contains(0x10 | (t & 15)))
            return false;
    }
    return true;
}

// Where the header's own segments resume when its chain breaks in a hole (a
// marker or length field lost): a marker after the hole from which the walk
// reaches a frame and a scan header. -1 when the chain is intact, breaks
// outside the holes, or nothing after the hole leads to a scan.
qsizetype resumeHeader(const QByteArray &jpeg, const QVector<Hole> &holes)
{
    const auto holeAt = [&](qsizetype a, qsizetype b) -> const Hole * {
        for (const Hole &h : holes)
            if (h.offset < b && a < h.offset + h.length)
                return &h;
        return nullptr;
    };
    const auto *d = reinterpret_cast<const quint8 *>(jpeg.constData());
    const qsizetype n = jpeg.size();
    if (n < 4 || d[0] != 0xFF || d[1] != 0xD8)
        return -1;
    qsizetype i = 2;
    const Hole *broke = nullptr;
    while (i + 4 <= n) {
        if ((broke = holeAt(i, i + 4)))
            break;
        if (d[i] != 0xFF)
            return -1;
        const quint8 m = d[i + 1];
        if (m == 0xFF) {
            ++i;
            continue;
        }
        if (m == 0xDA)
            return -1;
        i += 2 + ((d[i + 2] << 8) | d[i + 3]);
    }
    if (!broke)
        return -1;
    qsizetype from = broke->offset + broke->length;
    while (const Hole *h = holeAt(from, from + 1))
        from = h->offset + h->length;
    for (qsizetype j = from; j + 1 < n && j < from + 65536; ++j) {
        const quint8 m = d[j + 1];
        if (d[j] != 0xFF || holeAt(j, j + 4)
            || !(m == 0xDB || m == 0xC4 || m == 0xC0 || m == 0xC1 || m == 0xDD || (m & 0xF0) == 0xE0 || m == 0xFE))
            continue;
        const QByteArray rebuilt = QByteArray("\xFF\xD8", 2) + jpeg.mid(j);
        const jpegfile::Structure s = jpegfile::walk(rebuilt);
        // An Exif thumbnail has the same chain, and ends in its EOI soon.
        if (s.frameOffset >= 0 && !s.scans.isEmpty() && (s.imageEnd < 0 || s.imageEnd > rebuilt.size() / 2))
            return j;
    }
    return -1;
}

} // namespace

// How many markers each of several holes swallowed, in eights beyond what
// their numbers say, when only the total is known. Each choice moves a hole's
// lost run by 8 intervals, and what the lost MCUs would take in bits,
// predicted from the MCUs above and below them in their column, has to add up
// to the bits the hole cut.
struct Split {
    QVector<int> eights; // per hole; empty if no choice fits
    double margin = 0;   // runner-up score over the best
};

Split splitSwallowed(const QByteArray &jpeg, const QVector<bitstream::HolePlan> &plans, const QVector<Hole> &holes,
                     int R, int total, int W, int eights)
{
    Split out;
    const QVector<QVector<bitstream::McuBits>> iv = bitstream::intervalBits(jpeg);
    const int k = plans.size();
    double best = std::numeric_limits<double>::infinity(), second = best;
    QVector<int> q(k, 0), sw(k);
    QVector<int> bitsAt(total);
    const auto evaluate = [&] {
        for (int i = 0; i < k; ++i)
            sw[i] = plans[i].swallowed + 8 * q[i];
        // The intact MCUs at their final positions under this choice.
        bitsAt.fill(-1);
        double sum = 0;
        int count = 0;
        for (int n = 0; n < iv.size(); ++n) {
            int S = 0;
            for (int i = 0; i < k; ++i)
                if (plans[i].interval < n)
                    S += sw[i];
            for (int t = 0; t < iv[n].size(); ++t) {
                const bitstream::McuBits &mb = iv[n][t];
                bool lost = false;
                for (int i = 0; i < k; ++i)
                    lost |= plans[i].interval == n && mb.bitPos + mb.bits > qint64(holes[i].offset) * 8;
                const int pos = (n + S) * R + t;
                if (lost || pos >= total)
                    break;
                bitsAt[pos] = mb.bits, sum += mb.bits, ++count;
            }
        }
        if (count == 0)
            return;
        const double mean = sum / count;
        const auto est = [&](int p) {
            double v = 0;
            int c = 0;
            for (int d = 1; d <= 3; ++d)
                if (p - d * W >= 0 && bitsAt[p - d * W] >= 0) {
                    v += bitsAt[p - d * W], ++c;
                    break;
                }
            for (int d = 1; d <= 3; ++d)
                if (p + d * W < total && bitsAt[p + d * W] >= 0) {
                    v += bitsAt[p + d * W], ++c;
                    break;
                }
            return c ? v / c : mean;
        };
        double score = 0;
        int S = 0, prevEnd = -1;
        for (int i = 0; i < k; ++i) {
            const int seg = plans[i].interval + S, j = seg + sw[i];
            const int m0 = seg * R + plans[i].m0InInterval, end = std::min(total, (j + 1) * R) - plans[i].tailMcus;
            if (seg <= prevEnd || j * R >= total || end < m0)
                return;
            double pred = 0;
            for (int p = m0; p < end; ++p)
                pred += est(p);
            // The swallowed markers' own bytes went into the cut too: 2
            // each, and half a byte of padding on average.
            const double actual = double(plans[i].cutBits) - 20.0 * sw[i];
            if (pred <= 0 || actual <= 0)
                return;
            score += std::abs(std::log(pred / actual));
            S += sw[i], prevEnd = j;
        }
        if (score < best) {
            second = best, best = score, out.eights = q;
        } else if (score < second)
            second = score;
    };
    int tried = 0;
    std::function<void(int, int)> choose = [&](int i, int left) {
        if (++tried > 20000)
            return;
        if (i == k - 1) {
            q[i] = left;
            evaluate();
            return;
        }
        for (int v = 0; v <= left; ++v) {
            q[i] = v;
            choose(i + 1, left - v);
        }
    };
    choose(0, eights);
    if (tried > 20000)
        out.eights.clear();
    out.margin = (second + 0.01) / (best + 0.01);
    return out;
}

namespace {
// Where the preview is looked for: the file as given, before a rebuilt
// header drops the Exif that holds it. Empty bytes: no preview wanted.
struct PreviewSource {
    QByteArray bytes;
    QVector<Hole> holes;
};

// A progressive or multi-scan file: every scan decoded on its own, each
// hole's run placed in its scan (see prog::repair), and the coefficients
// written back as the file was coded (progressive stays progressive). What
// no scan delivered stays 0 and is listed per block in lostCoefs.
Result placeScanByScan(const QByteArray &jpeg, const QVector<Hole> &holes, Result res)
{
    const prog::Frame f = prog::frame(jpeg);
    if (!f.isValid()) {
        res.error = f.unsupported.isEmpty() ? tr("No scan found.") : f.unsupported;
        return res;
    }
    QVector<std::pair<qsizetype, qsizetype>> hs;
    for (const Hole &h : holes)
        hs.append({h.offset, h.length});
    prog::Repaired r = prog::repair(jpeg, f, hs);
    if (!r.ok()) {
        res.error = r.error;
        return res;
    }
    res.log += r.log;
    res.lowConfidence = r.lowConfidence;
    for (const prog::HoleOutcome &h : std::as_const(r.outcomes)) {
        Outcome o;
        o.offset = h.offset;
        o.scan = h.scan;
        o.scanName = h.scanName;
        o.lostAt = h.lostAt;
        o.lost = h.lost + h.dropped;
        o.how = h.how;
        o.margin = h.margin;
        res.outcomes << o;
    }
    // The shape (markers, tables, frame) from the damaged file itself: libjpeg
    // reads it through the zeros, and every block is overwritten.
    const auto c = jr::Coefs::load(jpeg, &res.error);
    if (!c)
        return res;
    const jr::Info info = c->info();
    if (info.mcusX != f.mcusX || info.mcusY != f.mcusY || info.blocksPerMcu != f.blocksPerMcu) {
        res.error = tr("libjpeg lays this file's blocks out differently than its scans do.");
        return res;
    }
    const QByteArray payload(reinterpret_cast<const char *>(r.st.coef.constData()), r.st.coef.size() * 2);
    if (!c->apply({jr::Op::fillScope(jr::Scope::wholeImage(), payload, info.mcuCount())}, &res.error))
        return res;
    const auto written = c->write(jpeg, &res.error);
    if (!written)
        return res;
    res.jpeg = *written;
    res.mcusX = info.mcusX;
    res.lost = QByteArray(info.mcuCount(), 0);
    for (int b = 0; b < r.st.lost.size(); ++b)
        if (r.st.lost[b])
            res.lost[b / f.blocksPerMcu] = 1;
    res.lostCoefs = QByteArray(reinterpret_cast<const char *>(r.st.lost.constData()), r.st.lost.size() * 8);
    return res;
}

Result repairImpl(const QByteArray &jpeg, QVector<Hole> holes, const PlaceOptions &opt, const PreviewSource &pvSrc)
{
    // A hole broke the header's segment chain, but its own tables survive
    // after it: repair the file rebuilt from there, which drops only what lay
    // before (Exif, mostly).
    if (const qsizetype at = resumeHeader(jpeg, holes); at > 0) {
        const qsizetype cut = at - 2;
        QVector<Hole> shifted;
        for (const Hole &h : holes)
            if (h.offset >= at) // none straddles: the resume point lies outside every hole
                shifted.append({h.offset - cut, h.length});
        const QByteArray rebuilt = QByteArray("\xFF\xD8", 2) + jpeg.mid(at);
        if (!tablesComplete(rebuilt, jpegfile::walk(rebuilt))) {
            Result r;
            r.error = tr("A hole broke the header's segment chain and took tables with it (the header resumes at "
                         "byte %1 without them): needs a donor header.")
                          .arg(at);
            return r;
        }
        Result r = repairImpl(rebuilt, shifted, opt, pvSrc);
        for (Outcome &o : r.outcomes)
            o.offset += cut;
        r.log.prepend(tr("a hole broke the header's segment chain: rebuilt it from its own marker at byte %1, "
                         "dropping %2 bytes of header (offsets below are in the rebuilt file)")
                          .arg(at)
                          .arg(cut));
        return r;
    }
    Result res;
    const jpegfile::Structure s = jpegfile::walk(jpeg);
    if (s.scans.isEmpty()) {
        // The walk stopped where the last segment it read ends.
        const qsizetype stop = s.segments.isEmpty() ? 2 : s.segments.last().offset + s.segments.last().length;
        res.error = std::none_of(holes.begin(), holes.end(), [&](const Hole &h) { return h.offset <= stop + 4; })
            ? tr("No scan found.")
            : tr("No scan header found: a hole took the header with it, needs a donor header.");
        return res;
    }
    const auto info0 = jr::probe(jpeg, &res.error);
    if (!info0)
        return res;
    const bool scanByScan = !info0->interleavedSingleScan();
    // shortcut: libjpeg codes a lone component one block per MCU, but the core sizes MCUs from the
    // sampling factors, so a grayscale file sampled other than 1x1 (rare) would overrun; refused. Count blocks if one turns up.
    if (info0->numComponents == 1 && (info0->hSamp[0] != 1 || info0->vSamp[0] != 1)) {
        res.error = tr("This grayscale file is sampled %1x%2; only 1x1 is supported.").arg(info0->hSamp[0]).arg(info0->vSamp[0]);
        return res;
    }
    const qsizetype dataStart = s.scans.first().dataStart;
    std::sort(holes.begin(), holes.end(), [](const Hole &a, const Hole &b) { return a.offset < b.offset; });
    // A hole inside an APPn or COM payload (Exif, its thumbnail, MPF) costs
    // the picture nothing: the walk got past it on the intact length field.
    for (int i = holes.size() - 1; i >= 0; --i) {
        const Hole &h = holes[i];
        const bool harmless = h.offset < dataStart
            && std::any_of(s.segments.begin(), s.segments.end(), [&](const jpegfile::Segment &g) {
                   const bool app = (g.marker & 0xF0) == 0xE0 || g.marker == 0xFE;
                   return app && g.dataOffset >= 0 && h.offset >= g.dataOffset
                       && h.offset + h.length <= g.offset + g.length;
               });
        if (harmless) {
            res.log << tr("hole at byte %1 (+%2) lies in a metadata segment of the header: nothing to repair")
                           .arg(h.offset)
                           .arg(h.length);
            holes.remove(i);
        }
    }
    for (const Hole &h : holes)
        if (h.offset < dataStart) {
            res.error = tr("A hole at byte %1 lies in the header (picture data starts at %2): needs a donor header.")
                            .arg(h.offset)
                            .arg(dataStart);
            return res;
        }
    // Holes past the picture data (in a trailer, or after the end marker)
    // cost the picture nothing.
    // The walk stops at the first byte no encoder writes, which may be
    // damage well inside the data: the end is the end-of-image marker.
    qsizetype dataEnd = jpeg.indexOf(QByteArrayLiteral("\xFF\xD9"), s.scans.last().dataEnd);
    if (dataEnd < 0)
        dataEnd = jpeg.size();
    for (int i = holes.size() - 1; i >= 0; --i)
        if (dataEnd > dataStart && holes[i].offset >= dataEnd) {
            res.log << tr("hole at byte %1 (+%2) lies after the picture data (which ends at %3): nothing to repair")
                           .arg(holes[i].offset)
                           .arg(holes[i].length)
                           .arg(dataEnd);
            holes.remove(i);
        }
    if (holes.isEmpty()) {
        res.jpeg = jpeg;
        return res;
    }
    // Damage outside the known holes: an FF that starts no valid marker. The
    // rebuilt stream stores it as data, so the picture there may decode
    // differently than before; say so, since nothing here repairs it.
    {
        int illegal = 0;
        qsizetype first = -1;
        // Scan by scan, the headers between scans (DHT, SOS) are not data.
        QVector<std::pair<qsizetype, qsizetype>> ranges{{dataStart, dataEnd}};
        if (scanByScan) {
            ranges.clear();
            for (const auto &sc : s.scans)
                ranges.append({sc.dataStart, sc.dataEnd});
        }
        for (const auto &[from, to] : ranges) {
            for (qsizetype b = from; b + 1 < to; ++b) {
                const quint8 n = quint8(jpeg.at(b + 1));
                if (quint8(jpeg.at(b)) != 0xFF || n == 0x00 || (n & 0xF8) == 0xD0)
                    continue;
                if (std::any_of(holes.begin(), holes.end(),
                                [&](const Hole &h) { return b >= h.offset && b < h.offset + h.length; }))
                    continue;
                if (first < 0)
                    first = b;
                ++illegal;
            }
        }
        if (illegal > 0)
            res.log << tr("warning: the picture data holds %1 bytes outside the holes that start no valid marker "
                          "(the first at byte %2): damage these holes do not cover, which the rewrite stores as data")
                           .arg(illegal)
                           .arg(first);
    }
    if (scanByScan)
        return placeScanByScan(jpeg, holes, res);
    // Holes so close that the data between them never decodes into step
    // with the MCU boundaries are one hole.
    for (int i = holes.size() - 1; i > 0; --i)
        if (holes[i].offset - (holes[i - 1].offset + holes[i - 1].length) < kMergeGap) {
            holes[i - 1].length = holes[i].offset + holes[i].length - holes[i - 1].offset;
            holes.remove(i);
        }
    const int R = info0->restartInterval;
    const int total = info0->mcuCount();

    // Phase A, bits: plan the holes first to last on the untouched file.
    // Each hole's MCUs are counted from the previous hole's resume point, a
    // true MCU boundary, because a decode from the scan's start runs through
    // the earlier holes' zeros and need not be in step after them; and each
    // tail only has to decode cleanly up to the next hole. Then cut them last
    // first: cutting one leaves every byte before it in place.
    QVector<bitstream::HolePlan> plans;
    for (int i = 0; i < holes.size(); ++i) {
        const bitstream::HolePlan p = bitstream::planHole(
            jpeg, holes[i].offset, holes[i].length, i > 0 ? plans.last().resumeBit : -1,
            i + 1 < holes.size() ? holes[i + 1].offset : -1);
        if (!p.ok()) {
            res.error = tr("Hole at byte %1: %2").arg(holes[i].offset).arg(p.error);
            return res;
        }
        if (p.resumeBit < 0 && i + 1 < holes.size()) {
            res.error = tr("Hole at byte %1 leaves no data before the next hole.").arg(holes[i].offset);
            return res;
        }
        plans.append(p);
    }
    // With restart markers, every interval is pinned once it is known which
    // one each hole's data resumes in. Their numbers say how many markers a
    // hole swallowed mod 8; the markers left in the scan say how many were
    // lost in all, which settles the multiples of 8 when one hole could
    // have swallowed them.
    QVector<int> tailAt(plans.size());
    // Groups of holes laid out together: without restart markers all of
    // them; with markers, those that share an interval (no marker left
    // between them), whose lost counts only the interval's end pins in sum.
    QVector<int> gFirst(plans.size(), 0), gLast(plans.size(), int(plans.size()) - 1);
    if (R > 0) {
        for (int i = 0; i < plans.size(); ++i)
            gFirst[i] = i > 0 && plans[i].interval == plans[i - 1].interval ? gFirst[i - 1] : i;
        for (int i = int(plans.size()) - 1; i >= 0; --i)
            gLast[i] = i + 1 < plans.size() && gFirst[i + 1] == gFirst[i] ? gLast[i + 1] : i;
    }
    if (R > 0) {
        const int intervals = (total + R - 1) / R;
        int extra = intervals - 1 - plans.first().markers, rest = -1;
        for (int i = 0; i < plans.size(); ++i)
            if (plans[i].swallowed < 0)
                rest = i;
            else
                extra -= plans[i].swallowed;
        if (rest >= 0 && extra >= 0) {
            plans[rest].swallowed = extra;
            // An earlier hole may have swallowed 8 more than its numbers say.
            if (extra >= 8 && plans.size() > 1) {
                res.lowConfidence = true;
                res.log << tr("the last hole is taken to have swallowed the %1 markers unaccounted for; an earlier "
                              "one may have taken 8 of them")
                               .arg(extra);
            }
        }
        else if (extra < 0 || extra % 8 != 0) {
            QStringList each;
            for (const auto &p : plans)
                each << tr("%1 after %2 markers").arg(p.swallowed).arg(p.interval);
            res.error = tr("The restart markers do not add up (%1 unaccounted for; %2 left of %3; swallowed at least: %4).")
                            .arg(extra)
                            .arg(plans.first().markers)
                            .arg(intervals - 1)
                            .arg(each.join(QStringLiteral(", ")));
            return res;
        } else if (extra > 0 && plans.size() > 1) {
            for (int i = 0; i < plans.size(); ++i)
                if (gFirst[i] != gLast[i]) {
                    res.error = tr("Holes sharing a restart interval in a file whose holes swallowed an ambiguous "
                                   "number of markers: not supported yet.");
                    return res;
                }
            const Split sp = splitSwallowed(jpeg, plans, holes, R, total, info0->mcusX, extra / 8);
            if (sp.eights.isEmpty()) {
                res.error = tr("Several holes swallowed restart markers, and no split of the %1 unaccounted for fits.")
                                .arg(extra);
                return res;
            }
            QStringList each;
            for (int i = 0; i < plans.size(); ++i) {
                plans[i].swallowed += 8 * sp.eights[i];
                each << QString::number(plans[i].swallowed);
            }
            if (sp.margin < kLowMargin)
                res.lowConfidence = true;
            res.log << tr("%1 restart markers unaccounted for, split by the bits each hole cut: %2 swallowed "
                          "(margin %3)")
                           .arg(extra)
                           .arg(each.join(QLatin1Char('/')))
                           .arg(sp.margin, 0, 'f', 2);
        } else
            plans[0].swallowed += extra;
        int shift = 0, prevEnd = -1;
        for (int i = 0; i < plans.size(); ++i) {
            bitstream::HolePlan &p = plans[i];
            if (gFirst[i] != gLast[i] && plans[gLast[i]].swallowed != 0) {
                res.error = tr("Holes sharing a restart interval that also swallowed markers: not supported yet.");
                return res;
            }
            if (i != gFirst[i]) {
                // Counted from the previous hole's resume point, in its interval.
                p.interval = plans[i - 1].interval;
                p.segmentEnd = plans[i - 1].segmentEnd;
                continue;
            }
            const int seg = p.interval + shift, j = seg + p.swallowed;
            if (seg <= prevEnd) {
                res.error = tr("Internal error: hole at byte %1 placed in an earlier interval.").arg(holes[i].offset);
                return res;
            }
            p.m0 = seg * R + p.m0InInterval;
            p.interval = seg;
            p.segmentEnd = p.resumeBit < 0 ? total : std::min(total, (j + 1) * R);
            tailAt[i] = p.resumeBit < 0 ? total : p.swallowed > 0 ? j * R : p.m0;
            p.missing = p.segmentEnd - p.m0 - p.tailMcus;
            if (p.segmentEnd - tailAt[i] < p.tailMcus || p.m0 >= total) {
                res.error = tr("Hole at byte %1: its data does not fit its restart interval.").arg(holes[i].offset);
                return res;
            }
            shift += p.swallowed;
            prevEnd = j;
        }
    }
    QByteArray cut = jpeg;
    for (int i = plans.size() - 1; i >= 0; --i) {
        auto next = R > 0 && plans[i].swallowed > 0 && plans[i].resumeBit >= 0
                        ? bitstream::cutWithMarkers(cut, plans[i].cutFrom, int(plans[i].cutBits), plans[i].swallowed,
                                                    plans[i].interval, &res.error)
                        : bitstream::deleteBits(cut, plans[i].cutFrom, int(plans[i].cutBits), &res.error);
        if (!next)
            return res;
        cut = *next;
    }
    const bitstream::Map cutMap = bitstream::map(cut);
    const auto cf = jr::Coefs::load(cut, &res.error);
    if (!cf)
        return res;

    // Phase B, MCUs: lay the segments out top down.
    Layout L{*cf, cf->info(), cf->quantTables(), cutMap, info0->mcusX, QVector<int>(total, -1),
             QVector<int>(total, -1), QVector<std::array<int, 4>>(plans.size() + 1, {0, 0, 0, 0}), {}, {}, {0, 0, 0}, opt.cues};
    res.mcusX = L.W;
    const int k = plans.size();
    QVector<int> segStart(k + 1), segLen(k + 1), segCut(k + 1), lostAt(k), lost(k);
    QVector<QVector<int>> bestOf(k); // per estimated hole: its counts, best first
    QVector<QVector<double>> colOf(k); // per estimated hole: its edge cues per column class
    QVector<double> pvMedOf(k, -1);    // per estimated hole: its preview cue's median, -1 without
    if (R > 0) {
        // Restart markers pin every interval: a hole alone in its interval
        // has its tail end where the interval does, and nothing else moves.
        // Holes sharing one are laid out as below, from the first one's m0.
        // The loader put each group's data in a row from that m0 (or a lone
        // tail at the start of its own interval).
        for (int x = 0; x < total; ++x)
            L.src[x] = x, L.seg[x] = 0;
        segLen[0] = 0;
        for (int i = 0; i < k; ++i) {
            const auto &p = plans[i];
            segLen[i + 1] = i < gLast[i] ? plans[i + 1].m0 : p.tailMcus;
            if (i == gFirst[i]) {
                segCut[i + 1] = gFirst[i] == gLast[i] ? tailAt[i] : p.m0;
                for (int x = p.m0; x < p.segmentEnd; ++x)
                    L.src[x] = -1, L.seg[x] = -1;
            } else
                segCut[i + 1] = segCut[i] + segLen[i];
            if (gFirst[i] == gLast[i])
                lostAt[i] = p.m0, lost[i] = p.missing, segStart[i + 1] = p.m0 + p.missing;
        }
    } else {
        // Segment lengths in the cut stream: hole i's m0 counts the MCUs
        // from the previous resume point (or the scan's start) up to it.
        segLen[0] = plans[0].m0;
        for (int i = 0; i < k; ++i)
            segLen[i + 1] = i + 1 < k ? plans[i + 1].m0 : plans[i].tailMcus;
        int ci = 0;
        for (int i = 0; i <= k; ++i) {
            segCut[i] = ci;
            ci += segLen[i];
        }
        for (int x = 0; x < segLen[0]; ++x)
            L.src[x] = x, L.seg[x] = 0;
    }
    bool pvUnverified = false;
    Preview preview = pvSrc.bytes.isEmpty() ? Preview{} : locatePreview(pvSrc.bytes, pvSrc.holes, info0->width, info0->height);
    if (!preview.isNull()) {
        L.pv = previewGrid(preview.image, preview.region, L.info);
        L.lv.resize(int(L.cf.info().mcuCount()));
        for (int m = 0; m < L.lv.size(); ++m)
            for (int c = 0, off = 0; c < std::min(L.info.numComponents, 3); off += L.info.hSamp[c] * L.info.vSamp[c], ++c) {
                double sum = 0;
                for (int b = 0; b < L.info.hSamp[c] * L.info.vSamp[c]; ++b)
                    sum += L.cf.mcu(m)[qsizetype(off + b) * 64];
                L.lv[m][c] = float(sum / (L.info.hSamp[c] * L.info.vSamp[c]) * L.q[c * 64] / 8.0 + 128);
            }
        // Checked on what is placed already, without an offset: it has to
        // show this picture (luma correlating), and its tone may sit a
        // little off the picture's.
        QVector<int> at;
        for (int x = 0; x < total; ++x)
            if (L.src[x] >= 0 && L.pv[x][0] >= 0)
                at.append(x);
        if (at.size() > 4096)
            for (int i = 0, step = int(at.size()) / 4096; i < 4096; ++i)
                at[i] = at[i * step];
        at.resize(std::min<qsizetype>(at.size(), 4096));
        QVector<double> ly, py;
        for (const int x : std::as_const(at))
            ly.append(L.lv[L.src[x]][0]), py.append(L.pv[x][0]);
        double corr = 1;
        pvUnverified = ly.size() < 64; // checked after the first pass instead
        if (!pvUnverified) {
            const double ma = std::accumulate(ly.begin(), ly.end(), 0.0) / ly.size(),
                         mb = std::accumulate(py.begin(), py.end(), 0.0) / py.size();
            double sab = 0, saa = 0, sbb = 0;
            for (int i = 0; i < ly.size(); ++i)
                sab += (ly[i] - ma) * (py[i] - mb), saa += (ly[i] - ma) * (ly[i] - ma), sbb += (py[i] - mb) * (py[i] - mb);
            corr = sab / std::max(1e-9, std::sqrt(saa * sbb));
        }
        if (corr < 0.8) {
            res.log << tr("an embedded preview (%1x%2) does not match the picture's intact part (correlation %3): not used")
                           .arg(preview.image.width())
                           .arg(preview.image.height())
                           .arg(corr, 0, 'f', 2);
            L.pv.clear(), L.lv.clear();
            preview = {};
        } else {
            for (int c = 0; c < std::min(L.info.numComponents, 3); ++c) {
                QVector<double> d;
                for (const int x : std::as_const(at))
                    d.append(L.lv[L.src[x]][c] - L.pv[x][c]);
                L.pvBias[c] = d.size() >= 64 ? median(d) : 0;
            }
            res.log << tr("using the embedded preview (%1x%2, correlation %3) to place and color the segments%4")
                           .arg(preview.image.width())
                           .arg(preview.image.height())
                           .arg(pvUnverified ? tr("to be checked") : QString::number(corr, 'f', 2))
                           .arg(preview.region == QRectF(0, 0, info0->width, info0->height)
                                    ? QString()
                                    : tr(" (it shows only the frame's middle)"));
        }
    }
    // Segment i+1 (the data after hole i) at final position from + M.
    const auto place = [&](Layout &l, int i, int from, int M) {
        for (int t = 0; t < segLen[i + 1]; ++t)
            l.src[from + M + t] = segCut[i + 1] + t, l.seg[from + M + t] = i + 1;
        dropLead(l, from + M, segLen[i + 1]);
    };
    int pos = segLen[0];
    for (int i = 0; i < k; ++i) {
        const auto &p = plans[i];
        const int len = segLen[i + 1], ct = segCut[i + 1];
        const int groupEnd = R > 0 ? plans[gFirst[i]].segmentEnd : total;
        if (R > 0 && i == gFirst[i])
            pos = p.m0;
        QString how;
        Outcome oc;
        oc.offset = holes[i].offset;
        oc.resumed = len;
        if (R == 0 || gFirst[i] != gLast[i]) {
            int after = 0;
            for (int j = i + 1; j <= gLast[i]; ++j)
                after += segLen[j + 1];
            const int forced = groupEnd - pos - len - after; // what is left if no later hole lost anything
            const Choice est = len > 0 ? chooseMissing(L, pos, ct, len, p.cutBits, forced) : Choice{};
            bestOf[i] = est.best;
            colOf[i] = est.col;
            pvMedOf[i] = est.pvMed;
            oc.bitsBest = est.bitsBest, oc.previewAt = est.pvBest < 0 ? -1 : pos + est.pvBest;
            oc.edgeColumn = est.edgeClass < 0 ? -1 : (pos + est.edgeClass) % L.W;
            oc.previewMargin = est.pvMargin;
            int M = forced;
            if (i < gLast[i]) {
                if (est.missing < 0) {
                    res.error = tr("Hole at byte %1: no way to place the data after it.").arg(holes[i].offset);
                    return res;
                }
                // Look one hole ahead: a segment placed wrong puts the next
                // segment's first row under the wrong rows, which its own
                // cues see. Score the best few counts jointly with the next
                // hole's best (or, for the last, its forced) count.
                QVector<QPair<double, int>> joint;
                for (int c = 0; c < std::min<qsizetype>(kBeam, est.best.size()); ++c) {
                    const int m = est.best[c];
                    Layout L2 = L;
                    place(L2, i, pos, m);
                    const int pos2 = pos + m + len, len2 = segLen[i + 2];
                    const int forced2 = forced - m;
                    if (forced2 < 0 || len2 <= 0)
                        continue;
                    const Choice next = chooseMissing(L2, pos2, segCut[i + 2], len2, plans[i + 1].cutBits, forced2);
                    if (next.missing < 0)
                        continue;
                    const double s2 = i + 1 == gLast[i] ? next.score.value(forced2) : next.score.value(next.missing);
                    joint.append({est.score[m] * s2, m});
                }
                std::sort(joint.begin(), joint.end());
                M = joint.isEmpty() ? est.missing : joint[0].second;
                const double margin =
                    joint.size() > 1 ? joint[1].first / std::max(1e-12, joint[0].first) : est.margin;
                oc.how = QStringLiteral("estimated");
                oc.margin = margin;
                if (margin < kLowMargin)
                    res.lowConfidence = true;
                how = tr("estimated %1 (alone %2, joint margin %3%4)")
                          .arg(M)
                          .arg(est.why)
                          .arg(margin, 0, 'f', 2)
                          .arg(margin < kLowMargin ? tr(", LOW CONFIDENCE") : QString());
            } else {
                how = tr("forced by the MCU count");
                oc.how = QStringLiteral("forced");
                oc.margin = est.margin;
                oc.agrees = est.missing < 0 || est.missing == M;
                // The picture clearly says otherwise, or an earlier estimate
                // may have shifted what this count is forced to.
                if (!oc.agrees && (est.margin >= kLowMargin || gLast[i] > gFirst[i]))
                    res.lowConfidence = true;
                if (est.missing >= 0)
                    how += tr("; the edges alone say %1 (margin %2)%3")
                               .arg(est.missing)
                               .arg(est.margin, 0, 'f', 2)
                               .arg(est.missing == M ? tr(", agreeing") : tr(", DISAGREEING"));
            }
            if (M < 0) {
                res.error = tr("Hole at byte %1: the MCU count does not add up (%2).").arg(holes[i].offset).arg(M);
                return res;
            }
            lostAt[i] = pos, lost[i] = M;
            segStart[i + 1] = pos + M;
            place(L, i, pos, M);
            pos += M + len;
        } else {
            how = p.swallowed > 0 ? tr("pinned by the restart markers; %1 swallowed").arg(p.swallowed)
                                  : tr("pinned by the restart interval");
            oc.how = QStringLiteral("restart interval");
            place(L, i, p.m0, lost[i]);
        }
        fitDc(L, i + 1, segStart[i + 1], len);
        oc.lostAt = lostAt[i];
        oc.lost = lost[i];
        res.outcomes.append(oc);
        res.log << tr("hole at byte %1 (+%2): cut %3 bits (%4 the broken MCU's rest), %5 MCUs lost at %6 (%7), "
                      "%8 MCUs resume, %9 leading MCUs dropped, DC offset %10 %11 %12, %13 clean candidates")
                       .arg(holes[i].offset)
                       .arg(holes[i].length)
                       .arg(p.cutBits)
                       .arg(p.skipBits)
                       .arg(lost[i])
                       .arg(lostAt[i])
                       .arg(how)
                       .arg(len)
                       .arg(std::min(len, kLeadDrop))
                       .arg(L.delta[i + 1][0])
                       .arg(L.delta[i + 1][1])
                       .arg(L.delta[i + 1][2])
                       .arg(p.candidates);
    }
    // Lays the holes a..b of a group out again from final position `start`
    // (the group ending at `end`) with the counts in lost[].
    const auto relayout = [&](int a, int b, int start, int end) {
        for (int x = start; x < end; ++x)
            L.src[x] = -1, L.seg[x] = -1;
        int p = start;
        for (int i = a; i <= b; ++i) {
            lostAt[i] = p, segStart[i + 1] = p + lost[i];
            place(L, i, p, lost[i]);
            p += lost[i] + segLen[i + 1];
        }
    };
    // Rows, over every hole of a group at once. The edge cues see a count's
    // column only, the bits its rows, and the bits are a fifth off on a loss
    // of a few rows: a hole that took a row too many leaves a later one short,
    // where the MCU count forces a wrong column. So keep each hole's best
    // columns and choose the rows of all of them together, the counts summing
    // to the group's loss exactly, minimizing the product of the first pass's
    // scores. Each count is scored where the first pass put its lost run:
    // shifting the rows above by whole rows barely changes its cues.
    QVector<int> joined(k, 0);
    for (int a = 0; a < k && opt.joint; ++a) {
        if (R > 0 ? gFirst[a] != a || gFirst[a] == gLast[a] : a > 0)
            continue;
        const int b = R > 0 ? gLast[a] : k - 1;
        const int start = R > 0 ? plans[a].m0 : segLen[0], end = R > 0 ? plans[a].segmentEnd : total;
        int budget = end - start;
        for (int i = a; i <= b; ++i)
            budget -= segLen[i + 1];
        const int W = L.W;
        const auto colAt = [&](int i, int M) { return colOf[i].isEmpty() ? 1.0 : std::max(1e-9, colOf[i][M % W]); };
        // Per hole, from the last: the layout with its lost run and all after it empty.
        QVector<QVector<QPair<int, double>>> cand(b - a + 1);
        Layout Lt = L, Lb = L;
        QHash<int, double> lastCost;
        for (int i = b; i >= a; --i) {
            for (int x = lostAt[i]; x < end; ++x)
                Lt.src[x] = -1, Lt.seg[x] = -1;
            const auto cost = [&, i](const Layout &l, int M) {
                return std::log(colAt(i, M))
                    + std::log(bitsFactor(l, bitError(l, lostAt[i], segCut[i + 1], segLen[i + 1], plans[i].cutBits, M)));
            };
            if (i == b) {
                Lb.src = Lt.src, Lb.seg = Lt.seg;
                continue;
            }
            QVector<int> classes;
            for (int c = 0; c < W; ++c)
                classes.append(c);
            std::partial_sort(classes.begin(), classes.begin() + std::min(3, W), classes.end(),
                              [&](int x, int y) { return colAt(i, x) < colAt(i, y); });
            classes.resize(std::min(3, W));
            // Another column only for a hole starved of MCUs (its bits say it
            // lost far more, the count left forced a column on it), and only
            // one the edges prefer: elsewhere the first pass weighed the
            // columns against the next hole's cues too, which this does not.
            const double own = colAt(i, lost[i]);
            const bool starved = bitError(Lt, lostAt[i], segCut[i + 1], segLen[i + 1], plans[i].cutBits, lost[i]) > 0.5;
            classes.removeIf([&](int c) { return (!starved && (L.pv.isEmpty() || L.cues.preview <= 0)) || colAt(i, c) >= own; });
            classes.append(lost[i] % W);
            for (const int c : std::as_const(classes))
                for (int r = lost[i] / W - 3; r <= lost[i] / W + 3; ++r)
                    if (const int M = c + r * W; M >= 0 && M <= budget)
                        cand[i - a].append({M, cost(Lt, M) + kRowTie * std::abs(M - lost[i]) / W});
        }
        const auto costLast = [&](int M) {
            auto it = lastCost.find(M);
            if (it == lastCost.end())
                it = lastCost.insert(M, kRowTie * std::abs(M - lost[b]) / W + std::log(colAt(b, M))
                                            + std::log(bitsFactor(Lb, bitError(Lb, lostAt[b], segCut[b + 1],
                                                                               segLen[b + 1], plans[b].cutBits, M))));
            return *it;
        };
        // The preview sees where a segment lands, and with the counts before
        // it summing to `used`, segment i+1 starts at start + used + the
        // segments before it.
        QVector<int> prefix(b - a + 1, 0);
        for (int i = a + 1; i <= b; ++i)
            prefix[i - a] = prefix[i - a - 1] + segLen[i];
        QHash<qint64, double> pvCache;
        const auto pvTerm = [&](int i, int used) {
            if (pvMedOf[i] <= 0)
                return 0.0;
            const qint64 key = (qint64(i) << 32) | quint32(used);
            auto it = pvCache.find(key);
            if (it == pvCache.end()) {
                const double c = previewCost(L, start + used + prefix[i - a], segCut[i + 1], segLen[i + 1]);
                it = pvCache.insert(key, c >= 0 ? std::log(weigh(std::max(1e-9, c) / pvMedOf[i], L.cues.preview)) : 0.0);
            }
            return *it;
        };
        // Stage by stage: MCUs used so far -> best cost, and the count that got there.
        // Ordered, so that ties resolve the same in every run (a QHash's order is seeded per process).
        QVector<QMap<int, QPair<double, int>>> stage(b - a + 1);
        stage[0].insert(0, {0.0, 0});
        for (int i = a; i < b; ++i) {
            QMap<int, QPair<double, int>> &next = stage[i - a + 1];
            for (auto it = stage[i - a].cbegin(); it != stage[i - a].cend(); ++it)
                for (const auto &[M, c] : std::as_const(cand[i - a])) {
                    const int used = it.key() + M;
                    if (used > budget)
                        continue;
                    const double v = it.value().first + c + pvTerm(i, used);
                    auto n = next.find(used);
                    if (n == next.end())
                        next.insert(used, {v, M});
                    else if (v < n->first)
                        *n = {v, M};
                }
            if (next.size() > 5000) {
                QVector<double> v;
                for (const auto &e : std::as_const(next))
                    v.append(e.first);
                std::nth_element(v.begin(), v.begin() + 5000, v.end());
                const double cut = v[5000];
                next.removeIf([cut](const auto &e) { return e.value().first >= cut; });
            }
        }
        int bestUsed = -1;
        double bestCost = 0;
        for (auto it = stage[b - a].cbegin(); it != stage[b - a].cend(); ++it) {
            const double v = it.value().first + costLast(budget - it.key());
            if (bestUsed < 0 || v < bestCost)
                bestUsed = it.key(), bestCost = v;
        }
        double nowCost = costLast(lost[b]);
        for (int i = a, used = 0; i < b; ++i) {
            used += lost[i];
            nowCost += pvTerm(i, used);
            Layout Li = L;
            for (int x = lostAt[i]; x < end; ++x)
                Li.src[x] = -1, Li.seg[x] = -1;
            nowCost += std::log(colAt(i, lost[i]))
                + std::log(bitsFactor(Li, bitError(Li, lostAt[i], segCut[i + 1], segLen[i + 1], plans[i].cutBits, lost[i])));
        }
        if (bestUsed < 0 || std::exp(bestCost - nowCost) >= opt.refineGain)
            continue;
        QVector<int> counts(b - a + 1);
        counts[b - a] = budget - bestUsed;
        for (int i = b - 1, used = bestUsed; i >= a; --i) {
            counts[i - a] = stage[i - a + 1].value(used).second;
            used -= counts[i - a];
        }
        for (int i = a; i <= b; ++i)
            if (counts[i - a] != lost[i]) {
                res.log << tr("rows: hole %1 lost %2 MCUs, not %3 (cost ratio over the group %4)")
                               .arg(i)
                               .arg(counts[i - a])
                               .arg(lost[i])
                               .arg(std::exp(bestCost - nowCost), 0, 'f', 2);
                lost[i] = counts[i - a], joined[i] = 1;
            }
        relayout(a, b, start, end);
        for (int i = a; i <= b; ++i) {
            fitDc(L, i + 1, segStart[i + 1], segLen[i + 1]);
            res.outcomes[i].lostAt = lostAt[i];
            res.outcomes[i].lost = lost[i];
            if (joined[i])
                res.outcomes[i].how = QStringLiteral("joint");
        }
    }
    // A preview the first segment was too short to check: against every
    // segment placed now, each at its offset. One that does not show this
    // picture has placed them by nonsense, so the repair starts over without.
    if (pvUnverified) {
        QVector<double> ly, py;
        for (int x = 0; x < total; x += std::max(1, total / 8192))
            if (L.src[x] >= 0 && L.seg[x] >= 0 && L.pv[x][0] >= 0)
                ly.append(L.lv[L.src[x]][0] + L.delta[L.seg[x]][0] * (L.q[0] / 8.0)), py.append(L.pv[x][0]);
        double corr = 0;
        if (ly.size() >= 64) {
            const double ma = std::accumulate(ly.begin(), ly.end(), 0.0) / ly.size(),
                         mb = std::accumulate(py.begin(), py.end(), 0.0) / py.size();
            double sab = 0, saa = 0, sbb = 0;
            for (int i = 0; i < ly.size(); ++i)
                sab += (ly[i] - ma) * (py[i] - mb), saa += (ly[i] - ma) * (ly[i] - ma), sbb += (py[i] - mb) * (py[i] - mb);
            corr = sab / std::max(1e-9, std::sqrt(saa * sbb));
        }
        if (corr < 0.8) {
            Result r = repairImpl(jpeg, holes, opt, {});
            r.log.prepend(tr("the embedded preview does not match the picture (correlation %1 after placing): "
                             "repaired without it")
                              .arg(corr, 0, 'f', 2));
            return r;
        }
        res.log << tr("the embedded preview matches the placed picture (correlation %1)").arg(corr, 0, 'f', 2);
    }
    // Second pass, with every segment placed: shift runs of segments sideways.
    // Each estimate above saw only the rows above its segment, so one placed
    // a few MCUs off drags the next ones along, which align to it. Moving the
    // segments after holes i..j-1 together by kk (hole i loses kk more, hole j
    // kk fewer, nothing else moves) changes only the seams at the block's
    // first and last rows: scored against the rows above and, what the first
    // pass could not see, the rows below, with the wrap and bits cues.
    {
        const int nCut = int(L.cf.info().mcuCount());
        std::vector<QVector<double>> edges(size_t(2 * nCut));
        const auto lumaEdge = [&](int mcu, bool bottom) -> const QVector<double> & {
            QVector<double> &e = edges[size_t(2 * mcu + (bottom ? 1 : 0))];
            if (e.isEmpty())
                e = L.edge(mcu, 0, bottom ? dctedge::Bottom : dctedge::Top);
            return e;
        };
        const int W = L.W;
        const auto segEnd = [&](int s) { return segStart[s] + segLen[s]; };
        // Seam cost across the block's top (or bottom) row when the block
        // [oS, oE) moves by kk: mean absolute luma step to the nearest placed
        // row outside it, the median step per pair of segments taken out
        // (their DC offsets differ). {cost, samples}. Pairs of segments with
        // fewer than 6 MCUs side by side are left out.
        const auto window = [&](int oS, int oE, int kk, bool top) -> QPair<double, int> {
            const int nS = oS + kk, nE = oE + kk;
            const auto srcAt = [&](int p) { return p >= nS && p < nE ? L.src[p - kk] : p >= oS && p < oE ? -1 : L.src[p]; };
            const auto segAt = [&](int p) { return p >= nS && p < nE ? L.seg[p - kk] : p >= oS && p < oE ? -1 : L.seg[p]; };
            QMap<qint64, QVector<double>> diffs; // ordered: the sum below is the same in every run
            const int from = top ? nS : std::max(nS, nE - W), to = top ? std::min(nE, nS + W) : nE;
            for (int p = from; p < to; ++p) {
                const int sp = srcAt(p);
                if (sp < 0)
                    continue;
                int q = top ? p - W : p + W;
                for (int n = 0; q >= 0 && q < total && srcAt(q) < 0 && n < 8; ++n)
                    q += top ? -W : W;
                if (q < 0 || q >= total || srcAt(q) < 0)
                    continue;
                const QVector<double> &e1 = lumaEdge(sp, !top), &e2 = lumaEdge(srcAt(q), top);
                QVector<double> &v = diffs[(qint64(segAt(q)) << 32) | quint32(segAt(p))];
                for (int x = 0; x < e1.size(); ++x)
                    v.append(e1[x] - e2[x]);
            }
            double sum = 0;
            int n = 0;
            for (const QVector<double> &v : std::as_const(diffs)) {
                // A median over a few MCUs fits them: too few say nothing.
                if (v.size() < 6 * 8 * L.info.hSamp[0])
                    continue;
                const double m = median(v);
                for (double d : v)
                    sum += std::abs(d - m);
                n += v.size();
            }
            return {n ? sum / n : 0, n};
        };
        for (int a = 0; a < k && opt.refine; ++a) {
            if (R > 0 ? gFirst[a] != a || gFirst[a] == gLast[a] : a > 0)
                continue;
            const int b = R > 0 ? gLast[a] : k - 1;
            const int start = R > 0 ? plans[a].m0 : segLen[0], end = R > 0 ? plans[a].segmentEnd : total;
            QVector<int> moved(k, 0);
            // Two moves can each look better than the other's state (their
            // costs are measured from where each starts): no state twice,
            // except straight back, where the stronger of the two moves wins.
            QSet<QVector<int>> seen{lost.mid(a, b - a + 1)};
            QVector<int> prev;
            double prevRatio = 1;
            for (int round = 0; round < kMaxRefineMoves; ++round) {
                // Per segment: the wrap cue per shift, relative to where it is.
                QVector<QVector<double>> wrapRel(k + 1);
                for (int s = a + 1; s <= b; ++s) {
                    const QVector<double> w = wrapEvidence(L, segStart[s], segCut[s], segLen[s], s);
                    wrapRel[s] = QVector<double>(W, 1.0);
                    if (w[0] > 0)
                        for (int c = 0; c < W; ++c)
                            if (w[c] >= 0)
                                wrapRel[s][c] = weigh(std::clamp(w[c] / w[0], 0.5, 2.0), L.cues.wrap);
                }
                const auto bitsAt = [&](int i, int pos, int M) {
                    return bitsFactor(L, bitError(L, pos, segCut[i + 1], segLen[i + 1], plans[i].cutBits, M));
                };
                double best = opt.refineGain;
                int bi = -1, bj = -1, bk = 0;
                for (int i = a; i < b; ++i) {
                    // Its own best counts, each give or take two (a count is often
                    // ranked a step off, the lead it drops being junk).
                    QVector<int> shifts;
                    for (int c = 0; c < std::min<qsizetype>(8, bestOf[i].size()); ++c)
                        for (int d = -2; d <= 2; ++d)
                            if (const int kk = bestOf[i][c] + d - lost[i]; kk && !shifts.contains(kk))
                                shifts.append(kk);
                    for (const int kk : {-2, -1, 1, 2})
                        if (!shifts.contains(kk))
                            shifts.append(kk);
                    for (const int kk : shifts) {
                        // Columns only: rows are the joint pass's, which the
                        // seams here cannot judge.
                        if (lost[i] + kk < 0 || std::abs(kk) >= W)
                            continue;
                        const QPair<double, int> top0 = window(segStart[i + 1], segEnd(i + 1), 0, true);
                        double wrap = 1;
                        for (int j = i + 1; j <= b && j - i <= kMaxRefineRun; ++j) {
                            wrap *= wrapRel[j][((kk % W) + W) % W];
                            // The preview, per segment moved: where it lands against where it is.
                            if (const double p0 = L.cues.preview > 0 ? previewCost(L, segStart[j], segCut[j], segLen[j]) : -1; p0 > 0) {
                                const double p1 = previewCost(L, segStart[j] + kk, segCut[j], segLen[j]);
                                if (p1 >= 0)
                                    wrap *= weigh(std::clamp(p1 / p0, 0.5, 2.0), L.cues.preview);
                            }
                            if (lost[j] - kk < 0)
                                continue;
                            QVector<int> state = lost.mid(a, b - a + 1);
                            state[i - a] += kk, state[j - a] -= kk;
                            if (seen.contains(state) && state != prev)
                                continue;
                            const int oS = segStart[i + 1], oE = segEnd(j);
                            const QPair<double, int> t0 = oE - oS >= W ? top0 : window(oS, oE, 0, true);
                            const QPair<double, int> t1 = window(oS, oE, kk, true);
                            const QPair<double, int> b0 = window(oS, oE, 0, false), b1 = window(oS, oE, kk, false);
                            double old = 0, now = 0;
                            if (t0.second >= 32 && t1.second >= 32)
                                old += t0.first, now += t1.first;
                            if (b0.second >= 32 && b1.second >= 32)
                                old += b0.first, now += b1.first;
                            if (old <= 0)
                                continue;
                            // Bits only guard: the first pass weighed them already, and
                            // against seams that move by a tenth they would decide alone.
                            if (bitsAt(i, lostAt[i], lost[i] + kk) > 1.5 * bitsAt(i, lostAt[i], lost[i])
                                || bitsAt(j, lostAt[j] + kk, lost[j] - kk) > 1.5 * bitsAt(j, lostAt[j], lost[j]))
                                continue;
                            const double ratio = weigh(now / old, L.cues.level) * wrap;
                            if (ratio < best)
                                best = ratio, bi = i, bj = j, bk = kk;
                        }
                    }
                }
                if (bi < 0)
                    break;
                QVector<int> next = lost.mid(a, b - a + 1);
                next[bi - a] += bk, next[bj - a] -= bk;
                const bool back = next == prev;
                if (back && best >= prevRatio)
                    break;
                prev = lost.mid(a, b - a + 1), prevRatio = best;
                lost[bi] += bk, lost[bj] -= bk;
                seen.insert(next);
                moved[bi] = moved[bj] = 1;
                relayout(a, b, start, end);
                res.log << tr("refined: the segments after holes %1..%2 moved by %3 MCUs (cost ratio %4)")
                               .arg(bi)
                               .arg(bj - 1)
                               .arg(bk)
                               .arg(best, 0, 'f', 2);
                if (back)
                    break;
            }
            if (!moved.contains(1))
                continue;
            for (int i = a; i <= b; ++i) {
                fitDc(L, i + 1, segStart[i + 1], segLen[i + 1]);
                res.outcomes[i].lostAt = lostAt[i];
                res.outcomes[i].lost = lost[i];
                if (moved[i])
                    res.outcomes[i].how = QStringLiteral("refined");
            }
        }
    }
    res.plans = plans;
    for (int i = 0; R > 0 && i < k; ++i)
        if (i == gFirst[i] && gFirst[i] != gLast[i]) {
            // A group fills its stretch, from its m0 to its interval's end.
            int sum = 0;
            for (int j = i; j <= gLast[i]; ++j)
                sum += lost[j] + segLen[j + 1];
            if (sum != plans[i].segmentEnd - plans[i].m0) {
                res.error = tr("Internal error: %1 MCUs laid out in an interval stretch of %2.")
                                .arg(sum)
                                .arg(plans[i].segmentEnd - plans[i].m0);
                return res;
            }
        }
    if (R == 0) {
        // Everything accounted for: the segments and the lost runs fill the
        // frame, and the cut stream decodes cleanly through every segment.
        int sum = 0;
        for (int i = 0; i <= k; ++i)
            sum += segLen[i] + (i < k ? lost[i] : 0);
        if (sum != total) {
            res.error = tr("Internal error: %1 MCUs laid out for %2.").arg(sum).arg(total);
            return res;
        }
        if (cutMap.firstAnomaly >= 0 && cutMap.firstAnomaly < total - std::accumulate(lost.begin(), lost.end(), 0)) {
            res.error = tr("The stream with the holes cut does not decode cleanly (MCU %1).").arg(cutMap.firstAnomaly);
            return res;
        }
    }

    // One op list: put the lost MCUs back, then each segment at its DC level.
    const int X = info0->mcusX;
    QVector<jr::Op> ops;
    for (int i = 0; i < k; ++i) {
        if (R > 0 && gFirst[i] != gLast[i]) {
            // A group's data sits in a row from its m0, blanks behind it to
            // the interval's end: delete those, then insert each lost run.
            if (i == gFirst[i]) {
                int sum = 0;
                for (int j = i; j <= gLast[i]; ++j)
                    sum += lost[j];
                const int end = plans[i].segmentEnd;
                if (sum > 0)
                    ops.append(jr::Op::deleteMcus(sum, jr::Scope::runFrom((end - sum) / X, (end - sum) % X)));
            }
            if (lost[i] > 0)
                ops.append(jr::Op::insertMcus(lost[i], jr::Scope::runFrom(lostAt[i] / X, lostAt[i] % X)));
        } else if (R > 0) {
            // The loader put the tail at the start of its interval (or at m0)
            // and left the rest of the interval blank: delete that blank
            // first, then insert as much in front, so that nothing is pushed
            // off the end of the image.
            const int move = plans[i].segmentEnd - tailAt[i] - plans[i].tailMcus;
            if (move <= 0)
                continue;
            const int blank = plans[i].segmentEnd - move;
            ops.append(jr::Op::deleteMcus(move, jr::Scope::runFrom(blank / X, blank % X)));
            ops.append(jr::Op::insertMcus(move, jr::Scope::runFrom(tailAt[i] / X, tailAt[i] % X)));
        } else if (lost[i] > 0)
            ops.append(jr::Op::insertMcus(lost[i], jr::Scope::runFrom(lostAt[i] / X, lostAt[i] % X)));
    }
    for (int i = 1; i <= k; ++i)
        for (int c = 0; c < info0->numComponents && c < 4; ++c)
            if (L.delta[i][c] != 0 && segLen[i] > 0)
                ops.append(jr::Op::cdelta(c, L.delta[i][c],
                                          jr::Scope::runFrom(segStart[i] / X, segStart[i] % X, segLen[i])));
    // An insert fills its lost run with copies of the n MCUs in front of it,
    // raw: the previous segment's last ones, or an earlier lost run's copies.
    // Each takes the offset of the segment it was copied from, or a DC chain
    // that drifted far (it does at quality 100) stays out of range there.
    const auto laidOut = [&](int i) { return R == 0 || gFirst[i] != gLast[i]; };
    const auto copiedFrom = [&](int p) {
        for (bool again = true; again;) {
            again = false;
            for (int j = 0; j < k; ++j)
                if (laidOut(j) && p >= lostAt[j] && p < lostAt[j] + lost[j]) {
                    p -= lost[j], again = true;
                    break;
                }
        }
        for (int i = 1; i <= k; ++i)
            if (p >= segStart[i] && p < segStart[i] + segLen[i])
                return i;
        return 0;
    };
    for (int i = 0; i < k; ++i) {
        if (!laidOut(i))
            continue;
        for (int t = 0; t < lost[i];) {
            const int s = copiedFrom(lostAt[i] + t);
            int n = 1;
            while (t + n < lost[i] && copiedFrom(lostAt[i] + t + n) == s)
                ++n;
            for (int c = 0; c < info0->numComponents && c < 4; ++c)
                if (s > 0 && L.delta[s][c] != 0)
                    ops.append(jr::Op::cdelta(c, L.delta[s][c],
                                              jr::Scope::runFrom((lostAt[i] + t) / X, (lostAt[i] + t) % X, n)));
            t += n;
        }
    }
    res.lost = QByteArray(total, 0);
    for (int x = 0; x < total; ++x)
        res.lost[x] = L.src[x] < 0 ? 1 : 0;
    auto stage1 = jr::apply(cut, ops, &res.error);
    if (!stage1)
        return res;
    res.jpeg = *stage1;
    res.preview = preview;
    return res;
}

// `left` with the MCUs whose pixels lie wholly inside `region` (the frame's
// part a preview shows) kept, the rest cleared.
QByteArray insideRegion(const QByteArray &left, const jr::Info &info, QRectF region)
{
    QByteArray out = left;
    for (int m = 0; m < out.size(); ++m) {
        const QRectF mcu(m % info.mcusX * info.mcuWidth, m / info.mcusX * info.mcuHeight, info.mcuWidth, info.mcuHeight);
        if (!region.contains(mcu.intersected(QRectF(0, 0, info.width, info.height))))
            out[m] = 0;
    }
    return out;
}

// The preview laid over the whole frame where it shows it (black elsewhere,
// which nothing reads: only MCUs inside the region are filled from it).
QImage previewCanvas(const Preview &preview, const jr::Info &info)
{
    if (preview.region == QRectF(0, 0, info.width, info.height))
        return preview.image;
    const QRect r = preview.region.toAlignedRect().intersected(QRect(0, 0, info.width, info.height));
    const QImage scaled = preview.image.scaled(r.size(), Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
                              .convertToFormat(QImage::Format_RGB888);
    QImage canvas(info.width, info.height, QImage::Format_RGB888);
    canvas.fill(Qt::black);
    for (int y = 0; y < scaled.height(); ++y)
        std::memcpy(canvas.scanLine(r.y() + y) + 3 * r.x(), scaled.constScanLine(y), size_t(3 * scaled.width()));
    return canvas;
}

} // namespace

Result place(const QByteArray &jpeg, QVector<Hole> holes, const PlaceOptions &options)
{
    return repairImpl(jpeg, holes, options, options.usePreview ? PreviewSource{jpeg, holes} : PreviewSource{});
}

Preview findPreview(const QByteArray &jpeg, const QVector<Hole> &holes, int width, int height)
{
    return locatePreview(jpeg, holes, width, height);
}

namespace {
// A fill's patch for a file with lostCoefs, with every coefficient some scan
// delivered put back: a fill supplies only what is missing.
bool keepDelivered(const Result &placed, jr::Op &op, QString *error)
{
    const auto c = jr::Coefs::load(placed.jpeg, error);
    if (!c)
        return false;
    const jr::Info info = c->info();
    const int per = info.blocksPerMcu * 64;
    const auto *lost = reinterpret_cast<const quint64 *>(placed.lostCoefs.constData());
    if (placed.lostCoefs.size() != qsizetype(info.mcuCount()) * info.blocksPerMcu * 8 ||
        op.scope.kind() != JR_SCOPE_MASK) {
        if (error)
            *error = tr("The lost coefficients do not match this file.");
        return false;
    }
    const QByteArray &mask = op.scope.maskBytes();
    auto *patch = reinterpret_cast<qint16 *>(op.coefs.data());
    qsizetype k = 0;
    for (int m = 0; m < mask.size(); ++m) {
        if (!mask[m])
            continue;
        const qint16 *cur = c->mcu(m);
        for (int b = 0; b < info.blocksPerMcu; ++b) {
            const quint64 gone = lost[qsizetype(m) * info.blocksPerMcu + b];
            for (int z = 0; z < 64; ++z)
                if (!((gone >> z) & 1)) {
                    const int n = b * 64 + bitio::kNatural[z];
                    patch[k * per + n] = cur[n];
                }
        }
        ++k;
    }
    return true;
}
} // namespace

bool fillLost(Result &placed, const FillOptions &options, QString *error)
{
    QByteArray left = placed.lost;
    const auto count = [](const QByteArray &m) { return int(std::count(m.begin(), m.end(), char(1))); };
    for (const FillStrategy how : options.chain) {
        const int n = count(left);
        if (n == 0)
            break;
        const auto info = jr::probe(placed.jpeg, error);
        if (!info)
            return false;
        QByteArray mask = left;
        std::optional<jr::Op> op;
        QString what;
        switch (how) {
        case FillStrategy::None:
            continue;
        case FillStrategy::Soft: {
            // Missing detail stays 0, which costs sharpness only; a missing DC
            // would leave a grey block, so those blocks get their DC (and what
            // else is missing) from the rows above and below.
            QByteArray dcLost(left.size(), 0);
            if (!placed.lostCoefs.isEmpty()) {
                const auto *lost = reinterpret_cast<const quint64 *>(placed.lostCoefs.constData());
                for (int m = 0; m < left.size(); ++m)
                    for (int b = 0; b < info->blocksPerMcu && left[m]; ++b)
                        if (lost[qsizetype(m) * info->blocksPerMcu + b] & 1)
                            dcLost[m] = 1;
            }
            const int kept = n - count(dcLost);
            if (kept)
                placed.log << tr("left %1 MCUs soft (the detail no scan delivered stays out)").arg(kept);
            std::fill(left.begin(), left.end(), char(0));
            if (count(dcLost) == 0)
                continue;
            mask = dcLost;
            op = fillOp(placed.jpeg, *info, mask, count(mask), error);
            what = tr("(their lost DC) by interpolating between the rows above and below");
            break;
        }
        case FillStrategy::Interpolate:
            op = fillOp(placed.jpeg, *info, mask, n, error);
            what = tr("by interpolating between the rows above and below");
            break;
        case FillStrategy::Preview: {
            if (placed.preview.isNull()) {
                placed.log << tr("no preview to fill from");
                continue;
            }
            // shortcut: a CMYK file's preview is color-managed and the file decodes naively, so
            // their colors differ; skipped rather than fit. Fit preview colors to the kept MCUs if CMYK files matter.
            if (info->numComponents == 4) {
                placed.log << tr("not filling from the preview: its colors do not match a CMYK file's");
                continue;
            }
            mask = insideRegion(left, *info, placed.preview.region);
            if (count(mask) == 0)
                continue;
            const auto aligned = fill::align(previewCanvas(placed.preview, *info), *info, error);
            if (!aligned)
                return false;
            op = fill::build(placed.jpeg, *info, *aligned, mask, fill::planFor(mask, *info), {0, 0}, error);
            what = tr("from the embedded preview");
            break;
        }
        case FillStrategy::Reference: {
            QImage ref(options.referencePath);
            if (ref.isNull()) {
                if (error)
                    *error = tr("Cannot read the reference picture %1.").arg(options.referencePath);
                return false;
            }
            const auto aligned = fill::align(ref.convertToFormat(QImage::Format_RGB888), *info, error);
            if (!aligned)
                return false;
            op = fill::build(placed.jpeg, *info, *aligned, mask, fill::planFor(mask, *info), options.referenceOffset,
                             error);
            what = tr("from the reference picture");
            break;
        }
        case FillStrategy::Lama: {
            QString why;
            aifill::Settings s;
            s.lamaModelPath = options.lamaModelPath;
            s.lamaUseGpu = options.lamaGpu;
            const auto provider = aifill::makeLamaProvider(s);
            if (!aifill::localModelSupported(&why) || !provider->available(&why)) {
                if (error)
                    *error = tr("The local model cannot run: %1").arg(why);
                return false;
            }
            const auto rgb = jr::decodeRgb(placed.jpeg, error);
            if (!rgb)
                return false;
            const auto made = aifill::run(*provider, *rgb, mask, *info, QString(), options.quarterTurns,
                                          options.progress, [] { return false; }, error);
            if (!made)
                return false;
            const auto aligned = fill::align(made->image, *info, error);
            if (!aligned)
                return false;
            op = fill::build(placed.jpeg, *info, *aligned, mask, fill::planFor(mask, *info), {0, 0}, error);
            what = tr("with the local model (made up, not recovered)");
            break;
        }
        }
        if (!op)
            return false;
        if (!placed.lostCoefs.isEmpty() && !keepDelivered(placed, *op, error))
            return false;
        const auto filled = jr::apply(placed.jpeg, {*op}, error);
        if (!filled)
            return false;
        placed.jpeg = *filled;
        const int done = count(mask);
        placed.filledMcus += done;
        for (int m = 0; m < left.size(); ++m)
            if (mask[m])
                left[m] = 0;
        placed.log << tr("filled %1 MCUs %2").arg(done).arg(what);
    }
    return true;
}

Result repair(const QByteArray &jpeg, QVector<Hole> holes, const Options &options)
{
    Result r = place(jpeg, holes, options.place);
    if (r.ok() && options.doFill)
        fillLost(r, options.fill, &r.error);
    return r;
}

bool writeLostSidecar(const QString &path, const LostSidecar &sc, QString *error)
{
    QJsonArray holesOut, runs;
    for (const Hole &h : sc.holes)
        holesOut.append(QJsonArray{double(h.offset), double(h.length)});
    for (int m = 0; m < sc.lost.size();) {
        if (!sc.lost[m]) {
            ++m;
            continue;
        }
        int n = 1;
        while (m + n < sc.lost.size() && sc.lost[m + n])
            ++n;
        runs.append(QJsonArray{m, n});
        m += n;
    }
    const QJsonObject o{{QStringLiteral("version"), 1},       {QStringLiteral("input"), sc.input},
                        {QStringLiteral("holes"), holesOut},  {QStringLiteral("mcusX"), sc.mcusX},
                        {QStringLiteral("mcusY"), sc.mcusY},  {QStringLiteral("lost"), runs}};
    QJsonObject withCoefs = o;
    if (!sc.lostCoefs.isEmpty()) // 8 bytes a block, mostly zero: compressed
        withCoefs.insert(QStringLiteral("lostCoefs"), QString::fromLatin1(qCompress(sc.lostCoefs).toBase64()));
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly) || f.write(QJsonDocument(withCoefs).toJson()) < 0) {
        if (error)
            *error = tr("Cannot write %1: %2").arg(path, f.errorString());
        return false;
    }
    return true;
}

std::optional<LostSidecar> readLostSidecar(const QString &path, QString *error)
{
    QFile f(path);
    const auto bad = [&](const QString &why) -> std::optional<LostSidecar> {
        if (error)
            *error = tr("%1: %2").arg(path, why);
        return std::nullopt;
    };
    if (!f.open(QIODevice::ReadOnly))
        return bad(f.errorString());
    const QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
    if (o.value(QStringLiteral("version")).toInt() != 1)
        return bad(tr("not a lost-MCU sidecar (version 1)"));
    LostSidecar sc;
    sc.input = o.value(QStringLiteral("input")).toString();
    sc.mcusX = o.value(QStringLiteral("mcusX")).toInt();
    sc.mcusY = o.value(QStringLiteral("mcusY")).toInt();
    if (sc.mcusX <= 0 || sc.mcusY <= 0 || qint64(sc.mcusX) * sc.mcusY > (1 << 26))
        return bad(tr("bad grid size"));
    for (const QJsonValue &v : o.value(QStringLiteral("holes")).toArray()) {
        const QJsonArray h = v.toArray();
        sc.holes.append({qsizetype(h.at(0).toDouble()), qsizetype(h.at(1).toDouble())});
    }
    sc.lost = QByteArray(sc.mcusX * sc.mcusY, 0);
    for (const QJsonValue &v : o.value(QStringLiteral("lost")).toArray()) {
        const int m = v.toArray().at(0).toInt(-1), n = v.toArray().at(1).toInt(-1);
        if (m < 0 || n < 0 || m + n > sc.lost.size())
            return bad(tr("a lost run lies outside the grid"));
        std::fill(sc.lost.begin() + m, sc.lost.begin() + m + n, char(1));
    }
    if (o.contains(QStringLiteral("lostCoefs"))) {
        sc.lostCoefs = qUncompress(QByteArray::fromBase64(o.value(QStringLiteral("lostCoefs")).toString().toLatin1()));
        if (sc.lostCoefs.isEmpty() || sc.lostCoefs.size() % 8)
            return bad(tr("bad lost coefficients"));
    }
    return sc;
}

std::optional<Comparison> compare(const Result &repaired, const QByteArray &original, QString *error)
{
    const auto a = jr::Coefs::load(repaired.jpeg, error), b = jr::Coefs::load(original, error);
    if (!a || !b)
        return std::nullopt;
    const jr::Info info = a->info();
    if (info.mcuCount() != b->info().mcuCount()) {
        if (error)
            *error = tr("The MCU counts differ.");
        return std::nullopt;
    }
    // Per block of an MCU: its component and its pixel offset in the MCU.
    QVector<int> compOf, blkX, blkY;
    for (int c = 0; c < info.numComponents; ++c)
        for (int k = 0; k < info.hSamp[c] * info.vSamp[c]; ++k) {
            compOf.append(c);
            blkX.append(k % info.hSamp[c] * 8 * info.maxHSamp / info.hSamp[c]);
            blkY.append(k / info.hSamp[c] * 8 * info.maxVSamp / info.vSamp[c]);
        }
    Comparison out;
    QHash<int, int> dcErr[4];
    for (int m = 0; m < info.mcuCount(); ++m) {
        if (m < repaired.lost.size() && repaired.lost.at(m))
            continue;
        ++out.kept;
        const qint16 *x = a->mcu(m), *y = b->mcu(m);
        bool ac = true;
        int mcuDc[4] = {0, 0, 0, 0};
        for (int blk = 0; blk < info.blocksPerMcu; ++blk) {
            if ((m % info.mcusX) * info.mcuWidth + blkX[blk] >= info.width
                || (m / info.mcusX) * info.mcuHeight + blkY[blk] >= info.height)
                continue;
            const qint16 *u = x + blk * 64, *v = y + blk * 64;
            if (!std::equal(u + 1, u + 64, v + 1)) {
                ac = false;
                out.mismatchBlocks |= 1u << blk;
            }
            if (blk == 0 || compOf[blk] != compOf[blk - 1])
                mcuDc[compOf[blk]] = u[0] - v[0];
        }
        if (ac) {
            for (int c = 0; c < info.numComponents && c < 4; ++c)
                if (mcuDc[c] != 0)
                    dcErr[c][mcuDc[c]] += 1;
        } else {
            ++out.acMismatches;
            if (out.mismatches.size() < 32)
                out.mismatches.append(m);
            if (out.firstMismatch < 0)
                out.firstMismatch = m;
            out.lastMismatch = m;
        }
    }
    for (int c = 0; c < 4; ++c) {
        int cnt = 0;
        for (auto it = dcErr[c].constBegin(); it != dcErr[c].constEnd(); ++it)
            if (it.value() > cnt)
                out.dcOffsetError[c] = it.key(), cnt = it.value();
    }
    // How far the filled pixels are from what was lost.
    const auto ra = jr::decodeRgb(repaired.jpeg, error), rb = jr::decodeRgb(original, error);
    if (!ra || !rb)
        return std::nullopt;
    double sum = 0;
    qint64 n = 0;
    for (int y = 0; y < ra->height && y < rb->height; ++y)
        for (int x = 0; x < ra->width && x < rb->width; ++x) {
            const qsizetype m = qsizetype(y / info.mcuHeight) * info.mcusX + x / info.mcuWidth;
            if (m >= repaired.lost.size() || !repaired.lost.at(m))
                continue;
            for (int ch = 0; ch < 3; ++ch)
                sum += std::abs(int(ra->pixel(x, y)[ch]) - int(rb->pixel(x, y)[ch]));
            n += 3;
        }
    out.fillError = n ? sum / n : 0;
    return out;
}

} // namespace holes
