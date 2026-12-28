#include "slideio/viewer/ui/AutomationCommands.h"

#include "slideio/viewer/app/AnnotationModel.h"
#include "slideio/viewer/app/AutomationServer.h"
#include "slideio/viewer/app/ResultsOverlayService.h"
#include "slideio/viewer/core/AnnotationCategories.h"
#include "slideio/viewer/core/AnnotationGeoJson.h"
#include "slideio/viewer/core/AnnotationLayer.h"
#include "slideio/viewer/ui/AutomationJson.h"
#include "slideio/viewer/ui/BuildInfo.h"
#include "slideio/viewer/ui/DriverFilters.h"
#include "slideio/viewer/ui/MainWindow.h"
#include "slideio/viewer/ui/ViewportController.h"
#include "slideio/viewer/ui/ViewportWidget.h"

#include <QApplication>
#include <QBuffer>
#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QMetaObject>
#include <QObject>
#include <QPointer>
#include <QSaveFile>
#include <QSize>
#include <QString>
#include <QStringList>

#include <algorithm>
#include <chrono>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace slideio::viewer::ui
{

namespace
{

QJsonObject noParamsSchema()
{
    return {{QStringLiteral("type"), QStringLiteral("object")}, {QStringLiteral("additionalProperties"), false}};
}

/// An object schema naming the top-level keys of a result.
QJsonObject objectSchema(const QJsonObject& properties)
{
    return {{QStringLiteral("type"), QStringLiteral("object")}, {QStringLiteral("properties"), properties}};
}

/// {"type": name}, or {"type": [names...]} for a key that may be null.
QJsonObject typeSchema(std::initializer_list<const char*> names)
{
    if (names.size() == 1) {
        return {{QStringLiteral("type"), QString::fromLatin1(*names.begin())}};
    }
    QJsonArray types;
    for (const char* name : names) {
        types.append(QString::fromLatin1(name));
    }
    return {{QStringLiteral("type"), types}};
}

/// A key that a report carries and a client may send back with the rest of it.
/// Of any type, since its value is not read.
QJsonObject ignoredParamSchema(const QString& description)
{
    return {{QStringLiteral("description"), description}};
}

/// One parameter of a command. An undefined `fallback` means there is no default.
QJsonObject paramSchema(const char* type, const QString& description,
                        const QJsonValue& fallback = QJsonValue(QJsonValue::Undefined))
{
    QJsonObject schema{{QStringLiteral("type"), QString::fromLatin1(type)},
                       {QStringLiteral("description"), description}};
    if (!fallback.isUndefined()) {
        schema.insert(QStringLiteral("default"), fallback);
    }
    return schema;
}

/// `schema` with the smallest value the viewer accepts. Only for what it
/// refuses below that: a client library enforces the schema before it sends, so
/// a bound on a clamped parameter would refuse what the viewer takes.
QJsonObject atLeast(QJsonObject schema, double minimum)
{
    schema.insert(QStringLiteral("minimum"), minimum);
    return schema;
}

/// The same for both ends.
QJsonObject between(QJsonObject schema, double minimum, double maximum)
{
    schema = atLeast(std::move(schema), minimum);
    schema.insert(QStringLiteral("maximum"), maximum);
    return schema;
}

/// The schema of a command's params: these properties and no others.
QJsonObject paramsSchema(const QJsonObject& properties, const QStringList& required = {})
{
    QJsonObject schema = objectSchema(properties);
    schema.insert(QStringLiteral("additionalProperties"), false);
    if (!required.isEmpty()) {
        schema.insert(QStringLiteral("required"), QJsonArray::fromStringList(required));
    }
    return schema;
}

/// A nested object parameter whose every property is required.
QJsonObject objectParamSchema(const QString& description, const QJsonObject& properties)
{
    QJsonObject schema = paramsSchema(properties, properties.keys());
    schema.insert(QStringLiteral("description"), description);
    return schema;
}

QJsonObject rectParamSchema(const QString& description)
{
    return objectParamSchema(
        description,
        {{QStringLiteral("x"), paramSchema("number", QStringLiteral("Left edge."))},
         {QStringLiteral("y"), paramSchema("number", QStringLiteral("Top edge."))},
         {QStringLiteral("width"), paramSchema("number", QStringLiteral("Width, above 0."))},
         {QStringLiteral("height"), paramSchema("number", QStringLiteral("Height, above 0."))}});
}

QJsonObject expectedRevisionSchema()
{
    return atLeast(paramSchema("integer",
                               QStringLiteral("The revision this request is based on. When the viewer's state has "
                                              "changed since, nothing is done and StaleContext is returned.")),
                   0);
}

/// `params[key]` as a whole number of at least `minimum`; nothing when absent.
jsonrpc::Expected<std::optional<qint64>> readInteger(const QJsonObject& params, const QString& key, qint64 minimum)
{
    const QJsonValue value = params.value(key);
    if (value.isUndefined()) {
        return std::optional<qint64>();
    }
    const std::optional<qint64> number = wholeNumber(value);
    if (!number || *number < minimum) {
        return invalidParam(key, QStringLiteral("%1 must be a whole number, %2 or above.").arg(key).arg(minimum));
    }
    return number;
}

int clampedToInt(qint64 value)
{
    return static_cast<int>(std::clamp<qint64>(value, std::numeric_limits<int>::min(),
                                               std::numeric_limits<int>::max()));
}

/// A string that must not be empty; nothing when absent.
jsonrpc::Expected<std::optional<QString>> readText(const QJsonObject& params, const QString& key)
{
    const QJsonValue value = params.value(key);
    if (value.isUndefined()) {
        return std::optional<QString>();
    }
    if (value.toString().isEmpty()) {
        return invalidParam(key, QStringLiteral("%1 must be a non-empty string.").arg(key));
    }
    return std::optional<QString>(value.toString());
}

/// A string that must be given and not be empty.
jsonrpc::Expected<QString> requireText(const QJsonObject& params, const QString& key)
{
    const auto text = readText(params, key);
    if (const auto* error = std::get_if<jsonrpc::CommandError>(&text)) {
        return *error;
    }
    const std::optional<QString>& value = std::get<0>(text);
    if (!value.has_value()) {
        return invalidParam(key, QStringLiteral("%1 is required.").arg(key));
    }
    return *value;
}

/// Why a command that works on the shown scene cannot run now, if it cannot.
std::optional<jsonrpc::CommandError> sceneRefusal(MainWindow& window)
{
    const ViewportWidget& viewport = window.viewport();
    if (!viewport.isSlideOpen()) {
        return jsonrpc::CommandError{jsonrpc::kNoSlide, QStringLiteral("No slide is open"), {}};
    }
    if (viewport.isAuxImageShown()) {
        return jsonrpc::CommandError{jsonrpc::kNoSlide, QStringLiteral("An associated image is shown"), {}};
    }
    return std::nullopt;
}

/// Why a command that works on the scene's annotations or layers cannot run now,
/// if it cannot. After a failed load the model is empty without the scene being
/// empty, and an answer from it would be a false "no annotations"; the exports
/// refuse the same state.
std::optional<jsonrpc::CommandError> annotationsRefusal(MainWindow& window)
{
    if (auto refusal = sceneRefusal(window)) {
        return refusal;
    }
    if (!window.annotationsLoaded()) {
        return jsonrpc::CommandError{
            jsonrpc::kRefused,
            QStringLiteral("This scene's annotations were not loaded; the viewer's status bar says why."),
            {{QStringLiteral("detail"), QStringLiteral("annotationsNotLoaded")}}};
    }
    return std::nullopt;
}

/// The refusal of a request made against a state that has changed since.
std::optional<jsonrpc::CommandError> staleRefusal(const MainWindow& window, std::optional<quint64> expectedRevision)
{
    if (!expectedRevision.has_value() || *expectedRevision == window.stateRevision()) {
        return std::nullopt;
    }
    return jsonrpc::CommandError{
        jsonrpc::kStaleContext,
        QStringLiteral("The viewer's state has changed since revision %1").arg(*expectedRevision),
        {{QStringLiteral("revision"), static_cast<qint64>(window.stateRevision())}}};
}

/// The current view, or null when no scene is drawn: nothing open, a slide
/// still loading, or an associated image.
QJsonValue currentViewJson(MainWindow& window)
{
    const ViewportWidget& viewport = window.viewport();
    const ViewportController* controller = viewport.controller();
    if (controller == nullptr || viewport.isAuxImageShown()) {
        return QJsonValue::Null;
    }
    const core::Viewport& view = controller->viewport();
    ViewState state;
    state.rect = view.visibleSlideRect();
    state.centerX = view.centerX();
    state.centerY = view.centerY();
    state.scale = view.scale();
    state.z = viewport.currentZSlice();
    state.t = viewport.currentTFrame();
    state.viewportWidth = view.screenWidth();
    state.viewportHeight = view.screenHeight();
    state.revision = window.stateRevision();
    return viewJson(state);
}

QJsonValue openSlideJson(MainWindow& window)
{
    const ViewportWidget& viewport = window.viewport();
    if (!viewport.isSlideOpen()) {
        return QJsonValue::Null;
    }
    return QJsonObject{
        {QStringLiteral("path"), QString::fromStdString(viewport.currentFilePath())},
        {QStringLiteral("sceneIndex"), viewport.currentSceneIndex()},
        {QStringLiteral("slideId"), QString::fromStdString(viewport.currentSlideId())},
        // The viewport does not expose the name, and nothing in the UI shows an
        // associated image in the viewport: they open in a window of their own.
        {QStringLiteral("associatedImage"), QJsonValue::Null},
    };
}

QJsonObject describeJson(const app::AutomationServer& server)
{
    return {
        {QStringLiteral("application"),
         QJsonObject{{QStringLiteral("name"), QStringLiteral("SlideIO Viewer")},
                     {QStringLiteral("version"), QString::fromLatin1(kAppVersion)},
                     {QStringLiteral("pid"), QCoreApplication::applicationPid()}}},
        {QStringLiteral("protocolVersion"), kProtocolVersion},
        {QStringLiteral("commands"), server.catalog()},
    };
}

/// {annotationId}, or null when nothing is selected.
QJsonValue selectionJson(const app::AnnotationModel& model)
{
    if (model.selectedId().empty()) {
        return QJsonValue::Null;
    }
    return QJsonObject{{QStringLiteral("annotationId"), QString::fromStdString(model.selectedId())}};
}

QJsonObject stateJson(MainWindow& window)
{
    // The service outlives a slide close, so that a reopen can keep it; until
    // then nothing is shown and the Results tab reads detached.
    const bool attached = window.viewport().isSlideOpen() && window.resultsService().attached();
    return {
        {QStringLiteral("revision"), static_cast<qint64>(window.stateRevision())},
        {QStringLiteral("slide"), openSlideJson(window)},
        {QStringLiteral("loading"), window.slideLoadInFlight()},
        {QStringLiteral("view"), currentViewJson(window)},
        {QStringLiteral("results"),
         QJsonObject{{QStringLiteral("attached"), attached},
                     {QStringLiteral("workspace"),
                      attached ? QJsonValue(QString::fromStdString(window.resultsWorkspacePath()))
                               : QJsonValue(QJsonValue::Null)}}},
        {QStringLiteral("selection"), selectionJson(window.annotationModel())},
        {QStringLiteral("modalDialog"), QApplication::activeModalWidget() != nullptr},
    };
}

/// The `slide.describe` result. Only while a scene is shown.
QJsonObject currentSlideJson(MainWindow& window)
{
    const ViewportWidget& viewport = window.viewport();
    const ViewportController* controller = viewport.controller();
    // Another window may have changed this scene's calibration since it opened.
    window.refreshCalibrationIfChanged();
    const bool colorManaged = controller != nullptr && controller->colorMode() == core::ColorMode::Managed;
    return slideJson(viewport.slideInfo(), viewport.currentSceneIndex(), viewport.currentSlideId(),
                     window.calibration(), colorManaged);
}

bool hasScene(const core::SlideInfo& info, qint64 index)
{
    return std::any_of(info.scenes.begin(), info.scenes.end(),
                       [index](const core::SceneInfo& scene) { return scene.index == index; });
}

jsonrpc::CommandError sceneNotFound(qint64 index)
{
    return itemNotFound(QStringLiteral("scene %1").arg(index));
}

/// The one open a command may be waiting for. Opens are asynchronous, so the
/// request is answered from the viewport's signals.
class PendingOpen : public QObject
{
public:
    explicit PendingOpen(MainWindow& window) : m_window(window) {}

    /// Set while any open is under way, this object's or the user's.
    std::optional<jsonrpc::CommandError> busyRefusal() const
    {
        if (!m_respond.has_value() && !m_window.slideLoadInFlight()) {
            return std::nullopt;
        }
        return jsonrpc::CommandError{jsonrpc::kBusy,
                                     QStringLiteral("The viewer is opening a slide"),
                                     {{QStringLiteral("reason"), QStringLiteral("an open is in progress")}}};
    }

    void openFile(const std::string& path, const std::string& driverId, qint64 scene, app::Responder respond)
    {
        begin(path, scene, std::move(respond));
        m_window.openSlide(path, driverId);
        // Only now: openSlide() releases the previous slide before it returns,
        // and the loadingFinished that emits would read as "superseded".
        listen();
    }

    /// `scene` must be one of the open slide's.
    void openScene(qint64 scene, app::Responder respond)
    {
        begin(m_window.viewport().currentFilePath(), scene, std::move(respond));
        startScene();
    }

private:
    void begin(const std::string& path, qint64 scene, app::Responder respond)
    {
        m_path = path;
        m_scene = scene;
        m_respond = std::move(respond);
    }

    void startScene()
    {
        // It fits an int: it is a scene the slide has.
        if (!m_window.setScene(static_cast<int>(m_scene))) {
            fail({jsonrpc::kFailed, QStringLiteral("Scene %1 could not be opened").arg(m_scene), {}});
            return;
        }
        // After the call, for the reason given in openFile().
        listen();
    }

    void listen()
    {
        ViewportWidget* viewport = &m_window.viewport();
        connect(viewport, &ViewportWidget::slideOpened, this, [this](const std::string& path) { onOpened(path); });
        connect(viewport, &ViewportWidget::errorOccurred, this, [this](const std::string& message) {
            fail({jsonrpc::kFailed, QString::fromStdString(message), {}});
        });
        // Both outcomes above are emitted before loadingFinished and stop the
        // listening, so arriving here means another open or a close came first.
        connect(viewport, &ViewportWidget::loadingFinished, this, [this]() { failSuperseded(); });
    }

    void stopListening() { disconnect(&m_window.viewport(), nullptr, this, nullptr); }

    void onOpened(const std::string& path)
    {
        if (path != m_path) {
            return;
        }
        if (m_window.viewport().currentSceneIndex() == m_scene) {
            const QJsonObject slide = currentSlideJson(m_window);
            finish().result(slide);
            return;
        }
        if (!hasScene(m_window.viewport().slideInfo(), m_scene)) {
            fail(sceneNotFound(m_scene));
            return;
        }
        // Not from inside this signal: the viewport is still installing the
        // first scene, and its closing loadingFinished would take down the
        // loading state of the second open. The request stays pending meanwhile.
        stopListening();
        QMetaObject::invokeMethod(this, [this]() { continueToScene(); }, Qt::QueuedConnection);
    }

    void continueToScene()
    {
        // The user may have closed the slide or opened something in between.
        const ViewportWidget& viewport = m_window.viewport();
        if (m_window.slideLoadInFlight() || sceneRefusal(m_window).has_value()
            || viewport.currentFilePath() != m_path) {
            failSuperseded();
            return;
        }
        startScene();
    }

    /// Ends the wait and hands back the responder to answer.
    app::Responder finish()
    {
        stopListening();
        app::Responder respond = std::move(*m_respond);
        m_respond.reset();
        return respond;
    }

    void fail(const jsonrpc::CommandError& failure) { finish().error(failure); }

    void failSuperseded()
    {
        fail({jsonrpc::kSuperseded, QStringLiteral("another open or a close replaced this one"), {}});
    }

    MainWindow& m_window;
    std::string m_path;
    qint64 m_scene = 0; ///< as the client gave it, which may be no scene at all
    std::optional<app::Responder> m_respond; ///< set exactly while an open is pending
};

/// `value` kept within one slide length of the slide. The tile arithmetic casts
/// positions to int, which a client's arbitrary number would overflow.
double clampedCentre(double value, int slideLength)
{
    return std::clamp(value, -static_cast<double>(slideLength), 2.0 * slideLength);
}

/// Shows a slide rectangle, its centre clamped as clampedCentre() does.
void showSlideRect(ViewportWidget& viewport, const core::Rect<double>& rect, double margin)
{
    // Far past what the minimum zoom can show, and small enough that the centre
    // survives being stored as a corner.
    constexpr double kMaxExtent = 1e9;
    const core::SlideInfo& info = viewport.slideInfo();
    const double centerX = clampedCentre(rect.x + rect.width / 2.0, info.width);
    const double centerY = clampedCentre(rect.y + rect.height / 2.0, info.height);
    core::RectF target;
    target.width = std::min(rect.width, kMaxExtent);
    target.height = std::min(rect.height, kMaxExtent);
    target.x = centerX - target.width / 2.0;
    target.y = centerY - target.height / 2.0;
    viewport.showRect(target, margin);
}

struct SnapshotParams
{
    std::optional<core::Rect<double>> region;
    int maxEdge = kDefaultSnapshotMaxEdge;
    int waitMs = kDefaultSnapshotWaitMs;
    bool overlays = true;
    QString savePath; ///< empty: the picture goes into the answer
    std::optional<quint64> expectedRevision;
};

jsonrpc::Expected<SnapshotParams> parseSnapshot(const QJsonObject& params)
{
    SnapshotParams out;
    const QJsonValue region = params.value(QStringLiteral("region"));
    if (!region.isUndefined()) {
        const auto parsed = parseRect(region, QStringLiteral("region"));
        if (const auto* error = std::get_if<jsonrpc::CommandError>(&parsed)) {
            return *error;
        }
        out.region = std::get<core::Rect<double>>(parsed);
    }

    const auto maxEdge = readInteger(params, QStringLiteral("maxEdge"), 1);
    if (const auto* error = std::get_if<jsonrpc::CommandError>(&maxEdge)) {
        return *error;
    }
    out.maxEdge = clampedToInt(std::get<0>(maxEdge).value_or(out.maxEdge));

    const auto waitMs = readInteger(params, QStringLiteral("waitMs"), 0);
    if (const auto* error = std::get_if<jsonrpc::CommandError>(&waitMs)) {
        return *error;
    }
    out.waitMs = clampedToInt(std::get<0>(waitMs).value_or(out.waitMs));

    if (const auto error = readFlag(params, QStringLiteral("overlays"), out.overlays)) {
        return *error;
    }

    const auto savePath = readText(params, QStringLiteral("savePath"));
    if (const auto* error = std::get_if<jsonrpc::CommandError>(&savePath)) {
        return *error;
    }
    if (const std::optional<QString>& path = std::get<0>(savePath)) {
        if (const auto refusal = pathRefusal(QStringLiteral("savePath"), *path, QStringLiteral(".png"))) {
            return *refusal;
        }
        out.savePath = *path;
    }

    const auto revision = readInteger(params, QStringLiteral("expectedRevision"), 0);
    if (const auto* error = std::get_if<jsonrpc::CommandError>(&revision)) {
        return *error;
    }
    if (const std::optional<qint64> number = std::get<0>(revision)) {
        out.expectedRevision = static_cast<quint64>(*number);
    }
    return out;
}

/// `image` as a PNG whose longer edge is at most `maxEdge`; empty on failure.
/// `size` receives the PNG's size in pixels.
QByteArray encodeSnapshot(QImage image, int maxEdge, QSize& size)
{
    // Whatever alpha blending left in the framebuffer is not on the screen.
    if (image.hasAlphaChannel()) {
        image = image.convertToFormat(QImage::Format_RGB32);
    }
    // From the picture, not from the size computed at the request: the window
    // may have been resized while the tiles loaded.
    const auto target = snapshotTargetSize(image.size(), maxEdge);
    if (const auto* wanted = std::get_if<QSize>(&target); wanted != nullptr && *wanted != image.size()) {
        // Scaled before encoding: this is the UI thread, and a full-size
        // framebuffer takes over a second to encode.
        image = image.scaled(*wanted, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    }
    size = image.size();

    QByteArray png;
    QBuffer buffer(&png);
    if (!buffer.open(QIODevice::WriteOnly) || !image.save(&buffer, "PNG")) {
        return {};
    }
    return png;
}

/// The system's reason when the file could not be written whole; a file already
/// there is then left as it was.
std::optional<QString> writeFile(const QString& path, const QByteArray& bytes)
{
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        return file.errorString();
    }
    if (file.write(bytes) != bytes.size() || !file.commit()) {
        return file.errorString();
    }
    return std::nullopt;
}

/// Answers a view.snapshot with the picture the viewport took.
void answerSnapshot(MainWindow& window, const SnapshotParams& request, const QImage& image, bool complete,
                    app::Responder respond)
{
    const QJsonObject view = currentViewJson(window).toObject();
    if (image.isNull() || view.isEmpty()) {
        respond.error(jsonrpc::kFailed, QStringLiteral("no frame could be captured"));
        return;
    }
    QSize size;
    const QByteArray png = encodeSnapshot(image, request.maxEdge, size);
    if (png.isEmpty()) {
        respond.error(jsonrpc::kFailed, QStringLiteral("the picture could not be encoded"));
        return;
    }

    const QJsonValue rect = view.value(QStringLiteral("rect"));
    QJsonObject result{
        {QStringLiteral("png"), QJsonValue::Null},
        {QStringLiteral("width"), size.width()},
        {QStringLiteral("height"), size.height()},
        {QStringLiteral("rect"), rect},
        {QStringLiteral("scale"), size.width() / rect[QStringLiteral("width")].toDouble()},
        {QStringLiteral("z"), view.value(QStringLiteral("z"))},
        {QStringLiteral("t"), view.value(QStringLiteral("t"))},
        {QStringLiteral("revision"), view.value(QStringLiteral("revision"))},
        {QStringLiteral("complete"), complete},
    };
    if (request.savePath.isEmpty()) {
        result.insert(QStringLiteral("png"), QString::fromLatin1(png.toBase64()));
    } else {
        const QString path = QDir::cleanPath(request.savePath);
        if (const std::optional<QString> problem = writeFile(path, png)) {
            respond.error(jsonrpc::kFailed, QStringLiteral("Could not write %1: %2").arg(path, *problem));
            return;
        }
        result.insert(QStringLiteral("savedTo"), path);
    }

    if (!complete) {
        // An error, so that a client cannot take stand-ins for tissue; the
        // picture comes along for one that wants it anyway.
        respond.error(jsonrpc::kTimeout,
                      QStringLiteral("The view did not finish rendering within %1 ms").arg(request.waitMs), result);
        return;
    }
    respond.result(result);
}

/// The `layers.list` result, bottom layer first.
QJsonObject layersJson(MainWindow& window)
{
    const app::AnnotationModel& model = window.annotationModel();
    const std::vector<core::AnnotationLayer>& layers = model.layers();
    QJsonArray list;
    for (const core::AnnotationLayer& layer : layers) {
        // By the effective layer: an annotation saved before layers existed
        // names none, and belongs to the bottom one.
        const auto count = std::count_if(model.annotations().begin(), model.annotations().end(),
                                         [&layers, &layer](const core::Annotation& annotation) {
                                             return core::effectiveLayerId(annotation, layers) == layer.id;
                                         });
        list.append(layerJson(layer, static_cast<int>(count), layer.id == model.activeLayerId()));
    }
    return {{QStringLiteral("layers"), list}};
}

/// Field for field what File > Export Annotations as GeoJSON... writes, so that
/// a client and a colleague's file describe the scene in the same way.
core::GeoJsonExportContext geoJsonContextFor(MainWindow& window)
{
    const ViewportWidget& viewport = window.viewport();
    // Another window may have changed it since the scene opened.
    window.refreshCalibrationIfChanged();
    const core::Calibration calibration = window.calibration();
    core::GeoJsonExportContext context;
    context.slidePath = viewport.currentFilePath();
    context.slideId = viewport.currentSlideId();
    context.sceneIndex = viewport.currentSceneIndex();
    context.pixelSizeMicronsX = calibration.micronsPerPixel.x;
    context.pixelSizeMicronsY = calibration.micronsPerPixel.y;
    context.calibrationSource = calibration.source;
    context.layers = window.annotationModel().layers();
    return context;
}

/// The `annotations.list` result.
jsonrpc::Expected<QJsonObject> listAnnotations(MainWindow& window, const QJsonObject& params)
{
    const auto layer = readText(params, QStringLiteral("layer"));
    if (const auto* error = std::get_if<jsonrpc::CommandError>(&layer)) {
        return *error;
    }
    bool selectedOnly = false;
    if (const auto error = readFlag(params, QStringLiteral("selected"), selectedOnly)) {
        return *error;
    }
    bool geojson = false;
    if (const auto error = readFlag(params, QStringLiteral("geojson"), geojson)) {
        return *error;
    }

    const app::AnnotationModel& model = window.annotationModel();
    const std::vector<core::AnnotationLayer>& layers = model.layers();
    std::optional<std::string> layerId;
    if (const std::optional<QString>& wanted = std::get<0>(layer)) {
        layerId = wanted->toStdString();
        if (core::findLayer(layers, *layerId) == nullptr) {
            return itemNotFound(QStringLiteral("layer %1").arg(*wanted));
        }
    }

    // Annotations on hidden layers are listed too, as the counts and the
    // exports have them: a list that shrank when someone closed an eye would
    // be read as fewer findings.
    std::vector<core::Annotation> listed;
    QJsonArray rows;
    for (const core::Annotation& annotation : model.annotations()) {
        const bool selected = annotation.id() == model.selectedId();
        if ((selectedOnly && !selected)
            || (layerId.has_value() && core::effectiveLayerId(annotation, layers) != *layerId)) {
            continue;
        }
        rows.append(annotationJson(annotation, layers, selected));
        listed.push_back(annotation);
    }
    QJsonObject result{{QStringLiteral("annotations"), rows}};
    if (!geojson) {
        return result;
    }

    const core::GeoJsonExportResult exported =
        core::annotationsToGeoJson(listed, geoJsonContextFor(window), std::chrono::system_clock::now());
    if (!exported.error.empty()) {
        return jsonrpc::CommandError{jsonrpc::kFailed, QString::fromStdString(exported.error), {}};
    }
    const QJsonDocument document = QJsonDocument::fromJson(QByteArray::fromStdString(exported.text));
    if (!document.isObject()) {
        return jsonrpc::CommandError{jsonrpc::kFailed, QStringLiteral("The GeoJSON could not be read back"), {}};
    }
    result.insert(QStringLiteral("featureCollection"), document.object());
    return result;
}

/// Why the annotation `id` cannot be selected, if it cannot.
std::optional<jsonrpc::CommandError> selectAnnotation(app::AnnotationModel& model, const QString& id)
{
    const std::string wanted = id.toStdString();
    // The slide and the list offer nothing on a hidden layer, and the model
    // drops a selection whose layer is hidden: Delete would otherwise act on a
    // shape the user cannot see. setSelected() does not check that itself.
    if (const core::Annotation* annotation = model.find(wanted)) {
        const core::AnnotationLayer* layer =
            core::findLayer(model.layers(), core::effectiveLayerId(*annotation, model.layers()));
        if (layer != nullptr && !layer->visible) {
            return jsonrpc::CommandError{
                jsonrpc::kRefused,
                QStringLiteral("The annotation is on the hidden layer %1").arg(QString::fromStdString(layer->name)),
                {{QStringLiteral("detail"), QStringLiteral("layer %1").arg(QString::fromStdString(layer->id))}}};
        }
    }
    model.setSelected(wanted);
    if (model.selectedId() != wanted) {
        return itemNotFound(QStringLiteral("annotation %1").arg(id));
    }
    return std::nullopt;
}

/// Why a command that works on the attached processing results cannot run now,
/// if it cannot. The scene comes first: after a slide close the service may
/// still hold the previous slide's results.
std::optional<jsonrpc::CommandError> resultsRefusal(MainWindow& window)
{
    if (auto refusal = sceneRefusal(window)) {
        return refusal;
    }
    if (!window.resultsService().attached()) {
        return jsonrpc::CommandError{jsonrpc::kRefused,
                                     QStringLiteral("No processing results are attached"),
                                     {{QStringLiteral("detail"), QStringLiteral("notAttached")}}};
    }
    return std::nullopt;
}

QString liveStateName(app::ResultsOverlayService::LiveState state)
{
    using LiveState = app::ResultsOverlayService::LiveState;
    switch (state) {
    case LiveState::Off: return QStringLiteral("off");
    case LiveState::Watching: return QStringLiteral("watching");
    case LiveState::Unavailable: return QStringLiteral("unavailable");
    }
    return QStringLiteral("off");
}

/// The `results.describe` result. Only while results are attached. Everything
/// comes from what the service holds; nothing here reads the store.
QJsonObject resultsJson(MainWindow& window)
{
    const app::ResultsOverlayService& service = window.resultsService();
    QJsonArray layers;
    for (int i = 0; i < static_cast<int>(service.layers().size()); ++i) {
        layers.append(resultsLayerJson(service.layers()[static_cast<std::size_t>(i)], i, service.layerView(i),
                                       service.layerState(i).updating, service.classColours(i),
                                       service.layerColour(i)));
    }
    // Null too while the details are on their way from the query thread, or
    // dropped because the object's layer is being rewritten.
    QJsonValue selection = QJsonValue::Null;
    if (service.selectedId().has_value() && service.selectedDetails().has_value()) {
        selection = resultDetailsJson(*service.selectedId(), *service.selectedDetails());
    }
    return {
        {QStringLiteral("attached"), true},
        {QStringLiteral("workspace"), QString::fromStdString(window.resultsWorkspacePath())},
        {QStringLiteral("live"),
         QJsonObject{{QStringLiteral("state"), liveStateName(service.liveState())},
                     {QStringLiteral("reason"), QString::fromStdString(service.liveUnavailableReason())}}},
        {QStringLiteral("layers"), layers},
        {QStringLiteral("selection"), selection},
    };
}

/// Attaches a workspace, an absolute path, as File > Open Processing Results...
/// does; the error carries the text its box would have shown.
std::optional<jsonrpc::CommandError> openResults(MainWindow& window, const QString& workspace, bool attachAnyway)
{
    const QString dir = QDir::cleanPath(workspace);
    const MainWindow::ResultsAttachResult result = window.attachResultsWorkspace(dir.toStdString(), attachAnyway);
    using Outcome = MainWindow::ResultsAttachOutcome;
    switch (result.outcome) {
    case Outcome::Attached:
        return std::nullopt;
    case Outcome::RefusedScene:
        return jsonrpc::CommandError{
            jsonrpc::kRefused, result.message, {{QStringLiteral("detail"), QStringLiteral("scene")}}};
    case Outcome::SlideMoved:
        return jsonrpc::CommandError{jsonrpc::kRefused,
                                     result.message,
                                     {{QStringLiteral("detail"), QStringLiteral("slideMoved")},
                                      {QStringLiteral("attachAnyway"), true}}};
    case Outcome::NotFound:
        return jsonrpc::CommandError{jsonrpc::kNotFound,
                                     result.message,
                                     {{QStringLiteral("detail"), QStringLiteral("workspace %1").arg(dir)}}};
    case Outcome::Failed:
        break;
    }
    return jsonrpc::CommandError{jsonrpc::kFailed, result.message, {}};
}

/// The index of the results layer that `value`, an index or a name, stands for.
jsonrpc::Expected<int> findResultsLayer(const std::vector<core::ResultLayerInfo>& layers, const QJsonValue& value)
{
    if (value.isString()) {
        const std::string name = value.toString().toStdString();
        const auto found = std::find_if(layers.begin(), layers.end(),
                                        [&name](const core::ResultLayerInfo& layer) { return layer.name == name; });
        if (found == layers.end()) {
            return itemNotFound(QStringLiteral("results layer %1").arg(value.toString()));
        }
        return static_cast<int>(found - layers.begin());
    }
    const std::optional<qint64> index = wholeNumber(value);
    if (!index) {
        return invalidParam(QStringLiteral("layer"), QStringLiteral("layer must be a results layer's index or name."));
    }
    if (*index < 0 || *index >= static_cast<qint64>(layers.size())) {
        return itemNotFound(QStringLiteral("results layer %1").arg(*index));
    }
    return static_cast<int>(*index);
}

/// Whether any layer's legend lists the class. By the folded name, which is
/// what a class colour is stored under.
bool hasResultsClass(const std::vector<core::ResultLayerInfo>& layers, const std::string& className)
{
    const std::string key = core::caseFoldKey(className);
    return std::any_of(layers.begin(), layers.end(), [&key](const core::ResultLayerInfo& layer) {
        return std::any_of(layer.classes.begin(), layer.classes.end(),
                           [&key](const core::ResultClassInfo& info) { return core::caseFoldKey(info.name) == key; });
    });
}

QJsonObject slideResultSchema()
{
    return objectSchema({{QStringLiteral("path"), typeSchema({"string"})},
                         {QStringLiteral("driver"), typeSchema({"string"})},
                         {QStringLiteral("slideId"), typeSchema({"string"})},
                         {QStringLiteral("sceneIndex"), typeSchema({"integer"})},
                         {QStringLiteral("sceneName"), typeSchema({"string"})},
                         {QStringLiteral("width"), typeSchema({"integer"})},
                         {QStringLiteral("height"), typeSchema({"integer"})},
                         {QStringLiteral("brightfield"), typeSchema({"boolean"})},
                         {QStringLiteral("channels"), typeSchema({"array"})},
                         {QStringLiteral("zSlices"), typeSchema({"integer"})},
                         {QStringLiteral("tFrames"), typeSchema({"integer"})},
                         {QStringLiteral("levels"), typeSchema({"array"})},
                         {QStringLiteral("magnification"), typeSchema({"number"})},
                         {QStringLiteral("compression"), typeSchema({"string"})},
                         {QStringLiteral("calibration"), typeSchema({"object"})},
                         {QStringLiteral("scenes"), typeSchema({"array"})},
                         {QStringLiteral("associatedImages"), typeSchema({"array"})},
                         {QStringLiteral("colorManagement"), typeSchema({"boolean"})},
                         {QStringLiteral("stain"), typeSchema({"object", "null"})}});
}

QJsonObject viewResultSchema()
{
    return objectSchema({{QStringLiteral("revision"), typeSchema({"integer"})},
                         {QStringLiteral("rect"), typeSchema({"object"})},
                         {QStringLiteral("center"), typeSchema({"object"})},
                         {QStringLiteral("scale"), typeSchema({"number"})},
                         {QStringLiteral("z"), typeSchema({"integer"})},
                         {QStringLiteral("t"), typeSchema({"integer"})},
                         {QStringLiteral("viewportSize"), typeSchema({"object"})}});
}

QJsonObject layersResultSchema()
{
    return objectSchema({{QStringLiteral("layers"), typeSchema({"array"})}});
}

QJsonObject resultsResultSchema()
{
    return objectSchema({{QStringLiteral("attached"), typeSchema({"boolean"})},
                         {QStringLiteral("workspace"), typeSchema({"string"})},
                         {QStringLiteral("live"), typeSchema({"object"})},
                         {QStringLiteral("layers"), typeSchema({"array"})},
                         {QStringLiteral("selection"), typeSchema({"object", "null"})}});
}

/// `results.set_layer`'s params.
QJsonObject resultsLayerPatchSchema()
{
    QJsonObject layer = atLeast(typeSchema({"integer", "string"}), 0); // bounds a number only
    layer.insert(QStringLiteral("description"),
                 QStringLiteral("The layer's index or name, as listed by results.describe."));
    QJsonObject hiddenClasses =
        paramSchema("array", QStringLiteral("Names of the classes not drawn, in any case, replacing the current ones; "
                                            "an empty name stands for objects without a class. Unchanged when "
                                            "omitted."));
    hiddenClasses.insert(QStringLiteral("items"), typeSchema({"string"}));
    QJsonObject colour = typeSchema({"string", "null"});
    colour.insert(QStringLiteral("description"),
                  QStringLiteral("The layer's own colour as #rrggbb, or null for the default one. Unchanged when "
                                 "omitted."));
    return paramsSchema(
        {{QStringLiteral("layer"), layer},
         {QStringLiteral("visible"),
          paramSchema("boolean", QStringLiteral("Whether the layer is drawn. Unchanged when omitted."))},
         {QStringLiteral("fill"),
          paramSchema("boolean", QStringLiteral("Whether outlines are filled. Unchanged when omitted."))},
         {QStringLiteral("fillOpacity"),
          paramSchema("number", QStringLiteral("Opacity of the fill, clamped to 0 to 1. Unchanged when omitted."))},
         {QStringLiteral("colourByClass"),
          paramSchema("boolean", QStringLiteral("Whether objects take their class's colour rather than the layer's. "
                                                "Unchanged when omitted."))},
         {QStringLiteral("hiddenClasses"), hiddenClasses},
         {QStringLiteral("colour"), colour}},
        {QStringLiteral("layer")});
}

/// `channels.set`'s array of changes, one object per channel.
QJsonObject channelPatchesSchema()
{
    QJsonObject range = objectParamSchema(
        QStringLiteral("Channel values shown as black and as full intensity, or \"auto\" for the detected ones."),
        {{QStringLiteral("min"), paramSchema("number", QStringLiteral("Value shown as black."))},
         {QStringLiteral("max"), paramSchema("number", QStringLiteral("Value shown at full intensity, above min."))}});
    // Not among the required ones, which objectParamSchema() has listed already.
    QJsonObject limits = range.value(QStringLiteral("properties")).toObject();
    limits.insert(QStringLiteral("auto"),
                  paramSchema("boolean", QStringLiteral("Ignored on input; the range given is applied.")));
    range.insert(QStringLiteral("properties"), limits);
    // Either form: the keywords about properties do not constrain a string.
    range.insert(QStringLiteral("type"),
                 QJsonArray{QStringLiteral("object"), QStringLiteral("string")});

    QJsonObject schema = paramSchema("array", QStringLiteral("The changes, one object per channel; what an object "
                                                             "leaves out stays as it is."));
    schema.insert(QStringLiteral("minItems"), 1);
    schema.insert(
        QStringLiteral("items"),
        paramsSchema(
            {{QStringLiteral("index"),
              atLeast(paramSchema("integer", QStringLiteral("The channel's index, as listed by slide.describe.")),
                      0)},
             {QStringLiteral("visible"), paramSchema("boolean", QStringLiteral("Whether the channel is drawn."))},
             {QStringLiteral("color"), paramSchema("string", QStringLiteral("Display colour as #rrggbb."))},
             {QStringLiteral("intensity"),
              between(paramSchema("number", QStringLiteral("Brightness factor, from 0 to 4.")), 0,
                      kMaxChannelIntensity)},
             {QStringLiteral("displayRange"), range},
             {QStringLiteral("name"), ignoredParamSchema(QStringLiteral("Ignored on input."))},
             {QStringLiteral("dataType"), ignoredParamSchema(QStringLiteral("Ignored on input."))}},
            {QStringLiteral("index")}));
    return schema;
}

} // namespace

QJsonObject channelsSetParamsSchema()
{
    return paramsSchema({{QStringLiteral("channels"), channelPatchesSchema()}}, {QStringLiteral("channels")});
}

QJsonObject layersSetParamsSchema()
{
    return paramsSchema(
        {{QStringLiteral("id"), paramSchema("string", QStringLiteral("The layer's id, as listed by layers.list."))},
         {QStringLiteral("visible"),
          paramSchema("boolean", QStringLiteral("Whether the layer's annotations are drawn. Unchanged when "
                                                "omitted."))},
         {QStringLiteral("locked"),
          paramSchema("boolean", QStringLiteral("Whether the layer's annotations are protected from editing. "
                                                "Unchanged when omitted."))},
         {QStringLiteral("opacity"),
          paramSchema("number", QStringLiteral("Opacity of the layer, clamped to 0 to 1. Unchanged when omitted."))},
         {QStringLiteral("name"), ignoredParamSchema(QStringLiteral("Ignored on input; a layer is not renamed."))},
         {QStringLiteral("active"),
          ignoredParamSchema(QStringLiteral("Ignored on input; use layers.set_active to choose the active layer."))},
         {QStringLiteral("annotationCount"), ignoredParamSchema(QStringLiteral("Ignored on input."))}},
        {QStringLiteral("id")});
}

QJsonObject resultsSetLayerParamsSchema()
{
    return resultsLayerPatchSchema();
}

static void registerViewer(app::AutomationServer& server, MainWindow& window)
{
    server.registerCommand(
        {QStringLiteral("viewer.describe"),
         QStringLiteral("Names the application, the protocol version and every command with its schemas."),
         noParamsSchema(),
         objectSchema({{QStringLiteral("application"), typeSchema({"object"})},
                       {QStringLiteral("protocolVersion"), typeSchema({"integer"})},
                       {QStringLiteral("commands"), typeSchema({"array"})}})},
        [&server](const QJsonObject&, app::Responder respond) { respond.result(describeJson(server)); });

    server.registerCommand(
        {QStringLiteral("viewer.state"),
         QStringLiteral("Reports the open slide, the view, the attached results, the selected annotation and "
                        "whether a dialog is open."),
         noParamsSchema(),
         objectSchema({{QStringLiteral("revision"), typeSchema({"integer"})},
                       {QStringLiteral("slide"), typeSchema({"object", "null"})},
                       {QStringLiteral("loading"), typeSchema({"boolean"})},
                       {QStringLiteral("view"), typeSchema({"object", "null"})},
                       {QStringLiteral("results"), typeSchema({"object"})},
                       {QStringLiteral("selection"), typeSchema({"object", "null"})},
                       {QStringLiteral("modalDialog"), typeSchema({"boolean"})}})},
        [&window](const QJsonObject&, app::Responder respond) { respond.result(stateJson(window)); });
}

static void registerSlideCommands(app::AutomationServer& server, MainWindow& window)
{
    // Shared by the handlers, so it lives as long as the server that holds
    // them: past the viewport, whose destruction drops the connections.
    const auto pending = std::make_shared<PendingOpen>(window);

    server.registerCommand(
        {QStringLiteral("slide.open"),
         QStringLiteral("Opens a slide file in the viewer, replacing the open one, and waits until it is shown; "
                        "returns slide.describe."),
         paramsSchema(
             {{QStringLiteral("path"),
               paramSchema("string", QStringLiteral("Absolute path of the slide file, or of a DICOM folder."))},
              {QStringLiteral("scene"),
               atLeast(paramSchema("integer", QStringLiteral("Index of the scene to show, as listed in scenes."), 0),
                       0)},
              {QStringLiteral("driver"),
               paramSchema("string", QStringLiteral("SlideIO driver to open the file with, such as SVS or CZI. "
                                                    "Chosen from the path when omitted."))}},
             {QStringLiteral("path")}),
         slideResultSchema()},
        [&window, pending](const QJsonObject& params, app::Responder respond) {
            const auto path = readText(params, QStringLiteral("path"));
            if (const auto* error = std::get_if<jsonrpc::CommandError>(&path)) {
                respond.error(*error);
                return;
            }
            const std::optional<QString>& file = std::get<0>(path);
            if (!file.has_value()) {
                respond.error(invalidParam(QStringLiteral("path"), QStringLiteral("path is required.")));
                return;
            }
            // Recent Files keeps the path, and a relative one would name another
            // file when the viewer is next started elsewhere.
            if (const auto relative = pathRefusal(QStringLiteral("path"), *file)) {
                respond.error(*relative);
                return;
            }
            const auto scene = readInteger(params, QStringLiteral("scene"), 0);
            if (const auto* error = std::get_if<jsonrpc::CommandError>(&scene)) {
                respond.error(*error);
                return;
            }
            const auto driver = readText(params, QStringLiteral("driver"));
            if (const auto* error = std::get_if<jsonrpc::CommandError>(&driver)) {
                respond.error(*error);
                return;
            }
            if (const auto busy = pending->busyRefusal()) {
                respond.error(*busy);
                return;
            }
            const std::optional<QString>& driverId = std::get<0>(driver);
            pending->openFile(file->toStdString(),
                              (driverId.has_value() ? *driverId : driverIdForPath(*file)).toStdString(),
                              std::get<0>(scene).value_or(0), std::move(respond));
        });

    server.registerCommand(
        {QStringLiteral("slide.close"),
         QStringLiteral("Closes the open slide, saving its annotations; does nothing when no slide is open."),
         noParamsSchema(), objectSchema({})},
        [&window](const QJsonObject&, app::Responder respond) {
            window.closeSlide();
            respond.result(QJsonObject());
        });

    server.registerCommand(
        {QStringLiteral("slide.describe"),
         QStringLiteral("Describes the open slide: size in level-0 pixels, channels, Z slices and time frames, zoom "
                        "levels, magnification, pixel size and scenes."),
         noParamsSchema(), slideResultSchema()},
        [&window](const QJsonObject&, app::Responder respond) {
            if (const auto refusal = sceneRefusal(window)) {
                respond.error(*refusal);
                return;
            }
            respond.result(currentSlideJson(window));
        });

    server.registerCommand(
        {QStringLiteral("slide.set_scene"),
         QStringLiteral("Switches to another scene of the open slide and waits until it is shown; returns "
                        "slide.describe."),
         paramsSchema({{QStringLiteral("index"),
                        atLeast(paramSchema("integer", QStringLiteral("The scene's index, as listed in scenes.")),
                                0)}},
                      {QStringLiteral("index")}),
         slideResultSchema()},
        [&window, pending](const QJsonObject& params, app::Responder respond) {
            const auto parsed =
                readInteger(params, QStringLiteral("index"), std::numeric_limits<qint64>::min());
            const auto* index = std::get_if<std::optional<qint64>>(&parsed);
            if (index == nullptr || !index->has_value()) {
                respond.error(invalidParam(QStringLiteral("index"), QStringLiteral("index must be a whole number.")));
                return;
            }
            // Before the scene check: while an open is under way no slide is
            // open, and "busy" is the answer that tells the client to wait.
            if (const auto busy = pending->busyRefusal()) {
                respond.error(*busy);
                return;
            }
            if (const auto refusal = sceneRefusal(window)) {
                respond.error(*refusal);
                return;
            }
            const qint64 scene = **index;
            const ViewportWidget& viewport = window.viewport();
            if (!hasScene(viewport.slideInfo(), scene)) {
                respond.error(sceneNotFound(scene));
                return;
            }
            if (scene == viewport.currentSceneIndex()) {
                respond.result(currentSlideJson(window));
                return;
            }
            pending->openScene(scene, std::move(respond));
        });
}

static void registerViewCommands(app::AutomationServer& server, MainWindow& window)
{
    server.registerCommand(
        {QStringLiteral("view.get"),
         QStringLiteral("Reports the visible slide rectangle in level-0 pixels, its centre, the scale in screen pixels "
                        "per slide pixel, and the Z slice and time frame."),
         noParamsSchema(), viewResultSchema()},
        [&window](const QJsonObject&, app::Responder respond) {
            if (const auto refusal = sceneRefusal(window)) {
                respond.error(*refusal);
                return;
            }
            respond.result(currentViewJson(window));
        });

    server.registerCommand(
        {QStringLiteral("view.navigate"),
         QStringLiteral("Moves the view to a slide rectangle, or to a centre and scale, and selects the Z slice and "
                        "time frame; give at least one of rect, center, scale, z and t; returns view.get."),
         paramsSchema(
             {{QStringLiteral("rect"),
               rectParamSchema(QStringLiteral("Slide rectangle to fit in the view, in level-0 pixels. Not together "
                                              "with center or scale."))},
              {QStringLiteral("center"),
               objectParamSchema(QStringLiteral("Slide point to centre the view on, in level-0 pixels, kept within one "
                                                "slide size of the slide. The current centre when omitted."),
                                 {{QStringLiteral("x"), paramSchema("number", QStringLiteral("Column."))},
                                  {QStringLiteral("y"), paramSchema("number", QStringLiteral("Row."))}})},
              {QStringLiteral("scale"),
               paramSchema("number", QStringLiteral("Screen pixels per slide pixel, above 0, clamped to the viewer's "
                                                    "zoom limits. The current scale when omitted."))},
              {QStringLiteral("z"),
               atLeast(paramSchema("integer", QStringLiteral("Z slice, from 0. The current one when omitted.")), 0)},
              {QStringLiteral("t"),
               atLeast(paramSchema("integer", QStringLiteral("Time frame, from 0. The current one when omitted.")),
                       0)},
              {QStringLiteral("margin"),
               between(paramSchema("number",
                                   QStringLiteral("Share of the view left free on each side of rect, from 0 to 0.45."),
                                   kDefaultNavigateMargin),
                       0, kMaxNavigateMargin)},
              {QStringLiteral("expectedRevision"), expectedRevisionSchema()}}),
         viewResultSchema()},
        [&window](const QJsonObject& params, app::Responder respond) {
            if (const auto refusal = sceneRefusal(window)) {
                respond.error(*refusal);
                return;
            }
            ViewportWidget& viewport = window.viewport();
            const core::SlideInfo& info = viewport.slideInfo();
            const auto parsed = parseNavigate(params, info.numZSlices, info.numTFrames);
            if (const auto* error = std::get_if<jsonrpc::CommandError>(&parsed)) {
                respond.error(*error);
                return;
            }
            const NavigateParams& request = std::get<NavigateParams>(parsed);
            if (const auto stale = staleRefusal(window, request.expectedRevision)) {
                respond.error(*stale);
                return;
            }

            if (request.z.has_value() || request.t.has_value()) {
                window.setZT(request.z.value_or(viewport.currentZSlice()),
                             request.t.value_or(viewport.currentTFrame()));
            }
            if (request.rect.has_value()) {
                showSlideRect(viewport, *request.rect, request.margin);
            } else if (request.centerX.has_value() || request.scale.has_value()) {
                const core::Viewport& view = viewport.controller()->viewport();
                // Only a centre the client sent is limited: a change of scale
                // alone must not pan a view the user has moved off the slide.
                const double x = request.centerX ? clampedCentre(*request.centerX, info.width) : view.centerX();
                const double y = request.centerY ? clampedCentre(*request.centerY, info.height) : view.centerY();
                viewport.setView(x, y, request.scale.value_or(view.scale()));
            }
            respond.result(currentViewJson(window));
        });

    server.registerCommand(
        {QStringLiteral("view.fit"), QStringLiteral("Fits the whole slide in the view; returns view.get."),
         noParamsSchema(), viewResultSchema()},
        [&window](const QJsonObject&, app::Responder respond) {
            if (const auto refusal = sceneRefusal(window)) {
                respond.error(*refusal);
                return;
            }
            window.viewport().fitToSlide();
            respond.result(currentViewJson(window));
        });

    server.registerCommand(
        {QStringLiteral("view.snapshot"),
         QStringLiteral("Takes a PNG picture of the view as the user sees it, after moving to region when one is "
                        "given, and waits for its tiles; a view still incomplete after waitMs is a Timeout error whose "
                        "data holds the picture so far."),
         paramsSchema(
             {{QStringLiteral("region"),
               rectParamSchema(QStringLiteral("Slide rectangle to move the view to first, in level-0 pixels. The "
                                              "picture shows the whole view around it; rect in the result says what it "
                                              "spans."))},
              {QStringLiteral("maxEdge"),
               atLeast(paramSchema("integer",
                                   QStringLiteral("Longest edge of the picture in pixels, from 1; values above %1 "
                                                  "count as %1. The picture is never enlarged.")
                                       .arg(kMaxSnapshotMaxEdge),
                                   kDefaultSnapshotMaxEdge),
                       1)},
              {QStringLiteral("waitMs"),
               atLeast(paramSchema("integer",
                                   QStringLiteral("Longest time to wait for the view to finish, in milliseconds."),
                                   kDefaultSnapshotWaitMs),
                       0)},
              {QStringLiteral("overlays"),
               paramSchema("boolean", QStringLiteral("Whether annotations and processing results are in the picture."),
                           true)},
              {QStringLiteral("savePath"),
               paramSchema("string", QStringLiteral("Absolute path, ending in .png, of a file to write, replacing an "
                                                    "existing one, instead of returning the picture."))},
              {QStringLiteral("expectedRevision"), expectedRevisionSchema()}}),
         objectSchema({{QStringLiteral("png"), typeSchema({"string", "null"})},
                       {QStringLiteral("width"), typeSchema({"integer"})},
                       {QStringLiteral("height"), typeSchema({"integer"})},
                       {QStringLiteral("rect"), typeSchema({"object"})},
                       {QStringLiteral("scale"), typeSchema({"number"})},
                       {QStringLiteral("z"), typeSchema({"integer"})},
                       {QStringLiteral("t"), typeSchema({"integer"})},
                       {QStringLiteral("revision"), typeSchema({"integer"})},
                       {QStringLiteral("complete"), typeSchema({"boolean"})},
                       {QStringLiteral("savedTo"), typeSchema({"string"})}})},
        [&window](const QJsonObject& params, app::Responder respond) {
            if (const auto refusal = sceneRefusal(window)) {
                respond.error(*refusal);
                return;
            }
            const auto parsed = parseSnapshot(params);
            if (const auto* error = std::get_if<jsonrpc::CommandError>(&parsed)) {
                respond.error(*error);
                return;
            }
            const SnapshotParams request = std::get<SnapshotParams>(parsed);
            if (const auto stale = staleRefusal(window, request.expectedRevision)) {
                respond.error(*stale);
                return;
            }
            ViewportWidget& viewport = window.viewport();
            if (request.region.has_value()) {
                showSlideRect(viewport, *request.region, kDefaultNavigateMargin);
            }
            viewport.requestSnapshot(
                request.waitMs, request.overlays,
                [self = QPointer<MainWindow>(&window), request, respond](const QImage& image, bool complete) {
                    if (!self.isNull()) {
                        answerSnapshot(*self, request, image, complete, respond);
                    }
                });
        });
}

static void registerChannelCommands(app::AutomationServer& server, MainWindow& window)
{
    server.registerCommand(
        {QStringLiteral("channels.set"),
         QStringLiteral("Changes the visibility, colour, intensity or display range of channels as the Channels panel "
                        "does, all of the changes or none; returns every channel as slide.describe lists them."),
         channelsSetParamsSchema(),
         objectSchema({{QStringLiteral("channels"), typeSchema({"array"})}})},
        [&window](const QJsonObject& params, app::Responder respond) {
            if (const auto refusal = sceneRefusal(window)) {
                respond.error(*refusal);
                return;
            }
            const ViewportWidget& viewport = window.viewport();
            const auto patched =
                applyChannelPatches(viewport.slideInfo().channels, params.value(QStringLiteral("channels")));
            if (const auto* error = std::get_if<jsonrpc::CommandError>(&patched)) {
                respond.error(*error);
                return;
            }
            window.applyChannelSettings(std::get<0>(patched));
            // Read back from the viewport, so the answer is what is drawn.
            respond.result(QJsonObject{{QStringLiteral("channels"), channelsJson(viewport.slideInfo().channels)}});
        });
}

static void registerLayerCommands(app::AutomationServer& server, MainWindow& window)
{
    server.registerCommand(
        {QStringLiteral("layers.list"),
         QStringLiteral("Lists the scene's annotation layers from bottom to top, with the number of annotations on "
                        "each and which one is active."),
         noParamsSchema(), layersResultSchema()},
        [&window](const QJsonObject&, app::Responder respond) {
            if (const auto refusal = annotationsRefusal(window)) {
                respond.error(*refusal);
                return;
            }
            respond.result(layersJson(window));
        });

    server.registerCommand(
        {QStringLiteral("layers.set"),
         QStringLiteral("Shows, hides, locks, unlocks or fades one annotation layer; the change is saved with the "
                        "scene's annotations unless they are open read-only; returns layers.list."),
         layersSetParamsSchema(),
         layersResultSchema()},
        [&window](const QJsonObject& params, app::Responder respond) {
            if (const auto refusal = annotationsRefusal(window)) {
                respond.error(*refusal);
                return;
            }
            app::AnnotationModel& model = window.annotationModel();
            const auto patched = applyLayerPatch(model.layers(), params);
            if (const auto* error = std::get_if<jsonrpc::CommandError>(&patched)) {
                respond.error(*error);
                return;
            }
            const std::vector<core::AnnotationLayer>& layers = std::get<0>(patched);
            // setLayers() marks the scene dirty even when nothing differs, and
            // autosave would then rewrite the file.
            if (layers != model.layers() && !model.setLayers(layers)) {
                std::string problem;
                (void)core::isValidLayerList(layers, problem);
                respond.error(jsonrpc::kRefused, QString::fromStdString(problem));
                return;
            }
            respond.result(layersJson(window));
        });

    server.registerCommand(
        {QStringLiteral("layers.set_active"),
         QStringLiteral("Makes a layer the active one, where the user's next annotation goes; returns layers.list."),
         paramsSchema({{QStringLiteral("id"),
                        paramSchema("string", QStringLiteral("The layer's id, as listed by layers.list."))}},
                      {QStringLiteral("id")}),
         layersResultSchema()},
        [&window](const QJsonObject& params, app::Responder respond) {
            if (const auto refusal = annotationsRefusal(window)) {
                respond.error(*refusal);
                return;
            }
            const auto id = requireText(params, QStringLiteral("id"));
            if (const auto* error = std::get_if<jsonrpc::CommandError>(&id)) {
                respond.error(*error);
                return;
            }
            const QString& layerId = std::get<QString>(id);
            app::AnnotationModel& model = window.annotationModel();
            // setActiveLayer() ignores an unknown id without a word.
            if (core::findLayer(model.layers(), layerId.toStdString()) == nullptr) {
                respond.error(itemNotFound(QStringLiteral("layer %1").arg(layerId)));
                return;
            }
            model.setActiveLayer(layerId.toStdString());
            respond.result(layersJson(window));
        });
}

static void registerAnnotationCommands(app::AutomationServer& server, MainWindow& window)
{
    server.registerCommand(
        {QStringLiteral("annotations.list"),
         QStringLiteral("Lists the scene's annotations with type, label, classification, layer and bounds in level-0 "
                        "pixels, those on hidden layers included, and their full geometry as GeoJSON on request."),
         paramsSchema(
             {{QStringLiteral("layer"),
               paramSchema("string", QStringLiteral("Only annotations on the layer with this id. Every layer when "
                                                    "omitted."))},
              {QStringLiteral("selected"),
               paramSchema("boolean", QStringLiteral("Whether to list only the selected annotation."), false)},
              {QStringLiteral("geojson"),
               paramSchema("boolean", QStringLiteral("Whether to add featureCollection, the listed annotations as the "
                                                     "viewer's GeoJSON export writes them."),
                           false)}}),
         objectSchema({{QStringLiteral("annotations"), typeSchema({"array"})},
                       {QStringLiteral("featureCollection"), typeSchema({"object"})}})},
        [&window](const QJsonObject& params, app::Responder respond) {
            if (const auto refusal = annotationsRefusal(window)) {
                respond.error(*refusal);
                return;
            }
            const auto listed = listAnnotations(window, params);
            if (const auto* error = std::get_if<jsonrpc::CommandError>(&listed)) {
                respond.error(*error);
                return;
            }
            respond.result(std::get<QJsonObject>(listed));
        });

    QJsonObject selectId = typeSchema({"string", "null"});
    selectId.insert(QStringLiteral("description"),
                    QStringLiteral("The annotation's id, as listed by annotations.list, or null to select nothing."));
    server.registerCommand(
        {QStringLiteral("annotations.select"),
         QStringLiteral("Selects an annotation, or clears the selection, without moving the view; an annotation on a "
                        "hidden layer is refused; returns the selection as viewer.state has it."),
         paramsSchema({{QStringLiteral("id"), selectId}}, {QStringLiteral("id")}),
         objectSchema({{QStringLiteral("selection"), typeSchema({"object", "null"})}})},
        [&window](const QJsonObject& params, app::Responder respond) {
            if (const auto refusal = annotationsRefusal(window)) {
                respond.error(*refusal);
                return;
            }
            app::AnnotationModel& model = window.annotationModel();
            if (params.value(QStringLiteral("id")).isNull()) {
                model.clearSelection();
                respond.result(QJsonObject{{QStringLiteral("selection"), selectionJson(model)}});
                return;
            }
            const auto id = requireText(params, QStringLiteral("id"));
            if (const auto* error = std::get_if<jsonrpc::CommandError>(&id)) {
                respond.error(*error);
                return;
            }
            const QString& annotationId = std::get<QString>(id);
            if (const auto refused = selectAnnotation(model, annotationId)) {
                respond.error(*refused);
                return;
            }
            respond.result(QJsonObject{{QStringLiteral("selection"), selectionJson(model)}});
        });

    server.registerCommand(
        {QStringLiteral("annotations.show"),
         QStringLiteral("Moves the view to an annotation and the tissue around it, without selecting it; returns "
                        "view.get."),
         paramsSchema({{QStringLiteral("id"),
                        paramSchema("string", QStringLiteral("The annotation's id, as listed by annotations.list."))}},
                      {QStringLiteral("id")}),
         viewResultSchema()},
        [&window](const QJsonObject& params, app::Responder respond) {
            if (const auto refusal = annotationsRefusal(window)) {
                respond.error(*refusal);
                return;
            }
            const auto id = requireText(params, QStringLiteral("id"));
            if (const auto* error = std::get_if<jsonrpc::CommandError>(&id)) {
                respond.error(*error);
                return;
            }
            const QString& annotationId = std::get<QString>(id);
            if (window.annotationModel().find(annotationId.toStdString()) == nullptr) {
                respond.error(itemNotFound(QStringLiteral("annotation %1").arg(annotationId)));
                return;
            }
            window.viewport().showAnnotation(annotationId.toStdString());
            respond.result(currentViewJson(window));
        });
}

static void registerResultsCommands(app::AutomationServer& server, MainWindow& window)
{
    server.registerCommand(
        {QStringLiteral("results.open"),
         QStringLiteral("Attaches a slideio-processor workspace folder to the open slide, draws its results over the "
                        "image and remembers it for the slide; refused when the workspace was made from another scene, "
                        "or from a slide at another path unless attachAnyway is true; returns results.describe."),
         paramsSchema(
             {{QStringLiteral("workspace"),
               paramSchema("string", QStringLiteral("Absolute path of the workspace folder, the one that holds "
                                                    "workspace.store."))},
              {QStringLiteral("attachAnyway"),
               paramSchema("boolean", QStringLiteral("Whether to attach although the workspace names a slide at "
                                                     "another path. Only when it is known to be the same slide."),
                           false)}},
             {QStringLiteral("workspace")}),
         resultsResultSchema()},
        [&window](const QJsonObject& params, app::Responder respond) {
            if (const auto refusal = sceneRefusal(window)) {
                respond.error(*refusal);
                return;
            }
            const auto workspace = requireText(params, QStringLiteral("workspace"));
            if (const auto* error = std::get_if<jsonrpc::CommandError>(&workspace)) {
                respond.error(*error);
                return;
            }
            // The path is remembered with the slide, and a relative one would
            // name another folder when the viewer is next started elsewhere.
            if (const auto relative = pathRefusal(QStringLiteral("workspace"), std::get<QString>(workspace))) {
                respond.error(*relative);
                return;
            }
            bool attachAnyway = false;
            if (const auto error = readFlag(params, QStringLiteral("attachAnyway"), attachAnyway)) {
                respond.error(*error);
                return;
            }
            if (const auto failure = openResults(window, std::get<QString>(workspace), attachAnyway)) {
                respond.error(*failure);
                return;
            }
            respond.result(resultsJson(window));
        });

    server.registerCommand(
        {QStringLiteral("results.close"),
         QStringLiteral("Detaches the processing results and forgets them for this slide, so that they do not come "
                        "back when it is next opened; the workspace itself is not touched."),
         noParamsSchema(), objectSchema({})},
        [&window](const QJsonObject&, app::Responder respond) {
            if (const auto refusal = sceneRefusal(window)) {
                respond.error(*refusal);
                return;
            }
            window.closeResults();
            respond.result(QJsonObject());
        });

    server.registerCommand(
        {QStringLiteral("results.reload"),
         QStringLiteral("Reads the attached workspace again, keeping the layer settings; results that cannot be read "
                        "are detached; returns results.describe."),
         noParamsSchema(), resultsResultSchema()},
        [&window](const QJsonObject&, app::Responder respond) {
            if (const auto refusal = resultsRefusal(window)) {
                respond.error(*refusal);
                return;
            }
            if (const std::optional<QString> problem = window.reloadResults()) {
                respond.error(jsonrpc::kFailed, *problem);
                return;
            }
            respond.result(resultsJson(window));
        });

    server.registerCommand(
        {QStringLiteral("results.describe"),
         QStringLiteral("Describes the attached processing results: the workspace, whether it is watched for changes, "
                        "every layer with its object count, classes and display settings, and the selected object. "
                        "Counts are for the whole layer and for finished stages. Refused when nothing is attached; "
                        "results.attached in viewer.state says whether anything is."),
         noParamsSchema(), resultsResultSchema()},
        [&window](const QJsonObject&, app::Responder respond) {
            if (const auto refusal = resultsRefusal(window)) {
                respond.error(*refusal);
                return;
            }
            respond.result(resultsJson(window));
        });

    server.registerCommand(
        {QStringLiteral("results.set_layer"),
         QStringLiteral("Changes how one results layer is drawn, as the Results tab does; the settings are remembered "
                        "for the slide; returns results.describe."),
         resultsSetLayerParamsSchema(), resultsResultSchema()},
        [&window](const QJsonObject& params, app::Responder respond) {
            if (const auto refusal = resultsRefusal(window)) {
                respond.error(*refusal);
                return;
            }
            const app::ResultsOverlayService& service = window.resultsService();
            const auto layer = findResultsLayer(service.layers(), params.value(QStringLiteral("layer")));
            if (const auto* error = std::get_if<jsonrpc::CommandError>(&layer)) {
                respond.error(*error);
                return;
            }
            const int index = std::get<int>(layer);
            const auto patched = applyResultsLayerPatch(
                service.layerView(index), service.layers()[static_cast<std::size_t>(index)].classes, params);
            if (const auto* error = std::get_if<jsonrpc::CommandError>(&patched)) {
                respond.error(*error);
                return;
            }
            window.setResultsLayerView(index, std::get<core::ResultsLayerView>(patched));
            respond.result(resultsJson(window));
        });

    server.registerCommand(
        {QStringLiteral("results.set_class_color"),
         QStringLiteral("Changes the colour a results class is drawn in, on every slide that has the class, and "
                        "remembers it; returns results.describe."),
         paramsSchema(
             {{QStringLiteral("class"),
               paramSchema("string", QStringLiteral("The class's name, as listed by results.describe, in any case."))},
              {QStringLiteral("color"), paramSchema("string", QStringLiteral("The new colour as #rrggbb."))}},
             {QStringLiteral("class"), QStringLiteral("color")}),
         resultsResultSchema()},
        [&window](const QJsonObject& params, app::Responder respond) {
            if (const auto refusal = resultsRefusal(window)) {
                respond.error(*refusal);
                return;
            }
            const auto name = requireText(params, QStringLiteral("class"));
            if (const auto* error = std::get_if<jsonrpc::CommandError>(&name)) {
                respond.error(*error);
                return;
            }
            core::Color color;
            if (!parseHexColor(params.value(QStringLiteral("color")).toString(), color)) {
                respond.error(invalidParam(QStringLiteral("color"), QStringLiteral("color must be \"#rrggbb\".")));
                return;
            }
            const QString& className = std::get<QString>(name);
            // The colour is a preference shared by every slide, so a mistyped
            // name would be stored for good without anything showing it.
            if (!hasResultsClass(window.resultsService().layers(), className.toStdString())) {
                respond.error(itemNotFound(QStringLiteral("results class %1").arg(className)));
                return;
            }
            window.setResultsClassColour(className.toStdString(), color);
            respond.result(resultsJson(window));
        });
}

void registerViewerCommands(app::AutomationServer& server, MainWindow& window)
{
    registerViewer(server, window);
    registerSlideCommands(server, window);
    registerViewCommands(server, window);
    registerChannelCommands(server, window);
    registerLayerCommands(server, window);
    registerAnnotationCommands(server, window);
    registerResultsCommands(server, window);
}

} // namespace slideio::viewer::ui
