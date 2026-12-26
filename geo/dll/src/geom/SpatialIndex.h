// Copyright (C) 1998-2026 Object Vision B.V.
// License: GNU GPL 3
/////////////////////////////////////////////

#if defined(_MSC_VER)
#pragma once
#endif

/*
 *  SpatialIndex<ScalarType, ObjectPtr>: a quad-tree-like spatial index over
 *  point, box and sequence (arc/polygon) collections, with range queries
 *  and neighbour iteration support (see geo/NeighbourIter.h). Points are
 *  kept in the node whose cell holds them; objects with extents in a loose
 *  quadtree (SpatialIndex::IsLoose, #1292).
 */

#ifndef __GEO_SPATIALINDEX_H
#define __GEO_SPATIALINDEX_H

#include "vt/Pair.h"
#include "vt/SequenceArray.h"
#include "mem/MyContainers.h"
#include "set/VectorFunc.h" // RangeFromSequence_SkipUndefined
#include "utl/IncrementalLock.h"

#include <algorithm>
#include <vector>

template <typename SpatialIndexType> struct neighbour_iter;

namespace SpatialIndexImpl {

template <typename T>
T _FirstElem(const Range<T>& r) 
{
	return r.first;
}

template <typename T>
Point<T> _FirstElem(const Point<T>& p) 
{
	return p;
}

template<typename PointType>
Range<PointType>
RangeFromPtr(const Range<PointType>* rect)
{
	return *rect;
}

template<typename PointType>
Range<PointType>
RangeFromPtr(typename sequence_traits<PointType>::cseq_t::const_iterator point)
{
	return Range<PointType>(*point, *point);
}

template<typename PointType>
Range<PointType>
RangeFromPtr(typename sequence_traits<std::vector<PointType> >::seq_t::iterator polygon)
{
	return RangeFromSequence_SkipUndefined(polygon->begin(), polygon->end());
}

template<typename PointType>
Range<PointType>
RangeFromPtr(typename sequence_traits<std::vector<PointType> >::cseq_t::const_iterator polygon)
{
	return RangeFromSequence_SkipUndefined(polygon->begin(), polygon->end());
}

template<typename PointType>
Range<PointType>
RangeFromPtr(sequence_array_index<PointType> polygon)
{
	return RangeFromSequence_SkipUndefined((*polygon).begin(), (*polygon).end());
}

// *****************************************************************************
//  GetQuadrantOffset
// *****************************************************************************

template <typename PointType>
UInt32 GetQuadrantOffset(UInt32 offset, const PointType& p, const PointType& mid)
{
	//bool y_High
	if (mid.Y() <= p.Y())
		offset+= 2;
	
	//bool x_High 
	if (mid.X() <= p.X())
		offset+= 1;

	return offset;
}

template <typename PointType>
UInt32 GetQuadrantOffset(UInt32 offset, const Range<PointType>& r, const PointType& mid)
{
	//bool y_High
	assert(r.first.first <= r.second.first);
	if (mid.Y() <= r.first.Y())
		offset += 2;
	else if (mid.Y() <= r.second.Y())
		return 0;
	
	//bool x_High 
	if (mid.X() <= r.first.X())
		offset += 1;
	else if (mid.X() <= r.second.X())
		return 0;

	return offset;
}


// *****************************************************************************
//									SpatialIndexImpl::Leaf
// *****************************************************************************

template <typename PointType, typename ObjectPtr, typename LeafType>
struct LeafBase
{
	ObjectPtr get_ptr()  const { return m_ObjectPtr; }
	LeafType* GetNext() const { return m_NextLeaf; }
	void SetNext(LeafType* lf) { m_NextLeaf = lf; }

	LeafBase(ObjectPtr ptr) : m_ObjectPtr(ptr), m_NextLeaf(nullptr) {}

private:
	ObjectPtr m_ObjectPtr;
	LeafType* m_NextLeaf;
};

template <typename PointType>
struct PointLeaf: LeafBase<PointType, const PointType*, PointLeaf<PointType> >
{
	using extents_type = PointType;

	PointLeaf(const PointType* ptr) : LeafBase<PointType, const PointType*, PointLeaf<PointType> >(ptr) { dms_assert(ptr); }
	const extents_type& GetExtents() const { return *this->get_ptr(); }
	bool IsDefined() const { return ::IsDefined(GetExtents()); }
};

template <typename PointType, typename ObjectPtr>
struct PolyLeaf: LeafBase<PointType, ObjectPtr, PolyLeaf<PointType, ObjectPtr>>
{
	using extents_type = Range<PointType>;

