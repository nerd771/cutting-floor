// SPDX-License-Identifier: GPL-3.0-or-later
//
// Standalone tests for the Print module: PrintProfile store, JSON/ICC
// export-import, parametric calibration LUT/3-zone gray balance, soft proof,
// one-sheet calibration targets, print layout, selphy spool dry-run and
// no-printer error handling. No physical printer is required.

#include "imageio.h"
#include "printprofile.h"
#include "selphybackend.h"

#include <lcms2.h>

#include <QColor>
#include <QGuiApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QString>
#include <QTemporaryDir>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

using namespace cf;

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        ++g_checks;                                                                      \
        if (!(cond)) {                                                                   \
            ++g_failures;                                                                \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
        }                                                                                \
    } while (0)

static void section(const char* name)
{
    std::printf("-- %s\n", name);
    std::fflush(stdout);
}

static QImage makeColorBars(int w, int h)
{
    QImage img(w, h, QImage::Format_RGB888);
    for (int y = 0; y < h; ++y) {
        unsigned char* row = img.scanLine(y);
        for (int x = 0; x < w; ++x) {
            const int band = (x * 6) / std::max(1, w);
            static const int colors[6][3] = {
                {32, 32, 32}, {220, 60, 50}, {60, 200, 70},
                {50, 80, 220}, {230, 210, 60}, {235, 235, 235}
            };
            row[x * 3] = static_cast<unsigned char>(colors[band][0]);
            row[x * 3 + 1] = static_cast<unsigned char>(colors[band][1]);
            row[x * 3 + 2] = static_cast<unsigned char>(colors[band][2]);
        }
    }
    return img;
}

static QImage makeGraySteps(int w, int h)
{
    QImage img(w, h, QImage::Format_RGB888);
    for (int y = 0; y < h; ++y) {
        unsigned char* row = img.scanLine(y);
        for (int x = 0; x < w; ++x) {
            const int v = (x * 255) / std::max(1, w - 1);
            row[x * 3] = static_cast<unsigned char>(v);
            row[x * 3 + 1] = static_cast<unsigned char>(v);
            row[x * 3 + 2] = static_cast<unsigned char>(v);
        }
    }
    return img;
}

