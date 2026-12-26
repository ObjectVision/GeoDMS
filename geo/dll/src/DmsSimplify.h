// Copyright (C) 1998-2026 Object Vision B.V.
// License: GNU GPL 3
/////////////////////////////////////////////

#if defined(_MSC_VER)
#pragma once
#endif

#if !defined(__GEO_DMS_SIMPLIFY_H)
#define __GEO_DMS_SIMPLIFY_H

/*
 *  dms_simplify_linestring and dms_simplify_multi_polygon (issue #1344): the simplification of
 *  Douglas and Peucker as GEOS does it, with the dms_ sweep where GEOS repairs a result that is
 *  not valid.
 */

// ==== What is taken from GEOS ===========================================================
//
// geos_simplify_linestring and geos_simplify_multi_polygon run DouglasPeuckerSimplifier. Its core is
// small: of the vertices between two kept ones, the one that lies furthest from the segment between
// them is kept when that is further than the tolerance, and both halves are treated the same way;
// otherwise all of them go. The functions below do that with the same arithmetic on the same
// coordinates, in the same order, so that they keep exactly the vertices that GEOS keeps, also where
// two vertices are equally far, as in the circle polygons that a buffer makes.
//
// A line keeps its first and last vertex, also when it is closed. A ring is simplified from its first
// vertex round to that vertex again, after which the first vertex goes as well when it lies within the
// tolerance of the segment between its two neighbours. A ring with fewer than three vertices left is
// gone, and a shell takes its holes with it.
//
// ==== What a polygon needs beside it ====================================================
//
// Which vertices stay depends on where a ring starts. geos_create_polygons normalizes what it hands to
// GEOS, so there each ring starts at its lexicographically first vertex, and so it does here; the
// result therefore does not depend on where the ring started in the argument. The coordinates are
// those of the argument, not those of the lattice, except for a vertex that the cleaning made at a
// crossing.
//
// Rings that are simplified one by one can come to cross or overlap themselves or each other. GEOS
// repairs that with buffer(0), which keeps what is covered at least once, a hole counting as minus
// one. That is the sweep's rule with threshold 1 (ThresholdBag), and that is what is used here. An
// element that is left with one ring that crosses nothing, as nearly all buildings are, needs no
// sweep.
//
// Each element is simplified on its own, as the geos_ and bg_ operators do it: the border that two
// neighbours share can come out different on either side.

#include "DmsMinkowski.h"

