// SPDX-License-Identifier: GPL-3.0-or-later
#include "mainwindow.h"

#include "engine/histogramdata.h"
#include "engine/imagepipeline.h"
#include "ui/collapsiblesection.h"
#include "ui/exiflabel.h"
#include "ui/exportdialog.h"
#include "ui/printdialog.h"
#include "ui/filmstrip.h"
#include "ui/histogramwidget.h"
#include "ui/paramslider.h"
#include "ui/touchutils.h"

#include <QAbstractButton>
#include <QAbstractFileIconProvider>
#include <QAction>
#include <QAbstractSpinBox>
#include <QApplication>
#include <QButtonGroup>
#include <QCloseEvent>
#include <QCollator>
#include <QComboBox>
#include <QDir>
#include <QDialog>
#include <QEnterEvent>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemModel>
#include <QFontMetrics>
#include <QFrame>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QKeySequence>
#include <QLabel>
#include <QLineEdit>
#include <QLineF>
#include <QGuiApplication>
#include <QMenu>
#include <QMessageBox>
#include <QMetaObject>
#include <QMouseEvent>
#include <QPainter>
#include <QProgressBar>
#include <QResizeEvent>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QSettings>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QSplitter>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <QTouchEvent>
#include <QTreeView>
#include <QVBoxLayout>
#include <QWindow>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <cmath>

#include <unistd.h>

#if defined(__GLIBC__)
#include <malloc.h>
#endif

namespace {

constexpr int kUndoLimit = 60;
constexpr int kIdleTrimMs = 10000;
constexpr int kRenderIntervalMs = 16;
constexpr int kDetailDebounceMs = 80;
constexpr int kDetailMinMarginPx = 96;
constexpr int kDetailMaxMarginPx = 256;
constexpr int kFolderTreeInitDelayMs = 60;
constexpr quint64 kTightMemoryThresholdBytes = 20ULL * 1024ULL * 1024ULL * 1024ULL;

QString signedInt(int v)
{
    return v > 0 ? QStringLiteral("+") + QString::number(v) : QString::number(v);
}

QString formatDeg(int tenths)
{
    return QString::number(tenths / 10.0, 'f', 1) + QStringLiteral("°");
}

QString formatBytes(qint64 bytes)
{
    if (bytes >= 1024 * 1024)
        return QString::number(bytes / (1024.0 * 1024.0), 'f', 1) + QStringLiteral(" MB");
    if (bytes >= 1024)
        return QString::number(bytes / 1024.0, 'f', 0) + QStringLiteral(" KB");
    return QString::number(bytes) + QStringLiteral(" B");
}

QString prettyPath(const QString& path)
{
    const QString home = QDir::homePath();
    if (path == home)
        return QStringLiteral("~");
    if (path.startsWith(home + QLatin1Char('/')))
        return QStringLiteral("~") + path.mid(home.size());
    return path;
}

QLabel* makeSectionLabel(const QString& text, QWidget* parent = nullptr)
{
    auto* l = new QLabel(text, parent);
    l->setObjectName(QStringLiteral("sectionTitle"));
    return l;
}

QPushButton* makeMiniButton(const QString& text, const QString& tip, bool checkable = false)
{
    auto* b = new QPushButton(text);
    b->setObjectName(QStringLiteral("miniButton"));
    b->setToolTip(tip);
    b->setCheckable(checkable);
    b->setFixedHeight(25);
    b->setFocusPolicy(Qt::NoFocus);
    b->setCursor(Qt::PointingHandCursor);
    return b;
}

QPushButton* makeSectionActionButton(const QString& text, const QString& tip, bool checkable = false)
{
    auto* b = new QPushButton(text);
    b->setObjectName(QStringLiteral("sectionActionButton"));
    b->setToolTip(tip);
    b->setCheckable(checkable);
    b->setFixedHeight(21);
    b->setFocusPolicy(Qt::NoFocus);
    b->setCursor(Qt::PointingHandCursor);
    return b;
}

QPushButton* makeTableToggle(const QString& text, const QString& tip, QWidget* parent)
{
    auto* b = new QPushButton(text, parent);
    b->setObjectName(QStringLiteral("tableToggleButton"));
    b->setCheckable(true);
    b->setAutoExclusive(false);
    b->setFixedHeight(26);
    b->setFocusPolicy(Qt::NoFocus);
    b->setCursor(Qt::PointingHandCursor);
    b->setToolTip(tip);
    return b;
}

bool sameGeometryParams(const cf::EditParams& a, const cf::EditParams& b)
{
    return a.quarterTurns == b.quarterTurns
        && qFuzzyCompare(a.straighten + 1.0, b.straighten + 1.0)
        && qFuzzyCompare(a.crop.x() + 1.0, b.crop.x() + 1.0)
        && qFuzzyCompare(a.crop.y() + 1.0, b.crop.y() + 1.0)
        && qFuzzyCompare(a.crop.width() + 1.0, b.crop.width() + 1.0)
        && qFuzzyCompare(a.crop.height() + 1.0, b.crop.height() + 1.0);
}

cf::EditParams colorSettingsWithGeometry(const cf::EditParams& colorSource, const cf::EditParams& geometrySource)
{
    cf::EditParams p = colorSource;
    p.quarterTurns = geometrySource.quarterTurns;
    p.straighten = geometrySource.straighten;
    p.crop = geometrySource.crop;
    return p;
}

} // namespace

// Compact custom title-bar buttons for the frameless window. Drawn by hand so
// the glyphs stay crisp at any DPI and invert cleanly on hover.
class WindowButton : public QAbstractButton {
public:
    enum Kind { Minimize, Maximize, Restore, Close };

    explicit WindowButton(Kind kind, QWidget* parent = nullptr)
        : QAbstractButton(parent), m_kind(kind)
    {
        setCursor(Qt::PointingHandCursor);
        setFixedSize(34, 26);
        setFocusPolicy(Qt::NoFocus);
        setAttribute(Qt::WA_Hover, true);
    }

    void setKind(Kind kind)
    {
        if (m_kind != kind) {
            m_kind = kind;
            update();
        }
    }

protected:
    void enterEvent(QEnterEvent* event) override
    {
        QAbstractButton::enterEvent(event);
        update();
    }
    void leaveEvent(QEvent* event) override
    {
        QAbstractButton::leaveEvent(event);
        update();
    }
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        const bool hover = underMouse();
        const bool down = isDown();
        QColor bg(Qt::transparent);
        QColor fg(0xCE, 0xCE, 0xCE);
        if (m_kind == Close && hover) {
            bg = down ? QColor(0xD2, 0xD2, 0xD2) : QColor(0xF0, 0xF0, 0xF0);
            fg = QColor(0x14, 0x14, 0x14);
        } else if (hover) {
            bg = down ? QColor(0x3C, 0x3C, 0x3C) : QColor(0x2E, 0x2E, 0x2E);
            fg = QColor(0xFF, 0xFF, 0xFF);
        }
        p.setPen(Qt::NoPen);
        p.setBrush(bg);
        p.drawRoundedRect(QRectF(rect()).adjusted(1.0, 1.0, -1.0, -1.0), 3.0, 3.0);

        QPen pen(fg);
        pen.setWidthF(1.6);
        pen.setCapStyle(Qt::SquareCap);
        p.setPen(pen);
        p.setBrush(Qt::NoBrush);
        const QPointF c = QRectF(rect()).center();
        switch (m_kind) {
        case Minimize:
            p.drawLine(QPointF(c.x() - 5.0, c.y() + 0.5), QPointF(c.x() + 5.0, c.y() + 0.5));
            break;
        case Maximize:
            p.drawRect(QRectF(c.x() - 4.5, c.y() - 4.5, 9.0, 9.0));
            break;
        case Restore: {
            p.drawRect(QRectF(c.x() - 4.5, c.y() - 2.0, 6.5, 6.5));
            p.drawLine(QPointF(c.x() - 2.0, c.y() - 4.5), QPointF(c.x() + 4.5, c.y() - 4.5));
            p.drawLine(QPointF(c.x() + 4.5, c.y() - 4.5), QPointF(c.x() + 4.5, c.y() + 2.0));
            break;
        }
        case Close:
            p.drawLine(QPointF(c.x() - 4.5, c.y() - 4.5), QPointF(c.x() + 4.5, c.y() + 4.5));
            p.drawLine(QPointF(c.x() + 4.5, c.y() - 4.5), QPointF(c.x() - 4.5, c.y() + 4.5));
            break;
        }
    }

private:
    Kind m_kind;
};

namespace {

// A single-line label that elides its text to the available width.
class ElidedLabel : public QLabel {
public:
    ElidedLabel(Qt::TextElideMode mode, QWidget* parent = nullptr)
        : QLabel(parent), m_mode(mode)
    {
        setTextFormat(Qt::PlainText);
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.setPen(palette().color(QPalette::WindowText));
        p.setFont(font());
        const QRect r = contentsRect();
        const QString shown = fontMetrics().elidedText(text(), m_mode, r.width());
        p.drawText(r, int(alignment()) | Qt::AlignVCenter, shown);
    }

private:
    Qt::TextElideMode m_mode;
};

// Compact child widget for the unified bottom dock: paints one continuous
// background, a single 1 px top divider across the whole window and a single
// full-height vertical divider at the left-panel axis.
class BottomDock : public QWidget {
public:
    explicit BottomDock(QWidget* parent = nullptr)
        : QWidget(parent)
    {
        setObjectName(QStringLiteral("bottomDock"));
        setAttribute(Qt::WA_OpaquePaintEvent, true);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.fillRect(rect(), QColor(0x0A, 0x0A, 0x0A));
        p.fillRect(QRect(0, 0, width(), 1), QColor(0x22, 0x22, 0x22));
    }
};

// Hand-painted 22x22 circular ? button: stylesheet min-width overrides would
// otherwise let the button collapse to text width in a tight header layout.
class HelpButton : public QPushButton {
public:
    explicit HelpButton(QWidget* parent = nullptr)
        : QPushButton(parent)
    {
        // 28 px invisible touch target; the painted 22 px circle stays compact.
        setFixedSize(28, 28);
        setFocusPolicy(Qt::NoFocus);
        setCursor(Qt::PointingHandCursor);
        setAttribute(Qt::WA_Hover, true);
        setAccessibleName(QStringLiteral("Quick help"));
        setText(QStringLiteral("?"));
    }

    QSize sizeHint() const override { return QSize(28, 28); }
    QSize minimumSizeHint() const override { return QSize(28, 28); }

protected:
    void enterEvent(QEnterEvent* event) override
    {
        QPushButton::enterEvent(event);
        update();
    }
    void leaveEvent(QEvent* event) override
    {
        QPushButton::leaveEvent(event);
        update();
    }
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        const bool hover = underMouse() && isEnabled();
        const bool down = isDown() && isEnabled();
        QColor bg = down ? QColor(0x2C, 0x2C, 0x2C)
                         : (hover ? QColor(0x18, 0x18, 0x18) : QColor(Qt::transparent));
        QColor border = down ? QColor(0xAA, 0xAA, 0xAA)
                             : (hover ? QColor(0x88, 0x88, 0x88) : QColor(0x4A, 0x4A, 0x4A));
        QColor fg = hover ? QColor(0xFF, 0xFF, 0xFF) : QColor(0xC8, 0xC8, 0xC8);
        if (!isEnabled()) {
            border = QColor(0x30, 0x30, 0x30);
            fg = QColor(0x66, 0x66, 0x66);
            bg = QColor(Qt::transparent);
        }
        const QRectF r = QRectF(rect()).adjusted(3.0, 3.0, -3.0, -3.0);
        p.setPen(QPen(border, 1.0));
        p.setBrush(bg);
        p.drawEllipse(r);
        QFont f = font();
        f.setWeight(QFont::Bold);
        f.setPointSizeF(9.0);
        p.setFont(f);
        p.setPen(fg);
        p.drawText(rect(), Qt::AlignCenter, QStringLiteral("?"));
    }
};

QPushButton* makeHelpButton(QWidget* parent)
{
    auto* b = new HelpButton(parent);
    b->setObjectName(QStringLiteral("helpButton"));
    return b;
}

QString helpHtml(bool tableMode)
{
    QString html = QStringLiteral(
        "<div style='color:#D0D0D0; font-size:9pt;'>"
        "<table cellspacing='0' cellpadding='3'>");
    auto row = [&html](const QString& key, const QString& desc) {
        html += QStringLiteral(
                    "<tr><td style='color:#F0F0F0; padding-right:12px; white-space:nowrap;'><b>%1</b></td>"
                    "<td style='color:#C0C0C0;'>%2</td></tr>")
                    .arg(key, desc);
    };
    if (tableMode) {
        row(QStringLiteral("Navigate"),
            QStringLiteral("Click a frame · ←/→/↑/↓ · Home/End · Ctrl+Wheel changes columns"));
        row(QStringLiteral("Open in DEVELOP"),
            QStringLiteral("Double-click · Enter · D"));
        row(QStringLiteral("Quick Look (hold Space)"),
            QStringLiteral("←/→ navigate · P pick · R / К rotate · Enter opens DEVELOP while Space is held"));
        row(QStringLiteral("Pick"),
            QStringLiteral("P — red wax ring around the frame"));
        row(QStringLiteral("Rotate"),
            QStringLiteral("R or К = +90° · Shift+R or Shift+К = −90°"));
        row(QStringLiteral("Delete to Trash"),
            QStringLiteral("Backspace / Delete — Enter confirms, Esc cancels"));
        row(QStringLiteral("Undo delete"),
            QStringLiteral("Ctrl+Z: Restore deleted — last file moved to Trash (JPEG/TIFF/DNG)"));
        row(QStringLiteral("Markers"),
            QStringLiteral("<span style='color:#E03A32;'>●</span> red = Saved / Overwritten · "
                           "<span style='color:#E6E6E6;'>•</span> white = unsaved edits or an _edited copy"));
        row(QStringLiteral("Touch scroll &amp; preview"),
            QStringLiteral("1-finger drag scrolls · long tap = Hold Space preview · pinch = COLS"));
        row(QStringLiteral("Touch taps"),
            QStringLiteral("Tap selects a frame · double-tap opens it in DEVELOP"));
    } else {
        row(QStringLiteral("Zoom &amp; pan"),
            QStringLiteral("Wheel zooms to cursor · drag pans · Fit · 1:1 shows true 100% pixels · Z toggles Fit / 1:1"));
        row(QStringLiteral("Before / After"),
            QStringLiteral("Hold Space or press \\ (backslash)"));
        row(QStringLiteral("Navigate"),
            QStringLiteral("←/→ previous/next · click the filmstrip below · G or Esc returns to TABLE"));
        row(QStringLiteral("Edit"),
            QStringLiteral("A Auto Levels · C Crop &amp; Rotate · R or К rotate · B DAIDO"));
        row(QStringLiteral("Sliders &amp; sections"),
            QStringLiteral("Double-click a slider to reset · • marks changes · ↺ resets one section · "
                           "right-click a section header for Solo Mode / Expand All / Collapse All"));
        row(QStringLiteral("Active slider"),
            QStringLiteral("Click slider/name/row to activate · +/−: Nudge active slider · Click value: Exact input · "
                           "Shift ±5 (Angle ±0.1° / Shift ±1.0°) · click canvas to clear"));
        row(QStringLiteral("Copy / paste settings"),
            QStringLiteral("Ctrl+Shift+C copies tone/colour/lens/preset (no crop) · Ctrl+Shift+V pastes to the current frame · Ctrl+Z Undo"));
        row(QStringLiteral("Actions"),
            QStringLiteral("P Pick · Ctrl+S Save Copy · Ctrl+Z Undo · F11 Fullscreen"));
        row(QStringLiteral("Touch zoom &amp; pan"),
            QStringLiteral("Pinch = zoom + pan · 1-finger drag pans when zoomed · swipe in Fit = prev./next photo"));
        row(QStringLiteral("Touch taps"),
            QStringLiteral("Double-tap = Fit ↔ 1:1 at tap point · long-press = before/after"));
    }
    html += QStringLiteral("</table></div>");
    return html;
}

class HelpPopup : public QFrame {
public:
    HelpPopup(bool tableMode, QWidget* anchor)
        : QFrame(nullptr, Qt::Popup | Qt::FramelessWindowHint)
    {
        setObjectName(QStringLiteral("helpPopup"));
        setAttribute(Qt::WA_DeleteOnClose, true);
        setAttribute(Qt::WA_AcceptTouchEvents, true);
        setFixedWidth(470);
        auto* lay = new QVBoxLayout(this);
        lay->setContentsMargins(16, 14, 16, 14);
        lay->setSpacing(9);

        auto* title = new QLabel(tableMode ? QStringLiteral("TABLE — Quick Help")
                                           : QStringLiteral("DEVELOP — Quick Help"),
                                 this);
        title->setObjectName(QStringLiteral("helpTitle"));
        title->setFocusPolicy(Qt::NoFocus);
        lay->addWidget(title);

        auto* body = new QLabel(helpHtml(tableMode), this);
        body->setObjectName(QStringLiteral("helpBody"));
        body->setTextFormat(Qt::RichText);
        body->setWordWrap(true);
        body->setFixedWidth(438);
        body->setFocusPolicy(Qt::NoFocus);
        body->setTextInteractionFlags(Qt::NoTextInteraction);
        lay->addWidget(body);

        layout()->activate();
        adjustSize();
        const QPoint anchorTop = anchor->mapToGlobal(QPoint(0, 0));
        QPoint pos = anchor->mapToGlobal(QPoint(0, anchor->height() + 6));
        QScreen* scr = QGuiApplication::screenAt(anchor->mapToGlobal(anchor->rect().center()));
        if (!scr)
            scr = QGuiApplication::primaryScreen();
        if (scr) {
            const QRect avail = scr->availableGeometry();
            pos.setX(std::clamp(pos.x(), avail.left() + 8,
                                std::max(avail.left() + 8, avail.right() - width() - 8)));
            if (pos.y() + height() > avail.bottom() - 8)
                pos.setY(std::max(avail.top() + 8, anchorTop.y() - height() - 6));
            if (pos.y() < avail.top() + 8)
                pos.setY(avail.top() + 8);
        }
        move(pos);
    }

protected:
    bool event(QEvent* event) override
    {
        if (event && (event->type() == QEvent::TouchBegin || event->type() == QEvent::TouchEnd)) {
            close();
            event->accept();
            return true;
        }
        return QFrame::event(event);
    }
    void keyPressEvent(QKeyEvent* event) override
    {
        if (event->key() == Qt::Key_Escape) {
            close();
            event->accept();
            return;
        }
        QFrame::keyPressEvent(event);
    }
};

void showHelpPopup(QWidget* anchor, bool tableMode)
{
    if (!anchor)
        return;
    auto* popup = new HelpPopup(tableMode, anchor);
    popup->show();
    popup->raise();
}

class DarkConfirmDialog {
public:
    static bool confirm(QWidget* parent, const QString& title, const QString& text,
                        const QString& info, const QString& acceptText)
    {
        QDialog dlg(parent, Qt::Dialog | Qt::FramelessWindowHint);
        dlg.setObjectName(QStringLiteral("confirmDialog"));
        dlg.setModal(true);
        auto* lay = new QVBoxLayout(&dlg);
        lay->setContentsMargins(18, 16, 18, 14);
        lay->setSpacing(10);

        auto* titleLabel = new QLabel(title, &dlg);
        titleLabel->setObjectName(QStringLiteral("confirmTitle"));
        lay->addWidget(titleLabel);

        auto* textLabel = new QLabel(text, &dlg);
        textLabel->setObjectName(QStringLiteral("confirmText"));
        textLabel->setWordWrap(true);
        textLabel->setFixedWidth(394);
        lay->addWidget(textLabel);

        auto* infoLabel = new QLabel(info, &dlg);
        infoLabel->setObjectName(QStringLiteral("confirmInfo"));
        infoLabel->setWordWrap(true);
        infoLabel->setFixedWidth(394);
        lay->addWidget(infoLabel);

        auto* row = new QHBoxLayout;
        row->setSpacing(8);
        row->addStretch(1);
        auto* cancelBtn = new QPushButton(QStringLiteral("Cancel"), &dlg);
        cancelBtn->setObjectName(QStringLiteral("confirmCancelButton"));
        cancelBtn->setFixedHeight(30);
        cancelBtn->setAutoDefault(false);
        auto* acceptBtn = new QPushButton(acceptText, &dlg);
        acceptBtn->setObjectName(QStringLiteral("dangerButton"));
        acceptBtn->setFixedHeight(30);
        acceptBtn->setDefault(true);
        acceptBtn->setAutoDefault(true);
        row->addWidget(cancelBtn, 0);
        row->addWidget(acceptBtn, 0);
        lay->addLayout(row);

        QObject::connect(cancelBtn, &QPushButton::clicked, &dlg, &QDialog::reject);
        QObject::connect(acceptBtn, &QPushButton::clicked, &dlg, &QDialog::accept);
        dlg.adjustSize();
        if (QWidget* pw = parent ? parent->window() : nullptr) {
            const QRect pg(pw->mapToGlobal(QPoint(0, 0)), pw->size());
            dlg.move(pg.center() - QPoint(dlg.width() / 2, dlg.height() / 2));
        }
        acceptBtn->setFocus();
        return dlg.exec() == QDialog::Accepted;
    }
};

bool keyMatchesWithCyrillic(const QKeyEvent* event, int latinKey, ushort lowerCyr, ushort upperCyr)
{
    if (!event)
        return false;
    if (event->key() == latinKey)
        return true;
    const ushort keyUnicode = static_cast<ushort>(event->key());
    if (keyUnicode == lowerCyr || keyUnicode == upperCyr)
        return true;
    const QString text = event->text();
    if (text.size() == 1) {
        const ushort u = text.at(0).unicode();
        if (u == lowerCyr || u == upperCyr)
            return true;
    }
    return false;
}

// Physical C/V on a Ukrainian layout produce Cyrillic с/С and м/М.
bool isCopySettingsKeyEvent(const QKeyEvent* event)
{
    return keyMatchesWithCyrillic(event, Qt::Key_C, 0x0441, 0x0421);
}

bool isPasteSettingsKeyEvent(const QKeyEvent* event)
{
    return keyMatchesWithCyrillic(event, Qt::Key_V, 0x043C, 0x041C);
}

bool isRotateKeyEvent(const QKeyEvent* event)
{
    if (!event)
        return false;
    if (event->key() == Qt::Key_R)
        return true;
    const ushort keyUnicode = static_cast<ushort>(event->key());
    if (keyUnicode == 0x043A || keyUnicode == 0x041A) // Ukrainian к / К
        return true;
    const QString text = event->text();
    if (text.size() == 1) {
        const ushort u = text.at(0).unicode();
        if (u == 0x043A || u == 0x041A)
            return true;
    }
    return false;
}

bool isPlusNudgeKey(const QKeyEvent* event)
{
    if (!event)
        return false;
    const int key = event->key();
    if (key == Qt::Key_Plus || key == Qt::Key_Equal)
        return true;
    const QString text = event->text();
    return text == QStringLiteral("+") || text == QStringLiteral("=");
}

bool isMinusNudgeKey(const QKeyEvent* event)
{
    if (!event)
        return false;
    const int key = event->key();
    if (key == Qt::Key_Minus || key == Qt::Key_Underscore)
        return true;
    const QString text = event->text();
    return text == QStringLiteral("-") || text == QStringLiteral("_");
}

// Monochrome folder glyphs for the folder tree (avoids colourful Breeze icons).
class MonoIconProvider : public QAbstractFileIconProvider {
public:
    QIcon icon(IconType type) const override
    {
        switch (type) {
        case Folder:
        case Desktop:
        case Drive:
        case Computer:
            return QIcon(QStringLiteral(":/icons/folder.svg"));
        default:
            return QIcon();
        }
    }
    QIcon icon(const QFileInfo& info) const override
    {
        if (info.isDir())
            return QIcon(QStringLiteral(":/icons/folder.svg"));
        return QIcon();
    }
};

inline bool isTextInput(QWidget* w)
{
    return qobject_cast<QLineEdit*>(w) || qobject_cast<QAbstractSpinBox*>(w);
}

// --- Freedesktop Trash helpers (for TABLE Ctrl+Z restore) -----------------

QStringList trashInfoDirectoriesForPath(const QString& originalAbs)
{
    QStringList dirs;
    QString dataHome = qEnvironmentVariable("XDG_DATA_HOME");
    if (dataHome.isEmpty())
        dataHome = QDir(QDir::homePath()).filePath(QStringLiteral(".local/share"));
    dirs << QDir(dataHome).filePath(QStringLiteral("Trash/info"));
    const QString genericData = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    if (!genericData.isEmpty())
        dirs << QDir(genericData).filePath(QStringLiteral("Trash/info"));
    const QString uid = QString::number(static_cast<qulonglong>(::getuid()));
    // Top-directory trash on the same mount: <mount>/.Trash-<uid>/info.
    const QFileInfo orig(originalAbs);
    QDir dir = orig.absoluteDir();
    while (true) {
        dirs << QDir(dir.filePath(QStringLiteral(".Trash-%1/info").arg(uid))).absolutePath();
        if (!dir.cdUp())
            break;
    }
    const QString home = QDir::homePath();
    dirs << QDir(home).filePath(QStringLiteral(".Trash-%1/info").arg(uid));
    dirs.removeDuplicates();
    return dirs;
}

bool originalPathMatches(const QString& candidate, const QString& originalAbs,
                         const QString& originalCanonical)
{
    if (candidate.trimmed().isEmpty())
        return false;
    const QString clean = QDir::cleanPath(QFileInfo(candidate).absoluteFilePath());
    if (clean == originalAbs || clean == originalCanonical)
        return true;
    const QString canonical = QFileInfo(clean).canonicalFilePath();
    return !canonical.isEmpty()
        && (canonical == originalCanonical || canonical == originalAbs);
}

QString trashInfoPathForTrashFile(const QString& trashFile)
{
    if (trashFile.trimmed().isEmpty())
        return {};
    const QFileInfo fi(trashFile);
    QDir filesDir = fi.absoluteDir();
    if (filesDir.dirName() != QLatin1String("files"))
        return {};
    QDir trashDir = filesDir;
    if (!trashDir.cdUp())
        return {};
    return QDir(trashDir.filePath(QStringLiteral("info")))
        .filePath(fi.fileName() + QStringLiteral(".trashinfo"));
}

struct TrashLookupResult {
    QString trashPath;
    QString infoPath;
};

TrashLookupResult lookupTrashEntryByOriginalPath(const QString& originalAbs,
                                                 const QString& originalCanonical)
{
    TrashLookupResult out;
    const QStringList dirs = trashInfoDirectoriesForPath(originalAbs);
    for (const QString& infoDirPath : dirs) {
        QDir infoDir(infoDirPath);
        if (!infoDir.exists())
            continue;
        const QFileInfoList entries = infoDir.entryInfoList(
            {QStringLiteral("*.trashinfo")}, QDir::Files | QDir::Readable, QDir::Time);
        for (const QFileInfo& info : entries) {
            QFile f(info.absoluteFilePath());
            if (!f.open(QIODevice::ReadOnly))
                continue;
            const QByteArray data = f.read(64 * 1024);
            f.close();
            QString decodedPath;
            const QList<QByteArray> lines = data.split('\n');
            for (const QByteArray& rawLine : lines) {
                QByteArray line = rawLine;
                if (line.endsWith('\r'))
                    line.chop(1);
                if (!line.startsWith("Path="))
                    continue;
                const QByteArray encoded = line.mid(5);
                decodedPath = QString::fromUtf8(QByteArray::fromPercentEncoding(encoded));
                break;
            }
            if (decodedPath.isEmpty())
                continue;
            if (!decodedPath.startsWith(QLatin1Char('/'))) {
                // Relative Path in a top-directory .Trash-$UID: resolve against
                // the mount directory that owns the trash directory.
                QDir mountDir(infoDirPath);
                mountDir.cdUp();
                mountDir.cdUp();
                // mountDir is now .Trash-$UID; its parent is the mount root.
                mountDir.cdUp();
                decodedPath = mountDir.filePath(decodedPath);
            }
            if (!originalPathMatches(decodedPath, originalAbs, originalCanonical))
                continue;
            QString baseName = info.fileName();
            if (baseName.endsWith(QStringLiteral(".trashinfo")))
                baseName.chop(10);
            QDir filesDir(infoDirPath);
            filesDir.cdUp();
            const QString trashFile = QDir(filesDir.filePath(QStringLiteral("files"))).filePath(baseName);
            if (QFileInfo::exists(trashFile)) {
                out.trashPath = QDir::cleanPath(trashFile);
                out.infoPath = QDir::cleanPath(info.absoluteFilePath());
                return out;
            }
        }
    }
    return out;
}

QString findTrashInfoPath(const QString& trashPath, const QString& originalAbs,
                          const QString& originalCanonical)
{
    const QString derived = trashInfoPathForTrashFile(trashPath);
    if (!derived.isEmpty() && QFileInfo::exists(derived))
        return derived;
    const TrashLookupResult found = lookupTrashEntryByOriginalPath(originalAbs, originalCanonical);
    return found.infoPath;
}

// The DEVELOP controls live in a scroll area: its own minimumSizeHint must
// stay small so expanding all accordion sections never inflates the
// MainWindow minimumSizeHint (critical on 1080p / Wayland with panels).
class CompactScrollArea : public QScrollArea {
public:
    using QScrollArea::QScrollArea;

    QSize minimumSizeHint() const override { return QSize(160, 60); }
    QSize sizeHint() const override { return QSize(320, 420); }
};

} // namespace

// ===========================================================================
// Construction
// ===========================================================================

MainWindow::MainWindow(QWidget* parent)
    : QMainWindow(parent)
{
    // Frameless darkroom window: custom title-bar controls live in the info bar
    // and the brand header / info bar act as drag areas.
    setWindowFlags(Qt::Window | Qt::FramelessWindowHint);
    setWindowTitle(QStringLiteral("Cutting Floor"));
    setWindowIcon(QIcon(QStringLiteral(":/icons/cutting-floor.svg")));
    setMinimumSize(1140, 720);
    resize(1800, 1000);

    // Adaptive memory profile from /proc/meminfo: <=16 GiB laptops keep a
    // tight active + nearby-neighbours proxy cache; >=20 GiB systems get ±3.
    const quint64 memBytes = cf::ImageIO::physicalMemoryBytes();
    m_memoryTight = (memBytes == 0 || memBytes < kTightMemoryThresholdBytes);
    m_preloadRadius = m_memoryTight ? 2 : 3;
    m_frameCache.setCapacity(static_cast<size_t>(m_preloadRadius * 2 + 1));

    m_ioPool = new QThreadPool(this);
    const int idealThreads = std::max(1, QThread::idealThreadCount());
    m_ioPool->setMaxThreadCount(std::clamp(idealThreads / 2, 2, 6));
    m_ioPool->setExpiryTimeout(15000);
    m_exportPool = new QThreadPool(this);
    m_exportPool->setMaxThreadCount(1);
    m_exportPool->setExpiryTimeout(15000);

    m_undoTimer = new QTimer(this);
    m_undoTimer->setSingleShot(true);
    m_undoTimer->setInterval(380);
    m_gridTimer = new QTimer(this);
    m_gridTimer->setSingleShot(true);
    m_gridTimer->setInterval(420);
    m_toastTimer = new QTimer(this);
    m_toastTimer->setSingleShot(true);
    m_thumbTimer = new QTimer(this);
    m_thumbTimer->setSingleShot(true);
    m_thumbTimer->setInterval(110);
    m_renderTimer = new QTimer(this);
    m_renderTimer->setSingleShot(true);
    m_renderTimer->setInterval(kRenderIntervalMs);
    m_idleTrimTimer = new QTimer(this);
    m_idleTrimTimer->setSingleShot(true);
    m_idleTrimTimer->setInterval(kIdleTrimMs);
    m_detailDebounceTimer = new QTimer(this);
    m_detailDebounceTimer->setSingleShot(true);
    m_detailDebounceTimer->setInterval(kDetailDebounceMs);
    m_savedStoreTimer = new QTimer(this);
    m_savedStoreTimer->setSingleShot(true);
    m_savedStoreTimer->setInterval(180);
    connect(m_savedStoreTimer, &QTimer::timeout, this, [this]() { flushSavedStore(); });

    m_exportWatcher = new QFutureWatcher<cf::SaveResult>(this);
    m_picksStore.load();
    m_savedStore.load();

    buildUi();
    connectSignals();
    qApp->installEventFilter(this);
    loadSettings();
    m_placeholderText = QStringLiteral("Open a folder to begin");
    updateInfoBar();
    updatePicksUi();
    updateTableHeader();
    updateTableSideInfo();
    updateTableHeaderLayout();
    updateActionStates();
    noteActivity();
}

MainWindow::~MainWindow()
{
    qApp->removeEventFilter(this);
    m_preloadsAllowed.store(false, std::memory_order_relaxed);
    m_preloadEpoch.fetch_add(1, std::memory_order_relaxed);
    if (m_undoTimer)
        m_undoTimer->stop();
    if (m_gridTimer)
        m_gridTimer->stop();
    if (m_toastTimer)
        m_toastTimer->stop();
    if (m_renderTimer)
        m_renderTimer->stop();
    if (m_idleTrimTimer)
        m_idleTrimTimer->stop();
    if (m_detailDebounceTimer)
        m_detailDebounceTimer->stop();
    flushSavedStore();
    if (m_savedStoreTimer)
        m_savedStoreTimer->stop();
    // Workers touch m_frameCache / m_inflightPreloads, so drain before members die.
    if (m_ioPool)
        m_ioPool->waitForDone();
    if (m_exportPool)
        m_exportPool->waitForDone();
}

void MainWindow::loadSettings()
{
    QSettings s;
    const bool migrated = s.value(QStringLiteral("jpegQualityMigratedV19"), false).toBool();
    bool ok = false;
    int q = s.value(QStringLiteral("jpegQuality"), 100).toInt(&ok);
    if (!ok)
        q = 100;
    if (!migrated) {
        // One-time upgrade from the old 92 default to 100. A deliberately
        // customised pre-1.9 value is preserved; subsequent manual changes
        // are saved normally because the migration flag stays set.
        if (!ok || q == 92)
            q = 100;
        s.setValue(QStringLiteral("jpegQuality"), q);
        s.setValue(QStringLiteral("jpegQualityMigratedV19"), true);
    }
    q = std::clamp(q, 70, 100);
    m_qualityValue = q;
    if (m_qualitySpin) {
        const QSignalBlocker blocker(m_qualitySpin);
        m_qualitySpin->setValue(q);
    }
}

