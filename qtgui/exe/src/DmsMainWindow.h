// Copyright (C) 1998-2026 Object Vision B.V.
// License: GNU GPL 3
/////////////////////////////////////////////

#if defined(_MSC_VER)
#pragma once
#endif

/*
 *  The GeoDmsGuiQt main window: class MainWindow with its dock panels
 *  (tree view, detail pages, event log, toolbar), the menus and QActions,
 *  and the MDI area that hosts the map and table views.
 */

#if !defined(__QTGUI_DMSMAINWINDOW_H)
#define __QTGUI_DMSMAINWINDOW_H

#include <QMainWindow>
#include <QPointer>
#include <QLineEdit>
#include <QCompleter>
#include <QToolBar>
#include <QTextEdit>
#include <QDialog>
#include <QPushButton>
#include <QCheckBox>
#include <QSlider>
#include <QTextBrowser>
#include <QListView>
#include <QMenu>
#include <QWidgetAction>
#include <QMdiSubWindow>

#include "DmsGuiParameters.h"

#include "ptr/SharedPtr.h"
#include "ptr/SharedTreePtr.h"
#include "ShvUtils.h"
#include "DataView.h"

#include "ui_DmsDetailPageProperties.h"
#include "ui_DmsDetailPageSourceDescription.h"


QT_BEGIN_NAMESPACE
class QAction;
class QWidgetAction;
class QComboBox;
class QDialog;
class QLabel;
class QMdiSubWindow;
class QMenu;
class QTextBrowser;
class QTextEdit;
class QTreeView;
QT_END_NAMESPACE

struct TreeItem;
class QDmsMdiArea;
class DmsDetailPages;
class DmsTreeView;
class DmsEventLog;
class DmsModel;
class DmsExportWindow;
class DmsFileChangedWindow;
class DmsErrorWindow;
class DmsAddressBar;
class EventLogModel;
struct ValueInfoBrowser;

enum class ButtonType {
    SINGLE,
    SINGLE_EXCLUSIVE,
    MULTISTATE,
    MODAL
};

enum DmsHelperWindowType {
    HW_UNKNOWN,
    HW_VALUEINFO,
    HW_DETAILPAGES,
    HW_TREEVIEW,
    HW_EVENTLOG,
    HW_CURRENTITEMBAR,
    HW_TOOLBAR,
    HW_STATISTICS,
    HW_CALCULATIONTIMES,
    HW_FILECHANGED
};

struct link_info {
    bool is_valid = false;
    size_t start = 0;
    size_t stop = 0;
    size_t endline = 0;
    std::string filename = "";
    std::string line = "";
    std::string col = "";
};

class DmsConfigTextButton : public QPushButton {
    Q_OBJECT

public:
    DmsConfigTextButton(const QString& text, QWidget* parent = nullptr);

protected:
    void paintEvent(QPaintEvent* event);
};

class DmsRecentFileEntry : public QAction {
    Q_OBJECT

public:
    DmsRecentFileEntry(size_t index, WeakStr dms_file_full_path, QObject* parent = nullptr);
    SharedStr m_cfg_file_path;
    size_t m_index = 0;
    bool m_is_pinned = false;
    std::unique_ptr<QMenu> m_context_menu;
    bool eventFilter(QObject* obj, QEvent* ev) override;
    bool event(QEvent* e) override;
    void setMenuIndex(size_t index);

public slots:
    // Not const, and no longer routed through m_index: both act on this entry itself, so that the
    // File menu can stay open while several entries are removed or pinned in a row.
    void onDeleteRecentFileEntry();
    void onTogglePinRecentFileEntry();
    void onFileEntryPressed() const;

private:
    void showRecentFileContextMenu(QPoint pos);
};

struct CmdLineSetttings {
    bool m_NoConfig = false;
    SharedStr m_ConfigFileName;
    std::vector<SharedStr> m_CurrItemFullNames;
    SharedStr m_TestScriptName;
};

// Resolves cmdLineSettings.m_ConfigFileName into the configuration this session starts with, taking
// /noconfig and the ReopenLastConfigAtStartup setting into account. Empty afterwards = start empty.
void ResolveStartupConfig(CmdLineSetttings& cmdLineSettings);