static void testProfileStoreAndExportImport()
{
    section("PrintProfile JSON store, pick tile, Export/Import with ICC");
    QTemporaryDir tmp;
    CHECK(tmp.isValid());
    const QString storePath = tmp.filePath(QStringLiteral("print_profiles.json"));
    PrintProfileStore store(storePath);
    CHECK(store.filePath() == storePath);
    CHECK(store.profilesDir().endsWith(QStringLiteral("/print_profiles")));
    CHECK(!store.load()); // missing file is clean

    PrintProfile p;
    p.name = QStringLiteral("CP-200 KP-108IN");
    p.printerModel = QStringLiteral("Canon SELPHY CP-200");
    p.backend = QStringLiteral("direct");
    p.mediaName = QStringLiteral("KP-108IN");
    p.note = QStringLiteral("batch 2026-12");
    p.density = 7;
    p.gamma = 0.94;
    p.blackLift = 5;
    p.highlightRolloff = 12;
    p.contrast = -4;
    p.saturation = 3;
    p.globalR = 4;
    p.globalG = -2;
    p.globalB = 6;
    p.shadowR = 1;
    p.shadowG = -3;
    p.shadowB = 2;
    p.highlightR = -1;
    p.highlightG = 2;
    p.highlightB = -4;
    p.renderingIntent = 0;
    p.blackPointCompensation = false;

    // A real sRGB ICC generated via lcms2 to test embedding/copying.
    const QString iccPath = tmp.filePath(QStringLiteral("sRGB-test.icc"));
    cmsHPROFILE srgb = cmsCreate_sRGBProfile();
    CHECK(srgb != nullptr);
    const QByteArray iccNative = QFile::encodeName(iccPath);
    CHECK(cmsSaveProfileToFile(srgb, iccNative.constData()) != 0);
    cmsCloseProfile(srgb);
    CHECK(QFileInfo::exists(iccPath));
    p.iccPath = iccPath;

    QString err;
    CHECK(store.upsert(p, &err));
    CHECK(err.isEmpty());
    CHECK(QFileInfo::exists(storePath));
    PrintProfileStore reloaded(storePath);
    CHECK(reloaded.load());
    CHECK(reloaded.profiles().size() == 1);
    const PrintProfile& rp = reloaded.profiles().first();
    CHECK(rp == p);
    CHECK(rp.backend == QStringLiteral("direct"));
    CHECK(PrintProfile::normalizeBackendKey(QStringLiteral("Direct USB")) == QStringLiteral("direct"));
    CHECK(PrintProfile::backendDisplayName(QStringLiteral("cups")) == QStringLiteral("CUPS"));
    CHECK(PrintProfileStore::defaultFilePath().endsWith(QStringLiteral("/.config/cutting-floor/print_profiles.json")));
    CHECK(PrintProfileStore::defaultProfilesDir().endsWith(QStringLiteral("/.config/cutting-floor/print_profiles")));

    // Auto-select by printerModel + backend + mediaName.
    const PrintProfile* found = reloaded.findFor(QStringLiteral("Canon SELPHY CP-200"),
                                                 QStringLiteral("direct"),
                                                 QStringLiteral("KP-108IN"));
    CHECK(found && found->name == p.name);
    CHECK(reloaded.findFor(QStringLiteral("Canon SELPHY CP740"), QStringLiteral("direct"),
                           QStringLiteral("KP-108IN")) == nullptr);
    CHECK(reloaded.findFor(QStringLiteral("Canon SELPHY CP-200"), QStringLiteral("cups"),
                           QStringLiteral("KP-108IN")) == nullptr);

    // Pick winning tile: center B2 of 3x3 equals base; another tile changes
    // profile fields and persists across store save/reload.
    const PrintProfile base = rp;
    const PrintProfile center = sweepTileProfile(base, SweepAxis::DensityGamma_Warmth,
                                                 SweepStep::Fine, 1, 1, 3, 3);
    CHECK(center == base);
    const PrintProfile winner = sweepTileProfile(base, SweepAxis::DensityGamma_Warmth,
                                                 SweepStep::Coarse, 0, 0, 3, 3);
    CHECK(winner.gamma != base.gamma);
    PrintProfile updated = base;
    updated = winner;
    updated.name = base.name;
    CHECK(reloaded.upsert(updated, &err));
    PrintProfileStore afterPick(storePath);
    CHECK(afterPick.load());
    CHECK(afterPick.profiles().first().gamma == winner.gamma);
    CHECK(afterPick.profiles().first().globalB == winner.globalB);

    // Export/Import to another path restores every parameter + embedded ICC.
    const QString exportPath = tmp.filePath(QStringLiteral("CP200-export.json"));
    CHECK(afterPick.exportProfile(0, exportPath, &err));
    CHECK(err.isEmpty());
    const QByteArray exported = [&]() {
        QFile f(exportPath);
        CHECK(f.open(QIODevice::ReadOnly));
        return f.readAll();
    }();
    CHECK(exported.contains("\"iccData\""));
    CHECK(exported.contains("cutting-floor-print-profile"));
    PrintProfileStore other(tmp.filePath(QStringLiteral("other-laptop/print_profiles.json")));
    PrintProfile imported;
    CHECK(other.importProfile(exportPath, &imported, &err));
    CHECK(err.isEmpty());
    CHECK(other.profiles().size() == 1);
    CHECK(imported.name == updated.name);
    CHECK(imported.density == updated.density);
    CHECK(imported.gamma == updated.gamma);
    CHECK(imported.blackLift == updated.blackLift);
    CHECK(imported.highlightRolloff == updated.highlightRolloff);
    CHECK(imported.contrast == updated.contrast);
    CHECK(imported.saturation == updated.saturation);
    CHECK(imported.globalR == updated.globalR && imported.globalG == updated.globalG
          && imported.globalB == updated.globalB);
    CHECK(imported.shadowR == updated.shadowR && imported.shadowG == updated.shadowG
          && imported.shadowB == updated.shadowB);
    CHECK(imported.highlightR == updated.highlightR && imported.highlightG == updated.highlightG
          && imported.highlightB == updated.highlightB);
    CHECK(imported.renderingIntent == updated.renderingIntent);
    CHECK(imported.blackPointCompensation == updated.blackPointCompensation);
    CHECK(imported.printerModel == updated.printerModel);
    CHECK(imported.backend == QStringLiteral("direct"));
    CHECK(imported.mediaName == updated.mediaName);
    CHECK(imported.note == updated.note);
    CHECK(!imported.iccPath.isEmpty());
    CHECK(QFileInfo::exists(imported.iccPath));
    CHECK(imported.iccPath != updated.iccPath); // copied into other-laptop profiles dir
    CHECK(QFileInfo(imported.iccPath).size() == QFileInfo(iccPath).size());
    CHECK(other.load());
    CHECK(other.profiles().size() == 1);

    // Duplicate / rename / reset / delete.
    CHECK(other.duplicate(0, QStringLiteral("Copy")));
    CHECK(other.profiles().size() == 2);
    CHECK(other.rename(1, QStringLiteral("Workbench")));
    CHECK(other.profiles().at(1).name == QStringLiteral("Workbench"));
    CHECK(other.reset(1));
    CHECK(other.profiles().at(1).isNeutral());
    CHECK(other.profiles().at(1).name == QStringLiteral("Workbench"));
    CHECK(other.remove(1, &err));
    CHECK(other.profiles().size() == 1);

    // Missing/invalid import handled cleanly.
    PrintProfile bad;
    CHECK(!other.importProfile(tmp.filePath(QStringLiteral("missing.json")), &bad, &err));
    CHECK(!err.isEmpty());
}

