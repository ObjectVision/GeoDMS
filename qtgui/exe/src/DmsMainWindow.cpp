// Copyright (C) 1998-2023 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////
#include "RtcInterface.h"
#include "StxInterface.h"
#include "TicInterface.h"

#include "act/MainThread.h"
#include "dbg/Diagnostics.h"
#include "dbg/debug.h"
#include "dbg/DebugLog.h"
#include "dbg/DmsCatch.h"
#include "dbg/SeverityType.h"
#include "dbg/Timer.h"

#include "utl/Encodes.h"
#include "utl/Environment.h"
#include "utl/FileSystem.h"
#include "utl/Registry.h"
#include "utl/FixedBufferFormat.h"
#include "utl/StrFormat.h"
#include "utl/scoped_exit.h"
#include "utl/splitPath.h"

#include "DataView.h"
#include "TreeItem.h"
#include "AbstrDataItem.h"
#include "AbstrUnit.h"
#include "mci/ValueClass.h"
#include "SessionData.h"

#include "ClcInterface.h"
#include "ShvDllInterface.h"

#include "StartEditor.h"

#include <algorithm>
#include <set>
#include <QtWidgets>
#include <QColorDialog>
#include <QCompleter>
#include <QMdiArea>
#include <QPixmap>
#include <QWidgetAction>
#include <QObject>

#include "DmsMainWindow.h"
#include "TestScript.h"
#include "DmsEventLog.h"
#include "DmsViewArea.h"
#include "DmsTreeView.h"
#include "DmsDetailPages.h"
#include "DmsOptions.h"
#include "DmsExport.h"
#include "DmsSplashScreen.h"
#include "DmsValueInfo.h"
#include "DmsFileChangedWindow.h"
#include "DmsActions.h"
#include "DmsIcons.h"
#include "DmsToolbar.h"
#include "DmsErrorWindow.h"
#include "DmsAddressBar.h"
#include "StatisticsBrowser.h"
#include "SearchTreeItemWindow.h"
#include "UpdatableBrowser.h"

#include "StateChangeNotification.h"
#include "stg/AbstrStorageManager.h"
#include <regex>

static MainWindow* s_CurrMainWindow = nullptr;
UInt32 s_errorWindowActivationCount = 0;


bool MainWindow::ShowInDetailPage(SharedStr x) {
    auto realm = Realm(x);
    if (realm.size() == 3 && !strncmp(realm.begin(), "dms", 3))
        return true;
    if (!realm.empty() && realm.size() > 1)
        return false;
    CharPtrRange knownSuffix(".adms");
    return std::search(x.begin(), x.end(), knownSuffix.begin(), knownSuffix.end()) != x.end();
}

void MainWindow::SaveValueInfoImpl(CharPtr filename) {
    auto dmsFileName = ConvertDosFileName(SharedStr(filename));
    auto expandedFilename = AbstrStorageManager::Expand(m_current_item.get(), dmsFileName);
    FileOutStreamBuff buff(SharedStr(expandedFilename), true, false);
    for (auto& child_object : children()) {
        auto value_info_window_candidate = dynamic_cast<ValueInfoWindow*>(child_object);
        if (!value_info_window_candidate || !value_info_window_candidate->m_browser)
            continue;

        // The rendered text, not the html source: it is what the user reads, and it keeps a
        // regression comparison free of Qt's rich-text markup. Without this the SaveValueInfo
        // test-script command wrote an empty file, so no value-info test could assert anything.
        auto pageText = value_info_window_candidate->m_browser->toPlainText().toUtf8();
        buff.WriteBytes(pageText.data(), pageText.size());
    }
}

void MainWindow::PostAppOper(std::function<void()>&& func)
{
    m_AppOperQueue.Post(std::move(func));
    RequestMainThreadOperProcessing();
}

void MainWindow::ProcessAppOpers()
{
    assert(IsMainThread());
    assert(!SuspendTrigger::DidSuspend());
    ConfirmMainThreadOperProcessing();
    ProcessMainThreadOpersAndTasks();
    if (m_AppOperQueue.SynchonizedEmpty())
        return;

    if (SuspendTrigger::DidSuspend())
    {
        RequestMainThreadOperProcessing();
        return;
    }
    m_AppOperQueue.Process();
}

void MainWindow::saveValueInfo() {
    // In LocalDataDir, where the GUI also writes trace.log, as a fixed drive and folder exist on some machines only.
    auto fileName = AbstrStorageManager::Expand("", "%LocalDataDir%/value_info.txt");
    SaveValueInfoImpl(fileName.c_str());
    reportF(MsgCategory::commands, SeverityTypeID::ST_MajorTrace, "Saved the value info page(s) to {}", fileName);
}

CalculationTimesWindow::CalculationTimesWindow()
:   QMdiSubWindow::QMdiSubWindow() {
    setAttribute(Qt::WA_DeleteOnClose, false);
    setProperty("viewstyle", ViewStyle::tvsCalculationTimes);
    installEventFilter(this);
}

CalculationTimesWindow::~CalculationTimesWindow() { }

bool CalculationTimesWindow::eventFilter(QObject* obj, QEvent* e) {
    switch (e->type()) {
    case QEvent::Close: {
        MainWindow::TheOne()->m_mdi_area->removeSubWindow(MainWindow::TheOne()->m_calculation_times_window.get());
        auto dms_mdi_subwindow_list = MainWindow::TheOne()->m_mdi_area->subWindowList();
        if (!dms_mdi_subwindow_list.empty()) {
            MainWindow::TheOne()->m_mdi_area->setActiveSubWindow(dms_mdi_subwindow_list[0]);
            dms_mdi_subwindow_list[0]->showMaximized();
        }
        break;
    }
    }
    return QObject::eventFilter(obj, e);
}

// HKCU\...\LastConfigFile is per-user-writable, so any local process running as
// the user can plant a path here and have the next GeoDMS launch silently parse
// it. Reject non-local sources and non-regular files for the silent auto-load;
// manual File->Open and --config remain unconstrained.
//
// On Windows, ConvertDosFileName encodes UNC \\server\share as file://server/...,
// so a "file:" prefix in the stored registry value indicates a network source.
static bool IsSafeAutoLoadPath(WeakStr path)
{
    if (path.empty())
        return false;

    auto p = path.c_str();
    if (strnicmp(p, "file:",  5) == 0) return false;
    if (strnicmp(p, "http:",  5) == 0) return false;
    if (strnicmp(p, "https:", 6) == 0) return false;
    if (strnicmp(p, "ftp:",   4) == 0) return false;
    if (strnicmp(p, "ftps:",  5) == 0) return false;
    if ((p[0] == '/'  && p[1] == '/')
     || (p[0] == '\\' && p[1] == '\\'))
        return false;

    auto dosFileName = ConvertDmsFileName(SharedStr(path));
    std::error_code ec;
#if defined(_MSC_VER)
    auto wpath = Utf8_2_wchar(dosFileName.c_str());
    return std::filesystem::is_regular_file(wpath.get(), ec);
#else
    return std::filesystem::is_regular_file(dosFileName.c_str(), ec);
#endif
}

// Which configuration, if any, this session starts with. Called by main_qt BEFORE the MainWindow is
// constructed, because the answer decides whether a splash screen is shown at all: with a
// configuration to parse, the main window must go up first -- parsing raises modal error dialogs,
// and a dialog parented to a still-hidden window gets no taskbar button and can end up behind other
// windows. That is what made the startup confirmation dialog of #1162 so annoying, and it applies to
// every dialog raised while the configuration is read.
//
// A configuration named on the command line always wins, /noconfig always wins over that. Without
// either, the session starts empty unless the user opted in with Settings > GUI options > Startup.
// That opt-in re-enables a silent load of a path this session did not supply, so IsSafeAutoLoadPath
// still filters it.
void ResolveStartupConfig(CmdLineSetttings& cmdLineSettings)
{
    if (cmdLineSettings.m_NoConfig) {
        cmdLineSettings.m_ConfigFileName = SharedStr();
        return;
    }
    if (!cmdLineSettings.m_ConfigFileName.empty())
        return;
    if (!GetGeoDmsRegKeyDWord(dms_params::reg_key_ReopenLastConfigAtStartup, 0))
        return;

    auto regPath = GetGeoDmsRegKey(dms_params::reg_key_LastConfigFile);
    if (IsSafeAutoLoadPath(regPath))
        cmdLineSettings.m_ConfigFileName = regPath;
    else if (!regPath.empty())
        reportF(MsgCategory::commands, SeverityTypeID::ST_Warning,
            "Ignoring registry {} value '{}': not a regular local file. Use File->Open, or name the configuration on the command line, to load it.",
            dms_params::reg_key_LastConfigFile, regPath.c_str());
}

MainWindow::MainWindow() {
    assert(s_CurrMainWindow == nullptr);
    s_CurrMainWindow = this;

#if !defined(Q_OS_WIN)
    SetRequestMainThreadOperProcessingCallback([this]() {
        QMetaObject::invokeMethod(this, [this]() {
            SuspendTrigger::Resume();
            ProcessAppOpers();
        }, Qt::QueuedConnection);
    });
#endif

    m_mdi_area = new QDmsMdiArea(this);
    m_mdi_area->setFocusPolicy(Qt::FocusPolicy::ClickFocus);

    // dmstext font and link palette colour are set in init_geodms (before MainWindow).
    // Load remixicon here for tree-view icons.
    QFontDatabase::addApplicationFont(dms_params::remix_icon_font_resource);

    // helper dialogues
    m_file_changed_window = new DmsFileChangedWindow(this);
    m_error_window = new DmsErrorWindow(this);
    m_export_window = new DmsExportWindow(this);

    setCentralWidget(m_mdi_area.get());
    m_mdi_area->show();

    // calculation times
    m_calculation_times_window = std::make_unique<CalculationTimesWindow>();
    m_calculation_times_browser = std::make_unique<QTextBrowser>();
    m_calculation_times_window->setWidget(m_calculation_times_browser.get());

    createStatusBar();
    createDmsHelperWindowDocks();
    createDetailPagesActions();

    // connect current item changed signal to appropriate slots
    connect(this, &MainWindow::currentItemChanged, m_detail_pages, &DmsDetailPages::newCurrentItem);

    setupDmsCallbacks();

    m_dms_model = std::make_unique<DmsModel>();
    m_dms_model->updateCachedDisplayFlags();

    m_treeview->setModel(m_dms_model.get());

    // file menu
    m_file_menu = std::make_unique<QMenu>(tr("&File"));
    menuBar()->addMenu(m_file_menu.get());
    m_address_bar_container = addToolBar(tr("Current item bar"));
    m_treeitem_visit_history = std::make_unique<QComboBox>();
    m_treeitem_visit_history->setFixedSize(dms_params::treeitem_visit_history_fixed_size);
    m_treeitem_visit_history->setFrame(false);
    m_treeitem_visit_history->setStyleSheet(dms_params::stylesheet_treeitem_visit_history);
    m_treeitem_visit_history->setFocusPolicy(Qt::FocusPolicy::ClickFocus);
    connect(m_treeitem_visit_history.get(), &QComboBox::activated,
        this, [this](int index) {
            auto text = m_treeitem_visit_history->itemText(index);
            m_address_bar->setPathDirectly(text);
        });
    // address bar
    m_address_bar_container->addWidget(m_treeitem_visit_history.get());
    m_address_bar = std::make_unique<DmsAddressBar>(this);
    m_address_bar_container->addWidget(m_address_bar.get());
    m_address_bar_container->addAction(m_back_action.get());
    m_address_bar_container->addAction(m_forward_action.get());
    connect(m_address_bar.get(), &DmsAddressBar::editingFinished, m_address_bar.get(), &DmsAddressBar::onEditingFinished);
    addToolBarBreak();

    // schedule update toolbar
    connect(m_mdi_area.get(), &QDmsMdiArea::subWindowActivated, this, &MainWindow::scheduleUpdateToolbar);

    // When a MapView/data-view subwindow becomes the active MDI subwindow (tab switch, Tile/Cascade,
    // programmatic activation), give its native child Win32 focus so Shift+arrows etc. reach the map without
    // an extra click. Only fires on an actual active-subwindow change, so clicking a dock (treeview/detail
    // pages) does not steal focus. Deferred so it runs after activation settles.
    connect(m_mdi_area.get(), &QDmsMdiArea::subWindowActivated, this,
        [](QMdiSubWindow* sw)
        {
            if (auto* va = dynamic_cast<QDmsViewArea*>(sw))
                QTimer::singleShot(0, va, [va]() { if (!g_IsTerminating) va->VH_SetFocus(); });
        });

    // actions
    createDmsActions();

    updateCaption();
    updateTracelogHandle();

    setUnifiedTitleAndToolBarOnMac(true);
    scheduleUpdateToolbar();
    LoadColors();

    // set drawing size in pixels for polygons and arcs
    Float32 drawing_size_in_pixels = GetDrawingSizeInPixels(); // from registry
    SetDrawingSizeThresholdValue(drawing_size_in_pixels);

    setStyleSheet(dms_params::stylesheet_main_window);
    setFont(QApplication::font());
    auto menu_bar = menuBar();
    menu_bar->setFont(QApplication::font());

    setTabOrder(m_address_bar.get(), m_treeview);
    setTabOrder(m_treeview, m_eventlog.get());

    // File>Quit is wired straight to QCoreApplication::quit(), which delivers no closeEvent.
    // aboutToQuit still runs while this window is alive and in its final placement.
    connect(qApp, &QCoreApplication::aboutToQuit, this, &MainWindow::persistWindowGeometry);
}

// A drag produces a storm of Move/Resize events; one registry write per settled placement is enough.
static constexpr int c_WindowGeometrySaveDelayMSec = 750;

static bool s_PersistWindowGeometry = true;

void SetPersistWindowGeometry(bool enable) {
    s_PersistWindowGeometry = enable;
}

static bool s_IsTestScriptRun = false;

void SetTestScriptRun(bool isTestScriptRun) {
    s_IsTestScriptRun = isTestScriptRun;
}

bool IsTestScriptRun() {
    return s_IsTestScriptRun;
}

static UInt32 s_CmdLineStatusFlagMask = 0;

void SetCmdLineStatusFlagMask(UInt32 mask) {
    s_CmdLineStatusFlagMask = mask;
}

