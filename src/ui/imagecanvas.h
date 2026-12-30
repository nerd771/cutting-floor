// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui/touchutils.h"

#include <QColor>
#include <QElapsedTimer>
#include <QImage>
#include <QPixmap>
#include <QRect>
#include <QRectF>
#include <QWidget>

class QTimer;
class QTouchEvent;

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
    // Keeps the stored crop rectangle in sync even while Crop is not active.
    void setCropRectNormalized(const QRectF& crop);
    QRectF cropRectNormalized() const;

    void setGridVisible(bool visible);
    bool isGridVisible() const { return m_gridVisible; }
    void setPickMode(PickMode mode);
    PickMode pickMode() const { return m_pickMode; }

    // Touch gesture state (also used by MainWindow / headless tests).
    bool isTouchActive() const { return m_touchActive; }
    bool isPinching() const { return m_touchPinching; }
    bool isCropTouchDragging() const { return m_touchCropDragging; }
    bool isBeforeAfterTouchActive() const { return m_touchBeforeAfterActive; }
    bool isTouchTransforming() const { return m_touchTransformActive; }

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
    // Touch extensions: Fit-mode horizontal swipe (+1 next, -1 previous),
    // temporary long-press before/after hold, and touch transform settle for
    // deferred full-resolution ROI loading.
    void swipeNavigate(int direction);
    void beforeAfterHoldChanged(bool held);
    void touchInteractionSettled();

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
    Handle handleAt(const QPointF& widgetPos, bool touchInput = false) const;
    // Shared hit-test priority for mouse/TrackPoint and touch:
    // corners -> sides -> move -> new rect.
    Handle resolveCropPressHandle(const QPointF& widgetPos, bool touchInput) const;
    bool shouldIgnoreSynthesizedMouse(const QMouseEvent* event) const;
    void handleTouchEvent(QTouchEvent* event);
    void beginTouchPinch(const QList<QEventPoint>& points);
    void updateTouchPinch(const QList<QEventPoint>& points);
    void cancelTouchCropDrag();
    void resetTouchState(bool cancelCropDrag);
    void finishTouchTransform();
    void setTouchBeforeAfter(bool active);
    void zoomToActualAt(const QPointF& widgetPos);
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

    // ---- touch / multi-touch ----
    enum class TouchMode { None, SingleSwipeCandidate, SinglePan, Pinch, Blocked };
    bool m_touchActive = false;
    int m_touchPointCount = 0;
    int m_touchPrimaryId = -1;
    TouchMode m_touchMode = TouchMode::None;
    bool m_touchPinching = false;
    bool m_touchCropDragging = false;
    bool m_touchCropMoved = false;
    bool m_touchBeforeAfterActive = false;
    bool m_touchTransformActive = false;
    bool m_touchFastPreview = false;
    bool m_touchHoldConsumed = false;
    bool m_touchTapEligible = false;
    bool m_touchSwipeRecording = false;
    QPointF m_touchStartPos;
    QPointF m_touchLastPos;
    QPointF m_touchPanLastPos;
    QPointF m_touchPressNorm;
    QPointF m_touchPressWidgetPos;
    QRectF m_touchDragStartRect;
    Handle m_touchDragHandle = Handle::None;
    cf::touch::PinchTransformState m_pinchState;
    QTimer* m_touchLongPressTimer = nullptr;
    QTimer* m_touchSettleTimer = nullptr;
    qint64 m_lastTouchTapMs = -1;
    QPointF m_lastTouchTapPos;
    QElapsedTimer m_touchClock;
};
