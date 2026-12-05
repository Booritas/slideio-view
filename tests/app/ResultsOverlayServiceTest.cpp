#include <catch2/catch_test_macros.hpp>

#include "slideio/viewer/app/ResultsOverlayService.h"
#include "slideio/viewer/core/OverviewGrid.h"
#include "slideio/viewer/core/ResultsPalette.h"
#include "slideio/viewer/core/ResultsWatch.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace slideio::viewer;
using Service = app::ResultsOverlayService;
using Mode = Service::LayerMode;

namespace
{

constexpr auto kTimeout = std::chrono::seconds(20);

/// A gate a worker passes through; closed, it holds the worker until opened.
class Gate
{
public:
    void close()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_closed = true;
    }
    void open()
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_closed = false;
        }
        m_cv.notify_all();
    }
    void pass()
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        ++m_entered;
        m_cv.notify_all();
        m_cv.wait(lock, [this] { return !m_closed; });
    }
    bool waitEntered(int count)
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        return m_cv.wait_for(lock, kTimeout, [&] { return m_entered >= count; });
    }

private:
    std::mutex m_mutex;
    std::condition_variable m_cv;
    bool m_closed = false;
    int m_entered = 0;
};

/// State shared by every FakeResultsSource one factory opens, so a test sees
/// the calls the query source and the scan source both made.
struct FakeStore
{
    std::vector<core::ResultLayerInfo> layers;
    std::vector<std::vector<core::ResultObject>> objects;   // per layer
    std::vector<bool> overBudget;                           // per layer: query answers overBudget
    int64_t overBudgetAbove = -1;    // >= 0: a query finding more objects than this answers overBudget
    bool offerSibling = false;       // sources offer sibling(), counted in siblingCalls
    int siblingCalls = 0;
    std::map<std::string, core::ResultDetails> details;
    std::string queryError;                                 // non-empty: query throws it
    /// Per factory call, when non-empty: the layer list that call's source
    /// reads (the last entry for every later call), so a refresh can read a
    /// changed list. Empty: every source reads `layers`.
    std::vector<std::vector<core::ResultLayerInfo>> layersPerOpen;

    bool offerWatcher = false;          // sources offer watcher()
    std::string watchFactoryError;      // non-empty: the watch factory throws it
    std::string watchFactoryLost;       // non-empty: the next watch factory call throws ResultsLostPosition once
    bool watchFactoryLostAlways = false; // with watchFactoryLost: every watch factory call throws it
    std::string nextError;              // non-empty: a watch's next() throws it
    std::string lostPosition;           // non-empty: the next next() throws ResultsLostPosition once
    std::string factoryError;           // non-empty: the factory throws it
    std::deque<core::ResultsEvent> events;   // what the watches' next() pops
    std::condition_variable eventsCv;        // waits on `mutex`
    int watchesOpened = 0;
    std::atomic<int> watchesClosed{0};

    Gate queryGate;
    Gate scanGate;
    Gate factoryGate;   // every factory call passes it

    std::mutex mutex;
    std::condition_variable cv;
    int factoryCalls = 0;
    std::vector<std::pair<int, core::Rect<double>>> queries;
    std::vector<int64_t> budgets;
    int queriesReturned = 0;
    std::vector<int> scans;              // layer of each scan started
    std::vector<bool> scanCancelled;     // per scan: progress returned false
    std::vector<std::string> detailsCalls;

    template<typename Pred>
    bool waitFor(Pred pred)
    {
        std::unique_lock<std::mutex> lock(mutex);
        return cv.wait_for(lock, kTimeout, [&] { return pred(); });
    }

    void push(core::ResultsEvent event) { push(std::vector<core::ResultsEvent>{std::move(event)}); }
    /// Queues every event at once, so a watch sees them as one burst.
    void push(std::vector<core::ResultsEvent> burst)
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            for (auto& event : burst)
                events.push_back(std::move(event));
        }
        eventsCv.notify_all();
    }
};

core::ResultsEvent stageEvent(core::ResultsEventKind kind, const std::string& stage, std::vector<std::string> layers,
                              int64_t objectCount = 0)
{
    core::ResultsEvent event;
    event.kind = kind;
    event.stage = stage;
    event.layers = std::move(layers);
    event.objectCount = objectCount;
    return event;
}

class FakeWatch : public core::ResultsWatch
{
public:
    explicit FakeWatch(std::shared_ptr<FakeStore> store) : m_store(std::move(store)) {}
    ~FakeWatch() override
    {
        {
            std::lock_guard<std::mutex> lock(m_store->mutex);
            ++m_store->watchesClosed;
        }
        m_store->cv.notify_all();
    }

    bool next(int timeoutMs, core::ResultsEvent& out) override
    {
        std::unique_lock<std::mutex> lock(m_store->mutex);
        m_store->eventsCv.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                                   [&] {
                                       return !m_store->events.empty() || !m_store->nextError.empty()
                                           || !m_store->lostPosition.empty();
                                   });
        if (!m_store->nextError.empty())
            throw core::ResultsError(m_store->nextError);
        if (!m_store->lostPosition.empty()) {
            const std::string message = std::move(m_store->lostPosition);
            m_store->lostPosition.clear();
            throw core::ResultsLostPosition(message);
        }
        if (m_store->events.empty())
            return false;
        out = std::move(m_store->events.front());
        m_store->events.pop_front();
        return true;
    }

private:
    std::shared_ptr<FakeStore> m_store;
};

bool intersects(const core::Rect<double>& a, const core::Rect<double>& b)
{
    return a.x < b.x + b.width && b.x < a.x + a.width && a.y < b.y + b.height && b.y < a.y + a.height;
}

class FakeResultsSource : public core::ResultsSource
{
public:
    explicit FakeResultsSource(std::shared_ptr<FakeStore> store,
                               std::optional<std::vector<core::ResultLayerInfo>> layers = std::nullopt)
        : m_store(std::move(store)), m_layers(std::move(layers))
    {
    }

    core::ResultsProvenance provenance() const override { return {}; }
    std::vector<core::ResultLayerInfo> layers() const override
    {
        std::lock_guard<std::mutex> lock(m_store->mutex);
        return m_layers ? *m_layers : m_store->layers;
    }

    core::ResultQueryAnswer query(int layer, const core::Rect<double>& rect, int64_t budget) override
    {
        {
            std::lock_guard<std::mutex> lock(m_store->mutex);
            m_store->queries.emplace_back(layer, rect);
            m_store->budgets.push_back(budget);
        }
        m_store->cv.notify_all();
        m_store->queryGate.pass();
        core::ResultQueryAnswer answer;
        std::string error;
        {
            std::lock_guard<std::mutex> lock(m_store->mutex);
            error = m_store->queryError;
            const auto l = static_cast<std::size_t>(layer);
            if (error.empty()) {
                if (l < m_store->overBudget.size() && m_store->overBudget[l]) {
                    answer.overBudget = true;
                    answer.inView = m_store->layers[l].objectCount;
                } else if (l < m_store->objects.size()) {
                    for (const auto& object : m_store->objects[l])
                        if (intersects(object.bounds, rect))
                            answer.objects.push_back(object);
                    answer.inView = static_cast<int64_t>(answer.objects.size());
                    if (m_store->overBudgetAbove >= 0 && answer.inView > m_store->overBudgetAbove) {
                        answer.overBudget = true;
                        answer.objects.clear();
                    }
                }
            }
            ++m_store->queriesReturned;
        }
        m_store->cv.notify_all();
        if (!error.empty())
            throw core::ResultsError(error);
        return answer;
    }

    std::optional<core::ResultDetails> details(const std::string& objectId) override
    {
        std::lock_guard<std::mutex> lock(m_store->mutex);
        m_store->detailsCalls.push_back(objectId);
        m_store->cv.notify_all();
        const auto it = m_store->details.find(objectId);
        if (it == m_store->details.end())
            return std::nullopt;
        return it->second;
    }

    void scan(int layer, const std::function<void(const core::Rect<double>&, const std::vector<int>&)>& visit,
              const std::function<bool(double)>& progress) override
    {
        std::size_t index = 0;
        std::vector<core::ResultObject> objects;
        {
            std::lock_guard<std::mutex> lock(m_store->mutex);
            index = m_store->scans.size();
            m_store->scans.push_back(layer);
            m_store->scanCancelled.push_back(false);
            if (static_cast<std::size_t>(layer) < m_store->objects.size())
                objects = m_store->objects[static_cast<std::size_t>(layer)];
        }
        m_store->cv.notify_all();
        bool keepGoing = progress(0.0);
        m_store->scanGate.pass();
        if (keepGoing) {
            for (const auto& object : objects)
                visit(object.bounds, object.classes);
            keepGoing = progress(1.0);
        }
        {
            std::lock_guard<std::mutex> lock(m_store->mutex);
            m_store->scanCancelled[index] = !keepGoing;
        }
        m_store->cv.notify_all();
    }

    std::function<std::unique_ptr<core::ResultsSource>()> sibling() const override
    {
        if (!m_store->offerSibling)
            return {};
        return [store = m_store, layers = m_layers]() -> std::unique_ptr<core::ResultsSource> {
            {
                std::lock_guard<std::mutex> lock(store->mutex);
                ++store->siblingCalls;
            }
            store->cv.notify_all();
            return std::make_unique<FakeResultsSource>(store, layers);
        };
    }

    core::WatchFactory watcher() const override
    {
        if (!m_store->offerWatcher)
            return {};
        return [store = m_store]() -> std::unique_ptr<core::ResultsWatch> {
            {
                std::lock_guard<std::mutex> lock(store->mutex);
                if (!store->watchFactoryError.empty())
                    throw core::ResultsError(store->watchFactoryError);
                if (!store->watchFactoryLost.empty()) {
                    const std::string message = store->watchFactoryLost;
                    if (!store->watchFactoryLostAlways)
                        store->watchFactoryLost.clear();
                    throw core::ResultsLostPosition(message);
                }
                ++store->watchesOpened;
            }
            store->cv.notify_all();
            return std::make_unique<FakeWatch>(store);
        };
    }

private:
    std::shared_ptr<FakeStore> m_store;
    std::optional<std::vector<core::ResultLayerInfo>> m_layers;   // empty: the store's
};