// Persist the full window placement (position, size and maximized/fullscreen state) for the
// next session via Qt's saveGeometry(). We deliberately do NOT store raw pixel rectangles (the
// pre-20.13 WindowX/Y/Width/Height + WindowMaximized keys): those carry no DPI or screen
// context, so a window saved on a higher-resolution / differently-scaled display reopened
// oversized and clipped to the screen, which looked like an unwanted "always maximized"
// window. saveGeometry() records the screen and its width and the maximized/fullscreen state,
// and the matching restoreGeometry() clamps the window back onto the currently available screen.
//
// This runs whenever the placement settles, not only at shutdown. ~MainWindow is not reached
// when a session ends by a crash, by Task Manager, or by the machine logging the session off
// -- and after such a session the next start restored the placement of the last session that
// DID exit cleanly, which is what made the window come up somewhere the user had long moved
// away from, or maximized when that stale value happened to be maximized.
void MainWindow::persistWindowGeometry() {
    if (!s_PersistWindowGeometry)
        return;
    if (!m_window_was_shown) // nothing placed yet; do not overwrite the last good value
        return;
    auto geometry = saveGeometry();
    if (geometry.isEmpty())
        return;
    SetGeoDmsRegKeyString("WindowGeometry", geometry.toHex().constData());
}

void MainWindow::scheduleWindowGeometrySave() {
    if (m_window_geometry_save_pending || !m_window_was_shown)
        return;
    m_window_geometry_save_pending = true;
    QTimer::singleShot(c_WindowGeometrySaveDelayMSec, this,
        [this]()
        {
            m_window_geometry_save_pending = false;
            if (g_IsTerminating)
                return;
            persistWindowGeometry();
        }
    );
}

void MainWindow::closeEvent(QCloseEvent* event) {
    persistWindowGeometry(); // still up and in its final placement here
    QMainWindow::closeEvent(event);
}

MainWindow::~MainWindow() {
    persistWindowGeometry();

    g_IsTerminating = true;

    assert(s_CurrMainWindow == this);
    s_CurrMainWindow = nullptr;

#if !defined(Q_OS_WIN)
    SetRequestMainThreadOperProcessingCallback(nullptr);
#endif

    cleanupDmsCallbacks();
}

bool MainWindow::IsExisting() {
    return s_CurrMainWindow;
}

auto MainWindow::CreateCodeAnalysisSubMenu(QMenu* menu) const -> std::unique_ptr<QMenu> {
    auto code_analysis_submenu = std::make_unique<QMenu>("&Code analysis...");
    menu->addMenu(code_analysis_submenu.get());

    code_analysis_submenu->addAction(m_code_analysis_set_source_action.get());
    code_analysis_submenu->addAction(m_code_analysis_set_target_action.get());
    code_analysis_submenu->addAction(m_code_analysis_add_target_action.get());
    code_analysis_submenu->addAction(m_code_analysis_clr_targets_action.get());
    return code_analysis_submenu;
}

MainWindow* MainWindow::TheOne() {
    return s_CurrMainWindow;
}

bool MainWindow::openErrorOnFailedCurrentItem() {
    auto currItem = getCurrentTreeItem();
    if (currItem->WasFailed(FailType::Data) || currItem->IsFailed(FailType::Data)) 
    {
        auto fail_reason = currItem->GetFailReason();
        reportErrorAndTryReload(fail_reason);
        return true;
    }
    return false;
}

void MainWindow::clearActionsForEmptyCurrentItem() const {
    m_defaultview_action->setDisabled(true);
    m_defaultview_action->setIcon(getIconFromViewstyle(ViewStyle::tvsDefault)); // back to the no-item icon
    m_tableview_action->setDisabled(true);
    m_mapview_action->setDisabled(true);
    m_statistics_action->setDisabled(true);
    m_process_schemes_action->setDisabled(true);
    m_update_treeitem_action->setDisabled(true);
    m_invalidate_action->setDisabled(true);
    m_update_subtree_action->setDisabled(true);
    m_edit_config_source_action->setDisabled(true);
    m_metainfo_page_action->setDisabled(true);
}

void MainWindow::updateActionsForNewCurrentItem() {
    auto ci = m_current_item.get();
    // A template definition or a template-internal item (e.g. 'nuf/result') has no computable data
    // and unresolved (null) units, so data views, statistics and export are meaningless and would
    // dereference a null unit and crash. Treat it as not data-actionable.
    bool dataActionable = ci && !ci->InTemplate() && !ci->IsTemplate();
    auto viewstyle_flags = dataActionable ? SHV_GetViewStyleFlags(ci) : ViewStyleFlags::vsfNone;
    m_defaultview_action->setEnabled(viewstyle_flags & (ViewStyleFlags::vsfDefault | ViewStyleFlags::vsfTableView | ViewStyleFlags::vsfTableContainer | ViewStyleFlags::vsfMapView)); // TODO: vsfDefault appears to never be set
    // ... and it wears the icon of the view it will open on this item, see defaultViewStyleOf
    m_defaultview_action->setIcon(getIconFromViewstyle(defaultViewStyleOf(dataActionable ? ci : nullptr)));
    m_tableview_action->setEnabled(viewstyle_flags & (ViewStyleFlags::vsfTableView | ViewStyleFlags::vsfTableContainer));
    m_mapview_action->setEnabled(viewstyle_flags & ViewStyleFlags::vsfMapView);
    // This slot runs on every current-item change. The values unit / value type may be absent
    // (e.g. a synthesized result item of a signature-only function has generic, unresolved V/D
    // units, so GetAbstrValuesUnit() returns nullptr) OR the getters may throw on a failed item.
    // A null deref here is an SEH access violation that catch(...) does NOT catch under /EHsc and
    // that would escape into Qt and terminate the process, so null-CHECK every hop as well as guard.
    bool histogramEnabled = false;
    try {
        if (ci && IsDataItem(ci) && !AsDataItem(ci)->HasVoidDomainGuarantee()) {
            auto avu = AsDataItem(ci)->GetAbstrValuesUnit();
            auto vt = avu ? avu->GetValueType() : nullptr;
            histogramEnabled = vt && vt->IsNumericOrBool();
        }
    }
    catch (...) {
        catchException(false); // swallow: don't enable the action, don't disrupt the UI update
    }
    m_histogramview_action->setEnabled(histogramEnabled);
    m_scatterview_action->setEnabled(histogramEnabled);
    m_lineview_action->setEnabled(histogramEnabled);
    m_barview_action->setEnabled(histogramEnabled);
    m_pieview_action->setEnabled(histogramEnabled);
    m_statistics_action->setEnabled(dataActionable && IsDataItem(ci));
    m_process_schemes_action->setEnabled(true);
    m_update_treeitem_action->setEnabled(true);
    m_invalidate_action->setEnabled(true);
    m_update_subtree_action->setEnabled(true);
    m_edit_config_source_action->setEnabled(true);
    
    try {
        if (ci && !FindURL(ci).empty())
            m_metainfo_page_action->setEnabled(true);
        else
            m_metainfo_page_action->setDisabled(true);
    }
    catch (...) {
        // Deliberately the opposite of the chart actions above: those need a resolved values unit,
        // while a URL that cannot be evaluated now may still resolve later; keep the page reachable.
        m_metainfo_page_action->setEnabled(true);
    }
}

void MainWindow::updateTreeItemVisitHistory() const {
    auto current_index = m_treeitem_visit_history->currentIndex();
    if (current_index < m_treeitem_visit_history->count()-1) { // current index is not at the end, remove all forward items 
        for (int i=m_treeitem_visit_history->count() - 1; i > current_index; i--)
            m_treeitem_visit_history->removeItem(i);
    }

    m_treeitem_visit_history->addItem(m_current_item->GetFullName().c_str());
    m_treeitem_visit_history->setCurrentIndex(m_treeitem_visit_history->count()-1);
}

void MainWindow::setCurrentTreeItem(TreeItem* target_item, bool update_history) 
{
    if (m_current_item.get() == target_item)
        return;

    if (!target_item)
        return;

    // central funnel reached from many Qt paths (tree selection, address bar, back/forward,
    // stepToFailReason): the TreeItem queries here (GetTSF, GetFullName, ...) and the
    // currentItemChanged listeners can throw; guard so nothing escapes into Qt's dispatch.
    try {
        MG_CHECK(!m_root || !target_item || isAncestor(m_root.get(), target_item));
        if (target_item && !m_dms_model->show_hidden_items) {
            if (target_item->GetTSF(TSF_InHidden)) {
                const TreeItem* visible_parent = target_item;
                while (visible_parent && visible_parent->GetTSF(TSF_InHidden))
                    visible_parent = visible_parent->GetTreeParent().get();
                reportF(MsgCategory::other, SeverityTypeID::ST_Warning, "cannot set '{0}' as Current Item, as it is a hidden sub-item of '{1}'"
                    "\nHint: you can make hidden items visible in the Settings->GUI Options Dialog, or start the GUI with the /SA command line option"
                    , target_item->GetFullName().c_str()
                    , visible_parent ? visible_parent->GetFullName().c_str() : "a hidden root"
                );
                return;
            }
        }

        m_current_item = make_shared_tree(target_item, existing_obj{});

        // update actions based on new current item
        updateActionsForNewCurrentItem();

        if (m_address_bar) {
            if (m_current_item)
                m_address_bar->setText(m_current_item->GetFullName().c_str());
            else
                m_address_bar->setText("");
        }

        if (update_history)
            updateTreeItemVisitHistory();

        m_treeview->setNewCurrentItem(target_item);
        m_treeview->scrollTo(m_treeview->currentIndex(), QAbstractItemView::ScrollHint::EnsureVisible);
        emit currentItemChanged();
        reportF(MsgCategory::commands, SeverityTypeID::ST_MinorTrace, "ActivateItem {}", m_current_item->GetFullName());
    }
    catch (...) {
        catchAndReportException();
    }
}

#include <QFileDialog>

void MainWindow::fileOpen() {
    auto cfg_dir = SharedStr("");
    if (m_root)
        cfg_dir = AbstrStorageManager::Expand(m_root.get(), SharedStr("%configDir%"));
    else {
        if (!m_recent_file_entries.empty()) {
            auto recent_file_widget = dynamic_cast<DmsRecentFileEntry*>(m_recent_file_entries.at(0));
            cfg_dir = recent_file_widget->m_cfg_file_path.c_str();
        }
    }

    auto configFileName = QFileDialog::getOpenFileName(this, "Open configuration", cfg_dir.c_str(), "*.dms");
#ifdef _WIN32
    configFileName = configFileName.toLower();
#endif

    if (configFileName.isEmpty())
        return;

    if (GetRegStatusFlags() & RSF_EventLog_ClearOnLoad)
        m_eventlog_model->clear();

    LoadConfig(configFileName.toUtf8().data());
}

// The configuration that File > Reopen falls back to when nothing is loaded: the top of the
// recent-files list, which LoadConfigImpl keeps in sync with the LastConfigFile registry value.
// Not filtered through IsSafeAutoLoadPath: reopening is an explicit gesture of this session and
// is equivalent to clicking that same first entry in the recent-files menu; the filter guards the
// silent startup path only.
auto MainWindow::lastConfigPath() const -> SharedStr {
    if (!m_recent_file_entries.empty())
        if (auto* recent_file_widget = dynamic_cast<DmsRecentFileEntry*>(m_recent_file_entries.at(0)))
            return recent_file_widget->m_cfg_file_path;
    return GetGeoDmsRegKey(dms_params::reg_key_LastConfigFile);
}

void MainWindow::reopen() {
    // With no configuration loaded (the default startup state since #1162), Alt+R opens the last
    // one instead of feeding an empty path to CreateTreeFromConfiguration, which used to raise an
    // error dialog.
    auto configToLoad = m_currConfigFileName;
    if (configToLoad.empty())
        configToLoad = lastConfigPath();
    if (configToLoad.empty()) {
        reportF(MsgCategory::commands, SeverityTypeID::ST_Warning,
            "Reopen: no configuration is loaded and no recent configuration is known");
        return;
    }

    auto cip = m_address_bar->text();
    
    reportF(MsgCategory::commands, SeverityTypeID::ST_MajorTrace, "Reopen configuration");

    if (GetRegStatusFlags() & RSF_EventLog_ClearOnReLoad)
        m_eventlog_model->clear();

    LoadConfig(configToLoad.c_str(), cip.toUtf8());
}

void OnVersionComponentVisit(ClientHandle clientHandle, UInt32 componentLevel, CharPtr componentName) {
    auto& stream = *reinterpret_cast<FormattedOutStream*>(clientHandle);
    while (componentLevel)
    {
        stream << "-  ";
        componentLevel--;
    }
    for (char ch; (ch = *componentName); ++componentName)
        if (ch == '\n')
            stream << "; ";
        else
            stream << ch;
    stream << '\n';
}

auto getGeoDMSAboutText() -> std::string {
    VectorOutStreamBuff buff;
    FormattedOutStream stream(&buff, FormattingFlags::None);

    stream << DMS_GetVersion();
    stream << ", Copyright (c) Object Vision b.v.\n";
    DMS_VisitVersionComponents(&stream, OnVersionComponentVisit);
    return { buff.GetData(), buff.GetDataEnd() };
}

void MainWindow::aboutGeoDms() {
    auto dms_about_text = getGeoDMSAboutText();
    dms_about_text += "- GeoDms icon obtained from: World icons created by turkkub-Flaticon https://www.flaticon.com/free-icons/world";
    QMessageBox::about(this, tr("About GeoDms"),
            tr(dms_about_text.c_str()));
}

void MainWindow::splashScreen() {
    assert(IsMainThread());
    auto splash = showSplashScreen();
    QTimer::singleShot(3000, this, // with this as context the splash is released with the window when the process exits within 3 s
        [splashHandle = std::move(splash)]() 
        { 
            splashHandle->close(); 
        }
    );
}

void MainWindow::wiki() {
    QDesktopServices::openUrl(QUrl("https://geodms.nl", QUrl::TolerantMode));
}

DmsConfigTextButton::DmsConfigTextButton(const QString& text, QWidget* parent)
    : QPushButton(text, parent) {}

void DmsConfigTextButton::paintEvent(QPaintEvent* event) {
    QStylePainter p(this);
    QStyleOptionButton option;
    initStyleOption(&option);
    option.state |= QStyle::State_MouseOver;
    p.drawControl(QStyle::CE_PushButton, option);
}

DmsRecentFileEntry::DmsRecentFileEntry(size_t index, WeakStr dms_file_full_path, QObject* parent)
    : QAction(parent) {
    m_cfg_file_path = dms_file_full_path;
    setMenuIndex(index);
}

// The visible number and its Alt-accelerator follow the entry's position in the File menu, which
// shifts as configurations are opened and as entries are pinned or unpinned.
void DmsRecentFileEntry::setMenuIndex(size_t index) {
    m_index = index;

    std::string preprending_spaces = index < 9 ? "   &" : "  ";
    std::string menu_text = preprending_spaces + std::to_string(index + 1) + ". " + std::string(ConvertDosFileName(m_cfg_file_path).c_str());
    setText(menu_text.c_str());
}

