#include "slideio/viewer/core/AnnotationRegion.h"
#include "slideio/viewer/core/AnnotationMeasurement.h"

#include <clipper2/clipper.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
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
bool isUsable(const PolygonGeometry& poly)
{
    return std::all_of(poly.vertices.begin(), poly.vertices.end(), [](const PointF& v) {
        return std::abs(v.x) <= kMaxRegionCoordinate && std::abs(v.y) <= kMaxRegionCoordinate;
    });
}

Clipper2Lib::Path64 toGrid(const PolygonGeometry& poly)
{
    Clipper2Lib::Path64 path;
    path.reserve(poly.vertices.size());
    for (const PointF& v : poly.vertices) {
        path.emplace_back(static_cast<int64_t>(std::llround(v.x * kGridScale)),
                          static_cast<int64_t>(std::llround(v.y * kGridScale)));
    }
    return path;
}

PolygonGeometry fromGrid(const Clipper2Lib::Path64& path)
{
    PolygonGeometry poly{{}, true};
    poly.vertices.reserve(path.size());
    for (const Clipper2Lib::Point64& p : path) {
        poly.vertices.push_back(PointF{static_cast<double>(p.x) / kGridScale,
                                       static_cast<double>(p.y) / kGridScale});
    }
    return poly;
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

// True when a ring passes through one point twice: two parts joined at a point.
bool isPinched(Clipper2Lib::Path64 path)
{
    std::sort(path.begin(), path.end(), [](const Clipper2Lib::Point64& a, const Clipper2Lib::Point64& b) {
        return a.x != b.x ? a.x < b.x : a.y < b.y;
    });
    return std::adjacent_find(path.begin(), path.end()) != path.end();
}

RegionEdit refused(RegionRefusal refusal)
{
    return RegionEdit{std::nullopt, refusal};
}

// None when the tree is one outer ring without holes.
RegionRefusal classify(const Clipper2Lib::PolyTree64& tree)
{
    if (tree.Count() == 0) {
        return RegionRefusal::WouldEmpty;
    }
    if (tree.Count() > 1) {
        return RegionRefusal::WouldSplit;
    }
    return tree.Child(0)->Count() > 0 ? RegionRefusal::WouldMakeHole : RegionRefusal::None;
}

RegionEdit combine(Clipper2Lib::ClipType operation, const PolygonGeometry& base, const PolygonGeometry& stamp)
{
    const Clipper2Lib::Path64 basePath = toGrid(base);

    Clipper2Lib::Clipper64 clipper;
    clipper.AddSubject({basePath});
    clipper.AddClip({toGrid(stamp)});

    // A tree rather than a list of paths, so a hole is told from a second
    // piece by nesting and not inferred from orientation.
    Clipper2Lib::PolyTree64 tree;
    Clipper2Lib::Paths64 open;
    clipper.Execute(operation, Clipper2Lib::FillRule::EvenOdd, tree, open);
    const RegionRefusal refusal = classify(tree);
    if (refusal != RegionRefusal::None) {
        return refused(refusal);
    }
    const Clipper2Lib::PolyPath64& outer = *tree.Child(0);
    if (isPinched(outer.Polygon())) {
        return refused(RegionRefusal::WouldSplit);
    }
    if (sameRing(outer.Polygon(), withoutRepeats(basePath))) {
        return refused(RegionRefusal::NoChange);
    }
    return RegionEdit{fromGrid(outer.Polygon()), RegionRefusal::None};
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

RegionEdit regionUnion(const PolygonGeometry& base, const PolygonGeometry& stamp)
{
    if (!isUsable(base) || !isUsable(stamp)) {
        return refused(RegionRefusal::NoChange);
    }
    if (base.vertices.empty()) {
        return RegionEdit{stamp, RegionRefusal::None};
    }
    return combine(Clipper2Lib::ClipType::Union, base, stamp);
}

RegionEdit regionDifference(const PolygonGeometry& base, const PolygonGeometry& stamp)
{
    if (!isUsable(base) || !isUsable(stamp) || base.vertices.empty()) {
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

} // namespace slideio::viewer::core
