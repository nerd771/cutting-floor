// SPDX-License-Identifier: GPL-3.0-or-later
//
// Canon SELPHY CP-200 / CP740 Direct USB backend (libusb-1.0).
// Protocol, paper codes and status readbacks derived from selphy_print
// (backend_canonselphy.c, (c) 2007-2020 Solomon Peachy <pizza@shaftnet.org>,
// GPL-3.0-or-later, http://git.shaftnet.org/cgit/selphy_print.git) and
// cross-checked against Gutenprint print-dyesub.c (Copyright 2003-2006
// Michael Mraka; 2007-2020 Solomon Peachy, GPL-2.0-or-later).
//
// Verified legacy CP-xxx format (no 32-byte Neo header):
//   init:       40 00 00 PP 00 00 00 00 00 00 00 00
//   plane hdr:  40 01 PL 00 <planeBytes LE32> 00 00 00 00
//   planes:     Y (code 0), M (code 1), C (code 2), 0=no dye / 255=full dye
//               i.e. Y=255-B, M=255-G, C=255-R.
// Media (300x300 dpi):
//   P Postcard 1872x1248 design canvas -> native 1232x1808 plane (2,227,456 B)
//     spool = 12 + 3*(12+2227456) = 6,682,416 bytes.
//   L 1456x1100 design canvas -> native 1100x1456 plane (1,601,600 B)
//     spool = 12 + 3*(12+1601600) = 4,804,848 bytes.
// Note: 7,008,800 bytes (32 + 1872*1248*3) belongs to canonselphyneo
// (CP820/CP910/CP1200/CP1300), not to the CP-200/CP740 legacy protocol.

#include "selphybackend.h"

#include <libusb.h>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QThread>
#include <QTransform>

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

