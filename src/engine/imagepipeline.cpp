// SPDX-License-Identifier: GPL-3.0-or-later
#include "imagepipeline.h"
#include "histogramdata.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

namespace cf {
namespace ImagePipeline {

namespace {

constexpr double kPi = 3.14159265358979323846;

inline uchar clampByte(int v)
{
    return static_cast<uchar>(v < 0 ? 0 : (v > 255 ? 255 : v));
}

inline uchar clampByteFromDouble(double v)
{
    if (!(v > 0.0)) // also catches NaN
        return 0;
    if (v >= 255.0)
        return 255;
    return static_cast<uchar>(std::lround(v));
}

inline QImage toRgb888(const QImage& img)
{
    if (img.isNull())
        return QImage();
    if (img.format() == QImage::Format_RGB888)
        return img;
    return img.convertToFormat(QImage::Format_RGB888);
}

inline int normalisedTurns(int turns)
{
    return ((turns % 4) + 4) % 4;
}

// Clamped pixel rectangle for a normalised crop, shared by applyGeometry() and
// outputPixelSize() so both always agree.
QRect cropPixelRect(const QSize& size, const QRectF& crop)
{
    const int W = size.width();
    const int H = size.height();
    if (W <= 0 || H <= 0)
        return QRect();

    auto finite = [](double v, double fallback) { return std::isfinite(v) ? v : fallback; };
    const double nx = std::clamp(finite(crop.x(), 0.0), 0.0, 1.0);
    const double ny = std::clamp(finite(crop.y(), 0.0), 0.0, 1.0);
    const double nw = std::clamp(finite(crop.width(), 1.0), 0.0, 1.0 - nx);
    const double nh = std::clamp(finite(crop.height(), 1.0), 0.0, 1.0 - ny);

    long long px = static_cast<long long>(std::llround(nx * W));
    long long py = static_cast<long long>(std::llround(ny * H));
    long long pw = static_cast<long long>(std::llround(nw * W));
    long long ph = static_cast<long long>(std::llround(nh * H));

    if (pw < 1)
        pw = 1;
    if (ph < 1)
        ph = 1;
    if (px > W - 1)
        px = W - 1;
    if (py > H - 1)
        py = H - 1;
    if (px < 0)
        px = 0;
    if (py < 0)
        py = 0;
    if (px + pw > W)
        pw = W - px;
    if (py + ph > H)
        ph = H - py;

    return QRect(static_cast<int>(px), static_cast<int>(py),
                 static_cast<int>(pw), static_cast<int>(ph));
}

// Exact 90 degree clockwise rotation, RGB888 in and out.
QImage rotateQuarterClockwise(const QImage& src)
{
    const int W = src.width();
    const int H = src.height();
    if (W <= 0 || H <= 0)
        return src;
    QImage out(H, W, QImage::Format_RGB888);
    if (out.isNull())
        return src;
    // dest(xd, yd) = src(xs = yd, ys = H - 1 - xd)
    for (int yd = 0; yd < W; ++yd) {
        uchar* drow = out.scanLine(yd);
        for (int xd = 0; xd < H; ++xd) {
            const uchar* s = src.constScanLine(H - 1 - xd) + yd * 3;
            uchar* d = drow + xd * 3;
            d[0] = s[0];
            d[1] = s[1];
            d[2] = s[2];
        }
    }
    return out;
}

// Rotate around the centre by angleDeg (clockwise positive) with automatic
// zoom-to-fill so the output (same W x H) has no empty corners. Bilinear
// sampling directly from source to destination: one allocation, no black edge.
QImage straightenBilinear(const QImage& src, double angleDeg)
{
    const int W = src.width();
    const int H = src.height();
    if (W <= 0 || H <= 0)
        return src;

    const double rad = angleDeg * (kPi / 180.0);
    const double cosT = std::cos(rad);
    const double sinT = std::sin(rad);
    const double absCos = std::abs(cosT);
    const double absSin = std::abs(sinT);

    // Smallest zoom for which the rotated source rectangle still covers the
    // full W x H output frame.
    double z = std::max((W * absCos + H * absSin) / static_cast<double>(W),
                        (W * absSin + H * absCos) / static_cast<double>(H));
    if (!(z > 0.0) || !std::isfinite(z))
        z = 1.0;
    // Extra margin so bilinear taps stay strictly inside the source.
    const int minDim = std::max(1, std::min(W, H));
    z *= 1.0 + 2.0 / static_cast<double>(minDim);

    const double invZ = 1.0 / z;
    const double cx = W * 0.5;
    const double cy = H * 0.5;

    // Inverse mapping for destination pixel centre (x + 0.5, y + 0.5) to
    // source pixel-index coordinates (u, v). The inner loop uses 16.16 fixed
    // point so it stays integer-only; position increments are rounded to
    // 1/65536 px, far below visible sampling precision.
    constexpr int kFracBits = 16;
    constexpr int kFracOne = 1 << kFracBits;
    const int duFx = static_cast<int>(std::lround(invZ * cosT * kFracOne));
    const int dvFx = static_cast<int>(std::lround(-invZ * sinT * kFracOne));

    QImage out(W, H, QImage::Format_RGB888);
    if (out.isNull())
        return src;

    const uchar* const srcBase = src.constBits();
    const qsizetype srcStride = src.bytesPerLine();
    const int maxX = W - 1;
    const int maxY = H - 1;
    const int maxXFx = maxX << kFracBits;
    const int maxYFx = maxY << kFracBits;
    const double xc0 = 0.5 - cx;

    for (int y = 0; y < H; ++y) {
        const double yc = (y + 0.5) - cy;
        const double u0 = cx - 0.5 + invZ * (xc0 * cosT + yc * sinT);
        const double v0 = cy - 0.5 + invZ * (-xc0 * sinT + yc * cosT);
        int uf = static_cast<int>(std::lround(u0 * kFracOne));
        int vf = static_cast<int>(std::lround(v0 * kFracOne));
        uchar* d = out.scanLine(y);
        for (int x = 0; x < W; ++x, uf += duFx, vf += dvFx, d += 3) {
            int uc = uf;
            if (uc < 0)
                uc = 0;
            else if (uc > maxXFx)
                uc = maxXFx;
            int vc = vf;
            if (vc < 0)
                vc = 0;
            else if (vc > maxYFx)
                vc = maxYFx;

            const int x0 = uc >> kFracBits;
            const int y0 = vc >> kFracBits;
            const int x1 = x0 < maxX ? x0 + 1 : maxX;
            const int y1 = y0 < maxY ? y0 + 1 : maxY;
            // 8-bit fractional weights; w00 + w10 + w01 + w11 == 65536.
            const int fx = (uc >> 8) & 255;
            const int fy = (vc >> 8) & 255;
            const int ifx = 256 - fx;
            const int ify = 256 - fy;
            const int w00 = ifx * ify;
            const int w10 = fx * ify;
            const int w01 = ifx * fy;
            const int w11 = fx * fy;

            const uchar* r0 = srcBase + static_cast<qsizetype>(y0) * srcStride;
            const uchar* r1 = srcBase + static_cast<qsizetype>(y1) * srcStride;
            const uchar* p00 = r0 + x0 * 3;
            const uchar* p10 = r0 + x1 * 3;
            const uchar* p01 = r1 + x0 * 3;
            const uchar* p11 = r1 + x1 * 3;

            d[0] = static_cast<uchar>((p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11 + 32768) >> 16);
            d[1] = static_cast<uchar>((p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11 + 32768) >> 16);
            d[2] = static_cast<uchar>((p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11 + 32768) >> 16);
        }
    }
    return out;
}

inline double scurve(double x, double exponent)
{
    // x in [0, 1]
    if (x < 0.5)
        return 0.5 * std::pow(2.0 * x, exponent);
    return 1.0 - 0.5 * std::pow(2.0 * (1.0 - x), exponent);
}

// Shadow / highlight tone regions, baked into the 8-bit (colour) or 12-bit
// (Moriyama) tone LUTs so there is no per-pixel cost. Both masks use the
// original x: shadows lift or deepen shadows when s > 0 / s < 0, highlights
// recover (darken) bright areas when h < 0 and brighten them when h > 0.
inline double applyToneRegions(double x, int shadows, int highlights)
{
    const double s = std::clamp(shadows, -100, 100) / 100.0;
    const double h = std::clamp(highlights, -100, 100) / 100.0;
    const double y = x + s * 0.28 * (1.0 - x) * (1.0 - x)
                     + h * 0.28 * x * x;
    return std::clamp(y, 0.0, 1.0);
}

inline void wbGains(const EditParams& p, double& wbR, double& wbG, double& wbB)
{
    const double t = std::clamp(p.temp, -100, 100) / 100.0;
    const double u = std::clamp(p.tint, -100, 100) / 100.0;
    wbR = (1.0 + 0.32 * t) * (1.0 + 0.10 * u);
    wbG = 1.0 - 0.25 * u;
    wbB = (1.0 - 0.32 * t) * (1.0 + 0.10 * u);
}

inline float latticeNoise(int x, int y)
{
    quint32 h = static_cast<quint32>(x) * 0x9E3779B1u + static_cast<quint32>(y) * 0x85EBCA77u;
    h ^= h >> 16;
    h *= 0x85EBCA6Bu;
    h ^= h >> 13;
    h *= 0xC2B2AE35u;
    h ^= h >> 16;
    return static_cast<float>(h) * (2.0f / 4294967296.0f) - 1.0f;
}

// Shared solver for grey-world averages and sampled colours.
bool solveWhiteBalance(double R, double G, double B, int& tempOut, int& tintOut)
{
    tempOut = 0;
    tintOut = 0;
    if (!std::isfinite(R) || !std::isfinite(G) || !std::isfinite(B))
        return false;
    if (R <= 0.0 && G <= 0.0 && B <= 0.0)
        return false;
    const double r = std::max(R, 1e-6);
    const double g = std::max(G, 1e-6);
    const double b = std::max(B, 1e-6);

    // R' = B'  ->  (1 + 0.32t) / (1 - 0.32t) = b / r
    const double k = b / r;
    double t = (k - 1.0) / (0.32 * (k + 1.0));
    t = std::clamp(t, -1.0, 1.0);
    if (!std::isfinite(t))
        t = 0.0;

    // R' = G'  ->  (1 - 0.25u) / ((1 + 0.32t)(1 + 0.10u)) = r / g
    const double A = (r / g) * (1.0 + 0.32 * t);
    const double denom = 0.25 + 0.10 * A;
    double u = std::abs(denom) < 1e-12 ? 0.0 : (1.0 - A) / denom;
    u = std::clamp(u, -1.0, 1.0);
    if (!std::isfinite(u))
        u = 0.0;

    tempOut = std::clamp(static_cast<int>(std::lround(t * 100.0)), -100, 100);
    tintOut = std::clamp(static_cast<int>(std::lround(u * 100.0)), -100, 100);
    return true;
}

// Chroma-only denoise: convert to YCbCr, box-blur Cb/Cr (separable, luma is
// never touched/mixed), blend with the original chroma according to strength.
QImage applyChromaDenoise(const QImage& src, int strength)
{
    const int w = src.width();
    const int h = src.height();
    if (w <= 0 || h <= 0)
        return src;
    const double amount = std::clamp(strength, 1, 100) / 100.0;
    const int radius = 3;
    const size_t total = static_cast<size_t>(w) * static_cast<size_t>(h);
    std::vector<uchar> cb(total), cr(total), tmpCb(total), tmpCr(total), blurCb(total), blurCr(total);

    for (int y = 0; y < h; ++y) {
        const uchar* s = src.constScanLine(y);
        const size_t row = static_cast<size_t>(y) * static_cast<size_t>(w);
        for (int x = 0; x < w; ++x, s += 3) {
            const double R = s[0];
            const double G = s[1];
            const double B = s[2];
            cb[row + static_cast<size_t>(x)] = clampByteFromDouble(-0.168736 * R - 0.331264 * G + 0.5 * B + 128.0);
            cr[row + static_cast<size_t>(x)] = clampByteFromDouble(0.5 * R - 0.418688 * G - 0.081312 * B + 128.0);
        }
    }

    auto boxBlurH = [&](const std::vector<uchar>& in, std::vector<uchar>& out) {
        for (int y = 0; y < h; ++y) {
            const uchar* srow = in.data() + static_cast<size_t>(y) * static_cast<size_t>(w);
            uchar* drow = out.data() + static_cast<size_t>(y) * static_cast<size_t>(w);
            int sum = 0;
            int count = 0;
            const int last = std::min(radius, w - 1);
            for (int k = 0; k <= last; ++k) {
                sum += srow[k];
                ++count;
            }
            for (int x = 0; x < w; ++x) {
                drow[x] = static_cast<uchar>((sum + count / 2) / count);
                const int rem = x - radius;
                if (rem >= 0) {
                    sum -= srow[rem];
                    --count;
                }
                const int add = x + radius + 1;
                if (add < w) {
                    sum += srow[add];
                    ++count;
                }
            }
        }
    };
    auto boxBlurV = [&](const std::vector<uchar>& in, std::vector<uchar>& out) {
        // Row-major sliding window across all columns at once: sums stay in
        // L1 cache instead of walking a column with stride w.
        std::vector<int> sums(static_cast<size_t>(w), 0);
        std::vector<int> counts(static_cast<size_t>(w), 0);
        const int last = std::min(radius, h - 1);
        for (int k = 0; k <= last; ++k) {
            const uchar* row = in.data() + static_cast<size_t>(k) * static_cast<size_t>(w);
            for (int x = 0; x < w; ++x) {
                sums[static_cast<size_t>(x)] += row[x];
                ++counts[static_cast<size_t>(x)];
            }
        }
        for (int y = 0; y < h; ++y) {
            uchar* drow = out.data() + static_cast<size_t>(y) * static_cast<size_t>(w);
            for (int x = 0; x < w; ++x)
                drow[x] = static_cast<uchar>((sums[static_cast<size_t>(x)] + counts[static_cast<size_t>(x)] / 2)
                                             / counts[static_cast<size_t>(x)]);
            const int rem = y - radius;
            if (rem >= 0) {
                const uchar* rrow = in.data() + static_cast<size_t>(rem) * static_cast<size_t>(w);
                for (int x = 0; x < w; ++x) {
                    sums[static_cast<size_t>(x)] -= rrow[x];
                    --counts[static_cast<size_t>(x)];
                }
            }
            const int add = y + radius + 1;
            if (add < h) {
                const uchar* arow = in.data() + static_cast<size_t>(add) * static_cast<size_t>(w);
                for (int x = 0; x < w; ++x) {
                    sums[static_cast<size_t>(x)] += arow[x];
                    ++counts[static_cast<size_t>(x)];
                }
            }
        }
    };

    boxBlurH(cb, tmpCb);
    boxBlurH(cr, tmpCr);
    boxBlurV(tmpCb, blurCb);
    boxBlurV(tmpCr, blurCr);

    QImage out(w, h, QImage::Format_RGB888);
    if (out.isNull())
        return src;
    const float keep = 1.0f - static_cast<float>(amount);
    const float take = static_cast<float>(amount);
    auto toByte = [](float v) {
        const int i = static_cast<int>(v + (v >= 0.0f ? 0.5f : -0.5f));
        return static_cast<uchar>(i < 0 ? 0 : (i > 255 ? 255 : i));
    };
    for (int y = 0; y < h; ++y) {
        const uchar* s = src.constScanLine(y);
        uchar* d = out.scanLine(y);
        const size_t row = static_cast<size_t>(y) * static_cast<size_t>(w);
        for (int x = 0; x < w; ++x, s += 3, d += 3) {
            const size_t i = row + static_cast<size_t>(x);
            const float cbOrig = static_cast<float>(cb[i]) - 128.0f;
            const float crOrig = static_cast<float>(cr[i]) - 128.0f;
            const float cbValue = keep * cbOrig + take * (static_cast<float>(blurCb[i]) - 128.0f);
            const float crValue = keep * crOrig + take * (static_cast<float>(blurCr[i]) - 128.0f);
            const float Y = 0.299f * s[0] + 0.587f * s[1] + 0.114f * s[2];
            d[0] = toByte(Y + 1.402f * crValue);
            d[1] = toByte(Y - 0.344136f * cbValue - 0.714136f * crValue);
            d[2] = toByte(Y + 1.772f * cbValue);
        }
    }
    return out;
}

// Defringe: suppress only purple/violet and green chroma halos that sit on
// high-contrast luminance boundaries; luma is preserved, flat colours untouched.
QImage applyDefringe(const QImage& src, int strength)
{
    const int w = src.width();
    const int h = src.height();
    if (w <= 0 || h <= 0)
        return src;
    const double amount = std::clamp(strength, 1, 100) / 100.0;
    const size_t total = static_cast<size_t>(w) * static_cast<size_t>(h);
    std::vector<uchar> luma(total);
    for (int y = 0; y < h; ++y) {
        const uchar* s = src.constScanLine(y);
        const size_t row = static_cast<size_t>(y) * static_cast<size_t>(w);
        for (int x = 0; x < w; ++x, s += 3)
            luma[row + static_cast<size_t>(x)] = static_cast<uchar>((54 * s[0] + 183 * s[1] + 19 * s[2]) >> 8);
    }

    QImage out(w, h, QImage::Format_RGB888);
    if (out.isNull())
        return src;
    for (int y = 0; y < h; ++y) {
        const uchar* s = src.constScanLine(y);
        uchar* d = out.scanLine(y);
        for (int x = 0; x < w; ++x, s += 3, d += 3) {
            const int R = s[0];
            const int G = s[1];
            const int B = s[2];
            const int purple = std::min(R - G, B - G);
            const int green = G - std::max(R, B);
            const int cast = std::max(purple, green);
            if (cast <= 4) {
                d[0] = static_cast<uchar>(R);
                d[1] = static_cast<uchar>(G);
                d[2] = static_cast<uchar>(B);
                continue;
            }
            int minY = 255;
            int maxY = 0;
            const int y0 = std::max(0, y - 1);
            const int y1 = std::min(h - 1, y + 1);
            const int x0 = std::max(0, x - 1);
            const int x1 = std::min(w - 1, x + 1);
            for (int yy = y0; yy <= y1; ++yy) {
                const uchar* lrow = luma.data() + static_cast<size_t>(yy) * static_cast<size_t>(w);
                for (int xx = x0; xx <= x1; ++xx) {
                    const int v = lrow[xx];
                    if (v < minY)
                        minY = v;
                    if (v > maxY)
                        maxY = v;
                }
            }
            const int range = maxY - minY;
            if (range < 24) {
                d[0] = static_cast<uchar>(R);
                d[1] = static_cast<uchar>(G);
                d[2] = static_cast<uchar>(B);
                continue;
            }
            const double edge = std::clamp((range - 24) / 56.0, 0.0, 1.0);
            const double castAmt = std::clamp((cast - 4) / 28.0, 0.0, 1.0);
            const double desat = std::clamp(amount * edge * castAmt * 0.95, 0.0, 1.0);
            const double Y = (54.0 * R + 183.0 * G + 19.0 * B) / 256.0;
            d[0] = clampByteFromDouble(R + (Y - R) * desat);
            d[1] = clampByteFromDouble(G + (Y - G) * desat);
            d[2] = clampByteFromDouble(B + (Y - B) * desat);
        }
    }
    return out;
}

// Saturation, vibrance and the three compact colour-balance shifts for old
// RGBE / CCD colour quirks (cyan, green, red axes).
QImage applyColorGrade(const QImage& src, const EditParams& p)
{
    const int w = src.width();
    const int h = src.height();
    if (w <= 0 || h <= 0)
        return src;
    const float satParam = std::clamp(p.saturation, -100, 100) / 100.0f;
    const float vibParam = std::clamp(p.vibrance, -100, 100) / 100.0f;
    const float c = std::clamp(p.colorCyan, -100, 100) / 100.0f;
    const float g = std::clamp(p.colorGreen, -100, 100) / 100.0f;
    const float r = std::clamp(p.colorRed, -100, 100) / 100.0f;
    const bool casts = c != 0.0f || g != 0.0f || r != 0.0f;
    const float gainR = (1.0f - 0.18f * c) * (1.0f - 0.05f * g) * (1.0f + 0.25f * r);
    const float gainG = (1.0f + 0.06f * c) * (1.0f + 0.22f * g) * (1.0f - 0.04f * r);
    const float gainB = (1.0f + 0.14f * c) * (1.0f - 0.05f * g) * (1.0f - 0.10f * r);
    const float satFactor = 1.0f + satParam * (satParam >= 0.0f ? 0.90f : 1.0f);
    const bool saturationOn = satParam != 0.0f || vibParam != 0.0f;
    auto toByte = [](float v) {
        const int i = static_cast<int>(v + (v >= 0.0f ? 0.5f : -0.5f));
        return static_cast<uchar>(i < 0 ? 0 : (i > 255 ? 255 : i));
    };

    QImage out(w, h, QImage::Format_RGB888);
    if (out.isNull())
        return src;
    for (int y = 0; y < h; ++y) {
        const uchar* s = src.constScanLine(y);
        uchar* d = out.scanLine(y);
        for (int x = 0; x < w; ++x, s += 3, d += 3) {
            float R = s[0];
            float G = s[1];
            float B = s[2];
            if (casts) {
                R *= gainR;
                G *= gainG;
                B *= gainB;
                R = R < 0.0f ? 0.0f : (R > 255.0f ? 255.0f : R);
                G = G < 0.0f ? 0.0f : (G > 255.0f ? 255.0f : G);
                B = B < 0.0f ? 0.0f : (B > 255.0f ? 255.0f : B);
            }
            if (saturationOn) {
                const float luma = 0.2126f * R + 0.7152f * G + 0.0722f * B;
                const float mx = std::max(R, std::max(G, B));
                const float mn = std::min(R, std::min(G, B));
                const float chroma = (mx - mn) * (1.0f / 255.0f);
                float vibAmt = vibParam;
                if (vibAmt > 0.0f)
                    vibAmt *= (1.0f - 0.70f * chroma);
                float factor = satFactor * (1.0f + vibAmt);
                factor = factor < 0.0f ? 0.0f : (factor > 2.5f ? 2.5f : factor);
                R = luma + (R - luma) * factor;
                G = luma + (G - luma) * factor;
                B = luma + (B - luma) * factor;
            }
            d[0] = toByte(R);
            d[1] = toByte(G);
            d[2] = toByte(B);
        }
    }
    return out;
}

QImage applyColorPath(const QImage& src, const EditParams& p)
{
    const double brightness = std::clamp(p.brightness, -100, 100) / 100.0;
    const double contrast = std::clamp(p.contrast, -100, 100) / 100.0;

    double wbR, wbG, wbB;
    wbGains(p, wbR, wbG, wbB);
    const double expGain = std::pow(2.0, brightness * 1.5);

    const double bp = std::clamp(p.blackPoint, 0, 100) / 100.0;
    double wp = std::clamp(p.whitePoint, 0, 100) / 100.0;
    if (wp <= bp + 0.01)
        wp = bp + 0.01;
    const double invRange = 1.0 / (wp - bp);
    const double exponent = std::pow(2.0, 1.6 * contrast);

    auto buildLut = [&](double gain) {
        std::array<uchar, 256> lut{};
        for (int i = 0; i < 256; ++i) {
            double x = (i / 255.0) * gain * expGain;
            x = std::clamp((x - bp) * invRange, 0.0, 1.0);
            x = applyToneRegions(x, p.shadows, p.highlights);
            const double y = scurve(x, exponent);
            lut[static_cast<size_t>(i)] = clampByteFromDouble(y * 255.0);
        }
        return lut;
    };

    const std::array<uchar, 256> lutR = buildLut(wbR);
    const std::array<uchar, 256> lutG = buildLut(wbG);
    const std::array<uchar, 256> lutB = buildLut(wbB);

    const int w = src.width();
    const int h = src.height();
    QImage out(w, h, QImage::Format_RGB888);
    if (out.isNull())
        return QImage();

    const uchar* __restrict lr = lutR.data();
    const uchar* __restrict lg = lutG.data();
    const uchar* __restrict lb = lutB.data();

    for (int y = 0; y < h; ++y) {
        const uchar* s = src.constScanLine(y);
        uchar* d = out.scanLine(y);
        for (int x = 0; x < w; ++x, s += 3, d += 3) {
            d[0] = lr[s[0]];
            d[1] = lg[s[1]];
            d[2] = lb[s[2]];
        }
    }

    QImage graded = std::move(out);
    if (p.chromaDenoise > 0) {
        QImage next = applyChromaDenoise(graded, p.chromaDenoise);
        if (next.isNull())
            return QImage();
        graded = std::move(next);
    }
    if (p.defringe > 0) {
        QImage next = applyDefringe(graded, p.defringe);
        if (next.isNull())
            return QImage();
        graded = std::move(next);
    }
    if (p.saturation != 0 || p.vibrance != 0 || p.colorCyan != 0 || p.colorGreen != 0 || p.colorRed != 0) {
        QImage next = applyColorGrade(graded, p);
        if (next.isNull())
            return QImage();
        graded = std::move(next);
    }
    return graded;
}

QImage applyMoriyamaPath(const QImage& src, const EditParams& p, double grainScale)
{
    const double brightness = std::clamp(p.brightness, -100, 100) / 100.0;
    const double contrast = std::clamp(p.contrast, -100, 100) / 100.0;
    const double punch = std::clamp(p.bwPunch, 0, 100) / 100.0;
    const double crush = std::clamp(p.bwCrush, 0, 100) / 100.0;
    const double grain = std::clamp(p.bwGrain, 0, 100) / 100.0;
    const double grainSize = std::clamp(p.bwGrainSize, 0, 100) / 100.0;
    const int filter = std::clamp(p.bwFilter, 0, 2);

    double wbR, wbG, wbB;
    wbGains(p, wbR, wbG, wbB);
    const double expGain = std::pow(2.0, brightness * 1.5);

    // Monochrome filter weights (normalised).
    double fw[3];
    switch (filter) {
    case 1: // Orange
        fw[0] = 0.42; fw[1] = 0.44; fw[2] = 0.14;
        break;
    case 2: // Red
        fw[0] = 0.62; fw[1] = 0.30; fw[2] = 0.08;
        break;
    default: // Neutral (Rec.709)
        fw[0] = 0.2126; fw[1] = 0.7152; fw[2] = 0.0722;
        break;
    }
    const double fwSum = fw[0] + fw[1] + fw[2];
    fw[0] /= fwSum;
    fw[1] /= fwSum;
    fw[2] /= fwSum;

    // Per-channel linear lookup: weight * WB gain * exposure gain / 255.
    std::array<float, 256> lutR{}, lutG{}, lutB{};
    const float gR = static_cast<float>(fw[0] * wbR * expGain / 255.0);
    const float gG = static_cast<float>(fw[1] * wbG * expGain / 255.0);
    const float gB = static_cast<float>(fw[2] * wbB * expGain / 255.0);
    for (int i = 0; i < 256; ++i) {
        const float v = static_cast<float>(i);
        lutR[static_cast<size_t>(i)] = gR * v;
        lutG[static_cast<size_t>(i)] = gG * v;
        lutB[static_cast<size_t>(i)] = gB * v;
    }

    // Baked tone curve: levels -> shadow/highlight regions -> general contrast
    // -> Moriyama crush -> punch.
    const double bp = std::clamp(p.blackPoint, 0, 100) / 100.0;
    double wp = std::clamp(p.whitePoint, 0, 100) / 100.0;
    if (wp <= bp + 0.01)
        wp = bp + 0.01;
    const double invRange = 1.0 / (wp - bp);
    const double contrastExp = std::pow(2.0, 1.6 * contrast);
    const double crushOffset = 0.10 * crush;
    const double invCrushRange = 1.0 / (1.0 - 0.13 * crush);
    const double punchExp = 1.0 + 4.0 * punch;

    constexpr int kToneSize = 4096;
    // LUT input domain: linear luma normally lives in [0, 1]; if the levels
    // range extends past 1.0 (blackPoint near 100) widen the domain so the
    // highlight tail is still mapped faithfully.
    const double toneDomain = std::max(1.0, wp);
    const float toneIndexScale = static_cast<float>((kToneSize - 1) / toneDomain);
    std::array<uchar, kToneSize> tone{};
    for (int k = 0; k < kToneSize; ++k) {
        double x = (k / static_cast<double>(kToneSize - 1)) * toneDomain;
        x = std::clamp((x - bp) * invRange, 0.0, 1.0);
        x = applyToneRegions(x, p.shadows, p.highlights);
        x = scurve(x, contrastExp);
        x = std::clamp((x - crushOffset) * invCrushRange, 0.0, 1.0);
        x = scurve(x, punchExp);
        tone[static_cast<size_t>(k)] = clampByteFromDouble(x * 255.0);
    }

    // Film grain parameters: anchored to pixel coordinates via hashed lattice.
    const bool grainOn = grain > 0.0;
    const double scale = std::max(0.5, grainScale);
    const float cell = static_cast<float>((1.0 + grainSize * 4.0) * scale);
    std::array<float, 256> grainAmp{};
    if (grainOn) {
        const float amp = static_cast<float>(grain) * 0.22f * 255.0f;
        for (int i = 0; i < 256; ++i) {
            const float t = static_cast<float>(i) / 255.0f;
            // Midtone weighting: strongest in midtones, zero at pure black/white.
            grainAmp[static_cast<size_t>(i)] = amp * (4.0f * t * (1.0f - t));
        }
    }

    const int w = src.width();
    const int h = src.height();
    QImage out(w, h, QImage::Format_RGB888);
    if (out.isNull())
        return QImage();

    const float* __restrict lr = lutR.data();
    const float* __restrict lg = lutG.data();
    const float* __restrict lb = lutB.data();
    const uchar* __restrict toneLut = tone.data();
    const float* __restrict ampLut = grainAmp.data();

    if (!grainOn) {
        for (int y = 0; y < h; ++y) {
            const uchar* s = src.constScanLine(y);
            uchar* d = out.scanLine(y);
            for (int x = 0; x < w; ++x, s += 3, d += 3) {
                const float luma = lr[s[0]] + lg[s[1]] + lb[s[2]];
                int idx = static_cast<int>(luma * toneIndexScale + 0.5f);
                if (idx > kToneSize - 1)
                    idx = kToneSize - 1;
                else if (idx < 0)
                    idx = 0;
                const uchar v = toneLut[idx];
                d[0] = v;
                d[1] = v;
                d[2] = v;
            }
        }
        return out;
    }

    const float invCell = 1.0f / cell;
    const int nCols = static_cast<int>(static_cast<float>(w) * invCell) + 3;
    std::vector<float> rowA(static_cast<size_t>(nCols), 0.0f);
    std::vector<float> rowB(static_cast<size_t>(nCols), 0.0f);
    std::vector<float> rowBlend(static_cast<size_t>(nCols), 0.0f);
    // Horizontal lattice coordinate and smoothstep weight depend only on x.
    struct GxSample {
        int ix;
        float sx;
    };
    std::vector<GxSample> gxTable(static_cast<size_t>(w));
    {
        float gx = 0.0f;
        for (int x = 0; x < w; ++x, gx += invCell) {
            const int ix = static_cast<int>(gx);
            const float fx = gx - static_cast<float>(ix);
            gxTable[static_cast<size_t>(x)] = GxSample{ix, fx * fx * (3.0f - 2.0f * fx)};
        }
    }
    int curIy = std::numeric_limits<int>::min();
    const uchar* const srcBase = src.constBits();
    const qsizetype srcStride = src.bytesPerLine();
    uchar* const dstBase = out.bits();
    const qsizetype dstStride = out.bytesPerLine();
    const GxSample* __restrict gxt = gxTable.data();

    for (int y = 0; y < h; ++y) {
        const float gy = static_cast<float>(y) * invCell;
        const int iy = static_cast<int>(gy);
        const float fy = gy - static_cast<float>(iy);

        if (iy != curIy) {
            if (iy == curIy + 1) {
                rowA.swap(rowB);
            } else {
                for (int j = 0; j < nCols; ++j)
                    rowA[static_cast<size_t>(j)] = latticeNoise(j, iy);
            }
            for (int j = 0; j < nCols; ++j)
                rowB[static_cast<size_t>(j)] = latticeNoise(j, iy + 1);
            curIy = iy;
        }
        const float sy = fy * fy * (3.0f - 2.0f * fy);
        {
            // Collapse the vertical interpolation once per lattice column.
            const float* __restrict ra = rowA.data();
            const float* __restrict rb = rowB.data();
            float* __restrict bl = rowBlend.data();
            for (int j = 0; j < nCols; ++j)
                bl[j] = ra[j] + (rb[j] - ra[j]) * sy;
        }
        const float* __restrict bl = rowBlend.data();

        const uchar* s = srcBase + static_cast<qsizetype>(y) * srcStride;
        uchar* d = dstBase + static_cast<qsizetype>(y) * dstStride;
        for (int x = 0; x < w; ++x, s += 3, d += 3) {
            const float luma = lr[s[0]] + lg[s[1]] + lb[s[2]];
            int idx = static_cast<int>(luma * toneIndexScale + 0.5f);
            if (idx > kToneSize - 1)
                idx = kToneSize - 1;
            else if (idx < 0)
                idx = 0;
            const uchar t = toneLut[idx];

            const GxSample g = gxt[x];
            const float n = bl[g.ix] + (bl[g.ix + 1] - bl[g.ix]) * g.sx;

            int v = static_cast<int>(static_cast<float>(t) + n * ampLut[t] + 0.5f);
            if (v < 0)
                v = 0;
            else if (v > 255)
                v = 255;
            const uchar o = static_cast<uchar>(v);
            d[0] = o;
            d[1] = o;
            d[2] = o;
        }
    }
    return out;
}

} // namespace

QImage applyGeometry(const QImage& base, const EditParams& p, bool applyCrop)
{
    if (base.isNull() || base.width() <= 0 || base.height() <= 0)
        return QImage();

    QImage work = toRgb888(base);
    if (work.isNull())
        return QImage();

    const int turns = normalisedTurns(p.quarterTurns);
    for (int i = 0; i < turns; ++i)
        work = rotateQuarterClockwise(work);

    const double angle = std::clamp(p.straighten, -45.0, 45.0);
    if (std::abs(angle) > 1e-6)
        work = straightenBilinear(work, angle);

    if (applyCrop) {
        const QRect r = cropPixelRect(work.size(), p.crop);
        if (r.isValid() && (r.x() != 0 || r.y() != 0 || r.width() != work.width() || r.height() != work.height()))
            work = work.copy(r);
    }
    return work;
}

QImage applyColor(const QImage& geometryImage, const EditParams& p, double grainScale)
{
    if (geometryImage.isNull() || geometryImage.width() <= 0 || geometryImage.height() <= 0)
        return QImage();

    const QImage src = toRgb888(geometryImage);
    if (src.isNull())
        return QImage();

    if (!p.bw) {
        if (p.brightness == 0 && p.contrast == 0 && p.highlights == 0 && p.shadows == 0
            && p.blackPoint == 0 && p.whitePoint == 100 && p.temp == 0 && p.tint == 0
            && p.saturation == 0 && p.vibrance == 0 && p.colorCyan == 0 && p.colorGreen == 0
            && p.colorRed == 0 && p.defringe == 0 && p.chromaDenoise == 0) {
            return src; // shallow copy, already RGB888
        }
        return applyColorPath(src, p);
    }
    return applyMoriyamaPath(src, p, grainScale);
}

QImage process(const QImage& base, const EditParams& p, bool applyCrop, double grainScale)
{
    QImage geom = applyGeometry(base, p, applyCrop);
    if (geom.isNull())
        return QImage();
    return applyColor(geom, p, grainScale);
}

HistogramData computeHistogram(const QImage& image, int sampleStep)
{
    HistogramData hist;
    if (image.isNull() || image.width() <= 0 || image.height() <= 0)
        return hist;
    const QImage src = toRgb888(image);
    if (src.isNull())
        return hist;

    const int step = std::max(1, sampleStep);
    const int w = src.width();
    const int h = src.height();
    quint64 samples = 0;
    quint64 shadow = 0;
    quint64 highlight = 0;

    for (int y = 0; y < h; y += step) {
        const uchar* row = src.constScanLine(y);
        for (int x = 0; x < w; x += step) {
            const uchar* px = row + x * 3;
            const unsigned r = px[0], g = px[1], b = px[2];
            ++hist.r[r];
            ++hist.g[g];
            ++hist.b[b];
            const unsigned l = (54u * r + 183u * g + 19u * b) >> 8;
            ++hist.luma[l];
            if (l <= 1u)
                ++shadow;
            if (l >= 254u)
                ++highlight;
            ++samples;
        }
    }

    hist.samples = samples;
    if (samples > 0) {
        hist.shadowClipped = static_cast<double>(shadow) / static_cast<double>(samples);
        hist.highlightClipped = static_cast<double>(highlight) / static_cast<double>(samples);
        hist.empty = false;
    }
    return hist;
}

QSize outputPixelSize(const QSize& orientedFullSize, const EditParams& p)
{
    int w = orientedFullSize.width();
    int h = orientedFullSize.height();
    if (w <= 0 || h <= 0)
        return QSize(0, 0);
    if (normalisedTurns(p.quarterTurns) % 2 == 1)
        std::swap(w, h);
    // Straighten never changes dimensions (auto zoom-to-fill keeps W x H).
    return cropPixelRect(QSize(w, h), p.crop).size();
}

bool computeAutoLevels(const QImage& rawImage, int& blackOut, int& whiteOut,
                       double lowPct, double highPct)
{
    if (rawImage.isNull() || rawImage.width() <= 0 || rawImage.height() <= 0)
        return false;
    const QImage src = toRgb888(rawImage);
    if (src.isNull())
        return false;

    const int w = src.width();
    const int h = src.height();
    // Subsample very large images so auto-levels stays snappy on full-res input.
    int step = 1;
    const double pixels = static_cast<double>(w) * static_cast<double>(h);
    if (pixels > 4000000.0)
        step = static_cast<int>(std::sqrt(pixels / 4000000.0)) + 1;

    std::array<quint64, 256> lumaHist{};
    quint64 total = 0;
    for (int y = 0; y < h; y += step) {
        const uchar* row = src.constScanLine(y);
        for (int x = 0; x < w; x += step) {
            const uchar* px = row + x * 3;
            const unsigned l = (54u * px[0] + 183u * px[1] + 19u * px[2]) >> 8;
            ++lumaHist[l];
            ++total;
        }
    }
    if (total == 0)
        return false;

    lowPct = std::clamp(lowPct, 0.0, 1.0);
    highPct = std::clamp(highPct, 0.0, 1.0);
    if (lowPct > highPct)
        std::swap(lowPct, highPct);

    auto percentile = [&](double pct) -> int {
        if (pct <= 0.0) {
            for (int i = 0; i < 256; ++i)
                if (lumaHist[static_cast<size_t>(i)])
                    return i;
            return 0;
        }
        if (pct >= 1.0) {
            for (int i = 255; i >= 0; --i)
                if (lumaHist[static_cast<size_t>(i)])
                    return i;
            return 255;
        }
        const double target = pct * static_cast<double>(total);
        quint64 cum = 0;
        for (int i = 0; i < 256; ++i) {
            cum += lumaHist[static_cast<size_t>(i)];
            if (static_cast<double>(cum) >= target)
                return i;
        }
        return 255;
    };

    const int lo = percentile(lowPct);
    const int hi = percentile(highPct);

    int black = static_cast<int>(std::lround(lo * 100.0 / 255.0));
    int white = static_cast<int>(std::lround(hi * 100.0 / 255.0));
    black = std::clamp(black, 0, 95);
    white = std::clamp(white, 5, 100);
    if (white < black + 5)
        white = black + 5;
    if (white > 100) {
        white = 100;
        black = 95;
    }
    blackOut = black;
    whiteOut = white;
    return true;
}

bool computeAutoWhiteBalance(const QImage& rawImage, int& tempOut, int& tintOut)
{
    tempOut = 0;
    tintOut = 0;
    if (rawImage.isNull() || rawImage.width() <= 0 || rawImage.height() <= 0)
        return false;
    const QImage src = toRgb888(rawImage);
    if (src.isNull())
        return false;

    const int w = src.width();
    const int h = src.height();
    int step = 1;
    const double pixels = static_cast<double>(w) * static_cast<double>(h);
    if (pixels > 1000000.0)
        step = static_cast<int>(std::sqrt(pixels / 1000000.0)) + 1;

    quint64 sr = 0, sg = 0, sb = 0, n = 0;
    quint64 ar = 0, ag = 0, ab = 0, an = 0;
    for (int y = 0; y < h; y += step) {
        const uchar* row = src.constScanLine(y);
        for (int x = 0; x < w; x += step) {
            const uchar* px = row + x * 3;
            const unsigned r = px[0], g = px[1], b = px[2];
            ar += r;
            ag += g;
            ab += b;
            ++an;
            // Ignore blown highlights and dead blacks when possible.
            if ((r >= 254u && g >= 254u && b >= 254u) || (r <= 1u && g <= 1u && b <= 1u))
                continue;
            sr += r;
            sg += g;
            sb += b;
            ++n;
        }
    }

    double mr = 0.0, mg = 0.0, mb = 0.0;
    if (n > 0) {
        mr = static_cast<double>(sr) / static_cast<double>(n);
        mg = static_cast<double>(sg) / static_cast<double>(n);
        mb = static_cast<double>(sb) / static_cast<double>(n);
    } else if (an > 0) {
        mr = static_cast<double>(ar) / static_cast<double>(an);
        mg = static_cast<double>(ag) / static_cast<double>(an);
        mb = static_cast<double>(ab) / static_cast<double>(an);
    } else {
        return false;
    }
    return solveWhiteBalance(mr, mg, mb, tempOut, tintOut);
}

bool whiteBalanceForSample(const QColor& sample, int& tempOut, int& tintOut)
{
    tempOut = 0;
    tintOut = 0;
    if (!sample.isValid())
        return false;
    const double r = sample.red();
    const double g = sample.green();
    const double b = sample.blue();
    if (r <= 0.0 && g <= 0.0 && b <= 0.0)
        return false;
    return solveWhiteBalance(r, g, b, tempOut, tintOut);
}

QColor sampleAverage(const QImage& image, double nx, double ny, int radius)
{
    if (image.isNull() || image.width() <= 0 || image.height() <= 0)
        return QColor();
    const QImage src = toRgb888(image);
    if (src.isNull())
        return QColor();

    const int w = src.width();
    const int h = src.height();
    if (!std::isfinite(nx))
        nx = 0.5;
    if (!std::isfinite(ny))
        ny = 0.5;
    const int cx = static_cast<int>(std::lround(std::clamp(nx, 0.0, 1.0) * (w - 1)));
    const int cy = static_cast<int>(std::lround(std::clamp(ny, 0.0, 1.0) * (h - 1)));
    const int rad = std::max(0, radius);

    const int x0 = std::max(0, cx - rad);
    const int x1 = std::min(w - 1, cx + rad);
    const int y0 = std::max(0, cy - rad);
    const int y1 = std::min(h - 1, cy + rad);

    quint64 sr = 0, sg = 0, sb = 0, count = 0;
    for (int y = y0; y <= y1; ++y) {
        const uchar* row = src.constScanLine(y);
        for (int x = x0; x <= x1; ++x) {
            const uchar* px = row + x * 3;
            sr += px[0];
            sg += px[1];
            sb += px[2];
            ++count;
        }
    }
    if (count == 0)
        return QColor();
    auto avg = [count](quint64 sum) {
        return static_cast<int>((sum + count / 2) / count);
    };
    return QColor(avg(sr), avg(sg), avg(sb));
}

QRectF rotatedCrop(const QRectF& crop, int steps)
{
    const int s = normalisedTurns(steps);
    if (s == 0)
        return crop;
    if (crop.width() <= 0.0 || crop.height() <= 0.0)
        return crop;
    const double x = crop.x();
    const double y = crop.y();
    const double w = crop.width();
    const double h = crop.height();
    switch (s) {
    case 1: // clockwise
        return QRectF(1.0 - (y + h), x, h, w);
    case 2:
        return QRectF(1.0 - (x + w), 1.0 - (y + h), w, h);
    case 3: // counter-clockwise
        return QRectF(y, 1.0 - (x + w), h, w);
    default:
        break;
    }
    return crop;
}

bool isNeutral(const EditParams& p)
{
    return p == EditParams{};
}

} // namespace ImagePipeline
} // namespace cf
