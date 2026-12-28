#include "slideio/viewer/core/AnnotationWand.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <random>
#include <set>
#include <utility>
#include <vector>

using namespace slideio::viewer::core;

namespace
{

struct Image
{
    int width;
    int height;
    std::vector<std::uint8_t> data;

    Image(int w, int h, std::uint8_t r, std::uint8_t g, std::uint8_t b)
        : width(w), height(h), data(static_cast<std::size_t>(w) * h * 3)
    {
        fill(0, 0, w, h, r, g, b);
    }

    /// Pixels x0 <= x < x1, y0 <= y < y1.
    void fill(int x0, int y0, int x1, int y1, std::uint8_t r, std::uint8_t g, std::uint8_t b)
    {
        for (int y = y0; y < y1; ++y) {
            for (int x = x0; x < x1; ++x) {
                const std::size_t at = (static_cast<std::size_t>(y) * width + x) * 3;
                data[at] = r;
                data[at + 1] = g;
                data[at + 2] = b;
            }
        }
    }

    WandImage view() const { return WandImage{width, height, data.data()}; }
};

double shoelace(const PolygonGeometry& ring)
{
    double twice = 0.0;
    const auto& v = ring.vertices;
    for (std::size_t i = 0; i < v.size(); ++i) {
        const PointF& a = v[i];
        const PointF& b = v[(i + 1) % v.size()];
        twice += a.x * b.y - b.x * a.y;
    }
    return std::abs(twice) / 2.0;
}

/// Closed, every edge along one axis, a turn at every vertex and no lattice
/// point visited twice: for a lattice ring that is exactly "simple".
bool isSimpleAxisRing(const PolygonGeometry& ring)
{
    const auto& v = ring.vertices;
    if (!ring.closed || v.size() < 4) {
        return false;
    }
    std::set<std::pair<int, int>> visited;
    for (std::size_t i = 0; i < v.size(); ++i) {
        const PointF& a = v[i];
        const PointF& b = v[(i + 1) % v.size()];
        const PointF& c = v[(i + 2) % v.size()];
        const bool horizontal = a.y == b.y;
        if (horizontal == (a.x == b.x) || horizontal == (b.y == c.y)) {
            return false;
        }
        const int steps = static_cast<int>(std::abs(b.x - a.x) + std::abs(b.y - a.y));
        const int dx = static_cast<int>((b.x - a.x) / steps);
        const int dy = static_cast<int>((b.y - a.y) / steps);
        for (int s = 0; s < steps; ++s) {
            if (!visited.emplace(static_cast<int>(a.x) + s * dx, static_cast<int>(a.y) + s * dy).second) {
                return false;
            }
        }
    }
    return true;
}

bool inside(const PolygonGeometry& ring, double x, double y)
{
    return hitTest(AnnotationGeometry{ring}, PointF{x, y}, 0.0);
}

} // namespace

TEST_CASE("two colours: the seed's region is selected exactly", "[core][AnnotationWand]")
{
    Image image(32, 32, 0, 0, 255);
    image.fill(0, 0, 16, 32, 255, 0, 0);

    // The blur turns column 15 into two thirds red (120 from the seed) and
    // column 16 into one third red (240), so 150 cuts on the real edge.
    const WandResult result = wandRegion(image.view(), 4, 4, 150);
    REQUIRE(result.ring.has_value());
    CHECK(result.pixelCount == 16 * 32);
    CHECK(result.ring->closed);
    CHECK(result.ring->vertices.size() == 4);
    CHECK(shoelace(*result.ring) == 512.0);

    // A tight tolerance stops one column short, at the blurred fringe.
    const WandResult tight = wandRegion(image.view(), 4, 4, 10);
    REQUIRE(tight.ring.has_value());
    CHECK(tight.pixelCount == 15 * 32);
    CHECK(shoelace(*tight.ring) == 480.0);
}

TEST_CASE("ring area equals pixel count on an irregular region", "[core][AnnotationWand]")
{
    // An L of seven 4x4 cells, white on black.
    Image image(40, 40, 0, 0, 0);
    image.fill(8, 8, 12, 24, 255, 255, 255);
    image.fill(12, 20, 24, 24, 255, 255, 255);

    // 220 keeps a blurred pixel with at least five of its nine neighbours in
    // the L. That drops its five convex corner pixels and gains the one in the
    // concave corner: 112 - 5 + 1.
    const WandResult result = wandRegion(image.view(), 9, 12, 220);
    REQUIRE(result.ring.has_value());
    CHECK(result.pixelCount == 108);
    CHECK(shoelace(*result.ring) == 108.0);
    CHECK(isSimpleAxisRing(*result.ring));
    CHECK_FALSE(result.touchedEdge);
    CHECK(inside(*result.ring, 20.5, 21.5));
    CHECK_FALSE(inside(*result.ring, 18.5, 12.5));
}