namespace cf {
namespace Selphy {

namespace {

constexpr int kReadbackLen = 12;
constexpr int kUsbTimeoutMs = 15000;
constexpr int kWaitTimeoutMs = 60000;
constexpr int kUrbXferSize = 64 * 1024;
constexpr int kClaimAttempts = 10;

constexpr unsigned char kUsbClassPrinter = 7;
constexpr unsigned char kUsbSubclassPrinter = 1;
constexpr unsigned char kUsbProtocolIpp = 4;

const std::array<signed char, kReadbackLen> kIdleReadback = {
    0x01, 0x00, 0x00, 0x00, -1, 0x00, -1, -1, 0x00, 0x00, 0x00, -1};
const std::array<signed char, kReadbackLen> kReadyYReadback = {
    0x02, 0x00, 0x00, 0x00, 0x70, 0x00, -1, -1, 0x00, 0x00, 0x00, -1};
const std::array<signed char, kReadbackLen> kReadyMReadback = {
    0x04, 0x00, 0x00, 0x00, 0x00, 0x00, -1, -1, 0x00, 0x00, 0x00, -1};
const std::array<signed char, kReadbackLen> kReadyCReadback = {
    0x08, 0x00, 0x00, 0x00, 0x00, 0x00, -1, -1, 0x00, 0x00, 0x00, -1};
const std::array<signed char, kReadbackLen> kDoneReadback = {
    0x20, 0x00, 0x00, 0x00, 0x00, 0x00, -1, -1, 0x00, 0x00, 0x00, -1};

bool fancyMemcmp(const unsigned char* data, const std::array<signed char, kReadbackLen>& pat)
{
    for (int i = 0; i < kReadbackLen; ++i) {
        if (pat[i] >= 0 && data[i] != static_cast<unsigned char>(pat[i]))
            return false;
    }
    return true;
}

QByteArray initHeaderFor(const MediaSpec& spec)
{
    QByteArray h(12, '\0');
    h[0] = 0x40;
    h[1] = 0x00;
    h[2] = 0x00;
    h[3] = static_cast<char>(spec.paperCode);
    return h;
}

QByteArray planeHeaderFor(quint8 plane, quint32 length)
{
    QByteArray h(12, '\0');
    h[0] = 0x40;
    h[1] = 0x01;
    h[2] = static_cast<char>(plane);
    h[3] = 0x00;
    h[4] = static_cast<char>(length & 0xff);
    h[5] = static_cast<char>((length >> 8) & 0xff);
    h[6] = static_cast<char>((length >> 16) & 0xff);
    h[7] = static_cast<char>((length >> 24) & 0xff);
    return h;
}

struct LibusbContext {
    libusb_context* ctx = nullptr;
    ~LibusbContext()
    {
        if (ctx)
            libusb_exit(ctx);
    }
    bool init()
    {
        return libusb_init(&ctx) == 0 && ctx != nullptr;
    }
};

QString libusbErrorName(int rc)
{
    switch (rc) {
    case 0: return QStringLiteral("USB success");
    case LIBUSB_ERROR_ACCESS: return QStringLiteral("USB access denied (check udev rule / permissions)");
    case LIBUSB_ERROR_NO_DEVICE: return QStringLiteral("USB device disconnected");
    case LIBUSB_ERROR_BUSY: return QStringLiteral("USB interface busy");
    case LIBUSB_ERROR_TIMEOUT: return QStringLiteral("USB timeout");
    case LIBUSB_ERROR_IO: return QStringLiteral("USB I/O error");
    case LIBUSB_ERROR_INVALID_PARAM: return QStringLiteral("USB invalid parameter");
    case LIBUSB_ERROR_NOT_SUPPORTED: return QStringLiteral("USB operation not supported");
    default: return QStringLiteral("USB error %1").arg(rc);
    }
}

// Reads the USB serial (also verifying that libusb_open() is permitted).
// On failure returns an empty string and writes the exact libusb rc.
QString serialFor(libusb_device* dev, const libusb_device_descriptor& desc, int* openRc = nullptr)
{
    if (openRc)
        *openRc = 0;
    libusb_device_handle* h = nullptr;
    const int rc = libusb_open(dev, &h);
    if (rc != 0 || !h) {
        if (openRc)
            *openRc = rc != 0 ? rc : LIBUSB_ERROR_OTHER;
        return {};
    }
    unsigned char buf[128]{};
    QString s;
    if (desc.iSerialNumber != 0) {
        const int rcStr = libusb_get_string_descriptor_ascii(h, desc.iSerialNumber, buf, sizeof(buf));
        if (rcStr > 0)
            s = QString::fromUtf8(reinterpret_cast<char*>(buf), rcStr);
    }
    libusb_close(h);
    return s;
}

// Known legacy Canon SELPHY IDs from selphy_print backend_canonselphy.c
// (v0.105, USB_PID_CANON_* table). Only CP-200 and CP740 are supported by
// this Direct USB backend; the rest are listed so every connected 04a9
// printer is visible/diagnosable instead of silently ignored.
struct KnownLegacyModel {
    quint16 productId;
    const char* name;
    bool supported;
};
constexpr KnownLegacyModel kKnownLegacyModels[] = {
    {0x304a, "Canon SELPHY CP10", false},
    {0x3063, "Canon SELPHY CP100", false},
    {0x307c, "Canon SELPHY CP-200", true},
    {0x30bd, "Canon SELPHY CP220", false},
    {0x307d, "Canon SELPHY CP300", false},
    {0x30be, "Canon SELPHY CP330", false},
    {0x30f6, "Canon SELPHY CP400", false},
    {0x30f5, "Canon SELPHY CP500", false},
    {0x3128, "Canon SELPHY CP510", false},
    {0x3172, "Canon SELPHY CP520", false},
    {0x31b1, "Canon SELPHY CP530", false},
    {0x310b, "Canon SELPHY CP600", false},
    {0x3127, "Canon SELPHY CP710", false},
    {0x3143, "Canon SELPHY CP720", false},
    {0x3142, "Canon SELPHY CP730", false},
    {0x3171, "Canon SELPHY CP740", true},
    {0x3170, "Canon SELPHY CP750", false},
    {0x31ab, "Canon SELPHY CP760", false},
    {0x31aa, "Canon SELPHY CP770", false},
    {0x31dd, "Canon SELPHY CP780", false},
    {0x31e7, "Canon SELPHY CP790", false},
    {0x3214, "Canon SELPHY CP800", false},
    {0x3256, "Canon SELPHY CP810", false},
    {0x3255, "Canon SELPHY CP900", false},
    {0x3141, "Canon SELPHY ES1", false},
    {0x3185, "Canon SELPHY ES2", false},
    {0x3186, "Canon SELPHY ES20", false},
    {0x31af, "Canon SELPHY ES3", false},
    {0x31b0, "Canon SELPHY ES30", false},
    {0x31ee, "Canon SELPHY ES40", false},
};

const KnownLegacyModel* knownLegacyModel(quint16 pid)
{
    for (const KnownLegacyModel& m : kKnownLegacyModels) {
        if (m.productId == pid)
            return &m;
    }
    return nullptr;
}

bool hasUsbPrinterInterface(libusb_device* dev)
{
    libusb_config_descriptor* config = nullptr;
    if (libusb_get_active_config_descriptor(dev, &config) != 0 || !config) {
        if (libusb_get_config_descriptor(dev, 0, &config) != 0 || !config)
            return false;
    }
    bool printer = false;
    for (int i = 0; i < config->bNumInterfaces && !printer; ++i) {
        const libusb_interface& iface = config->interface[i];
        for (int a = 0; a < iface.num_altsetting; ++a) {
            if (iface.altsetting[a].bInterfaceClass == kUsbClassPrinter) {
                printer = true;
                break;
            }
        }
    }
    libusb_free_config_descriptor(config);
    return printer;
}

struct EndpointInfo {
    int interfaceNumber = -1;
    int altsetting = -1;
    unsigned char epIn = 0;
    unsigned char epOut = 0;
    bool ok = false;
};

EndpointInfo findBulkEndpoints(libusb_device* dev)
{
    EndpointInfo out;
    libusb_config_descriptor* config = nullptr;
    if (libusb_get_active_config_descriptor(dev, &config) != 0 || !config) {
        if (libusb_get_config_descriptor(dev, 0, &config) != 0 || !config)
            return out;
    }
    libusb_device_descriptor desc{};
    libusb_get_device_descriptor(dev, &desc);
    for (int i = 0; i < config->bNumInterfaces && !out.ok; ++i) {
        const libusb_interface& iface = config->interface[i];
        for (int a = 0; a < iface.num_altsetting && !out.ok; ++a) {
            const libusb_interface_descriptor& alt = iface.altsetting[a];
            if (alt.bNumEndpoints < 2)
                continue;
            if (desc.bDeviceClass == LIBUSB_CLASS_PER_INTERFACE
                && alt.bInterfaceClass == kUsbClassPrinter
                && alt.bInterfaceSubClass == kUsbSubclassPrinter
                && alt.bInterfaceProtocol == kUsbProtocolIpp) {
                continue;
            }
            unsigned char epIn = 0;
            unsigned char epOut = 0;
            int epInType = 0;
            int epOutType = 0;
            for (int e = 0; e < alt.bNumEndpoints; ++e) {
                const libusb_endpoint_descriptor& ep = alt.endpoint[e];
                if ((ep.bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) != LIBUSB_TRANSFER_TYPE_BULK)
                    continue;
                if (ep.bEndpointAddress & LIBUSB_ENDPOINT_IN) {
                    if (!epIn) {
                        epIn = ep.bEndpointAddress;
                        epInType = ep.bmAttributes & LIBUSB_TRANSFER_TYPE_MASK;
                    }
                } else if (!epOut) {
                    epOut = ep.bEndpointAddress;
                    epOutType = ep.bmAttributes & LIBUSB_TRANSFER_TYPE_MASK;
                }
            }
            if (epIn && epOut && epInType == LIBUSB_TRANSFER_TYPE_BULK && epOutType == LIBUSB_TRANSFER_TYPE_BULK) {
                out.interfaceNumber = alt.bInterfaceNumber;
                out.altsetting = alt.bAlternateSetting;
                out.epIn = epIn;
                out.epOut = epOut;
                out.ok = true;
            }
        }
    }
    libusb_free_config_descriptor(config);
    return out;
}

struct UsbDeviceGuard {
    libusb_device_handle* handle = nullptr;
    int iface = -1;
    bool claimed = false;
    bool detached = false;
    int altsetting = 0;
    int numAltSettings = 0;
    unsigned char epIn = 0;
    unsigned char epOut = 0;

