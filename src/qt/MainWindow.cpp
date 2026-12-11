// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Dov Grobgeld
#include "MainWindow.h"

#include <unordered_set>
#include "BuildInfo.h"

#include "CalibratePanel.h"
#include "ColorMapBar.h"
#include "ColorTablePanel.h"
#include "ContrastPanel.h"
#include "ExternalApps.h"
#include "GlyphSizeDialog.h"
#include "IccProfile.h"
#include "ImagePluginHost.h"
#include "RawImageWriter.h"
#include "InstalledApps.h"
#include "InfoPanel.h"
#include "MarkTreeView.h"
#include "OpenFileDialog.h"
#include "PreferencesDialog.h"
#include "QtAwesome.h"
#include "RpcServer.h"
#include "ThumbnailStrip.h"
#include "VulkanViewport.h"
#include "ToggleCapture.h"
#ifdef _WIN32
#include "WinDropTarget.h"
#endif

#include <spdlog/spdlog.h>

#include "LogoPixmap.h"

#include <algorithm>
#include <optional>
#include <vector>

#include <QAction>
#include <QCheckBox>
#include <QComboBox>
#include <QFormLayout>
#include <QApplication>
#include <QClipboard>
#include <QDesktopServices>
#include <QImage>
#include <QInputDialog>
#include <QMimeData>
#include <QHBoxLayout>
#include <QProcess>
#include <QToolButton>
#include <QFrame>
#include <QProxyStyle>
#include <QSignalBlocker>
#include <QSlider>
#include <QLabel>
#include <QThread>
#include "PrefetchPool.h"
#include <QUrl>
#include <QDialog>
#include <QDialogButtonBox>
#include <QPixmap>
#include <QSysInfo>
#include <QDir>
#include <QDockWidget>
#include <QWindow>
#include <QGuiApplication>
#include <QScreen>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QLabel>
#include <QtConcurrent>
#include <QPointer>
#include <QMenu>
#include <QMenuBar>
#include <QActionGroup>
#include <QCoreApplication>
#include <QFileDialog>
#include <QMessageBox>
#include <QStyle>
#include <QRadioButton>
#include <QPushButton>
#include <QColorDialog>
#include <QSettings>
#include <QShowEvent>
#include <QStatusBar>
#include <QShortcut>
#include <QThreadPool>
#include <QTimer>
#include <QThread>
#include <QDateTime>
#include <QSplitter>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

