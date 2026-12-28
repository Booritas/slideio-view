#include "slideio/viewer/ui/AnnotationSettings.h"

#include "slideio/viewer/ui/AnnotationRegionInteraction.h"
#include "slideio/viewer/ui/AppPaths.h"

#include <QSettings>

#include <algorithm>

namespace slideio::viewer::ui
{

namespace
{

constexpr const char* kWorkspaceKey = "annotations/workspaceDirectory";
constexpr const char* kUserNameKey = "annotations/userName";
constexpr const char* kBrushDiameterKey = "annotations/brushDiameterPx";
constexpr const char* kWandToleranceKey = "annotations/wandTolerance";

/// A missing or non-numeric value is the default, not the 0 toInt() would
/// give, which would clamp to the minimum.
int storedInt(const QSettings& settings, const char* key, int fallback, int minimum, int maximum)
{
    bool ok = false;
    const int value = settings.value(key).toInt(&ok);
    return ok ? std::clamp(value, minimum, maximum) : fallback;
}

} // namespace

AnnotationSettings::AnnotationSettings()
    : m_settings(std::make_unique<QSettings>())
    , m_workspace(m_settings->value(kWorkspaceKey).toString().trimmed())
{
}

AnnotationSettings::AnnotationSettings(const QString& iniFilePath)
    : m_settings(std::make_unique<QSettings>(iniFilePath, QSettings::IniFormat))
    , m_workspace(m_settings->value(kWorkspaceKey).toString().trimmed())
{
}

AnnotationSettings::~AnnotationSettings() = default;

QString AnnotationSettings::resolveWorkspaceDirectory(const QString& stored)
{
    const QString trimmed = stored.trimmed();
    return trimmed.isEmpty() ? defaultAnnotationWorkspaceDirectory() : trimmed;
}

QString AnnotationSettings::workspaceDirectory() const
{
    return resolveWorkspaceDirectory(m_workspace);
}

QString AnnotationSettings::configuredWorkspaceDirectory() const
{
    return m_workspace;
}

void AnnotationSettings::setWorkspaceDirectory(const QString& path)
{
    const QString trimmed = path.trimmed();
    m_workspace = trimmed;
    if (trimmed.isEmpty()) {
        m_settings->remove(kWorkspaceKey);
    } else {
        m_settings->setValue(kWorkspaceKey, trimmed);
    }
    m_settings->sync();
}

QString AnnotationSettings::userName() const
{
    return m_settings->value(kUserNameKey).toString().trimmed();
}

void AnnotationSettings::setUserName(const QString& name)
{
    const QString trimmed = name.trimmed();
    if (trimmed.isEmpty()) {
        m_settings->remove(kUserNameKey);
    } else {
        m_settings->setValue(kUserNameKey, trimmed);
    }
    m_settings->sync();
}

bool AnnotationSettings::hasUserName() const
{
    return !userName().isEmpty();
}

int AnnotationSettings::brushDiameterPx() const
{
    return storedInt(*m_settings, kBrushDiameterKey, kDefaultBrushDiameterPx, kBrushDiameterMinPx,
                     kBrushDiameterMaxPx);
}

void AnnotationSettings::setBrushDiameterPx(int diameterPx)
{
    m_settings->setValue(kBrushDiameterKey, std::clamp(diameterPx, kBrushDiameterMinPx, kBrushDiameterMaxPx));
    m_settings->sync();
}

int AnnotationSettings::wandTolerance() const
{
    return storedInt(*m_settings, kWandToleranceKey, kDefaultWandTolerance, kWandToleranceMin, kWandToleranceMax);
}

void AnnotationSettings::setWandTolerance(int tolerance)
{
    m_settings->setValue(kWandToleranceKey, std::clamp(tolerance, kWandToleranceMin, kWandToleranceMax));
    m_settings->sync();
}

} // namespace slideio::viewer::ui