	PolyLeaf(ObjectPtr ptr) : LeafBase<PointType, ObjectPtr, PolyLeaf<PointType, ObjectPtr>>(ptr), m_Bounds(RangeFromPtr<PointType>(ptr)) { }

	const extents_type& GetExtents() const { return m_Bounds; }
	bool IsDefined() const { return ::IsDefined(m_Bounds) && !m_Bounds.inverted(); }

private:
	extents_type m_Bounds;
};

template <typename PointType, typename ObjectPtr> struct LeafTypeGetter
{
	using type = PolyLeaf<PointType, ObjectPtr>;
};

template <typename PointType> struct LeafTypeGetter<PointType, const PointType*>
{ 
	using type = PointLeaf<PointType>;
};


/*
template <typename PointType> struct LeafTypeGetter<PointType, const Range<PointType>*>      { typedef PolyLeaf<PointType, const Range<PointType>*> type; };
template <typename PointType> struct LeafTypeGetter<PointType, const std::vector<PointType>*> { typedef PolyLeaf <PointType, const std::vector<PointType>*> type; };
template <typename PointType> struct LeafTypeGetter<PointType, SA_ConstIterator<PointType> > { typedef PolyLeaf <PointType, SA_ConstIterator<PointType> > type; };
template <typename PointType> struct LeafTypeGetter<PointType, sequence_array_index<PointType> > { typedef PolyLeaf <PointType, sequence_array_index<PointType> > type; };
*/

template <typename PointType, typename ObjectPtr> using LeafTypeGetter_t = typename LeafTypeGetter<PointType, ObjectPtr>::type;

} // namespace SpatialIndexImpl

// *****************************************************************************
//									SpatialIndex
// *****************************************************************************

template <typename T, typename ObjectPtr>
struct SpatialIndex
{
	// no unsigned coordinates (#1456): no operator that searches this index is instantiated for them
	static_assert(std::is_signed_v<T>);

	using ObjectPtrType = ObjectPtr;
	using DistType	    = T;

	using PointType     = Point<T>;
	using RangeType     = Range<PointType>;


	using LeafType = SpatialIndexImpl::LeafTypeGetter_t<PointType, ObjectPtrType>;
	using ExtentsType = typename LeafType::extents_type;
	// One leaf per indexed object and quadtree nodes in groups of 4: the whole index is
	// operator working set, so it lives in the allocation stocks where the census sees it.
	using LeafContainer = my_vec_t<LeafType>;

	// Where an object goes (#1292). A point lies in one quadrant of every node, so a point index keeps each point in a node
	// that has not split, as it always did. An object with extents, a box, a polygon or an arc, stayed in the highest node
	// whose centre lines it crossed or ended on, and a query tests the objects of every node it passes on its way to the
	// leaves: in a dense set of small objects a centre line meets thousands of them wherever it falls, and every query that
	// passes the node tested them all. Such an object is now kept in a loose quadtree with k = 1.5: it goes on to the child
	// whose cell holds its centre as long as it lies within that child's loose box, the cell grown by a quarter of its size on
	// each side (LooseBox). Its depth then follows from its size, not from where the centre lines fall, and only objects of
	// about a node's size or more stay high. The objects of a node's subtree lie in its loose box, which overlaps those of its
	// siblings: queries, distance bounds and the nearest-object search prune with QueryBox, and a query enters every child
	// whose loose box it touches.
	static constexpr bool IsLoose = !std::is_same_v<ExtentsType, PointType>;
	static constexpr int LooseMarginDivisor = 4; // the margin on each side, a quarter of the cell: k = 1 + 2 / 4

	// A node splits once it holds this many objects and a split can separate them (Node::MustSplit). It was 4; with 16 the
	// tree is about one level shallower and a query tests more leaves per node, which is faster for the point searches and
	// for the filtered nearest-arc search of connect_ne, slower for the unfiltered one of connect_info (#1289).
	static constexpr UInt32 MinObjectsToSplit = 16;

	// The box DoSplit gives quadrant i, counted from 0 as GetQuadrantOffset counts: [first, mid] on an axis where the
	// quadrant is low, [mid, second] where it is high.
	static RangeType QuadrantBox(const RangeType& box, const PointType& mid, UInt32 i)
	{
		switch (i)
		{
		case 0:  return RangeType(box.first, mid);
		case 1:  return RangeType(rowcol2dms_order( Top(box), mid.Col()), rowcol2dms_order(  mid.Row(), Right(box) ));
		case 2:  return RangeType(rowcol2dms_order(mid.Row(), Left(box)), rowcol2dms_order(Bottom(box), mid.Col()  ));
		default: return RangeType(mid, box.second);
		}
	}

