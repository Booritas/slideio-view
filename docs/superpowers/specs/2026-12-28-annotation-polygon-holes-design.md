# Polygons with Holes — Design

A closed polygon that may have holes: a region annotation whose interior has
one or more enclosed parts that are NOT in it. Requested 2026-12-28, after the
first use of the Brush: "When I use brush to create a closed circle, I cannot
close it because end of the arc does not merge with the beginning of the
arc." The brush and wand design (`2026-12-28-annotation-brush-wand-design.md`
§2) named this as the follow-up; this document is it.

## 1. Why

The brush refuses any stamp whose result would have a hole, because the only
region shape the viewer has is one ring. Closing a brushed loop makes a hole,
so the loop cannot close; erasing a lumen out of a tissue region makes a hole,
so it cannot be erased; and a wand drag over textured tissue joins two ragged
regions into a ring with a pocket in it, which is a hole, so most of its
samples are refused (AS9). Three of the four things a QuPath user does with
the brush hit the same wall, and the message they get, "holes are not
supported yet", describes the viewer rather than their mistake.

QuPath stores a region as a JTS geometry, which carries holes, and its brush
simply unions the stamp with it. A closed loop gives an annulus; a pathologist
who wanted a disc presses F to fill the holes. Both are ordinary gestures in
that tool.

Holes also arrive from outside. QuPath's own GeoJSON export writes a polygon's
holes as interior rings, and a tissue detection or an annotation refined with
QuPath's brush very often has them. Our import today counts every such
feature under "polygons with holes — skipped" and imports nothing for it.

## 2. Goals, non-goals, anti-goals

**Goals**

- A region annotation with holes exists as its own geometry type, stored,
  painted, hit-tested, measured, exported and imported.
- The brush and the wand produce and edit it: a stamp whose result is one
  outer ring with holes is accepted, never refused. Erasing through the middle
  of a shape makes a hole. A stroke that fills a hole in removes it.
- **A region with no holes is a plain polygon.** The new type exists in the
  model and on disk only while there is at least one hole, so a file written
  by this build is readable by an older one unless it actually holds a hole.
- The GeoJSON import reads holes into regions; the export writes them as
  interior rings; QuPath reads both.
- An Edit action, **Fill Holes**, turns the selected region into the plain
  polygon of its outer ring — QuPath's F.
- Area is outer minus holes; perimeter includes the hole boundaries, as QuPath
  and JTS report it.

**Non-goals**

- Multi-part regions (two outer rings in one annotation). "A shape is one
  piece" stands; the `WouldSplit` refusal stays. An island inside a hole is a
  second piece and is refused the same way.
- Vertex editing of a region. Double-clicking a region does nothing in this
  round; the brush is its editor. Ring-addressed vertex editing is a later
  round (§13).
- Tracing holes in a wand sample. `core::wandRegion` keeps returning the outer
  boundary of the filled pixels, so one wand click still selects a lumen
  along with the tissue around it. Holes reach a wand stroke through the
  union of successive samples, which is where AS9's refusals were.
- A hole count column in the measurements CSV, or any other header change.

**Anti-goals**

- A hole dropped in silence anywhere: on a rewrite by an older build, in the
  export, in the painter, in a measurement. Every path either carries the
  holes or fails by name.
- A region whose painted interior, hit-tested interior and measured area
  disagree. All three read the same rings with the same even-odd rule.

## 3. Approaches considered

**A. A `holes` field on `PolygonGeometry`.** Smallest change: one struct, no
new variant alternative, `typeOf` unchanged. Rejected: an older build reads a
polygon, ignores the unknown `holes` key, and its next autosave writes the
polygon back without it. Every hole in the scene is filled in silence, which
is the counting-category trap the project has avoided twice (CLAUDE.md, the
`schemaVersion` and layers decisions). The one mechanism this file format has
for a shape an older build cannot carry is a type name it does not know.

**B. A new geometry alternative, written under a new type name.** The
`schemaVersion` rule applied as designed: an older build meeting `"region"`
refuses the file by name and leaves every byte intact; the user is told which
shape it was. Costs the fourteen dispatch sites plus the two hand-kept reader
chains, as every shape since the ellipse has, and the `Outline` change in §4.
**Chosen.**

**C. B, plus a `schemaVersion` bump per file as the layers did.** Rejected as
redundant: the version bump exists for data an older build would silently
ACCEPT (a layer assignment is just a string). A new type is already refused;
a version bump would refuse the same file for a second reason.

**Within B, how a region without holes is stored.** Always as a region once
the brush has touched it (simple, but the file is then unreadable by an older
build for no benefit, and the list shows "Region" for an ordinary outline);
or as a plain polygon whenever it has no holes (chosen). The cost is that the
type of an annotation flips during a stroke, which §8 handles in the list.

