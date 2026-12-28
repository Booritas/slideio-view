# Brush and Wand Annotation Tools — Design

Two region-painting tools modelled on QuPath's Brush and Wand. Neither is in
the SRS or the UI design (a search of both for brush, wand, flood fill, magic
and paint finds nothing), so this document is the requirement as well as the
design. Requested 2026-12-28: "add brush and wand annotation method as in
QuPath".

## 1. Why

Today a region is outlined: a click-per-vertex polygon or a freehand trace,
then vertex editing one vertex at a time. That is the right way to draw a
margin and the wrong way to fill in a tumour bed, a tissue fragment or a
necrotic area, where the boundary is a few hundred vertices long and a
pathologist does not want to place any of them.

QuPath answers this with two tools. The **Brush** paints a region by dragging
a circle over it, and erases with Alt; it also refines a region drawn with any
other tool, which is how an outline gets cleaned up. The **Wand** clicks on
tissue and grows a region over neighbouring pixels of similar colour, which
is how a fragment of tissue or a stained area is captured in one gesture.
Both adapt to magnification: zoomed out they mark large areas quickly, zoomed
in they are precise. Pathologists who have used QuPath expect both, and ask
for them by those names.

## 2. Goals, non-goals, anti-goals

**Goals**

- A **Brush** tool (`B`): drag paints a region as the union of a circle
  swept along the cursor path; Alt+drag erases. A stroke that starts inside
  the selected polygon edits that polygon; otherwise it creates one.
- A **Wand** tool (`W`): a click selects the connected pixels of similar
  colour around the click, as displayed on screen; dragging keeps adding;
  Alt subtracts. Same target rule as the brush.
- Both produce an ordinary closed `core::PolygonGeometry`, so saving, undo,
  move, vertex editing, measurement, layers, export and import all apply
  unchanged, and the file format does not move.
- One stroke is one undo step.
- Both tools adapt to magnification: the brush diameter and the wand's
  window are in screen pixels.

**Non-goals**

- **Holes and multi-part regions.** *Superseded for holes the same day by
  `2026-12-28-annotation-polygon-holes-design.md`: a stroke may now make holes.
  Multi-part regions stay refused.* `PolygonGeometry` is one ring, the
  painter and `hitTest` are even-odd over one ring, and the GeoJSON import
  already refuses holes. A stroke whose result would have a hole or more than
  one piece is refused at that stamp, noisily (§5.4). A polygon-with-holes
  geometry is a follow-up with its own file-format consequences (it has to be
  a new geometry type so an older build refuses it by name, per the
  `schemaVersion` rule in CLAUDE.md).
- **Editing rectangles, ellipses and open traces with the brush.** QuPath
  converts the target to an area; here the target must already be a closed
  polygon. A selected rectangle is not a brush target; the stroke creates a
  new polygon beside it.
