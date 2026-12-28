#pragma once

class QSettings;

namespace slideio::viewer::ui
{

/// The local automation endpoint preference, stored under `automation/` in QSettings.
/// On by default.
struct AutomationSettings
{
    bool enabled = true;
};

/// Reads the settings; an absent key loads as enabled.
[[nodiscard]] AutomationSettings loadAutomationSettings(QSettings& settings);

void saveAutomationSettings(QSettings& settings, const AutomationSettings& value);

} // namespace slideio::viewer::ui
