// Copyright (C) 1998-2025 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#include "ShvDllPCH.h"

#if defined(CC_PRAGMAHDRSTOP)
#pragma hdrstop
#endif //defined(CC_PRAGMAHDRSTOP)

#include "EditPalette.h"
#include "ptr/SharedTreePtr.h"

#include "mci/ValueClass.h"
#include "mci/ValueComposition.h"
#include "mci/CompositeCast.h"
#include "ser/AsString.h"
#include "utl/IncrementalLock.h"
#include "utl/StrFormat.h"

#include "AbstrUnit.h"
#include "DataArray.h"
#include "DataController.h"
#include "TreeItemClass.h"
#include "PropFuncs.h"

#include "StgBase.h"

#include "ValuesTable.h"

#include "ClassBreakClipboard.h"
#include "DataView.h"
#include "DataItemColumn.h"
#include "GraphicLayer.h"
#include "KeyFlags.h"
#include "LayerControl.h"
#include "MenuData.h"
#include "MouseEventDispatcher.h"
#include "PaletteControl.h"
#include "ScrollPort.h"
#include "ShvDllInterface.h"
#include "Theme.h"

//----------------------------------------------------------------------
// class  : NumericEditControl
//----------------------------------------------------------------------

NumericEditControl::NumericEditControl(MovableObject* owner)
	:	EditableTextControl(owner, true, DEF_TEXT_PIX_WIDTH / 2)
	,	m_Value(0)
{}

void   NumericEditControl::SetOrgText (SizeT recNo, CharPtr textData)
{
	dms_assert(recNo == 0);
	AssignValueFromCharPtr(m_Value, textData);
	SetText(GetAsText());
}

SharedStr NumericEditControl::GetAsText() const
{
	return AsDataStr(m_Value);
}

SharedStr NumericEditControl::GetOrgText (SizeT recNo, GuiReadLock& lock) const
{
	assert(recNo == 0);
	// FormattingFlags::None (no thousand separator) so the edit-buffer text
	// round-trips through AssignValueFromCharPtr on commit. With the default
	// ThousandSeparator the C-locale parser would either truncate at the
	// first separator character or interpret it as a decimal point and then
	// truncate to int -- both drop data (issue #1112). The non-edit caption
	// keeps the thousand-separator format via GetAsText for readability.
	return AsString(m_Value, FormattingFlags::None);
}

bool NumericEditControl::OnKeyDown(UInt32 nVirtKey)
{
	if ( KeyInfo::IsChar(nVirtKey) )
	{
		char ch = nVirtKey;
		if (ch >= 0x20 && !(ch >= '0' && ch <= '9') && ch != '.' && ch != 'e' && ch != 'E' && ch != '+' && ch != '-')
		{
			MessageBeep(-1);
			return true;
		}
	}
	return base_type::OnKeyDown(nVirtKey);
}

void NumericEditControl::SetValue(Float64 v)
{
	if (m_Value == v)
		return;
	m_Value = v;
	SetText( GetAsText() );
}

Float64 NumericEditControl::GetValue() const
{
	return m_Value;
}

//----------------------------------------------------------------------
// class  : PaletteButton
//----------------------------------------------------------------------


const TPoint editPaletteButtonClientSize = shp2dms_order<TType>(DEF_TEXT_PIX_WIDTH*2, DEF_TEXT_PIX_HEIGHT);

PaletteButton::PaletteButton(MovableObject* owner,const AbstrUnit* paletteDomain)
	:	TextControl(owner, editPaletteButtonClientSize.X(), editPaletteButtonClientSize.Y(),  "")
	,	m_PaletteDomain()
{
	if(paletteDomain)
		OnSetDomain(paletteDomain);
}

void PaletteButton::OnSetDomain(const AbstrUnit* newDomain)
{
	m_PaletteDomain = make_weak_tree(newDomain);
	if (auto pd = m_PaletteDomain.lock())
		SetText(pd->GetDisplayName());
}

//----------------------------------------------------------------------
// class  : EditPaletteControl
//----------------------------------------------------------------------

EditPaletteControl::EditPaletteControl(DataView* dv, const AbstrDataItem* themeAttr)
	:	ViewControl     (dv)
	,	m_ThemeAttr     (themeAttr)
{}

void EditPaletteControl::Init(DataView* dv, GraphicLayer* layer)
{
	m_TableView = make_shared_gr<TableViewControl>(dv)(dv, "PaletteData");
	m_PaletteControl = make_shared_gr<PaletteControl>(m_TableView->GetTableScrollPort(), layer, false)();
	Init();
}

EditPaletteControl::EditPaletteControl(DataView* dv)
	:	ViewControl(dv)
{}

