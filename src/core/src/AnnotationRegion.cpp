#include "slideio/viewer/core/AnnotationRegion.h"
#include "slideio/viewer/core/AnnotationMeasurement.h"

#include <clipper2/clipper.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <utility>
#include <vector>

namespace slideio::viewer::core
{

namespace
{

constexpr double kPi = 3.14159265358979323846;

constexpr double gridUnitsPerPixel()
{
    double scale = 1.0;
    for (int i = 0; i < kRegionPrecisionDecimals; ++i) {
        scale *= 10.0;
    }
    return scale;
}

// Clipper2's own PathsD scales by a power of two, which would move a vertex
// such as 0.1. A decimal grid on Clipper64 gives back bit for bit every
// coordinate that had at most kRegionPrecisionDecimals decimals. The grid is
// far finer than anything visible because a vertex within one grid step of an
// edge can leave the result crossing itself. A slide 10^6 px wide is 10^12 grid
// units, well inside Clipper64's range.
constexpr double kGridScale = gridUnitsPerPixel();

// False for NaN, infinity and anything past the limit, whose conversion to the
// grid would be unspecified or overflow inside Clipper.
bool isUsable(const Ring& ring)
{
    return std::all_of(ring.begin(), ring.end(), [](const PointF& v) {
        return std::abs(v.x) <= kMaxRegionCoordinate && std::abs(v.y) <= kMaxRegionCoordinate;
    });
}

bool isUsable(const RingSet& rings)
{
    return isUsable(rings.outer)
        && std::all_of(rings.holes.begin(), rings.holes.end(), [](const Ring& hole) { return isUsable(hole); });
}

Clipper2Lib::Path64 toGrid(const Ring& ring)
{
    Clipper2Lib::Path64 path;
    path.reserve(ring.size());
    for (const PointF& v : ring) {
        path.emplace_back(static_cast<int64_t>(std::llround(v.x * kGridScale)),
                          static_cast<int64_t>(std::llround(v.y * kGridScale)));
    }
    return path;
}

Ring fromGrid(const Clipper2Lib::Path64& path)
{
    Ring ring;
    ring.reserve(path.size());
    for (const Clipper2Lib::Point64& p : path) {
        ring.push_back(PointF{static_cast<double>(p.x) / kGridScale, static_cast<double>(p.y) / kGridScale});
    }
    return ring;
}

// Consecutive equal points, the closing pair included, are one point to Clipper.
Clipper2Lib::Path64 withoutRepeats(Clipper2Lib::Path64 path)
{
    path.erase(std::unique(path.begin(), path.end()), path.end());
    while (path.size() > 1 && path.front() == path.back()) {
        path.pop_back();
    }
    return path;
}

// The same ring, whichever vertex it starts at and whichever way it winds.
bool sameRing(const Clipper2Lib::Path64& a, Clipper2Lib::Path64 b)
{
    if (a.size() != b.size() || a.empty()) {
        return false;
    }
    for (int direction = 0; direction < 2; ++direction) {
        for (std::size_t start = 0; start < b.size(); ++start) {
            if (b[start] != a.front()) {
                continue;
            }
            std::size_t i = 1;
            while (i < a.size() && a[i] == b[(start + i) % b.size()]) {
                ++i;
            }
            if (i == a.size()) {
                return true;
            }
        }
        std::reverse(b.begin(), b.end());
    }
    return false;
}

// An outer ring and its holes on the grid.
struct GridRings
{
    Clipper2Lib::Path64 outer;
    Clipper2Lib::Paths64 holes;
};

// The same rings, the holes in any order.
bool sameRings(const GridRings& a, const GridRings& b)
{
    if (a.holes.size() != b.holes.size() || !sameRing(a.outer, b.outer)) {
        return false;
    }
    std::vector<bool> matched(b.holes.size(), false);
    return std::all_of(a.holes.begin(), a.holes.end(), [&](const Clipper2Lib::Path64& hole) {
        for (std::size_t i = 0; i < b.holes.size(); ++i) {
            if (!matched[i] && sameRing(hole, b.holes[i])) {
                matched[i] = true;
                return true;
            }
        }
        return false;
    });
}

bool gridLess(const Clipper2Lib::Point64& a, const Clipper2Lib::Point64& b)
{
    return a.x != b.x ? a.x < b.x : a.y < b.y;
}

// The points a ring passes through more than once, sorted.
Clipper2Lib::Path64 repeatedVertices(const Clipper2Lib::Path64& path)
{
    Clipper2Lib::Path64 sorted = path;
    std::sort(sorted.begin(), sorted.end(), gridLess);
    Clipper2Lib::Path64 repeated;
    for (std::size_t i = 1; i < sorted.size(); ++i) {
        if (sorted[i] == sorted[i - 1] && (repeated.empty() || repeated.back() != sorted[i])) {
            repeated.push_back(sorted[i]);
        }
    }
    return repeated;
}

// `path` cut at every point it passes through more than once, so that no loop
// repeats a vertex. Clipper may return rings that touch at a vertex as one such
// path. A path that repeats nothing is its own only loop.
Clipper2Lib::Paths64 unpinched(const Clipper2Lib::Path64& path)
{
    const Clipper2Lib::Path64 repeated = repeatedVertices(path);
    if (repeated.empty()) {
        return {path};
    }

    Clipper2Lib::Paths64 loops;
    // Fewer than three points enclose nothing.
    const auto keep = [&loops](Clipper2Lib::Path64 loop) {
        if (loop.size() >= kMinPolygonVertices) {
            loops.push_back(std::move(loop));
        }
    };
    // The walk so far. Coming back to a point on it closes the loop walked
    // since, which is cut out; the walk goes on from that point.
    Clipper2Lib::Path64 walk;
    for (const Clipper2Lib::Point64& p : path) {
        if (std::binary_search(repeated.begin(), repeated.end(), p, gridLess)) {
            const auto earlier = std::find(walk.begin(), walk.end(), p);
            if (earlier != walk.end()) {
                keep(Clipper2Lib::Path64(earlier, walk.end()));
                walk.erase(earlier, walk.end());
            }
        }
        walk.push_back(p);
    }
    keep(std::move(walk));
    return loops;
}

// Which side of `ring` a loop that does not cross it lies on, by the loop's
// first vertex that is not a touch. IsOn when every vertex is one.
Clipper2Lib::PointInPolygonResult sideOf(const Clipper2Lib::Path64& loop, const Clipper2Lib::Path64& ring)
{
    for (const Clipper2Lib::Point64& p : loop) {
        const Clipper2Lib::PointInPolygonResult side = Clipper2Lib::PointInPolygon(p, ring);
        if (side != Clipper2Lib::PointInPolygonResult::IsOn) {
            return side;
        }
    }
    return Clipper2Lib::PointInPolygonResult::IsOn;
}

// For loops cut from one pinched path. False when one lies inside another, and
// so encloses an island. False too, on purpose, when one has every vertex on
// another: it is then unknown which side it is on, but three or more touches
// with one ring leave a part of the region joined only at points either way.
bool areSideBySide(const Clipper2Lib::Paths64& loops)
{
    for (std::size_t i = 0; i < loops.size(); ++i) {
        for (std::size_t j = 0; j < loops.size(); ++j) {
            if (i != j && sideOf(loops[i], loops[j]) != Clipper2Lib::PointInPolygonResult::IsOutside) {
                return false;
            }
        }
    }
    return true;
}

// Moves the loop that contains all the others to the front. False when there is
// none: the loops are parts joined at a point.
bool outerLoopFirst(Clipper2Lib::Paths64& loops)
{
    if (loops.empty()) {
        return false;
    }
    // Only the largest can contain the rest.
    const auto largest = std::max_element(loops.begin(), loops.end(), [](const auto& a, const auto& b) {
        return std::abs(Clipper2Lib::Area(a)) < std::abs(Clipper2Lib::Area(b));
    });
    std::iter_swap(loops.begin(), largest);
    return std::all_of(loops.begin() + 1, loops.end(), [&](const Clipper2Lib::Path64& loop) {
        return sideOf(loop, loops.front()) == Clipper2Lib::PointInPolygonResult::IsInside;
    });
}

RegionEdit refused(RegionRefusal refusal)
{
    return RegionEdit{std::nullopt, refusal};
}

// Fills `rings` from Clipper's result, or says why it is not one piece.
RegionRefusal readTree(const Clipper2Lib::PolyTree64& tree, GridRings& rings)
{
    if (tree.Count() == 0) {
        return RegionRefusal::WouldEmpty;
    }
    if (tree.Count() > 1) {
        return RegionRefusal::WouldSplit;
    }
    const Clipper2Lib::PolyPath64& outer = *tree.Child(0);
    Clipper2Lib::Paths64 loops = unpinched(outer.Polygon());
    if (!outerLoopFirst(loops)) {
        return RegionRefusal::WouldSplit;
    }
    rings.outer = std::move(loops.front());
    loops.erase(loops.begin());
    if (!areSideBySide(loops)) {
        return RegionRefusal::WouldSplit;
    }
    rings.holes = std::move(loops);

    for (std::size_t i = 0; i < outer.Count(); ++i) {
        const Clipper2Lib::PolyPath64& hole = *outer.Child(i);
        Clipper2Lib::Paths64 holeLoops = unpinched(hole.Polygon());
        if (hole.Count() > 0 || !areSideBySide(holeLoops)) {
            return RegionRefusal::WouldSplit;
        }
        std::move(holeLoops.begin(), holeLoops.end(), std::back_inserter(rings.holes));
    }
    return RegionRefusal::None;
}

// `subject` with `clip` applied, read as one outer ring and its holes, or why
// the result is not one piece.
RegionRefusal resolve(Clipper2Lib::ClipType operation, const GridRings& subject, const Clipper2Lib::Paths64& clip,
                      GridRings& result)
{
    Clipper2Lib::Clipper64 clipper;
    // Under even-odd, a ring inside the outer one is a hole.
    clipper.AddSubject({subject.outer});
    clipper.AddSubject(subject.holes);
    clipper.AddClip(clip);

    // A tree rather than a list of paths, so a hole is told from a second
    // piece by nesting and not inferred from orientation.
    Clipper2Lib::PolyTree64 tree;
    Clipper2Lib::Paths64 open;
    clipper.Execute(operation, Clipper2Lib::FillRule::EvenOdd, tree, open);
    return readTree(tree, result);
}

RingSet fromGrid(const GridRings& grid)
{
    RingSet rings{fromGrid(grid.outer), {}};
    rings.holes.reserve(grid.holes.size());
    for (const Clipper2Lib::Path64& hole : grid.holes) {
        rings.holes.push_back(fromGrid(hole));
    }
    return rings;
}

bool anyVertexOn(const Clipper2Lib::Path64& path, const Clipper2Lib::Path64& ring)
{
    const Clipper2Lib::Rect64 bounds = Clipper2Lib::GetBounds(ring);
    return std::any_of(path.begin(), path.end(), [&](const Clipper2Lib::Point64& p) {
        return p.x >= bounds.left && p.x <= bounds.right && p.y >= bounds.top && p.y <= bounds.bottom
            && Clipper2Lib::PointInPolygon(p, ring) == Clipper2Lib::PointInPolygonResult::IsOn;
    });
}

// Whether any two of the rings touch, at a vertex of either.
bool hasTouchingRings(const GridRings& rings)
{
    for (std::size_t i = 0; i < rings.holes.size(); ++i) {
        const Clipper2Lib::Path64& hole = rings.holes[i];
        if (anyVertexOn(hole, rings.outer) || anyVertexOn(rings.outer, hole)) {
            return true;
        }
        for (std::size_t j = 0; j < rings.holes.size(); ++j) {
            if (i != j && anyVertexOn(hole, rings.holes[j])) {
                return true;
            }
        }
    }
    return false;
}

// Whether measure() gives the rings an area.
bool isMeasurable(const RingSet& rings)
{
    return !isSelfIntersecting(outline(normalizedRegion(rings.outer, rings.holes)))
        && ringsNested(rings.outer, rings.holes);
}

// Whether a result may be stored: it has an area, and Clipper reads it back as
// the same rings. Touching rings that enclose a part of the region between them
// leave it hanging on by points, and Clipper may return that shape once as an
// outer ring with a hole and the next time as two parts, so that every later
// stamp on it would be refused. Rings that do not touch have only one reading.
bool isStable(const GridRings& grid, const RingSet& rings)
{
    if (!hasTouchingRings(grid)) {
        return true;
    }
    GridRings again;
    return isMeasurable(rings)
        && resolve(Clipper2Lib::ClipType::Union, grid, {}, again) == RegionRefusal::None && sameRings(again, grid);
}

RegionEdit combine(Clipper2Lib::ClipType operation, const RingSet& base, const PolygonGeometry& stamp)
{
    GridRings before{toGrid(base.outer), {}};
    before.holes.reserve(base.holes.size());
    for (const Ring& hole : base.holes) {
        before.holes.push_back(toGrid(hole));
    }

    GridRings after;
    if (const RegionRefusal refusal = resolve(operation, before, {toGrid(stamp.vertices)}, after);
        refusal != RegionRefusal::None) {
        return refused(refusal);
    }

    before.outer = withoutRepeats(std::move(before.outer));
    for (Clipper2Lib::Path64& hole : before.holes) {
        hole = withoutRepeats(std::move(hole));
    }
    if (sameRings(after, before)) {
        return refused(RegionRefusal::NoChange);
    }

    RingSet rings = fromGrid(after);
    if (!isStable(after, rings)) {
        return refused(RegionRefusal::WouldSplit);
    }
    return RegionEdit{std::move(rings), RegionRefusal::None};
}

// `steps` + 1 points on the circle, from `startAngle` through `sweep`.
void appendArc(std::vector<PointF>& out, PointF centre, double radius, double startAngle, double sweep,
               int steps)
{
    for (int i = 0; i <= steps; ++i) {
        const double angle = startAngle + sweep * i / steps;
        out.push_back(PointF{centre.x + radius * std::cos(angle), centre.y + radius * std::sin(angle)});
    }
}

} // namespace

RegionEdit regionUnion(const RingSet& base, const PolygonGeometry& stamp)
{
    if (!isUsable(base) || !isUsable(stamp.vertices)) {
        return refused(RegionRefusal::NoChange);
    }
    if (base.outer.empty()) {
        return RegionEdit{RingSet{stamp.vertices, {}}, RegionRefusal::None};
    }
    return combine(Clipper2Lib::ClipType::Union, base, stamp);
}

RegionEdit regionDifference(const RingSet& base, const PolygonGeometry& stamp)
{
    if (!isUsable(base) || !isUsable(stamp.vertices) || base.outer.empty()) {
        return refused(RegionRefusal::NoChange);
    }
    return combine(Clipper2Lib::ClipType::Difference, base, stamp);
}

PolygonGeometry capsule(PointF from, PointF to, double radius)
{
    PolygonGeometry poly{{}, true};
    if (from.x == to.x && from.y == to.y) {
        // One full turn, less the point that would repeat the first.
        const int count = 2 * kCapsuleArcVertices;
        appendArc(poly.vertices, from, radius, 0.0, 2.0 * kPi * (count - 1) / count, count - 1);
        return poly;
    }
    const double axis = std::atan2(to.y - from.y, to.x - from.x);
    appendArc(poly.vertices, to, radius, axis - kPi / 2.0, kPi, kCapsuleArcVertices);
    appendArc(poly.vertices, from, radius, axis + kPi / 2.0, kPi, kCapsuleArcVertices);
    return poly;
}

PolygonGeometry simplifiedRing(const PolygonGeometry& ring, double tolerance)
{
    Clipper2Lib::PathD path;
    path.reserve(ring.vertices.size());
    for (const PointF& v : ring.vertices) {
        path.emplace_back(v.x, v.y);
    }

    const Clipper2Lib::PathD simple = Clipper2Lib::SimplifyPath(path, tolerance, /*isClosedPath=*/true);
    if (simple.size() < kMinPolygonVertices) {
        return ring;
    }

    PolygonGeometry result{{}, ring.closed};
    result.vertices.reserve(simple.size());
    for (const Clipper2Lib::PointD& p : simple) {
        result.vertices.push_back(PointF{p.x, p.y});
    }
    if (isSelfIntersecting(outline(AnnotationGeometry{result}))) {
        return ring;
    }
    return result;
}

RingSet simplifiedRings(const RingSet& rings, double tolerance)
{
    const auto simplified = [tolerance](const Ring& ring) {
        return simplifiedRing(PolygonGeometry{ring, true}, tolerance).vertices;
    };
    RingSet result{simplified(rings.outer), {}};
    result.holes.reserve(rings.holes.size());
    for (const Ring& hole : rings.holes) {
        result.holes.push_back(simplified(hole));
    }
    // Each ring is sound by itself; together they may not be, and measure()
    // would then withhold an area the input had.
    if (!result.holes.empty() && !isMeasurable(result)) {
        return rings;
    }
    return result;
}

} // namespace slideio::viewer::core