	// The box that holds every object of the subtree of a node with this cell: the cell itself in a point index, and in a loose
	// one the cell grown by a quarter of its size on each side and cut off at the root box. Nothing lies outside the root box,
	// and the cut keeps a margin from wrapping below 0 or past the largest value of an integer coordinate type.
	static RangeType LooseBox(RangeType cell, [[maybe_unused]] const RangeType& rootBox)
	{
		if constexpr (IsLoose)
		{
			Loosen(cell.first.first , cell.second.first , rootBox.first.first , rootBox.second.first );
			Loosen(cell.first.second, cell.second.second, rootBox.first.second, rootBox.second.second);
		}
		return cell;
	}
	static void Loosen(T& lo, T& hi, T rootLo, T rootHi)
	{
		// lo and hi lie within [rootLo, rootHi], so no difference below is negative. Those of an integer type are taken in its
		// unsigned type, which holds them for a box wider than half the range of a signed type too, and none wraps (#1456).
		using U = typename unsigned_type<T>::type;
		U margin = U(U(U(hi) - U(lo)) / LooseMarginDivisor);
		lo = (U(U(lo) - U(rootLo)) < margin) ? rootLo : T(U(lo) - margin);
		hi = (U(U(rootHi) - U(hi)) < margin) ? rootHi : T(U(hi) + margin);
	}

	// The point by which an object chooses a quadrant: a point itself, and the centre of the extents of the others.
	static PointType ObjCenter(const ExtentsType& objExtents)
	{
		if constexpr (IsLoose)
			return Center(objExtents);
		else
			return objExtents;
	}

	// Where an object goes from a node with this cell when the node splits: its quadrant, 1 to 4 as GetQuadrantOffset counts,
	// or 0 when it stays in the node. A point always has a quadrant; an object with extents has the one that holds its centre
	// when it lies within the loose box of that quadrant.
	static UInt32 ChildQuadrant(const RangeType& cell, [[maybe_unused]] const ExtentsType& objExtents, const PointType& objCenter, [[maybe_unused]] const RangeType& rootBox)
	{
		PointType mid = Center(cell);
		UInt32 q = SpatialIndexImpl::GetQuadrantOffset(1, objCenter, mid);
		if constexpr (IsLoose)
		{
			if (!IsIncluding(LooseBox(QuadrantBox(cell, mid, q - 1), rootBox), objExtents))
				return 0;
		}
		return q;
	}

	struct Node
	{
		Node(const RangeType& bb, UInt32 offsetFromParent) : m_BoundingBox(bb), m_OffsetFromParent(offsetFromParent), 
			m_OffsetToFirstQuadrant(0), m_FirstLeaf(0), m_NrObjects(0) {}

		bool IsSplit()    const { return m_OffsetToFirstQuadrant; }
		bool IsNonEmpty() const { return IsSplit() || m_FirstLeaf; }
		UInt32 NrObjects()const { return m_NrObjects; }
		bool MustSplit([[maybe_unused]] const RangeType& rootBox) const
		{
			if (IsSplit() || NrObjects() < MinObjectsToSplit)
				return false;

			// any gain from splitting? Only if the leaves that would go to a quadrant have more than one extent between them.
			// The record AddLeaf keeps of that is checked against a scan of the leaves when their number is a power of 2, so
			// the check costs a node of k objects 2k in total; on every insert it cost k * k / 2, which made a Debug build
			// crawl on a node of many coincident or refused objects.
			assert((NrObjects() & (NrObjects() - 1)) || m_QuadrantLeafExtentsDiffer == ScanQuadrantLeafExtentsDiffer(rootBox));
			return m_QuadrantLeafExtentsDiffer;
		}

		// What AddLeaf records, from the leaves themselves: do two leaves that would go to a quadrant differ in extents? A split
		// separates objects after a finite number of splits when that set has an extent, which is usually true; where it
		// cannot, SplitWouldRepeat stops the split (#1289).
		bool ScanQuadrantLeafExtentsDiffer(const RangeType& rootBox) const
		{
			const LeafType* quadrantLeaf = nullptr;
			for (const LeafType* lf = m_FirstLeaf; lf; lf = lf->GetNext())
			{
				dms_assert(lf->IsDefined());
				if (!ChildQuadrant(m_BoundingBox, lf->GetExtents(), ObjCenter(lf->GetExtents()), rootBox))
					continue;
				if (!quadrantLeaf)
					quadrantLeaf = lf;
				else if (quadrantLeaf->GetExtents() != lf->GetExtents())
					return true;
			}
			return false;
		}

