// Copyright (C) 1998-2024 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#if defined(_MSC_VER)
#pragma once
#endif

#if !defined(DMS_GEO_GEOS_TRAITS_H)
#define DMS_GEO_GEOS_TRAITS_H

#include "geom/RingIterator.h"


#include "geom/RemoveAdjacentsAndSpikes.h"

//============================  GEOS  ============================
#include <geos/version.h>
#include <geos/geom/GeometryFactory.h>
#if GEOS_VERSION_MAJOR == 3 && GEOS_VERSION_MINOR < 12
#include <geos/geom/CoordinateSequenceFactory.h>
#endif
#include <geos/geom/Geometry.h>
#include <geos/geom/Polygon.h>
#include <geos/geom/LinearRing.h>
#include <geos/algorithm/Orientation.h>
#include <geos/operation/polygonize/Polygonizer.h>
#include <geos/operation/valid/IsValidOp.h>
#if GEOS_VERSION_MAJOR > 3 || GEOS_VERSION_MINOR >= 10
#include <geos/geom/util/GeometryFixer.h>
#endif
#include <geos/algorithm/Area.h>
#include <geos/algorithm/locate/IndexedPointInAreaLocator.h>
#if GEOS_VERSION_MAJOR == 3 && GEOS_VERSION_MINOR < 12
#include <geos/algorithm/RayCrossingCounter.h>
#endif
#include <geos/geom/MultiPolygon.h>

#include <numeric>

inline auto geos_factory() -> const geos::geom::GeometryFactory*
{
	return geos::geom::GeometryFactory::getDefaultInstance();
}

template <typename P>
struct geos_union_poly_traits
{
	using coordinate_type = Float64;
	using point_type = Point<coordinate_type>;
	using ring_type = sequence_traits<point_type>::container_type;

	using polygon_with_holes_type = geos::geom::Polygon;

	using multi_polygon_type = geos::geom::MultiPolygon;
	using polygon_result_type = multi_polygon_type;
};

template <typename DmsPointType>
auto geos_Coordinate(const DmsPointType& p)
{
	return geos::geom::Coordinate(p.X(), p.Y());
}

template <typename DmsPointType>
auto geos_create_multi_linestring(const DmsPointType* begin, const DmsPointType* beyond)
-> std::unique_ptr<geos::geom::Geometry>
{
	auto curr = begin;
	std::vector< geos::geom::Coordinate> lineStringCoords;
	std::vector< std::unique_ptr<geos::geom::LineString>> resLineStrings;
	while (curr!= beyond)
	{
		lineStringCoords.clear();
		while (curr != beyond && IsDefined(*curr))
		{
			lineStringCoords.emplace_back(geos_Coordinate(*curr));
			++curr;
		}
		if (!lineStringCoords.empty())
		{
#if GEOS_VERSION_MAJOR == 3 && GEOS_VERSION_MINOR < 12
			auto coordSeq = geos_factory()->getCoordinateSequenceFactory()->create(lineStringCoords.size(), 2);
			std::size_t i = 0;
			for (const auto& p : lineStringCoords)
				coordSeq->setAt(p, i++);
			auto ls = geos_factory()->createLineString(std::move(coordSeq));
#else
			auto coordSeq = geos::geom::CoordinateSequence::XY(lineStringCoords.size());
			std::size_t i = 0;
			for (const auto& p: lineStringCoords)
				coordSeq[i++] = p;

			auto ls = geos_factory()->createLineString(coordSeq);
#endif
			resLineStrings.emplace_back(std::move(ls));
		}
		if (curr == beyond)
			break;
		assert(!IsDefined(*curr));
		++curr;
	}
	if (resLineStrings.empty())
		return {};
	if (resLineStrings.size() == 1)
		return std::unique_ptr<geos::geom::Geometry>( resLineStrings[0].release() );
	return std::unique_ptr<geos::geom::Geometry>(geos_factory()->createGeometryCollection(std::move(resLineStrings)).release() );
}

template <typename DmsPointType>
struct geos_create_linear_ring_helper_data
{
	std::vector<DmsPointType> helperRingPoints;
};

template <typename DmsPointType>
auto geos_create_linear_ring(const DmsPointType* begin, const DmsPointType* beyond, geos_create_linear_ring_helper_data<DmsPointType>& tmp)
-> std::unique_ptr<geos::geom::LinearRing>
{
	assert(begin != beyond);
	tmp.helperRingPoints.clear();
	if (beyond[-1] == begin[0])
		--beyond; // skip last point if it is the same as the first point, as the ring will be closed by the code below anyway
	tmp.helperRingPoints.reserve(beyond - begin);
	for (auto ptr = begin; ptr != beyond; ++ptr)
		tmp.helperRingPoints.emplace_back(*ptr);
	remove_adjacents_and_spikes(tmp.helperRingPoints);
	if (tmp.helperRingPoints.size() < 3)
		return {};
#if GEOS_VERSION_MAJOR == 3 && GEOS_VERSION_MINOR < 12
	auto sequence = geos_factory()->getCoordinateSequenceFactory()->create(tmp.helperRingPoints.size() + 1, 2);
	std::size_t i = 0;
	for (const auto& p : tmp.helperRingPoints)
		sequence->setAt(geos_Coordinate(p), i++);
	sequence->setAt(geos_Coordinate(tmp.helperRingPoints[0]), i); // close ring.
	auto result = geos_factory()->createLinearRing(std::move(sequence));
#else
	auto sequence = geos::geom::CoordinateSequence::XY(tmp.helperRingPoints.size() + 1);
	std::size_t i = 0;
	for (const auto& p : tmp.helperRingPoints)
		sequence[i++] = geos_Coordinate(p);
	sequence[i] = geos_Coordinate(tmp.helperRingPoints[0]); // close ring.


	auto result = geos_factory()->createLinearRing(sequence);
#endif
	MG_CHECK(result->isClosed());
	return result;
}