    ~UsbDeviceGuard()
    {
        if (handle) {
            if (claimed && iface >= 0)
                libusb_release_interface(handle, iface);
            if (detached && iface >= 0)
                libusb_attach_kernel_driver(handle, iface);
            libusb_close(handle);
        }
    }
};

PrintResult makeError(const QString& code, const QString& message)
{
    PrintResult r;
    r.ok = false;
    r.errorCode = code;
    r.error = message;
    return r;
}

bool sendAll(libusb_device_handle* handle, unsigned char epOut, const unsigned char* data,
             size_t length, const std::function<void(size_t, size_t)>& progress, int& errCode)
{
    size_t offset = 0;
    while (offset < length) {
        const int chunk = static_cast<int>(std::min<size_t>(kUrbXferSize, length - offset));
        int transferred = 0;
        const int rc = libusb_bulk_transfer(handle, epOut, const_cast<unsigned char*>(data + offset),
                                            chunk, &transferred, kUsbTimeoutMs);
        if (rc != 0) {
            errCode = rc;
            return false;
        }
        if (transferred <= 0) {
            errCode = LIBUSB_ERROR_IO;
            return false;
        }
        offset += static_cast<size_t>(transferred);
        if (progress)
            progress(offset, length);
    }
    return true;
}

bool readStatus(libusb_device_handle* handle, unsigned char epIn, unsigned char out[kReadbackLen],
                int& rcOut)
{
    int transferred = 0;
    const int rc = libusb_bulk_transfer(handle, epIn, out, kReadbackLen, &transferred, kUsbTimeoutMs);
    rcOut = rc;
    return rc == 0 && transferred == kReadbackLen;
}

bool clearPrinterError(libusb_device_handle* handle, unsigned char epOut)
{
    static const unsigned char clear[12] = {0x40, 0x10, 0x00, 0x00, 0x00, 0x00,
                                            0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    int transferred = 0;
    return libusb_bulk_transfer(handle, epOut, const_cast<unsigned char*>(clear), 12,
                                &transferred, kUsbTimeoutMs) == 0;
}

PrintResult detectStatusError(unsigned char* status, libusb_device_handle* handle, unsigned char epOut)
{
    const unsigned char e = status[2];
    if (e == 0)
        return {};
    clearPrinterError(handle, epOut);
    switch (e) {
    case 0x01:
        return makeError(QStringLiteral("paper_out"),
                         QStringLiteral("Printer is out of paper or has a paper feed problem. Load paper and try again."));
    case 0x04:
        return makeError(QStringLiteral("ribbon_problem"),
                         QStringLiteral("Ink ribbon problem or ribbon not loaded. Check the SELPHY ink cassette."));
    case 0x08:
        return makeError(QStringLiteral("ribbon_depleted"),
                         QStringLiteral("Ink ribbon is depleted. Replace the SELPHY ink/paper pack."));
    case 0x80:
        return makeError(QStringLiteral("ribbon_problem"),
                         QStringLiteral("No ink ribbon loaded. Insert a SELPHY ink cassette."));
    default:
        return makeError(QStringLiteral("cover_open"),
                         QStringLiteral("Printer error 0x%1 — check the cover is closed, paper tray and ink ribbon are seated.")
                             .arg(e, 2, 16, QLatin1Char('0')));
    }
}

bool checkPaperIdAtIdle(unsigned char* status, const MediaSpec& spec, PrintResult& err)
{
    const unsigned char pc = status[6];
    const unsigned char paper = (pc >> 4) & 0x0f;
    const unsigned char ribbon = pc & 0x0f;
    const unsigned char need = spec.paperCode & 0x0f;
    if (paper == 0) {
        err = makeError(QStringLiteral("paper_out"),
                        QStringLiteral("No paper tray/cassette loaded. Insert %1 paper.").arg(printMediaDisplayName(spec.media)));
        return false;
    }
    if (paper != need) {
        err = makeError(QStringLiteral("paper_mismatch"),
                        QStringLiteral("Paper ID mismatch: printer reports paper 0x%1, job requires 0x%2 (%3).")
                            .arg(paper, 0, 16).arg(need, 0, 16).arg(printMediaDisplayName(spec.media)));
        return false;
    }
    if (ribbon == 0) {
        err = makeError(QStringLiteral("ribbon_problem"),
                        QStringLiteral("No ink ribbon loaded. Insert a matching SELPHY ink cassette."));
        return false;
    }
    if (ribbon != need) {
        err = makeError(QStringLiteral("paper_mismatch"),
                        QStringLiteral("Paper/ribbon ID mismatch: ribbon 0x%1 does not match paper/ribbon 0x%2.")
                            .arg(ribbon, 0, 16).arg(need, 0, 16));
        return false;
    }
    return true;
}

bool waitForStatus(libusb_device_handle* handle, unsigned char epIn, unsigned char epOut,
                   const std::array<signed char, kReadbackLen>& pattern,
                   const char* stageName, PrintResult& err, int timeoutMs = kWaitTimeoutMs)
{
    const qint64 deadline = QDateTime::currentMSecsSinceEpoch() + timeoutMs;
    while (QDateTime::currentMSecsSinceEpoch() < deadline) {
        unsigned char status[kReadbackLen]{};
        int rc = 0;
        if (!readStatus(handle, epIn, status, rc)) {
            if (rc == LIBUSB_ERROR_TIMEOUT) {
                err = makeError(QStringLiteral("timeout"),
                                QStringLiteral("Printer timed out while waiting for %1.").arg(QLatin1String(stageName)));
            } else {
                err = makeError(QStringLiteral("usb_error"),
                                QStringLiteral("%1 while waiting for %2.").arg(libusbErrorDescription(rc), QLatin1String(stageName)));
            }
            return false;
        }
        PrintResult se = detectStatusError(status, handle, epOut);
        if (!se.error.isEmpty()) {
            err = se;
            return false;
        }
        if (fancyMemcmp(status, pattern))
            return true;
        QThread::msleep(80);
    }
    err = makeError(QStringLiteral("timeout"),
                    QStringLiteral("Printer timed out after %1 s waiting for %2.").arg(timeoutMs / 1000).arg(QLatin1String(stageName)));
    return false;
}

} // namespace

QString libusbErrorDescription(int rc)
{
    const char* canonical = libusb_error_name(rc);
    const QString name = (canonical && *canonical)
        ? QString::fromLatin1(canonical)
        : QStringLiteral("LIBUSB_ERROR_%1").arg(rc);
    return QStringLiteral("%1 (%2): %3").arg(name).arg(rc).arg(libusbErrorName(rc));
}

QString modelDisplayName(Model model)
{
    for (const SupportedPrinter& p : kSupportedPrinters) {
        if (p.model == model)
            return QString::fromLatin1(p.displayName);
    }
    return QStringLiteral("Canon SELPHY CP-200");
}

quint16 productIdForModel(Model model)
{
    for (const SupportedPrinter& p : kSupportedPrinters) {
        if (p.model == model)
            return p.productId;
    }
    return kCp200ProductId;
}

bool modelFromProductId(quint16 pid, Model& out)
{
    for (const SupportedPrinter& p : kSupportedPrinters) {
        if (p.vendorId == kCanonVendorId && p.productId == pid) {
            out = p.model;
            return true;
        }
    }
    return false;
}

MediaSpec mediaSpecFor(PrintMedia media)
{
    MediaSpec s;
    s.media = media;
    s.canvasSize = printCanvasSize(media);
    if (media == PrintMedia::LP) {
        s.nativeWidth = 1100;
        s.nativeHeight = 1456;
        s.paperCode = 0x02;
        s.jobCode = 0x22;
    } else {
        s.nativeWidth = 1232;
        s.nativeHeight = 1808;
        s.paperCode = 0x01;
        s.jobCode = 0x11;
    }
    s.planeBytes = s.nativeWidth * s.nativeHeight;
    return s;
}

int expectedRawSize(const MediaSpec& spec)
{
    return 12 + 3 * (12 + spec.planeBytes);
}

int spoolSizeFor(PrintMedia media)
{
    return expectedRawSize(mediaSpecFor(media));
}

QList<DeviceInfo> detectPrinters(QString* error)
{
    if (error)
        error->clear();
    QList<DeviceInfo> found;
    LibusbContext lc;
    if (!lc.init()) {
        if (error)
            *error = QStringLiteral("Cannot initialize libusb");
        return found;
    }
    libusb_device** list = nullptr;
    const ssize_t count = libusb_get_device_list(lc.ctx, &list);
    if (count < 0) {
        if (error)
            *error = QStringLiteral("Cannot enumerate USB devices: %1")
                         .arg(libusbErrorDescription(int(count)));
        return found;
    }
    for (ssize_t i = 0; i < count; ++i) {
        libusb_device* dev = list[i];
        libusb_device_descriptor desc{};
        if (libusb_get_device_descriptor(dev, &desc) != 0)
            continue;
        if (desc.idVendor != kCanonVendorId)
            continue;
        const KnownLegacyModel* known = knownLegacyModel(desc.idProduct);
        const bool printerIface = hasUsbPrinterInterface(dev);
        if (!known && !printerIface)
            continue;
        DeviceInfo info;
        info.vendorId = desc.idVendor;
        info.productId = desc.idProduct;
        info.supported = known && known->supported;
        Model model = Model::CP200;
        if (info.supported && modelFromProductId(desc.idProduct, model))
            info.model = model;
        if (known)
            info.modelName = QString::fromLatin1(known->name);
        else
            info.modelName = QStringLiteral("Canon USB printer 04a9:%1")
                                 .arg(desc.idProduct, 4, 16, QLatin1Char('0'));
        info.bus = libusb_get_bus_number(dev);
        info.address = libusb_get_device_address(dev);
        info.path = QStringLiteral("%1:%2").arg(info.bus).arg(info.address);
        int openRc = 0;
        info.serial = serialFor(dev, desc, &openRc);
        if (openRc != 0) {
            info.openError = openRc;
            const char* canonical = libusb_error_name(openRc);
            info.openErrorName = (canonical && *canonical)
                ? QString::fromLatin1(canonical)
                : QStringLiteral("LIBUSB_ERROR_%1").arg(openRc);
            info.openErrorMessage = libusbErrorDescription(openRc);
            if (error && error->isEmpty()) {
                *error = QStringLiteral("%1 (04a9:%2): %3")
                             .arg(info.modelName,
                                  QString::number(info.productId, 16).rightJustified(4, QLatin1Char('0')),
                                  info.openErrorMessage);
            }
        }
        found.append(info);
    }
    libusb_free_device_list(list, 1);
    return found;
}

QByteArray buildSpool(const QImage& canvasIn, PrintMedia media, Model model, QString* error)
{
    Q_UNUSED(model);
    if (error)
        error->clear();
    if (canvasIn.isNull()) {
        if (error)
            *error = QStringLiteral("No print canvas image");
        return {};
    }
    QImage img = canvasIn.format() == QImage::Format_RGB888
        ? canvasIn
        : canvasIn.convertToFormat(QImage::Format_RGB888);
    if (img.isNull()) {
        if (error)
            *error = QStringLiteral("Cannot convert print canvas to RGB888");
        return {};
    }
    const MediaSpec spec = mediaSpecFor(media);
    // Design canvas is landscape (e.g. 1872x1248); the CP-xxx raster is
    // portrait (1232x1808 / 1100x1456). Rotate once, then resample to native.
    if (img.width() > img.height())
        img = img.transformed(QTransform().rotate(90));
    if (img.width() != spec.nativeWidth || img.height() != spec.nativeHeight) {
        img = img.scaled(spec.nativeWidth, spec.nativeHeight, Qt::IgnoreAspectRatio,
                         Qt::SmoothTransformation);
    }
    if (img.isNull() || img.format() != QImage::Format_RGB888
        || img.width() != spec.nativeWidth || img.height() != spec.nativeHeight) {
        if (error)
            *error = QStringLiteral("Cannot prepare native printer raster");
        return {};
    }

    const int planeBytes = spec.planeBytes;
    const int total = expectedRawSize(spec);
    QByteArray spool;
    spool.reserve(total);
    spool.append(initHeaderFor(spec));

    // Plane order Y (0), M (1), C (2); inks are 0 = no dye, 255 = full dye.
    const int channelForPlane[3] = {2, 1, 0}; // Y from blue, M from green, C from red
    for (int plane = 0; plane < 3; ++plane) {
        spool.append(planeHeaderFor(static_cast<quint8>(plane), static_cast<quint32>(planeBytes)));
        const int startSize = spool.size();
        spool.resize(startSize + planeBytes);
        unsigned char* dst = reinterpret_cast<unsigned char*>(spool.data() + startSize);
        const int ch = channelForPlane[plane];
        int o = 0;
        for (int y = 0; y < img.height(); ++y) {
            const unsigned char* row = img.constScanLine(y);
            for (int x = 0; x < img.width(); ++x)
                dst[o++] = static_cast<unsigned char>(255 - row[x * 3 + ch]);
        }
    }
    if (spool.size() != total) {
        if (error)
            *error = QStringLiteral("Internal spool size mismatch (%1 vs %2)").arg(spool.size()).arg(total);
        return {};
    }
    return spool;
}

bool saveDryRun(const QImage& canvas, PrintMedia media, Model model,
                const QString& outputPath, QString* error)
{
    if (error)
        error->clear();
    if (outputPath.trimmed().isEmpty()) {
        if (error)
            *error = QStringLiteral("Empty output path");
        return false;
    }
    const QString suffix = QFileInfo(outputPath).suffix().toLower();
    if (suffix == QLatin1String("png")) {
        QImage img = canvas.format() == QImage::Format_RGB888
            ? canvas : canvas.convertToFormat(QImage::Format_RGB888);
        if (img.isNull() || !img.save(outputPath, "PNG")) {
            if (error)
                *error = QStringLiteral("Cannot save PNG: %1").arg(outputPath);
            return false;
        }
        return true;
    }
    if (suffix == QLatin1String("raw")) {
        const QByteArray spool = buildSpool(canvas, media, model, error);
        if (spool.isEmpty())
            return false;
        QFile f(outputPath);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            if (error)
                *error = QStringLiteral("Cannot open RAW spool for writing: %1").arg(outputPath);
            return false;
        }
        if (f.write(spool) != spool.size()) {
            if (error)
                *error = QStringLiteral("Failed to write RAW spool: %1").arg(outputPath);
            return false;
        }
        return true;
    }
    if (error)
        *error = QStringLiteral("Dry Run supports .raw spool or .png (got %1)").arg(QFileInfo(outputPath).fileName());
    return false;
}

PrintResult printDirect(const QImage& canvas, PrintMedia media, Model model,
                        int copies, const QString& serialFilter, const ProgressFn& progress)
{
    if (copies < 1)
        copies = 1;
    if (canvas.isNull())
        return makeError(QStringLiteral("invalid_image"), QStringLiteral("No image to print"));
    QString buildErr;
    const QByteArray spool = buildSpool(canvas, media, model, &buildErr);
    if (spool.isEmpty())
        return makeError(QStringLiteral("invalid_image"), buildErr);
    const MediaSpec spec = mediaSpecFor(media);

    LibusbContext lc;
    if (!lc.init())
        return makeError(QStringLiteral("usb_error"), QStringLiteral("Cannot initialize libusb"));
    libusb_device** list = nullptr;
    const ssize_t count = libusb_get_device_list(lc.ctx, &list);
    if (count < 0)
        return makeError(QStringLiteral("usb_error"), QStringLiteral("Cannot enumerate USB devices"));

    libusb_device* target = nullptr;
    libusb_device_descriptor targetDesc{};
    int firstOpenError = 0;
    for (ssize_t i = 0; i < count; ++i) {
        libusb_device_descriptor desc{};
        if (libusb_get_device_descriptor(list[i], &desc) != 0)
            continue;
        if (desc.idVendor != kCanonVendorId || desc.idProduct != productIdForModel(model))
            continue;
        if (!serialFilter.isEmpty()) {
            int serialOpenRc = 0;
            const QString s = serialFor(list[i], desc, &serialOpenRc);
            if (serialOpenRc != 0) {
                if (firstOpenError == 0)
                    firstOpenError = serialOpenRc;
                continue;
            }
            if (s != serialFilter)
                continue;
        }
        target = list[i];
        targetDesc = desc;
        break;
    }
    if (!target) {
        libusb_free_device_list(list, 1);
        if (firstOpenError != 0)
            return makeError(firstOpenError == LIBUSB_ERROR_ACCESS
                                 ? QStringLiteral("permission") : QStringLiteral("usb_error"),
                             QStringLiteral("Cannot open %1: %2")
                                 .arg(modelDisplayName(model),
                                      libusbErrorDescription(firstOpenError)));
        QString other;
        if (model == Model::CP200)
            other = QStringLiteral(" (CP740 uses 04a9:3171)");
        else
            other = QStringLiteral(" (CP-200 uses 04a9:307c)");
        return makeError(QStringLiteral("no_printer"),
                         QStringLiteral("%1 not found on USB 04a9:%2%3. Connect the printer and check the udev rule 99-cutting-floor-selphy.rules.")
                             .arg(modelDisplayName(model),
                                  QString::number(productIdForModel(model), 16).rightJustified(4, QLatin1Char('0')),
                                  other));
    }

    UsbDeviceGuard guard;
    int rc = libusb_open(target, &guard.handle);
    if (rc != 0 || !guard.handle) {
        libusb_free_device_list(list, 1);
        const QString detail = libusbErrorDescription(rc != 0 ? rc : LIBUSB_ERROR_OTHER);
        if (rc == LIBUSB_ERROR_ACCESS) {
            return makeError(QStringLiteral("permission"),
                             QStringLiteral("Cannot open %1: %2. Update/install /usr/lib/udev/rules.d/99-cutting-floor-selphy.rules (TAG+=\"uaccess\", RUN{builtin}+=\"uaccess\") and reconnect the printer.")
                                 .arg(modelDisplayName(model), detail));
        }
        if (rc == LIBUSB_ERROR_BUSY) {
            return makeError(QStringLiteral("usb_error"),
                             QStringLiteral("Cannot open %1: %2. Another process is holding the USB interface; close it or run Refresh.")
                                 .arg(modelDisplayName(model), detail));
        }
        if (rc == LIBUSB_ERROR_NO_DEVICE) {
            return makeError(QStringLiteral("usb_error"),
                             QStringLiteral("Cannot open %1: %2. Reconnect the USB cable and run Refresh.")
                                 .arg(modelDisplayName(model), detail));
        }
        return makeError(QStringLiteral("usb_error"),
                         QStringLiteral("Cannot open %1: %2").arg(modelDisplayName(model), detail));
    }
    const EndpointInfo eps = findBulkEndpoints(target);
    libusb_free_device_list(list, 1);
    if (!eps.ok)
        return makeError(QStringLiteral("usb_error"),
                         QStringLiteral("No bulk IN/OUT endpoints found on %1").arg(modelDisplayName(model)));
    guard.iface = eps.interfaceNumber;
    guard.altsetting = eps.altsetting;
    guard.epIn = eps.epIn;
    guard.epOut = eps.epOut;

    if (libusb_kernel_driver_active(guard.handle, guard.iface) == 1) {
        const int drc = libusb_detach_kernel_driver(guard.handle, guard.iface);
        if (drc == 0)
            guard.detached = true;
        else if (drc != LIBUSB_ERROR_NOT_SUPPORTED && drc != LIBUSB_ERROR_NOT_FOUND)
            return makeError(QStringLiteral("usb_error"),
                             QStringLiteral("Cannot detach kernel driver (usblp): %1").arg(libusbErrorDescription(drc)));
    }
    for (int attempt = 0; attempt < kClaimAttempts; ++attempt) {
        rc = libusb_claim_interface(guard.handle, guard.iface);
        if (rc == 0) {
            guard.claimed = true;
            break;
        }
        if (rc != LIBUSB_ERROR_BUSY)
            break;
        QThread::msleep(100);
    }
    if (!guard.claimed) {
        return makeError(QStringLiteral("usb_error"),
                         QStringLiteral("Cannot claim USB interface %1: %2").arg(guard.iface).arg(libusbErrorDescription(rc)));
    }
    if (eps.altsetting != 0) {
        rc = libusb_set_interface_alt_setting(guard.handle, guard.iface, eps.altsetting);
        if (rc != 0) {
            return makeError(QStringLiteral("usb_error"),
                             QStringLiteral("Cannot set USB alt setting: %1").arg(libusbErrorDescription(rc)));
        }
    }

    PrintResult result;
    result.ok = false;
    // `spool` already holds init + 3 plane headers/payloads at known offsets.
    const int initLen = 12;
    const int planeChunk = 12 + spec.planeBytes; // header + payload per plane

    if (progress)
        progress(0, copies, 0, QStringLiteral("Connected: %1").arg(modelDisplayName(model)));

    for (int copy = 0; copy < copies; ++copy) {
        PrintResult stageErr;
        // Wait for idle and validate paper/ribbon before sending init.
        const qint64 idleDeadline = QDateTime::currentMSecsSinceEpoch() + kWaitTimeoutMs;
        bool gotIdle = false;
        while (QDateTime::currentMSecsSinceEpoch() < idleDeadline) {
            unsigned char status[kReadbackLen]{};
            int rrc = 0;
            if (!readStatus(guard.handle, guard.epIn, status, rrc)) {
                if (rrc == LIBUSB_ERROR_TIMEOUT) {
                    stageErr = makeError(QStringLiteral("timeout"),
                                         QStringLiteral("Printer timed out waiting for idle status (check printer power/cable)."));
                } else {
                    stageErr = makeError(QStringLiteral("usb_error"),
                                         QStringLiteral("%1 while reading printer status.").arg(libusbErrorDescription(rrc)));
                }
                break;
            }
            PrintResult se = detectStatusError(status, guard.handle, guard.epOut);
            if (!se.error.isEmpty()) {
                stageErr = se;
                break;
            }
            if (fancyMemcmp(status, kIdleReadback)) {
                if (!checkPaperIdAtIdle(status, spec, stageErr))
                    break;
                gotIdle = true;
                break;
            }
            QThread::msleep(120);
        }
        if (!gotIdle) {
            if (stageErr.error.isEmpty())
                stageErr = makeError(QStringLiteral("timeout"),
                                     QStringLiteral("Printer did not become idle in time."));
            result.error = stageErr.error;
            result.errorCode = stageErr.errorCode;
            result.copiesDone = copy;
            return result;
        }

        if (progress)
            progress(copy, copies, 10, copy == 0 ? QStringLiteral("Sending init to %1…").arg(modelDisplayName(model))
                                                 : QStringLiteral("Copy %1/%2").arg(copy + 1).arg(copies));
        int errCode = 0;
        if (!sendAll(guard.handle, guard.epOut,
                     reinterpret_cast<const unsigned char*>(spool.constData()), initLen,
                     {}, errCode)) {
            result.error = QStringLiteral("%1 while sending init.").arg(libusbErrorDescription(errCode));
            result.errorCode = QStringLiteral("usb_error");
            result.copiesDone = copy;
            return result;
        }

        const std::array<signed char, kReadbackLen>* waits[4] = {
            &kReadyYReadback, &kReadyMReadback, &kReadyCReadback, &kDoneReadback};
        const char* waitNames[4] = {"yellow/init readiness", "magenta readiness", "cyan readiness", "completion"};
        const int basePercent[4] = {15, 42, 68, 92};
        for (int plane = 0; plane < 3; ++plane) {
            if (!waitForStatus(guard.handle, guard.epIn, guard.epOut, *waits[plane], waitNames[plane], stageErr)) {
                result.error = stageErr.error;
                result.errorCode = stageErr.errorCode;
                result.copiesDone = copy;
                return result;
            }
            const int planeOffset = initLen + plane * planeChunk;
            const char* planeName = plane == 0 ? "Yellow" : (plane == 1 ? "Magenta" : "Cyan");
            if (progress)
                progress(copy, copies, basePercent[plane], QStringLiteral("Sending %1 plane…").arg(QLatin1String(planeName)));
            const int pStart = basePercent[plane];
            const int pSpan = (plane < 2 ? basePercent[plane + 1] : 90) - pStart;
            const bool sent = sendAll(
                guard.handle, guard.epOut,
                reinterpret_cast<const unsigned char*>(spool.constData() + planeOffset),
                static_cast<size_t>(planeChunk),
                [&](size_t done, size_t total) {
                    if (progress) {
                        const int pct = pStart + static_cast<int>(pSpan * (static_cast<double>(done) / std::max<size_t>(1, total)));
                        progress(copy, copies, std::clamp(pct, 0, 99),
                                 QStringLiteral("Sending %1 plane…").arg(QLatin1String(planeName)));
                    }
                },
                errCode);
            if (!sent) {
                result.error = QStringLiteral("%1 while sending %2 plane.").arg(libusbErrorDescription(errCode), QLatin1String(planeName));
                result.errorCode = QStringLiteral("usb_error");
                result.copiesDone = copy;
                return result;
            }
        }
        if (!waitForStatus(guard.handle, guard.epIn, guard.epOut, kDoneReadback, "job completion", stageErr)) {
            result.error = stageErr.error;
            result.errorCode = stageErr.errorCode;
            result.copiesDone = copy;
            return result;
        }
        if (progress)
            progress(copy, copies, 100, QStringLiteral("Copy %1/%2 complete").arg(copy + 1).arg(copies));
    }
    result.ok = true;
    result.copiesDone = copies;
    return result;
}

QStringList cupsPrinters(QString* error)
{
    if (error)
        error->clear();
    const QString lpstat = QStandardPaths::findExecutable(QStringLiteral("lpstat"));
    if (lpstat.isEmpty()) {
        if (error)
            *error = QStringLiteral("CUPS lpstat not available");
        return {};
    }
    QProcess p;
    p.start(lpstat, {QStringLiteral("-v")});
    if (!p.waitForFinished(4000)) {
        p.kill();
        if (error)
            *error = QStringLiteral("CUPS lpstat timed out");
        return {};
    }
    QStringList names;
    const QString out = QString::fromLocal8Bit(p.readAllStandardOutput());
    for (const QString& line : out.split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
        const QString trimmed = line.trimmed();
        if (!trimmed.startsWith(QStringLiteral("device for ")))
            continue;
        const QString rest = trimmed.mid(QStringLiteral("device for ").size());
        const int colon = rest.indexOf(QLatin1Char(':'));
        if (colon > 0)
            names << rest.left(colon).trimmed();
    }
    names.removeDuplicates();
    if (p.exitCode() != 0 && names.isEmpty() && error)
        *error = QString::fromLocal8Bit(p.readAllStandardError()).trimmed();
    return names;
}

PrintResult printViaCups(const QImage& canvas, PrintMedia media, const QString& printerName,
                         int copies, const ProgressFn& progress)
{
    Q_UNUSED(media);
    if (copies < 1)
        copies = 1;
    if (canvas.isNull())
        return makeError(QStringLiteral("invalid_image"), QStringLiteral("No image to print"));
    const QString lp = QStandardPaths::findExecutable(QStringLiteral("lp"));
    if (lp.isEmpty())
        return makeError(QStringLiteral("cups_unavailable"),
                         QStringLiteral("CUPS `lp` command not found. Install cups-client / gutenprint-cups."));
    QTemporaryDir tmp(QDir::tempPath() + QStringLiteral("/cf-cups-XXXXXX"));
    if (!tmp.isValid())
        return makeError(QStringLiteral("cups_error"), QStringLiteral("Cannot create temporary folder for CUPS"));
    const QString path = tmp.filePath(QStringLiteral("cutting-floor-print.png"));
    QImage img = canvas.format() == QImage::Format_RGB888 ? canvas : canvas.convertToFormat(QImage::Format_RGB888);
    if (img.isNull() || !img.save(path, "PNG"))
        return makeError(QStringLiteral("cups_error"), QStringLiteral("Cannot write temporary print PNG"));
    QStringList args;
    if (!printerName.trimmed().isEmpty()) {
        args << QStringLiteral("-d") << printerName.trimmed();
    }
    args << QStringLiteral("-n") << QString::number(copies) << path;
    if (progress)
        progress(0, copies, 10, QStringLiteral("Submitting to CUPS%1…")
                                         .arg(printerName.trimmed().isEmpty() ? QString() : QStringLiteral(" / ") + printerName.trimmed()));
    QProcess p;
    p.start(lp, args);
    if (!p.waitForFinished(15000)) {
        p.kill();
        return makeError(QStringLiteral("timeout"), QStringLiteral("CUPS `lp` timed out."));
    }
    if (p.exitCode() != 0) {
        const QString err = QString::fromLocal8Bit(p.readAllStandardError()).trimmed();
        return makeError(QStringLiteral("cups_error"),
                         QStringLiteral("CUPS/lp failed: %1").arg(err.isEmpty() ? QStringLiteral("exit %1").arg(p.exitCode()) : err));
    }
    if (progress)
        progress(0, copies, 100, QStringLiteral("Sent to CUPS"));
    PrintResult r;
    r.ok = true;
    r.copiesDone = copies;
    return r;
}

} // namespace Selphy
} // namespace cf
