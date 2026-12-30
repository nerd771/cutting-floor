// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/exportdialog.h"

#include "ui/touchutils.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QSlider>
#include <QSpinBox>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

namespace {

QLabel* makeFieldLabel(const QString& text, QWidget* parent)
{
    auto* l = new QLabel(text, parent);
    l->setObjectName(QStringLiteral("dialogFieldLabel"));
    l->setMinimumWidth(92);
    l->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    return l;
}

} // namespace

ExportDialog::ExportDialog(const QString& sourcePath, const QSize& fullOutputSize,
                           int defaultJpegQuality, QWidget* parent)
    : QDialog(parent)
    , m_sourcePath(QFileInfo(sourcePath).absoluteFilePath())
    , m_fullSize(fullOutputSize)
{
    setObjectName(QStringLiteral("exportDialog"));
    setWindowTitle(QStringLiteral("Export As — Cutting Floor"));
    setModal(true);
    setMinimumWidth(610);
    setSizeGripEnabled(false);

    m_savedLossyQuality = std::clamp(defaultJpegQuality, 10, 100);

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(24, 20, 24, 20);
    root->setSpacing(14);

    // ---- header ----
    auto* title = new QLabel(QStringLiteral("Export As"), this);
    title->setObjectName(QStringLiteral("dialogTitle"));
    root->addWidget(title);
    auto* subtitle = new QLabel(QStringLiteral("Full-resolution export of %1").arg(QFileInfo(m_sourcePath).fileName()), this);
    subtitle->setObjectName(QStringLiteral("dialogSubtitle"));
    root->addWidget(subtitle);

    // ---- form ----
    auto* form = new QFormLayout;
    form->setContentsMargins(0, 4, 0, 0);
    form->setHorizontalSpacing(14);
    form->setVerticalSpacing(10);
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    form->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);

    m_formatCombo = new QComboBox(this);
    m_formatCombo->setMinimumHeight(28);
    rebuildFormats();
    cf::touch::enableTouchComboBox(m_formatCombo);
    form->addRow(makeFieldLabel(QStringLiteral("Format"), this), m_formatCombo);

    auto* pathRow = new QHBoxLayout;
    pathRow->setContentsMargins(0, 0, 0, 0);
    pathRow->setSpacing(8);
    m_pathEdit = new QLineEdit(this);
    m_pathEdit->setObjectName(QStringLiteral("exportPathEdit"));
    m_pathEdit->setMinimumHeight(28);
    m_pathEdit->setClearButtonEnabled(false);
    m_browseBtn = new QPushButton(QStringLiteral("Browse…"), this);
    m_browseBtn->setMinimumHeight(28);
    m_browseBtn->setCursor(Qt::PointingHandCursor);
    pathRow->addWidget(m_pathEdit, 1);
    pathRow->addWidget(m_browseBtn, 0);
    form->addRow(makeFieldLabel(QStringLiteral("Save to"), this), pathRow);

    auto* quickSizeRow = new QHBoxLayout;
    quickSizeRow->setContentsMargins(0, 0, 0, 0);
    quickSizeRow->setSpacing(6);
    auto makeQuickSizeButton = [this](const QString& text, const QString& tip) {
        auto* b = new QPushButton(text, this);
        b->setObjectName(QStringLiteral("exportQuickButton"));
        b->setCheckable(true);
        b->setAutoExclusive(false);
        b->setFixedHeight(26);
        b->setCursor(Qt::PointingHandCursor);
        b->setToolTip(tip);
        return b;
    };
    m_quickOriginalBtn = makeQuickSizeButton(QStringLiteral("Original"),
                                             QStringLiteral("Keep the full exported resolution"));
    m_quick2048Btn = makeQuickSizeButton(QStringLiteral("2048 px"),
                                         QStringLiteral("Soft smooth downscale — long edge 2048 px (web / sharing)"));
    m_quick1600Btn = makeQuickSizeButton(QStringLiteral("1600 px"),
                                         QStringLiteral("Soft smooth downscale — long edge 1600 px (web / small prints)"));
    quickSizeRow->addWidget(m_quickOriginalBtn, 0);
    quickSizeRow->addWidget(m_quick2048Btn, 0);
    quickSizeRow->addWidget(m_quick1600Btn, 0);
    quickSizeRow->addStretch(1);
    form->addRow(makeFieldLabel(QStringLiteral("Long edge"), this), quickSizeRow);

    m_sizeCombo = new QComboBox(this);
    cf::touch::enableTouchComboBox(m_sizeCombo);
    m_sizeCombo->setMinimumHeight(28);
    updateSizeChoices();
    form->addRow(makeFieldLabel(QStringLiteral("Resolution"), this), m_sizeCombo);

    auto* qualityRow = new QHBoxLayout;
    qualityRow->setContentsMargins(0, 0, 0, 0);
    qualityRow->setSpacing(10);
    m_qualitySlider = new QSlider(Qt::Horizontal, this);
    m_qualitySlider->setRange(10, 100);
    m_qualitySlider->setSingleStep(1);
    m_qualitySlider->setPageStep(5);
    m_qualitySlider->setValue(m_savedLossyQuality);
    m_qualitySpin = new QSpinBox(this);
    m_qualitySpin->setRange(10, 100);
    m_qualitySpin->setValue(m_savedLossyQuality);
    m_qualitySpin->setButtonSymbols(QAbstractSpinBox::NoButtons);
    m_qualitySpin->setAlignment(Qt::AlignCenter);
    m_qualitySpin->setFixedSize(52, 28);
    qualityRow->addWidget(m_qualitySlider, 1);
    qualityRow->addWidget(m_qualitySpin, 0);
    m_qualityCaption = makeFieldLabel(QStringLiteral("Quality"), this);
    form->addRow(m_qualityCaption, qualityRow);

    auto* limitRow = new QHBoxLayout;
    limitRow->setContentsMargins(0, 0, 0, 0);
    limitRow->setSpacing(8);
    m_limitCheck = new QCheckBox(QStringLiteral("Limit to"), this);
    m_limitSpin = new QSpinBox(this);
    m_limitSpin->setRange(30, 50000);
    m_limitSpin->setSingleStep(50);
    m_limitSpin->setValue(500);
    m_limitSpin->setSuffix(QStringLiteral(" KB"));
    m_limitSpin->setButtonSymbols(QAbstractSpinBox::NoButtons);
    m_limitSpin->setAlignment(Qt::AlignCenter);
    m_limitSpin->setMinimumHeight(28);
    m_limitSpin->setMinimumWidth(118);
    m_limitSpin->setToolTip(QStringLiteral("Automatically lower quality (down to 10) to fit under this size. Resize the long edge if even the lowest quality is too large."));
    limitRow->addWidget(m_limitCheck, 0);
    limitRow->addWidget(m_limitSpin, 0);
    limitRow->addStretch(1);
    form->addRow(makeFieldLabel(QStringLiteral("File size"), this), limitRow);

    root->addLayout(form);

    // ---- summary + hints ----
    m_summaryLabel = new QLabel(this);
    m_summaryLabel->setObjectName(QStringLiteral("exportSummary"));
    m_summaryLabel->setWordWrap(true);
    root->addWidget(m_summaryLabel);

    const QString hintText = cf::ImageIO::isDngPath(m_sourcePath)
        ? QStringLiteral("DNG RAW is read-only: export writes a new file (default name_edited.jpg) with metadata preserved and EXIF Orientation reset to 1. Resizing uses smooth downscaling and never upscales.")
        : QStringLiteral("EXIF, IPTC and XMP metadata are preserved and EXIF Orientation is reset to 1. Resizing uses smooth downscaling and never upscales.");
    m_hintLabel = new QLabel(hintText, this);
    m_hintLabel->setObjectName(QStringLiteral("dialogHint"));
    m_hintLabel->setWordWrap(true);
    root->addWidget(m_hintLabel);

    // ---- buttons ----
    auto* buttons = new QHBoxLayout;
    buttons->setContentsMargins(0, 4, 0, 0);
    buttons->setSpacing(8);
    buttons->addStretch(1);
    m_cancelBtn = new QPushButton(QStringLiteral("Cancel"), this);
    m_cancelBtn->setMinimumSize(92, 32);
    m_cancelBtn->setCursor(Qt::PointingHandCursor);
    m_exportBtn = new QPushButton(QStringLiteral("Export"), this);
    m_exportBtn->setObjectName(QStringLiteral("primaryButton"));
    m_exportBtn->setMinimumSize(112, 32);
    m_exportBtn->setCursor(Qt::PointingHandCursor);
    m_exportBtn->setDefault(true);
    buttons->addWidget(m_cancelBtn, 0);
    buttons->addWidget(m_exportBtn, 0);
    root->addLayout(buttons);

    // ---- wiring ----
    connect(m_formatCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &ExportDialog::onFormatChanged);
    connect(m_sizeCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int) {
        updateSummary();
        updateQuickSizeButtons();
    });
    connect(m_quickOriginalBtn, &QPushButton::clicked, this, [this]() { selectLongEdgePreset(0); });
    connect(m_quick2048Btn, &QPushButton::clicked, this, [this]() { selectLongEdgePreset(2048); });
    connect(m_quick1600Btn, &QPushButton::clicked, this, [this]() { selectLongEdgePreset(1600); });
    connect(m_pathEdit, &QLineEdit::textChanged, this, [this](const QString&) { updateSummary(); });
    connect(m_browseBtn, &QPushButton::clicked, this, &ExportDialog::browse);
    connect(m_qualitySlider, &QSlider::valueChanged, this, [this](int v) {
        if (m_updating)
            return;
        m_updating = true;
        m_qualitySpin->setValue(v);
        m_updating = false;
        if (currentIsPng())
            m_savedPngCompression = v;
        else if (currentSupportsLossy())
            m_savedLossyQuality = v;
        updateSummary();
    });
    connect(m_qualitySpin, QOverload<int>::of(&QSpinBox::valueChanged), this, [this](int v) {
        if (m_updating)
            return;
        m_updating = true;
        m_qualitySlider->setValue(v);
        m_updating = false;
        if (currentIsPng())
            m_savedPngCompression = v;
        else if (currentSupportsLossy())
            m_savedLossyQuality = v;
        updateSummary();
    });
    connect(m_limitCheck, &QCheckBox::toggled, this, [this](bool) {
        applyFormatUi(false);
        updateSummary();
    });
    connect(m_limitSpin, QOverload<int>::of(&QSpinBox::valueChanged), this, [this](int) { updateSummary(); });
    connect(m_cancelBtn, &QPushButton::clicked, this, &QDialog::reject);
    connect(m_exportBtn, &QPushButton::clicked, this, &ExportDialog::accept);

    // Initial state: JPEG selected by rebuildFormats() (if available).
    const int startIdx = std::max(0, m_formatCombo->findData(QStringLiteral("jpg")));
    m_formatCombo->setCurrentIndex(startIdx);
    m_lastExt = QStringLiteral("jpg");
    const QString initialPath = suggestedPathForFormat(m_lastExt);
    m_lastSuggestedPath = initialPath;
    m_updating = true;
    m_pathEdit->setText(initialPath);
    m_pathEdit->setCursorPosition(0);
    m_updating = false;
    applyFormatUi(false);
    updateSummary();
    updateQuickSizeButtons();
}