template <typename DmsPointType>
auto geos_create_polygons(SA_ConstReference<DmsPointType> polyRef, bool mustInsertInnerRings = true)
-> std::unique_ptr<geos::geom::Geometry>
{
	assert(mustInsertInnerRings);

	SA_ConstRingIterator<DmsPointType> ri(polyRef, 0), re(polyRef, -1);
	if (ri == re)
		return {};

	geos_create_linear_ring_helper_data<DmsPointType> tmpRingData;

	struct ring_info { std::unique_ptr<geos::geom::LinearRing> ring; bool isCW; };
	std::vector<ring_info> rings;
	std::size_t largestRing = 0;
	double largestArea = -1.0;

	for (; ri != re; ++ri)
	{
		auto helperRing = geos_create_linear_ring((*ri).begin(), (*ri).end(), tmpRingData);
		if (helperRing.get() == nullptr)
			continue;
		const auto* coords = helperRing->getCoordinatesRO();
		double ringArea = geos::algorithm::Area::ofRing(coords);
		if (ringArea > largestArea)
		{
			largestArea = ringArea;
			largestRing = rings.size();
		}
		rings.push_back({ std::move(helperRing), !geos::algorithm::Orientation::isCCW(coords) });
	}
	if (rings.empty())
		return {};

	// The ring with the largest area defines what "outer" means for THIS feature: a ring wound like it
	// opens the next polygon, a ring wound the other way is a hole of the polygon before it, or of the
	// first polygon when it comes before every shell. A hole lies inside a shell and is therefore
	// smaller than that shell, so the largest ring of a feature is always a shell, whichever way the
	// source winds its rings.
	// Deciding it in ABSOLUTE terms (outer iff clockwise) dropped the shell of a uniformly
	// counter-clockwise feature, which is what a source listing coordinates in latitude/longitude
	// order gives you (issue #1212). Taking the FIRST ring as the measure, as this reader did after
	// #1212 and as assign_multi_polygon on the boost side still does, made a small reversed loop at
	// the start of a ring the shell and the rest of that ring a hole in it. A simplified ring can
	// start that way (Grid2Poly gives such rings), and the repair of such a polygon, its outer ring
	// minus its holes, then left nothing (issue #1390).
	// normalize() below hands the caller clockwise shells, so a flipped input does not reach the
	// result. A feature whose rings are only PARTLY flipped is beyond any orientation rule; roles
	// derived from NESTING live in geos_polygons_by_nesting below, at a containment test per ring,
	// which is why fix_winding_order keeps them out of the readers.
	const bool outerOrientationCW = rings[largestRing].isCW;

	std::vector< std::unique_ptr<geos::geom::Polygon>> resPolygons;
	std::unique_ptr<geos::geom::LinearRing> currRing;
	std::vector< std::unique_ptr<geos::geom::LinearRing>> currInnerRings;

	for (auto& ringInfo : rings)
	{
		if (ringInfo.isCW == outerOrientationCW)
		{
			if (currRing)
			{
				resPolygons.emplace_back(geos_factory()->createPolygon(std::move(currRing), std::move(currInnerRings)));
				currInnerRings.clear();
			}
			currRing = std::move(ringInfo.ring);
		}
		else if (mustInsertInnerRings)
			currInnerRings.emplace_back(std::move(ringInfo.ring));
	}
	assert(currRing); // the largest ring is a shell
	resPolygons.emplace_back(geos_factory()->createPolygon(std::move(currRing), std::move(currInnerRings)));

	if (resPolygons.size() == 1)
	{
		auto r = std::move(resPolygons.front());
		r->normalize();
		return r;
	}

	auto r = geos_factory()->createMultiPolygon(std::move(resPolygons));
	r->normalize();
	return r;
}

// *****************************************************************************
//	nesting-based ring roles: geos_polygons_by_nesting (issue #302)
// *****************************************************************************

// Why this exists next to geos_create_polygons above.
//
// Both geos_create_polygons and assign_multi_polygon on the boost side decide which ring is a
// shell and which is a hole from the ring's ORIENTATION. That works while the source honours the
// convention, and it is exactly what breaks on the data in issue #302: when only some rings of a
// feature are flipped, a lake that turned clockwise reads as a new shell, and an island inside
// that lake reads as a hole of the wrong polygon. Reversing points afterwards cannot repair it,
// because by then the roles are already wrong. area() does not even flag it - a flipped lake
// makes the total too large, never negative.
//
// This reader derives the roles from geometric NESTING and only then applies the convention: a
// ring at even nesting depth is a shell, a ring at odd depth is a hole of the ring that contains
// it, and Polygon::orientRings() gives each assembled polygon the clockwise-shell /
// counter-clockwise-hole order. The input orientation is never consulted for the roles, so a
// uniformly flipped feature and a half-flipped one both come out right.

