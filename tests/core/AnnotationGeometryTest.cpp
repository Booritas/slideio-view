#include <catch2/catch_test_macros.hpp>

#include "slideio/viewer/core/AnnotationGeometry.h"

#include <cmath>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

using namespace slideio::viewer::core;

namespace
{

AnnotationGeometry rect(double x0, double y0, double x1, double y1)
{
    return RectangleGeometry{PointF{x0, y0}, PointF{x1, y1}};
}

AnnotationGeometry ellipseGeom(double x0, double y0, double x1, double y1)
{
    return EllipseGeometry{PointF{x0, y0}, PointF{x1, y1}};
}

AnnotationGeometry pointGeom(double x, double y)
{
    return PointGeometry{PointF{x, y}};
}

AnnotationGeometry arrowGeom(double tailX, double tailY, double headX, double headY)
{
    return ArrowGeometry{PointF{tailX, tailY}, PointF{headX, headY}};
}

} // namespace

TEST_CASE("boundingBox returns the rectangle itself", "[core][AnnotationGeometry]")
{
    const RectF box = boundingBox(rect(10.0, 20.0, 110.0, 70.0));
    REQUIRE(box.x == 10.0);
    REQUIRE(box.y == 20.0);
    REQUIRE(box.width == 100.0);
    REQUIRE(box.height == 50.0);
}

// A drag that runs right-to-left and bottom-to-top must still produce a
// positive-extent box, or the shape fails its own hit test and can never be
// selected again.
TEST_CASE("boundingBox normalises an inverted rectangle", "[core][AnnotationGeometry]")
{
    const RectF box = boundingBox(rect(110.0, 70.0, 10.0, 20.0));
    REQUIRE(box.x == 10.0);
    REQUIRE(box.y == 20.0);
    REQUIRE(box.width == 100.0);
    REQUIRE(box.height == 50.0);
}

TEST_CASE("boundingBox of a degenerate rectangle has zero extent", "[core][AnnotationGeometry]")
{
    const RectF box = boundingBox(rect(10.0, 20.0, 10.0, 20.0));
    REQUIRE(box.width == 0.0);
    REQUIRE(box.height == 0.0);
}

TEST_CASE("hitTest succeeds inside the shape", "[core][AnnotationGeometry]")
{
    REQUIRE(hitTest(rect(10.0, 20.0, 110.0, 70.0), PointF{50.0, 40.0}, 0.0));
}

TEST_CASE("hitTest succeeds on the outline with zero tolerance", "[core][AnnotationGeometry]")
{
    REQUIRE(hitTest(rect(10.0, 20.0, 110.0, 70.0), PointF{10.0, 45.0}, 0.0));
}

TEST_CASE("hitTest fails outside the shape", "[core][AnnotationGeometry]")
{
    REQUIRE_FALSE(hitTest(rect(10.0, 20.0, 110.0, 70.0), PointF{5.0, 45.0}, 0.0));
    // Each of the four edge comparisons must be exercised as failing, or a
    // sign typo in any one of them passes unnoticed.
    REQUIRE_FALSE(hitTest(rect(10.0, 20.0, 110.0, 70.0), PointF{115.0, 45.0}, 0.0));
    REQUIRE_FALSE(hitTest(rect(10.0, 20.0, 110.0, 70.0), PointF{50.0, 15.0}, 0.0));
    REQUIRE_FALSE(hitTest(rect(10.0, 20.0, 110.0, 70.0), PointF{50.0, 75.0}, 0.0));
}

TEST_CASE("hitTest succeeds just outside when tolerance covers the gap",
          "[core][AnnotationGeometry]")
{
    REQUIRE(hitTest(rect(10.0, 20.0, 110.0, 70.0), PointF{5.0, 45.0}, 5.0));
}

TEST_CASE("hitTest fails just beyond the tolerance boundary", "[core][AnnotationGeometry]")
{
    REQUIRE_FALSE(hitTest(rect(10.0, 20.0, 110.0, 70.0), PointF{4.0, 45.0}, 5.0));
}

TEST_CASE("hitTest treats a negative tolerance as zero", "[core][AnnotationGeometry]")
{
    REQUIRE(hitTest(rect(10.0, 20.0, 110.0, 70.0), PointF{50.0, 40.0}, -10.0));
    REQUIRE_FALSE(hitTest(rect(10.0, 20.0, 110.0, 70.0), PointF{5.0, 45.0}, -10.0));
}

TEST_CASE("hitTest works on an inverted rectangle", "[core][AnnotationGeometry]")
{
    REQUIRE(hitTest(rect(110.0, 70.0, 10.0, 20.0), PointF{50.0, 40.0}, 0.0));
}

// Foundation follow-up item 12. A zero-extent rectangle is real data, not a
// malformed one: withMinimumExtent exists precisely because integer mouse
// deltas make a short horizontal or vertical drag land with no extent on one
// axis. Such a shape must still be selectable within the click tolerance, or
// the user draws something they can never select again.
TEST_CASE("hitTest respects tolerance on a degenerate rectangle", "[core][AnnotationGeometry]")
{
    const AnnotationGeometry point = rect(10.0, 20.0, 10.0, 20.0);
    REQUIRE(hitTest(point, PointF{10.0, 20.0}, 0.0));
    REQUIRE(hitTest(point, PointF{13.0, 20.0}, 5.0));
    REQUIRE(hitTest(point, PointF{10.0, 24.0}, 5.0));
    REQUIRE_FALSE(hitTest(point, PointF{20.0, 20.0}, 5.0));

    // Zero extent on one axis only -- the common case, from a short drag.
    const AnnotationGeometry line = rect(10.0, 20.0, 110.0, 20.0);
    REQUIRE(hitTest(line, PointF{50.0, 23.0}, 5.0));
    REQUIRE_FALSE(hitTest(line, PointF{50.0, 27.0}, 5.0));
}

