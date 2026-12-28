#include <catch2/catch_test_macros.hpp>

#include "slideio/viewer/core/AnnotationMeasurement.h"
#include "slideio/viewer/core/AnnotationRegion.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <vector>

using namespace slideio::viewer::core;

namespace
{

constexpr double kPi = 3.14159265358979323846;

// Vertices at (0,0) (10,0) (10,10) (0,10), closed.
PolygonGeometry square()
{
    return PolygonGeometry{{PointF{0.0, 0.0}, PointF{10.0, 0.0}, PointF{10.0, 10.0},
                            PointF{0.0, 10.0}},
                           true};
}

// The axis-parallel square of `side` whose lowest corner is (x, y), closed.
PolygonGeometry square(double x, double y, double side)
{
    return PolygonGeometry{{PointF{x, y}, PointF{x + side, y}, PointF{x + side, y + side}, PointF{x, y + side}},
                           true};
}

RingSet solid(const PolygonGeometry& poly)
{
    return RingSet{poly.vertices, {}};
}

// Absolute area of the closed ring.
double shoelace(const Ring& ring)
{
    double twice = 0.0;
    const std::size_t count = ring.size();
    for (std::size_t i = 0; i < count; ++i) {
        const PointF& a = ring[i];
        const PointF& b = ring[(i + 1) % count];
        twice += a.x * b.y - b.x * a.y;
    }
    return std::abs(twice) / 2.0;
}

PolygonGeometry disc(PointF centre, double radius)
{
    return capsule(centre, centre, radius);
}

bool contains(const PolygonGeometry& poly, PointF point)
{
    return hitTest(AnnotationGeometry{poly}, point, 0.0);
}

bool contains(const RingSet& rings, PointF point)
{
    return hitTest(normalizedRegion(rings.outer, rings.holes), point, 0.0);
}

bool hasVertex(const Ring& ring, PointF point)
{
    for (const PointF& v : ring) {
        if (v.x == point.x && v.y == point.y) {
            return true;
        }
    }
    return false;
}

void requireRefusal(const RegionEdit& edit, RegionRefusal refusal)
{
    REQUIRE(edit.refusal == refusal);
    REQUIRE_FALSE(edit.rings.has_value());
}

void requireAccepted(const RegionEdit& edit, std::size_t holes)
{
    REQUIRE(edit.refusal == RegionRefusal::None);
    REQUIRE(edit.rings.has_value());
    REQUIRE(edit.rings->holes.size() == holes);
}

// The area as the panel reports it, which must not be withheld.
void requireMeasuredArea(const RingSet& rings, double expected)
{
    const ShapeMetrics metrics = measure(normalizedRegion(rings.outer, rings.holes), PixelSize{1.0, 1.0});
    REQUIRE_FALSE(metrics.selfIntersecting);
    REQUIRE(metrics.area.has_value());
    REQUIRE(std::abs(*metrics.area - expected) < 1e-6);
}

// Encloses two parts that meet at (10,2), in the middle of its edge from (2,2) to (18,2). Each has area 56.
PolygonGeometry touchingItself()
{
    return PolygonGeometry{{PointF{2, 2}, PointF{18, 2}, PointF{18, 10}, PointF{12, 10}, PointF{10, 2}, PointF{8, 10},
                            PointF{2, 10}},
                           true};
}

} // namespace

TEST_CASE("capsule has 34 vertices between distinct points and 32 at one point",
          "[core][AnnotationRegion]")
{
    REQUIRE(capsule({0, 0}, {10, 0}, 2).vertices.size() == 34);
    REQUIRE(capsule({5, 5}, {5, 5}, 2).vertices.size() == 32);
    REQUIRE(capsule({0, 0}, {10, 0}, 2).closed);
    REQUIRE(capsule({5, 5}, {5, 5}, 2).closed);
}

TEST_CASE("capsule contains its axis and excludes a point just outside", "[core][AnnotationRegion]")
{
    const PolygonGeometry c = capsule({0, 0}, {10, 0}, 2);
    REQUIRE(contains(c, {5, 0}));
    REQUIRE(contains(c, {0, 0}));
    REQUIRE(contains(c, {10, 0}));
    REQUIRE_FALSE(contains(c, {5, 2.05}));
    REQUIRE_FALSE(contains(c, {-2.05, 0}));
    REQUIRE_FALSE(contains(c, {12.05, 0}));
}

TEST_CASE("capsule is deterministic", "[core][AnnotationRegion]")
{
    const PolygonGeometry a = capsule({1.25, -3.5}, {17.0, 9.75}, 4.5);
    const PolygonGeometry b = capsule({1.25, -3.5}, {17.0, 9.75}, 4.5);
    REQUIRE(a.vertices.size() == b.vertices.size());
    for (std::size_t i = 0; i < a.vertices.size(); ++i) {
        REQUIRE(a.vertices[i].x == b.vertices[i].x);
        REQUIRE(a.vertices[i].y == b.vertices[i].y);
    }
}

