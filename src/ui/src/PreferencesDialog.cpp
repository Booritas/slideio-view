#include "slideio/viewer/ui/PreferencesDialog.h"

#include "slideio/viewer/ui/AnnotationRegionInteraction.h"

#include <QCheckBox>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QVBoxLayout>

namespace slideio::viewer::ui
{

PreferencesDialog::PreferencesDialog(const QString& workspaceDirectory, const QString& userName,
                                     const QStringList& categories,
                                     const BuiltLevelCacheSettings& cacheSettings, int brushDiameterPx,
                                     int wandTolerance, bool automationEnabled, QWidget* parent)
    : QDialog(parent)
{
    setWindowTitle(tr("Preferences"));

    m_workspaceEdit = new QLineEdit(workspaceDirectory, this);
    m_userNameEdit = new QLineEdit(userName, this);
    m_userNameEdit->setPlaceholderText(tr("Required before creating annotations"));

    m_categoriesEdit = new QPlainTextEdit(categories.join('\n'), this);
    m_categoriesEdit->setToolTip(tr("One per line. Used for counting and for the Classification field."));
    m_categoriesEdit->setPlaceholderText(tr("One per line"));

    m_brushDiameterSpin = new QSpinBox(this);
    m_brushDiameterSpin->setRange(kBrushDiameterMinPx, kBrushDiameterMaxPx);
    m_brushDiameterSpin->setSuffix(tr(" px"));
    m_brushDiameterSpin->setValue(brushDiameterPx);
    m_wandToleranceSpin = new QSpinBox(this);
    m_wandToleranceSpin->setRange(kWandToleranceMin, kWandToleranceMax);
    m_wandToleranceSpin->setValue(wandTolerance);

    auto* browse = new QPushButton(tr("Browse..."), this);
    connect(browse, &QPushButton::clicked, this, &PreferencesDialog::browseForWorkspace);

    auto* workspaceRow = new QHBoxLayout;
    workspaceRow->addWidget(m_workspaceEdit, 1);
    workspaceRow->addWidget(browse);

    auto* form = new QFormLayout;
    form->addRow(tr("Annotation workspace:"), workspaceRow);
    form->addRow(tr("Your name:"), m_userNameEdit);
    form->addRow(tr("Annotation categories:"), m_categoriesEdit);
    form->addRow(tr("Brush diameter:"), m_brushDiameterSpin);
    form->addRow(tr("Wand tolerance:"), m_wandToleranceSpin);

    // Said plainly, because the alternative -- moving a user's files as a side
    // effect of changing a setting -- is worse than leaving them where they are.
    auto* note = new QLabel(
        tr("Annotations already saved stay where they are. Changing this folder "
           "affects only annotations saved from now on."),
        this);
    note->setWordWrap(true);

    // Built level cache. Off by default; a change applies to the next slide opened.
    auto* cacheGroup = new QGroupBox(tr("Built level cache"), this);
    cacheGroup->setToolTip(
        tr("Speeds up reopening large slides that have no stored overview. Entries hold image pixels and "
           "the slide's file path; keep the folder on local, access-controlled storage. Turning the cache off "
           "does not delete entries; they are deleted when their retention runs out."));
    m_cacheEnabledBox = new QCheckBox(tr("Cache built levels on disk"), cacheGroup);
    m_cacheEnabledBox->setChecked(cacheSettings.enabled);
    m_cacheFolderEdit = new QLineEdit(cacheSettings.folder, cacheGroup);
    m_cacheFolderEdit->setPlaceholderText(defaultBuiltLevelCacheFolder());
    m_cacheBrowseButton = new QPushButton(tr("Browse..."), cacheGroup);
    connect(m_cacheBrowseButton, &QPushButton::clicked, this, &PreferencesDialog::browseForCacheFolder);
    m_cacheDaysSpin = new QSpinBox(cacheGroup);
    m_cacheDaysSpin->setRange(clampCacheRetentionDays(0), clampCacheRetentionDays(1000000));
    m_cacheDaysSpin->setSuffix(tr(" days"));
    m_cacheDaysSpin->setValue(clampCacheRetentionDays(cacheSettings.retentionDays));
    // The folder and the retention stay editable with the cache off: the sweep
    // still visits that folder and deletes by that retention, and shortening it
    // is how entries left behind are purged sooner.
    m_cacheDaysSpin->setToolTip(
        tr("Entries unused for this long are deleted, whether or not the cache is on."));

    auto* cacheFolderRow = new QHBoxLayout;
    cacheFolderRow->addWidget(m_cacheFolderEdit, 1);
    cacheFolderRow->addWidget(m_cacheBrowseButton);

    auto* cacheForm = new QFormLayout(cacheGroup);
    cacheForm->addRow(m_cacheEnabledBox);
    cacheForm->addRow(tr("Folder:"), cacheFolderRow);
    cacheForm->addRow(tr("Keep for:"), m_cacheDaysSpin);

    auto* automationGroup = new QGroupBox(tr("Automation"), this);
    m_automationEnabledBox = new QCheckBox(tr("Allow local automation clients"), automationGroup);
    m_automationEnabledBox->setChecked(automationEnabled);
    m_automationEnabledBox->setToolTip(
        tr("Lets programs you run on this computer read and control this viewer. Turning it off disconnects "
           "them."));
    auto* disconnectClients = new QPushButton(tr("Disconnect clients"), automationGroup);
    disconnectClients->setToolTip(tr("Closes every connection now. A client may connect again."));
    connect(disconnectClients, &QPushButton::clicked, this,
            &PreferencesDialog::disconnectAutomationClientsRequested);

    auto* automationRow = new QHBoxLayout(automationGroup);
    automationRow->addWidget(m_automationEnabledBox, 1);
    automationRow->addWidget(disconnectClients);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);

