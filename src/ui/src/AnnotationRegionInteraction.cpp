#include "slideio/viewer/ui/AnnotationRegionInteraction.h"

#include "slideio/viewer/core/AnnotationGeometry.h"
#include "slideio/viewer/core/AnnotationMeasurement.h"

#include <QCoreApplication>

#include <algorithm>
#include <cmath>
#include <variant>

namespace slideio::viewer::ui
{

namespace
{

constexpr double kBrushStepFactor = 1.2;
constexpr int kWandToleranceStep = 5;
constexpr const char* kContext = "AnnotationRegionInteraction";

// Whether the rings of `shape` neither cross nor leave one another. Otherwise
// the region arithmetic would resolve it into several pieces.
bool isOnePiece(const core::AnnotationGeometry& shape)
{
    const auto* region = std::get_if<core::RegionGeometry>(&shape);
    return !core::isSelfIntersecting(core::outline(shape))
           && (region == nullptr || core::ringsNested(region->outer, region->holes));
}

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

Qt::KeyboardModifiers modifiersAfterKey(Qt::KeyboardModifiers reported, int key, bool pressed)
{
    if (key == Qt::Key_Alt) {
        reported.setFlag(Qt::AltModifier, pressed);
    } else if (key == Qt::Key_Control) {
        reported.setFlag(Qt::ControlModifier, pressed);
    }
    return reported;
}

StrokeTargetDecision regionStrokeTarget(const core::Annotation* selected, bool pressInsideSelected,
                                        const QString& selectedLayerRefusal, Qt::KeyboardModifiers mods)
{
    const bool candidate = selected != nullptr
                           && (selected->type() == core::AnnotationType::Polygon
                               || selected->type() == core::AnnotationType::Region);
    const bool aimed = pressInsideSelected || mods.testFlag(Qt::ShiftModifier);
    const bool subtract = isSubtractModifier(mods);

    // The ring tests last: they are O(n^2) in the vertices, and a plain press
    // outside the shape makes a new one whatever the answer.
    if (candidate && (aimed || subtract) && !isOnePiece(selected->geometry())) {
        return refused(QCoreApplication::translate(
            kContext, "This shape crosses itself; the brush can only edit a shape that is one piece."));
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
            kContext, "Hold Alt or Ctrl over the selected polygon or region to erase from it."));
    }
    return {};
}

QString regionRefusalMessage(core::RegionRefusal refusal, bool subtract, StrokeTarget target)
{
    switch (refusal) {
    case core::RegionRefusal::WouldSplit:
        if (target == StrokeTarget::NewShape) {
            return QCoreApplication::translate(kContext, "That stroke would leave the shape in two pieces.");
        }
        return subtract ? QCoreApplication::translate(
                              kContext, "Erasing there would split the shape into two; a shape is one piece.")
                        : QCoreApplication::translate(
                              kContext, "Adding there would leave the shape in two pieces; a shape is one piece.");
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

QRect wandDeviceRect(const QRect& window, double devicePixelRatio, QSize framebuffer)
{
    // Edges rather than a corner and a size: rounding those separately can move
    // the far edge by a pixel.
    const auto edge = [devicePixelRatio](int logical, int limit) {
        return std::clamp(static_cast<int>(std::lround(logical * devicePixelRatio)), 0, std::max(0, limit));
    };
    const int left = edge(window.x(), framebuffer.width());
    const int top = edge(window.y(), framebuffer.height());
    const int right = edge(window.x() + window.width(), framebuffer.width());
    const int bottom = edge(window.y() + window.height(), framebuffer.height());
    return QRect(left, top, right - left, bottom - top);
}

QPoint wandSeedInWindow(QPoint seed, const QRect& deviceRect, double devicePixelRatio)
{
    const int x = static_cast<int>(std::lround(seed.x() * devicePixelRatio)) - deviceRect.x();
    const int y = static_cast<int>(std::lround(seed.y() * devicePixelRatio)) - deviceRect.y();
    return QPoint(std::clamp(x, 0, std::max(0, deviceRect.width() - 1)),
                  std::clamp(y, 0, std::max(0, deviceRect.height() - 1)));
}

QPointF wandPixelToScreen(core::PointF pixel, const QRect& deviceRect, double devicePixelRatio)
{
    return QPointF((deviceRect.x() + pixel.x) / devicePixelRatio, (deviceRect.y() + pixel.y) / devicePixelRatio);
}

std::vector<std::uint8_t> wandPixels(const std::vector<std::uint8_t>& rgbaBottomUp, QSize size)
{
    const std::size_t width = static_cast<std::size_t>(std::max(0, size.width()));
    const std::size_t height = static_cast<std::size_t>(std::max(0, size.height()));
    std::vector<std::uint8_t> rgb;
    rgb.reserve(width * height * 3);
    for (std::size_t row = height; row-- > 0;) {
        for (std::size_t x = 0; x < width; ++x) {
            const std::size_t from = (row * width + x) * 4;
            rgb.push_back(rgbaBottomUp[from]);
            rgb.push_back(rgbaBottomUp[from + 1]);
            rgb.push_back(rgbaBottomUp[from + 2]);
        }
    }
    return rgb;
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
