// SPDX-License-Identifier: GPL-3.0-or-later
#include "mainwindow.h"

#include "engine/imageio.h"

#include <QApplication>
#include <QCommandLineParser>
#include <QFile>
#include <QFont>
#include <QGuiApplication>
#include <QIcon>
#include <QImageReader>
#include <QPalette>
#include <QPixmapCache>
#include <QScreen>
#include <QStyle>
#include <QStyleFactory>
#include <QTextStream>

#include <algorithm>

#if defined(__GLIBC__)
#include <malloc.h>
#endif

int main(int argc, char** argv)
{
#if defined(__GLIBC__)
    // Large transient image buffers (full-res geometry/ROI and 1920x1440
    // proxy previews) should use mmap so freeing them returns pages to the OS
    // immediately even when they were allocated in a worker thread. The
    // threshold is fixed (glibc disables its dynamic threshold adjustment),
    // preventing freed 30 MB buffers from lingering in per-thread arenas.
    mallopt(M_MMAP_THRESHOLD, 4 * 1024 * 1024);
#endif
    QGuiApplication::setHighDpiScaleFactorRoundingPolicy(Qt::HighDpiScaleFactorRoundingPolicy::PassThrough);
    QApplication app(argc, argv);

    QCoreApplication::setOrganizationName(QStringLiteral("nerd771"));
    QCoreApplication::setOrganizationDomain(QStringLiteral("github.com"));
    QCoreApplication::setApplicationName(QStringLiteral("cutting-floor"));
    QGuiApplication::setApplicationDisplayName(QStringLiteral("Cutting Floor"));
    QCoreApplication::setApplicationVersion(QStringLiteral("1.10.0"));
    QGuiApplication::setDesktopFileName(QStringLiteral("cutting-floor"));

    // Bound global decode/pixmap caches to keep memory predictable on 16 GB
    // laptops. QImageReader's limit protects against corrupt giant headers.
    (void)QImageReader::setAllocationLimit(256);
    const quint64 memBytes = cf::ImageIO::physicalMemoryBytes();
    const bool tightMemory = memBytes == 0 || memBytes < 20ULL * 1024ULL * 1024ULL * 1024ULL;
    QPixmapCache::setCacheLimit(tightMemory ? 8192 : 16384);

    if (QStyle* fusion = QStyleFactory::create(QStringLiteral("Fusion")))
        app.setStyle(fusion);

    QPalette pal;
    pal.setColor(QPalette::Window, QColor(0x18, 0x18, 0x18));
    pal.setColor(QPalette::WindowText, QColor(0xEC, 0xEC, 0xEC));
    pal.setColor(QPalette::Base, QColor(0x12, 0x12, 0x12));
    pal.setColor(QPalette::AlternateBase, QColor(0x1C, 0x1C, 0x1C));
    pal.setColor(QPalette::Text, QColor(0xEC, 0xEC, 0xEC));
    pal.setColor(QPalette::Button, QColor(0x22, 0x22, 0x22));
    pal.setColor(QPalette::ButtonText, QColor(0xEC, 0xEC, 0xEC));
    pal.setColor(QPalette::BrightText, QColor(0xFF, 0xFF, 0xFF));
    pal.setColor(QPalette::Highlight, QColor(0xF0, 0xF0, 0xF0));
    pal.setColor(QPalette::HighlightedText, QColor(0x11, 0x11, 0x11));
    pal.setColor(QPalette::ToolTipBase, QColor(0x22, 0x22, 0x22));
    pal.setColor(QPalette::ToolTipText, QColor(0xEC, 0xEC, 0xEC));
    pal.setColor(QPalette::PlaceholderText, QColor(0x9C, 0x9C, 0x9C));
    pal.setColor(QPalette::Mid, QColor(0x3A, 0x3A, 0x3A));
    pal.setColor(QPalette::Dark, QColor(0x14, 0x14, 0x14));
    pal.setColor(QPalette::Light, QColor(0x44, 0x44, 0x44));
    pal.setColor(QPalette::Shadow, QColor(0x0E, 0x0E, 0x0E));
    pal.setColor(QPalette::Disabled, QPalette::WindowText, QColor(0x7A, 0x7A, 0x7A));
    pal.setColor(QPalette::Disabled, QPalette::Text, QColor(0x7A, 0x7A, 0x7A));
    pal.setColor(QPalette::Disabled, QPalette::ButtonText, QColor(0x72, 0x72, 0x72));
    app.setPalette(pal);

    QFont font(QStringLiteral("Noto Sans"));
    font.setPointSizeF(9.5);
    font.setHintingPreference(QFont::PreferFullHinting);
    app.setFont(font);
    app.setWindowIcon(QIcon(QStringLiteral(":/icons/cutting-floor.svg")));

    QFile styleFile(QStringLiteral(":/style.qss"));
    if (styleFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
        app.setStyleSheet(QString::fromUtf8(styleFile.readAll()));
    } else {
        QTextStream(stderr) << "Cutting Floor: embedded stylesheet is missing\n";
    }

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Cutting Floor — a fast, minimalist darkroom for JPEG and DNG RAW photos from old digital cameras."));
    parser.addHelpOption();
    parser.addVersionOption();
    parser.addPositionalArgument(QStringLiteral("path"), QStringLiteral("Image file or folder to open"), QStringLiteral("[path]"));
    parser.process(app);

    MainWindow window;
    window.openStartup(parser.positionalArguments().value(0));

    if (QScreen* screen = QGuiApplication::primaryScreen()) {
        const QRect avail = screen->availableGeometry();
        const int ww = std::clamp(std::min(1840, avail.width() - 48), 1120, 2400);
        const int wh = std::clamp(std::min(1020, avail.height() - 56), 700, 1400);
        window.resize(ww, wh);
        window.move(avail.center() - QPoint(ww / 2, wh / 2));
    }
    window.show();
    return app.exec();
}
