// SPDX-License-Identifier: GPL-3.0-or-later
#include "mainwindow.h"

#include "engine/histogramdata.h"
#include "engine/imagepipeline.h"
#include "ui/filmstrip.h"
#include "ui/histogramwidget.h"
#include "ui/paramslider.h"

#include <QAbstractButton>
#include <QAbstractFileIconProvider>
#include <QAbstractSpinBox>
#include <QApplication>
#include <QCloseEvent>
#include <QCollator>
#include <QComboBox>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemModel>
#include <QFontMetrics>
#include <QFrame>
#include <QHBoxLayout>
#include <QImageReader>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPainter>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollArea>
#include <QSettings>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QSplitter>
#include <QStandardPaths>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <QTreeView>
#include <QVBoxLayout>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <cmath>

namespace {

constexpr int kUndoLimit = 60;

QString signedInt(int v)
{
    return v > 0 ? QStringLiteral("+") + QString::number(v) : QString::number(v);
}

QString formatDeg(int tenths)
{
    return QString::number(tenths / 10.0, 'f', 1) + QStringLiteral("°");
}

QString formatBytes(qint64 bytes)
{
    if (bytes >= 1024 * 1024)
        return QString::number(bytes / (1024.0 * 1024.0), 'f', 1) + QStringLiteral(" MB");
    if (bytes >= 1024)
        return QString::number(bytes / 1024.0, 'f', 0) + QStringLiteral(" KB");
    return QString::number(bytes) + QStringLiteral(" B");
}

QLabel* makeSectionLabel(const QString& text, QWidget* parent = nullptr)
{
    auto* l = new QLabel(text, parent);
    l->setObjectName(QStringLiteral("sectionTitle"));
    return l;
}

QPushButton* makeMiniButton(const QString& text, const QString& tip, bool checkable = false)
{
    auto* b = new QPushButton(text);
    b->setObjectName(QStringLiteral("miniButton"));
    b->setToolTip(tip);
    b->setCheckable(checkable);
    b->setFixedHeight(22);
    b->setCursor(Qt::PointingHandCursor);
    return b;
}

// A single-line label that elides its text to the available width.
class ElidedLabel : public QLabel {
public:
    ElidedLabel(Qt::TextElideMode mode, QWidget* parent = nullptr)
        : QLabel(parent), m_mode(mode)
    {
        setTextFormat(Qt::PlainText);
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.setPen(palette().color(QPalette::WindowText));
        p.setFont(font());
        const QRect r = contentsRect();
        const QString shown = fontMetrics().elidedText(text(), m_mode, r.width());
        p.drawText(r, int(alignment()) | Qt::AlignVCenter, shown);
    }

private:
    Qt::TextElideMode m_mode;
};

// Monochrome folder glyphs for the folder tree (avoids colourful Breeze icons).
class MonoIconProvider : public QAbstractFileIconProvider {
public:
    QIcon icon(IconType type) const override
    {
        switch (type) {
        case Folder:
        case Desktop:
        case Drive:
        case Computer:
            return QIcon(QStringLiteral(":/icons/folder.svg"));
        default:
            return QIcon();
        }
    }
    QIcon icon(const QFileInfo& info) const override
    {
        if (info.isDir())
            return QIcon(QStringLiteral(":/icons/folder.svg"));
        return QIcon();
    }
};

inline bool isTextInput(QWidget* w)
{
    return qobject_cast<QLineEdit*>(w) || qobject_cast<QAbstractSpinBox*>(w);
}

} // namespace

// ===========================================================================
// Construction
// ===========================================================================

MainWindow::MainWindow(QWidget* parent)
    : QMainWindow(parent)
{
    setWindowTitle(QStringLiteral("Cutting Floor"));
    setWindowIcon(QIcon(QStringLiteral(":/icons/cutting-floor.svg")));
    setMinimumSize(1120, 700);
    resize(1760, 990);

    m_ioPool = new QThreadPool(this);
    m_ioPool->setMaxThreadCount(std::max(2, QThread::idealThreadCount() - 2));
    m_exportPool = new QThreadPool(this);
    m_exportPool->setMaxThreadCount(1);

    m_undoTimer = new QTimer(this);
    m_undoTimer->setSingleShot(true);
    m_undoTimer->setInterval(380);
    m_gridTimer = new QTimer(this);
    m_gridTimer->setSingleShot(true);
    m_gridTimer->setInterval(420);
    m_toastTimer = new QTimer(this);
    m_toastTimer->setSingleShot(true);

    m_exportWatcher = new QFutureWatcher<cf::SaveResult>(this);

    buildUi();
    connectSignals();
    qApp->installEventFilter(this);
    loadSettings();

    clearFrame(QStringLiteral("Open a folder to begin"));

    // Give the splitters sensible initial proportions once the layout exists.
    QTimer::singleShot(0, this, [this]() {
        if (m_mainSplitter && m_mainSplitter->width() > 0) {
            const int total = m_mainSplitter->width();
            m_mainSplitter->setSizes({348, std::max(400, total - 348)});
        }
        if (m_leftSplitter && m_leftSplitter->height() > 0) {
            const int total = m_leftSplitter->height();
            const int folder = std::clamp(176, 120, std::max(120, total - 220));
            m_leftSplitter->setSizes({total - folder, folder});
        }
    });
}

MainWindow::~MainWindow()
{
    qApp->removeEventFilter(this);
    if (m_undoTimer)
        m_undoTimer->stop();
    if (m_gridTimer)
        m_gridTimer->stop();
    if (m_toastTimer)
        m_toastTimer->stop();
    // Workers touch m_frameCache / m_inflightPreloads, so drain before members die.
    if (m_ioPool)
        m_ioPool->waitForDone();
    if (m_exportPool)
        m_exportPool->waitForDone();
}

void MainWindow::loadSettings()
{
    QSettings s;
    bool ok = false;
    int q = s.value(QStringLiteral("jpegQuality"), 92).toInt(&ok);
    if (!ok)
        q = 92;
    q = std::clamp(q, 70, 100);
    const QSignalBlocker blocker(m_qualitySpin);
    m_qualitySpin->setValue(q);
}

void MainWindow::saveQualitySetting()
{
    QSettings s;
    s.setValue(QStringLiteral("jpegQuality"), m_qualitySpin->value());
}

void MainWindow::closeEvent(QCloseEvent* event)
{
    event->accept();
}

// ===========================================================================
// UI construction
// ===========================================================================

void MainWindow::buildUi()
{
    auto* central = new QWidget(this);
    central->setObjectName(QStringLiteral("root"));
    auto* outer = new QHBoxLayout(central);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);

    m_mainSplitter = new QSplitter(Qt::Horizontal, central);
    m_mainSplitter->setObjectName(QStringLiteral("mainSplitter"));
    m_mainSplitter->setHandleWidth(1);
    m_mainSplitter->setChildrenCollapsible(false);

    m_leftPanel = buildLeftPanel();
    m_leftPanel->setMinimumWidth(326);
    m_leftPanel->setMaximumWidth(430);
    m_mainSplitter->addWidget(m_leftPanel);
    m_mainSplitter->addWidget(buildRightPanel());
    m_mainSplitter->setStretchFactor(0, 0);
    m_mainSplitter->setStretchFactor(1, 1);
    outer->addWidget(m_mainSplitter);
    setCentralWidget(central);
}

QWidget* MainWindow::buildInfoBar()
{
    m_infoBar = new QWidget;
    m_infoBar->setObjectName(QStringLiteral("infoBar"));
    m_infoBar->setFixedHeight(36);
    auto* l = new QHBoxLayout(m_infoBar);
    l->setContentsMargins(16, 0, 10, 0);
    l->setSpacing(8);

    auto* title = new ElidedLabel(Qt::ElideRight, m_infoBar);
    title->setObjectName(QStringLiteral("infoTitle"));
    title->setMinimumWidth(80);
    title->setMaximumWidth(300);
    title->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
    title->setText(QStringLiteral("Cutting Floor"));
    m_infoTitle = title;

    auto* details = new ElidedLabel(Qt::ElideRight, m_infoBar);
    details->setObjectName(QStringLiteral("infoDetails"));
    details->setMinimumWidth(60);
    details->setText(QString());
    m_infoDetails = details;

    m_beforeBadge = new QLabel(QStringLiteral("BEFORE"), m_infoBar);
    m_beforeBadge->setObjectName(QStringLiteral("badge"));
    m_beforeBadge->setAlignment(Qt::AlignCenter);
    m_beforeBadge->setFixedHeight(20);
    m_beforeBadge->setMinimumWidth(58);
    m_beforeBadge->hide();

    m_fitBtn = new QPushButton(QStringLiteral("Fit"), m_infoBar);
    m_fitBtn->setObjectName(QStringLiteral("ghostButton"));
    m_fitBtn->setFixedHeight(24);
    m_fitBtn->setCursor(Qt::PointingHandCursor);
    m_fitBtn->setToolTip(QStringLiteral("Fit to window (Z toggles Fit / 100%)"));

    m_actualBtn = new QPushButton(QStringLiteral("1:1"), m_infoBar);
    m_actualBtn->setObjectName(QStringLiteral("ghostButton"));
    m_actualBtn->setFixedHeight(24);
    m_actualBtn->setCursor(Qt::PointingHandCursor);
    m_actualBtn->setToolTip(QStringLiteral("Actual pixels · 100% (Z)"));

    m_zoomLabel = new QLabel(QStringLiteral("FIT · 100%"), m_infoBar);
    m_zoomLabel->setObjectName(QStringLiteral("valueLabel"));
    m_zoomLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    m_zoomLabel->setFixedWidth(86);

    l->addWidget(m_infoTitle, 0);
    l->addWidget(m_infoDetails, 1);
    l->addWidget(m_beforeBadge, 0);
    l->addSpacing(4);
    l->addWidget(m_fitBtn, 0);
    l->addWidget(m_actualBtn, 0);
    l->addWidget(m_zoomLabel, 0);
    return m_infoBar;
}

QWidget* MainWindow::buildRightPanel()
{
    auto* right = new QWidget;
    right->setObjectName(QStringLiteral("rightPanel"));
    right->setMinimumWidth(480);
    auto* l = new QVBoxLayout(right);
    l->setContentsMargins(0, 0, 0, 0);
    l->setSpacing(0);
    l->addWidget(buildInfoBar(), 0);
    m_canvas = new ImageCanvas(right);
    m_canvas->setToolTip(QStringLiteral("Wheel: zoom to cursor · Drag: pan · Double-click: Fit / 100%\nHold Space or press \\: before / after"));
    l->addWidget(m_canvas, 1);
    m_filmstrip = new FilmstripWidget(right);
    l->addWidget(m_filmstrip, 0);
    return right;
}

