// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/filmstrip.h"

#include "engine/imageio.h"
#include "ui/touchutils.h"

#include <QAbstractListModel>
#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QFontMetrics>
#include <QImage>
#include <QItemSelectionModel>
#include <QListView>
#include <QMetaObject>
#include <QMouseEvent>
#include <QPainter>
#include <QPointer>
#include <QRunnable>
#include <QScroller>
#include <QScrollBar>
#include <QTouchEvent>
#include <QStyledItemDelegate>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <QVBoxLayout>
#include <QWheelEvent>

#include <algorithm>
#include <utility>

namespace {

constexpr int kTopMargin = 5;
constexpr int kBottomMargin = 5;
constexpr int kSideMargin = 7;
constexpr int kItemWidth = 116;
constexpr int kThumbWidth = 108;
constexpr int kThumbHeight = 64;
constexpr int kThumbTop = 5;
constexpr int kLabelGap = 5;
constexpr int kLabelMinHeight = 16;
constexpr int kItemBottomPadding = 5;
constexpr int kHorizontalScrollbarHeight = 13;
constexpr int kThumbDecodeDim = 192;
constexpr int kMaxInFlight = 12; // bounded queue, keeps near-first priority effective

QFont filmstripLabelFont(const QFont& base, QFont::Weight weight = QFont::Normal)
{
    QFont f = base;
    f.setPointSizeF(8.6);
    f.setWeight(weight);
    return f;
}

int filmstripLabelHeight(const QFont& base)
{
    const QFontMetrics fm(filmstripLabelFont(base, QFont::DemiBold));
    return std::max(kLabelMinHeight, fm.height());
}

int filmstripItemHeightForFont(const QFont& base)
{
    return kThumbTop + kThumbHeight + kLabelGap + filmstripLabelHeight(base)
        + kItemBottomPadding;
}

bool lowRamSystem()
{
    static const bool low = []() {
        QFile f(QStringLiteral("/proc/meminfo"));
        if (f.open(QIODevice::ReadOnly | QIODevice::Text)) {
            while (!f.atEnd()) {
                const QByteArray line = f.readLine();
                if (line.startsWith("MemTotal:")) {
                    const QList<QByteArray> parts = line.simplified().split(' ');
                    if (parts.size() >= 2) {
                        bool ok = false;
                        const qint64 kb = parts.at(1).toLongLong(&ok);
                        if (ok && kb > 0)
                            return kb <= (17LL * 1024 * 1024);
                    }
                }
            }
        }
        return true;
    }();
    return low;
}
constexpr int kMaxFailedKeys = 1024;

enum ThumbState : quint8 {
    ThumbLoading = 0,
    ThumbReady = 1,
    ThumbFailed = 2,
};

enum FilmstripRole {
    ThumbnailRole = Qt::UserRole + 1,
    StateRole,
    ActiveRole,
    HoverRole,
    PathRole,
    SelectedRole,
    PickedRole,
    SavedRole,
    EditedRole,
};

QString thumbKey(const QFileInfo& fi)
{
    // Absolute path + content identity; a touched or replaced file misses the cache.
    return fi.absoluteFilePath() + QLatin1Char('|') + QString::number(fi.size()) + QLatin1Char('|')
           + QString::number(fi.lastModified().toMSecsSinceEpoch());
}

} // namespace

// ---------------------------------------------------------------------------
// Data model
// ---------------------------------------------------------------------------

struct FilmstripEntry {
    QString path;     // absolute file path
    QString fileName; // display name
    QString key;      // path|size|mtime cache key
    QPixmap thumb;
    ThumbState state = ThumbLoading;
    bool requested = false; // a job has been queued for the current file list
    bool selected = false;  // part of the multi-selection
    bool picked = false;    // marked with a red wax ring on the TABLE
    bool edited = false;    // unsaved session edits or _edited copy
    QString savedState;     // "saved" / "overwritten" / empty
};

class FilmstripModel : public QAbstractListModel {
public:
    explicit FilmstripModel(QObject* parent = nullptr)
        : QAbstractListModel(parent)
    {
    }

    int rowCount(const QModelIndex& parent = QModelIndex()) const override
    {
        return parent.isValid() ? 0 : static_cast<int>(m_entries.size());
    }

    QVariant data(const QModelIndex& index, int role) const override
    {
        if (!index.isValid() || index.row() < 0 || index.row() >= static_cast<int>(m_entries.size()))
            return {};
        const FilmstripEntry& e = m_entries.at(index.row());
        switch (role) {
        case Qt::DisplayRole:
        case Qt::AccessibleTextRole:
            return e.fileName;
        case Qt::ToolTipRole: {
            QString tip = e.path;
            if (e.fileName.endsWith(QStringLiteral(".dng"), Qt::CaseInsensitive))
                tip += QStringLiteral("\nDNG RAW");
            if (e.edited)
                tip += QStringLiteral("\nEdited");
            if (e.savedState == QStringLiteral("overwritten"))
                tip += QStringLiteral("\nOverwritten");
            else if (!e.savedState.isEmpty())
                tip += QStringLiteral("\nSaved");
            return tip;
        }
        case ThumbnailRole:
            return e.thumb;
        case StateRole:
            return static_cast<int>(e.state);
        case ActiveRole:
            return index.row() == m_currentRow;
        case HoverRole:
            return index.row() == m_hoverRow;
        case PathRole:
            return e.path;
        case SelectedRole:
            return e.selected;
        case PickedRole:
            return e.picked;
        case SavedRole:
            return e.savedState;
        case EditedRole:
            return e.edited;
        default:
            return {};
        }
    }

    void resetEntries(QList<FilmstripEntry>&& entries, int currentRow)
    {
        beginResetModel();
        m_entries = std::move(entries);
        for (FilmstripEntry& e : m_entries)
            e.selected = false;
        m_currentRow = (currentRow >= 0 && currentRow < static_cast<int>(m_entries.size())) ? currentRow : -1;
        m_hoverRow = -1;
        endResetModel();
    }

