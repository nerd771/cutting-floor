// SPDX-License-Identifier: GPL-3.0-or-later
//
// Headless GUI workflow tests for Cutting Floor 1.12:
//  * copy/paste settings + unified UI sync (labels, crop aspect/rect, presets,
//    dirty dots/reset glyphs, histogram/render, Undo)
//  * active slider row: nudge keys, Shift steps, Angle 0.1°/1.0°, autorepeat,
//    Undo coalescing, inline exact numeric input + shortcut blocking, Space
//  * Crop Original full-frame corner grabbing for mouse/TrackPoint and touch
//  * TABLE deletion LIFO buffer + Ctrl+Z / Ctrl+я Trash restore (JPEG/TIFF/DNG,
//    pick/saved/session restore, missing trash file, overwrite refusal)

#include "mainwindow.h"
#include "engine/picksstore.h"
#include "engine/savedstore.h"
#include "ui/collapsiblesection.h"
#include "ui/contactsheetwidget.h"
#include "ui/imagecanvas.h"
#include "ui/paramslider.h"

#include <QAbstractButton>
#include <QApplication>
#include <QComboBox>
#include <QCoreApplication>
#include <QDialog>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFrame>
#include <QImage>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPushButton>
#include <QSettings>
#include <QSlider>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QTouchEvent>
#include <QWidget>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <memory>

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

static void waitMs(int ms)
{
    QTest::qWait(ms);
    QCoreApplication::processEvents();
}

static bool writeJpeg(const QString& path, int w, int h, int seed)
{
    QImage img(w, h, QImage::Format_RGB888);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const int r = std::clamp((x * 255) / std::max(1, w - 1) + seed * 17, 0, 255);
            const int g = std::clamp((y * 255) / std::max(1, h - 1) + seed * 11, 0, 255);
            const int b = (seed * 53 + ((x + y) / 8)) % 256;
            img.setPixelColor(x, y, QColor(r, g, b));
        }
    }
    return img.save(path, "JPEG", 95);
}

static bool writeTiff(const QString& path, int w, int h, int seed)
{
    QImage img(w, h, QImage::Format_RGB888);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            img.setPixelColor(x, y, QColor((x * 7 + seed * 13) % 256,
                                           (y * 5 + seed * 17) % 256,
                                           (seed * 29 + 40) % 256));
    return img.save(path, "TIFF");
}

static bool writeFileBytes(const QString& path, const QByteArray& bytes)
{
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly))
        return false;
    return f.write(bytes) == bytes.size();
}

static QByteArray readFileBytes(const QString& path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    return f.readAll();
}

static QStringList makeJpegSet(const QString& dir, int count)
{
    QStringList out;
    QDir().mkpath(dir);
    for (int i = 0; i < count; ++i) {
        const QString p = QDir(dir).filePath(QStringLiteral("IMG_%1.jpg").arg(i, 4, 10, QLatin1Char('0')));
        writeJpeg(p, 320, 240, i + 1);
        out << QFileInfo(p).absoluteFilePath();
    }
    return out;
}

static MainWindow* createWindow(const QString& folder)
{
    auto* w = new MainWindow;
    w->resize(1400, 900);
    w->show();
    (void)QTest::qWaitForWindowExposed(w);
    w->activateWindow();
    waitMs(40);
    w->openStartup(folder);
    // Wait for the folder scan.
    for (int i = 0; i < 200; ++i) {
        if (auto* sheet = w->findChild<ContactSheetWidget*>()) {
            if (sheet->count() > 0)
                break;
        }
        waitMs(20);
    }
    waitMs(60);
    return w;
}

static void clickTab(MainWindow* w, const QString& text)
{
    for (QPushButton* b : w->findChildren<QPushButton*>()) {
        if (b->objectName() == QLatin1String("tabButton") && b->text() == text) {
            b->click();
            return;
        }
    }
}

static void waitForDevelopFrame(MainWindow* w)
{
    ImageCanvas* canvas = w->findChild<ImageCanvas*>();
    for (int i = 0; i < 250; ++i) {
        if (canvas && canvas->hasImage())
            break;
        if (!canvas)
            canvas = w->findChild<ImageCanvas*>();
        waitMs(20);
    }
    waitMs(100);
}

static void ensureDevelop(MainWindow* w)
{
    auto* stack = w->findChild<QStackedWidget*>(QStringLiteral("contentStack"));
    if (stack && stack->currentWidget()
        && stack->currentWidget()->objectName() == QLatin1String("developPage")) {
        waitForDevelopFrame(w);
        return;
    }
    clickTab(w, QStringLiteral("DEVELOP"));
    waitForDevelopFrame(w);
}

static void ensureTable(MainWindow* w)
{
    auto* stack = w->findChild<QStackedWidget*>(QStringLiteral("contentStack"));
    if (stack && stack->currentWidget()
        && stack->currentWidget()->objectName() == QLatin1String("tablePage"))
        return;
    clickTab(w, QStringLiteral("TABLE"));
    for (int i = 0; i < 100; ++i) {
        if (stack && stack->currentWidget()
            && stack->currentWidget()->objectName() == QLatin1String("tablePage"))
            break;
        waitMs(15);
    }
    waitMs(60);
}

static ParamSlider* findSlider(MainWindow* w, const QString& name)
{
    for (ParamSlider* s : w->findChildren<ParamSlider*>()) {
        if (s->slider() && s->slider()->accessibleName() == name)
            return s;
    }
    return nullptr;
}

static QLabel* valueLabel(ParamSlider* s)
{
    return s ? s->findChild<QLabel*>(QStringLiteral("valueLabel")) : nullptr;
}

static QLabel* nameLabel(ParamSlider* s)
{
    return s ? s->findChild<QLabel*>(QStringLiteral("paramLabel")) : nullptr;
}

static QString valueText(ParamSlider* s)
{
    QLabel* l = valueLabel(s);
    return l ? l->text() : QString();
}

static QComboBox* findCropCombo(MainWindow* w)
{
    for (QComboBox* c : w->findChildren<QComboBox*>()) {
        if (c->count() >= 2 && c->itemText(0) == QLatin1String("Free")
            && c->itemText(1) == QLatin1String("Original"))
            return c;
    }
    return nullptr;
}

static QPushButton* findPresetButton(MainWindow* w, const QString& label)
{
    for (QPushButton* b : w->findChildren<QPushButton*>()) {
        if (b->objectName() == QLatin1String("presetChip") && b->text() == label)
            return b;
    }
    return nullptr;
}

static QString activePresetLabel(MainWindow* w)
{
    for (QPushButton* b : w->findChildren<QPushButton*>()) {
        if (b->objectName() == QLatin1String("presetChip") && b->isChecked())
            return b->text();
    }
    return {};
}

static CollapsibleSection* findSection(MainWindow* w, const QString& objectName)
{
    return w->findChild<CollapsibleSection*>(objectName);
}

static QString clipText(MainWindow* w)
{
    if (auto* l = w->findChild<QLabel*>(QStringLiteral("clipLabel")))
        return l->text();
    return {};
}

static QString visibleToast(MainWindow* w)
{
    QStringList parts;
    for (QLabel* l : w->findChildren<QLabel*>()) {
        if ((l->objectName() == QLatin1String("toastLabel")
             || l->objectName() == QLatin1String("footerToast"))
            && !l->isHidden() && !l->text().isEmpty()) {
            parts << l->text();
        }
    }
    return parts.join(QStringLiteral(" | "));
}

static bool anySliderActive(MainWindow* w)
{
    for (ParamSlider* s : w->findChildren<ParamSlider*>()) {
        if (s->isActive())
            return true;
    }
    return false;
}

static void clickLabel(QWidget* widget)
{
    QTest::mouseClick(widget, Qt::LeftButton, Qt::NoModifier, widget->rect().center());
    QCoreApplication::processEvents();
}

static void scheduleConfirmAccept()
{
    struct State {
        int tries = 0;
    };
    auto st = std::make_shared<State>();
    auto retry = std::make_shared<std::function<void()>>();
    *retry = [st, retry]() {
        if (++st->tries > 250)
            return;
        QWidget* modal = QApplication::activeModalWidget();
        if (modal) {
            for (QPushButton* b : modal->findChildren<QPushButton*>()) {
                if (b->objectName() == QLatin1String("dangerButton") || b->text() == QLatin1String("Move to Trash")) {
                    b->click();
                    return;
                }
            }
        }
        QTimer::singleShot(10, *retry);
    };
    QTimer::singleShot(0, *retry);
}

static void tableDeleteSelected(MainWindow* w)
{
    scheduleConfirmAccept();
    QTest::keyClick(w, Qt::Key_Backspace);
    waitMs(80);
    w->activateWindow();
    waitMs(20);
}

static void sendUkrainianCtrlZ(MainWindow* w)
{
    QKeyEvent press(QEvent::KeyPress, 0x044F, Qt::ControlModifier, QStringLiteral("я"));
    QCoreApplication::sendEvent(w, &press);
    waitMs(80);
}

struct UiSnapshot {
    QHash<QString, int> values;
    QHash<QString, QString> labels;
    QString preset;
    int intensity = 100;
    QString intensityLabel;
    bool lightDirty = false;
    bool levelsDirty = false;
    bool wbDirty = false;
    bool colorDirty = false;
    bool cropDirty = false;
    bool lensDirty = false;
    bool presetsDirty = false;
    QString badge;
    int cropRatio = 0;
    QImage grab;
};

