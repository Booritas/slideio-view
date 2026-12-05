# Live Processing Results Refresh Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** The processing-results overlay refreshes itself when a processor stage completes, by watching the store's event journal, keeping untouched layers, the selection and the user's settings.

**Architecture:** Core gets a Qt-free event contract (`ResultsWatch`, `ResultsEvent`), a pure tracker that turns events into "layer updating / refresh due", and a pure refresh planner that decides which layers carry over. Infra implements the watch over the processor's `EventCursor` and fixes the layer list to count completed objects. The app service gains a third worker thread that waits on the watch, posts live updates, and on a due refresh reopens the store off the UI thread and posts a per-layer refresh. UI dims updating layers, shows the live badge and the updating lines, and MainWindow reports each refresh in the status bar.

**Tech Stack:** C++17, Qt 6 (ui only), Catch2 v3, `slideio-processor-data` at submodule pin `772f8629` (`storage/event_journal.hpp`), spdlog.

**Spec:** `docs/superpowers/specs/2026-12-05-processing-results-live-refresh-design.md`

## Global Constraints

- core stays Qt-free and processor-free; no processor type in any core, app or ui header. Only `src/infra/src/ProcessorWorkspaceSource.cpp` includes processor headers.
- The viewer never opens a store other than `OpenMode::ReadOnly` and never writes a workspace.
- No store access on the UI thread beyond the existing attach/reload metadata reads; the watch wait, the refresh's store open and layer read run on the watch thread.
- Constants, exactly: `kWatchWaitMs = 250`, `kLiveCoalesceMs = 250`, `kUpdatingOpacity = 0.5`.
- Text, exactly: `"updating… <n> objects written"` (n grouped with a thin space as `groupedCount` does), `"updating…"` with no count, `"live"`, `"Live updates off: <reason>. Use Reload."`, status bar `"Processing results updated: <layer> (<n> objects)[, …]"`.
- Stage-state badge priority: `"failed"` over `"running"` over `"stale"` over `""`.
- A refresh must not stop the watcher; attach, reload and detach must. The destructor joins all three worker threads.
- Build: `cmake --build build/build --config Release`; test: `ctest --test-dir build/build -C Release -R <suite> --output-on-failure`. Never run `app-tests`, `infra-tests` or `ui-tests` directly (CLAUDE.md); `core-tests` may be run as an executable.
- Every task ends with all four suites green. Commits are human-reviewed before push; push only on the owner's instruction.

## Review Focus

1. **A stage that completes between the source's `open()` and the watch's subscription** must still refresh: Task 4 test `WatcherStartsAtOpenPosition`.
2. **An `ObjectsAdded` for a layer the viewer has never listed** (a run declaring a new layer) must be tracked and the layer must appear after its stage completes: Task 1 test `ObjectsAddedForUnknownLayerIsTracked`, Task 6 test `NewLayerAppearsWithDefaultView`.
3. **A layer hidden while updating and shown again** must not be queried while it updates: Task 5 test `ShowingAnUpdatingLayerIssuesNoQuery`.
4. **A refresh posted for a workspace that was detached or replaced in the meantime** must be dropped: Task 6 test `RefreshOfStaleAttachIsDropped`.
5. **A watch factory that throws at attach** (journal unreadable) must leave the overlay attached with `LiveState::Unavailable`: Task 5 test `WatcherFactoryErrorLeavesAttached`.

---

### Task 1: Core event contract and `ResultsChangeTracker`

**Files:**
- Create: `src/core/include/slideio/viewer/core/ResultsWatch.h`
- Create: `src/core/include/slideio/viewer/core/ResultsChangeTracker.h`, `src/core/src/ResultsChangeTracker.cpp`
- Modify: `src/core/include/slideio/viewer/core/ResultsSource.h` (include `ResultsWatch.h`; add `ResultsLostPosition` after `ResultsError`; add `watcher()`)
- Modify: `src/core/CMakeLists.txt:38` (add `src/ResultsChangeTracker.cpp`), `tests/CMakeLists.txt:20` (add `core/ResultsChangeTrackerTest.cpp`)
- Test: `tests/core/ResultsChangeTrackerTest.cpp`

