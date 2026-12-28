// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/contactsheetwidget.h"

#include "engine/imageio.h"

#include <QCoreApplication>
#include <QFileInfo>
#include <QFontDatabase>
#include <QFontMetrics>
#include <QHash>
#include <QImageReader>
#include <QKeyEvent>
#include <QMetaObject>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QPointer>
#include <QRunnable>
#include <QScrollBar>
#include <QSet>
#include <QThreadPool>
#include <QToolTip>
#include <QWheelEvent>
#include <QWidget>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <list>
#include <memory>
#include <utility>

namespace {

// Layout constants (logical pixels; 1920x1080 tuned).
constexpr int kPadX = 20;
constexpr int kPadTop = 18;
constexpr int kPadBottom = 18;
constexpr int kRowGap = 10;
constexpr int kSideMargin = 12;
constexpr int kTopBand = 16;
constexpr int kIndexLine = 14;
constexpr int kGateGap = 2;
constexpr int kRebateLine = 14;
constexpr int kBottomBand = 16;

constexpr int kDefaultColumns = 5;
constexpr int kColumnOptions[4] = {4, 5, 6, 8};

constexpr int kThumbDecodeDim = 480;
constexpr int kMaxInFlight = 12;
constexpr int kMaxCacheKb = 96 * 1024;
constexpr int kMaxCacheEntries = 350;
constexpr int kMaxScaledKb = 24 * 1024;
constexpr int kMaxScaledEntries = 300;

constexpr double kPi = 3.14159265358979323846;

int snapColumns(int columns)
{
    if (columns < 4.5)
        return 4;
    if (columns < 5.5)
        return 5;
    if (columns < 7)
        return 6;
    return 8;
}

QString monoFamily()
{
    static const QString family = []() {
        const QStringList families = QFontDatabase::families();
        for (const QString& candidate : {QStringLiteral("DejaVu Sans Mono"), QStringLiteral("Noto Sans Mono")}) {
            if (families.contains(candidate, Qt::CaseInsensitive))
                return candidate;
        }
        return QFontDatabase::systemFont(QFontDatabase::FixedFont).family();
    }();
    return family;
}

QFont makeMonoFont(qreal pointSize, QFont::Weight weight)
{
    QFont f(monoFamily());
    f.setPointSizeF(pointSize);
    f.setWeight(weight);
    f.setStyleHint(QFont::Monospace);
    f.setFixedPitch(true);
    return f;
}

QFont makeUiFont(qreal pointSize)
{
    QFont f;
    f.setPointSizeF(pointSize);
    return f;
}

struct FontSet {
    QFont font;
    QFontMetrics metrics;

