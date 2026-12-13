// SPDX-License-Identifier: GPL-3.0-only
// Part of MCU Studio. See LICENSE and THIRD-PARTY-NOTICES.md.

#include "HoleRepair.h"

#include <QCoreApplication>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>
#include <functional>
#include <limits>
#include <numeric>

#include "DctEdge.h"
#include "JpegRepair.h"
#include "JpegStructure.h"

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

struct Choice {
    int missing = -1;
    double margin = 0;     // runner-up score over the best
    QVector<double> score; // per candidate count, lower is better
    QVector<int> best;     // candidate counts, best first
    QString why;
};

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
    // Bits, per candidate count.
    const auto bitsAt = [&](int p, int M) {
        const int a = L.above(p);
        int b = p + W;
        while (b < pos + M)
            b += W;
        const bool ha = a >= 0, hb = b - (pos + M) < len;
        const double va = ha ? L.bits(L.src[a]) : 0, vb = hb ? L.bits(ct + b - (pos + M)) : 0;
        if (ha && hb)
            return (va * (b - p) + vb * (p - a)) / double(b - a);
        return ha ? va : hb ? vb : 0.0;
    };
    QVector<double> lv, bk;
    for (int c = 0; c < W; ++c) {
        if (level[c] >= 0)
            lv.append(level[c]);
        if (breakAt[c] >= 0)
            bk.append(breakAt[c]);
    }
    const double lvMed = std::max(1e-9, median(lv)), bkMed = std::max(1e-9, median(bk));
    QVector<QPair<double, int>> score;
    for (int M = 0; M <= maxM; ++M) {
        double pred = 0;
        for (int p = pos; p < pos + M; ++p)
            pred += bitsAt(p, M);
        const double bitErr = std::abs(pred / double(std::max<qint64>(1, cutBits)) - 1);
        const int c = M % W;
        const double col = (level[c] >= 0 ? level[c] / lvMed : 1) * (breakAt[c] >= 0 ? breakAt[c] / bkMed : 1);
        score.append({col * (1 + 20 * bitErr), M});
    }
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

Result repair(const QByteArray &jpeg, QVector<Hole> holes, bool fill)
{
    Result res;
    const jpegfile::Structure s = jpegfile::walk(jpeg);
    if (s.scans.isEmpty()) {
        res.error = tr("No scan found.");
        return res;
    }
    const auto info0 = jr::probe(jpeg, &res.error);
    if (!info0)
        return res;
    if (!info0->interleavedSingleScan()) {
        res.error = tr("Only sequential single-scan files are supported (this one is progressive or multi-scan).");
        return res;
    }
    const qsizetype dataStart = s.scans.first().dataStart;
    std::sort(holes.begin(), holes.end(), [](const Hole &a, const Hole &b) { return a.offset < b.offset; });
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
        for (qsizetype b = dataStart; b + 1 < dataEnd; ++b) {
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
        if (illegal > 0)
            res.log << tr("warning: the picture data holds %1 bytes outside the holes that start no valid marker "
                          "(the first at byte %2): damage these holes do not cover, which the rewrite stores as data")
                           .arg(illegal)
                           .arg(first);
    }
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
             QVector<int>(total, -1), QVector<std::array<int, 4>>(plans.size() + 1, {0, 0, 0, 0})};
    const int k = plans.size();
    QVector<int> segStart(k + 1), segLen(k + 1), segCut(k + 1), lostAt(k), lost(k);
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
    res.lost = QByteArray(total, 0);
    int maskCount = 0;
    for (int x = 0; x < total; ++x)
        if (L.src[x] < 0) {
            res.lost[x] = 1;
            ++maskCount;
        }
    auto stage1 = jr::apply(cut, ops, &res.error);
    if (!stage1)
        return res;
    res.jpeg = *stage1;

    if (fill && maskCount > 0) {
        const auto info1 = jr::probe(res.jpeg, &res.error);
        if (!info1)
            return res;
        auto op = fillOp(res.jpeg, *info1, res.lost, maskCount, &res.error);
        if (!op)
            return res;
        auto stage2 = jr::apply(res.jpeg, {*op}, &res.error);
        if (!stage2)
            return res;
        res.jpeg = *stage2;
        res.filledMcus = maskCount;
        res.log << tr("filled %1 MCUs by interpolating between the rows above and below").arg(maskCount);
    }
    return res;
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
