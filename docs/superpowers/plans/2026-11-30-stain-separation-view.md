# Stain Separation View Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Let the user switch an RGB brightfield scene to a stain-separated view (H&E, H-DAB, H&E-DAB, optional residual) drawn as tinted float channels, and back, keeping place, annotations and undo history.

**Architecture:** The stain rendition and the colour mode it separates from are parameters of a scene open. `SlideIOAdapter` builds one SlideIO `transformScene(origin, [sep])` or `[cm, sep]` scene and describes it in `SlideInfo` as Float32 channels; everything downstream (detection, histograms, overview, built levels, painter, Channels pane) reads that `SlideInfo` unchanged. A switch is `reopenCurrentScene` with the view restored instead of re-fitted.

**Tech Stack:** C++17, Qt 6 Widgets, SlideIO `StainSeparationWrap` (pinned `c56bd092`), Catch2 v3, CMake.

**Spec:** `docs/superpowers/specs/2026-11-30-stain-separation-view-design.md`

## Global Constraints

- Core stays Qt-free and links no Qt target; SlideIO types never appear in core.
- No test constructs a widget or a `QApplication`; UI rules live in pure functions under test.
- Never run `app-tests`, `infra-tests`, `ui-tests` executables directly — only through `ctest`.
- Never use floating-point `std::to_chars` / `std::from_chars`.
- Naming per CLAUDE.md: PascalCase types/files, camelCase functions, `m_` members, `k` constants, 4-space indent, 120 columns.
- New `.cpp` files must be added to the explicit lists in `src/<layer>/CMakeLists.txt` and `tests/CMakeLists.txt`.
- Shortcut: Toggle Stains is `Ctrl+Shift+S` (unused today).
- Menu labels exactly: `Stain Separation`, `RGB (off)`, `H&E`, `H-DAB`, `H&E-DAB`, `Show Residual Channel`, `Toggle Stains`.
- QSettings keys: `view/stainPreset` (int of `core::StainPreset`), `view/stainResidual` (bool).
- `kBuiltLevelCacheFormatVersion` becomes 4.
- Work stays on `feature/stain-separation-view`; do not push (owner pushes in batches).
- Build: `cmake --build build/build --config Release`; tests: `ctest --test-dir build/build -C Release --output-on-failure`. Check the artifact timestamps, not just exit codes (CLAUDE.md).

## Review Focus

1. **A switch requested while the previous switch's open is still running** (Ctrl+Shift+S pressed twice fast) — the last request must win and the menu must match what is drawn. Covered by `openOpId` staleness; pinned as manual AP12 in Task 8 and by menu sync reading `slideInfo().stainRendition` in Task 7.
2. **A switch during a live trace, a pending angle or an open text editor** — must behave exactly as a slide close does today (trace discarded, text committed). Manual AP13 in Task 8.
3. **Colour Management preference on, but this slide has no usable profile** — stains must separate from raw pixels and report that, not fail. Infra test in Task 4 (`stainInputMode` falls back to Raw).
4. **A read-only or lock-contended scene** — switching must still work and annotations must stay read-only after it. Manual AP14 in Task 8.
5. **A slide SlideIO refuses to separate** (non-RGB reaching the adapter with a rendition) — open must succeed in RGB with the reason. Infra test in Task 4 on the CZI fixture.

---

### Task 1: Core stain rendition model

**Files:**
- Create: `src/core/include/slideio/viewer/core/StainRendition.h`, `src/core/include/slideio/viewer/core/StainSeparation.h`, `src/core/src/StainRendition.cpp`
- Modify: `src/core/include/slideio/viewer/core/Types.h` (`SlideInfo` fields), `src/core/CMakeLists.txt` (add source), `tests/CMakeLists.txt` (add test to core-tests)
- Test: `tests/core/StainRenditionTest.cpp`

