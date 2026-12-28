#include "slideio/viewer/core/AnnotationGeometry.h"

#include "RingBox.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <utility>
#include <variant>

namespace slideio::viewer::core
{

namespace
{

constexpr double kPi = 3.14159265358979323846;

/// The box two opposite corners span, with a non-negative width and height.
///
/// A creation drag may run in any direction and a resize handle may be dragged
/// past its opposite edge, so neither corner is reliably the top-left one.
/// Rectangle and ellipse share this because they are the same box to everything
/// that reads it -- the same reason core::withBoxReplaced is one visited
/// overload set rather than two.
RectF normalizedCorners(PointF a, PointF b)
{
    const double x0 = std::min(a.x, b.x);
    const double y0 = std::min(a.y, b.y);
    const double x1 = std::max(a.x, b.x);
    const double y1 = std::max(a.y, b.y);
    return RectF{x0, y0, x1 - x0, y1 - y0};
}

RectF normalized(const RectangleGeometry& rect)
{
    return normalizedCorners(rect.topLeft, rect.bottomRight);
}

RectF normalized(const EllipseGeometry& ellipse)
{
    return normalizedCorners(ellipse.topLeft, ellipse.bottomRight);
}

bool hitTestShape(const RectangleGeometry& rect, PointF point, double tolerance)
{
    const RectF box = normalized(rect);
    return point.x >= box.x - tolerance
        && point.x <= box.x + box.width + tolerance
        && point.y >= box.y - tolerance
        && point.y <= box.y + box.height + tolerance;
}

/// The outline of every shape but a region: one ring, or one open path.
Outline singlePath(Ring points, bool closed)
{
    Outline result;
    result.rings.push_back(std::move(points));
    result.closed = closed;
    return result;
}

AnnotationType typeOfShape(const RectangleGeometry&)
{
    return AnnotationType::Rectangle;
}

Outline outlineShape(const RectangleGeometry& rect)
{
    const RectF box = normalized(rect);
    return singlePath({PointF{box.x, box.y},
                       PointF{box.x + box.width, box.y},
                       PointF{box.x + box.width, box.y + box.height},
                       PointF{box.x, box.y + box.height}},
                      true);
}

AnnotationGeometry translatedShape(const RectangleGeometry& rect, double dx, double dy)
{
    return RectangleGeometry{PointF{rect.topLeft.x + dx, rect.topLeft.y + dy},
                             PointF{rect.bottomRight.x + dx, rect.bottomRight.y + dy}};
}

RectF boundsOf(const std::vector<PointF>& vertices)
{
    if (vertices.empty()) {
        // A sentinel, not a box at the origin: an empty polygon has no extent
        // and no position, and RectF cannot say so. No reachable path produces
        // one -- the serializer refuses below kMinPolygonVertices on both read
        // and write, and a pending trace is not an annotation -- so the caller
        // that would have to tell the two apart does not exist. Returning
        // std::optional here would make every caller handle a case none of
        // them can meet.
        return RectF{0.0, 0.0, 0.0, 0.0};
    }
    double x0 = vertices.front().x;
    double y0 = vertices.front().y;
    double x1 = x0;
    double y1 = y0;
    for (const PointF& vertex : vertices) {
        x0 = std::min(x0, vertex.x);
        y0 = std::min(y0, vertex.y);
        x1 = std::max(x1, vertex.x);
        y1 = std::max(y1, vertex.y);
    }
    return RectF{x0, y0, x1 - x0, y1 - y0};
}

RectF normalized(const PolygonGeometry& poly)
{
    return boundsOf(poly.vertices);
}

// Holes lie inside the outer ring, so it alone bounds the shape.
RectF normalized(const RegionGeometry& region)
{
    return boundsOf(region.outer);
}

/// Even-odd ray casting (Franklin's algorithm). The half-open vertical span
/// test -- strictly greater on one end, not on the other -- is what makes a
/// ray passing exactly through a vertex cross once rather than twice or zero
/// times. A horizontal tissue edge produces whole rows of vertices at the same
/// y, so this is the common case, not the corner case. `straddles` also
/// guarantees the two y values differ, so the division cannot be by zero.
bool pointInPolygon(const std::vector<PointF>& vertices, PointF point)
{
    bool inside = false;
    const std::size_t count = vertices.size();
    for (std::size_t i = 0, j = count - 1; i < count; j = i++) {
        const bool straddles = (vertices[i].y > point.y) != (vertices[j].y > point.y);
        if (!straddles) {
            continue;
        }
        const double t = (point.y - vertices[i].y) / (vertices[j].y - vertices[i].y);
        if (point.x < vertices[i].x + t * (vertices[j].x - vertices[i].x)) {
            inside = !inside;
        }
    }
    return inside;
}

/// Distance from `point` to the segment a-b, with a zero-length segment
/// treated as the point a rather than divided by.
double distanceToSegment(PointF a, PointF b, PointF point)
{
    const PointF nearest = closestPointOnSegment(a, b, point);
    return std::hypot(point.x - nearest.x, point.y - nearest.y);
}

/// True when `point` is within `tolerance` of the path through `vertices`.
bool nearPath(const std::vector<PointF>& vertices, bool closed, PointF point, double tolerance)
{
    const std::size_t count = vertices.size();
    if (count == 0) {
        return false;
    }
    if (count == 1) {
        return std::hypot(point.x - vertices[0].x, point.y - vertices[0].y) <= tolerance;
    }
    // A closed shape tests its closing segment too; an open one stops one short.
    const std::size_t segments = closed ? count : count - 1;
    for (std::size_t i = 0; i < segments; ++i) {
        const PointF a = vertices[i];
        const PointF b = vertices[(i + 1) % count];
        // The box first: ringsNested asks this of every edge for every vertex
        // of the other rings, and most edges are nowhere near the point.
        const RingBox box = boxOf(a, b);
        if (point.x < box.low.x - tolerance || point.x > box.high.x + tolerance
            || point.y < box.low.y - tolerance || point.y > box.high.y + tolerance) {
            continue;
        }
        if (distanceToSegment(a, b, point) <= tolerance) {
            return true;
        }
    }
    return false;
}

/// A ring below three vertices encloses nothing.
bool insideRing(const Ring& ring, PointF point)
{
    return ring.size() >= kMinPolygonVertices && pointInPolygon(ring, point);
}

bool hitTestShape(const PolygonGeometry& poly, PointF point, double tolerance)
{
    // An open path has no interior, however enclosing its shape looks.
    return (poly.closed && insideRing(poly.vertices, point))
        || nearPath(poly.vertices, poly.closed, point, tolerance);
}

// Even-odd over all the rings together, as resultContains does and as the
// painter's OddEvenFill paints them: a click in a hole misses, one on its edge
// hits.
bool hitTestShape(const RegionGeometry& region, PointF point, double tolerance)
{
    bool inside = insideRing(region.outer, point);
    for (const Ring& hole : region.holes) {
        inside = inside != insideRing(hole, point);
    }
    return inside || nearPath(region.outer, true, point, tolerance)
        || std::any_of(region.holes.begin(), region.holes.end(),
                       [&](const Ring& hole) { return nearPath(hole, true, point, tolerance); });
}

AnnotationType typeOfShape(const PolygonGeometry& poly)
{
    return poly.closed ? AnnotationType::Polygon : AnnotationType::Polyline;
}

AnnotationType typeOfShape(const RegionGeometry&)
{
    return AnnotationType::Region;
}

/// Exact equality, deliberately. A zero-length segment is the degeneracy that
/// matters here; two points merely close together make a short real segment
/// that nothing is confused by.
bool samePoint(PointF a, PointF b)
{
    return a.x == b.x && a.y == b.y;
}

std::vector<PointF> withoutConsecutiveDuplicates(const std::vector<PointF>& vertices, bool closed)
{
    // Consecutive duplicates are dropped. They describe a zero-length segment,
    // which paints nothing, encloses nothing and adds nothing to the shoelace
    // area -- but it makes the segments on either side of it share an endpoint,
    // and isSelfIntersecting only excludes segments adjacent by INDEX. The
    // result was a hand-traced polygon reported as self-intersecting, which
    // withholds its area. Observed on a real trace, 2026-10-17: closing by
    // double-click appends a vertex on top of the last trailed one whenever the
    // cursor has not moved since, which is about half the time.
    //
    // Done here rather than on the stored vertices because this is the one
    // place painting, hit-testing and measurement all read, so it repairs
    // annotations already on disk without rewriting a single file.
    std::vector<PointF> result;
    result.reserve(vertices.size());
    for (const PointF& vertex : vertices) {
        if (!result.empty() && samePoint(result.back(), vertex)) {
            continue;
        }
        result.push_back(vertex);
    }
    // On a closed shape the last point joins back to the first, so a final
    // point equal to the first is the same degeneracy by the other route.
    if (closed && result.size() > 1 && samePoint(result.front(), result.back())) {
        result.pop_back();
    }
    return result;
}

Outline outlineShape(const PolygonGeometry& poly)
{
    return singlePath(withoutConsecutiveDuplicates(poly.vertices, poly.closed), poly.closed);
}

Outline outlineShape(const RegionGeometry& region)
{
    Outline result = singlePath(withoutConsecutiveDuplicates(region.outer, true), true);
    for (const Ring& hole : region.holes) {
        result.rings.push_back(withoutConsecutiveDuplicates(hole, true));
    }
    return result;
}

void translate(std::vector<PointF>& vertices, double dx, double dy)
{
    for (PointF& vertex : vertices) {
        vertex.x += dx;
        vertex.y += dy;
    }
}

AnnotationGeometry translatedShape(const PolygonGeometry& poly, double dx, double dy)
{
    PolygonGeometry moved = poly;
    translate(moved.vertices, dx, dy);
    return moved;
}

AnnotationGeometry translatedShape(const RegionGeometry& region, double dx, double dy)
{
    RegionGeometry moved = region;
    translate(moved.outer, dx, dy);
    for (Ring& hole : moved.holes) {
        translate(hole, dx, dy);
    }
    return moved;
}

Outline outlineShape(const EllipseGeometry& ellipse)
{
    const RectF box = normalized(ellipse);
    const double cx = box.x + box.width * 0.5;
    const double cy = box.y + box.height * 0.5;
    const double a = box.width * 0.5;
    const double b = box.height * 0.5;

    Ring points;
    points.reserve(kEllipseOutlineVertices);
    for (std::size_t i = 0; i < kEllipseOutlineVertices; ++i) {
        const double theta = 2.0 * kPi * static_cast<double>(i)
                           / static_cast<double>(kEllipseOutlineVertices);
        points.push_back(PointF{cx + a * std::cos(theta), cy + b * std::sin(theta)});
    }
    return singlePath(std::move(points), true);
}

// The outline IS the shape (design spec 3), so the hit test runs over exactly
// the points the painter strokes. Deriving both from one source is what stops
// the painted interior and the hit-tested interior from disagreeing.
bool hitTestShape(const EllipseGeometry& ellipse, PointF point, double tolerance)
{
    Outline shape = outlineShape(ellipse);
    return hitTestShape(PolygonGeometry{std::move(shape.rings[0]), true}, point, tolerance);
}

AnnotationType typeOfShape(const EllipseGeometry&)
{
    return AnnotationType::Ellipse;
}

AnnotationGeometry translatedShape(const EllipseGeometry& ellipse, double dx, double dy)
{
    return EllipseGeometry{PointF{ellipse.topLeft.x + dx, ellipse.topLeft.y + dy},
                           PointF{ellipse.bottomRight.x + dx, ellipse.bottomRight.y + dy}};
}

bool wellDefinedArea(const RectangleGeometry&)
{
    return true;
}

bool wellDefinedArea(const EllipseGeometry&)
{
    return true;
}

bool wellDefinedArea(const PolygonGeometry&)
{
    return false;
}

// The rings are the user's or the arithmetic's; nothing promises that they do
// not cross.
bool wellDefinedArea(const RegionGeometry&)
{
    return false;
}

RectF normalized(const PointGeometry& marker)
{
    return RectF{marker.position.x, marker.position.y, 0.0, 0.0};
}

/// The bounding box, which is NOT the arrow: tail and head are ordered, and
/// only this box-shaped view of them may reorder their coordinates.
RectF normalized(const ArrowGeometry& arrow)
{
    return normalizedCorners(arrow.tail, arrow.head);
}

RectF normalized(const TextGeometry& text)
{
    return RectF{text.anchor.x, text.anchor.y, 0.0, 0.0};
}

bool hitTestShape(const PointGeometry& marker, PointF point, double tolerance)
{
    return std::hypot(point.x - marker.position.x, point.y - marker.position.y) <= tolerance;
}

// The shaft, and only the shaft. The head is decoration: it sits at the
// shaft's end and is therefore already within tolerance of it, so hit-testing
// it separately would duplicate an answer this already gives.
//
// distanceToSegment clamps to the segment rather than its infinite line, and
// treats a zero-length segment as its own endpoint -- which is what makes a
// degenerate arrow from disk hit at its point instead of dividing by zero.
bool hitTestShape(const ArrowGeometry& arrow, PointF point, double tolerance)
{
    return distanceToSegment(arrow.tail, arrow.head, point) <= tolerance;
}

// The anchor only. The words are hit in the ui, which knows the font: their
// extent is in screen pixels and core has no font metrics.
bool hitTestShape(const TextGeometry& text, PointF point, double tolerance)
{
    return std::hypot(point.x - text.anchor.x, point.y - text.anchor.y) <= tolerance;
}

AnnotationType typeOfShape(const PointGeometry&)
{
    return AnnotationType::Point;
}

AnnotationType typeOfShape(const ArrowGeometry&)
{
    return AnnotationType::Arrow;
}

AnnotationType typeOfShape(const TextGeometry&)
{
    return AnnotationType::Text;
}

// One point, open. measure() reads this and reports length 0 with no area,
// which is the truth about a marker and needs no code of its own.
Outline outlineShape(const PointGeometry& marker)
{
    return singlePath({marker.position}, false);
}

// Tail first, head second: the painter derives the head's direction from these
// two points once it has converted them to screen space, so their order is
// load-bearing.
Outline outlineShape(const ArrowGeometry& arrow)
{
    return singlePath({arrow.tail, arrow.head}, false);
}

// The anchor, open: like a marker, a text has nothing to measure.
Outline outlineShape(const TextGeometry& text)
{
    return singlePath({text.anchor}, false);
}

AnnotationGeometry translatedShape(const PointGeometry& marker, double dx, double dy)
{
    return PointGeometry{PointF{marker.position.x + dx, marker.position.y + dy}};
}

AnnotationGeometry translatedShape(const ArrowGeometry& arrow, double dx, double dy)
{
    return ArrowGeometry{PointF{arrow.tail.x + dx, arrow.tail.y + dy},
                         PointF{arrow.head.x + dx, arrow.head.y + dy}};
}

AnnotationGeometry translatedShape(const TextGeometry& text, double dx, double dy)
{
    return TextGeometry{PointF{text.anchor.x + dx, text.anchor.y + dy}};
}

// Neither has an area at all. The predicate promises that a TYPE always has a
// well-defined area, and "none" is not a value measure() can stand behind.
bool wellDefinedArea(const PointGeometry&)
{
    return false;
}

bool wellDefinedArea(const ArrowGeometry&)
{
    return false;
}

bool wellDefinedArea(const TextGeometry&)
{
    return false;
}

// The ruler and the angle are open paths through their points in the order
// drawn; every function below follows from that, as the arrow's do.
RectF normalized(const RulerGeometry& ruler)
{
    return normalizedCorners(ruler.start, ruler.end);
}

RectF normalized(const AngleGeometry& angle)
{
    const double left = std::min({angle.first.x, angle.vertex.x, angle.second.x});
    const double top = std::min({angle.first.y, angle.vertex.y, angle.second.y});
    const double right = std::max({angle.first.x, angle.vertex.x, angle.second.x});
    const double bottom = std::max({angle.first.y, angle.vertex.y, angle.second.y});
    return RectF{left, top, right - left, bottom - top};
}

bool hitTestShape(const RulerGeometry& ruler, PointF point, double tolerance)
{
    return distanceToSegment(ruler.start, ruler.end, point) <= tolerance;
}

bool hitTestShape(const AngleGeometry& angle, PointF point, double tolerance)
{
    return distanceToSegment(angle.vertex, angle.first, point) <= tolerance
           || distanceToSegment(angle.vertex, angle.second, point) <= tolerance;
}

AnnotationType typeOfShape(const RulerGeometry&)
{
    return AnnotationType::Ruler;
}

AnnotationType typeOfShape(const AngleGeometry&)
{
    return AnnotationType::Angle;
}

Outline outlineShape(const RulerGeometry& ruler)
{
    return singlePath({ruler.start, ruler.end}, false);
}

Outline outlineShape(const AngleGeometry& angle)
{
    return singlePath({angle.first, angle.vertex, angle.second}, false);
}

AnnotationGeometry translatedShape(const RulerGeometry& ruler, double dx, double dy)
{
    return RulerGeometry{PointF{ruler.start.x + dx, ruler.start.y + dy}, PointF{ruler.end.x + dx, ruler.end.y + dy}};
}

AnnotationGeometry translatedShape(const AngleGeometry& angle, double dx, double dy)
{
    return AngleGeometry{PointF{angle.first.x + dx, angle.first.y + dy},
                         PointF{angle.vertex.x + dx, angle.vertex.y + dy},
                         PointF{angle.second.x + dx, angle.second.y + dy}};
}

bool wellDefinedArea(const RulerGeometry&)
{
    return false;
}

bool wellDefinedArea(const AngleGeometry&)
{
    return false;
}

bool sameRing(const Ring& a, const Ring& b)
{
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), samePoint);
}

