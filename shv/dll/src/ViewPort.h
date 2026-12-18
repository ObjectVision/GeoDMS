// Copyright (C) 1998-2026 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#if defined(_MSC_VER)
#pragma once
#endif


#ifndef __SHV_VIEWPORT_H
#define __SHV_VIEWPORT_H

//----------------------------------------------------------------------
// used modules and forward class references
//----------------------------------------------------------------------

#include "ShvBase.h"
#include "ptr/SharedTreePtr.h"

#include "ExportInfo.h"
#include "ShvSignal.h"
#include "Wrapper.h"

class NeedleCaret;
class PasteGridController;
class ScaleBarCaret;
struct RoiTracker;
struct SelValuesData;
struct WmsLayer;

enum ToolButtonID;

//----------------------------------------------------------------------
// class  : ViewPoint
//----------------------------------------------------------------------

struct ViewPoint
{
	CrdPoint center = Undefined();
	CrdType  zoomLevel = UNDEFINED_VALUE(CrdType);
	SharedStr spatialReference;

	ViewPoint(CrdPoint c, CrdType zl, SharedStr sr)
		: center(c), zoomLevel(zl), spatialReference(sr)
	{}
	ViewPoint(CharPtrRange viewPointStr);

	bool WriteAsString(char* buffer, SizeT len, FormattingFlags flags);
};

//----------------------------------------------------------------------
// class  : ViewPort
//----------------------------------------------------------------------

class ViewPort : public Wrapper
{
	typedef Wrapper base_type;
public:
	ViewPort(MovableObject* owner, DataView* dv, CharPtr caption);
	~ViewPort();

//	delayed construction
	const AbstrUnit* GetWorldCrdUnit() const;
	void InitWorldCrdUnit(const AbstrUnit* worldCrdUnit);
	void SetBkColor(COLORREF bkColor) { m_BkColor = bkColor; }

//	new functions

	const LayerSet* GetLayerSet() const;
	      LayerSet* GetLayerSet();
	const GraphicLayer* GetActiveLayer() const;
		  GraphicLayer* GetActiveLayer();

	void ZoomAll();
	void AL_ZoomAll();
	void ZoomIn1();
	void ZoomFactor(CrdType factor);
	void SetCurrZoomLevel(CrdType scale) { ZoomFactor(GetCurrLogicalZoomLevel() / scale); }
	void AL_ZoomSel();

	void ZoomOut1();
	ExportInfo GetExportInfo();
	void Export();
	void ScrollDevice(GPoint delta);
	void ScrollLogical(TPoint delta) { ScrollDevice(TPoint2GPoint(delta, GetScaleFactors())); }
	void InvalidateWorldRect(CrdRect rect, TRect borderExtents) const;

	void Pan  (CrdPoint delta);
	void PanTo(CrdPoint newCenter);

	void PanToClipboardLocation();
	void ZoomToClipboardLocation();
	void PanAndZoomToClipboardLocation();
	void CopyLocationAndZoomlevelToClipboard();

	bool IsNeedleVisible() const { return m_State.Get(VPF_NeedleVisible); }
	void ToggleNeedleController();
	void AL_SelectAllObjects(bool select);

	// props
	void ZoomWorldFullRect(CrdRect relClientRect) ;
	CrdRect  GetCurrWorldFullRect() const;
	CrdRect  GetCurrWorldClientRect() const;
	CrdRect  CalcCurrWorldClientRect() const; // called by GraphicRect::AdjustTargetViewPort, which is called from DoUpdateView
	CrdRect  CalcWorldClientRect() const;
	CrdType  GetCurrLogicalZoomLevel() const;
	CrdPoint GetCurrLogicalZoomFactors() const;
	//	CrdPoint GetSubPixelFactors() const;

  	void        SetROI(const CrdRect& r);
	CrdRect     GetROI() const;
	OrientationType Orientation() const;
	void SetOrientation(OrientationType orientation) { m_Orientation = orientation; }

	// Map rotation (yaw) and tilt (pitch) about the view centre, in radians. The world->view transform
	// composes these in client space (CalcCurrWorldToClientTransformation); the setters rebuild m_w2vTr
	// and repaint. yaw=0 & tilt=0 keeps the historical level-c transform (parity). SetTilt clamps to a
	// safe range so the visible rect stays in front of the perspective horizon.
	CrdType GetRotation() const { return m_Rotation; }
	void    SetRotation(CrdType yawRad);
	CrdType GetTilt()     const { return m_Tilt; }
	void    SetTilt(CrdType pitchRad);
	static const CrdType s_MaxTilt; // 75 degrees, the safe pitch ceiling (tilt clamped to [0, s_MaxTilt])

	// FitMode::Stretch scales x and y independently so the ROI fills the client rect (charts);
	// default Isotropic letterboxes (maps). See rtc/geo/Transform.h.
	void    SetFitMode(FitMode fm) { m_FitMode = fm; }
	FitMode GetFitMode() const     { return m_FitMode; }

	// Lower bound for SanitizeRoi's minimum ROI size, in world units. Charts plot value ranges
	// that can be far smaller than the 10-units-or-ViewPortMinSize default that suits geographic maps.
	void SetMinRoiSize(CrdType minSize) { m_MinRoiSize = minSize; }
	const AbstrDataItem* GetRoiTlParam() const { return m_ROI_TL;}
	const AbstrDataItem* GetRoiBrParam() const { return m_ROI_BR;}

	void SetNeedle(CrdTransformation* tr, GPoint trackPoint);

	void Sync(TreeItem* context, ShvSyncMode sm) override;

