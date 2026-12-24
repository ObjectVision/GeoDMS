// Copyright (C) 2023-2026 Object Vision B.V.
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#include "DmsOptions.h"
#include "DmsEventLog.h"
#include "dbg/DmsCatch.h"
#include "utl/Environment.h"
#include "utl/FileSystem.h"
#include "utl/Registry.h"
#include "mem/FixedAlloc.h" // SetFreeStackDrainageEnabled, for the F checkbox
#include "Parallel.h"
#include "ptr/SharedStr.h"
#include "StgBase.h"
#include "AbstrDataItem.h"
#include "TreeItemUtils.h"

#include <bit>

#include "Unit.h"
#include "UnitClass.h"
#ifdef _WIN32
#include "utl/Registry.h"
#endif
#include "DmsGuiParameters.h"
#include "DmsMainWindow.h"
#include "DmsTreeView.h"
#include "StartEditor.h"

#include <QCheckBox>
#include <QPushButton>
#include <QSlider>
#include <QLabel>
#include <QFileDialog>
#include <QLineEdit>
#include <QComboBox>
#include <QMenu>
#include <QAction>
#include <QGridLayout>
#include <QColorDialog>
#include <QProcess>
#include <QFileInfo>
#include <QDir>

#include "DrawPolygons.h"

struct colorOptionAttr {

    CharPtr regKey;
    CharPtr descr;
    DmsColor color;
    UInt32  palette_index = 0;
    item_origin origin = item_origin::count; // count: not an origin text color
    QColor AsQColor()
    {
        return QColor(GetRed(color), GetGreen(color),GetBlue(color));
    }

    void apply(DmsColor clr)
    {
        clr &= 0xFFFFFF;
        CheckColor(clr);
        this->color = clr;
        if (this->palette_index)
            STG_Bmp_SetDefaultColor(this->palette_index, clr);
        if (this->origin != item_origin::count)
            SetItemOriginTextColor(this->origin, clr); // let shv (TableView) use it too, see issue #1159
    }
};

static DmsColor white = CombineRGB(0xFF, 0xFF, 0xFF);
static DmsColor lightYellow = CombineRGB(0xFF, 0xF2, 0xCC);
static DmsColor lightGreen = CombineRGB(0xDF, 0xF5, 0xE1);
static DmsColor lightBlue  = CombineRGB(0xE6, 0xF2, 0xFF);
static DmsColor lightRed = CombineRGB(0xFF, 0xD6, 0xD6);

// the defaults of the source text colors (dark grey, black, dark blue, purple) live in rtc,
// see sc_DefaultOriginTextColors, so that shv uses the same ones for TableView columns
static DmsColor originClr(item_origin io) { return sc_DefaultOriginTextColors[(int)io]; }

colorOptionAttr sColorOptionData[(int)color_option::count] =
{
    // status background colors
    { "Idle", "Background color for non requested data", white},
    { "Scheduled", "Background color for requested but not yet calcualated data", lightYellow},
    { "DataReady", "Background color for valid data, i.e. requested and calculated", lightGreen},
    { "DataStandby", "Background color for standby data, i.e. calculated but currently no longer requested", lightBlue},
    { "DataFailed", "background color for rule or data processing failure", lightRed},

    // source text colors
    { "Container", "Text color for items that have no assiciated value(s)", originClr(item_origin::container), 0, item_origin::container},
    { "Calculated", "Text color for items with a calculation rule", originClr(item_origin::calculated), 0, item_origin::calculated},
    { "SourceData", "Text color for exogenic value items, i.e. read from database or defined in the configuration", originClr(item_origin::exogenic), 0, item_origin::exogenic},
    { "Template", "Text color for template defintion items", originClr(item_origin::template_def), 0, item_origin::template_def},

    // map color(s)
    { "Background", "Pick the Mapview background color", white, 256},

    // ramping
    { "RampStart", "Pick the classification ramp start color", DmsRed, 257},
    { "RampEnd", "Pick the classification ramp end color", DmsBlue, 258},

};

auto backgroundColor2StyleSheet(QColor clr) -> QString
{
    return QString("* { background-color: rgb(")
        + QString::number(qRed(clr.rgba())) + ","
        + QString::number(qGreen(clr.rgba())) + ","
        + QString::number(qBlue(clr.rgba()))
     + ") }";
}

void setBackgroundQColor(QPushButton* btn, QColor clr)
{
    btn->setStyleSheet(backgroundColor2StyleSheet(clr));
}

void setBackgroundColor(QPushButton* btn, color_option co)
{
    setBackgroundQColor(btn, sColorOptionData[(int)co].AsQColor());
}

auto getBackgroundColor(QPushButton* btn) -> QColor
{
    return btn->palette().color(QPalette::ColorRole::Button);
}

void saveBackgroundColor(QPushButton* btn, color_option co)
{
    auto qClr = getBackgroundColor(btn).rgb();
    auto clr = CombineRGB(qRed(qClr), qGreen(qClr), qBlue(qClr));

    auto& colorOptionData = sColorOptionData[(int)co];
    SetGeoDmsRegKeyDWord(colorOptionData.regKey, clr, "Colors");
    colorOptionData.apply(clr);
}

