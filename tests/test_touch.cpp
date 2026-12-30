// SPDX-License-Identifier: GPL-3.0-or-later
//
// Headless synthetic tests for Cutting Floor touch / multi-touch behavior:
// pinch-to-zoom math, swipe/slider classifiers, TouchCancel resets, QScroller
// TouchGesture setup on TABLE/FOLDERS/DEVELOP/Filmstrip/Print, and crop /
// TrackPoint mouse regression. Uses QtTest's synthetic touch device only;
// no physical touchscreen is required.

#include "ui/touchutils.h"
#include "ui/imagecanvas.h"
#include "ui/contactsheetwidget.h"
#include "ui/filmstrip.h"
#include "ui/paramslider.h"
#include "ui/collapsiblesection.h"
#include "ui/printdialog.h"
#include "mainwindow.h"

#include <QAbstractItemModel>
#include <QAbstractItemView>
#include <QAbstractScrollArea>
#include <QApplication>
#include <QComboBox>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QListView>
#include <QMouseEvent>
#include <QPushButton>
#include <QScroller>
#include <QScrollerProperties>
#include <QScrollArea>
#include <QScrollBar>
#include <QStandardItemModel>
#include <QTreeView>
#include <QSignalBlocker>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include <QTouchEvent>
#include <QTreeView>
#include <QVBoxLayout>

#include <cmath>
#include <cstdio>

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        ++g_checks;                                                                      \
        if (!(cond)) {                                                                   \
            ++g_failures;                                                                \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
        }                                                                                \
    } while (0)

#define CHECK_NEAR(a, b, eps) CHECK(std::abs(double(a) - double(b)) <= double(eps))

static void section(const char* name)
{
    std::printf("-- %s\n", name);
    std::fflush(stdout);
    QCoreApplication::processEvents();
}

static void showWidget(QWidget* w, const QSize& size = QSize(900, 620))
{
    w->resize(size);
    w->show();
    (void)QTest::qWaitForWindowExposed(w);
    w->activateWindow();
    QCoreApplication::processEvents();
}

static void touchPress(QWidget* target, QPointingDevice* dev, const QPoint& pos, int id = 0)
{
    QTest::touchEvent(target, dev).press(id, pos).commit();
    QCoreApplication::processEvents();
}

static void touchMove(QWidget* target, QPointingDevice* dev, const QPoint& pos, int id = 0)
{
    QTest::touchEvent(target, dev).move(id, pos).commit();
    QCoreApplication::processEvents();
}

static void touchRelease(QWidget* target, QPointingDevice* dev, const QPoint& pos, int id = 0)
{
    QTest::touchEvent(target, dev).release(id, pos).commit();
    QCoreApplication::processEvents();
}

static void touchTap(QWidget* target, QPointingDevice* dev, const QPoint& pos)
{
    touchPress(target, dev, pos);
    touchRelease(target, dev, pos);
}

// QScroller::grabGesture registers a new custom gesture type per target, so
// verify the stored TouchGesture grab + properties instead of a numeric enum.
static bool isTouchScroller(QWidget* vp)
{
    if (!vp || !QScroller::hasScroller(vp))
        return false;
    const Qt::GestureType g = QScroller::grabbedGesture(vp);
    return g != Qt::GestureType(0)
        && vp->property("cfTouchScrollGestureType").toInt() == int(g)
        && vp->property("cfTouchScrollGestureName").toString() == QLatin1String("TouchGesture");
}

static void touchDrag(QWidget* target, QPointingDevice* dev, const QPoint& from,
                      const QPoint& to, int steps = 8, int delayMs = 0)
{
    touchPress(target, dev, from);
    for (int i = 1; i <= steps; ++i) {
        const double t = double(i) / steps;
        const QPoint p(qRound(from.x() + (to.x() - from.x()) * t),
                       qRound(from.y() + (to.y() - from.y()) * t));
        touchMove(target, dev, p);
        if (delayMs > 0)
            QTest::qWait(delayMs);
    }
    touchRelease(target, dev, to);
}

static void sendTouchCancel(QWidget* target, QPointingDevice* dev)
{
    QTouchEvent cancel(QEvent::TouchCancel, dev, Qt::NoModifier, QList<QEventPoint>());
    QCoreApplication::sendEvent(target, &cancel);
    QCoreApplication::processEvents();
}

static QString writeTinyPng(const QString& dir, const QString& name, const QSize& size = QSize(160, 120))
{
    QImage img(size, QImage::Format_RGB888);
    img.fill(QColor(40, 80, 120));
    for (int y = 0; y < size.height(); ++y) {
        for (int x = 0; x < size.width(); ++x) {
            int c = img.pixelColor(x, y).red();
            c = std::clamp(c + ((x * 3 + y * 5) % 80), 0, 255);
            img.setPixelColor(x, y, QColor(c, c / 2, 255 - c));
        }
    }
    const QString path = QDir(dir).filePath(name);
    img.save(path, "PNG");
    return path;
}

// ===========================================================================
// Pure math / classifier tests
// ===========================================================================

static void testPureClassifiers()
{
    section("Touch classifiers (swipe, slider, pinch step)");
    using namespace cf::touch;

    CHECK(classifyFitSwipe(0, 0) == 0);
    CHECK(classifyFitSwipe(60, 0) == 0);      // < 75 px
    CHECK(classifyFitSwipe(89, 0) == 0);      // below 90 px threshold
    CHECK(classifyFitSwipe(-90, 0) == +1);    // left swipe => next
    CHECK(classifyFitSwipe(90, 0) == -1);     // right swipe => previous
    CHECK(classifyFitSwipe(-120, 20) == +1);
    CHECK(classifyFitSwipe(-120, 90) == 0);   // too vertical
    CHECK(classifyFitSwipe(20, -120) == 0);
    CHECK(classifyFitSwipe(100, 60) == -1);   // 100 > 60*1.5
    CHECK(classifyFitSwipe(100, 70) == 0);

    CHECK(classifySliderTouch(QPointF(2, 2)) == SliderDragDecision::Undecided);
    CHECK(classifySliderTouch(QPointF(0, 15)) == SliderDragDecision::VerticalScroll);
    CHECK(classifySliderTouch(QPointF(5, 15)) == SliderDragDecision::VerticalScroll);
    CHECK(classifySliderTouch(QPointF(10, 12)) == SliderDragDecision::Undecided);
    CHECK(classifySliderTouch(QPointF(20, 5)) == SliderDragDecision::Horizontal);
    CHECK(classifySliderTouch(QPointF(-20, 5)) == SliderDragDecision::Horizontal);
    CHECK(classifySliderTouch(QPointF(15, 10)) == SliderDragDecision::Horizontal);
    CHECK(classifySliderTouch(QPointF(0, 0), 10.0, 1.3, 120, 120)
          == SliderDragDecision::Horizontal);
    CHECK(classifySliderTouch(QPointF(0, 0), 10.0, 1.3, 119, 120)
          == SliderDragDecision::Undecided);
    CHECK(classifySliderTouch(QPointF(2, 30), 10.0, 1.3, 250, 120)
          == SliderDragDecision::VerticalScroll);

    PinchStepHysteresis h;
    h.reset(100.0);
    CHECK(h.update(110.0) == 0);
    CHECK(h.update(124.0) == 0);   // dead-band below 1.25
    CHECK(h.update(126.0) == +1);  // spread -> fewer columns
    CHECK(h.update(120.0) == 0);
    CHECK(h.update(100.0) == -1);  // 100/126 <= 0.80 -> more columns
    CHECK(h.update(110.0) == 0);
    CHECK(h.update(160.0) == +1);  // 160/100 >= 1.25
}