TEST_CASE("typeOf reports a rectangle", "[core][AnnotationGeometry]")
{
    REQUIRE(typeOf(rect(0.0, 0.0, 10.0, 10.0)) == AnnotationType::Rectangle);
}

TEST_CASE("outline of a rectangle is four corners, closed", "[core][AnnotationGeometry]")
{
    const Outline shape = outline(rect(10.0, 20.0, 110.0, 70.0));
    REQUIRE(shape.closed);
    REQUIRE(shape.rings[0].size() == 4);
    REQUIRE(shape.rings[0][0].x == 10.0);
    REQUIRE(shape.rings[0][0].y == 20.0);
    REQUIRE(shape.rings[0][1].x == 110.0);
    REQUIRE(shape.rings[0][1].y == 20.0);
    REQUIRE(shape.rings[0][2].x == 110.0);
    REQUIRE(shape.rings[0][2].y == 70.0);
    REQUIRE(shape.rings[0][3].x == 10.0);
    REQUIRE(shape.rings[0][3].y == 70.0);
}

// An inverted drag is normalised by boundingBox; the outline must agree with
// it, or a shape would be painted somewhere other than where it hit-tests.
TEST_CASE("outline normalises an inverted rectangle", "[core][AnnotationGeometry]")
{
    const Outline shape = outline(rect(110.0, 70.0, 10.0, 20.0));
    REQUIRE(shape.rings[0][0].x == 10.0);
    REQUIRE(shape.rings[0][0].y == 20.0);
    REQUIRE(shape.rings[0][2].x == 110.0);
    REQUIRE(shape.rings[0][2].y == 70.0);
}

TEST_CASE("translated moves a rectangle without resizing it", "[core][AnnotationGeometry]")
{
    const RectF box = boundingBox(translated(rect(10.0, 20.0, 110.0, 70.0), 5.0, -3.0));
    REQUIRE(box.x == 15.0);
    REQUIRE(box.y == 17.0);
    REQUIRE(box.width == 100.0);
    REQUIRE(box.height == 50.0);
}

TEST_CASE("translated by zero is the identity", "[core][AnnotationGeometry]")
{
    const RectF box = boundingBox(translated(rect(10.0, 20.0, 110.0, 70.0), 0.0, 0.0));
    REQUIRE(box.x == 10.0);
    REQUIRE(box.y == 20.0);
    // The extent too: asserting the origin alone would pass for a translate
    // that moved one corner and left the other, which is the shape of the
    // bug an identity test exists to catch.
    REQUIRE(box.width == 100.0);
    REQUIRE(box.height == 50.0);
}

namespace
{

AnnotationGeometry polygon(std::vector<PointF> vertices)
{
    return PolygonGeometry{std::move(vertices), true};
}

AnnotationGeometry polyline(std::vector<PointF> vertices)
{
    return PolygonGeometry{std::move(vertices), false};
}

// A square with a deep notch cut into its right edge. The notch lies inside
// the bounding box and outside the shape.
AnnotationGeometry notchedSquare()
{
    return polygon({PointF{0.0, 0.0}, PointF{100.0, 0.0}, PointF{50.0, 50.0},
                    PointF{100.0, 100.0}, PointF{0.0, 100.0}});
}

} // namespace

TEST_CASE("typeOf distinguishes a polygon from a polyline", "[core][AnnotationGeometry]")
{
    REQUIRE(typeOf(polygon({PointF{0, 0}, PointF{10, 0}, PointF{0, 10}}))
            == AnnotationType::Polygon);
    REQUIRE(typeOf(polyline({PointF{0, 0}, PointF{10, 10}})) == AnnotationType::Polyline);
}

TEST_CASE("boundingBox spans every vertex", "[core][AnnotationGeometry]")
{
    const RectF box = boundingBox(polygon({PointF{30.0, 10.0}, PointF{-5.0, 70.0},
                                           PointF{90.0, 40.0}}));
    REQUIRE(box.x == -5.0);
    REQUIRE(box.y == 10.0);
    REQUIRE(box.width == 95.0);
    REQUIRE(box.height == 60.0);
}

// Review Focus 2. This is what distinguishes real point-in-polygon from the
// bounding-box approximation the whole increment exists to remove: (75, 50)
// is squarely inside the bounding box and squarely outside the shape.
TEST_CASE("hitTest misses a point in the notch of a concave polygon",
          "[core][AnnotationGeometry]")
{
    REQUIRE_FALSE(hitTest(notchedSquare(), PointF{75.0, 50.0}, 0.0));
    REQUIRE(hitTest(notchedSquare(), PointF{20.0, 50.0}, 0.0));
}

// Review Focus 1. A ray cast through a vertex is double-counted by a naive
// implementation, which then reports "outside" for a point plainly inside.
// Every vertex of the notched square sits on y = 0, 50 or 100, so these probe
// the three vertex rows directly.
TEST_CASE("hitTest is correct for a ray passing exactly through vertices",
          "[core][AnnotationGeometry]")
{
    REQUIRE(hitTest(notchedSquare(), PointF{20.0, 50.0}, 0.0));
    REQUIRE(hitTest(notchedSquare(), PointF{20.0, 0.0}, 0.0));
    REQUIRE(hitTest(notchedSquare(), PointF{20.0, 100.0}, 0.0));
    REQUIRE_FALSE(hitTest(notchedSquare(), PointF{120.0, 50.0}, 0.0));
    REQUIRE_FALSE(hitTest(notchedSquare(), PointF{120.0, 0.0}, 0.0));
}

// Self-intersection is valid data -- pathologists produce it by accident when
// tracing quickly. Even-odd means the centre of a bowtie is outside.
TEST_CASE("hitTest applies the even-odd rule to a self-intersecting polygon",
          "[core][AnnotationGeometry]")
{
    const AnnotationGeometry bowtie = polygon({PointF{0.0, 0.0}, PointF{100.0, 100.0},
                                               PointF{100.0, 0.0}, PointF{0.0, 100.0}});
    REQUIRE(hitTest(bowtie, PointF{10.0, 50.0}, 0.0));
    REQUIRE_FALSE(hitTest(bowtie, PointF{50.0, 20.0}, 0.0));
}