QWidget* MainWindow::buildLeftPanel()
{
    auto* panel = new QWidget;
    panel->setObjectName(QStringLiteral("leftPanel"));
    auto* root = new QVBoxLayout(panel);
    root->setContentsMargins(14, 10, 14, 10);
    root->setSpacing(8);

    // ---- brand header ----
    auto* header = new QHBoxLayout;
    header->setSpacing(8);
    auto* iconLabel = new QLabel(panel);
    iconLabel->setFixedSize(22, 22);
    iconLabel->setPixmap(QIcon(QStringLiteral(":/icons/cutting-floor.svg")).pixmap(22, 22));
    auto* appTitle = new QLabel(QStringLiteral("CUTTING FLOOR"), panel);
    appTitle->setObjectName(QStringLiteral("appTitle"));
    auto* versionLabel = new QLabel(QStringLiteral("1.0"), panel);
    versionLabel->setObjectName(QStringLiteral("dimLabel"));
    header->addWidget(iconLabel, 0);
    header->addWidget(appTitle, 0);
    header->addStretch(1);
    header->addWidget(versionLabel, 0);
    root->addLayout(header, 0);

    // ---- live histogram ----
    auto* histBlock = new QWidget(panel);
    auto* histLayout = new QVBoxLayout(histBlock);
    histLayout->setContentsMargins(0, 0, 0, 0);
    histLayout->setSpacing(4);
    auto* histHead = new QHBoxLayout;
    histHead->setSpacing(6);
    auto* histTitle = makeSectionLabel(QStringLiteral("HISTOGRAM"));
    m_clipLabel = new QLabel(QStringLiteral("SHADOWS 0.0%  ·  HIGHLIGHTS 0.0%"), histBlock);
    m_clipLabel->setObjectName(QStringLiteral("clipLabel"));
    m_clipLabel->setTextFormat(Qt::RichText);
    m_clipLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    histHead->addWidget(histTitle, 0);
    histHead->addStretch(1);
    histHead->addWidget(m_clipLabel, 0);
    histLayout->addLayout(histHead);
    m_histogram = new HistogramWidget(histBlock);
    m_histogram->setFixedHeight(74);
    histLayout->addWidget(m_histogram);
    root->addWidget(histBlock, 0);

    // ---- vertical splitter: controls (top) + folder tree (bottom) ----
    m_leftSplitter = new QSplitter(Qt::Vertical, panel);
    m_leftSplitter->setObjectName(QStringLiteral("leftSplitter"));
    m_leftSplitter->setHandleWidth(1);
    m_leftSplitter->setChildrenCollapsible(false);

    m_controlsScroll = new QScrollArea(m_leftSplitter);
    m_controlsScroll->setObjectName(QStringLiteral("controlsScroll"));
    m_controlsScroll->setWidgetResizable(true);
    m_controlsScroll->setFrameShape(QFrame::NoFrame);
    m_controlsScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_controlsScroll->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    m_controlsScroll->setMinimumHeight(170);

    auto* content = new QWidget;
    content->setObjectName(QStringLiteral("controlsContent"));
    auto* cl = new QVBoxLayout(content);
    cl->setContentsMargins(0, 0, 3, 0);
    cl->setSpacing(4);

    const auto fmtSigned = [](int v) { return signedInt(v); };
    const auto fmtPlain = [](int v) { return QString::number(v); };
    const auto fmtDeg = [](int v) { return formatDeg(v); };

    // LIGHT
    cl->addWidget(makeSectionLabel(QStringLiteral("LIGHT")));
    m_brightness = new ParamSlider(QStringLiteral("Brightness"), -100, 100, 0, content);
    m_brightness->setFixedHeight(24);
    m_brightness->setToolTip(QStringLiteral("Exposure / brightness (double-click to reset)"));
    cl->addWidget(m_brightness);
    m_contrast = new ParamSlider(QStringLiteral("Contrast"), -100, 100, 0, content);
    m_contrast->setFixedHeight(24);
    m_contrast->setToolTip(QStringLiteral("Smooth S-curve contrast (double-click to reset)"));
    cl->addWidget(m_contrast);
    bindSlider(m_brightness, [](cf::EditParams& p, int v) { p.brightness = v; }, false, fmtSigned);
    bindSlider(m_contrast, [](cf::EditParams& p, int v) { p.contrast = v; }, false, fmtSigned);

    cl->addSpacing(2);

    // LEVELS
    auto* levelsHead = new QHBoxLayout;
    levelsHead->setSpacing(4);
    levelsHead->addWidget(makeSectionLabel(QStringLiteral("LEVELS")));
    levelsHead->addStretch(1);
    m_autoLevelsBtn = makeMiniButton(QStringLiteral("Auto"), QStringLiteral("Auto levels — 0.5% / 99.5% luma percentiles (A)"));
    m_pickBlackBtn = makeMiniButton(QStringLiteral("Pick B"), QStringLiteral("Pick black point from the photo"), true);
    m_pickWhiteBtn = makeMiniButton(QStringLiteral("Pick W"), QStringLiteral("Pick white point from the photo"), true);
    levelsHead->addWidget(m_autoLevelsBtn);
    levelsHead->addWidget(m_pickBlackBtn);
    levelsHead->addWidget(m_pickWhiteBtn);
    cl->addLayout(levelsHead);
    m_blackPoint = new ParamSlider(QStringLiteral("Black point"), 0, 100, 0, content);
    m_blackPoint->setFixedHeight(24);
    cl->addWidget(m_blackPoint);
    m_whitePoint = new ParamSlider(QStringLiteral("White point"), 0, 100, 100, content);
    m_whitePoint->setFixedHeight(24);
    cl->addWidget(m_whitePoint);
    bindSlider(m_blackPoint, [](cf::EditParams& p, int v) { p.blackPoint = v; }, false, fmtPlain);
    bindSlider(m_whitePoint, [](cf::EditParams& p, int v) { p.whitePoint = v; }, false, fmtPlain);

    cl->addSpacing(2);

    // WHITE BALANCE
    auto* wbHead = new QHBoxLayout;
    wbHead->setSpacing(4);
    wbHead->addWidget(makeSectionLabel(QStringLiteral("WHITE BALANCE")));
    wbHead->addStretch(1);
    m_autoWbBtn = makeMiniButton(QStringLiteral("Auto WB"), QStringLiteral("Grey-world auto white balance"));
    m_pickWbBtn = makeMiniButton(QStringLiteral("Pick grey"), QStringLiteral("Pick a neutral grey area on the photo"), true);
    wbHead->addWidget(m_autoWbBtn);
    wbHead->addWidget(m_pickWbBtn);
    cl->addLayout(wbHead);
    m_temp = new ParamSlider(QStringLiteral("Temp"), -100, 100, 0, content);
    m_temp->setFixedHeight(24);
    m_temp->setToolTip(QStringLiteral("Temperature: blue (cool) ↔ yellow (warm)"));
    cl->addWidget(m_temp);
    m_tint = new ParamSlider(QStringLiteral("Tint"), -100, 100, 0, content);
    m_tint->setFixedHeight(24);
    m_tint->setToolTip(QStringLiteral("Tint: green ↔ magenta"));
    cl->addWidget(m_tint);
    bindSlider(m_temp, [](cf::EditParams& p, int v) { p.temp = v; }, false, fmtSigned);
    bindSlider(m_tint, [](cf::EditParams& p, int v) { p.tint = v; }, false, fmtSigned);

    cl->addSpacing(2);

    // CROP
    auto* cropHead = new QHBoxLayout;
    cropHead->setSpacing(6);
    cropHead->addWidget(makeSectionLabel(QStringLiteral("CROP")));
    m_cropRatioCombo = new QComboBox(content);
    m_cropRatioCombo->addItems({QStringLiteral("Free"), QStringLiteral("Original"), QStringLiteral("4:3"),
                                QStringLiteral("3:2"), QStringLiteral("16:9"), QStringLiteral("1:1"),
                                QStringLiteral("4:5")});
    m_cropRatioCombo->setFixedHeight(24);
    m_cropRatioCombo->setMinimumWidth(96);
    m_cropRatioCombo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_cropRatioCombo->setToolTip(QStringLiteral("Crop aspect ratio"));
    cropHead->addWidget(m_cropRatioCombo, 0);
    cropHead->addStretch(1);
    m_cropBtn = new QPushButton(QStringLiteral("Crop"), content);
    m_cropBtn->setCheckable(true);
    m_cropBtn->setFixedSize(66, 25);
    m_cropBtn->setCursor(Qt::PointingHandCursor);
    m_cropBtn->setToolTip(QStringLiteral("Crop on the photo · C enters, C / Enter applies, Esc cancels"));
    cropHead->addWidget(m_cropBtn, 0);
    cl->addLayout(cropHead);

    auto* cropBtns = new QHBoxLayout;
    cropBtns->setSpacing(6);
    m_cropApplyBtn = new QPushButton(QStringLiteral("Apply"), content);
    m_cropApplyBtn->setFixedHeight(25);
    m_cropApplyBtn->setToolTip(QStringLiteral("Apply crop (Enter or double-click inside crop frame)"));
    m_cropCancelBtn = new QPushButton(QStringLiteral("Cancel"), content);
    m_cropCancelBtn->setFixedHeight(25);
    m_cropCancelBtn->setToolTip(QStringLiteral("Discard the crop frame (Esc)"));
    m_cropResetBtn = new QPushButton(QStringLiteral("Reset"), content);
    m_cropResetBtn->setFixedHeight(25);
    m_cropResetBtn->setToolTip(QStringLiteral("Reset crop to the whole frame"));
    cropBtns->addWidget(m_cropApplyBtn);
    cropBtns->addWidget(m_cropCancelBtn);
    cropBtns->addWidget(m_cropResetBtn);
    cl->addLayout(cropBtns);

    cl->addSpacing(2);

    // ROTATE / STRAIGHTEN
    cl->addWidget(makeSectionLabel(QStringLiteral("ROTATE & STRAIGHTEN")));
    auto* rotRow = new QHBoxLayout;
    rotRow->setSpacing(6);
    m_rotLeftBtn = new QPushButton(QStringLiteral("-90°"), content);
    m_rotLeftBtn->setFixedSize(48, 25);
    m_rotLeftBtn->setToolTip(QStringLiteral("Rotate 90° counter-clockwise (Shift+R)"));
    m_rotRightBtn = new QPushButton(QStringLiteral("+90°"), content);
    m_rotRightBtn->setFixedSize(48, 25);
    m_rotRightBtn->setToolTip(QStringLiteral("Rotate 90° clockwise (R)"));
    m_straighten = new ParamSlider(QString(), -450, 450, 0, content);
    m_straighten->setLabelWidth(0);
    m_straighten->setFixedHeight(25);
    m_straighten->setToolTip(QStringLiteral("Straighten −45°…+45° · grid appears while adjusting · double-click to reset"));
    rotRow->addWidget(m_rotLeftBtn, 0);
    rotRow->addWidget(m_rotRightBtn, 0);
    rotRow->addWidget(m_straighten, 1);
    cl->addLayout(rotRow);
    bindSlider(m_straighten, [](cf::EditParams& p, int v) { p.straighten = v / 10.0; }, true, fmtDeg, true);

    cl->addSpacing(2);

    // BW · DAIDO MORIYAMA
    m_bwToggleBtn = new QPushButton(QStringLiteral("BW  ·  DAIDO MORIYAMA"), content);
    m_bwToggleBtn->setObjectName(QStringLiteral("bwToggleButton"));
    m_bwToggleBtn->setCheckable(true);
    m_bwToggleBtn->setFixedHeight(34);
    m_bwToggleBtn->setCursor(Qt::PointingHandCursor);
    m_bwToggleBtn->setToolTip(QStringLiteral("Daido Moriyama black & white — high contrast, crushed blacks, hard whites, film grain (B)"));
    cl->addWidget(m_bwToggleBtn);

    m_bwPanel = new QWidget(content);
    m_bwPanel->setObjectName(QStringLiteral("bwPanel"));
    auto* bl = new QVBoxLayout(m_bwPanel);
    bl->setContentsMargins(0, 0, 0, 0);
    bl->setSpacing(4);
    m_bwPunch = new ParamSlider(QStringLiteral("Punch"), 0, 100, 70, m_bwPanel);
    m_bwPunch->setFixedHeight(24);
    m_bwPunch->setToolTip(QStringLiteral("Hard S-curve intensity"));
    bl->addWidget(m_bwPunch);
    m_bwCrush = new ParamSlider(QStringLiteral("Crush"), 0, 100, 55, m_bwPanel);
    m_bwCrush->setFixedHeight(24);
    m_bwCrush->setToolTip(QStringLiteral("Crushed blacks and hard whites"));
    bl->addWidget(m_bwCrush);
    m_bwGrain = new ParamSlider(QStringLiteral("Grain"), 0, 100, 28, m_bwPanel);
    m_bwGrain->setFixedHeight(24);
    m_bwGrain->setToolTip(QStringLiteral("Monochrome film grain strength"));
    bl->addWidget(m_bwGrain);
    m_bwGrainSize = new ParamSlider(QStringLiteral("Grain size"), 0, 100, 35, m_bwPanel);
    m_bwGrainSize->setFixedHeight(24);
    m_bwGrainSize->setToolTip(QStringLiteral("Film grain cell size"));
    bl->addWidget(m_bwGrainSize);

    auto* filterRow = new QHBoxLayout;
    filterRow->setSpacing(6);
    auto* filterLabel = new QLabel(QStringLiteral("Filter"), m_bwPanel);
    filterLabel->setObjectName(QStringLiteral("sliderLabel"));
    filterLabel->setFixedWidth(86);
    filterLabel->setStyleSheet(QStringLiteral("color:#B0B0B0; background:transparent;"));
    m_filterCombo = new QComboBox(m_bwPanel);
    m_filterCombo->addItems({QStringLiteral("Neutral"), QStringLiteral("Orange"), QStringLiteral("Red")});
    m_filterCombo->setFixedHeight(24);
    m_filterCombo->setToolTip(QStringLiteral("Colour filter mix before monochrome conversion"));
    filterRow->addWidget(filterLabel, 0);
    filterRow->addWidget(m_filterCombo, 1);
    bl->addLayout(filterRow);

    auto* presetRow = new QHBoxLayout;
    presetRow->setSpacing(6);
    presetRow->addStretch(1);
    m_bwResetBtn = new QPushButton(QStringLiteral("Reset Moriyama preset"), m_bwPanel);
    m_bwResetBtn->setObjectName(QStringLiteral("ghostButton"));
    m_bwResetBtn->setFixedHeight(22);
    m_bwResetBtn->setCursor(Qt::PointingHandCursor);
    m_bwResetBtn->setToolTip(QStringLiteral("Restore the default Daido Moriyama settings"));
    presetRow->addWidget(m_bwResetBtn, 0);
    bl->addLayout(presetRow);
    m_bwPanel->setVisible(false);
    cl->addWidget(m_bwPanel);

    bindSlider(m_bwPunch, [](cf::EditParams& p, int v) { p.bwPunch = v; }, false, fmtPlain);
    bindSlider(m_bwCrush, [](cf::EditParams& p, int v) { p.bwCrush = v; }, false, fmtPlain);
    bindSlider(m_bwGrain, [](cf::EditParams& p, int v) { p.bwGrain = v; }, false, fmtPlain);
    bindSlider(m_bwGrainSize, [](cf::EditParams& p, int v) { p.bwGrainSize = v; }, false, fmtPlain);

    cl->addStretch(1);
    m_controlsScroll->setWidget(content);

    // ---- folder tree ----
    auto* folderPanel = new QWidget(m_leftSplitter);
    folderPanel->setObjectName(QStringLiteral("folderPanel"));
    folderPanel->setMinimumHeight(118);
    auto* fl = new QVBoxLayout(folderPanel);
    fl->setContentsMargins(0, 2, 0, 0);
    fl->setSpacing(4);
    auto* folderHead = new QHBoxLayout;
    folderHead->addWidget(makeSectionLabel(QStringLiteral("FOLDERS")));
    folderHead->addStretch(1);
    auto* folderHint = new QLabel(QStringLiteral("click to open"), folderPanel);
    folderHint->setObjectName(QStringLiteral("dimLabel"));
    folderHead->addWidget(folderHint);
    fl->addLayout(folderHead);

    m_fsModel = new QFileSystemModel(this);
    m_fsModel->setFilter(QDir::AllDirs | QDir::NoDotAndDotDot);
    m_fsModel->setReadOnly(true);
    m_fsModel->setIconProvider(new MonoIconProvider);
    const QString home = QDir::homePath();
    m_fsModel->setRootPath(home);

    m_folderTree = new QTreeView(folderPanel);
    m_folderTree->setObjectName(QStringLiteral("folderTree"));
    m_folderTree->setModel(m_fsModel);
    m_folderTree->setRootIndex(m_fsModel->index(home));
    m_folderTree->setHeaderHidden(true);
    m_folderTree->setColumnHidden(1, true);
    m_folderTree->setColumnHidden(2, true);
    m_folderTree->setColumnHidden(3, true);
    m_folderTree->setIndentation(14);
    m_folderTree->setUniformRowHeights(true);
    m_folderTree->setAnimated(false);
    m_folderTree->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_folderTree->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_folderTree->setSelectionMode(QAbstractItemView::SingleSelection);
    m_folderTree->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_folderTree->setIconSize(QSize(14, 14));
    m_folderTree->setFrameShape(QFrame::NoFrame);
    m_folderTree->setToolTip(QStringLiteral("Single-click a folder to open it"));
    m_folderTree->setMinimumHeight(88);
    fl->addWidget(m_folderTree, 1);

    m_leftSplitter->addWidget(m_controlsScroll);
    m_leftSplitter->addWidget(folderPanel);
    m_leftSplitter->setStretchFactor(0, 1);
    m_leftSplitter->setStretchFactor(1, 0);
    root->addWidget(m_leftSplitter, 1);

    // ---- pinned save footer ----
    auto* footer = new QWidget(panel);
    footer->setObjectName(QStringLiteral("saveFooter"));
    auto* ft = new QVBoxLayout(footer);
    ft->setContentsMargins(0, 8, 0, 0);
    ft->setSpacing(6);

    auto* qualityRow = new QHBoxLayout;
    qualityRow->setSpacing(6);
    qualityRow->addWidget(makeSectionLabel(QStringLiteral("JPEG QUALITY")), 0);
    qualityRow->addStretch(1);
    m_resetAllBtn = new QPushButton(QStringLiteral("Reset All"), footer);
    m_resetAllBtn->setObjectName(QStringLiteral("ghostButton"));
    m_resetAllBtn->setFixedHeight(22);
    m_resetAllBtn->setCursor(Qt::PointingHandCursor);
    m_resetAllBtn->setToolTip(QStringLiteral("Reset all edits on this photo (Ctrl+Z brings them back)"));
    qualityRow->addWidget(m_resetAllBtn, 0);
    m_qualitySpin = new QSpinBox(footer);
    m_qualitySpin->setRange(70, 100);
    m_qualitySpin->setValue(92);
    m_qualitySpin->setButtonSymbols(QAbstractSpinBox::NoButtons);
    m_qualitySpin->setAlignment(Qt::AlignCenter);
    m_qualitySpin->setFixedSize(44, 24);
    m_qualitySpin->setToolTip(QStringLiteral("JPEG export quality (default 92)"));
    qualityRow->addWidget(m_qualitySpin, 0);
    ft->addLayout(qualityRow);

    auto* saveRow = new QHBoxLayout;
    saveRow->setSpacing(6);
    m_saveCopyBtn = new QPushButton(QStringLiteral("Save Copy"), footer);
    m_saveCopyBtn->setObjectName(QStringLiteral("primaryButton"));
    m_saveCopyBtn->setFixedHeight(30);
    m_saveCopyBtn->setCursor(Qt::PointingHandCursor);
    m_saveCopyBtn->setToolTip(QStringLiteral("Export full resolution as <name>_edited.jpg (Ctrl+S)"));
    m_overwriteBtn = new QPushButton(QStringLiteral("Overwrite"), footer);
    m_overwriteBtn->setFixedHeight(30);
    m_overwriteBtn->setFixedWidth(86);
    m_overwriteBtn->setCursor(Qt::PointingHandCursor);
    m_overwriteBtn->setToolTip(QStringLiteral("Replace the original JPEG — asks for confirmation (Ctrl+Shift+S)"));
    saveRow->addWidget(m_saveCopyBtn, 1);
    saveRow->addWidget(m_overwriteBtn, 0);
    ft->addLayout(saveRow);

    m_exportProgress = new QProgressBar(footer);
    m_exportProgress->setRange(0, 0);
    m_exportProgress->setTextVisible(false);
    m_exportProgress->setFixedHeight(2);
    m_exportProgress->hide();
    ft->addWidget(m_exportProgress);

    auto* toast = new ElidedLabel(Qt::ElideRight, footer);
    toast->setObjectName(QStringLiteral("footerToast"));
    toast->setFixedHeight(16);
    toast->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    m_toastLabel = toast;
    ft->addWidget(m_toastLabel);

    root->addWidget(footer, 0);
    return panel;
}