static void testPinchMath()
{
    section("Pinch-to-zoom + pan anchored math / clamps");
    using namespace cf::touch;

    PinchTransformInput in;
    in.viewportSize = QSizeF(1000, 700);
    in.documentSize = QSizeF(4000, 3500);
    in.dpr = 1.0;
    in.startPhysicalZoom = 0.5;
    in.minPhysicalZoom = 0.25;
    in.maxPhysicalZoom = 8.0;
    in.startCenterDoc = QPointF(2000, 1750);
    in.startMid = QPointF(300, 250);
    in.startDistance = 100.0;

    const PinchTransformState st = beginPinch(in);
    const QPointF viewCenter(500, 350);
    const QPointF expectedAnchor(2000, 1750);
    // anchor = center + (mid - viewCenter) / logicalScale
    CHECK_NEAR(st.anchorDoc.x(), expectedAnchor.x() - 400.0, 1e-6);
    CHECK_NEAR(st.anchorDoc.y(), expectedAnchor.y() - 200.0, 1e-6);

    // Pinch + move both fingers: the document pixel under the midpoint must
    // stay exactly under that midpoint.
    PinchTransformResult r = updatePinch(st, QPointF(350, 280), 150.0);
    CHECK(!r.fitMode);
    CHECK_NEAR(r.physicalZoom, 0.75, 1e-9);
    const double logical = r.physicalZoom;
    const QPointF mapped = viewCenter + (st.anchorDoc - r.centerDoc) * logical;
    CHECK_NEAR(mapped.x(), 350.0, 1e-6);
    CHECK_NEAR(mapped.y(), 280.0, 1e-6);
    // Simultaneous midpoint shift must not create a teleport: image pixel
    // under new midpoint remains the same anchor.
    PinchTransformResult r2 = updatePinch(st, QPointF(420, 300), 150.0);
    const QPointF mapped2 = viewCenter + (st.anchorDoc - r2.centerDoc) * logical;
    CHECK_NEAR(mapped2.x(), 420.0, 1e-6);
    CHECK_NEAR(mapped2.y(), 300.0, 1e-6);

    // min zoom clamp = minPhysicalZoom (fit) and centered Fit view
    PinchTransformResult rMin = updatePinch(st, QPointF(500, 350), 2.0);
    CHECK(rMin.fitMode);
    CHECK_NEAR(rMin.physicalZoom, 0.25, 1e-9);
    CHECK_NEAR(rMin.centerDoc.x(), 2000.0, 1e-9);
    CHECK_NEAR(rMin.centerDoc.y(), 1750.0, 1e-9);

    // max zoom clamp and pan clamp inside document bounds
    PinchTransformResult rMax = updatePinch(st, QPointF(-50000, -50000), 9000.0);
    CHECK(!rMax.fitMode);
    CHECK_NEAR(rMax.physicalZoom, 8.0, 1e-9);
    const QPointF c = clampedDocumentCenter(QPointF(99999, 99999), in.documentSize,
                                            in.viewportSize, 8.0);
    CHECK(c.x() >= 500.0 / 8.0 - 1e-6 && c.x() <= 4000.0 - 500.0 / 8.0 + 1e-6);
    CHECK(c.y() >= 350.0 / 8.0 - 1e-6 && c.y() <= 3500.0 - 350.0 / 8.0 + 1e-6);
    CHECK_NEAR(rMax.centerDoc.x(), c.x(), 1e-6);
    CHECK_NEAR(rMax.centerDoc.y(), c.y(), 1e-6);

    // Document smaller than viewport: center is locked to document center.
    const QPointF small = clampedDocumentCenter(QPointF(900, 900), QSizeF(100, 100),
                                                QSizeF(500, 400), 1.0);
    CHECK_NEAR(small.x(), 50.0, 1e-9);
    CHECK_NEAR(small.y(), 50.0, 1e-9);

    // Anchored center helper used for double-tap 1:1 at the tapped pixel.
    const QPointF anchored = anchoredDocumentCenter(QPointF(1600, 1300), QPointF(350, 280),
                                                    QSizeF(1000, 700), 0.75);
    CHECK_NEAR(anchored.x(), 1800.0, 1e-6);
    CHECK_NEAR(anchored.y(), 1300.0 + 70.0 / 0.75, 1e-6);
}

// ===========================================================================
// ImageCanvas touch tests
// ===========================================================================

static void testCanvasDoubleTapAndSwipe(QPointingDevice* dev)
{
    section("Canvas double-tap Fit<->1:1 at point & Fit swipe");
    ImageCanvas canvas;
    canvas.setImage(QImage(1600, 1200, QImage::Format_RGB888), QSize(1600, 1200));
    canvas.resetView();
    showWidget(&canvas, QSize(800, 600));
    CHECK(canvas.isFitMode());
    const double fitZoom = canvas.zoomPercent();
    CHECK(fitZoom < 60.0);

    // Double-tap at (600, 400) -> 1:1 centered on the tapped document pixel.
    const QPointF tapPos(600, 400);
    const double fitLogical = canvas.physicalScale() / canvas.devicePixelRatioF();
    const QPointF imgBefore(800.0 + (tapPos.x() - 400.0) / fitLogical,
                            600.0 + (tapPos.y() - 300.0) / fitLogical);
    touchTap(&canvas, dev, tapPos.toPoint());
    CHECK(canvas.isFitMode()); // single tap is neutral
    QTest::qWait(40);
    touchTap(&canvas, dev, tapPos.toPoint());
    CHECK(!canvas.isFitMode());
    CHECK_NEAR(canvas.zoomPercent(), 100.0, 0.5);
    const QRect vis = canvas.visibleDocumentRect();
    const QPointF visCenter = QRectF(vis).center();
    // After zooming to 1:1, the tapped pixel is mapped to widget (600,400):
    // center = anchor - (tap - viewCenter) / 1.0
    const QPointF expectedCenter = imgBefore - QPointF(tapPos.x() - 400.0,
                                                       tapPos.y() - 300.0);
    CHECK_NEAR(visCenter.x(), expectedCenter.x(), 1.5);
    CHECK_NEAR(visCenter.y(), expectedCenter.y(), 1.5);

    // Double-tap again toggles back to Fit.
    QTest::qWait(380); // clear double-tap window
    touchTap(&canvas, dev, QPoint(400, 300));
    QTest::qWait(40);
    touchTap(&canvas, dev, QPoint(400, 300));
    CHECK(canvas.isFitMode());

    // Fit swipe classifier integration: short / vertical do nothing,
    // clear horizontal >= 90 px navigates next/previous.
    int nav = 0;
    int lastDir = 0;
    QObject::connect(&canvas, &ImageCanvas::swipeNavigate, [&](int dir) {
        ++nav;
        lastDir = dir;
    });
    touchDrag(&canvas, dev, QPoint(450, 300), QPoint(400, 300), 5); // 50 px
    CHECK(nav == 0);
    touchDrag(&canvas, dev, QPoint(450, 300), QPoint(450, 180), 6); // vertical
    CHECK(nav == 0);
    touchDrag(&canvas, dev, QPoint(520, 300), QPoint(380, 300), 8); // left 140 px
    CHECK(nav == 1);
    CHECK(lastDir == +1);
    // double-tap window might have been reset by drag; right swipe previous
    touchDrag(&canvas, dev, QPoint(380, 300), QPoint(520, 300), 8);
    CHECK(nav == 2);
    CHECK(lastDir == -1);
}