		// Would a split send obj and every leaf of this node into the one quadrant whose box is this node's own? That child
		// would be this node again, it must split again, and so on until memory runs out (#1289). Center cannot halve an
		// integer extent of one unit, (a + a + 1) / 2 == a for a >= 0, nor the extent between two floats one ULP apart whose
		// sum rounds down, so that quadrant exists in the smallest boxes only. Every other split reaches a smaller box or fewer
		// leaves, so refusing this one changes no index that was completed before; the node keeps its objects, as it keeps
		// objects with equal extents. In a loose index that child would also have this node's loose box, which is computed
		// from the cell, and so it would take the same objects again.
		bool SplitWouldRepeat(const ExtentsType& objExtents, const PointType& objCenter, const RangeType& rootBox)
		{
			dms_assert(!IsSplit());
			UInt32 q = ChildQuadrant(m_BoundingBox, objExtents, objCenter, rootBox); // 1 to 4, or 0 for an obj that stays here
			if (m_RepeatQuadrant)
				return q == m_RepeatQuadrant;
			if (!q || QuadrantBox(m_BoundingBox, Center(m_BoundingBox), q - 1) != m_BoundingBox)
				return false;
			for (const LeafType* lf = m_FirstLeaf; lf; lf = lf->GetNext())
				if (ChildQuadrant(m_BoundingBox, lf->GetExtents(), ObjCenter(lf->GetExtents()), rootBox) != q)
					return false;
			// Kept, so that the leaves are scanned once: obj is added here and the record stays true. The first object that
			// goes to another quadrant splits this node.
			m_RepeatQuadrant = UInt8(q);
			return true;
		}

		void AddLeaf(LeafType* lf, const RangeType& rootBox)
		{
			++m_NrObjects;

			// What MustSplit asks, kept up to date here: it rescanned the whole leaf list on every insert, k * k / 2
			// comparisons for k coincident objects, which never split (GEO-A54). A leaf added to a node that has split
			// (one that goes to no quadrant) stays with it and needs no record. The record points at the first such leaf
			// instead of copying its extents: the copy took a node of a dpoint index from 64 to 104 bytes, and every query
			// walks the nodes (GEO-A54 follow-up). Once two extents differed, nothing more needs recording.
			if (!IsSplit() && !m_QuadrantLeafExtentsDiffer && ChildQuadrant(m_BoundingBox, lf->GetExtents(), ObjCenter(lf->GetExtents()), rootBox))
			{
				if (!m_QuadrantLeaf)
					m_QuadrantLeaf = lf;
				else if (m_QuadrantLeaf->GetExtents() != lf->GetExtents())
					m_QuadrantLeafExtentsDiffer = true;
			}

			lf->SetNext( m_FirstLeaf );
			m_FirstLeaf = lf;
		}
		const Node* GetNextSibbling() const
		{
			if (!m_OffsetFromParent)
				return nullptr;
			const Node* parent = (this - m_OffsetFromParent);
			dms_assert(parent->IsSplit());

			UInt32 i = m_OffsetFromParent - parent->m_OffsetToFirstQuadrant;
			dms_assert(i < 4);
			if (i == 3)
				return nullptr;
			return this + 1;
		}

		SizeT GetQuadrantOffset(const PointType& p) const // actually, result is part of this
		{
			dms_assert(IsSplit());
			return SpatialIndexImpl::GetQuadrantOffset(m_OffsetToFirstQuadrant, p, Center(m_BoundingBox));
		}
		// the offset from this node to the child that obj goes to, or 0 when it stays here; see ChildQuadrant
		UInt32 GetChildOffset(const ExtentsType& objExtents, const PointType& objCenter, const RangeType& rootBox) const
		{
			dms_assert(IsSplit());
			UInt32 q = ChildQuadrant(m_BoundingBox, objExtents, objCenter, rootBox);
			return q ? m_OffsetToFirstQuadrant + q - 1 : 0;
		}

		RangeType m_BoundingBox; // the cell of this node; in a loose index the objects of its subtree lie in its QueryBox
//	private:
		// UInt32, as DoSplit and _Add compute them; Rebuild checks the number of objects and DoSplit the number of nodes
		UInt32    m_OffsetFromParent;     // offset back to the parent node, 0 for the root
		UInt32    m_OffsetToFirstQuadrant;  // index of first quadrant node (always allocated in groups of 4).
		LeafType* m_FirstLeaf;  // index of first leaf; leafs form a singly-linked list

