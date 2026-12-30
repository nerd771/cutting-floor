// SPDX-License-Identifier: GPL-3.0-or-later
//
// Standalone test executable for the Cutting Floor image engine.
// No QtTest dependency: plain main() returning non-zero on failure.

#include "editparams.h"
#include "framecache.h"
#include "histogramdata.h"
#include "imageio.h"
#include "imagepipeline.h"
#include "printprofile.h"

#include <exiv2/exiv2.hpp>
#include <jpeglib.h>

#include <QColor>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QImageWriter>
#include <QString>
#include <QTemporaryDir>
#include <QThread>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <utility>
#include <vector>

using namespace cf;
namespace IP = cf::ImagePipeline;
namespace IO = cf::ImageIO;

// ---------------------------------------------------------------------------
// Tiny test harness
// ---------------------------------------------------------------------------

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

static bool near(double a, double b, double eps = 1e-6)
{
    return std::abs(a - b) <= eps;
}

// ---------------------------------------------------------------------------
// Synthetic image helpers
// ---------------------------------------------------------------------------

static QImage makeFlat(int w, int h, int r, int g, int b)
{
    QImage img(w, h, QImage::Format_RGB888);
    img.fill(QColor(r, g, b));
    return img;
}

static QImage makeGradient(int w, int h)
{
    QImage img(w, h, QImage::Format_RGB888);
    for (int y = 0; y < h; ++y) {
        unsigned char* row = img.scanLine(y);
        for (int x = 0; x < w; ++x) {
            row[3 * x] = static_cast<unsigned char>((x * 255) / std::max(1, w - 1));
            row[3 * x + 1] = static_cast<unsigned char>((y * 255) / std::max(1, h - 1));
            row[3 * x + 2] = static_cast<unsigned char>(((x * 7 + y * 13) * 3) & 255);
        }
    }
    return img;
}

static QImage makeGrayRamp(int w, int h = 4)
{
    QImage img(w, h, QImage::Format_RGB888);
    for (int y = 0; y < h; ++y) {
        unsigned char* row = img.scanLine(y);
        for (int x = 0; x < w; ++x) {
            const unsigned char v = (w <= 1) ? 0 : static_cast<unsigned char>((x * 255) / (w - 1));
            row[3 * x] = v;
            row[3 * x + 1] = v;
            row[3 * x + 2] = v;
        }
    }
    return img;
}

// Deterministic textured gradient/noise for JPEG/WebP target-size tests.
static QImage makeNoiseGradient(int w, int h)
{
    QImage img(w, h, QImage::Format_RGB888);
    quint32 s = 0x12345678u;
    for (int y = 0; y < h; ++y) {
        unsigned char* row = img.scanLine(y);
        for (int x = 0; x < w; ++x) {
            s = s * 1664525u + 1013904223u;
            const int n = static_cast<int>((s >> 24) & 63) - 32;
            const int r = (x * 255) / std::max(1, w - 1) + n;
            const int g = (y * 255) / std::max(1, h - 1) + n / 2;
            const int b = ((x * 7 + y * 13) * 3) + n;
            row[3 * x] = static_cast<unsigned char>(std::clamp(r, 0, 255));
            row[3 * x + 1] = static_cast<unsigned char>(std::clamp(g, 0, 255));
            row[3 * x + 2] = static_cast<unsigned char>(std::clamp(b, 0, 255));
        }
    }
    return img;
}

// Quadrants: TL red, TR green, BL blue, BR yellow.
static QImage makeQuadrants(int w, int h)
{
    QImage img(w, h, QImage::Format_RGB888);
    const int mx = w / 2;
    const int my = h / 2;
    for (int y = 0; y < h; ++y) {
        unsigned char* row = img.scanLine(y);
        for (int x = 0; x < w; ++x) {
            int r, g, b;
            if (y < my && x < mx) {
                r = 230; g = 30; b = 30;
            } else if (y < my) {
                r = 30; g = 220; b = 30;
            } else if (x < mx) {
                r = 30; g = 30; b = 230;
            } else {
                r = 230; g = 220; b = 30;
            }
            row[3 * x] = static_cast<unsigned char>(r);
            row[3 * x + 1] = static_cast<unsigned char>(g);
            row[3 * x + 2] = static_cast<unsigned char>(b);
        }
    }
    return img;
}

static QColor px(const QImage& img, int x, int y)
{
    return img.pixelColor(x, y);
}

static bool sameRgbBytes(const QImage& a, const QImage& b)
{
    if (a.isNull() || b.isNull())
        return a.isNull() && b.isNull();
    if (a.size() != b.size() || a.format() != b.format())
        return false;
    for (int y = 0; y < a.height(); ++y) {
        if (std::memcmp(a.constScanLine(y), b.constScanLine(y), static_cast<size_t>(a.width()) * 3) != 0)
            return false;
    }
    return true;
}

struct Avg {
    double r = 0, g = 0, b = 0;
};

static Avg averageRgb(const QImage& img)
{
    Avg a;
    if (img.isNull())
        return a;
    const QImage rgb = img.format() == QImage::Format_RGB888 ? img : img.convertToFormat(QImage::Format_RGB888);
    double sr = 0, sg = 0, sb = 0;
    const double n = static_cast<double>(rgb.width()) * rgb.height();
    for (int y = 0; y < rgb.height(); ++y) {
        const unsigned char* row = rgb.constScanLine(y);
        for (int x = 0; x < rgb.width(); ++x) {
            sr += row[3 * x];
            sg += row[3 * x + 1];
            sb += row[3 * x + 2];
        }
    }
    if (n > 0) {
        a.r = sr / n;
        a.g = sg / n;
        a.b = sb / n;
    }
    return a;
}

static bool isGrayscaleImage(const QImage& img, int maxDelta = 0)
{
    for (int y = 0; y < img.height(); ++y) {
        const unsigned char* row = img.constScanLine(y);
        for (int x = 0; x < img.width(); ++x) {
            const int r = row[3 * x], g = row[3 * x + 1], b = row[3 * x + 2];
            if (std::abs(r - g) > maxDelta || std::abs(g - b) > maxDelta)
                return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// JPEG fixture writers (libjpeg, independent of Qt's image plugins)
// ---------------------------------------------------------------------------

static bool writeJpegRgb(const QString& path, const QImage& src, int quality = 95)
{
    QImage img = src.format() == QImage::Format_RGB888 ? src : src.convertToFormat(QImage::Format_RGB888);
    FILE* fp = std::fopen(QFile::encodeName(path).constData(), "wb");
    if (!fp)
        return false;
    jpeg_compress_struct c{};
    jpeg_error_mgr e{};
    c.err = jpeg_std_error(&e);
    jpeg_create_compress(&c);
    jpeg_stdio_dest(&c, fp);
    c.image_width = static_cast<JDIMENSION>(img.width());
    c.image_height = static_cast<JDIMENSION>(img.height());
    c.input_components = 3;
    c.in_color_space = JCS_RGB;
    jpeg_set_defaults(&c);
    jpeg_set_quality(&c, quality, TRUE);
    for (int i = 0; i < c.num_components; ++i) {
        c.comp_info[i].h_samp_factor = 1;
        c.comp_info[i].v_samp_factor = 1;
    }
    jpeg_start_compress(&c, TRUE);
    while (c.next_scanline < c.image_height) {
        JSAMPROW row = img.scanLine(static_cast<int>(c.next_scanline));
        jpeg_write_scanlines(&c, &row, 1);
    }
    jpeg_finish_compress(&c);
    jpeg_destroy_compress(&c);
    std::fclose(fp);
    return true;
}

static bool writeJpegGray(const QString& path, int w, int h, int quality = 95)
{
    QImage img(w, h, QImage::Format_Grayscale8);
    for (int y = 0; y < h; ++y) {
        unsigned char* row = img.scanLine(y);
        for (int x = 0; x < w; ++x)
            row[x] = static_cast<unsigned char>(20 + (x * 200) / std::max(1, w - 1));
    }
    FILE* fp = std::fopen(QFile::encodeName(path).constData(), "wb");
    if (!fp)
        return false;
    jpeg_compress_struct c{};
    jpeg_error_mgr e{};
    c.err = jpeg_std_error(&e);
    jpeg_create_compress(&c);
    jpeg_stdio_dest(&c, fp);
    c.image_width = static_cast<JDIMENSION>(w);
    c.image_height = static_cast<JDIMENSION>(h);
    c.input_components = 1;
    c.in_color_space = JCS_GRAYSCALE;
    jpeg_set_defaults(&c);
    jpeg_set_quality(&c, quality, TRUE);
    jpeg_start_compress(&c, TRUE);
    while (c.next_scanline < c.image_height) {
        JSAMPROW row = img.scanLine(static_cast<int>(c.next_scanline));
        jpeg_write_scanlines(&c, &row, 1);
    }
    jpeg_finish_compress(&c);
    jpeg_destroy_compress(&c);
    std::fclose(fp);
    return true;
}

// 4-channel raw pixel data, row-major, in the convention selected by the flags.
static bool writeJpegCmyk(const QString& path, int w, int h, const std::vector<unsigned char>& px4,
                          bool adobe, bool ycck, int quality = 100)
{
    FILE* fp = std::fopen(QFile::encodeName(path).constData(), "wb");
    if (!fp)
        return false;
    jpeg_compress_struct c{};
    jpeg_error_mgr e{};
    c.err = jpeg_std_error(&e);
    jpeg_create_compress(&c);
    jpeg_stdio_dest(&c, fp);
    c.image_width = static_cast<JDIMENSION>(w);
    c.image_height = static_cast<JDIMENSION>(h);
    c.input_components = 4;
    c.in_color_space = JCS_CMYK;
    jpeg_set_defaults(&c);
    jpeg_set_colorspace(&c, ycck ? JCS_YCCK : JCS_CMYK);
    c.write_Adobe_marker = adobe ? TRUE : FALSE;
    jpeg_set_quality(&c, quality, TRUE);
    for (int i = 0; i < c.num_components; ++i) {
        c.comp_info[i].h_samp_factor = 1;
        c.comp_info[i].v_samp_factor = 1;
    }
    jpeg_start_compress(&c, TRUE);
    const size_t stride = static_cast<size_t>(w) * 4;
    while (c.next_scanline < c.image_height) {
        JSAMPROW row = const_cast<unsigned char*>(px4.data() + stride * c.next_scanline);
        jpeg_write_scanlines(&c, &row, 1);
    }
    jpeg_finish_compress(&c);
    jpeg_destroy_compress(&c);
    std::fclose(fp);
    return true;
}

// ---------------------------------------------------------------------------
// EXIF helpers for fixtures / verification
// ---------------------------------------------------------------------------

static bool addRichMetadata(const QString& jpegPath, const QString& thumbPath, int orientation)
{
    try {
        auto img = Exiv2::ImageFactory::open(QFile::encodeName(jpegPath).toStdString());
        img->readMetadata();
        Exiv2::ExifData& exif = img->exifData();
        exif["Exif.Image.Make"] = "TestCam";
        exif["Exif.Image.Model"] = "TestCam X100";
        exif["Exif.Image.Orientation"] = static_cast<uint16_t>(orientation);
        exif["Exif.Photo.DateTimeOriginal"] = "2024:05:12 14:30:45";
        exif["Exif.Photo.ExposureTime"] = Exiv2::URational(1, 250);
        exif["Exif.Photo.FNumber"] = Exiv2::URational(28, 10);
        exif["Exif.Photo.ISOSpeedRatings"] = static_cast<uint16_t>(400);
        exif["Exif.Photo.FocalLength"] = Exiv2::URational(350, 10);
        exif["Exif.Photo.ExposureBiasValue"] = Exiv2::Rational(-1, 3);
        exif["Exif.Photo.LensModel"] = "TestLens 50mm";
        exif["Exif.Photo.PixelXDimension"] = static_cast<uint32_t>(1200);
        exif["Exif.Photo.PixelYDimension"] = static_cast<uint32_t>(800);
        exif["Exif.Image.ImageWidth"] = static_cast<uint32_t>(1200);
        exif["Exif.Image.ImageLength"] = static_cast<uint32_t>(800);
        if (!thumbPath.isEmpty()) {
            Exiv2::ExifThumb thumb(exif);
            thumb.setJpegThumbnail(thumbPath.toStdString());
        }
        img->iptcData()["Iptc.Application2.Caption"] = "Test Caption";
        img->xmpData()["Xmp.dc.title"] = "Test Title";
        img->writeMetadata();
        return true;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "addRichMetadata failed: %s\n", e.what());
        return false;
    }
}

static bool addSimpleMetadata(const QString& jpegPath, const char* make, const char* model,
                              int num, int den, int iso, int focalNum, int focalDen)
{
    try {
        auto img = Exiv2::ImageFactory::open(QFile::encodeName(jpegPath).toStdString());
        img->readMetadata();
        Exiv2::ExifData& exif = img->exifData();
        exif["Exif.Image.Make"] = make;
        exif["Exif.Image.Model"] = model;
        exif["Exif.Photo.ExposureTime"] = Exiv2::URational(num, den);
        exif["Exif.Photo.FNumber"] = Exiv2::URational(4, 1);
        exif["Exif.Photo.ISOSpeedRatings"] = static_cast<uint16_t>(iso);
        exif["Exif.Photo.FocalLength"] = Exiv2::URational(focalNum, focalDen);
        img->writeMetadata();
        return true;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "addSimpleMetadata failed: %s\n", e.what());
        return false;
    }
}

static bool setExposureBias(const QString& jpegPath, int num, int den)
{
    try {
        auto img = Exiv2::ImageFactory::open(QFile::encodeName(jpegPath).toStdString());
        img->readMetadata();
        img->exifData()["Exif.Photo.ExposureBiasValue"] = Exiv2::Rational(num, den);
        img->writeMetadata();
        return true;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "setExposureBias failed: %s\n", e.what());
        return false;
    }
}

struct MetaSummary {
    bool ok = false;
    int orientation = -1;
    int pxW = -1, pxH = -1;
    int imgW = -1, imgH = -1;
    bool hasThumbKey = false;
    QString title;
    QString caption;
};

static MetaSummary inspectJpeg(const QString& path)
{
    MetaSummary m;
    try {
        auto img = Exiv2::ImageFactory::open(QFile::encodeName(path).toStdString());
        img->readMetadata();
        const Exiv2::ExifData& exif = img->exifData();
        auto readInt = [&exif](const char* key, int& out) {
            auto it = exif.findKey(Exiv2::ExifKey(key));
            if (it != exif.end())
                out = static_cast<int>(it->toInt64());
        };
        readInt("Exif.Image.Orientation", m.orientation);
        readInt("Exif.Photo.PixelXDimension", m.pxW);
        readInt("Exif.Photo.PixelYDimension", m.pxH);
        readInt("Exif.Image.ImageWidth", m.imgW);
        readInt("Exif.Image.ImageLength", m.imgH);
        for (const auto& d : exif) {
            if (d.key().rfind("Exif.Thumbnail.", 0) == 0) {
                m.hasThumbKey = true;
                break;
            }
        }
        auto xit = img->xmpData().findKey(Exiv2::XmpKey("Xmp.dc.title"));
        if (xit != img->xmpData().end())
            m.title = QString::fromStdString(xit->toString());
        auto iit = img->iptcData().findKey(Exiv2::IptcKey("Iptc.Application2.Caption"));
        if (iit != img->iptcData().end())
            m.caption = QString::fromStdString(iit->toString());
        m.ok = true;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "inspectJpeg(%s) failed: %s\n", qPrintable(path), e.what());
    }
    return m;
}

// ---------------------------------------------------------------------------
// Geometry tests
// ---------------------------------------------------------------------------

static void testNeutralAndIdentity()
{
    section("neutral / geometry identity");
    const QImage base = makeGradient(64, 48);
    EditParams def;
    CHECK(IP::isNeutral(def));
    CHECK(def.quarterTurns == 0 && def.straighten == 0.0 && !def.bw);

    {
        EditParams p = def;
        p.brightness = 1;
        CHECK(!IP::isNeutral(p));
        p = def; p.contrast = -1; CHECK(!IP::isNeutral(p));
        p = def; p.blackPoint = 1; CHECK(!IP::isNeutral(p));
        p = def; p.whitePoint = 99; CHECK(!IP::isNeutral(p));
        p = def; p.temp = 1; CHECK(!IP::isNeutral(p));
        p = def; p.tint = 1; CHECK(!IP::isNeutral(p));
        p = def; p.saturation = 1; CHECK(!IP::isNeutral(p));
        p = def; p.vibrance = 1; CHECK(!IP::isNeutral(p));
        p = def; p.colorCyan = 1; CHECK(!IP::isNeutral(p));
        p = def; p.colorGreen = 1; CHECK(!IP::isNeutral(p));
        p = def; p.colorRed = 1; CHECK(!IP::isNeutral(p));
        p = def; p.defringe = 1; CHECK(!IP::isNeutral(p));
        p = def; p.chromaDenoise = 1; CHECK(!IP::isNeutral(p));
        p = def; p.sharpness = 1; CHECK(!IP::isNeutral(p));
        p = def; p.clarity = 1; CHECK(!IP::isNeutral(p));
        p = def; p.quarterTurns = 1; CHECK(!IP::isNeutral(p));
        p = def; p.straighten = 0.5; CHECK(!IP::isNeutral(p));
        p = def; p.crop = QRectF(0.1, 0.1, 0.8, 0.8); CHECK(!IP::isNeutral(p));
        p = def; p.bw = true; CHECK(!IP::isNeutral(p));
        p = def; p.bwPunch = 10; CHECK(!IP::isNeutral(p));
        p = def; p.bwCrush = 10; CHECK(!IP::isNeutral(p));
        p = def; p.bwGrain = 10; CHECK(!IP::isNeutral(p));
        p = def; p.bwGrainSize = 10; CHECK(!IP::isNeutral(p));
        p = def; p.bwFilter = 1; CHECK(!IP::isNeutral(p));
    }

    const QImage g = IP::applyGeometry(base, def, true);
    CHECK(g.format() == QImage::Format_RGB888);
    CHECK(g.size() == base.size());
    CHECK(sameRgbBytes(g, base));
    CHECK(g.constBits() == base.constBits()); // shallow copy, no work
    CHECK(IP::outputPixelSize(base.size(), def) == base.size());

    // Non-RGB888 input is converted without changing pixels.
    const QImage argb = base.convertToFormat(QImage::Format_ARGB32);
    const QImage g2 = IP::applyGeometry(argb, def, true);
    CHECK(g2.format() == QImage::Format_RGB888);
    CHECK(sameRgbBytes(g2, base));

    // Empty input stays empty.
    CHECK(IP::applyGeometry(QImage(), def, true).isNull());
    CHECK(IP::applyColor(QImage(), def).isNull());
    CHECK(IP::process(QImage(), def).isNull());
    CHECK(IP::outputPixelSize(QSize(0, 0), def) == QSize(0, 0));
}

static void testQuarterTurnsAndCrop()
{
    section("quarter turns / crop");
    QImage base(3, 2, QImage::Format_RGB888);
    const QColor A(255, 0, 0), B(0, 255, 0), C(0, 0, 255), D(255, 255, 0), E(255, 0, 255), F(0, 255, 255);
    base.setPixelColor(0, 0, A); base.setPixelColor(1, 0, B); base.setPixelColor(2, 0, C);
    base.setPixelColor(0, 1, D); base.setPixelColor(1, 1, E); base.setPixelColor(2, 1, F);

    EditParams p;
    p.quarterTurns = 1;
    QImage r1 = IP::applyGeometry(base, p, false);
    CHECK(r1.size() == QSize(2, 3));
    CHECK(px(r1, 0, 0) == D && px(r1, 1, 0) == A);
    CHECK(px(r1, 0, 1) == E && px(r1, 1, 1) == B);
    CHECK(px(r1, 0, 2) == F && px(r1, 1, 2) == C);
    CHECK(IP::outputPixelSize(base.size(), p) == QSize(2, 3));

    p.quarterTurns = 2;
    QImage r2 = IP::applyGeometry(base, p, false);
    CHECK(r2.size() == QSize(3, 2));
    CHECK(px(r2, 0, 0) == F && px(r2, 1, 0) == E && px(r2, 2, 0) == D);
    CHECK(px(r2, 0, 1) == C && px(r2, 1, 1) == B && px(r2, 2, 1) == A);

    p.quarterTurns = 3;
    QImage r3 = IP::applyGeometry(base, p, false);
    CHECK(r3.size() == QSize(2, 3));
    CHECK(px(r3, 0, 0) == C && px(r3, 1, 0) == F);
    CHECK(px(r3, 0, 1) == B && px(r3, 1, 1) == E);
    CHECK(px(r3, 0, 2) == A && px(r3, 1, 2) == D);

    p.quarterTurns = -1; // == 3
    CHECK(sameRgbBytes(IP::applyGeometry(base, p, false), r3));
    p.quarterTurns = 4; // == 0
    CHECK(sameRgbBytes(IP::applyGeometry(base, p, false), base));
    p.quarterTurns = 7; // == 3
    CHECK(sameRgbBytes(IP::applyGeometry(base, p, false), r3));

    // Crop rounding / clamping.
    const QImage big = makeGradient(100, 50);
    EditParams pc;
    pc.crop = QRectF(0.251, 0.251, 0.498, 0.498);
    QImage c = IP::applyGeometry(big, pc, true);
    CHECK(c.size() == QSize(50, 25));
    CHECK(IP::outputPixelSize(big.size(), pc) == QSize(50, 25));
    CHECK(px(c, 0, 0) == px(big, 25, 13));
    CHECK(px(c, 49, 24) == px(big, 74, 37));

    // Overflowing crop is clamped to the image edge.
    pc.crop = QRectF(0.9, 0.0, 0.5, 0.2);
    c = IP::applyGeometry(big, pc, true);
    CHECK(c.size() == QSize(10, 10));
    CHECK(IP::outputPixelSize(big.size(), pc) == QSize(10, 10));
    CHECK(px(c, 0, 0) == px(big, 90, 0));
    CHECK(px(c, 9, 9) == px(big, 99, 9));

    // Crop with x/y rounding right onto the far edge.
    pc.crop = QRectF(0.999, 0.999, 0.5, 0.5);
    c = IP::applyGeometry(big, pc, true);
    CHECK(c.size() == QSize(1, 1));
    CHECK(IP::outputPixelSize(big.size(), pc) == QSize(1, 1));
    CHECK(px(c, 0, 0) == px(big, 99, 49));

    // Zero-sized crop still yields at least 1x1.
    pc.crop = QRectF(0.5, 0.5, 0.0, 0.0);
    c = IP::applyGeometry(big, pc, true);
    CHECK(c.size() == QSize(1, 1));
    CHECK(IP::outputPixelSize(big.size(), pc) == QSize(1, 1));
    CHECK(px(c, 0, 0) == px(big, 50, 25));

    // Negative coordinates clamp to the top-left.
    pc.crop = QRectF(-0.2, -0.5, 0.4, 0.4);
    c = IP::applyGeometry(big, pc, true);
    CHECK(c.size() == QSize(40, 20));
    CHECK(px(c, 0, 0) == px(big, 0, 0));
    CHECK(IP::outputPixelSize(big.size(), pc) == QSize(40, 20));

    // Quarter turn + crop: crop is in rotated space.
    EditParams p3;
    p3.quarterTurns = 1;
    p3.crop = QRectF(0.0, 0.0, 0.5, 0.25);
    QImage full = IP::applyGeometry(big, p3, false); // 50 x 100
    CHECK(full.size() == QSize(50, 100));
    QImage cropped = IP::applyGeometry(big, p3, true); // 25 x 25
    CHECK(cropped.size() == QSize(25, 25));
    CHECK(IP::outputPixelSize(big.size(), p3) == QSize(25, 25));
    CHECK(px(cropped, 0, 0) == px(full, 0, 0));
    CHECK(px(cropped, 24, 24) == px(full, 24, 24));

    // applyCrop=false ignores crop.
    p3.quarterTurns = 0;
    CHECK(sameRgbBytes(IP::applyGeometry(big, p3, false), big));
}

