// SPDX-License-Identifier: GPL-3.0-or-later
#include "imagecanvas.h"

#include "ui/touchutils.h"

#include <QFontMetrics>
#include <QByteArray>
#include <QEventPoint>
#include <QLineF>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QResizeEvent>
#include <QTimer>
#include <QTouchEvent>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace {
constexpr double kRadToDeg = 57.2957795130823208768;
const QColor kCanvasBg(0x00, 0x00, 0x00);
inline double clamp01(double v) { return std::clamp(v, 0.0, 1.0); }

QRectF sanitizeCrop(const QRectF& r)
{
    QRectF c = r.normalized();
    c.setX(clamp01(c.x()));
    c.setY(clamp01(c.y()));
    c.setWidth(std::clamp(c.width(), 0.01, 1.0 - c.x()));
    c.setHeight(std::clamp(c.height(), 0.01, 1.0 - c.y()));
    return c;
}
} // namespace

ImageCanvas::ImageCanvas(QWidget* parent)
    : QWidget(parent)
{
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
    setAttribute(Qt::WA_OpaquePaintEvent, true);
    setAttribute(Qt::WA_AcceptTouchEvents, true);
    setMinimumSize(320, 240);
    setCursor(Qt::ArrowCursor);
    m_debugInput = cf::touch::inputDebugEnabled();
    m_touchClock.start();

    // Single-shot only while a finger is down; never runs in idle.
    m_touchLongPressTimer = new QTimer(this);
    m_touchLongPressTimer->setSingleShot(true);
    m_touchLongPressTimer->setInterval(450);
    connect(m_touchLongPressTimer, &QTimer::timeout, this, [this]() {
        if (!m_touchActive || m_touchPointCount != 1 || m_touchPinching || m_touchCropDragging
            || m_touchHoldConsumed || m_cropMode || m_pickMode != PickMode::None || m_image.isNull())
            return;
        if (QLineF(m_touchLastPos, m_touchStartPos).length() >= 10.0)
            return;
        m_touchTapEligible = false;
        m_touchSwipeRecording = false;
        m_touchHoldConsumed = true;
        m_touchMode = TouchMode::Blocked;
        setTouchBeforeAfter(true);
    });

    // Pause >110 ms during a pinch/pan lets the full-res ROI load while the
    // finger stays down; appended to the single-shot list, zero idle wakeups.
    m_touchSettleTimer = new QTimer(this);
    m_touchSettleTimer->setSingleShot(true);
    m_touchSettleTimer->setInterval(110);
    connect(m_touchSettleTimer, &QTimer::timeout, this, [this]() {
        if (!m_touchTransformActive)
            return;
        m_touchTransformActive = false;
        m_touchFastPreview = false;
        emit touchInteractionSettled();
        update();
    });
}

void ImageCanvas::setImage(const QImage& image)
{
    setImage(image, image.size());
}

void ImageCanvas::setImage(const QImage& image, const QSize& documentSize)
{
    m_image = image;
    if (m_image.isNull()) {
        m_documentSize = QSize();
        m_scaledBackdrop = QPixmap();
        m_scaledBackdropValid = false;
    } else {
        m_documentSize = (documentSize.isValid() && !documentSize.isEmpty())
            ? documentSize : m_image.size();
        if (m_fitMode || m_center.isNull())
            m_center = QPointF(m_documentSize.width() / 2.0, m_documentSize.height() / 2.0);
        clampCenter();
    }
    // A new base buffer always invalidates any previous full-res overlay;
    // MainWindow re-attaches the matching ROI after updating the base image.
    m_detailImage = QImage();
    m_detailDocRect = QRect();
    m_detailValid = false;
    updateHoverCursor(mapFromGlobal(QCursor::pos()));
    notifyZoom();
    update();
}

void ImageCanvas::setDetailImage(const QImage& detail, const QRect& documentRect)
{
    if (detail.isNull() || documentRect.isEmpty()) {
        if (!m_detailValid && m_detailImage.isNull())
            return;
        m_detailImage = QImage();
        m_detailDocRect = QRect();
        m_detailValid = false;
    } else {
        m_detailImage = detail;
        m_detailDocRect = documentRect;
        m_detailValid = true;
    }
    update();
}

void ImageCanvas::setPlaceholderText(const QString& text)
{
    m_placeholder = text;
    update();
}

void ImageCanvas::resetView()
{
    m_fitMode = true;
    m_zoom = 1.0;
    if (!m_image.isNull() && !m_documentSize.isEmpty())
        m_center = QPointF(m_documentSize.width() / 2.0, m_documentSize.height() / 2.0);
    else
        m_center = QPointF();
    m_panning = false;
    updateHoverCursor(mapFromGlobal(QCursor::pos()));
    notifyZoom();
    emit viewChanged();
    update();
}

double ImageCanvas::deviceScale() const
{
    const double dpr = devicePixelRatioF();
    return (dpr > 0.0 && std::isfinite(dpr)) ? dpr : 1.0;
}

double ImageCanvas::fitPhysicalScale() const
{
    if (m_image.isNull() || m_documentSize.isEmpty())
        return 1.0;
    // 10 logical px of pure black breathing room on every side in Fit mode.
    const double hPad = 10.0;
    const double vPad = 10.0;
    const double aw = std::max(1.0, width() - 2.0 * hPad);
    const double ah = std::max(1.0, height() - 2.0 * vPad);
    const double dpr = deviceScale();
    // Physical screen pixels per original document pixel.
    const double sx = (aw * dpr) / m_documentSize.width();
    const double sy = (ah * dpr) / m_documentSize.height();
    // Fit shrinks large images, but does not blow up small ones past 100%.
    return std::clamp(std::min({sx, sy, 1.0}), 0.01, 1.0);
}

double ImageCanvas::physicalScale() const
{
    return m_fitMode ? fitPhysicalScale() : m_zoom;
}

double ImageCanvas::logicalScale() const
{
    return physicalScale() / deviceScale();
}

QRectF ImageCanvas::imageRect() const
{
    if (m_image.isNull() || m_documentSize.isEmpty())
        return QRectF();
    const double s = logicalScale();
    const double sw = m_documentSize.width() * s;
    const double sh = m_documentSize.height() * s;
    QPointF c = m_center;
    if (m_fitMode || c.isNull())
        c = QPointF(m_documentSize.width() / 2.0, m_documentSize.height() / 2.0);
    return QRectF(width() / 2.0 - c.x() * s, height() / 2.0 - c.y() * s, sw, sh);
}

QRectF ImageCanvas::documentRectToWidget(const QRectF& documentRect) const
{
    if (m_image.isNull() || m_documentSize.isEmpty() || documentRect.isEmpty())
        return QRectF();
    const QRectF ir = imageRect();
    const double s = logicalScale();
    return QRectF(ir.left() + documentRect.left() * s,
                  ir.top() + documentRect.top() * s,
                  documentRect.width() * s, documentRect.height() * s);
}

QRect ImageCanvas::visibleDocumentRect() const
{
    if (m_image.isNull() || m_documentSize.isEmpty())
        return QRect();
    const QRectF ir = imageRect();
    const QRectF vis = ir.intersected(QRectF(rect()));
    if (vis.width() <= 0.0 || vis.height() <= 0.0)
        return QRect();
    const double s = logicalScale();
    if (s <= 0.0)
        return QRect();
    const double x0 = (vis.left() - ir.left()) / s;
    const double y0 = (vis.top() - ir.top()) / s;
    const double x1 = (vis.right() - ir.left()) / s;
    const double y1 = (vis.bottom() - ir.top()) / s;
    const int W = m_documentSize.width();
    const int H = m_documentSize.height();
    int sx = static_cast<int>(std::floor(std::clamp(x0, 0.0, double(W))));
    int sy = static_cast<int>(std::floor(std::clamp(y0, 0.0, double(H))));
    int ex = static_cast<int>(std::ceil(std::clamp(x1, 0.0, double(W))));
    int ey = static_cast<int>(std::ceil(std::clamp(y1, 0.0, double(H))));
    sx = std::clamp(sx, 0, std::max(0, W - 1));
    sy = std::clamp(sy, 0, std::max(0, H - 1));
    ex = std::clamp(ex, sx + 1, W);
    ey = std::clamp(ey, sy + 1, H);
    return QRect(sx, sy, ex - sx, ey - sy);
}

QPointF ImageCanvas::widgetToImage(const QPointF& pos) const
{
    const QRectF ir = imageRect();
    const double s = logicalScale();
    if (s <= 0.0)
        return QPointF();
    return QPointF((pos.x() - ir.left()) / s, (pos.y() - ir.top()) / s);
}

