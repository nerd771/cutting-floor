// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/histogramwidget.h"

#include <QImage>
#include <QPainter>
#include <QPolygonF>

#include <algorithm>
#include <cmath>

namespace {

constexpr int kFrame = 1;
constexpr int kClipMarkerSize = 6;
constexpr double kClipVisibleThreshold = 0.002; // 0.2 % of sampled pixels

// Restrained additive channel tints (base RGB + opacity 0..255). Overlaps
// brighten naturally: R+G -> warm yellow, G+B -> teal, R+B -> mauve and the
// triple overlap settles around a neutral mid grey (127, 125, 133) so the
// bright luma outline stays readable on top.
struct TintSpec {
    int r, g, b, alpha;
};
constexpr TintSpec kRedTint{224, 52, 42, 100};
constexpr TintSpec kGreenTint{48, 182, 76, 96};
constexpr TintSpec kBlueTint{54, 92, 224, 100};

const QColor kBackground(0x13, 0x13, 0x13);
const QColor kFrameColor(0x2E, 0x2E, 0x2E);
const QColor kBaselineColor(0x3C, 0x3C, 0x3C);
const QColor kLumaColor(0xF0, 0xF0, 0xF0);
const QColor kMarkerColor(0xFF, 0xFF, 0xFF);

// Opaque dark-grey plot ground (ARGB32 premultiplied bytes). Additive channel
// tints are OR-ed/added onto the low RGB bytes without carries.
constexpr QRgb kPlotBase = 0xFF131313u;
constexpr QRgb kGridPixel = 0xFF232323u;

// Coverage 0..256 -> premultiplied, packed additive RGB. Every component sum
// stays below 256, so the three packed values can be added without carries.
struct TintTable {
    QRgb lut[257] = {};
    constexpr TintTable() = default;
    constexpr explicit TintTable(const TintSpec& t)
    {
        constexpr int denom = 255 * 256;
        for (int i = 0; i <= 256; ++i) {
            const int r = (t.r * t.alpha * i + denom / 2) / denom;
            const int g = (t.g * t.alpha * i + denom / 2) / denom;
            const int b = (t.b * t.alpha * i + denom / 2) / denom;
            lut[i] = (QRgb(r) << 16) | (QRgb(g) << 8) | QRgb(b);
        }
    }
};
constexpr TintTable kRedTable(kRedTint);
constexpr TintTable kGreenTable(kGreenTint);
constexpr TintTable kBlueTable(kBlueTint);

// Mild tone curve n^0.75 built from two square roots (cheaper than pow).
inline float shaped(float n)
{
    const float s = std::sqrt(n);
    return s * std::sqrt(s);
}

inline int clampCoverage(int v)
{
    return v < 0 ? 0 : (v > 256 ? 256 : v);
}

} // namespace

HistogramWidget::HistogramWidget(QWidget* parent)
    : QWidget(parent)
{
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    setMinimumHeight(64);
    setAttribute(Qt::WA_OpaquePaintEvent, true);
    setFocusPolicy(Qt::NoFocus);
}

QSize HistogramWidget::sizeHint() const
{
    return QSize(180, 72);
}

QSize HistogramWidget::minimumSizeHint() const
{
    return QSize(96, 64);
}

void HistogramWidget::setHistogram(const cf::HistogramData& data)
{
    m_data = data;
    update();
}

void HistogramWidget::clear()
{
    if (m_data.empty && m_data.samples == 0)
        return;
    m_data.clear();
    update();
}