void DmsRecentFileEntry::showRecentFileContextMenu(QPoint pos) {
    auto main_window = MainWindow::TheOne();
    
    // Resolve the entry the cursor is on before building the menu: the pin item is labelled after
    // that entry's state, and it is the entry both actions must operate on.
    auto active_action = main_window->m_file_menu->activeAction();
    auto dms_recent_file_entry = dynamic_cast<DmsRecentFileEntry*>(active_action);
    if (!dms_recent_file_entry)
        return;

    std::unique_ptr<QMenu> recent_file_context_menu = std::make_unique<QMenu>();
    std::unique_ptr<QAction> pin_action = std::make_unique<QAction>(QPixmap(":/res/images/TB_toggle_palette.bmp"),
        dms_recent_file_entry->m_is_pinned ? "unpin" : "pin", this);
    std::unique_ptr<QAction> remove_action = std::make_unique<QAction>(QPixmap(":/res/images/EL_clear.bmp"), "remove", this);
    recent_file_context_menu->addAction(pin_action.get());
    recent_file_context_menu->addAction(remove_action.get());

    connect(pin_action.get(), &QAction::triggered, dms_recent_file_entry, &DmsRecentFileEntry::onTogglePinRecentFileEntry);
    connect(remove_action.get(), &QAction::triggered, dms_recent_file_entry, &DmsRecentFileEntry::onDeleteRecentFileEntry);
    recent_file_context_menu->exec(pos);
}

bool DmsRecentFileEntry::eventFilter(QObject* obj, QEvent* event) {
    if (event->type() == QEvent::MouseButtonPress) {
        auto mouse_event = dynamic_cast<QMouseEvent*>(event);
        if (mouse_event && mouse_event->button()==Qt::MouseButton::RightButton) {
            showRecentFileContextMenu(mouse_event->globalPos());
            return true;
        }
    }

    return QAction::eventFilter(obj, event);
}

bool DmsRecentFileEntry::event(QEvent* e) {
    return QAction::event(e);
}

// Both of these deliberately leave the File menu open, so that a list that has grown long can be
// tidied up in one visit instead of one visit per entry. That is only safe because neither one
// destroys an entry or reorders the list: they act on this entry by pointer rather than by index,
// so the positions the other entries still carry cannot go stale underneath them.
void DmsRecentFileEntry::onDeleteRecentFileEntry() {
    MainWindow::TheOne()->removeRecentFileEntry(this);
}

void DmsRecentFileEntry::onTogglePinRecentFileEntry() {
    MainWindow::TheOne()->togglePinOfEntry(this);
}

void DmsRecentFileEntry::onFileEntryPressed() const {
    auto main_window = MainWindow::TheOne();

    if (GetRegStatusFlags() & RSF_EventLog_ClearOnLoad)
        main_window->m_eventlog_model->clear();
    main_window->m_file_menu->close();
    main_window->LoadConfig(m_cfg_file_path.c_str());
    main_window->saveRecentFileActionToRegistry();
}

void MainWindow::scheduleUpdateToolbar() {
    assert(IsMainThread());

    if (m_UpdateToolbarRequestPending || g_IsTerminating)
        return;

    m_UpdateToolbarRequestPending = true;
    QTimer::singleShot(0, this, // with this as context Qt discards the callback when the window is gone, whatever g_IsTerminating says
        [this]()
        {
            if (g_IsTerminating)
                return;
            m_UpdateToolbarRequestPending = false;
            this->updateToolbar();
        }
    );
}

void MainWindow::updateDetailPagesToolbar() {
    if (m_detail_pages->isHidden())
        return;
    
    m_toolbar->addAction(m_general_page_action.get());
    m_toolbar->addAction(m_explore_page_action.get());
    m_toolbar->addAction(m_properties_page_action.get());
    m_toolbar->addAction(m_configuration_page_action.get());
    m_toolbar->addAction(m_sourcedescr_page_action.get());
    m_toolbar->addAction(m_metainfo_page_action.get());
    // detail pages buttons
    QWidget* spacer = new QWidget(this);
    spacer->setFocusPolicy(Qt::FocusPolicy::NoFocus);
    spacer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    m_dms_toolbar_spacer_action.reset( m_toolbar->insertWidget(m_general_page_action.get(), spacer) );
}

void MainWindow::updateToolbar() {
    updateDmsToolbar();
}

bool MainWindow::event(QEvent* event) {
    // Hide the singleton QToolTip whenever the main window is deactivated,
    // moved, or resized. QToolTip otherwise stays visible across all three,
    // floating over other applications or detaching from the spot it was
    // anchored to. QToolTip::hideText() is a cheap no-op when no tooltip
    // is currently shown, so calling it on every Move/Resize tick is fine.
    switch (event->type()) {
    case QEvent::WindowDeactivate:
    case QEvent::Move:
    case QEvent::Resize:
        QToolTip::hideText();
        break;
    default:
        break;
    }

    // Keep the stored window placement in step with the window itself, so it survives a session
    // that never reaches ~MainWindow. See persistWindowGeometry().
    switch (event->type()) {
    case QEvent::Show:
        m_window_was_shown = true;
        break;
    case QEvent::Move:
    case QEvent::Resize:
    case QEvent::WindowStateChange:
        scheduleWindowGeometrySave();
        break;
    default:
        break;
    }

    if (event->type() == QEvent::WindowActivate && !s_errorWindowActivationCount)
    {
        // Restore keyboard focus to the active data view's native HWND after the app is re-activated, so the
        // MapView keeps receiving Shift+arrows etc. without an extra click. The map's native child holds the
        // real Win32 focus, which Qt reports back as the QDmsViewArea itself -- so the old focusWidget()==nullptr
        // guard was too strict: after an alt-tab back focusWidget() is the QDmsViewArea (non-null) and the
        // restore never fired (the user had to Tile/Cascade to recover). Now only skip when the user
        // deliberately focused a DIFFERENT Qt widget (treeview/editor/dock) to reactivate; restore when nothing
        // is focused or focus is the map subwindow (or a child of it). Deferred so it runs after activation settles.
        QTimer::singleShot(0, this,
            [this]()
            {
                if (g_IsTerminating)
                    return;
                auto* va = dynamic_cast<QDmsViewArea*>(m_mdi_area ? m_mdi_area->activeSubWindow() : nullptr);
                if (!va)
                    return;
                auto* fw = QApplication::focusWidget();
                if (fw && fw != va && !va->isAncestorOf(fw))
                    return;
                va->VH_SetFocus();
            }
        );

        QTimer::singleShot(0, this,
            [=, this]()
            {
                if (g_IsTerminating)
                    return;
                auto vos = ReportChangedFiles();
                if (vos.CurrPos())
                {
                    auto changed_files = std::string(vos.GetData(), vos.GetDataEnd());
                    m_file_changed_window->setFileChangedMessage(changed_files);

                    // now allow MsgQueue to process GUI events, such TreeView item activation, 
                    // that initiated the WindowActivate, before showing the FileChangedWindow
                    QTimer::singleShot(0, this, 
                        [=, this]()
                        {
                            if (g_IsTerminating)
                                return;
                            m_file_changed_window->show();
                        }
                    );
                }
            }
        );
    }

    // Let the base class process the event first so the dock layout is updated.
    bool result = QMainWindow::event(event);

    // After the layout has settled, drive docks back to their default width
    // whenever the window is being made wider after a squeeze.
    if (event->type() == QEvent::Resize && m_dock_restore_timer
            && m_treeview_dock && m_detailpages_dock) {
        auto* re = static_cast<QResizeEvent*>(event);
        if (re->oldSize().width() > 0) {
            int tv_w = m_treeview_dock->width();
            int dp_w = m_detailpages_dock->width();
            bool grew  = re->size().width() > re->oldSize().width();
            bool shrank = re->size().width() < re->oldSize().width();

            // Window shrink compressed the docks -- remember this
            if (shrank && (tv_w < 290 || dp_w < 290))
                m_dock_was_compressed = true;

            // Both docks fully restored -- stop trying
            if (tv_w >= 290 && dp_w >= 290)
                m_dock_was_compressed = false;

            // On every grow step while compressed: fire resizeDocks
            if (grew && m_dock_was_compressed)
                m_dock_restore_timer->start();
        }
    }

    return result;
}

void MainWindow::openConfigSourceDirectly(std::string_view filename, std::string_view line, std::string_view column) {
    if (filename.empty() || line.empty())
        return;

    // Normalize the path to forward slashes for %F: editors on Windows accept '/', and it
    // matches VS Code's canonical document URI so repeated jumps reuse the already-open tab
    // instead of opening duplicates (the VS-Code-specific fix from #1125, now applied for
    // every editor rather than special-cased).
    std::string filename_fwd_style = ConvertDmsFileNameAlways(SharedStr(filename.data())).c_str();
    for (char& c : filename_fwd_style)
        if (c == '\\')
            c = '/';

    // The editor is always launched from the single, user-editable command line stored
    // under DmsEditor (Application + Parameters); we no longer remember an editor "type".
    std::string commandTemplate = GetGeoDmsRegKey("DmsEditor").c_str();
    if (commandTemplate.empty())
        return;

    // 1. Substitute %F / %L / %C as before #1125, then 2. expand %projDir% and other
    //    %placeholder% values via AbstrStorageManager::Expand (needs TreeItem context).
    std::string filled = fillOpenConfigSourceCommand(commandTemplate, filename_fwd_style,
                                                     std::string(line), std::string(column));
    const TreeItem* ti = getCurrentTreeItemOrRoot();
    std::string expandedCmd = ti
        ? AbstrStorageManager::Expand(ti, SharedStr(filled.c_str())).c_str()
        : AbstrStorageManager::Expand("", filled.c_str()).c_str();

    launchEditorCommandLine(expandedCmd);
}

void MainWindow::openConfigSourceFor(const TreeItem* context) {
    if (!context)
        return;
    auto filename = ConvertDmsFileNameAlways(context->GetConfigFileName());
    std::string line   = std::to_string(context->GetConfigFileLineNr());
    std::string column = std::to_string(context->GetConfigFileColNr());
    openConfigSourceDirectly(filename.c_str(), line, column);
}

void MainWindow::openConfigSource() {
    openConfigSourceFor( getCurrentTreeItemOrRoot() );
}

void MainWindow::openConfigRootSource() {
    openConfigSourceFor( getRootTreeItem() );
}

TIC_CALL BestItemRef TreeItem_GetErrorSourceCaller(const TreeItem* src);

void MainWindow::focusAddressBar() const {
    m_address_bar->setFocus();
    m_address_bar->selectAll();
}

void MainWindow::stepToFailReason() {
    // shortcut slot (F2): inspecting fail state and navigating to the error source can throw.
    try {
        auto ti = getCurrentTreeItem();
        if (!ti)
            return;

        if (!WasInFailed(ti))
            return;

        SuspendTrigger::Resume();

        BestItemRef result = TreeItem_GetErrorSourceCaller(ti);
        if (result.first) {
            if (result.first->IsCacheItem())
                return;

            setCurrentTreeItem(const_cast<TreeItem*>(result.first.get()));
        }

        if (!result.second.empty()) {
            auto textWithUnfoundPart = m_address_bar->text() + " " + result.second.c_str();
            m_address_bar->setText(textWithUnfoundPart);
        }
    }
    catch (...) {
        catchAndReportException();
    }
}

void MainWindow::runToFailReason() {
    // shortcut slot (Shift+F2): the loop condition WasFailed() and stepToFailReason() can throw.
    try {
        auto current_ti = getCurrentTreeItem();
        while (current_ti && current_ti->WasFailed()) {
            stepToFailReason();
            auto new_ti = getCurrentTreeItem();
            if (current_ti == new_ti)
                break;
            current_ti = new_ti;
        }
    }
    catch (...) {
        catchAndReportException();
    }
}

void MainWindow::visual_update_treeitem() {
    createView(ViewStyle::tvsUpdateItem);
}

void MainWindow::visual_update_subtree() {
    createView(ViewStyle::tvsUpdateTree);
}

void MainWindow::toggle_treeview() const {
    bool isVisible = m_treeview_dock->isVisible();
    m_treeview_dock->setVisible(!isVisible);
}

void MainWindow::toggle_detailpages() const {
    m_detail_pages->toggle(m_detail_pages->m_last_active_detail_page);
}

void MainWindow::toggle_eventlog() const {
    bool isVisible = m_eventlog_dock->isVisible();
    m_eventlog_dock->setVisible(!isVisible);
}

void MainWindow::toggle_toolbar() const {
    if (!m_toolbar)
        return; // when there is no DataView opened, there is also no (in)visible toolbar

    bool isVisible = m_toolbar->isVisible();
    m_toolbar->setVisible(!isVisible);
}

void MainWindow::toggle_currentitembar() const {
    bool isVisible = m_address_bar_container->isVisible();
    m_address_bar_container->setVisible(!isVisible);
}

void MainWindow::gui_options() {
    // Modal
    try {
        auto optionsWindow = new DmsGuiOptionsWindow(this);
        optionsWindow->show();
    }
    catch (...) {
        catchAndReportException();
    }
}

void MainWindow::advanced_options() {
    // Modal
    try {
        auto optionsWindow = new DmsLocalMachineOptionsWindow(this);
        optionsWindow->show();
    }
    catch (...) {
        catchAndReportException();
    }
}

void MainWindow::config_options() {
    // the DmsConfigOptionsWindow ctor reads the config tree (overridable options) and can throw.
    try {
        auto optionsWindow = new DmsConfigOptionsWindow(this);
        optionsWindow->show();
    }
    catch (...) {
        catchAndReportException();
    }
}

void MainWindow::code_analysis_set_source() {
   try {
       TreeItem_SetAnalysisSource(getCurrentTreeItem());
   }
   catch (...) {
       auto errMsg = catchException(false);
       MainWindow::TheOne()->reportErrorAndTryReload(errMsg);
   }
}

void MainWindow::code_analysis_set_target() {
    try {
        TreeItem_SetAnalysisTarget(getCurrentTreeItem(), true);
    }
    catch (...) {
        auto errMsg = catchException(false);
        reportErrorAndTryReload(errMsg);
    }
}

void MainWindow::code_analysis_add_target() {
    try {
        TreeItem_SetAnalysisTarget(getCurrentTreeItem(), false);
    }
    catch (...) {
        auto errMsg = catchException(false);
        reportErrorAndTryReload(errMsg);
    }
}

void MainWindow::code_analysis_clr_targets() {
    TreeItem_SetAnalysisSource(nullptr);
}

bool MainWindow::reportErrorAndAskToReload(ErrMsgPtr error_message_ptr) {
    // In a test script run nobody closes the modal dialog, so the run would hang on it. The error
    // becomes a script error instead, which the log shows and which makes the run exit with 1, and
    // no reload is done (#1424).
    if (IsTestScriptRun()) {
        reportErr(error_message_ptr->GetAsText().c_str());
        return false;
    }

    VectorOutStreamBuff buffer;
    auto streamType = OutStreamBase::ST_HTM;
    auto msgOut = XML_OutStream_Create(&buffer, streamType, "", calcRulePropDefPtr);

    *msgOut << *error_message_ptr;
    buffer.WriteByte(0);

    if (s_errorWindowActivationCount)
        return false;
    DynamicIncrementalLock lock(s_errorWindowActivationCount);

    TheOne()->m_error_window->setErrorMessageHtml(buffer.GetData());
    auto dialogResult = TheOne()->m_error_window->exec();
    if (dialogResult == -1) // this appears to be the result when exec is called recursively.
        return false;
    if (dialogResult == QDialog::DialogCode::Rejected)
        return false;
    assert(dialogResult == QDialog::DialogCode::Accepted);
    return true;
}

