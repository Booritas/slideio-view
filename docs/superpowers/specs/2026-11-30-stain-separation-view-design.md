# Stain separation view — design

Date: 2026-11-30
Status: draft for approval
Branch: `feature/stain-separation-view`
Depends on: SlideIO `StainSeparationWrap` (pinned at `c56bd092`, commit `7c405a4`)

## 1. Intent

SlideIO can now split a brightfield RGB scene into one float channel per stain
(colour deconvolution, Ruifrok–Johnston, ImageJ's matrices). Its own design
names "view the hematoxylin (or any stain) channel in slideio-view" as the
first use and leaves how the stains look to the viewer. This round is that
viewing use: a pathologist looking at an H&E or IHC slide can switch the view
to the separated stains, look at one stain alone, set its contrast, and switch
back — without losing their place, their annotations or their undo history.

Measuring stain amounts inside annotations (mean / integrated OD per stain in
the properties panel and the measurements CSV) is the obvious next round and
is built on the same stain scene; it is out of scope here.

## 2. Goals

- View › Stain Separation submenu: **RGB (off)**, **H&E**, **H-DAB**,
  **H&E-DAB**, a **Show Residual Channel** check, and **Toggle Stains**
  (`Ctrl+Shift+S`).
- Each stain drawn as a tinted additive layer through the existing
  multichannel (fluorescence) render path, listed by name in the Channels pane
  with visibility, colour, intensity, display range, Auto and histogram, as any
  float channel is today.
- Colour Management stays an independent on/off: with it on, stains are
  separated from the colour-managed (sRGB) image; with it off, from the raw
  pixels. Toggling it keeps the stain mode (in a stain mode the toggle is a
  view-preserving reopen, §6.2).
- Status bar shows the stain mode whenever one is on.
- Annotations, undo history, viewport position and zoom survive a switch.

## 3. Non-goals

- Measuring stain amounts (next round).
- Custom stain vectors (SlideIO supports `setCustomStains`; the viewer needs an
  entry dialog — later).
- Per-slide stain vector estimation (Macenko/Vahadane) — belongs in
  slideio-processor per SlideIO's spec.
- A "brightfield-look" rendering (each stain as its own colour on white,
  subtractive). Additive on black is what the render path does today; a
  subtractive look is a possible later display option.
- Keeping the user's per-stain channel settings across a switch away and back.
  Each switch re-runs display-range detection (see §6.6).
- Stain views of associated images (label, macro, thumbnail).
- A pixel-value readout of stain amounts under the cursor.

## 4. Anti-goals

- **A stain view that can be mistaken for the real colours.** The status bar
  and the Channels pane always say a stain mode is on.
- **A stain mode carried silently onto another slide.** An IHC slide opened in
  H&E mode would look plausible and be wrong. Every slide and every scene
  switch opens in RGB.
- **Slide Properties describing the stain output as if it were the file.**
  Properties and Metadata describe the file; only the Channels pane describes
  what is drawn (same principle as built levels never touching
  `slideInfo().levels`).
- **A switch that costs annotation work.** The switch must go through the
  path that flushes before it resets (`closeSlide()` → `endSlide()` first).
- **A built-level cache hit serving one stain rendition for another.**

## 5. Approaches

The user chose the viewer-level approach on 2026-11-30: a stain mode alongside
Raw and Managed (over "measurement only" and "stains as an extra scene"; the
extra scene was dropped because annotations, calibration and ICC overrides
are all keyed by scene index). Inside that choice there were two ways to build
the switch:

| | Mechanism | Trade-off |
|---|---|---|
| **A (chosen)** | **Reopen.** The stain rendition is a parameter of the open, like a per-slide ICC override. Switching calls the same reopen path an ICC change uses (`reopenCurrentScene`, `UndoContext::Preserve`), with the view restored. | One `SlideInfo` per open, so channel list, display-range detection, histograms, overview, built levels and the tile cache all stay correct with no new mode-dependent state. Cost: a switch takes as long as a reopen of that scene (typically one to a few seconds; a pyramid-less slide whose built levels are not in the disk cache rebuilds them), and the RGB tiles are not kept for an instant switch back. |
| B | **Live rendition.** Extend `ColorMode` into a rendition carried in every `TileKey`, and make `SlideInfo`/channel settings per rendition inside `ViewportWidget`. | Instant switch back and forth, both renditions cached. But `ViewportWidget` holds one `slideInfo` that the painter, the overview, histograms, the Channels pane and built levels all read; making it per-rendition touches all of them, and lazy per-rendition display-range detection is new machinery. |

In a stain mode the Color Management toggle becomes a reopen as well, because
the open-time pass (ranges, histograms, overview) must read the image the view
draws (§6.2); in RGB it stays live.

A is the builder's call, made because the reopen path is already proven for
the ICC-override change (annotations, undo, lock, flush) and B's cost lands in
the most intricate class in the codebase. **B remains the upgrade path** if the
switch proves too slow in use; nothing in A blocks it.

## 6. Design

### 6.1 Core: `StainRendition` (`core/StainRendition.{h,cpp}`)

Core cannot see SlideIO, so it carries its own description:

```cpp
enum class StainPreset { None, HE, HDAB, HED };
struct StainRendition { StainPreset preset = StainPreset::None; bool residual = false; };
```

Pure, tested functions:

- `bool stainSeparationApplies(int numChannels, DataType dt, bool fluorescenceHint, bool isAuxImage)` —
  3 channels, `Byte` or `UInt16`, not `fluorescenceHint`, not an associated
  image. Mirrors SlideIO's own input check plus the viewer's own limits; a
  slide that passes here and still fails SlideIO's bind is handled by §6.7.
- `bool residualAllowed(StainPreset)` — true for HE and HDAB only (SlideIO
  rejects a residual on a three-stain matrix at bind time).
- `StainRendition effectiveRendition(StainRendition)` — drops `residual` where
  not allowed, so a remembered "residual on" never reaches a HED bind.
- `std::string stainRenditionTag(StainRendition)` — `""` for None, else
  `"HE"`, `"HE+R"`, `"HDAB"`, `"HDAB+R"`, `"HED"`. Used in the cache key and logs.
- `std::string stainPresetDisplayName(StainPreset)` — `"H&E"`, `"H-DAB"`,
  `"H&E-DAB"` for menu and status bar.
- `void assignStainChannelColor(ChannelInfo&, int index)` — by SlideIO's
  channel name: Hematoxylin blue-violet, Eosin pink, DAB brown, Residual grey;
  an unknown name falls back to `assignDefaultFluorescenceColor`. Exact RGB
  values are the builder's call; they must be distinguishable when overlaid
  additively on black.

### 6.2 Infra: the adapter builds the stain scenes

`SlideIOAdapter` gains a `core::StainRendition` constructor parameter (scene
constructor only; the associated-image constructor never takes one), passed
the way `SuppliedColorProfile` is.

**In a stain mode the colour mode is a parameter of the open, not a live
toggle.** Today the adapter is always constructed in Raw and `MainWindow`
switches it to Managed only in the `slideOpened` handler
(`MainWindow.cpp:1301`), after the open-time pass that detects display ranges,
computes histograms and renders the overview. For 8-bit RGB that has never
mattered, because it is drawn at its native range; for Float32 stains it would
mean ranges, histograms and minimap measured on the raw-pixel stains while the
view draws the colour-managed ones. So the stain rendition is passed together
with the colour mode the open is for, and the adapter is constructed in that
mode.

With a non-None rendition, after `buildManagedScene` runs as today, the
adapter builds **exactly one** stain scene:

- colour mode Raw: `m_stainScene = transformScene(m_scene, [sep])`;
- colour mode Managed (only reachable when the managed scene exists):
  `m_stainScene = transformScene(m_scene, [cm, sep])`, with `cm` configured
  exactly as `buildManagedScene` configures it (factor that configuration out
  so the two cannot drift). Built from the origin with a two-element list, not
  by transforming the already-transformed managed scene, because that is the
  composition SlideIO tests.
- `sceneForMode` returns `m_stainScene` for the colour mode it was built for.
  `setColorMode` with the other mode is never issued in a stain view (§6.4);
  treat it as a programming error (assert in debug, log and keep the built
  mode in release) rather than falling back to an RGB scene whose buffers
  would not match `SlideInfo`.
- The unreliable-level fallback in `readTile`, which picks the level list by
  comparing the scene pointer with `m_managedScene` (`SlideIOAdapter.cpp:1239`),
  must treat `m_stainScene` as built on whichever base it was built on.

Building one scene per open also means there is no partial failure: either the
stain scene binds, or the open falls back to RGB per §6.7.
- `slideInfo()` in stain mode: `numChannels` and `channels` from the stain
  scene (`getNumChannels`, `getChannelName`, `getChannelDataType` → Float32),
  `channelDataType = Float32`, `isBrightfield = false` (additive on black),
  stain colours from §6.1. Colour-management availability, profile info and
  everything describing the file are computed from the RGB scene as today, so
  the Color Management item stays enabled on a stain view.
- The file's own channel count and type are kept beside it (field name the
  builder's call, e.g. `SlideInfo::fileChannels`/`fileChannelDataType`) for
  Slide Properties and Metadata, which must keep describing the file (§4).
  `SlideInfo` gains `StainRendition stainRendition` so every reader can tell.

`StainSeparationWrap` configuration: `setPreset`, `setResidual`,
`setBackground(0)` (auto). Every bind error surfaces at `transformScene`.

### 6.3 Built levels and their disk cache

`planBuiltLevels` and `BuiltLevelAccumulator` already size by
`dataTypeSize` and handle Float32, so a stain view of a pyramid-less slide
gets built levels with no change; a 3-channel Float32 level is four times the
bytes of RGB, so fewer levels fit the 256 MiB resident budget — accepted.

`BuiltLevelCacheKey` gains `std::string stainTag` (from `stainRenditionTag`),
written to `header.json`, hashed into the directory name and **compared field
by field**. It is required, not cosmetic: HE with residual and HED are both
3 × Float32, so channel count and type alone cannot tell them apart. Bump
`kBuiltLevelCacheFormatVersion` to 4 so no entry written without the field is
ever compared against one with it.

### 6.4 UI: the switch

`MainWindow` owns the menu and a per-window `StainRendition currentStain`
plus a remembered `lastStainPreset`/`lastResidual` (QSettings
`view/stainPreset`, `view/stainResidual`; read once at startup, written on each
user choice — like the category list, a preference, not on the undo stack).

```
View
  ✓ Color Management            Ctrl+Shift+I
    Stain Separation           ▸   ● RGB (off)
                                   ○ H&E
                                   ○ H-DAB
                                   ○ H&E-DAB
                                   ───────────
                                   ☐ Show Residual Channel
                                   ───────────
                                   Toggle Stains   Ctrl+Shift+S
```

- The four modes are an exclusive `QActionGroup`. Choosing one that differs
  from `currentStain` calls `ViewportWidget::setStainRendition(r)`, which
  stores it and runs the reopen with the view preserved (§6.5).
- **Color Management in a stain mode** stays the same menu item and the same
  remembered global preference, but instead of `ViewportWidget::setColorMode`
  it runs the same view-preserving reopen as a stain switch, with the new
  colour mode as a parameter of the open (§6.2). In RGB it stays the live
  toggle it is today.
- **Toggle Stains**: RGB → `lastStainPreset` (default H&E the first time);
  any stain → RGB.
- **Show Residual Channel**: enabled only when the selected preset allows it
  (`residualAllowed`); toggling it while a two-stain mode is on reopens.
  Its checked state is remembered independently of the preset, and
  `effectiveRendition` drops it for HED.
- The whole submenu and the toggle are disabled when no slide is open, when an
  associated image is showing, or when `stainSeparationApplies` is false; the
  submenu's tooltip states the reason (tooltips are already made visible on
  the View menu for the Color Management item).