    void setSelectedPaths(const QSet<QString>& paths)
    {
        for (int row = 0; row < static_cast<int>(m_entries.size()); ++row) {
            FilmstripEntry& e = m_entries[row];
            const bool selected = paths.contains(e.path);
            if (e.selected == selected)
                continue;
            e.selected = selected;
            const QModelIndex idx = index(row, 0);
            emit dataChanged(idx, idx, {SelectedRole});
        }
    }

    void setPickedPaths(const QSet<QString>& paths)
    {
        for (int row = 0; row < static_cast<int>(m_entries.size()); ++row) {
            FilmstripEntry& e = m_entries[row];
            const bool picked = paths.contains(e.path);
            if (e.picked == picked)
                continue;
            e.picked = picked;
            const QModelIndex idx = index(row, 0);
            emit dataChanged(idx, idx, {PickedRole});
        }
    }

    void setSavedStates(const QHash<QString, QString>& states)
    {
        for (int row = 0; row < static_cast<int>(m_entries.size()); ++row) {
            FilmstripEntry& e = m_entries[row];
            const QString state = states.value(e.path);
            if (e.savedState == state)
                continue;
            e.savedState = state;
            const QModelIndex idx = index(row, 0);
            emit dataChanged(idx, idx, {SavedRole, Qt::ToolTipRole});
        }
    }

    void setEditedPaths(const QSet<QString>& paths)
    {
        for (int row = 0; row < static_cast<int>(m_entries.size()); ++row) {
            FilmstripEntry& e = m_entries[row];
            const bool edited = paths.contains(e.path);
            if (e.edited == edited)
                continue;
            e.edited = edited;
            const QModelIndex idx = index(row, 0);
            emit dataChanged(idx, idx, {EditedRole, Qt::ToolTipRole});
        }
    }

    void setEditedPath(const QString& path, bool edited)
    {
        for (int row = 0; row < static_cast<int>(m_entries.size()); ++row) {
            FilmstripEntry& e = m_entries[row];
            if (e.path != path || e.edited == edited)
                continue;
            e.edited = edited;
            const QModelIndex idx = index(row, 0);
            emit dataChanged(idx, idx, {EditedRole, Qt::ToolTipRole});
        }
    }

    // Replaces the visible thumbnail of every entry matching `path` with an
    // edited preview. Returns true if at least one row was updated.
    bool applyThumbOverride(const QString& path, const QPixmap& thumb)
    {
        bool matched = false;
        for (int row = 0; row < static_cast<int>(m_entries.size()); ++row) {
            FilmstripEntry& e = m_entries[row];
            if (e.path != path)
                continue;
            matched = true;
            const bool changed = e.state != ThumbReady || e.thumb.cacheKey() != thumb.cacheKey();
            e.thumb = thumb;
            e.state = ThumbReady;
            e.requested = true;
            if (changed) {
                const QModelIndex idx = index(row, 0);
                emit dataChanged(idx, idx, {ThumbnailRole, StateRole});
            }
        }
        return matched;
    }

    // Restores the source-file thumbnail state for `path` after an override is
    // cleared. `anyLoading` is set when a background decode must be requested.
    void restoreSourceForPath(const QString& path, const QPixmap* cached, bool failed, bool& anyLoading)
    {
        for (int row = 0; row < static_cast<int>(m_entries.size()); ++row) {
            FilmstripEntry& e = m_entries[row];
            if (e.path != path)
                continue;
            if (cached) {
                e.thumb = *cached;
                e.state = ThumbReady;
                e.requested = true;
            } else if (failed) {
                e.thumb = QPixmap();
                e.state = ThumbFailed;
                e.requested = true;
            } else {
                e.thumb = QPixmap();
                e.state = ThumbLoading;
                e.requested = false;
                anyLoading = true;
            }
            const QModelIndex idx = index(row, 0);
            emit dataChanged(idx, idx, {ThumbnailRole, StateRole});
        }
    }

    void setCurrentRow(int row)
    {
        if (row == m_currentRow)
            return;
        const int old = m_currentRow;
        m_currentRow = row;
        notifyRow(old, ActiveRole);
        notifyRow(row, ActiveRole);
    }

    void setHoverRow(int row)
    {
        if (row == m_hoverRow)
            return;
        const int old = m_hoverRow;
        m_hoverRow = row;
        notifyRow(old, HoverRole);
        notifyRow(row, HoverRole);
    }

    // Applies a decoded/failed result to every still-loading entry with this key.
    bool completeThumb(const QString& key, const QPixmap& thumb, bool ok)
    {
        bool matched = false;
        for (int row = 0; row < static_cast<int>(m_entries.size()); ++row) {
            FilmstripEntry& e = m_entries[row];
            if (e.key != key || e.state != ThumbLoading)
                continue;
            matched = true;
            if (ok) {
                e.thumb = thumb;
                e.state = ThumbReady;
            } else {
                e.thumb = QPixmap();
                e.state = ThumbFailed;
            }
            const QModelIndex idx = index(row, 0);
            emit dataChanged(idx, idx, {ThumbnailRole, StateRole});
        }
        return matched;
    }

    const FilmstripEntry& entry(int row) const { return m_entries.at(row); }
    QList<FilmstripEntry>& entriesRef() { return m_entries; }
    int entryCount() const { return static_cast<int>(m_entries.size()); }
    int currentRow() const { return m_currentRow; }
    int hoverRow() const { return m_hoverRow; }

private:
    void notifyRow(int row, int role)
    {
        if (row < 0 || row >= static_cast<int>(m_entries.size()))
            return;
        const QModelIndex idx = index(row, 0);
        emit dataChanged(idx, idx, {role});
    }

    QList<FilmstripEntry> m_entries;
    int m_currentRow = -1;
    int m_hoverRow = -1;
};

// ---------------------------------------------------------------------------
// Item delegate (entirely custom painted: sharp rectangles, no gradients)
// ---------------------------------------------------------------------------

class FilmstripDelegate : public QStyledItemDelegate {
public:
    explicit FilmstripDelegate(QObject* parent = nullptr)
        : QStyledItemDelegate(parent)
    {
    }

    QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex& /*index*/) const override
    {
        return QSize(kItemWidth, filmstripItemHeightForFont(option.font));
    }

    void paint(QPainter* p, const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        const auto* model = static_cast<const FilmstripModel*>(index.model());
        if (!model || !index.isValid() || index.row() < 0 || index.row() >= model->entryCount())
            return;
        const FilmstripEntry& e = model->entry(index.row());
        const bool active = index.row() == model->currentRow();
        const bool hovered = index.row() == model->hoverRow();
        const bool selected = e.selected;

        const QRect item = option.rect;
        p->save();
        p->setRenderHint(QPainter::Antialiasing, false);
        QColor itemBg(0x0A, 0x0A, 0x0A);
        if (active)
            itemBg = QColor(0x20, 0x20, 0x20);
        else if (selected)
            itemBg = QColor(0x1B, 0x1B, 0x1B);
        else if (hovered)
            itemBg = QColor(0x12, 0x12, 0x12);
        p->fillRect(item, itemBg);

        const QRect thumb(item.x() + (item.width() - kThumbWidth) / 2, item.y() + kThumbTop,
                          kThumbWidth, kThumbHeight);

        // Crisp frame colours: active #FFFFFF (2px), selected #CFCFCF (2px),
        // hover #787878 (1px), idle #3A3A3A (1px).
        QColor border(0x3A, 0x3A, 0x3A);
        if (active)
            border = QColor(0xFF, 0xFF, 0xFF);
        else if (selected)
            border = QColor(0xCF, 0xCF, 0xCF);
        else if (hovered)
            border = QColor(0x78, 0x78, 0x78);
        const bool emphasizes = active || selected;

        if (e.state == ThumbReady && !e.thumb.isNull()) {
            const int bw = emphasizes ? 2 : 1;
            p->fillRect(thumb, border);
            const QRect inner = thumb.adjusted(bw, bw, -bw, -bw);
            p->fillRect(inner, QColor(0x10, 0x10, 0x10)); // letterbox ground
            const QSize src = e.thumb.size();
            if (!src.isEmpty() && inner.width() > 0 && inner.height() > 0) {
                const double sx = static_cast<double>(inner.width()) / src.width();
                const double sy = static_cast<double>(inner.height()) / src.height();
                const double sc = std::min(sx, sy);
                const int tw = std::max(1, static_cast<int>(std::lround(src.width() * sc)));
                const int th = std::max(1, static_cast<int>(std::lround(src.height() * sc)));
                const QRect target(inner.x() + (inner.width() - tw) / 2,
                                   inner.y() + (inner.height() - th) / 2, tw, th);
                p->setRenderHint(QPainter::SmoothPixmapTransform, true);
                p->drawPixmap(target, e.thumb, e.thumb.rect());
                p->setRenderHint(QPainter::SmoothPixmapTransform, false);
            }
        } else {
            // Loading (blank dark tile) or failed ("!").
            const int bw = emphasizes ? 2 : 1;
            p->fillRect(thumb, border);
            p->fillRect(thumb.adjusted(bw, bw, -bw, -bw), QColor(0x22, 0x22, 0x22));
            if (e.state == ThumbFailed) {
                QFont f = option.font;
                f.setBold(true);
                f.setPointSizeF(11.5);
                p->setFont(f);
                p->setPen(QColor(0xC0, 0xC0, 0xC0));
                p->drawText(thumb, Qt::AlignCenter, QStringLiteral("!"));
            }
        }

        // DNG badge in the bottom-left corner of the thumbnail.
        if (e.fileName.endsWith(QStringLiteral(".dng"), Qt::CaseInsensitive)) {
            QFont badgeFont = option.font;
            badgeFont.setPixelSize(8);
            badgeFont.setWeight(QFont::Bold);
            const QFontMetrics bfm(badgeFont);
            const QRect badge(thumb.left() + 4, thumb.bottom() - 15, bfm.horizontalAdvance(QStringLiteral("DNG")) + 8, 12);
            p->fillRect(badge, QColor(0x12, 0x12, 0x12));
            p->setPen(QPen(QColor(0x4E, 0x4E, 0x4E), 1.0));
            p->setBrush(Qt::NoBrush);
            p->drawRect(badge.adjusted(0, 0, -1, -1));
            p->setFont(badgeFont);
            p->setPen(QColor(0xE0, 0xE0, 0xE0));
            p->drawText(badge, Qt::AlignCenter, QStringLiteral("DNG"));
        }

        // Pick marker: small red wax dot in the top-right corner of the thumb.
        if (e.picked) {
            const QPointF dot(thumb.right() - 8.0, thumb.top() + 8.0);
            p->setRenderHint(QPainter::Antialiasing, true);
            p->setPen(QPen(QColor(0x10, 0x10, 0x10), 1.6));
            p->setBrush(QColor(0xD6, 0x33, 0x2A));
            p->drawEllipse(dot, 4.2, 4.2);
            p->setRenderHint(QPainter::Antialiasing, false);
        }

        // Saved / overwritten frame: compact #E03A32 dot in the top-left
        // corner so it never collides with the pick marker on the right.
        if (!e.savedState.isEmpty()) {
            const QPointF dot(thumb.left() + 8.0, thumb.top() + 8.0);
            p->setRenderHint(QPainter::Antialiasing, true);
            p->setPen(QPen(QColor(0x3A, 0x12, 0x10), 1.0));
            p->setBrush(QColor(0xE0, 0x3A, 0x32));
            p->drawEllipse(dot, 3.0, 3.0);
            p->setRenderHint(QPainter::Antialiasing, false);
        }

        // Unsaved session edits / _edited copy: small white dot in the
        // bottom-right corner, away from saved (top-left) and pick (top-right).
        if (e.edited) {
            const QPointF dot(thumb.right() - 8.0, thumb.bottom() - 8.0);
            p->setRenderHint(QPainter::Antialiasing, true);
            p->setPen(QPen(QColor(0x10, 0x10, 0x10), 1.0));
            p->setBrush(QColor(0xE6, 0xE6, 0xE6));
            p->drawEllipse(dot, 2.5, 2.5);
            p->setRenderHint(QPainter::Antialiasing, false);
        }

        // Filename, elided on the right so camera prefixes / frame numbers stay visible.
        QFont textFont = filmstripLabelFont(
            option.font, active ? QFont::DemiBold : (selected ? QFont::Medium : QFont::Normal));
        p->setFont(textFont);
        p->setPen(active ? QColor(0xFF, 0xFF, 0xFF)
                         : (selected ? QColor(0xF0, 0xF0, 0xF0)
                                     : (hovered ? QColor(0xE4, 0xE4, 0xE4) : QColor(0xB8, 0xB8, 0xB8))));
        const QRect textRect(item.x() + 5, thumb.bottom() + kLabelGap, item.width() - 10,
                             filmstripLabelHeight(option.font));
        const QString elided = QFontMetrics(textFont).elidedText(e.fileName, Qt::ElideRight, textRect.width());
        p->setRenderHint(QPainter::TextAntialiasing, true);
        p->drawText(textRect, Qt::AlignHCenter | Qt::AlignVCenter, elided);

        p->restore();
    }
};

