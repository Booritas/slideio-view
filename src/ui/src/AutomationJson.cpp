#include "slideio/viewer/ui/AutomationJson.h"

#include "slideio/viewer/core/AnnotationCategories.h"
#include "slideio/viewer/core/AnnotationSerialization.h"
#include "slideio/viewer/core/StainSeparation.h"

#include <QJsonDocument>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <utility>
#include <variant>

namespace slideio::viewer::ui
{

namespace
{

constexpr qsizetype kMaxLoggedStringLength = 200;
constexpr qsizetype kMaxLoggedArrayItems = 32;
constexpr qsizetype kMaxLoggedParamsBytes = 2000;

using jsonrpc::CommandError;

/// "<n bytes>": the UTF-8 length of a string, the compact JSON length of anything else.
QString byteCountText(const QJsonValue& value)
{
    const qsizetype bytes = value.isString()
        ? value.toString().toUtf8().size()
        : QJsonDocument(QJsonArray{value}).toJson(QJsonDocument::Compact).size() - 2; // without the brackets
    return QStringLiteral("<%1 bytes>").arg(bytes);
}

QJsonObject elided(const QJsonObject& object);

QJsonValue elided(const QJsonValue& value)
{
    if (value.isObject()) {
        return elided(value.toObject());
    }
    if (value.isArray()) {
        const QJsonArray array = value.toArray();
        if (array.size() > kMaxLoggedArrayItems) {
            return QStringLiteral("<%1 items>").arg(array.size());
        }
        QJsonArray items;
        for (const QJsonValue& item : array) {
            items.append(elided(item));
        }
        return items;
    }
    if (value.isString() && value.toString().size() > kMaxLoggedStringLength) {
        return byteCountText(value);
    }
    return value;
}

QJsonObject elided(const QJsonObject& object)
{
    QJsonObject result;
    for (auto it = object.begin(); it != object.end(); ++it) {
        const QJsonValue value = it.value();
        result.insert(it.key(), it.key() == QStringLiteral("png") ? QJsonValue(byteCountText(value)) : elided(value));
    }
    return result;
}

std::optional<double> finiteNumber(const QJsonValue& value)
{
    if (!value.isDouble() || !std::isfinite(value.toDouble())) {
        return std::nullopt;
    }
    return value.toDouble();
}

/// Reads an optional opacity into `out`, clamped to [0, 1].
std::optional<CommandError> readOpacity(const QJsonObject& params, const QString& key, double& out)
{
    const QJsonValue value = params.value(key);
    if (value.isUndefined()) {
        return std::nullopt;
    }
    const std::optional<double> number = finiteNumber(value);
    if (!number) {
        return invalidParam(key, QStringLiteral("%1 must be a finite number.").arg(key));
    }
    out = std::clamp(*number, 0.0, 1.0);
    return std::nullopt;
}

/// Reads an optional index in [0, count) into `out`.
std::optional<CommandError> readPlane(const QJsonObject& params, const QString& key, int count,
                                      std::optional<int>& out)
{
    const QJsonValue value = params.value(key);
    if (value.isUndefined()) {
        return std::nullopt;
    }
    const std::optional<qint64> number = wholeNumber(value);
    if (!number || *number < 0 || *number >= count) {
        return invalidParam(key, QStringLiteral("%1 must be a whole number from 0 to %2.").arg(key).arg(count - 1));
    }
    out = static_cast<int>(*number);
    return std::nullopt;
}

/// Applies everything but `index` from one `channels.set` patch.
std::optional<CommandError> patchChannel(core::ChannelInfo& channel, const QJsonObject& patch)
{
    if (auto error = readFlag(patch, QStringLiteral("visible"), channel.visible)) {
        return error;
    }

    const QJsonValue color = patch.value(QStringLiteral("color"));
    if (!color.isUndefined() && !parseHexColor(color.toString(), channel.colorR, channel.colorG, channel.colorB)) {
        return invalidParam(QStringLiteral("color"), QStringLiteral("color must be \"#rrggbb\"."));
    }

    const QJsonValue intensity = patch.value(QStringLiteral("intensity"));
    if (!intensity.isUndefined()) {
        const std::optional<double> number = finiteNumber(intensity);
        if (!number || *number < 0.0 || *number > kMaxChannelIntensity) {
            return invalidParam(QStringLiteral("intensity"), QStringLiteral("intensity must be a number from 0 to 4."));
        }
        channel.intensity = static_cast<float>(*number);
    }

    const QJsonValue range = patch.value(QStringLiteral("displayRange"));
    if (range.isUndefined()) {
        return std::nullopt;
    }
    if (range.isString() && range.toString() == QStringLiteral("auto")) {
        channel.displayRange = channel.autoDisplayRange;
        channel.userOverrideRange = false;
        return std::nullopt;
    }
    const QJsonObject limits = range.toObject();
    const std::optional<double> min = finiteNumber(limits.value(QStringLiteral("min")));
    const std::optional<double> max = finiteNumber(limits.value(QStringLiteral("max")));
    // The current range is taken back whatever it is: a channel of one value
    // can report a min equal to its max.
    const bool unchanged = min == channel.displayRange.displayMin && max == channel.displayRange.displayMax;
    if (!min || !max || (*min >= *max && !unchanged)) {
        return invalidParam(QStringLiteral("displayRange"),
                            QStringLiteral("displayRange must be \"auto\" or {min, max} with min below max."));
    }
    // An automatic range sent back as slide.describe reported it stays automatic,
    // so a copied-back channel does not pin it.
    if (unchanged && limits.value(QStringLiteral("auto")).toBool()) {
        return std::nullopt;
    }
    channel.displayRange = {*min, *max, false};
    channel.userOverrideRange = true;
    return std::nullopt;
}

QJsonArray stringArray(const std::vector<std::string>& values)
{
    QJsonArray out;
    for (const std::string& value : values) {
        out.append(QString::fromStdString(value));
    }
    return out;
}

/// `name` as `hiddenClasses` stores it, or nothing when it stands for no class.
/// `hidden` is the current list, which may name classes a later run dropped.
std::optional<std::string> hiddenClassName(const std::string& name, const std::vector<core::ResultClassInfo>& classes,
                                           const std::vector<std::string>& hidden)
{
    const bool listed = std::any_of(classes.begin(), classes.end(),
                                    [&name](const core::ResultClassInfo& info) { return info.name == name; });
    // The empty name stands for the objects without a class.
    if (name.empty() || listed || std::find(hidden.begin(), hidden.end(), name) != hidden.end()) {
        return name;
    }
    const std::string key = core::caseFoldKey(name);
    const auto match = std::find_if(classes.begin(), classes.end(), [&key](const core::ResultClassInfo& info) {
        return core::caseFoldKey(info.name) == key;
    });
    return match == classes.end() ? std::nullopt : std::optional<std::string>(match->name);
}

uint8_t colorByte(float component)
{
    // Written so that NaN is 0 rather than an undefined conversion.
    if (!(component > 0.0f)) {
        return 0;
    }
    return static_cast<uint8_t>(std::lround(std::min(component, 1.0f) * 255.0f));
}

} // namespace

CommandError invalidParam(const QString& name, const QString& message)
{
    return {jsonrpc::kInvalidParams, message, {{QStringLiteral("detail"), name}}};
}

CommandError itemNotFound(const QString& item)
{
    return {jsonrpc::kNotFound, QStringLiteral("There is no %1.").arg(item), {{QStringLiteral("detail"), item}}};
}

std::optional<qint64> wholeNumber(const QJsonValue& value)
{
    if (!value.isDouble()) {
        return std::nullopt;
    }
    // toInteger() answers its default for a fraction, so two defaults tell the
    // default apart from the same number stored.
    const qint64 number = value.toInteger(0);
    if (number != value.toInteger(1)) {
        return std::nullopt;
    }
    return number;
}

std::optional<CommandError> readFlag(const QJsonObject& params, const QString& key, bool& out)
{
    const QJsonValue value = params.value(key);
    if (value.isUndefined()) {
        return std::nullopt;
    }
    if (!value.isBool()) {
        return invalidParam(key, QStringLiteral("%1 must be true or false.").arg(key));
    }
    out = value.toBool();
    return std::nullopt;
}

std::optional<CommandError> pathRefusal(const QString& name, const QString& path, const QString& suffix)
{
    // Not QDir::isAbsolutePath(), which takes "D:a.png": on Windows that is
    // relative to the folder the process last used on that drive.
    if (!std::filesystem::path(path.toStdU16String()).is_absolute()) {
        return invalidParam(name, QStringLiteral("%1 must be an absolute path.").arg(name));
    }
    if (!path.endsWith(suffix, Qt::CaseInsensitive)) {
        return invalidParam(name, QStringLiteral("%1 must end in %2.").arg(name, suffix));
    }
    return std::nullopt;
}

QString hexColor(float r, float g, float b)
{
    return hexColor(core::Color{colorByte(r), colorByte(g), colorByte(b)});
}

QString hexColor(core::Color color)
{
    return QStringLiteral("#%1%2%3")
        .arg(uint(color.r), 2, 16, QLatin1Char('0'))
        .arg(uint(color.g), 2, 16, QLatin1Char('0'))
        .arg(uint(color.b), 2, 16, QLatin1Char('0'));
}

bool parseHexColor(const QString& text, float& r, float& g, float& b)
{
    core::Color color;
    if (!parseHexColor(text, color)) {
        return false;
    }
    r = static_cast<float>(color.r) / 255.0f;
    g = static_cast<float>(color.g) / 255.0f;
    b = static_cast<float>(color.b) / 255.0f;
    return true;
}

bool parseHexColor(const QString& text, core::Color& color)
{
    return core::parseRgbColor(text.toStdString(), color);
}

QJsonObject rectJson(const core::Rect<double>& rect)
{
    return QJsonObject{
        {QStringLiteral("x"), rect.x},
        {QStringLiteral("y"), rect.y},
        {QStringLiteral("width"), rect.width},
        {QStringLiteral("height"), rect.height},
    };
}

jsonrpc::Expected<core::Rect<double>> parseRect(const QJsonValue& value, const QString& name)
{
    if (!value.isObject()) {
        return invalidParam(name, QStringLiteral("%1 must be {x, y, width, height}.").arg(name));
    }
    const QJsonObject object = value.toObject();
    core::Rect<double> rect;
    const std::array<std::pair<QString, double*>, 4> fields = {{
        {QStringLiteral("x"), &rect.x},
        {QStringLiteral("y"), &rect.y},
        {QStringLiteral("width"), &rect.width},
        {QStringLiteral("height"), &rect.height},
    }};
    for (const auto& [key, target] : fields) {
        const std::optional<double> number = finiteNumber(object.value(key));
        if (!number) {
            return invalidParam(key, QStringLiteral("The rectangle's %1 must be a finite number.").arg(key));
        }
        *target = *number;
    }
    // The far edge is checked too: two finite numbers can add up to infinity.
    if (!(rect.width > 0.0) || !std::isfinite(rect.x + rect.width)) {
        return invalidParam(QStringLiteral("width"),
                            QStringLiteral("The rectangle's width must be above 0 and finite."));
    }
    if (!(rect.height > 0.0) || !std::isfinite(rect.y + rect.height)) {
        return invalidParam(QStringLiteral("height"),
                            QStringLiteral("The rectangle's height must be above 0 and finite."));
    }
    return rect;
}

QJsonObject viewJson(const ViewState& state)
{
    return QJsonObject{
        {QStringLiteral("revision"), static_cast<qint64>(state.revision)},
        {QStringLiteral("rect"), rectJson(state.rect)},
        {QStringLiteral("center"),
         QJsonObject{{QStringLiteral("x"), state.centerX}, {QStringLiteral("y"), state.centerY}}},
        {QStringLiteral("scale"), state.scale},
        {QStringLiteral("z"), state.z},
        {QStringLiteral("t"), state.t},
        {QStringLiteral("viewportSize"), QJsonObject{{QStringLiteral("width"), state.viewportWidth},
                                                     {QStringLiteral("height"), state.viewportHeight}}},
    };
}

jsonrpc::Expected<NavigateParams> parseNavigate(const QJsonObject& params, int zSlices, int tFrames)
{
    NavigateParams out;
    const QJsonValue rect = params.value(QStringLiteral("rect"));
    const QJsonValue center = params.value(QStringLiteral("center"));
    const QJsonValue scale = params.value(QStringLiteral("scale"));

    if (!rect.isUndefined()) {
        if (!center.isUndefined() || !scale.isUndefined()) {
            return invalidParam(QStringLiteral("rect"),
                                QStringLiteral("rect cannot be combined with center or scale."));
        }
        const auto parsed = parseRect(rect);
        if (const auto* error = std::get_if<CommandError>(&parsed)) {
            return *error;
        }
        out.rect = std::get<core::Rect<double>>(parsed);
    }
    if (!center.isUndefined()) {
        const QJsonObject point = center.toObject();
        out.centerX = finiteNumber(point.value(QStringLiteral("x")));
        out.centerY = finiteNumber(point.value(QStringLiteral("y")));
        if (!out.centerX || !out.centerY) {
            return invalidParam(QStringLiteral("center"), QStringLiteral("center must be {x, y} with finite numbers."));
        }
    }
    if (!scale.isUndefined()) {
        out.scale = finiteNumber(scale);
        if (!out.scale || *out.scale <= 0.0) {
            return invalidParam(QStringLiteral("scale"), QStringLiteral("scale must be a finite number above 0."));
        }
    }
    if (auto error = readPlane(params, QStringLiteral("z"), zSlices, out.z)) {
        return *error;
    }
    if (auto error = readPlane(params, QStringLiteral("t"), tFrames, out.t)) {
        return *error;
    }

    const QJsonValue margin = params.value(QStringLiteral("margin"));
    if (!margin.isUndefined()) {
        const std::optional<double> number = finiteNumber(margin);
        if (!number || *number < 0.0 || *number > kMaxNavigateMargin) {
            return invalidParam(QStringLiteral("margin"), QStringLiteral("margin must be a number from 0 to 0.45."));
        }
        out.margin = *number;
    }
    const QJsonValue revision = params.value(QStringLiteral("expectedRevision"));
    if (!revision.isUndefined()) {
        const std::optional<qint64> number = wholeNumber(revision);
        if (!number || *number < 0) {
            return invalidParam(QStringLiteral("expectedRevision"),
                                QStringLiteral("expectedRevision must be a whole number, 0 or above."));
        }
        out.expectedRevision = static_cast<quint64>(*number);
    }

    if (!out.rect && !out.centerX && !out.scale && !out.z && !out.t) {
        return invalidParam(QStringLiteral("rect"),
                            QStringLiteral("Give at least one of rect, center, scale, z and t."));
    }
    return out;
}

QJsonObject calibrationJson(const core::Calibration& calibration)
{
    return QJsonObject{
        {QStringLiteral("micronsPerPixelX"), calibration.micronsPerPixel.x},
        {QStringLiteral("micronsPerPixelY"), calibration.micronsPerPixel.y},
        {QStringLiteral("source"), QString::fromLatin1(core::calibrationSourceName(calibration.source))},
    };
}

QString dataTypeName(core::DataType type)
{
    switch (type) {
    case core::DataType::Byte:    return QStringLiteral("uint8");
    case core::DataType::Int8:    return QStringLiteral("int8");
    case core::DataType::UInt16:  return QStringLiteral("uint16");
    case core::DataType::Int16:   return QStringLiteral("int16");
    case core::DataType::UInt32:  return QStringLiteral("uint32");
    case core::DataType::Int32:   return QStringLiteral("int32");
    case core::DataType::Int64:   return QStringLiteral("int64");
    case core::DataType::UInt64:  return QStringLiteral("uint64");
    case core::DataType::Float16: return QStringLiteral("float16");
    case core::DataType::Float32: return QStringLiteral("float32");
    case core::DataType::Float64: return QStringLiteral("float64");
    case core::DataType::Unknown: return QStringLiteral("unknown");
    case core::DataType::None:    return QStringLiteral("none");
    }
    return QStringLiteral("unknown");
}

QJsonArray channelsJson(const std::vector<core::ChannelInfo>& channels)
{
    QJsonArray out;
    for (std::size_t i = 0; i < channels.size(); ++i) {
        const core::ChannelInfo& channel = channels[i];
        out.append(QJsonObject{
            {QStringLiteral("index"), static_cast<int>(i)},
            {QStringLiteral("name"), QString::fromStdString(channel.name)},
            {QStringLiteral("dataType"), dataTypeName(channel.dataType)},
            {QStringLiteral("color"), hexColor(channel.colorR, channel.colorG, channel.colorB)},
            {QStringLiteral("visible"), channel.visible},
            {QStringLiteral("intensity"), static_cast<double>(channel.intensity)},
            {QStringLiteral("displayRange"), QJsonObject{{QStringLiteral("min"), channel.displayRange.displayMin},
                                                         {QStringLiteral("max"), channel.displayRange.displayMax},
                                                         {QStringLiteral("auto"), !channel.userOverrideRange}}},
        });
    }
    return out;
}

QJsonObject slideJson(const core::SlideInfo& info, int sceneIndex, const std::string& slideId,
                      const core::Calibration& calibration, bool colorManaged)
{
    QJsonArray levels;
    for (const core::LevelInfo& level : info.levels) {
        levels.append(QJsonObject{
            {QStringLiteral("index"), level.level},
            {QStringLiteral("width"), level.width},
            {QStringLiteral("height"), level.height},
            {QStringLiteral("scale"), level.scale},
        });
    }

    QString sceneName;
    QJsonArray scenes;
    for (const core::SceneInfo& scene : info.scenes) {
        if (scene.isAuxiliary) {
            continue;
        }
        const QString name = QString::fromStdString(scene.name);
        if (scene.index == sceneIndex) {
            sceneName = name;
        }
        scenes.append(QJsonObject{
            {QStringLiteral("index"), scene.index},
            {QStringLiteral("name"), name},
            {QStringLiteral("width"), scene.width},
            {QStringLiteral("height"), scene.height},
            {QStringLiteral("channels"), scene.numChannels},
        });
    }

    QJsonArray associatedImages;
    for (const core::SceneInfo& image : info.auxImages) {
        associatedImages.append(QString::fromStdString(image.name));
    }

    QJsonValue stain(QJsonValue::Null);
    if (info.stainRendition.preset != core::StainPreset::None) {
        stain = QJsonObject{
            {QStringLiteral("preset"),
             QString::fromStdString(core::stainPresetDisplayName(info.stainRendition.preset))},
            {QStringLiteral("residual"), info.stainRendition.residual},
        };
    }

    return QJsonObject{
        {QStringLiteral("path"), QString::fromStdString(info.filePath)},
        {QStringLiteral("driver"), QString::fromStdString(info.driverId)},
        {QStringLiteral("slideId"), QString::fromStdString(slideId)},
        {QStringLiteral("sceneIndex"), sceneIndex},
        {QStringLiteral("sceneName"), sceneName},
        {QStringLiteral("width"), info.width},
        {QStringLiteral("height"), info.height},
        {QStringLiteral("brightfield"), info.isBrightfield},
        {QStringLiteral("channels"), channelsJson(info.channels)},
        {QStringLiteral("zSlices"), info.numZSlices},
        {QStringLiteral("tFrames"), info.numTFrames},
        {QStringLiteral("levels"), levels},
        {QStringLiteral("magnification"), info.magnification},
        {QStringLiteral("compression"), QString::fromStdString(info.compression)},
        {QStringLiteral("calibration"), calibrationJson(calibration)},
        {QStringLiteral("scenes"), scenes},
        {QStringLiteral("associatedImages"), associatedImages},
        {QStringLiteral("colorManagement"), colorManaged},
        {QStringLiteral("stain"), stain},
    };
}

jsonrpc::Expected<std::vector<core::ChannelInfo>>
applyChannelPatches(const std::vector<core::ChannelInfo>& current, const QJsonValue& patches)
{
    const QJsonArray list = patches.toArray();
    if (list.isEmpty()) {
        return invalidParam(QStringLiteral("channels"),
                            QStringLiteral("channels must be a non-empty array of objects."));
    }

    // Patched on a copy that is returned only when every patch was good.
    std::vector<core::ChannelInfo> channels = current;
    for (const QJsonValue& item : list) {
        if (!item.isObject()) {
            return invalidParam(QStringLiteral("channels"),
                                QStringLiteral("Every item of channels must be an object."));
        }
        const QJsonObject patch = item.toObject();
        const std::optional<qint64> index = wholeNumber(patch.value(QStringLiteral("index")));
        if (!index) {
            return invalidParam(QStringLiteral("index"), QStringLiteral("Every channel needs a whole-number index."));
        }
        if (*index < 0 || *index >= static_cast<qint64>(channels.size())) {
            return itemNotFound(QStringLiteral("channel %1").arg(*index));
        }
        if (auto error = patchChannel(channels[static_cast<std::size_t>(*index)], patch)) {
            return *error;
        }
    }
    return channels;
}

jsonrpc::Expected<std::vector<core::AnnotationLayer>>
applyLayerPatch(std::vector<core::AnnotationLayer> layers, const QJsonObject& params)
{
    const QJsonValue id = params.value(QStringLiteral("id"));
    if (!id.isString()) {
        return invalidParam(QStringLiteral("id"), QStringLiteral("id must be a layer's id."));
    }
    const std::string wanted = id.toString().toStdString();
    const auto layer = std::find_if(layers.begin(), layers.end(),
                                    [&wanted](const core::AnnotationLayer& each) { return each.id == wanted; });
    if (layer == layers.end()) {
        return itemNotFound(QStringLiteral("layer %1").arg(id.toString()));
    }
    if (auto error = readFlag(params, QStringLiteral("visible"), layer->visible)) {
        return *error;
    }
    if (auto error = readFlag(params, QStringLiteral("locked"), layer->locked)) {
        return *error;
    }
    if (auto error = readOpacity(params, QStringLiteral("opacity"), layer->opacity)) {
        return *error;
    }
    return layers;
}

QJsonObject layerJson(const core::AnnotationLayer& layer, int annotationCount, bool active)
{
    return QJsonObject{
        {QStringLiteral("id"), QString::fromStdString(layer.id)},
        {QStringLiteral("name"), QString::fromStdString(layer.name)},
        {QStringLiteral("visible"), layer.visible},
        {QStringLiteral("locked"), layer.locked},
        {QStringLiteral("opacity"), layer.opacity},
        {QStringLiteral("annotationCount"), annotationCount},
        {QStringLiteral("active"), active},
    };
}

QJsonObject annotationJson(const core::Annotation& annotation, const std::vector<core::AnnotationLayer>& layers,
                           bool selected)
{
    return QJsonObject{
        {QStringLiteral("id"), QString::fromStdString(annotation.id())},
        {QStringLiteral("type"), QString::fromLatin1(core::annotationTypeName(annotation.geometry()))},
        {QStringLiteral("label"), QString::fromStdString(annotation.properties().label)},
        {QStringLiteral("classification"), QString::fromStdString(annotation.properties().classification)},
        {QStringLiteral("layerId"), QString::fromStdString(core::effectiveLayerId(annotation, layers))},
        {QStringLiteral("bounds"), rectJson(annotation.boundingBox())},
        {QStringLiteral("selected"), selected},
    };
}

jsonrpc::Expected<QSize> snapshotTargetSize(QSize framebuffer, int maxEdge)
{
    if (maxEdge < 1) {
        return invalidParam(QStringLiteral("maxEdge"), QStringLiteral("maxEdge must be 1 or more."));
    }
    const int limit = std::min(maxEdge, kMaxSnapshotMaxEdge);
    const int longEdge = std::max(framebuffer.width(), framebuffer.height());
    if (longEdge <= limit) {
        return framebuffer;
    }
    const double factor = static_cast<double>(limit) / longEdge;
    const auto scaled = [factor](int edge) {
        return std::max(1, static_cast<int>(std::lround(edge * factor)));
    };
    return QSize(scaled(framebuffer.width()), scaled(framebuffer.height()));
}

QJsonObject resultsLayerJson(const core::ResultLayerInfo& info, int index, const core::ResultsLayerView& view,
                             bool updating, const std::vector<core::Color>& classColours, core::Color layerColour)
{
    QJsonArray classes;
    for (std::size_t i = 0; i < info.classes.size(); ++i) {
        classes.append(QJsonObject{
            {QStringLiteral("name"), QString::fromStdString(info.classes[i].name)},
            {QStringLiteral("count"), static_cast<qint64>(info.classes[i].objectCount)},
            {QStringLiteral("color"), hexColor(i < classColours.size() ? classColours[i] : layerColour)},
        });
    }
    return QJsonObject{
        {QStringLiteral("index"), index},
        {QStringLiteral("name"), QString::fromStdString(info.name)},
        {QStringLiteral("objectCount"), static_cast<qint64>(info.objectCount)},
        {QStringLiteral("unclassifiedCount"), static_cast<qint64>(info.unclassifiedCount)},
        {QStringLiteral("stageState"), QString::fromStdString(info.stageState)},
        {QStringLiteral("updating"), updating},
        {QStringLiteral("classes"), classes},
        {QStringLiteral("view"), QJsonObject{
            {QStringLiteral("visible"), view.visible},
            {QStringLiteral("fill"), view.fill},
            {QStringLiteral("fillOpacity"), view.fillOpacity},
            {QStringLiteral("colourByClass"), view.colourByClass},
            {QStringLiteral("hiddenClasses"), stringArray(view.hiddenClasses)},
            {QStringLiteral("colour"), hexColor(view.colour.value_or(layerColour))},
        }},
    };
}

QJsonObject resultDetailsJson(const std::string& id, const core::ResultDetails& details)
{
    QJsonArray measurements;
    for (const core::ResultMeasurement& measurement : details.measurements) {
        measurements.append(QJsonObject{
            {QStringLiteral("name"), QString::fromStdString(measurement.name)},
            {QStringLiteral("value"), measurement.value},
            {QStringLiteral("unit"), QString::fromStdString(measurement.unit)},
            {QStringLiteral("assertedBy"), QString::fromStdString(measurement.assertedBy)},
        });
    }
    return QJsonObject{
        {QStringLiteral("id"), QString::fromStdString(id)},
        {QStringLiteral("layer"), QString::fromStdString(details.layer)},
        {QStringLiteral("classes"), stringArray(details.classes)},
        {QStringLiteral("stage"), QString::fromStdString(details.stage)},
        {QStringLiteral("measurements"), measurements},
    };
}

jsonrpc::Expected<core::ResultsLayerView>
applyResultsLayerPatch(core::ResultsLayerView view, const std::vector<core::ResultClassInfo>& classes,
                       const QJsonObject& params)
{
    if (auto error = readFlag(params, QStringLiteral("visible"), view.visible)) {
        return *error;
    }
    if (auto error = readFlag(params, QStringLiteral("fill"), view.fill)) {
        return *error;
    }
    if (auto error = readFlag(params, QStringLiteral("colourByClass"), view.colourByClass)) {
        return *error;
    }
    if (auto error = readOpacity(params, QStringLiteral("fillOpacity"), view.fillOpacity)) {
        return *error;
    }

    const QJsonValue hidden = params.value(QStringLiteral("hiddenClasses"));
    if (!hidden.isUndefined()) {
        const QJsonArray names = hidden.toArray();
        const bool allStrings = std::all_of(names.begin(), names.end(),
                                            [](const QJsonValue& name) { return name.isString(); });
        if (!hidden.isArray() || !allStrings) {
            return invalidParam(QStringLiteral("hiddenClasses"),
                                QStringLiteral("hiddenClasses must be an array of class names."));
        }
        std::vector<std::string> spelled;
        for (const QJsonValue& name : names) {
            const std::optional<std::string> known =
                hiddenClassName(name.toString().toStdString(), classes, view.hiddenClasses);
            if (!known) {
                return CommandError{jsonrpc::kNotFound,
                                    QStringLiteral("The layer has no class %1.").arg(name.toString()),
                                    {{QStringLiteral("detail"), QStringLiteral("hiddenClasses")}}};
            }
            if (std::find(spelled.begin(), spelled.end(), *known) == spelled.end()) {
                spelled.push_back(*known);
            }
        }
        view.hiddenClasses = std::move(spelled);
    }

    const QJsonValue colour = params.value(QStringLiteral("colour"));
    if (colour.isNull()) {
        view.colour.reset();
    } else if (!colour.isUndefined()) {
        core::Color parsed;
        if (!parseHexColor(colour.toString(), parsed)) {
            return invalidParam(QStringLiteral("colour"), QStringLiteral("colour must be \"#rrggbb\" or null."));
        }
        view.colour = parsed;
    }
    return view;
}

QByteArray elideParamsForLog(const QJsonObject& params)
{
    QByteArray json = QJsonDocument(elided(params)).toJson(QJsonDocument::Compact);
    if (json.size() > kMaxLoggedParamsBytes) {
        const QByteArray marker = QStringLiteral("\u2026").toUtf8();
        qsizetype end = kMaxLoggedParamsBytes - marker.size();
        // Back to the first byte of a character, so none is cut in half.
        while (end > 0 && (static_cast<unsigned char>(json[end]) & 0xC0) == 0x80) {
            --end;
        }
        json.truncate(end);
        json += marker;
    }
    return json;
}

QString elideMethodForLog(const QString& method)
{
    if (method.size() > kMaxLoggedStringLength) {
        return byteCountText(method);
    }
    QString text = method;
    for (QChar& character : text) {
        const QChar::Category category = character.category();
        if (category == QChar::Other_Control || category == QChar::Separator_Line
            || category == QChar::Separator_Paragraph) {
            character = QLatin1Char('?');
        }
    }
    return text;
}

} // namespace slideio::viewer::ui