void EditPaletteControl::Init(AbstrDataItem* classAttr, const AbstrDataItem* themeAttr, const AbstrUnit* themeUnit)
{
	AddBreakColumn(classAttr, themeAttr, themeUnit);
}

void EditPaletteControl::AddBreakColumn(AbstrDataItem* classAttr, const AbstrDataItem* themeAttr, const AbstrUnit* themeUnit)
{
	dms_assert(!m_TableView     );
	dms_assert(!m_PaletteControl);

	auto dv = GetDataView().lock(); if (!dv) return;

	m_ThemeAttr     = themeAttr;
	m_TableView     = make_shared_gr<TableViewControl>(dv.get())(dv.get(), "PaletteData");
	m_PaletteControl= make_shared_gr<PaletteControl>  (m_TableView->GetTableScrollPort(), classAttr, themeAttr, themeUnit, dv.get())();

	Init();

}
SharedStr EditPaletteControl::GetCaption() const
{
	return mySSPrintF("PaletteEditor for {} ({})"
		,	m_ThemeAttr ? m_ThemeAttr->GetDisplayName() : SharedStr()
		,	m_PaletteControl ? m_PaletteControl->GetCaption() : SharedStr()
		);
}

bool EditPaletteControl::CanContain(const AbstrDataItem* attr) const
{
	return false; // edit palette control can never accept another dataitem

	if (!attr)
		return false;
	if (m_PaletteControl)
		return m_PaletteControl->CanContain(attr);
	else
		return attr->IsEditable();
}

void EditPaletteControl::Init()
{
	m_txtDomain    = std::make_shared<TextControl>(this, DEF_TEXT_PIX_WIDTH / 2);
	m_txtNrClasses = std::make_shared<TextControl>(this, DEF_TEXT_PIX_WIDTH / 2);
	m_numNrClasses = std::make_shared<NumericEditControl>(this);

	m_Line1 = std::make_shared<TextControl>(this, 0,0);
	m_Line2 = std::make_shared<TextControl>(this, 0,0);

	m_TableView->SetOwner(this);
	m_TableView->SetTableControl(m_PaletteControl.get());

	m_PaletteButton = std::make_shared<PaletteButton>(this, m_PaletteControl->GetPaletteDomain());

	m_txtDomain   ->SetText(SharedStr("Domain:"));
	m_txtNrClasses->SetText(SharedStr("#Classes"));
	m_PaletteButton->SetBorder(true);
	m_numNrClasses ->SetBorder(true);

	m_Line1->SetBorder(true);
	m_Line2->SetBorder(true);

	InsertEntry(m_txtDomain.get());
	InsertEntry(m_PaletteButton.get());
	InsertEntry(m_txtNrClasses.get());
	InsertEntry(m_numNrClasses.get());
	InsertEntry(m_Line1.get());
	InsertEntry(m_TableView.get());
	InsertEntry(m_Line2.get());

/*
	auto dv = GetDataView().lock();
	if (dv)
		SetClientSize(TPoint(dv->ViewLogicalRect().Size()));
*/

}

void EditPaletteControl::ProcessSize(CrdPoint viewClientSize)
{
	if (!m_PaletteButton)
		return;

	auto clientRect = CrdRect(Point<CrdType>(0,0), viewClientSize);

	m_txtDomain    ->MoveTo(shp2dms_order<CrdType>(0, BORDERSIZE));
	m_PaletteButton->MoveTo(shp2dms_order<CrdType>(BORDERSIZE, 0) + TopRight(m_txtDomain    ->GetCurrClientRelLogicalRect())); m_PaletteButton->SetClientSize(editPaletteButtonClientSize);
	m_txtNrClasses ->MoveTo(shp2dms_order<CrdType>(BORDERSIZE, 0) + TopRight(m_PaletteButton->GetCurrClientRelLogicalRect()));
	m_numNrClasses ->MoveTo(shp2dms_order<CrdType>(BORDERSIZE, 0) + TopRight(m_txtNrClasses ->GetCurrClientRelLogicalRect()));


	clientRect.first .Y() += editPaletteButtonClientSize.Y() + 3*BORDERSIZE;
	clientRect.second.Y() -= editPaletteButtonClientSize.Y() + 3*BORDERSIZE; 

	MakeMin(clientRect.second.Y(), viewClientSize.Y());
	MakeMin(clientRect.first.Y(), clientRect.second.Y());

	if (clientRect.first.X() < clientRect.second.X()) ++clientRect.first .X();
	if (clientRect.first.X() < clientRect.second.X()) --clientRect.second.X();

	m_Line1->SetClientRect(CrdRect(TopLeft   (clientRect), TopRight   (clientRect)));
	m_Line2->SetClientRect(CrdRect(BottomLeft(clientRect), BottomRight(clientRect)));

	clientRect.first.Y() += BORDERSIZE;
	clientRect.second.Y() -= BORDERSIZE;

	MakeMin(clientRect.second.Y(), viewClientSize.Y());
	MakeMin(clientRect.first .Y(), clientRect.second.Y());

	if (clientRect.first .X() > 0                 ) --clientRect.first.X();
	if (clientRect.second.X() < viewClientSize.X()) ++clientRect.second.X();

	m_TableView->SetClientRect(clientRect);
}