- **Every open that is not a stain switch or an ICC reopen of the same scene
  resets `currentStain` to None and checks RGB** — another file, another scene,
  Ctrl+W, Recent Files. The reopen for an ICC profile change keeps the stain
  rendition (same slide, same scene).
- Status bar: a `StatusBarManager` indicator `Stains: H&E` (or `H&E + residual`),
  hidden in RGB, beside the existing colour-managed indicator.
- Channels pane: its title or a header line reads `Stain separation — H&E` in a
  stain mode so the pane cannot be read as file channels.

### 6.5 Keeping the view across the switch

`reopenCurrentScene` today re-fits. The stain switch must restore the
viewport's centre (in level-0 slide coordinates) and scale after the new open
installs, plus the current Z/T. Carry them as an optional "restore view" on the
open, applied when the result is installed instead of the fit. Whether the ICC
reopen also adopts this is the builder's call; adopting it is harmless.

Everything else the reopen already does applies unchanged: `closeSlide()`
flushes annotations first, the lock is released and re-taken, the undo stack is
preserved (`UndoContext::Preserve`), a pending trace / text edit / angle is
committed or discarded exactly as on any close. Selection may be dropped.

### 6.6 Display ranges

The open's display-range detection pass already handles Float32 and runs on
the stain scene like any other. Two rules for stain channels:

- The detected minimum is raised to 0 when negative. Negative amounts are
  pixels off the stain plane (SlideIO deliberately does not clamp); a negative
  display minimum lights the background faintly in every stain colour.
- `rendersNativeRange` stays false for Float32, so detection decides the range.

Put the clamp in a pure core function (e.g. `stainDisplayRange`) next to
`DisplayRangePolicy`, tested; applied only when `stainRendition` is not None.

### 6.7 Failure

If building the stain scene throws (a slide that passed `stainSeparationApplies`
but SlideIO refuses), the open must not fail: log at info, open the RGB view,
reset the menu to RGB, and say so in the status bar
(`Stain separation unavailable: <SlideIO message>`). Implement by retrying the
open without the rendition, or by the adapter falling back and reporting it in
`SlideInfo` — builder's call; the user-visible result is the same.

### 6.8 Minimap and thumbnails

The open-time overview is rendered from the scene being opened, so in a stain
mode the minimap shows the stain rendition with the same channel settings.
This changes what was said in conversation (minimap stays RGB): keeping it RGB
would need a second overview pass on every switch, and a minimap that matches
the main view is not worse. The Scenes panel thumbnails are built per scene
independently and stay RGB.

## 7. Testing

**core-tests** — `stainSeparationApplies` (3×Byte yes; 3×UInt16 yes; 3×Byte
with fluorescence hint no; 1, 4 channels no; Float32 no; aux image no);
`residualAllowed`; `effectiveRendition` drops residual for HED and keeps it for
HE/HDAB; `stainRenditionTag` values distinct for all five renditions;
`assignStainChannelColor` known names and fallback; `stainDisplayRange` clamps
a negative minimum and leaves a positive one; `BuiltLevelCacheKey` inequality
on `stainTag` alone and the format version is 4.