// Whether the main window's placement is written back to the WindowGeometry registry key.
// A test-script run drives the placement itself (it force-maximizes), so it must not clobber
// the placement the user left behind.
void SetPersistWindowGeometry(bool enable);

// Whether this session replays a test script given with /T. Set once at startup, before the
// script runs; test aids such as the image file of a clipboard copy are written only then.
void SetTestScriptRun(bool isTestScriptRun);
bool IsTestScriptRun();

// The status flags the user set with /S<X> or /C<X>. Recorded once, right after the command line
// has been parsed, so that a configuration carrying its own value for one of those settings knows
// to leave it alone: an explicit /SA must keep working on the very configurations that ship with
// hidden items hidden.
void SetCmdLineStatusFlagMask(UInt32 mask);

class CalculationTimesWindow : public QMdiSubWindow {
public:
    CalculationTimesWindow();
    ~CalculationTimesWindow();
    bool eventFilter(QObject* obj, QEvent* e) override;
};

bool IsPostRequest(const QUrl& /*link*/);
auto Realm(const auto& x) -> CharPtrRange;
auto getLinkFromErrorMessage(std::string_view error_message, unsigned int lineNumber = 0) -> link_info;

class MainWindow : public QMainWindow {
    Q_OBJECT

public:
    MainWindow();
    ~MainWindow();

    auto getRootTreeItem() -> TreeItem* { return m_root.get(); }
    auto getCurrentTreeItem() -> TreeItem* { return m_current_item.get(); }
    auto getCurrentTreeItemOrRoot() -> TreeItem* { return m_current_item ? m_current_item.get() : m_root.get(); }
    void setCurrentTreeItem(TreeItem* target_item, bool update_history=true);
    void LoadConfig(CharPtr configFilePath, CharPtr currentItemPath = "");
    bool LoadConfigImpl(CharPtr configFilePath);
    void updateToolbar();
    void openConfigSourceDirectly(std::string_view filename, std::string_view line, std::string_view column = "1");
    void cleanRecentFilesThatDoNotExistOrListedBefore();
    void insertCurrentConfigInRecentFiles(WeakStr cfg);
    void removeRecentFileEntry(DmsRecentFileEntry* entry);
    void renumberRecentFileEntries();
    void saveRecentFileActionToRegistry();
    void savePinnedFilesToRegistry();
    void togglePinOfEntry(DmsRecentFileEntry* entry);
    auto CreateCodeAnalysisSubMenu(QMenu* menu) const -> std::unique_ptr<QMenu>;
    // chartKind is consulted for tvsHistogram alone, where the ViewStyle says that a chart
    // window is meant but not which chart it is (issue #1211).
    auto getIconFromViewstyle(ViewStyle vs, ChartKind ck = ChartKind::Histogram) const -> QIcon;
    auto defaultViewStyleOf(const TreeItem* ti) const -> ViewStyle;
    void hideDetailPagesRadioButtonWidgets(bool hide_properties_buttons, bool hide_source_descr_buttons) const;
    Int32 addRecentFilesEntry(WeakStr recent_file);
    void onInternalLinkClick(const QUrl& link, QWidget* origin = nullptr);
    void doViewAction(TreeItem* tiContext, CharPtrRange sAction, QWidget* origin = nullptr);
    bool ShowInDetailPage(SharedStr x);
    void SaveValueInfoImpl(CharPtr filename);
    void PostAppOper(std::function<void()>&& func);
    void ProcessAppOpers();

    static auto TheOne() -> MainWindow*;
    static bool IsExisting();
signals:
    void currentItemChanged();

public slots:
    void defaultViewOrAddItemToCurrentView();
    void defaultView();
    void tableView();
    void mapView();
    void histogramChartView();
    void scatterChartView();
    void lineChartView();
    void barChartView();
    void pieChartView();
    void openConfigSource();
    void openConfigRootSource();
    void exportPrimaryData();
    void openExportPrimaryDataDialog(const TreeItem* exportItem);
    void exportPrimaryDataWithDialogDefaults(); // test-script verb ExportPrimaryData
    void saveValueInfo();

