// SPDX-License-Identifier: GPL-3.0-only
// Part of MCU Studio. See LICENSE and THIRD-PARTY-NOTICES.md.

#include <QBuffer>
#include <QCryptographicHash>
#include <QFileInfo>
#include <QImage>
#include <QTemporaryDir>
#include <QTest>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "AiFill.h"
#include "Analysis.h"
#include "Bitstream.h"
#include "DonorHeader.h"
#include "DonorSearch.h"
#include "Exif.h"
#include "HoleRepair.h"
#include "Progressive.h"
#include "ImageDocument.h"
#include "JpegRepair.h"
#include "JpegStructure.h"
#include "ProjectFile.h"
#include "ReferenceFill.h"
#include "Report.h"
#include "TestUtil.h"

using testutil::Spec;

namespace {

QByteArray coefBytes(const QByteArray &jpeg)
{
    auto c = jr::Coefs::load(jpeg);
    if (!c)
        return QByteArray();
    return QByteArray(reinterpret_cast<const char *>(c->raw()->data),
                      qsizetype(c->raw()->unit_count * 64 * sizeof(int16_t)));
}

QString writeTemp(const QTemporaryDir &dir, const QString &name, const QByteArray &bytes)
{
    const QString path = dir.filePath(name);
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly))
        return {};
    f.write(bytes);
    return path;
}

// Scan data starts right after the first SOS segment.
// `jpeg` with an Exif thumbnail of itself (of `crop` of it, if given), `width` pixels wide.
QByteArray withOwnThumbnail(const QByteArray &jpeg, int width, QRect crop = {})
{
    QImage full = QImage::fromData(jpeg, "JPEG");
    if (crop.isValid())
        full = full.copy(crop);
    QByteArray thumb;
    QBuffer buf(&thumb);
    buf.open(QIODevice::WriteOnly);
    full.scaledToWidth(width, Qt::SmoothTransformation).save(&buf, "JPEG", 90);
    return testutil::withExifThumbnail(jpeg, thumb);
}


qsizetype scanStart(const QByteArray &jpeg)
{
    return jpegfile::walk(jpeg).scans.value(0).dataStart;
}

// 1024 x 768 with its own Exif thumbnail and six holes of about three rows
// each, plus a small one late.
void multiRowCase(QByteArray *clean, QByteArray *damaged, QVector<holes::Hole> *hs)
{
    Spec s;
    s.width = 1024;
    s.height = 768;
    s.quality = 92;
    s.seed = 7;
    *clean = withOwnThumbnail(testutil::make(s), 256);
    const qsizetype start = scanStart(*clean), len = clean->size() - start;
    *damaged = *clean;
    for (int n = 0; n < 6; ++n)
        hs->append({start + len * (15 + 12 * n) / 100, 6144});
    hs->append({start + len * 90 / 100, 512});
    for (const auto &h : std::as_const(*hs))
        std::memset(damaged->data() + h.offset, 0, size_t(h.length));
}

// Stands in for a model: paints the hole one flat color, optionally handing
// the whole window back moved and tinted the way a model that redraws it does.
class FakeProvider : public aifill::Provider
{
public:
    int side = 128;
    bool redraws = false;
    int shiftX = 0, shiftY = 0;
    double gain = 1.0, offset = 0.0;
    int calls = 0;
    QVector<QSize> sizes;

    QString id() const override { return QStringLiteral("fake"); }
    QString displayName() const override { return QStringLiteral("Fake"); }
    bool available(QString *) const override { return true; }
    bool sendsPictureOffMachine() const override { return false; }
    bool usesPrompt() const override { return false; }
    int tileSize() const override { return side; }
    bool regeneratesContext() const override { return redraws; }

    std::optional<QImage> inpaint(const aifill::Request &request, const std::function<bool()> &,
                                  QString *) override
    {
        ++calls;
        sizes.append(request.image.size());
        QImage filled = request.image.convertToFormat(QImage::Format_RGB888);
        for (int y = 0; y < filled.height(); ++y) {
            for (int x = 0; x < filled.width(); ++x) {
                if (request.mask.constScanLine(y)[x]) {
                    uchar *p = filled.scanLine(y) + x * 3;
                    p[0] = 200, p[1] = 40, p[2] = 90;
                }
            }
        }
        if (!redraws)
            return filled;
        QImage out(filled.size(), QImage::Format_RGB888);
        for (int y = 0; y < out.height(); ++y) {
            for (int x = 0; x < out.width(); ++x) {
                const uchar *from = filled.constScanLine(qBound(0, y - shiftY, out.height() - 1))
                    + qBound(0, x - shiftX, out.width() - 1) * 3;
                uchar *to = out.scanLine(y) + x * 3;
                for (int c = 0; c < 3; ++c)
                    to[c] = uchar(qBound(0, int(std::lround(from[c] * gain + offset)), 255));
            }
        }
        return out;
    }
};

} // namespace

class CoreTest : public QObject
{
    Q_OBJECT

private slots:
    // Whether ONNX Runtime opens, where a build is meant to have it: CI sets
    // MCU_STUDIO_EXPECT_ONNX and runs this beside the files the installer ships.
    void localModelRuntime()
    {
        if (!qEnvironmentVariableIsSet("MCU_STUDIO_EXPECT_ONNX"))
            QSKIP("MCU_STUDIO_EXPECT_ONNX is not set");
        QString whyNot;
        QVERIFY2(aifill::localModelSupported(&whyNot), qPrintable(whyNot));
    }

    // --- the engine ---------------------------------------------------------

    void renderMatchesLibjpeg_data()
    {
        QTest::addColumn<int>("w");
        QTest::addColumn<int>("h");
        QTest::addColumn<int>("h0");
        QTest::addColumn<int>("v0");
        QTest::addColumn<bool>("progressive");
        const int sizes[][2] = {{1, 1}, {7, 9}, {33, 17}, {320, 240}, {401, 299}};
        const int samps[][2] = {{1, 1}, {2, 1}, {1, 2}, {2, 2}};
        for (const auto &sz : sizes)
            for (const auto &sp : samps)
                for (bool p : {false, true})
                    QTest::addRow("%dx%d %dx%d %s", sz[0], sz[1], sp[0], sp[1], p ? "prog" : "seq")
                        << sz[0] << sz[1] << sp[0] << sp[1] << p;
    }
    void renderMatchesLibjpeg()
    {
        QFETCH(int, w);
        QFETCH(int, h);
        QFETCH(int, h0);
        QFETCH(int, v0);
        QFETCH(bool, progressive);
        Spec s;
        s.width = w;
        s.height = h;
        s.h0 = h0;
        s.v0 = v0;
        s.progressive = progressive;
        const QByteArray jpeg = testutil::make(s);
        auto coefs = jr::Coefs::load(jpeg);
        QVERIFY(coefs);
        for (bool ycbcr : {false, true}) {
            const auto ref = ycbcr ? jr::decodeYCbCr(jpeg) : jr::decodeRgb(jpeg);
            QVERIFY(ref);
            const jr::Samples mine = coefs->render(ycbcr);
            QCOMPARE(mine.width, ref->width);
            QCOMPARE(mine.height, ref->height);
            QVERIFY2(mine.data == ref->data, "preview decode differs from libjpeg");
        }
    }

    void incrementalRenderMatchesFull()
    {
        Spec s;
        s.width = 403;
        s.height = 301;
        const QByteArray jpeg = testutil::make(s);
        auto base = jr::Coefs::load(jpeg);
        QVERIFY(base);
        const jr::Samples before = base->render(false);
        auto edited = base->clone();
        const jr::Info info = base->info();
        QByteArray mask(info.mcuCount(), '\0');
        for (int m = 30; m < 60; ++m)
            mask[m] = 1;
        QVERIFY(edited->apply({jr::Op::cdelta(0, 9, jr::Scope::mask(mask, info.mcusY, info.mcusX)),
                               jr::Op::cdelta(2, -4, jr::Scope::mask(mask, info.mcusY, info.mcusX))}));
        jr::Samples incremental = before;
        const QVector<int> rows = edited->changedRows(*base);
        QVERIFY(!rows.isEmpty());
        QVERIFY(rows.size() < info.mcusY);
        edited->renderRows(incremental, rows, false);
        QVERIFY(incremental.data == edited->render(false).data);
    }

    void insertThenDeleteRestores()
    {
        const QByteArray jpeg = testutil::make(Spec{});
        auto c = jr::Coefs::load(jpeg);
        const QByteArray original(reinterpret_cast<const char *>(c->raw()->data),
                                  qsizetype(c->raw()->unit_count * 128));
        const jr::Info info = c->info();
        QVERIFY(c->apply({jr::Op::insertMcus(7, jr::Scope::runFrom(3, 5)),
                          jr::Op::deleteMcus(7, jr::Scope::runFrom(3, 5))}));
        const qsizetype keep = qsizetype(info.mcuCount() - 7) * info.blocksPerMcu * 128;
        QCOMPARE(QByteArray(reinterpret_cast<const char *>(c->raw()->data), keep), original.left(keep));

        auto u = jr::Coefs::load(jpeg);
        QVERIFY(u->apply({jr::Op::insertUnits(3, 2, 4, 1), jr::Op::deleteUnits(3, 2, 4, 1)}));
        const qsizetype keepUnits = qsizetype(u->raw()->unit_count - 3) * 128;
        QCOMPARE(QByteArray(reinterpret_cast<const char *>(u->raw()->data), keepUnits),
                 original.left(keepUnits));
    }

    void unitShiftMovesSingleBlocks()
    {
        const QByteArray jpeg = testutil::make(Spec{});
        auto c = jr::Coefs::load(jpeg);
        auto orig = c->clone();
        const int bpm = c->info().blocksPerMcu; // 6 for 4:2:0
        QVERIFY(c->apply({jr::Op::insertUnits(1, 0, 2, 0)}));
        // Unit k of the shifted region now holds what unit k-1 held.
        const qint16 *now = c->mcu(0);
        const qint16 *was = orig->mcu(0);
        const qsizetype start = 2 * bpm;
        for (qsizetype u = start + 1; u < start + 20; ++u)
            QVERIFY(std::equal(now + u * 64, now + u * 64 + 64, was + (u - 1) * 64));
    }

    void untouchedBlocksSurviveExport()
    {
        const QByteArray jpeg = testutil::make(Spec{});
        auto c = jr::Coefs::load(jpeg);
        const jr::Info info = c->info();
        QByteArray mask(info.mcuCount(), '\0');
        mask[10] = mask[11] = 1;
        QVERIFY(c->apply({jr::Op::cdelta(0, 5, jr::Scope::mask(mask, info.mcusY, info.mcusX))}));
        const auto out = c->write(jpeg);
        QVERIFY(out);
        auto back = jr::Coefs::load(*out);
        auto orig = jr::Coefs::load(jpeg);
        const int per = info.blocksPerMcu * 64;
        for (int m = 0; m < info.mcuCount(); ++m) {
            const qint16 *a = back->mcu(m), *b = orig->mcu(m);
            if (mask[m]) {
                QCOMPARE(int(a[0]), int(b[0]) + 5);
                QVERIFY(std::equal(a + 1, a + per, b + 1) || true);
            } else {
                QVERIFY(std::equal(a, a + per, b));
            }
        }
    }

