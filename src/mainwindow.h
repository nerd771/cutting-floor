// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/editparams.h"
#include "engine/folderscanner.h"
#include "engine/framecache.h"
#include "engine/histogramdata.h"
#include "engine/imageio.h"
#include "engine/picksstore.h"
#include "engine/savedstore.h"
#include "ui/contactsheetwidget.h"
#include "ui/imagecanvas.h"

#include <QFutureWatcher>
#include <QList>
#include <QMainWindow>
#include <QHash>
#include <QMutex>
#include <QPoint>
#include <QPointF>
#include <QRect>
#include <QSet>
#include <QStringList>

#include <atomic>
#include <functional>

class QAbstractButton;
class QButtonGroup;
class QComboBox;
class QFileSystemModel;
class QLabel;
class QProgressBar;
class QPushButton;
class QScrollArea;
class QSlider;
class QSpinBox;
class QSplitter;
class QStackedWidget;
class QThreadPool;
class QTimer;
class QTreeView;
class QWidget;

class CollapsibleSection;
class HistogramWidget;
class ParamSlider;
class FilmstripWidget;
class WindowButton;
class ExifElidedLabel;
class QEvent;
class QResizeEvent;

struct FolderScanResult {
    int generation = 0;
    QString folder;
    QStringList files;
    QString error;
};

struct FrameLoadResult {
    int serial = 0;
    cf::LoadedFrame frame;
};

struct FullGeomResult {
    quint64 generation = 0;
    QString path;
    cf::EditParams geomParams;
    QImage image;
    QString error;
};

// Per-photo editing session kept in memory for the lifetime of the app, keyed
// by canonical source path. Restored when the user navigates back to a photo.
struct EditSession {
    cf::EditParams params;
    cf::EditParams lastCommitted;
    QList<cf::EditParams> undoStack;
    QList<int> undoRatioStack;
    int ratioIndex = 0;
};

// One entry in the TABLE deletion (Trash) LIFO buffer. Metadata only: the
// pixels stay in the desktop Trash until the user presses Ctrl+Z.
struct DeletedPhotoEntry {
    QString originalCanonicalPath;
    QString trashPath;
    QString trashInfoPath;
    int originalRow = -1;
    cf::EditParams savedEditParams;
    QList<int> savedUndoRatioStack;
    int savedRatioIndex = 0;
    bool wasPicked = false;
    bool wasSaved = false;
    QString savedState; // "saved" / "overwritten" / empty
};

struct ExportJob {
    QString sourcePath;
    QString targetPath;
    cf::EditParams params;
    cf::ExportOptions options;
    bool overwriteOriginal = false;
    bool isCopy = true; // false for Overwrite / Export As: affects toast wording
    int requestedQuality = 0;
};

class MainWindow : public QMainWindow {
    Q_OBJECT
public:
    explicit MainWindow(QWidget* parent = nullptr);
    ~MainWindow() override;

    // Opens a CLI argument (file or folder) or restores the last folder.
    void openStartup(const QString& pathArg);

    enum class AppMode { Table, Develop };

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void closeEvent(QCloseEvent* event) override;

private:
    // --- construction ---
    void buildUi();
    QWidget* buildHeaderBar();
    QWidget* buildHeaderDev();
    QWidget* buildHeaderTable();
    QWidget* buildLeftPanel();
    QWidget* buildRightPanel();
    QWidget* buildBottomDock();
    QWidget* buildTablePage();
    QWidget* buildTableSidePanel();
    void ensureTablePage();
    void ensureDevelopPage();
    void syncBottomBarHeights();
    void applyTablePreferences();
    void initFolderTreeModel();
    void connectTableSignals();
    void connectDevelopSignals();
    void connectSignals();
    void bindSlider(ParamSlider* slider, const std::function<void(cf::EditParams&, int)>& setter,
                    bool geometry, const std::function<QString(int)>& formatter = {},
                    bool isStraighten = false);

    // --- DEVELOP accordion sections / presets ---
    void wireTopLevelSection(CollapsibleSection* section);
    void resetSection(CollapsibleSection* section);
    void updateSectionIndicators();
    void handleSectionExpanded(CollapsibleSection* section, bool expanded);
    void ensureSectionVisible(CollapsibleSection* section);
    void showSectionContextMenu(const QPoint& globalPos);
    void setSoloMode(bool enabled);
    void resetSectionLayout();

    // --- frame pacing / idle memory trimming / preload gating ---
    void scheduleRender(bool geometryDirty);
    void flushPendingRender();
    void noteActivity();
    void trimMemory();
    void onIdleTrim();
    void updatePreloadState();
    void releaseDevelopFrame();