static void testRotatedCrop()
{
    section("rotatedCrop");
    const QRectF r(0.1, 0.2, 0.3, 0.4);
    const QRectF cw = IP::rotatedCrop(r, 1);
    CHECK(near(cw.x(), 0.4) && near(cw.y(), 0.1) && near(cw.width(), 0.4) && near(cw.height(), 0.3));
    const QRectF ccw = IP::rotatedCrop(r, -1);
    CHECK(near(ccw.x(), 0.2) && near(ccw.y(), 0.6) && near(ccw.width(), 0.4) && near(ccw.height(), 0.3));
    const QRectF half = IP::rotatedCrop(r, 2);
    CHECK(near(half.x(), 0.6) && near(half.y(), 0.4) && near(half.width(), 0.3) && near(half.height(), 0.4));
    CHECK(IP::rotatedCrop(r, 0) == r);
    CHECK(IP::rotatedCrop(r, 4) == r);
    CHECK(IP::rotatedCrop(r, 3) == IP::rotatedCrop(r, -1));
    CHECK(IP::rotatedCrop(r, 5) == cw);
    // Composing four quarter turns is the identity.
    QRectF acc = r;
    for (int i = 0; i < 4; ++i)
        acc = IP::rotatedCrop(acc, 1);
    CHECK(near(acc.x(), r.x()) && near(acc.y(), r.y()) && near(acc.width(), r.width()) && near(acc.height(), r.height()));
    // Step-by-step consistency.
    CHECK(IP::rotatedCrop(IP::rotatedCrop(r, 1), 1) == half);
    // Two more clockwise turns applied to the 180-degree rect land back on r.
    {
        const QRectF compose = IP::rotatedCrop(IP::rotatedCrop(half, 1), 1);
        CHECK(near(compose.x(), r.x()) && near(compose.y(), r.y())
              && near(compose.width(), r.width()) && near(compose.height(), r.height()));
    }
    // Invalid rects are passed through unchanged.
    const QRectF invalid(0.5, 0.5, 0.0, 0.3);
    CHECK(IP::rotatedCrop(invalid, 1) == invalid);
}

static void testStraighten()
{
    section("straighten");
    const QImage gray = makeFlat(120, 80, 128, 128, 128);
    for (double angle : {-30.0, -12.5, -3.0, 3.0, 10.0, 25.0, 45.0}) {
        EditParams p;
        p.straighten = angle;
        QImage g = IP::applyGeometry(gray, p, true);
        CHECK(g.size() == gray.size());
        CHECK(g.format() == QImage::Format_RGB888);
        CHECK(IP::outputPixelSize(gray.size(), p) == gray.size());
        int minV = 255, maxV = 0;
        for (int y = 0; y < g.height(); ++y) {
            const unsigned char* row = g.constScanLine(y);
            for (int x = 0; x < g.width(); ++x) {
                for (int c = 0; c < 3; ++c) {
                    minV = std::min<int>(minV, row[3 * x + c]);
                    maxV = std::max<int>(maxV, row[3 * x + c]);
                }
            }
        }
        // Uniform source must stay uniform: no empty/black corners at all.
        CHECK(minV >= 127 && maxV <= 129);
    }

    // Positive angle = clockwise: vertical red/blue boundary tilts right at top.
    const int W = 160, H = 120;
    QImage halves(W, H, QImage::Format_RGB888);
    for (int y = 0; y < H; ++y) {
        unsigned char* row = halves.scanLine(y);
        for (int x = 0; x < W; ++x) {
            if (x < W / 2) { row[3 * x] = 220; row[3 * x + 1] = 40; row[3 * x + 2] = 40; }
            else { row[3 * x] = 40; row[3 * x + 1] = 40; row[3 * x + 2] = 220; }
        }
    }
    EditParams pcw;
    pcw.straighten = 15.0;
    QImage cw = IP::applyGeometry(halves, pcw, true);
    CHECK(cw.size() == halves.size());
    // At x = W/2 + 8 the top row is still on the red (left) side while the
    // bottom row has swung over to the blue (right) side.
    const QColor top = px(cw, W / 2 + 8, 0);
    const QColor bottom = px(cw, W / 2 + 8, H - 1);
    CHECK(top.red() > top.blue() + 60);
    CHECK(bottom.blue() > bottom.red() + 60);

    EditParams pccw;
    pccw.straighten = -15.0;
    QImage ccw = IP::applyGeometry(halves, pccw, true);
    const QColor top2 = px(ccw, W / 2 + 8, 0);
    const QColor bottom2 = px(ccw, W / 2 + 8, H - 1);
    CHECK(top2.blue() > top2.red() + 60);
    CHECK(bottom2.red() > bottom2.blue() + 60);

    // Straighten + crop.
    EditParams psc;
    psc.straighten = 10.0;
    psc.crop = QRectF(0.25, 0.25, 0.5, 0.5);
    QImage sc = IP::applyGeometry(halves, psc, true);
    CHECK(sc.size() == QSize(80, 60));
    CHECK(IP::outputPixelSize(halves.size(), psc) == QSize(80, 60));
}

// ---------------------------------------------------------------------------
// Colour path tests
// ---------------------------------------------------------------------------

static double expectedScurve(double x, double exponent)
{
    if (x < 0.5)
        return 0.5 * std::pow(2.0 * x, exponent);
    return 1.0 - 0.5 * std::pow(2.0 * (1.0 - x), exponent);
}

static void testColorPath()
{
    section("colour path (WB / exposure / levels / contrast)");
    const QImage base = makeGradient(48, 32);

    // Neutral parameters: shallow copy of an RGB888 image.
    EditParams neutral;
    QImage c0 = IP::applyColor(base, neutral, 1.0);
    CHECK(c0.format() == QImage::Format_RGB888);
    CHECK(c0.constBits() == base.constBits());
    CHECK(sameRgbBytes(c0, base));

    // Geometry params do not affect the colour neutrality test.
    EditParams geomOnly;
    geomOnly.quarterTurns = 2;
    geomOnly.straighten = 12.0;
    geomOnly.crop = QRectF(0.1, 0.1, 0.5, 0.5);
    QImage c0b = IP::applyColor(base, geomOnly, 1.0);
    CHECK(c0b.constBits() == base.constBits());

    // Input in another format is returned as RGB888.
    const QImage rgba = base.convertToFormat(QImage::Format_RGBA8888);
    QImage c0c = IP::applyColor(rgba, neutral, 1.0);
    CHECK(c0c.format() == QImage::Format_RGB888);
    CHECK(sameRgbBytes(c0c, base));

    EditParams warm;
    warm.temp = 100;
    QImage cw = IP::applyColor(makeFlat(8, 8, 128, 128, 128), warm, 1.0);
    CHECK(cw.format() == QImage::Format_RGB888);
    CHECK(px(cw, 0, 0) == QColor(169, 128, 87));

    EditParams cool;
    cool.temp = -100;
    QImage cc = IP::applyColor(makeFlat(8, 8, 128, 128, 128), cool, 1.0);
    CHECK(px(cc, 0, 0) == QColor(87, 128, 169));

    EditParams magenta;
    magenta.tint = 100;
    QImage cm = IP::applyColor(makeFlat(8, 8, 128, 128, 128), magenta, 1.0);
    CHECK(px(cm, 0, 0) == QColor(141, 96, 141));

    EditParams green;
    green.tint = -100;
    QImage cg = IP::applyColor(makeFlat(8, 8, 128, 128, 128), green, 1.0);
    CHECK(px(cg, 0, 0) == QColor(115, 160, 115));

    // WB monotonicity on mid-tones.
    const QImage gray = makeFlat(16, 16, 128, 128, 128);
    int prevR = -1, prevB = -1;
    for (int t = -100; t <= 100; t += 25) {
        EditParams p;
        p.temp = t;
        const QColor q = px(IP::applyColor(gray, p, 1.0), 0, 0);
        if (prevR >= 0) {
            CHECK(q.red() >= prevR);
            CHECK(q.blue() <= prevB);
        }
        prevR = q.red();
        prevB = q.blue();
    }
    prevR = -1;
    int prevG = 999;
    for (int t = -100; t <= 100; t += 25) {
        EditParams p;
        p.tint = t;
        const QColor q = px(IP::applyColor(gray, p, 1.0), 0, 0);
        if (prevR >= 0) {
            CHECK(q.red() >= prevR);  // more magenta = more R/B
            CHECK(q.green() <= prevG); // more magenta = less G
        }
        prevR = q.red();
        prevG = q.green();
    }
    CHECK(prevG < 128); // tint +100 lowers green
    {
        EditParams p;
        p.tint = -100;
        CHECK(px(IP::applyColor(gray, p, 1.0), 0, 0).green() == 160);
    }

    // Exposure: +-1.5 EV.
    const QImage flat64 = makeFlat(4, 4, 64, 64, 64);
    int prev = -1;
    for (int b : {-100, -50, 0, 50, 100}) {
        EditParams p;
        p.brightness = b;
        const int v = px(IP::applyColor(flat64, p, 1.0), 0, 0).red();
        CHECK(v >= prev);
        prev = v;
    }
    {
        EditParams p;
        p.brightness = 100;
        CHECK(px(IP::applyColor(flat64, p, 1.0), 0, 0).red() >= 180);
        p.brightness = -100;
        CHECK(px(IP::applyColor(flat64, p, 1.0), 0, 0).red() <= 25);
    }

    // Levels.
    {
        EditParams p;
        p.blackPoint = 20;
        CHECK(px(IP::applyColor(makeFlat(2, 2, 51, 51, 51), p, 1.0), 0, 0).red() == 0);
        CHECK(px(IP::applyColor(makeFlat(2, 2, 60, 60, 60), p, 1.0), 0, 0).red() > 0);

        EditParams w;
        w.whitePoint = 80; // 80% input maps to white, brighter values clip
        CHECK(px(IP::applyColor(makeFlat(2, 2, 204, 204, 204), w, 1.0), 0, 0).red() == 255);
        CHECK(px(IP::applyColor(makeFlat(2, 2, 240, 240, 240), w, 1.0), 0, 0).red() == 255);
        CHECK(px(IP::applyColor(makeFlat(2, 2, 153, 153, 153), w, 1.0), 0, 0).red() == 191);

        EditParams both;
        both.blackPoint = 10;
        both.whitePoint = 90;
        const QColor q = px(IP::applyColor(makeFlat(2, 2, 100, 120, 140), both, 1.0), 0, 0);
        CHECK(q.red() == 93);
        CHECK(q.green() == 118);
        CHECK(q.blue() == 143);
    }

    // Contrast S-curve.
    {
        EditParams hi;
        hi.contrast = 100;
        const int lo = px(IP::applyColor(makeFlat(2, 2, 64, 64, 64), hi, 1.0), 0, 0).red();
        const int mid = px(IP::applyColor(makeFlat(2, 2, 128, 128, 128), hi, 1.0), 0, 0).red();
        const int high = px(IP::applyColor(makeFlat(2, 2, 192, 192, 192), hi, 1.0), 0, 0).red();
        CHECK(lo < 30);
        CHECK(mid >= 127 && mid <= 129);
        CHECK(high > 225);

        EditParams low;
        low.contrast = -100;
        const int lo2 = px(IP::applyColor(makeFlat(2, 2, 64, 64, 64), low, 1.0), 0, 0).red();
        const int high2 = px(IP::applyColor(makeFlat(2, 2, 192, 192, 192), low, 1.0), 0, 0).red();
        CHECK(lo2 > 90 && lo2 < 115);
        CHECK(high2 < 165 && high2 > 140);
    }

    // Exact combined formula check.
    {
        EditParams p;
        p.brightness = 20;
        p.contrast = 30;
        p.blackPoint = 5;
        p.whitePoint = 90;
        p.temp = 40;
        p.tint = -20;
        const QImage in = makeFlat(4, 4, 100, 130, 180);
        const QImage out = IP::applyColor(in, p, 1.0);
        const double t = 0.40, u = -0.20;
        const double wbR = (1 + 0.32 * t) * (1 + 0.10 * u);
        const double wbG = 1 - 0.25 * u;
        const double wbB = (1 - 0.32 * t) * (1 + 0.10 * u);
        const double gain = std::pow(2.0, 0.20 * 1.5);
        const double bp = 0.05, wp = 0.90;
        const double ex = std::pow(2.0, 1.6 * 0.30);
        auto expected = [&](int v, double wb) {
            double x = (v / 255.0) * wb * gain;
            x = std::clamp((x - bp) / (wp - bp), 0.0, 1.0);
            return static_cast<int>(std::lround(expectedScurve(x, ex) * 255.0));
        };
        const QColor q = px(out, 0, 0);
        CHECK(std::abs(q.red() - expected(100, wbR)) <= 1);
        CHECK(std::abs(q.green() - expected(130, wbG)) <= 1);
        CHECK(std::abs(q.blue() - expected(180, wbB)) <= 1);
    }
}

// ---------------------------------------------------------------------------
// Auto WB / auto levels / sampling
// ---------------------------------------------------------------------------

static void testAutoWhiteBalance()
{
    section("auto white balance");
    int temp = 99, tint = 99;
    CHECK(!IP::computeAutoWhiteBalance(QImage(), temp, tint));
    CHECK(temp == 0 && tint == 0);

    const QImage gray = makeFlat(20, 20, 128, 128, 128);
    CHECK(IP::computeAutoWhiteBalance(gray, temp, tint));
    CHECK(std::abs(temp) <= 1 && std::abs(tint) <= 1);

    // Warm (reddish) cast -> cooler temp + slight magenta tint.
    const QColor cast(150, 120, 90);
    const QImage castImg = makeFlat(24, 24, 150, 120, 90);
    CHECK(IP::computeAutoWhiteBalance(castImg, temp, tint));
    CHECK(temp == -78);
    CHECK(tint == 18);
    {
        EditParams p;
        p.temp = temp;
        p.tint = tint;
        const Avg a = averageRgb(IP::applyColor(castImg, p, 1.0));
        CHECK(std::abs(a.r - a.g) < 2.5);
        CHECK(std::abs(a.g - a.b) < 2.5);
    }

    // Bluish cast -> warmer temp.
    const QImage blueImg = makeFlat(24, 24, 90, 120, 150);
    CHECK(IP::computeAutoWhiteBalance(blueImg, temp, tint));
    CHECK(temp == 78);
    CHECK(temp > 0);
    {
        EditParams p;
        p.temp = temp;
        p.tint = tint;
        const Avg a = averageRgb(IP::applyColor(blueImg, p, 1.0));
        CHECK(std::abs(a.r - a.g) < 2.5);
        CHECK(std::abs(a.g - a.b) < 2.5);
    }

    // Greenish cast -> magenta tint, zero temp.
    const QImage greenImg = makeFlat(24, 24, 110, 140, 110);
    CHECK(IP::computeAutoWhiteBalance(greenImg, temp, tint));
    CHECK(temp == 0);
    CHECK(tint > 50);
    {
        EditParams p;
        p.temp = temp;
        p.tint = tint;
        const Avg a = averageRgb(IP::applyColor(greenImg, p, 1.0));
        CHECK(std::abs(a.r - a.g) < 2.5);
        CHECK(std::abs(a.g - a.b) < 2.5);
    }

    // Blown-out pixels are ignored when possible.
    QImage clipped(24, 24, QImage::Format_RGB888);
    for (int y = 0; y < 24; ++y) {
        unsigned char* row = clipped.scanLine(y);
        for (int x = 0; x < 24; ++x) {
            if (x < 12) { row[3 * x] = 255; row[3 * x + 1] = 255; row[3 * x + 2] = 255; }
            else { row[3 * x] = 150; row[3 * x + 1] = 120; row[3 * x + 2] = 90; }
        }
    }
    int t2 = 0, u2 = 0;
    CHECK(IP::computeAutoWhiteBalance(clipped, t2, u2));
    CHECK(t2 == -78 && u2 == 18);

    // Sample-based solver.
    CHECK(IP::whiteBalanceForSample(QColor(128, 128, 128), temp, tint));
    CHECK(temp == 0 && tint == 0);
    CHECK(IP::whiteBalanceForSample(cast, temp, tint));
    CHECK(temp == -78 && tint == 18);
    CHECK(IP::whiteBalanceForSample(QColor(0, 0, 0), temp, tint) == false);
    CHECK(temp == 0 && tint == 0);
    CHECK(IP::whiteBalanceForSample(QColor(), temp, tint) == false);
    // Degenerate samples are guarded and clamped.
    CHECK(IP::whiteBalanceForSample(QColor(255, 0, 0), temp, tint));
    CHECK(temp >= -100 && temp <= 100 && tint >= -100 && tint <= 100);
    CHECK(IP::whiteBalanceForSample(QColor(0, 255, 0), temp, tint));
    CHECK(temp >= -100 && temp <= 100 && tint >= -100 && tint <= 100);
}

static void testAutoLevels()
{
    section("auto levels / sampleAverage");
    int black = -1, white = -1;
    CHECK(!IP::computeAutoLevels(QImage(), black, white));

    // Exactly 171 pixels with luma 40..210.
    QImage ramp(171, 1, QImage::Format_RGB888);
    {
        unsigned char* row = ramp.scanLine(0);
        for (int x = 0; x < 171; ++x) {
            const int v = 40 + x;
            row[3 * x] = static_cast<unsigned char>(v);
            row[3 * x + 1] = static_cast<unsigned char>(v);
            row[3 * x + 2] = static_cast<unsigned char>(v);
        }
    }
    CHECK(IP::computeAutoLevels(ramp, black, white));
    CHECK(black == 16);
    CHECK(white == 82);

    // Mid-range only.
    QImage ramp2(101, 1, QImage::Format_RGB888);
    {
        unsigned char* row = ramp2.scanLine(0);
        for (int x = 0; x < 101; ++x) {
            const int v = 100 + (x * 20) / 100;
            row[3 * x] = static_cast<unsigned char>(v);
            row[3 * x + 1] = static_cast<unsigned char>(v);
            row[3 * x + 2] = static_cast<unsigned char>(v);
        }
    }
    CHECK(IP::computeAutoLevels(ramp2, black, white));
    CHECK(black >= 38 && black <= 41);
    CHECK(white >= 45 && white <= 48);
    CHECK(white >= black + 5);

    // Custom percentiles on 0..100 ramp.
    QImage ramp3(101, 1, QImage::Format_RGB888);
    {
        unsigned char* row = ramp3.scanLine(0);
        for (int x = 0; x < 101; ++x) {
            row[3 * x] = static_cast<unsigned char>(x);
            row[3 * x + 1] = static_cast<unsigned char>(x);
            row[3 * x + 2] = static_cast<unsigned char>(x);
        }
    }
    CHECK(IP::computeAutoLevels(ramp3, black, white, 0.25, 0.75));
    CHECK(black == 10);  // 25% percentile lands on luma 26
    CHECK(white == 29);  // 75% percentile lands on luma 75
    int b2 = 0, w2 = 0;
    CHECK(IP::computeAutoLevels(ramp3, b2, w2, 0.75, 0.25)); // swapped -> sorted
    CHECK(b2 == black && w2 == white);

    // Degenerate images keep slider constraints.
    CHECK(IP::computeAutoLevels(makeFlat(8, 8, 0, 0, 0), black, white));
    CHECK(black >= 0 && black <= 95 && white >= 5 && white <= 100 && white >= black + 5);
    CHECK(black == 0 && white == 5);
    CHECK(IP::computeAutoLevels(makeFlat(8, 8, 255, 255, 255), black, white));
    CHECK(black == 95 && white == 100);
    // Non-RGB888 input.
    CHECK(IP::computeAutoLevels(ramp.convertToFormat(QImage::Format_ARGB32), black, white));
    CHECK(black == 16 && white == 82);

    // sampleAverage.
    QImage grid(10, 10, QImage::Format_RGB888);
    for (int y = 0; y < 10; ++y) {
        unsigned char* row = grid.scanLine(y);
        for (int x = 0; x < 10; ++x) {
            row[3 * x] = static_cast<unsigned char>(x * 20);
            row[3 * x + 1] = static_cast<unsigned char>(y * 20);
            row[3 * x + 2] = 100;
        }
    }
    CHECK(IP::sampleAverage(grid, 0.5, 0.5, 1) == QColor(100, 100, 100));
    CHECK(IP::sampleAverage(grid, 0.0, 0.0, 2) == QColor(20, 20, 100));
    CHECK(IP::sampleAverage(grid, 1.0, 1.0, 1) == QColor(170, 170, 100));
    CHECK(IP::sampleAverage(grid, 2.0, -1.0, 1) == QColor(170, 10, 100));
    CHECK(IP::sampleAverage(grid, 0.5, 0.5, 0) == QColor(100, 100, 100));
    CHECK(!IP::sampleAverage(QImage(), 0.5, 0.5).isValid());
    CHECK(IP::sampleAverage(grid.convertToFormat(QImage::Format_ARGB32), 0.5, 0.5, 1) == QColor(100, 100, 100));
}

// ---------------------------------------------------------------------------
// Moriyama BW tests
// ---------------------------------------------------------------------------

static void testMoriyama()
{
    section("Moriyama BW path");
    // Horizontal gray ramp 0..255.
    QImage ramp(256, 8, QImage::Format_RGB888);
    for (int y = 0; y < 8; ++y) {
        unsigned char* row = ramp.scanLine(y);
        for (int x = 0; x < 256; ++x) {
            row[3 * x] = static_cast<unsigned char>(x);
            row[3 * x + 1] = static_cast<unsigned char>(x);
            row[3 * x + 2] = static_cast<unsigned char>(x);
        }
    }

    EditParams p;
    p.bw = true;
    p.bwGrain = 0;
    const QImage out = IP::applyColor(ramp, p, 1.0);
    CHECK(out.format() == QImage::Format_RGB888);
    CHECK(out.size() == ramp.size());
    CHECK(isGrayscaleImage(out, 0));

    // Monotone tone curve.
    int prev = -1;
    for (int x = 0; x < 256; ++x) {
        const int v = px(out, x, 3).red();
        CHECK(v >= prev);
        prev = v;
    }
    CHECK(px(out, 0, 0).red() == 0);
    CHECK(px(out, 255, 0).red() == 255);
    CHECK(px(out, 64, 0).red() <= 10);   // deep crushed shadow
    CHECK(px(out, 192, 0).red() >= 238); // hard bright highlight
    CHECK(px(out, 128, 0).red() < 120);  // midtones pushed down by crush

    // Defaults produce genuinely dramatic contrast / clipping.
    const HistogramData hOut = IP::computeHistogram(out, 1);
    const double shadowFrac = static_cast<double>(hOut.luma[0] + hOut.luma[1] + hOut.luma[2] + hOut.luma[3]
                                                  + hOut.luma[4] + hOut.luma[5] + hOut.luma[6] + hOut.luma[7]
                                                  + hOut.luma[8]) / hOut.samples;
    const double highFrac = static_cast<double>(hOut.luma[250] + hOut.luma[251] + hOut.luma[252] + hOut.luma[253]
                                                + hOut.luma[254] + hOut.luma[255]) / hOut.samples;
    CHECK(shadowFrac > 0.20);
    CHECK(highFrac > 0.20);

    auto stddevLuma = [](const QImage& img) {
        const HistogramData h = IP::computeHistogram(img, 1);
        double mean = 0;
        for (int i = 0; i < 256; ++i)
            mean += i * static_cast<double>(h.luma[i]);
        mean /= static_cast<double>(h.samples);
        double var = 0;
        for (int i = 0; i < 256; ++i)
            var += (i - mean) * (i - mean) * static_cast<double>(h.luma[i]);
        return std::sqrt(var / static_cast<double>(h.samples));
    };
    EditParams flatP;
    flatP.bw = true;
    flatP.bwPunch = 0;
    flatP.bwCrush = 0;
    flatP.bwGrain = 0;
    const QImage outFlat = IP::applyColor(ramp, flatP, 1.0);
    const double sdDefault = stddevLuma(out);
    const double sdFlat = stddevLuma(outFlat);
    CHECK(sdDefault > 95.0);
    CHECK(sdDefault > sdFlat + 20.0);
    CHECK(px(outFlat, 128, 0).red() >= 127 && px(outFlat, 128, 0).red() <= 129);

    // Grain: deterministic, zero when disabled, midtone weighted.
    const QImage mid = makeFlat(64, 64, 128, 128, 128);
    EditParams g;
    g.bw = true; // defaults: punch 70, crush 55, grain 28, grainSize 35
    const QImage g1 = IP::applyColor(mid, g, 1.0);
    const QImage g2 = IP::applyColor(mid, g, 1.0);
    CHECK(isGrayscaleImage(g1, 0));
    CHECK(sameRgbBytes(g1, g2));
    CHECK(g1.constBits() != g2.constBits()); // two independent outputs

    int minV = 255, maxV = 0;
    double sum = 0;
    for (int y = 0; y < g1.height(); ++y) {
        const unsigned char* row = g1.constScanLine(y);
        for (int x = 0; x < g1.width(); ++x) {
            const int v = row[3 * x];
            minV = std::min(minV, v);
            maxV = std::max(maxV, v);
            sum += v;
        }
    }
    const double mean = sum / (64.0 * 64.0);
    CHECK(minV < mean - 4.0);
    CHECK(maxV > mean + 4.0);
    CHECK(minV >= 0 && maxV <= 255);
    // Mean is near the ungrained tone value (grain is zero-mean).
    CHECK(std::abs(mean - 110.0) < 8.0);

    g.bwGrain = 0;
    const QImage gOff1 = IP::applyColor(mid, g, 1.0);
    const QImage gOff2 = IP::applyColor(mid, g, 1.0);
    CHECK(sameRgbBytes(gOff1, gOff2));
    CHECK(isGrayscaleImage(gOff1, 0));
    // Without grain every pixel of a flat image is identical.
    {
        const QColor q = px(gOff1, 0, 0);
        bool flat = true;
        for (int y = 0; y < gOff1.height() && flat; ++y) {
            const unsigned char* row = gOff1.constScanLine(y);
            for (int x = 0; x < gOff1.width(); ++x)
                if (row[3 * x] != q.red()) { flat = false; break; }
        }
        CHECK(flat);
    }
    CHECK(!sameRgbBytes(g1, gOff1));
    // Grain size is irrelevant when grain is disabled.
    EditParams gOffSize = g;
    gOffSize.bwGrainSize = 100;
    CHECK(sameRgbBytes(IP::applyColor(mid, gOffSize, 1.0), gOff1));
    // Grain size changes the pattern when grain is enabled.
    EditParams gBig = g;
    gBig.bwGrain = 28;
    gBig.bwGrainSize = 100;
    const QImage gBigImg = IP::applyColor(mid, gBig, 1.0);
    CHECK(!sameRgbBytes(gBigImg, g1));
    CHECK(sameRgbBytes(gBigImg, IP::applyColor(mid, gBig, 1.0)));
    // grainScale changes cell size (for full-res export coherence).
    const QImage gScaled = IP::applyColor(mid, g, 3.0);
    CHECK(!sameRgbBytes(gScaled, g1));
    CHECK(sameRgbBytes(gScaled, IP::applyColor(mid, g, 3.0)));
    // Black/white clamping: crushed blacks stay pure black, blown whites pure white.
    const QImage dark = makeFlat(32, 32, 10, 10, 10);
    const QImage darkOut = IP::applyColor(dark, g, 1.0);
    CHECK(px(darkOut, 5, 5).red() == 0);
    const QImage bright = makeFlat(32, 32, 250, 250, 250);
    const QImage brightOut = IP::applyColor(bright, g, 1.0);
    CHECK(px(brightOut, 5, 5).red() == 255);

    // Monochrome filters.
    EditParams f;
    f.bw = true;
    f.bwPunch = 0;
    f.bwCrush = 0;
    f.bwGrain = 0;
    const QImage redImg = makeFlat(4, 4, 200, 30, 30);
    const QImage greenImg = makeFlat(4, 4, 30, 200, 30);
    const QImage blueImg = makeFlat(4, 4, 30, 30, 200);

    f.bwFilter = 0;
    const int nR = px(IP::applyColor(redImg, f), 0, 0).red();
    const int nG = px(IP::applyColor(greenImg, f), 0, 0).red();
    const int nB = px(IP::applyColor(blueImg, f), 0, 0).red();
    CHECK(nG > nR && nR > nB);
    CHECK(std::abs(nR - 66) <= 1);
    CHECK(std::abs(nG - 152) <= 1);
    CHECK(std::abs(nB - 42) <= 1);

    f.bwFilter = 1; // Orange
    const int oR = px(IP::applyColor(redImg, f), 0, 0).red();
    const int oG = px(IP::applyColor(greenImg, f), 0, 0).red();
    const int oB = px(IP::applyColor(blueImg, f), 0, 0).red();
    CHECK(oR > nR);
    CHECK(oR > oB);
    CHECK(std::abs(oR - 101) <= 1);
    CHECK(std::abs(oG - 105) <= 1);
    CHECK(std::abs(oB - 54) <= 1);

    f.bwFilter = 2; // Red
    const int rR = px(IP::applyColor(redImg, f), 0, 0).red();
    const int rG = px(IP::applyColor(greenImg, f), 0, 0).red();
    const int rB = px(IP::applyColor(blueImg, f), 0, 0).red();
    CHECK(rR > rG && rG > rB);
    CHECK(rR > oR);
    CHECK(rB < oB);
    CHECK(std::abs(rR - 135) <= 1);

    // Extreme levels (blackPoint 100 -> wp forced just above 1.0) still map
    // the highlight tail correctly in the BW tone LUT.
    {
        EditParams extreme;
        extreme.bw = true;
        extreme.bwPunch = 0;
        extreme.bwCrush = 0;
        extreme.bwGrain = 0;
        extreme.blackPoint = 100;
        extreme.whitePoint = 100;
        extreme.brightness = 100;
        CHECK(px(IP::applyColor(makeFlat(4, 4, 200, 200, 200), extreme, 1.0), 0, 0).red() == 255);
        extreme.brightness = -20;
        CHECK(px(IP::applyColor(makeFlat(4, 4, 200, 200, 200), extreme, 1.0), 0, 0).red() == 0);
    }

    // White balance / exposure are still honoured in BW mode.
    EditParams bwExposure = f;
    bwExposure.bwFilter = 0;
    bwExposure.brightness = 100;
    const int brightR = px(IP::applyColor(redImg, bwExposure), 0, 0).red();
    CHECK(brightR > nR);
    EditParams neutralExposure = f;
    neutralExposure.bwFilter = 0;
    neutralExposure.brightness = -100;
    CHECK(px(IP::applyColor(redImg, neutralExposure), 0, 0).red() < nR);
}