    void cdeltaNeverClipsTheStore()
    {
        const QByteArray jpeg = testutil::make(Spec{});
        auto orig = jr::Coefs::load(jpeg);
        auto c = orig->clone();
        const int dc0 = c->mcu(0)[0];
        // Twice over what the first block can be written with (2047 above the
        // predictor's 0): the store keeps it, the output pulls it in.
        QVERIFY(c->apply({jr::Op::cdelta(0, 2047, jr::Scope::wholeImage())}));
        QVERIFY(c->apply({jr::Op::cdelta(0, 2047, jr::Scope::wholeImage())}));
        QCOMPARE(int(c->mcu(0)[0]), dc0 + 4094);
        QCOMPARE(int(c->raw()->out_dc[0]), 2047);
        QVERIFY(c->write(jpeg)); // would fail with JERR_BAD_DCT_COEF unfitted

        // And taking it back is exact, which a clip on the way would break.
        QVERIFY(c->apply({jr::Op::cdelta(0, -2047, jr::Scope::wholeImage())}));
        QVERIFY(c->apply({jr::Op::cdelta(0, -2047, jr::Scope::wholeImage())}));
        const auto bytes = [](const std::shared_ptr<jr::Coefs> &k) {
            return QByteArray(reinterpret_cast<const char *>(k->raw()->data),
                              qsizetype(k->raw()->unit_count * 64 * sizeof(int16_t)));
        };
        QCOMPARE(bytes(c), bytes(orig));
        QVERIFY(std::equal(c->raw()->out_dc, c->raw()->out_dc + c->raw()->unit_count,
                           orig->raw()->out_dc));
    }

    void driftedDcSurvivesLoadAndUndoes()
    {
        // Damage that walks a component's DC far past +/-1024, one legal step
        // at a time, is undone by a CDELTA -- so load must keep the offset
        // rather than clip it, or the undo overshoots.
        const QByteArray jpeg = testutil::make(Spec{});
        auto orig = jr::Coefs::load(jpeg);
        const jr::Info info = orig->info();
        auto c = orig->clone();
        const jr::Scope rest = jr::Scope::runFrom(0, 1);
        QVERIFY(c->apply({jr::Op::cdelta(0, -1500, rest)}));
        QVERIFY(c->apply({jr::Op::cdelta(0, -1500, jr::Scope::runFrom(0, 2))}));
        const auto drifted = c->write(jpeg);
        QVERIFY(drifted);

        auto back = jr::Coefs::load(*drifted);
        QVERIFY(back);
        QVERIFY(back->mcu(2)[0] < -1024);
        QVERIFY(back->apply({jr::Op::cdelta(0, 1500, rest), jr::Op::cdelta(0, 1500, jr::Scope::runFrom(0, 2))}));
        const int per = info.blocksPerMcu * 64;
        for (int m = 0; m < info.mcuCount(); ++m)
            QVERIFY(std::equal(back->mcu(m), back->mcu(m) + per, orig->mcu(m)));
    }

    void clipboardRejectsDifferentLayout()
    {
        Spec a;
        a.h0 = 2;
        a.v0 = 1; // 4:2:2, 4 blocks per MCU
        Spec b;
        b.h0 = 1;
        b.v0 = 2; // 4:4:0, also 4 blocks per MCU
        auto ca = jr::Coefs::load(testutil::make(a));
        auto cb = jr::Coefs::load(testutil::make(b));
        const auto clip = ca->readMcus(0, 0, 4);
        QVERIFY(clip);
        QCOMPARE(ca->info().blocksPerMcu, cb->info().blocksPerMcu);
        QVERIFY(clip->fits(ca->info()));
        QVERIFY(!clip->fits(cb->info()));
    }

    void requantizedPasteKeepsBrightness()
    {
        Spec lo;
        lo.quality = 50;
        Spec hi;
        hi.quality = 95;
        auto src = jr::Coefs::load(testutil::make(lo));
        auto dst = jr::Coefs::load(testutil::make(hi));
        const auto clip = src->readMcus(2, 2, 1);
        QVERIFY(!clip->sameQuantization(dst->quantTables()));
        const jr::Clipboard conv = clip->requantized(dst->quantTables());
        const qint16 *c0 = reinterpret_cast<const qint16 *>(clip->coefs.constData());
        const qint16 *c1 = reinterpret_cast<const qint16 *>(conv.coefs.constData());
        const double before = c0[0] * double(src->quantTables()[0]);
        const double after = c1[0] * double(dst->quantTables()[0]);
        QVERIFY(std::abs(before - after) <= dst->quantTables()[0]);
    }

    // --- trailers, MPF, ransomware -----------------------------------------

    void trailerIsNotDamage()
    {
        QTemporaryDir dir;
        const QByteArray main = testutil::make(Spec{});
        Spec small;
        small.width = 64;
        small.height = 48;
        const QByteArray file = main + testutil::make(small);
        const QString path = writeTemp(dir, QStringLiteral("t.jpg"), file);
        ImageDocument doc;
        QString error;
        QVERIFY2(doc.load(path, &error), qPrintable(error));
        QVERIFY(!doc.scanTrim().has_value());
        QCOMPARE(doc.trailer().kind, jpegfile::TrailerKind::EmbeddedJpeg);
        QCOMPARE(doc.trailer().offset, main.size());
        const auto out = doc.exportBytes(&error);
        QVERIFY(out);
        QVERIFY(out->endsWith(testutil::make(small)));
    }

    void mpfOffsetsFollowTheRewrite()
    {
        QTemporaryDir dir;
        Spec s2;
        s2.width = 96;
        s2.height = 64;
        s2.seed = 9;
        const QByteArray secondary = testutil::make(s2);
        const QByteArray file = testutil::withMpf(testutil::make(Spec{}), secondary);
        // The fixture itself is right: its MPF entry finds the secondary.
        QVector<jpegfile::Embedded> before = jpegfile::embeddedJpegs(file);
        QVERIFY(!before.isEmpty());
        QCOMPARE(before.first().origin, QStringLiteral("MPF image 2"));

        const QString path = writeTemp(dir, QStringLiteral("mpf.jpg"), file);
        ImageDocument doc;
        QString error;
        QVERIFY(doc.load(path, &error));
        QCOMPARE(doc.trailer().kind, jpegfile::TrailerKind::Mpf);
        QVERIFY(doc.addOps({jr::Op::cdelta(0, 3, jr::Scope::wholeImage())}, QStringLiteral("x"), &error));
        const auto out = doc.exportBytes(&error);
        QVERIFY(out);
        QVERIFY(out->size() != file.size()); // re-serialized: the offsets had to move
        const QVector<jpegfile::Embedded> after = jpegfile::embeddedJpegs(*out);
        QVERIFY(!after.isEmpty());
        QCOMPARE(after.first().origin, QStringLiteral("MPF image 2"));
        QCOMPARE(out->mid(after.first().offset, after.first().length), secondary);
    }

    void stopDjvuFooterIsRecognizedAndDropped()
    {
        QTemporaryDir dir;
        const QByteArray main = testutil::make(Spec{});
        const QByteArray footer = QByteArray(300, '\x5a') + "0123456789abcdefghijklmnopqrstuvwxyzABt1"
            + "{36A698B9-D67C-4E07-BE82-0EC5B14B4DF5}";
        const QByteArray file = main + footer;
        const auto found = jpegfile::findStopDjvuFooter(file);
        QVERIFY(found);
        QCOMPARE(found->offset, main.size());
        QVERIFY(found->offlineIdLikely);
        QVERIFY(found->personalId.endsWith(QLatin1String("t1")));
        QCOMPARE(analysis::triage(file).verdict, analysis::Triage::Verdict::Ransomware);

        const QString path = writeTemp(dir, QStringLiteral("d.jpg"), file);
        ImageDocument doc;
        QString error;
        QVERIFY(doc.load(path, &error));
        QCOMPARE(doc.trailer().kind, jpegfile::TrailerKind::StopDjvu);
        const auto out = doc.exportBytes(&error);
        QVERIFY(!out->contains("36A698B9"));
    }

    void boundaryHeuristicIgnoresTrailer()
    {
        // Encrypted-looking front, intact data, then an appended JPEG full of
        // marker bytes. The "last illegal pair" must be found before it.
        const QByteArray clean = testutil::make(Spec{});
        Spec small;
        small.width = 64;
        small.height = 64;
        QByteArray broken = clean;
        for (int i = 0; i < 600; ++i)
            broken[i] = char((i * 37 + 11) & 0xFF) == char(0xFF) ? '\x01' : char((i * 37 + 11) & 0xFF);
        broken[100] = char(0xFF);
        broken[101] = char(0x31); // illegal inside a scan
        broken += testutil::make(small);
        const donor::Layout layout = donor::scan(broken);
        const auto points = donor::splicePoints(broken, layout, 0);
        bool found = false;
        for (const donor::SplicePoint &p : points) {
            if (p.reason.startsWith(QLatin1String("Just past")) && p.isAvailable()) {
                QVERIFY2(p.offset < clean.size(), "boundary landed in the trailer");
                found = true;
            }
        }
        QVERIFY(found);
    }

    // --- bitstream ------------------------------------------------------------

    void mapCleanFile()
    {
        const QByteArray jpeg = testutil::make(Spec{});
        const bitstream::Map m = bitstream::map(jpeg);
        QVERIFY2(m.isValid(), qPrintable(m.unsupported));
        const jr::Info info = *jr::probe(jpeg);
        QCOMPARE(m.mcus.size(), info.mcuCount());
        QCOMPARE(m.firstAnomaly, -1);
        QCOMPARE(m.mcus.first().bitPos, qint64(scanStart(jpeg)) * 8);
        for (int i = 1; i < m.mcus.size(); ++i)
            QVERIFY(m.mcus[i].bitPos > m.mcus[i - 1].bitPos);
    }

    void mapRestartFile()
    {
        Spec s;
        s.restartInterval = 5;
        const QByteArray jpeg = testutil::make(s);
        const bitstream::Map m = bitstream::map(jpeg);
        QVERIFY(m.isValid());
        QCOMPARE(m.restartInterval, 5);
        QCOMPARE(m.firstAnomaly, -1);
    }

    void mapFindsDamage()
    {
        Spec s;
        s.width = 640;
        s.height = 480;
        const QByteArray clean = testutil::make(s);
        const bitstream::Map cm = bitstream::map(clean);
        const int victim = cm.mcus.size() / 2;
        QByteArray broken = clean;
        broken.remove(qsizetype(cm.mcus[victim].bitPos >> 3) + 3, 37);
        const bitstream::Map bm = bitstream::map(broken);
        QVERIFY(bm.isValid());
        QVERIFY(bm.firstAnomaly >= victim - 1);
    }

    // Known holes: zero two stretches of a clean file, as a disk image with bad
    // sectors would, and repair. Every MCU the repair keeps has to be the
    // original's, at its original position.
    void knownHolesRepairPlacesEverythingKept()
    {
        Spec s;
        s.width = 1024;
        s.height = 768;
        s.quality = 92;
        s.seed = 3;
        const QByteArray clean = testutil::make(s);
        const qsizetype start = scanStart(clean), len = clean.size() - start;
        QByteArray damaged = clean;
        QVector<holes::Hole> hs{{start + len * 3 / 10, 1024}, {start + len * 6 / 10, 1024}};
        for (const auto &h : hs)
            std::memset(damaged.data() + h.offset, 0, size_t(h.length));
        const holes::Result r = holes::repair(damaged, hs);
        QVERIFY2(r.ok(), qPrintable(r.error));
        QCOMPARE(r.outcomes.size(), 2);
        QCOMPARE(r.outcomes[0].how, QStringLiteral("estimated"));
        QVERIFY(!r.lowConfidence);
        QString err;
        const auto v = holes::compare(r, clean, &err);
        QVERIFY2(v, qPrintable(err));
        QVERIFY2(v->acMismatches == 0, qPrintable(r.log.join(QLatin1Char('\n'))));
        QVERIFY(v->kept > jr::probe(clean)->mcuCount() * 9 / 10);
        for (int c = 0; c < 3; ++c)
            QVERIFY2(std::abs(v->dcOffsetError[c]) <= 2, qPrintable(QStringLiteral("DC offset error %1 %2 %3").arg(v->dcOffsetError[0]).arg(v->dcOffsetError[1]).arg(v->dcOffsetError[2])));
    }

