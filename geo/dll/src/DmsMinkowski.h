// Copyright (C) 1998-2026 Object Vision B.V.
// License: GNU GPL 3
/////////////////////////////////////////////

#if defined(_MSC_VER)
#pragma once
#endif

#if !defined(__GEO_DMS_MINKOWSKI_H)
#define __GEO_DMS_MINKOWSKI_H

/*
 *  dms_minkowski_sum, dms_minkowski_difference and the buffers of the dms_ family on the lattice of
 *  the dms_ sweep (issues #1301, #1302 and #1344): per element one clean of a polygon, then one
 *  noding and one sweep, or for a convex result none at all.
 */

// ==== The pieces ========================================================================
//
// For an element P (on the lattice, cleaned, its rings simple) and a CONVEX kernel K that
// contains the origin:
//
//     P (+) K  =  P  U  { e (+) conv(0, S(n_e)) : e an edge of P }  U  { v (+) conv(0, arc_v) : v a convex corner }
//
// with n_e the outward normal of edge e, S(n) the support set of K in direction n (the vertex of
// K that lies furthest in that direction, or the edge of K parallel to e), and arc_v the vertices
// of K whose normal cones lie between the normals of the two edges at v.
//
// Each piece lies within P (+) K, since K is convex and contains the origin. Conversely, a point
// x of P (+) K outside P is x = q + t k with q the point of P where the shrinking copy x - tK last
// touches it, t <= 1, and K's outward normal at k equal to P's at q: an edge normal when q is on
// an edge, so x lies in that edge's piece; a normal from the cone of a convex corner when q is
// one, so x lies in its fan. A reflex corner cannot be that point unless the support of both its
// edges is the same vertex of K, and then x lies in either edge's piece.
//
// Every piece is a simple counter-clockwise polygon, so the number of pieces covering a point is
// the winding number of the sum of their boundaries: never negative, and positive exactly on the
// union. That is the membership rule DmsOverlayEngine::ThresholdBag sweeps with. The sum of those
// boundaries, once the sides that adjacent pieces share have cancelled, is the raw offset curve
// of GEOS and Clipper: every edge shifted by its support, an arc of K at every convex corner, and
// the way back through the vertex at every reflex one. That curve is what goes into the sweep
// (dms_append_offset_curve); the cancelled sides never do.
//
// Why not the convolution cycle of Guibas, Ramshaw and Stolfi, with backward arcs at the reflex
// vertices and the positive-winding rule, as #1301 first proposed: its winding number at x is the
// Euler characteristic of P n (x - K), which is zero when x - K holds a whole hole of P together
// with a loop of material round it. A hole smaller than the kernel would come back in the sum
// (Baram et al. 2015 fill such holes first). The pieces need no such step: a hole that the kernel
// covers is covered by the pieces of its own edges.
//
// A kernel that does not contain the origin is shifted by one of its lattice points c:
// P (+) K = (P + c) (+) (K - c).
//
// Only convex kernels: the four convex named variants (4HV, 4D, 8D, 16D) and a convex kernel
// polygon. The star-shaped XHV and XD, used by no configuration outside the regression tests of
// their bp_ operators, are refused, as is a kernel polygon that is not convex (#1301).
//
// ==== Erosion ===========================================================================
//
// dms_minkowski_difference keeps what the other backends keep, A n { x : x + K in A }, which they
// compute as A \ ((box \ A) (+) -K). With c a lattice point of K and K' = K - c,
// { x : x + K in A } = (A - c) eroded by K', and the complement of A - c grown by -K' is that
// complement together with the pieces of its boundary: A's rings in their stored orientation,
// which is the complement's on their left. The box contributes nothing near A. So the result is
// where   1_A + [c != 0] 1_{A - c} - (number of pieces)   reaches 1 + [c != 0].
//
// ==== Buffer ============================================================================
//
// dms_buffer_multi_polygon places its points the way GEOS does, so that switching a configuration
// between geos_buffer_multi_polygon and dms_buffer_multi_polygon with the same arguments gives
// comparable results: every edge is shifted by exactly the distance along its unit normal, and a
// convex corner gets an arc of round(turn / quantum) equal steps, the quantum being a quarter turn
// divided by the third argument, GEOS's quadrant segments, of which GEOS takes 0 as 1.
// The pieces are then the rectangles of the edges and the fans of the corners, and the same
// argument, with the disc and the nearest point, makes their union the buffer. A negative
// distance erodes, through the complement as above.
//
// ==== Points and arcs ===================================================================
//
// The buffer of a line is that same union for a polygon without area: the closed walk along the line
// and back (#1344). On the way out the pieces of its edges lie on the right of the line, on the way
// back on the left; a corner gets its fan on the outside, once, because it is convex in one of the
// two directions; and at either end the walk turns by half a turn, a convex corner whose fan is the
// round cap, as is a point where the line itself turns back. The winding number of the walk's offset
// curve is then the number of pieces that cover a point, since the walk itself encloses nothing, and
// the sweep dissolves what is covered more than once, where a line crosses itself or another line
// of the same arc: every line of an arc goes into one bag. A closed line has no ends, and gets no
// caps: out and back are two closed walks, as in GEOS.
//
// The buffer of a multipoint is the union of the circle polygons of its points, one bag as well.
//
// ==== The lattice =======================================================================
//
// Every element is framed on its own extent grown by the kernel's reach (DmsFrameFor), the frame
// the dms_ binary operators also derive per element pair, and cleaned (the single-ring shortcut,
// or the sweep). The kernel is snapped to the same lattice, and for a kernel the convex hull of
// the snapped vertices is taken, so that snapping cannot make it non-convex. Every vertex of every
// piece is then a lattice point, and the sweep's snap rounding is the only tolerance, as for the
// rest of the family.