void LoadColors()
{
    for (color_option co = color_option(0); co != color_option::count; co = color_option(int(co) + 1))
    {
        auto& colorOptionData = sColorOptionData[(int)co];
        auto clr = GetGeoDmsRegKeyDWord(colorOptionData.regKey, colorOptionData.color, "Colors");
        colorOptionData.apply(clr);
    }
}

DmsColor GetUserColor(color_option co)
{
    assert(co < color_option::count);
    return sColorOptionData[(int)co].color;
}

QColor GetUserQColor(color_option co)
{
    auto clr = GetUserColor(co);
    return QColor(GetRed(clr), GetGreen(clr), GetBlue(clr));
}

void DmsGuiOptionsWindow::changeColor(QPushButton* btn, color_option co)
{
    auto old_color = getBackgroundColor(btn);
    auto new_color = QColorDialog::getColor(old_color, this, sColorOptionData[(int)co].descr);
    if (not new_color.isValid())
        return;
    if (new_color == old_color)
        return;

    setBackgroundQColor(btn, new_color);
    setChanged(true);
}


//======== BEGIN GUI OPTIONS WINDOW ========

// the color_option only names the colour dialog's title here; the button-to-option pairing
// that is persisted is the one in apply() and restoreOptions() below, which these must match.
void DmsGuiOptionsWindow::changeNotCalculatedColor()
{
    changeColor(m_idle_color_ti_button, color_option::st_not_calculated);
}

void DmsGuiOptionsWindow::changeScheduledColor()
{
    changeColor(m_scheduled_color_ti_button, color_option::st_scheduled);
}

void DmsGuiOptionsWindow::changeDataReadyColor()
{
    changeColor(m_data_ready_color_ti_button, color_option::st_valid);
}

void DmsGuiOptionsWindow::changeDataStandbyColor()
{
    changeColor(m_standby_color_ti_button, color_option::st_standby);
}

void DmsGuiOptionsWindow::changeFailedTreeItemColor()
{
    changeColor(m_failed_color_ti_button, color_option::st_failed);
}

void DmsGuiOptionsWindow::changeMapviewBackgroundColor()
{
    changeColor(m_background_color_button, color_option::mapview_background);
}

void DmsGuiOptionsWindow::changeClassificationStartColor()
{
    changeColor(m_start_color_button, color_option::mapview_ramp_start);
}

void DmsGuiOptionsWindow::changeClassificationEndColor()
{
    changeColor(m_end_color_button, color_option::mapview_ramp_end);
}

DmsGuiOptionsWindow::DmsGuiOptionsWindow(QWidget* parent)
    : QDialog(parent)
{
    setupUi(this);
    connect(m_follow_os_layout, &QCheckBox::stateChanged, this, &DmsGuiOptionsWindow::hasChanged);
    connect(m_show_hidden_items, &QCheckBox::stateChanged, this, &DmsGuiOptionsWindow::hasChanged);
    connect(m_show_thousand_separator, &QCheckBox::stateChanged, this, &DmsGuiOptionsWindow::hasChanged);
    connect(m_toggle_debug_mode, &QCheckBox::stateChanged, this, &DmsGuiOptionsWindow::hasChanged);
    connect(m_reopen_last_config_at_startup, &QCheckBox::stateChanged, this, &DmsGuiOptionsWindow::hasChanged);
    connect(m_show_state_colors_in_treeview, &QCheckBox::stateChanged, this, &DmsGuiOptionsWindow::hasChanged);
    connect(m_idle_color_ti_button, &QPushButton::released, this, &DmsGuiOptionsWindow::changeNotCalculatedColor);
    connect(m_scheduled_color_ti_button, &QPushButton::released, this, &DmsGuiOptionsWindow::changeScheduledColor);
    connect(m_data_ready_color_ti_button, &QPushButton::released, this, &DmsGuiOptionsWindow::changeDataReadyColor);
    connect(m_standby_color_ti_button, &QPushButton::released, this, &DmsGuiOptionsWindow::changeDataStandbyColor);
    connect(m_failed_color_ti_button, &QPushButton::released, this, &DmsGuiOptionsWindow::changeFailedTreeItemColor);
    connect(m_background_color_button, &QPushButton::released, this, &DmsGuiOptionsWindow::changeMapviewBackgroundColor);
    connect(m_start_color_button, &QPushButton::released, this, &DmsGuiOptionsWindow::changeClassificationStartColor);
    connect(m_end_color_button, &QPushButton::released, this, &DmsGuiOptionsWindow::changeClassificationEndColor);
    connect(m_drawing_size, &QDoubleSpinBox::valueChanged, this, &DmsGuiOptionsWindow::hasChanged);

    connect(m_ok, &QPushButton::released, this, &DmsGuiOptionsWindow::ok);
    connect(m_cancel, &QPushButton::released, this, &DmsGuiOptionsWindow::cancel);
    connect(m_undo, &QPushButton::released, this, &DmsGuiOptionsWindow::restoreOptions);

    restoreOptions();
    setWindowModality(Qt::ApplicationModal);
    setAttribute(Qt::WA_DeleteOnClose);
}

void DmsGuiOptionsWindow::setChanged(bool isChanged)
{
    m_changed = isChanged;
    m_undo->setEnabled(isChanged);
}

void SetDrawingSizeThresholdValue(Float32 drawing_size)
{
    s_DrawingSizeThresholdInPixels = drawing_size;
}