// GeoDMS documents clockwise outer rings and counter-clockwise holes, and area() is positive for
// exactly that order. GEOS uses the same sign convention - Area::ofRingSigned is positive for a
// clockwise ring - and since DMS_POINT_ROWCOL is not defined, geos_Coordinate and geos_write_point
// round-trip (x, y) unchanged. The geos set operations already depend on this mapping through
// cleanupPolygons -> Geometry::normalize(), which orients shells clockwise too.
constexpr bool GEOS_EXTERIOR_IS_CW = true;

struct geos_nesting_result
{
	std::unique_ptr<geos::geom::Geometry> geometry;

	bool hadWrongWinding   = false; // a ring's orientation disagreed with its nesting parity
	bool hadDegenerateRing = false; // a ring collapsed below 3 distinct points and was dropped
	bool isValid           = true;  // IsValidOp accepts the assembled geometry

	// GEOS validity deliberately ignores ring orientation, so isValid alone would pass a
	// mixed-winding feature; hadWrongWinding is the half that catches it.
	bool IsClean() const { return !hadWrongWinding && !hadDegenerateRing && isValid; }
};

#if GEOS_VERSION_MAJOR == 3 && GEOS_VERSION_MINOR < 12
// GEOS < 3.12 has no Polygon::orientRings(bool), so the rings have to be oriented BEFORE
// the polygon is assembled. Polygon::normalize(LinearRing*, bool) is private there, hence
// this local equivalent: reverse the ring's coordinates when its winding is not the one
// the caller asks for.
inline void geos_orient_ring(std::unique_ptr<geos::geom::LinearRing>& ring, bool wantCW)
{
	bool isCW = !geos::algorithm::Orientation::isCCW(ring->getCoordinatesRO());
	if (isCW == wantCW)
		return;
	auto seq = ring->getCoordinatesRO()->clone();
	geos::geom::CoordinateSequence::reverse(seq.get());
	ring = geos_factory()->createLinearRing(std::move(seq));
}
#endif

#if GEOS_VERSION_MAJOR == 3 && GEOS_VERSION_MINOR < 12
// GEOS 3.9 does not mark IndexedPointInAreaLocator with GEOS_DLL, so its constructor is not
// exported from geos.dll and the class cannot be used across that boundary at all. RayCrossingCounter
// IS exported, and is the very primitive that locator counts its crossings with; the difference is
// that it walks the ring on each query instead of indexing it once. The envelope pre-filter in
// geos_polygons_by_nesting keeps that scan off all but the genuinely nested candidates.
class geos_ring_locator
{
public:
	geos_ring_locator(const geos::geom::LinearRing& ring) : m_Coords(ring.getCoordinatesRO()) {}

	auto locate(const geos::geom::Coordinate* p) const -> geos::geom::Location
	{
		return geos::algorithm::RayCrossingCounter::locatePointInRing(*p, *m_Coords);
	}

private:
	const geos::geom::CoordinateSequence* m_Coords;
};
#else
using geos_ring_locator = geos::algorithm::locate::IndexedPointInAreaLocator;
#endif

// Is inner strictly inside the ring the locator was built on?
//
// One vertex is not enough: rings that touch their parent share vertices, and a shared vertex
// reports BOUNDARY, which says nothing about the ring as a whole. Walk until a vertex lands
// strictly inside or strictly outside.
inline bool geos_ring_is_inside(const geos::geom::LinearRing& inner
	, geos_ring_locator& outerLocator)
{
	const auto* coords = inner.getCoordinatesRO();
	for (std::size_t i = 0, n = coords->getSize(); i != n; ++i)
	{
#if GEOS_VERSION_MAJOR == 3 && GEOS_VERSION_MINOR < 12
		// GEOS < 3.12 has no CoordinateXY and no templated getAt; locate() takes a Coordinate*.
		auto loc = outerLocator.locate(&coords->getAt(i));
#else
		auto loc = outerLocator.locate(&coords->getAt<geos::geom::CoordinateXY>(i));
#endif
		if (loc == geos::geom::Location::INTERIOR)
			return true;
		if (loc == geos::geom::Location::EXTERIOR)
			return false;
	}
	return false; // every vertex on the boundary: the same ring twice, not a nesting
}

template <typename DmsPointType>
auto geos_polygons_by_nesting(SA_ConstReference<DmsPointType> polyRef
	, geos_create_linear_ring_helper_data<DmsPointType>& tmpRingData)