TEST_CASE("a one-pixel region is a unit square", "[core][AnnotationWand]")
{
    const Image image(1, 1, 10, 20, 30);
    const WandResult result = wandRegion(image.view(), 0, 0, 0);
    REQUIRE(result.ring.has_value());
    CHECK(result.pixelCount == 1);
    CHECK(result.ring->vertices.size() == 4);
    CHECK(shoelace(*result.ring) == 1.0);
    CHECK(result.touchedEdge);
}

TEST_CASE("tolerance grows the region monotonically", "[core][AnnotationWand]")
{
    Image image(64, 8, 0, 0, 0);
    for (int x = 0; x < 64; ++x) {
        const auto v = static_cast<std::uint8_t>(x * 255 / 63);
        image.fill(x, 0, x + 1, 8, v, v, v);
    }
    const std::size_t narrow = wandRegion(image.view(), 0, 0, 10).pixelCount;
    const std::size_t middle = wandRegion(image.view(), 0, 0, 40).pixelCount;
    const std::size_t wide = wandRegion(image.view(), 0, 0, 120).pixelCount;
    CHECK(narrow > 0);
    CHECK(narrow < middle);
    CHECK(middle < wide);

    // A negative tolerance is zero, not its square.
    CHECK(wandRegion(image.view(), 0, 0, -120).pixelCount == wandRegion(image.view(), 0, 0, 0).pixelCount);
    // A huge one takes everything without overflowing.
    CHECK(wandRegion(image.view(), 0, 0, 2000000000).pixelCount == 64 * 8);
}

TEST_CASE("an enclosed island is inside the ring but not counted", "[core][AnnotationWand]")
{
    Image image(20, 20, 255, 0, 0);
    image.fill(8, 8, 12, 12, 0, 0, 255);

    const WandResult result = wandRegion(image.view(), 1, 1, 10);
    REQUIRE(result.ring.has_value());
    // Every pixel whose 3x3 window touches the island is out: 6x6.
    CHECK(result.pixelCount == 400 - 36);
    CHECK(shoelace(*result.ring) == 400.0);
    CHECK(result.ring->vertices.size() == 4);
    CHECK(inside(*result.ring, 9.5, 9.5));
}

TEST_CASE("touchedEdge reports the border", "[core][AnnotationWand]")
{
    Image image(20, 20, 0, 0, 255);
    image.fill(0, 5, 10, 15, 255, 0, 0);
    CHECK(wandRegion(image.view(), 4, 10, 10).touchedEdge);

    Image enclosed(20, 20, 0, 0, 255);
    enclosed.fill(2, 2, 18, 18, 255, 0, 0);
    const WandResult result = wandRegion(enclosed.view(), 10, 10, 10);
    CHECK(result.pixelCount == 14 * 14);
    CHECK_FALSE(result.touchedEdge);
}

TEST_CASE("each of the four borders sets touchedEdge", "[core][AnnotationWand]")
{
    const std::array<std::array<int, 4>, 4> blocks{{{0, 5, 10, 15}, {10, 5, 20, 15}, {5, 0, 15, 10}, {5, 10, 15, 20}}};
    for (const auto& b : blocks) {
        Image image(20, 20, 0, 0, 255);
        image.fill(b[0], b[1], b[2], b[3], 255, 0, 0);
        CHECK(wandRegion(image.view(), (b[0] + b[2]) / 2, (b[1] + b[3]) / 2, 10).touchedEdge);
    }
}

TEST_CASE("the blur bridges a one-pixel speck", "[core][AnnotationWand]")
{
    Image image(20, 20, 255, 0, 0);
    image.fill(10, 5, 11, 6, 0, 0, 255);

    // The raw speck is 360 from the seed. Blurred, its 3x3 neighbourhood is
    // 40.3 from it.
    CHECK(wandRegion(image.view(), 1, 5, 50).pixelCount == 400);
    CHECK(wandRegion(image.view(), 1, 5, 40).pixelCount == 400 - 9);
}

TEST_CASE("seed outside or empty image gives no ring", "[core][AnnotationWand]")
{
    const Image image(8, 8, 1, 2, 3);
    const std::array<WandResult, 6> results{
        wandRegion(image.view(), -1, 0, 10),
        wandRegion(image.view(), 8, 0, 10),
        wandRegion(image.view(), 0, -1, 10),
        wandRegion(image.view(), 0, 8, 10),
        wandRegion(WandImage{}, 0, 0, 10),
        wandRegion(WandImage{8, 8, nullptr}, 0, 0, 10),
    };
    for (const WandResult& result : results) {
        CHECK_FALSE(result.ring.has_value());
        CHECK(result.pixelCount == 0);
        CHECK_FALSE(result.touchedEdge);
    }
}