    explicit FontSet(const QFont& f)
        : font(f)
        , metrics(f)
    {
    }
};

quint64 fnv1a64(const QString& text)
{
    quint64 h = 1469598103934665603ULL;
    for (const QChar ch : text) {
        h ^= static_cast<quint64>(ch.unicode());
        h *= 1099511628211ULL;
    }
    return h;
}

quint64 splitmix64(quint64& state)
{
    quint64 z = (state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

double next01(quint64& state)
{
    return (splitmix64(state) >> 11) * (1.0 / 9007199254740992.0);
}

double nextRange(quint64& state, double lo, double hi)
{
    return lo + (hi - lo) * next01(state);
}

inline float grainNoise(int x, int y)
{
    quint32 h = static_cast<quint32>(x) * 0x9E3779B1u + static_cast<quint32>(y) * 0x85EBCA77u;
    h ^= h >> 15;
    h *= 0x2C1B3C6Du;
    h ^= h >> 12;
    h *= 0x297A2D39u;
    h ^= h >> 15;
    return static_cast<float>(h & 0xFFFFu) * (2.0f / 65535.0f) - 1.0f;
}

QString makeThumbKey(const QString& path)
{
    const QFileInfo fi(path);
    return fi.absoluteFilePath() + QLatin1Char('|') + QString::number(fi.size()) + QLatin1Char('|')
           + QString::number(fi.lastModified().toMSecsSinceEpoch());
}

QString shortenCamera(QString camera)
{
    camera = camera.simplified();
    if (camera.isEmpty())
        return {};
    static const QStringList noise = {
        QStringLiteral("CORPORATION"), QStringLiteral("CORP"), QStringLiteral("CORP."),
        QStringLiteral("INC"), QStringLiteral("INC."), QStringLiteral("CO"), QStringLiteral("CO."),
        QStringLiteral("LTD"), QStringLiteral("LTD."), QStringLiteral("CAMERA"),
        QStringLiteral("DIGITAL"), QStringLiteral("IMAGING"), QStringLiteral("OPTICAL"),
        QStringLiteral("ELECTRIC"), QStringLiteral("INDUSTRIAL"), QStringLiteral("CAPLIO")
    };
    const QStringList tokens = camera.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    QStringList kept;
    for (const QString& token : tokens) {
        if (!noise.contains(token.toUpper()))
            kept.append(token);
    }
    if (kept.isEmpty())
        kept = tokens;
    return kept.join(QLatin1Char(' ')).toUpper();
}

QString buildRebateLeft(const cf::ExifInfo& exif)
{
    const QString camera = shortenCamera(exif.camera);
    const QString iso = exif.iso.trimmed();
    if (camera.isEmpty() && iso.isEmpty())
        return QStringLiteral("CUTTING FLOOR · SAFETY FILM");
    QStringList parts;
    if (!camera.isEmpty())
        parts.append(camera);
    if (!iso.isEmpty())
        parts.append(iso);
    return parts.join(QStringLiteral(" · "));
}

// High-contrast Tri-X / Moriyama-style monochrome rendition, computed in the
// worker from the already DCT-scaled RGB32 colour image. Purely visual.
QImage makeMonoImage(const QImage& src)
{
    const int w = src.width();
    const int h = src.height();
    if (w <= 0 || h <= 0)
        return QImage();
    QImage out(w, h, QImage::Format_RGB32);
    if (out.isNull())
        return QImage();

    constexpr int kLutSize = 1024;
    uchar lut[kLutSize];
    for (int k = 0; k < kLutSize; ++k) {
        const double l = k / static_cast<double>(kLutSize - 1);
        // Crush shadows, steepen mids, blow the highlights.
        double x = std::clamp((l - 0.10) / 0.80, 0.0, 1.0);
        x = x * x * (3.0 - 2.0 * x);
        x = std::clamp((x - 0.5) * 1.32 + 0.5, 0.0, 1.0);
        lut[k] = static_cast<uchar>(std::lround(x * 255.0));
    }

    for (int y = 0; y < h; ++y) {
        const QRgb* srow = reinterpret_cast<const QRgb*>(src.constScanLine(y));
        QRgb* drow = reinterpret_cast<QRgb*>(out.scanLine(y));
        for (int x = 0; x < w; ++x) {
            const QRgb p = srow[x];
            const int luma = (54 * qRed(p) + 183 * qGreen(p) + 19 * qBlue(p)) >> 8;
            const int idx = std::clamp((luma * (kLutSize - 1) + 127) / 255, 0, kLutSize - 1);
            const float t = idx / static_cast<float>(kLutSize - 1);
            const float midWeight = 4.0f * t * (1.0f - t);
            const float amp = 7.0f + 12.0f * midWeight;
            const float n = grainNoise(x / 2, y / 2);
            const int v = std::clamp(static_cast<int>(std::lround(lut[idx] + n * amp)), 0, 255);
            drow[x] = qRgb(v, v, v);
        }
    }
    return out;
}

struct JobToken {
    std::atomic<bool> cancelled{false};
};

struct DecodeResult {
    bool ok = false;
    bool cancelled = false;
    QString error;
    QImage colorImage;
    QImage bwImage;
    QString camera;
    QString iso;
    QString rebateLeft;
    int fullWidth = 0;
    int fullHeight = 0;
    int orientation = 1;
};

} // namespace

// ---------------------------------------------------------------------------
// Implementation state
// ---------------------------------------------------------------------------

struct ContactSheetImpl {
    struct ThumbEntry {
        QString key;
        QPixmap color;
        QPixmap bw;
        bool failed = false;
        QString error;
        QString camera;
        QString iso;
        QString rebateLeft;
        int fullWidth = 0;
        int fullHeight = 0;
        int orientation = 1;
        int costKb = 0;
        std::list<QString>::iterator lruIt;
    };

    struct Request {
        QString key;
        QString path;
    };

    ContactSheetWidget* q = nullptr;
    QThreadPool* pool = nullptr;

    FontSet indexFont;
    FontSet fileFont;
    FontSet rebateFont;
    FontSet statusFont;
    FontSet emptyFont;
    const QString rightRebate = QStringLiteral("CF 400");
    int rightRebateWidth = 0;

    QList<ContactSheetItem> items;
    QVector<QString> keys;
    QSet<QString> picks;
    QSet<QString> editedPaths;

    QVector<int> visibleRows;
    QVector<int> rowToVisible;

    int currentRow = -1;
    int hoverRow = -1;
    int columns = kDefaultColumns;
    ContactSheetWidget::FilterMode filterMode = ContactSheetWidget::FilterMode::All;
    ContactSheetWidget::SheetMode sheetMode = ContactSheetWidget::SheetMode::Color;

    // Layout for the current columns/viewport.
    int stripX = kPadX;
    int stripWidth = 0;
    int gateH = 1;
    int stripH = kTopBand + kIndexLine + kGateGap + 1 + kRebateLine + kBottomBand;
    int rowPitch = stripH + kRowGap;

    // Background decode scheduling.
    quint64 generation = 0;
    int inFlight = 0;
    int wheelRemainder = 0;
    bool suppressScrollHandling = false;
    bool inUpdateLayout = false;
    QList<Request> pending;
    QSet<QString> requestedKeys;
    QHash<QString, std::shared_ptr<JobToken>> activeTokens;

    // Thumbnail / metadata LRU cache.
    QHash<QString, std::shared_ptr<ThumbEntry>> cache;
    std::list<QString> lruOrder;
    int cacheCostKb = 0;

    // Target-size smooth-scaled pixmaps (display resolution, per sheet mode).
    struct ScaledEntry {
        QPixmap pm;
        int costKb = 0;
        std::list<QString>::iterator lruIt;
    };
    QHash<QString, ScaledEntry> scaledCache;
    std::list<QString> scaledLru;
    int scaledCostKb = 0;

    QPoint lastMousePos;
    bool mouseInside = false;

    ContactSheetImpl(ContactSheetWidget* widget)
        : q(widget)
        , pool(nullptr)
        , indexFont(makeMonoFont(8.2, QFont::DemiBold))
        , fileFont(makeMonoFont(7.2, QFont::Normal))
        , rebateFont(makeMonoFont(7.2, QFont::Normal))
        , statusFont(makeUiFont(9.0))
        , emptyFont(makeUiFont(11.0))
    {
        rightRebateWidth = rebateFont.metrics.horizontalAdvance(rightRebate);
        pool = new QThreadPool(q);
        pool->setMaxThreadCount(3);
        pool->setExpiryTimeout(30000);
        rowToVisible.fill(-1, 0);
    }

    void shutdown()
    {
        ++generation;
        for (auto it = activeTokens.begin(); it != activeTokens.end(); ++it)
            it.value()->cancelled.store(true, std::memory_order_relaxed);
        activeTokens.clear();
        pending.clear();
        requestedKeys.clear();
        if (pool) {
            pool->clear();
            pool->waitForDone();
        }
    }

    // ----- geometry -------------------------------------------------------

    QScrollBar* vbar() const { return q->verticalScrollBar(); }

    int scrollY() const { return vbar()->value(); }

    int rowCount() const
    {
        if (visibleRows.isEmpty() || columns <= 0)
            return 0;
        return (static_cast<int>(visibleRows.size()) + columns - 1) / columns;
    }

    void cellBounds(int column, int& left, int& width) const
    {
        left = stripX + (column * stripWidth) / columns;
        const int right = stripX + ((column + 1) * stripWidth) / columns;
        width = std::max(1, right - left);
    }

    void updateLayout()
    {
        if (inUpdateLayout)
            return;
        inUpdateLayout = true;
        QScrollBar* vb = vbar();
        for (int pass = 0; pass < 3; ++pass) {
            const int vw = q->viewport()->width();
            const int vh = q->viewport()->height();
            stripX = kPadX;
            stripWidth = std::max(0, vw - 2 * kPadX);
            const int baseCellW = columns > 0 ? stripWidth / columns : stripWidth;
            const int baseGateW = std::max(1, baseCellW - 2 * kSideMargin);
            gateH = std::max(1, static_cast<int>(std::lround(baseGateW * (2.0 / 3.0))));
            stripH = kTopBand + kIndexLine + kGateGap + gateH + kRebateLine + kBottomBand;
            rowPitch = stripH + kRowGap;

            const int rows = rowCount();
            const int contentH = kPadTop + rows * rowPitch + kPadBottom;
            const int range = std::max(0, contentH - vh);
            suppressScrollHandling = true;
            vb->setSingleStep(std::max(24, stripH / 5));
            vb->setPageStep(std::max(1, vh));
            vb->setRange(0, range);
            if (vb->value() > range)
                vb->setValue(range);
            suppressScrollHandling = false;
            if (q->viewport()->width() == vw && q->viewport()->height() == vh)
                break;
        }
        inUpdateLayout = false;
    }

    bool isRowVisible(int row) const
    {
        return row >= 0 && row < rowToVisible.size() && rowToVisible.at(row) >= 0;
    }

    bool rowIntersectsViewport(int origRow) const
    {
        if (!isRowVisible(origRow))
            return false;
        const int vis = rowToVisible.at(origRow);
        const int r = vis / columns;
        const int top = kPadTop + r * rowPitch - scrollY();
        return top + stripH > 0 && top < q->viewport()->height();
    }

    void ensureRowVisible(int origRow)
    {
        if (!isRowVisible(origRow))
            return;
        QScrollBar* vb = vbar();
        const int vh = q->viewport()->height();
        const int vis = rowToVisible.at(origRow);
        const int r = vis / columns;
        const int rowTop = kPadTop + r * rowPitch;
        const int rowBottom = rowTop + stripH;
        const int sy = vb->value();
        int target = sy;
        if (stripH >= vh) {
            if (rowTop < sy || rowBottom > sy + vh)
                target = rowTop;
        } else {
            if (rowTop < sy)
                target = rowTop;
            else if (rowBottom > sy + vh)
                target = rowBottom - vh;
        }
        target = std::clamp(target, vb->minimum(), vb->maximum());
        if (target != sy)
            vb->setValue(target);
    }

    void centerOnRow(int origRow)
    {
        if (!isRowVisible(origRow))
            return;
        QScrollBar* vb = vbar();
        const int vis = rowToVisible.at(origRow);
        const int r = vis / columns;
        const int rowTop = kPadTop + r * rowPitch;
        const int vh = q->viewport()->height();
        int target = rowTop - (vh - stripH) / 2;
        target = std::clamp(target, vb->minimum(), vb->maximum());
        if (target != vb->value())
            vb->setValue(target);
    }

    // ----- visible rows / focus -------------------------------------------

    void rebuildVisible()
    {
        const int n = static_cast<int>(items.size());
        rowToVisible.fill(-1, n);
        visibleRows.clear();
        visibleRows.reserve(n);
        if (filterMode == ContactSheetWidget::FilterMode::All) {
            for (int i = 0; i < n; ++i) {
                rowToVisible[i] = static_cast<int>(visibleRows.size());
                visibleRows.append(i);
            }
        } else {
            for (int i = 0; i < n; ++i) {
                if (picks.contains(items.at(i).path)) {
                    rowToVisible[i] = static_cast<int>(visibleRows.size());
                    visibleRows.append(i);
                }
            }
        }
    }

    int focusAfterVisibilityChange(int oldRow) const
    {
        if (oldRow < 0)
            return -1;
        if (oldRow < items.size() && isRowVisible(oldRow))
            return oldRow;
        if (visibleRows.isEmpty())
            return -1;
        int next = -1;
        for (const int r : visibleRows) {
            if (r > oldRow) {
                next = r;
                break;
            }
        }
        if (next >= 0)
            return next;
        int prev = -1;
        for (const int r : visibleRows) {
            if (r < oldRow)
                prev = r;
        }
        return prev;
    }

    // Rebuilds visibility after a pick/filter change, moves focus if its row
    // became hidden, updates layout/scroll and emits currentRowChanged.
    void refreshVisibility(bool ensureFocusAlways)
    {
        const int oldFocus = currentRow;
        rebuildVisible();
        currentRow = focusAfterVisibilityChange(oldFocus);
        const bool focusChanged = currentRow != oldFocus;
        if (hoverRow >= 0 && (hoverRow >= items.size() || !isRowVisible(hoverRow))) {
            hoverRow = -1;
            updateTooltip();
        }
        updateLayout();
        if (currentRow >= 0 && (ensureFocusAlways || focusChanged))
            ensureRowVisible(currentRow);
        pump();
        q->viewport()->update();
        if (focusChanged)
            emit q->currentRowChanged(currentRow);
    }

    // ----- cache ----------------------------------------------------------

    const ThumbEntry* lookupEntry(const QString& key)
    {
        auto it = cache.find(key);
        if (it == cache.end())
            return nullptr;
        const std::shared_ptr<ThumbEntry>& entry = it.value();
        lruOrder.splice(lruOrder.begin(), lruOrder, entry->lruIt);
        return entry.get();
    }

    void insertEntry(const std::shared_ptr<ThumbEntry>& entry)
    {
        auto old = cache.find(entry->key);
        if (old != cache.end()) {
            cacheCostKb -= old.value()->costKb;
            lruOrder.erase(old.value()->lruIt);
            cache.erase(old);
        }
        lruOrder.push_front(entry->key);
        entry->lruIt = lruOrder.begin();
        cache.insert(entry->key, entry);
        cacheCostKb += entry->costKb;

        while (!lruOrder.empty() && (cacheCostKb > kMaxCacheKb || cache.size() > kMaxCacheEntries)) {
            const QString backKey = lruOrder.back();
            auto it = cache.find(backKey);
            if (it != cache.end()) {
                cacheCostKb -= it.value()->costKb;
                cache.erase(it);
            }
            lruOrder.pop_back();
        }
    }

    void storeSuccess(const QString& key, const DecodeResult& res)
    {
        if (res.colorImage.isNull() || res.bwImage.isNull()) {
            storeFailure(key, res.error.isEmpty() ? QStringLiteral("Decode failed") : res.error);
            return;
        }
        auto entry = std::make_shared<ThumbEntry>();
        entry->key = key;
        entry->color = QPixmap::fromImage(res.colorImage);
        entry->bw = QPixmap::fromImage(res.bwImage);
        if (entry->color.isNull() || entry->bw.isNull()) {
            storeFailure(key, QStringLiteral("Pixmap conversion failed"));
            return;
        }
        entry->failed = false;
        entry->camera = res.camera;
        entry->iso = res.iso;
        entry->rebateLeft = res.rebateLeft.isEmpty() ? QStringLiteral("CUTTING FLOOR · SAFETY FILM") : res.rebateLeft;
        entry->fullWidth = res.fullWidth;
        entry->fullHeight = res.fullHeight;
        entry->orientation = res.orientation;
        const qint64 bytes = static_cast<qint64>(entry->color.width()) * entry->color.height() * 4
                             + static_cast<qint64>(entry->bw.width()) * entry->bw.height() * 4;
        entry->costKb = static_cast<int>(bytes / 1024) + 1;
        insertEntry(entry);
    }

    void storeFailure(const QString& key, const QString& error)
    {
        auto entry = std::make_shared<ThumbEntry>();
        entry->key = key;
        entry->failed = true;
        entry->error = error;
        entry->rebateLeft = QStringLiteral("CUTTING FLOOR · SAFETY FILM");
        entry->costKb = 1;
        insertEntry(entry);
    }

    QPixmap scaledPixmap(const QString& key, const QPixmap& src, const QSize& target,
                         ContactSheetWidget::SheetMode mode)
    {
        if (src.isNull() || target.isEmpty())
            return {};
        const QString cacheKey = key + QLatin1Char('|') + (mode == ContactSheetWidget::SheetMode::BlackWhite ? QLatin1Char('1') : QLatin1Char('0'))
                                 + QLatin1Char('|') + QString::number(target.width()) + QLatin1Char('x')
                                 + QString::number(target.height());
        auto it = scaledCache.find(cacheKey);
        if (it != scaledCache.end()) {
            scaledLru.splice(scaledLru.begin(), scaledLru, it.value().lruIt);
            return it.value().pm;
        }
        const qreal dpr = src.devicePixelRatio() > 0.0 ? src.devicePixelRatio() : 1.0;
        const QSize physical(std::max(1, static_cast<int>(std::lround(target.width() * dpr))),
                             std::max(1, static_cast<int>(std::lround(target.height() * dpr))));
        QPixmap scaled = src.scaled(physical, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        if (scaled.isNull())
            return {};
        scaled.setDevicePixelRatio(dpr);
        ScaledEntry entry;
        entry.pm = scaled;
        entry.costKb = static_cast<int>((static_cast<qint64>(physical.width()) * physical.height() * 4) / 1024) + 1;
        scaledLru.push_front(cacheKey);
        entry.lruIt = scaledLru.begin();
        scaledCostKb += entry.costKb;
        scaledCache.insert(cacheKey, entry);
        while (!scaledLru.empty() && (scaledCostKb > kMaxScaledKb || scaledCache.size() > kMaxScaledEntries)) {
            const QString backKey = scaledLru.back();
            auto old = scaledCache.find(backKey);
            if (old != scaledCache.end()) {
                scaledCostKb -= old.value().costKb;
                scaledCache.erase(old);
            }
            scaledLru.pop_back();
        }
        return scaled;
    }

    // ----- thumbnail scheduler -------------------------------------------

    void pump()
    {
        QList<Request> desired;
        QSet<QString> desiredKeys;

        const int rows = rowCount();
        if (rows > 0) {
            QScrollBar* vb = vbar();
            const int sy = vb->value();
            const int vh = q->viewport()->height();
            const int firstVisRow = std::clamp((sy - kPadTop) / rowPitch, 0, rows - 1);
            const int lastVisRow = std::clamp((sy + vh - kPadTop) / rowPitch, 0, rows - 1);

            auto addRow = [&](int visRow) {
                if (visRow < 0 || visRow >= rows)
                    return;
                for (int c = 0; c < columns; ++c) {
                    const int visIdx = visRow * columns + c;
                    if (visIdx >= visibleRows.size())
                        break;
                    const int orig = visibleRows.at(visIdx);
                    const QString& key = keys.at(orig);
                    if (desiredKeys.contains(key) || cache.contains(key))
                        continue;
                    desiredKeys.insert(key);
                    desired.append(Request{key, items.at(orig).path});
                }
            };

            // Focus row first when it is on screen, then visible rows, then ±1.
            if (currentRow >= 0 && isRowVisible(currentRow)) {
                const int focusVisRow = rowToVisible.at(currentRow) / columns;
                if (focusVisRow >= firstVisRow && focusVisRow <= lastVisRow)
                    addRow(focusVisRow);
            }
            for (int r = firstVisRow; r <= lastVisRow; ++r)
                addRow(r);
            addRow(firstVisRow - 1);
            addRow(lastVisRow + 1);
        }

        // Cancel launched jobs that are no longer wanted. They still count as
        // in-flight until their (fast) completion arrives.
        for (auto it = activeTokens.begin(); it != activeTokens.end(); ++it) {
            if (!desiredKeys.contains(it.key()))
                it.value()->cancelled.store(true, std::memory_order_relaxed);
        }

        pending.clear();
        for (const Request& req : desired) {
            if (requestedKeys.contains(req.key))
                continue;
            pending.append(req);
        }

        while (inFlight < kMaxInFlight && !pending.isEmpty()) {
            const Request req = pending.takeFirst();
            if (cache.contains(req.key) || requestedKeys.contains(req.key))
                continue;
            auto token = std::make_shared<JobToken>();
            requestedKeys.insert(req.key);
            activeTokens.insert(req.key, token);
            ++inFlight;
            launchDecode(req.key, req.path, token);
        }
    }

    void launchDecode(const QString& key, const QString& path, const std::shared_ptr<JobToken>& token);

    void handleResult(quint64 gen, const QString& key, const std::shared_ptr<JobToken>& token, DecodeResult&& res)
    {
        if (gen != generation)
            return;
        inFlight = std::max(0, inFlight - 1);
        requestedKeys.remove(key);
        auto it = activeTokens.find(key);
        if (it != activeTokens.end() && it.value() == token)
            activeTokens.erase(it);

        bool stored = false;
        if (res.ok) {
            storeSuccess(key, res);
            stored = true;
        } else if (!res.cancelled) {
            storeFailure(key, res.error);
            stored = true;
        }
        if (stored) {
            if (hoverRow >= 0 && hoverRow < items.size() && keys.at(hoverRow) == key)
                updateTooltip();
            q->viewport()->update();
        }
        pump();
    }

    // ----- hover / tooltip ------------------------------------------------

    QString statusTextForRow(int origRow)
    {
        if (origRow < 0 || origRow >= items.size())
            return {};
        const ContactSheetItem& item = items.at(origRow);
        QStringList parts;
        parts.append(item.fileName.isEmpty() ? item.path : item.fileName);
        const ThumbEntry* entry = lookupEntry(keys.at(origRow));
        if (!entry)
            return parts.join(QStringLiteral(" · "));
        if (entry->failed) {
            parts.append(QStringLiteral("unreadable"));
            return parts.join(QStringLiteral(" · "));
        }
        if (entry->fullWidth > 0 && entry->fullHeight > 0)
            parts.append(QStringLiteral("%1 × %2").arg(entry->fullWidth).arg(entry->fullHeight));
        if (!entry->camera.isEmpty())
            parts.append(entry->camera);
        if (!entry->iso.isEmpty())
            parts.append(entry->iso);
        return parts.join(QStringLiteral(" · "));
    }

    void updateTooltip()
    {
        const QString tip = hoverRow >= 0 ? statusTextForRow(hoverRow) : QString();
        QWidget* vp = q->viewport();
        vp->setToolTip(tip);
        if (tip.isEmpty())
            QToolTip::hideText();
    }

    QRect hoverDirtyRect() const
    {
        const int vh = q->viewport()->height();
        const int band = std::min(vh, 70);
        return QRect(0, std::max(0, vh - band), q->viewport()->width(), band);
    }

    QRect rowVisualRect(int origRow) const
    {
        if (!isRowVisible(origRow))
            return {};
        const int vis = rowToVisible.at(origRow);
        const int r = vis / columns;
        const int top = kPadTop + r * rowPitch - scrollY();
        return QRect(0, top, q->viewport()->width(), stripH);
    }

    void updateHover(int row)
    {
        if (row == hoverRow)
            return;
        const int old = hoverRow;
        hoverRow = row;
        QRect dirty = hoverDirtyRect();
        if (old >= 0)
            dirty = dirty.united(rowVisualRect(old));
        if (row >= 0)
            dirty = dirty.united(rowVisualRect(row));
        if (!dirty.isEmpty())
            q->viewport()->update(dirty);
        updateTooltip();
    }

    // ----- events ---------------------------------------------------------

    void onScrolled()
    {
        if (mouseInside) {
            const int row = hitTestRow(lastMousePos);
            if (row != hoverRow)
                updateHover(row);
        }
        q->viewport()->update();
        pump();
    }

    void onViewportResize()
    {
        updateLayout();
        if (mouseInside) {
            const int row = hitTestRow(lastMousePos);
            if (row != hoverRow)
                updateHover(row);
        }
        if (currentRow >= 0 && isRowVisible(currentRow) && !rowIntersectsViewport(currentRow))
            ensureRowVisible(currentRow);
        pump();
        q->viewport()->update();
    }

    int hitTestRow(const QPoint& pos) const
    {
        if (visibleRows.isEmpty() || columns <= 0)
            return -1;
        if (pos.x() < stripX || pos.x() >= stripX + stripWidth)
            return -1;
        const int cy = pos.y() + scrollY();
        if (cy < kPadTop)
            return -1;
        const int rel = cy - kPadTop;
        const int rowIdx = rel / rowPitch;
        const int within = rel % rowPitch;
        if (rowIdx < 0 || rowIdx >= rowCount())
            return -1;
        if (within >= stripH)
            return -1;
        int col = -1;
        for (int c = 0; c < columns; ++c) {
            int left = 0;
            int width = 0;
            cellBounds(c, left, width);
            if (pos.x() >= left && pos.x() < left + width) {
                col = c;
                break;
            }
        }
        if (col < 0)
            return -1;
        const int visIdx = rowIdx * columns + col;
        if (visIdx < 0 || visIdx >= visibleRows.size())
            return -1;
        return visibleRows.at(visIdx);
    }

    bool focusRowByUser(int row)
    {
        if (row < 0 || row == currentRow)
            return false;
        currentRow = row;
        q->viewport()->update();
        emit q->currentRowChanged(row);
        return true;
    }

    bool mousePress(QMouseEvent* event)
    {
        const QPoint pos = event->position().toPoint();
        if (event->button() == Qt::LeftButton) {
            q->setFocus(Qt::MouseFocusReason);
            const int row = hitTestRow(pos);
            if (row >= 0) {
                focusRowByUser(row);
                pump();
            }
            return true;
        }
        if (event->button() == Qt::RightButton) {
            q->setFocus(Qt::MouseFocusReason);
            const int row = hitTestRow(pos);
            if (row >= 0) {
                focusRowByUser(row);
                pump();
                emit q->contextMenuRequested(row, event->globalPosition().toPoint());
            }
            return true;
        }
        return false;
    }

    bool mouseDoubleClick(QMouseEvent* event)
    {
        if (event->button() != Qt::LeftButton)
            return false;
        q->setFocus(Qt::MouseFocusReason);
        const int row = hitTestRow(event->position().toPoint());
        if (row >= 0) {
            focusRowByUser(row);
            pump();
            emit q->rowActivated(row);
        }
        return true;
    }

    bool mouseMove(QMouseEvent* event)
    {
        lastMousePos = event->position().toPoint();
        mouseInside = true;
        updateHover(hitTestRow(lastMousePos));
        return true;
    }

    void mouseLeave()
    {
        mouseInside = false;
        updateHover(-1);
    }

    bool handleWheel(QWheelEvent* event)
    {
        if (!(event->modifiers() & Qt::ControlModifier)) {
            // Route vertical wheel scrolling through the native scroll bar so
            // it follows the platform/QSS wheel step exactly.
            QScrollBar* vb = vbar();
            if (vb) {
                if (event->angleDelta().y() == 0 && event->pixelDelta().y() != 0)
                    vb->setValue(vb->value() - event->pixelDelta().y());
                else if (event->angleDelta().y() != 0)
                    QCoreApplication::sendEvent(vb, event);
            }
            return true;
        }
        const int dy = event->angleDelta().y();
        if (dy != 0) {
            wheelRemainder += dy;
            while (wheelRemainder >= 120) {
                wheelRemainder -= 120;
                stepColumns(1);
            }
            while (wheelRemainder <= -120) {
                wheelRemainder += 120;
                stepColumns(-1);
            }
        }
        event->accept();
        return true;
    }

    void stepColumns(int direction)
    {
        int idx = 0;
        for (int i = 0; i < 4; ++i) {
            if (kColumnOptions[i] == columns) {
                idx = i;
                break;
            }
        }
        int next = (idx + (direction >= 0 ? 1 : -1)) % 4;
        if (next < 0)
            next += 4;
        q->setColumns(kColumnOptions[next]);
    }

    // ----- painting -------------------------------------------------------

    void paint()
    {
        QPainter p(q->viewport());
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setRenderHint(QPainter::TextAntialiasing, true);
        const QRect vpRect = q->viewport()->rect();
        p.fillRect(vpRect, QColor(0x00, 0x00, 0x00));

        if (items.isEmpty() || visibleRows.isEmpty()) {
            paintEmpty(p);
            return;
        }

        const int sy = scrollY();
        const int rows = rowCount();
        const int firstRow = std::max(0, std::min(rows - 1, (sy - kPadTop) / rowPitch - 1));
        const int lastRow = std::min(rows - 1, std::max(0, (sy + vpRect.height() - kPadTop) / rowPitch + 1));
        for (int r = firstRow; r <= lastRow; ++r)
            paintRow(p, r, sy);

        if (hoverRow >= 0 && hoverRow < items.size())
            paintStatus(p);
    }

    void paintEmpty(QPainter& p)
    {
        QString msg;
        if (items.isEmpty())
            msg = QStringLiteral("No photos in this folder");
        else if (filterMode == ContactSheetWidget::FilterMode::Picks && visibleRows.isEmpty())
            msg = QStringLiteral("No picks yet — press P on a frame to mark it");
        else
            return;
        p.setFont(emptyFont.font);
        p.setPen(QColor(0xA8, 0xA8, 0xA8));
        p.drawText(q->viewport()->rect(), Qt::AlignCenter, msg);
    }

    void paintRow(QPainter& p, int visRow, int sy)
    {
        const int rowTop = kPadTop + visRow * rowPitch - sy;
        if (rowTop + stripH < 0 || rowTop > q->viewport()->height())
            return;

        const QRect strip(stripX, rowTop, stripWidth, stripH);
        p.fillRect(strip, QColor(0x0D, 0x0D, 0x0D));
        p.fillRect(stripX, rowTop, stripWidth, 1, QColor(0x1B, 0x1B, 0x1B));
        p.fillRect(stripX, rowTop + stripH - 1, stripWidth, 1, QColor(0x1B, 0x1B, 0x1B));

        // Sprocket perforations along the full strip (4 per cell slot).
        p.setPen(QPen(QColor(0x22, 0x22, 0x22), 1.0));
        p.setBrush(QColor(0x00, 0x00, 0x00));
        const double topCy = rowTop + kTopBand * 0.5;
        const double botCy = rowTop + stripH - kBottomBand * 0.5;
        for (int c = 0; c < columns; ++c) {
            int left = 0;
            int width = 0;
            cellBounds(c, left, width);
            for (int k = 0; k < 4; ++k) {
                const double cx = left + (k + 0.5) * width / 4.0;
                p.drawRoundedRect(QRectF(cx - 5.0, topCy - 3.5, 10.0, 7.0), 1.5, 1.5);
                p.drawRoundedRect(QRectF(cx - 5.0, botCy - 3.5, 10.0, 7.0), 1.5, 1.5);
            }
        }
        p.setBrush(Qt::NoBrush);

        const int gateY = rowTop + kTopBand + kIndexLine + kGateGap;
        for (int c = 0; c < columns; ++c) {
            const int visIdx = visRow * columns + c;
            if (visIdx >= visibleRows.size())
                break;
            paintCell(p, visibleRows.at(visIdx), rowTop, gateY, c);
        }
    }

    void paintCell(QPainter& p, int orig, int rowTop, int gateY, int col)
    {
        const ContactSheetItem& item = items.at(orig);
        const ThumbEntry* entry = lookupEntry(keys.at(orig));

        int cellLeft = 0;
        int cellW = 0;
        cellBounds(col, cellLeft, cellW);
        const int gateW = std::max(1, cellW - 2 * kSideMargin);
        const int gateX = cellLeft + std::max(0, (cellW - gateW) / 2);
        const QRect gate(gateX, gateY, gateW, gateH);
        p.fillRect(gate, QColor(0x00, 0x00, 0x00));

        QRect imgRect = gate;
        if (entry && !entry->failed && !entry->color.isNull()) {
            const int sw = entry->color.width();
            const int sh = entry->color.height();
            if (sw > 0 && sh > 0) {
                const double scale = std::min(static_cast<double>(gate.width()) / sw,
                                              static_cast<double>(gate.height()) / sh);
                int iw = std::max(1, static_cast<int>(std::lround(sw * scale)));
                int ih = std::max(1, static_cast<int>(std::lround(sh * scale)));
                iw = std::min(iw, gate.width());
                ih = std::min(ih, gate.height());
                imgRect = QRect(gate.x() + (gate.width() - iw) / 2, gate.y() + (gate.height() - ih) / 2, iw, ih);
                const QPixmap& px = sheetMode == ContactSheetWidget::SheetMode::BlackWhite ? entry->bw : entry->color;
                if (!px.isNull()) {
                    const QPixmap scaled = scaledPixmap(keys.at(orig), px, imgRect.size(), sheetMode);
                    if (!scaled.isNull())
                        p.drawPixmap(imgRect.topLeft(), scaled);
                    else
                        p.drawPixmap(imgRect, px);
                }
                drawImageFrame(p, imgRect);
            }
        } else if (entry && entry->failed) {
            const int inset = 8;
            const int availW = std::max(1, gate.width() - 2 * inset);
            const int availH = std::max(1, gate.height() - 2 * inset);
            int pw = availW;
            int ph = std::max(1, static_cast<int>(std::lround(pw * 2.0 / 3.0)));
            if (ph > availH) {
                ph = availH;
                pw = std::max(1, static_cast<int>(std::lround(ph * 1.5)));
            }
            imgRect = QRect(gate.x() + (gate.width() - pw) / 2, gate.y() + (gate.height() - ph) / 2, pw, ph);
            p.fillRect(imgRect, QColor(0x06, 0x06, 0x06));
            p.setPen(QPen(QColor(0x1F, 0x1F, 0x1F), 1.0));
            p.setBrush(Qt::NoBrush);
            p.drawRect(imgRect.adjusted(0, 0, -1, -1));
            p.setFont(indexFont.font);
            p.setPen(QColor(0x5E, 0x5E, 0x5E));
            p.drawText(imgRect, Qt::AlignCenter, QStringLiteral("!"));
        }

        // Frame number + shortened filename on the index line above the gate.
        const int indexTop = rowTop + kTopBand;
        const QString num = QStringLiteral("%1").arg(orig + 1, 2, 10, QLatin1Char('0'));
        p.setFont(indexFont.font);
        p.setPen(QColor(0xB8, 0xB8, 0xB8));
        const QRect indexRect(gate.x(), indexTop, gate.width(), kIndexLine);
        p.drawText(indexRect, Qt::AlignLeft | Qt::AlignVCenter, num);
        const int numW = indexFont.metrics.horizontalAdvance(num);

        const int dotReserve = item.edited ? 11 : 0;
        if (item.edited) {
            const double cx = gate.x() + gate.width() - 4.0;
            const double cy = indexTop + kIndexLine * 0.5;
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(0xC8, 0xC8, 0xC8));
            p.drawEllipse(QPointF(cx, cy), 2.0, 2.0);
            p.setBrush(Qt::NoBrush);
        }

        const int fnLeft = gate.x() + numW + 8;
        const int fnRight = gate.x() + gate.width() - dotReserve;
        if (fnRight - fnLeft > 6) {
            const QString fileName = item.fileName.isEmpty() ? item.path : item.fileName;
            const QString elided = fileFont.metrics.elidedText(fileName, Qt::ElideMiddle, fnRight - fnLeft);
            p.setFont(fileFont.font);
            p.setPen(QColor(0x6A, 0x6A, 0x6A));
            p.drawText(QRect(fnLeft, indexTop, fnRight - fnLeft, kIndexLine),
                       Qt::AlignRight | Qt::AlignVCenter, elided);
        }

        // Rebate text below the gate.
        const int rebateTop = gateY + gateH;
        const QString leftText = (entry && !entry->failed && !entry->rebateLeft.isEmpty())
                                     ? entry->rebateLeft
                                     : QStringLiteral("CUTTING FLOOR · SAFETY FILM");
        const int leftMax = gate.width() - rightRebateWidth - 10;
        if (leftMax > 8) {
            const QString elided = rebateFont.metrics.elidedText(leftText, Qt::ElideRight, leftMax);
            p.setFont(rebateFont.font);
            p.setPen(QColor(0x68, 0x68, 0x68));
            p.drawText(QRect(gate.x(), rebateTop, leftMax, kRebateLine),
                       Qt::AlignLeft | Qt::AlignVCenter, elided);
        }
        if (gate.width() > rightRebateWidth + 6) {
            p.setFont(rebateFont.font);
            p.setPen(QColor(0x55, 0x55, 0x55));
            p.drawText(QRect(gate.x(), rebateTop, gate.width(), kRebateLine),
                       Qt::AlignRight | Qt::AlignVCenter, rightRebate);
        }

        // Wax-pencil pick ring (drawn after print so it overlays the rebate).
        if (picks.contains(item.path))
            drawWaxRing(p, imgRect, item.path.isEmpty() ? item.fileName : item.path);

        // Focus / hover brackets on top of everything.
        if (orig == currentRow) {
            drawBrackets(p, gate, QColor(0xEA, 0xEA, 0xEA), 2.0, 11.0);
        } else if (orig == hoverRow) {
            drawBrackets(p, gate, QColor(0x5E, 0x5E, 0x5E), 1.0, 11.0);
        }
    }

    void drawImageFrame(QPainter& p, const QRect& r)
    {
        const QColor c(0x2A, 0x2A, 0x2A);
        p.fillRect(r.x(), r.y(), r.width(), 1, c);
        p.fillRect(r.x(), r.y() + r.height() - 1, r.width(), 1, c);
        p.fillRect(r.x(), r.y(), 1, r.height(), c);
        p.fillRect(r.x() + r.width() - 1, r.y(), 1, r.height(), c);
    }

    void drawBrackets(QPainter& p, const QRect& gate, const QColor& color, double penWidth, double len)
    {
        QRectF br = QRectF(gate).adjusted(-2.0, -2.0, 2.0, 2.0);
        const double l = br.left();
        const double t = br.top();
        const double r = br.right();
        const double b = br.bottom();
        const double L = std::min(len, std::min(br.width(), br.height()) * 0.5);
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(color, penWidth, Qt::SolidLine, Qt::FlatCap, Qt::MiterJoin));
        // top-left
        p.drawLine(QPointF(l, t), QPointF(l + L, t));
        p.drawLine(QPointF(l, t), QPointF(l, t + L));
        // top-right
        p.drawLine(QPointF(r, t), QPointF(r - L, t));
        p.drawLine(QPointF(r, t), QPointF(r, t + L));
        // bottom-right
        p.drawLine(QPointF(r, b), QPointF(r - L, b));
        p.drawLine(QPointF(r, b), QPointF(r, b - L));
        // bottom-left
        p.drawLine(QPointF(l, b), QPointF(l + L, b));
        p.drawLine(QPointF(l, b), QPointF(l, b - L));
    }

    void drawWaxRing(QPainter& p, const QRect& imgRect, const QString& seedText)
    {
        quint64 rng = fnv1a64(seedText);
        if (rng == 0)
            rng = 0x9E3779B97F4A7C15ULL;
        const double cx = imgRect.x() + imgRect.width() * 0.5;
        const double cy = imgRect.y() + imgRect.height() * 0.5;
        const double baseExpand = nextRange(rng, 4.2, 6.2);
        const double globalAngle = nextRange(rng, -0.012, 0.012);
        static const QColor colors[3] = {
            QColor(0xC9, 0x28, 0x20),
            QColor(0xD0, 0x2C, 0x22),
            QColor(0xD6, 0x33, 0x2A)
        };

        p.save();
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setBrush(Qt::NoBrush);
        for (int stroke = 0; stroke < 3; ++stroke) {
            double ex = baseExpand + nextRange(rng, -1.0, 1.1);
            if (ex < 3.0)
                ex = 3.0;
            const double l = imgRect.x() - ex + nextRange(rng, -0.7, 0.7);
            const double t = imgRect.y() - ex + nextRange(rng, -0.7, 0.7);
            const double r = imgRect.x() + imgRect.width() + ex + nextRange(rng, -0.7, 0.7);
            const double b = imgRect.y() + imgRect.height() + ex + nextRange(rng, -0.7, 0.7);
            const double angle = globalAngle + nextRange(rng, -0.012, 0.012);
            const double ca = std::cos(angle);
            const double sa = std::sin(angle);
            QPointF corners[4] = {QPointF(l, t), QPointF(r, t), QPointF(r, b), QPointF(l, b)};
            for (QPointF& pt : corners) {
                const double dx = pt.x() - cx;
                const double dy = pt.y() - cy;
                pt = QPointF(cx + dx * ca - dy * sa, cy + dx * sa + dy * ca);
            }

            QPainterPath path;
            for (int e = 0; e < 4; ++e) {
                const QPointF A = corners[e];
                const QPointF B = corners[(e + 1) % 4];
                const QPointF d = B - A;
                const double edgeLen = std::hypot(d.x(), d.y());
                if (edgeLen < 1.0)
                    continue;
                const QPointF dir = d / edgeLen;
                const QPointF perp(-dir.y(), dir.x());
                const double extA = nextRange(rng, 4.0, 8.0);
                const double extB = nextRange(rng, 4.0, 8.0);
                const double amp = nextRange(rng, 0.8, 1.8);
                const double phase = nextRange(rng, 0.0, 2.0 * kPi);
                const double freq = nextRange(rng, 1.0, 2.0);
                const int steps = std::max(3, static_cast<int>(edgeLen / 70.0) + 3);
                const QPointF start = A - dir * extA;
                const QPointF end = B + dir * extB;
                path.moveTo(start);
                for (int k = 1; k <= steps; ++k) {
                    const double tt = static_cast<double>(k) / steps;
                    QPointF pt = start + (end - start) * tt;
                    double off = amp * std::sin(tt * freq * kPi + phase) * std::sin(tt * kPi);
                    if (k > 0 && k < steps)
                        off += nextRange(rng, -0.35, 0.35);
                    path.lineTo(pt + perp * off);
                }
            }
            const double width = nextRange(rng, 2.2, 2.8);
            const int alpha = static_cast<int>(std::lround(nextRange(rng, 190.0, 235.0)));
            QColor col = colors[static_cast<int>(next01(rng) * 3.0) % 3];
            col.setAlpha(std::clamp(alpha, 190, 235));
            p.setPen(QPen(col, width, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            p.drawPath(path);
        }
        p.restore();
    }

    void paintStatus(QPainter& p)
    {
        const QString text = statusTextForRow(hoverRow);
        if (text.isEmpty())
            return;
        const int vw = q->viewport()->width();
        const int vh = q->viewport()->height();
        const int maxTextW = std::max(40, vw - 20 - 16);
        const QString shown = statusFont.metrics.elidedText(text, Qt::ElideRight, maxTextW);
        const int tw = statusFont.metrics.horizontalAdvance(shown);
        const int th = statusFont.metrics.height();
        const int boxW = std::min(vw - 2, tw + 16);
        const int boxH = th + 8;
        const QRect box(10, std::max(0, vh - 10 - boxH), boxW, boxH);
        p.fillRect(box, QColor(0x11, 0x11, 0x11, 240));
        p.setPen(QPen(QColor(0x33, 0x33, 0x33), 1.0));
        p.setBrush(Qt::NoBrush);
        p.drawRect(box.adjusted(0, 0, -1, -1));
        p.setFont(statusFont.font);
        p.setPen(QColor(0xE0, 0xE0, 0xE0));
        p.drawText(box.adjusted(8, 0, -8, 0), Qt::AlignLeft | Qt::AlignVCenter, shown);
    }
};

namespace {

class DecodeTask : public QRunnable {
public:
    DecodeTask(QPointer<ContactSheetWidget> guard, ContactSheetImpl* impl, quint64 generation,
               QString key, QString path, std::shared_ptr<JobToken> token)
        : m_guard(std::move(guard))
        , m_impl(impl)
        , m_generation(generation)
        , m_key(std::move(key))
        , m_path(std::move(path))
        , m_token(std::move(token))
    {
    }

    void run() override
    {
        DecodeResult res;
        if (m_token && m_token->cancelled.load(std::memory_order_relaxed)) {
            res.cancelled = true;
        } else {
            QString error;
            QImage img = cf::ImageIO::decodeScaled(m_path, kThumbDecodeDim, &error);
            if (img.isNull()) {
                res.error = error.isEmpty() ? QStringLiteral("Unreadable image") : error;
            } else if (m_token && m_token->cancelled.load(std::memory_order_relaxed)) {
                // Still finish cheap metadata-free result? No: drop work.
                res.cancelled = true;
            } else {
                int orientation = 1;
                const cf::ExifInfo exif = cf::ImageIO::readExif(m_path, &orientation);
                const QSize rawSize = QImageReader(m_path).size();
                if (rawSize.isValid() && !rawSize.isEmpty()) {
                    if (orientation >= 5 && orientation <= 8) {
                        res.fullWidth = rawSize.height();
                        res.fullHeight = rawSize.width();
                    } else {
                        res.fullWidth = rawSize.width();
                        res.fullHeight = rawSize.height();
                    }
                } else {
                    res.fullWidth = img.width();
                    res.fullHeight = img.height();
                }
                res.orientation = orientation;
                res.camera = exif.camera;
                res.iso = exif.iso;
                res.rebateLeft = buildRebateLeft(exif);

                const QImage color32 = img.format() == QImage::Format_RGB32
                                           ? img
                                           : img.convertToFormat(QImage::Format_RGB32);
                QImage bw = makeMonoImage(color32);
                if (color32.isNull() || bw.isNull()) {
                    res.error = QStringLiteral("Image conversion failed");
                } else {
                    res.colorImage = color32;
                    res.bwImage = bw;
                    res.ok = true;
                }
            }
        }

        QCoreApplication* app = QCoreApplication::instance();
        if (!app)
            return;
        QPointer<ContactSheetWidget> guard = m_guard;
        ContactSheetImpl* impl = m_impl;
        const quint64 gen = m_generation;
        const QString key = m_key;
        std::shared_ptr<JobToken> token = m_token;
        QMetaObject::invokeMethod(
            app,
            [guard, impl, gen, key, token, res = std::move(res)]() mutable {
                if (guard && impl)
                    impl->handleResult(gen, key, token, std::move(res));
            },
            Qt::QueuedConnection);
    }

private:
    QPointer<ContactSheetWidget> m_guard;
    ContactSheetImpl* m_impl;
    quint64 m_generation;
    QString m_key;
    QString m_path;
    std::shared_ptr<JobToken> m_token;
};

} // namespace

void ContactSheetImpl::launchDecode(const QString& key, const QString& path, const std::shared_ptr<JobToken>& token)
{
    pool->start(new DecodeTask(QPointer<ContactSheetWidget>(q), this, generation, key, path, token));
}

// ---------------------------------------------------------------------------
// ContactSheetWidget
// ---------------------------------------------------------------------------

ContactSheetWidget::ContactSheetWidget(QWidget* parent)
    : QAbstractScrollArea(parent)
    , d(new ContactSheetImpl(this))
{
    setFrameShape(QFrame::NoFrame);
    setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    setFocusPolicy(Qt::StrongFocus);
    setContextMenuPolicy(Qt::PreventContextMenu);
    setAttribute(Qt::WA_OpaquePaintEvent, true);

    QWidget* vp = viewport();
    vp->setAttribute(Qt::WA_OpaquePaintEvent, true);
    vp->setAutoFillBackground(false);
    vp->setMouseTracking(true);
    vp->setFocusPolicy(Qt::NoFocus);
    vp->setContextMenuPolicy(Qt::NoContextMenu);
    QPalette pal = vp->palette();
    pal.setColor(QPalette::Window, QColor(0x00, 0x00, 0x00));
    pal.setColor(QPalette::Base, QColor(0x00, 0x00, 0x00));
    vp->setPalette(pal);
    vp->installEventFilter(this);

    if (QScrollBar* vb = verticalScrollBar()) {
        vb->setSingleStep(32);
        connect(vb, &QScrollBar::valueChanged, this, [this](int) {
            if (d && !d->suppressScrollHandling)
                d->onScrolled();
        });
    }

    d->updateLayout();
    d->pump();
}

ContactSheetWidget::~ContactSheetWidget()
{
    if (d)
        d->shutdown();
}

bool ContactSheetWidget::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == viewport() && d) {
        switch (event->type()) {
        case QEvent::Paint:
            d->paint();
            return true;
        case QEvent::Resize:
            d->onViewportResize();
            return false;
        case QEvent::MouseButtonPress:
            return d->mousePress(static_cast<QMouseEvent*>(event));
        case QEvent::MouseButtonDblClick:
            return d->mouseDoubleClick(static_cast<QMouseEvent*>(event));
        case QEvent::MouseMove:
            return d->mouseMove(static_cast<QMouseEvent*>(event));
        case QEvent::Leave:
            d->mouseLeave();
            return false;
        case QEvent::Wheel:
            return d->handleWheel(static_cast<QWheelEvent*>(event));
        case QEvent::ContextMenu:
            return true;
        default:
            return false;
        }
    }
    return QAbstractScrollArea::eventFilter(watched, event);
}

void ContactSheetWidget::keyPressEvent(QKeyEvent* event)
{
    if (!d) {
        QAbstractScrollArea::keyPressEvent(event);
        return;
    }
    const int key = event->key();
    const Qt::KeyboardModifiers mods = event->modifiers();
    if (mods & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier)) {
        QAbstractScrollArea::keyPressEvent(event);
        return;
    }

