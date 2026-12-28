# Polygons with Holes Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** A region annotation with holes — a new `core::RegionGeometry` the brush and wand produce and edit, the file stores under its own type name, GeoJSON carries both ways, and an Edit > Fill Holes action flattens.

**Architecture:** One new variant alternative (outer ring + hole rings) appended to `AnnotationGeometry`, with `core::Outline` changed to carry rings so every consumer is forced to decide what a hole means for it. A region with no holes is always stored as a plain `PolygonGeometry` (`core::normalizedRegion` is the only constructor the model sees). The Clipper arithmetic reads the hole children of its result tree instead of refusing them and un-pinches rings that touch. The painter, hit test and measurement all read the same rings with the same even-odd rule.

**Tech Stack:** C++17, Qt 6 Widgets/OpenGL, Clipper2 1.5.3, Catch2 v3.

**Spec:** `docs/superpowers/specs/2026-12-28-annotation-polygon-holes-design.md`

## Global Constraints

- Core stays Qt-free; Clipper2 appears in no core public header (CLAUDE.md).
- `RegionGeometry{outer, holes}` is appended LAST to `AnnotationGeometry`; `AnnotationType::Region` appended last; file type name `"region"`, GeoJSON `slideio.type` `"region"`, shape name **"Region"**; `schemaVersion` does not move (spec §4, §6).
- **Invariant:** a region with no holes never exists in the model or on disk; `core::normalizedRegion` returns a `PolygonGeometry` when `holes` is empty, and the serializer refuses to write a region with an empty `holes` (§4, §6).
- Every ring, outer or hole, needs `kMinPolygonVertices` (3) on read and write (§6).
- `Outline` becomes `{std::vector<std::vector<PointF>> rings; bool closed}`, `rings[0]` the path or outer ring; `outline()` drops consecutive duplicate vertices per ring (§4).
- Even-odd everywhere: `hitTest` inside = XOR over all rings, painter sub-path per ring with `Qt::OddEvenFill`, area = |outer| − Σ|holes|, perimeter = Σ ring lengths (§4, §5, §11).
- **A touch is legal, a crossing is not:** `isSelfIntersecting(Outline)` keeps its within-ring rule and across rings counts only proper crossings and collinear overlaps, never a shared endpoint (§5). `measure()` also withholds the area when rings are not nested (§5, §9's "first vertex not on the boundary" rule).
- Arithmetic: `RegionRefusal` loses `WouldMakeHole`; one outer with hole children is accepted; an island (a hole with a child) is `WouldSplit`; pinched rings are un-pinched first (§7). Simplification is per ring with the existing fallbacks (§7).
- Brush target: a closed polygon OR a region is a candidate; "inside" is `core::hitTestOuter` (the outer ring alone) (§8).
- Vertex editing never touches a region; the wand does not trace holes (§2 non-goals).
- Fill Holes: `Ctrl+Shift+H`, Edit menu after Move to Layer and the list's row menu, one `pushGeometryCommand` step named "Fill Holes", gated like Delete (§10).
- No CSV header change (§2). Never run a Qt-linked test `.exe` directly; `core-tests` is the one safe to run. Never use floating-point `std::to_chars`/`from_chars`.

## Review Focus

1. **A hole touching the outer ring at one vertex** (the wand's commonest output) must measure and stay brush-editable — Task 1 pins `isSelfIntersecting` false for a shared endpoint across rings and area 96 for the touching square; Task 2 pins the un-pinched Clipper result.
2. **A hole-free result must come back as a polygon**, or an older build refuses a file for nothing — Task 1 pins `normalizedRegion` with empty holes is `PolygonGeometry`; Task 2 pins that erasing a hole open to the outside yields `holes.empty()`; Task 4 pins a `"region"` GeoJSON feature with one ring imports as a polygon.
3. **A press inside a hole of the selected region must edit the region**, not start a new shape — Task 3 pins `regionStrokeTarget` with `pressInsideSelected` computed by `hitTestOuter`.
4. **Any `Outline` consumer still reading one ring silently fills holes** — the type change makes this a compile error; Task 1's step list names every site and the reviewer checks that none takes `rings[0]` where the spec says "all rings" (painter, measurement, GeoJSON writer, self-intersection).
5. **An imported hole outside its exterior** (hand-edited file) must not be subtracted from an area it is not in — Task 4 pins `invalidGeometry`; Task 1 pins `measure()` withholds the area for a non-nested region loaded from the annotation file.

---

### Task 1: `core::RegionGeometry` — the type, rings in `Outline`, measurement, serializer, and every dispatch site

**Files:**
- Modify: `src/core/include/slideio/viewer/core/AnnotationGeometry.h` (struct, enum, variant, `Outline`, helpers)
- Modify: `src/core/src/AnnotationGeometry.cpp` (overloads at the sites listed at lines 43–484)
- Modify: `src/core/include/slideio/viewer/core/AnnotationMeasurement.h`, `src/core/src/AnnotationMeasurement.cpp`
- Modify: `src/core/src/AnnotationSerialization.cpp` (`isRepresentableShape`, `shapeToJson`, `geometryTypeName`, `readGeometry` chain, new `readRegion`)
- Modify: `src/core/src/AnnotationGeoJson.cpp` (`GeometryVisitor` operator for the region; `exportPoints`, `ring`, `polygonGeometry` over rings — the writer only; the reader is Task 4)
- Modify: `src/core/src/AnnotationDecoration.cpp` (`decorationFor`: none), `src/core/src/BoxResize.cpp` (`replaceBox`: `std::nullopt`), `src/core/src/AnnotationRegion.cpp:219` and `src/ui/src/AnnotationRegionInteraction.cpp:58` only if they stop compiling (they pass an `Outline` through; they should not)
- Modify: `src/ui/src/AnnotationShapeName.cpp` (visitor + `shapeTypeName` switch: "Region"), `src/ui/src/ViewportWidget.cpp:4535-4560` (`screenPath` over rings), `:4713` and `paintDecoration` (anchor from `rings[0]`), `:4775` (paint loop), `src/ui/src/AnnotationPropertiesPanel.cpp:358` (wording for a region)
- Test: `tests/core/AnnotationGeometryTest.cpp`, `tests/core/AnnotationMeasurementTest.cpp`, `tests/core/AnnotationSerializationTest.cpp`, `tests/core/AnnotationGeoJsonTest.cpp`, `tests/ui/AnnotationShapeNameTest.cpp`

**Interfaces:**
- Produces (all in `slideio::viewer::core`, `AnnotationGeometry.h`):
```cpp
using Ring = std::vector<PointF>;
struct RegionGeometry { Ring outer; std::vector<Ring> holes; };   // appended LAST to the variant
// AnnotationType gains Region, appended last
struct Outline { std::vector<Ring> rings; bool closed = true; };
struct RingSet { Ring outer; std::vector<Ring> holes; };
[[nodiscard]] AnnotationGeometry normalizedRegion(Ring outer, std::vector<Ring> holes);
[[nodiscard]] std::optional<RingSet> ringSetOf(const AnnotationGeometry& geometry);   // closed polygon or region only
[[nodiscard]] bool hitTestOuter(const AnnotationGeometry& geometry, PointF point, double toleranceSlideUnits); // hitTest of the outer ring alone; == hitTest for every non-region shape
[[nodiscard]] bool sameRingSet(const RingSet& a, const RingSet& b);   // exact, vertex for vertex, holes in the same order (the sameVertices rule)
[[nodiscard]] bool ringsNested(const Ring& outer, const std::vector<Ring>& holes);  // §9 rule: each hole's first vertex NOT on the ring's boundary decides; all-on-boundary fails
```
  `AnnotationMeasurement.h`: `isSelfIntersecting(const Outline&)` keeps its signature with the across-ring rule of §5. `ShapeMetrics` unchanged. `measure()` on a region: `selfIntersecting = isSelfIntersecting(outline) || !ringsNested(outer, holes)`.
  Serializer JSON: `{"type":"region","outer":[{x,y}...],"holes":[[{x,y}...],...]}`, annotation-level `"type":"region"`.
  Later tasks rely on: `normalizedRegion`, `ringSetOf`, `hitTestOuter`, `sameRingSet`, `ringsNested`, `Outline::rings`, `AnnotationType::Region`.

- [ ] **Step 1: Write the failing core tests**

`tests/core/AnnotationGeometryTest.cpp`, tag `[core][AnnotationGeometry]`, helper `Ring square(double x0, double y0, double side)` counter-clockwise, `RegionGeometry holed()` = `square(0,0,10)` with hole `square(4,4,2)`:
```cpp
TEST_CASE("a region's hit test is even-odd over its rings")
  hitTest(holed, {1,1}, 0) true; hitTest(holed, {5,5}, 0) false (in the hole); hitTest(holed, {4,5}, 0) true (on the hole's edge, zero tolerance); hitTest(holed, {5,5}, 1.0) true (within tolerance of the hole edge)
TEST_CASE("hitTestOuter ignores holes") hitTestOuter(holed, {5,5}, 0) true; for a polygon hitTestOuter == hitTest at three points
TEST_CASE("a region's bounding box, outline and translation cover every ring")
  boundingBox == {0,0}-{10,10}; outline(holed).rings.size() == 2 and .closed; translated(holed, 1, 2) moves the hole's first vertex to {5,6}
TEST_CASE("a region has no well-defined area by type") hasWellDefinedArea false; typeOf == Region
TEST_CASE("normalizedRegion stores a hole-free ring set as a polygon")
  holds_alternative<PolygonGeometry>(normalizedRegion(square(0,0,10), {})); holds_alternative<RegionGeometry>(normalizedRegion(square(0,0,10), {square(4,4,2)}))
TEST_CASE("ringSetOf answers for a closed polygon and a region only") polygon -> outer set, holes empty; region -> both; open polyline, ellipse, point -> nullopt
TEST_CASE("sameRingSet is exact and order-sensitive") equal -> true; one coordinate off by 1e-9 -> false; holes swapped -> false
TEST_CASE("ringsNested decides by the first vertex off the boundary")
  hole square(4,4,2) in square(0,0,10) true; hole square(20,20,2) false; hole inside another hole false;
  hole whose FIRST vertex is {0,5} (on the outer's left edge) and next {2,5},{2,7},{0,7}: true (decided by {2,5}); a hole with all four vertices on the outer boundary: false
TEST_CASE("outline drops consecutive duplicates in every ring") a hole with a repeated vertex -> rings[1].size() == 4
```
`tests/core/AnnotationMeasurementTest.cpp`, tag `[core][AnnotationMeasurement]`:
```cpp
TEST_CASE("a region's area is the outer minus its holes and its perimeter counts every ring")
  holed(): area == 96 (Approx), outlineLength == 48, selfIntersecting false; two holes square(1,1,1) and square(7,7,2): area 95
TEST_CASE("a hole touching the outer ring at a vertex still measures")
  hole (0,0)(2,0)(2,2)(0,2) in square(0,0,10) [touches at (0,0) and shares two edge segments -- use a diamond instead: hole (0,5)(2,3)(4,5)(2,7) touching the left edge at (0,5) only]: area == 100 - 8 = 92, selfIntersecting false
TEST_CASE("two holes touching each other at a vertex still measure") square holes (2,2,2) and (4,4,2) touching at (4,4): area 92
TEST_CASE("a hole crossing the outer ring withholds the area") hole square(9,4,2) crossing the right edge: area absent, selfIntersecting true
TEST_CASE("a hole outside the outer ring withholds the area") hole square(20,20,2): area absent, selfIntersecting true
TEST_CASE("segments of different rings sharing an endpoint are not an intersection") isSelfIntersecting over an Outline of two rings sharing exactly one vertex -> false; two rings with a proper crossing -> true; a hole edge collinear-overlapping an outer edge -> true
TEST_CASE("a region scales each ring on non-square pixels") holed() at PixelSize{2,1}: area 192
TEST_CASE("measureKnown on a region reuses the answer") measureKnown(holed, {1,1}, true) has no area
```
`tests/core/AnnotationSerializationTest.cpp` (style of the existing round trips):
```cpp
TEST_CASE("a region round-trips with its holes") write a document with holed(); read back; REQUIRE the geometry is a RegionGeometry equal ring for ring; the annotation-level "type" is "region"
TEST_CASE("a region with a two-vertex hole refuses to serialize and to parse") both directions name "holes"
TEST_CASE("a region with no holes refuses to serialize and to parse") problem text contains "a region without holes is a polygon"
TEST_CASE("the geometry type name of a region is region") via the written JSON's geometry.type
```
`tests/core/AnnotationGeoJsonTest.cpp`:
```cpp
TEST_CASE("a region is written as a Polygon with interior rings") coordinates.size() == 2; coordinates[1].front() == coordinates[1].back(); slideio.type == "region"
TEST_CASE("every existing shape still writes one ring") the existing "each shape maps to its GeoJSON geometry" test is kept green; add one assertion that a plain polygon's coordinates.size() == 1
```
`tests/ui/AnnotationShapeNameTest.cpp`: extend "every geometry type has a user-visible name" with a `RegionGeometry` → "Region", and "shapeName and shapeTypeName agree" with `AnnotationType::Region`.

- [ ] **Step 2: Run the core tests to verify they fail**

Run: `cmake --build build/build --config Release --target slideio-viewer-core-tests`
Expected: compile errors naming `RegionGeometry`, `Ring`, `rings`.

- [ ] **Step 3: Add the type and change `Outline`; let the compiler enumerate the sites**

In `AnnotationGeometry.h` add `Ring`, `RegionGeometry` (with the spec §4 comment, including the INVARIANT), `RingSet`, append `Region` to the enum and `RegionGeometry` to the variant, change `Outline`, declare the five helpers. Build `slideio-viewer-core` and fix each error in order. In `AnnotationGeometry.cpp`: `hitTestShape(const RegionGeometry&)` = XOR of `pointInPolygon` over outer and every hole (rings below 3 vertices skipped, as `resultContains` does), else any ring's `distanceToSegment` ≤ tolerance; `typeOfShape` → `Region`; `outlineShape` → every ring through the existing duplicate-dropping, `closed = true`; `translatedShape` → every ring; `boundingBox` → outer; `hasWellDefinedArea` → false. Every existing `outlineShape` wraps its point list in `rings[0]`. `hitTestOuter`: `std::visit`; for a region `hitTestShape(PolygonGeometry{outer, true}, ...)`, else `hitTest`. `normalizedRegion`, `ringSetOf`, `sameRingSet`, `ringsNested` as specified (`ringsNested` uses `closestPointOnSegment` distance `== 0.0` for "on the boundary").

- [ ] **Step 4: Measurement**

`measureOutline`: perimeter over every ring; area `|shoelace(rings[0])| − Σ|shoelace(rings[i])|` after scaling each ring; the single-ring short cuts read `rings[0]`. `isSelfIntersecting(const Outline&)`: gather every segment tagged with its ring; the existing within-ring exclusions; across rings exclude a pair whose intersection is exactly a shared endpoint (compare the endpoints with `==` before the segment test; a collinear overlap longer than a point still counts). `measure()`: for a region, `crosses = isSelfIntersecting(shape) || !ringsNested(region.outer, region.holes)`.

- [ ] **Step 5: Serializer**

`kRegionTypeName = "region"`; `isRepresentableShape(const RegionGeometry&)`: outer ≥ 3, `!holes.empty()`, every hole ≥ 3, every point finite; `shapeToJson`: `outer` and `holes` arrays of `pointToJson`; `geometryTypeName` branch; `readRegion(const json&, AnnotationGeometry&, std::string& problem)` mirroring `readPolygon`, with the problems `"geometry.outer has fewer than 3 points"`, `"geometry.holes[<i>] has fewer than 3 points"`, `"geometry.holes is empty -- a region without holes is a polygon"`; add it to the `readGeometry` chain beside `kAngleTypeName`.

- [ ] **Step 6: The remaining dispatch sites and the ui**

`AnnotationGeoJson.cpp` writer: `GeometryVisitor::operator()(const RegionGeometry&)` writes `{"type":"Polygon","coordinates":[ring(outer), ring(hole)...]}`; `exportPoints` takes a ring and its minimum; `polygonGeometry` takes `std::vector<Ring>`; existing callers pass `outline(shape).rings[0]`. `decorationFor(const RegionGeometry&)` → `std::nullopt`; `replaceBox` → `std::nullopt`. `AnnotationShapeName.cpp`: `regionName()` = `translate("AnnotationShapeName", "Region")`, visitor overload, switch case. `ViewportWidget.cpp` `screenPath`: `for ring in rings: moveTo/lineTo..., if closed closeSubpath()`; `paintDecoration` reads `shape.rings[0]`; the paint loop is otherwise unchanged. `AnnotationPropertiesPanel.cpp:358`: when `annotation.type() == Region` the text is `tr("unavailable (rings cross or are not nested)")`, else the existing text. Fix any other compile error the same way; list every file touched in the commit message body.

- [ ] **Step 7: Build everything and run all four suites**

Run: `cmake --build build/build --config Release && ctest --test-dir build/build -C Release --output-on-failure`
Expected: 100% tests passed out of 4.

- [ ] **Step 8: Commit**

```bash
git add src/core src/ui/src/AnnotationShapeName.cpp src/ui/src/ViewportWidget.cpp src/ui/src/AnnotationPropertiesPanel.cpp tests/core tests/ui/AnnotationShapeNameTest.cpp
git commit -m "feat(core): RegionGeometry -- a closed polygon with holes; Outline carries rings"
```

---

### Task 2: Region arithmetic over ring sets, and the stroke that stores them

**Files:**
- Modify: `src/core/include/slideio/viewer/core/AnnotationRegion.h`, `src/core/src/AnnotationRegion.cpp:111-160` (`classify`, `combine`), `:201-223` (`simplifiedRing`)
- Modify: `src/ui/src/AnnotationRegionInteraction.cpp:78-98` (`regionRefusalMessage`: drop the `WouldMakeHole` case)
- Modify: `src/ui/src/ViewportWidget.cpp:1844-1867` (`RegionStroke::working`), `beginRegionStroke`, `:3852-3870` (`addRegionStamp`), `:3893-3930` (`commitRegionStroke`), `cancelRegionStroke`, `:5047` (preview paint)
- Test: `tests/core/AnnotationRegionTest.cpp`, `tests/ui/AnnotationRegionInteractionTest.cpp`

**Interfaces:**
- Consumes: `RingSet`, `normalizedRegion`, `ringSetOf`, `sameRingSet`, `Outline::rings` (Task 1).
- Produces (`AnnotationRegion.h`):
```cpp
enum class RegionRefusal { None, WouldSplit, WouldEmpty, NoChange };
struct RegionEdit { std::optional<RingSet> rings; RegionRefusal refusal = RegionRefusal::None; };
[[nodiscard]] RegionEdit regionUnion(const RingSet& base, const PolygonGeometry& stamp);      // empty base.outer -> the stamp as outer, no holes
[[nodiscard]] RegionEdit regionDifference(const RingSet& base, const PolygonGeometry& stamp); // empty base.outer -> NoChange
[[nodiscard]] RingSet simplifiedRings(const RingSet& rings, double tolerance);                // simplifiedRing per ring, same fallbacks
PolygonGeometry simplifiedRing(...), capsule(...) unchanged
```
  Semantics per spec §7's table; `NoChange` compares outer by `sameRing` and holes as an unordered set by `sameRing`.

- [ ] **Step 1: Write the failing tests**

`tests/core/AnnotationRegionTest.cpp`: update every existing case to the `RingSet` signatures (`RingSet{poly.vertices, {}}`; `edit.rings->outer`); the two former `WouldMakeHole` cases invert:
```cpp
TEST_CASE("regionUnion closing a C makes one outer ring and one hole") the C + closing capsule: refusal None; rings->holes.size() == 1; shoelace(outer) - shoelace(hole) within 1% of the C's area + the capsule's area outside the C
TEST_CASE("regionDifference wholly inside makes a hole") square() - disc({5,5},2): holes.size() == 1, hole area within 1% of pi*4
TEST_CASE("erasing from a hole out through the edge leaves no hole") base: square() with hole disc({5,5},2); regionDifference with capsule({5,5},{12,5},1): refusal None; holes.empty(); shoelace(outer) within 1% of 100 - 4*pi - (channel area outside the disc: a 2-wide strip from x=5 to x=10 less its overlap with the disc, computed in a comment)
TEST_CASE("a stamp inside a hole that does not reach its edge is WouldSplit") square() with hole square(3,3,4); union with disc({5,5},0.5): WouldSplit
TEST_CASE("filling a hole exactly removes it") square() with hole disc({5,5},2); union with disc({5,5},2.5): holes.empty(), shoelace(outer) == 100 within 1e-6
TEST_CASE("NoChange compares holes in any order") base: square() with holes square(1,1,1) and square(7,7,1); regionUnion with disc({5,5},0.5), which lies wholly in the filled part: NoChange, whatever order Clipper lists the holes in; the same with the base's holes listed in the other order: NoChange
TEST_CASE("simplifiedRings simplifies every ring and keeps one that would collapse") outer staircase collapses to <= 4; a triangular hole at tolerance 100 keeps its 3 vertices
TEST_CASE("a hole touching the outer ring at one vertex is accepted, however Clipper returns it")
  regionDifference(square(), diamond (0,5)(2,3)(4,5)(2,7)) -- the diamond's left vertex lies exactly on the outer's left edge, so Clipper may return one pinched outer ring or an outer plus a touching hole: expect refusal None, holes.size()==1, the hole's vertices include {0,5}, and measure() on normalizedRegion gives area 92 with nothing withheld
TEST_CASE("a hole opened at a notch corner is accepted")
  base outer (0,0)(3,0)(3,2)(2,2)(2,3)(0,3) -- a 3x3 block of unit cells less the (2,2) cell; regionDifference with the unit cell square(1,1,1): the hole touches the notch at the point (2,2); expect refusal None, holes.size()==1, area 7 by measure(), nothing withheld -- this is the wand's pixel-staircase case
TEST_CASE("two lobes joined at a point stay WouldSplit") regionUnion(RingSet{square(0,0,4),{}}, square(4,4,4)) -- touching only at (4,4): WouldSplit
```
`tests/ui/AnnotationRegionInteractionTest.cpp`: the `regionRefusalMessage` test no longer mentions `WouldMakeHole`; `WouldSplit`, `WouldEmpty` texts unchanged.

- [ ] **Step 2: Build core-tests to verify the failures**

Run: `cmake --build build/build --config Release --target slideio-viewer-core-tests`
Expected: compile errors on `RingSet` signatures and `WouldMakeHole`.

- [ ] **Step 3: Implement the arithmetic**

`combine`: `AddSubject` with `toGrid(base.outer)` and each `toGrid(hole)`; after `Execute`, walk the tree: 0 outers → `WouldEmpty`; >1 → `WouldSplit`; for the one outer, `unpinched(outer.Polygon())` → loops; if any hole child has children → `WouldSplit`; each hole `unpinched` too. `unpinched(path)`: find repeated vertices (sort a copy, as `isPinched` does); if none, one loop; else split the path at each repeated vertex into simple loops; the loop containing every other loop's first non-shared vertex (even-odd, on the grid) is the outer and the rest are holes; no such loop → `WouldSplit`. Compose the final `RingSet` through `fromGrid`; `NoChange` as specified. `regionUnion` / `regionDifference` keep their empty-base rules. `simplifiedRings` maps `simplifiedRing` over outer and holes (holes as `PolygonGeometry{hole, true}`).

- [ ] **Step 4: The stroke**

`RegionStroke::working` becomes `core::RingSet`; `beginRegionStroke` fills it from `core::ringSetOf(original->geometry())` for `EditSelected`, empty otherwise; `addRegionStamp` stores `edit.rings` and, when editing, `setGeometry(stroke.editedId, core::normalizedRegion(working.outer, working.holes))`; the commit's "back to the original" compare is `core::sameRingSet(*core::ringSetOf(stroke.original->geometry()), stroke.working)`; a new shape: `simplifiedRings` then `add(normalizedRegion(...))`, refusing when the outer has fewer than `kMinPolygonVertices`; the preview at `:5047` paints `core::outline(core::normalizedRegion(working.outer, working.holes))` when `working.outer` is non-empty. `regionRefusalMessage` loses its `WouldMakeHole` case.

- [ ] **Step 5: Build everything and run all four suites**

Run: `cmake --build build/build --config Release && ctest --test-dir build/build -C Release --output-on-failure`
Expected: 100% tests passed out of 4.

- [ ] **Step 6: Commit**

```bash
git add src/core/include/slideio/viewer/core/AnnotationRegion.h src/core/src/AnnotationRegion.cpp src/ui/src/AnnotationRegionInteraction.cpp src/ui/src/ViewportWidget.cpp tests/core/AnnotationRegionTest.cpp tests/ui/AnnotationRegionInteractionTest.cpp
git commit -m "feat: brush and wand strokes make and fill holes; pinched Clipper rings are un-pinched"
```

---

### Task 3: Target rule, list refresh, selection outline, Fill Holes

**Files:**
- Modify: `src/ui/src/AnnotationRegionInteraction.cpp:48-76` (`regionStrokeTarget` candidate), `src/ui/include/slideio/viewer/ui/AnnotationRegionInteraction.h:88` (doc of `pressInsideSelected`)
- Modify: `src/ui/src/ViewportWidget.cpp:6277-6278` (`pressInsideSelected` via `core::hitTestOuter`), `:4814` (selection outline already strokes every ring through `screenPath`; verify), new public slot `fillHoles(const std::string& id)` beside `deleteAnnotation` (`ViewportWidget.h:268`)
- Modify: `src/ui/src/AnnotationListPanel.cpp:239-259` (connect `annotationEditCompleted` → refresh one row), `:132-140` (row menu: Fill Holes), `src/ui/include/slideio/viewer/ui/AnnotationListPanel.h` (signal `fillHolesRequested(const std::string&)`)
- Modify: `src/ui/src/MainWindow.cpp:991-1010` (Edit > Fill Holes after Move to Layer), `:3935-3947` (connect the list's request), `:2663` (`applyAnnotationAvailability`)
- Test: `tests/ui/AnnotationRegionInteractionTest.cpp`

**Interfaces:**
- Consumes: `hitTestOuter`, `AnnotationType::Region`, `ringSetOf` (Task 1).
- Produces: `ViewportWidget::fillHoles(const std::string& id)` — refuses through `annotationsEditable()` and `lockRefusal(id)` (emitting `annotationEditBlocked`), does nothing for a non-region, else `setGeometry(id, PolygonGeometry{region.outer, true})` then `pushGeometryCommand(id, before, tr("Fill Holes"))`. `AnnotationListPanel::fillHolesRequested(const std::string& id)`.

- [ ] **Step 1: Write the failing ui tests**

`tests/ui/AnnotationRegionInteractionTest.cpp`:
```cpp
TEST_CASE("a selected region pressed inside is EditSelected") Annotation holding RegionGeometry; regionStrokeTarget(&a, /*pressInside*/true, {}, {}) -> EditSelected
TEST_CASE("a region whose hole touches the outer ring is still a target") the diamond-touching region of Task 1 -> EditSelected, refusal empty
TEST_CASE("a region whose hole crosses the outer ring is refused") -> Refused with the crosses-itself text
```
Pure-function note for `hitTestOuter`: Task 1 already pins it; here the viewport's use is wiring and is covered by AT9's manual check.

- [ ] **Step 2: Build ui-tests and verify the failures**

Run: `cmake --build build/build --config Release --target slideio-viewer-ui-tests`
Expected: the three new cases fail (candidate false for a region).

- [ ] **Step 3: Implement**

`regionStrokeTarget`: `candidate = selected && (type == Polygon || type == Region)`. `ViewportWidget.cpp:6277`: `core::hitTestOuter(selected->geometry(), m_impl->movePressSlide, tolerance)`. `fillHoles` as specified. `AnnotationListPanel`: on `annotationEditCompleted(id)` find the row by `kIdRole` and reset its type and label columns from the model's annotation (`shapeName`, the label rule `annotationRows` uses — call the pure row builder for that one annotation); row menu gains `tr("Fill Holes")`, enabled only when the row's annotation is a region, emitting `fillHolesRequested(id)`. `MainWindow`: `fillHolesAction` (`tr("Fill &Holes")`, `QKeySequence("Ctrl+Shift+H")`), added after the Move to Layer menu; enabled = slide editable AND the selected annotation is a region, recomputed on `selectionChanged`, `annotationEditCompleted`, `annotationChanged`, `annotationsBulkChanged`, `modelReset` and in `applyAnnotationAvailability`; triggered → `viewportWidget->fillHoles(selectedId)`; the list's `fillHolesRequested` → the same, after the read-only check the `deleteRequested` handler makes.

- [ ] **Step 4: Build everything and run all four suites**

Run: `cmake --build build/build --config Release && ctest --test-dir build/build -C Release --output-on-failure`
Expected: 100% tests passed out of 4.

- [ ] **Step 5: Commit**

```bash
git add src/ui tests/ui/AnnotationRegionInteractionTest.cpp
git commit -m "feat(ui): regions are brush targets, the list follows a type flip, Edit > Fill Holes"
```

---

### Task 4: GeoJSON import reads holes

**Files:**
- Modify: `src/core/src/AnnotationGeoJson.cpp:250-270` (`GeometrySkip` loses `Holes`), `:395-410` (`readPolygonRings`), `:455-470` (Polygon/MultiPolygon parts), `:495-515` (`readExportedShape`)
- Modify: `src/core/include/slideio/viewer/core/AnnotationImport.h:61` (delete `withHoles`)
- Modify: `src/ui/src/AnnotationImportSummary.cpp:79-80` (delete the holes line)
- Test: `tests/core/AnnotationGeoJsonImportTest.cpp:79`, `:313-327`, `tests/ui/AnnotationImportSummaryTest.cpp:91`

**Interfaces:**
- Consumes: `normalizedRegion`, `ringsNested` (Task 1).
- Produces: `GeometrySkip readPolygonRings(const InJson& coordinates, Ring& exterior, std::vector<Ring>& holes)` returning `None` or `Invalid` (a hole below three positions, a non-finite position, or `!ringsNested(exterior, holes)` → `Invalid`). `AnnotationImportResult` without `withHoles`; the accounting identity `featuresRead == featuresImported + Σ skips` still holds.

- [ ] **Step 1: Write the failing tests**

`tests/core/AnnotationGeoJsonImportTest.cpp`: rewrite "holes, collections and null geometry are skipped under their reasons" as:
```cpp
TEST_CASE("a polygon with holes imports as a region") the 10x10 with the triangle hole -> one RegionGeometry, holes.size()==1, hole has 3 vertices; featuresImported 1
TEST_CASE("multi-polygon parts with holes become one region or polygon each") the MultiPolygon above -> two annotations: a PolygonGeometry and a RegionGeometry; two idSeeds
TEST_CASE("collections and null geometry are skipped as unsupported") unsupportedGeometry == 2
TEST_CASE("a hole outside its exterior is invalid geometry") hole at (20,20): invalidGeometry 1, nothing imported
TEST_CASE("a hole whose first vertex lies on the exterior is nested") the diamond hole starting at [0,5]: one region
TEST_CASE("a region tagged feature with one ring imports as a polygon") slideio.type "region", one ring -> PolygonGeometry
TEST_CASE("a polygon tagged feature with holes imports as a region") slideio.type "polygon", two rings -> RegionGeometry
TEST_CASE("a rectangle tagged feature with holes imports as a region") slideio.type "rectangle", a box ring plus a hole -> RegionGeometry
```
Extend "every type round-trips through export and import" with a `RegionGeometry` and "a QuPath file maps by geometry" with a QuPath-shaped annotation feature carrying two interior rings (same field names QuPath writes: `objectType`, `classification`). Fix the identity helper at `:79` (drop `withHoles`). `tests/ui/AnnotationImportSummaryTest.cpp:91`: remove the `withHoles` line and its expected text from "every skip reason has its line".

- [ ] **Step 2: Build core-tests to verify the failures**

Run: `cmake --build build/build --config Release --target slideio-viewer-core-tests`
Expected: compile error on `withHoles`; after removing it from the tests, the new cases fail.

- [ ] **Step 3: Implement**

`readPolygonRings` reads `coordinates[0]` into `exterior` and every later ring into `holes` through `readRing`; `Invalid` when any ring fails or `!ringsNested`. The Polygon/MultiPolygon branch builds `normalizedRegion(std::move(exterior), std::move(holes))` per part. `readExportedShape`: `"polygon"` and `"region"` with `type == "Polygon"` → `normalizedRegion` of all rings; `"rectangle"` / `"ellipse"` with more than one ring → `std::nullopt` (the generic reader takes it). Delete `GeometrySkip::Holes`, `withHoles` and the summary line; the compiler names anything else.

- [ ] **Step 4: Build everything and run all four suites**

Run: `cmake --build build/build --config Release && ctest --test-dir build/build -C Release --output-on-failure`
Expected: 100% tests passed out of 4.

- [ ] **Step 5: Commit**

```bash
git add src/core/src/AnnotationGeoJson.cpp src/core/include/slideio/viewer/core/AnnotationImport.h src/ui/src/AnnotationImportSummary.cpp tests/core/AnnotationGeoJsonImportTest.cpp tests/ui/AnnotationImportSummaryTest.cpp
git commit -m "feat(core): GeoJSON import reads polygon holes as regions"
```

---

### Task 5: Manual checks and documentation

**Files:**
- Modify: `docs/superpowers/specs/2026-12-28-annotation-polygon-holes-design.md` (§13 results)
- Modify: `docs/superpowers/specs/2026-12-28-annotation-brush-wand-design.md` (§2 non-goal, §5.1 table, §5.4 messages, §15: a note that holes landed and where)
- Modify: `CLAUDE.md` (Key Design Decisions: a regions paragraph; the brush/wand paragraph's hole sentences; the dispatch-site paragraph), `documents/implementation-stages.md`, `docs/superpowers/specs/2026-10-19-deferred-findings.md` (from entry 246)

- [ ] **Step 1: Install and verify the binary**

Run: `cmake --install build/build --config Release` with no viewer running; compare timestamps of `build/install/release/bin/slideio-viewer.exe` and `build/build/Release/slideio-viewer.exe`.

- [ ] **Step 2: Run group AT**

AT1–AT13 from spec §13 against the installed build; record each result as observed under §13 "Results", with the file excerpt for AT3 and the QuPath console output for AT8. AT12 needs a pre-region build: the installed binary from before Task 1 (keep a copy before Step 1, or build `main`).

- [ ] **Step 3: Documentation**

CLAUDE.md: the brush/wand paragraph's "one ring or nothing", "WouldMakeHole" and "polygon-with-holes is the natural follow-up" sentences rewritten; a new bullet "**A region is a polygon with holes, and a region without holes is a polygon**" covering the invariant, the touch-is-legal rule, un-pinching, Fill Holes and group AT's tally; the ellipse paragraph's dispatch-site count gains the region. Deferred findings: every minor the task reviews raised, with verdicts. The brush/wand spec's hole statements marked superseded with a pointer here.

- [ ] **Step 4: Commit**

```bash
git add CLAUDE.md documents/implementation-stages.md docs/superpowers/specs
git commit -m "docs: polygons with holes -- group AT results, CLAUDE.md, deferred findings"
```
