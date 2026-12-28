# Viewer Automation — Design

A control endpoint inside the running viewer, a Python client for it, and an
MCP server built on the client, so that an agent can open a slide, look at
what the user sees, navigate, switch channels and layers, and show processing
results — while the user watches the same window.

Date: 2026-12-28
Status: approved 2026-12-28 with the additions of §13 call 16
Branch: `feat/automation`, from `main` at `ad610af`
Requested 2026-12-28: "I need automation for the viewer. It should be
possible to control the application. The primary target is an MCP that
processes image and controls the application to show user results."
Covers FR-SCR-10, 13, 14, 15 (the metadata, navigation, open/close and
calibration parts of the scripting API) ahead of the embedded interpreter
they were written for, and nothing of FR-SCR-01 to 07.

Calls marked **(author's call)** were made while writing this and not
discussed with the owner; §13 collects them. §14 lists the decisions only
the owner can make.

## 1. Why

The owner's two scenarios, in their words:

1. The user opens a slide, draws an annotation and asks the MCP to classify
   the cells in the annotated region. The MCP processes the image. The
   viewer listens to the workspace and renders the results as they become
   available. When the processing is done, the user asks to count the cells
   of each class.
2. The user asks the MCP to locate the tumour. The processor segments the
   slide and the viewer navigates to the tumour area. The user might ask for
   statistics.

Two thirds of this exists. `slideio-processor` runs a pipeline over a scene
or a polygon of it and keeps the objects in a store; the viewer attaches to
that store read-only, draws the objects over the slide, and since 2026-12-05
follows the store's event journal so a finished stage shows up within a
second with nothing pressed. The processor's own MCP roadmap
(`slideio-processor/docs/roadmap-mcp.md`, 2026-12-26) already divides the
labour: the processor is the quantification tool, the SlideIO bindings are the
pixel and metadata tool, and **"display, overlays, annotation authoring"** is
`slideio-view`'s job — a tool the server does not have yet.

What is missing is any way for a process outside the viewer to act on it.
Today the viewer takes one path on its command line and nothing else: no
socket, no pipe, no D-Bus, no single-instance channel. MainWindow's only
public method is `openSlide`. An agent that wants the user to see a result
can only write files and ask the user to click.

Two earlier documents sit untracked in `documents/`:
`slideio-view-agent-architecture.pdf` and
`slideio-view-phase-1-implementation-plan.pdf` (both 12 November 2026,
"implementation not yet performed"). They describe a larger target — an
agent runtime, a workspace service, analysis workers — and a phase 1 whose
centre is a raw region read with a verified source revision. §4.5 says where
this design follows them and where, on the owner's words of today and the
processor roadmap of 26 December, it departs.

## 2. Goals, non-goals, anti-goals

**Goals**

- A running viewer accepts commands from a client on the same machine, and a
  client can find and connect to it **after** it started, with no flag at
  launch.
- The operations the owner listed: open a slide; snapshot the viewport as a
  PNG the model can look at; describe the slide (scenes, dimensions,
  channels, calibration); load processing results; navigate to a rectangle
  and to a Z slice and time frame; show and hide channels; change a
  channel's colour; turn annotation layers on and off.
- Everything the user would see happen if they had done it themselves,
  happens: the panels follow, the window title follows, the settings that
  are saved for a user gesture are saved for the automated one.
- Adding an operation is one C++ function, one registration with a
  description and a schema, one test of its pure part and one entry in the
  protocol document. The MCP server picks it up without a Python change.
- The same surface serves the embedded Python scripting planned for release
  3 (`documents/implementation-stages.md`, stage 7): what the automation
  endpoint can do is what a script will be able to do.

**Non-goals (this round)**

- Creating, editing or deleting annotations from outside. Reading them is in
  (the first scenario needs the annotated region's geometry); writing waits
  for the owner to want it. The command registry makes it an addition.
- Reading raw pixels of an arbitrary region at an arbitrary resolution. The
  roadmap gives that to the SlideIO bindings tool; the viewer's snapshot is
  *what is on screen*, which is the thing only the viewer can answer.
- A network transport. Local only, same user only.
- Running the processor from the viewer. The MCP runs it; the viewer shows
  the result.
- The combined MCP server (processing tools plus viewer tools). This round
  ships the viewer's endpoint, a Python client and an MCP server exposing the
  viewer's tools; the combined server imports the client (§14, decision 1).
- Notifications from the viewer to the client (view changed, results
  refreshed). Request and response only; §9 reserves the framing.

**Anti-goals**

- **A snapshot that shows something the user does not see**, or claims to be
  complete while tiles are still loading. The model acts on the picture.
- **A command that works on a copy of the user's state.** A channel set from
  the automation and a channel set from the Channels panel must land in the
  same place and show in both.
- **A listener reachable from another user or another machine.**
- **A blocked UI thread.** Opening a slide, waiting for tiles and reading a
  workspace all have asynchronous paths already; the endpoint must use them,
  never spin.
- **A command that silently does half.** `slide.open` with a scene that does
  not exist is an error, not scene 0.

## 3. What exists, and what the endpoint can stand on

Read on `main` at `ad610af`. Paths are under `src/`.

| Need | Exists | Gap |
|---|---|---|
| Open a slide | `MainWindow::openSlide(path, driverId)` (public), async: a detached thread, result through a queued `installSceneOpenResult`; `slideOpened(path)` on success, `errorOccurred(msg)` then a **modal** `QMessageBox::critical` on failure (`MainWindow.cpp:1741-1750`), `loadingFinished()` after either. | No completion signal carries a request id; a superseded open ends with a log line only. `openScene(path, n)` on a file not yet open has no scene list and no slide id (`ViewportWidget.cpp:2837`), so "open file at scene n" is two steps. |
| Switch scene | The Scenes panel lambda (`MainWindow.cpp:1864-1878`): `viewportWidget->openScene(...)`, then `setActiveScene`. | Not a named function. |
| Describe | `ViewportWidget::slideInfo()` (`core::SlideInfo`: size, channels, Z/T, levels, scenes, aux images, stain, driver), `Impl::currentCalibration` (`core::Calibration`, the one value every measurement uses). | `slideInfo()` stays populated after a close — check `isSlideOpen()` first. No calibration getter. |
| Navigate | `ViewportController::showRect(RectF, margin)`, `setView(cx, cy, scale)`, `viewport().visibleSlideRect()`; the zoom indicator already drives the controller from outside and follows with `viewportChanged()` + `update()` (`MainWindow.cpp:1931-1946`). Scale is screen px per slide px. | No `ViewportWidget` method for a rectangle; `showAnnotation(id)` is the only wrapper. |
| Z / T | `ViewportWidget::setZSlice/setTFrame`, `ZTNavigationWidget::setCurrentValues` (no emit). | The setters do not range-check and do not move the sliders. |
| Channels | `ViewportWidget::setChannelSettings(vector<ChannelInfo>)`, `ChannelMixerPanel::setChannels` / `channelSettings()`, the panel-to-viewport wire at `MainWindow.cpp:1904`. | One-way. A viewport set does not update the panel, whose next edit sends its stale copy back. `setChannels` resets the Reset All baseline. |
| Annotation layers | `AnnotationModel::setLayers` (whole list, autosaved), `setActiveLayer`; the Layers panel rebuilds from the model's signals. | — |
| Annotations | `AnnotationModel::annotations()`, `selectedId()`, `setSelected`; `core::annotationsToGeoJson` writes exactly what the screen shows. | — |
| Results | `Impl::attachResults(dir, views, source)` (no dialogs), `detachResults`, `closeProcessingResults`, `reloadProcessingResults`; `core::decideAttachment`; `ResultsOverlayService::layers()` with per-class counts, `layerView/setLayerView`, `liveState()`, `selectedDetails()`; live refresh from the journal. | Only `openProcessingResults()` chooses a folder, through a dialog and up to two boxes. `setLayerView` alone does not save or refresh the Results tab. |
| Snapshot | `QOpenGLWidget::grabFramebuffer()` renders `paintGL` into an FBO and returns a `QImage`; `paintGL` draws tiles, then results, then annotations; the minimap, scale bar and Z/T sliders are child widgets and are not in it. | `tilesSkipped` is a local of `paintGL`; nothing outside knows whether a frame was complete. |
| IPC | Nothing. Qt Network is built in the Conan Qt (`Qt6Network.dll` is in the deployed check layouts) and listed as an optional Linux module; the viewer links no part of it. | Everything. |

## 4. Approaches considered

### 4.1 Transport

- **(A) A local socket in the viewer: `QLocalServer`** — a named pipe on
  Windows, a Unix domain socket elsewhere, with `UserAccessOption` so only
  the same user can connect; the server name published in a per-process
  instance file the client reads. **Chosen.** Reachable after launch, no
  port to collide, no network exposure, and the operating system does the
  access control, so the viewer implements no token or password at all.
- **(B) TCP on 127.0.0.1 with a random token in the instance file.**
  Simplest Python client, but every local user can reach the port, so the
  viewer must issue and check a secret, which is security-control code the
  organisation's rules send to review; and the token is only as private as
  the file, which (A) already relies on for the name. Rejected.
- **(C) Launch the viewer as a child of the MCP and talk over stdio.**
  Rejected by the owner's requirement: the client must connect to a viewer
  that is already running, and the user's viewer is not a child of anything.
- **(D) D-Bus / COM / AppleScript.** Three platforms, three implementations,
  and Conan's Qt has `with_dbus=False`. Rejected.

### 4.2 Where a command executes

- **(A) The commands call public methods of `MainWindow`, and `MainWindow`
  grows the methods it lacks** — `openSlideAt`, `setScene`, `setZT`,
  `applyChannelSettings`, `attachResults(dir, attachAnyway)`, and so on —
  each of which does what the user gesture does, panels included. **Chosen.**
  It is the FR-SCR scripting surface, stated once; the automation adapter
  and the future interpreter binding are both thin; and a user gesture and an
  automated one cannot diverge because they run the same code.
- **(B) Reach the widgets through the object tree** (`centralWidget()`,
  docks by `objectName`). Rejected: the annotation model, the results service
  and the calibration are not in the tree, and a panel driven directly
  bypasses the saves and syncs MainWindow does around it.
- **(C) Make the adapter a friend of `MainWindow::Impl`.** Rejected: the
  Impl is defined inside `MainWindow.cpp`, and a friend adapter is the Impl
  by another name — nothing testable, nothing a script could call.

### 4.3 How a snapshot is made

- **(A) Grab the viewport's own framebuffer after a complete frame**:
  `update()`, wait for the next `paintGL` that skipped no tile, then
  `grabFramebuffer()`, then scale to the cap. **Chosen.** It is by
  construction what the user sees — stain view, colour management, channel
  settings, results and annotations — through the one GL pipeline, with no
  second rendering path to drift from it (the wand reads the frame back for
  the same reason, CLAUDE.md). A region snapshot navigates first; the view
  moves, which is the point of "controls the application to show the user".
- **(B) Render off-screen at any size** through a second FBO and a temporary
  viewport state. The same shaders, but the tiles for that state must be
  requested, loaded and uploaded first, the tile FBO is sized to the widget,
  and the overlays paint in widget coordinates; a week of plumbing inside
  `ViewportWidget` for a resolution the window cannot show anyway. Deferred,
  not rejected: if the owner wants a 4096-px region at a given level, this is
  the extension, and the command's `region` parameter is already shaped for
  it.
- **(C) Read the region with `readBlock` and compose on the CPU** with
  `OverviewRenderer`. Rejected: that renderer is the thumbnail's, not the
  viewport's, and the CLAUDE.md rule about a CPU copy of the shaders applies.

### 4.4 How the MCP server knows the tools

- **(A) The viewer serves a catalog** — every registered command with a
  description and a JSON Schema for its parameters and result — and the
  Python MCP server builds its tools from the catalog at startup. **Chosen.**
  It mirrors the processor's phase 0 operation catalog, and it is what makes
  "easy to extend" true: a command added in C++ is a tool in the next MCP
  session. Two tools need Python of their own: `view.snapshot`, whose result
  must become an MCP image, and `slide.open`, whose timeout is longer; the
  generator keys special handling on the command name.
- **(B) Hand-written tools in Python.** Clearer prose per tool, but two lists
  to keep in step, and the one that is wrong is found by the agent. Rejected
  as the primary mechanism; the catalog's descriptions are the prose.

### 4.5 Relation to the November 2026 proposal

Followed: Qt Network for a local socket, JSON-RPC 2.0, a versioned protocol
with schemas, the viewer bridge on the GUI thread reusing
`ViewportController::showRect` and its clamps, `core::Calibration` with the
manual override, no new work on the GUI thread, Qt-free core, and a state
revision so a client can tell the user moved the view (§5.3, `revision`).

Departed from, and why:

- **No raw region read.** The proposal's phase 1 is built around
  `slide.read_region` with channel selection and a transform. The processor
  roadmap, written six weeks later, gives "slide metadata, pyramid levels,
  thumbnails, region reads, channels" to the SlideIO Python bindings as their
  own MCP tool, and the owner's request today asks the viewer for what the
  model *sees*. So the viewer's picture is the display image, and the
  analysis image is the bindings' (§14, decision 3).
- **No session token, on by default.** The proposal wants a 256-bit token,
  pairing, and the endpoint off by default. This design relies on the
  operating system's user-level access control on the pipe or socket, which
  the proposal also applies, and adds no secret of its own (§4.1 B). The
  owner's 2026-11-27 ruling that the viewer runs in a secure environment is
  the ground; the owner can overrule it (§14, decision 2).
- **No source manifest or source revision.** Provenance of the slide file
  is the processor's concern (its store records the slide path and scene,
  and `decideAttachment` already compares them); the viewer reports
  `slideId` and the path.
- **Newline framing and an inline PNG** instead of a length prefix, a 1 MiB
  frame cap and chunked artifacts: the only large payload is a capped PNG,
  and MCP wants it inline as an image anyway.
- **Opening slides and switching scenes are in**, which the proposal left
  to the user; the owner's first listed operation is "open a slide".
- **No separate `automation` library and no `QApplication` test target.**
  The server sits in the app layer; the end-to-end checks are the Python
  `live` tests against the installed viewer (§10), which exercise the real
  window rather than an offscreen one.

The proposal's later phases — drafts and commits of annotations, jobs,
artifacts, grants per capability — are not contradicted by anything here;
the command registry and the error vocabulary leave room for them (§9).

## 5. Behaviour

### 5.1 Starting, finding and connecting

- `MainWindow` starts an `app::AutomationServer` in its constructor when the
  preference `automation/enabled` is true (default **true**, author's call),
  and stops it in its destructor. Preferences gets a checkbox under a new
  "Automation" heading: *Allow local automation clients*. Toggling it starts
  or stops the listener at once and closes open connections; it is this
  instance's setting, read once like the workspace folder.
- The server name is `slideio-viewer-<pid>`. On Windows that is
  `\\.\pipe\slideio-viewer-<pid>`; on Linux and macOS a socket of that name
  under the temporary directory. `QLocalServer::UserAccessOption` is set
  before `listen`, so the pipe's ACL (Windows) or the socket's mode (Unix)
  admits the owning user only.
- The viewer writes an **instance file**
  `<AppLocalDataLocation>/automation/<pid>.json` (beside `logs/`,
  `AppPaths`), holding `{"pid", "serverName", "applicationVersion",
  "protocolVersion", "startedAt"}`, removes it on a clean exit, and at
  startup sweeps the folder: a file whose `pid` is not a running process is
  deleted (so a crashed viewer leaves nothing behind for long). Liveness is
  by process id, not by a connect probe, so a viewer whose UI thread is
  busy for a moment is not swept (`OpenProcess` on Windows, `kill(pid, 0)`
  elsewhere; the Python client does the same with `os.kill` and `ctypes`).
  The client sweeps the same way when it lists instances.
- A client **discovers** by listing the folder; with one live instance it
  connects to it, with several it needs `instance=<pid>` (the Python client
  raises with the list). `connect(launch=True)` starts the installed
  executable when no instance is live and waits for its file.
- Any number of clients may be connected. The status bar shows
  *Automation: 1 client* while any is, and the log has one info line per
  connection, disconnection and command (the command's name and its
  parameters, with `png`/base64 fields and anything over 200 characters
  elided).
- **Disconnect.** A *Disconnect clients* button beside the Preferences
  checkbox, and the same entry on the status-bar item's context menu, close
  every connection at once and leave the listener up; a client that
  reconnects is served again. A user who sees "1 client" and does not want
  it has something to press without turning the endpoint off.

### 5.2 The wire

JSON-RPC 2.0, one message per line, UTF-8, `\n`-terminated, no `\r`
(`QJsonDocument::Compact` never writes a raw newline). Requests carry an `id`
the client chooses; responses may come back out of order, so a client may
pipeline. A request without an `id` is a JSON-RPC notification: executed, no
response. The server sends no notifications in version 1.

Protocol version **1**. `viewer.describe` reports it; the client refuses a
major it does not know.

**Errors.** JSON-RPC's own four (`-32700` parse, `-32600` invalid request,
`-32601` unknown method, `-32602` invalid params, with `data.detail` naming
the parameter) and the viewer's. **Every error carries `data.name`**, the
name from the table below (`"ParseError"`, `"InvalidRequest"`,
`"MethodNotFound"`, `"InvalidParams"` for the four), so a client and a model
read a word, not a number; the Python `ViewerError` exposes it as `.name`.

| code | name | meaning |
|---|---|---|
| 1000 | `NoSlide` | the command needs an open slide, or a scene rather than an associated image |
| 1001 | `Busy` | a modal dialog is open, or a slide open is in flight (`data.reason`) |
| 1002 | `Refused` | the viewer refused as it refuses the user: read-only annotations, a locked or hidden layer, a scene the workspace does not describe; `message` is the viewer's own wording |
| 1003 | `NotFound` | an id, a layer, a channel index, a scene index, a workspace folder |
| 1004 | `Failed` | the operation ran and the viewer reported failure (`message` is what the user's box said) |
| 1005 | `Timeout` | `view.snapshot` waited `waitMs` without a complete frame (the result is still returned in `data`, see 5.5) |
| 1006 | `Superseded` | an open was overtaken by another open or a close before it finished |
| 1007 | `StaleContext` | the command named an `expectedRevision` and the state has moved on since (`data.revision` is the current one) |

**Revision.** `viewer.state` and `view.get` carry `revision`, an integer
the viewer increments on every change of the **viewing context**: a slide
or scene opened or closed, `viewportChanged`, a Z/T change, a channel change,
a layer's visibility, a results attach or detach. Not on a results refresh
or a layer-view change — those change what is drawn, not where the user is
looking, and a stale check is about the user having moved on. `view.navigate`
and `view.snapshot` take an optional `expectedRevision`; when it does not
match, the command does nothing and answers `StaleContext`. This is how an
agent that wants to show something only if the user has not moved on says
so; an agent that does not care omits it (**author's call**: the November
proposal makes the check mandatory; optional costs the same to build and
keeps the simple client simple). The MCP server makes the check easy to ask
for (§7.3).

**Modal dialogs.** When `QApplication::activeModalWidget()` is non-null the
server answers every command except `viewer.describe` and `viewer.state`
with `Busy`, because a command executed inside a nested event loop acts on a
window the user cannot reach. The user answers the box; the client retries.

### 5.3 Commands, version 1

All coordinates are level-0 pixels of the current scene, `x` right and `y`
down, as everywhere in the viewer and in QuPath, origin at the upper-left
edge of the scene. **Conventions, stated once and written into
`docs/automation-protocol.md`:** a rectangle `{x, y, width, height}` is
half-open, covering `[x, x + width)` by `[y, y + height)`; a pixel at
integer `(column, row)` has its centre at `(column + 0.5, row + 0.5)`; a
snapshot's `rect` is the slide rectangle its image spans edge to edge, so
image pixel `(px, py)` has its centre at `(rect.x + (px + 0.5) / scale,
rect.y + (py + 0.5) / scale)` — the `+ 0.5` is what keeps a model's pointed
pixel from landing half a pixel off. Colours are `"#rrggbb"`. Indices are
0-based. A command that changes something returns the state it changed, so
the client never needs a second round trip to see it.

| command | params | result |
|---|---|---|
| `viewer.describe` | — | `{application:{name, version, pid}, protocolVersion, commands:[{name, description, params, result}]}` — `params` and `result` are JSON Schema objects |
| `viewer.state` | — | `{revision, slide: null \| {path, sceneIndex, slideId, associatedImage: null \| name}, loading, view, results:{attached, workspace}, selection: null \| {annotationId}, modalDialog}` |
| `slide.open` | `{path, scene?=0, driver?}` | the `slide.describe` result, once the open completed |
| `slide.close` | — | `{}` |
| `slide.describe` | — | `{path, driver, slideId, sceneIndex, sceneName, width, height, brightfield, channels:[{index, name, dataType, color, visible, intensity, displayRange:{min, max, auto}}], zSlices, tFrames, levels:[{index, width, height, scale}], magnification, compression, calibration:{micronsPerPixelX, micronsPerPixelY, source:"metadata"\|"manual"\|"none"}, scenes:[{index, name, width, height, channels}], associatedImages:[name], colorManagement, stain: null \| {preset, residual}}` |
| `slide.set_scene` | `{index}` | the `slide.describe` result |
| `view.get` | — | `{revision, rect:{x, y, width, height}, center:{x, y}, scale, z, t, viewportSize:{width, height}}` — `rect` is the visible slide rectangle, unclamped; `scale` is screen px per slide px |
| `view.navigate` | `{rect?, center?, scale?, z?, t?, margin?=0.05, expectedRevision?}` | `view.get` — `rect` fits the rectangle with that margin; `center` and `scale` set the view directly; `rect` with either is `-32602`; `z`/`t` range-checked |
| `view.fit` | — | `view.get` |
| `view.snapshot` | `{region?, maxEdge?=1500, waitMs?=5000, overlays?=true, savePath?, expectedRevision?}` | `{png: base64 \| null, width, height, rect, scale, z, t, revision, complete, savedTo?}` — see 5.5; `revision` is the state the picture was taken at |
| `channels.set` | `{channels:[{index, visible?, color?, intensity?, displayRange?: {min, max} \| "auto"}]}` | the `channels` array of `slide.describe` |
| `layers.list` | — | `{layers:[{id, name, visible, locked, opacity, annotationCount, active}]}` bottom first |
| `layers.set` | `{id, visible?, locked?, opacity?}` | `layers.list` |
| `layers.set_active` | `{id}` | `layers.list` |
| `annotations.list` | `{layer?, selected?=false, geojson?=false}` | `{annotations:[{id, type, label, classification, layerId, bounds, selected}], featureCollection?}` — with `geojson`, `featureCollection` is `core::annotationsToGeoJson` over exactly the listed annotations, the file the export would write |
| `annotations.select` | `{id: string \| null}` | `{selection: null \| {annotationId}}` |
| `annotations.show` | `{id}` | `view.get` — `showAnnotation`'s 15 % margin |
| `results.open` | `{workspace, attachAnyway?=false}` | `results.describe` |
| `results.close` | — | `{}` — the explicit close, which forgets the remembered attachment (ruling 2026-11-25) |
| `results.reload` | — | `results.describe` |
| `results.describe` | — | `{attached, workspace, live:{state:"off"\|"watching"\|"unavailable", reason}, layers:[{index, name, objectCount, unclassifiedCount, stageState, updating, classes:[{name, count, color}], view:{visible, fill, fillOpacity, colourByClass, hiddenClasses, colour}}], selection: null \| {id, layer, classes, measurements}}` |
| `results.set_layer` | `{layer: index \| name, visible?, fill?, fillOpacity?, colourByClass?, hiddenClasses?, colour?}` | `results.describe` |
| `results.set_class_color` | `{class, color}` | `results.describe` |

**Not here, on purpose:** anything that creates or changes an annotation,
anything that reads associated images (label and macro images are where a
patient name is printed), raising or moving the window, and quitting the
viewer.

### 5.4 Opening a slide

`slide.open` calls `MainWindow::openSlide(path, driver)` with the driver the
command gave or `driverIdForPath` (what `main.cpp` and drag-and-drop use, so
a DICOM folder opens the same way), then waits. Completion is decided from
the viewport's signals **connected after the call returns**, because
`openSlide` synchronously releases the previous slide and emits
`loadingFinished` for it before the worker starts:

- `slideOpened(path)` for the requested path: success. With `scene > 0`, the
  adapter now calls `MainWindow::setScene(scene)` — the Scenes panel's own
  path — and waits for the second `slideOpened`; a scene index at or past
  `scenes.size()` is `NotFound` after the first open, with scene 0 left open
  (**author's call**: the two-step reuses the only scene-switch path that has
  a slide id; teaching `openScene` to enumerate a file it has not opened is a
  change to the open path this round does not need).
- `errorOccurred(message)`: `Failed` with that message. The viewer still
  shows its box, since the user is looking at the window; the response is
  sent before the box opens because `MainWindow` queues the box.
  (Corrected 2026-12-28: this said the order of the signals did it.)
- `loadingFinished` without `slideOpened` for the requested path: another
  open or a close overtook this one — `Superseded`.

A second `slide.open` or `slide.set_scene` while one is pending is `Busy`
(**author's call**: letting it through would resolve the first as
`Superseded` with the viewer doing the right thing anyway, but a client that
fires two opens has a bug, and `Busy` tells it so).

### 5.5 Snapshots

`view.snapshot` without `region` captures the viewport as it is. With
`region: {x, y, width, height}` it first does what `view.navigate {rect}`
does, so the view moves and the user sees where the agent looked. It takes no
`z` or `t`; a client calls `view.navigate` first. (Corrected 2026-12-28: this
said they may come along, which the table in §5.3 never listed.)

Then: `update()`, and wait for the next `paintGL` that reports a complete
frame — no visible tile skipped and no texture upload pending — or for
`waitMs`. `ViewportWidget` gets a `frameRendered(bool complete)` signal
emitted at the end of `paintGL`, carrying the `tilesSkipped` count it already
keeps as a local (and the pending-upload count). On a complete frame, or at
the timeout, `grabFramebuffer()` renders the current state once more into an
FBO and returns the image in device pixels.

The image is scaled so its longer edge is at most `maxEdge` (default 1500,
hard maximum 4096 so a response stays a few megabytes), with
`Qt::SmoothTransformation`, encoded as PNG and returned base64 in `png`. With
`savePath` it is written there instead and `png` is null (`savedTo` carries
the path); the MCP uses the inline form, a script that wants files uses the
other. `rect` is the slide rectangle the image spans and `scale` the image's
pixels per slide pixel, so a pixel the model names maps back:
`slideX = rect.x + px / scale`. A viewport only partly on the slide reports
the unclamped rect, and the off-slide part is the grey surround, as the user
sees it.

`complete` is true when the frame skipped nothing. At the timeout the
response is error `1005 Timeout` with the whole result in `data`, so a client
that would rather have a blurry picture than none takes it from there and
knows what it got (**author's call**: an error rather than a result with
`complete:false`, because a model reading a result will not read the flag and
will describe stand-ins as tissue).

`overlays:false` suppresses `paintOverlay` for the grab, through a flag set
before `grabFramebuffer()` and cleared after it; `paintGL` consults the flag
once. The minimap, the scale bar and the Z/T slider are never in the image.
An associated image shown in the main view is `NoSlide` for every `view.*`
command.

Known limits, stated rather than solved: a built resident level that is not
ready is drawn from stand-ins and is not counted as skipped (CLAUDE.md,
built levels), so during the first minute on a pyramid-less slide `complete`
can be true over a coarser picture; and a frame's completeness says nothing
about the results overlay, whose objects arrive from a query thread — a
snapshot right after `results.open` may precede them. The second is closed
well enough by `results.describe`'s `updating` and the layer's `inView`
count being stable between two calls; the builder need not do more.

### 5.6 Channels, Z/T, layers, scene

- `channels.set` applies each patch to a copy of `slideInfo().channels`
  (`color` to the three floats, `displayRange` to `displayRange` with
  `userOverrideRange=true`, `"auto"` restores `autoDisplayRange` and clears
  the override, as the panel's Auto button does), then calls
  `MainWindow::applyChannelSettings(vector)`, which updates the Channels
  panel's widgets **as if the user had edited them** and sends the vector to
  the viewport through the existing wire. `ChannelMixerPanel` gets one method
  for that, `applyChannelSettings`, which does not reset the Reset All
  baseline (that is what `setChannels` is for, at open). An index outside the
  channel count is `NotFound`; a stain view's channels are the stain
  channels, as the panel shows them.
- `view.navigate` with `z` or `t` goes through `MainWindow::setZT(z, t)`,
  which range-checks against `numZSlices`/`numTFrames`, calls the viewport
  setters, and moves the Z/T slider with `setCurrentValues`.
- `layers.set` copies `annotations->layers()`, patches one, and calls
  `setLayers` — the Layers panel's own path, so the panel rebuilds, the
  autosave runs, and hiding the selected annotation's layer clears the
  selection as it does for the user. An unknown id is `NotFound`. Opacity is
  clamped to [0, 1] as the slider clamps it. On a read-only scene `visible`,
  `locked` and `opacity` all apply to the session and nothing is saved; the
  Layers panel itself allows only the eye there. (Corrected 2026-12-28: this
  said "exactly as for the user".)
- `slide.set_scene` is the Scenes panel lambda made a method:
  `MainWindow::setScene(index)`; the panel highlight follows.

### 5.7 Processing results

`results.open {workspace}` runs `openProcessingResults` without its dialog
and boxes: `ProcessorWorkspaceSource::open(dir)`, `provenance()`,
`core::decideAttachment(...)`. `RefuseScene` is `Refused` with the box's
text; `WarnSlideMoved` is `Refused` with the box's text and
`data.attachAnyway: true`, unless the command set `attachAnyway`; `Attach`
goes on to `attachResults`, `saveResultsSettings()`, and shows and raises the
Results tab — the user sees the tab open as if they had chosen the folder.
A folder with no `workspace.store` is `NotFound`; a `core::ResultsError` is
`Failed`. The remembered attachment, the reattach on reopen and the live
watch all behave as for a user attach, because it **is** the user attach
minus the dialog.

For the first scenario the client creates the workspace (the processor's
`Workspace.create`), attaches, **then** runs the stages: the live watch sees
each stage complete and refreshes. Attaching to a workspace a run is already
writing works too (AQ5), and a run that completed before the attach is
simply shown. The sequence is written out in §6.

`results.describe` is the service's `layers()`, `layerState(i)`,
`layerView(i)`, `liveState()` and `selectedDetails()` turned into JSON. The
per-class counts are whole-layer counts of completed stages, the legend's
numbers; counts inside a rectangle are the processor's query, not the
viewer's. `results.set_layer` and `results.set_class_color` go through new
`MainWindow` methods that apply to the service, save the views, repaint and
rebuild the Results tab — the path the tab's own checkboxes take.

### 5.8 Annotations

`annotations.list` walks `annotations->annotations()`, resolves each layer
through `core::effectiveLayerId`, and filters by `layer` and `selected`.
`type` is `core::typeOf` as the serializer names it (`rectangle`, `polygon`,
`ellipse`, `point`, `arrow`, `text`, `ruler`, `angle`, `region`). With
`geojson:true` the listed annotations go through `core::annotationsToGeoJson`
with the context the export builds (`slidePath`, `slideId`, scene,
calibration, layers), so a processor-side `Workspace.roi_from_geojson` reads
the collection as it is. `annotations.select {id}` is `setSelected` and fails
`NotFound` when the model refuses; `null` clears.

## 6. The two scenarios, as calls

**Classify cells in the annotated region.** The user has `JP2K-33003-1.svs`
open and a region drawn and selected.

```
viewer.state                       -> slide.path, sceneIndex, selection.annotationId
annotations.list {selected:true, geojson:true}
                                   -> featureCollection (one polygon feature)
# processor side (slideio_processor):
ws = Workspace.create(dir, slide, scene=sceneIndex)
rings = Workspace.roi_from_geojson(path_of(featureCollection))
results.open {workspace: dir}      -> attached, layers: []
ws.declare_stage(... PipelineSpec(polygon=rings).add("segment.tissue_detect"...))
ws.run_stage(...)                  # the viewer refreshes as each stage completes
results.describe                   -> layers[].classes[].count
view.snapshot                      -> the region with the classified cells drawn
```

**Locate the tumour.** The processor runs its segmentation over the whole
scene into a workspace; the agent reads the largest region's bounds from the
processor's query (`ws.objects(layer=...)`, `bounds`), then:

```
results.open {workspace: dir}
view.navigate {rect: bounds, margin: 0.1}
view.snapshot                      -> the model sees the region and the outline
```

Statistics are the processor's `summary`/`dataframe`; the viewer is not
asked.

## 7. Code shape

### 7.1 Application layer (Qt Core + Qt Network, no widgets)

- `app/JsonRpc.{h,cpp}` — pure. `parseRequestLine(const QByteArray&) ->
  std::variant<Request, ParseFailure>`, `resultMessage(id, QJsonValue)`,
  `errorMessage(id, code, message, data)`, the error-code constants.
- `app/AutomationServer.{h,cpp}` — a `QObject` around a `QLocalServer`.
  `bool listen(const QString& serverName)`, `void close()`,
  `void registerCommand(CommandSpec, Handler)`,
  `QJsonArray catalog() const`, `int clientCount() const`,
  `void setBusyCheck(std::function<std::optional<QString>()>)`, signals
  `clientCountChanged(int)` and `commandReceived(const QString& name, const
  QJsonObject& params)` for the status bar and the log.
  `CommandSpec{name, description, paramsSchema, resultSchema}`;
  `Handler = std::function<void(const QJsonObject& params, Responder)>`.
  `Responder` is a small shared handle: `result(QJsonValue)` or
  `error(code, message, data)`, at most one of them, a no-op once the
  connection is gone, so a handler that completes later (an open) never
  writes to a dead socket. Lines are split on `\n`; a connection that sends
  a line over 16 MiB is closed with one log line.
- `app/AutomationInstanceFile.{h,cpp}` — `InstanceRecord`, `writeInstance`,
  `removeInstance`, `listInstances(dir)`, `sweepInstances(dir, isAlive)`
  where `isAlive` is a `std::function<bool(qint64 pid)>` (the platform
  check in `infra`-free Qt Core code, or a fake in tests), so the sweep's
  rule is testable without a process.
- `src/app/CMakeLists.txt` links `Qt6::Network` PRIVATE; the top-level
  `find_package` adds `Network`; `_qt_libs_optional` on Linux loses `Network`
  to `_qt_libs_required`; `scripts/check-windows-qt-deploy.ps1` expects
  `Qt6Network.dll`; CLAUDE.md's "Qt6::Network is still unused" goes.

### 7.2 UI layer

- `MainWindow` public methods, the scripting surface: `openSlide` (exists),
  `closeSlide()`, `setScene(int)`, `setZT(int z, int t)`,
  `applyChannelSettings(const std::vector<core::ChannelInfo>&)`,
  `attachResults(const std::string& dir, bool attachAnyway)` (returns a small
  outcome enum plus message), `closeResults()`, `reloadResults()`,
  `setResultsLayerView(int, const core::ResultsLayerView&)`,
  `setResultsClassColour(const std::string&, core::Color)`,
  `calibration() const`, and accessors the adapter needs:
  `viewport()`, `annotationModel()`, `resultsService()`.
- `ui/AutomationCommands.{h,cpp}` — `void registerViewerCommands(
  app::AutomationServer&, MainWindow&)`: one static function per command,
  each a few lines of validate / call / convert. The schemas and descriptions
  live here, beside the handler they describe.
- `ui/AutomationJson.{h,cpp}` — pure, tested: `slideInfoJson(const
  SlideInfo&, const Calibration&, ...)`, `viewJson(const Viewport&, z, t)`,
  `parseNavigate(QJsonObject) -> NavigateParams | error`,
  `applyChannelPatches(vector<ChannelInfo>, QJsonArray) -> vector | error`,
  `applyLayerPatch(...)`, `snapshotTargetSize(QSize, int maxEdge)`,
  `annotationSummaryJson(...)`, `resultsJson(...)`, `typeName(AnnotationType)`.
- `ViewportWidget`: `showRect(const core::RectF&, double margin)`,
  `setView(double cx, double cy, double scale)` (both follow the
  `viewportChanged()` + `update()` pattern), `frameRendered(bool)` signal,
  `setOverlaysSuppressed(bool)`, `requestSnapshot(int waitMs, bool overlays,
  std::function<void(QImage, bool complete)>)` which owns the wait and the
  grab, and `lastFrameComplete()`. `setZSlice`/`setTFrame` and
  `setChannelSettings` gain a `zTChanged()` / `channelSettingsChanged()`
  signal, the two state changes nothing announces today, so the revision
  counter can hear them.
- `ui/AutomationRevision` — a counter in `MainWindow::Impl` bumped from
  the existing `slideOpened`/`slideClosed`/`viewportChanged`/`layersChanged`
  handlers, the results service's `onChanged`/`onRefreshed`, and the two new
  signals; read by `viewer.state`, `view.get` and the `expectedRevision`
  check.
- `ChannelMixerPanel::applyChannelSettings(const std::vector<ChannelInfo>&)`.
- `StatusBarManager`: the automation client count.
- `PreferencesDialog`: the Automation checkbox; `ui::AutomationSettings`
  (`automation/enabled`) read once at startup into a `MainWindow` member.

### 7.3 Python (`python/`, one package `slideio_viewer`)

- `slideio_viewer/client.py` — `list_instances()`, `connect(instance=None,
  launch=False, executable=None, timeout=10)`, `ViewerClient.call(method,
  **params)`, `ViewerClient.catalog`, `ViewerClient.snapshot()` returning
  bytes, `ViewerError` carrying code, message and data.
- `slideio_viewer/_transport.py` — a Windows named-pipe transport (the pipe
  is byte-mode, so `open(r"\\.\pipe\...", "r+b")` works without pywin32) and
  an `AF_UNIX` transport; both read lines and write lines; the builder
  measures a 4 MB response round trip on Windows before choosing the buffer
  strategy.
- `slideio_viewer/mcp_server.py` — `slideio-viewer-mcp` console script, stdio
  transport, built on the `mcp` package's low-level `Server` (not `FastMCP`,
  which derives a tool's schema from a Python signature and cannot take the
  catalog's JSON Schema as it is). On startup it connects (or launches with
  `--launch`), reads the catalog and registers one tool per command, name
  `viewer_<command with . as _>`, description and input schema from the
  catalog. `view.snapshot` returns an `ImageContent` plus the JSON without
  `png`; `slide.open` and `results.open` use a 120 s timeout, the rest
  30 s. A lost connection reconnects once per call.
  **Manual navigation takes priority** (the November proposal's rule): the
  navigate and snapshot tools get one extra boolean parameter,
  `only_if_unmoved`, default false. The MCP server remembers the `revision`
  of the last result it returned to the agent; with `only_if_unmoved` true
  it passes that as `expectedRevision`, so an agent that comes back after a
  long processor run to show its result does not yank a view the user has
  since moved, and a `StaleContext` answer tells the agent to ask the user.
  The tool descriptions say when to set it. The agent never has to track
  the number itself.
- `pyproject.toml` (`mcp>=1.2`, Python 3.10+, **no dependency on
  `slideio_processor`**: the viewer client stays installable anywhere the
  viewer runs, and the processor package, a C++ extension pinned to one
  SlideIO, is the combined server's dependency, not this one's), `tests/`
  with pytest over an in-memory fake transport, and
  `tests/test_live_viewer.py` marked `live`, skipped unless
  `SLIDEIO_VIEWER_EXE` and `SLIDEIO_VIEWER_TEST_SLIDE` are set — the first
  automated end-to-end checks the GUI has ever had (§10).
- **Delivery (author's call):** installed from a checkout,
  `pip install -e python/`, and documented that way; the unit tests join
  `.github/workflows/build-validation.yml`, which already sets up Python
  for Conan. A wheel on PyPI or a copy inside the viewer installer is the
  owner's call (§14, decision 5) and changes the release workflow, so it is
  not in this round.

### 7.4 Documentation

`docs/automation-protocol.md` is the protocol reference for anyone writing a
client in another language: framing, errors, every command with an example
request and response, the instance file. `README.md` gets an "Automation"
section pointing at it and at the MCP server's one-line setup. CHANGELOG
Unreleased: Added.

## 8. Security and data handling

- Same machine, same user, by the operating system: `UserAccessOption`,
  the instance folder under the user's local app data, no secret of the
  viewer's own. The listener is reachable from nothing outside the session.
  *Note 2026-12-28:* Qt 6.7.3 does not give this on Windows by itself. It
  creates the pipe without `PIPE_REJECT_REMOTE_CLIENTS`, so SMB carries it to
  other computers. The server therefore keeps a connection only when
  `GetNamedPipeClientComputerNameW` fails with `ERROR_PIPE_LOCAL`, and drops
  every other one unanswered with a warning in the log. This check is
  access-control code and needs Security review.
- A snapshot is a rendering of a slide and may be PHI under the HIPAA
  Security Rule and personal data under the GDPR. It travels to the client
  process on the same machine and from there wherever that client sends it,
  which for the MCP is a model endpoint: that is the deployment's decision
  and the MCP's documentation says so in its first paragraph. The viewer
  never renders associated images for a client, and `slide.describe` lists
  their names only.
- Paths, slide ids and workspace folders appear in command logs, as they
  already do in the open log lines (owner decision 2026-11-27: the viewer
  runs in a secure environment).
- The viewer links Qt Network for a local socket only; no `QNetworkAccessManager`,
  no TCP.

## 9. Reserved for later, so version 1 does not block it

- Server-to-client notifications (`view.changed`, `results.refreshed`,
  `slide.opened`) as JSON-RPC notifications on a connection that sent
  `viewer.subscribe`. The framing allows a message without `id` in either
  direction; version 1 clients ignore one.
- `view.snapshot {region, level}` rendered off-screen (§4.3 B).
- `annotations.create` / `update` / `delete` through the undo stack, as the
  user's own creates go.
- The embedded interpreter binding the same `MainWindow` methods.

## 10. Tests

- **app-tests**: `JsonRpcTest` (framing, every error shape, ids of every
  JSON type, a notification), `AutomationInstanceFileTest` (write, parse,
  sweep with a fake probe, a malformed file is skipped), `AutomationServerTest`
  — the first test in the repository to create a `QCoreApplication` (never a
  `QApplication`; CLAUDE.md's rule is about widgets): listens on a
  per-test name, connects a `QLocalSocket`, round-trips a command, pipelines
  two, gets `-32601` for an unknown method, `Busy` from a busy check, a
  deferred `Responder` after the socket closed (no crash, no write), the
  catalog listing every registered command with non-empty description and a
  schema that parses, and a 4 MB result line.
- **ui-tests**: `AutomationJsonTest` for every pure function in §7.2, with a
  `SlideInfo` fixture of a 3-channel fluorescence scene and one of an RGB
  scene, a stain view, a manual calibration; `snapshotTargetSize` at the cap,
  below it, and at the 4096 ceiling; channel patches that set, unset and
  `"auto"`; a layer patch of an unknown id.
- **Python**: unit tests with a fake transport (catalog to tools, snapshot
  to image content, error mapping, instance choice with zero, one and two
  instances); the `live` test module.
- The `live` module is the manual group below, run by `pytest -m live`
  against the installed viewer, so it can be re-run whenever this area
  changes.

## 11. Manual checks — group AU

Against the installed viewer, `JP2K-33003-1.svs`, a multi-scene file, a
fluorescence file with Z slices, and the tissue workspace under
`D:/Projects/slideio/processing-results`. The `live` tests cover AU1-AU9;
AU10-AU17 need a hand.

- AU1 Start the viewer, then `list_instances()` shows it; `viewer.describe`
  lists every command in §5.3 with a description and schema.
- AU2 `slide.open` from the client: window title, Scenes, Properties and
  Channels panels follow; result matches the Properties panel.
- AU3 `slide.open {scene: 1}` on the multi-scene file: scene 1 shown, the
  Scenes panel highlight on it; `{scene: 9}` is `NotFound` with scene 0 open.
- AU4 `view.navigate {rect}` then `view.snapshot`: `complete:true`, the PNG
  is the rectangle (compare against the screen), `rect`/`scale` map a chosen
  nucleus back to within a pixel.
- AU5 `view.fit`, then `view.snapshot` with a short `waitMs`: either
  `Timeout` with the result in `data`, or `complete:true`. On the large PIT
  slide it is `complete:true` even while the levels are being built, which is
  the limit §5.5 states. The live test accepts either. (Corrected 2026-12-28:
  this expected `Timeout` on the PIT slide.)
- AU6 Fluorescence slide: `channels.set` hides one channel and recolours
  another; the Channels panel shows both changes; Reset All restores the
  open-time values, not the automated ones.
- AU7 `view.navigate {z: 3}`: the Z slider moves; `{z: 99}` is `-32602`.
- AU7a `view.get`, pan by hand, `view.navigate {rect, expectedRevision:
  <the old one>}`: `StaleContext`, the view unmoved; without
  `expectedRevision` it moves.
- AU8 `layers.set {id:"diagnostic", visible:false}`: annotations vanish, the
  Layers tab's eye unticks, the selection on that layer clears; `visible:true`
  brings them back.
- AU9 `results.open` with the tissue workspace: the Results tab opens;
  `results.describe` counts equal the tab's; `results.set_layer {visible:false}`
  unticks the tab; `results.close` forgets the attachment (reopen the slide:
  not reattached).
- AU10 `Workspace.create` for the open scene, `results.open`, then run
  `tissue_detection.py` into it: the overlay appears without Reload within a
  second of the stage completing; `results.describe` matches the script's
  object count.
- AU11 Two viewers: two instance files; `connect()` raises naming both;
  `connect(instance=pid)` reaches the right one (open a different slide in
  each).
- AU12 Preferences: untick *Allow local automation clients*: the connected
  client is dropped, a new `connect()` fails; tick it: it connects again.
- AU13 Open Tools > Preferences and leave it up: `view.get` is `Busy`,
  `viewer.state` reports `modalDialog:true`.
- AU14 `slide.open` of a file that is not a slide: `Failed` with the box's
  text, and the box is on screen.
- AU15 Kill the viewer from Task Manager; start it again: the stale instance
  file is gone and only the new one is listed.
- AU16 Scenario 1 end to end in Claude Code with `slideio-viewer-mcp`
  configured and the processor run the way its examples are run today —
  Claude Code invoking `slideio_processor` from its own shell, in an
  environment where that package is installed: draw a region, ask for the
  tissue in it, see the overlay, ask for the counts. The viewer tools come
  from the MCP; the processing comes from the shell until the combined
  server exists (§14, decision 1).

- AU17 Start `slide.open` of a slide that opens slowly from the client, then
  open another slide by hand before it finishes: the client raises
  `Superseded`, and the window shows the slide opened by hand.

### §11 results — 2026-12-28

Run on Windows against the installed build, the night of 2026-12-28 to 29. The
desktop was in use, so except for AU17 the window was driven by UI Automation and
by messages posted to its own windows, not by the real mouse and keyboard.

- AU1-AU9: pass. `pytest -m live`, 13 of 13. AU5 was `complete:true` on the
  fitted view and `Timeout` on an unloaded region of the PIT slide.
- AU10: not run. No live test covers it and this run did not include it.
- AU11: pass. Files `32600.json` and `36096.json`. `connect()` raised
  `AmbiguousViewer: several viewers are running, pass instance=<pid>: 32600,
  36096`. With a different slide opened through each pid, `viewer.state` and the
  window title of each viewer named its own.
- AU12: pass. After the untick and OK the client's next call raised
  `ConnectionError: the viewer closed the connection`, the instance file was
  gone and `connect(instance=pid)` raised `NoViewer`. After the tick and OK the
  file was back and a new client connected.
- AU13: pass. `view.get` was `Busy` with `reason` "a dialog is open", and
  `viewer.state` reported `modalDialog: true`. After Escape both recovered.
- AU14: pass. `Failed: Failed to open slide: ... Cannot find driver for file
  .../not-a-slide.txt. Try to define driver manually.` The "Error" box was on
  screen with the same text, and Escape closed it.
- AU15: pass. After `taskkill /F` the file `36096.json` stayed and
  `list_instances()` left it out. The next viewer to start removed it and was the
  only one listed.
- AU16: for the owner. The MCP configuration is in `python/README.md`:
  `{"mcpServers": {"slideio-viewer": {"command": "slideio-viewer-mcp"}}}`.
- AU17: pass, with File > Recent Files and another slow slide. The client raised
  `Superseded: another open or a close replaced this one`, and `viewer.state` and
  the title named `CMU-1-Small-Region.svs`. The PIT slide opens in under a second,
  so a 6 GB ND2 file not read before was used. File > Open was not usable: the
  viewer reported a modal dialog, but Windows did not draw the native file dialog
  within 90 s, also with the viewer in the foreground or started from Explorer.
  The cause is not known; File > Open needs a check by hand.

Three changes of the review's fix wave had only been read until now:

- Hiding or locking a layer with `layers.set` during a move drag: pass. The shape
  stayed where it was while the button was still held and moving, and each
  interrupted drag was one undo step. A drag that was not interrupted followed
  the pointer to its release.
- Switching the workspace to a folder with other layers: pass. The revision went
  from 5 to 6. An OK that changed nothing left it at 5.
- `slide.set_scene` while an import is reading: not run. The import starts from
  the native file dialog, which did not appear.

## 12. Left to the builder

- The exact JSON Schema vocabulary (draft 2020-12 keywords only, as the
  `mcp` package accepts them).
- How `Responder` and the pending-open bookkeeping are kept
  (a `QPointer`-guarded lambda per open is the existing pattern,
  `ViewportWidget.cpp:3187-3213`).
- The Windows pipe read strategy in the Python transport (§7.3).
- Whether `results.set_layer` accepts the layer name, the index, or both;
  the table says both.
- The wording of the Preferences checkbox's tooltip and the status-bar text.

## 13. Author's calls

1. The endpoint is on by default, with a Preferences checkbox to turn it
   off, because the client must reach a viewer the user started normally.
2. A snapshot is the viewport, after a complete frame; a region snapshot
   moves the view. Off-screen rendering is reserved (§4.3, §9).
3. A timed-out snapshot is an error carrying the picture, not a result with a
   flag.
4. `slide.open` with a scene is two opens; a second open while one is pending
   is `Busy`.
5. Commands are refused while a modal dialog is up.
6. No notifications in version 1.
7. Annotations are readable, not writable.
8. Tools are generated from the viewer's catalog; two are special-cased by
   name.
9. The Python package lives in this repository under `python/`, versioned
   with the protocol it speaks.
10. The server is in the app layer and is the first test that makes a
    `QCoreApplication`.
11. The revision check is optional per command (`expectedRevision`), not
    mandatory as the November proposal has it.
12. Where this design departs from the November proposal (§4.5), the
    owner's request of today and the processor roadmap of 26 December were
    taken as the later word.
13. Instance liveness is by process id, not a connect probe (builder
    check: a briefly busy UI thread must not get its instance file swept).
14. The MCP server uses the `mcp` package's low-level `Server` API, since
    the tools' schemas come from the catalog, not from Python signatures.
15. `slideio_viewer` does not depend on `slideio_processor`; it is installed
    editable from the checkout, and its unit tests run in CI.
16. Taken from the November proposal on the owner's instruction
    (2026-12-28): the half-open rectangle and pixel-centre conventions,
    a `name` on every error, a Disconnect action, and `only_if_unmoved` on
    the MCP's navigate and snapshot tools. The revision counts viewing-context
    changes only, so a results refresh does not make an agent's navigate
    stale.

## 14. Decisions for the owner

1. **Where the combined server lives.** This design ships `slideio-viewer-mcp`
   (viewer tools only) in this repository. The server the roadmap describes —
   processor tools, SlideIO tools and viewer tools together — would import
   `slideio_viewer` and `slideio_processor`. The author's recommendation is a
   separate repository for it, started once the processor's own MCP exists;
   the alternative is to grow `python/` here into that server now.
2. **Default on, no token.** Call 1 above and §4.5. The November proposal
   wants the endpoint off by default behind a pairing token; this design
   relies on the user-level ACL of the pipe or socket and the 2026-11-27
   secure-environment ruling. Choosing the proposal's way adds a Preferences
   pairing action, a token the client reads from the instance file, and a
   security review of that code.
3. **Snapshot scope, and no raw region read.** Call 2 above and §4.5. If
   the first scenario needs a picture sharper than the window, or the
   combined server should get its analysis pixels from the viewer rather
   than from the SlideIO bindings, say so: §4.3 B and the proposal's
   `slide.read_region` become the follow-up.
4. **Opening slides from outside.** The proposal keeps file and scene
   changes a user operation; this design makes them commands because the
   request lists "open a slide" first. A viewer that an agent can point at
   any file the user can read is the consequence.
5. **How the Python package reaches a user.** Editable install from a
   checkout this round (§7.3). If the MCP server should be configurable
   without a source tree, a wheel or an installer copy is a release-workflow
   change to schedule.
6. **Who runs the processor in scenario 1.** This round: the agent's own
   shell, with `slideio_processor` installed beside the viewer client
   (AU16). If a minimal processor tool should ship in `python/` now rather
   than wait for the combined server, that is a scope addition of about the
   size of the viewer MCP.
