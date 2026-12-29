// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QRectF>
#include <QtGlobal>
#include <cmath>

namespace cf {

// All interactive edit settings for one photo. The original image on disk is
// never modified by these parameters; they are re-applied to a proxy for
// editing and to the full-resolution decode when exporting.
struct EditParams {
    int brightness = 0;   // -100..100
    int contrast = 0;     // -100..100
    int highlights = 0;   // -100..100  (negative recovers/darkens bright areas)
    int shadows = 0;      // -100..100  (positive lifts shadows, negative deepens them)
    int clarity = 0;      // -100..100  (luminance-only local midtone contrast; 0 = off)
    int blackPoint = 0;   // 0..100  (0 = no clipping)
    int whitePoint = 100; // 0..100  (100 = no clipping)

    int temp = 0; // -100..100  cool/blue .. warm/yellow
    int tint = 0; // -100..100  green .. magenta

    int saturation = 0; // -100..100  global colour saturation
    int vibrance = 0;   // -100..100  muted-colour weighted saturation
    int colorCyan = 0;  // -100..100  cyan/blue .. warm/yellow balance
    int colorGreen = 0; // -100..100  green .. magenta balance
    int colorRed = 0;   // -100..100  red/skin warmth balance

    int defringe = 0;      // 0..100 local purple/green edge fringe suppression
    int chromaDenoise = 0; // 0..100 soft Cb/Cr blur in YCbCr, luma untouched
    int sharpness = 0;     // 0..100 luminance unsharp mask (0 = off)

    int quarterTurns = 0;     // 0..3, clockwise, applied to EXIF-oriented base
    double straighten = 0.0;  // -45..45 degrees, positive = clockwise
    QRectF crop{0.0, 0.0, 1.0, 1.0}; // normalised rectangle in straightened space

    bool bw = false;       // Daido Moriyama black & white mode
    int bwPunch = 70;      // 0..100 hard S-curve intensity
    int bwCrush = 55;      // 0..100 crushed blacks / hard whites
    int bwGrain = 28;      // 0..100 monochrome film grain strength
    int bwGrainSize = 35;  // 0..100 grain cell size
    int bwFilter = 0;      // 0 Neutral, 1 Orange, 2 Red

    bool operator==(const EditParams& o) const
    {
        return brightness == o.brightness && contrast == o.contrast
            && highlights == o.highlights && shadows == o.shadows && clarity == o.clarity
            && blackPoint == o.blackPoint && whitePoint == o.whitePoint
            && temp == o.temp && tint == o.tint
            && saturation == o.saturation && vibrance == o.vibrance
            && colorCyan == o.colorCyan && colorGreen == o.colorGreen && colorRed == o.colorRed
            && defringe == o.defringe && chromaDenoise == o.chromaDenoise && sharpness == o.sharpness
            && quarterTurns == o.quarterTurns
            && qFuzzyCompare(straighten + 1.0, o.straighten + 1.0)
            && qFuzzyCompare(crop.x() + 1.0, o.crop.x() + 1.0)
            && qFuzzyCompare(crop.y() + 1.0, o.crop.y() + 1.0)
            && qFuzzyCompare(crop.width() + 1.0, o.crop.width() + 1.0)
            && qFuzzyCompare(crop.height() + 1.0, o.crop.height() + 1.0)
            && bw == o.bw && bwPunch == o.bwPunch && bwCrush == o.bwCrush
            && bwGrain == o.bwGrain && bwGrainSize == o.bwGrainSize
            && bwFilter == o.bwFilter;
    }
    bool operator!=(const EditParams& o) const { return !(*this == o); }
};

} // namespace cf
