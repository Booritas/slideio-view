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
/// categories, the brush and wand settings and the built level cache.
class PreferencesDialog : public QDialog
{
    Q_OBJECT

public:
    PreferencesDialog(const QString& workspaceDirectory, const QString& userName,
                      const QStringList& categories, const BuiltLevelCacheSettings& cacheSettings,
                      int brushDiameterPx, int wandTolerance, QWidget* parent = nullptr);

    [[nodiscard]] QString workspaceDirectory() const;
    [[nodiscard]] QString userName() const;
    [[nodiscard]] QStringList categories() const;
    [[nodiscard]] int brushDiameterPx() const;
    [[nodiscard]] int wandTolerance() const;
    /// The edited cache settings, the retention clamped to [1, 365] days and the
    /// folder trimmed (empty means the default).
    [[nodiscard]] BuiltLevelCacheSettings builtLevelCacheSettings() const;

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
};

} // namespace slideio::viewer::ui