enum class RingSide
{
    Inside,
    Boundary,
    Outside,
};

RingSide sideOf(const Ring& ring, PointF point)
{
    if (nearPath(ring, true, point, 0.0)) {
        return RingSide::Boundary;
    }
    return insideRing(ring, point) ? RingSide::Inside : RingSide::Outside;
}

/// Where `path` goes relative to `ring`: each vertex's side, and for an edge
/// with both ends on the boundary its midpoint's, since the ends of such an
/// edge do not say which way it runs.
struct RingSides
{
    bool anyVertexInside = false;
    bool anyInside = false;
    bool anyOutside = false;
};

RingSides sidesOf(const Ring& path, const Ring& ring)
{
    RingSides sides;
    if (path.empty()) {
        return sides;
    }
    const auto note = [&sides](RingSide side) {
        sides.anyInside = sides.anyInside || side == RingSide::Inside;
        sides.anyOutside = sides.anyOutside || side == RingSide::Outside;
    };
    PointF previous = path.back();
    RingSide previousSide = sideOf(ring, previous);
    for (const PointF& vertex : path) {
        const RingSide side = sideOf(ring, vertex);
        note(side);
        sides.anyVertexInside = sides.anyVertexInside || side == RingSide::Inside;
        if (side == RingSide::Boundary && previousSide == RingSide::Boundary) {
            note(sideOf(ring, PointF{(previous.x + vertex.x) / 2.0, (previous.y + vertex.y) / 2.0}));
        }
        previous = vertex;
        previousSide = side;
    }
    return sides;
}

} // namespace