TEST_CASE("regionUnion of an empty base is the stamp", "[core][AnnotationRegion]")
{
    const PolygonGeometry stamp = capsule({1, 2}, {9, 4}, 3);
    const RegionEdit edit = regionUnion(RingSet{}, stamp);
    REQUIRE(edit.refusal == RegionRefusal::None);
    REQUIRE(edit.rings.has_value());
    REQUIRE(edit.rings->outer.size() == stamp.vertices.size());
    for (std::size_t i = 0; i < stamp.vertices.size(); ++i) {
        REQUIRE(edit.rings->outer[i].x == stamp.vertices[i].x);
        REQUIRE(edit.rings->outer[i].y == stamp.vertices[i].y);
    }
}

TEST_CASE("regionUnion of two overlapping discs is one ring", "[core][AnnotationRegion]")
{
    const RegionEdit edit = regionUnion(solid(disc({0, 0}, 5)), disc({4, 0}, 5));
    REQUIRE(edit.refusal == RegionRefusal::None);
    REQUIRE(edit.rings.has_value());

    // Lens of two r=5 discs d=4 apart: 2 r^2 acos(d / 2r) - (d / 2) sqrt(4 r^2 - d^2).
    const double lens = 50.0 * std::acos(0.4) - 2.0 * std::sqrt(84.0);
    // The stamps are 32-gons, whose area is 16 r^2 sin(pi / 16) rather than pi r^2; the lens scales with them.
    const double ratio = 16.0 * std::sin(kPi / 16.0) / kPi;
    const double expected = (2.0 * kPi * 25.0 - lens) * ratio;
    REQUIRE(std::abs(shoelace(edit.rings->outer) - expected) < 0.01 * expected);
}

TEST_CASE("regionUnion of disjoint discs is WouldSplit", "[core][AnnotationRegion]")
{
    requireRefusal(regionUnion(solid(disc({0, 0}, 2)), disc({10, 0}, 2)), RegionRefusal::WouldSplit);
}

TEST_CASE("regionUnion closing a C makes one outer ring and one hole", "[core][AnnotationRegion]")
{
    // The 0..10 square with a 4-wide channel (y 3..7) cut in from the right edge.
    const PolygonGeometry c{{PointF{0, 0}, PointF{10, 0}, PointF{10, 3}, PointF{3, 3}, PointF{3, 7},
                             PointF{10, 7}, PointF{10, 10}, PointF{0, 10}},
                            true};
    const RegionEdit edit = regionUnion(solid(c), capsule({10, 2}, {10, 8}, 1));
    requireAccepted(edit, 1);
    // The C is 100 - 28. The capsule adds its half right of x = 10, (12 + pi) / 2, and the 1 x 4 of the channel
    // it covers left of it.
    const double expected = 72.0 + (12.0 + kPi) / 2.0 + 4.0;
    const double area = shoelace(edit.rings->outer) - shoelace(edit.rings->holes.front());
    REQUIRE(std::abs(area - expected) < 0.01 * expected);
}

TEST_CASE("regionUnion of a stamp inside the base is NoChange", "[core][AnnotationRegion]")
{
    requireRefusal(regionUnion(solid(square()), disc({5, 5}, 2)), RegionRefusal::NoChange);
}

TEST_CASE("regionDifference notches a square edge", "[core][AnnotationRegion]")
{
    const RegionEdit edit = regionDifference(solid(square()), disc({10, 5}, 2));
    REQUIRE(edit.refusal == RegionRefusal::None);
    REQUIRE(edit.rings.has_value());
    const double expected = 100.0 - kPi * 4.0 / 2.0; // square less half a disc of r=2
    REQUIRE(std::abs(shoelace(edit.rings->outer) - expected) < 0.01 * expected);
}

TEST_CASE("regionDifference wholly inside makes a hole", "[core][AnnotationRegion]")
{
    const RegionEdit edit = regionDifference(solid(square()), disc({5, 5}, 2));
    requireAccepted(edit, 1);
    REQUIRE(std::abs(shoelace(edit.rings->outer) - 100.0) < 1e-6);
    const double expected = kPi * 4.0;
    REQUIRE(std::abs(shoelace(edit.rings->holes.front()) - expected) < 0.01 * expected);
}

TEST_CASE("erasing from a hole out through the edge leaves no hole", "[core][AnnotationRegion]")
{
    const RingSet base{square().vertices, {disc({5, 5}, 2).vertices}};
    const RegionEdit edit = regionDifference(base, capsule({5, 5}, {12, 5}, 1));
    requireAccepted(edit, 0);
    // The channel is the strip x 5..10, y 4..6, area 10, less what the r = 2 disc already removed: the integral of
    // sqrt(4 - y^2) over y -1..1, which is sqrt(3) + 2 pi / 3 = 3.8264. So 100 - 4 pi - 6.1736.
    constexpr double kExpected = 81.2601;
    REQUIRE(std::abs(shoelace(edit.rings->outer) - kExpected) < 0.01 * kExpected);
}

// An island inside a hole is a second piece.
TEST_CASE("a stamp inside a hole that does not reach its edge is WouldSplit", "[core][AnnotationRegion]")
{
    const RingSet base{square().vertices, {square(3, 3, 4).vertices}};
    requireRefusal(regionUnion(base, disc({5, 5}, 0.5)), RegionRefusal::WouldSplit);
}