Service::SourceFactory factoryFor(const std::shared_ptr<FakeStore>& store)
{
    return [store]() -> std::unique_ptr<core::ResultsSource> {
        store->factoryGate.pass();
        std::optional<std::vector<core::ResultLayerInfo>> layers;
        {
            std::lock_guard<std::mutex> lock(store->mutex);
            ++store->factoryCalls;
            if (!store->factoryError.empty())
                throw core::ResultsError(store->factoryError);
            if (!store->layersPerOpen.empty()) {
                const auto i = std::min(static_cast<std::size_t>(store->factoryCalls - 1),
                                        store->layersPerOpen.size() - 1);
                layers = store->layersPerOpen[i];
            }
        }
        store->cv.notify_all();
        return std::make_unique<FakeResultsSource>(store, std::move(layers));
    };
}

/// The "UI thread": the poster appends; the test drains on its own thread.
class UiQueue
{
public:
    Service::Poster poster()
    {
        return [this](std::function<void()> task) {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_tasks.push_back(std::move(task));
                ++m_posted;
            }
            m_cv.notify_all();
        };
    }

    int posted()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_posted;
    }

    bool waitPosted(int count)
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        return m_cv.wait_for(lock, kTimeout, [&] { return m_posted >= count; });
    }

    /// Runs every queued task; returns how many ran.
    int drain()
    {
        std::vector<std::function<void()>> tasks;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            tasks.swap(m_tasks);
        }
        for (auto& task : tasks)
            task();
        return static_cast<int>(tasks.size());
    }

    /// Runs tasks as they arrive until `pred` holds; false on timeout.
    template<typename Pred>
    bool drainUntil(Pred pred)
    {
        const auto deadline = std::chrono::steady_clock::now() + kTimeout;
        for (;;) {
            drain();
            if (pred())
                return true;
            std::unique_lock<std::mutex> lock(m_mutex);
            if (!m_cv.wait_until(lock, deadline, [&] { return !m_tasks.empty(); }))
                return false;
        }
    }

private:
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::vector<std::function<void()>> m_tasks;
    int m_posted = 0;
};

core::ResultObject square(const std::string& id, int layer, double x, double y, double size,
                          std::vector<int> classes = {})
{
    core::ResultObject object;
    object.id = id;
    object.layer = layer;
    object.classes = std::move(classes);
    core::ResultRing ring;
    ring.points = {{x, y}, {x + size, y}, {x + size, y + size}, {x, y + size}, {x, y}};
    object.rings.push_back(ring);
    object.bounds = {x, y, size, size};
    return object;
}

core::ResultLayerInfo layerInfo(const std::string& name, int64_t count, std::vector<std::string> classes = {})
{
    core::ResultLayerInfo info;
    info.name = name;
    info.objectCount = count;
    for (const auto& c : classes)
        info.classes.push_back({c, 1});
    return info;
}

const core::Rect<double> kScene{0.0, 0.0, 100000.0, 50000.0};

bool sameRect(const core::Rect<double>& a, const core::Rect<double>& b)
{
    return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
}

} // namespace

TEST_CASE("OutlinesUnderBudget", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("cells", 2)};
    store->objects = {{square("a", 0, 10, 10, 20), square("b", 0, 50, 50, 20)}};
    UiQueue ui;
    Service service(ui.poster());
    int changed = 0;
    service.setOnChanged([&] { ++changed; });

    service.attach(factoryFor(store), kScene);
    REQUIRE(service.attached());
    REQUIRE(service.layers().size() == 1);
    CHECK(service.layerView(0).layerName == "cells");
    CHECK(service.layerView(0).visible);

    service.requestView({0, 0, 100, 100});
    REQUIRE(ui.drainUntil([&] { return service.layerState(0).mode == Mode::Outlines; }));
    CHECK(service.layerState(0).objects.size() == 2);
    CHECK(service.layerState(0).inView == 2);
    CHECK(changed >= 1);
    std::lock_guard<std::mutex> lock(store->mutex);
    REQUIRE(store->queries.size() == 1);
    CHECK(store->queries[0].first == 0);
    CHECK(sameRect(store->queries[0].second, {-50, -50, 200, 200}));
    CHECK(store->budgets[0] == core::kResultsDrawBudget);
    CHECK(store->factoryCalls == 1);   // no layer over budget: no scan source
    CHECK(store->scans.empty());
}

TEST_CASE("OverviewWhenOverBudgetAfterScan", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("small", 30000, {"x"}), layerInfo("large", 50000, {"y"})};
    store->objects = {{square("s", 0, 10, 10, 5, {0})}, {square("l", 1, 20, 20, 5, {0})}};
    store->overBudget = {true, true};
    store->scanGate.close();
    UiQueue ui;
    Service service(ui.poster());

    service.attach(factoryFor(store), kScene);
    service.requestView({0, 0, 100, 100});
    REQUIRE(ui.drainUntil([&] {
        return service.layerState(0).mode != Mode::Hidden && service.layerState(1).mode != Mode::Hidden;
    }));
    CHECK(service.layerState(0).mode == Mode::BuildingOverview);
    CHECK(service.layerState(1).mode == Mode::BuildingOverview);
    CHECK(service.layerState(1).inView == 50000);
    CHECK(service.layerState(0).objects.empty());
    CHECK(service.layerState(0).grid == nullptr);

    store->scanGate.open();
    REQUIRE(ui.drainUntil([&] {
        return service.layerState(0).mode == Mode::Overview && service.layerState(1).mode == Mode::Overview;
    }));
    REQUIRE(service.layerState(0).grid != nullptr);
    REQUIRE(service.layerState(1).grid != nullptr);
    CHECK(service.layerState(0).scanFraction == 1.0);
    std::lock_guard<std::mutex> lock(store->mutex);
    CHECK(store->factoryCalls == 2);              // the scan thread opened its own source
    REQUIRE(store->scans == std::vector<int>{1, 0});  // largest first
}

TEST_CASE("LatestViewWins", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("cells", 1)};
    store->objects = {{square("a", 0, 10, 10, 20)}};
    store->queryGate.close();
    UiQueue ui;
    Service service(ui.poster());
    service.attach(factoryFor(store), kScene);

    service.requestView({0, 0, 100, 100});
    REQUIRE(store->queryGate.waitEntered(1));
    service.requestView({1000, 1000, 100, 100});
    service.requestView({5000, 5000, 100, 100});
    store->queryGate.open();

    REQUIRE(ui.waitPosted(2));
    ui.drain();
    std::lock_guard<std::mutex> lock(store->mutex);
    REQUIRE(store->queries.size() == 2);
    CHECK(sameRect(store->queries[0].second, {-50, -50, 200, 200}));
    CHECK(sameRect(store->queries[1].second, {4950, 4950, 200, 200}));
}

TEST_CASE("SmallPanReusesGrownRect", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("cells", 1)};
    store->objects = {{square("a", 0, 10, 10, 20)}};
    UiQueue ui;
    Service service(ui.poster());
    service.attach(factoryFor(store), kScene);

    service.requestView({0, 0, 100, 100});
    REQUIRE(ui.drainUntil([&] { return service.layerState(0).mode == Mode::Outlines; }));
    service.requestView({40, -40, 100, 100});     // inside (-50,-50)-(150,150)
    service.requestView({300, 300, 100, 100});    // outside
    REQUIRE(store->waitFor([&] { return store->queries.size() >= 2; }));
    REQUIRE(ui.waitPosted(2));
    ui.drain();
    std::lock_guard<std::mutex> lock(store->mutex);
    REQUIRE(store->queries.size() == 2);
    CHECK(sameRect(store->queries[1].second, {250, 250, 200, 200}));
}

TEST_CASE("HiddenClassHidesObjectOnlyWhenAllItsClassesHidden", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("cells", 3, {"A", "B"})};
    UiQueue ui;
    Service service(ui.poster());
    service.attach(factoryFor(store), kScene);

    const auto onlyA = square("1", 0, 0, 0, 1, {0});
    const auto both = square("2", 0, 0, 0, 1, {0, 1});
    const auto none = square("3", 0, 0, 0, 1);

    CHECK(service.objectVisible(onlyA));
    CHECK(service.objectVisible(both));
    CHECK(service.objectVisible(none));

    auto view = service.layerView(0);
    view.hiddenClasses = {"A"};
    service.setLayerView(0, view);
    CHECK_FALSE(service.objectVisible(onlyA));
    CHECK(service.objectVisible(both));
    CHECK(service.objectVisible(none));

    view.hiddenClasses = {"A", "B"};
    service.setLayerView(0, view);
    CHECK_FALSE(service.objectVisible(both));
    CHECK(service.objectVisible(none));

    view.hiddenClasses = {Service::kUnclassifiedName};
    service.setLayerView(0, view);
    CHECK(service.objectVisible(onlyA));
    CHECK_FALSE(service.objectVisible(none));
}

TEST_CASE("SelectTopLayerFirst", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("tissue", 1), layerInfo("cells", 2)};
    store->objects = {{square("tissue-1", 0, 0, 0, 100)},
                      {square("cell-1", 1, 40, 40, 20), square("cell-2", 1, 45, 45, 10)}};
    UiQueue ui;
    Service service(ui.poster());
    service.attach(factoryFor(store), kScene);
    service.requestView({0, 0, 100, 100});
    REQUIRE(ui.drainUntil([&] {
        return service.layerState(0).mode == Mode::Outlines && service.layerState(1).mode == Mode::Outlines;
    }));

    CHECK(service.selectAt({50, 50}) == std::optional<std::string>("cell-2"));   // top layer, last object
    CHECK(service.selectedId() == std::optional<std::string>("cell-2"));
    CHECK(service.selectAt({42, 42}) == std::optional<std::string>("cell-1"));
    CHECK(service.selectAt({10, 10}) == std::optional<std::string>("tissue-1"));

    auto view = service.layerView(1);
    view.visible = false;
    service.setLayerView(1, view);
    CHECK(service.layerState(1).mode == Mode::Hidden);
    CHECK(service.selectAt({50, 50}) == std::optional<std::string>("tissue-1"));

    CHECK_FALSE(service.selectAt({500, 500}).has_value());
    CHECK_FALSE(service.selectedId().has_value());
}