void MainWindow::saveQualitySetting()
{
    if (m_qualitySpin)
        m_qualityValue = m_qualitySpin->value();
    QSettings s;
    s.setValue(QStringLiteral("jpegQuality"), m_qualityValue);
}

void MainWindow::noteActivity()
{
    if (m_idleTrimTimer)
        m_idleTrimTimer->start(kIdleTrimMs);
}

void MainWindow::trimMemory()
{
#if defined(__GLIBC__)
    malloc_trim(0);
#endif
}

void MainWindow::onIdleTrim()
{
    // Never trim while background I/O/decodes or exports are still running;
    // re-check shortly after they settle. Single-shot only: no periodic wakeup.
    if (m_loadingFrame || m_exporting
        || (m_ioPool && m_ioPool->activeThreadCount() > 0)
        || (m_exportPool && m_exportPool->activeThreadCount() > 0)) {
        m_idleTrimTimer->start(2000);
        return;
    }
    trimMemory();
}

void MainWindow::updatePreloadState()
{
    const bool allow = m_mode == AppMode::Develop && isVisible() && !isMinimized()
        && isActiveWindow();
    m_preloadsAllowed.store(allow, std::memory_order_relaxed);
    if (!allow)
        m_preloadEpoch.fetch_add(1, std::memory_order_relaxed);
}

void MainWindow::resizeEvent(QResizeEvent* event)
{
    QMainWindow::resizeEvent(event);
    updateTableHeaderLayout();
}

void MainWindow::updateTableHeaderLayout()
{
    if (!m_headerTable)
        return;
    // At the 1140 px minimum width the TABLE toolbar switches to icon/button
    // groups without the COLS/SHOW/SHEET captions so every control stays
    // readable and the path/counts labels never overlap.
    const bool compact = width() < 1320;
    if (m_tableColsLabel)
        m_tableColsLabel->setVisible(!compact);
    if (m_tableShowLabel)
        m_tableShowLabel->setVisible(!compact);
    if (m_tableSheetLabel)
        m_tableSheetLabel->setVisible(!compact);
}

void MainWindow::closeEvent(QCloseEvent* event)
{
    flushSavedStore();
    event->accept();
}

// ===========================================================================
// UI construction
// ===========================================================================

void MainWindow::buildUi()
{
    auto* central = new QWidget(this);
    central->setObjectName(QStringLiteral("root"));
    auto* outer = new QVBoxLayout(central);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);

    outer->addWidget(buildHeaderBar(), 0);

    m_contentStack = new QStackedWidget(central);
    m_contentStack->setObjectName(QStringLiteral("contentStack"));
    m_contentStack->setFrameShape(QFrame::NoFrame);

    // Both pages start as lightweight placeholders; only the page needed for
    // the current mode is populated (the other is built lazily on first use).
    m_tablePage = new QWidget(m_contentStack);
    m_tablePage->setObjectName(QStringLiteral("tablePage"));
    m_developPage = new QWidget(m_contentStack);
    m_developPage->setObjectName(QStringLiteral("developPage"));
    m_contentStack->addWidget(m_tablePage);    // 0 - TABLE
    m_contentStack->addWidget(m_developPage);  // 1 - DEVELOP
    outer->addWidget(m_contentStack, 1);
    setCentralWidget(central);

    // Start on the contact sheet; CLI file arguments switch to DEVELOP on load.
    m_mode = AppMode::Table;
    m_contentStack->setCurrentWidget(m_tablePage);
    if (m_headerStack)
        m_headerStack->setCurrentWidget(m_headerTable);
    if (m_tableTabBtn)
        m_tableTabBtn->setChecked(true);
    if (m_developTabBtn)
        m_developTabBtn->setChecked(false);
}

QWidget* MainWindow::buildHeaderBar()
{
    m_headerBar = new QWidget(this);
    m_headerBar->setObjectName(QStringLiteral("headerBar"));
    m_headerBar->setFixedHeight(46);
    m_headerBar->setProperty("headerDrag", true);
    auto* l = new QHBoxLayout(m_headerBar);
    l->setContentsMargins(14, 0, 2, 0);
    l->setSpacing(8);

    auto* iconLabel = new QLabel(m_headerBar);
    iconLabel->setFixedSize(24, 24);
    iconLabel->setPixmap(QIcon(QStringLiteral(":/icons/cutting-floor.svg")).pixmap(24, 24));
    iconLabel->setProperty("headerDrag", true);
    auto* appTitle = new QLabel(QStringLiteral("CUTTING FLOOR"), m_headerBar);
    appTitle->setObjectName(QStringLiteral("appTitle"));
    appTitle->setProperty("headerDrag", true);
    auto* versionLabel = new QLabel(QStringLiteral("1.11.1"), m_headerBar);
    versionLabel->setObjectName(QStringLiteral("dimLabel"));
    versionLabel->setProperty("headerDrag", true);
    l->addWidget(iconLabel, 0);
    l->addWidget(appTitle, 0);
    l->addWidget(versionLabel, 0);
    l->addSpacing(14);

    m_tableTabBtn = new QPushButton(QStringLiteral("TABLE"), m_headerBar);
    m_tableTabBtn->setObjectName(QStringLiteral("tabButton"));
    m_tableTabBtn->setCheckable(true);
    m_tableTabBtn->setFixedHeight(46);
    m_tableTabBtn->setFocusPolicy(Qt::NoFocus);
    m_tableTabBtn->setCursor(Qt::PointingHandCursor);
    m_tableTabBtn->setToolTip(QStringLiteral("Contact sheet table — cull and pick frames (G)"));
    m_developTabBtn = new QPushButton(QStringLiteral("DEVELOP"), m_headerBar);
    m_developTabBtn->setObjectName(QStringLiteral("tabButton"));
    m_developTabBtn->setCheckable(true);
    m_developTabBtn->setFixedHeight(46);
    m_developTabBtn->setFocusPolicy(Qt::NoFocus);
    m_developTabBtn->setCursor(Qt::PointingHandCursor);
    m_developTabBtn->setToolTip(QStringLiteral("Develop the selected photo (D / Enter from TABLE)"));
    l->addWidget(m_tableTabBtn, 0);
    l->addSpacing(2);
    l->addWidget(m_developTabBtn, 0);
    l->addSpacing(14);

    m_headerStack = new QStackedWidget(m_headerBar);
    m_headerStack->setObjectName(QStringLiteral("headerStack"));
    m_headerStack->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    m_headerStack->setFrameShape(QFrame::NoFrame);
    m_headerDev = buildHeaderDev();
    m_headerTable = buildHeaderTable();
    m_headerStack->addWidget(m_headerDev);
    m_headerStack->addWidget(m_headerTable);
    l->addWidget(m_headerStack, 1);

    m_minBtn = new WindowButton(WindowButton::Minimize, m_headerBar);
    m_minBtn->setToolTip(QStringLiteral("Minimize"));
    m_minBtn->setAccessibleName(QStringLiteral("Minimize"));
    m_maxBtn = new WindowButton(WindowButton::Maximize, m_headerBar);
    m_maxBtn->setToolTip(QStringLiteral("Maximize / restore"));
    m_maxBtn->setAccessibleName(QStringLiteral("Maximize / restore"));
    m_closeBtn = new WindowButton(WindowButton::Close, m_headerBar);
    m_closeBtn->setToolTip(QStringLiteral("Close Cutting Floor"));
    m_closeBtn->setAccessibleName(QStringLiteral("Close"));
    l->addSpacing(4);
    l->addWidget(m_minBtn, 0);
    l->addWidget(m_maxBtn, 0);
    l->addWidget(m_closeBtn, 0);

    connect(m_tableTabBtn, &QPushButton::clicked, this, [this]() { setMode(AppMode::Table); });
    connect(m_developTabBtn, &QPushButton::clicked, this, [this]() { setMode(AppMode::Develop); });
    return m_headerBar;
}

QWidget* MainWindow::buildHeaderDev()
{
    auto* w = new QWidget(m_headerBar);
    w->setObjectName(QStringLiteral("headerDev"));
    w->setProperty("headerDrag", true);
    auto* l = new QHBoxLayout(w);
    l->setContentsMargins(0, 0, 0, 0);
    l->setSpacing(8);

    auto* headerDivider = new QFrame(w);
    headerDivider->setObjectName(QStringLiteral("headerDivider"));
    headerDivider->setFixedSize(1, 18);
    l->addWidget(headerDivider, 0);
    l->addSpacing(2);

    auto* title = new ElidedLabel(Qt::ElideRight, w);
    title->setObjectName(QStringLiteral("infoTitle"));
    title->setMinimumWidth(70);
    title->setMaximumWidth(280);
    title->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
    title->setText(QStringLiteral("Cutting Floor"));
    title->setProperty("headerDrag", true);
    m_infoTitle = title;

    auto* details = new ExifElidedLabel(w);
    details->setObjectName(QStringLiteral("infoDetails"));
    details->setProperty("headerDrag", true);
    details->setMessage(QString());
    m_infoDetails = details;

    m_pickBadge = new QLabel(QStringLiteral("PICK"), w);
    m_pickBadge->setObjectName(QStringLiteral("pickBadge"));
    m_pickBadge->setAlignment(Qt::AlignCenter);
    m_pickBadge->setFixedHeight(22);
    m_pickBadge->setMinimumWidth(46);
    m_pickBadge->setToolTip(QStringLiteral("This frame is picked on the contact sheet (P)"));
    m_pickBadge->hide();

    m_beforeBadge = new QLabel(QStringLiteral("BEFORE"), w);
    m_beforeBadge->setObjectName(QStringLiteral("badge"));
    m_beforeBadge->setAlignment(Qt::AlignCenter);
    m_beforeBadge->setFixedHeight(22);
    m_beforeBadge->setMinimumWidth(62);
    m_beforeBadge->hide();

    m_fitBtn = new QPushButton(QStringLiteral("Fit"), w);
    m_fitBtn->setObjectName(QStringLiteral("ghostButton"));
    m_fitBtn->setFixedHeight(26);
    m_fitBtn->setCursor(Qt::PointingHandCursor);
    m_fitBtn->setToolTip(QStringLiteral("Fit to window (Z toggles Fit / 100%)"));

    m_actualBtn = new QPushButton(QStringLiteral("1:1"), w);
    m_actualBtn->setObjectName(QStringLiteral("ghostButton"));
    m_actualBtn->setFixedHeight(26);
    m_actualBtn->setCursor(Qt::PointingHandCursor);
    m_actualBtn->setToolTip(QStringLiteral("Actual pixels · 100% (Z)"));

    m_zoomLabel = new QLabel(QStringLiteral("FIT · 100%"), w);
    m_zoomLabel->setObjectName(QStringLiteral("valueLabel"));
    m_zoomLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    m_zoomLabel->setFixedWidth(96);

    m_devHelpBtn = makeHelpButton(w);
    m_devHelpBtn->setToolTip(QStringLiteral("DEVELOP quick help & shortcuts"));
    connect(m_devHelpBtn, &QPushButton::clicked, this, [this]() { showHelpPopup(m_devHelpBtn, false); });

    l->addWidget(m_infoTitle, 0);
    l->addWidget(m_infoDetails, 1);
    l->addWidget(m_pickBadge, 0);
    l->addWidget(m_beforeBadge, 0);
    l->addSpacing(2);
    l->addWidget(m_devHelpBtn, 0);
    l->addWidget(m_fitBtn, 0);
    l->addWidget(m_actualBtn, 0);
    l->addWidget(m_zoomLabel, 0);
    m_infoBar = w;
    return w;
}

QWidget* MainWindow::buildHeaderTable()
{
    auto* w = new QWidget(m_headerBar);
    w->setObjectName(QStringLiteral("headerTable"));
    w->setProperty("headerDrag", true);
    auto* l = new QHBoxLayout(w);
    l->setContentsMargins(0, 0, 0, 0);
    l->setSpacing(5);

    auto* path = new ElidedLabel(Qt::ElideMiddle, w);
    path->setObjectName(QStringLiteral("tablePathLabel"));
    path->setProperty("headerDrag", true);
    path->setMinimumWidth(50);
    path->setText(QStringLiteral("Open a folder in the tree"));
    m_tablePathLabel = path;
    l->addWidget(path, 1);

    m_tablePrintBtn = new QPushButton(QStringLiteral("Print"), w);
    m_tablePrintBtn->setObjectName(QStringLiteral("overwriteButton"));
    m_tablePrintBtn->setProperty("tablePrint", true);
    m_tablePrintBtn->setFixedHeight(24);
    m_tablePrintBtn->setFocusPolicy(Qt::NoFocus);
    m_tablePrintBtn->setCursor(Qt::PointingHandCursor);
    m_tablePrintBtn->setToolTip(QStringLiteral("Print the selected frame (Ctrl+P)"));
    connect(m_tablePrintBtn, &QPushButton::clicked, this, &MainWindow::openPrintDialog);
    l->addWidget(m_tablePrintBtn, 0);

    m_tableHelpBtn = makeHelpButton(w);
    m_tableHelpBtn->setToolTip(QStringLiteral("TABLE quick help & shortcuts"));
    connect(m_tableHelpBtn, &QPushButton::clicked, this, [this]() { showHelpPopup(m_tableHelpBtn, true); });
    l->addWidget(m_tableHelpBtn, 0);

    m_tableCountsLabel = new QLabel(QStringLiteral("0 frames · 0 picks"), w);
    m_tableCountsLabel->setObjectName(QStringLiteral("tableCountsLabel"));
    m_tableCountsLabel->setProperty("headerDrag", true);
    l->addWidget(m_tableCountsLabel, 0);
    l->addSpacing(4);

    auto* rowsLabel = new QLabel(QStringLiteral("COLS"), w);
    rowsLabel->setObjectName(QStringLiteral("tableControlLabel"));
    m_tableColsLabel = rowsLabel;
    l->addWidget(rowsLabel, 0);
    m_densityGroup = new QButtonGroup(w);
    m_densityGroup->setExclusive(true);
    for (int cols : {4, 5, 6, 8}) {
        auto* b = new QPushButton(QString::number(cols), w);
        b->setObjectName(QStringLiteral("densityButton"));
        b->setCheckable(true);
        b->setFixedSize(26, 26);
        b->setFocusPolicy(Qt::NoFocus);
        b->setCursor(Qt::PointingHandCursor);
        b->setToolTip(QStringLiteral("%1 frames per film strip (Ctrl+wheel)").arg(cols));
        m_densityGroup->addButton(b, cols);
        m_densityButtons.insert(cols, b);
        l->addWidget(b, 0);
        connect(b, &QPushButton::clicked, this, [this, cols]() { setTableColumns(cols); });
    }
    l->addSpacing(4);

    auto* showLabel = new QLabel(QStringLiteral("SHOW"), w);
    showLabel->setObjectName(QStringLiteral("tableControlLabel"));
    m_tableShowLabel = showLabel;
    l->addWidget(showLabel, 0);
    m_filterAllBtn = makeTableToggle(QStringLiteral("All"), QStringLiteral("Show all frames"), w);
    m_filterPicksBtn = makeTableToggle(QStringLiteral("Picks"), QStringLiteral("Show only picked frames (red wax rings)"), w);
    l->addWidget(m_filterAllBtn, 0);
    l->addWidget(m_filterPicksBtn, 0);
    connect(m_filterAllBtn, &QPushButton::clicked, this, [this]() { setTableFilter(ContactSheetWidget::FilterMode::All); });
    connect(m_filterPicksBtn, &QPushButton::clicked, this, [this]() { setTableFilter(ContactSheetWidget::FilterMode::Picks); });
    l->addSpacing(4);

    auto* sheetLabel = new QLabel(QStringLiteral("SHEET"), w);
    sheetLabel->setObjectName(QStringLiteral("tableControlLabel"));
    m_tableSheetLabel = sheetLabel;
    l->addWidget(sheetLabel, 0);
    m_sheetColorBtn = makeTableToggle(QStringLiteral("Color"), QStringLiteral("Colour contact sheet"), w);
    m_sheetBwBtn = makeTableToggle(QStringLiteral("BW Sheet"), QStringLiteral("High-contrast DAIDO-style monochrome look for the whole sheet (visual only)"), w);
    l->addWidget(m_sheetColorBtn, 0);
    l->addWidget(m_sheetBwBtn, 0);
    connect(m_sheetColorBtn, &QPushButton::clicked, this, [this]() { setTableSheetMode(ContactSheetWidget::SheetMode::Color); });
    connect(m_sheetBwBtn, &QPushButton::clicked, this, [this]() { setTableSheetMode(ContactSheetWidget::SheetMode::BlackWhite); });
    return w;
}

void MainWindow::syncBottomBarHeights()
{
    if (!m_bottomDock || !m_saveFooter || !m_filmstrip)
        return;
    if (QLayout* fl = m_saveFooter->layout())
        fl->activate();
    const int footerNatural = m_saveFooter->sizeHint().height();
    const int stripHeight = m_filmstrip->preferredHeight();
    const int inner = std::max({footerNatural, stripHeight, 100});
    const int dockHeight = 1 + inner; // 1 px continuous top divider
    m_bottomDock->setFixedHeight(dockHeight);
    m_saveFooter->setFixedHeight(inner);
    m_filmstrip->setFixedHeight(inner);
}

QWidget* MainWindow::buildBottomDock()
{
    auto* dock = new BottomDock();
    auto* dl = new QHBoxLayout(dock);
    dl->setContentsMargins(0, 1, 0, 0); // leave the top 1 px line to BottomDock
    dl->setSpacing(0);

    // ---- QUICK SAVE · JPEG (native left section of the dock) ----
    auto* footer = new QWidget(dock);
    footer->setObjectName(QStringLiteral("saveFooter"));
    footer->setFixedWidth(356);
    footer->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Expanding);
    m_saveFooter = footer;
    auto* ft = new QVBoxLayout(footer);
    ft->setContentsMargins(12, 8, 12, 8);
    ft->setSpacing(5);
    ft->addStretch(1);

    auto* qualityRow = new QHBoxLayout;
    qualityRow->setSpacing(6);
    qualityRow->addWidget(makeSectionLabel(QStringLiteral("QUICK SAVE · JPEG")), 0);
    qualityRow->addStretch(1);
    m_resetAllBtn = new QPushButton(QStringLiteral("Reset All"), footer);
    m_resetAllBtn->setObjectName(QStringLiteral("ghostButton"));
    m_resetAllBtn->setFixedHeight(25);
    m_resetAllBtn->setFocusPolicy(Qt::NoFocus);
    m_resetAllBtn->setCursor(Qt::PointingHandCursor);
    m_resetAllBtn->setToolTip(QStringLiteral("Reset all edits on this photo (Ctrl+Z brings them back)"));
    qualityRow->addWidget(m_resetAllBtn, 0);
    m_qualitySpin = new QSpinBox(footer);
    m_qualitySpin->setRange(70, 100);
    m_qualitySpin->setValue(100);
    m_qualitySpin->setButtonSymbols(QAbstractSpinBox::NoButtons);
    m_qualitySpin->setAlignment(Qt::AlignCenter);
    m_qualitySpin->setFixedSize(48, 27);
    m_qualitySpin->setToolTip(QStringLiteral("Quick Save Copy / Overwrite JPEG quality (default 100). Use Export As for more options."));
    qualityRow->addWidget(m_qualitySpin, 0);
    ft->addLayout(qualityRow);

    auto* saveRow = new QHBoxLayout;
    saveRow->setSpacing(6);
    m_saveCopyBtn = new QPushButton(QStringLiteral("Save Copy"), footer);
    m_saveCopyBtn->setObjectName(QStringLiteral("primaryButton"));
    m_saveCopyBtn->setFixedHeight(33);
    m_saveCopyBtn->setMinimumWidth(0);
    m_saveCopyBtn->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    m_saveCopyBtn->setFocusPolicy(Qt::NoFocus);
    m_saveCopyBtn->setCursor(Qt::PointingHandCursor);
    m_saveCopyBtn->setToolTip(QStringLiteral("Quick JPEG copy at full resolution: <name>_edited.jpg (Ctrl+S)"));
    m_exportAsBtn = new QPushButton(QStringLiteral("Export As…"), footer);
    m_exportAsBtn->setObjectName(QStringLiteral("exportAsButton"));
    m_exportAsBtn->setFixedSize(104, 33);
    m_exportAsBtn->setFocusPolicy(Qt::NoFocus);
    m_exportAsBtn->setCursor(Qt::PointingHandCursor);
    m_exportAsBtn->setToolTip(QStringLiteral("Export with detailed options: JPEG / PNG / WebP / TIFF, size, quality and target file size (Ctrl+Shift+E)"));
    m_overwriteBtn = new QPushButton(QStringLiteral("Overwrite"), footer);
    m_overwriteBtn->setObjectName(QStringLiteral("overwriteButton"));
    m_overwriteBtn->setFixedHeight(33);
    m_overwriteBtn->setFixedWidth(88);
    m_overwriteBtn->setFocusPolicy(Qt::NoFocus);
    m_overwriteBtn->setCursor(Qt::PointingHandCursor);
    m_overwriteBtn->setToolTip(QStringLiteral("Replace the original JPEG — asks for confirmation (Ctrl+Shift+S)"));
    saveRow->addWidget(m_saveCopyBtn, 1);
    saveRow->addWidget(m_exportAsBtn, 0);
    saveRow->addWidget(m_overwriteBtn, 0);
    ft->addLayout(saveRow);

    m_exportProgress = new QProgressBar(footer);
    m_exportProgress->setRange(0, 0);
    m_exportProgress->setTextVisible(false);
    m_exportProgress->setFixedHeight(3);
    m_exportProgress->hide();
    ft->addWidget(m_exportProgress);

    auto* toast = new ElidedLabel(Qt::ElideRight, footer);
    toast->setObjectName(QStringLiteral("footerToast"));
    toast->setFixedHeight(18);
    toast->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    m_toastLabel = toast;
    m_toastLabel->hide();
    ft->addWidget(m_toastLabel);
    ft->addStretch(1);

    dl->addWidget(footer, 0);

    // One continuous full-height divider between QUICK SAVE and Filmstrip.
    auto* divider = new QFrame(dock);
    divider->setObjectName(QStringLiteral("bottomDockDivider"));
    divider->setFixedWidth(1);
    divider->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Expanding);
    divider->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    dl->addWidget(divider, 0);

    // ---- Filmstrip (right section of the same dock) ----
    m_filmstrip = new FilmstripWidget(dock);
    dl->addWidget(m_filmstrip, 1);
    return dock;
}

QWidget* MainWindow::buildRightPanel()
{
    auto* right = new QWidget;
    right->setObjectName(QStringLiteral("rightPanel"));
    right->setMinimumWidth(480);
    auto* l = new QVBoxLayout(right);
    l->setContentsMargins(0, 0, 0, 0);
    l->setSpacing(0);
    m_canvas = new ImageCanvas(right);
    m_canvas->setToolTip(QStringLiteral("Wheel: zoom to cursor · Drag: pan · Double-click: Fit / 100%\nTouch: pinch zoom+pan · drag pans zoomed photo · swipe in Fit prev/next · double-tap Fit/1:1 · long-press before/after\nHold Space or press \\: before / after\nG / Esc: contact sheet · P: pick · R / К: rotate"));
    l->addWidget(m_canvas, 1);
    return right;
}

QWidget* MainWindow::buildTablePage()
{
    QWidget* page = m_tablePage ? m_tablePage : new QWidget;
    auto* l = new QHBoxLayout(page);
    l->setContentsMargins(0, 0, 0, 0);
    l->setSpacing(0);

    m_tableSplitter = new QSplitter(Qt::Horizontal, page);
    m_tableSplitter->setObjectName(QStringLiteral("tableSplitter"));
    m_tableSplitter->setHandleWidth(1);
    m_tableSplitter->setChildrenCollapsible(false);

    QWidget* side = buildTableSidePanel();
    side->setMinimumWidth(244);
    side->setMaximumWidth(380);

    m_contactSheet = new ContactSheetWidget(m_tableSplitter);
    m_contactSheet->setObjectName(QStringLiteral("contactSheet"));

    m_tableSplitter->addWidget(side);
    m_tableSplitter->addWidget(m_contactSheet);
    m_tableSplitter->setStretchFactor(0, 0);
    m_tableSplitter->setStretchFactor(1, 1);
    l->addWidget(m_tableSplitter, 1);

    connectTableSignals();
    return page;
}

void MainWindow::ensureTablePage()
{
    if (m_tableBuilt)
        return;
    buildTablePage();
    m_tableBuilt = true;
    applyTablePreferences();
    m_contactSheet->setPicks(m_picksStore.picks());
    recomputeTableEditedPaths();
    m_contactSheet->setItems(buildContactSheetItems(), m_currentIndex);
    if (m_currentIndex >= 0)
        m_contactSheet->setCurrentRow(m_currentIndex, false);
    refreshSavedUi();
    updatePicksUi();
    updateTableHeader();
    updateTableSideInfo();

    // Defer QFileSystemModel + home directory scan until after the first paint:
    // the contact sheet's first rows are far more important than the folder tree.
    QTimer::singleShot(kFolderTreeInitDelayMs, this, [this]() { initFolderTreeModel(); });

    QTimer::singleShot(0, this, [this]() {
        if (m_tableSplitter && m_tableSplitter->width() > 0) {
            const int total = m_tableSplitter->width();
            const int side = std::clamp(286, 250, std::max(250, total - 520));
            m_tableSplitter->setSizes({side, std::max(400, total - side)});
        }
    });
}

void MainWindow::applyTablePreferences()
{
    if (!m_contactSheet)
        return;
    QSettings s;
    int cols = s.value(QStringLiteral("tableColumns"), 5).toInt();
    if (cols != 4 && cols != 5 && cols != 6 && cols != 8)
        cols = 5;
    m_contactSheet->setColumns(cols);
    if (QPushButton* b = m_densityButtons.value(cols))
        b->setChecked(true);
    const int filt = s.value(QStringLiteral("tableFilter"), 0).toInt();
    setTableFilter(filt == 1 ? ContactSheetWidget::FilterMode::Picks : ContactSheetWidget::FilterMode::All);
    const bool bw = s.value(QStringLiteral("tableSheetBw"), false).toBool();
    setTableSheetMode(bw ? ContactSheetWidget::SheetMode::BlackWhite : ContactSheetWidget::SheetMode::Color);
}

void MainWindow::initFolderTreeModel()
{
    if (m_folderTreeInit || !m_folderTree)
        return;
    m_folderTreeInit = true;
    m_fsModel = new QFileSystemModel(this);
    m_fsModel->setFilter(QDir::AllDirs | QDir::NoDotAndDotDot);
    m_fsModel->setReadOnly(true);
    m_fsModel->setIconProvider(new MonoIconProvider);
    const QString home = QDir::homePath();
    m_fsModel->setRootPath(home);
    m_folderTree->setModel(m_fsModel);
    m_folderTree->setRootIndex(m_fsModel->index(home));
    m_folderTree->setColumnHidden(1, true);
    m_folderTree->setColumnHidden(2, true);
    m_folderTree->setColumnHidden(3, true);
    const QString target = !m_pendingTreeSelect.isEmpty() ? m_pendingTreeSelect : m_currentFolder;
    if (!target.isEmpty())
        selectFolderInTree(target);
}

void MainWindow::ensureDevelopPage()
{
    if (m_developBuilt)
        return;
    m_developBuilt = true;

    auto* dl = new QVBoxLayout(m_developPage);
    dl->setContentsMargins(0, 0, 0, 0);
    dl->setSpacing(0);
    m_mainSplitter = new QSplitter(Qt::Horizontal, m_developPage);
    m_mainSplitter->setObjectName(QStringLiteral("mainSplitter"));
    m_mainSplitter->setHandleWidth(1);
    m_mainSplitter->setChildrenCollapsible(false);
    m_leftPanel = buildLeftPanel();
    // Fixed width: expanding sections / showing the thin scrollbar must never
    // push or rescale the photo canvas on the right.
    m_leftPanel->setFixedWidth(356);
    m_mainSplitter->addWidget(m_leftPanel);
    m_mainSplitter->addWidget(buildRightPanel());
    m_mainSplitter->setStretchFactor(0, 0);
    m_mainSplitter->setStretchFactor(1, 1);
    dl->addWidget(m_mainSplitter, 1);
    m_bottomDock = buildBottomDock();
    dl->addWidget(m_bottomDock, 0);
    syncBottomBarHeights();

    connectDevelopSignals();
    if (m_qualitySpin) {
        const QSignalBlocker blocker(m_qualitySpin);
        m_qualitySpin->setValue(m_qualityValue);
    }
    applyParamsToUi(m_params);
    if (m_filmstrip) {
        m_filmstrip->setFiles(m_files, m_currentIndex);
        refreshFilmstripPicks();
        refreshSavedUi();
        // Recreate edited-preview overrides for rows edited in TABLE before
        // the filmstrip existed (lazy page construction).
        for (const QString& raw : m_files) {
            const QString key = QFileInfo(raw).absoluteFilePath();
            const QString editKey = sessionKeyForPath(key);
            const auto it = m_sessions.constFind(editKey);
            const bool edited = m_sessionEdits.contains(editKey)
                || (it != m_sessions.constEnd() && !(it->params == cf::EditParams{}));
            if (edited)
                refreshThumbnailForPath(key);
        }
    }
    if (m_canvas) {
        if (m_frame.ok && m_hasPreview)
            m_canvas->setImage(m_preview, displayDocumentSize());
        else if (m_frame.ok)
            m_canvas->setImage(m_frame.proxy, orientedFullSize());
        else {
            m_canvas->setImage(QImage());
            m_canvas->setPlaceholderText(m_placeholderText);
            m_canvas->resetView();
        }
        m_canvas->setCropAspect(aspectForRatio(m_cropRatioCombo ? m_cropRatioCombo->currentIndex() : 0));
    }
    updateInfoBar();
    updateActionStates();

    QTimer::singleShot(0, this, [this]() {
        if (m_mainSplitter && m_mainSplitter->width() > 0) {
            const int total = m_mainSplitter->width();
            const int left = 356;
            m_mainSplitter->setSizes({left, std::max(400, total - left)});
        }
    });
}

QWidget* MainWindow::buildTableSidePanel()
{
    auto* panel = new QWidget;
    panel->setObjectName(QStringLiteral("tableSidePanel"));
    auto* l = new QVBoxLayout(panel);
    l->setContentsMargins(14, 10, 12, 10);
    l->setSpacing(6);

    auto* folderHead = new QHBoxLayout;
    folderHead->setSpacing(6);
    folderHead->addWidget(makeSectionLabel(QStringLiteral("FOLDERS")));
    folderHead->addStretch(1);
    auto* folderHint = new QLabel(QStringLiteral("click to open"), panel);
    folderHint->setObjectName(QStringLiteral("dimLabel"));
    folderHead->addWidget(folderHint);
    l->addLayout(folderHead);

    m_folderTree = new QTreeView(panel);
    m_folderTree->setObjectName(QStringLiteral("folderTree"));
    m_folderTree->setHeaderHidden(true);
    m_folderTree->setIndentation(14);
    m_folderTree->setUniformRowHeights(true);
    m_folderTree->setAnimated(false);
    m_folderTree->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_folderTree->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_folderTree->setSelectionMode(QAbstractItemView::SingleSelection);
    m_folderTree->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_folderTree->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    m_folderTree->setIconSize(QSize(16, 16));
    m_folderTree->setFrameShape(QFrame::NoFrame);
    m_folderTree->setToolTip(QStringLiteral("Single-click a folder to load it onto the contact sheet"));
    m_folderTree->setMinimumHeight(150);
    cf::touch::enableTouchScroll(m_folderTree, Qt::Vertical);
    cf::touch::setTouchScrollDragStart(m_folderTree, 10);
    l->addWidget(m_folderTree, 1);

    auto* info = new QWidget(panel);
    info->setObjectName(QStringLiteral("tableInfoBlock"));
    auto* il = new QVBoxLayout(info);
    il->setContentsMargins(10, 9, 10, 8);
    il->setSpacing(5);

    auto* folderName = new ElidedLabel(Qt::ElideMiddle, info);
    folderName->setObjectName(QStringLiteral("tableSideFolder"));
    folderName->setText(QStringLiteral("No folder selected"));
    m_tableSideFolderLabel = folderName;
    il->addWidget(folderName);

    m_tableSideCountsLabel = new QLabel(QStringLiteral("0 frames · 0 picks"), info);
    m_tableSideCountsLabel->setObjectName(QStringLiteral("tableSideCounts"));
    il->addWidget(m_tableSideCountsLabel);

    m_clearPicksBtn = new QPushButton(QStringLiteral("Clear Picks"), info);
    m_clearPicksBtn->setObjectName(QStringLiteral("tableSmallButton"));
    m_clearPicksBtn->setFixedHeight(27);
    m_clearPicksBtn->setFocusPolicy(Qt::NoFocus);
    m_clearPicksBtn->setCursor(Qt::PointingHandCursor);
    m_clearPicksBtn->setToolTip(QStringLiteral("Clear all picks in the current folder"));
    connect(m_clearPicksBtn, &QPushButton::clicked, this, &MainWindow::clearCurrentFolderPicks);
    il->addWidget(m_clearPicksBtn, 0, Qt::AlignLeft);

    auto* hint = new QLabel(QStringLiteral("Dbl-Click: Develop · Hold Space: Preview\n· P: Mark · R / К: Rotate"), info);
    hint->setObjectName(QStringLiteral("tableHint"));
    hint->setWordWrap(true);
    il->addWidget(hint);

    auto* toast = new ElidedLabel(Qt::ElideRight, info);
    toast->setObjectName(QStringLiteral("footerToast"));
    toast->setFixedHeight(18);
    toast->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    m_tableToastLabel = toast;
    il->addWidget(m_tableToastLabel);

    l->addWidget(info, 0);
    return panel;
}