**Interfaces:**
- Produces (namespace `slideio::viewer::core`):
  - `enum class StainPreset { None, HE, HDAB, HED };`
  - `struct StainRendition { StainPreset preset = StainPreset::None; bool residual = false; };` with `operator==`/`!=`
  - `bool stainSeparationApplies(int numChannels, DataType dt, bool fluorescenceHint, bool isAuxImage);`
  - `bool residualAllowed(StainPreset preset);`
  - `StainRendition effectiveRendition(StainRendition r);`
  - `std::string stainRenditionTag(StainRendition r);`
  - `std::string stainPresetDisplayName(StainPreset preset);`
  - `void assignStainChannelColor(ChannelInfo& channel, int index);`
  - `struct StainRequest { StainRendition rendition; ColorMode inputMode = ColorMode::Raw; };` (includes `TileKey.h` for `ColorMode`)
  - Header split, to avoid an include cycle: `StainRendition.h` holds only `StainPreset`, `StainRendition`, `StainRequest` (it includes `TileKey.h` for `ColorMode`) and is included by `Types.h`; the six functions above are declared in a second header `StainSeparation.h` (includes `Types.h`), both implemented in `StainRendition.cpp`.
  - `SlideInfo` fields: `StainRendition stainRendition;` (effective, None when not shown), `ColorMode stainInputMode = ColorMode::Raw;`, `int fileNumChannels = 0;`, `DataType fileChannelDataType = DataType::None;`, `std::string stainUnavailableDetail;`. Filled by Task 4.

- [ ] **Step 1: Write the failing tests** in `tests/core/StainRenditionTest.cpp`, tag `[StainRendition]`:

```cpp
TEST_CASE("stain separation applies only to 8/16-bit three-channel non-fluorescence scenes", "[StainRendition]") {
    CHECK(stainSeparationApplies(3, DataType::Byte, false, false));
    CHECK(stainSeparationApplies(3, DataType::UInt16, false, false));
    CHECK_FALSE(stainSeparationApplies(3, DataType::Byte, true, false));
    CHECK_FALSE(stainSeparationApplies(1, DataType::Byte, false, false));
    CHECK_FALSE(stainSeparationApplies(4, DataType::Byte, false, false));
    CHECK_FALSE(stainSeparationApplies(3, DataType::Float32, false, false));
    CHECK_FALSE(stainSeparationApplies(3, DataType::Byte, false, true));
}
TEST_CASE("residual is allowed for two-stain presets only", "[StainRendition]") {
    CHECK(residualAllowed(StainPreset::HE));
    CHECK(residualAllowed(StainPreset::HDAB));
    CHECK_FALSE(residualAllowed(StainPreset::HED));
    CHECK_FALSE(residualAllowed(StainPreset::None));
}
TEST_CASE("effectiveRendition drops a residual SlideIO would refuse", "[StainRendition]") {
    CHECK(effectiveRendition({StainPreset::HED, true}) == StainRendition{StainPreset::HED, false});
    CHECK(effectiveRendition({StainPreset::None, true}) == StainRendition{StainPreset::None, false});
    CHECK(effectiveRendition({StainPreset::HE, true}) == StainRendition{StainPreset::HE, true});
}
TEST_CASE("rendition tags are fixed and distinct", "[StainRendition]") {
    CHECK(stainRenditionTag({StainPreset::None, false}).empty());
    CHECK(stainRenditionTag({StainPreset::HE, false}) == "HE");
    CHECK(stainRenditionTag({StainPreset::HE, true}) == "HE+R");
    CHECK(stainRenditionTag({StainPreset::HDAB, false}) == "HDAB");
    CHECK(stainRenditionTag({StainPreset::HDAB, true}) == "HDAB+R");
    CHECK(stainRenditionTag({StainPreset::HED, true}) == "HED");   // effective rendition
}
TEST_CASE("preset display names", "[StainRendition]") {
    CHECK(stainPresetDisplayName(StainPreset::HE) == "H&E");
    CHECK(stainPresetDisplayName(StainPreset::HDAB) == "H-DAB");
    CHECK(stainPresetDisplayName(StainPreset::HED) == "H&E-DAB");
    CHECK(stainPresetDisplayName(StainPreset::None) == "RGB");
}
TEST_CASE("stain channels are tinted by name, unknown names fall back", "[StainRendition]") {
    // Hematoxylin blue dominates; Eosin red dominates; DAB red > blue; Residual grey (r == g == b);
    // "Mystery" at index 0 equals what assignDefaultFluorescenceColor gives index 0.
}
```

Write the last case's assertions as the comment states (compare components, not exact values; tint values are the implementer's choice, distinguishable when added on black).

- [ ] **Step 2: Build and run core-tests, verify they fail to compile** (`StainRendition.h` missing).

