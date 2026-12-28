#include "slideio/viewer/core/BoxResize.h"

#include <algorithm>
#include <cmath>
#include <variant>

namespace slideio::viewer::core
{

std::array<PointF, 8> boxHandlePositions(const RectF& box)
{
    const double left = box.x;
    const double right = box.x + box.width;
    const double top = box.y;
    const double bottom = box.y + box.height;
    const double midX = box.x + box.width * 0.5;
    const double midY = box.y + box.height * 0.5;

    // Enumerator order: clockwise from the top-left corner.
    return {PointF{left, top},    PointF{midX, top},     PointF{right, top},
            PointF{right, midY},  PointF{right, bottom}, PointF{midX, bottom},
            PointF{left, bottom}, PointF{left, midY}};
}

std::optional<BoxHandle> nearestBoxHandle(const RectF& box, PointF point,
                                          double toleranceSlideUnits)
{
    const double tolerance = std::max(0.0, toleranceSlideUnits);
    const std::array<PointF, 8> handles = boxHandlePositions(box);

    std::optional<BoxHandle> best;
    double bestDistance = 0.0;
    for (std::size_t i = 0; i < handles.size(); ++i) {
        const double distance = std::hypot(point.x - handles[i].x, point.y - handles[i].y);
        // Written as the negation of "is in range" rather than as
        // "distance > tolerance" so that a NaN distance is refused too. NaN
        // fails every comparison, so the positive form let a non-finite point
        // through and armed a resize on a coordinate that does not exist.
        if (!(distance <= tolerance)) {
            continue;
        }
        // Strictly nearer, so a tie keeps the earlier enumerator and a
        // degenerate box -- where all eight coincide -- answers TopLeft rather
        // than whichever the loop happened to reach last.
        if (!best.has_value() || distance < bestDistance) {
            best = static_cast<BoxHandle>(i);
            bestDistance = distance;
        }
    }
    return best;
}

namespace
{

std::optional<AnnotationGeometry> replaceBox(const RectangleGeometry&, const RectF& box)
{
    return RectangleGeometry{PointF{box.x, box.y},
                             PointF{box.x + box.width, box.y + box.height}};
}

std::optional<AnnotationGeometry> replaceBox(const EllipseGeometry&, const RectF& box)
{
    return EllipseGeometry{PointF{box.x, box.y},
                           PointF{box.x + box.width, box.y + box.height}};
}

// A traced shape is not defined by a box. Scaling its vertices is a different
// feature with different arithmetic -- design spec 8.
std::optional<AnnotationGeometry> replaceBox(const PolygonGeometry&, const RectF&)
{
    return std::nullopt;
}

std::optional<AnnotationGeometry> replaceBox(const RegionGeometry&, const RectF&)
{
    return std::nullopt;
}

// Neither is defined by a box, so neither is resizable by one. Reached through
// std::visit rather than a get_if chain precisely so these two had to be
// written -- a chain would have let both fall silently through to "not
// resizable", which is the right answer by accident rather than on purpose.
std::optional<AnnotationGeometry> replaceBox(const PointGeometry&, const RectF&)
{
    return std::nullopt;
}

std::optional<AnnotationGeometry> replaceBox(const ArrowGeometry&, const RectF&)
{
    return std::nullopt;
}

// A text is sized in screen pixels; there is no slide-space box to resize.
std::optional<AnnotationGeometry> replaceBox(const TextGeometry&, const RectF&)
{
    return std::nullopt;
}

// Points, not boxes: scaling a ruler's box would change its length, and an
// angle's would change its angle.
std::optional<AnnotationGeometry> replaceBox(const RulerGeometry&, const RectF&)
{
    return std::nullopt;
}

std::optional<AnnotationGeometry> replaceBox(const AngleGeometry&, const RectF&)
{
    return std::nullopt;
}

} // namespace

RectF withBoxHandleAt(const RectF& box, BoxHandle handle, PointF position)
{
    double left = box.x;
    double right = box.x + box.width;
    double top = box.y;
    double bottom = box.y + box.height;

    switch (handle) {
    case BoxHandle::TopLeft:
        left = position.x;
        top = position.y;
        break;
    case BoxHandle::Top:
        top = position.y;
        break;
    case BoxHandle::TopRight:
        right = position.x;
        top = position.y;
        break;
    case BoxHandle::Right:
        right = position.x;
        break;
    case BoxHandle::BottomRight:
        right = position.x;
        bottom = position.y;
        break;
    case BoxHandle::Bottom:
        bottom = position.y;
        break;
    case BoxHandle::BottomLeft:
        left = position.x;
        bottom = position.y;
        break;
    case BoxHandle::Left:
        left = position.x;
        break;
    }

    // Extents may come out negative. See the header: that is the flip, not a
    // bug, and normalising here would stop the shape flipping at all.
    return RectF{left, top, right - left, bottom - top};
}

RectF withBoxHandleDragged(const RectF& box, BoxHandle handle, PointF pressPoint,
                           PointF cursorPoint)
{
    // Where the handle actually sat when it was grabbed, which is not where
    // the press landed: see the header.
    const PointF origin = boxHandlePositions(box)[static_cast<std::size_t>(handle)];
    const PointF moved{origin.x + (cursorPoint.x - pressPoint.x),
                       origin.y + (cursorPoint.y - pressPoint.y)};
    return withBoxHandleAt(box, handle, moved);
}

std::optional<AnnotationGeometry> withBoxReplaced(const AnnotationGeometry& geom, const RectF& box)
{
    return std::visit([&](const auto& shape) { return replaceBox(shape, box); }, geom);
}

} // namespace slideio::viewer::core