namespace dms_overlay
{

// Distance::pointToSegment of GEOS 3.14.1, operation by operation; dms_point_to_segment does the same
// on the lattice with fewer divisions, which is not the same to the last bit.
inline Float64 dms_geos_distance(const DPoint& p, const DPoint& a)
{
	Float64 dx = p.X() - a.X(), dy = p.Y() - a.Y();
	return std::sqrt(dx * dx + dy * dy);
}

inline Float64 dms_geos_point_to_segment(const DPoint& p, const DPoint& a, const DPoint& b)
{
	if (a.X() == b.X() && a.Y() == b.Y())
		return dms_geos_distance(p, a);

	Float64 dx = b.X() - a.X(), dy = b.Y() - a.Y();
	Float64 len2 = dx * dx + dy * dy;
	Float64 r = ((p.X() - a.X()) * dx + (p.Y() - a.Y()) * dy) / len2;
	if (r <= 0.0)
		return dms_geos_distance(p, a);
	if (r >= 1.0)
		return dms_geos_distance(p, b);
	Float64 s = ((a.Y() - p.Y()) * dx - (a.X() - p.X()) * dy) / len2;
	return std::fabs(s) * std::sqrt(len2);
}

struct DmsSimplifyScratch
{
	std::vector<DPoint> pts;                       // one line, or one ring closed by its first vertex
	std::vector<char>   keep;                      // per vertex of pts
	std::vector<std::pair<SizeT, SizeT>> sections; // still to be treated
};

// DouglasPeuckerLineSimplifier::simplifySection over the whole of s.pts: marks in s.keep which vertices
// stay. With a stack of its own, since GEOS's recursion can be as deep as the line is long.
inline void dms_douglas_peucker(DmsSimplifyScratch& s, Float64 tol)
{
	const auto& pts = s.pts;
	SizeT n = pts.size();
	s.keep.assign(n, 1);
	s.sections.clear();
	if (n > 2)
		s.sections.emplace_back(0, n - 1);
	while (!s.sections.empty())
	{
		auto [i, j] = s.sections.back();
		s.sections.pop_back();

		Float64 maxDistance = -1.0;
		SizeT maxIndex = i;
		for (SizeT k = i + 1; k < j; ++k)
		{
			Float64 distance = dms_geos_point_to_segment(pts[k], pts[i], pts[j]);
			if (distance > maxDistance)
			{
				maxDistance = distance;
				maxIndex = k;
			}
		}
		if (maxDistance <= tol)
		{
			std::fill(s.keep.begin() + i + 1, s.keep.begin() + j, char(0));
			continue;
		}
		if (maxIndex - i > 1)
			s.sections.emplace_back(i, maxIndex);
		if (j - maxIndex > 1)
			s.sections.emplace_back(maxIndex, j);
	}
}

template <typename P>
DPoint dms_as_dpoint(const P& p)
{
	return shp2dms_order<Float64>(Float64(p.X()), Float64(p.Y()));
}

// *****************************************************************************
//	an arc
// *****************************************************************************

// Every line of an arc, the lines being separated by an undefined point, which is written between
// them again. The result has points of the input only, so no lattice is involved.
template <typename E, typename R>
void dms_simplify_linestring(DmsSimplifyScratch& s, E&& res, const R& lines, Float64 tol)
{
	res.clear();
	bool wroteSomething = false;
	for (auto pi = lines.begin(), pe = lines.end(); pi != pe; )
	{
		auto first = pi;
		s.pts.clear();
		for (; pi != pe && IsDefined(*pi); ++pi)
			s.pts.push_back(dms_as_dpoint(*pi));
		if (pi != pe)
			++pi; // the separator
		if (s.pts.empty())
			continue;

		dms_douglas_peucker(s, tol);
		if (wroteSomething)
			res.emplace_back(MG_DEBUG_ALLOCATOR_FIRST("dms_simplify_linestring") Undefined());
		for (SizeT i = 0, n = s.pts.size(); i != n; ++i, ++first)
			if (s.keep[i])
				res.emplace_back(MG_DEBUG_ALLOCATOR_FIRST("dms_simplify_linestring") *first);
		wroteSomething = true;
	}
}

// *****************************************************************************
//	a polygon
// *****************************************************************************

template <typename P>
struct DmsSimplifyWorker : DmsMinkowskiWorker<P>
{
	using DmsMinkowskiWorker<P>::DmsMinkowskiWorker;

	DmsSimplifyScratch s;
	std::vector<std::pair<GPoint, SizeT>> source; // the points of the element on the lattice, each with its index
	std::vector<std::vector<GPoint>>      rings;  // the simplified rings, empty for one that is gone; only ever grows

	// Fills source, sorted, so that SourceOf finds the first point of the element at a vertex.
	template <typename R>
	void SetSource(const R& geometry)
	{
		source.clear();
		SizeT i = 0;
		for (auto pi = geometry.begin(), pe = geometry.end(); pi != pe; ++pi, ++i)
			source.emplace_back(this->engine.Quantize(*pi), i);
		std::sort(source.begin(), source.end(), [](const auto& a, const auto& b)
			{
				return LexLess(a.first, b.first) || (a.first == b.first && a.second < b.second);
			});
	}