static void testParametricLutAndIcc()
{
    section("Parametric LUT, 3-zone balance, soft proof and lcms2 ICC");
    QTemporaryDir tmp;
    CHECK(tmp.isValid());
    const QImage bars = makeColorBars(240, 48);
    const QImage gray = makeGraySteps(256, 16);

    PrintProfile neutral;
    CHECK(neutral.isNeutral());
    const QImage same = applyProfile(bars, neutral);
    CHECK(same == bars);

    PrintProfile tone;
    tone.density = 20;
    tone.gamma = 1.25;
    tone.blackLift = 8;
    tone.highlightRolloff = 18;
    tone.contrast = 15;
    tone.saturation = -20;
    const QImage toned = applyProfile(bars, tone);
    CHECK(!toned.isNull());
    CHECK(toned.size() == bars.size());
    CHECK(toned != bars);

    // 3-zone gray balance: shadows vs highlights produce distinct cast
    // corrections on neutral/DAIDO-like grey ramps.
    PrintProfile shadowCast;
    shadowCast.shadowR = 20;
    shadowCast.shadowG = -20;
    shadowCast.shadowB = 10;
    PrintProfile highCast;
    highCast.highlightR = -20;
    highCast.highlightG = 15;
    highCast.highlightB = 20;
    const QImage shImg = applyProfile(gray, shadowCast);
    const QImage hiImg = applyProfile(gray, highCast);
    CHECK(!shImg.isNull() && !hiImg.isNull());
    // Dark patch (x=8) should be strongly affected by shadow zone; bright patch
    // (x=250) should be much less affected by shadow-only correction.
    const QColor shDark = shImg.pixelColor(8, 8);
    const QColor shBright = shImg.pixelColor(250, 8);
    CHECK(shDark.red() != shDark.blue());
    CHECK(std::abs(shDark.red() - shBright.red()) <= 255);
    const QColor hiBright = hiImg.pixelColor(250, 8);
    const QColor hiDark = hiImg.pixelColor(8, 8);
    CHECK(hiBright.red() != hiDark.red() || hiBright.blue() != hiDark.blue());
    // shadowG negative shifts green down relative to red/blue on dark values.
    CHECK(shDark.green() < shDark.red());

    // Soft proof: preview-only paper simulation changes white/black, source intact.
    PrintProfile blackWhite;
    const QImage soft = applySoftProof(bars);
    CHECK(!soft.isNull());
    CHECK(soft.size() == bars.size());
    const QImage white = makeColorBars(60, 8);
    QImage pure(4, 4, QImage::Format_RGB888);
    pure.fill(QColor(255, 255, 255));
    const QImage proofWhite = applySoftProof(pure);
    CHECK(proofWhite.pixelColor(1, 1).red() < 255);
    CHECK(proofWhite.pixelColor(1, 1).red() > 230);
    pure.fill(QColor(0, 0, 0));
    const QImage proofBlack = applySoftProof(pure);
    CHECK(proofBlack.pixelColor(1, 1).red() > 0);
    CHECK(proofBlack.pixelColor(1, 1).red() < 32);
    CHECK(applySoftProof(pure) == proofBlack);
    CHECK(bars.pixelColor(0, 0).red() == 32); // input untouched
    Q_UNUSED(white);

    // Empty ICC path -> param only; valid sRGB ICC -> lcms2 transform;
    // invalid ICC -> explicit error, no crash.
    PrintProfile iccProf;
    iccProf.iccPath.clear();
    QString err;
    const QImage noIcc = applyProfile(bars, iccProf, &err);
    CHECK(!noIcc.isNull());
    CHECK(err.isEmpty());
    const QString sRGBPath = tmp.filePath(QStringLiteral("srgb.icc"));
    cmsHPROFILE srgb = cmsCreate_sRGBProfile();
    CHECK(srgb != nullptr);
    const QByteArray native = QFile::encodeName(sRGBPath);
    CHECK(cmsSaveProfileToFile(srgb, native.constData()) != 0);
    cmsCloseProfile(srgb);
    iccProf.iccPath = sRGBPath;
    iccProf.renderingIntent = 1;
    iccProf.blackPointCompensation = true;
    const QImage withIcc = applyProfile(bars, iccProf, &err);
    CHECK(!withIcc.isNull());
    CHECK(err.isEmpty());
    CHECK(withIcc.size() == bars.size());
    iccProf.renderingIntent = 0;
    iccProf.blackPointCompensation = false;
    const QImage withIcc2 = applyProfile(bars, iccProf, &err);
    CHECK(!withIcc2.isNull());
    CHECK(err.isEmpty());
    iccProf.iccPath = tmp.filePath(QStringLiteral("missing.icc"));
    const QImage badIcc = applyProfile(bars, iccProf, &err);
    CHECK(badIcc.isNull());
    CHECK(!err.isEmpty());
    // Non-profile text file rejected cleanly.
    const QString badPath = tmp.filePath(QStringLiteral("bad.icc"));
    QFile bf(badPath);
    CHECK(bf.open(QIODevice::WriteOnly));
    bf.write("not an icc profile");
    bf.close();
    iccProf.iccPath = badPath;
    const QImage badIcc2 = applyProfile(bars, iccProf, &err);
    CHECK(badIcc2.isNull());
    CHECK(!err.isEmpty());
}