void EditPaletteControl::DoUpdateView() 
{
	UpdateNrClasses();
}

EditPaletteControl::~EditPaletteControl()
{}

void EditPaletteControl::DoInvalidate () const
{
	base_type::DoInvalidate();

	dms_assert(!m_State.HasInvalidationBlock());

	m_SortedUniqueValueCache = {};

	m_CountsUpdated = false;

	dms_assert(DoesHaveSupplInterest() || !GetInterestCount());
}

bool EditPaletteControl::OnCommand(ToolButtonID id)
{
	return base_type::OnCommand(id) || m_TableView->OnCommand(id);
}

void EditPaletteControl::UpdateCounts()
{
	if (m_CountsUpdated)
		return;
	dms_assert(m_SortedUniqueValueCache.first.empty());

	const AbstrDataItem* adi = m_ThemeAttr;
	if (adi && adi->GetAbstrValuesUnit()->GetValueType()->IsNumeric() && adi->GetValueComposition() == ValueComposition::Single)
		m_SortedUniqueValueCache = PrepareWeededCounts(adi, MAX_PAIR_COUNT);
	else
		m_SortedUniqueValueCache = {};
	m_CountsUpdated = true;
}

void EditPaletteControl::FillMenu(MouseEventDispatcher& med)
{
	UpdateCounts();

	SizeT k = GetNrRequestedClasses();
	SizeT m = m_SortedUniqueValueCache.first.size();
	SizeT maxK = GetDomain()->GetValueType()->GetMaxValueAsFloat64();

	if (m && m_PaletteControl->GetBreakAttr())
	{
		bool hasZeroIssue = m && m_SortedUniqueValueCache.first[0].first <= 0 && m_SortedUniqueValueCache.first.back().first >= 0;
		SubMenu subMenu(med.m_MenuData, "Classify "+m_ThemeAttr->GetDisplayName()); // SUBMENU
		med.m_MenuData.push_back( MenuItem(SharedStr("Unique Values"),          make_MembFuncCmd(&EditPaletteControl::ClassifyUniqueValues ), this, (m<=maxK)   ?0:MFS_GRAYED) );
		med.m_MenuData.push_back(MenuItem(SharedStr("Equal Counts non-zero"), make_MembFuncCmd(&EditPaletteControl::ClassifyNZEqualCount), this, (m > 1 && hasZeroIssue) ? 0 : MFS_GRAYED));
		med.m_MenuData.push_back( MenuItem(SharedStr("Equal Counts"),           make_MembFuncCmd(&EditPaletteControl::ClassifyEqualCount   ), this, (m>1)       ?0:MFS_GRAYED) );
		med.m_MenuData.push_back(MenuItem(SharedStr("Equal Interval non-zero"), make_MembFuncCmd(&EditPaletteControl::ClassifyNZEqualInterval), this, (m > 1 && k > 1 && hasZeroIssue) ? 0 : MFS_GRAYED));
		med.m_MenuData.push_back( MenuItem(SharedStr("Equal Interval"),         make_MembFuncCmd(&EditPaletteControl::ClassifyEqualInterval), this, (m>1 && k>1)?0:MFS_GRAYED) );
		med.m_MenuData.push_back( MenuItem(SharedStr("JenksFisher non-zero"),   make_MembFuncCmd(&EditPaletteControl::ClassifyNZJenksFisher), this, (m > k && k > 1 && hasZeroIssue) ? 0 : MFS_GRAYED));
		med.m_MenuData.push_back( MenuItem(SharedStr("JenksFisher"),            make_MembFuncCmd(&EditPaletteControl::ClassifyCRJenksFisher), this, (m>k && k>1)?0:MFS_GRAYED) );
		med.m_MenuData.push_back( MenuItem(SharedStr("Logarithmic Intervals"), make_MembFuncCmd(&EditPaletteControl::ClassifyLogInterval  ), this, (m>1 && k>1 && m_SortedUniqueValueCache.first[0].first >= 0)?0:MFS_GRAYED) );
	}
	auto dic = med.m_MenuData.m_DIC.lock();
	if (dic)
	{		
		if (dic->GetActiveAttr() && dic->GetActiveAttr() == m_PaletteControl->GetLabelTextAttr())
			med.m_MenuData.push_back( MenuItem(SharedStr("ReLabel"), make_MembFuncCmd(&EditPaletteControl::ReLabelRanges), this, 0) );
	}

	// issue #734: appended after the existing entries on purpose, since the GUI test scripts
	// address the Classify submenu of this menu by item index.
	auto breakAttr = m_PaletteControl->GetBreakAttr();
	med.m_MenuData.push_back( MenuItem(SharedStr("&Copy Classbreaks")
		, make_MembFuncCmd(&EditPaletteControl::CopyClassBreaks), this, breakAttr ? 0 : MFS_GRAYED) );
	med.m_MenuData.push_back( MenuItem(SharedStr("&Paste Classbreaks")
		, make_MembFuncCmd(&EditPaletteControl::PasteClassBreaks), this, (breakAttr && ClipBoard_HasClassBreaks()) ? 0 : MFS_GRAYED) );

	base_type::FillMenu(med);
}