-> geos_nesting_result
{
	geos_nesting_result result;

	SA_ConstRingIterator<DmsPointType> ri(polyRef, 0), re(polyRef, -1);
	if (ri == re)
		return result;

	// 1. the rings, closed and with spikes and repeated points removed
	std::vector<std::unique_ptr<geos::geom::LinearRing>> rings;
	for (; ri != re; ++ri)
	{
		auto ring = geos_create_linear_ring((*ri).begin(), (*ri).end(), tmpRingData);
		if (!ring)
		{
			result.hadDegenerateRing = true;
			continue;
		}
		rings.emplace_back(std::move(ring));
	}
	auto nrRings = rings.size();
	if (!nrRings)
		return result;

	// 2. the signed area gives the current orientation; |area| orders parents before children
	std::vector<double> absArea(nrRings);
	std::vector<bool> isCW(nrRings);
	for (std::size_t r = 0; r != nrRings; ++r)
	{
		auto signedArea = geos::algorithm::Area::ofRingSigned(rings[r]->getCoordinatesRO());
		absArea[r] = std::abs(signedArea);
		isCW[r] = (signedArea > 0.0);
	}

	std::vector<std::size_t> order(nrRings);
	std::iota(order.begin(), order.end(), std::size_t(0));
	std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return absArea[a] > absArea[b]; });

	// 3. a ring's parent is the SMALLEST already-placed ring that contains it. Walking largest
	// first means every candidate parent is placed before any of its children, so scanning the
	// placed rings backwards - smallest first - finds the innermost container first.
	// The locators are lazy-loaded, so building one per ring costs nothing until it is queried.
	std::vector<std::size_t> parent(nrRings, std::size_t(-1));
	std::vector<UInt32> depth(nrRings, 0);
	std::vector<std::unique_ptr<geos_ring_locator>> locators(nrRings);

	for (std::size_t oi = 0; oi != nrRings; ++oi)
	{
		auto r = order[oi];
		const auto* rEnv = rings[r]->getEnvelopeInternal();

		for (std::size_t oj = oi; oj--; )
		{
			auto c = order[oj];
			if (!rings[c]->getEnvelopeInternal()->contains(*rEnv))
				continue;
			if (!locators[c])
				locators[c] = std::make_unique<geos_ring_locator>(*rings[c]);
			if (geos_ring_is_inside(*rings[r], *locators[c]))
			{
				parent[r] = c;
				depth[r] = depth[c] + 1;
				break;
			}
		}
	}

	// 4. even depth is a shell, odd depth a hole of the ring that contains it
	std::vector<std::vector<std::size_t>> holesOf(nrRings);
	std::vector<std::size_t> shells;
	for (std::size_t oi = 0; oi != nrRings; ++oi)
	{
		auto r = order[oi];
		bool isShell = ((depth[r] % 2) == 0);

		if (isCW[r] != (isShell == GEOS_EXTERIOR_IS_CW))
			result.hadWrongWinding = true;

		if (isShell)
			shells.emplace_back(r);
		else
			holesOf[parent[r]].emplace_back(r); // depth > 0, so parent is set
	}

	std::vector<std::unique_ptr<geos::geom::Polygon>> polygons;
	polygons.reserve(shells.size());
	for (auto r : shells)
	{
		std::vector<std::unique_ptr<geos::geom::LinearRing>> holes;
		holes.reserve(holesOf[r].size());
		for (auto h : holesOf[r])
			holes.emplace_back(std::move(rings[h]));

#if GEOS_VERSION_MAJOR == 3 && GEOS_VERSION_MINOR < 12
		// GEOS_EXTERIOR_IS_CW: shell clockwise, holes counter-clockwise.
		geos_orient_ring(rings[r], true);
		for (auto& hole : holes)
			geos_orient_ring(hole, false);
		auto poly = geos_factory()->createPolygon(std::move(rings[r]), std::move(holes));
#else
		auto poly = geos_factory()->createPolygon(std::move(rings[r]), std::move(holes));
		poly->orientRings(GEOS_EXTERIOR_IS_CW);
#endif
		polygons.emplace_back(std::move(poly));
	}

	if (polygons.empty())
		return result;

	result.geometry = (polygons.size() == 1)
		? std::unique_ptr<geos::geom::Geometry>(std::move(polygons.front()))
		: std::unique_ptr<geos::geom::Geometry>(geos_factory()->createMultiPolygon(std::move(polygons)));

	geos::operation::valid::IsValidOp validator(result.geometry.get());
	result.isValid = validator.isValid();

	return result;
}



template <dms_sequence E>
void geos_write_point(E&& ref, const geos::geom::Coordinate& c)
{
	ref.emplace_back(MG_DEBUG_ALLOCATOR_FIRST("geos_write_point") shp2dms_order(c.x, c.y));

}

inline bool geos_can_write_lr(const geos::geom::LinearRing* lr)
{
	assert(lr);
	const auto* coords = lr->getCoordinatesRO();
	assert(coords);
	auto s = coords->getSize();
	if (s <= 3)
		return false;

	return true;
}

template <dms_sequence E>
auto geos_write_lr(E&& ref, const geos::geom::LinearRing* lr) -> std::optional<geos::geom::Coordinate>
{
	assert(lr);
	const auto* coords = lr->getCoordinatesRO();
	assert(coords);
	auto s = coords->getSize();
	if (s <= 3)
		return {};

	MG_CHECK(coords->getAt(0) == coords->getAt(s - 1));
	for (SizeT i = 0; i != s; ++i)
		geos_write_point(ref, coords->getAt(i));
	return coords->getAt(0);
}

template <dms_sequence E>
void geos_write_back(E&& ref, const geos::geom::LinearRing* lr)
{
	assert(lr);
	geos_write_point(ref, lr->getCoordinatesRO()->back());
}

inline bool geos_can_write_polygon_with_holes(const geos::geom::Polygon* poly)
{
	assert(poly);
	return geos_can_write_lr(poly->getExteriorRing());
}

