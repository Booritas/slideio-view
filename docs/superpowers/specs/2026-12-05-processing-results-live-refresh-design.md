# Live processing results — design

Date: 2026-12-05
Status: approved 2026-12-05, implemented
Branch: `feat/processing-results-live`, from `feat/processing-results`
Builds on: `2026-11-24-processing-results-overlay-design.md` (the overlay, the
Results tab, Reload) and the `extern/slideio-processor` pin `772f8629`, which
already ships the store's event journal.

Calls marked **(author's call)** were made while writing this and not
discussed with the project owner; everything else follows from the owner's
scenario or from the two codebases.

## 1. Intent

The owner's scenario, in their words: the user opens a slide, runs a Python
script that processes it, opens the results with the menu item, then
**modifies the script and runs it again, and the viewer refreshes the results
by itself**.

Steps one to three are built. Step four is not: the overlay shows the store
as it was when attached or last reloaded, and the Results tab's Reload button
is the only way to see a later run. The processor's store keeps an **event
journal** for exactly this: a viewer process watching a script process write.
This round connects the overlay to it, so a finished run shows up on the
slide within a second of finishing, with nothing pressed.

## 2. Goals

- A re-run of a stage refreshes the overlay when the stage completes: new
  objects, new classes, changed counts, a new or dropped layer, and the
  stale/failed badges, all without Reload.
- While a stage is running, the user can see that the result on screen is
  about to change, and roughly how far the run is.
- A refresh touches only the layers the run changed. The overview map of a
  million-object layer is not rebuilt because a tissue stage re-ran.
- The selection, the layer views (visibility, colours, fill, hidden classes)
  and the viewport survive a refresh.
- Reload stays, as the fallback for a source without live updates and for a
  user who wants to be sure.
- No extra load on the script: the viewer adds one more read-only connection
  and never writes.

## 3. Non-goals

- **Drawing objects as they are written.** The store's queries return objects
  of completed stages only, unless a reader opts into in-flight objects, and
  then a cancelled run retracts what was shown, details of an in-flight object
  cannot be read, and the overview scan would see a moving target. This design
  refreshes at stage boundaries. In-flight drawing can be added later on the
  same watcher as an opt-in (§6, approach C).
- Rasters (`RasterDeclared`, `RasterWritten`, `RasterDropped`): rasters are not
  shown; their events are ignored.
- Reacting to a workspace folder that is deleted and recreated, or to the
  store file being replaced wholesale. The journal is a property of one store
  file; a new file is a new attachment, made with Open Processing Results.
- Attaching automatically when a script creates a workspace for the open
  slide. The user still opens it once; from then on it follows.
- Any change on the processor side. The pinned data library has everything
  this needs (§5); nothing is asked of `slideio-processor`.

## 4. Anti-goals

- **A stale overlay that looks current.** While a layer is being rewritten,
  its old objects must look provisional (§7.4), and the Results tab must say
  the layer is updating.
- **Blocking the script.** The watcher reads the journal through a read-only
  connection and never takes the writer lock.
- **A refresh that moves the view, drops the selection for no reason, or
  resets the user's layer settings.** Reload already keeps all three; the
  automatic refresh must keep them at least as well.
- **A wait on the UI thread.** The journal wait, the store reopen and the
  layer re-read of a refresh all run on a worker. The UI thread applies plain
  data, as it applies query answers today.
- **Missing a change.** A stage that completes while the viewer is reading the
  layer list, or in the moment between attach and subscription, must still
  trigger a refresh (§7.2 fixes the subscription position for this).

## 5. What the store offers, verified at the pin

Read from `extern/slideio-processor` at `772f8629` and from the processor's
storage design (`docs/superpowers/specs/sds/03-storage.md` §3.9):

- `Store::events()` returns the `EventJournal`. `subscribe(fromSequence)`
  gives an `EventCursor`; `next(timeoutMs)` blocks until the next event, up to
  the timeout, waking at once on a machine-local signal (a named event on
  Windows, a named semaphore on Linux) and falling back to the configured poll
  interval (`Configuration::eventPollIntervalMs`, default 150 ms). macOS has
  no signal and polls. Correctness never depends on the signal: a cursor
  re-reads the journal after every wait.
- Every event is written **in the same transaction as the data it describes**.
  An `ObjectsAdded` event never names objects the store does not hold.
- Event kinds: `LayerDeclared`, `ObjectsAdded` (layer, stage, count, union
  bounding box), `EdgesAsserted`, `ObjectsAnnotated` (stage, count),
  `LabelAdded`, `StageStateChanged` (stage, status entered), `StageDiscarded`
  (stage, objects removed), `LayerDropped`, and the three raster kinds. Events
  carry no geometry.
- A re-run of a stage (`stage_runner.hpp`, lines 38 to 43 at the pin) marks
  its dependents stale, sets the stage **Running**, **discards** its prior
  objects, writes the new ones batch by batch, then sets the stage
  **Complete** and clears its stale flag. A failure leaves it **Failed**. So a
  run is bracketed by two `StageStateChanged` events, and the viewer can act
  on those two alone.
- `StageStateReader::writtenLayerCount/writtenLayerAt(stage)` names the layers
  a stage wrote, `status(stage)` and `isStale(stage)` its state. A ReadOnly
  store sees layers declared by another process without reopening.
- A cursor is thread-confined, holds one connection, reads in pages, and may
  outlive its store. `next()` throws `InvalidArgumentError` when the events it
  has not yet returned were truncated away, and `IoError` when the store is
  gone. Nothing in the processor truncates the journal today, so it only
  grows, by one row per batch.
- `EventJournal::newestSequence()` is the last sequence assigned, readable at
  any time.

**Correction to the overlay design's §2.** It said live updates needed a
public change signal that the library did not have. The signal is internal,
but `EventCursor::next` wraps it and is public, and it is in the pin. No
library change is needed.

## 6. Approaches

- **A. Keep Reload only.** Nothing to build; the owner asked for the opposite.
  Dropped.
- **B. Watch the journal; refresh a layer when a stage that touched it
  completes — chosen.** One worker waits on a cursor, turns events into a
  small per-layer state (updating or not, how many objects written), and on a
  stage's `Complete` or `Failed`, or a layer or label declared or dropped,
  reopens the store, re-reads the layer list and hands the UI thread a refresh
  that keeps every untouched layer's answers and overview grid. Flicker-free,
  no partial results, and the selection and settings carry over as they do in
  Reload. The cost is one worker thread and one more read-only connection.
- **C. Opt into in-flight objects and redraw on every `ObjectsAdded`.** Shows
  the run filling the slide, which the processor's observation requirements
  describe as the motivating picture. But the viewer's details read requires a
  completed stage, a cancelled or failed run retracts what was drawn, and the
  overview scan of a layer being written is unreliable. Deferred; it fits on
  the same watcher as a per-layer "show objects as they are written" switch
  once the selection and scan rules for in-flight objects are designed.
- **D. Watch the files.** `workspace.store-wal` changes on every commit,
  including a checkpoint caused by a reader, and says nothing about which
  stage did what; the viewer would reload everything on a timer and guess
  when a run has finished. Dropped.

## 7. Design

### 7.1 What the user sees

```
  attached, run finished earlier               the script runs again                 the run finishes
  ┌──────────────────────────────┐  stage     ┌──────────────────────────────┐  stage  ┌──────────────────────────────┐
  │ nuclei outlines, full colour │  Running   │ nuclei outlines, half opacity│ Complete│ new nuclei outlines, full    │
  │                              │ ─────────▶ │ (the previous run's)         │ ──────▶ │ colour; selection kept if    │
  │ Results tab:                 │            │ Results tab:                 │         │ the object still exists      │
  │  [x] nuclei  48 211 objects  │            │  [x] nuclei  48 211 objects  │         │  [x] nuclei  51 004 objects  │
  │  ● live                      │            │      updating… 12 800 written│         │  status bar: "Processing     │
  └──────────────────────────────┘            └──────────────────────────────┘         │  results updated: nuclei"    │
                                                                                       └──────────────────────────────┘
```

- **Live badge.** The Results tab header shows "live" while the watcher is
  running. When the source offers no live updates (a future GeoJSON source)
  nothing is shown. When the watcher stopped on an error the header says
  "Live updates off: <reason>. Use Reload." and the overlay keeps working.
- **While a stage runs**, every layer it is rewriting is drawn at half its
  opacity and its line in the tab reads "updating… 12 800 objects written"
  (or "updating…" before the first batch). Panning keeps showing the old
  objects where the viewer has them and nothing where it does not; no new
  query is issued for that layer, because a query now would return nothing
  (the old objects are discarded and the new ones are in flight). Clicking an
  object on an updating layer selects nothing.
- **When the stage completes**, the layer is refreshed: the new objects are
  queried for the current view, its legend counts and classes are re-read, an
  over-budget layer's overview is rebuilt, and the status bar says what was
  updated. If the stage failed, the layer gets the "failed" badge and shows
  what the store holds, which after a discard is nothing.
- **A new layer** written by a run appears with the default view; **a dropped
  layer** disappears; **a new class** appears in its legend.
- Everything else is as before: Reload still works, Close still forgets the
  attachment, a slide close keeps it.

### 7.2 The watch

Core gains, beside `ResultsSource`, a Qt-free and processor-free contract:

```cpp
enum class ResultsEventKind {
    LayerDeclared, LayerDropped, LabelAdded,
    ObjectsAdded, ObjectsAnnotated,
    StageRunning, StageComplete, StageFailed, StageDiscarded,
    Other                       // edges, rasters, Pending: ignored
};
struct ResultsEvent {
    ResultsEventKind kind = ResultsEventKind::Other;
    int64_t sequence = 0;
    std::string stage;              // name; empty when the kind carries none
    std::vector<std::string> layers;// names the event concerns (§7.3)
    int64_t objectCount = 0;        // ObjectsAdded / StageDiscarded
};
class ResultsWatch {                // thread-confined, like the store's cursor
public:
    virtual ~ResultsWatch() = default;
    /// True with `out` set when an event arrived within `timeoutMs`; false on timeout.
    /// Throws ResultsLostPosition when events were truncated away, ResultsError otherwise.
    virtual bool next(int timeoutMs, ResultsEvent& out) = 0;
};
class ResultsLostPosition : public ResultsError { using ResultsError::ResultsError; };
// On ResultsSource:
using WatchFactory = std::function<std::unique_ptr<ResultsWatch>()>;
/// Empty when the source has no live updates. The function may be called on any
/// thread; the watch it returns belongs to that thread.
virtual WatchFactory watcher() const { return {}; }
```

Infra implements it in `ProcessorWorkspaceSource`:

- **`open()` records the journal position before it reads anything else:**
  `events().newestSequence()` first, then provenance and layers. The watch
  subscribes from that position, so an event committed while the layers were
  being read is replayed, and nothing between attach and subscription is
  lost. A duplicate refresh of something the layer read already reflected is
  harmless.
- `watcher()` returns a factory that opens the store ReadOnly again on the
  calling thread (as `sibling()` does), subscribes at the recorded position,
  and maps each `Event` to a `ResultsEvent`: `StageStateChanged` to
  `StageRunning`, `StageComplete`, `StageFailed` or `Other` by the status
  entered; stage names through `StageStateReader::name`; layer names through
  `LayerRegistry::name`. The processor's `InvalidArgumentError` on a truncated
  position becomes `ResultsLostPosition`; every other failure a
  `ResultsError`.
- Layers named by an event: `LayerDeclared`, `LayerDropped` and
  `ObjectsAdded` carry their layer; `StageRunning`, `StageComplete`,
  `StageFailed` and `StageDiscarded` get the stage's written layers
  (`writtenLayerAt`, recorded when the stage is declared, so a first run
  lists them too); `ObjectsAnnotated` and `LabelAdded` carry none.

### 7.2a What the layer list reports

Today `readLayers` lists a layer when `objectCountInLayer` is above zero, and
that count is status-blind: it includes objects of a stage still running,
while the class counts and every query see completed stages only. The runner
also discards a failed stage's output **before** it sets the stage Failed. So
as written the list cannot show what §7.1 pictures: a layer attached mid-run
is absent until its first batch and then carries an in-flight count its
legend contradicts, a failed layer vanishes instead of wearing its badge, and
an updating layer's count moves on every batch. The rule becomes:

- **`objectCount` counts completed stages only** — `count(ObjectQuery().
  layer(id))`, whose default visibility is CompletedOnly — so it agrees with
  the legend, the queries and the draw budget, and does not move while a run
  writes.
- **A layer is listed** when that count is above zero **or** any of its
  writer stages is Running or Failed. An empty workspace still says "no
  results"; a layer whose only run failed is listed with zero objects and the
  "failed" badge; a layer attached mid-run is listed as "running" with its
  previous completed objects, or none.
- `stageState` is `"failed"` when any writer stage failed, else `"running"`
  when any is Running, else `"stale"` when any is stale, else `""`
  **(author's call: a failure outranks a run in progress because it needs the
  user)**. A `"running"` layer starts updating (§7.4).

The overlay design's §7 rule that a stale or failed layer "still shows its
objects" is unchanged in effect: a stale stage's objects are complete and
counted; a failed stage's were discarded by the runner and there is nothing
to show.

### 7.3 What events mean — `core::ResultsChangeTracker`

A pure class the watch thread feeds and the tests drive. It keeps, per stage,
whether it is running, which layers it has touched since it started and how
many objects it has written; and per layer name, whether it is **updating**
(some running stage touches it) and the written count. It answers:

| Event | Effect |
|---|---|
| `StageRunning` | stage running; its layers become updating; written count 0 |
| `ObjectsAdded` | the layer joins the stage's touched set and becomes updating if the stage is running; written += count |
| `ObjectsAnnotated` | the stage's touched set gains "unknown layer": its completion refreshes every layer whose legend changed (§7.5) |
| `StageDiscarded` | nothing beyond §7.4's dimming, which `StageRunning` already caused |
| `StageComplete`, `StageFailed` | stage not running; a **refresh is due**, forcing the stage's touched layers; its layers stop updating |
| `LayerDeclared`, `LayerDropped`, `LabelAdded` | a refresh is due (the layer list or a legend changed), forcing no layer |
| `Other` | ignored |

`takeRefresh()` returns the pending request — the forced layer names and a
one-line reason ("stage 'segment' complete") — and clears it. Several
completions between two takes merge into one request.

The tracker is **seeded** when the watch starts: every stage the source read
as Running at open (the `"running"` layers of §7.2a) is entered as running
with its written layers, so a run already in progress at attach ends in a
refresh like any other, not only in a `"running"` badge.

The watch thread posts a **live update** (the per-layer updating flags and
counts) at most every `kLiveCoalesceMs` = 250 ms **(author's call)**, and
starts a refresh at once when one is due.

### 7.4 Updating layers

`ResultsOverlayService::LayerState` gains `bool updating` and
`std::optional<int64_t> written`. While a layer is updating:

- `requestView` does not query it; its last answer (objects or grid) stays as
  it is, and `inView` is recounted over the new view from what it holds.
- The painter draws it at `kUpdatingOpacity` = 0.5 of its normal opacity
  **(author's call)**, outlines and overview alike; `ResultsPaintPolicy`
  owns the factor so a test reads it.
- `selectAt` skips it. A selection already on it is **suspended**, not
  cleared: its id and its layer and class names are kept, its outline is not
  drawn (the object was discarded with the run), its details are dropped and
  the tab's details block reads "updating…". The refresh re-resolves it as
  §7.5 describes, so a re-run that reproduces the object — ids are derived
  from the anchor pixel, so the same parameters give the same id — hands the
  selection back with fresh details, and one that does not clears it. A click
  on empty slide clears a suspended selection as it clears any other.
- The Results tab shows `updatingText(written)` in place of the in-view line.

A layer attached while its stage is running (`stageState == "running"`)
starts updating with no count.

### 7.5 The refresh

The watch thread, on a due refresh, calls the service's source factory (copied
into the watch job at start; it opens a fresh ReadOnly source, so it may be
called on any thread), reads `layers()` there, and posts the source, the new
layer list and the request to the UI thread. The UI thread applies it:

- **Layers are matched by name** to the current list. A layer **carries
  over** — keeps its query answer, its `covered` rectangle, its overview grid
  and its view — when it is not forced by the request, its `objectCount` and
  its class list (names and counts) are unchanged, and its overview scan, if
  any, had finished. Every other layer is **refreshed**: fresh `LayerData`,
  its view kept by name (a new layer gets the default view), an overview scan
  queued when it is over the draw budget. Object and class indices of a
  carried layer are remapped to the new list's positions; since its class
  list is identical, the class indices do not change.
- The new source replaces the query thread's; the scan thread gets a job for
  the refreshed over-budget layers only, largest first.
- The selection is carried over as `reload()` carries it: by layer and class
  names, with its details requested again, and cleared when they do not come
  back.
- The last view is queried again for the refreshed layers; carried layers
  need nothing.
- The service tells its `onChanged` listener whether the **layer list**
  changed (a layer added, dropped, renamed in position, or a legend's classes
  changed), because `MainWindow` today answers `onChanged` with the panel's
  cheap `scheduleRefresh()`, which updates counts and lines but not rows; a
  changed list needs `scheduleRebuild()`. The builder may add a second
  callback or a flag; the rule is that a refresh which changes the list
  rebuilds the tab and one which does not only refreshes it.
- `onChanged` fires once; MainWindow shows one transient status-bar line,
  "Processing results updated: nuclei (51 004 objects)", naming the refreshed
  layers with their new counts, and only while the viewport holds the
  service (a slide is open). One spdlog info line per refresh names the
  reason and the layers.

Reload keeps its meaning — everything refreshed, every scan restarted — and
is now also what the watcher falls back to when it cannot tell what changed
(§7.8).

**Two generations.** Today one counter invalidates queries, scans and their
posted tasks. A refresh bumps that counter (its in-flight queries and scans
are for the old source) but **must not stop the watcher**; attach, reload and
detach must. The service therefore keeps a second counter for the watch job,
bumped only by those three, and the watcher's posted tasks validate against
it. The builder may implement the two counters as they see fit; the rule is
what matters.

### 7.6 Live state

```cpp
enum class LiveState { Off, Watching, Unavailable };
LiveState liveState() const;              // Off: the source offers no watcher
const std::string& liveUnavailableReason() const;
```

`ResultsPanelText` gains `updatingText(std::optional<int64_t> written)` —
"updating… 12 800 objects written" / "updating…" — and
`liveStatusText(LiveState, reason)` — "" for Off, "live" for Watching,
"Live updates off: <reason>. Use Reload." for Unavailable. The header shows the
badge after the workspace path.

### 7.7 Lifecycle

- **attach / reload** start a watch job after reading the layers: the job
  holds the attach generation, the watch factory and the source factory. A
  source whose `watcher()` is empty leaves `liveState` Off and no job.
- **detach** bumps the attach generation; the watch thread notices within
  `kWatchWaitMs` = 250 ms **(author's call)** — its `next()` wait is that
  long — drops the watch (closing the connection) and goes back to waiting
  for a job. detach does not join; the destructor does, as it joins the other
  two threads.
- **A slide close** keeps the service attached (the 2026-11-25 ruling), so
  the watcher keeps running and refreshes keep applying; nothing shows them
  until the slide reopens, and the status-bar line is suppressed while no
  slide is open. **A same-slide reopen** (colour profile, stain view) keeps
  the watcher as it keeps the scans. **File > Close Processing Results** and
  a different slide detach, which stops it.
- Closing the slide while a refresh is being applied is safe for the same
  reason the existing posts are: a task of a stale attach generation does
  nothing.

### 7.8 Errors and edge cases

- **Lost position** (`ResultsLostPosition`): the watcher does a full refresh
  — what Reload does — and resubscribes from the new source's recorded
  position. One warn line.
- **Any other watch error** (store deleted, disk gone, format refused on the
  reopen): the watcher stops and `liveState` becomes Unavailable with the
  message. The overlay stays attached and keeps answering queries from what
  it has; the next query that fails detaches it through the existing error
  path. Nothing is popped up: the tab's header carries the reason.
- **A refresh whose source open or layer read fails**: same as an error above;
  the old generation keeps serving.
- **A killed script** leaves its stage Running in the store, so its layers
  stay updating, dimmed, until the next run completes them; Reload shows the
  same, because that is the store's truth. The tab's text is the only hint;
  the processor marks nothing on a writer crash.
- **Two viewers on one workspace** both refresh. On Linux one post wakes one
  waiter; the other wakes at its poll interval, 150 ms later.
- **Many stages in one run** complete one after another; each completion is
  its own refresh, each touching only its layers. A run of ten stages is ten
  small refreshes, not one large one.
- **A stage whose only effect is label assertions** (a classifier) wrote no
  layer; its completion forces nothing, but the legend of the classified
  layer has new counts, so the class-list comparison refreshes exactly that
  layer.
- **The journal cannot be read at attach** (an older store with no journal
  table cannot occur: the data library migrates version 1 on a writable open
  and reads it ReadOnly; a version-1 store read-only still answers
  `newestSequence()`): if `watcher()` throws, attach proceeds with
  `liveState` Unavailable rather than failing.

### 7.9 Code shape

- **core** (Qt-free, processor-free): `ResultsEvent`, `ResultsWatch`,
  `WatchFactory`, `ResultsLostPosition` beside `ResultsSource`;
  `ResultsChangeTracker` (`ResultsChangeTracker.{h,cpp}`); the carry-over
  decision as a pure function `core::planResultsRefresh(oldLayers,
  newLayers, forcedNames, unfinishedScans) -> per new layer: CarryFrom(index)
  or Refresh` so a test pins it; the stage state `"running"`.
- **infra**: `ProcessorWorkspaceSource::open` records the position;
  `watcher()`; the event mapping; `stageStateOf` reports `"running"`.
- **app**: `ResultsOverlayService` gains the watch thread (`watchLoop`), the
  `WatchJob`, the attach generation, `LiveState`, `LayerState::updating` and
  `written`, the live update and refresh apply steps, and the per-layer scan
  job. The poster contract is unchanged.
- **ui**: `ResultsPaintPolicy::updatingOpacityFactor`, the two text helpers,
  the header badge and the updating line in `ResultsPanel`, the skip in the
  viewport's click routing, the status-bar line in `MainWindow`.
- **Constants**: `kWatchWaitMs` 250, `kLiveCoalesceMs` 250,
  `kUpdatingOpacity` 0.5.

## 8. Tests

- **core**: `ResultsChangeTracker` — Running marks the stage's layers
  updating and zeroes the count; `ObjectsAdded` accumulates and adds a layer
  the stage did not list; Complete produces one request forcing the touched
  layers and ends updating; Failed the same; two completions merge; Declared,
  Dropped and LabelAdded force nothing but make a refresh due; raster and
  edge events change nothing; a layer touched by two running stages stays
  updating until both end. `planResultsRefresh` — forced layers refresh;
  unchanged carry with their old index; a changed count or class list
  refreshes; an unfinished scan refreshes; a new name refreshes; a vanished
  name is gone.
- **infra** (through `ProcessorFixture`, whose store stays open ReadWrite;
  `addNucleus` is changed to set its stage Running before it writes, as the
  runner does): `WatcherStartsAtOpenPosition` — a nucleus written after
  `open()` and before `watcher()` is still delivered;
  `StageCompletionNamesItsLayer` — `addNucleus` yields `StageRunning`,
  `ObjectsAdded` (layer "nuclei", count 1) and `StageComplete` naming
  "nuclei"; `RerunDiscardsThenRewrites` — a new fixture method re-runs the
  nuclei stage: Running, Discarded (30), batches, Complete, in that order;
  `RunningLayerIsListedWithCompletedCount` — with the nuclei stage set
  Running and ten in-flight objects written, a fresh `open()` lists "nuclei"
  as `"running"` with the completed count, in-flight objects excluded;
  `FailedLayerStaysListed` — after a discard and Failed, "nuclei" is listed
  with zero objects and `"failed"`; `EmptyWorkspaceListsNothing` — a layer
  with no objects and no Running or Failed writer is absent;
  `TruncatedPositionIsLost` — the fixture truncates below the watcher's
  position and `next()` throws `ResultsLostPosition`; `TimeoutReturnsFalse`.
- **app** (the fake source gains a scripted fake watcher): a Complete for one
  layer refreshes that layer and carries the other's grid without a new
  scan; a Running stops queries for its layer on pan and sets updating with
  the running count; a selection on an updating layer is suspended — id kept,
  details dropped — and restored with details when the refresh's details
  read finds it, cleared when it does not; the
  selection on a refreshed layer is re-requested and kept when found; a
  watch error leaves `attached()` true and `liveState` Unavailable with the
  message; detach stops the watch within one wait; a source without a watcher
  reads Off and behaves as today; a lost position triggers a full refresh;
  updates are coalesced (ten `ObjectsAdded` in one burst post once); the
  destructor joins the watch thread while it blocks in `next`.
- No suite creates a `QApplication`: dimming, the badge, the status line and
  the click skip are manual (§9).

## 9. Manual checks — group AR

Against `examples/tissue_detection.py` and `examples/nucleus_segmentation.py`
workspaces on `JP2K-33003-1.svs`, with the viewer attached first:

1. **AR1** Re-run the tissue script with a changed simplification tolerance.
   **Expect:** within about a second of the script's last line, the tissue
   outlines change on the slide with nothing pressed; the status bar names
   the layer; the Results tab's header reads "live".
2. **AR2** During a nucleus run (it takes long enough to watch): the nuclei
   layer is drawn at half opacity; its line reads "updating… n objects
   written" with n rising; panning does not blank the old outlines where they
   were; clicking a nucleus selects nothing.
3. **AR3** Select a tissue region, re-run `tissue_detection.py` with the same
   parameters (it re-runs its stage; `nucleus_segmentation.py` skips a stage
   that is complete and not stale). **Expect:** while it runs the details
   block reads "updating…"; after it the selection survives (same anchor,
   same id) and its details are shown again. Re-run with a tolerance that
   moves the region's topmost vertex. **Expect:** the selection is cleared.
4. **AR4** Run a pipeline that declares a new layer. **Expect:** it appears
   in the tab with the default view after its stage completes, without
   Reload. Run one that classifies nuclei. **Expect:** the new class appears
   in the legend with its count.
5. **AR5** Re-run a stage made to fail (a bad parameter). **Expect:** the
   layer shows "failed", draws nothing, and the other layers are untouched.
6. **AR6** With the nuclei overview built, re-run the tissue stage.
   **Expect:** the nuclei line never shows "building overview"; zoomed out,
   the nuclei map stays as it was through the tissue refresh.
7. **AR7** Kill the script mid-run. **Expect:** the layer stays dimmed and
   "updating…", also after Reload; the next complete run clears it.
8. **AR8** Close Processing Results. **Expect:** a run afterwards changes
   nothing on screen and the log shows the watcher stopped. Open the results
   again. **Expect:** the current store state and "live".
9. **AR9** Toggle colour management with results attached. **Expect:** the
   next run still refreshes (the watcher survived the reopen). Open another
   slide and come back. **Expect:** the remembered attachment reattaches and
   refreshes on the next run.
10. **AR10** Two viewers attached to one workspace; run once. **Expect:**
    both refresh.
11. **AR11** Make the store unreadable while attached and idle. On Linux or
    macOS delete `workspace.store` and its `-wal` and `-shm` files. On
    Windows the open connections refuse the deletion, so put the workspace on
    a USB drive and pull it out (a safe eject is refused too). **Expect:** the
    header turns to "Live updates off: …", the overlay keeps what it drew,
    and the next pan detaches with the existing error box.

### §9 results

**AR1 passes**, run 2026-12-05 by the implementer against the installed build
(the installed `slideio-viewer.exe` was confirmed to carry the new log string
before the run). `tissue_detection.py` was run once into a new workspace
`D:/Projects/slideio/processing-results/live-smoke.ws`; the viewer was opened
on `JP2K-33003-1.svs` and the workspace attached through File > Open
Processing Results…. The Results tab's header read
"Results: D:\Projects\slideio\processing-results\live-smoke.ws  live" and the
tissue layer was drawn in outlines (2 objects). The script was then re-run
with `--simplify-tolerance 40` and nothing in the viewer was touched:

| Event | Time |
|-------|------|
| script started | 15:18:39.658 |
| viewer log: `Processing results refreshed: tissue (2 objects)` | 15:18:40.360 |
| script process exited | 15:18:40.900 |
| screenshot | 15:18:42.313 |

The refresh landed 0.7 s after the script started, before its process had
exited. The screenshot shows the tissue outlines visibly coarser (the
script's output went from 34 608 to 14 566 outline vertices), the status bar
reading "Processing results updated: tissue (2 objects)", and the header
still reading "live". The tissue run is too short to see the dimmed layer or
the "updating…" line; AR2 covers them on a nucleus run. AR2 to AR11 are for
the owner to run.

## 10. Left to the builder

- The exact shape of the two generation counters and the watch job queue, as
  long as §7.5's rule holds and the destructor joins.
- How the fake watcher in the app tests is scripted (a queue of events with
  optional blocking, in the style of the existing `Gate`).
- The fixture methods that re-run the nuclei stage, set it Running with
  in-flight objects, fail it, and truncate the journal; the data library has
  `discardStage`, `setStatus` and `truncateBelow`.
- Whether the status-bar line lists every refreshed layer or the first three
  and "and n more".
- Where the "live" badge sits in the header's two lines.

## 11. Risks

- **A refresh that reopens the store and re-reads the layer list on every
  stage completion** costs one label count per vocabulary label per layer
  (the existing `readLayers`). On a million-object layer with many labels
  that is seconds on the watch thread, not the UI thread; the layer list
  arrives late but nothing stalls. If it proves slow, the fix is a layer read
  restricted to the touched layers, which the carry-over rule already
  tolerates.
- **Frozen, dimmed objects during a run** are stale by definition. The dimming
  and the text are the whole defence; if the owner finds half opacity too
  subtle, the factor is one constant.
- **The written count under-reads on attach mid-run** (batches before attach
  are not seen) and reads only the objects added, not those still to come;
  it is a progress hint, not a progress bar.
- **macOS** polls at 150 ms; a refresh there is at most that late, plus the
  coalescing.
- **The journal only grows.** Nothing truncates it, so a workspace re-run a
  thousand times carries a million event rows. That is the processor's open
  question 13, not this design's; the viewer handles truncation if it ever
  comes.