void MainWindow::reportErrorAndTryReload(ErrMsgPtr error_message_ptr) {
    bool doReload = reportErrorAndAskToReload(std::move(error_message_ptr));
    if (doReload)
        TheOne()->reopen();
}

void MainWindow::exportPrimaryData() {
    openExportPrimaryDataDialog(getCurrentTreeItem());
}

void MainWindow::openExportPrimaryDataDialog(const TreeItem* exportItem) {
    if (!exportItem)
        return;

    if (!m_export_window)
        m_export_window = new DmsExportWindow(this);

    m_export_window->prepare(exportItem);
    m_export_window->show();
}

// Export Primary Data on the current item, pressing Export with the settings the dialog
// proposes itself: the "use defaults" path a modeller takes, made available to a /T test
// script (verb ExportPrimaryData) so an export can be checked without a mouse.
//
// The verb arrives on the test-script thread, on Windows as a cross-thread SendMessage, so a
// direct call would run the dialog inside a window procedure. It does not survive that: asking
// an item for its view style flags parks the thread on work that only the event loop finishes,
// and no event loop runs while a window procedure does. Queue the whole thing, so it runs from
// the event loop the way the menu entry does; the WAIT that follows the verb in the script
// gives it its turn.
void MainWindow::exportPrimaryDataWithDialogDefaults() {
    QMetaObject::invokeMethod(this, [this]() {
        auto exportItem = getCurrentTreeItem();
        if (!exportItem)
            return;

        openExportPrimaryDataDialog(exportItem);
        if (!m_export_window)
            return;

        m_export_window->exportActiveTabInfoOrCloseAfterExport();
        m_export_window->hide();
    }, Qt::QueuedConnection);
}

StaticLateTokenID s_ViewToken("View");

void MainWindow::createView(ViewStyle viewStyle, ChartKind chartKind) {
    try {
        // openErrorOnFailedCurrentItem() inspects the item's fail state and can throw;
        // keep it inside the guard so it cannot escape into the action-slot dispatch.
        if (openErrorOnFailedCurrentItem())
            return;

        auto currItem = getCurrentTreeItem();
        if (!currItem)
            return;

        auto desktopItem = GetDefaultDesktopContainer(m_root.get()); // rootItem->CreateItemFromPath("DesktopInfo");
        auto viewContextItem = desktopItem->CreateItem(UniqueName(desktopItem, s_ViewToken));

        // seed the chart kind on the view context so ChartDataView::AddLayer builds the right layer
        if (viewStyle == ViewStyle::tvsHistogram)
            SetViewContextChartKind(viewContextItem.get(), chartKind);

        SuspendTrigger::Resume();

        auto dms_mdi_subwindow = std::make_unique<QDmsViewArea>(m_mdi_area.get(), viewContextItem.get(), currItem, viewStyle); // viewContextItem owned by desktopItem (parent); DataView only borrows it
        dms_mdi_subwindow->setFocusPolicy(Qt::FocusPolicy::ClickFocus);
        connect(dms_mdi_subwindow.get(), &QDmsViewArea::windowStateChanged, dms_mdi_subwindow.get(), &QDmsViewArea::onWindowStateChanged);

        auto dms_view_window_icon = getIconFromViewstyle(viewStyle, chartKind);
        dms_mdi_subwindow->setWindowIcon(dms_view_window_icon);
        m_mdi_area->addDmsSubWindow(dms_mdi_subwindow.get());
        dms_mdi_subwindow.release();
    }
    catch (...) {
        auto errMsg = catchException(false);
        reportErrorAndTryReload(errMsg);
    }
}

void MainWindow::defaultViewOrAddItemToCurrentView() {
    try {
        if (auto active_mdi_subwindow = dynamic_cast<QDmsViewArea*>(m_mdi_area->activeSubWindow()))
        {
            if (active_mdi_subwindow->getDataView()->CanContain(m_current_item.get()))
            {
                SHV_DataView_AddItem(active_mdi_subwindow->getDataView().get(), m_current_item.get(), false);
                return;
            }
        }
        defaultView();
    }
    catch (...) {
        auto errMsg = catchException(false);
        reportErrorAndTryReload(errMsg);
    }
}

// The view that defaultView() will open on this item, or tvsDefault when it can deduce none.
// Kept here rather than inside defaultView because the Default View action's icon is set from it
// (issue #1220): that entry is an action and not a category, so it shows the icon of the Table or
// the Map entry beside it -- whichever view it is actually going to create.
// A class-break attribute (DialogType "class_breaks") that cannot be shown on a map gets
// tvsClassificationEdit and opens in the palette editor, see createPaletteEditorView. A palette
// (an attribute whose DialogType names a colour aspect, tvsPaletteEdit) opens in a table, which
// shows its colours: SHV_DataView_Create makes the palette editor only on a view context that is
// itself a data item, and createView gives every view a new, empty one (#1440).
auto MainWindow::defaultViewStyleOf(const TreeItem* ti) const -> ViewStyle {
    auto viewstyle = ti ? SHV_GetDefaultViewStyle(ti) : ViewStyle::tvsDefault;
    if (viewstyle == ViewStyle::tvsPaletteEdit)
        viewstyle = ViewStyle::tvsTableView;
    return viewstyle;
}

void MainWindow::defaultView() {
    auto currItem = getCurrentTreeItem();
    if (!currItem)
        return;

    reportF(MsgCategory::commands, SeverityTypeID::ST_MajorTrace, "defaultView // for item {}", currItem->GetFullName());
    auto default_view_style = defaultViewStyleOf(m_current_item.get());
    if (default_view_style == ViewStyle::tvsDefault) {
        reportF(MsgCategory::other, SeverityTypeID::ST_Error, "Unable to deduce viewstyle for item {}, no view created.", currItem->GetFullName());
        return;
    }
    if (default_view_style == ViewStyle::tvsClassificationEdit) {
        createPaletteEditorView();
        return;
    }
    createView(default_view_style);
}

// The palette editor on the current item, a class-break attribute: its rows are the classes of the
// attribute's domain, and the values unit of the attribute stands in for the theme that the legend
// of a map would give (#1443). SHV_EditPaletteView_Create, the function that the Delphi GUI called
// for its entry "Edit Classification and Palette", makes its own view context under the desktop, as
// the palette editor of a legend does, and has its window made through CC_CreateMdiChild, so this
// does not go through createView.
void MainWindow::createPaletteEditorView() {
    try {
        if (openErrorOnFailedCurrentItem())
            return;

        auto currItem = getCurrentTreeItem();
        if (!currItem)
            return;

        auto desktopItem = GetDefaultDesktopContainer(m_root.get());
        SuspendTrigger::Resume();
        if (!SHV_EditPaletteView_Create(desktopItem, currItem, nullptr))
            throwErrorF("CreateView", "Cannot create the palette editor for '{}'", currItem->GetFullName().c_str());

        reportF(MsgCategory::commands, SeverityTypeID::ST_MinorTrace, "Open palette editor for item {}", currItem->GetFullName());
    }
    catch (...) {
        auto errMsg = catchException(false);
        reportErrorAndTryReload(errMsg);
    }
}

void MainWindow::mapView() {
    auto currItem = getCurrentTreeItem();
    if (!currItem)
        return;
    reportF(MsgCategory::commands, SeverityTypeID::ST_MajorTrace, "mapview // for item {}", currItem->GetFullName());
    createView(ViewStyle::tvsMapView);
}

void MainWindow::tableView() {
    auto currItem = getCurrentTreeItem();
    if (!currItem)
        return;
    reportF(MsgCategory::commands, SeverityTypeID::ST_MajorTrace, "tableView // for item {}", currItem->GetFullName());
    createView(ViewStyle::tvsTableView);
}

void MainWindow::histogramChartView() {
    auto currItem = getCurrentTreeItem();
    if (!currItem)
        return;
    reportF(MsgCategory::commands, SeverityTypeID::ST_MajorTrace, "histogramChartView // for item {}", currItem->GetFullName());
    createView(ViewStyle::tvsHistogram, ChartKind::Histogram);
}

void MainWindow::scatterChartView() {
    auto currItem = getCurrentTreeItem();
    if (!currItem)
        return;
    reportF(MsgCategory::commands, SeverityTypeID::ST_MajorTrace, "scatterChartView // for item {}", currItem->GetFullName());
    createView(ViewStyle::tvsHistogram, ChartKind::Scatter);
}

void MainWindow::lineChartView() {
    auto currItem = getCurrentTreeItem();
    if (!currItem)
        return;
    reportF(MsgCategory::commands, SeverityTypeID::ST_MajorTrace, "lineChartView // for item {}", currItem->GetFullName());
    createView(ViewStyle::tvsHistogram, ChartKind::Line);
}

void MainWindow::barChartView() {
    auto currItem = getCurrentTreeItem();
    if (!currItem)
        return;
    reportF(MsgCategory::commands, SeverityTypeID::ST_MajorTrace, "barChartView // for item {}", currItem->GetFullName());
    createView(ViewStyle::tvsHistogram, ChartKind::Bar);
}

void MainWindow::pieChartView() {
    auto currItem = getCurrentTreeItem();
    if (!currItem)
        return;
    reportF(MsgCategory::commands, SeverityTypeID::ST_MajorTrace, "pieChartView // for item {}", currItem->GetFullName());
    createView(ViewStyle::tvsHistogram, ChartKind::Pie);
}

void geoDMSContextMessage(ClientHandle clientHandle, CharPtr msg) {
    assert(IsMainThread());
    auto mw = MainWindow::TheOne();
    if (mw)
        mw->setStatusMessage(msg);
    return;
}

bool MainWindow::CloseConfig() {
    TreeItem_SetAnalysisSource(nullptr); // clears all code-analysis coding

    // Close AND destroy all dms views and value-info windows BEFORE the EnableAutoDelete()
    // drain below. These are WA_DeleteOnClose widgets whose destructors release the item
    // interest they hold (DataView themes/columns, value-info study objects) -- and each
    // of-interest item holds a share of s_SessionUsageCounter, which the drain waits on.
    // close() alone only schedules a DEFERRED delete; on the app-exit path CloseConfig runs
    // after the event loop ended, so nothing would ever process those deletions and the drain
    // deadlocks. (Seen hanging the Linux GUI unit tests; on Windows the native DmsView HWND
    // teardown happened to release the DataView early, masking the ordering.) Deleting the
    // closed widgets synchronously makes teardown deterministic on both platforms; a pending
    // deleteLater for them is purged by ~QObject.
    bool has_active_dms_views = false;
    if (m_mdi_area) {
        const auto subWindows = m_mdi_area->subWindowList();
        has_active_dms_views = subWindows.size();
        for (auto* subWindow : subWindows)
        {
            // The calculation times window is owned by m_calculation_times_window and reused for
            // the next configuration: close it (its event filter takes it out of the MDI area), but
            // never delete it. Deleting it here left that unique_ptr dangling, so the next timing
            // report crashed in end_timing and ~MainWindow deleted it a second time.
            if (subWindow == m_calculation_times_window.get())
            {
                subWindow->close();
                continue;
            }
            if (subWindow->close())
                delete subWindow;
        }
    }
    const auto direct_children = this->findChildren<QWidget*>(Qt::FindDirectChildrenOnly);
    for (auto* widget : direct_children) {
        if (dynamic_cast<ValueInfoWindow*>(widget))
            if (widget->close())
                delete widget;
    }

    CancelMainThreadTasks();
    auto oldASyncCancelFunc = SetASyncContinueCheck([] 
        { 
            if (!IsMetaThread())
                throw task_canceled{};  
        }
    );
    auto _ = make_scoped_exit([oldASyncCancelFunc] {SetASyncContinueCheck(oldASyncCancelFunc);  });

    // reset all dms tree data
    if (m_root) {
        m_dms_model->reset();
        m_treeview->reset();

        m_dms_model->setRoot(nullptr);

        m_root->EnableAutoDelete(); // calls SessionData::ReleaseIt(m_root)
        m_root = nullptr;
        m_current_item.reset();
        m_current_item = nullptr;
    }

    SessionData::ReleaseCurr();
    scheduleUpdateToolbar();
    return has_active_dms_views;
}

// A recent-files entry is stored in exactly one form: '/' separators, as ConvertDosFileName
// produces (it also prefixes //SYSTEM/path with 'file:'), and on Windows lower-cased because
// the filesystem is case-insensitive there. Without a single stored form, one config reached
// along two spellings -- 'c:/dir/main.dms' and 'c:\Dir\Main.dms' -- lands in the list twice
// and no comparison can collapse the pair again; the menu even renders the two identically,
// since the label is built with ConvertDosFileName (#1034).
//
// The fold goes through QString rather than std::tolower over the bytes: tolower(char) is UB
// for the negative bytes of a UTF-8 path and folding those bytes one at a time corrupts the
// multi-byte sequence (cf. #1101), while an ASCII-only fold would leave case variants of a
// non-ASCII path as separate entries even though NTFS resolves them to one file.
SharedStr CanonicalConfigPath(WeakStr path)
{
    auto result = ConvertDosFileName(path);
#ifdef _WIN32
    auto lowered = QString::fromUtf8(result.c_str(), result.ssize()).toLower().toUtf8();
    result = SharedStr(CharPtrRange(lowered.constData(), lowered.constData() + lowered.size()));
#endif
    return result;
}

// Index of cfg in the menu list, or -1. Searches m_recent_file_entries rather than the registry
// value: the result is used to move() within that very list, so reading it from the other
// container is only right for as long as the two happen to stay in lock-step.
auto configIsInRecentFiles(WeakStr cfg, const QList<DmsRecentFileEntry*>& entries) -> Int32
{
    auto canonical_cfg = CanonicalConfigPath(cfg);
    Int32 pos = 0;
    for (auto* recent_file_entry : entries) {
        if (recent_file_entry && CanonicalConfigPath(recent_file_entry->m_cfg_file_path) == canonical_cfg)
            return pos;
        pos++;
    }

    return -1;
}

