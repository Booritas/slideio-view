#include "slideio/viewer/app/ResultsOverlayService.h"

#include "slideio/viewer/core/ResultGeometry.h"
#include "slideio/viewer/core/ResultsPalette.h"
#include "slideio/viewer/core/ResultsRefreshPlan.h"

#include <algorithm>
#include <chrono>
#include <exception>
#include <utility>

namespace slideio::viewer::app
{

namespace
{

bool inside(const core::Rect<double>& inner, const core::Rect<double>& outer)
{
    return inner.x >= outer.x && inner.y >= outer.y && inner.x + inner.width <= outer.x + outer.width
        && inner.y + inner.height <= outer.y + outer.height;
}

/// The view grown by half its width on the left and right and half its height
/// on the top and bottom.
core::Rect<double> grown(const core::Rect<double>& view)
{
    return {view.x - view.width * 0.5, view.y - view.height * 0.5, view.width * 2.0, view.height * 2.0};
}

bool intersects(const core::Rect<double>& a, const core::Rect<double>& b)
{
    return a.x < b.x + b.width && b.x < a.x + a.width && a.y < b.y + b.height && b.y < a.y + a.height;
}

bool sameRect(const core::Rect<double>& a, const core::Rect<double>& b)
{
    return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
}

/// True when `size` differs from `previous` by more than the factor either way.
bool zoomed(double size, double previous, double factor)
{
    if (!(size > 0.0) || !(previous > 0.0))
        return size != previous;
    return size > previous * factor || previous > size * factor;
}

int64_t countIntersecting(const std::vector<core::ResultObject>& objects, const core::Rect<double>& view)
{
    int64_t n = 0;
    for (const auto& object : objects)
        if (intersects(object.bounds, view))
            ++n;
    return n;
}

bool contains(const std::vector<std::string>& names, const std::string& name)
{
    return std::find(names.begin(), names.end(), name) != names.end();
}

/// Message of the exception in flight; call inside a catch block only.
std::string currentErrorMessage()
{
    try {
        throw;
    } catch (const std::exception& e) {
        return e.what();
    } catch (...) {
        return "unknown results source error";
    }
}

bool sameLive(const std::vector<core::ResultsLayerLive>& a, const std::vector<core::ResultsLayerLive>& b)
{
    return std::equal(a.begin(), a.end(), b.begin(), b.end(),
                      [](const core::ResultsLayerLive& x, const core::ResultsLayerLive& y) {
                          return x.layer == y.layer && x.written == y.written;
                      });
}

const ResultsOverlayService::LayerState kNoLayerState{};
const core::ResultsLayerView kNoLayerView{};
const std::optional<core::ResultDetails> kNoDetails{};

/// The tracker's stage for the layers a source reported running when it was
/// opened: the journal holds no event that names their stage for the watch.
constexpr const char* kRunningAtAttach = "<running at attach>";

/// A lost position at the watch's open is recovered once: the recovery
/// re-subscribes from a position read moments earlier, so a second
/// consecutive loss there is not a truncation worth chasing, and without a
/// bound the loop would open a store and post a full refresh on every pass.
constexpr int kOpenLossLimit = 2;

/// Scan progress is posted when it has advanced by at least this much.
constexpr double kProgressStep = 0.01;

} // namespace

ResultsOverlayService::SourceFactory ResultsOverlayService::reuseFirst(std::unique_ptr<core::ResultsSource> opened,
                                                                      SourceFactory open)
{
    struct First
    {
        std::mutex mutex;
        std::unique_ptr<core::ResultsSource> source;
    };
    auto first = std::make_shared<First>();
    first->source = std::move(opened);
    return [first, open = std::move(open)]() -> std::unique_ptr<core::ResultsSource> {
        {
            std::lock_guard<std::mutex> lock(first->mutex);
            if (first->source)
                return std::move(first->source);
        }
        return open ? open() : nullptr;
    };
}

ResultsOverlayService::ResultsOverlayService(Poster post)
    : m_post(std::move(post))
{
    m_queryThread = std::thread([this] { queryLoop(); });
    m_scanThread = std::thread([this] { scanLoop(); });
    m_watchThread = std::thread([this] { watchLoop(); });
}

ResultsOverlayService::~ResultsOverlayService()
{
    detach();
    {
        // Workers copy m_life only under this mutex and only while current(),
        // which is false from here on, so resetting it here races with nothing.
        std::lock_guard<std::mutex> lock(m_postMutex);
        m_stopping = true;
        m_life.reset();   // tasks already queued on the UI thread become no-ops
    }
    // Taking each worker's mutex before notifying means a worker between its
    // predicate check and its wait cannot miss the stop.
    {
        std::lock_guard<std::mutex> lock(m_queryMutex);
    }
    m_queryCv.notify_all();
    {
        std::lock_guard<std::mutex> lock(m_scanMutex);
    }
    m_scanCv.notify_all();
    {
        std::lock_guard<std::mutex> lock(m_watchMutex);
    }
    m_watchCv.notify_all();
    m_queryThread.join();
    m_scanThread.join();
    m_watchThread.join();   // within kWatchWaitMs of a blocked next()
}

// ---------------------------------------------------------------- attachment

void ResultsOverlayService::attach(SourceFactory factory, const core::Rect<double>& sceneRect)
{
    detach();
    std::shared_ptr<core::ResultsSource> source = factory();
    if (!source)
        throw core::ResultsError("cannot open results");
    auto layers = source->layers();
    auto scanFactory = source->sibling();
    auto watcher = source->watcher();

    m_factory = std::move(factory);
    m_sceneRect = sceneRect;
    m_views.clear();
    startGeneration(std::move(source), std::move(layers), std::move(scanFactory));
    startWatch(std::move(watcher));
}

void ResultsOverlayService::detach()
{
    {
        std::lock_guard<std::mutex> lock(m_postMutex);
        ++m_generation;
        ++m_attachGeneration;
    }
    {
        std::lock_guard<std::mutex> lock(m_queryMutex);
        m_queryJob.reset();
        m_detailsJob.reset();
    }
    {
        std::lock_guard<std::mutex> lock(m_scanMutex);
        m_scanJob.reset();
    }
    {
        // A running watch notices the bump after its next() returns.
        std::lock_guard<std::mutex> lock(m_watchMutex);
        m_watchJob.reset();
    }
    m_liveState = LiveState::Off;
    m_liveReason.clear();
    m_attached = false;
    m_factory = nullptr;
    m_scanFactory = nullptr;
    m_source.reset();
    m_layers.clear();
    m_views.clear();
    m_data.clear();
    m_lastView.reset();
    m_lastGrown.reset();
    m_lastQueried.reset();
    clearSelection();
}

void ResultsOverlayService::reload()
{
    if (!m_attached)
        return;
    std::shared_ptr<core::ResultsSource> source;
    std::vector<core::ResultLayerInfo> layers;
    SourceFactory scanFactory;
    core::WatchFactory watcher;
    try {
        source = m_factory();
        if (!source)
            throw core::ResultsError("cannot open results");
        layers = source->layers();
        scanFactory = source->sibling();
        watcher = source->watcher();
    } catch (const core::ResultsError&) {
        detach();
        throw;
    }

    const std::optional<core::ResultObject> selected = remapSelection(layers);
    const std::optional<std::string> selectedId = m_selectedId;
    const auto lastView = m_lastView;

    startGeneration(std::move(source), std::move(layers), std::move(scanFactory));
    startWatch(std::move(watcher));

    restoreSelection(selectedId, selected);
    if (lastView)
        issueQuery(*lastView);
}

void ResultsOverlayService::startGeneration(std::shared_ptr<core::ResultsSource> source,
                                            std::vector<core::ResultLayerInfo> layers, SourceFactory scanFactory)
{
    {
        std::lock_guard<std::mutex> lock(m_postMutex);
        ++m_generation;
    }
    {
        std::lock_guard<std::mutex> lock(m_queryMutex);
        m_queryJob.reset();
        m_detailsJob.reset();
    }

    // Views are kept by layer name; a new layer gets the default view.
    std::vector<core::ResultsLayerView> views;
    views.reserve(layers.size());
    for (const auto& layer : layers)
        views.push_back(viewByName(layer.name));

    m_source = std::move(source);
    m_scanFactory = std::move(scanFactory);
    m_layers = std::move(layers);
    m_views = std::move(views);
    m_data.assign(m_layers.size(), LayerData{});
    m_lastView.reset();
    m_lastGrown.reset();
    m_lastQueried.reset();
    m_settingsChanged = true;
    clearSelection();
    m_attached = true;
    startScans(overBudgetLayers());
}

core::ResultsLayerView ResultsOverlayService::viewByName(const std::string& name) const
{
    const auto it = std::find_if(m_views.begin(), m_views.end(),
                                 [&](const core::ResultsLayerView& v) { return v.layerName == name; });
    core::ResultsLayerView view = it != m_views.end() ? *it : core::ResultsLayerView{};
    view.layerName = name;
    return view;
}

bool ResultsOverlayService::attached() const
{
    return m_attached;
}

const std::vector<core::ResultLayerInfo>& ResultsOverlayService::layers() const
{
    return m_layers;
}

// ---------------------------------------------------------------- queries

void ResultsOverlayService::requestView(const core::Rect<double>& visibleSlideRect)
{
    if (!m_attached)
        return;
    if (followView(visibleSlideRect))
        notifyChanged();
}

bool ResultsOverlayService::followView(const core::Rect<double>& view)
{
    if (canReuse(view)) {
        m_lastView = view;
        return recountInView(view);
    }
    issueQuery(view);
    return recountInView(view, true);   // updating layers are not queried
}

bool ResultsOverlayService::canReuse(const core::Rect<double>& view) const
{
    if (m_settingsChanged || !m_lastGrown || !m_lastQueried)
        return false;
    if (sameRect(view, *m_lastQueried))
        return true;   // the same query would give the same answers
    if (!inside(view, *m_lastGrown))
        return false;
    // Zooming in on an over-budget layer is how its outlines take over (spec 5.3a).
    if (zoomed(view.width, m_lastQueried->width, kZoomRequeryFactor)
        || zoomed(view.height, m_lastQueried->height, kZoomRequeryFactor))
        return false;
    for (std::size_t l = 0; l < m_data.size(); ++l) {
        if (!m_views[l].visible || !m_data[l].hasAnswer || m_data[l].state.updating)
            continue;   // a visible layer with no answer yet waits on the query for m_lastGrown
        if (m_data[l].overBudget)
            return false;
        if (m_data[l].covered && !inside(view, *m_data[l].covered))
            return false;
    }
    return true;
}

bool ResultsOverlayService::recountInView(const core::Rect<double>& view, bool updatingOnly)
{
    bool changed = false;
    for (std::size_t l = 0; l < m_data.size(); ++l) {
        auto& data = m_data[l];
        if (!m_views[l].visible || !data.hasAnswer || data.overBudget || (updatingOnly && !data.state.updating))
            continue;
        const int64_t inView = countIntersecting(data.state.objects, view);
        if (inView != data.state.inView) {
            data.state.inView = inView;
            changed = true;
        }
    }
    return changed;
}

void ResultsOverlayService::issueQuery(const core::Rect<double>& view, const std::optional<std::vector<int>>& only)
{
    m_lastView = view;
    QueryJob job;
    for (std::size_t i = 0; i < m_views.size(); ++i)
        if (m_views[i].visible && !m_data[i].state.updating
            && (!only || std::find(only->begin(), only->end(), static_cast<int>(i)) != only->end()))
            job.layers.push_back(static_cast<int>(i));
    if (job.layers.empty())
        return;
    job.generation = m_generation;
    job.source = m_source;
    job.rect = grown(view);
    job.view = view;
    for (const int layer : job.layers) {
        const auto& data = m_data[static_cast<std::size_t>(layer)];
        job.viewFirst.push_back(data.hasAnswer && data.overBudget);
    }
    m_lastGrown = job.rect;
    m_lastQueried = view;
    m_settingsChanged = false;
    {
        std::lock_guard<std::mutex> lock(m_queryMutex);
        m_queryJob = std::move(job);   // replaces a request not yet started
    }
    m_queryCv.notify_all();
}

void ResultsOverlayService::requestDetails(const std::string& objectId)
{
    DetailsJob job;
    job.generation = m_generation;
    job.source = m_source;
    job.objectId = objectId;
    {
        std::lock_guard<std::mutex> lock(m_queryMutex);
        m_detailsJob = std::move(job);
    }
    m_queryCv.notify_all();
}

void ResultsOverlayService::queryLoop()
{
    for (;;) {
        std::optional<QueryJob> query;
        std::optional<DetailsJob> details;
        {
            std::unique_lock<std::mutex> lock(m_queryMutex);
            m_queryCv.wait(lock, [this] { return m_stopping || m_queryJob || m_detailsJob; });
            if (m_stopping)
                return;
            query.swap(m_queryJob);
            details.swap(m_detailsJob);
        }

        if (query && current(query->generation)) {
            const uint64_t generation = query->generation;
            try {
                struct LayerAnswer
                {
                    int layer = 0;
                    core::ResultQueryAnswer answer;   ///< inView counts the visible rectangle
                    core::Rect<double> covered;
                };
                auto answers = std::make_shared<std::vector<LayerAnswer>>();
                bool complete = true;
                for (std::size_t i = 0; i < query->layers.size(); ++i) {
                    const int layer = query->layers[i];
                    LayerAnswer a;
                    a.layer = layer;
                    // Every query checks the generation first: a detach or a
                    // new attach since then stops the rest.
                    const auto ask = [&](const core::Rect<double>& rect, core::ResultQueryAnswer& answer) {
                        if (!current(generation))
                            return false;
                        answer = query->source->query(layer, rect, core::kResultsDrawBudget);
                        return true;
                    };
                    // The view's own answer decides the mode and the count (spec 5.2, "in view").
                    const auto useView = [&](core::ResultQueryAnswer answer) {
                        a.answer = std::move(answer);
                        a.covered = query->view;
                        if (!a.answer.overBudget)
                            a.answer.inView = static_cast<int64_t>(a.answer.objects.size());
                    };
                    const auto useGrown = [&](core::ResultQueryAnswer answer) {
                        a.answer = std::move(answer);
                        a.covered = query->rect;
                        a.answer.inView = countIntersecting(a.answer.objects, query->view);
                    };
                    core::ResultQueryAnswer viewAnswer;
                    core::ResultQueryAnswer grownAnswer;
                    if (query->viewFirst[i]) {
                        // Over budget last time: the grown rectangle holds the
                        // view, so it would almost surely be over budget again.
                        // Ask the view first, and the grown rectangle only when
                        // the view is within budget.
                        if (!ask(query->view, viewAnswer)) {
                            complete = false;
                            break;
                        }
                        if (viewAnswer.overBudget) {
                            useView(std::move(viewAnswer));
                        } else {
                            if (!ask(query->rect, grownAnswer)) {
                                complete = false;
                                break;
                            }
                            if (grownAnswer.overBudget)
                                useView(std::move(viewAnswer));
                            else
                                useGrown(std::move(grownAnswer));
                        }
                    } else {
                        if (!ask(query->rect, grownAnswer)) {
                            complete = false;
                            break;
                        }
                        if (!grownAnswer.overBudget) {
                            useGrown(std::move(grownAnswer));
                        } else {
                            // Over budget around the view: the view itself decides.
                            if (!ask(query->view, viewAnswer)) {
                                complete = false;
                                break;
                            }
                            useView(std::move(viewAnswer));
                        }
                    }
                    answers->push_back(std::move(a));
                }
                if (complete) {
                    post(generation, [this, answers, view = query->view] {
                        for (auto& a : *answers) {
                            const int layer = a.layer;
                            const auto l = static_cast<std::size_t>(layer);
                            if (l >= m_data.size() || !m_views[l].visible)
                                continue;   // hidden since the request
                            auto& data = m_data[l];
                            data.hasAnswer = true;
                            data.overBudget = a.answer.overBudget;
                            data.covered = a.covered;
                            data.state.inView = a.answer.inView;
                            if (a.answer.overBudget)
                                data.state.objects.clear();
                            else
                                data.state.objects = std::move(a.answer.objects);
                            refreshMode(layer);
                        }
                        // The view moved while this was in flight: these are the
                        // old view's answers, so follow the latest view --
                        // recount over it, or query it when they cannot serve it.
                        if (m_lastView && !sameRect(*m_lastView, view))
                            followView(*m_lastView);
                        notifyChanged();
                    });
                }
            } catch (...) {
                postError(generation, currentErrorMessage());
            }
        }

        if (details && current(details->generation)) {
            const uint64_t generation = details->generation;
            try {
                auto result = details->source->details(details->objectId);
                post(generation, [this, id = details->objectId, result = std::move(result)] {
                    if (m_selectedId != id || m_selectionSuspended)
                        return;   // selection moved on, or its layer is being rewritten
                    if (result)
                        m_selectedDetails = result;
                    else
                        clearSelection();   // the object is gone
                    notifyChanged();
                });
            } catch (...) {
                postError(generation, currentErrorMessage());
            }
        }
    }
}

// ---------------------------------------------------------------- scans

std::vector<int> ResultsOverlayService::overBudgetLayers() const
{
    std::vector<int> layers;
    for (std::size_t i = 0; i < m_layers.size(); ++i)
        if (m_layers[i].objectCount > core::kResultsDrawBudget)
            layers.push_back(static_cast<int>(i));
    return layers;
}

void ResultsOverlayService::startScans(const std::vector<int>& layers)
{
    ScanJob job;
    job.generation = m_generation;
    // The sibling reuses the layer list just read; the factory would read it again.
    job.factory = m_scanFactory ? m_scanFactory : m_factory;
    job.sceneRect = m_sceneRect;
    std::vector<std::size_t> order;
    for (const int layer : layers)
        order.push_back(static_cast<std::size_t>(layer));
    std::stable_sort(order.begin(), order.end(), [this](std::size_t a, std::size_t b) {
        return m_layers[a].objectCount > m_layers[b].objectCount;
    });
    for (const auto i : order) {
        ScanLayer layer;
        layer.layer = static_cast<int>(i);
        for (const auto& c : m_layers[i].classes)
            layer.classCounts.push_back(c.objectCount);
        job.layers.push_back(std::move(layer));
        m_data[i].state.scanQueued = true;
    }
    {
        std::lock_guard<std::mutex> lock(m_scanMutex);
        if (job.layers.empty())
            m_scanJob.reset();
        else
            m_scanJob = std::move(job);
    }
    m_scanCv.notify_all();
}

void ResultsOverlayService::scanLoop()
{
    for (;;) {
        std::optional<ScanJob> job;
        {
            std::unique_lock<std::mutex> lock(m_scanMutex);
            m_scanCv.wait(lock, [this] { return m_stopping || m_scanJob; });
            if (m_stopping)
                return;
            job.swap(m_scanJob);
        }
        if (!current(job->generation))
            continue;
        try {
            runScan(*job);
        } catch (...) {
            postError(job->generation, currentErrorMessage());
        }
    }
}

void ResultsOverlayService::runScan(const ScanJob& job)
{
    const uint64_t generation = job.generation;
    const std::unique_ptr<core::ResultsSource> source = job.factory();   // the scan thread's own source
    if (!source)
        throw core::ResultsError("cannot open results");

    for (const auto& scanLayer : job.layers) {
        if (!current(generation))
            return;
        const int layer = scanLayer.layer;
        auto grid = std::make_shared<core::OverviewGrid>(job.sceneRect, scanLayer.classCounts);
        double lastPosted = -1.0;
        bool cancelled = false;
        bool addFailed = false;
        // Neither callback may throw: the source would report it as its own
        // failure. Cancelling is progress returning false.
        source->scan(
            layer,
            [&](const core::Rect<double>& bounds, const std::vector<int>& classes) noexcept {
                if (addFailed)
                    return;
                try {
                    grid->add(bounds, classes);
                } catch (...) {
                    addFailed = true;
                }
            },
            [&](double fraction) noexcept {
                if (addFailed)
                    return false;
                if (!current(generation)) {
                    cancelled = true;
                    return false;
                }
                if (fraction - lastPosted >= kProgressStep && fraction < 1.0) {
                    lastPosted = fraction;
                    try {
                        post(generation, [this, layer, fraction] {
                            const auto l = static_cast<std::size_t>(layer);
                            if (l >= m_data.size() || m_data[l].state.grid)
                                return;
                            m_data[l].state.scanFraction = fraction;
                            notifyChanged();
                        });
                    } catch (...) {
                        // A lost progress update is harmless.
                    }
                }
                return true;
            });
        if (addFailed)
            throw core::ResultsError("cannot build the overview of layer " + std::to_string(layer));
        if (cancelled || !current(generation))
            return;
        grid->finish();
        std::shared_ptr<const core::OverviewGrid> finished = std::move(grid);
        post(generation, [this, layer, finished] {
            const auto l = static_cast<std::size_t>(layer);
            if (l >= m_data.size())
                return;
            m_data[l].state.grid = finished;
            m_data[l].state.scanFraction = 1.0;
            refreshMode(layer);
            notifyChanged();
        });
    }
}

// ---------------------------------------------------------------- watch

void ResultsOverlayService::startWatch(core::WatchFactory watcher)
{
    uint64_t attachGeneration = 0;
    {
        std::lock_guard<std::mutex> lock(m_postMutex);
        attachGeneration = ++m_attachGeneration;
    }
    std::optional<WatchJob> job;
    if (watcher) {
        job.emplace();
        job->attachGeneration = attachGeneration;
        job->watchFactory = std::move(watcher);
        job->sourceFactory = m_factory;
        // Without a watch nothing would ever end a running layer's update, so
        // only a watched layer starts updating.
        for (std::size_t i = 0; i < m_layers.size(); ++i) {
            if (m_layers[i].stageState != "running")
                continue;
            job->seed.push_back(m_layers[i].name);
            m_data[i].state.updating = true;
            m_data[i].state.written.reset();
        }
    }
    m_liveState = job ? LiveState::Watching : LiveState::Off;
    m_liveReason.clear();
    {
        std::lock_guard<std::mutex> lock(m_watchMutex);
        m_watchJob = std::move(job);   // a running watch of an older attach stops on its own
    }
    m_watchCv.notify_all();
}

void ResultsOverlayService::watchLoop()
{
    for (;;) {
        std::optional<WatchJob> job;
        {
            std::unique_lock<std::mutex> lock(m_watchMutex);
            m_watchCv.wait(lock, [this] { return m_stopping || m_watchJob; });
            if (m_stopping)
                return;
            job.swap(m_watchJob);
        }
        if (!currentAttach(job->attachGeneration))
            continue;
        try {
            runWatch(*job);
        } catch (...) {
            // Deliberately every exception, not only ResultsError: nothing may
            // escape the thread. The watch is dropped; the overlay stays attached.
            postUnavailable(job->attachGeneration, currentErrorMessage());
        }
    }
}

void ResultsOverlayService::runWatch(WatchJob& job)
{
    using Clock = std::chrono::steady_clock;
    const uint64_t attachGeneration = job.attachGeneration;
    // A lost position renews the job; the next pass watches the refreshed source.
    int openLosses = 0;   // consecutive lost positions at the open
    for (;;) {
        std::unique_ptr<core::ResultsWatch> watch;   // the watch thread's own
        try {
            watch = job.watchFactory();
            openLosses = 0;
        } catch (const core::ResultsLostPosition& e) {
            // Truncated past the position before the watch even opened: the
            // same recovery as a loss found by next(), but only once in a row.
            if (++openLosses >= kOpenLossLimit) {
                postUnavailable(attachGeneration, e.what());
                return;
            }
            if (!onLostPosition(job))
                return;
            continue;
        }
        if (!watch)
            throw core::ResultsError("cannot watch results");

        core::ResultsChangeTracker tracker;
        for (const auto& layer : job.seed)
            tracker.seedRunning(kRunningAtAttach, {layer});
        // What startWatch or the lost-position refresh marked.
        std::vector<core::ResultsLayerLive> posted = tracker.liveLayers();
        const auto coalesce = std::chrono::milliseconds(kLiveCoalesceMs);
        auto lastPost = Clock::now() - coalesce;
        const auto postLive = [&] {
            auto live = tracker.liveLayers();
            if (sameLive(live, posted))
                return;
            posted = live;
            lastPost = Clock::now();
            postWatch(attachGeneration, [this, live = std::move(live)] { applyLive(live); });
        };

        bool lost = false;
        while (currentAttach(attachGeneration)) {
            core::ResultsEvent event;
            bool arrived = false;
            try {
                arrived = watch->next(kWatchWaitMs, event);
            } catch (const core::ResultsLostPosition&) {
                lost = true;
                break;
            }
            if (!currentAttach(attachGeneration))
                return;
            if (arrived) {
                tracker.apply(event);
                // Not when a refresh is due: it carries the updating layers, and
                // a live post now would show a completed layer's discarded
                // objects as current until the refresh lands.
                if (!tracker.refreshDue() && Clock::now() - lastPost >= coalesce)
                    postLive();
            } else {
                postLive();   // a quiet moment: post what is still pending
            }
            if (tracker.refreshDue()) {
                // The refresh carries the updating layers. A failed one is a
                // watch error: the watch is dropped.
                auto live = tracker.liveLayers();
                if (!onRefreshDue(job, tracker.takeRefresh(), live))
                    return;
                posted = std::move(live);
            }
        }
        if (!lost || !onLostPosition(job))
            return;
    }
}

std::shared_ptr<ResultsOverlayService::Refresh> ResultsOverlayService::readRefresh(const WatchJob& job)
{
    auto refresh = std::make_shared<Refresh>();
    refresh->source = job.sourceFactory ? job.sourceFactory() : nullptr;
    if (!refresh->source)
        throw core::ResultsError("cannot open results");
    refresh->layers = refresh->source->layers();
    refresh->scanFactory = refresh->source->sibling();
    return refresh;
}

bool ResultsOverlayService::onRefreshDue(WatchJob& job, core::ResultsRefreshRequest request,
                                         std::vector<core::ResultsLayerLive> live)
{
    if (!currentAttach(job.attachGeneration))
        return false;   // detached or re-attached: the loop stops
    std::shared_ptr<Refresh> refresh;
    try {
        refresh = readRefresh(job);
    } catch (...) {
        // Deliberately every exception, handled as a watch error: the old
        // layers keep serving and the caller drops the watch.
        postUnavailable(job.attachGeneration, currentErrorMessage());
        return false;
    }
    refresh->request = std::move(request);
    refresh->live = std::move(live);
    postWatch(job.attachGeneration, [this, refresh] { applyRefresh(*refresh); });
    return true;
}

bool ResultsOverlayService::onLostPosition(WatchJob& job)
{
    if (!currentAttach(job.attachGeneration))
        return false;
    try {
        auto refresh = readRefresh(job);
        // A full source's watcher(): the new watch resumes where the new layer list was read.
        core::WatchFactory watcher = refresh->source->watcher();
        if (!watcher)
            throw core::ResultsError("cannot watch results");
        std::vector<std::string> seed;
        for (const auto& layer : refresh->layers) {
            refresh->request.forcedLayers.push_back(layer.name);
            if (layer.stageState == "running") {
                seed.push_back(layer.name);
                refresh->live.push_back({layer.name, std::nullopt});
            }
        }
        std::sort(refresh->request.forcedLayers.begin(), refresh->request.forcedLayers.end());
        refresh->request.forcedLayers.erase(
            std::unique(refresh->request.forcedLayers.begin(), refresh->request.forcedLayers.end()),
            refresh->request.forcedLayers.end());
        refresh->request.reason = kLostPositionReason;
        postWatch(job.attachGeneration, [this, refresh] { applyRefresh(*refresh); });
        job.watchFactory = std::move(watcher);
        job.seed = std::move(seed);
        return true;
    } catch (...) {
        postUnavailable(job.attachGeneration, currentErrorMessage());
        return false;
    }
}

void ResultsOverlayService::applyLive(const std::vector<core::ResultsLayerLive>& live)
{
    for (std::size_t l = 0; l < m_data.size(); ++l) {
        const auto it = std::find_if(live.begin(), live.end(),
                                     [&](const core::ResultsLayerLive& x) { return x.layer == m_layers[l].name; });
        auto& state = m_data[l].state;
        const bool nowUpdating = it != live.end();
        if (nowUpdating && !state.updating && m_selectedObject
            && m_selectedObject->layer == static_cast<int>(l)) {
            m_selectionSuspended = true;   // its details may no longer hold
            m_selectedDetails.reset();
        }
        state.updating = nowUpdating;
        state.written = nowUpdating ? it->written : std::nullopt;
    }
    notifyChanged();
}

void ResultsOverlayService::applyRefresh(Refresh& refresh)
{
    if (!m_attached)
        return;
    std::vector<bool> unfinished(m_data.size());
    for (std::size_t l = 0; l < m_data.size(); ++l)
        unfinished[l] = m_data[l].state.scanQueued && !m_data[l].state.grid;
    auto plan = core::planResultsRefresh(m_layers, refresh.layers, refresh.request.forcedLayers, unfinished);
    // A layer still updating carries by name whatever its counts or the forced
    // list say: mid-run they mean nothing, it keeps showing the objects it held,
    // and its own completion forces it later.
    for (std::size_t n = 0; n < refresh.layers.size(); ++n) {
        const auto& name = refresh.layers[n].name;
        if (!std::any_of(refresh.live.begin(), refresh.live.end(),
                         [&](const core::ResultsLayerLive& x) { return x.layer == name; }))
            continue;
        const auto old = std::find_if(m_layers.begin(), m_layers.end(),
                                      [&](const core::ResultLayerInfo& x) { return x.name == name; });
        if (old != m_layers.end()) {
            plan[n].carry = true;
            plan[n].carryFrom = static_cast<int>(old - m_layers.begin());
        }
    }
    // Counts and the stage badge are on the rows too: a count-only change or a
    // layer turning stale or failed must rebuild them as well.
    const bool rowsChanged = core::resultLayerRowsChanged(m_layers, refresh.layers);
    const std::optional<core::ResultObject> selected = remapSelection(refresh.layers);
    const std::optional<std::string> selectedId = m_selectedId;

    // A new query generation: the old source's queries, details and scans stop.
    // The attach generation stays, so the watch goes on.
    {
        std::lock_guard<std::mutex> lock(m_postMutex);
        ++m_generation;
    }
    {
        std::lock_guard<std::mutex> lock(m_queryMutex);
        m_queryJob.reset();
        m_detailsJob.reset();
    }

    // A carried layer moves its answer, overview grid and view to its new
    // index; any other layer starts afresh, with its view by name.
    std::vector<LayerData> data(refresh.layers.size());
    std::vector<core::ResultsLayerView> views(refresh.layers.size());
    std::vector<bool> carried(refresh.layers.size(), false);
    std::vector<bool> taken(m_data.size(), false);
    std::vector<int> refreshed;
    for (std::size_t n = 0; n < refresh.layers.size(); ++n) {
        const auto& name = refresh.layers[n].name;
        const auto from = static_cast<std::size_t>(plan[n].carryFrom);
        if (plan[n].carry && from < m_data.size() && !taken[from]) {
            taken[from] = true;
            carried[n] = true;
            data[n] = std::move(m_data[from]);
            for (auto& object : data[n].state.objects)
                object.layer = static_cast<int>(n);
            views[n] = m_views[from];
        } else {
            views[n] = viewByName(name);
            refreshed.push_back(static_cast<int>(n));
        }
        views[n].layerName = name;
        const auto live = std::find_if(refresh.live.begin(), refresh.live.end(),
                                       [&](const core::ResultsLayerLive& x) { return x.layer == name; });
        auto& state = data[n].state;
        state.updating = live != refresh.live.end();
        state.written = state.updating ? live->written : std::nullopt;
    }

    m_source = std::move(refresh.source);
    m_scanFactory = std::move(refresh.scanFactory);
    m_layers = std::move(refresh.layers);
    m_views = std::move(views);
    m_data = std::move(data);
    m_liveState = LiveState::Watching;   // a refresh comes from a running watch
    m_liveReason.clear();
    for (std::size_t l = 0; l < m_data.size(); ++l)
        refreshMode(static_cast<int>(l));

    restoreSelection(selectedId, selected);

    std::vector<int> scans;
    for (const int layer : refreshed)
        if (m_layers[static_cast<std::size_t>(layer)].objectCount > core::kResultsDrawBudget)
            scans.push_back(layer);
    startScans(scans);

    if (m_lastView) {
        // A carried layer keeps an answer that serves the last view; one whose
        // query the new generation cancelled is asked again with the refreshed.
        const core::Rect<double> view = *m_lastView;
        std::vector<int> query = refreshed;
        for (std::size_t l = 0; l < m_data.size(); ++l) {
            const auto& d = m_data[l];
            const bool serves = d.hasAnswer && d.covered
                && (d.overBudget ? sameRect(view, *d.covered) : inside(view, *d.covered));
            if (carried[l] && !serves)
                query.push_back(static_cast<int>(l));
        }
        issueQuery(view, query);
        // Every visible layer not updating now answers the last view, or is
        // being asked for it, as after a full query of it.
        m_lastGrown = grown(view);
        m_lastQueried = view;
    }

    if (rowsChanged && m_onLayersChanged)
        m_onLayersChanged();
    if (m_onRefreshed)
        m_onRefreshed(refreshed, refresh.request.reason);
    notifyChanged();
}

void ResultsOverlayService::endUpdating()
{
    bool any = false;
    for (auto& data : m_data) {
        any = any || data.state.updating;
        data.state.updating = false;
        data.state.written.reset();
    }
    if (m_selectionSuspended) {
        m_selectionSuspended = false;
        if (m_selectedId)
            requestDetails(*m_selectedId);   // no details back means the object is gone
    }
    if (any) {
        m_settingsChanged = true;   // the skipped layers hold no answer for the last view
        if (m_lastView)
            issueQuery(*m_lastView);
    }
}

bool ResultsOverlayService::updating(std::size_t layer) const
{
    return layer < m_data.size() && m_data[layer].state.updating;
}

ResultsOverlayService::LiveState ResultsOverlayService::liveState() const
{
    return m_liveState;
}

const std::string& ResultsOverlayService::liveUnavailableReason() const
{
    return m_liveReason;
}

// ---------------------------------------------------------------- posting

bool ResultsOverlayService::current(uint64_t generation) const
{
    return !m_stopping && m_generation == generation;
}

bool ResultsOverlayService::currentAttach(uint64_t attachGeneration) const
{
    return !m_stopping && m_attachGeneration == attachGeneration;
}

void ResultsOverlayService::post(uint64_t generation, std::function<void()> apply)
{
    postGated(&ResultsOverlayService::m_generation, generation, std::move(apply));
}

void ResultsOverlayService::postGated(std::atomic<uint64_t> ResultsOverlayService::*counter, uint64_t generation,
                                      std::function<void()> apply)
{
    // Under the mutex that generation bumps and the destructor's m_life reset
    // take: once detach() returns, no task of an older generation is posted,
    // and m_life is never copied while it is being reset.
    std::lock_guard<std::mutex> lock(m_postMutex);
    if (m_stopping || this->*counter != generation)
        return;
    std::weak_ptr<int> life = m_life;
    m_post([this, counter, life, generation, apply = std::move(apply)] {
        if (life.expired() || this->*counter != generation)
            return;
        apply();
    });
}

void ResultsOverlayService::postWatch(uint64_t attachGeneration, std::function<void()> apply)
{
    postGated(&ResultsOverlayService::m_attachGeneration, attachGeneration, std::move(apply));
}

void ResultsOverlayService::postUnavailable(uint64_t attachGeneration, const std::string& message)
{
    postWatch(attachGeneration, [this, message] {
        m_liveState = LiveState::Unavailable;
        m_liveReason = message;
        endUpdating();   // nothing would ever end an update now
        notifyChanged();
    });
}

void ResultsOverlayService::postError(uint64_t generation, const std::string& message)
{
    post(generation, [this, message] {
        detach();
        if (m_onError)
            m_onError(message);
        notifyChanged();
    });
}

void ResultsOverlayService::notifyChanged()
{
    if (m_onChanged)
        m_onChanged();
}

// ---------------------------------------------------------------- layers

const ResultsOverlayService::LayerState& ResultsOverlayService::layerState(int layer) const
{
    if (layer < 0 || static_cast<std::size_t>(layer) >= m_data.size())
        return kNoLayerState;
    return m_data[static_cast<std::size_t>(layer)].state;
}

void ResultsOverlayService::refreshMode(int layer)
{
    const auto l = static_cast<std::size_t>(layer);
    auto& data = m_data[l];
    if (!m_views[l].visible || !data.hasAnswer)
        data.state.mode = LayerMode::Hidden;
    else if (!data.overBudget)
        data.state.mode = LayerMode::Outlines;
    else if (data.state.grid)
        data.state.mode = LayerMode::Overview;
    else
        data.state.mode = LayerMode::BuildingOverview;   // also a layer too small to be scanned
}

void ResultsOverlayService::setLayerView(int layer, const core::ResultsLayerView& view)
{
    if (layer < 0 || static_cast<std::size_t>(layer) >= m_views.size())
        return;
    const auto l = static_cast<std::size_t>(layer);
    const bool wasVisible = m_views[l].visible;
    m_views[l] = view;
    m_views[l].layerName = m_layers[l].name;

    if (wasVisible && !view.visible) {
        auto& data = m_data[l];
        data.hasAnswer = false;
        data.overBudget = false;
        data.covered.reset();
        data.state.objects.clear();
        data.state.inView = 0;
    }
    refreshMode(layer);
    clearSelectionIfHidden();

    if (!wasVisible && view.visible) {
        m_settingsChanged = true;
        if (m_lastView)
            issueQuery(*m_lastView);
    }
}

const core::ResultsLayerView& ResultsOverlayService::layerView(int layer) const
{
    if (layer < 0 || static_cast<std::size_t>(layer) >= m_views.size())
        return kNoLayerView;
    return m_views[static_cast<std::size_t>(layer)];
}

bool ResultsOverlayService::objectVisible(const core::ResultObject& object) const
{
    if (object.layer < 0 || static_cast<std::size_t>(object.layer) >= m_views.size())
        return false;
    const auto l = static_cast<std::size_t>(object.layer);
    const auto& view = m_views[l];
    if (!view.visible)
        return false;
    if (object.classes.empty())
        return !contains(view.hiddenClasses, kUnclassifiedName);
    const auto& classes = m_layers[l].classes;
    for (const int c : object.classes) {
        if (c < 0 || static_cast<std::size_t>(c) >= classes.size())
            return true;   // a class the legend does not list cannot be hidden
        if (!contains(view.hiddenClasses, classes[static_cast<std::size_t>(c)].name))
            return true;
    }
    return false;
}

void ResultsOverlayService::setClassColourOverrides(std::map<std::string, core::Color> byFoldedName)
{
    m_classOverrides = std::move(byFoldedName);
}

std::vector<core::Color> ResultsOverlayService::classColours(int layer) const
{
    std::vector<core::Color> colours;
    if (layer < 0 || static_cast<std::size_t>(layer) >= m_layers.size())
        return colours;
    const auto& classes = m_layers[static_cast<std::size_t>(layer)].classes;
    colours.reserve(classes.size());
    for (std::size_t i = 0; i < classes.size(); ++i)
        colours.push_back(core::resultClassColour(classes[i].name, static_cast<int>(i), m_classOverrides));
    return colours;
}

core::Color ResultsOverlayService::layerColour(int layer) const
{
    if (layer >= 0 && static_cast<std::size_t>(layer) < m_views.size()) {
        const auto& colour = m_views[static_cast<std::size_t>(layer)].colour;
        if (colour)
            return *colour;
    }
    return core::resultLayerColour(layer);
}

// ---------------------------------------------------------------- selection

std::optional<std::string> ResultsOverlayService::selectAt(core::PointF slidePoint)
{
    bool hitUpdating = false;
    for (int layer = static_cast<int>(m_data.size()) - 1; layer >= 0; --layer) {
        const auto& state = m_data[static_cast<std::size_t>(layer)].state;
        if (state.mode != LayerMode::Outlines)
            continue;
        for (auto it = state.objects.rbegin(); it != state.objects.rend(); ++it) {
            if (!objectVisible(*it) || !core::resultContains(*it, slidePoint))
                continue;
            if (state.updating) {
                hitUpdating = true;   // not selectable while rewritten; look below it
                break;
            }
            m_selectedId = it->id;
            m_selectedObject = *it;
            m_selectedDetails.reset();
            m_selectionSuspended = false;
            requestDetails(it->id);
            return m_selectedId;
        }
    }
    if (!hitUpdating)
        clearSelection();
    return std::nullopt;
}

void ResultsOverlayService::clearSelection()
{
    m_selectedId.reset();
    m_selectedObject.reset();
    m_selectedDetails.reset();
    m_selectionSuspended = false;
}

std::optional<core::ResultObject>
ResultsOverlayService::remapSelection(const std::vector<core::ResultLayerInfo>& newLayers) const
{
    if (!m_selectedObject)
        return std::nullopt;
    core::ResultObject selected = *m_selectedObject;
    const auto oldLayer = static_cast<std::size_t>(selected.layer);
    if (selected.layer < 0 || oldLayer >= m_layers.size())
        return std::nullopt;
    std::vector<std::string> classNames;
    for (const int c : selected.classes)
        if (c >= 0 && static_cast<std::size_t>(c) < m_layers[oldLayer].classes.size())
            classNames.push_back(m_layers[oldLayer].classes[static_cast<std::size_t>(c)].name);
    selected.classes.clear();
    for (std::size_t i = 0; i < newLayers.size(); ++i) {
        if (newLayers[i].name != m_layers[oldLayer].name)
            continue;
        selected.layer = static_cast<int>(i);
        for (const auto& name : classNames)
            for (std::size_t c = 0; c < newLayers[i].classes.size(); ++c)
                if (newLayers[i].classes[c].name == name)
                    selected.classes.push_back(static_cast<int>(c));
        return selected;
    }
    return std::nullopt;
}

void ResultsOverlayService::restoreSelection(const std::optional<std::string>& id,
                                             const std::optional<core::ResultObject>& object)
{
    clearSelection();
    if (!id || !object)
        return;
    m_selectedId = id;
    m_selectedObject = object;
    clearSelectionIfHidden();
    if (!m_selectedId)
        return;
    if (updating(static_cast<std::size_t>(object->layer)))
        m_selectionSuspended = true;
    else
        requestDetails(*m_selectedId);   // no details back means the object is gone
}

void ResultsOverlayService::clearSelectionIfHidden()
{
    if (m_selectedObject && !objectVisible(*m_selectedObject))
        clearSelection();
}

const std::optional<std::string>& ResultsOverlayService::selectedId() const
{
    return m_selectedId;
}

const std::optional<core::ResultDetails>& ResultsOverlayService::selectedDetails() const
{
    return m_selectionSuspended ? kNoDetails : m_selectedDetails;
}

bool ResultsOverlayService::selectionSuspended() const
{
    return m_selectionSuspended;
}

void ResultsOverlayService::setOnChanged(std::function<void()> callback)
{
    m_onChanged = std::move(callback);
}

void ResultsOverlayService::setOnError(std::function<void(const std::string&)> callback)
{
    m_onError = std::move(callback);
}

void ResultsOverlayService::setOnLayersChanged(std::function<void()> callback)
{
    m_onLayersChanged = std::move(callback);
}

void ResultsOverlayService::setOnRefreshed(
    std::function<void(const std::vector<int>& refreshedLayers, const std::string& reason)> callback)
{
    m_onRefreshed = std::move(callback);
}

} // namespace slideio::viewer::app