namespace givqt
{

namespace
{
constexpr int kMaxRecentFiles = 8;

// True if `path` is a wiv-openable file - mirrors
// OpenFileDialog.cpp's isSupportedWivFile(): a .giv scene, an .svg, or
// anything giv::ImagePluginHost::isSupported() claims (suffix-only, never
// decodes).
bool isGivCompatibleFile(const QString& path)
{
    const QString suffix = QFileInfo(path).suffix();
    if (suffix.compare("giv", Qt::CaseInsensitive) == 0) return true;
    if (suffix.compare("svg", Qt::CaseInsensitive) == 0) return true;
    return giv::ImagePluginHost::isSupported(path.toStdString());
}
}

MainWindow::MainWindow(QWidget* parent) : QMainWindow(parent)
{
    setWindowTitle("wiv");
    resize(1024, 768);
    qApp->installEventFilter(this); // see navigationIsStale()

    viewport_ = new VulkanViewport(this);
    // The canvas plus giv's optional colormap bar underneath it.
    auto* central = new QWidget(this);
    auto* centralLayout = new QVBoxLayout(central);
    centralLayout->setContentsMargins(0, 0, 0, 0);
    centralLayout->setSpacing(0);
    // The canvas (with the colormap bar) over the thumbnail pane, divided by a
    // splitter so the pane can be dragged taller to show several rows.
    auto* splitter = new QSplitter(Qt::Vertical, central);
    splitter->setChildrenCollapsible(false);
    splitter->setHandleWidth(5);
    centralLayout->addWidget(splitter);
    auto* canvasPane = new QWidget(splitter);
    auto* canvasLayout = new QVBoxLayout(canvasPane);
    canvasLayout->setContentsMargins(0, 0, 0, 0);
    canvasLayout->setSpacing(0);
    viewport_->setParent(canvasPane);
    canvasLayout->addWidget(viewport_, 1);
    colorMapBar_ = new ColorMapBar(viewport_, canvasPane);
    colorMapBar_->hide();
    canvasLayout->addWidget(colorMapBar_);
    // Navigation buttons over the thumbnail strip, shown and hidden together
    // (View > Thumbnail Strip). The buttons are filled in by buildNavigationBar().
    bottomBar_ = new QWidget(splitter);
    bottomBar_->setAutoFillBackground(true); // window colour behind the buttons and strip
    auto* bottomLayout = new QVBoxLayout(bottomBar_);
    bottomLayout->setContentsMargins(0, 4, 0, 0);
    bottomLayout->setSpacing(2);
    navButtonRow_ = new QHBoxLayout;
    navButtonRow_->setSpacing(4);
    bottomLayout->addLayout(navButtonRow_);
    thumbnailStrip_ = new ThumbnailStrip(bottomBar_);
    auto* stripRow = new QHBoxLayout;
    stripRow->setSpacing(2);
    stripRow->addWidget(thumbnailStrip_, 1);
    thumbZoomColumn_ = new QVBoxLayout;
    thumbZoomColumn_->setContentsMargins(0, 0, 2, 0);
    stripRow->addLayout(thumbZoomColumn_);
    bottomLayout->addLayout(stripRow);
    bottomBar_->hide();
    splitter->addWidget(canvasPane);
    splitter->addWidget(bottomBar_);
    splitter->setStretchFactor(0, 1);
    splitter->setStretchFactor(1, 0);
    {
        QSettings settings(QSettings::IniFormat, QSettings::UserScope, "wiv", "wiv");
        thumbnailStrip_->setThumbSize(settings.value("thumbnailSize", ThumbnailStrip::kDefaultThumbSize).toInt());
        splitter->restoreState(settings.value("thumbnailSplitter").toByteArray());
        connect(splitter, &QSplitter::splitterMoved, this, [splitter]() {
            QSettings s(QSettings::IniFormat, QSettings::UserScope, "wiv", "wiv");
            s.setValue("thumbnailSplitter", splitter->saveState());
        });
        connect(thumbnailStrip_, &ThumbnailStrip::thumbSizeChanged, this, [](int size) {
            QSettings s(QSettings::IniFormat, QSettings::UserScope, "wiv", "wiv");
            s.setValue("thumbnailSize", size);
        });
    }
    connect(thumbnailStrip_, &ThumbnailStrip::fileClicked, this, &MainWindow::goToDirectoryIndex);
    connect(thumbnailStrip_, &ThumbnailStrip::updateFromViewRequested, this, [this](int row) {
        if (row < 0 || row >= directoryFiles_.size()) return;
        const QImage image = viewport_->currentViewImage(ThumbnailStrip::kMaxThumbSize);
        if (image.isNull()) return;
        storeFileThumbnail(directoryFiles_[row], image);
        thumbnailStrip_->setThumbnail(row, image);
    });
    connect(thumbnailStrip_, &ThumbnailStrip::applyContrastToSameTypeRequested, this, [this] {
        const int cur = thumbnailStrip_->currentRow();
        if (cur < 0 || cur >= directoryFiles_.size() || !viewport_->currentImage()) return;
        const QFileInfo curInfo(directoryFiles_[cur]);
        std::vector<std::string> others;
        for (int i = 0; i < directoryFiles_.size(); ++i)
            if (i != cur && QFileInfo(directoryFiles_[i]).suffix().compare(curInfo.suffix(), Qt::CaseInsensitive) == 0)
                others.push_back(directoryFiles_[i].toStdString());
        if (others.empty())
        {
            QMessageBox::information(this, tr("Use Contrast && Colormap"),
                                     tr("There are no other .%1 files in this folder.").arg(curInfo.suffix()));
            return;
        }
        const auto answer = QMessageBox::question(
            this, tr("Use Contrast && Colormap"),
            tr("Apply the current contrast and colormap to %n other .%1 file(s) in this folder?\n\n"
               "Their remembered settings will be replaced, and the thumbnails of all .%1 files, "
               "including the current one, will be updated.", nullptr, static_cast<int>(others.size())).arg(curInfo.suffix()),
            QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel);
        if (answer != QMessageBox::Yes) return;
        viewport_->copyContrastStateTo(others);
        // The current file's thumbnail, from what is on screen.
        const QImage curImage = viewport_->currentViewImage(ThumbnailStrip::kMaxThumbSize);
        if (!curImage.isNull())
        {
            storeFileThumbnail(directoryFiles_[cur], curImage);
            thumbnailStrip_->setThumbnail(cur, curImage);
        }
        // Redraw the other files' thumbnails with the new settings, off the GUI thread.
        const auto state = viewport_->currentContrastState();
        QList<QPair<int, QString>> jobs;
        for (int i = 0; i < directoryFiles_.size(); ++i)
            if (i != cur && QFileInfo(directoryFiles_[i]).suffix().compare(curInfo.suffix(), Qt::CaseInsensitive) == 0)
                jobs.append({i, directoryFiles_[i]});
        QPointer<MainWindow> self(this);
        QPointer<ThumbnailStrip> strip(thumbnailStrip_);
        (void)QtConcurrent::run([=] {
            for (const auto& job : jobs)
            {
                const QImage img = renderContrastThumbnail(job.second, state.min, state.max, static_cast<int>(state.colormapId),
                                                           state.colormapEnabled, state.gamma, state.logScale);
                if (img.isNull() || !strip) continue;
                QMetaObject::invokeMethod(strip, [strip, row = job.first, img] { if (strip) strip->setThumbnail(row, img); },
                                          Qt::QueuedConnection);
            }
        });
    });
    connect(thumbnailStrip_, &ThumbnailStrip::stepRequested, this, [this](int dir) {
        if (dir > 0) goNextImage(); else goPreviousImage();
    });
    setCentralWidget(central);
    connect(viewport_, &VulkanViewport::filesDropped, this, [this](QStringList files) {
        std::vector<std::string> paths;
        for (const QString& f : files) paths.push_back(f.toStdString());
        loadFiles(paths);
    });

    viewport_->setPreferencesBackground(PreferencesDialog::loadBackgroundColor());
    viewport_->setMarginColor(PreferencesDialog::loadMarginColor());
    thumbnailStrip_->setBackgroundColor(PreferencesDialog::loadBackgroundColor());

    buildInfoDock();
    buildMarkBrowserDock();
    buildContrastDock();
    buildColorTableDock();
    buildCalibrateDock();
    buildMenus();
    buildNavigationBar();
    buildStatusBar();

    connect(viewport_, &VulkanViewport::toggleFullScreenRequested, this, &MainWindow::toggleFullScreen);

    // A horizontal two-finger touchpad swipe pages through the sibling files.
    connect(viewport_, &VulkanViewport::swipeNavigate, this, [this](int direction) {
        // |direction| > 1 is a multi-image jump (Shift+wheel).
        if (direction > 0 && nextImageAction_->isEnabled())
            goImageStep(direction);
        else if (direction < 0 && previousImageAction_->isEnabled())
            goImageStep(direction);
    });

    viewport_->setMouseSettings(PreferencesDialog::loadMouseSettings());
    applyNavigationView(PreferencesDialog::loadNavigationView());

    // Dock layout (position, floating, visibility) from the previous run.
    {
        QSettings settings(QSettings::IniFormat, QSettings::UserScope, "wiv", "wiv");
        restoreState(settings.value("windowState").toByteArray());
    }

    connect(viewport_, &VulkanViewport::sceneLoaded, this, [this]() {
        const auto& scene = viewport_->sceneData();
        // Marks only exist for .giv scenes: pop the Mark Browser down for a plain image or SVG
        // (it can still be opened by hand), keep it current for a scene.
        if (scene.datasets.empty())
            markBrowserDock_->hide();
        else if (markBrowserDock_->isVisible())
            markTreeView_->rebuildFromScene();
        refreshInfoPanel();
        if (!scene.datasets.empty())
        {
            size_t totalPoints = 0;
            for (const auto& ds : scene.datasets) totalPoints += ds.pointCount();
            lastLoadSummary_ = QString("Loaded %1: %2 dataset(s), %3 point(s)")
                                    .arg(loadedBaseName_)
                                    .arg(scene.datasets.size())
                                    .arg(totalPoints);
        }
        else
        {
            lastLoadSummary_.clear();
        }
    });
    connect(viewport_, &VulkanViewport::cursorWorldPosition, this, [this](double x, double y) {
        // giv's do_show_sub_pixel: 3-decimal coordinates, otherwise the
        // integer pixel under the cursor.
        lastCursorText_ = (subPixelAction_ && subPixelAction_->isChecked()
                               ? QString("(%1, %2)").arg(x, 7, 'f', 3).arg(y, 7, 'f', 3)
                               : QString("(%1, %2)").arg(std::floor(x), 4, 'f', 0).arg(std::floor(y), 4, 'f', 0))
                          + viewport_->pixelValueText(x, y);
        infoLabel_->setText(statusLineText());
    });
    connect(viewport_, &VulkanViewport::measurementChanged, this, [this](QString text) {
        lastMeasureText_ = text;
        infoLabel_->setText(statusLineText());
    });
    connect(viewport_, &VulkanViewport::sliceChanged, this, [this](int slice, int count) {
        lastSliceText_ = count > 1 ? QString("Slice %1/%2").arg(slice + 1).arg(count) : QString();
        updatePageActionsEnabled();
        infoLabel_->setText(statusLineText());
        refreshInfoPanel();
        // The histogram is of the displayed slice (a volume's slices can differ a lot in range).
        if (count > 1 && contrastDock_->isVisible()) contrastPanel_->refreshForSlice();
    });
    connect(viewport_, &VulkanViewport::animationChanged, this, [this](int frame, int count, bool playing, double speed) {
        lastAnimText_.clear();
        if (count > 1)
        {
            lastAnimText_ = QString("Frame %1/%2 %3").arg(frame + 1).arg(count).arg(playing ? "\u25B6" : "\u23F8");
            if (std::abs(speed - 1.0) > 0.01) lastAnimText_ += QString(" %1x").arg(speed, 0, 'g', 3);
        }
        for (QAction* a : animActions_) a->setEnabled(count > 1);
        if ((count > 1) != (lastAnimCount_ > 1)) { lastAnimCount_ = count; refreshInfoPanel(); } // the Info panel lists the animation
        lastAnimCount_ = count;
        if (animBar_)
        {
            animBar_->setVisible(count > 1);
            if (count > 1)
            {
                QSignalBlocker block(animSlider_);
                animSlider_->setRange(0, count - 1);
                animSlider_->setValue(frame);
                animPlayButton_->setIcon(playing ? pauseIcon_ : playIcon_);
                animFrameLabel_->setText(QString("%1/%2").arg(frame + 1).arg(count));
            }
        }
        infoLabel_->setText(statusLineText());
    });
    connect(viewport_, &VulkanViewport::pageChanged, this, [this](int page, int count) {
        lastPageText_ = count > 1 ? QString("Page %1/%2").arg(page + 1).arg(count) : QString();
        updatePageActionsEnabled();
        infoLabel_->setText(statusLineText());
        refreshInfoPanel();
        // A page can differ from the last in kind (colour vs raw samples),
        // slice count and value range, so the contrast tools follow it.
        updateContrastToolsEnabled();
        if (contrastDock_->isVisible()) contrastPanel_->refreshForImage();
        if (colorTableDock_->isVisible()) colorTablePanel_->refreshForImage();
    });
    connect(viewport_, &VulkanViewport::imageChanged, this, [this](int index, int count, QString filename) {
        updateNavigationActionsEnabled();
        updatePageActionsEnabled();
        updateContrastToolsEnabled();
        if (contrastDock_->isVisible()) contrastPanel_->refreshForImage();
        if (colorTableDock_->isVisible()) colorTablePanel_->refreshForImage();
        if (calibrateDock_->isVisible()) calibratePanel_->refresh();
        refreshInfoPanel();
        // Sole owner of the title/status-label text for both the initial
        // load and every next/previousImage() step (loadFilesInternal only
        // updates loadedBaseName_, before calling viewport_->loadFiles() -
        // see its comment - so this always sees the current file list).
        if (count == 0)
        {
            setWindowTitle(QString("wiv: %1").arg(loadedBaseName_));
            infoLabel_->setText(lastLoadSummary_.isEmpty() ? QString("Loaded: %1").arg(loadedBaseName_)
                                                            : lastLoadSummary_);
            return;
        }
        QString baseName = QFileInfo(filename).fileName();
        // Name the loaded file first so a multi-image .giv is identifiable;
        // the current $image is appended as "[n/count: image]".
        QString label = loadedBaseName_;
        if (count > 1) label += QString(" [%1/%2: %3]").arg(index + 1).arg(count).arg(baseName);
        else if (baseName != loadedBaseName_) label += QString(" [%1]").arg(baseName);
        setWindowTitle(QString("wiv: %1").arg(label));
        lastCursorText_.clear();
        lastMeasureText_.clear();
        // The page/slice the new image opens on (sliceChanged/pageChanged
        // fire first), so it is visible at once rather than after the next
        // mouse move.
        const QString where = statusLineText();
        infoLabel_->setText(QString("Loading %1").arg(label) + (where.isEmpty() ? QString() : "  " + where));
        const QString verb = reloading_ ? "Image refreshed:" : "Image changed to";
        QString changed = count > 1 ? QString("%1 %2 (%3/%4)").arg(verb, baseName).arg(index + 1).arg(count)
                                    : QString("%1 %2").arg(verb, baseName);
        if (!lastPageText_.isEmpty()) changed += "  " + lastPageText_;
        if (!lastSliceText_.isEmpty()) changed += "  " + lastSliceText_;
        statusBar()->showMessage(changed, 3000);
    });
}

MainWindow::~MainWindow()
{
    for (const QString& f : pastedTempFiles_) QFile::remove(f);
}

bool MainWindow::startRpcServer(int port)
{
    rpcServer_ = std::make_unique<RpcServer>(this, viewport_, this);
    if (!rpcServer_->start(static_cast<quint16>(port)))
    {
        rpcServer_.reset();
        return false;
    }
    return true;
}

QStringList MainWindow::actionIds() const
{
    QStringList ids;
    for (QAction* a : bindableActions_) ids << a->objectName();
    ids.sort();
    return ids;
}

bool MainWindow::triggerAction(const QString& id, std::optional<bool> checked, QString& error)
{
    for (QAction* a : bindableActions_)
    {
        if (a->objectName().compare(id, Qt::CaseInsensitive) != 0) continue;
        if (!a->isEnabled())
        {
            error = "action is disabled: " + id;
            return false;
        }
        if (a->isCheckable() && checked.has_value())
        {
            if (a->isChecked() != *checked) a->trigger(); // trigger() flips it
        }
        else
            a->trigger();
        return true;
    }
    error = "unknown action: " + id + " (see list_actions)";
    return false;
}

QImage MainWindow::grabScreenshot(bool viewportOnly)
{
    // Let pending layout / scene rebuilds and a few frames of the render loop run.
    QEventLoop loop;
    QTimer::singleShot(400, &loop, &QEventLoop::quit);
    loop.exec();
    QScreen* screen = windowHandle() ? windowHandle()->screen() : QGuiApplication::primaryScreen();
    if (!screen) return {};
    QWidget* target = viewportOnly ? static_cast<QWidget*>(viewport_) : static_cast<QWidget*>(this);
    const QPoint topLeft = target->mapToGlobal(QPoint(0, 0));
    const QRect r = viewportOnly ? QRect(topLeft, target->size()) : frameGeometry().isValid() ? geometry() : QRect();
    // Grab from the root window (desktop coordinates) so the Vulkan surface is included.
    return screen->grabWindow(0, r.x() - screen->geometry().x(), r.y() - screen->geometry().y(), r.width(), r.height())
        .toImage();
}

QString MainWindow::statusLineText() const
{
    QStringList parts;
    if (!lastCursorText_.isEmpty()) parts << lastCursorText_;
    if (!lastMeasureText_.isEmpty()) parts << lastMeasureText_;
    if (!lastPageText_.isEmpty()) parts << lastPageText_;
    if (!lastSliceText_.isEmpty()) parts << lastSliceText_;
    if (!lastAnimText_.isEmpty()) parts << lastAnimText_;
    return parts.join(" ");
}

void MainWindow::buildMenus()
{
    // Force an in-window menu bar rather than letting Qt route it through a
    // platform "global menu" integration (e.g. appmenu-qt6/dbusmenu on some
    // Linux desktops) - with no consumer for that global menu present, the
    // menu bar would otherwise silently vanish instead of falling back to
    // being drawn locally.
    menuBar()->setNativeMenuBar(false);

    auto fileMenu = menuBar()->addMenu("&File");
    auto openAction = fileMenu->addAction("&Open...", this, &MainWindow::openFiles);
    openAction->setShortcut(QKeySequence("Ctrl+O"));
    auto newWindowAction = fileMenu->addAction("&New Window", this, &MainWindow::newWindow);
    newWindowAction->setShortcut(QKeySequence("Ctrl+N"));
    auto duplicateAction = fileMenu->addAction("D&uplicate Window", this, &MainWindow::duplicateWindow);
    duplicateAction->setShortcut(QKeySequence("Ctrl+D"));

    recentFilesMenu_ = fileMenu->addMenu("Recent Files");
    updateRecentFilesMenu();

    fileMenu->addSeparator();
    auto exportAction = fileMenu->addAction("&Export...", this, &MainWindow::exportImage);
    exportAction->setShortcut(QKeySequence("Ctrl+E"));
    saveRawAction_ = fileMenu->addAction("Save &Raw Data...", this, &MainWindow::saveRawData);
    saveRawAction_->setShortcut(QKeySequence("Ctrl+Shift+S"));
    connect(fileMenu, &QMenu::aboutToShow, this, [this]() {
        const giv::LoadedImage* img = viewport_->currentImage();
        saveRawAction_->setEnabled(img && giv::hasRawSamples(*img));
    });

    // giv: Escape aborts a pending pick_coordinate request.
    auto* escapeAction = new QAction(this);
    escapeAction->setShortcut(QKeySequence(Qt::Key_Escape));
    connect(escapeAction, &QAction::triggered, this, [this]() {
        if (rpcServer_) rpcServer_->abortPick();
    });
    addAction(escapeAction);

    auto reloadAction = fileMenu->addAction("&Reload", this, &MainWindow::reloadFiles);
    reloadAction->setShortcuts({QKeySequence(Qt::Key_Return), QKeySequence(Qt::Key_Enter)});

    fileMenu->addSeparator();
    auto renameAction = fileMenu->addAction("Re&name...", this, &MainWindow::renameCurrentFile);
    renameAction->setShortcut(QKeySequence("F2"));
    auto deleteAction = fileMenu->addAction("&Delete", this, &MainWindow::deleteCurrentFile);
    deleteAction->setShortcut(QKeySequence("Del"));
    auto locationAction = fileMenu->addAction("Open File &Location", this, &MainWindow::openFileLocation);
    locationAction->setShortcut(QKeySequence("W"));
    auto externalAppAction = fileMenu->addAction("Open in &External App", this, &MainWindow::openInExternalApp);
    externalAppAction->setShortcut(QKeySequence("E"));
    auto* openWithMenu = openWithMenu_ = fileMenu->addMenu("Open &With");
    connect(openWithMenu, &QMenu::aboutToShow, this, &MainWindow::rebuildDetectedOpenWith);
    for (int i = 0; i < ExternalApps::kMaxApps; ++i)
    {
        auto* a = openWithMenu->addAction(QString("Open With App %1").arg(i + 1), this, [this, i]() {
            const auto apps = ExternalApps::load().apps;
            if (i < apps.size()) openWith(apps[i].command);
        });
        a->setObjectName(QString("OpenWithApp%1").arg(i + 1)); // stable, whatever the app's name
        a->setShortcut(QKeySequence(QString("Ctrl+%1").arg(i + 1)));
        openWithActions_ << a;
    }
    openWithTail_ = openWithMenu->addSeparator();
    openWithMenu->addAction("System Default", this, [this]() { openWith({}); });
    openWithMenu->addAction("Choose Application...", this, &MainWindow::chooseApplicationAndOpen);

    fileMenu->addSeparator();
    auto quitAction = fileMenu->addAction("&Quit", qApp, &QApplication::quit);
    quitAction->setShortcuts({QKeySequence::Quit, QKeySequence("Q")});

    auto viewMenu = menuBar()->addMenu("&View");
    // Acknowledge a checkable item's user toggle in the status bar ("Pixel Grid: on").
    // Connected to triggered, so programmatic setChecked() and startup restore stay silent.
    auto reportToggle = [this](QAction* action, const QString& name = {}) {
        connect(action, &QAction::triggered, this, [this, action, name](bool on) {
            QString label = name.isEmpty() ? action->text() : name;
            label.remove('&');
            if (label.endsWith("...")) label.chop(3);
            statusBar()->showMessage(QString("%1: %2").arg(label, on ? "on" : "off"), 3000);
        });
    };
    // giv's View > Menu Bar. The action is also added to the window so its
    // shortcut still works - and can bring the menu back - while it is hidden.
    menuBarAction_ = viewMenu->addAction("Menu Bar", this, [this](bool show) { menuBar()->setVisible(show); });
    menuBarAction_->setCheckable(true);
    menuBarAction_->setChecked(true);
    menuBarAction_->setShortcut(QKeySequence("Ctrl+M"));
    addAction(menuBarAction_);
    // Full screen on F11. Added to the window so it still works while the menu bar is hidden.
    auto fullScreenAction = viewMenu->addAction("Full Screen", this, &MainWindow::toggleFullScreen);
    fullScreenAction->setShortcut(QKeySequence("F11"));
    // A held key must toggle once: repeats arrive faster than the window
    // resize settles, so each would start from a half-resized view.
    fullScreenAction->setAutoRepeat(false);
    addAction(fullScreenAction);
    viewMenu->addSeparator();
    auto zoomInAction = viewMenu->addAction("Zoom In", viewport_, &VulkanViewport::zoomIn);
    zoomInAction->setShortcut(QKeySequence::ZoomIn);
    auto zoomOutAction = viewMenu->addAction("Zoom Out", viewport_, &VulkanViewport::zoomOut);
    zoomOutAction->setShortcut(QKeySequence::ZoomOut);
    auto fitAction = viewMenu->addAction("Fit to Window", viewport_, &VulkanViewport::fitToWindowAnimated);
    fitAction->setShortcuts({QKeySequence("Ctrl+0"), QKeySequence("F")});
    auto actualPixelsAction = viewMenu->addAction("Actual Pixels (1:1)", viewport_, &VulkanViewport::zoomActualPixels);
    actualPixelsAction->setShortcut(QKeySequence("1"));
    // Steps between the fit, 1:1 and 4:1 zoom stops. PgUp/PgDown are taken
    // by Next/Previous Image in File, hence the Ctrl; rebindable like all.
    auto stepZoomInAction = viewMenu->addAction("Step Zoom In", viewport_, &VulkanViewport::stepZoomIn);
    stepZoomInAction->setShortcut(QKeySequence("Ctrl+PgUp"));
    auto stepZoomOutAction = viewMenu->addAction("Step Zoom Out", viewport_, &VulkanViewport::stepZoomOut);
    stepZoomOutAction->setShortcut(QKeySequence("Ctrl+PgDown"));

    auto thumbLargerAction = viewMenu->addAction("Larger Thumbnails", this, [this]() { thumbnailStrip_->stepThumbSize(+1); });
    thumbLargerAction->setShortcut(QKeySequence("Ctrl+Shift+PgUp"));
    auto thumbSmallerAction = viewMenu->addAction("Smaller Thumbnails", this, [this]() { thumbnailStrip_->stepThumbSize(-1); });
    thumbSmallerAction->setShortcut(QKeySequence("Ctrl+Shift+PgDown"));
    thumbLargerAction_ = thumbLargerAction;
    thumbSmallerAction_ = thumbSmallerAction;

    auto applyThumbnailStrip = [this](bool show) {
        if (toggleCaptureEnabled()) spdlog::info("[trace] strip setVisible({})", show);
        bottomBar_->setVisible(show);
        if (toggleCaptureEnabled()) spdlog::info("[trace] strip setVisible done");
        QSettings settings(QSettings::IniFormat, QSettings::UserScope, "wiv", "wiv");
        settings.setValue("thumbnailStrip", show);
        if (show) updateThumbnailStrip();
    };
    thumbnailStripAction_ = viewMenu->addAction("Thumbnail Strip", this, [this, applyThumbnailStrip](bool show) {
        if (toggleCaptureEnabled())
        {
            static int toggleNo = 0;
            spdlog::info("[trace] TOGGLE #{} show={}", ++toggleNo, show);
            startToggleCapture(reinterpret_cast<void*>(winId()), QString("toggle%1_%2").arg(toggleNo).arg(show ? "show" : "hide"));
        }
        applyThumbnailStrip(show);
    });
    thumbnailStripAction_->setCheckable(true);
    thumbnailStripAction_->setShortcut(QKeySequence("T"));
    {
        QSettings settings(QSettings::IniFormat, QSettings::UserScope, "wiv", "wiv");
        const bool show = settings.value("thumbnailStrip", true).toBool();
        thumbnailStripAction_->setChecked(show);
        bottomBar_->setVisible(show);
    }

    balloonAction_ = viewMenu->addAction("Balloon Tooltips", viewport_, &VulkanViewport::toggleBalloon);
    balloonAction_->setCheckable(true);
    balloonAction_->setShortcut(QKeySequence("B"));

    forceOpaqueAction_ = viewMenu->addAction("Force Opaque", this, [this]() {
        viewport_->toggleForceOpaque();
        statusBar()->showMessage(QString("Force opaque: %1").arg(viewport_->forceOpaque() ? "on" : "off"), 3000);
    });
    forceOpaqueAction_->setCheckable(true);
    forceOpaqueAction_->setShortcut(QKeySequence("A"));

    lowContrastAction_ = viewMenu->addAction("Low Contrast", this, [this](bool on) { viewport_->setLowContrast(on); });
    lowContrastAction_->setCheckable(true);
    lowContrastAction_->setShortcut(QKeySequence("D")); // Dim
    lowContrastAction_->setToolTip("Dim the image so overlaid marks and contours stand out");

    // Convert images with an embedded (non-sRGB) ICC profile to sRGB. Remembered; reloads the images.
    applyIccAction_ = viewMenu->addAction("Apply Embedded ICC Profile");
    applyIccAction_->setCheckable(true);
    applyIccAction_->setChecked(giv::ImagePluginHost::applyIccProfile());
    applyIccAction_->setEnabled(giv::iccConversionAvailable());
    applyIccAction_->setToolTip("Convert photos with an embedded colour profile (Display P3, Adobe RGB, ...) to sRGB");
    connect(applyIccAction_, &QAction::toggled, this, [this](bool on) {
        giv::ImagePluginHost::setApplyIccProfile(on);
        viewport_->retainCachedImages({}, {}); // drop images prefetched with the old setting
        reloadFiles();
    });

    // View > Background: what shows behind translucent pixels of an image or SVG, and the margin
    // around it (neither applies to .giv files, which keep their own $background).
    auto* backgroundMenu = viewMenu->addMenu("Background");
    {
        using TB = VulkanViewport::TransparencyBackground;
        auto* menu = backgroundMenu->addMenu("Inside Image (Transparency)");
        auto* group = new QActionGroup(this);
        const std::pair<const char*, TB> modes[] = {
            {"Checkerboard", TB::Checkerboard}, {"Theme Color", TB::Theme},         {"Preferences Color", TB::Preferences},
            {"White", TB::White},               {"Black", TB::Black},
        };
        QSettings settings(QSettings::IniFormat, QSettings::UserScope, "wiv", "wiv");
        const int saved = settings.value("view/transparencyBackground", 0).toInt();
        std::vector<QAction*> actions;
        for (size_t i = 0; i < std::size(modes); ++i)
        {
            auto* a = menu->addAction(modes[i].first);
            a->setCheckable(true);
            a->setActionGroup(group);
            a->setChecked(static_cast<int>(i) == saved);
            actions.push_back(a);
            connect(a, &QAction::triggered, this, [this, i, mode = modes[i].second, name = QString(modes[i].first)]() {
                viewport_->setTransparencyBackground(mode);
                statusBar()->showMessage(QString("Transparency background: %1").arg(name), 3000);
                QSettings s(QSettings::IniFormat, QSettings::UserScope, "wiv", "wiv");
                s.setValue("view/transparencyBackground", static_cast<int>(i));
            });
        }
        if (saved >= 0 && saved < static_cast<int>(std::size(modes))) viewport_->setTransparencyBackground(modes[saved].second);
        else actions.front()->setChecked(true);

        // One key cycles checkerboard -> white -> black. Theme/Preferences color
        // stay menu-only: they often look just like white, which made the
        // cycle appear to stall. From one of those, the cycle carries on with
        // the next of the three after it in the menu order.
        auto* cycle = menu->addAction("Next Transparency Background", this, [actions]() {
            static const size_t order[] = {0, 3, 4}; // Checkerboard, White, Black
            size_t cur = 0;
            for (size_t i = 0; i < actions.size(); ++i)
                if (actions[i]->isChecked()) cur = i;
            size_t next = order[0];
            for (size_t o : order)
                if (o > cur)
                {
                    next = o;
                    break;
                }
            actions[next]->trigger();
        });
        cycle->setShortcut(QKeySequence("Shift+B"));
    }

    // The margin around the image / SVG: the same setting as Preferences > Margin Color.
    {
        auto* menu = backgroundMenu->addMenu("Outside Image (Margin)");
        auto* group = new QActionGroup(this);
        auto* autoAct = menu->addAction("Automatic (gray)");
        auto* whiteAct = menu->addAction("White");
        auto* blackAct = menu->addAction("Black");
        auto* customAct = menu->addAction("Custom...");
        for (auto* a : {autoAct, whiteAct, blackAct, customAct})
        {
            a->setCheckable(true);
            a->setActionGroup(group);
        }
        // Checks follow the saved color, which Preferences can also change.
        auto sync = [=]() {
            const QColor c = PreferencesDialog::loadMarginColor();
            if (!c.isValid()) autoAct->setChecked(true);
            else if (c == QColor(Qt::white)) whiteAct->setChecked(true);
            else if (c == QColor(Qt::black)) blackAct->setChecked(true);
            else customAct->setChecked(true);
        };
        sync();
        connect(menu, &QMenu::aboutToShow, this, sync);
        auto apply = [this, sync](const QColor& c) {
            PreferencesDialog::saveMarginColor(c);
            viewport_->setMarginColor(c);
            sync();
        };
        connect(autoAct, &QAction::triggered, this, [apply]() { apply(QColor()); });
        connect(whiteAct, &QAction::triggered, this, [apply]() { apply(QColor(Qt::white)); });
        connect(blackAct, &QAction::triggered, this, [apply]() { apply(QColor(Qt::black)); });
        connect(customAct, &QAction::triggered, this, [this, apply, sync]() {
            QColor start = PreferencesDialog::loadMarginColor();
            if (!start.isValid()) start = QColor(128, 128, 128);
            const QColor c = QColorDialog::getColor(start, this, "Margin Color");
            if (c.isValid()) apply(c);
            else sync();
        });
    }

    pixelGridAction_ = viewMenu->addAction("Pixel Grid", viewport_, &VulkanViewport::toggleShowPixelGrid);
    pixelGridAction_->setCheckable(true);
    pixelGridAction_->setShortcut(QKeySequence("G"));

    auto glyphSizesAction = viewMenu->addAction("Glyph Appearance...", this, &MainWindow::showGlyphSizeDialog);
    glyphSizesAction->setShortcut(QKeySequence("Ctrl+G"));

    subPixelAction_ = viewMenu->addAction("Sub-pixel Coordinates");
    subPixelAction_->setCheckable(true);

    horizontalFlipAction_ = viewMenu->addAction("Horizontal Flip", viewport_, &VulkanViewport::setFlipHorizontal);
    horizontalFlipAction_->setCheckable(true);
    verticalFlipAction_ = viewMenu->addAction("Vertical Flip", viewport_, &VulkanViewport::setFlipVertical);
    verticalFlipAction_->setCheckable(true);
    connect(viewport_, &VulkanViewport::flipChanged, this, [this](bool h, bool v) {
        horizontalFlipAction_->setChecked(h);
        verticalFlipAction_->setChecked(v);
    });
    auto rotateLeftAction = viewMenu->addAction("Rotate Left", viewport_, &VulkanViewport::rotateLeft);
    rotateLeftAction->setShortcut(QKeySequence("L"));
    auto rotateRightAction = viewMenu->addAction("Rotate Right", viewport_, &VulkanViewport::rotateRight);
    rotateRightAction->setShortcut(QKeySequence("R"));
    verticalZoomLockAction_ = viewMenu->addAction("Vertical Zoom Lock", viewport_, &VulkanViewport::setVerticalZoomLock);
    verticalZoomLockAction_->setCheckable(true);

    showImageAction_ = viewMenu->addAction("Image", viewport_, &VulkanViewport::setShowImage);
    showImageAction_->setCheckable(true);
    showImageAction_->setChecked(true);

    colorMapBarAction_ = viewMenu->addAction("Colormap Bar", this, [this](bool show) { colorMapBar_->setVisible(show); });
    colorMapBarAction_->setCheckable(true);

    viewMenu->addSeparator();
    showMarksAction_ = viewMenu->addAction("Show Marks", viewport_, &VulkanViewport::toggleShowMarks);
    showMarksAction_->setCheckable(true);
    showMarksAction_->setChecked(true);
    showMarksAction_->setShortcut(QKeySequence("M"));

    // Every dock panel lives in this submenu. Each uses the dock's own
    // checkable toggle, which stays in sync with the panel's visibility.
    auto* docksMenu = viewMenu->addMenu("&Docks");
    markBrowserDock_->toggleViewAction()->setShortcut(QKeySequence("O"));
    docksMenu->addAction(markBrowserDock_->toggleViewAction());
    // Alt+Enter (the usual "Properties" key) toggles the info panel too.
    infoDock_->toggleViewAction()->setShortcuts({QKeySequence("I"), QKeySequence("Alt+Return")});
    docksMenu->addAction(infoDock_->toggleViewAction());

    viewMenu->addSeparator();
    // giv's do_auto_fit_marks: on (default), next/previousImage() re-fits
    // the view to each new image (see VulkanViewport::switchToImage());
    // off, it preserves whatever zoom/pan the user was at across the
    // switch instead.
    autoFitAction_ = viewMenu->addAction("Auto Fit", viewport_, &VulkanViewport::toggleAutoFit);
    autoFitAction_->setCheckable(true);
    autoFitAction_->setChecked(true);

    // Returning to a file (by next/previous image or by loading it again)
    // restores the pan/zoom it was left at, if the user had changed it.
    rememberViewAction_ = viewMenu->addAction("Remember View Per File", viewport_, &VulkanViewport::setRememberViewPerFile);
    rememberViewAction_->setCheckable(true);

    autoContrastAction_ = viewMenu->addAction("Auto Contrast", this, [this](bool enable) {
        viewport_->setAutoContrast(enable);
        QSettings settings(QSettings::IniFormat, QSettings::UserScope, "wiv", "wiv");
        settings.setValue("autoContrast", enable);
    });
    autoContrastAction_->setCheckable(true);
    {
        QSettings settings(QSettings::IniFormat, QSettings::UserScope, "wiv", "wiv");
        const bool enable = settings.value("autoContrast", true).toBool();
        autoContrastAction_->setChecked(enable);
        viewport_->setAutoContrast(enable);
    }

    // giv's do_auto_reload: poll the loaded file(s) and reload on change.
    autoReloadAction_ = viewMenu->addAction("Auto Reload", this, &MainWindow::setAutoReload);
    autoReloadAction_->setCheckable(true);

    // Auto Fit / Remember View Per File are one preference (View > Navigation
    // in Preferences): saving the pair keeps a menu toggle across runs.
    auto saveNavigationView = [this]() {
        PreferencesDialog::saveNavigationView(rememberViewAction_->isChecked() ? NavigationView::PerFile
                                              : autoFitAction_->isChecked()    ? NavigationView::Fit
                                                                               : NavigationView::Keep);
        // The pair above cannot say "remember per file, but Auto Fit off"; keep that bit on its own.
        QSettings settings(QSettings::IniFormat, QSettings::UserScope, "wiv", "wiv");
        settings.setValue("view/autoFit", autoFitAction_->isChecked());
    };
    connect(autoFitAction_, &QAction::triggered, this, saveNavigationView);
    connect(rememberViewAction_, &QAction::triggered, this, saveNavigationView);

    // The other checkable View items remember their state too: saved when the
    // user toggles them, re-applied (through trigger(), so each item's own
    // handler runs) at startup.
    {
        const std::pair<QAction*, const char*> sticky[] = {
            {forceOpaqueAction_, "forceOpaque"},       {pixelGridAction_, "pixelGrid"},
            {subPixelAction_, "subPixelCoordinates"},  {horizontalFlipAction_, "horizontalFlip"},
            {verticalFlipAction_, "verticalFlip"},     {verticalZoomLockAction_, "verticalZoomLock"},
            {colorMapBarAction_, "colorMapBar"},       {showMarksAction_, "showMarks"},
            {applyIccAction_, "applyIcc"},
            {lowContrastAction_, "lowContrast"},
        };
        QSettings settings(QSettings::IniFormat, QSettings::UserScope, "wiv", "wiv");
        for (const auto& [action, key] : sticky)
        {
            const QString path = QString("view/%1").arg(key);
            connect(action, &QAction::triggered, this, [path](bool on) {
                QSettings s(QSettings::IniFormat, QSettings::UserScope, "wiv", "wiv");
                s.setValue(path, on);
            });
            if (settings.contains(path) && settings.value(path).toBool() != action->isChecked()) action->trigger();
        }
    }

    viewMenu->addSeparator();
    nextImageAction_ = viewMenu->addAction("Next Image", this, &MainWindow::goNextImage);
    nextImageAction_->setShortcuts({QKeySequence("Shift+Up")});
    nextImageAction_->setEnabled(false);
    previousImageAction_ = viewMenu->addAction("Previous Image", this, &MainWindow::goPreviousImage);
    previousImageAction_->setShortcuts({QKeySequence("Shift+Down"), QKeySequence("Backspace")});
    previousImageAction_->setEnabled(false);

    firstImageAction_ = viewMenu->addAction("First Image", this, &MainWindow::goFirstImage);
    firstImageAction_->setShortcut(QKeySequence("Home"));
    lastImageAction_ = viewMenu->addAction("Last Image", this, &MainWindow::goLastImage);
    lastImageAction_->setShortcut(QKeySequence("End"));
    firstImageAction_->setEnabled(false);
    lastImageAction_->setEnabled(false);
    viewMenu->addSeparator();

    // Keyboard pan (Ctrl+arrows) and zoom (Up/Down).
    struct PanKey { const char* text; const char* key; double fx, fy; };
    for (const PanKey& k : {PanKey{"Pan Left", "Ctrl+Left", -0.1, 0.0}, PanKey{"Pan Right", "Ctrl+Right", 0.1, 0.0},
                            PanKey{"Pan Up", "Ctrl+Up", 0.0, -0.1}, PanKey{"Pan Down", "Ctrl+Down", 0.0, 0.1}})
    {
        auto* a = viewMenu->addAction(k.text, viewport_, [this, k]() { viewport_->panByFraction(k.fx, k.fy); });
        a->setShortcut(QKeySequence(k.key));
    }
    auto keyZoomInAction_ = viewMenu->addAction("Key Zoom In", viewport_, &VulkanViewport::zoomIn);
    keyZoomInAction_->setShortcut(QKeySequence("Up"));
    auto keyZoomOutAction_ = viewMenu->addAction("Key Zoom Out", viewport_, &VulkanViewport::zoomOut);
    keyZoomOutAction_->setShortcut(QKeySequence("Down"));
    viewMenu->addSeparator();

    // Pages of a multi-page TIFF, slices of a DICOM/FITS/npy volume and the
    // images of a multi-image .giv all step with these (see
    // VulkanViewport::stepPart()).
    nextPageAction_ = viewMenu->addAction("Next Page", viewport_, &VulkanViewport::nextPage);
    nextPageAction_->setShortcuts({QKeySequence("Alt+Right"), QKeySequence("PgDown")});
    nextPageAction_->setEnabled(false);
    previousPageAction_ = viewMenu->addAction("Previous Page", viewport_, &VulkanViewport::previousPage);
    previousPageAction_->setShortcuts({QKeySequence("Alt+Left"), QKeySequence("PgUp")});
    previousPageAction_->setEnabled(false);

    // GIF / APNG / animated WebP / AVIF sequences (see VulkanViewport::startAnimationIfAny()).
    // Space already steps to the next image, so play/pause lives on the
    // video-player "K"; "," and "." step a frame at a time like they do there.
    viewMenu->addSeparator();
    animPlayAction_ = viewMenu->addAction("Play/Pause Animation", viewport_, &VulkanViewport::toggleAnimationPlay);
    animPlayAction_->setShortcut(QKeySequence("K"));
    animActions_ << animPlayAction_;
    // Space is play/pause while the file is an animation, else next image.
    // A single always-enabled shortcut that dispatches, since two enabled
    // actions on one key would be ambiguous.
    auto* spaceAction = new QAction("Play/Pause Animation or Next Image", this);
    dispatchActions_ << spaceAction;
    spaceAction->setShortcut(QKeySequence("Space"));
    connect(spaceAction, &QAction::triggered, this, [this]() {
        if (viewport_->hasAnimation()) viewport_->toggleAnimationPlay();
        else if (nextImageAction_->isEnabled()) goNextImage();
    });
    addAction(spaceAction);
    // Right/Left step a frame (Shift: 10) while an animation is stopped, else
    // go to the next/previous image. Always-enabled dispatchers, like Space.
    auto arrowAction = [this](const char* text, const char* key, const char* shiftKey, int dir) {
        auto* a = new QAction(text, this);
        dispatchActions_ << a;
        a->setShortcuts({QKeySequence(key), QKeySequence(shiftKey)});
        connect(a, &QAction::triggered, this, [this, dir]() {
            if (viewport_->hasAnimation() && !viewport_->animationPlaying())
                viewport_->stepAnimationFrame(QGuiApplication::keyboardModifiers() & Qt::ShiftModifier ? dir * 10 : dir);
            else if (dir > 0 && nextImageAction_->isEnabled()) goNextImage();
            else if (dir < 0 && previousImageAction_->isEnabled()) goPreviousImage();
        });
        addAction(a);
    };
    arrowAction("Next Frame or Image", "Right", "Shift+Right", +1);
    arrowAction("Previous Frame or Image", "Left", "Shift+Left", -1);
    auto addAnimAction = [this, viewMenu](const QString& text, const char* key, auto&& fn) {
        QAction* a = viewMenu->addAction(text, viewport_, fn);
        a->setShortcut(QKeySequence(key));
        animActions_ << a;
        return a;
    };
    addAnimAction("Stop Animation", "X", &VulkanViewport::stopAnimation);
    addAnimAction("Restart Animation", "Shift+X", &VulkanViewport::restartAnimation);
    addAnimAction("Next Frame", ".", [this]() { viewport_->stepAnimationFrame(+1); });
    addAnimAction("Previous Frame", ",", [this]() { viewport_->stepAnimationFrame(-1); });
    addAnimAction("Forward 10 Frames", ">", [this]() { viewport_->stepAnimationFrame(+10); });
    addAnimAction("Back 10 Frames", "<", [this]() { viewport_->stepAnimationFrame(-10); });
    addAnimAction("Faster Animation", "]", [this]() { viewport_->scaleAnimationSpeed(1.25); });
    addAnimAction("Slower Animation", "[", [this]() { viewport_->scaleAnimationSpeed(0.8); });
    addAnimAction("Normal Animation Speed", "\\", [this]() { viewport_->setAnimationSpeed(1.0); });
    QAction* loopAction = addAnimAction("Loop Animation", "Shift+K", [this](bool on) { viewport_->setAnimationLooping(on); });
    reportToggle(loopAction);
    loopAction->setCheckable(true);
    loopAction->setChecked(viewport_->animationLooping());
    for (QAction* a : animActions_) a->setEnabled(false);


    auto toolsMenu = menuBar()->addMenu("&Tools");
    // Measure Distance, laid out like the reference application's caliper button and mode
    // dropdown: one on/off item (Z) plus an exclusive Diagonal / Horizontal /
    // Vertical choice that is remembered between sessions. Choosing a mode
    // also switches the tool on. The viewport owns the state;
    // measureModeChanged() below keeps the check marks in sync.
    auto* measureMenu = toolsMenu->addMenu("Measure Distance");
    measureEnabledAction_ = measureMenu->addAction("Measure", this, [this]() {
        if (viewport_->measureDistanceEnabled() && viewport_->measureMode() == measureDistanceMode_)
            viewport_->setMeasureEnabled(false);
        else
            viewport_->setMeasureMode(measureDistanceMode_); // also leaves Count Marks
    });
    measureEnabledAction_->setCheckable(true);
    measureEnabledAction_->setShortcut(QKeySequence("Z"));
    measureMenu->addSeparator();

    {
        QSettings settings(QSettings::IniFormat, QSettings::UserScope, "wiv", "wiv");
        const int saved = std::clamp(settings.value("Measure/Mode", 0).toInt(), 0, 2);
        measureDistanceMode_ = static_cast<giv::MeasureMode>(saved);
    }
    auto* modeGroup = new QActionGroup(measureMenu);
    modeGroup->setExclusive(true);
    const char* modeNames[3] = {"Diagonal", "Horizontal", "Vertical"};
    for (int i = 0; i < 3; ++i)
    {
        measureModeActions_[i] = measureMenu->addAction(modeNames[i]);
        measureModeActions_[i]->setCheckable(true);
        measureModeActions_[i]->setChecked(i == static_cast<int>(measureDistanceMode_));
        modeGroup->addAction(measureModeActions_[i]);
        connect(measureModeActions_[i], &QAction::triggered, this,
                [this, i]() { viewport_->setMeasureMode(static_cast<giv::MeasureMode>(i)); });
    }
    countMarksAction_ = toolsMenu->addAction(
        "Count Marks", this, [this]() { viewport_->toggleMeasureMode(giv::MeasureMode::CountMarks); });
    countMarksAction_->setCheckable(true);
    countMarksAction_->setShortcut(QKeySequence("N"));
    connect(viewport_, &VulkanViewport::measureModeChanged, this, [this](bool enabled, int mode) {
        const auto m = static_cast<giv::MeasureMode>(mode);
        const bool isDistance = m != giv::MeasureMode::CountMarks;
        if (isDistance && enabled && m != measureDistanceMode_)
        {
            // Remember the distance mode for next time.
            measureDistanceMode_ = m;
            measureModeActions_[static_cast<int>(m)]->setChecked(true);
            QSettings settings(QSettings::IniFormat, QSettings::UserScope, "wiv", "wiv");
            settings.setValue("Measure/Mode", static_cast<int>(m));
        }
        measureEnabledAction_->setChecked(enabled && isDistance);

        // A transient message in place of the cursor readout, so toggling
        // the tool is acknowledged and its use is spelled out.
        QString text;
        switch (m)
        {
            case giv::MeasureMode::Diagonal: text = "Measure distance (diagonal)"; break;
            case giv::MeasureMode::Horizontal: text = "Measure distance (horizontal)"; break;
            case giv::MeasureMode::Vertical: text = "Measure distance (vertical)"; break;
            case giv::MeasureMode::CountMarks: text = "Count marks"; break;
        }
        if (enabled)
            text += isDistance ? ": drag to measure, drag a jaw or the bar to adjust, Z to stop"
                               : ": drag a rectangle over the marks to count";
        else
            text += " off";
        statusBar()->showMessage(text, 5000);
        countMarksAction_->setChecked(enabled && m == giv::MeasureMode::CountMarks);
    });

    calibrateDock_->toggleViewAction()->setShortcut(QKeySequence("S")); // pixel Size
    docksMenu->addAction(calibrateDock_->toggleViewAction());

    // The contrast and color table docks' toggles; disabled until an image with raw
    // samples is shown (see updateContrastToolsEnabled()).
    contrastAction_ = contrastDock_->toggleViewAction();
    colorTableAction_ = colorTableDock_->toggleViewAction();
    contrastAction_->setShortcut(QKeySequence("C"));
    colorTableAction_->setShortcut(QKeySequence("P")); // Palette
    docksMenu->addAction(contrastAction_);
    docksMenu->addAction(colorTableAction_);
    contrastAction_->setEnabled(false);
    colorTableAction_->setEnabled(false);

    // Every other checkable View item, and the dock toggles, say what they did.
    // (Force Opaque, Measure, Count Marks and Transparency Background already do.)
    for (QAction* a : {menuBarAction_, thumbnailStripAction_, balloonAction_, lowContrastAction_, applyIccAction_, pixelGridAction_, subPixelAction_,
                       horizontalFlipAction_, verticalFlipAction_, verticalZoomLockAction_, showImageAction_, colorMapBarAction_,
                       showMarksAction_, autoFitAction_, rememberViewAction_, autoContrastAction_, autoReloadAction_})
        reportToggle(a);
    for (QAction* a : docksMenu->actions())
        if (a->isCheckable()) reportToggle(a);

    auto editMenu = menuBar()->addMenu("&Edit");
    auto copyAction = editMenu->addAction("&Copy", this, &MainWindow::copyCurrentFile);
    copyAction->setShortcut(QKeySequence("Ctrl+C"));
    auto copyCoordAction = editMenu->addAction("Copy Coordinate && Color", this, &MainWindow::copyCursorInfo);
    copyCoordAction->setShortcut(QKeySequence("Ctrl+Shift+C"));
    auto copyImageAction = editMenu->addAction("Copy View as &Image", this, &MainWindow::copyViewAsImage);
    copyImageAction->setShortcut(QKeySequence("Ctrl+Alt+C"));
    auto pasteAction = editMenu->addAction("&Paste", this, &MainWindow::pasteFromClipboard);
    pasteAction->setShortcut(QKeySequence("Ctrl+V"));
    editMenu->addSeparator();
    editMenu->addAction("Preferences...", this, [this]() {
        spdlog::info("Preferences dialog opened");
        PreferencesDialog dlg(bindableActions_, this);
        connect(&dlg, &PreferencesDialog::backgroundColorChanged, viewport_, &VulkanViewport::setPreferencesBackground);
        connect(&dlg, &PreferencesDialog::marginColorChanged, viewport_, &VulkanViewport::setMarginColor);
        connect(&dlg, &PreferencesDialog::backgroundColorChanged, thumbnailStrip_, &ThumbnailStrip::setBackgroundColor);
        connect(&dlg, &PreferencesDialog::mouseSettingsChanged, viewport_, &VulkanViewport::setMouseSettings);
        connect(&dlg, &PreferencesDialog::navigationViewChanged, this, &MainWindow::applyNavigationView);
        dlg.exec();
        viewport_->setMarginColor(PreferencesDialog::loadMarginColor()); // Cancel drops a previewed change
        viewport_->setTransparencyBackground(viewport_->transparencyBackground()); // the theme may have changed
        applyDockShortcuts();
        updateOpenWithMenu();
        spdlog::info("Preferences dialog closed");
    });

    auto helpMenu = menuBar()->addMenu("&Help");
    helpMenu->addAction("About wiv", this, [this]() {
        showAboutDialog();
    });

    registerBindableActions();
}

// Makes every plain menu action rebindable (Edit > Preferences > Keyboard):
// records the built-in shortcuts as its defaults, then overrides them with
// the user's saved ones. The id is the action text reduced to alphanumerics.
void MainWindow::registerBindableActions()
{
    auto bind = [this](QAction* a, const QString& menuTitle) {
        QString id = a->objectName();
        if (id.isEmpty())
            for (QChar c : a->text())
                if (c.isLetterOrNumber()) id += c;
        if (id.isEmpty()) return;
        a->setObjectName(id);
        a->setProperty("menuTitle", menuTitle);
        QStringList defaults;
        for (const QKeySequence& k : a->shortcuts()) defaults << k.toString(QKeySequence::PortableText);
        a->setProperty("defaultShortcuts", defaults);
        PreferencesDialog::applySavedShortcuts(a);
        bindableActions_.append(a);
    };
    for (QAction* menuAction : menuBar()->actions())
    {
        QMenu* menu = menuAction->menu();
        if (!menu) continue;
        for (QAction* a : menu->actions())
        {
            if (a->isSeparator() || a->menu()) continue;
            bind(a, menuAction->text().remove('&'));
        }
    }
    // Commands that are keys only (Space, Left/Right), so that Preferences lists them too.
    for (QAction* a : dispatchActions_) bind(a, "View");
    // The Open With slots sit in a submenu, which the loop above does not enter.
    for (QAction* a : openWithActions_) bind(a, "File");
    updateOpenWithMenu();
    applyDockShortcuts();
}

// The info dialog is its own window, so the action's shortcut doesn't reach
// it; give it the same keys to toggle itself closed.
void MainWindow::applyDockShortcuts()
{
    for (auto& [dock, shortcut] : dockShortcuts_)
        shortcut->setKeys(dock->toggleViewAction()->shortcuts());
}

void MainWindow::registerDock(QDockWidget* dock, const QString& objectName, Qt::DockWidgetArea area)
{
    dock->setObjectName(objectName);
    addDockWidget(area, dock);
    dock->hide();

    auto* shortcut = new QShortcut(QKeySequence(), dock);
    shortcut->setEnabled(false);
    connect(dock, &QDockWidget::topLevelChanged, shortcut, &QShortcut::setEnabled);
    connect(shortcut, &QShortcut::activated, dock->toggleViewAction(), &QAction::trigger);
    dockShortcuts_.emplace_back(dock, shortcut);
}

void MainWindow::buildInfoDock()
{
    infoPanel_ = new InfoPanel(this);
    infoDock_ = new QDockWidget("Image Info", this);
    infoDock_->setWidget(infoPanel_);
    registerDock(infoDock_, "InfoDock", Qt::RightDockWidgetArea);

    // Zoom/pan and contrast/colormap changes have no signal to hook, so poll
    // while visible; InfoPanel::setInfo() ignores unchanged text.
    infoRefreshTimer_ = new QTimer(this);
    infoRefreshTimer_->setInterval(500);
    connect(infoRefreshTimer_, &QTimer::timeout, this, &MainWindow::refreshInfoPanel);
    connect(infoDock_, &QDockWidget::visibilityChanged, this, [this](bool visible) {
        if (visible)
        {
            infoRefreshTimer_->start();
            refreshInfoPanel();
        }
        else
        {
            infoRefreshTimer_->stop();
        }
    });
}

void MainWindow::buildMarkBrowserDock()
{
    markTreeView_ = new MarkTreeView(viewport_);
    markBrowserDock_ = new QDockWidget("Mark Browser", this);
    markBrowserDock_->setWidget(markTreeView_);
    registerDock(markBrowserDock_, "MarkBrowserDock", Qt::LeftDockWidgetArea);
    // The tree is only kept current while shown (see the sceneLoaded handler),
    // so bring it up to date whenever it appears.
    connect(markBrowserDock_, &QDockWidget::visibilityChanged, this, [this](bool visible) {
        if (visible) markTreeView_->rebuildFromScene();
    });
}

void MainWindow::closeEvent(QCloseEvent* event)
{
    viewport_->saveViewState();
    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "wiv", "wiv");
    settings.setValue("windowState", saveState());
    QMainWindow::closeEvent(event);
}

