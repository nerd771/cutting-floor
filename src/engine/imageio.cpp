// SPDX-License-Identifier: GPL-3.0-or-later
#include "imageio.h"
#include "imagepipeline.h"

#include <exiv2/exiv2.hpp>

#include <jpeglib.h>

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QScopeGuard>
#include <QTemporaryFile>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <limits>
#include <new>
#include <string>

namespace cf {
namespace ImageIO {

namespace {

// ---------------------------------------------------------------------------
// EXIF helpers
// ---------------------------------------------------------------------------

QString cleanExifText(QString s)
{
    s.remove(QChar('\0'));
    return s.simplified();
}

const Exiv2::Exifdatum* findExif(const Exiv2::ExifData& exif, const char* key)
{
    try {
        const auto it = exif.findKey(Exiv2::ExifKey(key));
        if (it != exif.end() && it->count() > 0)
            return &(*it);
    } catch (...) {
    }
    return nullptr;
}

QString exifText(const Exiv2::ExifData& exif, const char* key)
{
    const Exiv2::Exifdatum* d = findExif(exif, key);
    if (!d)
        return {};
    try {
        return cleanExifText(QString::fromStdString(d->toString()));
    } catch (...) {
        return {};
    }
}

bool exifNumber(const Exiv2::ExifData& exif, const char* key, double& out)
{
    const Exiv2::Exifdatum* d = findExif(exif, key);
    if (!d)
        return false;
    try {
        if (d->count() == 0)
            return false;
        const float v = d->toFloat(0);
        if (!std::isfinite(v))
            return false;
        out = static_cast<double>(v);
        return true;
    } catch (...) {
        return false;
    }
}

QString combineCamera(QString make, QString model)
{
    make = cleanExifText(std::move(make));
    model = cleanExifText(std::move(model));
    if (make.isEmpty())
        return model;
    if (model.isEmpty())
        return make;

    const QString lowerModel = model.toLower();
    const QString lowerMake = make.toLower();
    if (lowerModel.startsWith(lowerMake))
        return model; // "Canon" + "Canon EOS R5" -> "Canon EOS R5"

    // "NIKON CORPORATION" + "NIKON D850" -> "NIKON D850"
    const QString firstWord = lowerMake.section(QLatin1Char(' '), 0, 0);
    if (firstWord.size() >= 3 && lowerModel.startsWith(firstWord))
        return model;

    return make + QLatin1Char(' ') + model;
}

QString formatExposure(double seconds)
{
    if (!(seconds > 0.0) || !std::isfinite(seconds))
        return {};
    if (seconds < 0.999) {
        const long long denom = std::llround(1.0 / seconds);
        if (denom > 1)
            return QStringLiteral("1/%1 s").arg(denom);
    }
    QString s = QString::number(seconds, 'f', 1);
    if (s.endsWith(QLatin1String(".0")))
        s.chop(2);
    return s + QLatin1String(" s");
}

QString formatAperture(double fnumber)
{
    if (!(fnumber > 0.0) || !std::isfinite(fnumber))
        return {};
    const double rounded = std::round(fnumber);
    if (std::abs(fnumber - rounded) < 0.05)
        return QStringLiteral("f/%1").arg(static_cast<qint64>(rounded));
    return QStringLiteral("f/%1").arg(QString::number(fnumber, 'f', 1));
}

QString formatFocal(double mm)
{
    if (!(mm > 0.0) || !std::isfinite(mm))
        return {};
    const double rounded = std::round(mm);
    if (std::abs(mm - rounded) < 0.05)
        return QStringLiteral("%1 mm").arg(static_cast<qint64>(rounded));
    return QStringLiteral("%1 mm").arg(QString::number(mm, 'f', 1));
}

// ---------------------------------------------------------------------------
// libjpeg error handling (setjmp based, never aborts the process)
// ---------------------------------------------------------------------------

struct JpegErrorMgr {
    jpeg_error_mgr pub;
    jmp_buf jump;
    char message[JMSG_LENGTH_MAX];
};

void jpegErrorExit(j_common_ptr cinfo)
{
    auto* err = reinterpret_cast<JpegErrorMgr*>(cinfo->err);
    err->message[0] = '\0';
    (*cinfo->err->format_message)(cinfo, err->message);
    longjmp(err->jump, 1);
}

void jpegSilentOutput(j_common_ptr)
{
    // Suppress libjpeg's stderr chatter; errors go through jpegErrorExit.
}

void jpegWarningsAreErrors(j_common_ptr cinfo, int msg_level)
{
    // Corrupt/truncated data warnings abort the decode so callers get an
    // error instead of a silently damaged frame.
    if (msg_level < 0)
        jpegErrorExit(cinfo);
}

bool looksLikeJpeg(const QString& path, bool* openFailed = nullptr)
{
    if (openFailed)
        *openFailed = false;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (openFailed)
            *openFailed = true;
        return false;
    }
    const QByteArray head = f.read(3);
    return head.size() == 3 && static_cast<unsigned char>(head[0]) == 0xFF
        && static_cast<unsigned char>(head[1]) == 0xD8
        && static_cast<unsigned char>(head[2]) == 0xFF;
}

bool probeJpeg(const QString& path, int& width, int& height, QString& error)
{
    const QByteArray native = QFile::encodeName(path);
    FILE* fp = std::fopen(native.constData(), "rb");
    if (!fp) {
        error = QStringLiteral("Cannot open file: %1").arg(path);
        return false;
    }

    jpeg_decompress_struct cinfo{};
    JpegErrorMgr jerr{};
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = jpegErrorExit;
    jerr.pub.output_message = jpegSilentOutput;
    jerr.pub.emit_message = jpegWarningsAreErrors;
    jerr.message[0] = '\0';

    if (setjmp(jerr.jump)) {
        error = QString::fromLocal8Bit(jerr.message[0] ? jerr.message : "Invalid JPEG data");
        jpeg_destroy_decompress(&cinfo);
        std::fclose(fp);
        return false;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_stdio_src(&cinfo, fp);
    jpeg_read_header(&cinfo, TRUE);
    width = static_cast<int>(cinfo.image_width);
    height = static_cast<int>(cinfo.image_height);
    jpeg_abort_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    std::fclose(fp);
    if (width <= 0 || height <= 0) {
        error = QStringLiteral("Invalid JPEG dimensions");
        return false;
    }
    return true;
}

struct RawJpeg {
    QImage image; // RGB888, not yet EXIF oriented
    QString error;
    int fullWidth = 0;
    int fullHeight = 0;
};

// Decode one JPEG at the requested DCT scale (scaleNum/scaleDenom).
RawJpeg decodeJpegAtScale(const QString& path, unsigned scaleNum, unsigned scaleDenom)
{
    RawJpeg out;
    const QByteArray native = QFile::encodeName(path);
    FILE* fp = std::fopen(native.constData(), "rb");
    if (!fp) {
        out.error = QStringLiteral("Cannot open file: %1").arg(path);
        return out;
    }

    jpeg_decompress_struct cinfo{};
    JpegErrorMgr jerr{};
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = jpegErrorExit;
    jerr.pub.output_message = jpegSilentOutput;
    jerr.pub.emit_message = jpegWarningsAreErrors;
    jerr.message[0] = '\0';

    // These live across longjmp, so keep them volatile / trivially clean-up-able.
    QImage* volatile pending = nullptr;
    unsigned char* volatile cmykRow = nullptr;

    if (setjmp(jerr.jump)) {
        out.error = QString::fromLocal8Bit(jerr.message[0] ? jerr.message : "Invalid or corrupt JPEG data");
        out.fullWidth = 0; // do not leave longjmp-clobbered values behind
        out.fullHeight = 0;
        jpeg_destroy_decompress(&cinfo);
        delete pending;
        std::free(cmykRow);
        std::fclose(fp);
        return out;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_stdio_src(&cinfo, fp);
    jpeg_read_header(&cinfo, TRUE);
    out.fullWidth = static_cast<int>(cinfo.image_width);
    out.fullHeight = static_cast<int>(cinfo.image_height);

    const bool cmyk = cinfo.jpeg_color_space == JCS_CMYK || cinfo.jpeg_color_space == JCS_YCCK;
    cinfo.out_color_space = cmyk ? JCS_CMYK : JCS_RGB;
    cinfo.scale_num = scaleNum;
    cinfo.scale_denom = scaleDenom;
    jpeg_start_decompress(&cinfo);

    const int dw = static_cast<int>(cinfo.output_width);
    const int dh = static_cast<int>(cinfo.output_height);
    const int comps = cinfo.output_components;
    if (dw <= 0 || dh <= 0 || (comps != 3 && !(cmyk && comps == 4))) {
        jpeg_abort_decompress(&cinfo);
        jpeg_destroy_decompress(&cinfo);
        std::fclose(fp);
        out.error = QStringLiteral("Unsupported JPEG colour format");
        return out;
    }

    pending = new (std::nothrow) QImage(dw, dh, QImage::Format_RGB888);
    if (!pending || pending->isNull()) {
        jpeg_abort_decompress(&cinfo);
        jpeg_destroy_decompress(&cinfo);
        delete pending;
        std::fclose(fp);
        out.error = QStringLiteral("Out of memory decoding JPEG");
        return out;
    }

    if (!cmyk) {
        while (cinfo.output_scanline < cinfo.output_height) {
            JSAMPROW row = pending->scanLine(static_cast<int>(cinfo.output_scanline));
            jpeg_read_scanlines(&cinfo, &row, 1);
        }
    } else {
        cmykRow = static_cast<unsigned char*>(std::malloc(static_cast<size_t>(dw) * 4));
        if (!cmykRow) {
            jpeg_abort_decompress(&cinfo);
            jpeg_destroy_decompress(&cinfo);
            delete pending;
            std::fclose(fp);
            out.error = QStringLiteral("Out of memory decoding JPEG");
            return out;
        }
        const bool adobe = cinfo.saw_Adobe_marker != 0;
        while (cinfo.output_scanline < cinfo.output_height) {
            const int y = static_cast<int>(cinfo.output_scanline);
            JSAMPROW row = cmykRow;
            jpeg_read_scanlines(&cinfo, &row, 1);
            const unsigned char* s = cmykRow;
            unsigned char* d = pending->scanLine(y);
            if (adobe) {
                // Adobe CMYK/YCCK stores inverted values: 255 = no ink.
                for (int x = 0; x < dw; ++x, s += 4, d += 3) {
                    const unsigned k = s[3];
                    d[0] = static_cast<unsigned char>((static_cast<unsigned>(s[0]) * k + 127u) / 255u);
                    d[1] = static_cast<unsigned char>((static_cast<unsigned>(s[1]) * k + 127u) / 255u);
                    d[2] = static_cast<unsigned char>((static_cast<unsigned>(s[2]) * k + 127u) / 255u);
                }
            } else {
                // Plain CMYK: 0 = no ink, 255 = full ink.
                for (int x = 0; x < dw; ++x, s += 4, d += 3) {
                    const unsigned ik = 255u - s[3];
                    d[0] = static_cast<unsigned char>(((255u - s[0]) * ik + 127u) / 255u);
                    d[1] = static_cast<unsigned char>(((255u - s[1]) * ik + 127u) / 255u);
                    d[2] = static_cast<unsigned char>(((255u - s[2]) * ik + 127u) / 255u);
                }
            }
        }
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    std::fclose(fp);
    out.image = std::move(*pending);
    delete pending;
    std::free(cmykRow);
    return out;
}

// Decode a JPEG, choosing a DCT scale for proxies, then post-scale to the exact
// target dimensions. maxDim <= 0 means full resolution.
QImage decodeJpegScaled(const QString& path, int maxDim, int* fullW, int* fullH, QString* error)
{
    int w = 0, h = 0;
    QString err;
    if (!probeJpeg(path, w, h, err)) {
        if (error)
            *error = err;
        return QImage();
    }
    if (fullW)
        *fullW = w;
    if (fullH)
        *fullH = h;

    int tw = w;
    int th = h;
    int firstScale = 8; // scaleNum/8
    if (maxDim > 0) {
        const int longSide = std::max(w, h);
        if (longSide > maxDim) {
            const double s = static_cast<double>(maxDim) / static_cast<double>(longSide);
            tw = std::clamp(static_cast<int>(std::lround(w * s)), 1, w);
            th = std::clamp(static_cast<int>(std::lround(h * s)), 1, h);
            if (w >= h)
                tw = std::min(tw, maxDim);
            else
                th = std::min(th, maxDim);
            firstScale = 8;
            for (int cand = 1; cand <= 8; ++cand) {
                const int dw = (w * cand + 7) / 8;
                const int dh = (h * cand + 7) / 8;
                if (dw >= tw && dh >= th) {
                    firstScale = cand;
                    break;
                }
            }
        }
    }

    QImage img;
    QString lastError;
    int attempts = 0;
    for (int cand = firstScale; cand <= 8 && attempts < 2; ++cand) {
        ++attempts;
        RawJpeg raw = decodeJpegAtScale(path, static_cast<unsigned>(cand), 8u);
        if (raw.error.isEmpty() && !raw.image.isNull()) {
            img = std::move(raw.image);
            break;
        }
        lastError = raw.error.isEmpty() ? QStringLiteral("Failed to decode JPEG") : raw.error;
        if (raw.fullWidth <= 0)
            break; // header failure: other scales will fail too
    }
    if (img.isNull()) {
        if (error)
            *error = lastError;
        return QImage();
    }
    if (img.width() != tw || img.height() != th) {
        QImage scaled = img.scaled(tw, th, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        if (!scaled.isNull())
            img = scaled;
    }
    if (img.format() != QImage::Format_RGB888)
        img = img.convertToFormat(QImage::Format_RGB888);
    if (error)
        error->clear();
    return img;
}

// Physically apply EXIF orientation (1..8) to an RGB888 image.
QImage orientImage(const QImage& src, int orientation)
{
    if (src.isNull() || orientation <= 1 || orientation > 8)
        return src;
    const int W = src.width();
    const int H = src.height();
    const bool swap = orientation >= 5;
    QImage out(swap ? H : W, swap ? W : H, QImage::Format_RGB888);
    if (out.isNull())
        return src;

    const int outW = out.width();
    const int outH = out.height();
    for (int yd = 0; yd < outH; ++yd) {
        uchar* drow = out.scanLine(yd);
        for (int xd = 0; xd < outW; ++xd) {
            int xs = xd;
            int ys = yd;
            switch (orientation) {
            case 2: xs = W - 1 - xd; ys = yd; break;
            case 3: xs = W - 1 - xd; ys = H - 1 - yd; break;
            case 4: xs = xd; ys = H - 1 - yd; break;
            case 5: xs = yd; ys = xd; break;
            case 6: xs = yd; ys = H - 1 - xd; break;
            case 7: xs = W - 1 - yd; ys = H - 1 - xd; break;
            case 8: xs = W - 1 - yd; ys = xd; break;
            default: break;
            }
            const uchar* s = src.constScanLine(ys) + xs * 3;
            uchar* d = drow + xd * 3;
            d[0] = s[0];
            d[1] = s[1];
            d[2] = s[2];
        }
    }
    return out;
}

// Non-JPEG formats through QImageReader (auto transform + scaled decode).
// Some handlers (PNG today) do not expose EXIF orientation through
// QImageReader::transformation(); in that case the EXIF orientation is baked
// in here so non-JPEG pixels follow the same contract as JPEGs.
QImage decodeWithQt(const QString& path, int maxDim, int exifOrientation, QSize* rawSizeOut, QString* error)
{
    QImageReader reader(path);
    reader.setAutoTransform(true);
    const QImageIOHandler::Transformations readerTransform = reader.transformation();
    const QSize raw = reader.size();
    if (rawSizeOut)
        *rawSizeOut = raw;

    if (maxDim > 0 && raw.isValid() && !raw.isEmpty()) {
        const int longSide = std::max(raw.width(), raw.height());
        if (longSide > maxDim) {
            const double s = static_cast<double>(maxDim) / static_cast<double>(longSide);
            const int tw = std::max(1, static_cast<int>(std::lround(raw.width() * s)));
            const int th = std::max(1, static_cast<int>(std::lround(raw.height() * s)));
            reader.setScaledSize(QSize(tw, th));
        }
    }

    QImage img = reader.read();
    if (img.isNull()) {
        if (error) {
            const QString e = reader.errorString();
            *error = e.isEmpty() ? QStringLiteral("Unsupported or corrupt image: %1").arg(path) : e;
        }
        return QImage();
    }
    if (img.format() != QImage::Format_RGB888)
        img = img.convertToFormat(QImage::Format_RGB888);

    if (exifOrientation > 1 && exifOrientation <= 8
        && readerTransform == QImageIOHandler::TransformationNone) {
        const QImage oriented = orientImage(img, exifOrientation);
        if (!oriented.isNull())
            img = oriented;
    }

    if (maxDim > 0 && std::max(img.width(), img.height()) > maxDim) {
        // Safety net for handlers that ignored setScaledSize().
        const int longSide = std::max(img.width(), img.height());
        const double s = static_cast<double>(maxDim) / static_cast<double>(longSide);
        const int tw = std::max(1, static_cast<int>(std::lround(img.width() * s)));
        const int th = std::max(1, static_cast<int>(std::lround(img.height() * s)));
        QImage scaled = img.scaled(tw, th, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        if (!scaled.isNull())
            img = scaled;
    }
    if (img.format() != QImage::Format_RGB888)
        img = img.convertToFormat(QImage::Format_RGB888);
    if (error)
        error->clear();
    return img;
}

// ---------------------------------------------------------------------------
// JPEG encoding + metadata transfer for saveJpeg()
// ---------------------------------------------------------------------------

bool encodeJpegFile(const QImage& image, const QString& path, int quality, QString& error)
{
    QImage rgb = image.format() == QImage::Format_RGB888 ? image : image.convertToFormat(QImage::Format_RGB888);
    if (rgb.isNull() || rgb.width() <= 0 || rgb.height() <= 0) {
        error = QStringLiteral("No image data to encode");
        return false;
    }
    const int w = rgb.width();
    const int h = rgb.height();
    if (w > JPEG_MAX_DIMENSION || h > JPEG_MAX_DIMENSION) {
        error = QStringLiteral("Image is too large for JPEG");
        return false;
    }

    const QByteArray native = QFile::encodeName(path);
    FILE* fp = std::fopen(native.constData(), "wb");
    if (!fp) {
        error = QStringLiteral("Cannot open temporary file for writing: %1").arg(QString::fromLocal8Bit(std::strerror(errno)));
        return false;
    }

    jpeg_compress_struct cinfo{};
    JpegErrorMgr jerr{};
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = jpegErrorExit;
    jerr.pub.output_message = jpegSilentOutput;
    jerr.message[0] = '\0';

    if (setjmp(jerr.jump)) {
        error = QString::fromLocal8Bit(jerr.message[0] ? jerr.message : "JPEG encode error");
        jpeg_destroy_compress(&cinfo);
        std::fclose(fp);
        return false;
    }

    jpeg_create_compress(&cinfo);
    jpeg_stdio_dest(&cinfo, fp);
    cinfo.image_width = static_cast<JDIMENSION>(w);
    cinfo.image_height = static_cast<JDIMENSION>(h);
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, std::clamp(quality, 1, 100), TRUE);
    cinfo.dct_method = JDCT_ISLOW;
    jpeg_start_compress(&cinfo, TRUE);
    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW row = rgb.scanLine(static_cast<int>(cinfo.next_scanline));
        jpeg_write_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);
    const bool closeOk = std::fclose(fp) == 0;
    if (!closeOk) {
        error = QStringLiteral("Failed to flush JPEG file");
        return false;
    }
    return true;
}

// Copies EXIF / IPTC / XMP from sourcePath to the freshly encoded tempPath,
// strips the stale EXIF thumbnail, forces Orientation=1 and updates dimensions.
bool transferJpegMetadata(const QString& sourcePath, const QString& tempPath, int width, int height, QString& error)
{
    try {
        Exiv2::ExifData exif;
        Exiv2::IptcData iptc;
        Exiv2::XmpData xmp;

        if (!sourcePath.isEmpty() && QFileInfo::exists(sourcePath)) {
            try {
                const QByteArray nativeSrc = QFile::encodeName(sourcePath);
                auto src = Exiv2::ImageFactory::open(std::string(nativeSrc.constData()));
                if (src) {
                    src->readMetadata();
                    exif = src->exifData();
                    iptc = src->iptcData();
                    xmp = src->xmpData();
                }
            } catch (...) {
                // Missing or unreadable source metadata: start clean.
                exif.clear();
                iptc.clear();
                xmp.clear();
            }
        }

        const QByteArray nativeTmp = QFile::encodeName(tempPath);
        auto dst = Exiv2::ImageFactory::open(std::string(nativeTmp.constData()));
        if (!dst) {
            error = QStringLiteral("Cannot open temporary JPEG for metadata");
            return false;
        }
        dst->readMetadata();

        // Drop any embedded EXIF thumbnail (IFD1) inherited from the source.
        try {
            Exiv2::ExifThumb thumb(exif);
            thumb.erase();
        } catch (...) {
        }

        // Pixels are already physically oriented: no rotation may be re-applied.
        exif["Exif.Image.Orientation"] = static_cast<uint16_t>(1);

        auto updateIfPresent = [&exif](const char* key, uint32_t value) {
            try {
                const auto it = exif.findKey(Exiv2::ExifKey(key));
                if (it != exif.end())
                    *it = value;
            } catch (...) {
            }
        };
        updateIfPresent("Exif.Photo.PixelXDimension", static_cast<uint32_t>(width));
        updateIfPresent("Exif.Photo.PixelYDimension", static_cast<uint32_t>(height));
        updateIfPresent("Exif.Image.ImageWidth", static_cast<uint32_t>(width));
        updateIfPresent("Exif.Image.ImageLength", static_cast<uint32_t>(height));

        dst->setExifData(exif);
        dst->setIptcData(iptc);
        dst->setXmpData(xmp);
        dst->writeMetadata();
        return true;
    } catch (const Exiv2::Error& e) {
        error = QStringLiteral("Metadata error: %1").arg(QString::fromUtf8(e.what()));
        return false;
    } catch (const std::exception& e) {
        error = QStringLiteral("Metadata error: %1").arg(QString::fromUtf8(e.what()));
        return false;
    } catch (...) {
        error = QStringLiteral("Unknown metadata error");
        return false;
    }
}

} // namespace

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

QImage decodeScaled(const QString& path, int maxDim, QString* error)
{
    QString localError;
    QString* err = error ? error : &localError;
    err->clear();

    if (path.isEmpty()) {
        *err = QStringLiteral("Empty image path");
        return QImage();
    }
    const QFileInfo fi(path);
    if (!fi.exists() || !fi.isFile()) {
        *err = QStringLiteral("File not found: %1").arg(path);
        return QImage();
    }

    bool openFailed = false;
    const bool jpeg = looksLikeJpeg(path, &openFailed);
    if (openFailed) {
        *err = QStringLiteral("Cannot open file: %1").arg(path);
        return QImage();
    }

    if (jpeg) {
        QString decodeError;
        QImage raw = decodeJpegScaled(path, maxDim, nullptr, nullptr, &decodeError);
        if (raw.isNull()) {
            *err = decodeError.isEmpty() ? QStringLiteral("Failed to decode JPEG") : decodeError;
            return QImage();
        }
        // Orientation is only queried once the JPEG itself decoded cleanly, so
        // corrupt files fail fast without invoking Exiv2.
        const int ori = readOrientation(path);
        QImage oriented = orientImage(raw, ori);
        if (oriented.isNull()) {
            *err = QStringLiteral("Failed to orient decoded image");
            return QImage();
        }
        return oriented;
    }
    const int ori = readOrientation(path);
    return decodeWithQt(path, maxDim, ori, nullptr, err);
}

QImage decodeFull(const QString& path, QString* error, int* orientationOut)
{
    if (orientationOut)
        *orientationOut = 1;
    QString localError;
    QString* err = error ? error : &localError;
    err->clear();

    if (path.isEmpty()) {
        *err = QStringLiteral("Empty image path");
        return QImage();
    }
    const QFileInfo fi(path);
    if (!fi.exists() || !fi.isFile()) {
        *err = QStringLiteral("File not found: %1").arg(path);
        return QImage();
    }

    bool openFailed = false;
    const bool jpeg = looksLikeJpeg(path, &openFailed);
    if (openFailed) {
        *err = QStringLiteral("Cannot open file: %1").arg(path);
        return QImage();
    }

    if (jpeg) {
        QString decodeError;
        QImage raw = decodeJpegScaled(path, 0, nullptr, nullptr, &decodeError);
        if (raw.isNull()) {
            *err = decodeError.isEmpty() ? QStringLiteral("Failed to decode JPEG") : decodeError;
            return QImage();
        }
        const int ori = readOrientation(path);
        if (orientationOut)
            *orientationOut = ori;
        QImage oriented = orientImage(raw, ori);
        if (oriented.isNull()) {
            *err = QStringLiteral("Failed to orient decoded image");
            return QImage();
        }
        return oriented;
    }
    const int ori = readOrientation(path);
    if (orientationOut)
        *orientationOut = ori;
    return decodeWithQt(path, 0, ori, nullptr, err);
}

LoadedFrame loadProxy(const QString& path, int maxDim)
{
    LoadedFrame frame;
    frame.path = path;
    frame.orientation = 1;

    if (path.isEmpty()) {
        frame.error = QStringLiteral("Empty image path");
        return frame;
    }
    const QFileInfo fi(path);
    if (!fi.exists() || !fi.isFile()) {
        frame.error = QStringLiteral("File not found: %1").arg(path);
        return frame;
    }
    if (!fi.isReadable()) {
        frame.error = QStringLiteral("File is not readable: %1").arg(path);
        return frame;
    }

    bool openFailed = false;
    const bool jpeg = looksLikeJpeg(path, &openFailed);
    if (openFailed) {
        frame.error = QStringLiteral("Cannot open file: %1").arg(path);
        return frame;
    }

    if (jpeg) {
        int fullW = 0, fullH = 0;
        QString decodeError;
        QImage raw = decodeJpegScaled(path, maxDim, &fullW, &fullH, &decodeError);
        if (raw.isNull()) {
            frame.error = decodeError.isEmpty() ? QStringLiteral("Failed to decode JPEG") : decodeError;
            return frame;
        }
        int ori = 1;
        frame.exif = readExif(path, &ori);
        frame.orientation = (ori >= 1 && ori <= 8) ? ori : 1;
        frame.proxy = orientImage(raw, frame.orientation);
        if (frame.proxy.isNull()) {
            frame.error = QStringLiteral("Failed to orient decoded image");
            return frame;
        }
        // originalWidth/Height are the full, already EXIF-oriented dimensions.
        if (frame.orientation >= 5) {
            frame.originalWidth = fullH;
            frame.originalHeight = fullW;
        } else {
            frame.originalWidth = fullW;
            frame.originalHeight = fullH;
        }
    } else {
        int ori = 1;
        frame.exif = readExif(path, &ori);
        frame.orientation = (ori >= 1 && ori <= 8) ? ori : 1;
        QSize rawSize;
        QString decodeError;
        QImage img = decodeWithQt(path, maxDim, frame.orientation, &rawSize, &decodeError);
        if (img.isNull()) {
            frame.error = decodeError.isEmpty() ? QStringLiteral("Failed to decode image") : decodeError;
            return frame;
        }
        frame.proxy = img;
        if (rawSize.isValid() && !rawSize.isEmpty()) {
            if (frame.orientation >= 5) {
                frame.originalWidth = rawSize.height();
                frame.originalHeight = rawSize.width();
            } else {
                frame.originalWidth = rawSize.width();
                frame.originalHeight = rawSize.height();
            }
        } else {
            frame.originalWidth = img.width();
            frame.originalHeight = img.height();
        }
    }

    if (frame.proxy.format() != QImage::Format_RGB888)
        frame.proxy = frame.proxy.convertToFormat(QImage::Format_RGB888);
    if (frame.proxy.isNull()) {
        frame.error = QStringLiteral("Failed to convert image to RGB888");
        return frame;
    }
    frame.ok = true;
    frame.error.clear();
    return frame;
}

ExifInfo readExif(const QString& path, int* orientationOut)
{
    if (orientationOut)
        *orientationOut = 1;
    ExifInfo info;
    if (path.isEmpty())
        return info;

    int ori = 1;
    try {
        const QByteArray native = QFile::encodeName(path);
        auto image = Exiv2::ImageFactory::open(std::string(native.constData()));
        if (!image)
            return info;
        image->readMetadata();
        const Exiv2::ExifData& exif = image->exifData();
        info.hasExif = !exif.empty();

        double v = 0.0;
        if (exifNumber(exif, "Exif.Image.Orientation", v)) {
            const long long iv = std::llround(v);
            if (iv >= 1 && iv <= 8)
                ori = static_cast<int>(iv);
        }

        info.camera = combineCamera(exifText(exif, "Exif.Image.Make"), exifText(exif, "Exif.Image.Model"));

        const char* dateKeys[] = {"Exif.Photo.DateTimeOriginal", "Exif.Photo.DateTimeDigitized", "Exif.Image.DateTime"};
        for (const char* key : dateKeys) {
            const QString dt = exifText(exif, key);
            if (!dt.isEmpty() && !dt.startsWith(QLatin1String("0000"))) {
                info.dateTime = dt;
                break;
            }
        }

        if (exifNumber(exif, "Exif.Photo.ExposureTime", v) && v > 0.0)
            info.exposure = formatExposure(v);
        else if (exifNumber(exif, "Exif.Photo.ShutterSpeedValue", v))
            info.exposure = formatExposure(std::pow(2.0, -v));

        if (exifNumber(exif, "Exif.Photo.FNumber", v) && v > 0.0)
            info.aperture = formatAperture(v);
        else if (exifNumber(exif, "Exif.Photo.ApertureValue", v))
            info.aperture = formatAperture(std::pow(2.0, v / 2.0));

        const char* isoKeys[] = {"Exif.Photo.ISOSpeedRatings", "Exif.Photo.PhotographicSensitivity", "Exif.Photo.ISOSpeed"};
        for (const char* key : isoKeys) {
            if (exifNumber(exif, key, v) && v > 0.0) {
                info.iso = QStringLiteral("ISO %1").arg(static_cast<qint64>(std::llround(v)));
                break;
            }
        }

        if (exifNumber(exif, "Exif.Photo.FocalLength", v) && v > 0.0)
            info.focal = formatFocal(v);
        else if (exifNumber(exif, "Exif.Photo.FocalLengthIn35mmFilm", v) && v > 0.0)
            info.focal = formatFocal(v);

        info.lens = exifText(exif, "Exif.Photo.LensModel");
    } catch (...) {
        if (orientationOut)
            *orientationOut = 1;
        return ExifInfo{};
    }

    if (orientationOut)
        *orientationOut = ori;
    return info;
}

int readOrientation(const QString& path)
{
    int ori = 1;
    readExif(path, &ori);
    return (ori >= 1 && ori <= 8) ? ori : 1;
}

SaveResult saveJpeg(const QImage& image, const QString& sourcePath, const QString& outputPath, int quality)
{
    SaveResult result;
    result.outputPath = outputPath;

    if (image.isNull() || image.width() <= 0 || image.height() <= 0) {
        result.error = QStringLiteral("No image to save");
        return result;
    }
    if (outputPath.isEmpty()) {
        result.error = QStringLiteral("Empty output path");
        return result;
    }

    const QFileInfo outInfo(outputPath);
    const QDir outDir = outInfo.absoluteDir();
    if (!outDir.exists()) {
        result.error = QStringLiteral("Output folder does not exist: %1").arg(outDir.absolutePath());
        return result;
    }
    if (outInfo.exists() && outInfo.isDir()) {
        result.error = QStringLiteral("Output path is a directory: %1").arg(outputPath);
        return result;
    }

    // Unique temp file in the destination directory (ends in XXXXXX so
    // QTemporaryFile replaces it), renamed atomically over outputPath at the end.
    QTemporaryFile tempFile(outDir.filePath(QStringLiteral(".cf-export-XXXXXX")));
    tempFile.setAutoRemove(false);
    if (!tempFile.open()) {
        result.error = QStringLiteral("Cannot create temporary file in %1").arg(outDir.absolutePath());
        return result;
    }
    const QString tempPath = tempFile.fileName();
    tempFile.close();
    auto cleanup = qScopeGuard([&tempPath]() {
        if (!tempPath.isEmpty())
            QFile::remove(tempPath);
    });

    QString error;
    if (!encodeJpegFile(image, tempPath, std::clamp(quality, 1, 100), error)) {
        result.error = error.isEmpty() ? QStringLiteral("JPEG encoding failed") : error;
        return result;
    }
    if (!transferJpegMetadata(sourcePath, tempPath, image.width(), image.height(), error)) {
        result.error = error.isEmpty() ? QStringLiteral("Writing metadata failed") : error;
        return result;
    }

    // Preserve permissions of an existing destination, else use 0644.
    QFileDevice::Permissions perms;
    if (outInfo.exists()) {
        perms = outInfo.permissions();
    } else {
        perms = QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadGroup | QFileDevice::ReadOther;
    }
    QFile::setPermissions(tempPath, perms);

    const QByteArray from = QFile::encodeName(tempPath);
    const QByteArray to = QFile::encodeName(outputPath);
    if (std::rename(from.constData(), to.constData()) != 0) {
        result.error = QStringLiteral("Cannot replace %1: %2")
                           .arg(outputPath, QString::fromLocal8Bit(std::strerror(errno)));
        return result;
    }
    cleanup.dismiss();

    result.ok = true;
    result.error.clear();
    result.outputPath = outputPath;
    result.width = image.width();
    result.height = image.height();
    const QFileInfo written(outputPath);
    result.bytes = written.exists() ? written.size() : 0;
    return result;
}

SaveResult exportEdited(const QString& sourcePath, const EditParams& params, int quality, const QString& outputPath)
{
    SaveResult result;
    result.outputPath = outputPath;

    QString decodeError;
    QImage base = decodeFull(sourcePath, &decodeError);
    if (base.isNull()) {
        result.error = decodeError.isEmpty()
            ? QStringLiteral("Could not decode source image: %1").arg(sourcePath)
            : decodeError;
        return result;
    }

    QImage geometry = ImagePipeline::applyGeometry(base, params, true);
    if (geometry.isNull()) {
        result.error = QStringLiteral("Geometry processing failed");
        return result;
    }

    const double fullLongSide = static_cast<double>(std::max(base.width(), base.height()));
    const double grainScale = std::max(1.0, fullLongSide / static_cast<double>(kProxyMaxDim));
    QImage rendered = ImagePipeline::applyColor(geometry, params, grainScale);
    if (rendered.isNull()) {
        result.error = QStringLiteral("Colour processing failed");
        return result;
    }

    return saveJpeg(rendered, sourcePath, outputPath, quality);
}

QString editedCopyPath(const QString& sourcePath)
{
    const QFileInfo fi(sourcePath);
    const QString dir = fi.path();
    const QString name = fi.completeBaseName() + QStringLiteral("_edited.jpg");
    if (dir.isEmpty() || dir == QLatin1String("."))
        return name;
    return dir + QLatin1Char('/') + name;
}

bool isJpegPath(const QString& path)
{
    const QString suffix = QFileInfo(path).suffix().toLower();
    return suffix == QLatin1String("jpg") || suffix == QLatin1String("jpeg");
}

QStringList supportedSuffixes()
{
    return {QStringLiteral("jpg"), QStringLiteral("jpeg"), QStringLiteral("png"),
            QStringLiteral("webp"), QStringLiteral("bmp")};
}

} // namespace ImageIO
} // namespace cf