TEST_CASE("DetailsArrivePosted", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("cells", 1)};
    store->objects = {{square("a", 0, 10, 10, 20)}};
    core::ResultDetails details;
    details.layer = "cells";
    details.stage = "segment";
    details.measurements = {{"area", 400.0, "px2", ""}};
    store->details["a"] = details;
    UiQueue ui;
    Service service(ui.poster());
    service.attach(factoryFor(store), kScene);
    service.requestView({0, 0, 100, 100});
    REQUIRE(ui.drainUntil([&] { return service.layerState(0).mode == Mode::Outlines; }));

    REQUIRE(service.selectAt({15, 15}) == std::optional<std::string>("a"));
    CHECK_FALSE(service.selectedDetails().has_value());   // nothing drained yet
    REQUIRE(ui.drainUntil([&] { return service.selectedDetails().has_value(); }));
    CHECK(service.selectedDetails()->stage == "segment");
    REQUIRE(service.selectedDetails()->measurements.size() == 1);
    CHECK(service.selectedDetails()->measurements[0].value == 400.0);
    std::lock_guard<std::mutex> lock(store->mutex);
    CHECK(store->detailsCalls == std::vector<std::string>{"a"});
}

TEST_CASE("DetachDropsInFlightResults", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("cells", 1)};
    store->objects = {{square("old", 0, 10, 10, 20)}};
    store->queryGate.close();
    UiQueue ui;
    Service service(ui.poster());
    int changed = 0;
    service.setOnChanged([&] { ++changed; });
    service.attach(factoryFor(store), kScene);
    service.requestView({0, 0, 100, 100});
    REQUIRE(store->queryGate.waitEntered(1));

    service.detach();
    CHECK_FALSE(service.attached());
    CHECK(service.layers().empty());
    {
        std::lock_guard<std::mutex> lock(store->mutex);
        store->objects = {{square("new", 0, 10, 10, 20)}};
    }
    store->queryGate.open();

    // Queries run one at a time: once the new attachment's answer is posted,
    // the detached query has finished and had its chance to post.
    service.attach(factoryFor(store), kScene);
    service.requestView({0, 0, 100, 100});
    REQUIRE(ui.waitPosted(1));
    REQUIRE(store->waitFor([&] { return store->queriesReturned == 2; }));
    REQUIRE(ui.drainUntil([&] { return service.layerState(0).mode == Mode::Outlines; }));
    CHECK(ui.posted() == 1);
    CHECK(changed == 1);
    REQUIRE(service.layerState(0).objects.size() == 1);
    CHECK(service.layerState(0).objects[0].id == "new");
}

TEST_CASE("ReloadRestartsScan", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("cells", 30000)};
    store->objects = {{square("a", 0, 10, 10, 5)}};
    store->overBudget = {true};
    store->scanGate.close();
    UiQueue ui;
    Service service(ui.poster());
    service.attach(factoryFor(store), kScene);
    service.requestView({0, 0, 100, 100});
    REQUIRE(store->scanGate.waitEntered(1));
    // reload() discards a query job not yet taken; let the first one finish.
    REQUIRE(store->waitFor([&] { return store->queriesReturned >= 1; }));

    service.reload();
    CHECK(service.attached());
    store->scanGate.open();
    REQUIRE(ui.drainUntil([&] { return service.layerState(0).mode == Mode::Overview; }));
    CHECK(service.layerState(0).grid != nullptr);
    std::lock_guard<std::mutex> lock(store->mutex);
    REQUIRE(store->scans.size() == 2);
    CHECK(store->scanCancelled[0]);
    CHECK_FALSE(store->scanCancelled[1]);
    CHECK(store->factoryCalls == 4);   // attach, scan, reload, rescan
    CHECK(store->queries.size() == 4); // grown then view, and reload re-queried the last view
}

TEST_CASE("SourceErrorDetachesAndReports", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("cells", 1)};
    store->queryError = "gone";
    store->queryGate.close();
    UiQueue ui;
    Service service(ui.poster());
    std::vector<std::string> errors;
    service.setOnError([&](const std::string& message) { errors.push_back(message); });
    service.attach(factoryFor(store), kScene);

    service.requestView({0, 0, 100, 100});
    REQUIRE(store->queryGate.waitEntered(1));
    service.requestView({1000, 1000, 100, 100});
    store->queryGate.open();
    REQUIRE(ui.waitPosted(2));   // both queries failed and posted
    ui.drain();

    CHECK(errors == std::vector<std::string>{"gone"});
    CHECK_FALSE(service.attached());
    CHECK(service.layers().empty());
}

TEST_CASE("HidingClassClearsSelection", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("cells", 2, {"A", "B"})};
    store->objects = {{square("ab", 0, 10, 10, 20, {0, 1}), square("plain", 0, 60, 60, 20)}};
    UiQueue ui;
    Service service(ui.poster());
    service.attach(factoryFor(store), kScene);
    service.requestView({0, 0, 100, 100});
    REQUIRE(ui.drainUntil([&] { return service.layerState(0).mode == Mode::Outlines; }));

    REQUIRE(service.selectAt({15, 15}) == std::optional<std::string>("ab"));
    auto view = service.layerView(0);
    view.hiddenClasses = {"A"};
    service.setLayerView(0, view);
    CHECK(service.selectedId() == std::optional<std::string>("ab"));
    view.hiddenClasses = {"A", "B"};
    service.setLayerView(0, view);
    CHECK_FALSE(service.selectedId().has_value());
    CHECK_FALSE(service.selectAt({15, 15}).has_value());   // hidden objects are not hit

    REQUIRE(service.selectAt({65, 65}) == std::optional<std::string>("plain"));
    view.hiddenClasses = {};
    view.visible = false;
    service.setLayerView(0, view);
    CHECK_FALSE(service.selectedId().has_value());

    view.visible = true;
    service.setLayerView(0, view);
    REQUIRE(ui.drainUntil([&] { return service.layerState(0).mode == Mode::Outlines; }));
    REQUIRE(service.selectAt({65, 65}) == std::optional<std::string>("plain"));
    service.detach();
    CHECK_FALSE(service.selectedId().has_value());
}

TEST_CASE("DestructorJoinsWorkers", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("cells", 30000), layerInfo("tissue", 1)};
    store->objects = {{square("a", 0, 10, 10, 5)}, {square("t", 1, 0, 0, 50)}};
    store->overBudget = {true, false};
    store->queryGate.close();
    store->scanGate.close();
    UiQueue ui;
    int changed = 0;
    auto service = std::make_unique<Service>(ui.poster());
    service->setOnChanged([&] { ++changed; });
    service->attach(factoryFor(store), kScene);
    service->requestView({0, 0, 100, 100});
    REQUIRE(store->queryGate.waitEntered(1));
    REQUIRE(store->scanGate.waitEntered(1));

    std::thread releaser([&] {
        store->queryGate.open();
        store->scanGate.open();
    });
    service.reset();   // joins both workers, whatever the releaser's timing
    releaser.join();

    ui.drain();
    CHECK(changed == 0);
    std::lock_guard<std::mutex> lock(store->mutex);
    CHECK(store->queriesReturned >= 1);
}

TEST_CASE("ClassAndLayerColours", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("cells", 2, {"Tumour", "Stroma"}), layerInfo("tissue", 1)};
    UiQueue ui;
    Service service(ui.poster());
    service.attach(factoryFor(store), kScene);

    const core::Color red{255, 0, 0, 255};
    service.setClassColourOverrides({{"tumour", red}});
    const auto colours = service.classColours(0);
    REQUIRE(colours.size() == 2);
    const auto expected0 = core::resultClassColour("Tumour", 0, {{"tumour", red}});
    const auto expected1 = core::resultClassColour("Stroma", 1, {{"tumour", red}});
    CHECK((colours[0].r == expected0.r && colours[0].g == expected0.g && colours[0].b == expected0.b));
    CHECK((colours[1].r == expected1.r && colours[1].g == expected1.g && colours[1].b == expected1.b));

    const auto layer1 = core::resultLayerColour(1);
    CHECK((service.layerColour(1).r == layer1.r && service.layerColour(1).b == layer1.b));
    auto view = service.layerView(1);
    view.colour = core::Color{1, 2, 3, 255};
    service.setLayerView(1, view);
    CHECK((service.layerColour(1).r == 1 && service.layerColour(1).g == 2 && service.layerColour(1).b == 3));
}

TEST_CASE("ZoomInRequeriesOverBudgetLayer", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("cells", 30000)};
    store->objects = {{square("a", 0, 420, 420, 20)}};
    store->overBudget = {true};
    store->scanGate.close();   // the overview never finishes: outlines must still take over
    UiQueue ui;
    Service service(ui.poster());
    service.attach(factoryFor(store), kScene);

    service.requestView({0, 0, 1000, 1000});
    REQUIRE(ui.drainUntil([&] { return service.layerState(0).mode == Mode::BuildingOverview; }));
    std::size_t before = 0;
    {
        std::lock_guard<std::mutex> lock(store->mutex);
        store->overBudget = {false};
        before = store->queries.size();
    }

    // Zoomed in, and inside the grown rectangle (-500,-500)-(1500,1500). The
    // layer was over budget, so the view is asked first; it is within budget,
    // so the grown rectangle is asked too, and its answer is kept.
    service.requestView({400, 400, 100, 100});
    REQUIRE(ui.drainUntil([&] { return service.layerState(0).mode == Mode::Outlines; }));
    CHECK(service.layerState(0).objects.size() == 1);
    CHECK(service.layerState(0).inView == 1);
    {
        std::lock_guard<std::mutex> lock(store->mutex);
        REQUIRE(store->queries.size() == before + 2);
        CHECK(sameRect(store->queries[before].second, {400, 400, 100, 100}));
        CHECK(sameRect(store->queries.back().second, {350, 350, 200, 200}));
    }
    store->scanGate.open();
}

