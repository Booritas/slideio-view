# Brush and Wand Annotation Tools Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Two QuPath-style region tools — a Brush that paints a polygon by dragging a circle (Alt/Ctrl erases) and a Wand that grows a polygon over similar on-screen pixels — both producing ordinary closed `core::PolygonGeometry`.

**Architecture:** Region arithmetic (union, difference, capsule stamp, simplification) is pure core over Clipper2, linked PRIVATE like nlohmann_json. The wand's flood fill and contour trace are pure core over a plain RGB8 buffer; the viewport feeds them one `glReadPixels` of the composed frame taken in `paintGL` where the zoom snapshot is captured. A single stroke state machine in `ViewportWidget` serves both tools and differs only in how a stamp is made; its decisions (target, radius, window, wheel steps) are pure ui functions.

**Tech Stack:** C++17, Qt 6.7 Widgets/OpenGL, Clipper2 1.5.3 (Conan), Catch2 v3.

**Spec:** `docs/superpowers/specs/2026-12-28-annotation-brush-wand-design.md`

## Global Constraints

- Core stays Qt-free; Clipper2 appears in **no core public header** (spec §2 anti-goals, §12).
- Both tools create and edit `PolygonGeometry{vertices, closed = true}` only; no new `AnnotationType`, no JSON field, no `schemaVersion` change (§4).
- Clipper runs with **EvenOdd** fill and precision **3** decimals (§5.1).
- Ring only: a result with a hole, more than one piece, or nothing is refused — `WouldMakeHole`, `WouldSplit`, `WouldEmpty`; identical output is `NoChange` (§5.1).
- A new shape is simplified once at commit at `kSimplifyScreenPx = 0.5` screen px; **an edit of an existing polygon is never simplified as a whole** (§5.3).
- Constants: `kCapsuleArcVertices = 16`; `kWandWindowPx = 256`; `kWandResampleScreenPx = 8`; `kWandStampSimplifyPx = 0.75`; blur 3×3; 4-connectivity (§5.2, §6, §7.3).
- Defaults and ranges: brush diameter **40** px in **[4, 400]**; wand tolerance **25** in **[1, 120]** (§9). Settings keys `annotations/brushDiameterPx`, `annotations/wandTolerance`.
- Subtract modifier is **Alt or Ctrl**; Shift adds to the selected polygon from outside (§7.1).
- Tool letters **`B`** and **`W`**; **Ctrl+wheel** adjusts size (±20%) or tolerance (±5) and does not zoom in those tools (§9).
- One stroke is one undo step; exits per §7.4: release/focus loss/tool change/slide close commit, Escape discards (new) or restores (edit).
- Never run a Qt-linked test `.exe` directly; use `ctest`. Never use floating-point `std::to_chars`/`from_chars` (CLAUDE.md).
- `kBuiltLevelCacheFormatVersion` is not bumped (§12).

## Review Focus

1. A brush press with **no movement** must create a 32-gon disc, not nothing (§5.2) — Task 2 pins `capsule(p, p, r)` has 32 vertices and Task 6's commit path has no minimum-drag guard.
2. A polygon the user drew **self-intersecting** (bow-tie) edited with the brush must keep its even-odd interior and gain a measurable area, not flip to non-zero fill (§4) — Task 2 pins the bow-tie test.
3. **High-DPI** displays: the wand's readback window is in device pixels and its seed and ring map back through `devicePixelRatioF()`; a mismatch selects the wrong tissue at 150% scaling — Task 7 maps through one helper and a test pins `wandWindow` clamping; the manual check AS8 is run at a non-100% scaling.
4. A **release before the readback frame** (click the wand and release within 16 ms) must still produce a shape, not drop the request — Task 7 keeps `releasePending` and serves it from `paintGL`.
5. **Ctrl+wheel on a non-Brush/Wand tool** must still zoom, and plain wheel must still zoom in Brush/Wand — Task 6 pins both branches of the wheel decision in a pure test.

---

### Task 1: Clipper2 dependency and attribution

**Files:**
- Modify: `conanfile.py:17-30` (requirements)
- Modify: `CMakeLists.txt:46` (find_package block)
- Modify: `src/core/CMakeLists.txt:49-52` (target_link_libraries)
- Modify: `src/ui/src/AboutInfo.cpp:109-110` (component row)
- Modify: `tests/ui/AboutInfoTest.cpp` (component list assertion, if it enumerates rows)

**Interfaces:**
- Produces: CMake target `clipper2::clipper2` linked PRIVATE into `slideio-viewer-core`; `<clipper2/clipper.h>` includable from `src/core/src/*.cpp` only.

- [ ] **Step 1: Add the requirement**

In `conanfile.py` `requirements()`, after `nlohmann_json`: `self.requires("clipper2/1.5.3")`. In `configure()`: `self.options["clipper2/*"].usingz = "OFF"` (the Z variant is unused and doubles the build).

- [ ] **Step 2: Resolve and find the exported target name**