void DmsGuiOptionsWindow::apply()
try {
    SetStatusFlag(RSF_TreeView_FollowOSLayout, m_follow_os_layout             ->isChecked());
    SetStatusFlag(RSF_AdminMode,               m_show_hidden_items            ->isChecked());
    SetStatusFlag(RSF_ShowThousandSeparator,   m_show_thousand_separator      ->isChecked());
    SetStatusFlag(RSF_DebugMode,               m_toggle_debug_mode            ->isChecked());
    SetStatusFlag(RSF_ShowStateColors,         m_show_state_colors_in_treeview->isChecked());

    // Not a StatusFlags bit -- that DWORD is out of bits -- but a registry DWORD of its own, read
    // once at startup by the MainWindow constructor (issue #1162).
    SetGeoDmsRegKeyDWord(dms_params::reg_key_ReopenLastConfigAtStartup,
        m_reopen_last_config_at_startup->isChecked() ? 1 : 0);

    saveBackgroundColor(m_idle_color_ti_button, color_option::st_not_calculated);
    saveBackgroundColor(m_scheduled_color_ti_button, color_option::st_scheduled);
    saveBackgroundColor(m_data_ready_color_ti_button, color_option::st_valid);
    saveBackgroundColor(m_standby_color_ti_button, color_option::st_standby);
    saveBackgroundColor(m_failed_color_ti_button, color_option::st_failed);

    saveBackgroundColor(m_background_color_button, color_option::mapview_background);
    saveBackgroundColor(m_start_color_button, color_option::mapview_ramp_start);
    saveBackgroundColor(m_end_color_button, color_option::mapview_ramp_end);

    auto main_window = MainWindow::TheOne();

    // treeview follow os layout
    main_window->m_treeview->setDmsStyleSheet(GetRegStatusFlags() & RSF_TreeView_FollowOSLayout);

    // hidden items and state colors
    main_window->m_eventlog_model->cached_reg_flags = GetRegStatusFlags();
    if (main_window->m_dms_model->updateCachedDisplayFlags())
        main_window->m_dms_model->reset();

    // drawing size in pixels
    Float32 drawing_size_in_pixels = m_drawing_size->value();
    SetDrawingSizeThresholdValue(drawing_size_in_pixels);
    UInt32  drawing_size_dword = std::bit_cast<UInt32>(drawing_size_in_pixels); // Float32 stored as UInt32(DWORD) in registry
    SetGeoDmsRegKeyDWord("DrawingSizeInPixels", drawing_size_dword);

    setChanged(false);
}
catch (...) {
    catchAndReportException();
}

Float32 GetDrawingSizeInPixels()
{
    auto default_drawing_size_in_pixels = RTC_GetRegDWord(RegDWordEnum::DrawingSizeInPixels);
    UInt32 dms_reg_drawing_size_pixels = GetGeoDmsRegKeyDWord("DrawingSizeInPixels", default_drawing_size_in_pixels);
    Float32 drawing_size_in_pixels = std::bit_cast<Float32>(dms_reg_drawing_size_pixels); // Float32 stored as UInt32(DWORD) in registry
    return drawing_size_in_pixels;
}

void DmsGuiOptionsWindow::restoreOptions()
{   
    auto dms_reg_status_flags = GetRegStatusFlags();
    m_follow_os_layout->setChecked(dms_reg_status_flags & RSF_TreeView_FollowOSLayout);
    m_show_hidden_items->setChecked(dms_reg_status_flags & RSF_AdminMode);
    m_show_thousand_separator->setChecked(dms_reg_status_flags & RSF_ShowThousandSeparator);
    m_toggle_debug_mode->setChecked(dms_reg_status_flags & RSF_DebugMode);
    m_show_state_colors_in_treeview->setChecked(dms_reg_status_flags & RSF_ShowStateColors);
    m_reopen_last_config_at_startup->setChecked(GetGeoDmsRegKeyDWord(dms_params::reg_key_ReopenLastConfigAtStartup, 0) != 0);
    auto drawing_size_in_pixels = GetDrawingSizeInPixels();
    m_drawing_size->setValue(drawing_size_in_pixels);

    setBackgroundColor(m_idle_color_ti_button, color_option::st_not_calculated);
    setBackgroundColor(m_scheduled_color_ti_button, color_option::st_scheduled);
    setBackgroundColor(m_data_ready_color_ti_button, color_option::st_valid);
    setBackgroundColor(m_standby_color_ti_button, color_option::st_standby);
    setBackgroundColor(m_failed_color_ti_button, color_option::st_failed);
    setBackgroundColor(m_background_color_button, color_option::mapview_background);
    setBackgroundColor(m_start_color_button, color_option::mapview_ramp_start);
    setBackgroundColor(m_end_color_button, color_option::mapview_ramp_end);

    setChanged(false);
}

void DmsGuiOptionsWindow::ok()
{
    if (m_changed)
        apply();
    done(QDialog::Accepted);
}

void DmsGuiOptionsWindow::cancel()
{
    restoreOptions();
    done(QDialog::Rejected);
}

//======== BEGIN GUI OPTIONS WINDOW ========