template <dms_sequence E>
auto geos_write_polygon_with_holes(E&& ref, const geos::geom::Polygon* poly)  -> std::optional<geos::geom::Coordinate>
{
	assert(poly);
	auto outerBackTrackPoint = geos_write_lr(ref, poly->getExteriorRing());
	if (!outerBackTrackPoint)
		return {};

	std::vector<geos::geom::Coordinate> backTrackPoints;
	SizeT irCount = poly->getNumInteriorRing();
	for (SizeT ir = 0; ir != irCount; ++ir)
	{
		auto backTrackPoint = geos_write_lr(ref, poly->getInteriorRingN(ir));
		if (backTrackPoint)
			backTrackPoints.emplace_back(*backTrackPoint);
	}

	if (!backTrackPoints.empty())
	{
		backTrackPoints.pop_back();
		while (!backTrackPoints.empty())
		{
			geos_write_point(ref, backTrackPoints.back());
			backTrackPoints.pop_back();
		}
		geos_write_point(ref, *outerBackTrackPoint);
	}
	return outerBackTrackPoint;
}

template <dms_sequence E>
void geos_assign_polygon_with_holes(E&& ref, const geos::geom::Polygon* poly)
{
	SizeT count = poly->getExteriorRing()->getNumPoints();
	assert(count);
	for (auto irCount = poly->getNumInteriorRing(); irCount;)
		count += poly->getInteriorRingN(--irCount)->getCoordinatesRO()->getSize() + 1;

	ref.clear();
	ref.reserve(count MG_DEBUG_ALLOCATOR_SRC("geos_assign_polygon_with_holes"));

	geos_write_polygon_with_holes(std::forward<E>(ref), poly);
	assert(ref.size() == count);
}

template <dms_sequence E>
auto geos_write_mp(E&& ref, const geos::geom::MultiPolygon* mp) -> std::optional<geos::geom::Coordinate>
{
	assert(mp);
	if (mp->isEmpty())
		return {};

	SizeT polygonCount = mp->getNumGeometries();
	assert(polygonCount != 0); // follows from poly.size()

	std::optional<geos::geom::Coordinate> firstBackTrackPoint;
	std::vector<geos::geom::Coordinate> backTrackPoints;

	for (SizeT i = 0; i != polygonCount; ++i)
	{
		const auto* poly = debug_cast<const geos::geom::Polygon*>(mp->getGeometryN(i));
		auto backTrackPoint = geos_write_polygon_with_holes(ref, poly);
		if (backTrackPoint)
		{
			if (!firstBackTrackPoint)
				firstBackTrackPoint = *backTrackPoint;
			backTrackPoints.emplace_back(*backTrackPoint);
		}
	}
	if (!backTrackPoints.empty())
	{ 
		backTrackPoints.pop_back();
		while (!backTrackPoints.empty())
		{
			geos_write_point(ref, backTrackPoints.back());
			backTrackPoints.pop_back();
		}
	}
	return firstBackTrackPoint;
}

template <dms_sequence E>
void geos_assign_mp(E&& ref, const geos::geom::MultiPolygon* mp)
{
	assert(mp);
	ref.clear();

	if (mp->isEmpty())
		return;

	SizeT polygonCount = mp->getNumGeometries();
	assert(polygonCount != 0); // follows from poly.size()
	SizeT count = polygonCount - 1;

	for (SizeT i = 0; i != polygonCount; ++i)
	{
		const auto* poly = mp->getGeometryN(i);
		auto nrOuterPoints = poly->getExteriorRing()->getNumPoints();
		if (nrOuterPoints > 3)
		{
			count += nrOuterPoints;
			for (SizeT ir = 0, irCount = poly->getNumInteriorRing(); ir != irCount; ++ir)
			{
				auto nrInnerPoints = poly->getInteriorRingN(ir)->getNumPoints();
				if (nrInnerPoints > 3)
					count += nrInnerPoints + 1;
			}
		}
	}

	ref.reserve(count MG_DEBUG_ALLOCATOR_SRC("geos_assign_mp"));
	geos_write_mp(std::move(ref), mp);
}

inline void cleanupPolygons(std::unique_ptr<geos::geom::Geometry>& r)
{
	if (!r)
		return;
	r->normalize();
}

template <typename E>
auto geos_write_geometry(E&& ref, const geos::geom::Geometry* geometry) -> std::optional<geos::geom::Coordinate>
{
	if (!geometry || geometry->isEmpty())
		return {};

	if (auto mp = dynamic_cast<const geos::geom::MultiPolygon*>(geometry))
		return geos_write_mp(std::forward<E>(ref), mp);

	if (auto gc = dynamic_cast<const geos::geom::GeometryCollection*>(geometry))
	{
		std::vector<geos::geom::Coordinate> backTrackPoints;

		std::optional<geos::geom::Coordinate> firstBackTrackPoint;
		for (SizeT i = 0, n = gc->getNumGeometries(); i != n; ++i)
		{
			auto backTrackPoint = geos_write_geometry(std::forward<E>(ref), gc->getGeometryN(i));
			if (backTrackPoint)
			{
				if (!firstBackTrackPoint)
					firstBackTrackPoint = *backTrackPoint;
				backTrackPoints.emplace_back(*backTrackPoint);
			}
		}
		if (!backTrackPoints.empty())
		{
			backTrackPoints.pop_back();
			while (!backTrackPoints.empty())
			{
				geos_write_point(std::forward<E>(ref), backTrackPoints.back());
				backTrackPoints.pop_back();
			}
		}
		return firstBackTrackPoint;
	}

	if (auto poly = dynamic_cast<const geos::geom::Point*>(geometry))
		return {};

	if (auto poly = dynamic_cast<const geos::geom::Polygon*>(geometry))
		return geos_write_polygon_with_holes(std::forward<E>(ref), poly);

	if (auto lr = dynamic_cast<const geos::geom::LinearRing*>(geometry))
		return geos_write_lr(std::forward<E>(ref), lr);

	if (auto lr = dynamic_cast<const geos::geom::LineString*>(geometry))
		return {};

	throwDmsErrF("geos_write_geometry: unsupported geometry type: {}", geometry->toText().c_str());
}