**How consumers learn about holes.** Keep `core::outline()` as one ring and
add a second accessor for rings (any consumer not updated silently treats a
region as filled: the panel overstates the area, a click in a hole selects
the shape); or make `Outline` carry rings, so every one of its 32 uses fails
to compile until it is looked at (chosen, §4).

## 4. The shape — `core::RegionGeometry`

```cpp
/// A closed polygon with holes (FR-ANN-03 as QuPath's brush produces it).
/// `outer` is the boundary; each hole is a ring strictly inside it, nested
/// in no other hole. Winding is not significant: every reader is even-odd.
/// INVARIANT: `holes` is never empty in the model or on disk. A region whose
/// last hole is removed becomes a PolygonGeometry (core::normalizedRegion);
/// the serializer refuses to write one without holes, as it refuses a
/// polygon below kMinPolygonVertices.
struct RegionGeometry
{
    std::vector<PointF> outer;
    std::vector<std::vector<PointF>> holes;
};
```

Appended as the LAST alternative of `AnnotationGeometry` (the variant
default-constructs to its first). `AnnotationType::Region` is appended to the
enum. The shape name is **"Region"** (`AnnotationShapeName`), the file type
name **`"region"`**, GeoJSON `slideio.type` **`"region"`**.

Each ring, outer and hole alike, needs at least `kMinPolygonVertices`; a hole
needs no separate minimum, since a hole is a closed ring.

**`Outline` carries rings.**

```cpp
struct Outline
{
    /// rings[0] is the path or the outer ring; rings[1..] are holes. Never
    /// empty for a shape with any vertex. An open shape has exactly one.
    std::vector<std::vector<PointF>> rings;
    bool closed = true;
};
```

Every existing producer puts its single point list in `rings[0]`; every
existing consumer that reads `points` must decide whether it means the outer
ring or all of them. The compiler names each of the 32 sites. The ones that
mean "all rings" are: the painter's `screenPath`, `measureOutline`,
`isSelfIntersecting`, the GeoJSON writer and `regionStrokeTarget`'s
self-crossing check. The ones that mean the outer ring are: `exportPoints`'s
minimum test (per ring), the decoration painter's anchor points, the pending
trace preview (one ring by construction). `outline()` keeps dropping
consecutive duplicate vertices, per ring.

**The six free functions**, as overloads on `RegionGeometry`:

- `boundingBox`: the outer ring's.
- `hitTest`: inside by even-odd over ALL rings (`pointInPolygon(outer) XOR
  pointInPolygon(hole_i)` for each hole), or within tolerance of any ring's
  edge. The same rule `core::resultContains` uses for processing results, so
  a click in a hole misses and a click on a hole's edge hits.
- `typeOf`: `Region`.
- `outline`: all rings, `closed = true`.
- `translated`: every ring moved.
- `hasWellDefinedArea`: `false`. The rings are the user's or the arithmetic's,
  and nothing promises they do not cross.

The other dispatch sites: `shapeToJson` / `readGeometry` / `isRepresentableShape`
/ `geometryTypeName` (§6), `ShapeNameVisitor` and `shapeTypeName` ("Region"),
`replaceBox` (`std::nullopt`), `decorationFor` (none), the GeoJSON
`GeometryVisitor` and `readExportedShape` (§9). As before, do not trust this
count; let the compiler enumerate them.

**Two helpers, both in `AnnotationGeometry.h`:**

```cpp
/// The geometry a ring set should be stored as: a PolygonGeometry when
/// `holes` is empty, else a RegionGeometry. The ONLY way the brush, the
/// wand, the import and Fill Holes build a closed area, so the invariant
/// above is kept by construction.
[[nodiscard]] AnnotationGeometry normalizedRegion(std::vector<PointF> outer,
                                                  std::vector<std::vector<PointF>> holes);

/// The ring set of a closed polygon or a region; nullopt for every other
/// shape and for an open polyline. What the brush edits.
struct RingSet { std::vector<PointF> outer; std::vector<std::vector<PointF>> holes; };
[[nodiscard]] std::optional<RingSet> ringSetOf(const AnnotationGeometry& geometry);
```

## 5. Measurement

`measureOutline` takes the ring-carrying `Outline`:

- `outlineLength`: the sum of every ring's length. A hole's boundary is
  perimeter; QuPath, JTS and ImageJ all report it so, and the number a
  pathologist compares against comes from QuPath.
- `area`: `|shoelace(rings[0])| − Σ |shoelace(rings[i])|`, each ring scaled
  by the pixel size first, as today.
- `closed` and the single-ring short cuts (one point, zero length) read
  `rings[0]`.