// ---------------------------------------------------------------------------
// Background decode task
// ---------------------------------------------------------------------------

class ThumbTask : public QRunnable {
public:
    ThumbTask(QPointer<FilmstripWidget> guard, quint64 generation, QString path, QString key)
        : m_guard(std::move(guard))
        , m_generation(generation)
        , m_path(std::move(path))
        , m_key(std::move(key))
    {
    }

    void run() override
    {
        QString error;
        QImage image = cf::ImageIO::decodeScaled(m_path, kThumbDecodeDim, &error);

        // Deliver through qApp (which outlives the widget); the QPointer is
        // only dereferenced on the GUI thread, so destruction is safe.
        QCoreApplication* app = QCoreApplication::instance();
        if (!app)
            return;
        QMetaObject::invokeMethod(app,
            [guard = m_guard, generation = m_generation, key = m_key, image = std::move(image)]() {
                if (guard)
                    guard->handleThumbResult(generation, key, image);
            },
            Qt::QueuedConnection);
    }

private:
    QPointer<FilmstripWidget> m_guard;
    quint64 m_generation;
    QString m_path;
    QString m_key;
};

// ---------------------------------------------------------------------------
// FilmstripWidget
// ---------------------------------------------------------------------------

FilmstripWidget::FilmstripWidget(QWidget* parent)
    : QWidget(parent)
{
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    setFocusPolicy(Qt::NoFocus);
    setAttribute(Qt::WA_OpaquePaintEvent, true);

    m_cacheLimitKb = lowRamSystem() ? (16 * 1024) : (32 * 1024);
    m_cache.setMaxCost(m_cacheLimitKb);

    m_pool = new QThreadPool(this);
    m_pool->setMaxThreadCount(std::clamp(QThread::idealThreadCount() / 2, 2, 6));
    m_pool->setExpiryTimeout(15000);

    m_model = new FilmstripModel(this);
    m_delegate = new FilmstripDelegate(this);

    m_view = new QListView(this);
    m_view->setObjectName(QStringLiteral("filmstripView"));
    m_view->setModel(m_model);
    m_view->setItemDelegate(m_delegate);
    m_view->setViewMode(QListView::ListMode);
    m_view->setFlow(QListView::LeftToRight);
    m_view->setWrapping(false);
    m_view->setResizeMode(QListView::Adjust);
    m_view->setMovement(QListView::Static);
    m_view->setLayoutMode(QListView::SinglePass);
    m_view->setUniformItemSizes(true);
    m_view->setSelectionMode(QAbstractItemView::NoSelection); // selection is drawn from the model
    m_view->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_view->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    m_view->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    // A real thin horizontal scrollbar shows the position in the folder
    // (e.g. 13 of 18 frames) and stays out of the label/frame area.
    m_view->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    m_view->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_view->setFocusPolicy(Qt::NoFocus); // keyboard navigation is owned by MainWindow
    m_view->setFrameShape(QFrame::NoFrame);
    m_view->setSpacing(0);
    m_view->setMouseTracking(true);
    m_view->setAcceptDrops(false);
    m_view->setDragEnabled(false);
    m_view->setAutoScroll(false);
    m_view->setAccessibleName(QStringLiteral("Filmstrip"));
    m_view->setContextMenuPolicy(Qt::NoContextMenu);
    m_view->viewport()->setMouseTracking(true);
    m_view->viewport()->setAutoFillBackground(false);
    m_view->viewport()->setContextMenuPolicy(Qt::NoContextMenu);

    // Fallback palette for when the app stylesheet is not active.
    QPalette viewPal = m_view->palette();
    viewPal.setColor(QPalette::Base, QColor(0x0A, 0x0A, 0x0A));
    viewPal.setColor(QPalette::Window, QColor(0x0A, 0x0A, 0x0A));
    viewPal.setColor(QPalette::Text, QColor(0xE0, 0xE0, 0xE0));
    m_view->setPalette(viewPal);

    m_itemHeight = filmstripItemHeightForFont(m_view->font());
    m_preferredHeight = kTopMargin + m_itemHeight + kHorizontalScrollbarHeight + kBottomMargin;
    m_view->setMinimumHeight(m_itemHeight + kHorizontalScrollbarHeight);
    m_view->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);

    QScrollBar* hbar = m_view->horizontalScrollBar();
    hbar->setObjectName(QStringLiteral("filmstripScrollbar"));
    hbar->setFixedHeight(kHorizontalScrollbarHeight);
    hbar->setFocusPolicy(Qt::NoFocus);
    hbar->setAccessibleName(QStringLiteral("Filmstrip horizontal scrollbar"));
    hbar->setToolTip(QStringLiteral("Scroll through the filmstrip"));

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(kSideMargin, kTopMargin, kSideMargin, kBottomMargin);
    layout->setSpacing(0);
    layout->addWidget(m_view, 1);
    setFixedHeight(m_preferredHeight);

    // Touchscreen horizontal inertia: TouchGesture only (mouse and
    // TrackPoint keep their normal press/drag path), 13 px drag threshold so
    // taps open thumbnails while horizontal flicks scroll smoothly.
    cf::touch::enableTouchScroll(m_view, Qt::Horizontal);
    cf::touch::setTouchScrollDragStart(m_view, 13);

    m_view->viewport()->installEventFilter(this);
    m_view->installEventFilter(this);
    installEventFilter(this);
}

