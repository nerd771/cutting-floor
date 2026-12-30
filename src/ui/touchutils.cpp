// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/touchutils.h"

#include <QAbstractScrollArea>
#include <QAbstractItemView>
#include <QApplication>
#include <QPointer>
#include <QByteArray>
#include <QComboBox>
#include <QElapsedTimer>
#include <QLineF>
#include <QMouseEvent>
#include <QScroller>
#include <QScrollerProperties>
#include <QScrollArea>
#include <QScrollBar>
#include <QSlider>
#include <QStyle>
#include <QStyleOptionSlider>
#include <QTimer>
#include <QTouchEvent>
#include <QTreeView>
#include <QWidget>

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace cf::touch {

namespace {

constexpr const char* kPropOrientations = "cfTouchScrollOrientations";
constexpr const char* kPropDragStartPx = "cfTouchScrollDragStartPx";
constexpr const char* kPropPaused = "cfTouchScrollPaused";

QString eventName(QEvent::Type type)
{
    switch (type) {
    case QEvent::TouchBegin: return QStringLiteral("TouchBegin");
    case QEvent::TouchUpdate: return QStringLiteral("TouchUpdate");
    case QEvent::TouchEnd: return QStringLiteral("TouchEnd");
    case QEvent::TouchCancel: return QStringLiteral("TouchCancel");
    default: return QString::number(int(type));
    }
}

QString pointStateName(QEventPoint::State state)
{
    switch (state) {
    case QEventPoint::Pressed: return QStringLiteral("Pressed");
    case QEventPoint::Updated: return QStringLiteral("Updated");
    case QEventPoint::Stationary: return QStringLiteral("Stationary");
    case QEventPoint::Released: return QStringLiteral("Released");
    default: return QStringLiteral("Unknown");
    }
}

} // namespace

bool inputDebugEnabled()
{
    const QByteArray dbg = qgetenv("CF_DEBUG_INPUT");
    return dbg == "1" || dbg.compare("true", Qt::CaseInsensitive) == 0;
}

void logTouch(const char* widget, const QTouchEvent* event, const char* gestureState,
              const char* detail)
{
    if (!event || !inputDebugEnabled())
        return;
    const QInputDevice* dev = event->device();
    const QByteArray devName = dev ? dev->name().toUtf8() : QByteArray("none");
    std::fprintf(stderr,
                 "[cf-input] touch widget=%s type=%s pointCount=%d device=%s gestureState=%s",
                 widget ? widget : "?", eventName(event->type()).toUtf8().constData(),
                 int(event->pointCount()), devName.constData(),
                 gestureState ? gestureState : "none");
    for (const QEventPoint& pt : event->points()) {
        std::fprintf(stderr, " [id=%d state=%s pos=%.1f,%.1f]",
                     pt.id(), pointStateName(pt.state()).toUtf8().constData(),
                     pt.position().x(), pt.position().y());
    }
    if (detail && *detail)
        std::fprintf(stderr, " %s", detail);
    std::fprintf(stderr, "\n");
    std::fflush(stderr);
}

bool isSynthesizedMouse(const QMouseEvent* event)
{
    if (!event)
        return false;
    return event->source() == Qt::MouseEventSynthesizedByQt
        || event->source() == Qt::MouseEventSynthesizedBySystem;
}

bool isSynthesizedMouse(const QEvent* event)
{
    if (!event)
        return false;
    switch (event->type()) {
    case QEvent::MouseButtonPress:
    case QEvent::MouseButtonRelease:
    case QEvent::MouseButtonDblClick:
    case QEvent::MouseMove:
        return isSynthesizedMouse(static_cast<const QMouseEvent*>(event));
    default:
        return false;
    }
}

QList<QEventPoint> activePoints(const QTouchEvent* event)
{
    QList<QEventPoint> out;
    if (!event)
        return out;
    out.reserve(event->pointCount());
    for (const QEventPoint& pt : event->points()) {
        if (pt.state() != QEventPoint::Released)
            out.append(pt);
    }
    return out;
}

void configureScroller(QAbstractScrollArea* area, int dragStartPx)
{
    if (!area || !area->viewport())
        return;
    QWidget* vp = area->viewport();
    QScroller* sc = QScroller::scroller(vp);
    if (!sc)
        return;
    const double ppm = std::max(1.0, sc->pixelPerMeter().x());
    QScrollerProperties props = sc->scrollerProperties();
    props.setScrollMetric(QScrollerProperties::HorizontalOvershootPolicy,
                          QScrollerProperties::OvershootAlwaysOff);
    props.setScrollMetric(QScrollerProperties::VerticalOvershootPolicy,
                          QScrollerProperties::OvershootAlwaysOff);
    props.setScrollMetric(QScrollerProperties::OvershootDragResistanceFactor, 0.0);
    props.setScrollMetric(QScrollerProperties::OvershootDragDistanceFactor, 0.0);
    props.setScrollMetric(QScrollerProperties::OvershootScrollDistanceFactor, 0.0);
    props.setScrollMetric(QScrollerProperties::OvershootScrollTime, 0.0);
    // QScroller expresses DragStartDistance in metres (screen physical units).
    props.setScrollMetric(QScrollerProperties::DragStartDistance,
                          std::max(1, dragStartPx) / ppm);
    props.setScrollMetric(QScrollerProperties::DecelerationFactor, 0.135);
    props.setScrollMetric(QScrollerProperties::DragVelocitySmoothingFactor, 0.6);
    props.setScrollMetric(QScrollerProperties::MinimumVelocity, 0.02);
    props.setScrollMetric(QScrollerProperties::MaximumVelocity, 0.65);
    props.setScrollMetric(QScrollerProperties::AxisLockThreshold, 0.32);
    props.setScrollMetric(QScrollerProperties::FrameRate, QScrollerProperties::Fps60);
    sc->setScrollerProperties(props);
    vp->setProperty("cfTouchDragStartResolvedPx",
                    int(std::lround(props.scrollMetric(QScrollerProperties::DragStartDistance)
                                        .toDouble() * ppm)));
}

namespace {

class ScrollTouchArbiter : public QObject {
public:
    explicit ScrollTouchArbiter(QAbstractScrollArea* area)
        : QObject(area->viewport()), m_area(area), m_viewport(area->viewport())
    {
        m_clock.start();
        m_holdTimer = new QTimer(this);
        m_holdTimer->setSingleShot(true);
        m_holdTimer->setInterval(120);
        connect(m_holdTimer, &QTimer::timeout, this, [this]() {
            if (!m_active || !m_onSlider || m_horizontal || m_vertical || !m_slider)
                return;
            if (QLineF(m_last, m_start).length() >= 10.0)
                return;
            beginHorizontal();
        });
        m_viewport->installEventFilter(this);
    }

protected:
    bool eventFilter(QObject* watched, QEvent* event) override
    {
        if (watched != m_viewport)
            return false;
        const QEvent::Type type = event->type();
        if (type != QEvent::TouchBegin && type != QEvent::TouchUpdate
            && type != QEvent::TouchEnd && type != QEvent::TouchCancel)
            return false;
        auto* te = static_cast<QTouchEvent*>(event);
        event->accept();
        const QList<QEventPoint> active = activePoints(te);
        if (inputDebugEnabled()) {
            const char* gs = m_horizontal ? "slider"
                : (m_vertical ? "verticalScroll" : (m_onSlider ? "sliderPending" : "scrollAreaTap"));
            logTouch("scrollArea", te, gs);
        }

        if (type == QEvent::TouchCancel) {
            if (m_horizontal)
                resetSlider(true);
            else if (m_vertical) {
                if (m_forwardScroller)
                    m_forwardScroller->stop();
                restoreGesture();
                clearGesture();
            } else {
                clearGesture();
            }
            return true;
        }

        if (type == QEvent::TouchBegin) {
            if (active.isEmpty())
                return true;
            clearGesture();
            m_active = true;
            m_points = int(active.size());
            m_primaryId = active.first().id();
            m_start = active.first().position();
            m_last = m_start;
            m_startMs = m_clock.elapsed();
            m_moved = false;
            m_slider = active.size() == 1 ? sliderAt(m_start) : nullptr;
            m_onSlider = !m_slider.isNull();
            if (m_onSlider) {
                m_startValue = m_slider->value();
                if (QScroller* sc = QScroller::scroller(m_viewport)) {
                    if (sc->state() == QScroller::Scrolling)
                        sc->stop();
                }
                if (m_holdTimer)
                    m_holdTimer->start();
            }
            // Accept so TouchUpdate/TouchEnd keep arriving; QScroller's
            // application-level TouchGesture recognizer still drives inertia.
            return true;
        }

        if (!m_active)
            return true;

        if (type == QEvent::TouchUpdate) {
            m_points = int(active.size());
            if (active.size() >= 2) {
                // Multi-touch: cancel any pending slider drag safely and let
                // the scroller handle the remaining gesture.
                if (m_horizontal)
                    resetSlider(true);
                else
                    clearGesture();
                return true;
            }
            if (active.isEmpty())
                return true;
            const QPointF pos = active.first().position();
            m_last = pos;
            const QPointF delta = pos - m_start;
            const double moved = QLineF(pos, m_start).length();
            if (moved > 10.0)
                m_moved = true;
            if (!m_onSlider || !m_slider)
                return true;
            if (m_horizontal) {
                applySliderDelta(delta.x());
                return true;
            }
            if (m_vertical) {
                if (m_forwardScroller)
                    m_forwardScroller->handleInput(QScroller::InputMove, pos, m_clock.elapsed());
                return true;
            }
            const qint64 held = m_clock.elapsed() - m_startMs;
            const SliderDragDecision decision =
                classifySliderTouch(delta, 10.0, 1.3, held, 120);
            if (decision == SliderDragDecision::VerticalScroll) {
                if (m_holdTimer)
                    m_holdTimer->stop();
                m_vertical = true;
                if (m_slider->value() != m_startValue)
                    m_slider->setValue(m_startValue);
                // QSlider children swallow the gesture target, so take the
                // scroller off the gesture recognizer and feed the vertical
                // drag explicitly: smooth panel scroll + inertia, slider value
                // untouched, no Undo entries.
                m_forwardScroller = QScroller::scroller(m_viewport);
                QScroller::ungrabGesture(m_viewport);
                m_gestureUngrabbed = true;
                if (m_forwardScroller) {
                    const qint64 ts = m_clock.elapsed();
                    m_forwardScroller->handleInput(QScroller::InputPress, pos, ts);
                    m_forwardScroller->handleInput(QScroller::InputMove, pos, ts);
                }
                return true;
            }
            if (decision == SliderDragDecision::Horizontal) {
                if (m_holdTimer)
                    m_holdTimer->stop();
                beginHorizontal();
                applySliderDelta(delta.x());
                return true;
            }
            return true;
        }

        if (type == QEvent::TouchEnd) {
            QPointF endPos = m_last;
            for (const QEventPoint& pt : te->points()) {
                if (pt.id() == m_primaryId) {
                    endPos = pt.position();
                    break;
                }
            }
            const double moved = QLineF(endPos, m_start).length();
            if (m_onSlider && m_slider) {
                if (m_horizontal) {
                    resetSlider(false);
                } else if (m_vertical) {
                    if (m_forwardScroller)
                        m_forwardScroller->handleInput(QScroller::InputRelease, endPos, m_clock.elapsed());
                    restoreGesture();
                    clearGesture();
                } else if (moved < 10.0) {
                    // Single tap on slider is neutral; double-tap resets the
                    // owning ParamSlider exactly like double-click.
                    const qint64 now = m_clock.elapsed();
                    if (m_lastTapMs >= 0 && now - m_lastTapMs <= 350
                        && m_lastTapSlider == m_slider
                        && QLineF(m_start, m_lastTapPos).length() <= 40.0) {
                        m_lastTapMs = -1;
                        invokeOwnerReset(m_slider);
                    } else {
                        m_lastTapMs = now;
                        m_lastTapPos = m_start;
                        m_lastTapSlider = m_slider;
                    }
                    clearGesture();
                } else {
                    clearGesture();
                }
            } else {
                if (!m_moved && m_points <= 1 && moved < 10.0)
                    sendSyntheticTap(endPos);
                if (m_vertical) {
                    if (m_forwardScroller)
                        m_forwardScroller->handleInput(QScroller::InputRelease, endPos, m_clock.elapsed());
                    restoreGesture();
                }
                clearGesture();
            }
            return true;
        }
        return true;
    }

private:
    QSlider* sliderAt(const QPointF& viewportPos) const
    {
        QSlider* best = nullptr;
        double bestDist = 13.0; // ~26 px invisible vertical band around track
        const QList<QSlider*> sliders = m_viewport->findChildren<QSlider*>();
        for (QSlider* s : sliders) {
            if (!s || !s->isVisible() || !s->isEnabled())
                continue;
            const QPointF local = QPointF(s->mapFrom(m_viewport, viewportPos.toPoint()));
            const QRectF r = QRectF(s->rect());
            if (local.x() < r.left() - 4.0 || local.x() > r.right() + 4.0)
                continue;
            const double dy = std::abs(local.y() - r.center().y());
            const double band = std::max(12.5, r.height() / 2.0);
            if (dy <= band && dy <= bestDist) {
                bestDist = dy;
                best = s;
            }
        }
        return best;
    }

    void beginHorizontal()
    {
        if (!m_slider || m_horizontal)
            return;
        m_horizontal = true;
        m_vertical = false;
        if (QScroller* sc = QScroller::scroller(m_viewport))
            sc->stop();
        m_slider->setSliderDown(true);
    }

    void applySliderDelta(double dx)
    {
        if (!m_slider || !m_slider->isEnabled())
            return;
        QStyleOptionSlider opt;
        opt.initFrom(m_slider);
        opt.orientation = Qt::Horizontal;
        opt.minimum = m_slider->minimum();
        opt.maximum = m_slider->maximum();
        opt.sliderPosition = m_slider->sliderPosition();
        opt.sliderValue = m_slider->value();
        opt.singleStep = m_slider->singleStep();
        opt.pageStep = m_slider->pageStep();
        const QRect groove = m_slider->style()->subControlRect(
            QStyle::CC_Slider, &opt, QStyle::SC_SliderGroove, m_slider);
        const QRect handle = m_slider->style()->subControlRect(
            QStyle::CC_Slider, &opt, QStyle::SC_SliderHandle, m_slider);
        double span = double(std::max(1, groove.width() - handle.width()));
        if (span < 8.0)
            span = std::max(1.0, double(m_slider->width()) - 10.0);
        const int range = std::max(1, m_slider->maximum() - m_slider->minimum());
        const int deltaValue = static_cast<int>(std::lround((dx / span) * range));
        const int next = std::clamp(m_startValue + deltaValue,
                                    m_slider->minimum(), m_slider->maximum());
        if (next != m_slider->value())
            m_slider->setValue(next);
    }

    void restoreGesture()
    {
        if (!m_gestureUngrabbed)
            return;
        m_gestureUngrabbed = false;
        m_forwardScroller = nullptr;
        QScroller::grabGesture(m_viewport, QScroller::TouchGesture);
        const int dragPx = m_viewport->property(kPropDragStartPx).toInt();
        configureScroller(m_area, dragPx > 0 ? dragPx : 10);
        m_viewport->setProperty("cfTouchScrollGestureType",
                                int(QScroller::grabbedGesture(m_viewport)));
        m_viewport->setProperty("cfTouchScrollGestureName", QStringLiteral("TouchGesture"));
    }

    void resetSlider(bool restoreValue)
    {
        if (m_slider) {
            if (restoreValue && m_slider->value() != m_startValue)
                m_slider->setValue(m_startValue);
            if (m_slider->isSliderDown())
                m_slider->setSliderDown(false);
        }
        m_horizontal = false;
        clearGesture();
    }

    void clearGesture()
    {
        if (m_holdTimer)
            m_holdTimer->stop();
        m_active = false;
        m_points = 0;
        m_primaryId = -1;
        m_onSlider = false;
        m_slider = nullptr;
        m_horizontal = false;
        m_vertical = false;
        m_moved = false;
    }

    void invokeOwnerReset(QSlider* slider)
    {
        if (!slider)
            return;
        QWidget* p = slider->parentWidget();
        while (p && p != m_viewport) {
            if (p->metaObject()->indexOfSignal("resetRequested()") >= 0) {
                QMetaObject::invokeMethod(p, "resetRequested", Qt::DirectConnection);
                return;
            }
            p = p->parentWidget();
        }
    }

    QWidget* deepestWidgetAt(const QPointF& viewportPos) const
    {
        QWidget* w = m_viewport;
        QPoint local = viewportPos.toPoint();
        while (true) {
            QWidget* child = w->childAt(local);
            if (!child || !child->isVisible())
                break;
            local = child->mapFrom(w, local);
            w = child;
        }
        return w;
    }

    void sendSyntheticTap(const QPointF& viewportPos)
    {
        QWidget* target = deepestWidgetAt(viewportPos);
        if (!target || target == m_area)
            return;
        if (target == m_viewport && !qobject_cast<QTreeView*>(m_area))
            return;
        const QPointF local = QPointF(target->mapFrom(m_viewport, viewportPos.toPoint()));
        const QPointF global(target->mapToGlobal(local.toPoint()));
        QMouseEvent press(QEvent::MouseButtonPress, local, global,
                          Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(target, &press);
        QMouseEvent release(QEvent::MouseButtonRelease, local, global,
                            Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(target, &release);
    }

    QAbstractScrollArea* m_area = nullptr;
    QWidget* m_viewport = nullptr;
    QTimer* m_holdTimer = nullptr;
    QElapsedTimer m_clock;
    bool m_active = false;
    int m_points = 0;
    int m_primaryId = -1;
    QPointer<QSlider> m_slider;
    bool m_onSlider = false;
    bool m_horizontal = false;
    bool m_vertical = false;
    bool m_moved = false;
    bool m_gestureUngrabbed = false;
    QPointer<QScroller> m_forwardScroller;
    QPointF m_start;
    QPointF m_last;
    qint64 m_startMs = 0;
    int m_startValue = 0;
    qint64 m_lastTapMs = -1;
    QPointF m_lastTapPos;
    QPointer<QSlider> m_lastTapSlider;
};

} // namespace

void enableTouchScroll(QAbstractScrollArea* area, Qt::Orientations orientations)
{
    if (!area || !area->viewport())
        return;
    QWidget* vp = area->viewport();
    area->setAttribute(Qt::WA_AcceptTouchEvents, true);
    vp->setAttribute(Qt::WA_AcceptTouchEvents, true);

    if (auto* view = qobject_cast<QAbstractItemView*>(area)) {
        if (orientations.testFlag(Qt::Horizontal))
            view->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
        if (orientations.testFlag(Qt::Vertical))
            view->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    }
    if (orientations == Qt::Vertical)
        area->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    else if (orientations == Qt::Horizontal)
        area->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

    if (!vp->property(kPropOrientations).isValid())
        vp->setProperty(kPropOrientations, int(orientations));
    if (!vp->property(kPropDragStartPx).isValid())
        vp->setProperty(kPropDragStartPx, 10);

    const int dragPx = vp->property(kPropDragStartPx).toInt();
    QScroller* sc = QScroller::scroller(vp);
    // Install the slider/tap arbiter after the scroller exists but before the
    // TouchGesture recognizer is grabbed (matches Qt's filter ordering).
    if (qobject_cast<QScrollArea*>(area) || qobject_cast<QTreeView*>(area))
        enableTouchSliderArbiter(area);
    if (sc) {
        // Re-grab on resume/re-enable; grabGesture is idempotent for the same
        // viewport and always uses TouchGesture (never a mouse gesture).
        QScroller::grabGesture(vp, QScroller::TouchGesture);
        configureScroller(area, dragPx);
        vp->setProperty(kPropPaused, false);
        vp->setProperty("cfTouchScrollGestureType", int(QScroller::grabbedGesture(vp)));
        vp->setProperty("cfTouchScrollGestureName", QStringLiteral("TouchGesture"));
    }
}

void enableTouchSliderArbiter(QAbstractScrollArea* area)
{
    if (!area || !area->viewport())
        return;
    QWidget* vp = area->viewport();
    if (vp->property("cfTouchSliderArbiter").toBool())
        return;
    new ScrollTouchArbiter(area);
    vp->setProperty("cfTouchSliderArbiter", true);
}

void enableTouchComboBox(QComboBox* combo)
{
    if (!combo)
        return;
    if (QAbstractItemView* view = combo->view()) {
        view->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
        enableTouchScroll(view, Qt::Vertical);
        setTouchScrollDragStart(view, 10);
    }
}

void setTouchScrollDragStart(QAbstractScrollArea* area, int pixels)
{
    if (!area || !area->viewport())
        return;
    QWidget* vp = area->viewport();
    vp->setProperty(kPropDragStartPx, std::max(1, pixels));
    if (QScroller::hasScroller(vp) || QScroller::grabbedGesture(vp) != Qt::GestureType(0))
        configureScroller(area, std::max(1, pixels));
}

void pauseTouchScroll(QAbstractScrollArea* area)
{
    if (!area || !area->viewport())
        return;
    QWidget* vp = area->viewport();
    vp->setProperty(kPropPaused, true);
    if (QScroller* sc = QScroller::scroller(vp))
        sc->stop();
    QScroller::ungrabGesture(vp);
}

void resumeTouchScroll(QAbstractScrollArea* area)
{
    if (!area || !area->viewport())
        return;
    QWidget* vp = area->viewport();
    if (!vp->property(kPropPaused).toBool())
        return;
    const Qt::Orientations orientations =
        static_cast<Qt::Orientations>(vp->property(kPropOrientations).toInt());
    const int dragPx = vp->property(kPropDragStartPx).toInt();
    QScroller::grabGesture(vp, QScroller::TouchGesture);
    configureScroller(area, dragPx > 0 ? dragPx : 10);
    vp->setProperty(kPropPaused, false);
    vp->setProperty("cfTouchScrollGestureType", int(QScroller::grabbedGesture(vp)));
    vp->setProperty("cfTouchScrollGestureName", QStringLiteral("TouchGesture"));
    Q_UNUSED(orientations);
}

bool isTouchScrollPaused(const QAbstractScrollArea* area)
{
    return area && area->viewport() && area->viewport()->property(kPropPaused).toBool();
}

QAbstractScrollArea* enclosingScrollArea(QWidget* widget)
{
    QWidget* w = widget;
    while (w) {
        if (auto* area = qobject_cast<QAbstractScrollArea*>(w))
            return area;
        w = w->parentWidget();
    }
    return nullptr;
}

SliderDragDecision classifySliderTouch(const QPointF& delta, double dragStartPx,
                                      double verticalRatio, qint64 heldMs, qint64 holdMs)
{
    const double dx = std::abs(delta.x());
    const double dy = std::abs(delta.y());
    if (dy > dx * verticalRatio && dy > dragStartPx)
        return SliderDragDecision::VerticalScroll;
    if (dx > dragStartPx && dx >= dy)
        return SliderDragDecision::Horizontal;
    if (heldMs >= holdMs)
        return SliderDragDecision::Horizontal;
    return SliderDragDecision::Undecided;
}

int classifyFitSwipe(double dx, double dy, double minDistance, double horizontalRatio)
{
    const double ax = std::abs(dx);
    const double ay = std::abs(dy);
    if (ax < minDistance || ax <= ay * horizontalRatio)
        return 0;
    return dx < 0.0 ? +1 : -1;
}

QPointF clampedDocumentCenter(const QPointF& center, const QSizeF& documentSize,
                              const QSizeF& viewportSize, double logicalScale)
{
    if (!(logicalScale > 0.0) || documentSize.width() <= 0.0 || documentSize.height() <= 0.0)
        return center;
    QPointF out = center;
    const double halfW = viewportSize.width() / (2.0 * logicalScale);
    const double halfH = viewportSize.height() / (2.0 * logicalScale);
    if (documentSize.width() <= 2.0 * halfW)
        out.setX(documentSize.width() / 2.0);
    else
        out.setX(std::clamp(out.x(), halfW, documentSize.width() - halfW));
    if (documentSize.height() <= 2.0 * halfH)
        out.setY(documentSize.height() / 2.0);
    else
        out.setY(std::clamp(out.y(), halfH, documentSize.height() - halfH));
    return out;
}

QPointF anchoredDocumentCenter(const QPointF& anchorDoc, const QPointF& widgetPos,
                               const QSizeF& viewportSize, double logicalScale)
{
    if (!(logicalScale > 0.0))
        return anchorDoc;
    const QPointF viewCenter(viewportSize.width() / 2.0, viewportSize.height() / 2.0);
    return anchorDoc - (widgetPos - viewCenter) / logicalScale;
}

PinchTransformState beginPinch(const PinchTransformInput& input)
{
    PinchTransformState state;
    state.viewportSize = input.viewportSize;
    state.documentSize = input.documentSize;
    state.dpr = (input.dpr > 0.0 && std::isfinite(input.dpr)) ? input.dpr : 1.0;
    state.startPhysicalZoom = std::clamp(input.startPhysicalZoom, 0.001, 64.0);
    state.minPhysicalZoom = std::clamp(input.minPhysicalZoom, 0.001, 64.0);
    state.maxPhysicalZoom = std::max(state.minPhysicalZoom, input.maxPhysicalZoom);
    const double logical = state.startPhysicalZoom / state.dpr;
    state.startDistance = std::max(1e-6, input.startDistance);
    const QPointF viewCenter(input.viewportSize.width() / 2.0, input.viewportSize.height() / 2.0);
    state.anchorDoc = input.startCenterDoc + (input.startMid - viewCenter) / logical;
    return state;
}

PinchTransformResult updatePinch(const PinchTransformState& state,
                                 const QPointF& currentMid, double currentDistance)
{
    PinchTransformResult res;
    const double ratio = std::clamp(currentDistance / std::max(1e-6, state.startDistance), 0.01, 100.0);
    const double raw = state.startPhysicalZoom * ratio;
    res.physicalZoom = std::clamp(raw, state.minPhysicalZoom, state.maxPhysicalZoom);
    const double fit = state.minPhysicalZoom;
    if (res.physicalZoom <= fit + 1e-7) {
        // Pinching out to Fit: snap to the centered Fit view.
        res.fitMode = true;
        res.physicalZoom = fit;
        res.centerDoc = QPointF(state.documentSize.width() / 2.0, state.documentSize.height() / 2.0);
        return res;
    }
    res.fitMode = false;
    const double logical = res.physicalZoom / state.dpr;
    const QPointF unclamped =
        anchoredDocumentCenter(state.anchorDoc, currentMid, state.viewportSize, logical);
    res.centerDoc = clampedDocumentCenter(unclamped, state.documentSize,
                                          state.viewportSize, logical);
    return res;
}

void PinchStepHysteresis::reset(double distance)
{
    m_anchor = std::max(1.0, distance);
}

int PinchStepHysteresis::update(double distance, double spreadThreshold, double pinchThreshold)
{
    distance = std::max(1.0, distance);
    if (m_anchor <= 0.0) {
        m_anchor = distance;
        return 0;
    }
    const double ratio = distance / m_anchor;
    if (ratio >= spreadThreshold) {
        m_anchor = distance;
        return +1;
    }
    if (ratio <= pinchThreshold) {
        m_anchor = distance;
        return -1;
    }
    return 0;
}

} // namespace cf::touch
