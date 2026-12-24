// Copyright (C) 1998-2023 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#include "ShvDllPCH.h"

#if defined(CC_PRAGMAHDRSTOP)
#pragma hdrstop
#endif //defined(CC_PRAGMAHDRSTOP)

#include "LayerControl.h"

#include "act/ActorVisitor.h"
#include "mci/Class.h"
#include "utl/IncrementalLock.h"
#include "utl/StrFormat.h"

#include "AbstrUnit.h"
#include "Unit.h"
#include "DisplayValue.h"

#include "StgBase.h"

#include "AbstrCmd.h"
#include "AbstrController.h"
#include "ClassBreakClipboard.h"
#include "DataView.h"
#include "FocusElemProvider.h"
#include "GraphicLayer.h"
#include "GraphVisitor.h"
#include "LayerSet.h"
#include "MenuData.h"
#include "MouseEventDispatcher.h"
#include "PaletteControl.h"
#include "ShvDllInterface.h"
#include "TableHeaderControl.h"
#include "Theme.h"
#include "WmsLayer.h"
#include "WmsLegendControl.h"

//----------------------------------------------------------------------
// class  : LayerHeaderControl
//----------------------------------------------------------------------

LayerHeaderControl::LayerHeaderControl(MovableObject* owner)
	:	TextControl(owner, 2* DEF_TEXT_PIX_WIDTH)
{}

bool LayerHeaderControl::MouseEvent(MouseEventDispatcher& med)
{
	if (flags(med.GetEventInfo().m_EventID & EventID::LBUTTONDOWN))
		if (auto owner = GetOwner().lock())
			if (auto lc = dynamic_cast<LayerControl*>(owner.get()))
				if (auto layer = lc->GetLayer())
					if (auto attr = layer->GetActiveAttr())
						CreateGotoAction(attr);

	return TextControl::MouseEvent(med);
}

//----------------------------------------------------------------------
// class  : LayerInfoControl
//----------------------------------------------------------------------

LayerInfoControl::LayerInfoControl(MovableObject* owner)
	:	TextControl(owner, 2* DEF_TEXT_PIX_WIDTH)
{}


bool LayerInfoControl::MouseEvent(MouseEventDispatcher& med)
{
	if (flags(med.GetEventInfo().m_EventID & EventID::LBUTTONDBLCLK))
	{
		if (auto owner = GetOwner().lock())
			if (auto lc = dynamic_cast<LayerControl*>(owner.get()))
				if (auto layer = lc->GetLayer())
					if (!layer->IsVisible())
						return false; // let layer be made visible first

		ExplainValue();
		return GVS_Handled;
	}
	return TextControl::MouseEvent(med);
}

void LayerInfoControl::SetExplainableValue(WeakStr text, std::shared_ptr<const AbstrDataItem> themeAttr, SizeT focusID)
{
	TextControl::SetText(text);
	m_ThemeAttr = themeAttr;
	m_FocusID = focusID;
}

void LayerInfoControl::ExplainValue()
{
	if (m_ThemeAttr && IsDefined(m_FocusID))
		CreateViewValueAction(m_ThemeAttr.get(), m_FocusID, true);
}

//----------------------------------------------------------------------
// class  : LayerControlBase
//----------------------------------------------------------------------

LayerControlBase::LayerControlBase(MovableObject* owner, ScalableObject* layerSetElem)
	:	base_type(owner)
	,	m_LayerElem   (layerSetElem)
	,	m_connDetailsVisibilityChanged(layerSetElem->m_cmdDetailsVisibilityChanged.connect([this]() { this->OnDetailsVisibilityChanged();}))
	,	m_connVisibilityChanged(layerSetElem->m_cmdVisibilityChanged.connect([this]() { this->OnLayerVisibilityChanged();}))
{
	SetRowSepHeight(0);
	SetBorder(true);
	assert(m_LayerElem);
}

// issue #828: the selected layer stands out by a darker background, 20 off each channel of the
// default. The header keeps its COLOR_HIGHLIGHT fill (see SetActive), so this is the body below it.
COLORREF LayerControlBase::GetBkColor() const
{
	auto bkColor = base_type::GetBkColor();
	if (!IsActive())
		return bkColor;

	const UInt32 darkenPerChannel = 20;
	auto darken = [darkenPerChannel](UInt32 channel) -> UInt8 { return UInt8(channel > darkenPerChannel ? channel - darkenPerChannel : 0); };
	return CombineRGB(
		darken(GetRed  (bkColor))
	,	darken(GetGreen(bkColor))
	,	darken(GetBlue (bkColor))
	,	GetTrans(bkColor)
	);
}

