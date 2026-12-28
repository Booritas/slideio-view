#include "slideio/viewer/ui/AnnotationRegionInteraction.h"

#include <catch2/catch_test_macros.hpp>

#include <string>

using namespace slideio::viewer;
using namespace slideio::viewer::ui;

namespace
{

const char* const kEraseText = "Hold Alt or Ctrl over the selected polygon to erase from it.";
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
    CHECK(regionRefusalMessage(RegionRefusal::WouldSplit, true)
          == "Erasing there would split the shape into two; a shape is one piece.");
    CHECK(regionRefusalMessage(RegionRefusal::WouldMakeHole, true)
          == "That would make a hole; holes are not supported yet.");
    CHECK(regionRefusalMessage(RegionRefusal::WouldMakeHole, false)
          == "That would make a hole; holes are not supported yet.");
    CHECK(regionRefusalMessage(RegionRefusal::WouldEmpty, true)
          == "Erasing everything is not allowed; delete the annotation instead.");
    CHECK(regionRefusalMessage(RegionRefusal::NoChange, true).isEmpty());
    CHECK(regionRefusalMessage(RegionRefusal::None, false).isEmpty());
}

TEST_CASE("a refused addition is not described as erasing", "[ui][AnnotationRegionInteraction]")
{
    // Shift+drag starting outside the selected shape: the first stamps are
    // disjoint from it, which the arithmetic also reports as a split.
    CHECK(regionRefusalMessage(core::RegionRefusal::WouldSplit, false)
          == "That does not touch the selected shape; a shape is one piece.");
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