template <typename E>
void geos_assign_geometry(E&& ref, const geos::geom::Geometry* geometry)
{
	ref.clear();
	if (!geometry || geometry->isEmpty())
		return;

	if (auto mp = dynamic_cast<const geos::geom::MultiPolygon*>(geometry))
	{
		geos_assign_mp(std::forward<E>(ref), mp);
		return;
	}
	if (auto poly = dynamic_cast<const geos::geom::Polygon*>(geometry))
	{
		geos_assign_polygon_with_holes(std::forward<E>(ref), poly);
		return;
	}
	geos_write_geometry(std::forward<E>(ref), geometry);
}

template <typename E>
bool geos_write_multi_linestring(E&& ref, const geos::geom::Geometry* geometry, bool wroteSomething)
{
	if (!geometry || geometry->isEmpty())
		return {};

	if (auto mp = dynamic_cast<const geos::geom::MultiPolygon*>(geometry))
		return wroteSomething;

	if (auto poly = dynamic_cast<const geos::geom::Point*>(geometry))
		return wroteSomething;

	if (auto poly = dynamic_cast<const geos::geom::Polygon*>(geometry))
		return wroteSomething;

	if (auto lr = dynamic_cast<const geos::geom::LinearRing*>(geometry))
		return wroteSomething;

	if (auto gc = dynamic_cast<const geos::geom::GeometryCollection*>(geometry))
	{
		for (SizeT i = 0, n = gc->getNumGeometries(); i != n; ++i)
		{
			wroteSomething = geos_write_multi_linestring(std::forward<E>(ref), gc->getGeometryN(i), wroteSomething);
		}
		return wroteSomething;
	}

	if (auto lr = dynamic_cast<const geos::geom::LineString*>(geometry))
	{
		auto nrPoints = lr->getNumPoints();
		if (nrPoints < 2)
			return wroteSomething;

		if (wroteSomething)
			ref.emplace_back(MG_DEBUG_ALLOCATOR_FIRST("geos_write_multi_linestring") Undefined()); // write a separator

		const auto* coords = lr->getCoordinatesRO();
		for (SizeT i = 0; i != nrPoints; ++i)
			geos_write_point(ref, coords->getAt(i));

		return true;
	}

	throwDmsErrF("geos_write_multi_linestring: unsupported geometry type: {}", geometry->toText().c_str());
}

template <typename E>
void geos_assign_multi_linestring(E && ref, const geos::geom::Geometry * geometry)
{
	geos_write_multi_linestring(std::forward<E>(ref), geometry, false);
}

inline auto geos_split_count_mp(const geos::geom::MultiPolygon* mp) -> SizeT
{
	SizeT result = 0;
	for (SizeT i = 0, np = mp->getNumGeometries(); i != np; ++i)
		if (geos_can_write_polygon_with_holes(mp->getGeometryN(i)))
			++result;

	return result;
}

template <typename RI>
auto geos_split_write_mp(RI resIter, const geos::geom::MultiPolygon* mp) -> RI
{
	for (SizeT i = 0, np = mp->getNumGeometries(); i != np; ++i)
		if(auto backTrackPtr = geos_write_polygon_with_holes(*resIter, mp->getGeometryN(i)))
			++resIter;

	return resIter;
}

inline auto geos_split_count_geometry(const geos::geom::Geometry* geometry) -> SizeT
{
	if (!geometry || geometry->isEmpty())
		return 0;

	if (auto mp = dynamic_cast<const geos::geom::MultiPolygon*>(geometry))
		return geos_split_count_mp(mp);

	if (auto poly = dynamic_cast<const geos::geom::Polygon*>(geometry))
		return 1;
	if (auto gc = dynamic_cast<const geos::geom::GeometryCollection*>(geometry))
	{
		SizeT result = 0;
		for (SizeT i = 0, n = gc->getNumGeometries(); i != n; ++i)
			result += geos_split_count_geometry(gc->getGeometryN(i));

		return result;
	}
	if (auto poly = dynamic_cast<const geos::geom::LinearRing*>(geometry))
		if (geos_can_write_lr(poly))
			return 1;

	return 0;
}