// Joined to the region at one point only, which Clipper may return as a pinched hole.
TEST_CASE("an island touching its hole's corner is WouldSplit", "[core][AnnotationRegion]")
{
    const RingSet base{square().vertices, {square(3, 3, 4).vertices}};
    const PolygonGeometry island{{PointF{3, 3}, PointF{5, 4}, PointF{4, 5}}, true};
    requireRefusal(regionUnion(base, island), RegionRefusal::WouldSplit);
}

TEST_CASE("filling a hole exactly removes it", "[core][AnnotationRegion]")
{
    const RingSet base{square().vertices, {disc({5, 5}, 2).vertices}};
    const RegionEdit edit = regionUnion(base, disc({5, 5}, 2.5));
    requireAccepted(edit, 0);
    REQUIRE(std::abs(shoelace(edit.rings->outer) - 100.0) < 1e-6);
}

TEST_CASE("NoChange compares holes in any order", "[core][AnnotationRegion]")
{
    const Ring low = square(1, 1, 1).vertices;
    const Ring high = square(7, 7, 1).vertices;
    requireRefusal(regionUnion(RingSet{square().vertices, {low, high}}, disc({5, 5}, 0.5)), RegionRefusal::NoChange);
    requireRefusal(regionUnion(RingSet{square().vertices, {high, low}}, disc({5, 5}, 0.5)), RegionRefusal::NoChange);
}

TEST_CASE("a changed hole is not NoChange", "[core][AnnotationRegion]")
{
    const RingSet base{square().vertices, {square(1, 1, 1).vertices, square(7, 7, 1).vertices}};
    const RegionEdit edit = regionDifference(base, square(7, 7, 2));
    requireAccepted(edit, 2);
    requireMeasuredArea(*edit.rings, 95.0);
}

// The diamond's left corner lies on the square's left edge. Clipper may return that as one ring passing through
// (0,5) twice, or as a separate hole; both must come out the same.
TEST_CASE("a hole touching the outer ring at one vertex is accepted, however Clipper returns it",
          "[core][AnnotationRegion]")
{
    const PolygonGeometry diamond{{PointF{0, 5}, PointF{2, 3}, PointF{4, 5}, PointF{2, 7}}, true};
    const RegionEdit edit = regionDifference(solid(square()), diamond);
    requireAccepted(edit, 1);
    REQUIRE(edit.rings->holes.front().size() == 4);
    REQUIRE(hasVertex(edit.rings->holes.front(), {0, 5}));
    requireMeasuredArea(*edit.rings, 92.0);

    // And it stays editable: a stamp that changes nothing says so.
    requireRefusal(regionUnion(*edit.rings, disc({7, 5}, 1)), RegionRefusal::NoChange);
}

// A 3x3 block of unit cells less its corner cell; removing the middle cell touches that notch at (2,2). This is
// what a wand's pixel staircases produce.
TEST_CASE("a hole opened at a notch corner is accepted", "[core][AnnotationRegion]")
{
    const RingSet base{{PointF{0, 0}, PointF{3, 0}, PointF{3, 2}, PointF{2, 2}, PointF{2, 3}, PointF{0, 3}}, {}};
    const RegionEdit edit = regionDifference(base, square(1, 1, 1));
    requireAccepted(edit, 1);
    REQUIRE(hasVertex(edit.rings->holes.front(), {2, 2}));
    requireMeasuredArea(*edit.rings, 7.0);
}

// Every corner of the middle hole is shared with a neighbour, so no vertex of it is free of a touch.
TEST_CASE("holes chained corner to corner are all accepted", "[core][AnnotationRegion]")
{
    RingSet rings = solid(square());
    for (const PolygonGeometry& cell : {square(4, 4, 1), square(3, 3, 1), square(5, 3, 1), square(5, 5, 1),
                                        square(3, 5, 1)}) {
        const RegionEdit edit = regionDifference(rings, cell);
        requireAccepted(edit, rings.holes.size() + 1);
        rings = *edit.rings;
    }
    requireMeasuredArea(rings, 95.0);
}

// Clipper returns these two cases, unlike the ones above, as a single ring passing through the touching point twice.
TEST_CASE("an outer ring pinched around a hole is taken apart", "[core][AnnotationRegion]")
{
    // The hole at (3,1) and the corner cut out at (4,0) touch at (4,1). The third cut is elsewhere.
    RingSet rings = solid(square(0, 0, 5));
    for (const PolygonGeometry& cell : {square(3, 1, 1), square(4, 0, 1), square(0, 4, 1)}) {
        const RegionEdit edit = regionDifference(rings, cell);
        requireAccepted(edit, 1);
        rings = *edit.rings;
    }
    REQUIRE(rings.holes.front().size() == 4);
    REQUIRE(hasVertex(rings.holes.front(), {4, 1}));
    REQUIRE(hasVertex(rings.outer, {4, 1}));
    requireMeasuredArea(rings, 22.0);
}

