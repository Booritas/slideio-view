#include "slideio/viewer/core/AnnotationMeasurement.h"

#include "RingBox.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <string>
#include <variant>

namespace slideio::viewer::core
{

namespace
{

/// Cross product of (b - a) and (c - a). Sign gives which side of ab c lies on;
/// zero means the three are collinear.
double cross(PointF a, PointF b, PointF c)
{
    return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
}

/// True when c lies within the axis-aligned box spanned by a and b. Only
/// meaningful once the three are known to be collinear.
bool withinSpan(PointF a, PointF b, PointF c)
{
    return std::min(a.x, b.x) <= c.x && c.x <= std::max(a.x, b.x)
           && std::min(a.y, b.y) <= c.y && c.y <= std::max(a.y, b.y);
}

/// Enough for "%.0f" of the largest finite double -- 309 integer digits -- plus
/// a sign, a point, kMaxDecimals and a terminator. snprintf truncates rather
/// than overruns, so an undersized buffer was never unsafe; it silently
/// returned a severed number, which for a measurement is worse than a wrong
/// one because it still looks like a measurement.
constexpr std::size_t kNumberBufferSize = 352;

/// Three significant figures of a value below 1e-57 needs more decimals than
/// any reader of a slide measurement can use. The digits past this point are
/// all zeroes before the first significant one, so clamping here prints the
/// honest "0.000...", not a truncation.
constexpr int kMaxDecimals = 60;

/// `value` rendered with three significant figures and no exponent.
std::string threeSignificantFigures(double value)
{
    // Infinity and NaN leave before the exponent arithmetic. log10(inf) is
    // inf, and static_cast<int> of that is undefined behaviour -- reachable
    // from a hand-edited file, where coordinates large enough to overflow the
    // unit conversion in formatArea (value * 1e12) arrive as a finite double
    // and leave as inf. snprintf renders both by name.
    if (!std::isfinite(value)) {
        char buffer[kNumberBufferSize];
        std::snprintf(buffer, sizeof(buffer), "%f", value);
        return std::string(buffer);
    }

    const double magnitude = std::abs(value);

    // Zero has no significant figures. Give it the shape a single-digit value
    // gets, so a column of measurements lines up: "0.00" beside "1.00".
    int decimals = 2;
    double shown = value;
    if (magnitude > 0.0) {
        // The decimal count must come from the magnitude AFTER rounding, not
        // before. 0.9996 rounds to 1.000, which is four significant figures;
        // choosing from the rounded value gives "1.00" instead. The same step
        // is what lets formatLength promote 999.6 um to "1.00 mm".
        int exponent = static_cast<int>(std::floor(std::log10(magnitude)));
        const double step = std::pow(10.0, exponent - 2);
        const double rounded = std::round(magnitude / step) * step;
        // Rounding can carry into the next decade. Compared rather than
        // re-logged: std::log10 of a round/pow product can land a hair below
        // the decade and silently add a fourth figure.
        if (rounded >= std::pow(10.0, exponent + 1)) {
            ++exponent;
        }
        decimals = std::max(0, std::min(2 - exponent, kMaxDecimals));

        // The ROUNDED magnitude, not the raw value. Above 999 the format asks
        // for no decimals, and printing the raw value then keeps every integer
        // digit -- 234567 would print in full, six significant figures in a
        // number the pixel grid cannot support and a report should not claim.
        shown = std::copysign(rounded, value);
    }

    char buffer[kNumberBufferSize];
    std::snprintf(buffer, sizeof(buffer), "%.*f", decimals, shown);
    return std::string(buffer);
}

/// `value` with no decimals at all, for pixel counts.
std::string wholeNumber(double value)
{
    char buffer[kNumberBufferSize];
    std::snprintf(buffer, sizeof(buffer), "%.0f", value);
    return std::string(buffer);
}
/// `shape` with every vertex scaled into physical units.
///
/// A negative scale would mirror the shape and a NaN would poison every sum.
/// Neither is a calibration, so both collapse to zero -- resolutionX is 0 on an
/// uncalibrated slide and a caller may pass it straight through.
Outline scaledOutline(const Outline& shape, PixelSize pixelSize)
{
    const double sx = pixelSize.x > 0.0 ? pixelSize.x : 0.0;
    const double sy = pixelSize.y > 0.0 ? pixelSize.y : 0.0;

    Outline scaled;
    scaled.closed = shape.closed;
    scaled.rings = shape.rings;
    for (Ring& ring : scaled.rings) {
        for (PointF& p : ring) {
            p = PointF{p.x * sx, p.y * sy};
        }
    }
    return scaled;
}

/// Which side of the other segment's line each end of ab and of cd lies on, as
/// the sign of a cross product; zero is on the line. Computed once per pair,
/// because every test below reads them and the pairs are O(n^2).
struct SegmentSides
{
    double a = 0.0;
    double b = 0.0;
    double c = 0.0;
    double d = 0.0;
};

SegmentSides segmentSides(PointF a, PointF b, PointF c, PointF d)
{
    return SegmentSides{cross(c, d, a), cross(c, d, b), cross(a, b, c), cross(a, b, d)};
}

/// Strict straddle on both sides: ab and cd pass through one another.
bool crossProperly(const SegmentSides& sides)
{
    return ((sides.a > 0.0 && sides.b < 0.0) || (sides.a < 0.0 && sides.b > 0.0))
        && ((sides.c > 0.0 && sides.d < 0.0) || (sides.c < 0.0 && sides.d > 0.0));
}

/// True when ab and cd lie on one line and share more than a point of it.
bool overlapAlongLine(const SegmentSides& sides, PointF a, PointF b, PointF c, PointF d)
{
    if (sides.c != 0.0 || sides.d != 0.0) {
        return false;
    }
    const double sharedX = std::min(std::max(a.x, b.x), std::max(c.x, d.x))
                         - std::max(std::min(a.x, b.x), std::min(c.x, d.x));
    const double sharedY = std::min(std::max(a.y, b.y), std::max(c.y, d.y))
                         - std::max(std::min(a.y, b.y), std::min(c.y, d.y));
    // On an axis-parallel line one of the two spans is always zero.
    return sharedX >= 0.0 && sharedY >= 0.0 && (sharedX > 0.0 || sharedY > 0.0);
}

/// True when segments ab and cd share any point. Endpoints count, so callers
/// must exclude adjacent pairs themselves.
bool segmentsIntersect(PointF a, PointF b, PointF c, PointF d)
{
    const SegmentSides sides = segmentSides(a, b, c, d);
    if (crossProperly(sides)) {
        return true;
    }

    // Collinear touching or overlap. This is the case that makes a trace
    // doubling back along itself count as self-intersecting.
    if (sides.a == 0.0 && withinSpan(c, d, a)) {
        return true;
    }
    if (sides.b == 0.0 && withinSpan(c, d, b)) {
        return true;
    }
    if (sides.c == 0.0 && withinSpan(a, b, c)) {
        return true;
    }
    if (sides.d == 0.0 && withinSpan(a, b, d)) {
        return true;
    }
    return false;
}

/// True when two non-adjacent segments of one ring, or of one open path, share
/// any point.
bool ringCrossesItself(const Ring& p, bool closed)
{
    const std::size_t n = p.size();

    // Below three points there is no pair of non-adjacent segments to cross.
    if (n < 3) {
        return false;
    }

    const std::size_t segmentCount = closed ? n : n - 1;

    for (std::size_t i = 0; i < segmentCount; ++i) {
        const PointF a = p[i];
        const PointF b = p[(i + 1) % n];
        for (std::size_t j = i + 1; j < segmentCount; ++j) {
            // Adjacent segments share an endpoint by construction. For a closed
            // shape the last segment is also adjacent to the first.
            const bool adjacent = (j == i + 1) || (closed && i == 0 && j == segmentCount - 1);
            if (adjacent) {
                continue;
            }
            const PointF c = p[j];
            const PointF d = p[(j + 1) % n];
            if (segmentsIntersect(a, b, c, d)) {
                return true;
            }
        }
    }
    return false;
}

double pathLength(const Ring& points, bool closed)
{
    const std::size_t n = points.size();
    const std::size_t segmentCount = closed || n == 0 ? n : n - 1;
    double length = 0.0;
    for (std::size_t i = 0; i < segmentCount; ++i) {
        const PointF a = points[i];
        const PointF b = points[(i + 1) % n];
        length += std::hypot(b.x - a.x, b.y - a.y);
    }
    return length;
}

/// Shoelace, absolute so winding direction does not matter.
double enclosedArea(const Ring& points)
{
    const std::size_t n = points.size();
    double twiceSigned = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        const PointF a = points[i];
        const PointF b = points[(i + 1) % n];
        twiceSigned += a.x * b.y - b.x * a.y;
    }
    return std::abs(twiceSigned) / 2.0;
}

/// The body of both measure() and measureKnown(), over an outline the caller
/// has already built.
///
/// It takes the outline rather than the geometry so measure() can hand over
/// the one it had to build for the self-intersection test instead of asking
/// for a second identical copy. That path is the hand-traced shapes -- the
/// ones that are not hasWellDefinedArea -- and a freehand line carries more
/// vertices than anything else in the application, so it was the worst shape
/// to build twice.
ShapeMetrics measureOutline(const Outline& shape, PixelSize pixelSize, bool selfIntersecting);

} // namespace