template <typename RI>
auto geos_split_write_geometry(RI resIter, const geos::geom::Geometry* geometry) -> RI
{
	if (!geometry || geometry->isEmpty())
		return resIter;

	if (auto mp = dynamic_cast<const geos::geom::MultiPolygon*>(geometry))
		return geos_split_write_mp(resIter, mp);

	if (auto poly = dynamic_cast<const geos::geom::Polygon*>(geometry))
	{
		geos_write_polygon_with_holes(*resIter, poly);
		return ++resIter;
	}
	if (auto gc = dynamic_cast<const geos::geom::GeometryCollection*>(geometry))
	{
		for (SizeT i = 0, n = gc->getNumGeometries(); i != n; ++i)
			resIter = geos_split_write_geometry(resIter, gc->getGeometryN(i));

		return resIter;
	}
	if (auto poly = dynamic_cast<const geos::geom::LinearRing*>(geometry))
	{
		auto backTrackPoint = geos_write_lr(*resIter, poly);
		if (backTrackPoint)
			return ++resIter;
	}
	if (auto gc = dynamic_cast<const geos::geom::LineString*>(geometry))
		return resIter;

	if (auto gc = dynamic_cast<const geos::geom::Point*>(geometry))
		return resIter;

	if (geometry)
		reportF(SeverityTypeID::ST_Warning, "geos_split_write_geometry: unsupported geometry type: {}", geometry->toText().c_str());

	return resIter;
}

template <typename RI>
auto geos_split_assign_geometry(RI resIter, const geos::geom::Geometry* geometry) -> RI
{
	return geos_split_write_geometry(resIter, geometry);
}

struct geos_intersection_base {
	auto operator ()(const geos::geom::Geometry* a, const geos::geom::Geometry* b) const -> std::unique_ptr<geos::geom::Geometry>
	{
		if (!a)
			return {};
		if (!b)
			return {};

		auto r = a->intersection(b);
		cleanupPolygons(r);
		return r;
	}
};

struct geos_union_base {
	auto operator ()(const geos::geom::Geometry* a, const geos::geom::Geometry* b) const -> std::unique_ptr<geos::geom::Geometry>
	{
		if (!a)
		{
			if (!b)
				return {};
			else
				return b->clone();
		}
		if (!b)
			return a->clone();
		auto  r = a->Union(b);
		cleanupPolygons(r);
		return r;
	}
};

struct geos_difference_base {
	auto operator ()(const geos::geom::Geometry* a, const geos::geom::Geometry* b) const -> std::unique_ptr<geos::geom::Geometry>
	{
		if (!a)
			return {};
		if (!b)
			return a->clone();
		auto r = a->difference(b);
		cleanupPolygons(r);
		return r;
	}
};

struct geos_sym_difference_base {
	auto operator ()(const geos::geom::Geometry* a, const geos::geom::Geometry* b) const -> std::unique_ptr<geos::geom::Geometry>
	{
		if (!a)
		{
			if (!b)
				return {};
			else
				return b->clone();
		}
		if (!b)
			return a->clone();

		auto r = a->symDifference(b);
		cleanupPolygons(r);
		return r;
	}
};

// *****************************************************************************
//	repairing an invalid polygon (issue #1390)
// *****************************************************************************

// A polygon that GEOS finds invalid is repaired by the structure method, the one that
// GEOSMakeValidWithParams calls GEOS_MAKE_VALID_STRUCTURE: every outer ring is repaired as a
// shell, every inner ring as a hole, and the holes are subtracted from the shells. So the repair
// never covers more than the outer rings do and never keeps what a hole takes out, whatever is
// wrong with the rings.
//
// The linework method, geos::operation::valid::MakeValid, lacks that property, which is why it is
// not used. It nodes all rings into one set of lines and rebuilds the faces from that set, each
// face in or out by how deep it is nested. A stretch that a ring runs along twice, once each way,
// cancels out in the polygon but becomes a single line of that set, and where such a line closes
// off an area, the linework repair fills it (#1390). testcases/oper_geos_repair_bridge_ring.dms
// shows it with a hole of eight points.

#if GEOS_VERSION_MAJOR == 3 && GEOS_VERSION_MINOR < 10

// GEOS before 3.10, the one that the GLOBIO flavour links, has no GeometryFixer. This is the
// polygon part of it, made of the operations that GEOS 3.9 has. A ring is repaired by buffer(0) in
// both orientations and the union of the two, because buffer(0) keeps only the lobes of a
// self-crossing ring that run the way the ring as a whole runs.
inline auto geos_fix_ring(const geos::geom::LinearRing* ring) -> std::unique_ptr<geos::geom::Geometry>
{
	std::unique_ptr<geos::geom::Polygon> poly(geos_factory()->createPolygon(*ring, {}));
	auto forward  = poly->buffer(0);
	auto backward = poly->reverse()->buffer(0);
	return forward->Union(backward.get());
}

inline auto geos_fix_polygon_structure(const geos::geom::Polygon* poly) -> std::unique_ptr<geos::geom::Geometry>
{
	auto result = geos_fix_ring(poly->getExteriorRing());
	if (result->isEmpty())
		return result;

	std::unique_ptr<geos::geom::Geometry> holes;
	for (std::size_t i = 0, n = poly->getNumInteriorRing(); i != n; ++i)
	{
		auto hole = geos_fix_ring(poly->getInteriorRingN(i));
		holes = holes ? holes->Union(hole.get()) : std::move(hole);
	}
	if (holes && !holes->isEmpty())
		result = result->difference(holes.get());
	return result;
}