void ImageCanvas::clampCenter()
{
    if (m_image.isNull() || m_documentSize.isEmpty())
        return;
    if (m_fitMode) {
        m_center = QPointF(m_documentSize.width() / 2.0, m_documentSize.height() / 2.0);
        return;
    }
    const double s = logicalScale();
    if (s <= 0.0)
        return;
    const double halfW = width() / (2.0 * s);
    const double halfH = height() / (2.0 * s);
    const double iw = m_documentSize.width();
    const double ih = m_documentSize.height();
    if (iw <= 2.0 * halfW)
        m_center.setX(iw / 2.0);
    else
        m_center.setX(std::clamp(m_center.x(), halfW, iw - halfW));
    if (ih <= 2.0 * halfH)
        m_center.setY(ih / 2.0);
    else
        m_center.setY(std::clamp(m_center.y(), halfH, ih - halfH));
}

void ImageCanvas::notifyZoom()
{
    emit zoomChanged(zoomPercent(), m_fitMode);
}

void ImageCanvas::setFitMode()
{
    m_fitMode = true;
    if (!m_image.isNull() && !m_documentSize.isEmpty())
        m_center = QPointF(m_documentSize.width() / 2.0, m_documentSize.height() / 2.0);
    m_panning = false;
    updateHoverCursor(mapFromGlobal(QCursor::pos()));
    notifyZoom();
    emit viewChanged();
    update();
}

void ImageCanvas::setActualSize()
{
    if (m_fitMode || m_center.isNull()) {
        if (!m_image.isNull() && !m_documentSize.isEmpty())
            m_center = QPointF(m_documentSize.width() / 2.0, m_documentSize.height() / 2.0);
    }
    m_fitMode = false;
    m_zoom = 1.0; // 100% == one original pixel per physical screen pixel
    clampCenter();
    updateHoverCursor(mapFromGlobal(QCursor::pos()));
    notifyZoom();
    emit viewChanged();
    update();
}

void ImageCanvas::toggleFitActual()
{
    if (m_fitMode)
        setActualSize();
    else
        setFitMode();
}

// ---------------------------------------------------------------------------
// Crop helpers
// ---------------------------------------------------------------------------

QRectF ImageCanvas::normToScreen(const QRectF& norm) const
{
    const QRectF ir = imageRect();
    return QRectF(ir.left() + norm.x() * ir.width(), ir.top() + norm.y() * ir.height(),
                  norm.width() * ir.width(), norm.height() * ir.height());
}

QRectF ImageCanvas::screenCropRect() const
{
    return normToScreen(m_cropNorm);
}

QRectF ImageCanvas::fitLargestCentered(double aspect, const QPointF& around) const
{
    if (m_image.isNull() || m_documentSize.isEmpty() || aspect <= 0.0)
        return QRectF(0.0, 0.0, 1.0, 1.0);
    const double imgAspect = double(m_documentSize.width()) / double(m_documentSize.height());
    if (std::abs(aspect - imgAspect) / imgAspect < 0.004)
        return QRectF(0.0, 0.0, 1.0, 1.0);
    const double rN = aspect * double(m_documentSize.height()) / double(m_documentSize.width());
    double w, h;
    if (rN <= 1.0) {
        w = rN;
        h = 1.0;
    } else {
        w = 1.0;
        h = 1.0 / rN;
    }
    const double cx = std::clamp(around.x(), w / 2.0, 1.0 - w / 2.0);
    const double cy = std::clamp(around.y(), h / 2.0, 1.0 - h / 2.0);
    return QRectF(cx - w / 2.0, cy - h / 2.0, w, h);
}

void ImageCanvas::setCropMode(bool enabled, const QRectF& currentCropNormalized)
{
    m_cropMode = enabled;
    m_draggingCrop = false;
    m_cropButtonDown = false;
    m_dragHandle = Handle::None;
    m_hoverHandle = Handle::None;
    if (enabled) {
        m_cropNorm = sanitizeCrop(currentCropNormalized);
        m_pickMode = PickMode::None;
        m_levelDragging = false;
        m_fitMode = true;
        m_zoom = 1.0;
        if (!m_image.isNull() && !m_documentSize.isEmpty())
            m_center = QPointF(m_documentSize.width() / 2.0, m_documentSize.height() / 2.0);
        notifyZoom();
        setCursor(Qt::ArrowCursor);
    } else {
        updateHoverCursor(mapFromGlobal(QCursor::pos()));
    }
    update();
}

void ImageCanvas::setCropAspect(double aspect)
{
    m_cropAspect = std::max(0.0, aspect);
    if (m_cropMode && !m_image.isNull() && !m_documentSize.isEmpty() && m_cropAspect > 0.0) {
        const double cur = (m_cropNorm.width() * m_documentSize.width())
                         / (m_cropNorm.height() * m_documentSize.height());
        if (std::abs(cur - m_cropAspect) / m_cropAspect > 0.01)
            m_cropNorm = fitLargestCentered(m_cropAspect, m_cropNorm.center());
        emit cropChanged();
        update();
    }
}

void ImageCanvas::resetCropRect()
{
    m_cropNorm = QRectF(0.0, 0.0, 1.0, 1.0);
    m_cropAspect = 0.0;
    if (!m_image.isNull() && !m_documentSize.isEmpty())
        m_center = QPointF(m_documentSize.width() / 2.0, m_documentSize.height() / 2.0);
    emit cropChanged();
    update();
}

void ImageCanvas::setCropRectNormalized(const QRectF& crop)
{
    const QRectF normalized = sanitizeCrop(crop);
    if (m_cropNorm == normalized)
        return;
    m_cropNorm = normalized;
    update();
}

QRectF ImageCanvas::cropRectNormalized() const
{
    return sanitizeCrop(m_cropNorm);
}

void ImageCanvas::setGridVisible(bool visible)
{
    if (m_gridVisible == visible)
        return;
    m_gridVisible = visible;
    update();
}

void ImageCanvas::setPickMode(PickMode mode)
{
    if (m_cropMode && mode != PickMode::None)
        mode = PickMode::None;
    m_pickMode = mode;
    m_levelDragging = false;
    if (mode != PickMode::None)
        m_panning = false;
    updateHoverCursor(mapFromGlobal(QCursor::pos()));
    update();
}

// ---------------------------------------------------------------------------
// Crop hit-testing / interaction
// ---------------------------------------------------------------------------

ImageCanvas::Handle ImageCanvas::handleAt(const QPointF& pos, bool touchInput) const
{
    if (!m_cropMode || m_image.isNull())
        return Handle::None;
    const QRectF cr = screenCropRect();
    if (cr.width() <= 0.0 || cr.height() <= 0.0)
        return Handle::None;
    // Comfortable 18 px corner radius and 14 px edge strips for mouse /
    // TrackPoint; touchscreen fingers get an invisible 26/24 px hit zone.
    const double kCornerHit = touchInput ? 26.0 : 18.0;
    const double kEdgeHit = touchInput ? 24.0 : 14.0;
    const QPointF c = cr.center();
    struct Hit {
        Handle h;
        QPointF p;
    };
    const Hit corners[] = {
        {Handle::TopLeft, cr.topLeft()},
        {Handle::TopRight, cr.topRight()},
        {Handle::BottomRight, cr.bottomRight()},
        {Handle::BottomLeft, cr.bottomLeft()},
    };
    Handle bestCorner = Handle::None;
    double bestCornerD2 = kCornerHit * kCornerHit;
    for (const Hit& hit : corners) {
        const double dx = pos.x() - hit.p.x();
        const double dy = pos.y() - hit.p.y();
        const double d2 = dx * dx + dy * dy;
        if (d2 <= bestCornerD2) {
            bestCornerD2 = d2;
            bestCorner = hit.h;
        }
    }
    if (bestCorner != Handle::None)
        return bestCorner;

    const bool withinX = pos.x() >= cr.left() - kEdgeHit && pos.x() <= cr.right() + kEdgeHit;
    const bool withinY = pos.y() >= cr.top() - kEdgeHit && pos.y() <= cr.bottom() + kEdgeHit;
    Handle bestSide = Handle::None;
    double bestSideDist = kEdgeHit + 1.0;
    auto considerSide = [&](Handle h, double dist) {
        if (dist <= kEdgeHit && dist < bestSideDist) {
            bestSideDist = dist;
            bestSide = h;
        }
    };
    if (withinY) {
        considerSide(Handle::Left, std::abs(pos.x() - cr.left()));
        considerSide(Handle::Right, std::abs(pos.x() - cr.right()));
    }
    if (withinX) {
        considerSide(Handle::Top, std::abs(pos.y() - cr.top()));
        considerSide(Handle::Bottom, std::abs(pos.y() - cr.bottom()));
    }
    (void)c;
    if (bestSide != Handle::None)
        return bestSide;
    if (cr.contains(pos))
        return Handle::Move;
    return Handle::None;
}