TEST_CASE("OverBudgetLayerRequeriesOnPanInsideGrownRect", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("cells", 30000)};
    store->objects = {{square("a", 0, 10, 10, 5)}};
    store->overBudget = {true};
    store->scanGate.close();
    UiQueue ui;
    Service service(ui.poster());
    service.attach(factoryFor(store), kScene);

    service.requestView({0, 0, 100, 100});
    REQUIRE(ui.drainUntil([&] { return service.layerState(0).mode == Mode::BuildingOverview; }));
    REQUIRE(store->waitFor([&] { return store->queriesReturned == 2; }));   // grown, then the view
    service.requestView({0, 0, 100, 100});     // the same view: reused
    service.requestView({10, 10, 100, 100});   // a pan inside the grown rectangle: queried
    // Over budget last time: the view is asked first, and is over budget, so
    // the grown rectangle is not asked.
    REQUIRE(store->waitFor([&] { return store->queriesReturned == 3; }));
    ui.drain();
    {
        std::lock_guard<std::mutex> lock(store->mutex);
        REQUIRE(store->queries.size() == 3);
        CHECK(sameRect(store->queries[2].second, {10, 10, 100, 100}));
    }
    store->scanGate.open();
}

TEST_CASE("UnderBudgetZoomInsideGrownRectRequeries", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("cells", 1)};
    store->objects = {{square("a", 0, 10, 10, 20)}};
    UiQueue ui;
    Service service(ui.poster());
    service.attach(factoryFor(store), kScene);

    service.requestView({0, 0, 100, 100});
    REQUIRE(ui.drainUntil([&] { return service.layerState(0).mode == Mode::Outlines; }));
    service.requestView({5, 5, 90, 90});     // within the zoom factor: reused
    service.requestView({20, 20, 40, 40});   // zoomed in past it: queried
    REQUIRE(store->waitFor([&] { return store->queriesReturned == 2; }));
    ui.drain();
    std::lock_guard<std::mutex> lock(store->mutex);
    REQUIRE(store->queries.size() == 2);
    CHECK(sameRect(store->queries[1].second, {0, 0, 80, 80}));
}

TEST_CASE("InViewCountsVisibleRectNotGrown", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("cells", 3)};
    // One object in the view, two in the grown margin only.
    store->objects = {{square("in", 0, 10, 10, 20), square("left", 0, -40, 10, 20), square("below", 0, 10, 120, 20)}};
    UiQueue ui;
    Service service(ui.poster());
    int changed = 0;
    service.setOnChanged([&] { ++changed; });
    service.attach(factoryFor(store), kScene);

    service.requestView({0, 0, 100, 100});
    REQUIRE(ui.drainUntil([&] { return service.layerState(0).mode == Mode::Outlines; }));
    CHECK(service.layerState(0).objects.size() == 3);   // fetched for the grown rectangle
    CHECK(service.layerState(0).inView == 1);

    // A pan inside the grown rectangle reuses the objects and recounts.
    const int changedBefore = changed;
    service.requestView({-30, 0, 100, 100});
    CHECK(service.layerState(0).inView == 2);
    CHECK(changed == changedBefore + 1);
    std::lock_guard<std::mutex> lock(store->mutex);
    CHECK(store->queries.size() == 1);
}

TEST_CASE("GrownOverBudgetButViewWithinFallsBackToView", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("cells", 3)};
    store->objects = {{square("in", 0, 10, 10, 20), square("left", 0, -40, 10, 20), square("below", 0, 10, 120, 20)}};
    store->overBudgetAbove = 2;   // the grown rectangle holds 3, the view 1
    UiQueue ui;
    Service service(ui.poster());
    service.attach(factoryFor(store), kScene);

    service.requestView({0, 0, 100, 100});
    REQUIRE(ui.drainUntil([&] { return service.layerState(0).mode == Mode::Outlines; }));
    REQUIRE(service.layerState(0).objects.size() == 1);
    CHECK(service.layerState(0).objects[0].id == "in");
    CHECK(service.layerState(0).inView == 1);
    {
        std::lock_guard<std::mutex> lock(store->mutex);
        REQUIRE(store->queries.size() == 2);
        CHECK(sameRect(store->queries[0].second, {-50, -50, 200, 200}));
        CHECK(sameRect(store->queries[1].second, {0, 0, 100, 100}));
    }

    // The objects cover the view only: a pan inside the grown rectangle but
    // outside the view is queried again.
    service.requestView({-30, 0, 100, 100});
    REQUIRE(store->waitFor([&] { return store->queriesReturned == 4; }));
    REQUIRE(ui.drainUntil([&] { return service.layerState(0).objects.size() == 2; }));
    CHECK(service.layerState(0).inView == 2);

    // Over budget in the view too: the mode and the count are the view's.
    {
        std::lock_guard<std::mutex> lock(store->mutex);
        store->overBudgetAbove = 0;
    }
    service.requestView({0, 0, 100, 100});
    REQUIRE(ui.drainUntil([&] { return service.layerState(0).mode == Mode::BuildingOverview; }));
    CHECK(service.layerState(0).inView == 1);
    CHECK(service.layerState(0).objects.empty());
    CHECK_FALSE(service.layerState(0).scanQueued);   // 3 objects at open: no overview scan
}

TEST_CASE("OverBudgetLayerCountsViewFirst", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("cells", 3)};
    // One object in the view (0,0)-(100,100), two in the grown margin only.
    store->objects = {{square("in", 0, 10, 10, 20), square("left", 0, -40, 10, 20), square("below", 0, 10, 120, 20)}};
    store->overBudget = {true};
    UiQueue ui;
    Service service(ui.poster());
    service.attach(factoryFor(store), kScene);

    // No answer yet: the grown rectangle first, then the view.
    service.requestView({0, 0, 100, 100});
    REQUIRE(ui.drainUntil([&] { return service.layerState(0).mode == Mode::BuildingOverview; }));
    {
        std::lock_guard<std::mutex> lock(store->mutex);
        REQUIRE(store->queries.size() == 2);
        CHECK(sameRect(store->queries[0].second, {-50, -50, 200, 200}));
        CHECK(sameRect(store->queries[1].second, {0, 0, 100, 100}));
    }

    // Over budget last time, and the view is over budget again: one query, the
    // view's, and no count of the grown rectangle.
    service.requestView({10, 10, 100, 100});
    REQUIRE(store->waitFor([&] { return store->queriesReturned == 3; }));
    REQUIRE(ui.waitPosted(2));
    ui.drain();
    {
        std::lock_guard<std::mutex> lock(store->mutex);
        REQUIRE(store->queries.size() == 3);
        CHECK(sameRect(store->queries[2].second, {10, 10, 100, 100}));
    }
    CHECK(service.layerState(0).mode == Mode::BuildingOverview);

    // The view is within budget now but the grown rectangle is not: the view
    // first, then the grown rectangle, and the view's answer is kept.
    {
        std::lock_guard<std::mutex> lock(store->mutex);
        store->overBudget = {false};
        store->overBudgetAbove = 2;
    }
    service.requestView({-30, 0, 100, 100});
    REQUIRE(ui.drainUntil([&] { return service.layerState(0).mode == Mode::Outlines; }));
    CHECK(service.layerState(0).objects.size() == 2);
    CHECK(service.layerState(0).inView == 2);
    std::lock_guard<std::mutex> lock(store->mutex);
    REQUIRE(store->queries.size() == 5);
    CHECK(sameRect(store->queries[3].second, {-30, 0, 100, 100}));
    CHECK(sameRect(store->queries[4].second, {-80, -50, 200, 200}));
}

TEST_CASE("PanDuringInFlightQueryRequeries", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("cells", 3)};
    store->objects = {{square("in", 0, 10, 10, 20), square("left", 0, -40, 10, 20), square("below", 0, 10, 120, 20)}};
    store->overBudgetAbove = 2;   // the grown rectangle holds 3: its answers cover the view only
    store->queryGate.close();
    UiQueue ui;
    Service service(ui.poster());
    service.attach(factoryFor(store), kScene);

    service.requestView({0, 0, 100, 100});
    REQUIRE(store->queryGate.waitEntered(1));
    // Inside the grown rectangle and no answer yet, so nothing is queried now.
    service.requestView({-30, 0, 100, 100});
    store->queryGate.open();

    // The answer for (0,0,100,100) covers that view only; the latest view sees
    // "left" too, so it is queried as soon as that answer is applied.
    REQUIRE(ui.drainUntil([&] { return service.layerState(0).objects.size() == 2; }));
    CHECK(service.layerState(0).inView == 2);
    std::lock_guard<std::mutex> lock(store->mutex);
    REQUIRE(store->queries.size() == 4);
    CHECK(sameRect(store->queries[2].second, {-80, -50, 200, 200}));
    CHECK(sameRect(store->queries[3].second, {-30, 0, 100, 100}));
}

TEST_CASE("PanDuringInFlightQueryRecountsInView", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("cells", 3)};
    store->objects = {{square("in", 0, 10, 10, 20), square("left", 0, -40, 10, 20), square("below", 0, 10, 120, 20)}};
    store->queryGate.close();
    UiQueue ui;
    Service service(ui.poster());
    service.attach(factoryFor(store), kScene);

    service.requestView({0, 0, 100, 100});
    REQUIRE(store->queryGate.waitEntered(1));
    service.requestView({-30, 0, 100, 100});   // inside the grown rectangle
    store->queryGate.open();

    // The grown answer serves the latest view: counted over it, not re-queried.
    REQUIRE(ui.drainUntil([&] { return service.layerState(0).mode == Mode::Outlines; }));
    CHECK(service.layerState(0).objects.size() == 3);
    CHECK(service.layerState(0).inView == 2);
    std::lock_guard<std::mutex> lock(store->mutex);
    CHECK(store->queries.size() == 1);
}

TEST_CASE("ScanQueuedOnlyForLayersOverBudgetAtOpen", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("large", 30000), layerInfo("small", 10)};
    store->objects = {{square("l", 0, 10, 10, 5)}, {square("s", 1, 10, 10, 5)}};
    store->scanGate.close();
    UiQueue ui;
    Service service(ui.poster());
    service.attach(factoryFor(store), kScene);
    CHECK(service.layerState(0).scanQueued);
    CHECK_FALSE(service.layerState(1).scanQueued);
    store->scanGate.open();
}