void LayerControlBase::OnLayerVisibilityChanged()
{
	InvalidateDraw();
	bool layerInvisible = not(m_LayerElem->IsVisible());
	SetRevBorder(layerInvisible);

	if (layerInvisible)
	{
		if (auto dv = GetDataView().lock())
		{
			if (IsActive())
				dv->ActivatePrev();
			if (IsActive())
				if (auto parent = GetOwner().lock())
					dv->Activate(parent.get());
		}
	}
	else
	{
		if (auto dv = GetDataView().lock())
			if (auto parent = GetOwner().lock())
				if (dv->m_ActivationInfo.get() == parent.get())
					dv->Activate(this);
	}
}

void LayerControlBase::Init()
{
	base_type::Init();
	m_HeaderControl = make_shared_gr<LayerHeaderControl>(this)();
	InsertEntry(m_HeaderControl.get());
}

void LayerControlBase::SetFontSizeCategory(FontSizeCategory fid)
{
	if (m_FID == fid)
		return;
	m_FID = fid;
	m_HeaderControl->SetHeight(GetDefaultFontHeightDIP(fid) * (96.0 / 72.0));
	m_HeaderControl->InvalidateDraw();
}

ScalableObject* LayerControlBase::GetLayerSetElem() const
{
	return m_LayerElem;
}

struct SetFontCmd : public AbstrCmd
{
	SetFontCmd(FontSizeCategory fid) : m_FID(fid) {}

	GraphVisitState DoLayerControlBase(LayerControlBase* lc) override
	{
		dms_assert(lc);
		lc->SetFontSizeCategory(m_FID);
		return GVS_Handled;
	}
private:
	FontSizeCategory m_FID;
};


void FillFontMenu(MenuData& md, LayerControlBase* self)
{
	SubMenu subMenu(md, mySSPrintF("Set {} &Font", self->GetDynamicClass()->GetNameID()));
	for (UInt32 i = 0; i != static_cast<int>(FontSizeCategory::COUNT); ++i)
	{
		md.push_back(
			MenuItem(
				SharedStr(GetDefaultFontName(FontSizeCategory(i))),
				std::make_unique<SetFontCmd>(FontSizeCategory(i)),
				self,
				(FontSizeCategory(i) == self->GetFontSizeCategory()) ? MFS_CHECKED : 0
			)
		);
	}

}

void LayerControlBase::FillMenu(MouseEventDispatcher& med)
{
	base_type::FillMenu(med);

	med.m_MenuData.AddSeparator();

	med.m_MenuData.push_back(
		MenuItem(SharedStr("Show / hide layer"), make_MembFuncCmd(&LayerControlBase::ToggleVisibilityAndMakeActiveIfNeeded), this)// make_MembFuncCmd(&ScalableObject::ToggleVisibility), m_LayerElem)
	);

	med.m_MenuData.push_back(
		MenuItem(
			mySSPrintF("Hide {} for {}"
			,	GetDynamicClass()->GetNameID()
			,	GetCaption()
			)
		,   make_MembFuncCmd(&GraphicObject::ToggleVisibility)
		,	this
		)
	);

	FillFontMenu(med.m_MenuData, this);

	m_LayerElem->FillLcMenu(med.m_MenuData);
}

void LayerControlBase::ToggleVisibilityAndMakeActiveIfNeeded()
{
	m_LayerElem->ToggleVisibility();
	bool is_visible = m_LayerElem->IsVisible();
	m_State.Set(GOF_IgnoreActivation, !is_visible); // only allow for activation if layer is visible
	for (auto i = NrEntries(); i--; )
		GetEntry(i)->m_State.Set(GOF_IgnoreActivation, !is_visible);
}

#include "Carets.h"
#include "Controllers.h"
#include "CaretOperators.h"
#include "geom/PointOrder.h"