//======== BEGIN ADVANCED OPTIONS WINDOW ========
DmsLocalMachineOptionsWindow::DmsLocalMachineOptionsWindow(QWidget* parent)
    : QDialog(parent)
{
    setupUi(this);

    m_folder_dialog = new QFileDialog(this);
    m_folder_dialog->setFileMode(QFileDialog::FileMode::Directory);

    m_file_dialog = new QFileDialog(this);
    m_file_dialog->setFileMode(QFileDialog::FileMode::ExistingFile);

    connect(m_ld_input, &QLineEdit::textChanged, this, &DmsLocalMachineOptionsWindow::onTextChange);
    connect(m_sd_input, &QLineEdit::textChanged, this, &DmsLocalMachineOptionsWindow::onTextChange);
    connect(m_editor_input, &QLineEdit::textChanged, this, &DmsLocalMachineOptionsWindow::onTextChange);
    connect(m_editor_parameters_input, &QLineEdit::textChanged, this, &DmsLocalMachineOptionsWindow::onTextChange);

    connect(m_ld_folder_dialog, &QPushButton::clicked, this, &DmsLocalMachineOptionsWindow::setLocalDataDirThroughDialog);
    connect(m_sd_folder_dialog, &QPushButton::clicked, this, &DmsLocalMachineOptionsWindow::setSourceDataDirThroughDialog);
    connect(m_editor_folder_dialog, &QPushButton::clicked, this, &DmsLocalMachineOptionsWindow::setEditorProgramThroughDialog);
    connect(m_set_editor_parameters, &QPushButton::clicked, this, &DmsLocalMachineOptionsWindow::showEditorDefaultsMenu);
    m_ld_folder_dialog->setIcon(QIcon(":/res/images/DP_explore.bmp"));
    m_ld_folder_dialog->setText("");
    m_sd_folder_dialog->setIcon(QIcon(":/res/images/DP_explore.bmp"));
    m_sd_folder_dialog->setText("");
    m_editor_folder_dialog->setIcon(QIcon(":/res/images/DP_explore.bmp"));
    m_editor_folder_dialog->setText("");
    m_pp_info->setIcon(QIcon(":/res/images/DP_ValueInfo.bmp"));
    m_param_info->setIcon(QIcon(":/res/images/DP_ValueInfo.bmp"));
    m_tmf_info->setIcon(QIcon(":/res/images/DP_ValueInfo.bmp"));

    // parallel processing
    m_pp0->setChecked(IsMultiThreaded0());
    m_pp1->setChecked(IsMultiThreaded1());
    m_pp2->setChecked(IsMultiThreaded2());
    m_pp3->setChecked(IsMultiThreaded3());
    connect(m_pp0, &QCheckBox::stateChanged, this, &DmsLocalMachineOptionsWindow::onStateChange);
    connect(m_pp1, &QCheckBox::stateChanged, this, &DmsLocalMachineOptionsWindow::onStateChange);
    connect(m_pp2, &QCheckBox::stateChanged, this, &DmsLocalMachineOptionsWindow::onStateChange);
    connect(m_pp3, &QCheckBox::stateChanged, this, &DmsLocalMachineOptionsWindow::onStateChange);

    setSchedulingCheckboxes();
    connect(m_ppF , &QCheckBox::stateChanged, this, &DmsLocalMachineOptionsWindow::onStateChange);
    connect(m_ppQs, &QCheckBox::stateChanged, this, &DmsLocalMachineOptionsWindow::onStateChange);
    connect(m_ppQe, &QCheckBox::stateChanged, this, &DmsLocalMachineOptionsWindow::onStateChange);
    // Shadow and enforce are two modes of ONE tri-state setting, not independent flags, so ticking
    // either clears the other -- the same relation /Sq and /SQ have on the command line.
    connect(m_ppQs, &QCheckBox::toggled, this, [this](bool on) { if (on) m_ppQe->setChecked(false); });
    connect(m_ppQe, &QCheckBox::toggled, this, [this](bool on) { if (on) m_ppQs->setChecked(false); });

    // flush threshold
    m_flush_threshold->setTickPosition(QSlider::TickPosition::TicksBelow);
    connect(m_flush_threshold, &QSlider::valueChanged, this, &DmsLocalMachineOptionsWindow::onFlushThresholdValueChange);
    connect(m_tracelog, &QCheckBox::stateChanged, this, &DmsLocalMachineOptionsWindow::onStateChange);

    // ok/apply/cancel buttons
    m_ok->setAutoDefault(true);
    m_ok->setDefault(true);
    m_undo->setDisabled(true);
    connect(m_ok, &QPushButton::released, this, &DmsLocalMachineOptionsWindow::ok);
    connect(m_cancel, &QPushButton::released, this, &DmsLocalMachineOptionsWindow::cancel);
    connect(m_undo, &QPushButton::released, this, &DmsLocalMachineOptionsWindow::restoreOptions);

    restoreOptions();
    onFlushThresholdValueChange(m_flush_threshold->value());
    setWindowModality(Qt::ApplicationModal);
    setAttribute(Qt::WA_DeleteOnClose);
    setChanged(false);
}

// What the dialog shows for a data folder: the stored value or, when none is stored, the folder that the engine
// uses then, which differs per platform. Opening the dialog stores nothing: it stored the Windows folder, also on
// Linux and also when it was cancelled (QT-A08).
static QString shownDataDir(CharPtr regKeyName, const SharedStr& effectiveDir)
{
    auto storedDir = GetGeoDmsRegKey(regKeyName);
    return QString::fromUtf8(storedDir.empty() ? effectiveDir.c_str() : storedDir.c_str());
}