	// NO_INDEX for a vertex that the cleaning made at a crossing.
	SizeT SourceOf(const GPoint& g) const
	{
		auto it = std::lower_bound(source.begin(), source.end(), g, [](const auto& a, const GPoint& b) { return LexLess(a.first, b); });
		return it != source.end() && it->first == g ? it->second : NO_INDEX;
	}
};

// Simplifies one ring of the cleaned element into out, open and in the ring's direction; empty when
// fewer than three vertices are left. Returns whether a vertex went.
template <typename P, typename R>
bool dms_simplify_ring(DmsSimplifyWorker<P>& w, const R& geometry, const Ring& ring, Float64 tol, std::vector<GPoint>& out)
{
	SizeT n = ring.pts.size();
	auto& pts = w.s.pts;
	pts.clear();
	for (const GPoint& g : ring.pts)
	{
		SizeT src = w.SourceOf(g);
		pts.push_back(src != NO_INDEX ? dms_as_dpoint<P>(geometry.begin()[src]) : dms_as_dpoint(w.engine.Dequantize(g)));
	}
	SizeT start = std::min_element(pts.begin(), pts.end(), [](const DPoint& a, const DPoint& b)
		{
			return a.X() < b.X() || (a.X() == b.X() && a.Y() < b.Y());
		}) - pts.begin();
	std::rotate(pts.begin(), pts.begin() + start, pts.end());
	pts.push_back(pts.front());
	auto at = [n, start](SizeT i) { return start + i < n ? start + i : start + i - n; };
	dms_douglas_peucker(w.s, tol);

	out.clear();
	SizeT second = 0, last = 0; // the kept vertices on either side of the first
	for (SizeT i = 0; i != n; ++i)
		if (w.s.keep[i])
		{
			out.push_back(ring.pts[at(i)]);
			if (i && !second)
				second = i;
			last = i;
		}
	if (out.size() >= 3 && dms_geos_point_to_segment(pts[0], pts[last], pts[second]) <= tol)
		out.erase(out.begin());
	if (out.size() < 3)
		out.clear();
	return out.size() != n;
}

// dms_simplify_multi_polygon of one element.
template <typename P, typename E, typename R>
void dms_simplify_polygon(DmsSimplifyWorker<P>& w, E&& res, const R& geometry, Float64 tol)
{
	Float64 cell;
	if (!dms_frame_and_clean(w.engine, geometry, 0.0, cell))
		return;
	w.SetSource(geometry);

	const auto& rings = w.engine.CurrRings();
	SizeT nrRings = rings.size();
	if (w.rings.size() < nrRings)
		w.rings.resize(nrRings);
	bool anyRemoved = false;
	for (SizeT r = 0; r != nrRings; ++r)
	{
		auto& ring = w.rings[r];
		if (dms_simplify_ring(w, geometry, rings[r], tol, ring))
			anyRemoved = true;
		// a ring that crosses itself after the simplification can have its larger part wound the other way
		// round: that part is the one to keep
		if (!ring.empty() && RingOrientation(ring) == (rings[r].isShell ? +1 : -1))
			std::reverse(ring.begin(), ring.end());
	}
	if (!anyRemoved)
	{
		w.engine.Store(std::forward<E>(res));
		return;
	}

	// one ring, whose vertices are some of those of a simple ring, so none occurs twice
	if (nrRings == 1)
	{
		auto& ring = w.rings[0];
		if (ring.empty())
			return;
		if (w.engine.IsSimpleRing(ring) && RingOrientation(ring) != 0)
		{
			std::reverse(ring.begin(), ring.end()); // SetSingleShell takes it counter-clockwise
			w.engine.SetSingleShell(ring);
			w.engine.Store(std::forward<E>(res));
			return;
		}
	}

	w.bag.clear();
	for (SizeT r = 0; r != nrRings; ++r)
		if (!w.rings[r].empty() && (rings[r].isShell || !w.rings[rings[r].parent].empty()))
			dms_append_ring(w.bag, w.rings[r], Origin(), +1);
	if (w.engine.ThresholdBag(w.bag, 1))
		w.engine.Store(std::forward<E>(res));
}

} // namespace dms_overlay

#endif //!defined(__GEO_DMS_SIMPLIFY_H)