#include "DMS_Traits.h"
#include "minkowski.h"
#include "ParallelTiles.h"
#include "ThreadScratch.h"

#include <atomic>
#include <numbers>

namespace dms_overlay
{

inline GPoint Add(const GPoint& a, const GPoint& b) { return MakeGPoint(a.X() + b.X(), a.Y() + b.Y()); }
inline GPoint Origin() { return MakeGPoint(0, 0); }

// The convex hull of lattice points, counter-clockwise, without collinear vertices; one point when
// they are all equal, the two extremes when they are all collinear. pts is sorted and made unique.
inline void LatticeHull(std::vector<GPoint>& pts, std::vector<GPoint>& hull)
{
	SortUnique(pts);
	hull.clear();
	if (pts.size() <= 2)
	{
		hull.assign(pts.begin(), pts.end());
		return;
	}
	hull.resize(2 * pts.size());
	SizeT k = 0;
	for (SizeT i = 0; i != pts.size(); ++i) // lower hull
	{
		while (k >= 2 && Orient(hull[k - 2], hull[k - 1], pts[i]) <= 0)
			--k;
		hull[k++] = pts[i];
	}
	for (SizeT i = pts.size() - 1, lower = k + 1; i != 0; --i) // upper hull
	{
		while (k >= lower && Orient(hull[k - 2], hull[k - 1], pts[i - 1]) <= 0)
			--k;
		hull[k++] = pts[i - 1];
	}
	hull.resize(k - 1); // the last point repeats the first
}

// *****************************************************************************
//	the kernel on the lattice
// *****************************************************************************

// A convex kernel on the lattice of one frame, as the pieces want it: K - c, counter-clockwise,
// starting at its lowest vertex (least y, then least x) so that its edge directions are in the
// angular order of AngleLess; and c, a lattice point of K, the origin itself when K contains it.
// A kernel that snapped to a segment has two vertices and two opposite directions, one that
// snapped to a point has one vertex and none; the pieces below handle both.
struct DmsLatticeKernel
{
	std::vector<GPoint> k;   // the vertices of K - c
	std::vector<GPoint> dir; // dir[j] = k[j + 1] - k[j], cyclically; empty for a single point
	GPoint c = Origin();

	SizeT size() const { return k.size(); }

	// A closed ring in world units, reflected through the origin when `reflect`, snapped to the
	// lattice of `cell` with llround, which keeps a symmetric kernel symmetric.
	void Build(const MinkowskiRing& ring, Float64 cell, bool reflect, std::vector<GPoint>& scratch)
	{
		scratch.clear();
		for (SizeT i = 0, n = ring.size() ? ring.size() - 1 : 0; i != n; ++i) // the closing point repeats the first
		{
			Float64 x = ring[i].X() / cell, y = ring[i].Y() / cell;
			if (reflect)
			{
				x = -x;
				y = -y;
			}
			scratch.push_back(MakeGPoint(std::llround(x), std::llround(y)));
		}
		LatticeHull(scratch, k);
		MG_CHECK2(!k.empty(), "dms minkowski: an empty kernel");

		SizeT m = k.size();
		GPoint o = Origin();
		bool containsOrigin = true;
		if (m == 1)
			containsOrigin = k[0] == o;
		else if (m == 2)
			containsOrigin = Orient(k[0], k[1], o) == 0 && !LexLess(o, k[0]) && !LexLess(k[1], o); // k[0] < k[1] after the sort
		else
			for (SizeT j = 0; j != m && containsOrigin; ++j)
				containsOrigin = Orient(k[j], k[j + 1 == m ? 0 : j + 1], o) >= 0;
		c = containsOrigin ? o : k[0];
		for (auto& p : k)
			p = MakeGPoint(p.X() - c.X(), p.Y() - c.Y());

		std::rotate(k.begin(), std::min_element(k.begin(), k.end(), [](const GPoint& a, const GPoint& b)
			{
				return a.Y() < b.Y() || (a.Y() == b.Y() && a.X() < b.X());
			}), k.end());
		dir.clear();
		if (m >= 2)
			for (SizeT j = 0; j != m; ++j)
			{
				const GPoint& a = k[j];
				const GPoint& b = k[j + 1 == m ? 0 : j + 1];
				dir.push_back(MakeGPoint(b.X() - a.X(), b.Y() - a.Y()));
			}
	}
};

// The support of a polygon kernel: for an edge of direction d, whose outward normal is d turned
// clockwise, the vertex of K furthest along that normal is k[s] with dir[s - 1] <= d < dir[s] in
// angular order, both rotated by the same quarter turn. When d runs along dir[s - 1] the support
// is the whole edge k[s - 1] .. k[s]: first and last differ, and the piece of the element's edge
// is a trapezoid.
struct DmsPolygonSupport
{
	const DmsLatticeKernel* m_K = nullptr;

	struct Edge
	{
		GPoint first, last;
		UInt32 iFirst = 0, iLast = 0;
	};

	Edge OfEdge(Int64 dx, Int64 dy) const
	{
		const auto& K = *m_K;
		SizeT m = K.size();
		if (m == 1)
			return Edge{ K.k[0], K.k[0], 0, 0 };
		auto it = std::upper_bound(K.dir.begin(), K.dir.end(), MakeGPoint(dx, dy), [](const GPoint& d, const GPoint& e)
			{
				return AngleLess(d.X(), d.Y(), e.X(), e.Y());
			});
		SizeT u = it - K.dir.begin(); // the number of directions at or before d
		SizeT s = u % m, f = s;
		if (u && !AngleLess(K.dir[u - 1].X(), K.dir[u - 1].Y(), dx, dy))
			f = (s + m - 1) % m; // d runs along an edge of K
		return Edge{ K.k[f], K.k[s], UInt32(f), UInt32(s) };
	}

