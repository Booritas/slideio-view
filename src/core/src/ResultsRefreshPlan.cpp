#include "slideio/viewer/core/ResultsRefreshPlan.h"

#include <algorithm>

namespace slideio::viewer::core
{

namespace
{

bool sameClasses(const std::vector<ResultClassInfo>& a, const std::vector<ResultClassInfo>& b)
{
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const ResultClassInfo& x, const ResultClassInfo& y) {
        return x.name == y.name && x.objectCount == y.objectCount;
    });
}

} // namespace

std::vector<ResultsRefreshStep> planResultsRefresh(const std::vector<ResultLayerInfo>& oldLayers,
                                                   const std::vector<ResultLayerInfo>& newLayers,
                                                   const std::vector<std::string>& forcedLayers,
                                                   const std::vector<bool>& oldScanUnfinished)
{
    std::vector<ResultsRefreshStep> steps(newLayers.size());
    for (size_t n = 0; n < newLayers.size(); ++n) {
        const ResultLayerInfo& layer = newLayers[n];
        if (std::find(forcedLayers.begin(), forcedLayers.end(), layer.name) != forcedLayers.end()) {
            continue;
        }
        for (size_t i = 0; i < oldLayers.size(); ++i) {
            const ResultLayerInfo& old = oldLayers[i];
            if (old.name != layer.name) {
                continue;
            }
            const bool unfinished = i < oldScanUnfinished.size() && oldScanUnfinished[i];
            if (!unfinished && old.objectCount == layer.objectCount
                && old.unclassifiedCount == layer.unclassifiedCount && sameClasses(old.classes, layer.classes)) {
                steps[n].carry = true;
                steps[n].carryFrom = static_cast<int>(i);
            }
            break;
        }
    }
    return steps;
}

bool resultLayerListChanged(const std::vector<ResultLayerInfo>& oldLayers, const std::vector<ResultLayerInfo>& newLayers)
{
    if (oldLayers.size() != newLayers.size()) {
        return true;
    }
    for (size_t i = 0; i < oldLayers.size(); ++i) {
        if (oldLayers[i].name != newLayers[i].name || !sameClasses(oldLayers[i].classes, newLayers[i].classes)) {
            return true;
        }
    }
    return false;
}

bool resultLayerRowsChanged(const std::vector<ResultLayerInfo>& oldLayers, const std::vector<ResultLayerInfo>& newLayers)
{
    if (resultLayerListChanged(oldLayers, newLayers)) {
        return true;
    }
    for (size_t i = 0; i < oldLayers.size(); ++i) {
        const ResultLayerInfo& a = oldLayers[i];
        const ResultLayerInfo& b = newLayers[i];
        if (a.objectCount != b.objectCount || a.unclassifiedCount != b.unclassifiedCount
            || a.stageState != b.stageState) {
            return true;
        }
    }
    return false;
}

} // namespace slideio::viewer::core
