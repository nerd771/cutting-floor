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
    QString lens;
    bool hasExif = false;
    bool isEmpty() const { return camera.isEmpty() && dateTime.isEmpty() && exposure.isEmpty() && aperture.isEmpty() && iso.isEmpty() && focal.isEmpty() && lens.isEmpty(); }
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
};

namespace ImageIO {
inline constexpr int kProxyMaxDim = 1920;

// Fast, thread-safe image loading. libjpeg(-turbo) DCT scaling is used for
// JPEGs and EXIF orientation is baked into the returned pixels.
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

// Full-resolution export: decodes the original, renders geometry + colour /
// Moriyama pipeline at full resolution and encodes the JPEG with metadata.
SaveResult exportEdited(const QString& sourcePath, const EditParams& params, int quality, const QString& outputPath);

QString editedCopyPath(const QString& sourcePath);
bool isJpegPath(const QString& path);
QStringList supportedSuffixes();
} // namespace ImageIO

} // namespace cf