ImageCanvas::Handle ImageCanvas::resolveCropPressHandle(const QPointF& widgetPos,
                                                        bool touchInput) const
{
    if (!m_cropMode || m_image.isNull() || m_documentSize.isEmpty())
        return Handle::None;
    // Handles (especially the four corners of a full-frame "Original" crop)
    // win even when the pointer is slightly outside imageRect().
    const Handle hit = handleAt(widgetPos, touchInput);
    if (hit != Handle::None)
        return hit;
    const QRectF ir = imageRect();
    if (touchInput) {
        if (!ir.adjusted(-26.0, -26.0, 26.0, 26.0).contains(widgetPos))
            return Handle::None;
    } else if (!ir.contains(widgetPos)) {
        return Handle::None;
    }
    return normToScreen(m_cropNorm).contains(widgetPos) ? Handle::Move : Handle::NewRect;
}

void ImageCanvas::updateHoverCursor(const QPointF& widgetPos)
{
    if (m_image.isNull()) {
        setCursor(Qt::ArrowCursor);
        return;
    }
    if (m_pickMode != PickMode::None) {
        setCursor(Qt::CrossCursor);
        return;
    }
    if (m_cropMode) {
        const Handle h = m_draggingCrop ? m_dragHandle : handleAt(widgetPos);
        if (!m_draggingCrop)
            m_hoverHandle = h;
        switch (h) {
        case Handle::TopLeft:
        case Handle::BottomRight:
            setCursor(Qt::SizeFDiagCursor);
            break;
        case Handle::TopRight:
        case Handle::BottomLeft:
            setCursor(Qt::SizeBDiagCursor);
            break;
        case Handle::Left:
        case Handle::Right:
            setCursor(Qt::SizeHorCursor);
            break;
        case Handle::Top:
        case Handle::Bottom:
            setCursor(Qt::SizeVerCursor);
            break;
        case Handle::Move:
            setCursor(Qt::SizeAllCursor);
            break;
        case Handle::NewRect:
            setCursor(Qt::CrossCursor);
            break;
        default:
            setCursor(Qt::ArrowCursor);
            break;
        }
        return;
    }
    if (m_panning) {
        setCursor(Qt::ClosedHandCursor);
        return;
    }
    const double s = logicalScale();
    const bool canPan = !m_fitMode
        && (!m_image.isNull()) && !m_documentSize.isEmpty()
        && (m_documentSize.width() * s > width() + 0.5
            || m_documentSize.height() * s > height() + 0.5);
    setCursor(canPan ? Qt::OpenHandCursor : Qt::ArrowCursor);
}

QRectF ImageCanvas::rectFromAnchor(const QPointF& anchor, const QPointF& pos,
                                   double aspect, double minW, double minH) const
{
    if (m_image.isNull() || m_documentSize.isEmpty())
        return m_dragStartRect;
    const double ax = clamp01(anchor.x());
    const double ay = clamp01(anchor.y());
    const double dx = pos.x() - ax;
    const double dy = pos.y() - ay;
    const int dirX = dx >= 0.0 ? 1 : -1;
    const int dirY = dy >= 0.0 ? 1 : -1;
    const double maxW = dirX > 0 ? 1.0 - ax : ax;
    const double maxH = dirY > 0 ? 1.0 - ay : ay;
    double w = 0.0;
    double h = 0.0;
    if (aspect <= 0.0) {
        w = std::clamp(std::abs(dx), std::min(minW, maxW), maxW);
        h = std::clamp(std::abs(dy), std::min(minH, maxH), maxH);
    } else {
        const double rN = aspect * double(m_documentSize.height()) / double(m_documentSize.width());
        const double reqW = std::abs(dx);
        const double reqH = std::abs(dy);
        h = std::max(reqH, reqW / rN);
        const double maxAllowedH = std::min(maxH, maxW / rN);
        const double minAllowedH = std::min(std::max(minH, minW / rN), maxAllowedH);
        h = std::clamp(h, minAllowedH, maxAllowedH);
        w = rN * h;
    }
    const double x = dirX > 0 ? ax : ax - w;
    const double y = dirY > 0 ? ay : ay - h;
    return sanitizeCrop(QRectF(x, y, w, h));
}

void ImageCanvas::applyCropResize(const QPointF& pn)
{
    if (m_image.isNull() || !m_draggingCrop)
        return;

    const double imgW = m_documentSize.width();
    const double imgH = m_documentSize.height();
    const double minW = std::max(0.025, 44.0 / imgW);
    const double minH = std::max(0.025, 44.0 / imgH);
    const QRectF s = m_dragStartRect;
    QRectF r = s;

    switch (m_dragHandle) {
    case Handle::Move: {
        const double dx = pn.x() - m_pressNorm.x();
        const double dy = pn.y() - m_pressNorm.y();
        r.moveTo(std::clamp(s.x() + dx, 0.0, 1.0 - s.width()),
                 std::clamp(s.y() + dy, 0.0, 1.0 - s.height()));
        break;
    }
    case Handle::NewRect:
        r = rectFromAnchor(m_pressNorm, pn, m_cropAspect, minW, minH);
        break;
    case Handle::TopLeft:
        r = rectFromAnchor(s.bottomRight(), pn, m_cropAspect, minW, minH);
        break;
    case Handle::TopRight:
        r = rectFromAnchor(s.bottomLeft(), pn, m_cropAspect, minW, minH);
        break;
    case Handle::BottomRight:
        r = rectFromAnchor(s.topLeft(), pn, m_cropAspect, minW, minH);
        break;
    case Handle::BottomLeft:
        r = rectFromAnchor(s.topRight(), pn, m_cropAspect, minW, minH);
        break;
    case Handle::Left:
    case Handle::Right: {
        if (m_cropAspect <= 0.0) {
            if (m_dragHandle == Handle::Left) {
                const double nx = std::clamp(pn.x(), 0.0, s.right() - minW);
                r = QRectF(nx, s.y(), s.right() - nx, s.height());
            } else {
                const double nx = std::clamp(pn.x(), s.left() + minW, 1.0);
                r = QRectF(s.x(), s.y(), nx - s.x(), s.height());
            }
        } else {
            const double rN = m_cropAspect * imgH / imgW;
            const double minHLock = std::max(minH, minW / rN);
            const double anchorX = m_dragHandle == Handle::Left ? s.right() : s.left();
            const double maxW = m_dragHandle == Handle::Left ? anchorX : 1.0 - anchorX;
            const double cy = s.center().y();
            const double maxHByCenter = std::min(1.0, 2.0 * std::min(cy, 1.0 - cy));
            const double maxAllowedH = std::max(1e-4, std::min(maxHByCenter, maxW / rN));
            const double rawW = m_dragHandle == Handle::Left ? (anchorX - pn.x()) : (pn.x() - anchorX);
            const double h = std::clamp(rawW / rN, std::min(minHLock, maxAllowedH), maxAllowedH);
            const double w = h * rN;
            const double x = m_dragHandle == Handle::Left ? anchorX - w : anchorX;
            r = QRectF(x, cy - h / 2.0, w, h);
        }
        break;
    }
    case Handle::Top:
    case Handle::Bottom: {
        if (m_cropAspect <= 0.0) {
            if (m_dragHandle == Handle::Top) {
                const double ny = std::clamp(pn.y(), 0.0, s.bottom() - minH);
                r = QRectF(s.x(), ny, s.width(), s.bottom() - ny);
            } else {
                const double ny = std::clamp(pn.y(), s.top() + minH, 1.0);
                r = QRectF(s.x(), s.y(), s.width(), ny - s.y());
            }
        } else {
            const double rN = m_cropAspect * imgH / imgW;
            const double minHLock = std::max(minH, minW / rN);
            const double anchorY = m_dragHandle == Handle::Top ? s.bottom() : s.top();
            const double maxH = m_dragHandle == Handle::Top ? anchorY : 1.0 - anchorY;
            const double cx = s.center().x();
            const double maxWByCenter = std::min(1.0, 2.0 * std::min(cx, 1.0 - cx));
            const double maxAllowedH = std::max(1e-4, std::min(maxH, maxWByCenter / rN));
            const double rawH = m_dragHandle == Handle::Top ? (anchorY - pn.y()) : (pn.y() - anchorY);
            const double h = std::clamp(rawH, std::min(minHLock, maxAllowedH), maxAllowedH);
            const double w = h * rN;
            const double y = m_dragHandle == Handle::Top ? anchorY - h : anchorY;
            r = QRectF(cx - w / 2.0, y, w, h);
        }
        break;
    }
    default:
        return;
    }

    if (r.width() < 0.005 || r.height() < 0.005)
        return;
    m_cropNorm = sanitizeCrop(r);
    emit cropChanged();
    update();
}

