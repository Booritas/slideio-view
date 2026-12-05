#pragma once

#include "slideio/viewer/core/OverviewGrid.h"
#include "slideio/viewer/core/ResultsAttachment.h"
#include "slideio/viewer/core/ResultsChangeTracker.h"
#include "slideio/viewer/core/ResultsSource.h"
#include "slideio/viewer/core/ResultsWatch.h"
#include "slideio/viewer/core/Types.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace slideio::viewer::app
{

/// Owns an attached processing-results source and what the viewport draws
/// from it. Qt-free: two worker threads (queries + details, overview scans)
/// hand their results to the UI thread through the Poster.
///
/// Every public member is called on the UI thread, and every posted task runs
/// there. The only store reads on the UI thread are the layer metadata reads in
/// attach() and reload(); queries and details run on the query thread through
/// the source attach() opened, scans on the scan thread through a second
/// source: the first source's sibling() when it offers one, else the factory.
/// Each posted task carries the attach generation it was made for and does nothing once detach(), reload(), attach() or the
/// destructor has run since. The Poster must queue the task, never run it
/// synchronously, and must not call back into the service.
///
/// A third worker thread watches the store's event journal when the source
/// attach() or reload() opened offers a watcher(). It opens the watch on its
/// own thread, waits in next() at most kWatchWaitMs at a time, feeds every
/// event to a core::ResultsChangeTracker it owns, and posts the updating
/// layers at most once per kLiveCoalesceMs. Its job and its posts are gated by
/// a second counter, bumped by attach(), reload() and detach() only, so a
/// refresh that renews the query generation does not stop the watch. A layer
/// that is updating is not queried: its held objects stay, recounted as the
/// view moves, and a selection on it is suspended until it stops updating.
///
/// When the tracker says a refresh is due (a stage finished, the layer list
/// changed), the watch thread opens a new source and reads its layers, then
/// posts the refresh; no live update is posted while one is due, so a finished
/// layer stays dimmed until its refresh lands. On the UI thread a layer whose
/// name and counts are unchanged and whose scan had finished keeps its answer,
/// view and overview grid, and so does a layer still updating, by name alone,
/// since its counts mean nothing mid-run; every other layer starts afresh, is
/// scanned when over budget and is queried over the last view. A layer running
/// at attach or after a lost position is seeded without a stage name, and ends
/// when a completion or failure names it. The refresh renews the query generation
/// only, so the watch goes on. A lost journal position refreshes every layer
/// and watches the new source. A refresh that cannot read the store is a watch
/// error: the watch is dropped, it reads Unavailable, and the old layers keep
/// serving.
class ResultsOverlayService
{
public:
    using Poster = std::function<void(std::function<void()>)>;
    using SourceFactory = std::function<std::unique_ptr<core::ResultsSource>()>;

    /// The name hiddenClasses uses for a layer's "Unclassified" legend row.
    static constexpr const char* kUnclassifiedName = "";

    /// A factory whose first call returns `opened` -- a source the caller has
    /// already opened, to read its provenance -- and whose later calls call
    /// `open`. So an attach opens the store once. Safe to call on any thread.
    static SourceFactory reuseFirst(std::unique_ptr<core::ResultsSource> opened, SourceFactory open);

    explicit ResultsOverlayService(Poster post);
    ~ResultsOverlayService();

    ResultsOverlayService(const ResultsOverlayService&) = delete;
    ResultsOverlayService& operator=(const ResultsOverlayService&) = delete;

    /// Opens a source, reads its layers on the calling thread and starts the
    /// overview scans. Detaches first when attached. Throws core::ResultsError
    /// (left detached) when the source cannot be opened or read.
    void attach(SourceFactory factory, const core::Rect<double>& sceneRect);
    void detach();
    /// Re-reads layers through a new source, keeps layer views by name,
    /// restarts scans and re-queries the last view. On a ResultsError it
    /// detaches and rethrows.
    void reload();
    bool attached() const;
    const std::vector<core::ResultLayerInfo>& layers() const;

    /// Latest request wins. Each visible layer is queried over the view grown
    /// by half its size on every side; a layer over budget there is queried
    /// again over the view itself, and that answer decides its mode and count.
    /// A layer whose last answer was over budget is queried over the view
    /// first, and over the grown rectangle only when the view is within budget
    /// (keeping the view's answer when the grown one is over budget). An
    /// answer that arrives after the view moved on is applied, then the latest
    /// view is followed: recounted, or queried when the answers cannot serve it.
    /// Does nothing when detached or no layer is visible. Reuses the last
    /// answers -- recounting inView over the new view -- when no setting
    /// changed and either the view is the last one queried, or it lies inside
    /// every rectangle the visible layers' objects cover, no visible layer was
    /// over budget, and its size is within kZoomRequeryFactor of the last
    /// queried view's.
    void requestView(const core::Rect<double>& visibleSlideRect);

    /// A view whose width or height differs from the last queried view's by
    /// more than this factor is a zoom, and is queried again.
    static constexpr double kZoomRequeryFactor = 1.25;

    /// Off: the source offers no watch. Unavailable: the watch could not be
    /// opened or failed; the overlay stays attached and keeps answering.
    enum class LiveState { Off, Watching, Unavailable };
    [[nodiscard]] LiveState liveState() const;
    /// The watch error's message while Unavailable, else empty.
    [[nodiscard]] const std::string& liveUnavailableReason() const;

    /// The watch thread waits in next() at most this long, so it notices a
    /// detach or the destructor within it.
    static constexpr int kWatchWaitMs = 250;
    /// Updating layers are posted at most once per this interval; a change
    /// still pending when next() times out is posted then.
    static constexpr int kLiveCoalesceMs = 250;
    /// The reason a refresh after a lost journal position is given.
    static constexpr const char* kLostPositionReason = "journal position lost";

    enum class LayerMode { Hidden, Outlines, Overview, BuildingOverview };
    struct LayerState
    {
        LayerMode mode = LayerMode::Hidden;
        int64_t inView = 0;   ///< objects intersecting the visible rectangle
        double scanFraction = 0.0;
        std::vector<core::ResultObject> objects;
        std::shared_ptr<const core::OverviewGrid> grid;
        /// An overview scan of this layer was queued at attach or reload (its
        /// object count was over budget). False: BuildingOverview never ends
        /// until a Reload.
        bool scanQueued = false;
        /// A running stage is writing this layer: it is not queried, and its
        /// held objects are what is drawn.
        bool updating = false;
        /// Objects written to it by the running stages so far, when known.
        std::optional<int64_t> written;
    };
    const LayerState& layerState(int layer) const;

    void setLayerView(int layer, const core::ResultsLayerView& view);
    const core::ResultsLayerView& layerView(int layer) const;
    /// The object's layer is visible and any of its classes is visible, or it
    /// has none and Unclassified is visible.
    bool objectVisible(const core::ResultObject& object) const;

    /// Overrides keyed by core::caseFoldKey of the class name.
    void setClassColourOverrides(std::map<std::string, core::Color> byFoldedName);
    /// The colour of each class of `layer`, in legend order.
    std::vector<core::Color> classColours(int layer) const;
    /// The layer view's colour when set, else core::resultLayerColour(layer).
    core::Color layerColour(int layer) const;

    /// Hit-tests the visible Outlines layers, highest index first; within a
    /// layer the last visible object containing the point wins. Requests its
    /// details on the query thread. Updating layers are skipped: a point that
    /// hits only objects of updating layers changes nothing and returns
    /// nullopt. Any other miss clears the selection.
    std::optional<std::string> selectAt(core::PointF slidePoint);
    void clearSelection();
    const std::optional<std::string>& selectedId() const;
    /// Empty while the selection is suspended.
    const std::optional<core::ResultDetails>& selectedDetails() const;
    /// The selected object's layer became updating: selectedId() still names
    /// it, its details are dropped.
    [[nodiscard]] bool selectionSuspended() const;

    /// Called on the UI thread after each applied posted update.
    void setOnChanged(std::function<void()> callback);
    /// A source error on a worker: posted; the service detaches, then calls it.
    void setOnError(std::function<void(const std::string&)> callback);
    /// After a refresh, when the layer list, a legend, or a layer's counts or
    /// stage state changed: anything the Results tab's rows show.
    void setOnLayersChanged(std::function<void()> callback);
    /// After each applied refresh, with the indices into layers() it refreshed
    /// and why it ran: the tracker's reasons, or "journal position lost".
    void setOnRefreshed(
        std::function<void(const std::vector<int>& refreshedLayers, const std::string& reason)> callback);

private:
    struct QueryJob
    {
        uint64_t generation = 0;
        std::shared_ptr<core::ResultsSource> source;
        core::Rect<double> rect;   ///< the view grown
        core::Rect<double> view;   ///< the visible rectangle
        std::vector<int> layers;
        /// Per entry of `layers`: its last answer was over budget, so the view
        /// is queried first and the grown rectangle only when the view is
        /// within budget.
        std::vector<bool> viewFirst;
    };
    struct DetailsJob
    {
        uint64_t generation = 0;
        std::shared_ptr<core::ResultsSource> source;
        std::string objectId;
    };
    struct ScanLayer
    {
        int layer = 0;
        std::vector<int64_t> classCounts;
    };
    struct ScanJob
    {
        uint64_t generation = 0;
        SourceFactory factory;
        core::Rect<double> sceneRect;
        std::vector<ScanLayer> layers;   ///< largest first
    };
    struct WatchJob
    {
        uint64_t attachGeneration = 0;
        core::WatchFactory watchFactory;
        SourceFactory sourceFactory;      ///< opens a full source on the store
        std::vector<std::string> seed;    ///< layers whose stage was running at attach or reload
    };
    /// What the watch thread read for a refresh, posted to applyRefresh().
    struct Refresh
    {
        std::shared_ptr<core::ResultsSource> source;   ///< a full source, from the job's sourceFactory
        std::vector<core::ResultLayerInfo> layers;
        SourceFactory scanFactory;                     ///< the source's sibling()
        core::ResultsRefreshRequest request;
        std::vector<core::ResultsLayerLive> live;      ///< the layers updating when it was read
    };
    struct LayerData
    {
        LayerState state;
        bool hasAnswer = false;
        bool overBudget = false;
        /// The rectangle the answer's objects cover: the grown rectangle, or
        /// the view when the grown one was over budget.
        std::optional<core::Rect<double>> covered;
    };

    void queryLoop();
    void scanLoop();
    void runScan(const ScanJob& job);
    void watchLoop();
    void runWatch(WatchJob& job);
    /// The tracker has a refresh due: reads the store and posts applyRefresh().
    /// Called on the watch thread. False when the attachment is stale, or the
    /// read failed and Unavailable was posted; the caller then drops the watch.
    bool onRefreshDue(WatchJob& job, core::ResultsRefreshRequest request, std::vector<core::ResultsLayerLive> live);
    /// The journal no longer holds the watch's position: posts a refresh of
    /// every layer and renews `job` to watch the refreshed source. Called on
    /// the watch thread. False when the watch is dropped (Unavailable posted).
    bool onLostPosition(WatchJob& job);
    /// Opens a full source through the job's factory and reads what a refresh
    /// needs from it. Called on the watch thread; throws what the source throws.
    std::shared_ptr<Refresh> readRefresh(const WatchJob& job);
    bool current(uint64_t generation) const;
    bool currentAttach(uint64_t attachGeneration) const;
    /// Posts `apply` to the UI thread unless `generation` is stale.
    void post(uint64_t generation, std::function<void()> apply);
    void postError(uint64_t generation, const std::string& message);
    /// Posts `apply` to the UI thread unless `attachGeneration` is stale.
    void postWatch(uint64_t attachGeneration, std::function<void()> apply);
    /// post() and postWatch(): posts `apply` unless `counter` has moved on from `generation`.
    void postGated(std::atomic<uint64_t> ResultsOverlayService::*counter, uint64_t generation,
                   std::function<void()> apply);
    void postUnavailable(uint64_t attachGeneration, const std::string& message);

    void startGeneration(std::shared_ptr<core::ResultsSource> source, std::vector<core::ResultLayerInfo> layers,
                         SourceFactory scanFactory);
    /// The current view of the layer called `name`, else the default view;
    /// its layerName is `name` either way.
    core::ResultsLayerView viewByName(const std::string& name) const;
    /// Bumps the attach generation and starts a watch job when `watcher` is
    /// not empty; marks the layers whose stage is running as updating.
    void startWatch(core::WatchFactory watcher);
    /// Applies the updating layers the watch thread posted.
    void applyLive(const std::vector<core::ResultsLayerLive>& live);
    /// Replaces the source and the layer list, keeping each layer
    /// core::planResultsRefresh carries and starting the others afresh.
    void applyRefresh(Refresh& refresh);
    /// The selected object with its layer and classes found again by name in
    /// `newLayers`; empty when nothing is selected or its layer is gone.
    std::optional<core::ResultObject> remapSelection(const std::vector<core::ResultLayerInfo>& newLayers) const;
    /// Selects `object` again after the layers were replaced: suspended when
    /// its layer is updating, else its details are asked for again.
    void restoreSelection(const std::optional<std::string>& id, const std::optional<core::ResultObject>& object);
    /// The watch is gone: no layer is updating any more, a suspended
    /// selection asks for its details again, and the last view is queried
    /// for the layers that were skipped.
    void endUpdating();
    bool updating(std::size_t layer) const;
    bool canReuse(const core::Rect<double>& view) const;
    /// Reuses the last answers for `view` when canReuse, else queries it and
    /// recounts the updating layers' held objects over it.
    /// True when a count changed; the caller notifies.
    bool followView(const core::Rect<double>& view);
    /// True when a count changed. Does not notify.
    bool recountInView(const core::Rect<double>& view, bool updatingOnly = false);
    /// Queries `view` for the visible layers that are not updating; only those
    /// listed in `only` when given.
    void issueQuery(const core::Rect<double>& view, const std::optional<std::vector<int>>& only = std::nullopt);
    void requestDetails(const std::string& objectId);
    /// Every layer whose object count is over the draw budget, in index order.
    std::vector<int> overBudgetLayers() const;
    /// Replaces the scan job with one scanning `layers`, largest first.
    void startScans(const std::vector<int>& layers);
    void refreshMode(int layer);
    void clearSelectionIfHidden();
    void notifyChanged();

    Poster m_post;
    std::shared_ptr<int> m_life = std::make_shared<int>(0);  ///< posted tasks hold a weak_ptr

    // UI thread state.
    bool m_attached = false;
    SourceFactory m_factory;
    SourceFactory m_scanFactory;   ///< the source's sibling(); empty: scans use m_factory
    core::Rect<double> m_sceneRect;
    std::shared_ptr<core::ResultsSource> m_source;   ///< used by the query thread only
    std::vector<core::ResultLayerInfo> m_layers;
    std::vector<core::ResultsLayerView> m_views;
    std::vector<LayerData> m_data;
    std::map<std::string, core::Color> m_classOverrides;
    std::optional<core::Rect<double>> m_lastView;
    std::optional<core::Rect<double>> m_lastGrown;     ///< the grown rectangle last queried
    std::optional<core::Rect<double>> m_lastQueried;   ///< the view last queried
    bool m_settingsChanged = true;
    std::optional<std::string> m_selectedId;
    std::optional<core::ResultObject> m_selectedObject;
    std::optional<core::ResultDetails> m_selectedDetails;
    bool m_selectionSuspended = false;
    LiveState m_liveState = LiveState::Off;
    std::string m_liveReason;
    std::function<void()> m_onChanged;
    std::function<void(const std::string&)> m_onError;
    std::function<void()> m_onLayersChanged;
    std::function<void(const std::vector<int>&, const std::string&)> m_onRefreshed;

    // Shared with the workers.
    std::atomic<uint64_t> m_generation{0};
    /// Bumped by attach, reload and detach only; gates the watch and its posts.
    std::atomic<uint64_t> m_attachGeneration{0};
    std::atomic<bool> m_stopping{false};
    std::mutex m_postMutex;   ///< generation bumps and posts are serialised

    std::mutex m_queryMutex;
    std::condition_variable m_queryCv;
    std::optional<QueryJob> m_queryJob;
    std::optional<DetailsJob> m_detailsJob;

    std::mutex m_scanMutex;
    std::condition_variable m_scanCv;
    std::optional<ScanJob> m_scanJob;

    std::mutex m_watchMutex;
    std::condition_variable m_watchCv;
    std::optional<WatchJob> m_watchJob;

    std::thread m_queryThread;
    std::thread m_scanThread;
    std::thread m_watchThread;
};

} // namespace slideio::viewer::app