Run (conan env on PATH, see memory `reference_conan_environment`):
```bash
cd D:/Projects/slideio/slideio-view && conan install . --output-folder=build --build=missing -s build_type=Release -s compiler.cppstd=17 -pr:b conan/profiles/Windows/release -pr:h conan/profiles/Windows/release
grep -h "add_library(clipper2" build/build/generators/clipper2-Target-release.cmake build/build/generators/*clipper2*.cmake
```
Expected: a line defining `clipper2::clipper2` (if the recipe exports only a different name, use that name in Step 3 and note it in the commit message).

- [ ] **Step 3: Link it**

Root `CMakeLists.txt` after line 46: `find_package(clipper2 REQUIRED)`. `src/core/CMakeLists.txt`: extend the PRIVATE link to `nlohmann_json::nlohmann_json clipper2::clipper2`, with a comment beside nlohmann's saying Clipper2 is included only by `AnnotationRegion.cpp`.

- [ ] **Step 4: Attribution**

`AboutInfo.cpp`: add after the nlohmann row `{QStringLiteral("Clipper2"), QString(), QStringLiteral("Boost Software License 1.0"), QStringLiteral("https://github.com/AngusJohnson/Clipper2")}`. If `tests/ui/AboutInfoTest.cpp` asserts the row count or names, update it.

- [ ] **Step 5: Configure, build, test**

Run: `cmake -S . -B build/build -G "Visual Studio 17 2022" -DCMAKE_TOOLCHAIN_FILE=build/build/generators/conan_toolchain.cmake -DCMAKE_POLICY_DEFAULT_CMP0091=NEW -DSLIDEIO_ROOT=extern/slideio/build/install && cmake --build build/build --config Release && ctest --test-dir build/build -C Release`
Expected: configure finds clipper2; 4/4 suites pass.

- [ ] **Step 6: Commit**

```bash
git add conanfile.py CMakeLists.txt src/core/CMakeLists.txt src/ui/src/AboutInfo.cpp tests/ui/AboutInfoTest.cpp
git commit -m "build(core): link Clipper2 privately for annotation region arithmetic"
```

---

### Task 2: `core::AnnotationRegion` — union, difference, capsule, simplify

**Files:**
- Create: `src/core/include/slideio/viewer/core/AnnotationRegion.h`
- Create: `src/core/src/AnnotationRegion.cpp`
- Modify: `src/core/CMakeLists.txt` (add `src/AnnotationRegion.cpp`)
- Modify: `tests/CMakeLists.txt:2-41` (add `core/AnnotationRegionTest.cpp`)
- Test: `tests/core/AnnotationRegionTest.cpp`

**Interfaces:**
- Produces (all in `slideio::viewer::core`):
```cpp
enum class RegionRefusal { None, WouldSplit, WouldMakeHole, WouldEmpty, NoChange };
struct RegionEdit { std::optional<PolygonGeometry> ring; RegionRefusal refusal = RegionRefusal::None; };
constexpr int kCapsuleArcVertices = 16;
constexpr int kRegionPrecisionDecimals = 3;
RegionEdit regionUnion(const PolygonGeometry& base, const PolygonGeometry& stamp);
RegionEdit regionDifference(const PolygonGeometry& base, const PolygonGeometry& stamp);
PolygonGeometry capsule(PointF from, PointF to, double radius);
PolygonGeometry simplifiedRing(const PolygonGeometry& ring, double tolerance);
```
  Semantics: `ring` present iff `refusal == None`; a result ring is closed, simple, with Clipper's collinear cleanup and no other change. `regionUnion` with an empty `base` returns `stamp` as the ring. `regionDifference` with an empty `base` is `NoChange`. `NoChange` means the output equals `base` vertex for vertex after rounding to 3 decimals. `simplifiedRing` returns the input unchanged when the simplified ring would have fewer than `kMinPolygonVertices`.

- [ ] **Step 1: Write the failing tests**

`tests/core/AnnotationRegionTest.cpp`, style of `VertexEditingTest.cpp` (`using namespace slideio::viewer::core;`, a local `square()` 0..10 helper, a local `shoelace(const PolygonGeometry&)` returning absolute area, a local `disc(PointF c, double r)` = `capsule(c, c, r)`). Cases, tagged `[core][AnnotationRegion]`:

```cpp
TEST_CASE("capsule has 34 vertices between distinct points and 32 at one point")
  REQUIRE(capsule({0,0},{10,0},2).vertices.size() == 34); REQUIRE(capsule({5,5},{5,5},2).vertices.size() == 32);
  REQUIRE(capsule(...).closed);
TEST_CASE("capsule contains its axis and excludes a point just outside")
  hitTest(AnnotationGeometry{capsule({0,0},{10,0},2)}, PointF{5,0}, 0) true; {0,0} true; {10,0} true; {5, 2.05} false; {-2.05, 0} false
TEST_CASE("capsule is deterministic") two calls, same inputs, vertices equal bit for bit
TEST_CASE("regionUnion of an empty base is the stamp") base {} -> ring == stamp vertices
TEST_CASE("regionUnion of two overlapping discs is one ring") disc({0,0},5) ∪ disc({4,0},5): refusal None; shoelace within 1% of (two discs minus lens, computed analytically for r=5, d=4: 2*A_disc - lens)
TEST_CASE("regionUnion of disjoint discs is WouldSplit") disc({0,0},2) ∪ disc({10,0},2)
TEST_CASE("regionUnion closing a C makes WouldMakeHole") base: C-shaped ring (outer 0..10 square with a 4-wide channel to the right edge removed); stamp: capsule across the channel mouth -> WouldMakeHole
TEST_CASE("regionDifference notches a square edge") square() − disc({10,5},2): one ring, shoelace == 100 − half-disc area within 1%
TEST_CASE("regionDifference wholly inside is WouldMakeHole") square() − disc({5,5},2)
TEST_CASE("regionDifference across the middle is WouldSplit") square() − capsule({-1,5},{11,5},1)
TEST_CASE("regionDifference covering the base is WouldEmpty") square() − disc({5,5},20)
TEST_CASE("regionDifference missing the base is NoChange") square() − disc({50,50},2)
TEST_CASE("regionDifference with an empty base is NoChange")
TEST_CASE("edits keep untouched vertices exactly")
  a 40-vertex irregular ring with coordinates at 3 decimals; notch one edge with a small disc; every original vertex farther than r from the disc centre appears in the result with == x and == y
TEST_CASE("EvenOdd keeps a bow-tie's interior")
  bow-tie (0,0)(10,10)(10,0)(0,10) -- two triangular lobes of area 25 each meeting at (5,5); even-odd area 50.
  regionUnion(bowTie, disc({5,5}, 1)): refusal None (the disc bridges the lobes into one ring);
  shoelace in [50.0, 50.0 + pi] (the disc adds at most its own area, and the lobes are not re-filled as non-zero would: a non-zero fill would also give 50 here, so ALSO assert that regionUnion(bowTie, disc({1,5}, 0.5)) -- a disc wholly inside the left lobe, away from the crossing -- is WouldSplit, which only an even-odd reading of the bow-tie produces: under non-zero the two lobes would still be two pieces, so the discriminating assertion is the first one's area bound; keep both)
TEST_CASE("simplifiedRing collapses a staircase") 1000 unit steps along the diagonal from (0,0) to (1000,1000), closed with (1000,0): tolerance 1.0 -> vertices.size() <= 4
TEST_CASE("simplifiedRing keeps the polygon minimum") a triangle with one near-collinear extra vertex at tolerance 100 -> still >= kMinPolygonVertices; a square at tolerance 100 -> unchanged (4)
```
For the C shape and the lens, write the expected numbers as constants with a one-line derivation comment.

- [ ] **Step 2: Add the test to `tests/CMakeLists.txt` and run it to verify it fails**

Run: `cmake --build build/build --config Release --target slideio-viewer-core-tests`
Expected: compile error, `AnnotationRegion.h` not found.

- [ ] **Step 3: Implement the header and `AnnotationRegion.cpp`**

Include `<clipper2/clipper.h>` in the `.cpp` only. Conversions: `PolygonGeometry` → `Clipper2Lib::PathD`; `Union`/`Difference` with `FillRule::EvenOdd`, `precision = kRegionPrecisionDecimals`, returning `PathsD`. Classify with `PolyTreeD` (or by orientation of the returned paths: Clipper returns outer paths with positive area and holes negative when the input is EvenOdd — use the PolyTree to be unambiguous). `NoChange`: compare the single output ring with `base` rounded to 3 decimals, allowing a cyclic rotation of the start vertex and either winding (Clipper may re-order). `capsule`: 16 arc points per end from the perpendicular, `atan2` of the axis, a plain circle when `from == to` (32 points). `simplifiedRing`: `Clipper2Lib::SimplifyPath(path, tolerance, /*isClosedPath=*/true)`.

- [ ] **Step 4: Run tests to verify they pass**

Run: `cmake --build build/build --config Release --target slideio-viewer-core-tests && build/build/tests/Release/slideio-viewer-core-tests.exe "[AnnotationRegion]"`
Expected: all pass (core-tests is the one suite safe to run directly).

- [ ] **Step 5: Commit**

```bash
git add src/core/include/slideio/viewer/core/AnnotationRegion.h src/core/src/AnnotationRegion.cpp src/core/CMakeLists.txt tests/CMakeLists.txt tests/core/AnnotationRegionTest.cpp
git commit -m "feat(core): polygon region union, difference, capsule stamp and simplification over Clipper2"
```

---

### Task 3: `core::AnnotationWand` — flood fill and pixel-edge contour

**Files:**
- Create: `src/core/include/slideio/viewer/core/AnnotationWand.h`
- Create: `src/core/src/AnnotationWand.cpp`
- Modify: `src/core/CMakeLists.txt`, `tests/CMakeLists.txt`
- Test: `tests/core/AnnotationWandTest.cpp`

**Interfaces:**
- Produces (in `slideio::viewer::core`):
```cpp
struct WandImage { int width = 0; int height = 0; const uint8_t* rgb = nullptr; }; // RGB8, row-major, tightly packed, y down
struct WandResult { std::optional<PolygonGeometry> ring; bool touchedEdge = false; std::size_t pixelCount = 0; };
constexpr int kWandBlurRadius = 1;
WandResult wandRegion(const WandImage& image, int seedX, int seedY, int tolerance);
```
  The ring is in image pixel coordinates where pixel (x, y) covers [x, x+1] × [y, y+1]; it is closed, simple, traced along pixel edges with holes ignored. `ring` is absent for a seed outside the image or an empty image. Pure, no Clipper.