**When is a region's area withheld?** `isSelfIntersecting(Outline)` keeps
its rule WITHIN a ring (every non-adjacent segment pair, so a ring that
passes through one vertex twice is still self-intersecting, as a polygon is
today). ACROSS rings it counts only a proper crossing or a collinear overlap:
two segments of different rings that share exactly an endpoint are a
**touch, and a touch is legal**. A hole touching the outer ring at a vertex,
or two holes touching, is a valid region in JTS and therefore in every QuPath
file, and it is what a wand union of two pixel-staircase contours produces
whenever two pockets meet at a corner; a rule that withheld the area there
would withhold it from the headline workflow. The segment-pair test is the
same O(n²) walk with one more exclusion, so the cost does not change.

`measure()` additionally withholds the area when the rings are not nested — a
hole with a vertex strictly outside the outer ring, or strictly inside
another hole (§9 says how "strictly" is decided) — under the same
`selfIntersecting` flag, because a hole outside the outer would otherwise be
subtracted from an area it is not part of. The panel's wording for that flag
becomes "rings cross or are not nested" for a region and stays
"self-intersecting" for a polygon.

`measureKnown` is unchanged in shape; the CSV's second `measure()` reuses the
first's answer as before. The CSV's `measured` rule already includes every
type it does not name, so a region row carries area and perimeter with no
header change. `categoryTally` skips only Text, Ruler and Angle, so a region
is a finding and is counted.

## 6. The file

```json
{"type": "region",
 "outer":  [{"x": ..., "y": ...}, ...],
 "holes":  [[{"x": ..., "y": ...}, ...], ...]}
```

Points in the same `{x, y}` form every other shape uses. `readRegion` is the
new branch of the hand-kept `readGeometry` chain; it refuses an `outer` or a
hole below `kMinPolygonVertices`, a non-finite point, and an empty `holes`
array ("a region must have a hole; a region without holes is a polygon"), so a
file this build writes is one it reads back. `isRepresentableShape` applies
the same three rules on write. `geometryTypeName` gets its `if constexpr`
branch; the `static_assert` stays. The annotation-level `"type"` is `"region"`,
derived as every type is.

`schemaVersion` does not move. An older build meeting `"region"` fails with
`unknown geometry type 'region' -- this file may have been written by a newer
version of the viewer` and leaves the file intact — check AT12 observes it,
as P14 and AJ12 did for the polygon and the text.

Nesting is NOT validated by the serializer, as self-intersection is not for a
polygon: it is O(n²) and the file is hand-editable data, not a proof. The
import validates it (§9) and `measure()` withholds the area when it fails (§5).

## 7. The arithmetic — `core::AnnotationRegion`

`regionUnion` and `regionDifference` take and return ring sets:

```cpp
struct RegionEdit
{
    std::optional<RingSet> rings;   // present iff refusal == None
    RegionRefusal refusal = RegionRefusal::None;
};
enum class RegionRefusal { None, WouldSplit, WouldEmpty, NoChange };

[[nodiscard]] RegionEdit regionUnion(const RingSet& base, const PolygonGeometry& stamp);
[[nodiscard]] RegionEdit regionDifference(const RingSet& base, const PolygonGeometry& stamp);
```

`WouldMakeHole` is deleted from the enum; the compiler names its switch and
its tests. `combine` adds the base's outer as subject and its holes as
further subject paths — Clipper's even-odd fill makes them holes — and reads
the result tree:

| tree | result |
|---|---|
| no outer | `WouldEmpty` |
| more than one outer | `WouldSplit` |
| one outer, any hole with a child (an island) | `WouldSplit` — an island is a second piece |
| one outer, any ring pinched | un-pinch first (below), then classify again |
| one outer, holes without children | `{outer, holes}` |
| the same ring set as the base | `NoChange` |

**Un-pinching.** Clipper2 does not promise strictly simple output: a hole
that touches the outer ring at one vertex may come back as ONE outer ring
that passes through that vertex twice, and two lobes joined at a point come
back the same way. Today `isPinched` refuses both as `WouldSplit`; with
holes legal the first must be accepted. `unpinched(ring)` splits a pinched
ring at every repeated vertex into simple loops and sorts them: when exactly
one loop contains every other loop's non-shared vertex (even-odd), that loop
is the outer and the others are holes touching it; otherwise the loops are
side by side and the result is `WouldSplit`. A pinched HOLE splits the same
way: its loops are all holes if each is inside the outer, else an island
inside a hole, which is `WouldSplit`. The test pins both Clipper
representations — the pinched single ring and the separate touching hole —
giving the same accepted ring set.

`NoChange` compares the outer with `sameRing` and the holes as a set, each
by `sameRing`, in any order. A base with an empty `outer` and a union stamp
returns the stamp alone, as today.