void ExportDialog::rebuildFormats()
{
    m_formats.clear();
    const QStringList writable = cf::ImageIO::writableExportFormats();
    const QStringList order = {QStringLiteral("jpg"), QStringLiteral("png"), QStringLiteral("webp"), QStringLiteral("tif")};
    for (const QString& id : order) {
        if (!writable.contains(id) && !(id == QStringLiteral("tif") && writable.contains(QStringLiteral("tiff"))))
            continue;
        FormatInfo fi;
        fi.id = id;
        fi.ext = cf::ImageIO::defaultExtensionForFormat(id);
        fi.label = QStringLiteral("%1 (.%2)").arg(cf::ImageIO::formatDisplayName(id), fi.ext);
        m_formats.append(fi);
        m_formatCombo->addItem(fi.label, fi.id);
    }
    if (m_formats.isEmpty()) {
        m_formats.append({QStringLiteral("jpg"), QStringLiteral("jpg"), QStringLiteral("JPEG (.jpg)")});
        m_formatCombo->addItem(m_formats.last().label, m_formats.last().id);
    }
}

void ExportDialog::updateSizeChoices()
{
    m_sizeCombo->clear();
    const int fullLong = std::max(m_fullSize.width(), m_fullSize.height());
    m_sizeCombo->addItem(QStringLiteral("Original — %1 × %2 px").arg(m_fullSize.width()).arg(m_fullSize.height()), 0);
    const int presets[] = {3840, 2560, 2048, 1920, 1600, 1280, 1024, 800, 640};
    for (int px : presets) {
        if (fullLong > px)
            m_sizeCombo->addItem(QStringLiteral("Resize long edge to %1 px").arg(px), px);
    }
    m_sizeCombo->setCurrentIndex(0);
    updateQuickSizeButtons();
}