		// the first leaf added that would go to a quadrant, and whether a later one had other extents; see AddLeaf.
		// It points into m_Leafs, which does not reallocate after Rebuild, as m_FirstLeaf does.
		const LeafType* m_QuadrantLeaf = nullptr;
		UInt32    m_NrObjects;
		bool      m_QuadrantLeafExtentsDiffer = false;
		UInt8     m_RepeatQuadrant = 0; // set by SplitWouldRepeat: every leaf goes to this quadrant (1 to 4), whose box is this node's own
	};
	static_assert(sizeof(RangeType) != 32 || sizeof(Node) == 64, "a node of a dpoint index keeps the 64 bytes it had before GEO-A54: every query walks the nodes");
	typedef my_vec_t<Node> NodeContainer;

	// The leaves whose extents meet the search object. A box query yields a box leaf when the two have an interior in common,
	// strict on both sides, and a point leaf, or a point query a box leaf, half-open: [first, second) per axis. An integer box
	// is half-open, so for integer coordinates the strict test is the overlap of two boxes; a float box is closed, and the
	// strict test leaves out float boxes that share only an edge or a corner. That is what the overlay operators want, as such
	// boxes cannot have an intersection with an area, and what point_in_polygon wants, as IsInside is half-open like the
	// polygons it tests, so that adjacent polygons have neither a gap nor a point in common: a point on the upper x or y edge
	// of a polygon's bounding box lies outside it. With Touching, a box query yields every leaf that touches the box: float
	// boxes that share a point with it, and integer boxes that overlap it or are adjacent to it, the second of one equal to
	// the first of the other, as box_connectivity needs. The nodes are pruned with IsTouching on their QueryBox either way, so
	// only the leaf test differs. The leaves come in post-order: those of a child before those of its parent.
	template <typename SelType, bool Touching = false>
	struct iterator
	{
		static_assert(!Touching || std::is_same_v<SelType, RangeType>, "a touching query is a box query");

		iterator() : m_RootPtr(nullptr), m_NodePtr(nullptr), m_LeafPtr(nullptr) {}
		explicit operator bool () const { return m_NodePtr; }
		void operator ++()
		{
			dms_assert(!AtEnd() && m_LeafPtr);
			m_LeafPtr = m_LeafPtr->GetNext();
			ReFit();
		}
		const LeafType* operator *()
		{
			dms_assert(!AtEnd() && m_LeafPtr);
			return m_LeafPtr;
		}

		iterator(SelType searchObj, const Node* rootPtr)
			: m_SearchObj(std::move(searchObj))
			, m_RootPtr(rootPtr)
			, m_NodePtr(GoDeep(rootPtr))
			, m_LeafPtr(m_NodePtr->m_FirstLeaf)
		{
			ReFit();
		}
		void RefineSearch(SelType newSearchObj)
		{
			assert(IsIncluding(m_SearchObj, newSearchObj));
			m_SearchObj = newSearchObj;
		}

	private:
		bool AtEnd() const { return !m_NodePtr; }
		bool DoesFit()
		{
			if constexpr (Touching)
				return IsTouching(m_SearchObj, (**this)->GetExtents());
			else
				return IsIntersecting(m_SearchObj, (**this)->GetExtents());
		}
		void ReFit()
		{
			while (!AtEnd() && (!m_LeafPtr || !DoesFit()))
			{
				if (m_LeafPtr)
					m_LeafPtr = m_LeafPtr->GetNext();
				else
					NextCollection();
			}
		}
		void NextCollection()
		{
			dms_assert(m_NodePtr);
			const Node* nextSibbling = m_NodePtr;
			do {
				nextSibbling = nextSibbling->GetNextSibbling();
			} while (nextSibbling && !MayHold(nextSibbling));
			if (nextSibbling)
				m_NodePtr = GoDeep(nextSibbling);
			else
			{
				if (m_NodePtr->m_OffsetFromParent)
					m_NodePtr -= m_NodePtr->m_OffsetFromParent;
				else
				{
					m_LeafPtr = 0;
					m_NodePtr = 0;
					return;
				}
			}
			m_LeafPtr = m_NodePtr->m_FirstLeaf;
		}
		// can the subtree of nodePtr hold a leaf that meets the search object?
		bool MayHold(const Node* nodePtr) const
		{
			return nodePtr->IsNonEmpty() && IsTouching(LooseBox(nodePtr->m_BoundingBox, m_RootPtr->m_BoundingBox), m_SearchObj);
		}
		// the first node of the post-order below nodePtr: down to its first child that may hold a leaf, and so on
		const Node* GoDeep(const Node* nodePtr)
		{
			while (nodePtr->IsSplit())
			{
				if constexpr (!IsLoose)
					// a point lies in one quadrant and those of a lower quadrant lie strictly below the centre, so no child before
					// the one that holds the first point of the search object can meet it
					nodePtr += nodePtr->GetQuadrantOffset(SpatialIndexImpl::_FirstElem(m_SearchObj));
				else
				{
					// loose boxes overlap: the first child whose loose box the search object touches
					const Node* childPtr = nodePtr + nodePtr->m_OffsetToFirstQuadrant;
					const Node* childEnd = childPtr + 4;
					while (!MayHold(childPtr))
						if (++childPtr == childEnd)
							return nodePtr; // no child can hold a leaf that meets it: the leaves of nodePtr itself
					nodePtr = childPtr;
				}
			}
			return nodePtr;
		}
		SelType         m_SearchObj;
		const Node*     m_RootPtr; // whose cell, the bounding box of the index, cuts off the loose boxes
		const Node*     m_NodePtr;
		const LeafType* m_LeafPtr;
	};

