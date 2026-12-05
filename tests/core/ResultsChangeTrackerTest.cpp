#include <catch2/catch_test_macros.hpp>

#include "slideio/viewer/core/ResultsChangeTracker.h"

#include <string>
#include <vector>

using namespace slideio::viewer::core;

namespace
{
ResultsEvent event(ResultsEventKind kind, const std::string& stage = {}, std::vector<std::string> layers = {},
                   int64_t count = 0)
{
    ResultsEvent e;
    e.kind = kind;
    e.stage = stage;
    e.layers = std::move(layers);
    e.objectCount = count;
    return e;
}

using Strings = std::vector<std::string>;
}

TEST_CASE("ResultsChangeTracker RunningMarksItsLayersUpdating", "[core][ResultsChangeTracker]")
{
    ResultsChangeTracker t;
    t.apply(event(ResultsEventKind::StageRunning, "seg", {"nuclei"}));
    const auto live = t.liveLayers();
    REQUIRE(live.size() == 1);
    REQUIRE(live[0].layer == "nuclei");
    REQUIRE(live[0].written == 0);
    REQUIRE_FALSE(t.refreshDue());
}

TEST_CASE("ResultsChangeTracker ObjectsAddedAccumulatesAndAddsLayer", "[core][ResultsChangeTracker]")
{
    ResultsChangeTracker t;
    t.apply(event(ResultsEventKind::StageRunning, "seg", {"nuclei"}));
    t.apply(event(ResultsEventKind::ObjectsAdded, "seg", {"vessels"}, 12));
    t.apply(event(ResultsEventKind::ObjectsAdded, "seg", {"vessels"}, 8));
    const auto live = t.liveLayers();
    REQUIRE(live.size() == 2);
    REQUIRE(live[0].layer == "nuclei");
    REQUIRE(live[0].written == 20);
    REQUIRE(live[1].layer == "vessels");
    REQUIRE(live[1].written == 20);
}

TEST_CASE("ResultsChangeTracker ObjectsAddedForUnknownLayerIsTracked", "[core][ResultsChangeTracker]")
{
    ResultsChangeTracker t;
    t.apply(event(ResultsEventKind::ObjectsAdded, "seg", {"new"}, 5));
    const auto live = t.liveLayers();
    REQUIRE(live.size() == 1);
    REQUIRE(live[0].layer == "new");
    REQUIRE(live[0].written == 5);
}

TEST_CASE("ResultsChangeTracker CompleteForcesTouchedLayersAndEndsUpdating", "[core][ResultsChangeTracker]")
{
    ResultsChangeTracker t;
    t.apply(event(ResultsEventKind::StageRunning, "seg", {"nuclei"}));
    t.apply(event(ResultsEventKind::ObjectsAdded, "seg", {"vessels"}, 3));
    t.apply(event(ResultsEventKind::StageComplete, "seg"));
    REQUIRE(t.refreshDue());
    const auto req = t.takeRefresh();
    REQUIRE(req.forcedLayers == Strings{"nuclei", "vessels"});
    REQUIRE(req.reason == "stage 'seg' complete");
    REQUIRE(t.liveLayers().empty());
    REQUIRE_FALSE(t.refreshDue());
}

TEST_CASE("ResultsChangeTracker FailedBehavesLikeComplete", "[core][ResultsChangeTracker]")
{
    ResultsChangeTracker t;
    t.apply(event(ResultsEventKind::StageRunning, "seg", {"nuclei"}));
    t.apply(event(ResultsEventKind::StageFailed, "seg"));
    REQUIRE(t.refreshDue());
    const auto req = t.takeRefresh();
    REQUIRE(req.forcedLayers == Strings{"nuclei"});
    REQUIRE(req.reason == "stage 'seg' failed");
    REQUIRE(t.liveLayers().empty());
}

TEST_CASE("ResultsChangeTracker TwoCompletionsMerge", "[core][ResultsChangeTracker]")
{
    ResultsChangeTracker t;
    t.apply(event(ResultsEventKind::StageRunning, "a", {"x"}));
    t.apply(event(ResultsEventKind::StageRunning, "b", {"y"}));
    t.apply(event(ResultsEventKind::StageComplete, "a"));
    t.apply(event(ResultsEventKind::StageComplete, "b"));
    const auto req = t.takeRefresh();
    REQUIRE(req.forcedLayers == Strings{"x", "y"});
    REQUIRE(req.reason == "stage 'a' complete; stage 'b' complete");
}

TEST_CASE("ResultsChangeTracker DeclaredDroppedLabelAddedForceNothing", "[core][ResultsChangeTracker]")
{
    for (auto kind : {ResultsEventKind::LayerDeclared, ResultsEventKind::LayerDropped, ResultsEventKind::LabelAdded})
    {
        ResultsChangeTracker t;
        t.apply(event(kind, {}, {"nuclei"}));
        REQUIRE(t.refreshDue());
        const auto req = t.takeRefresh();
        REQUIRE(req.forcedLayers.empty());
        REQUIRE(req.reason == "layer list changed");
    }
}