void ExportDialog::updateQuickSizeButtons()
{
    if (!m_sizeCombo)
        return;
    const int current = m_sizeCombo->currentData().toInt();
    const struct {
        QPushButton* button;
        int px;
    } entries[] = {
        {m_quickOriginalBtn, 0},
        {m_quick2048Btn, 2048},
        {m_quick1600Btn, 1600},
    };
    for (const auto& e : entries) {
        if (!e.button)
            continue;
        const int index = e.px == 0 ? 0 : m_sizeCombo->findData(e.px);
        const bool available = e.px == 0 || index >= 0;
        e.button->setEnabled(available);
        if (e.px != 0 && !available) {
            e.button->setToolTip(QStringLiteral("Long edge is already ≤ %1 px — resizing never upscales").arg(e.px));
        }
        QSignalBlocker blocker(e.button);
        e.button->setChecked(available && current == e.px);
    }
}

void ExportDialog::selectLongEdgePreset(int px)
{
    if (!m_sizeCombo)
        return;
    const int index = px == 0 ? 0 : m_sizeCombo->findData(px);
    if (index >= 0)
        m_sizeCombo->setCurrentIndex(index);
    updateQuickSizeButtons();
    updateSummary();
}

QString ExportDialog::currentFormatId() const
{
    const QString id = m_formatCombo ? m_formatCombo->currentData().toString() : QStringLiteral("jpg");
    return cf::ImageIO::defaultExtensionForFormat(id);
}