std::optional<double> angleDegrees(const AngleGeometry& angle, PixelSize pixelSize)
{
    // Scaled first, as every other measurement is: on non-square pixels the
    // physical angle is not the pixel-space one, and the physical one is true.
    const double sx = pixelSize.x > 0.0 ? pixelSize.x : 0.0;
    const double sy = pixelSize.y > 0.0 ? pixelSize.y : 0.0;
    const double ax = (angle.first.x - angle.vertex.x) * sx;
    const double ay = (angle.first.y - angle.vertex.y) * sy;
    const double bx = (angle.second.x - angle.vertex.x) * sx;
    const double by = (angle.second.y - angle.vertex.y) * sy;
    // A ray of no length has no direction; 0 would read as a measurement.
    if ((ax == 0.0 && ay == 0.0) || (bx == 0.0 && by == 0.0)) {
        return std::nullopt;
    }
    // atan2 of |cross| and dot: exact near 0 and 180, where acos is not.
    constexpr double kDegreesPerRadian = 57.29577951308232;
    return std::atan2(std::abs(ax * by - ay * bx), ax * bx + ay * by) * kDegreesPerRadian;
}

namespace
{

/// The angle, filled in for an angle and only for one, so every caller of
/// measure() gets it from the same call that gives everything else.
ShapeMetrics withAngle(ShapeMetrics metrics, const AnnotationGeometry& geometry, PixelSize pixelSize)
{
    if (const auto* angle = std::get_if<AngleGeometry>(&geometry)) {
        metrics.angleDegrees = angleDegrees(*angle, pixelSize);
    }
    return metrics;
}

} // namespace

