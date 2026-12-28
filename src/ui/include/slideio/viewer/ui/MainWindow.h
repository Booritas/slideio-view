#pragma once

#include "slideio/viewer/core/Calibration.h"
#include "slideio/viewer/core/ResultsAttachment.h"
#include "slideio/viewer/core/Types.h"

#include <QMainWindow>
#include <QString>

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace slideio::viewer::app
{
class AnnotationModel;
class ResultsOverlayService;
} // namespace slideio::viewer::app

namespace slideio::viewer::ui
{

class ViewportWidget;

class MainWindow : public QMainWindow
{
    Q_OBJECT

public:
    explicit MainWindow(QWidget* parent = nullptr);
    ~MainWindow() override;

    MainWindow(const MainWindow&) = delete;
    MainWindow& operator=(const MainWindow&) = delete;

    void openSlide(const std::string& path, const std::string& driverId = "");

    // ---- Scripting surface ----
    //
    // What the automation commands call. Each method is a user gesture, and the
    // menus and panels run these same bodies, so a command cannot do what a
    // click would not. None shows a dialog. UI thread only.

    /// File > Close.
    void closeSlide();
    /// A click on a thumbnail in the Scenes panel. False, and nothing happens,
    /// when no file is open, the index names no scene, or that scene is shown.
    /// True means the open has started: it is asynchronous.
    bool setScene(int index);
    /// Dragging the Z and T sliders. False when no slide is open or either
    /// index is out of range; neither is applied then.
    bool setZT(int z, int t);
    /// Editing the rows of the Channels panel.
    void applyChannelSettings(const std::vector<core::ChannelInfo>& channels);

    enum class ResultsAttachOutcome { Attached, RefusedScene, SlideMoved, NotFound, Failed };
    struct ResultsAttachResult
    {
        ResultsAttachOutcome outcome = ResultsAttachOutcome::Failed;
        QString message;   ///< What the menu path's box says; empty when attached.
    };
    /// File > Open Processing Results... once the folder is chosen.
    /// `attachAnyway` is the answer to the box a SlideMoved outcome asks for.
    ResultsAttachResult attachResultsWorkspace(const std::string& dir, bool attachAnyway);
    /// File > Close Processing Results: detaches and forgets the attachment.
    void closeResults();
    /// Reload on the Results tab. The text of the box when it failed.
    std::optional<QString> reloadResults();
    /// A change to one layer's row on the Results tab.
    void setResultsLayerView(int layer, const core::ResultsLayerView& view);
    /// Choosing a class colour on the Results tab.
    void setResultsClassColour(const std::string& className, core::Color colour);

    /// The open scene's calibration, as every surface shows it. Meaningful only
    /// while a slide is open, like resultsWorkspacePath().
    core::Calibration calibration() const;
    /// Takes over a calibration another window has stored for this scene since,
    /// as the exports do before they read calibration(). Only while a slide is open.
    void refreshCalibrationIfChanged();
    /// False when annotationModel() is empty because the scene's annotations
    /// could not be read, which must never be reported as a scene without any.
    bool annotationsLoaded() const;
    /// The attached results workspace, or empty.
    std::string resultsWorkspacePath() const;
    ViewportWidget& viewport();
    app::AnnotationModel& annotationModel();
    app::ResultsOverlayService& resultsService();
    /// True while an open is under way (the loading overlay is up).
    bool slideLoadInFlight() const;
    /// Changes whenever the slide, view, Z/T, channels, layers or results
    /// attachment do, so a client can tell that what it read is stale. Results
    /// refreshes and results layer views do not count.
    quint64 stateRevision() const;

protected:
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dragMoveEvent(QDragMoveEvent* event) override;
    void dropEvent(QDropEvent* event) override;
    // Flushes the open slide's annotations before the window goes away. Nothing
    // else does: ~ViewportWidget does not close the slide, so a quit with a
    // slide open would lose up to a full autosave debounce of work.
    void closeEvent(QCloseEvent* event) override;
    // Escape leaves full screen once nothing below the window wants it.
    void keyPressEvent(QKeyEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;
    void changeEvent(QEvent* event) override;

private:
    void onSetDefaultColorProfile();
    void onClearDefaultColorProfile();
    void onColorManagementToggled(bool enabled);

    // Reads the configured default ICC profile (if any) from disk and hands
    // its bytes to the viewport. Called once at startup and again whenever
    // the setting changes.
    void applyDefaultColorProfile();

    // Tells the user that a just-changed default profile only affects slides
    // opened from now on. Does nothing when no slide is open, since there is
    // then nothing for the change not to apply to.
    void warnDefaultProfileAppliesToNewSlides();

    void onSetSlideColorProfile();
    void onClearSlideColorProfile();

    // Opens a file picker (captioned `dialogCaption`) for an ICC profile and
    // validates it -- unreadable, structurally implausible, or non-RGB are all
    // rejected with a QMessageBox titled `messageBoxTitle` naming the specific
    // reason -- returning the chosen path, or std::nullopt when the user
    // cancelled or the file was rejected (the message having already been
    // shown). The two titles are separate because the file picker's caption
    // names the action ("Select Default ICC Profile") while the message boxes
    // name the subject ("Default ICC Profile"); that is the only textual
    // difference between the default-profile and per-slide-profile call sites,
    // which this factors out so it cannot not drift between them. Ends at
    // validation: what each caller does with the path next (write a setting;
    // go on to the embedded-profile warning and the store) differs enough to
    // stay with them.
    std::optional<QString> pickAndValidateIccProfile(const QString& dialogCaption,
                                                      const QString& messageBoxTitle);

    // Rebuilds the whole profile policy -- the validated default plus every
    // stored override -- and hands it to the viewport. Called at startup and
    // whenever either half changes.
    void applyColorProfilePolicy();

    // Identity of the slide on screen, or empty when none is open or its
    // scenes could not be enumerated.
    std::string currentSlideId() const;

    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace slideio::viewer::ui
