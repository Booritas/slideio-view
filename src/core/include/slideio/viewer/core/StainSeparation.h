#pragma once

#include <string>

#include "slideio/viewer/core/Types.h"

namespace slideio::viewer::core
{

/// True for an 8- or 16-bit three-channel, non-fluorescence scene that is not an auxiliary image.
bool stainSeparationApplies(int numChannels, DataType dt, bool fluorescenceHint, bool isAuxImage);

/// A residual channel exists only for the two-stain presets.
bool residualAllowed(StainPreset preset);

/// The rendition SlideIO would actually produce: a residual it would refuse is dropped.
StainRendition effectiveRendition(StainRendition r);

/// Fixed short tag of the effective rendition ("" for None, "HE", "HE+R", "HDAB", "HDAB+R", "HED").
std::string stainRenditionTag(StainRendition r);

/// User-facing name of a preset ("RGB" for None).
std::string stainPresetDisplayName(StainPreset preset);

/// Tint a stain channel by SlideIO's channel name; unknown names get the index-based fluorescence default.
void assignStainChannelColor(ChannelInfo& channel, int index);

} // namespace slideio::viewer::core
