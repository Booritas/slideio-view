#include "slideio/viewer/ui/AutomationSettings.h"

#include <QSettings>
#include <QString>

namespace slideio::viewer::ui
{

namespace
{
const QString kEnabledKey = QStringLiteral("automation/enabled");
} // namespace

AutomationSettings loadAutomationSettings(QSettings& settings)
{
    AutomationSettings value;
    value.enabled = settings.value(kEnabledKey, true).toBool();
    return value;
}

void saveAutomationSettings(QSettings& settings, const AutomationSettings& value)
{
    settings.setValue(kEnabledKey, value.enabled);
}

} // namespace slideio::viewer::ui
