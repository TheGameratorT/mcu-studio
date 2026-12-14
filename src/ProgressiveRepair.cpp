// SPDX-License-Identifier: GPL-3.0-only
// Part of MCU Studio. See LICENSE and THIRD-PARTY-NOTICES.md.

// Known holes in files written as several scans (progressive, or sequential
// one component per scan).
//
// Every scan starts behind its own header, so a hole damages only the scan
// its bytes lie in. Inside it, the units (MCUs of an interleaved scan, blocks
// of a single-component one) before the hole decode as they are; the unit the
// hole broke and the ones it swallowed are lost; the data after it decodes
// again but from an unknown unit. Where it belongs depends on the pass:
//
// - A first pass (DC, or AC with its end-of-band runs) reads nothing of the
//   passes before it, so its data after a hole decodes the same wherever it
//   goes. The last tail ends where the scan does, which pins it; the counts of
//   a scan's other holes are decided jointly, by how well each tail's detail
//   lines up with what the picture already has at the candidate position
//   (the bands earlier passes delivered, the DC edges), or for DC by how its
//   levels carry on from the row above.
// - A refining pass reads the history it refines: how many correction bits a
//   block takes depends on which of its coefficients are already nonzero. Read
//   over the wrong blocks it soon decodes into nonsense, so the right resume
//   (bit and unit) is the one that reads cleanly. The same holds where an
//   earlier pass lost blocks: their history is unknown, the refining pass
//   cannot be read through them, and it resumes after them.
// - A DC refining pass takes one bit per block, so nothing in it moves.

#include "Progressive.h"

#include <QCoreApplication>

#include <algorithm>
#include <cmath>
#include <optional>
#include <tuple>