- [ ] **Step 1: Write the failing tests**

`tests/core/AnnotationWandTest.cpp`, with a local `Image` helper (`std::vector<uint8_t>` + `fill(x0,y0,x1,y1, r,g,b)`) and the same `shoelace`. Tagged `[core][AnnotationWand]`:

```cpp
TEST_CASE("two colours: the seed's region is selected exactly")
  32x32, left 16 columns red, right 16 blue; seed (4,4), tolerance 10 -> pixelCount == 16*32; ring closed; shoelace == 512.0 (exactly, pixel-edge ring)
TEST_CASE("ring area equals pixel count on an irregular region")
  an L-shaped region of 7 cells in a 10x10 field (cells listed) -> pixelCount == 7 and shoelace == 7.0, after a 3x3 blur still selects >= 7 (blur widens tolerance need: use tolerance 60 and a strongly contrasting background so the count is exactly the L)
TEST_CASE("tolerance grows the region monotonically")
  a horizontal gradient 0..255 over 64 columns, seed at column 0: pixelCount at tolerance 10 < at 40 < at 120
TEST_CASE("an enclosed island is inside the ring but not counted")
  20x20 red with a 4x4 blue island at (8..11, 8..11); seed (1,1), tolerance 10 -> pixelCount == 400 − 16 (minus blur fringe: assert pixelCount < 400 && pixelCount >= 400 − 36); hitTest(ring, {9.5, 9.5}) true
TEST_CASE("touchedEdge reports the border")
  region reaching x == 0 -> true; a region fully inside with a 2-px margin -> false
TEST_CASE("the blur bridges a one-pixel speck")
  20x20 red with one blue pixel at (10,5); seed (1,5), tolerance 40 -> pixelCount == 400 (the speck is blurred below tolerance) or the ring's bounding box spans both sides (assert hitTest at (15.5, 5.5) true)
TEST_CASE("seed outside or empty image gives no ring")
  seed (-1,0); seed (width,0); WandImage{} -> !ring.has_value(), pixelCount == 0
```

- [ ] **Step 2: Add to `tests/CMakeLists.txt` and run to verify failure**

Expected: compile error, header not found.

- [ ] **Step 3: Implement**

`AnnotationWand.cpp`: (a) blur into a `std::vector<uint8_t>` with clamped edges, integer sum / 9; (b) seed colour from the blurred buffer; (c) BFS 4-connected over `dist² ≤ tolerance²` in blurred RGB, `std::vector<uint8_t> mask`; (d) `touchedEdge` if any filled pixel has x==0, y==0, x==w−1 or y==h−1; (e) contour: find the topmost-leftmost filled pixel, walk the boundary edges keeping filled pixels on the right (square tracing over the edge graph), emitting a vertex at each turn, until back at the start edge; drop collinear vertices as you go. Holes are never visited because the walk follows the outer boundary only.

- [ ] **Step 4: Run tests to verify they pass**

Run: `build/build/tests/Release/slideio-viewer-core-tests.exe "[AnnotationWand]"`
Expected: pass.

- [ ] **Step 5: Commit**

```bash
git add src/core/include/slideio/viewer/core/AnnotationWand.h src/core/src/AnnotationWand.cpp src/core/CMakeLists.txt tests/CMakeLists.txt tests/core/AnnotationWandTest.cpp
git commit -m "feat(core): wand flood fill and pixel-edge contour over an RGB buffer"
```

---

### Task 4: ui policy — tools, drag owner, stroke target, sizes, wheel steps

**Files:**
- Modify: `src/ui/include/slideio/viewer/ui/AnnotationInteraction.h:16-40` (enums), `:130` (`overlayNeedsPainting`)
- Modify: `src/ui/src/AnnotationInteraction.cpp` (`resolveDragOwner`, `overlayNeedsPainting`)
- Create: `src/ui/include/slideio/viewer/ui/AnnotationRegionInteraction.h`, `src/ui/src/AnnotationRegionInteraction.cpp`
- Modify: `src/ui/CMakeLists.txt` (add the `.cpp`), `tests/CMakeLists.txt:104-131` (add test)
- Modify: `src/ui/src/AnnotationShapeName.cpp` — the `switch` over `AnnotationTool`, if one exists there, gains Brush and Wand (both name "Polygon")
- Test: `tests/ui/AnnotationRegionInteractionTest.cpp`, `tests/ui/AnnotationInteractionTest.cpp`