// ---------------------------------------------------------------------------
// Painting
// ---------------------------------------------------------------------------

void ImageCanvas::drawThirds(QPainter& p, const QRectF& r, int alpha) const
{
    if (r.width() <= 2.0 || r.height() <= 2.0)
        return;
    QPen pen(QColor(235, 235, 235, alpha));
    pen.setWidthF(1.0);
    pen.setCosmetic(true);
    p.setPen(pen);
    p.setBrush(Qt::NoBrush);
    for (int i = 1; i <= 2; ++i) {
        const double fx = r.left() + r.width() * i / 3.0;
        const double fy = r.top() + r.height() * i / 3.0;
        p.drawLine(QPointF(std::round(fx) + 0.5, r.top()), QPointF(std::round(fx) + 0.5, r.bottom()));
        p.drawLine(QPointF(r.left(), std::round(fy) + 0.5), QPointF(r.right(), std::round(fy) + 0.5));
    }
}

void ImageCanvas::paintEvent(QPaintEvent* /*event*/)
{
    QPainter p(this);
    p.fillRect(rect(), kCanvasBg);

    if (m_image.isNull()) {
        p.setPen(QColor(158, 158, 158));
        QFont f = font();
        f.setPointSizeF(f.pointSizeF() * 1.05);
        f.setLetterSpacing(QFont::AbsoluteSpacing, 0.8);
        p.setFont(f);
        p.drawText(rect().adjusted(24, 24, -24, -24), Qt::AlignCenter | Qt::TextWordWrap, m_placeholder);
        return;
    }

    const QRectF ir = imageRect();
    const double physScale = physicalScale();
    const QRect visDoc = visibleDocumentRect();
    // While fingers are actively moving, scale the fast proxy/cached base
    // image; the async full-res ROI is shown after settle/TouchEnd.
    const bool detailUsable = !m_touchFastPreview && m_detailValid
        && !m_detailImage.isNull() && !m_detailDocRect.isEmpty();
    const bool detailCoversView = detailUsable && !visDoc.isEmpty()
        && m_detailDocRect.contains(visDoc);
    const bool crisp1to1 = std::abs(physScale - 1.0) < 1e-4;
    const bool nearestEnlarge = physScale >= 3.0;

    if (!detailCoversView) {
        if (m_fitMode && ir.width() >= 1.0 && ir.height() >= 1.0) {
            const qreal dpr = deviceScale();
            const QSize physical(std::max(1, static_cast<int>(std::lround(ir.width() * dpr))),
                                 std::max(1, static_cast<int>(std::lround(ir.height() * dpr))));
            const qint64 key = m_image.cacheKey();
            if (!m_scaledBackdropValid || m_scaledBackdropKey != key || m_scaledBackdropSize != physical) {
                QImage scaled = m_image.scaled(physical, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
                if (!scaled.isNull()) {
                    scaled.setDevicePixelRatio(dpr);
                    m_scaledBackdrop = QPixmap::fromImage(scaled);
                    if (!m_scaledBackdrop.isNull()) {
                        m_scaledBackdrop.setDevicePixelRatio(dpr);
                        m_scaledBackdropKey = key;
                        m_scaledBackdropSize = physical;
                        m_scaledBackdropValid = true;
                    }
                }
            }
            if (m_scaledBackdropValid) {
                p.setRenderHint(QPainter::SmoothPixmapTransform, false);
                p.drawPixmap(ir.topLeft(), m_scaledBackdrop);
            } else {
                p.setRenderHint(QPainter::SmoothPixmapTransform, true);
                p.drawImage(ir, m_image);
            }
        } else {
            // Proxy preview underneath; smooth while waiting for the ROI,
            // but show a full-resolution base pixel-crisp at 1:1.
            const bool baseHasNeededRes = m_image.width() + 0.5 >= m_documentSize.width() * physScale
                && m_image.height() + 0.5 >= m_documentSize.height() * physScale;
            p.setRenderHint(QPainter::SmoothPixmapTransform,
                            !(nearestEnlarge || (crisp1to1 && baseHasNeededRes)));
            p.drawImage(ir, m_image);
        }
    }

    if (detailUsable) {
        const QRectF dr = documentRectToWidget(QRectF(m_detailDocRect));
        if (dr.isValid()) {
            // 1:1 pixel-perfect and >=300% pixel inspection use nearest; normal
            // fractional zooms (e.g. 127%) use bilinear like a good viewer.
            p.setRenderHint(QPainter::SmoothPixmapTransform, !(crisp1to1 || nearestEnlarge));
            p.drawImage(dr, m_detailImage, QRectF(m_detailImage.rect()));
        }
    }

    if (m_pickMode == PickMode::Level && m_levelDragging) {
        auto toWidget = [&ir](const QPointF& n) {
            return QPointF(ir.left() + n.x() * ir.width(), ir.top() + n.y() * ir.height());
        };
        const QPointF a = toWidget(m_levelStartNorm);
        const QPointF b = toWidget(m_levelCurrentNorm);
        const double dx = (m_levelCurrentNorm.x() - m_levelStartNorm.x()) * m_documentSize.width();
        const double dy = (m_levelCurrentNorm.y() - m_levelStartNorm.y()) * m_documentSize.height();
        double angle = std::atan2(dy, dx) * kRadToDeg;
        if (angle > 90.0)
            angle -= 180.0;
        else if (angle < -90.0)
            angle += 180.0;

        p.save();
        p.setClipRect(ir);
        // Dashed horizontal reference through the starting point.
        QPen guide(QColor(255, 255, 255, 110));
        guide.setStyle(Qt::DashLine);
        guide.setWidthF(1.0);
        p.setPen(guide);
        p.drawLine(QPointF(ir.left(), a.y()), QPointF(ir.right(), a.y()));
        // Picked reference line with endpoint dots.
        p.setRenderHint(QPainter::Antialiasing, true);
        QPen line(QColor(255, 255, 255, 245));
        line.setWidthF(2.0);
        p.setPen(line);
        p.drawLine(a, b);
        p.setPen(QPen(QColor(20, 20, 20), 1.5));
        p.setBrush(QColor(255, 255, 255, 250));
        p.drawEllipse(a, 4.5, 4.5);
        p.drawEllipse(b, 4.5, 4.5);
        // Readout badge near the middle of the line.
        const QString text = QString::number(angle, 'f', 1) + QStringLiteral("°");
        QFont badgeFont = font();
        badgeFont.setPointSizeF(9.0);
        badgeFont.setBold(true);
        const QFontMetrics fm(badgeFont);
        const double bw = fm.horizontalAdvance(text) + 14.0;
        const double bh = fm.height() + 6.0;
        QPointF badge(a.x() + (b.x() - a.x()) * 0.5 - bw / 2.0, a.y() + (b.y() - a.y()) * 0.5 - bh - 12.0);
        badge.setX(std::clamp(badge.x(), ir.left() + 4.0, std::max(ir.left() + 4.0, ir.right() - bw - 4.0)));
        badge.setY(std::clamp(badge.y(), ir.top() + 4.0, std::max(ir.top() + 4.0, ir.bottom() - bh - 4.0)));
        const QRectF badgeRect(badge.x(), badge.y(), bw, bh);
        p.setPen(QPen(QColor(84, 84, 84), 1.0));
        p.setBrush(QColor(30, 30, 30, 238));
        p.drawRoundedRect(badgeRect, 3.0, 3.0);
        p.setFont(badgeFont);
        p.setPen(QColor(250, 250, 250));
        p.drawText(badgeRect, Qt::AlignCenter, text);
        p.restore();
    }

    if (m_cropMode) {
        const QRectF cr = normToScreen(m_cropNorm);

        // Dim everything outside the crop frame.
        p.setRenderHint(QPainter::Antialiasing, false);
        const QColor dim(0, 0, 0, 158);
        const QRectF irClip = ir.intersected(QRectF(rect()));
        const QRectF topBand(irClip.left(), irClip.top(), irClip.width(), std::max(0.0, cr.top() - irClip.top()));
        const QRectF bottomBand(irClip.left(), cr.bottom(), irClip.width(), std::max(0.0, irClip.bottom() - cr.bottom()));
        const QRectF leftBand(irClip.left(), cr.top(), std::max(0.0, cr.left() - irClip.left()), cr.height());
        const QRectF rightBand(cr.right(), cr.top(), std::max(0.0, irClip.right() - cr.right()), cr.height());
        p.fillRect(topBand, dim);
        p.fillRect(bottomBand, dim);
        p.fillRect(leftBand, dim);
        p.fillRect(rightBand, dim);

        // Rule-of-thirds inside the frame.
        drawThirds(p, cr, 92);

        // Crisp 1px border.
        QPen border(QColor(242, 242, 242));
        border.setWidthF(1.0);
        border.setCosmetic(true);
        p.setPen(border);
        p.setBrush(Qt::NoBrush);
        p.drawRect(QRectF(std::round(cr.left()) + 0.5, std::round(cr.top()) + 0.5,
                          std::floor(cr.width()) - 1.0, std::floor(cr.height()) - 1.0));

        // Eight small square handles.
        const QPointF c = cr.center();
        const QPointF pts[] = {
            cr.topLeft(), cr.topRight(), cr.bottomRight(), cr.bottomLeft(),
            QPointF(c.x(), cr.top()), QPointF(cr.right(), c.y()),
            QPointF(c.x(), cr.bottom()), QPointF(cr.left(), c.y()),
        };
        for (int i = 0; i < 8; ++i) {
            const double sz = i < 4 ? 7.0 : 5.0;
            const QRectF h(std::round(pts[i].x() - sz / 2.0), std::round(pts[i].y() - sz / 2.0), sz, sz);
            p.setPen(QPen(QColor(0, 0, 0), 1.0));
            p.setBrush(QColor(246, 246, 246));
            p.drawRect(h);
        }
    } else if (m_gridVisible) {
        p.setRenderHint(QPainter::Antialiasing, false);
        drawThirds(p, ir, 82);
    }
}

// ---------------------------------------------------------------------------
// Input events
// ---------------------------------------------------------------------------

void ImageCanvas::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    if (m_image.isNull())
        return;
    if (m_fitMode)
        m_center = QPointF(m_documentSize.width() / 2.0, m_documentSize.height() / 2.0);
    else
        clampCenter();
    notifyZoom();
    emit viewChanged();
}