// ===========================================================================
// Signals and sliders
// ===========================================================================

void MainWindow::bindSlider(ParamSlider* slider, const std::function<void(cf::EditParams&, int)>& setter,
                            bool geometry, const std::function<QString(int)>& formatter, bool isStraighten)
{
    m_sliderFormatters.insert(slider, formatter);
    connect(slider, &ParamSlider::valueChanged, this, [this, slider, setter, geometry, formatter, isStraighten](int v) {
        if (m_syncingUi)
            return;
        if (!m_frame.ok)
            return;
        if (isStraighten && m_cropMode)
            return;
        setter(m_params, v);
        slider->setDisplayText(formatter(v));
        if (isStraighten) {
            scheduleUndoCommit();
            if (!m_cropMode) {
                m_canvas->setGridVisible(true);
                if (!m_straightenDragging)
                    m_gridTimer->start();
            }
            rebuildImage(true);
        } else {
            scheduleUndoCommit();
            rebuildImage(geometry);
            if (geometry)
                updateInfoBar();
        }
        updateActionStates();
    });
    connect(slider, &ParamSlider::resetRequested, this, [this, slider, setter, geometry, formatter, isStraighten]() {
        if (m_syncingUi || !m_frame.ok)
            return;
        if (isStraighten && m_cropMode)
            return;
        const int def = slider->defaultValue();
        if (slider->value() == def)
            return;
        pushDiscreteUndo();
        m_syncingUi = true;
        slider->setValue(def);
        m_syncingUi = false;
        setter(m_params, def);
        slider->setDisplayText(formatter(def));
        m_lastCommittedParams = m_params;
        if (isStraighten) {
            if (!m_cropMode) {
                m_canvas->setGridVisible(true);
                m_gridTimer->start();
            }
        }
        rebuildImage(geometry);
        if (geometry)
            updateInfoBar();
        updateActionStates();
    });
    connect(slider, &ParamSlider::sliderReleased, this, [this]() { commitPendingUndo(); });
    if (isStraighten) {
        connect(slider, &ParamSlider::sliderPressed, this, [this]() {
            m_straightenDragging = true;
            m_gridTimer->stop();
            if (m_frame.ok && !m_cropMode)
                m_canvas->setGridVisible(true);
        });
        connect(slider, &ParamSlider::sliderReleased, this, [this]() {
            m_straightenDragging = false;
            if (m_frame.ok && !m_cropMode)
                m_gridTimer->start();
        });
    }
}

