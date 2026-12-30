// SPDX-License-Identifier: GPL-3.0-or-later
#include "imageio.h"
#include "imagepipeline.h"

#include <exiv2/exiv2.hpp>
#include <libraw/libraw.h>

#include <jpeglib.h>

#include <QBuffer>
#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QImageWriter>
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

bool exifRational(const Exiv2::ExifData& exif, const char* key, double& out)
{
    const Exiv2::Exifdatum* d = findExif(exif, key);
    if (!d || d->count() == 0)
        return false;
    try {
        const Exiv2::Rational r = d->toRational(0);
        if (r.second != 0) {
            const double v = static_cast<double>(r.first) / static_cast<double>(r.second);
            if (std::isfinite(v)) {
                out = v;
                return true;
            }
        }
    } catch (...) {
    }
    try {
        const std::string raw = d->toString();
        const QString text = cleanExifText(QString::fromStdString(raw));
        const int slash = text.indexOf(QLatin1Char('/'));
        if (slash > 0) {
            bool okNum = false;
            bool okDen = false;
            const double num = text.left(slash).trimmed().toDouble(&okNum);
            const double den = text.mid(slash + 1).trimmed().toDouble(&okDen);
            if (okNum && okDen && den != 0.0) {
                const double v = num / den;
                if (std::isfinite(v)) {
                    out = v;
                    return true;
                }
            }
        }
        bool ok = false;
        const double v = text.toDouble(&ok);
        if (ok && std::isfinite(v)) {
            out = v;
            return true;
        }
    } catch (...) {
    }
    return false;
}

