#include "slideio/viewer/ui/AutomationCommands.h"

#include "slideio/viewer/app/AnnotationModel.h"
#include "slideio/viewer/app/AutomationServer.h"
#include "slideio/viewer/app/ResultsOverlayService.h"
#include "slideio/viewer/ui/AutomationJson.h"
#include "slideio/viewer/ui/BuildInfo.h"
#include "slideio/viewer/ui/MainWindow.h"
#include "slideio/viewer/ui/ViewportController.h"
#include "slideio/viewer/ui/ViewportWidget.h"

#include <QApplication>
#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>

#include <initializer_list>
#include <string>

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

QJsonObject stateJson(MainWindow& window)
{
    // The service outlives a slide close, so that a reopen can keep it; until
    // then nothing is shown and the Results tab reads detached.
    const bool attached = window.viewport().isSlideOpen() && window.resultsService().attached();
    const std::string& selected = window.annotationModel().selectedId();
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
        {QStringLiteral("selection"),
         selected.empty()
             ? QJsonValue(QJsonValue::Null)
             : QJsonValue(QJsonObject{{QStringLiteral("annotationId"), QString::fromStdString(selected)}})},
        {QStringLiteral("modalDialog"), QApplication::activeModalWidget() != nullptr},
    };
}

} // namespace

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

void registerViewerCommands(app::AutomationServer& server, MainWindow& window)
{
    registerViewer(server, window);
}

} // namespace slideio::viewer::ui