ShapeMetrics measure(const AnnotationGeometry& geometry, PixelSize pixelSize)
{
    if (std::holds_alternative<AngleGeometry>(geometry)) {
        return withAngle(measureOutline(outline(geometry), pixelSize, false), geometry, pixelSize);
    }
    // A shape type whose area is always well defined has nothing to learn from
    // the O(n^2) test. An ellipse carries kEllipseOutlineVertices points, so
    // asking costs about 131000 segment-pair comparisons -- and on a degenerate
    // ellipse the collinear-overlap rule would answer TRUE, withholding an area
    // that is plainly zero. Skipping is therefore more correct here, not just
    // cheaper.
    if (hasWellDefinedArea(geometry)) {
        return measureOutline(outline(geometry), pixelSize, false);
    }
    // The expensive question, asked once, then delegated. An open path never
    // needs it: its area is absent either way, and open freehand traces carry
    // the most vertices by far.
    const Outline shape = outline(geometry);
    // Tested UNSCALED. Self-intersection is a property of the shape: positive
    // scaling cannot create or remove a crossing, and degenerate scaling only
    // destroys the information. A slide with one malformed resolution axis
    // would otherwise collapse every annotation onto a line, trip the
    // collinear-overlap rule, and report "self-intersecting" as the reason an
    // area is missing -- a stated reason that is false, which is worse than
    // stating none.
    bool crosses = shape.closed && isSelfIntersecting(shape);
    if (const auto* region = std::get_if<RegionGeometry>(&geometry); region != nullptr && !crosses) {
        crosses = !ringsNested(region->outer, region->holes);
    }
    return measureOutline(shape, pixelSize, crosses);
}

ShapeMetrics measureKnown(const AnnotationGeometry& geometry, PixelSize pixelSize,
                          bool selfIntersecting)
{
    // outline() is the single place that turns any shape into rings plus a
    // closed flag, and a rectangle's outline is its normalised corners -- the
    // same box hitTest uses and paintAnnotations strokes. Measuring from it is
    // what keeps the number, the painted region and the hit-tested region in
    // agreement, and means a new geometry type needs no change here.
    return withAngle(measureOutline(outline(geometry), pixelSize, selfIntersecting), geometry, pixelSize);
}