TEST_CASE("ScanUsesTheSourceSibling", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("cells", 30000)};
    store->objects = {{square("a", 0, 10, 10, 5)}};
    store->overBudget = {true};
    store->offerSibling = true;
    UiQueue ui;
    Service service(ui.poster());
    service.attach(factoryFor(store), kScene);
    service.requestView({0, 0, 100, 100});
    REQUIRE(ui.drainUntil([&] { return service.layerState(0).mode == Mode::Overview; }));

    service.reload();
    REQUIRE(ui.drainUntil([&] { return service.layerState(0).mode == Mode::Overview; }));
    std::lock_guard<std::mutex> lock(store->mutex);
    CHECK(store->factoryCalls == 2);   // attach and reload only
    CHECK(store->siblingCalls == 2);   // one scan source each
    CHECK(store->scans.size() == 2);
}

TEST_CASE("ReuseFirstReturnsTheOpenedSourceOnce", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    auto opened = std::make_unique<FakeResultsSource>(store);
    const core::ResultsSource* openedAddress = opened.get();
    auto factory = Service::reuseFirst(std::move(opened), factoryFor(store));

    auto first = factory();
    CHECK(first.get() == openedAddress);
    {
        std::lock_guard<std::mutex> lock(store->mutex);
        CHECK(store->factoryCalls == 0);
    }
    auto second = factory();
    REQUIRE(second != nullptr);
    CHECK(second.get() != openedAddress);
    std::lock_guard<std::mutex> lock(store->mutex);
    CHECK(store->factoryCalls == 1);
}

TEST_CASE("AttachThroughReuseFirstOpensOnce", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("cells", 1)};
    store->objects = {{square("a", 0, 10, 10, 20)}};
    UiQueue ui;
    Service service(ui.poster());
    service.attach(Service::reuseFirst(std::make_unique<FakeResultsSource>(store), factoryFor(store)), kScene);
    service.requestView({0, 0, 100, 100});
    REQUIRE(ui.drainUntil([&] { return service.layerState(0).mode == Mode::Outlines; }));
    {
        std::lock_guard<std::mutex> lock(store->mutex);
        CHECK(store->factoryCalls == 0);
    }
    service.reload();   // a reload reads the store afresh
    std::lock_guard<std::mutex> lock(store->mutex);
    CHECK(store->factoryCalls == 1);
}

// ---------------------------------------------------------------- live updates

namespace
{

using Kind = core::ResultsEventKind;
using Live = Service::LiveState;

/// Two layers: "tissue" (0) holds one small square away from the cells, so a
/// click on a cell never falls through onto it; "cells" (1) holds two cells.
std::shared_ptr<FakeStore> twoLayerStore()
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("tissue", 1), layerInfo("cells", 2)};
    store->objects = {{square("t", 0, 120, 120, 10)},
                      {square("c1", 1, 10, 10, 20), square("c2", 1, 60, 60, 20)}};
    store->offerWatcher = true;
    return store;
}

bool queriedLayerSince(FakeStore& store, std::size_t from, int layer)
{
    std::lock_guard<std::mutex> lock(store.mutex);
    for (std::size_t i = from; i < store.queries.size(); ++i)
        if (store.queries[i].first == layer)
            return true;
    return false;
}

std::size_t queryCount(FakeStore& store)
{
    std::lock_guard<std::mutex> lock(store.mutex);
    return store.queries.size();
}

} // namespace

TEST_CASE("NoWatcherReadsOff", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("cells", 1)};
    UiQueue ui;
    Service service(ui.poster());
    service.attach(factoryFor(store), kScene);
    ui.drain();
    CHECK(service.liveState() == Live::Off);
    CHECK(service.liveUnavailableReason().empty());
}

TEST_CASE("WatcherReadsWatching", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("cells", 1)};
    store->offerWatcher = true;
    UiQueue ui;
    Service service(ui.poster());
    service.attach(factoryFor(store), kScene);
    REQUIRE(store->waitFor([&] { return store->watchesOpened == 1; }));
    ui.drain();
    CHECK(service.liveState() == Live::Watching);
    CHECK(service.attached());
}

TEST_CASE("WatcherFactoryErrorLeavesAttached", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("cells", 1)};
    store->offerWatcher = true;
    store->watchFactoryError = "no journal";
    UiQueue ui;
    Service service(ui.poster());
    service.attach(factoryFor(store), kScene);
    REQUIRE(ui.drainUntil([&] { return service.liveState() == Live::Unavailable; }));
    CHECK(service.attached());
    CHECK(service.liveUnavailableReason() == "no journal");
}

TEST_CASE("RunningStopsQueriesForItsLayerOnPan", "[ResultsOverlayService]")
{
    auto store = twoLayerStore();
    UiQueue ui;
    Service service(ui.poster());
    service.attach(factoryFor(store), kScene);
    REQUIRE(store->waitFor([&] { return store->watchesOpened == 1; }));
    service.requestView({0, 0, 100, 100});
    REQUIRE(ui.drainUntil([&] {
        return service.layerState(0).mode == Mode::Outlines && service.layerState(1).mode == Mode::Outlines;
    }));
    CHECK(service.layerState(1).inView == 2);
    CHECK_FALSE(service.layerState(1).updating);

    store->push(stageEvent(Kind::StageRunning, "seg", {"cells"}));
    REQUIRE(ui.drainUntil([&] { return service.layerState(1).updating; }));
    CHECK(service.layerState(1).written == std::optional<int64_t>(0));
    CHECK_FALSE(service.layerState(0).updating);

    const std::size_t before = queryCount(*store);
    service.requestView({70, 70, 100, 100});   // outside the grown rectangle: a new query
    CHECK(service.layerState(1).inView == 1);  // c2 recounted from the held objects
    REQUIRE(store->waitFor([&] { return store->queriesReturned >= static_cast<int>(before) + 1; }));
    REQUIRE(ui.drainUntil([&] { return service.layerState(0).inView == 1; }));
    CHECK(queriedLayerSince(*store, before, 0));
    CHECK_FALSE(queriedLayerSince(*store, before, 1));
    CHECK(service.layerState(1).objects.size() == 2);   // held, not replaced
}

TEST_CASE("ObjectsAddedCountsAreCoalesced", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("cells", 1)};
    store->offerWatcher = true;
    UiQueue ui;
    Service service(ui.poster());
    service.attach(factoryFor(store), kScene);
    REQUIRE(store->waitFor([&] { return store->watchesOpened == 1; }));
    ui.drain();
    const int before = ui.posted();

    std::vector<core::ResultsEvent> burst;
    for (int i = 0; i < 10; ++i)
        burst.push_back(stageEvent(Kind::ObjectsAdded, "seg", {"cells"}, 100));
    store->push(std::move(burst));
    REQUIRE(ui.drainUntil([&] { return service.layerState(0).written == std::optional<int64_t>(1000); }));
    CHECK(service.layerState(0).updating);
    CHECK(ui.posted() - before < 10);
}

TEST_CASE("SelectionOnUpdatingLayerIsSuspended", "[ResultsOverlayService]")
{
    auto store = twoLayerStore();
    core::ResultDetails details;
    details.layer = "cells";
    store->details["c1"] = details;
    store->details["c2"] = details;
    UiQueue ui;
    Service service(ui.poster());
    service.attach(factoryFor(store), kScene);
    REQUIRE(store->waitFor([&] { return store->watchesOpened == 1; }));
    service.requestView({0, 0, 100, 100});
    REQUIRE(ui.drainUntil([&] { return service.layerState(1).mode == Mode::Outlines; }));
    REQUIRE(service.selectAt({15, 15}) == std::optional<std::string>("c1"));
    REQUIRE(ui.drainUntil([&] { return service.selectedDetails().has_value(); }));
    CHECK_FALSE(service.selectionSuspended());

    store->push(stageEvent(Kind::StageRunning, "seg", {"cells"}));
    REQUIRE(ui.drainUntil([&] { return service.selectionSuspended(); }));
    CHECK(service.selectedId() == std::optional<std::string>("c1"));
    CHECK_FALSE(service.selectedDetails().has_value());

    CHECK_FALSE(service.selectAt({65, 65}).has_value());   // c2: on the updating layer
    CHECK(service.selectionSuspended());
    CHECK(service.selectedId() == std::optional<std::string>("c1"));
    std::lock_guard<std::mutex> lock(store->mutex);
    CHECK(store->detailsCalls == std::vector<std::string>{"c1"});
}

TEST_CASE("ShowingAnUpdatingLayerIssuesNoQuery", "[ResultsOverlayService]")
{
    auto store = twoLayerStore();
    UiQueue ui;
    Service service(ui.poster());
    service.attach(factoryFor(store), kScene);
    REQUIRE(store->waitFor([&] { return store->watchesOpened == 1; }));
    service.requestView({0, 0, 100, 100});
    REQUIRE(ui.drainUntil([&] { return service.layerState(1).mode == Mode::Outlines; }));

    auto view = service.layerView(1);
    view.visible = false;
    service.setLayerView(1, view);
    store->push(stageEvent(Kind::StageRunning, "seg", {"cells"}));
    REQUIRE(ui.drainUntil([&] { return service.layerState(1).updating; }));

    const std::size_t before = queryCount(*store);
    view.visible = true;
    service.setLayerView(1, view);   // layer 0 is queried again (settings changed), layer 1 is not
    REQUIRE(store->waitFor([&] { return store->queriesReturned >= static_cast<int>(before) + 1; }));
    ui.drain();
    CHECK(queriedLayerSince(*store, before, 0));
    CHECK_FALSE(queriedLayerSince(*store, before, 1));
    CHECK(service.layerState(1).mode == Mode::Hidden);
}

TEST_CASE("DetachStopsWatcher", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("cells", 1)};
    store->offerWatcher = true;
    UiQueue ui;
    Service service(ui.poster());
    service.attach(factoryFor(store), kScene);
    REQUIRE(store->waitFor([&] { return store->watchesOpened == 1; }));
    ui.drain();

    const auto start = std::chrono::steady_clock::now();
    service.detach();
    CHECK(service.liveState() == Live::Off);
    REQUIRE(store->waitFor([&] { return store->watchesClosed == 1; }));
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(2));
}

TEST_CASE("DestructorJoinsWatchThread", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("cells", 1)};
    store->offerWatcher = true;
    UiQueue ui;
    auto service = std::make_unique<Service>(ui.poster());
    service->attach(factoryFor(store), kScene);
    REQUIRE(store->waitFor([&] { return store->watchesOpened == 1; }));

    const auto start = std::chrono::steady_clock::now();
    service.reset();   // the watch is blocked in next()
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(2));
    CHECK(store->watchesClosed == 1);
    ui.drain();
}