void ImageCanvas::logMouseEvent(const char* what, const QMouseEvent* event) const
{
    if (!m_debugInput || !event)
        return;
    std::fprintf(stderr,
                 "[cf-input] %s type=%d button=%d buttons=0x%x source=%d pos=(%.1f,%.1f) "
                 "cropMode=%d dragging=%d handle=%d down=%d\n",
                 what, int(event->type()), int(event->button()), int(event->buttons()),
                 int(event->source()), event->position().x(), event->position().y(),
                 m_cropMode ? 1 : 0, m_draggingCrop ? 1 : 0, int(m_dragHandle),
                 m_cropButtonDown ? 1 : 0);
    std::fflush(stderr);
}

bool ImageCanvas::shouldIgnoreSynthesizedMouse(const QMouseEvent* event) const
{
    if (!cf::touch::isSynthesizedMouse(event) || !m_touchActive)
        return false;
    return m_touchPointCount >= 2 || m_touchPinching || m_touchCropDragging
        || m_touchTransformActive || m_touchHoldConsumed || m_touchBeforeAfterActive
        || m_touchMode == TouchMode::SinglePan;
}

void ImageCanvas::setTouchBeforeAfter(bool active)
{
    if (m_touchBeforeAfterActive == active)
        return;
    m_touchBeforeAfterActive = active;
    emit beforeAfterHoldChanged(active);
}

void ImageCanvas::finishTouchTransform()
{
    if (m_touchSettleTimer)
        m_touchSettleTimer->stop();
    const bool had = m_touchTransformActive;
    m_touchTransformActive = false;
    m_touchFastPreview = false;
    if (had)
        emit touchInteractionSettled();
}

void ImageCanvas::cancelTouchCropDrag()
{
    if (!m_touchCropDragging)
        return;
    const bool changed = m_cropNorm != m_touchDragStartRect;
    if (changed) {
        m_cropNorm = m_touchDragStartRect;
        emit cropChanged();
    }
    m_touchCropDragging = false;
    m_touchCropMoved = false;
    m_draggingCrop = false;
    m_cropButtonDown = false;
    m_dragHandle = Handle::None;
    m_hoverHandle = Handle::None;
    updateHoverCursor(QPointF(-10000.0, -10000.0));
    update();
}

void ImageCanvas::resetTouchState(bool cancelCropDrag)
{
    if (m_touchLongPressTimer)
        m_touchLongPressTimer->stop();
    if (m_touchSettleTimer)
        m_touchSettleTimer->stop();
    const bool hadTransform = m_touchTransformActive;
    const bool wasBefore = m_touchBeforeAfterActive;
    const bool wasTouchCrop = m_touchCropDragging;
    const bool wasLevel = m_levelDragging && m_touchActive && m_pickMode == PickMode::Level;

    if (wasTouchCrop) {
        if (cancelCropDrag) {
            if (m_cropNorm != m_touchDragStartRect) {
                m_cropNorm = m_touchDragStartRect;
                emit cropChanged();
            }
        }
        m_draggingCrop = false;
        m_cropButtonDown = false;
        m_dragHandle = Handle::None;
        m_hoverHandle = Handle::None;
    } else if (m_draggingCrop || m_cropButtonDown) {
        // Mouse / TrackPoint drag cancelled by grab loss or compositor cancel.
        m_draggingCrop = false;
        m_cropButtonDown = false;
        m_dragHandle = Handle::None;
        m_hoverHandle = Handle::None;
    }
    if (wasLevel) {
        m_levelDragging = false;
        update();
    }

    m_touchBeforeAfterActive = false;
    m_touchActive = false;
    m_touchPointCount = 0;
    m_touchPrimaryId = -1;
    m_touchMode = TouchMode::None;
    m_touchPinching = false;
    m_touchCropDragging = false;
    m_touchCropMoved = false;
    m_touchTransformActive = false;
    m_touchFastPreview = false;
    m_touchHoldConsumed = false;
    m_touchTapEligible = false;
    m_touchSwipeRecording = false;
    updateHoverCursor(QPointF(-10000.0, -10000.0));
    update();
    if (wasBefore)
        emit beforeAfterHoldChanged(false);
    if (hadTransform)
        emit touchInteractionSettled();
}

void ImageCanvas::beginTouchPinch(const QList<QEventPoint>& points)
{
    if (points.size() < 2 || m_image.isNull() || m_documentSize.isEmpty())
        return;
    const QPointF p0 = points.at(0).position();
    const QPointF p1 = points.at(1).position();
    const double dist = std::max(1.0, QLineF(p0, p1).length());
    const QPointF mid = (p0 + p1) * 0.5;
    const double fit = std::max(0.001, fitPhysicalScale());
    const double startPhys = physicalScale();
    const QPointF startCenter = m_fitMode
        ? QPointF(m_documentSize.width() / 2.0, m_documentSize.height() / 2.0)
        : m_center;

    cf::touch::PinchTransformInput in;
    in.viewportSize = QSizeF(width(), height());
    in.documentSize = QSizeF(m_documentSize.width(), m_documentSize.height());
    in.dpr = deviceScale();
    in.startPhysicalZoom = startPhys;
    in.minPhysicalZoom = fit;
    in.maxPhysicalZoom = 8.0;
    in.startCenterDoc = startCenter;
    in.startMid = mid;
    in.startDistance = dist;
    m_pinchState = cf::touch::beginPinch(in);

    m_touchPinching = true;
    m_touchPointCount = points.size();
    m_touchTransformActive = true;
    m_touchFastPreview = true;
    if (m_touchSettleTimer)
        m_touchSettleTimer->start();
}