	// The vertices of K from the support of the incoming edge to that of the outgoing one, for a
	// convex corner, where the normal turns counter-clockwise by less than half a turn. Empty when
	// both supports are the same vertex.
	void FanChain(const Edge& in, const Edge& out, std::vector<GPoint>& chain) const
	{
		chain.clear();
		const auto& K = *m_K;
		SizeT m = K.size();
		SizeT steps = (out.iFirst + m - in.iLast) % m;
		if (!steps)
			return;
		for (SizeT s = 0; s <= steps; ++s)
			chain.push_back(K.k[(in.iLast + s) % m]);
	}
};

// The support of a buffer, GEOS's placement: an edge is shifted by the distance along its unit
// outward normal, and a convex corner gets round(turn / quantum) equal steps of the circle between
// the two normals, the quantum being a quarter turn divided by the quadrant segments, where 0
// segments count as 1 (OffsetSegmentGenerator). Every point is snapped to the lattice; a point that
// snapping would put out of angular order is left out, so that every fan stays a simple
// counter-clockwise polygon.
struct DmsRoundSupport
{
	DmsRoundSupport(Float64 radiusInCells, UInt8 quadrantSegments)
		: m_Radius(radiusInCells)
		, m_QuadrantSegments(quadrantSegments ? quadrantSegments : 1)
		, m_Quantum((std::numbers::pi / 2.0) / m_QuadrantSegments)
	{}

	struct Edge
	{
		GPoint  first, last; // the same point: a buffer's support is never an edge
		Float64 angle = 0;   // of the outward normal
	};

	Edge OfEdge(Int64 dx, Int64 dy) const
	{
		Float64 len = std::hypot(Float64(dx), Float64(dy));
		Float64 nx = Float64(dy) / len, ny = -Float64(dx) / len; // the edge turned clockwise: outward
		GPoint s = MakeGPoint(std::llround(m_Radius * nx), std::llround(m_Radius * ny));
		if (CrossSign(dx, dy, s.X(), s.Y()) >= 0)
			s = Origin(); // a distance below the lattice's resolution: this edge gets no piece
		return Edge{ s, s, std::atan2(ny, nx) };
	}

	// The arc of a convex corner, or of a half turn, which is the cap at the end of a line. After
	// snapping, s1 need not lie counter-clockwise of s0 any more. In a corner that is nearly straight
	// there is no room for a fan then, and none is made. In one that turns by nearly half a turn the
	// arc passes through the points between, and the fan is as simple as any: a star around the origin.
	void FanChain(const Edge& in, const Edge& out, std::vector<GPoint>& chain) const
	{
		chain.clear();
		const GPoint& s0 = in.last;
		const GPoint& s1 = out.first;
		GPoint o = Origin();
		if (s0 == o || s1 == o)
			return; // an edge without a piece: the corner is left with its chord

		Float64 turn = out.angle - in.angle;
		if (turn <= 0)
			turn += 2.0 * std::numbers::pi; // the normal turns counter-clockwise, by at most half a turn
		if (turn > 1.5 * std::numbers::pi)
			turn = 0; // a turn too small for atan2, whose two angles came out equal or the wrong way round
		SizeT nrSteps = SizeT(turn / m_Quantum + 0.5); // GEOS: (int)(totalAngle / filletAngleQuantum + 0.5)

		chain.push_back(s0);
		for (SizeT i = 1; i < nrSteps; ++i)
		{
			GPoint p = OnCircle(in.angle + turn * Float64(i) / Float64(nrSteps));
			if (Orient(o, chain.back(), p) > 0 && Orient(o, p, s1) > 0)
				chain.push_back(p);
		}
		if (chain.size() == 1 && Orient(o, s0, s1) <= 0)
			chain.clear(); // no fan at this resolution: the corner is left with its chord
		else
			chain.push_back(s1);
	}

	// The circle polygon around the origin, counter-clockwise from the positive x axis: four times the
	// quadrant segments, as createCircle of GEOS makes it. Empty when the distance is below the
	// lattice's resolution.
	void Circle(std::vector<GPoint>& circle) const
	{
		circle.clear();
		GPoint o = Origin();
		for (SizeT i = 0, n = 4 * SizeT(m_QuadrantSegments); i != n; ++i)
		{
			GPoint p = OnCircle(m_Quantum * Float64(i));
			if (circle.empty() ? p != o : Orient(o, circle.back(), p) > 0)
				circle.push_back(p);
		}
		while (circle.size() >= 3 && Orient(o, circle.back(), circle.front()) <= 0)
			circle.pop_back();
		if (circle.size() < 3)
			circle.clear();
	}

private:
	GPoint OnCircle(Float64 angle) const
	{
		return MakeGPoint(std::llround(m_Radius * std::cos(angle)), std::llround(m_Radius * std::sin(angle)));
	}

