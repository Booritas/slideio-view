#include "slideio/viewer/ui/StainSeparationPolicy.h"

#include "slideio/viewer/core/StainSeparation.h"

namespace slideio::viewer::ui
{

using core::StainPreset;
using core::StainRendition;

StainMenuState stainMenuState(bool slideOpen, bool auxImageShown, bool applies, StainPreset selected)
{
    StainMenuState state;
    if (!slideOpen)
    {
        state.disabledReason = "No slide is open.";
        return state;
    }
    if (auxImageShown)
    {
        state.disabledReason = "Stain separation is not available for associated images.";
        return state;
    }
    if (!applies)
    {
        state.disabledReason = "Stain separation needs an 8- or 16-bit RGB brightfield slide.";
        return state;
    }
    state.enabled = true;
    state.residualEnabled = core::residualAllowed(selected);
    return state;
}

StainRendition toggledStain(StainRendition current, StainPreset lastPreset, bool lastResidual)
{
    if (current.preset != StainPreset::None)
    {
        return {};
    }
    StainRendition next;
    next.preset = lastPreset == StainPreset::None ? StainPreset::HE : lastPreset;
    next.residual = lastResidual && core::residualAllowed(next.preset);
    return next;
}

std::string stainStatusText(StainRendition r)
{
    if (r.preset == StainPreset::None)
    {
        return {};
    }
    std::string text = "Stains: " + core::stainPresetDisplayName(r.preset);
    if (r.residual)
    {
        text += " + residual";
    }
    return text;
}

std::string stainChannelsCaption(StainRendition r)
{
    if (r.preset == StainPreset::None)
    {
        return {};
    }
    // U+2014 written as UTF-8 bytes so the source encoding cannot matter.
    return std::string("Stain separation \xE2\x80\x94 ") + core::stainPresetDisplayName(r.preset);
}

SlideRectBackground slideRectBackground(int numChannels, bool isBrightfield, StainPreset stainPreset)
{
    if (stainPreset != StainPreset::None)
    {
        return SlideRectBackground::Black;
    }
    if (numChannels < 3)
    {
        return SlideRectBackground::Chrome;
    }
    return isBrightfield ? SlideRectBackground::White : SlideRectBackground::Black;
}

} // namespace slideio::viewer::ui