**infra-tests** — a SlideIOAdapter on an existing 8-bit RGB test slide with
each rendition: channel count (HE 2, HE+R 3, HDAB 2, HED 3), names, Float32
type, `isBrightfield` false, file channel fields unchanged, and `readTile`
returning Float32 data of the right size in both Raw and Managed modes (where
the test slide has a profile); None leaves today's behaviour byte for byte.
A fluorescence / non-RGB fixture constructed with a rendition reports the
§6.7 fallback rather than throwing.

**Manual, group AP** (recorded in §9 of this spec when run):

1. H&E slide → View › Stain Separation › H&E: two channels Hematoxylin and
   Eosin, tinted, nuclei bright in the Hematoxylin colour; position and zoom
   unchanged.
2. Hide Eosin in the Channels pane: hematoxylin alone.
3. Ctrl+Shift+S back to RGB and again to H&E: same place both times.
4. Color Management on/off while in H&E: view stays stain at the same place,
   reopened on the new input; the Channels pane's detected ranges and the
   minimap change with it (they are measured on the image now drawn); status
   bar shows both indicators.
5. Show Residual Channel with H&E: third channel "Residual"; switch to
   H&E-DAB: residual item disabled, three channels without it.
6. Draw an annotation, switch stain mode, Ctrl+Z: the annotation is removed —
   undo history survived the switch; reopen the slide later and the saved file
   agrees.
7. Open another slide: it opens in RGB, menu shows RGB; Ctrl+Shift+S goes to
   the preset used last.
8. Fluorescence slide and an associated image: submenu disabled with the
   reason in its tooltip.
9. Slide Properties in a stain mode still lists the file's channel count and
   type.
10. Pyramid-less slide with the built-level cache on: H&E builds levels; a
    second open in H&E hits the cache; RGB still hits its own entry; HE+R and
    HED do not hit each other's.
11. Restart the viewer: last preset and residual choice remembered, slide
    opens in RGB.
12. Press Ctrl+Shift+S three times quickly on a large slide: the final view,
    the menu's check and the status bar agree.
13. Start a polygon trace, an angle, and (separately) a text edit, then switch
    stain mode: the trace and the angle are discarded and the text is
    committed, exactly as on Ctrl+W.
14. Open a scene in a second instance (lock contention) and switch stains in
    that instance: still read-only, annotations still shown.

## 8. Left to the builder

- Exact tint RGB values; field names for the file's channel description.
- Retry-without-rendition vs adapter fallback for §6.7.
- Whether the ICC-change reopen also restores the view (§6.5).
- Whether `ViewportWidget::setStainRendition` or `MainWindow` owns the
  "reset to RGB on any other open" rule, as long as it is one place and the ICC
  reopen is excluded.
- Wording of the Channels pane header and status texts.