TEST_CASE("a pinched hole is taken apart into two", "[core][AnnotationRegion]")
{
    // An L-shaped hole of three cells; filling its corner leaves two that touch at (3,2).
    RingSet rings = solid(square(0, 0, 5));
    for (const PolygonGeometry& cell : {square(2, 1, 1), square(3, 1, 1), square(2, 2, 1)}) {
        const RegionEdit edit = regionDifference(rings, cell);
        requireAccepted(edit, 1);
        rings = *edit.rings;
    }
    const RegionEdit edit = regionUnion(rings, square(2, 1, 1));
    requireAccepted(edit, 2);
    REQUIRE(hasVertex(edit.rings->holes[0], {3, 2}));
    REQUIRE(hasVertex(edit.rings->holes[1], {3, 2}));
    requireMeasuredArea(*edit.rings, 23.0);
}

// Seven of the eight cells around (2,3) are erased, leaving it joined to the rest at the point (3,4) only. Clipper
// returns one hole passing through that point twice, with the island's outline as a loop inside the other.
TEST_CASE("a pinched hole around an island is WouldSplit", "[core][AnnotationRegion]")
{
    RingSet rings = solid(square(0, 0, 6));
    for (const PolygonGeometry& cell : {square(1, 2, 1), square(1, 3, 1), square(1, 4, 1), square(2, 2, 1),
                                        square(2, 4, 1), square(3, 2, 1)}) {
        const RegionEdit edit = regionDifference(rings, cell);
        REQUIRE(edit.refusal == RegionRefusal::None);
        rings = *edit.rings;
    }
    requireRefusal(regionDifference(rings, square(3, 3, 1)), RegionRefusal::WouldSplit);
}

// Erasing six cells and a triangle leaves the triangle (4,1) (4,2) (4.67,2) inside the hole, joined to the rest at
// (4,1) only. Clipper returns one hole passing through that point twice, one loop inside the other.
TEST_CASE("a pinched hole whose loops are one inside the other is WouldSplit", "[core][AnnotationRegion]")
{
    const RingSet base{square(0, 0, 8).vertices,
                       {Ring{PointF{1, 1}, PointF{4, 1}, PointF{4, 2}, PointF{6, 2}, PointF{6, 4}, PointF{1, 4}}}};
    const PolygonGeometry triangle{{PointF{4, 1}, PointF{6, 2}, PointF{6, 4}}, true};
    requireRefusal(regionDifference(base, triangle), RegionRefusal::WouldSplit);
}

// Clipper returns the hole as one ring with (10,2) in only one of the two places it passes through.
TEST_CASE("a hole touching itself in the middle of an edge becomes two", "[core][AnnotationRegion]")
{
    const RegionEdit edit = regionDifference(solid(square(0, 0, 20)), touchingItself());
    requireAccepted(edit, 2);
    REQUIRE(hasVertex(edit.rings->holes[0], {10, 2}));
    REQUIRE(hasVertex(edit.rings->holes[1], {10, 2}));
    requireMeasuredArea(*edit.rings, 288.0);

    requireRefusal(regionDifference(*edit.rings, disc({50, 50}, 2)), RegionRefusal::NoChange);
    const RegionEdit further = regionDifference(*edit.rings, square(16, 16, 1));
    requireAccepted(further, 3);
    requireMeasuredArea(*further.rings, 287.0);
}

TEST_CASE("a hole touching itself mid-edge is accepted while another touches the outer ring",
          "[core][AnnotationRegion]")
{
    const Ring diamond{PointF{0, 15}, PointF{1, 14}, PointF{2, 15}, PointF{1, 16}};
    const RegionEdit edit = regionDifference(RingSet{square(0, 0, 20).vertices, {diamond}}, touchingItself());
    requireAccepted(edit, 3);
    requireMeasuredArea(*edit.rings, 286.0);

    const RegionEdit further = regionDifference(*edit.rings, square(16, 16, 1));
    requireAccepted(further, 4);
    requireMeasuredArea(*further.rings, 285.0);
}

// Two touches on one edge, met in either direction, come out in order along it.
TEST_CASE("a hole touching one of its edges twice becomes three", "[core][AnnotationRegion]")
{
    PolygonGeometry comb{{PointF{2, 2}, PointF{18, 2}, PointF{18, 10}, PointF{14, 10}, PointF{13, 2}, PointF{12, 10},
                          PointF{8, 10}, PointF{7, 2}, PointF{6, 10}, PointF{2, 10}},
                         true};
    for (int direction = 0; direction < 2; ++direction) {
        const RegionEdit edit = regionDifference(solid(square(0, 0, 20)), comb);
        requireAccepted(edit, 3);
        requireMeasuredArea(*edit.rings, 288.0); // 400 less 16 x 8, plus two 2 x 8 / 2 teeth
        std::reverse(comb.vertices.begin(), comb.vertices.end());
    }
}

