#include "slideio/viewer/ui/AnnotationRegionInteraction.h"

#include "slideio/viewer/core/AnnotationGeometry.h"
#include "slideio/viewer/core/AnnotationMeasurement.h"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

using namespace slideio::viewer;
using namespace slideio::viewer::ui;

namespace
{

const char* const kEraseText = "Hold Alt or Ctrl over the selected polygon or region to erase from it.";
const char* const kCrossingText = "This shape crosses itself; the brush can only edit a shape that is one piece.";

core::Annotation square()
{
    return core::Annotation(
        "a1", core::PolygonGeometry{{{0.0, 0.0}, {100.0, 0.0}, {100.0, 100.0}, {0.0, 100.0}}, true});
}

core::Annotation bowTie()
{
    return core::Annotation(
        "a2", core::PolygonGeometry{{{0.0, 0.0}, {100.0, 100.0}, {100.0, 0.0}, {0.0, 100.0}}, true});
}

core::Annotation rectangle()
{
    return core::Annotation("a3", core::RectangleGeometry{core::PointF{0.0, 0.0}, core::PointF{100.0, 100.0}});
}

/// A 10 x 10 square with one hole.
core::Annotation holedSquare(core::Ring hole)
{
    return core::Annotation(
        "a5", core::RegionGeometry{{{0.0, 0.0}, {10.0, 0.0}, {10.0, 10.0}, {0.0, 10.0}}, {std::move(hole)}});
}

} // namespace

TEST_CASE("a closed polygon pressed inside is EditSelected", "[ui][AnnotationRegionInteraction]")
{
    const core::Annotation shape = square();
    const auto decision = regionStrokeTarget(&shape, true, QString(), Qt::NoModifier);
    CHECK(decision.target == StrokeTarget::EditSelected);
    CHECK(decision.refusal.isEmpty());
    CHECK(regionStrokeTarget(&shape, true, QString(), Qt::AltModifier).target == StrokeTarget::EditSelected);
    CHECK(regionStrokeTarget(&shape, true, QString(), Qt::ControlModifier).target == StrokeTarget::EditSelected);
}

TEST_CASE("Shift edits the selected polygon from outside", "[ui][AnnotationRegionInteraction]")
{
    const core::Annotation shape = square();
    CHECK(regionStrokeTarget(&shape, false, QString(), Qt::ShiftModifier).target == StrokeTarget::EditSelected);
}

TEST_CASE("outside without Shift is NewShape", "[ui][AnnotationRegionInteraction]")
{
    const core::Annotation shape = square();
    CHECK(regionStrokeTarget(&shape, false, QString(), Qt::NoModifier).target == StrokeTarget::NewShape);
}

TEST_CASE("a selected rectangle is never a target", "[ui][AnnotationRegionInteraction]")
{
    const core::Annotation shape = rectangle();
    CHECK(regionStrokeTarget(&shape, true, QString(), Qt::NoModifier).target == StrokeTarget::NewShape);
    const auto erase = regionStrokeTarget(&shape, true, QString(), Qt::AltModifier);
    CHECK(erase.target == StrokeTarget::Refused);
    CHECK(erase.refusal == QString(kEraseText));
}

TEST_CASE("a selected open trace is never a target", "[ui][AnnotationRegionInteraction]")
{
    // The same geometry type as the editable shape; only the flag differs.
    const core::Annotation shape(
        "a4", core::PolygonGeometry{{{0.0, 0.0}, {100.0, 0.0}, {100.0, 100.0}, {0.0, 100.0}}, false});
    CHECK(regionStrokeTarget(&shape, true, QString(), Qt::NoModifier).target == StrokeTarget::NewShape);
    const auto erase = regionStrokeTarget(&shape, true, QString(), Qt::AltModifier);
    CHECK(erase.target == StrokeTarget::Refused);
    CHECK(erase.refusal == QString(kEraseText));
}

TEST_CASE("no selection with a subtract modifier is Refused with the erase text", "[ui][AnnotationRegionInteraction]")
{
    for (const Qt::KeyboardModifier modifier : {Qt::AltModifier, Qt::ControlModifier}) {
        const auto decision = regionStrokeTarget(nullptr, false, QString(), modifier);
        CHECK(decision.target == StrokeTarget::Refused);
        CHECK(decision.refusal == QString(kEraseText));
    }
    CHECK(regionStrokeTarget(nullptr, false, QString(), Qt::NoModifier).target == StrokeTarget::NewShape);
}