// The class attributes this editor works on: those of the layer's active theme when it was
// opened from a layer control, and the ones handed to the PaletteControl otherwise.
static ClassBreakItems GetItemsOfPaletteControl(const PaletteControl* pc)
{
	assert(pc);

	if (auto layer = pc->GetLayer())
		if (auto items = ClassBreaks_GetItems(layer->GetActiveTheme().get()))
		{
			// The palette domain still resolves its label to the configured item, while this editor
			// may already show a view-local copy of it, made for an edit (issue #634). Copy what the
			// user sees.
			if (auto shownLabelAttr = pc->GetLabelTextAttr())
				items.m_LabelAttr = const_cast<AbstrDataItem*>(shownLabelAttr);
			return items;
		}

	ClassBreakItems result;
	auto breakAttr = pc->GetBreakAttr();
	if (!breakAttr)
		return result;

	result.m_BreakAttr = const_cast<AbstrDataItem*>(breakAttr);
	result.m_PaletteDomain = breakAttr->GetAbstrDomainUnit();
	result.m_ColorAttr = const_cast<AbstrDataItem*>(pc->GetPaletteAttr());
	result.m_LabelAttr = const_cast<AbstrDataItem*>(pc->GetLabelTextAttr());
	return result;
}

void EditPaletteControl::CopyClassBreaks()
{
	auto items = GetItemsOfPaletteControl(m_PaletteControl.get());
	if (!items)
		throwDmsErrF("CopyClassBreaks: this palette has no class breaks to copy");

	if (!ClassBreaks_ToClipboard(items.m_BreakAttr.get_ptr(), items.m_ColorAttr.get_ptr(), items.m_LabelAttr.get_ptr(), m_ThemeAttr))
		throwDmsErrF("CopyClassBreaks: cannot write the class breaks to the clipboard");
}

void EditPaletteControl::PasteClassBreaks()
{
	auto dv = GetDataView().lock(); if (!dv) return;

	ClassBreakClip clip;
	SharedStr diagnostic;
	if (!ClassBreaks_FromClipboard(clip, diagnostic))
		throwDmsErrF("PasteClassBreaks: {}", diagnostic);
	if (!diagnostic.empty())
		reportF(SeverityTypeID::ST_Warning, "PasteClassBreaks: {}", diagnostic);

	if (auto layer = m_PaletteControl->GetLayer())
	{
		if (ClassBreaks_ApplyToLayer(dv.get(), layer, clip))
		{
			// The configured classification was left alone and the layer now carries a freshly
			// generated one, which this editor does not show: open one that does.
			reportF(SeverityTypeID::ST_Warning
			,	"PasteClassBreaks: the classification of {} is configured or calculated and was left unchanged; "
				"a new one was generated for this view and opened in a new palette editor"
			,	GetThemeDisplayName(layer)
			);
			if (m_ThemeAttr)
				CreateEditPaletteMdiChild(layer, m_ThemeAttr);
			return;
		}
	}
	else
	{
		auto items = GetItemsOfPaletteControl(m_PaletteControl.get());
		if (!items)
			throwDmsErrF("PasteClassBreaks: there is no class-break attribute to paste into");
		if (!ClassBreaks_IsOverwritable(dv.get(), items))
			items.m_BreakAttr->throwItemError("Cannot paste class breaks into a configured or calculated class-break attribute");

		ClassBreaks_ApplyToItems(dv.get(), items, m_ThemeAttr, clip);
	}

	UpdateNrClasses();
	InvalidateView();
	InvalidateDraw();
}

void EditPaletteControl::BindContext(TreeItem* viewContext)
{
	// The EditPaletteControl gets no item of its own: its PaletteControl takes the view context.
	if (m_PaletteControl)
		m_PaletteControl->BindContext(viewContext);
}