	Float64 m_Radius;
	UInt32  m_QuadrantSegments;
	Float64 m_Quantum;
};

// *****************************************************************************
//	the pieces of one ring
// *****************************************************************************

// The edges of a ring as the engine stores it, shifted by `shift`, each with coverage `coverage`:
// the stored rings have their area on the right of every edge (shells clockwise, holes
// counter-clockwise), so crossing an edge from right to left leaves it, which is weight -coverage
// relative to the stored direction (see Segment and dms_append_rings).
inline void dms_append_ring(std::vector<Segment>& bag, const std::vector<GPoint>& pts, const GPoint& shift, Int32 coverage)
{
	SizeT n = pts.size();
	for (SizeT i = 0; i != n; ++i)
	{
		GPoint a = Add(pts[i], shift), b = Add(pts[i + 1 == n ? 0 : i + 1], shift);
		if (a != b)
			bag.push_back(Segment{ a, b, 0, -coverage });
	}
}

// The ring shifted, in its stored direction (`reversed` false) or the other way round.
inline void dms_shifted_ring(const std::vector<GPoint>& pts, const GPoint& shift, bool reversed, std::vector<GPoint>& out)
{
	out.clear();
	out.reserve(pts.size());
	if (reversed)
		for (auto it = pts.rbegin(); it != pts.rend(); ++it)
			out.push_back(Add(*it, shift));
	else
		for (const auto& p : pts)
			out.push_back(Add(p, shift));
}

// The raw offset curve of one ring whose material lies on its LEFT, each segment with weight
// `weight` in its direction: per edge e = a -> b the edge shifted by its support, a + first ->
// b + last; per convex corner b the arc b + chain[0] -> ... -> b + chain[last]; per reflex or
// straight corner, or a convex one whose fan is empty, the way back through b, b + last -> b ->
// b + first of the next edge.
//
// That is the sum of the boundaries of the pieces of the header comment, each run counter-
// clockwise, plus the ring itself: per edge the piece b, a, a + first, b + last; per convex corner
// the fan b, b + chain[0], ..., b + chain[last], b. The inner side of every edge's piece cancels
// the ring's edge, and at a convex corner the fan's two radii cancel the sides of the two edges'
// pieces; those pairs are identical segments with opposite weights, which the noder's first merge
// would drop anyway, so leaving them out changes no result, only the work. The winding number of
// this curve is therefore 1_ring + (the number of pieces covering the point): exactly the coverage
// count of the sum, and for an erosion, generated on the complement, minus what the pieces take.
//
// The ring may also be the walk along a line and back, which encloses nothing: two vertices are enough,
// and where it reverses, at the ends of the line, the turn is half a turn and counts as convex. A
// polygon's ring has no such corner, being simple.
template <typename Support>
void dms_append_offset_curve(std::vector<Segment>& bag, const std::vector<GPoint>& ring, const Support& support, Int32 weight
	, std::vector<typename Support::Edge>& edges, std::vector<GPoint>& chain)
{
	SizeT n = ring.size();
	if (n < 2)
		return;
	auto next = [n](SizeT i) { return i + 1 == n ? 0 : i + 1; };

	edges.resize(n);
	for (SizeT j = 0; j != n; ++j)
	{
		const GPoint& a = ring[j];
		const GPoint& b = ring[next(j)];
		edges[j] = support.OfEdge(b.X() - a.X(), b.Y() - a.Y());
	}

	auto emit = [&bag, weight](const GPoint& p, const GPoint& q)
	{
		if (p != q)
			bag.push_back(Segment{ p, q, 0, weight });
	};
	for (SizeT j = 0; j != n; ++j)
	{
		SizeT j1 = next(j);
		const GPoint& a = ring[j];
		const GPoint& b = ring[j1];
		const GPoint& c = ring[next(j1)];
		const auto& e  = edges[j];
		const auto& e1 = edges[j1];

		emit(Add(a, e.first), Add(b, e.last));

		Int64 dx = b.X() - a.X(), dy = b.Y() - a.Y(), dx1 = c.X() - b.X(), dy1 = c.Y() - b.Y();
		int turn = CrossSign(dx, dy, dx1, dy1);
		bool halfTurn = turn == 0 && HalfPlane(dx, dy) != HalfPlane(dx1, dy1); // collinear and reversing
		if (turn > 0 || halfTurn)
		{
			support.FanChain(e, e1, chain); // from e.last to e1.first
			if (chain.size() >= 2)
			{
				for (SizeT i = 1; i != chain.size(); ++i)
					emit(Add(b, chain[i - 1]), Add(b, chain[i]));
				continue;
			}
		}
		if (e.last != e1.first)
		{
			emit(Add(b, e.last), b);
			emit(b, Add(b, e1.first));
		}
	}
}

// *****************************************************************************
//	a convex element: no sweep
// *****************************************************************************

// The shell, reversed to counter-clockwise and shifted, without its collinear vertices, into out;
// true when what is left is strictly convex.
inline bool dms_convex_ccw(const std::vector<GPoint>& cwShell, const GPoint& shift, std::vector<GPoint>& out)
{
	out.clear();
	for (auto it = cwShell.rbegin(); it != cwShell.rend(); ++it)
	{
		out.push_back(Add(*it, shift));
		while (out.size() >= 3 && Orient(out[out.size() - 3], out[out.size() - 2], out.back()) == 0)
			out.erase(out.end() - 2);
	}
	while (out.size() >= 3 && Orient(out[out.size() - 2], out.back(), out.front()) == 0)
		out.pop_back();
	while (out.size() >= 3 && Orient(out.back(), out.front(), out[1]) == 0)
		out.erase(out.begin());
	SizeT n = out.size();
	if (n < 3)
		return false;
	for (SizeT i = 0; i != n; ++i)
		if (Orient(out[i], out[i + 1 == n ? 0 : i + 1], out[i + 2 >= n ? i + 2 - n : i + 2]) <= 0)
			return false;
	return true;
}

// The boundary of the sum of a strictly convex counter-clockwise ring and a convex support: the
// edges shifted by their supports, joined at every corner by the fan's arc. That is the boundary
// of the union of the pieces, which for a convex ring do not overlap. The ring may be the two ends of
// one segment, walked there and back.
template <typename Support>
bool dms_convex_sum(const std::vector<GPoint>& ring, const Support& support
	, std::vector<typename Support::Edge>& edges, std::vector<GPoint>& chain, std::vector<GPoint>& out)
{
	SizeT n = ring.size();
	auto next = [n](SizeT i) { return i + 1 == n ? 0 : i + 1; };
	edges.resize(n);
	for (SizeT j = 0; j != n; ++j)
	{
		const GPoint& a = ring[j];
		const GPoint& b = ring[next(j)];
		edges[j] = support.OfEdge(b.X() - a.X(), b.Y() - a.Y());
	}

	out.clear();
	auto push = [&out](const GPoint& p)
	{
		if (out.empty() || out.back() != p)
			out.push_back(p);
	};
	for (SizeT j = 0; j != n; ++j)
	{
		SizeT j1 = next(j);
		const GPoint& b = ring[j1];
		push(Add(ring[j], edges[j].first));
		push(Add(b, edges[j].last));
		support.FanChain(edges[j], edges[j1], chain);
		for (SizeT i = 1; i + 1 < chain.size(); ++i) // its ends are the ends of the two shifted edges
			push(Add(b, chain[i]));
	}
	while (out.size() > 1 && out.back() == out.front())
		out.pop_back();
	return out.size() >= 3;
}

// *****************************************************************************
//	the input of a buffer: the simplification of GEOS
// *****************************************************************************

// The buffers simplify the rings of a polygon and the lines of an arc before they build their
// pieces, the way the geos_ buffers do (#1352): when it grows an element it fills the dents of the
// material that are less deep than a hundredth of the distance, and when it erodes one it cuts off
// the bumps of that size, which moves the result outward (inward) by less than that. Without this
// step a detailed outline with a distance of hundreds of metres gave every edge's rectangle
// hundreds of overlapping neighbours, and the sweep spent minutes and gigabytes on their crossings
// where GEOS took a tenth of a second. The issue has the measurements.
//
// The tolerance factor of GEOS (OffsetCurveBuilder::SIMPLIFY_FACTOR): the tolerance is the distance
// divided by it.
constexpr Float64 DmsBufferSimplifyFactor = 100.0;
// How many vertices between the two ends of a candidate are sampled
// (BufferInputLineSimplifier::NUM_PTS_TO_CHECK).
constexpr SizeT DmsBufferSimplifySamples = 10;

inline Float64 dms_point_to_segment(const GPoint& p, const GPoint& a, const GPoint& b)
{
	Float64 px = p.X(), py = p.Y(), ax = a.X(), ay = a.Y(), dx = Float64(b.X()) - ax, dy = Float64(b.Y()) - ay;
	Float64 len2 = dx * dx + dy * dy;
	if (len2 == 0)
		return std::hypot(px - ax, py - ay);
	Float64 r = ((px - ax) * dx + (py - ay) * dy) / len2;
	if (r <= 0)
		return std::hypot(px - ax, py - ay);
	if (r >= 1)
		return std::hypot(px - (ax + dx), py - (ay + dy));
	return std::fabs((ay - py) * dx - (ax - px) * dy) / std::sqrt(len2);
}

// BufferInputLineSimplifier of GEOS 3.14.1 on the n vertices at(0) .. at(n - 1) of a line or of a
// ring closed by its first vertex, on the lattice, with the tolerance in lattice units: marks in
// `removed` the vertices to leave out, and returns whether there are any. `turn` is the orientation of
// the corners it may remove, +1 a left turn and -1 a right one: the corners that are concave on the
// side where the pieces come. As in GEOS: repeat a pass until it removes nothing; a pass moves a
// window of three kept vertices p0, p1, p2 along the line and removes p1 when it turns that way, lies
// within the tolerance of the segment p0 - p2, and lies within the tolerance of the segment from p0
// to every sampled vertex from p0 up to p2. GEOS passes p1 to that last test where its parameter says
// p2 (isDeletable calls isShallowSampled(p0, p1, ...)), and so does this port: its first sample is p0
// itself, so p1 is removed only when it also lies within the tolerance of p0. The first two vertices
// and the last one are never removed.
template <typename At>
bool dms_mark_shallow_turns(At&& at, SizeT n, Float64 tol, int turn, std::vector<char>& removed)
{
	removed.assign(n, 0);
	auto nextKept = [&removed, n](SizeT i) { ++i; while (i < n && removed[i]) ++i; return i; };
	auto shallowSampled = [&](const GPoint& p0, const GPoint& p1, SizeT i0, SizeT i2)
	{
		SizeT inc = (i2 - i0) / DmsBufferSimplifySamples;
		if (inc == 0)
			inc = 1;
		for (SizeT i = i0; i < i2; i += inc)
			if (!(dms_point_to_segment(p1, p0, at(i)) < tol))
				return false;
		return true;
	};
	bool anyRemoved = false, changed;
	do {
		changed = false;
		SizeT i0 = 1, i1 = nextKept(i0), i2 = nextKept(i1);
		while (i2 < n)
		{
			const GPoint& p0 = at(i0);
			const GPoint& p1 = at(i1);
			const GPoint& p2 = at(i2);
			bool remove = Orient(p0, p1, p2) == turn
				&& dms_point_to_segment(p1, p0, p2) < tol
				&& shallowSampled(p0, p1, i0, i2);
			if (remove)
			{
				removed[i1] = 1;
				changed = anyRemoved = true;
			}
			i0 = remove ? i2 : i1;
			i1 = nextKept(i0);
			i2 = nextKept(i1);
		}
	} while (changed);
	return anyRemoved;
}

// The same on one ring of the engine (open, in its stored orientation, material on the right), where
// a left turn is a reflex corner of the material: `turn` is +1 for a buffer and -1 for an erosion.
// False when nothing was removed, or when fewer than three vertices would be left, in which case pts
// stays as it was.
inline bool dms_simplify_shallow_turns(std::vector<GPoint>& pts, Float64 tol, int turn, std::vector<char>& removed, std::vector<GPoint>& out)
{
	SizeT m = pts.size();
	if (m < 4)
		return false;
	auto at = [&pts, m](SizeT i) -> const GPoint& { return pts[i == m ? 0 : i]; }; // the closing vertex is at index m
	if (!dms_mark_shallow_turns(at, m + 1, tol, turn, removed))
		return false;
	out.clear();
	for (SizeT i = 0; i != m; ++i)
		if (!removed[i])
			out.push_back(pts[i]);
	if (out.size() < 3)
		return false;
	pts.swap(out);
	return true;
}

// *****************************************************************************
//	one element
// *****************************************************************************

// The scratch of one thread: its engine, its bag and ring buffers, and the kernel of the last
// element on the lattice of the last frame, which every element with the same kernel and the
// same cell reuses.
template <typename P>
struct DmsMinkowskiWorker
{
	explicit DmsMinkowskiWorker(CharPtr operName)
		: engine(BoolOp::Union, operName)
	{}