static QString shownLocalDataDir()  { return shownDataDir("LocalDataDir",  GetLocalDataDir()); }
static QString shownSourceDataDir() { return shownDataDir("SourceDataDir", GetSourceDataDir()); }

struct EditorFields
{
    QString application, parameters;
    bool operator ==(const EditorFields&) const = default;
};

// The editor's command line, split into the two fields that show it.
static EditorFields shownEditor()
{
    // The first token is the application; everything after it is the parameter string. The
    // application's surrounding quotes must drive the split, while quotes inside the
    // parameters (e.g. around %F) must survive as literal characters: temporarily triple
    // up every quote, restore only the application's opening/closing pair to single quotes,
    // then split.
    auto cmd_qstring = QString::fromStdString(getEditorCommand());
    cmd_qstring.replace(QString("\""), QString("\"\"\""));
    if (cmd_qstring.startsWith("\"\"\""))
    {
        cmd_qstring.replace(0, 3, "\"");
        auto closing_quotes = cmd_qstring.indexOf("\"\"\"");
        if (closing_quotes >= 0)
            cmd_qstring.replace(closing_quotes, 3, "\"");
    }

    QStringList args = QProcess::splitCommand(cmd_qstring);
    if (args.isEmpty())
        return {};
    QString application = "\"" + args.takeFirst() + "\"";
    return { application, args.join(" ") };
}

void DmsLocalMachineOptionsWindow::setInitialLocalDataDirValue()
{
    m_ld_input->setText(shownLocalDataDir());
}

void DmsLocalMachineOptionsWindow::setInitialSourceDatDirValue()
{
    m_sd_input->setText(shownSourceDataDir());
}

void DmsLocalMachineOptionsWindow::setInitialEditorValue()
{
    auto editor = shownEditor();
    m_editor_input->setText(editor.application);
    m_editor_parameters_input->setText(editor.parameters);
}

void DmsLocalMachineOptionsWindow::setInitialMemoryFlushThresholdValue()
{
    auto flush_threshold = RTC_GetRegDWord(RegDWordEnum::MemoryFlushThreshold);
    m_flush_threshold->setValue(flush_threshold);
}

// Unlike parallel-processing 0..3, free-store drainage and resource-aware scheduling are not bits in
// the StatusFlags DWORD: each is a registry DWORD of its own (MemoryDrainage, ResourceAwareScheduling).
// They are read through RTC_GetRegDWord because that is the value the engine actually acts on -- it
// applies the same registry lookup and built-in default, and it also reflects a /SF, /CF, /Sq or /SQ
// given on the command line for this session, so the dialog shows what is in force rather than only
// what is stored.
void DmsLocalMachineOptionsWindow::setSchedulingCheckboxes()
{
    m_ppF->setChecked(RTC_GetRegDWord(RegDWordEnum::MemoryDrainage) != 0);

    auto scheduling = RTC_GetRegDWord(RegDWordEnum::ResourceAwareScheduling);
    m_ppQs->setChecked(scheduling == DWORD(resource_scheduling::shadow));
    m_ppQe->setChecked(scheduling >= DWORD(resource_scheduling::enforce));
}

void DmsLocalMachineOptionsWindow::restoreOptions()
{
    {
        const QSignalBlocker blocker1(m_ld_input);
        const QSignalBlocker blocker2(m_sd_input);
        const QSignalBlocker blocker3(m_editor_input);
        const QSignalBlocker blocker3b(m_editor_parameters_input);
        const QSignalBlocker blocker4(m_flush_threshold);
        const QSignalBlocker blocker5(m_pp0);
        const QSignalBlocker blocker6(m_pp1);
        const QSignalBlocker blocker7(m_pp2);
        const QSignalBlocker blocker8(m_pp3);
        const QSignalBlocker blocker9(m_tracelog);
        const QSignalBlocker blocker10(m_ppF);
        const QSignalBlocker blocker11(m_ppQs);
        const QSignalBlocker blocker12(m_ppQe);

        setInitialLocalDataDirValue();
        setInitialSourceDatDirValue();
        setInitialEditorValue();
        setInitialMemoryFlushThresholdValue();
        m_pp0->setChecked(IsMultiThreaded0());
        m_pp1->setChecked(IsMultiThreaded1());
        m_pp2->setChecked(IsMultiThreaded2());
        m_pp3->setChecked(IsMultiThreaded3());
        setSchedulingCheckboxes();
        m_tracelog->setChecked(GetRegStatusFlags() & RSF_TraceLogFile);
    }
    setChanged(false);
}

void DmsLocalMachineOptionsWindow::cancel()
{
    restoreOptions();
    done(QDialog::Rejected);
}