    if (key == Qt::Key_Return || key == Qt::Key_Enter) {
        if (d->currentRow >= 0) {
            emit rowActivated(d->currentRow);
            event->accept();
            return;
        }
        QAbstractScrollArea::keyPressEvent(event);
        return;
    }

    const bool navKey = key == Qt::Key_Left || key == Qt::Key_Right || key == Qt::Key_Up
                        || key == Qt::Key_Down || key == Qt::Key_Home || key == Qt::Key_End
                        || key == Qt::Key_PageUp || key == Qt::Key_PageDown;
    if (!navKey) {
        QAbstractScrollArea::keyPressEvent(event);
        return;
    }

    const int n = static_cast<int>(d->visibleRows.size());
    if (n <= 0 || d->columns <= 0) {
        QAbstractScrollArea::keyPressEvent(event);
        return;
    }

    const int cols = d->columns;
    const int pos = d->currentRow >= 0 && d->isRowVisible(d->currentRow) ? d->rowToVisible.at(d->currentRow) : -1;
    int target = -1;

    if (pos < 0) {
        switch (key) {
        case Qt::Key_Right:
        case Qt::Key_Down:
        case Qt::Key_Home:
        case Qt::Key_PageDown:
            target = 0;
            break;
        case Qt::Key_Left:
        case Qt::Key_Up:
        case Qt::Key_End:
        case Qt::Key_PageUp:
            target = n - 1;
            break;
        default:
            break;
        }
    } else {
        const int row = pos / cols;
        const int col = pos % cols;
        const int totalRows = (n + cols - 1) / cols;
        const int vh = viewport()->height();
        const int pageRows = std::max(1, vh / std::max(1, d->rowPitch));
        auto rowColTarget = [&](int r) {
            r = std::clamp(r, 0, totalRows - 1);
            int t = r * cols + col;
            if (t >= n)
                t = n - 1;
            return t;
        };
        switch (key) {
        case Qt::Key_Left:
            target = std::max(0, pos - 1);
            break;
        case Qt::Key_Right:
            target = std::min(n - 1, pos + 1);
            break;
        case Qt::Key_Up:
            target = rowColTarget(row - 1);
            break;
        case Qt::Key_Down:
            target = rowColTarget(row + 1);
            break;
        case Qt::Key_Home:
            target = 0;
            break;
        case Qt::Key_End:
            target = n - 1;
            break;
        case Qt::Key_PageUp:
            target = rowColTarget(row - pageRows);
            break;
        case Qt::Key_PageDown:
            target = rowColTarget(row + pageRows);
            break;
        default:
            break;
        }
    }