- [ ] **Step 3: Implement** `StainRendition.{h,cpp}`. `stainRenditionTag` applies `effectiveRendition` first. Channel names to match are SlideIO's: `Hematoxylin`, `Eosin`, `DAB`, `Residual`.

- [ ] **Step 4: Build and run `ctest ... -R core-tests`**, expect PASS.

- [ ] **Step 5: Commit** — `git commit -m "Add core stain rendition model"`.

---

### Task 2: Stain display-range clamp

**Files:**
- Modify: `src/core/include/slideio/viewer/core/DisplayRangePolicy.h`, `src/core/src/DisplayRangePolicy.cpp`
- Test: `tests/core/DisplayRangePolicyTest.cpp`

**Interfaces:**
- Consumes: `SlideInfo::stainRendition` (Task 1).
- Produces: `void applyStainDisplayRanges(SlideInfo& info);` — no-op unless `info.stainRendition.preset != StainPreset::None`. For each channel, and for `info.displayRange`: when `displayMin < 0` set it to 0 in both `displayRange` and `autoDisplayRange`; leave `autoDetected` flags and any max untouched; if max ≤ 0 after clamping leave the range as it was (an all-negative channel stays visible rather than collapsing).

- [ ] **Step 1: Write failing tests** `[DisplayRangePolicy][stain]`: negative min clamps to 0 in both ranges; positive min unchanged; RGB info (`preset None`) unchanged even with a negative min; a channel with range {-0.4, -0.1} unchanged.
- [ ] **Step 2: Run, verify FAIL.**
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run core-tests, PASS.**
- [ ] **Step 5: Commit** — `"Clamp negative stain display minimums to zero"`.

---

### Task 3: Stain tag in the built-level cache key

**Files:**
- Modify: `src/core/include/slideio/viewer/core/BuiltLevelCache.h` (key, identity, version), `src/core/src/BuiltLevelCache.cpp` (`operator==`, `builtLevelCacheKeyFor`, `builtLevelCacheKeyName`), `src/infra/src/BuiltLevelDiskCache.cpp` (`keyToJson`/`keyFromJson`)
- Test: `tests/core/BuiltLevelCacheTest.cpp`, `tests/infra/BuiltLevelDiskCacheTest.cpp`

**Interfaces:**
- Produces: `BuiltLevelCacheKey::stainTag` (`std::string`, after `renditionTag`), `BuiltLevelCacheIdentity::stainTag` (`std::string`), copied by `builtLevelCacheKeyFor` for both colour modes; JSON field `"stainTag"`; `kBuiltLevelCacheFormatVersion = 4`. A header without `stainTag` is a miss (keyFromJson fails), never read as empty.

- [ ] **Step 1: Write failing tests:** core — two keys equal except `stainTag` (`"HE+R"` vs `"HED"`) are `!=` and have different `builtLevelCacheKeyName`; `builtLevelCacheKeyFor` copies `identity.stainTag` in Raw and Managed; `kBuiltLevelCacheFormatVersion == 4`. Infra — save then load with an identical key including `stainTag` hits; load with a key differing only in `stainTag` misses.
- [ ] **Step 2: Run core-tests and infra-tests, verify FAIL.**
- [ ] **Step 3: Implement**, updating the comment above `kBuiltLevelCacheFormatVersion` to name this bump.
- [ ] **Step 4: Run both suites, PASS** (existing BuiltLevelDiskCache tests must stay green).
- [ ] **Step 5: Commit** — `"Key built-level cache entries by stain rendition"`.

---

### Task 4: Adapter builds and describes the stain scene

**Files:**
- Modify: `src/infra/include/slideio/viewer/infra/SlideIOAdapter.h`, `src/infra/src/SlideIOAdapter.cpp`
- Create: `tests/infra/StainSeparationAdapterTest.cpp` (add to infra-tests in `tests/CMakeLists.txt`)

**Interfaces:**
- Consumes: Task 1 functions.
- Consumes: `core::StainRequest` and the `SlideInfo` stain fields declared in Task 1.
- Produces:
  - The `SlideInfo` stain fields filled: `fileNumChannels`/`fileChannelDataType` always the file's, in every mode; `stainUnavailableDetail` non-empty when a rendition was requested but RGB is shown.
  - Scene constructor gains a trailing `core::StainRequest stain = {}`; the aux-image constructor does not.
  - `SlideIOAdapter::colorMode()` starts at `slideInfo().stainInputMode` when a stain scene was built.