void MainWindow::cleanRecentFilesThatDoNotExistOrListedBefore() 
{
    std::set<SharedStr> listedFiles;

    auto recent_files_from_registry = GetGeoDmsRegKeyMultiString(dms_params::reg_key_RecentFiles);
    for (auto it_rf = recent_files_from_registry.begin(); it_rf != recent_files_from_registry.end();) 
    {
        // Rewrite to the canonical form before the duplicate test, so that entries left behind
        // by GeoDMS versions which stored the raw Windows path collapse onto their canonical
        // twin instead of shadowing it forever (#1034). This migrates the stored value as well:
        // the list is written back below, and this runs on every File-menu open.
        if (!it_rf->empty())
            *it_rf = CanonicalConfigPath(*it_rf);

		// see if we can keep this file in the recent files list
        if (!it_rf->empty() && !listedFiles.contains(*it_rf))
        {
            listedFiles.insert(*it_rf);
            if (strnicmp(it_rf->c_str(), "file:", 5) == 0)
            {
				++it_rf; // keep this one without checking existence
                continue;
            }
            auto dosFileName = ConvertDmsFileName(SharedStr(it_rf->c_str()));
            // dosFileName is UTF-8; std::filesystem::exists(const char*) on
            // MSVC interprets it as the active code page. Use the wchar_t*
            // overload so non-ASCII recent-file paths are recognised.
#if defined(_MSC_VER)
            bool fileExists = std::filesystem::exists(Utf8_2_wchar(dosFileName.c_str()).get());
#else
            bool fileExists = std::filesystem::exists(dosFileName.c_str());
#endif
            if (fileExists)
            {
                ++it_rf; // and this one
                continue;
            }

        }
		// delete duplicate or non existing entry
        it_rf = recent_files_from_registry.erase(it_rf);
    }
    SetGeoDmsRegKeyMultiString("RecentFiles", recent_files_from_registry);
}

// Renumbers the visible entries. Only their text changes, so this is safe while the File menu is
// on screen -- unlike layoutRecentFileMenuEntries(), which also reorders and re-adds the actions.
void MainWindow::renumberRecentFileEntries() {
    size_t index = 0;
    for (auto* recent_file_entry : m_recent_file_entries)
        if (recent_file_entry)
            recent_file_entry->setMenuIndex(index++);
}

void MainWindow::removeRecentFileEntry(DmsRecentFileEntry* entry) {
    if (!entry)
        return;
    auto index = m_recent_file_entries.indexOf(entry);
    if (index < 0)
        return;

    // No confirmation: this drops a path from a list, it does not touch the configuration, and
    // the cost of an accidental removal is opening that file once more. A prompt for every entry
    // made cleaning up a long list needlessly tedious.
    m_file_menu->removeAction(entry);
    m_recent_file_entries.removeAt(index);
    m_recent_file_entries_to_discard.push_back(entry); // deleted by the next updateFileMenu()
    saveRecentFileActionToRegistry();
    renumberRecentFileEntries(); // keep the numbering contiguous without rebuilding the menu
}

void MainWindow::saveRecentFileActionToRegistry() {
    std::vector<SharedStr> recent_files_as_std_strings;
    for (auto* recent_file_entry_candidate : m_recent_file_entries) {
        auto recent_file_entry = dynamic_cast<DmsRecentFileEntry*>(recent_file_entry_candidate);
        if (!recent_file_entry)
            continue;
        recent_files_as_std_strings.emplace_back(recent_file_entry->m_cfg_file_path);
    }
    SetGeoDmsRegKeyMultiString("RecentFiles", recent_files_as_std_strings);
}

void MainWindow::savePinnedFilesToRegistry() {
    std::vector<SharedStr> pinned_files;
    for (auto* recent_file_entry : m_recent_file_entries)
        if (recent_file_entry && recent_file_entry->m_is_pinned)
            pinned_files.emplace_back(recent_file_entry->m_cfg_file_path);
    SetGeoDmsRegKeyMultiString(dms_params::reg_key_PinnedFiles, pinned_files);
}

void MainWindow::togglePinOfEntry(DmsRecentFileEntry* recent_file_entry) {
    if (!recent_file_entry || !m_recent_file_entries.contains(recent_file_entry))
        return;

    recent_file_entry->m_is_pinned = !recent_file_entry->m_is_pinned;
    savePinnedFilesToRegistry();

    // Show the result straight away, because the entry does not move yet: only the icon changes
    // while the menu is open. Deliberately no updateFileMenu() here -- it deletes every entry,
    // including the one whose slot is running -- so the move into (or out of) the pinned block
    // happens at the next aboutToShow, as it did before.
    recent_file_entry->setIcon(recent_file_entry->m_is_pinned
        ? QIcon(QPixmap(":/res/images/TB_toggle_palette.bmp"))
        : QIcon());
}

void MainWindow::insertCurrentConfigInRecentFiles(WeakStr cfg) {
    auto cfg_index_in_recent_files = configIsInRecentFiles(cfg, m_recent_file_entries);
    if (cfg_index_in_recent_files == -1)
        cfg_index_in_recent_files = addRecentFilesEntry(cfg);

    // QList::move is undefined for an out-of-range index; a list that somehow went out of step
    // should leave the order alone for updateFileMenu() to rebuild, not corrupt the menu.
    if (cfg_index_in_recent_files >= 0 && cfg_index_in_recent_files < m_recent_file_entries.size()) {
        // Most-recently-used goes to the front of its own block: a pinned configuration stays
        // inside the pinned block, an unpinned one never jumps above it.
        auto* opened_entry = m_recent_file_entries.at(cfg_index_in_recent_files);
        Int32 target_index = 0;
        if (opened_entry && !opened_entry->m_is_pinned)
            while (target_index < m_recent_file_entries.size()
                && m_recent_file_entries.at(target_index)
                && m_recent_file_entries.at(target_index)->m_is_pinned)
                ++target_index;

        m_recent_file_entries.move(cfg_index_in_recent_files, target_index);
    }

    saveRecentFileActionToRegistry();
    updateFileMenu();
}

void MainWindow::LoadConfig(CharPtr configFilePath, CharPtr currentItemPath) {
    bool hadSubWindows = CloseConfig();
    SharedStr configFilePathStr(configFilePath);
    SharedStr currentItemPathStr(currentItemPath);

    QTimer::singleShot(hadSubWindows ? 100 : 0, this, 
        [=, this]()
        {
            if (g_IsTerminating)
                return;
            if (LoadConfigImpl(configFilePathStr.c_str()))
                QTimer::singleShot(0, this, 
                    [=, this]()
                    {
                        if (g_IsTerminating)
                            return;
                        m_address_bar->setPath(currentItemPathStr.c_str());
                    }
                );
        }
    );
}

// A configuration can ask for hidden items to be hidden (or shown) with a string parameter
// ConfigSettings/Overridable/ShowHiddenItems (issue #694), which is how the setting travels with a
// project instead of with the machine -- a demo configuration wants its scaffolding out of sight on
// whoever's laptop it is opened.
//
// Applied with SetCachedStatusFlag, not SetStatusFlag: the registry keeps holding the user's own
// preference, so the choice is not silently taken away from them, and every load of this
// configuration re-applies its value on top of it. That is what lets the user flip the checkbox
// during the session and still get the configuration's value back when they reopen it.
//
// A /SA or /CA on the command line was an explicit act for this one session and wins: an explicit
// /SA has to keep working on exactly the configurations that ship with hidden items hidden.
static void ApplyConfiguredShowHiddenItems(const TreeItem* configRoot, UInt32 cmdLineMask)
{
    assert(configRoot);

    if (cmdLineMask & RSF_AdminMode)
        return;

    SharedStr value;
    try {
        // Reading it calculates it, and a configuration is free to derive it from an expression
        // that fails. Whether a tree item is visible must never be the reason a configuration
        // refuses to open, so this stays a warning: the caller is inside the load's try block,
        // where an escaping exception becomes the "reload?" dialog.
        value = GetRegConfigSetting(configRoot, "ShowHiddenItems", "");
    }
    catch (...) {
        auto err = catchException(false);
        reportF(MsgCategory::other, SeverityTypeID::ST_Warning,
            "Ignoring the ShowHiddenItems setting, it could not be read: {}", err ? err->Why().c_str() : "unknown error");
        return;
    }

    if (value.empty())
        return;

    auto firstChar = *value.begin();
    if (firstChar == 'T' || firstChar == 't' || firstChar == '1')
        SetCachedStatusFlag(RSF_AdminMode, true);
    else if (firstChar == 'F' || firstChar == 'f' || firstChar == '0')
        SetCachedStatusFlag(RSF_AdminMode, false);
    else
        reportF(MsgCategory::other, SeverityTypeID::ST_Warning,
            "Ignoring ShowHiddenItems setting '{}': expected True or False", value.c_str());
}

bool MainWindow::LoadConfigImpl(CharPtr configFilePath) {
  retry:
    try {
        auto orgConfigFilePath = SharedStr(configFilePath);
        // ConvertDosFileName replaces back-slashes by dms style separators and prefixes //SYSTEM/path with 'file:'.
        // The name is made absolute before the current folder becomes that of the configuration, so that
        // a name relative to the folder GeoDMS was started in, with or without a folder part, still names
        // the same file for the load below, for the caption and for Reopen.
        m_currConfigFileName = ConvertDosFileName(orgConfigFilePath);
        if (!m_currConfigFileName.empty())
            m_currConfigFileName = MakeAbsolutePath(m_currConfigFileName.c_str());

        // A folder that is not there is left alone: the configuration file cannot be in it, and the load
        // below then reports that it cannot open the file, naming it. An empty folder part remains for a
        // file in the root folder, which needs no change of folder.
        auto folderName = splitFullPath(m_currConfigFileName.c_str());
        if (!folderName.empty() && strnicmp(folderName.c_str(), "file:", 5) != 0 && IsFileOrDirAccessible(folderName))
            SetCurrentDir(ConvertDmsFileNameAlways(std::move(folderName)).c_str());

        auto newRoot = CreateTreeFromConfiguration(m_currConfigFileName.c_str());

        m_root = make_shared_tree(newRoot, existing_obj{});
        if (m_root) {
            SharedStr configFilePathStr = CanonicalConfigPath(DelimitedConcat(ConvertDosFileName(GetCurrentDir()), ConvertDosFileName(m_currConfigFileName)));

            insertCurrentConfigInRecentFiles(configFilePathStr);
            SetGeoDmsRegKeyString("LastConfigFile", configFilePathStr.c_str());

            // Before the model is attached below: the m_dms_model->reset() at the end of this
            // function then builds the tree with the flag this configuration asked for already in
            // place, instead of building it twice.
            ApplyConfiguredShowHiddenItems(m_root.get(), s_CmdLineStatusFlagMask);
            m_dms_model->updateCachedDisplayFlags();

            m_treeview->setItemDelegate(new TreeItemDelegate(m_treeview));
            m_treeview->setModel(m_dms_model.get());
            m_treeview->setRootIndex(m_treeview->rootIndex().parent());
            m_treeview->scrollTo({});
        }
        else
            SessionData::ReleaseCurr();
    }
    catch (...) {
        m_dms_model->setRoot(nullptr);
        setCurrentTreeItem(nullptr);
        auto x = catchException(false);
        // A test script run has no one to close the modal dialog below, which blocks the main window,
        // and on Windows such a run did not end. There the failure is a script error instead, which the
        // log shows and which makes the run exit with 1 (#1380); the script goes on without a
        // configuration.
        if (IsTestScriptRun()) {
            reportErr(mgFormat2string("the configuration {} could not be loaded: {}", configFilePath, x->GetAsText().c_str()).c_str());
            return false;
        }
        // The dialog below shows the error but does not log it. Reported as well, it reaches the
        // event log and the session log.
        reportF(MsgCategory::other, SeverityTypeID::ST_Error, "The configuration {} could not be loaded: {}", configFilePath, x->GetAsText().c_str());
        bool reloadSucceeded = reportErrorAndAskToReload(x);
        if (!reloadSucceeded)
            return false;
        goto retry;
    }
    m_dms_model->setRoot(m_root.get());
    clearActionsForEmptyCurrentItem();
    
    updateCaption();
    m_dms_model->reset();
    m_eventlog->scrollToBottomThrottled();
    return true;
}

// TODO: clean-up specification of unused parameters at the calling sites, or do use them.
void MainWindow::OnViewAction(const TreeItem* tiContext, CharPtr sAction, Int32 /*nCode*/, Int32 /*x*/, Int32 /*y*/, bool /*doAddHistory*/, bool /*isUrl*/, bool /*mustOpenDetailsPage*/)
{
    assert(IsMainThread());
    MainWindow::TheOne()->doViewAction(const_cast<TreeItem*>(tiContext), sAction);
}

// issue #859: the colour picker for a palette entry, registered into Shv.dll, which links
// Qt core+gui without widgets and therefore cannot open a QColorDialog itself.
//
// DmsColor keeps *transparency* in its high byte (0 = opaque, 0xFF = fully transparent),
// which is the complement of a QColor alpha, and fully transparent is the DmsTransparent
// sentinel exactly, because the drawing code recognises transparency by that value.
//
// Only those two states render: every consumer of a palette colour either compares against
// that sentinel or CheckColor()s the value, which requires an all-zero high byte. The alpha
// slider is still shown, since it is how one asks a QColorDialog for transparency, but a
// partial alpha is snapped to the nearest state that can be honoured, with a warning saying
// so. Making a partial alpha render is a drawing-layer change -- GdiDrawContext blends only
// in FillRect, not in DrawPolygon / DrawPolyline / TextOut -- and belongs in its own issue.
bool MainWindow::OnChooseColor(DmsColor* rgb, DmsColor* custColors, UInt32 nrCustColors, void* parentWindowHandle)
{
    assert(IsMainThread());
    assert(rgb);

    QWidget* parent = nullptr;
#if defined(_WIN32)
    if (parentWindowHandle)
        parent = QWidget::find(reinterpret_cast<WId>(parentWindowHandle));
#endif
    if (!parent)
        parent = MainWindow::TheOne();

    // The custom slots are owned by the DataView; QColorDialog keeps its own static set,
    // so seed it on the way in and hand the edits back on the way out.
    UInt32 nrSharedCustColors = Min<UInt32>(nrCustColors, UInt32(QColorDialog::customCount()));
    for (UInt32 i = 0; i != nrSharedCustColors; ++i)
        QColorDialog::setCustomColor(i, QColor(GetRed(custColors[i]), GetGreen(custColors[i]), GetBlue(custColors[i])));

    QColor initialColor(GetRed(*rgb), GetGreen(*rgb), GetBlue(*rgb), 255 - GetTrans(*rgb));
    auto pickedColor = QColorDialog::getColor(initialColor, parent, QObject::tr("Select Color")
        , QColorDialog::ShowAlphaChannel); // issue #859: transparency must be asked for explicitly

    for (UInt32 i = 0; i != nrSharedCustColors; ++i)
    {
        auto custColor = QColorDialog::customColor(i);
        custColors[i] = CombineRGB(custColor.red(), custColor.green(), custColor.blue());
    }

    if (!pickedColor.isValid())
        return false; // cancelled

    auto pickedAlpha = pickedColor.alpha();
    if (pickedAlpha != 0 && pickedAlpha != 255)
    {
        bool keepOpaque = (pickedAlpha >= 128);
        reportF(MsgCategory::commands, SeverityTypeID::ST_Warning
            , "Select Color: {}% opacity is not (yet) drawn; the colour is stored as {}. "
              "Only fully opaque and fully transparent are rendered."
            , (pickedAlpha * 100 + 127) / 255
            , keepOpaque ? "opaque" : "transparent"
        );
        pickedAlpha = keepOpaque ? 255 : 0;
    }

    *rgb = pickedAlpha
        ? CombineRGB(pickedColor.red(), pickedColor.green(), pickedColor.blue())
        : DmsTransparent;
    return true;
}