// The added triangle's tip closes the C against the middle of its upper arm.
TEST_CASE("an outer ring touching itself in the middle of an edge encloses a hole", "[core][AnnotationRegion]")
{
    const RingSet c = solid(PolygonGeometry{{PointF{0, 0}, PointF{20, 0}, PointF{20, 4}, PointF{4, 4}, PointF{4, 16},
                                             PointF{20, 16}, PointF{20, 20}, PointF{0, 20}},
                                            true});
    const RegionEdit edit = regionUnion(c, PolygonGeometry{{PointF{14, 4}, PointF{18, 4}, PointF{16, 16}}, true});
    requireAccepted(edit, 1);
    REQUIRE(hasVertex(edit.rings->holes.front(), {16, 16}));
    requireMeasuredArea(*edit.rings, 232.0);

    const RegionEdit further = regionDifference(*edit.rings, square(1, 1, 1));
    requireAccepted(further, 2);
    requireMeasuredArea(*further.rings, 231.0);
}

// The wedge's tip reaches the middle of the far edge: the parts above and below it meet at that point only.
TEST_CASE("a cut reaching the middle of the far edge is WouldSplit", "[core][AnnotationRegion]")
{
    const PolygonGeometry wedge{{PointF{0, 5}, PointF{20, 7}, PointF{0, 1}}, true};
    requireRefusal(regionDifference(solid(square(0, 0, 20)), wedge), RegionRefusal::WouldSplit);
}

// The three cells leave a hole at (2,1) that touches the outer ring at (2,1) and (3,1): the part above it hangs on by
// two points. Accepting that made a shape that refused every later stamp, even one that missed it.
TEST_CASE("a hole touching the outer ring at two points is WouldSplit", "[core][AnnotationRegion]")
{
    const std::vector<PolygonGeometry> cells{square(2, 1, 1), square(3, 0, 1), square(1, 0, 1)};
    for (const std::vector<std::size_t>& order : std::vector<std::vector<std::size_t>>{
             {0, 1, 2}, {0, 2, 1}, {1, 0, 2}, {1, 2, 0}, {2, 0, 1}, {2, 1, 0}}) {
        RingSet rings = solid(square(0, 0, 4));
        for (std::size_t i = 0; i < 2; ++i) {
            const RegionEdit edit = regionDifference(rings, cells[order[i]]);
            REQUIRE(edit.refusal == RegionRefusal::None);
            rings = *edit.rings;
        }
        requireRefusal(regionDifference(rings, cells[order[2]]), RegionRefusal::WouldSplit);
    }
}

// What is accepted must stay editable: a hole touching at one point.
TEST_CASE("a region with a touching hole takes further stamps", "[core][AnnotationRegion]")
{
    const PolygonGeometry diamond{{PointF{0, 5}, PointF{2, 3}, PointF{4, 5}, PointF{2, 7}}, true};
    const RegionEdit edit = regionDifference(solid(square()), diamond);
    requireAccepted(edit, 1);

    requireRefusal(regionDifference(*edit.rings, disc({50, 50}, 2)), RegionRefusal::NoChange);
    const RegionEdit notched = regionDifference(*edit.rings, square(9, 9, 1));
    requireAccepted(notched, 1);
    requireMeasuredArea(*notched.rings, 91.0);
}

// The first hole touches the left edge. The second touches the bottom edge and the first hole, which cuts the lower
// left corner off.
TEST_CASE("two holes closing a chain with the outer ring are WouldSplit", "[core][AnnotationRegion]")
{
    const Ring first{PointF{0, 5}, PointF{2, 3}, PointF{4, 5}, PointF{2, 7}};
    const PolygonGeometry second{{PointF{4, 5}, PointF{6, 0}, PointF{7, 5}}, true};
    requireRefusal(regionDifference(RingSet{square().vertices, {first}}, second), RegionRefusal::WouldSplit);
}

TEST_CASE("two holes each touching the outer ring once are accepted", "[core][AnnotationRegion]")
{
    const Ring first{PointF{0, 5}, PointF{2, 3}, PointF{4, 5}, PointF{2, 7}};
    const PolygonGeometry second{{PointF{5, 4}, PointF{6, 0}, PointF{7, 5}}, true};
    const RegionEdit edit = regionDifference(RingSet{square().vertices, {first}}, second);
    requireAccepted(edit, 2);
    requireMeasuredArea(*edit.rings, 87.5);
    requireRefusal(regionDifference(*edit.rings, disc({50, 50}, 2)), RegionRefusal::NoChange);
}

// Three rings through one point touch pairwise three times, but there is still only one way round.
TEST_CASE("two holes touching the outer ring at the same point are accepted", "[core][AnnotationRegion]")
{
    const Ring first{PointF{0, 5}, PointF{3, 1}, PointF{4, 3}};
    const PolygonGeometry second{{PointF{0, 5}, PointF{4, 7}, PointF{3, 9}}, true};
    const RegionEdit edit = regionDifference(RingSet{square().vertices, {first}}, second);
    requireAccepted(edit, 2);
    requireMeasuredArea(*edit.rings, 90.0);
    requireRefusal(regionDifference(*edit.rings, disc({50, 50}, 2)), RegionRefusal::NoChange);
}