    // --- honest zoom / lazy full-resolution viewport ROI ---
    QSize displayDocumentSize() const;
    bool needsFullResForCurrentView() const;
    void onCanvasViewChanged();
    void ensureFullResForCurrentView();
    void scheduleDetailAfterEdit();
    void onDetailDebounceTimeout();
    void startFullGeomJob(const cf::EditParams& geomParams);
    void handleFullGeomFinished(FullGeomResult res);
    void requestDetailRender();
    void launchDetailJob(const QRect& roi);
    void handleDetailFinished(quint64 generation, const QRect& roi,
                              const cf::EditParams& params, QImage tile);
    void invalidateDetailOverlay();
    void releaseActiveFullRes(bool trim);

    // --- folder / frame browsing ---
    void openPath(const QString& path);
    void openFolder(const QString& folder, const QString& selectFile = QString());
    void handleFolderScanResult(const FolderScanResult& res);
    void showFrame(int index, bool forceReload = false);
    void startFrameLoad(const QString& path, int serial);
    void applyLoadedFrame(const cf::LoadedFrame& frame, int serial);
    void clearFrame(const QString& placeholder);
    void navigateFrame(int delta);
    void scheduleNeighborPreloads();
    void selectFolderInTree(const QString& folder);

    // --- per-photo sessions, clipboard, thumbnails & context menu ---
    // --- TABLE / DEVELOP modes, picks, contact sheet ---
    void setMode(AppMode mode);
    void applyMode(AppMode mode);
    void openInDevelop(int row);
    bool isTableMode() const { return m_mode == AppMode::Table; }
    QList<ContactSheetItem> buildContactSheetItems() const;
    void recomputeTableEditedPaths();
    bool isPathEditedForTable(const QString& path) const;
    int quarterTurnsForPath(const QString& path) const;
    void rotateTableRow(int row, int direction);
    void refreshFilmstripPicks();
    void refreshSavedUi();
    void markFrameSaved(const QString& sourcePath, bool overwritten);
    void scheduleSavedStoreSave();
    void flushSavedStore();
    void updatePicksUi();
    void updateTableHeader();
    void updateTableHeaderLayout();
    void updateTableSideInfo();
    void togglePickForPath(const QString& path);
    void togglePickAtTableRow(int row);
    void clearCurrentFolderPicks();
    void setTableColumns(int columns);
    void setTableFilter(ContactSheetWidget::FilterMode mode);
    void setTableSheetMode(ContactSheetWidget::SheetMode mode);
    void showContactSheetMenu(int row, const QPoint& globalPos);
    void pasteSettingsToRows(const QList<int>& rows, bool noCrop = false);

    QString activePathKey() const;
    QString sessionKeyForPath(const QString& path) const;
    void syncActiveEditState();
    void updateEditedIndicatorForPath(const QString& path);
    void saveCurrentSession();
    bool restoreSession(const QString& path);
    void eraseSession(const QString& path);
    cf::EditParams paramsForPath(const QString& path);
    void storeSessionForPath(const QString& path, const cf::EditParams& params,
                             const cf::EditParams& lastCommitted,
                             const QList<cf::EditParams>& undoStack,
                             const QList<int>& undoRatioStack, int ratioIndex);
    void scheduleActiveThumbnailUpdate();
    void updateActiveThumbnailNow();
    void refreshThumbnailForPath(const QString& path);
    void copySettingsFromRow(int row, bool includeGeometry = false);
    void pasteSettingsToSelected();
    int currentSettingsRow() const;
    void copyCurrentSettings();
    void pasteSettingsToCurrent();
    void showPhotoContextMenu(int clickedRow, const QPoint& globalPos);
    void showCurrentPhotoActions();
    void execPhotoMenu(int clickedRow, const QList<int>& targetRows, const QPoint& globalPos, int anchorAboveRow = -1);
    void removePhotos(const QList<int>& rows, bool deleteSourceFiles);
    bool restoreLastDeletedPhoto();
    void saveSelectedCopies(const QList<int>& rows);

    // --- pixel pipeline ---
    void rebuildImage(bool geometryDirty);
    void updateHistogram();
    void updateInfoBar();
    void updateActionStates();
    void updateCompareView();
    void updateClipLabel(const cf::HistogramData& data);
    void updateZoomLabel(double percent, bool fit);
    void updateTitle();
    const QImage& displayRawImage() const;
    QSize orientedFullSize() const;
    double currentGeometryAspect() const;
    double aspectForRatio(int comboIndex) const;
    int committedRatioIndex() const;
    int committedRatioIndexFor(const cf::EditParams& params) const;
    int currentRatioIndex() const;
    QRectF sanitizedCrop(const QRectF& crop) const;
    bool cropIsFull(const QRectF& crop) const;