static void testCanvasPinchLiftAndCancel(QPointingDevice* dev)
{
    section("Canvas pinch anchor, one-finger lift no jump, TouchCancel");
    ImageCanvas canvas;
    canvas.setImage(QImage(1600, 1200, QImage::Format_RGB888), QSize(1600, 1200));
    canvas.resetView();
    showWidget(&canvas, QSize(800, 600));
    const double fitZoom = canvas.zoomPercent();

    // Two fingers at (300,300) and (500,300): midpoint is viewport center.
    {
        auto seq = QTest::touchEvent(&canvas, dev);
        seq.press(0, QPoint(300, 300)).press(1, QPoint(500, 300)).commit();
    }
    QCoreApplication::processEvents();
    CHECK(canvas.isTouchActive());
    CHECK(canvas.isPinching());

    // Spread both fingers around the center: 200 -> 300 px => 1.5x.
    {
        auto seq = QTest::touchEvent(&canvas, dev);
        seq.move(0, QPoint(250, 300)).move(1, QPoint(550, 300)).commit();
    }
    QCoreApplication::processEvents();
    const double zoomed = canvas.zoomPercent();
    CHECK_NEAR(zoomed, fitZoom * 1.5, 0.8);
    CHECK(canvas.isTouchTransforming());
    QRect visAfterPinch = canvas.visibleDocumentRect();
    const QPointF centerAfterPinch = QRectF(visAfterPinch).center();
    CHECK_NEAR(centerAfterPinch.x(), 800.0, 2.0);
    CHECK_NEAR(centerAfterPinch.y(), 600.0, 2.0);

    // Lift one finger: state moves softly to 1-finger pan with no teleport.
    {
        auto seq = QTest::touchEvent(&canvas, dev);
        seq.release(0, QPoint(250, 300)).move(1, QPoint(550, 300)).commit();
    }
    QCoreApplication::processEvents();
    CHECK(!canvas.isPinching());
    CHECK_NEAR(canvas.zoomPercent(), zoomed, 0.1);
    const QPointF centerAfterLift = QRectF(canvas.visibleDocumentRect()).center();
    CHECK_NEAR(centerAfterLift.x(), centerAfterPinch.x(), 1.0);
    CHECK_NEAR(centerAfterLift.y(), centerAfterPinch.y(), 1.0);

    // Move remaining finger 20 px: should pan smoothly, not jump half screen.
    const double logical = canvas.physicalScale() / canvas.devicePixelRatioF();
    touchMove(&canvas, dev, QPoint(560, 300), 1);
    const QPointF centerAfterPan = QRectF(canvas.visibleDocumentRect()).center();
    CHECK(centerAfterPan.x() < centerAfterLift.x());
    const double movedDoc = centerAfterLift.x() - centerAfterPan.x();
    CHECK_NEAR(movedDoc, 10.0 / logical, 2.5);
    CHECK(movedDoc < 100.0);
    touchRelease(&canvas, dev, QPoint(560, 300), 1);
    QCoreApplication::processEvents();

    // TouchCancel during pinch resets every flag.
    {
        auto seq = QTest::touchEvent(&canvas, dev);
        seq.press(0, QPoint(300, 300)).press(1, QPoint(500, 300)).commit();
    }
    QCoreApplication::processEvents();
    {
        auto seq = QTest::touchEvent(&canvas, dev);
        seq.move(0, QPoint(270, 300)).move(1, QPoint(540, 300)).commit();
    }
    QCoreApplication::processEvents();
    CHECK(canvas.isPinching());
    sendTouchCancel(&canvas, dev);
    // QTest platform may still consider points down; release them cleanly.
    QTest::touchEvent(&canvas, dev).release(0, QPoint(270, 300))
        .move(1, QPoint(540, 300)).commit();
    QTest::touchEvent(&canvas, dev).release(1, QPoint(540, 300)).commit();
    QCoreApplication::processEvents();
    CHECK(!canvas.isTouchActive());
    CHECK(!canvas.isPinching());
    CHECK(!canvas.isTouchTransforming());
    CHECK(!canvas.isBeforeAfterTouchActive());
    CHECK(!canvas.isCropTouchDragging());
}

static void testCanvasLongPressAndCancel(QPointingDevice* dev)
{
    section("Canvas long-press before/after & TouchCancel");
    ImageCanvas canvas;
    canvas.setImage(QImage(1600, 1200, QImage::Format_RGB888), QSize(1600, 1200));
    canvas.resetView();
    showWidget(&canvas, QSize(800, 600));
    QList<bool> states;
    QObject::connect(&canvas, &ImageCanvas::beforeAfterHoldChanged, [&](bool held) {
        states.append(held);
    });

    // Long press ~450 ms -> held=true; release -> false.
    touchPress(&canvas, dev, QPoint(400, 300));
    QTest::qWait(500);
    QCoreApplication::processEvents();
    CHECK(canvas.isBeforeAfterTouchActive());
    CHECK(!states.isEmpty() && states.last() == true);
    touchRelease(&canvas, dev, QPoint(400, 300));
    CHECK(!canvas.isBeforeAfterTouchActive());
    CHECK(states.size() >= 2 && states.last() == false);

    // Moving > 10 px before 450 ms cancels the long press.
    states.clear();
    touchPress(&canvas, dev, QPoint(400, 300));
    QTest::qWait(120);
    touchMove(&canvas, dev, QPoint(440, 300));
    QTest::qWait(420);
    CHECK(!canvas.isBeforeAfterTouchActive());
    CHECK(states.isEmpty());
    touchRelease(&canvas, dev, QPoint(440, 300));

    // Cancel while held must clear before/after and emit release.
    states.clear();
    touchPress(&canvas, dev, QPoint(400, 300));
    QTest::qWait(500);
    CHECK(canvas.isBeforeAfterTouchActive());
    sendTouchCancel(&canvas, dev);
    CHECK(!canvas.isBeforeAfterTouchActive());
    CHECK(!states.isEmpty() && states.last() == false);
    QTest::touchEvent(&canvas, dev).release(0, QPoint(400, 300)).commit();
    QCoreApplication::processEvents();

    // Double-tap window from previous taps should not interfere after waits.
    QTest::qWait(380);
}