	// override virtuals of Actor
	ActorVisitState VisitSuppliers(SupplierVisitFlag svf, const ActorVisitor& visitor) const override;
	ActorVisitState DoUpdate() override;

//	size, extents and transformations
	CrdTransformation CalcWorldToClientTransformation() const; // calls DoUpdateView -> AdjustTargetViewport
	CrdTransformation CalcCurrWorldToClientTransformation() const; // called by DoUpdateView and GraphicRect::AdjustTargetViewport, uses m_ROI and GetCurrClientSize()
	CrdTransformation GetCurrWorldToClientTransformation() const { return m_w2vTr; }
	CrdPoint          CalcCurrWorldToDeviceFactors() const; // >c-safe (LogicalZoomFactorsOf); byte-identical at <=c
	CrdPoint          GetCurrWorldToDeviceFactors() const { return GetCurrLogicalZoomFactors() * GetScaleFactors(); }
	// Scalar isotropic world->device zoom level. Routes through the *Factors() accessors (LogicalZoomFactorsOf:
	// |fx| for <=c, LocalScaleAt(VIEW CENTRE) for rotated/projective) - NOT the transform's ZoomLevel(), which
	// samples LocalScaleAt(world origin (0,0)); under tilt/rotation that origin sits near the projective horizon
	// and yields a bogus, non-monotonic scale (e.g. WMS +/- then chose a wildly wrong tile matrix -> over-zoom &
	// mis-recenter). Byte-identical at <=c (Factor().first * scaleFactor == ZoomLevel() * scaleFactor).
	CrdType           CalcCurrWorldToDeviceZoomLevel() const { return Abs(CalcCurrWorldToDeviceFactors().first); }
	CrdType           GetCurrWorldToDeviceZoomLevel() const { return Abs(GetCurrWorldToDeviceFactors().first); }

//	override other virtuals of GraphicObject
  	GraphVisitState InviteGraphVistor(AbstrVisitor&) override;
	bool OnCommand(ToolButtonID id) override;
	bool OnKeyDown(UInt32 virtKey) override;
	void FillMenu(MouseEventDispatcher& med) override;
	CommandStatus OnCommandEnable(ToolButtonID id) const override;
	COLORREF GetBkColor() const override;
	void SetClientSize(CrdPoint newSize) override;
	bool Draw(GraphDrawer& d) const override;

	      ScalableObject* GetContents();
	const ScalableObject* GetContents() const;

	const GPoint& GetBrushOrg      () const { return m_BrushOrg; }

	GridCoordPtr GetOrCreateGridCoord(const grid_coord_key& geo2worldTr);
	GridCoordPtr GetOrCreateGridCoord(const AbstrUnit* gridCrdUnit);
	SelCaretPtr  GetOrCreateSelCaret (const sel_caret_key& key);

	void PasteGrid(SelValuesData* svd, GridLayer* gl);
	void CancelPasteGrid(); // discards the floating paste that PasteGrid left pending, if any, and restores the cursor

	ObserverPtr<RoiTracker> m_Tracker;
	auto FindBackgroundWmsLayer() -> WmsLayer*;

	// Upper bound on how far this viewport may zoom out (issue #515): the extent of the background
	// layer when it can be determined (a WMS layer knows its tile-matrix-set coverage), else the
	// domain of the world coordinate system (the world-crd-unit's range of valid coordinates).
	// Returns an empty rect when neither is available, meaning 'no cap'. Used by the overview so it
	// never zooms out past the data (or, for an RD/PDOK basemap, past the NL bounding box).
	CrdRect CalcMaxWorldRect();

	CmdSignal m_cmdTransformChanged; // fired by DoUpdateView when m_w2vTr changed; observed by chart AxisControls

private:
	// Override virtuals of GraphicObject
	void DoUpdateView() override;
	void OnChildSizeChanged() override;
	bool MouseEvent(MouseEventDispatcher& med) override;

	bool HasROI() const;
	// Apply a zoom-to-extent target ROI. A degenerate (single-point / zero-area)
	// target is expanded rather than over-zoomed to ViewPortMinSize: it snaps to a
	// background WMS layer's finest tile level if one is present, else to a fixed
	// default extent (issue #374).
	void ZoomToTargetRoi(CrdRect roi);
	void UpdateScaleBar();
	void InvalidateOverlapped();

	std::shared_ptr<const AbstrUnit> m_WorldCrdUnit;
	mutable SharedMutableDataItemInterestPtr   m_ROI_TL;   // AOI in world coordinates (TopLeft)
	mutable SharedMutableDataItemInterestPtr   m_ROI_BR;   // AOI in world coordinates (BottomRight)
	OrientationType            m_Orientation;
	CrdType                    m_Rotation = 0.0; // yaw about view centre (radians); STUB, see Set/GetRotation
	CrdType                    m_Tilt     = 0.0; // pitch (radians); STUB, see Set/GetTilt
	FitMode                    m_FitMode = FitMode::Isotropic;
	CrdType                    m_MinRoiSize = -1.0; // <= 0: use SanitizeRoi's geographic default
	CrdRect                    m_ROI;
	CrdTransformation          m_w2vTr;
	GPoint                     m_BrushOrg;
	COLORREF                   m_BkColor;

	NeedleCaret*               m_NeedleCaret;
	ScaleBarCaret*             m_ScaleBarCaret;
	grid_coord_map             m_GridCoordMap;
	sel_caret_map              m_SelCaretMap;
	ObserverPtr<PasteGridController> m_PasteGridController; // the pending floating paste; cleared when it stops

	friend GridCoord;
	friend SelCaret;
	friend PasteGridController;

public:
	static ViewPort* g_CurrZoom;

	DECL_RTTI(, Class)
};


#endif // __SHV_VIEWPORT_H