The result of a stroke is stored through `core::normalizedRegion`, so a stamp
that fills the last hole returns a `PolygonGeometry` and the annotation's type
flips back to Polygon; a stamp that opens the first hole flips it to Region.
Erasing a channel from a hole to the outside merges the hole with the outside
and the result is one C-shaped outer ring, no hole — that is what the tree
says, nothing special-cases it.

**Simplification** (`simplifiedRing`) is applied per ring with the same
tolerance and the same fallbacks: a ring whose simplification would fall
below `kMinPolygonVertices` or cross itself keeps its input. A hole that
simplification collapses therefore keeps its vertices rather than vanishing;
a hole below one grid unit in extent is what Clipper already drops.

**Touching rings are accepted whole.** After un-pinching, a hole sharing a
vertex with the outer ring or with another hole is stored as it is, measures
normally (§5) and stays editable (§8). The brush design's touching-vertex
limitation applied to one ring passing through a vertex twice, which is
still a split, not a touch.

**Stability (added during Task 2).** A result whose hole touches the outer
ring or another hole -- any hole vertex exactly on another ring's boundary
-- is accepted only when its rings are nested and do not cross, and the graph
whose nodes are the rings AND the touch points, each touch point joined to
every ring through it, has no cycle (two touches between one pair of rings
is a cycle; two holes meeting the outer at one point are not). Otherwise
the stamp is refused as a split. A first version re-read the result through
Clipper and accepted it when it came back unchanged; that still accepted
some point-joined shapes on which one harmless stamp in six was refused,
and the cycle rule, which the Task 2 implementer proposed, is exact. The Task 2
review found that a hole touching the outer at two vertices (a 4 x 4 square
less the cells (2,1), (3,0), (1,0)) was accepted and then refused every
later stamp, because Clipper returns the fed-back shape as one outer path
pinched at both touch points whose loops are side-by-side lobes. Resolved
even-odd, lobes joined only at points are two pieces, and a stored shape
that cannot be edited is worse than a refused stroke. A hole touching at
one vertex, the wand's common output, is stable and stays accepted.

## 8. The gesture

`ui::RegionStroke::working` becomes a `core::RingSet`. The target rule:

- **Candidate**: the selected annotation is a closed `PolygonGeometry` OR a
  `RegionGeometry` (`core::ringSetOf` answers).
- **Aimed**: "inside the selected shape" means inside its OUTER RING, by
  `core::hitTest` over a polygon of the outer alone — not the region's own
  `hitTest`, which says a point inside a hole is outside. Otherwise the
  natural gesture, brushing a hole closed, would start a new shape on top of
  the region. `ViewportWidget` computes this through a new
  `core::hitTestOuter(const AnnotationGeometry&, PointF, double)`; for a
  polygon it is `hitTest`. Shift still aims from anywhere.
- **Self-crossing target**: `isSelfIntersecting(outline(selected))` over all
  rings refuses, with the existing message. By §5's rule a region whose
  rings merely touch is NOT refused; one whose rings cross, or are not
  nested, is, until Fill Holes or a re-import fixes it.

`addRegionStamp` writes `core::normalizedRegion(working)` to the model. The
compare at commit (`sameVertices` on before/after) becomes a ring-set
compare, `core::sameRingSet`. The commit of a NEW shape simplifies per ring
and adds `normalizedRegion(...)`. The stroke's cost grows with every ring, as
before with one.

**The type flips in the list.** `AnnotationListPanel` does not connect
`annotationGeometryChanged` (a move emits one per mouse move). A brush stroke
that opens a hole changes the row's type, which the list would show stale.
The list connects `annotationEditCompleted` — once per gesture, which is
what that signal is for — and refreshes the one row's type and label columns
without a rebuild. The properties panel already erases its cache on it and
re-reads the shape name on selection.

**The wand** is unchanged in core; its stamp is a `PolygonGeometry` ring, and
`addRegionStamp` handles the union.

## 9. GeoJSON

**Export.** `GeometryVisitor` on a region writes a `Polygon` whose
`coordinates` is the outer ring followed by each hole, every ring closed by
repeating its first position (RFC 7946 §3.1.6). Winding is as stored; QuPath
reads either. `exportPoints` applies its minimum-or-stored rule per ring.
`slideio.type` is `"region"`.