**Interfaces:**
- Produces, in `ResultsWatch.h` (namespace `slideio::viewer::core`, no dependency on `ResultsSource.h`):
  ```cpp
  enum class ResultsEventKind { LayerDeclared, LayerDropped, LabelAdded, ObjectsAdded, ObjectsAnnotated,
                                StageRunning, StageComplete, StageFailed, StageDiscarded, Other };
  struct ResultsEvent {
      ResultsEventKind kind = ResultsEventKind::Other;
      int64_t sequence = 0;
      std::string stage;               // name; empty when the kind carries none
      std::vector<std::string> layers; // names the event concerns
      int64_t objectCount = 0;         // ObjectsAdded / StageDiscarded
  };
  class ResultsWatch { public: virtual ~ResultsWatch() = default;
      virtual bool next(int timeoutMs, ResultsEvent& out) = 0; };
  using WatchFactory = std::function<std::unique_ptr<ResultsWatch>()>;
  ```
- Produces, in `ResultsSource.h`: `class ResultsLostPosition : public ResultsError { using ResultsError::ResultsError; };` and on `ResultsSource`: `virtual WatchFactory watcher() const { return {}; }`.
- Produces, in `ResultsChangeTracker.h`:
  ```cpp
  struct ResultsLayerLive { std::string layer; std::optional<int64_t> written; };   // a layer that is updating
  struct ResultsRefreshRequest { std::vector<std::string> forcedLayers; std::string reason; };
  class ResultsChangeTracker {
  public:
      void seedRunning(const std::string& stage, const std::vector<std::string>& layers); // no count
      void apply(const ResultsEvent& event);
      [[nodiscard]] bool refreshDue() const;
      ResultsRefreshRequest takeRefresh();                 // clears refreshDue
      [[nodiscard]] std::vector<ResultsLayerLive> liveLayers() const;  // every updating layer, name order
  };
  ```
  Rules (spec §7.3): `StageRunning` marks the stage running, touches its layers, written = 0. `ObjectsAdded` adds the layer to the stage's touched set and `objectCount` to its written count; a stage not seen running is created as running by it **(plan's call: a batch proves the stage runs)**. `ObjectsAnnotated` marks the stage touched-unknown (no layer). `StageDiscarded` and `Other` change nothing. `StageComplete`/`StageFailed`: refresh due, forced += the stage's touched layers, reason `"stage '<name>' complete"` / `"… failed"` (several merge: forced layers unioned, reasons joined with `"; "`), stage removed. `LayerDeclared`/`LayerDropped`/`LabelAdded`: refresh due, reason `"layer list changed"`. A layer is live while any running stage touches it; `written` is the sum of the counts of those stages that have one, absent when none has.