TEST_CASE("the ring is the simple outer boundary on noisy images", "[core][AnnotationWand]")
{
    // Noise produces what hand-made images miss: regions touching themselves at
    // a corner, and holes open to the outside only through that corner. The
    // expectation is rebuilt here independently: blur, fill, then everything a
    // 4-connected flood from outside cannot reach is inside the ring.
    constexpr int n = 24;
    std::mt19937 random(12345);
    int cornerTouches = 0;
    for (int round = 0; round < 200; ++round) {
        Image image(n, n, 0, 0, 0);
        for (int y = 0; y < n; ++y) {
            for (int x = 0; x < n; ++x) {
                const std::uint8_t v = random() % 4 == 0 ? 255 : 0;
                image.fill(x, y, x + 1, y + 1, v, v, v);
            }
        }
        std::array<int, n * n> grey{};
        for (int y = 0; y < n; ++y) {
            for (int x = 0; x < n; ++x) {
                int sum = 0;
                for (int dy = -1; dy <= 1; ++dy) {
                    for (int dx = -1; dx <= 1; ++dx) {
                        const int sx = std::clamp(x + dx, 0, n - 1);
                        const int sy = std::clamp(y + dy, 0, n - 1);
                        sum += image.data[static_cast<std::size_t>(sy * n + sx) * 3];
                    }
                }
                grey[y * n + x] = sum / 9;
            }
        }
        const int seedX = static_cast<int>(random() % n);
        const int seedY = static_cast<int>(random() % n);
        const int tolerance = 100; // grey levels up to 57 apart, per channel

        // Fill on an (n+2) square so the outside flood has a margin to run in.
        constexpr int m = n + 2;
        std::array<bool, m * m> filled{};
        std::vector<int> stack{(seedY + 1) * m + seedX + 1};
        filled[stack.back()] = true;
        std::size_t count = 0;
        while (!stack.empty()) {
            const int at = stack.back();
            stack.pop_back();
            ++count;
            for (const int next : {at - 1, at + 1, at - m, at + m}) {
                const int x = next % m - 1;
                const int y = next / m - 1;
                if (x < 0 || y < 0 || x >= n || y >= n || filled[next]) {
                    continue;
                }
                const int d = grey[y * n + x] - grey[seedY * n + seedX];
                if (3 * d * d <= tolerance * tolerance) {
                    filled[next] = true;
                    stack.push_back(next);
                }
            }
        }
        std::array<bool, m * m> outside{};
        stack = {0};
        outside[0] = true;
        while (!stack.empty()) {
            const int at = stack.back();
            stack.pop_back();
            for (const int next : {at - 1, at + 1, at - m, at + m}) {
                if (next < 0 || next >= m * m || std::abs(next % m - at % m) > 1 || filled[next] || outside[next]) {
                    continue;
                }
                outside[next] = true;
                stack.push_back(next);
            }
        }
        for (int y = 0; y + 1 < m; ++y) {
            for (int x = 0; x + 1 < m; ++x) {
                const bool a = filled[y * m + x];
                const bool b = filled[y * m + x + 1];
                const bool c = filled[(y + 1) * m + x];
                const bool d = filled[(y + 1) * m + x + 1];
                cornerTouches += (a == d && b == c && a != b) ? 1 : 0;
            }
        }

        const WandResult result = wandRegion(image.view(), seedX, seedY, tolerance);
        REQUIRE(result.ring.has_value());
        REQUIRE(result.pixelCount == count);
        REQUIRE(isSimpleAxisRing(*result.ring));
        std::size_t enclosed = 0;
        for (int y = 0; y < n; ++y) {
            for (int x = 0; x < n; ++x) {
                const bool expected = !outside[(y + 1) * m + x + 1];
                enclosed += expected ? 1 : 0;
                REQUIRE(inside(*result.ring, x + 0.5, y + 0.5) == expected);
            }
        }
        REQUIRE(shoelace(*result.ring) == static_cast<double>(enclosed));
    }
    CHECK(cornerTouches > 0);
}

TEST_CASE("a window-sized comb is traced", "[core][AnnotationWand]")
{
    // The longest boundary a 256 px window can hold, roughly.
    Image image(256, 256, 255, 0, 0);
    for (int x = 4; x + 4 <= 256; x += 8) {
        image.fill(x, 4, x + 4, 256, 0, 0, 255);
    }
    const WandResult result = wandRegion(image.view(), 0, 0, 10);
    REQUIRE(result.ring.has_value());
    CHECK(isSimpleAxisRing(*result.ring));
    CHECK(shoelace(*result.ring) == static_cast<double>(result.pixelCount));
}
