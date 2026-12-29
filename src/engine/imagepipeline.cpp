// SPDX-License-Identifier: GPL-3.0-or-later
#include "imagepipeline.h"
#include "histogramdata.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

// Runtime function multi-versioning: the default clone is generic x86-64
// (SSE2 baseline) so the same RPM runs without AVX/AVX2; the x86-64-v3 clone
// uses AVX2/FMA/BMI2 on CPUs that advertise them. No global -mavx* flags.
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#define CF_HOT_SIMD __attribute__((target_clones("default", "arch=x86-64-v3")))
#else
#define CF_HOT_SIMD
#endif

// Keep the Moriyama linear-luma sum and grain interpolation bit-exact with a
// scalar mul+add evaluation order across both clones (no FMA contraction).
#if defined(__GNUC__) && !defined(__clang__)
#define CF_NO_FMA __attribute__((optimize("fp-contract=off")))
#else
#define CF_NO_FMA
#endif

#define CF_FORCE_INLINE static inline __attribute__((always_inline))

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

// Same rounding/clamping as the per-pixel lambdas in the colour paths, but in
// a form the vectoriser can lower to packed convert/blend instructions.
CF_FORCE_INLINE uchar byteFromFloat(float v)
{
    const int i = static_cast<int>(v + (v >= 0.0f ? 0.5f : -0.5f));
    return static_cast<uchar>(i < 0 ? 0 : (i > 255 ? 255 : i));
}