void MainWindow::connectSignals()
{
    connect(m_undoTimer, &QTimer::timeout, this, &MainWindow::commitPendingUndo);
    connect(m_gridTimer, &QTimer::timeout, this, [this]() {
        if (!m_straightenDragging && !m_cropMode)
            m_canvas->setGridVisible(false);
    });
    connect(m_toastTimer, &QTimer::timeout, this, [this]() { m_toastLabel->clear(); });

    connect(m_exportWatcher, &QFutureWatcher<cf::SaveResult>::finished, this, &MainWindow::onExportFinished);

    connect(m_canvas, &ImageCanvas::zoomChanged, this, &MainWindow::updateZoomLabel);
    connect(m_canvas, &ImageCanvas::colorPicked, this, &MainWindow::onColorPicked);
    connect(m_canvas, &ImageCanvas::cropCommittedByDoubleClick, this, [this]() {
        if (m_cropMode)
            exitCropMode(true);
    });

    connect(m_filmstrip, &FilmstripWidget::rowActivated, this, [this](int row) {
        if (row >= 0 && row < m_files.size() && row != m_currentIndex)
            showFrame(row);
    });

    connect(m_folderTree, &QTreeView::clicked, this, [this](const QModelIndex& idx) {
        if (!idx.isValid() || !m_fsModel)
            return;
        const QString folder = m_fsModel->filePath(idx);
        if (QFileInfo(folder).isDir())
            openFolder(folder);
    });
    connect(m_folderTree, &QTreeView::activated, this, [this](const QModelIndex& idx) {
        if (!idx.isValid() || !m_fsModel)
            return;
        const QString folder = m_fsModel->filePath(idx);
        if (QFileInfo(folder).isDir())
            openFolder(folder);
    });

    // info bar
    connect(m_fitBtn, &QPushButton::clicked, this, [this]() {
        if (!m_cropMode)
            m_canvas->setFitMode();
    });
    connect(m_actualBtn, &QPushButton::clicked, this, [this]() {
        if (!m_cropMode)
            m_canvas->setActualSize();
    });

    // levels / WB
    connect(m_autoLevelsBtn, &QPushButton::clicked, this, &MainWindow::autoLevels);
    connect(m_autoWbBtn, &QPushButton::clicked, this, &MainWindow::autoWhiteBalance);
    connect(m_pickBlackBtn, &QPushButton::clicked, this, [this]() { togglePick(ImageCanvas::PickMode::BlackPoint); });
    connect(m_pickWhiteBtn, &QPushButton::clicked, this, [this]() { togglePick(ImageCanvas::PickMode::WhitePoint); });
    connect(m_pickWbBtn, &QPushButton::clicked, this, [this]() { togglePick(ImageCanvas::PickMode::WhiteBalance); });

    // crop
    connect(m_cropBtn, &QPushButton::clicked, this, &MainWindow::onCropButtonClicked);
    connect(m_cropApplyBtn, &QPushButton::clicked, this, [this]() { exitCropMode(true); });
    connect(m_cropCancelBtn, &QPushButton::clicked, this, [this]() { exitCropMode(false); });
    connect(m_cropResetBtn, &QPushButton::clicked, this, &MainWindow::onCropResetClicked);
    connect(m_cropRatioCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &MainWindow::onCropRatioChanged);

    // rotate
    connect(m_rotLeftBtn, &QPushButton::clicked, this, [this]() { rotateQuarter(-1); });
    connect(m_rotRightBtn, &QPushButton::clicked, this, [this]() { rotateQuarter(+1); });

    // BW
    connect(m_bwToggleBtn, &QPushButton::clicked, this, &MainWindow::onBwToggled);
    connect(m_bwResetBtn, &QPushButton::clicked, this, &MainWindow::resetMoriyamaPreset);
    connect(m_filterCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int idx) {
        if (m_syncingUi || !m_frame.ok)
            return;
        if (m_params.bwFilter == idx)
            return;
        pushDiscreteUndo();
        m_params.bwFilter = idx;
        m_lastCommittedParams = m_params;
        rebuildImage(false);
        updateActionStates();
    });

    // save footer
    connect(m_qualitySpin, QOverload<int>::of(&QSpinBox::valueChanged), this, [this](int) { saveQualitySetting(); });
    connect(m_saveCopyBtn, &QPushButton::clicked, this, &MainWindow::saveCopy);
    connect(m_overwriteBtn, &QPushButton::clicked, this, &MainWindow::requestOverwrite);
    connect(m_resetAllBtn, &QPushButton::clicked, this, &MainWindow::resetAll);
}

// ===========================================================================
// Folder scanning and frame selection
// ===========================================================================

void MainWindow::openStartup(const QString& pathArg)
{
    QSettings s;
    const QString last = s.value(QStringLiteral("lastFolder")).toString();
    if (!pathArg.trimmed().isEmpty()) {
        openPath(pathArg.trimmed());
        return;
    }
    if (!last.isEmpty() && QFileInfo(last).isDir()) {
        openFolder(last);
        return;
    }
    const QString pics = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
    if (!pics.isEmpty() && QFileInfo(pics).isDir()) {
        openFolder(pics);
        return;
    }
    openFolder(QDir::homePath());
}

void MainWindow::openPath(const QString& path)
{
    const QFileInfo fi(path);
    if (fi.exists() && fi.isDir()) {
        openFolder(fi.absoluteFilePath());
        return;
    }
    if (fi.exists() && fi.isFile()) {
        const QString suffix = fi.suffix().toLower();
        if (cf::ImageIO::supportedSuffixes().contains(suffix)) {
            openFolder(fi.absolutePath(), fi.absoluteFilePath());
            return;
        }
    }
    QSettings s;
    const QString last = s.value(QStringLiteral("lastFolder")).toString();
    if (!last.isEmpty() && QFileInfo(last).isDir()) {
        openFolder(last);
    } else {
        const QString pics = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
        openFolder(!pics.isEmpty() && QFileInfo(pics).isDir() ? pics : QDir::homePath());
    }
    if (!path.isEmpty())
        showToast(QStringLiteral("Path not found: %1").arg(fi.fileName()), 5000);
}

void MainWindow::openFolder(const QString& folder, const QString& selectFile)
{
    const QFileInfo fi(folder);
    if (!fi.exists() || !fi.isDir()) {
        showToast(QStringLiteral("Folder not found: %1").arg(folder), 4500);
        return;
    }
    const QString absFolder = QDir(fi.absoluteFilePath()).absolutePath();

    m_compareHeld = false;
    m_compareToggled = false;
    m_cropMode = false;
    m_pickMode = ImageCanvas::PickMode::None;
    m_straightenDragging = false;
    m_undoTimer->stop();
    m_gridTimer->stop();
    m_undoStack.clear();
    m_canvas->setPickMode(ImageCanvas::PickMode::None);
    m_canvas->setGridVisible(false);
    m_canvas->setCropMode(false);
    if (m_beforeBadge)
        m_beforeBadge->hide();
    m_pickBlackBtn->setChecked(false);
    m_pickWhiteBtn->setChecked(false);
    m_pickWbBtn->setChecked(false);

    ++m_loadSerial; // invalidate any pending frame load
    m_loadingFrame = false;
    m_currentFolder = absFolder;
    m_pendingSelectFile = selectFile.isEmpty() ? QString() : QFileInfo(selectFile).absoluteFilePath();
    QSettings().setValue(QStringLiteral("lastFolder"), absFolder);
    selectFolderInTree(absFolder);

    m_files.clear();
    m_currentIndex = -1;
    m_frame = cf::LoadedFrame{};
    m_geometryFull = QImage();
    m_geometryRaw = QImage();
    m_preview = QImage();
    m_hasPreview = false;
    m_params = cf::EditParams{};
    m_lastCommittedParams = m_params;
    m_filmstrip->setFiles({}, -1);
    m_histogram->clear();
    updateClipLabel(cf::HistogramData{});
    m_infoTitle->setText(QFileInfo(absFolder).fileName().isEmpty() ? absFolder : QFileInfo(absFolder).fileName());
    m_infoDetails->setText(QStringLiteral("Reading folder…"));
    m_canvas->setImage(QImage());
    m_canvas->setPlaceholderText(QStringLiteral("Reading folder…"));
    m_canvas->resetView();
    setWindowTitle(QStringLiteral("Cutting Floor"));
    updateActionStates();

    const int gen = ++m_folderGeneration;
    auto* watcher = new QFutureWatcher<FolderScanResult>(this);
    connect(watcher, &QFutureWatcher<FolderScanResult>::finished, this, [this, watcher]() {
        const FolderScanResult res = watcher->result();
        watcher->deleteLater();
        handleFolderScanResult(res);
    });
    watcher->setFuture(QtConcurrent::run(m_ioPool, [absFolder, gen]() -> FolderScanResult {
        FolderScanResult res;
        res.generation = gen;
        res.folder = absFolder;
        QDir dir(absFolder);
        if (!dir.exists()) {
            res.error = QStringLiteral("Folder does not exist");
            return res;
        }
        if (!QFileInfo(absFolder).isReadable()) {
            res.error = QStringLiteral("Folder is not readable");
            return res;
        }
        const QStringList wanted = cf::ImageIO::supportedSuffixes();
        const QFileInfoList entries = dir.entryInfoList(QDir::Files | QDir::Readable, QDir::NoSort);
        res.files.reserve(entries.size());
        for (const QFileInfo& e : entries) {
            if (wanted.contains(e.suffix().toLower()))
                res.files.append(e.absoluteFilePath());
        }
        return res;
    }));
}

void MainWindow::handleFolderScanResult(const FolderScanResult& res)
{
    if (res.generation != m_folderGeneration)
        return;
    if (!res.error.isEmpty()) {
        m_files.clear();
        m_currentIndex = -1;
        m_filmstrip->setFiles({}, -1);
        clearFrame(QStringLiteral("Could not read folder\n%1").arg(res.error));
        showToast(res.error, 5000);
        return;
    }

    QStringList files = res.files;
    QCollator collator;
    collator.setNumericMode(true);
    collator.setCaseSensitivity(Qt::CaseInsensitive);
    std::sort(files.begin(), files.end(), [&collator](const QString& a, const QString& b) {
        const int c = collator.compare(QFileInfo(a).fileName(), QFileInfo(b).fileName());
        if (c != 0)
            return c < 0;
        return a < b;
    });

    m_files = files;
    m_currentIndex = -1;

    int target = -1;
    if (!m_pendingSelectFile.isEmpty()) {
        const QFileInfo want(m_pendingSelectFile);
        for (int i = 0; i < m_files.size(); ++i) {
            const QFileInfo fi(m_files[i]);
            if (fi.absoluteFilePath() == want.absoluteFilePath()
                || (fi.fileName() == want.fileName() && fi.absolutePath() == want.absolutePath())) {
                target = i;
                break;
            }
        }
    }
    m_pendingSelectFile.clear();
    if (target < 0 && !m_files.isEmpty())
        target = 0;

    m_filmstrip->setFiles(m_files, target);
    if (m_files.isEmpty()) {
        m_currentIndex = -1;
        clearFrame(QStringLiteral("No photos in this folder\nSupports JPEG, PNG, WebP and BMP"));
        return;
    }
    showFrame(target);
}

void MainWindow::selectFolderInTree(const QString& folder)
{
    if (!m_fsModel || !m_folderTree)
        return;
    const QModelIndex idx = m_fsModel->index(folder);
    if (!idx.isValid())
        return;
    QModelIndex parent = idx.parent();
    while (parent.isValid()) {
        m_folderTree->expand(parent);
        parent = parent.parent();
    }
    m_folderTree->setCurrentIndex(idx);
    m_folderTree->scrollTo(idx, QAbstractItemView::PositionAtCenter);
}