CrdPoint EditPaletteControl::CalcMaxSize() const
{
	CrdPoint buttonSize    = ConcatHorizontal(m_txtDomain   ->CalcMaxSize(), m_PaletteButton->CalcMaxSize());
	CrdPoint nrClassesSize = ConcatHorizontal(m_txtNrClasses->CalcMaxSize(), m_numNrClasses     ->CalcMaxSize());
	buttonSize = ConcatHorizontal(buttonSize, nrClassesSize);
	buttonSize.Y() *= 2;
	buttonSize.Y() += 4*BORDERSIZE;
	return ConcatVertical(
		buttonSize,
		m_TableView->CalcMaxSize()
	);
}

UInt32 EditPaletteControl::GetNrRequestedClasses() const
{
	return m_numNrClasses->GetValue();
}

SizeT EditPaletteControl::GetNrElements() const
{
	assert(m_CountsUpdated);
	return GetTotalCount(m_SortedUniqueValueCache.first);
}

void EditPaletteControl::ClassifyUniqueValues ()
{
	m_PaletteControl->CheckCardinalityChangeRights(true);
	UpdateCounts();

	SizeT m    = m_SortedUniqueValueCache.first.size();
	SizeT maxK = GetDomain()->GetValueType()->GetMaxValueAsFloat64();

	dms_assert(m); // PRECONDITION FOR MenuItem
	if (m && (m-1) > maxK)
		GetDomain()->throwItemErrorF(
			"#Unique values = {}, which is too many for the palette domain of type {} which allows a maximum of {} classes",
			m, 
			GetDomain()->GetValueType()->GetNameID(), 
			maxK
		);

	if (m != GetDomain()->GetCount())
	{
		m_PaletteControl->CheckCardinalityChangeRights(true);
		const_cast<AbstrUnit*>(GetDomain())->SetCount(m);
	}

	::ClassifyUniqueValues(const_cast<AbstrDataItem*>(m_PaletteControl->GetBreakAttr()), m_SortedUniqueValueCache.first, m_SortedUniqueValueCache.second.get());

	ReLabelValues();
	UpdateNrClasses();
	FillStdColors();
}

void EditPaletteControl::ClassifyEqualCount()
{
	UpdateCounts();

	UInt32 k = GetNrRequestedClasses();
	SizeT  n = GetNrElements();
	SizeT  m = m_SortedUniqueValueCache.first.size();
	dms_assert(m>1);
	MakeMin(k, m);
	if (k != GetDomain()->GetCount())
	{
		m_PaletteControl->CheckCardinalityChangeRights(true);
		const_cast<AbstrUnit*>(GetDomain())->SetCount(k);
	}
	dms_assert(k<=m); // follows from previous if+assignment
	dms_assert(m<=n); // #unique value (X) <= #X
	dms_assert(k<=n); // follows from previous asserts

	AbstrDataItem*   breakAttr = const_cast<AbstrDataItem*>(m_PaletteControl->GetBreakAttr());
	dms_assert(breakAttr);
	dms_assert(breakAttr->HasInterest());

	auto ba = ::ClassifyEqualCount(breakAttr, m_SortedUniqueValueCache.first, m_SortedUniqueValueCache.second.get());

	ReLabelRanges();
	UpdateNrClasses();
	FillRampColors(begin_ptr(ba), end_ptr(ba));
}

void EditPaletteControl::ClassifyNZEqualCount()
{
	UpdateCounts();

	UInt32 k = GetNrRequestedClasses();
	SizeT  n = GetNrElements();
	SizeT  m = m_SortedUniqueValueCache.first.size();
	dms_assert(m > 1);
	MakeMin(k, m);
	if (k != GetDomain()->GetCount())
	{
		m_PaletteControl->CheckCardinalityChangeRights(true);
		const_cast<AbstrUnit*>(GetDomain())->SetCount(k);
	}
	dms_assert(k <= m); // follows from previous if+assignment
	dms_assert(m <= n); // #unique value (X) <= #X
	dms_assert(k <= n); // follows from previous asserts

	AbstrDataItem* breakAttr = const_cast<AbstrDataItem*>(m_PaletteControl->GetBreakAttr());
	dms_assert(breakAttr);
	dms_assert(breakAttr->HasInterest());

	auto ba = ::ClassifyNZEqualCount(breakAttr, m_SortedUniqueValueCache.first, m_SortedUniqueValueCache.second.get());

	ReLabelRanges();
	UpdateNrClasses();
	FillRampColors(begin_ptr(ba), end_ptr(ba));
}

