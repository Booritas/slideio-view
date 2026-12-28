#include "slideio/viewer/core/AnnotationWand.h"

#include <algorithm>
#include <vector>

namespace slideio::viewer::core
{

namespace
{

constexpr int kChannels = 3;

/// No two RGB8 colours are further apart than this, so a larger tolerance
/// selects nothing more and is clamped before it is squared.
constexpr int kMaxColorDistance = 442;

std::vector<std::uint8_t> boxBlur(const WandImage& image)
{
    constexpr int kSide = 2 * kWandBlurRadius + 1;
    const int width = image.width;
    const int height = image.height;
    std::vector<std::uint8_t> blurred(static_cast<std::size_t>(width) * height * kChannels);
    std::size_t out = 0;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            int sum[kChannels] = {};
            for (int dy = -kWandBlurRadius; dy <= kWandBlurRadius; ++dy) {
                const int sy = std::clamp(y + dy, 0, height - 1);
                for (int dx = -kWandBlurRadius; dx <= kWandBlurRadius; ++dx) {
                    const int sx = std::clamp(x + dx, 0, width - 1);
                    const std::uint8_t* pixel = image.rgb + (static_cast<std::size_t>(sy) * width + sx) * kChannels;
                    for (int c = 0; c < kChannels; ++c) {
                        sum[c] += pixel[c];
                    }
                }
            }
            for (int c = 0; c < kChannels; ++c) {
                blurred[out++] = static_cast<std::uint8_t>(sum[c] / (kSide * kSide));
            }
        }
    }
    return blurred;
}

/// The outer boundary of the filled pixels, walked along pixel edges with the
/// filled side on the right (clockwise on screen). `startX`, `startY` is the
/// first filled pixel in row-major order.
///
/// Where two filled pixels meet only at a corner the walk turns left, crossing
/// to the diagonal one. They are joined by a 4-connected path elsewhere, so one
/// of the two unfilled pixels at that corner is enclosed; turning right would
/// trace into it and pass the corner twice.
template <typename Filled>
PolygonGeometry traceOuterBoundary(const Filled& filled, int startX, int startY)
{
    // East, south, west, north: each the right turn of the one before.
    constexpr int kStepX[4] = {1, 0, -1, 0};
    constexpr int kStepY[4] = {0, 1, 0, -1};
    // The pixel ahead of a lattice vertex on each side, per heading, as an
    // offset from the vertex to the pixel's top-left corner.
    constexpr int kLeftX[4] = {0, 0, -1, -1};
    constexpr int kLeftY[4] = {-1, 0, 0, -1};
    constexpr int kRightX[4] = {0, -1, -1, 0};
    constexpr int kRightY[4] = {0, 0, -1, -1};

    PolygonGeometry ring;
    ring.closed = true;
    ring.vertices.push_back(PointF{static_cast<double>(startX), static_cast<double>(startY)});

    // The start pixel's top edge. Nothing else at the start vertex is filled,
    // so the walk passes it only once.
    int x = startX;
    int y = startY;
    int heading = 0;
    while (true) {
        x += kStepX[heading];
        y += kStepY[heading];
        if (x == startX && y == startY) {
            return ring;
        }
        int next = heading;
        if (filled(x + kLeftX[heading], y + kLeftY[heading])) {
            next = (heading + 3) % 4;
        } else if (!filled(x + kRightX[heading], y + kRightY[heading])) {
            next = (heading + 1) % 4;
        }
        // Vertices only at turns, so straight runs carry no collinear points.
        if (next != heading) {
            ring.vertices.push_back(PointF{static_cast<double>(x), static_cast<double>(y)});
            heading = next;
        }
    }
}

} // namespace

WandResult wandRegion(const WandImage& image, int seedX, int seedY, int tolerance)
{
    WandResult result;
    const int width = image.width;
    const int height = image.height;
    if (image.rgb == nullptr || seedX < 0 || seedY < 0 || seedX >= width || seedY >= height) {
        return result;
    }

    const std::vector<std::uint8_t> blurred = boxBlur(image);
    const std::size_t seed = static_cast<std::size_t>(seedY) * width + seedX;
    const std::uint8_t* seedColor = blurred.data() + seed * kChannels;
    const int reach = std::clamp(tolerance, 0, kMaxColorDistance);

    // An explicit stack: a recursive fill of a whole window would overflow.
    std::vector<std::uint8_t> mask(static_cast<std::size_t>(width) * height, 0);
    std::vector<std::size_t> pending{seed};
    mask[seed] = 1;

    const auto visit = [&](std::size_t at) {
        if (mask[at] != 0) {
            return;
        }
        const std::uint8_t* color = blurred.data() + at * kChannels;
        int distanceSquared = 0;
        for (int c = 0; c < kChannels; ++c) {
            const int d = color[c] - seedColor[c];
            distanceSquared += d * d;
        }
        if (distanceSquared <= reach * reach) {
            mask[at] = 1;
            pending.push_back(at);
        }
    };

    std::size_t first = seed; // the lowest index is the topmost, then leftmost
    while (!pending.empty()) {
        const std::size_t at = pending.back();
        pending.pop_back();
        ++result.pixelCount;
        first = std::min(first, at);

        const int x = static_cast<int>(at % width);
        const int y = static_cast<int>(at / width);
        if (x == 0 || y == 0 || x == width - 1 || y == height - 1) {
            result.touchedEdge = true;
        }
        if (x > 0) {
            visit(at - 1);
        }
        if (x < width - 1) {
            visit(at + 1);
        }
        if (y > 0) {
            visit(at - width);
        }
        if (y < height - 1) {
            visit(at + width);
        }
    }

    const auto filled = [&](int x, int y) {
        return x >= 0 && y >= 0 && x < width && y < height && mask[static_cast<std::size_t>(y) * width + x] != 0;
    };
    result.ring = traceOuterBoundary(filled, static_cast<int>(first % width), static_cast<int>(first / width));
    return result;
}

} // namespace slideio::viewer::core
