#include <catch2/catch_test_macros.hpp>

#include "slideio/viewer/ui/AutomationSettings.h"

#include <QSettings>
#include <QString>
#include <QTemporaryDir>

using namespace slideio::viewer::ui;

TEST_CASE("automation is enabled when the key is absent", "[ui][AutomationSettings]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    QSettings settings(dir.filePath("settings.ini"), QSettings::IniFormat);

    REQUIRE(loadAutomationSettings(settings).enabled);
    REQUIRE(AutomationSettings{}.enabled);
}

TEST_CASE("save then load round-trips a disabled automation", "[ui][AutomationSettings]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString ini = dir.filePath("settings.ini");

    {
        QSettings settings(ini, QSettings::IniFormat);
        AutomationSettings value;
        value.enabled = false;
        saveAutomationSettings(settings, value);
    }

    QSettings settings(ini, QSettings::IniFormat);
    REQUIRE_FALSE(loadAutomationSettings(settings).enabled);
}

TEST_CASE("the enabled flag is stored under automation/enabled", "[ui][AutomationSettings]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString ini = dir.filePath("settings.ini");

    {
        QSettings settings(ini, QSettings::IniFormat);
        AutomationSettings value;
        value.enabled = false;
        saveAutomationSettings(settings, value);
    }

    QSettings settings(ini, QSettings::IniFormat);
    REQUIRE(settings.contains(QStringLiteral("automation/enabled")));
    REQUIRE_FALSE(settings.value(QStringLiteral("automation/enabled")).toBool());
}
