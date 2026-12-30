// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QEvent>
#include <QEventPoint>
#include <QList>
#include <QPointF>
#include <QSizeF>
#include <QString>
#include <Qt>

class QAbstractScrollArea;
class QComboBox;
class QMouseEvent;
class QTouchEvent;
class QWidget;

namespace cf::touch {

// Enables touchscreen + touchpad friendly inertial scrolling on an existing
// QAbstractScrollArea using Qt's event-driven QScroller. TouchGesture is used
// (never LeftMouseButtonGesture) so mouse/TrackPoint clicks and drags keep
// their normal behavior. No periodic timers are created.
void enableTouchScroll(QAbstractScrollArea* area, Qt::Orientations orientations);
// Installed automatically by enableTouchScroll() for QScrollArea widgets:
// arbitrates touch on QSliders (horizontal drag / 120 ms hold -> slider;
// vertical drag -> untouched value + panel scroll), synthesizes taps for
// compact child controls and handles TouchCancel. Exposed for tests.
void enableTouchSliderArbiter(QAbstractScrollArea* area);
// Touch-friendly combo popup list (ScrollPerPixel + TouchGesture).
void enableTouchComboBox(QComboBox* combo);
void setTouchScrollDragStart(QAbstractScrollArea* area, int pixels);
void pauseTouchScroll(QAbstractScrollArea* area);
void resumeTouchScroll(QAbstractScrollArea* area);
bool isTouchScrollPaused(const QAbstractScrollArea* area);
QAbstractScrollArea* enclosingScrollArea(QWidget* widget);

// Input diagnostics: enabled only with CF_DEBUG_INPUT=1/true.
bool inputDebugEnabled();
void logTouch(const char* widget, const QTouchEvent* event, const char* gestureState,
              const char* detail = nullptr);

// Returns true only for mouse events synthesized from a touch sequence.
bool isSynthesizedMouse(const QMouseEvent* event);
bool isSynthesizedMouse(const QEvent* event);

// Active (non-released) points from a touch event.
QList<QEventPoint> activePoints(const QTouchEvent* event);

// ---------------------------------------------------------------------------
// Pure, unit-testable gesture math / classifiers
// ---------------------------------------------------------------------------

enum class SliderDragDecision {
    Undecided,
    Horizontal,
    VerticalScroll
};

// A finger starting on a slider must move clearly vertically before it is
// handed to the enclosing panel scroller; clearly horizontal movement (or an
// intentional ~120 ms hold) adjusts the slider.
SliderDragDecision classifySliderTouch(const QPointF& delta, double dragStartPx = 10.0,
                                      double verticalRatio = 1.3, qint64 heldMs = 0,
                                      qint64 holdMs = 120);

// Horizontal swipe in Fit mode. Returns +1 for previous/next per caller
// direction convention: negative dx (swipe left) => +1 (next frame),
// positive dx (swipe right) => -1 (previous frame), 0 = no navigation.
int classifyFitSwipe(double dx, double dy, double minDistance = 90.0,
                     double horizontalRatio = 1.5);

struct PinchTransformInput {
    QSizeF viewportSize;
    QSizeF documentSize;
    double dpr = 1.0;
    double startPhysicalZoom = 1.0;
    double minPhysicalZoom = 0.05;
    double maxPhysicalZoom = 8.0;
    QPointF startCenterDoc;
    QPointF startMid;
    double startDistance = 1.0;
};

struct PinchTransformState {
    QSizeF viewportSize;
    QSizeF documentSize;
    double dpr = 1.0;
    double startPhysicalZoom = 1.0;
    double minPhysicalZoom = 0.05;
    double maxPhysicalZoom = 8.0;
    double startDistance = 1.0;
    QPointF anchorDoc;
};

struct PinchTransformResult {
    double physicalZoom = 1.0;
    bool fitMode = false;
    QPointF centerDoc;
};

QPointF clampedDocumentCenter(const QPointF& center, const QSizeF& documentSize,
                              const QSizeF& viewportSize, double logicalScale);
QPointF anchoredDocumentCenter(const QPointF& anchorDoc, const QPointF& widgetPos,
                               const QSizeF& viewportSize, double logicalScale);

PinchTransformState beginPinch(const PinchTransformInput& input);
PinchTransformResult updatePinch(const PinchTransformState& state,
                                 const QPointF& currentMid, double currentDistance);

// Hysteresis for pinch-to-COLUMNS on TABLE: one step per 1.25x spread or
// 0.80x pinch-in relative to the previous trigger, preventing jitter.
class PinchStepHysteresis {
public:
    void reset(double distance);
    bool started() const { return m_anchor > 0.0; }
    // Returns +1 for spread (zoom-in -> fewer columns), -1 for pinch-in
    // (zoom-out -> more columns), 0 for no step / hysteresis dead-band.
    int update(double distance, double spreadThreshold = 1.25, double pinchThreshold = 0.80);

private:
    double m_anchor = 0.0;
};

} // namespace cf::touch