QWidget* MainWindow::buildLeftPanel()
{
    auto* panel = new QWidget;
    panel->setObjectName(QStringLiteral("leftPanel"));
    auto* root = new QVBoxLayout(panel);
    root->setContentsMargins(14, 10, 14, 8);
    root->setSpacing(8);

    // ---- live histogram (pinned, never collapses) ----
    auto* histBlock = new QWidget(panel);
    auto* histLayout = new QVBoxLayout(histBlock);
    histLayout->setContentsMargins(0, 0, 0, 0);
    histLayout->setSpacing(3);
    auto* histHead = new QHBoxLayout;
    histHead->setSpacing(6);
    auto* histTitle = makeSectionLabel(QStringLiteral("HISTOGRAM"));
    m_clipLabel = new QLabel(QStringLiteral("SHADOWS 0.0%  ·  HIGHLIGHTS 0.0%"), histBlock);
    m_clipLabel->setObjectName(QStringLiteral("clipLabel"));
    m_clipLabel->setTextFormat(Qt::RichText);
    m_clipLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    histHead->addWidget(histTitle, 0);
    histHead->addStretch(1);
    histHead->addWidget(m_clipLabel, 0);
    histLayout->addLayout(histHead);
    m_histogram = new HistogramWidget(histBlock);
    m_histogram->setFixedHeight(72);
    histLayout->addWidget(m_histogram);
    root->addWidget(histBlock, 0);

    // ---- scrollable accordion (all 7 groups) ----
    m_controlsScroll = new CompactScrollArea(panel);
    m_controlsScroll->setObjectName(QStringLiteral("controlsScroll"));
    m_controlsScroll->setWidgetResizable(true);
    m_controlsScroll->setFrameShape(QFrame::NoFrame);
    m_controlsScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_controlsScroll->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    cf::touch::enableTouchScroll(m_controlsScroll, Qt::Vertical);
    cf::touch::setTouchScrollDragStart(m_controlsScroll, 10);

    auto* content = new QWidget;
    content->setObjectName(QStringLiteral("controlsContent"));
    m_controlsContent = content;
    auto* cl = new QVBoxLayout(content);
    cl->setContentsMargins(0, 0, 0, 0);
    cl->setSpacing(0);

    const auto fmtSigned = [](int v) { return signedInt(v); };
    const auto fmtPlain = [](int v) { return QString::number(v); };
    const auto fmtDeg = [](int v) { return formatDeg(v); };
    const int kRow = 27;

    QSettings settings;
    m_soloMode = settings.value(QStringLiteral("develop/soloMode"), false).toBool();

    const auto addSection = [&](const QString& title, const QString& key, bool expanded,
                                const QString& objectName) {
        auto* sec = new CollapsibleSection(title, expanded, key, 29, content);
        sec->setObjectName(objectName);
        cl->addWidget(sec);
        return sec;
    };

    // 1. LIGHT — open by default
    m_lightSection = addSection(QStringLiteral("LIGHT"), QStringLiteral("develop/section/light"),
                                true, QStringLiteral("sectionLight"));
    auto* lightLay = m_lightSection->contentLayout();
    QWidget* lightParent = m_lightSection->contentWidget();
    m_brightness = new ParamSlider(QStringLiteral("Brightness"), -100, 100, 0, lightParent);
    m_brightness->setFixedHeight(kRow);
    m_brightness->setToolTip(QStringLiteral("Exposure / brightness (double-click to reset)"));
    lightLay->addWidget(m_brightness);
    m_contrast = new ParamSlider(QStringLiteral("Contrast"), -100, 100, 0, lightParent);
    m_contrast->setFixedHeight(kRow);
    m_contrast->setToolTip(QStringLiteral("Smooth S-curve contrast (double-click to reset)"));
    lightLay->addWidget(m_contrast);
    m_highlights = new ParamSlider(QStringLiteral("Highlights"), -100, 100, 0, lightParent);
    m_highlights->setFixedHeight(kRow);
    m_highlights->setToolTip(QStringLiteral("Highlights: negative recovers/darkens bright areas, positive brightens them"));
    lightLay->addWidget(m_highlights);
    m_shadows = new ParamSlider(QStringLiteral("Shadows"), -100, 100, 0, lightParent);
    m_shadows->setFixedHeight(kRow);
    m_shadows->setToolTip(QStringLiteral("Shadows: positive lifts dark areas, negative deepens them"));
    lightLay->addWidget(m_shadows);
    m_clarity = new ParamSlider(QStringLiteral("Clarity"), -100, 100, 0, lightParent);
    m_clarity->setFixedHeight(kRow);
    m_clarity->setToolTip(QStringLiteral("Luminance-only local midtone contrast: positive adds depth and volume, negative softens (double-click to reset)"));
    lightLay->addWidget(m_clarity);
    bindSlider(m_brightness, [](cf::EditParams& p, int v) { p.brightness = v; }, false, fmtSigned);
    bindSlider(m_contrast, [](cf::EditParams& p, int v) { p.contrast = v; }, false, fmtSigned);
    bindSlider(m_highlights, [](cf::EditParams& p, int v) { p.highlights = v; }, false, fmtSigned);
    bindSlider(m_shadows, [](cf::EditParams& p, int v) { p.shadows = v; }, false, fmtSigned);
    bindSlider(m_clarity, [](cf::EditParams& p, int v) { p.clarity = v; }, false, fmtSigned);

    // 2. LEVELS — open by default, Auto lives in the header
    m_levelsSection = addSection(QStringLiteral("LEVELS"), QStringLiteral("develop/section/levels"),
                                 true, QStringLiteral("sectionLevels"));
    auto* levelsLay = m_levelsSection->contentLayout();
    QWidget* levelsParent = m_levelsSection->contentWidget();
    auto* levelsPickRow = new QHBoxLayout;
    levelsPickRow->setSpacing(6);
    m_pickBlackBtn = makeMiniButton(QStringLiteral("Pick Black"), QStringLiteral("Pick Black point: click the darkest area on the photo"), true);
    m_pickWhiteBtn = makeMiniButton(QStringLiteral("Pick White"), QStringLiteral("Pick White point: click the brightest area on the photo"), true);
    levelsPickRow->addWidget(m_pickBlackBtn, 1);
    levelsPickRow->addWidget(m_pickWhiteBtn, 1);
    levelsLay->addLayout(levelsPickRow);
    m_blackPoint = new ParamSlider(QStringLiteral("Black point"), 0, 100, 0, levelsParent);
    m_blackPoint->setFixedHeight(kRow);
    levelsLay->addWidget(m_blackPoint);
    m_whitePoint = new ParamSlider(QStringLiteral("White point"), 0, 100, 100, levelsParent);
    m_whitePoint->setFixedHeight(kRow);
    levelsLay->addWidget(m_whitePoint);
    bindSlider(m_blackPoint, [](cf::EditParams& p, int v) { p.blackPoint = v; }, false, fmtPlain);
    bindSlider(m_whitePoint, [](cf::EditParams& p, int v) { p.whitePoint = v; }, false, fmtPlain);
    m_autoLevelsBtn = makeSectionActionButton(QStringLiteral("Auto"), QStringLiteral("Auto levels — 0.5% / 99.5% luma percentiles (A)"));
    m_levelsSection->addHeaderWidget(m_autoLevelsBtn);

    // 3. WHITE BALANCE — open by default, Auto WB in header, Pick Gray inside
    m_whiteBalanceSection = addSection(QStringLiteral("WHITE BALANCE"), QStringLiteral("develop/section/white_balance"),
                                       true, QStringLiteral("sectionWhiteBalance"));
    auto* wbLay = m_whiteBalanceSection->contentLayout();
    QWidget* wbParent = m_whiteBalanceSection->contentWidget();
    m_pickWbBtn = makeMiniButton(QStringLiteral("Pick Gray"), QStringLiteral("Pick Gray point: click a neutral gray area on the photo"), true);
    wbLay->addWidget(m_pickWbBtn);
    m_temp = new ParamSlider(QStringLiteral("Temp"), -100, 100, 0, wbParent);
    m_temp->setFixedHeight(kRow);
    m_temp->setToolTip(QStringLiteral("Temperature: blue (cool) ↔ yellow (warm)"));
    wbLay->addWidget(m_temp);
    m_tint = new ParamSlider(QStringLiteral("Tint"), -100, 100, 0, wbParent);
    m_tint->setFixedHeight(kRow);
    m_tint->setToolTip(QStringLiteral("Tint: green ↔ magenta"));
    wbLay->addWidget(m_tint);
    bindSlider(m_temp, [](cf::EditParams& p, int v) { p.temp = v; }, false, fmtSigned);
    bindSlider(m_tint, [](cf::EditParams& p, int v) { p.tint = v; }, false, fmtSigned);
    m_autoWbBtn = makeSectionActionButton(QStringLiteral("Auto WB"), QStringLiteral("Gray-world auto white balance"));
    m_whiteBalanceSection->addHeaderWidget(m_autoWbBtn);

    // 4. COLOR — collapsed by default
    m_colorSection = addSection(QStringLiteral("COLOR"), QStringLiteral("develop/section/color"),
                                false, QStringLiteral("sectionColor"));
    auto* colorLay = m_colorSection->contentLayout();
    QWidget* colorParent = m_colorSection->contentWidget();
    m_saturation = new ParamSlider(QStringLiteral("Saturation"), -100, 100, 0, colorParent);
    m_saturation->setFixedHeight(kRow);
    m_saturation->setToolTip(QStringLiteral("Global colour saturation (−100 = monochrome, +100 = vivid)"));
    colorLay->addWidget(m_saturation);
    m_vibrance = new ParamSlider(QStringLiteral("Vibrance"), -100, 100, 0, colorParent);
    m_vibrance->setFixedHeight(kRow);
    m_vibrance->setToolTip(QStringLiteral("Saturation weighted toward muted colours — protects already saturated areas"));
    colorLay->addWidget(m_vibrance);
    m_colorCyan = new ParamSlider(QStringLiteral("Cyan"), -100, 100, 0, colorParent);
    m_colorCyan->setFixedHeight(kRow);
    m_colorCyan->setToolTip(QStringLiteral("Cyan ↔ warm balance: positive cools yellow casts, negative warms cyan shadows"));
    colorLay->addWidget(m_colorCyan);
    m_colorGreen = new ParamSlider(QStringLiteral("Green"), -100, 100, 0, colorParent);
    m_colorGreen->setFixedHeight(kRow);
    m_colorGreen->setToolTip(QStringLiteral("Green ↔ magenta balance: negative removes green RGBE casts, positive adds green"));
    colorLay->addWidget(m_colorGreen);
    m_colorRed = new ParamSlider(QStringLiteral("Red"), -100, 100, 0, colorParent);
    m_colorRed->setFixedHeight(kRow);
    m_colorRed->setToolTip(QStringLiteral("Red / skin-tone warmth balance: positive enriches reds, negative cools"));
    colorLay->addWidget(m_colorRed);
    bindSlider(m_saturation, [](cf::EditParams& p, int v) { p.saturation = v; }, false, fmtSigned);
    bindSlider(m_vibrance, [](cf::EditParams& p, int v) { p.vibrance = v; }, false, fmtSigned);
    bindSlider(m_colorCyan, [](cf::EditParams& p, int v) { p.colorCyan = v; }, false, fmtSigned);
    bindSlider(m_colorGreen, [](cf::EditParams& p, int v) { p.colorGreen = v; }, false, fmtSigned);
    bindSlider(m_colorRed, [](cf::EditParams& p, int v) { p.colorRed = v; }, false, fmtSigned);

    // 5. CROP & ROTATE — collapsed by default, ±90° always one click away in header
    m_cropSection = addSection(QStringLiteral("CROP & ROTATE"), QStringLiteral("develop/section/crop_rotate"),
                               false, QStringLiteral("sectionCropRotate"));
    auto* cropLay = m_cropSection->contentLayout();
    QWidget* cropParent = m_cropSection->contentWidget();
    m_rotLeftBtn = makeSectionActionButton(QStringLiteral("-90°"), QStringLiteral("Rotate 90° counter-clockwise (Shift+R / Shift+К)"));
    m_rotRightBtn = makeSectionActionButton(QStringLiteral("+90°"), QStringLiteral("Rotate 90° clockwise (R / К)"));
    m_cropSection->addHeaderWidget(m_rotLeftBtn);
    m_cropSection->addHeaderWidget(m_rotRightBtn);

    auto* cropRow = new QHBoxLayout;
    cropRow->setSpacing(6);
    m_cropRatioCombo = new QComboBox(cropParent);
    m_cropRatioCombo->addItems({QStringLiteral("Free"), QStringLiteral("Original"), QStringLiteral("4:3"),
                                QStringLiteral("3:2"), QStringLiteral("16:9"), QStringLiteral("1:1"),
                                QStringLiteral("4:5")});
    m_cropRatioCombo->setFixedHeight(27);
    m_cropRatioCombo->setMinimumWidth(96);
    m_cropRatioCombo->setFocusPolicy(Qt::NoFocus);
    m_cropRatioCombo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_cropRatioCombo->setToolTip(QStringLiteral("Crop aspect ratio"));
    cf::touch::enableTouchComboBox(m_cropRatioCombo);
    cropRow->addWidget(m_cropRatioCombo, 1);
    m_cropBtn = new QPushButton(QStringLiteral("Crop"), cropParent);
    m_cropBtn->setCheckable(true);
    m_cropBtn->setFixedSize(64, 27);
    m_cropBtn->setFocusPolicy(Qt::NoFocus);
    m_cropBtn->setCursor(Qt::PointingHandCursor);
    m_cropBtn->setToolTip(QStringLiteral("Crop on the photo · C enters, C / Enter applies, Esc cancels"));
    cropRow->addWidget(m_cropBtn, 0);
    cropLay->addLayout(cropRow);

    auto* angleRow = new QHBoxLayout;
    angleRow->setSpacing(6);
    m_levelBtn = makeMiniButton(QStringLiteral("Level"), QStringLiteral("Level horizon (L): drag a line along the horizon or any edge that should be level"), true);
    m_levelBtn->setFixedWidth(64);
    m_straighten = new ParamSlider(QStringLiteral("Angle"), -450, 450, 0, cropParent);
    m_straighten->setLabelWidth(46);
    m_straighten->setFixedHeight(27);
    m_straighten->setToolTip(QStringLiteral("Straighten −45°…+45° · grid appears while adjusting · double-click to reset"));
    angleRow->addWidget(m_levelBtn, 0);
    angleRow->addWidget(m_straighten, 1);
    cropLay->addLayout(angleRow);
    bindSlider(m_straighten, [](cf::EditParams& p, int v) { p.straighten = v / 10.0; }, true, fmtDeg, true);

    // Apply / Cancel / Reset exist only while a crop frame is active.
    m_cropActionRow = new QWidget(cropParent);
    auto* cropBtns = new QHBoxLayout(m_cropActionRow);
    cropBtns->setContentsMargins(0, 0, 0, 0);
    cropBtns->setSpacing(6);
    m_cropApplyBtn = new QPushButton(QStringLiteral("Apply"), m_cropActionRow);
    m_cropApplyBtn->setFixedHeight(27);
    m_cropApplyBtn->setFocusPolicy(Qt::NoFocus);
    m_cropApplyBtn->setCursor(Qt::PointingHandCursor);
    m_cropApplyBtn->setToolTip(QStringLiteral("Apply crop (Enter or double-click inside crop frame)"));
    m_cropCancelBtn = new QPushButton(QStringLiteral("Cancel"), m_cropActionRow);
    m_cropCancelBtn->setFixedHeight(27);
    m_cropCancelBtn->setFocusPolicy(Qt::NoFocus);
    m_cropCancelBtn->setCursor(Qt::PointingHandCursor);
    m_cropCancelBtn->setToolTip(QStringLiteral("Discard the crop frame (Esc)"));
    m_cropResetBtn = new QPushButton(QStringLiteral("Reset"), m_cropActionRow);
    m_cropResetBtn->setFixedHeight(27);
    m_cropResetBtn->setFocusPolicy(Qt::NoFocus);
    m_cropResetBtn->setCursor(Qt::PointingHandCursor);
    m_cropResetBtn->setToolTip(QStringLiteral("Reset crop to the whole frame"));
    cropBtns->addWidget(m_cropApplyBtn, 1);
    cropBtns->addWidget(m_cropCancelBtn, 1);
    cropBtns->addWidget(m_cropResetBtn, 1);
    m_cropActionRow->setVisible(false);
    cropLay->addWidget(m_cropActionRow);

    // 6. LENS / SENSOR — collapsed by default
    m_lensSection = addSection(QStringLiteral("LENS / SENSOR"), QStringLiteral("develop/section/lens_sensor"),
                               false, QStringLiteral("sectionLensSensor"));
    auto* lensLay = m_lensSection->contentLayout();
    QWidget* lensParent = m_lensSection->contentWidget();
    m_defringe = new ParamSlider(QStringLiteral("Defringe"), 0, 100, 0, lensParent);
    m_defringe->setFixedHeight(kRow);
    m_defringe->setToolTip(QStringLiteral("Suppress purple/violet and green halos only along high-contrast luminance edges (F828 chromatic aberration)"));
    lensLay->addWidget(m_defringe);
    m_chromaDenoise = new ParamSlider(QStringLiteral("Chroma NR"), 0, 100, 0, lensParent);
    m_chromaDenoise->setFixedHeight(kRow);
    m_chromaDenoise->setToolTip(QStringLiteral("Soften colour noise in Cb/Cr only (YCbCr) — keeps luma sharp and luminance grain alive"));
    lensLay->addWidget(m_chromaDenoise);
    m_sharpness = new ParamSlider(QStringLiteral("Sharpness"), 0, 100, 0, lensParent);
    m_sharpness->setFixedHeight(kRow);
    m_sharpness->setToolTip(QStringLiteral("Luminance unsharp mask: crispens edges, text and fine detail without colour fringing (0 = off)"));
    lensLay->addWidget(m_sharpness);
    bindSlider(m_defringe, [](cf::EditParams& p, int v) { p.defringe = v; }, false, fmtPlain);
    bindSlider(m_chromaDenoise, [](cf::EditParams& p, int v) { p.chromaDenoise = v; }, false, fmtPlain);
    bindSlider(m_sharpness, [](cf::EditParams& p, int v) { p.sharpness = v; }, false, fmtPlain);

    // 7. PRESETS — collapsed by default; extensible container of preset cards.
    // Currently holds one compact collapsible card: DAIDO (formerly the
    // former standalone BW preset block). New presets can be added to
    // this same vertical layout in future versions.
    m_presetsSection = addSection(QStringLiteral("PRESETS"), QStringLiteral("develop/section/presets"),
                                  false, QStringLiteral("sectionPresets"));
    auto* presetsLay = m_presetsSection->contentLayout();
    presetsLay->setContentsMargins(4, 2, 4, 0);
    presetsLay->setSpacing(2);

    m_daidoSection = new CollapsibleSection(QStringLiteral("DAIDO"), false,
                                            QStringLiteral("develop/section/presets_daido"), 28,
                                            m_presetsSection->contentWidget());
    m_daidoSection->setObjectName(QStringLiteral("sectionDaido"));
    m_daidoSection->setShowResetIndicator(false);
    m_daidoSection->setContextMenuEnabled(false);
    presetsLay->addWidget(m_daidoSection);

    m_bwToggleBtn = new ToggleSwitch(m_daidoSection);
    m_bwToggleBtn->setToolTip(QStringLiteral("DAIDO preset on/off — high-contrast black & white with film grain (B)"));
    m_bwToggleBtn->setAccessibleName(QStringLiteral("DAIDO preset"));
    m_daidoSection->addHeaderWidget(m_bwToggleBtn);

    auto* daidoLay = m_daidoSection->contentLayout();
    daidoLay->setContentsMargins(4, 2, 4, 5);
    daidoLay->setSpacing(2);
    QWidget* daidoParent = m_daidoSection->contentWidget();
    m_bwPunch = new ParamSlider(QStringLiteral("Punch"), 0, 100, 70, daidoParent);
    m_bwPunch->setFixedHeight(kRow);
    m_bwPunch->setToolTip(QStringLiteral("DAIDO hard S-curve intensity"));
    daidoLay->addWidget(m_bwPunch);
    m_bwCrush = new ParamSlider(QStringLiteral("Crush"), 0, 100, 55, daidoParent);
    m_bwCrush->setFixedHeight(kRow);
    m_bwCrush->setToolTip(QStringLiteral("DAIDO crushed blacks and hard whites"));
    daidoLay->addWidget(m_bwCrush);
    m_bwGrain = new ParamSlider(QStringLiteral("Grain"), 0, 100, 28, daidoParent);
    m_bwGrain->setFixedHeight(kRow);
    m_bwGrain->setToolTip(QStringLiteral("DAIDO monochrome film grain strength"));
    daidoLay->addWidget(m_bwGrain);
    m_bwGrainSize = new ParamSlider(QStringLiteral("Grain size"), 0, 100, 35, daidoParent);
    m_bwGrainSize->setFixedHeight(kRow);
    m_bwGrainSize->setToolTip(QStringLiteral("DAIDO film grain cell size"));
    daidoLay->addWidget(m_bwGrainSize);

    auto* filterRow = new QHBoxLayout;
    filterRow->setSpacing(6);
    auto* filterLabel = new QLabel(QStringLiteral("Filter"), daidoParent);
    filterLabel->setObjectName(QStringLiteral("sliderLabel"));
    filterLabel->setFixedWidth(90);
    m_filterCombo = new QComboBox(daidoParent);
    m_filterCombo->addItems({QStringLiteral("Neutral"), QStringLiteral("Orange"), QStringLiteral("Red")});
    m_filterCombo->setFixedHeight(27);
    m_filterCombo->setFocusPolicy(Qt::NoFocus);
    m_filterCombo->setToolTip(QStringLiteral("DAIDO colour filter mix before monochrome conversion"));
    cf::touch::enableTouchComboBox(m_filterCombo);
    m_bwResetBtn = new QPushButton(QStringLiteral("Reset"), daidoParent);
    m_bwResetBtn->setFixedSize(60, 27);
    m_bwResetBtn->setFocusPolicy(Qt::NoFocus);
    m_bwResetBtn->setCursor(Qt::PointingHandCursor);
    m_bwResetBtn->setToolTip(QStringLiteral("Reset DAIDO preset to defaults"));
    filterRow->addWidget(filterLabel, 0);
    filterRow->addWidget(m_filterCombo, 1);
    filterRow->addWidget(m_bwResetBtn, 0);
    daidoLay->addLayout(filterRow);

    bindSlider(m_bwPunch, [](cf::EditParams& p, int v) { p.bwPunch = v; }, false, fmtPlain);
    bindSlider(m_bwCrush, [](cf::EditParams& p, int v) { p.bwCrush = v; }, false, fmtPlain);
    bindSlider(m_bwGrain, [](cf::EditParams& p, int v) { p.bwGrain = v; }, false, fmtPlain);
    bindSlider(m_bwGrainSize, [](cf::EditParams& p, int v) { p.bwGrainSize = v; }, false, fmtPlain);

    cl->addStretch(1);
    m_controlsScroll->setWidget(content);
    root->addWidget(m_controlsScroll, 1);

    for (CollapsibleSection* section : {m_lightSection, m_levelsSection, m_whiteBalanceSection,
                                        m_colorSection, m_cropSection, m_lensSection, m_presetsSection})
        wireTopLevelSection(section);

    return panel;
}

void MainWindow::wireTopLevelSection(CollapsibleSection* section)
{
    if (!section)
        return;
    connect(section, &CollapsibleSection::expandedChanged, this, [this, section](bool expanded) {
        handleSectionExpanded(section, expanded);
    });
    connect(section, &CollapsibleSection::resetRequested, this, [this, section]() {
        resetSection(section);
    });
    connect(section, &CollapsibleSection::headerContextMenuRequested, this, &MainWindow::showSectionContextMenu);
}

void MainWindow::handleSectionExpanded(CollapsibleSection* section, bool expanded)
{
    if (!expanded || !m_soloMode)
        return;
    for (CollapsibleSection* other : {m_lightSection, m_levelsSection, m_whiteBalanceSection,
                                      m_colorSection, m_cropSection, m_lensSection, m_presetsSection}) {
        if (other && other != section && other->isExpanded())
            other->setExpanded(false);
    }
}

void MainWindow::ensureSectionVisible(CollapsibleSection* section)
{
    if (!section || !m_controlsScroll || !m_controlsContent)
        return;
    if (QLayout* layout = m_controlsContent->layout())
        layout->activate();
    m_controlsScroll->ensureWidgetVisible(section, 0, 6);
    // One zero-delay re-check after Qt settles the newly shown content layout.
    QTimer::singleShot(0, this, [this, section]() {
        if (!m_controlsScroll || !m_controlsContent || !section)
            return;
        if (QLayout* layout = m_controlsContent->layout())
            layout->activate();
        m_controlsScroll->ensureWidgetVisible(section, 0, 8);
    });
}

void MainWindow::showSectionContextMenu(const QPoint& globalPos)
{
    QMenu menu(this);
    QAction* solo = menu.addAction(QStringLiteral("Solo Mode (one group open at a time)"));
    solo->setCheckable(true);
    solo->setChecked(m_soloMode);
    menu.addSeparator();
    QAction* expandAll = menu.addAction(QStringLiteral("Expand All"));
    QAction* collapseAll = menu.addAction(QStringLiteral("Collapse All"));
    QAction* resetLayout = menu.addAction(QStringLiteral("Reset Layout"));

    QAction* chosen = menu.exec(globalPos);
    if (!chosen)
        return;
    if (chosen == solo) {
        setSoloMode(!m_soloMode);
    } else if (chosen == expandAll) {
        if (m_soloMode)
            setSoloMode(false);
        for (CollapsibleSection* section : {m_lightSection, m_levelsSection, m_whiteBalanceSection,
                                            m_colorSection, m_cropSection, m_lensSection, m_presetsSection}) {
            if (section)
                section->setExpanded(true);
        }
    } else if (chosen == collapseAll) {
        for (CollapsibleSection* section : {m_lightSection, m_levelsSection, m_whiteBalanceSection,
                                            m_colorSection, m_cropSection, m_lensSection, m_presetsSection}) {
            if (section)
                section->setExpanded(false);
        }
    } else if (chosen == resetLayout) {
        resetSectionLayout();
    }
}

void MainWindow::setSoloMode(bool enabled)
{
    if (m_soloMode == enabled)
        return;
    m_soloMode = enabled;
    QSettings().setValue(QStringLiteral("develop/soloMode"), enabled);
    if (!enabled)
        return;
    bool keptOne = false;
    for (CollapsibleSection* section : {m_lightSection, m_levelsSection, m_whiteBalanceSection,
                                        m_colorSection, m_cropSection, m_lensSection, m_presetsSection}) {
        if (!section || !section->isExpanded())
            continue;
        if (!keptOne)
            keptOne = true;
        else
            section->setExpanded(false);
    }
}

void MainWindow::resetSectionLayout()
{
    if (m_soloMode)
        setSoloMode(false);
    CollapsibleSection* sections[] = {m_lightSection, m_levelsSection, m_whiteBalanceSection,
                                      m_colorSection, m_cropSection, m_lensSection, m_presetsSection};
    const bool defaults[] = {true, true, true, false, false, false, false};
    for (int i = 0; i < 7; ++i) {
        if (sections[i])
            sections[i]->setExpanded(defaults[i]);
    }
    if (m_daidoSection)
        m_daidoSection->setExpanded(false);
    if (m_controlsScroll)
        m_controlsScroll->verticalScrollBar()->setValue(0);
}

void MainWindow::resetSection(CollapsibleSection* section)
{
    if (!section || !m_frame.ok)
        return;
    cf::EditParams def;
    cf::EditParams next = m_params;
    bool geometry = false;
    bool presetsReset = false;

    if (section == m_lightSection) {
        next.brightness = def.brightness;
        next.contrast = def.contrast;
        next.highlights = def.highlights;
        next.shadows = def.shadows;
        next.clarity = def.clarity;
    } else if (section == m_levelsSection) {
        next.blackPoint = def.blackPoint;
        next.whitePoint = def.whitePoint;
    } else if (section == m_whiteBalanceSection) {
        next.temp = def.temp;
        next.tint = def.tint;
    } else if (section == m_colorSection) {
        next.saturation = def.saturation;
        next.vibrance = def.vibrance;
        next.colorCyan = def.colorCyan;
        next.colorGreen = def.colorGreen;
        next.colorRed = def.colorRed;
    } else if (section == m_cropSection) {
        next.quarterTurns = def.quarterTurns;
        next.straighten = def.straighten;
        next.crop = def.crop;
        geometry = true;
    } else if (section == m_lensSection) {
        next.defringe = def.defringe;
        next.chromaDenoise = def.chromaDenoise;
        next.sharpness = def.sharpness;
    } else if (section == m_presetsSection) {
        next.bw = def.bw;
        next.bwFilter = def.bwFilter;
        next.bwPunch = def.bwPunch;
        next.bwCrush = def.bwCrush;
        next.bwGrain = def.bwGrain;
        next.bwGrainSize = def.bwGrainSize;
        presetsReset = true;
    } else {
        return;
    }

    if (next == m_params)
        return;

    if (geometry) {
        if (m_cropMode) {
            m_cropMode = false;
            if (m_canvas) {
                m_canvas->setCropMode(false);
                m_canvas->setGridVisible(false);
            }
        }
        m_straightenDragging = false;
        if (m_gridTimer)
            m_gridTimer->stop();
    }

    pushDiscreteUndo();
    m_params = next;
    if (presetsReset && m_daidoSection)
        m_daidoSection->setExpanded(false);
    if (geometry && m_canvas)
        m_canvas->setGridVisible(false);
    applyParamsToUi(m_params);
    rebuildImage(geometry);
    if (geometry)
        updateInfoBar();
    updateActionStates();
    showToast(QStringLiteral("%1 reset").arg(section->title()), 1800);
}

void MainWindow::updateSectionIndicators()
{
    if (!m_lightSection || !m_presetsSection)
        return; // DEVELOP page not built yet
    const cf::EditParams def;
    m_lightSection->setDirty(m_params.brightness != def.brightness || m_params.contrast != def.contrast
                             || m_params.highlights != def.highlights || m_params.shadows != def.shadows
                             || m_params.clarity != def.clarity);
    m_levelsSection->setDirty(m_params.blackPoint != def.blackPoint || m_params.whitePoint != def.whitePoint);
    m_whiteBalanceSection->setDirty(m_params.temp != def.temp || m_params.tint != def.tint);
    m_colorSection->setDirty(m_params.saturation != def.saturation || m_params.vibrance != def.vibrance
                             || m_params.colorCyan != def.colorCyan || m_params.colorGreen != def.colorGreen
                             || m_params.colorRed != def.colorRed);
    m_cropSection->setDirty(m_params.quarterTurns != def.quarterTurns
                            || std::abs(m_params.straighten - def.straighten) > 1e-9
                            || !cropIsFull(m_params.crop));
    m_lensSection->setDirty(m_params.defringe != def.defringe
                            || m_params.chromaDenoise != def.chromaDenoise
                            || m_params.sharpness != def.sharpness);
    const bool presetDirty = m_params.bw != def.bw || m_params.bwFilter != def.bwFilter
                             || m_params.bwPunch != def.bwPunch || m_params.bwCrush != def.bwCrush
                             || m_params.bwGrain != def.bwGrain || m_params.bwGrainSize != def.bwGrainSize;
    m_presetsSection->setDirty(presetDirty);
    m_presetsSection->setActiveBadge(m_params.bw ? QStringLiteral("DAIDO") : QString());
}

void MainWindow::bindSlider(ParamSlider* slider, const std::function<void(cf::EditParams&, int)>& setter,
                            bool geometry, const std::function<QString(int)>& formatter, bool isStraighten)
{
    m_sliderFormatters.insert(slider, formatter);
    if (isStraighten) {
        slider->setShiftNudgeStep(10); // 0.1°/unit => Shift = 1.0°
        slider->setEditScale(10.0, 1);
    } else {
        slider->setShiftNudgeStep(5);
        slider->setEditScale(1.0, 0);
    }
    connect(slider, &ParamSlider::activated, this, &MainWindow::setActiveParamSlider);
    connect(slider, &ParamSlider::exactValueEntered, this,
            [this, slider, setter, geometry, formatter, isStraighten](int v) {
        if (m_syncingUi || !m_frame.ok)
            return;
        if (isStraighten && m_cropMode)
            return;
        const int clamped = std::clamp(v, slider->minimum(), slider->maximum());
        if (clamped == slider->value())
            return;
        pushDiscreteUndo();
        m_syncingUi = true;
        slider->setValue(clamped);
        m_syncingUi = false;
        setter(m_params, clamped);
        slider->setDisplayText(formatter(clamped));
        m_lastCommittedParams = m_params;
        m_lastCommittedRatio = currentRatioIndex();
        if (isStraighten && !m_cropMode) {
            m_canvas->setGridVisible(true);
            m_gridTimer->start();
        }
        rebuildImage(geometry);
        if (geometry)
            updateInfoBar();
        updateActionStates();
        updateActiveThumbnailNow();
    });
    connect(slider, &ParamSlider::valueChanged, this, [this, slider, setter, geometry, formatter, isStraighten](int v) {
        if (m_syncingUi)
            return;
        if (!m_frame.ok)
            return;
        if (isStraighten && m_cropMode)
            return;
        setter(m_params, v);
        slider->setDisplayText(formatter(v));
        if (isStraighten) {
            scheduleUndoCommit();
            if (!m_cropMode) {
                m_canvas->setGridVisible(true);
                if (!m_straightenDragging)
                    m_gridTimer->start();
            }
            scheduleRender(true);
        } else {
            scheduleUndoCommit();
            scheduleRender(geometry);
            if (geometry)
                updateInfoBar();
        }
        updateActionStates();
    });
    connect(slider, &ParamSlider::resetRequested, this, [this, slider, setter, geometry, formatter, isStraighten]() {
        if (m_syncingUi || !m_frame.ok)
            return;
        if (isStraighten && m_cropMode)
            return;
        const int def = slider->defaultValue();
        if (slider->value() == def)
            return;
        pushDiscreteUndo();
        m_syncingUi = true;
        slider->setValue(def);
        m_syncingUi = false;
        setter(m_params, def);
        slider->setDisplayText(formatter(def));
        m_lastCommittedParams = m_params;
        m_lastCommittedRatio = currentRatioIndex();
        if (isStraighten) {
            if (!m_cropMode) {
                m_canvas->setGridVisible(true);
                m_gridTimer->start();
            }
        }
        rebuildImage(geometry);
        if (geometry)
            updateInfoBar();
        updateActionStates();
    });
    connect(slider, &ParamSlider::sliderReleased, this, [this]() {
        commitPendingUndo();
        flushPendingRender();
    });
    if (isStraighten) {
        connect(slider, &ParamSlider::sliderPressed, this, [this]() {
            m_straightenDragging = true;
            m_gridTimer->stop();
            if (m_frame.ok && !m_cropMode)
                m_canvas->setGridVisible(true);
        });
        connect(slider, &ParamSlider::sliderReleased, this, [this]() {
            m_straightenDragging = false;
            if (m_frame.ok && !m_cropMode)
                m_gridTimer->start();
        });
    }
}