// The cell at (3,4) hangs on by two points, although Clipper reads the result back as the same rings.
TEST_CASE("a cell joined only at its corners is WouldSplit", "[core][AnnotationRegion]")
{
    RingSet rings = solid(square(0, 0, 5));
    for (const PolygonGeometry& cell : {square(3, 3, 1), square(2, 4, 1)}) {
        const RegionEdit edit = regionDifference(rings, cell);
        requireAccepted(edit, 1);
        rings = *edit.rings;
    }
    requireRefusal(regionDifference(rings, square(4, 4, 1)), RegionRefusal::WouldSplit);
}

TEST_CASE("two lobes joined at a point stay WouldSplit", "[core][AnnotationRegion]")
{
    requireRefusal(regionUnion(solid(square(0, 0, 4)), square(4, 4, 4)), RegionRefusal::WouldSplit);
}

TEST_CASE("regionDifference across the middle is WouldSplit", "[core][AnnotationRegion]")
{
    requireRefusal(regionDifference(solid(square()), capsule({-1, 5}, {11, 5}, 1)), RegionRefusal::WouldSplit);
}

TEST_CASE("regionDifference covering the base is WouldEmpty", "[core][AnnotationRegion]")
{
    requireRefusal(regionDifference(solid(square()), disc({5, 5}, 20)), RegionRefusal::WouldEmpty);
}

TEST_CASE("regionDifference missing the base is NoChange", "[core][AnnotationRegion]")
{
    requireRefusal(regionDifference(solid(square()), disc({50, 50}, 2)), RegionRefusal::NoChange);
}

TEST_CASE("regionDifference with an empty base is NoChange", "[core][AnnotationRegion]")
{
    requireRefusal(regionDifference(RingSet{}, disc({5, 5}, 2)), RegionRefusal::NoChange);
}

// Every polygon saved before 2026-10-17 carries a duplicate vertex, and traced shapes carry collinear
// ones. A stamp that never touched such a shape must still be a no-op.
TEST_CASE("a miss is NoChange for a ring with duplicate and collinear vertices", "[core][AnnotationRegion]")
{
    const PolygonGeometry base{{PointF{0, 0}, PointF{5, 0}, PointF{10, 0}, PointF{10, 10}, PointF{10, 10},
                                PointF{0, 10}, PointF{0, 0}},
                               true};
    requireRefusal(regionDifference(solid(base), disc({50, 50}, 2)), RegionRefusal::NoChange);
    requireRefusal(regionUnion(solid(base), disc({5, 5}, 2)), RegionRefusal::NoChange);
}

TEST_CASE("edits keep untouched vertices exactly", "[core][AnnotationRegion]")
{
    // An irregular 40-gon with coordinates at 3 decimals, none of them multiples of 1/1024.
    PolygonGeometry base{{}, true};
    for (int i = 0; i < 40; ++i) {
        const double angle = 2.0 * kPi * i / 40.0;
        const double radius = 1000.0 + 37.0 * (i % 3) + 11.0 * (i % 7);
        base.vertices.push_back(PointF{std::round((12345.0 + radius * std::cos(angle)) * 1000.0) / 1000.0,
                                       std::round((6789.0 + radius * std::sin(angle)) * 1000.0) / 1000.0});
    }

    const PointF a = base.vertices[5];
    const PointF b = base.vertices[6];
    const PointF centre{(a.x + b.x) / 2.0, (a.y + b.y) / 2.0};
    constexpr double kRadius = 40.0;
    const RegionEdit edit = regionDifference(solid(base), disc(centre, kRadius));
    REQUIRE(edit.refusal == RegionRefusal::None);
    REQUIRE(edit.rings.has_value());
    REQUIRE(shoelace(edit.rings->outer) < shoelace(base.vertices));

    int untouched = 0;
    for (const PointF& v : base.vertices) {
        if (std::hypot(v.x - centre.x, v.y - centre.y) > kRadius) {
            REQUIRE(hasVertex(edit.rings->outer, v));
            ++untouched;
        }
    }
    REQUIRE(untouched >= 38);
}

TEST_CASE("EvenOdd keeps a bow-tie's interior", "[core][AnnotationRegion]")
{
    // Two triangular lobes of area 25 meeting at (5,5).
    const PolygonGeometry bowTie{{PointF{0, 0}, PointF{10, 10}, PointF{10, 0}, PointF{0, 10}}, true};

    const RegionEdit bridged = regionUnion(solid(bowTie), disc({5, 5}, 1));
    REQUIRE(bridged.refusal == RegionRefusal::None);
    REQUIRE(bridged.rings.has_value());
    REQUIRE(shoelace(bridged.rings->outer) >= 50.0);
    REQUIRE(shoelace(bridged.rings->outer) <= 50.0 + kPi);
    REQUIRE_FALSE(isSelfIntersecting(outline(normalizedRegion(bridged.rings->outer, bridged.rings->holes))));
    REQUIRE_FALSE(contains(*bridged.rings, {5, 9}));
    REQUIRE_FALSE(contains(*bridged.rings, {5, 1}));

    requireRefusal(regionUnion(solid(bowTie), disc({1, 5}, 0.5)), RegionRefusal::WouldSplit);
}