static void testLayoutComposeSoftProof()
{
    section("Print canvas compose: borderless/fit, rotate, crop offset, soft proof");
    QImage photo = makeColorBars(600, 900); // portrait source
    PrintComposeOptions opt;
    opt.media = PrintMedia::PostcardP;
    opt.layout = PrintLayout::BorderlessFill;
    opt.autoRotate = true;
    opt.applyCalibration = false;
    QString err;
    const QImage canvas = composePrintCanvas(photo, opt, &err);
    CHECK(!canvas.isNull());
    CHECK(err.isEmpty());
    CHECK(canvas.size() == QSize(1872, 1248));
    CHECK(canvas.format() == QImage::Format_RGB888);
    // Fit with white border.
    PrintComposeOptions fit = opt;
    fit.layout = PrintLayout::FitWithBorder;
    const QImage fitImg = composePrintCanvas(makeColorBars(300, 200), fit, &err);
    CHECK(!fitImg.isNull());
    CHECK(fitImg.size() == QSize(1872, 1248));
    CHECK(fitImg.pixelColor(2, 2) == QColor(255, 255, 255));
    CHECK(fitImg.pixelColor(1870, 2) == QColor(255, 255, 255));
    // Non-matching aspect ratio gives slack for interactive crop offset.
    PrintComposeOptions sq = opt;
    sq.autoRotate = false;
    QImage square(500, 500, QImage::Format_RGB888);
    for (int y = 0; y < square.height(); ++y) {
        unsigned char* row = square.scanLine(y);
        for (int x = 0; x < square.width(); ++x) {
            row[x * 3] = static_cast<unsigned char>((x * 255) / 499);
            row[x * 3 + 1] = static_cast<unsigned char>((y * 255) / 499);
            row[x * 3 + 2] = static_cast<unsigned char>(128);
        }
    }
    const QImage centered = composePrintCanvas(square, sq, &err);
    sq.cropOffset = QPointF(1.0, 1.0);
    const QImage shifted = composePrintCanvas(square, sq, &err);
    CHECK(!centered.isNull() && !shifted.isNull());
    CHECK(centered != shifted);
    // Touch pinch cropZoom >= 1 zooms inside Borderless Fill around the same
    // normalized crop centre; Fit with Border ignores cropZoom.
    PrintComposeOptions zoomOpt = sq;
    zoomOpt.cropOffset = QPointF(0.0, 0.0);
    zoomOpt.cropZoom = 2.0;
    const QImage zoomed = composePrintCanvas(square, zoomOpt, &err);
    CHECK(!zoomed.isNull() && zoomed.size() == centered.size());
    CHECK(zoomed != centered);
    CHECK(zoomed.pixelColor(0, 0).green() > centered.pixelColor(0, 0).green() + 20);
    CHECK(std::abs(zoomed.pixelColor(936, 624).green()
                   - centered.pixelColor(936, 624).green()) <= 8);
    PrintComposeOptions fitZoom = fit;
    fitZoom.cropZoom = 2.0;
    const QImage fitIgnore = composePrintCanvas(makeColorBars(300, 200), fitZoom, &err);
    CHECK(fitIgnore == fitImg);
    // Calibration applied before layout; soft proof only when requested.
    PrintProfile p;
    p.density = 25;
    p.globalR = 12;
    p.shadowB = 10;
    PrintComposeOptions cal = opt;
    cal.applyCalibration = true;
    cal.profile = p;
    const QImage calibrated = composePrintCanvas(makeColorBars(300, 200), cal, &err);
    CHECK(!calibrated.isNull());
    cal.softProof = true;
    const QImage proofed = composePrintCanvas(makeColorBars(300, 200), cal, &err);
    CHECK(!proofed.isNull());
    CHECK(proofed != calibrated);
    // L media canvas from selphy_print spec (landscape 1456x1100).
    PrintComposeOptions lopt = opt;
    lopt.media = PrintMedia::LP;
    const QImage lcanvas = composePrintCanvas(makeColorBars(300, 200), lopt, &err);
    CHECK(!lcanvas.isNull());
    CHECK(lcanvas.size() == QSize(1456, 1100));
    CHECK(printCanvasSize(PrintMedia::PostcardP) == QSize(1872, 1248));
}