TEST_CASE("WatchErrorMakesUnavailable", "[ResultsOverlayService]")
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("cells", 1)};
    store->objects = {{square("a", 0, 10, 10, 20)}};
    store->offerWatcher = true;
    store->nextError = "gone";
    UiQueue ui;
    Service service(ui.poster());
    service.attach(factoryFor(store), kScene);
    REQUIRE(ui.drainUntil([&] { return service.liveState() == Live::Unavailable; }));
    CHECK(service.liveUnavailableReason() == "gone");
    CHECK(service.attached());
    REQUIRE(store->waitFor([&] { return store->watchesClosed == 1; }));   // the watch was dropped

    service.requestView({0, 0, 100, 100});
    REQUIRE(ui.drainUntil([&] { return service.layerState(0).mode == Mode::Outlines; }));
    CHECK(service.layerState(0).inView == 1);
}

TEST_CASE("RunningLayerAtAttachStartsUpdating", "[ResultsOverlayService]")
{
    auto store = twoLayerStore();
    store->layers[1].stageState = "running";
    UiQueue ui;
    Service service(ui.poster());
    service.attach(factoryFor(store), kScene);
    CHECK(service.layerState(1).updating);
    CHECK_FALSE(service.layerState(1).written.has_value());
    CHECK_FALSE(service.layerState(0).updating);

    service.requestView({0, 0, 100, 100});
    REQUIRE(ui.drainUntil([&] { return service.layerState(0).mode == Mode::Outlines; }));
    CHECK_FALSE(queriedLayerSince(*store, 0, 1));
}

TEST_CASE("RunningLayerQueriedWhenWatchCannotOpen", "[ResultsOverlayService]")
{
    auto store = twoLayerStore();
    store->layers[1].stageState = "running";
    store->watchFactoryError = "no journal";
    UiQueue ui;
    Service service(ui.poster());
    service.attach(factoryFor(store), kScene);
    CHECK(service.layerState(1).updating);
    service.requestView({0, 0, 100, 100});

    REQUIRE(ui.drainUntil([&] {
        return service.liveState() == Live::Unavailable && service.layerState(1).mode == Mode::Outlines;
    }));
    CHECK_FALSE(service.layerState(1).updating);
    CHECK_FALSE(service.layerState(1).written.has_value());
    CHECK(service.layerState(1).inView == 2);
    CHECK(queriedLayerSince(*store, 0, 1));
    CHECK(service.selectAt({15, 15}) == std::optional<std::string>("c1"));   // selectable again
}

TEST_CASE("WatchFailureAfterRunningEndsUpdating", "[ResultsOverlayService]")
{
    auto store = twoLayerStore();
    core::ResultDetails details;
    details.layer = "cells";
    store->details["c1"] = details;
    UiQueue ui;
    Service service(ui.poster());
    service.attach(factoryFor(store), kScene);
    REQUIRE(store->waitFor([&] { return store->watchesOpened == 1; }));
    service.requestView({0, 0, 100, 100});
    REQUIRE(ui.drainUntil([&] { return service.layerState(1).mode == Mode::Outlines; }));
    REQUIRE(service.selectAt({15, 15}) == std::optional<std::string>("c1"));
    REQUIRE(ui.drainUntil([&] { return service.selectedDetails().has_value(); }));

    store->push(stageEvent(Kind::StageRunning, "seg", {"cells"}));
    REQUIRE(ui.drainUntil([&] { return service.selectionSuspended(); }));
    service.requestView({70, 70, 100, 100});   // layer 1 is skipped while it updates
    const std::size_t before = queryCount(*store);

    {
        std::lock_guard<std::mutex> lock(store->mutex);
        store->nextError = "gone";
    }
    store->eventsCv.notify_all();
    REQUIRE(ui.drainUntil([&] { return service.liveState() == Live::Unavailable; }));
    CHECK(service.liveUnavailableReason() == "gone");
    CHECK_FALSE(service.layerState(1).updating);
    CHECK_FALSE(service.layerState(1).written.has_value());
    CHECK_FALSE(service.selectionSuspended());
    CHECK(service.selectedId() == std::optional<std::string>("c1"));

    REQUIRE(ui.drainUntil([&] { return service.selectedDetails().has_value(); }));   // asked again
    REQUIRE(store->waitFor([&] {
        for (std::size_t i = before; i < store->queries.size(); ++i)
            if (store->queries[i].first == 1)
                return true;
        return false;
    }));
    std::lock_guard<std::mutex> lock(store->mutex);
    CHECK(store->detailsCalls == std::vector<std::string>{"c1", "c1"});
}

// ---------------------------------------------------------------- refresh

namespace
{

/// Two over-budget layers, "tissue" (0) and "cells" (1), scanned through the
/// sources' sibling() so only an attach or a refresh calls the factory: the
/// second factory call reads `refreshed` when given.
std::shared_ptr<FakeStore> overBudgetStore(std::optional<std::vector<core::ResultLayerInfo>> refreshed = std::nullopt)
{
    auto store = std::make_shared<FakeStore>();
    store->layers = {layerInfo("tissue", 30000), layerInfo("cells", 40000)};
    store->objects = {{square("t", 0, 120, 120, 10)}, {square("c1", 1, 10, 10, 20)}};
    store->overBudget = {true, true};
    store->offerSibling = true;
    store->offerWatcher = true;
    if (refreshed)
        store->layersPerOpen = {store->layers, *refreshed};
    return store;
}

/// twoLayerStore(), told apart from its scans and refreshes the same way.
std::shared_ptr<FakeStore> refreshableStore(std::optional<std::vector<core::ResultLayerInfo>> refreshed = std::nullopt)
{
    auto store = twoLayerStore();
    store->offerSibling = true;
    if (refreshed)
        store->layersPerOpen = {store->layers, *refreshed};
    return store;
}

std::vector<int> scansSince(FakeStore& store, std::size_t from)
{
    std::lock_guard<std::mutex> lock(store.mutex);
    return {store.scans.begin() + static_cast<std::ptrdiff_t>(from), store.scans.end()};
}

/// Attaches `store`, waits for its watch and for both overview grids.
void attachScanned(Service& service, UiQueue& ui, const std::shared_ptr<FakeStore>& store)
{
    service.attach(factoryFor(store), kScene);
    REQUIRE(store->waitFor([&] { return store->watchesOpened == 1; }));
    REQUIRE(ui.drainUntil([&] { return service.layerState(0).grid && service.layerState(1).grid; }));
}

/// Attaches `store`, waits for its watch and shows both layers' outlines.
void attachShown(Service& service, UiQueue& ui, const std::shared_ptr<FakeStore>& store)
{
    service.attach(factoryFor(store), kScene);
    REQUIRE(store->waitFor([&] { return store->watchesOpened == 1; }));
    service.requestView({0, 0, 100, 100});
    REQUIRE(ui.drainUntil([&] {
        return service.layerState(0).mode == Mode::Outlines && service.layerState(1).mode == Mode::Outlines;
    }));
}

/// The run CompleteRefreshesOnlyItsLayer describes: layer 0's stage runs and
/// completes, and what the run observed.
struct TissueRefresh
{
    std::shared_ptr<const core::OverviewGrid> tissueGridBefore;
    std::shared_ptr<const core::OverviewGrid> cellsGridBefore;
    std::size_t scansBefore = 0;
    std::vector<std::vector<int>> refreshed;   ///< what onRefreshed received
    std::vector<std::string> reasons;          ///< and the reason it was given
};

void refreshTissue(Service& service, UiQueue& ui, const std::shared_ptr<FakeStore>& store, TissueRefresh& run)
{
    service.setOnRefreshed([&run](const std::vector<int>& layers, const std::string& reason) {
        run.refreshed.push_back(layers);
        run.reasons.push_back(reason);
    });
    attachScanned(service, ui, store);
    run.tissueGridBefore = service.layerState(0).grid;
    run.cellsGridBefore = service.layerState(1).grid;
    {
        std::lock_guard<std::mutex> lock(store->mutex);
        run.scansBefore = store->scans.size();
    }
    store->push(stageEvent(Kind::StageRunning, "seg", {"tissue"}));
    store->push(stageEvent(Kind::StageComplete, "seg", {"tissue"}));
    REQUIRE(ui.drainUntil([&] { return run.refreshed.size() == 1 && service.layerState(0).grid != nullptr; }));
}

std::vector<core::ResultLayerInfo> tissueRecounted()
{
    auto layers = overBudgetStore()->layers;
    layers[0].objectCount = 31000;
    return layers;
}

core::ResultsEvent layerDeclared(const std::string& layer)
{
    core::ResultsEvent event;
    event.kind = Kind::LayerDeclared;
    event.layers = {layer};
    return event;
}

} // namespace

TEST_CASE("CompleteRefreshesOnlyItsLayer", "[ResultsOverlayService]")
{
    auto store = overBudgetStore(tissueRecounted());
    UiQueue ui;
    Service service(ui.poster());
    TissueRefresh run;
    refreshTissue(service, ui, store, run);

    CHECK(service.layers()[0].objectCount == 31000);
    CHECK(service.layerState(1).grid == run.cellsGridBefore);
    CHECK(service.layerState(0).grid != run.tissueGridBefore);
    CHECK(scansSince(*store, run.scansBefore) == std::vector<int>{0});
    CHECK_FALSE(service.layerState(0).updating);
    CHECK(service.liveState() == Live::Watching);
}

TEST_CASE("OnRefreshedNamesRefreshedLayers", "[ResultsOverlayService]")
{
    auto store = overBudgetStore(tissueRecounted());
    UiQueue ui;
    Service service(ui.poster());
    TissueRefresh run;
    refreshTissue(service, ui, store, run);

    CHECK(run.refreshed == std::vector<std::vector<int>>{{0}});
    CHECK(run.reasons == std::vector<std::string>{"stage 'seg' complete"});
}

