// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "printprofile.h"

#include <QByteArray>
#include <QImage>
#include <QList>
#include <QString>
#include <QStringList>

#include <functional>

namespace cf {
namespace Selphy {

// Canon SELPHY CP-200 / CP740 Direct USB backend.
// Protocol and media geometry cross-checked against Solomon Peachy's
// selphy_print (backend_canonselphy.c, GPL-3.0+) and Gutenprint
// (print-dyesub.c, GPL-2.0+). Legacy CP-xxx raster is planar 8-bit CMY:
// init header 12 bytes + 3 x (12-byte plane header + native plane bytes).
// The app's design canvas remains 1872x1248 for P (and 1456x1100 for L),
// converted to the printer-native portrait raster at spool creation.

enum class Model { CP200, CP740 };

// Verified directly against selphy_print backend_canonselphy.c (v0.105):
//   USB_VID_CANON 0x04a9, USB_PID_CANON_CP200 0x307C, USB_PID_CANON_CP740 0x3171.
// (Gutenprint backend_canonselphy.c lists the same pair.)
constexpr quint16 kCanonVendorId = 0x04a9;
constexpr quint16 kCp200ProductId = 0x307c;
constexpr quint16 kCp740ProductId = 0x3171;

struct SupportedPrinter {
    Model model;
    quint16 vendorId;
    quint16 productId;
    const char* displayName;
    const char* shortName;
};
constexpr SupportedPrinter kSupportedPrinters[] = {
    {Model::CP200, kCanonVendorId, kCp200ProductId, "Canon SELPHY CP-200", "CP-200"},
    {Model::CP740, kCanonVendorId, kCp740ProductId, "Canon SELPHY CP740", "CP740"},
};

QString modelDisplayName(Model model);
quint16 productIdForModel(Model model);
bool modelFromProductId(quint16 pid, Model& out);
QString libusbErrorDescription(int rc);

struct DeviceInfo {
    Model model = Model::CP200;
    bool supported = true; // Direct USB legacy print protocol implemented
    QString modelName;
    quint16 vendorId = kCanonVendorId;
    quint16 productId = kCp200ProductId;
    int bus = 0;
    int address = 0;
    QString serial;
    QString path;
    int openError = 0;          // libusb_open() rc, 0 when accessible
    QString openErrorName;      // e.g. LIBUSB_ERROR_ACCESS
    QString openErrorMessage;   // "LIBUSB_ERROR_ACCESS (-3): USB access denied…"
};

struct MediaSpec {
    PrintMedia media = PrintMedia::PostcardP;
    int nativeWidth = 1232;
    int nativeHeight = 1808;
    int planeBytes = 0; // nativeWidth * nativeHeight
    quint8 paperCode = 0x01; // 0x01 P, 0x02 L
    quint8 jobCode = 0x11;   // 0x11 P, 0x22 L (readback high/low nibbles)
    QSize canvasSize{1872, 1248};
};

MediaSpec mediaSpecFor(PrintMedia media);
int spoolSizeFor(PrintMedia media); // 12 + 3 * (12 + planeBytes)
int expectedRawSize(const MediaSpec& spec);

// Enumerates all connected Canon SELPHY / 04a9 USB printer devices (supported
// CP-200 04a9:307c, CP740 04a9:3171 plus other legacy 04a9 PIDs / printer
// class devices for diagnostics) with a temporary libusb context (closed
// before returning). libusb_open() failures are kept in DeviceInfo.openError*
// instead of being hidden as "not found"; no handle stays open.
QList<DeviceInfo> detectPrinters(QString* error = nullptr);

struct PrintResult {
    bool ok = false;
    bool cancelled = false;
    QString error;
    QString errorCode; // no_printer, permission, paper_out, paper_mismatch,
                       // ribbon_problem, ribbon_depleted, cover_open, timeout, usb_error, ...
    int copiesDone = 0;
};

using ProgressFn = std::function<void(int copyIndex, int totalCopies, int percent, const QString& message)>;

// Builds the exact canonselphy legacy spool for CP-200/CP740:
//   init:        40 00 00 PP 00 00 00 00 00 00 00 00
//   plane (Y/M/C): 40 01 PL 00 <planeBytes LE32> 00 00 00 00
//   payload:     Y = 255-B, M = 255-G, C = 255-R (planar, row-major).
QByteArray buildSpool(const QImage& canvas, PrintMedia media, Model model, QString* error = nullptr);

// Dry Run: .raw writes the verified spool, .png writes the calibrated design
// canvas exactly as prepared for preview/archive.
bool saveDryRun(const QImage& canvas, PrintMedia media, Model model,
                const QString& outputPath, QString* error = nullptr);

// Direct USB print (opens libusb only for this call; detaches usblp if needed,
// claims interface, sends init + Y/M/C planes with status polling, releases
// interface, reattaches kernel driver and exits the libusb context).
PrintResult printDirect(const QImage& canvas, PrintMedia media, Model model,
                        int copies = 1, const QString& serialFilter = QString(),
                        const ProgressFn& progress = {});

// Optional CUPS / Gutenprint fallback using `lp` / `lpstat`.
QStringList cupsPrinters(QString* error = nullptr);
PrintResult printViaCups(const QImage& canvas, PrintMedia media, const QString& printerName,
                         int copies = 1, const ProgressFn& progress = {});

} // namespace Selphy
} // namespace cf