bool ExportDialog::currentIsPng() const
{
    return currentFormatId() == QStringLiteral("png");
}

bool ExportDialog::currentSupportsLossy() const
{
    const QString id = currentFormatId();
    return id == QStringLiteral("jpg") || id == QStringLiteral("webp");
}

QSize ExportDialog::effectiveOutputSize() const
{
    const int maxLong = m_sizeCombo ? m_sizeCombo->currentData().toInt() : 0;
    const int longEdge = std::max(m_fullSize.width(), m_fullSize.height());
    if (maxLong <= 0 || longEdge <= maxLong || longEdge <= 0)
        return m_fullSize;
    const double scale = double(maxLong) / double(longEdge);
    const int w = std::max(1, int(std::lround(m_fullSize.width() * scale)));
    const int h = std::max(1, int(std::lround(m_fullSize.height() * scale)));
    return QSize(w, h);
}

QString ExportDialog::suggestedPathForFormat(const QString& ext) const
{
    const QFileInfo fi(m_sourcePath);
    QString base = fi.completeBaseName();
    if (!base.endsWith(QStringLiteral("_edited"), Qt::CaseInsensitive))
        base += QStringLiteral("_edited");
    return QDir(fi.absolutePath()).filePath(base + QLatin1Char('.') + ext);
}

void ExportDialog::onFormatChanged(int index)
{
    Q_UNUSED(index);
    const QString ext = currentFormatId();
    if (ext == m_lastExt) {
        applyFormatUi(false);
        updateSummary();
        return;
    }
    // Update the path only when the user has not customised it.
    const QString current = m_pathEdit->text().trimmed();
    if (current.isEmpty() || current == m_lastSuggestedPath) {
        const QString next = suggestedPathForFormat(ext);
        m_updating = true;
        m_pathEdit->setText(next);
        m_pathEdit->setCursorPosition(0);
        m_lastSuggestedPath = next;
        m_updating = false;
    } else {
        const QFileInfo fi(current);
        if (fi.suffix().compare(m_lastExt, Qt::CaseInsensitive) == 0) {
            const QString next = fi.absolutePath() + QLatin1Char('/') + fi.completeBaseName() + QLatin1Char('.') + ext;
            m_updating = true;
            m_pathEdit->setText(next);
            m_pathEdit->setCursorPosition(0);
            m_updating = false;
        }
    }
    m_lastExt = ext;
    applyFormatUi(true);
    updateSummary();
}