// A pentagram's centre is wound twice: empty under even-odd, leaving five separate points, and filled under
// non-zero, which would give one ten-vertex ring. A bow-tie cannot tell the two rules apart.
TEST_CASE("a pentagram's centre is empty", "[core][AnnotationRegion]")
{
    PolygonGeometry star{{}, true};
    for (int i = 0; i < 5; ++i) {
        const double angle = 2.0 * kPi * (2 * i) / 5.0;
        star.vertices.push_back(PointF{100.0 * std::cos(angle), 100.0 * std::sin(angle)});
    }
    requireRefusal(regionDifference(solid(star), disc({500, 500}, 2)), RegionRefusal::WouldSplit);
}

TEST_CASE("unusable coordinates leave the base alone", "[core][AnnotationRegion]")
{
    for (const double bad : {std::numeric_limits<double>::quiet_NaN(),
                             std::numeric_limits<double>::infinity(), 1e13, -1e13}) {
        const PolygonGeometry broken{{PointF{0, 0}, PointF{bad, 0}, PointF{5, 5}}, true};
        requireRefusal(regionUnion(solid(square()), broken), RegionRefusal::NoChange);
        requireRefusal(regionDifference(solid(square()), broken), RegionRefusal::NoChange);
        requireRefusal(regionUnion(solid(broken), square()), RegionRefusal::NoChange);
        requireRefusal(regionDifference(solid(broken), square()), RegionRefusal::NoChange);
        requireRefusal(regionUnion(RingSet{}, broken), RegionRefusal::NoChange);
        requireRefusal(regionUnion(RingSet{square().vertices, {broken.vertices}}, square()),
                       RegionRefusal::NoChange);
    }
}

// A cut reaching exactly to the far edge leaves two parts joined at one point: not a simple ring.
TEST_CASE("a result pinched to a point is WouldSplit", "[core][AnnotationRegion]")
{
    const PolygonGeometry wedge{{PointF{4, -1}, PointF{6, -1}, PointF{5, 10}}, true};
    requireRefusal(regionDifference(solid(square()), wedge), RegionRefusal::WouldSplit);
}

TEST_CASE("simplifiedRing collapses a staircase", "[core][AnnotationRegion]")
{
    PolygonGeometry stairs{{}, true};
    stairs.vertices.push_back(PointF{0, 0});
    for (int i = 0; i < 1000; ++i) {
        stairs.vertices.push_back(PointF{static_cast<double>(i), static_cast<double>(i + 1)});
        stairs.vertices.push_back(PointF{static_cast<double>(i + 1), static_cast<double>(i + 1)});
    }
    stairs.vertices.push_back(PointF{1000, 0});

    const PolygonGeometry simple = simplifiedRing(stairs, 1.0);
    REQUIRE(simple.closed);
    REQUIRE(simple.vertices.size() >= static_cast<std::size_t>(kMinPolygonVertices));
    REQUIRE(simple.vertices.size() <= 4);
}

TEST_CASE("simplifiedRings simplifies every ring and keeps one that would collapse", "[core][AnnotationRegion]")
{
    // A right triangle with a staircase for its long side, and a triangular hole.
    RingSet rings;
    rings.outer.push_back(PointF{0, 0});
    for (int i = 0; i < 1000; ++i) {
        rings.outer.push_back(PointF{static_cast<double>(i), static_cast<double>(i + 1)});
        rings.outer.push_back(PointF{static_cast<double>(i + 1), static_cast<double>(i + 1)});
    }
    rings.outer.push_back(PointF{1000, 0});
    const Ring triangle{PointF{500, 100}, PointF{510, 100}, PointF{505, 110}};
    rings.holes = {triangle};

    const RingSet simple = simplifiedRings(rings, 100.0);
    REQUIRE(simple.outer.size() >= static_cast<std::size_t>(kMinPolygonVertices));
    REQUIRE(simple.outer.size() <= 4);
    REQUIRE(simple.holes.size() == 1);
    REQUIRE(sameRingSet(RingSet{simple.holes.front(), {}}, RingSet{triangle, {}}));

    // A hole with vertices to spare loses them.
    rings.holes = {Ring{PointF{500, 100}, PointF{550, 100.1}, PointF{600, 100}, PointF{600, 200}, PointF{500, 200}}};
    REQUIRE(simplifiedRings(rings, 1.0).holes.front().size() == 4);
}

// The hole's tip rests on the outer vertex (5,-0.4). Simplifying the outer ring alone drops that vertex and leaves
// the tip outside the edge from (0,0) to (10,0).
TEST_CASE("simplifiedRings returns its input when simplifying would make rings cross", "[core][AnnotationRegion]")
{
    // (5,3) is collinear, so simplifying the hole alone would drop it: the set must come back whole.
    const RingSet rings{{PointF{0, 0}, PointF{5, -0.4}, PointF{10, 0}, PointF{10, 10}, PointF{0, 10}},
                        {Ring{PointF{5, -0.4}, PointF{7, 3}, PointF{5, 3}, PointF{3, 3}}}};
    requireMeasuredArea(rings, 95.2); // 100 + 2 for the bulge, less 4 * 3.4 / 2
    REQUIRE(simplifiedRing(PolygonGeometry{rings.outer, true}, 0.5).vertices.size() == 4);
    REQUIRE(simplifiedRing(PolygonGeometry{rings.holes.front(), true}, 0.5).vertices.size() == 3);

    const RingSet simple = simplifiedRings(rings, 0.5);
    REQUIRE(sameRingSet(simple, rings));
    requireMeasuredArea(simple, 95.2);
}