    auto* layout = new QVBoxLayout(this);
    layout->addLayout(form);
    layout->addWidget(note);
    layout->addWidget(cacheGroup);
    layout->addWidget(automationGroup);
    layout->addWidget(buttons);
}

QString PreferencesDialog::workspaceDirectory() const
{
    return m_workspaceEdit->text().trimmed();
}

QString PreferencesDialog::userName() const
{
    return m_userNameEdit->text().trimmed();
}

QStringList PreferencesDialog::categories() const
{
    return m_categoriesEdit->toPlainText().split('\n', Qt::SkipEmptyParts);
}

int PreferencesDialog::brushDiameterPx() const
{
    return m_brushDiameterSpin->value();
}

int PreferencesDialog::wandTolerance() const
{
    return m_wandToleranceSpin->value();
}

BuiltLevelCacheSettings PreferencesDialog::builtLevelCacheSettings() const
{
    BuiltLevelCacheSettings value;
    value.enabled = m_cacheEnabledBox->isChecked();
    value.folder = m_cacheFolderEdit->text().trimmed();
    value.retentionDays = clampCacheRetentionDays(m_cacheDaysSpin->value());
    return value;
}

bool PreferencesDialog::automationEnabled() const
{
    return m_automationEnabledBox->isChecked();
}

void PreferencesDialog::browseForCacheFolder()
{
    const QString start = resolveBuiltLevelCacheFolder(m_cacheFolderEdit->text());
    const QString chosen =
        QFileDialog::getExistingDirectory(this, tr("Choose the built level cache folder"), start);
    if (!chosen.isEmpty()) {
        m_cacheFolderEdit->setText(chosen);
    }
}

void PreferencesDialog::browseForWorkspace()
{
    const QString chosen = QFileDialog::getExistingDirectory(
        this, tr("Choose the annotation workspace folder"), m_workspaceEdit->text());
    if (!chosen.isEmpty()) {
        m_workspaceEdit->setText(chosen);
    }
}

} // namespace slideio::viewer::ui
