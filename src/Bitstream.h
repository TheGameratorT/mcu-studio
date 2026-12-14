// SPDX-License-Identifier: GPL-3.0-only
// Part of MCU Studio. See LICENSE and THIRD-PARTY-NOTICES.md.

// The entropy-coded stream, read at the level of bits.
//
// Everything else in this tool works on coefficients, which is to say after
// libjpeg has already decided what a damaged stream means. Most damage is not
// made of whole MCUs, though. A flipped bit or a few lost bytes throw the
// Huffman decoder off for a stretch, after which it usually falls back into
// step on its own -- with every later block shifted by however much was lost
// and every DC predictor off by whatever the garbage summed to. Shifting MCUs
// and offsetting DC only approximates that. Putting the bits back is exact.
//
// This module decodes the stream itself, recording where each MCU starts in
// the file and where decoding stopped making sense, and it edits the stream:
// deleting or inserting bits or bytes at a position, keeping the byte stuffing
// and restart markers well-formed. It also searches for the edit that puts a
// desynchronized stream back in step, by decoding from the damage point under
// each candidate and keeping the one that decodes cleanly the longest.
#pragma once

#include <QByteArray>
#include <QString>
#include <QVector>

#include <optional>

namespace bitstream {

enum Anomaly : quint8 {
    BadCode = 1,        // bits that are no code in the Huffman table
    CoefOverflow = 2,   // a run of AC coefficients past the 64th
    MarkerInMcu = 4,    // a marker in the middle of an MCU's data
    RestartOrder = 8,   // a restart marker with the wrong number
    RestartMissing = 16, // no restart marker where the interval said one goes
    Truncated = 32,     // the data ran out
    ValueRange = 64,    // a coefficient magnitude no 8-bit encoder produces
    ShortInterval = 128, // a restart marker before the interval's MCUs were all there: this one has no data
};

struct McuRecord {
    qint64 bitPos = 0; // file byte offset * 8 + bit (0 = most significant)
    int bits = 0;      // how many bits of data it took
    quint8 anomalies = 0;
};

struct Map {
    QVector<McuRecord> mcus; // in scan order, for the first scan
    int mcusX = 0, mcusY = 0;
    int components = 0; // in the scan
    // Per MCU and component: the DC predictor going into the MCU, and the
    // DC value of the component's first block in it. Quantized units.
    QVector<int> predIn, dc;
    int restartInterval = 0;
    qsizetype scanStart = 0, scanEnd = 0;
    // The first MCU with an anomaly, -1 if the scan decoded cleanly.
    int firstAnomaly = -1;
    int anomalyCount = 0;
    // Why there is no map, when there is not.
    QString unsupported;

