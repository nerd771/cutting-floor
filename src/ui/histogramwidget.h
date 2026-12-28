// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QWidget>

#include "engine/histogramdata.h"

// Compact RGB + luma histogram for the left panel.
//
// Painted on pure black with a 1px hairline frame, additive R/G/B channel
// fills and a thin luma outline. Clipping spikes in bins 0 and 255 are
// excluded from peak detection (then clamped) so they cannot flatten the
// curve. Fixed vertical size policy: 72px preferred, 64px minimum.
class HistogramWidget : public QWidget {
    Q_OBJECT
public:
    explicit HistogramWidget(QWidget* parent = nullptr);

    void setHistogram(const cf::HistogramData& data);
    void clear();

    QSize sizeHint() const override;
    QSize minimumSizeHint() const override;

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    cf::HistogramData m_data;
};