// ---------------------------------------------------------------------------
// Highlights / shadows tone regions
// ---------------------------------------------------------------------------

static void testToneRegions()
{
    section("highlights / shadows tone regions (colour + Moriyama)");

    // Neutral defaults stay a shallow-copy identity; tone controls force a render.
    {
        const QImage base = makeFlat(16, 16, 90, 130, 170);
        EditParams neutral;
        const QImage out = IP::applyColor(base, neutral);
        CHECK(out.constBits() == base.constBits());
        CHECK(sameRgbBytes(out, base));

        EditParams zeroTone;
        zeroTone.highlights = 0;
        zeroTone.shadows = 0;
        CHECK(IP::applyColor(base, zeroTone).constBits() == base.constBits());

        EditParams withTone;
        withTone.shadows = 10;
        withTone.highlights = -10;
        const QImage toneOut = IP::applyColor(base, withTone);
        CHECK(toneOut.constBits() != base.constBits());
        CHECK(!sameRgbBytes(toneOut, base));
        CHECK(!IP::isNeutral(withTone));
        CHECK(IP::isNeutral(neutral));
    }

    auto flat = [](int v) { return makeFlat(8, 8, v, v, v); };
    auto outVal = [](const QImage& src, int shadows, int highlights, bool bw = false) {
        EditParams p;
        p.bw = bw;
        p.shadows = shadows;
        p.highlights = highlights;
        if (bw) {
            p.bwPunch = 0;
            p.bwCrush = 0;
            p.bwGrain = 0;
        }
        const QImage out = IP::applyColor(src, p);
        return static_cast<int>(out.constScanLine(0)[0]);
    };

    // Colour path.
    {
        const int dark = 30;
        const int darkMid = 64;
        const int bright = 235;
        const int brightMid = 200;
        const QImage qDark = flat(dark);
        const QImage qBright = flat(bright);

        // Shadows positive lifts shadows, barely touching whites/bright.
        const int lifted = outVal(qDark, 80, 0);
        CHECK(lifted > dark + 10);
        CHECK(lifted <= 255);
        CHECK(outVal(flat(245), 80, 0) <= 248);
        CHECK(outVal(flat(255), 80, 0) == 255);
        CHECK(std::abs(outVal(flat(240), 100, 0) - 240) <= 4);

        // Shadows negative deepens shadows; pure black stays black.
        const int deepened = outVal(qDark, -80, 0);
        CHECK(deepened < dark - 5);
        CHECK(outVal(flat(0), -100, 0) == 0);
        CHECK(outVal(flat(darkMid), -50, 0) < darkMid);

        // Highlights negative recovers bright areas, barely touching blacks.
        const int recovered = outVal(qBright, 0, -80);
        CHECK(recovered < bright - 10);
        CHECK(outVal(flat(15), 0, -80) <= 17);
        CHECK(outVal(flat(0), 0, -100) == 0);
        CHECK(std::abs(outVal(flat(10), 0, 100) - 10) <= 4);
        CHECK(outVal(flat(brightMid), 0, -50) < brightMid);

        // Highlights positive brightens highlights; pure black is untouched.
        const int brightened = outVal(qBright, 0, 80);
        CHECK(brightened > bright + 4);
        CHECK(brightened <= 255);
        CHECK(outVal(flat(0), 0, 80) == 0);
        CHECK(outVal(flat(brightMid), 0, 40) > brightMid);

        // Combined controls move dark up and bright down independently.
        CHECK(outVal(qDark, 60, -60) > dark + 5);
        CHECK(outVal(qBright, 60, -60) < bright - 5);
        CHECK(outVal(flat(darkMid), 40, 0) > darkMid);

        // Monotonic slider response on dark (shadows) and bright (highlights).
        int prev = -1;
        for (int s = -100; s <= 100; s += 25) {
            const int v = outVal(qDark, s, 0);
            CHECK(prev < 0 || v >= prev);
            prev = v;
        }
        prev = -1;
        for (int h = -100; h <= 100; h += 25) {
            const int v = outVal(qBright, 0, h);
            CHECK(prev < 0 || v >= prev);
            prev = v;
        }

        // Spatial monotonicity across a ramp for several tone combinations.
        const QImage ramp = makeGrayRamp(256, 4);
        const std::pair<int, int> combos[] = {
            {100, 0}, {0, -100}, {100, -100}, {-100, 100}, {60, 40}, {0, 0}};
        for (const auto& combo : combos) {
            EditParams p;
            p.shadows = combo.first;
            p.highlights = combo.second;
            const QImage out = IP::applyColor(ramp, p);
            CHECK(out.size() == ramp.size());
            bool mono = true;
            for (int y = 0; y < out.height() && mono; ++y) {
                const uchar* row = out.constScanLine(y);
                for (int x = 1; x < out.width(); ++x) {
                    if (row[3 * x] < row[3 * (x - 1)]) {
                        mono = false;
                        break;
                    }
                }
            }
            CHECK(mono);
        }
    }

    // Per-channel colour LUTs still apply white balance around tone regions.
    {
        const QImage gray = makeFlat(12, 12, 128, 128, 128);
        EditParams warm;
        warm.temp = 50;
        warm.shadows = 30;
        warm.highlights = -20;
        const QImage warmOut = IP::applyColor(gray, warm);
        CHECK(warmOut.format() == QImage::Format_RGB888);
        const QColor c = px(warmOut, 3, 3);
        CHECK(c.red() > c.green());
        CHECK(c.green() > c.blue());

        bool flatOut = true;
        const uchar* firstRow = warmOut.constScanLine(0);
        for (int y = 1; y < warmOut.height(); ++y) {
            if (std::memcmp(warmOut.constScanLine(y), firstRow,
                            static_cast<size_t>(warmOut.width()) * 3) != 0) {
                flatOut = false;
                break;
            }
        }
        CHECK(flatOut);

        EditParams magenta;
        magenta.tint = 50;
        magenta.shadows = 25;
        const QColor m = px(IP::applyColor(gray, magenta), 3, 3);
        CHECK(m.red() == m.blue());
        CHECK(m.red() > m.green());
    }

    // Moriyama BW path: clean curve and default look both respond in the LUT.
    {
        const QImage qDark = flat(51);   // ~0.2
        const QImage qBright = flat(204); // ~0.8

        const int darkBase = outVal(qDark, 0, 0, true);
        CHECK(darkBase >= 50 && darkBase <= 52);
        const int darkLift = outVal(qDark, 80, 0, true);
        CHECK(darkLift > darkBase + 5);
        CHECK(outVal(qDark, -80, 0, true) < darkBase);

        const int brightBase = outVal(qBright, 0, 0, true);
        CHECK(brightBase >= 203 && brightBase <= 205);
        const int brightRecover = outVal(qBright, 0, -80, true);
        CHECK(brightRecover < brightBase - 5);
        const int brightLift = outVal(qBright, 0, 80, true);
        CHECK(brightLift > brightBase + 2);
        CHECK(outVal(flat(0), -100, 0, true) == 0);
        CHECK(outVal(flat(0), 0, -100, true) == 0);
        CHECK(outVal(flat(255), 100, 0, true) == 255);

        int prev = -1;
        for (int s = -100; s <= 100; s += 25) {
            const int v = outVal(qDark, s, 0, true);
            CHECK(prev < 0 || v >= prev);
            prev = v;
        }
        prev = -1;
        for (int h = -100; h <= 100; h += 25) {
            const int v = outVal(qBright, 0, h, true);
            CHECK(prev < 0 || v >= prev);
            prev = v;
        }

        // Default Moriyama look (punch/crush on, grain off for determinism):
        // shadows lift dark pixels, highlights recover bright pixels, grayscale.
        EditParams bwDefault;
        bwDefault.bw = true;
        bwDefault.bwGrain = 0;
        const int defDarkBase = IP::applyColor(qDark, bwDefault).constScanLine(0)[0];
        EditParams bwLift = bwDefault;
        bwLift.shadows = 80;
        const QImage bwLiftOut = IP::applyColor(qDark, bwLift);
        CHECK(isGrayscaleImage(bwLiftOut, 0));
        CHECK(static_cast<int>(bwLiftOut.constScanLine(0)[0]) > defDarkBase);

        const int defBrightBase = IP::applyColor(qBright, bwDefault).constScanLine(0)[0];
        EditParams bwRecover = bwDefault;
        bwRecover.highlights = -80;
        const QImage bwRecoverOut = IP::applyColor(qBright, bwRecover);
        CHECK(isGrayscaleImage(bwRecoverOut, 0));
        CHECK(static_cast<int>(bwRecoverOut.constScanLine(0)[0]) < defBrightBase);

        EditParams bwRamp;
        bwRamp.bw = true;
        bwRamp.bwGrain = 0;
        bwRamp.shadows = 50;
        bwRamp.highlights = -50;
        const QImage rampOut = IP::applyColor(makeGrayRamp(256, 4), bwRamp);
        bool mono = true;
        for (int y = 0; y < rampOut.height() && mono; ++y) {
            const uchar* row = rampOut.constScanLine(y);
            for (int x = 1; x < rampOut.width(); ++x) {
                if (row[3 * x] < row[3 * (x - 1)]) {
                    mono = false;
                    break;
                }
            }
        }
        CHECK(mono);
    }
}

// ---------------------------------------------------------------------------
// Histogram tests
// ---------------------------------------------------------------------------

static void testHistogram()
{
    section("histogram");
    HistogramData empty = IP::computeHistogram(QImage(), 1);
    CHECK(empty.empty && empty.samples == 0 && empty.shadowClipped == 0.0 && empty.highlightClipped == 0.0);

    QImage img(10, 10, QImage::Format_RGB888);
    for (int y = 0; y < 10; ++y) {
        unsigned char* row = img.scanLine(y);
        for (int x = 0; x < 10; ++x) {
            const int v = y < 5 ? 0 : 255;
            row[3 * x] = static_cast<unsigned char>(v);
            row[3 * x + 1] = static_cast<unsigned char>(v);
            row[3 * x + 2] = static_cast<unsigned char>(v);
        }
    }
    const HistogramData h = IP::computeHistogram(img, 1);
    CHECK(!h.empty);
    CHECK(h.samples == 100);
    CHECK(h.r[0] == 50 && h.r[255] == 50);
    CHECK(h.g[0] == 50 && h.g[255] == 50);
    CHECK(h.b[0] == 50 && h.b[255] == 50);
    CHECK(h.luma[0] == 50 && h.luma[255] == 50);
    CHECK(near(h.shadowClipped, 0.5));
    CHECK(near(h.highlightClipped, 0.5));
    quint64 totalR = 0, totalL = 0;
    for (int i = 0; i < 256; ++i) { totalR += h.r[i]; totalL += h.luma[i]; }
    CHECK(totalR == 100 && totalL == 100);

    const HistogramData hs = IP::computeHistogram(img, 2);
    CHECK(hs.samples == 25);
    CHECK(hs.r[0] == 15 && hs.r[255] == 10);
    CHECK(near(hs.shadowClipped, 0.6));
    CHECK(near(hs.highlightClipped, 0.4));

    const HistogramData h0 = IP::computeHistogram(img, 0);
    CHECK(h0.samples == 100);

    // Exact luma weights.
    QImage one(1, 1, QImage::Format_RGB888);
    one.setPixelColor(0, 0, QColor(100, 150, 200));
    const HistogramData ho = IP::computeHistogram(one, 1);
    const int expectedLuma = (54 * 100 + 183 * 150 + 19 * 200) >> 8;
    CHECK(expectedLuma == 143);
    CHECK(ho.r[100] == 1 && ho.g[150] == 1 && ho.b[200] == 1);
    CHECK(ho.luma[expectedLuma] == 1);
    CHECK(ho.samples == 1);
    CHECK(ho.shadowClipped == 0.0 && ho.highlightClipped == 0.0);

    // Clipping thresholds: luma <= 1 is shadow-clipped, luma >= 254 highlight.
    QImage dark1(1, 1, QImage::Format_RGB888);
    dark1.setPixelColor(0, 0, QColor(2, 1, 1)); // luma = 1
    CHECK(near(IP::computeHistogram(dark1, 1).shadowClipped, 1.0));
    QImage dark2(1, 1, QImage::Format_RGB888);
    dark2.setPixelColor(0, 0, QColor(3, 2, 1)); // luma = 2
    CHECK(near(IP::computeHistogram(dark2, 1).shadowClipped, 0.0));
    QImage bright1(1, 1, QImage::Format_RGB888);
    bright1.setPixelColor(0, 0, QColor(254, 254, 254)); // luma = 254
    CHECK(near(IP::computeHistogram(bright1, 1).highlightClipped, 1.0));
    QImage bright2(1, 1, QImage::Format_RGB888);
    bright2.setPixelColor(0, 0, QColor(253, 253, 253)); // luma = 253
    CHECK(near(IP::computeHistogram(bright2, 1).highlightClipped, 0.0));

    // Non-RGB888 input converts first.
    const HistogramData ha = IP::computeHistogram(img.convertToFormat(QImage::Format_ARGB32), 1);
    CHECK(ha.samples == 100 && ha.r[0] == 50 && ha.r[255] == 50 && ha.luma[0] == 50);
}

// ---------------------------------------------------------------------------
// FrameCache tests
// ---------------------------------------------------------------------------

static LoadedFrame makeFrame(const QByteArray& path, int w, int h, int r, int g, int b)
{
    LoadedFrame f;
    f.ok = true;
    f.path = QString::fromUtf8(path);
    f.proxy = makeFlat(w, h, r, g, b);
    f.originalWidth = w;
    f.originalHeight = h;
    return f;
}

static void testFrameCache()
{
    section("FrameCache LRU + invalidation");
    QTemporaryDir dir;
    CHECK(dir.isValid());
    const QString f1 = dir.filePath("f1.jpg");
    const QString f2 = dir.filePath("f2.jpg");
    const QString f3 = dir.filePath("f3.jpg");
    const QString f4 = dir.filePath("f4.jpg");
    auto writeFile = [](const QString& p, const QByteArray& data) {
        QFile f(p);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
            return false;
        f.write(data);
        f.close();
        return true;
    };
    CHECK(writeFile(f1, "one"));
    CHECK(writeFile(f2, "two22"));
    CHECK(writeFile(f3, "three33"));
    CHECK(writeFile(f4, "four444"));

    {
        FrameCache def;
        CHECK(def.capacity() == 12);
        CHECK(def.size() == 0);
        LoadedFrame out;
        CHECK(!def.get(f1, out));
    }
    {
        FrameCache zero(0);
        CHECK(zero.capacity() == 0);
        zero.put(f1, makeFrame("f1", 2, 2, 10, 20, 30));
        CHECK(zero.size() == 0);
        LoadedFrame out;
        CHECK(!zero.get(f1, out));
    }

    FrameCache cache(3);
    CHECK(cache.capacity() == 3);
    const LoadedFrame fr1 = makeFrame("f1", 4, 4, 10, 20, 30);
    const LoadedFrame fr2 = makeFrame("f2", 4, 4, 40, 50, 60);
    const LoadedFrame fr3 = makeFrame("f3", 4, 4, 70, 80, 90);
    const LoadedFrame fr4 = makeFrame("f4", 4, 4, 100, 110, 120);
    cache.put(f1, fr1);
    cache.put(f2, fr2);
    cache.put(f3, fr3);
    CHECK(cache.size() == 3);

    LoadedFrame out;
    CHECK(cache.get(f1, out)); // touch f1 -> f2 becomes least recently used
    CHECK(out.ok && out.path == fr1.path && px(out.proxy, 0, 0) == QColor(10, 20, 30));
    cache.put(f4, fr4); // evicts f2
    CHECK(cache.size() == 3);
    CHECK(cache.get(f1, out));
    CHECK(!cache.get(f2, out));
    CHECK(cache.get(f3, out));
    CHECK(cache.get(f4, out) && px(out.proxy, 0, 0) == QColor(100, 110, 120));

    // put existing key replaces and refreshes without changing size.
    const LoadedFrame fr1b = makeFrame("f1b", 2, 2, 200, 10, 10);
    cache.put(f1, fr1b);
    CHECK(cache.size() == 3);
    CHECK(cache.get(f1, out) && px(out.proxy, 0, 0) == QColor(200, 10, 10));

    // Invalidation when the file is replaced with a different size.
    CHECK(writeFile(f1, "one-replaced-with-longer-content"));
    CHECK(!cache.get(f1, out));
    CHECK(cache.size() == 2);
    CHECK(cache.get(f3, out));
    CHECK(cache.get(f4, out));

    // Invalidation when overwritten with the same size but newer mtime.
    // Wait (up to ~1.2 s, for coarse filesystems) until the mtime stamp moves.
    {
        const QDateTime before = QFileInfo(f3).lastModified();
        bool stampChanged = false;
        for (int attempt = 0; attempt < 120 && !stampChanged; ++attempt) {
            QThread::msleep(10);
            CHECK(writeFile(f3, "SEVEN33")); // same 7 bytes as "three33"
            stampChanged = QFileInfo(f3).lastModified() != before;
        }
        CHECK(stampChanged);
        CHECK(QFileInfo(f3).size() == 7);
    }
    CHECK(!cache.get(f3, out));
    cache.put(f3, fr3);
    CHECK(cache.get(f3, out));

    // Re-put invalidated entry.
    cache.put(f1, fr1b);
    CHECK(cache.get(f1, out));
    CHECK(out.path == fr1b.path);

    // remove / clear.
    cache.remove(f4);
    CHECK(!cache.get(f4, out));
    CHECK(cache.size() == 2);
    cache.clear();
    CHECK(cache.size() == 0);
    CHECK(!cache.get(f1, out));
    CHECK(cache.capacity() == 3);

    // Thread-safety smoke test.
    FrameCache shared(4);
    writeFile(f1, "one");
    writeFile(f2, "two22");
    writeFile(f3, "three33");
    writeFile(f4, "four444");
    std::atomic<bool> stop{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t]() {
            const QString paths[4] = {f1, f2, f3, f4};
            for (int i = 0; i < 300; ++i) {
                const QString& p = paths[(i + t) % 4];
                LoadedFrame lf;
                if (shared.get(p, lf)) {
                    (void)lf.proxy.width();
                } else {
                    shared.put(p, makeFrame(p.toUtf8(), 4, 4, t * 20, i & 255, 50));
                }
                if (i % 37 == 0)
                    shared.put(paths[(i + 1) % 4], makeFrame("x", 2, 2, 1, 2, 3));
                if (i % 53 == 0)
                    shared.remove(paths[i % 4]);
            }
        });
    }
    for (auto& th : threads)
        th.join();
    CHECK(shared.size() <= shared.capacity());
    CHECK(!stop.load());
}

// ---------------------------------------------------------------------------
// ImageIO helper tests
// ---------------------------------------------------------------------------

static void testIoHelpers()
{
    section("ImageIO helpers");
    CHECK(IO::editedCopyPath("/home/u/Pictures/foo.jpg") == "/home/u/Pictures/foo_edited.jpg");
    CHECK(IO::editedCopyPath("foo.jpg") == "foo_edited.jpg");
    CHECK(IO::editedCopyPath("foo_edited.jpg") == "foo_edited_edited.jpg");
    CHECK(IO::editedCopyPath("/x/foo.jpeg") == "/x/foo_edited.jpg");
    CHECK(IO::editedCopyPath("/x/foo.JPG") == "/x/foo_edited.jpg");
    CHECK(IO::editedCopyPath("/x/foo.png") == "/x/foo_edited.jpg");
    CHECK(IO::editedCopyPath("/x/my.photo.JPG") == "/x/my.photo_edited.jpg");
    CHECK(IO::editedCopyPath("sub/dir/bar.webp") == "sub/dir/bar_edited.jpg");
    CHECK(IO::editedCopyPath("/x/foo_edited.jpg") != "/x/foo_edited.jpg");
    CHECK(IO::editedCopyPath("foo.jpg") != "foo.jpg");

    CHECK(IO::isJpegPath("a.jpg"));
    CHECK(IO::isJpegPath("a.JPG"));
    CHECK(IO::isJpegPath("a.jpeg"));
    CHECK(IO::isJpegPath("a.JPEG"));
    CHECK(IO::isJpegPath("/tmp/a.b.JpEg"));
    CHECK(!IO::isJpegPath("a.png"));
    CHECK(!IO::isJpegPath("a.webp"));
    CHECK(!IO::isJpegPath("a.bmp"));
    CHECK(!IO::isJpegPath("jpg"));
    CHECK(!IO::isJpegPath(""));

    const QStringList suffixes = IO::supportedSuffixes();
    CHECK(suffixes == QStringList({"jpg", "jpeg", "png", "webp", "bmp", "dng", "tif", "tiff"}));
    CHECK(IO::isDngPath("a.dng"));
    CHECK(IO::isDngPath("a.DNG"));
    CHECK(!IO::isDngPath("a.jpg"));
    CHECK(!IO::isJpegPath("a.dng"));
    CHECK(IO::kProxyMaxDim == 1920);
}