**Import.** `readPolygonRings(coordinates, exterior, holes)` reads every ring;
`GeometrySkip::Holes` and `AnnotationImportResult::withHoles` are deleted
(the compiler names the summary line and the test). A polygon with holes
becomes `normalizedRegion(exterior, holes)`. The import validates nesting
before accepting, by the same `core::ringsNested(outer, holes)` that
`measure()` uses. A hole is nested when (1) every vertex of it is inside the
outer ring or exactly on its boundary (`closestPointOnSegment` distance 0),
with at least one strictly inside — a vertex on the boundary is a touch and
says nothing about which side the hole is on, so a first-vertex test is not
enough: a hole that leaves the outer through two boundary vertices, such as
(8,5)(10,4)(12,5)(10,6) in the 0..10 square, would pass it and be subtracted
whole (found during Task 1); (2) every hole edge whose both endpoints lie on
the boundary has its midpoint inside or on it, which catches a ring leaving
through a concave notch; (3) no hole vertex is strictly inside another hole,
and (4) no OUTER vertex is strictly inside a hole — an outer vertex inside a
hole proves the hole covers something outside the region, which is how a
hole edge that leaves and re-enters exactly through two outer vertices is
caught (found by the Task 1 review: outer (0,0)(10,0)(10,10)(6,10)(7,5)(5,3)
(3,5)(4,10)(0,10) with hole (1,1)(9,1)(9,5)(1,5) read 49 for 53). An edge
that leaves through outer vertices while no outer vertex falls strictly
inside the hole is the gap that remains. Rings that cross are
`isSelfIntersecting`'s business. Each hole must pass,
else `invalidGeometry` — the one place a malformed
ring set is refused rather than measured as absent, because an import is the
only path that can carry one in from outside. A `MultiPolygon` yields one
region or polygon per part with the existing per-part id seeds.
`readExportedShape` accepts `"region"` and `"polygon"` with any ring count
and returns `normalizedRegion` — the geometry wins, so a `"polygon"` with
holes imports as a region and a `"region"` written with none as a polygon.
A `"rectangle"` or `"ellipse"` with holes is not that shape; it returns
`nullopt` and the generic reader makes a region of it, as it would of any
foreign polygon.

The summary loses "N polygons with holes — skipped". The QuPath fixture gains
a tissue annotation with two holes written by QuPath itself (AT7).

## 10. Fill Holes

`Edit > Fill Holes` (`Ctrl+Shift+H`, free), enabled when the selected
annotation is a region on an editable, unlocked layer, through the same
`lockRefusal` / `annotationsEditable()` gates as Delete. It sets the geometry
to `PolygonGeometry{region.outer, true}` and records one
`pushGeometryCommand` step named "Fill Holes", which emits
`annotationEditCompleted` so the panel re-measures. Undo restores the holes.
Beside Move to Layer on the list's row menu too. Disabled for every other
shape rather than hidden, so the user learns it exists.

## 11. Painting

`screenPath(const core::Outline&)` adds one sub-path per ring and closes each
when the outline is closed; `OddEvenFill` is already set, and is what makes a
hole paint as a hole — the same construction as the results overlay's
`objectPath`. The selection outline strokes every ring. The brush's working
preview is painted from `outline(normalizedRegion(working))`. Nothing else in
the painter knows about regions: decoration and labels never apply to one.

## 12. Tests

Core (`AnnotationGeometryTest`, `AnnotationMeasurementTest`,
`AnnotationSerializationTest`, `AnnotationGeoJsonTest`,
`AnnotationGeoJsonImportTest`, `AnnotationRegionTest`):

- `hitTest`: a point in a hole misses, on a hole's edge hits, in the ring
  hits; `boundingBox` is the outer's; `translated` moves every ring;
  `hasWellDefinedArea` false; `outline` has holes+1 rings.
- `normalizedRegion` with no holes is a polygon, with one is a region;
  `ringSetOf` on a polyline, an ellipse and a point is nullopt.
- Area of a 10×10 square with a 2×2 hole is 96, perimeter 48; two holes
  subtract both; a hole crossing the outer withholds the area with
  `selfIntersecting`; a hole outside the outer withholds it; a hole TOUCHING
  the outer at one vertex measures normally (area 96, nothing withheld), and
  so do two holes touching each other; `ringsNested` on a hole whose first
  vertex lies on the outer boundary decides from its next vertex; scaling on
  non-square pixels scales the hole too.
- Serializer round trip; refusals for a 2-vertex hole, an empty `holes`,
  a non-finite point; the unknown-type message names `region`; a region's
  annotation-level type reads `"region"`.
- GeoJSON: export writes exterior then holes, each closed; import of a
  QuPath polygon with two holes gives one region with two holes and
  `withHoles` no longer exists; nested-badly holes count as
  `invalidGeometry`; MultiPolygon with holed parts gives one region per
  part; a `"polygon"` tagged feature with holes imports as a region; a
  `"rectangle"` tagged feature with holes imports as a region through the
  generic path.
- Region arithmetic: a C ring plus the closing capsule returns one outer and
  one hole (the former `WouldMakeHole` case, inverted); a capsule through the
  middle of a disc (difference) returns a hole; erasing from a hole to the
  outside returns a C with no hole; a stamp inside a hole that does not reach
  its edge is `WouldSplit` (an island); filling a hole exactly returns no
  hole; `NoChange` with holes in another order; per-ring simplification keeps
  a hole that would collapse; a pinched outer ring whose inner loop lies
  inside the outer loop un-pinches to outer plus touching hole, while two
  lobes joined at a point stay `WouldSplit`; two pixel-staircase squares
  unioned so their pockets meet at a corner give an accepted region.

