// SPDX-License-Identifier: GPL-3.0-only
// Part of MCU Studio. See LICENSE and THIRD-PARTY-NOTICES.md.

// Repair of a JPEG whose lost bytes are known: a file recovered from a disk
// image with bad sectors, where the recovery tool zero-filled what it could not
// read and recorded where. The damage needs no searching for, and what it costs
// can be computed instead of guessed: see bitstream::planHole.
//
// The repair cuts the hole out of the stream, inserts the MCUs it held as many
// as the MCU count says went missing, offsets the DC of the resumed picture so
// it continues the rows above (place), and fills the inserted MCUs from an
// embedded preview, another copy, a local model or by interpolating between
// the pixel rows above and below them (fillLost). Every MCU outside the inserted
// ones keeps its exact coefficients (the DC offset aside, which is exact too).
#pragma once

#include <QByteArray>
#include <QImage>
#include <QPoint>
#include <QRectF>
#include <QString>
#include <QStringList>
#include <QVector>

#include <QImage>
#include <QPoint>
#include <QRectF>
#include <functional>
#include <functional>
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
    // Progressive and multi-scan files: the scan the hole lies in, whose
    // units (MCUs of an interleaved scan, blocks of one component otherwise)
    // lostAt and lost count.
    int scan = -1;
    QString scanName;
};

// How much each placement cue counts: an exponent on its factor in the score, 0 leaves it out.
// level: the seam to the row above; breaks: the segment's own row ends; wrap: the seam at the
// picture's side edges; bits: the lost bits against the neighbours'; preview: the embedded preview.
struct Cues {
    double level = 1, breaks = 1, wrap = 1, bits = 1, preview = 1;
    bool search = false; // the preview judges every count, not only those the bits make plausible
};

// How the lost MCUs are placed.
struct PlaceOptions {
    bool usePreview = true;   // find an embedded preview and use it to place and color the segments
    Cues cues;
    bool joint = true;        // decide the rows of all holes at once after the first pass
    bool refine = true;       // then shift runs of segments sideways where the seams say so
    double refineGain = 0.8;  // both: a change must lower its cost below this share
};

// An embedded preview: the image and the part of the frame it shows.
struct Preview {
    QImage image;  // RGB888
    QRectF region; // the part of the frame it shows, in the frame's pixels
    bool isNull() const { return image.isNull(); }
};

// What fills the lost MCUs. Each strategy of a chain fills those it can and
// leaves the rest to the next.
enum class FillStrategy {
    None,        // fills nothing: the MCUs keep the insert's duplicates
    Preview,     // the embedded preview, where it shows the frame (a centre crop: only there)
    Reference,   // another copy of the picture (FillOptions::referencePath)
    Lama,        // the local LaMa inpainting model: made up, not recovered
    Interpolate, // between the rows above and below
    Soft,        // progressive files: missing detail stays 0; only a lost DC is interpolated
};

struct FillOptions {
    QVector<FillStrategy> chain{FillStrategy::Preview, FillStrategy::Interpolate};
    QString referencePath;
    QPoint referenceOffset;   // in MCUs, as the reference fill dialog takes it
    QString lamaModelPath;    // empty: the app's download location
    bool lamaGpu = false;
    int quarterTurns = 0;     // turns clockwise that stand the picture upright, for the model
    std::function<void(int done, int total)> progress; // the model's windows
};

struct Options {
    PlaceOptions place;
    FillOptions fill;
    bool doFill = true;
};

struct Result {
    QString error;               // empty on success
    QByteArray jpeg;             // the repaired file
    QStringList log;             // what was done, one line per step
    QVector<bitstream::HolePlan> plans;
    QVector<Outcome> outcomes;   // one per hole
    int filledMcus = 0;
    int mcusX = 0;               // MCUs per row
    Preview preview;             // the embedded preview the placement used, null without
    QByteArray lost;             // per final MCU, 1 where nothing was recovered (filled)
    // Progressive and multi-scan files: per block (MCU-major), 8 bytes, the
    // zigzag positions no scan delivered; fills replace only those. Empty
    // for single-scan files, where a lost MCU is lost whole.
    QByteArray lostCoefs;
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

// The two halves of repair(). place() leaves the lost MCUs holding the
// insert's duplicates and marks them in `lost`; fillLost() fills them in
// `placed.jpeg`, strategy by strategy, and logs which filled how many.
Result place(const QByteArray &jpeg, QVector<Hole> holes, const PlaceOptions &options = {});
bool fillLost(Result &placed, const FillOptions &options, QString *error);

// The largest embedded JPEG (Exif thumbnail, maker-note preview, MPF image)
// that no hole touches, and the part of a width x height frame it shows.
// Whether it shows this picture is for the caller to check.
Preview findPreview(const QByteArray &jpeg, const QVector<Hole> &holes, int width, int height);

// Between place and fill: which MCUs of a placed file are lost, and what it
// was placed from (for the preview). Written beside the placed file.
struct LostSidecar {
    QString input;        // the damaged file
    QVector<Hole> holes;
    int mcusX = 0, mcusY = 0;
    QByteArray lost;      // mcusX * mcusY, 1 where lost
    QByteArray lostCoefs; // as Result::lostCoefs
};
bool writeLostSidecar(const QString &path, const LostSidecar &sidecar, QString *error);
std::optional<LostSidecar> readLostSidecar(const QString &path, QString *error);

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