TEST_CASE("a locked layer refusal wins", "[ui][AnnotationRegionInteraction]")
{
    const core::Annotation shape = square();
    const QString locked("The layer is locked.");
    for (const Qt::KeyboardModifier modifier : {Qt::NoModifier, Qt::AltModifier}) {
        const auto decision = regionStrokeTarget(&shape, true, locked, modifier);
        CHECK(decision.target == StrokeTarget::Refused);
        CHECK(decision.refusal == locked);
    }
    // A stroke that does not touch the selected shape is not held to its layer.
    CHECK(regionStrokeTarget(&shape, false, locked, Qt::NoModifier).target == StrokeTarget::NewShape);
}

TEST_CASE("a self-intersecting polygon is refused as a target", "[ui][AnnotationRegionInteraction]")
{
    const core::Annotation shape = bowTie();

    const auto inside = regionStrokeTarget(&shape, true, QString(), Qt::NoModifier);
    CHECK(inside.target == StrokeTarget::Refused);
    CHECK(inside.refusal == QString(kCrossingText));

    CHECK(regionStrokeTarget(&shape, false, QString(), Qt::NoModifier).target == StrokeTarget::NewShape);

    // The crossing refusal wins over the erase refusal.
    const auto erase = regionStrokeTarget(&shape, false, QString(), Qt::AltModifier);
    CHECK(erase.target == StrokeTarget::Refused);
    CHECK(erase.refusal == QString(kCrossingText));

    CHECK(regionStrokeTarget(&shape, false, QString(), Qt::ControlModifier).refusal == QString(kCrossingText));
    CHECK(regionStrokeTarget(&shape, false, QString(), Qt::ShiftModifier).refusal == QString(kCrossingText));
}

TEST_CASE("a selected region pressed inside is EditSelected", "[ui][AnnotationRegionInteraction]")
{
    const core::Annotation shape = holedSquare({{3.0, 3.0}, {6.0, 3.0}, {6.0, 6.0}, {3.0, 6.0}});
    for (const Qt::KeyboardModifier modifier : {Qt::NoModifier, Qt::AltModifier, Qt::ControlModifier}) {
        const auto decision = regionStrokeTarget(&shape, true, QString(), modifier);
        CHECK(decision.target == StrokeTarget::EditSelected);
        CHECK(decision.refusal.isEmpty());
    }
    CHECK(regionStrokeTarget(&shape, false, QString(), Qt::ShiftModifier).target == StrokeTarget::EditSelected);
    CHECK(regionStrokeTarget(&shape, false, QString(), Qt::NoModifier).target == StrokeTarget::NewShape);
}

TEST_CASE("a region whose hole touches the outer ring is still a target", "[ui][AnnotationRegionInteraction]")
{
    // The diamond's left corner lies on the square's left edge.
    const core::Annotation shape = holedSquare({{0.0, 5.0}, {2.0, 3.0}, {4.0, 5.0}, {2.0, 7.0}});
    const auto decision = regionStrokeTarget(&shape, true, QString(), Qt::NoModifier);
    CHECK(decision.target == StrokeTarget::EditSelected);
    CHECK(decision.refusal.isEmpty());
}

TEST_CASE("a region whose hole crosses the outer ring is refused", "[ui][AnnotationRegionInteraction]")
{
    const core::Annotation shape = holedSquare({{8.0, 3.0}, {12.0, 3.0}, {12.0, 6.0}, {8.0, 6.0}});
    const auto decision = regionStrokeTarget(&shape, true, QString(), Qt::NoModifier);
    CHECK(decision.target == StrokeTarget::Refused);
    CHECK(decision.refusal == QString(kCrossingText));
}

