#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "slideio/viewer/ui/AutomationCommands.h"
#include "slideio/viewer/ui/AutomationJson.h"

#include "slideio/viewer/app/AutomationServer.h"
#include "slideio/viewer/app/JsonRpc.h"
#include "slideio/viewer/core/AnnotationGeometry.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QSize>
#include <QString>

#include <cmath>
#include <limits>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using namespace slideio::viewer::ui;
namespace core = slideio::viewer::core;
namespace jsonrpc = slideio::viewer::app::jsonrpc;

namespace
{

QJsonObject object(const char* json)
{
    const QJsonDocument document = QJsonDocument::fromJson(json);
    REQUIRE(document.isObject());
    return document.object();
}

QJsonArray array(const char* json)
{
    const QJsonDocument document = QJsonDocument::fromJson(json);
    REQUIRE(document.isArray());
    return document.array();
}

/// The error in `result`, which must hold one.
template <typename T>
jsonrpc::CommandError errorOf(const jsonrpc::Expected<T>& result)
{
    REQUIRE(std::holds_alternative<jsonrpc::CommandError>(result));
    return std::get<jsonrpc::CommandError>(result);
}

/// The value in `result`, which must hold one.
template <typename T>
T valueOf(const jsonrpc::Expected<T>& result)
{
    REQUIRE(std::holds_alternative<T>(result));
    return std::get<T>(result);
}

QString detailOf(const jsonrpc::CommandError& error)
{
    return error.data["detail"].toString();
}

} // namespace

TEST_CASE("hexColor and parseHexColor round-trip", "[AutomationJson]")
{
    float r = -1.0f;
    float g = -1.0f;
    float b = -1.0f;
    REQUIRE(parseHexColor("#ff0080", r, g, b));
    CHECK(r == 1.0f);
    CHECK(g == 0.0f);
    CHECK(b == Catch::Approx(128.0f / 255.0f));
    CHECK(hexColor(r, g, b) == "#ff0080");

    core::Color color{1, 2, 3, 4};
    REQUIRE(parseHexColor("#Ff0080", color));
    CHECK(color.r == 255);
    CHECK(color.g == 0);
    CHECK(color.b == 128);
    CHECK(color.a == 255);
    CHECK(hexColor(color) == "#ff0080");

    // The last is six Arabic-Indic digits, which QChar::isDigit would accept.
    for (const QString& bad : {QString("ff0080"), QString("#ff00"), QString("#gg0000"), QString("#ff008000"),
                               QString("#-10000"), QString("red"), QString(),
                               QString("#") + QString(6, QChar(0x0661))}) {
        INFO(bad.toStdString());
        CHECK_FALSE(parseHexColor(bad, r, g, b));
        CHECK_FALSE(parseHexColor(bad, color));
    }
    // A refused text leaves the outputs alone.
    CHECK(r == 1.0f);
    CHECK(color.b == 128);
}

TEST_CASE("hexColor clamps and rounds its components", "[AutomationJson]")
{
    CHECK(hexColor(-1.0f, 2.0f, 0.5f) == "#00ff80");
    CHECK(hexColor(std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(), 0.0f)
          == "#00ff00");
}

TEST_CASE("rectJson and parseRect round-trip", "[AutomationJson]")
{
    const QJsonObject json = rectJson({-1.5, 2.0, 30.0, 40.25});
    CHECK(json == object(R"({"x":-1.5,"y":2,"width":30,"height":40.25})"));

    const auto rect = valueOf(parseRect(json));
    CHECK(rect.x == -1.5);
    CHECK(rect.y == 2.0);
    CHECK(rect.width == 30.0);
    CHECK(rect.height == 40.25);
}

TEST_CASE("parseRect refuses a rectangle with no finite positive extent", "[AutomationJson]")
{
    const double infinity = std::numeric_limits<double>::infinity();
    const double nan = std::numeric_limits<double>::quiet_NaN();
    for (const double bad : {0.0, -1.0, infinity, nan}) {
        INFO(bad);
        for (const char* key : {"width", "height"}) {
            QJsonObject json = rectJson({0, 0, 1, 1});
            json[key] = bad;
            const auto error = errorOf(parseRect(json));
            CHECK(error.code == jsonrpc::kInvalidParams);
            CHECK(detailOf(error) == key);
        }
    }
    for (const char* key : {"x", "y"}) {
        QJsonObject json = rectJson({0, 0, 1, 1});
        json[key] = nan;
        CHECK(detailOf(errorOf(parseRect(json))) == key);
        json.remove(key);
        CHECK(detailOf(errorOf(parseRect(json))) == key);
    }
    // Four finite numbers whose far edge is not finite.
    CHECK(errorOf(parseRect(rectJson({1e308, 0, 1e308, 1}))).code == jsonrpc::kInvalidParams);
    CHECK(errorOf(parseRect(rectJson({0, 1e308, 1, 1e308}))).code == jsonrpc::kInvalidParams);

    CHECK(detailOf(errorOf(parseRect(QJsonValue()))) == "rect");
    CHECK(detailOf(errorOf(parseRect(QJsonValue(5), "region"))) == "region");
    CHECK(errorOf(parseRect(QJsonValue(QJsonValue::Undefined))).code == jsonrpc::kInvalidParams);
    CHECK(errorOf(parseRect(array("[0,0,1,1]"))).code == jsonrpc::kInvalidParams);
}