void MainWindow::clearFrame(const QString& placeholder)
{
    ++m_loadSerial;
    m_loadingFrame = false;
    m_frame = cf::LoadedFrame{};
    m_geometryFull = QImage();
    m_geometryRaw = QImage();
    m_preview = QImage();
    m_hasPreview = false;
    m_params = cf::EditParams{};
    m_lastCommittedParams = m_params;
    m_cropMode = false;
    m_pickMode = ImageCanvas::PickMode::None;
    m_compareHeld = false;
    m_compareToggled = false;
    m_straightenDragging = false;
    m_undoTimer->stop();
    m_gridTimer->stop();
    m_undoStack.clear();

    m_syncingUi = true;
    syncControlsFromParams();
    m_syncingUi = false;

    m_canvas->setPickMode(ImageCanvas::PickMode::None);
    m_canvas->setGridVisible(false);
    m_canvas->setCropMode(false);
    m_canvas->setImage(QImage());
    m_canvas->setPlaceholderText(placeholder);
    m_canvas->resetView();
    if (m_beforeBadge)
        m_beforeBadge->hide();
    m_histogram->clear();
    updateClipLabel(cf::HistogramData{});
    m_infoTitle->setText(m_currentFolder.isEmpty() ? QStringLiteral("Cutting Floor") : QFileInfo(m_currentFolder).fileName());
    m_infoDetails->setText(QStringLiteral("No photo"));
    setWindowTitle(QStringLiteral("Cutting Floor"));
    updateActionStates();
}

void MainWindow::showFrame(int index, bool forceReload)
{
    if (index < 0 || index >= m_files.size()) {
        clearFrame(QStringLiteral("No photos in this folder"));
        return;
    }

    // Discard transient UI state from the previous frame.
    m_undoTimer->stop();
    m_gridTimer->stop();
    m_undoStack.clear();
    m_cropMode = false;
    m_pickMode = ImageCanvas::PickMode::None;
    m_straightenDragging = false;
    m_compareHeld = false;
    m_compareToggled = false;
    if (m_beforeBadge)
        m_beforeBadge->hide();
    m_canvas->setPickMode(ImageCanvas::PickMode::None);
    m_canvas->setGridVisible(false);
    m_canvas->setCropMode(false);
    m_pickBlackBtn->setChecked(false);
    m_pickWhiteBtn->setChecked(false);
    m_pickWbBtn->setChecked(false);

    m_params = cf::EditParams{};
    m_lastCommittedParams = m_params;
    m_syncingUi = true;
    syncControlsFromParams();
    m_syncingUi = false;

    m_currentIndex = index;
    m_filmstrip->setCurrentRow(index, true);
    const QString path = m_files.at(index);
    const QFileInfo fi(path);
    m_infoTitle->setText(fi.fileName());
    m_infoTitle->setToolTip(fi.absoluteFilePath());
    m_infoDetails->setText(QStringLiteral("Loading…"));
    setWindowTitle(QStringLiteral("%1 — Cutting Floor").arg(fi.fileName()));

    const int serial = ++m_loadSerial;
    m_loadingFrame = true;

    cf::LoadedFrame cached;
    if (!forceReload && m_frameCache.get(path, cached)) {
        // Cache hit: instant frame switch.
        m_loadingFrame = false;
        applyLoadedFrame(cached, serial);
        return;
    }

    // Show a neutral placeholder until the worker finishes (usually a few ms on cache misses).
    m_frame = cf::LoadedFrame{};
    m_geometryFull = QImage();
    m_geometryRaw = QImage();
    m_preview = QImage();
    m_hasPreview = false;
    m_canvas->setImage(QImage());
    m_canvas->setPlaceholderText(QStringLiteral("Loading photo…"));
    m_canvas->resetView();
    m_histogram->clear();
    updateClipLabel(cf::HistogramData{});
    updateActionStates();

    startFrameLoad(path, serial);
}

void MainWindow::startFrameLoad(const QString& path, int serial)
{
    auto* watcher = new QFutureWatcher<FrameLoadResult>(this);
    connect(watcher, &QFutureWatcher<FrameLoadResult>::finished, this, [this, watcher]() {
        const FrameLoadResult res = watcher->result();
        watcher->deleteLater();
        if (res.serial != m_loadSerial)
            return;
        m_loadingFrame = false;
        applyLoadedFrame(res.frame, res.serial);
    });
    watcher->setFuture(QtConcurrent::run(m_ioPool, [this, path, serial]() -> FrameLoadResult {
        FrameLoadResult res;
        res.serial = serial;
        cf::LoadedFrame cached;
        if (m_frameCache.get(path, cached)) {
            res.frame = cached;
            return res;
        }
        cf::LoadedFrame f = cf::ImageIO::loadProxy(path);
        if (f.ok)
            m_frameCache.put(path, f);
        res.frame = f;
        return res;
    }));
}

void MainWindow::applyLoadedFrame(const cf::LoadedFrame& frame, int serial)
{
    if (serial != m_loadSerial)
        return;
    if (!frame.ok) {
        m_frame = cf::LoadedFrame{};
        if (m_currentIndex >= 0 && m_currentIndex < m_files.size())
            setWindowTitle(QStringLiteral("%1 — Cutting Floor").arg(QFileInfo(m_files.at(m_currentIndex)).fileName()));
        m_infoDetails->setText(QStringLiteral("Could not open photo"));
        m_canvas->setImage(QImage());
        m_canvas->setPlaceholderText(QStringLiteral("Could not open photo\n%1").arg(frame.error));
        m_canvas->resetView();
        m_histogram->clear();
        updateClipLabel(cf::HistogramData{});
        updateActionStates();
        showToast(QStringLiteral("Could not open %1: %2").arg(QFileInfo(m_files.value(m_currentIndex)).fileName(), frame.error), 6000);
        return;
    }

    m_frame = frame;
    m_geometryFull = QImage();
    m_geometryRaw = QImage();
    m_preview = QImage();
    m_hasPreview = false;
    updateTitle();

    m_canvas->resetView();
    rebuildImage(true);
    m_canvas->resetView();
    updateInfoBar();
    updateActionStates();
    scheduleNeighborPreloads();
}

void MainWindow::scheduleNeighborPreloads()
{
    if (m_currentIndex < 0 || m_files.isEmpty())
        return;
    const int offsets[] = {1, 2, 3, -1, -2};
    for (int off : offsets) {
        const int idx = m_currentIndex + off;
        if (idx < 0 || idx >= m_files.size())
            continue;
        const QString path = QFileInfo(m_files.at(idx)).absoluteFilePath();
        cf::LoadedFrame tmp;
        if (m_frameCache.get(path, tmp))
            continue;
        {
            QMutexLocker lock(&m_inflightMutex);
            if (m_inflightPreloads.contains(path))
                continue;
            m_inflightPreloads.insert(path);
        }
        (void)QtConcurrent::run(m_ioPool, [this, path]() {
            cf::LoadedFrame f = cf::ImageIO::loadProxy(path);
            if (f.ok)
                m_frameCache.put(path, f);
            QMutexLocker lock(&m_inflightMutex);
            m_inflightPreloads.remove(path);
        });
    }
}

void MainWindow::navigateFrame(int delta)
{
    if (m_files.isEmpty())
        return;
    int next = m_currentIndex + delta;
    next = std::clamp(next, 0, int(m_files.size()) - 1);
    if (next != m_currentIndex)
        showFrame(next);
}

void MainWindow::deleteCurrentPhoto()
{
    if (!m_frame.ok || m_currentIndex < 0 || m_currentIndex >= m_files.size())
        return;
    if (m_exporting) {
        showToast(QStringLiteral("Wait for the export to finish before deleting"), 2400);
        return;
    }
    const QString path = m_frame.path;
    const QString name = QFileInfo(path).fileName();
    QMessageBox box(this);
    box.setIcon(QMessageBox::Question);
    box.setWindowTitle(QStringLiteral("Move to Trash"));
    box.setText(QStringLiteral("Move \"%1\" to Trash?").arg(name));
    box.setInformativeText(QStringLiteral("The file can be restored from the desktop Trash."));
    QPushButton* cancelBtn = box.addButton(QStringLiteral("Cancel"), QMessageBox::RejectRole);
    QPushButton* trashBtn = box.addButton(QStringLiteral("Move to Trash"), QMessageBox::DestructiveRole);
    box.setDefaultButton(cancelBtn);
    box.exec();
    if (box.clickedButton() != trashBtn)
        return;

    QString trashed;
    if (!QFile::moveToTrash(path, &trashed)) {
        showToast(QStringLiteral("Could not move %1 to Trash").arg(name), 5000);
        return;
    }
    m_frameCache.remove(path);
    {
        QMutexLocker lock(&m_inflightMutex);
        m_inflightPreloads.remove(path);
    }

    const int oldIndex = m_currentIndex;
    m_files.removeAt(oldIndex);
    if (m_files.isEmpty()) {
        m_currentIndex = -1;
        m_filmstrip->setFiles({}, -1);
        clearFrame(QStringLiteral("No photos in this folder"));
        showToast(QStringLiteral("Moved %1 to Trash").arg(name));
        return;
    }
    const int next = std::clamp(oldIndex, 0, int(m_files.size()) - 1);
    m_filmstrip->setFiles(m_files, next);
    showFrame(next);
    showToast(QStringLiteral("Moved %1 to Trash").arg(name));
}

// ===========================================================================
// Pipeline glue
// ===========================================================================

const QImage& MainWindow::displayRawImage() const
{
    if (m_cropMode)
        return m_geometryFull;
    return m_geometryRaw;
}

QSize MainWindow::orientedFullSize() const
{
    if (!m_frame.ok)
        return QSize();
    const int w = m_frame.originalWidth;
    const int h = m_frame.originalHeight;
    return QSize(w, h);
}

void MainWindow::rebuildImage(bool geometryDirty)
{
    if (!m_frame.ok || m_frame.proxy.isNull())
        return;

    if (geometryDirty || m_geometryFull.isNull()) {
        m_geometryFull = cf::ImagePipeline::applyGeometry(m_frame.proxy, m_params, false);
        m_geometryRaw = m_cropMode
            ? m_geometryFull
            : cf::ImagePipeline::applyGeometry(m_frame.proxy, m_params, true);
    } else if (m_cropMode) {
        // The displayed un-cropped image is m_geometryFull; m_geometryRaw is untouched.
    }

    const QImage& raw = displayRawImage();
    if (raw.isNull())
        return;
    m_preview = cf::ImagePipeline::applyColor(raw, m_params, 1.0);
    m_hasPreview = true;

    if (compareActive()) {
        updateCompareView();
    } else {
        m_canvas->setImage(m_preview);
    }
    updateHistogram();
}

void MainWindow::updateCompareView()
{
    if (!m_frame.ok) {
        m_beforeBadge->hide();
        return;
    }
    const bool before = compareActive();
    if (before) {
        if (m_pickMode != ImageCanvas::PickMode::None) {
            m_pickMode = ImageCanvas::PickMode::None;
            m_canvas->setPickMode(ImageCanvas::PickMode::None);
            updateActionStates();
        }
        if (m_cropMode) {
            // Temporarily hide the crop overlay so the untouched original is shown.
            m_canvas->setCropMode(false, m_canvas->cropRectNormalized());
        }
        m_canvas->setImage(m_frame.proxy);
        m_beforeBadge->show();
    } else {
        if (m_cropMode) {
            const QRectF current = m_canvas->cropRectNormalized();
            m_canvas->setCropMode(true, current);
        }
        m_canvas->setImage(m_hasPreview ? m_preview : m_frame.proxy);
        m_beforeBadge->hide();
    }
}