void MainWindow::showStatisticsDirectly(const TreeItem* tiContext) {
    if (openErrorOnFailedCurrentItem())
        return;

    if (!IsDataItem(tiContext)) {
        reportF(MsgCategory::commands, SeverityTypeID::ST_Warning, "Cannot show statistics window for items that are not of type dataitem: [[{}]]", tiContext->GetFullName());
        return;
    }

    auto* mdiSubWindow = new QMdiSubWindow(m_mdi_area.get());
    auto* statistics_browser = new StatisticsBrowser(mdiSubWindow);
    SuspendTrigger::Resume();
    statistics_browser->m_Context = tiContext;
    tiContext->PrepareData();
    mdiSubWindow->setWidget(statistics_browser);

    SharedStr title = "Statistics of " + SharedStr(tiContext->GetName());
    mdiSubWindow->setWindowTitle(title.c_str());
    mdiSubWindow->setWindowIcon(getIconFromViewstyle(ViewStyle::tvsStatistics));
    m_mdi_area->addDmsSubWindow(mdiSubWindow);
    mdiSubWindow->setAttribute(Qt::WA_DeleteOnClose);
    mdiSubWindow->show();

    statistics_browser->restart_updating();
}

void MainWindow::showValueInfo(const AbstrDataItem* studyObject, SizeT index, SharedStr extraInfo) {
    assert(studyObject);
    new ValueInfoWindow(studyObject, index, extraInfo, this);
}

void MainWindow::setStatusMessage(CharPtr msg) {
    m_StatusMsg = msg;
    updateStatusMessage();
}

static bool s_IsTiming = false;
static std::time_t s_BeginTime = 0;

void MainWindow::begin_timing(AbstrMsgGenerator* /*ach*/) {
    if (s_IsTiming)
        return;
    s_IsTiming = true;
    s_BeginTime = std::time(nullptr);
}

std::time_t passed_time(const MainWindow::processing_record& pr) {
    return std::get<1>(pr) - std::get<0>(pr);
}

SharedStr passed_time_str(CharPtr preFix, time_t passedTime) {
    SharedStr result;
    time_t seconds_in_minute = 60;
    time_t seconds_in_hour = seconds_in_minute * 60;
    time_t hours_in_day = 24;
    time_t seconds_in_a_day = hours_in_day * seconds_in_hour;
    if (passedTime >= seconds_in_a_day) {
        result = AsString(passedTime / (seconds_in_a_day)) + " days and ";
        passedTime %= seconds_in_a_day;
    }
    assert(passedTime <= (seconds_in_a_day));
    result = mySSPrintF("{}{}{:02}:{:02}:{:02} "
        , preFix
        , result.c_str()
        , passedTime / seconds_in_hour
        , (passedTime / seconds_in_minute) % seconds_in_minute
        , passedTime % seconds_in_minute
    );
    return result;
}

RTC_CALL auto GetMemoryStatus() -> SharedStr;

void MainWindow::end_timing(SharedStr descr) {
    if (!s_IsTiming)
        return;

    s_IsTiming = false;
    auto current_processing_record = processing_record(s_BeginTime, std::time(nullptr), SharedStr());
    auto passedTime = passed_time(current_processing_record);
    if (passedTime < 2)
        return;

    if (passedTime > 5)
        QApplication::beep(); // Beep after 5 sec of continuous work

    if (m_processing_records.size() >= 10 && passedTime < passed_time(m_processing_records.front()))
        return;

    auto msgStr = GetMemoryStatus();
    if (!descr.empty())
        msgStr = descr + " " + msgStr;
    std::get<SharedStr>(current_processing_record) = msgStr;

    auto comparator = [](std::time_t passedTime, const processing_record& rhs) { return passedTime <= passed_time(rhs);  };
    auto insertionPoint = std::upper_bound(m_processing_records.begin(), m_processing_records.end(), passedTime, comparator);
    bool top_of_records_is_changing =( insertionPoint == m_processing_records.end());
    m_processing_records.insert(insertionPoint, current_processing_record);
    if (m_processing_records.size() > 10)
        m_processing_records.erase(m_processing_records.begin());

    if (m_calculation_times_window->isVisible())
        update_calculation_times_report();

    assert(passedTime <= passed_time(m_processing_records.back()));
    if (!top_of_records_is_changing)
        return;

    assert(passedTime == passed_time(m_processing_records.back()));
    m_LongestProcessingRecordTxt = passed_time_str(" - max processing time: ", passedTime);

    updateStatusMessage();
}

RTC_CALL auto GetMemoryStatus() -> SharedStr;

static UInt32 s_ReentrancyCount = 0;
void MainWindow::updateStatusMessage() {
    if (s_ReentrancyCount)
        return;

    auto fullMsg = m_StatusMsg + m_LongestProcessingRecordTxt + " - " + GetMemoryStatus();
    DynamicIncrementalLock<> incremental_lock(s_ReentrancyCount);
    statusBar()->showMessage(fullMsg.c_str());
}

// The View and Window menus and the window titles wear the same remixicon glyphs the TreeView
// draws (issue #1220), so an item and a view opened on it are recognizable as the same thing:
// a map view carries the earth its map-viewable attributes carry, a table view the table its
// domains carry, a palette view the palette its class breaks carry. The view kinds with no
// counterpart in the tree take the slate a plain attribute is drawn in, so that the glyph alone
// distinguishes them. tvsDefault gets no glyph of its own: the Default View action shows the icon
// of the concrete view it will open, so it only ever asks about that view -- see defaultViewStyleOf.
static auto ViewStyleIcon(char16_t glyph, item_icon_kind paletteEntry) -> QIcon
{
    return GetGlyphPixmap({ glyph, 0 }, GetItemIconColor(paletteEntry));
}

// All five chart kinds reach getIconFromViewstyle as tvsHistogram -- the ViewStyle says that a
// chart window is meant, not which chart -- so this is the one style that needs a second answer
// (issue #1211). The two bar glyphs differ in what the two charts themselves differ in: the bins
// of a histogram touch, the bars of a bar chart stand apart.
static auto ChartKindGlyph(ChartKind chartKind) -> char16_t
{
    switch (chartKind) {
    case ChartKind::Scatter: return u'\uEB03'; // bubble-chart-line
    case ChartKind::Line:    return u'\uEEAB'; // line-chart-line
    case ChartKind::Bar:     return u'\uEA9E'; // bar-chart-line
    case ChartKind::Pie:     return u'\uEFFA'; // pie-chart-line
    }
    return u'\uEA96'; // Histogram: bar-chart-2-line
}

auto MainWindow::getIconFromViewstyle(ViewStyle viewstyle, ChartKind chartKind) const -> QIcon {
    switch (viewstyle) {
    case ViewStyle::tvsMapView              : return ViewStyleIcon(u'\uEC7A', item_icon_kind::data_item_map); // earth-line, as a map-viewable attribute wears
    case ViewStyle::tvsPaletteEdit          :
    case ViewStyle::tvsClassificationEdit   : return ViewStyleIcon(u'\uEFC5', item_icon_kind::data_item_palette); // palette-line, as a class-break attribute wears
    case ViewStyle::tvsStatistics           : return ViewStyleIcon(u'\uED9F', item_icon_kind::data_item); // functions, the sigma the bitmap drew
    case ViewStyle::tvsHistogram            : return ViewStyleIcon(ChartKindGlyph(chartKind), item_icon_kind::data_item); // one glyph per chart kind
    case ViewStyle::tvsCalculationTimes     : return ViewStyleIcon(u'\uF215', item_icon_kind::data_item); // timer-line, the clock the bitmap drew
    case ViewStyle::tvsCurrentConfigFileList: return ViewStyleIcon(u'\uECEF', item_icon_kind::data_item); // file-list-3-line
    // tvsTableView, and every style that reaches a window or a menu without one of its own
    default: return ViewStyleIcon(u'\uF1DE', item_icon_kind::unit_domain); // table-line
    }
}

void MainWindow::hideDetailPagesRadioButtonWidgets(bool hide_properties_buttons, bool hide_source_descr_buttons) const {
    m_detail_page_properties_buttons->gridLayoutWidget->setHidden(hide_properties_buttons);
    m_detail_page_source_description_buttons->gridLayoutWidget->setHidden(hide_source_descr_buttons);
}

Int32 MainWindow::addRecentFilesEntry(WeakStr recent_file) 
{
    // Only registered here; layoutRecentFileMenuEntries() decides where in the File menu it goes,
    // renumbers it, and installs its event filter.
    auto index = m_recent_file_entries.size();
    DmsRecentFileEntry* new_recent_file_entry = new DmsRecentFileEntry(index, recent_file, this);

    Int32 cfg_index = m_recent_file_entries.size();
    m_recent_file_entries.push_back(new_recent_file_entry);

    // connections
    connect(new_recent_file_entry, &DmsRecentFileEntry::triggered, new_recent_file_entry, &DmsRecentFileEntry::onFileEntryPressed);
    return cfg_index;
}

auto Realm(const auto& x) -> CharPtrRange {
    auto b = begin_ptr(x);
    auto e = end_ptr(x);
    auto colonPos = std::find(b, e, ':');
    if (colonPos == e)
        return {};
    return { b, colonPos };
}

auto getLinkFromErrorMessage(std::string_view error_message, unsigned int lineNumber) -> link_info {
    std::string html_error_message = "";
    std::size_t currPos = 0, currLineNumber = 0;
    link_info lastFoundLink;
    while (currPos < error_message.size()) {
        auto currLineEnd = error_message.find('\n', currPos);
        if (currLineEnd == std::string::npos)
            currLineEnd = error_message.size();

        auto lineView = std::string_view(&error_message[currPos], currLineEnd - currPos);
        auto round_bracked_open_pos = lineView.find('(');
        auto comma_pos = lineView.find(',');
        auto round_bracked_close_pos = lineView.find(')');

        if (round_bracked_open_pos < comma_pos && comma_pos < round_bracked_close_pos && round_bracked_close_pos != std::string::npos) {
            auto filename = lineView.substr(0, round_bracked_open_pos);
            auto line_number = lineView.substr(round_bracked_open_pos + 1, comma_pos - (round_bracked_open_pos + 1));
            auto col_number = lineView.substr(comma_pos + 1, round_bracked_close_pos - (comma_pos + 1));

            lastFoundLink = link_info(true, currPos, currPos + round_bracked_close_pos, currLineEnd, std::string(filename), std::string(line_number), std::string(col_number));
        }
        if (lineNumber <= currLineNumber && lastFoundLink.is_valid)
            break;

        currPos = currLineEnd + 1;
        currLineNumber++;
    }
    return lastFoundLink;
}

bool IsPostRequest(const QUrl& /*link*/) {
    return false;
}

void MainWindow::onInternalLinkClick(const QUrl& link, QWidget* origin) {
    try {
        auto linkStr = link.toString().toStdString();

        // log link action
#if defined(_DEBUG)
        MsgData data{ SeverityTypeID::ST_MajorTrace, MsgCategory::other, false, GetThreadID(), StreamableDateTime(), SharedStr(linkStr.data()) };
        MainWindow::TheOne()->m_eventlog_model->addText(std::move(data), false);
#endif

        auto* current_item = MainWindow::TheOne()->getCurrentTreeItem();

        auto realm = Realm(linkStr);
        if (realm.size() == 16 && !strnicmp(realm.begin(), "editConfigSource", 16)) {
            auto clicked_error_link = linkStr.substr(17);
            auto parsed_clicked_error_link = getLinkFromErrorMessage(clicked_error_link);
            MainWindow::TheOne()->openConfigSourceDirectly(parsed_clicked_error_link.filename, parsed_clicked_error_link.line, parsed_clicked_error_link.col);
            return;
        }
        if (realm.size() == 9 && !strnicmp(realm.begin(), "clipboard", 9)) {
            auto dataStr = linkStr.substr(10);
            auto decodedStr = UrlDecode(SharedStr(dataStr.c_str()));
            auto qStr = QString(decodedStr.c_str());
            QGuiApplication::clipboard()->clear();
            QGuiApplication::clipboard()->setText(qStr, QClipboard::Clipboard);
            return;
        }

        if (IsPostRequest(link)) {
            auto queryStr = link.query().toUtf8();
            DMS_ProcessPostData(const_cast<TreeItem*>(current_item), queryStr.data(), queryStr.size());
            return;
        }
        if (!ShowInDetailPage(SharedStr(linkStr.c_str()))) {
            auto raw_string = SharedStr(CharPtrRange(begin_ptr(linkStr), end_ptr(linkStr)));
            ReplaceSpecificDelimiters(raw_string.GetAsMutableRange(), '\\');
            auto linkCStr = ConvertDosFileName(raw_string); // obtain zero-termination and non-const access
            QDesktopServices::openUrl(QUrl(linkCStr.c_str(), QUrl::TolerantMode));
            return;
        }

        if (linkStr.contains(".adms")) {
            auto queryResult = ProcessADMS(current_item, linkStr.data());
            m_detail_pages->setHtml(queryResult.c_str());
            return;
        }
        auto sPrefix = Realm(linkStr);
        if (!strncmp(sPrefix.begin(), "dms", sPrefix.size())) {
            auto sAction = CharPtrRange(begin_ptr(linkStr) + 4, end_ptr(linkStr));
            doViewAction(m_current_item.get(), sAction, origin ? origin : nullptr);
            return;
        }
    }
    catch (...) {
        auto errMsg = catchAndReportException();
    }
}