    void gui_options();
    void advanced_options();
    void config_options();

    void code_analysis_set_source();
    void code_analysis_set_target();
    void code_analysis_add_target();
    void code_analysis_clr_targets();

    static bool reportErrorAndAskToReload(ErrMsgPtr error_message_ptr);
    static void reportErrorAndTryReload(ErrMsgPtr error_message_ptr);
    void stepToFailReason();
    void focusAddressBar() const;
    void runToFailReason();

    void toggle_treeview() const;
    void toggle_detailpages() const;
    void toggle_eventlog() const;
    void toggle_toolbar() const;
    void toggle_currentitembar() const;

    void view_calculation_times();
    void view_current_config_filelist() const;
    void update_calculation_times_report();

    void expandAll();
    void checkAllFunctionDefinitions();

    void debugReports();
    void expandActiveNode(bool doExpand);
    void expandRecursiveFromCurrentItem();
    void searchTreeItem();

public slots:
    void fileOpen();
    void reopen();

    void aboutGeoDms();
    void splashScreen();
    void wiki();
    void createView(ViewStyle viewStyle, ChartKind chartKind = ChartKind::Histogram);
    void createPaletteEditorView();

    void back();
    void forward();

    void scheduleUpdateToolbar();
    void showStatisticsDirectly(const TreeItem* tiContext);
    void showValueInfo(const AbstrDataItem* studyObject, SizeT index, SharedStr extraInfo);
    void showStatistics() { showStatisticsDirectly(getCurrentTreeItem()); }
    void setStatusMessage(CharPtr msg);

    void visual_update_treeitem();
    void visual_update_subtree();

protected:
    bool event(QEvent* event) override;
    void closeEvent(QCloseEvent* event) override;

public:
    void updateToolsMenu() const;
    void updateTracelogHandle();
    bool CloseConfig(); // returns true when mdiSubWindows were closed
    void updateFileMenu();
    void layoutRecentFileMenuEntries();
    void updateWindowMenu() const;
    void updateViewMenu() const;
    void updateSettingsMenu() const;
    void updateDetailPagesToolbar();

private:
    auto lastConfigPath() const -> SharedStr;
    void openConfigSourceFor(const TreeItem* context);
    bool openErrorOnFailedCurrentItem();
    void clearActionsForEmptyCurrentItem() const;
    void updateActionsForNewCurrentItem();
    void setupDmsCallbacks();
    void cleanupDmsCallbacks();
    void createStatusBar();
    void createDetailPagesDock();
    void createDmsHelperWindowDocks();
    void updateCaption();
    void persistWindowGeometry();
    void scheduleWindowGeometrySave();
    void updateTreeItemVisitHistory() const;
    void on_status_msg_changed(const QString& msg);
    void updateStatusMessage();

    void begin_timing(AbstrMsgGenerator* ach); friend void OnStartWaiting(ClientHandle clientHandle, AbstrMsgGenerator* ach);
    void end_timing(SharedStr descr);   friend void HandleEndWaiting(SharedStr descr);


    static void OnViewAction(const TreeItem* tiContext, CharPtr sAction, Int32 nCode, Int32 x, Int32 y, bool doAddHistory, bool isUrl, bool mustOpenDetailsPage);
    static bool OnChooseColor(DmsColor* rgb, DmsColor* custColors, UInt32 nrCustColors, void* parentWindowHandle); // issue #859

    SharedStr m_currConfigFileName;
    std::shared_ptr<TreeItem> m_root;
    std::shared_ptr<TreeItem> m_current_item;

public: 
    // helper window docks
    QPointer<QDockWidget> m_detailpages_dock, m_treeview_dock, m_eventlog_dock, m_value_info_dock;

    std::unique_ptr<QMenu> m_file_menu, m_edit_menu, m_view_menu, m_tools_menu, m_window_menu, m_settings_menu, m_help_menu, m_code_analysis_submenu;