	friend struct neighbour_iter<SpatialIndex>;
	friend struct iterator<PointType>;
	friend struct iterator<RangeType>;
	friend struct iterator<RangeType, true>;

	SpatialIndex(ObjectPtr first, ObjectPtr last, SizeT maxNrFutureInserts = 0)
	{
		Rebuild(first, last, maxNrFutureInserts);
	}
	SpatialIndex(SpatialIndex&& rhs) = default;

	// An empty index, to Rebuild before use: an index kept as a member and rebuilt for set after
	// set of objects keeps the capacity of its leaf and node containers.
	SpatialIndex() {}

	// The index of [first, last), as the constructor makes it, in place of the current one.
	void Rebuild(ObjectPtr first, ObjectPtr last, SizeT maxNrFutureInserts = 0)
	{
		MG_CHECK(first != last || !maxNrFutureInserts); // future inserts must be within the current determinable boundingbox
		MG_USERCHECK2(SizeT(last - first) + maxNrFutureInserts <= MAX_VALUE(UInt32), "SpatialIndex: cannot index more than 4294967295 objects"); // Node::m_NrObjects
		m_Leafs.clear();
		m_Nodes.clear();
		m_Leafs.reserve((last-first) + maxNrFutureInserts); // the nodes point into m_Leafs: it must not grow after this
		RangeType boundingBox;

		for (; first != last; ++first)
		{
			m_Leafs.push_back(first);
			if (m_Leafs.back().IsDefined())
				boundingBox |= m_Leafs.back().GetExtents();
		}
		m_Nodes.push_back(Node(boundingBox, 0));

		typename LeafContainer::iterator 
			i = m_Leafs.begin(),
			e = m_Leafs.end();
		for (; i != e; ++i)
			if (i->IsDefined() && IsTouching(boundingBox, i->GetExtents())) // beware of undefined or empty 
			{
				_Add(&*i);
			}
	}

	~SpatialIndex() {}

	RangeType GetBoundingBox() const { return m_Nodes.front().m_BoundingBox; }

	void Add(ObjectPtr obj)
	{
		dms_assert(m_Leafs.size() < m_Leafs.capacity());
		m_Leafs.push_back(obj);
		LeafType& lf = m_Leafs.back();
		_Add(&lf);
	}

	// The square of a distance from p within which an object lies: the farthest corner of the box that holds the objects of the
	// deepest non-empty node around p, at most maxDepth deep. That box is the node's QueryBox, in a loose index larger than its
	// cell, so the bound is larger there too.
	template <typename SqrDistType>
	SqrDistType GetSqrProximityUpperBound(const PointType& p, UInt32& maxDepth, const SqrDistType* sqrDist) const
	{
		dms_assert(m_Nodes.size());
		dms_assert(maxDepth);
		const Node* nodePtr = &*m_Nodes.begin();

		UInt32 depth = 0;
		while (true)
		{
			dms_assert(nodePtr->IsNonEmpty());
			SizeT q;
			if (++depth >= maxDepth
				|| !(nodePtr->IsSplit())
				|| !(q = nodePtr->GetQuadrantOffset(p))
				|| !(nodePtr[q].IsNonEmpty())
			)
			{
				maxDepth = depth - 1;
				SqrDistType result;
				const RangeType bb = QueryBox(*nodePtr);
				if constexpr (std::is_integral_v<DistType>)
				{
					// the farthest side of the box per axis, in Float64: in the coordinate type the side p lies beyond
					// gave a negative difference, which wrapped for unsigned coordinates and won the Max (GEO-A34)
					Float64 dx = Max<Float64>(Float64(p.first ) - Float64(bb.first.first ), Float64(bb.second.first ) - Float64(p.first ));
					Float64 dy = Max<Float64>(Float64(p.second) - Float64(bb.first.second), Float64(bb.second.second) - Float64(p.second));
					result = SqrDistType(dx * dx + dy * dy);
				}
				else
					result = Norm<SqrDistType>(
						PointType(
							Max<DistType>(p.first  - bb.first.first , bb.second.first  - p.first),
							Max<DistType>(p.second - bb.first.second, bb.second.second - p.second)
						)
					);
				if (sqrDist)
					MakeMin(result, *sqrDist);
				return result;
			}
			nodePtr += q;
		}
	}		
			
