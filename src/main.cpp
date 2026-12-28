// SPDX-License-Identifier: GPL-3.0-or-later
#include "mainwindow.h"

#include <QApplication>
#include <QCommandLineParser>
#include <QFile>
#include <QFont>
#include <QGuiApplication>
#include <QIcon>
#include <QPalette>
#include <QScreen>
#include <QStyle>
#include <QStyleFactory>
#include <QTextStream>

#include <algorithm>

int main(int argc, char** argv)
{
    QGuiApplication::setHighDpiScaleFactorRoundingPolicy(Qt::HighDpiScaleFactorRoundingPolicy::PassThrough);
    QApplication app(argc, argv);

    QCoreApplication::setOrganizationName(QStringLiteral("nerd771"));
    QCoreApplication::setOrganizationDomain(QStringLiteral("github.com"));
    QCoreApplication::setApplicationName(QStringLiteral("cutting-floor"));
    QGuiApplication::setApplicationDisplayName(QStringLiteral("Cutting Floor"));
    QCoreApplication::setApplicationVersion(QStringLiteral("1.0.0"));
    QGuiApplication::setDesktopFileName(QStringLiteral("cutting-floor"));

    if (QStyle* fusion = QStyleFactory::create(QStringLiteral("Fusion")))
        app.setStyle(fusion);

    QPalette pal;
    pal.setColor(QPalette::Window, QColor(0, 0, 0));
    pal.setColor(QPalette::WindowText, QColor(0xD0, 0xD0, 0xD0));
    pal.setColor(QPalette::Base, QColor(0, 0, 0));
    pal.setColor(QPalette::AlternateBase, QColor(0x0B, 0x0B, 0x0B));
    pal.setColor(QPalette::Text, QColor(0xD0, 0xD0, 0xD0));
    pal.setColor(QPalette::Button, QColor(0x0F, 0x0F, 0x0F));
    pal.setColor(QPalette::ButtonText, QColor(0xD0, 0xD0, 0xD0));
    pal.setColor(QPalette::BrightText, QColor(0xFF, 0xFF, 0xFF));
    pal.setColor(QPalette::Highlight, QColor(0xEA, 0xEA, 0xEA));
    pal.setColor(QPalette::HighlightedText, QColor(0, 0, 0));
    pal.setColor(QPalette::ToolTipBase, QColor(0x0B, 0x0B, 0x0B));
    pal.setColor(QPalette::ToolTipText, QColor(0xC8, 0xC8, 0xC8));
    pal.setColor(QPalette::PlaceholderText, QColor(0x66, 0x66, 0x66));
    pal.setColor(QPalette::Mid, QColor(0x22, 0x22, 0x22));
    pal.setColor(QPalette::Dark, QColor(0, 0, 0));
    pal.setColor(QPalette::Light, QColor(0x33, 0x33, 0x33));
    pal.setColor(QPalette::Shadow, QColor(0, 0, 0));
    pal.setColor(QPalette::Disabled, QPalette::WindowText, QColor(0x55, 0x55, 0x55));
    pal.setColor(QPalette::Disabled, QPalette::Text, QColor(0x55, 0x55, 0x55));
    pal.setColor(QPalette::Disabled, QPalette::ButtonText, QColor(0x50, 0x50, 0x50));
    app.setPalette(pal);

    QFont font(QStringLiteral("Noto Sans"));
    font.setPointSizeF(9.0);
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
    parser.setApplicationDescription(QStringLiteral("Cutting Floor — a fast, minimalist darkroom for JPEG photos from old digital cameras."));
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