void MainWindow::showAboutDialog()
{
    QDialog dlg(this);
    dlg.setWindowTitle("About wiv");
    auto* layout = new QVBoxLayout(&dlg);
    layout->setSpacing(8);

    auto addLabel = [&](const QString& text, const QString& style = {}) {
        auto* l = new QLabel(text, &dlg);
        l->setAlignment(Qt::AlignCenter);
        l->setTextFormat(Qt::RichText);
        l->setOpenExternalLinks(true);
        l->setTextInteractionFlags(Qt::TextBrowserInteraction);
        if (!style.isEmpty())
            l->setStyleSheet(style);
        layout->addWidget(l);
    };

    auto* icon = new QLabel(&dlg);
    icon->setAlignment(Qt::AlignCenter);
    icon->setPixmap(renderLogoPixmap(128, dlg.devicePixelRatioF()));
    layout->addWidget(icon);

    addLabel(QString("wiv ") + giv::kVersion, "font-size: 24pt; font-weight: bold;");
    addLabel("The Vulkan giv-format-compatible 2D vector viewer");
    addLabel("Successor to <a href=\"https://github.com/dov/giv\">giv</a> &middot; <a href=\"https://github.com/dov/wiv\">github.com/dov/wiv</a>");
    addLabel(QString("%1 %2").arg(QSysInfo::currentCpuArchitecture(), QSysInfo::prettyProductName()));
    addLabel("Copyright &copy; Dov Grobgeld, 2026");
    addLabel("Licensed under the <a href=\"https://www.gnu.org/licenses/gpl-3.0.html\">GNU GPL, version 3</a>");
    addLabel("Email: <a href=\"mailto:dov.grobgeld@gmail.com\"><code>dov.grobgeld@gmail.com</code></a>");
    addLabel(QString("Commit-Id: ") + giv::kCommitId);
    addLabel(QString("Commit-Date: ") + giv::kCommitDate);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok, &dlg);
    connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    layout->addWidget(buttons);
    dlg.exec();
}