CF_FORCE_INLINE float clampFloat(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

// Write RGB888 with one 32-bit store; the trailing byte overlaps the next
// pixel (or the row padding) and is overwritten by the following store. Callers
// reserve the final pixel of each row for a plain 3-byte tail write.
CF_FORCE_INLINE void storeRgb3(uchar* d, uchar r, uchar g, uchar b)
{
    const quint32 v = static_cast<quint32>(r)
                    | (static_cast<quint32>(g) << 8)
                    | (static_cast<quint32>(b) << 16);
    std::memcpy(d, &v, 4);
}

CF_FORCE_INLINE void storeGrayRgb(uchar* d, uchar v)
{
    const quint32 p = static_cast<quint32>(v)
                    | (static_cast<quint32>(v) << 8)
                    | (static_cast<quint32>(v) << 16);
    std::memcpy(d, &p, 4);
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

CF_FORCE_INLINE float latticeNoise(int x, int y)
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
// The image is streamed row-wise through small ring line buffers: horizontal
// blur runs once per source row, vertical sums are maintained incrementally,
// and reconstruction reads the original chroma from the ring. All arithmetic
// stays in integer/float (no double, no lround, no per-pixel allocation).
struct ChromaScratch {
    uchar* origCb;
    uchar* origCr;
    uchar* hbCb;
    uchar* hbCr;
    uchar* blurCb;
    uchar* blurCr;
    float* yRing;
    quint16* sumsCb;
    quint16* sumsCr;
};

CF_FORCE_INLINE void chromaConvertRow(const uchar* __restrict s, int w,
                                      uchar* __restrict cb, uchar* __restrict cr,
                                      float* __restrict yOut)
{
    for (int x = 0; x < w; ++x, s += 3) {
        const float R = static_cast<float>(s[0]);
        const float G = static_cast<float>(s[1]);
        const float B = static_cast<float>(s[2]);
        cb[x] = byteFromFloat(-0.168736f * R - 0.331264f * G + 0.5f * B + 128.0f);
        cr[x] = byteFromFloat(0.5f * R - 0.418688f * G - 0.081312f * B + 128.0f);
        yOut[x] = 0.299f * R + 0.587f * G + 0.114f * B;
    }
}

// Exact (sum + 3) / 7 for the 7-tap box sum range 0..1785: 9363 is
// ceil(65536 / 7) and the approximation error stays below 0.02 for x <= 1788.
CF_FORCE_INLINE uchar div7Rounded(unsigned sum)
{
    return static_cast<uchar>(((sum + 3u) * 9363u) >> 16);
}

// Exact equivalent of the original radius-3 sliding box filter on one row:
// window = clamped [x-3, x+3], rounded with (sum + count/2) / count.
CF_FORCE_INLINE void boxBlurRow3(const uchar* __restrict in, uchar* __restrict out, int w)
{
    if (w <= 0)
        return;
    if (w < 7) {
        int sum = 0;
        int count = 0;
        const int last = std::min(3, w - 1);
        for (int k = 0; k <= last; ++k) {
            sum += in[k];
            ++count;
        }
        for (int x = 0; x < w; ++x) {
            out[x] = static_cast<uchar>((sum + count / 2) / count);
            const int rem = x - 3;
            if (rem >= 0) {
                sum -= in[rem];
                --count;
            }
            const int add = x + 4;
            if (add < w) {
                sum += in[add];
                ++count;
            }
        }
        return;
    }
    out[0] = static_cast<uchar>((in[0] + in[1] + in[2] + in[3] + 2) / 4);
    out[1] = static_cast<uchar>((in[0] + in[1] + in[2] + in[3] + in[4] + 2) / 5);
    out[2] = static_cast<uchar>((in[0] + in[1] + in[2] + in[3] + in[4] + in[5] + 3) / 6);
    for (int x = 3; x <= w - 4; ++x) {
        const int sum = in[x - 3] + in[x - 2] + in[x - 1] + in[x]
                      + in[x + 1] + in[x + 2] + in[x + 3];
        out[x] = div7Rounded(static_cast<unsigned>(sum));
    }
    out[w - 3] = static_cast<uchar>((in[w - 6] + in[w - 5] + in[w - 4] + in[w - 3]
                                     + in[w - 2] + in[w - 1] + 3) / 6);
    out[w - 2] = static_cast<uchar>((in[w - 5] + in[w - 4] + in[w - 3] + in[w - 2]
                                     + in[w - 1] + 2) / 5);
    out[w - 1] = static_cast<uchar>((in[w - 4] + in[w - 3] + in[w - 2] + in[w - 1] + 2) / 4);
}

CF_FORCE_INLINE void chromaPrepareRow(const uchar* __restrict srcRow, int w,
                                      uchar* __restrict ocb, uchar* __restrict ocr,
                                      uchar* __restrict hbc, uchar* __restrict hbr,
                                      float* __restrict yOut)
{
    chromaConvertRow(srcRow, w, ocb, ocr, yOut);
    boxBlurRow3(ocb, hbc, w);
    boxBlurRow3(ocr, hbr, w);
}

CF_FORCE_INLINE void sumsAddRow(quint16* __restrict sums, const uchar* __restrict row, int w)
{
    for (int x = 0; x < w; ++x)
        sums[x] = static_cast<quint16>(sums[x] + row[x]);
}

CF_FORCE_INLINE void sumsSubRow(quint16* __restrict sums, const uchar* __restrict row, int w)
{
    for (int x = 0; x < w; ++x)
        sums[x] = static_cast<quint16>(sums[x] - row[x]);
}

CF_HOT_SIMD
void renderChromaDenoise(const uchar* __restrict src, uchar* __restrict dst,
                         int w, int h, qsizetype srcStride, qsizetype dstStride,
                         float keep, float take, const ChromaScratch& sc)
{
    if (w <= 0 || h <= 0)
        return;
    const size_t wSize = static_cast<size_t>(w);
    const int preloadLast = std::min(h - 1, 3);
    for (int r = 0; r <= preloadLast; ++r) {
        const size_t ringOff = static_cast<size_t>(r & 7) * wSize;
        uchar* ocb = sc.origCb + ringOff;
        uchar* ocr = sc.origCr + ringOff;
        uchar* hbc = sc.hbCb + ringOff;
        uchar* hbr = sc.hbCr + ringOff;
        const uchar* row = src + static_cast<qsizetype>(r) * srcStride;
        float* yrow = sc.yRing + static_cast<size_t>(r & 7) * wSize;
        chromaPrepareRow(row, w, ocb, ocr, hbc, hbr, yrow);
        sumsAddRow(sc.sumsCb, hbc, w);
        sumsAddRow(sc.sumsCr, hbr, w);
    }

    for (int y = 0; y < h; ++y) {
        const int y0 = y > 3 ? y - 3 : 0;
        const int y1 = y + 3 < h ? y + 3 : h - 1;
        const int count = y1 - y0 + 1;
        uchar* __restrict blurCb = sc.blurCb;
        uchar* __restrict blurCr = sc.blurCr;
        const quint16* __restrict sumsCb = sc.sumsCb;
        const quint16* __restrict sumsCr = sc.sumsCr;
        if (count == 7) {
            for (int x = 0; x < w; ++x) {
                blurCb[x] = div7Rounded(static_cast<unsigned>(sumsCb[x]));
                blurCr[x] = div7Rounded(static_cast<unsigned>(sumsCr[x]));
            }
        } else {
            const unsigned half = static_cast<unsigned>(count / 2);
            const unsigned divisor = static_cast<unsigned>(count);
            for (int x = 0; x < w; ++x) {
                blurCb[x] = static_cast<uchar>((static_cast<unsigned>(sumsCb[x]) + half) / divisor);
                blurCr[x] = static_cast<uchar>((static_cast<unsigned>(sumsCr[x]) + half) / divisor);
            }
        }

        const size_t ringOff = static_cast<size_t>(y & 7) * wSize;
        const uchar* __restrict ocb = sc.origCb + ringOff;
        const uchar* __restrict ocr = sc.origCr + ringOff;
        const float* __restrict yrow = sc.yRing + ringOff;
        uchar* __restrict d = dst + static_cast<qsizetype>(y) * dstStride;
        for (int x = 0; x < w; ++x, d += 3) {
            const float cbOrig = static_cast<float>(ocb[x]) - 128.0f;
            const float crOrig = static_cast<float>(ocr[x]) - 128.0f;
            const float cbValue = keep * cbOrig + take * (static_cast<float>(blurCb[x]) - 128.0f);
            const float crValue = keep * crOrig + take * (static_cast<float>(blurCr[x]) - 128.0f);
            const float Y = yrow[x];
            d[0] = byteFromFloat(Y + 1.402f * crValue);
            d[1] = byteFromFloat(Y - 0.344136f * cbValue - 0.714136f * crValue);
            d[2] = byteFromFloat(Y + 1.772f * cbValue);
        }

        const int rem = y - 3;
        if (rem >= 0) {
            const size_t remOff = static_cast<size_t>(rem & 7) * wSize;
            sumsSubRow(sc.sumsCb, sc.hbCb + remOff, w);
            sumsSubRow(sc.sumsCr, sc.hbCr + remOff, w);
        }
        const int add = y + 4;
        if (add < h) {
            const size_t addOff = static_cast<size_t>(add & 7) * wSize;
            uchar* nocb = sc.origCb + addOff;
            uchar* nocr = sc.origCr + addOff;
            uchar* nhbc = sc.hbCb + addOff;
            uchar* nhbr = sc.hbCr + addOff;
            const uchar* addRow = src + static_cast<qsizetype>(add) * srcStride;
            float* nyrow = sc.yRing + static_cast<size_t>(add & 7) * wSize;
            chromaPrepareRow(addRow, w, nocb, nocr, nhbc, nhbr, nyrow);
            sumsAddRow(sc.sumsCb, nhbc, w);
            sumsAddRow(sc.sumsCr, nhbr, w);
        }
    }
}

QImage applyChromaDenoise(const QImage& src, int strength)
{
    const int w = src.width();
    const int h = src.height();
    if (w <= 0 || h <= 0)
        return src;
    const float take = static_cast<float>(std::clamp(strength, 1, 100) / 100.0);
    const float keep = 1.0f - take;
    const size_t wSize = static_cast<size_t>(w);
    std::vector<uchar> origCb(wSize * 8), origCr(wSize * 8);
    std::vector<uchar> hbCb(wSize * 8), hbCr(wSize * 8);
    std::vector<uchar> blurCb(wSize), blurCr(wSize);
    std::vector<float> yRing(wSize * 8);
    std::vector<quint16> sumsCb(wSize), sumsCr(wSize);
    ChromaScratch sc{origCb.data(), origCr.data(), hbCb.data(), hbCr.data(),
                     blurCb.data(), blurCr.data(), yRing.data(), sumsCb.data(), sumsCr.data()};

    QImage out(w, h, QImage::Format_RGB888);
    if (out.isNull())
        return src;
    renderChromaDenoise(src.constBits(), out.bits(), w, h,
                        src.bytesPerLine(), out.bytesPerLine(), keep, take, sc);
    return out;
}

// Defringe: suppress only purple/violet and green chroma halos that sit on
// high-contrast luminance boundaries; luma is preserved, flat colours untouched.
// Row-streamed with small ring line buffers; the halo math is branchless so the
// vectoriser can process packed RGB on AVX2 while flat pixels stay byte-exact.
struct DefringeScratch {
    uchar* luma;
    uchar* hmin;
    uchar* hmax;
    uchar* range;
};

CF_FORCE_INLINE void defringeBuildRow(const uchar* __restrict srcRow, int w,
                                      uchar* __restrict luma,
                                      uchar* __restrict hmin, uchar* __restrict hmax)
{
    for (int x = 0; x < w; ++x) {
        const uchar* px = srcRow + x * 3;
        luma[x] = static_cast<uchar>((54 * px[0] + 183 * px[1] + 19 * px[2]) >> 8);
    }
    if (w == 1) {
        hmin[0] = luma[0];
        hmax[0] = luma[0];
        return;
    }
    hmin[0] = std::min(luma[0], luma[1]);
    hmax[0] = std::max(luma[0], luma[1]);
    for (int x = 1; x < w - 1; ++x) {
        const uchar a = luma[x - 1];
        const uchar b = luma[x];
        const uchar c = luma[x + 1];
        hmin[x] = std::min(a, std::min(b, c));
        hmax[x] = std::max(a, std::max(b, c));
    }
    hmin[w - 1] = std::min(luma[w - 2], luma[w - 1]);
    hmax[w - 1] = std::max(luma[w - 2], luma[w - 1]);
}

CF_HOT_SIMD
void renderDefringe(const uchar* __restrict src, uchar* __restrict dst,
                    int w, int h, qsizetype srcStride, qsizetype dstStride,
                    float amount, const DefringeScratch& sc)
{
    if (w <= 0 || h <= 0)
        return;
    const size_t wSize = static_cast<size_t>(w);
    uchar* __restrict luma = sc.luma;
    uchar* __restrict hminBase = sc.hmin;
    uchar* __restrict hmaxBase = sc.hmax;
    uchar* __restrict range = sc.range;

    defringeBuildRow(src, w, luma, hminBase, hmaxBase);
    int nextToLoad = 1;
    for (int y = 0; y < h; ++y) {
        if (nextToLoad <= y + 1 && nextToLoad < h) {
            const int r = nextToLoad++;
            const size_t slotOff = static_cast<size_t>(r % 3) * wSize;
            defringeBuildRow(src + static_cast<qsizetype>(r) * srcStride, w, luma,
                             hminBase + slotOff, hmaxBase + slotOff);
        }
        const int topRow = (y > 0 ? y - 1 : 0) % 3;
        const int midRow = y % 3;
        const int botRow = (y + 1 < h ? y + 1 : y) % 3;
        const uchar* __restrict hminTop = hminBase + static_cast<size_t>(topRow) * wSize;
        const uchar* __restrict hminMid = hminBase + static_cast<size_t>(midRow) * wSize;
        const uchar* __restrict hminBot = hminBase + static_cast<size_t>(botRow) * wSize;
        const uchar* __restrict hmaxTop = hmaxBase + static_cast<size_t>(topRow) * wSize;
        const uchar* __restrict hmaxMid = hmaxBase + static_cast<size_t>(midRow) * wSize;
        const uchar* __restrict hmaxBot = hmaxBase + static_cast<size_t>(botRow) * wSize;
        for (int x = 0; x < w; ++x) {
            const uchar mn = std::min(hminTop[x], std::min(hminMid[x], hminBot[x]));
            const uchar mx = std::max(hmaxTop[x], std::max(hmaxMid[x], hmaxBot[x]));
            range[x] = static_cast<uchar>(mx - mn);
        }

        const uchar* __restrict s = src + static_cast<qsizetype>(y) * srcStride;
        uchar* __restrict d = dst + static_cast<qsizetype>(y) * dstStride;
        for (int x = 0; x < w; ++x, s += 3, d += 3) {
            const int R = s[0];
            const int G = s[1];
            const int B = s[2];
            const int purple = std::min(R - G, B - G);
            const int green = G - std::max(R, B);
            const int cast = std::max(purple, green);
            const float castAmt = clampFloat((cast - 4) * (1.0f / 28.0f), 0.0f, 1.0f);
            const float edge = clampFloat((range[x] - 24) * (1.0f / 56.0f), 0.0f, 1.0f);
            const float desat = amount * edge * castAmt * 0.95f;
            const float Y = (54.0f * R + 183.0f * G + 19.0f * B) * (1.0f / 256.0f);
            d[0] = byteFromFloat(R + (Y - R) * desat);
            d[1] = byteFromFloat(G + (Y - G) * desat);
            d[2] = byteFromFloat(B + (Y - B) * desat);
        }
    }
}

QImage applyDefringe(const QImage& src, int strength)
{
    const int w = src.width();
    const int h = src.height();
    if (w <= 0 || h <= 0)
        return src;
    const float amount = static_cast<float>(std::clamp(strength, 1, 100) / 100.0);
    const size_t wSize = static_cast<size_t>(w);
    std::vector<uchar> scratch(wSize * 8);
    uchar* base = scratch.data();
    DefringeScratch sc{base, base + wSize, base + wSize * 4, base + wSize * 7};

    QImage out(w, h, QImage::Format_RGB888);
    if (out.isNull())
        return src;
    renderDefringe(src.constBits(), out.bits(), w, h,
                   src.bytesPerLine(), out.bytesPerLine(), amount, sc);
    return out;
}

// Saturation, vibrance and the three compact colour-balance shifts for old
// RGBE / CCD colour quirks (cyan, green, red axes). Specialised loop variants
// keep all branches out of the pixel stream so the v3 clone auto-vectorises
// packed RGB888 directly.
template <bool kCasts, bool kSat, bool kVibPos>
CF_HOT_SIMD
void renderColorGrade(const uchar* __restrict src, uchar* __restrict dst,
                      int w, int h, qsizetype srcStride, qsizetype dstStride,
                      float gainR, float gainG, float gainB,
                      float satFactor, float vibParam)
{
    if (w <= 0 || h <= 0)
        return;
    const float fixedFactor = clampFloat(satFactor * (1.0f + vibParam), 0.0f, 2.5f);
    for (int y = 0; y < h; ++y) {
        const uchar* __restrict s = src + static_cast<qsizetype>(y) * srcStride;
        uchar* __restrict d = dst + static_cast<qsizetype>(y) * dstStride;
        for (int x = 0; x < w; ++x, s += 3, d += 3) {
            float R = s[0];
            float G = s[1];
            float B = s[2];
            if constexpr (kCasts) {
                R *= gainR;
                G *= gainG;
                B *= gainB;
                R = clampFloat(R, 0.0f, 255.0f);
                G = clampFloat(G, 0.0f, 255.0f);
                B = clampFloat(B, 0.0f, 255.0f);
            }
            if constexpr (kSat) {
                const float luma = 0.2126f * R + 0.7152f * G + 0.0722f * B;
                float factor;
                if constexpr (kVibPos) {
                    const float mx = std::max(R, std::max(G, B));
                    const float mn = std::min(R, std::min(G, B));
                    const float chroma = (mx - mn) * (1.0f / 255.0f);
                    const float vibAmt = vibParam * (1.0f - 0.70f * chroma);
                    factor = clampFloat(satFactor * (1.0f + vibAmt), 0.0f, 2.5f);
                } else {
                    factor = fixedFactor;
                }
                R = luma + (R - luma) * factor;
                G = luma + (G - luma) * factor;
                B = luma + (B - luma) * factor;
            }
            d[0] = byteFromFloat(R);
            d[1] = byteFromFloat(G);
            d[2] = byteFromFloat(B);
        }
    }
}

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

    QImage out(w, h, QImage::Format_RGB888);
    if (out.isNull())
        return src;
    const uchar* srcBits = src.constBits();
    uchar* dstBits = out.bits();
    const qsizetype srcStride = src.bytesPerLine();
    const qsizetype dstStride = out.bytesPerLine();
    if (saturationOn) {
        if (casts) {
            if (vibParam > 0.0f)
                renderColorGrade<true, true, true>(srcBits, dstBits, w, h, srcStride, dstStride,
                                                   gainR, gainG, gainB, satFactor, vibParam);
            else
                renderColorGrade<true, true, false>(srcBits, dstBits, w, h, srcStride, dstStride,
                                                    gainR, gainG, gainB, satFactor, vibParam);
        } else {
            if (vibParam > 0.0f)
                renderColorGrade<false, true, true>(srcBits, dstBits, w, h, srcStride, dstStride,
                                                    gainR, gainG, gainB, satFactor, vibParam);
            else
                renderColorGrade<false, true, false>(srcBits, dstBits, w, h, srcStride, dstStride,
                                                     gainR, gainG, gainB, satFactor, vibParam);
        }
    } else if (casts) {
        renderColorGrade<true, false, false>(srcBits, dstBits, w, h, srcStride, dstStride,
                                             gainR, gainG, gainB, satFactor, vibParam);
    } else {
        return src;
    }
    return out;
}

CF_HOT_SIMD
void applyToneLutRows(const uchar* __restrict src, uchar* __restrict dst,
                      int w, int h, qsizetype srcStride, qsizetype dstStride,
                      const uchar* __restrict lutR,
                      const uchar* __restrict lutG,
                      const uchar* __restrict lutB)
{
    if (w <= 0 || h <= 0)
        return;
    const int bulk = w - 1;
    for (int y = 0; y < h; ++y) {
        const uchar* __restrict s = src + static_cast<qsizetype>(y) * srcStride;
        uchar* __restrict d = dst + static_cast<qsizetype>(y) * dstStride;
        int x = 0;
        for (; x + 4 <= bulk; x += 4) {
            storeRgb3(d, lutR[s[0]], lutG[s[1]], lutB[s[2]]);
            storeRgb3(d + 3, lutR[s[3]], lutG[s[4]], lutB[s[5]]);
            storeRgb3(d + 6, lutR[s[6]], lutG[s[7]], lutB[s[8]]);
            storeRgb3(d + 9, lutR[s[9]], lutG[s[10]], lutB[s[11]]);
            s += 12;
            d += 12;
        }
        for (; x < bulk; ++x, s += 3, d += 3)
            storeRgb3(d, lutR[s[0]], lutG[s[1]], lutB[s[2]]);
        if (w > 0) {
            d[0] = lutR[s[0]];
            d[1] = lutG[s[1]];
            d[2] = lutB[s[2]];
        }
    }
}

// Luminance unsharp mask: a 3x3 Gaussian blur of luma is subtracted from the
// original luma and the resulting signed detail is added equally to R/G/B.
// That sharpens edges/letters without colour fringing and works identically
// for colour and DAIDO monochrome output. Amount is 0..1.75 at 0..100.
CF_HOT_SIMD
void renderSharpnessRow(const uchar* __restrict src, uchar* __restrict dst, int w,
                        const uchar* __restrict midLuma,
                        const quint16* __restrict hTop, const quint16* __restrict hMid,
                        const quint16* __restrict hBot, int amountQ8)
{
    if (w <= 0)
        return;
    auto one = [&](int x) {
        const int blur = (int(hTop[x]) + 2 * int(hMid[x]) + int(hBot[x]) + 8) >> 4;
        const int detail = int(midLuma[x]) - blur;
        const int delta = (detail * amountQ8 + (detail >= 0 ? 128 : -128)) >> 8;
        const uchar* s = src + x * 3;
        uchar* d = dst + x * 3;
        d[0] = clampByte(int(s[0]) + delta);
        d[1] = clampByte(int(s[1]) + delta);
        d[2] = clampByte(int(s[2]) + delta);
    };
    if (w == 1) {
        one(0);
        return;
    }
    one(0);
    for (int x = 1; x < w - 1; ++x) {
        const int blur = (int(hTop[x]) + 2 * int(hMid[x]) + int(hBot[x]) + 8) >> 4;
        const int detail = int(midLuma[x]) - blur;
        const int delta = (detail * amountQ8 + (detail >= 0 ? 128 : -128)) >> 8;
        const uchar* s = src + x * 3;
        uchar* d = dst + x * 3;
        d[0] = clampByte(int(s[0]) + delta);
        d[1] = clampByte(int(s[1]) + delta);
        d[2] = clampByte(int(s[2]) + delta);
    }
    one(w - 1);
}

QImage applySharpness(const QImage& src, int strength)
{
    const int w = src.width();
    const int h = src.height();
    if (w <= 0 || h <= 0 || strength <= 0)
        return src;
    const int amountQ8 = (std::clamp(strength, 1, 100) * 448 + 50) / 100;
    QImage out(w, h, QImage::Format_RGB888);
    if (out.isNull())
        return src;
    const size_t stride = static_cast<size_t>(w);
    std::vector<uchar> lumaBuf(stride * 3);
    std::vector<quint16> hBuf(stride * 3);
    uchar* lumaRows[3] = {lumaBuf.data(), lumaBuf.data() + stride, lumaBuf.data() + 2 * stride};
    quint16* hRows[3] = {hBuf.data(), hBuf.data() + stride, hBuf.data() + 2 * stride};
    auto loadRow = [w, &src](int y, uchar* lumaRow, quint16* hRow) {
        const uchar* s = src.constScanLine(y);
        for (int x = 0; x < w; ++x, s += 3)
            lumaRow[x] = static_cast<uchar>((54u * s[0] + 183u * s[1] + 19u * s[2]) >> 8);
        if (w == 1) {
            hRow[0] = static_cast<quint16>(4 * int(lumaRow[0]));
            return;
        }
        hRow[0] = static_cast<quint16>(3 * int(lumaRow[0]) + int(lumaRow[1]));
        for (int x = 1; x < w - 1; ++x)
            hRow[x] = static_cast<quint16>(int(lumaRow[x - 1]) + 2 * int(lumaRow[x]) + int(lumaRow[x + 1]));
        hRow[w - 1] = static_cast<quint16>(int(lumaRow[w - 2]) + 3 * int(lumaRow[w - 1]));
    };
    int top = 0, midSlot = 1, bot = 2;
    loadRow(0, lumaRows[top], hRows[top]);
    loadRow(0, lumaRows[midSlot], hRows[midSlot]);
    loadRow(h > 1 ? 1 : 0, lumaRows[bot], hRows[bot]);
    for (int y = 0; y < h; ++y) {
        renderSharpnessRow(src.constScanLine(y), out.scanLine(y), w,
                           lumaRows[midSlot], hRows[top], hRows[midSlot], hRows[bot], amountQ8);
        const int oldTop = top;
        top = midSlot;
        midSlot = bot;
        bot = oldTop;
        loadRow(std::min(y + 2, h - 1), lumaRows[bot], hRows[bot]);
    }
    return out;
}

// Clarity: luminance-only local midtone contrast. The luma plane is blurred
// with a 2-pass separable box blur (sliding window, O(1) per pixel), then a
// smooth midtone bell protects deep blacks and clipped highlights. Radius is a
// fixed percentage of the image's long side so Fit proxy, 1:1 ROI and full-res
// export look identical at the same relative scale. Positive adds local
// contrast, negative softens it; chroma is untouched (equal RGB delta).
constexpr double kClarityRadiusFraction = 0.017;

int clarityRadiusFor(const QSize& size)
{
    const int longSide = std::max(size.width(), size.height());
    if (longSide <= 0)
        return 1;
    const int r = static_cast<int>(std::lround(static_cast<double>(longSide) * kClarityRadiusFraction));
    return std::clamp(r, 1, 256);
}

struct ClarityScratchBuffers {
    std::vector<uchar> luma;
    std::vector<uchar> hblur;
    std::vector<quint32> sums;
};
thread_local ClarityScratchBuffers tClarityScratch;

CF_HOT_SIMD
void clarityBuildLuma(const uchar* __restrict src, qsizetype srcStride,
                      uchar* __restrict luma, int w, int h)
{
    if (w <= 0 || h <= 0)
        return;
    for (int y = 0; y < h; ++y) {
        const uchar* __restrict s = src + static_cast<qsizetype>(y) * srcStride;
        uchar* __restrict d = luma + static_cast<size_t>(y) * static_cast<size_t>(w);
        for (int x = 0; x < w; ++x, s += 3)
            d[x] = static_cast<uchar>((54u * s[0] + 183u * s[1] + 19u * s[2]) >> 8);
    }
}

// One horizontal box-blur pass. `recip` is ceil(2^40 / window), which gives
// the exact rounded integer division for our sum range and window <= 513.
CF_HOT_SIMD
void clarityBoxBlurH(const uchar* __restrict src, uchar* __restrict dst,
                     int w, int h, qsizetype stride, int radius, quint64 recip)
{
    if (w <= 0 || h <= 0)
        return;
    const quint64 half = static_cast<quint64>(radius);
    for (int y = 0; y < h; ++y) {
        const uchar* __restrict row = src + static_cast<qsizetype>(y) * stride;
        uchar* __restrict out = dst + static_cast<qsizetype>(y) * stride;
        quint32 sum = 0;
        for (int k = -radius; k <= radius; ++k) {
            const int idx = k < 0 ? 0 : (k >= w ? w - 1 : k);
            sum += row[idx];
        }
        for (int x = 0; x < w; ++x) {
            out[x] = static_cast<uchar>(((static_cast<quint64>(sum) + half) * recip) >> 40);
            const int remX = x - radius;
            const int addX = x + radius + 1;
            sum -= row[remX > 0 ? remX : 0];
            sum += row[addX < w ? addX : w - 1];
        }
    }
}

// Vertical box-blur pass fused with the midtone-weighted clarity blend. The
// column sums are maintained incrementally, so both blur and blend are O(1)
// per pixel. No pow/exp/float in the hot loop; deep shadows and highlights get
// a near-zero weight to avoid clipping halos and amplify nothing in flat areas.
CF_HOT_SIMD
void clarityBlurVAndApply(const uchar* __restrict src, uchar* __restrict dst,
                          int w, int h, qsizetype srcStride, qsizetype dstStride,
                          const uchar* __restrict luma,
                          const uchar* __restrict hblur,
                          quint32* __restrict sums,
                          int radius, quint64 recip, int amountQ8)
{
    if (w <= 0 || h <= 0)
        return;
    const quint64 half = static_cast<quint64>(radius);
    for (int x = 0; x < w; ++x)
        sums[x] = 0;
    for (int k = -radius; k <= radius; ++k) {
        const int rowIdx = k < 0 ? 0 : (k >= h ? h - 1 : k);
        const uchar* __restrict row = hblur + static_cast<size_t>(rowIdx) * static_cast<size_t>(w);
        for (int x = 0; x < w; ++x)
            sums[x] += row[x];
    }
    for (int y = 0; y < h; ++y) {
        const uchar* __restrict srow = src + static_cast<qsizetype>(y) * srcStride;
        uchar* __restrict drow = dst + static_cast<qsizetype>(y) * dstStride;
        const uchar* __restrict lrow = luma + static_cast<size_t>(y) * static_cast<size_t>(w);
        for (int x = 0; x < w; ++x) {
            const int blur = static_cast<int>(((static_cast<quint64>(sums[x]) + half) * recip) >> 40);
            const int yv = lrow[x];
            const int detail = yv - blur;
            const int weightQ8 = (4 * yv * (255 - yv) + 127) / 255; // 0..255 bell
            const qint64 prod = static_cast<qint64>(detail) * amountQ8 * weightQ8;
            const int delta = static_cast<int>((prod + (prod >= 0 ? 32768 : -32768)) >> 16);
            const uchar* s = srow + x * 3;
            uchar* d = drow + x * 3;
            d[0] = clampByte(int(s[0]) + delta);
            d[1] = clampByte(int(s[1]) + delta);
            d[2] = clampByte(int(s[2]) + delta);
        }
        const int remY = y - radius;
        const int addY = y + radius + 1;
        const int rem = remY > 0 ? remY : 0;
        const int add = addY < h ? addY : h - 1;
        const uchar* __restrict remRow = hblur + static_cast<size_t>(rem) * static_cast<size_t>(w);
        const uchar* __restrict addRow = hblur + static_cast<size_t>(add) * static_cast<size_t>(w);
        for (int x = 0; x < w; ++x)
            sums[x] = sums[x] - remRow[x] + addRow[x];
    }
}

QImage applyClarity(const QImage& src, int strength, int radiusOverride = 0)
{
    if (strength == 0)
        return src;
    const int w = src.width();
    const int h = src.height();
    if (w <= 0 || h <= 0)
        return src;
    const int radius = radiusOverride > 0 ? radiusOverride : clarityRadiusFor(src.size());
    const int window = radius * 2 + 1;
    const quint64 recip = ((1ULL << 40) + static_cast<quint64>(window) - 1)
                        / static_cast<quint64>(window);
    const int clamped = std::clamp(strength, -100, 100);
    const int amountQ8 = clamped > 0 ? static_cast<int>(std::lround(clamped * 2.30))
                                     : static_cast<int>(std::lround(clamped * 1.80));

    const size_t pixels = static_cast<size_t>(w) * static_cast<size_t>(h);
    ClarityScratchBuffers& scratch = tClarityScratch;
    if (scratch.luma.size() < pixels) {
        scratch.luma.resize(pixels);
        scratch.hblur.resize(pixels);
    }
    if (scratch.sums.size() < static_cast<size_t>(w))
        scratch.sums.resize(static_cast<size_t>(w));

    QImage out(w, h, QImage::Format_RGB888);
    if (out.isNull())
        return src;
    clarityBuildLuma(src.constBits(), src.bytesPerLine(), scratch.luma.data(), w, h);
    clarityBoxBlurH(scratch.luma.data(), scratch.hblur.data(), w, h,
                    static_cast<qsizetype>(w), radius, recip);
    clarityBlurVAndApply(src.constBits(), out.bits(), w, h,
                         src.bytesPerLine(), out.bytesPerLine(),
                         scratch.luma.data(), scratch.hblur.data(), scratch.sums.data(),
                         radius, recip, amountQ8);
    return out;
}

QImage applyColorPath(const QImage& src, const EditParams& p)
{
    const int w = src.width();
    const int h = src.height();
    // All-neutral tone/WB/levels parameters map every byte to itself; skip
    // the LUT setup and full-image pass so grade/defringe/chroma-only edits
    // start directly from the source pixels.
    const bool toneNeutral = p.brightness == 0 && p.contrast == 0
        && p.highlights == 0 && p.shadows == 0
        && p.blackPoint == 0 && p.whitePoint == 100
        && p.temp == 0 && p.tint == 0;

    QImage graded;
    if (toneNeutral) {
        graded = src;
    } else {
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

        QImage out(w, h, QImage::Format_RGB888);
        if (out.isNull())
            return QImage();

        applyToneLutRows(src.constBits(), out.bits(), w, h,
                         src.bytesPerLine(), out.bytesPerLine(),
                         lutR.data(), lutG.data(), lutB.data());
        graded = std::move(out);
    }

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

constexpr int kMoriyamaToneSize = 4096;
constexpr int kMoriyamaToneMax = kMoriyamaToneSize - 1;

// Per-channel linear LUTs evaluated directly: gX * float(byte) is bit-identical
// to the prebuilt lutX[byte], but can be auto-vectorised across the row. The
// fp-contract=off guard keeps the exact mul/add evaluation order of the
// original scalar implementation.
CF_NO_FMA CF_FORCE_INLINE void moriyamaIdxRow(const uchar* __restrict s, int w,
                                              int* __restrict idxRow,
                                              float gR, float gG, float gB,
                                              float toneIndexScale)
{
    for (int x = 0; x < w; ++x, s += 3) {
        const float luma = (gR * static_cast<float>(s[0]) + gG * static_cast<float>(s[1]))
                         + gB * static_cast<float>(s[2]);
        int idx = static_cast<int>(luma * toneIndexScale + 0.5f);
        idx = idx > kMoriyamaToneMax ? kMoriyamaToneMax : idx;
        idxRow[x] = idx;
    }
}

CF_NO_FMA CF_HOT_SIMD
void renderMoriyamaNoGrain(const uchar* __restrict src, uchar* __restrict dst,
                           int w, int h, qsizetype srcStride, qsizetype dstStride,
                           float gR, float gG, float gB,
                           const uchar* __restrict toneLut,
                           float toneIndexScale,
                           int* __restrict idxRow)
{
    if (w <= 0 || h <= 0)
        return;
    const int bulk = w - 1;
    for (int y = 0; y < h; ++y) {
        const uchar* __restrict s = src + static_cast<qsizetype>(y) * srcStride;
        uchar* __restrict d = dst + static_cast<qsizetype>(y) * dstStride;
        moriyamaIdxRow(s, w, idxRow, gR, gG, gB, toneIndexScale);
        const int* __restrict idx = idxRow;
        int x = 0;
        for (; x + 4 <= bulk; x += 4) {
            const uchar v0 = toneLut[idx[x]];
            const uchar v1 = toneLut[idx[x + 1]];
            const uchar v2 = toneLut[idx[x + 2]];
            const uchar v3 = toneLut[idx[x + 3]];
            storeGrayRgb(d, v0);
            storeGrayRgb(d + 3, v1);
            storeGrayRgb(d + 6, v2);
            storeGrayRgb(d + 9, v3);
            d += 12;
        }
        for (; x < bulk; ++x, d += 3)
            storeGrayRgb(d, toneLut[idx[x]]);
        if (w > 0) {
            const uchar v = toneLut[idx[w - 1]];
            d[0] = v;
            d[1] = v;
            d[2] = v;
        }
    }
}

struct MoriyamaGrainScratch {
    float* sx;
    float* rowA;
    float* rowB;
    float* hA;
    float* hB;
    int* ixTable;
    int* idxRow;
    uchar* toneRow;
    uchar* grayRow;
};

CF_NO_FMA CF_FORCE_INLINE void moriyamaHInterpRow(const float* __restrict row,
                                                  const int* __restrict ixTable,
                                                  const float* __restrict sxTable,
                                                  float* __restrict out, int w)
{
    for (int x = 0; x < w; ++x) {
        const int ix = ixTable[x];
        const float a = row[ix];
        out[x] = a + (row[ix + 1] - a) * sxTable[x];
    }
}

CF_NO_FMA CF_HOT_SIMD
void renderMoriyamaGrain(const uchar* __restrict src, uchar* __restrict dst,
                         int w, int h, qsizetype srcStride, qsizetype dstStride,
                         float gR, float gG, float gB,
                         const uchar* __restrict toneLut,
                         float toneIndexScale, float grainCoeff,
                         float invCell, int nCols, int originX, int originY,
                         const MoriyamaGrainScratch& sc)
{
    if (w <= 0 || h <= 0)
        return;
    float* __restrict sxTable = sc.sx;
    float* rowA = sc.rowA;
    float* rowB = sc.rowB;
    float* hA = sc.hA;
    float* hB = sc.hB;
    int* __restrict ixTable = sc.ixTable;
    int* __restrict idxRow = sc.idxRow;
    uchar* __restrict toneRow = sc.toneRow;
    uchar* __restrict grayRow = sc.grayRow;

    // Horizontal lattice coordinate and smoothstep weight depend only on x.
    // Reproduce the exact incremental gx the full-frame pass reaches at
    // originX, then keep local lattice indices relative to that first cell so
    // an ROI has bit-identical grain phase to the corresponding full frame.
    float gxStart = 0.0f;
    for (int k = 0; k < originX; ++k)
        gxStart += invCell;
    const int ixBase = static_cast<int>(gxStart);
    {
        float gx = gxStart;
        for (int x = 0; x < w; ++x, gx += invCell) {
            const int ixAbs = static_cast<int>(gx);
            const float fx = gx - static_cast<float>(ixAbs);
            ixTable[x] = ixAbs - ixBase;
            sxTable[x] = fx * fx * (3.0f - 2.0f * fx);
        }
    }

    int curIy = std::numeric_limits<int>::min();
    for (int y = 0; y < h; ++y) {
        const float gy = static_cast<float>(originY + y) * invCell;
        const int iy = static_cast<int>(gy);
        const float fy = gy - static_cast<float>(iy);
        if (iy != curIy) {
            if (iy == curIy + 1) {
                std::swap(rowA, rowB);
                std::swap(hA, hB);
            } else {
                float* __restrict ra = rowA;
                const int ay = iy;
                for (int j = 0; j < nCols; ++j)
                    ra[j] = latticeNoise(ixBase + j, ay);
                moriyamaHInterpRow(rowA, ixTable, sxTable, hA, w);
            }
            float* __restrict rb = rowB;
            const int by = iy + 1;
            for (int j = 0; j < nCols; ++j)
                rb[j] = latticeNoise(ixBase + j, by);
            moriyamaHInterpRow(rowB, ixTable, sxTable, hB, w);
            curIy = iy;
        }
        const float sy = fy * fy * (3.0f - 2.0f * fy);

        const uchar* __restrict s = src + static_cast<qsizetype>(y) * srcStride;
        uchar* __restrict d = dst + static_cast<qsizetype>(y) * dstStride;
        moriyamaIdxRow(s, w, idxRow, gR, gG, gB, toneIndexScale);
        for (int x = 0; x < w; ++x)
            toneRow[x] = toneLut[idxRow[x]];

        // Vertical lattice interpolation is linear, so the horizontal
        // interpolation is hoisted to lattice-row changes (hA/hB) and only a
        // contiguous vectorised blend remains per pixel. The arithmetic loop
        // then evaluates the tone-amplitude polynomial and writes a contiguous
        // grayscale row before packed RGB888 expansion.
        for (int x = 0; x < w; ++x) {
            const float a = hA[x];
            const float n = a + (hB[x] - a) * sy;
            const float ft = static_cast<float>(toneRow[x]);
            const float amp = grainCoeff * ft * (255.0f - ft);
            int v = static_cast<int>((ft + n * amp) + 0.5f);
            v = v < 0 ? 0 : (v > 255 ? 255 : v);
            grayRow[x] = static_cast<uchar>(v);
        }
        for (int x = 0; x < w; ++x) {
            const uchar o = grayRow[x];
            d[3 * x] = o;
            d[3 * x + 1] = o;
            d[3 * x + 2] = o;
        }
    }
}

QImage applyMoriyamaPath(const QImage& src, const EditParams& p, double grainScale,
                         int originX = 0, int originY = 0)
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

    // Per-channel linear weights: weight * WB gain * exposure gain / 255.
    // Applied as gX * float(byte) in the render pass (identical to a 256-entry
    // float LUT, but auto-vectorisable).
    const float gR = static_cast<float>(fw[0] * wbR * expGain / 255.0);
    const float gG = static_cast<float>(fw[1] * wbG * expGain / 255.0);
    const float gB = static_cast<float>(fw[2] * wbB * expGain / 255.0);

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
    // Midtone grain amplitude gain: amp * 4 * t/255 * (1 - t/255)
    // = grainCoeff * t * (255 - t), with t the 0..255 tone byte.
    const float grainCoeff = static_cast<float>(grain * (0.88 / 255.0));

    const int w = src.width();
    const int h = src.height();
    QImage out(w, h, QImage::Format_RGB888);
    if (out.isNull())
        return QImage();

    const uchar* toneLut = tone.data();
    const uchar* srcBits = src.constBits();
    uchar* dstBits = out.bits();
    const qsizetype srcStride = src.bytesPerLine();
    const qsizetype dstStride = out.bytesPerLine();

    if (!grainOn) {
        std::vector<int> idxRow(static_cast<size_t>(w));
        renderMoriyamaNoGrain(srcBits, dstBits, w, h, srcStride, dstStride,
                              gR, gG, gB, toneLut, toneIndexScale, idxRow.data());
        return out;
    }

    const float invCell = 1.0f / cell;
    const int nCols = static_cast<int>(static_cast<float>(w) * invCell) + 3;
    std::vector<float> sxTable(static_cast<size_t>(w));
    std::vector<float> rowA(static_cast<size_t>(nCols), 0.0f);
    std::vector<float> rowB(static_cast<size_t>(nCols), 0.0f);
    std::vector<float> hA(static_cast<size_t>(w));
    std::vector<float> hB(static_cast<size_t>(w));
    std::vector<int> ixTable(static_cast<size_t>(w));
    std::vector<int> idxRow(static_cast<size_t>(w));
    std::vector<uchar> toneRow(static_cast<size_t>(w));
    std::vector<uchar> grayRow(static_cast<size_t>(w));
    MoriyamaGrainScratch sc{sxTable.data(), rowA.data(), rowB.data(),
                            hA.data(), hB.data(), ixTable.data(), idxRow.data(),
                            toneRow.data(), grayRow.data()};
    renderMoriyamaGrain(srcBits, dstBits, w, h, srcStride, dstStride,
                        gR, gG, gB, toneLut, toneIndexScale, grainCoeff,
                        invCell, nCols, originX, originY, sc);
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

    QImage rendered;
    if (!p.bw) {
        if (p.brightness == 0 && p.contrast == 0 && p.highlights == 0 && p.shadows == 0
            && p.blackPoint == 0 && p.whitePoint == 100 && p.temp == 0 && p.tint == 0
            && p.saturation == 0 && p.vibrance == 0 && p.colorCyan == 0 && p.colorGreen == 0
            && p.colorRed == 0 && p.defringe == 0 && p.chromaDenoise == 0
            && p.sharpness == 0 && p.clarity == 0) {
            return src; // shallow copy, already RGB888
        }
        rendered = applyColorPath(src, p);
    } else {
        rendered = applyMoriyamaPath(src, p, grainScale);
    }
    if (!rendered.isNull() && p.clarity != 0)
        rendered = applyClarity(rendered, p.clarity);
    if (!rendered.isNull() && p.sharpness > 0)
        rendered = applySharpness(rendered, p.sharpness);
    return rendered;
}

QImage applyColorRegion(const QImage& geometryImage, const EditParams& p,
                        const QRect& roi, double grainScale)
{
    if (geometryImage.isNull() || geometryImage.width() <= 0 || geometryImage.height() <= 0)
        return QImage();
    const QRect bounds = geometryImage.rect();
    const QRect target = roi.intersected(bounds);
    if (target.isEmpty())
        return QImage();
    // Full frame: use the existing pass directly (also preserves the shallow
    // no-op copy for neutral edits).
    if (target == bounds)
        return applyColor(geometryImage, p, grainScale);

    // Spatial passes need a halo: chroma NR radius 3 (7-tap box), defringe
    // radius 1 (3x3 luminance range), clarity radius (scaled from the full
    // geometry size so ROI and export match) and sharpness radius 1.
    const int pathMargin = p.bw ? 0
        : ((p.chromaDenoise > 0 ? 3 : 0) + (p.defringe > 0 ? 1 : 0));
    const int clarityRadius = p.clarity != 0 ? clarityRadiusFor(bounds.size()) : 0;
    const int margin = pathMargin + clarityRadius + (p.sharpness > 0 ? 1 : 0);
    const QRect srcRect = target.adjusted(-margin, -margin, margin, margin).intersected(bounds);
    const QImage patch = (srcRect == bounds) ? geometryImage : geometryImage.copy(srcRect);
    QImage rendered;
    if (!p.bw)
        rendered = applyColorPath(patch, p);
    else
        rendered = applyMoriyamaPath(patch, p, grainScale, srcRect.x(), srcRect.y());
    if (!rendered.isNull() && p.clarity != 0)
        rendered = applyClarity(rendered, p.clarity, clarityRadius);
    if (!rendered.isNull() && p.sharpness > 0)
        rendered = applySharpness(rendered, p.sharpness);
    if (rendered.isNull())
        return QImage();
    if (srcRect == target)
        return rendered;
    const QPoint offset = target.topLeft() - srcRect.topLeft();
    return rendered.copy(QRect(offset, target.size()));
}

QImage process(const QImage& base, const EditParams& p, bool applyCrop, double grainScale)
{
    QImage geom = applyGeometry(base, p, applyCrop);
    if (geom.isNull())
        return QImage();
    return applyColor(geom, p, grainScale);
}

CF_FORCE_INLINE void histAddSample(const uchar* __restrict px,
                                   quint32* __restrict hr,
                                   quint32* __restrict hg,
                                   quint32* __restrict hb,
                                   quint32* __restrict hl)
{
    const unsigned r = px[0];
    const unsigned g = px[1];
    const unsigned b = px[2];
    ++hr[r];
    ++hg[g];
    ++hb[b];
    const unsigned l = (54u * r + 183u * g + 19u * b) >> 8;
    ++hl[l];
}

CF_HOT_SIMD
void histogramPass(const uchar* __restrict base, int w, int h,
                   qsizetype stride, int step,
                   quint32* __restrict hr, quint32* __restrict hg,
                   quint32* __restrict hb, quint32* __restrict hl)
{
    if (w <= 0 || h <= 0)
        return;
    if (step == 1) {
        for (int y = 0; y < h; ++y) {
            const uchar* __restrict px = base + static_cast<qsizetype>(y) * stride;
            int x = 0;
            for (; x + 1 < w; x += 2, px += 6) {
                histAddSample(px, hr, hg, hb, hl);
                histAddSample(px + 3, hr, hg, hb, hl);
            }
            if (x < w)
                histAddSample(px, hr, hg, hb, hl);
        }
        return;
    }
    if (step == 2) {
        for (int y = 0; y < h; y += 2) {
            const uchar* __restrict px = base + static_cast<qsizetype>(y) * stride;
            int x = 0;
            for (; x + 2 < w; x += 4, px += 12) {
                histAddSample(px, hr, hg, hb, hl);
                histAddSample(px + 6, hr, hg, hb, hl);
            }
            if (x < w)
                histAddSample(px, hr, hg, hb, hl);
        }
        return;
    }
    const qsizetype advance = static_cast<qsizetype>(step) * 3;
    for (int y = 0; y < h; y += step) {
        const uchar* __restrict px = base + static_cast<qsizetype>(y) * stride;
        for (int x = 0; x < w;) {
            histAddSample(px, hr, hg, hb, hl);
            if (step >= w - x)
                break;
            x += step;
            px += advance;
        }
    }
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
    histogramPass(src.constBits(), w, h, src.bytesPerLine(), step,
                  hist.r.data(), hist.g.data(), hist.b.data(), hist.luma.data());
    const quint64 samples = static_cast<quint64>((w - 1) / step + 1)
                          * static_cast<quint64>((h - 1) / step + 1);
    const quint64 shadow = static_cast<quint64>(hist.luma[0]) + hist.luma[1];
    const quint64 highlight = static_cast<quint64>(hist.luma[254]) + hist.luma[255];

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