static UiSnapshot snapshotUi(MainWindow* w)
{
    UiSnapshot s;
    for (ParamSlider* sl : w->findChildren<ParamSlider*>()) {
        const QString name = sl->slider()->accessibleName();
        s.values.insert(name, sl->value());
        s.labels.insert(name, valueText(sl));
    }
    s.preset = activePresetLabel(w);
    if (ParamSlider* sl = findSlider(w, QStringLiteral("Intensity"))) {
        s.intensity = sl->value();
        s.intensityLabel = valueText(sl);
    }
    if (CollapsibleSection* sec = findSection(w, QStringLiteral("sectionLight")))
        s.lightDirty = sec->isDirty();
    if (CollapsibleSection* sec = findSection(w, QStringLiteral("sectionLevels")))
        s.levelsDirty = sec->isDirty();
    if (CollapsibleSection* sec = findSection(w, QStringLiteral("sectionWhiteBalance")))
        s.wbDirty = sec->isDirty();
    if (CollapsibleSection* sec = findSection(w, QStringLiteral("sectionColor")))
        s.colorDirty = sec->isDirty();
    if (CollapsibleSection* sec = findSection(w, QStringLiteral("sectionCropRotate")))
        s.cropDirty = sec->isDirty();
    if (CollapsibleSection* sec = findSection(w, QStringLiteral("sectionLensSensor")))
        s.lensDirty = sec->isDirty();
    if (CollapsibleSection* sec = findSection(w, QStringLiteral("sectionPresets"))) {
        s.presetsDirty = sec->isDirty();
        s.badge = sec->activeBadge();
    }
    if (QComboBox* c = findCropCombo(w))
        s.cropRatio = c->currentIndex();
    if (ImageCanvas* canvas = w->findChild<ImageCanvas*>())
        s.grab = canvas->grab().toImage();
    return s;
}

static void checkNonGeometryMatch(const UiSnapshot& a, const UiSnapshot& b)
{
    const char* names[] = {"Brightness", "Contrast", "Highlights", "Shadows", "Clarity",
                           "Black point", "White point", "Temp", "Tint",
                           "Saturation", "Vibrance", "Cyan", "Green", "Red",
                           "Defringe", "Chroma NR", "Sharpness", "Intensity"};
    for (const char* n : names) {
        const QString name = QString::fromLatin1(n);
        CHECK(a.values.value(name) == b.values.value(name));
        CHECK(a.labels.value(name) == b.labels.value(name));
    }
    CHECK(a.preset == b.preset);
    CHECK(a.intensity == b.intensity);
    CHECK(a.intensityLabel == b.intensityLabel);
    CHECK(a.lightDirty == b.lightDirty);
    CHECK(a.levelsDirty == b.levelsDirty);
    CHECK(a.wbDirty == b.wbDirty);
    CHECK(a.colorDirty == b.colorDirty);
    CHECK(a.lensDirty == b.lensDirty);
    CHECK(a.presetsDirty == b.presetsDirty);
    CHECK(a.badge == b.badge);
}

// ===========================================================================
// 1. Active slider, +/- nudge, inline numeric input
// ===========================================================================

