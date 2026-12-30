// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/contactsheetwidget.h"

#include "engine/imageio.h"
#include "ui/touchutils.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QFocusEvent>
#include <QFontDatabase>
#include <QFontMetrics>
#include <QHash>
#include <QHideEvent>
#include <QImageReader>
#include <QKeyEvent>
#include <QMetaObject>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QPointer>
#include <QRunnable>
#include <QScroller>
#include <QScrollBar>
#include <QSet>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <QToolTip>
#include <QTouchEvent>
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
// Film strip geometry (logical px; tuned so 3+ complete rows fit at 1920x1080
// for COLS 5/6 while COLS 8 stays compact).
constexpr int kRowGap = 8;          // pure #000000 table between strips
constexpr int kFilmEdge = 1;        // understated 1 px strip edges
constexpr int kIndexLine = 17;      // upper metadata band
// Vertical breathing room between perforation, metadata text and photo edge.
constexpr int kGateGap = 3;
constexpr int kRebateGap = 3;
constexpr int kRebateLine = 17;     // lower metadata band
constexpr int kTextPadX = 4;        // text inset from photo/content edges

constexpr int kDefaultColumns = 5;
constexpr int kColumnOptions[4] = {4, 5, 6, 8};

constexpr int kThumbDecodeDim = 480;
constexpr int kMaxInFlight = 12;
constexpr int kMaxCacheKb = 96 * 1024;
constexpr int kMaxCacheEntries = 350;
constexpr int kMaxScaledKb = 24 * 1024;
constexpr int kMaxScaledEntries = 300;

constexpr int kPreviewDecodeDim = 1920;
constexpr int kMaxPreviewInFlight = 4;
constexpr int kMaxPreviewCacheKb = 48 * 1024;
constexpr int kMaxPreviewEntries = 4;

constexpr double kPi = 3.14159265358979323846;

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
                            return kb <= (17LL * 1024 * 1024); // <= 16 GiB class
                    }
                }
            }
        }
        return true;
    }();
    return low;
}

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

int frameGapForColumns(int columns)
{
    switch (columns) {
    case 4: return 14;
    case 5: return 12;
    case 6: return 10;
    default: return 8;
    }
}

int perfBandHeightForColumns(int columns)
{
    return columns >= 8 ? 15 : 16;
}

int sprocketHoleWidth(int columns)
{
    return columns >= 8 ? 7 : 8;
}

int sprocketHoleHeight(int columns)
{
    return columns >= 8 ? 9 : 10;
}

// Coarse aspect class for the folder's film-slot preference: 1 = 4:3,
// 2 = 3:2, 0 = unknown/extreme. Portrait images keep the same long/short ratio.
int aspectClassForSize(int width, int height)
{
    if (width <= 0 || height <= 0)
        return 0;
    const double longSide = std::max(width, height);
    const double shortSide = std::min(width, height);
    if (shortSide <= 0.0)
        return 0;
    const double ratio = longSide / shortSide;
    if (ratio < 1.15 || ratio > 2.1)
        return 0;
    return ratio <= 1.40 ? 1 : 2;
}

QFont makeMonoFont(int pixelSize, QFont::Weight weight)
{
    QFont f;
    f.setFamilies({QStringLiteral("Noto Sans Mono"), QStringLiteral("JetBrains Mono"),
                   QStringLiteral("DejaVu Sans Mono"), QStringLiteral("monospace")});
    f.setPixelSize(pixelSize);
    f.setWeight(weight);
    f.setStyleHint(QFont::Monospace);
    f.setFixedPitch(true);
    f.setHintingPreference(QFont::PreferFullHinting);
    return f;
}

