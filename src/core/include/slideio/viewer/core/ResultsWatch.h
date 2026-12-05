#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace slideio::viewer::core
{

/// What happened in a results store, as far as the viewer cares.
enum class ResultsEventKind
{
    LayerDeclared,
    LayerDropped,
    LabelAdded,
    ObjectsAdded,
    ObjectsAnnotated,
    StageRunning,
    StageComplete,
    StageFailed,
    StageDiscarded,
    Other
};

struct ResultsEvent
{
    ResultsEventKind kind = ResultsEventKind::Other;
    int64_t sequence = 0;
    std::string stage;                ///< name; empty when the kind carries none
    std::vector<std::string> layers;  ///< names the event concerns
    int64_t objectCount = 0;          ///< ObjectsAdded / StageDiscarded
};

/// A blocking reader of a store's event journal. Used from one thread.
class ResultsWatch
{
public:
    virtual ~ResultsWatch() = default;
    /// Waits up to `timeoutMs` for the next event; false when none arrived.
    virtual bool next(int timeoutMs, ResultsEvent& out) = 0;
};

using WatchFactory = std::function<std::unique_ptr<ResultsWatch>()>;

} // namespace slideio::viewer::core