class LayerControlBaseDragger : public DualPointCaretController
{
	typedef DualPointCaretController base_type;
public:
	LayerControlBaseDragger(DataView* owner, LayerControlBase* target, GPoint origin)
		:	DualPointCaretController(owner, new RectCaret, target, origin
			,	EventID::MOUSEDRAG|EventID::LBUTTONUP, EventID::LBUTTONUP, EventID::CLOSE_EVENTS, ToolButtonID::TB_Undefined)
		,	m_HooverRect( GRect2CrdRect(owner->ViewDeviceRect()) )
	{}
protected:
	bool Move(EventInfo& eventInfo) override
	{
		dms_assert(m_Caret);
		auto dv = GetOwner().lock(); if (!dv) return true;
		auto to = GetTargetObject().lock(); if (!to) return true;
		std::shared_ptr<MovableObject> hooverObj = GraphObjLocator::Locate(dv.get(), eventInfo.m_Point);
		while	(	hooverObj 
				&&	(	!dynamic_cast<LayerControlBase*>(hooverObj.get())
					||	to->IsOwnerOf(hooverObj->GetOwner().lock().get())
					)
				)
			hooverObj = hooverObj->GetOwner().lock();

		if	(hooverObj != m_HooverObj)
		{
			m_Activated = true;

			m_HooverObj = std::static_pointer_cast<LayerControlBase>(hooverObj);

			if (m_HooverObj && m_HooverObj != GetTargetObject().lock())
			{
				m_HooverRect = m_HooverObj->GetCurrFullAbsDeviceRect();
				m_Above = (m_HooverRect.first.Y() < m_Origin.y);
				if (m_Above)
					MakeMin(m_HooverRect.second.Y(), TType(m_HooverRect.first.Y() + 6));
				else
					MakeMax(m_HooverRect.first.Y(),    TType(m_HooverRect.second.Y() - 6));
			}
			else 
				m_HooverRect = CrdRect(CrdPoint(0,0), CrdPoint(0, 0));

			dv->MoveCaret(m_Caret, DualPointCaretOperator(CrdPoint2GPoint(m_HooverRect.first), CrdPoint2GPoint(m_HooverRect.second), m_HooverObj.get()));
		}
		return true;
	}

	bool Exec(EventInfo& eventInfo) override
	{
		auto dv = GetOwner().lock(); if (!dv) return true;
		auto to = GetTargetObject().lock(); if (!to) return true;
		if (!m_Activated || m_HooverObj == to)
			return false;

		//	insert m_TargetObj as last of the main LayerControlSet
		std::shared_ptr<ScalableObject> srcLayer = debug_cast<LayerControlBase*>(to.get())->GetLayerSetElem()->shared_from_base<ScalableObject>();
		std::shared_ptr<LayerSet>       srcOwner = std::static_pointer_cast<LayerSet>      (srcLayer->GetOwner().lock());
		if (!srcOwner)
			return true; // layer was detached from its set during the drag

		if (m_HooverObj)
		{
			ScalableObject* dstLayer = m_HooverObj->GetLayerSetElem();
			if (dstLayer == srcLayer.get())
				return false;
			auto dstOwner = std::static_pointer_cast<LayerSet>( dstLayer->GetOwner().lock());
			if (!dstOwner)
				return false;
			dms_assert(!srcLayer->IsOwnerOf(dstOwner.get()));
			srcOwner->MoveEntry(srcLayer.get(), dstOwner.get(), dstOwner->GetEntryPos(dstLayer) + (m_Above ? 1 : 0));
		}
		else
		{
			//	insert m_TargetObj as last of the main LayerControlSet
			std::shared_ptr<LayerSet> dstOwner = srcOwner;

			while (true)
			{
				auto owner = std::dynamic_pointer_cast<LayerSet>(dstOwner->GetOwner().lock());
				if (!owner)
					break;
				dstOwner = owner;
			}
			srcOwner->MoveEntry(srcLayer.get(), dstOwner.get(), dstOwner->NrEntries());
		}	
		return true;
	}

private:
	std::shared_ptr<LayerControlBase> m_HooverObj;
	CrdRect                           m_HooverRect;
	bool                              m_Activated = false;
	bool                              m_Above = false;
};

bool LayerControlBase::MouseEvent(MouseEventDispatcher& med)
{
	if (flags(med.GetEventInfo().m_EventID & EventID::LBUTTONDBLCLK))
	{
		ToggleVisibilityAndMakeActiveIfNeeded();

		return true; // cancel further processing of this mouse event.
	}
	else if (flags(med.GetEventInfo().m_EventID & EventID::LBUTTONDOWN))
	{
		auto medOwner = med.GetOwner().lock();
		if (!medOwner)
			return true;
		medOwner->InsertController(
			new DualPointCaretController(medOwner.get(), new BoundaryCaret(this)
			,	this, med.GetEventInfo().m_Point
			,	EventID::MOUSEDRAG, EventID::NONE, EventID::CLOSE_EVENTS, ToolButtonID::TB_Undefined)
		);
		medOwner->InsertController(
			new LayerControlBaseDragger(medOwner.get(), this, med.GetEventInfo().m_Point)
		);
		return true;
	}

	return base_type::MouseEvent(med);
}