void DmsLocalMachineOptionsWindow::apply()
{
    // Store only what the user changed: a field can show a default, or a folder from the environment
    // (GEODMS_directories_LocalDataDir), and changing another option must not make that the stored value.
    if (m_ld_input->text() != shownLocalDataDir())
        SetGeoDmsRegKeyString("LocalDataDir", m_ld_input->text().toStdString().c_str());
    if (m_sd_input->text() != shownSourceDataDir())
        SetGeoDmsRegKeyString("SourceDataDir", m_sd_input->text().toStdString().c_str());

    // Store the resulting command line (Application + Parameters); the editor type itself
    // is not remembered -- only these values are used to start the editor.
    EditorFields editor{ m_editor_input->text(), m_editor_parameters_input->text() };
    if (editor != shownEditor())
        SetGeoDmsRegKeyString("DmsEditor", (editor.application + " " + editor.parameters).toStdString().c_str());

    SetStatusFlag(RSF_SuspendForGUI, m_pp0->isChecked());
    SetStatusFlag(RSF_MultiThreading1, m_pp1->isChecked());
    SetStatusFlag(RSF_MultiThreading2, m_pp2->isChecked());
    SetStatusFlag(RSF_MultiThreading3, m_pp3->isChecked());
    SetStatusFlag(RSF_TraceLogFile, m_tracelog->isChecked());

    // Not status-flag bits: each of these is its own registry DWORD. Persist it AND update the
    // in-process cached value, so the setting takes effect in this session exactly as /SF, /Sq and
    // /SQ do -- RTC_SetCachedDWord / SetResourceScheduling only touch the cache, the reg key only
    // the next session, and both are wanted.
    DWORD drainage = m_ppF->isChecked() ? 1 : 0;
    SetGeoDmsRegKeyDWord("MemoryDrainage", drainage);
    RTC_SetCachedDWord(RegDWordEnum::MemoryDrainage, drainage);
    SetFreeStackDrainageEnabled(drainage != 0);

    auto scheduling = m_ppQe->isChecked() ? resource_scheduling::enforce
        : m_ppQs->isChecked() ? resource_scheduling::shadow
        : resource_scheduling::off;
    SetGeoDmsRegKeyDWord("ResourceAwareScheduling", DWORD(scheduling));
    SetResourceScheduling(scheduling);

    MainWindow::TheOne()->updateTracelogHandle();

    // flush threshold
    auto flushThreshold = m_flush_threshold->value();
    SetGeoDmsRegKeyDWord("MemoryFlushThreshold", flushThreshold);
    RTC_SetCachedDWord(RegDWordEnum::MemoryFlushThreshold, flushThreshold);

    setChanged(false);
}

void DmsLocalMachineOptionsWindow::setChanged(bool isChanged)
{
    m_changed = isChanged;
    //m_cancel->setEnabled(isChanged);
    m_undo->setEnabled(isChanged);
}

void DmsLocalMachineOptionsWindow::ok()
{
    if (m_changed)
        apply();
    done(QDialog::Accepted);
}

void DmsLocalMachineOptionsWindow::onStateChange()
{
    setChanged(true);
}

void DmsLocalMachineOptionsWindow::onTextChange()
{
    setChanged(true);
}

void DmsLocalMachineOptionsWindow::setLocalDataDirThroughDialog()
{
    auto new_local_data_dir_folder = m_folder_dialog->QFileDialog::getExistingDirectory(this, tr("Open LocalData Directory"), m_ld_input->text(),
        QFileDialog::ShowDirsOnly | QFileDialog::DontResolveSymlinks);

    if (!new_local_data_dir_folder.isEmpty())
        m_ld_input->setText(new_local_data_dir_folder);
}

void DmsLocalMachineOptionsWindow::setSourceDataDirThroughDialog()
{
    auto new_source_data_dir_folder = m_folder_dialog->QFileDialog::getExistingDirectory(this, tr("Open SourceData Directory"), m_sd_input->text(),
        QFileDialog::ShowDirsOnly | QFileDialog::DontResolveSymlinks);
    if (!new_source_data_dir_folder.isEmpty())
        m_sd_input->setText(new_source_data_dir_folder);
}

void DmsLocalMachineOptionsWindow::setEditorProgramThroughDialog()
{
#if defined(_WIN32)
    auto programFolder = "C:/Program Files";
    auto programFilter = tr("Exe files (*.exe)");
#else
    auto programFolder = "/usr/bin";
    auto programFilter = tr("All files (*)"); // a program has no extension of its own here
#endif
    auto new_editor_program = m_folder_dialog->QFileDialog::getOpenFileName(this, tr("Select Editor Program"), programFolder, programFilter);
    if (!new_editor_program.isEmpty())
    {
        m_editor_input->setText("\"" + new_editor_program + "\""); // set quoted .exe editor program
        // A hand-picked editor gets generic default parameters the user can refine.
        m_editor_parameters_input->setText("\"%F\" -%L");
    }
}

void DmsLocalMachineOptionsWindow::showEditorDefaultsMenu()
{
    // Popup offering the supported editors; picking one fills the Application and Parameters
    // fields with its located executable and default parameter template (both stay editable).
    QMenu menu(this);
    for (const auto& choice : getEditorChoices())
    {
        QAction* action = menu.addAction(QString::fromStdString(choice.label));
        action->setEnabled(choice.found); // editors not installed on this machine are shown but disabled
        const QString application = QString::fromStdString(choice.application);
        const QString parameters  = QString::fromStdString(choice.parameters);
        connect(action, &QAction::triggered, this, [this, application, parameters]() {
            m_editor_input->setText(application);
            m_editor_parameters_input->setText(parameters);
            setChanged(true);
        });
    }
    menu.exec(m_set_editor_parameters->mapToGlobal(QPoint(0, m_set_editor_parameters->height())));
}