// ---------------------------------------------------------------------------
// JPEG / EXIF / Save / Export tests
// ---------------------------------------------------------------------------

static void testJpegExifAndSave()
{
    section("JPEG / EXIF / loadProxy / saveJpeg / exportEdited");
    QTemporaryDir dir;
    CHECK(dir.isValid());
    const QString fixture = dir.filePath("fixture.jpg");
    const QString thumb = dir.filePath("thumb.jpg");
    const QString plain = dir.filePath("plain.jpg");

    // Raw 120x80 quadrants (TL red, TR green, BL blue, BR yellow), EXIF orientation 6.
    CHECK(writeJpegRgb(fixture, makeQuadrants(120, 80), 98));
    CHECK(writeJpegRgb(thumb, makeQuadrants(24, 16), 80));
    CHECK(addRichMetadata(fixture, thumb, 6));
    CHECK(writeJpegRgb(plain, makeGradient(40, 30), 92));

    // Fixture sanity: thumbnail present before processing.
    {
        const MetaSummary m = inspectJpeg(fixture);
        CHECK(m.ok);
        CHECK(m.orientation == 6);
        CHECK(m.hasThumbKey);
    }

    // readExif / readOrientation.
    {
        int ori = 0;
        const ExifInfo info = IO::readExif(fixture, &ori);
        CHECK(ori == 6);
        CHECK(info.hasExif);
        CHECK(info.camera == "TestCam X100");
        CHECK(info.dateTime == "2024:05:12 14:30:45");
        CHECK(info.exposure == "1/250 s");
        CHECK(info.aperture == "f/2.8");
        CHECK(info.iso == "ISO 400");
        CHECK(info.focal == "35 mm");
        CHECK(info.exposureBias == "-0.3 EV");
        CHECK(info.lens == "TestLens 50mm");
        CHECK(!info.isEmpty());
        CHECK(IO::readOrientation(fixture) == 6);

        ori = 0;
        ExifInfo none = IO::readExif(plain, &ori);
        CHECK(ori == 1);
        CHECK(!none.hasExif);
        CHECK(none.exposureBias.isEmpty());
        CHECK(none.isEmpty());
        CHECK(IO::readOrientation(plain) == 1);

        ori = 7;
        ExifInfo missing = IO::readExif(dir.filePath("does_not_exist.jpg"), &ori);
        CHECK(ori == 1);
        CHECK(missing.isEmpty());
        CHECK(!missing.hasExif);

        // Garbage file must never throw out of readExif.
        const QString garbage = dir.filePath("garbage.jpg");
        {
            QFile f(garbage);
            CHECK(f.open(QIODevice::WriteOnly));
            f.write("this is definitely not an image file");
        }
        ori = 5;
        ExifInfo bad = IO::readExif(garbage, &ori);
        CHECK(ori == 1);
        CHECK(bad.isEmpty());
        CHECK(IO::readOrientation(garbage) == 1);
    }

    // Second fixture: make/model dedup + "2 s" / "f/4" / "50 mm".
    {
        const QString f2 = dir.filePath("nikon.jpg");
        CHECK(writeJpegRgb(f2, makeGradient(32, 24), 90));
        CHECK(addSimpleMetadata(f2, "NIKON CORPORATION", "NIKON D850", 2, 1, 64, 50, 1));
        CHECK(setExposureBias(f2, 2, 3));
        const ExifInfo info = IO::readExif(f2);
        CHECK(info.camera == "NIKON D850");
        CHECK(info.exposure == "2 s");
        CHECK(info.aperture == "f/4");
        CHECK(info.iso == "ISO 64");
        CHECK(info.focal == "50 mm");
        CHECK(info.exposureBias == "+0.7 EV");
        CHECK(info.dateTime.isEmpty());
        CHECK(info.lens.isEmpty());

        const QString f3 = dir.filePath("canon.jpg");
        CHECK(writeJpegRgb(f3, makeGradient(32, 24), 90));
        CHECK(addSimpleMetadata(f3, "Canon", "Canon EOS R5", 1, 1000, 100, 24, 1));
        CHECK(setExposureBias(f3, 0, 10));
        const ExifInfo info3 = IO::readExif(f3);
        CHECK(info3.camera == "Canon EOS R5");
        CHECK(info3.exposure == "1/1000 s");
        CHECK(info3.focal == "24 mm");
        CHECK(info3.exposureBias == "0.0 EV");
    }

    // loadProxy with DCT scaling + orientation.
    {
        const LoadedFrame f = IO::loadProxy(fixture, 64);
        CHECK(f.ok);
        CHECK(f.error.isEmpty());
        CHECK(f.path == fixture);
        CHECK(f.orientation == 6);
        CHECK(f.originalWidth == 80);  // oriented full dims
        CHECK(f.originalHeight == 120);
        CHECK(f.proxy.format() == QImage::Format_RGB888);
        CHECK(f.proxy.size() == QSize(43, 64));
        CHECK(std::max(f.proxy.width(), f.proxy.height()) <= 64);
        CHECK(f.exif.camera == "TestCam X100");
        CHECK(f.exif.exposure == "1/250 s");
        // Oriented layout: TL blue, TR red, BL yellow, BR green.
        QColor tl = px(f.proxy, 5, 5);
        QColor tr = px(f.proxy, 37, 5);
        QColor bl = px(f.proxy, 5, 58);
        QColor br = px(f.proxy, 37, 58);
        CHECK(tl.blue() > 150 && tl.red() < 90 && tl.green() < 90);
        CHECK(tr.red() > 150 && tr.green() < 90 && tr.blue() < 90);
        CHECK(bl.red() > 150 && bl.green() > 140 && bl.blue() < 90);
        CHECK(br.green() > 140 && br.red() < 90 && br.blue() < 90);
    }
    {
        // maxDim larger than the image -> full oriented proxy.
        const LoadedFrame f = IO::loadProxy(fixture, 1920);
        CHECK(f.ok);
        CHECK(f.proxy.size() == QSize(80, 120));
        CHECK(f.originalWidth == 80 && f.originalHeight == 120);
        CHECK(f.orientation == 6);
    }
    {
        const LoadedFrame f = IO::loadProxy(fixture, 0); // full resolution
        CHECK(f.ok);
        CHECK(f.proxy.size() == QSize(80, 120));
        CHECK(f.originalWidth == 80 && f.originalHeight == 120);
    }

    // decodeScaled / decodeFull.
    {
        QString err = "x";
        QImage s = IO::decodeScaled(fixture, 30, &err);
        CHECK(err.isEmpty());
        CHECK(s.format() == QImage::Format_RGB888);
        CHECK(s.size() == QSize(20, 30)); // raw 30x20 scaled, then rotated
        CHECK(px(s, 3, 3).blue() > 150 && px(s, 3, 3).red() < 100);
        CHECK(px(s, 16, 3).red() > 150 && px(s, 16, 3).blue() < 100);

        s = IO::decodeScaled(fixture, 100, &err);
        CHECK(err.isEmpty());
        CHECK(s.size() == QSize(67, 100));

        int ori = 0;
        QImage full = IO::decodeFull(fixture, &err, &ori);
        CHECK(err.isEmpty());
        CHECK(ori == 6);
        CHECK(full.format() == QImage::Format_RGB888);
        CHECK(full.size() == QSize(80, 120));
        // Check unrotated pixel quadrants of the physically oriented full decode.
        QColor tl = px(full, 10, 10);
        QColor tr = px(full, 70, 10);
        QColor bl = px(full, 10, 110);
        QColor br = px(full, 70, 110);
        CHECK(tl.blue() > 180 && tl.red() < 70);
        CHECK(tr.red() > 180 && tr.green() < 70);
        CHECK(bl.red() > 180 && bl.green() > 170 && bl.blue() < 70);
        CHECK(br.green() > 170 && br.red() < 70);
    }

    // saveJpeg: metadata preserved, thumbnail erased, orientation=1, dims updated.
    {
        QString err;
        const QImage oriented = IO::decodeFull(fixture, &err); // 80x120
        CHECK(!oriented.isNull());
        const QString out1 = dir.filePath("out1.jpg");
        const SaveResult sr = IO::saveJpeg(oriented, fixture, out1, 92);
        CHECK(sr.ok);
        CHECK(sr.error.isEmpty());
        CHECK(sr.outputPath == out1);
        CHECK(sr.width == 80 && sr.height == 120);
        CHECK(sr.bytes > 0);
        CHECK(QFileInfo(out1).size() == sr.bytes);
        CHECK(QFileInfo::exists(out1));

        int ori = 9;
        const ExifInfo info = IO::readExif(out1, &ori);
        CHECK(ori == 1);
        CHECK(info.hasExif);
        CHECK(info.camera == "TestCam X100");
        CHECK(info.dateTime == "2024:05:12 14:30:45");
        CHECK(info.exposure == "1/250 s");
        CHECK(info.aperture == "f/2.8");
        CHECK(info.iso == "ISO 400");
        CHECK(info.focal == "35 mm");
        CHECK(info.exposureBias == "-0.3 EV");
        CHECK(info.lens == "TestLens 50mm");

        const MetaSummary m = inspectJpeg(out1);
        CHECK(m.ok);
        CHECK(m.orientation == 1);
        CHECK(m.pxW == 80 && m.pxH == 120);
        CHECK(m.imgW == 80 && m.imgH == 120);
        CHECK(!m.hasThumbKey);
        CHECK(m.title.contains("Test Title"));
        CHECK(m.caption == "Test Caption");

        // Pixels of the saved file stay in the oriented layout.
        const QImage rd = IO::decodeFull(out1);
        CHECK(rd.size() == QSize(80, 120));
        const QColor tl = px(rd, 10, 10);
        CHECK(tl.blue() > 160 && tl.red() < 100);
        const QColor br = px(rd, 70, 110);
        CHECK(br.green() > 150 && br.red() < 100);
    }

    // saveJpeg with new dimensions updates every present dimension tag.
    {
        const QString out2 = dir.filePath("out2.jpg");
        const SaveResult sr = IO::saveJpeg(makeGradient(50, 40), fixture, out2, 88);
        CHECK(sr.ok);
        CHECK(sr.width == 50 && sr.height == 40);
        const MetaSummary m = inspectJpeg(out2);
        CHECK(m.ok);
        CHECK(m.orientation == 1);
        CHECK(m.pxW == 50 && m.pxH == 40);
        CHECK(m.imgW == 50 && m.imgH == 40);
        CHECK(IO::readExif(out2).camera == "TestCam X100");
        CHECK(!m.hasThumbKey);
        const QImage rd = IO::decodeFull(out2);
        CHECK(rd.size() == QSize(50, 40));
    }

    // saveJpeg overwriting the source in place (EXIF read before replacement).
    {
        const QString inplace = dir.filePath("inplace.jpg");
        CHECK(QFile::copy(fixture, inplace));
        CHECK(QFile::setPermissions(inplace, QFileDevice::ReadOwner | QFileDevice::WriteOwner));
        const QImage img = IO::decodeFull(inplace);
        CHECK(img.size() == QSize(80, 120));
        const SaveResult sr = IO::saveJpeg(img, inplace, inplace, 90);
        CHECK(sr.ok);
        int ori = 9;
        const ExifInfo info = IO::readExif(inplace, &ori);
        CHECK(ori == 1);
        CHECK(info.camera == "TestCam X100");
        CHECK(info.exposure == "1/250 s");
        CHECK(info.lens == "TestLens 50mm");
        const MetaSummary m = inspectJpeg(inplace);
        CHECK(m.ok);
        CHECK(m.orientation == 1);
        CHECK(m.pxW == 80 && m.pxH == 120);
        CHECK(m.imgW == 80 && m.imgH == 120);
        CHECK(!m.hasThumbKey);
        CHECK(m.title.contains("Test Title"));
        CHECK(m.caption == "Test Caption");
        CHECK(IO::decodeFull(inplace).size() == QSize(80, 120));

        // Second overwrite with different dimensions.
        const SaveResult sr2 = IO::saveJpeg(makeGradient(30, 20), inplace, inplace, 85);
        CHECK(sr2.ok);
        const MetaSummary m2 = inspectJpeg(inplace);
        CHECK(m2.orientation == 1);
        CHECK(m2.pxW == 30 && m2.pxH == 20);
        CHECK(IO::readExif(inplace).camera == "TestCam X100");
        CHECK(IO::decodeFull(inplace).size() == QSize(30, 20));
    }

    // Paths without metadata still get Orientation=1, never stale rotation.
    {
        const QString out3 = dir.filePath("out3.jpg");
        const SaveResult sr = IO::saveJpeg(makeGradient(32, 24), plain, out3, 90);
        CHECK(sr.ok);
        const MetaSummary m = inspectJpeg(out3);
        CHECK(m.ok);
        CHECK(m.orientation == 1);
        int ori = 0;
        const ExifInfo info = IO::readExif(out3, &ori);
        CHECK(ori == 1);
        CHECK(IO::readOrientation(out3) == 1);
        CHECK(IO::decodeFull(out3).size() == QSize(32, 24));

        // Nonexistent source path is fine too.
        const QString out4 = dir.filePath("out4.jpg");
        const SaveResult sr4 = IO::saveJpeg(makeGradient(16, 16), dir.filePath("no_source.jpg"), out4, 90);
        CHECK(sr4.ok);
        CHECK(inspectJpeg(out4).orientation == 1);
        CHECK(IO::readOrientation(out4) == 1);
    }

    // Error handling leaves no partial outputs or temp files behind.
    {
        const QString outErr = dir.filePath("err_target.jpg");
        SaveResult sr = IO::saveJpeg(QImage(), fixture, outErr, 90);
        CHECK(!sr.ok && !sr.error.isEmpty());
        CHECK(!QFileInfo::exists(outErr));

        sr = IO::saveJpeg(makeGradient(8, 8), fixture, dir.filePath("missing_dir/out.jpg"), 90);
        CHECK(!sr.ok && !sr.error.isEmpty());

        sr = IO::saveJpeg(makeGradient(8, 8), fixture, dir.path(), 90);
        CHECK(!sr.ok && !sr.error.isEmpty());

        const QString outQ0 = dir.filePath("q0.jpg");
        const QString outQ100 = dir.filePath("q100.jpg");
        CHECK(IO::saveJpeg(makeGradient(16, 16), plain, outQ0, 0).ok);
        CHECK(IO::saveJpeg(makeGradient(16, 16), plain, outQ100, 100).ok);
        CHECK(IO::decodeFull(outQ0).size() == QSize(16, 16));
        CHECK(IO::decodeFull(outQ100).size() == QSize(16, 16));

        const QDir d(dir.path());
        const QStringList leftovers = d.entryList(QStringList() << QStringLiteral(".cf-export-*"), QDir::Files | QDir::Hidden);
        CHECK(leftovers.isEmpty());
    }

    // exportEdited: crop dims, metadata, orientation, colour content.
    {
        EditParams p; // full frame
        p.crop = QRectF(0.5, 0.5, 0.5, 0.25); // bottom-right region -> green quadrant
        const QString out = dir.filePath("export1.jpg");
        const SaveResult sr = IO::exportEdited(fixture, p, 92, out);
        CHECK(sr.ok);
        CHECK(sr.error.isEmpty());
        CHECK(sr.outputPath == out);
        CHECK(sr.width == 40 && sr.height == 30);
        const QSize expected = IP::outputPixelSize(QSize(80, 120), p);
        CHECK(sr.width == expected.width() && sr.height == expected.height());
        CHECK(sr.bytes > 0);

        int ori = 0;
        const ExifInfo info = IO::readExif(out, &ori);
        CHECK(ori == 1);
        CHECK(info.camera == "TestCam X100");
        CHECK(info.exposure == "1/250 s");
        CHECK(info.lens == "TestLens 50mm");
        CHECK(info.dateTime == "2024:05:12 14:30:45");
        const MetaSummary m = inspectJpeg(out);
        CHECK(m.orientation == 1);
        CHECK(m.pxW == 40 && m.pxH == 30);
        CHECK(m.imgW == 40 && m.imgH == 30);
        CHECK(!m.hasThumbKey);
        CHECK(m.title.contains("Test Title") && m.caption == "Test Caption");

        const QImage rd = IO::decodeFull(out);
        CHECK(rd.size() == QSize(40, 30));
        const Avg a = averageRgb(rd);
        CHECK(a.g > 130 && a.r < 110 && a.b < 100);
    }
    {
        // Quarter turn + crop in rotated space; content check (yellow quadrant).
        EditParams p;
        p.quarterTurns = 1;
        p.crop = QRectF(0.0, 0.0, 0.5, 0.5);
        const QString out = dir.filePath("export2.jpg");
        const SaveResult sr = IO::exportEdited(fixture, p, 92, out);
        CHECK(sr.ok);
        CHECK(sr.width == 60 && sr.height == 40);
        CHECK(IP::outputPixelSize(QSize(80, 120), p) == QSize(60, 40));
        const QImage rd = IO::decodeFull(out);
        CHECK(rd.size() == QSize(60, 40));
        const Avg a = averageRgb(rd);
        CHECK(a.r > 140 && a.g > 130 && a.b < 110);
        CHECK(IO::readExif(out).camera == "TestCam X100");
    }
    {
        // Moriyama export: grayscale, strong contrast, metadata intact.
        EditParams p;
        p.bw = true;
        const QString out = dir.filePath("export_bw.jpg");
        const SaveResult sr = IO::exportEdited(fixture, p, 92, out);
        CHECK(sr.ok);
        CHECK(sr.width == 80 && sr.height == 120);
        const QImage rd = IO::decodeFull(out);
        CHECK(rd.size() == QSize(80, 120));
        CHECK(isGrayscaleImage(rd, 12));
        const Avg blueQ = averageRgb(rd.copy(0, 0, 40, 60));     // originally blue -> crushed dark
        const Avg greenQ = averageRgb(rd.copy(40, 60, 40, 60));  // originally green -> bright
        CHECK(blueQ.r < 70.0);
        CHECK(greenQ.r > 160.0);
        const ExifInfo info = IO::readExif(out);
        CHECK(info.camera == "TestCam X100");
        CHECK(info.iso == "ISO 400");
        CHECK(!inspectJpeg(out).hasThumbKey);
    }
    {
        // Export overwriting source works and keeps metadata.
        const QString copy = dir.filePath("export_src.jpg");
        CHECK(QFile::copy(fixture, copy));
        EditParams p;
        const SaveResult sr = IO::exportEdited(copy, p, 90, copy);
        CHECK(sr.ok);
        CHECK(sr.width == 80 && sr.height == 120);
        int ori = 0;
        CHECK(IO::readExif(copy, &ori).camera == "TestCam X100");
        CHECK(ori == 1);
        CHECK(inspectJpeg(copy).orientation == 1);
        CHECK(inspectJpeg(copy).pxW == 80 && inspectJpeg(copy).pxH == 120);
        CHECK(IO::decodeFull(copy).size() == QSize(80, 120));

        p.crop = QRectF(0.0, 0.0, 0.5, 0.5);
        const SaveResult sr2 = IO::exportEdited(copy, p, 90, copy);
        CHECK(sr2.ok);
        CHECK(sr2.width == 40 && sr2.height == 60);
        CHECK(IO::readExif(copy).camera == "TestCam X100");
        CHECK(IO::decodeFull(copy).size() == QSize(40, 60));
    }
    {
        // Export error cases.
        EditParams p;
        const SaveResult sr = IO::exportEdited(dir.filePath("missing_input.jpg"), p, 90, dir.filePath("never.jpg"));
        CHECK(!sr.ok && !sr.error.isEmpty());
        CHECK(!QFileInfo::exists(dir.filePath("never.jpg")));
        const SaveResult sr2 = IO::exportEdited(fixture, p, 90, dir.filePath("no_dir/never2.jpg"));
        CHECK(!sr2.ok && !sr2.error.isEmpty());
    }

    // Concurrent independent decodes and saves (thread safety).
    {
        std::atomic<int> okCount{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < 4; ++t) {
            threads.emplace_back([&, t]() {
                for (int i = 0; i < 3; ++i) {
                    const LoadedFrame f = IO::loadProxy(fixture, 64);
                    if (!f.ok || f.proxy.size() != QSize(43, 64) || f.exif.camera != "TestCam X100")
                        return;
                    const QString out = dir.filePath(QStringLiteral("thread_%1_%2.jpg").arg(t).arg(i));
                    EditParams p;
                    p.brightness = 10;
                    p.temp = -15;
                    const SaveResult sr = IO::saveJpeg(f.proxy, fixture, out, 85);
                    if (!sr.ok || IO::readOrientation(out) != 1 || IO::readExif(out).camera != "TestCam X100")
                        return;
                    ++okCount;
                }
            });
        }
        for (auto& th : threads)
            th.join();
        CHECK(okCount.load() == 12);
    }
}