    // --- edit handlers ---
    void scheduleUndoCommit();
    void commitPendingUndo();
    void pushDiscreteUndo();
    void undo();
    void undoTableCurrent();
    void resetAll();
    void applyParamsToUi(const cf::EditParams& params, int ratioIndex = -1);
    void syncControlsFromParams(int ratioIndex = -1);
    void syncCropRatioFromParams();
    void setActiveParamSlider(ParamSlider* slider);
    void clearActiveParamSlider();
    bool nudgeActiveParamSlider(int direction);
    void autoLevels();
    void autoWhiteBalance();
    void setPickMode(ImageCanvas::PickMode mode);
    void onColorPicked(const QColor& displayed, double nx, double ny);
    void togglePick(ImageCanvas::PickMode mode);

    // --- crop ---
    void enterCropMode();
    void exitCropMode(bool apply);
    void onCropRatioChanged(int index);
    void onCropButtonClicked();
    void onCropResetClicked();

    // --- rotate / BW ---
    void rotateQuarter(int direction);
    void onLevelPicked(const QPointF& startNorm, const QPointF& endNorm, double angleDegrees);
    void onBwToggled(bool checked);
    void resetDaidoPreset();

    // --- frameless window chrome ---
    void toggleMaximized();
    void updateWindowButtons();
    bool handleWindowDragEvent(QObject* watched, QEvent* event);
    bool handleWindowResizePress(QEvent* event);

    // --- compare / zoom / fullscreen ---
    bool compareActive() const { return m_compareHeld || m_compareToggled; }
    void setCompareHeld(bool held);
    void toggleCompare();
    void toggleFullScreen();

    // --- export ---
    void saveCopy();
    bool ensureFrameForTableExport();
    void exportAs();
    void openPrintDialog();
    void requestOverwrite();
    void startExport(const QString& targetPath, bool overwriteOriginal);
    void startExportWithOptions(const QString& targetPath, const cf::ExportOptions& options, bool overwriteOriginal);
    void enqueueExportJobs(const QList<ExportJob>& jobs, bool batchMode);
    void startNextExportJob();
    void onExportFinished();
    void afterOriginalOverwritten(const QString& path);

    // --- helpers ---
    void showToast(const QString& message, int msec = 3400);
    void loadSettings();
    void saveQualitySetting();

    // --- widgets: global header ---
    AppMode m_mode = AppMode::Table;
    QWidget* m_headerBar = nullptr;
    QStackedWidget* m_headerStack = nullptr;
    QWidget* m_headerDev = nullptr;
    QWidget* m_headerTable = nullptr;
    QPushButton* m_tableTabBtn = nullptr;
    QPushButton* m_developTabBtn = nullptr;
    QLabel* m_pickBadge = nullptr;
    QLabel* m_tablePathLabel = nullptr;
    QLabel* m_tableCountsLabel = nullptr;
    QLabel* m_tableColsLabel = nullptr;
    QLabel* m_tableShowLabel = nullptr;
    QLabel* m_tableSheetLabel = nullptr;
    QPushButton* m_tablePrintBtn = nullptr;
    QPushButton* m_tableHelpBtn = nullptr;
    QButtonGroup* m_densityGroup = nullptr;
    QHash<int, QPushButton*> m_densityButtons;
    QPushButton* m_filterAllBtn = nullptr;
    QPushButton* m_filterPicksBtn = nullptr;
    QPushButton* m_sheetColorBtn = nullptr;
    QPushButton* m_sheetBwBtn = nullptr;
    QWidget* m_infoBar = nullptr; // header-right DEVELOP area (file name / EXIF / zoom)

    // --- widgets: content pages ---
    QStackedWidget* m_contentStack = nullptr;
    QWidget* m_tablePage = nullptr;
    QWidget* m_developPage = nullptr;
    QSplitter* m_tableSplitter = nullptr;
    ContactSheetWidget* m_contactSheet = nullptr;
    QLabel* m_tableSideFolderLabel = nullptr;
    QLabel* m_tableSideCountsLabel = nullptr;
    QPushButton* m_clearPicksBtn = nullptr;
    QLabel* m_tableToastLabel = nullptr;