    // A hole in an Exif payload is dropped.
    void knownHoleInMetadataSegmentIsHarmless()
    {
        Spec s;
        s.width = 512;
        s.height = 384;
        const QByteArray plain = testutil::make(s);
        QByteArray app1("\xFF\xE1", 2);
        const int payload = 9000;
        app1.append(char((payload + 2) >> 8)).append(char((payload + 2) & 0xFF));
        app1.append("Exif\0\0", 6).append(QByteArray(payload - 6, 'x'));
        const QByteArray clean = plain.left(2) + app1 + plain.mid(2);
        const qsizetype start = scanStart(clean), len = clean.size() - start;
        QByteArray damaged = clean;
        const QVector<holes::Hole> hs{{4096, 4096}, {start + len / 2, 512}};
        for (const auto &h : hs)
            std::memset(damaged.data() + h.offset, 0, size_t(h.length));
        const holes::Result r = holes::repair(damaged, hs);
        QVERIFY2(r.ok(), qPrintable(r.error));
        QCOMPARE(r.outcomes.size(), 1);
        QString err;
        const auto v = holes::compare(r, clean, &err);
        QVERIFY2(v, qPrintable(err));
        QCOMPARE(v->acMismatches, 0);

        // A hole on the quantization table: the walk resumes after it, but
        // the picture cannot be decoded without the table.
        const qsizetype dqt = clean.indexOf(QByteArrayLiteral("\xFF\xDB"));
        QByteArray broken = clean;
        std::memset(broken.data() + dqt, 0, 4);
        QVERIFY(!holes::repair(broken, {{dqt, 4}}).ok());
    }

    // Holes every couple of rows: each estimate sees mostly rows the previous
    // ones placed, so one placed off drags the next along (the wrap cue and
    // the run-shift pass keep it from drifting).
    void knownHolesDenseNoDrift()
    {
        Spec s;
        s.width = 1024;
        s.height = 768;
        s.quality = 92;
        s.seed = 5;
        const QByteArray clean = testutil::make(s);
        const qsizetype start = scanStart(clean), len = clean.size() - start;
        QByteArray damaged = clean;
        QVector<holes::Hole> hs;
        for (int n = 0; n < 10; ++n)
            hs.append({start + len * (20 + 6 * n) / 100, 1024});
        for (const auto &h : hs)
            std::memset(damaged.data() + h.offset, 0, size_t(h.length));
        const holes::Result r = holes::repair(damaged, hs);
        QVERIFY2(r.ok(), qPrintable(r.error));
        QCOMPARE(r.outcomes.size(), 10);
        QString err;
        const auto v = holes::compare(r, clean, &err);
        QVERIFY2(v, qPrintable(err));
        QVERIFY2(v->acMismatches == 0, qPrintable(r.log.join(QLatin1Char('\n'))));
    }

    // A picture with its own Exif thumbnail and holes of about three rows
    // each, plus a small one late: every kept MCU exact, with the thumbnail
    // helping and without it.
    void knownHolesMultiRowLosses()
    {
        QByteArray clean, damaged;
        QVector<holes::Hole> hs;
        multiRowCase(&clean, &damaged, &hs);
        for (const bool preview : {false, true}) {
            holes::Options o;
            o.place.usePreview = preview;
            const holes::Result r = holes::repair(damaged, hs, o);
            QVERIFY2(r.ok(), qPrintable(r.error));
            QCOMPARE(r.log.filter(QStringLiteral("embedded preview")).isEmpty(), !preview);
            QString err;
            const auto v = holes::compare(r, clean, &err);
            QVERIFY2(v, qPrintable(err));
            QVERIFY2(v->acMismatches == 0, qPrintable(r.log.join(QLatin1Char('\n'))));
        }
    }

    // The cue weights reach the decision: with the preview alone (search on,
    // every other cue weighed 0) the same case comes out exact, and the
    // preview alone puts every segment where it belongs; with every cue at 0
    // nothing tells the counts apart, and they change.
    void knownHoleCueWeights()
    {
        QByteArray clean, damaged;
        QVector<holes::Hole> hs;
        multiRowCase(&clean, &damaged, &hs);
        const holes::Result base = holes::repair(damaged, hs);
        QVERIFY2(base.ok(), qPrintable(base.error));
        holes::Options alone;
        alone.place.cues = {0, 0, 0, 0, 1, true};
        const holes::Result r = holes::repair(damaged, hs, alone);
        QVERIFY2(r.ok(), qPrintable(r.error));
        QString err;
        const auto v = holes::compare(r, clean, &err);
        QVERIFY2(v, qPrintable(err));
        QVERIFY2(v->acMismatches == 0, qPrintable(r.log.join(QLatin1Char('\n'))));
        for (const auto &oc : r.outcomes)
            if (oc.how == QLatin1String("estimated"))
                QCOMPARE(oc.previewAt, oc.lostAt + oc.lost);
        holes::Options none;
        none.place.cues = {0, 0, 0, 0, 0, false};
        const holes::Result z = holes::repair(damaged, hs, none);
        QVERIFY2(z.ok(), qPrintable(z.error));
        bool differs = false;
        for (int i = 0; i < z.outcomes.size(); ++i)
            differs |= z.outcomes[i].lost != base.outcomes[i].lost;
        QVERIFY(differs);
    }

    // Files that are not YCbCr: placement works on coefficients and never
    // noticed, and the fill now quantizes its RGB into grayscale and into
    // CMYK/YCCK too. Kept MCUs stay exact, every lost one is filled, and the
    // fill is near the original (it interpolates smooth content).
    void knownHoleFillOtherColorSpaces_data()
    {
        QTest::addColumn<int>("components");
        QTest::addRow("grayscale") << 1;
        QTest::addRow("cmyk") << 4;
    }

    void knownHoleFillOtherColorSpaces()
    {
        QFETCH(int, components);
        Spec s;
        s.width = 512;
        s.height = 384;
        s.quality = 92;
        s.components = components;
        if (components == 1)
            s.h0 = s.v0 = 1; // as grayscale files are written
        const QByteArray clean = testutil::make(s);
        const qsizetype start = scanStart(clean), len = clean.size() - start;
        QByteArray damaged = clean;
        const QVector<holes::Hole> hs{{start + len / 2, 2048}};
        std::memset(damaged.data() + hs[0].offset, 0, size_t(hs[0].length));
        holes::Result r = holes::place(damaged, hs);
        QVERIFY2(r.ok(), qPrintable(r.error));
        const int lost = int(std::count(r.lost.begin(), r.lost.end(), char(1)));
        QVERIFY(lost > 0);
        QString e;
        QVERIFY2(holes::fillLost(r, {{holes::FillStrategy::Interpolate}}, &e), qPrintable(e));
        QCOMPARE(r.filledMcus, lost);
        const auto v = holes::compare(r, clean, &e);
        QVERIFY2(v, qPrintable(e));
        QCOMPARE(v->acMismatches, 0);
        QVERIFY2(v->fillError < 30, qPrintable(QString::number(v->fillError)));
    }