- [ ] **Step 1: Write failing tests** `[infra][StainSeparation]`, skipping without the corpus like `ColorManagedAdapterTest.cpp` (copy its `imagePath`/`haveImage` helpers):
  - `svs/JP2K-33003-1.svs` with `{HE,false}` / Raw: `numChannels == 2`, channel names `Hematoxylin`,`Eosin`, `channelDataType == Float32`, `isBrightfield == false`, `fileNumChannels == 3`, `fileChannelDataType == Byte`, `stainRendition == {HE,false}`, `stainUnavailableDetail.empty()`; `readTile` of a level-0 tile returns `dataType() == Float32`, `numChannels() == 2`, buffer size `w*h*2*4`.
  - Same file: `{HE,true}` → 3 channels, last `Residual`; `{HDAB,false}` → 2 (`Hematoxylin`,`DAB`); `{HED,true}` → 3, no `Residual` (residual dropped).
  - `gdal/colors.png` with `{HE,false}` / Managed: `stainInputMode == Managed`, `colorMode() == Managed`, a tile reads Float32; with Raw input the tile bytes differ from the Managed one.
  - Review Focus 3: a slide without colour management available (use the SVS if `colorManagement != Available`, else skip) requested with Managed → `stainInputMode == Raw`, stain still shown.
  - Review Focus 5: `czi/08_18_2018_enc_1001_633.czi` with `{HE,false}` → `stainRendition.preset == None`, `stainUnavailableDetail` non-empty, channels and type equal to an adapter opened without a request.
  - Default request: `svs` without a request → every field as before plus `fileNumChannels == numChannels`, `fileChannelDataType == channelDataType`.
- [ ] **Step 2: Build infra-tests, verify FAIL.**
- [ ] **Step 3: Implement.**
  - Factor `buildManagedScene`'s `ColorManagementWrap` configuration into `::slideio::ColorManagementWrap makeManagedWrap(const SuppliedColorProfile&, bool useSupplied)` so the stain chain and the managed scene are configured by one function.
  - After `buildManagedScene`, if `rendition.preset != None`: when `!core::stainSeparationApplies(...)` set `stainUnavailableDetail = "Stain separation needs an 8- or 16-bit RGB brightfield scene"`; otherwise build `StainSeparationWrap` (`setPreset`, `setResidual(effective.residual)`, `setBackground(0)`) and `m_stainScene = transformScene(m_scene, {sep})` or, when `inputMode == Managed && m_managedScene`, the two-element list `{makeManagedWrap(...), sep}`; catch `std::exception` → `stainUnavailableDetail = ex.what()`, `spdlog::info`, no stain scene.
  - With a stain scene: fill `numChannels`, `channels` (name, Float32), `channelDataType`, `isBrightfield = false`, colours via `assignStainChannelColor` (not the fluorescence/metadata colours), `stainRendition`, `stainInputMode`; leave colour-profile fields as computed from the RGB scene.
  - `sceneForMode(mode)`: with a stain scene, always `m_stainScene`. `setColorMode(mode)` with a stain scene and `mode != stainInputMode`: `assert` in debug, `spdlog::warn` and ignore in release.
  - In `readTile`'s unreliable-level fallback (`throughManagedScene`, ~line 1239), a stain scene uses the level list of the scene it was built on (managed when `stainInputMode == Managed`).
- [ ] **Step 4: Run infra-tests (and core-tests), PASS.** Existing `ColorManagedAdapterTest` must stay green.
- [ ] **Step 5: Commit** — `"Build and describe a stain-separated scene in SlideIOAdapter"`.

---

### Task 5: UI stain policy (pure)

**Files:**
- Create: `src/ui/include/slideio/viewer/ui/StainSeparationPolicy.h`, `src/ui/src/StainSeparationPolicy.cpp`
- Test: `tests/ui/StainSeparationPolicyTest.cpp` (add to ui-tests)

**Interfaces:**
- Consumes: Task 1.
- Produces (namespace `slideio::viewer::ui`):
  - `struct StainMenuState { bool enabled; bool residualEnabled; std::string disabledReason; };`
  - `StainMenuState stainMenuState(bool slideOpen, bool auxImageShown, bool applies, core::StainPreset selected);`
  - `core::StainRendition toggledStain(core::StainRendition current, core::StainPreset lastPreset, bool lastResidual);`
  - `std::string stainStatusText(core::StainRendition r);`
  - `std::string stainChannelsCaption(core::StainRendition r);`