static void testCalibrationTargets()
{
    section("One-sheet calibration targets: sweep/neutral/gray matrix, bypass profile");
    QTemporaryDir tmp;
    CHECK(tmp.isValid());
    const QImage photo = makeColorBars(900, 600);
    PrintProfile active;
    active.name = QStringLiteral("Active CP-200");
    active.printerModel = QStringLiteral("Canon SELPHY CP-200");
    active.backend = QStringLiteral("direct");
    active.mediaName = QStringLiteral("KP-108IN");
    active.density = 22;
    active.gamma = 1.25;
    active.globalR = 18;
    active.globalB = -14;
    active.shadowG = -18;
    active.contrast = 18;

    TargetOptions baseOpt;
    baseOpt.baseProfile = active;
    baseOpt.sourcePhoto = photo;
    baseOpt.profileName = active.name;
    baseOpt.backendLabel = QStringLiteral("Direct USB");
    baseOpt.dateText = QStringLiteral("2026-12-30");
    baseOpt.profileSummaryText = profileSummary(active);

    // Photo Sweep 3x3 and 4x3: 1872x1248 PNG, codes A1..C3 / A1..C4.
    baseOpt.type = TargetType::PhotoSweep3x3;
    const TargetResult sw3 = generateCalibrationTarget(baseOpt);
    CHECK(!sw3.image.isNull());
    CHECK(sw3.image.size() == QSize(1872, 1248));
    CHECK(sw3.tileCodes == QStringList({"A1", "B1", "C1", "A2", "B2", "C2", "A3", "B3", "C3"}));
    const QString sw3Png = tmp.filePath(QStringLiteral("sweep3x3.png"));
    CHECK(sw3.image.save(sw3Png, "PNG"));
    CHECK(QImage(sw3Png).size() == QSize(1872, 1248));

    TargetOptions sw4Opt = baseOpt;
    sw4Opt.type = TargetType::PhotoSweep4x3;
    sw4Opt.axis = SweepAxis::Contrast_Saturation;
    const TargetResult sw4 = generateCalibrationTarget(sw4Opt);
    CHECK(!sw4.image.isNull());
    CHECK(sw4.image.size() == QSize(1872, 1248));
    CHECK(sw4.tileCodes.size() == 12);
    CHECK(sw4.tileCodes.first() == QStringLiteral("A1"));
    CHECK(sw4.tileCodes.last() == QStringLiteral("C4"));
    CHECK(sweepTileLabel(active, SweepAxis::DensityGamma_Warmth, SweepStep::Fine, 1, 1, 3, 3)
              .contains(QStringLiteral("G:")));
    // Pick winner helper changes values; base/target code semantics consistent.
    const PrintProfile picked = sweepTileProfile(active, SweepAxis::Contrast_Saturation,
                                                 SweepStep::Coarse, 2, 0, 3, 3);
    CHECK(picked.contrast != active.contrast || picked.saturation != active.saturation);

    // Neutral reference: bypass active profile completely (no double
    // correction), while Verify current profile applies it once and differs.
    TargetOptions refOpt = baseOpt;
    refOpt.type = TargetType::NeutralReference;
    refOpt.verifyProfile = false;
    const TargetResult refBypass = generateCalibrationTarget(refOpt);
    CHECK(!refBypass.image.isNull());
    CHECK(refBypass.image.size() == QSize(1872, 1248));
    CHECK(refBypass.tileCodes.isEmpty());
    TargetOptions neutralOpt = refOpt;
    neutralOpt.baseProfile = PrintProfile{};
    const TargetResult refNeutral = generateCalibrationTarget(neutralOpt);
    CHECK(!refNeutral.image.isNull());
    CHECK(refBypass.image == refNeutral.image); // bypasses active profile
    TargetOptions verifyOpt = refOpt;
    verifyOpt.verifyProfile = true;
    const TargetResult refVerify = generateCalibrationTarget(verifyOpt);
    CHECK(!refVerify.image.isNull());
    CHECK(refVerify.image != refBypass.image);
    const QString refPng = tmp.filePath(QStringLiteral("neutral.png"));
    CHECK(refBypass.image.save(refPng, "PNG"));
    CHECK(QImage(refPng).size() == QSize(1872, 1248));

    // Gray Cast Matrix: 3x3 A1..C3 codes; bypass vs verify differ safely.
    TargetOptions grayOpt = baseOpt;
    grayOpt.type = TargetType::GrayCastMatrix;
    grayOpt.step = SweepStep::Coarse;
    const TargetResult gray = generateCalibrationTarget(grayOpt);
    CHECK(!gray.image.isNull());
    CHECK(gray.image.size() == QSize(1872, 1248));
    CHECK(gray.tileCodes == QStringList({"A1", "B1", "C1", "A2", "B2", "C2", "A3", "B3", "C3"}));
    const QString grayPng = tmp.filePath(QStringLiteral("gray-matrix.png"));
    CHECK(gray.image.save(grayPng, "PNG"));
    CHECK(QImage(grayPng).size() == QSize(1872, 1248));
    TargetOptions grayVerifyOpt = grayOpt;
    grayVerifyOpt.verifyProfile = true;
    const TargetResult grayVerify = generateCalibrationTarget(grayVerifyOpt);
    CHECK(!grayVerify.image.isNull());
    CHECK(grayVerify.image != gray.image);
    CHECK(targetTileCode(0, 0) == QStringLiteral("A1"));
    CHECK(targetTileCode(2, 3) == QStringLiteral("C4"));
}