void ImageCanvas::updateTouchPinch(const QList<QEventPoint>& points)
{
    if (points.size() < 2 || !m_touchPinching)
        return;
    const QPointF p0 = points.at(0).position();
    const QPointF p1 = points.at(1).position();
    const double dist = std::max(1.0, QLineF(p0, p1).length());
    const QPointF mid = (p0 + p1) * 0.5;

    const bool oldFit = m_fitMode;
    const double oldPhys = physicalScale();
    const QPointF oldCenter = m_center;
    const cf::touch::PinchTransformResult res = cf::touch::updatePinch(m_pinchState, mid, dist);

    m_fitMode = res.fitMode;
    if (res.fitMode) {
        m_zoom = 1.0;
        m_center = QPointF(m_documentSize.width() / 2.0, m_documentSize.height() / 2.0);
    } else {
        m_zoom = res.physicalZoom;
        m_center = res.centerDoc;
    }
    clampCenter();
    m_touchTransformActive = true;
    m_touchFastPreview = true;
    if (m_touchSettleTimer)
        m_touchSettleTimer->start();

    const bool zoomChanged = oldFit != m_fitMode
        || std::abs(oldPhys - physicalScale()) > 1e-6;
    const bool centerChanged = QLineF(oldCenter, m_center).length() > 1e-4;
    if (zoomChanged)
        notifyZoom();
    if (zoomChanged || centerChanged) {
        emit viewChanged();
        update();
    }
}

void ImageCanvas::zoomToActualAt(const QPointF& widgetPos)
{
    if (m_image.isNull() || m_documentSize.isEmpty())
        return;
    const QPointF imgBefore = widgetToImage(widgetPos);
    const double newPhys = 1.0;
    m_fitMode = false;
    m_zoom = newPhys;
    const double newLogical = newPhys / deviceScale();
    const QPointF viewCenter(width() / 2.0, height() / 2.0);
    m_center = imgBefore - (widgetPos - viewCenter) / newLogical;
    clampCenter();
    updateHoverCursor(widgetPos);
    notifyZoom();
    emit viewChanged();
    update();
}

void ImageCanvas::handleTouchEvent(QTouchEvent* event)
{
    const QEvent::Type type = event->type();
    const QList<QEventPoint> active = cf::touch::activePoints(event);

    if (type == QEvent::TouchCancel) {
        resetTouchState(true);
        return;
    }

    if (type == QEvent::TouchBegin) {
        if (active.isEmpty())
            return;
        m_touchActive = true;
        m_touchPointCount = active.size();
        m_touchPrimaryId = active.first().id();
        m_touchTapEligible = false;
        m_touchSwipeRecording = false;
        m_touchHoldConsumed = false;
        if (m_touchLongPressTimer)
            m_touchLongPressTimer->stop();
        if (m_touchSettleTimer)
            m_touchSettleTimer->stop();

        if (m_pickMode != PickMode::None) {
            const QPointF pos = active.first().position();
            m_touchStartPos = m_touchLastPos = pos;
            m_touchMode = TouchMode::Blocked;
            if (active.size() == 1) {
                m_touchTapEligible = (m_pickMode != PickMode::Level);
                if (m_pickMode == PickMode::Level) {
                    const QRectF ir = imageRect();
                    if (ir.contains(pos)) {
                        const QPointF img = widgetToImage(pos);
                        m_levelStartNorm = QPointF(clamp01(img.x() / m_documentSize.width()),
                                                   clamp01(img.y() / m_documentSize.height()));
                        m_levelCurrentNorm = m_levelStartNorm;
                        m_levelStartWidget = m_levelCurrentWidget = pos;
                        m_levelDragging = true;
                        update();
                    }
                }
            }
            return;
        }

        if (active.size() >= 2) {
            if (m_touchCropDragging)
                cancelTouchCropDrag();
            m_touchTapEligible = false;
            m_touchSwipeRecording = false;
            m_touchMode = TouchMode::Pinch;
            beginTouchPinch(active);
            updateTouchPinch(active);
            return;
        }

        const QPointF pos = active.first().position();
        m_touchStartPos = m_touchLastPos = pos;
        m_touchPointCount = 1;

        if (m_cropMode) {
            Handle h = resolveCropPressHandle(pos, true);
            if (h == Handle::None) {
                m_touchMode = TouchMode::Blocked;
                return;
            }
            setFocus(Qt::MouseFocusReason);
            const QPointF img = widgetToImage(pos);
            m_pressNorm = QPointF(clamp01(img.x() / m_documentSize.width()),
                                  clamp01(img.y() / m_documentSize.height()));
            m_touchPressNorm = m_pressNorm;
            m_pressWidgetPos = pos;
            m_touchPressWidgetPos = pos;
            m_dragStartRect = m_cropNorm;
            m_touchDragStartRect = m_cropNorm;
            m_dragMoved = false;
            m_touchCropMoved = false;
            m_dragHandle = h;
            m_touchDragHandle = h;
            m_hoverHandle = h;
            m_draggingCrop = true;
            m_cropButtonDown = true;
            m_touchCropDragging = true;
            m_touchMode = TouchMode::Blocked;
            updateHoverCursor(pos);
            return;
        }

        const double s = logicalScale();
        const bool canPan = !m_fitMode
            && !m_documentSize.isEmpty() && s > 0.0
            && (m_documentSize.width() * s > width() + 0.5
                || m_documentSize.height() * s > height() + 0.5);
        if (canPan) {
            m_touchMode = TouchMode::SinglePan;
            m_touchPanLastPos = pos;
        } else {
            m_touchMode = TouchMode::SingleSwipeCandidate;
            m_touchSwipeRecording = true;
        }
        m_touchTapEligible = true;
        if (m_touchLongPressTimer)
            m_touchLongPressTimer->start();
        return;
    }

    if (!m_touchActive)
        return;

    if (type == QEvent::TouchUpdate) {
        m_touchPointCount = active.size();

        if (m_touchMode == TouchMode::Pinch || active.size() >= 2) {
            if (!m_touchPinching) {
                if (m_touchCropDragging)
                    cancelTouchCropDrag();
                if (m_touchLongPressTimer)
                    m_touchLongPressTimer->stop();
                setTouchBeforeAfter(false);
                m_touchTapEligible = false;
                m_touchSwipeRecording = false;
                m_touchHoldConsumed = true;
                beginTouchPinch(active);
                m_touchMode = TouchMode::Pinch;
            }
            if (active.size() >= 2) {
                updateTouchPinch(active);
            } else if (active.size() == 1) {
                // One finger lifted during pinch: rebase softly, never jump.
                m_touchPinching = false;
                m_touchPointCount = 1;
                const QPointF rem = active.first().position();
                m_touchLastPos = rem;
                m_touchTapEligible = false;
                if (!m_cropMode && !m_fitMode) {
                    m_touchMode = TouchMode::SinglePan;
                    m_touchPanLastPos = rem;
                    m_touchHoldConsumed = false;
                } else {
                    m_touchMode = TouchMode::Blocked;
                    m_touchHoldConsumed = true;
                }
                if (m_touchSettleTimer)
                    m_touchSettleTimer->start();
            }
            return;
        }

        if (active.isEmpty())
            return;
        const QPointF pos = active.first().position();
        m_touchLastPos = pos;
        const double moved = QLineF(pos, m_touchStartPos).length();

        if (m_pickMode != PickMode::None) {
            if (m_pickMode == PickMode::Level && m_levelDragging) {
                const QRectF ir = imageRect();
                const QPointF img = widgetToImage(pos);
                m_levelCurrentNorm = QPointF(clamp01(img.x() / m_documentSize.width()),
                                             clamp01(img.y() / m_documentSize.height()));
                m_levelCurrentWidget = QPointF(std::clamp(pos.x(), ir.left(), ir.right()),
                                               std::clamp(pos.y(), ir.top(), ir.bottom()));
                update();
            } else if (moved > 10.0) {
                m_touchTapEligible = false;
            }
            return;
        }

        if (m_touchCropDragging) {
            if (!m_touchCropMoved && moved > 3.0)
                m_touchCropMoved = true;
            if (m_touchCropMoved) {
                m_dragMoved = true;
                const QPointF img = widgetToImage(pos);
                const QPointF pn(clamp01(img.x() / m_documentSize.width()),
                                 clamp01(img.y() / m_documentSize.height()));
                applyCropResize(pn);
            }
            return;
        }

        if (m_touchMode == TouchMode::Blocked) {
            if (m_touchBeforeAfterActive && moved > 10.0)
                setTouchBeforeAfter(false);
            return;
        }

        if (moved > 10.0) {
            if (m_touchLongPressTimer)
                m_touchLongPressTimer->stop();
            m_touchTapEligible = false;
        }
        if (m_touchBeforeAfterActive) {
            if (moved > 10.0) {
                setTouchBeforeAfter(false);
                m_touchMode = TouchMode::Blocked;
            }
            return;
        }
        if (m_touchMode == TouchMode::SinglePan) {
            const QPointF delta = pos - m_touchPanLastPos;
            m_touchPanLastPos = pos;
            if (m_touchHoldConsumed)
                return;
            if (!delta.isNull()) {
                const double s = logicalScale();
                if (s > 0.0) {
                    const QPointF before = m_center;
                    m_center -= delta / s;
                    clampCenter();
                    if (m_center != before) {
                        m_touchTransformActive = true;
                        m_touchFastPreview = true;
                        if (m_touchSettleTimer)
                            m_touchSettleTimer->start();
                        emit viewChanged();
                        update();
                    }
                }
            }
            return;
        }
        if (m_touchMode == TouchMode::SingleSwipeCandidate) {
            if (moved > 10.0)
                m_touchSwipeRecording = true;
            return;
        }
        return;
    }

    if (type == QEvent::TouchEnd) {
        QPointF endPos = m_touchLastPos;
        for (const QEventPoint& pt : event->points()) {
            if (pt.id() == m_touchPrimaryId) {
                endPos = pt.position();
                break;
            }
        }
        const double moved = QLineF(endPos, m_touchStartPos).length();
        const bool wasPinching = m_touchPinching;
        const bool wasBlocked = m_touchHoldConsumed || m_touchMode == TouchMode::Blocked;
        const bool wasPanning = m_touchMode == TouchMode::SinglePan && !m_touchPinching;

        if (m_touchLongPressTimer)
            m_touchLongPressTimer->stop();

        if (m_pickMode != PickMode::None) {
            if (m_pickMode == PickMode::Level && m_levelDragging) {
                m_levelDragging = false;
                const double dx = (m_levelCurrentNorm.x() - m_levelStartNorm.x()) * m_documentSize.width();
                const double dy = (m_levelCurrentNorm.y() - m_levelStartNorm.y()) * m_documentSize.height();
                if (std::hypot(dx, dy) >= 12.0) {
                    const double angle = std::atan2(dy, dx) * kRadToDeg;
                    emit levelLinePicked(m_levelStartNorm, m_levelCurrentNorm, angle);
                }
                update();
            } else if (m_touchTapEligible && moved < 10.0 && !m_documentSize.isEmpty()) {
                const QPointF img = widgetToImage(m_touchStartPos);
                const double nx = img.x() / m_documentSize.width();
                const double ny = img.y() / m_documentSize.height();
                if (nx >= 0.0 && nx <= 1.0 && ny >= 0.0 && ny <= 1.0) {
                    const int px = std::clamp(int(std::floor(nx * m_image.width())), 0, m_image.width() - 1);
                    const int py = std::clamp(int(std::floor(ny * m_image.height())), 0, m_image.height() - 1);
                    const QColor c = m_image.pixelColor(px, py);
                    emit colorPicked(c, nx, ny);
                }
            }
            resetTouchState(false);
            return;
        }

        if (m_touchCropDragging) {
            const bool click = !m_touchCropMoved;
            m_touchCropDragging = false;
            m_touchCropMoved = false;
            m_draggingCrop = false;
            m_cropButtonDown = false;
            if (click && m_cropNorm != m_touchDragStartRect) {
                m_cropNorm = m_touchDragStartRect;
                emit cropChanged();
            }
            m_dragHandle = Handle::None;
            m_hoverHandle = Handle::None;
            updateHoverCursor(endPos);
            update();
            resetTouchState(false);
            return;
        }

        if (m_touchBeforeAfterActive) {
            setTouchBeforeAfter(false);
            finishTouchTransform();
            resetTouchState(false);
            return;
        }

        if (wasPinching || m_touchMode == TouchMode::Pinch) {
            finishTouchTransform();
            resetTouchState(false);
            return;
        }
        const bool tapOrSwipeMode = m_touchMode == TouchMode::SinglePan
            || m_touchMode == TouchMode::SingleSwipeCandidate;
        if (!wasBlocked && tapOrSwipeMode) {
            if (moved < 10.0) {
                const qint64 now = m_touchClock.elapsed();
                if (m_lastTouchTapMs >= 0 && now - m_lastTouchTapMs <= 350
                    && QLineF(m_touchStartPos, m_lastTouchTapPos).length() <= 40.0) {
                    m_lastTouchTapMs = -1;
                    if (m_fitMode || physicalScale() <= fitPhysicalScale() + 1e-6)
                        zoomToActualAt(m_touchStartPos);
                    else
                        setFitMode();
                } else {
                    m_lastTouchTapMs = now;
                    m_lastTouchTapPos = m_touchStartPos;
                }
            } else if (m_touchMode == TouchMode::SingleSwipeCandidate && m_fitMode && !m_cropMode) {
                const double dx = endPos.x() - m_touchStartPos.x();
                const double dy = endPos.y() - m_touchStartPos.y();
                const int dir = cf::touch::classifyFitSwipe(dx, dy);
                if (dir != 0)
                    emit swipeNavigate(dir);
            }
            finishTouchTransform();
            resetTouchState(false);
            return;
        }
        if (wasPanning) {
            finishTouchTransform();
            resetTouchState(false);
            return;
        }
        finishTouchTransform();
        resetTouchState(false);
        return;
    }
}