void MainWindow::updateHistogram()
{
    if (!m_hasPreview || m_preview.isNull()) {
        m_histogram->clear();
        updateClipLabel(cf::HistogramData{});
        return;
    }
    const cf::HistogramData data = cf::ImagePipeline::computeHistogram(m_preview, 2);
    m_histogram->setHistogram(data);
    updateClipLabel(data);
}

void MainWindow::updateClipLabel(const cf::HistogramData& data)
{
    if (!m_clipLabel)
        return;
    const double sh = data.empty ? 0.0 : data.shadowClipped * 100.0;
    const double hi = data.empty ? 0.0 : data.highlightClipped * 100.0;
    const QString shColor = sh >= 0.5 ? QStringLiteral("#EAEAEA") : QStringLiteral("#6A6A6A");
    const QString hiColor = hi >= 0.5 ? QStringLiteral("#EAEAEA") : QStringLiteral("#6A6A6A");
    m_clipLabel->setText(QStringLiteral("<span style='color:%1'>SHADOWS %2%</span>"
                                        "<span style='color:#4A4A4A'>&nbsp;·&nbsp;</span>"
                                        "<span style='color:%3'>HIGHLIGHTS %4%</span>")
                             .arg(shColor, QString::number(sh, 'f', 1), hiColor, QString::number(hi, 'f', 1)));
}

void MainWindow::updateInfoBar()
{
    if (!m_frame.ok) {
        m_infoDetails->setText(QStringLiteral("No photo"));
        return;
    }
    const QFileInfo fi(m_frame.path);
    m_infoTitle->setText(fi.fileName());
    m_infoTitle->setToolTip(fi.absoluteFilePath());

    const QSize full = orientedFullSize();
    const QSize out = cf::ImagePipeline::outputPixelSize(full, m_params);
    QString dims = QStringLiteral("%1 × %2").arg(full.width()).arg(full.height());
    if (out.isValid() && out != full)
        dims += QStringLiteral(" → %1 × %2").arg(out.width()).arg(out.height());

    QStringList parts;
    parts << dims;
    const cf::ExifInfo& e = m_frame.exif;
    if (!e.camera.isEmpty())
        parts << e.camera;
    if (!e.iso.isEmpty())
        parts << (e.iso.startsWith(QStringLiteral("ISO"), Qt::CaseInsensitive) ? e.iso : QStringLiteral("ISO %1").arg(e.iso));
    if (!e.aperture.isEmpty())
        parts << e.aperture;
    if (!e.exposure.isEmpty())
        parts << e.exposure;
    if (!e.focal.isEmpty())
        parts << e.focal;
    if (!e.lens.isEmpty() && e.lens.compare(e.camera, Qt::CaseInsensitive) != 0)
        parts << e.lens;
    m_infoDetails->setText(parts.join(QStringLiteral("  ·  ")));
}

void MainWindow::updateTitle()
{
    if (m_frame.ok) {
        setWindowTitle(QStringLiteral("%1 — Cutting Floor").arg(QFileInfo(m_frame.path).fileName()));
    } else if (!m_files.isEmpty() && m_currentIndex >= 0 && m_currentIndex < m_files.size()) {
        setWindowTitle(QStringLiteral("%1 — Cutting Floor").arg(QFileInfo(m_files.at(m_currentIndex)).fileName()));
    } else if (!m_currentFolder.isEmpty()) {
        setWindowTitle(QStringLiteral("%1 — Cutting Floor").arg(QFileInfo(m_currentFolder).fileName()));
    } else {
        setWindowTitle(QStringLiteral("Cutting Floor"));
    }
}

void MainWindow::updateZoomLabel(double percent, bool fit)
{
    if (!m_zoomLabel)
        return;
    const int p = qRound(percent);
    m_zoomLabel->setText(fit ? QStringLiteral("FIT · %1%").arg(p) : QStringLiteral("%1%").arg(p));
    m_zoomLabel->setToolTip(fit ? QStringLiteral("Fit to window") : QStringLiteral("Zoom: %1% (100% = actual preview pixels)").arg(p));
}

void MainWindow::updateActionStates()
{
    const bool loaded = m_frame.ok;
    const bool exporting = m_exporting;

    // Editable controls
    const bool editable = loaded && !m_cropMode;
    for (ParamSlider* s : {m_brightness, m_contrast, m_blackPoint, m_whitePoint, m_temp, m_tint}) {
        if (s)
            s->setEnabled(loaded);
    }
    const bool bwEnabled = loaded;
    if (m_bwToggleBtn)
        m_bwToggleBtn->setEnabled(bwEnabled);
    for (ParamSlider* s : {m_bwPunch, m_bwCrush, m_bwGrain, m_bwGrainSize}) {
        if (s)
            s->setEnabled(loaded && m_params.bw);
    }
    if (m_filterCombo)
        m_filterCombo->setEnabled(loaded && m_params.bw);
    if (m_bwResetBtn)
        m_bwResetBtn->setEnabled(loaded && m_params.bw);
    if (m_bwPanel)
        m_bwPanel->setVisible(loaded && m_params.bw);

    const bool pickAvailable = loaded && !m_cropMode;
    if (m_autoLevelsBtn)
        m_autoLevelsBtn->setEnabled(loaded);
    if (m_autoWbBtn)
        m_autoWbBtn->setEnabled(loaded);
    if (m_pickBlackBtn) {
        m_pickBlackBtn->setEnabled(pickAvailable);
        m_pickBlackBtn->setChecked(m_pickMode == ImageCanvas::PickMode::BlackPoint);
    }
    if (m_pickWhiteBtn) {
        m_pickWhiteBtn->setEnabled(pickAvailable);
        m_pickWhiteBtn->setChecked(m_pickMode == ImageCanvas::PickMode::WhitePoint);
    }
    if (m_pickWbBtn) {
        m_pickWbBtn->setEnabled(pickAvailable);
        m_pickWbBtn->setChecked(m_pickMode == ImageCanvas::PickMode::WhiteBalance);
    }

    // Crop
    if (m_cropBtn) {
        m_cropBtn->setEnabled(loaded);
        m_cropBtn->setChecked(m_cropMode);
    }
    if (m_cropApplyBtn)
        m_cropApplyBtn->setEnabled(loaded && m_cropMode);
    if (m_cropCancelBtn)
        m_cropCancelBtn->setEnabled(loaded && m_cropMode);
    if (m_cropResetBtn)
        m_cropResetBtn->setEnabled(loaded && (m_cropMode || !cropIsFull(m_params.crop)));
    if (m_cropRatioCombo)
        m_cropRatioCombo->setEnabled(loaded);

    // Rotate / straighten
    if (m_rotLeftBtn)
        m_rotLeftBtn->setEnabled(editable);
    if (m_rotRightBtn)
        m_rotRightBtn->setEnabled(editable);
    if (m_straighten)
        m_straighten->setEnabled(editable);

    // Zoom controls
    if (m_fitBtn)
        m_fitBtn->setEnabled(loaded && !m_cropMode);
    if (m_actualBtn)
        m_actualBtn->setEnabled(loaded && !m_cropMode);

    // Save footer
    if (m_saveCopyBtn)
        m_saveCopyBtn->setEnabled(loaded && !exporting && !m_cropMode);
    if (m_overwriteBtn)
        m_overwriteBtn->setEnabled(loaded && !exporting && !m_cropMode && cf::ImageIO::isJpegPath(m_frame.path));
    if (m_resetAllBtn)
        m_resetAllBtn->setEnabled(loaded && (m_cropMode || !(m_params == cf::EditParams{})));
    if (m_qualitySpin)
        m_qualitySpin->setEnabled(loaded && !exporting);
    if (m_exportProgress)
        m_exportProgress->setVisible(exporting);
}

// ===========================================================================
// Edit handlers & undo
// ===========================================================================

void MainWindow::scheduleUndoCommit()
{
    m_undoTimer->start();
}

void MainWindow::commitPendingUndo()
{
    m_undoTimer->stop();
    if (!m_frame.ok) {
        m_lastCommittedParams = m_params;
        return;
    }
    if (m_params != m_lastCommittedParams) {
        m_undoStack.append(m_lastCommittedParams);
        while (m_undoStack.size() > kUndoLimit)
            m_undoStack.removeFirst();
        m_lastCommittedParams = m_params;
    }
}

void MainWindow::pushDiscreteUndo()
{
    commitPendingUndo();
    if (!m_frame.ok)
        return;
    m_undoStack.append(m_params);
    while (m_undoStack.size() > kUndoLimit)
        m_undoStack.removeFirst();
    m_lastCommittedParams = m_params;
}

void MainWindow::undo()
{
    if (!m_frame.ok)
        return;
    commitPendingUndo();
    if (m_undoStack.isEmpty()) {
        showToast(QStringLiteral("Nothing to undo"), 1800);
        return;
    }
    const bool wasCropMode = m_cropMode;
    if (wasCropMode) {
        // Discard the uncommitted frame before restoring the previous state.
        m_cropMode = false;
        m_canvas->setCropMode(false);
        m_canvas->setGridVisible(false);
    }
    m_pickMode = ImageCanvas::PickMode::None;
    m_canvas->setPickMode(ImageCanvas::PickMode::None);
    m_gridTimer->stop();
    m_straightenDragging = false;

    const cf::EditParams prev = m_undoStack.takeLast();
    m_params = prev;
    m_lastCommittedParams = prev;
    m_syncingUi = true;
    syncControlsFromParams();
    m_syncingUi = false;
    rebuildImage(true);
    updateInfoBar();
    updateActionStates();
    showToast(QStringLiteral("Undo"), 1600);
}

void MainWindow::resetAll()
{
    if (!m_frame.ok)
        return;
    commitPendingUndo();
    const bool wasCropMode = m_cropMode;
    if (m_cropMode) {
        m_cropMode = false;
        m_canvas->setCropMode(false);
        m_canvas->setGridVisible(false);
    }
    if (m_params == cf::EditParams{}) {
        if (wasCropMode) {
            rebuildImage(true);
            updateInfoBar();
            updateActionStates();
        }
        showToast(QStringLiteral("All edits reset"), 1600);
        return;
    }
    pushDiscreteUndo();
    m_params = cf::EditParams{};
    m_lastCommittedParams = m_params;
    m_pickMode = ImageCanvas::PickMode::None;
    m_canvas->setPickMode(ImageCanvas::PickMode::None);
    m_gridTimer->stop();
    m_straightenDragging = false;
    m_syncingUi = true;
    syncControlsFromParams();
    m_syncingUi = false;
    rebuildImage(true);
    updateInfoBar();
    updateActionStates();
    showToast(QStringLiteral("All edits reset"), 2000);
}

void MainWindow::syncControlsFromParams()
{
    // Called with m_syncingUi == true by all callers.
    auto setSlider = [this](ParamSlider* s, int v) {
        if (!s)
            return;
        s->setValue(v);
        const auto it = m_sliderFormatters.constFind(s);
        if (it != m_sliderFormatters.constEnd())
            s->setDisplayText(it.value()(v));
        else
            s->setDefaultText();
    };
    setSlider(m_brightness, m_params.brightness);
    setSlider(m_contrast, m_params.contrast);
    setSlider(m_blackPoint, m_params.blackPoint);
    setSlider(m_whitePoint, m_params.whitePoint);
    setSlider(m_temp, m_params.temp);
    setSlider(m_tint, m_params.tint);
    setSlider(m_bwPunch, m_params.bwPunch);
    setSlider(m_bwCrush, m_params.bwCrush);
    setSlider(m_bwGrain, m_params.bwGrain);
    setSlider(m_bwGrainSize, m_params.bwGrainSize);
    setSlider(m_straighten, qRound(m_params.straighten * 10.0));

    if (m_bwToggleBtn)
        m_bwToggleBtn->setChecked(m_params.bw);
    if (m_filterCombo) {
        const QSignalBlocker b(m_filterCombo);
        m_filterCombo->setCurrentIndex(std::clamp(m_params.bwFilter, 0, 2));
    }
    if (m_cropRatioCombo) {
        const QSignalBlocker b(m_cropRatioCombo);
        m_cropRatioCombo->setCurrentIndex(committedRatioIndex());
    }
    if (m_canvas)
        m_canvas->setCropAspect(aspectForRatio(m_cropRatioCombo ? m_cropRatioCombo->currentIndex() : 0));
}

