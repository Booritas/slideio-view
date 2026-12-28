#pragma once

#include "slideio/viewer/core/AnnotationGeometry.h"

#include <cstddef>
#include <cstdint>
#include <optional>

namespace slideio::viewer::core
{

/// A window of the displayed image: RGB8, row-major, tightly packed, y down.
/// Not owned; `rgb` holds width * height * 3 bytes.
struct WandImage
{
    int width = 0;
    int height = 0;
    const std::uint8_t* rgb = nullptr;
};

struct WandResult
{
    std::optional<PolygonGeometry> ring;
    bool touchedEdge = false;   // a filled pixel lies on the image border
    std::size_t pixelCount = 0; // filled pixels; pixels in holes are not counted
};

/// Radius of the box blur applied before filling, so that sensor noise and
/// single stray pixels do not fray or perforate the region.
constexpr int kWandBlurRadius = 1;

/// The 4-connected region around the seed whose blurred colour is within
/// `tolerance` (Euclidean RGB distance, a negative value counts as 0) of the
/// blurred colour at the seed.
///
/// The ring is in image pixel coordinates, pixel (x, y) covering
/// [x, x+1] x [y, y+1]. It is closed, simple and axis-aligned, runs along pixel
/// edges with a vertex only where it turns, and is the region's outer boundary.
/// Holes are never traced, so its area is pixelCount plus the enclosed pixels,
/// including those that reach the outside only through a corner.
///
/// A seed outside the image, a null `rgb` or a width or height of zero or less
/// gives no ring, a pixelCount of 0 and touchedEdge false.
[[nodiscard]] WandResult wandRegion(const WandImage& image, int seedX, int seedY, int tolerance);

} // namespace slideio::viewer::core