bool ImageCanvas::event(QEvent* event)
{
    const QEvent::Type type = event ? event->type() : QEvent::None;
    if (event && (type == QEvent::TouchBegin || type == QEvent::TouchUpdate
                  || type == QEvent::TouchEnd || type == QEvent::TouchCancel)) {
        auto* te = static_cast<QTouchEvent*>(event);
        if (m_debugInput) {
            const char* gs = m_touchBeforeAfterActive ? "beforeAfter"
                : (m_touchPinching ? "pinch"
                : (m_touchCropDragging ? "cropDrag"
                : (m_touchActive ? "touch" : "idle")));
            char detail[144];
            std::snprintf(detail, sizeof(detail),
                          "cropMode=%d dragging=%d handle=%d beforeAfter=%d fastPreview=%d",
                          m_cropMode ? 1 : 0, m_draggingCrop ? 1 : 0, int(m_dragHandle),
                          m_touchBeforeAfterActive ? 1 : 0, m_touchFastPreview ? 1 : 0);
            cf::touch::logTouch("canvas", te, gs, detail);
        }
        if (m_image.isNull()) {
            if (type == QEvent::TouchCancel)
                resetTouchState(true);
            event->ignore();
            return false;
        }
        handleTouchEvent(te);
        event->accept();
        return true;
    }
    if (m_debugInput && event && type == QEvent::UngrabMouse) {
        std::fprintf(stderr, "[cf-input] event type=%d cropMode=%d dragging=%d down=%d\n",
                     int(type), m_cropMode ? 1 : 0, m_draggingCrop ? 1 : 0,
                     m_cropButtonDown ? 1 : 0);
        std::fflush(stderr);
    }
    if (event && type == QEvent::UngrabMouse) {
        // Normal releases clear these in mouseReleaseEvent() before Qt drops
        // the implicit grab. If the grab is lost mid-drag, do not stay stuck.
        m_panning = false;
        m_levelDragging = false;
        if (m_draggingCrop || m_cropButtonDown) {
            m_draggingCrop = false;
            m_cropButtonDown = false;
            m_dragHandle = Handle::None;
            m_hoverHandle = Handle::None;
            updateHoverCursor(QPointF(-10000.0, -10000.0));
            update();
        }
        resetTouchState(false);
    }
    return QWidget::event(event);
}