void EditPaletteControl::ClassifyEqualInterval()
{
	UpdateCounts();

	UInt32 k = GetNrRequestedClasses();

	if (k != GetDomain()->GetCount())
	{
		m_PaletteControl->CheckCardinalityChangeRights(true);
		const_cast<AbstrUnit*>(GetDomain())->SetCount(k);
	}

	AbstrDataItem* breakAttr = const_cast<AbstrDataItem*>(m_PaletteControl->GetBreakAttr());
	assert(breakAttr);
	assert(breakAttr->HasInterest());

	auto ba = ::ClassifyEqualInterval(breakAttr, m_SortedUniqueValueCache.first, m_SortedUniqueValueCache.second.get());

	ReLabelRanges();
	UpdateNrClasses();
	FillRampColors(begin_ptr(ba), end_ptr(ba));
}

void EditPaletteControl::ClassifyNZEqualInterval()
{
	UpdateCounts();

	UInt32 k = GetNrRequestedClasses();

	if (k != GetDomain()->GetCount())
	{
		m_PaletteControl->CheckCardinalityChangeRights(true);
		const_cast<AbstrUnit*>(GetDomain())->SetCount(k);
	}

	AbstrDataItem* breakAttr = const_cast<AbstrDataItem*>(m_PaletteControl->GetBreakAttr());
	assert(breakAttr);
	assert(breakAttr->HasInterest());

	auto ba = ::ClassifyNZEqualInterval(breakAttr, m_SortedUniqueValueCache.first, m_SortedUniqueValueCache.second.get());

	ReLabelRanges();
	UpdateNrClasses();
	FillRampColors(begin_ptr(ba), end_ptr(ba));
}

void EditPaletteControl::ClassifyLogInterval  ()
{
	UpdateCounts();

	UInt32 k = GetNrRequestedClasses();
	SizeT  m = m_SortedUniqueValueCache.first.size();
	dms_assert(m>1); // PRECONDITION: Data available
	dms_assert(k>1); // PRECONDITION

	break_array ba; 

	::ClassifyLogInterval(ba, k, m_SortedUniqueValueCache.first);
	ApplyLimits(begin_ptr(ba), end_ptr(ba));
	UpdateNrClasses();
}

void EditPaletteControl::ClassifyJenksFisher(bool separateZero)
{
	UpdateCounts();

	UInt32 k = GetNrRequestedClasses();
	SizeT  n = GetNrElements();
	SizeT  m = m_SortedUniqueValueCache.first.size();
	dms_assert(m>1);
	MG_CHECK(m > k); // PRECONDITION

	if (k != GetDomain()->GetCount())
	{
		m_PaletteControl->CheckCardinalityChangeRights(true);
		const_cast<AbstrUnit*>(GetDomain())->SetCount(k);
	}
	dms_assert(k< m); // follows from previous if+assignment
	dms_assert(m<=n); // #unique value (X) <= #X
	dms_assert(k< n); // follows from previous asserts

	AbstrDataItem*   breakAttr = const_cast<AbstrDataItem*>(m_PaletteControl->GetBreakAttr());
	dms_assert(breakAttr);
	dms_assert(breakAttr->HasInterest());

	auto ba = ::ClassifyJenksFisher(breakAttr, m_SortedUniqueValueCache.first, m_SortedUniqueValueCache.second.get(), separateZero);

	ReLabelRanges();
	UpdateNrClasses();
	FillRampColors(begin_ptr(ba), end_ptr(ba));
}

void EditPaletteControl::ApplyLimits(Float64* first, Float64* last)
{
	UInt32 k = last-first;
	if (k != GetDomain()->GetCount())
	{
		m_PaletteControl->CheckCardinalityChangeRights(true);
		const_cast<AbstrUnit*>(GetDomain())->SetCount(k);
	}

	AbstrDataItem* breakAttr = const_cast<AbstrDataItem*>(m_PaletteControl->GetBreakAttr());
	dms_assert(breakAttr);
	dms_assert(breakAttr->HasInterest());

	DataWriteLock breakLock(breakAttr);
	AbstrDataObject* breakObj = breakLock.get();
	breakObj->SetValuesAsFloat64Array(tile_loc(no_tile, 0), k, first);
	breakLock.Commit();

	FillRampColors(first, last);
	ReLabelRanges();
}

void EditPaletteControl::ReLabelValues()
{
	const AbstrDataItem* breakAttr = m_PaletteControl->GetBreakAttr();
	AbstrDataItem* labelAttr = const_cast<AbstrDataItem*>(m_PaletteControl->GetLabelTextAttr());

	SizeT k = GetDomain()->GetCount();

	PreparedDataReadLock  breakLock(breakAttr, "EditPaletteControl::ReLabelValues()");
	DataWriteLock labelLock(labelAttr);
	auto breakObj = breakAttr->GetRefObj();
	GuiReadLock lockHolder;
	for (SizeT j =0; j != k; ++j)
		labelLock->SetValue<SharedStr>(j, breakObj->AsString(j, lockHolder, FormattingFlags::ThousandSeparator));
	labelLock.Commit();
}