static void testSliderActiveNudgeAndExactInput(QPointingDevice* dev, const QString& dir)
{
    Q_UNUSED(dev);
    section("Active slider: accent, nudge steps, Angle, inline exact input, shortcuts");
    const QString folder = QDir(dir).filePath(QStringLiteral("slider_folder"));
    makeJpegSet(folder, 2);
    std::unique_ptr<MainWindow> w(createWindow(folder));
    ensureDevelop(w.get());
    ImageCanvas* canvas = w->findChild<ImageCanvas*>();
    CHECK(canvas != nullptr);
    if (!canvas)
        return;

    ParamSlider* brightness = findSlider(w.get(), QStringLiteral("Brightness"));
    ParamSlider* shadows = findSlider(w.get(), QStringLiteral("Shadows"));
    ParamSlider* temp = findSlider(w.get(), QStringLiteral("Temp"));
    ParamSlider* angle = findSlider(w.get(), QStringLiteral("Angle"));
    CHECK(brightness && shadows && temp && angle);
    if (!brightness || !shadows || !temp || !angle)
        return;

    // Clicking the slider name activates only that row with Kodak Yellow accent.
    clickLabel(nameLabel(brightness));
    CHECK(brightness->isActive());
    CHECK(!shadows->isActive());
    CHECK(valueLabel(brightness)->styleSheet().contains(QStringLiteral("#FFB800")));

    // =/+/Numpad+ == +1, -/Numpad- == -1; Shift = +/-5. English/Ukrainian safe.
    const int b0 = brightness->value();
    QTest::keyClick(w.get(), Qt::Key_Equal);
    waitMs(15);
    CHECK(brightness->value() == b0 + 1);
    CHECK(valueText(brightness) == QStringLiteral("+%1").arg(b0 + 1));
    QTest::keyClick(w.get(), Qt::Key_Plus);
    waitMs(15);
    CHECK(brightness->value() == b0 + 2);
    QTest::keyClick(w.get(), Qt::Key_Plus, Qt::KeypadModifier);
    waitMs(15);
    CHECK(brightness->value() == b0 + 3);
    QTest::keyClick(w.get(), Qt::Key_Minus);
    waitMs(15);
    CHECK(brightness->value() == b0 + 2);
    QTest::keyClick(w.get(), Qt::Key_Minus, Qt::KeypadModifier);
    waitMs(15);
    CHECK(brightness->value() == b0 + 1);
    QTest::keyClick(w.get(), Qt::Key_Equal, Qt::ShiftModifier);
    waitMs(15);
    CHECK(brightness->value() == b0 + 6);
    QTest::keyClick(w.get(), Qt::Key_Minus, Qt::ShiftModifier);
    waitMs(15);
    CHECK(brightness->value() == b0 + 1);

    // Autorepeat events continue nudging.
    {
        QKeyEvent repeatPress(QEvent::KeyPress, Qt::Key_Plus, Qt::NoModifier,
                              QStringLiteral("+"), true, 1);
        QCoreApplication::sendEvent(w.get(), &repeatPress);
        waitMs(15);
        CHECK(brightness->value() == b0 + 2);
    }

    // Immediate Ctrl+Z coalesces the whole nudge burst into one Undo step.
    QTest::keyClick(w.get(), Qt::Key_Z, Qt::ControlModifier);
    waitMs(60);
    CHECK(brightness->value() == b0);
    CHECK(valueText(brightness) == QStringLiteral("0"));
    QTest::keyClick(w.get(), Qt::Key_Z, Qt::ControlModifier);
    waitMs(40);
    CHECK(brightness->value() == b0);

    // Shift +/- coalesces and restores.
    clickLabel(nameLabel(shadows));
    CHECK(shadows->isActive());
    CHECK(!brightness->isActive());
    const int s0 = shadows->value();
    QTest::keyClick(w.get(), Qt::Key_Equal, Qt::ShiftModifier);
    waitMs(15);
    CHECK(shadows->value() == s0 + 5);
    QTest::keyClick(w.get(), Qt::Key_Equal, Qt::ShiftModifier);
    waitMs(15);
    CHECK(shadows->value() == s0 + 10);
    QTest::keyClick(w.get(), Qt::Key_Z, Qt::ControlModifier);
    waitMs(60);
    CHECK(shadows->value() == s0);

    // Angle uses 0.1° per unit and 1.0° for Shift.
    CollapsibleSection* cropSec = findSection(w.get(), QStringLiteral("sectionCropRotate"));
    CHECK(cropSec != nullptr);
    if (cropSec)
        cropSec->setExpanded(true);
    waitMs(50);
    clickLabel(nameLabel(angle));
    CHECK(angle->isActive());
    CHECK(valueText(angle) == QStringLiteral("0.0°"));
    QTest::keyClick(w.get(), Qt::Key_Equal);
    waitMs(15);
    CHECK(angle->value() == 1);
    CHECK(valueText(angle) == QStringLiteral("0.1°"));
    QTest::keyClick(w.get(), Qt::Key_Equal, Qt::ShiftModifier);
    waitMs(15);
    CHECK(angle->value() == 11);
    CHECK(valueText(angle) == QStringLiteral("1.1°"));
    QTest::keyClick(w.get(), Qt::Key_Minus);
    waitMs(15);
    CHECK(angle->value() == 10);
    CHECK(valueText(angle) == QStringLiteral("1.0°"));
    QTest::keyClick(w.get(), Qt::Key_Z, Qt::ControlModifier);
    waitMs(80);
    CHECK(angle->value() == 0);
    CHECK(valueText(angle) == QStringLiteral("0.0°"));
    CHECK(!cropSec || cropSec->isDirty() == false);

    // Click numeric label -> inline fixed-width QLineEdit with exact colors/selectAll.
    clickLabel(valueLabel(temp));
    QLineEdit* editor = temp->valueEditor();
    CHECK(editor != nullptr);
    CHECK(temp->isActive());
    CHECK(temp->isEditingValue());
    CHECK(editor->isVisible());
    CHECK(editor->minimumWidth() == 52 && editor->maximumWidth() == 52);
    CHECK(editor->styleSheet().contains(QStringLiteral("#141414")));
    CHECK(editor->styleSheet().contains(QStringLiteral("#FFB800")));
    CHECK(editor->styleSheet().contains(QStringLiteral("#666666")));
    CHECK(editor->selectedText() == editor->text());
    CHECK(valueLabel(temp)->isHidden());

    // While the inline editor has focus all global single-letter shortcuts are
    // blocked (G/C/B/P/R/Backspace/Delete/Space etc.).
    QPushButton* presetBtn = findPresetButton(w.get(), QStringLiteral("SOFT SILVER"));
    const bool presetBefore = presetBtn && presetBtn->isChecked();
    const bool cropBefore = canvas->isCropMode();
    auto* stack = w->findChild<QStackedWidget*>(QStringLiteral("contentStack"));
    QLabel* beforeBadge = nullptr;
    for (QLabel* l : w->findChildren<QLabel*>()) {
        if (l->objectName() == QLatin1String("badge") && l->text() == QLatin1String("BEFORE")) {
            beforeBadge = l;
            break;
        }
    }
    QTest::keyClicks(editor, QStringLiteral("gcpbr"));
    QTest::keyClick(editor, Qt::Key_Backspace);
    QTest::keyClick(editor, Qt::Key_Delete);
    QTest::keyClick(editor, Qt::Key_Space);
    waitMs(30);
    CHECK(stack && stack->currentWidget()->objectName() == QLatin1String("developPage"));
    CHECK(!canvas->isCropMode());
    CHECK(!cropBefore);
    CHECK(!presetBtn || presetBtn->isChecked() == presetBefore);
    CHECK(!beforeBadge || !beforeBadge->isVisible());
    CHECK(temp->isEditingValue());
    CHECK(editor->hasFocus());
    CHECK(QFileInfo(QDir(folder).filePath(QStringLiteral("IMG_0000.jpg"))).exists());

    // Esc cancels without Undo/value change.
    QTest::keyClick(editor, Qt::Key_Escape);
    waitMs(40);
    CHECK(!temp->isEditingValue());
    CHECK(!editor->isVisible());
    CHECK(!valueLabel(temp)->isHidden());
    CHECK(temp->value() == 0);
    CHECK(valueText(temp) == QStringLiteral("0"));
    CHECK(QFileInfo(QDir(folder).filePath(QStringLiteral("IMG_0000.jpg"))).exists());

    // Focus returns for Space (before/after compare works with active row).
    QTest::keyPress(w.get(), Qt::Key_Space);
    waitMs(40);
    const bool beforeVisible = beforeBadge && beforeBadge->isVisible();
    CHECK(beforeVisible);
    QTest::keyRelease(w.get(), Qt::Key_Space);
    waitMs(30);
    CHECK(!beforeBadge || !beforeBadge->isVisible());

    // Enter commits exact value (accepts +, comma), one discrete Undo.
    clickLabel(valueLabel(temp));
    editor = temp->valueEditor();
    CHECK(editor->isVisible());
    editor->setText(QStringLiteral("+42,6"));
    QTest::keyClick(editor, Qt::Key_Return);
    waitMs(60);
    CHECK(temp->value() == 43);
    CHECK(valueText(temp) == QStringLiteral("+43"));
    CHECK(!temp->isEditingValue());
    CHECK(!editor->isVisible());
    CHECK(!valueLabel(temp)->isHidden());
    CHECK(!qobject_cast<QLineEdit*>(QApplication::focusWidget()));
    QTest::keyClick(w.get(), Qt::Key_Z, Qt::ControlModifier);
    waitMs(60);
    CHECK(temp->value() == 0);
    CHECK(valueText(temp) == QStringLiteral("0"));

    // Clamp on exact input and negative values.
    clickLabel(valueLabel(temp));
    editor = temp->valueEditor();
    editor->setText(QStringLiteral("999"));
    QTest::keyClick(editor, Qt::Key_Return);
    waitMs(50);
    CHECK(temp->value() == 100);
    CHECK(valueText(temp) == QStringLiteral("+100"));
    QTest::keyClick(w.get(), Qt::Key_Z, Qt::ControlModifier);
    waitMs(50);
    CHECK(temp->value() == 0);
    clickLabel(valueLabel(temp));
    editor = temp->valueEditor();
    editor->setText(QStringLiteral("-999"));
    QTest::keyClick(editor, Qt::Key_Return);
    waitMs(50);
    CHECK(temp->value() == -100);
    CHECK(valueText(temp) == QStringLiteral("-100"));
    QTest::keyClick(w.get(), Qt::Key_Z, Qt::ControlModifier);
    waitMs(50);
    CHECK(temp->value() == 0);

    // Angle exact input accepts comma/dot and clamps to ±45.0°.
    clickLabel(valueLabel(angle));
    editor = angle->valueEditor();
    CHECK(editor->isVisible());
    editor->setText(QStringLiteral("1,25"));
    QTest::keyClick(editor, Qt::Key_Return);
    waitMs(60);
    CHECK(angle->value() == 13);
    CHECK(valueText(angle) == QStringLiteral("1.3°"));
    QTest::keyClick(w.get(), Qt::Key_Z, Qt::ControlModifier);
    waitMs(60);
    CHECK(angle->value() == 0);
    CHECK(valueText(angle) == QStringLiteral("0.0°"));
    clickLabel(valueLabel(angle));
    editor = angle->valueEditor();
    editor->setText(QStringLiteral("-99.9"));
    QTest::keyClick(editor, Qt::Key_Return);
    waitMs(50);
    CHECK(angle->value() == -450);
    CHECK(valueText(angle) == QStringLiteral("-45.0°"));
    QTest::keyClick(w.get(), Qt::Key_Z, Qt::ControlModifier);
    waitMs(50);
    CHECK(angle->value() == 0);

    // Focus-out commits the exact value (click canvas also clears active row).
    clickLabel(valueLabel(temp));
    editor = temp->valueEditor();
    editor->setText(QStringLiteral("17"));
    waitMs(10);
    QTest::mouseClick(canvas, Qt::LeftButton, Qt::NoModifier, canvas->rect().center());
    waitMs(80);
    CHECK(temp->value() == 17);
    CHECK(valueText(temp) == QStringLiteral("+17"));
    CHECK(!temp->isEditingValue());
    CHECK(!editor->isVisible());
    CHECK(!anySliderActive(w.get()));
    CHECK(angle->isActive() == false);
    CHECK(temp->isActive() == false);
    CHECK(qobject_cast<QLineEdit*>(QApplication::focusWidget()) == nullptr);
    QTest::keyClick(w.get(), Qt::Key_Equal);
    waitMs(20);
    CHECK(temp->value() == 17); // no active row after canvas click
    QLabel* beforeBadge2 = nullptr;
    for (QLabel* l : w->findChildren<QLabel*>()) {
        if (l->objectName() == QLatin1String("badge") && l->text() == QLatin1String("BEFORE")) {
            beforeBadge2 = l;
            break;
        }
    }
    QTest::keyPress(w.get(), Qt::Key_Space);
    waitMs(30);
    CHECK(beforeBadge2 && beforeBadge2->isVisible());
    QTest::keyRelease(w.get(), Qt::Key_Space);
    waitMs(30);
    QTest::keyClick(w.get(), Qt::Key_Z, Qt::ControlModifier);
    waitMs(60);
    CHECK(temp->value() == 0);
    CHECK(valueText(temp) == QStringLiteral("0"));
}

// ===========================================================================
// 2. Copy/Paste Settings + unified UI sync
// ===========================================================================