void MainWindow::syncCropRatioFromParams()
{
    if (!m_cropRatioCombo)
        return;
    const QSignalBlocker b(m_cropRatioCombo);
    m_cropRatioCombo->setCurrentIndex(committedRatioIndex());
}

// ===========================================================================
// Geometry helpers
// ===========================================================================

QRectF MainWindow::sanitizedCrop(const QRectF& crop) const
{
    QRectF c = crop.normalized();
    c.setX(std::clamp(c.x(), 0.0, 1.0));
    c.setY(std::clamp(c.y(), 0.0, 1.0));
    c.setWidth(std::clamp(c.width(), 0.01, 1.0 - c.x()));
    c.setHeight(std::clamp(c.height(), 0.01, 1.0 - c.y()));
    return c;
}

bool MainWindow::cropIsFull(const QRectF& crop) const
{
    const QRectF c = sanitizedCrop(crop);
    return std::abs(c.x()) < 1e-4 && std::abs(c.y()) < 1e-4
        && std::abs(c.width() - 1.0) < 1e-4 && std::abs(c.height() - 1.0) < 1e-4;
}

double MainWindow::currentGeometryAspect() const
{
    if (!m_frame.ok)
        return 1.0;
    const double w = m_frame.originalWidth;
    const double h = m_frame.originalHeight;
    if (w <= 0.0 || h <= 0.0)
        return 1.0;
    return (m_params.quarterTurns % 2 == 0) ? (w / h) : (h / w);
}

double MainWindow::aspectForRatio(int comboIndex) const
{
    switch (comboIndex) {
    case 0:
        return 0.0; // Free
    case 1:
        return currentGeometryAspect(); // Original
    case 2:
        return 4.0 / 3.0;
    case 3:
        return 3.0 / 2.0;
    case 4:
        return 16.0 / 9.0;
    case 5:
        return 1.0;
    case 6:
        return 4.0 / 5.0;
    default:
        return 0.0;
    }
}

int MainWindow::committedRatioIndex() const
{
    if (!m_frame.ok || cropIsFull(m_params.crop))
        return 0; // full frame -> Free
    const double cropAspect = (m_params.crop.width() * currentGeometryAspect()) / m_params.crop.height();
    const double candidates[] = {4.0 / 3.0, 3.0 / 2.0, 16.0 / 9.0, 1.0, 4.0 / 5.0};
    const int indices[] = {2, 3, 4, 5, 6};
    for (int i = 0; i < 5; ++i) {
        if (std::abs(cropAspect - candidates[i]) / candidates[i] < 0.012)
            return indices[i];
    }
    return 0;
}

// ===========================================================================
// Levels / WB
// ===========================================================================

void MainWindow::autoLevels()
{
    if (!m_frame.ok)
        return;
    const QImage& raw = displayRawImage();
    int b = m_params.blackPoint;
    int w = m_params.whitePoint;
    if (!cf::ImagePipeline::computeAutoLevels(raw, b, w))
        return;
    if (b == m_params.blackPoint && w == m_params.whitePoint) {
        showToast(QStringLiteral("Auto levels: already balanced"), 1800);
        return;
    }
    pushDiscreteUndo();
    m_params.blackPoint = b;
    m_params.whitePoint = w;
    m_lastCommittedParams = m_params;
    m_syncingUi = true;
    syncControlsFromParams();
    m_syncingUi = false;
    rebuildImage(false);
    updateActionStates();
    showToast(QStringLiteral("Auto levels · black %1 · white %2").arg(b).arg(w), 2200);
}

void MainWindow::autoWhiteBalance()
{
    if (!m_frame.ok)
        return;
    const QImage& raw = displayRawImage();
    int t = 0;
    int ti = 0;
    if (!cf::ImagePipeline::computeAutoWhiteBalance(raw, t, ti))
        return;
    if (t == m_params.temp && ti == m_params.tint) {
        showToast(QStringLiteral("Auto WB: already neutral"), 1800);
        return;
    }
    pushDiscreteUndo();
    m_params.temp = t;
    m_params.tint = ti;
    m_lastCommittedParams = m_params;
    m_syncingUi = true;
    syncControlsFromParams();
    m_syncingUi = false;
    rebuildImage(false);
    updateActionStates();
    showToast(QStringLiteral("Auto WB · temp %1 · tint %2").arg(signedInt(t), signedInt(ti)), 2200);
}

void MainWindow::togglePick(ImageCanvas::PickMode mode)
{
    if (!m_frame.ok || m_cropMode) {
        updateActionStates();
        return;
    }
    if (m_pickMode == mode)
        setPickMode(ImageCanvas::PickMode::None);
    else
        setPickMode(mode);
}

void MainWindow::setPickMode(ImageCanvas::PickMode mode)
{
    if (!m_frame.ok || (m_cropMode && mode != ImageCanvas::PickMode::None))
        mode = ImageCanvas::PickMode::None;
    m_pickMode = mode;
    m_canvas->setPickMode(mode);
    switch (mode) {
    case ImageCanvas::PickMode::WhiteBalance:
        showToast(QStringLiteral("Eyedropper: click a neutral grey area on the photo"), 4000);
        break;
    case ImageCanvas::PickMode::BlackPoint:
        showToast(QStringLiteral("Eyedropper: click the darkest area for black point"), 4000);
        break;
    case ImageCanvas::PickMode::WhitePoint:
        showToast(QStringLiteral("Eyedropper: click the brightest area for white point"), 4000);
        break;
    case ImageCanvas::PickMode::None:
        break;
    }
    updateActionStates();
}

void MainWindow::onColorPicked(const QColor& /*displayed*/, double nx, double ny)
{
    if (m_pickMode == ImageCanvas::PickMode::None || !m_frame.ok)
        return;
    const ImageCanvas::PickMode mode = m_pickMode;
    m_pickMode = ImageCanvas::PickMode::None;
    m_canvas->setPickMode(ImageCanvas::PickMode::None);

    const QImage& raw = displayRawImage();
    const QColor sample = cf::ImagePipeline::sampleAverage(raw, nx, ny, 3);
    if (!sample.isValid()) {
        updateActionStates();
        return;
    }

    if (mode == ImageCanvas::PickMode::WhiteBalance) {
        int t = 0;
        int ti = 0;
        if (cf::ImagePipeline::whiteBalanceForSample(sample, t, ti)) {
            pushDiscreteUndo();
            m_params.temp = t;
            m_params.tint = ti;
            m_lastCommittedParams = m_params;
            m_syncingUi = true;
            syncControlsFromParams();
            m_syncingUi = false;
            rebuildImage(false);
            showToast(QStringLiteral("White balance picked · temp %1 · tint %2").arg(signedInt(t), signedInt(ti)), 2200);
        }
    } else {
        const double luma = 0.2126 * sample.red() + 0.7152 * sample.green() + 0.0722 * sample.blue();
        int val = qRound(luma / 255.0 * 100.0);
        if (mode == ImageCanvas::PickMode::BlackPoint) {
            val = std::clamp(val, 0, std::max(0, m_params.whitePoint - 5));
            if (val == m_params.blackPoint) {
                updateActionStates();
                return;
            }
            pushDiscreteUndo();
            m_params.blackPoint = val;
            m_lastCommittedParams = m_params;
            showToast(QStringLiteral("Black point set to %1").arg(val), 2000);
        } else {
            val = std::clamp(val, std::min(100, m_params.blackPoint + 5), 100);
            if (val == m_params.whitePoint) {
                updateActionStates();
                return;
            }
            pushDiscreteUndo();
            m_params.whitePoint = val;
            m_lastCommittedParams = m_params;
            showToast(QStringLiteral("White point set to %1").arg(val), 2000);
        }
        m_syncingUi = true;
        syncControlsFromParams();
        m_syncingUi = false;
        rebuildImage(false);
    }
    updateActionStates();
}

// ===========================================================================
// Crop
// ===========================================================================

void MainWindow::enterCropMode()
{
    if (!m_frame.ok || m_cropMode)
        return;
    commitPendingUndo();
    m_pickMode = ImageCanvas::PickMode::None;
    m_canvas->setPickMode(ImageCanvas::PickMode::None);
    m_gridTimer->stop();
    m_straightenDragging = false;

    m_cropMode = true;
    m_canvas->setCropMode(true, m_params.crop);
    if (m_cropRatioCombo)
        m_canvas->setCropAspect(aspectForRatio(m_cropRatioCombo->currentIndex()));
    rebuildImage(true);
    updateInfoBar();
    updateActionStates();
}

void MainWindow::exitCropMode(bool apply)
{
    if (!m_cropMode)
        return;
    QRectF newCrop = m_canvas->cropRectNormalized();
    m_cropMode = false;
    m_canvas->setCropMode(false);
    m_canvas->setGridVisible(false);

    if (apply) {
        const QRectF sanitized = sanitizedCrop(newCrop);
        if (sanitized != m_params.crop) {
            pushDiscreteUndo();
            m_params.crop = sanitized;
            m_lastCommittedParams = m_params;
            showToast(QStringLiteral("Crop applied"), 1800);
        }
    }
    // Normal browsing always restores the committed crop as the active frame.
    m_canvas->setCropAspect(0.0);
    syncCropRatioFromParams();
    rebuildImage(true);
    updateInfoBar();
    updateActionStates();
}

void MainWindow::onCropRatioChanged(int index)
{
    if (m_syncingUi || !m_frame.ok)
        return;
    if (!m_cropMode) {
        enterCropMode(); // uses the newly selected combo index
    } else {
        m_canvas->setCropAspect(aspectForRatio(index));
        updateActionStates();
    }
}

void MainWindow::onCropButtonClicked()
{
    if (!m_frame.ok) {
        updateActionStates();
        return;
    }
    if (m_cropMode)
        exitCropMode(true);
    else
        enterCropMode();
}

void MainWindow::onCropResetClicked()
{
    if (!m_frame.ok)
        return;
    if (m_cropMode) {
        m_canvas->resetCropRect();
        if (m_cropRatioCombo) {
            const QSignalBlocker b(m_cropRatioCombo);
            m_cropRatioCombo->setCurrentIndex(0);
        }
        updateActionStates();
        return;
    }
    if (cropIsFull(m_params.crop)) {
        updateActionStates();
        return;
    }
    pushDiscreteUndo();
    m_params.crop = QRectF(0.0, 0.0, 1.0, 1.0);
    m_lastCommittedParams = m_params;
    syncCropRatioFromParams();
    rebuildImage(true);
    updateInfoBar();
    updateActionStates();
    showToast(QStringLiteral("Crop reset"), 1800);
}

// ===========================================================================
// Rotate / straighten / BW
// ===========================================================================