void DmsLocalMachineOptionsWindow::onFlushThresholdValueChange(int value)
{
    m_flush_threshold_text->setText(QString::number(value).rightJustified(3, ' ') + "%");
    setChanged(true);
}
//======== END ADVANCED OPTIONS WINDOW ========

//======== BEGIN CONFIG OPTIONS WINDOW ========

bool IsOverridableConfigSetting(const TreeItem* tiCursor)
{
    if (!IsDataItem(tiCursor))
        return false;
    auto adi = AsDataItem(tiCursor);
    auto avu = adi->GetAbstrValuesUnit();
    if (!avu) // a values unit that does not resolve, such as a mistyped one
        return false;
    return avu->GetUnitClass() == Unit<SharedStr>::GetStaticClass();
}


DmsConfigOptionsWindow::DmsConfigOptionsWindow(QWidget* parent) 
    : QDialog(parent)
{
    setupUi(this);

    unsigned int nrRows = 4;

    // Add "Session" column header programmatically
    auto lbl_session_only = new QLabel("Session", this);
    lbl_session_only->setFont(QFont(QApplication::font().family(), 10));
    lbl_session_only->setToolTip("When checked, the override is only stored for the current session and not persisted to the registry");
    gridLayout->addWidget(lbl_session_only, 3, 2);

    // Move the configured value label to column 3
    gridLayout->removeWidget(lbl_configured_or_overridden_value);
    gridLayout->addWidget(lbl_configured_or_overridden_value, 3, 3);

    auto tiCursor = getFirstOverridableOption();
    if (tiCursor)
    {
        GuiReadLock lockHolder;
        for (; tiCursor; tiCursor = tiCursor->GetNextItem())
        {
            if (!IsOverridableConfigSetting(tiCursor))
                continue;
            auto adi = AsDataItem(tiCursor);

            auto tiName = SharedStr(tiCursor->GetName());
            auto label= new QLabel(tiName.c_str(), this);

            auto option_cbx = new QCheckBox(this);
            auto session_only_cbx = new QCheckBox(this);
            session_only_cbx->setToolTip("When checked, the override is only stored for the current session and not persisted to the registry");
            auto option_input = new QLineEdit(this);
            connect(option_cbx, &QCheckBox::toggled, this, &DmsConfigOptionsWindow::onCheckboxToggle);
            connect(session_only_cbx, &QCheckBox::toggled, this, &DmsConfigOptionsWindow::onSessionOnlyToggle);
            connect(option_input, &QLineEdit::textChanged, this, &DmsConfigOptionsWindow::onTextChange);

            gridLayout->addWidget(label, nrRows, 0);
            gridLayout->addWidget(option_cbx, nrRows, 1);
            gridLayout->addWidget(session_only_cbx, nrRows, 2);
            gridLayout->addWidget(option_input, nrRows, 3);

            SharedDataItemInterestPtr data_item = adi;

            PreparedDataReadLock drl(adi, "DmsConfigOptionsWindow"); // interestCount held by m_Options;
            auto configuredValue = data_item->GetRefObj()->AsString(0, lockHolder, FormattingFlags::None);

            m_Options.emplace_back(ConfigOption{ std::move(tiName), std::move(configuredValue), option_cbx, session_only_cbx, option_input });

            nrRows++;
        }
    }

    // default height of window
    QFontMetrics fm(QApplication::font());
    auto window_height = nrRows*fm.height() + 250;
    resize(800, window_height);

    // ok/cancel/undo buttons
    auto box_layout = new QHBoxLayout(this);
    m_ok = new QPushButton("Ok", this);
    dms_params::SetDialogButtonSize(m_ok);
    m_ok->setAutoDefault(true);
    m_ok->setDefault(true);
    m_cancel = new QPushButton("Cancel", this);
    dms_params::SetDialogButtonSize(m_cancel);
    m_undo = new QPushButton("Undo", this);
    dms_params::SetDialogButtonSize(m_undo);

    connect(m_ok, &QPushButton::released, this, &DmsConfigOptionsWindow::ok);
    connect(m_cancel, &QPushButton::released, this, &DmsConfigOptionsWindow::cancel);
    connect(m_undo, &QPushButton::released, this, &DmsConfigOptionsWindow::resetValues);

    QWidget* spacer = new QWidget(this);
    spacer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    gridLayout->addWidget(spacer, nrRows+1, 0, 1, 4);

    QWidget* button_spacer = new QWidget(this);
    button_spacer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Minimum);
    box_layout->addWidget(button_spacer);
    box_layout->addWidget(m_ok);
    box_layout->addWidget(m_cancel);
    box_layout->addWidget(m_undo);
    gridLayout->addLayout(box_layout, nrRows+2, 3, 1, 1);

    setWindowModality(Qt::ApplicationModal);
    setAttribute(Qt::WA_DeleteOnClose);
    resetValues();
}

