#pragma once

#include "slideio/viewer/core/ResultsSource.h"

#include <string>
#include <vector>

namespace slideio::viewer::core
{

/// One entry per NEW layer: carry its content over from `carryFrom` in the old list, or refresh it.
struct ResultsRefreshStep
{
    bool carry = false;
    int carryFrom = -1;
};

/// A new layer carries from old index i when it has the same name, is not forced, has equal
/// object, unclassified and per-class counts (same order), and the old scan was finished.
/// `stageState` is ignored. `oldScanUnfinished` is indexed like `oldLayers`.
[[nodiscard]] std::vector<ResultsRefreshStep> planResultsRefresh(const std::vector<ResultLayerInfo>& oldLayers,
                                                                 const std::vector<ResultLayerInfo>& newLayers,
                                                                 const std::vector<std::string>& forcedLayers,
                                                                 const std::vector<bool>& oldScanUnfinished);

/// True when the layer names (in order) differ or any same-named layer has different classes.
[[nodiscard]] bool resultLayerListChanged(const std::vector<ResultLayerInfo>& oldLayers,
                                          const std::vector<ResultLayerInfo>& newLayers);

} // namespace slideio::viewer::core
