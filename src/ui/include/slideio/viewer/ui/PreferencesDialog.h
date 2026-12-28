#pragma once

#include "slideio/viewer/ui/BuiltLevelCacheSettings.h"

#include <QDialog>
#include <QString>
#include <QStringList>

class QCheckBox;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QSpinBox;

namespace slideio::viewer::ui
{

/// The application's preferences: the annotation workspace, the user name, the
/// categories, the brush and wand settings, the built level cache and the
/// automation endpoint.
class PreferencesDialog : public QDialog
{
    Q_OBJECT

public:
    PreferencesDialog(const QString& workspaceDirectory, const QString& userName,
                      const QStringList& categories, const BuiltLevelCacheSettings& cacheSettings,
                      int brushDiameterPx, int wandTolerance, bool automationEnabled, QWidget* parent = nullptr);

    [[nodiscard]] QString workspaceDirectory() const;
    [[nodiscard]] QString userName() const;
    [[nodiscard]] QStringList categories() const;
    [[nodiscard]] int brushDiameterPx() const;
    [[nodiscard]] int wandTolerance() const;
    /// The edited cache settings, the retention clamped to [1, 365] days and the
    /// folder trimmed (empty means the default).
    [[nodiscard]] BuiltLevelCacheSettings builtLevelCacheSettings() const;
    [[nodiscard]] bool automationEnabled() const;

signals:
    /// The Disconnect clients button. It acts at once, whatever closes the dialog.
    void disconnectAutomationClientsRequested();

private:
    void browseForWorkspace();
    void browseForCacheFolder();

    QLineEdit* m_workspaceEdit = nullptr;
    QLineEdit* m_userNameEdit = nullptr;
    QPlainTextEdit* m_categoriesEdit = nullptr;
    QSpinBox* m_brushDiameterSpin = nullptr;
    QSpinBox* m_wandToleranceSpin = nullptr;
    QCheckBox* m_cacheEnabledBox = nullptr;
    QLineEdit* m_cacheFolderEdit = nullptr;
    QPushButton* m_cacheBrowseButton = nullptr;
    QSpinBox* m_cacheDaysSpin = nullptr;
    QCheckBox* m_automationEnabledBox = nullptr;
};

} // namespace slideio::viewer::ui