//	override virtuals of Actor
ActorVisitState LayerControlBase::VisitSuppliers(SupplierVisitFlag svf, const ActorVisitor& visitor) const
{
	if (m_LayerElem->VisitSuppliers(svf, visitor) == AVS_SuspendedOrFailed)
		return AVS_SuspendedOrFailed;
	return base_type::VisitSuppliers(svf, visitor);
}

void LayerControlBase::SetHeaderCaption(CharPtr caption)
{
	m_HeaderControl->SetText(SharedStr(caption));
}

void LayerControlBase::SetActive(bool newState)
{
	if (IsActive() == newState)
		return;

	base_type::SetActive(newState);

	assert(m_LayerElem);
	m_LayerElem->SetActive(newState);

	InvalidateDraw(); // issue #828: GetBkColor() now depends on IsActive(), so the body must repaint

	m_HeaderControl->SetBkColor(
		(newState)
		?	GetSysColor( COLOR_HIGHLIGHT )
		:	DmsColor2COLORREF( UNDEFINED_VALUE(DmsColor) ) // COLOR_BTNFACE
	);

	m_HeaderControl->SetTextColor(
		(newState)
			?	GetSysColor(COLOR_HIGHLIGHTTEXT)
			:	DmsColor2COLORREF( UNDEFINED_VALUE(DmsColor) )
	);
}

//----------------------------------------------------------------------
// class  : LayerControl
//----------------------------------------------------------------------

LayerControl::LayerControl(MovableObject* owner, GraphicLayer* layer)
	:	LayerControlBase(owner, layer)
	,	m_Layer(layer->shared_from_base<GraphicLayer>())
	,	m_connFocusElemChanged(layer->m_cmdFocusElemChanged.connect([this](auto _1, auto _2) { this->OnFocusElemChanged(_1, _2);}))
{

	dms_assert(layer);
}

void LayerControl::Init()
{
	base_type::Init();
	m_InfoControl = std::make_shared<LayerInfoControl>(this);
	InsertEntry(m_InfoControl.get());

	PostMainThreadTask(0,
		[wptr = this->weak_from_this()] (bool mustCancel) -> bool
		{
			if (mustCancel) return true;
			auto sptr = wptr.lock(); if (!sptr) return true;

			sptr->SuspendibleUpdate();
			return !SuspendTrigger::DidSuspend();
		}
	);
}

LayerControl::~LayerControl()
{}

COLORREF LayerControl::GetBkColor() const
{
	if (m_Layer->WasFailed())
		return DmsColor2COLORREF( DmsRed );

	if (m_Layer->ShowSelectedOnly())
		return DmsColor2COLORREF( STG_Bmp_GetDefaultColor( true ) );
	auto bkColor = base_type::GetBkColor();
	if (m_Layer->IsVisible())
	{
		bkColor = (bkColor & 0xFF000000)
			| (((bkColor & 0x00FF0000) >> 16) * 7 / 8 << 16)
			| (((bkColor & 0x0000FF00) >>  8) * 7 / 8 <<  8)
			| (((bkColor & 0x000000FF) >>  0) * 7 / 8 <<  0);
	}
	return bkColor;
}

void LayerControl::OnDetailsVisibilityChanged()
{
	if (NrEntries() < 3)
		return;

	GraphicObject* palCtrl = GetEntry(2);
	if(	m_Layer->DetailsVisible() != palCtrl->IsVisible()	)
		TogglePaletteIsVisible();
}

void LayerControl::FillMenu(MouseEventDispatcher& med)
{
	base_type::FillMenu(med);

	if (NrEntries() < 3)
		return;

	// #405: a tiled WMS/WMTS background has no palette. Label the toggle "Show Legend"
	// when a legend image is available, and omit it entirely when there is nothing to
	// show (the original complaint: "Show Palette" was uninformative for a background).
	auto wmsLayer = dynamic_cast<WmsLayer*>(m_Layer.get());
	if (!wmsLayer || wmsLayer->HasLegend())
		med.m_MenuData.push_back(
			MenuItem(SharedStr(wmsLayer ? "Show &Legend" : "Show &Palette"),
				make_MembFuncCmd(&GraphicLayer::ToggleDetailsVisibility),
				m_Layer.get(),
				GetEntry(2)->IsVisible() ? MFS_CHECKED : 0
			)
		);

	auto layer = GetLayer();  if (!layer) return;
	auto theme = layer->GetActiveTheme(); if (!theme) return;
	auto attr = theme->GetActiveAttr(); if (!attr) return;

	med.m_MenuData.push_back(
		MenuItem(SharedStr("&Edit Palette")
		,	make_MembFuncCmd(&LayerControl::EditPalette)
		,	this
		,	0 // GetEntry(2)->IsVisible() ? 0 : MFS_DISABLED
		)
	);

	// issue #734: build a classification once and reuse it in another view. Appended after
	// Edit Palette on purpose: the GUI test scripts address this menu by item index.
	med.m_MenuData.push_back(
		MenuItem(SharedStr("&Copy Classbreaks")
		,	make_MembFuncCmd(&LayerControl::CopyClassBreaks)
		,	this
		,	theme->GetClassification() ? 0 : MFS_GRAYED
		)
	);
	med.m_MenuData.push_back(
		MenuItem(SharedStr("Paste Classbreaks")
		,	make_MembFuncCmd(&LayerControl::PasteClassBreaks)
		,	this
		,	ClipBoard_HasClassBreaks() ? 0 : MFS_GRAYED
		)
	);
}

