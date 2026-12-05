#include "slideio/viewer/core/ResultsChangeTracker.h"

#include <iterator>

namespace slideio::viewer::core
{

void ResultsChangeTracker::seedRunning(const std::string& stage, const std::vector<std::string>& layers)
{
    m_seeded[stage].insert(layers.begin(), layers.end());
}

void ResultsChangeTracker::addReason(const std::string& reason)
{
    m_due = true;
    for (const auto& r : m_reasons)
    {
        if (r == reason)
        {
            return;
        }
    }
    m_reasons.push_back(reason);
}

void ResultsChangeTracker::apply(const ResultsEvent& event)
{
    switch (event.kind)
    {
    case ResultsEventKind::StageRunning:
    {
        Stage& s = m_stages[event.stage];
        s.layers.insert(event.layers.begin(), event.layers.end());
        s.written = 0;
        break;
    }
    case ResultsEventKind::ObjectsAdded:
    {
        Stage& s = m_stages[event.stage];
        s.layers.insert(event.layers.begin(), event.layers.end());
        s.written = s.written.value_or(0) + event.objectCount;
        break;
    }
    case ResultsEventKind::ObjectsAnnotated:
        m_stages[event.stage];
        break;
    case ResultsEventKind::StageComplete:
    case ResultsEventKind::StageFailed:
    {
        const auto it = m_stages.find(event.stage);
        if (it != m_stages.end())
        {
            m_forced.insert(it->second.layers.begin(), it->second.layers.end());
            m_stages.erase(it);
        }
        const auto seeded = m_seeded.find(event.stage);
        if (seeded != m_seeded.end())
        {
            m_forced.insert(seeded->second.begin(), seeded->second.end());
            m_seeded.erase(seeded);
        }
        // A seed's stage name is not the real one, so the layers the event
        // names end it; they are refreshed even when their counts are unchanged.
        // A real stage keeps its layers until it ends itself.
        m_forced.insert(event.layers.begin(), event.layers.end());
        for (auto s = m_seeded.begin(); s != m_seeded.end();)
        {
            for (const auto& layer : event.layers)
            {
                s->second.erase(layer);
            }
            s = s->second.empty() ? m_seeded.erase(s) : std::next(s);
        }
        const bool complete = event.kind == ResultsEventKind::StageComplete;
        addReason("stage '" + event.stage + (complete ? "' complete" : "' failed"));
        break;
    }
    case ResultsEventKind::LayerDeclared:
    case ResultsEventKind::LayerDropped:
    case ResultsEventKind::LabelAdded:
        addReason("layer list changed");
        break;
    case ResultsEventKind::StageDiscarded:
    case ResultsEventKind::Other:
        break;
    }
}

bool ResultsChangeTracker::refreshDue() const
{
    return m_due;
}

ResultsRefreshRequest ResultsChangeTracker::takeRefresh()
{
    ResultsRefreshRequest request;
    request.forcedLayers.assign(m_forced.begin(), m_forced.end());
    for (const auto& r : m_reasons)
    {
        if (!request.reason.empty())
        {
            request.reason += "; ";
        }
        request.reason += r;
    }
    m_due = false;
    m_forced.clear();
    m_reasons.clear();
    return request;
}

std::vector<ResultsLayerLive> ResultsChangeTracker::liveLayers() const
{
    std::map<std::string, std::optional<int64_t>> live;
    for (const auto& entry : m_seeded)
    {
        for (const auto& layer : entry.second)
        {
            live[layer];
        }
    }
    for (const auto& entry : m_stages)
    {
        for (const auto& layer : entry.second.layers)
        {
            auto& written = live[layer];
            if (entry.second.written)
            {
                written = written.value_or(0) + *entry.second.written;
            }
        }
    }
    std::vector<ResultsLayerLive> out;
    out.reserve(live.size());
    for (const auto& entry : live)
    {
        out.push_back({entry.first, entry.second});
    }
    return out;
}

} // namespace slideio::viewer::core