void MainWindow::scheduleRender(bool geometryDirty)
{
    if (!m_frame.ok)
        return;
    m_renderPending = true;
    if (geometryDirty)
        m_pendingGeometryDirty = true;
    if (!m_renderTimer) {
        flushPendingRender();
        return;
    }
    // Coalesce bursts of slider events into at most one rebuild per frame tick.
    if (!m_renderTimer->isActive())
        m_renderTimer->start();
}

void MainWindow::flushPendingRender()
{
    if (!m_renderTimer || !m_renderPending)
        return;
    m_renderTimer->stop();
    const bool geometryDirty = m_pendingGeometryDirty;
    m_renderPending = false;
    m_pendingGeometryDirty = false;
    rebuildImage(geometryDirty);
}

// ===========================================================================
// TABLE / DEVELOP modes, picks and contact sheet
// ===========================================================================

void MainWindow::connectTableSignals()
{
    connect(m_contactSheet, &ContactSheetWidget::rowActivated, this, [this](int row) {
        if (m_mode != AppMode::Table)
            return;
        if (row >= 0 && row < m_files.size()) {
            m_contactSheet->setCurrentRow(row, false);
            setMode(AppMode::Develop);
        }
    });
    connect(m_contactSheet, &ContactSheetWidget::pickToggled, this, [this](const QString& path, bool picked) {
        if (path.isEmpty() || m_picksStore.isPicked(path) == picked)
            return;
        m_picksStore.setPicked(path, picked);
        m_picksStore.save();
        updatePicksUi();
    });
    connect(m_contactSheet, &ContactSheetWidget::rotateRequested, this, [this](int row, int direction) {
        if (m_mode == AppMode::Table)
            rotateTableRow(row, direction);
    });
    connect(m_contactSheet, &ContactSheetWidget::deleteRequested, this, [this](int row) {
        if (m_mode == AppMode::Table && row >= 0 && row < m_files.size())
            removePhotos({row}, true);
    });
    connect(m_contactSheet, &ContactSheetWidget::currentRowChanged, this, [this](int row) {
        if (m_mode == AppMode::Table && row >= 0 && row < m_files.size())
            m_currentIndex = row;
        if (m_tablePrintBtn)
            m_tablePrintBtn->setEnabled(m_currentIndex >= 0 && m_currentIndex < m_files.size() && !m_exporting);
    });
    connect(m_contactSheet, &ContactSheetWidget::contextMenuRequested, this, &MainWindow::showContactSheetMenu);
    connect(m_contactSheet, &ContactSheetWidget::columnsChanged, this, [this](int cols) {
        for (auto it = m_densityButtons.constBegin(); it != m_densityButtons.constEnd(); ++it)
            it.value()->setChecked(it.key() == cols);
        QSettings().setValue(QStringLiteral("tableColumns"), cols);
    });
    if (m_folderTree) {
        connect(m_folderTree, &QTreeView::clicked, this, [this](const QModelIndex& idx) {
            if (!idx.isValid() || !m_fsModel)
                return;
            const QString folder = m_fsModel->filePath(idx);
            if (QFileInfo(folder).isDir()) {
                m_startInDevelop = false;
                openFolder(folder);
            }
        });
        connect(m_folderTree, &QTreeView::activated, this, [this](const QModelIndex& idx) {
            if (!idx.isValid() || !m_fsModel)
                return;
            const QString folder = m_fsModel->filePath(idx);
            if (QFileInfo(folder).isDir()) {
                m_startInDevelop = false;
                openFolder(folder);
            }
        });
    }
}

void MainWindow::setMode(AppMode mode)
{
    if (m_contactSheet)
        m_contactSheet->stopPreview();
    if (mode == m_mode) {
        if (mode == AppMode::Table) {
            ensureTablePage();
            if (m_contactSheet)
                m_contactSheet->setFocus(Qt::OtherFocusReason);
        }
        return;
    }
    if (mode == AppMode::Table) {
        if (m_mode == AppMode::Develop) {
            // Leaving Develop keeps every committed edit and undo step, but
            // cancels transient modes (uncommitted crop frame, pickers, compare).
            if (m_cropMode)
                exitCropMode(false);
            if (m_pickMode != ImageCanvas::PickMode::None) {
                m_pickMode = ImageCanvas::PickMode::None;
                if (m_canvas)
                    m_canvas->setPickMode(ImageCanvas::PickMode::None);
            }
            if (m_compareHeld || m_compareToggled) {
                m_compareHeld = false;
                m_compareToggled = false;
                updateCompareView();
            }
            flushPendingRender();
            commitPendingUndo();
            updateActiveThumbnailNow();
            saveCurrentSession();
        }
        applyMode(AppMode::Table);
        if (m_developBuilt)
            releaseDevelopFrame();
        noteActivity();
        return;
    }

    // Switching to DEVELOP.
    ensureDevelopPage();
    applyMode(AppMode::Develop);
    if (m_mode == AppMode::Develop) {
        int row = m_contactSheet ? m_contactSheet->currentRow() : -1;
        if (row < 0)
            row = m_currentIndex;
        if (row >= 0 && row < m_files.size() && (row != m_currentIndex || !m_frame.ok))
            showFrame(row);
        else if (m_contactSheet)
            m_contactSheet->setCurrentRow(row, false);
        if (m_canvas)
            m_canvas->setFocus(Qt::OtherFocusReason);
    }
    noteActivity();
}

void MainWindow::applyMode(AppMode mode)
{
    if (mode == AppMode::Table)
        ensureTablePage();
    else
        ensureDevelopPage();
    m_mode = mode;
    if (m_contentStack)
        m_contentStack->setCurrentWidget(mode == AppMode::Table ? m_tablePage : m_developPage);
    if (m_headerStack)
        m_headerStack->setCurrentWidget(mode == AppMode::Table ? m_headerTable : m_headerDev);
    if (m_tableTabBtn)
        m_tableTabBtn->setChecked(mode == AppMode::Table);
    if (m_developTabBtn)
        m_developTabBtn->setChecked(mode == AppMode::Develop);

    if (mode == AppMode::Table) {
        updatePreloadState();
        // Keep the active Develop frame visible when returning to the table.
        if (m_contactSheet->filterMode() == ContactSheetWidget::FilterMode::Picks
            && m_currentIndex >= 0 && m_currentIndex < m_files.size()) {
            const QString key = QFileInfo(m_files.at(m_currentIndex)).absoluteFilePath();
            if (!m_picksStore.isPicked(key))
                setTableFilter(ContactSheetWidget::FilterMode::All);
        }
        recomputeTableEditedPaths();
        updatePicksUi();
        refreshSavedUi();
        if (m_currentIndex >= 0 && m_currentIndex < m_files.size())
            m_contactSheet->setCurrentRow(m_currentIndex, true);
        updateTableHeader();
        updateTableSideInfo();
        if (m_contactSheet)
            m_contactSheet->setFocus(Qt::OtherFocusReason);
    } else {
        updatePreloadState();
        updateInfoBar();
        updateActionStates();
        refreshSavedUi();
        if (m_pickBadge)
            m_pickBadge->setVisible(m_frame.ok && m_picksStore.isPicked(activePathKey()));
        if (m_canvas)
            m_canvas->setFocus(Qt::OtherFocusReason);
    }
    noteActivity();
}

void MainWindow::openInDevelop(int row)
{
    if (row < 0 || row >= m_files.size())
        return;
    if (m_contactSheet && m_contactSheet->currentRow() != row)
        m_contactSheet->setCurrentRow(row, true);
    setMode(AppMode::Develop);
}

QList<ContactSheetItem> MainWindow::buildContactSheetItems() const
{
    QList<ContactSheetItem> items;
    items.reserve(m_files.size());
    for (const QString& raw : m_files) {
        const QFileInfo fi(raw);
        ContactSheetItem item;
        item.path = fi.absoluteFilePath();
        item.fileName = fi.fileName();
        item.edited = m_tableEditedPaths.contains(item.path);
        items.append(item);
    }
    return items;
}

bool MainWindow::isPathEditedForTable(const QString& path) const
{
    const QString key = QFileInfo(path).absoluteFilePath();
    const QString editKey = sessionKeyForPath(key);
    cf::EditParams p;
    if (m_frame.ok && !activePathKey().isEmpty() && sessionKeyForPath(activePathKey()) == editKey) {
        p = m_params;
    } else if (!editKey.isEmpty() && m_sessionEdits.contains(editKey)) {
        p = m_sessionEdits.value(editKey);
    } else {
        const auto it = m_sessions.constFind(editKey);
        if (it != m_sessions.constEnd())
            p = it->params;
    }
    if (p != cf::EditParams{})
        return true;
    return QFileInfo::exists(cf::ImageIO::editedCopyPath(key));
}

int MainWindow::quarterTurnsForPath(const QString& path) const
{
    const QString key = QFileInfo(path).absoluteFilePath();
    const QString editKey = sessionKeyForPath(key);
    int turns = 0;
    if (m_frame.ok && !activePathKey().isEmpty() && sessionKeyForPath(activePathKey()) == editKey) {
        turns = m_params.quarterTurns;
    } else if (!editKey.isEmpty() && m_sessionEdits.contains(editKey)) {
        turns = m_sessionEdits.value(editKey).quarterTurns;
    } else {
        const auto it = m_sessions.constFind(editKey);
        if (it != m_sessions.constEnd())
            turns = it->params.quarterTurns;
    }
    return ((turns % 4) + 4) % 4;
}

void MainWindow::recomputeTableEditedPaths()
{
    QSet<QString> edited;
    QHash<QString, int> rotations;
    for (const QString& raw : m_files) {
        const QString key = QFileInfo(raw).absoluteFilePath();
        if (isPathEditedForTable(key))
            edited.insert(key);
        const int turns = quarterTurnsForPath(key);
        if (turns != 0)
            rotations.insert(key, turns);
    }
    m_tableEditedPaths = edited;
    if (m_contactSheet) {
        m_contactSheet->setEditedPaths(edited);
        m_contactSheet->setRotations(rotations);
    }
    if (m_filmstrip)
        m_filmstrip->setEditedPaths(edited);
}

void MainWindow::rotateTableRow(int row, int direction)
{
    if (row < 0 || row >= m_files.size() || m_exporting)
        return;
    const QString key = QFileInfo(m_files.at(row)).absoluteFilePath();
    const QString editKey = sessionKeyForPath(key);
    const int step = direction >= 0 ? 1 : 3;
    if (m_frame.ok && !activePathKey().isEmpty() && sessionKeyForPath(activePathKey()) == editKey && !m_cropMode) {
        rotateQuarter(direction);
        recomputeTableEditedPaths();
        return;
    }
    auto it = m_sessions.find(editKey);
    cf::EditParams oldParams = m_sessionEdits.contains(editKey)
        ? m_sessionEdits.value(editKey)
        : (it != m_sessions.constEnd() ? it->params : cf::EditParams{});
    cf::EditParams next = oldParams;
    next.quarterTurns = (next.quarterTurns + step) % 4;
    next.crop = cf::ImagePipeline::rotatedCrop(next.crop, direction >= 0 ? 1 : -1);
    if (it == m_sessions.constEnd())
        it = m_sessions.insert(editKey, EditSession{});
    EditSession& session = it.value();
    session.undoStack.append(oldParams);
    while (session.undoStack.size() > kUndoLimit)
        session.undoStack.removeFirst();
    session.params = next;
    session.lastCommitted = next;
    m_sessionEdits.insert(editKey, next);
    refreshThumbnailForPath(key);
    updateEditedIndicatorForPath(key);
    recomputeTableEditedPaths();
    showToast(QStringLiteral("%1 · %2")
                  .arg(direction >= 0 ? QStringLiteral("Rotated +90°") : QStringLiteral("Rotated −90°"),
                       QFileInfo(key).fileName()),
              1600);
}

void MainWindow::refreshFilmstripPicks()
{
    if (m_filmstrip)
        m_filmstrip->setPickedPaths(m_picksStore.picks());
}

void MainWindow::refreshSavedUi()
{
    if (m_contactSheet)
        m_contactSheet->setSavedStates(m_savedStore.states());
    if (m_filmstrip)
        m_filmstrip->setSavedStates(m_savedStore.states());
}

void MainWindow::scheduleSavedStoreSave()
{
    m_savedStoreDirty = true;
    if (m_savedStoreTimer)
        m_savedStoreTimer->start();
}

void MainWindow::flushSavedStore()
{
    if (m_savedStoreTimer)
        m_savedStoreTimer->stop();
    if (!m_savedStoreDirty)
        return;
    if (m_savedStore.save())
        m_savedStoreDirty = false;
}

void MainWindow::markFrameSaved(const QString& sourcePath, bool overwritten)
{
    if (sourcePath.trimmed().isEmpty())
        return;
    const QString abs = QFileInfo(sourcePath).absoluteFilePath();
    if (!m_savedStore.markSaved(abs, overwritten))
        return;
    scheduleSavedStoreSave();
    refreshSavedUi();
}

void MainWindow::updatePicksUi()
{
    if (m_contactSheet)
        m_contactSheet->setPicks(m_picksStore.picks());
    refreshFilmstripPicks();
    if (m_pickBadge)
        m_pickBadge->setVisible(m_frame.ok && m_picksStore.isPicked(activePathKey()));
    updateTableHeader();
    updateTableSideInfo();
}

void MainWindow::updateTableHeader()
{
    if (m_tablePathLabel) {
        if (m_currentFolder.isEmpty()) {
            m_tablePathLabel->setText(QStringLiteral("Open a folder in the tree"));
            m_tablePathLabel->setToolTip(QString());
        } else {
            m_tablePathLabel->setText(prettyPath(m_currentFolder));
            m_tablePathLabel->setToolTip(m_currentFolder);
        }
    }
    if (m_tablePrintBtn)
        m_tablePrintBtn->setEnabled(m_mode == AppMode::Table && m_currentIndex >= 0
                                    && m_currentIndex < m_files.size() && !m_exporting);
    if (!m_tableCountsLabel)
        return;
    const int total = m_files.size();
    const int picks = m_picksStore.countInPaths(m_files);
    QString text = QStringLiteral("%1 frame%2 · %3 pick%4")
                       .arg(total).arg(total == 1 ? QString() : QStringLiteral("s"))
                       .arg(picks).arg(picks == 1 ? QString() : QStringLiteral("s"));
    if (m_contactSheet && m_contactSheet->filterMode() == ContactSheetWidget::FilterMode::Picks && total > 0)
        text += QStringLiteral(" · %1 shown").arg(m_contactSheet->visibleCount());
    m_tableCountsLabel->setText(text);
}

void MainWindow::updateTableSideInfo()
{
    const int total = m_files.size();
    const int picks = m_picksStore.countInPaths(m_files);
    if (m_tableSideFolderLabel) {
        if (m_currentFolder.isEmpty()) {
            m_tableSideFolderLabel->setText(QStringLiteral("No folder selected"));
            m_tableSideFolderLabel->setToolTip(QString());
        } else {
            QString name = QFileInfo(m_currentFolder).fileName();
            if (name.isEmpty())
                name = m_currentFolder;
            m_tableSideFolderLabel->setText(name);
            m_tableSideFolderLabel->setToolTip(m_currentFolder);
        }
    }
    if (m_tableSideCountsLabel) {
        m_tableSideCountsLabel->setText(QStringLiteral("%1 frame%2 · %3 pick%4")
                                            .arg(total).arg(total == 1 ? QString() : QStringLiteral("s"))
                                            .arg(picks).arg(picks == 1 ? QString() : QStringLiteral("s")));
    }
    if (m_clearPicksBtn) {
        m_clearPicksBtn->setEnabled(picks > 0);
        m_clearPicksBtn->setText(picks > 0 ? QStringLiteral("Clear Picks (%1)").arg(picks) : QStringLiteral("Clear Picks"));
        m_clearPicksBtn->setToolTip(QStringLiteral("Clear all picks in the current folder"));
    }
}

void MainWindow::togglePickForPath(const QString& path)
{
    if (path.isEmpty())
        return;
    const QString key = QFileInfo(path).absoluteFilePath();
    const bool nowPicked = !m_picksStore.isPicked(key);
    m_picksStore.setPicked(key, nowPicked);
    m_picksStore.save();
    updatePicksUi();
    showToast(nowPicked ? QStringLiteral("Picked · %1").arg(QFileInfo(key).fileName())
                        : QStringLiteral("Unpicked · %1").arg(QFileInfo(key).fileName()), 1800);
}

void MainWindow::togglePickAtTableRow(int row)
{
    if (!m_contactSheet || row < 0 || row >= m_files.size())
        return;
    togglePickForPath(m_files.at(row));
}

void MainWindow::clearCurrentFolderPicks()
{
    if (m_contactSheet)
        m_contactSheet->stopPreview();
    const int picks = m_picksStore.countInPaths(m_files);
    if (picks <= 0)
        return;
    QMessageBox box(this);
    box.setIcon(QMessageBox::Question);
    box.setWindowTitle(QStringLiteral("Clear Picks"));
    const QString folderName = m_currentFolder.isEmpty() ? QString() : QFileInfo(m_currentFolder).fileName();
    box.setText(QStringLiteral("Clear %1 pick%2 in %3?")
                    .arg(picks).arg(picks == 1 ? QString() : QStringLiteral("s"))
                    .arg(folderName.isEmpty() ? QStringLiteral("this folder") : QStringLiteral("“%1”").arg(folderName)));
    box.setInformativeText(QStringLiteral("Only the red wax marks are removed. Photos, edits and files on disk are not affected."));
    QPushButton* cancelBtn = box.addButton(QStringLiteral("Cancel"), QMessageBox::RejectRole);
    QPushButton* clearBtn = box.addButton(QStringLiteral("Clear Picks"), QMessageBox::AcceptRole);
    box.setDefaultButton(cancelBtn);
    box.exec();
    if (box.clickedButton() != clearBtn)
        return;
    const int removed = m_picksStore.clearPaths(m_files);
    m_picksStore.save();
    updatePicksUi();
    showToast(QStringLiteral("Cleared %1 pick%2").arg(removed).arg(removed == 1 ? QString() : QStringLiteral("s")), 2400);
}

void MainWindow::setTableColumns(int columns)
{
    if (!m_contactSheet)
        return;
    m_contactSheet->setColumns(columns);
    const int actual = m_contactSheet->columns();
    for (auto it = m_densityButtons.constBegin(); it != m_densityButtons.constEnd(); ++it)
        it.value()->setChecked(it.key() == actual);
    QSettings().setValue(QStringLiteral("tableColumns"), actual);
}

void MainWindow::setTableFilter(ContactSheetWidget::FilterMode mode)
{
    if (!m_contactSheet)
        return;
    m_contactSheet->setFilterMode(mode);
    if (m_filterAllBtn)
        m_filterAllBtn->setChecked(mode == ContactSheetWidget::FilterMode::All);
    if (m_filterPicksBtn)
        m_filterPicksBtn->setChecked(mode == ContactSheetWidget::FilterMode::Picks);
    QSettings().setValue(QStringLiteral("tableFilter"), mode == ContactSheetWidget::FilterMode::Picks ? 1 : 0);
    updateTableHeader();
    updateTableSideInfo();
}

void MainWindow::setTableSheetMode(ContactSheetWidget::SheetMode mode)
{
    if (!m_contactSheet)
        return;
    m_contactSheet->setSheetMode(mode);
    if (m_sheetColorBtn)
        m_sheetColorBtn->setChecked(mode == ContactSheetWidget::SheetMode::Color);
    if (m_sheetBwBtn)
        m_sheetBwBtn->setChecked(mode == ContactSheetWidget::SheetMode::BlackWhite);
    QSettings().setValue(QStringLiteral("tableSheetBw"), mode == ContactSheetWidget::SheetMode::BlackWhite);
}

void MainWindow::showContactSheetMenu(int row, const QPoint& globalPos)
{
    if (row < 0 || row >= m_files.size())
        return;
    m_contactSheet->setCurrentRow(row, false);
    const QString key = QFileInfo(m_files.at(row)).absoluteFilePath();
    const bool picked = m_picksStore.isPicked(key);

    QMenu menu(this);
    menu.setObjectName(QStringLiteral("photoMenu"));
    menu.ensurePolished();
    QAction* openAct = menu.addAction(QStringLiteral("Open in Develop"));
    QAction* pickAct = menu.addAction(picked ? QStringLiteral("Unpick Frame (P)") : QStringLiteral("Pick Frame (P)"));
    menu.addSeparator();
    QAction* copyAct = menu.addAction(QStringLiteral("Copy Settings"));
    copyAct->setShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+C")));
    copyAct->setToolTip(QStringLiteral("Copy tone, clarity, colour, BW, lens, sharpness and preset settings — keep each photo's own crop and rotation (Ctrl+Shift+C)"));
    QAction* copyNoCropAct = menu.addAction(QStringLiteral("Copy Settings (With Crop & Rotate)"));
    copyNoCropAct->setToolTip(QStringLiteral("Also copy crop, rotate and straighten geometry"));
    QAction* pasteAct = menu.addAction(QStringLiteral("Paste Settings"));
    pasteAct->setShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+V")));
    pasteAct->setEnabled(m_hasClipboard || m_hasNoCropClipboard);
    pasteAct->setToolTip(QStringLiteral("Paste tone, colour, BW, lens, sharpness and preset settings (Ctrl+Shift+V)"));
    QAction* pasteNoCropAct = menu.addAction(QStringLiteral("Paste Settings (No Crop)"));
    pasteNoCropAct->setEnabled(m_hasNoCropClipboard || m_hasClipboard);
    pasteNoCropAct->setToolTip(QStringLiteral("Paste settings while always keeping this photo's crop and rotation"));
    QAction* saveAct = menu.addAction(QStringLiteral("Save Copy"));
    saveAct->setEnabled(!m_exporting && !m_cropMode);
    menu.addSeparator();
    QAction* removeAct = menu.addAction(QStringLiteral("Remove Photo (keep source)"));
    removeAct->setEnabled(!m_exporting);
    QAction* deleteAct = menu.addAction(QStringLiteral("Delete Photo + Source File…"));
    deleteAct->setEnabled(!m_exporting);

    QAction* chosen = menu.exec(globalPos);
    if (!chosen)
        return;
    if (chosen == openAct)
        openInDevelop(row);
    else if (chosen == pickAct)
        togglePickForPath(key);
    else if (chosen == copyAct)
        copySettingsFromRow(row, false);
    else if (chosen == copyNoCropAct)
        copySettingsFromRow(row, true);
    else if (chosen == pasteAct)
        pasteSettingsToRows({row}, false);
    else if (chosen == pasteNoCropAct)
        pasteSettingsToRows({row}, true);
    else if (chosen == saveAct)
        saveSelectedCopies({row});
    else if (chosen == removeAct)
        removePhotos({row}, false);
    else if (chosen == deleteAct)
        removePhotos({row}, true);
}

void MainWindow::connectSignals()
{
    connect(m_undoTimer, &QTimer::timeout, this, &MainWindow::commitPendingUndo);
    connect(m_gridTimer, &QTimer::timeout, this, [this]() {
        if (m_canvas && !m_straightenDragging && !m_cropMode)
            m_canvas->setGridVisible(false);
    });
    connect(m_toastTimer, &QTimer::timeout, this, [this]() {
        if (m_toastLabel) {
            m_toastLabel->clear();
            m_toastLabel->hide();
        }
        if (m_tableToastLabel)
            m_tableToastLabel->clear();
    });
    connect(m_thumbTimer, &QTimer::timeout, this, &MainWindow::updateActiveThumbnailNow);
    connect(m_renderTimer, &QTimer::timeout, this, [this]() { flushPendingRender(); });
    connect(m_idleTrimTimer, &QTimer::timeout, this, &MainWindow::onIdleTrim);
    connect(m_detailDebounceTimer, &QTimer::timeout, this, &MainWindow::onDetailDebounceTimeout);

    connect(m_exportWatcher, &QFutureWatcher<cf::SaveResult>::finished, this, &MainWindow::onExportFinished);

    // info bar (header controls always exist)
    connect(m_fitBtn, &QPushButton::clicked, this, [this]() {
        if (!m_cropMode && m_canvas)
            m_canvas->setFitMode();
    });
    connect(m_actualBtn, &QPushButton::clicked, this, [this]() {
        if (!m_cropMode && m_canvas)
            m_canvas->setActualSize();
    });
    connect(m_minBtn, &QAbstractButton::clicked, this, [this]() { showMinimized(); });
    connect(m_maxBtn, &QAbstractButton::clicked, this, &MainWindow::toggleMaximized);
    connect(m_closeBtn, &QAbstractButton::clicked, this, [this]() { close(); });
}

void MainWindow::connectDevelopSignals()
{
    connect(m_canvas, &ImageCanvas::zoomChanged, this, &MainWindow::updateZoomLabel);
    connect(m_canvas, &ImageCanvas::viewChanged, this, &MainWindow::onCanvasViewChanged);
    connect(m_canvas, &ImageCanvas::colorPicked, this, &MainWindow::onColorPicked);
    connect(m_canvas, &ImageCanvas::levelLinePicked, this, &MainWindow::onLevelPicked);
    connect(m_canvas, &ImageCanvas::cropCommittedByDoubleClick, this, [this]() {
        if (m_cropMode)
            exitCropMode(true);
    });
    connect(m_canvas, &ImageCanvas::swipeNavigate, this, [this](int direction) {
        if (m_mode == AppMode::Develop && !m_cropMode && !compareActive())
            navigateFrame(direction);
    });
    connect(m_canvas, &ImageCanvas::beforeAfterHoldChanged, this, [this](bool held) {
        if (m_mode == AppMode::Develop && m_frame.ok)
            setCompareHeld(held);
    });
    connect(m_canvas, &ImageCanvas::touchInteractionSettled, this, [this]() {
        if (m_mode == AppMode::Develop && m_canvas && !m_canvas->isTouchTransforming())
            ensureFullResForCurrentView();
    });

    connect(m_filmstrip, &FilmstripWidget::rowActivated, this, [this](int row) {
        if (row >= 0 && row < m_files.size() && row != m_currentIndex)
            showFrame(row);
    });
    connect(m_filmstrip, &FilmstripWidget::contextMenuRequested, this, &MainWindow::showPhotoContextMenu);

    // levels / WB
    connect(m_autoLevelsBtn, &QPushButton::clicked, this, &MainWindow::autoLevels);
    connect(m_autoWbBtn, &QPushButton::clicked, this, &MainWindow::autoWhiteBalance);
    connect(m_pickBlackBtn, &QPushButton::clicked, this, [this]() { togglePick(ImageCanvas::PickMode::BlackPoint); });
    connect(m_pickWhiteBtn, &QPushButton::clicked, this, [this]() { togglePick(ImageCanvas::PickMode::WhitePoint); });
    connect(m_pickWbBtn, &QPushButton::clicked, this, [this]() { togglePick(ImageCanvas::PickMode::WhiteBalance); });

    // crop
    connect(m_cropBtn, &QPushButton::clicked, this, &MainWindow::onCropButtonClicked);
    connect(m_cropApplyBtn, &QPushButton::clicked, this, [this]() { exitCropMode(true); });
    connect(m_cropCancelBtn, &QPushButton::clicked, this, [this]() { exitCropMode(false); });
    connect(m_cropResetBtn, &QPushButton::clicked, this, &MainWindow::onCropResetClicked);
    connect(m_cropRatioCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &MainWindow::onCropRatioChanged);

    // rotate / level
    connect(m_rotLeftBtn, &QPushButton::clicked, this, [this]() { rotateQuarter(-1); });
    connect(m_rotRightBtn, &QPushButton::clicked, this, [this]() { rotateQuarter(+1); });
    connect(m_levelBtn, &QPushButton::clicked, this, [this]() { togglePick(ImageCanvas::PickMode::Level); });

    // BW
    connect(m_bwToggleBtn, &QAbstractButton::clicked, this, &MainWindow::onBwToggled);
    connect(m_bwResetBtn, &QPushButton::clicked, this, &MainWindow::resetDaidoPreset);
    connect(m_filterCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int idx) {
        if (m_syncingUi || !m_frame.ok)
            return;
        if (m_params.bwFilter == idx)
            return;
        pushDiscreteUndo();
        m_params.bwFilter = idx;
        m_lastCommittedParams = m_params;
        m_lastCommittedRatio = currentRatioIndex();
        rebuildImage(false);
        updateActionStates();
    });

    // save footer
    connect(m_qualitySpin, QOverload<int>::of(&QSpinBox::valueChanged), this, [this](int) { saveQualitySetting(); });
    connect(m_saveCopyBtn, &QPushButton::clicked, this, &MainWindow::saveCopy);
    connect(m_exportAsBtn, &QPushButton::clicked, this, &MainWindow::exportAs);
    connect(m_overwriteBtn, &QPushButton::clicked, this, &MainWindow::requestOverwrite);
    connect(m_resetAllBtn, &QPushButton::clicked, this, &MainWindow::resetAll);
}

// ===========================================================================
// Folder scanning and frame selection
// ===========================================================================

void MainWindow::openStartup(const QString& pathArg)
{
    m_startInDevelop = false;
    // Build only the page the launch mode actually needs; the other page is
    // created lazily on the first tab switch.
    const QString trimmedArg = pathArg.trimmed();
    bool startWithFile = false;
    if (!trimmedArg.isEmpty()) {
        const QFileInfo argInfo(trimmedArg);
        if (argInfo.exists() && argInfo.isFile()) {
            const QString suffix = argInfo.suffix().toLower();
            startWithFile = cf::ImageIO::supportedSuffixes().contains(suffix);
        }
    }
    if (startWithFile) {
        ensureDevelopPage();
        // Show the darkroom page immediately while the folder scan runs.
        applyMode(AppMode::Develop);
    } else {
        ensureTablePage();
    }

    QSettings s;
    const QString last = s.value(QStringLiteral("lastFolder")).toString();
    if (!trimmedArg.isEmpty()) {
        openPath(trimmedArg);
        return;
    }
    if (!last.isEmpty() && QFileInfo(last).isDir()) {
        openFolder(last);
        return;
    }
    const QString pics = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
    if (!pics.isEmpty() && QFileInfo(pics).isDir()) {
        openFolder(pics);
        return;
    }
    openFolder(QDir::homePath());
}

void MainWindow::openPath(const QString& path)
{
    const QFileInfo fi(path);
    if (fi.exists() && fi.isDir()) {
        m_startInDevelop = false;
        openFolder(fi.absoluteFilePath());
        return;
    }
    if (fi.exists() && fi.isFile()) {
        const QString suffix = fi.suffix().toLower();
        if (cf::ImageIO::supportedSuffixes().contains(suffix)) {
            m_startInDevelop = true;
            openFolder(fi.absolutePath(), fi.absoluteFilePath());
            return;
        }
    }
    m_startInDevelop = false;
    QSettings s;
    const QString last = s.value(QStringLiteral("lastFolder")).toString();
    if (!last.isEmpty() && QFileInfo(last).isDir()) {
        openFolder(last);
    } else {
        const QString pics = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
        openFolder(!pics.isEmpty() && QFileInfo(pics).isDir() ? pics : QDir::homePath());
    }
    if (!path.isEmpty())
        showToast(QStringLiteral("Path not found: %1").arg(fi.fileName()), 5000);
}

void MainWindow::openFolder(const QString& folder, const QString& selectFile)
{
    const QFileInfo fi(folder);
    if (!fi.exists() || !fi.isDir()) {
        showToast(QStringLiteral("Folder not found: %1").arg(folder), 4500);
        return;
    }
    if (m_contactSheet)
        m_contactSheet->stopPreview();
    const QString absFolder = QDir(fi.absoluteFilePath()).absolutePath();

    // Keep unsaved edits of the outgoing photo and its filmstrip preview.
    m_thumbTimer->stop();
    if (m_frame.ok) {
        flushPendingRender();
        updateActiveThumbnailNow();
        saveCurrentSession();
    }
    if (m_renderTimer)
        m_renderTimer->stop();
    m_renderPending = false;
    m_pendingGeometryDirty = false;
    releaseActiveFullRes(true);

    m_compareHeld = false;
    m_compareToggled = false;
    m_cropMode = false;
    m_pickMode = ImageCanvas::PickMode::None;
    m_straightenDragging = false;
    clearActiveParamSlider();
    m_undoTimer->stop();
    m_gridTimer->stop();
    m_undoStack.clear();
    m_undoRatioStack.clear();
    m_lastCommittedRatio = 0;
    if (m_canvas) {
        m_canvas->setPickMode(ImageCanvas::PickMode::None);
        m_canvas->setGridVisible(false);
        m_canvas->setCropMode(false);
    }
    if (m_beforeBadge)
        m_beforeBadge->hide();
    if (m_pickBlackBtn)
        m_pickBlackBtn->setChecked(false);
    if (m_pickWhiteBtn)
        m_pickWhiteBtn->setChecked(false);
    if (m_pickWbBtn)
        m_pickWbBtn->setChecked(false);

    ++m_loadSerial; // invalidate any pending frame load
    m_loadingFrame = false;
    // Drop the previous folder's decoded proxies and pending preloads.
    m_preloadsAllowed.store(false, std::memory_order_relaxed);
    m_preloadEpoch.fetch_add(1, std::memory_order_relaxed);
    m_frameCache.clear();
    {
        QMutexLocker lock(&m_inflightMutex);
        m_inflightPreloads.clear();
    }
    m_currentFolder = absFolder;
    m_pendingSelectFile = selectFile.isEmpty() ? QString() : QFileInfo(selectFile).absoluteFilePath();
    QSettings().setValue(QStringLiteral("lastFolder"), absFolder);
    selectFolderInTree(absFolder);

    m_files.clear();
    m_currentIndex = -1;
    m_frame = cf::LoadedFrame{};
    m_geometryFull = QImage();
    m_geometryRaw = QImage();
    m_preview = QImage();
    m_hasPreview = false;
    m_params = cf::EditParams{};
    m_lastCommittedParams = m_params;
    m_lastCommittedRatio = 0;
    applyParamsToUi(m_params);
    m_tableEditedPaths.clear();
    if (m_filmstrip)
        m_filmstrip->setFiles({}, -1);
    if (m_contactSheet)
        m_contactSheet->setItems({}, -1);
    if (m_histogram)
        m_histogram->clear();
    updateClipLabel(cf::HistogramData{});
    const QString folderName = QFileInfo(absFolder).fileName().isEmpty() ? absFolder : QFileInfo(absFolder).fileName();
    m_infoTitle->setText(folderName);
    m_infoDetails->setMessage(QStringLiteral("Reading folder…"));
    if (m_tablePathLabel) {
        m_tablePathLabel->setText(prettyPath(absFolder));
        m_tablePathLabel->setToolTip(absFolder);
    }
    if (m_tableCountsLabel)
        m_tableCountsLabel->setText(QStringLiteral("Reading folder…"));
    if (m_tableSideFolderLabel) {
        m_tableSideFolderLabel->setText(folderName);
        m_tableSideFolderLabel->setToolTip(absFolder);
    }
    if (m_tableSideCountsLabel)
        m_tableSideCountsLabel->setText(QStringLiteral("Reading folder…"));
    if (m_clearPicksBtn)
        m_clearPicksBtn->setEnabled(false);
    if (m_pickBadge)
        m_pickBadge->hide();
    m_placeholderText = QStringLiteral("Reading folder…");
    if (m_canvas) {
        m_canvas->setImage(QImage());
        m_canvas->setPlaceholderText(m_placeholderText);
        m_canvas->resetView();
    }
    setWindowTitle(QStringLiteral("Cutting Floor"));
    updateActionStates();
    trimMemory();
    noteActivity();

    // Abort any previous folder scan still running in the background.
    if (m_folderScanCancel)
        m_folderScanCancel->cancel();
    auto cancel = std::make_shared<cf::FolderScanCancel>();
    m_folderScanCancel = cancel;

    const int gen = ++m_folderGeneration;
    auto* watcher = new QFutureWatcher<FolderScanResult>(this);
    connect(watcher, &QFutureWatcher<FolderScanResult>::finished, this, [this, watcher]() {
        const FolderScanResult res = watcher->result();
        watcher->deleteLater();
        handleFolderScanResult(res);
    });
    watcher->setFuture(QtConcurrent::run(m_ioPool, [absFolder, gen, cancel]() -> FolderScanResult {
        const cf::FolderScanResult scan = cf::scanImageFolder(absFolder, *cancel);
        FolderScanResult res;
        res.generation = gen;
        res.folder = scan.folder.isEmpty() ? absFolder : scan.folder;
        res.files = scan.files;
        res.error = scan.error;
        return res;
    }));
}