static void testCanvasCropTouchAndTrackPoint(QPointingDevice* dev)
{
    section("Canvas Crop touch hit-zone, 2-finger cancel, TrackPoint mouse");
    ImageCanvas canvas;
    canvas.setImage(QImage(1600, 1200, QImage::Format_RGB888), QSize(1600, 1200));
    canvas.resetView();
    showWidget(&canvas, QSize(800, 600));
    canvas.setCropMode(true, QRectF(0.2, 0.2, 0.6, 0.6));
    QCoreApplication::processEvents();
    const QRectF initial = canvas.cropRectNormalized();
    CHECK_NEAR(initial.x(), 0.2, 1e-6);
    CHECK_NEAR(initial.width(), 0.6, 1e-6);

    // Mouse/TrackPoint crop drag regression: move events arrive with
    // Qt::NoButton but buttons() still carries LeftButton, from a non-
    // synthesized source. Must resize the crop exactly as before.
    const double fitLogical = canvas.physicalScale() / canvas.devicePixelRatioF();
    const QSizeF imgSize(1600.0 * fitLogical, 1200.0 * fitLogical);
    const QPointF imgOrigin((800.0 - imgSize.width()) / 2.0, (600.0 - imgSize.height()) / 2.0);
    const QPointF cropBr = imgOrigin + QPointF((0.2 + 0.6) * imgSize.width(),
                                              (0.2 + 0.6) * imgSize.height());
    QMouseEvent press(QEvent::MouseButtonPress, cropBr,
                      QPointF(canvas.mapToGlobal(cropBr.toPoint())),
                      Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(&canvas, &press);
    const QPointF movePos(cropBr.x() - 80.0, cropBr.y() - 50.0);
    QMouseEvent move(QEvent::MouseMove, movePos,
                     QPointF(canvas.mapToGlobal(movePos.toPoint())),
                     Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(&canvas, &move);
    QMouseEvent release(QEvent::MouseButtonRelease, movePos,
                        QPointF(canvas.mapToGlobal(movePos.toPoint())),
                        Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QCoreApplication::sendEvent(&canvas, &release);
    const QRectF afterMouse = canvas.cropRectNormalized();
    CHECK(afterMouse.width() < initial.width() - 0.01);
    CHECK(afterMouse.height() < initial.height() - 0.01);

    // Touch drag corner with enlarged 26 px hit radius: finger misses the
    // exact corner by ~18 px yet still grabs the corner handle.
    canvas.setCropMode(true, QRectF(0.2, 0.2, 0.6, 0.6));
    QCoreApplication::processEvents();
    const QRectF base = canvas.cropRectNormalized();
    const QPointF br = imgOrigin + QPointF((0.2 + 0.6) * imgSize.width(),
                                          (0.2 + 0.6) * imgSize.height());
    const QPoint touchGrab = (br + QPointF(-18, -16)).toPoint();
    touchPress(&canvas, dev, touchGrab);
    CHECK(canvas.isCropTouchDragging());
    touchMove(&canvas, dev, touchGrab + QPoint(-40, -30));
    const QRectF afterTouch = canvas.cropRectNormalized();
    CHECK(afterTouch.width() < base.width() - 0.005);
    // Second finger during crop drag cancels unfinished drag first.
    {
        auto seq = QTest::touchEvent(&canvas, dev);
        seq.move(0, touchGrab + QPoint(-40, -30)).press(1, QPoint(350, 300)).commit();
    }
    QCoreApplication::processEvents();
    CHECK(!canvas.isCropTouchDragging());
    // Reverting unfinished drag returns to the starting crop rect.
    CHECK_NEAR(canvas.cropRectNormalized().width(), base.width(), 1e-6);
    // Two-finger pinch zoom works inside Crop without changing crop rect.
    const double cropFitZoom = canvas.zoomPercent();
    {
        auto seq = QTest::touchEvent(&canvas, dev);
        seq.move(0, QPoint(614, 440)).move(1, QPoint(310, 260)).commit();
    }
    QCoreApplication::processEvents();
    CHECK(!canvas.isFitMode());
    CHECK(canvas.zoomPercent() > cropFitZoom * 1.1);
    CHECK_NEAR(canvas.cropRectNormalized().width(), base.width(), 1e-6);
    sendTouchCancel(&canvas, dev);
    QTest::touchEvent(&canvas, dev).release(0, touchGrab)
        .move(1, QPoint(350, 300)).commit();
    QTest::touchEvent(&canvas, dev).release(1, QPoint(350, 300)).commit();
    QCoreApplication::processEvents();
    CHECK(!canvas.isCropTouchDragging());
    CHECK(!canvas.isTouchActive());
}

// ===========================================================================
// ParamSlider touch arbitration
// ===========================================================================

static void testSliderTouchArbitration(QPointingDevice* dev)
{
    section("ParamSlider vertical-scroll vs horizontal-slider & Undo signals");
    QScrollArea area;
    area.setWidgetResizable(true);
    area.setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto* content = new QWidget(&area);
    auto* lay = new QVBoxLayout(content);
    lay->setContentsMargins(4, 4, 4, 4);
    lay->setSpacing(4);
    QList<ParamSlider*> sliders;
    for (int i = 0; i < 24; ++i) {
        auto* s = new ParamSlider(QStringLiteral("Param %1").arg(i), 0, 100, 50, content);
        s->setFixedHeight(27);
        lay->addWidget(s);
        sliders.append(s);
    }
    lay->addStretch(1);
    area.setWidget(content);
    cf::touch::enableTouchScroll(&area, Qt::Vertical);
    cf::touch::setTouchScrollDragStart(&area, 10);
    showWidget(&area, QSize(340, 240));
    QCoreApplication::processEvents();
    CHECK(area.verticalScrollBar()->maximum() > 50);

    // Choose the first slider visible in the viewport.
    ParamSlider* s0 = sliders.first();
    QSlider* slider0 = s0->slider();
    int changed = 0, pressed = 0, released = 0;
    QObject::connect(s0, &ParamSlider::valueChanged, [&](int) { ++changed; });
    QObject::connect(s0, &ParamSlider::sliderPressed, [&]() { ++pressed; });
    QObject::connect(s0, &ParamSlider::sliderReleased, [&]() { ++released; });
    const QPoint sliderCenter = slider0->mapTo(area.viewport(), slider0->rect().center());
    CHECK(area.viewport()->rect().contains(sliderCenter));

    // Horizontal drag adjusts the slider and emits balanced press/release.
    touchDrag(area.viewport(), dev, sliderCenter + QPoint(-20, 0),
              sliderCenter + QPoint(45, 0), 6);
    CHECK(pressed == 1);
    CHECK(released == 1);
    CHECK(changed >= 1);
    CHECK(s0->value() > 50);

    // Reset value to 50 for vertical scroll test.
    {
        const QSignalBlocker b(s0);
        s0->setValue(50);
    }
    changed = pressed = released = 0;
    const int scrollBefore = area.verticalScrollBar()->value();
    // Vertical drag starting on the slider: must return value, not emit value
    // changes / Undo signals, and scroll the enclosing panel through QScroller.
    touchDrag(area.viewport(), dev, sliderCenter + QPoint(0, 60),
              sliderCenter + QPoint(2, -70), 8);
    CHECK(pressed == 0);
    CHECK(released == 0);
    CHECK(changed == 0);
    CHECK(s0->value() == 50);
    QTest::qWait(180);
    QCoreApplication::processEvents();
    const int scrollAfter = area.verticalScrollBar()->value();
    CHECK(scrollAfter > scrollBefore);

    // Return scroll to top for hold test (stop inertia first).
    if (QScroller* scArea = QScroller::scroller(area.viewport()))
        scArea->stop();
    area.verticalScrollBar()->setValue(0);
    QCoreApplication::processEvents();
    s0->setValue(50);
    changed = pressed = released = 0;
    slider0->setFocus();
    const QPoint sc2 = slider0->mapTo(area.viewport(), slider0->rect().center());
    touchPress(area.viewport(), dev, sc2);
    QTest::qWait(135); // deliberate ~120 ms hold -> locks slider mode
    QCoreApplication::processEvents();
    CHECK(pressed == 1);
    touchMove(area.viewport(), dev, sc2 + QPoint(35, 0));
    touchRelease(area.viewport(), dev, sc2 + QPoint(35, 0));
    CHECK(changed >= 1);
    CHECK(s0->value() > 50);
    CHECK(released == 1);

    // TouchCancel while sliding restores the start value and clears flags.
    if (QScroller* scArea = QScroller::scroller(area.viewport()))
        scArea->stop();
    area.verticalScrollBar()->setValue(0);
    QCoreApplication::processEvents();
    s0->setValue(50);
    changed = pressed = released = 0;
    touchPress(area.viewport(), dev, sc2);
    touchMove(area.viewport(), dev, sc2 + QPoint(50, 0));
    CHECK(s0->value() != 50);
    sendTouchCancel(area.viewport(), dev);
    QTest::touchEvent(area.viewport(), dev).release(0, sc2 + QPoint(50, 0)).commit();
    QCoreApplication::processEvents();
    CHECK(s0->value() == 50);
    CHECK(pressed == released);
}

// ===========================================================================
// TABLE / Filmstrip / MainWindow QScroller wiring
// ===========================================================================

static QStringList makePhotoFiles(const QString& dir, int count)
{
    QStringList paths;
    for (int i = 0; i < count; ++i)
        paths << writeTinyPng(dir, QStringLiteral("IMG_%1.png").arg(i, 2, 10, QLatin1Char('0')));
    return paths;
}

static void testContactSheetTouch(QPointingDevice* dev, const QString& dir)
{
    section("TABLE touch: tap/double/long, pinch COLS, Cancel, QScroller");
    const QStringList files = makePhotoFiles(dir + QStringLiteral("/table"), 16);
    QList<ContactSheetItem> items;
    for (int i = 0; i < files.size(); ++i)
        items.append(ContactSheetItem{files.at(i), QFileInfo(files.at(i)).fileName(), false});

    ContactSheetWidget sheet;
    sheet.setItems(items, 0);
    sheet.setColumns(5);
    sheet.setCurrentRow(0, false);
    showWidget(&sheet, QSize(760, 620));
    QCoreApplication::processEvents();

    QWidget* vp = sheet.viewport();
    CHECK(vp->testAttribute(Qt::WA_AcceptTouchEvents));
    CHECK(sheet.testAttribute(Qt::WA_AcceptTouchEvents));
    CHECK(isTouchScroller(vp));
    QScroller* sc = QScroller::scroller(vp);
    CHECK(sc != nullptr);
    const QScrollerProperties props = sc->scrollerProperties();
    CHECK(props.scrollMetric(QScrollerProperties::VerticalOvershootPolicy).toInt()
          == QScrollerProperties::OvershootAlwaysOff);
    CHECK(props.scrollMetric(QScrollerProperties::HorizontalOvershootPolicy).toInt()
          == QScrollerProperties::OvershootAlwaysOff);
    const int dragPx = vp->property("cfTouchDragStartResolvedPx").toInt();
    CHECK(dragPx >= 9 && dragPx <= 11);
    CHECK(std::abs(props.scrollMetric(QScrollerProperties::DecelerationFactor).toDouble() - 0.135) < 1e-6);
    CHECK(std::abs(props.scrollMetric(QScrollerProperties::MaximumVelocity).toDouble() - 0.65) < 1e-6);
    CHECK(props.scrollMetric(QScrollerProperties::FrameRate).toInt() == QScrollerProperties::Fps60);
    CHECK(sheet.horizontalScrollBarPolicy() == Qt::ScrollBarAlwaysOff);

    auto rowPoint = [&](int row) {
        const QPoint global = sheet.cellCenterGlobal(row);
        return vp->mapFromGlobal(global);
    };

    // Tap selects frame.
    const QPoint p2 = rowPoint(2);
    touchTap(vp, dev, p2);
    QTest::qWait(400);
    CHECK(sheet.currentRow() == 2);

    // Double tap opens frame (rowActivated).
    int activated = -1;
    QObject::connect(&sheet, &ContactSheetWidget::rowActivated, [&](int row) { activated = row; });
    const QPoint p4 = rowPoint(4);
    touchTap(vp, dev, p4);
    QTest::qWait(60);
    touchTap(vp, dev, p4);
    CHECK(activated == 4);
    CHECK(sheet.currentRow() == 4);
    QTest::qWait(400);

    // Keyboard Hold Space preview overlay closes on touch release.
    sheet.startPreview();
    CHECK(sheet.isPreviewActive());
    touchTap(vp, dev, QPoint(120, 70));
    CHECK(!sheet.isPreviewActive());

    // Long tap ~450 ms opens Hold Space preview; release closes it.
    const QPoint p1 = rowPoint(1);
    touchPress(vp, dev, p1);
    QTest::qWait(520);
    QCoreApplication::processEvents();
    CHECK(sheet.isPreviewActive());
    touchRelease(vp, dev, p1);
    CHECK(!sheet.isPreviewActive());

    // Moving before 450 ms cancels the long tap and does not open preview.
    touchPress(vp, dev, p1);
    QTest::qWait(120);
    touchMove(vp, dev, p1 + QPoint(0, 35));
    QTest::qWait(420);
    CHECK(!sheet.isPreviewActive());
    touchRelease(vp, dev, p1 + QPoint(0, 35));

    // Pinch spread increases zoom -> fewer columns (5 -> 4), pauses QScroller.
    int cols = -1;
    QObject::connect(&sheet, &ContactSheetWidget::columnsChanged, [&](int c) { cols = c; });
    const QPoint c0(420, 280), c1(600, 280);
    {
        auto seq = QTest::touchEvent(vp, dev);
        seq.press(0, c0).press(1, c1).commit();
    }
    QCoreApplication::processEvents();
    CHECK(sheet.isTouchPinching());
    CHECK(cf::touch::isTouchScrollPaused(&sheet));
    {
        auto seq = QTest::touchEvent(vp, dev);
        seq.move(0, QPoint(360, 280)).move(1, QPoint(660, 280)).commit(); // 1.25x
    }
    QCoreApplication::processEvents();
    CHECK(sheet.columns() == 4);
    CHECK(cols == 4);
    // Release both -> scroller resumes.
    {
        auto seq = QTest::touchEvent(vp, dev);
        seq.release(0, QPoint(360, 280)).release(1, QPoint(660, 280)).commit();
    }
    QCoreApplication::processEvents();
    CHECK(!sheet.isTouchPinching());
    CHECK(!sheet.isTouchSequenceActive());
    CHECK(!cf::touch::isTouchScrollPaused(&sheet));
    CHECK(isTouchScroller(vp));

    // Pinch-in returns to 5 columns.
    {
        auto seq = QTest::touchEvent(vp, dev);
        seq.press(0, QPoint(300, 280)).press(1, QPoint(700, 280)).commit();
    }
    QCoreApplication::processEvents();
    {
        auto seq = QTest::touchEvent(vp, dev);
        seq.move(0, QPoint(365, 280)).move(1, QPoint(635, 280)).commit(); // 0.675 <0.80
    }
    QCoreApplication::processEvents();
    CHECK(sheet.columns() == 5);
    // TouchCancel during pinch resets flags and resumes QScroller.
    CHECK(sheet.isTouchPinching());
    sendTouchCancel(vp, dev);
    QTest::touchEvent(vp, dev).release(0, QPoint(365, 280))
        .move(1, QPoint(635, 280)).commit();
    QTest::touchEvent(vp, dev).release(1, QPoint(635, 280)).commit();
    QCoreApplication::processEvents();
    CHECK(!sheet.isTouchSequenceActive());
    CHECK(!sheet.isTouchPinching());
    CHECK(!cf::touch::isTouchScrollPaused(&sheet));

    // 1-finger vertical kinetic scroll on TABLE (QScroller TouchGesture).
    const int tableScrollBefore = sheet.verticalScrollBar()->value();
    int unexpectedActivation = -1;
    QObject::connect(&sheet, &ContactSheetWidget::rowActivated,
                     [&](int row) { unexpectedActivation = row; });
    touchDrag(vp, dev, QPoint(380, 470), QPoint(380, 260), 8);
    QTest::qWait(160);
    QCoreApplication::processEvents();
    CHECK(sheet.verticalScrollBar()->value() > tableScrollBefore);
    CHECK(unexpectedActivation == -1);
    if (QScroller* scSheet = QScroller::scroller(vp))
        scSheet->stop();
}

static void testFilmstripTouch(QPointingDevice* dev, const QString& dir)
{
    section("Filmstrip touch: QScroller horizontal + tap activation");
    const QStringList files = makePhotoFiles(dir + QStringLiteral("/strip"), 18);
    FilmstripWidget strip;
    strip.setFiles(files, 0);
    showWidget(&strip, QSize(700, 120));
    QCoreApplication::processEvents();
    auto* view = strip.findChild<QListView*>(QStringLiteral("filmstripView"));
    CHECK(view != nullptr);
    if (!view)
        return;
    QWidget* vp = view->viewport();
    CHECK(vp->testAttribute(Qt::WA_AcceptTouchEvents));
    CHECK(isTouchScroller(vp));
    CHECK(view->horizontalScrollMode() == QAbstractItemView::ScrollPerPixel);
    CHECK(view->verticalScrollMode() == QAbstractItemView::ScrollPerPixel);
    CHECK(view->verticalScrollBarPolicy() == Qt::ScrollBarAlwaysOff);
    QScrollerProperties props = QScroller::scroller(vp)->scrollerProperties();
    CHECK(props.scrollMetric(QScrollerProperties::HorizontalOvershootPolicy).toInt()
          == QScrollerProperties::OvershootAlwaysOff);
    CHECK(props.scrollMetric(QScrollerProperties::VerticalOvershootPolicy).toInt()
          == QScrollerProperties::OvershootAlwaysOff);
    const int dragPx = vp->property("cfTouchDragStartResolvedPx").toInt();
    CHECK(dragPx >= 12 && dragPx <= 14);
    auto* hbar = strip.findChild<QScrollBar*>(QStringLiteral("filmstripScrollbar"));
    CHECK(hbar != nullptr && hbar->height() == 13);

    // Tap on a visible thumbnail activates its row.
    int activated = -1;
    QObject::connect(&strip, &FilmstripWidget::rowActivated, [&](int row) { activated = row; });
    const QModelIndex idx0 = view->model()->index(0, 0);
    const QPoint center0 = view->visualRect(idx0).center();
    touchTap(vp, dev, center0);
    QTest::qWait(30);
    CHECK(activated == 0);

    // Horizontal flick scrolls the strip (QScroller inertia) without
    // activating a different frame.
    activated = -1;
    const int before = view->horizontalScrollBar()->value();
    touchDrag(vp, dev, QPoint(vp->width() - 80, vp->height() / 2),
              QPoint(80, vp->height() / 2), 8);
    QTest::qWait(350);
    QCoreApplication::processEvents();
    CHECK(view->horizontalScrollBar()->value() > before);
    CHECK(activated == -1);

    // TouchCancel resets widget-local touch flags cleanly.
    touchPress(vp, dev, QPoint(200, 40));
    touchMove(vp, dev, QPoint(120, 40));
    sendTouchCancel(vp, dev);
    QTest::touchEvent(vp, dev).release(0, QPoint(120, 40)).commit();
    QCoreApplication::processEvents();
}

static void testScrollAreaArbiterTap(QPointingDevice* dev)
{
    section("Scroll-area arbiter: header/button taps & vertical scroll");
    QScrollArea area;
    area.setWidgetResizable(true);
    area.setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto* content = new QWidget(&area);
    auto* lay = new QVBoxLayout(content);
    lay->setContentsMargins(0, 0, 0, 0);
    lay->setSpacing(0);
    CollapsibleSection* sec = new CollapsibleSection(QStringLiteral("LIGHT"), true, QString(), 29, content);
    lay->addWidget(sec);
    QWidget* secContent = sec->contentWidget();
    auto* btn = new QPushButton(QStringLiteral("Tap Me"), secContent);
    btn->setFocusPolicy(Qt::NoFocus);
    btn->setFixedHeight(27);
    sec->contentLayout()->addWidget(btn);
    for (int i = 0; i < 20; ++i) {
        auto* extra = new CollapsibleSection(QStringLiteral("SECTION %1").arg(i), false, QString(), 29, content);
        lay->addWidget(extra);
    }
    lay->addStretch(1);
    area.setWidget(content);
    cf::touch::enableTouchScroll(&area, Qt::Vertical);
    showWidget(&area, QSize(340, 240));
    QCoreApplication::processEvents();
    CHECK(area.verticalScrollBar()->maximum() > 100);

    QWidget* vp = area.viewport();
    QWidget* hdr = sec->headerWidget();
    const QPoint headerPos = hdr->mapTo(vp, hdr->rect().center());
    CHECK(sec->isExpanded());
    touchTap(vp, dev, headerPos);
    CHECK(!sec->isExpanded());
    touchTap(vp, dev, headerPos);
    CHECK(sec->isExpanded());

    int clicks = 0;
    QObject::connect(btn, &QPushButton::clicked, [&]() { ++clicks; });
    const QPoint btnPos = btn->mapTo(vp, btn->rect().center());
    touchTap(vp, dev, btnPos);
    CHECK(clicks == 1);

    // Vertical scroll starting on content (not a slider) uses QScroller.
    const int before = area.verticalScrollBar()->value();
    touchDrag(vp, dev, QPoint(120, 200), QPoint(120, 60), 8);
    QTest::qWait(160);
    QCoreApplication::processEvents();
    CHECK(area.verticalScrollBar()->value() > before);
    if (QScroller* sc = QScroller::scroller(vp))
        sc->stop();
}

static void testFolderTreeTouch(QPointingDevice* dev)
{
    section("FOLDERS tree: TouchGesture tap opens & swipe scrolls without click");
    QStandardItemModel model;
    for (int i = 0; i < 60; ++i) {
        auto* it = new QStandardItem(QStringLiteral("Folder %1").arg(i));
        it->setSizeHint(QSize(120, 28));
        model.appendRow(it);
    }
    QTreeView view;
    view.setModel(&model);
    view.setHeaderHidden(true);
    view.setUniformRowHeights(true);
    view.setFrameShape(QFrame::NoFrame);
    view.setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    cf::touch::enableTouchScroll(&view, Qt::Vertical);
    showWidget(&view, QSize(260, 240));
    QCoreApplication::processEvents();
    QWidget* vp = view.viewport();
    CHECK(vp->testAttribute(Qt::WA_AcceptTouchEvents));
    CHECK(isTouchScroller(vp));
    CHECK(view.verticalScrollMode() == QAbstractItemView::ScrollPerPixel);

    QList<int> clickedRows;
    QObject::connect(&view, &QTreeView::clicked, [&](const QModelIndex& idx) {
        clickedRows.append(idx.row());
    });
    const QPoint row1 = view.visualRect(model.index(1, 0)).center();
    touchTap(vp, dev, row1);
    QTest::qWait(40);
    QCoreApplication::processEvents();
    CHECK(clickedRows.size() == 1);
    CHECK(!clickedRows.isEmpty() && clickedRows.last() == 1);

    // Vertical swipe > 10 px scrolls with inertia and does not click a row.
    const int before = view.verticalScrollBar()->value();
    const int clicksBefore = int(clickedRows.size());
    touchDrag(vp, dev, QPoint(120, 200), QPoint(120, 70), 8);
    QTest::qWait(180);
    QCoreApplication::processEvents();
    CHECK(view.verticalScrollBar()->value() > before);
    CHECK(int(clickedRows.size()) == clicksBefore);
    if (QScroller* sc = QScroller::scroller(vp))
        sc->stop();
}

static void testMainWindowWiringAndNoFocus(QPointingDevice* dev, const QString& dir)
{
    section("MainWindow wiring: FOLDERS/sidebar/Filmstrip/TABLE QScroller & NoFocus");
    const QStringList files = makePhotoFiles(dir + QStringLiteral("/mw"), 8);
    MainWindow win;
    win.resize(1600, 900);
    win.show();
    (void)QTest::qWaitForWindowExposed(&win);
    win.openStartup(files.first());
    QTest::qWait(300);
    QCoreApplication::processEvents();

    // openStartup(file) builds DEVELOP first; click TABLE to build lazy table.
    auto* tableTab = win.findChild<QPushButton*>(QStringLiteral("tabButton"));
    QList<QPushButton*> tabButtons = win.findChildren<QPushButton*>(QStringLiteral("tabButton"));
    QPushButton* tableButton = nullptr;
    QPushButton* developButton = nullptr;
    for (QPushButton* b : tabButtons) {
        if (b->text() == QLatin1String("TABLE"))
            tableButton = b;
        else if (b->text() == QLatin1String("DEVELOP"))
            developButton = b;
    }
    CHECK(tableButton != nullptr && developButton != nullptr);
    if (tableButton) {
        tableButton->click();
        QTest::qWait(150);
        QCoreApplication::processEvents();
    }
    CHECK(tableTab != nullptr || !tabButtons.isEmpty());

    // FOLDERS tree
    QTreeView* tree = win.findChild<QTreeView*>(QStringLiteral("folderTree"));
    CHECK(tree != nullptr);
    if (tree) {
        QWidget* vp = tree->viewport();
        CHECK(vp->testAttribute(Qt::WA_AcceptTouchEvents));
        CHECK(tree->testAttribute(Qt::WA_AcceptTouchEvents));
        CHECK(isTouchScroller(vp));
        CHECK(tree->verticalScrollMode() == QAbstractItemView::ScrollPerPixel);
        QScrollerProperties p = QScroller::scroller(vp)->scrollerProperties();
        CHECK(p.scrollMetric(QScrollerProperties::VerticalOvershootPolicy).toInt()
              == QScrollerProperties::OvershootAlwaysOff);
        CHECK(vp->property("cfTouchDragStartResolvedPx").toInt() == 10);
    }

    // TABLE
    ContactSheetWidget* sheet = win.findChild<ContactSheetWidget*>(QStringLiteral("contactSheet"));
    CHECK(sheet != nullptr);
    if (sheet) {
        QWidget* vp = sheet->viewport();
        CHECK(vp->testAttribute(Qt::WA_AcceptTouchEvents));
        CHECK(isTouchScroller(vp));
        QScrollerProperties p = QScroller::scroller(vp)->scrollerProperties();
        CHECK(p.scrollMetric(QScrollerProperties::VerticalOvershootPolicy).toInt()
              == QScrollerProperties::OvershootAlwaysOff);
        CHECK(vp->property("cfTouchDragStartResolvedPx").toInt() == 10);
    }

    // Back to DEVELOP for sidebar + filmstrip
    if (developButton) {
        developButton->click();
        QTest::qWait(200);
        QCoreApplication::processEvents();
    }
    QScrollArea* controls = win.findChild<QScrollArea*>(QStringLiteral("controlsScroll"));
    CHECK(controls != nullptr);
    if (controls) {
        QWidget* vp = controls->viewport();
        CHECK(vp->testAttribute(Qt::WA_AcceptTouchEvents));
        CHECK(isTouchScroller(vp));
        QScrollerProperties p = QScroller::scroller(vp)->scrollerProperties();
        CHECK(p.scrollMetric(QScrollerProperties::VerticalOvershootPolicy).toInt()
              == QScrollerProperties::OvershootAlwaysOff);
        CHECK(vp->property("cfTouchDragStartResolvedPx").toInt() == 10);
    }
    QListView* stripView = win.findChild<QListView*>(QStringLiteral("filmstripView"));
    CHECK(stripView != nullptr);
    if (stripView) {
        QWidget* vp = stripView->viewport();
        CHECK(vp->testAttribute(Qt::WA_AcceptTouchEvents));
        CHECK(isTouchScroller(vp));
        CHECK(stripView->horizontalScrollMode() == QAbstractItemView::ScrollPerPixel);
        QScrollerProperties p = QScroller::scroller(vp)->scrollerProperties();
        CHECK(p.scrollMetric(QScrollerProperties::HorizontalOvershootPolicy).toInt()
              == QScrollerProperties::OvershootAlwaysOff);
        const int dragPx = vp->property("cfTouchDragStartResolvedPx").toInt();
        CHECK(dragPx >= 12 && dragPx <= 14);
    }

    // Qt::NoFocus on compact buttons so Space (before/after / Hold Space)
    // is never stolen; Crop + Print buttons remain clickable.
    QList<QPushButton*> buttons = win.findChildren<QPushButton*>();
    bool sawHelp = false, sawPrint = false, sawTab = false;
    for (QPushButton* b : buttons) {
        if (b->objectName() == QLatin1String("helpButton")) {
            sawHelp = true;
            CHECK(b->focusPolicy() == Qt::NoFocus);
            CHECK(b->size().width() >= 28); // invisible touch padding
        } else if (b->text() == QLatin1String("Print")) {
            sawPrint = true;
            CHECK(b->focusPolicy() == Qt::NoFocus);
        } else if (b->objectName() == QLatin1String("tabButton")) {
            sawTab = true;
            CHECK(b->focusPolicy() == Qt::NoFocus);
        }
    }
    CHECK(sawHelp);
    CHECK(sawTab);
    Q_UNUSED(sawPrint);

    // Header/footer geometry preserved.
    QWidget* header = win.findChild<QWidget*>(QStringLiteral("headerBar"));
    CHECK(header != nullptr && header->height() == 46);
    QWidget* footer = win.findChild<QWidget*>(QStringLiteral("saveFooter"));
    CHECK(footer != nullptr && footer->width() == 356);

    // ? help popup accepts a touch tap and closes.
    QPushButton* help = nullptr;
    for (QPushButton* b : buttons) {
        if (b->objectName() == QLatin1String("helpButton") && b->isVisible()) {
            help = b;
            break;
        }
    }
    CHECK(help != nullptr);
    if (help) {
        help->click();
        QCoreApplication::processEvents();
        QWidget* popup = QApplication::activePopupWidget();
        CHECK(popup != nullptr);
        if (popup) {
            QTouchEvent begin(QEvent::TouchBegin, dev, Qt::NoModifier, QList<QEventPoint>());
            QCoreApplication::sendEvent(popup, &begin);
            QCoreApplication::processEvents();
            CHECK(QApplication::activePopupWidget() == nullptr);
        }
    }
    Q_UNUSED(dev);
}

static void testPrintDialogTouch(QPointingDevice* dev, const QString& dir)
{
    section("Print dialog scroll areas + preview touch acceptance");
    const QString img = writeTinyPng(dir, QStringLiteral("print.png"), QSize(320, 240));
    PrintDialog dlg(img, cf::EditParams{});
    dlg.show();
    (void)QTest::qWaitForWindowExposed(&dlg);
    QCoreApplication::processEvents();
    const QList<QScrollArea*> areas = dlg.findChildren<QScrollArea*>();
    CHECK(!areas.isEmpty());
    int touchAreas = 0;
    for (QScrollArea* a : areas) {
        if (a->viewport()->testAttribute(Qt::WA_AcceptTouchEvents)
            && isTouchScroller(a->viewport())) {
            ++touchAreas;
            QScrollerProperties p = QScroller::scroller(a->viewport())->scrollerProperties();
            CHECK(p.scrollMetric(QScrollerProperties::VerticalOvershootPolicy).toInt()
                  == QScrollerProperties::OvershootAlwaysOff);
        }
    }
    CHECK(touchAreas >= 2);
    const QList<QComboBox*> combos = dlg.findChildren<QComboBox*>();
    CHECK(!combos.isEmpty());
    bool comboViewTouch = false;
    for (QComboBox* c : combos) {
        if (c->view() && c->view()->viewport()->testAttribute(Qt::WA_AcceptTouchEvents)
            && isTouchScroller(c->view()->viewport())) {
            comboViewTouch = true;
            break;
        }
    }
    CHECK(comboViewTouch);
    // Preview widget accepts touch events (drag + pinch implemented).
    QWidget* preview = dlg.findChild<QWidget*>(QStringLiteral("printPreview"));
    CHECK(preview != nullptr);
    if (preview)
        CHECK(preview->testAttribute(Qt::WA_AcceptTouchEvents));
    dlg.close();
    Q_UNUSED(dev);
}

int main(int argc, char** argv)
{
    QTemporaryDir tmp;
    if (!tmp.isValid()) {
        std::fprintf(stderr, "Cannot create temp dir\n");
        return 1;
    }
    qputenv("HOME", QDir(tmp.path()).filePath(QStringLiteral("home")).toUtf8());
    qputenv("XDG_CONFIG_HOME", QDir(tmp.path()).filePath(QStringLiteral("config")).toUtf8());
    qputenv("XDG_DATA_HOME", QDir(tmp.path()).filePath(QStringLiteral("data")).toUtf8());
    QDir().mkpath(QDir(tmp.path()).filePath(QStringLiteral("home/.config/nerd771")));
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM"))
        qputenv("QT_QPA_PLATFORM", "offscreen");

    QApplication app(argc, argv);
    QStandardPaths::setTestModeEnabled(true);
    QPointingDevice* dev = QTest::createTouchDevice();
    if (!dev) {
        std::fprintf(stderr, "Cannot create synthetic touch device\n");
        return 1;
    }

    testPureClassifiers();
    testPinchMath();
    testCanvasDoubleTapAndSwipe(dev);
    testCanvasPinchLiftAndCancel(dev);
    testCanvasLongPressAndCancel(dev);
    testCanvasCropTouchAndTrackPoint(dev);
    testSliderTouchArbitration(dev);
    testScrollAreaArbiterTap(dev);
    testFolderTreeTouch(dev);
    testContactSheetTouch(dev, tmp.path());
    testFilmstripTouch(dev, tmp.path());
    testMainWindowWiringAndNoFocus(dev, tmp.path());
    testPrintDialogTouch(dev, tmp.path());

    std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