namespace
{

ShapeMetrics measureOutline(const Outline& shape, PixelSize pixelSize, bool selfIntersecting)
{
    const Outline scaled = scaledOutline(shape, pixelSize);

    ShapeMetrics metrics;
    metrics.closed = scaled.closed;

    // An empty outline is not a shape at all and keeps no area.
    if (scaled.rings.empty() || scaled.rings[0].empty()) {
        return metrics;
    }

    // A hole's boundary is perimeter too, as QuPath and JTS report it.
    for (const Ring& ring : scaled.rings) {
        metrics.outlineLength += pathLength(ring, scaled.closed);
    }

    if (!scaled.closed) {
        // No area for an open path, so the supplied flag is irrelevant and
        // deliberately not echoed: selfIntersecting means "this is why the area
        // is missing", and for an open path the reason is simply that it is open.
        return metrics;
    }

    if (metrics.outlineLength == 0.0) {
        // Every vertex collapsed onto one point: a stray click, or a caller
        // passing an uncalibrated slide's zero resolution straight through.
        // outlineShape drops consecutive duplicates, so the first arrives here
        // as a ring of one point; the second still has all of its points. Its
        // zero-length segments all overlap, so a self-intersection test says
        // yes -- but there is no missing area here to explain. A shape with no
        // perimeter encloses nothing, unambiguously, and reporting that as
        // "self-intersecting" would name a reason that is not the real one.
        metrics.area = 0.0;
        return metrics;
    }

    metrics.selfIntersecting = selfIntersecting;
    if (metrics.selfIntersecting) {
        return metrics;
    }

    double area = enclosedArea(scaled.rings[0]);
    for (std::size_t i = 1; i < scaled.rings.size(); ++i) {
        area -= enclosedArea(scaled.rings[i]);
    }
    metrics.area = area;
    return metrics;
}

} // namespace

std::string formatLength(double value, MeasurementUnits units)
{
    if (units == MeasurementUnits::Pixels) {
        return wholeNumber(value) + " px";
    }

    const std::string asMicrons = threeSignificantFigures(value * 1e6);
    // Re-read the ROUNDED text, not the raw value: 999.6 um rounds to "1000",
    // which belongs in millimetres. Testing the raw value instead would print
    // "1000 um" -- four significant figures in the smaller unit.
    if (std::stod(asMicrons) < 1000.0) {
        return asMicrons + " \xC2\xB5m";
    }
    return threeSignificantFigures(value * 1e3) + " mm";
}

std::string formatArea(double value, MeasurementUnits units)
{
    if (units == MeasurementUnits::Pixels) {
        return wholeNumber(value) + " px\xC2\xB2";
    }

    // 1 m^2 is 1e12 um^2, and 1 mm^2 is 1e6 um^2. Same rounding-then-choosing
    // order as formatLength, for the same reason.
    const std::string asMicrons = threeSignificantFigures(value * 1e12);
    if (std::stod(asMicrons) < 1e6) {
        return asMicrons + " \xC2\xB5m\xC2\xB2";
    }
    return threeSignificantFigures(value * 1e6) + " mm\xC2\xB2";
}

bool ringsCross(const Ring& first, const Ring& second)
{
    if (first.empty() || second.empty()) {
        return false;
    }
    // Edges whose boxes are apart share no point, so only the rest are tested.
    const RingBox secondBox = boxOf(second);
    if (!boxesOverlap(boxOf(first), secondBox)) {
        return false;
    }
    for (std::size_t i = 0; i < first.size(); ++i) {
        const PointF a = first[i];
        const PointF b = first[(i + 1) % first.size()];
        const RingBox edgeBox = boxOf(a, b);
        if (!boxesOverlap(edgeBox, secondBox)) {
            continue;
        }
        for (std::size_t j = 0; j < second.size(); ++j) {
            const PointF c = second[j];
            const PointF d = second[(j + 1) % second.size()];
            if (!boxesOverlap(edgeBox, boxOf(c, d))) {
                continue;
            }
            const SegmentSides sides = segmentSides(a, b, c, d);
            if (crossProperly(sides) || overlapAlongLine(sides, a, b, c, d)) {
                return true;
            }
        }
    }
    return false;
}

bool isSelfIntersecting(const Outline& outline)
{
    const std::vector<Ring>& rings = outline.rings;
    for (std::size_t i = 0; i < rings.size(); ++i) {
        if (ringCrossesItself(rings[i], outline.closed)) {
            return true;
        }
        for (std::size_t j = i + 1; j < rings.size(); ++j) {
            if (ringsCross(rings[i], rings[j])) {
                return true;
            }
        }
    }
    return false;
}

} // namespace slideio::viewer::core