void ExportDialog::applyFormatUi(bool keepNonPngQuality)
{
    const bool png = currentIsPng();
    const bool lossy = currentSupportsLossy();
    const QSignalBlocker b1(m_qualitySlider);
    const QSignalBlocker b2(m_qualitySpin);
    const QSignalBlocker b3(m_limitCheck);
    const QSignalBlocker b4(m_limitSpin);

    Q_UNUSED(keepNonPngQuality);
    if (png) {
        m_qualityCaption->setText(QStringLiteral("Compression"));
        m_qualitySlider->setRange(0, 9);
        m_qualitySpin->setRange(0, 9);
        m_qualitySlider->setPageStep(1);
        const int value = std::clamp(m_savedPngCompression, 0, 9);
        m_qualitySlider->setValue(value);
        m_qualitySpin->setValue(value);
        m_qualitySlider->setToolTip(QStringLiteral("PNG deflate level: 0 = fastest, 9 = smallest file (lossless)"));
        m_qualitySpin->setToolTip(QStringLiteral("PNG compression level 0–9 (lossless)"));
    } else {
        m_qualityCaption->setText(QStringLiteral("Quality"));
        const int value = std::clamp(m_savedLossyQuality, 10, 100);
        m_qualitySlider->setRange(10, 100);
        m_qualitySpin->setRange(10, 100);
        m_qualitySlider->setPageStep(5);
        m_qualitySlider->setValue(value);
        m_qualitySpin->setValue(value);
        m_qualitySlider->setToolTip(QStringLiteral("Encoding quality (10–100)"));
        m_qualitySpin->setToolTip(QStringLiteral("Encoding quality (10–100)"));
    }

    const bool targetAvailable = lossy;
    if (!targetAvailable && m_limitCheck->isChecked())
        m_limitCheck->setChecked(false);
    m_limitCheck->setEnabled(targetAvailable);
    m_limitSpin->setEnabled(targetAvailable && m_limitCheck->isChecked());
    const bool qualityEnabled = !(targetAvailable && m_limitCheck->isChecked());
    m_qualitySlider->setEnabled(qualityEnabled);
    m_qualitySpin->setEnabled(qualityEnabled);
    m_qualityCaption->setEnabled(true);

    if (targetAvailable) {
        m_limitCheck->setText(QStringLiteral("Limit to"));
        m_limitCheck->setToolTip(QStringLiteral("Automatically lower encoding quality (down to 10) to fit under the chosen size."));
    } else if (png) {
        m_limitCheck->setText(QStringLiteral("PNG is lossless"));
        m_limitCheck->setToolTip(QStringLiteral("Use a lower Resolution or a higher Compression level to reduce PNG size."));
    } else {
        m_limitCheck->setText(QStringLiteral("Lossless format"));
        m_limitCheck->setToolTip(QStringLiteral("Use a lower Resolution to reduce size."));
    }

    m_exportBtn->setEnabled(true);
    updateSummary();
}