static void testExportOptions()
{
    section("Export As engine (formats / resize / target size / metadata)");
    QTemporaryDir dir;
    CHECK(dir.isValid());
    const QString fixture = dir.filePath("fixture.jpg");
    const QString thumb = dir.filePath("thumb.jpg");
    CHECK(writeJpegRgb(fixture, makeQuadrants(120, 80), 98));
    CHECK(writeJpegRgb(thumb, makeQuadrants(24, 16), 80));
    CHECK(addRichMetadata(fixture, thumb, 6)); // raw 120x80 -> oriented 80x120

    {
        QString err;
        const QImage full = IO::decodeFull(fixture, &err);
        CHECK(err.isEmpty());
        CHECK(full.size() == QSize(80, 120));
        const MetaSummary m = inspectJpeg(fixture);
        CHECK(m.orientation == 6);
        CHECK(m.hasThumbKey);
    }

    // Format helper contract.
    {
        CHECK(IO::formatDisplayName("jpg") == "JPEG");
        CHECK(IO::formatDisplayName("jpeg") == "JPEG");
        CHECK(IO::formatDisplayName("JPEG") == "JPEG");
        CHECK(IO::formatDisplayName("png") == "PNG");
        CHECK(IO::formatDisplayName("webp") == "WebP");
        CHECK(IO::formatDisplayName("tif") == "TIFF");
        CHECK(IO::formatDisplayName("tiff") == "TIFF");
        CHECK(IO::defaultExtensionForFormat("jpg") == "jpg");
        CHECK(IO::defaultExtensionForFormat("jpeg") == "jpg");
        CHECK(IO::defaultExtensionForFormat("JPEG") == "jpg");
        CHECK(IO::defaultExtensionForFormat(".png") == "png");
        CHECK(IO::defaultExtensionForFormat("webp") == "webp");
        CHECK(IO::defaultExtensionForFormat("tif") == "tif");
        CHECK(IO::defaultExtensionForFormat("tiff") == "tif");
        CHECK(IO::defaultExtensionForFormat("") == "jpg");
        CHECK(IO::defaultExtensionForFormat("bmp") == "jpg");

        const QStringList fmts = IO::writableExportFormats();
        CHECK(fmts.contains("jpg"));
        CHECK(fmts.contains("png"));
        CHECK(fmts.count("jpg") == 1 && fmts.count("png") == 1);
        CHECK(!fmts.contains("jpeg") && !fmts.contains("tiff"));
        const QList<QByteArray> qtFormats = QImageWriter::supportedImageFormats();
        const bool expectWebp = qtFormats.contains("webp");
        const bool expectTif = qtFormats.contains("tif") || qtFormats.contains("tiff");
        CHECK(fmts.contains("webp") == expectWebp);
        CHECK(fmts.contains("tif") == expectTif);
        CHECK(fmts.count("webp") <= 1 && fmts.count("tif") <= 1);
        CHECK(IO::isWritableExportFormat("jpg"));
        CHECK(IO::isWritableExportFormat("jpeg"));
        CHECK(IO::isWritableExportFormat("PNG"));
        CHECK(IO::isWritableExportFormat("png"));
        CHECK(!IO::isWritableExportFormat("bmp"));
        CHECK(!IO::isWritableExportFormat("garbage"));
        CHECK(!IO::isWritableExportFormat(""));
        std::printf("   writable formats: %s\n", fmts.join(", ").toUtf8().constData());
    }

    EditParams edit;
    edit.brightness = 12;
    edit.contrast = 8;
    edit.highlights = -25;
    edit.shadows = 35;
    edit.temp = 14;
    edit.tint = -8;

    QImage expectedFull;
    {
        const QImage base = IO::decodeFull(fixture);
        CHECK(!base.isNull());
        const QImage geom = IP::applyGeometry(base, edit, true);
        const double grainScale = std::max(0.5, static_cast<double>(std::max(geom.width(), geom.height()))
                                                    / static_cast<double>(IO::kProxyMaxDim));
        expectedFull = IP::applyColor(geom, edit, grainScale);
        CHECK(expectedFull.format() == QImage::Format_RGB888);
        CHECK(expectedFull.size() == QSize(80, 120));
    }

    // Clarity is part of the full-resolution export pipeline for every format.
    {
        const QString texSrc = dir.filePath("clarity_src.jpg");
        CHECK(writeJpegRgb(texSrc, makeNoiseGradient(240, 160), 98));
        ExportOptions pngOpt;
        pngOpt.format = "png";
        pngOpt.compression = 4;
        const QString neutralOut = dir.filePath("clarity_neutral.png");
        const QString clarityOut = dir.filePath("clarity_plus.png");
        const SaveResult baseSr = IO::exportEditedWithOptions(texSrc, EditParams{}, pngOpt, neutralOut);
        EditParams cl;
        cl.clarity = 70;
        const SaveResult clSr = IO::exportEditedWithOptions(texSrc, cl, pngOpt, clarityOut);
        CHECK(baseSr.ok && clSr.ok);
        CHECK(baseSr.width == 240 && baseSr.height == 160);
        CHECK(clSr.width == 240 && clSr.height == 160);
        const QImage baseImg = IO::decodeFull(neutralOut);
        const QImage clImg = IO::decodeFull(clarityOut);
        CHECK(!baseImg.isNull() && !clImg.isNull());
        CHECK(!sameRgbBytes(baseImg, clImg));
        auto localLumaEnergy = [](const QImage& img) {
            double sum = 0.0;
            for (int y = 1; y + 1 < img.height(); ++y) {
                const uchar* r1 = img.constScanLine(y);
                for (int x = 1; x + 1 < img.width(); ++x) {
                    const double l = 0.299 * r1[3 * x] + 0.587 * r1[3 * x + 1] + 0.114 * r1[3 * x + 2];
                    const double lm = 0.299 * r1[3 * (x - 1)] + 0.587 * r1[3 * (x - 1) + 1] + 0.114 * r1[3 * (x - 1) + 2];
                    sum += std::abs(l - lm);
                }
            }
            return sum;
        };
        CHECK(localLumaEnergy(clImg) > localLumaEnergy(baseImg) * 1.05);
    }

    // PNG export: lossless, valid, metadata preserved, orientation reset.
    {
        ExportOptions opt;
        opt.format = "png";
        opt.compression = 6;
        const QString out = dir.filePath("export.png");
        const SaveResult sr = IO::exportEditedWithOptions(fixture, edit, opt, out);
        CHECK(sr.ok);
        CHECK(sr.error.isEmpty());
        CHECK(sr.outputPath == out);
        CHECK(sr.format == "png");
        CHECK(sr.qualityUsed == 0);
        CHECK(sr.compressionUsed == 6);
        CHECK(sr.width == 80 && sr.height == 120);
        CHECK(sr.bytes > 0);
        CHECK(QFileInfo(out).size() == sr.bytes);
        CHECK(QFileInfo::exists(out));

        const QImage rd = IO::decodeFull(out);
        CHECK(!rd.isNull());
        CHECK(rd.size() == QSize(80, 120));
        CHECK(rd.format() == QImage::Format_RGB888);
        CHECK(sameRgbBytes(rd, expectedFull));

        const MetaSummary m = inspectJpeg(out);
        CHECK(m.ok);
        CHECK(m.orientation == 1);
        CHECK(m.pxW == 80 && m.pxH == 120);
        CHECK(m.imgW == 80 && m.imgH == 120);
        CHECK(!m.hasThumbKey);
        CHECK(m.title.contains("Test Title"));
        CHECK(m.caption == "Test Caption");
        CHECK(IO::readOrientation(out) == 1);
        int ori = 9;
        const ExifInfo info = IO::readExif(out, &ori);
        CHECK(ori == 1);
        CHECK(info.camera == "TestCam X100");
        CHECK(info.exposure == "1/250 s");
        CHECK(info.aperture == "f/2.8");
        CHECK(info.iso == "ISO 400");
        CHECK(info.focal == "35 mm");
        CHECK(info.lens == "TestLens 50mm");
        CHECK(info.dateTime == "2024:05:12 14:30:45");
    }

    // PNG compression level is honoured (0 = fastest/largest, 9 = smallest),
    // -1 defaults to 6 and targetSizeKb is ignored for lossless output.
    {
        ExportOptions o0;
        o0.format = "png";
        o0.compression = 0;
        ExportOptions o9;
        o9.format = "png";
        o9.compression = 9;
        ExportOptions od;
        od.format = "png";
        od.compression = -1;
        od.targetSizeKb = 1;
        const QString p0 = dir.filePath("c0.png");
        const QString p9 = dir.filePath("c9.png");
        const QString pd = dir.filePath("cd.png");
        const SaveResult r0 = IO::exportEditedWithOptions(fixture, edit, o0, p0);
        const SaveResult r9 = IO::exportEditedWithOptions(fixture, edit, o9, p9);
        const SaveResult rd = IO::exportEditedWithOptions(fixture, edit, od, pd);
        CHECK(r0.ok && r9.ok && rd.ok);
        CHECK(r0.compressionUsed == 0);
        CHECK(r9.compressionUsed == 9);
        CHECK(rd.compressionUsed == 6);
        CHECK(rd.qualityUsed == 0);
        CHECK(r9.bytes > 0 && r0.bytes > 0);
        CHECK(r9.bytes < r0.bytes);
        CHECK(sameRgbBytes(IO::decodeFull(p0), expectedFull));
        CHECK(sameRgbBytes(IO::decodeFull(p9), expectedFull));
        CHECK(rd.bytes > 1024);
    }

    // maxLongEdge resize (80x120 -> 40x60), smooth scaling + grainScale floor;
    // never upscales when the limit exceeds the full output long edge.
    {
        ExportOptions opt;
        opt.format = "png";
        opt.compression = 6;
        opt.maxLongEdge = 60;
        const QString out = dir.filePath("resize60.png");
        const SaveResult sr = IO::exportEditedWithOptions(fixture, edit, opt, out);
        CHECK(sr.ok);
        CHECK(sr.width == 40 && sr.height == 60);
        CHECK(sr.format == "png");
        const QImage rd = IO::decodeFull(out);
        CHECK(rd.size() == QSize(40, 60));
        const Avg a = averageRgb(rd);
        CHECK(a.r + a.g + a.b > 30.0);

        const QImage base = IO::decodeFull(fixture);
        const QImage geom = IP::applyGeometry(base, edit, true);
        const QImage scaled = geom.scaled(40, 60, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        const QImage expected = IP::applyColor(scaled, edit, 0.5);
        CHECK(sameRgbBytes(rd, expected));

        ExportOptions bigOpt = opt;
        bigOpt.maxLongEdge = 500;
        const QString big = dir.filePath("resize500.png");
        const SaveResult srb = IO::exportEditedWithOptions(fixture, edit, bigOpt, big);
        CHECK(srb.ok);
        CHECK(srb.width == 80 && srb.height == 120);
        CHECK(IO::decodeFull(big).size() == QSize(80, 120));
    }

    // Moriyama BW export resized: grayscale, grainScale matches pipeline.
    {
        EditParams bw = edit;
        bw.bw = true;
        bw.bwGrain = 20;
        bw.bwGrainSize = 35;
        ExportOptions opt;
        opt.format = "png";
        opt.compression = 6;
        opt.maxLongEdge = 60;
        const QString out = dir.filePath("bw60.png");
        const SaveResult sr = IO::exportEditedWithOptions(fixture, bw, opt, out);
        CHECK(sr.ok);
        CHECK(sr.width == 40 && sr.height == 60);
        const QImage rd = IO::decodeFull(out);
        CHECK(isGrayscaleImage(rd, 0));
        const Avg a = averageRgb(rd);
        CHECK(a.r > 5.0 && a.r < 250.0);
        const QImage base = IO::decodeFull(fixture);
        const QImage geom = IP::applyGeometry(base, bw, true);
        const QImage scaled = geom.scaled(40, 60, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        const QImage expected = IP::applyColor(scaled, bw, 0.5);
        CHECK(sameRgbBytes(rd, expected));
        CHECK(IO::readExif(out).camera == "TestCam X100");
        CHECK(inspectJpeg(out).orientation == 1);
    }

    // WebP export (conditional on Qt writer plugin).
    if (!IO::isWritableExportFormat("webp")) {
        std::printf("   (webp writer unavailable; skipped)\n");
    } else {
        ExportOptions opt;
        opt.format = "webp";
        opt.quality = 85;
        const QString out = dir.filePath("export.webp");
        const SaveResult sr = IO::exportEditedWithOptions(fixture, edit, opt, out);
        CHECK(sr.ok);
        CHECK(sr.error.isEmpty());
        CHECK(sr.format == "webp");
        CHECK(sr.qualityUsed == 85);
        CHECK(sr.compressionUsed == -1);
        CHECK(sr.width == 80 && sr.height == 120);
        CHECK(sr.bytes == QFileInfo(out).size() && sr.bytes > 0);
        const QImage rd = IO::decodeFull(out);
        CHECK(rd.size() == QSize(80, 120));
        const Avg got = averageRgb(rd);
        const Avg want = averageRgb(expectedFull);
        CHECK(std::abs(got.r - want.r) < 12.0);
        CHECK(std::abs(got.g - want.g) < 12.0);
        CHECK(std::abs(got.b - want.b) < 14.0);
        const MetaSummary m = inspectJpeg(out);
        CHECK(m.ok);
        CHECK(m.orientation == 1);
        CHECK(m.pxW == 80 && m.pxH == 120);
        CHECK(m.imgW == 80 && m.imgH == 120);
        CHECK(!m.hasThumbKey);
        CHECK(m.title.contains("Test Title"));
        // IPTC is not part of the WebP container; Exiv2 keeps EXIF/XMP.
        CHECK(IO::readOrientation(out) == 1);
        int ori = 9;
        const ExifInfo info = IO::readExif(out, &ori);
        CHECK(ori == 1);
        CHECK(info.camera == "TestCam X100");
        CHECK(info.lens == "TestLens 50mm");
    }

    // TIFF export (conditional on Qt writer plugin).
    if (!IO::isWritableExportFormat("tif")) {
        std::printf("   (tiff writer unavailable; skipped)\n");
    } else {
        ExportOptions opt;
        opt.format = "tif";
        opt.compression = 5; // ignored: default TIFF writer is lossless
        opt.targetSizeKb = 1; // ignored for lossless formats
        const QString out = dir.filePath("export.tif");
        const SaveResult sr = IO::exportEditedWithOptions(fixture, edit, opt, out);
        CHECK(sr.ok);
        CHECK(sr.error.isEmpty());
        CHECK(sr.format == "tif");
        CHECK(sr.qualityUsed == 0);
        CHECK(sr.compressionUsed == -1);
        CHECK(sr.width == 80 && sr.height == 120);
        CHECK(sr.bytes == QFileInfo(out).size() && sr.bytes > 0);
        const QImage rd = IO::decodeFull(out);
        CHECK(rd.size() == QSize(80, 120));
        CHECK(sameRgbBytes(rd, expectedFull));
        const MetaSummary m = inspectJpeg(out);
        CHECK(m.ok);
        CHECK(m.orientation == 1);
        CHECK(m.pxW == 80 && m.pxH == 120);
        CHECK(m.imgW == 80 && m.imgH == 120);
        CHECK(!m.hasThumbKey);
        CHECK(m.title.contains("Test Title"));
        CHECK(m.caption == "Test Caption");
        CHECK(IO::readOrientation(out) == 1);
        const ExifInfo info = IO::readExif(out);
        CHECK(info.camera == "TestCam X100");
    }

    // Format alias + quality clamping through options.
    {
        ExportOptions opt;
        opt.format = "JPEG";
        opt.quality = 150;
        const QString out = dir.filePath("alias.jpg");
        const SaveResult sr = IO::exportEditedWithOptions(fixture, edit, opt, out);
        CHECK(sr.ok);
        CHECK(sr.format == "jpg");
        CHECK(sr.qualityUsed == 100);
        CHECK(sr.compressionUsed == -1);
        CHECK(IO::decodeFull(out).size() == QSize(80, 120));
    }

    // exportEdited wrapper is byte-identical to exportEditedWithOptions jpg.
    {
        const QString oldOut = dir.filePath("wrapper_old.jpg");
        const QString newOut = dir.filePath("wrapper_new.jpg");
        const SaveResult oldSr = IO::exportEdited(fixture, edit, 87, oldOut);
        ExportOptions opt;
        opt.format = "jpg";
        opt.quality = 87;
        const SaveResult newSr = IO::exportEditedWithOptions(fixture, edit, opt, newOut);
        CHECK(oldSr.ok && newSr.ok);
        CHECK(oldSr.width == 80 && oldSr.height == 120);
        CHECK(newSr.format == "jpg");
        CHECK(newSr.qualityUsed == 87);
        CHECK(newSr.compressionUsed == -1);
        QFile f1(oldOut);
        QFile f2(newOut);
        CHECK(f1.open(QIODevice::ReadOnly) && f2.open(QIODevice::ReadOnly));
        CHECK(f1.readAll() == f2.readAll());
        const MetaSummary jm = inspectJpeg(newOut);
        CHECK(jm.ok && jm.orientation == 1);
        CHECK(jm.pxW == 80 && jm.pxH == 120);
        CHECK(jm.imgW == 80 && jm.imgH == 120);
        CHECK(!jm.hasThumbKey);
        CHECK(jm.title.contains("Test Title") && jm.caption == "Test Caption");
        CHECK(IO::readExif(newOut).camera == "TestCam X100");

        const QString clampedOut = dir.filePath("wrapper_clamped.jpg");
        const SaveResult c = IO::exportEdited(fixture, edit, 200, clampedOut);
        CHECK(c.ok);
        CHECK(IO::decodeFull(clampedOut).size() == QSize(80, 120));
    }

    // Target file size (JPEG always, WebP when available).
    {
        const QString bigSrc = dir.filePath("big.jpg");
        CHECK(writeJpegRgb(bigSrc, makeNoiseGradient(360, 270), 98));
        CHECK(addRichMetadata(bigSrc, thumb, 1));
        EditParams p;
        p.brightness = 5;
        p.shadows = 15;
        p.highlights = -10;

        auto exportWith = [&](const QString& format, int quality, int target, const QString& name) {
            ExportOptions o;
            o.format = format;
            o.quality = quality;
            o.targetSizeKb = target;
            return IO::exportEditedWithOptions(bigSrc, p, o, dir.filePath(name));
        };

        const SaveResult j92 = exportWith("jpg", 92, 0, "big_q92.jpg");
        const SaveResult j30 = exportWith("jpg", 30, 0, "big_q30.jpg");
        CHECK(j92.ok && j30.ok);
        CHECK(j92.qualityUsed == 92);
        CHECK(j30.qualityUsed == 30);
        CHECK(j92.bytes > j30.bytes + 4096);
        if (j92.bytes > j30.bytes + 4096) {
            const qint64 mid = (j92.bytes + j30.bytes) / 2;
            int targetKb = static_cast<int>(mid / 1024);
            while (targetKb > 1 && qint64(targetKb) * 1024 >= j92.bytes)
                --targetKb;
            while (qint64(targetKb + 1) * 1024 <= j30.bytes)
                ++targetKb;
            const qint64 targetBytes = static_cast<qint64>(targetKb) * 1024;
            CHECK(targetBytes >= j30.bytes);
            CHECK(targetBytes < j92.bytes);

            const SaveResult fit = exportWith("jpg", 92, targetKb, "big_fit.jpg");
            CHECK(fit.ok);
            CHECK(fit.error.isEmpty());
            CHECK(fit.format == "jpg");
            CHECK(fit.qualityUsed >= 10 && fit.qualityUsed < 92);
            CHECK(fit.width == 360 && fit.height == 270);
            CHECK(fit.bytes <= targetBytes);
            CHECK(fit.bytes == QFileInfo(fit.outputPath).size());
            CHECK(IO::decodeFull(fit.outputPath).size() == QSize(360, 270));
            const MetaSummary fm = inspectJpeg(fit.outputPath);
            CHECK(fm.ok);
            CHECK(fm.orientation == 1);
            CHECK(fm.pxW == 360 && fm.pxH == 270);
            CHECK(fm.imgW == 360 && fm.imgH == 270);
            CHECK(!fm.hasThumbKey);
            CHECK(fm.title.contains("Test Title"));
            CHECK(fm.caption == "Test Caption");
            CHECK(IO::readExif(fit.outputPath).camera == "TestCam X100");
            std::printf("   JPEG target %d KB: q92=%lld B q30=%lld B -> q%d=%lld B\n",
                        targetKb, static_cast<long long>(j92.bytes), static_cast<long long>(j30.bytes),
                        fit.qualityUsed, static_cast<long long>(fit.bytes));

            // Impossible target: still succeeds at q=10, reporting q=10.
            const SaveResult tiny = exportWith("jpg", 92, 1, "big_tiny.jpg");
            CHECK(tiny.ok);
            CHECK(tiny.qualityUsed == 10);
            CHECK(tiny.bytes > 0);
            CHECK(IO::decodeFull(tiny.outputPath).size() == QSize(360, 270));
        }

        // Target larger than the chosen quality keeps the chosen quality.
        {
            const SaveResult huge = exportWith("jpg", 80, 50000, "big_huge.jpg");
            CHECK(huge.ok);
            CHECK(huge.qualityUsed == 80);
        }

        if (IO::isWritableExportFormat("webp")) {
            const SaveResult w92 = exportWith("webp", 92, 0, "big_q92.webp");
            const SaveResult w30 = exportWith("webp", 30, 0, "big_q30.webp");
            CHECK(w92.ok && w30.ok);
            CHECK(w92.qualityUsed == 92 && w30.qualityUsed == 30);
            CHECK(w92.bytes > w30.bytes);
            if (w92.bytes > w30.bytes + 2048) {
                const qint64 mid = (w92.bytes + w30.bytes) / 2;
                int targetKb = static_cast<int>(mid / 1024);
                while (targetKb > 1 && qint64(targetKb) * 1024 >= w92.bytes)
                    --targetKb;
                while (qint64(targetKb + 1) * 1024 <= w30.bytes)
                    ++targetKb;
                const qint64 targetBytes = static_cast<qint64>(targetKb) * 1024;
                const SaveResult fit = exportWith("webp", 92, targetKb, "big_fit.webp");
                CHECK(fit.ok);
                CHECK(fit.format == "webp");
                CHECK(fit.qualityUsed >= 10 && fit.qualityUsed < 92);
                CHECK(fit.bytes <= targetBytes);
                CHECK(fit.bytes == QFileInfo(fit.outputPath).size());
                CHECK(IO::decodeFull(fit.outputPath).size() == QSize(360, 270));
                CHECK(inspectJpeg(fit.outputPath).orientation == 1);
                std::printf("   WebP target %d KB: q92=%lld B q30=%lld B -> q%d=%lld B\n",
                            targetKb, static_cast<long long>(w92.bytes), static_cast<long long>(w30.bytes),
                            fit.qualityUsed, static_cast<long long>(fit.bytes));
            }
        }
    }

    // In-place overwrite of a non-JPEG file: metadata read before replacement.
    {
        ExportOptions opt;
        opt.format = "png";
        opt.compression = 6;
        const QString out = dir.filePath("export.png");
        const QString inplace = dir.filePath("inplace.png");
        CHECK(QFile::copy(out, inplace));
        EditParams crop;
        crop.crop = QRectF(0.0, 0.0, 0.5, 0.5); // 40x60
        crop.highlights = 20;
        const SaveResult sr = IO::exportEditedWithOptions(inplace, crop, opt, inplace);
        CHECK(sr.ok);
        CHECK(sr.width == 40 && sr.height == 60);
        CHECK(IO::decodeFull(inplace).size() == QSize(40, 60));
        const MetaSummary m = inspectJpeg(inplace);
        CHECK(m.ok);
        CHECK(m.orientation == 1);
        CHECK(m.pxW == 40 && m.pxH == 60);
        CHECK(m.imgW == 40 && m.imgH == 60);
        CHECK(!m.hasThumbKey);
        CHECK(m.title.contains("Test Title"));
        CHECK(m.caption == "Test Caption");
        CHECK(IO::readExif(inplace).camera == "TestCam X100");
    }

    // Overwrite an existing file and preserve its permissions.
    {
        const QString existing = dir.filePath("existing.png");
        {
            QFile f(existing);
            CHECK(f.open(QIODevice::WriteOnly));
            f.write("old content");
        }
        CHECK(QFile::setPermissions(existing, QFileDevice::ReadOwner | QFileDevice::WriteOwner));
        ExportOptions opt;
        opt.format = "png";
        opt.compression = 6;
        EditParams p;
        p.crop = QRectF(0.0, 0.0, 0.5, 0.5);
        const SaveResult sr = IO::exportEditedWithOptions(fixture, p, opt, existing);
        CHECK(sr.ok);
        CHECK(sr.width == 40 && sr.height == 60);
        CHECK(IO::decodeFull(existing).size() == QSize(40, 60));
        const QFileDevice::Permissions perms = QFileInfo(existing).permissions();
        CHECK(perms.testFlag(QFileDevice::ReadOwner));
        CHECK(perms.testFlag(QFileDevice::WriteOwner));
        CHECK(!perms.testFlag(QFileDevice::ReadGroup));
        CHECK(!perms.testFlag(QFileDevice::ReadOther));
    }

    // Concurrent independent option exports (thread safety).
    {
        std::atomic<int> okCount{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < 3; ++t) {
            threads.emplace_back([&, t]() {
                ExportOptions opt;
                opt.format = (t % 2 == 0) ? QStringLiteral("png") : QStringLiteral("jpg");
                opt.quality = 85;
                opt.compression = 6;
                const QString out = dir.filePath(QStringLiteral("thread_export_%1.%2").arg(t).arg(opt.format));
                EditParams p;
                p.brightness = 10 + t * 5;
                p.shadows = 20;
                p.highlights = -15;
                const SaveResult sr = IO::exportEditedWithOptions(fixture, p, opt, out);
                if (!sr.ok || sr.width != 80 || sr.height != 120)
                    return;
                if (IO::readExif(out).camera != "TestCam X100" || IO::readOrientation(out) != 1)
                    return;
                if (IO::decodeFull(out).size() != QSize(80, 120))
                    return;
                ++okCount;
            });
        }
        for (auto& th : threads)
            th.join();
        CHECK(okCount.load() == 3);
    }

    // Error paths and cleanup: no partial outputs or temp leftovers.
    {
        const QString never = dir.filePath("never.png");
        ExportOptions badFmt;
        badFmt.format = "bmp";
        SaveResult sr = IO::exportEditedWithOptions(fixture, edit, badFmt, never);
        CHECK(!sr.ok && !sr.error.isEmpty());
        CHECK(!QFileInfo::exists(never));

        ExportOptions good;
        good.format = "png";
        sr = IO::exportEditedWithOptions(fixture, edit, good, dir.filePath("no_such_dir/out.png"));
        CHECK(!sr.ok && !sr.error.isEmpty());
        CHECK(!QFileInfo::exists(dir.filePath("no_such_dir/out.png")));
        sr = IO::exportEditedWithOptions(fixture, edit, good, dir.path());
        CHECK(!sr.ok && !sr.error.isEmpty());
        sr = IO::exportEditedWithOptions(dir.filePath("missing_source.jpg"), edit, good,
                                         dir.filePath("never_source.png"));
        CHECK(!sr.ok && !sr.error.isEmpty());
        CHECK(!QFileInfo::exists(dir.filePath("never_source.png")));

        const QDir d(dir.path());
        const QStringList leftovers = d.entryList(
            QStringList() << QStringLiteral(".cf-export-*") << QStringLiteral(".cf-probe-*"),
            QDir::Files | QDir::Hidden);
        CHECK(leftovers.isEmpty());
        if (!leftovers.isEmpty())
            std::printf("   leftovers: %s\n", leftovers.join(", ").toUtf8().constData());
    }
}

static char classifyColor(const QColor& c)
{
    const bool r = c.red() > 150;
    const bool g = c.green() > 150;
    const bool b = c.blue() > 150;
    if (r && g && !b)
        return 'Y';
    if (r && !g && !b)
        return 'R';
    if (!r && g && !b)
        return 'G';
    if (!r && !g && b)
        return 'B';
    return '?';
}

static void testExifOrientations()
{
    section("EXIF orientation 1..8 (pixel mapping)");
    QTemporaryDir dir;
    CHECK(dir.isValid());
    // Expected quadrant layout [TL, TR, BL, BR] after applying each orientation
    // to a raw image whose quadrants are TL red, TR green, BL blue, BR yellow.
    const char expected[9][4] = {
        {'?', '?', '?', '?'}, // 0 unused
        {'R', 'G', 'B', 'Y'}, // 1 identity
        {'G', 'R', 'Y', 'B'}, // 2 mirror horizontal
        {'Y', 'B', 'G', 'R'}, // 3 rotate 180
        {'B', 'Y', 'R', 'G'}, // 4 mirror vertical
        {'R', 'B', 'G', 'Y'}, // 5 transpose
        {'B', 'R', 'Y', 'G'}, // 6 rotate 90 CW
        {'Y', 'G', 'B', 'R'}, // 7 transverse
        {'G', 'Y', 'R', 'B'}, // 8 rotate 90 CCW
    };
    for (int ori = 1; ori <= 8; ++ori) {
        const QString p = dir.filePath(QStringLiteral("ori_%1.jpg").arg(ori));
        CHECK(writeJpegRgb(p, makeQuadrants(80, 40), 98));
        try {
            auto img = Exiv2::ImageFactory::open(QFile::encodeName(p).toStdString());
            img->readMetadata();
            img->exifData()["Exif.Image.Orientation"] = static_cast<uint16_t>(ori);
            img->writeMetadata();
        } catch (const std::exception& e) {
            std::fprintf(stderr, "orientation metadata error: %s\n", e.what());
            CHECK(false);
        }
        int oriOut = 0;
        const QImage full = IO::decodeFull(p, nullptr, &oriOut);
        CHECK(oriOut == ori);
        const bool swap = ori >= 5;
        const QSize want(swap ? 40 : 80, swap ? 80 : 40);
        CHECK(full.size() == want);
        if (full.size() == want) {
            const int cw = want.width() / 4, ch = want.height() / 4;
            const char q0 = classifyColor(px(full, cw, ch));
            const char q1 = classifyColor(px(full, want.width() - cw, ch));
            const char q2 = classifyColor(px(full, cw, want.height() - ch));
            const char q3 = classifyColor(px(full, want.width() - cw, want.height() - ch));
            if (q0 != expected[ori][0] || q1 != expected[ori][1] || q2 != expected[ori][2] || q3 != expected[ori][3]) {
                std::fprintf(stderr, "   orientation %d got %c%c%c%c expected %c%c%c%c\n", ori, q0, q1, q2, q3,
                             expected[ori][0], expected[ori][1], expected[ori][2], expected[ori][3]);
            }
            CHECK(q0 == expected[ori][0] && q1 == expected[ori][1] && q2 == expected[ori][2] && q3 == expected[ori][3]);
        }
        const LoadedFrame f = IO::loadProxy(p, 0);
        CHECK(f.ok);
        CHECK(f.orientation == ori);
        CHECK(f.originalWidth == want.width() && f.originalHeight == want.height());
        CHECK(f.proxy.size() == want);
        if (f.ok && f.proxy.size() == want) {
            const int cw = want.width() / 4, ch = want.height() / 4;
            CHECK(classifyColor(px(f.proxy, cw, ch)) == expected[ori][0]);
            CHECK(classifyColor(px(f.proxy, want.width() - cw, ch)) == expected[ori][1]);
            CHECK(classifyColor(px(f.proxy, cw, want.height() - ch)) == expected[ori][2]);
            CHECK(classifyColor(px(f.proxy, want.width() - cw, want.height() - ch)) == expected[ori][3]);
        }
    }
}

static void testNonJpegAndCorrupt()
{
    section("PNG / BMP / WebP / grayscale / CMYK / corrupt files");
    QTemporaryDir dir;
    CHECK(dir.isValid());

    // PNG: lossless pixels, scaled proxy, original dims.
    {
        const QImage pngSrc = makeGradient(100, 50);
        const QString pngPath = dir.filePath("test.png");
        CHECK(pngSrc.save(pngPath, "PNG"));

        const LoadedFrame f = IO::loadProxy(pngPath, 25);
        CHECK(f.ok);
        CHECK(f.error.isEmpty());
        CHECK(f.orientation == 1);
        CHECK(f.originalWidth == 100 && f.originalHeight == 50);
        CHECK(f.proxy.size() == QSize(25, 13));
        CHECK(f.proxy.format() == QImage::Format_RGB888);
        CHECK(std::max(f.proxy.width(), f.proxy.height()) <= 25);
        CHECK(f.exif.isEmpty());

        const QImage full = IO::decodeFull(pngPath);
        CHECK(full.size() == QSize(100, 50));
        CHECK(full.format() == QImage::Format_RGB888);
        CHECK(sameRgbBytes(full, pngSrc)); // PNG is lossless

        const QImage scaled = IO::decodeScaled(pngPath, 25);
        CHECK(scaled.size() == QSize(25, 13));
        const QImage big = IO::decodeScaled(pngPath, 1000);
        CHECK(big.size() == QSize(100, 50));
        CHECK(sameRgbBytes(big, pngSrc));
    }

    // PNG with EXIF orientation 6 (Qt's PNG handler ignores autoTransform).
    {
        const QString pngPath = dir.filePath("oriented.png");
        CHECK(makeQuadrants(60, 40).save(pngPath, "PNG"));
        try {
            auto im = Exiv2::ImageFactory::open(pngPath.toStdString());
            im->readMetadata();
            im->exifData()["Exif.Image.Orientation"] = static_cast<uint16_t>(6);
            im->writeMetadata();
        } catch (const std::exception& e) {
            std::fprintf(stderr, "PNG exif write failed: %s\n", e.what());
            CHECK(false);
        }
        CHECK(IO::readOrientation(pngPath) == 6);
        const LoadedFrame f = IO::loadProxy(pngPath, 0);
        CHECK(f.ok);
        CHECK(f.orientation == 6);
        CHECK(f.originalWidth == 40 && f.originalHeight == 60); // raw 60x40 rotated
        CHECK(f.proxy.size() == QSize(40, 60));
        const QColor tl = px(f.proxy, 5, 5);
        CHECK(tl.blue() > 180 && tl.red() < 70); // blue quadrant moved to top-left
        const QColor tr = px(f.proxy, 35, 5);
        CHECK(tr.red() > 170 && tr.green() < 70);
        const QImage scaled = IO::decodeScaled(pngPath, 30);
        CHECK(scaled.size() == QSize(20, 30));
        CHECK(px(scaled, 2, 2).blue() > 170 && px(scaled, 2, 2).red() < 80);
        int ori = 0;
        const QImage full = IO::decodeFull(pngPath, nullptr, &ori);
        CHECK(ori == 6);
        CHECK(full.size() == QSize(40, 60));
        CHECK(px(full, 5, 5).blue() > 180 && px(full, 5, 5).red() < 70);
    }

    // BMP.
    {
        const QImage bmpSrc = makeQuadrants(40, 30);
        const QString bmpPath = dir.filePath("test.bmp");
        CHECK(bmpSrc.save(bmpPath, "BMP"));
        const LoadedFrame f = IO::loadProxy(bmpPath, 20);
        CHECK(f.ok);
        CHECK(f.originalWidth == 40 && f.originalHeight == 30);
        CHECK(std::max(f.proxy.width(), f.proxy.height()) <= 20);
        CHECK(f.proxy.format() == QImage::Format_RGB888);
        const QImage full = IO::decodeFull(bmpPath);
        CHECK(full.size() == QSize(40, 30));
        CHECK(sameRgbBytes(full, bmpSrc));
    }

    // WebP (optional plugin).
    {
        const QImage webpSrc = makeGradient(64, 48);
        const QString webpPath = dir.filePath("test.webp");
        QImageWriter writer(webpPath, "webp");
        if (writer.canWrite() || QImageWriter::supportedImageFormats().contains("webp")) {
            CHECK(webpSrc.save(webpPath, "webp", 92));
            const LoadedFrame f = IO::loadProxy(webpPath, 32);
            CHECK(f.ok);
            CHECK(f.originalWidth == 64 && f.originalHeight == 48);
            CHECK(f.proxy.format() == QImage::Format_RGB888);
            CHECK(std::max(f.proxy.width(), f.proxy.height()) <= 32);
            CHECK(f.proxy.size() == QSize(32, 24));
            const QImage full = IO::decodeFull(webpPath);
            CHECK(full.size() == QSize(64, 48));
            const Avg a = averageRgb(full);
            const Avg b = averageRgb(webpSrc);
            CHECK(std::abs(a.r - b.r) < 6 && std::abs(a.g - b.g) < 6 && std::abs(a.b - b.b) < 8);
        } else {
            std::printf("   (webp plugin not available; skipped)\n");
        }
    }

    // Grayscale JPEG converts to RGB888 with equal channels.
    {
        const QString grayPath = dir.filePath("gray.jpg");
        CHECK(writeJpegGray(grayPath, 64, 48));
        QString err;
        const QImage img = IO::decodeScaled(grayPath, 32, &err);
        CHECK(err.isEmpty());
        CHECK(img.format() == QImage::Format_RGB888);
        CHECK(img.size() == QSize(32, 24));
        CHECK(isGrayscaleImage(img, 0));
        const int left = px(img, 2, 12).red();
        const int right = px(img, 29, 12).red();
        CHECK(left < right);
        CHECK(left >= 15 && right <= 235);
        const LoadedFrame f = IO::loadProxy(grayPath, 1000);
        CHECK(f.ok);
        CHECK(f.originalWidth == 64 && f.originalHeight == 48);
        CHECK(f.proxy.size() == QSize(64, 48));
        CHECK(isGrayscaleImage(f.proxy, 0));
    }

    // CMYK (Adobe inverted, plain, and YCCK) convert to RGB888.
    {
        const int W = 8, H = 8;
        auto build = [&](const unsigned char table[8][4]) {
            std::vector<unsigned char> data(static_cast<size_t>(W * H * 4));
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x)
                    for (int c = 0; c < 4; ++c)
                        data[(static_cast<size_t>(y) * W + x) * 4 + c] = table[x][c];
            return data;
        };
        auto checkColors = [&](const QImage& img, const char* label) {
            CHECK(img.format() == QImage::Format_RGB888);
            CHECK(img.size() == QSize(W, H));
            auto chk = [&](int x, int rMin, int rMax, int gMin, int gMax, int bMin, int bMax) {
                const QColor q = px(img, x, 0);
                const bool ok = q.red() >= rMin && q.red() <= rMax && q.green() >= gMin && q.green() <= gMax
                    && q.blue() >= bMin && q.blue() <= bMax;
                if (!ok)
                    std::fprintf(stderr, "   %s pixel %d = (%d,%d,%d)\n", label, x, q.red(), q.green(), q.blue());
                CHECK(ok);
            };
            chk(0, 235, 255, 235, 255, 235, 255); // white
            chk(1, 0, 22, 0, 22, 0, 22);          // black
            chk(2, 220, 255, 0, 40, 0, 40);       // red
            chk(3, 0, 40, 220, 255, 0, 40);       // green
            chk(4, 0, 40, 0, 40, 220, 255);       // blue
            chk(5, 215, 255, 215, 255, 0, 45);    // yellow
            chk(6, 0, 40, 215, 255, 215, 255);    // cyan
            chk(7, 105, 150, 105, 150, 105, 150); // gray
        };

        // Adobe convention: inverted, 255 = no ink.
        const unsigned char adobeTable[8][4] = {
            {255, 255, 255, 255}, // white
            {0, 0, 0, 0},         // black
            {255, 0, 0, 255},     // red
            {0, 255, 0, 255},     // green
            {0, 0, 255, 255},     // blue
            {255, 255, 0, 255},   // yellow
            {0, 255, 255, 255},   // cyan
            {128, 128, 128, 255}, // gray
        };
        // Plain convention: 0 = no ink.
        const unsigned char plainTable[8][4] = {
            {0, 0, 0, 0},         // white
            {0, 0, 0, 255},       // black
            {0, 255, 255, 0},     // red
            {255, 0, 255, 0},     // green
            {255, 255, 0, 0},     // blue
            {0, 0, 255, 0},       // yellow
            {255, 0, 0, 0},       // cyan
            {127, 127, 127, 0},   // gray
        };

        const QString adobePath = dir.filePath("cmyk_adobe.jpg");
        const QString plainPath = dir.filePath("cmyk_plain.jpg");
        const QString ycckPath = dir.filePath("ycck_adobe.jpg");
        CHECK(writeJpegCmyk(adobePath, W, H, build(adobeTable), true, false));
        CHECK(writeJpegCmyk(plainPath, W, H, build(plainTable), false, false));
        CHECK(writeJpegCmyk(ycckPath, W, H, build(adobeTable), true, true));

        QString err;
        const QImage a = IO::decodeFull(adobePath, &err);
        CHECK(err.isEmpty());
        checkColors(a, "adobe-cmyk");
        const QImage p = IO::decodeFull(plainPath, &err);
        CHECK(err.isEmpty());
        checkColors(p, "plain-cmyk");
        const QImage y = IO::decodeFull(ycckPath, &err);
        CHECK(err.isEmpty());
        checkColors(y, "adobe-ycck");
        // loadProxy works with CMYK sources too.
        const LoadedFrame f = IO::loadProxy(adobePath, 16);
        CHECK(f.ok);
        CHECK(f.proxy.size() == QSize(W, H));
        CHECK(f.proxy.format() == QImage::Format_RGB888);
        CHECK(px(f.proxy, 0, 0).red() >= 230);
    }

    // Corrupt / truncated / non-image files fail cleanly.
    {
        const QByteArray valid = [&]() {
            const QString p = dir.filePath("valid_for_trunc.jpg");
            writeJpegRgb(p, makeGradient(200, 150), 90);
            QFile f(p);
            if (!f.open(QIODevice::ReadOnly))
                return QByteArray();
            return f.readAll();
        }();
        CHECK(valid.size() > 1000);

        const QString garbage = dir.filePath("corrupt_garbage.jpg");
        {
            QFile f(garbage);
            CHECK(f.open(QIODevice::WriteOnly));
            const unsigned char head[] = {0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 'J', 'F', 'I', 'F', 0, 1, 1, 0, 0, 1, 0, 1, 0, 0};
            f.write(reinterpret_cast<const char*>(head), sizeof(head));
            f.write("garbage garbage garbage garbage garbage garbage");
        }
        const QString truncated = dir.filePath("corrupt_truncated.jpg");
        {
            QFile f(truncated);
            CHECK(f.open(QIODevice::WriteOnly));
            f.write(valid.left(valid.size() / 2));
        }
        const QString headerOnly = dir.filePath("corrupt_header.jpg");
        {
            QFile f(headerOnly);
            CHECK(f.open(QIODevice::WriteOnly));
            f.write(valid.left(30));
        }
        const QString notImage = dir.filePath("not_image.jpg");
        {
            QFile f(notImage);
            CHECK(f.open(QIODevice::WriteOnly));
            f.write("hello, this is text, not an image at all\n");
        }
        const QString emptyFile = dir.filePath("empty.jpg");
        {
            QFile f(emptyFile);
            CHECK(f.open(QIODevice::WriteOnly));
        }

        for (const QString& bad : {garbage, truncated, headerOnly, notImage, emptyFile, dir.filePath("nope.jpg")}) {
            QString err;
            const QImage img = IO::decodeScaled(bad, 128, &err);
            CHECK(img.isNull());
            CHECK(!err.isEmpty());
            QString err2;
            CHECK(IO::decodeFull(bad, &err2).isNull());
            CHECK(!err2.isEmpty());
            const LoadedFrame f = IO::loadProxy(bad, 128);
            CHECK(!f.ok);
            CHECK(!f.error.isEmpty());
            CHECK(f.proxy.isNull());
            CHECK(IO::readOrientation(bad) == 1);
            CHECK(IO::readExif(bad).isEmpty());
        }
    }
}

// ---------------------------------------------------------------------------
// Colour controls, defringe and chroma denoise
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// DNG / LibRaw support
// ---------------------------------------------------------------------------

static void testDngSupport()
{
    section("DNG / LibRaw support (preview, half/full decode, EXIF, read-only export)");
    QTemporaryDir dir;
    CHECK(dir.isValid());

    // Minimal uncompressed RGGB 16-bit DNG writer used as a self-contained
    // fixture (no external raw files are required by the test suite).
    auto writeDng = [&dir](const QString& name, int w, int h, int orientation,
                           bool withPreview, bool withExif) -> QString {
        const QString path = dir.filePath(name);
        struct Entry { quint16 tag; quint16 type; quint32 count; QByteArray bytes; };
        auto u16 = [](quint16 v) { QByteArray b; b.append(char(v & 0xff)); b.append(char((v >> 8) & 0xff)); return b; };
        auto u32 = [](quint32 v) { QByteArray b; for (int i = 0; i < 4; ++i) b.append(char((v >> (8 * i)) & 0xff)); return b; };
        auto shorts = [&](const std::initializer_list<quint16>& vals) {
            QByteArray b;
            for (quint16 v : vals) b.append(u16(v));
            return b;
        };
        auto longs = [&](const std::initializer_list<quint32>& vals) {
            QByteArray b;
            for (quint32 v : vals) b.append(u32(v));
            return b;
        };
        auto ascii = [](const char* t) { return QByteArray(t) + '\0'; };

        QByteArray raw;
        raw.reserve(w * h * 2);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                int r, g, b;
                if (y < h / 2 && x < w / 2) { r = 220; g = 40; b = 30; }
                else if (y < h / 2) { r = 30; g = 210; b = 50; }
                else if (x < w / 2) { r = 30; g = 50; b = 220; }
                else { r = 230; g = 210; b = 40; }
                int v;
                if ((y & 1) == 0 && (x & 1) == 0) v = r;
                else if ((y & 1) == 1 && (x & 1) == 1) v = b;
                else v = g;
                raw.append(u16(static_cast<quint16>(v * 257)));
            }
        }

        QList<Entry> ifd0;
        ifd0.append({254, 4, 1, u32(0)});
        ifd0.append({256, 4, 1, u32(w)});
        ifd0.append({257, 4, 1, u32(h)});
        ifd0.append({258, 3, 1, u16(16)});
        ifd0.append({259, 3, 1, u16(1)});
        ifd0.append({262, 3, 1, u16(32803)});
        ifd0.append({271, 2, 6, ascii("RICOH")});
        ifd0.append({272, 2, 13, ascii("Caplio GX100")});
        ifd0.append({273, 4, 1, QByteArray()}); // strip offset patched below
        ifd0.append({274, 3, 1, u16(static_cast<quint16>(orientation))});
        ifd0.append({277, 3, 1, u16(1)});
        ifd0.append({278, 4, 1, u32(h)});
        ifd0.append({279, 4, 1, u32(raw.size())});
        ifd0.append({284, 3, 1, u16(1)});
        ifd0.append({33421, 3, 2, shorts({2, 2})});
        ifd0.append({33422, 1, 4, QByteArray::fromHex("00010102")});
        ifd0.append({50706, 1, 4, QByteArray::fromHex("01040000")});
        ifd0.append({50707, 1, 4, QByteArray::fromHex("01010000")});
        ifd0.append({50708, 2, 20, ascii("Ricoh Caplio GX100")});
        ifd0.append({50710, 1, 3, QByteArray::fromHex("000102")});
        ifd0.append({50711, 3, 1, u16(1)});
        ifd0.append({50713, 3, 2, shorts({1, 1})});
        ifd0.append({50714, 5, 1, longs({0, 1})});
        ifd0.append({50717, 4, 1, u32(65535)});
        ifd0.append({50719, 3, 2, shorts({0, 0})});
        ifd0.append({50720, 3, 2, shorts({static_cast<quint16>(w), static_cast<quint16>(h)})});
        QByteArray colorMatrix;
        const qint32 cm[18] = {10000, 1, 0, 1, 0, 1, 0, 1, 10000, 1, 0, 1, 0, 1, 0, 1, 10000, 1};
        for (qint32 v : cm) colorMatrix.append(u32(static_cast<quint32>(v)));
        ifd0.append({50721, 10, 9, colorMatrix});
        ifd0.append({50728, 5, 3, longs({1, 1, 1, 1, 1, 1})});
        ifd0.append({50778, 3, 1, u16(21)});
        std::sort(ifd0.begin(), ifd0.end(), [](const Entry& a, const Entry& b) { return a.tag < b.tag; });

        QByteArray previewJpeg;
        int pw = 0, ph = 0;
        if (withPreview) {
            const QString pjpg = dir.filePath(QStringLiteral("dng_preview.jpg"));
            writeJpegRgb(pjpg, makeFlat(80, 60, 240, 20, 220), 92);
            QFile pf(pjpg);
            if (pf.open(QIODevice::ReadOnly))
                previewJpeg = pf.readAll();
            pw = 80;
            ph = 60;
        }
        QList<Entry> ifd1;
        if (!previewJpeg.isEmpty()) {
            ifd1.append({254, 4, 1, u32(1)});
            ifd1.append({256, 4, 1, u32(pw)});
            ifd1.append({257, 4, 1, u32(ph)});
            ifd1.append({258, 3, 3, shorts({8, 8, 8})});
            ifd1.append({259, 3, 1, u16(7)});
            ifd1.append({262, 3, 1, u16(6)});
            ifd1.append({273, 4, 1, QByteArray()}); // patched below
            ifd1.append({274, 3, 1, u16(1)});
            ifd1.append({277, 3, 1, u16(3)});
            ifd1.append({278, 4, 1, u32(ph)});
            ifd1.append({279, 4, 1, u32(previewJpeg.size())});
            ifd1.append({284, 3, 1, u16(1)});
            std::sort(ifd1.begin(), ifd1.end(), [](const Entry& a, const Entry& b) { return a.tag < b.tag; });
        }
        // Extra EXIF tags go into a minimal Exif IFD appended as a TIFF entry
        // by Exiv2 after writing the raw container (tested below).
        const quint32 ifd0Size = 2 + ifd0.size() * 12 + 4;
        const quint32 ifd1Size = ifd1.isEmpty() ? 0 : (2 + ifd1.size() * 12 + 4);
        const quint32 ifd0Off = 8;
        const quint32 ifd1Off = ifd0Off + ifd0Size;
        quint32 dataOff = ifd0Off + ifd0Size + ifd1Size;
        QByteArray extra;
        auto alloc = [&](const QByteArray& b, int align = 4) -> quint32 {
            while ((dataOff + extra.size()) % align != 0) extra.append('\0');
            const quint32 off = dataOff + static_cast<quint32>(extra.size());
            extra.append(b);
            return off;
        };
        const quint32 rawOff = alloc(raw, 4);
        const quint32 prevOff = previewJpeg.isEmpty() ? 0 : alloc(previewJpeg, 4);
        for (Entry& e : ifd0) if (e.tag == 273) e.bytes = u32(rawOff);
        for (Entry& e : ifd1) if (e.tag == 273) e.bytes = u32(prevOff);
        auto emitIfd = [&](const QList<Entry>& ifd, quint32 nextIfd) {
            QByteArray out = u16(static_cast<quint16>(ifd.size()));
            for (const Entry& e : ifd) {
                QByteArray value = e.bytes;
                if (value.size() <= 4) {
                    value.append(QByteArray(4 - value.size(), '\0'));
                } else {
                    const quint32 off = alloc(value, (e.type == 3 || e.type == 1) ? 2 : 4);
                    value = u32(off);
                }
                out.append(u16(e.tag));
                out.append(u16(e.type));
                out.append(u32(e.count));
                out.append(value);
            }
            out.append(u32(nextIfd));
            return out;
        };
        QByteArray out("II");
        out.append(u16(42));
        out.append(u32(ifd0Off));
        out.append(emitIfd(ifd0, ifd1.isEmpty() ? 0 : ifd1Off));
        if (!ifd1.isEmpty())
            out.append(emitIfd(ifd1, 0));
        out.append(extra);
        QFile f(path);
        CHECK(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(out);
        f.close();
        if (withExif) {
            try {
                auto im = Exiv2::ImageFactory::open(QFile::encodeName(path).toStdString());
                im->readMetadata();
                Exiv2::ExifData& ex = im->exifData();
                ex["Exif.Photo.ExposureTime"] = Exiv2::URational(1, 500);
                ex["Exif.Photo.FNumber"] = Exiv2::URational(28, 10);
                ex["Exif.Photo.ISOSpeedRatings"] = static_cast<uint16_t>(100);
                ex["Exif.Photo.FocalLength"] = Exiv2::URational(51, 10);
                ex["Exif.Photo.ExposureBiasValue"] = Exiv2::Rational(-1, 3);
                im->writeMetadata();
            } catch (const std::exception& e) {
                std::fprintf(stderr, "writeDng exiv failed: %s\n", e.what());
            }
        }
        return path;
    };

    const QString dngPlain = writeDng(QStringLiteral("GX100.dng"), 64, 48, 1, false, true);
    const QString dngPreview = writeDng(QStringLiteral("GX100_preview.dng"), 64, 48, 1, true, false);
    const QString dngRot = writeDng(QStringLiteral("GX100_rot.dng"), 64, 48, 6, false, false);

    {
        const ExifInfo ex = IO::readExif(dngPlain);
        CHECK(ex.camera.contains(QStringLiteral("Caplio GX100"), Qt::CaseInsensitive));
        CHECK(ex.exposure == "1/500 s");
        CHECK(ex.aperture == "f/2.8");
        CHECK(ex.iso == "ISO 100");
        CHECK(ex.focal == "5.1 mm");
        CHECK(ex.exposureBias == "-0.3 EV");

        QString err;
        const QImage full = IO::decodeFull(dngPlain, &err);
        CHECK(!full.isNull());
        CHECK(err.isEmpty());
        CHECK(full.format() == QImage::Format_RGB888);
        CHECK(full.size() == QSize(64, 48));
        // RGGB quadrants: TL reddish, TR greenish, BL bluish, BR yellowish.
        const QColor tl = px(full, 8, 6);
        const QColor tr = px(full, 56, 6);
        const QColor bl = px(full, 8, 42);
        CHECK(tl.red() > tl.blue() + 50);
        CHECK(tr.green() > tr.red() + 50);
        CHECK(bl.blue() > bl.red() + 50);

        const QImage thumb = IO::decodeScaled(dngPlain, 48, &err);
        CHECK(!thumb.isNull());
        CHECK(std::max(thumb.width(), thumb.height()) <= 48);
        CHECK(thumb.size() == QSize(32, 24)); // half_size fallback scaled

        const LoadedFrame proxy = IO::loadProxy(dngPlain, 64);
        CHECK(proxy.ok);
        CHECK(proxy.originalWidth == 64 && proxy.originalHeight == 48);
        CHECK(proxy.proxy.size() == QSize(32, 24)); // half_size proxy
        CHECK(proxy.exif.camera.contains(QStringLiteral("Caplio GX100"), Qt::CaseInsensitive));

        // Embedded JPEG preview is preferred for the TABLE thumbnail size.
        QString perr;
        const QImage pthumb = IO::decodeScaled(dngPreview, 64, &perr);
        CHECK(!pthumb.isNull());
        CHECK(pthumb.format() == QImage::Format_RGB888);
        CHECK(std::max(pthumb.width(), pthumb.height()) <= 64);
        const QColor pm = pthumb.pixelColor(pthumb.width() / 2, pthumb.height() / 2);
        CHECK(pm.red() > 160 && pm.blue() > 150 && pm.green() < 90); // magenta preview

        // A preview smaller than the requested size falls back to half-size
        // demosaic instead of returning an undersized thumbnail.
        QString berr;
        const QImage fallbackScaled = IO::decodeScaled(dngPreview, 128, &berr);
        CHECK(!fallbackScaled.isNull());
        CHECK(fallbackScaled.size() == QSize(32, 24));
        const QColor fb = px(fallbackScaled, 4, 3);
        CHECK(!(fb.red() > 160 && fb.blue() > 150 && fb.green() < 90));
        // A full-resolution decodeScaled request (maxDim <= 0) must not use the
        // embedded preview either.
        QString ferr;
        const QImage fullScaled = IO::decodeScaled(dngPreview, 0, &ferr);
        CHECK(!fullScaled.isNull());
        CHECK(fullScaled.size() == QSize(64, 48));
        const QColor fc = px(fullScaled, 8, 6);
        CHECK(!(fc.red() > 160 && fc.blue() > 150 && fc.green() < 90));

        // Orientation 6 rotates 64x48 into portrait 48x64.
        int ori = 0;
        QString rerr;
        const QImage rot = IO::decodeFull(dngRot, &rerr, &ori);
        CHECK(!rot.isNull());
        CHECK(ori == 6);
        CHECK(rot.size() == QSize(48, 64));
        const LoadedFrame rotProxy = IO::loadProxy(dngRot, 64);
        CHECK(rotProxy.ok);
        CHECK(rotProxy.originalWidth == 48 && rotProxy.originalHeight == 64);
        CHECK(rotProxy.proxy.size() == QSize(24, 32));

        // Every EXIF orientation 1..8 maps correctly through LibRaw's tiff_flip
        // codes (0,1,2,3,4,5,6,7 -> 1,2,4,3,5,8,6,7) and libraw_r bakes the
        // same physical orientation into full/thumbnail/proxy pixels.
        auto orientExpected = [](const QImage& src, int o) -> QImage {
            if (o <= 1 || o > 8)
                return src;
            const int W = src.width();
            const int H = src.height();
            const bool swap = o >= 5;
            QImage out(swap ? H : W, swap ? W : H, QImage::Format_RGB888);
            for (int yd = 0; yd < out.height(); ++yd) {
                for (int xd = 0; xd < out.width(); ++xd) {
                    int xs = xd, ys = yd;
                    switch (o) {
                    case 2: xs = W - 1 - xd; ys = yd; break;
                    case 3: xs = W - 1 - xd; ys = H - 1 - yd; break;
                    case 4: xs = xd; ys = H - 1 - yd; break;
                    case 5: xs = yd; ys = xd; break;
                    case 6: xs = yd; ys = H - 1 - xd; break;
                    case 7: xs = W - 1 - yd; ys = H - 1 - xd; break;
                    case 8: xs = W - 1 - yd; ys = xd; break;
                    default: break;
                    }
                    const uchar* sp = src.constScanLine(ys) + xs * 3;
                    uchar* dp = out.scanLine(yd) + xd * 3;
                    dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2];
                }
            }
            return out;
        };
        auto sampleMatches = [](const QImage& a, const QImage& b) -> bool {
            if (a.size() != b.size())
                return false;
            for (int y = 5; y < a.height() - 4; y += 9) {
                for (int x = 5; x < a.width() - 4; x += 9) {
                    if (px(a, x, y) != px(b, x, y))
                        return false;
                }
            }
            return true;
        };
        for (int o = 1; o <= 8; ++o) {
            if (o == 6)
                continue; // already checked above (keeps rot checks explicit)
            const QString op = writeDng(QStringLiteral("GX100_ori%1.dng").arg(o), 64, 48, o, false, false);
            QString oe;
            int gotOri = 0;
            const QImage dimg = IO::decodeFull(op, &oe, &gotOri);
            CHECK(!dimg.isNull());
            CHECK(oe.isEmpty());
            CHECK(gotOri == o);
            const QImage expected = orientExpected(full, o);
            CHECK(sampleMatches(dimg, expected));
            int exOri = 0;
            IO::readExif(op, &exOri);
            CHECK(exOri == o);
            const LoadedFrame oframe = IO::loadProxy(op, 128);
            CHECK(oframe.ok);
            CHECK(oframe.originalWidth == expected.width() && oframe.originalHeight == expected.height());
            CHECK(oframe.proxy.size() == QSize(expected.width() / 2, expected.height() / 2));
            // No embedded preview: decodeScaled falls back to half-size demosaic
            // (never upscales a small half-size image to maxDim).
            const QImage othumb = IO::decodeScaled(op, 64, &oe);
            CHECK(!othumb.isNull());
            CHECK(othumb.size() == QSize(expected.width() / 2, expected.height() / 2));
        }

        // Export from DNG -> JPEG (Save Copy default q100) and PNG.
        EditParams p;
        p.clarity = 25;
        p.brightness = 5;
        const QString copyJpg = IO::editedCopyPath(dngPlain);
        CHECK(copyJpg.endsWith(QStringLiteral("GX100_edited.jpg")));
        const SaveResult jsr = IO::exportEdited(dngPlain, p, 100, copyJpg);
        CHECK(jsr.ok);
        CHECK(jsr.qualityUsed == 100);
        CHECK(jsr.width == 64 && jsr.height == 48);
        const QImage jrd = IO::decodeFull(copyJpg);
        CHECK(!jrd.isNull());
        CHECK(IO::readOrientation(copyJpg) == 1);
        CHECK(IO::readExif(copyJpg).camera.contains(QStringLiteral("Caplio GX100"), Qt::CaseInsensitive));

        ExportOptions pngOpt;
        pngOpt.format = "png";
        pngOpt.compression = 4;
        const QString outPng = dir.filePath(QStringLiteral("dng_export.png"));
        const SaveResult psr = IO::exportEditedWithOptions(dngPlain, p, pngOpt, outPng);
        CHECK(psr.ok);
        CHECK(psr.format == "png");
        CHECK(IO::decodeFull(outPng).size() == QSize(64, 48));

        // Print full-res render path uses libraw_r + all edits (DAIDO/Clarity)
        // and feeds the parametric calibration LUT / 3-zone gray balance.
        {
            EditParams printParams;
            printParams.bw = true;
            printParams.clarity = 20;
            printParams.contrast = 10;
            printParams.brightness = 5;
            QString printErr;
            const QImage printRendered = IO::renderEditedFull(dngPlain, printParams, &printErr);
            CHECK(!printRendered.isNull());
            CHECK(printErr.isEmpty());
            CHECK(printRendered.size() == QSize(64, 48));
            CHECK(printRendered.format() == QImage::Format_RGB888);
            PrintProfile printProfile;
            printProfile.density = 9;
            printProfile.gamma = 1.12;
            printProfile.blackLift = 4;
            printProfile.shadowR = 12;
            printProfile.shadowG = -10;
            printProfile.shadowB = 8;
            printProfile.globalB = 4;
            printProfile.saturation = -10;
            QString calErr;
            const QImage calibrated = applyProfile(printRendered, printProfile, &calErr);
            CHECK(!calibrated.isNull());
            CHECK(calErr.isEmpty());
            CHECK(calibrated != printRendered);
            const QImage neutralCheck = applyProfile(printRendered, PrintProfile{}, &calErr);
            CHECK(calErr.isEmpty());
            CHECK(neutralCheck == printRendered);
            const QImage soft = applySoftProof(calibrated);
            CHECK(!soft.isNull());
            CHECK(soft != calibrated);
        }

        // DNG is read-only: overwriting the source path is rejected and leaves
        // the original bytes untouched.
        QFile srcFile(dngPlain);
        CHECK(srcFile.open(QIODevice::ReadOnly));
        const QByteArray before = srcFile.readAll();
        srcFile.close();
        ExportOptions jpgOpt;
        jpgOpt.format = "jpg";
        jpgOpt.quality = 100;
        const SaveResult overwrite = IO::exportEditedWithOptions(dngPlain, p, jpgOpt, dngPlain);
        CHECK(!overwrite.ok);
        CHECK(overwrite.error.contains(QStringLiteral("read-only"), Qt::CaseInsensitive));
        const SaveResult saveSame = IO::saveJpeg(makeFlat(8, 8, 1, 2, 3), dngPlain, dngPlain, 100);
        CHECK(!saveSame.ok);
        CHECK(saveSame.error.contains(QStringLiteral("read-only"), Qt::CaseInsensitive));
        CHECK(srcFile.open(QIODevice::ReadOnly));
        CHECK(srcFile.readAll() == before);
        srcFile.close();
    }

    // Corrupt DNG fails cleanly without crashing.
    {
        const QString bad = dir.filePath(QStringLiteral("bad.dng"));
        {
            QFile f(bad);
            CHECK(f.open(QIODevice::WriteOnly));
            f.write("not a real DNG");
        }
        QString err;
        CHECK(IO::decodeScaled(bad, 256, &err).isNull());
        CHECK(!err.isEmpty());
        CHECK(IO::decodeFull(bad, &err).isNull());
        CHECK(!IO::loadProxy(bad).ok);
        CHECK(IO::readExif(bad).isEmpty());
        CHECK(IO::exportEdited(bad, EditParams{}, 100, dir.filePath(QStringLiteral("bad_out.jpg"))).ok == false);
    }
}