	iterator<RangeType> begin(const RangeType& searchBox) const { return iterator<RangeType>(searchBox, &*m_Nodes.begin()); }
	iterator<PointType> begin(const PointType& searchPnt) const { return iterator<PointType>(searchPnt, &*m_Nodes.begin()); }
	iterator<RangeType, true> begin_touching(const RangeType& searchBox) const { return iterator<RangeType, true>(searchBox, &*m_Nodes.begin()); }

	// An entry of the heap of VisitNearestFirst: a node, by the square of the distance from the point to the box that holds the
	// objects of its subtree (QueryBox), or a leaf, by that to its extents.
	struct NearestRec
	{
		Float64 m_SqrDist;
		UInt32  m_Index;  // in m_Nodes, or in m_Leafs
		bool    m_IsLeaf;
	};
	using NearestHeap = std::vector<NearestRec>;

	// A best-first search from p (#1334): visit(leaf) for each leaf whose extents lie within limit() of p, the nearest first. The
	// heap holds nodes and leaves by their distance from p, and its nearest entry is taken until that lies beyond limit(), which
	// visit may lower; an entry that lies beyond it when it would be added is left out. The order among equally near entries is
	// that of the heap, so a caller that needs a rule for ties applies it to the leaves it is given. limit() and the distances
	// are squares, in Float64. heap is the caller's, so that its capacity is kept from one search to the next.
	template <typename Limit, typename Visit>
	void VisitNearestFirst(const PointType& p, NearestHeap& heap, Limit&& limit, Visit&& visit) const
	{
		dms_assert(m_Nodes.size());
		auto nearerOnTop = [](const NearestRec& a, const NearestRec& b) { return a.m_SqrDist > b.m_SqrDist; };
		auto push = [&heap, &nearerOnTop](Float64 sqrDist, SizeT index, bool isLeaf)
			{
				heap.push_back(NearestRec{ sqrDist, UInt32(index), isLeaf });
				std::push_heap(heap.begin(), heap.end(), nearerOnTop);
			};

		heap.clear();
		const Node*     nodesBegin = &*m_Nodes.begin();
		const LeafType* leafsBegin = m_Leafs.empty() ? nullptr : &*m_Leafs.begin();
		if (nodesBegin->IsNonEmpty())
			push(SqrDistTo(p, QueryBox(*nodesBegin)), 0, false);

		while (!heap.empty())
		{
			NearestRec rec = heap.front();
			Float64 sqrLimit = limit();
			if (rec.m_SqrDist > sqrLimit)
				break;
			std::pop_heap(heap.begin(), heap.end(), nearerOnTop);
			heap.pop_back();

			if (rec.m_IsLeaf)
			{
				visit(leafsBegin[rec.m_Index]);
				continue;
			}
			const Node* nodePtr = nodesBegin + rec.m_Index;
			if (nodePtr->IsSplit())
				for (SizeT childIndex = rec.m_Index + nodePtr->m_OffsetToFirstQuadrant, childEnd = childIndex + 4; childIndex != childEnd; ++childIndex)
				{
					const Node& child = nodesBegin[childIndex];
					if (!child.IsNonEmpty())
						continue;
					Float64 sqrDist = SqrDistTo(p, QueryBox(child));
					if (!(sqrDist > sqrLimit))
						push(sqrDist, childIndex, false);
				}
			for (const LeafType* lf = nodePtr->m_FirstLeaf; lf; lf = lf->GetNext())
			{
				Float64 sqrDist = SqrDistTo(p, lf->GetExtents());
				if (!(sqrDist > sqrLimit))
					push(sqrDist, lf - leafsBegin, true);
			}
		}
	}