    if (target < 0 || target >= n) {
        QAbstractScrollArea::keyPressEvent(event);
        return;
    }

    event->accept();
    const int orig = d->visibleRows.at(target);
    if (orig != d->currentRow) {
        d->currentRow = orig;
        d->ensureRowVisible(orig);
        d->pump();
        viewport()->update();
        emit currentRowChanged(orig);
    }
}

void ContactSheetWidget::setItems(const QList<ContactSheetItem>& items, int currentRow)
{
    if (!d)
        return;
    ++d->generation;
    for (auto it = d->activeTokens.begin(); it != d->activeTokens.end(); ++it)
        it.value()->cancelled.store(true, std::memory_order_relaxed);
    d->activeTokens.clear();
    d->pending.clear();
    d->requestedKeys.clear();
    d->inFlight = 0;
    if (d->pool)
        d->pool->clear();

    d->items = items;
    for (ContactSheetItem& item : d->items)
        item.edited = item.edited || d->editedPaths.contains(item.path);
    d->keys.clear();
    d->keys.reserve(d->items.size());
    for (const ContactSheetItem& item : d->items)
        d->keys.append(makeThumbKey(item.path));

    d->rebuildVisible();
    int row = currentRow;
    if (d->items.isEmpty() || row < 0)
        row = -1;
    else {
        if (row >= d->items.size())
            row = static_cast<int>(d->items.size()) - 1;
        if (!d->isRowVisible(row))
            row = -1;
    }
    d->currentRow = row;
    d->hoverRow = -1;
    d->mouseInside = false;
    d->wheelRemainder = 0;
    d->updateTooltip();

    d->updateLayout();
    d->suppressScrollHandling = true;
    d->vbar()->setValue(0);
    d->suppressScrollHandling = false;
    if (d->currentRow >= 0)
        d->centerOnRow(d->currentRow);
    d->pump();
    viewport()->update();
}