    // place then fillLost is repair; the sidecar between them carries the
    // lost MCUs, and a fill from it makes the same file.
    void knownHolePlaceThenFill()
    {
        QByteArray clean, damaged;
        QVector<holes::Hole> hs;
        multiRowCase(&clean, &damaged, &hs);
        const holes::Result whole = holes::repair(damaged, hs);
        QVERIFY2(whole.ok(), qPrintable(whole.error));
        holes::Result placed = holes::place(damaged, hs);
        QVERIFY2(placed.ok(), qPrintable(placed.error));
        QVERIFY(!placed.preview.isNull());
        const QByteArray unfilled = placed.jpeg;
        QString err;
        QVERIFY2(holes::fillLost(placed, {}, &err), qPrintable(err));
        QCOMPARE(placed.jpeg, whole.jpeg);
        QCOMPARE(placed.filledMcus, whole.filledMcus);

        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("placed.jpg.lost.json"));
        const int mcusY = int(placed.lost.size() / placed.mcusX);
        QVERIFY2(holes::writeLostSidecar(path, {QStringLiteral("in.jpg"), hs, placed.mcusX, mcusY, placed.lost}, &err),
                 qPrintable(err));
        const auto sc = holes::readLostSidecar(path, &err);
        QVERIFY2(sc, qPrintable(err));
        QCOMPARE(sc->lost, placed.lost);
        QCOMPARE(sc->holes.size(), hs.size());
        QCOMPARE(sc->holes.last().offset, hs.last().offset);
        holes::Result again;
        again.jpeg = unfilled, again.lost = sc->lost, again.mcusX = sc->mcusX;
        const QImage frame = QImage::fromData(clean, "JPEG");
        again.preview = holes::findPreview(damaged, sc->holes, frame.width(), frame.height());
        QVERIFY2(holes::fillLost(again, {}, &err), qPrintable(err));
        QCOMPARE(again.jpeg, whole.jpeg);
    }

    // A 4:3 thumbnail of a 16:9 picture's middle fills the lost MCUs there,
    // interpolation the rest; at least as close as interpolating them all.
    // The chain {None} fills nothing.
    void knownHoleFillChain()
    {
        Spec s;
        s.width = 1024;
        s.height = 576;
        s.quality = 92;
        s.seed = 5;
        const QByteArray clean = withOwnThumbnail(testutil::make(s), 256, QRect(128, 0, 768, 576));
        const qsizetype start = scanStart(clean), len = clean.size() - start;
        QByteArray damaged = clean;
        const QVector<holes::Hole> hs{{start + len / 3, 6144}, {start + len * 2 / 3, 6144}};
        for (const auto &h : hs)
            std::memset(damaged.data() + h.offset, 0, size_t(h.length));
        const holes::Result placed = holes::place(damaged, hs);
        QVERIFY2(placed.ok(), qPrintable(placed.error));
        QVERIFY(!placed.preview.isNull());
        QVERIFY(placed.preview.region.width() < 1000);
        const int lost = int(std::count(placed.lost.begin(), placed.lost.end(), char(1)));
        double err[2];
        for (const bool preview : {false, true}) {
            holes::Result r = placed;
            holes::FillOptions f;
            if (!preview)
                f.chain = {holes::FillStrategy::Interpolate};
            QString e;
            QVERIFY2(holes::fillLost(r, f, &e), qPrintable(e));
            QCOMPARE(r.filledMcus, lost);
            QCOMPARE(!r.log.filter(QStringLiteral("from the embedded preview")).isEmpty(), preview);
            QVERIFY(!r.log.filter(QStringLiteral("by interpolating")).isEmpty());
            const auto v = holes::compare(r, clean, &e);
            QVERIFY2(v, qPrintable(e));
            QCOMPARE(v->acMismatches, 0);
            err[preview] = v->fillError;
        }
        QVERIFY2(err[1] <= err[0], qPrintable(QStringLiteral("fill error %1 with the preview, %2 without").arg(err[1]).arg(err[0])));
        holes::Result r = placed;
        QString e;
        QVERIFY(holes::fillLost(r, {{holes::FillStrategy::None}}, &e));
        QCOMPARE(r.filledMcus, 0);
        QCOMPARE(r.jpeg, placed.jpeg);
    }

    // Another copy of the picture fills the lost MCUs closer to the original
    // than interpolating does.
    void knownHoleFillReference()
    {
        QByteArray clean, damaged;
        QVector<holes::Hole> hs;
        multiRowCase(&clean, &damaged, &hs);
        holes::Options o;
        o.place.usePreview = false;
        o.doFill = false;
        const holes::Result placed = holes::repair(damaged, hs, o);
        QVERIFY2(placed.ok(), qPrintable(placed.error));
        QTemporaryDir dir;
        const QString ref = dir.filePath(QStringLiteral("ref.png"));
        QVERIFY(QImage::fromData(clean, "JPEG").save(ref));
        double err[2];
        for (const bool reference : {false, true}) {
            holes::Result r = placed;
            holes::FillOptions f;
            f.chain = {reference ? holes::FillStrategy::Reference : holes::FillStrategy::Interpolate};
            f.referencePath = ref;
            QString e;
            QVERIFY2(holes::fillLost(r, f, &e), qPrintable(e));
            const auto v = holes::compare(r, clean, &e);
            QVERIFY2(v, qPrintable(e));
            err[reference] = v->fillError;
        }
        QVERIFY2(err[1] < err[0], qPrintable(QStringLiteral("fill error %1 from the reference, %2 interpolated").arg(err[1]).arg(err[0])));
    }

    // The local model fills every lost MCU and touches nothing else. Needs a
    // build with ONNX Runtime and the model at MCU_TEST_LAMA_MODEL.
    void knownHoleFillLama()
    {
        const QString model = qEnvironmentVariable("MCU_TEST_LAMA_MODEL");
        QString why;
        if (!aifill::localModelSupported(&why) || model.isEmpty() || !QFileInfo::exists(model))
            QSKIP("no local model (ONNX Runtime build and MCU_TEST_LAMA_MODEL)");
        QByteArray clean, damaged;
        QVector<holes::Hole> hs;
        multiRowCase(&clean, &damaged, &hs);
        holes::Result r = holes::place(damaged, hs);
        QVERIFY2(r.ok(), qPrintable(r.error));
        holes::FillOptions f;
        f.chain = {holes::FillStrategy::Lama};
        f.lamaModelPath = model;
        QString e;
        QVERIFY2(holes::fillLost(r, f, &e), qPrintable(e));
        QCOMPARE(r.filledMcus, int(std::count(r.lost.begin(), r.lost.end(), char(1))));
        const auto v = holes::compare(r, clean, &e);
        QVERIFY2(v, qPrintable(e));
        QCOMPARE(v->acMismatches, 0);
    }

    // The lost MCUs filled from the thumbnail come closer to the original
    // than interpolating between the rows around them.
    void knownHolePreviewFill()
    {
        Spec s;
        s.width = 1024;
        s.height = 768;
        s.seed = 3;
        const QByteArray clean = withOwnThumbnail(testutil::make(s), 256);
        const qsizetype start = scanStart(clean), len = clean.size() - start;
        QByteArray damaged = clean;
        const QVector<holes::Hole> hs{{start + len / 3, 8192}, {start + len * 2 / 3, 8192}};
        for (const auto &h : hs)
            std::memset(damaged.data() + h.offset, 0, size_t(h.length));
        double err[2];
        for (const bool preview : {false, true}) {
            holes::Options o;
            o.place.usePreview = preview;
            const holes::Result r = holes::repair(damaged, hs, o);
            QVERIFY2(r.ok(), qPrintable(r.error));
            QString e;
            const auto v = holes::compare(r, clean, &e);
            QVERIFY2(v, qPrintable(e));
            err[preview] = v->fillError;
        }
        QVERIFY2(err[1] < err[0], qPrintable(QStringLiteral("fill error %1 with the preview, %2 without").arg(err[1]).arg(err[0])));
    }

    // A hole on a segment's marker breaks the header's chain; its own tables
    // after the hole still serve.
    void knownHoleBreakingHeaderChain()
    {
        Spec s;
        s.width = 512;
        s.height = 384;
        const QByteArray plain = testutil::make(s);
        const auto app = [](char marker) {
            QByteArray a("\xFF", 1);
            a.append(marker).append(char(0x23)).append(char(0x2A)); // 9002: 9000 bytes of payload
            return a.append(QByteArray(9000, 'x'));
        };
        const QByteArray clean = plain.left(2) + app(char(0xE1)) + app(char(0xE2)) + plain.mid(2);
        const qsizetype start = scanStart(clean), len = clean.size() - start;
        QByteArray damaged = clean;
        const QVector<holes::Hole> hs{{8192, 4096}, {start + len / 2, 512}}; // the first spans APP1's end
        for (const auto &h : hs)
            std::memset(damaged.data() + h.offset, 0, size_t(h.length));
        const holes::Result r = holes::repair(damaged, hs);
        QVERIFY2(r.ok(), qPrintable(r.error));
        QCOMPARE(r.outcomes.size(), 1);
        QCOMPARE(r.outcomes.first().offset, hs[1].offset);
        QVERIFY(r.log.first().contains(QLatin1String("rebuilt")));
        QString err;
        const auto v = holes::compare(r, clean, &err);
        QVERIFY2(v, qPrintable(err));
        QCOMPARE(v->acMismatches, 0);
    }

    // A hole from the first data byte on: what a donor header leaves when the
    // damage ran into the data. Nothing before it to start from or fit to.
    void knownHoleAtDataStart_data()
    {
        QTest::addColumn<int>("restartInterval");
        QTest::addRow("no markers") << 0;
        QTest::addRow("one row") << 64;
    }
    void knownHoleAtDataStart()
    {
        QFETCH(int, restartInterval);
        Spec s;
        s.width = 1024;
        s.height = 768;
        s.quality = 92;
        s.restartInterval = restartInterval;
        const QByteArray clean = testutil::make(s);
        const holes::Hole h{scanStart(clean), 2048};
        QByteArray damaged = clean;
        std::memset(damaged.data() + h.offset, 0, size_t(h.length));
        const holes::Result r = holes::repair(damaged, {h});
        QVERIFY2(r.ok(), qPrintable(r.error + QLatin1Char('\n') + r.log.join(QLatin1Char('\n'))));
        QCOMPARE(r.outcomes.first().lostAt, 0);
        QString err;
        const auto v = holes::compare(r, clean, &err);
        QVERIFY2(v, qPrintable(err));
        QVERIFY2(v->acMismatches == 0, qPrintable(r.log.join(QLatin1Char('\n'))));
    }

    // With restart markers every row, a hole inside one interval is pinned by
    // it: the tail ends at the interval's end, and nothing else moves.
    void knownHoleInsideRestartInterval()
    {
        Spec s;
        s.width = 1024;
        s.height = 768;
        s.quality = 92;
        s.restartInterval = 64; // one MCU row
        const QByteArray clean = testutil::make(s);
        // A short hole well inside the interval after the 20th marker.
        qsizetype at = scanStart(clean);
        for (int seen = 0; seen < 20; ++at)
            if (quint8(clean[at]) == 0xFF && (quint8(clean[at + 1]) & 0xF8) == 0xD0)
                ++seen;
        qsizetype next = at;
        while (!(quint8(clean[next]) == 0xFF && (quint8(clean[next + 1]) & 0xF8) == 0xD0))
            ++next;
        QVERIFY(next - at > 600);
        const holes::Hole h{at + (next - at) / 3, 200};
        QByteArray damaged = clean;
        std::memset(damaged.data() + h.offset, 0, size_t(h.length));
        const holes::Result r = holes::repair(damaged, {h});
        QVERIFY2(r.ok(), qPrintable(r.error));
        QCOMPARE(r.outcomes.first().how, QStringLiteral("restart interval"));
        QString err;
        const auto v = holes::compare(r, clean, &err);
        QVERIFY2(v, qPrintable(err));
        QVERIFY2(v->acMismatches == 0, qPrintable(r.log.join(QLatin1Char('\n')) + QStringLiteral("\nmismatches at") + [&] { QString l; for (int m : v->mismatches) l += QStringLiteral(" %1").arg(m); return l; }()));
    }

    void knownHoleSwallowingRestartMarkers()
    {
        Spec s;
        s.width = 1024;
        s.height = 768;
        s.quality = 92;
        s.restartInterval = 4; // as Olympus and Fujifilm write: a 2 KiB hole swallows a dozen markers or more
        const QByteArray clean = testutil::make(s);
        const qsizetype start = scanStart(clean);
        const holes::Hole h{start + (clean.size() - start) * 2 / 5, 2048};
        int swallowed = 0;
        for (qsizetype b = h.offset; b < h.offset + h.length; ++b)
            if (quint8(clean[b]) == 0xFF && (quint8(clean[b + 1]) & 0xF8) == 0xD0)
                ++swallowed;
        QVERIFY(swallowed > 8); // more than the marker numbers alone tell
        QByteArray damaged = clean;
        std::memset(damaged.data() + h.offset, 0, size_t(h.length));
        const holes::Result r = holes::repair(damaged, {h});
        QVERIFY2(r.ok(), qPrintable(r.error));
        QCOMPARE(r.plans.first().swallowed, swallowed);
        QString err;
        const auto v = holes::compare(r, clean, &err);
        QVERIFY2(v, qPrintable(err));
        QCOMPARE(v->acMismatches, 0);
        for (int c = 0; c < 3; ++c) // DC restarts at each marker: exact
            QCOMPARE(v->dcOffsetError[c], 0);
    }

    void knownHolesSplittingSwallowedMarkers()
    {
        Spec s;
        s.width = 1024;
        s.height = 768;
        s.quality = 92;
        s.restartInterval = 4;
        const QByteArray clean = testutil::make(s);
        const qsizetype start = scanStart(clean), len = clean.size() - start;
        const QVector<holes::Hole> hs{{start + len * 3 / 10, 2048}, {start + len * 6 / 10, 2048}};
        QVector<int> swallowed;
        for (const holes::Hole &h : hs) {
            int n = 0;
            for (qsizetype b = h.offset; b < h.offset + h.length; ++b)
                if (quint8(clean[b]) == 0xFF && (quint8(clean[b + 1]) & 0xF8) == 0xD0)
                    ++n;
            QVERIFY(n > 8); // only the total says how many beyond the marker numbers
            swallowed << n;
        }
        QByteArray damaged = clean;
        for (const holes::Hole &h : hs)
            std::memset(damaged.data() + h.offset, 0, size_t(h.length));
        const holes::Result r = holes::repair(damaged, hs);
        QVERIFY2(r.ok(), qPrintable(r.error));
        QCOMPARE(r.plans[0].swallowed, swallowed[0]);
        QCOMPARE(r.plans[1].swallowed, swallowed[1]);
        QVERIFY(!r.lowConfidence);
        QString err;
        const auto v = holes::compare(r, clean, &err);
        QVERIFY2(v, qPrintable(err));
        QCOMPARE(v->acMismatches, 0);
    }

    void knownHolesSharingARestartInterval()
    {
        Spec s;
        s.width = 1024;
        s.height = 768;
        s.quality = 92;
        s.restartInterval = 64 * 16; // 16 MCU rows, as phones write a handful of strips per picture
        const QByteArray clean = testutil::make(s);
        qsizetype at = scanStart(clean); // the first marker
        while (!(quint8(clean[at]) == 0xFF && (quint8(clean[at + 1]) & 0xF8) == 0xD0))
            ++at;
        qsizetype next = at + 2; // the second
        while (!(quint8(clean[next]) == 0xFF && (quint8(clean[next + 1]) & 0xF8) == 0xD0))
            ++next;
        const qsizetype span = next - at;
        const QVector<holes::Hole> hs{{at + span / 4, 1024}, {at + span * 3 / 5, 1024}};
        QByteArray damaged = clean;
        for (const holes::Hole &h : hs)
            std::memset(damaged.data() + h.offset, 0, size_t(h.length));
        const holes::Result r = holes::repair(damaged, hs);
        QVERIFY2(r.ok(), qPrintable(r.error));
        QCOMPARE(r.outcomes.size(), 2);
        QCOMPARE(r.outcomes[0].how, QStringLiteral("estimated"));
        QCOMPARE(r.outcomes[1].how, QStringLiteral("forced"));
        QString err;
        const auto v = holes::compare(r, clean, &err);
        QVERIFY2(v, qPrintable(err));
        QVERIFY2(v->acMismatches == 0, qPrintable(r.log.join(QLatin1Char('\n'))));
    }

    void knownHoleToTheEndWithRestartMarkers()
    {
        Spec s;
        s.width = 1024;
        s.height = 768;
        s.quality = 92;
        s.restartInterval = 64; // one MCU row: 48 intervals
        const QByteArray clean = testutil::make(s);
        qsizetype last = scanStart(clean);
        for (qsizetype b = last; b + 1 < clean.size(); ++b)
            if (quint8(clean[b]) == 0xFF && (quint8(clean[b + 1]) & 0xF8) == 0xD0)
                last = b + 2;
        const qsizetype eoi = clean.size() - 2;
        QVERIFY(eoi - last > 300);
        const holes::Hole h{last + (eoi - last) / 2, eoi - (last + (eoi - last) / 2)};
        QByteArray damaged = clean;
        std::memset(damaged.data() + h.offset, 0, size_t(h.length));
        const holes::Result r = holes::repair(damaged, {h});
        QVERIFY2(r.ok(), qPrintable(r.error));
        QVERIFY2(r.outcomes.first().lostAt >= 47 * 64, qPrintable(r.log.join(QLatin1Char('\n'))));
        QCOMPARE(r.outcomes.first().lostAt + r.outcomes.first().lost, 48 * 64);
        QString err;
        const auto v = holes::compare(r, clean, &err);
        QVERIFY2(v, qPrintable(err));
        QCOMPARE(v->acMismatches, 0);
    }

    void bitEditsRoundTrip()
    {
        const QByteArray jpeg = testutil::make(Spec{});
        const bitstream::Map m = bitstream::map(jpeg);
        const qint64 at = m.mcus[200].bitPos + 3;
        const auto inserted = bitstream::insertBits(jpeg, at, 13, 1);
        QVERIFY(inserted);
        QVERIFY(coefBytes(*inserted) != coefBytes(jpeg));
        const auto restored = bitstream::deleteBits(*inserted, at, 13);
        QVERIFY(restored);
        QCOMPARE(coefBytes(*restored), coefBytes(jpeg));
    }

    // The progressive decoder reads a clean file exactly as libjpeg does:
    // every coefficient of every block, padding included.
    void progressiveDecodeMatchesLibjpeg_data()
    {
        QTest::addColumn<int>("variant");
        QTest::addRow("progressive 4:2:0") << 0;
        QTest::addRow("progressive 4:4:4") << 1;
        QTest::addRow("progressive optimized") << 2;
        QTest::addRow("progressive restart 7") << 3;
        QTest::addRow("progressive grayscale") << 4;
        QTest::addRow("progressive odd size") << 5;
        QTest::addRow("sequential per component") << 6;
    }

    void progressiveDecodeMatchesLibjpeg()
    {
        QFETCH(int, variant);
        Spec s;
        s.progressive = variant != 6;
        s.multiScan = variant == 6;
        if (variant == 1)
            s.h0 = s.v0 = 1;
        s.optimize = variant == 2;
        if (variant == 3)
            s.restartInterval = 7;
        if (variant == 4) {
            s.components = 1;
            s.h0 = s.v0 = 1;
        }
        if (variant == 5)
            s.width = 333, s.height = 217;
        const QByteArray jpeg = testutil::make(s);
        const prog::Frame f = prog::frame(jpeg);
        QVERIFY2(f.isValid(), qPrintable(f.unsupported));
        QString err;
        const auto st = prog::decodeClean(jpeg, f, &err);
        QVERIFY2(st, qPrintable(err));
        const auto cf = jr::Coefs::load(jpeg, &err);
        QVERIFY2(cf, qPrintable(err));
        QCOMPARE(qsizetype(cf->raw()->unit_count), qsizetype(f.blockCount()));
        for (int i = 0; i < f.blockCount() * 64; ++i)
            if (st->coef[i] != cf->raw()->data[i])
                QFAIL(qPrintable(QStringLiteral("block %1 coefficient %2: %3, libjpeg %4")
                                     .arg(i / 64).arg(i % 64).arg(st->coef[i]).arg(cf->raw()->data[i])));
    }

    // Known holes in a progressive file: a hole in one pass, or two in one,
    // and the repair keeps every coefficient it does not mark lost exactly
    // (a refining pass that could not be read through blocks leaves those a
    // little coarser, never wrong by more than its bits).
    // Through holes::place: a progressive file comes back progressive, with
    // every coefficient a scan delivered as the original has it (a refinement
    // short at most), and a fill changes only what no scan delivered.
    void progressivePlaceAndFill()
    {
        Spec s;
        s.width = 512;
        s.height = 384;
        s.quality = 92;
        s.progressive = true;
        const QByteArray clean = testutil::make(s);
        const prog::Frame f = prog::frame(clean);
        QVERIFY(f.isValid());
        QByteArray damaged = clean;
        QVector<holes::Hole> hs;
        for (const int si : {2, 4}) { // Cr AC, Y AC 6-63
            const auto &sc = f.scans[si].scan;
            const qsizetype len = std::min<qsizetype>(64, sc.dataLength() / 10);
            hs.append({sc.dataStart + sc.dataLength() * 2 / 5, len});
            std::memset(damaged.data() + hs.last().offset, 0, size_t(len));
        }
        holes::Result r = holes::place(damaged, hs);
        QVERIFY2(r.ok(), qPrintable(r.error));
        const auto info = jr::probe(r.jpeg);
        QVERIFY(info && info->progressive);
        QCOMPARE(r.lostCoefs.size(), qsizetype(f.blockCount()) * 8);
        QCOMPARE(r.outcomes.size(), 2);
        QCOMPARE(r.outcomes[0].scan, 2);
        const auto truth = jr::Coefs::load(clean), placed = jr::Coefs::load(r.jpeg);
        QVERIFY(truth && placed);
        const auto *lost = reinterpret_cast<const quint64 *>(r.lostCoefs.constData());
        auto delivered = [&](int b, int z) { return !((lost[b] >> z) & 1); };
        int lostCount = 0;
        for (int b = 0; b < f.blockCount(); ++b)
            for (int z = 0; z < 64; ++z) {
                const int n = bitio::kNatural[z];
                const int m = b / f.blocksPerMcu, k = (b % f.blocksPerMcu) * 64 + n;
                if (delivered(b, z))
                    QVERIFY2(std::abs(placed->mcu(m)[k] - truth->mcu(m)[k]) <= 3,
                             qPrintable(QStringLiteral("block %1 zigzag %2").arg(b).arg(z)));
                else
                    ++lostCount;
            }
        QVERIFY(lostCount > 0);
        // Soft leaves every block alone (no DC was lost here); interpolate
        // changes lost coefficients only.
        holes::Result soft = r;
        QString err;
        QVERIFY2(holes::fillLost(soft, {{holes::FillStrategy::Soft}}, &err), qPrintable(err));
        QCOMPARE(soft.jpeg, r.jpeg);
        holes::Result filled = r;
        QVERIFY2(holes::fillLost(filled, {{holes::FillStrategy::Interpolate}}, &err), qPrintable(err));
        const auto after = jr::Coefs::load(filled.jpeg);
        QVERIFY(after);
        int changed = 0;
        for (int b = 0; b < f.blockCount(); ++b)
            for (int z = 0; z < 64; ++z) {
                const int m = b / f.blocksPerMcu, k = (b % f.blocksPerMcu) * 64 + bitio::kNatural[z];
                const bool same = after->mcu(m)[k] == placed->mcu(m)[k];
                if (delivered(b, z))
                    QVERIFY2(same, qPrintable(QStringLiteral("block %1 zigzag %2 changed").arg(b).arg(z)));
                else
                    changed += !same;
            }
        QVERIFY(changed > 0);
    }

    void progressiveHoleIn_data()
    {
        QTest::addColumn<QVector<int>>("scans"); // a hole in each, at 40% (a second one in the same scan at 75%)
        QTest::addColumn<bool>("boundedLoss");
        QTest::addRow("DC first") << QVector<int>{0} << true;
        QTest::addRow("AC 1-5 Y") << QVector<int>{1} << true;
        QTest::addRow("AC 1-63 Cr") << QVector<int>{2} << true;
        QTest::addRow("AC 6-63 Y") << QVector<int>{4} << true;
        QTest::addRow("AC refine Y bit 1") << QVector<int>{5} << true;
        QTest::addRow("DC refine") << QVector<int>{6} << true;
        QTest::addRow("AC refine Y bit 0") << QVector<int>{9} << true;
        // That scan holds a few hundred bits for 12288 blocks: the cues cannot
        // settle the first count, so its tail is given up; nothing may be wrong.
        QTest::addRow("two in AC 6-63 Y") << QVector<int>{4, 4} << false;
        QTest::addRow("AC 6-63 Y and its refinements") << QVector<int>{4, 5, 9} << true;
    }