TEST_CASE("viewJson writes the view.get result", "[AutomationJson]")
{
    ViewState state;
    state.rect = {1, 2, 30, 40};
    state.centerX = 16;
    state.centerY = 22;
    state.scale = 0.5;
    state.z = 3;
    state.t = 4;
    state.viewportWidth = 15;
    state.viewportHeight = 20;
    state.revision = 7;

    CHECK(viewJson(state) == object(R"({"revision":7,"rect":{"x":1,"y":2,"width":30,"height":40},
        "center":{"x":16,"y":22},"scale":0.5,"z":3,"t":4,"viewportSize":{"width":15,"height":20}})"));
}

TEST_CASE("parseNavigate refuses a rect it cannot show", "[AutomationJson]")
{
    for (const char* bad : {R"({"rect":{"x":0,"y":0,"width":0,"height":5}})",
                            R"({"rect":{"x":0,"y":0,"width":-1,"height":5}})",
                            R"({"rect":{"x":"NaN","y":0,"width":1,"height":1}})",
                            R"({"rect":{"x":0,"y":0,"width":1,"height":1},"scale":2})",
                            R"({"scale":0})", R"({"z":3})"}) {
        INFO(bad);
        const auto r = parseNavigate(QJsonDocument::fromJson(bad).object(), 3, 1);
        REQUIRE(std::holds_alternative<jsonrpc::CommandError>(r));
        CHECK(std::get<jsonrpc::CommandError>(r).code == jsonrpc::kInvalidParams);
    }
    const auto ok = std::get<NavigateParams>(parseNavigate(
        QJsonDocument::fromJson(R"({"center":{"x":10,"y":20},"scale":0.5,"z":2,"expectedRevision":9})").object(),
        3, 1));
    CHECK(ok.centerX == 10);
    CHECK(ok.centerY == 20);
    CHECK(ok.scale == 0.5);
    CHECK(ok.z == 2);
    CHECK_FALSE(ok.t.has_value());
    CHECK_FALSE(ok.rect.has_value());
    CHECK(ok.expectedRevision == 9);
    CHECK(ok.margin == 0.05);
}

TEST_CASE("parseNavigate refuses an infinite extent and names it", "[AutomationJson]")
{
    // A 1e400 literal never reaches parseNavigate: Qt's JSON parser refuses the
    // whole document, so a test written with one only showed that an empty
    // request is refused. These objects are built in code, so the finite-number
    // guards are what must refuse them.
    REQUIRE(QJsonDocument::fromJson(R"({"rect":{"x":0,"y":0,"width":1e400,"height":1}})").isNull());

    const double inf = std::numeric_limits<double>::infinity();
    // The value reaches the guard as an infinite double, not as a null.
    REQUIRE(QJsonValue(inf).isDouble());
    REQUIRE(std::isinf(QJsonValue(inf).toDouble()));
    const auto withRect = [](double x, double y, double width, double height) {
        return QJsonObject{{QStringLiteral("rect"), QJsonObject{{QStringLiteral("x"), x},
                                                                {QStringLiteral("y"), y},
                                                                {QStringLiteral("width"), width},
                                                                {QStringLiteral("height"), height}}}};
    };
    const std::vector<std::pair<QJsonObject, QString>> cases = {
        {withRect(0, 0, inf, 1), "width"},
        {withRect(0, 0, 1, inf), "height"},
        {withRect(-inf, 0, 1, 1), "x"},
        // Two finite numbers whose far edge overflows: the edge check, not finiteNumber.
        {withRect(1e308, 0, 1e308, 1), "width"},
        {withRect(0, 1e308, 1, 1e308), "height"},
        {QJsonObject{{QStringLiteral("scale"), inf}}, "scale"},
        {QJsonObject{{QStringLiteral("center"), QJsonObject{{QStringLiteral("x"), inf}, {QStringLiteral("y"), 0.0}}}},
         "center"},
    };
    for (const auto& [params, field] : cases) {
        INFO(QJsonDocument(params).toJson(QJsonDocument::Compact).toStdString());
        const auto error = errorOf(parseNavigate(params, 3, 1));
        CHECK(error.code == jsonrpc::kInvalidParams);
        CHECK(detailOf(error) == field);
    }
}

TEST_CASE("parseNavigate names the field it refuses", "[AutomationJson]")
{
    const std::vector<std::pair<const char*, QString>> cases = {
        {R"({"z":3})", "z"},
        {R"({"z":-1})", "z"},
        {R"({"z":1.5})", "z"},
        {R"({"z":"1"})", "z"},
        {R"({"z":1e12})", "z"},
        {R"({"t":2})", "t"},
        {R"({"scale":-1})", "scale"},
        {R"({"scale":"2"})", "scale"},
        {R"({"center":{"x":1}})", "center"},
        {R"({"center":5})", "center"},
        {R"({"rect":{"x":0,"y":0,"width":1,"height":1},"center":{"x":1,"y":1}})", "rect"},
        {R"({"rect":{"x":0,"y":0,"width":0,"height":1}})", "width"},
        {R"({"z":0,"margin":0.46})", "margin"},
        {R"({"z":0,"margin":-0.01})", "margin"},
        {R"({"z":0,"expectedRevision":-1})", "expectedRevision"},
        {R"({"z":0,"expectedRevision":1.5})", "expectedRevision"},
    };
    for (const auto& [json, field] : cases) {
        INFO(json);
        const auto error = errorOf(parseNavigate(object(json), 3, 2));
        CHECK(error.code == jsonrpc::kInvalidParams);
        CHECK(detailOf(error) == field);
        CHECK_FALSE(error.message.isEmpty());
    }
}