	DmsOverlayEngine<P>  engine;
	std::vector<Segment> bag;
	std::vector<GPoint>  ring, chain, outline, kernelScratch;
	std::vector<GPoint>  line;    // the points of a multipoint, or of one line of an arc
	std::vector<char>    removed; // dms_mark_shallow_turns
	std::vector<DmsPolygonSupport::Edge> polygonEdges;
	std::vector<DmsRoundSupport::Edge>   roundEdges;

	const DmsLatticeKernel& KernelFor(const MinkowskiRing& kernelRing, Float64 cell, bool reflect)
	{
		if (cell != m_KernelCell || reflect != m_KernelReflected || kernelRing.size() != m_KernelRing.size()
			|| !std::equal(kernelRing.begin(), kernelRing.end(), m_KernelRing.begin(), [](const DPoint& a, const DPoint& b) { return a.X() == b.X() && a.Y() == b.Y(); }))
		{
			m_Kernel.Build(kernelRing, cell, reflect, kernelScratch);
			m_KernelRing.assign(kernelRing.begin(), kernelRing.end());
			m_KernelCell = cell;
			m_KernelReflected = reflect;
		}
		return m_Kernel;
	}

private:
	DmsLatticeKernel m_Kernel;
	MinkowskiRing    m_KernelRing;
	Float64          m_KernelCell = 0;
	bool             m_KernelReflected = false;
};

// Frames an element on its own extent grown by `grow` world units, on a lattice of `cell` world
// units. False when it cannot be framed: its result stays empty, as for every dms_ operator that reads
// an element it cannot use.
template <typename P>
bool dms_set_frame(DmsOverlayEngine<P>& engine, const typename DmsOverlayEngine<P>::CoordStats& stats, Float64 grow, Float64& cell)
{
	if (!stats.usable || !stats.any || !std::isfinite(grow))
		return false;
	DmsFrame frame = DmsFrameFor<P>(stats.minX - grow, stats.minY - grow, stats.maxX + grow, stats.maxY + grow);
	if (!frame.defined())
		return false;
	engine.SetFixedFrame(frame.cell, frame.originX, frame.originY);
	cell = frame.cell;
	return true;
}

// Frames a polygon and cleans it into the engine's rings. False when it cannot be framed or encloses
// no area.
template <typename P, typename R>
bool dms_frame_and_clean(DmsOverlayEngine<P>& engine, const R& geometry, Float64 grow, Float64& cell)
{
	typename DmsOverlayEngine<P>::CoordStats stats;
	stats.Add(geometry);
	if (!dms_set_frame(engine, stats, grow, cell))
		return false;
	if (!engine.SingleRingToRings(geometry))
		engine.CleanToRings(geometry);
	return !engine.CurrRings().empty();
}

// Simplifies the engine's rings for a buffer by `distance` on a lattice of `cell` world units
// (dms_simplify_shallow_turns), and cleans what is left back into the engine's rings with one
// sweep: the edge p0 - p2 that a removed vertex leaves may cross another edge of the element
// within the tolerance, and the pieces are built for simple rings. Filling a dent only adds
// material and cutting off a bump only takes it away, so coverage 1 gives the element with its
// dents filled (its bumps cut off). False when nothing is left.
template <typename P>
bool dms_simplify_buffer_input(DmsMinkowskiWorker<P>& w, Float64 distance, Float64 cell)
{
	Float64 tol = std::fabs(distance) / DmsBufferSimplifyFactor / cell;
	int turn = distance > 0 ? +1 : -1;
	bool anyRemoved = false;
	w.bag.clear();
	for (const auto& ring : w.engine.CurrRings())
	{
		w.ring.assign(ring.pts.begin(), ring.pts.end());
		if (dms_simplify_shallow_turns(w.ring, tol, turn, w.removed, w.outline))
			anyRemoved = true;
		dms_append_ring(w.bag, w.ring, Origin(), +1);
	}
	if (!anyRemoved)
		return true;
	return w.engine.ThresholdBag(w.bag, 1);
}

// The sum of the engine's rings (shifted by `shift`) and a support: the convex shortcut when the
// element is one convex shell and its outline comes out simple on the lattice, otherwise the sweep
// over the offset curves of its rings, whose winding number is the coverage count P + pieces.
// Stores into res.
template <typename P, typename E, typename Support>
void dms_sum_rings(DmsMinkowskiWorker<P>& w, E&& res, const Support& support, const GPoint& shift
	, std::vector<typename Support::Edge>& edges)
{
	const auto& rings = w.engine.CurrRings();
	if (rings.size() == 1 && rings[0].isShell && dms_convex_ccw(rings[0].pts, shift, w.ring)
		&& dms_convex_sum(w.ring, support, edges, w.chain, w.outline) && w.engine.IsSimpleRing(w.outline))
	{
		w.engine.SetSingleShell(w.outline);
		w.engine.Store(std::forward<E>(res));
		return;
	}

	w.bag.clear();
	for (const auto& ring : rings)
	{
		dms_shifted_ring(ring.pts, shift, true, w.ring);     // its material on the left
		dms_append_offset_curve(w.bag, w.ring, support, +1, edges, w.chain);
	}
	if (w.engine.ThresholdBag(w.bag, 1))
		w.engine.Store(std::forward<E>(res));
}

// The erosion of the engine's rings A by a support given for the reflected kernel and shifted by
// `shift` (the c of the header comment, reflected): A n (A + shift) minus the pieces of the
// complement of A + shift. The complement's offset curve, generated on A's rings in their stored
// orientation and run backwards, has winding number 1_{A + shift} - (the number of pieces), so the
// count is that alone when the shift is zero, threshold 1, and A plus it otherwise, threshold 2.
// Stores into res.
template <typename P, typename E, typename Support>
void dms_erode_rings(DmsMinkowskiWorker<P>& w, E&& res, const Support& support, const GPoint& shift
	, std::vector<typename Support::Edge>& edges)
{
	const auto& rings = w.engine.CurrRings();
	bool shifted = shift != Origin();

	w.bag.clear();
	for (const auto& ring : rings)
	{
		if (shifted)
			dms_append_ring(w.bag, ring.pts, Origin(), +1);  // A
		dms_shifted_ring(ring.pts, shift, false, w.ring);    // the complement of A + shift on the left
		dms_append_offset_curve(w.bag, w.ring, support, -1, edges, w.chain);
	}
	if (w.engine.ThresholdBag(w.bag, shifted ? 2 : 1))
		w.engine.Store(std::forward<E>(res));
}

// dms_minkowski_sum and dms_minkowski_difference of one element with a convex kernel ring (closed,
// world units) reaching `reach` from the origin.
// An undefined size, or an undefined point in a kernel polygon, leaves the result empty.
template <typename P, typename E, typename R>
void dms_minkowski(DmsMinkowskiWorker<P>& w, E&& res, const R& geometry, const MinkowskiRing& kernelRing, Float64 reach, bool erode)
{
	if (!std::isfinite(reach) || std::any_of(kernelRing.begin(), kernelRing.end(), [](const DPoint& p) { return !std::isfinite(p.X()) || !std::isfinite(p.Y()); }))
		return;
	Float64 cell;
	if (!dms_frame_and_clean(w.engine, geometry, reach, cell))
		return;
	const DmsLatticeKernel& K = w.KernelFor(kernelRing, cell, erode);
	DmsPolygonSupport support{ &K };
	if (erode)
		dms_erode_rings(w, std::forward<E>(res), support, K.c, w.polygonEdges);
	else
		dms_sum_rings(w, std::forward<E>(res), support, K.c, w.polygonEdges);
}

// dms_buffer_multi_polygon of one element. An undefined or infinite distance leaves the result
// empty, distance zero gives the cleaned element; otherwise the element is first simplified as
// GEOS simplifies it (dms_simplify_buffer_input).
template <typename P, typename E, typename R>
void dms_buffer(DmsMinkowskiWorker<P>& w, E&& res, const R& geometry, Float64 distance, UInt8 quadrantSegments)
{
	if (!std::isfinite(distance))
		return;
	Float64 cell;
	if (!dms_frame_and_clean(w.engine, geometry, std::fabs(distance), cell))
		return;
	if (distance == 0)
	{
		w.engine.Store(std::forward<E>(res));
		return;
	}
	if (!dms_simplify_buffer_input(w, distance, cell))
		return;
	DmsRoundSupport support(std::fabs(distance) / cell, quadrantSegments);
	if (distance > 0)
		dms_sum_rings(w, std::forward<E>(res), support, Origin(), w.roundEdges);
	else
		dms_erode_rings(w, std::forward<E>(res), support, Origin(), w.roundEdges);
}

// *****************************************************************************
//	one element: the buffer of a multipoint or an arc
// *****************************************************************************

// Frames the defined points of a multipoint or an arc for a buffer by `distance`. False when there is
// nothing to buffer: no point, or a distance that is not a positive number, since a point and a line
// have no inside to erode (isLineOffsetEmpty in GEOS).
template <typename P, typename R>
bool dms_frame_points(DmsOverlayEngine<P>& engine, const R& points, Float64 distance, Float64& cell)
{
	if (!(distance > 0))
		return false;
	typename DmsOverlayEngine<P>::CoordStats stats;
	stats.AddDefined(points);
	return dms_set_frame(engine, stats, distance, cell);
}

// An outline that the caller knows to be simple and counter-clockwise, shifted, as the whole result.
template <typename P, typename E>
void dms_store_outline(DmsMinkowskiWorker<P>& w, E&& res, const std::vector<GPoint>& outline, const GPoint& shift)
{
	dms_shifted_ring(outline, shift, false, w.ring);
	w.engine.SetSingleShell(w.ring);
	w.engine.Store(std::forward<E>(res));
}

// The circle polygons of the defined points, dissolved; for one point its circle, without a sweep.
template <typename P, typename E, typename R>
void dms_buffer_multi_point(DmsMinkowskiWorker<P>& w, E&& res, const R& points, Float64 distance, UInt8 quadrantSegments)
{
	Float64 cell;
	if (!dms_frame_points(w.engine, points, distance, cell))
		return;
	DmsRoundSupport(distance / cell, quadrantSegments).Circle(w.outline);
	if (w.outline.empty())
		return;

	w.line.clear();
	for (auto pi = points.begin(), pe = points.end(); pi != pe; ++pi)
		if (IsDefined(*pi))
			w.line.push_back(w.engine.Quantize(*pi));
	SortUnique(w.line);
	if (w.line.size() == 1)
	{
		dms_store_outline(w, std::forward<E>(res), w.outline, w.line[0]);
		return;
	}

	w.bag.clear();
	for (const auto& p : w.line)
		dms_append_ring(w.bag, w.outline, p, -1); // counter-clockwise, its material on the left
	if (w.engine.ThresholdBag(w.bag, 1))
		w.engine.Store(std::forward<E>(res));
}

// The offset curve of the walk along w.line and back, into the bag. w.line has at least one point and
// no two equal ones in a row; a line of one point, or whose points are all equal, gets a circle, as in
// GEOS. Either way has its own simplification of the line, which removes the corners that are concave
// on the side of its pieces: right turns on the way out, left turns of the line on the way back.
// Leaving such a corner out moves the walk outward, so between the way out and the way back it then
// encloses the triangles that were cut off, each once and in the direction of the pieces: the winding
// number stays a count of what covers a point.
template <typename P>
void dms_append_line(DmsMinkowskiWorker<P>& w, const DmsRoundSupport& support, Float64 tol)
{
	const auto& line = w.line;
	SizeT n = line.size();
	if (n == 1)
	{
		support.Circle(w.outline);
		dms_append_ring(w.bag, w.outline, line[0], -1); // counter-clockwise, its material on the left
		return;
	}
	auto at = [&line](SizeT i) -> const GPoint& { return line[i]; };
	bool closed = n >= 4 && line.front() == line.back(); // CoordinateSequence::isRing
	auto& walk = w.ring;

	walk.clear();
	dms_mark_shallow_turns(at, n, tol, -1, w.removed);
	for (SizeT i = 0, e = closed ? n - 1 : n; i != e; ++i)
		if (!w.removed[i])
			walk.push_back(line[i]);
	if (closed)
	{
		dms_append_offset_curve(w.bag, walk, support, +1, w.roundEdges, w.chain);
		walk.clear();
	}

	dms_mark_shallow_turns(at, n, tol, +1, w.removed);
	for (SizeT i = n - 1, e = closed ? 0 : 1; i-- > e; )
		if (!w.removed[i])
			walk.push_back(line[i]);
	dms_append_offset_curve(w.bag, walk, support, +1, w.roundEdges, w.chain);
}

// The buffer of an arc: of all its lines, which undefined points separate, dissolved into one polygon
// value. An arc of one line with one or two points needs no sweep: a circle, or a segment with a cap at
// either end.
template <typename P, typename E, typename R>
void dms_buffer_linestring(DmsMinkowskiWorker<P>& w, E&& res, const R& lines, Float64 distance, UInt8 quadrantSegments)
{
	Float64 cell;
	if (!dms_frame_points(w.engine, lines, distance, cell))
		return;
	DmsRoundSupport support(distance / cell, quadrantSegments);
	Float64 tol = distance / DmsBufferSimplifyFactor / cell;

	w.bag.clear();
	for (auto pi = lines.begin(), pe = lines.end(); pi != pe; )
	{
		w.line.clear();
		for (; pi != pe && IsDefined(*pi); ++pi)
		{
			GPoint g = w.engine.Quantize(*pi);
			if (w.line.empty() || g != w.line.back())
				w.line.push_back(g);
		}
		if (pi != pe)
			++pi; // the separator
		if (w.line.empty())
			continue;

		if (w.line.size() == 2 && pi == pe && w.bag.empty()
			&& dms_convex_sum(w.line, support, w.roundEdges, w.chain, w.outline) && w.engine.IsSimpleRing(w.outline))
		{
			dms_store_outline(w, std::forward<E>(res), w.outline, Origin());
			return;
		}
		dms_append_line(w, support, tol);
	}
	if (w.engine.ThresholdBag(w.bag, 1))
		w.engine.Store(std::forward<E>(res));
}

// *****************************************************************************
//	the elements of a tile
// *****************************************************************************

// Runs perElement(worker, i, result) for the n elements of a tile, in blocks over the threads of
// the pool, each block with its thread's worker, into a buffer per element; then copies the
// buffers into the tile in element order. The elements of a polygon tile share one value store,
// which two threads cannot write at once. onProgress(nrDone) follows every block, from whichever
// thread ran it, for the caller's progress report. Worker is the scratch of a thread, a
// DmsMinkowskiWorker or a type derived from it.
template <typename P, typename Worker = DmsMinkowskiWorker<P>, typename ResTile, typename PerElement, typename OnProgress>
void dms_minkowski_tile(ResTile&& resData, SizeT n, CharPtr operName, PerElement&& perElement, OnProgress&& onProgress)
{
	std::vector<dms_polygon_t<P>> results(n);
	thread_scratch<Worker> workers([operName] { return std::make_unique<Worker>(operName); });
	std::atomic<SizeT> nrDone = 0;

	const SizeT blockSize = element_block_size(n, 64); // fewer elements per block when the tile has few (#1205)
	parallel_for<SizeT>((n + blockSize - 1) / blockSize, [&](SizeT blockNr)
		{
			auto w = workers.local();
			SizeT i = blockNr * blockSize, ie = std::min(n, i + blockSize);
			SizeT nrInBlock = ie - i;
			for (; i != ie; ++i)
				perElement(*w, i, results[i]);
			onProgress(nrDone += nrInBlock);
		}
	);

	for (SizeT i = 0; i != n; ++i)
		if (!results[i].empty())
			dms_store_polygon(resData[i], results[i]);
}

} // namespace dms_overlay

#endif //!defined(__GEO_DMS_MINKOWSKI_H)