TEST_CASE("hitTest finds a point near an edge within tolerance",
          "[core][AnnotationGeometry]")
{
    const AnnotationGeometry line = polyline({PointF{0.0, 0.0}, PointF{100.0, 0.0}});
    REQUIRE(hitTest(line, PointF{50.0, 3.0}, 5.0));
    REQUIRE_FALSE(hitTest(line, PointF{50.0, 9.0}, 5.0));
}

// A polyline has no interior, however tempting its shape looks.
TEST_CASE("hitTest never reports an interior hit for an open path",
          "[core][AnnotationGeometry]")
{
    const AnnotationGeometry open = polyline({PointF{0.0, 0.0}, PointF{100.0, 0.0},
                                              PointF{100.0, 100.0}, PointF{0.0, 100.0}});
    REQUIRE_FALSE(hitTest(open, PointF{50.0, 50.0}, 1.0));
    REQUIRE(hitTest(open, PointF{50.0, 0.0}, 1.0));
}

// An open path must not be hit along the segment that would close it.
TEST_CASE("hitTest ignores the closing segment of an open path",
          "[core][AnnotationGeometry]")
{
    const AnnotationGeometry open = polyline({PointF{0.0, 0.0}, PointF{100.0, 0.0},
                                              PointF{100.0, 100.0}});
    REQUIRE_FALSE(hitTest(open, PointF{50.0, 50.0}, 1.0));
}

// Review Focus 3. Degenerate shapes must not crash and must stay selectable
// by edge proximity -- a zero-length segment divides by zero if the distance
// maths is careless.
TEST_CASE("hitTest handles a polygon whose vertices are all identical",
          "[core][AnnotationGeometry]")
{
    const AnnotationGeometry dot = polygon({PointF{10.0, 10.0}, PointF{10.0, 10.0},
                                            PointF{10.0, 10.0}});
    REQUIRE(hitTest(dot, PointF{12.0, 10.0}, 5.0));
    REQUIRE_FALSE(hitTest(dot, PointF{40.0, 10.0}, 5.0));
    const RectF box = boundingBox(dot);
    REQUIRE(box.width == 0.0);
    REQUIRE(box.height == 0.0);
}

TEST_CASE("hitTest handles three collinear vertices", "[core][AnnotationGeometry]")
{
    const AnnotationGeometry flat = polygon({PointF{0.0, 0.0}, PointF{50.0, 0.0},
                                             PointF{100.0, 0.0}});
    REQUIRE(hitTest(flat, PointF{50.0, 2.0}, 5.0));
    REQUIRE_FALSE(hitTest(flat, PointF{50.0, 20.0}, 5.0));
}

TEST_CASE("outline of a polygon is its vertices", "[core][AnnotationGeometry]")
{
    const Outline shape = outline(polygon({PointF{1.0, 2.0}, PointF{3.0, 4.0},
                                           PointF{5.0, 6.0}}));
    REQUIRE(shape.closed);
    REQUIRE(shape.rings[0].size() == 3);
    REQUIRE(shape.rings[0][1].x == 3.0);
    REQUIRE(shape.rings[0][1].y == 4.0);
}

TEST_CASE("outline of a polyline is open", "[core][AnnotationGeometry]")
{
    REQUIRE_FALSE(outline(polyline({PointF{1.0, 2.0}, PointF{3.0, 4.0}})).closed);
}

// The regression foundation item 1 was filed to prevent: a dragged polygon
// must stay a polygon with the same vertex count, not become its bounding box.
TEST_CASE("translated moves every vertex and preserves the shape",
          "[core][AnnotationGeometry]")
{
    const AnnotationGeometry moved =
        translated(polygon({PointF{0.0, 0.0}, PointF{10.0, 0.0}, PointF{0.0, 10.0}}), 5.0, -2.0);
    REQUIRE(typeOf(moved) == AnnotationType::Polygon);
    const PolygonGeometry& shape = std::get<PolygonGeometry>(moved);
    REQUIRE(shape.vertices.size() == 3);
    REQUIRE(shape.closed);
    REQUIRE(shape.vertices[0].x == 5.0);
    REQUIRE(shape.vertices[0].y == -2.0);
    REQUIRE(shape.vertices[2].x == 5.0);
    REQUIRE(shape.vertices[2].y == 8.0);
}

TEST_CASE("translated preserves an open path's openness", "[core][AnnotationGeometry]")
{
    const AnnotationGeometry moved =
        translated(polyline({PointF{0.0, 0.0}, PointF{10.0, 0.0}}), 1.0, 1.0);
    REQUIRE_FALSE(std::get<PolygonGeometry>(moved).closed);
    REQUIRE(typeOf(moved) == AnnotationType::Polyline);
}

TEST_CASE("an ellipse outline has the fixed vertex count and is closed",
          "[core][AnnotationGeometry]")
{
    const Outline shape = outline(ellipseGeom(0.0, 0.0, 100.0, 50.0));
    REQUIRE(shape.rings[0].size() == kEllipseOutlineVertices);
    REQUIRE(shape.closed);
}

// The first vertex is the rightmost point of the curve -- theta = 0. Fixing
// this pins the parameterisation, so a later change to the loop that happened
// to preserve the vertex count would still be caught.
TEST_CASE("an ellipse outline starts at the rightmost point", "[core][AnnotationGeometry]")
{
    const Outline shape = outline(ellipseGeom(0.0, 0.0, 100.0, 50.0));
    REQUIRE(std::abs(shape.rings[0].front().x - 100.0) < 1e-9);
    REQUIRE(std::abs(shape.rings[0].front().y - 25.0) < 1e-9);
}

