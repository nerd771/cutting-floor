// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "editparams.h"
#include "histogramdata.h"

#include <QColor>
#include <QImage>
#include <QRect>
#include <QRectF>
#include <QSize>

namespace cf {

namespace ImagePipeline {

// Geometry: quarter turns, then straighten around the centre with automatic
// zoom-to-fill (no empty corners), then optional crop from params.crop.
QImage applyGeometry(const QImage& base, const EditParams& p, bool applyCrop = true);

// Colour: white balance, exposure, levels, contrast, luminance-only clarity,
// colour grade, defringe, chroma NR and luminance sharpening; or the Daido
// Moriyama BW path (WB, filter mix, levels, contrast, crush, hard S-curve,
// stable grain, clarity, sharpening). The returned image is Format_RGB888.
QImage applyColor(const QImage& geometryImage, const EditParams& p, double grainScale = 1.0);

// Convenience: applyGeometry + applyColor.
QImage process(const QImage& base, const EditParams& p, bool applyCrop = true, double grainScale = 1.0);

// Colour/DAIDO render of one region of a full-resolution geometry image.
// `roi` is in geometry-image pixels; the result is the clamped ROI at the same
// coordinates (empty if disjoint). Spatial filters get an exact internal halo
// and the Moriyama grain lattice stays anchored to the full image, so an ROI
// is pixel-identical to cropping the corresponding `applyColor()` result.
QImage applyColorRegion(const QImage& geometryImage, const EditParams& p,
                        const QRect& roi, double grainScale = 1.0);

// 256-bin histogram of RGB channels and Rec.709 luma, with clipping fractions
// (luma <= 1 counts as crushed black, luma >= 254 as blown highlight).
HistogramData computeHistogram(const QImage& image, int sampleStep = 2);

// Output pixel size for an oriented full-resolution image under params.
QSize outputPixelSize(const QSize& orientedFullSize, const EditParams& p);

// Auto levels: 0.5% / 99.5% luma percentiles, returned as 0..100 slider values.
bool computeAutoLevels(const QImage& rawImage, int& blackOut, int& whiteOut,
                       double lowPct = 0.005, double highPct = 0.995);

// Auto white balance (grey world) -> temp/tint slider values.
bool computeAutoWhiteBalance(const QImage& rawImage, int& tempOut, int& tintOut);

// White balance that neutralises the given sampled colour -> temp/tint.
bool whiteBalanceForSample(const QColor& sample, int& tempOut, int& tintOut);

// Average RGB around a normalised image position (clamped, edge-safe).
QColor sampleAverage(const QImage& image, double nx, double ny, int radius = 2);

// Rotate a normalised crop rectangle together with a quarter turn
// (steps: +1 clockwise, -1 counter-clockwise).
QRectF rotatedCrop(const QRectF& crop, int steps);

// True when params equal the neutral defaults (no edits at all).
bool isNeutral(const EditParams& p);

} // namespace ImagePipeline

} // namespace cf