static void testColorControls()
{
    section("colour controls / defringe / chroma denoise");

    // Saturation and vibrance.
    const QImage warm = makeFlat(24, 16, 180, 100, 70);
    EditParams p;
    p.saturation = 100;
    const QImage satUp = IP::applyColor(warm, p);
    auto chromaOf = [](const QImage& img, int x, int y) {
        const uchar* px = img.constScanLine(y) + x * 3;
        const int mx = std::max({int(px[0]), int(px[1]), int(px[2])});
        const int mn = std::min({int(px[0]), int(px[1]), int(px[2])});
        return mx - mn;
    };
    CHECK(satUp.format() == QImage::Format_RGB888);
    CHECK(chromaOf(satUp, 10, 8) > chromaOf(warm, 10, 8) + 20);

    p = EditParams{};
    p.saturation = -100;
    const QImage satDown = IP::applyColor(warm, p);
    CHECK(chromaOf(satDown, 10, 8) <= 2);

    // Vibrance boosts muted colours proportionally more than already saturated ones.
    const QImage muted = makeFlat(8, 8, 130, 112, 120);
    const QImage vivid = makeFlat(8, 8, 170, 100, 120);
    p = EditParams{};
    p.vibrance = 100;
    const QImage mutedOut = IP::applyColor(muted, p);
    const QImage vividOut = IP::applyColor(vivid, p);
    const int mutedBase = chromaOf(muted, 2, 2);
    const int vividBase = chromaOf(vivid, 2, 2);
    const int mutedGain = chromaOf(mutedOut, 2, 2) - mutedBase;
    const int vividGain = chromaOf(vividOut, 2, 2) - vividBase;
    CHECK(mutedGain > 0);
    CHECK(vividGain > 0);
    CHECK(mutedGain * vividBase > vividGain * mutedBase);

    // Cyan / Green / Red balance shifts move the channels in the right direction.
    auto meanChannels = [](const QImage& img) {
        double r = 0, g = 0, b = 0;
        for (int y = 0; y < img.height(); ++y) {
            const uchar* px = img.constScanLine(y);
            for (int x = 0; x < img.width(); ++x, px += 3) {
                r += px[0];
                g += px[1];
                b += px[2];
            }
        }
        const double n = double(img.width()) * img.height();
        return std::array<double, 3>{r / n, g / n, b / n};
    };
    const auto baseMeans = meanChannels(warm);
    p = EditParams{};
    p.colorCyan = 100;
    auto m = meanChannels(IP::applyColor(warm, p));
    CHECK(m[0] < baseMeans[0] - 10);
    CHECK(m[2] > baseMeans[2] + 3);
    p = EditParams{};
    p.colorGreen = -100;
    m = meanChannels(IP::applyColor(warm, p));
    CHECK(m[1] < baseMeans[1] - 8);
    CHECK(m[0] > baseMeans[0]); // magenta side raises R relative to G
    p = EditParams{};
    p.colorRed = 100;
    m = meanChannels(IP::applyColor(warm, p));
    CHECK(m[0] > baseMeans[0] + 20);
    CHECK(m[1] < baseMeans[1]);
    p = EditParams{};
    p.colorCyan = -100; // warming axis: pulls yellow/red against cyan
    m = meanChannels(IP::applyColor(warm, p));
    CHECK(m[0] > baseMeans[0]);
    CHECK(m[2] < baseMeans[2]);

    // Flat colours away from edges are untouched by defringe.
    const QImage flatPurple = makeFlat(8, 8, 190, 70, 180);
    p = EditParams{};
    p.defringe = 100;
    const QImage flatOut = IP::applyColor(flatPurple, p);
    CHECK(sameRgbBytes(flatOut, flatPurple));

    // Defringe neutralises purple and green halos at a high-contrast edge while
    // preserving the dark/bright flat sides.
    QImage fringe(48, 12, QImage::Format_RGB888);
    for (int y = 0; y < 12; ++y) {
        uchar* row = fringe.scanLine(y);
        for (int x = 0; x < 48; ++x) {
            uchar* px = row + x * 3;
            if (x < 24) {
                px[0] = px[1] = px[2] = 40;
            } else {
                px[0] = px[1] = px[2] = 220;
            }
            if (x == 23 && y >= 2 && y < 6) {
                px[0] = 190; px[1] = 70; px[2] = 180; // purple fringe
            }
            if (x == 24 && y >= 7) {
                px[0] = 70; px[1] = 200; px[2] = 70; // green fringe
            }
        }
    }
    p = EditParams{};
    p.defringe = 100;
    const QImage fringeOut = IP::applyColor(fringe, p);
    auto at = [](const QImage& img, int x, int y) {
        const uchar* px = img.constScanLine(y) + x * 3;
        return std::array<int, 3>{int(px[0]), int(px[1]), int(px[2])};
    };
    const auto purpleBefore = at(fringe, 23, 3);
    const auto purpleAfter = at(fringeOut, 23, 3);
    const int purpleCastBefore = std::min(purpleBefore[0] - purpleBefore[1], purpleBefore[2] - purpleBefore[1]);
    const int purpleCastAfter = std::min(purpleAfter[0] - purpleAfter[1], purpleAfter[2] - purpleAfter[1]);
    CHECK(purpleCastAfter < purpleCastBefore / 4);
    const auto greenBefore = at(fringe, 24, 9);
    const auto greenAfter = at(fringeOut, 24, 9);
    const int greenCastBefore = greenBefore[1] - std::max(greenBefore[0], greenBefore[2]);
    const int greenCastAfter = greenAfter[1] - std::max(greenAfter[0], greenAfter[2]);
    CHECK(greenCastAfter < greenCastBefore / 4);
    CHECK(at(fringeOut, 4, 4) == at(fringe, 4, 4));   // flat dark side untouched
    CHECK(at(fringeOut, 40, 4) == at(fringe, 40, 4)); // flat bright side untouched
    EditParams noFringe;
    CHECK(sameRgbBytes(IP::applyColor(fringe, noFringe), fringe));

    // Chroma denoise reduces Cb/Cr variation while preserving pixel luma and
    // high-contrast luma edges (Y is not blurred).
    auto toByte = [](double v) {
        return static_cast<uchar>(std::clamp(static_cast<int>(std::lround(v)), 0, 255));
    };
    QImage noisy(64, 16, QImage::Format_RGB888);
    for (int y = 0; y < 16; ++y) {
        uchar* row = noisy.scanLine(y);
        for (int x = 0; x < 64; ++x) {
            uchar* px = row + x * 3;
            const double Y = x < 32 ? 100.0 : 180.0;
            const double cb = ((x + y) % 2 == 0) ? 30.0 : -30.0;
            const double cr = ((x * 3 + y) % 2 == 0) ? 28.0 : -28.0;
            px[0] = toByte(Y + 1.402 * cr);
            px[1] = toByte(Y - 0.344136 * cb - 0.714136 * cr);
            px[2] = toByte(Y + 1.772 * cb);
        }
    }
    p = EditParams{};
    p.chromaDenoise = 100;
    const QImage clean = IP::applyColor(noisy, p);
    CHECK(clean.format() == QImage::Format_RGB888);
    auto lumaAt = [](const QImage& img, int x, int y) {
        const uchar* px = img.constScanLine(y) + x * 3;
        return 0.299 * px[0] + 0.587 * px[1] + 0.114 * px[2];
    };
    double lumaErr = 0.0;
    int cbSpreadBefore = 0;
    int cbSpreadAfter = 0;
    for (int y = 0; y < 16; ++y) {
        for (int x = 0; x < 63; ++x) {
            lumaErr = std::max(lumaErr, std::abs(lumaAt(clean, x, y) - lumaAt(noisy, x, y)));
            const uchar* a = noisy.constScanLine(y) + x * 3;
            const uchar* b = noisy.constScanLine(y) + (x + 1) * 3;
            const uchar* c = clean.constScanLine(y) + x * 3;
            const uchar* d = clean.constScanLine(y) + (x + 1) * 3;
            cbSpreadBefore += std::abs(int(a[2]) - int(a[0]) - (int(b[2]) - int(b[0])));
            cbSpreadAfter += std::abs(int(c[2]) - int(c[0]) - (int(d[2]) - int(d[0])));
        }
    }
    CHECK(lumaErr <= 2.0);
    CHECK(cbSpreadAfter < cbSpreadBefore / 4);
    // The bright/dark luminance step at x=32 remains sharp.
    const double leftY = lumaAt(clean, 31, 8);
    const double rightY = lumaAt(clean, 32, 8);
    CHECK(std::abs(rightY - leftY) > 60.0);
    p = EditParams{};
    p.chromaDenoise = 50;
    const QImage cleanHalf = IP::applyColor(noisy, p);
    int spreadHalf = 0;
    for (int y = 0; y < 16; ++y) {
        for (int x = 0; x < 63; ++x) {
            const uchar* c = cleanHalf.constScanLine(y) + x * 3;
            const uchar* d = cleanHalf.constScanLine(y) + (x + 1) * 3;
            spreadHalf += std::abs(int(c[2]) - int(c[0]) - (int(d[2]) - int(d[0])));
        }
    }
    CHECK(spreadHalf < cbSpreadBefore);
    CHECK(spreadHalf > cbSpreadAfter);

    // Sharpness: luminance unsharp mask sharpens a dark/bright step without
    // touching flat areas or introducing a colour cast.
    QImage step(64, 16, QImage::Format_RGB888);
    for (int y = 0; y < 16; ++y) {
        uchar* row = step.scanLine(y);
        for (int x = 0; x < 64; ++x) {
            uchar* px = row + x * 3;
            if (x < 32) {
                px[0] = 70; px[1] = 92; px[2] = 120;
            } else {
                px[0] = 188; px[1] = 165; px[2] = 135;
            }
        }
    }
    EditParams neutralSharp;
    CHECK(sameRgbBytes(IP::applyColor(step, neutralSharp), step));
    EditParams sharpHi;
    sharpHi.sharpness = 100;
    const QImage stepSharp = IP::applyColor(step, sharpHi);
    CHECK(stepSharp.format() == QImage::Format_RGB888);
    CHECK(stepSharp.size() == step.size());
    CHECK(at(stepSharp, 4, 8) == at(step, 4, 8));   // flat dark side untouched
    CHECK(at(stepSharp, 58, 8) == at(step, 58, 8)); // flat bright side untouched
    auto lumaInt = [](const QImage& img, int x, int y) {
        const uchar* p = img.constScanLine(y) + x * 3;
        return int(p[0]) + int(p[1]) + int(p[2]);
    };
    CHECK(lumaInt(stepSharp, 31, 8) < lumaInt(step, 31, 8)); // dark side darkens
    CHECK(lumaInt(stepSharp, 32, 8) > lumaInt(step, 32, 8)); // bright side brightens
    const auto shiftedDark = at(stepSharp, 31, 8);
    const auto origDark = at(step, 31, 8);
    CHECK(shiftedDark[0] - origDark[0] == shiftedDark[1] - origDark[1]);
    CHECK(shiftedDark[1] - origDark[1] == shiftedDark[2] - origDark[2]);
    EditParams sharpMid;
    sharpMid.sharpness = 50;
    const QImage stepSharpMid = IP::applyColor(step, sharpMid);
    const int edgeHi = lumaInt(step, 31, 8) - lumaInt(stepSharp, 31, 8);
    const int edgeMid = lumaInt(step, 31, 8) - lumaInt(stepSharpMid, 31, 8);
    CHECK(edgeMid > 0);
    CHECK(edgeHi > edgeMid);

    // Sharpness also works after the DAIDO monochrome path and stays grayscale.
    QImage stepGray = step.convertToFormat(QImage::Format_RGB888);
    for (int y = 0; y < stepGray.height(); ++y) {
        uchar* row = stepGray.scanLine(y);
        for (int x = 0; x < stepGray.width(); ++x) {
            const uchar v = x < 32 ? 70 : 188;
            row[3 * x] = row[3 * x + 1] = row[3 * x + 2] = v;
        }
    }
    EditParams bwSharp;
    bwSharp.bw = true;
    bwSharp.bwGrain = 0;
    bwSharp.sharpness = 70;
    const QImage bwSharpOut = IP::applyColor(stepGray, bwSharp);
    CHECK(bwSharpOut.format() == QImage::Format_RGB888);
    CHECK(isGrayscaleImage(bwSharpOut, 0));
    // Flat 1x1 images are unchanged by sharpness.
    const QImage one = makeFlat(1, 1, 120, 140, 160);
    sharpHi.sharpness = 100;
    CHECK(sameRgbBytes(IP::applyColor(one, sharpHi), one));

    // Clarity: luminance-only local midtone contrast via a 2-pass box blur.
    // At zero it is a strict no-op / shallow copy.
    const QImage flatClarity = makeFlat(96, 64, 128, 104, 88);
    EditParams clarityZero;
    const QImage clarityZeroOut = IP::applyColor(flatClarity, clarityZero);
    CHECK(clarityZeroOut.constBits() == flatClarity.constBits());
    CHECK(sameRgbBytes(clarityZeroOut, flatClarity));
    EditParams clarityPos;
    clarityPos.clarity = 60;
    const QImage clarityFlatOut = IP::applyColor(flatClarity, clarityPos);
    CHECK(clarityFlatOut.format() == QImage::Format_RGB888);
    CHECK(sameRgbBytes(clarityFlatOut, flatClarity));

    // Textured midtone image: positive clarity raises local contrast/gradient
    // energy while negative softens it; luma-only means chroma stays untouched.
    QImage localTex(192, 128, QImage::Format_RGB888);
    for (int y = 0; y < localTex.height(); ++y) {
        uchar* row = localTex.scanLine(y);
        for (int x = 0; x < localTex.width(); ++x) {
            const double wave = std::sin(x * 0.28) * std::cos(y * 0.23);
            const int base = std::clamp(128 + static_cast<int>(std::lround(wave * 26.0)), 60, 200);
            row[3 * x] = static_cast<uchar>(base + 18); // constant chroma offsets
            row[3 * x + 1] = static_cast<uchar>(base);
            row[3 * x + 2] = static_cast<uchar>(base - 12);
        }
    }
    auto lumaVariance = [](const QImage& img) {
        double sum = 0.0, sum2 = 0.0;
        const double n = double(img.width()) * img.height();
        for (int y = 0; y < img.height(); ++y) {
            const uchar* p = img.constScanLine(y);
            for (int x = 0; x < img.width(); ++x, p += 3) {
                const double l = 0.299 * p[0] + 0.587 * p[1] + 0.114 * p[2];
                sum += l;
                sum2 += l * l;
            }
        }
        return sum2 / n - (sum / n) * (sum / n);
    };
    EditParams clarityUp;
    clarityUp.clarity = 80;
    const QImage upOut = IP::applyColor(localTex, clarityUp);
    EditParams clarityDown;
    clarityDown.clarity = -80;
    const QImage downOut = IP::applyColor(localTex, clarityDown);
    const double varBase = lumaVariance(localTex);
    const double varUp = lumaVariance(upOut);
    const double varDown = lumaVariance(downOut);
    CHECK(varBase > 20.0);
    CHECK(varUp > varBase * 1.15);
    CHECK(varDown < varBase * 0.95);
    for (int y = 20; y < 108; y += 17) {
        for (int x = 24; x < 168; x += 19) {
            const uchar* a = localTex.constScanLine(y) + x * 3;
            const uchar* b = upOut.constScanLine(y) + x * 3;
            CHECK(int(b[0]) - int(b[1]) == int(a[0]) - int(a[1]));
            CHECK(int(b[1]) - int(b[2]) == int(a[1]) - int(a[2]));
        }
    }
    // Tiny and degenerate sizes stay safe and deterministic.
    for (const QSize& tiny : {QSize(1, 1), QSize(1, 7), QSize(7, 1), QSize(2, 3), QSize(5, 5)}) {
        const QImage g = makeGradient(tiny.width(), tiny.height());
        const QImage d1 = IP::applyColor(g, clarityUp);
        const QImage d2 = IP::applyColor(g, clarityUp);
        CHECK(d1.format() == QImage::Format_RGB888);
        CHECK(d1.size() == g.size());
        CHECK(sameRgbBytes(d1, d2));
    }
    const QImage oneClarity = makeFlat(1, 1, 120, 140, 160);
    EditParams clarityMax;
    clarityMax.clarity = 100;
    CHECK(sameRgbBytes(IP::applyColor(oneClarity, clarityMax), oneClarity));
    // Negative clarity on a flat frame is still a no-op (no rounding drift).
    EditParams clarityMin;
    clarityMin.clarity = -100;
    CHECK(sameRgbBytes(IP::applyColor(flatClarity, clarityMin), flatClarity));
}