TEST_CASE("NewLayerAppearsWithDefaultView", "[ResultsOverlayService]")
{
    auto three = twoLayerStore()->layers;
    three.push_back(layerInfo("vessels", 0));
    auto store = refreshableStore(three);
    UiQueue ui;
    Service service(ui.poster());
    int layersChanged = 0;
    int refreshes = 0;
    service.setOnLayersChanged([&] { ++layersChanged; });
    service.setOnRefreshed([&](const std::vector<int>&, const std::string&) { ++refreshes; });
    attachShown(service, ui, store);
    auto tissueView = service.layerView(0);
    tissueView.colour = core::Color{7, 8, 9, 255};
    service.setLayerView(0, tissueView);

    store->push(layerDeclared("vessels"));
    store->push(stageEvent(Kind::StageRunning, "vessel-seg", {"vessels"}));
    store->push(stageEvent(Kind::StageComplete, "vessel-seg", {"vessels"}));
    REQUIRE(ui.drainUntil([&] { return refreshes == 2; }));   // the declaration, then the completion

    REQUIRE(service.layers().size() == 3);
    CHECK(service.layers()[2].name == "vessels");
    CHECK(service.layerView(2).visible);
    CHECK(service.layerView(2).layerName == "vessels");
    CHECK_FALSE(service.layerView(2).colour.has_value());
    REQUIRE(service.layerView(0).colour.has_value());   // a carried layer keeps its view
    CHECK(service.layerView(0).colour->r == 7);
    CHECK(layersChanged == 1);
}

TEST_CASE("CountOrStageStateChangeRebuildsRows", "[ResultsOverlayService]")
{
    // An unclassified layer whose count changes, and another that turns stale:
    // neither changes a name or a legend, but both change what a row shows.
    auto store = refreshableStore();
    auto changed = store->layers;
    changed[0].objectCount += 1;
    changed[1].stageState = "stale";
    store->layersPerOpen = {store->layers, changed};
    UiQueue ui;
    Service service(ui.poster());
    int layersChanged = 0;
    int refreshes = 0;
    service.setOnLayersChanged([&] { ++layersChanged; });
    service.setOnRefreshed([&](const std::vector<int>&, const std::string&) { ++refreshes; });
    attachShown(service, ui, store);

    store->push(stageEvent(Kind::StageComplete, "seg", {store->layers[0].name}));
    REQUIRE(ui.drainUntil([&] { return refreshes == 1; }));
    CHECK(layersChanged == 1);
    CHECK(service.layers()[1].stageState == "stale");
}

TEST_CASE("ClassChangeRefreshesClassifiedLayer", "[ResultsOverlayService]")
{
    auto store = refreshableStore();
    store->layers[1] = layerInfo("cells", 2, {"tumour", "stroma"});
    auto changed = store->layers;
    changed[1].classes[0].objectCount = 2;
    store->layersPerOpen = {store->layers, changed};
    UiQueue ui;
    Service service(ui.poster());
    int layersChanged = 0;
    std::vector<std::vector<int>> refreshed;
    service.setOnLayersChanged([&] { ++layersChanged; });
    service.setOnRefreshed([&](const std::vector<int>& layers, const std::string&) {
        refreshed.push_back(layers);
    });
    attachShown(service, ui, store);
    const std::size_t tissueObjects = service.layerState(0).objects.size();
    const std::size_t before = queryCount(*store);

    store->push(stageEvent(Kind::StageComplete, "classify", {}));
    REQUIRE(ui.drainUntil([&] { return refreshed.size() == 1; }));
    CHECK(refreshed[0] == std::vector<int>{1});
    CHECK(layersChanged == 1);
    CHECK(service.layers()[1].classes[0].objectCount == 2);
    CHECK(service.layerState(0).mode == Mode::Outlines);   // carried with its answer
    CHECK(service.layerState(0).objects.size() == tissueObjects);
    REQUIRE(ui.drainUntil([&] { return service.layerState(1).mode == Mode::Outlines; }));
    CHECK(queriedLayerSince(*store, before, 1));
    CHECK_FALSE(queriedLayerSince(*store, before, 0));
}

TEST_CASE("SelectionRestoredWhenFound", "[ResultsOverlayService]")
{
    auto store = refreshableStore();
    core::ResultDetails details;
    details.layer = "cells";
    store->details["c1"] = details;
    UiQueue ui;
    Service service(ui.poster());
    int refreshes = 0;
    service.setOnRefreshed([&](const std::vector<int>&, const std::string&) { ++refreshes; });
    attachShown(service, ui, store);
    REQUIRE(service.selectAt({15, 15}) == std::optional<std::string>("c1"));
    REQUIRE(ui.drainUntil([&] { return service.selectedDetails().has_value(); }));
    store->push(stageEvent(Kind::StageRunning, "seg", {"cells"}));
    REQUIRE(ui.drainUntil([&] { return service.selectionSuspended(); }));

    store->push(stageEvent(Kind::StageComplete, "seg", {"cells"}));
    REQUIRE(ui.drainUntil([&] { return refreshes == 1; }));
    CHECK_FALSE(service.selectionSuspended());
    REQUIRE(ui.drainUntil([&] { return service.selectedDetails().has_value(); }));
    CHECK(service.selectedId() == std::optional<std::string>("c1"));
    CHECK_FALSE(service.selectionSuspended());
    std::lock_guard<std::mutex> lock(store->mutex);
    CHECK(store->detailsCalls == std::vector<std::string>{"c1", "c1"});
}

TEST_CASE("SelectionClearedWhenGone", "[ResultsOverlayService]")
{
    auto store = refreshableStore();
    core::ResultDetails details;
    details.layer = "cells";
    store->details["c1"] = details;
    UiQueue ui;
    Service service(ui.poster());
    int refreshes = 0;
    service.setOnRefreshed([&](const std::vector<int>&, const std::string&) { ++refreshes; });
    attachShown(service, ui, store);
    REQUIRE(service.selectAt({15, 15}) == std::optional<std::string>("c1"));
    REQUIRE(ui.drainUntil([&] { return service.selectedDetails().has_value(); }));
    store->push(stageEvent(Kind::StageRunning, "seg", {"cells"}));
    REQUIRE(ui.drainUntil([&] { return service.selectionSuspended(); }));

    {
        std::lock_guard<std::mutex> lock(store->mutex);
        store->details.erase("c1");
    }
    store->push(stageEvent(Kind::StageComplete, "seg", {"cells"}));
    REQUIRE(ui.drainUntil([&] { return refreshes == 1 && !service.selectedId().has_value(); }));
    CHECK_FALSE(service.selectionSuspended());
    std::lock_guard<std::mutex> lock(store->mutex);
    CHECK(store->detailsCalls == std::vector<std::string>{"c1", "c1"});
}

TEST_CASE("RefreshedLayerIsRequeried", "[ResultsOverlayService]")
{
    auto changed = twoLayerStore()->layers;
    changed[1].objectCount = 3;
    auto store = refreshableStore(changed);
    UiQueue ui;
    Service service(ui.poster());
    int refreshes = 0;
    service.setOnRefreshed([&](const std::vector<int>&, const std::string&) { ++refreshes; });
    attachShown(service, ui, store);
    const std::size_t before = queryCount(*store);

    {
        std::lock_guard<std::mutex> lock(store->mutex);
        store->objects[1].push_back(square("c3", 1, 40, 10, 10));
    }
    store->push(stageEvent(Kind::StageRunning, "seg", {"cells"}));
    store->push(stageEvent(Kind::StageComplete, "seg", {"cells"}));
    REQUIRE(ui.drainUntil([&] { return refreshes == 1; }));
    REQUIRE(ui.drainUntil([&] { return service.layerState(1).objects.size() == 3; }));
    CHECK(service.layerState(1).mode == Mode::Outlines);
    CHECK(service.layerState(1).inView == 3);
    CHECK(service.layerState(0).mode == Mode::Outlines);

    std::lock_guard<std::mutex> lock(store->mutex);
    REQUIRE(store->queries.size() == before + 1);
    CHECK(store->queries[before].first == 1);
    CHECK(sameRect(store->queries[before].second, {-50, -50, 200, 200}));   // the last view grown
}

TEST_CASE("LostPositionRefreshesEverything", "[ResultsOverlayService]")
{
    auto store = overBudgetStore();
    UiQueue ui;
    Service service(ui.poster());
    std::vector<std::vector<int>> refreshed;
    std::vector<std::string> reasons;
    service.setOnRefreshed([&](const std::vector<int>& layers, const std::string& reason) {
        refreshed.push_back(layers);
        reasons.push_back(reason);
    });
    attachScanned(service, ui, store);
    std::size_t scansBefore = 0;
    {
        std::lock_guard<std::mutex> lock(store->mutex);
        scansBefore = store->scans.size();
        store->lostPosition = "truncated";
    }
    store->eventsCv.notify_all();

    REQUIRE(ui.drainUntil([&] {
        return refreshed.size() == 1 && service.layerState(0).grid && service.layerState(1).grid;
    }));
    CHECK(refreshed[0] == std::vector<int>{0, 1});
    CHECK(reasons == std::vector<std::string>{"journal position lost"});
    auto scans = scansSince(*store, scansBefore);
    std::sort(scans.begin(), scans.end());
    CHECK(scans == std::vector<int>{0, 1});
    REQUIRE(store->waitFor([&] { return store->watchesOpened == 2; }));
    ui.drain();
    CHECK(service.liveState() == Live::Watching);
    CHECK(store->watchesClosed == 1);

    // The new watch is live: an event on it is seen.
    store->push(stageEvent(Kind::StageRunning, "seg", {"cells"}));
    REQUIRE(ui.drainUntil([&] { return service.layerState(1).updating; }));
}

TEST_CASE("LostPositionWhenOpeningWatchRefreshesEverything", "[ResultsOverlayService]")
{
    // The journal was truncated past the position before the watch opened:
    // the same recovery as a loss found by next(), not Unavailable.
    auto store = refreshableStore();
    store->watchFactoryLost = "truncated";
    UiQueue ui;
    Service service(ui.poster());
    std::vector<std::string> reasons;
    service.setOnRefreshed([&](const std::vector<int>&, const std::string& reason) { reasons.push_back(reason); });
    attachShown(service, ui, store);

    REQUIRE(ui.drainUntil([&] { return reasons.size() == 1; }));
    CHECK(reasons[0] == "journal position lost");
    REQUIRE(store->waitFor([&] { return store->watchesOpened == 1; }));
    ui.drain();
    CHECK(service.liveState() == Live::Watching);

    store->push(stageEvent(Kind::StageRunning, "seg", {store->layers[0].name}));
    REQUIRE(ui.drainUntil([&] { return service.layerState(0).updating; }));
}

