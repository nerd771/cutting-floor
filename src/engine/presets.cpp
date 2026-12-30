// SPDX-License-Identifier: GPL-3.0-or-later
#include "presets.h"

#include <algorithm>
#include <cmath>

namespace cf {

namespace {

// Calibrated on real Ricoh GX100 JPEG/DNG and Sony DSC-F828 RGBE frames
// (daylight street, skin, backlight fringing, ISO 400 room, red/cyan accents).
const PresetRecipe kRecipes[] = {
    {
        PresetId::RicohPos, "ricoh_pos", "RICOH POS",
        "Ricoh Positive Film colour — deep shadows, restrained saturation, clean reds/blues",
        false,
        /*brightness*/ 0, /*contrast*/ 10, /*highlights*/ -12, /*shadows*/ 5,
        /*clarity*/ 14, /*blackPoint*/ 0, /*whitePoint*/ 100,
        /*temp*/ 0, /*tint*/ 0,
        /*saturation*/ -5, /*vibrance*/ 13,
        /*colorCyan*/ -2, /*colorGreen*/ 0, /*colorRed*/ 2,
        /*defringe*/ 0, /*chromaDenoise*/ 0, /*sharpness*/ 9,
        /*toe*/ 0.50, /*shoulder*/ 0.32,
    },
    {
        PresetId::EmeraldCcd, "emerald_ccd", "EMERALD CCD",
        "Sony DSC-F828 RGBE colour — turquoise water, clean reds, controlled green and fringes",
        false,
        /*brightness*/ 0, /*contrast*/ 15, /*highlights*/ -18, /*shadows*/ 12,
        /*clarity*/ 2, /*blackPoint*/ 1, /*whitePoint*/ 99,
        /*temp*/ -2, /*tint*/ -4,
        /*saturation*/ -8, /*vibrance*/ 22,
        /*colorCyan*/ 20, /*colorGreen*/ -1, /*colorRed*/ 14,
        /*defringe*/ 65, /*chromaDenoise*/ 25, /*sharpness*/ 5,
        /*toe*/ 0.22, /*shoulder*/ 0.32,
    },
    {
        PresetId::WarmSnap, "warm_snap", "WARM SNAP",
        "Warm daylight street / Kodak Gold mood — gentle olive greens, clean skin, no yellow cast",
        false,
        /*brightness*/ 4, /*contrast*/ 9, /*highlights*/ -15, /*shadows*/ 18,
        /*clarity*/ 0, /*blackPoint*/ 0, /*whitePoint*/ 100,
        /*temp*/ 16, /*tint*/ 5,
        /*saturation*/ -4, /*vibrance*/ 17,
        /*colorCyan*/ -8, /*colorGreen*/ -6, /*colorRed*/ 8,
        /*defringe*/ 25, /*chromaDenoise*/ 22, /*sharpness*/ 5,
        /*toe*/ 0.26, /*shoulder*/ 0.36,
    },
    {
        PresetId::Indoor, "indoor", "INDOOR",
        "Indoor / evening ISO 400+ — cooler lamps, lifted shadows, strong CCD chroma cleanup",
        false,
        /*brightness*/ 0, /*contrast*/ 7, /*highlights*/ -25, /*shadows*/ 24,
        /*clarity*/ 8, /*blackPoint*/ 1, /*whitePoint*/ 99,
        /*temp*/ -18, /*tint*/ 1,
        /*saturation*/ 0, /*vibrance*/ 4,
        /*colorCyan*/ 0, /*colorGreen*/ 0, /*colorRed*/ 0,
        /*defringe*/ 12, /*chromaDenoise*/ 60, /*sharpness*/ 8,
        /*toe*/ 0.22, /*shoulder*/ 0.34,
    },
    {
        PresetId::SoftSilver, "soft_silver", "SOFT SILVER",
        "Tonal panchromatic B&W — gentle silver scale for portraits, interiors and backlight (B)",
        true,
        /*brightness*/ 0, /*contrast*/ 2, /*highlights*/ -28, /*shadows*/ 30,
        /*clarity*/ 0, /*blackPoint*/ 1, /*whitePoint*/ 99,
        /*temp*/ 0, /*tint*/ 0,
        /*saturation*/ 0, /*vibrance*/ 0,
        /*colorCyan*/ -5, /*colorGreen*/ 0, /*colorRed*/ 7,
        /*defringe*/ 45, /*chromaDenoise*/ 28, /*sharpness*/ 6,
        /*toe*/ 0.38, /*shoulder*/ 0.42,
    },
    {
        PresetId::RicohGrit, "ricoh_grit", "RICOH GRIT",
        "Hard street B&W — deep asphalt blacks, bright highlights, Red+/Cyan- filter, no fake grain (Shift+B)",
        true,
        /*brightness*/ 0, /*contrast*/ 14, /*highlights*/ -8, /*shadows*/ 5,
        /*clarity*/ 8, /*blackPoint*/ 0, /*whitePoint*/ 99,
        /*temp*/ 0, /*tint*/ 0,
        /*saturation*/ 0, /*vibrance*/ 0,
        /*colorCyan*/ -14, /*colorGreen*/ 0, /*colorRed*/ 20,
        /*defringe*/ 30, /*chromaDenoise*/ 50, /*sharpness*/ 9,
        /*toe*/ 0.50, /*shoulder*/ 0.38,
    },
};

constexpr int kRecipeCount = static_cast<int>(sizeof(kRecipes) / sizeof(kRecipes[0]));

int scaledAdd(int manual, int recipeValue, int defaultValue, int lo, int hi, double intensity)
{
    const double delta = static_cast<double>(recipeValue - defaultValue) * intensity;
    return std::clamp(static_cast<int>(std::lround(manual + delta)), lo, hi);
}

// Defringe / Chroma NR overlap rule: take the stronger request plus only 25%
// of the weaker one, so preset + manual do not double-soften the image.
int combineAux(int manual, int recipeValue, double intensity)
{
    const double m = std::clamp(manual, 0, 100);
    const double p = std::clamp(recipeValue, 0, 100) * intensity;
    const double combined = std::max(m, p) + 0.25 * std::min(m, p);
    return std::clamp(static_cast<int>(std::lround(combined)), 0, 100);
}

} // namespace

const PresetRecipe* presetRecipe(PresetId id)
{
    if (id == PresetId::None)
        return nullptr;
    for (int i = 0; i < kRecipeCount; ++i) {
        if (kRecipes[i].id == id)
            return &kRecipes[i];
    }
    return nullptr;
}

QString presetName(PresetId id)
{
    const PresetRecipe* r = presetRecipe(id);
    return r ? QString::fromLatin1(r->label) : QString();
}

QString presetKey(PresetId id)
{
    const PresetRecipe* r = presetRecipe(id);
    return r ? QString::fromLatin1(r->key) : QStringLiteral("none");
}

PresetId presetIdFromKey(const QString& key)
{
    const QString k = key.trimmed().toLower();
    if (k.isEmpty() || k == QLatin1String("none"))
        return PresetId::None;
    for (int i = 0; i < kRecipeCount; ++i) {
        if (k == QLatin1String(kRecipes[i].key))
            return kRecipes[i].id;
    }
    // Unknown or retired legacy keys are intentionally ignored.
    return PresetId::None;
}

bool presetIsMonochrome(PresetId id)
{
    const PresetRecipe* r = presetRecipe(id);
    return r && r->monochrome;
}

EffectiveEdit combinePreset(const EditParams& manual)
{
    EffectiveEdit out;
    out.params = manual;
    out.params.activePreset = PresetId::None;
    out.params.presetIntensity = 100;

    const PresetRecipe* r = presetRecipe(manual.activePreset);
    if (!r || manual.activePreset == PresetId::None)
        return out;
    const double t = std::clamp(manual.presetIntensity, 0, 100) / 100.0;
    if (t <= 0.0)
        return out;

    out.params.brightness = scaledAdd(manual.brightness, r->brightness, 0, -100, 100, t);
    out.params.contrast = scaledAdd(manual.contrast, r->contrast, 0, -100, 100, t);
    out.params.highlights = scaledAdd(manual.highlights, r->highlights, 0, -100, 100, t);
    out.params.shadows = scaledAdd(manual.shadows, r->shadows, 0, -100, 100, t);
    out.params.clarity = scaledAdd(manual.clarity, r->clarity, 0, -100, 100, t);
    out.params.blackPoint = scaledAdd(manual.blackPoint, r->blackPoint, 0, 0, 100, t);
    out.params.whitePoint = scaledAdd(manual.whitePoint, r->whitePoint, 100, 0, 100, t);
    out.params.temp = scaledAdd(manual.temp, r->temp, 0, -100, 100, t);
    out.params.tint = scaledAdd(manual.tint, r->tint, 0, -100, 100, t);
    out.params.saturation = scaledAdd(manual.saturation, r->saturation, 0, -100, 100, t);
    out.params.vibrance = scaledAdd(manual.vibrance, r->vibrance, 0, -100, 100, t);
    out.params.colorCyan = scaledAdd(manual.colorCyan, r->colorCyan, 0, -100, 100, t);
    out.params.colorGreen = scaledAdd(manual.colorGreen, r->colorGreen, 0, -100, 100, t);
    out.params.colorRed = scaledAdd(manual.colorRed, r->colorRed, 0, -100, 100, t);
    out.params.defringe = combineAux(manual.defringe, r->defringe, t);
    out.params.chromaDenoise = combineAux(manual.chromaDenoise, r->chromaDenoise, t);
    out.params.sharpness = scaledAdd(manual.sharpness, r->sharpness, 0, 0, 100, t);

    out.monochrome = r->monochrome;
    out.monochromeBlend = r->monochrome ? t : 0.0;
    out.toe = r->toe * t;
    out.shoulder = r->shoulder * t;
    return out;
}

} // namespace cf