QString formatExposureBias(double ev)
{
    if (!std::isfinite(ev))
        return {};
    const double rounded = std::round(ev * 10.0) / 10.0;
    if (std::abs(rounded) < 0.05)
        return QStringLiteral("0.0 EV");
    const QChar sign = rounded > 0.0 ? QLatin1Char('+') : QLatin1Char('-');
    return QString(sign) + QString::number(std::abs(rounded), 'f', 1) + QStringLiteral(" EV");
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

// Parse the Orientation tag (0x0112) out of a TIFF structure. `tiff` points at
// the TIFF header (after the "Exif\0\0" prefix). Returns 0 when not found.
int parseTiffOrientation(const uchar* tiff, int size)
{
    if (!tiff || size < 8)
        return 0;
    const bool little = tiff[0] == 'I' && tiff[1] == 'I';
    const bool big = tiff[0] == 'M' && tiff[1] == 'M';
    if (!little && !big)
        return 0;
    const auto u16 = [&](int off) -> int {
        if (off < 0 || off + 2 > size)
            return -1;
        return little ? (int(tiff[off]) | (int(tiff[off + 1]) << 8))
                      : ((int(tiff[off]) << 8) | int(tiff[off + 1]));
    };
    const auto u32 = [&](int off) -> quint32 {
        if (off < 0 || off + 4 > size)
            return 0xFFFFFFFFu;
        if (little)
            return quint32(tiff[off]) | (quint32(tiff[off + 1]) << 8)
                | (quint32(tiff[off + 2]) << 16) | (quint32(tiff[off + 3]) << 24);
        return (quint32(tiff[off]) << 24) | (quint32(tiff[off + 1]) << 16)
            | (quint32(tiff[off + 2]) << 8) | quint32(tiff[off + 3]);
    };
    if (u16(2) != 42)
        return 0;
    const quint32 ifdOff = u32(4);
    if (ifdOff == 0xFFFFFFFFu || ifdOff > static_cast<quint32>(size) - 2u)
        return 0;
    const int count = u16(static_cast<int>(ifdOff));
    if (count <= 0)
        return 0;
    int pos = static_cast<int>(ifdOff) + 2;
    for (int i = 0; i < count; ++i, pos += 12) {
        if (pos + 12 > size)
            break;
        if (u16(pos) != 0x0112)
            continue;
        const int type = u16(pos + 2);
        const quint32 cnt = u32(pos + 4);
        if (type == 3 && cnt >= 1) {
            const int v = u16(pos + 8);
            if (v >= 1 && v <= 8)
                return v;
        }
        return 0;
    }
    return 0;
}

int orientationFromSavedMarkers(const jpeg_decompress_struct& cinfo)
{
    for (jpeg_saved_marker_ptr m = cinfo.marker_list; m; m = m->next) {
        if (m->marker != JPEG_APP0 + 1 || m->data_length < 14)
            continue;
        if (std::memcmp(m->data, "Exif\0\0", 6) != 0)
            continue;
        const int ori = parseTiffOrientation(m->data + 6, static_cast<int>(m->data_length) - 6);
        if (ori >= 1 && ori <= 8)
            return ori;
    }
    return 1;
}

struct RawJpeg {
    QImage image; // RGB888, not yet EXIF oriented, already at target size
    QString error;
    int fullWidth = 0;
    int fullHeight = 0;
    int orientation = 1;
    bool notJpeg = false;   // file opened, but it does not start with SOI
    bool openFailed = false;
};

// Decode a JPEG in a single open/header-parse pass. Chooses a DCT scale for
// proxies (maxDim > 0), then post-scales to the exact target dimensions.
// EXIF orientation is taken from the APP1 marker already saved by libjpeg, so
// thumbnail/proxy decoding never needs a second file open or Exiv2.
RawJpeg decodeJpegScaledRaw(const QString& path, int maxDim)
{
    RawJpeg out;
    const QByteArray native = QFile::encodeName(path);
    FILE* fp = std::fopen(native.constData(), "rb");
    if (!fp) {
        out.openFailed = true;
        out.error = errno == ENOENT
            ? QStringLiteral("File not found: %1").arg(path)
            : QStringLiteral("Cannot open file: %1").arg(path);
        return out;
    }

    unsigned char head[3] = {0, 0, 0};
    const size_t got = std::fread(head, 1, sizeof(head), fp);
    if (got != 3 || head[0] != 0xFF || head[1] != 0xD8 || head[2] != 0xFF) {
        std::fclose(fp);
        out.notJpeg = true;
        return out;
    }
    std::rewind(fp);

    // These live across longjmp, so keep them volatile / trivially clean-up-able.
    QImage* volatile pending = nullptr;
    unsigned char* volatile cmykRow = nullptr;
    volatile int haveDims = 0;
    volatile int targetW = 0;
    volatile int targetH = 0;
    volatile int attemptScale = 8;
    volatile int parsedOrientation = 1;

    for (int attempt = 0; attempt < 2; ++attempt) {
        if (attempt > 0) {
            std::clearerr(fp);
            if (std::fseek(fp, 0, SEEK_SET) != 0)
                break;
        }
        jpeg_decompress_struct cinfo{};
        JpegErrorMgr jerr{};
        cinfo.err = jpeg_std_error(&jerr.pub);
        jerr.pub.error_exit = jpegErrorExit;
        jerr.pub.output_message = jpegSilentOutput;
        jerr.pub.emit_message = jpegWarningsAreErrors;
        jerr.message[0] = '\0';

        if (setjmp(jerr.jump)) {
            const QString err = QString::fromLocal8Bit(jerr.message[0] ? jerr.message : "Invalid or corrupt JPEG data");
            jpeg_destroy_decompress(&cinfo);
            delete pending;
            pending = nullptr;
            std::free(cmykRow);
            cmykRow = nullptr;
            if (!haveDims) {
                std::fclose(fp);
                out.error = err;
                out.fullWidth = 0;
                out.fullHeight = 0;
                return out;
            }
            out.error = err;
            if (attemptScale >= 8)
                break;
            attemptScale = static_cast<int>(attemptScale) + 1;
            continue;
        }

        jpeg_create_decompress(&cinfo);
        jpeg_stdio_src(&cinfo, fp);
        jpeg_save_markers(&cinfo, JPEG_APP0 + 1, 0xFFFF);
        jpeg_read_header(&cinfo, TRUE);
        const int w = static_cast<int>(cinfo.image_width);
        const int h = static_cast<int>(cinfo.image_height);
        if (w <= 0 || h <= 0) {
            jpeg_abort_decompress(&cinfo);
            jpeg_destroy_decompress(&cinfo);
            std::fclose(fp);
            out.error = QStringLiteral("Invalid JPEG dimensions");
            return out;
        }
        parsedOrientation = orientationFromSavedMarkers(cinfo);

        if (!haveDims) {
            int tw = w;
            int th = h;
            int first = 8; // scaleNum/8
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
                    // Decode at least 1.5x the final proxy size (and at
                    // least 2048 px for image-sized proxies, never beyond the
                    // source) before a high-quality smooth downsample. This
                    // avoids DCT aliasing in Fit/Quick Look while keeping the
                    // cached proxy itself at the same bounded dimensions.
                    const int targetLong = std::max(tw, th);
                    const int qualityFloor = maxDim >= 1024 ? 2048 : 0;
                    const int minDecodeLong = std::min(
                        longSide, std::max(qualityFloor,
                                           static_cast<int>(std::ceil(targetLong * 1.5))));
                    first = 8;
                    for (int cand = 1; cand <= 8; ++cand) {
                        const int dw = (w * cand + 7) / 8;
                        const int dh = (h * cand + 7) / 8;
                        if (std::max(dw, dh) >= minDecodeLong) {
                            first = cand;
                            break;
                        }
                    }
                }
            }
            targetW = tw;
            targetH = th;
            attemptScale = first;
            haveDims = 1;
        }

        const bool cmyk = cinfo.jpeg_color_space == JCS_CMYK || cinfo.jpeg_color_space == JCS_YCCK;
        cinfo.out_color_space = cmyk ? JCS_CMYK : JCS_RGB;
        cinfo.scale_num = static_cast<unsigned>(attemptScale);
        cinfo.scale_denom = 8u;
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
            pending = nullptr;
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
                pending = nullptr;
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

        const int fullW = w;
        const int fullH = h;
        const int tw = targetW;
        const int th = targetH;
        const int ori = parsedOrientation;
        const int scaleUsed = attemptScale;

        jpeg_finish_decompress(&cinfo);
        jpeg_destroy_decompress(&cinfo);
        std::fclose(fp);
        out.image = std::move(*pending);
        delete pending;
        pending = nullptr;
        std::free(cmykRow);
        cmykRow = nullptr;

        if (scaleUsed < 1 || scaleUsed > 8) {
            out.error = QStringLiteral("Invalid JPEG scale");
            out.image = QImage();
            return out;
        }
        if (out.image.width() != tw || out.image.height() != th) {
            QImage scaled = out.image.scaled(tw, th, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
            if (!scaled.isNull())
                out.image = std::move(scaled);
        }
        if (out.image.format() != QImage::Format_RGB888)
            out.image = out.image.convertToFormat(QImage::Format_RGB888);
        out.fullWidth = fullW;
        out.fullHeight = fullH;
        out.orientation = (ori >= 1 && ori <= 8) ? ori : 1;
        out.error.clear();
        return out;
    }

    std::fclose(fp);
    if (out.error.isEmpty())
        out.error = QStringLiteral("Failed to decode JPEG");
    out.fullWidth = 0;
    out.fullHeight = 0;
    return out;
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

    // Non-JPEG formats are decoded at full source resolution first, then
    // downsampled with Qt's high-quality smooth filter. This avoids the
    // handler-specific aliasing of setScaledSize() for proxies/thumbnails.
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
// DNG (LibRaw) helpers
// ---------------------------------------------------------------------------

bool isDngPathImpl(const QString& path)
{
    return QFileInfo(path).suffix().compare(QStringLiteral("dng"), Qt::CaseInsensitive) == 0;
}

int exifOrientationFromLibRawFlip(int flip)
{
    // LibRaw's sizes.flip uses dcraw's tiff_flip codes (0..7), which are a
    // permutation of EXIF Orientation values rather than the EXIF numbers.
    switch (flip) {
    case 0: return 1;
    case 1: return 2;
    case 2: return 4;
    case 3: return 3;
    case 4: return 5;
    case 5: return 8;
    case 6: return 6;
    case 7: return 7;
    default: return 1;
    }
}

QString libRawErrorText(int code)
{
    const char* text = LibRaw::strerror(code);
    return text ? QString::fromUtf8(text) : QStringLiteral("LibRaw error %1").arg(code);
}

void configureDngLibRaw(LibRaw& raw, bool halfSize)
{
    raw.imgdata.params.use_camera_wb = 1;
    raw.imgdata.params.use_auto_wb = 0;
    raw.imgdata.params.output_bps = 8;
    raw.imgdata.params.output_color = 1; // sRGB
    raw.imgdata.params.user_flip = -1;   // apply camera/DNG orientation
    raw.imgdata.params.half_size = halfSize ? 1 : 0;
    // Keep half_size and full-resolution outputs on the same exposure scale.
    raw.imgdata.params.no_auto_bright = 1;
}

QImage scaleToMaxDim(QImage img, int maxDim)
{
    if (img.isNull() || maxDim <= 0)
        return img;
    const int longSide = std::max(img.width(), img.height());
    if (longSide <= maxDim)
        return img;
    const double s = static_cast<double>(maxDim) / static_cast<double>(longSide);
    const int tw = std::max(1, static_cast<int>(std::lround(img.width() * s)));
    const int th = std::max(1, static_cast<int>(std::lround(img.height() * s)));
    QImage scaled = img.scaled(tw, th, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    return scaled.isNull() ? img : scaled;
}

struct DngRawResult {
    QImage image;
    QString error;
    int fullWidth = 0;
    int fullHeight = 0;
    int orientation = 1;
};

DngRawResult decodeDngRaw(const QString& path, bool halfSize, int maxDim)
{
    DngRawResult res;
    try {
        LibRaw raw;
        const QByteArray native = QFile::encodeName(path);
        int rc = raw.open_file(native.constData());
        if (rc != LIBRAW_SUCCESS) {
            res.error = libRawErrorText(rc);
            return res;
        }
        const int rawW = std::max<int>(raw.imgdata.sizes.width, raw.imgdata.sizes.iwidth);
        const int rawH = std::max<int>(raw.imgdata.sizes.height, raw.imgdata.sizes.iheight);
        const int flip = raw.imgdata.sizes.flip;
        const bool swapDims = flip >= 4 && flip <= 7;
        res.fullWidth = swapDims ? rawH : rawW;
        res.fullHeight = swapDims ? rawW : rawH;
        res.orientation = exifOrientationFromLibRawFlip(flip);
        configureDngLibRaw(raw, halfSize);
        rc = raw.unpack();
        if (rc != LIBRAW_SUCCESS) {
            res.error = libRawErrorText(rc);
            return res;
        }
        rc = raw.dcraw_process();
        if (rc != LIBRAW_SUCCESS) {
            res.error = libRawErrorText(rc);
            return res;
        }
        int err = 0;
        libraw_processed_image_t* out = raw.dcraw_make_mem_image(&err);
        if (!out || err != 0) {
            if (out)
                LibRaw::dcraw_clear_mem(out);
            res.error = QStringLiteral("LibRaw failed to create image (%1)").arg(err);
            return res;
        }
        if (out->type != LIBRAW_IMAGE_BITMAP || out->bits != 8 || out->colors != 3
            || out->width <= 0 || out->height <= 0
            || out->data_size < static_cast<unsigned>(out->width) * out->height * 3u) {
            LibRaw::dcraw_clear_mem(out);
            res.error = QStringLiteral("Unsupported LibRaw output format");
            return res;
        }
        QImage img(out->width, out->height, QImage::Format_RGB888);
        if (img.isNull()) {
            LibRaw::dcraw_clear_mem(out);
            res.error = QStringLiteral("Cannot allocate DNG image buffer");
            return res;
        }
        const size_t rowBytes = static_cast<size_t>(out->width) * 3u;
        for (unsigned y = 0; y < out->height; ++y) {
            std::memcpy(img.scanLine(static_cast<int>(y)),
                        out->data + static_cast<size_t>(y) * rowBytes, rowBytes);
        }
        LibRaw::dcraw_clear_mem(out);
        img = scaleToMaxDim(std::move(img), maxDim);
        res.image = img;
    } catch (const std::exception& e) {
        res.error = QStringLiteral("DNG decode failed: %1").arg(QString::fromUtf8(e.what()));
    } catch (...) {
        res.error = QStringLiteral("DNG decode failed");
    }
    return res;
}

// Fast path for TABLE / Filmstrip / Hold Space: decode the embedded JPEG
// preview with libraw_r's unpack_thumb(); returns false if absent or invalid.
bool decodeDngThumbnail(const QString& path, int maxDim, QImage& out)
{
    out = QImage();
    try {
        LibRaw raw;
        const QByteArray native = QFile::encodeName(path);
        if (raw.open_file(native.constData()) != LIBRAW_SUCCESS)
            return false;
        if (raw.unpack_thumb() != LIBRAW_SUCCESS)
            return false;
        // Prefer the preview IFD's own orientation over the main raw IFD.
        int flip = raw.imgdata.sizes.flip;
        const auto& thumbList = raw.imgdata.thumbs_list;
        bool matchedThumb = false;
        for (int i = 0; i < thumbList.thumbcount && i < LIBRAW_THUMBNAIL_MAXCOUNT; ++i) {
            const auto& item = thumbList.thumblist[i];
            if (item.twidth == raw.imgdata.thumbnail.twidth
                && item.theight == raw.imgdata.thumbnail.theight) {
                flip = item.tflip;
                matchedThumb = true;
                break;
            }
        }
        if (!matchedThumb && thumbList.thumbcount > 0)
            flip = thumbList.thumblist[0].tflip;
        const int orientation = exifOrientationFromLibRawFlip(flip);
        int err = 0;
        libraw_processed_image_t* thumb = raw.dcraw_make_mem_thumb(&err);
        if (!thumb || err != 0) {
            if (thumb)
                LibRaw::dcraw_clear_mem(thumb);
            return false;
        }
        QImage img;
        if (thumb->type == LIBRAW_IMAGE_JPEG) {
            const QByteArray jpeg(reinterpret_cast<const char*>(thumb->data),
                                  static_cast<int>(thumb->data_size));
            QBuffer buf;
            buf.setData(jpeg);
            if (!buf.open(QIODevice::ReadOnly)) {
                LibRaw::dcraw_clear_mem(thumb);
                return false;
            }
            QImageReader reader(&buf);
            reader.setAutoTransform(true);
            const QImageIOHandler::Transformations readerTransform = reader.transformation();
            if (maxDim > 0) {
                const QSize full = reader.size();
                if (full.isValid() && std::max(full.width(), full.height()) > maxDim) {
                    const double s = static_cast<double>(maxDim)
                                   / static_cast<double>(std::max(full.width(), full.height()));
                    reader.setScaledSize(QSize(std::max(1, static_cast<int>(std::lround(full.width() * s))),
                                               std::max(1, static_cast<int>(std::lround(full.height() * s)))));
                }
            }
            img = reader.read();
            if (!img.isNull() && orientation > 1 && orientation <= 8
                && readerTransform == QImageIOHandler::TransformationNone) {
                const QImage oriented = orientImage(img, orientation);
                if (!oriented.isNull())
                    img = oriented;
            }
        } else if (thumb->type == LIBRAW_IMAGE_BITMAP && thumb->bits == 8
                   && thumb->width > 0 && thumb->height > 0 && thumb->colors == 3
                   && thumb->data_size >= static_cast<unsigned>(thumb->width) * thumb->height * 3u) {
            img = QImage(thumb->width, thumb->height, QImage::Format_RGB888);
            if (!img.isNull()) {
                const size_t rowBytes = static_cast<size_t>(thumb->width) * 3u;
                for (unsigned y = 0; y < thumb->height; ++y) {
                    std::memcpy(img.scanLine(static_cast<int>(y)),
                                thumb->data + static_cast<size_t>(y) * rowBytes, rowBytes);
                }
            }
        }
        LibRaw::dcraw_clear_mem(thumb);
        if (img.isNull())
            return false;
        if (img.format() != QImage::Format_RGB888)
            img = img.convertToFormat(QImage::Format_RGB888);
        out = scaleToMaxDim(std::move(img), maxDim);
        return !out.isNull();
    } catch (...) {
        return false;
    }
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
// For JPEG `required` is true (metadata failures abort the save as before); for
// other formats the transfer is best effort and never fails the export.
bool transferImageMetadata(const QString& sourcePath, const QString& tempPath,
                           int width, int height, bool required, QString& error)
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
            if (required)
                error = QStringLiteral("Cannot open temporary JPEG for metadata");
            else
                error.clear();
            return !required;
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
        if (!required) {
            error.clear();
            return true;
        }
        error = QStringLiteral("Metadata error: %1").arg(QString::fromUtf8(e.what()));
        return false;
    } catch (const std::exception& e) {
        if (!required) {
            error.clear();
            return true;
        }
        error = QStringLiteral("Metadata error: %1").arg(QString::fromUtf8(e.what()));
        return false;
    } catch (...) {
        if (!required) {
            error.clear();
            return true;
        }
        error = QStringLiteral("Unknown metadata error");
        return false;
    }
}

bool transferJpegMetadata(const QString& sourcePath, const QString& tempPath, int width, int height, QString& error)
{
    return transferImageMetadata(sourcePath, tempPath, width, height, true, error);
}

QString canonicalExportFormat(const QString& format)
{
    QString f = format.trimmed().toLower();
    while (f.startsWith(QLatin1Char('.')))
        f.remove(0, 1);
    if (f == QLatin1String("jpeg"))
        return QStringLiteral("jpg");
    if (f == QLatin1String("tiff"))
        return QStringLiteral("tif");
    if (f == QLatin1String("jpg") || f == QLatin1String("png")
        || f == QLatin1String("webp") || f == QLatin1String("tif")) {
        return f;
    }
    return {};
}

bool encodeWithQtWriter(const QImage& image, const QString& path, const QByteArray& format,
                        int quality, int compression, QString& error)
{
    QImageWriter writer(path, format);
    if (!writer.canWrite()) {
        error = QStringLiteral("Image writer for %1 is not available").arg(QString::fromLatin1(format));
        return false;
    }
    if (quality >= 0)
        writer.setQuality(quality);
    if (compression >= 0)
        writer.setCompression(compression);
    if (!writer.write(image)) {
        const QString e = writer.errorString();
        error = e.isEmpty() ? QStringLiteral("Failed to encode %1 image").arg(QString::fromLatin1(format)) : e;
        return false;
    }
    return true;
}

// Quality probe for WebP target-size fitting (keeps intermediate encodes in
// memory instead of touching the filesystem).
bool encodeWebpToMemory(const QImage& image, int quality, qint64& bytes, QString& error)
{
    QByteArray data;
    QBuffer buffer(&data);
    if (!buffer.open(QIODevice::WriteOnly)) {
        error = QStringLiteral("Cannot allocate WebP encoding buffer");
        return false;
    }
    QImageWriter writer(&buffer, QByteArrayLiteral("webp"));
    if (!writer.canWrite()) {
        error = QStringLiteral("WebP image writer is not available");
        return false;
    }
    writer.setQuality(quality);
    if (!writer.write(image)) {
        const QString e = writer.errorString();
        error = e.isEmpty() ? QStringLiteral("WebP encoding failed") : e;
        return false;
    }
    bytes = data.size();
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

quint64 physicalMemoryBytes()
{
    QFile file(QStringLiteral("/proc/meminfo"));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return 0;
    while (!file.atEnd()) {
        const QByteArray line = file.readLine(256);
        if (!line.startsWith("MemTotal:"))
            continue;
        const QList<QByteArray> parts = line.simplified().split(' ');
        if (parts.size() < 2)
            return 0;
        bool ok = false;
        const quint64 kb = parts.at(1).toULongLong(&ok);
        return ok ? kb * 1024ULL : 0;
    }
    return 0;
}

QImage decodeScaled(const QString& path, int maxDim, QString* error)
{
    QString localError;
    QString* err = error ? error : &localError;
    err->clear();

    if (path.isEmpty()) {
        *err = QStringLiteral("Empty image path");
        return QImage();
    }

    if (isDngPathImpl(path)) {
        if (maxDim > 0) {
            QImage thumb;
            if (decodeDngThumbnail(path, maxDim, thumb)) {
                const int thumbLong = std::max(thumb.width(), thumb.height());
                // Use the embedded JPEG preview only when it is large enough
                // for this request; otherwise fall back to the half-size
                // demosaic below. A full-resolution request (maxDim <= 0)
                // never uses the embedded preview.
                if (thumbLong >= std::min(maxDim, 900))
                    return thumb;
            }
        }
        DngRawResult raw = decodeDngRaw(path, maxDim > 0, maxDim);
        if (raw.image.isNull()) {
            *err = raw.error.isEmpty() ? QStringLiteral("Failed to decode DNG") : raw.error;
            return QImage();
        }
        return raw.image;
    }

    RawJpeg raw = decodeJpegScaledRaw(path, maxDim);
    if (!raw.notJpeg) {
        if (raw.image.isNull()) {
            *err = raw.error.isEmpty() ? QStringLiteral("Failed to decode JPEG") : raw.error;
            return QImage();
        }
        QImage oriented = orientImage(raw.image, raw.orientation);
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

    if (isDngPathImpl(path)) {
        DngRawResult raw = decodeDngRaw(path, false, 0);
        if (raw.image.isNull()) {
            *err = raw.error.isEmpty() ? QStringLiteral("Failed to decode DNG") : raw.error;
            return QImage();
        }
        int ori = readOrientation(path);
        if (raw.orientation > 1 && ori == 1)
            ori = raw.orientation;
        if (orientationOut)
            *orientationOut = (ori >= 1 && ori <= 8) ? ori : 1;
        return raw.image;
    }

    RawJpeg raw = decodeJpegScaledRaw(path, 0);
    if (!raw.notJpeg) {
        if (raw.image.isNull()) {
            *err = raw.error.isEmpty() ? QStringLiteral("Failed to decode JPEG") : raw.error;
            return QImage();
        }
        const int ori = raw.orientation;
        if (orientationOut)
            *orientationOut = ori;
        QImage oriented = orientImage(raw.image, ori);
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

    if (isDngPathImpl(path)) {
        int ori = 1;
        frame.exif = readExif(path, &ori);
        frame.orientation = (ori >= 1 && ori <= 8) ? ori : 1;
        const bool halfSize = maxDim > 0;
        DngRawResult raw = decodeDngRaw(path, halfSize, maxDim);
        if (raw.image.isNull()) {
            frame.error = raw.error.isEmpty() ? QStringLiteral("Failed to decode DNG") : raw.error;
            return frame;
        }
        frame.proxy = raw.image;
        if (frame.proxy.format() != QImage::Format_RGB888)
            frame.proxy = frame.proxy.convertToFormat(QImage::Format_RGB888);
        if (frame.proxy.isNull()) {
            frame.error = QStringLiteral("Failed to convert image to RGB888");
            return frame;
        }
        frame.originalWidth = raw.fullWidth > 0 ? raw.fullWidth : frame.proxy.width();
        frame.originalHeight = raw.fullHeight > 0 ? raw.fullHeight : frame.proxy.height();
        if (frame.orientation == 1 && raw.orientation > 1)
            frame.orientation = raw.orientation;
        frame.ok = true;
        frame.error.clear();
        return frame;
    }

    RawJpeg raw = decodeJpegScaledRaw(path, maxDim);
    if (!raw.notJpeg) {
        if (raw.image.isNull()) {
            frame.error = raw.error.isEmpty() ? QStringLiteral("Failed to decode JPEG") : raw.error;
            return frame;
        }
        int ori = 1;
        frame.exif = readExif(path, &ori);
        if (ori < 1 || ori > 8)
            ori = 1;
        if (ori == 1 && raw.orientation > 1 && raw.orientation <= 8)
            ori = raw.orientation;
        frame.orientation = ori;
        frame.proxy = orientImage(raw.image, frame.orientation);
        if (frame.proxy.isNull()) {
            frame.error = QStringLiteral("Failed to orient decoded image");
            return frame;
        }
        // originalWidth/Height are the full, already EXIF-oriented dimensions.
        if (frame.orientation >= 5) {
            frame.originalWidth = raw.fullHeight;
            frame.originalHeight = raw.fullWidth;
        } else {
            frame.originalWidth = raw.fullWidth;
            frame.originalHeight = raw.fullHeight;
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
    bool exivRead = false;
    try {
        const QByteArray native = QFile::encodeName(path);
        auto image = Exiv2::ImageFactory::open(std::string(native.constData()));
        if (image) {
            image->readMetadata();
            exivRead = true;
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

            if (exifRational(exif, "Exif.Photo.ExposureBiasValue", v))
                info.exposureBias = formatExposureBias(v);

            info.lens = exifText(exif, "Exif.Photo.LensModel");
        }
    } catch (...) {
        exivRead = false;
        info = ExifInfo{};
        ori = 1;
    }
    (void)exivRead;

    if (isDngPathImpl(path)) {
        // DNG fallback directly from LibRaw's metadata structs when Exiv2
        // lacks a tag (or cannot open a variant); also derives orientation
        // from sizes.flip when the EXIF Orientation tag is absent.
        try {
            LibRaw raw;
            const QByteArray native = QFile::encodeName(path);
            if (raw.open_file(native.constData()) == LIBRAW_SUCCESS) {
                const QString make = cleanExifText(QString::fromUtf8(raw.imgdata.idata.make));
                const QString model = cleanExifText(QString::fromUtf8(raw.imgdata.idata.model));
                if (info.camera.isEmpty() && (!make.isEmpty() || !model.isEmpty()))
                    info.camera = combineCamera(make, model);
                const double iso = raw.imgdata.other.iso_speed;
                if (info.iso.isEmpty() && iso > 0.0 && std::isfinite(iso))
                    info.iso = QStringLiteral("ISO %1").arg(static_cast<qint64>(std::llround(iso)));
                const double aperture = raw.imgdata.other.aperture;
                if (info.aperture.isEmpty() && aperture > 0.0 && std::isfinite(aperture))
                    info.aperture = formatAperture(aperture);
                const double shutter = raw.imgdata.other.shutter;
                if (info.exposure.isEmpty() && shutter > 0.0 && std::isfinite(shutter))
                    info.exposure = formatExposure(shutter);
                const double focal = raw.imgdata.other.focal_len;
                if (info.focal.isEmpty() && focal > 0.0 && std::isfinite(focal))
                    info.focal = formatFocal(focal);
                if (ori == 1) {
                    const int mapped = exifOrientationFromLibRawFlip(raw.imgdata.sizes.flip);
                    if (mapped >= 1 && mapped <= 8)
                        ori = mapped;
                }
                if (!info.isEmpty())
                    info.hasExif = true;
            }
        } catch (...) {
        }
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
    if (isDngPathImpl(sourcePath)
        && (QFileInfo(outputPath).absoluteFilePath() == QFileInfo(sourcePath).absoluteFilePath()
            || QFileInfo(outputPath).canonicalFilePath() == QFileInfo(sourcePath).canonicalFilePath())) {
        result.error = QStringLiteral("RAW files are read-only — saves as JPEG");
        return result;
    }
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

QStringList writableExportFormats()
{
    const QList<QByteArray> supported = QImageWriter::supportedImageFormats();
    const auto has = [&supported](const char* name) {
        return supported.contains(QByteArray(name));
    };
    QStringList formats;
    formats.reserve(4);
    formats << QStringLiteral("jpg") << QStringLiteral("png");
    if (has("webp"))
        formats << QStringLiteral("webp");
    if (has("tif") || has("tiff"))
        formats << QStringLiteral("tif");
    return formats;
}

bool isWritableExportFormat(const QString& format)
{
    const QString c = canonicalExportFormat(format);
    if (c.isEmpty())
        return false;
    return writableExportFormats().contains(c);
}

QString defaultExtensionForFormat(const QString& format)
{
    const QString c = canonicalExportFormat(format);
    return c.isEmpty() ? QStringLiteral("jpg") : c;
}

QString formatDisplayName(const QString& format)
{
    const QString c = canonicalExportFormat(format);
    if (c == QLatin1String("jpg"))
        return QStringLiteral("JPEG");
    if (c == QLatin1String("png"))
        return QStringLiteral("PNG");
    if (c == QLatin1String("webp"))
        return QStringLiteral("WebP");
    if (c == QLatin1String("tif"))
        return QStringLiteral("TIFF");
    QString raw = format.trimmed();
    while (raw.startsWith(QLatin1Char('.')))
        raw.remove(0, 1);
    return raw.toUpper();
}

SaveResult exportEditedWithOptions(const QString& sourcePath, const EditParams& params,
                                   const ExportOptions& options, const QString& outputPath)
{
    SaveResult result;
    result.outputPath = outputPath;

    const QString format = canonicalExportFormat(options.format);
    if (format.isEmpty()) {
        result.error = QStringLiteral("Unsupported export format: %1").arg(options.format);
        return result;
    }
    result.format = format;

    if (!isWritableExportFormat(format)) {
        result.error = QStringLiteral("%1 export is not available").arg(formatDisplayName(format));
        return result;
    }
    if (outputPath.isEmpty()) {
        result.error = QStringLiteral("Empty output path");
        return result;
    }
    if (isDngPathImpl(sourcePath)
        && (QFileInfo(outputPath).absoluteFilePath() == QFileInfo(sourcePath).absoluteFilePath()
            || QFileInfo(outputPath).canonicalFilePath() == QFileInfo(sourcePath).canonicalFilePath())) {
        result.error = QStringLiteral("RAW files are read-only — saves as JPEG");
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

    // Optional downsample of the geometry output (never upscales). Long edge is
    // pinned to maxLongEdge; the short edge keeps aspect with at least 1 px.
    const int fullLongSide = std::max(geometry.width(), geometry.height());
    QImage geometryForRender = geometry;
    if (options.maxLongEdge > 0 && fullLongSide > options.maxLongEdge) {
        const int targetLong = std::max(1, options.maxLongEdge);
        int targetW = 0;
        int targetH = 0;
        if (geometry.width() >= geometry.height()) {
            targetW = std::min(geometry.width(), targetLong);
            targetH = std::clamp(static_cast<int>(std::lround(
                                     static_cast<double>(geometry.height()) * targetW / geometry.width())),
                                 1, geometry.height());
        } else {
            targetH = std::min(geometry.height(), targetLong);
            targetW = std::clamp(static_cast<int>(std::lround(
                                     static_cast<double>(geometry.width()) * targetH / geometry.height())),
                                 1, geometry.width());
        }
        QImage scaled = geometry.scaled(targetW, targetH, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        if (scaled.isNull()) {
            result.error = QStringLiteral("Image resize failed");
            return result;
        }
        geometryForRender = std::move(scaled);
    }

    const int renderLongSide = std::max(geometryForRender.width(), geometryForRender.height());
    const double grainScale = std::max(0.5, static_cast<double>(renderLongSide) / static_cast<double>(kProxyMaxDim));
    QImage rendered = ImagePipeline::applyColor(geometryForRender, params, grainScale);
    if (rendered.isNull()) {
        result.error = QStringLiteral("Colour processing failed");
        return result;
    }
    if (rendered.format() != QImage::Format_RGB888) {
        rendered = rendered.convertToFormat(QImage::Format_RGB888);
        if (rendered.isNull()) {
            result.error = QStringLiteral("Colour processing failed");
            return result;
        }
    }

    // Unique temp file in the destination directory with a format suffix so
    // Exiv2 detects the container reliably; atomically renamed at the end.
    QTemporaryFile tempFile(outDir.filePath(QStringLiteral(".cf-export-XXXXXX.") + format));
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

    const int chosenQuality = std::clamp(options.quality, 1, 100);
    const bool targetMode = options.targetSizeKb > 0 && (format == QLatin1String("jpg") || format == QLatin1String("webp"));
    const qint64 targetBytes = targetMode ? static_cast<qint64>(options.targetSizeKb) * 1024 : 0;
    constexpr qint64 kMetadataHeadroom = 2048;

    int qualityUsed = 0;
    int compressionUsed = -1;
    QString encodeError;

    if (format == QLatin1String("jpg") || format == QLatin1String("webp")) {
        const bool isJpeg = format == QLatin1String("jpg");
        const int minSearchQuality = std::min(10, chosenQuality);
        qualityUsed = chosenQuality;

        if (targetMode) {
            auto probeSize = [&](int q, qint64& bytes, QString& err) -> bool {
                if (isJpeg) {
                    if (!encodeJpegFile(rendered, tempPath, q, err))
                        return false;
                    const QFileInfo probe(tempPath);
                    if (!probe.exists()) {
                        err = QStringLiteral("JPEG probe failed");
                        return false;
                    }
                    bytes = probe.size();
                    return true;
                }
                return encodeWebpToMemory(rendered, q, bytes, err);
            };
            auto fitsProbe = [&](qint64 bytes) {
                return bytes + kMetadataHeadroom <= targetBytes;
            };

            qint64 chosenBytes = 0;
            if (!probeSize(chosenQuality, chosenBytes, encodeError)) {
                result.error = encodeError.isEmpty()
                    ? QStringLiteral("%1 encoding failed").arg(formatDisplayName(format))
                    : encodeError;
                return result;
            }

            if (fitsProbe(chosenBytes)) {
                qualityUsed = chosenQuality;
            } else if (minSearchQuality == chosenQuality) {
                qualityUsed = chosenQuality;
            } else {
                qint64 minBytes = 0;
                if (!probeSize(minSearchQuality, minBytes, encodeError)) {
                    result.error = encodeError.isEmpty()
                        ? QStringLiteral("%1 encoding failed").arg(formatDisplayName(format))
                        : encodeError;
                    return result;
                }
                if (!fitsProbe(minBytes)) {
                    // Even the lowest quality is above target: keep it and succeed.
                    qualityUsed = minSearchQuality;
                } else {
                    int lo = minSearchQuality;
                    int hi = chosenQuality - 1;
                    int best = minSearchQuality;
                    while (lo <= hi) {
                        const int mid = lo + (hi - lo + 1) / 2;
                        qint64 midBytes = 0;
                        if (!probeSize(mid, midBytes, encodeError)) {
                            result.error = encodeError.isEmpty()
                                ? QStringLiteral("%1 encoding failed").arg(formatDisplayName(format))
                                : encodeError;
                            return result;
                        }
                        if (fitsProbe(midBytes)) {
                            best = mid;
                            lo = mid + 1;
                        } else {
                            hi = mid - 1;
                        }
                    }
                    qualityUsed = best;
                }
            }
        }

        auto encodeFinal = [&](int q, QString& err) -> bool {
            if (isJpeg) {
                if (!encodeJpegFile(rendered, tempPath, q, err))
                    return false;
                return transferImageMetadata(sourcePath, tempPath, rendered.width(), rendered.height(), true, err);
            }
            if (!encodeWithQtWriter(rendered, tempPath, QByteArrayLiteral("webp"), q, -1, err))
                return false;
            return transferImageMetadata(sourcePath, tempPath, rendered.width(), rendered.height(), false, err);
        };

        if (!encodeFinal(qualityUsed, encodeError)) {
            result.error = encodeError.isEmpty()
                ? QStringLiteral("%1 encoding failed").arg(formatDisplayName(format))
                : encodeError;
            return result;
        }

        if (targetMode) {
            const qint64 finalBytes = QFileInfo(tempPath).size();
            if (finalBytes > targetBytes && qualityUsed > minSearchQuality) {
                // Metadata pushed the estimate over target; fit using actual
                // encoded+metadata sizes while still never going above `chosen`.
                if (!encodeFinal(minSearchQuality, encodeError)) {
                    result.error = encodeError.isEmpty()
                        ? QStringLiteral("%1 encoding failed").arg(formatDisplayName(format))
                        : encodeError;
                    return result;
                }
                if (QFileInfo(tempPath).size() <= targetBytes) {
                    int lo = minSearchQuality;
                    int hi = qualityUsed - 1;
                    int best = minSearchQuality;
                    while (lo <= hi) {
                        const int mid = lo + (hi - lo + 1) / 2;
                        if (!encodeFinal(mid, encodeError)) {
                            result.error = encodeError.isEmpty()
                                ? QStringLiteral("%1 encoding failed").arg(formatDisplayName(format))
                                : encodeError;
                            return result;
                        }
                        if (QFileInfo(tempPath).size() <= targetBytes) {
                            best = mid;
                            lo = mid + 1;
                        } else {
                            hi = mid - 1;
                        }
                    }
                    qualityUsed = best;
                    if (!encodeFinal(best, encodeError)) {
                        result.error = encodeError.isEmpty()
                            ? QStringLiteral("%1 encoding failed").arg(formatDisplayName(format))
                            : encodeError;
                        return result;
                    }
                } else {
                    // Lowest quality still exceeds target: keep it and succeed.
                    qualityUsed = minSearchQuality;
                }
            }
        }
    } else if (format == QLatin1String("png")) {
        const int level = options.compression < 0 ? 6 : std::clamp(options.compression, 0, 9);
        qualityUsed = 0;
        compressionUsed = level;
        // Qt 6's PNG writer treats setCompression() as a 0..100 compression
        // ratio: 0..10 maps to deflate level 0 and each following bucket of 10
        // maps to level 1..9. Map our 0..9 deflate level into its bucket so the
        // requested zlib level is actually applied.
        const int qtCompression = level * 10 + 1;
        if (!encodeWithQtWriter(rendered, tempPath, QByteArrayLiteral("png"), -1, qtCompression, encodeError)) {
            result.error = encodeError.isEmpty() ? QStringLiteral("PNG encoding failed") : encodeError;
            return result;
        }
        if (!transferImageMetadata(sourcePath, tempPath, rendered.width(), rendered.height(), false, encodeError)) {
            result.error = encodeError.isEmpty() ? QStringLiteral("Writing metadata failed") : encodeError;
            return result;
        }
    } else { // tif
        qualityUsed = 0;
        compressionUsed = -1;
        if (!encodeWithQtWriter(rendered, tempPath, QByteArrayLiteral("tif"), -1, -1, encodeError)) {
            result.error = encodeError.isEmpty() ? QStringLiteral("TIFF encoding failed") : encodeError;
            return result;
        }
        if (!transferImageMetadata(sourcePath, tempPath, rendered.width(), rendered.height(), false, encodeError)) {
            result.error = encodeError.isEmpty() ? QStringLiteral("Writing metadata failed") : encodeError;
            return result;
        }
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
    result.width = rendered.width();
    result.height = rendered.height();
    result.format = format;
    result.qualityUsed = qualityUsed;
    result.compressionUsed = compressionUsed;
    const QFileInfo written(outputPath);
    result.bytes = written.exists() ? written.size() : 0;
    return result;
}

QImage renderEditedFull(const QString& sourcePath, const EditParams& params, QString* error)
{
    if (error)
        error->clear();
    if (sourcePath.trimmed().isEmpty()) {
        if (error)
            *error = QStringLiteral("Empty source path");
        return QImage();
    }
    QString decodeError;
    QImage base = decodeFull(sourcePath, &decodeError);
    if (base.isNull()) {
        if (error)
            *error = decodeError.isEmpty() ? QStringLiteral("Could not decode source image") : decodeError;
        return QImage();
    }
    QImage geometry = ImagePipeline::applyGeometry(base, params, true);
    if (geometry.isNull()) {
        if (error)
            *error = QStringLiteral("Geometry processing failed");
        return QImage();
    }
    const int longSide = std::max(geometry.width(), geometry.height());
    const double grainScale = std::max(0.5, static_cast<double>(longSide) / static_cast<double>(kProxyMaxDim));
    QImage rendered = ImagePipeline::applyColor(geometry, params, grainScale);
    if (rendered.isNull()) {
        if (error)
            *error = QStringLiteral("Colour processing failed");
        return QImage();
    }
    if (rendered.format() != QImage::Format_RGB888) {
        rendered = rendered.convertToFormat(QImage::Format_RGB888);
        if (rendered.isNull()) {
            if (error)
                *error = QStringLiteral("Colour processing failed");
            return QImage();
        }
    }
    return rendered;
}

SaveResult exportEdited(const QString& sourcePath, const EditParams& params, int quality, const QString& outputPath)
{
    ExportOptions options;
    options.format = QStringLiteral("jpg");
    options.quality = std::clamp(quality, 1, 100);
    options.compression = -1;
    options.maxLongEdge = 0;
    options.targetSizeKb = 0;
    return exportEditedWithOptions(sourcePath, params, options, outputPath);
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

bool isDngPath(const QString& path)
{
    return isDngPathImpl(path);
}

QStringList supportedSuffixes()
{
    return {QStringLiteral("jpg"), QStringLiteral("jpeg"), QStringLiteral("png"),
            QStringLiteral("webp"), QStringLiteral("bmp"), QStringLiteral("dng"),
            QStringLiteral("tif"), QStringLiteral("tiff")};
}

} // namespace ImageIO
} // namespace cf