QFont makeUiFont(int pixelSize, QFont::Weight weight = QFont::Normal)
{
    QFont f;
    f.setPixelSize(pixelSize);
    f.setWeight(weight);
    f.setHintingPreference(QFont::PreferFullHinting);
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

// Integer-positioned baseline + text helpers keep QPainter text crisp.
int baselineFor(const QRect& rect, const QFontMetrics& fm)
{
    return rect.y() + std::max(0, (rect.height() - fm.height()) / 2) + fm.ascent();
}

void drawTextLeftVC(QPainter& p, const QRect& rect, const QFontMetrics& fm, const QColor& color, const QString& text)
{
    p.setPen(color);
    p.drawText(QPoint(rect.x(), baselineFor(rect, fm)), text);
}

void drawTextRightVC(QPainter& p, const QRect& rect, const QFontMetrics& fm, const QColor& color, const QString& text)
{
    p.setPen(color);
    const int x = rect.x() + std::max(0, rect.width() - fm.horizontalAdvance(text));
    p.drawText(QPoint(x, baselineFor(rect, fm)), text);
}

void drawTextCenterVC(QPainter& p, const QRect& rect, const QFontMetrics& fm, const QColor& color, const QString& text)
{
    p.setPen(color);
    const int x = rect.x() + std::max(0, (rect.width() - fm.horizontalAdvance(text)) / 2);
    p.drawText(QPoint(x, baselineFor(rect, fm)), text);
}

// Mixed-colour text pieces sharing one baseline (camera model in Kodak
// yellow, every other EXIF parameter and separator in neutral light grey).
struct TextPiece {
    QString text;
    QColor color;
};

const QColor kCameraYellow(0xFF, 0xB8, 0x00);
const QColor kInfoNeutral(0xC0, 0xC0, 0xC0);

void drawPiecesLeftVC(QPainter& p, const QRect& rect, const QFontMetrics& fm,
                      const QList<TextPiece>& pieces,
                      Qt::TextElideMode elide = Qt::ElideRight)
{
    if (rect.width() <= 0 || pieces.isEmpty())
        return;
    const int baseline = baselineFor(rect, fm);
    const int right = rect.x() + rect.width();
    int x = rect.x();
    p.save();
    for (const TextPiece& piece : pieces) {
        if (piece.text.isEmpty())
            continue;
        if (x >= right)
            break;
        const int avail = right - x;
        if (avail <= 0)
            break;
        const QString shown = fm.elidedText(piece.text, elide, avail);
        if (shown.isEmpty())
            break;
        p.setPen(piece.color);
        p.drawText(QPoint(x, baseline), shown);
        x += fm.horizontalAdvance(shown);
        if (shown != piece.text || x >= right)
            break;
    }
    p.restore();
}

QList<TextPiece> makeExifPieces(const QStringList& beforeCamera, const QString& camera,
                                const QStringList& afterCamera,
                                const QColor& neutral = kInfoNeutral)
{
    QList<TextPiece> out;
    const QString sep = QStringLiteral(" · ");
    auto addNeutral = [&](const QString& text) {
        if (text.isEmpty())
            return;
        if (!out.isEmpty())
            out.append(TextPiece{sep, neutral});
        out.append(TextPiece{text, neutral});
    };
    for (const QString& part : beforeCamera)
        addNeutral(part);
    if (!camera.isEmpty()) {
        if (!out.isEmpty())
            out.append(TextPiece{sep, neutral});
        out.append(TextPiece{camera, kCameraYellow});
    }
    for (const QString& part : afterCamera)
        addNeutral(part);
    return out;
}

int piecesWidth(const QFontMetrics& fm, const QList<TextPiece>& pieces)
{
    int w = 0;
    for (const TextPiece& piece : pieces)
        w += fm.horizontalAdvance(piece.text);
    return w;
}

bool isCyrillicRotateKey(const QKeyEvent* event)
{
    if (!event)
        return false;
    if (event->key() == Qt::Key_R)
        return true;
    const ushort keyUnicode = static_cast<ushort>(event->key());
    if (keyUnicode == 0x043A || keyUnicode == 0x041A) // к / К
        return true;
    const QString text = event->text();
    if (text.size() == 1) {
        const ushort u = text.at(0).unicode();
        if (u == 0x043A || u == 0x041A)
            return true;
    }
    return false;
}

// Draws a pixmap already scaled to its pre-rotation size into the rotated
// target rectangle (quarter turns clockwise). Integer 90-degree transforms
// keep the raster crisp.
void drawRotatedPixmap(QPainter& p, const QRect& target, const QPixmap& pm, int turns)
{
    if (pm.isNull() || target.isEmpty())
        return;
    turns = ((turns % 4) + 4) % 4;
    if (turns == 0) {
        p.drawPixmap(target.topLeft(), pm);
        return;
    }
    p.save();
    p.setRenderHint(QPainter::SmoothPixmapTransform, true);
    switch (turns) {
    case 1:
        p.translate(target.x() + target.width(), target.y());
        p.rotate(90);
        break;
    case 2:
        p.translate(target.x() + target.width(), target.y() + target.height());
        p.rotate(180);
        break;
    case 3:
        p.translate(target.x(), target.y() + target.height());
        p.rotate(270);
        break;
    default:
        break;
    }
    p.drawPixmap(0, 0, pm);
    p.restore();
}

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
// worker from the already DCT-scaled RGB888 colour image. Returns a compact
// 1-byte-per-pixel Format_Grayscale8 image (4x smaller than RGB32).
QImage makeMonoImage(const QImage& src)
{
    const int w = src.width();
    const int h = src.height();
    if (w <= 0 || h <= 0)
        return QImage();
    QImage out(w, h, QImage::Format_Grayscale8);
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
        const uchar* srow = src.constScanLine(y);
        uchar* drow = out.scanLine(y);
        for (int x = 0; x < w; ++x, srow += 3) {
            const int luma = (54 * srow[0] + 183 * srow[1] + 19 * srow[2]) >> 8;
            const int idx = std::clamp((luma * (kLutSize - 1) + 127) / 255, 0, kLutSize - 1);
            const float t = idx / static_cast<float>(kLutSize - 1);
            const float midWeight = 4.0f * t * (1.0f - t);
            const float amp = 7.0f + 12.0f * midWeight;
            const float n = grainNoise(x / 2, y / 2);
            drow[x] = static_cast<uchar>(std::clamp(static_cast<int>(std::lround(lut[idx] + n * amp)), 0, 255));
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
    QString aperture;
    QString exposure;
    QString exposureBias;
    QString rebateLeft;
    int fullWidth = 0;
    int fullHeight = 0;
    int orientation = 1;
};

struct PreviewResult {
    bool ok = false;
    bool cancelled = false;
    QString error;
    QImage image;
    QString camera;
    QString iso;
    QString aperture;
    QString exposure;
    QString exposureBias;
    int fullWidth = 0;
    int fullHeight = 0;
};

} // namespace

// ---------------------------------------------------------------------------
// Implementation state
// ---------------------------------------------------------------------------

struct ContactSheetImpl {
    struct ThumbEntry {
        QString key;
        QImage color;
        QImage bw;
        bool failed = false;
        QString error;
        QString camera;
        QString iso;
        QString aperture;
        QString exposure;
        QString exposureBias;
        QString rebateLeft;
        int fullWidth = 0;
        int fullHeight = 0;
        int orientation = 1;
        int costKb = 0;
        std::list<QString>::iterator lruIt;
    };

    struct PreviewEntry {
        QString key;
        QImage image;
        bool failed = false;
        QString error;
        QString camera;
        QString iso;
        QString aperture;
        QString exposure;
        QString exposureBias;
        int fullWidth = 0;
        int fullHeight = 0;
        int costKb = 0;
        std::list<QString>::iterator lruIt;
    };

    struct Request {
        QString key;
        QString path;
    };

    struct PreviewRequest {
        QString cacheKey;
        QString path;
    };

    ContactSheetWidget* q = nullptr;
    QThreadPool* pool = nullptr;

    FontSet indexFont;
    FontSet fileFont;
    FontSet rebateFont;
    FontSet rebateCompactFont;
    FontSet rightRebateFont;
    FontSet statusFont;
    FontSet emptyFont;
    FontSet previewInfoFont;
    FontSet previewHintFont;
    FontSet previewPickFont;
    const QString rightRebate = QStringLiteral("CF 400");
    int rightRebateWidth = 0;

    QList<ContactSheetItem> items;
    QVector<QString> keys;
    QSet<QString> picks;
    QSet<QString> editedPaths;
    QHash<QString, QString> savedStates; // abs path -> "saved" / "overwritten"
    QHash<QString, int> rotations;

    QVector<int> visibleRows;
    QVector<int> rowToVisible;

    int currentRow = -1;
    int hoverRow = -1;
    int columns = kDefaultColumns;
    // Preferred film-slot aspect chosen asynchronously from decoded frames
    // (4:3 default; switches to 3:2 only when 3:2 is the clear folder majority).
    double slotAspect = 4.0 / 3.0;
    QHash<QString, int> aspectByKey;
    ContactSheetWidget::FilterMode filterMode = ContactSheetWidget::FilterMode::All;
    ContactSheetWidget::SheetMode sheetMode = ContactSheetWidget::SheetMode::Color;

    // Layout for the current columns/viewport.
    int stripX = kPadX;
    int stripWidth = 0;
    int gateH = 1;
    int stripH = 2 * kFilmEdge + 2 * perfBandHeightForColumns(kDefaultColumns)
                 + kIndexLine + kGateGap + 1 + kRebateGap + kRebateLine;
    int rowPitch = stripH + kRowGap;

    // Cached sprocket strip for the current width / COLS / DPR. Regenerated
    // only when one of those keys changes, never per row or per paintEvent.
    QPixmap perfBandCache;
    int perfCacheWidth = -1;
    int perfCacheHeight = -1;
    int perfCacheColumns = -1;
    qreal perfCacheDpr = 0.0;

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

    // Hold-to-preview (Quick Look) cache and background load scheduling.
    QHash<QString, std::shared_ptr<PreviewEntry>> previewCache;
    std::list<QString> previewLru;
    int previewCostKb = 0;
    QHash<QString, std::shared_ptr<JobToken>> previewTokens;
    QSet<QString> previewRequested;
    int previewInFlight = 0;
    bool previewActive = false;
    qreal previewSharpAlpha = 1.0;
    QString previewFadeKey;
    QTimer* previewFadeTimer = nullptr;

    // Touchscreen gestures on the TABLE viewport.
    QTimer* touchLongPressTimer = nullptr;
    QElapsedTimer touchClock;
    cf::touch::PinchStepHysteresis pinchColumns;
    bool touchSequenceActive = false;
    int touchPointCount = 0;
    int touchPrimaryId = -1;
    bool touchPinchActive = false;
    bool touchBlockedUntilEnd = false;
    bool touchLongPreviewActive = false;
    bool touchPreviewCloseOnRelease = false;
    bool touchTapEligible = false;
    bool touchMovedForScroll = false;
    QPointF touchStartPos;
    QPointF touchLastPos;
    int touchStartRow = -1;
    qint64 touchLastTapMs = -1;
    QPointF touchLastTapPos;
    int touchLastTapRow = -1;

    // Adaptive cache budgets by installed RAM (keep 16 GiB laptops lean).
    int maxCacheKb = kMaxCacheKb;
    int maxCacheEntries = kMaxCacheEntries;
    int maxScaledKb = kMaxScaledKb;
    int maxScaledEntries = kMaxScaledEntries;
    int maxPreviewCacheKb = kMaxPreviewCacheKb;
    int maxPreviewCacheEntries = kMaxPreviewEntries;

    // Cached dimmed sheet backdrop while Hold Space overlay is active, so
    // fade/navigation frames never repaint the contact sheet rows underneath.
    QPixmap previewBackdrop;
    bool previewBackdropDirty = false;
    QRect lastPreviewImageRect;
    QPointer<QWidget> watchedWindow;

    QPoint lastMousePos;
    bool mouseInside = false;

    ContactSheetImpl(ContactSheetWidget* widget)
        : q(widget)
        , pool(nullptr)
        , indexFont(makeMonoFont(12, QFont::DemiBold))
        , fileFont(makeMonoFont(11, QFont::Medium))
        , rebateFont(makeMonoFont(11, QFont::Medium))
        , rebateCompactFont(makeMonoFont(10, QFont::Medium))
        , rightRebateFont(makeMonoFont(10, QFont::Medium))
        , statusFont(makeUiFont(12, QFont::Medium))
        , emptyFont(makeUiFont(12, QFont::Normal))
        , previewInfoFont(makeMonoFont(12, QFont::Medium))
        , previewHintFont(makeUiFont(11, QFont::Normal))
        , previewPickFont(makeMonoFont(11, QFont::Bold))
    {
        rightRebateWidth = rightRebateFont.metrics.horizontalAdvance(rightRebate);
        if (lowRamSystem()) {
            maxCacheKb = 64 * 1024;
            maxCacheEntries = 260;
            maxScaledKb = 12 * 1024;
            maxScaledEntries = 180;
            maxPreviewCacheKb = 32 * 1024;
            maxPreviewCacheEntries = 3;
        } else {
            maxCacheKb = 128 * 1024;
            maxCacheEntries = 450;
            maxScaledKb = 24 * 1024;
            maxScaledEntries = 300;
            maxPreviewCacheKb = 48 * 1024;
            maxPreviewCacheEntries = 4;
        }
        pool = new QThreadPool(q);
        pool->setMaxThreadCount(std::clamp(QThread::idealThreadCount() / 2, 2, 6));
        pool->setExpiryTimeout(15000);
        rowToVisible.fill(-1, 0);

        touchClock.start();
        touchLongPressTimer = new QTimer(q);
        touchLongPressTimer->setSingleShot(true);
        touchLongPressTimer->setInterval(450);
        QObject::connect(touchLongPressTimer, &QTimer::timeout, q, [this]() {
            if (!touchSequenceActive || touchPinchActive || touchPointCount != 1
                || !touchTapEligible || touchMovedForScroll || touchStartRow < 0 || previewActive)
                return;
            if (QLineF(touchLastPos, touchStartPos).length() >= 10.0)
                return;
            focusRowByUser(touchStartRow);
            pump();
            startPreview();
            touchLongPreviewActive = true;
            touchPreviewCloseOnRelease = true;
            touchTapEligible = false;
            touchMovedForScroll = true;
            cf::touch::pauseTouchScroll(q);
        });

        previewFadeTimer = new QTimer(q);
        previewFadeTimer->setInterval(16);
        QObject::connect(previewFadeTimer, &QTimer::timeout, q, [this]() {
            if (!previewActive) {
                previewFadeTimer->stop();
                return;
            }
            previewSharpAlpha = std::min<qreal>(1.0, previewSharpAlpha + 0.16);
            if (previewSharpAlpha >= 0.999) {
                previewSharpAlpha = 1.0;
                previewFadeKey.clear();
                previewFadeTimer->stop();
            }
            const QRect dirty = lastPreviewImageRect.isEmpty()
                                    ? q->viewport()->rect()
                                    : lastPreviewImageRect.intersected(q->viewport()->rect());
            if (!dirty.isEmpty())
                q->viewport()->update(dirty);
            else
                q->viewport()->update();
        });
    }

    void shutdown()
    {
        ++generation;
        if (touchLongPressTimer)
            touchLongPressTimer->stop();
        if (previewFadeTimer)
            previewFadeTimer->stop();
        for (auto it = activeTokens.begin(); it != activeTokens.end(); ++it)
            it.value()->cancelled.store(true, std::memory_order_relaxed);
        activeTokens.clear();
        for (auto it = previewTokens.begin(); it != previewTokens.end(); ++it)
            it.value()->cancelled.store(true, std::memory_order_relaxed);
        previewTokens.clear();
        previewRequested.clear();
        pending.clear();
        requestedKeys.clear();
        previewBackdrop = QPixmap();
        previewBackdropDirty = false;
        if (pool) {
            pool->clear();
            pool->waitForDone();
        }
    }

    // ----- geometry -------------------------------------------------------

    QScrollBar* vbar() const { return q->verticalScrollBar(); }

    int scrollY() const { return vbar()->value(); }

    int perfHeight() const { return perfBandHeightForColumns(columns); }

    int gateTopOffset() const
    {
        return kFilmEdge + perfHeight() + kIndexLine + kGateGap;
    }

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

    void cellContentBounds(int column, int& left, int& width) const
    {
        int slotLeft = 0;
        int slotW = 1;
        cellBounds(column, slotLeft, slotW);
        const int gap = frameGapForColumns(columns);
        left = slotLeft + gap / 2;
        width = std::max(1, slotW - gap);
    }

    void recomputeSlotAspect(bool allowRelayout)
    {
        int c43 = 0;
        int c32 = 0;
        for (const QString& k : keys) {
            const int cls = aspectByKey.value(k, 0);
            if (cls == 1)
                ++c43;
            else if (cls == 2)
                ++c32;
        }
        // Wait for a tiny batch of decoded frames so a single mixed-aspect
        // frame cannot flip the whole sheet while the first row is loading.
        if (c43 + c32 < 3)
            return;
        const double want = c32 > c43 ? 1.5 : 4.0 / 3.0;
        if (std::abs(want - slotAspect) <= 1e-6)
            return;
        slotAspect = want;
        if (allowRelayout) {
            updateLayout();
            if (previewActive)
                previewBackdropDirty = true;
            q->viewport()->update();
        }
    }

    void recordItemAspect(const QString& key, int fullWidth, int fullHeight)
    {
        const int cls = aspectClassForSize(fullWidth, fullHeight);
        if (cls == 0 || aspectByKey.value(key, 0) == cls)
            return;
        aspectByKey.insert(key, cls);
        recomputeSlotAspect(true);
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
            const int baseGateW = std::max(1, baseCellW - frameGapForColumns(columns));
            gateH = std::max(1, static_cast<int>(std::lround(baseGateW / slotAspect)));
            const int perfH = perfHeight();
            stripH = 2 * kFilmEdge + 2 * perfH + kIndexLine + kGateGap + gateH + kRebateGap + kRebateLine;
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
        if (previewActive) {
            if (currentRow < 0) {
                stopPreview();
            } else if (focusChanged) {
                previewSharpAlpha = 1.0;
                previewFadeKey.clear();
                if (previewFadeTimer)
                    previewFadeTimer->stop();
                schedulePreview();
            }
        }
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

        while (!lruOrder.empty() && (cacheCostKb > maxCacheKb || cache.size() > maxCacheEntries)) {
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
        entry->color = res.colorImage;
        entry->bw = res.bwImage;
        if (entry->color.isNull() || entry->bw.isNull()) {
            storeFailure(key, QStringLiteral("Image conversion failed"));
            return;
        }
        entry->failed = false;
        entry->camera = res.camera;
        entry->iso = res.iso;
        entry->aperture = res.aperture;
        entry->exposure = res.exposure;
        entry->exposureBias = res.exposureBias;
        entry->rebateLeft = res.rebateLeft.isEmpty() ? QStringLiteral("CUTTING FLOOR · SAFETY FILM") : res.rebateLeft;
        entry->fullWidth = res.fullWidth;
        entry->fullHeight = res.fullHeight;
        entry->orientation = res.orientation;
        const qint64 bytes = static_cast<qint64>(entry->color.sizeInBytes())
                             + static_cast<qint64>(entry->bw.sizeInBytes());
        entry->costKb = static_cast<int>(bytes / 1024) + 1;
        insertEntry(entry);
        recordItemAspect(key, entry->fullWidth, entry->fullHeight);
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

    QPixmap scaledPixmap(const QString& key, const QImage& src, const QSize& target,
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
        QImage scaledImg = src.scaled(physical, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        if (scaledImg.isNull())
            return {};
        scaledImg.setDevicePixelRatio(dpr);
        QPixmap scaled = QPixmap::fromImage(scaledImg);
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
        while (!scaledLru.empty() && (scaledCostKb > maxScaledKb || scaledCache.size() > maxScaledEntries)) {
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

    // ----- hold-to-preview (Quick Look) ----------------------------------

    QString previewCacheKey(const QString& thumbKey, ContactSheetWidget::SheetMode mode) const
    {
        return thumbKey + QLatin1Char('|') + (mode == ContactSheetWidget::SheetMode::BlackWhite ? QLatin1Char('b') : QLatin1Char('c'));
    }

    void clearPreviewCache()
    {
        previewCache.clear();
        previewLru.clear();
        previewCostKb = 0;
        QStringList toRemove;
        for (auto it = scaledCache.constBegin(); it != scaledCache.constEnd(); ++it) {
            if (it.key().startsWith(QStringLiteral("pv|")))
                toRemove.append(it.key());
        }
        for (const QString& key : toRemove) {
            auto it = scaledCache.find(key);
            if (it != scaledCache.end()) {
                scaledCostKb -= it.value().costKb;
                scaledLru.erase(it.value().lruIt);
                scaledCache.erase(it);
            }
        }
    }

    PreviewEntry* lookupPreview(const QString& cacheKey)
    {
        auto it = previewCache.find(cacheKey);
        if (it == previewCache.end())
            return nullptr;
        previewLru.splice(previewLru.begin(), previewLru, it.value()->lruIt);
        return it.value().get();
    }

    void insertPreviewEntry(const std::shared_ptr<PreviewEntry>& entry)
    {
        auto old = previewCache.find(entry->key);
        if (old != previewCache.end()) {
            previewCostKb -= old.value()->costKb;
            previewLru.erase(old.value()->lruIt);
            previewCache.erase(old);
        }
        previewLru.push_front(entry->key);
        entry->lruIt = previewLru.begin();
        previewCache.insert(entry->key, entry);
        previewCostKb += entry->costKb;
        while (!previewLru.empty()
               && (previewCostKb > kMaxPreviewCacheKb || previewCache.size() > kMaxPreviewEntries)) {
            const QString backKey = previewLru.back();
            auto it = previewCache.find(backKey);
            if (it != previewCache.end()) {
                previewCostKb -= it.value()->costKb;
                previewCache.erase(it);
            }
            previewLru.pop_back();
        }
    }

    void forgetPaths(const QStringList& paths)
    {
        if (paths.isEmpty())
            return;
        QSet<QString> gone;
        for (const QString& path : paths) {
            if (!path.trimmed().isEmpty())
                gone.insert(QDir::cleanPath(QFileInfo(path).absoluteFilePath()));
        }
        if (gone.isEmpty())
            return;
        QSet<QString> thumbKeys;
        for (int i = 0; i < items.size() && i < keys.size(); ++i) {
            if (gone.contains(QDir::cleanPath(QFileInfo(items.at(i).path).absoluteFilePath())))
                thumbKeys.insert(keys.at(i));
        }
        for (const QString& key : thumbKeys) {
            auto cit = cache.find(key);
            if (cit != cache.end()) {
                cacheCostKb -= cit.value()->costKb;
                lruOrder.erase(cit.value()->lruIt);
                cache.erase(cit);
            }
            requestedKeys.remove(key);
            aspectByKey.remove(key);
            QStringList pkeys;
            for (auto it = previewCache.constBegin(); it != previewCache.constEnd(); ++it) {
                if (it.key().startsWith(key + QLatin1Char('|')))
                    pkeys.append(it.key());
            }
            for (const QString& pk : pkeys) {
                auto pit = previewCache.find(pk);
                if (pit != previewCache.end()) {
                    previewCostKb -= pit.value()->costKb;
                    previewLru.erase(pit.value()->lruIt);
                    previewCache.erase(pit);
                }
            }
            QStringList skeys;
            for (auto it = scaledCache.constBegin(); it != scaledCache.constEnd(); ++it) {
                if (it.key().startsWith(key + QLatin1Char('|'))
                    || it.key().startsWith(QStringLiteral("pv|") + key + QLatin1Char('|')))
                    skeys.append(it.key());
            }
            for (const QString& sk : skeys) {
                auto sit = scaledCache.find(sk);
                if (sit != scaledCache.end()) {
                    scaledCostKb -= sit.value().costKb;
                    scaledLru.erase(sit.value().lruIt);
                    scaledCache.erase(sit);
                }
            }
        }
        for (const QString& path : gone) {
            picks.remove(path);
            editedPaths.remove(path);
            savedStates.remove(path);
            rotations.remove(path);
        }
    }

    void schedulePreview()
    {
        if (!previewActive || currentRow < 0 || currentRow >= items.size() || !isRowVisible(currentRow))
            return;
        const int pos = rowToVisible.at(currentRow);
        const int n = static_cast<int>(visibleRows.size());
        QList<PreviewRequest> requests;
        QSet<QString> desiredKeys;
        for (const int p : {pos, pos - 1, pos + 1}) {
            if (p < 0 || p >= n)
                continue;
            const int orig = visibleRows.at(p);
            if (orig < 0 || orig >= items.size())
                continue;
            const QString ck = previewCacheKey(keys.at(orig), sheetMode);
            if (desiredKeys.contains(ck))
                continue;
            desiredKeys.insert(ck);
            if (!previewCache.contains(ck))
                requests.append(PreviewRequest{ck, items.at(orig).path});
        }
        for (auto it = previewTokens.begin(); it != previewTokens.end(); ++it) {
            if (!desiredKeys.contains(it.key()))
                it.value()->cancelled.store(true, std::memory_order_relaxed);
        }
        for (const PreviewRequest& req : requests) {
            if (previewInFlight >= kMaxPreviewInFlight)
                break;
            if (previewRequested.contains(req.cacheKey))
                continue;
            auto token = std::make_shared<JobToken>();
            previewRequested.insert(req.cacheKey);
            previewTokens.insert(req.cacheKey, token);
            ++previewInFlight;
            launchPreview(req.cacheKey, req.path, token);
        }
    }

    void launchPreview(const QString& cacheKey, const QString& path, const std::shared_ptr<JobToken>& token);

    void handlePreviewResult(quint64 gen, const QString& cacheKey, const std::shared_ptr<JobToken>& token,
                             PreviewResult&& res)
    {
        if (gen != generation)
            return;
        previewInFlight = std::max(0, previewInFlight - 1);
        previewRequested.remove(cacheKey);
        auto it = previewTokens.find(cacheKey);
        if (it != previewTokens.end() && it.value() == token)
            previewTokens.erase(it);
        if ((token && token->cancelled.load(std::memory_order_relaxed)) || res.cancelled) {
            if (previewActive)
                schedulePreview();
            return;
        }

        auto entry = std::make_shared<PreviewEntry>();
        entry->key = cacheKey;
        if (res.ok && !res.image.isNull()) {
            entry->image = std::move(res.image);
            entry->camera = res.camera;
            entry->iso = res.iso;
            entry->aperture = res.aperture;
            entry->exposure = res.exposure;
            entry->exposureBias = res.exposureBias;
            entry->fullWidth = res.fullWidth;
            entry->fullHeight = res.fullHeight;
            entry->costKb = static_cast<int>(entry->image.sizeInBytes() / 1024) + 1;
        } else {
            entry->failed = true;
            entry->error = res.error.isEmpty() ? QStringLiteral("Preview failed") : res.error;
        }
        if (entry->costKb <= 0)
            entry->costKb = 1;
        if (entry->failed)
            entry->image = QImage();
        insertPreviewEntry(entry);

        if (previewActive) {
            const QString want = (currentRow >= 0 && currentRow < items.size() && isRowVisible(currentRow))
                                     ? previewCacheKey(keys.at(currentRow), sheetMode)
                                     : QString();
            if (!want.isEmpty() && cacheKey == want) {
                const PreviewEntry* pe = lookupPreview(want);
                if (pe && !pe->failed && !pe->image.isNull()
                    && previewSharpAlpha >= 0.999 && previewFadeKey != want) {
                    previewSharpAlpha = 0.0;
                    previewFadeKey = want;
                    if (previewFadeTimer)
                        previewFadeTimer->start();
                }
                q->viewport()->update();
            }
            schedulePreview();
        }
    }

    void startPreview()
    {
        if (previewActive || currentRow < 0 || currentRow >= items.size() || !isRowVisible(currentRow))
            return;
        previewActive = true;
        previewSharpAlpha = 1.0;
        previewFadeKey.clear();
        previewBackdropDirty = true;
        lastPreviewImageRect = QRect();
        if (previewFadeTimer)
            previewFadeTimer->stop();
        QToolTip::hideText();
        q->viewport()->update();
        schedulePreview();
    }

    void stopPreview()
    {
        if (!previewActive)
            return;
        previewActive = false;
        previewSharpAlpha = 1.0;
        previewFadeKey.clear();
        previewBackdrop = QPixmap();
        previewBackdropDirty = false;
        lastPreviewImageRect = QRect();
        if (previewFadeTimer)
            previewFadeTimer->stop();
        for (auto it = previewTokens.begin(); it != previewTokens.end(); ++it)
            it.value()->cancelled.store(true, std::memory_order_relaxed);
        previewTokens.clear();
        previewRequested.clear();
        clearPreviewCache();
        q->viewport()->update();
    }

    void navigatePreview(int delta)
    {
        if (!previewActive || visibleRows.isEmpty() || currentRow < 0 || !isRowVisible(currentRow))
            return;
        const int pos = rowToVisible.at(currentRow);
        const int n = static_cast<int>(visibleRows.size());
        const int targetPos = std::clamp(pos + delta, 0, n - 1);
        if (targetPos == pos)
            return;
        const int row = visibleRows.at(targetPos);
        currentRow = row;
        ensureRowVisible(row);
        previewSharpAlpha = 1.0;
        previewFadeKey.clear();
        previewBackdropDirty = true;
        if (previewFadeTimer)
            previewFadeTimer->stop();
        q->viewport()->update();
        emit q->currentRowChanged(row);
        schedulePreview();
        pump();
    }

    // ----- thumbnail scheduler -------------------------------------------

    bool isDecodingAllowed() const
    {
        if (!q->isVisible())
            return false;
        const QWidget* win = q->window();
        if (win && (win->isMinimized() || !win->isActiveWindow()))
            return false;
        return true;
    }

    void pauseDecoding()
    {
        pending.clear();
        for (auto it = activeTokens.begin(); it != activeTokens.end(); ++it)
            it.value()->cancelled.store(true, std::memory_order_relaxed);
    }

    void pump()
    {
        if (!isDecodingAllowed())
            return;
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
            if (hoverRow >= 0 && hoverRow < items.size() && keys.at(hoverRow) == key) {
                updateTooltip();
                q->viewport()->update(hoverDirtyRect());
            }
            if (previewActive && currentRow >= 0 && currentRow < items.size() && keys.at(currentRow) == key) {
                q->viewport()->update();
            } else {
                for (int i = 0; i < items.size(); ++i) {
                    if (keys.at(i) == key)
                        updateRow(i);
                }
            }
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
        if (entry->fullWidth > 0 && entry->fullHeight > 0) {
            int fw = entry->fullWidth;
            int fh = entry->fullHeight;
            if (rotations.value(item.path, 0) % 2 == 1)
                std::swap(fw, fh);
            parts.append(QStringLiteral("%1 × %2").arg(fw).arg(fh));
        }
        if (!entry->camera.isEmpty())
            parts.append(entry->camera);
        if (!entry->iso.isEmpty())
            parts.append(entry->iso);
        if (!entry->aperture.isEmpty())
            parts.append(entry->aperture);
        if (!entry->exposure.isEmpty())
            parts.append(entry->exposure);
        if (!entry->exposureBias.isEmpty())
            parts.append(entry->exposureBias);
        const QString savedState = savedStates.value(item.path);
        if (savedState == QStringLiteral("overwritten"))
            parts.append(QStringLiteral("Overwritten"));
        else if (!savedState.isEmpty())
            parts.append(QStringLiteral("Saved"));
        return parts.join(QStringLiteral(" · "));
    }

    QList<TextPiece> statusPiecesForRow(int origRow)
    {
        if (origRow < 0 || origRow >= items.size())
            return {};
        const ContactSheetItem& item = items.at(origRow);
        QStringList before;
        before.append(item.fileName.isEmpty() ? item.path : item.fileName);
        const ThumbEntry* entry = lookupEntry(keys.at(origRow));
        if (!entry) {
            return makeExifPieces(before, {}, {});
        }
        if (entry->failed) {
            before.append(QStringLiteral("unreadable"));
            return makeExifPieces(before, {}, {});
        }
        if (entry->fullWidth > 0 && entry->fullHeight > 0) {
            int fw = entry->fullWidth;
            int fh = entry->fullHeight;
            if (rotations.value(item.path, 0) % 2 == 1)
                std::swap(fw, fh);
            before.append(QStringLiteral("%1 × %2").arg(fw).arg(fh));
        }
        QStringList after;
        if (!entry->iso.isEmpty())
            after.append(entry->iso);
        if (!entry->aperture.isEmpty())
            after.append(entry->aperture);
        if (!entry->exposure.isEmpty())
            after.append(entry->exposure);
        if (!entry->exposureBias.isEmpty())
            after.append(entry->exposureBias);
        return makeExifPieces(before, entry->camera, after);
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

    void updateRow(int origRow) const
    {
        const QRect r = rowVisualRect(origRow);
        if (!r.isEmpty())
            q->viewport()->update(r.intersected(q->viewport()->rect()));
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
        if (previewActive)
            previewBackdropDirty = true;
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
        const int old = currentRow;
        currentRow = row;
        updateRow(old);
        updateRow(row);
        if (old < 0 || !isRowVisible(old) || !isRowVisible(row))
            q->viewport()->update();
        emit q->currentRowChanged(row);
        return true;
    }

    void resetTouchFlags()
    {
        if (touchLongPressTimer)
            touchLongPressTimer->stop();
        touchSequenceActive = false;
        touchPointCount = 0;
        touchPrimaryId = -1;
        touchPinchActive = false;
        touchBlockedUntilEnd = false;
        touchLongPreviewActive = false;
        touchPreviewCloseOnRelease = false;
        touchTapEligible = false;
        touchMovedForScroll = false;
        touchStartRow = -1;
    }

    void finishTouchSequence(bool resumeScroller)
    {
        resetTouchFlags();
        if (resumeScroller)
            cf::touch::resumeTouchScroll(q);
    }

    void stepColumnsByPinch(int direction)
    {
        static const int opts[4] = {4, 5, 6, 8};
        int idx = 0;
        for (int i = 0; i < 4; ++i) {
            if (opts[i] == columns) {
                idx = i;
                break;
            }
        }
        // Spreading fingers (direction +1) zooms in -> fewer columns.
        int next = idx + (direction > 0 ? -1 : +1);
        next = std::clamp(next, 0, 3);
        if (next != idx)
            q->setColumns(opts[next]);
    }

    void startPinchColumns(const QList<QEventPoint>& points)
    {
        if (points.size() < 2)
            return;
        const double dist = std::max(1.0, QLineF(points.at(0).position(), points.at(1).position()).length());
        pinchColumns.reset(dist);
        touchPinchActive = true;
        touchTapEligible = false;
        touchMovedForScroll = true;
        if (touchLongPressTimer)
            touchLongPressTimer->stop();
        if (touchLongPreviewActive || touchPreviewCloseOnRelease) {
            stopPreview();
            touchLongPreviewActive = false;
            touchPreviewCloseOnRelease = false;
        }
        // Temporarily pause inertia while >=2 fingers are on the sheet.
        cf::touch::pauseTouchScroll(q);
    }

    void updatePinchColumns(const QList<QEventPoint>& points)
    {
        if (!touchPinchActive || points.size() < 2)
            return;
        const double dist = std::max(1.0, QLineF(points.at(0).position(), points.at(1).position()).length());
        const int step = pinchColumns.update(dist);
        if (step != 0)
            stepColumnsByPinch(step);
    }

    bool handleTouch(QTouchEvent* event)
    {
        const QEvent::Type type = event->type();
        const QList<QEventPoint> active = cf::touch::activePoints(event);
        if (cf::touch::inputDebugEnabled()) {
            const char* gs = touchPinchActive ? "pinchColumns"
                : (touchLongPreviewActive ? "holdPreview"
                : (touchMovedForScroll ? "scrollObserved" : "touch"));
            char detail[160];
            std::snprintf(detail, sizeof(detail),
                          "columns=%d preview=%d points=%d blocked=%d",
                          columns, previewActive ? 1 : 0, int(active.size()),
                          touchBlockedUntilEnd ? 1 : 0);
            cf::touch::logTouch("table", event, gs, detail);
        }

        if (type == QEvent::TouchCancel) {
            if (touchLongPreviewActive || touchPreviewCloseOnRelease)
                stopPreview();
            const bool wasPaused = cf::touch::isTouchScrollPaused(q);
            resetTouchFlags();
            if (wasPaused)
                cf::touch::resumeTouchScroll(q);
            return true;
        }

        // Hold Space preview overlay started from keyboard: any touch closes
        // it on release. A long-press preview already owns touchSequenceActive
        // and is closed by the normal TouchEnd path below.
        if (previewActive && !touchSequenceActive) {
            if (type == QEvent::TouchBegin) {
                if (active.isEmpty())
                    return false;
                resetTouchFlags();
                touchSequenceActive = true;
                touchPreviewCloseOnRelease = true;
                touchPrimaryId = active.first().id();
                touchPointCount = active.size();
                if (QScroller* sc = QScroller::scroller(q->viewport()))
                    sc->stop();
                return true;
            }
            if (type == QEvent::TouchEnd || type == QEvent::TouchCancel) {
                stopPreview();
                resetTouchFlags();
                return true;
            }
            return true;
        }

        if (type == QEvent::TouchBegin) {
            if (active.isEmpty())
                return false;
            if (touchSequenceActive)
                finishTouchSequence(true);
            touchSequenceActive = true;
            touchPointCount = active.size();
            touchPrimaryId = active.first().id();
            touchStartPos = touchLastPos = active.first().position();
            touchStartRow = hitTestRow(touchStartPos.toPoint());
            touchTapEligible = (active.size() == 1 && touchStartRow >= 0);
            touchMovedForScroll = false;
            touchPinchActive = false;
            touchBlockedUntilEnd = false;
            touchLongPreviewActive = false;
            touchPreviewCloseOnRelease = false;
            if (active.size() >= 2) {
                startPinchColumns(active);
                updatePinchColumns(active);
                return true;
            }
            if (touchStartRow >= 0 && touchLongPressTimer)
                touchLongPressTimer->start();
            // Accept the sequence so Qt keeps delivering TouchUpdate/TouchEnd
            // to this viewport filter; QScroller's TouchGesture recognizer
            // still receives raw touches at the application level and drives
            // inertial scrolling in parallel.
            return true;
        }

        if (!touchSequenceActive)
            return true;

        touchPointCount = active.size();

        if (type == QEvent::TouchUpdate) {
            if (active.size() >= 2) {
                if (!touchPinchActive)
                    startPinchColumns(active);
                updatePinchColumns(active);
                return true;
            }
            if (active.size() == 1) {
                if (touchPinchActive) {
                    // One finger lifted mid-pinch: ignore the remainder until
                    // all fingers are up, then restore QScroller.
                    touchPinchActive = false;
                    touchBlockedUntilEnd = true;
                    touchTapEligible = false;
                    touchMovedForScroll = true;
                    return true;
                }
                const QPointF pos = active.first().position();
                touchLastPos = pos;
                const double moved = QLineF(pos, touchStartPos).length();
                if (touchLongPreviewActive) {
                    if (moved > 10.0) {
                        stopPreview();
                        touchLongPreviewActive = false;
                        touchPreviewCloseOnRelease = false;
                        touchBlockedUntilEnd = true;
                    }
                    return true;
                }
                if (touchBlockedUntilEnd)
                    return true;
                if (moved > 10.0) {
                    if (touchLongPressTimer)
                        touchLongPressTimer->stop();
                    touchTapEligible = false;
                    touchMovedForScroll = true;
                    return true; // consumed here; QScroller consumes gesture
                }
                return true;
            }
            return true;
        }

        if (type == QEvent::TouchEnd) {
            QPointF endPos = touchLastPos;
            for (const QEventPoint& pt : event->points()) {
                if (pt.id() == touchPrimaryId) {
                    endPos = pt.position();
                    break;
                }
            }
            if (touchLongPreviewActive || touchPreviewCloseOnRelease) {
                stopPreview();
                finishTouchSequence(true);
                return true;
            }
            if (touchPinchActive || touchBlockedUntilEnd) {
                const bool consume = touchPinchActive || touchBlockedUntilEnd;
                finishTouchSequence(true);
                return consume;
            }
            if (touchMovedForScroll) {
                finishTouchSequence(true);
                return true;
            }
            const double moved = QLineF(endPos, touchStartPos).length();
            if (touchTapEligible && touchStartRow >= 0 && moved < 10.0) {
                const int row = touchStartRow;
                focusRowByUser(row);
                pump();
                const qint64 now = touchClock.elapsed();
                const bool dbl = touchLastTapMs >= 0 && now - touchLastTapMs <= 350
                    && touchLastTapRow == row
                    && QLineF(touchStartPos, touchLastTapPos).length() <= 40.0;
                if (dbl) {
                    touchLastTapMs = -1;
                    finishTouchSequence(true);
                    emit q->rowActivated(row);
                } else {
                    touchLastTapMs = now;
                    touchLastTapPos = touchStartPos;
                    touchLastTapRow = row;
                    finishTouchSequence(true);
                }
                return true;
            }
            finishTouchSequence(true);
            return true;
        }
        return true;
    }

    bool mousePress(QMouseEvent* event)
    {
        if (cf::touch::isSynthesizedMouse(event) && touchSequenceActive
            && (touchPointCount >= 2 || touchPinchActive || touchLongPreviewActive
                || touchMovedForScroll || touchBlockedUntilEnd)) {
            event->accept();
            return true;
        }
        if (previewActive)
            stopPreview();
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
        if (cf::touch::isSynthesizedMouse(event) && touchSequenceActive
            && (touchPointCount >= 2 || touchPinchActive || touchLongPreviewActive
                || touchMovedForScroll || touchBlockedUntilEnd)) {
            event->accept();
            return true;
        }
        if (previewActive)
            stopPreview();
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
        if (cf::touch::isSynthesizedMouse(event) && touchSequenceActive
            && (touchPointCount >= 2 || touchPinchActive || touchLongPreviewActive
                || touchMovedForScroll || touchBlockedUntilEnd)) {
            event->accept();
            return true;
        }
        lastMousePos = event->position().toPoint();
        mouseInside = true;
        if (previewActive)
            return true;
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
        if (previewActive) {
            event->accept();
            return true;
        }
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

    void buildPreviewBackdrop()
    {
        previewBackdropDirty = false;
        const QSize vpSize = q->viewport()->size();
        if (vpSize.isEmpty()) {
            previewBackdrop = QPixmap();
            return;
        }
        const qreal dpr = q->devicePixelRatioF() > 0.0 ? q->devicePixelRatioF() : 1.0;
        QPixmap pm(QSize(static_cast<int>(std::lround(vpSize.width() * dpr)),
                         static_cast<int>(std::lround(vpSize.height() * dpr))));
        if (pm.isNull()) {
            previewBackdrop = QPixmap();
            return;
        }
        pm.setDevicePixelRatio(dpr);
        pm.fill(Qt::black);
        QPainter bp(&pm);
        bp.setRenderHint(QPainter::Antialiasing, true);
        bp.setRenderHint(QPainter::TextAntialiasing, true);
        bp.setRenderHint(QPainter::SmoothPixmapTransform, true);
        const int sy = scrollY();
        const int rows = rowCount();
        if (rows > 0 && !visibleRows.isEmpty()) {
            const int firstRow = std::max(0, std::min(rows - 1, (sy - kPadTop) / rowPitch - 1));
            const int lastRow = std::min(rows - 1, std::max(0, (sy + vpSize.height() - kPadTop) / rowPitch + 1));
            for (int r = firstRow; r <= lastRow; ++r)
                paintRow(bp, r, sy);
        }
        bp.fillRect(QRect(QPoint(0, 0), vpSize), QColor(0x00, 0x00, 0x00, 240)); // 94% opaque black
        bp.end();
        previewBackdrop = std::move(pm);
    }

    void paint()
    {
        QPainter p(q->viewport());
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setRenderHint(QPainter::TextAntialiasing, true);
        p.setRenderHint(QPainter::SmoothPixmapTransform, true);
        const QRect vpRect = q->viewport()->rect();
        p.fillRect(vpRect, QColor(0x00, 0x00, 0x00));

        if (items.isEmpty() || visibleRows.isEmpty()) {
            paintEmpty(p);
            return;
        }

        if (previewActive) {
            if (previewBackdrop.isNull() || previewBackdropDirty
                || previewBackdrop.deviceIndependentSize().toSize() != vpRect.size())
                buildPreviewBackdrop();
            if (!previewBackdrop.isNull())
                p.drawPixmap(QPoint(0, 0), previewBackdrop);
            else
                p.fillRect(vpRect, QColor(0x00, 0x00, 0x00, 240));
            paintPreview(p);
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
        const QRect r = q->viewport()->rect();
        drawTextCenterVC(p, r, emptyFont.metrics, QColor(0xBC, 0xBC, 0xBC), msg);
    }

    void ensurePerfCache()
    {
        const int w = stripWidth;
        const int h = perfHeight();
        const qreal dpr = q->viewport()->devicePixelRatioF() > 0.0
            ? q->viewport()->devicePixelRatioF() : 1.0;
        if (!perfBandCache.isNull() && perfCacheWidth == w && perfCacheHeight == h
            && perfCacheColumns == columns && qFuzzyCompare(perfCacheDpr, dpr))
            return;
        perfCacheWidth = w;
        perfCacheHeight = h;
        perfCacheColumns = columns;
        perfCacheDpr = dpr;
        perfBandCache = QPixmap();
        if (w <= 0 || h <= 0)
            return;
        const int devW = std::max(1, qRound(w * dpr));
        const int devH = std::max(1, qRound(h * dpr));
        QPixmap pm(devW, devH);
        if (pm.isNull())
            return;
        pm.setDevicePixelRatio(dpr);
        QPainter pp(&pm);
        pp.setRenderHint(QPainter::Antialiasing, true);
        pp.fillRect(QRect(0, 0, w, h), QColor(0x16, 0x16, 0x16));

        // Calm, classic 35 mm sprocket rhythm: modest rounded holes with a
        // pitch ~2.35x hole width (about 43% opening, 57% solid film).
        const int holeW = sprocketHoleWidth(columns);
        const int holeH = sprocketHoleHeight(columns);
        const int holeY = qRound((h - holeH) / 2.0);
        const double desiredPitch = holeW * 2.35;
        const int holeCount = std::max(1, qRound(static_cast<double>(w) / desiredPitch));
        const double step = static_cast<double>(w) / static_cast<double>(holeCount);
        const QColor holeFill(0x2C, 0x2C, 0x2C);
        const QColor holeBorder(0x1F, 0x1F, 0x1F);
        for (int i = 0; i < holeCount; ++i) {
            const double cx = (i + 0.5) * step;
            const int x = qRound(cx - holeW / 2.0);
            const QRectF hole(x + 0.5, holeY + 0.5, holeW - 1.0, holeH - 1.0);
            pp.setPen(QPen(holeBorder, 1.0));
            pp.setBrush(holeFill);
            pp.drawRoundedRect(hole, 2.0, 2.0);
        }
        pp.end();
        perfBandCache = pm;
    }

    void paintRow(QPainter& p, int visRow, int sy)
    {
        const int rowTop = kPadTop + visRow * rowPitch - sy;
        if (rowTop + stripH < 0 || rowTop > q->viewport()->height())
            return;
        const int firstVisIdx = visRow * columns;
        const int cellCount = std::min(columns, static_cast<int>(visibleRows.size()) - firstVisIdx);
        if (cellCount <= 0 || stripWidth <= 0)
            return;
        const int rowWidth = (cellCount == columns)
            ? stripWidth
            : std::max(1, (cellCount * stripWidth) / columns);
        const QRect strip(stripX, rowTop, rowWidth, stripH);
        p.fillRect(strip, QColor(0x16, 0x16, 0x16));

        ensurePerfCache();
        const int perfH = perfHeight();
        const int topPerfY = rowTop + kFilmEdge;
        const int bottomPerfY = rowTop + stripH - kFilmEdge - perfH;
        if (!perfBandCache.isNull()) {
            if (rowWidth == stripWidth) {
                p.drawPixmap(stripX, topPerfY, perfBandCache);
                p.drawPixmap(stripX, bottomPerfY, perfBandCache);
            } else {
                // Incomplete last row: truncate the strip after the last frame
                // slot and leave clean #000000 table to the right.
                p.save();
                p.setClipRect(strip);
                p.drawPixmap(stripX, topPerfY, perfBandCache);
                p.drawPixmap(stripX, bottomPerfY, perfBandCache);
                p.restore();
            }
        }

        // Understated 1 px film edges: top #2E2E2E, bottom #2C2C2C, sides #2E2E2E.
        p.fillRect(stripX, rowTop, rowWidth, kFilmEdge, QColor(0x2E, 0x2E, 0x2E));
        p.fillRect(stripX, rowTop + stripH - kFilmEdge, rowWidth, kFilmEdge, QColor(0x2C, 0x2C, 0x2C));
        p.fillRect(stripX, rowTop, kFilmEdge, stripH, QColor(0x2E, 0x2E, 0x2E));
        p.fillRect(stripX + rowWidth - kFilmEdge, rowTop, kFilmEdge, stripH, QColor(0x2E, 0x2E, 0x2E));

        // Subtle dividers in the middle of the frame gap, clear of perforations.
        const int divTop = rowTop + kFilmEdge + perfH;
        const int divH = stripH - 2 * kFilmEdge - 2 * perfH;
        for (int c = 1; c < cellCount; ++c) {
            const int boundary = stripX + (c * stripWidth) / columns;
            p.fillRect(boundary - 1, divTop, 1, divH, QColor(0x26, 0x26, 0x26));
        }

        const int gateY = rowTop + gateTopOffset();
        for (int c = 0; c < cellCount; ++c) {
            const int visIdx = firstVisIdx + c;
            paintCell(p, visibleRows.at(visIdx), rowTop, gateY, c);
        }
    }

    void paintCell(QPainter& p, int orig, int rowTop, int gateY, int col)
    {
        const ContactSheetItem& item = items.at(orig);
        const ThumbEntry* entry = lookupEntry(keys.at(orig));
        const int turns = rotations.value(item.path, 0);
        const bool isDng = item.path.endsWith(QStringLiteral(".dng"), Qt::CaseInsensitive);

        int slotLeft = 0;
        int slotW = 1;
        cellBounds(col, slotLeft, slotW);
        const int gap = frameGapForColumns(columns);
        const int contentX = slotLeft + gap / 2;
        const int contentW = std::max(1, slotW - gap);
        const QRect gate(contentX, gateY, contentW, gateH);
        // Film body (#161616) shows directly around photos of other aspects —
        // never a pure-black backing rectangle.

        QRect imgRect = gate;
        if (entry && !entry->failed && !entry->color.isNull()) {
            const int sw = entry->color.width();
            const int sh = entry->color.height();
            if (sw > 0 && sh > 0) {
                const int rotW = (turns % 2 == 1) ? sh : sw;
                const int rotH = (turns % 2 == 1) ? sw : sh;
                const double scale = std::min(static_cast<double>(gate.width()) / rotW,
                                              static_cast<double>(gate.height()) / rotH);
                int iw = std::max(1, static_cast<int>(std::lround(rotW * scale)));
                int ih = std::max(1, static_cast<int>(std::lround(rotH * scale)));
                iw = std::min(iw, gate.width());
                ih = std::min(ih, gate.height());
                imgRect = QRect(gate.x() + (gate.width() - iw) / 2, gate.y() + (gate.height() - ih) / 2, iw, ih);
                const QImage& img = sheetMode == ContactSheetWidget::SheetMode::BlackWhite ? entry->bw : entry->color;
                if (!img.isNull()) {
                    const QSize preSize = (turns % 2 == 1) ? QSize(imgRect.height(), imgRect.width()) : imgRect.size();
                    const QPixmap scaled = scaledPixmap(keys.at(orig), img, preSize, sheetMode);
                    if (!scaled.isNull()) {
                        drawRotatedPixmap(p, imgRect, scaled, turns);
                    } else {
                        const QImage fallbackImg = img.scaled(preSize, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
                        const QPixmap fallback = QPixmap::fromImage(fallbackImg);
                        if (!fallback.isNull())
                            drawRotatedPixmap(p, imgRect, fallback, turns);
                    }
                }
                drawImageFrame(p, imgRect);
            }
        } else if (entry && entry->failed) {
            const int inset = 8;
            const int availW = std::max(1, gate.width() - 2 * inset);
            const int availH = std::max(1, gate.height() - 2 * inset);
            int pw = availW;
            int ph = std::max(1, static_cast<int>(std::lround(pw / slotAspect)));
            if (ph > availH) {
                ph = availH;
                pw = std::max(1, static_cast<int>(std::lround(ph * slotAspect)));
            }
            imgRect = QRect(gate.x() + (gate.width() - pw) / 2, gate.y() + (gate.height() - ph) / 2, pw, ph);
            p.fillRect(imgRect, QColor(0x13, 0x13, 0x13));
            p.setPen(QPen(QColor(0x2A, 0x2A, 0x2A), 1.0));
            p.setBrush(Qt::NoBrush);
            p.drawRect(imgRect.adjusted(0, 0, -1, -1));
            p.setFont(indexFont.font);
            drawTextCenterVC(p, imgRect, indexFont.metrics, QColor(0x8A, 0x8A, 0x8A), QStringLiteral("!"));
        }

        const int indexTop = rowTop + kFilmEdge + perfHeight();
        const int rebateTop = gateY + gateH + kRebateGap;
        const int textX = contentX + kTextPadX;
        const int textW = std::max(1, contentW - 2 * kTextPadX);
        const int textRight = textX + textW;
        const int cy = indexTop + kIndexLine / 2;

        // ---- Upper metadata band: clipped to this frame's own content ----
        p.save();
        p.setClipRect(QRect(contentX, indexTop, contentW, kIndexLine));
        const QString num = QStringLiteral("%1").arg(orig + 1, 2, 10, QLatin1Char('0'));
        p.setFont(indexFont.font);
        drawTextLeftVC(p, QRect(textX, indexTop, textW, kIndexLine),
                       indexFont.metrics, QColor(0xF0, 0xF0, 0xF0), num);
        const int numW = indexFont.metrics.horizontalAdvance(num);

        const bool saved = savedStates.contains(item.path);
        const int rightDotX = textRight - 2;
        const int editedDotX = saved ? rightDotX - 12 : rightDotX;
        p.setRenderHint(QPainter::Antialiasing, true);
        if (item.edited) {
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(0xE6, 0xE6, 0xE6));
            p.drawEllipse(QPointF(editedDotX, cy), 2.2, 2.2);
            p.setBrush(Qt::NoBrush);
        }
        if (saved) {
            p.setPen(QPen(QColor(0x3A, 0x12, 0x10), 1.0));
            p.setBrush(QColor(0xE0, 0x3A, 0x32));
            p.drawEllipse(QPointF(rightDotX, cy), 3.0, 3.0);
            p.setBrush(Qt::NoBrush);
        }
        p.setRenderHint(QPainter::Antialiasing, false);

        const int dotReserve = (item.edited ? 12 : 0) + (saved ? 12 : 0) + 4;
        const int fnRight = textRight - dotReserve;
        // Guarantee at least 8 px between the frame number and the filename.
        int fnLeft = textX + numW + 8;
        if (isDng) {
            if (fnRight - fnLeft > 42) {
                const QRect dbadge(fnLeft, indexTop + 2, 26, 14);
                p.fillRect(dbadge, QColor(0x18, 0x18, 0x18));
                p.setPen(QPen(QColor(0x4E, 0x4E, 0x4E), 1.0));
                p.setBrush(Qt::NoBrush);
                p.drawRect(dbadge.adjusted(0, 0, -1, -1));
                QFont dbFont = fileFont.font;
                dbFont.setPixelSize(8);
                dbFont.setWeight(QFont::Bold);
                p.setFont(dbFont);
                p.setPen(QColor(0xD8, 0xD8, 0xD8));
                p.drawText(dbadge, Qt::AlignCenter, QStringLiteral("DNG"));
                fnLeft += 26 + 5;
            }
        }
        if (fnRight - fnLeft > 8) {
            const QString fileName = item.fileName.isEmpty() ? item.path : item.fileName;
            const QString elided = fileFont.metrics.elidedText(fileName, Qt::ElideMiddle, fnRight - fnLeft);
            p.setFont(fileFont.font);
            drawTextRightVC(p, QRect(fnLeft, indexTop, fnRight - fnLeft, kIndexLine),
                            fileFont.metrics, QColor(0xD6, 0xD6, 0xD6), elided);
        }
        p.restore();

        // ---- Lower metadata band: clipped to this frame's own content ----
        p.save();
        p.setClipRect(QRect(contentX, rebateTop, contentW, kRebateLine));
        const FontSet& rebateFs = (columns >= 8 ? rebateCompactFont : rebateFont);
        const QString camera = (entry && !entry->failed) ? shortenCamera(entry->camera) : QString();
        const QString iso = (entry && !entry->failed) ? entry->iso.trimmed() : QString();
        const bool showRightMark = columns <= 5;
        const int rightMarkW = showRightMark ? rightRebateFont.metrics.horizontalAdvance(rightRebate) : 0;
        int leftMax = textW - (showRightMark ? rightMarkW + 12 : 0);
        if (leftMax < 48) {
            // Not enough room for CF 400 with a 12 px clearance: drop it.
            leftMax = textW;
        }
        const bool drawRightMark = showRightMark && leftMax == textW - (rightMarkW + 12);
        if (leftMax > 8) {
            p.setFont(rebateFs.font);
            QList<TextPiece> pieces;
            const QColor rebateNeutral(0xC8, 0xC8, 0xC8);
            if (camera.isEmpty() && iso.isEmpty()) {
                pieces = makeExifPieces({QStringLiteral("CUTTING FLOOR · SAFETY FILM")}, {}, {}, rebateNeutral);
            } else {
                pieces = makeExifPieces({}, camera, iso.isEmpty() ? QStringList{} : QStringList{iso}, rebateNeutral);
                if (piecesWidth(rebateFs.metrics, pieces) > leftMax && !camera.isEmpty()) {
                    const QStringList toks = camera.split(QLatin1Char(' '), Qt::SkipEmptyParts);
                    if (toks.size() >= 3) {
                        const QString compact = toks.first() + QLatin1Char(' ') + toks.last();
                        const auto candidate = makeExifPieces(
                            {}, compact, iso.isEmpty() ? QStringList{} : QStringList{iso}, rebateNeutral);
                        if (piecesWidth(rebateFs.metrics, candidate) <= leftMax)
                            pieces = candidate;
                    }
                }
            }
            drawPiecesLeftVC(p, QRect(textX, rebateTop, leftMax, kRebateLine),
                             rebateFs.metrics, pieces);
        }
        if (drawRightMark) {
            p.setFont(rightRebateFont.font);
            drawTextRightVC(p, QRect(textX, rebateTop, textW, kRebateLine),
                            rightRebateFont.metrics, QColor(0xAE, 0xAE, 0xAE), rightRebate);
        }
        p.restore();

        // Wax-pencil pick ring: hugs the actual photo, fits inside frameGap.
        if (picks.contains(item.path))
            drawWaxRing(p, imgRect, item.path.isEmpty() ? item.fileName : item.path);

        // Focus / hover brackets sit strictly around the actual imageRect.
        if (orig == currentRow) {
            drawBrackets(p, imgRect, QColor(0xEA, 0xEA, 0xEA), 2.0, 11.0);
        } else if (orig == hoverRow) {
            drawBrackets(p, imgRect, QColor(0x5E, 0x5E, 0x5E), 1.0, 11.0);
        }
    }

    void drawImageFrame(QPainter& p, const QRect& r)
    {
        const QColor c(0x2A, 0x2A, 0x2A);
        // Thin 1 px frame 1 px outside the photo itself.
        const QRect fr = r.adjusted(-1, -1, 1, 1);
        p.fillRect(fr.x(), fr.y(), fr.width(), 1, c);
        p.fillRect(fr.x(), fr.y() + fr.height() - 1, fr.width(), 1, c);
        p.fillRect(fr.x(), fr.y(), 1, fr.height(), c);
        p.fillRect(fr.x() + fr.width() - 1, fr.y(), 1, fr.height(), c);
    }

    void drawBrackets(QPainter& p, const QRect& photoRect, const QColor& color, double penWidth, double len)
    {
        QRectF br = QRectF(photoRect).adjusted(-2.0, -2.0, 2.0, 2.0);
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
        const double baseExpand = nextRange(rng, 1.6, 2.0);
        const double globalAngle = nextRange(rng, -0.008, 0.008);
        static const QColor colors[3] = {
            QColor(0xC9, 0x28, 0x20),
            QColor(0xD0, 0x2C, 0x22),
            QColor(0xD6, 0x33, 0x2A)
        };

        p.save();
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setBrush(Qt::NoBrush);
        for (int stroke = 0; stroke < 3; ++stroke) {
            double ex = baseExpand + nextRange(rng, -0.25, 0.25);
            if (ex < 1.0)
                ex = 1.0;
            const double l = imgRect.x() - ex + nextRange(rng, -0.25, 0.25);
            const double t = imgRect.y() - ex + nextRange(rng, -0.25, 0.25);
            const double r = imgRect.x() + imgRect.width() + ex + nextRange(rng, -0.25, 0.25);
            const double b = imgRect.y() + imgRect.height() + ex + nextRange(rng, -0.25, 0.25);
            const double angle = globalAngle + nextRange(rng, -0.008, 0.008);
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
            const double width = nextRange(rng, 1.8, 2.2);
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
        if (statusTextForRow(hoverRow).isEmpty())
            return;
        const QList<TextPiece> pieces = statusPiecesForRow(hoverRow);
        if (pieces.isEmpty())
            return;
        const int vw = q->viewport()->width();
        const int vh = q->viewport()->height();
        const int maxTextW = std::max(40, vw - 20 - 16);
        const int tw = std::min(maxTextW, piecesWidth(statusFont.metrics, pieces));
        const int th = statusFont.metrics.height();
        const int boxW = std::min(vw - 2, tw + 16);
        const int boxH = th + 8;
        const QRect box(10, std::max(0, vh - 10 - boxH), boxW, boxH);
        p.fillRect(box, QColor(0x11, 0x11, 0x11, 240));
        p.setPen(QPen(QColor(0x3A, 0x3A, 0x3A), 1.0));
        p.setBrush(Qt::NoBrush);
        p.drawRect(box.adjusted(0, 0, -1, -1));
        p.setFont(statusFont.font);
        drawPiecesLeftVC(p, box.adjusted(8, 0, -8, 0), statusFont.metrics, pieces);
    }

    void paintPreview(QPainter& p)
    {
        const QRect vpRect = q->viewport()->rect();
        lastPreviewImageRect = QRect();
        if (currentRow < 0 || currentRow >= items.size())
            return;

        const int orig = currentRow;
        const ContactSheetItem& item = items.at(orig);
        const int turns = rotations.value(item.path, 0);
        const QString thumbKey = keys.at(orig);
        const ThumbEntry* thumb = lookupEntry(thumbKey);
        const QString pkey = previewCacheKey(thumbKey, sheetMode);
        const PreviewEntry* pe = lookupPreview(pkey);

        int fullW = 0;
        int fullH = 0;
        QString camera;
        QString iso;
        QString aperture;
        QString exposure;
        QString exposureBias;
        if (thumb && !thumb->failed) {
            fullW = thumb->fullWidth;
            fullH = thumb->fullHeight;
            camera = thumb->camera;
            iso = thumb->iso;
            aperture = thumb->aperture;
            exposure = thumb->exposure;
            exposureBias = thumb->exposureBias;
        }
        if (pe && !pe->failed) {
            if (pe->fullWidth > 0 && pe->fullHeight > 0) {
                fullW = pe->fullWidth;
                fullH = pe->fullHeight;
            }
            if (!pe->camera.isEmpty())
                camera = pe->camera;
            if (!pe->iso.isEmpty())
                iso = pe->iso;
            if (!pe->aperture.isEmpty())
                aperture = pe->aperture;
            if (!pe->exposure.isEmpty())
                exposure = pe->exposure;
            if (!pe->exposureBias.isEmpty())
                exposureBias = pe->exposureBias;
        }
        if (turns % 2 == 1)
            std::swap(fullW, fullH);

        const bool picked = picks.contains(item.path);
        const int barH = 66;
        const int sideMargin = 48;
        const int topMargin = 26;
        const QRect bar(0, vpRect.height() - barH, vpRect.width(), barH);
        const QRect avail(sideMargin, topMargin,
                          std::max(1, vpRect.width() - 2 * sideMargin),
                          std::max(1, vpRect.height() - topMargin - barH - 20));

        const QImage* source = nullptr;
        bool fromSharp = false;
        const QImage* thumbPix = nullptr;
        if (thumb && !thumb->failed) {
            const QImage& t = sheetMode == ContactSheetWidget::SheetMode::BlackWhite ? thumb->bw : thumb->color;
            if (!t.isNull())
                thumbPix = &t;
        }
        if (pe && !pe->failed && !pe->image.isNull()) {
            source = &pe->image;
            fromSharp = true;
        } else if (thumbPix) {
            source = thumbPix;
        }

        QRect imgRect;
        if (source && source->width() > 0 && source->height() > 0) {
            const int rotW = (turns % 2 == 1) ? source->height() : source->width();
            const int rotH = (turns % 2 == 1) ? source->width() : source->height();
            const double scale = std::min(static_cast<double>(avail.width()) / rotW,
                                          static_cast<double>(avail.height()) / rotH);
            int iw = std::max(1, static_cast<int>(std::lround(rotW * scale)));
            int ih = std::max(1, static_cast<int>(std::lround(rotH * scale)));
            iw = std::min(iw, avail.width());
            ih = std::min(ih, avail.height());
            imgRect = QRect(avail.x() + (avail.width() - iw) / 2, avail.y() + (avail.height() - ih) / 2, iw, ih);
            const QSize preSize = (turns % 2 == 1) ? QSize(imgRect.height(), imgRect.width()) : imgRect.size();
            auto scaledOrFallback = [&](const QString& key, const QImage& src) {
                QPixmap pm = scaledPixmap(key, src, preSize, sheetMode);
                if (pm.isNull()) {
                    const QImage fallbackImg = src.scaled(preSize, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
                    pm = QPixmap::fromImage(fallbackImg);
                }
                return pm;
            };

            if (fromSharp) {
                const bool fading = previewFadeKey == pkey && previewSharpAlpha < 0.999 && thumbPix != nullptr;
                if (fading) {
                    const QPixmap under = scaledOrFallback(thumbKey, *thumbPix);
                    drawRotatedPixmap(p, imgRect, under, turns);
                    const QPixmap sharp = scaledOrFallback(QStringLiteral("pv|") + pkey, *source);
                    p.save();
                    p.setOpacity(std::clamp(previewSharpAlpha, 0.0, 1.0));
                    drawRotatedPixmap(p, imgRect, sharp, turns);
                    p.restore();
                } else {
                    const QPixmap sharp = scaledOrFallback(QStringLiteral("pv|") + pkey, *source);
                    drawRotatedPixmap(p, imgRect, sharp, turns);
                }
            } else if (thumbPix) {
                const QPixmap scaled = scaledOrFallback(thumbKey, *thumbPix);
                drawRotatedPixmap(p, imgRect, scaled, turns);
            }
            drawImageFrame(p, imgRect);
        } else {
            int pw = avail.width();
            int ph = std::max(1, static_cast<int>(std::lround(pw * 2.0 / 3.0)));
            if (ph > avail.height()) {
                ph = avail.height();
                pw = std::max(1, static_cast<int>(std::lround(ph * 1.5)));
            }
            imgRect = QRect(avail.x() + (avail.width() - pw) / 2, avail.y() + (avail.height() - ph) / 2, pw, ph);
            p.fillRect(imgRect, QColor(0x0A, 0x0A, 0x0A));
            QColor border(0x2A, 0x2A, 0x2A);
            p.fillRect(imgRect.x(), imgRect.y(), imgRect.width(), 1, border);
            p.fillRect(imgRect.x(), imgRect.y() + imgRect.height() - 1, imgRect.width(), 1, border);
            p.fillRect(imgRect.x(), imgRect.y(), 1, imgRect.height(), border);
            p.fillRect(imgRect.x() + imgRect.width() - 1, imgRect.y(), 1, imgRect.height(), border);
            QString msg = (pe && pe->failed) ? QStringLiteral("Unreadable image") : QStringLiteral("Loading preview…");
            p.setFont(previewHintFont.font);
            drawTextCenterVC(p, imgRect, previewHintFont.metrics, QColor(0xC0, 0xC0, 0xC0), msg);
        }

        if (imgRect.isValid())
            lastPreviewImageRect = imgRect.adjusted(-14, -14, 14, 14);

        if (picked && imgRect.isValid())
            drawWaxRing(p, imgRect, item.path.isEmpty() ? item.fileName : item.path);

        // Thin translucent info strip with frame number, file and EXIF.
        p.fillRect(bar, QColor(0x00, 0x00, 0x00, 195));
        p.fillRect(bar.x(), bar.y(), bar.width(), 1, QColor(0x2E, 0x2E, 0x2E));

        const QString num = QStringLiteral("%1").arg(orig + 1, 2, 10, QLatin1Char('0'));
        const QString fileName = item.fileName.isEmpty() ? item.path : item.fileName;
        QStringList before;
        before << num << fileName;
        if (fullW > 0 && fullH > 0)
            before << QStringLiteral("%1 × %2").arg(fullW).arg(fullH);
        QStringList after;
        if (!iso.isEmpty())
            after << iso;
        if (!aperture.isEmpty())
            after << aperture;
        if (!exposure.isEmpty())
            after << exposure;
        if (!exposureBias.isEmpty())
            after << exposureBias;

        const int infoX = 28;
        const int badgeW = picked ? 58 : 0;
        const int infoRightReserve = 28 + (picked ? badgeW + 12 : 0);
        const int infoW = std::max(40, bar.width() - infoX - infoRightReserve);
        p.setFont(previewInfoFont.font);
        drawPiecesLeftVC(p, QRect(infoX, bar.y() + 10, infoW, 22), previewInfoFont.metrics,
                         makeExifPieces(before, camera, after));

        if (picked) {
            const QRect badge(bar.x() + bar.width() - 28 - badgeW, bar.y() + 10, badgeW, 22);
            p.fillRect(badge, QColor(0xC9, 0x28, 0x20));
            p.setPen(QPen(QColor(0xE0, 0x4A, 0x40), 1.0));
            p.setBrush(Qt::NoBrush);
            p.drawRect(badge.adjusted(0, 0, -1, -1));
            p.setFont(previewPickFont.font);
            drawTextCenterVC(p, badge, previewPickFont.metrics, QColor(0xFF, 0xFF, 0xFF), QStringLiteral("PICK"));
        }

        p.setFont(previewHintFont.font);
        drawTextLeftVC(p, QRect(infoX, bar.y() + 36, std::max(40, bar.width() - 2 * infoX), 20),
                       previewHintFont.metrics, QColor(0xC0, 0xC0, 0xC0),
                       QStringLiteral("←/→: Next · R / К: Rotate · P: Pick · Enter: Develop"));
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
                res.aperture = exif.aperture;
                res.exposure = exif.exposure;
                res.exposureBias = exif.exposureBias;
                res.rebateLeft = buildRebateLeft(exif);

                const QImage color = img.format() == QImage::Format_RGB888
                                         ? img
                                         : img.convertToFormat(QImage::Format_RGB888);
                QImage bw = makeMonoImage(color);
                if (color.isNull() || bw.isNull()) {
                    res.error = QStringLiteral("Image conversion failed");
                } else {
                    res.colorImage = color;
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

class PreviewTask : public QRunnable {
public:
    PreviewTask(QPointer<ContactSheetWidget> guard, ContactSheetImpl* impl, quint64 generation,
                QString cacheKey, QString path, ContactSheetWidget::SheetMode mode,
                std::shared_ptr<JobToken> token)
        : m_guard(std::move(guard))
        , m_impl(impl)
        , m_generation(generation)
        , m_cacheKey(std::move(cacheKey))
        , m_path(std::move(path))
        , m_mode(mode)
        , m_token(std::move(token))
    {
    }

    void run() override
    {
        PreviewResult res;
        if (m_token && m_token->cancelled.load(std::memory_order_relaxed)) {
            res.cancelled = true;
        } else {
            QString error;
            QImage img = cf::ImageIO::decodeScaled(m_path, kPreviewDecodeDim, &error);
            if (img.isNull()) {
                res.error = error.isEmpty() ? QStringLiteral("Unreadable image") : error;
            } else if (m_token && m_token->cancelled.load(std::memory_order_relaxed)) {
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
                res.camera = exif.camera;
                res.iso = exif.iso;
                res.aperture = exif.aperture;
                res.exposure = exif.exposure;
                res.exposureBias = exif.exposureBias;

                const QImage color = img.format() == QImage::Format_RGB888
                                         ? img
                                         : img.convertToFormat(QImage::Format_RGB888);
                QImage out = m_mode == ContactSheetWidget::SheetMode::BlackWhite ? makeMonoImage(color) : color;
                if (color.isNull() || out.isNull()) {
                    res.error = QStringLiteral("Image conversion failed");
                } else {
                    res.image = out;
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
        const QString key = m_cacheKey;
        std::shared_ptr<JobToken> token = m_token;
        QMetaObject::invokeMethod(
            app,
            [guard, impl, gen, key, token, res = std::move(res)]() mutable {
                if (guard && impl)
                    impl->handlePreviewResult(gen, key, token, std::move(res));
            },
            Qt::QueuedConnection);
    }

private:
    QPointer<ContactSheetWidget> m_guard;
    ContactSheetImpl* m_impl;
    quint64 m_generation;
    QString m_cacheKey;
    QString m_path;
    ContactSheetWidget::SheetMode m_mode;
    std::shared_ptr<JobToken> m_token;
};

} // namespace

void ContactSheetImpl::launchDecode(const QString& key, const QString& path, const std::shared_ptr<JobToken>& token)
{
    pool->start(new DecodeTask(QPointer<ContactSheetWidget>(q), this, generation, key, path, token));
}

void ContactSheetImpl::launchPreview(const QString& cacheKey, const QString& path,
                                     const std::shared_ptr<JobToken>& token)
{
    int priority = 1;
    if (previewActive && currentRow >= 0 && currentRow < items.size() && isRowVisible(currentRow)
        && cacheKey == previewCacheKey(keys.at(currentRow), sheetMode)) {
        priority = 2;
    }
    pool->start(new PreviewTask(QPointer<ContactSheetWidget>(q), this, generation, cacheKey, path, sheetMode, token),
                priority);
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
    setAttribute(Qt::WA_AcceptTouchEvents, true);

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

    cf::touch::enableTouchScroll(this, Qt::Vertical);
    cf::touch::setTouchScrollDragStart(this, 10);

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
    if (d && d->watchedWindow && watched == d->watchedWindow) {
        switch (event->type()) {
        case QEvent::WindowActivate:
        case QEvent::Show:
        case QEvent::WindowStateChange:
            d->pump();
            break;
        case QEvent::WindowDeactivate:
            d->pauseDecoding();
            break;
        default:
            break;
        }
    }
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
        case QEvent::TouchBegin:
        case QEvent::TouchUpdate:
        case QEvent::TouchEnd:
        case QEvent::TouchCancel: {
            const bool handled = d->handleTouch(static_cast<QTouchEvent*>(event));
            if (handled)
                event->accept();
            return handled;
        }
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
    if (key == Qt::Key_Space && event->isAutoRepeat()) {
        event->accept();
        return;
    }
    const Qt::KeyboardModifiers mods = event->modifiers();
    if (mods & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier)) {
        QAbstractScrollArea::keyPressEvent(event);
        return;
    }
    if (key == Qt::Key_Space) {
        event->accept();
        if (!d->previewActive)
            d->startPreview();
        return;
    }
    if (d->previewActive) {
        event->accept();
        if (key == Qt::Key_Escape) {
            d->stopPreview();
            return;
        }
        if (key == Qt::Key_Left || key == Qt::Key_Up) {
            d->navigatePreview(-1);
            return;
        }
        if (key == Qt::Key_Right || key == Qt::Key_Down) {
            d->navigatePreview(+1);
            return;
        }
        if (isCyrillicRotateKey(event)) {
            if (!event->isAutoRepeat() && d->currentRow >= 0)
                emit rotateRequested(d->currentRow, mods.testFlag(Qt::ShiftModifier) ? -1 : +1);
            return;
        }
        if (key == Qt::Key_P) {
            if (!event->isAutoRepeat() && d->currentRow >= 0)
                togglePickAt(d->currentRow);
            return;
        }
        if (key == Qt::Key_Delete || key == Qt::Key_Backspace) {
            if (!event->isAutoRepeat()) {
                const int row = d->currentRow;
                d->stopPreview();
                if (row >= 0)
                    emit deleteRequested(row);
            }
            return;
        }
        if (key == Qt::Key_D || key == Qt::Key_Return || key == Qt::Key_Enter) {
            if (event->isAutoRepeat())
                return;
            const int row = d->currentRow;
            d->stopPreview();
            if (row >= 0)
                emit rowActivated(row);
            return;
        }
        return;
    }

    if (key == Qt::Key_Delete || key == Qt::Key_Backspace) {
        if (event->isAutoRepeat()) {
            event->accept();
            return;
        }
        if (d->currentRow >= 0) {
            emit deleteRequested(d->currentRow);
            event->accept();
            return;
        }
        QAbstractScrollArea::keyPressEvent(event);
        return;
    }

    if (isCyrillicRotateKey(event)) {
        if (event->isAutoRepeat()) {
            event->accept();
            return;
        }
        if (d->currentRow >= 0) {
            emit rotateRequested(d->currentRow, mods.testFlag(Qt::ShiftModifier) ? -1 : +1);
            event->accept();
            return;
        }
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
        const int oldRow = d->currentRow;
        d->currentRow = orig;
        d->ensureRowVisible(orig);
        d->pump();
        d->updateRow(oldRow);
        d->updateRow(orig);
        if (oldRow < 0 || !d->isRowVisible(oldRow))
            viewport()->update();
        emit currentRowChanged(orig);
    }
}

void ContactSheetWidget::keyReleaseEvent(QKeyEvent* event)
{
    if (!d) {
        QAbstractScrollArea::keyReleaseEvent(event);
        return;
    }
    if (event->key() == Qt::Key_Space) {
        if (event->isAutoRepeat()) {
            event->accept();
            return;
        }
        if (d->previewActive)
            d->stopPreview();
        event->accept();
        return;
    }
    QAbstractScrollArea::keyReleaseEvent(event);
}

void ContactSheetWidget::focusOutEvent(QFocusEvent* event)
{
    if (d)
        d->stopPreview();
    QAbstractScrollArea::focusOutEvent(event);
}

void ContactSheetWidget::hideEvent(QHideEvent* event)
{
    if (d) {
        d->stopPreview();
        d->pauseDecoding();
    }
    QAbstractScrollArea::hideEvent(event);
}

void ContactSheetWidget::showEvent(QShowEvent* event)
{
    if (d) {
        QWidget* win = window();
        if (win && d->watchedWindow != win) {
            if (d->watchedWindow)
                d->watchedWindow->removeEventFilter(this);
            d->watchedWindow = win;
            win->installEventFilter(this);
        }
        d->pump();
    }
    QAbstractScrollArea::showEvent(event);
}

void ContactSheetWidget::startPreview()
{
    if (d)
        d->startPreview();
}

void ContactSheetWidget::stopPreview()
{
    if (d)
        d->stopPreview();
}

bool ContactSheetWidget::isPreviewActive() const
{
    return d && d->previewActive;
}

void ContactSheetWidget::navigatePreview(int delta)
{
    if (d)
        d->navigatePreview(delta);
}

void ContactSheetWidget::setItems(const QList<ContactSheetItem>& items, int currentRow)
{
    if (!d)
        return;
    if (d->previewActive)
        d->stopPreview();
    if (d->previewFadeTimer)
        d->previewFadeTimer->stop();
    d->previewSharpAlpha = 1.0;
    d->previewFadeKey.clear();
    for (auto it = d->previewTokens.begin(); it != d->previewTokens.end(); ++it)
        it.value()->cancelled.store(true, std::memory_order_relaxed);
    d->previewTokens.clear();
    d->previewRequested.clear();
    d->previewInFlight = 0;
    d->clearPreviewCache();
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
    d->aspectByKey.clear();
    for (const QString& key : d->keys) {
        const auto cit = d->cache.find(key);
        if (cit != d->cache.end() && !cit.value()->failed) {
            const int cls = aspectClassForSize(cit.value()->fullWidth, cit.value()->fullHeight);
            if (cls > 0)
                d->aspectByKey.insert(key, cls);
        }
    }
    d->slotAspect = 4.0 / 3.0;
    d->recomputeSlotAspect(false);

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
    const int old = d->currentRow;
    d->currentRow = r;
    if (r >= 0 && scrollToIt)
        d->centerOnRow(r);
    d->pump();
    d->updateRow(old);
    d->updateRow(r);
    if (old != r && (old < 0 || !d->isRowVisible(old)) && (r < 0 || !d->isRowVisible(r)))
        viewport()->update();
    else if (old == r)
        viewport()->update();
}

void ContactSheetWidget::setPicks(const QSet<QString>& picks)
{
    if (!d)
        return;
    if (d->filterMode == FilterMode::Picks) {
        d->picks = picks;
        d->refreshVisibility(false);
        return;
    }
    for (int i = 0; i < d->items.size(); ++i) {
        const QString& path = d->items.at(i).path;
        if (d->picks.contains(path) != picks.contains(path))
            d->updateRow(i);
    }
    d->picks = picks;
    if (d->previewActive)
        viewport()->update();
}

QSet<QString> ContactSheetWidget::picks() const
{
    return d ? d->picks : QSet<QString>();
}

void ContactSheetWidget::setSavedStates(const QHash<QString, QString>& states)
{
    if (!d)
        return;
    d->savedStates.clear();
    for (auto it = states.constBegin(); it != states.constEnd(); ++it) {
        if (it.key().trimmed().isEmpty())
            continue;
        const QString path = QDir::cleanPath(QFileInfo(it.key()).absoluteFilePath());
        d->savedStates.insert(path, it.value().trimmed().compare(QStringLiteral("overwritten"), Qt::CaseInsensitive) == 0
                                       ? QStringLiteral("overwritten")
                                       : QStringLiteral("saved"));
    }
    if (d->previewActive || d->hoverRow >= 0)
        d->updateTooltip();
    viewport()->update();
}

void ContactSheetWidget::forgetPaths(const QStringList& paths)
{
    if (!d)
        return;
    d->forgetPaths(paths);
    viewport()->update();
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
    if (d->filterMode == FilterMode::All) {
        d->updateRow(row);
        if (d->previewActive)
            viewport()->update();
    } else {
        d->refreshVisibility(false);
    }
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
    if (d->previewActive) {
        d->previewSharpAlpha = 1.0;
        d->previewFadeKey.clear();
        d->previewBackdropDirty = true;
        if (d->previewFadeTimer)
            d->previewFadeTimer->stop();
        d->schedulePreview();
    }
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

void ContactSheetWidget::setRotations(const QHash<QString, int>& rotations)
{
    if (!d)
        return;
    d->rotations.clear();
    for (auto it = rotations.constBegin(); it != rotations.constEnd(); ++it) {
        const int turns = ((it.value() % 4) + 4) % 4;
        if (turns != 0)
            d->rotations.insert(QFileInfo(it.key()).absoluteFilePath(), turns);
    }
    if (d->previewActive)
        d->previewBackdropDirty = true;
    viewport()->update();
}

QHash<QString, int> ContactSheetWidget::rotations() const
{
    return d ? d->rotations : QHash<QString, int>();
}

bool ContactSheetWidget::isTouchSequenceActive() const
{
    return d && d->touchSequenceActive;
}

bool ContactSheetWidget::isTouchPinching() const
{
    return d && d->touchPinchActive;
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
        d->cellContentBounds(c, left, width);
        const int rowTop = kPadTop + r * d->rowPitch - d->scrollY();
        const int gateY = rowTop + d->gateTopOffset();
        return viewport()->mapToGlobal(QPoint(left + width / 2, gateY + d->gateH / 2));
    }
    return viewport()->mapToGlobal(viewport()->rect().center());
}