void HistogramWidget::paintEvent(QPaintEvent* /*event*/)
{
    const QRect r = rect();
    if (r.width() <= 0 || r.height() <= 0)
        return;

    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, false);

    // 1. Dark graphite ground and a crisp 1px frame on the outer pixels.
    p.fillRect(r, kBackground);
    p.setPen(kFrameColor);
    p.setBrush(Qt::NoBrush);
    p.drawRect(r.adjusted(0, 0, -1, -1));

    const QRect plot = r.adjusted(kFrame, kFrame, -kFrame, -kFrame);
    const int pw = plot.width();
    const int ph = plot.height();
    if (pw <= 0 || ph <= 0)
        return;

    // 2. Clipping markers: small white triangles tucked into the bottom corners.
    const auto drawClipMarkers = [&]() {
        const bool shadow = m_data.shadowClipped > kClipVisibleThreshold;
        const bool highlight = m_data.highlightClipped > kClipVisibleThreshold;
        if (!shadow && !highlight)
            return;
        p.save();
        p.setRenderHint(QPainter::Antialiasing, false);
        p.setCompositionMode(QPainter::CompositionMode_SourceOver);
        p.setClipRect(plot);
        p.setPen(Qt::NoPen);
        p.setBrush(kMarkerColor);
        const int s = std::min(kClipMarkerSize, std::min(pw, ph));
        const qreal l = plot.left();
        const qreal t = plot.top();
        const qreal rt = l + pw; // right boundary (exclusive)
        const qreal b = t + ph;  // bottom boundary (exclusive)
        if (shadow) {
            const QPointF tri[3] = {QPointF(l, b), QPointF(l + s, b), QPointF(l, b - s)};
            p.drawPolygon(tri, 3);
        }
        if (highlight) {
            const QPointF tri[3] = {QPointF(rt, b), QPointF(rt - s, b), QPointF(rt, b - s)};
            p.drawPolygon(tri, 3);
        }
        p.restore();
    };

    // 3. Robust peak: ignore bins 0 and 255 so clipping spikes do not flatten
    //    the curve; only fall back to them when nothing else has samples.
    quint32 interiorPeak = 0;
    quint32 overallPeak = 0;
    const bool hasData = !m_data.empty && m_data.samples > 0;
    if (hasData) {
        for (int i = 0; i < 256; ++i) {
            const quint32 m = std::max(std::max(m_data.r[i], m_data.g[i]),
                                       std::max(m_data.b[i], m_data.luma[i]));
            if (m == 0)
                continue;
            overallPeak = std::max(overallPeak, m);
            if (i > 0 && i < 255)
                interiorPeak = std::max(interiorPeak, m);
        }
    }

    if (!hasData || overallPeak == 0) {
        // Flat baseline only.
        p.setPen(kBaselineColor);
        const int y = plot.top() + ph - 1;
        p.drawLine(plot.left(), y, plot.left() + pw - 1, y);
        if (hasData)
            drawClipMarkers();
        return;
    }

    // 4. Shaped curve heights per bin (0..1), clamped at the robust peak.
    const float invPeak = 1.0f / static_cast<float>(interiorPeak > 0 ? interiorPeak : overallPeak);
    float sr[256];
    float sg[256];
    float sb[256];
    float sl[256];
    bool hasLuma = false;
    for (int i = 0; i < 256; ++i) {
        sr[i] = shaped(std::min(1.0f, static_cast<float>(m_data.r[i]) * invPeak));
        sg[i] = shaped(std::min(1.0f, static_cast<float>(m_data.g[i]) * invPeak));
        sb[i] = shaped(std::min(1.0f, static_cast<float>(m_data.b[i]) * invPeak));
        sl[i] = shaped(std::min(1.0f, static_cast<float>(m_data.luma[i]) * invPeak));
        hasLuma = hasLuma || m_data.luma[i] > 0;
    }

    // 5. Plot buffer: black ground, faint grid at 25 / 50 / 75 %, additive
    //    R/G/B column fills with 1/256 px coverage anti-aliasing on the curve
    //    tops. Blitting this opaque buffer is far cheaper than three >256-point
    //    anti-aliased polygons in CompositionMode_Plus.
    QImage buf(pw, ph, QImage::Format_ARGB32_Premultiplied);
    buf.fill(kPlotBase);
    {
        uchar* const bits = buf.bits();
        const int bpl = static_cast<int>(buf.bytesPerLine());
        for (int k = 1; k <= 3; ++k) {
            const int gx = (pw * k) / 4;
            if (gx >= pw)
                continue;
            for (int y = 0; y < ph; ++y)
                *reinterpret_cast<QRgb*>(bits + y * bpl + gx * 4) = kGridPixel;
        }

        const float xToBin = (pw > 1) ? 255.0f / static_cast<float>(pw - 1) : 0.0f;
        const float scale = static_cast<float>(ph) * 256.0f; // fixed point: pixels * 256
        uchar* const bottom = bits + (ph - 1) * bpl;

        for (int x = 0; x < pw; ++x) {
            const float f = static_cast<float>(x) * xToBin;
            int i0 = static_cast<int>(f);
            if (i0 >= 255)
                i0 = 254;
            const float frac = f - static_cast<float>(i0);
            const float w0 = 1.0f - frac;

            const int hr = static_cast<int>((sr[i0] * w0 + sr[i0 + 1] * frac) * scale + 0.5f);
            const int hg = static_cast<int>((sg[i0] * w0 + sg[i0 + 1] * frac) * scale + 0.5f);
            const int hb = static_cast<int>((sb[i0] * w0 + sb[i0 + 1] * frac) * scale + 0.5f);

            const int hmax = std::max(hr, std::max(hg, hb));
            if (hmax <= 0)
                continue;
            int n = (hmax + 255) >> 8; // rows touched by at least one channel
            if (n > ph)
                n = ph;

            uchar* row = bottom;
            for (int k = 0; k < n; ++k, row -= bpl) {
                const int shift = k << 8;
                const QRgb add = kRedTable.lut[clampCoverage(hr - shift)]
                                 + kGreenTable.lut[clampCoverage(hg - shift)]
                                 + kBlueTable.lut[clampCoverage(hb - shift)];
                *reinterpret_cast<QRgb*>(row + x * 4) = kPlotBase | add;
            }
        }
    }
    p.drawImage(plot.topLeft(), buf);

    // 6. 1px luma outline on top.
    if (hasLuma) {
        const qreal baselineY = plot.top() + ph - 0.5;
        const qreal amp = ph - 1;
        QPolygonF outline;
        outline.reserve(pw);
        for (int x = 0; x < pw; ++x) {
            const float f = static_cast<float>(x) * ((pw > 1) ? 255.0f / static_cast<float>(pw - 1) : 0.0f);
            int i0 = static_cast<int>(f);
            if (i0 >= 255)
                i0 = 254;
            const float frac = f - static_cast<float>(i0);
            const float sv = sl[i0] * (1.0f - frac) + sl[i0 + 1] * frac;
            outline.append(QPointF(plot.left() + x + 0.5, baselineY - static_cast<qreal>(sv) * amp));
        }
        QPen lumaPen(kLumaColor);
        lumaPen.setWidthF(1.0);
        lumaPen.setJoinStyle(Qt::RoundJoin);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(lumaPen);
        p.setBrush(Qt::NoBrush);
        p.drawPolyline(outline);
        p.setRenderHint(QPainter::Antialiasing, false);
    }

    // 7. Clipping markers.
    drawClipMarkers();
}