- **A brush sized in slide microns** (QuPath's "do not scale by
  magnification" option). Screen pixels only in this round.
- **Wand colour modes** (grey, hue). Distance in displayed RGB only.
- Touch and pen pressure.

**Anti-goals**

- A stroke that silently drops part of the region (for example keeping the
  larger piece when a subtract splits the shape). The region a pathologist
  painted is a clinical statement; losing a piece of it without a word is
  worse than refusing.
- A wand result that depends on anything but what is on screen. The user
  judges the selection against the pixels they see, so it must be computed
  from exactly those pixels: colour managed, stain separated, display ranges
  applied, coarse stand-ins and all (§6.2).
- A new dependency in a core public header. nlohmann_json set the rule.

## 3. Approaches considered

**Region arithmetic**

1. **Clipper2, linked PRIVATE to core** (chosen). Exact polygon union and
   difference with any fill rule, robust on integer coordinates, with path
   simplification included. Conancenter has `clipper2/1.5.3`; Boost Software
   License 1.0; header plus two source files. Core links it the way it links
   nlohmann_json: privately, appearing in no public header.
2. **Mask arithmetic in screen space.** Keep a bitmask of the view during the
   stroke, OR and AND-NOT stamps into it, trace once at release. No
   dependency, but editing an existing polygon means rasterising it at the
   current zoom and re-tracing, which resamples every vertex of a polygon the
   user drew by hand and makes the result depend on the zoom at which the
   edit was made.
3. **`QPainterPath::united` / `subtracted` in ui.** No dependency either, but
   the arithmetic would live in ui where no test can reach it, Qt's path
   booleans are approximate and have known failures on touching edges, and
   the brush's region arithmetic belongs beside `VertexEditing` in core.

Clipper2 is chosen for exactness and testability. Its cost is one more Conan
package on three platforms and an entry in the About dialog's component list.

**Wand pixel source**

1. **Read the composed frame back from the GL framebuffer** (chosen). At the
   end of the tile passes in `paintGL`, where `captureSnapshotTexture` already
   copies the frame before results and annotations are drawn, a pending wand
   request is served with one `glReadPixels` of its window. The pixels are the
   displayed colours by construction.
2. **Recompute displayed colours on the CPU** from cached `TileData`. Needs a
   CPU twin of both shaders (display ranges, channel colours, intensities,
   the single-channel brightfield path), and the best level's tiles may not be
   in the cache yet, while the screen shows coarse tiles or built stand-ins.
   The twin would drift from the shaders, and the wand would see a different
   image from the user.

The readback costs one frame of latency per sample and a 1 MB copy, and it
cannot be unit-tested. Everything after the readback — the fill, the contour,
the simplification — is pure core code over a plain RGB buffer and is tested
on synthetic images.

## 4. The shape

Both tools create and edit `PolygonGeometry{vertices, closed = true}` and
nothing else. No new `AnnotationType`, no new JSON field, no `schemaVersion`
change, none of the fourteen exhaustive dispatch sites fire. `typeOf` reports
Polygon, the properties panel shows area and perimeter, the list says
Polygon, GeoJSON writes a Polygon ring.

A Clipper2 result is normally a simple ring, so `core::isSelfIntersecting` is
false and the area is shown; §5.1 records the one exception, a vertex exactly
on an edge. The arithmetic runs with Clipper's **EvenOdd** fill rule, the rule
the painter and `hitTest` use. A selected polygon that crosses itself is **not
a target** (§7.1): resolved even-odd, a bow-tie is two pieces, so every stamp
that did not bridge them would be refused as a split.

## 5. Region arithmetic — `core::AnnotationRegion`

New `AnnotationRegion.{h,cpp}` in core, Clipper2 included only in the `.cpp`.

```cpp
enum class RegionRefusal { None, WouldSplit, WouldMakeHole, WouldEmpty, NoChange };

struct RegionEdit
{
    std::optional<PolygonGeometry> ring;   // present iff refusal == None
    RegionRefusal refusal = RegionRefusal::None;
};

RegionEdit regionUnion(const PolygonGeometry& base, const PolygonGeometry& stamp);
RegionEdit regionDifference(const PolygonGeometry& base, const PolygonGeometry& stamp);

PolygonGeometry capsule(PointF from, PointF to, double radius);          // §5.2
PolygonGeometry simplifiedRing(const PolygonGeometry& ring, double tolerance); // §5.3
```

### 5.1 Union and difference

Both run Clipper2's integer `Clipper64` on the implementation's own grid of
10⁶ steps per level-0 pixel (`kRegionPrecisionDecimals` = 6), EvenOdd fill, and
classify the output. A slide of 10⁶ px maps to 10¹², far inside Clipper64's
range. `PathsD` was not used because it scales by a power of two, which does
not keep decimal vertices; three decimals were not enough because rounding to
0.001 px left small crossings that made `core::measure()` withhold the area.
An edit therefore rounds every vertex of the ring to 10⁻⁶ px.

*The hole row is superseded by `2026-12-28-annotation-polygon-holes-design.md`
§7: holes are accepted, `WouldMakeHole` is gone, and the functions take and
return ring sets.*

| Output | Result |
|---|---|
| one outer ring, no holes | `ring` |
| more than one outer ring | `WouldSplit` |
| an outer ring with a hole | `WouldMakeHole` |
| nothing | `WouldEmpty` |
| identical to `base` (same vertices after rounding) | `NoChange` |

A union can make a hole (a stroke closing a C into an O) and a difference can
make one (erasing inside) or split (erasing across). All are refused, the
base is returned untouched by the caller, and the ui says why (§5.4).
`regionUnion` with an empty base (the first stamp of a new shape) returns the
stamp itself.

`PreserveCollinear` is on, so collinear vertices the user placed survive and
`NoChange` stays meaningful. Nothing is simplified here; the caller decides
when to run `simplifiedRing` (§5.3).

**Known limitation.** A vertex lying exactly on another edge, or within one
grid step of it, can survive in the result. `core::isSelfIntersecting` counts
that as a crossing, so `core::measure()` withholds the area of such a polygon
until it is edited again. It is rare and was accepted.

**Known limit: long strokes and large rings.** Every stamp runs Clipper over the
whole ring, which grows with the stroke, so a stroke's cost grows roughly with
the square of its length. AS18 found a stroke ending at 1024 vertices
acceptable; nothing larger was tried. An edited ring is never simplified (§5.3),
and an imported one can be far larger than that.

### 5.2 The brush stamp

A stroke is a sequence of cursor samples; the stamp between two consecutive
samples is the **capsule** (stadium) of radius `r` around the segment: two
semicircles of `kCapsuleArcVertices` = 16 points each joined by the two
tangent segments, 34 vertices, winding fixed. A single click, or two samples
at one point, yields a 32-gon disc. Capsules rather than discs so that a fast
drag leaves no scalloped edge; the count is fixed for the ellipse's reason
(a stored shape must not depend on the gesture's speed or the zoom beyond
what the radius already encodes).

### 5.3 Simplification

Clipper2's `SimplifyPath`, which removes vertices greedily by their distance
from the line through their neighbours, with a tolerance in slide units. When
the simplified ring would cross or touch itself, `simplifiedRing` returns its
input unchanged. A union of hundreds of capsules carries thousands of near-collinear
vertices along each edge; a wand contour is a staircase of pixel edges.

**A new shape is simplified once, at commit**, with a tolerance of
`kSimplifyScreenPx` = 0.5 screen px converted at the current scale, so the
shape on disk is within half a pixel of what was on screen when it was made.
If simplification would drop below `kMinPolygonVertices` the unsimplified
ring is kept; it cannot happen on a capsule but the guard keeps the
serializer's invariant explicit.

**An edit of an existing polygon is never simplified as a whole.** Running
RDP over a hand-drawn or imported polygon would move vertices the pathologist
placed, by an amount that depends on the zoom the edit happened at — the
objection §3 raises against mask arithmetic, and the anti-goal of §2. An edit
keeps Clipper's own output, collinear vertices included, so the untouched part
of the ring keeps its vertices to within the 10⁻⁶ px grid and the no-op test of
§7.4 stays meaningful. Only the *stamp* is simplified before union, which for
the brush is nothing (a capsule is already minimal) and for the wand is the
pre-union pass below.

A wand stamp is additionally simplified **before** union with
`kWandStampSimplifyPx` = 0.75 screen px, because a raw 256 px window contour
can run to a thousand steps and the union is per mouse move.

### 5.4 Refusals in the ui

A refused stamp is skipped: the working ring keeps its previous value and the
stroke goes on, so erasing along an edge keeps erasing where it does not cut
through. One status-bar message per stroke, at the first refusal, through the
existing `annotationEditBlocked` signal:

- `WouldSplit`: "Erasing there would split the shape into two; a shape is
  one piece."
- `WouldMakeHole`: "That would make a hole; holes are not supported yet."
  *Superseded: the refusal and its message are gone, see
  `2026-12-28-annotation-polygon-holes-design.md`.*
- `WouldEmpty`: "Erasing everything is not allowed; delete the annotation
  instead."
- `WouldSplit` while adding: "That does not touch the selected shape; a shape
  is one piece." A Shift stroke begun outside the shape drops its stamps until
  one touches it, so the shape grows only from the point of contact.
- `WouldSplit` on a new shape, as when a wand drag's next sample does not reach
  the region so far: "That stroke would leave the shape in two pieces."

One refusal comes at the press, not at a stamp. When the selected polygon
crosses itself and the press is inside it, or Shift, Alt or Ctrl is held:
"This shape crosses itself; the brush can only edit a shape that is one piece."
A plain press outside it draws a new shape.

`NoChange` is silent (an Alt stroke that never touched the shape).

## 6. The wand — `core::AnnotationWand`

New `AnnotationWand.{h,cpp}` in core, pure over a plain buffer.

```cpp
struct WandImage { int width, height; const uint8_t* rgb; }; // RGB8, tightly packed
struct WandResult
{
    std::optional<PolygonGeometry> ring;   // pixel coordinates of the window, y down
    bool touchedEdge = false;              // region reached the window border
    std::size_t pixelCount = 0;
};
WandResult wandRegion(const WandImage& image, int seedX, int seedY, int tolerance);
```

### 6.1 The fill

1. 3×3 box blur of the window (integer arithmetic, edge pixels clamp), so
   JPEG speckle at high zoom does not stop the fill one pixel in. The seed
   colour is the blurred colour under the cursor.
2. 4-connected flood fill from the seed over pixels whose Euclidean RGB
   distance from the seed colour is ≤ `tolerance` (0–255 units; the default
   preference is 25).
3. The outer boundary of the filled component is traced along **pixel
   edges** (a square-tracing walk over the filled/unfilled transition),
   producing a closed axis-aligned staircase whose area equals the number of
   filled pixels exactly, holes ignored (unfilled pixels enclosed by the
   component are inside the ring — the ring-only rule of §2). `touchedEdge`
   is set when any filled pixel lies on the window border.

Everything is deterministic for a given buffer; the tests pin the
area-equals-pixel-count property and the hole behaviour.

### 6.2 The window and the readback

The window is `kWandWindowPx` = 256 logical screen px square, centred on the
cursor, clamped to the viewport (`ui::wandWindow`, pure). On a press or a
drag sample the viewport records a `WandRequest{windowRect, seedPx, subtract}`
and calls `update()`. In `paintGL`, after the tile passes and before results
and annotations — the same point `captureSnapshotTexture` uses — a pending
request is served: `glReadPixels` of the window in device pixels (the window
rect × `devicePixelRatioF()`, read as RGBA8 and packed to RGB8, rows flipped
to y-down), then `wandRegion`, then the ring's pixel coordinates are mapped
to slide units through the window origin, the device pixel ratio and
`screenToSlide`. The ring is simplified (§5.3) and fed to the stroke exactly
as a brush stamp is (§7.3).

Because the readback is of the composed frame it sees the colour-managed or
stain-separated rendition, the channel mixer's ranges and colours, and
whatever tiles are drawn — coarse tiles while the level loads, built
stand-ins, the zoom snapshot. That is the intent: the wand selects what the
user is looking at, as QuPath's does ("influenced by any colour transforms").
A wand used while tiles are still loading selects on a blurrier image; the
status bar's loading state already says so, and the user can click again.

The readback never runs outside `paintGL`, never while no slide is open, and
is dropped if the request's window no longer intersects the viewport
(resize between request and paint).

### 6.3 Reaching the edge

When `touchedEdge` is set the stroke's status line says, once per stroke:
"The selection reached the edge of the wand's reach; zoom out to select a
larger area." The region is kept, clipped at the window: that is the visible
result and refusing it would make the tool useless on large areas.

## 7. The gesture — `ui::RegionStroke`

One state machine serves both tools; the tool only decides how a stamp is
made. Pure decisions live in a new `AnnotationRegionInteraction.{h,cpp}` in
ui, beside `AnnotationInteraction`, and are tested.

### 7.1 Target

```cpp
enum class StrokeTarget { NewShape, EditSelected, Refused };
struct StrokeTargetDecision
{
    StrokeTarget target = StrokeTarget::NewShape;
    QString refusal;               // empty unless refused
    bool pansWhenRefused = false;  // true only for a layer's refusal
};

StrokeTargetDecision regionStrokeTarget(const core::Annotation* selected,
                                        bool pressInsideSelected,
                                        const QString& selectedLayerRefusal,
                                        Qt::KeyboardModifiers mods);
```

- The selected annotation is a candidate only when it is a **closed polygon**
  (`typeOf == Polygon`) that does not cross itself (§5.4).
- It is the target when the press is inside it or on its outline within
  `kHitToleranceScreenPixels`, or when **Shift** is held (QuPath's "add to
  the selected object from outside").
- **Alt or Ctrl** means subtract. Alt for QuPath parity; Ctrl as well
  because Alt+left-drag is taken by the window manager on default GNOME and
  KDE and never reaches the viewport, and because a lone Alt released
  mid-stroke hands Qt's focus to the menu bar (the comment at
  `ViewportWidget::focusOutEvent` records it; the stroke then commits through
  the focus-loss exit, so nothing is lost, but the release is swallowed).
  Ctrl is unused by every other drag in the viewport. A subtract always needs
  a target: with no candidate, or outside it without Shift, the press is
  `Refused` with "Hold Alt or Ctrl over the selected polygon to erase from
  it."
- A target on a locked or hidden layer is `Refused` through the existing
  `lockRefusal` text, and the press pans (`pansWhenRefused`). The other
  refusals, and a read-only slide, show their message and start nothing.
- Otherwise `NewShape`, which asks `activeLayerRefusal()` as every creation
  does (a hidden or locked active layer converts the press to a pan, exactly
  as the other tools at `mousePressEvent`).

Starting a stroke inside an *unselected* polygon creates a new shape, as in
QuPath; select first to edit. This keeps the brush from editing whatever
happens to lie under a stroke's first pixel.

### 7.2 Stroke state

```cpp
struct RegionStroke
{
    bool active = false;
    bool subtract = false;
    StrokeTarget target;
    std::string editedId;                    // EditSelected
    core::Annotation original;               // EditSelected: for Escape and undo
    core::PolygonGeometry working;           // the ring so far (empty until the first stamp)
    core::PointF lastSample;
    bool refusalReported = false, edgeReported = false;
};
```

A new `DragOwner::RegionStroke` value, so `resolveDragOwner` hands Brush and
Wand presses to it and the pan/move/resize paths are untouched. Space still
pans, as everywhere.

### 7.3 Stamps

- **Brush:** on press, `capsule(p, p, r)`; on each move whose distance from
  `lastSample` is ≥ `kTrailMinScreenPixels` (the trace's own 2 px),
  `capsule(lastSample, p, r)`. `r = ui::brushRadiusSlide(diameterPx, scale)`
  = diameter / 2 / scale, fixed at the press for the whole stroke, so zooming
  with the wheel mid-stroke does not change the brush under the hand.
- **Wand:** on press, and on each move ≥ `kWandResampleScreenPx` = 8 px from
  the last served sample, a `WandRequest`. Requests coalesce: at most one
  pending, the newest wins.

Each stamp goes through `regionUnion` or `regionDifference` against
`working` (§5.1). For `EditSelected` the result is applied **live** with
`AnnotationModel::setGeometry`, exactly as a box resize is, so the annotation
on screen is the one being edited; for `NewShape` it is painted as the
pending preview (§8).

### 7.4 Ending a stroke

Following the box-resize list (CLAUDE.md "Six exits record the undo step"),
written down here before the code:

| Exit | NewShape | EditSelected |
|---|---|---|
| mouse release | commit | commit |
| focus loss | commit (as a drawing drag does) | commit |
| Escape | discard | `restore(original)`, no undo step |
| tool change | commit | commit |
| slide close | commit, ahead of `aboutToCloseSlide` beside `commitTextEditing()` so the flush sees it | commit, same place |
| the edited shape's layer hidden or locked | not affected; the commit asks the active layer again | commit |
| Undo/Redo mid-stroke | ignored (`isDragInFlight()` covers the new owner) | ignored |

Commit of `NewShape`: simplify (§5.3); refuse below `kMinPolygonVertices`
(cannot happen; the guard mirrors `pendingShapeCommits`); `annotationsEditable()`
and `activeLayerRefusal()` again, as `commitPendingShape` does;
`annotations->add(working)`, `pushCreateCommand(id)` ("Draw Polygon"),
`setSelected(id)`. Commit of `EditSelected`: **no simplification** (§5.3);
if `core::sameVertices` with the original — every stamp refused, or a dab
that changed nothing — the original is restored so `modifiedAt` is not
restamped and nothing is pushed; else `pushGeometryCommand(id, original,
"Brush"/"Wand")`. A release that arrives before the wand's readback frame has
been painted defers the commit until that request is served or dropped. The release's click-selection block must not run for a
`RegionStroke` release, or a short brush click would re-select whatever was
under it after creating the disc.

A wand click that is released but not yet served is a completed click, so focus
loss, a tool change, a slide close and the next press serve it before they
commit, by rendering the frame at once (`finishRegionStroke`). At a slide close
that runs before anything of the slide is torn down. Two exits drop it: Escape,
which discards the stroke anyway, and hiding or locking the edited shape's
layer, because the layer no longer accepts the edit when the viewport hears of
it. With the button still down a waiting sample is dropped and the stroke
commits what it has.

The end of a stroke, its undo and its redo, and Escape also emit
`AnnotationModel::annotationEditCompleted`, on which the properties panel tests
the outline for self-intersection again. A stamp does not: the test is quadratic
in the vertices.

A brush stroke that never produced a ring (every stamp refused, or Alt on a
`Refused` target) ends with no annotation and no undo step.

## 8. Painting and cursor

- **Brush cursor:** while the Brush is the active tool and the pointer is in
  the viewport, a 1 px circle of the brush diameter follows the pointer
  (mouse tracking is already on), in the annotation default colour, with a
  cross-hair dot at the centre; the system cursor is `BlankCursor` over the
  slide. Alt or Ctrl held draws the circle dashed. `overlayNeedsPainting` gains the
  brush-cursor condition.
- **Wand cursor:** `CrossCursor`; while a stroke is active a 1 px dotted
  square shows the current window, so the reach limit is visible.
- **Working ring of a `NewShape` stroke:** the pending-preview style (dashed
  `#E67E22`, 2 px) with the annotation fill at the default opacity, so the
  painted region reads as filled while it is painted.
- An `EditSelected` stroke paints nothing extra: the annotation itself is
  changing.

## 9. Preferences and keys

| Setting | Key | Default | Range |
|---|---|---|---|
| Brush diameter (screen px) | `annotations/brushDiameterPx` | 40 | 4–400 |
| Wand tolerance (RGB units) | `annotations/wandTolerance` | 25 | 1–120 |

Both in the Preferences dialog beside the other annotation settings, and
both adjustable **with Ctrl+wheel while the tool is active**: one wheel step
grows or shrinks the brush by 20% (rounded, clamped) or steps the wand
tolerance by ±5, and the status bar shows "Brush: 40 px" / "Wand tolerance:
25" for two seconds. Ctrl+wheel does not zoom in those two tools; the plain
wheel still does. The wheel rather than `[`/`]` because those keys are
AltGr+8/9 on a German layout and Qt reports AltGr as Ctrl+Alt on Windows, so a
bare bracket shortcut is unreachable for a DE user; `Ctrl++`/`Ctrl+-` are the
zoom keys. `ui::steppedBrushDiameter(current, wheelSteps)` and
`ui::steppedWandTolerance(current, wheelSteps)` are the pure rules. Global preferences, not on the undo stack, read by
`ui::AnnotationSettings` like the user name. Ctrl is also the subtract
modifier (§7.1), so a user erasing with Ctrl held who scrolls resizes the
brush; the stroke's radius is fixed at the press (§7.3), so the change applies
to the next stroke and the current one is unaffected.

The tool letters are **`B`** and **`W`**; neither is bound today (Ctrl+B is
Brightness/Contrast and is unaffected). Both actions join the six in
`applyAnnotationAvailability`, so a read-only slide disables them and drops
to Pan with the others, and both get the user-name gate of
`selectDrawingTool`.

## 10. Tests

**core — `AnnotationRegionTest.cpp`**

- `capsule`: 34 vertices for distinct points, 32 for coincident, contains
  both endpoints and the midpoint, excludes a point at `r + ε` off the axis,
  identical output for the same inputs.
- `regionUnion` of two overlapping discs: one ring; of two disjoint discs:
  `WouldSplit`; of a C-shaped ring with a closing capsule: `WouldMakeHole`;
  with an empty base: the stamp.
- `regionDifference`: a notch from a square's edge gives one ring with the
  expected area (±1e-6 of the analytic value); a disc wholly inside gives
  `WouldMakeHole`; a capsule across the middle gives `WouldSplit`; a disc
  covering the square gives `WouldEmpty`; a disc missing it gives `NoChange`.
- EvenOdd: a bow-tie base unioned with a tiny disc at one lobe gives a ring
  whose area equals the bow-tie's even-odd area plus the disc's.
- `simplifiedRing` keeps `kMinPolygonVertices`, and a staircase of 1000 unit
  steps along a diagonal simplifies to ≤ 4 vertices at tolerance 1.
- `regionDifference` of a notch from a hand-drawn 40-vertex polygon keeps
  every vertex the capsule did not touch, bit for bit after the 10⁻⁶
  rounding — the §5.3 promise for edits.

**core — `AnnotationWandTest.cpp`**

- A two-colour image: seed in one colour selects exactly its pixels
  (`pixelCount`), the ring's area (shoelace) equals `pixelCount`, the ring is
  closed and simple.
- Tolerance: a gradient strip; the count grows monotonically with tolerance.
- A region with an enclosed island of another colour: the island's pixels are
  inside the ring (`hitTest`) and not in `pixelCount`.
- `touchedEdge` true when the seed colour reaches the border, false otherwise.
- The blur stops a one-pixel speck of another colour from splitting a region.
- Seed outside the image, or a zero-size image: no ring.

**ui — `AnnotationRegionInteractionTest.cpp`**

- `regionStrokeTarget` across the matrix of selected type × inside × Shift ×
  Alt × layer blocked, with the refusal texts.
- `brushRadiusSlide` at three scales; `wandWindow` clamping at each corner
  and on a viewport smaller than the window.
- `regionStrokeTarget` treats Ctrl exactly as Alt.
- `steppedBrushDiameter` and `steppedWandTolerance`: 20% steps and clamping for the brush, ±5 and clamping
  for the wand, for positive and negative wheel steps.
- `overlayNeedsPainting` with the brush cursor condition.

## 11. Manual checks — group AS

Run against the installed build on `JP2K-33003-1.svs`:

- **AS1** Press `B`; the circle follows the pointer and changes size with
  Ctrl+wheel without zooming; the status bar reports the size. Zoom in with
  the plain wheel: the circle stays the same screen size.
- **AS2** Paint a blob with one drag; one polygon appears, selected, listed
  as Polygon, with area and perimeter in the panel; Ctrl+Z removes it, Ctrl+Y
  restores it.
- **AS3** With it selected, start inside it and paint outward: the same
  polygon grows (the list still shows one); Ctrl+Z restores the smaller shape.
- **AS4** Alt+drag across the shape's edge: a notch; Alt+drag wholly inside:
  no change and the hole message; Alt+drag through the middle: no change at
  the cut and the split message. Repeat the notch with Ctrl instead of Alt.
  Release Alt before the button mid-notch: the notch commits (focus loss).
- **AS4b** Alt+dab inside the shape that changes nothing: no undo step, the
  Edit menu's Undo label is unchanged, and the annotation file is not
  rewritten (compare its modification time).
- **AS5** Start a stroke outside the selected shape without Shift: a second
  polygon. With Shift: the first grows.
- **AS6** Press Escape mid-stroke: a new stroke vanishes; an edit stroke
  snaps back and Undo is unchanged.
- **AS7** Alt-tab away mid-stroke: the stroke commits. Switch tool mid-stroke
  (`V`): commits. Ctrl+W mid-stroke: commits and the file holds it on reopen.
- **AS8** Press `W`, click on tissue: a polygon covering the contiguous
  tissue of similar colour; click on background: the background region
  around the click, clipped at the window, and the edge message.
- **AS9** Drag with the wand across a fragment: the region grows with each
  sample; Alt+click inside it removes an area where it does not split.
- **AS10** Toggle colour management or an H&E stain view and wand the same
  spot: the result follows the displayed image.
- **AS11** Adjust tolerance with Ctrl+wheel and re-wand: smaller tolerance,
  smaller region.
- **AS15** Brush a notch into a polygon drawn click-by-click, then open its
  vertex editing: the vertices away from the notch are where they were.
- **AS12** Brush and wand on a read-only slide (second instance holding the
  lock): both actions disabled, `B` and `W` do nothing.
- **AS13** Lock the active layer: a brush press pans; select a polygon on a
  locked layer and brush inside it: the lock message, nothing changes.
- **AS14** Export GeoJSON and reimport into a fresh scene: the brushed
  polygon round-trips; the measurements CSV has its area.

### Results, 2026-12-28

Run against the installed build of f286bc8 on `JP2K-33003-1.svs`, driven with
synthetic input. **35 of 36 pass, 1 is partly run (AS22).** AS29 failed on that
build and passed the same day on 60d41cc, the fix for it. The pan in AS13 and
AS19 was also measured on 60d41cc.
Checks AS16 to AS29 were added from the task reviews. AS30 to AS35 were run on
a135b31, the fix wave after the whole-branch review. Vertex counts and areas
are read from the annotation file, in level-0 pixels.

**How Alt was driven.** AltSnap, a window mover, was running on the test
desktop and took every Alt+left-drag before the viewer saw it: with Alt held,
the press did nothing at all. The Alt checks therefore held the real Alt key
and posted the button messages straight to the viewer's window. This is the
Linux window-manager problem of §7.1 occurring on Windows, and Ctrl worked
throughout.

- **AS1 pass.** Three Ctrl+wheel steps took the circle from 40 to 70 px with
  "Brush: 70 px" in the status bar and the zoom unchanged at 7.5%. Two plain
  wheel steps zoomed to 9.1% and the circle stayed 40 px.
- **AS2 pass.** One drag made one Polygon, 37 vertices, selected and listed,
  with area 158000 µm² and perimeter 3.03 mm in the panel. Undo read "Undo Draw
  Polygon"; Ctrl+Z emptied the list and Ctrl+Y brought the row back.
- **AS3 pass.** The same id grew from 4 626 528 to 4 941 443 px² under "Undo
  Brush". Undo and redo returned exactly those two areas.
- **AS4 pass.** Ctrl and Alt each cut a notch. An Alt dab inside gave the hole
  message and changed nothing. An Alt drag through the middle gave the split
  message and left the shape joined by a strip under a pixel wide. A notch that
  starts more than a radius inside the edge also shows the hole message, for
  its first stamps. Releasing Alt or Ctrl before the button committed the
  notch as one step; whether focus loss or the button release did it was not
  established.
- **AS4b pass.** After the refused dab the Undo label and the file's
  modification time were unchanged. The same held for a Ctrl+Shift stroke that
  never touched the shape, which also showed no message.
- **AS5 pass.** Without Shift a second polygon appeared. With Shift the
  selected one grew from the point of contact, after the add-side message. A
  Shift stroke that never touched it changed nothing.
- **AS6 pass.** Escape removed a new stroke and snapped an edit back, Undo
  label unchanged both times. The edit case rewrote the file with the same
  vertices, because the live edit had already marked the scene as changed.
- **AS7 pass.** Another window taking focus, `V`, and Ctrl+W each committed a
  brush stroke in progress. The file held all five polygons after Ctrl+W and
  the list showed five on reopen. Focus loss was not tried with the wand.
- **AS8 pass.** A click on the vessel wall selected the wall (771 vertices) and
  clicks on background selected the background, clipped at the window, with the
  edge message. Clicks near the top and the bottom of the view landed where
  they were made, neither mirrored nor offset.
- **AS9 pass, with a limit.** Drags grew the region (3 477 808 to
  5 370 220 px² on the wall, 8 177 381 to 14 628 393 px² on background), and
  Ctrl+click removed a patch. **On textured tissue many samples are refused**,
  because joining two ragged regions usually encloses a hole: at tolerance 21 a
  120 px drag added nothing to its first sample. The message then speaks of
  "the selected shape" although the stroke is making a new one.
- **AS10 pass.** At one spot on the wall the wand gave 3 714 424 px² in RGB and
  4 052 043 px² in H&E with residual. At another it gave 3 264 915 px² unmanaged
  and 3 295 189 px² colour managed. Not run on a fluorescence slide.
- **AS11 pass.** Tolerance 25, 15 and 5 gave 3 714 424, 92 593 and 708 px². The
  step clamps at 1 and then counts 6, 11, 16, so 25 is not reachable again from
  there without going through the top.
- **AS12 pass.** With another instance holding the lock, all drawing tools
  including Brush and Wand were disabled, `B` and `W` left Navigate checked,
  and a drag created nothing.
- **AS13 pass.** "Layer Diagnostic is locked" was shown and nothing changed, for
  a new stroke and for brush, Ctrl+brush and wand inside a polygon on the locked
  layer. The brush press panned: a 100 px sideways drag begun outside any shape
  moved the slide's left edge by 100 px. With that layer open and a different,
  locked layer active, the polygon could be edited.
- **AS14 pass.** The GeoJSON ring had 96 positions for 95 vertices. Imported
  into the emptied scene, all three annotations came back with equal ids and
  equal geometry. The CSV row had `area_px2` 27569425.38, the file's own area.
- **AS15 pass.** After a notch the three compared vertices of a clicked polygon
  were within 5 × 10⁻⁷ px of where they were, which is the grid of §5.1, and
  vertex editing showed all five corners in place.
- **AS16 Preferences: pass.** With no stored values the dialog shows 40 px and
  25. The fields stop at 400, 4, 120 and 1. Cancel changed nothing. OK stored
  90 and 40, and after a restart the first brush dab was 90 screen px across
  without Preferences being opened.
- **AS17 Brush over a marker and a text: pass.** With the polygon selected,
  strokes begun on a marker and on a text plate grew that polygon, and a Ctrl
  stroke begun on the plate erased from it. No extra shape appeared.
- **AS18 Long stroke: pass.** A stroke of about 500 moves in 2 s over a
  594-vertex polygon, ending at 1024 vertices, was fully drawn when the last
  move had been sent.
- **AS19 Refused press on a locked layer: pass.** A 100 px sideways drag moved
  the slide's left edge by 100 px, after the message, for a new stroke, for one
  inside the selected polygon on the locked layer, and for a Ctrl stroke there.
  The polygon's vertices were unchanged. A Ctrl drag away from the polygon,
  refused with "Hold Alt or Ctrl over the selected polygon to erase from it.",
  moved the slide by 0 px.
- **AS20 Wand at 150%: pass.** Run with `QT_SCALE_FACTOR=1.5`, not a Windows
  display setting. Contours followed the slide's edge and the pale central area
  they were clicked on, near the top, the middle and the bottom of the view.
- **AS21 Two wand clicks with no delay between them: pass.** Two polygons at the
  two spots, and two undo steps.
- **AS22 Wand right after a jump: partly run.** A click straight after fourteen
  wheel steps, on a still blurry image, gave the region under the cursor. An
  area with no tile drawn at all could not be produced, because coarse tiles
  were always in the cache.
- **AS23 List during a wand click: pass.** Fifteen captures over 0.7 s showed
  one change, the new row.
- **AS24 Wand beside a painted annotation: pass.** The region was identical, 660
  vertices and 3 264 915 px², with and without a brushed shape over part of it.
- **AS25 Self-crossing polygon: pass.** A press inside, a Shift press outside
  and a Ctrl press inside each gave the refusal of §5.4. A plain press outside
  drew a new shape.
- **AS26 Wand exits: pass.** Escape left nothing, `V` committed, Ctrl+W
  committed to the right file and nothing was stamped on the slide opened next.
  With the slide panned out of view a click made no polygon, and the next stroke
  worked.
- **AS27 `W` and `B` in the list's filter box: pass.** They type letters.
- **AS28 Ctrl+wheel during a stroke: pass.** The stroke and its circle kept
  their width, and the circle took the new size after the release. Zooming with
  the plain wheel during a stroke was not tried.
- **AS29 Dashed circle while Alt or Ctrl is held (§8): pass on 60d41cc.** With
  the pointer still, the circle was dashed in a capture 0.12 s after Alt went
  down and solid 0.12 s after it came up; the same with Ctrl. After Alt+Tab to
  another window and Alt+Tab back, the pointer never moving, it was solid both
  times. On f286bc8 this failed: the circle changed only at the next pointer
  move after the key, because the repaint read
  `QGuiApplication::keyboardModifiers()`, which during a modifier's own key
  event still holds the state from before it.
- **AS30 Panel against the measurements CSV: pass on a135b31.** Dragging one
  vertex of a square across an edge turned the panel's Area to "unavailable
  (self-intersecting)" on release, and dragging it back restored 829000 µm².
  Undo and redo switched it correctly each way. The CSV agreed in each state
  exported: crossed, an empty area with the note `self-intersecting`; uncrossed,
  828555.89 µm²; after a brush stroke and an erase, 841812.79 µm² against
  842000 µm² in the panel. A touching vertex (§5.1) was not produced.
- **AS31 Long stroke with the properties panel visible: pass on a135b31.** The
  AS18 stroke, paused at eight points, caught up with the pointer in 0.12 to
  0.15 s at each. With the panel hidden the same stroke took 0.12 to 0.14 s, and
  the capture itself accounts for part of that. The panel followed the stroke
  and matched the CSV after it, 996286.74 µm². That the crossing test runs only
  once, at release, cannot be seen from outside.
- **AS32 Brush with the slide out of view: pass on a135b31.** The circle showed on
  the empty view, the stroke was previewed while painted, and the release
  committed that shape as one "Draw Polygon" step. The polygon lies off the
  slide, as a wand click there does (§15).
- **AS33 Wand click, then leaving at once: pass on a135b31.** With no delay after
  the click, Alt+Tab kept the polygon 4 times of 4, `V` 4 of 4 and Ctrl+W 3 of 3,
  the last still listed after reopening the slide. Whether the sample was still
  pending when each exit came cannot be seen from outside.
- **AS34 Preferences with two instances: pass on a135b31.** Ctrl+wheel in A stored
  101 px and tolerance 40. B's Preferences still showed its own 40 px and 25. An
  OK in B that changed only the user name stored the name, left 101 and 40 in
  the store, and left B's circle at 40 px and A's at 101 px.
- **AS35 Refused split on a new shape: pass on a135b31.** A wand drag that jumped
  to tissue apart from its first sample showed "That stroke would leave the shape
  in two pieces." and kept the first region. Over textured tissue the hole
  message usually comes first, and a stroke shows only one.

## 12. Everywhere else

- `conanfile.py` requires `clipper2/1.5.3`; root `CMakeLists.txt`
  `find_package(clipper2)`; `src/core/CMakeLists.txt` links it PRIVATE with a
  comment mirroring nlohmann's. About dialog: "Clipper2 — Boost Software
  License 1.0 — https://github.com/AngusJohnson/Clipper2"; the licence text
  is added to the third-party licences the LicenseDialog shows.
- `AnnotationTool` gains `Brush` and `Wand`; `isNPointTool` is unchanged;
  `updateCursor` handles both; `AnnotationShapeName` is unchanged (they draw
  Polygons).
- `applyDragConstraints`' Alt (draw from centre) is a box-tool rule and does
  not apply to these tools; `resolveDragOwner`'s unused modifiers parameter
  stays unused — the stroke reads the modifiers itself at the press.
- CLAUDE.md gains a decision paragraph and the architecture table gains
  `AnnotationRegion`, `AnnotationWand` in core and the two Qt-free dispatch
  counts; `documents/implementation-stages.md` records the two tools.
- `kBuiltLevelCacheFormatVersion` is **not** bumped: nothing about built
  levels changes.

## 13. Left to the builder

- Clipper2's exact API for EvenOdd union, settled as `Clipper64` on the 10⁶ grid
  of §5.1, and for `SimplifyPath`; check whether the
  Conan package exports `clipper2::clipper2` or separate `Clipper2Z` targets
  and link the plain one.
- The `glReadPixels` call's pixel-store state (`GL_PACK_ALIGNMENT` 1) and
  the y flip; the composed frame is in the default framebuffer of the
  `QOpenGLWidget`, bound at that point of `paintGL`.
- The square-tracing contour walk (any standard pixel-edge boundary walk;
  the tests pin area = pixel count, closure and simplicity, not the
  algorithm).
- Where in `PreferencesDialog` the two fields sit on the Annotations page.

## 14. Author's calls, taken without asking

Per the owner's standing instruction to write designs straight away; each
can be amended.

1. **Ring only, refuse holes and splits** rather than keep the largest piece
   or add a holed geometry now (§2, §5.4). *Superseded for holes by
   `2026-12-28-annotation-polygon-holes-design.md`; splits are still
   refused.*
2. **Clipper2 in core** over mask arithmetic or Qt paths (§3).
3. **Framebuffer readback** as the wand's pixel source (§3, §6.2), so the
   wand selects the displayed image, including stain views.
4. **Edit only the selected closed polygon**, starting inside it or with
   Shift; rectangles and ellipses are not targets (§7.1).
5. **Defaults:** brush 40 px, wand tolerance 25, window 256 px, 3×3 blur,
   4-connectivity, simplify a new shape at 0.5 px on commit and never
   simplify an edited polygon as a whole (§5.3, §6, §9).
6. **Keys:** `B`, `W`; Ctrl+wheel for size and tolerance, because `[`/`]` are
   unreachable on a German layout (§9).
9. **Ctrl as well as Alt for subtract**, because the window manager takes
   Alt+drag on Linux (§7.1).

The builder check (a fresh reader planning from the document) raised calls 5,
6 and 9; each was settled here rather than asked, and the reasoning is in the
section named.
7. **Commit on tool change, slide close and focus loss; Escape alone
   discards or restores** (§7.4) — a long stroke is worth keeping, like typed
   text.
8. **Brush radius fixed at the press** for the whole stroke (§7.3).

## 15. Decisions during implementation

Settled while building; each says what it costs.

1. **The work was done on a feature branch in the main tree**, not in a separate
   worktree, which would have needed its own Conan and SlideIO build.
2. **`AnnotationShapeName` was not touched**: it switches over the annotation
   type, not the tool, and both tools draw Polygons.
3. **The preference setters on the viewport landed with the preferences**, ahead
   of the stroke code that reads them.
4. **Clipper64 on an own grid, with collinear vertices preserved**, in place of
   `PathsD` (§5.1).
5. **The grid went from 3 to 6 decimals** after 3 left crossings in about 0.2% of
   random edits. A second Clipper pass meant to remove them removed none and was
   taken out. An edit rounds vertices to 10⁻⁶ px.
6. **`simplifiedRing` returns its input when simplifying would make the ring
   cross itself.** It costs one quadratic check at commit.
7. **A vertex touching an edge is accepted** as the limitation of §5.1.
8. **A selected polygon that crosses itself is refused at the press** (§5.4),
   and the rule lives in the pure `ui::regionStrokeTarget`. It costs one
   quadratic check per press.
9. **Undo and Redo are ignored during a stroke** (§7.4).
10. **The active layer gates a new shape only; an edit is gated by the edited
    shape's own layer** (§7.1). An edit therefore goes ahead on an open layer
    while the active layer is locked.
11. **A new-shape press the active layer refuses pans after the message**, as the
    other drawing tools do.
12. **A wand press while the previous request is pending renders a frame at
    once** (`grabFramebuffer()`), so the first click is not lost, and so do the
    exits named in §7.4. Reading the
    last frame instead would have sampled the painted annotations.
13. **A failed read-back is logged and stamps nothing**, and the rounding at a
    device pixel ratio of 1.5 is pinned by tests.
14. **The overlay is painted with the slide panned out of view too.** The brush
    hides the system pointer there, and a stroke must show what it will commit.
    Refusing the stroke instead would have made the brush the one drawing tool
    that does not work there.

Two behaviours follow the spec as written and are recorded for the owner, who
can overrule either:

- **A wand click on the grey area outside the slide creates a polygon off the
  slide.** Observed 2026-12-28: a four-vertex polygon the size of the window.
- **The wand is served while tiles are still missing**, so over an area not yet
  drawn it selects the flat background colour (§6.2, "whatever is drawn").
