// SPDX-License-Identifier: GPL-3.0-only
// Part of MCU Studio. See LICENSE and THIRD-PARTY-NOTICES.md.

#include "Progressive.h"

#include <QCoreApplication>

#include <algorithm>

namespace prog {
namespace {

using namespace bitio;

QString tr(const char *text)
{
    return QCoreApplication::translate("Progressive", text);
}

int ceilDiv(int a, int b)
{
    return b > 0 ? (a + b - 1) / b : 0;
}

// Where a unit's coefficients are read from and written to: the state itself,
// or, for a trial decode that must leave it alone, a scratch copy per unit
// (a unit touches each of its blocks once, and never another unit's).
struct Blocks {
    State *st = nullptr;
    bool write = true;
    std::array<std::array<qint16, 64>, 10> scratch{};

    qint16 *block(int index, int b)
    {
        if (write)
            return st->coef.data() + qsizetype(index) * 64;
        auto &s = scratch[b];
        if (st)
            std::copy_n(st->coef.constData() + qsizetype(index) * 64, 64, s.begin());
        else
            s.fill(0);
        return s.data();
    }
};

qint16 clamp16(int v)
{
    return qint16(qBound(-32768, v, 32767));
}

} // namespace

quint64 ScanInfo::band() const
{
    quint64 m = 0;
    for (int k = scan.ss; k <= scan.se && k < 64; ++k)
        m |= quint64(1) << k;
    return m;
}

int Frame::blockIndex(int comp, int by, int bx) const
{
    const Component &c = comps[comp];
    const int mcu = (by / c.v) * mcusX + bx / c.h;
    return mcu * blocksPerMcu + compOffset[comp] + (by % c.v) * c.h + bx % c.h;
}

int Frame::blocksInUnit(const ScanInfo &s) const
{
    if (!s.interleaved())
        return 1;
    int n = 0;
    for (int ci : s.comps)
        n += comps[ci].h * comps[ci].v;
    return n;
}

int Frame::unitBlock(const ScanInfo &s, int u, int b, int *comp) const
{
    if (!s.interleaved()) {
        const int ci = s.comps.first();
        const Component &c = comps[ci];
        if (comp)
            *comp = ci;
        return blockIndex(ci, u / c.codedW, u % c.codedW);
    }
    const int mx = u % mcusX, my = u / mcusX;
    for (int ci : s.comps) {
        const Component &c = comps[ci];
        if (b < c.h * c.v) {
            if (comp)
                *comp = ci;
            return blockIndex(ci, my * c.v + b / c.h, mx * c.h + b % c.h);
        }
        b -= c.h * c.v;
    }
    return -1;
}

Frame frame(const QByteArray &jpeg)
{
    Frame f;
    const jpegfile::Structure s = jpegfile::walk(jpeg);
    const auto *d = reinterpret_cast<const quint8 *>(jpeg.constData());
    if (s.scans.isEmpty()) {
        f.unsupported = tr("The file has no picture data.");
        return f;
    }
    const quint8 m = s.frameMarker;
    if (m != 0xC0 && m != 0xC1 && m != 0xC2) {
        f.unsupported = tr("Only Huffman-coded files, sequential or progressive, are supported.");
        return f;
    }
    f.progressive = m == 0xC2;
    Huff dc[4], ac[4];
    standardTables(dc, ac);
    int quant[4][64] = {};
    int restart = 0;
    for (const jpegfile::Segment &seg : s.segments) {
        const quint8 *p = seg.dataOffset >= 0 ? d + seg.dataOffset : nullptr;
        if (seg.marker == 0xDB && p) {
            qsizetype i = 0;
            while (i < seg.dataLength) {
                const int pq = p[i] >> 4, tq = p[i] & 3;
                const qsizetype size = 1 + (pq ? 128 : 64);
                if (i + size > seg.dataLength)
                    break;
                for (int k = 0; k < 64; ++k)
                    quant[tq][kNatural[k]] = pq ? (p[i + 1 + 2 * k] << 8 | p[i + 2 + 2 * k]) : p[i + 1 + k];
                i += size;
            }
        } else if (seg.marker == 0xC4 && p) {
            qsizetype i = 0;
            while (i + 17 <= seg.dataLength) {
                const int cls = p[i] >> 4, id = p[i] & 15;
                quint8 bits[17] = {0};
                int count = 0;
                for (int l = 1; l <= 16; ++l) {
                    bits[l] = p[i + l];
                    count += bits[l];
                }
                if (id > 3 || cls > 1 || i + 17 + count > seg.dataLength || count > 256)
                    break;
                (cls == 0 ? dc[id] : ac[id]).build(bits, p + i + 17, count);
                i += 17 + count;
            }
        } else if (seg.marker == 0xDD && p && seg.dataLength >= 2) {
            restart = p[0] << 8 | p[1];
        } else if (seg.offset == s.frameOffset && p && seg.dataLength >= 6) {
            f.height = p[1] << 8 | p[2];
            f.width = p[3] << 8 | p[4];
            const int n = p[5];
            for (int c = 0; c < n && c < 4 && 6 + 3 * c + 2 < seg.dataLength; ++c) {
                Component comp;
                comp.id = p[6 + 3 * c];
                comp.h = qMax(1, p[7 + 3 * c] >> 4);
                comp.v = qMax(1, p[7 + 3 * c] & 15);
                comp.tq = p[8 + 3 * c] & 3;
                f.maxH = qMax(f.maxH, comp.h);
                f.maxV = qMax(f.maxV, comp.v);
                f.comps.append(comp);
            }
            for (int c = 0; c < f.comps.size(); ++c)
                std::copy_n(quant[f.comps[c].tq], 64, f.quant[c]);
        } else if (seg.marker == 0xDA && p) {
            auto it = std::find_if(s.scans.begin(), s.scans.end(),
                                   [&](const jpegfile::Scan &x) { return x.sosOffset == seg.offset; });
            if (it == s.scans.end())
                continue;
            ScanInfo si;
            si.scan = *it;
            si.restartInterval = restart;
            const int n = p[0];
            for (int i = 0; i < n && i < 4; ++i) {
                const int id = p[1 + 2 * i], t = p[2 + 2 * i];
                int ci = -1;
                for (int c = 0; c < f.comps.size(); ++c)
                    if (f.comps[c].id == id)
                        ci = c;
                if (ci < 0) {
                    f.unsupported = tr("A scan names a component the frame does not have.");
                    return f;
                }
                si.comps.append(ci);
                si.dcTable[i] = (t >> 4) & 3;
                si.acTable[i] = t & 3;
            }
            std::copy_n(dc, 4, si.dc);
            std::copy_n(ac, 4, si.ac);
            f.scans.append(si);
        }
    }
    if (f.comps.isEmpty() || f.width <= 0 || f.height <= 0) {
        f.unsupported = tr("The frame header is missing or damaged.");
        return f;
    }
    // As jr_coefs lays them out (and libjpeg sizes its arrays).
    f.mcusX = ceilDiv(f.width, 8 * f.maxH);
    f.mcusY = ceilDiv(f.height, 8 * f.maxV);
    for (int c = 0; c < f.comps.size(); ++c) {
        Component &comp = f.comps[c];
        comp.codedW = ceilDiv(ceilDiv(f.width * comp.h, f.maxH), 8);
        comp.codedH = ceilDiv(ceilDiv(f.height * comp.v, f.maxV), 8);
        f.compOffset[c] = f.blocksPerMcu;
        f.blocksPerMcu += comp.h * comp.v;
    }
    if (f.comps.size() == 1 && (f.comps[0].h != 1 || f.comps[0].v != 1)) {
        // shortcut: a lone component sampled other than 1x1 has blocks libjpeg codes one per MCU, which the
        // MCU-major layout here does not model; refused (rare). Count blocks if one turns up.
        f.unsupported = tr("A single-component file sampled other than 1x1 is not supported.");
        return f;
    }
    for (ScanInfo &si : f.scans) {
        if (si.interleaved()) {
            si.units = f.mcusX * f.mcusY;
        } else {
            const Component &c = f.comps[si.comps.first()];
            si.units = c.codedW * c.codedH;
        }
        for (int i = 0; i < si.comps.size(); ++i)
            if ((si.isDc() && !si.refining() && !si.dc[si.dcTable[i]].present)
                || (!si.isDc() && !si.ac[si.acTable[i]].present)) {
                f.unsupported = tr("A scan uses a Huffman table the file never defines.");
                return f;
            }
    }
    return f;
}

State blank(const Frame &f)
{
    State st;
    st.coef = QVector<qint16>(qsizetype(f.blockCount()) * 64, 0);
    st.lost = QVector<quint64>(f.blockCount(), 0);
    st.broken = QVector<quint64>(f.blockCount(), 0);
    return st;
}

Run decode(const Frame &f, int si, const Raw &raw, State *st, bool write, qint64 from, int firstUnit, int maxUnits,
           qint64 stopBit, int eobrunIn, const int *dcPred)
{
    const ScanInfo &s = f.scans[si];
    Run run;
    Reader r;
    r.raw = &raw;
    r.pos = from;
    // Without `write`, a trial: the history is read from `st` (empty without
    // one, which first passes never read anyway) and nothing is written back.
    Blocks blocks;
    blocks.st = st;
    blocks.write = write && st;
    int eobrun = eobrunIn;
    int pred[4] = {};
    if (dcPred)
        std::copy_n(dcPred, 4, pred);
    const int nb = f.blocksInUnit(s);
    const int ss = s.scan.ss, se = s.scan.se, al = s.scan.al;
    const int p1 = 1 << al, m1 = -(1 << al);
    const int R = s.restartInterval;
    run.endBit = from;
    for (int u = firstUnit; u < s.units && u - firstUnit < maxUnits; ++u) {
        if (R > 0 && u % R == 0 && u != firstUnit) {
            // The interval ended: padding to the byte, then the marker.
            const qint64 aligned = (r.pos + 7) & ~qint64(7);
            const qsizetype next = raw.nextRst(qsizetype(aligned >> 3));
            if (next < 0 || qint64(next) * 8 - aligned > 16) {
                run.anomaly = RestartMissing;
                break;
            }
            r.pos = qint64(next) * 8;
            eobrun = 0;
            std::fill(pred, pred + 4, 0);
        }
        // A unit an end-of-band run covers takes no bits: it still belongs
        // before the stop.
        if (stopBit >= 0 && r.pos >= stopBit && !(f.progressive && !s.isDc() && !s.refining() && eobrun > 0))
            break;
        const qint64 start = r.pos;
        const int eIn = eobrun;
        quint8 bad = 0;
        int mag = 0;
        for (int b = 0; b < nb && !bad; ++b) {
            int comp = 0;
            const int index = f.unitBlock(s, u, b, &comp);
            const int slot = s.interleaved() ? int(std::find(s.comps.begin(), s.comps.end(), comp) - s.comps.begin()) : 0;
            if (!f.progressive) {
                // A sequential scan: each block's DC difference, then its AC
                // up to the end of block.
                qint16 *blk = blocks.block(index, b);
                const int t = r.decode(s.dc[s.dcTable[slot]]);
                if (t < 0 || t > 16) {
                    bad = BadCode;
                    break;
                }
                pred[slot] = qBound(-(1 << 20), pred[slot] + extend(r.bits(t), t), 1 << 20);
                blk[0] = clamp16(pred[slot]);
                const Huff &h = s.ac[s.acTable[slot]];
                for (int k = 1; k < 64;) {
                    const int rs = r.decode(h);
                    if (rs < 0) {
                        bad = BadCode;
                        break;
                    }
                    const int rr = rs >> 4, sz = rs & 15;
                    if (sz) {
                        k += rr;
                        if (k > 63) {
                            bad = CoefOverflow;
                            break;
                        }
                        blk[kNatural[k]] = clamp16(extend(r.bits(sz), sz));
                        ++k;
                    } else if (rr == 15) {
                        k += 16;
                        if (k > 64) {
                            bad = CoefOverflow;
                            break;
                        }
                    } else {
                        break;
                    }
                }
                continue;
            }
            if (s.isDc()) {
                if (!s.refining()) {
                    const int t = r.decode(s.dc[s.dcTable[slot]]);
                    if (t < 0 || t > 16) {
                        bad = BadCode;
                        break;
                    }
                    if (t > 11)
                        bad = ValueRange;
                    const int diff = extend(r.bits(t), t);
                    mag += std::abs(diff);
                    pred[slot] = qBound(-(1 << 20), pred[slot] + diff, 1 << 20);
                    blocks.block(index, b)[0] = clamp16(pred[slot] * (1 << al));
                } else if (r.bit()) {
                    qint16 *b0 = blocks.block(index, b);
                    b0[0] = qint16(b0[0] | p1);
                }
                continue;
            }
            qint16 *blk = blocks.block(index, b);
            const Huff &h = s.ac[s.acTable[slot]];
            if (!s.refining()) {
                if (eobrun > 0) {
                    --eobrun;
                    continue;
                }
                for (int k = ss; k <= se;) {
                    const int rs = r.decode(h);
                    if (rs < 0) {
                        bad = BadCode;
                        break;
                    }
                    const int rr = rs >> 4, sz = rs & 15;
                    if (sz) {
                        k += rr;
                        if (k > se) {
                            bad = CoefOverflow;
                            break;
                        }
                        const int v = extend(r.bits(sz), sz);
                        mag += std::abs(v);
                        blk[kNatural[k]] = clamp16(v * (1 << al));
                        ++k;
                    } else if (rr == 15) {
                        k += 16;
                        if (k > se + 1) {
                            bad = CoefOverflow;
                            break;
                        }
                    } else {
                        eobrun = 1 << rr;
                        if (rr)
                            eobrun += r.bits(rr);
                        --eobrun;
                        break;
                    }
                }
                continue;
            }
            // Refining AC: correction bits for coefficients already nonzero,
            // new ones of magnitude 1 << al.
            auto correct = [&](qint16 *c) {
                if (r.bit() && (*c & p1) == 0)
                    *c = qint16(*c >= 0 ? *c + p1 : *c + m1);
            };
            qint16 *bk = blk;
            int k = ss;
            if (eobrun == 0) {
                for (; k <= se; ++k) {
                    const int rs = r.decode(h);
                    if (rs < 0) {
                        bad = BadCode;
                        break;
                    }
                    int rr = rs >> 4, sz = rs & 15, val = 0;
                    if (sz) {
                        if (sz != 1) {
                            bad = BadCode;
                            break;
                        }
                        val = r.bit() ? p1 : m1;
                    } else if (rr != 15) {
                        eobrun = 1 << rr;
                        if (rr)
                            eobrun += r.bits(rr);
                        break;
                    }
                    do {
                        qint16 *c = bk + kNatural[k];
                        if (*c != 0)
                            correct(c);
                        else if (--rr < 0)
                            break;
                        ++k;
                    } while (k <= se);
                    if (val) {
                        if (k > se) {
                            bad = CoefOverflow;
                            break;
                        }
                        bk[kNatural[k]] = qint16(val);
                    }
                }
            }
            if (!bad && eobrun > 0) {
                for (; k <= se; ++k) {
                    qint16 *c = bk + kNatural[k];
                    if (*c != 0)
                        correct(c);
                }
                --eobrun;
            }
        }
        if (r.overran)
            bad |= Truncated;
        if (bad & (BadCode | CoefOverflow | Truncated)) {
            run.anomaly = bad;
            r.pos = start;
            eobrun = eIn;
            break;
        }
        run.units.append(Unit{start, int(r.pos - start), eIn, mag, pred[0]});
    }
    run.endBit = r.pos;
    run.eobrun = eobrun;
    std::copy_n(pred, 4, run.dcPred);
    return run;
}

qint64 dataEndBit(const Raw &raw)
{
    qint64 p = raw.bits();
    const qint64 floor = std::max<qint64>(0, p - 7);
    while (p > floor && ((quint8(raw.bytes.at(qsizetype((p - 1) >> 3))) >> (7 - ((p - 1) & 7))) & 1))
        --p;
    return p;
}

std::optional<State> decodeClean(const QByteArray &jpeg, const Frame &f, QString *error)
{
    if (!f.isValid()) {
        if (error)
            *error = f.unsupported;
        return std::nullopt;
    }
    State st = blank(f);
    for (int si = 0; si < f.scans.size(); ++si) {
        const Raw raw = unstuff(jpeg, f.scans[si].scan);
        const Run run = decode(f, si, raw, &st, true, 0, 0, f.scans[si].units);
        if (run.units.size() != f.scans[si].units) {
            if (error)
                *error = tr("Scan %1 stops after %2 of %3 units (anomaly %4).")
                             .arg(si)
                             .arg(run.units.size())
                             .arg(f.scans[si].units)
                             .arg(run.anomaly);
            return std::nullopt;
        }
    }
    return st;
}

} // namespace prog