UI (`AnnotationShapeNameTest`, `AnnotationRegionInteractionTest`,
`AnnotationMeasurementExportTest`, `AnnotationImportSummaryTest`,
`AnnotationListPolicyTest`): "Region" for both the visitor and the enum; a
press inside a hole of the selected region is `EditSelected` with
`hitTestOuter` true; the CSV writes a region row with area and perimeter;
the summary has no holes line; a region counts in the tally.

App: Fill Holes as an `AnnotationEditCommand` undo restores the holes.

## 13. Manual checks — group AT

Against the installed build:

- AT1 Brush a loop; it closes into an annulus; the panel shows "Region",
  area of the band only, perimeter of both edges; the list row reads Region.
- AT2 Brush across the hole until it is gone; the row reads Polygon again;
  Ctrl+Z brings the hole back and the row reads Region.
- AT3 Alt+drag through the middle of a polygon; a hole; the file holds
  `"type": "region"` with one hole after autosave.
- AT4 Alt+drag from inside a hole out through the edge; a C-shaped polygon,
  no hole.
- AT5 Brush a stamp wholly inside a hole, not touching its edge: refused
  with the two-pieces message; nothing changes.
- AT6 Wand drag over textured tissue (AS9's slide and tolerance): samples
  are joined, holes appear where the pockets were; far fewer refusals than
  AS9 recorded.
- AT7 Import a QuPath GeoJSON with a holed tissue annotation: one region,
  holes visible as unfilled; the summary names no skipped holes.
- AT8 Export it; QuPath reads the file back with its holes (console script).
- AT9 Click inside a hole: nothing selected; click on the hole's edge: the
  region selects; selection outline strokes the hole.
- AT10 Edit > Fill Holes on a region: a polygon of the outer ring, one undo
  step; disabled for a plain polygon; refused on a locked layer.
- AT11 Double-click a region: no vertex handles appear.
- AT12 Open the file of AT3 in a pre-region build: refused naming `region`,
  every byte unchanged.
- AT13 Measurements CSV and counts CSV with a region in a category: counted
  once, area and perimeter present.

### Results, 2026-12-28

Run against the installed build of b41d4a5 on `JP2K-33003-1.svs` at the fit
zoom of 7.5%, driven with synthetic input. **12 of 13 pass, and AT6 passes in
part, with one defect found**, since fixed and AT6 re-run (end of this section). Areas in px² are read from the annotation file.
Alt was tested with the real key held and the button messages posted to the
window, because AltSnap takes Alt+drag on this desktop, as in group AS.

| Check | Result | Observed |
|---|---|---|
| AT1 | pass | One closing stroke gave "Region 1", type Region: outer 12 427 961 px² (39 vertices), one hole of 6 668 838 px² (37), 5 759 123 px² net. The panel showed 359000 µm² and 5.42 mm; the outer ring alone is 3.13 mm. Undo read "Undo Draw Region". |
| AT2 | pass | Brushing the hole shut gave a polygon; Ctrl+Z brought back the same region, Ctrl+Y the polygon. The row changed at the release, not while the button was held, in three cases: unlabelled ("Region 1" to "Polygon 1", number kept), labelled, and labelled under an active filter. Escape restored region and row, and an Escape during an Alt stroke that had just opened a hole restored the polygon. |
| AT3 | pass | Alt+drag through the filled disc: one hole of 1 006 808 px², 52 vertices, panel 713000 µm². The file is excerpted below. |
| AT4 | pass | One C-shaped polygon, 91 vertices, no hole. Fill Holes became disabled. |
| AT5 | pass | A single stamp and a short stroke inside the hole were both refused, and the file was not rewritten. The message was "That does not touch the selected shape; a shape is one piece.", the adding form of the two-pieces refusal. |
| AT6 | in part | See below. |
| AT7 | pass | The summary said "1 annotation will be added." and named no skipped holes. One region, "holed tissue", class Tissue, 16 000 000 less 1 000 000 and 500 000 px²; both holes drawn unfilled. |
| AT8 | pass | QuPath 0.7.0 read both regions with their holes; output below. |
| AT9 | pass | A click in the hole selected nothing. A click 3 px inside the hole's edge selected the region, and both rings carried the selection outline. |
| AT10 | pass | One "Undo Fill Holes" step. Type, area and perimeter in the panel followed the fill, the undo and the redo (359000 and 776000 µm²). `Ctrl+Shift+H` worked with focus in the viewport, on a list row and in the filter box. The Edit action was disabled for a polygon, with nothing selected, on a locked layer, on a read-only slide and with the slide closed. The row menu's Fill Holes stays enabled on a region and answers "Layer Diagnostic is locked" or "These annotations are open read-only and cannot be changed."; nothing changed. |
| AT11 | pass | No handles. The same double-click on the filled polygon showed them. |
| AT12 | pass | The build of 21716e5 refused the AT3 file: "unknown geometry type 'region' -- this file may have been written by a newer version of the viewer". The SHA-256 was the same before the open, with the dialog up, and after a brush attempt and a close. |
| AT13 | pass | Counts: Tumor 1, Tissue 1. Measurements: both rows typed `region`, with area and perimeter (14 500 000 px² and 23 236.07 px for the AT7 region), `area_note` empty, header unchanged. |

Also seen under AT9: with a marker and a text inside the hole and the region
selected, brush strokes begun on either one edited the region, and Alt dabs on
either changed nothing and added no undo step.

**AT6, wand over textured tissue.** AS9 does not name its spot, so eight spots
were dragged 120 px at tolerance 21, first on this build and then on the
pre-region one. Each drag has 15 samples after the first.

| Spot | Samples that grew the region, before | now | Holes now |
|---|---|---|---|
| wall, left | 0 | 0 | 0 |
| wall, bottom | 3 | 9 | 7 |
| wall, top | 3 | 8 | 4 |
| wall, right | 0 | 0 | 0 |
| fat, left | 2 | 4 | 4 |
| fat, below | 7 | 11 | 4 |
| node, top left | 0 | 1 | 1 |
| stroma, right | 2 | 2 | 0 |

Growth was read from the screen. The old build gave the hole message at five
spots, this one at none. For exact refusals, the 16 samples of three spots were
clicked one by one and put through `core::regionUnion`, with and without holes
allowed. A clicked shape is simplified once more than a drag's sample, so the
counts are close to the drag's rather than identical:

| Spot | Refused, holes not allowed | Refused, this build |
|---|---|---|
| wall, bottom | 6 of 15 | 0 of 15 |
| fat, left | 3 of 15 | 1 of 15 |
| wall, right | 13 of 15 | 13 of 15 |

**Defect: the right wall still adds nothing, with a false "two pieces"
message.** The first refused sample would have given one piece with 36 holes;
JTS joins the same two polygons into one polygon. Clipper returned one of the
holes as a ring that touches itself in the MIDDLE of one of its own edges, at
(13242.131, 7464.500). Un-pinching cuts only at repeated vertices, so the ring
stays whole, `isSelfIntersecting` reports it, and the stamp is refused as
`WouldSplit`. The region then never reaches the later samples, most of which
are refused because they lie apart from it. Pixel contours are axis-aligned,
so such touches are ordinary there and not a rounding rarity. Deferred finding
246.

**Fixed after the final review, in both forms.** The review found that the same
ring was accepted when no other ring touched, and stored with its area withheld.
Every vertex of a ring that lies exactly on another of its own edges is now
inserted into that edge before un-pinching, so the ring is cut there like at a
repeated vertex.

**AT6 re-run on the fixed build, 2026-12-28: pass.** Build of 8ec4d91, same
slide, spots, tolerance 21, fit zoom and 120 px drags, run twice with identical
counts. Samples that grew the region, of 15 per spot:

| Spot | b41d4a5 | 8ec4d91 | Holes now |
|---|---|---|---|
| wall, left | 0 | 0 | 0 |
| wall, bottom | 9 | 9 | 7 |
| wall, top | 8 | 8 | 4 |
| wall, right | 0 | 10 | 61 |
| fat, left | 4 | 4 | 4 |
| fat, below | 11 | 11 | 4 |
| node, top left | 1 | 2 | 8 |
| stroma, right | 2 | 2 | 0 |
| **total of 120** | **35** | **46** | |

The right wall is now one region of 8 352 992 px² net, computed from the
annotation file; the panel was not read. The clicks recorded for the table of exact refusals above, put through the fixed
`core::regionUnion`, give 1 refusal of 15 there instead of 13; the other two
spots are unchanged at 1 and 0. Both remaining refusals are real: the sample is
a separate piece, and still is when both shapes are grown by 0.01 px. The left
wall adds nothing on any build: its first sample is a speck of 1 682 px².

The file AT3 left after autosave, `schemaVersion` 1:

```json
"type": "region",
"geometry": {
  "type": "region",
  "outer": [
    {"x": 8304.375042, "y": 5270.261201},
    {"x": 8621.685186, "y": 5360.115794},
    ... 39 points
  ],
  "holes": [ [ ... 52 points ] ]
}
```

The console output of AT8, from QuPath's `PathIO.readObjects`:

```
objects=2
AREA type=Polygon holes=2 area=1.45E7 class=Tissue
AREA type=Polygon holes=1 area=3366671.6205871105 class=Tumor
```

The viewer's own area for the second is 3 366 672.94 px².

## 14. Everywhere else

- `CLAUDE.md`: architecture table (no new file), a Key Design Decision
  paragraph, the brush and wand paragraph's hole sentences rewritten, the
  dispatch-site paragraph gains "Adding the region (2026-12-28) fired the
  same sixteen, plus the `Outline` change".
- `documents/implementation-stages.md`: one line.
- The brush and wand spec: §2 non-goal, §5.1 table, §5.4 messages and §15
  marked superseded here.
- Deferred findings: new entries from 246.

## 15. Left to the builder

- Whether `RingSet` and `RegionGeometry` are one struct (they have the same
  two members) or two. One is simpler; two keeps the model type's invariant
  separate from a working value that may legitimately have no holes. Either
  is fine if `normalizedRegion` is the only constructor the model sees.
- The per-row refresh in the list panel: update the type and label items in
  place or re-run `annotationRows` for that id. The cost that matters is not
  rebuilding the tree.
- Exact wording of the properties panel's nesting message.

## 16. Author's calls, taken without asking

1. **A new type, not a field, and no `schemaVersion` move** (§3 A/B/C).
   Cost if wrong: a file with a hole refuses to open in a pre-region build
   — by design; nothing else.
2. **Hole-free regions are stored as polygons; the type flips.** Cost: a row
   changes its type mid-stroke, handled by one signal connection; an older
   build keeps reading every hole-free file.
3. **`Outline` carries rings**, breaking 32 call sites deliberately. Cost: a
   larger diff than an accessor would be; the gain is that no consumer can
   ignore holes by accident.
4. **Perimeter includes hole boundaries**, as QuPath and JTS report it. Cost:
   a user expecting the outer length alone reads a larger number; the
   convention is the one pathologists compare against.
5. **Non-nested rings withhold the area** under the existing flag, and the
   import refuses them. Cost: a hand-edited file with a stray hole shows no
   area rather than a wrong one.
6. **An island inside a hole is `WouldSplit`.** Cost: a nucleus inside a
   lumen inside tissue cannot be ONE brushed annotation. GeoJSON has no such
   shape either: JTS writes it as a MultiPolygon, which the import already
   turns into one annotation per part, so nothing imported is lost.
7. **Vertex editing excludes regions** this round. Cost: a hole's shape is
   brush-only until ring-addressed editing lands.
8. **The wand does not trace holes.** Cost: one click still fills a lumen;
   a second Alt click erases it, which is one gesture more than QuPath.
9. **Fill Holes on `Ctrl+Shift+H`**, Edit menu and row menu. Cost: one more
   action to learn; F is the Freehand tool here.
10. **No CSV header change.** Cost: the hole count is not exported; the area
    already reflects it.
11. **Rings that touch at a vertex are legal; only a crossing or an overlap
    is a defect** (§5, §7, §8; raised by the builder check). Cost if wrong:
    the across-ring exclusion lets a region whose hole touches the outer at
    a vertex measure and edit; if some such shape turns out to paint oddly
    under even-odd, that shape is the one to look at. The alternative made
    the wand's commonest output unmeasurable and uneditable.
12. **Un-pinching Clipper's output** rather than refusing every pinched
    ring. Cost: one more algorithm in `AnnotationRegion.cpp`, with tests
    that must pin both representations Clipper may emit; a wrong loop
    classification turns an accepted hole into a refused split, which is
    noisy and harmless.
13. **Nesting requires every hole vertex inside or on the outer, boundary
    edges checked at their midpoint, no vertex inside another hole, no outer
    vertex inside a hole** (§9;
    revised during Task 1 from a first-vertex rule the implementer showed
    wrong). Cost: a degenerate hole lying entirely on the boundary is refused
    by the import and withheld by `measure()`; a hole leaving through a
    concave notch between boundary vertices along an edge whose midpoint is
    still inside is the rare case that remains, and it measures slightly
    wrong rather than being withheld.

**Rulings made during implementation**, already worked into the sections
named:

- **Nesting is four rules, not a first-vertex test** (§9): every hole vertex
  inside or on the outer ring and one strictly inside; edges between boundary
  points checked at their midpoint, also between holes; no hole vertex inside
  another hole; no outer vertex inside a hole.
- **Across rings only a proper crossing or a collinear overlap counts** (§5).
  A vertex in the middle of another ring's edge is a touch.
- **Touching rings must not close a cycle** (§7, Stability). The rings and the
  touch points are the nodes of the graph. This replaced a second reading of
  the result through Clipper.
- **Simplification that makes rings cross or leaves them un-nested falls back
  to the unsimplified rings** (§7).
- **The import counts a hole's positions without removing duplicates** (§9),
  as it does for an exterior ring.