static void testCopyPasteAndUiSync(const QString& dir)
{
    section("Copy/Paste Settings, Undo, and UI sync returning to edited photo");
    const QString folder = QDir(dir).filePath(QStringLiteral("copy_paste_folder"));
    makeJpegSet(folder, 3);
    std::unique_ptr<MainWindow> w(createWindow(folder));
    ensureDevelop(w.get());
    ImageCanvas* canvas = w->findChild<ImageCanvas*>();
    CHECK(canvas != nullptr);
    if (!canvas)
        return;

    // Build a rich edit on A (all non-geometry sections + geometry).
    const QList<QPair<QString, int>> edits = {
        {QStringLiteral("Brightness"), 45},
        {QStringLiteral("Contrast"), -20},
        {QStringLiteral("Highlights"), 35},
        {QStringLiteral("Shadows"), -30},
        {QStringLiteral("Clarity"), 48},
        {QStringLiteral("Black point"), 9},
        {QStringLiteral("White point"), 94},
        {QStringLiteral("Temp"), 24},
        {QStringLiteral("Tint"), -16},
        {QStringLiteral("Saturation"), 37},
        {QStringLiteral("Vibrance"), -14},
        {QStringLiteral("Cyan"), 12},
        {QStringLiteral("Green"), -22},
        {QStringLiteral("Red"), 18},
        {QStringLiteral("Defringe"), 27},
        {QStringLiteral("Chroma NR"), 31},
        {QStringLiteral("Sharpness"), 52},
        {QStringLiteral("Angle"), 65},
    };
    for (const auto& e : edits) {
        ParamSlider* s = findSlider(w.get(), e.first);
        CHECK(s != nullptr);
        if (s)
            s->setValue(e.second);
    }
    QPushButton* presetChip = findPresetButton(w.get(), QStringLiteral("EMERALD CCD"));
    CHECK(presetChip != nullptr);
    if (presetChip)
        presetChip->click();
    ParamSlider* intensity = findSlider(w.get(), QStringLiteral("Intensity"));
    CHECK(intensity != nullptr);
    if (intensity)
        intensity->setValue(65);
    waitMs(100);

    // Apply a 1:1 crop on A (geometry) to verify copy/paste keeps B's geometry
    // and returning to A restores crop aspect/rect + all controls.
    QComboBox* cropCombo = findCropCombo(w.get());
    CHECK(cropCombo != nullptr);
    if (cropCombo) {
        cropCombo->setCurrentIndex(5); // 1:1 enters crop mode with aspect lock
        waitMs(60);
        CHECK(canvas->isCropMode());
        CHECK_NEAR(canvas->cropRectNormalized().width(), 0.75, 0.01);
        QTest::keyClick(w.get(), Qt::Key_Return); // apply crop
        waitMs(100);
    }
    CHECK(canvas->isCropMode() == false);
    clickLabel(nameLabel(findSlider(w.get(), QStringLiteral("Angle"))));
    CHECK(findSlider(w.get(), QStringLiteral("Angle"))->isActive());

    const UiSnapshot snapA = snapshotUi(w.get());
    CHECK(snapA.cropDirty);
    CHECK(snapA.preset == QStringLiteral("EMERALD CCD"));
    CHECK(snapA.intensity == 65);
    CHECK(snapA.intensityLabel == QStringLiteral("65%"));
    CHECK(snapA.cropRatio == 5);
    CHECK(snapA.badge == QStringLiteral("EMERALD CCD"));
    CHECK(snapA.presetsDirty);
    CHECK(snapA.values.value(QStringLiteral("Angle")) == 65);
    CHECK(snapA.labels.value(QStringLiteral("Angle")) == QStringLiteral("6.5°"));
    CHECK(clipText(w.get()).contains(QStringLiteral("HIGHLIGHTS")));

    // Copy via hotkey (non-geometry).
    QTest::keyClick(w.get(), Qt::Key_C, Qt::ControlModifier | Qt::ShiftModifier);
    waitMs(40);
    CHECK(visibleToast(w.get()).contains(QStringLiteral("Copied settings")));

    // Move to B.
    QTest::keyClick(w.get(), Qt::Key_Right);
    waitMs(260);
    waitForDevelopFrame(w.get());
    const UiSnapshot snapB0 = snapshotUi(w.get());
    CHECK(snapB0.values.value(QStringLiteral("Brightness")) == 0);
    CHECK(snapB0.preset.isEmpty());
    CHECK(snapB0.intensity == 100);
    CHECK(snapB0.intensityLabel == QStringLiteral("100%"));
    CHECK(!findSlider(w.get(), QStringLiteral("Intensity"))->isEnabled());
    CHECK(!snapB0.cropDirty);
    CHECK(snapB0.cropRatio == 0);
    CHECK(snapB0.badge.isEmpty());
    CHECK(snapB0.labels.value(QStringLiteral("Brightness")) == QStringLiteral("0"));

    // Paste via hotkey into B: all non-geometry params/sliders/labels/dirty
    // dots/preset chip/Intensity match A; B's Angle and crop stay untouched.
    QTest::keyClick(w.get(), Qt::Key_V, Qt::ControlModifier | Qt::ShiftModifier);
    waitMs(140);
    waitForDevelopFrame(w.get());
    CHECK(visibleToast(w.get()).contains(QStringLiteral("Pasted settings")));
    const UiSnapshot snapB1 = snapshotUi(w.get());
    checkNonGeometryMatch(snapA, snapB1);
    CHECK(snapB1.values.value(QStringLiteral("Angle")) == 0);
    CHECK(snapB1.labels.value(QStringLiteral("Angle")) == QStringLiteral("0.0°"));
    CHECK(!snapB1.cropDirty);
    CHECK(snapB1.cropRatio == 0);
    CHECK(!clipText(w.get()).isEmpty());
    CHECK(!snapB0.grab.isNull() && !snapB1.grab.isNull());
    CHECK(snapB0.grab != snapB1.grab);
    CHECK(findSection(w.get(), QStringLiteral("sectionPresets"))->isExpanded());
    CHECK(findSlider(w.get(), QStringLiteral("Intensity"))->isEnabled());

    // Ctrl+Z restores B exactly (values, labels, dirty dots, image/histogram).
    QTest::keyClick(w.get(), Qt::Key_Z, Qt::ControlModifier);
    waitMs(140);
    const UiSnapshot snapB2 = snapshotUi(w.get());
    CHECK(snapB2.values.value(QStringLiteral("Brightness")) == 0);
    CHECK(snapB2.labels.value(QStringLiteral("Brightness")) == QStringLiteral("0"));
    CHECK(snapB2.preset.isEmpty());
    CHECK(snapB2.intensity == 100);
    CHECK(snapB2.intensityLabel == QStringLiteral("100%"));
    CHECK(!snapB2.lightDirty && !snapB2.levelsDirty && !snapB2.wbDirty
          && !snapB2.colorDirty && !snapB2.lensDirty && !snapB2.presetsDirty);
    CHECK(snapB2.badge.isEmpty());
    CHECK(!findSlider(w.get(), QStringLiteral("Intensity"))->isEnabled());
    CHECK(snapB2.grab == snapB0.grab);

    // Back to A via Left arrow: all UI incl. Crop aspect, Angle, preset match.
    QTest::keyClick(w.get(), Qt::Key_Left);
    waitMs(260);
    waitForDevelopFrame(w.get());
    UiSnapshot snapA2 = snapshotUi(w.get());
    checkNonGeometryMatch(snapA, snapA2);
    CHECK(snapA2.values.value(QStringLiteral("Angle")) == 65);
    CHECK(snapA2.labels.value(QStringLiteral("Angle")) == QStringLiteral("6.5°"));
    CHECK(snapA2.cropDirty);
    CHECK(snapA2.cropRatio == 5);
    CHECK(snapA2.grab == snapA.grab);
    CHECK(findSection(w.get(), QStringLiteral("sectionPresets"))->isExpanded());

    // Crop rectangle itself is restored in the canvas.
    QRectF cropBefore;
    {
        QTest::keyClick(w.get(), Qt::Key_C); // enter crop
        waitMs(80);
        CHECK(canvas->isCropMode());
        cropBefore = canvas->cropRectNormalized();
        CHECK_NEAR(cropBefore.width() * 320.0 / (cropBefore.height() * 240.0), 1.0, 0.01);
        QTest::keyClick(w.get(), Qt::Key_Escape); // cancel crop mode
        waitMs(80);
        CHECK(!canvas->isCropMode());
    }

    // Go through TABLE and back to A: session/UI sync stays exact.
    QTest::keyClick(w.get(), Qt::Key_G);
    waitMs(140);
    ensureTable(w.get());
    auto* sheet = w->findChild<ContactSheetWidget*>();
    CHECK(sheet != nullptr);
    if (sheet)
        sheet->setCurrentRow(0, false);
    waitMs(40);
    QTest::keyClick(w.get(), Qt::Key_D);
    waitMs(260);
    waitForDevelopFrame(w.get());
    const UiSnapshot snapA3 = snapshotUi(w.get());
    checkNonGeometryMatch(snapA, snapA3);
    CHECK(snapA3.values.value(QStringLiteral("Angle")) == 65);
    CHECK(snapA3.labels.value(QStringLiteral("Angle")) == QStringLiteral("6.5°"));
    CHECK(snapA3.cropRatio == 5);
    CHECK(snapA3.cropDirty);
    CHECK(snapA3.preset == QStringLiteral("EMERALD CCD"));
    CHECK(snapA3.intensity == 65);
    CHECK(snapA3.intensityLabel == QStringLiteral("65%"));
    CHECK(snapA3.badge == QStringLiteral("EMERALD CCD"));
    CHECK(findSection(w.get(), QStringLiteral("sectionPresets"))->isExpanded());
    CHECK_NEAR(canvas->cropRectNormalized().width(), cropBefore.width(), 1e-4);
    CHECK_NEAR(canvas->cropRectNormalized().height(), cropBefore.height(), 1e-4);
    QTest::keyClick(w.get(), Qt::Key_C);
    waitMs(80);
    const QRectF cropAfter = canvas->cropRectNormalized();
    CHECK_NEAR(cropAfter.x(), cropBefore.x(), 1e-4);
    CHECK_NEAR(cropAfter.y(), cropBefore.y(), 1e-4);
    CHECK_NEAR(cropAfter.width(), cropBefore.width(), 1e-4);
    CHECK_NEAR(cropAfter.height(), cropBefore.height(), 1e-4);
    QTest::keyClick(w.get(), Qt::Key_Escape);
    waitMs(60);

    // TABLE Copy/Paste to non-active row writes canonical store and opens synced.
    QTest::keyClick(w.get(), Qt::Key_G);
    waitMs(140);
    ensureTable(w.get());
    sheet = w->findChild<ContactSheetWidget*>();
    if (sheet) {
        sheet->setCurrentRow(0, false);
        waitMs(30);
        QTest::keyClick(w.get(), Qt::Key_C, Qt::ControlModifier | Qt::ShiftModifier);
        waitMs(30);
        sheet->setCurrentRow(2, false);
        waitMs(30);
        QTest::keyClick(w.get(), Qt::Key_V, Qt::ControlModifier | Qt::ShiftModifier);
        waitMs(50);
        sheet->setCurrentRow(2, false);
        QTest::keyClick(w.get(), Qt::Key_D);
        waitMs(260);
        waitForDevelopFrame(w.get());
        const UiSnapshot snapC = snapshotUi(w.get());
        checkNonGeometryMatch(snapA, snapC);
        CHECK(snapC.values.value(QStringLiteral("Angle")) == 0);
        CHECK(!snapC.cropDirty);
    }
}

