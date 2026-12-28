#include "slideio/viewer/ui/AnnotationRegionInteraction.h"

#include "slideio/viewer/core/AnnotationGeometry.h"
#include "slideio/viewer/core/AnnotationMeasurement.h"

#include <QCoreApplication>

#include <algorithm>
#include <cmath>

namespace slideio::viewer::ui
{

namespace
{

constexpr double kBrushStepFactor = 1.2;
constexpr int kWandToleranceStep = 5;
constexpr const char* kContext = "AnnotationRegionInteraction";

StrokeTargetDecision refused(const QString& reason, bool pans = false)
{
    return {StrokeTarget::Refused, reason, pans};
}

} // namespace

bool isRegionTool(AnnotationTool tool)
{
    return tool == AnnotationTool::Brush || tool == AnnotationTool::Wand;
}

bool isSubtractModifier(Qt::KeyboardModifiers mods)
{
    return mods.testFlag(Qt::AltModifier) || mods.testFlag(Qt::ControlModifier);
}

StrokeTargetDecision regionStrokeTarget(const core::Annotation* selected, bool pressInsideSelected,
                                        const QString& selectedLayerRefusal, Qt::KeyboardModifiers mods)
{
    const bool candidate =
        selected != nullptr && core::typeOf(selected->geometry()) == core::AnnotationType::Polygon;
    const bool aimed = pressInsideSelected || mods.testFlag(Qt::ShiftModifier);
    const bool subtract = isSubtractModifier(mods);

    if (candidate && core::isSelfIntersecting(core::outline(selected->geometry()))) {
        if (aimed || subtract) {
            return refused(QCoreApplication::translate(
                kContext, "This shape crosses itself; the brush can only edit a shape that is one piece."));
        }
        return {};
    }

    if (candidate && aimed) {
        if (!selectedLayerRefusal.isEmpty()) {
            return refused(selectedLayerRefusal, /*pans=*/true);
        }
        return {StrokeTarget::EditSelected, QString(), false};
    }

    // A subtract has nothing to make, so without a target it says how to get one.
    if (subtract) {
        return refused(QCoreApplication::translate(
            kContext, "Hold Alt or Ctrl over the selected polygon to erase from it."));
    }
    return {};
}

QString regionRefusalMessage(core::RegionRefusal refusal, bool subtract)
{
    switch (refusal) {
    case core::RegionRefusal::WouldSplit:
        return subtract ? QCoreApplication::translate(
                              kContext, "Erasing there would split the shape into two; a shape is one piece.")
                        : QCoreApplication::translate(
                              kContext, "That does not touch the selected shape; a shape is one piece.");
    case core::RegionRefusal::WouldMakeHole:
        return QCoreApplication::translate(kContext, "That would make a hole; holes are not supported yet.");
    case core::RegionRefusal::WouldEmpty:
        return QCoreApplication::translate(
            kContext, "Erasing everything is not allowed; delete the annotation instead.");
    case core::RegionRefusal::None:
    case core::RegionRefusal::NoChange:
        break;
    }
    return {};
}

double brushRadiusSlide(int diameterPx, double viewportScale)
{
    if (viewportScale <= 0.0) {
        return 0.0;
    }
    return diameterPx / 2.0 / viewportScale;
}

QRect wandWindow(QPoint cursor, QSize viewportSize, int windowPx)
{
    const int width = std::max(0, std::min(windowPx, viewportSize.width()));
    const int height = std::max(0, std::min(windowPx, viewportSize.height()));
    const int x = std::clamp(cursor.x() - windowPx / 2, 0, std::max(0, viewportSize.width() - width));
    const int y = std::clamp(cursor.y() - windowPx / 2, 0, std::max(0, viewportSize.height() - height));
    return QRect(x, y, width, height);
}

int steppedBrushDiameter(int current, int wheelSteps)
{
    int diameter = std::clamp(current, kBrushDiameterMinPx, kBrushDiameterMaxPx);
    const int direction = wheelSteps > 0 ? 1 : -1;
    for (int remaining = wheelSteps; remaining != 0; remaining -= direction) {
        const double scaled = direction > 0 ? diameter * kBrushStepFactor : diameter / kBrushStepFactor;
        int next = static_cast<int>(std::lround(scaled));
        if (next == diameter) {
            next += direction;
        }
        next = std::clamp(next, kBrushDiameterMinPx, kBrushDiameterMaxPx);
        if (next == diameter) {
            break;
        }
        diameter = next;
    }
    return diameter;
}

int steppedWandTolerance(int current, int wheelSteps)
{
    const long long stepped = current + static_cast<long long>(wheelSteps) * kWandToleranceStep;
    return static_cast<int>(std::clamp<long long>(stepped, kWandToleranceMin, kWandToleranceMax));
}

bool wheelAdjustsRegionTool(AnnotationTool tool, Qt::KeyboardModifiers mods)
{
    return isRegionTool(tool) && mods.testFlag(Qt::ControlModifier);
}

} // namespace slideio::viewer::ui
