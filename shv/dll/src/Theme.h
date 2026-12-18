// Copyright (C) 1998-2026 Object Vision B.V.
// License: GNU GPL 3
/////////////////////////////////////////////
#pragma once

#ifndef __SHV_THEME_H
#define __SHV_THEME_H

//----------------------------------------------------------------------
// used modules and forward class references
//----------------------------------------------------------------------

#include "act/Actor.h"
#include "act/any.h"
#include "vt/color.h"
#include "ptr/ObserverPtr.h"

#include "TreeItem.h"
#include "DataLocks.h"

#include "CalcClassBreaks.h"
#include "Aspect.h"

class AbstrDataItem;
class AbstrThemeValueGetter;
struct LayerInfo;

const UInt32 THF_IsDisabled = actor_flag_set::AF_Next * 0x0001;

//----------------------------------------------------------------------
//	class  : Theme
//----------------------------------------------------------------------

	//	theme:     (E->V, Cls->V, Cls->Aspect) 
	// conditions:	V is numeric
	//             ValueType(Aspect) depends on AspectNr
	//				any mapping is given; if Cls->V is given, also a Cls->Aspect is given
	// possible simplifications:
	//            E == V:           (nil,          ClsID->E, Cls->Aspect) : missing thematicAttr
	//            E == Cls, V=Aspect(E->Aspect,    nil,      nil)         : missing classificationAttr, paletteAttr 
	//            V == ClsID :      (E->Cls,       nil,      Cls->Aspect) : missing classificationAttr
	//            Cls == Void       (Void->Aspect, nil,      nil)
	// simplicifcations for FeatureThemes are described in LayerInfo.h
Float64 GetMaxValue(const Theme* theme, Float64 defaultMax);

class Theme : public Actor, public std::enable_shared_from_this<Theme>
{
	using base_type = Object;
public:
	Theme(AspectNr aNr, const AbstrDataItem* themeAttr, const AbstrDataItem* classBreaks, const AbstrDataItem* palette);
	~Theme();

//	delayed construction
	void Sync(TreeItem* themeContext, ShvSyncMode sm);
	void CheckConsistency() const;

	void SetThemeAttr     (const AbstrDataItem*);
	void SetClassification(const AbstrDataItem*);
	void SetPaletteAttr   (const AbstrDataItem*);

//	extend contract of Actor
	const AbstrDataItem* GetThemeAttr()      const;
	const AbstrDataItem* GetActiveAttr()     const;
	const AbstrDataItem* GetThemeAttrSource()const;
	const AbstrDataItem* GetClassification() const;
	const AbstrDataItem* GetPaletteAttr()    const;
	const AbstrDataItem* GetPaletteOrThemeAttr()    const;
	const AbstrDataItem* GetThemeOrPaletteAttr() const;
	AspectNr             GetAspectNr()       const { return m_AspectNr; }
	CharPtr              GetAspectName()     const;

	const AbstrUnit* GetThemeEntityUnit()    const;
	const AbstrUnit* GetThemeValuesUnit()    const;
	const AbstrUnit* GetClassIdUnit()        const;
	const AbstrUnit* GetPaletteValuesUnit()  const;

	bool IsAspectParameter() const;
	bool IsAspectAttr() const;
	bool IsIdentity() const { return !m_ThemeAttr && !m_Classification && !m_PaletteAttr; }
	const AbstrUnit* GetPaletteDomain()      const;
	bool IsCompatibleTheme(const Theme* othTheme) const;
	bool HasCompatibleDomain(const AbstrUnit* entity) const;

	Float64   GetNumericAspectValue () const;
	Int32     GetOrdinalAspectValue () const;
	UInt32    GetCardinalAspectValue() const;
	DmsColor  GetColorAspectValue   () const;
	SharedStr GetTextAspectValue    () const;

	ObserverPtr<const AbstrThemeValueGetter> GetValueGetter() const;
	Float64 GetMaxValue() const;

	void Disable()          { m_State.Set  (THF_IsDisabled); }
	void Enable ()          { m_State.Clear(THF_IsDisabled); }
	bool IsDisabled() const { return m_State.Get  (THF_IsDisabled); }
	bool IsEditable() const
	{
		auto adi = GetThemeAttrSource();
		return !adi || adi->IsEditable();
	}
	static std::shared_ptr<Theme> Create(
		AspectNr aNr,
		const AbstrDataItem* thematicAttr,
		const LayerInfo& featureLayerInfo,
		DataView* dv, bool doThrow
	);

	static std::shared_ptr<Theme> Create(
		AspectNr aNr,
		const AbstrDataItem* thematicAttr,
		const AbstrDataItem* classification,
		const AbstrDataItem* palette
	);

	static std::shared_ptr<Theme> Create(AspectNr aNr, TreeItem* themeContext);
	static std::shared_ptr<Theme> Create(AspectNr aNr, AbstrThemeValueGetter* avg);
	static std::shared_ptr<Theme> Create(Theme* src);
	template <typename V> static std::shared_ptr<Theme> CreateValue(AspectNr aNr, V  value);
	template <typename V> static std::shared_ptr<Theme> CreateVar  (AspectNr aNr, V* valuePtr, GraphicObject* go);


	ActorVisitState PrepareThemeData(const Actor* act) const;
	void ResetDataLock() const;

protected: friend struct ThemeSet;
//	override virtuals of Actor
	ActorVisitState VisitSuppliers(SupplierVisitFlag svf, const ActorVisitor& visitor) const override;
	void DoInvalidate () const override;
	TokenID GetNameID() const override;

private:
	friend class DataItemColumn;

	// #1248: a generated classification. Both items that carry it are calculated -- a
	// weeded_counts table and a ClassifyNonzeroJenksFisher over it -- so nothing is scheduled here
	// and no OperationContext item writer exists any more. Two things stay with the view and
	// happen once, in settleGeneratedClassification: sizing the palette domain to the number of
	// classes the data supports, and building the palettes from the computed breaks. That runs as
	// a gui oper of the view, posted by the prepare walk that finds the counts in, not from the
	// walk itself: the walk is a draw, and the settle changes the layer's suppliers (see the
	// comment on Theme::settleGeneratedClassification in Theme.cpp).
	ActorVisitState postSettleGeneratedClassification() const;
	void settleGeneratedClassification() const;

	// The weeded_counts table of a generated classification, held only until the palette domain has
	// been sized from it and the palettes have been built from the breaks. Cleared there, the way
	// the item-writer task it replaces cleared m_ClassTask on completion: the ClassBreaks rule
	// names the table by full name, so the desktop item stays and its data is recomputed on demand
	// if it is ever wanted again. Non-null therefore means "still to settle".
	mutable SharedUnitInterestPtr m_ClassCounts;
	std::weak_ptr<DataView>       m_ClassDataView; // the view that owns those desktop items
	mutable bool                  m_SettlePosted = false; // the gui oper is in the view's queue; every pass until it ran suspends

	SharedDataItemInterestPtr
		m_ThemeAttr      // E     -> V
	,	m_Classification // ClsID -> V
	,	m_PaletteAttr;   // ClsID -> Aspect

	AspectNr
		m_AspectNr;
	mutable std::unique_ptr<AbstrThemeValueGetter>
		m_ValueGetterPtr;
	mutable Float64 m_MaxValue;

	DECL_RTTI(, ShvClass)
};

SharedDataItemInterestPtr CreatePaletteData(DataView* dv, const AbstrUnit* domain, AspectNr aNr, bool ramp, bool always, const Float64* first, const Float64* last);

#endif // __SHV_THEME_H