// ===========================================================================
// 2b. PRESETS 2x3 grid, Intensity, B/Shift+B EN+UA, reset, Space, legacy keys
// ===========================================================================

static void testPresetUiAndShortcuts(const QString& dir)
{
    section("PRESETS 2x3 grid, Intensity, B/Shift+B EN+UA, reset, Space, legacy key");
    const QString folder = QDir(dir).filePath(QStringLiteral("preset_ui_folder"));
    makeJpegSet(folder, 2);
    // Old legacy preset collapse key must be ignored/removed and never create a dot.
    const QString legacyKey = QStringLiteral("develop/section/presets_") + QStringLiteral("dai") + QStringLiteral("do");
    QSettings().setValue(legacyKey, true);
    QSettings().setValue(QStringLiteral("develop/section/presets"), false);
    std::unique_ptr<MainWindow> w(createWindow(folder));
    ensureDevelop(w.get());
    ImageCanvas* canvas = w->findChild<ImageCanvas*>();
    CHECK(canvas != nullptr);
    if (!canvas)
        return;
    CollapsibleSection* presets = findSection(w.get(), QStringLiteral("sectionPresets"));
    CHECK(presets != nullptr);
    if (!presets)
        return;
    CHECK(!presets->isExpanded());
    CHECK(!presets->isDirty());
    CHECK(presets->activeBadge().isEmpty());
    CHECK(!QSettings().contains(legacyKey));

    const QStringList labels = {
        QStringLiteral("RICOH POS"), QStringLiteral("EMERALD CCD"), QStringLiteral("WARM SNAP"),
        QStringLiteral("INDOOR"), QStringLiteral("SOFT SILVER"), QStringLiteral("RICOH GRIT")
    };
    presets->setExpanded(true);
    waitMs(100);
    QList<QPushButton*> buttons;
    for (const QString& label : labels) {
        QPushButton* b = findPresetButton(w.get(), label);
        CHECK(b != nullptr);
        if (!b)
            return;
        buttons.append(b);
        CHECK(b->isCheckable());
        CHECK(b->focusPolicy() == Qt::NoFocus);
        CHECK(b->isVisible());
        CHECK(b->width() >= b->fontMetrics().horizontalAdvance(b->text()) + 4);
        CHECK(!b->toolTip().isEmpty());
    }
    // 2x3 layout: three chips in each of two rows, second row below the first.
    CHECK_NEAR(buttons[0]->geometry().center().y(), buttons[1]->geometry().center().y(), 2);
    CHECK_NEAR(buttons[1]->geometry().center().y(), buttons[2]->geometry().center().y(), 2);
    CHECK_NEAR(buttons[3]->geometry().center().y(), buttons[4]->geometry().center().y(), 2);
    CHECK_NEAR(buttons[4]->geometry().center().y(), buttons[5]->geometry().center().y(), 2);
    CHECK(buttons[3]->geometry().center().y() > buttons[0]->geometry().center().y() + 10);
    CHECK(buttons[0]->geometry().left() < buttons[1]->geometry().left());
    CHECK(buttons[1]->geometry().left() < buttons[2]->geometry().left());

    ParamSlider* brightness = findSlider(w.get(), QStringLiteral("Brightness"));
    ParamSlider* intensity = findSlider(w.get(), QStringLiteral("Intensity"));
    CHECK(brightness && intensity);
    if (!brightness || !intensity)
        return;
    CHECK(!intensity->isEnabled());
    brightness->setValue(17);
    waitMs(30);

    // Clicking a preset is non-destructive: manual sliders stay untouched.
    QPushButton* warmBtn = findPresetButton(w.get(), QStringLiteral("WARM SNAP"));
    warmBtn->click();
    waitMs(80);
    CHECK(warmBtn->isChecked());
    CHECK(activePresetLabel(w.get()) == QStringLiteral("WARM SNAP"));
    CHECK(presets->activeBadge() == QStringLiteral("WARM SNAP"));
    CHECK(presets->isDirty());
    CHECK(brightness->value() == 17);
    CHECK(valueText(brightness) == QStringLiteral("+17"));
    CHECK(intensity->isEnabled());
    CHECK(intensity->value() == 100);
    CHECK(valueText(intensity) == QStringLiteral("100%"));

    // Intensity 100 / 50 / 0 changes render; label stays compact.
    const QImage g100 = canvas->grab().toImage();
    intensity->setValue(50);
    waitMs(120);
    CHECK(valueText(intensity) == QStringLiteral("50%"));
    const QImage g50 = canvas->grab().toImage();
    CHECK(g50 != g100);
    intensity->setValue(0);
    waitMs(120);
    CHECK(valueText(intensity) == QStringLiteral("0%"));
    const QImage g0 = canvas->grab().toImage();
    CHECK(g0 != g50);
    intensity->setValue(100);
    waitMs(80);

    // Repeat click on active chip turns it off and resets intensity to 100.
    warmBtn->click();
    waitMs(60);
    CHECK(!warmBtn->isChecked());
    CHECK(activePresetLabel(w.get()).isEmpty());
    CHECK(!presets->isDirty());
    CHECK(presets->activeBadge().isEmpty());
    CHECK(intensity->value() == 100);
    CHECK(!intensity->isEnabled());
    CHECK(brightness->value() == 17);

    // Every chip toggles on/off; badge follows the active chip.
    for (int i = 0; i < buttons.size(); ++i) {
        buttons[i]->click();
        waitMs(30);
        CHECK(buttons[i]->isChecked());
        CHECK(activePresetLabel(w.get()) == labels.at(i));
        CHECK(presets->activeBadge() == labels.at(i));
        CHECK(presets->isDirty());
        CHECK(intensity->isEnabled());
        buttons[i]->click();
        waitMs(30);
        CHECK(!buttons[i]->isChecked());
        CHECK(activePresetLabel(w.get()).isEmpty());
        CHECK(presets->activeBadge().isEmpty());
    }

    // B / Shift+B in EN and UA layouts; auto-expands PRESETS when collapsed.
    presets->setExpanded(false);
    waitMs(30);
    QTest::keyClick(w.get(), Qt::Key_B);
    waitMs(60);
    CHECK(activePresetLabel(w.get()) == QStringLiteral("SOFT SILVER"));
    CHECK(presets->isExpanded());
    CHECK(presets->activeBadge() == QStringLiteral("SOFT SILVER"));
    QTest::keyClick(w.get(), Qt::Key_B);
    waitMs(50);
    CHECK(activePresetLabel(w.get()).isEmpty());
    QTest::keyClick(w.get(), Qt::Key_B, Qt::ShiftModifier);
    waitMs(60);
    CHECK(activePresetLabel(w.get()) == QStringLiteral("RICOH GRIT"));
    QTest::keyClick(w.get(), Qt::Key_B, Qt::ShiftModifier);
    waitMs(50);
    CHECK(activePresetLabel(w.get()).isEmpty());

    QKeyEvent uaB(QEvent::KeyPress, 0x0438, Qt::NoModifier, QStringLiteral("и"));
    QCoreApplication::sendEvent(w.get(), &uaB);
    waitMs(60);
    CHECK(activePresetLabel(w.get()) == QStringLiteral("SOFT SILVER"));
    QCoreApplication::sendEvent(w.get(), &uaB);
    waitMs(50);
    CHECK(activePresetLabel(w.get()).isEmpty());
    QKeyEvent uaShiftB(QEvent::KeyPress, 0x0418, Qt::ShiftModifier, QStringLiteral("И"));
    QCoreApplication::sendEvent(w.get(), &uaShiftB);
    waitMs(60);
    CHECK(activePresetLabel(w.get()) == QStringLiteral("RICOH GRIT"));
    QCoreApplication::sendEvent(w.get(), &uaShiftB);
    waitMs(50);
    CHECK(activePresetLabel(w.get()).isEmpty());

    // Reset glyph in PRESETS header resets activePreset -> None, intensity 100.
    warmBtn->click();
    waitMs(40);
    intensity->setValue(40);
    waitMs(40);
    CHECK(presets->isDirty());
    QMetaObject::invokeMethod(presets, "resetRequested", Qt::DirectConnection);
    waitMs(80);
    CHECK(activePresetLabel(w.get()).isEmpty());
    CHECK(intensity->value() == 100);
    CHECK(valueText(intensity) == QStringLiteral("100%"));
    CHECK(!presets->isDirty());
    CHECK(!intensity->isEnabled());
    CHECK(presets->activeBadge().isEmpty());

    // Space (before/after) works right after clicking a preset or Intensity.
    QLabel* beforeBadge = nullptr;
    for (QLabel* l : w->findChildren<QLabel*>()) {
        if (l->objectName() == QLatin1String("badge") && l->text() == QLatin1String("BEFORE")) {
            beforeBadge = l;
            break;
        }
    }
    warmBtn->click();
    waitMs(50);
    QTest::keyPress(w.get(), Qt::Key_Space);
    waitMs(40);
    CHECK(beforeBadge && beforeBadge->isVisible());
    QTest::keyRelease(w.get(), Qt::Key_Space);
    waitMs(30);
    CHECK(!beforeBadge || !beforeBadge->isVisible());

    // Inline Intensity editor blocks the B shortcut while focused.
    clickLabel(valueLabel(intensity));
    QLineEdit* ie = intensity->valueEditor();
    CHECK(ie && ie->isVisible());
    QTest::keyClick(ie, Qt::Key_B);
    waitMs(30);
    CHECK(activePresetLabel(w.get()) == QStringLiteral("WARM SNAP"));
    QTest::keyClick(ie, Qt::Key_Escape);
    waitMs(40);

    // Switching presets and Undo restores chip + Intensity.
    QPushButton* emeraldBtn = findPresetButton(w.get(), QStringLiteral("EMERALD CCD"));
    emeraldBtn->click();
    waitMs(40);
    CHECK(activePresetLabel(w.get()) == QStringLiteral("EMERALD CCD"));
    QTest::keyClick(w.get(), Qt::Key_Z, Qt::ControlModifier);
    waitMs(80);
    CHECK(activePresetLabel(w.get()) == QStringLiteral("WARM SNAP"));
    CHECK(presets->activeBadge() == QStringLiteral("WARM SNAP"));
    QTest::keyClick(w.get(), Qt::Key_Z, Qt::ControlModifier);
    waitMs(80);
    CHECK(activePresetLabel(w.get()).isEmpty());
}