namespace prog {
namespace {

using namespace bitio;

QString tr(const char *text)
{
    return QCoreApplication::translate("Progressive", text);
}

struct HoleBits {
    qint64 from = 0, to = 0; // logical bits of the scan's Raw
    int index = 0;           // into the outcomes
};

// Units of a run that end at or before `stop` (the ones a hole did not touch).
int unitsBefore(const Run &run, qint64 stop)
{
    int n = 0;
    while (n < run.units.size() && run.units[n].bit + run.units[n].bits <= stop)
        ++n;
    return n;
}

void mark(const Frame &f, const ScanInfo &s, State &st, int from, int to, quint64 lost, quint64 broken)
{
    const int nb = f.blocksInUnit(s);
    for (int u = std::max(0, from); u < std::min(to, s.units); ++u)
        for (int b = 0; b < nb; ++b) {
            const int i = f.unitBlock(s, u, b);
            st.lost[i] |= lost;
            st.broken[i] |= broken;
        }
}

double pearson(const double *a, const double *b, int n)
{
    if (n < 4)
        return 0;
    double ma = 0, mb = 0;
    for (int i = 0; i < n; ++i)
        ma += a[i], mb += b[i];
    ma /= n, mb /= n;
    double sab = 0, saa = 0, sbb = 0;
    for (int i = 0; i < n; ++i) {
        const double x = a[i] - ma, y = b[i] - mb;
        sab += x * y, saa += x * x, sbb += y * y;
    }
    return saa > 0 && sbb > 0 ? sab / std::sqrt(saa * sbb) : 0;
}

double median(QVector<double> v)
{
    if (v.isEmpty())
        return 0;
    std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
    return v[v.size() / 2];
}

// Decoders started at different bits of the same data fall into step with
// each other within a few codes. A decode started inside a unit's leftovers
// reads them as some unit or other, then joins the true unit boundaries; a
// decode started on a true boundary is on them from the start. So the true
// boundaries are the states (bit, unit, end-of-band run) most decodes started
// before them pass through, and the earliest of them is where whole units
// start again.
struct PathState {
    qint64 bit;
    int unit, eob;
    bool operator<(const PathState &o) const
    {
        return std::tie(bit, unit, eob) < std::tie(o.bit, o.unit, o.eob);
    }
    bool operator==(const PathState &o) const { return bit == o.bit && unit == o.unit && eob == o.eob; }
};

struct Path {
    PathState start;
    QVector<PathState> states; // after each unit, sorted by construction
};

// First passes (unit index relative, so states are compared by bit and run):
// a state is agreed when half or more of the paths started 16 bits or more
// before it (8 or more) pass through it. Paths misread from inside a code
// fall into step with the true boundaries, slowly where codes are long, and
// now and then agree on a wrong boundary just before a true one. So the
// resume is the boundary after the earliest agreed state at or after
// `notBefore`, when that one is agreed too. Late rather than early: units
// before it count as lost, which is safe; garbage after it would be written
// as picture.
std::optional<PathState> consensus(const QVector<Path> &paths, qint64 notBefore)
{
    auto key = [](PathState s) {
        s.unit = 0;
        return s;
    };
    QVector<QVector<PathState>> keyed;
    QVector<PathState> all;
    for (const Path &p : paths) {
        QVector<PathState> k;
        for (const PathState &st : p.states)
            k << key(st);
        all += k;
        std::sort(k.begin(), k.end());
        keyed << k;
    }
    std::sort(all.begin(), all.end());
    all.erase(std::unique(all.begin(), all.end()), all.end());
    auto agreed = [&](const PathState &s) {
        int started = 0, through = 0;
        for (int i = 0; i < paths.size(); ++i) {
            if (paths[i].start.bit > s.bit - 16) // not yet had the room to fall into step
                continue;
            ++started;
            through += std::binary_search(keyed[i].cbegin(), keyed[i].cend(), s);
        }
        return started >= 8 && through * 2 >= started;
    };
    for (const PathState &s : all) {
        if (s.bit < notBefore || !agreed(s))
            continue;
        // The next boundary on a path through s.
        for (int i = 0; i < paths.size(); ++i) {
            const QVector<PathState> &st = paths[i].states;
            auto at = std::find_if(st.cbegin(), st.cend(), [&](const PathState &x) { return key(x) == s; });
            if (at == st.cend())
                continue;
            auto next = std::find_if(at, st.cend(), [&](const PathState &x) { return x.bit > s.bit; });
            if (next != st.cend() && agreed(key(*next)))
                return key(*next);
            break;
        }
    }
    return std::nullopt;
}

Path pathOf(const Run &r, PathState start)
{
    Path p;
    p.start = start;
    for (int i = 1; i < r.units.size(); ++i)
        p.states << PathState{r.units[i].bit, start.unit + i, r.units[i].eobrunIn};
    p.states << PathState{r.endBit, start.unit + int(r.units.size()), r.eobrun};
    return p;
}

// Where a first pass's units can be read again after a hole: the state on
// the true path (see consensus), or none.
std::optional<PathState> resync(const Frame &f, int si, const Raw &raw, qint64 from, qint64 stop)
{
    const qint64 horizon = std::min(stop, from + 2048);
    QVector<Path> paths;
    for (qint64 p = from; p < from + 128; ++p) {
        // By bits, not units: a code misread as a long end-of-band run covers
        // thousands of units in no bits. A start that hits an error or runs
        // out of units first was not on a code boundary, and does not vote.
        const Run r = decode(f, si, raw, nullptr, false, p, 0, f.scans[si].units, horizon);
        if (r.units.isEmpty() || r.anomaly || r.endBit < horizon)
            continue;
        paths << pathOf(r, PathState{p, 0, 0});
    }
    return consensus(paths, from);
}

// Per unit of a single-component first pass: what the picture already says
// about how busy that block is (the AC earlier passes delivered, and the DC
// steps to its neighbors), on a log scale.
QVector<double> busyness(const Frame &f, const ScanInfo &s, const State &st)
{
    QVector<double> out(s.units, 0);
    const int ci = s.comps.first();
    const Component &c = f.comps[ci];
    const quint64 band = s.band();
    const int *q = f.quant[ci];
    for (int u = 0; u < s.units; ++u) {
        const int by = u / c.codedW, bx = u % c.codedW;
        const int i = f.blockIndex(ci, by, bx);
        const qint16 *b = st.coef.constData() + qsizetype(i) * 64;
        double ac = 0;
        for (int k = 1; k < 64; ++k)
            if (!((band >> k) & 1))
                ac += std::abs(b[kNatural[k]]) * q[kNatural[k]];
        double dc = 0;
        if (bx + 1 < c.codedW)
            dc += std::abs(b[0] - st.coef[qsizetype(f.blockIndex(ci, by, bx + 1)) * 64]) * q[0];
        if (by + 1 < c.codedH)
            dc += std::abs(b[0] - st.coef[qsizetype(f.blockIndex(ci, by + 1, bx)) * 64]) * q[0];
        out[u] = std::log1p(ac + dc);
    }
    return out;
}

// A first pass with holes: the data before the first hole where it is, each
// tail after a hole where the counts put it.
void firstPass(const QByteArray &, const Frame &f, int si, const Raw &raw, State &st, const QVector<HoleBits> &hb,
               Repaired &out)
{
    const ScanInfo &s = f.scans[si];
    const qint64 end = dataEndBit(raw);
    // A sequential scan carries whole blocks, DC included.
    const quint64 band = !f.progressive ? ~quint64(0) : s.isDc() ? 1 : s.band();
    const bool dc = !f.progressive || s.isDc();
    // Units in a row: MCUs, or one component's blocks.
    const int W = s.interleaved() ? f.mcusX : f.comps[s.comps.first()].codedW;

    // Before the first hole.
    const Run head = decode(f, si, raw, &st, false, 0, 0, s.units, hb.first().from);
    const int n0 = unitsBefore(head, hb.first().from);
    decode(f, si, raw, &st, true, 0, 0, n0);

    // Each tail, decoded from just after its hole up to the next one.
    struct Tail {
        Run run;
        int drop = 0, len = 0;
    };
    QVector<Tail> tails;
    for (int i = 0; i < hb.size(); ++i) {
        const qint64 stop = i + 1 < hb.size() ? hb[i + 1].from : end;
        Tail t;
        // Without a resync point (too little data after the hole for the
        // decodes to agree) the tail is given up: its units count as lost.
        const auto rs = resync(f, si, raw, hb[i].to, stop);
        if (!rs) {
            tails << t;
            continue;
        }
        t.run = decode(f, si, raw, nullptr, false, rs->bit, 0, s.units, stop, rs->eob);
        if (i + 1 < hb.size())
            t.run.units.resize(unitsBefore(t.run, stop));
        // A run carried into the resync state was started by a code at or
        // before it, maybe in the hole: its length is not known, so its units
        // are not placed. They are all zero in this band, as lost units get.
        while (t.drop < t.run.units.size() && t.run.units[t.drop].eobrunIn > 0)
            ++t.drop;
        t.len = int(t.run.units.size()) - t.drop;
        tails << t;
    }
    // Every hole lost at least the unit it broke. More units than the scan has
    // means some tail's front was garbage after all: give it up from the last.
    int budget = s.units - n0;
    for (const Tail &t : tails)
        budget -= t.len;
    for (int i = tails.size() - 1; budget < tails.size() && i >= 0; --i) {
        const int take = std::min(tails[i].len, int(tails.size()) - budget);
        tails[i].drop += take, tails[i].len -= take, budget += take;
        out.lowConfidence = true;
    }
    if (budget < tails.size()) {
        out.error = tr("Scan %1 decodes to more units than it has, even without its tails.").arg(si);
        return;
    }

    // The counts: cumulative lost C_i (1-based), C_last = budget.
    const int n = tails.size();
    QVector<int> cum(n);
    QVector<double> margin(n, 0);
    QString how = QStringLiteral("end");
    if (n == 1) {
        cum[0] = budget;
    } else {
        how = QStringLiteral("joint");
        QVector<double> ref;
        if (!dc)
            ref = busyness(f, s, st);
        // score[i][c]: the cue for hole i's tail starting after c lost units in all (c from i+1).
        QVector<int> base(n);
        int acc = n0;
        for (int i = 0; i < n; ++i) {
            base[i] = acc;
            acc += tails[i].len;
        }
        const int lo = 1, hi = budget;
        QVector<QVector<double>> score(n, QVector<double>(hi + 1, -1e9));
        for (int i = 0; i < n; ++i) {
            const Tail &t = tails[i];
            const int K = std::min(t.len, 4096);
            QVector<double> feat(K);
            for (int j = 0; j < K; ++j)
                feat[j] = std::log1p(t.run.units[t.drop + j].mag);
            for (int c = std::max(lo, i + 1); c <= hi - (n - 1 - i); ++c) {
                const int V = base[i] + c;
                if (dc) {
                    // Levels: the tail's first row against the row above, offset removed.
                    QVector<double> d;
                    for (int j = 0; j < std::min(t.len, W); ++j) {
                        const int above = V + j - W;
                        if (above < 0)
                            continue;
                        const int bi = f.unitBlock(s, above, 0);
                        if (st.lost[bi] & 1)
                            continue;
                        d << double(st.coef[qsizetype(bi) * 64]) - (t.run.units[t.drop + j].dc0 << s.scan.al);
                    }
                    if (d.size() < 4) {
                        score[i][c] = -1e6;
                        continue;
                    }
                    const double m = median(d);
                    for (double &x : d)
                        x = std::abs(x - m);
                    score[i][c] = -median(d);
                } else {
                    const int k = std::min(K, s.units - V);
                    score[i][c] = k >= 8 ? pearson(feat.constData(), ref.constData() + V, k) : -1;
                }
            }
        }
        // Best total over increasing C_0 < C_1 < ... < C_{n-1} = budget.
        QVector<QVector<double>> best(n, QVector<double>(hi + 1, -1e18));
        QVector<QVector<int>> from(n, QVector<int>(hi + 1, -1));
        for (int c = 1; c <= hi; ++c)
            best[0][c] = score[0][c];
        for (int i = 1; i < n; ++i) {
            double run = -1e18;
            int arg = -1;
            for (int c = 1; c <= hi; ++c) {
                if (best[i - 1][c - 1] > run && c - 1 >= 1)
                    run = best[i - 1][c - 1], arg = c - 1;
                if (arg >= 0)
                    best[i][c] = run + score[i][c], from[i][c] = arg;
            }
        }
        cum[n - 1] = budget;
        for (int i = n - 1; i > 0; --i)
            cum[i - 1] = from[i][cum[i]];
        for (int i = 0; i < n; ++i) {
            double other = -1e18;
            for (int c = 1; c <= hi; ++c)
                if (std::abs(c - cum[i]) > 2)
                    other = std::max(other, score[i][c]);
            margin[i] = other > -1e17 ? score[i][cum[i]] - other : 0;
        }
    }

    // Lay the tails down, mark what was lost, and (DC) fit each tail's level.
    int prevEnd = n0;
    for (int i = 0; i < n; ++i) {
        const Tail &t = tails[i];
        const int lostBefore = (i ? cum[i] - cum[i - 1] : cum[i]);
        const int V = prevEnd + lostBefore;
        mark(f, s, st, prevEnd, V, band, band);
        // shortcut: a tail whose count the cues do not settle (margin under 0.05) is not laid down but marked
        // lost, its data unused: safe, not clever. A better cue would place more of them.
        const bool undecided = i < n - 1 && margin[i] < 0.05;
        if (undecided) {
            mark(f, s, st, V, V + t.len, band, band);
            out.lowConfidence = true;
        } else if (t.len > 0) {
            const Unit &first = t.run.units[t.drop];
            decode(f, si, raw, &st, true, first.bit, V, t.len, -1, first.eobrunIn);
            if (dc) {
                // The predictor started from 0 there: each component's level
                // comes from the blocks above the tail's first row.
                for (int slot = 0; slot < s.comps.size(); ++slot) {
                    const int ci = s.comps[slot];
                    // The block of component ci in unit u (its first, for sampled components).
                    auto blockOf = [&](int u) {
                        for (int b = 0; b < f.blocksInUnit(s); ++b) {
                            int c = 0;
                            const int x = f.unitBlock(s, u, b, &c);
                            if (c == ci)
                                return x;
                        }
                        return -1;
                    };
                    QVector<double> d;
                    for (int j = 0; j < std::min(t.len, W); ++j) {
                        const int bt = blockOf(V + j);
                        // The nearest known block straight above, across lost rows.
                        // shortcut: up to 8 rows up; a taller loss leaves the level
                        // at the decoder's 0 (marked broken). Widen if that shows up.
                        int bi = -1, rows = 0, up = V + j - W;
                        for (; up >= 0 && up >= V + j - 8 * W; up -= W) {
                            ++rows;
                            const int x = blockOf(up);
                            if (x >= 0 && up < prevEnd && !(st.lost[x] & 1)) {
                                bi = x;
                                break;
                            }
                        }
                        if (bi < 0 || bt < 0)
                            continue;
                        // The level carried on down across the lost rows, along the
                        // slope of the two known rows (as is, where there is one).
                        double expect = st.coef[qsizetype(bi) * 64];
                        const int b2 = up - W >= 0 ? blockOf(up - W) : -1;
                        if (b2 >= 0 && !(st.lost[b2] & 1))
                            expect += (expect - st.coef[qsizetype(b2) * 64]) * rows;
                        d << expect - st.coef[qsizetype(bt) * 64];
                    }
                    const int step = 1 << s.scan.al;
                    const int offset = int(std::lround(median(d) / step)) * step;
                    // The level is fitted, not decoded.
                    mark(f, s, st, V, V + t.len, 0, 1);
                    for (int u = V; u < V + t.len; ++u)
                        for (int b = 0; b < f.blocksInUnit(s); ++b) {
                            int c = 0;
                            const int x = f.unitBlock(s, u, b, &c);
                            if (c == ci)
                                st.coef[qsizetype(x) * 64] = qint16(qBound(-32768, st.coef[qsizetype(x) * 64] + offset, 32767));
                        }
                }
            }
        }
        HoleOutcome &o = out.outcomes[hb[i].index];
        o.scan = si;
        o.scanName = s.scan.describe();
        o.lostAt = prevEnd;
        o.lost = V - prevEnd;
        o.dropped = t.drop;
        o.how = undecided ? QStringLiteral("unplaced") : how;
        o.margin = margin[i];
        prevEnd = V + t.len;
    }
    if (prevEnd < s.units)
        mark(f, s, st, prevEnd, s.units, band, band);
}

// Where a refining pass resumes after units it cannot read through (lost to
// a hole, or broken by an earlier pass's loss), the units it resumes at lying
// in [vLo, vHi] and their data starting somewhere in bits [p0, p1). Returns
// the unit and sets *bit and *eob, or -1.
//
// The bits first: decodes started at different bits fall into step on the
// true code boundaries whatever unit they take themselves for, so a boundary
// they agree on near p1 (past wherever the lost units end) is a true one.
// Then the unit: a read as the wrong unit reads the wrong history, and the
// correction bits drift until it fails, but over blocks with little history
// it can read cleanly for long, and merge with the true read. So every unit
// is read from that boundary to the stop, and the resume is the earliest
// state all clean reads share: past every merge, on the true path.
int resumeRefining(const Frame &f, int si, const Raw &raw, State &st, qint64 p0, qint64 p1, int vLo, int vHi,
                   qint64 stop, int stopUnit, bool atEnd, qint64 *bit, int *eob)
{
    const ScanInfo &s = f.scans[si];
    const quint64 band = s.band();
    const qint64 from = std::max(p0, p1 - 192);
    const qint64 horizon = std::min(stop, from + 2048);
    QVector<Path> paths;
    for (qint64 p = from; p < from + 128 && p < stop; ++p) {
        const Run r = decode(f, si, raw, &st, false, p, vLo, stopUnit - vLo, horizon);
        if (r.units.size() < 2 || r.anomaly)
            continue;
        paths << pathOf(r, PathState{p, vLo, 0});
    }
    const auto at = consensus(paths, std::min(p1, from + 64));
    if (!at)
        return -1;
    // shortcut: at most 4096 units are read at the boundary; a resume whose unit lies further off its estimate
    // is not found (the rest of the pass stays coarser). Widen if that shows up.
    QVector<QVector<PathState>> clean;
    for (int v = vLo; v <= vHi && v < s.units && v < vLo + 4096; ++v) {
        if (st.broken[f.unitBlock(s, v, 0)] & band)
            continue;
        const Run full = decode(f, si, raw, &st, false, at->bit, v, stopUnit - v, stop, at->eob);
        const int reached = v + int(full.units.size());
        if (full.anomaly || (atEnd && (reached != s.units || full.endBit < dataEndBit(raw) || full.endBit > raw.bits())) ||
            (!atEnd && reached < stopUnit && full.endBit < stop - 256))
            continue;
        QVector<PathState> states{PathState{at->bit, v, at->eob}};
        states += pathOf(full, PathState{at->bit, v, at->eob}).states;
        clean << states;
    }
    if (clean.isEmpty())
        return -1;
    for (const PathState &x : std::as_const(clean.first())) {
        if (x.unit < s.units && std::all_of(clean.cbegin() + 1, clean.cend(), [&](const QVector<PathState> &o) {
                return std::binary_search(o.cbegin(), o.cend(), x);
            })) {
            *bit = x.bit;
            *eob = x.eob;
            return x.unit;
        }
    }
    return -1;
}

void refiningPass(const Frame &f, int si, const Raw &raw, State &st, const QVector<HoleBits> &hb, Repaired &out)
{
    const ScanInfo &s = f.scans[si];
    const quint64 band = s.band();
    const qint64 end = dataEndBit(raw);
    if (s.isDc()) {
        // One bit per block: positions never move. Bits in a hole read 0
        // (no refinement), which is what is left of them.
        decode(f, si, raw, &st, true, 0, 0, s.units);
        const int nb = f.blocksInUnit(s);
        for (const HoleBits &h : hb) {
            HoleOutcome &o = out.outcomes[h.index];
            o.scan = si;
            o.scanName = s.scan.describe();
            o.how = QStringLiteral("fixed");
            o.lostAt = int(h.from / nb);
            o.lost = int((h.to - h.from + nb - 1) / nb);
            mark(f, s, st, o.lostAt, o.lostAt + o.lost, 0, 1); // a bit of precision short
        }
        return;
    }
    auto broken = [&](int u) { return (st.broken[f.unitBlock(s, u, 0)] & band) != 0; };
    auto firstBroken = [&](int u) {
        while (u < s.units && !broken(u))
            ++u;
        return u;
    };
    auto firstWhole = [&](int u) {
        while (u < s.units && broken(u))
            ++u;
        return u;
    };
    // Where the next stop after (u, bit) is: the next hole's start or the
    // end, and the next broken unit.
    auto stopAfter = [&](int u, qint64 bit, int *stopUnit) {
        *stopUnit = firstBroken(u);
        for (const HoleBits &h : hb)
            if (h.to > bit)
                return h.from > bit ? h.from : end;
        return end;
    };
    auto holeAfter = [&](qint64 bit) -> const HoleBits * {
        for (const HoleBits &h : hb)
            if (h.from >= bit)
                return &h;
        return nullptr;
    };
    qint64 bit = 0;
    int unit = 0, eob = 0;
    while (unit < s.units) {
        int stopUnit = 0;
        const qint64 stop = stopAfter(unit, bit, &stopUnit);
        const Run trial = decode(f, si, raw, &st, false, bit, unit, stopUnit - unit, stop, eob);
        const bool holeAhead = stop != end;
        const int n = holeAhead ? unitsBefore(trial, stop) : int(trial.units.size());
        const Run real = decode(f, si, raw, &st, true, bit, unit, n, -1, eob);
        unit += n;
        bit = real.endBit;
        eob = real.eobrun;
        if (unit >= s.units)
            break;
        qint64 p = -1;
        int V = -1;
        const HoleBits *h = nullptr;
        if (unit == stopUnit) {
            // An earlier pass lost these blocks: their data cannot be read,
            // and the pass resumes after them.
            const int after = firstWhole(unit);
            if (after >= s.units) {
                mark(f, s, st, unit, s.units, 0, band);
                unit = s.units;
                break;
            }
            int su = 0;
            const qint64 ns = stopAfter(after, bit, &su);
            // Where the whole blocks start again, from the bits a unit took
            // before the broken ones (reading through them stops at the first
            // misread).
            double per = 16;
            {
                const int k0 = std::max(0, n - 512);
                qint64 bits = 0;
                for (int k = k0; k < n; ++k)
                    bits += real.units[k].bits;
                if (n > k0)
                    per = std::max(1.0, double(bits) / (n - k0));
            }
            const qint64 est = bit + qint64(per * (after - unit));
            // shortcut: searched within 256 bits plus 10% of the estimate's span either side; a stretch of broken
            // blocks much busier than the blocks before them lands further off, and the pass is then given up
            // from there. Widen if that shows up.
            const qint64 w = 256 + (est - bit) / 10;
            int e = 0;
            // Every unit the window can start at: the true one must be tried.
            V = resumeRefining(f, si, raw, st, std::max(bit, est - w), std::min(ns, est + w), after,
                               after + int(2 * w / per) + 32, ns,
                               su, ns == end && su >= s.units, &p, &e);
            if (V >= 0) {
                mark(f, s, st, unit, V, 0, band);
                unit = V, bit = p, eob = e;
                continue;
            }
            h = holeAfter(bit); // the resume lies past a hole: treat the two as one gap
        } else if (holeAhead) {
            h = holeAfter(bit) ? holeAfter(bit) : nullptr;
            for (const HoleBits &x : hb)
                if (x.from <= stop && x.to > bit && x.from >= bit - 64)
                    h = &x;
        }
        if (!h) {
            out.log << tr("scan %1 (%2) stops at unit %3 without a known hole there; the rest of this pass is "
                          "skipped")
                           .arg(si).arg(s.scan.describe()).arg(unit);
            out.lowConfidence = true;
            mark(f, s, st, unit, s.units, 0, band);
            break;
        }
        // A hole: unit `unit` is the first it broke. The units after it must
        // have taken at least their correction bits, one per coefficient of
        // the band already nonzero, which bounds how many it can have held.
        const int m0 = unit;
        int vHi = m0 + 1;
        {
            qint64 need = 0;
            const qint64 budget = (h->to - h->from) + (h->from - bit) + 4096;
            while (vHi < s.units && need <= budget && vHi - m0 < 20000) {
                const qint16 *b = st.coef.constData() + qsizetype(f.unitBlock(s, vHi - 1, 0)) * 64;
                for (int k = s.scan.ss; k <= s.scan.se; ++k)
                    need += b[kNatural[k]] != 0;
                ++vHi;
            }
        }
        // The likely count: the hole's bits over the bits a unit took just before it.
        int vEst = m0 + 1;
        double per = 16;
        {
            const int from = std::max(0, n - 256);
            qint64 bits = 0;
            for (int k = from; k < n; ++k)
                bits += trial.units[k].bits;
            if (n > from)
                per = std::max(1.0, double(bits) / (n - from));
            vEst = m0 + 1 + int((h->to - h->from) / per);
        }
        const int vLo2 = std::max(m0 + 1, vEst - std::max(48, (vEst - m0) / 2));
        const int vHi2 = std::min(vHi, vEst + std::max(48, (vEst - m0) / 2));
        int su = 0;
        const qint64 ns = stopAfter(m0 + 1, h->to, &su);
        // shortcut: decodes are started within 128 bits after the hole; the consensus they reach can lie
        // further on, but a resume needs some of them to start near it. Widen if that shows up.
        int e = 0;
        V = resumeRefining(f, si, raw, st, h->to, std::min(h->to + 128, ns), vLo2, std::max(vLo2, vHi2), ns, su,
                           ns == end && su >= s.units, &p, &e);
        if (V >= 0 && V < m0 + 1)
            V = -1;
        // The resume may lie past blocks an earlier pass lost: then it is
        // where the whole blocks start again, searched as after such a run.
        if (const int b0 = firstBroken(m0 + 1); V < 0 && b0 < s.units && b0 <= vHi2) {
            const int after = firstWhole(b0);
            if (after < s.units) {
                const qint64 est = h->to + qint64(per * std::max(0, after - vEst));
                const qint64 w = 256 + (est - h->to) / 10 + qint64(per * 48);
                const qint64 ns2 = stopAfter(after, est, &su);
                V = resumeRefining(f, si, raw, st, std::max(h->to, est - w), std::min(ns2, est + w), after,
                                   after + int(2 * w / per) + 32,
                                   ns2, su, ns2 == end && su >= s.units, &p, &e);
            }
        }
        HoleOutcome &o = out.outcomes[h->index];
        o.scan = si;
        o.scanName = s.scan.describe();
        o.lostAt = m0;
        if (V < 0) {
            o.how = QStringLiteral("forced");
            o.lost = s.units - m0;
            out.lowConfidence = true;
            out.log << tr("scan %1 (%2): could not resume after the hole at byte %3; the rest of this pass is "
                          "skipped")
                           .arg(si).arg(s.scan.describe()).arg(o.offset);
            mark(f, s, st, m0, s.units, 0, band);
            break;
        }
        // shortcut: the resume is the earliest state all clean reads share, which a read that merges late
        // drags on (a few hundred units in tests): those blocks only stay a bit coarser. A cue for the unit
        // (beyond reading cleanly) would tighten it.
        o.lost = V - m0;
        o.how = QStringLiteral("resumed");
        mark(f, s, st, m0, V, 0, band);
        unit = V, bit = p, eob = e;
    }
}

} // namespace

Repaired repair(const QByteArray &jpeg, const Frame &f, QVector<std::pair<qsizetype, qsizetype>> holes)
{
    Repaired out;
    if (!f.isValid()) {
        out.error = f.unsupported;
        return out;
    }
    std::sort(holes.begin(), holes.end());
    out.st = blank(f);
    out.outcomes.resize(holes.size());
    for (int i = 0; i < holes.size(); ++i) {
        out.outcomes[i].offset = holes[i].first;
        out.outcomes[i].length = holes[i].second;
    }
    // Every hole has to lie in some scan's data: one in the headers between
    // scans would have taken the Huffman tables or a scan header with it.
    // shortcut: such holes are refused; a scan header could be rebuilt from the file's other scans if one turns up.
    for (int i = 0; i < holes.size(); ++i) {
        const qsizetype a = holes[i].first, b = holes[i].first + holes[i].second;
        bool inside = false;
        for (const ScanInfo &s : f.scans)
            inside |= a >= s.scan.dataStart && b <= s.scan.dataEnd;
        if (!inside) {
            out.error = tr("The hole at byte %1 (+%2) is not inside one scan's data: it touches a header between "
                           "scans, which is not supported.")
                            .arg(a)
                            .arg(holes[i].second);
            return out;
        }
    }
    for (int si = 0; si < f.scans.size(); ++si) {
        const ScanInfo &s = f.scans[si];
        const Raw raw = unstuff(jpeg, s.scan);
        QVector<HoleBits> hb;
        for (int i = 0; i < holes.size(); ++i) {
            const qsizetype a = holes[i].first, b = holes[i].first + holes[i].second;
            if (a < s.scan.dataStart || b > s.scan.dataEnd)
                continue;
            const qsizetype ra = raw.rawIndexOf(a);
            qsizetype rb = raw.rawIndexOf(b - 1);
            if (ra < 0 || rb < 0)
                continue; // shortcut: a hole that ends in stuffing or a marker is not mapped; zero-filled holes never do
            hb << HoleBits{qint64(ra) * 8, qint64(rb + 1) * 8, i};
        }
        if (!hb.isEmpty() && s.restartInterval > 0) {
            // shortcut: restart markers inside a damaged scan are not used; they would pin every interval exactly.
            out.error = tr("Scan %1 has restart markers and a hole: not supported yet.").arg(si);
            return out;
        }
        const bool first = !f.progressive || !s.refining();
        if (hb.isEmpty() && first) {
            // Undamaged: as is (blocks an earlier pass lost do not matter here).
            const Run r = decode(f, si, raw, &out.st, true, 0, 0, s.units);
            if (r.units.size() < s.units) {
                out.log << tr("scan %1 (%2) stops after %3 of %4 units without a known hole there")
                               .arg(si).arg(s.scan.describe()).arg(r.units.size()).arg(s.units);
                const quint64 band = (!f.progressive || s.isDc()) ? (f.progressive ? 1 : ~quint64(0)) : s.band();
                mark(f, s, out.st, int(r.units.size()), s.units, band, band);
                out.lowConfidence = true;
            }
            continue;
        }
        if (first) {
            firstPass(jpeg, f, si, raw, out.st, hb, out);
            if (!out.ok())
                return out;
        } else {
            refiningPass(f, si, raw, out.st, hb, out);
        }
        for (const HoleBits &h : hb) {
            HoleOutcome &o = out.outcomes[h.index];
            if (o.scan < 0) { // after the point the pass was given up from
                o.scan = si;
                o.scanName = s.scan.describe();
                o.how = QStringLiteral("skipped");
                out.log << tr("hole at byte %1 (+%2): scan %3 (%4), in the part of the pass already given up")
                               .arg(o.offset).arg(o.length).arg(si).arg(o.scanName);
                continue;
            }
            out.log << tr("hole at byte %1 (+%2): scan %3 (%4), %5 units lost at %6%7 (%8)")
                           .arg(o.offset).arg(o.length).arg(o.scan).arg(o.scanName).arg(o.lost).arg(o.lostAt)
                           .arg(o.dropped ? tr(", %1 after it dropped as leftovers").arg(o.dropped) : QString())
                           .arg(o.how + (o.how == QLatin1String("joint") ? tr(", margin %1").arg(o.margin, 0, 'f', 3)
                                                                         : QString()));
        }
    }
    return out;
}

} // namespace prog