- [ ] **Step 1: Write failing tests** `[StainSeparationPolicy]`:
  - no slide → disabled, reason `"No slide is open."`; aux image → disabled, reason `"Stain separation is not available for associated images."`; `applies == false` → disabled, reason `"Stain separation needs an 8- or 16-bit RGB brightfield slide."`; applicable → enabled, empty reason.
  - `residualEnabled` true only when enabled and `selected` is HE or HDAB.
  - `toggledStain({None,false}, HED, true) == {HED,false}`; `toggledStain({None,false}, None, false) == {HE,false}` (first use defaults to H&E); `toggledStain({HDAB,true}, HE, false) == {None,false}`; `toggledStain({None,false}, HE, true) == {HE,true}`.
  - `stainStatusText({None,false}).empty()`; `stainStatusText({HE,false}) == "Stains: H&E"`; `stainStatusText({HE,true}) == "Stains: H&E + residual"`.
  - `stainChannelsCaption({HDAB,false}) == "Stain separation — H-DAB"`; empty for None.
- [ ] **Step 2: Run ui-tests (via ctest), FAIL.**
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run ui-tests, PASS.**
- [ ] **Step 5: Commit** — `"Add stain separation menu policy"`.

---

### Task 6: ViewportWidget — stain-aware open and view-preserving reopen

**Files:**
- Modify: `src/ui/include/slideio/viewer/ui/ViewportWidget.h`, `src/ui/src/ViewportWidget.cpp`, `src/ui/include/slideio/viewer/ui/ViewportController.h`, `src/ui/src/ViewportController.cpp`

**Interfaces:**
- Consumes: Tasks 1, 2, 3, 4.
- Produces:
  - `void ViewportWidget::setStainRendition(core::StainRendition rendition, core::ColorMode inputMode);` — no-op without an open scene or when equal to the current request; otherwise stores the request and reopens the current scene with `UndoContext::Preserve` and the view restored.
  - `core::StainRequest ViewportWidget::stainRequest() const;`
  - `void ViewportController::setView(double centerX, double centerY, double scale);` (clamped the way `zoomToPoint` clamps scale).

