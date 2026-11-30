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

} // namespace slideio::viewer::ui