auto DmsConfigOptionsWindow::getFirstOverridableOption() -> const TreeItem*
{
    static TokenID tConfigSettings = GetTokenID_mt("ConfigSettings");
    static TokenID tOverridable = GetTokenID_mt("Overridable");

    auto tiRoot = MainWindow::TheOne()->getRootTreeItem();
    if (!tiRoot) return nullptr;

    auto tiConfigSettings = tiRoot->GetSubTreeItemByID(tConfigSettings);
    if (!tiConfigSettings) return nullptr;

    auto tiOverridableSettings = tiConfigSettings->GetSubTreeItemByID(tOverridable);
    if (!tiOverridableSettings) return nullptr;

    auto tiCursor = tiOverridableSettings->_GetFirstSubItem();
    for (; tiCursor; tiCursor = tiCursor->GetNextItem())
    {
        if (IsOverridableConfigSetting(tiCursor))
            return tiCursor;
    }
    return nullptr;
}

bool DmsConfigOptionsWindow::hasOverridableConfigOptions()
{
    auto firstOption = getFirstOverridableOption();
    return firstOption != nullptr;
}

void DmsConfigOptionsWindow::setChanged(bool isChanged)
{
    m_changed = isChanged;
    //m_cancel->setEnabled(isChanged);
    m_undo->setEnabled(isChanged);
}

void DmsConfigOptionsWindow::resetValues()
{
    if (m_Options.size())
    {
#ifdef _WIN32
        RegistryHandleLocalMachineRO regLM;
#endif
        for (auto& option : m_Options)
        {
            bool hasSessionLocalOverride = HasSessionLocalOverride(option.name.c_str());
#ifdef _WIN32
            bool hasRegistryOverride = regLM.ValueExists(option.name.c_str());
#else
            bool hasRegistryOverride = false;
#endif
            bool valueExists = hasSessionLocalOverride || hasRegistryOverride;
            option.override_cbx->setChecked(valueExists);
            option.session_only_cbx->setChecked(hasSessionLocalOverride);
        }
    }
    updateAccordingToCheckboxStates();

    setChanged(false);
}

void DmsConfigOptionsWindow::updateAccordingToCheckboxStates()
{
    if (m_Options.size())
    {
#ifdef _WIN32
        RegistryHandleLocalMachineRO regLM;
#endif
        for (auto& option : m_Options)
        {
            bool hasSessionLocalOverride = HasSessionLocalOverride(option.name.c_str());
#ifdef _WIN32
            bool hasRegistryOverride = regLM.ValueExists(option.name.c_str());
#else
            bool hasRegistryOverride = false;
#endif
            bool valueOverridden = option.override_cbx->isChecked();

            if (valueOverridden)
            {
                if (hasSessionLocalOverride)
                    option.override_value->setText(GetSessionLocalOverride(option.name.c_str()).c_str());
#ifdef _WIN32
                else if (hasRegistryOverride)
                    option.override_value->setText(regLM.ReadString(option.name.c_str()).c_str());
#endif
                else
                    option.override_value->setText(option.configured_value.c_str());
            }
            else
            {
                option.override_value->setText(option.configured_value.c_str());
                option.session_only_cbx->setChecked(false);  // Uncheck Session when Override is unchecked
            }

            option.override_value->setEnabled(valueOverridden);
            option.session_only_cbx->setEnabled(valueOverridden);
        }
    }
}

void DmsConfigOptionsWindow::onTextChange()
{
    setChanged(true);
}

void DmsConfigOptionsWindow::onCheckboxToggle()
{
    updateAccordingToCheckboxStates();
    setChanged(true);
}

void DmsConfigOptionsWindow::onSessionOnlyToggle()
{
    setChanged(true);
}

void DmsConfigOptionsWindow::apply()
try {
    if (m_Options.size())
    {
#ifdef _WIN32
        RegistryHandleLocalMachineRW regLM;
#endif
        for (auto& option : m_Options)
        {
#ifdef _WIN32
            bool hasRegistryOverride = regLM.ValueExists(option.name.c_str());
#else
            bool hasRegistryOverride = false;
#endif
            bool valueOverridden = option.override_cbx->isChecked();
            bool isSessionOnly = option.session_only_cbx->isChecked();

            if (valueOverridden)
            {
                QByteArray overrideValue = option.override_value->text().toUtf8();
                if (isSessionOnly)
                {
                    // Store in session-local cache only
                    SetSessionLocalOverride(option.name.c_str(), overrideValue.constData());
#ifdef _WIN32
                    // Remove from registry if it exists
                    if (hasRegistryOverride)
                        regLM.DeleteValue(option.name.c_str());
#endif
                }
                else
                {
#ifdef _WIN32
                    // Store in registry, and clear the session-local override that would shadow it
                    regLM.WriteString(option.name.c_str(), CharPtrRange(overrideValue.cbegin(), overrideValue.cend()));
                    ClearSessionLocalOverride(option.name.c_str());
#else
                    // On Linux, the session-local cache is the only store (no registry)
                    SetSessionLocalOverride(option.name.c_str(), overrideValue.constData());
#endif
                }
            }
            else
            {
                // Clear both session-local and registry overrides
                ClearSessionLocalOverride(option.name.c_str());
#ifdef _WIN32
                if (hasRegistryOverride)
                    regLM.DeleteValue(option.name.c_str());
#endif
            }
        }
    }

    setChanged(false);
}
catch (...) {
    catchAndReportException();
}


void DmsConfigOptionsWindow::ok()
{
    if (m_changed)
        apply();
    done(QDialog::Accepted);
}

void DmsConfigOptionsWindow::cancel()
{
    resetValues();
    done(QDialog::Rejected);
}


//======== END CONFIG OPTIONS WINDOW ========