// Every vertex lies ON the curve. The polygon is inscribed, which is what makes
// the measured area slightly low in a known, documented direction (spec 3.2).
TEST_CASE("every ellipse outline vertex satisfies the ellipse equation",
          "[core][AnnotationGeometry]")
{
    const Outline shape = outline(ellipseGeom(10.0, 20.0, 110.0, 70.0));
    const double cx = 60.0;
    const double cy = 45.0;
    const double a = 50.0;
    const double b = 25.0;
    for (const PointF& point : shape.rings[0]) {
        const double nx = (point.x - cx) / a;
        const double ny = (point.y - cy) / b;
        REQUIRE(std::abs(nx * nx + ny * ny - 1.0) < 1e-9);
    }
}

TEST_CASE("boundingBox normalises an inverted ellipse drag", "[core][AnnotationGeometry]")
{
    const RectF box = boundingBox(ellipseGeom(110.0, 70.0, 10.0, 20.0));
    REQUIRE(box.x == 10.0);
    REQUIRE(box.y == 20.0);
    REQUIRE(box.width == 100.0);
    REQUIRE(box.height == 50.0);
}

// Review Focus 5: a file may hold either winding. Both must describe one shape.
TEST_CASE("an inverted ellipse has the same outline as the normalised one",
          "[core][AnnotationGeometry]")
{
    const Outline normal = outline(ellipseGeom(10.0, 20.0, 110.0, 70.0));
    const Outline inverted = outline(ellipseGeom(110.0, 70.0, 10.0, 20.0));
    REQUIRE(normal.rings[0].size() == inverted.rings[0].size());
    for (std::size_t i = 0; i < normal.rings[0].size(); ++i) {
        REQUIRE(std::abs(normal.rings[0][i].x - inverted.rings[0][i].x) < 1e-9);
        REQUIRE(std::abs(normal.rings[0][i].y - inverted.rings[0][i].y) < 1e-9);
    }
}

TEST_CASE("typeOf reports an ellipse", "[core][AnnotationGeometry]")
{
    REQUIRE(typeOf(ellipseGeom(0.0, 0.0, 10.0, 20.0)) == AnnotationType::Ellipse);
}

TEST_CASE("translating an ellipse moves it and preserves its extents",
          "[core][AnnotationGeometry]")
{
    const AnnotationGeometry moved = translated(ellipseGeom(10.0, 20.0, 110.0, 70.0), 5.0, -7.0);
    const RectF box = boundingBox(moved);
    REQUIRE(box.x == 15.0);
    REQUIRE(box.y == 13.0);
    REQUIRE(box.width == 100.0);
    REQUIRE(box.height == 50.0);
    REQUIRE(typeOf(moved) == AnnotationType::Ellipse);
}

// The whole point of the shape: the corner of the bounding box is outside the
// curve. A rectangle of the same box would be hit here.
TEST_CASE("an ellipse is not hit in the corner of its bounding box",
          "[core][AnnotationGeometry]")
{
    const AnnotationGeometry shape = ellipseGeom(0.0, 0.0, 100.0, 50.0);
    REQUIRE(hitTest(shape, PointF{50.0, 25.0}, 0.0));
    REQUIRE_FALSE(hitTest(shape, PointF{0.0, 0.0}, 0.0));
    REQUIRE(hitTest(shape, PointF{100.0, 25.0}, 0.0));
}

TEST_CASE("a point just outside an ellipse is hit within the tolerance band",
          "[core][AnnotationGeometry]")
{
    const AnnotationGeometry shape = ellipseGeom(0.0, 0.0, 100.0, 50.0);
    REQUIRE_FALSE(hitTest(shape, PointF{103.0, 25.0}, 0.0));
    REQUIRE(hitTest(shape, PointF{103.0, 25.0}, 4.0));
}

// The header promises a negative tolerance is treated as zero. An unclamped
// one would shrink the shape instead of growing it.
TEST_CASE("a negative tolerance on an ellipse behaves as zero",
          "[core][AnnotationGeometry]")
{
    const AnnotationGeometry shape = ellipseGeom(0.0, 0.0, 100.0, 50.0);
    REQUIRE(hitTest(shape, PointF{50.0, 25.0}, -10.0));
    REQUIRE_FALSE(hitTest(shape, PointF{0.0, 0.0}, -10.0));
}

// Review Focus 1: a hand-edited file may hold one. It must still be clickable
// rather than becoming an invisible, unselectable annotation.
TEST_CASE("a degenerate ellipse is still hit along its line", "[core][AnnotationGeometry]")
{
    const AnnotationGeometry flat = ellipseGeom(0.0, 25.0, 100.0, 25.0);
    REQUIRE(hitTest(flat, PointF{50.0, 25.0}, 0.5));
}

TEST_CASE("a well-defined area is known per shape type", "[core][AnnotationGeometry]")
{
    REQUIRE(hasWellDefinedArea(ellipseGeom(0.0, 0.0, 100.0, 50.0)));
    REQUIRE(hasWellDefinedArea(rect(0.0, 0.0, 100.0, 50.0)));
    // A polygon's vertices are the user's; a trace that crosses itself has no
    // area anyone can stand behind, and nothing can promise it does not.
    REQUIRE_FALSE(hasWellDefinedArea(
        PolygonGeometry{{PointF{0.0, 0.0}, PointF{10.0, 0.0}, PointF{10.0, 10.0}}, true}));
}

// The degenerate cases are the whole reason this is not called "convex" or
// "cannot self-intersect": both would be FALSE here, while the area -- zero --
// is perfectly well defined. The parser accepts these from disk on purpose.
TEST_CASE("a degenerate shape still has a well-defined area",
          "[core][AnnotationGeometry]")
{
    REQUIRE(hasWellDefinedArea(ellipseGeom(0.0, 25.0, 100.0, 25.0)));
    REQUIRE(hasWellDefinedArea(rect(0.0, 25.0, 100.0, 25.0)));
}