// ===========================================================================
// 3. Crop Original full-frame corners (mouse/TrackPoint + touch)
// ===========================================================================

struct CropRectGeom {
    QPointF origin;
    QSizeF size;
};

static CropRectGeom fittedImageRect(ImageCanvas& canvas, int docW, int docH)
{
    const double dpr = canvas.devicePixelRatioF();
    const double logical = canvas.physicalScale() / (dpr > 0.0 ? dpr : 1.0);
    const QSizeF sz(docW * logical, docH * logical);
    return {QPointF((canvas.width() - sz.width()) / 2.0, (canvas.height() - sz.height()) / 2.0), sz};
}

static void sendMouse(QWidget& widget, QEvent::Type type, const QPointF& pos,
                      Qt::MouseButton button, Qt::MouseButtons buttons)
{
    QMouseEvent ev(type, pos, QPointF(widget.mapToGlobal(pos.toPoint())),
                   button, buttons, Qt::NoModifier);
    QCoreApplication::sendEvent(&widget, &ev);
    QCoreApplication::processEvents();
}

static void testCropOriginalCorners(QPointingDevice* dev)
{
    section("Crop Original full-frame corner grab: mouse/TrackPoint + touch");
    struct Config {
        const char* name;
        int docW;
        int docH;
        QSize widget;
    };
    const Config configs[] = {
        {"landscape", 1600, 1200, QSize(800, 600)},
        {"portrait", 1200, 1600, QSize(800, 600)},
        {"rotated", 1600, 1200, QSize(600, 800)},
        {"straightened", 1500, 1000, QSize(750, 500)},
    };

    for (const Config& cfg : configs) {
        ImageCanvas canvas;
        canvas.setImage(QImage(320, 240, QImage::Format_RGB888), QSize(cfg.docW, cfg.docH));
        canvas.resetView();
        canvas.resize(cfg.widget);
        canvas.show();
        (void)QTest::qWaitForWindowExposed(&canvas);
        waitMs(30);
        const double aspect = double(cfg.docW) / double(cfg.docH);

        auto resetFull = [&]() {
            canvas.setCropMode(true, QRectF(0.0, 0.0, 1.0, 1.0));
            canvas.setCropAspect(aspect);
            QCoreApplication::processEvents();
        };
        const CropRectGeom geom = fittedImageRect(canvas, cfg.docW, cfg.docH);
        const QRectF ir(geom.origin, geom.size);
        CHECK_NEAR(ir.width(), ir.height() * aspect, 1.5);

        struct CornerCase {
            int corner; // 0 TL, 1 TR, 2 BL, 3 BR
            QPointF press;
            QPointF move;
        };
        const QPointF tl = ir.topLeft();
        const QPointF tr = ir.topRight();
        const QPointF bl = ir.bottomLeft();
        const QPointF br = ir.bottomRight();
        const double dx = 36.0;
        const double dy = dx / aspect;
        CornerCase cases[4];
        // Click slightly outside the image rect where possible (the old
        // imageRect.contains gate rejected this) yet within the 18 px corner.
        cases[0] = {0, QPointF(tl.x() - 8.0, tl.y() + 8.0), QPointF(tl.x() + dx, tl.y() + dy)};
        cases[1] = {1, QPointF(tr.x() + 8.0, tr.y() + 8.0), QPointF(tr.x() - dx, tr.y() + dy)};
        cases[2] = {2, QPointF(bl.x() - 8.0, bl.y() - 8.0), QPointF(bl.x() + dx, bl.y() - dy)};
        cases[3] = {3, QPointF(br.x() + 8.0, br.y() - 8.0), QPointF(br.x() - dx, br.y() - dy)};

        for (const CornerCase& cc : cases) {
            resetFull();
            sendMouse(canvas, QEvent::MouseButtonPress, cc.press, Qt::LeftButton, Qt::LeftButton);
            sendMouse(canvas, QEvent::MouseMove, cc.move, Qt::NoButton, Qt::LeftButton);
            sendMouse(canvas, QEvent::MouseButtonRelease, cc.move, Qt::LeftButton, Qt::NoButton);
            const QRectF r = canvas.cropRectNormalized();
            if (cc.corner == 0) { // TL anchored at BR
                CHECK(r.x() > 0.02 && r.y() > 0.02);
                CHECK(r.width() < 0.99 && r.height() < 0.99);
                CHECK_NEAR(r.right(), 1.0, 0.01);
                CHECK_NEAR(r.bottom(), 1.0, 0.01);
            } else if (cc.corner == 1) { // TR anchored at BL
                CHECK_NEAR(r.x(), 0.0, 0.01);
                CHECK(r.y() > 0.02);
                CHECK(r.right() < 0.99 && r.height() < 0.99);
                CHECK_NEAR(r.right(), r.width(), 0.01);
                CHECK_NEAR(r.bottom(), 1.0, 0.01);
            } else if (cc.corner == 2) { // BL anchored at TR
                CHECK(r.x() > 0.02);
                CHECK_NEAR(r.y(), 0.0, 0.01);
                CHECK_NEAR(r.right(), 1.0, 0.01);
                CHECK(r.bottom() < 0.99 && r.width() < 0.99);
                CHECK_NEAR(r.bottom(), r.height(), 0.01);
            } else { // BR anchored at TL
                CHECK_NEAR(r.x(), 0.0, 0.01);
                CHECK_NEAR(r.y(), 0.0, 0.01);
                CHECK(r.width() < 0.99 && r.height() < 0.99);
                CHECK_NEAR(r.right(), r.width(), 0.01);
                CHECK_NEAR(r.bottom(), r.height(), 0.01);
            }
        }

        // Inside-image click 16 px from the corner also grabs (new 16-18 px
        // mouse radius; the old 14 px radius missed it).
        resetFull();
        QPointF inside(tl.x() + 16.0, tl.y() + 1.0);
        sendMouse(canvas, QEvent::MouseButtonPress, inside, Qt::LeftButton, Qt::LeftButton);
        sendMouse(canvas, QEvent::MouseMove, QPointF(inside.x() + dx, inside.y() + dy),
                  Qt::NoButton, Qt::LeftButton);
        sendMouse(canvas, QEvent::MouseButtonRelease, QPointF(inside.x() + dx, inside.y() + dy),
                  Qt::LeftButton, Qt::NoButton);
        {
            const QRectF r = canvas.cropRectNormalized();
            CHECK(r.x() > 0.02 && r.y() > 0.02);
            CHECK_NEAR(r.right(), 1.0, 0.01);
            CHECK_NEAR(r.bottom(), 1.0, 0.01);
        }

        // Corner wins over side at the same point (TL drag must anchor BR, not
        // keep the vertical centre fixed as a Left-side resize would).
        resetFull();
        QPointF nearCorner(tl.x() - 7.0, tl.y() + 5.0);
        sendMouse(canvas, QEvent::MouseButtonPress, nearCorner, Qt::LeftButton, Qt::LeftButton);
        sendMouse(canvas, QEvent::MouseMove, QPointF(tl.x() + dx, tl.y() + dy),
                  Qt::NoButton, Qt::LeftButton);
        sendMouse(canvas, QEvent::MouseButtonRelease, QPointF(tl.x() + dx, tl.y() + dy),
                  Qt::LeftButton, Qt::NoButton);
        {
            const QRectF r = canvas.cropRectNormalized();
            CHECK_NEAR(r.right(), 1.0, 0.01);
            CHECK_NEAR(r.bottom(), 1.0, 0.01);
        }

        // Right button never starts a crop drag; a capture lost mid-drag
        // (UngrabMouse) clears the drag state safely.
        resetFull();
        const QRectF beforeRight = canvas.cropRectNormalized();
        sendMouse(canvas, QEvent::MouseButtonPress, cases[0].press, Qt::RightButton, Qt::RightButton);
        sendMouse(canvas, QEvent::MouseButtonRelease, cases[0].press, Qt::RightButton, Qt::NoButton);
        CHECK(canvas.cropRectNormalized() == beforeRight);

        // Touch corners keep working with the 24-28 px touch radius.
        if (dev) {
            const QPointF touchOffsets[4] = {
                QPointF(10.0, 10.0), QPointF(-10.0, 10.0),
                QPointF(10.0, -10.0), QPointF(-10.0, -10.0)};
            const QPointF corners[4] = {tl, tr, bl, br};
            for (int ci = 0; ci < 4; ++ci) {
                const CornerCase& cc = cases[ci];
                resetFull();
                const QPoint pressPt = (corners[ci] + touchOffsets[ci]).toPoint();
                const QPoint movePt = cc.move.toPoint();
                QTest::touchEvent(&canvas, dev).press(0, pressPt).commit();
                QCoreApplication::processEvents();
                QTest::touchEvent(&canvas, dev).move(0, movePt).commit();
                QCoreApplication::processEvents();
                CHECK(canvas.isCropTouchDragging());
                QTest::touchEvent(&canvas, dev).release(0, movePt).commit();
                QCoreApplication::processEvents();
                const QRectF r = canvas.cropRectNormalized();
                if (cc.corner == 0) {
                    CHECK(r.x() > 0.01 && r.y() > 0.01);
                    CHECK(r.width() < 0.99 && r.height() < 0.99);
                    CHECK_NEAR(r.right(), 1.0, 0.02);
                    CHECK_NEAR(r.bottom(), 1.0, 0.02);
                } else if (cc.corner == 1) {
                    CHECK_NEAR(r.x(), 0.0, 0.02);
                    CHECK(r.y() > 0.01);
                    CHECK(r.right() < 0.99 && r.height() < 0.99);
                    CHECK_NEAR(r.right(), r.width(), 0.02);
                    CHECK_NEAR(r.bottom(), 1.0, 0.02);
                } else if (cc.corner == 2) {
                    CHECK(r.x() > 0.01);
                    CHECK_NEAR(r.y(), 0.0, 0.02);
                    CHECK_NEAR(r.right(), 1.0, 0.02);
                    CHECK(r.bottom() < 0.99 && r.width() < 0.99);
                    CHECK_NEAR(r.bottom(), r.height(), 0.02);
                } else {
                    CHECK_NEAR(r.x(), 0.0, 0.02);
                    CHECK_NEAR(r.y(), 0.0, 0.02);
                    CHECK(r.width() < 0.99 && r.height() < 0.99);
                }
            }
        }
        canvas.close();
    }
}

