#pragma once

#include "slideio/viewer/core/TileKey.h"

namespace slideio::viewer::core
{

/// Stain-separation preset: which dyes SlideIO unmixes an RGB brightfield scene into.
enum class StainPreset { None, HE, HDAB, HED };

/// What is shown for a scene: a preset plus whether the residual channel is added.
struct StainRendition
{
    StainPreset preset = StainPreset::None;
    bool residual = false;

    bool operator==(const StainRendition& other) const
    {
        return preset == other.preset && residual == other.residual;
    }
    bool operator!=(const StainRendition& other) const { return !(*this == other); }
};

/// A rendition together with the colour mode of the RGB it is computed from.
struct StainRequest
{
    StainRendition rendition;
    ColorMode inputMode = ColorMode::Raw;
};

} // namespace slideio::viewer::core