void MainWindow::buildStatusBar()
{
    infoLabel_ = new QLabel(this);
    infoLabel_->setAlignment(Qt::AlignCenter);
    // giv packs this label full-width below the canvas (gtk_box_pack_start
    // into a GtkVBox), so its text sits centered under the window rather
    // than tucked in a corner - addWidget() with a stretch factor mirrors
    // that, unlike addPermanentWidget() which hugs the right edge.
    statusBar()->addWidget(infoLabel_, 1);
}

void MainWindow::openFiles()
{
    spdlog::info("User invoked File > Open...");
    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "wiv", "wiv");
    // Default to the process's current directory the first time this dialog
    // ever opens (no "lastOpenDir" recorded yet), rather than whatever
    // QFileDialog itself would otherwise default to.
    QString lastDir = settings.value("lastOpenDir", QDir::currentPath()).toString();

    OpenFileDialog dlg(this, &settings);
    dlg.setDirectory(lastDir);
    if (dlg.exec() != QDialog::Accepted)
    {
        spdlog::info("Open dialog cancelled");
        return;
    }

    QStringList files = dlg.selectedFiles();
    if (files.isEmpty()) return;

    settings.setValue("lastOpenDir", QFileInfo(files.first()).absolutePath());

    std::vector<std::string> paths;
    for (const auto& f : files) paths.push_back(f.toStdString());
    browseList_.clear();
    loadFilesInternal(paths);

    for (const auto& f : files) addRecentFile(f);
}

void MainWindow::startWithoutFile()
{
    switch (PreferencesDialog::loadStartupAction())
    {
    case PreferencesDialog::StartupAction::OpenLast: {
        QSettings settings(QSettings::IniFormat, QSettings::UserScope, "wiv", "wiv");
        const QStringList recent = settings.value("recentFiles").toStringList();
        // A last file that is gone (moved, drive not mounted) leaves an empty window.
        if (!recent.isEmpty() && QFileInfo::exists(recent.first()))
        {
            spdlog::info("Reopening the last file: {}", recent.first().toStdString());
            loadFiles({recent.first().toStdString()});
        }
        break;
    }
    case PreferencesDialog::StartupAction::OpenDialog:
        QTimer::singleShot(0, this, &MainWindow::openFiles);
        break;
    case PreferencesDialog::StartupAction::Nothing:
        break;
    }
}

void MainWindow::loadFiles(const std::vector<std::string>& paths)
{
    // Directories expand to their giv-compatible files (sorted). More than
    // one resulting file is browsed one at a time via Next/Previous Image
    // (like images) rather than merged into a single scene.
    QStringList expanded;
    for (const auto& p : paths)
    {
        QFileInfo info(QString::fromStdString(p));
        if (info.isDir())
        {
            for (const auto& entry : QDir(info.absoluteFilePath()).entryInfoList(QDir::Files, QDir::Name | QDir::IgnoreCase))
                if (isGivCompatibleFile(entry.absoluteFilePath())) expanded << entry.absoluteFilePath();
        }
        else
        {
            expanded << QString::fromStdString(p);
        }
    }
    if (expanded.isEmpty())
    {
        spdlog::warn("No giv-compatible files found in the given path(s)");
        return;
    }

    {
        QSettings settings(QSettings::IniFormat, QSettings::UserScope, "wiv", "wiv");
        OpenFileDialog::recordRecentDirectory(settings, QFileInfo(expanded.first()).absolutePath());
    }

    browseList_.clear();
    if (expanded.size() > 1)
    {
        for (auto& f : expanded) f = QFileInfo(f).absoluteFilePath();
        browseList_ = expanded;
        loadFilesInternal({expanded.first().toStdString()});
        addRecentFile(expanded.first());
        return;
    }
    loadFilesInternal({expanded.first().toStdString()});
    addRecentFile(expanded.first());
}

// The Save Options dialog shown after File > Export picks a file: only the options that apply to
// the format (quality, compression, ...), remembered between runs. Formats with no options skip it.
static bool askExportOptions(QWidget* parent, ExportFormat format, ExportOptions& options)
{
    const ExportOptionSupport support = exportOptionSupport(format);
    if (!support.any()) return true;

    QSettings s(QSettings::IniFormat, QSettings::UserScope, "wiv", "wiv");
    s.beginGroup("exportOptions");
    QDialog dialog(parent);
    dialog.setWindowTitle("Save Options");
    auto* form = new QFormLayout();
    QSlider* quality = nullptr;
    QLabel* qualityLabel = nullptr;
    QCheckBox *lossless = nullptr, *progressive = nullptr;
    QComboBox *pngLevel = nullptr, *tiffComp = nullptr;
    if (support.quality)
    {
        quality = new QSlider(Qt::Horizontal);
        quality->setRange(1, 100);
        quality->setValue(s.value(format == ExportFormat::Jpeg ? "jpegQuality" : "webpQuality", 90).toInt());
        qualityLabel = new QLabel(QString::number(quality->value()));
        qualityLabel->setMinimumWidth(qualityLabel->fontMetrics().horizontalAdvance("100"));
        QObject::connect(quality, &QSlider::valueChanged, qualityLabel, [qualityLabel](int v) { qualityLabel->setText(QString::number(v)); });
        auto* row = new QHBoxLayout();
        row->addWidget(quality, 1);
        row->addWidget(qualityLabel);
        form->addRow("Quality:", row);
    }
    if (support.lossless)
    {
        lossless = new QCheckBox("Lossless");
        lossless->setChecked(s.value("webpLossless", false).toBool());
        form->addRow(QString(), lossless);
        QObject::connect(lossless, &QCheckBox::toggled, quality, [quality](bool on) { quality->setEnabled(!on); });
        quality->setEnabled(!lossless->isChecked());
    }
    if (support.progressive)
    {
        progressive = new QCheckBox("Progressive");
        progressive->setChecked(s.value("jpegProgressive", false).toBool());
        form->addRow(QString(), progressive);
    }
    if (support.pngCompression)
    {
        pngLevel = new QComboBox();
        pngLevel->addItem("None (fastest)", 0);
        pngLevel->addItem("Fast", 1);
        pngLevel->addItem("Normal", 6);
        pngLevel->addItem("Best (smallest)", 9);
        pngLevel->setCurrentIndex(std::max(0, pngLevel->findData(s.value("pngCompression", 6).toInt())));
        form->addRow("Compression:", pngLevel);
    }
    if (support.tiffCompression)
    {
        tiffComp = new QComboBox();
        tiffComp->addItem("None", 0);
        tiffComp->addItem("LZW", 1);
        tiffComp->setCurrentIndex(std::max(0, tiffComp->findData(s.value("tiffCompression", 1).toInt())));
        form->addRow("Compression:", tiffComp);
    }
    auto* layout = new QVBoxLayout(&dialog);
    layout->addLayout(form);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);
    dialog.setMinimumWidth(320);
    if (dialog.exec() != QDialog::Accepted) return false;

    if (quality)
    {
        options.quality = quality->value();
        s.setValue(format == ExportFormat::Jpeg ? "jpegQuality" : "webpQuality", options.quality);
    }
    if (lossless)
    {
        options.lossless = lossless->isChecked();
        s.setValue("webpLossless", options.lossless);
    }
    if (progressive)
    {
        options.progressive = progressive->isChecked();
        s.setValue("jpegProgressive", options.progressive);
    }
    if (pngLevel)
    {
        options.pngCompression = pngLevel->currentData().toInt();
        s.setValue("pngCompression", options.pngCompression);
    }
    if (tiffComp)
    {
        options.tiffCompression = tiffComp->currentData().toInt();
        s.setValue("tiffCompression", options.tiffCompression);
    }
    return true;
}