TEST_CASE("a point's bounding box has zero extent at its position",
          "[core][AnnotationGeometry]")
{
    const RectF box = boundingBox(pointGeom(120.0, 340.0));
    REQUIRE(box.x == 120.0);
    REQUIRE(box.y == 340.0);
    REQUIRE(box.width == 0.0);
    REQUIRE(box.height == 0.0);
}

// The pair is ORDERED -- head and tail are not corners -- but the bounding box
// is a box, so it normalises like any other.
TEST_CASE("an arrow's bounding box normalises its endpoints",
          "[core][AnnotationGeometry]")
{
    const RectF box = boundingBox(arrowGeom(110.0, 70.0, 10.0, 20.0));
    REQUIRE(box.x == 10.0);
    REQUIRE(box.y == 20.0);
    REQUIRE(box.width == 100.0);
    REQUIRE(box.height == 50.0);
}

TEST_CASE("a point is hit within the tolerance of its position and not beyond",
          "[core][AnnotationGeometry]")
{
    const AnnotationGeometry marker = pointGeom(100.0, 100.0);
    REQUIRE(hitTest(marker, PointF{100.0, 100.0}, 0.0));
    REQUIRE(hitTest(marker, PointF{103.0, 104.0}, 5.0));
    REQUIRE_FALSE(hitTest(marker, PointF{103.0, 104.0}, 4.9));
}

TEST_CASE("an arrow is hit along its shaft and not off it",
          "[core][AnnotationGeometry]")
{
    const AnnotationGeometry arrow = arrowGeom(0.0, 0.0, 100.0, 0.0);
    REQUIRE(hitTest(arrow, PointF{50.0, 0.0}, 0.0));
    REQUIRE(hitTest(arrow, PointF{50.0, 2.0}, 2.0));
    REQUIRE_FALSE(hitTest(arrow, PointF{50.0, 10.0}, 2.0));
    // Past the head, not on the infinite line through it.
    REQUIRE_FALSE(hitTest(arrow, PointF{140.0, 0.0}, 2.0));
}

// Review Focus 1: the tool refuses to create this, but the parser accepts it
// from disk, so every dispatch has to answer for it.
TEST_CASE("a zero-length arrow is hit at its own point",
          "[core][AnnotationGeometry]")
{
    const AnnotationGeometry arrow = arrowGeom(40.0, 40.0, 40.0, 40.0);
    REQUIRE(hitTest(arrow, PointF{40.0, 40.0}, 0.0));
    REQUIRE_FALSE(hitTest(arrow, PointF{60.0, 40.0}, 1.0));
}

TEST_CASE("typeOf names the two new shapes", "[core][AnnotationGeometry]")
{
    REQUIRE(typeOf(pointGeom(1.0, 2.0)) == AnnotationType::Point);
    REQUIRE(typeOf(arrowGeom(1.0, 2.0, 3.0, 4.0)) == AnnotationType::Arrow);
}

TEST_CASE("a point's outline is one open point", "[core][AnnotationGeometry]")
{
    const Outline shape = outline(pointGeom(7.0, 9.0));
    REQUIRE(shape.rings[0].size() == 1);
    REQUIRE(shape.rings[0][0].x == 7.0);
    REQUIRE(shape.rings[0][0].y == 9.0);
    REQUIRE_FALSE(shape.closed);
}

// Tail first, head second, in the stored order. The painter reads the shaft
// direction from these two points, so reversing them would reverse the head.
TEST_CASE("an arrow's outline is tail then head, open",
          "[core][AnnotationGeometry]")
{
    const Outline shape = outline(arrowGeom(10.0, 20.0, 90.0, 60.0));
    REQUIRE(shape.rings[0].size() == 2);
    REQUIRE(shape.rings[0][0].x == 10.0);
    REQUIRE(shape.rings[0][0].y == 20.0);
    REQUIRE(shape.rings[0][1].x == 90.0);
    REQUIRE(shape.rings[0][1].y == 60.0);
    REQUIRE_FALSE(shape.closed);
}

TEST_CASE("translating a point moves its position", "[core][AnnotationGeometry]")
{
    const AnnotationGeometry moved = translated(pointGeom(10.0, 20.0), 5.0, -3.0);
    REQUIRE(typeOf(moved) == AnnotationType::Point);
    const PointGeometry& marker = std::get<PointGeometry>(moved);
    REQUIRE(marker.position.x == 15.0);
    REQUIRE(marker.position.y == 17.0);
}

// Both endpoints move by the same delta, and the ORDER survives: a translated
// arrow that came back reversed would point the wrong way after every drag.
TEST_CASE("translating an arrow moves both endpoints and keeps their order",
          "[core][AnnotationGeometry]")
{
    const AnnotationGeometry moved = translated(arrowGeom(10.0, 20.0, 90.0, 60.0), 5.0, -3.0);
    REQUIRE(typeOf(moved) == AnnotationType::Arrow);
    const ArrowGeometry& arrow = std::get<ArrowGeometry>(moved);
    REQUIRE(arrow.tail.x == 15.0);
    REQUIRE(arrow.tail.y == 17.0);
    REQUIRE(arrow.head.x == 95.0);
    REQUIRE(arrow.head.y == 57.0);
}

// Neither has an area at all, so neither type can promise one. The predicate
// is about the TYPE, not the instance -- see the header.
TEST_CASE("neither a point nor an arrow has a well-defined area",
          "[core][AnnotationGeometry]")
{
    REQUIRE_FALSE(hasWellDefinedArea(pointGeom(1.0, 2.0)));
    REQUIRE_FALSE(hasWellDefinedArea(arrowGeom(1.0, 2.0, 3.0, 4.0)));
}