void EditPaletteControl::ReLabelRanges()
{
	AbstrDataItem* labelAttr = const_cast<AbstrDataItem*>(m_PaletteControl->GetLabelTextAttr());
	if (!labelAttr)
		return;

	const AbstrDataItem* breakAttr = m_PaletteControl->GetBreakAttr();

	UInt32 k = GetDomain()->GetCount();
	if (!k)
		return;

	m_PaletteControl->CreateIndex(breakAttr);
	auto breakIndex = m_PaletteControl->GetIndexAttr();

	PreparedDataReadLock  breakLock(breakAttr, "EditPaletteControl::ReLabelRanges()");
	PreparedDataReadLock  breakIndexLock(breakIndex, "EditPaletteControl::ReLabelRanges()");
	DataWriteLock labelLock(labelAttr);

	SharedStr prevBreakStr;
	UInt32 prevJJ;
	GuiReadLock lock;
	for (UInt32 j =0; j != k; ++j)
	{
		UInt32 jj = (breakIndex)
			? breakIndexLock->GetValue<UInt32>(j)
			:	j;

		SharedStr breakStr = breakLock->AsString(jj, lock, FormattingFlags::ThousandSeparator);
		if (j>0)
			labelLock->SetValue<SharedStr>(prevJJ, prevBreakStr + " ... " + breakStr);
		prevBreakStr = breakStr;
		prevJJ       = jj;
	}
	labelLock->SetValue<SharedStr>(prevJJ, ">= " + prevBreakStr);

	labelLock.Commit();
}


void EditPaletteControl::FillStdColors()
{
	const AbstrUnit* domain = GetDomain();
	UInt32 n = domain->GetCount();
	UInt32 k = domain->GetNrDataItemsOut();
	while (k)
	{
		AbstrDataItem* colorAttr = const_cast<AbstrDataItem*>(domain->GetDataItemOut(--k));
		if (IsColorAspectNameID(TreeItem_GetDialogType(colorAttr)))
		{
			DataWriteLock dwl(colorAttr);
			DataArray<UInt32>* colorData = mutable_array_cast<UInt32>(dwl);
			{
				// named, and gone before the Commit: over a tiled domain this is a shadow of all tiles, which writes itself back into them when it goes
				auto colorValues = colorData->GetDataWrite(no_tile, dms_rw_mode::write_only_all);
				UInt32* colorArray = colorValues.begin();
				for (UInt32 i = 0; i !=n; ++i)
					colorArray[i] = STG_Bmp_GetDefaultColor(i & 0xFF);
			}
			dwl.Commit();
		}
	}
}

void EditPaletteControl::FillRampColors(const Float64* first, const Float64* last)
{
	auto dv = GetDataView().lock();
	if (dv)
		CreatePaletteData(dv.get(), GetDomain(), AN_BrushColor, true, true, first, last);
}

void EditPaletteControl::UpdateNrClasses()
{
	if(!m_numNrClasses)
		return;

	const AbstrUnit* domain = GetDomain();
	if (!domain)
		return;
	if (!PrepareDataOrUpdateViewLater(domain))
		return;
	assert(IsDataReady(domain->GetUltimateItem().get()) || domain->WasFailed() || domain->GetUltimateItem()->WasFailed());
	if (!IsDataReady(domain->GetUltimateItem().get()))
		return;

	m_numNrClasses->SetValue( domain->GetCount() );
}

const AbstrUnit* EditPaletteControl::GetDomain() const
{
	if (!m_PaletteControl)
		return nullptr;
	return m_PaletteControl->GetEntity(); 
}

//----------------------------------------------------------------------
// class  : EditPaletteView
//----------------------------------------------------------------------

EditPaletteView::EditPaletteView(TreeItem* viewContents, GraphicLayer* layer, const AbstrDataItem* themeAttr)
	:	DataView(viewContents)
{}

EditPaletteView::EditPaletteView(TreeItem* viewContents, AbstrDataItem* classAttr, const AbstrDataItem* themeAttr, const AbstrUnit* themeUnit)
	:	DataView(viewContents)
{}

EditPaletteView::EditPaletteView(TreeItem* viewContents)
	:	DataView(viewContents)
{}

void EditPaletteView::AddLayer(const TreeItem* ti, bool isDropped)
{ 
//	dms_assert(CanContain(ti)); MUTABLE
	dms_assert(IsDataItem(ti)); // implied by CanContain
	if (AsDataItem(ti)->HasConfigData())
		GetEditPaletteControl()->AddBreakColumn(const_cast<AbstrDataItem*>(AsDataItem(ti)), 0, 0);
} 