TEST_CASE("a region whose rings are not nested is refused, though none cross", "[ui][AnnotationRegionInteraction]")
{
    // A hole beside the outer ring: a stamp would be refused as a split.
    const core::Annotation shape = holedSquare({{20.0, 3.0}, {23.0, 3.0}, {23.0, 6.0}, {20.0, 6.0}});
    REQUIRE_FALSE(core::isSelfIntersecting(core::outline(shape.geometry())));
    for (const Qt::KeyboardModifier modifier : {Qt::NoModifier, Qt::AltModifier}) {
        const auto decision = regionStrokeTarget(&shape, true, QString(), modifier);
        CHECK(decision.target == StrokeTarget::Refused);
        CHECK(decision.refusal == QString(kCrossingText));
        CHECK_FALSE(decision.pansWhenRefused);
    }
    CHECK(regionStrokeTarget(&shape, false, QString(), Qt::NoModifier).target == StrokeTarget::NewShape);
}

TEST_CASE("brushRadiusSlide converts a screen diameter to a slide radius", "[ui][AnnotationRegionInteraction]")
{
    CHECK(brushRadiusSlide(40, 2.0) == 10.0);
    CHECK(brushRadiusSlide(40, 0.5) == 40.0);
    CHECK(brushRadiusSlide(40, 0.0) == 0.0);
}

TEST_CASE("wandWindow centres and clamps", "[ui][AnnotationRegionInteraction]")
{
    const QSize viewport(1200, 900);
    CHECK(wandWindow(QPoint(500, 400), viewport) == QRect(372, 272, 256, 256));
    CHECK(wandWindow(QPoint(10, 10), viewport) == QRect(0, 0, 256, 256));
    CHECK(wandWindow(QPoint(1190, 890), viewport) == QRect(944, 644, 256, 256));
    CHECK(wandWindow(QPoint(100, 75), QSize(200, 150)) == QRect(0, 0, 200, 150));
}

TEST_CASE("wandDeviceRect scales the window to device pixels", "[ui][AnnotationRegionInteraction]")
{
    const QRect window(372, 272, 256, 256);
    CHECK(wandDeviceRect(window, 1.0, QSize(1200, 900)) == QRect(372, 272, 256, 256));
    CHECK(wandDeviceRect(window, 1.5, QSize(1800, 1350)) == QRect(558, 408, 384, 384));
    CHECK(wandDeviceRect(window, 2.0, QSize(2400, 1800)) == QRect(744, 544, 512, 512));
}

TEST_CASE("wandDeviceRect never leaves the framebuffer", "[ui][AnnotationRegionInteraction]")
{
    // 1201 x 901 at 1.5 is 1801.5 x 1351.5, which the frame truncates and the
    // window's far edge would round up.
    const QRect corner = wandWindow(QPoint(1200, 900), QSize(1201, 901));
    REQUIRE(corner == QRect(945, 645, 256, 256));
    const QRect device = wandDeviceRect(corner, 1.5, QSize(1801, 1351));
    // 1417.5 and 967.5: rounded, not truncated.
    CHECK(device.x() == 1418);
    CHECK(device.y() == 968);
    CHECK(device.x() + device.width() == 1801);
    CHECK(device.y() + device.height() == 1351);
    CHECK(wandDeviceRect(QRect(), 1.5, QSize(1801, 1351)).isEmpty());
    CHECK(wandDeviceRect(QRect(10, 10, 20, 20), 1.0, QSize(0, 0)).isEmpty());
}

TEST_CASE("wandSeedInWindow finds the pixel under the cursor", "[ui][AnnotationRegionInteraction]")
{
    CHECK(wandSeedInWindow(QPoint(500, 400), QRect(372, 272, 256, 256), 1.0) == QPoint(128, 128));
    CHECK(wandSeedInWindow(QPoint(500, 400), QRect(558, 408, 384, 384), 1.5) == QPoint(192, 192));
    CHECK(wandSeedInWindow(QPoint(500, 400), QRect(744, 544, 512, 512), 2.0) == QPoint(256, 256));
    // 1798.5 and 1348.5: rounded, not truncated.
    CHECK(wandSeedInWindow(QPoint(1199, 899), QRect(1418, 968, 383, 383), 1.5) == QPoint(381, 381));
}

