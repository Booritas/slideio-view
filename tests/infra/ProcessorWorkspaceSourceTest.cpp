#include "slideio/viewer/infra/ProcessorWorkspaceSource.h"

#include "support/ProcessorFixture.h"

#include <catch2/catch_test_macros.hpp>

#include <QTemporaryDir>

#include <algorithm>
#include <string>
#include <vector>

using slideio::viewer::core::Rect;
using slideio::viewer::core::ResultsError;
using slideio::viewer::core::ResultsEvent;
using slideio::viewer::core::ResultsEventKind;
using slideio::viewer::core::ResultsLostPosition;
using slideio::viewer::core::ResultsWatch;
using slideio::viewer::infra::ProcessorWorkspaceSource;
using slideio::viewer::test::ProcessorFixture;

namespace
{

constexpr int kTissue = 0;
constexpr int kNuclei = 1;
const Rect<double> kWholeRect{0.0, 0.0, 1000.0, 1000.0};

std::string tempPath(const QTemporaryDir& dir)
{
    return dir.path().toUtf8().toStdString();
}

int classIndex(const ProcessorWorkspaceSource& source, int layer, const std::string& name)
{
    const auto layers = source.layers();
    const auto& classes = layers.at(static_cast<size_t>(layer)).classes;
    for (size_t i = 0; i < classes.size(); ++i) {
        if (classes[i].name == name) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

} // namespace

TEST_CASE("ProcessorWorkspaceSourceTest: OpenRefusesFolderWithoutStore", "[infra][ProcessorWorkspaceSource]")
{
    QTemporaryDir temporary;
    REQUIRE(temporary.isValid());
    const std::string dir = tempPath(temporary);
    try {
        ProcessorWorkspaceSource::open(dir);
        FAIL("open succeeded on a folder without workspace.store");
    } catch (const ResultsError& error) {
        const std::string message = error.what();
        CHECK(message.find("no workspace.store in") != std::string::npos);
        CHECK(message.find(dir) != std::string::npos);
    }
}

TEST_CASE("ProcessorWorkspaceSourceTest: ProvenanceIsRead", "[infra][ProcessorWorkspaceSource]")
{
    QTemporaryDir temporary;
    REQUIRE(temporary.isValid());
    auto fixture = ProcessorFixture::create(tempPath(temporary));
    auto source = ProcessorWorkspaceSource::open(tempPath(temporary));

    const auto provenance = source->provenance();
    CHECK(provenance.slidePath == "/slides/fixture.svs");
    CHECK(provenance.scene == 1);
}

TEST_CASE("ProcessorWorkspaceSourceTest: LayersAndClasses", "[infra][ProcessorWorkspaceSource]")
{
    QTemporaryDir temporary;
    REQUIRE(temporary.isValid());
    auto fixture = ProcessorFixture::create(tempPath(temporary));
    auto source = ProcessorWorkspaceSource::open(tempPath(temporary));

    const auto layers = source->layers();
    REQUIRE(layers.size() == 2);
    CHECK(layers[0].name == "tissue");
    CHECK(layers[0].objectCount == 1);
    CHECK(layers[0].classes.empty());
    CHECK(layers[0].stageState.empty());
    CHECK(layers[1].name == "nuclei");
    CHECK(layers[1].objectCount == 30);
    CHECK(layers[1].stageState.empty());
    // Equal counts sort by name: stroma before tumour. The asserted stroma label counts.
    REQUIRE(layers[1].classes.size() == 2);
    CHECK(layers[1].classes[0].name == "stroma");
    CHECK(layers[1].classes[0].objectCount == 10);
    CHECK(layers[1].classes[1].name == "tumour");
    CHECK(layers[1].classes[1].objectCount == 10);
    // Unclassified: an empty effective label set, the asserted stroma label included.
    CHECK(layers[0].unclassifiedCount == 1);
    CHECK(layers[1].unclassifiedCount == 10);
}

TEST_CASE("ProcessorWorkspaceSourceTest: SiblingSharesLayersAndReadsTheSameStore", "[infra][ProcessorWorkspaceSource]")
{
    QTemporaryDir temporary;
    REQUIRE(temporary.isValid());
    auto fixture = ProcessorFixture::create(tempPath(temporary));
    auto source = ProcessorWorkspaceSource::open(tempPath(temporary));
    const auto opener = source->sibling();
    REQUIRE(opener);
    const auto sibling = opener();
    REQUIRE(sibling != nullptr);

    const auto layers = source->layers();
    const auto siblingLayers = sibling->layers();
    REQUIRE(siblingLayers.size() == layers.size());
    for (size_t l = 0; l < layers.size(); ++l) {
        CHECK(siblingLayers[l].name == layers[l].name);
        CHECK(siblingLayers[l].objectCount == layers[l].objectCount);
        CHECK(siblingLayers[l].unclassifiedCount == layers[l].unclassifiedCount);
        REQUIRE(siblingLayers[l].classes.size() == layers[l].classes.size());
        for (size_t c = 0; c < layers[l].classes.size(); ++c) {
            CHECK(siblingLayers[l].classes[c].name == layers[l].classes[c].name);
        }
    }
    CHECK(sibling->provenance().slidePath == source->provenance().slidePath);

    // Same class indices: the sibling scans what the primary queries.
    int visits = 0;
    std::vector<int> classesSeen;
    sibling->scan(
        kNuclei,
        [&](const Rect<double>&, const std::vector<int>& classes) {
            ++visits;
            classesSeen.insert(classesSeen.end(), classes.begin(), classes.end());
        },
        [](double) { return true; });
    CHECK(visits == 30);
    CHECK(std::count(classesSeen.begin(), classesSeen.end(), classIndex(*source, kNuclei, "stroma")) == 10);
    CHECK(std::count(classesSeen.begin(), classesSeen.end(), classIndex(*source, kNuclei, "tumour")) == 10);
}

TEST_CASE("ProcessorWorkspaceSourceTest: QueryReturnsIntersectingWithHoles", "[infra][ProcessorWorkspaceSource]")
{
    QTemporaryDir temporary;
    REQUIRE(temporary.isValid());
    auto fixture = ProcessorFixture::create(tempPath(temporary));
    auto source = ProcessorWorkspaceSource::open(tempPath(temporary));

    const auto answer = source->query(kTissue, Rect<double>{0.0, 0.0, 50.0, 50.0}, 100);
    CHECK_FALSE(answer.overBudget);
    CHECK(answer.inView == 1);
    REQUIRE(answer.objects.size() == 1);
    const auto& object = answer.objects[0];
    CHECK(object.id == fixture->tissueId());
    CHECK(object.layer == kTissue);
    CHECK(object.classes.empty());
    REQUIRE(object.rings.size() == 2);
    CHECK_FALSE(object.rings[0].hole);
    CHECK(object.rings[0].points.size() == 4);
    CHECK(object.rings[1].hole);
    CHECK(object.rings[1].points.size() == 4);
    CHECK(object.bounds.x == 0.0);
    CHECK(object.bounds.y == 0.0);
    CHECK(object.bounds.width == 1000.0);
    CHECK(object.bounds.height == 1000.0);
}

TEST_CASE("ProcessorWorkspaceSourceTest: QueryOverBudget", "[infra][ProcessorWorkspaceSource]")
{
    QTemporaryDir temporary;
    REQUIRE(temporary.isValid());
    auto fixture = ProcessorFixture::create(tempPath(temporary));
    auto source = ProcessorWorkspaceSource::open(tempPath(temporary));

    const auto answer = source->query(kNuclei, kWholeRect, 5);
    CHECK(answer.overBudget);
    CHECK(answer.inView == 30);
    CHECK(answer.objects.empty());
}

TEST_CASE("ProcessorWorkspaceSourceTest: ClassesIncludeAssertedLabels", "[infra][ProcessorWorkspaceSource]")
{
    QTemporaryDir temporary;
    REQUIRE(temporary.isValid());
    auto fixture = ProcessorFixture::create(tempPath(temporary));
    auto source = ProcessorWorkspaceSource::open(tempPath(temporary));

    const int stroma = classIndex(*source, kNuclei, "stroma");
    const int tumour = classIndex(*source, kNuclei, "tumour");
    REQUIRE(stroma >= 0);
    REQUIRE(tumour >= 0);

    const auto answer = source->query(kNuclei, kWholeRect, 100);
    REQUIRE(answer.objects.size() == 30);
    const auto find = [&](const std::string& id) {
        return std::find_if(answer.objects.begin(), answer.objects.end(),
                            [&](const auto& o) { return o.id == id; });
    };
    const auto stromaNucleus = find(fixture->stromaNucleusId());
    REQUIRE(stromaNucleus != answer.objects.end());
    CHECK(stromaNucleus->classes == std::vector<int>{stroma});
    const auto tumourNucleus = find(fixture->tumourNucleusId());
    REQUIRE(tumourNucleus != answer.objects.end());
    CHECK(tumourNucleus->classes == std::vector<int>{tumour});
    const auto unlabelled = std::count_if(answer.objects.begin(), answer.objects.end(),
                                          [](const auto& o) { return o.classes.empty(); });
    CHECK(unlabelled == 10);
}

TEST_CASE("ProcessorWorkspaceSourceTest: DetailsIncludeAssertedMeasurements", "[infra][ProcessorWorkspaceSource]")
{
    QTemporaryDir temporary;
    REQUIRE(temporary.isValid());
    auto fixture = ProcessorFixture::create(tempPath(temporary));
    auto source = ProcessorWorkspaceSource::open(tempPath(temporary));

    const auto details = source->details(fixture->stromaNucleusId());
    REQUIRE(details.has_value());
    CHECK(details->layer == "nuclei");
    CHECK(details->classes == std::vector<std::string>{"stroma"});
    CHECK(details->stage == "segment-nuclei");
    REQUIRE(details->measurements.size() == 2);
    CHECK(details->measurements[0].name == "area");
    CHECK(details->measurements[0].value == 100.0);
    CHECK(details->measurements[0].unit == "px\xC2\xB2");
    CHECK(details->measurements[0].assertedBy.empty());
    CHECK(details->measurements[1].name == "intensity.mean");
    CHECK(details->measurements[1].value == 128.0);
    CHECK(details->measurements[1].unit.empty());
    CHECK(details->measurements[1].assertedBy == ProcessorFixture::kClassifyStage);

    CHECK_FALSE(source->details("2:999999:999999").has_value());
    CHECK_FALSE(source->details("not an id").has_value());
}

TEST_CASE("ProcessorWorkspaceSourceTest: ScanVisitsEveryObjectAndCancels", "[infra][ProcessorWorkspaceSource]")
{
    QTemporaryDir temporary;
    REQUIRE(temporary.isValid());
    auto fixture = ProcessorFixture::create(tempPath(temporary));
    auto source = ProcessorWorkspaceSource::open(tempPath(temporary));

    int visits = 0;
    int classified = 0;
    double lastFraction = -1.0;
    source->scan(
        kNuclei,
        [&](const Rect<double>& bounds, const std::vector<int>& classes) {
            ++visits;
            CHECK(bounds.width == 10.0);
            if (!classes.empty()) {
                ++classified;
            }
        },
        [&](double fraction) {
            lastFraction = fraction;
            return true;
        });
    CHECK(visits == 30);
    CHECK(classified == 20);
    CHECK(lastFraction == 1.0);

    int cancelledVisits = 0;
    int progressCalls = 0;
    source->scan(
        kNuclei, [&](const Rect<double>&, const std::vector<int>&) { ++cancelledVisits; },
        [&](double) {
            ++progressCalls;
            return false;
        });
    CHECK(progressCalls == 1);
    CHECK(cancelledVisits < 30);
}

TEST_CASE("ProcessorWorkspaceSourceTest: ReadOnlySeesObjectsCommittedAfterOpen", "[infra][ProcessorWorkspaceSource]")
{
    QTemporaryDir temporary;
    REQUIRE(temporary.isValid());
    auto fixture = ProcessorFixture::create(tempPath(temporary));
    auto source = ProcessorWorkspaceSource::open(tempPath(temporary));

    CHECK(source->query(kNuclei, kWholeRect, 100).inView == 30);
    fixture->addNucleus(900, 900);
    const auto answer = source->query(kNuclei, kWholeRect, 100);
    CHECK(answer.inView == 31);
    CHECK(answer.objects.size() == 31);
}

TEST_CASE("ProcessorWorkspaceSourceTest: RunningLayerIsListedWithCompletedCount", "[infra][ProcessorWorkspaceSource]")
{
    QTemporaryDir temporary;
    REQUIRE(temporary.isValid());
    auto fixture = ProcessorFixture::create(tempPath(temporary));
    fixture->setNucleiRunning(10);
    auto source = ProcessorWorkspaceSource::open(tempPath(temporary));
    const auto layers = source->layers();
    REQUIRE(layers.size() > static_cast<size_t>(kNuclei));
    CHECK(layers[kNuclei].name == "nuclei");
    CHECK(layers[kNuclei].objectCount == 30);
    CHECK(layers[kNuclei].stageState == "running");
    CHECK(source->query(kNuclei, kWholeRect, 100).inView == 30);
}

TEST_CASE("ProcessorWorkspaceSourceTest: FailedLayerStaysListed", "[infra][ProcessorWorkspaceSource]")
{
    QTemporaryDir temporary;
    REQUIRE(temporary.isValid());
    auto fixture = ProcessorFixture::create(tempPath(temporary));
    fixture->addFailedLayer("vessels");
    auto source = ProcessorWorkspaceSource::open(tempPath(temporary));
    const auto layers = source->layers();
    auto it = std::find_if(layers.begin(), layers.end(), [](const auto& l) { return l.name == "vessels"; });
    REQUIRE(it != layers.end());
    CHECK(it->objectCount == 0);
    CHECK(it->stageState == "failed");
}

TEST_CASE("ProcessorWorkspaceSourceTest: EmptyWorkspaceListsNothing", "[infra][ProcessorWorkspaceSource]")
{
    QTemporaryDir temporary;
    REQUIRE(temporary.isValid());
    auto fixture = ProcessorFixture::create(tempPath(temporary));
    fixture->addEmptyLayer("empty");
    auto source = ProcessorWorkspaceSource::open(tempPath(temporary));
    const auto layers = source->layers();
    CHECK(std::none_of(layers.begin(), layers.end(), [](const auto& l) { return l.name == "empty"; }));
}

TEST_CASE("ProcessorWorkspaceSourceTest: FailedOutranksRunning", "[infra][ProcessorWorkspaceSource]")
{
    QTemporaryDir temporary;
    REQUIRE(temporary.isValid());
    auto fixture = ProcessorFixture::create(tempPath(temporary));
    fixture->setNucleiRunning(1);
    fixture->failRunningNucleiStage();
    {
        auto source = ProcessorWorkspaceSource::open(tempPath(temporary));
        CHECK(source->layers().at(kNuclei).stageState == "failed");
    }
    fixture->setNucleiRunning(1);
    auto source = ProcessorWorkspaceSource::open(tempPath(temporary));
    CHECK(source->layers().at(kNuclei).stageState == "failed");
}

namespace
{

std::vector<ResultsEvent> drain(ResultsWatch& watch)
{
    std::vector<ResultsEvent> events;
    ResultsEvent event;
    while (watch.next(1000, event)) {
        events.push_back(event);
    }
    return events;
}

} // namespace

TEST_CASE("ProcessorWorkspaceSourceTest: WatcherIsOfferedByDefault", "[infra][ProcessorWorkspaceSource]")
{
    QTemporaryDir temporary;
    REQUIRE(temporary.isValid());
    auto fixture = ProcessorFixture::create(tempPath(temporary));
    auto source = ProcessorWorkspaceSource::open(tempPath(temporary));
    CHECK(static_cast<bool>(source->watcher()));
}

TEST_CASE("ProcessorWorkspaceSourceTest: WatcherStartsAtOpenPosition", "[infra][ProcessorWorkspaceSource]")
{
    QTemporaryDir temporary;
    REQUIRE(temporary.isValid());
    auto fixture = ProcessorFixture::create(tempPath(temporary));
    auto source = ProcessorWorkspaceSource::open(tempPath(temporary));
    fixture->addNucleus(500, 900);
    auto watch = source->watcher()();
    REQUIRE(watch);
    const auto events = drain(*watch);

    std::vector<ResultsEventKind> kinds;
    for (const auto& e : events) {
        CHECK(e.stage == "segment-nuclei-extra-1");
        kinds.push_back(e.kind);
    }
    const auto at = [&](ResultsEventKind kind) {
        return std::find(kinds.begin(), kinds.end(), kind) - kinds.begin();
    };
    const auto size = static_cast<std::ptrdiff_t>(kinds.size());
    REQUIRE(at(ResultsEventKind::StageRunning) < size);
    REQUIRE(at(ResultsEventKind::ObjectsAdded) < size);
    REQUIRE(at(ResultsEventKind::StageComplete) < size);
    CHECK(at(ResultsEventKind::StageRunning) < at(ResultsEventKind::ObjectsAdded));
    CHECK(at(ResultsEventKind::ObjectsAdded) < at(ResultsEventKind::StageComplete));
    for (const auto& e : events) {
        if (e.kind == ResultsEventKind::ObjectsAdded) {
            CHECK(e.objectCount == 1);
            CHECK(e.layers == std::vector<std::string>{"nuclei"});
        }
        if (e.kind == ResultsEventKind::StageComplete) {
            CHECK(e.layers == std::vector<std::string>{"nuclei"});
        }
    }
}

TEST_CASE("ProcessorWorkspaceSourceTest: TimeoutReturnsFalse", "[infra][ProcessorWorkspaceSource]")
{
    QTemporaryDir temporary;
    REQUIRE(temporary.isValid());
    auto fixture = ProcessorFixture::create(tempPath(temporary));
    auto source = ProcessorWorkspaceSource::open(tempPath(temporary));
    auto watch = source->watcher()();
    ResultsEvent event;
    CHECK_FALSE(watch->next(50, event));
}

TEST_CASE("ProcessorWorkspaceSourceTest: RerunDiscardsThenRewrites", "[infra][ProcessorWorkspaceSource]")
{
    QTemporaryDir temporary;
    REQUIRE(temporary.isValid());
    auto fixture = ProcessorFixture::create(tempPath(temporary));
    auto source = ProcessorWorkspaceSource::open(tempPath(temporary));
    auto watch = source->watcher()();
    fixture->rerunNucleiStage();
    const auto events = drain(*watch);

    std::vector<ResultsEventKind> kinds;
    int64_t added = 0;
    int64_t discarded = 0;
    for (const auto& e : events) {
        CHECK(e.stage == "segment-nuclei");
        CHECK(e.layers == std::vector<std::string>{"nuclei"});
        if (e.kind == ResultsEventKind::StageDiscarded) {
            discarded += e.objectCount; // objects, edges and annotations each journal a discard
        }
        if (e.kind == ResultsEventKind::ObjectsAdded) {
            added += e.objectCount;
        }
        if (kinds.empty() || kinds.back() != e.kind) {
            kinds.push_back(e.kind);
        }
    }
    CHECK(kinds == std::vector<ResultsEventKind>{ResultsEventKind::StageRunning, ResultsEventKind::StageDiscarded,
                                                 ResultsEventKind::ObjectsAdded, ResultsEventKind::StageComplete});
    CHECK(discarded == 30);
    CHECK(added == 30);

    // A fresh open reads the layer as before: 30 objects and the tumour row label. The stroma assertion is
    // the classify stage's and went with the old object ids.
    auto fresh = ProcessorWorkspaceSource::open(tempPath(temporary));
    const auto layers = fresh->layers();
    REQUIRE(layers.size() > static_cast<size_t>(kNuclei));
    CHECK(layers[kNuclei].objectCount == 30);
    CHECK(classIndex(*fresh, kNuclei, "tumour") >= 0);
}

TEST_CASE("ProcessorWorkspaceSourceTest: LayerDeclaredNamesTheLayer", "[infra][ProcessorWorkspaceSource]")
{
    QTemporaryDir temporary;
    REQUIRE(temporary.isValid());
    auto fixture = ProcessorFixture::create(tempPath(temporary));
    auto source = ProcessorWorkspaceSource::open(tempPath(temporary));
    auto watch = source->watcher()();
    fixture->addEmptyLayer("later");
    const auto events = drain(*watch);
    const auto declared = std::find_if(events.begin(), events.end(), [](const ResultsEvent& e) {
        return e.kind == ResultsEventKind::LayerDeclared;
    });
    REQUIRE(declared != events.end());
    CHECK(declared->layers == std::vector<std::string>{"later"});
}

TEST_CASE("ProcessorWorkspaceSourceTest: TruncatedPositionIsLost", "[infra][ProcessorWorkspaceSource]")
{
    QTemporaryDir temporary;
    REQUIRE(temporary.isValid());
    auto fixture = ProcessorFixture::create(tempPath(temporary));
    auto source = ProcessorWorkspaceSource::open(tempPath(temporary));
    auto watch = source->watcher()();
    fixture->addNucleus(500, 900);
    fixture->truncateJournalBelow(fixture->newestSequence() + 1);
    ResultsEvent event;
    CHECK_THROWS_AS(watch->next(100, event), ResultsLostPosition);
}

TEST_CASE("ProcessorWorkspaceSourceTest: SiblingWatcherStartsAtOpenPosition", "[infra][ProcessorWorkspaceSource]")
{
    QTemporaryDir temporary;
    REQUIRE(temporary.isValid());
    auto fixture = ProcessorFixture::create(tempPath(temporary));
    auto source = ProcessorWorkspaceSource::open(tempPath(temporary));
    const auto sibling = source->sibling()();
    REQUIRE(sibling != nullptr);
    const auto watcher = sibling->watcher();
    REQUIRE(watcher);
    auto watch = watcher();
    ResultsEvent event;
    CHECK_FALSE(watch->next(50, event));   // nothing the fixture wrote before the open is replayed
}