TEST_CASE("parseNavigate refuses a request that moves nothing", "[AutomationJson]")
{
    CHECK(errorOf(parseNavigate({}, 3, 1)).code == jsonrpc::kInvalidParams);
    CHECK(errorOf(parseNavigate(object(R"({"margin":0.1,"expectedRevision":1})"), 3, 1)).code
          == jsonrpc::kInvalidParams);
}

TEST_CASE("parseNavigate accepts a rect with a plane, a frame and a margin", "[AutomationJson]")
{
    const auto ok = valueOf(parseNavigate(
        object(R"({"rect":{"x":1,"y":2,"width":3,"height":4},"z":0,"t":1,"margin":0.45})"), 1, 2));
    REQUIRE(ok.rect.has_value());
    CHECK(ok.rect->width == 3);
    CHECK(ok.z == 0);
    CHECK(ok.t == 1);
    CHECK(ok.margin == 0.45);
    CHECK_FALSE(ok.centerX.has_value());
    CHECK_FALSE(ok.expectedRevision.has_value());
}

TEST_CASE("calibrationJson carries both axes and the source", "[AutomationJson]")
{
    CHECK(calibrationJson({{0.25, 0.5}, core::CalibrationSource::Manual})
          == object(R"({"micronsPerPixelX":0.25,"micronsPerPixelY":0.5,"source":"manual"})"));
    CHECK(calibrationJson({}) == object(R"({"micronsPerPixelX":0,"micronsPerPixelY":0,"source":"none"})"));
}

TEST_CASE("dataTypeName names every data type", "[AutomationJson]")
{
    using core::DataType;
    const std::vector<std::pair<DataType, QString>> names = {
        {DataType::Byte, "uint8"},      {DataType::Int8, "int8"},       {DataType::UInt16, "uint16"},
        {DataType::Int16, "int16"},     {DataType::UInt32, "uint32"},   {DataType::Int32, "int32"},
        {DataType::Int64, "int64"},     {DataType::UInt64, "uint64"},   {DataType::Float16, "float16"},
        {DataType::Float32, "float32"}, {DataType::Float64, "float64"}, {DataType::Unknown, "unknown"},
        {DataType::None, "none"},
    };
    for (const auto& [type, name] : names) {
        CHECK(dataTypeName(type) == name);
    }
}

TEST_CASE("channelsJson describes each channel in order", "[AutomationJson]")
{
    std::vector<core::ChannelInfo> channels(2);
    channels[0].name = "DAPI";
    channels[0].dataType = core::DataType::UInt16;
    channels[0].colorR = 0.0f;
    channels[0].colorG = 0.0f;
    channels[0].intensity = 1.5f;
    channels[0].displayRange = {10, 200, true};
    channels[1].name = "GFP";
    channels[1].visible = false;
    channels[1].userOverrideRange = true;
    // The user's edit is what "auto" reports, not how the range was first found.
    channels[1].displayRange.autoDetected = true;

    const QJsonArray json = channelsJson(channels);
    REQUIRE(json.size() == 2);
    CHECK(json[0].toObject() == object(R"({"index":0,"name":"DAPI","dataType":"uint16","color":"#0000ff",
        "visible":true,"intensity":1.5,"displayRange":{"min":10,"max":200,"auto":true}})"));
    CHECK(json[1]["index"] == 1);
    CHECK(json[1]["visible"] == false);
    CHECK(json[1]["displayRange"]["auto"] == false);
}

TEST_CASE("slideJson describes a fluorescence scene and a manual calibration", "[AutomationJson]")
{
    core::SlideInfo info;
    info.filePath = "C:/slides/a.czi";
    info.driverId = "CZI";
    info.width = 1000;
    info.height = 500;
    info.numChannels = 3;
    info.magnification = 20.0;
    info.compression = "JpegXR";
    info.channels.resize(3);
    info.channels[0].name = "DAPI";
    info.channels[1].name = "GFP";
    info.channels[2].name = "TxRed";
    info.numZSlices = 5;
    core::SceneInfo a;
    a.index = 0;
    a.name = "A";
    a.width = 1000;
    a.height = 500;
    a.numChannels = 3;
    core::SceneInfo b = a;
    b.index = 1;
    b.name = "B";
    core::SceneInfo label;
    label.name = "label";
    label.isAuxiliary = true;
    label.auxiliaryName = "label";
    info.scenes = {a, b, label};
    info.auxImages = {label};
    core::LevelInfo full;
    full.width = 1000;
    full.height = 500;
    core::LevelInfo half;
    half.level = 1;
    half.width = 500;
    half.height = 250;
    half.scale = 0.5;
    info.levels = {full, half};

    const QJsonObject json = slideJson(info, 1, "abc", {{0.25, 0.25}, core::CalibrationSource::Manual}, true);
    CHECK(json["path"] == "C:/slides/a.czi");
    CHECK(json["driver"] == "CZI");
    CHECK(json["slideId"] == "abc");
    CHECK(json["sceneIndex"] == 1);
    CHECK(json["sceneName"] == "B");
    CHECK(json["width"] == 1000);
    CHECK(json["height"] == 500);
    CHECK(json["brightfield"] == false);
    CHECK(json["magnification"] == 20.0);
    CHECK(json["compression"] == "JpegXR");
    CHECK(json["calibration"]["source"] == "manual");
    CHECK(json["zSlices"] == 5);
    CHECK(json["tFrames"] == 1);
    CHECK(json["associatedImages"].toArray() == array(R"(["label"])"));
    CHECK(json["scenes"].toArray() == array(R"([{"index":0,"name":"A","width":1000,"height":500,"channels":3},
        {"index":1,"name":"B","width":1000,"height":500,"channels":3}])"));
    CHECK(json["levels"].toArray() == array(R"([{"index":0,"width":1000,"height":500,"scale":1},
        {"index":1,"width":500,"height":250,"scale":0.5}])"));
    CHECK(json["channels"].toArray().size() == 3);
    CHECK(json["channels"][0]["name"] == "DAPI");
    CHECK(json["colorManagement"] == true);
    CHECK(json.contains("stain"));
    CHECK(json["stain"].isNull());
}