- [ ] **Step 1: Implement the request plumbing.** `Impl` holds `core::StainRequest stainRequest` and `bool keepStainForNextOpen`. `reopenCurrentScene()` and `setStainRendition()` set `keepStainForNextOpen`; `openScene()` consumes it and resets `stainRequest` to `{}` when it was false; `openSlide()` and `openAuxImage()` always reset it. The request is captured by value into the open worker and passed through `openSceneSync` to the `SlideIOAdapter` constructor (the `openSlide` path's scene-0 open passes `{}`).
- [ ] **Step 2: Implement view restore.** `Impl` holds `std::optional<ViewRestore>` (`centerX`, `centerY`, `scale`, `zSlice`, `tFrame`), captured from the controller and current Z/T by `setStainRendition` and by `reopenCurrentScene` before `closeSlide()`. At result install (where `fitToSlide()` is called today, ~line 2930) apply `setView` and the stored Z/T instead of fitting and the middle-slice default; clear the optional on every install. The ICC reopen gets this too (spec §8 builder call: adopted).
- [ ] **Step 3: Apply stain rules in `openSceneSync`.** After `readCoarseLevelAndBuildThumbnail`, call `core::applyStainDisplayRanges(r.slideInfo)` before the fallback-range block. In `attachBuiltLevelStore`, set `identity.stainTag = core::stainRenditionTag(info.stainRendition)`.
- [ ] **Step 4: Build the application** (`cmake --build build/build --config Release`), expect success; run all four suites via ctest, PASS.
- [ ] **Step 5: Commit** — `"Open scenes with a stain request and keep the view across a reopen"`.

---

### Task 7: MainWindow menu, toggle, status bar and panels

**Files:**
- Modify: `src/ui/src/MainWindow.cpp`, `src/ui/include/slideio/viewer/ui/StatusBarManager.h`, `src/ui/src/StatusBarManager.cpp`, `src/ui/include/slideio/viewer/ui/ChannelMixerPanel.h`, `src/ui/src/ChannelMixerPanel.cpp`, `src/ui/src/SlidePropertiesPanel.cpp`

**Interfaces:**
- Consumes: Tasks 1, 4, 5, 6.
- Produces: `StatusBarManager::setStainMode(const QString& text)` (hidden when empty, placed beside the colour label); `ChannelMixerPanel::setCaption(const QString& text)` (a label above the channel list, hidden when empty — do **not** change the dock's window title, which renames its toggle action).

- [ ] **Step 1: Menu.** In `Impl`, a `QMenu* stainMenu` added to the View menu right after `colorManagementAction`, an exclusive `QActionGroup` of four checkable actions (`RGB (off)`, `H&E`, `H-DAB`, `H&E-DAB`), a separator, checkable `Show Residual Channel`, a separator, `Toggle Stains` with `Ctrl+Shift+S`. `lastStainPreset`/`lastStainResidual` read once at construction from `view/stainPreset`/`view/stainResidual`.
- [ ] **Step 2: Actions.** Choosing a preset or toggling residual: write the QSettings keys (preset only when not None), compute `core::effectiveRendition`, call `viewportWidget->setStainRendition(r, inputMode)` with `inputMode = (colorManagementAction->isEnabled() && isChecked()) ? Managed : Raw`. Toggle Stains uses `ui::toggledStain`. `onColorManagementToggled`: write the setting as today; if `viewportWidget->stainRequest().rendition.preset != None`, call `setStainRendition(current, enabled ? Managed : Raw)`, update the status bar and return — no `setColorMode`.
- [ ] **Step 3: Sync on `slideOpened`.** From `viewportWidget->slideInfo()`: check the action matching `stainRendition` (signal-blocked); in a stain view sync `colorManagementAction` to `stainInputMode == Managed` under a blocker and call `setColorMode(stainInputMode)` instead of the preference-derived `wanted` (the global preference is not written); apply `ui::stainMenuState` (`applies` from `core::stainSeparationApplies(fileNumChannels, fileChannelDataType, fluorescenceHint, auxImageShown)`) to the submenu, its tooltip and Toggle Stains; `statusBarManager->setStainMode(stainStatusText)`; `channelMixerPanel->setCaption(stainChannelsCaption)`; if `stainUnavailableDetail` is non-empty, `showTransientMessage("Stain separation unavailable: " + detail)`. On slide close (the existing handler at ~line 1396) clear status, caption and disable the submenu.
- [ ] **Step 4: Slide Properties.** `SlidePropertiesPanel.cpp:166,196,210-213` read `fileChannelDataType`/`fileNumChannels` instead of `channelDataType`/`numChannels`.
- [ ] **Step 5: Build, run all suites via ctest (PASS), kill any running viewer, `cmake --install build/build --config Release`, confirm the installed exe's timestamp matches the build-tree one, and smoke-run: open an SVS, H&E, Toggle Stains twice.**
- [ ] **Step 6: Commit** — `"Add View > Stain Separation"`.

---

### Task 8: Manual checks and documentation

**Files:**
- Modify: `docs/superpowers/specs/2026-11-30-stain-separation-view-design.md` (add §9 results, AP12–AP14), `CLAUDE.md` (Key Design Decisions entry; "Not built yet" unchanged), `documents/implementation-stages.md` if it tracks viewer features

- [ ] **Step 1: Add to the spec's §7 manual list:**
  - AP12 — press Ctrl+Shift+S three times quickly on a large slide: the final view, menu check and status bar agree (Review Focus 1).
  - AP13 — start a polygon trace, an angle, and (separately) a text edit, then switch stain mode: trace and angle are discarded, text committed, exactly as on Ctrl+W (Review Focus 2).
  - AP14 — open a scene in a second instance (lock contention), switch stains in that instance: still read-only, annotations still shown (Review Focus 4).
- [ ] **Step 2: Run AP1–AP14 against the installed build** with the project owner where scripted clicks cannot reach docks; record each as pass/fail/not run with what was observed in a new §9.
- [ ] **Step 3: Add a CLAUDE.md Key Design Decisions bullet**: stain rendition is a parameter of the open; in a stain view the CM toggle is a reopen because the open-time pass must read the drawn image; one stain scene per open; Slide Properties reads `file*` fields; cache key `stainTag` and format version 4; every non-reopen open resets to RGB; manual group AP result count.
- [ ] **Step 4: Commit** — `"Record stain separation manual checks and design decision"`.