void EditPropValue(TreeItem* /*tiContext*/, CharPtrRange /*url*/, SizeT /*recNo*/) {}
void PopupTable(SizeT /*recNo*/) {}
void MainWindow::doViewAction(TreeItem* tiContext, CharPtrRange sAction, QWidget* origin) {
    if (!tiContext)
        return;

    SuspendTrigger::Resume();

    auto colonPos = std::find(sAction.begin(), sAction.end(), ':');
    auto sMenu = CharPtrRange(sAction.begin(), colonPos);
    auto sPathWithSub = CharPtrRange(colonPos == sAction.end() ? colonPos : colonPos + 1, sAction.end());

    auto queryPos = std::find(sPathWithSub.begin(), sPathWithSub.end(), '?');
    auto sPath = CharPtrRange(sPathWithSub.begin(), queryPos);
    auto sSub = CharPtrRange(queryPos == sPathWithSub.end() ? queryPos : queryPos + 1, sPathWithSub.end());

    auto separatorPos = std::find(sMenu.begin(), sMenu.end(), '!'); // TODO: unify the record-number separator syntax to '#' or '!'
    auto sRecNr = CharPtrRange(separatorPos < sMenu.end() ? separatorPos + 1 : separatorPos, sMenu.end());
    sMenu.second = separatorPos;

    SizeT recNo = UNDEFINED_VALUE(SizeT);
    if (!sRecNr.empty())
        AssignNumericValueFromCharPtrs(recNo, sRecNr.begin(), sRecNr.end());

    if (!strncmp(sMenu.begin(), "popuptable", sMenu.size())) {
        PopupTable(recNo);
        return;
    }

    if (!strncmp(sMenu.begin(), "edit", sMenu.size())) {
        EditPropValue(tiContext, sPathWithSub, recNo);
        return;
    }

    if (!strncmp(sMenu.begin(), "goto", sMenu.size())) {
        tiContext = const_cast<TreeItem*>(tiContext->FindBestItem(sPath).first.get()); // TODO: make result FindBestItem non-const
        if (tiContext)
            MainWindow::TheOne()->setCurrentTreeItem(tiContext);
        return;
    }

    // Value info link clicked from value info window
    tiContext = const_cast<TreeItem*>(tiContext->FindBestItem(sPath).first.get()); // TODO: make result FindBestItem non-const
    if (origin && IsDefined(recNo)) {
        auto value_info_browser = dynamic_cast<ValueInfoBrowser*>(origin);
        if (value_info_browser) {
            value_info_browser->addStudyObject(AsDataItem(tiContext), recNo, SharedStr(sSub));
            return;
        }
    }

    // Detail- or new ValueinfoWindow requested
    if (sMenu.size() >= 3 && !strncmp(sMenu.begin(), "dp.", 3)) {
        sMenu.first += 3;

        auto detail_page_type = m_detail_pages->activeDetailPageFromName(sMenu);
        switch (detail_page_type) {
        case ActiveDetailPage::STATISTICS: {
            MainWindow::TheOne()->showStatisticsDirectly(tiContext);
            return;
        }
        case ActiveDetailPage::VALUE_INFO: {
            if (!IsDataItem(tiContext))
                return;

            return MainWindow::TheOne()->showValueInfo(AsDataItem(tiContext), recNo, SharedStr(sSub));
        }
        default: {
            m_detail_pages->m_active_detail_page = detail_page_type;
            if (tiContext)
                MainWindow::TheOne()->setCurrentTreeItem(tiContext);
            m_detail_pages->scheduleDrawPageImpl(100);
            return;
        }
        }
    }
}

static std::atomic<bool> s_TreeViewRefreshPending = false;
void AnyTreeItemStateHasChanged(ClientHandle /*clientHandle*/, const TreeItem* self, NotificationCode notificationCode) {
    auto mainWindow = MainWindow::TheOne();
    if (!mainWindow)
        return;
    switch (notificationCode) {
    case NC_Deleting: 
        // TODO: remove self from any representation to avoid accessing it's dangling pointer
        // seee https://github.com/ObjectVision/GeoDMS/issues/883 for now.
        break; 
    case NC_Creating: break;
    case CC_CreateMdiChild: {
        assert(IsMainThread());
        auto* createStruct = const_cast<MdiCreateStruct*>(reinterpret_cast<const MdiCreateStruct*>(self));
        assert(createStruct);
        new QDmsViewArea(mainWindow->m_mdi_area.get(), createStruct);
#ifndef _WIN32
        createStruct->created = true;
#endif
        return;
    }
    case CC_Activate:
        assert(IsMainThread());
        mainWindow->setCurrentTreeItem(const_cast<TreeItem*>(self));
        return;

    case CC_ShowStatistics:
        assert(IsMainThread());
        mainWindow->showStatisticsDirectly(self);
    }

    // this actually only invalidates any drawn area and causes repaint later, but time anyway to avoid too many repaints
    if (!s_TreeViewRefreshPending.exchange(true)) 
    {
        QTimer::singleShot(1000, mainWindow,
            [mainWindow]() // mainWindow is the context: Qt discards this callback once it is destroyed
            {
                if (g_IsTerminating)
                    return;

                if (s_TreeViewRefreshPending.exchange(false))
                {
                    auto tv = mainWindow->m_treeview;
                    if (tv)
                        tv->update();
                }
            }
        );
    }

    assert(mainWindow);
    assert(mainWindow == s_CurrMainWindow);

    if (self == mainWindow->getCurrentTreeItem())
        mainWindow->m_detail_pages->onTreeItemStateChange();
}

#include "act/Waiter.h"

static std::atomic<bool> endWaitingPending = false;

void OnStartWaiting(ClientHandle /*clientHandle*/, AbstrMsgGenerator* ach) {
    assert(IsMainThread());
    if (endWaitingPending.exchange(false))
        return;

    QGuiApplication::setOverrideCursor(QCursor(Qt::WaitCursor));
    auto mw = MainWindow::TheOne();
    if (mw)
        mw->begin_timing(ach);
}

void HandleEndWaiting(SharedStr descr) 
{
    assert(IsMainThread());
    if (!endWaitingPending.exchange(false)) // end wait was revoked by intermediate start wait
        return;

    QGuiApplication::restoreOverrideCursor();
    auto mw = MainWindow::TheOne();
    if (mw)
        mw->end_timing(std::move(descr));
}

void OnEndWaiting(ClientHandle /*clientHandle*/, AbstrMsgGenerator* ach) {
   
    if (endWaitingPending.exchange(true))
        return;

    QTimer::singleShot(0, MainWindow::TheOne(),
        [descr = SharedStr(ach->GetDescription())]()
        { 
            if (g_IsTerminating)
                return;
            HandleEndWaiting(std::move(descr));
        }
    );
}

void MainWindow::setupDmsCallbacks() {
    DMS_RegisterMsgCallback(&geoDMSMessage, this);
    DMS_SetContextNotification(&geoDMSContextMessage, this);
    SHV_SetCreateViewActionFunc(&OnViewAction);
    SHV_SetChooseColorFunc(&OnChooseColor); // issue #859
    DMS_RegisterStateChangeNotification(AnyTreeItemStateHasChanged, this);
    register_overlapping_periods_callback(OnStartWaiting, OnEndWaiting, this);
}

void MainWindow::cleanupDmsCallbacks() {
    unregister_overlapping_periods_callback(OnStartWaiting, OnEndWaiting, this);
    DMS_ReleaseStateChangeNotification(AnyTreeItemStateHasChanged, this);
    DMS_SetContextNotification(nullptr, nullptr);
    SHV_SetChooseColorFunc(nullptr);
    SHV_SetCreateViewActionFunc(nullptr);
    DMS_ReleaseMsgCallback(&geoDMSMessage, this);
}

// Pinned configurations form their own numbered block at the top of the File menu, separated from
// the merely-recent ones. The QList itself is ordered (not just the menu), so that the list, the
// menu and the RecentFiles registry value stay in one order -- which is what the index-based
// move() in insertCurrentConfigInRecentFiles assumes.
void MainWindow::layoutRecentFileMenuEntries() {
    std::stable_partition(m_recent_file_entries.begin(), m_recent_file_entries.end(),
        [](const DmsRecentFileEntry* entry) { return entry && entry->m_is_pinned; });

    if (m_recent_files_separator) {
        m_file_menu->removeAction(m_recent_files_separator);
        delete m_recent_files_separator;
    }

    size_t index = 0;
    bool previous_was_pinned = false;
    for (auto* recent_file_entry : m_recent_file_entries) {
        if (!recent_file_entry)
            continue;

        if (previous_was_pinned && !recent_file_entry->m_is_pinned)
            m_recent_files_separator = m_file_menu->addSeparator();
        previous_was_pinned = recent_file_entry->m_is_pinned;

        recent_file_entry->setMenuIndex(index++);
        recent_file_entry->setIcon(recent_file_entry->m_is_pinned
            ? QIcon(QPixmap(":/res/images/TB_toggle_palette.bmp"))
            : QIcon());
        m_file_menu->addAction(recent_file_entry);

        // associatedObjects() is only populated once the action belongs to a menu, and this filter
        // is what turns a right-click on the entry into its context menu.
        for (auto* action_object_pointer : recent_file_entry->associatedObjects())
            action_object_pointer->installEventFilter(recent_file_entry);
    }
}

void MainWindow::updateFileMenu() {
    // Entries removed while the menu was open could not be deleted from their own slot; do it
    // here, where no handler of theirs is on the stack.
    for (auto* discarded_entry : m_recent_file_entries_to_discard)
        delete discarded_entry;
    m_recent_file_entries_to_discard.clear();

    for (auto recent_file_entry : m_recent_file_entries) {
        m_file_menu->removeAction(recent_file_entry);
        delete recent_file_entry;
    }
    m_recent_file_entries.clear();
    cleanRecentFilesThatDoNotExistOrListedBefore();
    auto recent_files_from_registry = GetGeoDmsRegKeyMultiString(dms_params::reg_key_RecentFiles);

    for (const auto& recent_file : recent_files_from_registry)
        addRecentFilesEntry(recent_file);

    // Which of them are pinned. Matched canonically, so that a PinnedFiles entry written before
    // #1034 canonicalised the stored form still recognises its configuration.
    std::set<SharedStr> pinned_files;
    for (const auto& pinned_file : GetGeoDmsRegKeyMultiString(dms_params::reg_key_PinnedFiles))
        pinned_files.insert(CanonicalConfigPath(pinned_file));
    for (auto* recent_file_entry : m_recent_file_entries)
        if (recent_file_entry)
            recent_file_entry->m_is_pinned = pinned_files.contains(CanonicalConfigPath(recent_file_entry->m_cfg_file_path));

    layoutRecentFileMenuEntries();

    // Reopen stands for two things: reload what is loaded, or -- with nothing loaded, the default
    // startup state since #1162 -- open the last configuration. Say which one it will do, and grey
    // it out when there is neither.
    if (m_reopen_action) {
        bool hasCurrentConfig = !m_currConfigFileName.empty();
        m_reopen_action->setText(hasCurrentConfig
            ? tr("&Reopen current Configuration")
            : tr("&Reopen last Configuration"));
        m_reopen_action->setStatusTip(hasCurrentConfig
            ? tr("Reopen the current configuration and reactivate the current active item")
            : tr("Open the most recently used configuration"));
        m_reopen_action->setEnabled(hasCurrentConfig || !m_recent_file_entries.empty());
    }
}

void MainWindow::updateViewMenu() const {
    // disable actions not applicable to current item
    // A data view / statistics on an item that IS a template or is INSIDE one is meaningless and
    // would dereference the item's unresolved (null) units and crash; the name of this flag already
    // says 'is or is in template' (was a && bug that let template-internal data items through).
    auto ti_is_or_is_in_template = !m_current_item || m_current_item->InTemplate() || m_current_item->IsTemplate();
    m_update_treeitem_action->setDisabled(ti_is_or_is_in_template);
    m_update_subtree_action->setDisabled(ti_is_or_is_in_template);
    m_invalidate_action->setDisabled(ti_is_or_is_in_template);
    m_defaultview_action->setDisabled(ti_is_or_is_in_template);
    m_tableview_action->setDisabled(ti_is_or_is_in_template);
    m_mapview_action->setDisabled(ti_is_or_is_in_template);
    m_statistics_action->setDisabled(ti_is_or_is_in_template);
    m_expand_all_action->setEnabled((m_root != nullptr));
    m_open_root_config_file_action->setEnabled((m_root != nullptr));

    m_toggle_treeview_action->setChecked(m_treeview->isVisible());
    m_toggle_detailpage_action->setChecked(m_detail_pages->isVisible());
    m_toggle_eventlog_action->setChecked(m_eventlog->isVisible());
    bool hasToolbar = !m_toolbar.isNull();
    m_toggle_toolbar_action->setEnabled(hasToolbar);
    if (hasToolbar)
        m_toggle_toolbar_action->setChecked(m_toolbar->isVisible());
    m_toggle_currentitembar_action->setChecked(m_address_bar_container->isVisible());
    m_processing_records.empty() ? m_view_calculation_times_action->setDisabled(true) : m_view_calculation_times_action->setEnabled(true);
}

void MainWindow::updateToolsMenu() const {
    m_code_analysis_add_target_action->setEnabled(bool(m_current_item));
    m_code_analysis_clr_targets_action->setEnabled(bool(m_current_item));
    m_code_analysis_set_source_action->setEnabled(bool(m_current_item));
    m_code_analysis_set_target_action->setEnabled(bool(m_current_item));
    m_check_functions_action->setEnabled(bool(m_root)); // audits the loaded configuration's functions
}

void MainWindow::updateSettingsMenu() const {
    // a slot: an exception from probing the configuration must not leave it; the option then stays disabled
    bool hasOptions = false;
    try { hasOptions = DmsConfigOptionsWindow::hasOverridableConfigOptions(); }
    catch (...) {}
    m_config_options_action->setEnabled(hasOptions);
}

void MainWindow::updateWindowMenu() const {
    // clear non persistent actions from window menu
    auto actions_to_remove = QList<QAction*>();
    int number_of_persistent_actions = 5;
    for (int i=number_of_persistent_actions; i<m_window_menu->actions().size(); i++)
        actions_to_remove.append(m_window_menu->actions().at(i));

    for (auto to_be_removed_action : actions_to_remove)
        m_window_menu->removeAction(to_be_removed_action);

    m_window_menu->addSeparator();

    // reinsert window actions
    int subWindowCount = 0;
    auto asw = m_mdi_area->currentSubWindow();
    for (auto* sw : m_mdi_area->subWindowList()) {
        auto qa = new QAction(sw->windowTitle(), m_window_menu.get());
        // The window's own icon, so that a menu entry cannot come to disagree with the title
        // bar it stands for -- and so that a chart window keeps the icon of ITS chart kind,
        // which the ViewStyle alone does not carry (issue #1211). The view style is the
        // fallback for a sub-window that never set an icon.
        auto icon = sw->windowIcon();
        if (icon.isNull())
            icon = getIconFromViewstyle(static_cast<ViewStyle>(sw->property("viewstyle").value<QVariant>().toInt()));
        qa->setIcon(icon);
        connect(qa, &QAction::triggered, sw, [this, sw] { this->m_mdi_area->setActiveSubWindow(sw); });
        subWindowCount++;
        if (sw == asw) {
            qa->setCheckable(true);
            qa->setChecked(true);
        }
        m_window_menu->addAction(qa);
    }

    m_win_tile_action->setEnabled(subWindowCount > 0);
    m_win_cascade_action->setEnabled(subWindowCount > 0); 
    m_win_close_action->setEnabled(subWindowCount > 0);
    m_win_close_all_action->setEnabled(subWindowCount > 0);
    m_win_close_but_this_action->setEnabled(subWindowCount > 1);
}

