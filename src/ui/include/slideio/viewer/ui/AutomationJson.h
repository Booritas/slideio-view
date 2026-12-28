#pragma once

#include "slideio/viewer/app/JsonRpc.h"
#include "slideio/viewer/core/Annotation.h"
#include "slideio/viewer/core/AnnotationLayer.h"
#include "slideio/viewer/core/Calibration.h"
#include "slideio/viewer/core/ResultsAttachment.h"
#include "slideio/viewer/core/ResultsSource.h"
#include "slideio/viewer/core/Types.h"

#include <QByteArray>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QSize>
#include <QString>

#include <optional>
#include <string>
#include <vector>

/// The pure half of the automation commands: core structs to JSON, and command
/// parameters to checked values. Every refusal is a CommandError with
/// kInvalidParams or kNotFound whose data["detail"] names the field or item.
/// A field that is present but null is refused like any other wrong type,
/// except where null is said to mean something.
namespace slideio::viewer::ui
{

namespace jsonrpc = slideio::viewer::app::jsonrpc;

constexpr int kProtocolVersion = 1;
constexpr int kDefaultSnapshotMaxEdge = 1500;
constexpr int kMaxSnapshotMaxEdge = 4096;
constexpr int kDefaultSnapshotWaitMs = 5000;
constexpr double kDefaultNavigateMargin = 0.05;
constexpr double kMaxNavigateMargin = 0.45;
constexpr double kMaxChannelIntensity = 4.0;

/// The kInvalidParams refusal of the parameter `name`.
[[nodiscard]] jsonrpc::CommandError invalidParam(const QString& name, const QString& message);
/// "There is no <item>.", as kNotFound with the item as its detail.
[[nodiscard]] jsonrpc::CommandError itemNotFound(const QString& item);

/// The value as an integer, or nothing when it is not a whole number that fits.
[[nodiscard]] std::optional<qint64> wholeNumber(const QJsonValue& value);

/// Reads an optional flag into `out`, which is left alone when `params` has no
/// `key`; an error when it is present and not a bool.
[[nodiscard]] std::optional<jsonrpc::CommandError> readFlag(const QJsonObject& params, const QString& key,
                                                            bool& out);

/// Why `path` cannot be the parameter `name`, if it cannot: it is not absolute,
/// so it would be taken from the viewer's own working folder, or it does not
/// end in `suffix`, compared without regard to case.
[[nodiscard]] std::optional<jsonrpc::CommandError> pathRefusal(const QString& name, const QString& path,
                                                               const QString& suffix = {});

/// "#rrggbb"; components are clamped to [0, 1] and rounded.
[[nodiscard]] QString hexColor(float r, float g, float b);
/// "#rrggbb"; the alpha is not written.
[[nodiscard]] QString hexColor(core::Color color);

/// Exactly '#' and six hex digits, either case. The outputs are untouched on failure.
[[nodiscard]] bool parseHexColor(const QString& text, float& r, float& g, float& b);
/// As above, with alpha 255.
[[nodiscard]] bool parseHexColor(const QString& text, core::Color& color);

[[nodiscard]] QJsonObject rectJson(const core::Rect<double>& rect);

/// Finite position, finite positive extent and a finite far edge. The detail is
/// the component's own name, or `name` when the value is not an object.
[[nodiscard]] jsonrpc::Expected<core::Rect<double>> parseRect(const QJsonValue& value,
                                                              const QString& name = QStringLiteral("rect"));

/// What `view.get` reports. `rect` is the visible slide rectangle, unclamped.
struct ViewState
{
    core::Rect<double> rect;
    double centerX = 0;
    double centerY = 0;
    double scale = 1; ///< screen pixels per slide pixel
    int z = 0;
    int t = 0;
    int viewportWidth = 0;
    int viewportHeight = 0;
    quint64 revision = 0;
};

[[nodiscard]] QJsonObject viewJson(const ViewState& state);

/// Checked `view.navigate` parameters. `centerX` and `centerY` are set together.
struct NavigateParams
{
    std::optional<core::Rect<double>> rect;
    std::optional<double> centerX;
    std::optional<double> centerY;
    std::optional<double> scale;
    std::optional<int> z;
    std::optional<int> t;
    double margin = kDefaultNavigateMargin;
    std::optional<quint64> expectedRevision;
};

/// Refuses a request that names none of rect, center, scale, z and t.
[[nodiscard]] jsonrpc::Expected<NavigateParams> parseNavigate(const QJsonObject& params, int zSlices, int tFrames);

[[nodiscard]] QJsonObject calibrationJson(const core::Calibration& calibration);

/// "uint8", "float32", ... , "unknown" or "none".
[[nodiscard]] QString dataTypeName(core::DataType type);

[[nodiscard]] QJsonArray channelsJson(const std::vector<core::ChannelInfo>& channels);

/// The `slide.describe` result. `sceneName` is empty when `sceneIndex` names no scene.
[[nodiscard]] QJsonObject slideJson(const core::SlideInfo& info, int sceneIndex, const std::string& slideId,
                                    const core::Calibration& calibration, bool colorManaged);

/// `current` with every patch applied, or an error and no change at all.
[[nodiscard]] jsonrpc::Expected<std::vector<core::ChannelInfo>>
applyChannelPatches(const std::vector<core::ChannelInfo>& current, const QJsonValue& patches);

/// `layers` with the layer `params.id` names patched; opacity is clamped to [0, 1].
[[nodiscard]] jsonrpc::Expected<std::vector<core::AnnotationLayer>>
applyLayerPatch(std::vector<core::AnnotationLayer> layers, const QJsonObject& params);

[[nodiscard]] QJsonObject layerJson(const core::AnnotationLayer& layer, int annotationCount, bool active);

/// `layers` must not be empty (core::effectiveLayerId).
[[nodiscard]] QJsonObject annotationJson(const core::Annotation& annotation,
                                         const std::vector<core::AnnotationLayer>& layers, bool selected);

/// The framebuffer size scaled down so its longer edge is at most `maxEdge`,
/// itself capped at kMaxSnapshotMaxEdge. Never larger than the framebuffer.
[[nodiscard]] jsonrpc::Expected<QSize> snapshotTargetSize(QSize framebuffer, int maxEdge);

/// `classColours` is parallel to `info.classes`; a class past its end takes `layerColour`.
[[nodiscard]] QJsonObject resultsLayerJson(const core::ResultLayerInfo& info, int index,
                                           const core::ResultsLayerView& view, bool updating,
                                           const std::vector<core::Color>& classColours, core::Color layerColour);

[[nodiscard]] QJsonObject resultDetailsJson(const std::string& id, const core::ResultDetails& details);

/// `view` patched; fillOpacity is clamped to [0, 1] and a null `colour` clears
/// the layer's own colour. `classes` are the layer's. A name in `hiddenClasses`
/// is matched to them in any case and stored in their spelling, because the
/// overlay compares exactly; the empty name and the names already hidden are
/// taken as they are, and any other name is kNotFound.
[[nodiscard]] jsonrpc::Expected<core::ResultsLayerView>
applyResultsLayerPatch(core::ResultsLayerView view, const std::vector<core::ResultClassInfo>& classes,
                       const QJsonObject& params);

/// `params` as compact JSON for the log. At any depth, a string of over 200
/// characters and whatever a key named `png` holds are written as "<n bytes>",
/// and an array of over 32 elements as "<n items>". The result is at most 2000
/// bytes; one cut to fit ends in "…".
[[nodiscard]] QByteArray elideParamsForLog(const QJsonObject& params);

/// A method name for the log, which is whatever a client sent: over 200
/// characters it is written as "<n bytes>", and control characters and line
/// separators become '?', so that a name cannot forge a log line.
[[nodiscard]] QString elideMethodForLog(const QString& method);

} // namespace slideio::viewer::ui