TEST_CASE("wandSeedInWindow stays inside at the window's edge", "[ui][AnnotationRegionInteraction]")
{
    CHECK(wandSeedInWindow(QPoint(0, 0), QRect(0, 0, 384, 384), 1.5) == QPoint(0, 0));
    // 1200 * 1.5 is column 1800, the last one of a frame 1801 wide.
    CHECK(wandSeedInWindow(QPoint(1200, 900), QRect(1418, 968, 383, 383), 1.5) == QPoint(382, 382));
    // Beyond it, as when the widget shrank after the press.
    CHECK(wandSeedInWindow(QPoint(1300, 1000), QRect(1418, 968, 383, 383), 1.5) == QPoint(382, 382));
}

TEST_CASE("wandPixelToScreen undoes wandDeviceRect", "[ui][AnnotationRegionInteraction]")
{
    CHECK(wandPixelToScreen({0.0, 0.0}, QRect(372, 272, 256, 256), 1.0) == QPointF(372.0, 272.0));
    CHECK(wandPixelToScreen({384.0, 384.0}, QRect(558, 408, 384, 384), 1.5) == QPointF(628.0, 528.0));
    CHECK(wandPixelToScreen({512.0, 256.0}, QRect(744, 544, 512, 512), 2.0) == QPointF(628.0, 400.0));
    // A window whose corner had to round: the pixel's own position, not the
    // window's.
    CHECK(wandPixelToScreen({1.0, 2.0}, QRect(2, 4, 10, 10), 1.5) == QPointF(2.0, 4.0));
}

TEST_CASE("wandPixels flips the rows and drops alpha", "[ui][AnnotationRegionInteraction]")
{
    const std::vector<std::uint8_t> bottomUp{1, 2, 3, 99, 4,  5,  6,  99,  // bottom row
                                             7, 8, 9, 99, 10, 11, 12, 99}; // top row
    CHECK(wandPixels(bottomUp, QSize(2, 2)) == std::vector<std::uint8_t>{7, 8, 9, 10, 11, 12, 1, 2, 3, 4, 5, 6});
    CHECK(wandPixels({}, QSize(0, 0)).empty());
}

TEST_CASE("steppedBrushDiameter steps by a fifth and clamps", "[ui][AnnotationRegionInteraction]")
{
    CHECK(steppedBrushDiameter(40, 1) == 48);
    CHECK(steppedBrushDiameter(40, -1) == 33);
    CHECK(steppedBrushDiameter(400, 1) == 400);
    CHECK(steppedBrushDiameter(4, -1) == 4);
    CHECK(steppedBrushDiameter(5, -1) == 4);
    CHECK(steppedBrushDiameter(40, 2) == 58);
    CHECK(steppedBrushDiameter(40, 0) == 40);
}

TEST_CASE("steppedWandTolerance steps by five and clamps", "[ui][AnnotationRegionInteraction]")
{
    CHECK(steppedWandTolerance(25, 1) == 30);
    CHECK(steppedWandTolerance(25, -1) == 20);
    CHECK(steppedWandTolerance(118, 1) == 120);
    CHECK(steppedWandTolerance(3, -1) == 1);
}

TEST_CASE("Ctrl+wheel adjusts only the region tools", "[ui][AnnotationRegionInteraction]")
{
    CHECK(wheelAdjustsRegionTool(AnnotationTool::Brush, Qt::ControlModifier));
    CHECK(wheelAdjustsRegionTool(AnnotationTool::Wand, Qt::ControlModifier));
    CHECK_FALSE(wheelAdjustsRegionTool(AnnotationTool::Brush, Qt::NoModifier));
    CHECK_FALSE(wheelAdjustsRegionTool(AnnotationTool::Rectangle, Qt::ControlModifier));
}

TEST_CASE("a refused stamp says why and a stamp that changed nothing is silent", "[ui][AnnotationRegionInteraction]")
{
    using core::RegionRefusal;
    constexpr StrokeTarget kEdit = StrokeTarget::EditSelected;
    CHECK(regionRefusalMessage(RegionRefusal::WouldSplit, true, kEdit)
          == "Erasing there would split the shape into two; a shape is one piece.");
    CHECK(regionRefusalMessage(RegionRefusal::WouldEmpty, true, kEdit)
          == "Erasing everything is not allowed; delete the annotation instead.");
    CHECK(regionRefusalMessage(RegionRefusal::NoChange, true, kEdit).isEmpty());
    CHECK(regionRefusalMessage(RegionRefusal::None, false, kEdit).isEmpty());
}