void LayerControl::CopyClassBreaks()
{
	auto layer = GetLayer(); if (!layer) return;
	auto theme = layer->GetActiveTheme(); if (!theme) return;

	auto items = ClassBreaks_GetItems(theme.get());
	if (!items)
		throwDmsErrF("CopyClassBreaks: {} has no class breaks to copy", GetThemeDisplayName(layer));

	// The palette domain still resolves its label to the configured item, while this legend may
	// already show a view-local copy of it, made for an edit (issue #634). Copy what the user sees.
	if (m_PaletteControl)
		if (auto shownLabelAttr = m_PaletteControl->GetLabelTextAttr())
			items.m_LabelAttr = const_cast<AbstrDataItem*>(shownLabelAttr);

	if (!ClassBreaks_ToClipboard(items.m_BreakAttr.get_ptr(), items.m_ColorAttr.get_ptr(), items.m_LabelAttr.get_ptr(), theme->GetThemeAttr()))
		throwDmsErrF("CopyClassBreaks: cannot write the class breaks of {} to the clipboard", GetThemeDisplayName(layer));
}

void LayerControl::PasteClassBreaks()
{
	auto dv = GetDataView().lock(); if (!dv) return;
	auto layer = GetLayer(); if (!layer) return;

	ClassBreakClip clip;
	SharedStr diagnostic;
	if (!ClassBreaks_FromClipboard(clip, diagnostic))
		throwDmsErrF("PasteClassBreaks: {}", diagnostic);
	if (!diagnostic.empty())
		reportF(SeverityTypeID::ST_Warning, "PasteClassBreaks: {}", diagnostic);

	if (ClassBreaks_ApplyToLayer(dv.get(), layer, clip))
		reportF(SeverityTypeID::ST_Warning
		,	"PasteClassBreaks: the classification of {} is configured or calculated and was left unchanged; a new one was generated for this view"
		,	GetThemeDisplayName(layer)
		);

	InvalidateView();
}

void LayerControl::TogglePaletteIsVisible()
{
	assert(NrEntries() == 3);
	GetEntry(2)->SetIsVisible(!GetEntry(2)->IsVisible());
}

GraphVisitState LayerControl::InviteGraphVistor(AbstrVisitor& av)
{
	return av.DoLayerControl(this);
}

void LayerControl::OnFocusElemChanged(SizeT selectedID, SizeT oldSelectedID)
{
//	dms_assert(selectedID == m_Layer->GetFocusElemIndex());, MUTATING
	Invalidate();
}

ActorVisitState LayerControl::VisitSuppliers(SupplierVisitFlag svf, const ActorVisitor& visitor) const
{
	assert(!SuspendTrigger::DidSuspend()); // precondition
	if (m_Layer && m_Layer->m_FocusElemProvider)
		if (visitor.Visit(m_Layer->m_FocusElemProvider->GetIndexParam()) == AVS_SuspendedOrFailed)
			return AVS_SuspendedOrFailed;
	auto activeTheme = m_Layer->GetActiveTheme();
	if (activeTheme)
	{
		const AbstrDataItem* themeAttr = activeTheme->GetThemeAttr();
		if (themeAttr)
		{
			if (themeAttr->VisitLabelAttr(visitor, m_LabelLocks.m_DomainLabel)  == AVS_SuspendedOrFailed)
				return AVS_SuspendedOrFailed;
			if (themeAttr->GetAbstrValuesUnit()->VisitLabelAttr(visitor, m_LabelLocks.m_valuesLabel) == AVS_SuspendedOrFailed)
				return AVS_SuspendedOrFailed;
		}
		else
		{
			SuspendTrigger::SilentBlockerGate allowLabelInterests("LayerControl::VisitSuppliers");

			if (activeTheme->GetThemeEntityUnit()->VisitLabelAttr(visitor, m_LabelLocks.m_DomainLabel) == AVS_SuspendedOrFailed)
				return AVS_SuspendedOrFailed;
		}
	}
	return base_type::VisitSuppliers(svf, visitor);
}