**Interfaces:**
- Produces: `AnnotationTool::Brush`, `AnnotationTool::Wand`; `DragOwner::RegionStroke`; `overlayNeedsPainting(bool hasAnnotations, bool drawing, bool tracePending, bool anglePending, bool resultsAttached, bool regionStrokeActive, bool brushCursorVisible)`; and in `AnnotationRegionInteraction.h` (namespace `slideio::viewer::ui`):
```cpp
constexpr int kDefaultBrushDiameterPx = 40, kBrushDiameterMinPx = 4, kBrushDiameterMaxPx = 400;
constexpr int kDefaultWandTolerance = 25, kWandToleranceMin = 1, kWandToleranceMax = 120;
constexpr int kWandWindowPx = 256;
constexpr double kWandResampleScreenPx = 8.0, kSimplifyScreenPx = 0.5, kWandStampSimplifyPx = 0.75;
enum class StrokeTarget { NewShape, EditSelected, Refused };
struct StrokeTargetDecision { StrokeTarget target = StrokeTarget::NewShape; QString refusal; };
bool isRegionTool(AnnotationTool tool);                       // Brush or Wand
bool isSubtractModifier(Qt::KeyboardModifiers mods);          // Alt or Ctrl
StrokeTargetDecision regionStrokeTarget(const core::Annotation* selected, bool pressInsideSelected,
                                        const QString& selectedLayerRefusal, Qt::KeyboardModifiers mods);
double brushRadiusSlide(int diameterPx, double viewportScale);    // diameter / 2 / scale; 0 for scale <= 0
QRect wandWindow(QPoint cursor, QSize viewportSize, int windowPx = kWandWindowPx);
int steppedBrushDiameter(int current, int wheelSteps);        // ×1.2 per step up, ÷1.2 down, rounded, clamped; at least ±1
int steppedWandTolerance(int current, int wheelSteps);        // ±5 per step, clamped
bool wheelAdjustsRegionTool(AnnotationTool tool, Qt::KeyboardModifiers mods); // isRegionTool && Ctrl
```
  `regionStrokeTarget` rules (spec §7.1): candidate iff `selected != nullptr && core::typeOf(selected->geometry()) == AnnotationType::Polygon`; `EditSelected` iff candidate && (pressInside || Shift); then if `!selectedLayerRefusal.isEmpty()` → `Refused` with that text; subtract with no `EditSelected` → `Refused` with "Hold Alt or Ctrl over the selected polygon to erase from it."; else `NewShape`.
- Consumes: `core::typeOf`, `core::Annotation`.

- [ ] **Step 1: Write the failing tests**

Extend `tests/ui/AnnotationInteractionTest.cpp`: `resolveDragOwner(Qt::LeftButton, NoModifier, false, AnnotationTool::Brush, false) == DragOwner::RegionStroke`, same for Wand, with hit true as well; Space still pans for Brush; `overlayNeedsPainting(false,false,false,false,false,true,false)` and `(…,false,true)` true, all-false false. Update every existing `overlayNeedsPainting` call in that file to the seven-argument form.

New `tests/ui/AnnotationRegionInteractionTest.cpp`, tagged `[ui][AnnotationRegionInteraction]`, building a `core::Annotation` through `app::AnnotationModel` is not available in ui-tests — construct `core::Annotation` directly as `AnnotationTest.cpp` does (check its constructor) with a `PolygonGeometry` square and with a `RectangleGeometry`:
```cpp
"a closed polygon pressed inside is EditSelected"
"Shift edits the selected polygon from outside"
"outside without Shift is NewShape"
"a selected rectangle is never a target" -> NewShape (NoModifier), Refused (Alt)
"no selection with Alt is Refused with the erase text"; same with Ctrl
"a locked layer refusal wins" -> Refused, refusal == the passed text
"brushRadiusSlide": (40, 2.0) == 10.0; (40, 0.5) == 40.0; (40, 0.0) == 0.0
"wandWindow centres and clamps": cursor (500,400) in 1200x900 -> QRect(372,272,256,256); cursor (10,10) -> QRect(0,0,256,256); cursor (1190,890) -> QRect(944,644,256,256); viewport 200x150 -> QRect(0,0,200,150)
"steppedBrushDiameter": (40, +1) == 48; (40, −1) == 33; (400, +1) == 400; (4, −1) == 4; (5, −1) == 4
"steppedWandTolerance": (25,+1)==30; (25,−1)==20; (118,+1)==120; (3,−1)==1
"wheelAdjustsRegionTool": (Brush, Ctrl) true; (Wand, Ctrl) true; (Brush, NoModifier) false; (Rectangle, Ctrl) false
```

- [ ] **Step 2: Add the test file to `tests/CMakeLists.txt`; build to verify failure**

Expected: compile errors for the new names.

- [ ] **Step 3: Implement**

Enum values appended at the end of both enums. `resolveDragOwner`: `isRegionTool(tool)` → `RegionStroke` where it currently returns `Tool` (after the Space and button rules). New `.cpp` with the rules above; the status strings are the spec's.

- [ ] **Step 4: Build, run the ui suite**

