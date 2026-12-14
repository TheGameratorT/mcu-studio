// SPDX-License-Identifier: GPL-3.0-only
// Part of MCU Studio. See LICENSE and THIRD-PARTY-NOTICES.md.

// Decoding the scans of a file one by one, as a progressive decoder does
// (T.81 G.1.2): DC first and refining passes, AC first passes with their end
// of band runs, AC refining passes with their correction bits. Sequential
// files written one component per scan decode the same way (one AC "first"
// pass over 1-63 at full precision).
//
// libjpeg does all of this too, but only from the front of each scan to its
// end. A known hole needs more: decoding a scan from any bit, as any block,
// up to any stop, and keeping track, per block, of which coefficients came
// through whole. That is what this module offers; ProgressiveRepair decides
// where the pieces go.
#pragma once

#include <QByteArray>
#include <QString>
#include <QVector>

#include <optional>

#include "BitReader.h"
#include "JpegStructure.h"

namespace prog {

struct Component {
    int id = 0, h = 1, v = 1, tq = 0;
    int codedW = 0, codedH = 0; // blocks a single-component scan codes (no MCU padding)
};

struct ScanInfo {
    jpegfile::Scan scan;
    QVector<int> comps; // frame component indices, in scan order
    int dcTable[4] = {}, acTable[4] = {};
    bitio::Huff dc[4], ac[4];
    int restartInterval = 0;
    int units = 0; // MCUs of an interleaved scan, blocks of a single-component one

    bool interleaved() const { return comps.size() > 1; }
    bool isDc() const { return scan.ss == 0; } // progressive: a DC pass (sequential scans start at 0 too)
    bool refining() const { return scan.ah != 0; }
    // The coefficients (zigzag positions) this scan touches.
    quint64 band() const;
};

struct Frame {
    QVector<Component> comps;
    int width = 0, height = 0, maxH = 1, maxV = 1, mcusX = 0, mcusY = 0;
    int blocksPerMcu = 0;
    int compOffset[4] = {};
    int quant[4][64] = {}; // natural order, per component (by its table slot at the frame)
    bool progressive = false;
    QVector<ScanInfo> scans;
    QString unsupported;

    bool isValid() const { return unsupported.isEmpty() && !scans.isEmpty(); }
    int blockCount() const { return mcusX * mcusY * blocksPerMcu; }
    // jr_coefs' MCU-major index of a component's block.
    int blockIndex(int comp, int by, int bx) const;
    // The block a scan's unit `u` (block `b` of it, for an interleaved scan's
    // MCU) is, and its component.
    int unitBlock(const ScanInfo &s, int u, int b, int *comp = nullptr) const;
    int blocksInUnit(const ScanInfo &s) const;
};

Frame frame(const QByteArray &jpeg);

// Every coefficient, MCU-major as jr_coefs keeps them (natural order within
// a block), and per block which zigzag positions are lost (never decoded) or
// broken (decoded, but a pass refining them was lost, so later refining passes
// cannot be read through the block).
struct State {
    QVector<qint16> coef;
    QVector<quint64> lost, broken;
};
State blank(const Frame &f);

enum Anomaly : quint8 {
    BadCode = 1,
    CoefOverflow = 2,
    Truncated = 32,
    ValueRange = 64,
    RestartMissing = 16,
};

struct Unit {
    qint64 bit = 0; // logical bit in the scan's Raw where the unit starts
    int bits = 0;
    int eobrunIn = 0; // end-of-band run left over when the unit starts
    int mag = 0;      // first passes: the sum of the magnitudes it decoded (before the shift by al)
    int dc0 = 0;      // DC first passes: the first scan component's predictor after it
};

struct Run {
    QVector<Unit> units; // decoded cleanly
    qint64 endBit = 0;   // where decoding stopped
    int eobrun = 0;      // left over at endBit
    quint8 anomaly = 0;  // why it stopped early, 0 if it reached maxUnits or the stop
    int dcPred[4] = {};
};

// Decodes units firstUnit.. of scan `si` from logical bit `from` of `raw`
// (`eobrunIn` pending), up to `maxUnits` units, stopping before a unit would
// start at or past `stopBit` (-1: none). Refining passes read the history in
// `st` (none: all zero); `write` puts the result there, else it is a trial.
// With `dcPred`, DC first passes start from those predictors. Restart
// markers are honored by unit count.
Run decode(const Frame &f, int si, const bitio::Raw &raw, State *st, bool write, qint64 from, int firstUnit,
           int maxUnits, qint64 stopBit = -1, int eobrunIn = 0, const int *dcPred = nullptr);

// The data bits of a scan's Raw without the padding (up to 7 one bits) after
// its last code.
qint64 dataEndBit(const bitio::Raw &raw);

// Every scan from its start to its end, as libjpeg reads an undamaged file.
std::optional<State> decodeClean(const QByteArray &jpeg, const Frame &f, QString *error = nullptr);

// ---------------------------------------------------------------------------
// Known holes
// ---------------------------------------------------------------------------

struct HoleOutcome {
    qsizetype offset = 0, length = 0;
    int scan = -1; // the scan whose data it lies in
    QString scanName;
    int lostAt = -1, lost = 0; // in that scan's units (MCUs of an interleaved scan, blocks otherwise)
    int dropped = 0;           // units decoded after the hole as the broken unit's leftovers, counted as lost
    QString how;               // "end", "joint", "unplaced", "resumed", "fixed", "forced", "skipped"
    double margin = 0;         // joint: how far the chosen count's cue beats any other's
};

struct Repaired {
    State st;
    QVector<HoleOutcome> outcomes;
    QStringList log;
    QString error;
    bool lowConfidence = false;
    bool ok() const { return error.isEmpty(); }
};

// Decodes every scan of `jpeg` around its known holes (file byte ranges,
// zero-filled): each first pass's data after a hole is laid where it belongs,
// counted from the scan's end or decided jointly with the scan's other holes;
// each refining pass resumes where it reads cleanly over the history it
// refines. What no pass delivered is marked in st.lost.
Repaired repair(const QByteArray &jpeg, const Frame &f, QVector<std::pair<qsizetype, qsizetype>> holes);

} // namespace prog