TEST_CASE("slideJson describes an RGB scene and a stain view", "[AutomationJson]")
{
    core::SlideInfo info;
    info.numChannels = 3;
    info.channelDataType = core::DataType::Byte;
    info.isBrightfield = true;
    info.resolutionX = 2.5e-7;
    info.resolutionY = 2.5e-7;
    info.channels.resize(3);
    for (core::ChannelInfo& channel : info.channels) {
        channel.dataType = core::DataType::Byte;
    }
    const core::Calibration calibration =
        core::effectiveCalibration(info.resolutionX, info.resolutionY, std::nullopt);

    const QJsonObject rgb = slideJson(info, 0, "", calibration, false);
    CHECK(rgb["calibration"]["source"] == "metadata");
    CHECK(rgb["calibration"]["micronsPerPixelX"].toDouble() == Catch::Approx(0.25));
    CHECK(rgb["brightfield"] == true);
    CHECK(rgb["colorManagement"] == false);
    CHECK(rgb["sceneName"] == "");
    CHECK(rgb["channels"][2]["dataType"] == "uint8");
    CHECK(rgb.contains("stain"));
    CHECK(rgb["stain"].isNull());

    info.stainRendition = {core::StainPreset::HE, true};
    CHECK(slideJson(info, 0, "", calibration, false)["stain"].toObject()
          == object(R"({"preset":"H&E","residual":true})"));
}

