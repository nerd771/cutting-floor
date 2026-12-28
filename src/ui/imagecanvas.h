// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QColor>
#include <QImage>
#include <QPixmap>
#include <QRectF>
#include <QWidget>

class ImageCanvas : public QWidget {
    Q_OBJECT
public:
    enum class PickMode { None, WhiteBalance, BlackPoint, WhitePoint, Level };

    explicit ImageCanvas(QWidget* parent = nullptr);

    void setImage(const QImage& image);
    void setPlaceholderText(const QString& text);
    void resetView();
    QSize imageSize() const { return m_image.size(); }
    bool hasImage() const { return !m_image.isNull(); }

    void setFitMode();
    void setActualSize();
    void toggleFitActual();
    bool isFitMode() const { return m_fitMode; }
    double currentScale() const;
    double zoomPercent() const { return currentScale() * 100.0; }

    void setCropMode(bool enabled, const QRectF& currentCropNormalized = QRectF(0.0, 0.0, 1.0, 1.0));
    bool isCropMode() const { return m_cropMode; }
    void setCropAspect(double aspect); // 0 = free, otherwise pixel W/H
    double cropAspect() const { return m_cropAspect; }
    void resetCropRect();
    QRectF cropRectNormalized() const;

    void setGridVisible(bool visible);
    bool isGridVisible() const { return m_gridVisible; }
    void setPickMode(PickMode mode);
    PickMode pickMode() const { return m_pickMode; }

signals:
    void zoomChanged(double percent, bool fit);
    void colorPicked(const QColor& displayedColor, double nx, double ny);
    // Emitted when the user finishes drawing a straighten/horizon reference
    // line on the photo (normalised image coordinates + angle in degrees,
    // positive = line descends to the right).
    void levelLinePicked(const QPointF& startNorm, const QPointF& endNorm, double angleDegrees);
    void cropChanged();
    void cropCommittedByDoubleClick();

protected:
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void leaveEvent(QEvent* event) override;

private:
    enum class Handle { None, Move, NewRect, TopLeft, Top, TopRight, Right, BottomRight, Bottom, BottomLeft, Left };

    double fitScale() const;
    QRectF imageRect() const;
    QPointF widgetToImage(const QPointF& pos) const;
    void clampCenter();
    void notifyZoom();
    QRectF screenCropRect() const;
    QRectF normToScreen(const QRectF& norm) const;
    QRectF screenToNorm(const QRectF& screen) const;
    Handle handleAt(const QPointF& widgetPos) const;
    void updateHoverCursor(const QPointF& widgetPos);
    void applyCropResize(const QPointF& posNorm);
    QRectF rectFromAnchor(const QPointF& anchor, const QPointF& pos, double aspect, double minW, double minH) const;
    QRectF fitLargestCentered(double aspect, const QPointF& around) const;
    void drawThirds(QPainter& p, const QRectF& r, int alpha) const;

    QImage m_image;
    mutable QPixmap m_scaledBackdrop;
    mutable qint64 m_scaledBackdropKey = 0;
    mutable QSize m_scaledBackdropSize;
    mutable bool m_scaledBackdropValid = false;
    QString m_placeholder = QStringLiteral("No photo");

    bool m_fitMode = true;
    double m_zoom = 1.0; // 1.0 = 100%
    QPointF m_center;    // image coordinates currently at the viewport centre

    bool m_cropMode = false;
    QRectF m_cropNorm{0.0, 0.0, 1.0, 1.0};
    double m_cropAspect = 0.0;
    bool m_gridVisible = false;
    bool m_gridSticky = false; // crop mode always shows the grid

    PickMode m_pickMode = PickMode::None;
    bool m_levelDragging = false;
    QPointF m_levelStartNorm;
    QPointF m_levelCurrentNorm;
    QPointF m_levelStartWidget;
    QPointF m_levelCurrentWidget;

    bool m_panning = false;
    QPointF m_lastPanPos;

    bool m_draggingCrop = false;
    bool m_dragMoved = false;
    Handle m_dragHandle = Handle::None;
    Handle m_hoverHandle = Handle::None;
    QRectF m_dragStartRect;
    QPointF m_pressNorm;
    QPointF m_pressWidgetPos;
};