void ImageCanvas::mousePressEvent(QMouseEvent* event)
{
    logMouseEvent("press", event);
    if (shouldIgnoreSynthesizedMouse(event)) {
        event->accept();
        return;
    }
    if (m_image.isNull()) {
        QWidget::mousePressEvent(event);
        return;
    }
    const bool leftDown = event->buttons().testFlag(Qt::LeftButton)
        || event->button() == Qt::LeftButton;
    if (!leftDown) {
        QWidget::mousePressEvent(event);
        return;
    }
    const QPointF pos = event->position();

    if (m_pickMode == PickMode::Level) {
        const QRectF ir = imageRect();
        if (!ir.contains(pos)) {
            event->accept();
            return;
        }
        const QPointF img = widgetToImage(pos);
        m_levelStartNorm = QPointF(clamp01(img.x() / m_documentSize.width()),
                                   clamp01(img.y() / m_documentSize.height()));
        m_levelCurrentNorm = m_levelStartNorm;
        m_levelStartWidget = m_levelCurrentWidget = pos;
        m_levelDragging = true;
        setFocus(Qt::MouseFocusReason);
        update();
        event->accept();
        return;
    }

    if (m_pickMode != PickMode::None) {
        const QPointF img = widgetToImage(pos);
        if (m_documentSize.isEmpty())
            return;
        const double nx = img.x() / m_documentSize.width();
        const double ny = img.y() / m_documentSize.height();
        if (nx >= 0.0 && nx <= 1.0 && ny >= 0.0 && ny <= 1.0) {
            // Sample the displayed preview at the normalized position; all
            // consumers only need normalized coordinates for the pipeline.
            const int px = std::clamp(int(std::floor(nx * m_image.width())), 0, m_image.width() - 1);
            const int py = std::clamp(int(std::floor(ny * m_image.height())), 0, m_image.height() - 1);
            const QColor c = m_image.pixelColor(px, py);
            emit colorPicked(c, nx, ny);
        }
        event->accept();
        return;
    }

    if (m_cropMode) {
        // Hit-test crop handles before the imageRect() gate: full-frame
        // "Original" corners sit exactly on the image boundary and a
        // TrackPoint/mouse click a few pixels outside must still grab them.
        Handle h = resolveCropPressHandle(pos, false);
        if (h == Handle::None) {
            event->accept();
            return;
        }
        setFocus(Qt::MouseFocusReason);
        const QPointF img = widgetToImage(pos);
        m_pressNorm = QPointF(clamp01(img.x() / m_documentSize.width()),
                              clamp01(img.y() / m_documentSize.height()));
        m_pressWidgetPos = pos;
        m_dragStartRect = m_cropNorm;
        m_dragMoved = false;
        m_dragHandle = h;
        m_hoverHandle = h;
        m_draggingCrop = true;
        m_cropButtonDown = true;
        updateHoverCursor(pos);
        event->accept();
        return;
    }

    if (leftDown) {
        const double s = logicalScale();
        const bool canPan = !m_fitMode
            && (m_documentSize.width() * s > width() + 0.5
                || m_documentSize.height() * s > height() + 0.5);
        if (canPan) {
            m_panning = true;
            m_lastPanPos = pos;
            setCursor(Qt::ClosedHandCursor);
            event->accept();
            return;
        }
    }
    QWidget::mousePressEvent(event);
}

void ImageCanvas::mouseMoveEvent(QMouseEvent* event)
{
    logMouseEvent("move", event);
    if (shouldIgnoreSynthesizedMouse(event)) {
        event->accept();
        return;
    }
    if (m_image.isNull())
        return;
    const QPointF pos = event->position();

    if (m_pickMode == PickMode::Level) {
        if (m_levelDragging) {
            const QRectF ir = imageRect();
            const QPointF img = widgetToImage(pos);
            m_levelCurrentNorm = QPointF(clamp01(img.x() / m_documentSize.width()),
                                         clamp01(img.y() / m_documentSize.height()));
            m_levelCurrentWidget = QPointF(std::clamp(pos.x(), ir.left(), ir.right()),
                                           std::clamp(pos.y(), ir.top(), ir.bottom()));
            update();
        }
        event->accept();
        return;
    }

    if (m_panning) {
        const QPointF delta = pos - m_lastPanPos;
        m_lastPanPos = pos;
        const double s = logicalScale();
        if (s > 0.0) {
            const QPointF before = m_center;
            m_center -= delta / s;
            clampCenter();
            update();
            if (m_center != before)
                emit viewChanged();
        }
        event->accept();
        return;
    }

    // TrackPoint physical buttons and touchpad motion can arrive from
    // different logical sub-devices on Wayland. Never depend on event->button()
    // or device identity here: our own pressed state drives the active drag.
    if (m_cropMode && m_draggingCrop) {
        if (!m_dragMoved && QLineF(pos, m_pressWidgetPos).length() > 3.0)
            m_dragMoved = true;
        if (m_dragMoved) {
            const QPointF img = widgetToImage(pos);
            const QPointF pn(clamp01(img.x() / m_documentSize.width()),
                             clamp01(img.y() / m_documentSize.height()));
            applyCropResize(pn);
        }
        event->accept();
        return;
    }

    updateHoverCursor(pos);
    event->accept();
}

void ImageCanvas::mouseReleaseEvent(QMouseEvent* event)
{
    logMouseEvent("release", event);
    if (shouldIgnoreSynthesizedMouse(event)) {
        event->accept();
        return;
    }
    if (m_image.isNull()) {
        QWidget::mouseReleaseEvent(event);
        return;
    }
    const bool leftRelease = event->button() == Qt::LeftButton
        || !event->buttons().testFlag(Qt::LeftButton);
    if (!leftRelease) {
        QWidget::mouseReleaseEvent(event);
        return;
    }
    if (m_pickMode == PickMode::Level && m_levelDragging) {
        m_levelDragging = false;
        const double dx = (m_levelCurrentNorm.x() - m_levelStartNorm.x()) * m_documentSize.width();
        const double dy = (m_levelCurrentNorm.y() - m_levelStartNorm.y()) * m_documentSize.height();
        if (std::hypot(dx, dy) >= 12.0) {
            const double angle = std::atan2(dy, dx) * kRadToDeg;
            emit levelLinePicked(m_levelStartNorm, m_levelCurrentNorm, angle);
        }
        update();
        event->accept();
        return;
    }
    if (m_panning) {
        m_panning = false;
        updateHoverCursor(event->position());
        event->accept();
        return;
    }
    if (m_draggingCrop || m_cropButtonDown) {
        const bool wasClick = !m_dragMoved;
        m_draggingCrop = false;
        m_cropButtonDown = false;
        if (wasClick) {
            m_cropNorm = m_dragStartRect;
            emit cropChanged();
        }
        m_dragHandle = Handle::None;
        m_hoverHandle = Handle::None;
        updateHoverCursor(event->position());
        update();
        event->accept();
        return;
    }
    QWidget::mouseReleaseEvent(event);
}

void ImageCanvas::mouseDoubleClickEvent(QMouseEvent* event)
{
    if (shouldIgnoreSynthesizedMouse(event)) {
        event->accept();
        return;
    }
    if (m_image.isNull() || m_pickMode != PickMode::None
        || !(event->button() == Qt::LeftButton || event->buttons().testFlag(Qt::LeftButton))) {
        QWidget::mouseDoubleClickEvent(event);
        return;
    }
    if (m_cropMode) {
        if (normToScreen(m_cropNorm).contains(event->position())) {
            emit cropCommittedByDoubleClick();
            event->accept();
            return;
        }
        QWidget::mouseDoubleClickEvent(event);
        return;
    }
    toggleFitActual();
    event->accept();
}

void ImageCanvas::wheelEvent(QWheelEvent* event)
{
    if (m_image.isNull() || m_cropMode || m_pickMode != PickMode::None) {
        event->ignore();
        return;
    }
    const double delta = event->angleDelta().y();
    if (std::abs(delta) < 1.0) {
        event->ignore();
        return;
    }
    const double steps = std::clamp(delta / 120.0, -4.0, 4.0);
    const double factor = std::pow(1.18, steps);
    // Zoom factors are physical screen pixels per original pixel.
    const double oldPhys = physicalScale();
    const double newPhys = std::clamp(oldPhys * factor, 0.05, 8.0);
    if (std::abs(newPhys - oldPhys) < 1e-5) {
        event->accept();
        return;
    }
    const QPointF pos = event->position();
    const QRectF oldRect = imageRect();
    const double oldLogical = logicalScale();
    const double newLogical = newPhys / deviceScale();
    const QPointF imgBefore((pos.x() - oldRect.left()) / oldLogical,
                            (pos.y() - oldRect.top()) / oldLogical);

    m_fitMode = false;
    m_zoom = newPhys;
    const QPointF viewCenter(width() / 2.0, height() / 2.0);
    m_center = imgBefore - (pos - viewCenter) / newLogical;
    clampCenter();
    updateHoverCursor(pos);
    notifyZoom();
    emit viewChanged();
    update();
    event->accept();
}

void ImageCanvas::leaveEvent(QEvent* event)
{
    if (m_debugInput) {
        std::fprintf(stderr, "[cf-input] leave cropMode=%d dragging=%d down=%d\n",
                     m_cropMode ? 1 : 0, m_draggingCrop ? 1 : 0, m_cropButtonDown ? 1 : 0);
        std::fflush(stderr);
    }
    QWidget::leaveEvent(event);
    if (!m_panning && !m_draggingCrop) {
        m_hoverHandle = Handle::None;
        updateHoverCursor(QPointF(-10000.0, -10000.0));
    }
}