int ContactSheetWidget::count() const
{
    return d ? static_cast<int>(d->items.size()) : 0;
}

int ContactSheetWidget::visibleCount() const
{
    return d ? static_cast<int>(d->visibleRows.size()) : 0;
}

QList<int> ContactSheetWidget::visibleRows() const
{
    QList<int> out;
    if (!d)
        return out;
    out.reserve(d->visibleRows.size());
    for (const int r : d->visibleRows)
        out.append(r);
    return out;
}

int ContactSheetWidget::currentRow() const
{
    return d ? d->currentRow : -1;
}

QString ContactSheetWidget::currentPath() const
{
    if (!d || d->currentRow < 0 || d->currentRow >= d->items.size())
        return {};
    return d->items.at(d->currentRow).path;
}

void ContactSheetWidget::setCurrentRow(int row, bool scrollToIt)
{
    if (!d)
        return;
    int r = row;
    if (r < 0 || r >= d->items.size() || !d->isRowVisible(r))
        r = -1;
    d->currentRow = r;
    if (r >= 0 && scrollToIt)
        d->centerOnRow(r);
    d->pump();
    viewport()->update();
}

void ContactSheetWidget::setPicks(const QSet<QString>& picks)
{
    if (!d)
        return;
    d->picks = picks;
    d->refreshVisibility(false);
}