ActorVisitState LayerControl::DoUpdate()
{
	SizeT selectedID = m_Layer->IsTopographic()
		?	UNDEFINED_VALUE(SizeT)
		:	m_Layer->GetFocusElemIndex();

	SharedStr text;
	std::shared_ptr<const AbstrDataItem> themeAttr;
	if (IsDefined(selectedID))
	{
		text = AsString(selectedID) + ": ";
		auto activeTheme = m_Layer->GetActiveTheme();
		if (activeTheme && !activeTheme->IsAspectParameter())
		{
			themeAttr = make_shared_tree(activeTheme->GetThemeOrPaletteAttr(), existing_obj{});
			if (themeAttr)
			{
				themeAttr->PrepareDataUsage(DrlType::Suspendible);
				if (SuspendTrigger::DidSuspend())
					return AVS_SuspendedOrFailed;
				GuiReadLockPair locks;
				text += 
					DisplayValue(themeAttr.get(), selectedID, true,
						m_LabelLocks, MAX_TEXTOUT_SIZE, locks
					);
			}
			else
			{
				GuiReadLock lock;
				text +=
					DisplayValue(activeTheme->GetThemeEntityUnit(), selectedID, true,
						m_LabelLocks.m_DomainLabel, MAX_TEXTOUT_SIZE, lock
					);
			}
		}
		else
		{
			GuiReadLock lock;
			assert(m_Layer->GetActiveAttr() == m_Layer->GetTheme(AN_Feature)->GetPaletteAttr());
			text +=
				DisplayValue(m_Layer->GetTheme(AN_Feature)->GetThemeEntityUnit(), selectedID, true,
					m_LabelLocks.m_DomainLabel, MAX_TEXTOUT_SIZE, lock
				);
		}
	}
	else
		text = m_Layer->GetUnitDisplayName ();

	m_InfoControl->SetExplainableValue(text, themeAttr, selectedID);

/*	NYI, REMOVE COMMENT
	GetHeaderControl()->SetHint(
		m_Layer->IsFailed()
		?	m_Layer->GetFailReason()
		:	Verticalize(ta->GetFullName().c_str())
	);
	m_InfoControl   ->SetHint(
		Verticalize(ta->GetValuesUnit()->GetFullName().c_str())
	);
*/
	return AVS_Ready;
}

void LayerControl::SetPaletteControl()
{
	if (NrEntries() == 3)
	{
		// The legend is made for the domain that the layer's classification had then. Paste Classbreaks gives the layer
		// a classification with a domain of its own, so that legend is replaced (SHV-A06). A WMS legend has no
		// m_PaletteControl and stays.
		auto legendDomain = m_Layer->GetLegendDomain();
		if (!m_PaletteControl || !legendDomain || m_PaletteControl->GetPaletteDomain() == legendDomain)
			return;
		m_PaletteControl.reset();
		RemoveEntry(2);
	}

	assert(NrEntries() == 2);

//	m_TableView = make_shared_gr<TableViewControl>(dv)(dv, "PaletteData");
//	m_PaletteControl = make_shared_gr<PaletteControl>(m_TableView->GetTableScrollPort(), layer, false)();

	// #405: a WMS/WMTS background has no palette; if the config advertised a legend
	// image, show that in this slot instead (revealed by the "Show Legend" toggle).
	if (auto wmsLayer = dynamic_cast<WmsLayer*>(m_Layer.get()); wmsLayer && wmsLayer->HasLegend())
	{
		auto legendContainer = std::make_shared<GraphicVarRows>(this);
		InsertEntry(legendContainer.get());
		legendContainer->SetRowSepHeight(0);
		auto lc = make_shared_gr<WmsLegendControl>(legendContainer.get(), wmsLayer->shared_from_base<WmsLayer>())();
		legendContainer->InsertEntry(lc.get());
		return;
	}

	auto paletteContainer = std::make_shared<GraphicVarRows>(this);
	InsertEntry(paletteContainer.get());
	paletteContainer->SetRowSepHeight(0);

	auto pc = make_shared_gr<PaletteControl>(paletteContainer.get(), m_Layer.get(), true)();

	// The header names the columns of a classification; the one-row legend of a feature layer
	// without a palette (FeatureLayer::GetLegendDomain, BAG-Tools #5) has nothing to name.
	auto legendDomain = m_Layer->GetLegendDomain();
	if (!legendDomain || !legendDomain->IsKindOf(Unit<Void>::GetStaticClass()))
	{
		auto paletteHeader = std::make_shared<TableHeaderControl>(paletteContainer.get(), pc.get());
		paletteContainer->InsertEntry(paletteHeader.get());
	}
	paletteContainer->InsertEntry(pc.get());

	m_PaletteControl = pc;
}

