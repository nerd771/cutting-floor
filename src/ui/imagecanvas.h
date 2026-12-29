// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QColor>
#include <QImage>
#include <QPixmap>
#include <QRect>
#include <QRectF>
#include <QWidget>

class ImageCanvas : public QWidget {
    Q_OBJECT
public:
    enum class PickMode { None, WhiteBalance, BlackPoint, WhitePoint, Level };

    explicit ImageCanvas(QWidget* parent = nullptr);

    // Base image buffer (bounded proxy preview) mapped onto the full document
    // coordinate space `documentSize` (oriented/cropped original pixels).
    void setImage(const QImage& image);
    void setImage(const QImage& image, const QSize& documentSize);
    // Optional sharp full-resolution ROI overlay in document pixel coordinates.
    void setDetailImage(const QImage& detail, const QRect& documentRect);
    bool hasDetailImage() const { return m_detailValid; }
    QSize imageSize() const { return m_image.size(); }
    QSize documentSize() const { return m_documentSize; }
    bool hasImage() const { return !m_image.isNull(); }
    void setPlaceholderText(const QString& text);
    void resetView();

    void setFitMode();
    void setActualSize();
    void toggleFitActual();
    bool isFitMode() const { return m_fitMode; }
    // Physical screen pixels per original document pixel (1.0 == 100%).
    double physicalScale() const;
    double currentScale() const { return physicalScale(); }
    double zoomPercent() const { return physicalScale() * 100.0; }
    QRect visibleDocumentRect() const;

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
    void viewChanged();
    void colorPicked(const QColor& displayedColor, double nx, double ny);
    // Emitted when the user finishes drawing a straighten/horizon reference
    // line on the photo (normalised image coordinates + angle in degrees,
    // positive = line descends to the right).
    void levelLinePicked(const QPointF& startNorm, const QPointF& endNorm, double angleDegrees);
    void cropChanged();
    void cropCommittedByDoubleClick();

protected:
    bool event(QEvent* event) override;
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

    double deviceScale() const;
    double fitPhysicalScale() const;
    double logicalScale() const;
    QRectF imageRect() const;
    QRectF documentRectToWidget(const QRectF& documentRect) const;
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
    void logMouseEvent(const char* what, const QMouseEvent* event) const;

    QImage m_image;
    QSize m_documentSize;
    QImage m_detailImage;
    QRect m_detailDocRect;
    bool m_detailValid = false;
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
    bool m_cropButtonDown = false;
    bool m_debugInput = false;
    bool m_dragMoved = false;
    Handle m_dragHandle = Handle::None;
    Handle m_hoverHandle = Handle::None;
    QRectF m_dragStartRect;
    QPointF m_pressNorm;
    QPointF m_pressWidgetPos;
};