PointF closestPointOnSegment(PointF a, PointF b, PointF point)
{
    const double dx = b.x - a.x;
    const double dy = b.y - a.y;
    const double lengthSq = dx * dx + dy * dy;
    if (lengthSq <= 0.0) {
        return a;
    }
    double t = ((point.x - a.x) * dx + (point.y - a.y) * dy) / lengthSq;
    t = std::max(0.0, std::min(1.0, t));
    return PointF{a.x + t * dx, a.y + t * dy};
}

RectF boundingBox(const AnnotationGeometry& geom)
{
    return std::visit([](const auto& shape) { return normalized(shape); }, geom);
}

bool hitTest(const AnnotationGeometry& geom, PointF point, double toleranceSlideUnits)
{
    const double tolerance = std::max(0.0, toleranceSlideUnits);
    return std::visit([&](const auto& shape) { return hitTestShape(shape, point, tolerance); },
                      geom);
}

bool hitTestOuter(const AnnotationGeometry& geometry, PointF point, double toleranceSlideUnits)
{
    if (const auto* region = std::get_if<RegionGeometry>(&geometry)) {
        return hitTest(PolygonGeometry{region->outer, true}, point, toleranceSlideUnits);
    }
    return hitTest(geometry, point, toleranceSlideUnits);
}