void LayerControl::SetFontSizeCategory(FontSizeCategory fid)
{
	if (GetFontSizeCategory() == fid)
		return;

	base_type::SetFontSizeCategory(fid);

	m_InfoControl->SetHeight(GetDefaultFontHeightDIP(GetFontSizeCategory()) * (96.0 / 72.0));
	m_InfoControl->InvalidateDraw();
	if (m_PaletteControl)
		m_PaletteControl->InvalidateView();
}

void LayerControl::EditPalette()
{
	const AbstrDataItem* themeAttr = GetLayer()->GetActiveTheme()->GetActiveAttr();
	if (themeAttr)
		CreateEditPaletteMdiChild(GetLayer(), themeAttr);
}

const AbstrUnit* LayerControl::GetPaletteDomain() const
{
	dms_assert(m_Layer->GetActiveTheme());

	const AbstrUnit* paletteDomain = m_Layer->GetLegendDomain();
	dms_assert(paletteDomain);
	return paletteDomain;
}

void LayerControl::DoUpdateView()
{
	assert(m_Layer);

	SetHeaderCaption(GetThemeDisplayNameInclMetric(m_Layer.get()).c_str());


	auto legendDomain = m_Layer->GetLegendDomain(); // null without an active theme
	if (!m_PaletteControl || (legendDomain && (m_PaletteControl->GetEntity() != legendDomain)))
	{
		if (!legendDomain || PrepareDataOrUpdateViewLater(legendDomain))
		{
			SetPaletteControl();
			//	REMOVE	if (m_Layer->DetailsVisible())
			OnDetailsVisibilityChanged(); // process when m_Layer->DetailsVisible() == false
			if (m_PaletteControl)
			{
				m_PaletteControl->CalcClientSize();
				MG_DEBUGCODE(m_PaletteControl->CheckState(); )
			}
		}
	}
	if (m_PaletteControl)
	{
		if (!m_PaletteControl->m_HasTriedToAddSelCountColumn && m_Layer->GetTheme(AN_Selections))
			m_PaletteControl->InvalidateView();
	}

	base_type::DoUpdateView();
}

IMPL_RTTI_CLASS(LayerControl)


//----------------------------------------------------------------------
// class  : LayerControlSet
//----------------------------------------------------------------------

LayerControlSet::LayerControlSet(MovableObject* owner, LayerSet* layerSet)
	:	base_type(owner)
	,	m_LayerSet(layerSet->shared_from_base<LayerSet>())
	, m_connElemSetChanged(layerSet->m_cmdElemSetChanged.connect([this]() { this->OnElemSetChanged(); }))
{
	dms_assert(layerSet);
	SetRowSepHeight(0);
	dms_assert(MustFill());
//	InvalidateDraw();
}

bool LayerControlSet::HasHiddenControls() const
{
	SizeT i = NrEntries();
	while (i)
		if (!GetConstEntry(--i)->IsVisible())
			return true;
	return false;
}

void LayerControlSet::ShowHiddenControls()
{
	SizeT i = NrEntries();
	while (i)
		GetEntry(--i)->SetIsVisible(true);
}

void LayerControlSet::OnElemSetChanged()
{
	InvalidateViews(); // force all existing LayerControls to re-evaluate their header captions with updated sibling context
	InvalidateDraw();
	if (m_LayerSet->NrEntries() != NrEntries())
		OnSizeChanged();
}

GraphVisitState LayerControlSet::InviteGraphVistor(AbstrVisitor& av)
{
	return av.DoLayerControlSet(this);
}