// ===========================================================================
// 4. Trash Ctrl+Z restore (LIFO, pick/saved/session, TIFF/DNG, errors)
// ===========================================================================

static QString trashBaseDir()
{
    const QString dataHome = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    return QDir(dataHome).filePath(QStringLiteral("Trash"));
}

static QStringList trashFilesFor(const QString& fileName)
{
    QStringList out;
    QDir filesDir(QDir(trashBaseDir()).filePath(QStringLiteral("files")));
    for (const QFileInfo& fi : filesDir.entryInfoList(QDir::Files)) {
        if (fi.fileName().startsWith(fileName))
            out << fi.absoluteFilePath();
    }
    return out;
}

static int trashInfoCountForPath(const QString& originalPath)
{
    QDir infoDir(QDir(trashBaseDir()).filePath(QStringLiteral("info")));
    int count = 0;
    for (const QFileInfo& fi : infoDir.entryInfoList({QStringLiteral("*.trashinfo")}, QDir::Files)) {
        QFile f(fi.absoluteFilePath());
        if (!f.open(QIODevice::ReadOnly))
            continue;
        const QString data = QString::fromUtf8(f.readAll());
        for (const QString& line : data.split(QLatin1Char('\n'))) {
            if (line.startsWith(QStringLiteral("Path="))) {
                QString p = line.mid(5).trimmed();
                p.replace(QStringLiteral("%20"), QStringLiteral(" "));
                if (p == originalPath)
                    ++count;
            }
        }
    }
    return count;
}

