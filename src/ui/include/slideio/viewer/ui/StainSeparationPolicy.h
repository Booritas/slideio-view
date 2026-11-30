#pragma once

#include "slideio/viewer/core/StainRendition.h"

#include <string>

namespace slideio::viewer::ui
{

/// Whether the View > Stain Separation entries can be used, and why not.
struct StainMenuState
{
    bool enabled = false;
    /// The residual option exists only for the two-stain presets.
    bool residualEnabled = false;
    /// Shown as the tooltip of a disabled entry; empty when enabled.
    std::string disabledReason;
};

[[nodiscard]] StainMenuState stainMenuState(bool slideOpen, bool auxImageShown, bool applies,
                                            core::StainPreset selected);

/// The rendition after the toggle shortcut: off when anything is shown,
/// otherwise the last preset used (H&E the first time).
[[nodiscard]] core::StainRendition toggledStain(core::StainRendition current, core::StainPreset lastPreset,
                                                bool lastResidual);

/// Status-bar text; empty when no stain separation is shown.
[[nodiscard]] std::string stainStatusText(core::StainRendition r);

/// Caption of the channels panel; empty when no stain separation is shown.
[[nodiscard]] std::string stainChannelsCaption(core::StainRendition r);

/// What the slide rect is cleared to before tiles are drawn, so an area whose
/// tiles have not loaded yet reads as the background the loaded ones sit on.
enum class SlideRectBackground
{
    /// Left at the chrome grey: a 1- or 2-channel slide could be brightfield or
    /// fluorescence, and guessing white would glare under a dark image.
    Chrome,
    White, ///< RGB brightfield: slide glass.
    Black, ///< Fluorescence and every stain view: the additive composite's neutral.
};

/// A stain view is black whatever its channel count: H&E and H-DAB without the
/// residual have two channels, which alone would leave the slide rect grey.
[[nodiscard]] SlideRectBackground slideRectBackground(int numChannels, bool isBrightfield,
                                                      core::StainPreset stainPreset);

} // namespace slideio::viewer::ui