TEST_CASE("a text is a point of anchor with no extent", "[core][AnnotationGeometry][Text]")
{
    const AnnotationGeometry text = TextGeometry{PointF{5.0, 6.0}};
    REQUIRE(typeOf(text) == AnnotationType::Text);

    const Outline shape = outline(text);
    REQUIRE(shape.rings[0].size() == 1);
    CHECK(shape.rings[0][0].x == 5.0);
    CHECK(shape.rings[0][0].y == 6.0);
    CHECK_FALSE(shape.closed);

    const RectF box = boundingBox(text);
    CHECK(box.x == 5.0);
    CHECK(box.y == 6.0);
    CHECK(box.width == 0.0);
    CHECK(box.height == 0.0);

    const AnnotationGeometry moved = translated(text, 2.0, 3.0);
    REQUIRE(std::holds_alternative<TextGeometry>(moved));
    CHECK(std::get<TextGeometry>(moved).anchor.x == 7.0);
    CHECK(std::get<TextGeometry>(moved).anchor.y == 9.0);

    CHECK_FALSE(hasWellDefinedArea(text));
    CHECK(hitTest(text, PointF{5.5, 6.0}, 1.0));
    CHECK_FALSE(hitTest(text, PointF{8.0, 6.0}, 1.0));
}

TEST_CASE("a ruler is its two points, kept in the order drawn", "[core][AnnotationGeometry][Ruler]")
{
    const AnnotationGeometry ruler = RulerGeometry{PointF{90.0, 60.0}, PointF{10.0, 20.0}};
    REQUIRE(typeOf(ruler) == AnnotationType::Ruler);
    const Outline shape = outline(ruler);
    REQUIRE(shape.rings[0].size() == 2);
    CHECK(shape.rings[0][0].x == 90.0);
    CHECK(shape.rings[0][1].x == 10.0);
    CHECK_FALSE(shape.closed);
    CHECK_FALSE(hasWellDefinedArea(ruler));
    CHECK(hitTest(ruler, PointF{50.0, 40.0}, 1.0));
    CHECK_FALSE(hitTest(ruler, PointF{50.0, 10.0}, 1.0));

    const AnnotationGeometry moved = translated(ruler, 1.0, 2.0);
    REQUIRE(std::holds_alternative<RulerGeometry>(moved));
    CHECK(std::get<RulerGeometry>(moved).start.x == 91.0);
    CHECK(std::get<RulerGeometry>(moved).end.y == 22.0);
}

TEST_CASE("an angle is first, vertex, second, as an open path", "[core][AnnotationGeometry][Angle]")
{
    const AnnotationGeometry angle = AngleGeometry{PointF{10.0, 0.0}, PointF{0.0, 0.0}, PointF{0.0, 10.0}};
    REQUIRE(typeOf(angle) == AnnotationType::Angle);
    const Outline shape = outline(angle);
    REQUIRE(shape.rings[0].size() == 3);
    CHECK(shape.rings[0][0].x == 10.0);
    CHECK(shape.rings[0][1].x == 0.0);
    CHECK(shape.rings[0][2].y == 10.0);
    CHECK_FALSE(shape.closed);
    CHECK_FALSE(hasWellDefinedArea(angle));
    CHECK(hitTest(angle, PointF{5.0, 0.5}, 1.0));
    CHECK(hitTest(angle, PointF{0.5, 5.0}, 1.0));
    CHECK_FALSE(hitTest(angle, PointF{5.0, 5.0}, 1.0));

    const AnnotationGeometry moved = translated(angle, 1.0, 1.0);
    REQUIRE(std::holds_alternative<AngleGeometry>(moved));
    CHECK(std::get<AngleGeometry>(moved).first.x == 11.0);
    CHECK(std::get<AngleGeometry>(moved).vertex.x == 1.0);
    CHECK(std::get<AngleGeometry>(moved).second.y == 11.0);
}

namespace
{

/// A square ring, counter-clockwise, from its lowest corner.
Ring square(double x0, double y0, double side)
{
    return Ring{PointF{x0, y0}, PointF{x0 + side, y0}, PointF{x0 + side, y0 + side}, PointF{x0, y0 + side}};
}

/// A 10 x 10 square with a 2 x 2 hole in its middle.
RegionGeometry holed()
{
    return RegionGeometry{square(0.0, 0.0, 10.0), {square(4.0, 4.0, 2.0)}};
}

} // namespace

TEST_CASE("a region's hit test is even-odd over its rings", "[core][AnnotationGeometry][Region]")
{
    const AnnotationGeometry region = holed();
    CHECK(hitTest(region, PointF{1.0, 1.0}, 0.0));
    CHECK_FALSE(hitTest(region, PointF{5.0, 5.0}, 0.0));  // in the hole
    CHECK(hitTest(region, PointF{4.0, 5.0}, 0.0));        // on the hole's edge
    CHECK(hitTest(region, PointF{5.0, 5.0}, 1.0));        // within reach of the hole's edge
    CHECK_FALSE(hitTest(region, PointF{12.0, 5.0}, 1.0)); // outside altogether
}

TEST_CASE("hitTestOuter ignores holes", "[core][AnnotationGeometry][Region]")
{
    CHECK(hitTestOuter(holed(), PointF{5.0, 5.0}, 0.0));
    CHECK_FALSE(hitTestOuter(holed(), PointF{12.0, 5.0}, 1.0));

    const AnnotationGeometry polygon = PolygonGeometry{square(0.0, 0.0, 10.0), true};
    for (const PointF point : {PointF{5.0, 5.0}, PointF{10.5, 5.0}, PointF{20.0, 5.0}}) {
        CHECK(hitTestOuter(polygon, point, 1.0) == hitTest(polygon, point, 1.0));
    }
}

