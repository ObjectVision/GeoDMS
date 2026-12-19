// Copyright (C) 1998-2023 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#include "ShvDllPCH.h"

#if defined(CC_PRAGMAHDRSTOP)
#pragma hdrstop
#endif //defined(CC_PRAGMAHDRSTOP)

#include "GraphicContainer.h"

#include "dbg/DebugContext.h"

//----------------------------------------------------------------------
// class  : GraphicContainer --- template member implementation
//----------------------------------------------------------------------

#include "TreeItemClass.h"

template <typename ElemType>
GraphicContainer<ElemType>::GraphicContainer(owner_t* owner)
	:	base_type(owner)
{}

template <typename ElemType>
ElemType* GraphicContainer<ElemType>::GetActiveEntry()
{
	for (SizeT i=0, n=NrEntries(); i!=n; ++i)
	{
		ElemType* go = GetEntry(i);
		if (go->IsActive())
			return go;
	}
	return nullptr;
}

template <typename ElemType>
void GraphicContainer<ElemType>::ProcessCollectionChange()
{
	this->InvalidateDraw();
	this->InvalidateView();
	m_cmdElemSetChanged();
}

// An entry gets an item of its own under the view context of its container, named after its class.
inline void BindEntryContext(GraphicObject* g, TreeItem* containerContext)
{
	assert(g);
	if (containerContext)
		g->BindContext(containerContext->CreateItem(UniqueName(containerContext, g->GetDynamicClass())).get());
}

template <typename ElemType>
void GraphicContainer<ElemType>::BindContext(TreeItem* viewContext)
{
	assert(viewContext);
	ObjectContextHandle contextHandle(viewContext, "GraphicContainer::BindContext");

	base_type::BindContext(viewContext);

	// An entry that already has an item keeps it.
	for (auto& entry : m_Array)
		if (!entry->GetContext())
			BindEntryContext(entry.get(), viewContext);
}

template <typename ElemType>
void GraphicContainer<ElemType>::SetActiveEntry(ElemType* go)
{
	dms_assert(go);
	if (go->IsActive())
		return;

	ElemType* activeEntry = GetActiveEntry();
	if (activeEntry)
		activeEntry->SetActive(false);
	go->SetActive(true);

	m_cmdElemSetChanged();
}

template <typename ElemType>
void GraphicContainer<ElemType>::InsertEntry(ElemType* g)
{
	assert(GetEntryPos(g) >= m_Array.size());

	g->SetOwner(this);
	m_Array.push_back(g->template shared_from_base<ElemType>());

	BindEntryContext(g, this->GetContext());
	ProcessCollectionChange();
}

template <typename ElemType>
void GraphicContainer<ElemType>::InsertEntryAt(ElemType* g, gr_elem_index pos)
{
	dms_assert(GetEntryPos(g) >= m_Array.size());
	dms_assert(pos <= m_Array.size());

	g->SetOwner(this);
	m_Array.insert(m_Array.begin() + pos, g->template shared_from_base<ElemType>() );

	BindEntryContext(g, this->GetContext());
	ProcessCollectionChange();
}

template <typename ElemType>
void GraphicContainer<ElemType>::ReplaceEntryAt(ElemType* g, gr_elem_index pos)
{
	dms_assert(GetEntryPos(g) >= m_Array.size());
	dms_assert(pos <= m_Array.size());

	bool wasVisible = m_Array[pos]->AllVisible(); 
	m_Array[pos]->SetDisconnected();
	g->SetOwner(this);
	m_Array[pos] = g->template shared_from_base<ElemType>();

	BindEntryContext(g, this->GetContext());
	ProcessCollectionChange();
}

template <typename ElemType>
void GraphicContainer<ElemType>::RemoveEntry(ElemType* g)
{
	bool wasVisible = g->IsVisible();
	g->SetDisconnected();
	vector_erase_first_if(m_Array, [g](auto&& e) { return e.get() == g; });
	if (wasVisible)
		ProcessCollectionChange();
	else
		m_cmdElemSetChanged();
}

template <typename ElemType>
void GraphicContainer<ElemType>::RemoveEntry(gr_elem_index i)
{
	RemoveEntry(m_Array[i].get());
}

template <typename ElemType>
void GraphicContainer<ElemType>::RemoveAllEntries()
{
	gr_elem_index n = NrEntries();
	while (n)
		RemoveEntry(--n);
	ProcessCollectionChange();
}

template <typename ElemType>
void GraphicContainer<ElemType>::SetDisconnected()
{
	base_type::SetDisconnected();
}

template <typename ElemType>
gr_elem_index GraphicContainer<ElemType>::GetEntryPos(ElemType* entry) const
{
	return Convert<gr_elem_index>(vector_find_if(m_Array, [entry](auto& e) { return e.get() == entry;}));
}

template <typename ElemType>
void GraphicContainer<ElemType>::MoveEntry(ElemType* g, this_type* dst, gr_elem_index newPos)
{
	gr_elem_index curPos = GetEntryPos(g);
	dms_assert(curPos < m_Array.size());

	dms_assert(!g->IsOwnerOf(dst));

	if (dst == this)
	{
		if (newPos == curPos || newPos == curPos+1)
			return;
		if (newPos < curPos)
			std::rotate(m_Array.begin()+newPos, m_Array.begin()+curPos, m_Array.begin()+curPos+1);
		else
			std::rotate(m_Array.begin()+curPos, m_Array.begin()+curPos+1, m_Array.begin()+newPos);
		OnChildSizeChanged();
	}
	else
	{
		dms_assert(dst);

		g->ClearContext();
		g->ClearOwner();
		g->SetOwner(dst);
		dst->InsertEntryAt(g, newPos);
		m_Array.erase(m_Array.begin() + curPos);
	}
	ProcessCollectionChange();
}

template <typename ElemType>
void GraphicContainer<ElemType>::OnChildSizeChanged()
{
	base_type::OnChildSizeChanged();
	m_cmdElemSetChanged();
}

template <typename ElemType>
void GraphicContainer<ElemType>::DoUpdateView()
{
	dbg_assert(!SuspendTrigger::DidSuspend());
	base_type::DoUpdateView();
		
	gr_elem_index n = NrEntries();
	while (n)
	{
		ElemType* oth = GetEntry(--n);
		dbg_assert(!SuspendTrigger::DidSuspend());
		oth->UpdateView();
	}
}

#include "MovableObject.h"
#include "ScalableObject.h"

template class GraphicContainer<MovableObject>;
template class GraphicContainer<ScalableObject>;