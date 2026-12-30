// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "editparams.h"

#include <QImage>
#include <QString>
#include <QStringList>

namespace cf {

struct ExifInfo {
    QString camera;
    QString dateTime;
    QString exposure;
    QString aperture;
    QString iso;
    QString focal;
    QString exposureBias; // formatted "-0.3 EV", "+0.7 EV", "0.0 EV"; empty when tag absent
    QString lens;
    bool hasExif = false;
    bool isEmpty() const { return camera.isEmpty() && dateTime.isEmpty() && exposure.isEmpty() && aperture.isEmpty() && iso.isEmpty() && focal.isEmpty() && exposureBias.isEmpty() && lens.isEmpty(); }
};

struct LoadedFrame {
    bool ok = false;
    QString path;
    QString error;
    QImage proxy; // EXIF-oriented, RGB888, long side <= kProxyMaxDim
    ExifInfo exif;
    int originalWidth = 0;
    int originalHeight = 0;
    int orientation = 1;
};

struct SaveResult {
    bool ok = false;
    QString error;
    QString outputPath;
    int width = 0;
    int height = 0;
    qint64 bytes = 0;
    QString format;        // "jpg", "png", "webp", "tif" ...
    int qualityUsed = 0;   // JPEG / WebP quality actually used (after target-size fitting)
    int compressionUsed = -1; // PNG compression 0..9, -1 if not applicable
};

// Detailed options for Export As. Formats are lowercase extensions without a
// dot: "jpg", "png", "webp", "tif". maxLongEdge == 0 keeps the full size and
// never upscales. targetSizeKb > 0 asks the encoder to lower JPEG/WebP quality
// (starting from `quality` and going down to 10) until the file fits; it is
// ignored for lossless formats.
struct ExportOptions {
    QString format = QStringLiteral("jpg");
    int quality = 100;       // JPEG/WebP quality 1..100 (default 100)
    int compression = -1;    // PNG compression level 0..9 (-1 = default 6)
    int maxLongEdge = 0;     // 0 = original; otherwise fit the long edge to this size
    int targetSizeKb = 0;    // 0 = best chosen quality; >0 = fit under this size when possible
};

namespace ImageIO {
inline constexpr int kProxyMaxDim = 1920;

// Total physical RAM in bytes parsed from /proc/meminfo (0 when unknown).
quint64 physicalMemoryBytes();

// Fast, thread-safe image loading. libjpeg(-turbo) DCT scaling is used for
// JPEGs; DNG files are decoded through thread-safe libraw_r (embedded preview
// for thumbnails, half-size demosaic for proxies, full demosaic for 1:1/export).
// EXIF orientation is baked into the returned pixels.
LoadedFrame loadProxy(const QString& path, int maxDim = kProxyMaxDim);
QImage decodeScaled(const QString& path, int maxDim, QString* error = nullptr);
QImage decodeFull(const QString& path, QString* error = nullptr, int* orientationOut = nullptr);

ExifInfo readExif(const QString& path, int* orientationOut = nullptr);
int readOrientation(const QString& path);

// Encodes `image` as JPEG (quality 1..100) to outputPath, transferring EXIF /
// IPTC / XMP from sourcePath, erasing the stale EXIF thumbnail and forcing
// Orientation=1 because pixels are already physically oriented. Uses an atomic
// temporary file + rename, and works when outputPath == sourcePath.
SaveResult saveJpeg(const QImage& image, const QString& sourcePath, const QString& outputPath, int quality);

// Full-resolution export: decodes the original (including DNG via libraw_r),
// renders geometry + colour / Moriyama pipeline at full resolution and encodes
// the JPEG with metadata. DNG sources are read-only: Save Copy / Export As write
// a new _edited.jpg; overwriting the .dng is rejected.
SaveResult exportEdited(const QString& sourcePath, const EditParams& params, int quality, const QString& outputPath);

// Full-resolution Cutting Floor render for Print: decode original (JPEG, PNG,
// WebP, BMP or DNG via libraw_r), apply geometry + colour/DAIDO at full size
// with grainScale matched to export. Returns RGB888 (empty + error on failure).
QImage renderEditedFull(const QString& sourcePath, const EditParams& params,
                        QString* error = nullptr);

// Full-resolution export with detailed format / quality / resize / target-size
// options. Decodes and processes in the background caller's thread. JPEG, PNG,
// WebP and TIFF are supported when the corresponding Qt image writer plugin is
// available (PNG is always built in). Metadata (EXIF/IPTC/XMP) is copied with
// Exiv2 on a best-effort basis for every format, Orientation is normalized to
// 1 and the stale embedded thumbnail is removed.
SaveResult exportEditedWithOptions(const QString& sourcePath, const EditParams& params,
                                   const ExportOptions& options, const QString& outputPath);

// Export formats currently writable in this process: always includes "jpg"
// and "png"; adds "webp" and "tif" when Qt's image writer plugins are present.
QStringList writableExportFormats();
bool isWritableExportFormat(const QString& format);
QString defaultExtensionForFormat(const QString& format); // normalised, no dot
QString formatDisplayName(const QString& format);          // "JPEG", "PNG", "WebP", "TIFF"

QString editedCopyPath(const QString& sourcePath);
bool isJpegPath(const QString& path);
bool isDngPath(const QString& path);
QStringList supportedSuffixes();
} // namespace ImageIO

} // namespace cf