// ---------------------------------------------------------------------------
// SIMD / multi-versioned path edge sizes and determinism
// ---------------------------------------------------------------------------

static void testOptimizedEdges()
{
    section("SIMD paths: odd sizes / determinism / histogram invariants");

    EditParams core;
    core.brightness = 12;
    core.contrast = -18;
    core.highlights = -25;
    core.shadows = 30;
    core.temp = 22;
    core.tint = -14;
    core.blackPoint = 4;
    core.whitePoint = 93;

    EditParams full;
    full.saturation = 35;
    full.vibrance = 28;
    full.colorCyan = 15;
    full.colorGreen = -12;
    full.colorRed = 18;
    full.defringe = 40;
    full.chromaDenoise = 35;
    full.sharpness = 35;
    full.clarity = 45;

    EditParams bw;
    bw.bw = true;
    bw.clarity = 25;
    EditParams bwNo = bw;
    bwNo.bwGrain = 0;

    const int sizes[][2] = {
        {1, 1}, {1, 7}, {7, 1}, {2, 3}, {3, 2}, {5, 5}, {7, 9},
        {8, 8}, {9, 7}, {31, 33}, {33, 31}, {64, 17},
    };
    for (const auto& sz : sizes) {
        const int w = sz[0], h = sz[1];
        const QImage g = makeGradient(w, h);

        const QImage c1 = IP::applyColor(g, core, 1.0);
        const QImage c2 = IP::applyColor(g, core, 1.0);
        CHECK(c1.format() == QImage::Format_RGB888);
        CHECK(c1.size() == g.size());
        CHECK(sameRgbBytes(c1, c2));

        const QImage f1 = IP::applyColor(g, full, 1.0);
        const QImage f2 = IP::applyColor(g, full, 1.0);
        CHECK(f1.format() == QImage::Format_RGB888);
        CHECK(f1.size() == g.size());
        CHECK(sameRgbBytes(f1, f2));

        const QImage b1 = IP::applyColor(g, bw, 1.0);
        const QImage b2 = IP::applyColor(g, bw, 1.0);
        CHECK(b1.format() == QImage::Format_RGB888);
        CHECK(b1.size() == g.size());
        CHECK(sameRgbBytes(b1, b2));
        CHECK(isGrayscaleImage(b1, 0));

        const QImage n1 = IP::applyColor(g, bwNo, 1.0);
        CHECK(n1.format() == QImage::Format_RGB888);
        CHECK(isGrayscaleImage(n1, 0));

        for (int step : {1, 2, 3, 5, 17}) {
            const HistogramData hd = IP::computeHistogram(g, step);
            const quint64 expected = static_cast<quint64>((w - 1) / step + 1)
                                   * static_cast<quint64>((h - 1) / step + 1);
            quint64 sr = 0, sg = 0, sb = 0, sl = 0;
            for (int i = 0; i < 256; ++i) {
                sr += hd.r[i];
                sg += hd.g[i];
                sb += hd.b[i];
                sl += hd.luma[i];
            }
            CHECK(hd.samples == expected);
            CHECK(sr == expected && sg == expected && sb == expected && sl == expected);
            CHECK(!hd.empty);
        }
    }

    // Flat tiny images: defringe leaves them byte-exact, chroma NR keeps luma.
    for (int n : {1, 2, 3, 5, 7, 13}) {
        const QImage flat = makeFlat(n, n, 187, 63, 171);
        EditParams df;
        df.defringe = 100;
        CHECK(sameRgbBytes(IP::applyColor(flat, df), flat));

        EditParams cl;
        cl.clarity = 100;
        CHECK(sameRgbBytes(IP::applyColor(flat, cl), flat));

        EditParams nr;
        nr.chromaDenoise = 100;
        const QImage nout = IP::applyColor(flat, nr);
        CHECK(nout.format() == QImage::Format_RGB888);
        CHECK(nout.size() == flat.size());
        double maxErr = 0.0;
        for (int y = 0; y < n; ++y) {
            for (int x = 0; x < n; ++x) {
                const uchar* a = flat.constScanLine(y) + x * 3;
                const uchar* b = nout.constScanLine(y) + x * 3;
                const double ya = 0.299 * a[0] + 0.587 * a[1] + 0.114 * a[2];
                const double yb = 0.299 * b[0] + 0.587 * b[1] + 0.114 * b[2];
                maxErr = std::max(maxErr, std::abs(ya - yb));
            }
        }
        CHECK(maxErr <= 2.0);
    }

    // Extreme/clamped colour controls stay deterministic and RGB888.
    EditParams ext;
    ext.saturation = 100;
    ext.vibrance = 100;
    ext.colorCyan = 100;
    ext.colorGreen = 100;
    ext.colorRed = 100;
    ext.defringe = 100;
    ext.chromaDenoise = 100;
    ext.clarity = 100;
    const QImage odd = makeGradient(37, 19);
    const QImage ge = IP::applyColor(odd, ext);
    CHECK(ge.format() == QImage::Format_RGB888);
    CHECK(sameRgbBytes(ge, IP::applyColor(makeGradient(37, 19), ext)));

    // Clipping fractions are derived from the luma bins.
    QImage half(8, 4, QImage::Format_RGB888);
    for (int y = 0; y < 4; ++y) {
        uchar* row = half.scanLine(y);
        for (int x = 0; x < 8; ++x) {
            const uchar v = x < 4 ? 0 : 255;
            row[3 * x] = v;
            row[3 * x + 1] = v;
            row[3 * x + 2] = v;
        }
    }
    const HistogramData hh = IP::computeHistogram(half, 1);
    CHECK(near(hh.shadowClipped, 0.5));
    CHECK(near(hh.highlightClipped, 0.5));
    CHECK(hh.luma[0] == 16 && hh.luma[255] == 16);

    // RGB888 and ARGB32 inputs produce identical output on odd dimensions.
    const QImage odd2 = makeGradient(23, 11);
    CHECK(sameRgbBytes(IP::applyColor(odd2.convertToFormat(QImage::Format_ARGB32), full),
                       IP::applyColor(odd2, full)));
}