    // shared actions
    std::unique_ptr<QAction> m_reopen_action, m_export_primary_data_action
		, m_step_to_failreason_action, m_go_to_causa_prima_action, m_edit_config_source_action, m_search_treeitem_action
        , m_update_treeitem_action, m_update_subtree_action, m_invalidate_action
        , m_defaultview_action, m_tableview_action, m_mapview_action, m_statistics_action
        , m_histogramview_action, m_scatterview_action, m_lineview_action, m_barview_action, m_pieview_action
        , m_process_schemes_action, m_view_calculation_times_action, m_view_current_config_filelist, m_open_root_config_file_action, m_expand_all_action, m_check_functions_action, m_save_value_info_pages
        , m_toggle_treeview_action, m_toggle_detailpage_action, m_toggle_eventlog_action, m_toggle_toolbar_action, m_toggle_currentitembar_action
        , m_gui_options_action, m_advanced_options_action, m_config_options_action
        , m_code_analysis_set_source_action, m_code_analysis_set_target_action, m_code_analysis_add_target_action, m_code_analysis_clr_targets_action
        , m_win_tile_action, m_win_cascade_action, m_win_close_action, m_win_close_all_action, m_win_close_but_this_action
        , m_quit_action
        , m_back_action, m_forward_action, m_general_page_action, m_explore_page_action, m_properties_page_action, m_configuration_page_action, m_sourcedescr_page_action, m_metainfo_page_action
        , m_eventlog_filter_toggle, m_debug_reports;


    // unique application objects
    QPointer<QDmsMdiArea> m_mdi_area;
    std::unique_ptr<CalculationTimesWindow> m_calculation_times_window;
    std::unique_ptr<QTextBrowser> m_calculation_times_browser;
    std::unique_ptr<DmsModel> m_dms_model;
    std::unique_ptr<EventLogModel> m_eventlog_model;
    std::unique_ptr<DmsAddressBar> m_address_bar;
    std::unique_ptr<QComboBox> m_treeitem_visit_history;

    // helper windows; TODO: destroy these before the above model objects
    QPointer<QLineEdit> m_statusbar_coordinates;
    std::unique_ptr<Ui::dp_properties> m_detail_page_properties_buttons;
    std::unique_ptr<Ui::dp_sourcedescription> m_detail_page_source_description_buttons;
    
    QPointer<DmsDetailPages> m_detail_pages;
    std::unique_ptr<DmsEventLog> m_eventlog;
    DmsTreeView* m_treeview;
    QPointer<QToolBar> m_toolbar, m_address_bar_container;
    ViewStyle m_current_toolbar_style = ViewStyle::tvsUndefined;
    std::unique_ptr<QAction> m_dms_toolbar_spacer_action;
    std::vector<QAction*> m_current_dms_view_actions;

    QPointer<QMdiSubWindow> m_tooled_mdi_subwindow;
    QPointer<DmsExportWindow> m_export_window;
    QPointer<DmsErrorWindow> m_error_window;
    QPointer<DmsFileChangedWindow> m_file_changed_window;
    QPointer<class SearchTreeItemWindow> m_search_treeitem_window;

    using processing_record = std::tuple<std::time_t, std::time_t, SharedStr>;
    QList<DmsRecentFileEntry*> m_recent_file_entries;
    // Entries taken out of the menu while it was open. They cannot be deleted from their own slot
    // -- the context menu's exec() is still on the stack there -- so updateFileMenu() drops them
    // on the next aboutToShow, which is outside any of their handlers.
    QList<DmsRecentFileEntry*> m_recent_file_entries_to_discard;
    QPointer<QAction> m_recent_files_separator; // divides the pinned block from the rest

private:
    bool    m_window_was_shown = false;
    bool    m_window_geometry_save_pending = false;
    bool    m_dock_was_compressed = false;
    QTimer* m_dock_restore_timer  = nullptr;
    std::vector<processing_record> m_processing_records;
    SharedStr m_StatusMsg, m_LongestProcessingRecordTxt;
    bool m_UpdateToolbarRequestPending = false;
    std::unique_ptr<CDebugLog> m_TraceLogHandle;
    operation_queue m_AppOperQueue;
};

#endif // __QTGUI_DMSMAINWINDOW_H