FilmstripWidget::~FilmstripWidget()
{
    // Queued jobs are dropped; running decodes finish quickly and their
    // results are discarded because the QPointer guard becomes null.
    ++m_generation;
    if (m_pool) {
        m_pool->clear();
        m_pool->waitForDone();
    }
}

void FilmstripWidget::setFiles(const QStringList& paths, int currentRow)
{
    ++m_generation;
    m_inFlight = 0;
    m_wheelRemainder = 0;
    m_centerOnResize = false;
    if (m_pool)
        m_pool->clear(); // drop queued jobs of the previous list

    QList<FilmstripEntry> entries;
    entries.reserve(paths.size());
    for (const QString& rawPath : paths) {
        if (rawPath.isEmpty())
            continue;
        const QFileInfo fi(rawPath);
        FilmstripEntry e;
        e.path = fi.absoluteFilePath();
        e.fileName = fi.fileName();
        if (e.fileName.isEmpty())
            e.fileName = e.path;
        e.key = thumbKey(fi);
        if (const QPixmap* edited = overrideForPath(e.path)) {
            e.thumb = *edited;
            e.state = ThumbReady;
            e.requested = true;
        } else if (const QPixmap* cached = m_cache.object(e.key)) {
            e.thumb = *cached;
            e.state = ThumbReady;
        } else if (m_failed.contains(e.key)) {
            e.state = ThumbFailed;
        } else {
            e.state = ThumbLoading;
        }
        entries.push_back(std::move(e));
    }

    int row = currentRow;
    if (entries.isEmpty() || row < 0)
        row = -1;
    else if (row >= static_cast<int>(entries.size()))
        row = static_cast<int>(entries.size()) - 1;

    m_model->resetEntries(std::move(entries), row);
    applyPickedToModel();
    applySavedToModel();
    applyEditedToModel();
    m_selectedPaths.clear();
    m_selectionAnchorRow = row;
    m_pressRow = -1;
    m_leftPressed = false;
    if (row >= 0)
        m_selectedPaths.insert(m_model->entry(row).path);
    applySelectionToModel();

    m_view->doItemsLayout(); // make item rects and scroll ranges valid immediately
    if (row >= 0) {
        centerOnRow(row);
        m_centerOnResize = true;
    } else {
        m_view->horizontalScrollBar()->setValue(0);
    }
    pumpThumbnails();
}

void FilmstripWidget::setCurrentRow(int row, bool scrollToIt)
{
    const int n = count();
    int r = row;
    if (n == 0 || r < 0)
        r = -1;
    else if (r >= n)
        r = n - 1;

    m_model->setCurrentRow(r);
    m_selectedPaths.clear();
    m_selectionAnchorRow = r;
    m_pressRow = -1;
    m_leftPressed = false;
    if (r >= 0)
        m_selectedPaths.insert(m_model->entry(r).path);
    applySelectionToModel();

    if (r >= 0 && scrollToIt) {
        centerOnRow(r);
        m_centerOnResize = true;
    }
    pumpThumbnails(); // newly nearer rows get their thumbnails requested first
}

int FilmstripWidget::currentRow() const
{
    return m_model ? m_model->currentRow() : -1;
}

int FilmstripWidget::count() const
{
    return m_model ? m_model->entryCount() : 0;
}

QString FilmstripWidget::currentPath() const
{
    const int r = currentRow();
    if (!m_model || r < 0 || r >= m_model->entryCount())
        return {};
    return m_model->entry(r).path;
}

void FilmstripWidget::selectPrevious()
{
    const int n = count();
    if (n <= 0)
        return;
    const int r = currentRow();
    const int target = (r <= 0) ? 0 : r - 1;
    setCurrentRow(target, true);
    emit rowActivated(target);
}

void FilmstripWidget::selectNext()
{
    const int n = count();
    if (n <= 0)
        return;
    const int r = currentRow();
    const int target = (r < 0) ? 0 : std::min(n - 1, r + 1);
    setCurrentRow(target, true);
    emit rowActivated(target);
}

void FilmstripWidget::selectPageUp()
{
    const int n = count();
    if (n <= 0)
        return;
    const int r = currentRow();
    const int target = (r <= 0) ? 0 : std::max(0, r - visiblePageStep());
    setCurrentRow(target, true);
    emit rowActivated(target);
}

void FilmstripWidget::selectPageDown()
{
    const int n = count();
    if (n <= 0)
        return;
    const int r = currentRow();
    const int target = (r < 0) ? 0 : std::min(n - 1, r + visiblePageStep());
    setCurrentRow(target, true);
    emit rowActivated(target);
}

void FilmstripWidget::selectAll()
{
    const int n = count();
    if (n <= 0 || !m_model)
        return;
    m_selectedPaths.clear();
    const QList<FilmstripEntry>& entries = m_model->entriesRef();
    for (const FilmstripEntry& e : entries)
        m_selectedPaths.insert(e.path);
    m_selectionAnchorRow = currentRow() >= 0 ? currentRow() : 0;
    applySelectionToModel();
}

QList<int> FilmstripWidget::selectedRows() const
{
    QList<int> rows;
    if (!m_model)
        return rows;
    const QList<FilmstripEntry>& entries = m_model->entriesRef();
    for (int i = 0; i < static_cast<int>(entries.size()); ++i) {
        if (entries.at(i).selected)
            rows.append(i);
    }
    return rows;
}

QStringList FilmstripWidget::selectedPaths() const
{
    QStringList paths;
    if (!m_model)
        return paths;
    const QList<FilmstripEntry>& entries = m_model->entriesRef();
    for (const FilmstripEntry& e : entries) {
        if (e.selected)
            paths.append(e.path);
    }
    return paths;
}

int FilmstripWidget::selectedCount() const
{
    return static_cast<int>(selectedPaths().size());
}

