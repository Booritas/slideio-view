#include <catch2/catch_test_macros.hpp>

#include "slideio/viewer/core/AnnotationMeasurement.h"
#include "slideio/viewer/core/AnnotationRegion.h"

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

// Absolute area of the closed ring.
double shoelace(const PolygonGeometry& poly)
{
    double twice = 0.0;
    const std::size_t count = poly.vertices.size();
    for (std::size_t i = 0; i < count; ++i) {
        const PointF& a = poly.vertices[i];
        const PointF& b = poly.vertices[(i + 1) % count];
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

bool hasVertex(const PolygonGeometry& poly, PointF point)
{
    for (const PointF& v : poly.vertices) {
        if (v.x == point.x && v.y == point.y) {
            return true;
        }
    }
    return false;
}

void requireRefusal(const RegionEdit& edit, RegionRefusal refusal)
{
    REQUIRE(edit.refusal == refusal);
    REQUIRE_FALSE(edit.ring.has_value());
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
    const RegionEdit edit = regionUnion(PolygonGeometry{}, stamp);
    REQUIRE(edit.refusal == RegionRefusal::None);
    REQUIRE(edit.ring.has_value());
    REQUIRE(edit.ring->vertices.size() == stamp.vertices.size());
    for (std::size_t i = 0; i < stamp.vertices.size(); ++i) {
        REQUIRE(edit.ring->vertices[i].x == stamp.vertices[i].x);
        REQUIRE(edit.ring->vertices[i].y == stamp.vertices[i].y);
    }
}

TEST_CASE("regionUnion of two overlapping discs is one ring", "[core][AnnotationRegion]")
{
    const RegionEdit edit = regionUnion(disc({0, 0}, 5), disc({4, 0}, 5));
    REQUIRE(edit.refusal == RegionRefusal::None);
    REQUIRE(edit.ring.has_value());
    REQUIRE(edit.ring->closed);

    // Lens of two r=5 discs d=4 apart: 2 r^2 acos(d / 2r) - (d / 2) sqrt(4 r^2 - d^2).
    const double lens = 50.0 * std::acos(0.4) - 2.0 * std::sqrt(84.0);
    // The stamps are 32-gons, whose area is 16 r^2 sin(pi / 16) rather than pi r^2; the lens scales with them.
    const double ratio = 16.0 * std::sin(kPi / 16.0) / kPi;
    const double expected = (2.0 * kPi * 25.0 - lens) * ratio;
    REQUIRE(std::abs(shoelace(*edit.ring) - expected) < 0.01 * expected);
}

TEST_CASE("regionUnion of disjoint discs is WouldSplit", "[core][AnnotationRegion]")
{
    requireRefusal(regionUnion(disc({0, 0}, 2), disc({10, 0}, 2)), RegionRefusal::WouldSplit);
}

TEST_CASE("regionUnion closing a C makes WouldMakeHole", "[core][AnnotationRegion]")
{
    // The 0..10 square with a 4-wide channel (y 3..7) cut in from the right edge.
    const PolygonGeometry c{{PointF{0, 0}, PointF{10, 0}, PointF{10, 3}, PointF{3, 3}, PointF{3, 7},
                             PointF{10, 7}, PointF{10, 10}, PointF{0, 10}},
                            true};
    requireRefusal(regionUnion(c, capsule({10, 2}, {10, 8}, 1)), RegionRefusal::WouldMakeHole);
}

TEST_CASE("regionUnion of a stamp inside the base is NoChange", "[core][AnnotationRegion]")
{
    requireRefusal(regionUnion(square(), disc({5, 5}, 2)), RegionRefusal::NoChange);
}

TEST_CASE("regionDifference notches a square edge", "[core][AnnotationRegion]")
{
    const RegionEdit edit = regionDifference(square(), disc({10, 5}, 2));
    REQUIRE(edit.refusal == RegionRefusal::None);
    REQUIRE(edit.ring.has_value());
    const double expected = 100.0 - kPi * 4.0 / 2.0; // square less half a disc of r=2
    REQUIRE(std::abs(shoelace(*edit.ring) - expected) < 0.01 * expected);
}

TEST_CASE("regionDifference wholly inside is WouldMakeHole", "[core][AnnotationRegion]")
{
    requireRefusal(regionDifference(square(), disc({5, 5}, 2)), RegionRefusal::WouldMakeHole);
}

TEST_CASE("regionDifference across the middle is WouldSplit", "[core][AnnotationRegion]")
{
    requireRefusal(regionDifference(square(), capsule({-1, 5}, {11, 5}, 1)), RegionRefusal::WouldSplit);
}

TEST_CASE("regionDifference covering the base is WouldEmpty", "[core][AnnotationRegion]")
{
    requireRefusal(regionDifference(square(), disc({5, 5}, 20)), RegionRefusal::WouldEmpty);
}

TEST_CASE("regionDifference missing the base is NoChange", "[core][AnnotationRegion]")
{
    requireRefusal(regionDifference(square(), disc({50, 50}, 2)), RegionRefusal::NoChange);
}

TEST_CASE("regionDifference with an empty base is NoChange", "[core][AnnotationRegion]")
{
    requireRefusal(regionDifference(PolygonGeometry{}, disc({5, 5}, 2)), RegionRefusal::NoChange);
}

// Every polygon saved before 2026-10-17 carries a duplicate vertex, and traced shapes carry collinear
// ones. A stamp that never touched such a shape must still be a no-op.
TEST_CASE("a miss is NoChange for a ring with duplicate and collinear vertices", "[core][AnnotationRegion]")
{
    const PolygonGeometry base{{PointF{0, 0}, PointF{5, 0}, PointF{10, 0}, PointF{10, 10}, PointF{10, 10},
                                PointF{0, 10}, PointF{0, 0}},
                               true};
    requireRefusal(regionDifference(base, disc({50, 50}, 2)), RegionRefusal::NoChange);
    requireRefusal(regionUnion(base, disc({5, 5}, 2)), RegionRefusal::NoChange);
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
    const RegionEdit edit = regionDifference(base, disc(centre, kRadius));
    REQUIRE(edit.refusal == RegionRefusal::None);
    REQUIRE(edit.ring.has_value());
    REQUIRE(shoelace(*edit.ring) < shoelace(base));

    int untouched = 0;
    for (const PointF& v : base.vertices) {
        if (std::hypot(v.x - centre.x, v.y - centre.y) > kRadius) {
            REQUIRE(hasVertex(*edit.ring, v));
            ++untouched;
        }
    }
    REQUIRE(untouched >= 38);
}

TEST_CASE("EvenOdd keeps a bow-tie's interior", "[core][AnnotationRegion]")
{
    // Two triangular lobes of area 25 meeting at (5,5).
    const PolygonGeometry bowTie{{PointF{0, 0}, PointF{10, 10}, PointF{10, 0}, PointF{0, 10}}, true};

    const RegionEdit bridged = regionUnion(bowTie, disc({5, 5}, 1));
    REQUIRE(bridged.refusal == RegionRefusal::None);
    REQUIRE(bridged.ring.has_value());
    REQUIRE(shoelace(*bridged.ring) >= 50.0);
    REQUIRE(shoelace(*bridged.ring) <= 50.0 + kPi);
    REQUIRE_FALSE(isSelfIntersecting(outline(AnnotationGeometry{*bridged.ring})));
    REQUIRE_FALSE(contains(*bridged.ring, {5, 9}));
    REQUIRE_FALSE(contains(*bridged.ring, {5, 1}));

    requireRefusal(regionUnion(bowTie, disc({1, 5}, 0.5)), RegionRefusal::WouldSplit);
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
    requireRefusal(regionDifference(star, disc({500, 500}, 2)), RegionRefusal::WouldSplit);
}

TEST_CASE("unusable coordinates leave the base alone", "[core][AnnotationRegion]")
{
    for (const double bad : {std::numeric_limits<double>::quiet_NaN(),
                             std::numeric_limits<double>::infinity(), 1e13, -1e13}) {
        const PolygonGeometry broken{{PointF{0, 0}, PointF{bad, 0}, PointF{5, 5}}, true};
        requireRefusal(regionUnion(square(), broken), RegionRefusal::NoChange);
        requireRefusal(regionDifference(square(), broken), RegionRefusal::NoChange);
        requireRefusal(regionUnion(broken, square()), RegionRefusal::NoChange);
        requireRefusal(regionDifference(broken, square()), RegionRefusal::NoChange);
        requireRefusal(regionUnion(PolygonGeometry{}, broken), RegionRefusal::NoChange);
    }
}

// A cut reaching exactly to the far edge leaves two parts joined at one point: not a simple ring.
TEST_CASE("a result pinched to a point is WouldSplit", "[core][AnnotationRegion]")
{
    const PolygonGeometry wedge{{PointF{4, -1}, PointF{6, -1}, PointF{5, 10}}, true};
    requireRefusal(regionDifference(square(), wedge), RegionRefusal::WouldSplit);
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

    requireRefusal(regionDifference(base, stamp), RegionRefusal::WouldSplit);
}

TEST_CASE("six-decimal vertices round-trip bit for bit", "[core][AnnotationRegion]")
{
    const PolygonGeometry base{{PointF{987654.123456, 123456.000001}, PointF{987754.654321, 123456.100007},
                                PointF{987754.000003, 123556.999999}, PointF{987654.500009, 123556.300001}},
                               true};
    const RegionEdit edit = regionDifference(base, disc({987754.3, 123506.0}, 10));
    REQUIRE(edit.refusal == RegionRefusal::None);
    REQUIRE(edit.ring.has_value());
    for (const PointF& v : base.vertices) {
        REQUIRE(hasVertex(*edit.ring, v));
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