void MainWindow::exportImage()
{
    spdlog::info("User invoked File > Export...");

    // Default: the viewed area, as on screen, at the size of the view.
    QSize size = viewport_->visibleSizePx();
    VulkanViewport::ExportView view;
    view.kind = VulkanViewport::ExportView::Kind::Current;

    // With an image displayed (opened directly or via a $image directive) the
    // viewed area can also be saved with one pixel per image pixel, or the
    // entire image can be saved uncropped.
    constexpr int kMaxExportSide = 16384; // what VulkanViewport::exportImage() accepts
    auto fits = [&](double w, double h) { return w >= 1 && h >= 1 && w <= kMaxExportSide && h <= kMaxExportSide; };
    const auto imageSize = viewport_->currentImageSize();
    if (imageSize)
    {
        double scaleX, scaleY, centerX, centerY;
        viewport_->getTransformation(scaleX, scaleY, centerX, centerY);
        // The viewed area in image pixels (world units are image pixels).
        const double viewW = size.width() / scaleX, viewH = size.height() / scaleY;
        const QSize viewedNative(static_cast<int>(std::lround(viewW)), static_cast<int>(std::lround(viewH)));
        const bool offerViewedNative = fits(viewW, viewH) && viewedNative != size;
        const bool offerEntire = fits(imageSize->first, imageSize->second);
        const QSize entire(static_cast<int>(std::lround(imageSize->first)), static_cast<int>(std::lround(imageSize->second)));

        if (offerViewedNative || offerEntire)
        {
            // "\u00d7" is the multiplication sign.
            auto dims = [](const QSize& s) { return QString("%1\u00d7%2").arg(s.width()).arg(s.height()); };
            enum Choice { Viewed, ViewedNative, Entire };
            struct Option { Choice choice; QString title, detail; };
            std::vector<Option> options;
            options.push_back({Viewed, "Viewed area",
                               QString("What the window shows now, at screen resolution (%1)").arg(dims(size))});
            if (offerViewedNative)
                options.push_back({ViewedNative, "Viewed area at image resolution",
                                   QString("The same area with one pixel per image pixel (%1)").arg(dims(viewedNative))});
            if (offerEntire)
                options.push_back({Entire, "Entire image",
                                   QString("The whole image, not cropped, at its own size (%1)").arg(dims(entire))});

            QSettings exportSettings(QSettings::IniFormat, QSettings::UserScope, "wiv", "wiv");
            const int lastChoice = exportSettings.value("exportChoice", int(Viewed)).toInt();

            QDialog dialog(this);
            dialog.setWindowTitle("Export Image");
            // Wrapping labels report a tiny preferred width, so say how wide the dialog should be.
            dialog.setMinimumWidth(dialog.fontMetrics().horizontalAdvance(QString(60, QChar('x'))));
            auto* layout = new QVBoxLayout(&dialog);
            layout->addWidget(new QLabel("What do you want to save?"));
            layout->addSpacing(6);
            std::vector<QRadioButton*> radios;
            for (const Option& o : options)
            {
                auto* radio = new QRadioButton(o.title);
                QFont f = radio->font();
                f.setBold(true);
                radio->setFont(f);
                auto* detail = new QLabel(o.detail);
                detail->setWordWrap(true);
                // Subdued but readable: halfway between the text and the background colour
                // (the palette's disabled colour is nearly invisible in some themes).
                QPalette pal = detail->palette();
                const QColor fg = pal.color(QPalette::WindowText), bg = pal.color(QPalette::Window);
                pal.setColor(QPalette::WindowText, QColor((fg.red() + bg.red()) / 2, (fg.green() + bg.green()) / 2,
                                                          (fg.blue() + bg.blue()) / 2));
                detail->setPalette(pal);
                detail->setContentsMargins(radio->style()->pixelMetric(QStyle::PM_ExclusiveIndicatorWidth) + 8, 0, 0, 6);
                layout->addWidget(radio);
                layout->addWidget(detail);
                radios.push_back(radio);
            }
            // The last choice if it is still offered, else the viewed area.
            QRadioButton* initial = radios.front();
            for (size_t i = 0; i < options.size(); ++i)
                if (options[i].choice == lastChoice) initial = radios[i];
            initial->setChecked(true);
            auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
            connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
            connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
            layout->addWidget(buttons);

            if (dialog.exec() != QDialog::Accepted) return; // cancelled
            Choice choice = Viewed;
            for (size_t i = 0; i < options.size(); ++i)
                if (radios[i]->isChecked()) choice = options[i].choice;
            exportSettings.setValue("exportChoice", int(choice));

            if (choice == ViewedNative)
            {
                // The same view, rendered at 1 pixel per world unit.
                view.kind = VulkanViewport::ExportView::Kind::Explicit;
                view.scale = 1.0;
                view.centerX = centerX;
                view.centerY = centerY;
                size = viewedNative;
            }
            else if (choice == Entire)
            {
                // 1 pixel per world unit, centered on the image (the camera's world is Y-up).
                view.kind = VulkanViewport::ExportView::Kind::Explicit;
                view.scale = 1.0;
                view.centerX = imageSize->first * 0.5;
                view.centerY = -imageSize->second * 0.5;
                size = entire;
            }
        }
    }

    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "wiv", "wiv");
    QString lastDir = settings.value("lastExportDir", QDir::currentPath()).toString();
    QString suggested = QDir(lastDir).filePath(QFileInfo(loadedBaseName_.section(", ", 0, 0)).completeBaseName() + ".png");
    QString path = QFileDialog::getSaveFileName(this, "Export Image", suggested,
                                                "Images (*.png *.jpg *.jpeg *.bmp *.tif *.tiff *.webp *.qoi)");
    if (path.isEmpty()) return;
    if (QFileInfo(path).suffix().isEmpty()) path += ".png";
    settings.setValue("lastExportDir", QFileInfo(path).absolutePath());

    ExportOptions options;
    if (!askExportOptions(this, exportFormatFromPath(path), options)) return; // cancelled

    QString error;
    if (!viewport_->exportImage(path, size.width(), size.height(), view, &error, options))
        QMessageBox::critical(this, "Export", QString("Could not export the image: %1").arg(error));
}

// File > Save Raw Data...: a file chooser followed by an
// options dialog that only asks what applies (here: which slices of a volume).
void MainWindow::saveRawData()
{
    spdlog::info("User invoked File > Save Raw Data...");
    const giv::LoadedImage* img = viewport_->currentImage();
    if (!img || !giv::hasRawSamples(*img))
    {
        QMessageBox::information(this, "Save Raw Data",
                                 "This image has no raw sample data (colour images only have their 8-bit rendering). "
                                 "Use File > Export to save the rendered view.");
        return;
    }

    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "wiv", "wiv");
    const QString lastDir = settings.value("lastRawSaveDir", QDir::currentPath()).toString();
    const QString lastFormat = settings.value("lastRawSaveFormat", "tif").toString();
    const QString base = QFileInfo(loadedBaseName_.section(", ", 0, 0)).completeBaseName();
    const QString tiffFilter = "TIFF (*.tif *.tiff)", npyFilter = "NumPy array (*.npy)";
    QString selectedFilter = lastFormat == "npy" ? npyFilter : tiffFilter;
    QString path = QFileDialog::getSaveFileName(this, "Save Raw Data", QDir(lastDir).filePath(base + "." + lastFormat),
                                                tiffFilter + ";;" + npyFilter, &selectedFilter);
    if (path.isEmpty()) return;

    giv::RawSaveOptions options;
    if (!giv::rawFormatFromPath(path.toStdString(), options.format))
    {
        // No (or an unknown) suffix: take the format from the chosen filter.
        options.format = selectedFilter == npyFilter ? giv::RawFormat::Npy : giv::RawFormat::Tiff;
        path += options.format == giv::RawFormat::Npy ? ".npy" : ".tif";
    }

    options.slice = viewport_->currentSlice();
    if (img->depth > 1)
    {
        QDialog dialog(this);
        dialog.setWindowTitle("Save Raw Data");
        auto* layout = new QVBoxLayout(&dialog);
        auto* current = new QRadioButton(QString("Current slice (%1 of %2)").arg(options.slice + 1).arg(img->depth));
        auto* all = new QRadioButton(options.format == giv::RawFormat::Tiff
                                         ? QString("All %1 slices (as pages)").arg(img->depth)
                                         : QString("All %1 slices (one 3D array)").arg(img->depth));
        (settings.value("lastRawSaveAllSlices", false).toBool() ? all : current)->setChecked(true);
        layout->addWidget(current);
        layout->addWidget(all);
        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel);
        connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
        connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        layout->addWidget(buttons);
        if (dialog.exec() != QDialog::Accepted) return;
        options.allSlices = all->isChecked();
        settings.setValue("lastRawSaveAllSlices", options.allSlices);
    }
    settings.setValue("lastRawSaveDir", QFileInfo(path).absolutePath());
    settings.setValue("lastRawSaveFormat", options.format == giv::RawFormat::Npy ? "npy" : "tif");

    QApplication::setOverrideCursor(Qt::WaitCursor);
    std::string error;
    const bool ok = giv::writeRawImage(path.toStdString(), *img, options, &error);
    QApplication::restoreOverrideCursor();
    if (!ok)
        QMessageBox::critical(this, "Save Raw Data", QString("Could not save the raw data: %1").arg(QString::fromStdString(error)));
    else
        statusBar()->showMessage("Saved raw data: " + QFileInfo(path).fileName(), 5000);
}

void MainWindow::loadFilesJoined(const std::vector<std::string>& paths)
{
    if (paths.empty()) return;
    browseList_.clear();
    loadFilesInternal(paths);
    for (const auto& p : paths) addRecentFile(QString::fromStdString(p));
}

void MainWindow::enableAutoReload()
{
    autoReloadAction_->setChecked(true);
    setAutoReload(true);
}

void MainWindow::showEvent(QShowEvent* event)
{
    QMainWindow::showEvent(event);
    if (!firstShow_) return;
    firstShow_ = false;
    if (toggleCaptureEnabled())
    {
        spdlog::info("[trace] first show");
        startToggleCapture(reinterpret_cast<void*>(winId()), "startup", 1500);
    }

#ifdef _WIN32
    // Custom OLE drop target (no "Copy" label); see WinDropTarget.h.
    const auto onDrop = [this](QStringList files) {
        std::vector<std::string> paths;
        for (const QString& f : files) paths.push_back(f.toStdString());
        loadFiles(paths);
    };
    installFileDropTarget(this, onDrop);
    // The embedded Vulkan window (and its container) are native child windows with a drop target of Qt's own
    // that refuses files: replace it, or dropping onto the image is refused.
    installFileDropTargetOnChildren(this, onDrop);
#endif

    // The very first fit computed at load time (VulkanViewport::
    // rebuildSceneGraph()'s isInitialLoad path, since loadFiles() is called
    // before show() - see main.cpp) is only ever a rough placeholder: the
    // embedded Vulkan window's true on-screen size isn't reliably known until
    // the window has actually been shown/laid out. Queued rather than called
    // directly - showEvent() itself still fires before that layout has fully
    // settled - so this runs once the event loop regains control; then
    // ensureExtentSettled() (see its doc comment) waits for the window's real
    // size to actually be reflected before fitToWindow() runs - the exact
    // same fitToWindow() the "Fit to Window" menu action calls, so a
    // subsequent manual Fit to Window is then a no-op.
    QMetaObject::invokeMethod(
        viewport_,
        [this]() {
            viewport_->ensureExtentSettled();
            if (startupZoom_ || startupActualPixels_)
            {
                // Like giv, an explicit startup view also turns off auto fit.
                viewport_->setAutoFit(false);
                autoFitAction_->setChecked(false);
            }
            if (startupZoom_)
            {
                viewport_->setTransformation(startupZoomValues_[0], startupZoomValues_[0], startupZoomValues_[1],
                                              startupZoomValues_[2]);
            }
            else if (startupActualPixels_)
                viewport_->zoomActualPixels();
            else if (!viewport_->viewIsUserSet())
                viewport_->fitToWindow(); // else keep the remembered view that was restored at load

            if (!startupExportPath_.isEmpty())
            {
                VulkanViewport::ExportView exportView;
                if (startupZoom_)
                {
                    exportView.kind = VulkanViewport::ExportView::Kind::Explicit;
                    exportView.scale = startupZoomValues_[0];
                    exportView.centerX = startupZoomValues_[1];
                    exportView.centerY = startupZoomValues_[2];
                }
                else if (startupActualPixels_)
                    exportView.kind = VulkanViewport::ExportView::Kind::ActualPixels;
                QString error;
                bool ok = viewport_->exportImage(startupExportPath_, startupExportSize_.width(),
                                                  startupExportSize_.height(), exportView, &error);
                if (!ok) std::fprintf(stderr, "Export failed: %s\n", qPrintable(error));
                QCoreApplication::exit(ok ? 0 : 1);
            }
        },
        Qt::QueuedConnection);
}

void MainWindow::loadFilesInternal(const std::vector<std::string>& paths)
{
    const auto perfStart = std::chrono::steady_clock::now();
    {
        QStringList list;
        for (const auto& p : paths) list << QString::fromStdString(p);
        spdlog::info("Loading {} file(s): {}", paths.size(), list.join(", ").toStdString());
    }
    // Set before calling viewport_->loadFiles() below, not after: that call
    // emits imageChanged synchronously (see VulkanViewport::loadFiles()),
    // and its handler (in the constructor) reads loadedBaseName_ for the
    // no-$image-references title/status text - it needs to already be
    // current by then, not the previous load's value.
    QStringList baseNames;
    for (const auto& p : paths) baseNames << QFileInfo(QString::fromStdString(p)).fileName();
    loadedBaseName_ = baseNames.join(", ");
    loadedPaths_.clear();
    for (const auto& p : paths) loadedPaths_ << QFileInfo(QString::fromStdString(p)).absoluteFilePath();
    const bool stepping = std::exchange(navigationStep_, false);
    updateDirectoryFileList(paths);
    // Not a step through the folder (startup, File > Open, drop, reload): get the
    // neighbours' previews decoding on the workers right now, in parallel with
    // this thread decoding and showing the file itself below, instead of after.
    if (!stepping) prefetchNeighbours();

    QString error;
    if (!viewport_->loadFiles(paths, &error))
    {
        spdlog::error("Failed to load file(s): {}", error.toStdString());
        // QMessageBox::critical(parent, ...)'s own centering-over-parent
        // logic isn't reliable under every window manager (observed: FVWM
        // placed it well off-center) - position it explicitly instead of
        // trusting that.
        //
        // This can run for a command-line file (main.cpp calls
        // window.loadFiles() right after window.show(), before app.exec()
        // has processed a single event), in which case frameGeometry() below
        // would still reflect this window's pre-placement default (window
        // manager placement is asynchronous - a ConfigureNotify that hasn't
        // arrived yet) rather than where it actually ends up on screen. Pump
        // events briefly first so that has a chance to arrive - the same
        // class of lag VulkanViewport::ensureExtentSettled() waits out, but
        // with no equivalent "is it done yet" signal to poll for here, so
        // this is just a fixed, short, best-effort wait.
        for (int i = 0; i < 20; ++i)
        {
            QApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
            QThread::msleep(5);
        }

        QMessageBox box(QMessageBox::Critical, "wiv", QString("Failed to load file(s):\n%1").arg(error), QMessageBox::Ok, this);
        box.adjustSize();
        // move() *after* show() rather than before: some window managers
        // apply their own initial-placement policy at map time regardless of
        // any position set beforehand, but still honor an explicit move
        // request against an already-mapped window.
        box.show();
        // frameGeometry() (not rect()/geometry()) on both sides: move()
        // positions a top-level widget's frame (including window-manager
        // decorations), but rect()'s size is the client area only, which
        // otherwise under-counts the dialog's own title bar and skews the
        // result off-center by about half of it.
        box.move(frameGeometry().center() - QPoint(box.frameGeometry().width() / 2, box.frameGeometry().height() / 2));
        box.exec();
        return;
    }
    lastPaths_ = paths;
    balloonAction_->setChecked(false);
    measureEnabledAction_->setChecked(false);
    countMarksAction_->setChecked(false);
    spdlog::info("Loaded {} file(s) successfully", paths.size());
    const auto perfLoaded = std::chrono::steady_clock::now();
    updateThumbnailStrip();
    // Stepping waits for a pause before decoding full images (they would be
    // wasted on files flying past); anything else has no reason to wait.
    if (stepping) prefetchNeighbours();
    else runPrefetch();
    const auto perfEnd = std::chrono::steady_clock::now();
    spdlog::info("[perf] step: load {:.1f} ms, thumbnail strip + prefetch bookkeeping {:.1f} ms, key age {} ms",
                 std::chrono::duration<double, std::milli>(perfLoaded - perfStart).count(),
                 std::chrono::duration<double, std::milli>(perfEnd - perfLoaded).count(), lastKeyAgeMs_);
}