TEST_CASE("simplifiedRing keeps the polygon minimum", "[core][AnnotationRegion]")
{
    const PolygonGeometry nearTriangle{{PointF{0, 0}, PointF{5, 0.01}, PointF{10, 0}, PointF{5, 8}}, true};
    REQUIRE(simplifiedRing(nearTriangle, 100.0).vertices.size()
            >= static_cast<std::size_t>(kMinPolygonVertices));
    REQUIRE(simplifiedRing(square(), 100.0).vertices.size() == 4);
}

// Found by random probing. Base vertex (23.702, 30.405) lies 0.0002 px inside the stamp, so the cut separates
// the tip. A 0.001 px grid lost that and returned one ring crossing itself.
TEST_CASE("a vertex barely inside the stamp is resolved exactly", "[core][AnnotationRegion]")
{
    const PolygonGeometry base{{PointF{24.136, 30.302}, PointF{23.702, 30.405}, PointF{23.529, 30.878},
                                PointF{18.595, 0.145}},
                               true};
    const PolygonGeometry stamp{
        {PointF{19.352948956855514, 28.474053173834466}, PointF{19.620708314644986, 28.089390247027239},
         PointF{19.95836676571361, 27.764355769831869},  PointF{20.35294828514786, 27.511440634925538},
         PointF{20.789289326439743, 27.34036422910625},  PointF{21.250621548075287, 27.257700922708885},
         PointF{21.719216211495127, 27.266627420240187}, PointF{22.177065486574957, 27.366800681406058},
         PointF{22.606574482438287, 27.554371103957706}, PointF{22.99123740924551, 27.822130461747179},
         PointF{23.316271886440884, 28.159788912815802}, PointF{23.569187021347215, 28.554370432250053},
         PointF{23.740263427166504, 28.990711473541936}, PointF{23.822926733563868, 29.45204369517748},
         PointF{23.814000236032566, 29.920638358597319}, PointF{23.713826974866699, 30.37848763367715},
         PointF{23.526256552315047, 30.807996629540479}, PointF{22.828859723941129, 32.055006908982683},
         PointF{22.561100366151656, 32.439669835789907}, PointF{22.223441915083033, 32.76470431298528},
         PointF{21.828860395648782, 33.017619447891612}, PointF{21.392519354356899, 33.188695853710904},
         PointF{20.931187132721355, 33.271359160108261}, PointF{20.462592469301512, 33.262432662576963},
         PointF{20.004743194221685, 33.162259401411092}, PointF{19.575234198358356, 32.974688978859447},
         PointF{19.190571271551132, 32.706929621069975}, PointF{18.865536794355759, 32.369271170001348},
         PointF{18.612621659449427, 31.974689650567097}, PointF{18.441545253630139, 31.538348609275214},
         PointF{18.358881947232774, 31.07701638763967},  PointF{18.367808444764076, 30.608421724219827},
         PointF{18.467981705929944, 30.15057244914},     PointF{18.655552128481595, 29.72106345327667}},
        true};
    REQUIRE_FALSE(isSelfIntersecting(outline(AnnotationGeometry{base})));

    requireRefusal(regionDifference(solid(base), stamp), RegionRefusal::WouldSplit);
}

TEST_CASE("six-decimal vertices round-trip bit for bit", "[core][AnnotationRegion]")
{
    const PolygonGeometry base{{PointF{987654.123456, 123456.000001}, PointF{987754.654321, 123456.100007},
                                PointF{987754.000003, 123556.999999}, PointF{987654.500009, 123556.300001}},
                               true};
    const RegionEdit edit = regionDifference(solid(base), disc({987754.3, 123506.0}, 10));
    REQUIRE(edit.refusal == RegionRefusal::None);
    REQUIRE(edit.rings.has_value());
    for (const PointF& v : base.vertices) {
        REQUIRE(hasVertex(edit.rings->outer, v));
    }
}

// Dropping the bottom bulge at (5,-2) would leave the notch from the top, which reaches y = -1, crossing the
// bottom edge.
TEST_CASE("simplifiedRing returns the ring when simplifying would make it cross", "[core][AnnotationRegion]")
{
    const PolygonGeometry ring{{PointF{0, 0}, PointF{5, -2}, PointF{10, 0}, PointF{10, 10}, PointF{5, -1},
                                PointF{0, 10}},
                               true};
    REQUIRE_FALSE(isSelfIntersecting(outline(AnnotationGeometry{ring})));

    const PolygonGeometry simple = simplifiedRing(ring, 3.0);
    REQUIRE(simple.vertices.size() == ring.vertices.size());
    for (std::size_t i = 0; i < ring.vertices.size(); ++i) {
        REQUIRE(simple.vertices[i].x == ring.vertices[i].x);
        REQUIRE(simple.vertices[i].y == ring.vertices[i].y);
    }
}