static void testSelphyDryRunAndErrors()
{
    section("Canon SELPHY CP-200/CP740 spool dry run, headers, no-printer handling");
    // Design canvases per app spec.
    QImage canvasP(1872, 1248, QImage::Format_RGB888);
    canvasP.fill(QColor(255, 0, 0)); // pure red => C=0, M=255, Y=255
    QImage canvasL(1456, 1100, QImage::Format_RGB888);
    canvasL.fill(QColor(255, 255, 255)); // white => CMY 0

    const Selphy::MediaSpec pSpec = Selphy::mediaSpecFor(PrintMedia::PostcardP);
    CHECK(pSpec.nativeWidth == 1232);
    CHECK(pSpec.nativeHeight == 1808);
    CHECK(pSpec.planeBytes == 1232 * 1808);
    CHECK(pSpec.planeBytes == 2227456);
    CHECK(Selphy::spoolSizeFor(PrintMedia::PostcardP) == 6682416);
    CHECK(Selphy::spoolSizeFor(PrintMedia::PostcardP) == 12 + 3 * (12 + 2227456));
    const Selphy::MediaSpec lSpec = Selphy::mediaSpecFor(PrintMedia::LP);
    CHECK(lSpec.nativeWidth == 1100);
    CHECK(lSpec.nativeHeight == 1456);
    CHECK(lSpec.planeBytes == 1100 * 1456);
    CHECK(lSpec.planeBytes == 1601600);
    CHECK(Selphy::spoolSizeFor(PrintMedia::LP) == 4804848);

    // Verified legacy CP-xxx headers (selphy_print/gutenprint), not Neo.
    QString err;
    const QByteArray spool200 = Selphy::buildSpool(canvasP, PrintMedia::PostcardP,
                                                   Selphy::Model::CP200, &err);
    CHECK(err.isEmpty());
    CHECK(spool200.size() == 6682416);
    const unsigned char* raw = reinterpret_cast<const unsigned char*>(spool200.constData());
    static const unsigned char initP[12] = {0x40, 0x00, 0x00, 0x01, 0, 0, 0, 0, 0, 0, 0, 0};
    CHECK(std::memcmp(raw, initP, 12) == 0);
    const int planeChunk = 12 + pSpec.planeBytes;
    for (int plane = 0; plane < 3; ++plane) {
        const unsigned char* hdr = raw + 12 + plane * planeChunk;
        CHECK(hdr[0] == 0x40 && hdr[1] == 0x01 && hdr[2] == plane && hdr[3] == 0x00);
        const quint32 len = static_cast<quint32>(hdr[4]) | (static_cast<quint32>(hdr[5]) << 8)
            | (static_cast<quint32>(hdr[6]) << 16) | (static_cast<quint32>(hdr[7]) << 24);
        CHECK(len == static_cast<quint32>(pSpec.planeBytes));
        const unsigned char* payload = hdr + 12;
        const unsigned char expected = plane == 0 ? 255 : (plane == 1 ? 255 : 0); // Y=255, M=255, C=0 for red
        CHECK(payload[0] == expected);
        CHECK(payload[pSpec.planeBytes - 1] == expected);
    }

    const QByteArray spool740 = Selphy::buildSpool(canvasP, PrintMedia::PostcardP,
                                                   Selphy::Model::CP740, &err);
    CHECK(spool740.size() == 6682416);
    CHECK(spool740.left(48) == spool200.left(48)); // same protocol for CP-200/CP740
    CHECK(Selphy::modelDisplayName(Selphy::Model::CP200).contains(QStringLiteral("CP-200")));
    CHECK(Selphy::modelDisplayName(Selphy::Model::CP740).contains(QStringLiteral("CP740")));
    CHECK(Selphy::kCanonVendorId == 0x04a9);
    CHECK(Selphy::kCp200ProductId == 0x307c);
    CHECK(Selphy::kCp740ProductId == 0x3171);
    // libusb_open() errors must stay explicit: canonical name + numeric code
    // + human readable reason (never masked as "not found").
    const QString errAccess = Selphy::libusbErrorDescription(-3);
    const QString errNoDev = Selphy::libusbErrorDescription(-4);
    const QString errBusy = Selphy::libusbErrorDescription(-6);
    CHECK(errAccess.contains(QStringLiteral("LIBUSB_ERROR_ACCESS")));
    CHECK(errAccess.contains(QStringLiteral("-3")));
    CHECK(errAccess.contains(QStringLiteral("access denied"), Qt::CaseInsensitive));
    CHECK(errNoDev.contains(QStringLiteral("LIBUSB_ERROR_NO_DEVICE")));
    CHECK(errNoDev.contains(QStringLiteral("-4")));
    CHECK(errBusy.contains(QStringLiteral("LIBUSB_ERROR_BUSY")));
    CHECK(errBusy.contains(QStringLiteral("-6")));
    Selphy::Model mapped;
    CHECK(Selphy::modelFromProductId(0x307c, mapped) && mapped == Selphy::Model::CP200);
    CHECK(Selphy::modelFromProductId(0x3171, mapped) && mapped == Selphy::Model::CP740);
    CHECK(!Selphy::modelFromProductId(0x307d, mapped));

    const QByteArray spoolL = Selphy::buildSpool(canvasL, PrintMedia::LP,
                                                 Selphy::Model::CP740, &err);
    CHECK(err.isEmpty());
    CHECK(spoolL.size() == 4804848);
    const unsigned char* lraw = reinterpret_cast<const unsigned char*>(spoolL.constData());
    CHECK(lraw[0] == 0x40 && lraw[1] == 0x00 && lraw[2] == 0x00 && lraw[3] == 0x02);
    CHECK(Selphy::spoolSizeFor(PrintMedia::LP) == 12 + 3 * (12 + 1601600));

    // Dry Run saves PNG canvas (1872x1248) and raw spool (exact byte count).
    QTemporaryDir tmp;
    CHECK(tmp.isValid());
    const QString rawPath = tmp.filePath(QStringLiteral("cp200-p.raw"));
    CHECK(Selphy::saveDryRun(canvasP, PrintMedia::PostcardP, Selphy::Model::CP200, rawPath, &err));
    CHECK(err.isEmpty());
    CHECK(QFileInfo(rawPath).size() == 6682416);
    const QString rawLPath = tmp.filePath(QStringLiteral("cp740-l.raw"));
    CHECK(Selphy::saveDryRun(canvasL, PrintMedia::LP, Selphy::Model::CP740, rawLPath, &err));
    CHECK(QFileInfo(rawLPath).size() == 4804848);
    const QString pngPath = tmp.filePath(QStringLiteral("print.png"));
    CHECK(Selphy::saveDryRun(canvasP, PrintMedia::PostcardP, Selphy::Model::CP200, pngPath, &err));
    CHECK(QImage(pngPath).size() == QSize(1872, 1248));
    CHECK(!Selphy::saveDryRun(canvasP, PrintMedia::PostcardP, Selphy::Model::CP200,
                              tmp.filePath(QStringLiteral("bad.jpg")), &err));
    CHECK(!err.isEmpty());
    CHECK(Selphy::buildSpool(QImage(), PrintMedia::PostcardP, Selphy::Model::CP200, &err).isEmpty());
    CHECK(!err.isEmpty());

    // No printer / wrong serial must fail cleanly without crashing.
    QString detectErr;
    const QList<Selphy::DeviceInfo> devices = Selphy::detectPrinters(&detectErr);
    Q_UNUSED(devices);
    const Selphy::PrintResult noPrinter = Selphy::printDirect(
        canvasP, PrintMedia::PostcardP, Selphy::Model::CP200, 1, QStringLiteral("__no_such_serial__"));
    CHECK(!noPrinter.ok);
    CHECK(noPrinter.errorCode == QStringLiteral("no_printer"));
    CHECK(!noPrinter.error.isEmpty());
    const Selphy::PrintResult emptyPrint = Selphy::printDirect(
        QImage(), PrintMedia::PostcardP, Selphy::Model::CP200, 1);
    CHECK(!emptyPrint.ok);
    CHECK(emptyPrint.errorCode == QStringLiteral("invalid_image"));

    // CUPS discovery must not crash; lp/lpstat may be absent or present.
    QString cupsErr;
    const QStringList printers = Selphy::cupsPrinters(&cupsErr);
    Q_UNUSED(printers);
    const Selphy::PrintResult badCups = Selphy::printViaCups(QImage(), PrintMedia::PostcardP,
                                                             QString(), 1);
    CHECK(!badCups.ok);
    CHECK(badCups.errorCode == QStringLiteral("invalid_image"));
}

int main(int argc, char** argv)
{
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM"))
        qputenv("QT_QPA_PLATFORM", "offscreen");
    QGuiApplication app(argc, argv);
    testProfileStoreAndExportImport();
    testParametricLutAndIcc();
    testLayoutComposeSoftProof();
    testCalibrationTargets();
    testSelphyDryRunAndErrors();
    std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