    bool isValid() const { return unsupported.isEmpty() && !mcus.isEmpty(); }
    // The MCU whose data contains file byte `offset`, or -1.
    int mcuAtByte(qsizetype offset) const;
};

// Maps the first scan of `jpeg`. Supports what cameras write: sequential
// Huffman-coded scans (SOF0/SOF1), interleaved or single-component. A
// progressive or arithmetic-coded file gets a Map that says so.
Map map(const QByteArray &jpeg);

// A list of names for an anomaly bit set, for the UI.
QString describe(quint8 anomalies);

// ---------------------------------------------------------------------------
// Editing
// ---------------------------------------------------------------------------

// Deletes `count` bits of entropy-coded data starting at `bitPos` (byte*8 +
// bit, as McuRecord counts them). The bits are taken from the unstuffed
// stream, so a stuffed FF 00 counts as eight bits, not sixteen; the rest of
// the restart interval slides back, its tail is padded with 1-bits to a byte
// boundary as an encoder pads it, and the stuffing is rewritten. Fails if
// `bitPos` is not inside a scan's data.
std::optional<QByteArray> deleteBits(const QByteArray &jpeg, qint64 bitPos, int count,
                                     QString *error = nullptr);
// Deletes like deleteBits, then puts `markers` restart markers at `bitPos`,
// numbered from `firstNumber` (mod 8): the interval before ends there, padded,
// and the bits after start a new one. For a hole that swallowed markers: the
// intervals it lost come back empty, and the data after it lands in its own.
std::optional<QByteArray> cutWithMarkers(const QByteArray &jpeg, qint64 bitPos, int count, int markers,
                                         int firstNumber, QString *error = nullptr);
// Inserts `count` bits of value `bit` (0 or 1) at `bitPos`.
std::optional<QByteArray> insertBits(const QByteArray &jpeg, qint64 bitPos, int count, int bit = 0,
                                     QString *error = nullptr);
// Flips one bit of the file. Done on the raw bytes, stuffing and all: this is
// for undoing a single flipped bit, which happens in the stored bytes.
std::optional<QByteArray> flipBit(const QByteArray &jpeg, qint64 bitPos, QString *error = nullptr);

// ---------------------------------------------------------------------------
// Searching
// ---------------------------------------------------------------------------

struct Candidate {
    int deltaBits = 0;  // > 0: delete this many bits; < 0: insert -deltaBits zero bits
    qint64 bitPos = 0;  // where the edit goes (byte*8 + bit), which need not be the MCU start
    int cleanMcus = 0;  // MCUs decoded after the edit before the next anomaly
    bool reachedEnd = false; // decoded to the end of the window or the next restart
    // The DC offset the edit leaves behind, measured against the MCU rows
    // above it, which it did not touch: garbage left in place shifts every
    // later DC predictor by the same amount, so the right edit is the one
    // whose picture carries on from the rows above with no offset. The
    // signed median difference, so that texture cancels out; in sample
    // levels, lower is better.
    double dcStep = 0;
    // How many more bits the first MCUs after the edit took than the window's
    // typical MCU: garbage left in place decodes long. Breaks ties between
    // edits whose DC continues equally well.
    int excessBits = 0;
    // Luma discontinuity, in sample levels, across the edges of the first
    // two MCUs after the edit where they meet MCUs the edit did not touch.
    // Garbage left inside them shows here first.
    double edgeCost = 0;
};

// Tries every edit of up to `maxBits` bits either way at `bitPos` (which
// should be the start of the MCU where damage begins), then every longer
// deletion up to `maxBytes` bytes, decoding up to `window` MCUs after each.
// A long deletion that wins usually removed the rest of a damaged MCU along
// with the garbage, so the stream is then whole MCUs short and wants an MCU
// insert to line it back up. Returns the candidates ranked best first (most
// clean MCUs, then the smallest edit); the do-nothing candidate is included.
QVector<Candidate> searchResync(const QByteArray &jpeg, qint64 bitPos, int maxBits = 64,
                                int maxBytes = 2048, int window = 400);


// ---------------------------------------------------------------------------
// Known holes
// ---------------------------------------------------------------------------

// A stretch of the file whose bytes are known to be lost (a bad sector in a
// disk image, zero-filled by the recovery tool). Unlike inserted garbage, lost
// data cannot be cut out to restore the stream: the MCUs it held are gone.
// What can be found exactly is where the MCU the hole broke starts, and the
// bit where the next intact MCU starts after it; cutting between the two
// leaves a stream that decodes, short of the lost MCUs. How many those were
// is decided over the picture (holes::repair), unless restart markers pin it.
struct HolePlan {
    QString error;          // empty when the plan is usable
    int m0 = -1;            // the MCU the hole broke: its index, or its count from originBit when one was given
    qint64 cutFrom = 0;     // file bit position: MCU m0's start
    qint64 cutBits = 0;     // unstuffed bits to delete from cutFrom
    int skipBits = 0;       // of those, the broken MCU's remainder after the hole
    qint64 resumeBit = -1;  // file bit position where the data resumes (a true MCU boundary, give or take a
                            // few MCUs of garbage: see holes::repair)
    int tailMcus = 0;       // MCUs from there to the next hole, the next restart marker or the end
    int segmentEnd = 0;     // with restart markers: the MCU index the interval ends at
    int missing = 0;        // with restart markers, or a hole running to the end: MCUs lost
    int candidates = 0;     // bit offsets whose tail decoded cleanly
    // With restart markers: how many the hole swallowed, at least (their
    // numbers repeat every 8, so it may have been 8, 16, ... more), and the
    // interval the MCU m0 lies in, counted along the markers left. -1 when no
    // marker follows: the tail (if any) is in the last interval.
    int swallowed = 0;
    int interval = 0;
    int markers = 0; // restart markers left in the scan
    int m0InInterval = 0; // m0's offset into the interval of the last marker before it: R if the hole took m0's own
    bool ok() const { return error.isEmpty(); }
};

// Plans the cut of one known hole [holeStart, holeStart + holeLen) (file byte
// offsets). `originBit`, if given, is a true MCU boundary before the hole to
// count MCUs from (an earlier hole's resumeBit), since the map from the scan's
// start runs through that hole's zeros and need not be in step after them.
// `stopByte` is where the next hole starts: the tail has to decode cleanly up
// to there, else to the end. Tries every bit offset up to `maxSkipBits` past
// the hole as the next MCU start and keeps the earliest one other decodes run
// into. Restart markers override both: the map is exact with them, and the
// tail ends at the next marker.
struct McuBits {
    qint64 bitPos = 0; // file byte offset * 8 + bit
    int bits = 0;
};
// With restart markers: the MCUs of each interval present in the scan (the
// first from the scan's start, then one per marker left), decoded from its
// start up to the first anomaly or the next marker. Lenient: damage in one
// interval does not throw the others off, unlike the map.
QVector<QVector<McuBits>> intervalBits(const QByteArray &jpeg);

HolePlan planHole(const QByteArray &jpeg, qsizetype holeStart, qsizetype holeLen, qint64 originBit = -1,
                  qsizetype stopByte = -1, int maxSkipBits = 16384);

} // namespace bitstream