## 9. Manual checks — results (2026-11-30)

Run by the implementing agent against the installed build of `108fcbb`
(`build/install/release/bin/slideio-viewer.exe`, same timestamp as the build
tree's, 2026-11-30 20:26), driven by scripted keyboard, menu and viewport
clicks, with state read from the log, the window title, `QSettings`, the
annotation file on disk and screenshots. Fixtures: `JP2K-33003-1.svs` (H&E,
15374x17497, 3 levels, embedded ScanScope v1 profile), `CMU-1-Small-Region.svs`,
`08_18_2018_enc_1001_633.czi` (6-channel fluorescence) and the pyramid-less
`PIT_01_00035_01.tiff` (79754x27955, 1 level). The level cache was on
(`D:/Projects/slideio/cache`).

**13 pass, 0 fail, 1 partly run** (AP8: its fluorescence half passes, its
associated-image half is not run and needs the owner).

| # | Verdict | What was observed |
|---|---|---|
| AP1 | pass | At 11.4x, View › Stain Separation › H&E: log `stain-separated view 'HE' from raw input, 2 channels`, Hematoxylin (0.20,0.30,1.00) and Eosin (1.00,0.30,0.40); Channels pane headed "Stain separation — H&E" with those two rows; nuclei bright blue-violet; zoom indicator still 11.4x (28.5%) and the same tissue at the same screen positions; status bar "Stains: H&E". Detected ranges 0–1.206 and 0–1.047. |
| AP2 | pass | Unticking Eosin in the Channels pane (the click did reach the dock) left hematoxylin alone, "1 visible". The minimap did not follow the visibility change (see below). |
| AP3 | pass | Ctrl+Shift+S: log `'' from raw input (was 'HE')`, RGB at 11.4x, same place, no stain indicator; again: `'HE' ... (was '')`, H&E at the same place. |
| AP4 | pass | Ctrl+Shift+I in H&E: `'HE' from managed input (was 'HE')`, `stain-separated view 'HE' from managed input`; ranges moved to 0–1.357 / 0–1.420 (raw: 1.206 / 1.047); minimap lighter; same place; status bar "sRGB" and "Stains: H&E" side by side. Toggling back reopened from raw input with the raw ranges exactly restored. `view/colorManagement` followed (true, then false). |
| AP5 | pass | In H&E the residual item was enabled; ticking it: `'HE+R'`, third channel "Residual" (0.80,0.80,0.80). H&E-DAB: `'HED'`, channels Hematoxylin, Eosin, DAB (1.00,0.70,0.10), no Residual; the residual item greyed, still showing its remembered tick; status "Stains: H&E-DAB". |
| AP6 | pass | Drew a rectangle in RGB (file: 1 annotation), switched to H&E-DAB (file still 1, rectangle shown on the stain view), Ctrl+Z removed it (file: 0); Ctrl+Y brought it back (file: 1) and Ctrl+Z removed it again (file: 0). Reopening the slide later showed "Annotations (0)", agreeing with the file. |
| AP7 | pass | From H-DAB + residual, File › Open `CMU-1-Small-Region.svs`: opened RGB, 3 channels, menu checked RGB (off), no stain indicator. Ctrl+Shift+S went to `'HDAB+R'` (the preset and residual used last); status "Stains: H-DAB + residual". |
| AP8 | partly run | **Fluorescence: pass** — on the CZI the Stain Separation item was greyed with the tooltip "Stain separation needs an 8- or 16-bit RGB brightfield slide."; Ctrl+Shift+S there logged nothing. **Associated image: not run — needs owner.** Double-clicking the SVS's Thumbnail in the Associated Images dock opened it in a separate "Thumbnail" window, leaving the main view on the scene, so the main window's submenu correctly stayed enabled (and Ctrl+Shift+S then applied to the scene). No route that shows an associated image in the main view was found quickly enough to check the disabled state there. |
| AP9 | pass | In H&E (and every stain mode used) the Properties panel kept Pixel type uint8 and Channels 3 — the file's values — while the Channels pane listed the stains. |
| AP10 | pass | `PIT_01_00035_01.tiff`: RGB built 4 resident of 6 levels and saved entry `9e23bd40…`; H&E (residual on, so HE+R) missed (`no entry 78db83d5…`), built 3 resident of 6 and saved it; H&E-DAB missed (`no entry 1350b418…`) — it did not hit HE+R — built and saved; back to H&E: `loaded built levels ... from cache 78db83d5…` in 696 ms; Ctrl+Shift+S to RGB: `loaded ... from cache 9e23bd40…` in 593 ms. The three `header.json` files carry `formatVersion` 4 and `stainTag` '', 'HE+R' and 'HED'. Plain H&E without residual was not run through the cache. The smaller `PIT_01_00045_01.tiff` was tried first and correctly used no cache: its open produced an overview. |
| AP11 | pass | A second instance launched mid-run (last used: H-DAB + residual) opened the slide in RGB and its Ctrl+Shift+S went to `'HDAB+R'`. After a full restart (registry `view/stainPreset` 1, `view/stainResidual` true) the slide opened in RGB with the menu on RGB (off), and Ctrl+Shift+S went to H&E + residual. |
| AP12 | pass | Three Ctrl+Shift+S presses 150 ms apart from H&E-DAB on the 15374x17497 SVS: one reopen only (`'' from raw input (was 'HED')`); the two presses that arrived while it was loading were dropped. Final state agreed everywhere: RGB view at the same place, menu on RGB (off), no stain indicator. |
| AP13 | pass | A three-vertex polygon trace in H&E-DAB, then Ctrl+Shift+S: trace gone, file 0 annotations. An angle with its first ray drawn (label 70.3°), then Ctrl+Shift+S: gone, file 0. A text with "stain" typed and the editor still open, then Ctrl+Shift+S: committed — file 1 annotation, `text label=stain`, shown on the reopened view. The text was then removed with Ctrl+Z. |
| AP14 | pass | Instance 1 had the SVS open with one rectangle saved. Instance 2 on the same slide logged `Annotations locked by another instance ... process 47760`, showed the rectangle with "Annotations (1)" and "Annotations disabled" in the status bar. Ctrl+Shift+S in instance 2: `'HDAB+R'`, the lock warning logged again on the reopen, rectangle still shown, still "Annotations disabled"; the annotation file's timestamp did not change and the lock file still named process 47760. |

**Found outside the checks — the minimap's background is lit in a stain
view.** In every stain view of a slide that has an open-time overview (all of
`JP2K-33003-1.svs`'s, and `CMU-1-Small-Region.svs` in H-DAB + residual) the
minimap's background is tinted — blue-violet in H&E, pink-red in H&E-DAB, a
pale pink wash in H-DAB + residual — while the main view's background is
black. §6.6 says the clamp exists to stop exactly that, and §6.8 says the
minimap uses the same channel settings as the view. Cause, confirmed in the
code: `openSceneSync` rendered the open-time thumbnail inside
`readCoarseLevelAndBuildThumbnail` (its `OverviewRenderer` is built from the
detected ranges) and only afterwards called `core::applyStainDisplayRanges`,
so the thumbnail was mapped through the unclamped, negative detected minimums.
A built overview (`onBuiltLevelsComplete`) is rendered later from the clamped
`slideInfo` and never had this.

**Fixed 2026-11-30.** `readCoarseLevelAndBuildThumbnail` now applies the clamp
in a stain view after the Auto snapshot and before it builds the renderer, and
its local slide-wide fallback range follows the clamped one; the call in
`openSceneSync` stays as an idempotent repeat for a pass that throws after
detecting a range. RGB and fluorescence opens are untouched (the new block is
guarded on a stain preset). A ui test (`a stain overview rendered after the
clamp has a black background`) pins that a zero amount renders lit through the
unclamped range and black through the clamped one; the ordering inside the
open pass itself is reachable from no suite. Observed on the installed build:
`JP2K-33003-1.svs`, Ctrl+Shift+S to H&E + residual, log
`final channel 0 min=0 ...` for all three channels (raw minimums -0.593,
-0.123, -0.065). The minimap background outside the viewport rectangle
measured RGB (8,5,7), the main view's background 3-17 per component; the only
tint left on the minimap is the viewport rectangle's own 12% red fill, which
covered the whole minimap at fit-to-window (measured (37,4,6) there) and is
why the check was repeated zoomed in.

**Also seen, not a stain-view regression as far as can be told:** the minimap
does not follow a channel visibility change (AP2) — it is the image rendered
at open.

The test run changed state outside the repository: `view/stainPreset` and
`view/stainResidual` now exist in the registry (1 and true), three cache
entries for `PIT_01_00035_01.tiff` were written to `D:/Projects/slideio/cache`,
and `F:/Documents/SlideIO Viewer/annotations/adf6e9fcfb3ba67a.s0.annotations.json`
was written and left with no annotations.