bool is_filenameBase_eq_rootname(CharPtrRange fileName, CharPtrRange rootName) {
    if (fileName.size() < 4)
        return false;
    if (fileName.size() != rootName.size() + 4)
        return false;
    if (strnicmp(fileName.begin(), rootName.begin(), rootName.size()))
        return false;
    if (strnicmp(fileName.begin() + rootName.size(), ".dms", 4))
        return false;
    return true;
}

void MainWindow::updateCaption() {
    VectorOutStreamBuff buff;
    FormattedOutStream out(&buff, FormattingFlags());
    if (!m_currConfigFileName.empty()) {
        auto fileName = getFileName(m_currConfigFileName.c_str());
        out << fileName;
        if (m_root) {
            auto rootName = m_root->GetName();
            CharPtr rootNameCStr = rootName.c_str();
            if (rootNameCStr && *rootNameCStr) {
                if (!is_filenameBase_eq_rootname(fileName, rootNameCStr))
                    out << " (aka " << rootNameCStr << ")";
            }
        }
        out << " in ";
        auto folderName = splitFullPath(m_currConfigFileName.c_str());
        out << folderName;
    }

    if (!(GetRegStatusFlags() & RSF_AdminMode)) out << "[Hiding]";
    if (!(GetRegStatusFlags() & RSF_ShowStateColors)) out << "[HSC]";
    if (GetRegStatusFlags() & RSF_TraceLogFile) out << "[TL]";
    if (!IsMultiThreaded0()) out << "[C0]";
    if (!IsMultiThreaded1()) out << "[C1]";
    if (!IsMultiThreaded2()) out << "[C2]";
    if (!IsMultiThreaded3()) out << "[C3]";
    if (ShowThousandSeparator()) out << "[,]";

    out << " - ";
    out << DMS_GetVersion();
    out << char(0);

    setWindowTitle(buff.GetData());
}

void MainWindow::updateTracelogHandle() {
    if (GetRegStatusFlags() & RSF_TraceLogFile) {
        if (m_TraceLogHandle)
            return;
        auto fileName = AbstrStorageManager::Expand("", "%LocalDataDir%/trace.log");
        m_TraceLogHandle = std::make_unique<CDebugLog>(fileName);
    }
    else
        m_TraceLogHandle.reset();
}

void MainWindow::createStatusBar() {
    auto status_bar = statusBar();
    status_bar->showMessage(tr("Ready"));
    status_bar->setFocusPolicy(Qt::FocusPolicy::ClickFocus);
    
    connect(statusBar(), &QStatusBar::messageChanged, this, &MainWindow::on_status_msg_changed);
    m_statusbar_coordinates = new QLineEdit(this);
    m_statusbar_coordinates->setReadOnly(true);
    m_statusbar_coordinates->setFixedWidth(dms_params::coordinates_bar_width);
    m_statusbar_coordinates->setAlignment(Qt::AlignmentFlag::AlignLeft);
    m_statusbar_coordinates->setFocusPolicy(Qt::FocusPolicy::ClickFocus);

    statusBar()->insertPermanentWidget(0, m_statusbar_coordinates);
    m_statusbar_coordinates->setVisible(false);
}

void MainWindow::on_status_msg_changed(const QString& msg) {
    if (msg.isEmpty())
        updateStatusMessage();
}

CharPtrRange myAscTime(const struct tm* timeptr) {
    static char wday_name[7][4] = {
        "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"
    };
    static char mon_name[12][4] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };

    static char result[26];

    return myFixedBufferAsCharPtrRange(result, 26, "{:.3} {:.3}{:3} {:02}:{:02}:{:02} {}",
        wday_name[timeptr->tm_wday],
        mon_name[timeptr->tm_mon],
        timeptr->tm_mday, timeptr->tm_hour,
        timeptr->tm_min, timeptr->tm_sec,
        1900 + timeptr->tm_year);
}

void MainWindow::update_calculation_times_report() {
    VectorOutStreamBuff vosb;
    FormattedOutStream os(&vosb, FormattingFlags());
    os << "Top " << m_processing_records.size() << " calculation times:\n";
    for (const auto& pr : m_processing_records) {
        os << passed_time_str("", passed_time(pr));
        os << " from " << myAscTime(std::localtime(& std::get<0>(pr)));
        os << " till " << myAscTime(std::localtime(& std::get<1>(pr)));
        os << ": " << std::get<SharedStr>(pr) << "\n";
    }
    vosb.WriteByte(char(0)); // ends

    if (!m_mdi_area->subWindowList().contains(m_calculation_times_window.get()))
        m_mdi_area->addDmsSubWindow(m_calculation_times_window.get());

    m_calculation_times_browser->setText(vosb.GetData());
}

void MainWindow::view_calculation_times() {
    update_calculation_times_report();

    m_calculation_times_browser->show();
    m_calculation_times_window->setWindowTitle("Calculation time overview");
    m_calculation_times_window->setWindowIcon(getIconFromViewstyle(ViewStyle::tvsCalculationTimes));
    m_calculation_times_window->show();
}

void MainWindow::view_current_config_filelist() const {
    VectorOutStreamBuff vosb; 
    {
        auto xmlOut = OutStream_HTM(&vosb, "html", nullptr);
        ReportCurrentConfigFileList(xmlOut);
    }
    vosb.WriteByte(char(0)); // ends

    auto viewstyle = ViewStyle::tvsCurrentConfigFileList;
    auto* mdiSubWindow = new QMdiSubWindow(m_mdi_area.get());
    mdiSubWindow->setProperty("viewstyle", viewstyle);
    auto* textWidget = new QTextBrowser(mdiSubWindow);
    mdiSubWindow->setWidget(textWidget);
    textWidget->setHtml(vosb.GetData());

    mdiSubWindow->setWindowTitle("List of currently loaded configuration (*.dms) files");
    mdiSubWindow->setWindowIcon(getIconFromViewstyle(viewstyle));
    m_mdi_area->addDmsSubWindow(mdiSubWindow);
    mdiSubWindow->setAttribute(Qt::WA_DeleteOnClose);
    mdiSubWindow->show();
}

void MainWindow::expandAll() {
    FixedContextHandle context("expandAll");
    Waiter waitReporter(&context);
    reportF(MsgCategory::commands, SeverityTypeID::ST_MinorTrace, "expandAll");
    m_treeview->expandAll();
}

// reporter for the "Check all function definitions" tools action (see CheckAllFunctionDefinitions
// in TicInterface.h): passing definitions are only COUNTED -- logging one 'OK' line each buried the
// single failing line among dozens of prelude entries. Failures are collected and re-surfaced at
// the END, after the summary, where the user looks; each carries the same descriptive message the
// application-time checker produces.
struct FunctionCheckLog
{
    UInt32 nrChecked = 0;
    std::vector<std::pair<SharedStr, SharedStr>> failures; // (fullName, message)
};

static void DMS_CONV GuiReportFunctionDefinitionCheck(ClientHandle clientHandle, const TreeItem* funcItem, bool ok, CharPtr message)
{
    auto* log = reinterpret_cast<FunctionCheckLog*>(clientHandle);
    if (!log)
        return;
    ++log->nrChecked;
    if (!ok)
        log->failures.emplace_back(SharedStr(funcItem->GetFullName()), SharedStr(message));
}

void MainWindow::checkAllFunctionDefinitions() {
    FixedContextHandle context("checkAllFunctionDefinitions");
    Waiter waitReporter(&context);
    try {
        if (!m_root) {
            reportF(MsgCategory::commands, SeverityTypeID::ST_Warning, "Check all function definitions: no configuration loaded");
            return;
        }
        reportF(MsgCategory::commands, SeverityTypeID::ST_MajorTrace, "Checking all function definitions...");
        FunctionCheckLog log;
        UInt32 nrFailed = CheckAllFunctionDefinitions(m_root.get(), &GuiReportFunctionDefinitionCheck, &log);
        reportF(MsgCategory::commands, nrFailed ? SeverityTypeID::ST_Warning : SeverityTypeID::ST_MajorTrace,
            "Function definition check complete: {} of {} definition(s) failed.", nrFailed, log.nrChecked);
        // re-surface each failure AFTER the summary so the descriptive errors are the last thing in
        // the event log, not buried among the (unlogged) passing definitions higher up.
        for (const auto& f : log.failures)
            reportF(MsgCategory::commands, SeverityTypeID::ST_Error, "function definition FAILED: {}: {}", f.first, f.second);
        // A test script run has no one to close the box below; a failed check then makes the run
        // exit with 1 (#1424).
        if (IsTestScriptRun()) {
            if (nrFailed)
                reportErr(mgFormat2string("{} of {} function definition(s) failed the definition-time type check", nrFailed, log.nrChecked).c_str());
            return;
        }
        QMessageBox::information(this, tr("Check all function definitions"),
            nrFailed
                ? tr("%1 of %2 function definition(s) failed the definition-time type check.\nThe failures are listed at the end of the event log.").arg(nrFailed).arg(log.nrChecked)
                : tr("All %1 function definitions passed the definition-time type check.").arg(log.nrChecked));
    }
    catch (...) {
        catchAndReportException();
    }
}

#include "dbg/DebugReporter.h"
void MainWindow::debugReports() {

#if defined(MG_DEBUGREPORTER)
    DebugReporter::ReportAll();
#endif // defined(MG_DEBUGREPORTER)
}

void MainWindow::expandActiveNode(bool doExpand) {
    FixedContextHandle context("expandActiveNode");
    Waiter waitReporter(&context);
    reportF(MsgCategory::commands, SeverityTypeID::ST_MinorTrace, "expand");

    m_treeview->expandActiveNode(doExpand);
}

void MainWindow::expandRecursiveFromCurrentItem() {
    FixedContextHandle context("expandRecursiveFromCurrentItem");
    Waiter waitReporter(&context);
    reportF(MsgCategory::commands, SeverityTypeID::ST_MinorTrace, "expandRecursiveFromCurrentItem");

    m_treeview->expandRecursiveFromCurrentItem();
}

void MainWindow::searchTreeItem() {
    if (!m_search_treeitem_window)
    {
        m_search_treeitem_window = new SearchTreeItemWindow(this);
        m_search_treeitem_window->setWindowTitle("Search configured TreeItems");
    }
    m_search_treeitem_window->show();
    m_search_treeitem_window->find_text->setFocus();
}

void MainWindow::createDetailPagesDock() {
    m_detailpages_dock = new QDockWidget(QObject::tr("DetailPages"), this);
    m_detailpages_dock->setTitleBarWidget(new QWidget(m_detailpages_dock));

    auto detail_pages_holder = new QWidget(this);
    auto vertical_layout = new QVBoxLayout(this);
    m_detail_page_properties_buttons = std::make_unique<Ui::dp_properties>();
    m_detail_page_properties_buttons->setupUi(this);
    m_detail_page_source_description_buttons = std::make_unique<Ui::dp_sourcedescription>();
    m_detail_page_source_description_buttons->setupUi(this);

    m_detail_pages = new DmsDetailPages(m_detailpages_dock);
    
    vertical_layout->addWidget(m_detail_page_properties_buttons->gridLayoutWidget);
    vertical_layout->addWidget(m_detail_page_source_description_buttons->gridLayoutWidget);

    // connect detail pages buttons
    connect(m_detail_page_properties_buttons->dp_properties_option, &QButtonGroup::buttonToggled, m_detail_pages, &DmsDetailPages::propertiesButtonToggled);
    connect(m_detail_page_source_description_buttons->dp_sourcedescription_option, &QButtonGroup::buttonToggled, m_detail_pages, &DmsDetailPages::sourceDescriptionButtonToggled);
    hideDetailPagesRadioButtonWidgets(true, true);

    vertical_layout->addWidget(m_detail_pages.get());
    vertical_layout->setContentsMargins(0, 0, 0, 0);
    detail_pages_holder->setLayout(vertical_layout);
    detail_pages_holder->setMinimumWidth(100);
    m_detailpages_dock->setWidget(detail_pages_holder);

    addDockWidget(Qt::RightDockWidgetArea, m_detailpages_dock);
}

void MainWindow::createDmsHelperWindowDocks() {
    createDetailPagesDock();

    m_treeview = createTreeview(this);
    m_eventlog = createEventLog(this);

    // resize docks
    resizeDocks({ m_treeview_dock, m_detailpages_dock }, { 300, 300 }, Qt::Horizontal);
    resizeDocks({ m_eventlog_dock }, { 150 }, Qt::Vertical);

    m_dock_restore_timer = new QTimer(this);
    m_dock_restore_timer->setSingleShot(true);
    m_dock_restore_timer->setInterval(0);
    connect(m_dock_restore_timer, &QTimer::timeout, this, [this]() {
        if (!m_treeview_dock || !m_detailpages_dock) return;
        resizeDocks({m_treeview_dock, m_detailpages_dock}, {300, 300}, Qt::Horizontal);
    });
}

void MainWindow::back() {
    if (!m_root)
        return;

    if (m_treeitem_visit_history->count() == 0) // empty
        return;

    if (m_treeitem_visit_history->currentIndex() == -1) // no current item set
        return;

    if (m_treeitem_visit_history->currentIndex() == 0) //already at beginning of history list
        return;

    int previous_item_index = m_treeitem_visit_history->currentIndex() - 1;
    m_treeitem_visit_history->setCurrentIndex(previous_item_index);

    auto best_item_ref = TreeItem_GetBestItemAndUnfoundPart(m_root.get(), m_treeitem_visit_history->itemText(previous_item_index).toUtf8());
    auto found_treeitem = best_item_ref.first;

    if (found_treeitem.get() == m_current_item.get())
        return;

    MainWindow::TheOne()->setCurrentTreeItem(const_cast<TreeItem*>(found_treeitem.get()), false);
}

void MainWindow::forward() {
    if (!m_root)
        return;

    if (m_treeitem_visit_history->count() == 0) // empty
        return;

    if (m_treeitem_visit_history->count() - 1 == m_treeitem_visit_history->currentIndex()) // already at end of history list
        return;

    int next_item_index = m_treeitem_visit_history->currentIndex() + 1;
    m_treeitem_visit_history->setCurrentIndex(next_item_index);
    
    auto best_item_ref = TreeItem_GetBestItemAndUnfoundPart(m_root.get(), m_treeitem_visit_history->itemText(next_item_index).toUtf8());
    auto found_treeitem = best_item_ref.first.get();

    if (found_treeitem == m_current_item.get())
        return;

    MainWindow::TheOne()->setCurrentTreeItem(const_cast<TreeItem*>(found_treeitem), false);
}

#include "VersionComponent.h"
static VersionComponent notoSansFont("application font: (derived from) NotoSans-Medium.ttf (c) Noto project");