- [ ] **Step 1: Write the failing tests** in `tests/core/ResultsChangeTrackerTest.cpp`:
  - `RunningMarksItsLayersUpdating`: `StageRunning{stage "seg", layers {"nuclei"}}` → `liveLayers() == {{"nuclei", 0}}`, `refreshDue() == false`.
  - `ObjectsAddedAccumulatesAndAddsLayer`: after Running "seg" {"nuclei"}, `ObjectsAdded{"seg", {"vessels"}, 12}` then `{… 8}` → live has `nuclei` written 20 and `vessels` written 20 (the stage's count is shared by its layers).
  - `ObjectsAddedForUnknownLayerIsTracked`: no Running seen; `ObjectsAdded{"seg", {"new"}, 5}` → live `{{"new", 5}}`.
  - `CompleteForcesTouchedLayersAndEndsUpdating`: Running "seg" {"nuclei"}, ObjectsAdded "seg" {"vessels"} 3, `StageComplete{"seg"}` → `refreshDue()`, `takeRefresh().forcedLayers == {"nuclei","vessels"}` (sorted), reason `"stage 'seg' complete"`, `liveLayers()` empty, `refreshDue()` false after take.
  - `FailedBehavesLikeComplete` with reason `"stage 'seg' failed"`.
  - `TwoCompletionsMerge`: two stages complete → one request with both stages' layers and reason `"stage 'a' complete; stage 'b' complete"`.
  - `DeclaredDroppedLabelAddedForceNothing`: each of the three kinds → refreshDue, forcedLayers empty, reason `"layer list changed"`.
  - `OtherAndDiscardedChangeNothing`.
  - `LayerUnderTwoStagesStaysUpdatingUntilBoth`: Running a {"nuclei"}, Running b {"nuclei"}, Complete a → live still has nuclei; Complete b → empty.
  - `SeedRunningHasNoCount`: `seedRunning("seg", {"nuclei"})` → live `{{"nuclei", nullopt}}`; a later ObjectsAdded 4 → written 4.
- [ ] **Step 2: Run** `ctest --test-dir build/build -C Release -R core-tests` after `cmake --build build/build --config Release --target slideio-viewer-core-tests` — expected: build FAILS (headers missing).
- [ ] **Step 3: Implement** the header types, the `ResultsSource.h` additions and `ResultsChangeTracker` (a `std::map<std::string, Stage>` of running stages, each with `std::set<std::string> layers`, `std::optional<int64_t> written`; a pending `ResultsRefreshRequest`).
- [ ] **Step 4: Build and run** `core-tests` — expected: PASS.
- [ ] **Step 5: Commit** `feat(core): results watch contract and change tracker`.

### Task 2: Core refresh planner

**Files:**
- Create: `src/core/include/slideio/viewer/core/ResultsRefreshPlan.h`, `src/core/src/ResultsRefreshPlan.cpp`
- Modify: `src/core/CMakeLists.txt`, `tests/CMakeLists.txt`
- Test: `tests/core/ResultsRefreshPlanTest.cpp`

**Interfaces:**
- Produces:
  ```cpp
  struct ResultsRefreshStep { bool carry = false; int carryFrom = -1; };   // per NEW layer
  [[nodiscard]] std::vector<ResultsRefreshStep> planResultsRefresh(
      const std::vector<ResultLayerInfo>& oldLayers, const std::vector<ResultLayerInfo>& newLayers,
      const std::vector<std::string>& forcedLayers, const std::vector<bool>& oldScanUnfinished);
  [[nodiscard]] bool resultLayerListChanged(const std::vector<ResultLayerInfo>& oldLayers,
                                            const std::vector<ResultLayerInfo>& newLayers);
  ```
  A new layer carries from old index `i` when: same `name`; not in `forcedLayers`; equal `objectCount`, `unclassifiedCount` and `classes` (same length, each `name` and `objectCount` equal, same order); and `!oldScanUnfinished[i]`. `stageState` is ignored. `resultLayerListChanged` is true when the name sequences differ or any same-named layer's `classes` differ.

- [ ] **Step 1: Write the failing tests**: `UnchangedLayerCarriesWithOldIndex` (old {tissue, nuclei}, new {nuclei, tissue} → nuclei carries from 1, tissue from 0); `ForcedLayerRefreshes`; `ChangedCountRefreshes`; `ChangedClassCountRefreshes`; `UnfinishedScanRefreshes`; `NewNameRefreshes` (carryFrom −1); `VanishedNameIsAbsent` (result size == new size); `StageStateAloneStillCarries`; `ListChangedOnNewName`, `ListChangedOnClassChange`, `ListUnchangedOnCountOnly`.
- [ ] **Step 2: Run** core-tests — expected: build FAILS.
- [ ] **Step 3: Implement** both functions.
- [ ] **Step 4: Run** core-tests — expected: PASS.
- [ ] **Step 5: Commit** `feat(core): results refresh planner`.

### Task 3: Layer list counts completed objects; fixture gains run states

**Files:**
- Modify: `src/infra/src/ProcessorWorkspaceSource.cpp` (`Impl::readLayers`, `Impl::stageStateOf`)
- Modify: `src/infra/include/slideio/viewer/infra/ProcessorWorkspaceSource.h` (class comment: list rule)
- Modify: `tests/infra/support/ProcessorFixture.h`, `tests/infra/support/ProcessorFixture.cpp`
- Test: `tests/infra/ProcessorWorkspaceSourceTest.cpp`

**Interfaces:**
- Consumes: `sp::ObjectStore::count(ObjectQuery().layer(id))` (default visibility CompletedOnly), `sp::StageStateReader::status/isStale`, `sp::LayerRegistry::writerStageCount/writerStageAt`.
- Produces (fixture, all on the fixture's ReadWrite store):
  ```cpp
  void addNucleus(long long x, long long y);        // now: declare, addWrittenLayer, setStatus Running, emit, flush, Complete
  void setNucleiRunning(int inFlightObjects);        // a new stage "segment-nuclei-run-<k>" writing nuclei: Running, then n 10x10 squares at y = 900, x = 100 + 20i, flushed, left Running
  void completeRunningNucleiStage();                 // setStatus Complete on the stage setNucleiRunning made
  void failRunningNucleiStage();                     // discardStage, discardEdgesOfStage, discardAnnotationsOfStage, then setStatus Failed
  void rerunNucleiStage();                           // on "segment-nuclei": Running; discardStage (+edges, annotations); re-emit the 30 squares (same geometry, row 0 tumour); flush; Complete
  void addFailedLayer(const char* name);             // declares a semantic layer and a stage writing it, writes 5 squares, discards them and sets Failed
  void addEmptyLayer(const char* name);              // declares a semantic layer and a stage writing it, Pending, no objects
  long long newestSequence() const;                  // store.events().newestSequence()
  void truncateJournalBelow(long long sequence);     // store.events().truncateBelow(sequence)
  ```
- Produces (source): `ResultLayerInfo::objectCount` counts completed stages only; a layer is listed when that count > 0 or any writer stage is Running or Failed; `stageState` ∈ {"failed","running","stale",""} by that priority.

- [ ] **Step 1: Write the failing tests** in `ProcessorWorkspaceSourceTest.cpp`:
  - `RunningLayerIsListedWithCompletedCount`: `setNucleiRunning(10)`; `open()` → "nuclei" present, `objectCount == 30`, `stageState == "running"`; a query over the whole scene returns 30.
  - `FailedLayerStaysListed`: `addFailedLayer("vessels")` → "vessels" present, `objectCount == 0`, `stageState == "failed"`.
  - `EmptyWorkspaceListsNothing`: `addEmptyLayer("empty")` → no layer named "empty".
  - `FailedOutranksRunning`: `setNucleiRunning(1)`, `failRunningNucleiStage()` → a fresh `open()` reads nuclei `"failed"`; then `setNucleiRunning(1)` again (a second, running stage) → a fresh `open()` still reads `"failed"`.
  - Existing tests keep passing (`LayersAndClasses` counts are unchanged because every fixture stage is Complete).
- [ ] **Step 2: Run** `ctest … -R infra-tests` — expected: FAIL (fixture methods missing → build fails).
- [ ] **Step 3: Implement** the fixture methods and the `readLayers`/`stageStateOf` changes.
- [ ] **Step 4: Run** infra-tests — expected: PASS.
- [ ] **Step 5: Commit** `fix(infra): results layer list counts completed objects and keeps running or failed layers`.

### Task 4: The journal watch in infra

**Files:**
- Modify: `src/infra/src/ProcessorWorkspaceSource.cpp` (`Impl::journalPosition`, `open()` order, `watcher()`, a private `JournalWatch : core::ResultsWatch`, `toResultsEvent`)
- Modify: `src/infra/include/slideio/viewer/infra/ProcessorWorkspaceSource.h` (`watcher()` override)
- Test: `tests/infra/ProcessorWorkspaceSourceTest.cpp`

**Interfaces:**
- Consumes: `sp::EventJournal::newestSequence()`, `subscribe(int64_t)`, `sp::EventCursor::next(int32_t)`, `current()`, `sp::Event::kind/stage/layer/objectCount/stageStatus/sequence`, `sp::StageStateReader::name/writtenLayerCount/writtenLayerAt`, `sp::LayerRegistry::name`, `sp::InvalidArgumentError`, `sp::StoreFormatError`, `sp::IoError`.
- Produces: `core::WatchFactory ProcessorWorkspaceSource::watcher() const override;` The factory captures the directory and `journalPosition`; called on any thread it opens `<dir>/workspace.store` ReadOnly, subscribes at the position, and returns a watch whose `next` maps events as spec §7.2: `StageStateChanged` → `StageRunning`/`StageComplete`/`StageFailed` by `stageStatus()`, `Pending` → `Other`; `EdgesAsserted` and the raster kinds → `Other`; `layers`: the event's `layer()` name for `LayerDeclared`, `LayerDropped`, `ObjectsAdded`; the stage's written layers for `StageRunning/Complete/Failed/Discarded`; none otherwise; `stage`: `name(stage())` when valid. `sp::InvalidArgumentError` from `subscribe` or `next` → `core::ResultsLostPosition`; any other `std::exception` → `core::ResultsError` prefixed `"cannot watch the results store in <dir>: "`.
- `open()` reads `events().newestSequence()` **before** provenance and layers.

- [ ] **Step 1: Write the failing tests**:
  - `WatcherStartsAtOpenPosition`: `open()`; `fixture->addNucleus(500, 900)`; `auto watch = source->watcher()()`; collect events with `next(1000, e)` until false → kinds include `StageRunning`, `ObjectsAdded` (layers {"nuclei"}, objectCount 1), `StageComplete` (layers {"nuclei"}), in that order, every `stage == "segment-nuclei-extra-1"`.
  - `TimeoutReturnsFalse`: no writes → `next(50, e) == false`.
  - `RerunDiscardsThenRewrites`: watch created, then `rerunNucleiStage()` → kinds in order `StageRunning`, `StageDiscarded` (objectCount 30), one or more `ObjectsAdded` summing 30, `StageComplete`; every one `stage == "segment-nuclei"`, layers {"nuclei"}.
  - `LayerDeclaredNamesTheLayer`: `addEmptyLayer("later")` → an event `LayerDeclared` with layers {"later"}.
  - `TruncatedPositionIsLost`: watch created; `addNucleus`; `truncateJournalBelow(newestSequence() + 1)`; `next(100, e)` throws `core::ResultsLostPosition`.
  - `WatcherIsOfferedByDefault`: `source->watcher()` is non-empty.
- [ ] **Step 2: Run** infra-tests — expected: build FAILS (`watcher` not overridden / methods missing).
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run** infra-tests — expected: PASS.
- [ ] **Step 5: Commit** `feat(infra): watch the processor journal`.

### Task 5: Service watch thread, live updates, updating layers

**Files:**
- Modify: `src/app/include/slideio/viewer/app/ResultsOverlayService.h`, `src/app/src/ResultsOverlayService.cpp`
- Test: `tests/app/ResultsOverlayServiceTest.cpp` (FakeStore/FakeResultsSource gain a fake watch)

**Interfaces:**
- Consumes: Task 1 (`core::WatchFactory`, `ResultsEvent`, `ResultsChangeTracker`, `ResultsLostPosition`).
- Produces (public):
  ```cpp
  enum class LiveState { Off, Watching, Unavailable };
  [[nodiscard]] LiveState liveState() const;
  [[nodiscard]] const std::string& liveUnavailableReason() const;
  struct LayerState { …existing…; bool updating = false; std::optional<int64_t> written; };
  [[nodiscard]] bool selectionSuspended() const;
  static constexpr int kWatchWaitMs = 250;
  static constexpr int kLiveCoalesceMs = 250;
  ```
  Behaviour: `attach()`/`reload()` call `source->watcher()` after reading layers; empty → `Off`; a throwing factory call (made on the watch thread) → `Unavailable` with the message, overlay still attached. The watch thread runs a `WatchJob{attachGeneration, watchFactory, sourceFactory, seed}` where `seed` is every layer whose `stageState == "running"` (seeded into the tracker as stage `"<running at attach>"` with that layer). Loop: `next(kWatchWaitMs)`; on each event `tracker.apply`; post a live update (the tracker's `liveLayers()`) when at least `kLiveCoalesceMs` passed since the last one or on a timeout with a pending change; on `refreshDue()` hand the request to Task 6's refresh. Any `ResultsError` other than `ResultsLostPosition` → post `Unavailable(message)` and drop the watch. A second counter `m_attachGeneration`, bumped by attach, reload and detach only, gates the watch loop and its posts (`postWatch(attachGeneration, apply)`); `m_generation` keeps gating queries, scans and their posts.
  Live update applied on the UI thread: each layer's `updating` = named in the update, `written` from it; a layer becoming updating with the selection on it sets `m_selectionSuspended = true` and clears `m_selectedDetails`. While `updating`: `issueQuery` leaves the layer out of `job.layers`; `canReuse` skips it; `recountInView` still recounts its held objects; `selectAt` skips it; `setLayerView` showing it issues no query for it. `selectedDetails()` is empty while suspended; `selectedId()` still answers.

- [ ] **Step 1: Extend the fakes** in `ResultsOverlayServiceTest.cpp`: `FakeStore` gains `bool offerWatcher = false; std::string watchFactoryError; std::deque<core::ResultsEvent> events; std::condition_variable eventsCv; int watchesOpened = 0; std::atomic<int> watchesClosed{0};` and a helper `void push(core::ResultsEvent)`. `FakeWatch::next(timeoutMs, out)` pops the front event if any, else waits up to `timeoutMs` on `eventsCv`. `FakeResultsSource::watcher()` returns `{}` unless `offerWatcher`, else a factory that throws `core::ResultsError(watchFactoryError)` when set, else counts `watchesOpened` and returns a `FakeWatch` whose destructor increments `watchesClosed`. `FakeStore` also gains `Gate factoryGate`, passed by every source factory the tests build (Task 6's `RefreshOfStaleAttachIsDropped` closes it to hold a refresh's store open), and `std::vector<std::vector<core::ResultLayerInfo>> layersPerOpen` which, when non-empty, supplies the layer list for each successive factory call so a refresh can read a changed list.
- [ ] **Step 2: Write the failing tests**:
  - `NoWatcherReadsOff`: `offerWatcher == false` → after attach `liveState() == Off`.
  - `WatcherReadsWatching`: `offerWatcher` → `Watching` once `watchesOpened == 1` (drain posts).
  - `WatcherFactoryErrorLeavesAttached`: `watchFactoryError = "no journal"` → after draining, `attached() == true`, `liveState() == Unavailable`, `liveUnavailableReason() == "no journal"`.
  - `RunningStopsQueriesForItsLayerOnPan`: two layers; attach; request a view; drain; push `StageRunning{"seg", {layer 1 name}}`; drain; `layerState(1).updating == true`, `written == 0`; request a different view → the next query job's layers exclude 1 (the fake records `queries`: no entry for layer 1 after the running event); `layerState(1).inView` recounted from the held objects.
  - `ObjectsAddedCountsAreCoalesced`: push ten `ObjectsAdded` 100 each in a burst → `written == 1000`, and the poster's queue received fewer than ten live tasks.
  - `SelectionOnUpdatingLayerIsSuspended`: select an object of layer 1 (details answered); push Running for layer 1; drain → `selectionSuspended() == true`, `selectedId()` kept, `selectedDetails()` empty; `selectAt` on another object of layer 1 returns nullopt and keeps the suspended id.
  - `ShowingAnUpdatingLayerIssuesNoQuery`: hide layer 1, push Running for it, show it → no query for layer 1.
  - `DetachStopsWatcher`: attach with watcher, drain; `detach()`; `store->waitFor(watchesClosed == 1)` within 2 s.
  - `DestructorJoinsWatchThread`: destroy the service while the fake watch blocks in `next` → destructor returns within 2 s and `watchesClosed == 1`.
  - `WatchErrorMakesUnavailable`: a fake watch whose `next` throws `core::ResultsError("gone")` → `Unavailable`, reason `"gone"`, `attached() == true`, later queries still answered.
- [ ] **Step 3: Run** app-tests — expected: build FAILS.
- [ ] **Step 4: Implement** the header additions, the watch thread (`watchLoop`, `WatchJob`, `m_watchMutex`, `m_watchCv`, `m_watchJob`, `m_watchThread`, `m_attachGeneration`), `postWatch`, the live update apply, and the updating-layer rules in `issueQuery`, `canReuse`, `selectAt`, `setLayerView`. The destructor sets `m_stopping`, notifies the watch cv, and joins the watch thread after the other two.
- [ ] **Step 5: Run** app-tests — expected: PASS; then all four suites.
- [ ] **Step 6: Commit** `feat(app): results overlay watches the journal and marks updating layers`.

### Task 6: The refresh

**Files:**
- Modify: `src/app/include/slideio/viewer/app/ResultsOverlayService.h`, `src/app/src/ResultsOverlayService.cpp`
- Test: `tests/app/ResultsOverlayServiceTest.cpp`

**Interfaces:**
- Consumes: Task 2 (`core::planResultsRefresh`, `core::resultLayerListChanged`), Task 5.
- Produces (public):
  ```cpp
  void setOnLayersChanged(std::function<void()> callback);                 // the layer list or a legend changed
  void setOnRefreshed(std::function<void(const std::vector<int>& refreshedLayers)> callback); // indices into layers()
  ```
  On a due refresh the watch thread calls the job's `sourceFactory()`, reads `layers()` and `sibling()` on that thread, and posts `applyRefresh(source, layers, scanFactory, request, liveLayers)`. `applyRefresh` on the UI thread: `plan = planResultsRefresh(m_layers, layers, request.forcedLayers, unfinished)` with `unfinished[i] = m_data[i].state.scanQueued && !m_data[i].state.grid`; bump `m_generation` (cancels in-flight queries and scans); rebuild `m_data`/`m_views` in the new order — a carried layer moves its `LayerData` and view (its objects' `layer` index set to the new index), a refreshed layer gets fresh `LayerData` and its view by name or the default; `m_source`, `m_scanFactory`, `m_layers` replaced; `updating`/`written` from `liveLayers`; selection remapped by layer and class names as `reload()` does, `m_selectionSuspended = false`, details re-requested (none back clears it); `startScans(refreshedOverBudgetLayers)` (`startScans` takes the layer indices to scan; existing callers pass every over-budget layer); the last view queried for visible, non-updating layers that are refreshed or hold no answer (`issueQuery` gains an optional layer subset); `m_onLayersChanged` when `resultLayerListChanged(old, new)`; `m_onRefreshed(refreshed)`; `notifyChanged()`.
  A `ResultsLostPosition` from the watch: a refresh with every layer forced and reason `"journal position lost"`, and the watch is recreated from the new source's `watcher()`. A refresh whose source open or layer read throws → `Unavailable(message)`, old generation untouched. A refresh posted under a stale `m_attachGeneration` does nothing.

- [ ] **Step 1: Write the failing tests**:
  - `CompleteRefreshesOnlyItsLayer`: two over-budget layers with finished grids (drain scans); the fake's layers for the next factory call change layer 0's `objectCount`; push Running {layer 0}, Complete → after draining: `layerState(1).grid` is the same `shared_ptr` as before, `scans` recorded no new scan of layer 1, one new scan of layer 0, `layerState(0).updating == false`.
  - `NewLayerAppearsWithDefaultView`: the next factory answer adds a third layer; push `LayerDeclared{{"vessels"}}` then Complete of a stage touching it → `layers().size() == 3`, `layerView(2).visible == true`, `onLayersChanged` fired once.
  - `ClassChangeRefreshesClassifiedLayer`: the next factory answer changes layer 1's class counts; push Complete of a stage with no layers → layer 1 refreshed (fresh query recorded for it), layer 0 carried, `onLayersChanged` fired.
  - `SelectionRestoredWhenFound` / `SelectionClearedWhenGone`: suspended selection; after the refresh `detailsCalls` has the id; with details present → `selectedId()` kept, `selectionSuspended() == false`, details present; with the id absent from `details` → `selectedId()` empty.
  - `RefreshedLayerIsRequeried`: after the refresh the fake records a query for the refreshed layer over the last view's grown rectangle and none for the carried one.
  - `LostPositionRefreshesEverything`: the fake watch throws `core::ResultsLostPosition("truncated")` → every layer refreshed (new scans for both), `watchesOpened == 2`, `liveState() == Watching`.
  - `RefreshSourceErrorMakesUnavailable`: the factory's second call throws → `Unavailable`, `layers()` unchanged, queries still answered.
  - `RefreshOfStaleAttachIsDropped`: block the fake watch's factory call in a gate until after `detach(); attach(other)` → the first attach's refresh never changes `layers()` (the second store's layer names are what `layers()` holds).
  - `OnRefreshedNamesRefreshedLayers`: the callback receives `{0}` for `CompleteRefreshesOnlyItsLayer`'s run.
- [ ] **Step 2: Run** app-tests — expected: FAIL.
- [ ] **Step 3: Implement** `applyRefresh`, the `startScans(std::vector<int>)` and `issueQuery(view, std::optional<std::vector<int>>)` generalisations, the two callbacks, the lost-position and error paths. Extract `reload()`'s selection carry-over into `remapSelection(const std::vector<core::ResultLayerInfo>& newLayers)` and use it from both.
- [ ] **Step 4: Run** app-tests, then all four suites — expected: PASS.
- [ ] **Step 5: Commit** `feat(app): per-layer refresh of processing results from the journal`.

### Task 7: UI: dimming, badge, updating lines, status bar, documentation

**Files:**
- Modify: `src/ui/include/slideio/viewer/ui/ResultsPaintPolicy.h`, `src/ui/src/ResultsPaintPolicy.cpp`
- Modify: `src/ui/include/slideio/viewer/ui/ResultsPanelText.h`, `src/ui/src/ResultsPanelText.cpp`
- Modify: `src/ui/src/ResultsPanel.cpp` (header badge, per-layer updating line, suspended details, Unavailable line)
- Modify: `src/ui/src/ViewportWidget.cpp:4076-4180` (`paintResults`)
- Modify: `src/ui/src/MainWindow.cpp` (the `setOnChanged` block near line 3584: add `setOnLayersChanged` and `setOnRefreshed`)
- Modify: `CLAUDE.md` (processing-results paragraph: live refresh), `docs/manual-test-plan.md` (group AR), the spec's status line
- Test: `tests/ui/ResultsPaintPolicyTest.cpp`, `tests/ui/ResultsPanelTextTest.cpp`

**Interfaces:**
- Produces, `ResultsPaintPolicy.h`: `constexpr double kUpdatingOpacity = 0.5;` and `[[nodiscard]] double layerPaintOpacity(bool updating);` → 1.0 or `kUpdatingOpacity`.
- Produces, `ResultsPanelText.h`: `[[nodiscard]] std::string updatingText(std::optional<int64_t> written);` and `[[nodiscard]] std::string liveStatusText(app::ResultsOverlayService::LiveState state, const std::string& reason);` (texts per Global Constraints).
- Panel: header line 1 becomes `"Results: <path>  live"` when Watching (two spaces then the badge); a third header line `liveStatusText(Unavailable, reason)` when Unavailable; a layer's status line shows `updatingText(state.written)` whenever `state.updating`, before the mode switch; the details block shows `"Selected: updating…"` while `selectionSuspended()`.
- Painter: `painter.setOpacity(layerPaintOpacity(state.updating))` at the top of each layer's iteration (outlines and overview), reset to 1.0 after the loop; `selectedPath` is not drawn when `service->selectionSuspended()`.
- MainWindow: `setOnLayersChanged` → `resultsPanel->scheduleRebuild()`; `setOnRefreshed(layers)` → when `viewportWidget->isSlideOpen()` and the viewport holds the service: `statusBarManager->showTransientMessage("Processing results updated: " + joined "<name> (<groupedCount(objectCount)> objects)")` and `spdlog::info("Processing results refreshed: {}", same)`.

- [ ] **Step 1: Write the failing tests**: `ResultsPaintPolicyTest`: `UpdatingLayerPaintsAtHalfOpacity` (`layerPaintOpacity(true) == 0.5`, `layerPaintOpacity(false) == 1.0`). `ResultsPanelTextTest`: `UpdatingTextWithCount` → `"updating… 12 800 objects written"` (thin-space grouping as `groupedCount`); `UpdatingTextWithoutCount` → `"updating…"`; `LiveStatusTexts`: Off → `""`, Watching → `"live"`, Unavailable with `"gone"` → `"Live updates off: gone. Use Reload."`.
- [ ] **Step 2: Run** ui-tests — expected: build FAILS.
- [ ] **Step 3: Implement** the two helpers, the panel, the painter and the MainWindow wiring.
- [ ] **Step 4: Run** all four suites — expected: PASS. Then build, kill any running viewer, `cmake --install build/build --config Release`, confirm the installed binary's timestamp is newer than before, and run `build/install/release/bin/slideio-viewer.exe`: attach the `tissue_detection.py` workspace on `JP2K-33003-1.svs` (`D:/Projects/slideio/processing-results/`), see the "live" badge, re-run the script and see the outlines change without Reload (AR1). Record the observation in the spec's §9.
- [ ] **Step 5: Documentation**: add the group AR checks to `docs/manual-test-plan.md` under the processing-results subsection in the file's checkbox style; add the live-refresh paragraph to CLAUDE.md's processing-results entry (watch thread, two generations, counting rule, suspended selection, group AR for the owner); set the spec's status to "approved 2026-12-05, implemented".
- [ ] **Step 6: Commit** `feat(ui): live processing results — dimming, badge, status line, docs`.

---

## Self-review notes

- Spec coverage: §7.2 → Tasks 1, 4; §7.2a → Task 3; §7.3 → Tasks 1, 5; §7.4 → Tasks 5, 7; §7.5 → Tasks 2, 6, 7; §7.6 → Tasks 5, 7; §7.7 → Tasks 5, 6; §7.8 → Tasks 4, 5, 6; §8 → each task's tests; §9 → Task 7 step 5.
- Names used across tasks: `core::ResultsEvent`, `core::ResultsWatch`, `core::WatchFactory`, `core::ResultsLostPosition`, `core::ResultsChangeTracker`, `core::planResultsRefresh`, `core::resultLayerListChanged`, `app::ResultsOverlayService::LiveState`, `liveState()`, `liveUnavailableReason()`, `selectionSuspended()`, `setOnLayersChanged`, `setOnRefreshed`, `ui::layerPaintOpacity`, `ui::updatingText`, `ui::liveStatusText`.
