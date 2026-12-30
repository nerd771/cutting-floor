// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "editparams.h"

#include <QString>

namespace cf {

// Immutable preset recipe. Values are slider-like values at 100% intensity;
// combinePreset() adds (recipe - default) * intensity to the manual sliders,
// so the manual controls remain a non-destructive base layer.
struct PresetRecipe {
    PresetId id = PresetId::None;
    const char* key = "";
    const char* label = "";
    const char* tooltip = "";
    bool monochrome = false;
    int brightness = 0;
    int contrast = 0;
    int highlights = 0;
    int shadows = 0;
    int clarity = 0;
    int blackPoint = 0;
    int whitePoint = 100;
    int temp = 0;
    int tint = 0;
    int saturation = 0;
    int vibrance = 0;
    int colorCyan = 0;
    int colorGreen = 0;
    int colorRed = 0;
    int defringe = 0;
    int chromaDenoise = 0;
    int sharpness = 0;
    // Smooth filmic toe/shoulder roll-off inside the preset layer (0..1).
    double toe = 0.0;
    double shoulder = 0.0;
};

// Effective render parameters after applying the active preset on top of the
// manual EditParams (plus monochrome blend and filmic roll-off metadata).
struct EffectiveEdit {
    EditParams params;
    bool monochrome = false;
    double monochromeBlend = 0.0;
    double toe = 0.0;
    double shoulder = 0.0;
};

const PresetRecipe* presetRecipe(PresetId id);
QString presetName(PresetId id);
QString presetKey(PresetId id);
PresetId presetIdFromKey(const QString& key);
bool presetIsMonochrome(PresetId id);
EffectiveEdit combinePreset(const EditParams& manual);

} // namespace cf