TEST_CASE("a region's bounding box, outline and translation cover every ring", "[core][AnnotationGeometry][Region]")
{
    const AnnotationGeometry region = holed();
    const RectF box = boundingBox(region);
    CHECK(box.x == 0.0);
    CHECK(box.y == 0.0);
    CHECK(box.width == 10.0);
    CHECK(box.height == 10.0);

    const Outline shape = outline(region);
    REQUIRE(shape.rings.size() == 2);
    CHECK(shape.closed);

    const AnnotationGeometry moved = translated(region, 1.0, 2.0);
    REQUIRE(std::holds_alternative<RegionGeometry>(moved));
    const RegionGeometry& movedRegion = std::get<RegionGeometry>(moved);
    CHECK(movedRegion.outer[0].x == 1.0);
    CHECK(movedRegion.outer[0].y == 2.0);
    REQUIRE(movedRegion.holes.size() == 1);
    CHECK(movedRegion.holes[0][0].x == 5.0);
    CHECK(movedRegion.holes[0][0].y == 6.0);
}

TEST_CASE("a region has no well-defined area by type", "[core][AnnotationGeometry][Region]")
{
    CHECK_FALSE(hasWellDefinedArea(holed()));
    CHECK(typeOf(holed()) == AnnotationType::Region);
}

TEST_CASE("normalizedRegion stores a hole-free ring set as a polygon", "[core][AnnotationGeometry][Region]")
{
    const AnnotationGeometry plain = normalizedRegion(square(0.0, 0.0, 10.0), {});
    REQUIRE(std::holds_alternative<PolygonGeometry>(plain));
    CHECK(std::get<PolygonGeometry>(plain).closed);
    CHECK(std::get<PolygonGeometry>(plain).vertices.size() == 4);

    const AnnotationGeometry region = normalizedRegion(square(0.0, 0.0, 10.0), {square(4.0, 4.0, 2.0)});
    REQUIRE(std::holds_alternative<RegionGeometry>(region));
    CHECK(std::get<RegionGeometry>(region).holes.size() == 1);
}

TEST_CASE("ringSetOf answers for a closed polygon and a region only", "[core][AnnotationGeometry][Region]")
{
    const std::optional<RingSet> polygon = ringSetOf(PolygonGeometry{square(0.0, 0.0, 10.0), true});
    REQUIRE(polygon.has_value());
    CHECK(polygon->outer.size() == 4);
    CHECK(polygon->holes.empty());

    const std::optional<RingSet> region = ringSetOf(holed());
    REQUIRE(region.has_value());
    CHECK(region->outer.size() == 4);
    CHECK(region->holes.size() == 1);

    CHECK_FALSE(ringSetOf(PolygonGeometry{square(0.0, 0.0, 10.0), false}).has_value());
    CHECK_FALSE(ringSetOf(ellipseGeom(0.0, 0.0, 10.0, 5.0)).has_value());
    CHECK_FALSE(ringSetOf(pointGeom(1.0, 2.0)).has_value());
}

TEST_CASE("sameRingSet is exact and order-sensitive", "[core][AnnotationGeometry][Region]")
{
    const RingSet base{square(0.0, 0.0, 10.0), {square(1.0, 1.0, 1.0), square(7.0, 7.0, 2.0)}};
    CHECK(sameRingSet(base, base));

    RingSet nudged = base;
    nudged.holes[1][2].x += 1e-9;
    CHECK_FALSE(sameRingSet(base, nudged));

    RingSet swapped = base;
    std::swap(swapped.holes[0], swapped.holes[1]);
    CHECK_FALSE(sameRingSet(base, swapped));

    CHECK_FALSE(sameRingSet(base, RingSet{base.outer, {base.holes[0]}}));
}

TEST_CASE("ringsNested wants every hole inside the outer ring and outside the other holes",
          "[core][AnnotationGeometry][Region]")
{
    const Ring outer = square(0.0, 0.0, 10.0);
    CHECK(ringsNested(outer, {}));
    CHECK(ringsNested(outer, {square(4.0, 4.0, 2.0)}));
    CHECK(ringsNested(outer, {square(1.0, 1.0, 1.0), square(7.0, 7.0, 2.0)}));
    CHECK_FALSE(ringsNested(outer, {square(20.0, 20.0, 2.0)}));

    // One hole inside another, whichever is listed first.
    CHECK_FALSE(ringsNested(outer, {square(2.0, 2.0, 6.0), square(4.0, 4.0, 2.0)}));
    CHECK_FALSE(ringsNested(outer, {square(4.0, 4.0, 2.0), square(2.0, 2.0, 6.0)}));

    // Runs along the outer's left edge without leaving it.
    CHECK(ringsNested(outer, {Ring{PointF{0.0, 5.0}, PointF{2.0, 5.0}, PointF{2.0, 7.0}, PointF{0.0, 7.0}}}));
    // Every vertex on the boundary: degenerate.
    CHECK_FALSE(ringsNested(outer, {Ring{PointF{0.0, 5.0}, PointF{5.0, 0.0}, PointF{10.0, 5.0}, PointF{5.0, 10.0}}}));
    // Touches the left edge at (0, 5) only.
    CHECK(ringsNested(outer, {Ring{PointF{0.0, 5.0}, PointF{2.0, 3.0}, PointF{4.0, 5.0}, PointF{2.0, 7.0}}}));
}

TEST_CASE("a hole leaving the outer ring through its own vertices is not nested, wherever it starts",
          "[core][AnnotationGeometry][Region]")
{
    // (10, 4) and (10, 6) lie on the outer's right edge; (12, 5) is outside.
    const Ring outer = square(0.0, 0.0, 10.0);
    CHECK_FALSE(ringsNested(outer, {Ring{PointF{8.0, 5.0}, PointF{10.0, 4.0}, PointF{12.0, 5.0}, PointF{10.0, 6.0}}}));
    CHECK_FALSE(ringsNested(outer, {Ring{PointF{12.0, 5.0}, PointF{10.0, 6.0}, PointF{8.0, 5.0}, PointF{10.0, 4.0}}}));
}