TEST_CASE("RepeatedLostPositionWhenOpeningWatchReadsUnavailable", "[ResultsOverlayService]")
{
    // The recovery re-subscribes from a position read moments earlier, so a
    // second consecutive loss at the open cannot be a real truncation race
    // worth chasing: the watch gives up after one recovery instead of opening
    // a store and posting a full refresh on every pass.
    auto store = refreshableStore();
    store->watchFactoryLost = "truncated";
    store->watchFactoryLostAlways = true;
    UiQueue ui;
    Service service(ui.poster());
    int refreshes = 0;
    service.setOnRefreshed([&](const std::vector<int>&, const std::string&) { ++refreshes; });
    service.attach(factoryFor(store), kScene);   // no watch ever opens, so not attachShown

    REQUIRE(ui.drainUntil([&] { return service.liveState() == Live::Unavailable; }));
    CHECK(service.liveUnavailableReason() == "truncated");
    CHECK(service.attached());
    CHECK(refreshes == 1);   // one recovery was tried, then it gave up
    CHECK(store->watchesOpened == 0);
    // Nothing keeps trying: no further refresh arrives.
    ui.drain();
    CHECK(refreshes == 1);
}

TEST_CASE("RefreshSourceErrorMakesUnavailable", "[ResultsOverlayService]")
{
    auto store = refreshableStore();
    UiQueue ui;
    Service service(ui.poster());
    int refreshes = 0;
    service.setOnRefreshed([&](const std::vector<int>&, const std::string&) { ++refreshes; });
    attachShown(service, ui, store);
    {
        std::lock_guard<std::mutex> lock(store->mutex);
        store->factoryError = "store moved";
    }

    store->push(stageEvent(Kind::StageComplete, "seg", {}));
    REQUIRE(ui.drainUntil([&] { return service.liveState() == Live::Unavailable; }));
    CHECK(service.liveUnavailableReason() == "store moved");
    CHECK(service.attached());
    CHECK(refreshes == 0);
    REQUIRE(service.layers().size() == 2);
    CHECK(service.layers()[0].name == "tissue");
    CHECK(service.layers()[1].name == "cells");
    REQUIRE(store->waitFor([&] { return store->watchesClosed == 1; }));   // the watch was dropped

    store->push(stageEvent(Kind::StageRunning, "seg", {"cells"}));   // nobody watches any more
    const std::size_t before = queryCount(*store);
    service.requestView({70, 70, 100, 100});   // outside the grown rectangle: a new query
    REQUIRE(ui.drainUntil([&] { return queryCount(*store) > before && service.layerState(1).inView == 1; }));
    CHECK(service.layerState(1).mode == Mode::Outlines);
    CHECK_FALSE(service.layerState(1).updating);
    CHECK(service.liveState() == Live::Unavailable);
    std::lock_guard<std::mutex> lock(store->mutex);
    CHECK(store->events.size() == 1);   // the event was never read
    CHECK(store->watchesOpened == 1);
}

TEST_CASE("RefreshOfStaleAttachIsDropped", "[ResultsOverlayService]")
{
    auto first = refreshableStore(std::vector<core::ResultLayerInfo>{layerInfo("renamed", 1)});
    UiQueue ui;
    Service service(ui.poster());
    int refreshes = 0;
    service.setOnRefreshed([&](const std::vector<int>&, const std::string&) { ++refreshes; });
    service.attach(factoryFor(first), kScene);
    REQUIRE(first->waitFor([&] { return first->watchesOpened == 1; }));
    first->factoryGate.close();
    first->push(stageEvent(Kind::StageComplete, "seg", {}));
    REQUIRE(first->factoryGate.waitEntered(2));   // the refresh's open is held there

    auto second = std::make_shared<FakeStore>();
    second->layers = {layerInfo("second", 1)};
    service.detach();
    service.attach(factoryFor(second), kScene);
    first->factoryGate.open();
    REQUIRE(first->waitFor([&] { return first->watchesClosed == 1; }));   // the old watch has finished
    ui.drain();

    CHECK(refreshes == 0);
    REQUIRE(service.layers().size() == 1);
    CHECK(service.layers()[0].name == "second");
    std::lock_guard<std::mutex> lock(first->mutex);
    CHECK(first->factoryCalls == 2);
}

TEST_CASE("RunningAtAttachEndsWhenItsStageCompletes", "[ResultsOverlayService]")
{
    auto changed = twoLayerStore()->layers;
    changed[1].objectCount = 3;
    auto store = refreshableStore(changed);
    store->layers[1].stageState = "running";
    store->layersPerOpen[0][1].stageState = "running";
    UiQueue ui;
    Service service(ui.poster());
    int refreshes = 0;
    service.setOnRefreshed([&](const std::vector<int>&, const std::string&) { ++refreshes; });
    service.attach(factoryFor(store), kScene);
    REQUIRE(store->waitFor([&] { return store->watchesOpened == 1; }));
    service.requestView({0, 0, 100, 100});
    REQUIRE(ui.drainUntil([&] { return service.layerState(0).mode == Mode::Outlines; }));
    REQUIRE(service.layerState(1).updating);
    const std::size_t before = queryCount(*store);

    {
        std::lock_guard<std::mutex> lock(store->mutex);
        store->objects[1].push_back(square("c3", 1, 40, 10, 10));
    }
    // The real stage's name: the watch has never seen it before.
    store->push(stageEvent(Kind::StageRunning, "segment-nuclei", {"cells"}));
    store->push(stageEvent(Kind::StageComplete, "segment-nuclei", {"cells"}));
    REQUIRE(ui.drainUntil([&] { return refreshes == 1; }));
    CHECK_FALSE(service.layerState(1).updating);
    CHECK_FALSE(service.layerState(1).written.has_value());
    REQUIRE(ui.drainUntil([&] { return service.layerState(1).objects.size() == 3; }));
    CHECK(queriedLayerSince(*store, before, 1));
    CHECK(service.layerState(1).mode == Mode::Outlines);
}

TEST_CASE("RunningAtAttachWithUnchangedCountIsRefreshed", "[ResultsOverlayService]")
{
    auto store = refreshableStore(twoLayerStore()->layers);
    store->layers[1].stageState = "running";
    store->layersPerOpen[0][1].stageState = "running";
    UiQueue ui;
    Service service(ui.poster());
    std::vector<std::vector<int>> refreshed;
    service.setOnRefreshed([&](const std::vector<int>& layers, const std::string&) {
        refreshed.push_back(layers);
    });
    service.attach(factoryFor(store), kScene);
    REQUIRE(store->waitFor([&] { return store->watchesOpened == 1; }));
    service.requestView({0, 0, 100, 100});
    REQUIRE(ui.drainUntil([&] { return service.layerState(0).mode == Mode::Outlines; }));

    // Only the completion is seen, and it leaves the count as it was at attach.
    store->push(stageEvent(Kind::StageComplete, "segment-nuclei", {"cells"}));
    REQUIRE(ui.drainUntil([&] { return refreshed.size() == 1; }));
    CHECK(refreshed[0] == std::vector<int>{1});
    CHECK_FALSE(service.layerState(1).updating);
    REQUIRE(ui.drainUntil([&] { return service.layerState(1).mode == Mode::Outlines; }));
    CHECK(service.layerState(1).inView == 2);
}

TEST_CASE("CompletedLayerStaysUpdatingUntilItsRefreshLands", "[ResultsOverlayService]")
{
    auto changed = twoLayerStore()->layers;
    changed[1].objectCount = 3;
    auto store = refreshableStore(changed);
    UiQueue ui;
    Service service(ui.poster());
    int refreshes = 0;
    service.setOnRefreshed([&](const std::vector<int>&, const std::string&) { ++refreshes; });
    attachShown(service, ui, store);
    store->push(stageEvent(Kind::StageRunning, "seg", {"cells"}));
    REQUIRE(ui.drainUntil([&] { return service.layerState(1).updating; }));
    // Past the coalescing interval, so a live post would not be held back by it.
    std::this_thread::sleep_for(std::chrono::milliseconds(2 * Service::kLiveCoalesceMs));

    store->factoryGate.close();
    store->push(stageEvent(Kind::StageComplete, "seg", {"cells"}));
    REQUIRE(store->factoryGate.waitEntered(2));   // the refresh's open is held there
    ui.drain();   // anything the watch posted before it opened the refresh
    CHECK(service.layerState(1).updating);
    CHECK(refreshes == 0);

    store->factoryGate.open();
    REQUIRE(ui.drainUntil([&] { return refreshes == 1; }));
    CHECK_FALSE(service.layerState(1).updating);
}

TEST_CASE("UnrelatedRefreshKeepsAnUpdatingLayersObjects", "[ResultsOverlayService]")
{
    auto changed = twoLayerStore()->layers;
    changed[0].objectCount = 2;   // the unrelated stage's layer
    changed[1].objectCount = 0;   // discarded by its own stage, which is still running
    auto store = refreshableStore(changed);
    UiQueue ui;
    Service service(ui.poster());
    std::vector<std::vector<int>> refreshed;
    service.setOnRefreshed([&](const std::vector<int>& layers, const std::string&) {
        refreshed.push_back(layers);
    });
    attachShown(service, ui, store);
    store->push(stageEvent(Kind::StageRunning, "seg", {"cells"}));
    REQUIRE(ui.drainUntil([&] { return service.layerState(1).updating; }));

    store->push(stageEvent(Kind::StageRunning, "tissue-seg", {"tissue"}));
    store->push(stageEvent(Kind::StageComplete, "tissue-seg", {"tissue"}));
    REQUIRE(ui.drainUntil([&] { return refreshed.size() == 1; }));
    CHECK(refreshed[0] == std::vector<int>{0});
    CHECK(service.layerState(1).updating);
    CHECK(service.layerState(1).objects.size() == 2);   // held, not blanked
    CHECK(service.layerState(1).mode == Mode::Outlines);
}