void MainWindow::handleFolderScanResult(const FolderScanResult& res)
{
    if (res.generation != m_folderGeneration)
        return;
    if (!res.error.isEmpty()) {
        m_files.clear();
        m_currentIndex = -1;
        m_tableEditedPaths.clear();
        m_startInDevelop = false;
        if (m_filmstrip)
            m_filmstrip->setFiles({}, -1);
        if (m_contactSheet)
            m_contactSheet->setItems({}, -1);
        clearFrame(QStringLiteral("Could not read folder\n%1").arg(res.error));
        updatePicksUi();
        updateTableHeader();
        updateTableSideInfo();
        showToast(res.error, 5000);
        trimMemory();
        noteActivity();
        return;
    }

    m_files = cf::sortImageFiles(res.files);
    m_currentIndex = -1;

    int target = -1;
    if (!m_pendingSelectFile.isEmpty()) {
        const QFileInfo want(m_pendingSelectFile);
        for (int i = 0; i < m_files.size(); ++i) {
            const QFileInfo fi(m_files[i]);
            if (fi.absoluteFilePath() == want.absoluteFilePath()
                || (fi.fileName() == want.fileName() && fi.absolutePath() == want.absolutePath())) {
                target = i;
                break;
            }
        }
    }
    m_pendingSelectFile.clear();
    if (target < 0 && !m_files.isEmpty())
        target = 0;

    if (m_savedStore.removeMissingInFolder(res.folder))
        scheduleSavedStoreSave();
    recomputeTableEditedPaths();
    if (m_contactSheet) {
        m_contactSheet->setPicks(m_picksStore.picks());
        m_contactSheet->setItems(buildContactSheetItems(), target);
    }
    if (m_filmstrip)
        m_filmstrip->setFiles(m_files, target);
    refreshFilmstripPicks();
    refreshSavedUi();

    if (m_files.isEmpty()) {
        m_currentIndex = -1;
        m_startInDevelop = false;
        clearFrame(QStringLiteral("No photos in this folder\nSupports JPEG, PNG, WebP, BMP and DNG"));
        updatePicksUi();
        updateTableHeader();
        updateTableSideInfo();
        trimMemory();
        noteActivity();
        return;
    }

    if (m_startInDevelop) {
        // Launched with a file argument: go straight to the darkroom.
        m_startInDevelop = false;
        ensureDevelopPage();
        applyMode(AppMode::Develop);
    } else if (m_mode != AppMode::Table) {
        applyMode(AppMode::Table);
    }
    showFrame(target);
    if (m_mode == AppMode::Table && m_contactSheet) {
        m_contactSheet->setCurrentRow(target, true);
        m_contactSheet->setFocus(Qt::OtherFocusReason);
    }
    updatePicksUi();
    updateTableHeader();
    updateTableSideInfo();
    if (m_mode == AppMode::Table)
        trimMemory();
    noteActivity();
}

void MainWindow::selectFolderInTree(const QString& folder)
{
    m_pendingTreeSelect = folder;
    if (!m_fsModel || !m_folderTree)
        return;
    const QModelIndex idx = m_fsModel->index(folder);
    if (!idx.isValid())
        return;
    QModelIndex parent = idx.parent();
    while (parent.isValid()) {
        m_folderTree->expand(parent);
        parent = parent.parent();
    }
    m_folderTree->setCurrentIndex(idx);
    m_folderTree->scrollTo(idx, QAbstractItemView::PositionAtCenter);
    m_pendingTreeSelect.clear();
}

void MainWindow::clearFrame(const QString& placeholder)
{
    releaseActiveFullRes(true);
    ++m_loadSerial;
    m_loadingFrame = false;
    m_frame = cf::LoadedFrame{};
    m_geometryFull = QImage();
    m_geometryRaw = QImage();
    m_preview = QImage();
    m_hasPreview = false;
    m_params = cf::EditParams{};
    m_lastCommittedParams = m_params;
    m_cropMode = false;
    m_pickMode = ImageCanvas::PickMode::None;
    m_compareHeld = false;
    m_compareToggled = false;
    m_straightenDragging = false;
    clearActiveParamSlider();
    m_undoTimer->stop();
    m_gridTimer->stop();
    m_thumbTimer->stop();
    if (m_renderTimer)
        m_renderTimer->stop();
    m_renderPending = false;
    m_pendingGeometryDirty = false;
    m_undoStack.clear();
    m_undoRatioStack.clear();
    applyParamsToUi(cf::EditParams{});

    m_placeholderText = placeholder;
    if (m_canvas) {
        m_canvas->setPickMode(ImageCanvas::PickMode::None);
        m_canvas->setGridVisible(false);
        m_canvas->setCropMode(false);
        m_canvas->setImage(QImage());
        m_canvas->setPlaceholderText(placeholder);
        m_canvas->resetView();
    }
    if (m_beforeBadge)
        m_beforeBadge->hide();
    if (m_pickBadge)
        m_pickBadge->hide();
    if (m_histogram)
        m_histogram->clear();
    updateClipLabel(cf::HistogramData{});
    m_infoTitle->setText(m_currentFolder.isEmpty() ? QStringLiteral("Cutting Floor") : QFileInfo(m_currentFolder).fileName());
    m_infoDetails->setMessage(QStringLiteral("No photo"));
    setWindowTitle(QStringLiteral("Cutting Floor"));
    updateActionStates();
}

void MainWindow::showFrame(int index, bool forceReload)
{
    if (index < 0 || index >= m_files.size()) {
        clearFrame(QStringLiteral("No photos in this folder"));
        return;
    }
    // Switching photos always drops any lazy full-res buffers first.
    releaseActiveFullRes(true);
    if (m_cropMode)
        exitCropMode(false);

    const bool tableOnly = (m_mode == AppMode::Table);

    // Remember the outgoing photo: commit pending slider changes, refresh its
    // filmstrip preview and snapshot the full edit session (params + undo).
    m_thumbTimer->stop();
    if (m_frame.ok) {
        flushPendingRender();
        updateActiveThumbnailNow();
        saveCurrentSession();
    }
    if (m_renderTimer)
        m_renderTimer->stop();
    m_renderPending = false;
    m_pendingGeometryDirty = false;

    // Discard transient UI state from the previous frame (crop mode, pickers,
    // compare view). Edit parameters and undo history are restored below.
    m_undoTimer->stop();
    m_gridTimer->stop();
    m_cropMode = false;
    m_pickMode = ImageCanvas::PickMode::None;
    m_straightenDragging = false;
    m_compareHeld = false;
    m_compareToggled = false;
    if (m_beforeBadge)
        m_beforeBadge->hide();
    if (m_canvas) {
        m_canvas->setPickMode(ImageCanvas::PickMode::None);
        m_canvas->setGridVisible(false);
        m_canvas->setCropMode(false);
    }
    if (m_pickBlackBtn)
        m_pickBlackBtn->setChecked(false);
    if (m_pickWhiteBtn)
        m_pickWhiteBtn->setChecked(false);
    if (m_pickWbBtn)
        m_pickWbBtn->setChecked(false);

    m_currentIndex = index;
    clearActiveParamSlider();
    const QString path = m_files.at(index);
    restoreSession(path);
    if (m_filmstrip)
        m_filmstrip->setCurrentRow(index, true);
    if (m_contactSheet)
        m_contactSheet->setCurrentRow(index, m_mode == AppMode::Table);
    const QFileInfo fi(path);
    if (m_pickBadge)
        m_pickBadge->setVisible(m_picksStore.isPicked(fi.absoluteFilePath()));
    m_infoTitle->setText(fi.fileName());
    m_infoTitle->setToolTip(fi.absoluteFilePath());
    setWindowTitle(QStringLiteral("%1 — Cutting Floor").arg(fi.fileName()));

    if (tableOnly) {
        // TABLE only needs the active row/label: leave the proxy undecoded so
        // startup and folder browsing stay light. The frame is loaded on demand
        // when the user actually switches to DEVELOP; Quick Look uses the
        // contact sheet's own preview cache.
        m_infoDetails->setMessage(QStringLiteral("No photo"));
        m_placeholderText = QStringLiteral("Press D or Return in TABLE to develop");
        if (m_canvas) {
            m_canvas->setImage(QImage());
            m_canvas->setPlaceholderText(m_placeholderText);
            m_canvas->resetView();
        }
        noteActivity();
        return;
    }

    m_infoDetails->setMessage(QStringLiteral("Loading…"));

    const int serial = ++m_loadSerial;
    m_loadingFrame = true;

    cf::LoadedFrame cached;
    if (!forceReload && m_frameCache.get(path, cached)) {
        // Cache hit: instant frame switch.
        m_loadingFrame = false;
        applyLoadedFrame(cached, serial);
        return;
    }

    // Show a neutral placeholder until the worker finishes (usually a few ms on cache misses).
    m_frame = cf::LoadedFrame{};
    m_geometryFull = QImage();
    m_geometryRaw = QImage();
    m_preview = QImage();
    m_hasPreview = false;
    m_placeholderText = QStringLiteral("Loading photo…");
    if (m_canvas) {
        m_canvas->setImage(QImage());
        m_canvas->setPlaceholderText(m_placeholderText);
        m_canvas->resetView();
    }
    if (m_histogram)
        m_histogram->clear();
    updateClipLabel(cf::HistogramData{});
    updateActionStates();
    noteActivity();

    startFrameLoad(path, serial);
}

void MainWindow::startFrameLoad(const QString& path, int serial)
{
    auto* watcher = new QFutureWatcher<FrameLoadResult>(this);
    connect(watcher, &QFutureWatcher<FrameLoadResult>::finished, this, [this, watcher]() {
        const FrameLoadResult res = watcher->result();
        watcher->deleteLater();
        if (res.serial != m_loadSerial)
            return;
        m_loadingFrame = false;
        applyLoadedFrame(res.frame, res.serial);
    });
    watcher->setFuture(QtConcurrent::run(m_ioPool, [this, path, serial]() -> FrameLoadResult {
        FrameLoadResult res;
        res.serial = serial;
        cf::LoadedFrame cached;
        if (m_frameCache.get(path, cached)) {
            res.frame = cached;
            return res;
        }
        cf::LoadedFrame f = cf::ImageIO::loadProxy(path);
        res.frame = std::move(f);
        return res;
    }));
}

void MainWindow::applyLoadedFrame(const cf::LoadedFrame& frame, int serial)
{
    if (serial != m_loadSerial || m_mode != AppMode::Develop)
        return;
    if (!frame.ok) {
        m_frame = cf::LoadedFrame{};
        if (m_currentIndex >= 0 && m_currentIndex < m_files.size())
            setWindowTitle(QStringLiteral("%1 — Cutting Floor").arg(QFileInfo(m_files.at(m_currentIndex)).fileName()));
        m_infoDetails->setMessage(QStringLiteral("Could not open photo"));
        m_placeholderText = QStringLiteral("Could not open photo\n%1").arg(frame.error);
        if (m_canvas) {
            m_canvas->setImage(QImage());
            m_canvas->setPlaceholderText(m_placeholderText);
            m_canvas->resetView();
        }
        if (m_histogram)
            m_histogram->clear();
        updateClipLabel(cf::HistogramData{});
        updateActionStates();
        showToast(QStringLiteral("Could not open %1: %2").arg(QFileInfo(m_files.value(m_currentIndex)).fileName(), frame.error), 6000);
        noteActivity();
        return;
    }

    // Cache only frames that are still current (a stale worker result must not
    // repopulate the cache after leaving DEVELOP or switching folders).
    releaseActiveFullRes(true);
    m_frameCache.put(frame.path, frame);
    m_frame = frame;
    m_geometryFull = QImage();
    m_geometryRaw = QImage();
    m_preview = QImage();
    m_hasPreview = false;
    updateTitle();
    if (m_pickBadge)
        m_pickBadge->setVisible(m_picksStore.isPicked(activePathKey()));

    // Frame load order is fixed: load params from the canonical store,
    // apply every control with blockers, update dirty dots/reset glyphs,
    // then render the preview/full-res ROI and histogram.
    restoreSession(frame.path);
    updateSectionIndicators();
    if (m_canvas)
        m_canvas->resetView();
    rebuildImage(true);
    if (m_canvas)
        m_canvas->resetView();
    updateInfoBar();
    updateActionStates();
    updatePreloadState();
    scheduleNeighborPreloads();
    noteActivity();
}

void MainWindow::scheduleNeighborPreloads()
{
    if (m_mode != AppMode::Develop || m_currentIndex < 0 || m_files.isEmpty() || m_preloadRadius <= 0)
        return;
    if (!m_preloadsAllowed.load(std::memory_order_relaxed))
        return;
    const quint64 epoch = m_preloadEpoch.fetch_add(1, std::memory_order_relaxed) + 1;
    for (int dist = 1; dist <= m_preloadRadius; ++dist) {
        for (int sign : {1, -1}) {
            const int idx = m_currentIndex + sign * dist;
            if (idx < 0 || idx >= m_files.size())
                continue;
            const QString path = QFileInfo(m_files.at(idx)).absoluteFilePath();
            if (m_frameCache.has(path))
                continue;
            {
                QMutexLocker lock(&m_inflightMutex);
                if (m_inflightPreloads.contains(path))
                    continue;
                m_inflightPreloads.insert(path);
            }
            (void)QtConcurrent::run(m_ioPool, [this, path, epoch]() {
                if (m_preloadsAllowed.load(std::memory_order_relaxed)
                    && m_preloadEpoch.load(std::memory_order_relaxed) == epoch) {
                    cf::LoadedFrame f = cf::ImageIO::loadProxy(path);
                    if (f.ok && m_preloadsAllowed.load(std::memory_order_relaxed)
                        && m_preloadEpoch.load(std::memory_order_relaxed) == epoch) {
                        m_frameCache.put(path, std::move(f));
                    }
                }
                bool drained = false;
                {
                    QMutexLocker lock(&m_inflightMutex);
                    m_inflightPreloads.remove(path);
                    drained = m_inflightPreloads.isEmpty();
                }
                if (drained) {
                    QMetaObject::invokeMethod(this, [this]() {
                        if (m_mode != AppMode::Develop || m_loadingFrame || m_exporting)
                            return;
                        bool empty = false;
                        {
                            QMutexLocker lock(&m_inflightMutex);
                            empty = m_inflightPreloads.isEmpty();
                        }
                        if (!empty)
                            return;
                        // Prefetch work has settled: return freed decode/eviction
                        // heap to the OS now and disarm the fallback idle trim so
                        // a truly idle app has zero timer wakeups.
                        trimMemory();
                        if (m_idleTrimTimer)
                            m_idleTrimTimer->stop();
                    }, Qt::QueuedConnection);
                }
            });
        }
    }
}

void MainWindow::releaseDevelopFrame()
{
    // Leaving DEVELOP for TABLE: session params/undo were saved to m_sessions
    // just before the switch, so drop the decoded proxy, derived geometry /
    // preview buffers, lazy full-res buffers and cached proxies now. Returning
    // to DEVELOP reloads the active frame from disk/cache and restores its session.
    releaseActiveFullRes(true);
    m_preloadsAllowed.store(false, std::memory_order_relaxed);
    m_preloadEpoch.fetch_add(1, std::memory_order_relaxed);
    if (m_renderTimer)
        m_renderTimer->stop();
    m_renderPending = false;
    m_pendingGeometryDirty = false;
    m_undoTimer->stop();
    m_thumbTimer->stop();
    m_gridTimer->stop();
    ++m_loadSerial;
    m_loadingFrame = false;

    m_frame = cf::LoadedFrame{};
    m_geometryFull = QImage();
    m_geometryRaw = QImage();
    m_preview = QImage();
    m_hasPreview = false;
    m_params = cf::EditParams{};
    m_lastCommittedParams = m_params;
    m_undoStack.clear();
    m_undoRatioStack.clear();
    m_lastCommittedRatio = 0;
    clearActiveParamSlider();
    m_cropMode = false;
    m_pickMode = ImageCanvas::PickMode::None;
    m_compareHeld = false;
    m_compareToggled = false;
    m_straightenDragging = false;
    m_placeholderText = m_currentFolder.isEmpty()
        ? QStringLiteral("Open a folder to begin")
        : QStringLiteral("Press D or Return in TABLE to develop");
    if (m_canvas) {
        m_canvas->setPickMode(ImageCanvas::PickMode::None);
        m_canvas->setCropMode(false);
        m_canvas->setGridVisible(false);
        m_canvas->setImage(QImage());
        m_canvas->setPlaceholderText(m_placeholderText);
        m_canvas->resetView();
    }
    if (m_beforeBadge)
        m_beforeBadge->hide();
    m_frameCache.clear();
    {
        QMutexLocker lock(&m_inflightMutex);
        m_inflightPreloads.clear();
    }
    if (m_mode == AppMode::Table)
        trimMemory();
}

void MainWindow::navigateFrame(int delta)
{
    if (m_files.isEmpty())
        return;
    int next = m_currentIndex + delta;
    next = std::clamp(next, 0, int(m_files.size()) - 1);
    if (next != m_currentIndex)
        showFrame(next);
}

// ===========================================================================
// Per-photo sessions, clipboard, live previews and photo context menu
// ===========================================================================

QString MainWindow::activePathKey() const
{
    if (!m_frame.ok)
        return QString();
    return QFileInfo(m_frame.path).absoluteFilePath();
}

QString MainWindow::sessionKeyForPath(const QString& path) const
{
    if (path.trimmed().isEmpty())
        return {};
    const QFileInfo fi(path);
    const QString canonical = fi.canonicalFilePath();
    if (!canonical.isEmpty())
        return canonical;
    return QDir::cleanPath(fi.absoluteFilePath());
}

void MainWindow::storeSessionForPath(const QString& path, const cf::EditParams& params,
                                     const cf::EditParams& lastCommitted,
                                     const QList<cf::EditParams>& undoStack,
                                     const QList<int>& undoRatioStack, int ratioIndex)
{
    if (path.trimmed().isEmpty())
        return;
    const QString abs = QFileInfo(path).absoluteFilePath();
    const QString key = sessionKeyForPath(abs);
    if (key.isEmpty())
        return;
    const int ratio = std::clamp(ratioIndex, 0, 6);
    const bool neutral = (params == cf::EditParams{});
    if (neutral && undoStack.isEmpty() && ratio <= 0) {
        m_sessions.remove(key);
        m_sessionEdits.remove(key);
    } else {
        EditSession s;
        s.params = params;
        s.lastCommitted = lastCommitted;
        s.undoStack = undoStack;
        s.undoRatioStack = undoRatioStack;
        s.ratioIndex = ratio;
        m_sessions.insert(key, s);
        if (neutral)
            m_sessionEdits.remove(key);
        else
            m_sessionEdits.insert(key, params);
    }
    updateEditedIndicatorForPath(abs);
}

void MainWindow::syncActiveEditState()
{
    if (!m_frame.ok)
        return;
    const QString abs = activePathKey();
    if (abs.isEmpty())
        return;
    storeSessionForPath(abs, m_params, m_lastCommittedParams, m_undoStack,
                        m_undoRatioStack, m_lastCommittedRatio);
}

void MainWindow::updateEditedIndicatorForPath(const QString& path)
{
    if (path.trimmed().isEmpty())
        return;
    const QString abs = QFileInfo(path).absoluteFilePath();
    const bool edited = isPathEditedForTable(abs);
    if (edited)
        m_tableEditedPaths.insert(abs);
    else
        m_tableEditedPaths.remove(abs);
    if (m_contactSheet)
        m_contactSheet->updateItemEdited(abs, edited);
    if (m_filmstrip)
        m_filmstrip->setEditedPath(abs, edited);
}

void MainWindow::saveCurrentSession()
{
    if (!m_frame.ok)
        return;
    commitPendingUndo();
    const QString abs = activePathKey();
    if (abs.isEmpty())
        return;
    storeSessionForPath(abs, m_params, m_lastCommittedParams, m_undoStack,
                        m_undoRatioStack, m_lastCommittedRatio);
}

bool MainWindow::restoreSession(const QString& path)
{
    const QString abs = QFileInfo(path).absoluteFilePath();
    const QString key = sessionKeyForPath(abs);
    cf::EditParams p;
    cf::EditParams last;
    QList<cf::EditParams> stack;
    QList<int> ratioStack;
    int ratio = 0;
    bool restored = false;
    const auto it = m_sessions.constFind(key);
    if (it != m_sessions.constEnd()) {
        p = it->params;
        last = it->lastCommitted;
        stack = it->undoStack;
        ratioStack = it->undoRatioStack;
        ratio = it->ratioIndex;
        restored = true;
    } else if (m_sessionEdits.contains(key)) {
        p = m_sessionEdits.value(key);
        last = p;
        restored = true;
    } else {
        p = cf::EditParams{};
        last = p;
    }
    while (ratioStack.size() < stack.size())
        ratioStack.prepend(-1);
    while (ratioStack.size() > stack.size())
        ratioStack.removeFirst();

    m_undoStack = stack;
    m_undoRatioStack = ratioStack;
    applyParamsToUi(p, ratio);
    // Restore the exact committed snapshot recorded in the store.
    m_lastCommittedParams = last;
    m_lastCommittedRatio = std::clamp(ratio, 0, 6);
    if (m_frame.ok && !activePathKey().isEmpty()) {
        const QString editKey = sessionKeyForPath(activePathKey());
        if (editKey == key)
            updateEditedIndicatorForPath(abs);
    }
    return restored;
}

void MainWindow::eraseSession(const QString& path)
{
    if (path.isEmpty())
        return;
    const QString abs = QFileInfo(path).absoluteFilePath();
    const QString key = sessionKeyForPath(abs);
    m_sessions.remove(key);
    m_sessionEdits.remove(key);
    ++m_thumbTokenCounter;
    m_thumbTokens.insert(abs, m_thumbTokenCounter);
    if (m_filmstrip)
        m_filmstrip->clearEditedThumbnail(abs);
    const bool edited = QFileInfo::exists(cf::ImageIO::editedCopyPath(abs));
    if (!edited)
        m_tableEditedPaths.remove(abs);
    if (m_contactSheet)
        m_contactSheet->updateItemEdited(abs, edited);
    if (m_filmstrip)
        m_filmstrip->setEditedPath(abs, edited);
}

cf::EditParams MainWindow::paramsForPath(const QString& path)
{
    const QString abs = QFileInfo(path).absoluteFilePath();
    const QString key = sessionKeyForPath(abs);
    if (m_frame.ok && !activePathKey().isEmpty() && sessionKeyForPath(activePathKey()) == key) {
        commitPendingUndo();
        syncActiveEditState();
    }
    // The canonical-path session store is the single source of truth for
    // render, histogram, Copy/Paste, Undo, Print and the DEVELOP widgets.
    if (m_sessionEdits.contains(key))
        return m_sessionEdits.value(key);
    const auto it = m_sessions.constFind(key);
    return it != m_sessions.constEnd() ? it->params : cf::EditParams{};
}

void MainWindow::scheduleActiveThumbnailUpdate()
{
    if (!m_frame.ok || !m_thumbTimer)
        return;
    m_thumbTimer->start();
}