TEST_CASE("applyChannelPatches is all or nothing", "[AutomationJson]")
{
    std::vector<core::ChannelInfo> ch(2);
    const QJsonValue patches =
        QJsonDocument::fromJson(R"([{"index":0,"visible":false},{"index":7,"visible":false}])").array();
    const auto r = applyChannelPatches(ch, patches);
    REQUIRE(std::holds_alternative<jsonrpc::CommandError>(r));
    CHECK(std::get<jsonrpc::CommandError>(r).code == jsonrpc::kNotFound);
    CHECK(detailOf(std::get<jsonrpc::CommandError>(r)) == "channel 7");
    CHECK(ch[0].visible);

    const auto good = std::get<std::vector<core::ChannelInfo>>(applyChannelPatches(
        ch, QJsonDocument::fromJson(
                R"([{"index":1,"color":"#FF0080","intensity":2,"displayRange":{"min":10,"max":200}}])").array()));
    CHECK(good[1].colorR == 1.0f);
    CHECK(good[1].colorG == 0.0f);
    CHECK(good[1].colorB == Catch::Approx(128.0f / 255.0f));
    CHECK(good[1].intensity == 2.0f);
    CHECK(good[1].userOverrideRange);
    CHECK(good[1].displayRange.displayMin == 10);
    CHECK(good[1].displayRange.displayMax == 200);
    CHECK_FALSE(good[0].userOverrideRange);
    CHECK(std::get<jsonrpc::CommandError>(
              applyChannelPatches(ch, QJsonDocument::fromJson(R"([{"index":0,"color":"red"}])").array())).code
          == jsonrpc::kInvalidParams);
}

TEST_CASE("applyChannelPatches restores the automatic range", "[AutomationJson]")
{
    std::vector<core::ChannelInfo> channels(1);
    channels[0].autoDisplayRange = {5, 50, true};
    channels[0].displayRange = {5, 50, true};

    const auto edited = valueOf(applyChannelPatches(
        channels, array(R"([{"index":0,"displayRange":{"min":1,"max":2}}])")));
    CHECK_FALSE(edited[0].displayRange.autoDetected);

    const auto restored = valueOf(applyChannelPatches(edited, array(R"([{"index":0,"displayRange":"auto"}])")));
    CHECK(restored[0].displayRange.displayMin == 5);
    CHECK(restored[0].displayRange.displayMax == 50);
    CHECK(restored[0].displayRange.autoDetected);
    CHECK_FALSE(restored[0].userOverrideRange);
}

TEST_CASE("applyChannelPatches refuses each malformed patch by field", "[AutomationJson]")
{
    const std::vector<core::ChannelInfo> channels(2);
    const std::vector<std::pair<const char*, QString>> cases = {
        {R"([])", "channels"},
        {R"([5])", "channels"},
        {R"([{"visible":true}])", "index"},
        {R"([{"index":0.5}])", "index"},
        {R"([{"index":"0"}])", "index"},
        {R"([{"index":0,"visible":1}])", "visible"},
        {R"([{"index":0,"color":5}])", "color"},
        {R"([{"index":0,"intensity":4.1}])", "intensity"},
        {R"([{"index":0,"intensity":-1}])", "intensity"},
        {R"([{"index":0,"intensity":"NaN"}])", "intensity"},
        {R"([{"index":0,"displayRange":"manual"}])", "displayRange"},
        {R"([{"index":0,"displayRange":{"min":1}}])", "displayRange"},
        {R"([{"index":0,"displayRange":{"min":2,"max":2}}])", "displayRange"},
    };
    for (const auto& [json, field] : cases) {
        INFO(json);
        const auto error = errorOf(applyChannelPatches(channels, array(json)));
        CHECK(error.code == jsonrpc::kInvalidParams);
        CHECK(detailOf(error) == field);
    }
    CHECK(errorOf(applyChannelPatches(channels, QJsonValue(QJsonValue::Undefined))).code
          == jsonrpc::kInvalidParams);
    CHECK(errorOf(applyChannelPatches(channels, array(R"([{"index":-1}])"))).code == jsonrpc::kNotFound);
    CHECK(detailOf(errorOf(applyChannelPatches(channels, array(R"([{"index":10000000000}])"))))
          == "channel 10000000000");
}

// What a command reports can be sent back as it is. Each case runs the report
// through the server's check of the command's own schema and then the reader.
TEST_CASE("channels.set takes back a channel of slide.describe", "[AutomationJson]")
{
    std::vector<core::ChannelInfo> channels(2);
    channels[0].name = "DAPI";
    channels[0].dataType = core::DataType::UInt16;
    channels[0].displayRange = {12.5, 4095.0, true};
    channels[1].displayRange = {7.0, 7.0, false}; // a channel of one value
    channels[1].visible = false;
    const QJsonArray report = channelsJson(channels);
    REQUIRE(report[0].toObject()["displayRange"].toObject()["auto"].toBool());

    CHECK(slideio::viewer::app::unknownParameter(channelsSetParamsSchema(), QJsonObject{{"channels", report}})
          == std::nullopt);
    const auto patched = valueOf(applyChannelPatches(channels, report));
    CHECK(patched[0].displayRange.displayMin == 12.5);
    CHECK(patched[0].displayRange.displayMax == 4095.0);
    CHECK(patched[0].displayRange.autoDetected);
    CHECK_FALSE(patched[0].userOverrideRange); // the same numbers, so it stays automatic
    CHECK(patched[0].name == "DAPI");
    CHECK(patched[1].displayRange.displayMin == 7.0);
    CHECK_FALSE(patched[1].visible);

    // Other numbers are applied, whatever "auto" says, and so are the same
    // numbers without it.
    const auto moved = valueOf(applyChannelPatches(
        channels, array(R"([{"index":0,"displayRange":{"min":12.5,"max":4000,"auto":true}}])")));
    CHECK(moved[0].displayRange.displayMax == 4000.0);
    CHECK(moved[0].userOverrideRange);
    for (const char* json : {R"([{"index":0,"displayRange":{"min":12.5,"max":4095}}])",
                             R"([{"index":0,"displayRange":{"min":12.5,"max":4095,"auto":false}}])"}) {
        INFO(json);
        CHECK(valueOf(applyChannelPatches(channels, array(json)))[0].userOverrideRange);
    }

    // A fixed range is not made automatic by "auto": true.
    channels[0].userOverrideRange = true;
    const auto fixed = valueOf(applyChannelPatches(
        channels, array(R"([{"index":0,"displayRange":{"min":12.5,"max":4095,"auto":true}}])")));
    CHECK(fixed[0].userOverrideRange);

    // The misspelt key next to an ignored one is still refused.
    const auto misspelt = array(R"([{"index":0,"name":"x","displayRange":{"min":0,"max":1,"auto":true,"mx":2}}])");
    CHECK(slideio::viewer::app::unknownParameter(channelsSetParamsSchema(), QJsonObject{{"channels", misspelt}})
          == QString("channels[0].displayRange.mx"));
}

TEST_CASE("layers.set takes back a layer of layers.list", "[AutomationJson]")
{
    std::vector<core::AnnotationLayer> layers = core::defaultLayers();
    layers[1].locked = true;
    layers[1].opacity = 0.4;
    QJsonObject report = layerJson(layers[1], 3, true);
    CHECK(slideio::viewer::app::unknownParameter(layersSetParamsSchema(), report) == std::nullopt);
    CHECK(valueOf(applyLayerPatch(layers, report)) == layers);

    report["name"] = "Renamed"; // ignored, as the schema says
    CHECK(valueOf(applyLayerPatch(layers, report)) == layers);
}

TEST_CASE("results.set_layer takes back a view of results.describe", "[AutomationJson]")
{
    core::ResultLayerInfo info;
    info.name = "nuclei";
    info.classes = {{"Tumor", 7}};
    core::ResultsLayerView view;
    view.fill = true;
    view.hiddenClasses = {"Tumor", "", "dropped by a later run"};
    QJsonObject params = resultsLayerJson(info, 1, view, false, {}, {0, 0, 255})["view"].toObject();
    params["layer"] = 1;
    CHECK(slideio::viewer::app::unknownParameter(resultsSetLayerParamsSchema(), params) == std::nullopt);
    const auto patched = valueOf(applyResultsLayerPatch(view, info.classes, params));
    CHECK(patched.fill);
    CHECK(patched.hiddenClasses == view.hiddenClasses);
}

TEST_CASE("applyLayerPatch clamps opacity and refuses an unknown id", "[AutomationJson]")
{
    const std::vector<core::AnnotationLayer> layers = core::defaultLayers();

    const auto faded = valueOf(applyLayerPatch(layers, object(R"({"id":"teaching","opacity":7})")));
    CHECK(core::findLayer(faded, "teaching")->opacity == 1.0);
    const auto clear = valueOf(applyLayerPatch(layers, object(R"({"id":"teaching","opacity":-7})")));
    CHECK(core::findLayer(clear, "teaching")->opacity == 0.0);

    const auto unknown = errorOf(applyLayerPatch(layers, object(R"({"id":"nope"})")));
    CHECK(unknown.code == jsonrpc::kNotFound);
    CHECK(detailOf(unknown).contains("nope"));

    const auto hidden = valueOf(applyLayerPatch(layers, object(R"({"id":"diagnostic","visible":false})")));
    std::vector<core::AnnotationLayer> expected = layers;
    expected[0].visible = false;
    CHECK(hidden == expected);

    const auto locked = valueOf(applyLayerPatch(layers, object(R"({"id":"research","locked":true})")));
    CHECK(core::findLayer(locked, "research")->locked);

    const std::vector<std::pair<const char*, QString>> bad = {
        {R"({})", "id"},
        {R"({"id":5})", "id"},
        {R"({"id":"teaching","visible":"no"})", "visible"},
        {R"({"id":"teaching","locked":0})", "locked"},
        {R"({"id":"teaching","opacity":"1"})", "opacity"},
    };
    for (const auto& [json, field] : bad) {
        INFO(json);
        const auto error = errorOf(applyLayerPatch(layers, object(json)));
        CHECK(error.code == jsonrpc::kInvalidParams);
        CHECK(detailOf(error) == field);
    }
}

TEST_CASE("layerJson writes a layers.list entry", "[AutomationJson]")
{
    core::AnnotationLayer layer;
    layer.id = "teaching";
    layer.name = "Teaching";
    layer.visible = false;
    layer.locked = true;
    layer.opacity = 0.5;
    CHECK(layerJson(layer, 4, true) == object(R"({"id":"teaching","name":"Teaching","visible":false,
        "locked":true,"opacity":0.5,"annotationCount":4,"active":true})"));
}

TEST_CASE("annotationJson names the serializer's type and the effective layer", "[AutomationJson]")
{
    core::AnnotationProperties properties;
    properties.label = "Margin";
    properties.classification = "Tumor";
    const core::Annotation annotation("a1", core::RectangleGeometry{{10, 20}, {40, 60}}, properties, {});
    REQUIRE(annotation.layerId().empty());

    CHECK(annotationJson(annotation, core::defaultLayers(), true)
          == object(R"({"id":"a1","type":"rectangle","label":"Margin","classification":"Tumor",
        "layerId":"diagnostic","bounds":{"x":10,"y":20,"width":30,"height":40},"selected":true})"));
}

TEST_CASE("snapshotTargetSize caps the long edge and never upscales", "[AutomationJson]")
{
    CHECK(std::get<QSize>(snapshotTargetSize({3000, 2000}, 1500)) == QSize(1500, 1000));
    CHECK(std::get<QSize>(snapshotTargetSize({2000, 3000}, 1500)) == QSize(1000, 1500));
    CHECK(std::get<QSize>(snapshotTargetSize({800, 600}, 1500)) == QSize(800, 600));
    CHECK(std::get<QSize>(snapshotTargetSize({9000, 100}, 10000)) == QSize(4096, 46));
    // The short edge never rounds away.
    CHECK(std::get<QSize>(snapshotTargetSize({5000, 1}, 100)) == QSize(100, 1));
    CHECK(std::holds_alternative<jsonrpc::CommandError>(snapshotTargetSize({800, 600}, 0)));
    const auto error = errorOf(snapshotTargetSize({800, 600}, -5));
    CHECK(error.code == jsonrpc::kInvalidParams);
    CHECK(detailOf(error) == "maxEdge");
}

TEST_CASE("resultsLayerJson and applyResultsLayerPatch", "[AutomationJson]")
{
    core::ResultLayerInfo info;
    info.name = "nuclei";
    info.objectCount = 12;
    info.classes = {{"Tumor", 7}, {"Stroma", 3}};
    info.unclassifiedCount = 2;
    info.stageState = "stale";

    const auto view = valueOf(applyResultsLayerPatch(
        {}, info.classes, object(R"({"layer":0,"visible":false,"fill":true,"fillOpacity":3,"colourByClass":false,
            "hiddenClasses":["Stroma"],"colour":"#102030"})")));
    CHECK_FALSE(view.visible);
    CHECK(view.fill);
    CHECK(view.fillOpacity == 1.0);
    CHECK_FALSE(view.colourByClass);
    CHECK(view.hiddenClasses == std::vector<std::string>{"Stroma"});

    const std::vector<core::Color> classColours = {{255, 0, 0}, {0, 255, 0}};
    CHECK(resultsLayerJson(info, 1, view, true, classColours, {0, 0, 255})
          == object(R"({"index":1,"name":"nuclei","objectCount":12,"unclassifiedCount":2,"stageState":"stale",
        "updating":true,"classes":[{"name":"Tumor","count":7,"color":"#ff0000"},
                                   {"name":"Stroma","count":3,"color":"#00ff00"}],
        "view":{"visible":false,"fill":true,"fillOpacity":1,"colourByClass":false,
                "hiddenClasses":["Stroma"],"colour":"#102030"}})"));

    // Null clears the layer's own colour, and the view then reports the default one.
    const auto cleared = valueOf(applyResultsLayerPatch(view, info.classes, object(R"({"colour":null})")));
    CHECK_FALSE(cleared.colour.has_value());
    CHECK(cleared.fill);
    const QJsonObject json = resultsLayerJson(info, 1, cleared, false, classColours, {0, 0, 255});
    CHECK(json["view"]["colour"] == "#0000ff");

    // A patch that names nothing changes nothing.
    const auto same = valueOf(applyResultsLayerPatch(view, info.classes, {}));
    CHECK(same.colour.has_value());
    CHECK(same.hiddenClasses == view.hiddenClasses);
}

TEST_CASE("resultsLayerJson survives fewer class colours than classes", "[AutomationJson]")
{
    core::ResultLayerInfo info;
    info.classes = {{"Tumor", 7}};
    const QJsonObject json = resultsLayerJson(info, 0, {}, false, {}, {0, 0, 255});
    CHECK(json["classes"][0]["color"] == "#0000ff");
}

TEST_CASE("applyResultsLayerPatch refuses each malformed field by name", "[AutomationJson]")
{
    const std::vector<std::pair<const char*, QString>> cases = {
        {R"({"visible":1})", "visible"},
        {R"({"fill":"yes"})", "fill"},
        {R"({"colourByClass":null})", "colourByClass"},
        {R"({"fillOpacity":"NaN"})", "fillOpacity"},
        {R"({"hiddenClasses":"Tumor"})", "hiddenClasses"},
        {R"({"hiddenClasses":["Tumor",5]})", "hiddenClasses"},
        {R"({"colour":"blue"})", "colour"},
        {R"({"colour":5})", "colour"},
    };
    for (const auto& [json, field] : cases) {
        INFO(json);
        const auto error = errorOf(applyResultsLayerPatch({}, {{"Tumor", 1}}, object(json)));
        CHECK(error.code == jsonrpc::kInvalidParams);
        CHECK(detailOf(error) == field);
    }
}

TEST_CASE("applyResultsLayerPatch hides classes by the layer's own spelling", "[AutomationJson]")
{
    const std::vector<core::ResultClassInfo> classes = {{"Tumor", 7}, {"stroma", 3}, {"Stroma", 1}};
    core::ResultsLayerView view;
    view.hiddenClasses = {"dropped by a later run"};
    const auto hide = [&](const QJsonArray& names) {
        return applyResultsLayerPatch(view, classes, QJsonObject{{"hiddenClasses", names}});
    };
    using Names = std::vector<std::string>;

    CHECK(valueOf(hide({"TUMOR"})).hiddenClasses == Names{"Tumor"});
    // Classes that differ in case only: the exact spelling is the one meant.
    CHECK(valueOf(hide({"Stroma"})).hiddenClasses == Names{"Stroma"});
    CHECK(valueOf(hide({"tumor", "Tumor"})).hiddenClasses == Names{"Tumor"});
    // What results.describe reports can be sent back as it is.
    CHECK(valueOf(hide({"", "dropped by a later run"})).hiddenClasses == Names{"", "dropped by a later run"});
    CHECK(valueOf(hide({})).hiddenClasses.empty());

    const auto error = errorOf(hide({"Tumor", "necrosis"}));
    CHECK(error.code == jsonrpc::kNotFound);
    CHECK(detailOf(error) == "hiddenClasses");
    CHECK(error.message.contains("necrosis"));
}

TEST_CASE("pathRefusal wants an absolute path with the right ending", "[AutomationJson]")
{
#ifdef Q_OS_WIN
    const QString folder = "D:/work";
    CHECK_FALSE(pathRefusal("savePath", R"(\\server\share\a.png)", ".png").has_value());
    CHECK(pathRefusal("savePath", "D:a.png", ".png").has_value()); // relative to the drive's own folder
    CHECK(pathRefusal("savePath", "/work/a.png", ".png").has_value()); // relative to the current drive
#else
    const QString folder = "/work";
#endif
    CHECK_FALSE(pathRefusal("savePath", folder + "/a.png", ".png").has_value());
    CHECK_FALSE(pathRefusal("savePath", folder + "/A.PNG", ".png").has_value());
    CHECK_FALSE(pathRefusal("workspace", folder + "/run.ws").has_value());

    for (const QString& bad : {QString("a.png"), QString("./a.png"), QString("../a.png"), folder + "/a.txt",
                               folder + "/slide.svs", folder}) {
        INFO(bad.toStdString());
        const auto error = pathRefusal("savePath", bad, ".png");
        REQUIRE(error.has_value());
        CHECK(error->code == jsonrpc::kInvalidParams);
        CHECK(detailOf(*error) == "savePath");
    }
    CHECK(pathRefusal("workspace", "run.ws").has_value());

    CHECK_FALSE(pathRefusal("path", folder + "/slide.svs").has_value());
    const auto relative = pathRefusal("path", "slide.svs");
    REQUIRE(relative.has_value());
    CHECK(relative->code == jsonrpc::kInvalidParams);
    CHECK(detailOf(*relative) == "path");
}

TEST_CASE("resultDetailsJson writes the selected object", "[AutomationJson]")
{
    core::ResultDetails details;
    details.layer = "nuclei";
    details.classes = {"Tumor"};
    details.stage = "segment";
    details.measurements = {{"area", 12.5, "um2", "segment"}};
    CHECK(resultDetailsJson("o1", details)
          == object(R"({"id":"o1","layer":"nuclei","classes":["Tumor"],"stage":"segment",
        "measurements":[{"name":"area","value":12.5,"unit":"um2","assertedBy":"segment"}]})"));
}

TEST_CASE("elideParamsForLog leaves short parameters as they are", "[AutomationJson]")
{
    CHECK(elideParamsForLog({}) == "{}");
    CHECK(elideParamsForLog({{"path", "C:/slides/a.svs"}, {"z", 3}}) == R"({"path":"C:/slides/a.svs","z":3})");
    // 200 characters are still written; the limit is on characters, not bytes.
    const QString longest(200, QChar(0x00FC));
    CHECK(elideParamsForLog({{"label", longest}}) == "{\"label\":\"" + longest.toUtf8() + "\"}");
}

TEST_CASE("elideParamsForLog writes the byte count of a long string at any depth", "[AutomationJson]")
{
    const QString ascii(201, 'a');
    const QString umlauts(201, QChar(0x00FC));
    CHECK(elideParamsForLog({{"notes", ascii}}) == R"({"notes":"<201 bytes>"})");
    CHECK(elideParamsForLog({{"items", QJsonArray{QJsonObject{{"label", umlauts}}, ascii, "b"}}})
          == R"({"items":[{"label":"<402 bytes>"},"<201 bytes>","b"]})");
}

TEST_CASE("elideParamsForLog never writes what a png key holds", "[AutomationJson]")
{
    CHECK(elideParamsForLog({{"png", "iVBORw0KGgo="}}) == R"({"png":"<12 bytes>"})");
    CHECK(elideParamsForLog({{"image", QJsonObject{{"png", "abc"}, {"width", 5}}}})
          == R"({"image":{"png":"<3 bytes>","width":5}})");
    CHECK(elideParamsForLog({{"png", QJsonArray{1, 2}}}) == R"({"png":"<5 bytes>"})");
}

TEST_CASE("elideParamsForLog writes the item count of a long array", "[AutomationJson]")
{
    QJsonArray numbers;
    for (int i = 0; i < 32; ++i) {
        numbers.append(1);
    }
    CHECK(elideParamsForLog({{"v", numbers}}).count("1,") == 31);
    numbers.append(1);
    CHECK(elideParamsForLog({{"v", numbers}}) == R"({"v":"<33 items>"})");
    CHECK(elideParamsForLog({{"rings", QJsonArray{numbers, 2}}}) == R"({"rings":["<33 items>",2]})");
}

TEST_CASE("elideParamsForLog cuts its result to 2000 bytes between characters", "[AutomationJson]")
{
    // Two-byte characters after prefixes of either parity: one of the two puts
    // the cut inside a character.
    for (const QString& prefix : {QString("k"), QString("kk")}) {
        QJsonObject params;
        for (int i = 10; i < 30; ++i) {
            params.insert(prefix + QString::number(i), QString(150, QChar(0x00FC)));
        }
        const QByteArray whole = QJsonDocument(params).toJson(QJsonDocument::Compact);
        const QByteArray text = elideParamsForLog(params);
        const QByteArray marker = QString(QChar(0x2026)).toUtf8();
        INFO(prefix.toStdString());
        CHECK(text.size() <= 2000);
        CHECK(text.size() >= 1999);
        REQUIRE(text.endsWith(marker));
        CHECK(whole.startsWith(text.chopped(marker.size())));
        CHECK(QString::fromUtf8(text).toUtf8() == text);
        CHECK_FALSE(QString::fromUtf8(text).contains(QChar::ReplacementCharacter));
    }
}

TEST_CASE("elideMethodForLog keeps a method name to one short line", "[AutomationJson]")
{
    CHECK(elideMethodForLog("viewer.state") == "viewer.state");
    CHECK(elideMethodForLog("a\r\nb\tc") == "a??b?c");
    CHECK(elideMethodForLog(QString("a") + QChar(0x2028) + "b") == "a?b");
    CHECK(elideMethodForLog(QString(200, 'm')) == QString(200, 'm'));
    CHECK(elideMethodForLog(QString(201, 'm')) == "<201 bytes>");
}