    // --- widgets: DEVELOP ---
    ImageCanvas* m_canvas = nullptr;
    QLabel* m_infoTitle = nullptr;
    ExifElidedLabel* m_infoDetails = nullptr;
    QLabel* m_beforeBadge = nullptr;
    QLabel* m_zoomLabel = nullptr;
    QPushButton* m_devHelpBtn = nullptr;
    QPushButton* m_fitBtn = nullptr;
    QPushButton* m_actualBtn = nullptr;
    WindowButton* m_minBtn = nullptr;
    WindowButton* m_maxBtn = nullptr;
    WindowButton* m_closeBtn = nullptr;
    bool m_dragPending = false;
    bool m_manualWindowMove = false;
    QPointF m_dragPressGlobal;
    QPointF m_windowMoveOffset;

    // --- widgets: DEVELOP left panel ---
    QWidget* m_leftPanel = nullptr;
    QWidget* m_bottomDock = nullptr;
    QWidget* m_saveFooter = nullptr;
    QSplitter* m_mainSplitter = nullptr;
    QScrollArea* m_controlsScroll = nullptr;
    QWidget* m_controlsContent = nullptr;
    HistogramWidget* m_histogram = nullptr;
    QLabel* m_clipLabel = nullptr;
    CollapsibleSection* m_lightSection = nullptr;
    CollapsibleSection* m_levelsSection = nullptr;
    CollapsibleSection* m_whiteBalanceSection = nullptr;
    CollapsibleSection* m_colorSection = nullptr;
    CollapsibleSection* m_cropSection = nullptr;
    CollapsibleSection* m_lensSection = nullptr;
    CollapsibleSection* m_presetsSection = nullptr;
    CollapsibleSection* m_daidoSection = nullptr;
    QWidget* m_cropActionRow = nullptr;
    bool m_soloMode = false;

    ParamSlider* m_brightness = nullptr;
    ParamSlider* m_contrast = nullptr;
    ParamSlider* m_highlights = nullptr;
    ParamSlider* m_shadows = nullptr;
    ParamSlider* m_clarity = nullptr;
    ParamSlider* m_blackPoint = nullptr;
    ParamSlider* m_whitePoint = nullptr;
    ParamSlider* m_temp = nullptr;
    ParamSlider* m_tint = nullptr;
    ParamSlider* m_saturation = nullptr;
    ParamSlider* m_vibrance = nullptr;
    ParamSlider* m_colorCyan = nullptr;
    ParamSlider* m_colorGreen = nullptr;
    ParamSlider* m_colorRed = nullptr;
    ParamSlider* m_defringe = nullptr;
    ParamSlider* m_chromaDenoise = nullptr;
    ParamSlider* m_sharpness = nullptr;
    ParamSlider* m_straighten = nullptr;
    ParamSlider* m_bwPunch = nullptr;
    ParamSlider* m_bwCrush = nullptr;
    ParamSlider* m_bwGrain = nullptr;
    ParamSlider* m_bwGrainSize = nullptr;

    QPushButton* m_autoLevelsBtn = nullptr;
    QPushButton* m_pickBlackBtn = nullptr;
    QPushButton* m_pickWhiteBtn = nullptr;
    QPushButton* m_autoWbBtn = nullptr;
    QPushButton* m_pickWbBtn = nullptr;

    QComboBox* m_cropRatioCombo = nullptr;
    QPushButton* m_cropBtn = nullptr;
    QPushButton* m_cropApplyBtn = nullptr;
    QPushButton* m_cropCancelBtn = nullptr;
    QPushButton* m_cropResetBtn = nullptr;

    QPushButton* m_rotLeftBtn = nullptr;
    QPushButton* m_rotRightBtn = nullptr;
    QPushButton* m_levelBtn = nullptr;

    QAbstractButton* m_bwToggleBtn = nullptr;
    QComboBox* m_filterCombo = nullptr;
    QPushButton* m_bwResetBtn = nullptr;

    QSpinBox* m_qualitySpin = nullptr;
    QPushButton* m_saveCopyBtn = nullptr;
    QPushButton* m_exportAsBtn = nullptr;
    QPushButton* m_overwriteBtn = nullptr;
    QPushButton* m_resetAllBtn = nullptr;
    QProgressBar* m_exportProgress = nullptr;
    QLabel* m_toastLabel = nullptr;

    QTreeView* m_folderTree = nullptr;
    QFileSystemModel* m_fsModel = nullptr;
    FilmstripWidget* m_filmstrip = nullptr;

    // --- state: TABLE / picks / folder scanning ---
    cf::PicksStore m_picksStore;
    cf::SavedStore m_savedStore;
    bool m_savedStoreDirty = false;
    QSet<QString> m_tableEditedPaths;
    std::shared_ptr<cf::FolderScanCancel> m_folderScanCancel;
    bool m_startInDevelop = false;