const QPixmap* FilmstripWidget::overrideForPath(const QString& path) const
{
    const auto it = m_overrides.constFind(QFileInfo(path).absoluteFilePath());
    return it == m_overrides.constEnd() ? nullptr : &it.value();
}

void FilmstripWidget::setPickedPaths(const QSet<QString>& paths)
{
    m_pickedPaths.clear();
    for (const QString& p : paths) {
        if (!p.isEmpty())
            m_pickedPaths.insert(QFileInfo(p).absoluteFilePath());
    }
    applyPickedToModel();
}

void FilmstripWidget::applyPickedToModel()
{
    if (m_model)
        m_model->setPickedPaths(m_pickedPaths);
}

void FilmstripWidget::setSavedStates(const QHash<QString, QString>& states)
{
    m_savedStates.clear();
    for (auto it = states.constBegin(); it != states.constEnd(); ++it) {
        if (it.key().trimmed().isEmpty())
            continue;
        const QString abs = QFileInfo(it.key()).absoluteFilePath();
        m_savedStates.insert(abs, it.value().trimmed().compare(QStringLiteral("overwritten"), Qt::CaseInsensitive) == 0
                                      ? QStringLiteral("overwritten")
                                      : QStringLiteral("saved"));
    }
    applySavedToModel();
}

void FilmstripWidget::applySavedToModel()
{
    if (m_model)
        m_model->setSavedStates(m_savedStates);
}

void FilmstripWidget::setEditedPaths(const QSet<QString>& paths)
{
    m_editedPaths.clear();
    for (const QString& p : paths) {
        if (!p.trimmed().isEmpty())
            m_editedPaths.insert(QFileInfo(p).absoluteFilePath());
    }
    applyEditedToModel();
}

void FilmstripWidget::setEditedPath(const QString& path, bool edited)
{
    if (path.trimmed().isEmpty())
        return;
    const QString abs = QFileInfo(path).absoluteFilePath();
    if (edited)
        m_editedPaths.insert(abs);
    else
        m_editedPaths.remove(abs);
    if (m_model)
        m_model->setEditedPath(abs, edited);
}

void FilmstripWidget::applyEditedToModel()
{
    if (m_model)
        m_model->setEditedPaths(m_editedPaths);
}

void FilmstripWidget::forgetPaths(const QStringList& paths)
{
    if (paths.isEmpty())
        return;
    QSet<QString> gone;
    for (const QString& path : paths) {
        if (!path.trimmed().isEmpty())
            gone.insert(QFileInfo(path).absoluteFilePath());
    }
    if (gone.isEmpty())
        return;
    if (m_model) {
        const QList<FilmstripEntry>& entries = m_model->entriesRef();
        for (const FilmstripEntry& e : entries) {
            if (!gone.contains(e.path))
                continue;
            m_cache.remove(e.key);
            m_failed.remove(e.key);
            m_overrides.remove(e.path);
        }
    }
    for (const QString& path : gone) {
        m_selectedPaths.remove(path);
        m_pickedPaths.remove(path);
        m_savedStates.remove(path);
        m_editedPaths.remove(path);
    }
    if (m_model)
        m_model->setPickedPaths(m_pickedPaths);
}

void FilmstripWidget::setEditedThumbnail(const QString& path, const QImage& image)
{
    if (path.isEmpty() || image.isNull())
        return;
    const QString abs = QFileInfo(path).absoluteFilePath();
    QPixmap pixmap = QPixmap::fromImage(image);
    if (pixmap.isNull())
        return;
    m_overrides.insert(abs, pixmap);
    if (m_model)
        m_model->applyThumbOverride(abs, pixmap);
}

void FilmstripWidget::clearEditedThumbnail(const QString& path)
{
    if (path.isEmpty())
        return;
    const QString abs = QFileInfo(path).absoluteFilePath();
    m_overrides.remove(abs);
    if (!m_model)
        return;
    bool anyLoading = false;
    // A path occurs at most once in a file list, but restore every matching row defensively.
    for (int row = 0; row < m_model->entryCount(); ++row) {
        const FilmstripEntry& e = m_model->entry(row);
        if (e.path != abs)
            continue;
        const QPixmap* cached = m_cache.object(e.key);
        m_model->restoreSourceForPath(abs, cached, m_failed.contains(e.key), anyLoading);
    }
    if (anyLoading)
        pumpThumbnails();
}

QPoint FilmstripWidget::thumbnailTopCenterGlobal(int row) const
{
    if (!m_view || !m_model || row < 0 || row >= count())
        return mapToGlobal(rect().center());
    const QRect vr = m_view->visualRect(m_model->index(row, 0));
    const QPoint local = (vr.isValid() && !vr.isEmpty())
        ? QPoint(vr.center().x(), vr.top())
        : QPoint(m_view->viewport()->width() / 2, 0);
    return m_view->viewport()->mapToGlobal(local);
}

void FilmstripWidget::applySelectionToModel()
{
    if (m_model)
        m_model->setSelectedPaths(m_selectedPaths);
}

void FilmstripWidget::collapseSelectionToRow(int row)
{
    m_selectedPaths.clear();
    if (m_model && row >= 0 && row < m_model->entryCount())
        m_selectedPaths.insert(m_model->entry(row).path);
    m_selectionAnchorRow = row;
    applySelectionToModel();
}

void FilmstripWidget::toggleRowSelection(int row)
{
    if (!m_model || row < 0 || row >= m_model->entryCount())
        return;
    const QString path = m_model->entry(row).path;
    if (m_selectedPaths.contains(path)) {
        if (m_selectedPaths.size() > 1)
            m_selectedPaths.remove(path);
        // Keep at least one row selected.
    } else {
        m_selectedPaths.insert(path);
    }
    m_selectionAnchorRow = row;
    applySelectionToModel();
}

