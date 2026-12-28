#pragma once

#include <QJsonObject>

namespace slideio::viewer::app
{
class AutomationServer;
} // namespace slideio::viewer::app

namespace slideio::viewer::ui
{

class MainWindow;

/// Registers every automation command. The handlers keep references to both
/// arguments: `server` must be closed before `window` starts to be destroyed.
void registerViewerCommands(app::AutomationServer& server, MainWindow& window);

/// The parameter schemas of the commands that take back what another command
/// reports. They name the read-only keys of those reports too, because the
/// server refuses what a schema does not name.
[[nodiscard]] QJsonObject channelsSetParamsSchema();
[[nodiscard]] QJsonObject layersSetParamsSchema();
[[nodiscard]] QJsonObject resultsSetLayerParamsSchema();

} // namespace slideio::viewer::ui
