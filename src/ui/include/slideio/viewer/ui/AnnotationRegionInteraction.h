#pragma once

#include "slideio/viewer/core/Annotation.h"
#include "slideio/viewer/core/AnnotationRegion.h"
#include "slideio/viewer/ui/AnnotationInteraction.h"

#include <QPoint>
#include <QPointF>
#include <QRect>
#include <QSize>
#include <QString>
#include <Qt>

#include <cstdint>
#include <vector>

/// The decisions behind the Brush and Wand tools, pure for the same reason as
/// AnnotationInteraction: no test binary creates a QApplication.
namespace slideio::viewer::ui
{

/// Brush diameter and wand window are in screen pixels, so a tool covers the
/// same patch of the screen at 1x and at 40x.
constexpr int kDefaultBrushDiameterPx = 40;
constexpr int kBrushDiameterMinPx = 4;
constexpr int kBrushDiameterMaxPx = 400;

/// Largest distance from the seed colour the wand accepts: Euclidean, over R, G
/// and B together, so it reaches about 442.
constexpr int kDefaultWandTolerance = 25;
constexpr int kWandToleranceMin = 1;
constexpr int kWandToleranceMax = 120;

/// Side of the square of displayed pixels one wand sample floods.
constexpr int kWandWindowPx = 256;

/// How far the cursor travels before a wand drag samples again.
constexpr double kWandResampleScreenPx = 8.0;

/// Simplification tolerance for a new brushed shape, at commit.
constexpr double kSimplifyScreenPx = 0.5;

/// Simplification tolerance for one wand stamp: above half a pixel, so the
/// pixel-edge staircase of a flood fill collapses.
constexpr double kWandStampSimplifyPx = 0.75;

/// What a brush or wand stroke does, decided once at the press.
enum class StrokeTarget
{
    NewShape,
    EditSelected,
    Refused,
};

struct StrokeTargetDecision
{
    StrokeTarget target = StrokeTarget::NewShape;
    /// Why the press was refused; empty otherwise.
    QString refusal;
    /// Whether the refused press pans instead. A locked layer refuses a brush
    /// press as it refuses a move, and that pans; the other refusals are about
    /// the stroke itself, and start nothing.
    bool pansWhenRefused = false;
};

[[nodiscard]] bool isRegionTool(AnnotationTool tool);

/// Alt for QuPath parity, and Ctrl because default GNOME and KDE take
/// Alt+left-drag for moving windows, so it never reaches the viewport.
[[nodiscard]] bool isSubtractModifier(Qt::KeyboardModifiers mods);

/// The modifiers held once `key` has gone down or up, given what its event
/// reported. Set from the key itself, because the state around a modifier's own
/// key event can still be the one from before it.
[[nodiscard]] Qt::KeyboardModifiers modifiersAfterKey(Qt::KeyboardModifiers reported, int key, bool pressed);

/// Only the selected closed polygon or region is ever edited, and only by a
/// press inside it or with Shift. `pressInsideSelected` is core::hitTestOuter's
/// answer: inside the OUTER ring, or on it within the hit tolerance. A press in
/// a hole therefore counts as inside, so brushing a hole closed edits the region
/// instead of starting a new shape on top of it. Starting inside an unselected
/// shape makes a new one, so the brush never edits whatever happens to lie under
/// a stroke's first pixel.
///
/// A shape that crosses itself is refused up front: the region arithmetic
/// resolves a bow-tie into separate pieces, so every stroke on it that does not
/// bridge them would be refused at the end as a split. So is a region whose
/// rings cross or are not nested; rings that only touch are accepted.
///
/// `selected` may be null. `selectedLayerRefusal` is empty when the selected
/// shape's layer accepts edits.
[[nodiscard]] StrokeTargetDecision regionStrokeTarget(const core::Annotation* selected, bool pressInsideSelected,
                                                      const QString& selectedLayerRefusal,
                                                      Qt::KeyboardModifiers mods);

/// What the status bar says about a stamp the region arithmetic refused. Empty
/// for None and for NoChange, which are silent: a stamp that never touched the
/// shape refused the user nothing. A split has three wordings: an
/// addition can be refused as a split too, and nothing is being erased there;
/// and a new shape has no selected one to speak of. The addition's is the same
/// for a stamp apart from the shape and for one that touches it and closes a
/// chain of touching rings, because the arithmetic does not tell them apart.
[[nodiscard]] QString regionRefusalMessage(core::RegionRefusal refusal, bool subtract, StrokeTarget target);

/// Brush radius in slide units. 0 for a non-positive scale rather than
/// dividing by it.
[[nodiscard]] double brushRadiusSlide(int diameterPx, double viewportScale);

/// The `windowPx` square centred on `cursor`, shifted to stay inside the
/// viewport, and shrunk only when the viewport itself is smaller.
[[nodiscard]] QRect wandWindow(QPoint cursor, QSize viewportSize, int windowPx = kWandWindowPx);

/// `window` in device pixels, y down, kept inside `framebuffer`: at a fractional
/// device pixel ratio the rounded edges can fall one pixel outside it, where
/// what glReadPixels returns is undefined.
[[nodiscard]] QRect wandDeviceRect(const QRect& window, double devicePixelRatio, QSize framebuffer);

/// The device pixel of `deviceRect` under the screen position `seed`, relative
/// to its corner and kept inside it.
[[nodiscard]] QPoint wandSeedInWindow(QPoint seed, const QRect& deviceRect, double devicePixelRatio);

/// The screen position of `pixel`, given relative to the corner of `deviceRect`.
[[nodiscard]] QPointF wandPixelToScreen(core::PointF pixel, const QRect& deviceRect, double devicePixelRatio);

/// What glReadPixels returns -- RGBA, bottom row first, tightly packed -- as the
/// RGB, top row first, that core::wandRegion takes. Alpha is dropped.
[[nodiscard]] std::vector<std::uint8_t> wandPixels(const std::vector<std::uint8_t>& rgbaBottomUp, QSize size);

/// The diameter after `wheelSteps` notches: a fifth larger or smaller each, so
/// the step feels the same at 4 px and at 400 px, and never less than 1 px.
[[nodiscard]] int steppedBrushDiameter(int current, int wheelSteps);

/// The tolerance after `wheelSteps` notches of 5 each.
[[nodiscard]] int steppedWandTolerance(int current, int wheelSteps);

/// Ctrl+wheel sizes a region tool instead of zooming. Not `[` and `]`, which a
/// German keyboard layout cannot reach.
[[nodiscard]] bool wheelAdjustsRegionTool(AnnotationTool tool, Qt::KeyboardModifiers mods);

} // namespace slideio::viewer::ui