// The row of buttons over the thumbnail strip: previous / fit / next, then
// full screen and actual pixels. Previous/next mirror their actions' enabled state.
void MainWindow::buildNavigationBar()
{
    auto* awesome = new fa::QtAwesome(this);
    awesome->initFontAwesome();
    // Icons are drawn in the palette's button text colour; track() records how
    // to redraw one so a palette change (light/dark switch) can re-tint it.
    auto makeIcon = [this, awesome](int glyph) {
        QVariantMap opts;
        const QColor color = palette().color(QPalette::ButtonText);
        opts.insert("color", color);
        opts.insert("color-active", color);
        opts.insert("color-disabled", color.darker(250));
        return awesome->icon(fa::fa_solid, glyph, opts);
    };
    auto track = [this, makeIcon](QAbstractButton* b, int glyph) {
        iconRefreshers_.push_back([b, glyph, makeIcon]() { b->setIcon(makeIcon(glyph)); });
    };

    auto makeButton = [&](const QIcon& icon, const QString& text, const QString& tip) {
        auto* b = new QToolButton(bottomBar_);
        b->setAutoRaise(true);
        b->setToolTip(tip);
        b->setFocusPolicy(Qt::NoFocus);
        b->setMinimumWidth(34);
        if (icon.isNull()) b->setText(text); else b->setIcon(icon);
        navButtonRow_->addWidget(b);
        return b;
    };
    auto icon = makeIcon;

    navButtonRow_->addStretch(1);
    auto* prev = makeButton(icon(fa::fa_chevron_left), {}, "Previous image");
    track(prev, fa::fa_chevron_left);
    auto* fit = makeButton(icon(fa::fa_expand), {}, "Fit to window");
    track(fit, fa::fa_expand);
    auto* next = makeButton(icon(fa::fa_chevron_right), {}, "Next image");
    track(next, fa::fa_chevron_right);
    navButtonRow_->addSpacing(14);
    auto* full = makeButton(icon(fa::fa_up_right_and_down_left_from_center), {}, "Full screen");
    track(full, fa::fa_up_right_and_down_left_from_center);
    auto* actual = makeButton(QIcon(), "1:1", "Actual pixels");

    // Thumbnail size: magnifier buttons in a column right of the strip,
    // disabled at the size limits.
    auto addZoomButton = [&](int glyph, const QString& tip, QAction* action) {
        auto* b = new QToolButton(bottomBar_);
        b->setAutoRaise(true);
        b->setFocusPolicy(Qt::NoFocus);
        b->setIcon(icon(glyph));
        track(b, glyph);
        // The action's shortcut is rebindable, so read it rather than hardcode it.
        auto updateTip = [b, tip, action]() {
            const QString key = action->shortcut().toString(QKeySequence::NativeText);
            b->setToolTip(tip + (key.isEmpty() ? QString() : " (" + key + ")") +
                          "\nCtrl+wheel over the thumbnails does the same");
        };
        updateTip();
        connect(action, &QAction::changed, b, updateTip);
        thumbZoomColumn_->addWidget(b);
        connect(b, &QToolButton::clicked, action, &QAction::trigger);
        return b;
    };
    auto* thumbLarger = addZoomButton(fa::fa_magnifying_glass_plus, "Larger thumbnails", thumbLargerAction_);
    auto* thumbSmaller = addZoomButton(fa::fa_magnifying_glass_minus, "Smaller thumbnails", thumbSmallerAction_);
    {
        auto* refresh = new QToolButton(bottomBar_);
        refresh->setAutoRaise(true);
        refresh->setFocusPolicy(Qt::NoFocus);
        refresh->setIcon(icon(fa::fa_arrows_rotate));
        track(refresh, fa::fa_arrows_rotate);
        refresh->setToolTip("Refresh the thumbnails\nRescans the folder for added, removed and changed files");
        thumbZoomColumn_->addWidget(refresh);
        connect(refresh, &QToolButton::clicked, this, &MainWindow::refreshThumbnails);
    }
    thumbZoomColumn_->addStretch(1);
    auto updateThumbZoom = [this, thumbLarger, thumbSmaller](int size) {
        thumbLarger->setEnabled(size < ThumbnailStrip::kMaxThumbSize);
        thumbSmaller->setEnabled(size > ThumbnailStrip::kMinThumbSize);
        thumbLargerAction_->setEnabled(size < ThumbnailStrip::kMaxThumbSize);
        thumbSmallerAction_->setEnabled(size > ThumbnailStrip::kMinThumbSize);
    };
    connect(thumbnailStrip_, &ThumbnailStrip::thumbSizeChanged, this, updateThumbZoom);
    updateThumbZoom(thumbnailStrip_->thumbSize());

    // Animation controls: shown only while the current file is an animation.
    animBar_ = new QWidget(bottomBar_);
    auto* animRow = new QHBoxLayout(animBar_);
    animRow->setContentsMargins(0, 0, 0, 0);
    auto* divider = new QFrame(animBar_);
    divider->setFrameShape(QFrame::VLine);
    divider->setFrameShadow(QFrame::Sunken);
    animRow->addWidget(divider);
    auto makeAnimButton = [&](const QIcon& ic, const QString& tip) {
        auto* b = new QToolButton(animBar_);
        b->setAutoRaise(true);
        b->setToolTip(tip);
        b->setFocusPolicy(Qt::NoFocus);
        b->setMinimumWidth(34);
        b->setIcon(ic);
        animRow->addWidget(b);
        return b;
    };
    playIcon_ = icon(fa::fa_play);
    pauseIcon_ = icon(fa::fa_pause);
    auto* rewind = makeAnimButton(icon(fa::fa_backward_step), "Rewind to the first frame");
    track(rewind, fa::fa_backward_step);
    auto* stepBack = makeAnimButton(icon(fa::fa_caret_left), "Previous frame (Shift: 10 frames back)");
    track(stepBack, fa::fa_caret_left);
    animPlayButton_ = makeAnimButton(playIcon_, "Play / pause");
    iconRefreshers_.push_back([this, makeIcon]() {
        playIcon_ = makeIcon(fa::fa_play);
        pauseIcon_ = makeIcon(fa::fa_pause);
        animPlayButton_->setIcon(viewport_->animationPlaying() ? pauseIcon_ : playIcon_);
    });
    auto* stepFwd = makeAnimButton(icon(fa::fa_caret_right), "Next frame (Shift: 10 frames forward)");
    track(stepFwd, fa::fa_caret_right);
    auto* stop = makeAnimButton(icon(fa::fa_stop), "Stop (back to the first frame)");
    track(stop, fa::fa_stop);
    // A click on the groove jumps there (like a video scrubber) instead of paging by one step.
    struct JumpStyle : QProxyStyle
    {
        using QProxyStyle::QProxyStyle;
        int styleHint(StyleHint hint, const QStyleOption* opt, const QWidget* w, QStyleHintReturn* ret) const override
        {
            return hint == SH_Slider_AbsoluteSetButtons ? int(Qt::LeftButton) : QProxyStyle::styleHint(hint, opt, w, ret);
        }
    };
    animSlider_ = new QSlider(Qt::Horizontal, animBar_);
    animSlider_->setStyle(new JumpStyle(animSlider_->style()->name()));
    animSlider_->setFocusPolicy(Qt::NoFocus);
    animSlider_->setMinimumWidth(160);
    animSlider_->setMaximumWidth(360);
    animSlider_->setToolTip("Frame");
    animRow->addWidget(animSlider_);
    animFrameLabel_ = new QLabel(animBar_);
    animFrameLabel_->setMinimumWidth(70);
    animRow->addWidget(animFrameLabel_);
    navButtonRow_->addSpacing(8);
    navButtonRow_->addWidget(animBar_);
    animBar_->hide();
    connect(rewind, &QToolButton::clicked, viewport_, &VulkanViewport::rewindAnimation);
    connect(animPlayButton_, &QToolButton::clicked, viewport_, &VulkanViewport::toggleAnimationPlay);
    auto stepBy = [this](int dir) {
        viewport_->stepAnimationFrame(QGuiApplication::keyboardModifiers() & Qt::ShiftModifier ? dir * 10 : dir);
    };
    connect(stepBack, &QToolButton::clicked, this, [stepBy]() { stepBy(-1); });
    connect(stepFwd, &QToolButton::clicked, this, [stepBy]() { stepBy(+1); });
    connect(stop, &QToolButton::clicked, viewport_, &VulkanViewport::stopAnimation);
    // Dragging pauses and shows that frame; programmatic updates (playback)
    // use a signal blocker so they don't count as a seek.
    connect(animSlider_, &QSlider::valueChanged, viewport_, &VulkanViewport::seekAnimationFrame);
    navButtonRow_->addStretch(1);

    connect(prev, &QToolButton::clicked, previousImageAction_, &QAction::trigger);
    connect(next, &QToolButton::clicked, nextImageAction_, &QAction::trigger);
    connect(fit, &QToolButton::clicked, viewport_, &VulkanViewport::fitToWindowAnimated);
    connect(full, &QToolButton::clicked, this, &MainWindow::toggleFullScreen);
    connect(actual, &QToolButton::clicked, viewport_, &VulkanViewport::zoomActualPixels);
    auto syncEnabled = [=, this]() {
        prev->setEnabled(previousImageAction_->isEnabled());
        next->setEnabled(nextImageAction_->isEnabled());
    };
    connect(previousImageAction_, &QAction::changed, prev, syncEnabled);
    connect(nextImageAction_, &QAction::changed, next, syncEnabled);
    syncEnabled();
}

void MainWindow::refreshThumbnails()
{
    spdlog::info("User invoked thumbnail refresh");
    const QString current = directoryFileIndex_ >= 0 && directoryFileIndex_ < directoryFiles_.size()
                                ? directoryFiles_[directoryFileIndex_]
                                : QString();
    if (!browseList_.isEmpty())
    {
        // An explicit list (Open dialog selection): keep it, minus files that are gone.
        browseList_.erase(std::remove_if(browseList_.begin(), browseList_.end(),
                                         [](const QString& f) { return !QFileInfo::exists(f); }),
                          browseList_.end());
        directoryFiles_ = browseList_;
    }
    else if (!current.isEmpty())
    {
        QStringList files;
        const QDir dir = QFileInfo(current).absoluteDir();
        for (const auto& entry : dir.entryInfoList(QDir::Files, QDir::Name | QDir::IgnoreCase))
            if (isGivCompatibleFile(entry.absoluteFilePath())) files << entry.absoluteFilePath();
        directoryFiles_ = files;
    }
    directoryFileIndex_ = directoryFiles_.indexOf(current);
    thumbnailStrip_->invalidate();
    updateThumbnailStrip();
    updateNavigationActionsEnabled();
}

void MainWindow::updateThumbnailStrip()
{
    if (!bottomBar_->isVisible()) return;
    thumbnailStrip_->setFiles(directoryFiles_, directoryFileIndex_);
}

// loadFilesInternal() for stepping to another file of the directory.
void MainWindow::loadNavigationStep(const std::vector<std::string>& paths)
{
    navigationStep_ = true;
    statusBar()->clearMessage();
    loadFilesInternal(paths);
    // A scene that holds several images announces its own image change while
    // loading (see the imageChanged handler); a file with none of its own -
    // an SVG or .giv, or a plain raster stepped to in the folder - doesn't,
    // so say which one is now showing, with its place in the folder.
    if (lastPaths_ == paths && statusBar()->currentMessage().isEmpty() && !paths.empty())
    {
        const QString name = QFileInfo(QString::fromStdString(paths.front())).fileName();
        QString msg = directoryFiles_.size() > 1 && directoryFileIndex_ >= 0
                          ? QString("Image changed to %1 (%2/%3)").arg(name).arg(directoryFileIndex_ + 1).arg(directoryFiles_.size())
                          : QString("Image changed to %1").arg(name);
        if (!lastPageText_.isEmpty()) msg += "  " + lastPageText_;
        if (!lastSliceText_.isEmpty()) msg += "  " + lastSliceText_;
        statusBar()->showMessage(msg, 3000);
    }
}

void MainWindow::goToDirectoryIndex(int index)
{
    if (index < 0 || index >= directoryFiles_.size() || index == directoryFileIndex_) return;
    lastNavigationStep_ = index > directoryFileIndex_ ? 1 : -1;
    directoryFileIndex_ = index;
    loadNavigationStep({directoryFiles_[index].toStdString()});
}

// The directory files at the given offsets from the current one (wrapping),
// in order, skipping the current file itself and .giv/.svg files (those are
// parsed rather than decoded, so there is nothing to prefetch).
QStringList MainWindow::neighbourPaths(std::initializer_list<int> offsets) const
{
    QStringList result;
    const int n = directoryFiles_.size();
    if (n < 2 || directoryFileIndex_ < 0) return result;
    for (int off : offsets)
    {
        const QString path = directoryFiles_[((directoryFileIndex_ + off * lastNavigationStep_) % n + n) % n];
        if (path == directoryFiles_[directoryFileIndex_] || result.contains(path)) continue;
        const QString suffix = QFileInfo(path).suffix();
        if (suffix.compare("giv", Qt::CaseInsensitive) == 0 || suffix.compare("svg", Qt::CaseInsensitive) == 0) continue;
        result << path;
    }
    return result;
}

// Full decodes: one behind and three ahead in the direction of travel.
QStringList MainWindow::prefetchWindow() const { return neighbourPaths({1, -1, 2, 3}); }

// Previews are small (about 1 MP), so reach further: they are what a held
// arrow key flies through.
QStringList MainWindow::previewWindow() const { return neighbourPaths({1, -1, 2, 3, -2, 4, 5, 6}); }

// Called after every navigation. Previews of the surrounding files are
// queued at once - they are cheap, and are what the next quick step shows -
// while full decodes that are no longer wanted are cancelled. Full decodes
// (and the swap to the sharp image) wait for a short quiet period, so holding
// the arrow key never pays for images flying past; the HQ loader is paused
// during a key burst.
void MainWindow::prefetchNeighbours()
{
    if (!prefetchPool_)
    {
        prefetchPool_ = new PrefetchPool(std::clamp(QThread::idealThreadCount() - 1, 1, 3), this);
        connect(prefetchPool_, &PrefetchPool::imageReady, this, &MainWindow::onPrefetchReady);
        prefetchTimer_ = new QTimer(this);
        prefetchTimer_->setSingleShot(true);
        connect(prefetchTimer_, &QTimer::timeout, this, &MainWindow::runPrefetch);
    }
    prefetchPool_->update(prefetchWanted(/*withFull=*/false), /*enqueueNew=*/true);
    prefetchTimer_->start(120);
}

// What the workers should be decoding, most urgent first.
// Decoded images above this are never kept speculatively (the cache holds several at once)...
static constexpr size_t kMaxPrefetchBytes = 256u << 20;
// ...except indexed-colour images, which are held as palette indices (1-8 bits per pixel, no RGBA) and so cost
// a small fraction of what their size suggests - and are the huge slices worth having ready before the user steps to them.
static constexpr size_t kMaxPrefetchIndexedBytes = 1u << 30;
// All the neighbours prefetched at once together: a few huge slices must not fill the memory.
static constexpr size_t kPrefetchBudgetBytes = 1280u << 20;

namespace
{
struct DecodedSize
{
    size_t bytes = 0; // what the decoded image will hold resident
    bool indexed = false;
};

// Whether `path` is a PNG that the stbimage plugin keeps as palette indices (see loadIndexedPng()): paletted
// and without a tRNS chunk. Reads only the chunk headers up to the first IDAT.
struct IndexedPng
{
    uint32_t width = 0, height = 0;
    int bits = 8; // bits per index; below 8 they stay packed (rows padded to a byte)
};
std::optional<IndexedPng> indexedPngSize(const QString& path)
{
    if (!path.endsWith(".png", Qt::CaseInsensitive) && !path.endsWith(".apng", Qt::CaseInsensitive)) return std::nullopt;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return std::nullopt;
    const QByteArray head = f.read(33);
    if (head.size() != 33 || !head.startsWith("\x89PNG\r\n\x1a\n") || head.mid(12, 4) != "IHDR") return std::nullopt;
    const auto be32 = [](const char* p) {
        return (uint32_t(uint8_t(p[0])) << 24) | (uint32_t(uint8_t(p[1])) << 16) | (uint32_t(uint8_t(p[2])) << 8) | uint8_t(p[3]);
    };
    if (head[25] != 3) return std::nullopt; // not colour type 3 (palette)
    for (int chunks = 0; chunks < 64; ++chunks) // PLTE/tRNS/etc. all come before the image data
    {
        const QByteArray h = f.read(8);
        if (h.size() != 8) return std::nullopt;
        const QByteArray type = h.mid(4, 4);
        if (type == "tRNS") return std::nullopt;
        if (type == "IDAT") return IndexedPng{be32(head.constData() + 16), be32(head.constData() + 20), static_cast<int>(head[24])};
        if (type == "IEND" || !f.seek(f.pos() + be32(h.constData()) + 4)) return std::nullopt;
    }
    return std::nullopt;
}

// What decoding `path` will cost in memory, from its header alone; 0 bytes if that can't be told.
DecodedSize estimateDecodedSize(const QString& path)
{
    if (const auto png = indexedPngSize(path))
        return {(static_cast<size_t>(png->width) * png->bits + 7) / 8 * png->height, true}; // packed rows, as decoded
    const QSize size = QImageReader(path).size(); // header only; invalid for formats Qt can't read
    if (!size.isValid()) return {};
    return {static_cast<size_t>(size.width()) * size.height() * 4, false};
}
} // namespace

std::vector<PrefetchPool::Want> MainWindow::prefetchWanted(bool withFull) const
{
    using Kind = PrefetchPool::Kind;
    std::vector<PrefetchPool::Want> wanted;
    if (withFull && viewport_->isShowingPreview()) wanted.push_back({viewport_->currentImageName(), Kind::Full});
    for (const QString& p : previewWindow())
    {
        const std::string key = p.toStdString();
        if (!viewport_->hasPreviewOrNone(key)) wanted.push_back({key, Kind::Preview});
    }
    if (withFull)
    {
        size_t budget = 0; // what the neighbours wanted so far will hold, cached ones included
        for (const QString& p : prefetchWindow())
        {
            const std::string key = p.toStdString();
            // Decoding a neighbour that is too big to cache would only be thrown away afterwards, while
            // competing for CPU and memory bandwidth with the image the user is waiting for.
            const DecodedSize size = estimateDecodedSize(p);
            if (size.bytes > (size.indexed ? kMaxPrefetchIndexedBytes : kMaxPrefetchBytes)) continue;
            if (budget + size.bytes > kPrefetchBudgetBytes) continue;
            budget += size.bytes;
            if (!viewport_->isImageCached(key)) wanted.push_back({key, Kind::Full});
        }
    }
    return wanted;
}

// Stepping has paused: trim the caches to what surrounds the current file,
// sharpen the displayed image, and queue the full decodes still missing.
void MainWindow::runPrefetch()
{
    // Decodes that finished while this thread was busy (loading the image itself) are still waiting to be
    // delivered: take them in first, or the neighbours look uncached and get decoded a second time.
    if (prefetchPool_) QCoreApplication::sendPostedEvents(prefetchPool_, QEvent::MetaCall);
    std::unordered_set<std::string> keepFull, keepPreview;
    if (directoryFileIndex_ >= 0)
    {
        keepFull.insert(directoryFiles_[directoryFileIndex_].toStdString());
        keepPreview.insert(directoryFiles_[directoryFileIndex_].toStdString());
    }
    for (const QString& p : prefetchWindow()) keepFull.insert(p.toStdString());
    for (const QString& p : previewWindow()) keepPreview.insert(p.toStdString());
    viewport_->retainCachedImages(keepFull, keepPreview);
    viewport_->upgradePreviewFromCache(); // no-op unless a preview is up and its full image is already cached
    viewport_->startAnimationIfAny();     // no-op for stills, and until the full image is up
    prefetchPool_->update(prefetchWanted(/*withFull=*/true), /*enqueueNew=*/true);
}

void MainWindow::onPrefetchReady(const QString& path, bool preview, const std::shared_ptr<giv::LoadedImage>& image)
{
    const std::string key = path.toStdString();
    spdlog::info("[perf] worker finished {} of {}{}", preview ? "preview" : "full decode", QFileInfo(path).fileName().toStdString(),
                 image ? "" : " (nothing)");
    if (preview)
    {
        if (image && previewWindow().contains(path)) viewport_->cachePrefetchedPreview(key, std::move(*image));
        else if (!image) viewport_->markNoPreview(key);
        return;
    }
    // The file on screen is still its blurry preview: this is the real thing.
    if (viewport_->isShowingPreview() && viewport_->currentImageName() == key)
    {
        viewport_->upgradePreview(key, std::move(*image));
        return;
    }
    // Too big to hold speculatively (the cache keeps several decoded images
    // resident), or the user moved on in the meantime.
    const size_t bytes = image->rgba.size() + image->samples.size();
    const bool tooBig = bytes > (image->isIndexed() ? kMaxPrefetchIndexedBytes : kMaxPrefetchBytes);
    if (tooBig || !prefetchWindow().contains(path))
    {
        spdlog::info("[perf] prefetched {} dropped ({} MB, {})", QFileInfo(path).fileName().toStdString(), bytes >> 20,
                     tooBig ? "too big" : "no longer wanted");
        return;
    }
    viewport_->cachePrefetchedImage(key, std::move(*image));
}

// Records how old each held-key auto-repeat is as it reaches the application.
// Qt hands us the window system's timestamp of the event; the largest
// (timestamp - steady clock) seen is the clock offset at zero queueing delay,
// so anything above it is time the event spent waiting in the queue.
void MainWindow::changeEvent(QEvent* event)
{
    QMainWindow::changeEvent(event);
    if (event->type() == QEvent::PaletteChange)
        for (const auto& refresh : iconRefreshers_) refresh();
}