TEST_CASE("a refused addition is not described as erasing", "[ui][AnnotationRegionInteraction]")
{
    // The arithmetic gives one answer for a stamp apart from the shape, as a
    // Shift+drag from outside begins, and for one that touches it and closes a
    // chain of touching rings, so the text must be true of both.
    CHECK(regionRefusalMessage(core::RegionRefusal::WouldSplit, false, StrokeTarget::EditSelected)
          == "Adding there would leave the shape in two pieces; a shape is one piece.");
}

TEST_CASE("a refused addition to a new shape does not mention a selected one", "[ui][AnnotationRegionInteraction]")
{
    // A wand drag whose next sample does not reach the first one's region.
    CHECK(regionRefusalMessage(core::RegionRefusal::WouldSplit, false, StrokeTarget::NewShape)
          == "That stroke would leave the shape in two pieces.");
}

TEST_CASE("a press refused by the selected shape's layer pans", "[ui][AnnotationRegionInteraction]")
{
    const core::Annotation shape = square();
    const auto decision = regionStrokeTarget(&shape, true, QString("The layer is locked."), Qt::NoModifier);
    REQUIRE(decision.target == StrokeTarget::Refused);
    CHECK(decision.pansWhenRefused);
}

TEST_CASE("an erase with no target does not pan", "[ui][AnnotationRegionInteraction]")
{
    // On a locked layer too: outside the shape, the lock is not what refused it.
    const core::Annotation shape = square();
    const auto none = regionStrokeTarget(nullptr, false, QString(), Qt::AltModifier);
    REQUIRE(none.target == StrokeTarget::Refused);
    CHECK_FALSE(none.pansWhenRefused);
    const auto outside = regionStrokeTarget(&shape, false, QString("The layer is locked."), Qt::AltModifier);
    REQUIRE(outside.target == StrokeTarget::Refused);
    CHECK_FALSE(outside.pansWhenRefused);
}

TEST_CASE("a press on a shape that crosses itself does not pan", "[ui][AnnotationRegionInteraction]")
{
    const core::Annotation shape = bowTie();
    const auto decision = regionStrokeTarget(&shape, true, QString("The layer is locked."), Qt::NoModifier);
    REQUIRE(decision.target == StrokeTarget::Refused);
    CHECK_FALSE(decision.pansWhenRefused);
}

TEST_CASE("a subtract key counts from its own press to its own release", "[ui][AnnotationRegionInteraction]")
{
    // Whether or not the event already reports the key: the brush circle
    // turned dashed one event late when it was taken as reported.
    for (const auto& [key, flag] : {std::pair{Qt::Key_Alt, Qt::AltModifier},
                                    std::pair{Qt::Key_Control, Qt::ControlModifier}}) {
        CHECK(isSubtractModifier(modifiersAfterKey(Qt::NoModifier, key, true)));
        CHECK(isSubtractModifier(modifiersAfterKey(flag, key, true)));
        CHECK_FALSE(isSubtractModifier(modifiersAfterKey(flag, key, false)));
        CHECK_FALSE(isSubtractModifier(modifiersAfterKey(Qt::NoModifier, key, false)));
    }
}

TEST_CASE("releasing one subtract key keeps the other", "[ui][AnnotationRegionInteraction]")
{
    const Qt::KeyboardModifiers both = Qt::AltModifier | Qt::ControlModifier;
    CHECK(modifiersAfterKey(both, Qt::Key_Alt, false) == Qt::KeyboardModifiers(Qt::ControlModifier));
}

TEST_CASE("another key leaves the modifiers as reported", "[ui][AnnotationRegionInteraction]")
{
    CHECK(modifiersAfterKey(Qt::AltModifier, Qt::Key_B, true) == Qt::KeyboardModifiers(Qt::AltModifier));
    CHECK(modifiersAfterKey(Qt::NoModifier, Qt::Key_B, false) == Qt::KeyboardModifiers(Qt::NoModifier));
}
