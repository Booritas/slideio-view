#pragma once

#include "slideio/viewer/core/AnnotationGeometry.h"
#include "slideio/viewer/core/Types.h"

#include <optional>

namespace slideio::viewer::core
{

/// Why a region edit produced no ring. A shape is one piece without holes, so
/// an edit that would make it anything else is refused and the caller keeps
/// its base.
enum class RegionRefusal { None, WouldSplit, WouldMakeHole, WouldEmpty, NoChange };

struct RegionEdit
{
    std::optional<PolygonGeometry> ring;   // present iff refusal == None
    RegionRefusal refusal = RegionRefusal::None;
};

/// Points after the first on each semicircular end of a capsule, so a disc
/// has twice this many vertices. Fixed, never adaptive: a stored shape must
/// not depend on the gesture's speed or the zoom.
constexpr int kCapsuleArcVertices = 16;

/// Region arithmetic runs on an integer grid of this many decimals of a level-0
/// pixel. It is this fine so that rounding cannot visibly matter: on a coarser
/// grid a vertex landing within one step of an edge made a result cross itself.
constexpr int kRegionPrecisionDecimals = 6;

/// The largest coordinate magnitude, in level-0 pixels, region arithmetic takes.
constexpr double kMaxRegionCoordinate = 1e12;

/// `base` with `stamp` added. Both are read with the even-odd fill rule, the
/// one the painter and hitTest use, so a self-intersecting base resolves to
/// exactly the interior the user saw.
///
/// The result is one closed ring, simple except for touches (below): vertices rounded to the grid, exact
/// duplicates and spikes removed, and no other change, so the part of `base`
/// the stamp did not touch keeps its vertices. The start vertex and winding
/// may differ from `base`.
///
/// An empty `base` returns `stamp` itself. NoChange means the result is `base`
/// after rounding.
///
/// A vertex lying exactly on another edge, or within the grid's rounding of
/// one, may survive, and core::measure() then withholds the area.
///
/// A self-intersecting `base` may resolve to several pieces, as a bow-tie does.
/// Any edit that does not join them is then WouldSplit, never NoChange.
///
/// Every coordinate of `base` and `stamp` must be finite and within
/// kMaxRegionCoordinate; otherwise the edit is NoChange.
[[nodiscard]] RegionEdit regionUnion(const PolygonGeometry& base, const PolygonGeometry& stamp);

/// `base` with `stamp` removed; the same rules as regionUnion. An empty `base`
/// is NoChange.
[[nodiscard]] RegionEdit regionDifference(const PolygonGeometry& base, const PolygonGeometry& stamp);

/// The brush stamp: the closed stadium of `radius` around the segment from
/// `from` to `to`, or a disc when the two are the same point. A radius of zero
/// or less gives a degenerate ring.
[[nodiscard]] PolygonGeometry capsule(PointF from, PointF to, double radius);

/// `ring` with vertices closer than `tolerance` to the line through their
/// neighbours removed. The remaining vertices are unchanged. Returns `ring`
/// itself when fewer than kMinPolygonVertices would remain or the result would
/// cross or touch itself, so a simple ring never becomes a self-intersecting
/// one, and a ring that already touches itself comes back with all its
/// vertices. Vertices are removed greedily (Clipper2's SimplifyPath), so the
/// total deviation can exceed `tolerance`.
[[nodiscard]] PolygonGeometry simplifiedRing(const PolygonGeometry& ring, double tolerance);

} // namespace slideio::viewer::core