inline auto geos_fix_structure(const geos::geom::Geometry* input) -> std::unique_ptr<geos::geom::Geometry>
{
	std::unique_ptr<geos::geom::Geometry> result;
	for (std::size_t i = 0, n = input->getNumGeometries(); i != n; ++i)
	{
		// the operators that repair take polygons; anything else in a collection has no area to keep
		auto poly = dynamic_cast<const geos::geom::Polygon*>(input->getGeometryN(i));
		if (!poly)
			continue;
		auto part = geos_fix_polygon_structure(poly);
		result = result ? result->Union(part.get()) : std::move(part);
	}
	if (!result)
		return geos_factory()->createMultiPolygon();
	return result;
}

#else

inline auto geos_fix_structure(const geos::geom::Geometry* input) -> std::unique_ptr<geos::geom::Geometry>
{
	return geos::geom::util::GeometryFixer::fix(input);
}

#endif

// Repairs an invalid polygon, with a warning that says what GEOS found wrong and where. The
// repair is valid by construction; should it not be, the operation stops with an error rather
// than go on with a shape that nothing guarantees.
inline auto clean_geos_geometry(const geos::geom::Geometry* input) -> std::unique_ptr<geos::geom::Geometry>
{
	assert(input);
	geos::operation::valid::IsValidOp inputValidator(input);
	if (!inputValidator.isValid())
		if (auto* err = inputValidator.getValidationError())
		{
			auto coord = err->getCoordinate();
			reportF(SeverityTypeID::ST_Warning, "GEOS repairs an invalid polygon: \"{}\" at ({:f}, {:f})."
				, err->getMessage(), coord.x, coord.y);
		}

	auto output = geos_fix_structure(input);

	geos::operation::valid::IsValidOp outputValidator(output.get());
	if (!outputValidator.isValid())
	{
		auto* err = outputValidator.getValidationError();
		if (!err)
			throwDmsErrF("GEOS could not repair an invalid polygon: the repaired polygon is still invalid.");
		auto coord = err->getCoordinate();
		throwDmsErrF("GEOS could not repair an invalid polygon: the repaired polygon still has \"{}\" at ({:f}, {:f})."
			, err->getMessage(), coord.x, coord.y);
	}
	return output;
}

template <typename POper>
struct geos_operator_wrapper
{
	auto operator()(const geos::geom::Geometry* a, const geos::geom::Geometry* b) const->std::unique_ptr<geos::geom::Geometry>
	{
		return (*this)(a, b, false, false);
	}

	// aIsValid or bIsValid: the caller has validated that operand, and cleaned it if need be, once for many elements;
	// a parameter operand was validated, and repaired and warned about, for every element of the other (GEO-A36)
	auto operator()(const geos::geom::Geometry* a, const geos::geom::Geometry* b, bool aIsValid, bool bIsValid) const->std::unique_ptr<geos::geom::Geometry>
	{
		std::unique_ptr<geos::geom::Geometry> result;
		if (aIsValid || !a || a->isValid())
			if (bIsValid || !b || b->isValid())
				result = m_BinOper(a, b);
			else
			{
				auto bClean = clean_geos_geometry(b);
				result = m_BinOper(a, bClean.get());
			}
		else
		{
			auto aClean = clean_geos_geometry(a);
			if (bIsValid || !b || b->isValid())
				result = m_BinOper(aClean.get(), b);
			else
			{
				auto bClean = clean_geos_geometry(b);
				result = m_BinOper(aClean.get(), bClean.get());
			}
		}
		if (result && !result->isValid())
			result = clean_geos_geometry(result.get());
		return result;
	}

	[[no_unique_address]] POper m_BinOper = {};
};

using geos_intersection = geos_operator_wrapper< geos_intersection_base>;
using geos_union        = geos_operator_wrapper< geos_union_base>;
using geos_difference = geos_operator_wrapper< geos_difference_base >;
using geos_sym_difference = geos_operator_wrapper< geos_sym_difference_base >;


// An element of the fold of geos_polygon, geos_union_polygon and their split_ variants. isValidated
// says that the geometry is known to be valid: geos_union checks and repairs its operands and its
// result, so the union of two elements always is. A geometry that never met another one, the only
// one of its result row, is checked and repaired by validate_geos_fold_result before it is stored (#1406).
struct geos_fold_operand
{
	std::unique_ptr<geos::geom::Geometry> geometry;
	bool isValidated = false;
};

struct union_geos_multi_polygon
{
	void operator()(geos_fold_operand& lhs, geos_fold_operand&& rhs) const
	{
		if (!lhs.geometry)
			lhs = std::move(rhs);
		else if (rhs.geometry)
		{
			lhs.geometry = union_operator(lhs.geometry.get(), rhs.geometry.get(), lhs.isValidated, rhs.isValidated);
			lhs.isValidated = true;
		}
	}
	geos_union union_operator;
};

template <typename E>
void dms_assign(geos_fold_operand& lhs, E&& ref)
{
	lhs.geometry = geos_create_polygons(std::forward<E>(ref));
	lhs.isValidated = false;
}

inline void validate_geos_fold_result(geos_fold_operand& operand)
{
	if (operand.isValidated)
		return;
	if (operand.geometry && !operand.geometry->isValid())
		operand.geometry = clean_geos_geometry(operand.geometry.get());
	operand.isValidated = true;
}


#endif //!defined(DMS_GEO_GEOS_TRAITS_H)
