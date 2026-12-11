// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Dov Grobgeld
#pragma once
//
// MainWindow.h - the wiv application shell: menu bar, status bar, wrapping
// a central VulkanViewport. Deliberately no toolbar or side panel - wiv
// aims to match giv's own look/behavior, which has neither.
//
#include "CaliperTool.h"

#include <QMainWindow>
#include <QSlider>
#include <QToolButton>
#include <QLabel>
#include <QDateTime>
#include <QList>
#include <QSet>
#include <QStringList>

#include "ExifReader.h"

#include "MouseSettings.h"
#include "PrefetchPool.h"
#include <QElapsedTimer>
#include <functional>
#include <initializer_list>
#include <QImage>
#include <memory>
#include <optional>
#include <string>
#include <vector>

class QHBoxLayout;
class QVBoxLayout;
class QLabel;
class QAction;
class QMenu;
class QDialog;
class QDockWidget;
class QShortcut;
class QShowEvent;
class QCloseEvent;
class QDragEnterEvent;
class QDropEvent;
class QTimer;
namespace giv { struct LoadedImage; }

namespace givqt
{

class VulkanViewport;
class MarkTreeView;
class CalibratePanel;
class ContrastPanel;
class GlyphSizeDialog;
class ColorMapBar;
class ColorTablePanel;
class InfoPanel;
class RpcServer;
class ThumbnailStrip;

class MainWindow : public QMainWindow
{
    Q_OBJECT

public:
    explicit MainWindow(QWidget* parent = nullptr);
    ~MainWindow() override;

    // Loads `paths` into the viewport (used for files given on the command
    // line at startup).
    void loadFiles(const std::vector<std::string>& paths);

    // Run when wiv starts without a file: does what Preferences > General >
    // "On start without a file" says (nothing / reopen the last file / Open dialog).
    void startWithoutFile();

    // Like loadFiles(), but all `paths` are merged into a single scene
    // (giv's --join) instead of being browsed one at a time.
    void loadFilesJoined(const std::vector<std::string>& paths);

    // Initial view applied once the window has settled after the first show
    // (instead of Fit to Window): giv's `-n` (1:1) and `--zoom scale x y`.
    void setStartupActualPixels() { startupActualPixels_ = true; }
    void setStartupZoom(double scale, double shiftX, double shiftY)
    {
        startupZoom_ = true;
        startupZoomValues_[0] = scale;
        startupZoomValues_[1] = shiftX;
        startupZoomValues_[2] = shiftY;
    }

    // giv's --export: once the window has settled after the first show,
    // render the scene off-screen at width x height (the view follows the
    // startup view options: fit by default) to `path`, then exit the
    // application (status 1 if that failed).
    void setStartupExport(const QString& path, int width, int height)
    {
        startupExportPath_ = path;
        startupExportSize_ = QSize(width, height);
    }

    // giv's --auto-reload: same as ticking View > Auto Reload.
    void enableAutoReload();

    // Starts the json-rpc remote-control server (see RpcServer.h) on
    // 127.0.0.1:port. Not started unless explicitly requested (--rpc-port),
    // unlike giv's own always-on-by-default json-rpc server - an image
    // viewer shouldn't open a listening socket by default. Returns false on
    // failure (e.g. the port is already in use).
    bool startRpcServer(int port);