QSet<QString> ContactSheetWidget::picks() const
{
    return d ? d->picks : QSet<QString>();
}

bool ContactSheetWidget::togglePickAt(int row)
{
    if (!d || row < 0 || row >= d->items.size())
        return false;
    const QString path = d->items.at(row).path;
    const bool picked = !d->picks.contains(path);
    if (picked)
        d->picks.insert(path);
    else
        d->picks.remove(path);
    d->refreshVisibility(false);
    emit pickToggled(path, picked);
    return picked;
}

void ContactSheetWidget::setPickForPath(const QString& path, bool picked)
{
    if (!d)
        return;
    const bool had = d->picks.contains(path);
    if (picked == had)
        return;
    if (picked)
        d->picks.insert(path);
    else
        d->picks.remove(path);
    d->refreshVisibility(false);
}

void ContactSheetWidget::setColumns(int columns)
{
    if (!d)
        return;
    const int snapped = snapColumns(columns);
    if (snapped == d->columns)
        return;
    d->columns = snapped;
    d->updateLayout();
    if (d->currentRow >= 0 && d->isRowVisible(d->currentRow))
        d->centerOnRow(d->currentRow);
    d->pump();
    viewport()->update();
    emit columnsChanged(d->columns);
}

int ContactSheetWidget::columns() const
{
    return d ? d->columns : kDefaultColumns;
}