bool MainWindow::eventFilter(QObject* watched, QEvent* event)
{
    if (event->type() == QEvent::ShortcutOverride)
    {
        const auto* ke = static_cast<QKeyEvent*>(event);
        const qint64 nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        // Unwrap the 32-bit millisecond timestamp.
        const quint32 ts = ke->timestamp();
        if (!keyClockOffsetKnown_) unwrappedKeyTimestamp_ = ts;
        else unwrappedKeyTimestamp_ += static_cast<qint32>(ts - lastKeyTimestamp_);
        lastKeyTimestamp_ = ts;
        const qint64 offset = unwrappedKeyTimestamp_ - nowMs;
        if (!keyClockOffsetKnown_ || offset > keyClockOffsetMs_)
        {
            keyClockOffsetMs_ = offset;
            keyClockOffsetKnown_ = true;
        }
        lastKeyAgeMs_ = keyClockOffsetMs_ - offset; // queueing delay: 0 for a fresh event
        lastKeyArrivalMs_ = nowMs;
        lastKeyWasRepeat_ = ke->isAutoRepeat();
    }
    return QMainWindow::eventFilter(watched, event);
}

// True when the navigation action now running was triggered by a held-key
// auto-repeat that has been waiting in the queue too long to still reflect
// what the user is doing - the repeats that would otherwise keep stepping
// after the key is released. Such a repeat is simply dropped.
bool MainWindow::navigationIsStale()
{
    constexpr qint64 kMaxRepeatAgeMs = 100;
    const qint64 nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    // Only if this call really comes from that key event (not a menu or button click).
    if (!lastKeyWasRepeat_ || nowMs - lastKeyArrivalMs_ > 5) return false;
    if (lastKeyAgeMs_ <= kMaxRepeatAgeMs) return false;
    spdlog::info("Dropping stale key repeat ({} ms old)", lastKeyAgeMs_);
    return true;
}

// Newest modification time and total size over the loaded files.
static std::pair<qint64, qint64> loadedFilesStamp(const std::vector<std::string>& paths)
{
    qint64 mtime = 0, size = 0;
    for (const auto& p : paths)
    {
        QFileInfo fi(QString::fromStdString(p));
        mtime = std::max(mtime, fi.lastModified().toMSecsSinceEpoch());
        size += fi.size();
    }
    return {mtime, size};
}

void MainWindow::setAutoReload(bool enable)
{
    spdlog::info("Auto Reload set to {}", enable);
    if (!autoReloadTimer_)
    {
        autoReloadTimer_ = new QTimer(this);
        autoReloadTimer_->setInterval(500);
        connect(autoReloadTimer_, &QTimer::timeout, this, [this]() {
            if (lastPaths_.empty()) return;
            auto stamp = loadedFilesStamp(lastPaths_);
            // Like giv, reload only once the size has settled (the writer is
            // done) after the modification time changed.
            if (stamp.first != autoReloadStamp_.first && stamp.second == autoReloadStamp_.second)
            {
                autoReloadStamp_ = stamp;
                reloadFiles();
                return;
            }
            autoReloadStamp_.second = stamp.second;
        });
    }
    if (enable)
    {
        autoReloadStamp_ = loadedFilesStamp(lastPaths_);
        autoReloadTimer_->start();
    }
    else
    {
        autoReloadTimer_->stop();
    }
}

void MainWindow::reloadFiles()
{
    if (lastPaths_.empty()) return;
    spdlog::info("User invoked File > Reload");
    // The decode caches are keyed by path: without this a reload shows the stale cached pixels.
    viewport_->dropCachedImages();
    reloading_ = true;
    loadFilesInternal(lastPaths_);
    reloading_ = false;
}

void MainWindow::updateDirectoryFileList(const std::vector<std::string>& paths)
{
    if (paths.size() != 1)
    {
        directoryFiles_.clear();
        directoryFileIndex_ = -1;
        return;
    }

    QFileInfo loadedInfo(QString::fromStdString(paths.front()));
    int listIdx = browseList_.indexOf(loadedInfo.absoluteFilePath());
    if (listIdx >= 0)
    {
        directoryFiles_ = browseList_;
        directoryFileIndex_ = listIdx;
        return;
    }
    QDir dir = loadedInfo.absoluteDir();

    QStringList files;
    for (const auto& entry : dir.entryInfoList(QDir::Files, QDir::Name | QDir::IgnoreCase))
    {
        if (isGivCompatibleFile(entry.absoluteFilePath())) files << entry.absoluteFilePath();
    }

    directoryFiles_ = files;
    directoryFileIndex_ = directoryFiles_.indexOf(loadedInfo.absoluteFilePath());
}

void MainWindow::updateNavigationActionsEnabled()
{
    bool canNavigate = viewport_->imageCount() > 1 || directoryFiles_.size() > 1;
    nextImageAction_->setEnabled(canNavigate);
    previousImageAction_->setEnabled(canNavigate);
    firstImageAction_->setEnabled(canNavigate);
    lastImageAction_->setEnabled(canNavigate);
}

void MainWindow::updatePageActionsEnabled()
{
    nextPageAction_->setEnabled(viewport_->canStepPart(+1));
    previousPageAction_->setEnabled(viewport_->canStepPart(-1));
}

void MainWindow::goFirstImage()
{
    spdlog::info("User invoked First Image");
    if (directoryFiles_.size() < 2)
    {
        viewport_->firstImage();
        return;
    }
    if (directoryFileIndex_ == 0) return;
    directoryFileIndex_ = 0;
    loadNavigationStep({directoryFiles_[0].toStdString()});
}

void MainWindow::goLastImage()
{
    spdlog::info("User invoked Last Image");
    if (directoryFiles_.size() < 2)
    {
        viewport_->lastImage();
        return;
    }
    const int last = directoryFiles_.size() - 1;
    if (directoryFileIndex_ == last) return;
    directoryFileIndex_ = last;
    loadNavigationStep({directoryFiles_[last].toStdString()});
}

void MainWindow::applyNavigationView(NavigationView v)
{
    // "Remember per file" implies Auto Fit unless the user switched it off on its own (see saveNavigationView).
    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "wiv", "wiv");
    const bool fit = v == NavigationView::Fit || (v == NavigationView::PerFile && settings.value("view/autoFit", true).toBool());
    const bool perFile = v == NavigationView::PerFile;
    autoFitAction_->setChecked(fit);
    rememberViewAction_->setChecked(perFile);
    if (viewport_->autoFit() != fit) viewport_->setAutoFit(fit);
    if (viewport_->rememberViewPerFile() != perFile) viewport_->setRememberViewPerFile(perFile);
}

void MainWindow::goNextImage() { goImageStep(1); }

void MainWindow::goPreviousImage() { goImageStep(-1); }

void MainWindow::goImageStep(int step)
{
    if (navigationIsStale()) return;
    spdlog::info("User invoked image step {}", step);
    if (directoryFiles_.size() < 2)
    {
        // No sibling files: page through the file's own images instead.
        if (viewport_->imageCount() > 1) viewport_->stepImage(step);
        return;
    }
    const int n = directoryFiles_.size();
    lastNavigationStep_ = step > 0 ? 1 : -1;
    directoryFileIndex_ = ((directoryFileIndex_ + step) % n + n) % n;
    spdlog::info("Directory navigation: switching to {}", directoryFiles_[directoryFileIndex_].toStdString());
    loadNavigationStep({directoryFiles_[directoryFileIndex_].toStdString()});
}

// New windows are separate wiv processes: each gets its own Vulkan context and
// per-window state, and a crash or close in one does not touch the others.
void MainWindow::newWindow()
{
    QProcess::startDetached(QCoreApplication::applicationFilePath(), {});
}

void MainWindow::duplicateWindow()
{
    QStringList args;
    const QString file = currentFilePath();
    if (!file.isEmpty())
        args << file;
    else
        for (const auto& p : loadedPaths_) args << p;
    QProcess::startDetached(QCoreApplication::applicationFilePath(), args);
}

QString MainWindow::currentFilePath() const
{
    if (directoryFileIndex_ >= 0 && directoryFileIndex_ < directoryFiles_.size())
        return directoryFiles_[directoryFileIndex_];
    if (loadedPaths_.size() == 1) return loadedPaths_.first();
    return {};
}

void MainWindow::copyCurrentFile()
{
    const QString path = currentFilePath();
    if (path.isEmpty()) return;
    // Offer both the file itself (for pasting into a file manager) and, when
    // Qt can decode it, the pixels (for pasting into an editor).
    auto* mime = new QMimeData;
    mime->setUrls({QUrl::fromLocalFile(path)});
    QImage image(path);
    if (!image.isNull()) mime->setImageData(image);
    QApplication::clipboard()->setMimeData(mime);
    infoLabel_->setText("Copied: " + QFileInfo(path).fileName());
}

void MainWindow::copyViewAsImage()
{
    // Render what the window shows (including contrast, colour table and marks)
    // through the export path into a temporary PNG, then put the pixels on the
    // clipboard. Unlike Copy this works for FITS, RAW, .giv, SVG etc.
    const QSize size = viewport_->visibleSizePx();
    if (size.isEmpty())
    {
        statusBar()->showMessage("Nothing to copy: no view", 3000);
        return;
    }
    VulkanViewport::ExportView view;
    view.kind = VulkanViewport::ExportView::Kind::Current;
    const QString tmp = QDir::temp().filePath(QString("wiv-copy-%1.png").arg(QCoreApplication::applicationPid()));
    QString error;
    if (!viewport_->exportImage(tmp, size.width(), size.height(), view, &error))
    {
        statusBar()->showMessage("Could not copy the view: " + error, 5000);
        return;
    }
    QImage image(tmp);
    QFile::remove(tmp);
    if (image.isNull())
    {
        statusBar()->showMessage("Could not copy the view: rendered image unreadable", 5000);
        return;
    }
    QApplication::clipboard()->setImage(image);
    statusBar()->showMessage(QString("Copied view as image (%1\u00d7%2)").arg(image.width()).arg(image.height()), 3000);
}

void MainWindow::pasteFromClipboard()
{
    const QMimeData* mime = QApplication::clipboard()->mimeData();
    if (!mime) return;

    // 1. Files copied in a file manager (or by our own Copy).
    std::vector<std::string> paths;
    for (const QUrl& url : mime->urls())
        if (url.isLocalFile() && QFileInfo::exists(url.toLocalFile()))
            paths.push_back(url.toLocalFile().toStdString());

    // 2. Plain text holding one path per line (file:// URLs allowed).
    if (paths.empty() && mime->hasText() && !mime->hasImage())
    {
        for (QString line : mime->text().split('\n', Qt::SkipEmptyParts))
        {
            line = line.trimmed();
            if (line.startsWith("file://")) line = QUrl(line).toLocalFile();
            if (!line.isEmpty() && QFileInfo(line).isFile()) paths.push_back(line.toStdString());
        }
    }
    if (!paths.empty())
    {
        spdlog::info("Paste: loading {} file(s) from the clipboard", paths.size());
        loadFiles(paths);
        return;
    }

    // 3. Pixels (a screenshot, or "copy image" from a browser or editor).
    if (mime->hasImage())
    {
        const QImage image = qvariant_cast<QImage>(mime->imageData());
        if (!image.isNull())
        {
            static int counter = 0;
            const QString tmp = QDir::temp().filePath(
                QString("wiv-paste-%1-%2.png").arg(QCoreApplication::applicationPid()).arg(++counter));
            if (!image.save(tmp, "PNG"))
            {
                statusBar()->showMessage("Could not store the pasted image", 5000);
                return;
            }
            pastedTempFiles_ << tmp;
            spdlog::info("Paste: loading a {}x{} clipboard image", image.width(), image.height());
            loadFiles({tmp.toStdString()});
            return;
        }
    }
    statusBar()->showMessage("Nothing to paste: the clipboard has no image or file", 3000);
}

void MainWindow::copyCursorInfo()
{
    const QString text = lastCursorText_.simplified();
    if (text.isEmpty())
    {
        statusBar()->showMessage("Nothing to copy: no pixel under the cursor", 3000);
        return;
    }
    QApplication::clipboard()->setText(text);
    statusBar()->showMessage("Copied to clipboard: " + text, 3000);
}

void MainWindow::deleteCurrentFile()
{
    const QString path = currentFilePath();
    if (path.isEmpty()) return;
    const QString name = QFileInfo(path).fileName();
    if (QMessageBox::question(this, "Delete", QString("Move \"%1\" to the trash?").arg(name)) != QMessageBox::Yes)
        return;
    if (!QFile::moveToTrash(path))
    {
        QMessageBox::warning(this, "Delete", QString("Could not delete \"%1\".").arg(name));
        return;
    }
    spdlog::info("Moved to trash: {}", path.toStdString());
    browseList_.removeAll(path);
    if (directoryFileIndex_ < 0 || directoryFiles_.size() < 2)
    {
        directoryFiles_.clear();
        directoryFileIndex_ = -1;
        loadedPaths_.clear();
        infoLabel_->setText("Deleted: " + name);
        return;
    }
    directoryFiles_.removeAt(directoryFileIndex_);
    if (directoryFileIndex_ >= directoryFiles_.size()) directoryFileIndex_ = directoryFiles_.size() - 1;
    loadFilesInternal({directoryFiles_[directoryFileIndex_].toStdString()});
}

void MainWindow::renameCurrentFile()
{
    const QString path = currentFilePath();
    if (path.isEmpty()) return;
    const QFileInfo info(path);
    bool ok = false;
    const QString newName = QInputDialog::getText(this, "Rename", "New name:", QLineEdit::Normal, info.fileName(), &ok);
    if (!ok || newName.isEmpty() || newName == info.fileName()) return;
    const QString newPath = info.absoluteDir().filePath(newName);
    if (QFileInfo::exists(newPath))
    {
        QMessageBox::warning(this, "Rename", QString("\"%1\" already exists.").arg(newName));
        return;
    }
    if (!QFile::rename(path, newPath))
    {
        QMessageBox::warning(this, "Rename", QString("Could not rename \"%1\".").arg(info.fileName()));
        return;
    }
    spdlog::info("Renamed {} -> {}", path.toStdString(), newPath.toStdString());
    if (directoryFileIndex_ >= 0) directoryFiles_[directoryFileIndex_] = newPath;
    const int b = browseList_.indexOf(path);
    if (b >= 0) browseList_[b] = newPath;
    loadFilesInternal({newPath.toStdString()});
}

void MainWindow::openFileLocation()
{
    const QString path = currentFilePath();
    if (path.isEmpty()) return;
#ifdef _WIN32
    QProcess::startDetached("explorer.exe", {"/select," + QDir::toNativeSeparators(path)});
#else
    QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(path).absolutePath()));
#endif
}

void MainWindow::openInExternalApp()
{
    const QString path = currentFilePath();
    if (path.isEmpty()) return;
    const ExternalApps::Config config = ExternalApps::load();
    openWith(ExternalApps::commandFor(config, path, QString::fromStdString(giv::ImagePluginHost::formatOf(path.toStdString()))));
}

// Starts `command` (empty: the system's default application) on the current file.
void MainWindow::openWith(const QString& command)
{
    const QString path = currentFilePath();
    if (path.isEmpty()) return;
    QString error;
    if (!ExternalApps::launch(command, path, &error))
    {
        QMessageBox::warning(this, "Open With", error);
        return;
    }
    spdlog::info("Opened {} with {}", path.toStdString(), command.isEmpty() ? "the system default" : command.toStdString());
    infoLabel_->setText("Opened externally: " + QFileInfo(path).fileName());
}

void MainWindow::chooseApplicationAndOpen()
{
#ifdef _WIN32
    const QString filter = "Applications (*.exe *.bat *.cmd);;All files (*)";
#else
    const QString filter = "All files (*)";
#endif
    const QString exe = QFileDialog::getOpenFileName(this, "Open With", {}, filter);
    if (exe.isEmpty()) return;
    const QString command = exe.contains(' ') ? '"' + exe + '"' : exe;
    openWith(command);
    rememberApplication(command);
}

// Adds a hand-picked application to the Open With list (and so to its keys)
// unless it is there already; when all slots are taken the last one is replaced.
void MainWindow::rememberApplication(const QString& command)
{
    ExternalApps::Config config = ExternalApps::load();
    for (const ExternalApps::App& a : config.apps)
        if (a.command == command) return;
    const QString program = QProcess::splitCommand(command).value(0);
    const ExternalApps::App app{QFileInfo(program).completeBaseName(), command};
    if (config.apps.size() >= ExternalApps::kMaxApps) config.apps.removeLast();
    config.apps.append(app);
    ExternalApps::save(config);
    updateOpenWithMenu();
}

// Lists, at the top of File > Open With, what the system offers for the
// current file (its associated applications), skipping ones already in the list below.
void MainWindow::rebuildDetectedOpenWith()
{
    qDeleteAll(openWithDetected_);
    openWithDetected_.clear();
    const QString path = currentFilePath();
    if (path.isEmpty() || openWithActions_.isEmpty()) return;

    const auto programOf = [](const QString& command) { return QFileInfo(QProcess::splitCommand(command).value(0)).completeBaseName().toLower(); };
    QStringList known;
    for (const ExternalApps::App& a : ExternalApps::load().apps) known << programOf(a.command);

    QAction* before = openWithTail_; // the suggestions go below the user's list
    for (const InstalledApp& app : installedAppsFor(path))
    {
        if (known.contains(programOf(app.command))) continue;
        known << programOf(app.command);
        auto* a = new QAction(app.icon, app.name, openWithMenu_);
        connect(a, &QAction::triggered, this, [this, command = app.command]() {
            openWith(command);
            rememberApplication(command); // so it gets a slot, and a key, from now on
        });
        openWithMenu_->insertAction(before, a);
        openWithDetected_ << a;
    }
    if (!openWithDetected_.isEmpty())
    {
        openWithDetected_ << openWithMenu_->insertSeparator(openWithDetected_.first());
    }
}