// ---------------------------------------------------------------------------
// Performance sanity (single threaded, 1920x1280 RGB888)
// ---------------------------------------------------------------------------

static void testPerformance()
{
    section("performance sanity (1920x1280)");
    const int W = 1920, H = 1280;
    QImage perf(W, H, QImage::Format_RGB888);
    for (int y = 0; y < H; ++y) {
        unsigned char* row = perf.scanLine(y);
        for (int x = 0; x < W; ++x) {
            row[3 * x] = static_cast<unsigned char>((x * 255) / (W - 1));
            row[3 * x + 1] = static_cast<unsigned char>((y * 255) / (H - 1));
            row[3 * x + 2] = static_cast<unsigned char>(((x * 31) ^ (y * 17)) & 255);
        }
    }

    EditParams bw;
    bw.bw = true; // defaults: punch 70, crush 55, grain 28, grainSize 35
    QImage warm = IP::applyColor(perf, bw, 1.0);
    CHECK(warm.size() == perf.size());

    const int iters = 8;
    QElapsedTimer timer;
    timer.start();
    QImage last;
    for (int i = 0; i < iters; ++i)
        last = IP::applyColor(perf, bw, 1.0);
    const double bwMs = static_cast<double>(timer.nsecsElapsed()) / 1e6 / iters;
    CHECK(last.size() == perf.size());
    CHECK(last.constBits() != warm.constBits());
    std::printf("   applyColor Moriyama (default 70/55, grain 28/35) 1920x1280: %.2f ms/frame\n", bwMs);
    CHECK(bwMs < 250.0); // generous sanity ceiling; target is well under 25 ms

    // Moriyama without grain.
    EditParams bwNoGrain = bw;
    bwNoGrain.bwGrain = 0;
    warm = IP::applyColor(perf, bwNoGrain, 1.0);
    timer.restart();
    for (int i = 0; i < iters; ++i)
        last = IP::applyColor(perf, bwNoGrain, 1.0);
    const double bwPlainMs = static_cast<double>(timer.nsecsElapsed()) / 1e6 / iters;
    std::printf("   applyColor Moriyama (no grain) 1920x1280: %.2f ms/frame\n", bwPlainMs);
    CHECK(last.size() == perf.size());

    // Colour path.
    EditParams col;
    col.brightness = 8;
    col.contrast = 18;
    col.temp = 12;
    col.tint = -6;
    col.blackPoint = 3;
    col.whitePoint = 96;
    warm = IP::applyColor(perf, col, 1.0);
    timer.restart();
    for (int i = 0; i < iters; ++i)
        last = IP::applyColor(perf, col, 1.0);
    const double colMs = static_cast<double>(timer.nsecsElapsed()) / 1e6 / iters;
    std::printf("   applyColor colour path 1920x1280: %.2f ms/frame\n", colMs);
    CHECK(last.size() == perf.size());
    CHECK(colMs < 250.0);

    // Colour path with highlights/shadows active (still single LUT pass).
    EditParams colTone = col;
    colTone.highlights = -35;
    colTone.shadows = 45;
    warm = IP::applyColor(perf, colTone, 1.0);
    timer.restart();
    for (int i = 0; i < iters; ++i)
        last = IP::applyColor(perf, colTone, 1.0);
    const double colToneMs = static_cast<double>(timer.nsecsElapsed()) / 1e6 / iters;
    std::printf("   applyColor colour + highlights/shadows 1920x1280: %.2f ms/frame\n", colToneMs);
    CHECK(last.size() == perf.size());
    CHECK(colToneMs < 250.0);

    // New colour grade, chroma denoise and defringe passes.
    EditParams grade;
    grade.saturation = 30;
    grade.vibrance = 25;
    grade.colorCyan = 12;
    grade.colorGreen = -8;
    grade.colorRed = 10;
    warm = IP::applyColor(perf, grade, 1.0);
    timer.restart();
    for (int i = 0; i < iters; ++i)
        last = IP::applyColor(perf, grade, 1.0);
    const double gradeMs = static_cast<double>(timer.nsecsElapsed()) / 1e6 / iters;
    std::printf("   applyColor colour grade (sat/vib/shifts) 1920x1280: %.2f ms/frame\n", gradeMs);
    CHECK(last.size() == perf.size());
    CHECK(gradeMs < 250.0);

    EditParams denoise;
    denoise.chromaDenoise = 60;
    warm = IP::applyColor(perf, denoise, 1.0);
    timer.restart();
    for (int i = 0; i < iters; ++i)
        last = IP::applyColor(perf, denoise, 1.0);
    const double denoiseMs = static_cast<double>(timer.nsecsElapsed()) / 1e6 / iters;
    std::printf("   applyColor chroma NR 60 1920x1280: %.2f ms/frame\n", denoiseMs);
    CHECK(last.size() == perf.size());
    CHECK(denoiseMs < 250.0);

    EditParams fringe;
    fringe.defringe = 60;
    warm = IP::applyColor(perf, fringe, 1.0);
    timer.restart();
    for (int i = 0; i < iters; ++i)
        last = IP::applyColor(perf, fringe, 1.0);
    const double fringeMs = static_cast<double>(timer.nsecsElapsed()) / 1e6 / iters;
    std::printf("   applyColor defringe 60 1920x1280: %.2f ms/frame\n", fringeMs);
    CHECK(last.size() == perf.size());
    CHECK(fringeMs < 250.0);

    EditParams sharp;
    sharp.sharpness = 60;
    warm = IP::applyColor(perf, sharp, 1.0);
    timer.restart();
    for (int i = 0; i < iters; ++i)
        last = IP::applyColor(perf, sharp, 1.0);
    const double sharpMs = static_cast<double>(timer.nsecsElapsed()) / 1e6 / iters;
    std::printf("   applyColor sharpness 60 1920x1280: %.2f ms/frame\n", sharpMs);
    CHECK(last.size() == perf.size());
    CHECK(sharpMs < 250.0);

    // Clarity: strict zero fast path and +50 textured pass timing.
    EditParams clarityPerf;
    clarityPerf.clarity = 50;
    warm = IP::applyColor(perf, clarityPerf, 1.0);
    timer.restart();
    for (int i = 0; i < iters; ++i)
        last = IP::applyColor(perf, clarityPerf, 1.0);
    const double clarityMs = static_cast<double>(timer.nsecsElapsed()) / 1e6 / iters;
    std::printf("   applyColor clarity +50 1920x1280: %.2f ms/frame\n", clarityMs);
    CHECK(last.size() == perf.size());
    CHECK(clarityMs < 250.0);

    EditParams clarityOff;
    QElapsedTimer clarityZeroTimer;
    clarityZeroTimer.start();
    for (int i = 0; i < iters; ++i)
        last = IP::applyColor(perf, clarityOff, 1.0);
    const double clarityZeroMs = static_cast<double>(clarityZeroTimer.nsecsElapsed()) / 1e6 / iters;
    std::printf("   applyColor clarity 0 (neutral fast path) 1920x1280: %.4f ms/frame\n", clarityZeroMs);
    CHECK(last.constBits() == perf.constBits());
    CHECK(clarityZeroMs < 1.0);

    // Full new colour chain: grade + defringe 25 + chroma NR 25.
    EditParams fullNew = grade;
    fullNew.defringe = 25;
    fullNew.chromaDenoise = 25;
    warm = IP::applyColor(perf, fullNew, 1.0);
    timer.restart();
    for (int i = 0; i < iters; ++i)
        last = IP::applyColor(perf, fullNew, 1.0);
    const double fullNewMs = static_cast<double>(timer.nsecsElapsed()) / 1e6 / iters;
    std::printf("   applyColor full new colour (grade+defringe25+chroma25) 1920x1280: %.2f ms/frame\n", fullNewMs);
    CHECK(last.size() == perf.size());
    CHECK(fullNewMs < 250.0);

    // Moriyama with highlights/shadows active (baked into 4096-entry LUT).
    EditParams bwTone = bw;
    bwTone.highlights = -30;
    bwTone.shadows = 35;
    warm = IP::applyColor(perf, bwTone, 1.0);
    timer.restart();
    for (int i = 0; i < iters; ++i)
        last = IP::applyColor(perf, bwTone, 1.0);
    const double bwToneMs = static_cast<double>(timer.nsecsElapsed()) / 1e6 / iters;
    std::printf("   applyColor Moriyama + highlights/shadows 1920x1280: %.2f ms/frame\n", bwToneMs);
    CHECK(last.size() == perf.size());
    CHECK(bwToneMs < 250.0);

    // Histogram timing (sample step 2).
    timer.restart();
    HistogramData hist;
    for (int i = 0; i < iters; ++i)
        hist = IP::computeHistogram(perf, 2);
    const double histMs = static_cast<double>(timer.nsecsElapsed()) / 1e6 / iters;
    std::printf("   computeHistogram (step 2) 1920x1280: %.2f ms\n", histMs);
    CHECK(hist.samples > 0);

    // Straighten timing.
    EditParams st;
    st.straighten = 4.5;
    timer.restart();
    QImage geo;
    for (int i = 0; i < std::max(2, iters / 2); ++i)
        geo = IP::applyGeometry(perf, st, false);
    const double geoMs = static_cast<double>(timer.nsecsElapsed()) / 1e6 / std::max(2, iters / 2);
    std::printf("   applyGeometry straighten 4.5 deg 1920x1280: %.2f ms\n", geoMs);
    CHECK(geo.size() == perf.size());
}

static void testColorRegion()
{
    section("ROI colour / DAIDO render parity");
    const QImage base = makeNoiseGradient(167, 113);
    QImage geom = IP::applyGeometry(base, EditParams{}, true);
    CHECK(geom.size() == QSize(167, 113));

    EditParams color;
    color.brightness = 14;
    color.contrast = 22;
    color.highlights = -25;
    color.shadows = 18;
    color.temp = -12;
    color.tint = 9;
    color.blackPoint = 3;
    color.whitePoint = 96;
    color.saturation = 18;
    color.vibrance = 25;
    color.colorCyan = -7;
    color.colorGreen = 5;
    color.colorRed = -9;
    color.chromaDenoise = 45;
    color.defringe = 35;
    color.sharpness = 55;
    color.clarity = 45;
    const QImage fullColor = IP::applyColor(geom, color, 1.0);

    const QRect colorRois[] = {
        QRect(0, 0, 167, 113),
        QRect(37, 29, 53, 41),
        QRect(0, 0, 41, 29),
        QRect(126, 84, 41, 29),
        QRect(160, 107, 30, 20),
        QRect(-20, -15, 40, 35),
    };
    for (const QRect& r : colorRois) {
        const QRect clamped = r.intersected(geom.rect());
        const QImage roi = IP::applyColorRegion(geom, color, r, 1.0);
        CHECK(roi.size() == clamped.size());
        if (!roi.isNull() && !clamped.isEmpty())
            CHECK(sameRgbBytes(roi, fullColor.copy(clamped)));
    }
    CHECK(IP::applyColorRegion(geom, color, QRect(-20, -20, 10, 10)).isNull());
    CHECK(IP::applyColorRegion(geom, color, QRect(200, 200, 10, 10)).isNull());
    CHECK(IP::applyColorRegion(QImage(), color, QRect(0, 0, 10, 10)).isNull());

    // Defringe-only and chroma-only halos are checked independently too.
    EditParams onlyChroma;
    onlyChroma.chromaDenoise = 70;
    const QImage fullChroma = IP::applyColor(geom, onlyChroma, 1.0);
    const QImage chromaRoi = IP::applyColorRegion(geom, onlyChroma, QRect(37, 29, 53, 41), 1.0);
    CHECK(sameRgbBytes(chromaRoi, fullChroma.copy(QRect(37, 29, 53, 41))));

    EditParams onlyDefringe;
    onlyDefringe.defringe = 70;
    const QImage fullDefringe = IP::applyColor(geom, onlyDefringe, 1.0);
    const QImage defringeRoi = IP::applyColorRegion(geom, onlyDefringe, QRect(37, 29, 53, 41), 1.0);
    CHECK(sameRgbBytes(defringeRoi, fullDefringe.copy(QRect(37, 29, 53, 41))));

    EditParams onlyClarity;
    onlyClarity.clarity = 70;
    const QImage fullClarity = IP::applyColor(geom, onlyClarity, 1.0);
    const QRect clarityRois[] = {
        QRect(0, 0, 167, 113), QRect(37, 29, 53, 41), QRect(0, 0, 41, 29),
        QRect(126, 84, 41, 29), QRect(160, 107, 30, 20), QRect(-20, -15, 40, 35),
    };
    for (const QRect& r : clarityRois) {
        const QRect clamped = r.intersected(geom.rect());
        const QImage roi = IP::applyColorRegion(geom, onlyClarity, r, 1.0);
        CHECK(roi.size() == clamped.size());
        if (!roi.isNull() && !clamped.isEmpty())
            CHECK(sameRgbBytes(roi, fullClarity.copy(clamped)));
    }

    EditParams onlySharp;
    onlySharp.sharpness = 70;
    const QImage fullSharp = IP::applyColor(geom, onlySharp, 1.0);
    const QRect sharpRois[] = {
        QRect(0, 0, 167, 113), QRect(37, 29, 53, 41), QRect(0, 0, 41, 29),
        QRect(126, 84, 41, 29), QRect(160, 107, 30, 20), QRect(-20, -15, 40, 35),
    };
    for (const QRect& r : sharpRois) {
        const QRect clamped = r.intersected(geom.rect());
        const QImage roi = IP::applyColorRegion(geom, onlySharp, r, 1.0);
        CHECK(roi.size() == clamped.size());
        if (!roi.isNull() && !clamped.isEmpty())
            CHECK(sameRgbBytes(roi, fullSharp.copy(clamped)));
    }

    // Moriyama/DAIDO grain lattice must stay anchored at the full image
    // origin, otherwise panning the ROI visibly shifts the film grain.
    EditParams bw;
    bw.bw = true;
    bw.brightness = 8;
    bw.contrast = 15;
    bw.temp = 7;
    bw.tint = -4;
    bw.bwCrush = 60;
    bw.bwGrain = 42;
    bw.bwGrainSize = 55;
    bw.bwFilter = 1;
    bw.sharpness = 40;
    bw.clarity = 35;
    for (double grainScale : {1.0, 1.9, 3.0}) {
        const QImage fullBw = IP::applyColor(geom, bw, grainScale);
        const QRect bwRois[] = {
            QRect(0, 0, 167, 113),
            QRect(37, 29, 53, 41),
            QRect(0, 0, 41, 29),
            QRect(126, 84, 41, 29),
            QRect(160, 107, 30, 20),
            QRect(-20, -15, 40, 35),
        };
        for (const QRect& r : bwRois) {
            const QRect clamped = r.intersected(geom.rect());
            const QImage roi = IP::applyColorRegion(geom, bw, r, grainScale);
            CHECK(roi.size() == clamped.size());
            if (!roi.isNull() && !clamped.isEmpty())
                CHECK(sameRgbBytes(roi, fullBw.copy(clamped)));
        }
    }

    // Neutral colour path is a shallow byte copy of the geometry region.
    EditParams neutral;
    const QImage neutralRoi = IP::applyColorRegion(geom, neutral, QRect(5, 7, 23, 31), 1.0);
    CHECK(neutralRoi.size() == QSize(23, 31));
    CHECK(sameRgbBytes(neutralRoi, geom.copy(QRect(5, 7, 23, 31))));
}

// ---------------------------------------------------------------------------

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    // Deliberately corrupt inputs make Exiv2 log warnings to stderr; keep test
    // output clean. (The engine itself never mutates this global setting.)
    Exiv2::LogMsg::setLevel(Exiv2::LogMsg::mute);

    testNeutralAndIdentity();
    testQuarterTurnsAndCrop();
    testRotatedCrop();
    testStraighten();
    testColorPath();
    testAutoWhiteBalance();
    testAutoLevels();
    testMoriyama();
    testToneRegions();
    testHistogram();
    testFrameCache();
    testIoHelpers();
    testJpegExifAndSave();
    testExportOptions();
    testExifOrientations();
    testNonJpegAndCorrupt();
    testDngSupport();
    testColorControls();
    testOptimizedEdges();
    testColorRegion();
    testPerformance();

    std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