void ExportDialog::updateSummary()
{
    if (!m_summaryLabel)
        return;
    const QString fmt = cf::ImageIO::formatDisplayName(currentFormatId());
    const QSize out = effectiveOutputSize();
    QString mode;
    if (currentIsPng()) {
        mode = QStringLiteral("compression level %1 (lossless)").arg(m_qualitySlider->value());
    } else if (currentFormatId() == QStringLiteral("webp")) {
        if (m_limitCheck->isEnabled() && m_limitCheck->isChecked())
            mode = QStringLiteral("auto quality from %1 to fit ≤ %2 KB").arg(m_qualitySlider->value()).arg(m_limitSpin->value());
        else
            mode = QStringLiteral("quality %1").arg(m_qualitySlider->value());
    } else if (currentFormatId() == QStringLiteral("tif")) {
        mode = QStringLiteral("uncompressed lossless");
    } else {
        if (m_limitCheck->isEnabled() && m_limitCheck->isChecked())
            mode = QStringLiteral("auto quality from %1 to fit ≤ %2 KB").arg(m_qualitySlider->value()).arg(m_limitSpin->value());
        else
            mode = QStringLiteral("quality %1").arg(m_qualitySlider->value());
    }
    m_summaryLabel->setText(QStringLiteral("Output: %1  ·  %2 × %3 px  ·  %4").arg(fmt).arg(out.width()).arg(out.height()).arg(mode));
}

void ExportDialog::browse()
{
    const QString ext = currentFormatId();
    const QString filter = QStringLiteral("%1 (*.%2);;All files (*)").arg(cf::ImageIO::formatDisplayName(ext), ext);
    QString start = m_pathEdit->text().trimmed();
    if (start.isEmpty())
        start = suggestedPathForFormat(ext);
    QString chosen = QFileDialog::getSaveFileName(this, QStringLiteral("Export As"), start, filter);
    if (chosen.isEmpty())
        return;
    QFileInfo fi(chosen);
    if (fi.suffix().isEmpty())
        chosen += QLatin1Char('.') + ext;
    m_updating = true;
    m_pathEdit->setText(chosen);
    m_updating = false;
    updateSummary();
}

QString ExportDialog::outputPath() const
{
    return m_pathEdit ? m_pathEdit->text().trimmed() : QString();
}

cf::ExportOptions ExportDialog::options() const
{
    cf::ExportOptions o;
    o.format = currentFormatId();
    if (currentIsPng()) {
        o.quality = 0;
        o.compression = m_qualitySlider->value();
    } else if (currentFormatId() == QStringLiteral("tif")) {
        o.quality = 0;
        o.compression = -1;
    } else {
        o.quality = m_qualitySlider->value();
        o.compression = -1;
    }
    o.maxLongEdge = m_sizeCombo->currentData().toInt();
    o.targetSizeKb = (currentSupportsLossy() && m_limitCheck->isChecked()) ? m_limitSpin->value() : 0;
    return o;
}

void ExportDialog::accept()
{
    const QString ext = currentFormatId();
    QString path = m_pathEdit->text().trimmed();
    if (path.isEmpty()) {
        m_hintLabel->setText(QStringLiteral("Please choose a destination file."));
        m_pathEdit->setFocus();
        return;
    }
    QFileInfo fi(path);
    const QFileInfo src(m_sourcePath);
    if (fi.absoluteFilePath() == src.absoluteFilePath()) {
        m_hintLabel->setText(cf::ImageIO::isDngPath(m_sourcePath)
            ? QStringLiteral("RAW files are read-only — choose a JPEG/PNG name.")
            : QStringLiteral("That is the original file. Choose another name, or use Overwrite to replace the original."));
        m_pathEdit->setFocus();
        m_pathEdit->selectAll();
        return;
    }
    const QFileInfo dirInfo(fi.absolutePath());
    if (!dirInfo.exists() || !dirInfo.isDir()) {
        m_hintLabel->setText(QStringLiteral("The destination folder does not exist: %1").arg(fi.absolutePath()));
        m_pathEdit->setFocus();
        return;
    }
    if (fi.suffix().compare(ext, Qt::CaseInsensitive) != 0) {
        QString base = fi.absolutePath() + QLatin1Char('/') + fi.fileName();
        const int dot = base.lastIndexOf(QLatin1Char('.'));
        if (dot > fi.absolutePath().size() + 1)
            base.truncate(dot);
        path = base + QLatin1Char('.') + ext;
        fi = QFileInfo(path);
        m_pathEdit->setText(path);
    }
    if (fi.exists()) {
        const auto answer = QMessageBox::question(
            this, QStringLiteral("Replace existing file?"),
            QStringLiteral("\"%1\" already exists.\n\nReplace it with the exported image?").arg(fi.fileName()),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (answer != QMessageBox::Yes)
            return;
    }
    QDialog::accept();
}
