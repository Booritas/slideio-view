#pragma once

#include "slideio/viewer/core/ResultsWatch.h"

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace slideio::viewer::core
{

/// A layer that is updating, with the objects written to it so far when known.
struct ResultsLayerLive
{
    std::string layer;
    std::optional<int64_t> written;
};

struct ResultsRefreshRequest
{
    std::vector<std::string> forcedLayers;  ///< sorted, unique
    std::string reason;
};

/// Turns store events into "which layers are updating" and "a refresh is due".
class ResultsChangeTracker
{
public:
    /// Marks a stage running from a source that has no event for it; no count.
    /// A seeded layer ends when a completion or failure names it among its
    /// layers, whatever that stage is called, or names the seeded stage itself.
    void seedRunning(const std::string& stage, const std::vector<std::string>& layers);
    void apply(const ResultsEvent& event);
    [[nodiscard]] bool refreshDue() const;
    /// Returns the pending request and clears refreshDue().
    ResultsRefreshRequest takeRefresh();
    /// Every updating layer, in name order.
    [[nodiscard]] std::vector<ResultsLayerLive> liveLayers() const;

private:
    struct Stage
    {
        std::set<std::string> layers;
        std::optional<int64_t> written;
    };

    void addReason(const std::string& reason);

    std::map<std::string, Stage> m_stages;
    /// Seeded stages, kept apart from the real ones: only a seed loses a layer
    /// to the completion of a stage with another name.
    std::map<std::string, std::set<std::string>> m_seeded;
    bool m_due = false;
    std::set<std::string> m_forced;
    std::vector<std::string> m_reasons;
};

} // namespace slideio::viewer::core