    // --- timers ---
    QTimer* m_undoTimer = nullptr;
    QTimer* m_gridTimer = nullptr;
    QTimer* m_toastTimer = nullptr;
    QTimer* m_thumbTimer = nullptr;
    QTimer* m_renderTimer = nullptr;
    QTimer* m_idleTrimTimer = nullptr;
    QTimer* m_detailDebounceTimer = nullptr;
    QTimer* m_savedStoreTimer = nullptr;
    bool m_renderPending = false;
    bool m_pendingGeometryDirty = false;

    // One lazily decoded full-res geometry buffer for the active frame plus a
    // processed viewport-sized ROI overlay; both are dropped on Fit/frame/TABLE.
    QImage m_activeFullGeom;
    cf::EditParams m_activeFullGeomParams;
    bool m_activeFullGeomValid = false;
    QImage m_detailImage;
    QRect m_detailDocRect;
    cf::EditParams m_detailParams;
    bool m_detailValid = false;
    quint64 m_fullGeomGeneration = 0;
    quint64 m_detailGeneration = 0;
    bool m_fullGeomJobActive = false;
    bool m_fullGeomRequestPending = false;
    bool m_detailJobActive = false;
    bool m_detailRequestPending = false;
    bool m_fullResFailed = false;

    // --- lazy page construction / deferred folder tree ---
    bool m_tableBuilt = false;
    bool m_developBuilt = false;
    bool m_folderTreeInit = false;
    QString m_pendingTreeSelect;
    QString m_placeholderText = QStringLiteral("Open a folder to begin");

    // --- adaptive memory profile ---
    bool m_memoryTight = true;
    int m_preloadRadius = 2;
    int m_qualityValue = 100;

    // --- state: folder / frame ---
    cf::FrameCache m_frameCache{12};
    std::atomic<bool> m_preloadsAllowed{false};
    std::atomic<quint64> m_preloadEpoch{0};
    QFutureWatcher<cf::SaveResult>* m_exportWatcher = nullptr;
    QThreadPool* m_ioPool = nullptr;
    QThreadPool* m_exportPool = nullptr;

    QString m_currentFolder;
    QStringList m_files;
    int m_currentIndex = -1;
    int m_folderGeneration = 0;
    int m_loadSerial = 0;
    QString m_pendingSelectFile;
    bool m_loadingFrame = false;

    QMutex m_inflightMutex;
    QSet<QString> m_inflightPreloads;

    cf::LoadedFrame m_frame;
    QImage m_geometryFull; // colour-untouched, uncropped geometry
    QImage m_geometryRaw;  // colour-untouched, committed crop geometry
    QImage m_preview;      // processed image currently shown in normal mode
    bool m_hasPreview = false;

    // --- state: edits / undo ---
    cf::EditParams m_params;
    cf::EditParams m_lastCommittedParams;
    QList<cf::EditParams> m_undoStack;
    QList<int> m_undoRatioStack;
    int m_lastCommittedRatio = 0;
    ParamSlider* m_activeSlider = nullptr;
    QHash<const ParamSlider*, std::function<QString(int)>> m_sliderFormatters;
    QHash<QString, EditSession> m_sessions;
    QHash<QString, cf::EditParams> m_sessionEdits; // canonical path -> live EditParams
    QList<DeletedPhotoEntry> m_deletedPhotos;     // TABLE Trash restore LIFO (max 10)
    bool m_hasClipboard = false;
    cf::EditParams m_clipboardParams;
    int m_clipboardRatioIndex = 0;
    bool m_hasNoCropClipboard = false;
    bool m_clipboardHasGeometry = false;
    cf::EditParams m_clipboardNoCropParams;
    quint64 m_thumbTokenCounter = 0;
    QHash<QString, quint64> m_thumbTokens;
    bool m_syncingUi = false;
    bool m_cropMode = false;
    ImageCanvas::PickMode m_pickMode = ImageCanvas::PickMode::None;
    bool m_straightenDragging = false;
    int m_toastToken = 0;

    // --- state: compare ---
    bool m_compareHeld = false;
    bool m_compareToggled = false;

    // --- state: export ---
    bool m_exporting = false;
    QString m_exportTarget;
    QString m_exportFormat = QStringLiteral("jpg");
    int m_exportRequestedQuality = 0;
    bool m_exportOverwrite = false;
    QList<ExportJob> m_exportQueue;
    ExportJob m_currentExportJob;
    bool m_batchExport = false;
    int m_batchTotal = 0;
    int m_batchDone = 0;
    int m_batchFailed = 0;
    qint64 m_batchBytes = 0;
    QStringList m_batchErrors;
};