void ContactSheetWidget::setFilterMode(FilterMode mode)
{
    if (!d || d->filterMode == mode)
        return;
    d->filterMode = mode;
    d->refreshVisibility(true);
}

ContactSheetWidget::FilterMode ContactSheetWidget::filterMode() const
{
    return d ? d->filterMode : FilterMode::All;
}

void ContactSheetWidget::setSheetMode(SheetMode mode)
{
    if (!d || d->sheetMode == mode)
        return;
    d->sheetMode = mode;
    viewport()->update();
}

ContactSheetWidget::SheetMode ContactSheetWidget::sheetMode() const
{
    return d ? d->sheetMode : SheetMode::Color;
}

void ContactSheetWidget::setEditedPaths(const QSet<QString>& editedPaths)
{
    if (!d)
        return;
    d->editedPaths = editedPaths;
    for (ContactSheetItem& item : d->items)
        item.edited = editedPaths.contains(item.path);
    viewport()->update();
}

void ContactSheetWidget::updateItemEdited(const QString& path, bool edited)
{
    if (!d)
        return;
    if (edited)
        d->editedPaths.insert(path);
    else
        d->editedPaths.remove(path);
    bool changed = false;
    for (ContactSheetItem& item : d->items) {
        if (item.path == path && item.edited != edited) {
            item.edited = edited;
            changed = true;
        }
    }
    if (changed)
        viewport()->update();
}

QPoint ContactSheetWidget::cellCenterGlobal(int row) const
{
    if (!d)
        return {};
    if (row >= 0 && row < d->items.size() && d->isRowVisible(row)) {
        const int vis = d->rowToVisible.at(row);
        const int r = vis / d->columns;
        const int c = vis % d->columns;
        int left = 0;
        int width = 0;
        d->cellBounds(c, left, width);
        const int gateW = std::max(1, width - 2 * kSideMargin);
        const int gateX = left + std::max(0, (width - gateW) / 2);
        const int rowTop = kPadTop + r * d->rowPitch - d->scrollY();
        const int gateY = rowTop + kTopBand + kIndexLine + kGateGap;
        return viewport()->mapToGlobal(QPoint(gateX + gateW / 2, gateY + d->gateH / 2));
    }
    return viewport()->mapToGlobal(viewport()->rect().center());
}