void MainWindow::rotateQuarter(int direction)
{
    if (!m_frame.ok || m_cropMode)
        return;
    commitPendingUndo();
    const int step = direction >= 0 ? 1 : 3;
    pushDiscreteUndo();
    m_params.quarterTurns = (m_params.quarterTurns + step) % 4;
    m_params.crop = cf::ImagePipeline::rotatedCrop(m_params.crop, direction >= 0 ? 1 : -1);
    m_lastCommittedParams = m_params;
    syncCropRatioFromParams();
    rebuildImage(true);
    updateInfoBar();
    updateActionStates();
    showToast(direction >= 0 ? QStringLiteral("Rotated +90°") : QStringLiteral("Rotated −90°"), 1400);
}

void MainWindow::onBwToggled(bool checked)
{
    if (m_syncingUi || !m_frame.ok)
        return;
    pushDiscreteUndo();
    m_params.bw = checked;
    m_lastCommittedParams = m_params;
    rebuildImage(false);
    updateActionStates();
    showToast(checked ? QStringLiteral("Daido Moriyama BW on") : QStringLiteral("BW off"), 1600);
}

void MainWindow::resetMoriyamaPreset()
{
    if (!m_frame.ok)
        return;
    cf::EditParams def;
    if (m_params.bwPunch == def.bwPunch && m_params.bwCrush == def.bwCrush
        && m_params.bwGrain == def.bwGrain && m_params.bwGrainSize == def.bwGrainSize
        && m_params.bwFilter == def.bwFilter) {
        showToast(QStringLiteral("Moriyama preset already at defaults"), 1800);
        return;
    }
    pushDiscreteUndo();
    m_params.bwPunch = def.bwPunch;
    m_params.bwCrush = def.bwCrush;
    m_params.bwGrain = def.bwGrain;
    m_params.bwGrainSize = def.bwGrainSize;
    m_params.bwFilter = def.bwFilter;
    m_lastCommittedParams = m_params;
    m_syncingUi = true;
    syncControlsFromParams();
    m_syncingUi = false;
    rebuildImage(false);
    updateActionStates();
    showToast(QStringLiteral("Moriyama preset restored"), 1800);
}

// ===========================================================================
// Compare / zoom / fullscreen
// ===========================================================================

void MainWindow::setCompareHeld(bool held)
{
    if (m_compareHeld == held)
        return;
    if (held && !m_frame.ok)
        return;
    m_compareHeld = held;
    updateCompareView();
}

void MainWindow::toggleCompare()
{
    if (!m_frame.ok)
        return;
    if (m_pickMode != ImageCanvas::PickMode::None) {
        m_pickMode = ImageCanvas::PickMode::None;
        m_canvas->setPickMode(ImageCanvas::PickMode::None);
        updateActionStates();
    }
    m_compareToggled = !m_compareToggled;
    updateCompareView();
}

void MainWindow::toggleFullScreen()
{
    if (isFullScreen())
        showNormal();
    else
        showFullScreen();
}

// ===========================================================================
// Export
// ===========================================================================

void MainWindow::saveCopy()
{
    if (!m_frame.ok || m_exporting)
        return;
    if (m_cropMode) {
        showToast(QStringLiteral("Apply or cancel the crop before saving"), 2200);
        return;
    }
    commitPendingUndo();
    const QString target = cf::ImageIO::editedCopyPath(m_frame.path);
    startExport(target, false);
}

void MainWindow::requestOverwrite()
{
    if (!m_frame.ok || m_exporting)
        return;
    if (m_cropMode) {
        showToast(QStringLiteral("Apply or cancel the crop before saving"), 2200);
        return;
    }
    if (!cf::ImageIO::isJpegPath(m_frame.path)) {
        showToast(QStringLiteral("Overwrite is available for JPEG originals only"), 3200);
        return;
    }
    commitPendingUndo();
    const QString name = QFileInfo(m_frame.path).fileName();
    QMessageBox box(this);
    box.setIcon(QMessageBox::Warning);
    box.setWindowTitle(QStringLiteral("Overwrite original?"));
    box.setText(QStringLiteral("Replace the original JPEG?"));
    box.setInformativeText(QStringLiteral("\"%1\" will be permanently overwritten with the edited full-resolution image.\n\nThis cannot be undone. Use Save Copy to keep the original intact.").arg(name));
    QPushButton* cancelBtn = box.addButton(QStringLiteral("Cancel"), QMessageBox::RejectRole);
    QPushButton* owBtn = box.addButton(QStringLiteral("Overwrite"), QMessageBox::DestructiveRole);
    box.setDefaultButton(cancelBtn);
    box.exec();
    if (box.clickedButton() != owBtn)
        return;
    startExport(m_frame.path, true);
}

void MainWindow::startExport(const QString& targetPath, bool overwriteOriginal)
{
    if (!m_frame.ok || m_exporting)
        return;
    const QString source = m_frame.path;
    const cf::EditParams params = m_params;
    const int quality = m_qualitySpin->value();

    m_exporting = true;
    m_exportTarget = targetPath;
    m_exportOverwrite = overwriteOriginal;
    updateActionStates();
    showToast(overwriteOriginal ? QStringLiteral("Overwriting original at full resolution…")
                                : QStringLiteral("Exporting full resolution…"), 30000);

    m_exportWatcher->setFuture(QtConcurrent::run(m_exportPool, [source, params, quality, targetPath]() -> cf::SaveResult {
        return cf::ImageIO::exportEdited(source, params, quality, targetPath);
    }));
}

void MainWindow::onExportFinished()
{
    const cf::SaveResult res = m_exportWatcher->result();
    const bool wasOverwrite = m_exportOverwrite;
    const QString target = m_exportTarget;
    m_exporting = false;
    m_exportOverwrite = false;
    m_exportTarget.clear();

    if (!res.ok) {
        updateActionStates();
        showToast(QStringLiteral("Export failed: %1").arg(res.error), 6500);
        return;
    }

    updateActionStates();
    if (wasOverwrite) {
        showToast(QStringLiteral("Overwrote original · %1 × %2 · %3")
                      .arg(res.width).arg(res.height).arg(formatBytes(res.bytes)), 4200);
        afterOriginalOverwritten(target);
    } else {
        showToast(QStringLiteral("Saved %1 · %2 × %3 · %4")
                      .arg(QFileInfo(res.outputPath).fileName()).arg(res.width).arg(res.height).arg(formatBytes(res.bytes)), 4200);
    }
}

void MainWindow::afterOriginalOverwritten(const QString& path)
{
    const QString abs = QFileInfo(path).absoluteFilePath();
    m_frameCache.remove(abs);
    {
        QMutexLocker lock(&m_inflightMutex);
        m_inflightPreloads.remove(abs);
    }
    // Refresh thumbnails (mtime/size changed on disk).
    const bool isCurrent = m_frame.ok && QFileInfo(m_frame.path).absoluteFilePath() == abs;
    if (isCurrent) {
        const int idx = m_currentIndex;
        m_filmstrip->setFiles(m_files, idx);
        showFrame(idx, true); // reload the freshly overwritten pixels, neutral edits
    } else {
        m_filmstrip->setFiles(m_files, m_currentIndex);
    }
}

// ===========================================================================
// Toast / keyboard
// ===========================================================================

void MainWindow::showToast(const QString& message, int msec)
{
    if (!m_toastLabel)
        return;
    ++m_toastToken;
    m_toastLabel->setText(message);
    m_toastLabel->setToolTip(message);
    m_toastTimer->start(msec);
}

bool MainWindow::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == this && event->type() == QEvent::WindowDeactivate) {
        if (m_compareHeld) {
            m_compareHeld = false;
            updateCompareView();
        }
    }

    const QEvent::Type type = event->type();
    if (type != QEvent::KeyPress && type != QEvent::KeyRelease)
        return QMainWindow::eventFilter(watched, event);
    if (QApplication::activeWindow() != this || QApplication::activeModalWidget() || QApplication::activePopupWidget())
        return QMainWindow::eventFilter(watched, event);

    auto* ke = static_cast<QKeyEvent*>(event);
    const int key = ke->key();
    const Qt::KeyboardModifiers mods = ke->modifiers();
    const bool ctrl = mods.testFlag(Qt::ControlModifier);
    const bool alt = mods.testFlag(Qt::AltModifier);
    const bool meta = mods.testFlag(Qt::MetaModifier);
    const bool shift = mods.testFlag(Qt::ShiftModifier);
    const bool autoRepeat = ke->isAutoRepeat();

    if (type == QEvent::KeyRelease) {
        if (key == Qt::Key_Space) {
            if (!autoRepeat && m_compareHeld) {
                setCompareHeld(false);
                return true;
            }
            return false;
        }
        if (key == Qt::Key_Backslash) {
            if (!autoRepeat)
                return true;
            return false;
        }
        return QMainWindow::eventFilter(watched, event);
    }

    // ---- KeyPress ----
    if (key == Qt::Key_Space) {
        if (!autoRepeat)
            setCompareHeld(true);
        return true;
    }
    if (key == Qt::Key_Backslash) {
        if (!autoRepeat)
            toggleCompare();
        return true;
    }
    if (key == Qt::Key_F11) {
        toggleFullScreen();
        return true;
    }
    if (ctrl && !alt && !meta) {
        if (key == Qt::Key_S) {
            if (shift)
                requestOverwrite();
            else
                saveCopy();
            return true;
        }
        if (key == Qt::Key_Z && !shift) {
            undo();
            return true;
        }
        return QMainWindow::eventFilter(watched, event);
    }
    if (ctrl || alt || meta)
        return QMainWindow::eventFilter(watched, event);

    // Do not steal typing from the quality spin box or other text inputs.
    if (isTextInput(QApplication::focusWidget()))
        return QMainWindow::eventFilter(watched, event);

    if (key == Qt::Key_Left) {
        navigateFrame(-1);
        return true;
    }
    if (key == Qt::Key_Right) {
        navigateFrame(+1);
        return true;
    }
    if (key == Qt::Key_PageUp) {
        navigateFrame(-5);
        return true;
    }
    if (key == Qt::Key_PageDown) {
        navigateFrame(+5);
        return true;
    }
    if (!m_frame.ok)
        return QMainWindow::eventFilter(watched, event);

    if (key == Qt::Key_Escape) {
        if (m_cropMode) {
            exitCropMode(false);
            return true;
        }
        if (m_pickMode != ImageCanvas::PickMode::None) {
            setPickMode(ImageCanvas::PickMode::None);
            return true;
        }
        if (m_compareToggled) {
            m_compareToggled = false;
            updateCompareView();
            return true;
        }
        return false;
    }
    if (key == Qt::Key_Return || key == Qt::Key_Enter) {
        if (m_cropMode) {
            exitCropMode(true);
            return true;
        }
        return false;
    }
    if (key == Qt::Key_B && !shift) {
        if (m_bwToggleBtn) {
            m_bwToggleBtn->click();
            return true;
        }
        return false;
    }
    if (key == Qt::Key_C && !shift) {
        if (m_cropMode)
            exitCropMode(true);
        else
            enterCropMode();
        return true;
    }
    if (key == Qt::Key_R) {
        if (!m_cropMode) {
            rotateQuarter(shift ? -1 : +1);
            return true;
        }
        return true;
    }
    if (key == Qt::Key_A && !shift) {
        autoLevels();
        return true;
    }
    if (key == Qt::Key_Z && !shift) {
        if (!m_cropMode)
            m_canvas->toggleFitActual();
        return true;
    }
    if (key == Qt::Key_Delete) {
        deleteCurrentPhoto();
        return true;
    }
    return QMainWindow::eventFilter(watched, event);
}