void MainWindow::updateActiveThumbnailNow()
{
    if (m_thumbTimer)
        m_thumbTimer->stop();
    if (!m_frame.ok || m_preview.isNull() || !m_filmstrip)
        return;
    const QString key = activePathKey();
    if (key.isEmpty())
        return;
    ++m_thumbTokenCounter;
    m_thumbTokens.insert(key, m_thumbTokenCounter);
    if (m_params == cf::EditParams{}) {
        m_filmstrip->clearEditedThumbnail(key);
        return;
    }
    const QImage scaled = m_preview.scaled(280, 280, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    if (!scaled.isNull())
        m_filmstrip->setEditedThumbnail(key, scaled);
}

void MainWindow::refreshThumbnailForPath(const QString& path)
{
    const QString key = QFileInfo(path).absoluteFilePath();
    if (m_frame.ok && activePathKey() == key) {
        scheduleActiveThumbnailUpdate();
        return;
    }
    if (!m_filmstrip)
        return;
    const cf::EditParams p = paramsForPath(key);
    const quint64 token = ++m_thumbTokenCounter;
    m_thumbTokens.insert(key, token);
    if (p == cf::EditParams{}) {
        m_filmstrip->clearEditedThumbnail(key);
        return;
    }
    (void)QtConcurrent::run(m_ioPool, [this, key, p, token]() {
        QString err;
        const QImage base = cf::ImageIO::decodeScaled(key, 360, &err);
        QImage thumb;
        if (!base.isNull()) {
            const QImage geom = cf::ImagePipeline::applyGeometry(base, p, true);
            if (!geom.isNull()) {
                const QImage col = cf::ImagePipeline::applyColor(geom, p, 0.5);
                if (!col.isNull())
                    thumb = col.scaled(280, 280, Qt::KeepAspectRatio, Qt::SmoothTransformation);
            }
        }
        QMetaObject::invokeMethod(this, [this, key, token, thumb]() {
            if (m_thumbTokens.value(key) != token)
                return;
            if (m_frame.ok && activePathKey() == key) {
                scheduleActiveThumbnailUpdate();
                return;
            }
            if (thumb.isNull() || !m_filmstrip)
                return;
            if (paramsForPath(key) == cf::EditParams{})
                m_filmstrip->clearEditedThumbnail(key);
            else
                m_filmstrip->setEditedThumbnail(key, thumb);
        }, Qt::QueuedConnection);
    });
}

void MainWindow::copySettingsFromRow(int row, bool includeGeometry)
{
    if (row < 0 || row >= m_files.size()) {
        showToast(QStringLiteral("Nothing copied"), 1800);
        return;
    }
    const QString absKey = QFileInfo(m_files.at(row)).absoluteFilePath();
    const QString editKey = sessionKeyForPath(absKey);
    const cf::EditParams source = paramsForPath(absKey);
    cf::EditParams colorOnly = source;
    colorOnly.quarterTurns = 0;
    colorOnly.straighten = 0.0;
    colorOnly.crop = QRectF(0.0, 0.0, 1.0, 1.0);
    m_clipboardNoCropParams = colorOnly;
    m_hasNoCropClipboard = true;
    m_hasClipboard = true;
    m_clipboardHasGeometry = includeGeometry;
    if (includeGeometry) {
        m_clipboardParams = source;
        if (m_frame.ok && !activePathKey().isEmpty()
            && sessionKeyForPath(activePathKey()) == editKey) {
            m_clipboardRatioIndex = m_cropRatioCombo ? std::clamp(m_cropRatioCombo->currentIndex(), 0, 6) : 0;
        } else {
            const auto it = m_sessions.constFind(editKey);
            const int ratio = it != m_sessions.constEnd() ? it->ratioIndex : 0;
            m_clipboardRatioIndex = std::clamp(ratio, 0, 6);
        }
    } else {
        m_clipboardParams = colorOnly;
        m_clipboardRatioIndex = 0;
    }
    showToast(QStringLiteral("Copied settings"), 1700);
}

void MainWindow::pasteSettingsToSelected()
{
    if (m_filmstrip)
        pasteSettingsToRows(m_filmstrip->selectedRows(), false);
}

int MainWindow::currentSettingsRow() const
{
    if (m_files.isEmpty())
        return -1;
    if (m_mode == AppMode::Table && m_contactSheet) {
        const int r = m_contactSheet->currentRow();
        if (r >= 0 && r < m_files.size())
            return r;
    }
    if (m_currentIndex >= 0 && m_currentIndex < m_files.size())
        return m_currentIndex;
    if (m_contactSheet) {
        const int r = m_contactSheet->currentRow();
        if (r >= 0 && r < m_files.size())
            return r;
    }
    return -1;
}

void MainWindow::copyCurrentSettings()
{
    copySettingsFromRow(currentSettingsRow(), false);
}

void MainWindow::pasteSettingsToCurrent()
{
    pasteSettingsToRows({currentSettingsRow()}, false);
}

void MainWindow::pasteSettingsToRows(const QList<int>& rowsIn, bool noCrop)
{
    if (!m_hasClipboard && !m_hasNoCropClipboard) {
        showToast(QStringLiteral("Nothing copied"), 1800);
        return;
    }
    if (rowsIn.isEmpty()) {
        showToast(QStringLiteral("Nothing copied"), 1800);
        return;
    }
    QList<int> rows;
    for (int r : rowsIn) {
        if (r >= 0 && r < m_files.size() && !rows.contains(r))
            rows.append(r);
    }
    if (rows.isEmpty()) {
        showToast(QStringLiteral("Nothing copied"), 1800);
        return;
    }

    cf::EditParams source;
    if (noCrop) {
        if (m_hasNoCropClipboard) {
            source = m_clipboardNoCropParams;
        } else {
            source = m_clipboardParams;
            source.quarterTurns = 0;
            source.straighten = 0.0;
            source.crop = QRectF(0.0, 0.0, 1.0, 1.0);
        }
    } else {
        source = m_clipboardParams;
    }
    const bool applyGeometry = !noCrop && m_clipboardHasGeometry;
    const int pastedRatio = applyGeometry ? std::clamp(m_clipboardRatioIndex, 0, 6) : 0;
    const QString activeEditKey = (m_frame.ok && !activePathKey().isEmpty())
        ? sessionKeyForPath(activePathKey()) : QString();
    int applied = 0;

    for (int row : rows) {
        if (row < 0 || row >= m_files.size())
            continue;
        const QString absKey = QFileInfo(m_files.at(row)).absoluteFilePath();
        const QString editKey = sessionKeyForPath(absKey);
        if (m_frame.ok && !activeEditKey.isEmpty() && editKey == activeEditKey) {
            commitPendingUndo();
            if (m_cropMode)
                exitCropMode(false);
            const cf::EditParams target = applyGeometry
                ? source : colorSettingsWithGeometry(source, m_params);
            if (m_params == target) {
                ++applied;
                continue;
            }
            const int targetRatio = applyGeometry ? pastedRatio : currentRatioIndex();
            pushDiscreteUndo();
            m_pickMode = ImageCanvas::PickMode::None;
            if (m_canvas)
                m_canvas->setPickMode(ImageCanvas::PickMode::None);
            applyParamsToUi(target, targetRatio);
            // Write the pasted state straight into the canonical-path store
            // (params + undo snapshot + aspect ratio) before rendering.
            storeSessionForPath(absKey, m_params, m_lastCommittedParams, m_undoStack,
                                m_undoRatioStack, targetRatio);
            rebuildImage(applyGeometry);
            updateInfoBar();
            updateActionStates();
            updateActiveThumbnailNow();
            ++applied;
        } else {
            auto it = m_sessions.find(editKey);
            const cf::EditParams oldParams = m_sessionEdits.contains(editKey)
                ? m_sessionEdits.value(editKey)
                : (it != m_sessions.constEnd() ? it->params : cf::EditParams{});
            const cf::EditParams target = applyGeometry
                ? source : colorSettingsWithGeometry(source, oldParams);
            if (oldParams == target) {
                ++applied;
                continue;
            }
            if (it == m_sessions.constEnd())
                it = m_sessions.insert(editKey, EditSession{});
            EditSession& s = it.value();
            s.undoStack.append(oldParams);
            s.undoRatioStack.append(s.ratioIndex);
            while (s.undoStack.size() > kUndoLimit)
                s.undoStack.removeFirst();
            while (s.undoRatioStack.size() > kUndoLimit)
                s.undoRatioStack.removeFirst();
            while (s.undoRatioStack.size() < s.undoStack.size())
                s.undoRatioStack.prepend(-1);
            s.params = target;
            s.lastCommitted = target;
            if (applyGeometry)
                s.ratioIndex = pastedRatio;
            if (target == cf::EditParams{}) {
                m_sessionEdits.remove(editKey);
                if (s.undoStack.isEmpty() && s.ratioIndex <= 0)
                    m_sessions.erase(it);
            } else {
                m_sessionEdits.insert(editKey, target);
            }
            updateEditedIndicatorForPath(absKey);
            refreshThumbnailForPath(absKey);
            ++applied;
        }
    }
    if (applied == 0) {
        showToast(QStringLiteral("Nothing copied"), 1800);
        return;
    }
    updateActionStates();
    if (m_mode == AppMode::Table)
        recomputeTableEditedPaths();
    showToast(QStringLiteral("Pasted settings"), 1700);
}
void MainWindow::showPhotoContextMenu(int clickedRow, const QPoint& globalPos)
{
    if (!m_filmstrip || m_files.isEmpty())
        return;
    QList<int> targets = m_filmstrip->selectedRows();
    if (clickedRow < 0 || clickedRow >= m_files.size()) {
        if (targets.isEmpty())
            return;
        clickedRow = targets.first();
    }
    if (!targets.contains(clickedRow))
        targets = {clickedRow};
    execPhotoMenu(clickedRow, targets, globalPos, -1);
}

void MainWindow::showCurrentPhotoActions()
{
    if (!m_frame.ok || m_currentIndex < 0 || m_currentIndex >= m_files.size())
        return;
    // Collapse any multi-selection to the photo currently being edited.
    m_filmstrip->setCurrentRow(m_currentIndex, false);
    execPhotoMenu(m_currentIndex, {m_currentIndex}, QPoint(), m_currentIndex);
}

void MainWindow::execPhotoMenu(int clickedRow, const QList<int>& targetRowsIn, const QPoint& globalPos, int anchorAboveRow)
{
    QList<int> targets;
    for (int r : targetRowsIn) {
        if (r >= 0 && r < m_files.size() && !targets.contains(r))
            targets.append(r);
    }
    if (targets.isEmpty())
        return;
    const int n = targets.size();

    QMenu menu(this);
    menu.setObjectName(QStringLiteral("photoMenu"));
    menu.ensurePolished();
    QAction* copyAct = menu.addAction(QStringLiteral("Copy Settings"));
    copyAct->setShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+C")));
    copyAct->setEnabled(clickedRow >= 0 && clickedRow < m_files.size());
    copyAct->setToolTip(QStringLiteral("Copy tone, clarity, colour, BW, lens, sharpness and preset settings — keep each photo's own crop and rotation (Ctrl+Shift+C)"));
    QAction* copyNoCropAct = menu.addAction(QStringLiteral("Copy Settings (With Crop & Rotate)"));
    copyNoCropAct->setEnabled(clickedRow >= 0 && clickedRow < m_files.size());
    copyNoCropAct->setToolTip(QStringLiteral("Also copy crop, rotate and straighten geometry"));
    QAction* pasteAct = menu.addAction(QStringLiteral("Paste Settings"));
    pasteAct->setShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+V")));
    pasteAct->setEnabled(m_hasClipboard || m_hasNoCropClipboard);
    pasteAct->setToolTip(QStringLiteral("Paste tone, colour, BW, lens, sharpness and preset settings (Ctrl+Shift+V)"));
    QAction* pasteNoCropAct = menu.addAction(QStringLiteral("Paste Settings (No Crop)"));
    pasteNoCropAct->setEnabled(m_hasNoCropClipboard || m_hasClipboard);
    pasteNoCropAct->setToolTip(QStringLiteral("Paste settings while always keeping this photo's crop and rotation"));
    menu.addSeparator();
    QAction* saveAct = menu.addAction(n > 1 ? QStringLiteral("Save Copy (%1 photos)").arg(n) : QStringLiteral("Save Copy"));
    saveAct->setEnabled(!m_exporting && !m_cropMode);
    menu.addSeparator();
    QAction* removeAct = menu.addAction(n > 1 ? QStringLiteral("Remove %1 Photos (keep source)").arg(n)
                                              : QStringLiteral("Remove Photo (keep source)"));
    removeAct->setEnabled(!m_exporting);
    QAction* deleteAct = menu.addAction(n > 1 ? QStringLiteral("Delete %1 Photos + Source Files…").arg(n)
                                              : QStringLiteral("Delete Photo + Source File…"));
    deleteAct->setEnabled(!m_exporting);

    QPoint pos = globalPos;
    if (anchorAboveRow >= 0) {
        const QSize hint = menu.sizeHint();
        const QPoint top = m_filmstrip->thumbnailTopCenterGlobal(anchorAboveRow);
        pos = top - QPoint(hint.width() / 2, hint.height() + 8);
        QScreen* scr = QGuiApplication::screenAt(top);
        if (!scr)
            scr = QGuiApplication::primaryScreen();
        if (scr) {
            const QRect avail = scr->availableGeometry();
            pos.setX(std::clamp(pos.x(), avail.left() + 4, std::max(avail.left() + 4, avail.right() - hint.width() - 4)));
            pos.setY(std::clamp(pos.y(), avail.top() + 4, std::max(avail.top() + 4, avail.bottom() - hint.height() - 4)));
        }
    }
    QAction* chosen = menu.exec(pos);
    if (!chosen)
        return;
    if (chosen == copyAct)
        copySettingsFromRow(clickedRow, false);
    else if (chosen == copyNoCropAct)
        copySettingsFromRow(clickedRow, true);
    else if (chosen == pasteAct)
        pasteSettingsToRows(targets, false);
    else if (chosen == pasteNoCropAct)
        pasteSettingsToRows(targets, true);
    else if (chosen == saveAct)
        saveSelectedCopies(targets);
    else if (chosen == removeAct)
        removePhotos(targets, false);
    else if (chosen == deleteAct)
        removePhotos(targets, true);
}

void MainWindow::removePhotos(const QList<int>& rowsIn, bool deleteSourceFiles)
{
    if (rowsIn.isEmpty() || m_files.isEmpty())
        return;
    if (m_exporting) {
        showToast(QStringLiteral("Wait for the export to finish before deleting"), 2600);
        return;
    }
    QList<int> rows;
    for (int r : rowsIn) {
        if (r >= 0 && r < m_files.size() && !rows.contains(r))
            rows.append(r);
    }
    std::sort(rows.begin(), rows.end());
    if (rows.isEmpty())
        return;

    if (deleteSourceFiles) {
        const QString first = QFileInfo(m_files.at(rows.first())).fileName();
        const QString dialogTitle = rows.size() == 1
            ? QStringLiteral("Delete Photo + Source File")
            : QStringLiteral("Delete %1 Photos + Source Files").arg(rows.size());
        const QString text = rows.size() == 1
            ? QStringLiteral("Delete \"%1\" together with its source file?").arg(first)
            : QStringLiteral("Delete %1 photos together with their source files?").arg(rows.size());
        const QString info = rows.size() == 1
            ? QStringLiteral("The photo is removed from the contact sheet and filmstrip; its source file is moved to the desktop Trash. Press Enter to confirm or Esc to cancel.")
            : QStringLiteral("The photos are removed from the contact sheet and filmstrip; their source files are moved to the desktop Trash. Press Enter to confirm or Esc to cancel.");
        if (!DarkConfirmDialog::confirm(this, dialogTitle, text, info, QStringLiteral("Move to Trash")))
            return;
    }

    const QString activeKey = activePathKey();
    const int oldActiveIndex = m_currentIndex;
    QSet<int> removeSet;
    QStringList removedNames;
    QStringList removedPaths;
    QStringList failedNames;
    bool activeRemoved = false;
    bool picksChanged = false;
    bool savedChanged = false;
    for (int r : rows) {
        const QString path = QFileInfo(m_files.at(r)).absoluteFilePath();
        if (deleteSourceFiles) {
            const QString canonical = QFileInfo(path).canonicalFilePath().isEmpty()
                ? QDir::cleanPath(path) : QFileInfo(path).canonicalFilePath();
            // Capture metadata before the file leaves the folder and its
            // session/pick/saved records are erased.
            const cf::EditParams savedParams = paramsForPath(path);
            const bool wasPicked = m_picksStore.isPicked(path);
            const QString savedState = m_savedStore.stateFor(path);
            const bool wasSaved = !savedState.isEmpty();
            const QString editKey = sessionKeyForPath(path);
            int savedRatio = 0;
            QList<int> savedRatioStack;
            const auto sit = m_sessions.constFind(editKey);
            if (m_frame.ok && !activeKey.isEmpty()
                && sessionKeyForPath(activeKey) == editKey) {
                savedRatio = currentRatioIndex();
                savedRatioStack = m_undoRatioStack;
            } else if (sit != m_sessions.constEnd()) {
                savedRatio = sit->ratioIndex;
                savedRatioStack = sit->undoRatioStack;
            }

            QString trashed;
            if (!QFile::moveToTrash(path, &trashed)) {
                failedNames << QFileInfo(path).fileName();
                continue;
            }
            // Qt normally returns the actual trash file path. If a platform
            // leaves it empty (or it differs), locate the matching Freedesktop
            // .trashinfo entry by its Path= field.
            if (trashed.isEmpty() || !QFileInfo::exists(trashed)) {
                const TrashLookupResult found = lookupTrashEntryByOriginalPath(path, canonical);
                if (!found.trashPath.isEmpty())
                    trashed = found.trashPath;
            }
            const QString infoPath = findTrashInfoPath(trashed, path, canonical);

            DeletedPhotoEntry entry;
            entry.originalCanonicalPath = canonical;
            entry.trashPath = QDir::cleanPath(trashed);
            entry.trashInfoPath = infoPath;
            entry.originalRow = r;
            entry.savedEditParams = savedParams;
            entry.savedUndoRatioStack = savedRatioStack;
            entry.savedRatioIndex = savedRatio;
            entry.wasPicked = wasPicked;
            entry.wasSaved = wasSaved;
            entry.savedState = savedState;
            m_deletedPhotos.append(entry);
            while (m_deletedPhotos.size() > 10)
                m_deletedPhotos.removeFirst();

            if (m_savedStore.clearPath(path))
                savedChanged = true;
        }
        removeSet.insert(r);
        removedNames << QFileInfo(path).fileName();
        removedPaths << path;
        if (!activeKey.isEmpty() && path == activeKey)
            activeRemoved = true;
        if (m_picksStore.setPicked(path, false))
            picksChanged = true;
    }
    if (removeSet.isEmpty()) {
        showToast(QStringLiteral("Could not move to Trash: %1").arg(failedNames.join(QStringLiteral(", "))), 5500);
        return;
    }
    if (picksChanged)
        m_picksStore.save();
    if (savedChanged) {
        // Deletion changes the persistent saved/overwritten marker; write it
        // immediately so the JSON store is already consistent if restored.
        m_savedStoreDirty = true;
        flushSavedStore();
    }

    if (activeRemoved) {
        // The active file is going away: drop its transient state without saving a session.
        releaseActiveFullRes(true);
        if (m_thumbTimer)
            m_thumbTimer->stop();
        m_undoTimer->stop();
        m_gridTimer->stop();
        m_undoStack.clear();
        m_undoRatioStack.clear();
        m_cropMode = false;
        m_pickMode = ImageCanvas::PickMode::None;
        m_straightenDragging = false;
        m_compareHeld = false;
        m_compareToggled = false;
        clearActiveParamSlider();
        if (m_beforeBadge)
            m_beforeBadge->hide();
        if (m_renderTimer)
            m_renderTimer->stop();
        m_renderPending = false;
        m_pendingGeometryDirty = false;
        if (m_canvas) {
            m_canvas->setPickMode(ImageCanvas::PickMode::None);
            m_canvas->setCropMode(false);
            m_canvas->setGridVisible(false);
        }
        m_frame = cf::LoadedFrame{};
        m_geometryFull = QImage();
        m_geometryRaw = QImage();
        m_preview = QImage();
        m_hasPreview = false;
        m_loadingFrame = false;
        ++m_loadSerial;
        applyParamsToUi(cf::EditParams{}, 0);
    } else {
        m_thumbTimer->stop();
        if (m_frame.ok)
            flushPendingRender();
        updateActiveThumbnailNow();
        saveCurrentSession();
    }

    for (int r : removeSet) {
        const QString path = QFileInfo(m_files.at(r)).absoluteFilePath();
        eraseSession(path);
        m_frameCache.remove(path);
        m_thumbTokens.remove(path);
        QMutexLocker lock(&m_inflightMutex);
        m_inflightPreloads.remove(path);
    }
    if (m_contactSheet)
        m_contactSheet->forgetPaths(removedPaths);
    if (m_filmstrip)
        m_filmstrip->forgetPaths(removedPaths);

    QStringList newFiles;
    QList<int> keptOldIndices;
    for (int i = 0; i < m_files.size(); ++i) {
        if (!removeSet.contains(i)) {
            newFiles.append(m_files.at(i));
            keptOldIndices.append(i);
        }
    }

    int nextNew = -1;
    if (!activeRemoved && oldActiveIndex >= 0)
        nextNew = keptOldIndices.indexOf(oldActiveIndex);
    if (nextNew < 0) {
        int chosenOld = -1;
        for (int oldIdx : keptOldIndices) {
            if (oldIdx > oldActiveIndex) {
                chosenOld = oldIdx;
                break;
            }
        }
        if (chosenOld < 0) {
            for (int k = keptOldIndices.size() - 1; k >= 0; --k) {
                if (keptOldIndices.at(k) < oldActiveIndex) {
                    chosenOld = keptOldIndices.at(k);
                    break;
                }
            }
        }
        if (chosenOld < 0 && !keptOldIndices.isEmpty())
            chosenOld = keptOldIndices.first();
        if (chosenOld >= 0)
            nextNew = keptOldIndices.indexOf(chosenOld);
    }

    m_files = newFiles;
    m_currentIndex = -1;
    recomputeTableEditedPaths();
    if (m_filmstrip)
        m_filmstrip->setFiles(m_files, nextNew);
    if (m_contactSheet)
        m_contactSheet->setItems(buildContactSheetItems(), nextNew);
    if (m_files.isEmpty())
        clearFrame(QStringLiteral("No photos in this folder"));
    else
        showFrame(nextNew >= 0 ? nextNew : 0);
    updatePicksUi();
    refreshSavedUi();
    updateTableHeader();
    updateTableSideInfo();
    if (m_mode == AppMode::Table && m_contactSheet && !m_files.isEmpty())
        m_contactSheet->setFocus(Qt::OtherFocusReason);
    noteActivity();

    const int removedCount = removedNames.size();
    QString message;
    if (deleteSourceFiles) {
        message = removedCount == 1 ? QStringLiteral("Moved to Trash · Ctrl+Z to undo")
                                    : QStringLiteral("Moved %1 photos to Trash · Ctrl+Z to undo").arg(removedCount);
    } else {
        message = removedCount == 1 ? QStringLiteral("Removed \"%1\" from filmstrip (source file kept)").arg(removedNames.first())
                                    : QStringLiteral("Removed %1 photos from filmstrip (source files kept)").arg(removedCount);
    }
    if (!failedNames.isEmpty())
        message += QStringLiteral(" · failed: %1").arg(failedNames.join(QStringLiteral(", ")));
    showToast(message, failedNames.isEmpty() ? 3600 : 6000);
}

bool MainWindow::restoreLastDeletedPhoto()
{
    if (m_deletedPhotos.isEmpty()) {
        showToast(QStringLiteral("Nothing to restore"), 1800);
        return false;
    }
    DeletedPhotoEntry entry = m_deletedPhotos.takeLast();
    const QString target = entry.originalCanonicalPath;
    const QString fileName = QFileInfo(target).fileName();

    if (entry.trashPath.isEmpty() || !QFileInfo::exists(entry.trashPath)) {
        showToast(QStringLiteral("Cannot restore: file is no longer in Trash"), 3600);
        return false;
    }
    if (QFileInfo::exists(target)) {
        // Never overwrite an existing file; keep the entry so the user can
        // resolve the conflict and try Ctrl+Z again.
        m_deletedPhotos.append(entry);
        showToast(QStringLiteral("Cannot restore: %1 already exists").arg(fileName), 3200);
        return false;
    }
    const QString parentDir = QFileInfo(target).absolutePath();
    if (!QDir().mkpath(parentDir)) {
        m_deletedPhotos.append(entry);
        showToast(QStringLiteral("Cannot restore %1").arg(fileName), 3200);
        return false;
    }
    // Locate the paired .trashinfo before moving the file out of Trash (the
    // fallback searches by Path= among trash files).
    QString infoPath = entry.trashInfoPath;
    if (infoPath.isEmpty() || !QFileInfo::exists(infoPath))
        infoPath = findTrashInfoPath(entry.trashPath, target, target);

    bool moved = QFile::rename(entry.trashPath, target);
    if (!moved && QFile::copy(entry.trashPath, target)) {
        moved = true;
        QFile::remove(entry.trashPath);
    }
    if (!moved) {
        m_deletedPhotos.append(entry);
        showToast(QStringLiteral("Cannot restore %1").arg(fileName), 3200);
        return false;
    }

    // Remove the paired Freedesktop .trashinfo metadata file.
    if (!infoPath.isEmpty())
        QFile::remove(infoPath);

    // Restore the session edit parameters, pick and saved state.
    storeSessionForPath(target, entry.savedEditParams, entry.savedEditParams, {}, {},
                        entry.savedRatioIndex);
    if (entry.wasPicked) {
        m_picksStore.setPicked(target, true);
        m_picksStore.save();
    }
    if (entry.wasSaved) {
        m_savedStore.markSaved(target, entry.savedState == QLatin1String("overwritten"));
        m_savedStore.save();
        m_savedStoreDirty = false;
    }

    // Insert back into sorted TABLE / Filmstrip order.
    bool present = false;
    for (const QString& raw : m_files) {
        if (QFileInfo(raw).absoluteFilePath() == target
            || sessionKeyForPath(raw) == sessionKeyForPath(target)) {
            present = true;
            break;
        }
    }
    if (!present)
        m_files.append(target);
    m_files = cf::sortImageFiles(m_files);
    int restoredRow = -1;
    for (int i = 0; i < m_files.size(); ++i) {
        if (QFileInfo(m_files.at(i)).absoluteFilePath() == target
            || sessionKeyForPath(m_files.at(i)) == sessionKeyForPath(target)) {
            restoredRow = i;
            break;
        }
    }
    if (restoredRow < 0)
        restoredRow = 0;

    if (m_contactSheet && m_contactSheet->filterMode() == ContactSheetWidget::FilterMode::Picks
        && !m_picksStore.isPicked(target)) {
        setTableFilter(ContactSheetWidget::FilterMode::All);
    }
    m_currentIndex = restoredRow;
    recomputeTableEditedPaths();
    if (m_filmstrip)
        m_filmstrip->setFiles(m_files, restoredRow);
    if (m_contactSheet) {
        m_contactSheet->setItems(buildContactSheetItems(), restoredRow);
        m_contactSheet->setCurrentRow(restoredRow, true);
    }
    refreshFilmstripPicks();
    refreshSavedUi();
    showFrame(restoredRow);
    updatePicksUi();
    refreshSavedUi();
    updateTableHeader();
    updateTableSideInfo();
    if (m_contactSheet)
        m_contactSheet->setCurrentRow(restoredRow, true);
    if (m_mode == AppMode::Table && m_contactSheet)
        m_contactSheet->setFocus(Qt::OtherFocusReason);
    noteActivity();
    showToast(QStringLiteral("Restored %1").arg(fileName), 2200);
    return true;
}

void MainWindow::saveSelectedCopies(const QList<int>& rowsIn)
{
    if (m_files.isEmpty() || m_exporting)
        return;
    if (m_cropMode) {
        showToast(QStringLiteral("Apply or cancel the crop before saving"), 2200);
        return;
    }
    QList<int> rows;
    for (int r : rowsIn) {
        if (r >= 0 && r < m_files.size() && !rows.contains(r))
            rows.append(r);
    }
    if (rows.isEmpty())
        return;
    commitPendingUndo();

    cf::ExportOptions opt;
    opt.format = QStringLiteral("jpg");
    opt.quality = m_qualityValue;
    opt.compression = -1;
    opt.maxLongEdge = 0;
    opt.targetSizeKb = 0;

    QList<ExportJob> jobs;
    for (int r : rows) {
        const QString src = QFileInfo(m_files.at(r)).absoluteFilePath();
        if (!QFileInfo::exists(src))
            continue;
        ExportJob job;
        job.sourcePath = src;
        job.targetPath = cf::ImageIO::editedCopyPath(src);
        job.params = paramsForPath(src);
        job.options = opt;
        job.overwriteOriginal = false;
        job.isCopy = true;
        job.requestedQuality = opt.quality;
        jobs.append(job);
    }
    if (jobs.isEmpty())
        return;
    enqueueExportJobs(jobs, jobs.size() > 1);
}

// ===========================================================================
// Pipeline glue
// ===========================================================================

QSize MainWindow::displayDocumentSize() const
{
    if (!m_frame.ok)
        return QSize();
    QSize s = orientedFullSize();
    if (!s.isValid() || s.isEmpty())
        return m_preview.size();
    const int turns = ((m_params.quarterTurns % 4) + 4) % 4;
    if (m_cropMode) {
        // Crop mode displays the whole uncropped (possibly quarter-turned)
        // frame under the crop overlay.
        if (turns & 1)
            s.transpose();
        return s;
    }
    const QSize out = cf::ImagePipeline::outputPixelSize(s, m_params);
    return (out.isValid() && !out.isEmpty()) ? out : s;
}

bool MainWindow::needsFullResForCurrentView() const
{
    if (!m_frame.ok || !m_canvas || !m_hasPreview || m_preview.isNull() || !m_canvas->hasImage())
        return false;
    const QSize doc = displayDocumentSize();
    if (!doc.isValid() || doc.isEmpty())
        return false;
    const double capW = double(m_preview.width()) / double(doc.width());
    const double capH = double(m_preview.height()) / double(doc.height());
    const double capacity = std::min(capW, capH);
    // The proxy is already the full original resolution (small images or
    // non-scaled sources): upscaling it gives all the pixels the file has.
    if (!(capacity > 0.0) || capacity >= 0.999)
        return false;
    return m_canvas->physicalScale() > capacity * 1.002;
}

void MainWindow::invalidateDetailOverlay()
{
    ++m_detailGeneration;
    m_detailRequestPending = false;
    m_detailValid = false;
    m_detailImage = QImage();
    m_detailDocRect = QRect();
    m_detailParams = cf::EditParams{};
    if (m_canvas)
        m_canvas->setDetailImage(QImage(), QRect());
}

void MainWindow::releaseActiveFullRes(bool trim)
{
    if (m_detailDebounceTimer)
        m_detailDebounceTimer->stop();
    invalidateDetailOverlay();
    ++m_fullGeomGeneration;
    const bool hadFull = !m_activeFullGeom.isNull();
    m_activeFullGeom = QImage();
    m_activeFullGeomParams = cf::EditParams{};
    m_activeFullGeomValid = false;
    m_fullGeomRequestPending = false;
    m_fullResFailed = false;
    if (trim && hadFull)
        trimMemory();
}

void MainWindow::onCanvasViewChanged()
{
    if (!m_frame.ok || m_mode != AppMode::Develop || compareActive())
        return;
    // During pinch/pan fingers scale the fast proxy; the single-shot settle
    // signal requests the honest full-res ROI after TouchEnd or 110 ms pause.
    if (m_canvas && m_canvas->isTouchTransforming())
        return;
    ensureFullResForCurrentView();
}

void MainWindow::ensureFullResForCurrentView()
{
    if (!m_frame.ok || !m_canvas || m_mode != AppMode::Develop || compareActive())
        return;
    if (!needsFullResForCurrentView()) {
        releaseActiveFullRes(true);
        return;
    }
    const bool geomReady = m_activeFullGeomValid && !m_activeFullGeom.isNull()
        && sameGeometryParams(m_activeFullGeomParams, m_params);
    if (!geomReady) {
        if (m_detailDebounceTimer && m_detailDebounceTimer->isActive())
            return; // slider burst: wait until it settles (~80 ms)
        if (m_fullGeomJobActive) {
            m_fullGeomRequestPending = true;
            return;
        }
        if (!m_fullResFailed)
            startFullGeomJob(m_params);
        return;
    }
    if (m_detailDebounceTimer && m_detailDebounceTimer->isActive())
        return;
    requestDetailRender();
}

void MainWindow::scheduleDetailAfterEdit()
{
    if (!m_frame.ok || !m_canvas || m_mode != AppMode::Develop || compareActive())
        return;
    if (!needsFullResForCurrentView()) {
        releaseActiveFullRes(true);
        return;
    }
    if (m_detailDebounceTimer)
        m_detailDebounceTimer->start();
    else
        onDetailDebounceTimeout();
}

void MainWindow::onDetailDebounceTimeout()
{
    if (!m_frame.ok || !m_canvas || m_mode != AppMode::Develop || compareActive())
        return;
    if (!needsFullResForCurrentView()) {
        releaseActiveFullRes(true);
        return;
    }
    const bool geomReady = m_activeFullGeomValid && !m_activeFullGeom.isNull()
        && sameGeometryParams(m_activeFullGeomParams, m_params);
    if (!geomReady) {
        if (m_fullGeomJobActive) {
            m_fullGeomRequestPending = true;
            return;
        }
        if (!m_fullResFailed)
            startFullGeomJob(m_params);
        return;
    }
    requestDetailRender();
}

void MainWindow::startFullGeomJob(const cf::EditParams& geomParams)
{
    if (!m_frame.ok || m_fullGeomJobActive || m_fullResFailed)
        return;
    const QString path = m_frame.path;
    const quint64 gen = m_fullGeomGeneration;
    m_fullGeomJobActive = true;
    m_fullGeomRequestPending = false;

    // Return the result through a queued callout instead of keeping a
    // QFuture/QFutureWatcher copy of the 30 MB QImage alive after completion.
    (void)QtConcurrent::run(m_ioPool, [this, path, geomParams, gen]() {
        FullGeomResult res;
        res.generation = gen;
        res.path = path;
        res.geomParams = geomParams;
        QString err;
        QImage base = cf::ImageIO::decodeFull(path, &err);
        if (base.isNull()) {
            res.error = err.isEmpty() ? QStringLiteral("Could not decode full-resolution image") : err;
        } else {
            res.image = cf::ImagePipeline::applyGeometry(base, geomParams, true);
            base = QImage(); // release the decoded source unless geometry shared it
            if (res.image.isNull())
                res.error = QStringLiteral("Full-resolution geometry failed");
        }
        QMetaObject::invokeMethod(this, [this, res = std::move(res)]() mutable {
            handleFullGeomFinished(std::move(res));
        }, Qt::QueuedConnection);
    });
}

void MainWindow::handleFullGeomFinished(FullGeomResult res)
{
    m_fullGeomJobActive = false;
    const bool current = m_frame.ok && m_mode == AppMode::Develop
        && res.generation == m_fullGeomGeneration
        && res.path == m_frame.path
        && sameGeometryParams(res.geomParams, m_params);
    if (current && !res.image.isNull()) {
        m_activeFullGeom = std::move(res.image);
        m_activeFullGeomParams = res.geomParams;
        m_activeFullGeomValid = true;
        m_fullResFailed = false;
        m_fullGeomRequestPending = false;
        if (compareActive())
            return;
        if (!needsFullResForCurrentView()) {
            releaseActiveFullRes(true);
            return;
        }
        if (m_detailDebounceTimer && m_detailDebounceTimer->isActive())
            return; // slider debounce will request the ROI shortly
        requestDetailRender();
        return;
    }
    if (current && res.image.isNull()) {
        m_fullResFailed = true;
        m_fullGeomRequestPending = false;
        return;
    }
    // Stale/cancelled decode: return any large temporary buffer promptly.
    if (!res.image.isNull()) {
        res.image = QImage();
        trimMemory();
    }
    const bool pending = m_fullGeomRequestPending;
    m_fullGeomRequestPending = false;
    if (m_detailDebounceTimer && m_detailDebounceTimer->isActive())
        return;
    if (m_frame.ok && m_mode == AppMode::Develop && !compareActive()
        && needsFullResForCurrentView()
        && (pending || res.generation == m_fullGeomGeneration)) {
        QTimer::singleShot(0, this, [this]() {
            if (m_frame.ok && m_mode == AppMode::Develop && !compareActive())
                ensureFullResForCurrentView();
        });
    }
}

void MainWindow::launchDetailJob(const QRect& roi)
{
    if (!m_activeFullGeomValid || m_activeFullGeom.isNull() || roi.isEmpty())
        return;
    const quint64 gen = m_detailGeneration;
    const QImage geom = m_activeFullGeom; // shallow const snapshot (safe in worker)
    const cf::EditParams params = m_params;
    const QSize doc = m_activeFullGeom.size();
    const double grainScale = std::max(0.5, double(std::max(doc.width(), doc.height()))
                                                / double(cf::ImageIO::kProxyMaxDim));
    m_detailJobActive = true;
    m_detailRequestPending = false;

    (void)QtConcurrent::run(m_ioPool, [this, geom, params, roi, gen, grainScale]() {
        QImage tile = cf::ImagePipeline::applyColorRegion(geom, params, roi, grainScale);
        QMetaObject::invokeMethod(this, [this, gen, roi, params, tile = std::move(tile)]() mutable {
            handleDetailFinished(gen, roi, params, std::move(tile));
        }, Qt::QueuedConnection);
    });
}

void MainWindow::handleDetailFinished(quint64 gen, const QRect& roi,
                                      const cf::EditParams& params, QImage tile)
{
    m_detailJobActive = false;
    if (gen != m_detailGeneration || !m_activeFullGeomValid
        || m_mode != AppMode::Develop) {
        if (!tile.isNull()) {
            tile = QImage();
            trimMemory();
        }
        if (m_detailRequestPending) {
            m_detailRequestPending = false;
            if (m_frame.ok && m_mode == AppMode::Develop && !compareActive()
                && m_activeFullGeomValid) {
                QTimer::singleShot(0, this, [this]() {
                    if (m_frame.ok && m_mode == AppMode::Develop && !compareActive())
                        ensureFullResForCurrentView();
                });
            }
        }
        return;
    }
    if (!tile.isNull() && params == m_params) {
        m_detailValid = true;
        m_detailImage = std::move(tile);
        m_detailDocRect = roi;
        m_detailParams = params;
        if (m_canvas && !compareActive())
            m_canvas->setDetailImage(m_detailImage, m_detailDocRect);
    }
    if (m_detailRequestPending) {
        m_detailRequestPending = false;
        QTimer::singleShot(0, this, [this]() {
            if (m_frame.ok && m_mode == AppMode::Develop && !compareActive())
                ensureFullResForCurrentView();
        });
    }
}

void MainWindow::requestDetailRender()
{
    if (!m_frame.ok || !m_canvas || m_mode != AppMode::Develop || compareActive())
        return;
    if (!m_activeFullGeomValid || m_activeFullGeom.isNull()
        || !sameGeometryParams(m_activeFullGeomParams, m_params))
        return;
    if (!needsFullResForCurrentView())
        return;
    const QRect visDoc = m_canvas->visibleDocumentRect();
    if (visDoc.isEmpty())
        return;
    const QRect full = m_activeFullGeom.rect();
    const QRect target = visDoc.intersected(full);
    if (target.isEmpty())
        return;
    const int margin = std::clamp(std::max(target.width(), target.height()) / 8,
                                  kDetailMinMarginPx, kDetailMaxMarginPx);
    const QRect desiredRoi = target.adjusted(-margin, -margin, margin, margin).intersected(full);
    if (m_detailValid && !m_detailImage.isNull() && m_detailParams == m_params
        && m_detailDocRect.contains(target)) {
        // A tile captured during a brief lower-zoom wheel event can be much
        // larger than the current viewport needs; shrink it back to one ROI
        // of headroom so large temporary buffers do not linger.
        const qint64 currentArea = qint64(m_detailDocRect.width()) * m_detailDocRect.height();
        const qint64 desiredArea = qint64(desiredRoi.width()) * desiredRoi.height();
        if (currentArea <= desiredArea * 2) {
            if (!m_canvas->hasDetailImage())
                m_canvas->setDetailImage(m_detailImage, m_detailDocRect);
            return;
        }
    }
    if (m_detailJobActive) {
        m_detailRequestPending = true;
        return;
    }
    launchDetailJob(desiredRoi);
}

const QImage& MainWindow::displayRawImage() const
{
    if (m_cropMode)
        return m_geometryFull;
    return m_geometryRaw;
}

QSize MainWindow::orientedFullSize() const
{
    if (!m_frame.ok)
        return QSize();
    const int w = m_frame.originalWidth;
    const int h = m_frame.originalHeight;
    return QSize(w, h);
}

void MainWindow::rebuildImage(bool geometryDirty)
{
    if (m_renderTimer)
        m_renderTimer->stop();
    m_renderPending = false;
    m_pendingGeometryDirty = false;
    if (!m_frame.ok || m_frame.proxy.isNull())
        return;

    if (geometryDirty) {
        // Geometry changed: the old full-res geometry buffer no longer
        // matches. Drop it before recomputing (and invalidate any in-flight
        // full decode via the generation token).
        const bool hadFull = !m_activeFullGeom.isNull();
        ++m_fullGeomGeneration;
        m_activeFullGeom = QImage();
        m_activeFullGeomParams = cf::EditParams{};
        m_activeFullGeomValid = false;
        m_fullGeomRequestPending = false;
        m_fullResFailed = false;
        if (hadFull)
            trimMemory();
    }

    if (geometryDirty || m_geometryFull.isNull()) {
        m_geometryFull = cf::ImagePipeline::applyGeometry(m_frame.proxy, m_params, false);
        if (m_cropMode || cropIsFull(m_params.crop)) {
            // Crop mode and full-frame crops share the uncropped geometry
            // buffer instead of re-running rotation/straighten for a copy.
            m_geometryRaw = m_geometryFull;
        } else {
            m_geometryRaw = cf::ImagePipeline::applyGeometry(m_frame.proxy, m_params, true);
        }
    } else if (m_cropMode) {
        // The displayed un-cropped image is m_geometryFull; m_geometryRaw is untouched.
    }

    const QImage& raw = displayRawImage();
    if (raw.isNull())
        return;
    m_preview = cf::ImagePipeline::applyColor(raw, m_params, 1.0);
    m_hasPreview = true;
    invalidateDetailOverlay();

    if (compareActive()) {
        updateCompareView();
    } else if (m_canvas) {
        m_canvas->setImage(m_preview, displayDocumentSize());
    }
    updateHistogram();
    scheduleActiveThumbnailUpdate();
    if (!compareActive())
        scheduleDetailAfterEdit();
    noteActivity();
}

void MainWindow::updateCompareView()
{
    if (!m_frame.ok) {
        m_beforeBadge->hide();
        return;
    }
    const bool before = compareActive();
    if (before) {
        if (m_pickMode != ImageCanvas::PickMode::None) {
            m_pickMode = ImageCanvas::PickMode::None;
            m_canvas->setPickMode(ImageCanvas::PickMode::None);
            updateActionStates();
        }
        if (m_cropMode) {
            // Temporarily hide the crop overlay so the untouched original is shown.
            m_canvas->setCropMode(false, m_canvas->cropRectNormalized());
        }
        m_canvas->setDetailImage(QImage(), QRect());
        // For color-only edits the active full-res geometry buffer already is
        // the untouched full-resolution original (same memory, shallow copy).
        const bool neutralGeom = (((m_params.quarterTurns % 4) + 4) % 4) == 0
            && std::abs(m_params.straighten) < 1e-9
            && cropIsFull(m_params.crop);
        if (m_activeFullGeomValid && !m_activeFullGeom.isNull() && neutralGeom
            && m_activeFullGeom.size() == orientedFullSize()) {
            m_canvas->setImage(m_activeFullGeom, orientedFullSize());
        } else {
            m_canvas->setImage(m_frame.proxy, orientedFullSize());
        }
        m_beforeBadge->show();
    } else {
        if (m_cropMode) {
            const QRectF current = m_canvas->cropRectNormalized();
            m_canvas->setCropMode(true, current);
        }
        m_canvas->setImage(m_hasPreview ? m_preview : m_frame.proxy, displayDocumentSize());
        if (m_detailValid && !m_detailImage.isNull() && m_detailParams == m_params)
            m_canvas->setDetailImage(m_detailImage, m_detailDocRect);
        m_beforeBadge->hide();
        if (m_mode == AppMode::Develop && m_frame.ok && !compareActive())
            ensureFullResForCurrentView();
    }
}

void MainWindow::updateHistogram()
{
    if (!m_hasPreview || m_preview.isNull()) {
        if (m_histogram)
            m_histogram->clear();
        updateClipLabel(cf::HistogramData{});
        return;
    }
    const cf::HistogramData data = cf::ImagePipeline::computeHistogram(m_preview, 2);
    if (m_histogram)
        m_histogram->setHistogram(data);
    updateClipLabel(data);
}

void MainWindow::updateClipLabel(const cf::HistogramData& data)
{
    if (!m_clipLabel)
        return;
    const double sh = data.empty ? 0.0 : data.shadowClipped * 100.0;
    const double hi = data.empty ? 0.0 : data.highlightClipped * 100.0;
    const QString shColor = sh >= 0.5 ? QStringLiteral("#FFFFFF") : QStringLiteral("#B0B0B0");
    const QString hiColor = hi >= 0.5 ? QStringLiteral("#FFFFFF") : QStringLiteral("#B0B0B0");
    m_clipLabel->setText(QStringLiteral("<span style='color:%1'>SHADOWS %2%</span>"
                                        "<span style='color:#858585'>&nbsp;·&nbsp;</span>"
                                        "<span style='color:%3'>HIGHLIGHTS %4%</span>")
                             .arg(shColor, QString::number(sh, 'f', 1), hiColor, QString::number(hi, 'f', 1)));
}

void MainWindow::updateInfoBar()
{
    if (!m_frame.ok) {
        m_infoDetails->setMessage(QStringLiteral("No photo"));
        return;
    }
    const QFileInfo fi(m_frame.path);
    m_infoTitle->setText(fi.fileName());
    m_infoTitle->setToolTip(fi.absoluteFilePath());

    const QSize full = orientedFullSize();
    const QSize out = cf::ImagePipeline::outputPixelSize(full, m_params);
    QString dims = QStringLiteral("%1 × %2").arg(full.width()).arg(full.height());
    if (out.isValid() && out != full)
        dims += QStringLiteral(" → %1 × %2").arg(out.width()).arg(out.height());

    QStringList before;
    before << dims;
    QStringList after;
    const cf::ExifInfo& e = m_frame.exif;
    if (!e.iso.isEmpty())
        after << (e.iso.startsWith(QStringLiteral("ISO"), Qt::CaseInsensitive) ? e.iso : QStringLiteral("ISO %1").arg(e.iso));
    if (!e.aperture.isEmpty())
        after << e.aperture;
    if (!e.exposure.isEmpty())
        after << e.exposure;
    if (!e.focal.isEmpty())
        after << e.focal;
    if (!e.exposureBias.isEmpty())
        after << e.exposureBias;
    if (!e.lens.isEmpty() && e.lens.compare(e.camera, Qt::CaseInsensitive) != 0)
        after << e.lens;
    m_infoDetails->setSegments(before, e.camera, after);
}

void MainWindow::updateTitle()
{
    if (m_frame.ok) {
        setWindowTitle(QStringLiteral("%1 — Cutting Floor").arg(QFileInfo(m_frame.path).fileName()));
    } else if (!m_files.isEmpty() && m_currentIndex >= 0 && m_currentIndex < m_files.size()) {
        setWindowTitle(QStringLiteral("%1 — Cutting Floor").arg(QFileInfo(m_files.at(m_currentIndex)).fileName()));
    } else if (!m_currentFolder.isEmpty()) {
        setWindowTitle(QStringLiteral("%1 — Cutting Floor").arg(QFileInfo(m_currentFolder).fileName()));
    } else {
        setWindowTitle(QStringLiteral("Cutting Floor"));
    }
}

void MainWindow::updateZoomLabel(double percent, bool fit)
{
    if (!m_zoomLabel)
        return;
    const int p = qRound(percent);
    m_zoomLabel->setText(fit ? QStringLiteral("FIT · %1%").arg(p) : QStringLiteral("%1%").arg(p));
    m_zoomLabel->setToolTip(fit
        ? QStringLiteral("Fit to window · %1% of original pixels").arg(p)
        : QStringLiteral("Zoom: %1% of original pixels (100% = 1 image pixel = 1 physical screen pixel)").arg(p));
}

void MainWindow::updateActionStates()
{
    const bool loaded = m_frame.ok;
    const bool exporting = m_exporting;

    // Editable controls
    const bool editable = loaded && !m_cropMode;
    for (ParamSlider* s : {m_brightness, m_contrast, m_highlights, m_shadows, m_clarity,
                           m_blackPoint, m_whitePoint,
                           m_temp, m_tint, m_saturation, m_vibrance, m_colorCyan, m_colorGreen, m_colorRed,
                           m_defringe, m_chromaDenoise, m_sharpness}) {
        if (s)
            s->setEnabled(loaded);
    }
    const bool bwEnabled = loaded;
    if (m_bwToggleBtn)
        m_bwToggleBtn->setEnabled(bwEnabled);
    // DAIDO parameters stay editable when its card is opened manually while
    // the preset is off, so values can be prepared before switching it on.
    for (ParamSlider* s : {m_bwPunch, m_bwCrush, m_bwGrain, m_bwGrainSize}) {
        if (s)
            s->setEnabled(loaded);
    }
    if (m_filterCombo)
        m_filterCombo->setEnabled(loaded);
    if (m_bwResetBtn)
        m_bwResetBtn->setEnabled(loaded);
    if (m_cropActionRow)
        m_cropActionRow->setVisible(m_cropMode);

    const bool pickAvailable = loaded && !m_cropMode;
    if (m_autoLevelsBtn)
        m_autoLevelsBtn->setEnabled(loaded);
    if (m_autoWbBtn)
        m_autoWbBtn->setEnabled(loaded);
    if (m_pickBlackBtn) {
        m_pickBlackBtn->setEnabled(pickAvailable);
        m_pickBlackBtn->setChecked(m_pickMode == ImageCanvas::PickMode::BlackPoint);
    }
    if (m_pickWhiteBtn) {
        m_pickWhiteBtn->setEnabled(pickAvailable);
        m_pickWhiteBtn->setChecked(m_pickMode == ImageCanvas::PickMode::WhitePoint);
    }
    if (m_pickWbBtn) {
        m_pickWbBtn->setEnabled(pickAvailable);
        m_pickWbBtn->setChecked(m_pickMode == ImageCanvas::PickMode::WhiteBalance);
    }
    if (m_levelBtn) {
        m_levelBtn->setEnabled(pickAvailable);
        m_levelBtn->setChecked(m_pickMode == ImageCanvas::PickMode::Level);
    }

    // Crop
    if (m_cropBtn) {
        m_cropBtn->setEnabled(loaded);
        m_cropBtn->setChecked(m_cropMode);
    }
    if (m_cropApplyBtn)
        m_cropApplyBtn->setEnabled(loaded && m_cropMode);
    if (m_cropCancelBtn)
        m_cropCancelBtn->setEnabled(loaded && m_cropMode);
    if (m_cropResetBtn)
        m_cropResetBtn->setEnabled(loaded && (m_cropMode || !cropIsFull(m_params.crop)));
    if (m_cropRatioCombo)
        m_cropRatioCombo->setEnabled(loaded);

    // Rotate / straighten
    if (m_rotLeftBtn)
        m_rotLeftBtn->setEnabled(editable);
    if (m_rotRightBtn)
        m_rotRightBtn->setEnabled(editable);
    if (m_straighten)
        m_straighten->setEnabled(editable);

    // Zoom controls
    if (m_fitBtn)
        m_fitBtn->setEnabled(loaded && !m_cropMode);
    if (m_actualBtn)
        m_actualBtn->setEnabled(loaded && !m_cropMode);

    // Save footer
    if (m_saveCopyBtn)
        m_saveCopyBtn->setEnabled(loaded && !exporting && !m_cropMode);
    if (m_exportAsBtn)
        m_exportAsBtn->setEnabled(loaded && !exporting && !m_cropMode);
    if (m_overwriteBtn) {
        const bool dng = loaded && cf::ImageIO::isDngPath(m_frame.path);
        const bool jpeg = loaded && cf::ImageIO::isJpegPath(m_frame.path);
        m_overwriteBtn->setEnabled(loaded && !exporting && !m_cropMode && jpeg);
        if (dng)
            m_overwriteBtn->setToolTip(QStringLiteral("RAW files are read-only — saves as JPEG"));
        else if (loaded && !jpeg)
            m_overwriteBtn->setToolTip(QStringLiteral("Overwrite is available for JPEG originals only"));
        else
            m_overwriteBtn->setToolTip(QStringLiteral("Replace the original JPEG — asks for confirmation (Ctrl+Shift+S)"));
    }
    if (m_resetAllBtn)
        m_resetAllBtn->setEnabled(loaded && (m_cropMode || !(m_params == cf::EditParams{})));
    if (m_qualitySpin)
        m_qualitySpin->setEnabled(loaded && !exporting);
    if (m_exportProgress)
        m_exportProgress->setVisible(exporting);
    if (m_tablePrintBtn)
        m_tablePrintBtn->setEnabled(m_mode == AppMode::Table && m_currentIndex >= 0
                                    && m_currentIndex < m_files.size() && !exporting);
    updateSectionIndicators();
    syncActiveEditState();
}

// ===========================================================================
// Edit handlers & undo
// ===========================================================================

void MainWindow::scheduleUndoCommit()
{
    m_undoTimer->start();
}

void MainWindow::commitPendingUndo()
{
    m_undoTimer->stop();
    if (!m_frame.ok) {
        m_lastCommittedParams = m_params;
        return;
    }
    if (m_params != m_lastCommittedParams) {
        m_undoStack.append(m_lastCommittedParams);
        m_undoRatioStack.append(m_lastCommittedRatio);
        while (m_undoStack.size() > kUndoLimit)
            m_undoStack.removeFirst();
        while (m_undoRatioStack.size() > kUndoLimit)
            m_undoRatioStack.removeFirst();
        m_lastCommittedParams = m_params;
    }
    while (m_undoRatioStack.size() < m_undoStack.size())
        m_undoRatioStack.prepend(-1);
    while (m_undoRatioStack.size() > m_undoStack.size())
        m_undoRatioStack.removeFirst();
    syncActiveEditState();
}

void MainWindow::pushDiscreteUndo()
{
    commitPendingUndo();
    if (!m_frame.ok)
        return;
    m_undoStack.append(m_params);
    m_undoRatioStack.append(m_lastCommittedRatio);
    while (m_undoStack.size() > kUndoLimit)
        m_undoStack.removeFirst();
    while (m_undoRatioStack.size() > kUndoLimit)
        m_undoRatioStack.removeFirst();
    m_lastCommittedParams = m_params;
}

void MainWindow::undo()
{
    if (!m_frame.ok)
        return;
    commitPendingUndo();
    if (m_undoStack.isEmpty()) {
        showToast(QStringLiteral("Nothing to undo"), 1800);
        return;
    }
    const bool wasCropMode = m_cropMode;
    if (wasCropMode) {
        // Discard the uncommitted frame before restoring the previous state.
        m_cropMode = false;
        m_canvas->setCropMode(false);
        m_canvas->setGridVisible(false);
    }
    m_pickMode = ImageCanvas::PickMode::None;
    m_canvas->setPickMode(ImageCanvas::PickMode::None);
    m_gridTimer->stop();
    m_straightenDragging = false;

    const cf::EditParams prev = m_undoStack.takeLast();
    int prevRatio = -1;
    if (!m_undoRatioStack.isEmpty())
        prevRatio = m_undoRatioStack.takeLast();
    if (prevRatio < 0)
        prevRatio = committedRatioIndexFor(prev);
    applyParamsToUi(prev, prevRatio);
    rebuildImage(true);
    updateInfoBar();
    updateActionStates();
    updateActiveThumbnailNow();
    showToast(QStringLiteral("Undo"), 1600);
}

void MainWindow::undoTableCurrent()
{
    if (!m_contactSheet || m_files.isEmpty())
        return;
    int row = m_contactSheet->currentRow();
    if (row < 0 || row >= m_files.size())
        row = m_currentIndex;
    if (row < 0 || row >= m_files.size())
        return;
    const QString absKey = QFileInfo(m_files.at(row)).absoluteFilePath();
    const QString editKey = sessionKeyForPath(absKey);
    auto it = m_sessions.find(editKey);
    if (it == m_sessions.end() || it->undoStack.isEmpty()) {
        showToast(QStringLiteral("Nothing to undo"), 1800);
        return;
    }
    const cf::EditParams prev = it->undoStack.takeLast();
    int prevRatio = -1;
    if (!it->undoRatioStack.isEmpty())
        prevRatio = it->undoRatioStack.takeLast();
    if (prevRatio < 0)
        prevRatio = committedRatioIndexFor(prev);
    it->params = prev;
    it->lastCommitted = prev;
    it->ratioIndex = std::clamp(prevRatio, 0, 6);
    if (prev == cf::EditParams{}) {
        m_sessionEdits.remove(editKey);
        if (it->undoStack.isEmpty() && it->ratioIndex <= 0)
            m_sessions.erase(it);
    } else {
        m_sessionEdits.insert(editKey, prev);
    }
    refreshThumbnailForPath(absKey);
    updateEditedIndicatorForPath(absKey);
    recomputeTableEditedPaths();
    showToast(QStringLiteral("Undo"), 1600);
}

void MainWindow::resetAll()
{
    if (!m_frame.ok)
        return;
    commitPendingUndo();
    const bool wasCropMode = m_cropMode;
    if (m_cropMode) {
        m_cropMode = false;
        m_canvas->setCropMode(false);
        m_canvas->setGridVisible(false);
    }
    if (m_params == cf::EditParams{}) {
        if (wasCropMode) {
            rebuildImage(true);
            updateInfoBar();
            updateActionStates();
        }
        if (m_canvas)
            m_canvas->setFocus(Qt::OtherFocusReason);
        showToast(QStringLiteral("All edits reset"), 1600);
        return;
    }
    pushDiscreteUndo();
    m_params = cf::EditParams{};
    m_pickMode = ImageCanvas::PickMode::None;
    m_canvas->setPickMode(ImageCanvas::PickMode::None);
    m_gridTimer->stop();
    m_straightenDragging = false;
    applyParamsToUi(m_params, 0);
    rebuildImage(true);
    updateInfoBar();
    updateActionStates();
    if (m_canvas)
        m_canvas->setFocus(Qt::OtherFocusReason);
    showToast(QStringLiteral("All edits reset"), 2000);
}

void MainWindow::applyParamsToUi(const cf::EditParams& params, int ratioIndex)
{
    // Single UI application path used by frame load, Copy/Paste, Undo and
    // session restore: sliders + value labels, DAIDO toggle/filter, Crop
    // aspect/rect, Angle, dirty dots / reset glyphs. Callers then render the
    // preview/full-res ROI and histogram from the same canonical params.
    const bool prevSyncing = m_syncingUi;
    m_syncingUi = true;
    m_params = params;
    m_lastCommittedParams = params;
    const int ratio = ratioIndex >= 0 ? std::clamp(ratioIndex, 0, 6)
                                      : committedRatioIndexFor(params);
    m_lastCommittedRatio = ratio;
    if (m_undoTimer)
        m_undoTimer->stop();
    syncControlsFromParams(ratio);
    if (params.bw) {
        if (m_presetsSection)
            m_presetsSection->setExpanded(true);
        if (m_daidoSection)
            m_daidoSection->setExpanded(true);
    }
    if (m_canvas) {
        if (m_cropMode)
            m_canvas->setCropMode(true, params.crop);
        else
            m_canvas->setCropRectNormalized(params.crop);
    }
    updateSectionIndicators();
    m_syncingUi = prevSyncing;
}

void MainWindow::syncControlsFromParams(int ratioIndex)
{
    // Called with m_syncingUi == true by applyParamsToUi / legacy callers.
    auto setSlider = [this](ParamSlider* s, int v) {
        if (!s)
            return;
        s->setValue(v);
        const auto it = m_sliderFormatters.constFind(s);
        if (it != m_sliderFormatters.constEnd())
            s->setDisplayText(it.value()(v));
        else
            s->setDefaultText();
    };
    setSlider(m_brightness, m_params.brightness);
    setSlider(m_contrast, m_params.contrast);
    setSlider(m_highlights, m_params.highlights);
    setSlider(m_shadows, m_params.shadows);
    setSlider(m_clarity, m_params.clarity);
    setSlider(m_blackPoint, m_params.blackPoint);
    setSlider(m_whitePoint, m_params.whitePoint);
    setSlider(m_temp, m_params.temp);
    setSlider(m_tint, m_params.tint);
    setSlider(m_saturation, m_params.saturation);
    setSlider(m_vibrance, m_params.vibrance);
    setSlider(m_colorCyan, m_params.colorCyan);
    setSlider(m_colorGreen, m_params.colorGreen);
    setSlider(m_colorRed, m_params.colorRed);
    setSlider(m_defringe, m_params.defringe);
    setSlider(m_chromaDenoise, m_params.chromaDenoise);
    setSlider(m_sharpness, m_params.sharpness);
    setSlider(m_bwPunch, m_params.bwPunch);
    setSlider(m_bwCrush, m_params.bwCrush);
    setSlider(m_bwGrain, m_params.bwGrain);
    setSlider(m_bwGrainSize, m_params.bwGrainSize);
    setSlider(m_straighten, qRound(m_params.straighten * 10.0));

    if (m_bwToggleBtn)
        m_bwToggleBtn->setChecked(m_params.bw);
    if (m_filterCombo) {
        const QSignalBlocker b(m_filterCombo);
        m_filterCombo->setCurrentIndex(std::clamp(m_params.bwFilter, 0, 2));
    }
    const int ratio = ratioIndex >= 0 ? std::clamp(ratioIndex, 0, 6) : committedRatioIndex();
    if (m_cropRatioCombo) {
        const QSignalBlocker b(m_cropRatioCombo);
        m_cropRatioCombo->setCurrentIndex(ratio);
    }
    if (m_canvas)
        m_canvas->setCropAspect(aspectForRatio(ratio));
}

void MainWindow::syncCropRatioFromParams()
{
    if (!m_cropRatioCombo)
        return;
    const int ratio = committedRatioIndex();
    m_lastCommittedRatio = ratio;
    const QSignalBlocker b(m_cropRatioCombo);
    m_cropRatioCombo->setCurrentIndex(ratio);
}

void MainWindow::setActiveParamSlider(ParamSlider* slider)
{
    if (!slider) {
        clearActiveParamSlider();
        return;
    }
    if (m_activeSlider != slider) {
        if (m_activeSlider)
            m_activeSlider->setActive(false);
        m_activeSlider = slider;
    }
    slider->setActive(true);
}

void MainWindow::clearActiveParamSlider()
{
    if (!m_activeSlider)
        return;
    ParamSlider* old = m_activeSlider;
    m_activeSlider = nullptr;
    old->setActive(false);
}

bool MainWindow::nudgeActiveParamSlider(int delta)
{
    if (!m_frame.ok || !m_activeSlider || !m_activeSlider->isEnabled())
        return false;
    if (m_cropMode && m_activeSlider == m_straighten)
        return false;
    const int cur = m_activeSlider->value();
    const int next = std::clamp(cur + delta, m_activeSlider->minimum(), m_activeSlider->maximum());
    if (next != cur)
        m_activeSlider->setValue(next);
    return true;
}

// ===========================================================================
// Geometry helpers
// ===========================================================================

QRectF MainWindow::sanitizedCrop(const QRectF& crop) const
{
    QRectF c = crop.normalized();
    c.setX(std::clamp(c.x(), 0.0, 1.0));
    c.setY(std::clamp(c.y(), 0.0, 1.0));
    c.setWidth(std::clamp(c.width(), 0.01, 1.0 - c.x()));
    c.setHeight(std::clamp(c.height(), 0.01, 1.0 - c.y()));
    return c;
}

bool MainWindow::cropIsFull(const QRectF& crop) const
{
    const QRectF c = sanitizedCrop(crop);
    return std::abs(c.x()) < 1e-4 && std::abs(c.y()) < 1e-4
        && std::abs(c.width() - 1.0) < 1e-4 && std::abs(c.height() - 1.0) < 1e-4;
}

double MainWindow::currentGeometryAspect() const
{
    if (!m_frame.ok)
        return 1.0;
    const double w = m_frame.originalWidth;
    const double h = m_frame.originalHeight;
    if (w <= 0.0 || h <= 0.0)
        return 1.0;
    return (m_params.quarterTurns % 2 == 0) ? (w / h) : (h / w);
}

double MainWindow::aspectForRatio(int comboIndex) const
{
    switch (comboIndex) {
    case 0:
        return 0.0; // Free
    case 1:
        return currentGeometryAspect(); // Original
    case 2:
        return 4.0 / 3.0;
    case 3:
        return 3.0 / 2.0;
    case 4:
        return 16.0 / 9.0;
    case 5:
        return 1.0;
    case 6:
        return 4.0 / 5.0;
    default:
        return 0.0;
    }
}

int MainWindow::committedRatioIndex() const
{
    return committedRatioIndexFor(m_params);
}

int MainWindow::committedRatioIndexFor(const cf::EditParams& params) const
{
    if (!m_frame.ok || cropIsFull(params.crop))
        return 0; // full frame -> Free
    double imgAspect = 1.0;
    if (m_frame.originalWidth > 0.0 && m_frame.originalHeight > 0.0) {
        const double w = m_frame.originalWidth;
        const double h = m_frame.originalHeight;
        imgAspect = (params.quarterTurns % 2 == 0) ? (w / h) : (h / w);
    }
    const double cropAspect = (params.crop.width() * imgAspect) / params.crop.height();
    const double candidates[] = {4.0 / 3.0, 3.0 / 2.0, 16.0 / 9.0, 1.0, 4.0 / 5.0};
    const int indices[] = {2, 3, 4, 5, 6};
    for (int i = 0; i < 5; ++i) {
        if (std::abs(cropAspect - candidates[i]) / candidates[i] < 0.012)
            return indices[i];
    }
    return 0;
}

int MainWindow::currentRatioIndex() const
{
    if (m_cropRatioCombo && m_cropRatioCombo->currentIndex() >= 0)
        return std::clamp(m_cropRatioCombo->currentIndex(), 0, 6);
    return committedRatioIndex();
}

// ===========================================================================
// Levels / WB
// ===========================================================================

void MainWindow::autoLevels()
{
    if (!m_frame.ok)
        return;
    const QImage& raw = displayRawImage();
    int b = m_params.blackPoint;
    int w = m_params.whitePoint;
    if (!cf::ImagePipeline::computeAutoLevels(raw, b, w))
        return;
    if (b == m_params.blackPoint && w == m_params.whitePoint) {
        showToast(QStringLiteral("Auto levels: already balanced"), 1800);
        return;
    }
    pushDiscreteUndo();
    m_params.blackPoint = b;
    m_params.whitePoint = w;
    applyParamsToUi(m_params);
    rebuildImage(false);
    updateActionStates();
    showToast(QStringLiteral("Auto levels · black %1 · white %2").arg(b).arg(w), 2200);
}

void MainWindow::autoWhiteBalance()
{
    if (!m_frame.ok)
        return;
    const QImage& raw = displayRawImage();
    int t = 0;
    int ti = 0;
    if (!cf::ImagePipeline::computeAutoWhiteBalance(raw, t, ti))
        return;
    if (t == m_params.temp && ti == m_params.tint) {
        showToast(QStringLiteral("Auto WB: already neutral"), 1800);
        return;
    }
    pushDiscreteUndo();
    m_params.temp = t;
    m_params.tint = ti;
    applyParamsToUi(m_params);
    rebuildImage(false);
    updateActionStates();
    showToast(QStringLiteral("Auto WB · temp %1 · tint %2").arg(signedInt(t), signedInt(ti)), 2200);
}

void MainWindow::togglePick(ImageCanvas::PickMode mode)
{
    if (!m_frame.ok || m_cropMode) {
        updateActionStates();
        return;
    }
    if (m_pickMode == mode)
        setPickMode(ImageCanvas::PickMode::None);
    else
        setPickMode(mode);
}

void MainWindow::setPickMode(ImageCanvas::PickMode mode)
{
    if (!m_frame.ok || (m_cropMode && mode != ImageCanvas::PickMode::None))
        mode = ImageCanvas::PickMode::None;
    m_pickMode = mode;
    m_canvas->setPickMode(mode);
    switch (mode) {
    case ImageCanvas::PickMode::WhiteBalance:
        showToast(QStringLiteral("Eyedropper: click a neutral grey area on the photo"), 4000);
        break;
    case ImageCanvas::PickMode::BlackPoint:
        showToast(QStringLiteral("Eyedropper: click the darkest area for black point"), 4000);
        break;
    case ImageCanvas::PickMode::WhitePoint:
        showToast(QStringLiteral("Eyedropper: click the brightest area for white point"), 4000);
        break;
    case ImageCanvas::PickMode::Level:
        showToast(QStringLiteral("Level horizon: drag a straight line along the horizon or any edge that should be level"), 5200);
        break;
    case ImageCanvas::PickMode::None:
        break;
    }
    updateActionStates();
}

void MainWindow::onColorPicked(const QColor& /*displayed*/, double nx, double ny)
{
    if (m_pickMode == ImageCanvas::PickMode::None || m_pickMode == ImageCanvas::PickMode::Level || !m_frame.ok)
        return;
    const ImageCanvas::PickMode mode = m_pickMode;
    m_pickMode = ImageCanvas::PickMode::None;
    m_canvas->setPickMode(ImageCanvas::PickMode::None);

    const QImage& raw = displayRawImage();
    const QColor sample = cf::ImagePipeline::sampleAverage(raw, nx, ny, 3);
    if (!sample.isValid()) {
        updateActionStates();
        return;
    }

    if (mode == ImageCanvas::PickMode::WhiteBalance) {
        int t = 0;
        int ti = 0;
        if (cf::ImagePipeline::whiteBalanceForSample(sample, t, ti)) {
            pushDiscreteUndo();
            m_params.temp = t;
            m_params.tint = ti;
            applyParamsToUi(m_params);
            rebuildImage(false);
            showToast(QStringLiteral("White balance picked · temp %1 · tint %2").arg(signedInt(t), signedInt(ti)), 2200);
        }
    } else {
        const double luma = 0.2126 * sample.red() + 0.7152 * sample.green() + 0.0722 * sample.blue();
        int val = qRound(luma / 255.0 * 100.0);
        if (mode == ImageCanvas::PickMode::BlackPoint) {
            val = std::clamp(val, 0, std::max(0, m_params.whitePoint - 5));
            if (val == m_params.blackPoint) {
                updateActionStates();
                return;
            }
            pushDiscreteUndo();
            m_params.blackPoint = val;
            showToast(QStringLiteral("Black point set to %1").arg(val), 2000);
        } else {
            val = std::clamp(val, std::min(100, m_params.blackPoint + 5), 100);
            if (val == m_params.whitePoint) {
                updateActionStates();
                return;
            }
            pushDiscreteUndo();
            m_params.whitePoint = val;
            showToast(QStringLiteral("White point set to %1").arg(val), 2000);
        }
        applyParamsToUi(m_params);
        rebuildImage(false);
    }
    updateActionStates();
}

// ===========================================================================
// Crop
// ===========================================================================

void MainWindow::enterCropMode()
{
    if (!m_frame.ok || m_cropMode)
        return;
    commitPendingUndo();
    m_pickMode = ImageCanvas::PickMode::None;
    m_canvas->setPickMode(ImageCanvas::PickMode::None);
    m_gridTimer->stop();
    m_straightenDragging = false;

    m_cropMode = true;
    // Render the uncropped geometry first so the canvas document size is the
    // full (possibly rotated) frame before restoring the stored crop rect and
    // aspect. Otherwise a previously cropped document size makes setCropAspect
    // refit and discard the committed crop rectangle.
    rebuildImage(true);
    m_canvas->setCropMode(true, m_params.crop);
    if (m_cropRatioCombo)
        m_canvas->setCropAspect(aspectForRatio(m_cropRatioCombo->currentIndex()));
    updateInfoBar();
    updateActionStates();
    if (m_cropSection)
        m_cropSection->setExpanded(true);
    ensureSectionVisible(m_cropSection);
}

void MainWindow::exitCropMode(bool apply)
{
    if (!m_cropMode)
        return;
    QRectF newCrop = m_canvas->cropRectNormalized();
    m_cropMode = false;
    m_canvas->setCropMode(false);
    m_canvas->setGridVisible(false);

    const int previousRatio = m_lastCommittedRatio;
    if (apply) {
        const QRectF sanitized = sanitizedCrop(newCrop);
        if (sanitized != m_params.crop) {
            pushDiscreteUndo();
            m_params.crop = sanitized;
            m_lastCommittedParams = m_params;
            showToast(QStringLiteral("Crop applied"), 1800);
        }
    }
    // Normal browsing always restores the committed crop/aspect as the active frame.
    applyParamsToUi(m_params, apply ? currentRatioIndex() : previousRatio);
    if (apply)
        m_lastCommittedRatio = currentRatioIndex();
    rebuildImage(true);
    updateInfoBar();
    updateActionStates();
}

void MainWindow::onCropRatioChanged(int index)
{
    if (m_syncingUi || !m_frame.ok)
        return;
    if (!m_cropMode) {
        enterCropMode(); // uses the newly selected combo index
    } else {
        m_canvas->setCropAspect(aspectForRatio(index));
        updateActionStates();
    }
}

void MainWindow::onCropButtonClicked()
{
    if (!m_frame.ok) {
        updateActionStates();
        return;
    }
    if (m_cropMode)
        exitCropMode(true);
    else
        enterCropMode();
}

void MainWindow::onCropResetClicked()
{
    if (!m_frame.ok)
        return;
    if (m_cropMode) {
        m_canvas->resetCropRect();
        if (m_cropRatioCombo) {
            const QSignalBlocker b(m_cropRatioCombo);
            m_cropRatioCombo->setCurrentIndex(0);
        }
        updateActionStates();
        return;
    }
    if (cropIsFull(m_params.crop)) {
        updateActionStates();
        return;
    }
    pushDiscreteUndo();
    m_params.crop = QRectF(0.0, 0.0, 1.0, 1.0);
    applyParamsToUi(m_params, 0);
    rebuildImage(true);
    updateInfoBar();
    updateActionStates();
    showToast(QStringLiteral("Crop reset"), 1800);
}

// ===========================================================================
// Rotate / straighten / BW
// ===========================================================================

void MainWindow::rotateQuarter(int direction)
{
    if (!m_frame.ok || m_cropMode)
        return;
    commitPendingUndo();
    const int step = direction >= 0 ? 1 : 3;
    pushDiscreteUndo();
    m_params.quarterTurns = (m_params.quarterTurns + step) % 4;
    m_params.crop = cf::ImagePipeline::rotatedCrop(m_params.crop, direction >= 0 ? 1 : -1);
    applyParamsToUi(m_params);
    rebuildImage(true);
    updateInfoBar();
    updateActionStates();
    showToast(direction >= 0 ? QStringLiteral("Rotated +90°") : QStringLiteral("Rotated −90°"), 1400);
}

void MainWindow::onLevelPicked(const QPointF& startNorm, const QPointF& endNorm, double angleDegrees)
{
    Q_UNUSED(startNorm);
    Q_UNUSED(endNorm);
    if (!m_frame.ok)
        return;
    m_pickMode = ImageCanvas::PickMode::None;
    m_canvas->setPickMode(ImageCanvas::PickMode::None);

    double angle = angleDegrees;
    while (angle > 90.0)
        angle -= 180.0;
    while (angle < -90.0)
        angle += 180.0;
    const double delta = -angle;
    if (std::abs(delta) < 0.05) {
        updateActionStates();
        showToast(QStringLiteral("Horizon already level"), 1800);
        return;
    }

    const double wanted = m_params.straighten + delta;
    double target = std::clamp(wanted, -45.0, 45.0);
    target = std::round(target * 10.0) / 10.0; // keep in sync with 0.1° slider steps
    const bool limited = std::abs(target - wanted) > 0.08;

    pushDiscreteUndo();
    m_params.straighten = target;
    applyParamsToUi(m_params);
    if (!m_cropMode) {
        m_canvas->setGridVisible(true);
        m_gridTimer->start(900);
    }
    rebuildImage(true);
    updateInfoBar();
    updateActionStates();
    if (limited)
        showToast(QStringLiteral("Line too steep — limited to %1°").arg(QString::number(target, 'f', 1)), 3400);
    else
        showToast(QStringLiteral("Horizon leveled · straighten %1°").arg(QString::number(target, 'f', 1)), 2300);
}

void MainWindow::onBwToggled(bool checked)
{
    if (m_syncingUi || !m_frame.ok)
        return;
    pushDiscreteUndo();
    m_params.bw = checked;
    // DAIDO lives inside PRESETS. Switching it on reveals both the preset
    // group and its parameter card; switching it off tucks the sliders away
    // while leaving the PRESETS group open (no visual jump).
    applyParamsToUi(m_params);
    if (m_daidoSection)
        m_daidoSection->setExpanded(checked);
    if (m_presetsSection && checked)
        m_presetsSection->setExpanded(true);
    rebuildImage(false);
    updateActionStates();
    if (checked)
        ensureSectionVisible(m_presetsSection);
    showToast(checked ? QStringLiteral("DAIDO preset on") : QStringLiteral("DAIDO preset off"), 1600);
}

void MainWindow::resetDaidoPreset()
{
    if (!m_frame.ok)
        return;
    cf::EditParams def;
    if (m_params.bwPunch == def.bwPunch && m_params.bwCrush == def.bwCrush
        && m_params.bwGrain == def.bwGrain && m_params.bwGrainSize == def.bwGrainSize
        && m_params.bwFilter == def.bwFilter) {
        showToast(QStringLiteral("DAIDO preset already at defaults"), 1800);
        return;
    }
    pushDiscreteUndo();
    m_params.bwPunch = def.bwPunch;
    m_params.bwCrush = def.bwCrush;
    m_params.bwGrain = def.bwGrain;
    m_params.bwGrainSize = def.bwGrainSize;
    m_params.bwFilter = def.bwFilter;
    applyParamsToUi(m_params);
    rebuildImage(false);
    updateActionStates();
    showToast(QStringLiteral("DAIDO preset restored"), 1800);
}

// ===========================================================================
// Compare / zoom / fullscreen
// ===========================================================================

void MainWindow::setCompareHeld(bool held)
{
    if (m_compareHeld == held)
        return;
    if (held && !m_frame.ok)
        return;
    m_compareHeld = held;
    updateCompareView();
}

void MainWindow::toggleCompare()
{
    if (!m_frame.ok)
        return;
    if (m_pickMode != ImageCanvas::PickMode::None) {
        m_pickMode = ImageCanvas::PickMode::None;
        m_canvas->setPickMode(ImageCanvas::PickMode::None);
        updateActionStates();
    }
    m_compareToggled = !m_compareToggled;
    updateCompareView();
}

void MainWindow::toggleFullScreen()
{
    if (isFullScreen())
        showNormal();
    else
        showFullScreen();
}

// ===========================================================================
// Export
// ===========================================================================

void MainWindow::saveCopy()
{
    if (m_exporting)
        return;
    if (m_mode == AppMode::Table) {
        // TABLE keeps the active row lazy (no proxy decoded); save the copy
        // from its session/path just like the contact sheet context menu.
        if (m_currentIndex >= 0 && m_currentIndex < m_files.size())
            saveSelectedCopies({m_currentIndex});
        return;
    }
    if (!m_frame.ok)
        return;
    if (m_cropMode) {
        showToast(QStringLiteral("Apply or cancel the crop before saving"), 2200);
        return;
    }
    commitPendingUndo();
    const QString target = cf::ImageIO::editedCopyPath(m_frame.path);
    startExport(target, false);
}

bool MainWindow::ensureFrameForTableExport()
{
    if (m_frame.ok)
        return true;
    releaseActiveFullRes(false);
    if (m_currentIndex < 0 || m_currentIndex >= m_files.size())
        return false;
    const QString path = QFileInfo(m_files.at(m_currentIndex)).absoluteFilePath();
    cf::LoadedFrame f = cf::ImageIO::loadProxy(path);
    if (!f.ok || f.proxy.isNull()) {
        showToast(QStringLiteral("Could not open %1: %2").arg(QFileInfo(path).fileName(), f.error), 5000);
        return false;
    }
    m_frame = f;
    m_geometryFull = QImage();
    m_geometryRaw = QImage();
    m_preview = QImage();
    m_hasPreview = false;
    m_syncingUi = true;
    restoreSession(path);
    m_syncingUi = false;
    return true;
}

void MainWindow::openPrintDialog()
{
    QString path;
    cf::EditParams params;
    if (m_mode == AppMode::Table) {
        int row = m_contactSheet ? m_contactSheet->currentRow() : m_currentIndex;
        if (row < 0 || row >= m_files.size()) {
            showToast(QStringLiteral("No photo selected to print"), 2200);
            return;
        }
        path = QFileInfo(m_files.at(row)).absoluteFilePath();
        params = paramsForPath(path);
    } else {
        if (!m_frame.ok) {
            showToast(QStringLiteral("No photo to print"), 2200);
            return;
        }
        if (m_cropMode) {
            showToast(QStringLiteral("Apply or cancel the crop before printing"), 2200);
            return;
        }
        commitPendingUndo();
        path = QFileInfo(m_frame.path).absoluteFilePath();
        // Read from the canonical-path store so Print always agrees with the
        // render, histogram and DEVELOP widgets.
        params = paramsForPath(path);
    }
    PrintDialog dlg(path, params, this);
    dlg.exec();
    trimMemory();
    noteActivity();
}

void MainWindow::exportAs()
{
    if (m_exporting)
        return;
    const bool fromTable = (m_mode == AppMode::Table);
    if (fromTable && !ensureFrameForTableExport())
        return;
    if (!m_frame.ok) {
        if (fromTable)
            releaseDevelopFrame();
        return;
    }
    if (m_cropMode) {
        showToast(QStringLiteral("Apply or cancel the crop before exporting"), 2200);
        if (fromTable)
            releaseDevelopFrame();
        return;
    }
    commitPendingUndo();

    const QSize fullOut = cf::ImagePipeline::outputPixelSize(orientedFullSize(), m_params);
    ExportDialog dlg(m_frame.path, fullOut, m_qualityValue, this);
    if (dlg.exec() != QDialog::Accepted) {
        if (fromTable)
            releaseDevelopFrame();
        return;
    }
    const QString target = QFileInfo(dlg.outputPath()).absoluteFilePath();
    const QString sourceAbs = QFileInfo(m_frame.path).absoluteFilePath();
    if (target == sourceAbs) {
        showToast(cf::ImageIO::isDngPath(sourceAbs)
                      ? QStringLiteral("RAW files are read-only — choose a JPEG/PNG name")
                      : QStringLiteral("Export As cannot overwrite the original — use Overwrite or pick another name"), 3800);
        if (fromTable)
            releaseDevelopFrame();
        return;
    }
    startExportWithOptions(target, dlg.options(), false);
    if (fromTable)
        releaseDevelopFrame();
}

void MainWindow::requestOverwrite()
{
    if (m_exporting)
        return;
    const bool fromTable = (m_mode == AppMode::Table);
    if (fromTable && !ensureFrameForTableExport())
        return;
    if (!m_frame.ok) {
        if (fromTable)
            releaseDevelopFrame();
        return;
    }
    if (m_cropMode) {
        showToast(QStringLiteral("Apply or cancel the crop before saving"), 2200);
        if (fromTable)
            releaseDevelopFrame();
        return;
    }
    if (cf::ImageIO::isDngPath(m_frame.path)) {
        showToast(QStringLiteral("RAW files are read-only — saves as JPEG"), 3200);
        if (fromTable)
            releaseDevelopFrame();
        return;
    }
    if (!cf::ImageIO::isJpegPath(m_frame.path)) {
        showToast(QStringLiteral("Overwrite is available for JPEG originals only"), 3200);
        if (fromTable)
            releaseDevelopFrame();
        return;
    }
    commitPendingUndo();
    const QString name = QFileInfo(m_frame.path).fileName();
    QMessageBox box(this);
    box.setIcon(QMessageBox::Warning);
    box.setWindowTitle(QStringLiteral("Overwrite original?"));
    box.setText(QStringLiteral("Replace the original JPEG?"));
    box.setInformativeText(QStringLiteral("\"%1\" will be permanently overwritten with the edited full-resolution image.\n\nThis cannot be undone. Use Save Copy to keep the original intact.").arg(name));
    QPushButton* cancelBtn = box.addButton(QStringLiteral("Cancel"), QMessageBox::RejectRole);
    QPushButton* owBtn = box.addButton(QStringLiteral("Overwrite"), QMessageBox::DestructiveRole);
    box.setDefaultButton(cancelBtn);
    box.exec();
    if (box.clickedButton() != owBtn) {
        if (fromTable)
            releaseDevelopFrame();
        return;
    }
    startExport(m_frame.path, true);
    if (fromTable)
        releaseDevelopFrame();
}

void MainWindow::startExport(const QString& targetPath, bool overwriteOriginal)
{
    if (!m_frame.ok || m_exporting)
        return;
    ExportJob job;
    job.sourcePath = m_frame.path;
    job.targetPath = targetPath;
    job.params = m_params;
    job.options.format = QStringLiteral("jpg");
    job.options.quality = m_qualityValue;
    job.options.compression = -1;
    job.options.maxLongEdge = 0;
    job.options.targetSizeKb = 0;
    job.overwriteOriginal = overwriteOriginal;
    job.isCopy = !overwriteOriginal;
    job.requestedQuality = job.options.quality;
    enqueueExportJobs({job}, false);
}

void MainWindow::startExportWithOptions(const QString& targetPath, const cf::ExportOptions& options, bool overwriteOriginal)
{
    if (!m_frame.ok || m_exporting)
        return;
    ExportJob job;
    job.sourcePath = m_frame.path;
    job.targetPath = targetPath;
    job.params = m_params;
    job.options = options;
    job.options.format = cf::ImageIO::defaultExtensionForFormat(options.format);
    job.overwriteOriginal = overwriteOriginal;
    job.isCopy = !overwriteOriginal;
    job.requestedQuality = options.quality;
    enqueueExportJobs({job}, false);
}

void MainWindow::enqueueExportJobs(const QList<ExportJob>& jobs, bool batchMode)
{
    if (jobs.isEmpty() || m_exporting)
        return;
    m_exportQueue = jobs;
    m_batchExport = batchMode;
    m_batchTotal = jobs.size();
    m_batchDone = 0;
    m_batchFailed = 0;
    m_batchBytes = 0;
    m_batchErrors.clear();
    startNextExportJob();
}

void MainWindow::startNextExportJob()
{
    if (m_exportQueue.isEmpty())
        return;
    const ExportJob job = m_exportQueue.takeFirst();
    m_currentExportJob = job;
    m_exporting = true;
    m_exportTarget = job.targetPath;
    m_exportFormat = cf::ImageIO::defaultExtensionForFormat(job.options.format);
    m_exportRequestedQuality = job.requestedQuality;
    m_exportOverwrite = job.overwriteOriginal;

    if (m_exportProgress) {
        if (m_batchExport) {
            m_exportProgress->setRange(0, std::max(1, m_batchTotal));
            m_exportProgress->setValue(m_batchDone);
        } else {
            m_exportProgress->setRange(0, 0);
        }
    }
    updateActionStates();
    if (m_batchExport) {
        showToast(QStringLiteral("Saving copies… %1 / %2").arg(m_batchDone + 1).arg(m_batchTotal), 30000);
    } else if (job.overwriteOriginal) {
        showToast(QStringLiteral("Overwriting original at full resolution…"), 30000);
    } else {
        showToast(QStringLiteral("Exporting %1 at full resolution…").arg(cf::ImageIO::formatDisplayName(m_exportFormat)), 30000);
    }
    m_exportWatcher->setFuture(QtConcurrent::run(m_exportPool, [job]() -> cf::SaveResult {
        return cf::ImageIO::exportEditedWithOptions(job.sourcePath, job.params, job.options, job.targetPath);
    }));
}

void MainWindow::onExportFinished()
{
    const cf::SaveResult res = m_exportWatcher->result();
    const ExportJob job = m_currentExportJob;

    if (m_batchExport) {
        ++m_batchDone;
        if (res.ok) {
            m_batchBytes += res.bytes;
            markFrameSaved(job.sourcePath, job.overwriteOriginal);
        } else {
            ++m_batchFailed;
            m_batchErrors << QStringLiteral("%1: %2").arg(QFileInfo(job.sourcePath).fileName(), res.error);
        }
        if (!m_exportQueue.isEmpty()) {
            startNextExportJob();
            return;
        }
        // Batch finished.
        m_exporting = false;
        m_batchExport = false;
        m_exportQueue.clear();
        m_currentExportJob = ExportJob{};
        m_exportTarget.clear();
        m_exportOverwrite = false;
        m_exportFormat = QStringLiteral("jpg");
        m_exportRequestedQuality = 0;
        if (m_exportProgress)
            m_exportProgress->setRange(0, 0);
        updateActionStates();
        recomputeTableEditedPaths();
        const int okCount = m_batchTotal - m_batchFailed;
        if (m_batchFailed == 0) {
            showToast(okCount == 1 ? QStringLiteral("Saved 1 copy · %1").arg(formatBytes(m_batchBytes))
                                   : QStringLiteral("Saved %1 copies · %2").arg(okCount).arg(formatBytes(m_batchBytes)), 4800);
        } else {
            showToast(QStringLiteral("Saved %1 of %2 copies · %3 failed").arg(okCount).arg(m_batchTotal).arg(m_batchFailed), 6500);
            if (m_toastLabel)
                m_toastLabel->setToolTip(m_batchErrors.join(QLatin1Char('\n')));
            if (m_tableToastLabel)
                m_tableToastLabel->setToolTip(m_batchErrors.join(QLatin1Char('\n')));
        }
        trimMemory();
        noteActivity();
        return;
    }

    // Single export.
    const bool wasOverwrite = job.overwriteOriginal;
    const QString target = job.targetPath;
    const int requestedQuality = job.requestedQuality;
    m_exporting = false;
    m_exportOverwrite = false;
    m_exportTarget.clear();
    m_exportFormat = QStringLiteral("jpg");
    m_exportRequestedQuality = 0;
    m_currentExportJob = ExportJob{};
    if (m_exportProgress)
        m_exportProgress->setRange(0, 0);

    if (!res.ok) {
        updateActionStates();
        showToast(QStringLiteral("Export failed: %1").arg(res.error), 6500);
        trimMemory();
        noteActivity();
        return;
    }

    updateActionStates();
    const QString fmt = res.format.isEmpty() ? cf::ImageIO::defaultExtensionForFormat(job.options.format) : res.format;
    if (wasOverwrite) {
        showToast(QStringLiteral("Overwrote original · %1 × %2 · %3")
                      .arg(res.width).arg(res.height).arg(formatBytes(res.bytes)), 4200);
        afterOriginalOverwritten(target);
        markFrameSaved(job.sourcePath, true);
        trimMemory();
        noteActivity();
        return;
    }
    markFrameSaved(job.sourcePath, false);

    QString info = QFileInfo(res.outputPath).fileName();
    if (fmt == QStringLiteral("png")) {
        info += QStringLiteral(" · PNG");
        if (res.compressionUsed >= 0)
            info += QStringLiteral(" · comp %1").arg(res.compressionUsed);
    } else if (fmt == QStringLiteral("webp")) {
        info += QStringLiteral(" · WebP · q%1").arg(res.qualityUsed);
    } else if (fmt == QStringLiteral("tif") || fmt == QStringLiteral("tiff")) {
        info += QStringLiteral(" · TIFF");
    } else if (fmt == QStringLiteral("jpg") || fmt == QStringLiteral("jpeg")) {
        if (requestedQuality > 0 && res.qualityUsed > 0 && res.qualityUsed != requestedQuality)
            info += QStringLiteral(" · JPEG · q%1").arg(res.qualityUsed);
    } else if (!fmt.isEmpty()) {
        info += QStringLiteral(" · ") + fmt.toUpper();
    }
    recomputeTableEditedPaths();
    showToast(QStringLiteral("Saved %1 · %2 × %3 · %4")
                  .arg(info).arg(res.width).arg(res.height).arg(formatBytes(res.bytes)), 4600);
    trimMemory();
    noteActivity();
}

void MainWindow::afterOriginalOverwritten(const QString& path)
{
    const QString abs = QFileInfo(path).absoluteFilePath();
    const bool isCurrent = m_frame.ok && activePathKey() == abs;
    m_frameCache.remove(abs);
    {
        QMutexLocker lock(&m_inflightMutex);
        m_inflightPreloads.remove(abs);
    }
    if (isCurrent) {
        // The overwritten pixels now contain the edits: drop the old session and
        // reload the file from disk with neutral settings.
        if (m_thumbTimer)
            m_thumbTimer->stop();
        m_undoTimer->stop();
        m_gridTimer->stop();
        m_undoStack.clear();
        m_params = cf::EditParams{};
        m_lastCommittedParams = m_params;
        const QString editKey = sessionKeyForPath(abs);
        m_sessions.remove(editKey);
        m_sessionEdits.remove(editKey);
        ++m_thumbTokenCounter;
        m_thumbTokens.insert(abs, m_thumbTokenCounter);
        if (m_filmstrip)
            m_filmstrip->clearEditedThumbnail(abs);
        // Mark the in-memory frame empty so showFrame() does not snapshot the old edits.
        m_frame = cf::LoadedFrame{};
        m_geometryFull = QImage();
        m_geometryRaw = QImage();
        m_preview = QImage();
        m_hasPreview = false;
        const int idx = m_currentIndex;
        if (m_filmstrip)
            m_filmstrip->setFiles(m_files, idx);
        showFrame(idx, true);
    } else {
        eraseSession(abs);
        if (m_filmstrip)
            m_filmstrip->setFiles(m_files, m_currentIndex);
    }
    recomputeTableEditedPaths();
    updatePicksUi();
}

// ===========================================================================
// Toast / keyboard
// ===========================================================================

void MainWindow::showToast(const QString& message, int msec)
{
    if (m_toastLabel) {
        m_toastLabel->setText(message);
        m_toastLabel->setToolTip(message);
        m_toastLabel->setVisible(!message.isEmpty());
    }
    if (m_tableToastLabel) {
        m_tableToastLabel->setText(message);
        m_tableToastLabel->setToolTip(message);
    }
    if (!m_toastLabel && !m_tableToastLabel)
        return;
    ++m_toastToken;
    m_toastTimer->start(msec);
}

void MainWindow::toggleMaximized()
{
    if (isFullScreen()) {
        showNormal();
    } else if (isMaximized()) {
        showNormal();
    } else {
        showMaximized();
    }
    updateWindowButtons();
}

void MainWindow::updateWindowButtons()
{
    if (m_maxBtn)
        m_maxBtn->setKind((isMaximized() || isFullScreen()) ? WindowButton::Restore : WindowButton::Maximize);
}

bool MainWindow::handleWindowDragEvent(QObject* watched, QEvent* event)
{
    auto* w = qobject_cast<QWidget*>(watched);
    if (!w || !w->property("headerDrag").toBool())
        return false;

    const QEvent::Type type = event->type();
    if (type == QEvent::MouseButtonDblClick) {
        auto* me = static_cast<QMouseEvent*>(event);
        if (me->button() == Qt::LeftButton) {
            m_dragPending = false;
            toggleMaximized();
            return true;
        }
        return false;
    }
    if (type == QEvent::MouseButtonPress) {
        auto* me = static_cast<QMouseEvent*>(event);
        if (me->button() != Qt::LeftButton)
            return false;
        if (isMaximized() || isFullScreen())
            return true; // double-click still restores; drag-to-restore is not intercepted
        // Defer the system move until the pointer actually travels past the
        // drag threshold, so double-clicks on the header still arrive.
        m_dragPending = true;
        m_dragPressGlobal = me->globalPosition();
        m_windowMoveOffset = me->globalPosition() - QPointF(frameGeometry().topLeft());
        return true;
    }
    if (type == QEvent::MouseMove) {
        auto* me = static_cast<QMouseEvent*>(event);
        if (!(me->buttons() & Qt::LeftButton))
            return false;
        if (m_dragPending) {
            if (QLineF(m_dragPressGlobal, me->globalPosition()).length() < QApplication::startDragDistance())
                return true;
            m_dragPending = false;
            if (QWindow* wh = windowHandle(); wh && wh->startSystemMove())
                return true;
            m_manualWindowMove = true;
        }
        if (m_manualWindowMove) {
            move((me->globalPosition() - m_windowMoveOffset).toPoint());
            return true;
        }
        return false;
    }
    if (type == QEvent::MouseButtonRelease) {
        auto* me = static_cast<QMouseEvent*>(event);
        if (me->button() == Qt::LeftButton && (m_dragPending || m_manualWindowMove)) {
            m_dragPending = false;
            m_manualWindowMove = false;
            return true;
        }
        return false;
    }
    return false;
}

bool MainWindow::handleWindowResizePress(QEvent* event)
{
    if (event->type() != QEvent::MouseButtonPress || isMaximized() || isFullScreen())
        return false;
    auto* me = static_cast<QMouseEvent*>(event);
    if (me->button() != Qt::LeftButton)
        return false;
    if (QApplication::activeWindow() != this || QApplication::activeModalWidget() || QApplication::activePopupWidget())
        return false;
    const QPoint local = me->globalPosition().toPoint() - frameGeometry().topLeft();
    const int margin = 6;
    Qt::Edges edges;
    if (local.x() <= margin)
        edges |= Qt::LeftEdge;
    if (local.x() >= width() - margin)
        edges |= Qt::RightEdge;
    if (local.y() <= margin)
        edges |= Qt::TopEdge;
    if (local.y() >= height() - margin)
        edges |= Qt::BottomEdge;
    if (!edges)
        return false;
    if (QWindow* wh = windowHandle()) {
        wh->startSystemResize(edges);
        return true;
    }
    return false;
}

bool MainWindow::eventFilter(QObject* watched, QEvent* event)
{
    const QEvent::Type type = event->type();
    // Help / Print FAQ popups close on any touch tap (including outside).
    if (type == QEvent::TouchBegin) {
        if (QWidget* popup = QApplication::activePopupWidget()) {
            const QString name = popup->objectName();
            if (name == QLatin1String("helpPopup") || name == QLatin1String("printFaqPopup")) {
                popup->close();
                return true;
            }
        }
    }
    if (watched == this) {
        if (type == QEvent::WindowDeactivate) {
            if (m_compareHeld) {
                m_compareHeld = false;
                updateCompareView();
            }
            updatePreloadState();
        } else if (type == QEvent::WindowStateChange) {
            updateWindowButtons();
            updatePreloadState();
        } else if (type == QEvent::WindowActivate || type == QEvent::Show
                   || type == QEvent::WindowStateChange) {
            // Let the window manager settle focus/minimized state, then resume
            // neighbour preloads only when DEVELOP is actually active/visible.
            QTimer::singleShot(0, this, [this]() {
                updatePreloadState();
                if (m_mode == AppMode::Develop && m_frame.ok
                    && m_preloadsAllowed.load(std::memory_order_relaxed)) {
                    scheduleNeighborPreloads();
                }
            });
        } else if (type == QEvent::Hide) {
            updatePreloadState();
        }
    }
    if (type == QEvent::WindowDeactivate || type == QEvent::ApplicationDeactivate
        || type == QEvent::WindowStateChange) {
        if (m_contactSheet)
            m_contactSheet->stopPreview();
        updatePreloadState();
    }
    // Single-shot idle heap trim: restart only on real user interaction.
    if (type == QEvent::KeyPress || type == QEvent::KeyRelease || type == QEvent::MouseButtonPress
        || type == QEvent::MouseButtonRelease || type == QEvent::MouseButtonDblClick
        || type == QEvent::MouseMove || type == QEvent::Wheel || type == QEvent::TouchBegin
        || type == QEvent::TouchUpdate || type == QEvent::TouchEnd || type == QEvent::TouchCancel
        || type == QEvent::FocusIn
        || type == QEvent::WindowActivate) {
        noteActivity();
    }

    if (type == QEvent::MouseButtonPress || type == QEvent::MouseMove || type == QEvent::MouseButtonRelease
        || type == QEvent::MouseButtonDblClick) {
        if (handleWindowDragEvent(watched, event))
            return true;
        if (type == QEvent::MouseButtonPress) {
            // Canvas gestures (Crop handles, TrackPoint drags) must never be
            // stolen by the frameless window edge resize zone.
            QWidget* w = qobject_cast<QWidget*>(watched);
            const bool canvasEvent = m_canvas && w
                && (w == m_canvas || m_canvas->isAncestorOf(w));
            if (canvasEvent)
                clearActiveParamSlider();
            if (!canvasEvent && handleWindowResizePress(event))
                return true;
        }
        return false;
    }

    if (type != QEvent::KeyPress && type != QEvent::KeyRelease)
        return QMainWindow::eventFilter(watched, event);
    if (QApplication::activeWindow() != this || QApplication::activeModalWidget() || QApplication::activePopupWidget())
        return QMainWindow::eventFilter(watched, event);
    // While the inline slider value editor (or any text field) has focus all
    // global/single-letter shortcuts including Space, Backspace and Delete
    // must stay with the text input.
    if (isTextInput(QApplication::focusWidget()))
        return QMainWindow::eventFilter(watched, event);

    auto* ke = static_cast<QKeyEvent*>(event);
    const int key = ke->key();
    const Qt::KeyboardModifiers mods = ke->modifiers();
    const bool ctrl = mods.testFlag(Qt::ControlModifier);
    const bool alt = mods.testFlag(Qt::AltModifier);
    const bool meta = mods.testFlag(Qt::MetaModifier);
    const bool shift = mods.testFlag(Qt::ShiftModifier);
    const bool autoRepeat = ke->isAutoRepeat();

    if (type == QEvent::KeyRelease) {
        if (m_mode == AppMode::Table && key == Qt::Key_Space) {
            if (!autoRepeat && m_contactSheet) {
                m_contactSheet->stopPreview();
                trimMemory();
                noteActivity();
            }
            return true;
        }
        if (m_mode == AppMode::Develop && key == Qt::Key_Space) {
            if (!autoRepeat && m_compareHeld) {
                setCompareHeld(false);
                return true;
            }
            return false;
        }
        if (m_mode == AppMode::Develop && key == Qt::Key_Backslash) {
            if (!autoRepeat)
                return true;
            return false;
        }
        return QMainWindow::eventFilter(watched, event);
    }

    // ---- KeyPress ----
    if (m_mode == AppMode::Develop && key == Qt::Key_Space) {
        if (!autoRepeat)
            setCompareHeld(true);
        return true;
    }
    if (m_mode == AppMode::Develop && key == Qt::Key_Backslash) {
        if (!autoRepeat)
            toggleCompare();
        return true;
    }
    if (key == Qt::Key_F11) {
        toggleFullScreen();
        return true;
    }
    if (ctrl && !alt && !meta) {
        if (m_mode == AppMode::Develop && key == Qt::Key_A && !shift && !isTextInput(QApplication::focusWidget())) {
            if (m_filmstrip && m_filmstrip->count() > 0) {
                m_filmstrip->selectAll();
                showToast(QStringLiteral("Selected all %1 photos — right-click a thumbnail to save, copy settings or delete")
                              .arg(m_filmstrip->count()), 3400);
            }
            return true;
        }
        if (shift && isCopySettingsKeyEvent(ke)) {
            copyCurrentSettings();
            return true;
        }
        if (shift && isPasteSettingsKeyEvent(ke)) {
            pasteSettingsToCurrent();
            return true;
        }
        if (key == Qt::Key_P && !shift) {
            openPrintDialog();
            return true;
        }
        if (key == Qt::Key_S) {
            if (shift)
                requestOverwrite();
            else
                saveCopy();
            return true;
        }
        if (key == Qt::Key_E && shift) {
            exportAs();
            return true;
        }
        if (keyMatchesWithCyrillic(ke, Qt::Key_Z, 0x044F, 0x042F) && !shift) {
            if (m_mode == AppMode::Develop) {
                undo();
            } else if (m_mode == AppMode::Table) {
                if (!m_deletedPhotos.isEmpty())
                    restoreLastDeletedPhoto();
                else
                    undoTableCurrent();
            }
            return true;
        }
        return QMainWindow::eventFilter(watched, event);
    }
    if (ctrl || alt || meta)
        return QMainWindow::eventFilter(watched, event);

    // Active DEVELOP slider nudge: + / = / Numpad + and - / Numpad -.
    // Shift multiplies the step (Angle: 0.1° normal, 1.0° shifted).
    if (m_mode == AppMode::Develop && m_activeSlider && m_activeSlider->isEnabled()
        && (isPlusNudgeKey(ke) || isMinusNudgeKey(ke))) {
        const int step = shift ? m_activeSlider->shiftNudgeStep() : 1;
        const int direction = isPlusNudgeKey(ke) ? +1 : -1;
        if (nudgeActiveParamSlider(direction * step))
            return true;
    }

    if (m_mode == AppMode::Table) {
        if (!m_contactSheet)
            return QMainWindow::eventFilter(watched, event);
        if (key == Qt::Key_Space) {
            if (autoRepeat)
                return true;
            if (!m_contactSheet->isPreviewActive())
                m_contactSheet->startPreview();
            return true;
        }
        if (m_contactSheet->isPreviewActive()) {
            if (key == Qt::Key_Escape) {
                m_contactSheet->stopPreview();
                trimMemory();
                noteActivity();
                return true;
            }
            if (key == Qt::Key_Left || key == Qt::Key_Up) {
                m_contactSheet->navigatePreview(-1);
                return true;
            }
            if (key == Qt::Key_Right || key == Qt::Key_Down) {
                m_contactSheet->navigatePreview(+1);
                return true;
            }
            if (isRotateKeyEvent(ke)) {
                if (autoRepeat)
                    return true;
                if (m_contactSheet->currentRow() >= 0)
                    rotateTableRow(m_contactSheet->currentRow(), shift ? -1 : +1);
                return true;
            }
            if (key == Qt::Key_Delete || key == Qt::Key_Backspace) {
                if (autoRepeat)
                    return true;
                const int row = m_contactSheet->currentRow();
                m_contactSheet->stopPreview();
                if (row >= 0)
                    removePhotos({row}, true);
                return true;
            }
            if (key == Qt::Key_P && !shift) {
                if (autoRepeat)
                    return true;
                if (m_contactSheet->currentRow() >= 0)
                    togglePickAtTableRow(m_contactSheet->currentRow());
                return true;
            }
            if ((key == Qt::Key_D && !shift) || key == Qt::Key_Return || key == Qt::Key_Enter) {
                if (autoRepeat)
                    return true;
                const int row = m_contactSheet->currentRow();
                m_contactSheet->stopPreview();
                if (row >= 0)
                    openInDevelop(row);
                return true;
            }
            return true;
        }
        if (isRotateKeyEvent(ke)) {
            if (autoRepeat)
                return true;
            if (m_contactSheet->currentRow() >= 0)
                rotateTableRow(m_contactSheet->currentRow(), shift ? -1 : +1);
            return true;
        }
        if (key == Qt::Key_Delete || key == Qt::Key_Backspace) {
            if (autoRepeat)
                return true;
            QWidget* focus = QApplication::focusWidget();
            const bool tableFocus = !focus || focus == this || focus == m_contactSheet
                || (m_contactSheet && m_contactSheet->isAncestorOf(focus));
            if (!tableFocus)
                return QMainWindow::eventFilter(watched, event);
            if (m_contactSheet->currentRow() >= 0)
                removePhotos({m_contactSheet->currentRow()}, true);
            return true;
        }
        if (key == Qt::Key_P && !shift) {
            if (m_contactSheet->currentRow() >= 0)
                togglePickAtTableRow(m_contactSheet->currentRow());
            return true;
        }
        if (key == Qt::Key_D && !shift) {
            if (m_contactSheet->currentRow() >= 0)
                setMode(AppMode::Develop);
            return true;
        }
        if (key == Qt::Key_Return || key == Qt::Key_Enter) {
            if (autoRepeat)
                return true;
            const int row = m_contactSheet->currentRow();
            if (row >= 0)
                openInDevelop(row);
            return true;
        }
        if (key == Qt::Key_G && !shift)
            return true; // already on TABLE
        // Arrows, Home/End, PageUp/PageDown and Enter belong to the contact sheet.
        return QMainWindow::eventFilter(watched, event);
    }

    // ---- DEVELOP mode keys ----
    if (key == Qt::Key_G && !shift) {
        setMode(AppMode::Table);
        return true;
    }
    if (key == Qt::Key_P && !shift && m_frame.ok) {
        togglePickForPath(activePathKey());
        return true;
    }
    if (key == Qt::Key_Left) {
        navigateFrame(-1);
        return true;
    }
    if (key == Qt::Key_Right) {
        navigateFrame(+1);
        return true;
    }
    if (key == Qt::Key_PageUp) {
        navigateFrame(-5);
        return true;
    }
    if (key == Qt::Key_PageDown) {
        navigateFrame(+5);
        return true;
    }
    if (!m_frame.ok)
        return QMainWindow::eventFilter(watched, event);

    if (key == Qt::Key_Escape) {
        if (m_cropMode) {
            exitCropMode(false);
            return true;
        }
        if (m_pickMode != ImageCanvas::PickMode::None) {
            setPickMode(ImageCanvas::PickMode::None);
            return true;
        }
        if (m_compareToggled) {
            m_compareToggled = false;
            updateCompareView();
            return true;
        }
        setMode(AppMode::Table);
        return true;
    }
    if (key == Qt::Key_Return || key == Qt::Key_Enter) {
        if (m_cropMode) {
            exitCropMode(true);
            return true;
        }
        return false;
    }
    if (key == Qt::Key_B && !shift) {
        if (m_bwToggleBtn) {
            m_bwToggleBtn->click();
            return true;
        }
        return false;
    }
    if (key == Qt::Key_C && !shift) {
        if (m_cropMode) {
            exitCropMode(true);
        } else {
            if (m_cropSection)
                m_cropSection->setExpanded(true);
            enterCropMode();
        }
        return true;
    }
    if (isRotateKeyEvent(ke)) {
        if (!m_cropMode) {
            rotateQuarter(shift ? -1 : +1);
            return true;
        }
        return true;
    }
    if (key == Qt::Key_A && !shift) {
        autoLevels();
        return true;
    }
    if (key == Qt::Key_L && !shift) {
        togglePick(ImageCanvas::PickMode::Level);
        return true;
    }
    if (key == Qt::Key_Z && !shift) {
        if (!m_cropMode && m_canvas)
            m_canvas->toggleFitActual();
        return true;
    }
    if (key == Qt::Key_Delete || key == Qt::Key_Backspace) {
        showCurrentPhotoActions();
        return true;
    }
    return QMainWindow::eventFilter(watched, event);
}