    // --- Remote driving (see RpcServer.h) ---
    // Ids of every rebindable menu action (the action text reduced to alphanumerics).
    QStringList actionIds() const;
    // Triggers the action `id`. For a checkable action, `checked` (if given)
    // sets its state instead of toggling it. Returns false with `error` set
    // if there is no such action or it is disabled.
    bool triggerAction(const QString& id, std::optional<bool> checked, QString& error);
    // Grabs what is on screen: the whole window, or just the image viewport.
    // Lets the render loop settle first. Null on failure.
    QImage grabScreenshot(bool viewportOnly);

protected:
    void showEvent(QShowEvent* event) override;
    void closeEvent(QCloseEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;
    void changeEvent(QEvent* event) override;

private:
    VulkanViewport* viewport_ = nullptr;

    // Single status-bar label, mirroring giv's own w_info_label: shows
    // "Loaded: <file>" right after a load, then gets overwritten by the
    // cursor position (and, mid-measurement, the caliper distance) on every
    // mouse move - see the connections built in the constructor.
    QLabel* infoLabel_ = nullptr;
    QString lastCursorText_;
    QString lastMeasureText_;
    QString lastSliceText_; // "Slice N/D" for the current multi-slice image, empty otherwise - see sliceChanged
    QString loadedBaseName_;
    QStringList loadedPaths_; // absolute paths of the file(s) last passed to loadFilesInternal()
    QString lastLoadSummary_;

    QAction* menuBarAction_ = nullptr;
    QAction* subPixelAction_ = nullptr;
    QAction* horizontalFlipAction_ = nullptr;
    QAction* verticalFlipAction_ = nullptr;
    QAction* verticalZoomLockAction_ = nullptr;
    QAction* showImageAction_ = nullptr;
    QAction* colorMapBarAction_ = nullptr;
    QAction* autoContrastAction_ = nullptr;
    bool reloading_ = false; // inside reloadFiles(): the status line says "refreshed"
    QAction* autoReloadAction_ = nullptr;
    ColorMapBar* colorMapBar_ = nullptr;
    QTimer* autoReloadTimer_ = nullptr;
    std::pair<qint64, qint64> autoReloadStamp_{0, 0}; // (newest mtime ms, total size) at last poll
    QAction* balloonAction_ = nullptr;
    QAction* forceOpaqueAction_ = nullptr;
    QAction* pixelGridAction_ = nullptr;
    QAction* autoFitAction_ = nullptr;
    QAction* rememberViewAction_ = nullptr;
    QAction* nextImageAction_ = nullptr;
    QAction* previousImageAction_ = nullptr;
    QAction* nextPageAction_ = nullptr;
    QAction* previousPageAction_ = nullptr;
    // Animation controls (View menu); enabled only while the current file is an animation.
    QAction* animPlayAction_ = nullptr;
    QList<QAction*> animActions_;
    int lastAnimCount_ = 0;
    QString lastAnimText_; // "Frame N/F ▶ 2x" for an animated image, empty otherwise - see animationChanged
    QString lastPageText_; // "Page N/P" for a multi-page image, empty otherwise - see pageChanged
    QAction* firstImageAction_ = nullptr;
    QAction* lastImageAction_ = nullptr;
    QAction* showMarksAction_ = nullptr;
    QAction* measureEnabledAction_ = nullptr;     // Tools > Measure Distance > Measure (Z)
    QAction* measureModeActions_[3] = {};         // radio items: Diagonal, Horizontal, Vertical
    giv::MeasureMode measureDistanceMode_ = giv::MeasureMode::Diagonal; // last used distance mode, persisted
    QAction* countMarksAction_ = nullptr;
    QAction* contrastAction_ = nullptr;
    QAction* colorTableAction_ = nullptr;
    QMenu* recentFilesMenu_ = nullptr;
    QMenu* openWithMenu_ = nullptr;
    QAction* openWithTail_ = nullptr; // the separator above System Default
    QList<QAction*> openWithDetected_; // the system's suggestions for the current file, rebuilt on each show
    QAction* lowContrastAction_ = nullptr; // View > Low Contrast
    QAction* applyIccAction_ = nullptr; // View > Apply Embedded ICC Profile
    QList<QAction*> openWithActions_; // File > Open With slots, one per configured application
    QList<QAction*> dispatchActions_; // key-only commands outside the menus, still rebindable
    QList<QAction*> bindableActions_; // every menu action whose shortcuts the user may rebind

    // Mark Browser (View > Mark Browser, "o"): a dock the user can float.
    MarkTreeView* markTreeView_ = nullptr;
    QDockWidget* markBrowserDock_ = nullptr;

    // Tools > Adjust Contrast / Color Table: docks the user can float,
    // refreshed whenever they appear or the displayed image changes.
    ContrastPanel* contrastPanel_ = nullptr;
    ColorTablePanel* colorTablePanel_ = nullptr;
    QDockWidget* contrastDock_ = nullptr;
    QDockWidget* colorTableDock_ = nullptr;
    CalibratePanel* calibratePanel_ = nullptr;
    QDockWidget* calibrateDock_ = nullptr;
    GlyphSizeDialog* glyphSizeDialog_ = nullptr;

    // View > Image Info ("i"): giv's info panel, a dock the user can float.
    // While visible it is rebuilt on image/slice/scene changes and by
    // infoRefreshTimer_ (for state with no change signal: zoom, contrast).
    InfoPanel* infoPanel_ = nullptr;
    QDockWidget* infoDock_ = nullptr;
    QTimer* infoRefreshTimer_ = nullptr;
    // EXIF of the displayed file, re-read only when the path or mtime changes
    // (the info panel rebuilds twice a second).
    mutable QString exifPath_;
    mutable QDateTime exifMtime_;
    mutable std::vector<giv::ExifEntry> exifEntries_;
    // Format-specific metadata from the image plugin (DICOM tags, NIfTI header, FITS cards, ...), cached
    // per (file, modification time, page) because the Image Info panel refreshes on a timer.
    mutable QString pluginMetaPath_;
    mutable QDateTime pluginMetaMtime_;
    mutable int pluginMetaPage_ = -1;
    mutable std::vector<giv::MetadataEntry> pluginMeta_;
    mutable QString pluginMetaPendingKey_; // the (file, mtime, page) a background read is fetching, if any
    // Reads the plugin metadata off the GUI thread (the plugins share locks with the decoders, which may be
    // busy prefetching a neighbouring image) and refreshes the panel when it arrives.
    void requestPluginMetadata(const QString& path, const QDateTime& mtime, int page) const;

    std::unique_ptr<RpcServer> rpcServer_;

    void buildMenus();
    void buildStatusBar();
    void registerBindableActions();
    void buildInfoDock();

    // Common setup for a dock whose View-menu toggle is its toggleViewAction():
    // names it (saveState() needs that), adds it hidden, and gives it its own
    // toggle shortcut that is live only while it floats. A floating dock is a
    // separate window, so the main window's action shortcut doesn't reach it;
    // and while docked, a second shortcut would be ambiguous with the action's.
    void registerDock(QDockWidget* dock, const QString& objectName, Qt::DockWidgetArea area);
    // Copies each registered dock's toggle-action shortcuts to its floating shortcut.
    void applyDockShortcuts();
    std::vector<std::pair<QDockWidget*, QShortcut*>> dockShortcuts_;
    void showAboutDialog();

    std::vector<std::string> lastPaths_;

    // Sibling-file browsing (Next/Previous Image) for a single plain file
    // loaded via File > Open: the sorted list of giv-compatible files in
    // that file's directory, and the loaded file's index within it. Only
    // populated for a single-file load (see updateDirectoryFileList()) -
    // cleared for multi-file opens and for scenes that provide their own
    // $image list (VulkanViewport::imageCount() takes priority - see
    // goNextImage()/goPreviousImage()).
    QStringList directoryFiles_;
    // Explicit browse list from a multi-file/directory loadFiles() call; takes
    // precedence over the sibling-file scan while the loaded file is in it.
    QStringList browseList_;
    int directoryFileIndex_ = -1;

    // showEvent()'s guard for the deferred initial-load auto-fit - see its
    // doc comment.
    bool firstShow_ = true;
    bool startupActualPixels_ = false;
    QStringList pastedTempFiles_; // PNGs written for pasted clipboard images; removed on exit
    QString startupExportPath_;
    QSize startupExportSize_;
    bool startupZoom_ = false;
    double startupZoomValues_[3] = {1, 0, 0};

    // Combines lastCursorText_/lastMeasureText_/lastSliceText_ into the
    // status-bar label's text - see the cursorWorldPosition/
    // measurementChanged/sliceChanged connections built in the constructor.
    QString statusLineText() const;

    void openFiles();
    void newWindow();
    void duplicateWindow();
    void updateRecentFilesMenu();
    void addRecentFile(const QString& path);
    void loadFilesInternal(const std::vector<std::string>& paths);
    void reloadFiles();
    void exportImage(); // File > Export...
    void saveRawData(); // File > Save Raw Data...
    QAction* saveRawAction_ = nullptr; // enabled only while the image has raw samples
    void setAutoReload(bool enable);

    // Rescans the directory of `loadedPath` for giv-compatible files (see
    // isGivCompatibleFile() in MainWindow.cpp) and updates directoryFiles_/
    // directoryFileIndex_ to match. No-op (clears both) unless exactly one
    // file was just loaded.
    void updateDirectoryFileList(const std::vector<std::string>& paths);
    void toggleFullScreen();

    // Next/Previous Image handlers wired to the QActions instead of directly
    // to VulkanViewport::nextImage()/previousImage(): page through
    // directoryFiles_; with no sibling files, fall back to the current
    // scene's own $image references (PgUp/PgDown always page those).
    void goNextImage();
    // Preferences > "When switching images": sets Auto Fit / Remember View.
    void applyNavigationView(NavigationView v);
    void goFirstImage();
    void goLastImage();
    void goPreviousImage();
    // Moves `step` images (negative = back), wrapping around.
    void goImageStep(int step);
    void updateNavigationActionsEnabled();

    // Thumbnail strip under the canvas (View > Thumbnail Strip) and the
    // background prefetch of the neighbouring files' decodes that makes
    // stepping - and holding the arrow key - skip the decode wait.
    ThumbnailStrip* thumbnailStrip_ = nullptr;
    QWidget* bottomBar_ = nullptr;      // navigation buttons + thumbnail strip
    QHBoxLayout* navButtonRow_ = nullptr;
    QVBoxLayout* thumbZoomColumn_ = nullptr; // magnifier buttons right of the strip
    // Rewind / play-pause / stop buttons, scrubber and frame label next to the
    // navigation buttons; visible only for an animated image.
    QWidget* animBar_ = nullptr;
    QToolButton* animPlayButton_ = nullptr;
    QSlider* animSlider_ = nullptr;
    QLabel* animFrameLabel_ = nullptr;
    QIcon playIcon_, pauseIcon_;
    // Re-tints the navigation-bar icons (they are drawn in the palette's button
    // text colour); run when the palette changes, e.g. on a light/dark switch.
    std::vector<std::function<void()>> iconRefreshers_;
    void buildNavigationBar();
    QAction* thumbnailStripAction_ = nullptr;
    QAction* thumbLargerAction_ = nullptr;
    QAction* thumbSmallerAction_ = nullptr;
    void refreshThumbnails(); // rescan the thumbnail directory and regenerate changed thumbnails
    PrefetchPool* prefetchPool_ = nullptr; // persistent decode workers
    int lastNavigationStep_ = 1; // +1/-1: which side to prefetch further on
    void goToDirectoryIndex(int index);
    void updateThumbnailStrip();
    void prefetchNeighbours();      // debounced: restarts prefetchTimer_
    void loadNavigationStep(const std::vector<std::string>& paths);
    bool navigationStep_ = false;   // the loadFilesInternal() now running is a step through the directory
    void runPrefetch();
    std::vector<PrefetchPool::Want> prefetchWanted(bool withFull) const;
    void onPrefetchReady(const QString& path, bool preview, const std::shared_ptr<giv::LoadedImage>& image);
    QStringList prefetchWindow() const;
    QTimer* prefetchTimer_ = nullptr;
    QStringList neighbourPaths(std::initializer_list<int> offsets) const;
    QStringList previewWindow() const;

    // Navigation by a held-down arrow key. A step can take longer than the
    // key-repeat interval, so repeats pile up in the event queue and would
    // keep stepping after the key is released. Each repeat's age (how long
    // ago the window system generated it) is measured as it arrives
    // (eventFilter) and navigationIsStale() drops the ones that are old.
    qint64 lastKeyAgeMs_ = 0;
    qint64 lastKeyArrivalMs_ = -1000;    // steady-clock ms when the last key event was seen
    bool lastKeyWasRepeat_ = false;
    qint64 keyClockOffsetMs_ = 0;        // event timestamp minus steady clock, at zero lag
    bool keyClockOffsetKnown_ = false;
    quint32 lastKeyTimestamp_ = 0;
    qint64 unwrappedKeyTimestamp_ = 0;
    bool navigationIsStale();

    // Enables/disables the Next/Previous Page actions for the displayed
    // image (see VulkanViewport::canStepPart()).
    void updatePageActionsEnabled();

    // File menu operations on the currently displayed file:
    // all are no-ops when nothing is loaded.
    QString currentFilePath() const;
    void copyCurrentFile();
    void copyCursorInfo();
    void copyViewAsImage(); // File > Copy View as Image
    void pasteFromClipboard(); // File > Paste
    void deleteCurrentFile();
    void renameCurrentFile();
    void openFileLocation();
    void openInExternalApp();
    void openWith(const QString& command);
    void chooseApplicationAndOpen();
    void updateOpenWithMenu();
    void rebuildDetectedOpenWith();
    void rememberApplication(const QString& command);

    void buildMarkBrowserDock();

    void buildContrastDock();
    void buildColorTableDock();
    void buildCalibrateDock();
    void showGlyphSizeDialog();
    void updateContrastToolsEnabled();

    void refreshInfoPanel();
    QString buildInfoText() const;
};

} // namespace givqt