static void testTrashRestore(const QString& dir)
{
    section("TABLE deletion LIFO buffer + Ctrl+Z / Ctrl+я Trash restore");
    const QString folder = QDir(dir).filePath(QStringLiteral("trash_folder"));
    QDir().mkpath(folder);
    const QString jpg = QFileInfo(QDir(folder).filePath(QStringLiteral("IMG_0001.jpg"))).absoluteFilePath();
    const QString tif = QFileInfo(QDir(folder).filePath(QStringLiteral("IMG_0002.tif"))).absoluteFilePath();
    const QString dng = QFileInfo(QDir(folder).filePath(QStringLiteral("IMG_0003.dng"))).absoluteFilePath();
    CHECK(writeJpeg(jpg, 320, 240, 7));
    CHECK(writeTiff(tif, 200, 150, 3));
    const QByteArray dngBytes = QByteArrayLiteral("II*\0FAKE-DNG-DATA-FOR-TRASH-RESTORE");
    CHECK(writeFileBytes(dng, dngBytes));
    const QByteArray jpgBytes = readFileBytes(jpg);
    const QByteArray tifBytes = readFileBytes(tif);
    CHECK(!jpgBytes.isEmpty() && !tifBytes.isEmpty());

    // Seed pick + saved state for the TIFF before MainWindow loads the stores.
    {
        cf::PicksStore picks(cf::PicksStore::defaultFilePath());
        picks.setPicked(tif, true);
        CHECK(picks.save());
        cf::SavedStore saved(cf::SavedStore::defaultFilePath());
        saved.markSaved(tif, true); // overwritten
        CHECK(saved.save());
    }

    std::unique_ptr<MainWindow> w(createWindow(folder));
    auto* sheet = w->findChild<ContactSheetWidget*>();
    CHECK(sheet != nullptr);
    if (!sheet)
        return;
    CHECK(sheet->count() == 3);
    CHECK(w->findChild<QLabel*>(QStringLiteral("tableCountsLabel"))
          && w->findChild<QLabel*>(QStringLiteral("tableCountsLabel"))->text().contains(QStringLiteral("3 frames")));
    CHECK(w->findChild<QLabel*>(QStringLiteral("tableCountsLabel"))->text().contains(QStringLiteral("1 pick")));

    // Edit the JPEG, then back to TABLE so its session is saved.
    sheet->setCurrentRow(0, false);
    waitMs(30);
    QTest::keyClick(w.get(), Qt::Key_D);
    waitMs(220);
    waitForDevelopFrame(w.get());
    ParamSlider* bright = findSlider(w.get(), QStringLiteral("Brightness"));
    ParamSlider* clarity = findSlider(w.get(), QStringLiteral("Clarity"));
    CHECK(bright && clarity);
    if (bright)
        bright->setValue(37);
    if (clarity)
        clarity->setValue(-18);
    waitMs(80);
    QTest::keyClick(w.get(), Qt::Key_G);
    waitMs(140);
    ensureTable(w.get());
    sheet = w->findChild<ContactSheetWidget*>();
    CHECK(sheet && sheet->count() == 3);
    if (!sheet)
        return;

    // Delete JPEG -> move to Trash, toast tells Ctrl+Z, trashinfo present.
    sheet->setCurrentRow(0, false);
    waitMs(30);
    tableDeleteSelected(w.get());
    CHECK(!QFileInfo::exists(jpg));
    CHECK(visibleToast(w.get()).contains(QStringLiteral("Moved to Trash · Ctrl+Z to undo")));
    CHECK(sheet->count() == 2);
    CHECK(!trashFilesFor(QStringLiteral("IMG_0001.jpg")).isEmpty());
    CHECK(trashInfoCountForPath(jpg) >= 1);

    // Ctrl+Z restores file, sorted order/selection, session edit params,
    // and removes the paired .trashinfo metadata.
    QTest::keyClick(w.get(), Qt::Key_Z, Qt::ControlModifier);
    waitMs(160);
    CHECK(QFileInfo::exists(jpg));
    CHECK(readFileBytes(jpg) == jpgBytes);
    CHECK(visibleToast(w.get()).contains(QStringLiteral("Restored IMG_0001.jpg")));
    CHECK(sheet->count() == 3);
    sheet = w->findChild<ContactSheetWidget*>();
    CHECK(sheet && sheet->currentRow() == 0);
    CHECK(trashInfoCountForPath(jpg) == 0);
    QTest::keyClick(w.get(), Qt::Key_D);
    waitMs(220);
    waitForDevelopFrame(w.get());
    if (ParamSlider* b = findSlider(w.get(), QStringLiteral("Brightness"))) {
        CHECK(b->value() == 37);
        CHECK(valueText(b) == QStringLiteral("+37"));
    }
    if (ParamSlider* c = findSlider(w.get(), QStringLiteral("Clarity"))) {
        CHECK(c->value() == -18);
        CHECK(valueText(c) == QStringLiteral("-18"));
    }
    if (CollapsibleSection* sec = findSection(w.get(), QStringLiteral("sectionLight")))
        CHECK(sec->isDirty());
    QTest::keyClick(w.get(), Qt::Key_G);
    waitMs(140);
    ensureTable(w.get());
    sheet = w->findChild<ContactSheetWidget*>();
    if (!sheet)
        return;

    // Delete TIFF (picked + overwritten saved marker): store records cleared,
    // then Ukrainian Ctrl+я restores file, pick and saved JSON.
    sheet->setCurrentRow(1, false);
    waitMs(30);
    tableDeleteSelected(w.get());
    CHECK(!QFileInfo::exists(tif));
    {
        cf::PicksStore p(cf::PicksStore::defaultFilePath());
        p.load();
        CHECK(!p.isPicked(tif));
        cf::SavedStore s(cf::SavedStore::defaultFilePath());
        s.load();
        CHECK(s.stateFor(tif).isEmpty());
    }
    sendUkrainianCtrlZ(w.get());
    CHECK(QFileInfo::exists(tif));
    CHECK(readFileBytes(tif) == tifBytes);
    CHECK(visibleToast(w.get()).contains(QStringLiteral("Restored IMG_0002.tif")));
    {
        cf::PicksStore p(cf::PicksStore::defaultFilePath());
        CHECK(p.load());
        CHECK(p.isPicked(tif));
        cf::SavedStore s(cf::SavedStore::defaultFilePath());
        CHECK(s.load());
        CHECK(s.stateFor(tif) == QStringLiteral("overwritten"));
    }
    CHECK(w->findChild<QLabel*>(QStringLiteral("tableCountsLabel"))->text().contains(QStringLiteral("3 frames")));
    CHECK(w->findChild<QLabel*>(QStringLiteral("tableCountsLabel"))->text().contains(QStringLiteral("1 pick")));

    // Two deletions -> LIFO restore (DNG then TIFF).
    sheet = w->findChild<ContactSheetWidget*>();
    sheet->setCurrentRow(1, false); // tif
    waitMs(20);
    tableDeleteSelected(w.get());
    sheet = w->findChild<ContactSheetWidget*>();
    CHECK(sheet);
    // After deleting row 1, DNG (now row 1) is selected/current.
    sheet->setCurrentRow(1, false);
    waitMs(20);
    tableDeleteSelected(w.get());
    CHECK(!QFileInfo::exists(tif));
    CHECK(!QFileInfo::exists(dng));
    CHECK(sheet->count() == 1);
    QTest::keyClick(w.get(), Qt::Key_Z, Qt::ControlModifier);
    waitMs(140);
    CHECK(QFileInfo::exists(dng));
    CHECK(readFileBytes(dng) == dngBytes);
    CHECK(!QFileInfo::exists(tif));
    CHECK(visibleToast(w.get()).contains(QStringLiteral("Restored IMG_0003.dng")));
    QTest::keyClick(w.get(), Qt::Key_Z, Qt::ControlModifier);
    waitMs(140);
    CHECK(QFileInfo::exists(tif));
    CHECK(readFileBytes(tif) == tifBytes);
    CHECK(visibleToast(w.get()).contains(QStringLiteral("Restored IMG_0002.tif")));
    sheet = w->findChild<ContactSheetWidget*>();
    CHECK(sheet && sheet->count() == 3);
    if (!sheet)
        return;
    // Sorted order restored.
    CHECK(sheet->currentPath().endsWith(QStringLiteral("IMG_0002.tif")));

    // Missing trash file: stale entry removed + exact message.
    sheet->setCurrentRow(2, false); // dng
    waitMs(30);
    tableDeleteSelected(w.get());
    CHECK(!QFileInfo::exists(dng));
    for (const QString& tf : trashFilesFor(QStringLiteral("IMG_0003.dng")))
        QFile::remove(tf);
    QTest::keyClick(w.get(), Qt::Key_Z, Qt::ControlModifier);
    waitMs(120);
    CHECK(!QFileInfo::exists(dng));
    CHECK(visibleToast(w.get()).contains(QStringLiteral("Cannot restore: file is no longer in Trash")));
    QTest::keyClick(w.get(), Qt::Key_Z, Qt::ControlModifier);
    waitMs(120);
    CHECK(!visibleToast(w.get()).contains(QStringLiteral("file is no longer in Trash")));

    // Restore DNG file for later overwrite tests by rewriting manually? We
    // test overwrite refusal on TIFF: delete TIFF, recreate at target, Ctrl+Z
    // refuses, then remove conflict and Ctrl+Z succeeds.
    sheet = w->findChild<ContactSheetWidget*>();
    sheet->setCurrentRow(1, false); // tif row after dng gone -> entries jpg,tif
    waitMs(20);
    tableDeleteSelected(w.get());
    CHECK(!QFileInfo::exists(tif));
    const QByteArray conflictBytes = QByteArrayLiteral("NEW-CONFLICT-FILE");
    CHECK(writeFileBytes(tif, conflictBytes));
    QTest::keyClick(w.get(), Qt::Key_Z, Qt::ControlModifier);
    waitMs(120);
    CHECK(QFileInfo::exists(tif));
    CHECK(readFileBytes(tif) == conflictBytes);
    CHECK(visibleToast(w.get()).contains(QStringLiteral("Cannot restore")));
    CHECK(QFile::remove(tif));
    QTest::keyClick(w.get(), Qt::Key_Z, Qt::ControlModifier);
    waitMs(140);
    CHECK(QFileInfo::exists(tif));
    CHECK(readFileBytes(tif) == tifBytes);

    // DEVELOP Ctrl+Z stays edit-only even while a deletion is buffered.
    sheet = w->findChild<ContactSheetWidget*>();
    // Delete the JPEG from table.
    for (int i = 0; i < sheet->count(); ++i) {
        if (sheet->visibleRows().contains(i)) {
            // find row 0 (jpg)
            break;
        }
    }
    sheet->setCurrentRow(0, false); // jpg
    waitMs(20);
    tableDeleteSelected(w.get());
    CHECK(!QFileInfo::exists(jpg));
    sheet = w->findChild<ContactSheetWidget*>();
    CHECK(sheet && sheet->count() == 1); // TIFF only (DNG was lost from Trash)
    sheet->setCurrentRow(0, false); // tif now
    waitMs(20);
    QTest::keyClick(w.get(), Qt::Key_D);
    waitMs(220);
    waitForDevelopFrame(w.get());
    ParamSlider* b2 = findSlider(w.get(), QStringLiteral("Brightness"));
    CHECK(b2 != nullptr);
    if (b2) {
        const int before = b2->value();
        b2->setValue(before + 11);
        waitMs(40);
        QTest::keyClick(w.get(), Qt::Key_Z, Qt::ControlModifier);
        waitMs(100);
        CHECK(b2->value() == before); // edit undone only
    }
    CHECK(!QFileInfo::exists(jpg)); // deletion NOT restored in DEVELOP
    QTest::keyClick(w.get(), Qt::Key_G);
    waitMs(140);
    ensureTable(w.get());
    QTest::keyClick(w.get(), Qt::Key_Z, Qt::ControlModifier);
    waitMs(150);
    CHECK(QFileInfo::exists(jpg));
    CHECK(readFileBytes(jpg) == jpgBytes);
    CHECK(visibleToast(w.get()).contains(QStringLiteral("Restored IMG_0001.jpg")));

    // Help popups contain the required shortcut descriptions.
    ensureTable(w.get());
    QPushButton* tableHelp = nullptr;
    for (QPushButton* b : w->findChildren<QPushButton*>()) {
        if (b->objectName() == QLatin1String("helpButton")
            && b->toolTip().startsWith(QStringLiteral("TABLE"))) {
            tableHelp = b;
            break;
        }
    }
    CHECK(tableHelp != nullptr);
    if (tableHelp) {
        tableHelp->click();
        waitMs(40);
        QWidget* popup = QApplication::activePopupWidget();
        CHECK(popup != nullptr);
        if (popup) {
            QLabel* body = popup->findChild<QLabel*>(QStringLiteral("helpBody"));
            CHECK(body != nullptr);
            if (body)
                CHECK(body->text().contains(QStringLiteral("Ctrl+Z: Restore deleted")));
            popup->close();
        }
    }
    ensureTable(w.get());
    QTest::keyClick(w.get(), Qt::Key_D);
    waitMs(240);
    waitForDevelopFrame(w.get());
    QPushButton* devHelp = nullptr;
    for (QPushButton* b : w->findChildren<QPushButton*>()) {
        if (b->objectName() == QLatin1String("helpButton")
            && b->toolTip().startsWith(QStringLiteral("DEVELOP"))) {
            devHelp = b;
            break;
        }
    }
    CHECK(devHelp != nullptr);
    if (devHelp) {
        devHelp->click();
        waitMs(40);
        QWidget* popup = QApplication::activePopupWidget();
        CHECK(popup != nullptr);
        if (popup) {
            QLabel* body = popup->findChild<QLabel*>(QStringLiteral("helpBody"));
            CHECK(body != nullptr);
            if (body)
                CHECK(body->text().contains(QStringLiteral("+/−: Nudge active slider · Click value: Exact input")));
            popup->close();
        }
    }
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

    testSliderActiveNudgeAndExactInput(dev, tmp.path());
    testCopyPasteAndUiSync(tmp.path());
    testPresetUiAndShortcuts(tmp.path());
    testCropOriginalCorners(dev);
    testTrashRestore(tmp.path());

    std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
