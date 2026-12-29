// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/imageio.h"

#include <QDialog>
#include <QList>
#include <QSize>
#include <QString>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QSlider;
class QSpinBox;

// Detailed "Export As" dialog: format (JPEG / PNG / WebP / TIFF when available),
// destination path, long-edge resize, quality or PNG compression level and an
// optional target file size (JPEG / WebP auto quality fitting).
class ExportDialog : public QDialog {
    Q_OBJECT
public:
    ExportDialog(const QString& sourcePath, const QSize& fullOutputSize,
                 int defaultJpegQuality, QWidget* parent = nullptr);

    QString outputPath() const;
    cf::ExportOptions options() const;

    void accept() override;

private:
    struct FormatInfo {
        QString id;    // "jpg", "png", "webp", "tif"
        QString ext;   // "jpg", "png", "webp", "tif"
        QString label; // "JPEG (.jpg)"
    };

    void rebuildFormats();
    void onFormatChanged(int index);
    void applyFormatUi(bool keepNonPngQuality);
    void updateSummary();
    void updateSizeChoices();
    void updateQuickSizeButtons();
    void selectLongEdgePreset(int px);
    void browse();
    QString suggestedPathForFormat(const QString& ext) const;
    QString currentFormatId() const;
    bool currentIsPng() const;
    bool currentSupportsLossy() const;
    QSize effectiveOutputSize() const;

    QString m_sourcePath;
    QSize m_fullSize;
    QList<FormatInfo> m_formats;
    QString m_lastSuggestedPath;
    QString m_lastExt = QStringLiteral("jpg");
    int m_savedLossyQuality = 100;
    int m_savedPngCompression = 6;
    bool m_updating = false;

    QComboBox* m_formatCombo = nullptr;
    QPushButton* m_quickOriginalBtn = nullptr;
    QPushButton* m_quick2048Btn = nullptr;
    QPushButton* m_quick1600Btn = nullptr;
    QComboBox* m_sizeCombo = nullptr;
    QLineEdit* m_pathEdit = nullptr;
    QPushButton* m_browseBtn = nullptr;
    QLabel* m_qualityCaption = nullptr;
    QSlider* m_qualitySlider = nullptr;
    QSpinBox* m_qualitySpin = nullptr;
    QCheckBox* m_limitCheck = nullptr;
    QSpinBox* m_limitSpin = nullptr;
    QLabel* m_summaryLabel = nullptr;
    QLabel* m_hintLabel = nullptr;
    QPushButton* m_exportBtn = nullptr;
    QPushButton* m_cancelBtn = nullptr;
};