void FilmstripWidget::selectRangeToRow(int row, bool additive)
{
    if (!m_model || row < 0 || row >= m_model->entryCount())
        return;
    int anchor = m_selectionAnchorRow;
    if (anchor < 0 || anchor >= m_model->entryCount())
        anchor = currentRow() >= 0 ? currentRow() : row;
    if (!additive)
        m_selectedPaths.clear();
    const int lo = std::min(anchor, row);
    const int hi = std::max(anchor, row);
    for (int i = lo; i <= hi; ++i)
        m_selectedPaths.insert(m_model->entry(i).path);
    applySelectionToModel();
}

void FilmstripWidget::ensureSelectionForRow(int row)
{
    if (!m_model || row < 0 || row >= m_model->entryCount())
        return;
    const QString path = m_model->entry(row).path;
    if (!m_selectedPaths.contains(path)) {
        m_selectedPaths.clear();
        m_selectedPaths.insert(path);
        m_selectionAnchorRow = row;
        applySelectionToModel();
    }
}

bool FilmstripWidget::eventFilter(QObject* watched, QEvent* event)
{
    if (m_view && watched == m_view->viewport()) {
        const QEvent::Type t = event->type();
        if (t == QEvent::TouchBegin || t == QEvent::TouchUpdate
            || t == QEvent::TouchEnd || t == QEvent::TouchCancel) {
            auto* te = static_cast<QTouchEvent*>(event);
            event->accept();
            const QList<QEventPoint> active = cf::touch::activePoints(te);
            if (cf::touch::inputDebugEnabled()) {
                const char* gs = t == QEvent::TouchCancel ? "cancel"
                    : (m_touchMoved ? "horizontalFlick" : "touch");
                cf::touch::logTouch("filmstrip", te, gs);
            }
            if (t == QEvent::TouchBegin) {
                m_touchActive = true;
                m_touchPoints = int(active.size());
                m_touchMoved = false;
                m_touchPressRow = -1;
                if (!active.isEmpty()) {
                    const QPointF pos = active.first().position();
                    m_touchStartPos = pos;
                    const QModelIndex idx = m_view->indexAt(pos.toPoint());
                    m_touchPressRow = idx.isValid() ? idx.row() : -1;
                }
            } else if (t == QEvent::TouchUpdate) {
                m_touchPoints = int(active.size());
                if (!active.isEmpty() && m_touchPoints == 1) {
                    const QPointF d = active.first().position() - m_touchStartPos;
                    if (std::abs(d.x()) > 13.0 || std::abs(d.y()) > 13.0)
                        m_touchMoved = true;
                } else if (m_touchPoints >= 2) {
                    m_touchMoved = true;
                }
            } else if (t == QEvent::TouchEnd) {
                const int pressRow = m_touchPressRow;
                const bool tapped = m_touchActive && !m_touchMoved && m_touchPoints == 1
                    && pressRow >= 0;
                m_touchActive = false;
                m_touchPoints = 0;
                m_touchMoved = false;
                m_touchPressRow = -1;
                if (tapped) {
                    const QModelIndex idx = m_view->indexAt(m_touchStartPos.toPoint());
                    const int row = idx.isValid() ? idx.row() : -1;
                    if (row == pressRow) {
                        m_centerOnResize = false;
                        m_selectionAnchorRow = row;
                        collapseSelectionToRow(row);
                        emit rowActivated(row);
                    }
                }
                // Keep QScroller/TouchGesture alive; touch is accepted below.
                return true;
            } else if (t == QEvent::TouchCancel) {
                m_touchActive = false;
                m_touchPoints = 0;
                m_touchMoved = false;
                m_touchPressRow = -1;
                if (QScroller* sc = QScroller::scroller(m_view->viewport()))
                    sc->stop();
                return true;
            }
            // Accept so TouchUpdate/TouchEnd keep arriving; QScroller's
            // application-level TouchGesture recognizer still drives inertia.
            event->accept();
            return true;
        }
    }
    if (m_watchedWindow && watched == m_watchedWindow
        && (event->type() == QEvent::WindowActivate || event->type() == QEvent::Show
            || event->type() == QEvent::WindowStateChange)) {
        pumpThumbnails();
    }
    if (m_view && watched == m_view->viewport()) {
        if (event->type() == QEvent::MouseButtonPress) {
            auto* me = static_cast<QMouseEvent*>(event);
            if (cf::touch::isSynthesizedMouse(me) && m_touchActive
                && (m_touchPoints >= 2 || m_touchMoved)) {
                me->accept();
                return true;
            }
            const QModelIndex idx = m_view->indexAt(me->position().toPoint());
            const int row = idx.isValid() ? idx.row() : -1;
            if (me->button() == Qt::RightButton) {
                if (row >= 0) {
                    setHoverRow(row);
                    ensureSelectionForRow(row);
                    emit contextMenuRequested(row, me->globalPosition().toPoint());
                }
                me->accept();
                return true;
            }
            if (me->button() == Qt::LeftButton) {
                m_leftPressed = true;
                m_pressRow = row;
                me->accept();
                return true;
            }
        } else if (event->type() == QEvent::MouseButtonRelease) {
            auto* me = static_cast<QMouseEvent*>(event);
            if (cf::touch::isSynthesizedMouse(me) && m_touchActive
                && (m_touchPoints >= 2 || m_touchMoved)) {
                m_leftPressed = false;
                me->accept();
                return true;
            }
            if (me->button() == Qt::LeftButton && m_leftPressed) {
                m_leftPressed = false;
                const QModelIndex idx = m_view->indexAt(me->position().toPoint());
                const int row = idx.isValid() ? idx.row() : -1;
                const int pressRow = m_pressRow;
                m_pressRow = -1;
                if (row < 0 || row != pressRow) {
                    me->accept();
                    return true;
                }
                const Qt::KeyboardModifiers mods = me->modifiers();
                const bool ctrl = mods.testFlag(Qt::ControlModifier);
                const bool shift = mods.testFlag(Qt::ShiftModifier);
                if (shift) {
                    selectRangeToRow(row, ctrl);
                } else if (ctrl) {
                    toggleRowSelection(row);
                } else {
                    m_selectionAnchorRow = row;
                    collapseSelectionToRow(row);
                    emit rowActivated(row);
                }
                me->accept();
                return true;
            }
        } else if (event->type() == QEvent::ContextMenu) {
            // Right-click menus are opened from MouseButtonPress; swallow the
            // follow-up context event so it cannot open a second menu.
            event->accept();
            return true;
        }
    }

    switch (event->type()) {
    case QEvent::Wheel: {
        if (watched == m_view->viewport() || watched == m_view || watched == this) {
            auto* we = static_cast<QWheelEvent*>(event);
            QScrollBar* hbar = m_view->horizontalScrollBar();
            const QPoint px = we->pixelDelta();
            const QPoint ang = we->angleDelta();
            int delta = 0;
            if (!px.isNull()) {
                // High-resolution trackpad: scroll in content pixels.
                // positive x = tilt right; positive y = wheel up (scroll left).
                delta = (px.x() != 0) ? px.x() : -px.y();
            } else {
                int notches = 0;
                if (ang.y() != 0) {
                    m_wheelRemainder += ang.y();
                    notches = m_wheelRemainder / 120;
                    if (notches != 0)
                        m_wheelRemainder -= notches * 120;
                    notches = -notches; // wheel down -> reveal items to the right
                } else if (ang.x() != 0) {
                    notches = ang.x() / 120; // tilt right -> reveal items to the right
                }
                delta = notches * kItemWidth;
            }
            if (delta != 0) {
                m_centerOnResize = false; // the user took over scrolling
                hbar->setValue(hbar->value() + delta);
            }
            we->accept();
            return true;
        }
        break;
    }
    case QEvent::MouseMove: {
        if (watched == m_view->viewport()) {
            const auto* me = static_cast<const QMouseEvent*>(event);
            const QModelIndex idx = m_view->indexAt(me->position().toPoint());
            setHoverRow(idx.isValid() ? static_cast<int>(idx.row()) : -1);
        }
        break;
    }
    case QEvent::Leave: {
        if (watched == m_view->viewport())
            setHoverRow(-1);
        break;
    }
    default:
        break;
    }
    return QWidget::eventFilter(watched, event);
}