AnnotationType typeOf(const AnnotationGeometry& geom)
{
    return std::visit([](const auto& shape) { return typeOfShape(shape); }, geom);
}

Outline outline(const AnnotationGeometry& geom)
{
    return std::visit([](const auto& shape) { return outlineShape(shape); }, geom);
}

AnnotationGeometry translated(const AnnotationGeometry& geom, double dx, double dy)
{
    return std::visit([&](const auto& shape) { return translatedShape(shape, dx, dy); }, geom);
}

bool hasWellDefinedArea(const AnnotationGeometry& geom)
{
    return std::visit([](const auto& shape) { return wellDefinedArea(shape); }, geom);
}

AnnotationGeometry normalizedRegion(Ring outer, std::vector<Ring> holes)
{
    if (holes.empty()) {
        return PolygonGeometry{std::move(outer), true};
    }
    return RegionGeometry{std::move(outer), std::move(holes)};
}

std::optional<RingSet> ringSetOf(const AnnotationGeometry& geometry)
{
    if (const auto* region = std::get_if<RegionGeometry>(&geometry)) {
        return RingSet{region->outer, region->holes};
    }
    const auto* poly = std::get_if<PolygonGeometry>(&geometry);
    if (poly != nullptr && poly->closed) {
        return RingSet{poly->vertices, {}};
    }
    return std::nullopt;
}