bool EditPaletteView::CanContain(const TreeItem* viewCandidate) const
{
	dms_assert(GetEditPaletteControl());
	return GetEditPaletteControl()->CanContain(AsDynamicDataItem(viewCandidate));
}

IMPL_RTTI_CLASS(EditPaletteView);

//----------------------------------------------------------------------

void CreateEditPaletteMdiChild(GraphicLayer* layer, const AbstrDataItem* themeAttr)
{
	dms_assert(themeAttr);
	dms_assert(layer);

	auto dv = layer->GetDataView().lock(); if (!dv) return;
	std::weak_ptr<GraphicLayer> layer_wp = layer->shared_from_base<GraphicLayer>();
	std::shared_ptr<const AbstrDataItem> themeAttrSPtr = make_shared_tree(themeAttr, existing_obj{});
	dv->PostGuiOper([layer_wp, themeAttrSPtr]() {
		std::shared_ptr<GraphicLayer> layer = layer_wp.lock(); if (!layer) return;
		auto dv = layer->GetDataView().lock(); if (!dv) return;
		TreeItem* desktopItem = dv->GetDesktopContext();
		TreeItem* viewContext = desktopItem->CreateItem(UniqueName(desktopItem, EditPaletteView::GetStaticClass())).get();
		dms_assert(viewContext);

		auto editPaletteView = std::make_shared<EditPaletteView>(viewContext, layer.get(), themeAttrSPtr.get());
		editPaletteView->SetContents(make_shared_gr<EditPaletteControl>(editPaletteView.get(), themeAttrSPtr.get())(editPaletteView.get(), layer.get()));

		SharedStr caption = "PaletteEditor for " + themeAttrSPtr->GetDisplayName();

		if (editPaletteView->CreateMdiChild(tvsPaletteEdit, caption.c_str()))
			Keep(editPaletteView);
		}
	);
}

#include "ShvDllInterface.h"
#include "dbg/DmsCatch.h"
#include "dbg/DebugContext.h"

const AbstrDataItem* DMS_CONV SHV_EditPaletteView_Create(TreeItem* desktopItem, TreeItem* classItem, const TreeItem* themeItem)
{
	DMS_CALL_BEGIN

		CDebugContextHandle hnd("EditPaletteView", "Create", false);

		AbstrDataItem*       classAttr = AsDynamicDataItem(classItem);
		const AbstrDataItem* themeAttr = AsDynamicDataItem(themeItem);
		const AbstrUnit*     themeUnit = AsDynamicUnit    (themeItem);

		if (themeAttr && !themeUnit) 
			themeUnit = themeAttr->GetAbstrValuesUnit();
		if (classAttr && !themeUnit) 
			themeUnit = classAttr->GetAbstrValuesUnit();
		if (!themeItem && themeUnit)
			themeItem = themeUnit;
		if (!classAttr && themeUnit && HasCdfProp(themeUnit) )
			classAttr = const_cast<AbstrDataItem*>(GetCdfAttr(themeUnit));

		dms_assert(themeItem);

		if (classItem && !classAttr) classItem->throwItemError("ClassItem is not a DataItem");
		if (themeItem && !themeAttr && !themeUnit) themeItem->throwItemError("ThemeItem is not a DataItem");

		dms_assert(desktopItem);
		dms_assert(themeAttr || classAttr || themeUnit);

		TreeItem* viewContext = desktopItem->CreateItem(UniqueName(desktopItem, EditPaletteView::GetStaticClass())).get();
		dms_assert(viewContext);

		std::shared_ptr<EditPaletteView> editPaletteView = std::make_shared<EditPaletteView>(viewContext, classAttr, themeAttr, themeUnit);

		// The contents come first, as in CreateEditPaletteMdiChild: making the window sends the view a
		// WM_SIZE, and DataView::OnSize sizes its contents without asking whether there are any.
		editPaletteView->SetContents(make_shared_gr<EditPaletteControl>(editPaletteView.get())(classAttr, themeAttr, themeUnit));

		// Without a theme attribute, themeItem is the values unit of the class breaks, whose name, such as
		// float32, does not say which classification is being edited; the class-break attribute does.
		const TreeItem* captionItem = themeItem;
		if (!themeAttr && classAttr)
			captionItem = classAttr;
		SharedStr caption ="PaletteEditor for " + captionItem->GetDisplayName();

		if (editPaletteView->CreateMdiChild(tvsPaletteEdit, caption.c_str()))
		{
			const AbstrDataItem* adi = editPaletteView->GetEditPaletteControl()->GetPaletteControl()->GetBreakAttr();
			Keep(editPaletteView);
			return adi;
		}

	DMS_CALL_END

	return nullptr;
}