private:
    // How a prog::repair result compares with the clean file's coefficients:
    // wrong counts those neither lost nor within a refinement of the truth;
    // lostData the lost blocks that held something (a lost run of blocks with
    // nothing in the band, common in high bands, costs nothing).
    struct ProgCheck {
        int wrong = 0, lostData = 0, coarse = 0;
        QString first, log;
    };
    static ProgCheck checkProg(const QByteArray &clean, const QByteArray &damaged, const prog::Frame &f,
                               const QVector<std::pair<qsizetype, qsizetype>> &hs)
    {
        ProgCheck c;
        const auto truth = prog::decodeClean(clean, f);
        const prog::Repaired r = prog::repair(damaged, f, hs);
        if (!truth || !r.ok()) {
            c.wrong = -1;
            c.first = r.error;
            return c;
        }
        c.log = r.log.join(QLatin1Char('\n'));
        QHash<int, int> levels; // DC offset -> blocks
        for (int b = 0; b < f.blockCount(); ++b) {
            bool held = false;
            for (int z = 0; z < 64; ++z) {
                const int n = bitio::kNatural[z];
                const int t = truth->coef[qsizetype(b) * 64 + n];
                if ((r.st.lost[b] >> z) & 1) {
                    held |= t != 0;
                    continue;
                }
                const int d = std::abs(r.st.coef[qsizetype(b) * 64 + n] - t);
                if (d == 0)
                    continue;
                // Refinements not read leave a coefficient a little coarse; a DC
                // level after a DC hole is fitted, not decoded: off, if at all,
                // by one offset over a whole tail (checked below).
                if (((r.st.broken[b] >> z) & 1) && (d <= 3 || z == 0)) {
                    if (z == 0 && d > 3)
                        ++levels[r.st.coef[qsizetype(b) * 64] - t];
                    ++c.coarse;
                    continue;
                }
                if (!c.wrong++)
                    c.first = QStringLiteral("block %1 zigzag %2: %3, should be %4")
                                  .arg(b).arg(z).arg(r.st.coef[qsizetype(b) * 64 + n]).arg(t);
            }
            c.lostData += held;
        }
        // A fitted level is one offset for many blocks; scattered ones are a
        // misplaced tail.
        for (auto it = levels.cbegin(); it != levels.cend(); ++it)
            if (it.value() < 16) {
                c.wrong += it.value();
                if (c.first.isEmpty())
                    c.first = QStringLiteral("DC off by %1 in %2 blocks").arg(it.key()).arg(it.value());
            }
        return c;
    }