TEST_CASE("a hole edge cutting across a concave notch is not nested", "[core][AnnotationGeometry][Region]")
{
    // An L whose notch is x > 5, y > 5. (8, 5) and (5, 8) are on the notch's
    // two edges and (2, 2) is inside, so no vertex is outside -- but the edge
    // (8, 5)-(5, 8) runs through the notch, its midpoint at (6.5, 6.5).
    const Ring ell{PointF{0.0, 0.0}, PointF{10.0, 0.0}, PointF{10.0, 5.0},
                   PointF{5.0, 5.0}, PointF{5.0, 10.0}, PointF{0.0, 10.0}};
    CHECK_FALSE(ringsNested(ell, {Ring{PointF{8.0, 5.0}, PointF{5.0, 8.0}, PointF{2.0, 2.0}}}));
    // The same two boundary vertices joined through the inside are fine.
    CHECK(ringsNested(ell, {Ring{PointF{8.0, 5.0}, PointF{4.0, 4.0}, PointF{5.0, 8.0}, PointF{2.0, 2.0}}}));
}

TEST_CASE("a hole covering a notch through the outer ring's own vertices is not nested",
          "[core][AnnotationGeometry][Region]")
{
    // The hole's edge y = 5 leaves the outer ring at its vertex (7, 5) and
    // returns at (3, 5). Every hole vertex is strictly inside, but the notch's
    // apex (5, 3) is strictly inside the hole.
    const Ring notched{PointF{0.0, 0.0}, PointF{10.0, 0.0}, PointF{10.0, 10.0}, PointF{6.0, 10.0}, PointF{7.0, 5.0},
                       PointF{5.0, 3.0}, PointF{3.0, 5.0}, PointF{4.0, 10.0}, PointF{0.0, 10.0}};
    CHECK_FALSE(ringsNested(notched, {Ring{PointF{1.0, 1.0}, PointF{9.0, 1.0}, PointF{9.0, 5.0}, PointF{1.0, 5.0}}}));
    // Ending at the apex, the hole only touches it.
    CHECK(ringsNested(notched, {Ring{PointF{1.0, 1.0}, PointF{9.0, 1.0}, PointF{9.0, 3.0}, PointF{1.0, 3.0}}}));
}

TEST_CASE("a hole inscribed in another is not nested, holes that touch are", "[core][AnnotationGeometry][Region]")
{
    const Ring outer = square(0.0, 0.0, 10.0);
    // Every vertex of the diamond is on the square's boundary, so no vertex of
    // either is strictly inside the other; the diamond's edges are.
    const Ring diamond{PointF{2.0, 5.0}, PointF{5.0, 2.0}, PointF{8.0, 5.0}, PointF{5.0, 8.0}};
    CHECK_FALSE(ringsNested(outer, {square(2.0, 2.0, 6.0), diamond}));
    CHECK_FALSE(ringsNested(outer, {diamond, square(2.0, 2.0, 6.0)}));

    CHECK(ringsNested(outer, {square(2.0, 2.0, 2.0), square(4.0, 4.0, 2.0)}));
}

// Rings with a box of no width or no height, and boxes that share only a line: the cases where a box test that used
// the wrong comparison would skip a hole it must look at, or refuse one it must not.
TEST_CASE("ringsNested answers for holes whose boxes are lines or meet in one", "[core][AnnotationGeometry][Region]")
{
    const Ring outer = square(0.0, 0.0, 10.0);
    const auto line = [](double x) { return Ring{PointF{x, 4.0}, PointF{x, 5.0}, PointF{x, 6.0}}; };
    CHECK(ringsNested(outer, {line(5.0)}));
    CHECK_FALSE(ringsNested(outer, {line(12.0)}));
    // On the outer ring's edge, with no vertex inside it.
    CHECK_FALSE(ringsNested(outer, {line(10.0)}));

    // Inside another hole, and on its edge, whichever is listed first.
    const Ring block = square(3.0, 3.0, 4.0);
    CHECK_FALSE(ringsNested(outer, {block, line(5.0)}));
    CHECK_FALSE(ringsNested(outer, {line(5.0), block}));
    CHECK(ringsNested(outer, {block, line(7.0)}));
    CHECK(ringsNested(outer, {line(7.0), block}));

    // Two holes side by side along a whole edge, across and up.
    CHECK(ringsNested(outer, {square(2.0, 2.0, 2.0), square(4.0, 2.0, 2.0)}));
    CHECK(ringsNested(outer, {square(2.0, 4.0, 2.0), square(2.0, 2.0, 2.0)}));
}

TEST_CASE("a path is hit up to the tolerance outside its box", "[core][AnnotationGeometry]")
{
    const PolygonGeometry path{{PointF{0.0, 0.0}, PointF{10.0, 0.0}, PointF{10.0, 10.0}}, false};
    CHECK(hitTest(path, PointF{5.0, -2.0}, 2.0));
    CHECK(hitTest(path, PointF{12.0, 5.0}, 2.0));
    CHECK(hitTest(path, PointF{-2.0, 0.0}, 2.0));
    CHECK_FALSE(hitTest(path, PointF{5.0, -2.5}, 2.0));
    CHECK_FALSE(hitTest(path, PointF{12.5, 5.0}, 2.0));
    // Inside the box grown by the tolerance, but farther than it from the corner.
    CHECK_FALSE(hitTest(path, PointF{-1.5, -1.5}, 2.0));
}

TEST_CASE("outline drops consecutive duplicates in every ring", "[core][AnnotationGeometry][Region]")
{
    RegionGeometry region = holed();
    region.holes[0].insert(region.holes[0].begin() + 1, region.holes[0][1]);
    REQUIRE(region.holes[0].size() == 5);
    const Outline shape = outline(region);
    REQUIRE(shape.rings.size() == 2);
    CHECK(shape.rings[1].size() == 4);
}