Run: `cmake --build build/build --config Release && ctest --test-dir build/build -C Release -R ui-tests --output-on-failure`
Expected: pass. (Expect `ViewportWidget.cpp` to fail compiling until `overlayNeedsPainting`'s call at `:5642` gets `false, false` appended — do that in this task.)

- [ ] **Step 5: Commit**

```bash
git add src/ui/include/slideio/viewer/ui/AnnotationInteraction.h src/ui/src/AnnotationInteraction.cpp src/ui/include/slideio/viewer/ui/AnnotationRegionInteraction.h src/ui/src/AnnotationRegionInteraction.cpp src/ui/CMakeLists.txt src/ui/src/ViewportWidget.cpp src/ui/src/AnnotationShapeName.cpp tests/CMakeLists.txt tests/ui/AnnotationInteractionTest.cpp tests/ui/AnnotationRegionInteractionTest.cpp
git commit -m "feat(ui): brush and wand tool enums and the pure stroke decisions"
```

---

### Task 5: Settings and Preferences

**Files:**
- Modify: `src/ui/include/slideio/viewer/ui/AnnotationSettings.h:70-74`, `src/ui/src/AnnotationSettings.cpp:14,60-78`
- Modify: `src/ui/include/slideio/viewer/ui/PreferencesDialog.h:25-50`, `src/ui/src/PreferencesDialog.cpp:19-60,101-103`
- Modify: `src/ui/src/MainWindow.cpp:2389-2440` (`openPreferences`)
- Test: `tests/ui/AnnotationSettingsTest.cpp`

**Interfaces:**
- Produces: `int AnnotationSettings::brushDiameterPx() const; void setBrushDiameterPx(int); int wandTolerance() const; void setWandTolerance(int);` — read clamps to the ranges, a missing key yields the default; `PreferencesDialog(const QString& workspaceDirectory, const QString& userName, const QStringList& categories, const BuiltLevelCacheSettings& cacheSettings, int brushDiameterPx, int wandTolerance, QWidget* parent = nullptr)` with getters `int brushDiameterPx() const; int wandTolerance() const;` (two `QSpinBox`, suffix " px" on the brush, ranges from Task 4's constants, rows "Brush diameter:" and "Wand tolerance:").
- Consumes: Task 4 constants.

- [ ] **Step 1: Write the failing tests** in `AnnotationSettingsTest.cpp` (INI-file constructor): default 40 and 25 with no key; `setBrushDiameterPx(500)` reads back 400; `setWandTolerance(0)` reads back 1; a hand-written INI value `annotations/brushDiameterPx=12` reads 12.
- [ ] **Step 2: Run `ctest -R ui-tests` to verify failure** (compile error).
- [ ] **Step 3: Implement** settings (keys `annotations/brushDiameterPx`, `annotations/wandTolerance`), the dialog fields, and in `openPreferences` pass `annotationSettings->brushDiameterPx()`/`wandTolerance()` in and after Accepted call `annotationSettings->setBrushDiameterPx(dialog.brushDiameterPx())`, `setWandTolerance(dialog.wandTolerance())`, then `viewportWidget->setBrushDiameterPx(...)`/`setWandTolerance(...)` — those two viewport setters arrive in Task 6; add them here as declared-and-stored members on `ViewportWidget` (`int brushDiameterPx`, `int wandTolerance` in Impl) so this task compiles on its own.
- [ ] **Step 4: Build and run ui-tests** — Expected: pass.
- [ ] **Step 5: Commit** — `git commit -m "feat(ui): brush diameter and wand tolerance preferences"`.

---

### Task 6: The brush stroke in `ViewportWidget` and MainWindow wiring

**Files:**
- Modify: `src/ui/include/slideio/viewer/ui/ViewportWidget.h` (public: `setBrushDiameterPx`, `setWandTolerance`; signals `brushDiameterChanged(int)`, `wandToleranceChanged(int)`; private: `beginRegionStroke`, `addRegionStamp`, `commitRegionStroke`, `cancelRegionStroke`, `paintBrushCursor`)
- Modify: `src/ui/src/ViewportWidget.cpp` — Impl (`:1696-1860` area), `mousePressEvent:5815-5935`, `mouseMoveEvent:6156-6292`, `mouseReleaseEvent:6004-6092`, `wheelEvent:6296`, Escape `:6439`, `focusOutEvent:6600-6655`, `setActiveTool:4721`, `releaseSlide:2852`, `resetAnnotationState:4758`, `isDragInFlight:3984`, `updateCursor:4881`, `paintAnnotations:4675` end, `paintGL:5642`, `leaveEvent`/`enterEvent` (add if absent)
- Modify: `src/ui/src/MainWindow.cpp` — `:324-333` member, `:802-805` action, `:829`, `:842`, `:855`, `:1044` menu, `:1210` addAction, `:1258` triggered, `:1312` checked + status hint, `:2600` availability; connect the two new signals to settings + `showTransientMessage(tr("Brush: %1 px"))` / `tr("Wand tolerance: %1")`; at startup push settings into the viewport.

**Interfaces:**
- Consumes: Task 2 (`capsule`, `regionUnion`, `regionDifference`, `simplifiedRing`), Task 4 (`regionStrokeTarget`, `brushRadiusSlide`, `isSubtractModifier`, `steppedBrushDiameter`, `wheelAdjustsRegionTool`, `DragOwner::RegionStroke`), Task 5 setters.
- Produces: Impl `struct RegionStroke { bool active; bool subtract; StrokeTarget target; std::string editedId; std::optional<core::Annotation> original; core::PolygonGeometry working; core::PointF lastSample; double radiusSlide; bool refusalReported; bool edgeReported; bool releasePending; }` and `void addRegionStamp(const core::PolygonGeometry& stamp)` which Task 7 feeds from the wand.

- [ ] **Step 1: Wire the Brush action in MainWindow** mirroring `rulerToolAction` at each of the nine sites listed above, shortcut `"B"`, status tip "Paint a region by dragging; Alt or Ctrl erases from the selected polygon; Ctrl+wheel sets the size". Status hint on `activeToolChanged` for Brush: the same sentence. Add Brush and Wand to `applyAnnotationAvailability`.
- [ ] **Step 2: Press.** In `mousePressEvent` after the `activeLayerRefusal` block (`:5836-5840`, extend its condition to `owner == DragOwner::Tool || owner == DragOwner::RegionStroke`): if `owner == RegionStroke` → `beginRegionStroke(event)`: compute `pressInside = !pressHitId.empty() && pressHitId == annotations->selectedId()`, call `regionStrokeTarget(annotations->find(selectedId), pressInside, lockRefusal(selectedId), event->modifiers())`; `Refused` → emit `annotationEditBlocked`, do not start, accept; else set `dragOwner = RegionStroke`, `dragButton`, `pressPos`, fill `RegionStroke` (`original = *find(id)` for `EditSelected`, `working = polygon of the original`), `radiusSlide = brushRadiusSlide(brushDiameterPx, scale)`, `lastSample = slide point`, and for the Brush `addRegionStamp(core::capsule(p, p, radiusSlide))`.
- [ ] **Step 3: `addRegionStamp`.** `RegionEdit e = subtract ? regionDifference(working, stamp) : regionUnion(working, stamp)`; `None` → `working = *e.ring`, and for `EditSelected` `annotations->setGeometry(editedId, working)`; `NoChange` → nothing; other refusals → if `!refusalReported` emit `annotationEditBlocked` with the §5.4 text and set it. `update()`.
- [ ] **Step 4: Move.** In `mouseMoveEvent`, a `RegionStroke` branch: for the Brush, if `shouldAppendTrailPoint(lastSample, cursor, scale)` → `addRegionStamp(capsule(lastSample, cursor, radiusSlide)); lastSample = cursor`. Also track `brushCursorPos = event->pos()` and `brushCursorVisible = (activeTool == Brush)` on every move; `leaveEvent` clears it.
- [ ] **Step 5: Release and the other exits.** `mouseReleaseEvent`: before the pending-trace block, `if (dragOwner == RegionStroke && event->button() == dragButton) { commitRegionStroke(); accept; update; return; }` — returning so the click-selection block does not run. `commitRegionStroke()`: `NewShape`: if `working` is empty → end; `working = simplifiedRing(working, kSimplifyScreenPx / scale)`; refuse below `kMinPolygonVertices` (end silently); `annotationsEditable()` else `readOnlyEditMessage()`; `activeLayerRefusal()` else refuse; `id = annotations->add(working)`, `pushCreateCommand(id)`, `setSelected(id)`. `EditSelected`: if `core::sameVertices(polygon of *find(editedId), polygon of original)` → `annotations->restore(*original)`; else `pushGeometryCommand(editedId, *original, activeTool == Brush ? tr("Brush") : tr("Wand"))`. Then clear `RegionStroke`, `dragOwner = None`, `dragButton = NoButton`, `updateCursor()`. `cancelRegionStroke()`: `EditSelected` → `restore(*original)`; clear state. Escape → `cancelRegionStroke()` as the first branch; `focusOutEvent` → `commitRegionStroke()` beside the `commitDrawDrag` call; `setActiveTool` → `commitRegionStroke()` after `commitTextEditing()`; `releaseSlide` → `commitRegionStroke()` beside `commitTextEditing()` before `aboutToCloseSlide`; `resetAnnotationState` → clear the struct; `isDragInFlight` → include `RegionStroke`.
- [ ] **Step 6: Wheel.** At the top of `wheelEvent` after the controller guard: `if (wheelAdjustsRegionTool(activeTool, event->modifiers())) { steps = round(angleDelta/120); Brush → brushDiameterPx = steppedBrushDiameter(...); emit brushDiameterChanged; Wand → wandTolerance = steppedWandTolerance(...); emit wandToleranceChanged; accept; update; return; }`.
- [ ] **Step 7: Painting and cursor.** `updateCursor`: `case DragOwner::RegionStroke:` → Brush `Qt::BlankCursor`, Wand `Qt::CrossCursor`; tool fallback: Brush → `BlankCursor`, Wand → `CrossCursor`. `paintAnnotations` end: (a) `NewShape` stroke with a non-empty `working`: fill `screenPath(outline(working))` with the preview colour at alpha 0x40 and stroke it with the dashed preview pen; (b) `paintBrushCursor`: when `brushCursorVisible`, a 1 px circle of `brushDiameterPx` at `brushCursorPos` in the preview colour, dashed when `isSubtractModifier(QGuiApplication::keyboardModifiers())`, plus a 2 px centre dot. Pass `regionStroke.active`, `brushCursorVisible` to `overlayNeedsPainting` at `:5642`.
- [ ] **Step 8: Build, install, smoke.** `cmake --build build/build --config Release && cmake --install build/build --config Release` (viewer not running — check `tasklist | grep slideio-viewer`); run `ctest`; then run checks AS1–AS7 of the spec against `build/install/release/bin/slideio-viewer.exe` and record results in spec §11.
- [ ] **Step 9: Commit** — `git commit -m "feat(ui): brush tool — paint, erase and refine polygons as one undo step"`.

---

### Task 7: The wand — request, readback, stamp

**Files:**
- Modify: `src/ui/src/ViewportWidget.cpp` — Impl (`struct WandRequest { QRect window; QPoint seed; }`, `std::optional<WandRequest> wandRequest`, `QPoint lastWandSample`), `beginRegionStroke` (Wand branch), `mouseMoveEvent` (Wand branch), `mouseReleaseEvent` (`releasePending`), `paintGL:5628-5636` (serve), `paintAnnotations` (window square)
- Modify: `src/ui/include/slideio/viewer/ui/ViewportWidget.h` (private `void serveWandRequest()`)
- Modify: `src/ui/src/MainWindow.cpp` (Wand action, `"W"`, status tip "Click tissue to select pixels of similar colour; drag to add; Alt or Ctrl erases; Ctrl+wheel sets the tolerance"; same nine sites)

**Interfaces:**
- Consumes: Task 3 `wandRegion`, Task 4 `wandWindow`, `kWandResampleScreenPx`, `kWandStampSimplifyPx`, Task 6 `addRegionStamp`, `RegionStroke`.

- [ ] **Step 1: Request.** Wand press: after the common `beginRegionStroke` setup, `wandRequest = {wandWindow(event->pos(), size()), event->pos()}`, `lastWandSample = event->pos()`, `update()`. Move during a Wand stroke: if `(pos − lastWandSample).manhattanLength() >= kWandResampleScreenPx` → replace `wandRequest`, `lastWandSample = pos`, `update()`.
- [ ] **Step 2: Release before service.** In the release branch of Task 6: if `activeTool == Wand && wandRequest.has_value()` → `regionStroke.releasePending = true; dragOwner = None; dragButton = NoButton; update(); return` (do not commit yet). `serveWandRequest()` commits when `releasePending` after feeding the stamp. Escape, tool change, slide close and focus loss drop the request (`wandRequest.reset()`) before their Task 6 handling.
- [ ] **Step 3: Serve.** In `paintGL`, after the `tilesSkipped`/snapshot block at `:5628-5636` and before the overlay `if`: `if (wandRequest && slideOpen && regionStroke.active) serveWandRequest();`. `serveWandRequest()`: `dpr = devicePixelRatioF()`; `QRect w = wandRequest->window.intersected(rect())`; if empty → reset and return; device rect `dx = round(w.x()*dpr)`, `dw = round(w.width()*dpr)`, `dh`, `dy = fbHeight − round((w.y()+w.height())*dpr)`; `glPixelStorei(GL_PACK_ALIGNMENT, 1)`; `glReadPixels(dx, dy, dw, dh, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data())`; flip rows and pack to RGB8; seed `sx = round((seed.x() − w.x())*dpr)`, `sy` likewise, clamped to the buffer; `WandResult r = wandRegion({dw, dh, rgb.data()}, sx, sy, wandTolerance)`; if `r.ring`: map each vertex `(px, py)` → screen `(w.x() + px/dpr, w.y() + py/dpr)` → `controller->screenToSlide` → `PolygonGeometry`; `stamp = simplifiedRing(stamp, kWandStampSimplifyPx / scale)`; `addRegionStamp(stamp)`; if `r.touchedEdge && !edgeReported` emit `annotationEditBlocked(tr("The selection reached the edge of the wand's reach; zoom out to select a larger area."))`, set it. Reset `wandRequest`; if `releasePending` → `commitRegionStroke()`.
- [ ] **Step 4: Paint** the current `wandRequest->window` (or the last served window while the stroke is active) as a 1 px `Qt::DotLine` rectangle in the preview colour.
- [ ] **Step 5: MainWindow** Wand action at the nine sites; status hint on `activeToolChanged`; `wandToleranceChanged` → settings + "Wand tolerance: %1".
- [ ] **Step 6: Build, install, smoke** AS8–AS11 (AS8 once at 100% and once at 150% Windows scaling), record in spec §11.
- [ ] **Step 7: Commit** — `git commit -m "feat(ui): wand tool — grow a polygon over similar on-screen pixels"`.

---

### Task 8: Remaining manual checks and documentation

**Files:**
- Modify: `docs/superpowers/specs/2026-12-28-annotation-brush-wand-design.md` §11 (results)
- Modify: `CLAUDE.md` — architecture table (core: `AnnotationRegion`, `AnnotationWand`; ui `.cpp` count), a "Key Design Decisions" paragraph: ring-only and its refusals, Clipper2 PRIVATE, the framebuffer readback and why, EditSelected never simplified, Alt-or-Ctrl, Ctrl+wheel, the exits table, group AS result
- Modify: `documents/implementation-stages.md` (the two tools landed)
- Modify: `docs/superpowers/specs/2026-10-19-deferred-findings.md` if the round defers anything

- [ ] **Step 1: Run AS12–AS15** (read-only slide via a second instance; locked layer; GeoJSON round-trip and measurements CSV; vertex preservation after a notch) and record every AS result with what was observed.
- [ ] **Step 2: Write the CLAUDE.md paragraph and the stages line.**
- [ ] **Step 3: Run the full suite one more time** (`ctest --test-dir build/build -C Release`) and confirm the installed binary's timestamp is newer than the last source change.
- [ ] **Step 4: Commit** — `git commit -m "docs: brush and wand tools — decisions, manual group AS results"`.