	ObjectPtr first_leaf() const { dms_assert(m_Leafs.size()); return m_Leafs.begin()->get_ptr(); }
private:
	SpatialIndex(const SpatialIndex&) {}

	// the box that holds the objects of the subtree of node; see LooseBox
	RangeType QueryBox(const Node& node) const { return LooseBox(node.m_BoundingBox, GetBoundingBox()); }

	// the square of the distance from p to the nearest point of a box, or to a point, in Float64, so that the differences of
	// an integer coordinate type neither wrap nor overflow
	static Float64 SqrDistTo(const PointType& p, const RangeType& box)
	{
		Float64 d1 = 0, d2 = 0;
		if (p.first < box.first.first)         d1 = Float64(box.first.first) - Float64(p.first);
		else if (box.second.first < p.first)   d1 = Float64(p.first) - Float64(box.second.first);
		if (p.second < box.first.second)       d2 = Float64(box.first.second) - Float64(p.second);
		else if (box.second.second < p.second) d2 = Float64(p.second) - Float64(box.second.second);
		return d1 * d1 + d2 * d2;
	}
	static Float64 SqrDistTo(const PointType& p, const PointType& q)
	{
		Float64 d1 = Float64(p.first) - Float64(q.first), d2 = Float64(p.second) - Float64(q.second);
		return d1 * d1 + d2 * d2;
	}

	void _Add(LeafType* obj)
	{
		const auto& objExtents = obj->GetExtents();
		const PointType objCenter = ObjCenter(objExtents);
		const RangeType rootBox = GetBoundingBox(); // a copy: DoSplit can grow m_Nodes
		Node*  nodePtr = &*m_Nodes.begin();
		UInt32 nodeIdx = 0;
		while (true)
		{
			dms_assert( IsTouching(nodePtr->m_BoundingBox, objExtents ) );
			dms_assert(!IsLoose || IsIncluding(LooseBox(nodePtr->m_BoundingBox, rootBox), objExtents));
			if (nodePtr->MustSplit(rootBox) && !nodePtr->SplitWouldRepeat(objExtents, objCenter, rootBox))
				nodePtr = DoSplit(nodeIdx);
			dms_assert(nodePtr == &*m_Nodes.begin() + nodeIdx); // nodePtr survived possible growth of m_Nodes

			if (!nodePtr->IsSplit())
				break;
			auto q = nodePtr->GetChildOffset(objExtents, objCenter, rootBox);
			if (!q)
				break;

			nodePtr += q;
			nodeIdx += q;
		}
		nodePtr->AddLeaf(obj, rootBox);
	}

	Node* DoSplit(UInt32 nodeIdx) // must be member of SpatialIndex to grow m_Nodes.
	{
		Node* nodePtr = &*m_Nodes.begin() + nodeIdx;
		dms_assert(nodePtr->m_OffsetToFirstQuadrant == 0);

		RangeType box = nodePtr->m_BoundingBox;
		PointType mid = Center(box);
		const RangeType rootBox = GetBoundingBox(); // a copy: m_Nodes grows below

		// the node offsets, nodeIdx and offset are UInt32. The number of nodes depends on the depth that separates the
		// objects, not only on their number, so it is checked here and not in Rebuild.
		MG_USERCHECK2(m_Nodes.size() <= MAX_VALUE(UInt32) - 4, "SpatialIndex: more than 4294967295 quadtree nodes");
		UInt32 offset = m_Nodes.size() - nodeIdx;
		nodePtr->m_OffsetToFirstQuadrant = offset;
		for (UInt32 i = 0; i != 4; ++i)
			m_Nodes.push_back(Node(QuadrantBox(box, mid, i), offset++));

		nodePtr = &*m_Nodes.begin() + nodeIdx; // m_Nodes could have been grown

		LeafType* lf = nodePtr->m_FirstLeaf; nodePtr->m_FirstLeaf = nullptr;
		nodePtr->m_NrObjects = 0; // reset for recount
		while (lf)
		{
			LeafType* lf2 = lf->GetNext();
			UInt32 q = nodePtr->GetChildOffset(lf->GetExtents(), ObjCenter(lf->GetExtents()), rootBox);
			nodePtr[q].AddLeaf(lf, rootBox); // could be *nodePtr itself when q==0
			lf = lf2;
		}
		dms_assert(nodePtr == &*m_Nodes.begin() + nodeIdx); // m_Nodes shouldn't have grown anymore
		return nodePtr;
	}

	LeafContainer m_Leafs;
	NodeContainer m_Nodes;
};

#endif // __GEO_SPATIALINDEX_H