// Shows one File > Open With entry per configured application; the rest of
// the slots stay hidden and disabled so their keys do nothing.
void MainWindow::updateOpenWithMenu()
{
    const auto apps = ExternalApps::load().apps;
    const QList<InstalledApp> known = apps.isEmpty() ? QList<InstalledApp>() : installedImageApps();
    for (int i = 0; i < openWithActions_.size(); ++i)
    {
        QAction* a = openWithActions_[i];
        const bool used = i < apps.size();
        a->setIcon(used ? iconForCommand(apps[i].command, known) : QIcon());
        a->setText(used ? QString("Open With: %1").arg(apps[i].name) : QString("Open With App %1 (not set)").arg(i + 1));
        a->setVisible(used);
        a->setEnabled(used);
    }
}

void MainWindow::updateRecentFilesMenu()
{
    recentFilesMenu_->clear();
    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "wiv", "wiv");
    QStringList recent = settings.value("recentFiles").toStringList();
    for (const auto& f : recent)
    {
        recentFilesMenu_->addAction(f, this, [this, f]() { loadFilesInternal({f.toStdString()}); });
    }
    recentFilesMenu_->setEnabled(!recent.isEmpty());
}

void MainWindow::addRecentFile(const QString& path)
{
    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "wiv", "wiv");
    QStringList recent = settings.value("recentFiles").toStringList();
    recent.removeAll(path);
    recent.prepend(path);
    while (recent.size() > kMaxRecentFiles) recent.removeLast();
    settings.setValue("recentFiles", recent);
    updateRecentFilesMenu();
}

void MainWindow::buildContrastDock()
{
    contrastPanel_ = new ContrastPanel(viewport_, this);
    contrastDock_ = new QDockWidget("Adjust Contrast", this);
    contrastDock_->setWidget(contrastPanel_);
    registerDock(contrastDock_, "ContrastDock", Qt::RightDockWidgetArea);
    connect(contrastPanel_, &ContrastPanel::colormapChanged, this, [this] { colorTablePanel_->refreshForImage(); });
    connect(contrastDock_, &QDockWidget::visibilityChanged, this, [this](bool visible) {
        if (visible) contrastPanel_->refreshForImage();
    });
}

void MainWindow::showGlyphSizeDialog()
{
    spdlog::info("User opened Glyph Appearance panel");
    if (!glyphSizeDialog_) glyphSizeDialog_ = new GlyphSizeDialog(viewport_, this);
    glyphSizeDialog_->show();
    glyphSizeDialog_->raise();
    glyphSizeDialog_->activateWindow();
}

void MainWindow::requestPluginMetadata(const QString& path, const QDateTime& mtime, int page) const
{
    const QString key = path + '\n' + mtime.toString(Qt::ISODateWithMs) + '\n' + QString::number(page);
    if (key == pluginMetaPendingKey_) return; // already on its way
    pluginMetaPendingKey_ = key;
    QPointer<MainWindow> self(const_cast<MainWindow*>(this));
    QThreadPool::globalInstance()->start([self, path, mtime, page, key]() {
        auto entries = giv::ImagePluginHost::readMetadata(path.toUtf8().toStdString(), page);
        if (!self) return;
        QMetaObject::invokeMethod(
            self.data(),
            [self, path, mtime, page, key, entries = std::move(entries)]() mutable {
                if (!self || self->pluginMetaPendingKey_ != key) return; // closed, or superseded by a newer request
                self->pluginMetaPath_ = path;
                self->pluginMetaMtime_ = mtime;
                self->pluginMetaPage_ = page;
                self->pluginMeta_ = std::move(entries);
                self->pluginMetaPendingKey_.clear();
                self->refreshInfoPanel();
            },
            Qt::QueuedConnection);
    });
}

void MainWindow::refreshInfoPanel()
{
    if (!infoDock_->isVisible()) return;
    // The dock title stays fixed: it is also the View menu action's text.
    infoPanel_->setInfo(buildInfoText());
}

namespace
{
QString humanBytes(qint64 n)
{
    if (n < 1024) return QString("%1 B").arg(n);
    double v = n;
    const char* units[] = {"KiB", "MiB", "GiB", "TiB"};
    int u = -1;
    while (v >= 1024.0 && u < 3)
    {
        v /= 1024.0;
        ++u;
    }
    return QString("%1 %2 (%3 bytes)").arg(v, 0, 'f', 1).arg(units[u]).arg(n);
}

const char* sampleTypeName(WivSampleType t)
{
    switch (t)
    {
        case WIV_SAMPLE_U8: return "8-bit grayscale";
        case WIV_SAMPLE_U16: return "16-bit grayscale";
        case WIV_SAMPLE_FLOAT: return "32-bit floating-point grayscale";
        default: return "RGBA8";
    }
}

// What a PNG file stores, from its IHDR (e.g. "2-bit with color table"); empty if `path` isn't a readable PNG.
QString pngSourceDescription(const QString& path)
{
    if (!path.endsWith(".png", Qt::CaseInsensitive) && !path.endsWith(".apng", Qt::CaseInsensitive)) return QString();
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return QString();
    const QByteArray head = f.read(26);
    if (head.size() != 26 || !head.startsWith("\x89PNG\r\n\x1a\n") || head.mid(12, 4) != "IHDR") return QString();
    const int bits = uint8_t(head[24]);
    switch (uint8_t(head[25]))
    {
        case 0: return QString("%1-bit grayscale").arg(bits);
        case 2: return QString("%1-bit RGB").arg(bits);
        case 3: return QString("%1-bit with color table").arg(bits);
        case 4: return QString("%1-bit grayscale + alpha").arg(bits);
        case 6: return QString("%1-bit RGBA").arg(bits);
    }
    return QString();
}

// What a JPEG file stores, from its SOF segment (e.g. "8-bit RGB"); empty if `path` isn't a readable JPEG.
QString jpegSourceDescription(const QString& path)
{
    if (!path.endsWith(".jpg", Qt::CaseInsensitive) && !path.endsWith(".jpeg", Qt::CaseInsensitive)) return QString();
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return QString();
    const QByteArray head = f.read(256 * 1024); // the SOF segment precedes the scan data, normally within the first few KB
    auto u8 = [&](int i) { return i < head.size() ? uint8_t(head[i]) : 0; };
    if (u8(0) != 0xFF || u8(1) != 0xD8) return QString();
    int i = 2;
    while (i + 4 <= head.size())
    {
        if (u8(i) != 0xFF)
        {
            ++i;
            continue;
        }
        const int marker = u8(i + 1);
        if (marker == 0xFF)
        {
            ++i;
            continue;
        }
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD8))
        {
            i += 2;
            continue;
        }
        const int len = (u8(i + 2) << 8) | u8(i + 3);
        if (marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC)
        {
            const int bits = u8(i + 4), comps = u8(i + 9);
            switch (comps)
            {
                case 1: return QString("%1-bit grayscale").arg(bits);
                case 3: return QString("%1-bit RGB").arg(bits);
                case 4: return QString("%1-bit CMYK").arg(bits);
            }
            return QString();
        }
        if (marker == 0xDA) break; // start of scan: no SOF found
        i += 2 + len;
    }
    return QString();
}

// What a BMP file stores, from its DIB header (e.g. "8-bit with color table"); empty if `path` isn't a readable BMP.
QString bmpSourceDescription(const QString& path)
{
    if (!path.endsWith(".bmp", Qt::CaseInsensitive) && !path.endsWith(".dib", Qt::CaseInsensitive)) return QString();
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return QString();
    const QByteArray h = f.read(70);
    auto u8 = [&](int i) { return i < h.size() ? uint8_t(h[i]) : 0; };
    auto u16 = [&](int i) { return u8(i) | (u8(i + 1) << 8); };
    auto u32 = [&](int i) { return uint32_t(u16(i)) | (uint32_t(u16(i + 2)) << 16); };
    if (h.size() < 26 || h[0] != 'B' || h[1] != 'M') return QString();
    const uint32_t dibSize = u32(14);
    const int bits = dibSize == 12 ? u16(24) : u16(28); // OS/2 core header vs. BITMAPINFOHEADER and later
    if (bits <= 0) return QString();
    if (bits <= 8) return QString("%1-bit with color table").arg(bits);
    if (bits == 32)
    {
        const bool alpha = dibSize >= 108 ? u32(66) != 0 : (dibSize >= 40 && u32(30) == 6); // alpha mask / BI_ALPHABITFIELDS
        return alpha ? "32-bit RGBA" : "32-bit RGB";
    }
    return QString("%1-bit RGB").arg(bits);
}

// What a GIF file stores: always a color table (the global one when present).
QString gifSourceDescription(const QString& path)
{
    if (!path.endsWith(".gif", Qt::CaseInsensitive)) return QString();
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return QString();
    const QByteArray h = f.read(11);
    if (h.size() != 11 || !h.startsWith("GIF8")) return QString();
    const uint8_t packed = uint8_t(h[10]);
    if (packed & 0x80) return QString("%1-bit with color table").arg((packed & 7) + 1);
    return "with color table"; // only per-frame tables
}

// A description of how the file itself stores its samples, for the formats we can read it from.
QString fileSampleDescription(const QString& path)
{
    QString d = pngSourceDescription(path);
    if (d.isEmpty()) d = jpegSourceDescription(path);
    if (d.isEmpty()) d = bmpSourceDescription(path);
    if (d.isEmpty()) d = gifSourceDescription(path);
    return d;
}
}

QString MainWindow::buildInfoText() const
{
    // Rich text: each section is a heading followed by a two-column table.
    QString t;
    bool inTable = false;
    auto closeTable = [&]() {
        if (inTable) t += "</table>";
        inTable = false;
    };
    auto row = [&](const QString& key, const QString& value) {
        t += QString("<tr><td><b>%1</b></td><td>%2</td></tr>").arg(key.toHtmlEscaped(), value.toHtmlEscaped());
    };
    auto section = [&](const QString& title) {
        closeTable();
        t += QString("<h3>%1</h3><table cellspacing='0' cellpadding='3'>").arg(title.toHtmlEscaped());
        inTable = true;
    };

    // ---- Current image ----
    const giv::LoadedImage* img = viewport_->currentImage();
    if (img)
    {
        section("Image");
        const QString path = QString::fromStdString(viewport_->currentImageName());
        QFileInfo fi(path);
        row("Path", fi.absoluteFilePath());
        if (fi.exists())
        {
            row("File size", humanBytes(fi.size()));
            row("Modified", fi.lastModified().toString(Qt::ISODate).replace('T', ' '));
        }
        // "\u00d7" is giv's multiplication sign.
        row("Resolution", QString("%1\u00d7%2").arg(img->width).arg(img->height));
        row("Megapixels", QString::number(double(img->width) * img->height / 1e6, 'f', 2));
        const auto& size = viewport_->currentImageSize();
        if (viewport_->pixelSize() != 1.0 || !viewport_->pixelSizeUnit().empty())
        {
            const QString unit = QString::fromStdString(viewport_->pixelSizeUnit());
            row("Pixel size", QString("%1 %2").arg(viewport_->pixelSize(), 0, 'g', 6).arg(unit));
            if (size)
                row("Physical size", QString("%1\u00d7%2 %3")
                                          .arg(size->first * viewport_->pixelSize(), 0, 'g', 6)
                                          .arg(size->second * viewport_->pixelSize(), 0, 'g', 6)
                                          .arg(unit));
        }
        {
            // Describe what the file stores, not how wiv holds it (plain RGBA8 is an internal detail):
            // for those images the row appears only when the file's own format can be read.
            QString sampleType;
            if (img->isIndexed())
                sampleType = QString("%1-bit with color table").arg(img->indexBits);
            else if (img->sampleType == WIV_SAMPLE_NONE)
                sampleType = fileSampleDescription(path);
            else
                sampleType = sampleTypeName(img->sampleType);
            if (!sampleType.isEmpty()) row("Sample type", sampleType);
        }
        if (img->sampleType != WIV_SAMPLE_NONE && !img->isIndexed())
        {
            row("min max", QString("%1 %2").arg(img->sampleMin, 0, 'g', 6).arg(img->sampleMax, 0, 'g', 6));
            const auto state = viewport_->currentContrastState();
            row("Contrast window", QString("%1 .. %2").arg(state.min, 0, 'g', 6).arg(state.max, 0, 'g', 6));
            row("Color table", state.colormapEnabled ? QString::fromLatin1(giv::colormaps::name(state.colormapId))
                                                      : QString("gray"));
        }
        row("Slices", img->depth > 1 ? QString("%1 (showing %2)").arg(img->depth).arg(viewport_->currentSlice() + 1)
                                       : QString("1"));
        qint64 mem = qint64(img->rgba.size()) + qint64(img->samples.size());
        if (const giv::Animation* anim = viewport_->animation())
        {
            qint64 totalMs = 0;
            for (int d : anim->delaysMs) totalMs += d;
            row("Animation", QString("%1 frames, %2 s, %3").arg(anim->frameCount()).arg(totalMs / 1000.0, 0, 'f', 2)
                                 .arg(anim->loopCount == 0 ? QString("loops forever")
                                      : anim->loopCount == 1 ? QString("plays once")
                                                             : QString("plays %1 times").arg(anim->loopCount)));
            mem += qint64(anim->frameCount()) * anim->width * anim->height * 4;
        }
        row("Decoded memory", humanBytes(mem));

        // ---- EXIF (JPEG/TIFF/PNG/WebP) and float-format headers (HDR/PFM/EXR) ----
        if (fi.exists() && (path != exifPath_ || fi.lastModified() != exifMtime_))
        {
            exifPath_ = path;
            exifMtime_ = fi.lastModified();
            exifEntries_ = giv::readExif(path.toUtf8().toStdString());
        }
        if (fi.exists() && !exifEntries_.empty())
        {
            section("Metadata");
            for (const auto& e : exifEntries_)
                row(QString::fromStdString(e.name), QString::fromStdString(e.value));
        }

        // ---- Format-specific metadata from the plugin (DICOM, NIfTI, FITS, HDF5, netCDF, npy) ----
        // Read in the background; the sections appear once the result for this file and page is in.
        if (fi.exists())
        {
            const int page = viewport_->currentPage();
            const QDateTime mtime = fi.lastModified();
            if (path != pluginMetaPath_ || mtime != pluginMetaMtime_ || page != pluginMetaPage_)
                requestPluginMetadata(path, mtime, page);
            else
            {
                // Each section once, in order of first appearance (a plugin's entries may interleave them).
                std::vector<std::string> order;
                for (const auto& e : pluginMeta_)
                    if (std::find(order.begin(), order.end(), e.section) == order.end()) order.push_back(e.section);
                for (const std::string& sec : order)
                {
                    section(QString::fromStdString(sec));
                    for (const auto& e : pluginMeta_)
                        if (e.section == sec) row(QString::fromStdString(e.key), QString::fromStdString(e.value));
                }
            }
        }
    }

    // ---- Scene (.giv marks) ----
    const auto& scene = viewport_->sceneData();
    if (!scene.datasets.empty())
    {
        section("Marks");
        for (const auto& path : loadedPaths_) row("Path", path);
        size_t points = 0, visible = 0, sprites = 0, texts = 0;
        for (const auto& ds : scene.datasets)
        {
            points += ds.pointCount();
            texts += ds.texts.size();
            if (ds.isVisible) ++visible;
            if (ds.isSprite) ++sprites;
        }
        row("Datasets", QString("%1 (%2 visible)").arg(scene.datasets.size()).arg(visible));
        row("Points", QString::number(points));
        if (texts) row("Text labels", QString::number(texts));
        if (sprites) row("Sprites", QString::number(sprites));
        if (scene.hasBounds())
            row("Bounds", QString("x %1..%2, y %3..%4")
                              .arg(scene.minX, 0, 'g', 6).arg(scene.maxX, 0, 'g', 6)
                              .arg(scene.minY, 0, 'g', 6).arg(scene.maxY, 0, 'g', 6));
    }
    closeTable();
    return t;
}

void MainWindow::buildCalibrateDock()
{
    calibratePanel_ = new CalibratePanel(viewport_, this);
    // The title is also the Tools menu action's text, so it keeps the old
    // dialog's wording (rebound shortcuts are saved under it).
    calibrateDock_ = new QDockWidget("Calibrate Pixel Size", this);
    calibrateDock_->setWidget(calibratePanel_);
    registerDock(calibrateDock_, "CalibrateDock", Qt::RightDockWidgetArea);
    connect(calibrateDock_, &QDockWidget::visibilityChanged, this, [this](bool visible) {
        if (visible) calibratePanel_->refresh();
    });
    connect(viewport_, &VulkanViewport::measurementChanged, this, [this]() {
        if (calibrateDock_->isVisible()) calibratePanel_->refreshSources();
    });
}

void MainWindow::buildColorTableDock()
{
    colorTablePanel_ = new ColorTablePanel(viewport_, this);
    colorTableDock_ = new QDockWidget("Color Table", this);
    colorTableDock_->setWidget(colorTablePanel_);
    registerDock(colorTableDock_, "ColorTableDock", Qt::RightDockWidgetArea);
    connect(colorTablePanel_, &ColorTablePanel::colormapChanged, this, [this] { contrastPanel_->refreshForImage(); });
    connect(colorTableDock_, &QDockWidget::visibilityChanged, this, [this](bool visible) {
        if (visible) colorTablePanel_->refreshForImage();
    });
}

void MainWindow::updateContrastToolsEnabled()
{
    const giv::LoadedImage* img = viewport_->currentImage();
    // An indexed-colour image has nothing to stretch: its samples are palette indices.
    bool hasRawSamples = img && img->sampleType != WIV_SAMPLE_NONE && !img->isIndexed();
    contrastAction_->setEnabled(hasRawSamples);
    colorTableAction_->setEnabled(hasRawSamples);
    // Nothing to adjust for an SVG/.giv or a plain colour image: pop the panels down.
    if (!hasRawSamples)
    {
        if (contrastDock_->isVisible()) contrastDock_->hide();
        if (colorTableDock_->isVisible()) colorTableDock_->hide();
    }
}

void MainWindow::toggleFullScreen()
{
    viewport_->preserveViewOnNextResize(!isFullScreen());
    if (isFullScreen())
        showNormal();
    else
        showFullScreen();
}

} // namespace givqt