QSize FilmstripWidget::sizeHint() const
{
    return QSize(640, m_preferredHeight);
}

void FilmstripWidget::paintEvent(QPaintEvent* /*event*/)
{
    QPainter p(this);
    p.fillRect(rect(), QColor(0x0A, 0x0A, 0x0A));
}

void FilmstripWidget::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    scheduleCenter();
}

void FilmstripWidget::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    QWidget* win = window();
    if (win && m_watchedWindow != win) {
        if (m_watchedWindow)
            m_watchedWindow->removeEventFilter(this);
        m_watchedWindow = win;
        win->installEventFilter(this);
    }
    scheduleCenter();
    pumpThumbnails();
}

void FilmstripWidget::scheduleCenter()
{
    if (!m_centerOnResize)
        return;
    // Deferred so pending layout activation has resized the view/viewport first.
    QTimer::singleShot(0, this, [this]() {
        if (m_centerOnResize && currentRow() >= 0)
            centerOnRow(currentRow());
    });
}

void FilmstripWidget::centerOnRow(int row)
{
    if (row < 0 || row >= count())
        return;
    const int vpWidth = m_view->viewport()->width();
    if (vpWidth <= 0)
        return;
    QScrollBar* hbar = m_view->horizontalScrollBar();
    const QRect vr = m_view->visualRect(m_model->index(row, 0));
    // Item centre in viewport coordinates (fallback: uniform item math).
    const int centre = (vr.width() > 0) ? vr.center().x()
                                        : (row * kItemWidth + kItemWidth / 2 - hbar->value());
    hbar->setValue(hbar->value() + centre - vpWidth / 2);
}

void FilmstripWidget::setHoverRow(int row)
{
    if (row < 0 || row >= count())
        row = -1;
    m_model->setHoverRow(row);
}

int FilmstripWidget::visiblePageStep() const
{
    const int w = m_view && m_view->viewport() ? m_view->viewport()->width() : 0;
    return std::max(1, w / kItemWidth);
}

void FilmstripWidget::handleThumbResult(quint64 generation, const QString& key, const QImage& image)
{
    if (generation != m_generation)
        return; // stale result from a previous file list
    m_inFlight = std::max(0, m_inFlight - 1);

    bool ok = !image.isNull();
    QPixmap pixmap;
    if (ok) {
        pixmap = QPixmap::fromImage(image);
        if (pixmap.isNull())
            ok = false; // e.g. no GUI pixmap available
    }

    const bool matched = m_model->completeThumb(key, pixmap, ok);
    if (matched) {
        if (ok) {
            const int cost = std::max(1, static_cast<int>((qint64(pixmap.width()) * pixmap.height() * 4 + 1023) / 1024));
            m_cache.insert(key, new QPixmap(pixmap), cost);
        } else {
            if (m_failed.size() >= kMaxFailedKeys)
                m_failed.clear();
            m_failed.insert(key);
        }
    }
    pumpThumbnails();
}

void FilmstripWidget::pumpThumbnails()
{
    const int n = count();
    if (n <= 0 || !m_pool)
        return;
    if (!isVisible())
        return;
    const QWidget* win = window();
    if (win && (win->isMinimized() || !win->isActiveWindow()))
        return;
    if (m_inFlight >= kMaxInFlight)
        return;

    const int anchor = std::clamp(currentRow() >= 0 ? currentRow() : 0, 0, n - 1);
    QList<FilmstripEntry>& entries = m_model->entriesRef();
    const QPointer<FilmstripWidget> guard(this);

    for (int d = 0; d < n && m_inFlight < kMaxInFlight; ++d) {
        const int candidates[2] = { anchor - d, anchor + d };
        for (int k = 0; k < 2 && m_inFlight < kMaxInFlight; ++k) {
            if (d == 0 && k == 1)
                continue; // anchor was already handled
            const int row = candidates[k];
            if (row < 0 || row >= n)
                continue;
            FilmstripEntry& e = entries[row];
            if (e.state != ThumbLoading || e.requested)
                continue;
            e.requested = true;
            ++m_inFlight;
            m_pool->start(new ThumbTask(guard, m_generation, e.path, e.key));
        }
    }
}