bool sameRingSet(const RingSet& a, const RingSet& b)
{
    return sameRing(a.outer, b.outer)
        && std::equal(a.holes.begin(), a.holes.end(), b.holes.begin(), b.holes.end(), sameRing);
}

bool ringsNested(const Ring& outer, const std::vector<Ring>& holes)
{
    if (holes.empty()) {
        return true;
    }
    if (outer.empty() || std::any_of(holes.begin(), holes.end(), [](const Ring& hole) { return hole.empty(); })) {
        return false;
    }
    // The vertex tests are quadratic, and a tissue outline can have thousands
    // of holes. Boxes settle most of it: a hole reaching past the outer ring's
    // box has a vertex outside, and holes whose boxes are apart hold no part
    // of each other.
    const RingBox outerBox = boxOf(outer);
    std::vector<RingBox> boxes;
    boxes.reserve(holes.size());
    for (const Ring& hole : holes) {
        boxes.push_back(boxOf(hole));
        if (!boxContains(outerBox, boxes.back())) {
            return false;
        }
    }
    for (std::size_t i = 0; i < holes.size(); ++i) {
        const RingSides inOuter = sidesOf(holes[i], outer);
        if (inOuter.anyOutside || !inOuter.anyVertexInside) {
            return false;
        }
        const bool coversOuterVertex = std::any_of(
            outer.begin(), outer.end(),
            [&](const PointF& vertex) {
                return boxContains(boxes[i], boxOf(vertex, vertex)) && sideOf(holes[i], vertex) == RingSide::Inside;
            });
        if (coversOuterVertex) {
            return false;
        }
        for (std::size_t j = 0; j < holes.size(); ++j) {
            if (j != i && boxesOverlap(boxes[i], boxes[j]) && sidesOf(holes[i], holes[j]).anyInside) {
                return false;
            }
        }
    }
    return true;
}

} // namespace slideio::viewer::core
