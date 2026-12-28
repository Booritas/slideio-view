#pragma once

#include "slideio/viewer/core/AnnotationGeometry.h"

#include <algorithm>

namespace slideio::viewer::core
{

/// The extent of a ring or a segment, kept as its two corners rather than a
/// RectF: a width would round, and these boxes decide which exact tests are
/// skipped.
struct RingBox
{
    PointF low;
    PointF high;
};

inline RingBox boxOf(PointF a, PointF b)
{
    return {PointF{std::min(a.x, b.x), std::min(a.y, b.y)}, PointF{std::max(a.x, b.x), std::max(a.y, b.y)}};
}

/// `ring` must not be empty.
inline RingBox boxOf(const Ring& ring)
{
    RingBox box{ring.front(), ring.front()};
    for (const PointF& p : ring) {
        box.low = PointF{std::min(box.low.x, p.x), std::min(box.low.y, p.y)};
        box.high = PointF{std::max(box.high.x, p.x), std::max(box.high.y, p.y)};
    }
    return box;
}

/// Boxes that only touch overlap: rings sharing an edge have such boxes.
inline bool boxesOverlap(const RingBox& a, const RingBox& b)
{
    return a.low.x <= b.high.x && b.low.x <= a.high.x && a.low.y <= b.high.y && b.low.y <= a.high.y;
}

/// Whether `inner` lies in `outer` or on its edge.
inline bool boxContains(const RingBox& outer, const RingBox& inner)
{
    return outer.low.x <= inner.low.x && inner.high.x <= outer.high.x && outer.low.y <= inner.low.y
        && inner.high.y <= outer.high.y;
}

} // namespace slideio::viewer::core
