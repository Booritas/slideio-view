#pragma once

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

} // namespace slideio::viewer::ui