TEST_CASE("ResultsChangeTracker OtherAndDiscardedChangeNothing", "[core][ResultsChangeTracker]")
{
    ResultsChangeTracker t;
    t.apply(event(ResultsEventKind::Other));
    t.apply(event(ResultsEventKind::StageDiscarded, "seg", {"nuclei"}, 7));
    REQUIRE_FALSE(t.refreshDue());
    REQUIRE(t.liveLayers().empty());
}

TEST_CASE("ResultsChangeTracker LayerUnderTwoStagesStaysUpdatingUntilBoth", "[core][ResultsChangeTracker]")
{
    ResultsChangeTracker t;
    t.apply(event(ResultsEventKind::StageRunning, "a", {"nuclei"}));
    t.apply(event(ResultsEventKind::StageRunning, "b", {"nuclei"}));
    t.apply(event(ResultsEventKind::StageComplete, "a"));
    REQUIRE(t.liveLayers().size() == 1);
    t.apply(event(ResultsEventKind::StageComplete, "b"));
    REQUIRE(t.liveLayers().empty());
}

TEST_CASE("ResultsChangeTracker SeedRunningHasNoCount", "[core][ResultsChangeTracker]")
{
    ResultsChangeTracker t;
    t.seedRunning("seg", {"nuclei"});
    auto live = t.liveLayers();
    REQUIRE(live.size() == 1);
    REQUIRE_FALSE(live[0].written.has_value());
    t.apply(event(ResultsEventKind::ObjectsAdded, "seg", {"nuclei"}, 4));
    live = t.liveLayers();
    REQUIRE(live[0].written == 4);
}

TEST_CASE("ResultsChangeTracker AnnotatedMarksStageTouchedUnknown", "[core][ResultsChangeTracker]")
{
    ResultsChangeTracker t;
    t.apply(event(ResultsEventKind::ObjectsAnnotated, "seg"));
    REQUIRE(t.liveLayers().empty());
    REQUIRE_FALSE(t.refreshDue());
}

TEST_CASE("ResultsChangeTracker SeededLayerEndsWhenItsStageCompletes", "[core][ResultsChangeTracker]")
{
    ResultsChangeTracker t;
    t.seedRunning("<running at attach>", {"nuclei"});
    t.seedRunning("<running at attach>", {"vessels"});
    // The real stage's name was never seen: only the event's layers tie it to the seed.
    t.apply(event(ResultsEventKind::StageComplete, "segment-nuclei", {"nuclei"}));
    const auto live = t.liveLayers();
    REQUIRE(live.size() == 1);
    REQUIRE(live[0].layer == "vessels");
    REQUIRE(t.refreshDue());
    REQUIRE(t.takeRefresh().forcedLayers == Strings{"nuclei"});   // forced even with an unchanged count

    t.apply(event(ResultsEventKind::StageFailed, "segment-vessels", {"vessels"}));
    REQUIRE(t.liveLayers().empty());
    REQUIRE(t.takeRefresh().forcedLayers == Strings{"vessels"});
}

TEST_CASE("ResultsChangeTracker SeededLayerEndsAfterItsStageWasSeenRunning", "[core][ResultsChangeTracker]")
{
    ResultsChangeTracker t;
    t.seedRunning("<running at attach>", {"nuclei"});
    t.apply(event(ResultsEventKind::StageRunning, "segment-nuclei", {"nuclei"}));
    t.apply(event(ResultsEventKind::StageComplete, "segment-nuclei", {"nuclei"}));
    REQUIRE(t.liveLayers().empty());
}

TEST_CASE("ResultsChangeTracker CompletionNamingALayerLeavesOtherRealStagesRunning", "[core][ResultsChangeTracker]")
{
    ResultsChangeTracker t;
    t.apply(event(ResultsEventKind::StageRunning, "a", {"nuclei"}));
    t.apply(event(ResultsEventKind::StageRunning, "b", {"nuclei"}));
    t.apply(event(ResultsEventKind::StageComplete, "a", {"nuclei"}));
    const auto live = t.liveLayers();
    REQUIRE(live.size() == 1);
    REQUIRE(live[0].layer == "nuclei");
    REQUIRE(live[0].written == 0);
}

TEST_CASE("ResultsChangeTracker CompletionForcesItsEventLayers", "[core][ResultsChangeTracker]")
{
    ResultsChangeTracker t;
    t.apply(event(ResultsEventKind::StageComplete, "unseen", {"vessels"}));
    REQUIRE(t.takeRefresh().forcedLayers == Strings{"vessels"});
}