void LayerControlSet::DoUpdateView()
{
	MG_DEBUGCODE(CheckSubStates(); )

	auto dv = GetDataView().lock(); if (!dv) return;
	gr_elem_index n = m_LayerSet->NrEntries();

	for (gr_elem_index i=0; i!=n; ++i)
	{
		ScalableObject* elem = m_LayerSet->GetEntry(n-i-1); // build up controls for top layers first
		dms_assert(elem);

		std::shared_ptr<LayerControlBase> lc;
		// find layer in m_Array
		array_type::iterator
			lcArrayCurr = m_Array.begin() + i,
			lcArrayPtr  = lcArrayCurr,
			lcArrayEnd  = m_Array.end();
		while (lcArrayPtr != lcArrayEnd)
		{	
			lc = lcArrayPtr->get()->shared_from_base<LayerControlBase>();
			if (lc->GetLayerSetElem() == elem)
			{
				if (lcArrayCurr != lcArrayPtr)
				{
					std::swap(*lcArrayCurr, *lcArrayPtr);
					ProcessCollectionChange();
				}
				break;
			}
			++lcArrayPtr;
		}
		if (lcArrayPtr == lcArrayEnd)
		{
			// make new LayerControl for elem
			lc = elem->CreateControl(this);
			dms_assert(lc->GetOwner().lock().get() == this);
			lc->SetFontSizeCategory( GetFontSizeCategory() );

			InsertEntryAt(lc.get(), i);
		}
		if (elem->IsActive())
			dv->Activate( lc.get() );
	}

	while (m_Array.size() > n) 
		RemoveEntry(m_Array.size()-1);

	MG_DEBUGCODE( CheckSubStates(); )

	base_type::DoUpdateView(); // order and calculate size
}

void LayerControlSet::FillMenu(MouseEventDispatcher& med)
{
	base_type::FillMenu(med);

	if (IsVisible() && HasHiddenControls())
		med.m_MenuData.push_back(
			MenuItem(SharedStr("&Show Hidden LayerControls")
			, make_MembFuncCmd(&LayerControlSet::ShowHiddenControls)
			, this
			)
		);
}

IMPL_RTTI_CLASS(LayerControlSet)

//----------------------------------------------------------------------
// class  : LayerControlGroup
//----------------------------------------------------------------------

LayerControlGroup::LayerControlGroup(MovableObject* owner, LayerSet* layerSet)
	: LayerControlBase(owner, layerSet)
	, m_LayerSet(layerSet->shared_from_base<LayerSet>())
{}

LayerControlGroup::~LayerControlGroup()
{}

void LayerControlGroup::Init(LayerSet* layerSet, CharPtr caption)
{
	dms_assert(layerSet);
	base_type::Init();
	m_Contents = std::make_shared<LayerControlSet>(this, layerSet);
	m_connVisibilityChanged = layerSet->m_cmdVisibilityChanged.connect([this]() { this->GetHeaderControl()->InvalidateDraw(); });

	InsertEntry(m_Contents.get());

	dms_assert(layerSet);
	dms_assert(MustFill());
	SetHeaderCaption(caption);

	OnDetailsVisibilityChanged();
}

GraphVisitState LayerControlGroup::InviteGraphVistor(AbstrVisitor& av)
{
	return av.DoLayerControlGroup(this);
}

void LayerControlGroup::FillMenu(MouseEventDispatcher& med)
{
	base_type::FillMenu(med);

	const LayerControlSet* lcs = GetConstControlSet();
	bool layerControlSetVisible = lcs->IsVisible();
	med.m_MenuData.push_back(
		MenuItem(SharedStr("Show &LayerControls")
		,	make_MembFuncCmd(&LayerSet::ToggleDetailsVisibility)
		,	m_LayerSet.get() 
		,	layerControlSetVisible ? MFS_CHECKED : 0 
		)
	);
}

const LayerControlSet* LayerControlGroup::GetConstControlSet() const
{
	dms_assert(NrEntries() == 2); // Header + LayerControlSet
	return debug_cast<const LayerControlSet*>(GetConstEntry(1));
}

LayerControlSet* LayerControlGroup::GetControlSet()
{
	dms_assert(NrEntries() == 2); // Header + LayerControlSet
	return debug_cast<LayerControlSet*>(GetEntry(1));
}

void LayerControlGroup::SetFontSizeCategory(FontSizeCategory fid)
{
	base_type::SetFontSizeCategory(fid);

	LayerControlSet* contents = m_Contents.get();
	SizeT n = contents->NrEntries();
	for (UInt32 i = 0; i!=n; ++i)
		debug_valcast<LayerControlBase*>(contents->GetEntry(i))->SetFontSizeCategory(fid);
}

void LayerControlGroup::OnDetailsVisibilityChanged()
{
	GraphicObject* layerCtrlSet = GetEntry(1);
	bool willBeVisible = m_LayerSet->DetailsVisible();
	bool wasVisible    = layerCtrlSet->IsVisible();
	if (willBeVisible == wasVisible)
		return;
	layerCtrlSet->SetIsVisible( willBeVisible );
	layerCtrlSet->Invalidate();
}

IMPL_RTTI_CLASS(LayerControlGroup)


