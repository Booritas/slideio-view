#include "slideio/viewer/core/AnnotationDecoration.h"

#include <algorithm>
#include <cmath>
#include <variant>

namespace slideio::viewer::core
{

namespace
{

// An overload set visited by std::visit, the same shape as every other
// dispatch over this variant, so a shape added later has to answer here too
// rather than falling silently through to "no glyph".
std::optional<ScreenDecoration> decorationFor(const RectangleGeometry&, double, double)
{
    return std::nullopt;
}

std::optional<ScreenDecoration> decorationFor(const EllipseGeometry&, double, double)
{
    return std::nullopt;
}

std::optional<ScreenDecoration> decorationFor(const PolygonGeometry&, double, double)
{
    return std::nullopt;
}

std::optional<ScreenDecoration> decorationFor(const RegionGeometry&, double, double)
{
    return std::nullopt;
}

std::optional<ScreenDecoration> decorationFor(const PointGeometry& marker, double,
                                              double discRadiusScreenPixels)
{
    // The radius is the caller's, returned as given. That is the whole point
    // of it being a parameter: ViewportWidget passes the same value it passes
    // to the hit test, so the marker and its grab target cannot drift apart.
    return ScreenDecoration{ScreenDecoration::Kind::Disc, marker.position,
                            std::max(0.0, discRadiusScreenPixels)};
}

// The marker's disc at half its radius: it shows where the words are pinned
// without competing with them, and it is what keeps a text with no words
// visible and selectable.
std::optional<ScreenDecoration> decorationFor(const TextGeometry& text, double, double discRadiusScreenPixels)
{
    return ScreenDecoration{ScreenDecoration::Kind::Disc, text.anchor, std::max(0.0, discRadiusScreenPixels) / 2.0};
}

// Caps at both ends, so a ruler's ends read as measured points and not as an
// arrow's tail. Fixed in screen pixels: they mark the ends, they measure nothing.
std::optional<ScreenDecoration> decorationFor(const RulerGeometry& ruler, double, double)
{
    return ScreenDecoration{ScreenDecoration::Kind::EndCaps, ruler.start, kRulerEndCapScreenPixels};
}

// The angle's value is its label, drawn by the ui; its rays need no glyph.
std::optional<ScreenDecoration> decorationFor(const AngleGeometry&, double, double)
{
    return std::nullopt;
}

std::optional<ScreenDecoration> decorationFor(const ArrowGeometry& arrow, double viewportScale,
                                              double)
{
    const double shaftScreenPixels =
        std::hypot(arrow.head.x - arrow.tail.x, arrow.head.y - arrow.tail.y) * viewportScale;
    // The smaller of the two rules. Fixed alone outgrows its shaft on a short
    // arrow or at low zoom; proportional alone disappears. A zero-length arrow
    // -- which the tool refuses but the parser accepts from disk -- gives 0
    // here rather than a direction that cannot be normalised.
    //
    // A NaN shaft length -- which the serializer refuses, so it takes a
    // caller passing a NaN viewportScale -- makes the comparison inside
    // std::min false and returns the fixed size. That is the benign answer and
    // it is now the stated one: the glyph draws at its nominal size instead of
    // vanishing or growing without bound. std::max below then has nothing left
    // to clamp, since the fixed size is positive.
    const double size =
        std::min(kArrowHeadScreenPixels, shaftScreenPixels * kArrowHeadMaxShaftFraction);
    return ScreenDecoration{ScreenDecoration::Kind::ArrowHead, arrow.head, std::max(0.0, size)};
}

} // namespace

std::optional<ScreenDecoration> screenDecoration(const AnnotationGeometry& geom,
                                                 double viewportScale,
                                                 double discRadiusScreenPixels)
{
    // Written as the negation of "is positive" rather than as "<= 0" so that a
    // NaN scale is refused too: NaN fails every comparison, and `NaN <= 0.0`
    // is false, which would let it through to multiply the shaft length into a
    // NaN size the painter cannot use.
    if (!(viewportScale > 0.0)) {
        return std::nullopt;
    }
    return std::visit(
        [&](const auto& shape) {
            return decorationFor(shape, viewportScale, discRadiusScreenPixels);
        },
        geom);
}

} // namespace slideio::viewer::core
