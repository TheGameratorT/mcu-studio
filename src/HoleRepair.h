// SPDX-License-Identifier: GPL-3.0-only
// Part of MCU Studio. See LICENSE and THIRD-PARTY-NOTICES.md.

// Repair of a JPEG whose lost bytes are known: a file recovered from a disk
// image with bad sectors, where the recovery tool zero-filled what it could not
// read and recorded where. The damage needs no searching for, and what it costs
// can be computed instead of guessed: see bitstream::planHole.
//
// The repair cuts the hole out of the stream, inserts the MCUs it held as many
// as the MCU count says went missing, offsets the DC of the resumed picture so
// it continues the rows above, and fills the inserted MCUs by interpolating
// between the pixel rows above and below them. Every MCU outside the inserted
// ones keeps its exact coefficients (the DC offset aside, which is exact too).
#pragma once

#include <QByteArray>
#include <QString>
#include <QStringList>
#include <QVector>

#include <optional>

#include "Bitstream.h"

namespace holes {

struct Hole {
    qsizetype offset = 0;
    qsizetype length = 0;
};

// What became of one hole.
struct Outcome {
    qsizetype offset = 0;  // the hole, as given (merged with close neighbours)
    int lostAt = -1;       // final MCU index of the first lost MCU
    int lost = 0;          // MCUs lost (inserted again and filled)
    int resumed = 0;       // MCUs of the data after it, up to the next hole or the end
    QString how;           // "estimated", "forced" or "restart interval"
    double margin = 0;     // for estimated and forced counts: how clearly the picture's cues chose it
    bool agrees = true;    // for a forced count: whether the cues alone chose the same
    // Each cue on its own, where the first pass scored the hole, for comparing them: the count
    // the bits alone pick; the final MCU where the preview alone puts the next segment, over
    // every count (-1 without one), and how clearly (the runner-up more than a row away over
    // the best); the picture column where the edge cues put it.
    int bitsBest = -1, previewAt = -1, edgeColumn = -1;
    double previewMargin = 0;
};

// How much each placement cue counts: an exponent on its factor in the score, 0 leaves it out.
// level: the seam to the row above; breaks: the segment's own row ends; wrap: the seam at the
// picture's side edges; bits: the lost bits against the neighbours'; preview: the embedded preview.
struct Cues {
    double level = 1, breaks = 1, wrap = 1, bits = 1, preview = 1;
    bool search = false; // the preview judges every count, not only those the bits make plausible
};

struct Options {
    bool fill = true;       // fill the re-inserted MCUs (else they keep the insert's duplicates)
    bool usePreview = true; // find an embedded preview and use it to place, color and fill
    Cues cues;
};

struct Result {
    QString error;               // empty on success
    QByteArray jpeg;             // the repaired file
    QStringList log;             // what was done, one line per step
    QVector<bitstream::HolePlan> plans;
    QVector<Outcome> outcomes;   // one per hole
    int filledMcus = 0;
    int mcusX = 0;               // MCUs per row
    QByteArray lost;             // per final MCU, 1 where nothing was recovered (filled)
    bool lowConfidence = false;  // an estimated missing count had a small margin
    bool ok() const { return error.isEmpty(); }
};

// Reads a sidecar {"holes": [[offset, length], ...]}.
QVector<Hole> readSidecar(const QString &path, QString *error = nullptr);

// Repairs the holes inside the picture data: any number without restart
// markers (the MCUs each hole lost are estimated from the picture, the last
// one's by the MCU count), one per restart interval with them. With `usePreview`, the largest
// embedded preview no hole touched (Exif thumbnail, camera preview) helps place and color the
// segments and fills the lost MCUs; `cues` weighs the placement cues against each other.
Result repair(const QByteArray &jpeg, QVector<Hole> holes, const Options &options = {});

// For tests with synthetic holes: how the MCUs a repair kept compare with the
// intact original. Every kept MCU should match it exactly in its AC
// coefficients; DC may be off by each segment's offset error. Padding blocks
// wholly outside the picture are skipped (encoders rewrite those).
struct Comparison {
    int kept = 0;
    int acMismatches = 0;
    int firstMismatch = -1, lastMismatch = -1;
    QVector<int> mismatches;     // the first few mismatching MCUs
    quint32 mismatchBlocks = 0;  // bit per block position in the MCU
    int dcOffsetError[4] = {0, 0, 0, 0}; // per component: the commonest non-zero DC error over matching MCUs
    double fillError = 0;        // mean absolute RGB difference over the lost MCUs' pixels
};
std::optional<Comparison> compare(const Result &repaired, const QByteArray &original, QString *error = nullptr);

} // namespace holes