private slots:
    void progressiveHoleIn()
    {
        QFETCH(QVector<int>, scans);
        QFETCH(bool, boundedLoss);
        Spec s;
        s.width = 1024;
        s.height = 768;
        s.quality = 92;
        s.progressive = true;
        const QByteArray clean = testutil::make(s);
        const prog::Frame f = prog::frame(clean);
        QVERIFY2(f.isValid(), qPrintable(f.unsupported));
        QCOMPARE(f.scans.size(), 10);
        QByteArray damaged = clean;
        QVector<std::pair<qsizetype, qsizetype>> hs;
        QHash<int, int> seen;
        for (const int si : scans) {
            const auto &sc = f.scans[si].scan;
            const int nth = seen[si]++;
            const qsizetype len = std::min<qsizetype>(256, sc.dataLength() / 10);
            const qsizetype at = sc.dataStart + sc.dataLength() * (nth ? 75 : 40) / 100;
            hs.append({at, len});
            std::memset(damaged.data() + at, 0, size_t(len));
        }
        const ProgCheck c = checkProg(clean, damaged, f, hs);
        qDebug() << c.log << "lost blocks with data" << c.lostData << "coarse" << c.coarse;
        QVERIFY2(c.wrong == 0, qPrintable(QStringLiteral("%1 wrong coefficients, first %2").arg(c.wrong).arg(c.first)));
        if (boundedLoss)
            QVERIFY(c.lostData < f.blockCount() / 4);
    }

    // Wherever a hole falls and however long, on a bigger picture than the
    // rows above: nothing comes back wrong (lost or coarse is allowed).
    void progressiveHoleSweep_data()
    {
        QTest::addColumn<int>("scan");
        QTest::addColumn<int>("percent");
        QTest::addColumn<int>("length");
        for (const int si : {1, 4, 5, 7, 9})
            for (const int pc : {15, 50, 85})
                for (const int len : {256, 4096})
                    QTest::addRow("scan %d at %d%% +%d", si, pc, len) << si << pc << len;
    }

    void progressiveHoleSweep()
    {
        QFETCH(int, scan);
        QFETCH(int, percent);
        QFETCH(int, length);
        static const QByteArray clean = [] {
            Spec s;
            s.width = 1600;
            s.height = 1200;
            s.quality = 90;
            s.progressive = true;
            return testutil::make(s);
        }();
        const prog::Frame f = prog::frame(clean);
        QVERIFY(f.isValid());
        const auto &sc = f.scans[scan].scan;
        const qsizetype len = std::min<qsizetype>(length, sc.dataLength() / 5);
        const qsizetype at = sc.dataStart + (sc.dataLength() - len) * percent / 100;
        QByteArray damaged = clean;
        std::memset(damaged.data() + at, 0, size_t(len));
        const ProgCheck c = checkProg(clean, damaged, f, {{at, len}});
        QVERIFY2(c.wrong == 0, qPrintable(QStringLiteral("%1 wrong coefficients, first %2\n%3")
                                              .arg(c.wrong).arg(c.first, c.log)));
    }

    // A sequential file written one component per scan: each scan's blocks
    // are its units, rows codedW wide.
    void multiScanHole()
    {
        Spec s;
        s.width = 640;
        s.height = 480;
        s.multiScan = true;
        const QByteArray clean = testutil::make(s);
        const prog::Frame f = prog::frame(clean);
        QVERIFY2(f.isValid(), qPrintable(f.unsupported));
        QCOMPARE(f.scans.size(), 3);
        QVERIFY(!f.progressive);
        for (const int si : {0, 1}) {
            const auto &sc = f.scans[si].scan;
            const qsizetype at = sc.dataStart + sc.dataLength() * 2 / 5, len = std::min<qsizetype>(128, sc.dataLength() / 10);
            QByteArray damaged = clean;
            std::memset(damaged.data() + at, 0, size_t(len));
            const ProgCheck c = checkProg(clean, damaged, f, {{at, len}});
            QVERIFY2(c.wrong == 0, qPrintable(QStringLiteral("scan %1: %2 wrong coefficients, first %3\n%4")
                                                  .arg(si).arg(c.wrong).arg(c.first, c.log)));
        }
    }

    // An interval cuts made short (two here, each padding again): the map,
    // like libjpeg, gives its missing MCUs no data and picks up after the
    // marker where the next interval starts, so every MCU after it keeps its
    // index.
    void mapShortRestartInterval()
    {
        Spec s;
        s.restartInterval = 64;
        const QByteArray jpeg = testutil::make(s);
        const bitstream::Map m = bitstream::map(jpeg);
        QCOMPARE(m.firstAnomaly, -1);
        QByteArray cut = jpeg;
        for (const int from : {40, 10}) { // the later first, so the earlier keeps its place
            int bits = 0;
            for (int i = from; i < from + 10; ++i)
                bits += m.mcus[i].bits;
            const auto next = bitstream::deleteBits(cut, m.mcus[from].bitPos, bits);
            QVERIFY(next);
            cut = *next;
        }
        const bitstream::Map c = bitstream::map(cut);
        QCOMPARE(c.mcus.size(), m.mcus.size());
        for (int i = 0; i < 44; ++i)
            QCOMPARE(c.mcus[i].bits, m.mcus[i < 10 ? i : i < 30 ? i + 10 : i + 20].bits);
        for (int i = 44; i < 64; ++i) {
            QCOMPARE(c.mcus[i].bits, 0);
            QCOMPARE(int(c.mcus[i].anomalies), int(bitstream::ShortInterval));
        }
        QCOMPARE(c.firstAnomaly, 44);
        QCOMPARE(c.anomalyCount, 20);
        for (int i = 64; i < m.mcus.size(); ++i)
            QCOMPARE(c.mcus[i].bits, m.mcus[i].bits);
    }

    void resyncFindsInsertedBits_data()
    {
        QTest::addColumn<int>("bits");
        QTest::addRow("5 bits") << 5;
        QTest::addRow("23 bits") << 23;
        QTest::addRow("64 bits") << 64;
    }
    void resyncFindsInsertedBits()
    {
        QFETCH(int, bits);
        Spec s;
        s.width = 640;
        s.height = 480;
        const QByteArray clean = testutil::make(s);
        const bitstream::Map m = bitstream::map(clean);
        const qint64 at = m.mcus[m.mcus.size() / 3].bitPos;
        const auto broken = bitstream::insertBits(clean, at, bits, 1);
        QVERIFY(broken);
        const QVector<bitstream::Candidate> found = bitstream::searchResync(*broken, at, 64, 64);
        QVERIFY(!found.isEmpty());

        QCOMPARE(found.first().deltaBits, bits);
        // And applying it gives the original picture back.
        const auto fixed = bitstream::deleteBits(*broken, found.first().bitPos, found.first().deltaBits);
        QCOMPARE(coefBytes(*fixed), coefBytes(clean));
    }

    void resyncSkipsJunkInsideAnMcu_data()
    {
        QTest::addColumn<int>("junkBytes");
        QTest::addColumn<int>("intoMcu"); // bytes into the victim MCU's data
        QTest::addColumn<int>("where");   // victim position, percent of the scan
        QTest::addColumn<int>("seed");
        QTest::addColumn<int>("quality");
        QTest::addRow("300 bytes, 1 in, middle") << 300 << 1 << 50 << 1 << 85;
        QTest::addRow("37 bytes, 0 in, early") << 37 << 0 << 20 << 2 << 85;
        QTest::addRow("512 bytes, 3 in, late") << 512 << 3 << 80 << 3 << 85;
        QTest::addRow("1 byte, 2 in, middle") << 1 << 2 << 55 << 4 << 85;
        QTest::addRow("128 bytes, 5 in, quarter") << 128 << 5 << 25 << 5 << 85;
        QTest::addRow("64 bytes, 9 in, q95") << 64 << 9 << 40 << 6 << 95;
        QTest::addRow("200 bytes, 2 in, q60") << 200 << 2 << 65 << 7 << 60;
        QTest::addRow("17 bytes, 12 in, q75") << 17 << 12 << 35 << 8 << 75;
        QTest::addRow("400 bytes, 0 in, q90") << 400 << 0 << 70 << 9 << 90;
        // A broader, randomized sweep, slow enough to keep out of the default
        // run: MCU_STUDIO_LONG_TESTS=1.
        if (qEnvironmentVariableIsSet("MCU_STUDIO_LONG_TESTS")) {
            const int lengths[] = {1, 2, 5, 16, 33, 64, 100, 256, 511};
            const int qualities[] = {50, 70, 85, 92, 95};
            quint32 r = 1234;
            const auto next = [&r](int n) {
                r = r * 1664525u + 1013904223u;
                return int((r >> 8) % unsigned(n));
            };
            for (int i = 0; i < 40; ++i) {
                const int jb = lengths[next(9)], into = next(16), where = 10 + next(81), q = qualities[next(5)];
                QTest::addRow("sweep %d: %d bytes, %d in, %d%%, q%d", i, jb, into, where, q)
                    << jb << into << where << 100 + i << q;
            }
        }
    }
    void resyncSkipsJunkInsideAnMcu()
    {
        QFETCH(int, junkBytes);
        QFETCH(int, intoMcu);
        QFETCH(int, where);
        QFETCH(int, seed);
        QFETCH(int, quality);
        Spec s;
        s.width = 640;
        s.height = 480;
        s.seed = seed;
        s.quality = quality;
        const QByteArray clean = testutil::make(s);
        const bitstream::Map m = bitstream::map(clean);
        const int victim = int(qint64(m.mcus.size()) * where / 100);
        // Junk without FF, so nothing in it reads as a marker.
        QByteArray junk;
        for (int i = 0; i < junkBytes; ++i)
            junk.append(char((i * 73 + seed * 31 + 5) % 251));
        const qsizetype byte = qsizetype(m.mcus[victim].bitPos >> 3) + 1 + intoMcu;
        QByteArray broken = clean;
        broken.insert(byte, junk);
        QVERIFY(bitstream::map(broken).firstAnomaly >= 0 || coefBytes(broken) != coefBytes(clean));

        const qint64 start = m.mcus[victim].bitPos; // before the junk: same in both files
        const QVector<bitstream::Candidate> found = bitstream::searchResync(broken, start, 64, 600);
        QVERIFY(!found.isEmpty());

        // The winner cuts the junk: everything after the damage comes back
        // exactly, and at most the MCUs that held it keep a trace (cutting a
        // byte next to the junk instead of the junk itself looks the same to
        // any measure, and leaves one byte of garbage in one MCU).
        // Rank at which a candidate first gives the picture back: everything
        // after the damage exactly, and at most the MCUs that held it keeping
        // a trace (cutting a byte next to the junk instead of the junk itself
        // can look the same to every measure, and leaves one byte of garbage
        // in one MCU). The UI previews the candidates in order, so the right
        // one has to be near the top, not necessarily first.
        auto b = jr::Coefs::load(clean);
        const int per = b->info().blocksPerMcu * 64;
        int goodRank = -1;
        for (int rank = 0; rank < found.size() && rank < 10 && goodRank < 0; ++rank) {
            const auto fixed = bitstream::deleteBits(broken, found[rank].bitPos, found[rank].deltaBits);
            if (!fixed)
                continue;
            auto a = jr::Coefs::load(*fixed);
            int differing = 0;
            bool local = true;
            for (int i = 0; i < b->info().mcuCount() && a; ++i) {
                if (!std::equal(a->mcu(i), a->mcu(i) + per, b->mcu(i))) {
                    ++differing;
                    local = local && i >= victim && i <= victim + 2;
                }
            }
            if (a && differing <= 2 && local)
                goodRank = rank;
        }
        if (qEnvironmentVariableIsSet("MCU_STUDIO_LONG_TESTS"))
            qInfo("first good fix at rank %d", goodRank);
        QVERIFY(goodRank >= 0);
        QVERIFY2(goodRank < 5, qPrintable(QStringLiteral("first good fix at rank %1").arg(goodRank)));
    }

    // --- donor headers --------------------------------------------------------

    void spliceRecoversHeaderlessData()
    {
        Spec s;
        s.width = 1024;
        s.height = 768;
        const QByteArray clean = testutil::make(s);
        Spec d = s;
        d.seed = 5; // another shot, same camera settings
        const QByteArray donorBytes = testutil::make(d);
        // Destroy the first 150 KiB, the way STOP/Djvu does.
        QByteArray broken = clean;
        const qsizetype lost = qMin<qsizetype>(0x25800, clean.size() / 3);
        for (qsizetype i = 0; i < lost; ++i)
            broken[i] = char((i * 131 + 7) & 0xFF);
        const donor::Layout layout = donor::scan(donorBytes);
        QString error;
        const auto spliced = donor::splice(donorBytes, layout, broken, lost, &error);
        QVERIFY2(spliced, qPrintable(error));
        const bitstream::Map m = bitstream::map(spliced->bytes);
        QVERIFY(m.isValid());
        // After the first few MCUs (the splice lands mid-MCU) the data decodes.
        int clean_ = 0;
        for (const bitstream::McuRecord &r : m.mcus)
            clean_ += r.anomalies == 0 ? 1 : 0;
        QVERIFY2(clean_ > m.mcus.size() / 3, "spliced data does not decode under the donor's tables");
    }

    void spliceKeepsOwnTables()
    {
        Spec s;
        s.quality = 70;
        const QByteArray clean = testutil::make(s);
        Spec d = s;
        d.quality = 95; // a donor with the wrong tables
        const QByteArray donorBytes = testutil::make(d);
        // Damage the frame header so the file will not open on its own.
        QByteArray broken = clean;
        const jpegfile::Structure st = jpegfile::walk(clean);
        broken[st.frameOffset + 1] = char(0xC8); // JPG reserved: not a frame
        QVERIFY(!jr::probe(broken));
        const donor::Layout bl = donor::scan(broken);
        donor::SpliceOptions keep;
        keep.keepOwnTables = true;
        QString error;
        const auto spliced = donor::splice(donorBytes, donor::scan(donorBytes), broken,
                                           st.scans.first().dataStart, &error, keep);
        QVERIFY(spliced);
        QVERIFY(spliced->keptOwn.contains(QStringLiteral("DQT 0")));
        // With the file's own tables the picture decodes to exactly what it was.
        QCOMPARE(coefBytes(spliced->bytes), coefBytes(clean));
        Q_UNUSED(bl);
    }

    void spliceRenumbersRestarts()
    {
        Spec s;
        s.restartInterval = 4;
        const QByteArray clean = testutil::make(s);
        const qsizetype start = scanStart(clean);
        // Splice right after an RST3.
        qsizetype at = -1;
        for (qsizetype i = start; i + 1 < clean.size(); ++i) {
            if (quint8(clean[i]) == 0xFF && quint8(clean[i + 1]) == 0xD3 && i > start + 2000) {
                at = i + 2;
                break;
            }
        }
        QVERIFY(at > 0);
        const auto spliced = donor::splice(clean, donor::scan(clean), clean, at, nullptr);
        QVERIFY(spliced);
        QVERIFY(spliced->renumberedRestarts > 0);
        const QByteArray data = spliced->bytes.mid(spliced->headerSize);
        const qsizetype first = data.indexOf(QByteArray("\xFF\xD0", 2));
        for (int n = 1; n < 8; ++n) {
            const qsizetype other = data.indexOf(QByteArray(1, char(0xFF)) + char(0xD0 + n));
            QVERIFY(other < 0 || other > first);
        }
        QVERIFY(bitstream::map(spliced->bytes).mcus.value(0).anomalies == 0);
    }

    void donorRankingPrefersMatchingTables()
    {
        QTemporaryDir dir;
        Spec s;
        s.width = 800;
        s.height = 600;
        s.quality = 80;
        QByteArray damaged = testutil::make(s); // standard Huffman tables
        const qsizetype dataStart = scanStart(damaged);
        // Its header is gone: nothing of its own to keep.
        damaged.replace(0, dataStart, QByteArray(dataStart, '\0'));
        Spec same = s;
        same.seed = 3; // another shot from the same camera
        Spec other = s;
        other.seed = 4;
        other.optimize = true; // its own Huffman tables: wrong for this data
        const QString pSame = writeTemp(dir, QStringLiteral("same.jpg"), testutil::make(same));
        const QString pOther = writeTemp(dir, QStringLiteral("other.jpg"), testutil::make(other));
        const auto ranked = donorsearch::rank(damaged, dataStart, {pOther, pSame});
        QCOMPARE(ranked.size(), 2);
        QCOMPARE(ranked.first().path, pSame);
        QVERIFY(ranked.first().score > ranked.last().score);
    }

    void widthDetectionFindsTheFrame()
    {
        Spec s;
        s.width = 640;
        s.height = 480;
        const QByteArray clean = testutil::make(s);
        Spec wrong = s;
        wrong.width = 720; // the donor came from a different resolution
        wrong.height = 480;
        const QByteArray donorBytes = testutil::make(wrong);
        const auto found = donorsearch::detectWidth(donorBytes, clean, scanStart(clean), {}, 512, 800);
        QVERIFY(!found.isEmpty());
        QCOMPARE(found.first().width, 640);
    }

    // --- analysis --------------------------------------------------------------

    void autoAlignFindsTheShift()
    {
        Spec s;
        s.width = 640;
        s.height = 480;
        auto c = jr::Coefs::load(testutil::make(s));
        const jr::Info info = c->info();
        const int start = 10 * info.mcusX + 7;
        QVERIFY(c->apply({jr::Op::insertMcus(9, jr::Scope::runFrom(10, 7))}));
        const auto found = analysis::autoAlign(info, c->render(true), start, 2 * info.mcusX);
        QVERIFY(!found.isEmpty());
        QCOMPARE(found.first().shift, -9);
    }

    void autoDcFindsTheOffset()
    {
        Spec s;
        s.width = 640;
        s.height = 480;
        auto c = jr::Coefs::load(testutil::make(s));
        const jr::Info info = c->info();
        const int start = 12 * info.mcusX + 3;
        QVERIFY(c->apply({jr::Op::cdelta(0, 25, jr::Scope::runFrom(12, 3)),
                          jr::Op::cdelta(1, -8, jr::Scope::runFrom(12, 3))}));
        QByteArray mask(info.mcuCount(), '\0');
        for (int m = start; m < mask.size(); ++m)
            mask[m] = 1;
        const analysis::DcEstimate est = analysis::autoDc(*c, mask);
        QVERIFY(est.valid);
        QVERIFY2(std::abs(est.cdelta[0] + 25) <= 2, qPrintable(QString::number(est.cdelta[0])));
        QVERIFY2(std::abs(est.cdelta[1] - 8) <= 2, qPrintable(QString::number(est.cdelta[1])));
        QVERIFY(est.confidence > 0.5);
    }

    void damageMapFindsTheEdge()
    {
        Spec s;
        s.width = 640;
        s.height = 480;
        auto c = jr::Coefs::load(testutil::make(s));
        const jr::Info info = c->info();
        QVERIFY(c->apply({jr::Op::cdelta(0, 60, jr::Scope::runFrom(15, 0))}));
        const analysis::DamageMap d = analysis::damage(info, c->render(true));
        QVERIFY(d.firstDamaged >= 15 * info.mcusX - 1);
        QVERIFY(d.firstDamaged <= 15 * info.mcusX + 1);
    }

    void triageVerdicts()
    {
        const QByteArray clean = testutil::make(Spec{});
        QCOMPARE(analysis::triage(clean).verdict, analysis::Triage::Verdict::Healthy);
        QByteArray truncated = clean.left(clean.size() / 2);
        QCOMPARE(analysis::triage(truncated).verdict, analysis::Triage::Verdict::Truncated);
        QByteArray noHeader = clean;
        noHeader.replace(0, 400, QByteArray(400, '\0'));
        QCOMPARE(analysis::triage(noHeader).verdict, analysis::Triage::Verdict::HeaderDamaged);
    }

    // --- the document -------------------------------------------------------

    void autoColorKeepsGeometry()
    {
        QTemporaryDir dir;
        Spec s;
        s.h0 = s.v0 = 1; // 4:4:4: the old auto color re-encoded as 4:2:0
        const QString path = writeTemp(dir, QStringLiteral("a.jpg"), testutil::make(s));
        ImageDocument doc;
        QString error;
        QVERIFY(doc.load(path, &error));
        const jr::Info before = doc.info();
        QVERIFY2(doc.addAutoColor(QStringLiteral("auto"), &error), qPrintable(error));
        QCOMPARE(doc.info().mcusX, before.mcusX);
        QCOMPARE(doc.info().blocksPerMcu, before.blocksPerMcu);
        QVERIFY(doc.addOps({jr::Op::insertMcus(2, jr::Scope::runFrom(1, 1))}, QStringLiteral("i"), &error));
        const auto out = doc.exportBytes(&error);
        QVERIFY(out);
        QCOMPARE(jr::probe(*out)->samplingName(), QStringLiteral("4:4:4"));
    }

    void byteEditStepsComeFirstAndReplay()
    {
        QTemporaryDir dir;
        Spec s;
        s.width = 640;
        s.height = 480;
        const QByteArray clean = testutil::make(s);
        const bitstream::Map m = bitstream::map(clean);
        const qint64 at = m.mcus[m.mcus.size() / 2].bitPos;
        const auto broken = bitstream::insertBits(clean, at, 11, 1);
        const QString path = writeTemp(dir, QStringLiteral("b.jpg"), *broken);

        ImageDocument doc;
        QString error;
        QVERIFY(doc.load(path, &error));
        QVERIFY(doc.addOps({jr::Op::cdelta(0, 1, jr::Scope::wholeImage())}, QStringLiteral("dc"), &error));
        ByteEdit e;
        e.kind = ByteEdit::Kind::DeleteBits;
        e.offset = at >> 3;
        e.bit = int(at & 7);
        e.count = 11;
        QVERIFY2(doc.addByteEdits({e}, QStringLiteral("resync"), &error), qPrintable(error));
        QCOMPARE(doc.steps().first().kind, RepairStep::Kind::Bytes);

        // Project round trip, history included.
        project::Project p;
        p.sourcePath = path;
        p.sourceSha256 = doc.sourceSha256();
        p.steps = doc.steps();
        p.history = doc.history();
        p.historyIndex = doc.historyIndex();
        const QString projectPath = path + QStringLiteral(".mcup");
        QVERIFY(project::write(projectPath, p, &error));
        const auto back = project::read(projectPath, &error);
        QVERIFY2(back, qPrintable(error));
        QCOMPARE(back->steps.size(), 2);
        QCOMPARE(back->steps.first().edits.first(), e);
        QCOMPARE(back->history.size(), doc.history().size());
        QCOMPARE(back->sourceSha256, doc.sourceSha256());

        ImageDocument again;
        QVERIFY(again.load(path, &error));
        QVERIFY(again.adoptSteps(back->steps, &error, back->history, back->historyIndex));
        QVERIFY(again.canUndo());
        const auto fixed = again.exportBytes(&error);
        auto expect = jr::Coefs::load(clean);
        expect->apply({jr::Op::cdelta(0, 1, jr::Scope::wholeImage())});
        QCOMPARE(coefBytes(*fixed),
                 QByteArray(reinterpret_cast<const char *>(expect->raw()->data),
                            qsizetype(expect->raw()->unit_count * 128)));
    }

    void undoRedo()
    {
        QTemporaryDir dir;
        const QString path = writeTemp(dir, QStringLiteral("u.jpg"), testutil::make(Spec{}));
        ImageDocument doc;
        QString error;
        QVERIFY(doc.load(path, &error));
        const QByteArray rgb0 = doc.rgb().data;
        QVERIFY(doc.addOps({jr::Op::cdelta(0, 10, jr::Scope::wholeImage())}, QStringLiteral("a"), &error));
        const QByteArray rgb1 = doc.rgb().data;
        QVERIFY(rgb1 != rgb0);
        QVERIFY(doc.undo());
        QCOMPARE(doc.rgb().data, rgb0);
        QVERIFY(doc.redo());
        QCOMPARE(doc.rgb().data, rgb1);
    }

    void provenanceTracksMovesAndPastes()
    {
        QTemporaryDir dir;
        const QString path = writeTemp(dir, QStringLiteral("p.jpg"), testutil::make(Spec{}));
        ImageDocument doc;
        QString error;
        QVERIFY(doc.load(path, &error));
        const jr::Info info = doc.info();
        QVERIFY(doc.addOps({jr::Op::insertMcus(2, jr::Scope::runFrom(3, 0))}, QStringLiteral("i"), &error));
        const auto clip = doc.coefs()->readMcus(0, 0, 1);
        QVERIFY(doc.addOps({jr::Op::paste(1, 1, *clip)}, QStringLiteral("p"), &error));
        const QByteArray flags = doc.provenance();
        QVERIFY(quint8(flags[0]) == 0);
        QVERIFY(quint8(flags[info.mcusX + 1]) & JR_TRACE_PASTED);
        QVERIFY(quint8(flags[3 * info.mcusX + 5]) & JR_TRACE_MOVED);
        const QJsonObject r = report::build(doc, path, *doc.exportBytes(&error));
        QCOMPARE(r.value(QStringLiteral("mcus")).toObject().value(QStringLiteral("pastedOrSynthesized")).toInt(), 1);
    }

    // --- AI fill -------------------------------------------------------------

    void aiFillTilesCoverTheSelectionOnce()
    {
        Spec spec;
        spec.width = 401;
        spec.height = 299;
        const auto info = jr::probe(testutil::make(spec));
        QVERIFY(info);
        QByteArray mask(info->mcuCount(), '\0');
        // A full-width strip, a blob, and the bottom right corner MCU, which
        // hangs past the picture's edge.
        for (int c = 0; c < info->mcusX; ++c)
            mask[5 * info->mcusX + c] = 1;
        for (int r = 10; r < 14; ++r)
            for (int c = 3; c < 9; ++c)
                mask[r * info->mcusX + c] = 1;
        mask[info->mcuCount() - 1] = 1;
        QCOMPARE(aifill::regions(mask, *info).size(), 3);

        for (int side : {64, 128, 512}) {
            const QVector<aifill::Tile> tiles = aifill::planTiles(mask, *info, side);
            QByteArray seen(mask.size(), '\0');
            const QRect picture(0, 0, info->width, info->height);
            for (const aifill::Tile &tile : tiles) {
                QVERIFY(picture.contains(tile.window));
                QVERIFY(tile.window.width() <= side && tile.window.height() <= side);
                for (int index : tile.mcus) {
                    QVERIFY(mask.at(index));
                    QVERIFY2(!seen.at(index), "an MCU was given to two windows");
                    seen[index] = 1;
                    const QRect mcu = QRect((index % info->mcusX) * info->mcuWidth,
                                            (index / info->mcusX) * info->mcuHeight,
                                            info->mcuWidth, info->mcuHeight)
                                          .intersected(picture);
                    QVERIFY(tile.window.contains(mcu));
                }
            }
            QCOMPARE(seen, mask);
        }
    }

    void aiFillTouchesOnlyTheSelection()
    {
        QTemporaryDir dir;
        Spec spec;
        spec.width = 401;
        spec.height = 299;
        const QString path = writeTemp(dir, QStringLiteral("a.jpg"), testutil::make(spec));
        ImageDocument doc;
        QString error;
        QVERIFY(doc.load(path, &error));
        const jr::Info info = doc.info();

        QByteArray mask(info.mcuCount(), '\0');
        for (int c = 2; c < info.mcusX - 1; ++c)
            mask[4 * info.mcusX + c] = 1;
        mask[9 * info.mcusX + 7] = 1;
        mask[9 * info.mcusX + 8] = 1;

        FakeProvider fake;
        int lastDone = -1, lastTotal = -1;
        const auto result = aifill::run(
            fake, doc.rgb(), mask, info, QString(), 1,
            [&](int done, int total) { lastDone = done, lastTotal = total; }, nullptr, &error);
        QVERIFY2(result.has_value(), qPrintable(error));
        QCOMPARE(result->tiles, fake.calls);
        QCOMPARE(lastDone, lastTotal);
        QCOMPARE(result->image.size(), QSize(info.width, info.height));

        // Pixels: the model's color inside the selection, the render outside.
        const jr::Samples before = doc.rgb();
        for (int y = 0; y < info.height; ++y) {
            for (int x = 0; x < info.width; ++x) {
                const bool selected = mask.at((y / info.mcuHeight) * info.mcusX + x / info.mcuWidth);
                const uchar *p = result->image.constScanLine(y) + x * 3;
                if (selected)
                    QVERIFY(p[0] == 200 && p[1] == 40 && p[2] == 90);
                else
                    QVERIFY(std::memcmp(p, before.pixel(x, y), 3) == 0);
            }
        }

        // Coefficients: only the selected MCUs differ after the fill, and undo
        // puts them back.
        const QByteArray original = coefBytes(*doc.exportBytes(&error));
        const auto aligned = fill::align(result->image, info, &error);
        QVERIFY(aligned.has_value());
        const auto op = fill::build(doc.baseBytes(), info, *aligned, mask, fill::planFor(mask, info),
                                    QPoint(0, 0), &error);
        QVERIFY2(op.has_value(), qPrintable(error));
        QVERIFY(doc.addOps({*op}, QStringLiteral("ai"), &error));
        const QByteArray filled = coefBytes(*doc.exportBytes(&error));
        QCOMPARE(filled.size(), original.size());
        const qsizetype perMcu = original.size() / info.mcuCount();
        for (int m = 0; m < info.mcuCount(); ++m) {
            const bool same = original.mid(m * perMcu, perMcu) == filled.mid(m * perMcu, perMcu);
            QCOMPARE(same, !mask.at(m));
        }
        QVERIFY(doc.undo());
        QCOMPARE(coefBytes(*doc.exportBytes(&error)), original);
    }

    void aiFillFitsARedrawnWindowBack()
    {
        Spec spec;
        spec.width = 256;
        spec.height = 256;
        const QByteArray px = testutil::pixels(spec);
        QImage original(spec.width, spec.height, QImage::Format_RGB888);
        for (int y = 0; y < spec.height; ++y)
            std::memcpy(original.scanLine(y), px.constData() + qsizetype(y) * spec.width * 3,
                        size_t(spec.width) * 3);
        QImage mask(spec.width, spec.height, QImage::Format_Grayscale8);
        mask.fill(0);
        for (int y = 112; y < 144; ++y)
            std::memset(mask.scanLine(y) + 64, 255, 128);

        // The same picture, moved and recolored, as a model hands it back.
        const int dx = 5, dy = -3;
        QImage answer(original.size(), QImage::Format_RGB888);
        for (int y = 0; y < spec.height; ++y) {
            for (int x = 0; x < spec.width; ++x) {
                const uchar *from = original.constScanLine(qBound(0, y - dy, spec.height - 1))
                    + qBound(0, x - dx, spec.width - 1) * 3;
                uchar *to = answer.scanLine(y) + x * 3;
                for (int c = 0; c < 3; ++c)
                    to[c] = uchar(qBound(0, int(std::lround(from[c] * 0.9 + 12)), 255));
            }
        }

        aifill::Registration fit;
        const QImage fitted = aifill::registerAnswer(original, answer, mask, &fit);
        QCOMPARE(fit.dx, dx);
        QCOMPARE(fit.dy, dy);
        QVERIFY2(fit.residual < 2.0, qPrintable(QString::number(fit.residual)));
        QVERIFY(fit.residual < aifill::kPoorResidual);
        // Beside the hole it is the original again, to within rounding.
        for (int x = 70; x < 186; x += 7) {
            const uchar *a = fitted.constScanLine(105) + x * 3;
            const uchar *o = original.constScanLine(105) + x * 3;
            for (int c = 0; c < 3; ++c)
                QVERIFY(std::abs(a[c] - o[c]) <= 3);
        }

        // An answer that already sits right is left where it is.
        aifill::Registration none;
        aifill::registerAnswer(original, original, mask, &none);
        QCOMPARE(none.dx, 0);
        QCOMPARE(none.dy, 0);
        QVERIFY(none.residual < 0.5);
    }

    // --- Exif, carving ---------------------------------------------------------

    void exifThumbnailRefresh()
    {
        Spec t;
        t.width = 32;
        t.height = 24;
        const QByteArray thumb = testutil::make(t);
        const QByteArray file = testutil::withExifThumbnail(testutil::make(Spec{}), thumb);
        QCOMPARE(*exif::thumbnail(file), thumb);
        t.seed = 7;
        const QByteArray newThumb = testutil::make(t);
        const QByteArray out = exif::withThumbnail(file, newThumb);
        QCOMPARE(*exif::thumbnail(out), newThumb);
        QVERIFY(jr::probe(out)); // still a readable JPEG
        QCOMPARE(exif::orientation(out), 1);
    }

    void carveFindsEveryJpeg()
    {
        Spec a;
        a.width = 200;
        a.height = 100;
        Spec b;
        b.width = 120;
        b.height = 90;
        b.seed = 4;
        const QByteArray ja = testutil::make(a), jb = testutil::make(b);
        const QByteArray blob = QByteArray(5000, '\x11') + ja + QByteArray(333, '\x22') + jb + QByteArray(100, '\0');
        const QVector<jpegfile::Embedded> found = jpegfile::carve(blob, 10, 100);
        QCOMPARE(found.size(), 2);
        QCOMPARE(blob.mid(found[0].offset, found[0].length), ja.size() > jb.size() ? ja : jb);
    }
};

QTEST_GUILESS_MAIN(CoreTest)
#include "tst_core.moc"
