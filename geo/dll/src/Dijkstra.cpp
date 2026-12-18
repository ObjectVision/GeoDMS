// Copyright (C) 1998-2026 Object Vision B.V.
// License: GNU GPL 3
/////////////////////////////////////////////

#include "GeoPCH.h"

#if defined(CC_PRAGMAHDRSTOP)
#pragma hdrstop
#endif

// Debug-only diagnostic initialisation for the per-run scratch arrays that Release
// deliberately leaves dont_initialize (their consumers guard every read with zone
// stamps or slot claims instead of initialisation): poisoning them makes a read of a
// slot that was not written for the current origin assert-detectable in the Debug
// configuration.
#if defined(MG_DEBUG)
#define dijkstra_scratch_init Undefined()
#else
#define dijkstra_scratch_init dont_initialize
#endif

// File: Dijkstra.cpp
//
// The impedance_table / impedance_matrix operator family. One operator shell, whose whole
// argument layout and output set is directed by a specification string (see DijkstraFlags.h and
// ParseDijkstraString), over TWO route-search engines: the scalar single-label Dijkstra
// (ProcessDijkstra) and, under the pareto option, a bi-criteria label-setting variant
// (ProcessBiDijkstra) that prunes on Pareto dominance over (imp, alternative imp) -- issue #856.
// CheckFlags below states which combinations are admissible in which mode.
//
// What it can produce
//   impedance_table  (!OD): a single origin (the void org zone), an impedance per destination
//                           zone, optionally with a TraceBack sub-item for path extraction.
//   impedance_matrix (OD) : one row per (org, dst) pair -- DENSE (a cell for every org x dst
//                           pair) or SPARSE (only the destinations actually reached); see
//                           NodeZoneConnector.
//   pareto mode      (OD) : one row per Pareto-optimal ROUTE, identified by (org, dst, imp,
//                           imp2); always sparse. impedance / alt_imp are the row's two criteria
//                           and OrgZone_rel / DstZone_rel / StartPoint_rel / EndPoint_rel are
//                           attributes of that route: which zones it connects and which start
//                           and end point it used.
//   per-OD extras         : alternative impedance, StartPoint_rel / EndPoint_rel, LinkSet (in pareto
//                           mode the route of the row's label, #1325), and -- scalar engine only --
//                           link attribute.
//   org/dst aggregates    : spatial-interaction potentials D_i / M_ix / C_j / M_xj, SumImp,
//                           SumLinkAttr, NrDstZones, MaxImp (scalar engine only).
//   network aggregate     : Link_flow -- the interaction demand assigned back onto the links
//                           (scalar engine only).
//
// Layout of this file
//   TreeRelations        parent/child view of the accepted shortest-path forest, supporting the
//                        top-down accumulation and the bottom-up link-flow walk (TreeBuilder.h).
//   NetworkInfo          sizes, plus the start/end point relations (node_rel, impedance, zone_rel,
//                        location) and the orgZone -> startPoint inversion.
//   GraphInfo            link endpoints and impedances, plus node -> incident link inversions.
//   NodeZoneConnector    per-origin record of which destination zones were reached, and the
//                        mapping between the three index spaces; see its own comment.
//   BiNodeZoneConnector  its pareto sibling: the per-zone Pareto front, whose commit list in
//                        commit order IS this origin's stretch of od rows.
//   ResultInfo           the raw output pointers, bundled so the drivers keep one parameter.
//   OdRowSink            the way of the od rows from the row buffers of a worker into the od
//                        attributes, in the order of the origin zones and without a counting pass.
//   UpdateALW            tree accumulation of a per-link quantity (alt impedance / link attr).
//   per-origin stages    InteractionParams + WriteZonalResults / AccumulateInteraction /
//                        WriteLinkSets: the scalar driver's od-row emission, interaction &
//                        trip-distribution & link-flow, and route-reconstruction stages, split
//                        out so orgZoneTask reads as the numbered list below.
//   ProcessDijkstra      the scalar driver: one parallel task per origin zone.
//   ProcessBiDijkstra    the pareto driver: the same task shape, but label-setting with O(1)
//                        per-node dominance state; the algorithm and its preconditions live with
//                        BiCriteriaDijkstraHeap (Dijkstra.h), the design and its rationale in
//                        doc/bicriteria-impedance.md.
//   DijkstraMatrOperator argument extraction, unit unification, result creation, the run, and
//                        the engine dispatch on DijkstraFlag::BiCriteria.
//
// Per-origin work, scalar engine (all of it inside the parallel_for task)
//   1. seed every start point of the origin zone, each with its own impedance offset if given
//   2. run the extract-min loop; when a node is finalized, commit the endpoints attached to it
//   3. shrink the cutoff dh.m_MaxImp once the cumulative destination mass reaches limit()'s budget
//   4. write this origin's OD rows into the row buffers of the worker (WriteZonalResults), then
//      the alt-impedance / link-attribute accumulations (UpdateALW)
//   5. compute the interaction potentials and, from those, the link flows (AccumulateInteraction)
//   6. reconstruct the per-OD LinkSets (WriteLinkSets)
//   7. hand the rows over to the OdRowSink
//
// Per-origin work, pareto engine
//   1. seed one label per start point, carrying the start point as route provenance
//   2. pop labels in lexicographic (imp, imp2) order; accept iff imp2 improves on the node's
//      minimum accepted imp2 -- exact bi-criteria dominance -- and both cutoffs hold
//   3. commit accepted labels' endpoints per destination zone under the same dominance rule;
//      the commit list, in order, is the origin's od rows
//   4. with od:LinkSet, walk each row's label back through the pool of accepted labels
//      (WriteParetoLinkSets, #1325)
//
// Concurrency
//   Origin zones are independent, so per-origin outputs need no locking: each task writes only
//   its own slice. The od rows of an origin go into row buffers of its worker first and are then
//   delivered in the order of the origin zones (OdRowSink, #1327): one writer at a time, the one
//   who has the turn, appends them to the od attributes, and a worker that is ahead queues its
//   rows instead of waiting. What IS shared in the scalar engine are the outputs indexed by
//   DESTINATION zone (dstZone_Factor, dstZone_Supply) and link flow, which are accumulated per
//   worker and summed afterwards. The destination totals took a global lock per od pair until
//   GEO-A39, and the link sets a lock per od row until GEO-A39 and per origin until #1327. All
//   per-worker scratch (heap, tree, connector, potentials, row buffers) lives in dms_combinables
//   and is allocated once per worker rather than once per origin.
//
// Endpoint impedances
//   An endpoint that carries its own impedance offset is not final when its node is: a cheaper
//   endpoint may still be attached to a node the frontier has not reached yet. Such candidates
//   are therefore parked in a secondary heap and released as the main loop advances past them,
//   with a final flush once the frontier is exhausted. In pareto mode the parked candidates are
//   keyed AND released on the full lexicographic pair, which keeps per-zone commits in
//   lexicographic order -- the property both dominance tests rest on.
//
// Time-dependent link impedances (issue #1304)
//   With timedependent(...) a link's impedance depends on the time at which the route enters it:
//   the departure time of the origin zone plus the impedance of the node it leaves. Both engines
//   ask GraphInfo::LinkImp for it at each relaxation; LinkProfiles states the model and why it
//   keeps the search exact. With timedependent_alt(...), pareto only, the same holds for the
//   alternative impedance, the second criterion, so that a search on distance first gets
//   time-dependent travel times. Everything downstream (the traceback forest, alt_imp, link_attr, the
//   interaction stages, LinkSet, Link_flow) reads the accepted tree and needs no change; so does the
//   pareto LinkSet, which reads the pool of accepted labels.

#include "Dijkstra.h"

#include "dbg/SeverityType.h"
#include "set/VectorFunc.h" // vector_resize
#include "dbg/Timer.h"
#include "geom/Point.h"
#include "mci/ValueClassID.h"
#include "utl/scoped_exit.h"

#include <cmath>

#include "mem/MyContainers.h"

#include "CheckedDomain.h"
#include "DataCheckMode.h"
#include "DataItemClass.h"
#include "OperationContext.h"
#include "OperSignature.h"
#include "ParallelTiles.h"
#include "TileChannel.h" // tile_appender, row_queue, ordered_turn (#1327)
#include "SessionData.h" // CancelIfOutOfInterest
#include "UnitClass.h"

#include "Metric.h" // IsEmpty(const UnitMetric*), for the dimensionless imp2_epsilon

#include "TreeBuilder.h"
#include "DijkstraFlags.h"
#include "InvertedRel.h"

#include <numeric>
#include <semaphore>

// Input validation helpers: the engine reads the argument arrays raw, so anything it cannot
// represent (undefined, or out of the values unit's range) has to be rejected up front rather
// than silently propagated into impedances and sums.
void CheckNoneMode(const AbstrDataItem* adi, CharPtr role)
{
	if (adi && adi->DetermineActualCheckMode() != DCM_None)
		adi->throwItemError(SharedStr(role) + ": out of range or undefined values not allowed");
}

void CheckDefineMode(const AbstrDataItem* adi, CharPtr role)
{
	if (adi && adi->DetermineActualCheckMode() & DCM_CheckDefined)
		adi->throwItemError(SharedStr(role) + ": undefined values not allowed");
}
bool HasVoidDomainGuarantee(const AbstrDataItem* adi)
{
	return adi && adi->HasVoidDomainGuarantee();
}

// Validates mutually exclusive and dependent DijkstraFlag combinations.
// Centralizes user-facing correctness constraints.
void CheckFlags(DijkstraFlag df)
{
	MG_USERCHECK2(!flags(df & DijkstraFlag::OD) || !flags(df & DijkstraFlag::ProdTraceBack), "Cannot produce a TraceBack attribute for an impedance matrix");
	MG_USERCHECK2(flags(df & DijkstraFlag::OD) || flags(df & DijkstraFlag::OrgNode), "OrgNode required for impedance_table");
	MG_USERCHECK2(flags(df & DijkstraFlag::OD) || !flags(df & DijkstraFlag::OrgZone), "OrgZone is not allowed for impedance_table");
	MG_CHECK(flags(df & DijkstraFlag::OD) || !flags(df & DijkstraFlag::UInt64_Od));
	MG_CHECK(flags(df & DijkstraFlag::OD) || !flags(df & DijkstraFlag::OD_Data));
	MG_CHECK(flags(df & DijkstraFlag::OD) || !flags(df & DijkstraFlag::PrecalculatedNrDstZones));
	MG_USERCHECK2(flags(df & DijkstraFlag::Interaction) || !flags(df & DijkstraFlag::InteractionAlpha), "pointless specification of InteractionAlpha without request for producing trip distribution output.");
	MG_USERCHECK2(flags(df & DijkstraFlag::Interaction) || !flags(df & DijkstraFlag::InteractionVi), "pointless specification of V_i without request for producing trip distribution output.");
	MG_USERCHECK2(flags(df & DijkstraFlag::Interaction) || !flags(df & DijkstraFlag::InteractionWj), "pointless specification of W_j without request for producing trip distribution output.");
	MG_USERCHECK2(flags(df & DijkstraFlag::Interaction) || !flags(df & DijkstraFlag::OrgMinImp), "pointless specification of OrgMinImp without request for producing trip distribution output.");
	MG_USERCHECK2(flags(df & DijkstraFlag::Interaction) || !flags(df & DijkstraFlag::DstMinImp), "pointless specification of DstMinImp without request for producing trip distribution output.");
	MG_CHECK(!flags(df & DijkstraFlag::Bidirectional) || !flags(df & DijkstraFlag::BidirFlag));
	MG_USERCHECK2(flags(df & DijkstraFlag::UseAltLinkImp) || !flags(df & DijkstraFlag::ProdOdAltImpedance), "alternative(link_imp) required for alt_imp");
	MG_USERCHECK2(flags(df & DijkstraFlag::UseLinkAttr) || !flags(df & DijkstraFlag::ProdOdLinkAttr), "alternative(link_Attr) required for link_attr");
	MG_USERCHECK2(flags(df & DijkstraFlag::UseLinkAttr) || !flags(df & DijkstraFlag::ProdOrgSumLinkAttr), "alternative(link_Attr) required for interaction:OrgZone_SumLinkAttr");
	MG_CHECK(((df & DijkstraFlag::EuclidFlags) == DijkstraFlag::None) || ((df & DijkstraFlag::EuclidFlags) == DijkstraFlag::EuclidFlags));

	// pareto (bi-criteria) mode -- issue #856. The v1 envelope: od rows over the sparse two-pass
	// machinery, with the search bounded on the first criterion. Products that walk the per-NODE
	// traceback forest (link_attr, interaction aggregates, link flow) are structurally single-label
	// -- accepted pareto labels form a forest over LABELS -- and stay excluded; LinkSet walks that
	// label forest instead (#1325, the label pool of BiCriteriaDijkstraHeap), and StartPoint_rel
	// rides in the label. limit()'s cumulative-mass semantics has no canonical generalization to
	// fronts and is excluded rather than guessed.
	if (flags(df & DijkstraFlag::BiCriteria))
	{
		MG_USERCHECK2(flags(df & DijkstraFlag::OD),
			"pareto requires an od result (impedance_matrix or impedance_matrix_od64): each Pareto-optimal route becomes an od-row");
		MG_USERCHECK2(flags(df & DijkstraFlag::UseAltLinkImp),
			"pareto requires alternative(link_imp) to supply the second criterion per link");
		MG_USERCHECK2(flags(df & DijkstraFlag::ImpCut),
			"pareto requires cut(OrgZone_max_imp): a bound on the first criterion keeps the set of Pareto-optimal routes bounded");
		MG_USERCHECK2(!flags(df & DijkstraFlag::DstLimit),
			"pareto does not support limit(): its cumulative-mass semantics is not defined on a Pareto front");
		MG_USERCHECK2(!flags(df & (DijkstraFlag::InteractionOrMaxImp | DijkstraFlag::ProdOrgNrDstZones)),
			"pareto does not (yet) support interaction, trip distribution, Link_flow, max_imp or NrDstZones productions");
		MG_USERCHECK2(!flags(df & (DijkstraFlag::DistDecay | DijkstraFlag::DistLogit | DijkstraFlag::InteractionVi | DijkstraFlag::InteractionWj | DijkstraFlag::InteractionAlpha | DijkstraFlag::OrgMinImp | DijkstraFlag::DstMinImp)),
			"pareto does not (yet) support the interaction() section");
		MG_USERCHECK2(!flags(df & DijkstraFlag::UseLinkAttr),
			"pareto does not (yet) support link_attr: it accumulates over the per-node traceback, which a front does not have");
		MG_USERCHECK2(!flags(df & DijkstraFlag::PrecalculatedNrDstZones),
			"pareto cannot use precalculated_NrDstZones: it counts destination zones, not Pareto-optimal routes");
		MG_USERCHECK2(!flags(df & DijkstraFlag::VerboseLogging),
			"pareto does not support verboseLogging");
	}
	else
	{
		MG_USERCHECK2(!flags(df & DijkstraFlag::Imp2Cut), "OrgZone_max_imp2 requires the pareto option");
		MG_USERCHECK2(!flags(df & DijkstraFlag::Imp2Epsilon), "imp2_epsilon requires the pareto option");
		MG_USERCHECK2(!flags(df & DijkstraFlag::TimeDependentAlt), "timedependent_alt requires the pareto option: it makes the second criterion of the pareto search time-dependent");
	}
	// one set of profile arguments: the grammar admits one of the two sections
	MG_CHECK(!flags(df & DijkstraFlag::TimeDependent) || !flags(df & DijkstraFlag::TimeDependentAlt));
}

using sqr_dist_t = UInt32;
using euclid_location_t = SPoint;

// *****************************************************************************
// TreeRelations
// Purpose: Lightweight in-memory parent/child representation of the
//          accepted shortest path forest (one tree per start component).
//          Allows both top-down and bottom-up traversal needed for
//          alternative attribute accumulation and link-flow backprop.
// *****************************************************************************

TreeRelations::TreeRelations(NodeType nrNodes)
	: m_TreeNodes(nrNodes)
{
}

TreeRelations::~TreeRelations()
{
}

TreeRelations::TreeRelations(const LinkType* firstTB, const NodeType* f1, const NodeType* f2, NodeType nrNodes, LinkType nrEdges)
	: m_TreeNodes(nrNodes)
{
	treenode_pointer tnPtr = begin_ptr(m_TreeNodes);

	for (NodeType v = 0; v != nrNodes; ++firstTB, ++tnPtr, ++v)
	{
		LinkType tbEdge = *firstTB;
		if (tbEdge >= nrEdges) continue;
		if (f2[tbEdge] == v && f1[tbEdge] < nrNodes)
			m_TreeNodes[f1[tbEdge]].AddChild(tnPtr);
		if (f1[tbEdge] == v && f2[tbEdge] < nrNodes)
			m_TreeNodes[f2[tbEdge]].AddChild(tnPtr);
	}
	dms_assert(tnPtr == end_ptr(m_TreeNodes));
}

void TreeRelations::InitNodes(NodeType nrNodes)
{
	vector_resize(m_TreeNodes, nrNodes);
}

// *****************************************************************************
// Helper structs: ZoneInfo / NetworkInfo
//  - ZoneInfo: Raw pointers into per-start or per-end arrays for nodes,
//              (optional) impedance offsets, zone_rel remapping, and geographic locations.
//  - NetworkInfo: Logical container describing the full sized network instance
//                 plus structures needed for zone iteration/inversion.
// *****************************************************************************

template <typename NodeType, typename ZoneType, typename ImpType>
struct ZoneInfo {
	const NodeType* Node_rel;
	const ImpType * Impedances;
	const ZoneType* Zone_rel;
	const euclid_location_t* Zone_location;
};

template <typename NodeType, typename ZoneType, typename ImpType>
struct NetworkInfo {
	using zone_info = ZoneInfo<NodeType, ZoneType, ImpType>;
	
	NetworkInfo(NodeType nrV_, LinkType nrE_,
		ZoneType nrX_, ZoneType nrY_, ZoneType nrSrcZones_, ZoneType nrDstZones_,
		zone_info&& startPoints_, zone_info&& endPoints_)
	: nrV(nrV_)
	, nrE(nrE_)
	, nrX(nrX_)
	, nrY(nrY_)
	, nrOrgZones(nrSrcZones_)
	, nrDstZones(nrDstZones_)
	, startPoints(std::move(startPoints_))
	, endPoints(std::move(endPoints_))
	{
		if (startPoints.Zone_rel)
			orgZone_startPoint_inv.Init(startPoints.Zone_rel, nrX, nrOrgZones);
		else
		{
			if (nrOrgZones == 1)
			{
				dms_assert(nrOrgZones == 1);
				orgZone_startPoint_inv.InitAllToOne(nrX);
			}
			else
			{
				dms_assert(nrOrgZones == nrX); // Each X acts as separate org zone when OD
			}
		}
		if (!nrV)
			reportD(SeverityTypeID::ST_Warning, "no nodes in network");
		if (!nrE)
			reportD(SeverityTypeID::ST_Warning, "no edges in network");

		if (!nrOrgZones)
			reportD(SeverityTypeID::ST_Warning, "no OrgZones related to network");
		if (!nrDstZones)
			reportD(SeverityTypeID::ST_Warning, "no DstZones related to network");

		if (!nrX)
			reportD(SeverityTypeID::ST_Warning, "no startpoints to relate OrgZones to network nodes");
		if (!nrY)
			reportD(SeverityTypeID::ST_Warning, "no endpoints to relate network nodes to DstZones");
	}

	NodeType  nrV;
	LinkType  nrE;
	ZoneType nrX, nrY, nrOrgZones, nrDstZones;

	ZoneInfo<NodeType, ZoneType, ImpType> startPoints, endPoints;
	Inverted_rel<ZoneType> orgZone_startPoint_inv;
};

// *****************************************************************************
// LinkProfiles -- issue #1304:
//   The arguments of timedependent(link_profile_rel, profile_slot_factor,
//   slot_duration, departure_time), or of timedependent_alt(...) with the same
//   arguments. The link impedance they apply to, the first criterion with
//   timedependent, the alternative one with timedependent_alt, is then the
//   impedance at factor 1, L, and a link with a profile is ridden at the speed
//   factor[k] relative to factor 1 during each time slot k it spends on it: per
//   unit of time it covers factor[k] / L of the link (Ichoua, Gendreau and
//   Potvin 2003). Its impedance is the time from entering to leaving, which is
//   an integral over the slots, not L / factor of the slot of entry. That makes
//   the time of leaving nondecreasing in the time of entering (FIFO): a later
//   entry never leaves earlier, so reaching a node later never pays off, and
//   the label-setting search stays exact for the earliest arrival
//   (Dreyfus 1969; Kaufman and Smith 1993). The time of entering is the
//   departure time of the origin zone plus the criterion of the label that the
//   profiles apply to. In the pareto engine, a label (c1, c2) dominating
//   (c1', c2') at a node then still dominates after any extension, whichever of
//   the two criteria is time-dependent: c <= c' gives a(c) <= a(c'), and the
//   other criterion adds the same fixed amount to both. Every extension is
//   also componentwise no smaller than its label, so the labels still leave the
//   heap in lexicographic order, which the per-node and per-zone tests rest on.
//
//   The profile repeats, as a daily one does: a route that runs past the last
//   slot continues in the first. A link without a profile (null) keeps its fixed
//   impedance L, as does a link with L = 0. Slots in a row with the same factor
//   are crossed in one step, so a profile with one factor throughout gives
//   exactly L / factor, and factor 1 gives exactly L. The factors are read as
//   given, float32 or float64, without a copy: a profile per link of a national
//   network is some 10^8 factors. With an integer impedance the time on the link
//   is rounded to the nearest whole unit; as the time of entering is whole, that
//   rounds the time of leaving and keeps FIFO.
// *****************************************************************************
template <typename ImpType>
struct LinkProfiles
{
	const UInt32*  linkProfile  = nullptr; // per link: its profile, undefined for a link without one; null without the section
	const Float32* slotFactor32 = nullptr; // per (profile, slot), profile-major: the speed relative to factor 1, > 0; as given, float32 ...
	const Float64* slotFactor64 = nullptr; // ... or float64
	UInt32  nrSlots = 0;
	Float64 slotDuration = 0;             // in the unit of the impedance the profiles apply to, > 0
	const ImpType* departureTime = nullptr; bool departureTimeHasVoidDomain = false;

	bool IsTimeDependent() const { return linkProfile != nullptr; }

	Float64 Factor(SizeT i) const
	{
		return slotFactor32 ? Float64(slotFactor32[i]) : slotFactor64[i];
	}

	Float64 DepartureOf(SizeT orgZone) const
	{
		if (!departureTime)
			return 0.0;
		return departureTime[departureTimeHasVoidDomain ? 0 : orgZone];
	}

	// The impedance of link e, whose impedance at factor 1 is linkImp, for a route that enters it at
	// time entryTime (departure plus the impedance so far); saturated at MaxValue<ImpType>.
	ImpType LinkImp(LinkType e, ImpType linkImp, Float64 entryTime) const
	{
		assert(IsTimeDependent());
		UInt32 profile = linkProfile[e];
		if (!IsDefined(profile) || !(linkImp > 0))
			return linkImp;
		assert(nrSlots);
		const SizeT row = SizeT(profile) * nrSlots;

		Float64 t = entryTime;
		Float64 remaining = linkImp; // the impedance at factor 1 still to cover
		Float64 duration = 0.0;
		UInt64 slot = UInt64(t / slotDuration); // the slot of t, counted from time 0; t >= 0
		Float64 factor = Factor(row + slot % nrSlots);
		UInt32 runLength = 1;                   // the slots from slot on with this factor, as far as looked
		while (true)
		{
			UInt64 runEndSlot = slot + runLength;
			Float64 runEnd = Float64(runEndSlot) * slotDuration;
			Float64 span = runEnd - t; // not positive only when t / slotDuration rounded down across a slot edge
			if (span > 0 && span * factor >= remaining)
				break; // the link ends in this run
			Float64 nextFactor = Factor(row + runEndSlot % nrSlots);
			if (nextFactor == factor)
			{
				if (++runLength >= nrSlots)
					break; // one factor throughout the profile
				continue;
			}
			if (span > 0)
			{
				remaining -= span * factor;
				duration += span;
				t = runEnd;
			}
			slot = runEndSlot;
			factor = nextFactor;
			runLength = 1;
		}
		duration += remaining / factor;
		if constexpr (std::is_integral_v<ImpType>)
		{
			duration = std::floor(duration + 0.5);
			if (!(duration < Float64(MaxValue<ImpType>())))
				return MaxValue<ImpType>();
		}
		return ImpType(duration);
	}
};

// *****************************************************************************
// GraphInfo:
//   Stores raw arrays for F1/F2 endpoints and original link impedance.
//   Also stores inverted adjacency (node->edge lists) for forward/backward traversal.
// *****************************************************************************
template <typename NodeType, typename LinkType, typename ImpType>
struct GraphInfo {
	const NodeType* linkF1Data;
	const NodeType* linkF2Data;
	const ImpType * linkImpDataPtr;

	Inverted_rel<LinkType> node_link1_inv, node_link2_inv;
	LinkProfiles<ImpType> profiles = {}; // timedependent(); without it every link keeps linkImpDataPtr[e]

	// The impedance of link e for a route that enters it at time entryTime; entryTime matters only with timedependent()
	ImpType LinkImp(LinkType e, Float64 entryTime) const
	{
		ImpType linkImp = linkImpDataPtr[e];
		if (!profiles.IsTimeDependent())
			return linkImp;
		return profiles.LinkImp(e, linkImp, entryTime);
	}
};

// *****************************************************************************
// NodeZoneConnector:
//   Per-origin record of which destination zones were reached and at what impedance.
//
//   THREE INDEX SPACES are in play and the Res2* / DstZone2* / Y2Res members below are the only
//   sanctioned conversions between them:
//     end point (y)  0 .. nrY-1        -- a row of the endPoint_node_rel argument
//     dst zone       0 .. nrDstZones-1 -- y mapped through endPoints.Zone_rel, or y itself when
//                                         the specification has no endPoint(..., DstZone_rel)
//     result index   0 .. ZonalResCount()-1 -- a slot in this origin's stretch of the OD result
//
//   DENSE regime -- impedance_table, or impedance_matrix without cut()/limit():
//     every destination zone owns a result slot, so RESULT INDEX == DST ZONE and ZonalResCount()
//     is nrDstZones. ResetSrc undefine-fills m_ResImpPerDstZone, and "not reached" is simply the
//     undefined impedance. m_FoundYPerRes stays empty in this regime.
//
//   SPARSE regime -- impedance_matrix with cut() or limit(), i.e. flags(df & SparseResult):
//     only reached zones own a slot, and m_FoundYPerRes lists the reached END POINTS in commit
//     order, so the result index is a position in that list and has no relation to the dst zone.
//     Undefine-filling per origin would cost O(nrDstZones) even for an origin that reaches three
//     zones, so instead m_LastCommittedSrcZone stamps each zone with m_CurrSrcZoneTick and a
//     stale stamp means "not reached by this origin".
//
//   Several end points may feed one destination zone; only the first commit (which, because the
//   frontier advances monotonically, is the cheapest) counts. m_FoundYPerDstZone -- allocated
//   only when the endpoints have a zone_rel -- remembers which end point that was.
//
//   When the specification asks for euclid(), a pair is additionally rejected on straight-line
//   distance before it is ever committed; see CommitY.
// *****************************************************************************
template <typename NodeType, typename LinkType, typename ZoneType, typename ImpType>
struct NodeZoneConnector 
{
	using network_info = NetworkInfo<NodeType, ZoneType, ImpType>;

	NodeZoneConnector() {}

	void Init(const network_info& networkInfo, DijkstraFlag df, sqr_dist_t euclidSqrDist)
	{
		m_NetworkInfoPtr = &networkInfo;
		m_CurrSrcZoneTick = UNDEFINED_VALUE(ZoneType);
		m_EuclidSqrDist = euclidSqrDist;
		if (!m_ResImpPerDstZone) // first-time lazy allocation
		{
			m_ResImpPerDstZone = OwningPtrSizedArray<ImpType>( m_NetworkInfoPtr->nrDstZones, dijkstra_scratch_init MG_DEBUG_ALLOCATOR_SRC("dijkstra: m_ResImpPerDstZone"));

			if (flags(df & DijkstraFlag::OD) && flags(df & DijkstraFlag::SparseResult))
			{
				dms_assert(m_NetworkInfoPtr->nrDstZones);
				m_LastCommittedSrcZone = OwningPtrSizedArray<ZoneType>(m_NetworkInfoPtr->nrDstZones, Undefined() MG_DEBUG_ALLOCATOR_SRC("dijkstra: m_LastCommittedSrcZone"));
				if (flags(df & DijkstraFlag::ProdLinkFlow))
					m_FoundResPerY = OwningPtrSizedArray<ZoneType>(m_NetworkInfoPtr->nrY, dijkstra_scratch_init MG_DEBUG_ALLOCATOR_SRC("dijkstra: m_FoundResPerY"));
			}
			if (m_NetworkInfoPtr->endPoints.Zone_rel)
				m_FoundYPerDstZone = OwningPtrSizedArray<ZoneType>(m_NetworkInfoPtr->nrDstZones, dijkstra_scratch_init MG_DEBUG_ALLOCATOR_SRC("dijkstra: m_FoundYPerDstZone"));
			m_OrgZoneLocations = networkInfo.startPoints.Zone_location;
		}
	}

	bool IsDense() const
	{
		return !m_LastCommittedSrcZone;
	}

	void ResetSrc(ZoneType orgZone)
	{
		++m_CurrSrcZoneTick;
		m_NrReachedZones = 0;
		if (IsDense())
		{
			fast_undefine(m_ResImpPerDstZone.begin(), m_ResImpPerDstZone.begin() + m_NetworkInfoPtr->nrDstZones);
			if (m_FoundYPerDstZone)
				fast_undefine(m_FoundYPerDstZone.begin(), m_FoundYPerDstZone.begin() + m_NetworkInfoPtr->nrDstZones);
		}
		else
		{
			m_FoundYPerRes.clear();
#if defined(MG_DEBUG)
			// diagnostic: drop the previous origin's slots, so a read of a slot that was
			// not (re)written for THIS origin trips the asserts in Y2Res
			if (m_FoundResPerY)
				fast_undefine(m_FoundResPerY.begin(), m_FoundResPerY.begin() + m_NetworkInfoPtr->nrY);
#endif
		}

		if (m_OrgZoneLocations)
			m_OrgZoneLocation = m_OrgZoneLocations[orgZone];
	}

	// Attempt to commit an endpoint (y) producing an impedance into its zone bucket.
	// Returns false if already committed (monotonic order ensures first is minimal).
	bool CommitY(ZoneType y, ImpType dstImp)
	{
		dms_assert(IsDefined(m_CurrSrcZoneTick));
		dms_assert(y < m_NetworkInfoPtr->nrY);
		ZoneType dstZone = m_NetworkInfoPtr->endPoints.Zone_rel ? m_NetworkInfoPtr->endPoints.Zone_rel[y] : y;
		dms_assert(dstZone < m_NetworkInfoPtr->nrDstZones);

		// euclid(): reject the pair on straight-line distance before it costs a result slot or
		// eats into the limit() mass budget. SqrDist subtracts the euclid_location_t (SPoint)
		// coordinates in sqr_dist_t (UInt32), so it is exact while the squared distance fits in 32
		// bits; beyond that the sum wraps to a SMALLER value. The filter can therefore fail to prune
		// a very far pair, but never prunes a near one: it stays conservative and the result stays
		// right. Until GEO-A34 the difference was taken in Int16 and wrapped beyond 32767 already.
		if (m_OrgZoneLocations)
		{
			auto dstLocation = m_NetworkInfoPtr->endPoints.Zone_location[dstZone];
			auto sqrDist = SqrDist<sqr_dist_t>(dstLocation, m_OrgZoneLocation);
			if (sqrDist > m_EuclidSqrDist)
				return false;
		}

		if (IsDense())
		{
			if (IsDefined(m_ResImpPerDstZone[dstZone]))
			{
				dms_assert(m_ResImpPerDstZone[dstZone] <= dstImp);
				return false;
			}
		}
		else
		{
			if (m_LastCommittedSrcZone[dstZone] == m_CurrSrcZoneTick)
			{
				dms_assert(IsDefined(m_ResImpPerDstZone[dstZone]));
				dms_assert(m_ResImpPerDstZone[dstZone] <= dstImp);
				return false;
			}
			m_LastCommittedSrcZone[dstZone] = m_CurrSrcZoneTick;

			ZoneType resIndex = m_FoundYPerRes.size();
			if (m_FoundResPerY)
				m_FoundResPerY[y] = resIndex;
			m_FoundYPerRes.push_back(y);
		}
		m_ResImpPerDstZone[dstZone] = dstImp;
		if (m_FoundYPerDstZone)
			m_FoundYPerDstZone[dstZone] = y;
		++m_NrReachedZones;
		return true;
	}

	// The result slot of end point y, or undefined when y did not claim its zone for this origin.
	// Only the end point that committed a zone owns its slot: with endPoint(Node_rel, DstZone_rel)
	// several end points feed one zone, and the dense regime used to hand the zone's slot to every
	// reached one of them (multiplying Link_flow by the number of connectors per zone), while the
	// sparse regime read the stale m_FoundResPerY slot of an earlier origin for the others.
	ZoneType Y2Res(ZoneType y) const
	{
		dms_assert(IsDefined(m_CurrSrcZoneTick));
		dms_assert(y < m_NetworkInfoPtr->nrY);
		ZoneType dstZone = LookupOrSame(m_NetworkInfoPtr->endPoints.Zone_rel, y);
		dms_assert(dstZone < m_NetworkInfoPtr->nrDstZones);
		if (IsDense())
		{
			if (!IsDefined(m_ResImpPerDstZone[dstZone]))
				return UNDEFINED_VALUE(ZoneType);
			if (m_FoundYPerDstZone && m_FoundYPerDstZone[dstZone] != y) // present exactly when there is a Zone_rel
				return UNDEFINED_VALUE(ZoneType);
			return dstZone;
		}

		if (m_LastCommittedSrcZone[dstZone] != m_CurrSrcZoneTick)
			return UNDEFINED_VALUE(ZoneType);
		if (m_FoundYPerDstZone && m_FoundYPerDstZone[dstZone] != y) // written by the commit of this origin, see the stamp above
			return UNDEFINED_VALUE(ZoneType);

		dms_assert(m_FoundResPerY);
		dms_assert(IsDefined(m_FoundResPerY[y]));
		dms_assert(m_FoundResPerY[y] < m_FoundYPerRes.size()); // a violation here means the slot table was overwritten
		dms_assert(m_FoundYPerRes[m_FoundResPerY[y]] == y);    // the slot must belong to the end point that claimed it
		return m_FoundResPerY[y];
	}

	ZoneType ZonalResCount() const
	{
		dms_assert(IsDefined(m_CurrSrcZoneTick));
		if (IsDense())
			return m_NetworkInfoPtr->nrDstZones;
		return (ZoneType)m_FoundYPerRes.size();
	}

	// The number of destination zones this origin reached, the count NrDstZones reports. In the sparse regime it
	// equals ZonalResCount(); in the dense regime every destination zone owns a result slot, reached or not, and
	// NrDstZones used to report that slot count (GEO-A30).
	ZoneType NrReachedZones() const
	{
		dms_assert(IsDefined(m_CurrSrcZoneTick));
		dms_assert(IsDense() || m_NrReachedZones == m_FoundYPerRes.size());
		return m_NrReachedZones;
	}

	bool IsConnected(ZoneType zoneID) const
	{
		assert(zoneID < m_NetworkInfoPtr->nrDstZones);
		if (!IsDense() && m_LastCommittedSrcZone[zoneID] != m_CurrSrcZoneTick)
			return false;
		return IsDefined(m_ResImpPerDstZone[zoneID]);
	}

	// In the SPARSE regime m_FoundYPerRes maps a result index to the end point that claimed it,
	// and Zone_rel maps that end point to its dst zone. In the DENSE regime the result index IS
	// the dst zone and m_FoundYPerRes is empty. Until 2026-09 both mappings applied the sparse
	// forms in the dense regime as well, so with endPoint(.., DstZone_rel) a dst zone index was
	// handed to Zone_rel as if it were an end point: the impedances, minimum impedances and
	// masses of the wrong zone went into every potential (doc/code-fixes.md GEO-32). Without a
	// Zone_rel the two coincide, which is why the regression configs never caught it.
	ZoneType Res2EndPoint(ZoneType resIndex) const
	{
		assert(resIndex < ZonalResCount());
		if (IsDense())
			return DstZone2EndPoint(resIndex); // undefined for an unreached zone
		return LookupOrSame(begin_ptr(m_FoundYPerRes), resIndex);
	}

	ZoneType Res2DstZone(ZoneType resIndex) const
	{
		assert(resIndex < ZonalResCount());
		if (IsDense())
			return resIndex;
		ZoneType y = LookupOrSame(begin_ptr(m_FoundYPerRes), resIndex);
		return LookupOrSame(m_NetworkInfoPtr->endPoints.Zone_rel, y);
	}
	ZoneType DstZone2EndPoint(ZoneType dstZone) const
	{
		assert(dstZone < m_NetworkInfoPtr->nrDstZones);
		if (IsDense() && !IsConnected(dstZone))
			return UNDEFINED_VALUE(NodeType);
		ZoneType y = LookupOrSame(m_FoundYPerDstZone.begin(), dstZone);
		return y;
	}

	NodeType DstZone2EndNode(ZoneType dstZone) const
	{
		auto y = DstZone2EndPoint(dstZone);
		if (!IsDefined(y))
			return UNDEFINED_VALUE(NodeType);
		NodeType node = LookupOrSame(m_NetworkInfoPtr->endPoints.Node_rel, y);
		assert(node < m_NetworkInfoPtr->nrV);
		return node;
	}

	NodeType Res2EndNode(ZoneType resIndex) const
	{
		ZoneType dstZone = Res2DstZone(resIndex);
		NodeType node = DstZone2EndNode(dstZone);
		return node;
	}

	ImpType Res2Imp(ZoneType resIndex) const
	{
		ZoneType zoneId = Res2DstZone(resIndex);
		dbg_assert(IsConnected(zoneId));
		ImpType d = m_ResImpPerDstZone[zoneId];
		return d;
	}

	const network_info* m_NetworkInfoPtr = nullptr;

	ZoneType m_CurrSrcZoneTick = UNDEFINED_VALUE(ZoneType);
	ZoneType m_NrReachedZones = 0;

	OwningPtrSizedArray<ImpType>  m_ResImpPerDstZone;
	OwningPtrSizedArray<ZoneType> m_FoundYPerDstZone;
	my_vec_t<ZoneType>            m_FoundYPerRes;
	OwningPtrSizedArray<ZoneType> m_FoundResPerY;

	OwningPtrSizedArray<ZoneType> m_LastCommittedSrcZone;
	const euclid_location_t*      m_OrgZoneLocations = nullptr;
	euclid_location_t             m_OrgZoneLocation = UNDEFINED_VALUE(euclid_location_t);
	sqr_dist_t                    m_EuclidSqrDist = 0;
};

// *****************************************************************************
// BiNodeZoneConnector:
//   Per-origin record of the Pareto-optimal (imp, imp2) labels per destination
//   zone for the bi-criteria (pareto) variant -- issue #856. Commits arrive in
//   lexicographically nondecreasing (imp, imp2) order: the frontier accepts
//   labels in that order and parked endpoint candidates are keyed AND released
//   on the full pair. Mirroring the per-node rule of BiCriteriaDijkstraHeap, a
//   commit is therefore Pareto-optimal for its zone iff its imp2 strictly
//   improves on the zone's minimum committed imp2 (tick-stamped, so the reset
//   per origin is O(1)). Accepted commits are kept in commit order: they ARE
//   this origin's od rows. A zone owns a variable number of rows, so only the
//   sparse regime exists here, and per-origin counts are SizeT -- with fronts
//   they are not bounded by nrDstZones.
// *****************************************************************************
template <typename NodeType, typename ZoneType, typename ImpType>
struct BiNodeZoneConnector
{
	using network_info = NetworkInfo<NodeType, ZoneType, ImpType>;

	// One accepted od-row: the reached end point, its zone, the start point whose route was
	// accepted (StartPoint_rel and EndPoint_rel are attributes of the route), both criteria, and
	// the pooled label whose chain of parents is the row's LinkSet (undefined when not traced, #1325).
	struct CommitType { ZoneType y; ZoneType startPoint; ZoneType dstZone; ImpType imp, imp2; LabelIdx label; };

	void Init(const network_info& networkInfo, sqr_dist_t euclidSqrDist)
	{
		m_NetworkInfoPtr = &networkInfo;
		m_EuclidSqrDist = euclidSqrDist;
		if (!m_MinImp2PerDstZone && m_NetworkInfoPtr->nrDstZones)
		{
			m_MinImp2PerDstZone = OwningPtrSizedArray<ImpType>(m_NetworkInfoPtr->nrDstZones, dijkstra_scratch_init MG_DEBUG_ALLOCATOR_SRC("dijkstra: m_MinImp2PerDstZone"));
			m_LastCommittedSrcZone = OwningPtrSizedArray<ZoneType>(m_NetworkInfoPtr->nrDstZones, Undefined() MG_DEBUG_ALLOCATOR_SRC("dijkstra: bi m_LastCommittedSrcZone"));
			m_OrgZoneLocations = networkInfo.startPoints.Zone_location;
		}
	}

	void ResetSrc(ZoneType orgZone)
	{
		++m_CurrSrcZoneTick;
		m_Commits.clear();
		if (m_OrgZoneLocations)
			m_OrgZoneLocation = m_OrgZoneLocations[orgZone];
	}

	// Attempt to commit end point y with label (imp, imp2) whose route was seeded by startPoint;
	// see the struct comment for why the per-zone dominance test reduces to the imp2 comparison.
	// label only rides along to the row; it takes no part in the test.
	bool CommitY(ZoneType y, ZoneType startPoint, ImpType imp, ImpType imp2, LabelIdx label)
	{
		dms_assert(IsDefined(m_CurrSrcZoneTick));
		dms_assert(y < m_NetworkInfoPtr->nrY);
		ZoneType dstZone = m_NetworkInfoPtr->endPoints.Zone_rel ? m_NetworkInfoPtr->endPoints.Zone_rel[y] : y;
		dms_assert(dstZone < m_NetworkInfoPtr->nrDstZones);

		// euclid(): the same conservative straight-line prefilter as the scalar connector; see
		// the wrap-stays-conservative note at NodeZoneConnector::CommitY.
		if (m_OrgZoneLocations)
		{
			auto dstLocation = m_NetworkInfoPtr->endPoints.Zone_location[dstZone];
			auto sqrDist = SqrDist<sqr_dist_t>(dstLocation, m_OrgZoneLocation);
			if (sqrDist > m_EuclidSqrDist)
				return false;
		}

		if (m_LastCommittedSrcZone[dstZone] == m_CurrSrcZoneTick)
		{
			// relative epsilon-dominance (#1282): the same test as BiCriteriaDijkstraHeap::IsUndominated
			if (!Imp2Improves(imp2, m_MinImp2PerDstZone[dstZone], m_Imp2Epsilon))
				return false;
		}
		else
			m_LastCommittedSrcZone[dstZone] = m_CurrSrcZoneTick;

		m_MinImp2PerDstZone[dstZone] = imp2;
		m_Commits.push_back(CommitType{ y, startPoint, dstZone, imp, imp2, label });
		return true;
	}

	SizeT CommitCount() const { return m_Commits.size(); }

	Float64 m_Imp2Epsilon = 0.0; // relative epsilon of the second criterion for the per-zone test, set per origin together with the heap's (#1282)
	const CommitType& Commit(SizeT r) const { return m_Commits[r]; }

	const network_info* m_NetworkInfoPtr = nullptr;
	ZoneType m_CurrSrcZoneTick = UNDEFINED_VALUE(ZoneType);

	OwningPtrSizedArray<ImpType>  m_MinImp2PerDstZone;
	OwningPtrSizedArray<ZoneType> m_LastCommittedSrcZone;
	my_vec_t<CommitType>          m_Commits;

	const euclid_location_t* m_OrgZoneLocations = nullptr;
	euclid_location_t        m_OrgZoneLocation = UNDEFINED_VALUE(euclid_location_t);
	sqr_dist_t               m_EuclidSqrDist = 0;
};

// *****************************************************************************
// ResultInfo:
//   Bundles raw target pointers for output arrays to avoid repetitive
//   argument lists in ProcessDijkstra. Populated at call site, except the od_
//   pointers: those point into the row buffers of the origin at hand (OdRowBuffers),
//   so the per-origin stages write its rows from index 0, and they are null in the
//   ResultInfo that the call site passes. od_LinkSet says whether LinkSet is made.
// *****************************************************************************
template <typename ZoneType, typename ImpType, typename MassType>
struct ResultInfo {
	using ImpTypeArray = ImpType*;
	using ZoneTypeArray = ZoneType*;
	using MassTypeArray = MassType*;

	ImpTypeArray  od_ImpData = nullptr, od_AltLinkImp = nullptr, od_LinkAttr = nullptr;
	ZoneTypeArray od_SrcZoneIds = nullptr, od_DstZoneIds = nullptr;
	ZoneTypeArray od_StartPointIds = nullptr, od_EndPointIds = nullptr;
	bool          od_LinkSet = false;
	LinkType* node_TB = nullptr;

	ZoneTypeArray orgZone_NrDstZones = nullptr;
	MassTypeArray orgZone_Factor     = nullptr;
	MassTypeArray orgZone_Demand     = nullptr;
	MassTypeArray orgZone_SumImp     = nullptr;
	MassTypeArray orgZone_SumLinkAttr= nullptr;
	ImpTypeArray  orgZone_MaxImp     = nullptr;
	MassTypeArray dstZone_Factor     = nullptr;
	MassTypeArray dstZone_Supply     = nullptr;
	MassTypeArray LinkFlow           = nullptr;
};

// *****************************************************************************
// OdRowBuffers, OdRowQueues, OdRowSink (#1327):
//   The od rows of an origin are first written into the row buffers of its
//   worker (OdRowBuffers), which are reused for every origin of that worker and
//   only grow. OdRowSink then delivers them in the order of the origin zones,
//   without a counting pass: straight into the od attributes when all earlier
//   origins are written, and otherwise into the queues of the worker
//   (OdRowQueues), from which whoever has the turn writes them later
//   (ordered_turn in TileChannel.h). The od attributes are written through a
//   tile_appender each: a chain of tiles when the number of rows is known only
//   at the end (a sparse result without precalculated_NrDstZones), which the
//   attributes adopt once their domain has that count, and the tiles of the
//   attributes themselves otherwise. Each origin delivers the same number of
//   rows to every od attribute.
// *****************************************************************************
template <typename T>
T* RowBuffer(my_vec_t<T>& buffer, SizeT nrRows)
{
	if (buffer.size() < nrRows)
		buffer.resize(nrRows);
	return buffer.data();
}

template <typename ZoneType, typename ImpType, typename LinkType>
struct OdRowBuffers
{
	my_vec_t<ImpType>  imp, altImp, linkAttr;
	my_vec_t<ZoneType> srcZone, dstZone, startPoint, endPoint;
	my_vec_t<LinkType> links;      // LinkSet: the links of all rows, one row after the other
	my_vec_t<SizeT>    linkCounts; // LinkSet: the number of links of each row
};

template <typename ZoneType, typename ImpType, typename LinkType>
struct OdRowQueues
{
	row_queue<ImpType>  imp, altImp, linkAttr;
	row_queue<ZoneType> srcZone, dstZone, startPoint, endPoint;
	row_queue<LinkType> links;
	row_queue<SizeT>    linkCounts;
};

template <typename ZoneType, typename ImpType, typename LinkType>
struct OdRowSink
{
	using EdgeSeq = typename sequence_traits<LinkType>::container_type;
	using Buffers = OdRowBuffers<ZoneType, ImpType, LinkType>;
	using Queues  = OdRowQueues <ZoneType, ImpType, LinkType>;
	struct Record { Queues* queues = nullptr; SizeT nrRows = 0, nrLinks = 0; };

	explicit OdRowSink(SizeT nrOrgZones)
		: m_Turn(nrOrgZones)
	{}

	tile_appender<ImpType>  imp, altImp, linkAttr;
	tile_appender<ZoneType> srcZone, dstZone, startPoint, endPoint;
	tile_appender<EdgeSeq>  linkSet;

	// points the od_ members of res into buf, sized for nrRows rows, for the attributes that are made
	template <typename MassType>
	void PointInto(Buffers& buf, SizeT nrRows, ResultInfo<ZoneType, ImpType, MassType>& res) const
	{
		res.od_ImpData       = imp       .IsActive() ? RowBuffer(buf.imp       , nrRows) : nullptr;
		res.od_AltLinkImp    = altImp    .IsActive() ? RowBuffer(buf.altImp    , nrRows) : nullptr;
		res.od_LinkAttr      = linkAttr  .IsActive() ? RowBuffer(buf.linkAttr  , nrRows) : nullptr;
		res.od_SrcZoneIds    = srcZone   .IsActive() ? RowBuffer(buf.srcZone   , nrRows) : nullptr;
		res.od_DstZoneIds    = dstZone   .IsActive() ? RowBuffer(buf.dstZone   , nrRows) : nullptr;
		res.od_StartPointIds = startPoint.IsActive() ? RowBuffer(buf.startPoint, nrRows) : nullptr;
		res.od_EndPointIds   = endPoint  .IsActive() ? RowBuffer(buf.endPoint  , nrRows) : nullptr;
	}

	// once per origin zone, by its worker, after all its stages; nrLinks is the total of buf.linkCounts
	void Deliver(SizeT orgZone, Buffers& buf, SizeT nrRows, SizeT nrLinks)
	{
		m_Turn.Deliver(orgZone
		,	[&] { WriteRows(buf, nrRows); }
		,	[&] { Queues& queues = m_QueuesC.local(); EnqueueRows(queues, buf, nrRows, nrLinks); return Record{ &queues, nrRows, nrLinks }; }
		,	[this](const Record& record) { DrainRows(*record.queues, record.nrRows, record.nrLinks); }
		);
	}

	// after the run, without precalculated count: cuts the chains and returns the number of rows
	SizeT FinishChains()
	{
		SizeT nrRows = UNDEFINED_VALUE(SizeT);
		ForEach([&nrRows](auto& appender)
			{
				SizeT n = appender.FinishChain();
				MG_CHECK(!IsDefined(nrRows) || n == nrRows);
				nrRows = n;
			}
		);
		return nrRows;
	}
	// after the run, with the count known beforehand: every row of every attribute must be written
	void CloseDirect()
	{
		ForEach([](auto& appender)
			{
				appender.Close();
				MG_CHECK(appender.IsComplete());
			}
		);
	}

private:
	template <typename Func>
	void ForEach(Func&& func)
	{
		if (imp       .IsActive()) func(imp);
		if (altImp    .IsActive()) func(altImp);
		if (linkAttr  .IsActive()) func(linkAttr);
		if (srcZone   .IsActive()) func(srcZone);
		if (dstZone   .IsActive()) func(dstZone);
		if (startPoint.IsActive()) func(startPoint);
		if (endPoint  .IsActive()) func(endPoint);
		if (linkSet   .IsActive()) func(linkSet);
	}

	void WriteRows(Buffers& buf, SizeT nrRows)
	{
		if (imp       .IsActive()) imp       .Append(buf.imp       .data(), nrRows);
		if (altImp    .IsActive()) altImp    .Append(buf.altImp    .data(), nrRows);
		if (linkAttr  .IsActive()) linkAttr  .Append(buf.linkAttr  .data(), nrRows);
		if (srcZone   .IsActive()) srcZone   .Append(buf.srcZone   .data(), nrRows);
		if (dstZone   .IsActive()) dstZone   .Append(buf.dstZone   .data(), nrRows);
		if (startPoint.IsActive()) startPoint.Append(buf.startPoint.data(), nrRows);
		if (endPoint  .IsActive()) endPoint  .Append(buf.endPoint  .data(), nrRows);
		if (linkSet   .IsActive()) WriteLinkSetRows(buf.links.data(), buf.linkCounts.data(), nrRows);
	}
	void WriteLinkSetRows(const LinkType* links, const SizeT* linkCounts, SizeT nrRows)
	{
		for (SizeT r = 0; r != nrRows; ++r)
		{
			linkSet.AppendSeq(links, linkCounts[r]);
			links += linkCounts[r];
		}
	}

	void EnqueueRows(Queues& queues, Buffers& buf, SizeT nrRows, SizeT nrLinks)
	{
		if (imp       .IsActive()) queues.imp       .Push(buf.imp       .data(), nrRows);
		if (altImp    .IsActive()) queues.altImp    .Push(buf.altImp    .data(), nrRows);
		if (linkAttr  .IsActive()) queues.linkAttr  .Push(buf.linkAttr  .data(), nrRows);
		if (srcZone   .IsActive()) queues.srcZone   .Push(buf.srcZone   .data(), nrRows);
		if (dstZone   .IsActive()) queues.dstZone   .Push(buf.dstZone   .data(), nrRows);
		if (startPoint.IsActive()) queues.startPoint.Push(buf.startPoint.data(), nrRows);
		if (endPoint  .IsActive()) queues.endPoint  .Push(buf.endPoint  .data(), nrRows);
		if (linkSet   .IsActive())
		{
			queues.linkCounts.Push(buf.linkCounts.data(), nrRows);
			queues.links     .Push(buf.links     .data(), nrLinks);
		}
	}

	template <typename V>
	static void Drain(row_queue<V>& queue, tile_appender<V>& appender, SizeT nrRows)
	{
		queue.Pop(nrRows, [&appender](const V* first, SizeT n) { appender.Append(first, n); });
	}
	template <typename V>
	static V* PopInto(row_queue<V>& queue, my_vec_t<V>& buffer, SizeT n)
	{
		V* result = RowBuffer(buffer, n);
		V* curr = result;
		queue.Pop(n, [&curr](const V* first, SizeT m) { curr = std::copy(first, first + m, curr); });
		return result;
	}
	void DrainRows(Queues& queues, SizeT nrRows, SizeT nrLinks)
	{
		if (imp       .IsActive()) Drain(queues.imp       , imp       , nrRows);
		if (altImp    .IsActive()) Drain(queues.altImp    , altImp    , nrRows);
		if (linkAttr  .IsActive()) Drain(queues.linkAttr  , linkAttr  , nrRows);
		if (srcZone   .IsActive()) Drain(queues.srcZone   , srcZone   , nrRows);
		if (dstZone   .IsActive()) Drain(queues.dstZone   , dstZone   , nrRows);
		if (startPoint.IsActive()) Drain(queues.startPoint, startPoint, nrRows);
		if (endPoint  .IsActive()) Drain(queues.endPoint  , endPoint  , nrRows);
		if (linkSet   .IsActive())
		{
			// the links of a row can lie in two blocks of the queue, so they are gathered first
			const SizeT*    linkCounts = PopInto(queues.linkCounts, m_DrainLinkCounts, nrRows);
			const LinkType* links      = PopInto(queues.links     , m_DrainLinks     , nrLinks);
			WriteLinkSetRows(links, linkCounts, nrRows);
		}
	}

	ordered_turn<Record>   m_Turn;
	dms_combinable<Queues> m_QueuesC;
	my_vec_t<SizeT>        m_DrainLinkCounts; // used by whoever has the turn, one at a time
	my_vec_t<LinkType>     m_DrainLinks;
};

// *****************************************************************************
// UpdateALW:
//   Traverses accepted tree(s) for an origin to accumulate alternative
//   link-based metrics (e.g., alternative impedance or link attribute).
//   Works in-place over node arrays then maps node results back to OD
//   result layout via NodeZoneConnector.
// *****************************************************************************
template <typename NodeType, typename LinkType, typename ZoneType, typename ImpType>
void UpdateALW(const NetworkInfo<NodeType, ZoneType, ImpType>& ni, const OwningDijkstraHeap<NodeType, LinkType, ZoneType, ImpType>& dh, 
	const TreeRelations& tr, const NodeZoneConnector<NodeType, LinkType, ZoneType, ImpType>& nzc,
	const ImpType* altLinkWeights, bool altLinkWeightsHasVoidDomain, ZoneType orgZone, ZoneType zonalResultCount, SizeT resultCountBase, ImpType* nodeALW, ImpType* altLinkImp)
{
	assert(nodeALW);
	assert(dh.m_TraceBackDataPtr);

	// Walk each root(s) induced by origin start points
	for (ZoneType startPointIndex = ni.orgZone_startPoint_inv.FirstOrSame(orgZone); IsDefined(startPointIndex); startPointIndex = ni.orgZone_startPoint_inv.NextOrNone(startPointIndex))
	{
		NodeType node = LookupOrSame(ni.startPoints.Node_rel, startPointIndex);
		assert(node < ni.nrV);

		auto currNodePtr = &tr.m_TreeNodes[node];
		if (currNodePtr->GetParent())
			continue;

		nodeALW[node] = 0;

		while ((currNodePtr = tr.WalkDepthFirst_TopDown(currNodePtr)))
		{
			assert(currNodePtr && currNodePtr->GetParent());
			node = tr.NrOfNode(currNodePtr);
			assert(node < ni.nrV);

			LinkType currLink = dh.m_TraceBackDataPtr[node];
			NodeType prevNode = tr.NrOfNode(currNodePtr->GetParent());
			assert(currLink < ni.nrE);
			assert(prevNode < ni.nrV);
			nodeALW[node] = altLinkWeights[altLinkWeightsHasVoidDomain ? 0 : currLink] + nodeALW[prevNode];
		}
	}

	// Map node-based accumulations to OD indexed result arrays
	if (altLinkImp) {
		auto currPtr = altLinkImp + resultCountBase;
		for (ZoneType j = 0; j != zonalResultCount; ++j)
		{
			NodeType node = nzc.Res2EndNode(j);
			assert(!IsDefined(node) || node < ni.nrV);
			*currPtr++ = IsDefined(node) ? nodeALW[node] : UNDEFINED_VALUE(ImpType);
		}
	}
}

// *****************************************************************************
// InteractionParams:
//   Read-only per-run deterrence and mass parameters of the interaction stage,
//   bundled so the per-origin stage functions below keep readable signatures.
//   Void-domain singleton masses/alphas are already folded into orgMass/orgAlpha
//   by ProcessDijkstra; the corresponding pointers are then null.
// *****************************************************************************
template <typename ImpType, typename MassType, typename ParamType>
struct InteractionParams
{
	const ImpType*  orgMinImp; bool orgMinImpHasVoidDomain;
	const ImpType*  dstMinImp; bool dstMinImpHasVoidDomain;
	const MassType* tgOrgMass;
	const MassType* tgDstMass; bool tgDstMassHasVoidDomain;
	const ParamType* tgOrgAlpha;
	MassType  orgMass;
	ParamType orgAlpha;
	ParamType tgBetaDecay, tgAlphaLogit, tgBetaLogit, tgGammaLogit;
	bool tgBetaDecayIsZero, tgBetaDecayIsOne;
};

// *****************************************************************************
// WriteZonalResults:
//   Per-origin emission of the od-indexed arrays (dense or sparse regime) into
//   the row buffers of the origin, from row 0. nrRows is the number of rows the
//   origin delivers: zonalResultCount, or with precalculated_NrDstZones the count
//   given for it, whose rows beyond the zones reached are written undefined.
// *****************************************************************************
template <typename NodeType, typename LinkType, typename ZoneType, typename ImpType, typename MassType>
void WriteZonalResults(const NetworkInfo<NodeType, ZoneType, ImpType>& ni
,	const NodeZoneConnector<NodeType, LinkType, ZoneType, ImpType>& nzc
,	const OwningDijkstraHeap<NodeType, LinkType, ZoneType, ImpType>& dh
,	DijkstraFlag df, ZoneType orgZone, ZoneType zonalResultCount, SizeT nrRows
,	const ResultInfo<ZoneType, ImpType, MassType>& res)
{
	const SizeT resultCountBase = 0;
	SizeT nrUndefinedRows = 0; // rows that a precalculated count reserved for this origin beyond the zones it reached
	if (zonalResultCount != nrRows)
	{
		MG_CHECK(flags(df & DijkstraFlag::PrecalculatedNrDstZones));
		if (zonalResultCount > nrRows)
			throwDmsErrF("precalculated_NrDstZones: origin zone {} reaches {} destination zones, more than the {} given for it"
			,	orgZone, zonalResultCount, nrRows);
		nrUndefinedRows = nrRows - zonalResultCount;
	}

	dms_assert(orgZone < ni.nrOrgZones);

	// Write OD-based arrays
	if (nzc.IsDense())
	{
		if (res.od_ImpData)
		{
			dms_assert(zonalResultCount <= ni.nrDstZones);
			fast_copy_no_alias(nzc.m_ResImpPerDstZone.begin(), nzc.m_ResImpPerDstZone.begin() + zonalResultCount, res.od_ImpData + resultCountBase);
		}
		if (res.od_DstZoneIds)
		{
			auto dstZonePtr = res.od_DstZoneIds + resultCountBase + zonalResultCount;
			ZoneType c = zonalResultCount;
			while (c)
				*--dstZonePtr = --c;
		}
		if (res.od_EndPointIds)
		{
			auto endPointPtr = res.od_EndPointIds + resultCountBase + zonalResultCount;
			ZoneType c = zonalResultCount;
			while (c)
				*--endPointPtr = nzc.DstZone2EndPoint(--c);
		}
		// The accepted route's origin was recorded on the arrival NODE during the
		// traversal, so go through the end node rather than through the end point.
		// DstZone2EndNode, not Res2EndNode: here the result index IS the dst zone
		// (see the CAUTION at Res2EndPoint). Unreached zones still own a row and get
		// an undefined start point, matching their undefined impedance.
		if (res.od_StartPointIds)
		{
			auto startPointPtr = res.od_StartPointIds + resultCountBase + zonalResultCount;
			ZoneType c = zonalResultCount;
			while (c)
				*--startPointPtr = dh.StartPointOf(nzc.DstZone2EndNode(--c));
		}
	}
	else
	{
		if (res.od_ImpData)
		{
			auto currPtr = res.od_ImpData + resultCountBase;
			for (ZoneType resIndex = 0; resIndex != zonalResultCount; ++resIndex)
				*currPtr++ = nzc.Res2Imp(resIndex);
		}
		if (res.od_DstZoneIds) {
			auto currPtr = res.od_DstZoneIds + resultCountBase;
			for (ZoneType resIndex = 0; resIndex != zonalResultCount; ++resIndex)
				*currPtr++ = nzc.Res2DstZone(resIndex);
		}
		if (res.od_EndPointIds) {
			auto currPtr = res.od_EndPointIds + resultCountBase;
			for (ZoneType resIndex = 0; resIndex != zonalResultCount; ++resIndex)
				*currPtr++ = nzc.Res2EndPoint(resIndex);
		}
		// See the dense counterpart above: the origin of the accepted route is read
		// from the arrival node. Every sparse row is a reached zone, so the end node
		// is defined here.
		if (res.od_StartPointIds) {
			auto currPtr = res.od_StartPointIds + resultCountBase;
			for (ZoneType resIndex = 0; resIndex != zonalResultCount; ++resIndex)
				*currPtr++ = dh.StartPointOf(nzc.Res2EndNode(resIndex));
		}
	}
	if (res.od_SrcZoneIds)
	{
		auto currPtr = res.od_SrcZoneIds + resultCountBase;
		fast_fill(currPtr, currPtr + zonalResultCount, orgZone);
	}

	// The rows that a precalculated count reserved beyond the zones reached are undefined, as the wiki
	// (Impedance-options) promises; they were left as allocated. The later stages write the rows of the
	// reached zones only, so od_AltLinkImp and od_LinkAttr are filled here as well.
	if (nrUndefinedRows)
	{
		SizeT first = resultCountBase + zonalResultCount, last = first + nrUndefinedRows;
		auto fillUndefined = [first, last]<typename V>(V* data)
		{
			if (data)
				fast_fill(data + first, data + last, UNDEFINED_VALUE(V));
		};
		fillUndefined(res.od_ImpData);
		fillUndefined(res.od_AltLinkImp);
		fillUndefined(res.od_LinkAttr);
		fillUndefined(res.od_SrcZoneIds);
		fillUndefined(res.od_DstZoneIds);
		fillUndefined(res.od_StartPointIds);
		fillUndefined(res.od_EndPointIds);
	}

	if (res.orgZone_NrDstZones)
		res.orgZone_NrDstZones[orgZone] = nzc.NrReachedZones();
}

// *****************************************************************************
// AccumulateInteraction:
//   Per-origin interaction / trip-distribution stage: derives the deterrence
//   potential per reached destination, the origin aggregates (D_i, M_ix, SumImp,
//   SumLinkAttr, MaxImp), the shared destination aggregates (C_j, M_xj,
//   accumulated per worker), and back-propagates the interaction demand onto the
//   links of the accepted tree (link flow, accumulated per worker).
//   dImpIsAltBased tells whether d_vj holds tree-accumulated alternative
//   impedances (then endpoint offsets are NOT re-added) or plain node distances.
// *****************************************************************************
template <typename NodeType, typename LinkType, typename ZoneType, typename ImpType, typename MassType, typename ParamType>
void AccumulateInteraction(const InteractionParams<ImpType, MassType, ParamType>& ip
,	const NetworkInfo<NodeType, ZoneType, ImpType>& ni
,	const Inverted_rel<ZoneType>& node_endPoint_inv
,	const NodeZoneConnector<NodeType, LinkType, ZoneType, ImpType>& nzc
,	OwningDijkstraHeap<NodeType, LinkType, ZoneType, ImpType>& dh
,	TreeRelations& tr
,	DijkstraFlag df, ZoneType orgZone, ZoneType zonalResultCount
,	const ImpType* d_vj, const ImpType* la_vj, bool dImpIsAltBased
,	my_vec_t<ImpType>& pot_ij
,	my_vec_t<MassType>& resLinkFlow
,	my_vec_t<MassType>& resDstFactor, my_vec_t<MassType>& resDstSupply // per worker, summed after the loop over the origins
,	const ResultInfo<ZoneType, ImpType, MassType>& res)
{
	auto& nodeALW = dh.m_AltLinkWeight;

	dms_assert(orgZone < ni.nrOrgZones);

	Float64 totalPotential = 0;
	ImpType maxImp = 0;

	if (flags(df & DijkstraFlag::Calc_pot_ij))
		vector_zero_n_reuse(pot_ij, zonalResultCount);
	for (SizeT j = 0; j != zonalResultCount; ++j)
	{
		ZoneType dstZone = nzc.Res2DstZone(j);
		dms_assert(dstZone < ni.nrDstZones);
		NodeType node = nzc.DstZone2EndNode(dstZone);
		if (!IsDefined(node))
			continue;
		dms_assert(node < ni.nrV);
		Float64 impedance = d_vj[node];
		if (ni.endPoints.Impedances && !dImpIsAltBased)
			impedance += ni.endPoints.Impedances[nzc.DstZone2EndPoint(dstZone)]; // an attribute of the end points, not of the zones (the consumer GEO-32 left)

		if (ip.orgMinImp) MakeMax(impedance, ip.orgMinImp[ip.orgMinImpHasVoidDomain ? 0 : orgZone]);
		if (ip.dstMinImp) MakeMax(impedance, ip.dstMinImp[ip.dstMinImpHasVoidDomain ? 0 : dstZone]);

		if (impedance <= 0 && !ip.tgBetaDecayIsZero)
			continue;

		MakeMax(maxImp, (ImpType)impedance);
		if (!flags(df & DijkstraFlag::Interaction))
			continue;

		Float64 potential = 1.0;
		if (!ip.tgBetaDecayIsZero)
		{
			if (ip.tgBetaDecayIsOne)
				potential = 1.0 / impedance;
			else
				potential = exp(log(impedance) * -ip.tgBetaDecay);
		}
		if (flags(df & DijkstraFlag::DistLogit))
		{
			if (impedance > 0)
				potential = 1.0 / (1.0 + exp(ip.tgAlphaLogit + ip.tgBetaLogit * log(impedance) + ip.tgGammaLogit * impedance));
			else if (ip.tgBetaLogit == 0)
				potential = 1.0 / (1.0 + exp(ip.tgAlphaLogit + ip.tgGammaLogit * impedance));
			else if (ip.tgBetaLogit < 0)
				potential = 0;
		}
		if (flags(df & DijkstraFlag::Calc_pot_ij))
		{
			dms_assert(j < pot_ij.size());
			pot_ij[j] = potential;
		}

		if (ip.tgDstMass)
			potential *= ip.tgDstMass[ip.tgDstMassHasVoidDomain ? 0 : dstZone];
		totalPotential += potential;
	}
	if (res.orgZone_MaxImp)
		res.orgZone_MaxImp[orgZone] = maxImp;

	// Only MaxImp was asked for; the potentials below are not needed.
	if (!flags(df & DijkstraFlag::Interaction))
		return;

	if (res.orgZone_Factor)
		res.orgZone_Factor[orgZone] = totalPotential;

	if (totalPotential)
	{
		Float64 balancingFactor = ip.orgMass;
		if (ip.tgOrgMass)
			balancingFactor = ip.tgOrgMass[orgZone];
		auto orgAlphaCopy = ip.orgAlpha;
		if (ip.tgOrgAlpha)
		{
			orgAlphaCopy = ip.tgOrgAlpha[orgZone];
			MG_USERCHECK(orgAlphaCopy >= 0.0);
		}
		if (orgAlphaCopy != 0.0)
		{
			if (orgAlphaCopy == 1.0)
				balancingFactor *= totalPotential;
			else
				balancingFactor *= exp(log(totalPotential) * orgAlphaCopy);
		}

		if (res.orgZone_Demand)
			res.orgZone_Demand[orgZone] = balancingFactor;
		balancingFactor /= totalPotential;

		if (flags(df & DijkstraFlag::Calc_pot_ij))
		{
			Float64 sumImp = 0.0, sumLinkAttr = 0.0;
			for (ZoneType j = 0; j != zonalResultCount; ++j)
			{
				dms_assert(j < pot_ij.size());
				pot_ij[j] *= balancingFactor;

				ZoneType dstZone = nzc.Res2DstZone(j);
				dms_assert(dstZone < ni.nrDstZones);
				if (res.dstZone_Factor)
				{
					dms_assert(dstZone < resDstFactor.size());
					resDstFactor[dstZone] += pot_ij[j];
				}
				if (res.dstZone_Supply || (flags(df & (DijkstraFlag::ProdLinkFlow | DijkstraFlag::ProdOrgSumImp | DijkstraFlag::ProdOrgSumLinkAttr))))
				{
					if (ip.tgDstMass)
						pot_ij[j] *= ip.tgDstMass[ip.tgDstMassHasVoidDomain ? 0 : dstZone];
					if (res.dstZone_Supply)
					{
						dms_assert(dstZone < resDstSupply.size());
						resDstSupply[dstZone] += pot_ij[j];
					}
				}

				NodeType node = nzc.DstZone2EndNode(dstZone);
				if (!IsDefined(node))
					continue;
				dms_assert(node < ni.nrV);

				if (res.orgZone_SumImp)
				{
					Float64 impedance = d_vj[node];
					sumImp += impedance * pot_ij[j];
				}
				if (res.orgZone_SumLinkAttr)
				{
					Float64 lAttr = la_vj ? la_vj[node] : 0.0;
					sumLinkAttr += lAttr * pot_ij[j];
				}
			}
			if (res.orgZone_SumImp)
				res.orgZone_SumImp[orgZone] = sumImp;
			if (res.orgZone_SumLinkAttr)
				res.orgZone_SumLinkAttr[orgZone] = sumLinkAttr;
		}
	}
	else
	{
		if (res.orgZone_Demand)
			res.orgZone_Demand[orgZone] = 0.0;
		if (res.orgZone_SumImp)
			res.orgZone_SumImp[orgZone] = 0.0;
		if (res.orgZone_SumLinkAttr)
			res.orgZone_SumLinkAttr[orgZone] = 0.0;
	}

	// Link flow assignment
	if (res.LinkFlow && totalPotential)
	{
		assert(dh.m_TraceBackDataPtr);

		// Each tree of this origin is walked once, from its root. A start point that another start
		// point of the zone reached more cheaply hangs in that one's tree and has a parent: walking
		// up from it ran on through the rest of that tree, as did a second start point on the same
		// node, and both added the potentials and the link flows of those nodes twice. UpdateALW
		// skips the former likewise.
		auto isFirstRootOfOrigin = [&](ZoneType startPointIndex, NodeType node) -> bool
		{
			if (tr.m_TreeNodes[node].GetParent())
				return false;
			for (ZoneType prev = ni.orgZone_startPoint_inv.FirstOrSame(orgZone); prev != startPointIndex; prev = ni.orgZone_startPoint_inv.NextOrNone(prev))
				if (LookupOrSame(ni.startPoints.Node_rel, prev) == node)
					return false;
			return true;
		};

		// Reuse nodeALW (dh.m_AltLinkWeight) as the per-node flow accumulator; its
		// alt-impedance contents have already been consumed by UpdateALW and by the
		// potential loop above. Zero only the nodes this origin's trees actually
		// reach -- the walk stops at the root, whose accumulator is written but never
		// read (no link hangs above it), so leaving it stale is deliberate.
		for (ZoneType startPointIndex = ni.orgZone_startPoint_inv.FirstOrSame(orgZone); IsDefined(startPointIndex); startPointIndex = ni.orgZone_startPoint_inv.NextOrNone(startPointIndex))
		{
			NodeType currNode = ni.startPoints.Node_rel ? ni.startPoints.Node_rel[startPointIndex] : startPointIndex;
			if (!isFirstRootOfOrigin(startPointIndex, currNode))
				continue;
			treenode_pointer currNodePtr = &tr.m_TreeNodes[currNode];

			for (currNodePtr = tr.MostDown(currNodePtr); currNodePtr->GetParent(); currNodePtr = tr.WalkDepthFirst_BottomUp(currNodePtr))
			{
				NodeType n = tr.NrOfNode(currNodePtr);
				dms_assert(n < ni.nrV);
				nodeALW[n] = 0;
			}
		}

		// Bottom-up accumulation
		for (ZoneType startPointIndex = ni.orgZone_startPoint_inv.FirstOrSame(orgZone); IsDefined(startPointIndex); startPointIndex = ni.orgZone_startPoint_inv.NextOrNone(startPointIndex))
		{
			NodeType currNode = ni.startPoints.Node_rel ? ni.startPoints.Node_rel[startPointIndex] : startPointIndex;
			if (!isFirstRootOfOrigin(startPointIndex, currNode))
				continue;
			treenode_pointer currNodePtr = &tr.m_TreeNodes[currNode];

			for (currNodePtr = tr.MostDown(currNodePtr); currNodePtr->GetParent(); currNodePtr = tr.WalkDepthFirst_BottomUp(currNodePtr))
			{
				currNode = tr.NrOfNode(currNodePtr);
				dms_assert(currNode < ni.nrV);
				MassType* flowPtr = &nodeALW[currNode];
				ZoneType y = node_endPoint_inv.FirstOrSame(currNode);
				while (IsDefined(y))
				{
					dms_assert(y < ni.nrY);
					ZoneType j = nzc.Y2Res(y);
					dms_assert(!IsDefined(j) || j < pot_ij.size());
					if (IsDefined(j))
						*flowPtr += pot_ij[j];
					y = node_endPoint_inv.NextOrNone(y);
				}
				NodeType prevNode = tr.NrOfNode(currNodePtr->GetParent());
				LinkType currLink = dh.m_TraceBackDataPtr[currNode];
				MassType flow = *flowPtr;
				dms_assert(prevNode < ni.nrV);
				dms_assert(currLink < ni.nrE);
				dms_assert(resLinkFlow.size() == ni.nrE);
				nodeALW[prevNode] += flow;
				resLinkFlow[currLink] += flow;
			}
		}
	}
}

// *****************************************************************************
// WriteLinkSets:
//   Per-origin reconstruction of the route (as a link sequence) for every od
//   result row, by walking the per-node traceback from the arrival node to the
//   root, into the row buffers of the origin: the links of all rows one after
//   another, and the number per row. An unreached row, and a row that a
//   precalculated count reserved beyond the zones reached, gets no links, so
//   its sequence stays empty. Returns the number of links. The buffers belong
//   to the worker, so no lock is taken; the sequences were allocated under a
//   shared lock until #1327, and before GEO-A39 per od row.
// *****************************************************************************
template <typename NodeType, typename LinkType, typename ZoneType, typename ImpType>
SizeT WriteLinkSets(const GraphInfo<NodeType, LinkType, ImpType>& graph
,	const NodeZoneConnector<NodeType, LinkType, ZoneType, ImpType>& nzc
,	const OwningDijkstraHeap<NodeType, LinkType, ZoneType, ImpType>& dh
,	ZoneType zonalResultCount, SizeT nrRows
,	my_vec_t<LinkType>& links, my_vec_t<SizeT>& linkCountBuffer)
{
	assert(dh.m_TraceBackDataPtr);
	assert(zonalResultCount <= nrRows);

	links.clear();
	SizeT* linkCounts = RowBuffer(linkCountBuffer, nrRows);
	for (ZoneType j = 0; j != zonalResultCount; ++j)
	{
		SizeT rowBegin = links.size();
		NodeType walk = nzc.Res2EndNode(j);
		if (IsDefined(walk))
			while (true)
			{
				LinkType currLink = dh.m_TraceBackDataPtr[walk];
				if (!IsDefined(currLink))
					break;
				if (graph.linkF2Data[currLink] == walk)
					walk = graph.linkF1Data[currLink];
				else
					walk = graph.linkF2Data[currLink];
				links.push_back(currLink);
			}
		linkCounts[j] = links.size() - rowBegin;
	}
	std::fill(linkCounts + zonalResultCount, linkCounts + nrRows, SizeT(0));
	return links.size();
}

// *****************************************************************************
// ProcessDijkstra:
//   The central algorithm performing (potentially parallel) per-origin
//   shortest path expansions, recording required metrics, computing
//   interaction potentials, and writing OD or aggregated zone outputs.
//
//   Key steps per origin:
//     1. Initialize heap, TreeRelations (if needed), NodeZoneConnector.
//     2. Insert all start nodes with optional start offsets.
//     3. Extract-min loop over heap finalizing nodes (standard Dijkstra).
//     4. Queue/commit endpoints (with optional endpoint impedance).
//     5. Apply mass or max-impedance cuts.
//     6. After termination: write OD results (dense or sparse).
//     7. Optional: alt impedance / link attr accumulation.
//     8. Optional: interaction potential and link-flow derivation.
//     9. Optional: reconstruct per-OD link sets.
//
//   Concurrency: Each origin is processed independently in parallel_for.
// *****************************************************************************
template <typename NodeType, typename LinkType, typename ZoneType, typename ImpType, typename MassType, typename ParamType>
SizeT ProcessDijkstra(TreeItemDualRef& resultHolder
,	const NetworkInfo<NodeType, ZoneType, ImpType>& ni
,	const ImpType * orgMaxImpedances, bool orgMaxImpedancesHasVoidDomain
,	const MassType* srcMassLimitPtr, bool srcMassLimitHasVoidDomain
,	const MassType* dstMassPtr, bool dstMassHasVoidDomain
,   sqr_dist_t euclidicSqrDist

,	const GraphInfo<NodeType, LinkType, ImpType>& graph
,	const Inverted_rel<ZoneType>& node_endPoint_inv

,	DijkstraFlag df

,	const ImpType * altLinkWeights, bool altLinkWeightsHasVoidDomain
,	const ImpType*  linkAttr,       bool linkAttrHasVoidDomain
,	const ImpType * orgMinImp, bool orgMinImpHasVoidDomain
,	const ImpType * dstMinImp, bool dstMinImpHasVoidDomain
,	const MassType* tgOrgMass, bool tgOrgMassHasVoidDomain
,	const MassType* tgDstMass, bool tdDstMassHasVoidDomain
,   const ParamType tgBetaDecay
,	const ParamType tgAlphaLogit
,	const ParamType tgBetaLogit
,	const ParamType tgGammaLogit
,   const ParamType* tgOrgAlpha, bool tgOrgAlphaHasVoidDomain
,	const ZoneType* precalculatedNrDstZones // the rows per origin given by precalculated_NrDstZones, or null
,	OdRowSink<ZoneType, ImpType, LinkType>* sink // where the od rows go, or null when no od attribute is made
,	ResultInfo<ZoneType, ImpType, MassType>&& res
,	CharPtr   actionMsg
)
{
	DBG_START("ProcessDijkstra", actionMsg, MG_DEBUG_DIJKSTRA);

	Timer processTimer;
	std::atomic<SizeT> resultCount = 0, zoneCount = 0;
	auto itemRefStr = resultHolder.GetProgressPrefix(); // #795: names the config item, also for an intermediate result
	CharPtr itemRef = itemRefStr.c_str();

	// The alternative impedances and the link attributes arrive as begin() of their link attribute, which is null
	// for an empty link set (#1395). So their flags tell whether the operator has them, not their pointers (#1402).
	const bool useAltLinkImp = flags(df & DijkstraFlag::UseAltLinkImp);
	const bool useLinkAttr   = flags(df & DijkstraFlag::UseLinkAttr);
	assert(useAltLinkImp ? (altLinkWeights || ni.nrE == 0) : !altLinkWeights);
	assert(useLinkAttr   ? (linkAttr       || ni.nrE == 0) : !linkAttr);
	assert(useAltLinkImp || !(sink && sink->altImp.IsActive()));
	assert(res.od_LinkSet == (sink && sink->linkSet.IsActive()));

	bool tgBetaDecayIsZero = (tgBetaDecay == 0.0);
	bool tgBetaDecayIsOne  = (tgBetaDecay == 1.0);
	bool tgBetaDecayIsZeroOrOne = tgBetaDecayIsZero || tgBetaDecayIsOne;
	bool useSrcZoneStamps = flags(df & DijkstraFlag::SparseResult) && flags(df & DijkstraFlag::OD);
	bool useTraceBack = (useAltLinkImp || useLinkAttr || res.od_LinkSet || res.LinkFlow || (flags(df & DijkstraFlag::VerboseLogging) && !res.node_TB));
	// od:StartPoint_rel is the only consumer of origin-side provenance, so the per-node array is
	// allocated only when that member is actually produced.
	bool useStartPointProvenance = sink && sink->startPoint.IsActive();

	// Thread-local combinables (one copy per worker thread)
	dms_combinable<NodeZoneConnector<NodeType, LinkType, ZoneType, ImpType>> nzcC;
	dms_combinable<OwningDijkstraHeap<NodeType, LinkType, ZoneType, ImpType>> dhC;
	dms_combinable<TreeRelations> trC;
	dms_combinable< my_vec_t<ImpType>> pot_ijC;
	dms_combinable<OdRowBuffers<ZoneType, ImpType, LinkType>> rowBufC;

	dms_combinable<my_vec_t<MassType> >  resLinkFlowC;
	dms_combinable<my_vec_t<MassType> >  resDstFactorC, resDstSupplyC;

	// Default masses if void-domain singletons
	MassType orgMass = 1.0; if (tgOrgMass && tgOrgMassHasVoidDomain)
	{
		orgMass = tgOrgMass[0]; tgOrgMass = nullptr; tgOrgMassHasVoidDomain = false;
	}

	ParamType orgAlpha = 0.0;
	if (tgOrgAlpha && tgOrgAlphaHasVoidDomain)
	{
		orgAlpha = tgOrgAlpha[0]; tgOrgAlpha = nullptr; tgOrgAlphaHasVoidDomain = false;
		MG_USERCHECK(orgAlpha >= 0.0);
	}

	InteractionParams<ImpType, MassType, ParamType> ip{
		orgMinImp, orgMinImpHasVoidDomain
	,	dstMinImp, dstMinImpHasVoidDomain
	,	tgOrgMass
	,	tgDstMass, tdDstMassHasVoidDomain
	,	tgOrgAlpha
	,	orgMass, orgAlpha
	,	tgBetaDecay, tgAlphaLogit, tgBetaLogit, tgGammaLogit
	,	tgBetaDecayIsZero, tgBetaDecayIsOne };

	auto orgZoneTask =
		[=,
		&resultHolder,
		&ni, &graph, &node_endPoint_inv, &zoneCount, &resultCount, &processTimer,
		&nzcC, &dhC, &trC, &pot_ijC, &rowBufC, &resLinkFlowC, &resDstFactorC, &resDstSupplyC,
		&res
		](ZoneType orgZone)
		{
			CancelIfOutOfInterest(resultHolder.GetNew());
			if (CancelableFrame::CurrActiveCanceled())
				return;

			auto& nzc = nzcC.local();
			auto& dh = dhC.local();
			TreeRelations& tr = trC.local();
			auto& nodeALW = dh.m_AltLinkWeight;
			auto& nodeLA = dh.m_LinkAttr;
			auto& resLinkFlow = resLinkFlowC.local();
			auto& resDstFactor = resDstFactorC.local();
			auto& resDstSupply = resDstSupplyC.local();
			if (res.dstZone_Factor && resDstFactor.empty())
				resDstFactor.resize(ni.nrDstZones, 0);
			if (res.dstZone_Supply && resDstSupply.empty())
				resDstSupply.resize(ni.nrDstZones, 0);

			assert(orgZone < ni.nrOrgZones);
			assert(dh.Empty());

			// One-time initialization of thread-local structures
			if (!nzc.m_ResImpPerDstZone)
			{
				nzc.Init(ni, df, euclidicSqrDist);
				dh.Init(ni.nrV, useSrcZoneStamps, useTraceBack, useStartPointProvenance);
			}

			bool trIsUsed = false;
			if (useAltLinkImp || res.LinkFlow || useLinkAttr)
			{
				tr.InitNodes(ni.nrV);
				trIsUsed = true;
				if (useAltLinkImp || res.LinkFlow)
				{
					if (!nodeALW)
						nodeALW = OwningPtrSizedArray<ImpType>(ni.nrV, dijkstra_scratch_init MG_DEBUG_ALLOCATOR_SRC("dijkstra: nodeALW"));
					if (res.LinkFlow)
						resLinkFlow.resize(ni.nrE, 0);
				}
				if (useLinkAttr)
				{
					if (!nodeLA)
						nodeLA = OwningPtrSizedArray<ImpType>(ni.nrV, dijkstra_scratch_init MG_DEBUG_ALLOCATOR_SRC("dijkstra: nodeLA"));
				}
			}

			if (res.node_TB)
			{
				assert(!useTraceBack);
				assert(!flags(df & DijkstraFlag::OD));
				assert(!dh.m_TraceBackData);
				dh.m_TraceBackDataPtr = res.node_TB;
				fast_undefine(dh.m_TraceBackDataPtr, dh.m_TraceBackDataPtr + ni.nrV);
			}

			// Initialize per-origin limits
			dh.m_MaxImp = (orgMaxImpedances) ? orgMaxImpedances[orgMaxImpedancesHasVoidDomain ? 0 : orgZone] : MAX_VALUE(ImpType);
			const Float64 departure = graph.profiles.DepartureOf(orgZone); // timedependent(): the time at impedance 0

			dh.ResetImpedances();
			nzc.ResetSrc(orgZone);
			if (res.orgZone_SumImp) res.orgZone_SumImp[orgZone] = 0.0;
			if (res.orgZone_SumLinkAttr) res.orgZone_SumLinkAttr[orgZone] = 0.0;

			// Seed all start nodes
			for (ZoneType startPointIndex = ni.orgZone_startPoint_inv.FirstOrSame(orgZone); IsDefined(startPointIndex); startPointIndex = ni.orgZone_startPoint_inv.NextOrNone(startPointIndex))
			{
				dms_assert(startPointIndex < ni.nrX);
				NodeType startNode = ni.startPoints.Node_rel ? ni.startPoints.Node_rel[startPointIndex] : startPointIndex;
				dh.InsertNode(startNode, ni.startPoints.Impedances ? ni.startPoints.Impedances[startPointIndex] : ImpType(0), UNDEFINED_VALUE(LinkType), startPointIndex);
				if (trIsUsed)
					tr.InitRootNode(startNode);
			};
			MassType
				cumulativeMass = 0,
				maxSrcMass = (srcMassLimitPtr) ? srcMassLimitPtr[srcMassLimitHasVoidDomain ? 0 : orgZone] : MAX_VALUE(MassType);

			using EndPointHeapElemType = heapElemType<ImpType, ZoneType>;
			my_vec_t<EndPointHeapElemType> endPointHeap;

			// Commit end point yy at impedance dstImp; on the first commit of its zone, account
			// the zone's mass toward limit()'s budget and tighten the cutoff once the budget is
			// reached. Shared by the two in-loop commit sites and the final flush.
			auto commitAndAccount = [&](ZoneType yy, ImpType dstImp)
			{
				if (!nzc.CommitY(yy, dstImp))
					return;
				if (!dstMassPtr)
					return;
				ZoneType dstZone = ni.endPoints.Zone_rel ? ni.endPoints.Zone_rel[yy] : yy;
				cumulativeMass += dstMassPtr[dstMassHasVoidDomain ? 0 : dstZone];
				if (cumulativeMass >= maxSrcMass)
					MakeMin(dh.m_MaxImp, dstImp);
			};

			// Main Dijkstra loop
			while (!dh.Empty())
			{
				NodeType currNode = dh.Front().Value(); dms_assert(currNode < ni.nrV);
				ImpType currImp = dh.Front().Imp();
				dh.PopNode();
				if (!dh.MarkFinal(currNode, currImp))
					continue;

				if (trIsUsed)
				{
					LinkType backLink = dh.m_TraceBackDataPtr[currNode];
					if (IsDefined(backLink))
					{
						dms_assert(backLink < ni.nrE);
						NodeType parentNode;
						if (graph.linkF2Data[backLink] == currNode)
							parentNode = graph.linkF1Data[backLink];
						else
						{
							dms_assert(graph.linkF1Data[backLink] == currNode);
							parentNode = graph.linkF2Data[backLink];
						}
						dms_assert(parentNode < ni.nrV);
						tr.InitChildNode(currNode, parentNode);
					}
				}
				ZoneType y = node_endPoint_inv.FirstOrSame(currNode);
				if (ni.endPoints.Impedances)
				{
					// Each endpoint offset considered as separate candidate
					while (IsDefined(y))
					{
						ImpType endpointImpData = currImp + ni.endPoints.Impedances[y];
						endPointHeap.push_back(EndPointHeapElemType(y, endpointImpData));
						std::push_heap(endPointHeap.begin(), endPointHeap.end());
						y = node_endPoint_inv.NextOrNone(y);
					}
					// Accept endpoints that are now <= current finalized node impedance
					while (!endPointHeap.empty() && endPointHeap.front().Imp() <= currImp)
					{
						commitAndAccount(endPointHeap.front().Value(), endPointHeap.front().Imp());
						std::pop_heap(endPointHeap.begin(), endPointHeap.end());
						endPointHeap.pop_back();
					}
				}
				else
				{
					while (IsDefined(y))
					{
						commitAndAccount(y, currImp);
						y = node_endPoint_inv.NextOrNone(y);
					}
				}

				// Any node relaxed from here inherits this node's origin start point; read once,
				// as currNode is final and its provenance cannot change any more.
				ZoneType currStartPoint = dh.StartPointOf(currNode);
				const Float64 currTime = departure + Float64(currImp); // timedependent(): when the route enters the outgoing links

				// Relax the outgoing links. The deltaCost test is only a cheap early-out that
				// skips links no path can ever afford; InsertNode applies the real cutoff to the
				// accumulated currImp + deltaCost. Since currImp >= 0 the early-out can never
				// reject a link that InsertNode would have accepted.
				LinkType currLink = graph.node_link1_inv.First(currNode);
				while (currLink != UNDEFINED_VALUE(LinkType))
				{
					dms_assert(currLink < ni.nrE);
					NodeType otherNode = graph.linkF2Data[currLink];
					ImpType deltaCost = graph.LinkImp(currLink, currTime);
					if (deltaCost < dh.m_MaxImp)
						dh.InsertNode(otherNode, currImp + deltaCost, currLink, currStartPoint);
					currLink = graph.node_link1_inv.Next(currLink);
				}
				if (!flags(df & (DijkstraFlag::Bidirectional | DijkstraFlag::BidirFlag)))
					continue;

				// "bidirectional" in the specification means the links are UNDIRECTED (or, with
				// bidirectional(link_flag), undirected where that flag is set) -- not that a
				// bidirectional search is run. So also relax each link from its ToNode back;
				// with timedependent() that direction rides the same profile.
				currLink = graph.node_link2_inv.First(currNode);
				while (currLink != UNDEFINED_VALUE(LinkType))
				{
					dms_assert(currLink < ni.nrE);
					NodeType otherNode = graph.linkF1Data[currLink];
					ImpType deltaCost = graph.LinkImp(currLink, currTime);
					if (deltaCost < dh.m_MaxImp)
						dh.InsertNode(otherNode, currImp + deltaCost, currLink, currStartPoint);
					currLink = graph.node_link2_inv.Next(currLink);
				}
			}
			if (ni.endPoints.Impedances)
			{
				// The frontier is exhausted, so every parked endpoint candidate is now final and
				// can be committed -- subject to the cutoff, which may have been tightened by
				// limit() while the loop ran. Inside the loop the release test is "<= currImp"
				// (an endpoint is final once the frontier has passed it); here it is
				// "< dh.m_MaxImp", the same admissibility test InsertNode applies to nodes.
				while (!endPointHeap.empty() && endPointHeap.front().Imp() < dh.m_MaxImp)
				{
					commitAndAccount(endPointHeap.front().Value(), endPointHeap.front().Imp());
					std::pop_heap(endPointHeap.begin(), endPointHeap.end());
					endPointHeap.pop_back();
				}
			}

			// Emit this origin's od rows into the row buffers of this worker, from row 0
			ZoneType zonalResultCount = nzc.ZonalResCount();
			SizeT nrRows = precalculatedNrDstZones ? SizeT(precalculatedNrDstZones[orgZone]) : SizeT(zonalResultCount);
			auto& rowBuf = rowBufC.local();
			auto rowRes = res;
			if (sink)
				sink->PointInto(rowBuf, nrRows, rowRes);
			WriteZonalResults(ni, nzc, dh, df, orgZone, zonalResultCount, nrRows, rowRes);
			resultCount += zonalResultCount;

			const ImpType* d_vj = dh.m_ResultDataPtr;
			const ImpType* la_vj = nullptr;

			// Compute alternative path-based metrics if requested
			if (useAltLinkImp)
			{
				d_vj = dh.m_AltLinkWeight.begin();
				UpdateALW(ni, dh, tr, nzc, altLinkWeights, altLinkWeightsHasVoidDomain, orgZone, zonalResultCount, 0, dh.m_AltLinkWeight.begin(), rowRes.od_AltLinkImp);
			}
			if (useLinkAttr)
			{
				la_vj = dh.m_LinkAttr.begin();
				UpdateALW(ni, dh, tr, nzc, linkAttr, linkAttrHasVoidDomain, orgZone, zonalResultCount, 0, dh.m_LinkAttr.begin(), rowRes.od_LinkAttr);
			}

			// Interaction & aggregate metrics
			if (flags(df & DijkstraFlag::InteractionOrMaxImp))
				AccumulateInteraction(ip, ni, node_endPoint_inv, nzc, dh, tr, df, orgZone, zonalResultCount
					, d_vj, la_vj, useAltLinkImp, pot_ijC.local(), resLinkFlow, resDstFactor, resDstSupply, res);

			// Reconstruct per-OD link sets if requested
			SizeT nrLinks = 0;
			if (res.od_LinkSet)
				nrLinks = WriteLinkSets(graph, nzc, dh, zonalResultCount, nrRows, rowBuf.links, rowBuf.linkCounts);

			// Hand the rows over, in the order of the origin zones
			if (sink)
				sink->Deliver(orgZone, rowBuf, nrRows, nrLinks);

			zoneCount++;
			if (processTimer.PassedSecs())
				reportF(SeverityTypeID::ST_MajorTrace, "{}impedance_matrix {} {} of {} sources: resulted in {} od-pairs"
					, itemRef
					, actionMsg
					, AsString(zoneCount), AsString(ni.nrOrgZones), AsString(resultCount));
		};

	// Launch parallel per-origin processing
	parallel_for<ZoneType>(ni.nrOrgZones, orgZoneTask);

	// Combine link-flow contributions
	if (res.LinkFlow)
		resLinkFlowC.combine_each(
			[&res](my_vec_t<MassType>& localLinkFlow){
				auto linkFlowPtr = res.LinkFlow;
				for (auto flowPtr = localLinkFlow.begin(), flowEnd = localLinkFlow.end(); flowPtr != flowEnd; ++flowPtr, ++linkFlowPtr)
					*linkFlowPtr += *flowPtr;
		});
	// and the destination totals, likewise
	auto addTo = [](MassType* target)
		{
			return [target](my_vec_t<MassType>& local)
				{
					for (SizeT z = 0, n = local.size(); z != n; ++z)
						target[z] += local[z];
				};
		};
	if (res.dstZone_Factor)
		resDstFactorC.combine_each(addTo(res.dstZone_Factor));
	if (res.dstZone_Supply)
		resDstSupplyC.combine_each(addTo(res.dstZone_Supply));
	
	if (CancelableFrame::CurrActiveCanceled())
		return UNDEFINED_VALUE(SizeT);

	reportF(SeverityTypeID::ST_MajorTrace, "{}impedance_matrix {} all {} sources: resulted in {} od-pairs"
		, itemRef
		, actionMsg
		, AsString(ni.nrOrgZones), AsString(resultCount));

	return resultCount;
}

// *****************************************************************************
// ProcessBiDijkstra:
//   The bi-criteria (pareto) sibling of ProcessDijkstra -- issue #856. One
//   parallel task per origin zone, but label-setting over (imp, imp2) with
//   Pareto-dominance pruning instead of single-label extract-min; the algorithm
//   and its preconditions live with BiCriteriaDijkstraHeap in Dijkstra.h.
//
//   Emits one od-row per accepted commit -- impedance, alt_imp (= imp2),
//   OrgZone_rel, DstZone_rel, StartPoint_rel, EndPoint_rel, LinkSet -- in one
//   pass, through the same OdRowSink as the scalar engine (#1327). Until then a
//   counting pass ran first, which had to replay exactly the searches of the
//   filling pass. StartPoint_rel and EndPoint_rel are
//   attributes of the accepted ROUTE: the labels carry their seeding start
//   point as provenance (see BiCriteriaDijkstraHeap::LabelRef), and the commit
//   records the end point that produced the row. The first commit per
//   destination zone carries the scalar engine's minimum impedance, so a plain
//   impedance_matrix run over the same arguments is the reference for
//   validation.
//
//   Endpoint impedance offsets apply to the FIRST criterion. Parked endpoint
//   candidates are keyed AND released on the full lexicographic pair: released
//   on imp alone, an imp-tie could commit a dominated pair into a zone's front.
//   Unlike the scalar loop, the final flush cannot stop at the first candidate
//   beyond the cutoff: the heap orders lexicographically, so a candidate
//   failing the imp2 cutoff may be followed by one that passes.
//
//   CheckFlags keeps interaction/trip-distribution/link-flow/link_attr/limit()
//   away from this engine (front-mass semantics are follow-up work), which is
//   what keeps this driver small; both cutoffs are therefore fixed per origin.
//
//   od:LinkSet (#1325) is the one tree product: the search runs with
//   TraceLabels when it is requested, the heap pools the accepted labels with
//   their parent and via link, each commit records its label, and
//   WriteParetoLinkSets walks the parents per row.
// *****************************************************************************

// *****************************************************************************
// WriteParetoLinkSets:
//   The pareto counterpart of WriteLinkSets (#1325). The route of an od row is
//   the chain of parents of its committed label in the label pool, walked from
//   the arrival back to the seed, so the links come in the order of
//   WriteLinkSets: from the destination to the origin. Like WriteLinkSets, the
//   walks go into the row buffers of the origin; returns the number of links.
// *****************************************************************************
template <typename NodeType, typename LinkType, typename ZoneType, typename ImpType>
SizeT WriteParetoLinkSets(const BiCriteriaDijkstraHeap<NodeType, ZoneType, ImpType, LinkType, true>& dh
,	const BiNodeZoneConnector<NodeType, ZoneType, ImpType>& nzc
,	my_vec_t<LinkType>& links, my_vec_t<SizeT>& linkCountBuffer)
{
	SizeT nrRows = nzc.CommitCount();
	links.clear();
	SizeT* linkCounts = RowBuffer(linkCountBuffer, nrRows);
	for (SizeT r = 0; r != nrRows; ++r)
	{
		SizeT rowBegin = links.size();
		LabelIdx label = nzc.Commit(r).label;
		while (true)
		{
			const auto& pooled = dh.PooledLabelAt(label);
			if (!IsDefined(pooled.via))
				break; // a seed: the route starts at its start point
			links.push_back(pooled.via);
			label = pooled.parent;
		}
		linkCounts[r] = links.size() - rowBegin;
	}
	return links.size();
}

template <typename NodeType, typename LinkType, typename ZoneType, typename ImpType, typename MassType, bool TraceLabels>
SizeT ProcessBiDijkstra(TreeItemDualRef& resultHolder
,	const NetworkInfo<NodeType, ZoneType, ImpType>& ni
,	const ImpType* orgMaxImpedances, bool orgMaxImpedancesHasVoidDomain
,	const ImpType* orgMaxImp2, bool orgMaxImp2HasVoidDomain
,	const Float64* imp2Epsilon, bool imp2EpsilonHasVoidDomain
,	sqr_dist_t euclidicSqrDist
,	const GraphInfo<NodeType, LinkType, ImpType>& graph
,	const ImpType* linkImp2Data, bool linkImp2HasVoidDomain
,	const LinkProfiles<ImpType>& imp2Profiles // timedependent_alt(): the profiles of the second criterion; empty otherwise
,	const Inverted_rel<ZoneType>& node_endPoint_inv
,	DijkstraFlag df
,	OdRowSink<ZoneType, ImpType, LinkType>* sink // where the od rows go, or null when no od attribute is made
,	ResultInfo<ZoneType, ImpType, MassType>&& res
,	CharPtr actionMsg
)
{
	DBG_START("ProcessBiDijkstra", actionMsg, MG_DEBUG_DIJKSTRA);

	Timer processTimer;
	std::atomic<SizeT> resultCount = 0, zoneCount = 0;
	auto itemRefStr = resultHolder.GetProgressPrefix();
	CharPtr itemRef = itemRefStr.c_str();

	assert(orgMaxImpedances); // CheckFlags: pareto requires cut(OrgZone_max_imp)
	assert(linkImp2Data || ni.nrE == 0); // CheckFlags: pareto requires alternative(link_imp); its begin() is null without links (#1395)
	assert(TraceLabels == res.od_LinkSet); // the call site instantiates the tracing driver for od:LinkSet only
	assert(res.od_LinkSet == (sink && sink->linkSet.IsActive()));

	using HeapType = BiCriteriaDijkstraHeap<NodeType, ZoneType, ImpType, LinkType, TraceLabels>;

	// Thread-local combinables (one copy per worker thread)
	dms_combinable<BiNodeZoneConnector<NodeType, ZoneType, ImpType>> nzcC;
	dms_combinable<HeapType> dhC;
	dms_combinable<OdRowBuffers<ZoneType, ImpType, LinkType>> rowBufC;

	auto orgZoneTask =
		[=,
		&resultHolder,
		&ni, &graph, &node_endPoint_inv, &zoneCount, &resultCount, &processTimer,
		&nzcC, &dhC, &rowBufC,
		&res
		](ZoneType orgZone)
		{
			CancelIfOutOfInterest(resultHolder.GetNew());
			if (CancelableFrame::CurrActiveCanceled())
				return;

			auto& nzc = nzcC.local();
			auto& dh = dhC.local();

			assert(orgZone < ni.nrOrgZones);
			assert(dh.Empty());

			// One-time initialization of thread-local structures
			if (!dh.m_MinImp2)
			{
				nzc.Init(ni, euclidicSqrDist);
				dh.Init(ni.nrV, /*useSrcZoneStamps*/ true); // pareto is a sparse multi-origin regime by construction
			}

			// Per-origin cutoffs; fixed for the whole origin (no limit() in this mode)
			dh.m_MaxImp = orgMaxImpedances[orgMaxImpedancesHasVoidDomain ? 0 : orgZone];
			dh.m_MaxImp2 = orgMaxImp2 ? orgMaxImp2[orgMaxImp2HasVoidDomain ? 0 : orgZone] : MAX_VALUE(ImpType);
			// relative epsilon-dominance (#1282): the fraction of the second criterion, 0 = exact. The
			// per-zone connector applies it to its commits. The heap applies it per node only without a
			// bound on the second criterion: with OrgZone_max_imp2, a label that is at most eps better on
			// the bounded criterion can be the only one whose route stays within the bound, so pruning it
			// at a node loses feasible routes (NetworkModel_PBL, car front on (distance, time) with the
			// travel time bounded at 90 min: the cheapest route longer than exact for 13.6% of the pairs,
			// up to 40%, and 1.8% of the pairs unreached). The search is then exact and only the result
			// per (origin, destination zone) is thinned.
			const Float64 imp2Eps = imp2Epsilon ? Float64(imp2Epsilon[imp2EpsilonHasVoidDomain ? 0 : orgZone]) : 0.0;
			dh.m_Imp2Epsilon = orgMaxImp2 ? 0.0 : imp2Eps;
			nzc.m_Imp2Epsilon = imp2Eps;
			const Float64 departure  = graph.profiles.DepartureOf(orgZone); // timedependent(): the time at a first criterion of 0
			const Float64 departure2 = imp2Profiles.DepartureOf(orgZone);   // timedependent_alt(): the time at a second criterion of 0
			auto linkImp2 = [&](LinkType e, Float64 entryTime) -> ImpType
			{
				ImpType linkImp = linkImp2Data[linkImp2HasVoidDomain ? 0 : e];
				if (!imp2Profiles.IsTimeDependent())
					return linkImp;
				return imp2Profiles.LinkImp(e, linkImp, entryTime);
			};

			dh.ResetImpedances();
			nzc.ResetSrc(orgZone);

			// Seed every start point of this origin zone; start offsets apply to the first
			// criterion, and each label carries its seeding start point as route provenance
			for (ZoneType startPointIndex = ni.orgZone_startPoint_inv.FirstOrSame(orgZone); IsDefined(startPointIndex); startPointIndex = ni.orgZone_startPoint_inv.NextOrNone(startPointIndex))
			{
				dms_assert(startPointIndex < ni.nrX);
				NodeType startNode = ni.startPoints.Node_rel ? ni.startPoints.Node_rel[startPointIndex] : startPointIndex;
				dh.InsertLabel(startNode, ni.startPoints.Impedances ? ni.startPoints.Impedances[startPointIndex] : ImpType(0), ImpType(0), startPointIndex);
			}

			using ImpPairType = typename HeapType::ImpPairType;
			// a parked candidate carries the pooled label of its route when tracing (#1325)
			struct UntracedEndPointRef { ZoneType y; ZoneType startPoint; };
			struct TracedEndPointRef   { ZoneType y; ZoneType startPoint; LabelIdx label; };
			using EndPointRef = std::conditional_t<TraceLabels, TracedEndPointRef, UntracedEndPointRef>;
			using EndPointHeapElemType = heapElemType<ImpPairType, EndPointRef>;
			my_vec_t<EndPointHeapElemType> endPointHeap;
			auto parkedLabel = [](const EndPointRef& ref) -> LabelIdx
			{
				if constexpr (TraceLabels)
					return ref.label;
				else
					return UNDEFINED_VALUE(LabelIdx);
			};

			// Main label-setting loop
			SizeT popCount = 0;
			while (!dh.Empty())
			{
				const typename HeapType::LabelRef currRef = dh.Front().Value();
				NodeType currNode = currRef.node; dms_assert(currNode < ni.nrV);
				ZoneType currStartPoint = currRef.startPoint;
				ImpPairType currLabel = dh.Front().Imp();
				dh.PopLabel();

				// A single pareto origin can outlast many scalar origins; re-check cancellation
				// inside the label loop rather than only once per origin.
				if (!(++popCount & 0x3FFF) && CancelableFrame::CurrActiveCanceled())
					return;

				if (!dh.AcceptLabel(currRef, currLabel.second))
					continue;

				// with od:LinkSet the accepted label joined the pool; its index is the parent of
				// the labels relaxed from it below and rides along to the rows it commits
				const LabelIdx currLabelIdx = dh.LastAcceptedLabel();
				if constexpr (TraceLabels)
					if (dh.LabelPoolSize() >= UNDEFINED_VALUE(LabelIdx))
						throwErrorF("dijkstra", "pareto with LinkSet: more than {} accepted labels for origin zone {}; bound the search more tightly or use pareto(imp2_epsilon)"
							, UNDEFINED_VALUE(LabelIdx) - 1, orgZone);

				ZoneType y = node_endPoint_inv.FirstOrSame(currNode);
				if (ni.endPoints.Impedances)
				{
					// Each endpoint offset considered as a separate candidate, keyed on the full pair
					while (IsDefined(y))
					{
						EndPointRef parked;
						if constexpr (TraceLabels)
							parked = EndPointRef{ y, currStartPoint, currLabelIdx };
						else
							parked = EndPointRef{ y, currStartPoint };
						endPointHeap.push_back(EndPointHeapElemType(parked, ImpPairType(currLabel.first + ni.endPoints.Impedances[y], currLabel.second)));
						std::push_heap(endPointHeap.begin(), endPointHeap.end());
						y = node_endPoint_inv.NextOrNone(y);
					}
					// Release candidates the frontier has lexicographically passed: every future
					// candidate is >= every candidate released here, so per-zone commits stay in
					// lexicographic order and CommitY's dominance test stays exact.
					while (!endPointHeap.empty() && !(currLabel < endPointHeap.front().Imp()))
					{
						const auto& released = endPointHeap.front();
						nzc.CommitY(released.Value().y, released.Value().startPoint, released.Imp().first, released.Imp().second, parkedLabel(released.Value()));
						std::pop_heap(endPointHeap.begin(), endPointHeap.end());
						endPointHeap.pop_back();
					}
				}
				else
				{
					while (IsDefined(y))
					{
						nzc.CommitY(y, currStartPoint, currLabel.first, currLabel.second, currLabelIdx);
						y = node_endPoint_inv.NextOrNone(y);
					}
				}

				// Relax the outgoing links on both criteria; InsertLabel applies the cutoffs and
				// the dominance pre-prune, and the extended labels inherit this route's start point
				// (and, when tracing, get this label as parent and the link as via).
				// With timedependent() the first criterion of a link depends on when the route enters
				// it, with timedependent_alt() the second; the time of entering counts from the
				// departure by that criterion. The early-outs on the link alone change nothing, as
				// InsertLabel refuses the sums anyway, but keep a saturated integer impedance from
				// overflowing in them.
				const Float64 currTime  = departure  + Float64(currLabel.first);
				const Float64 currTime2 = departure2 + Float64(currLabel.second);
				LinkType currLink = graph.node_link1_inv.First(currNode);
				while (currLink != UNDEFINED_VALUE(LinkType))
				{
					dms_assert(currLink < ni.nrE);
					NodeType otherNode = graph.linkF2Data[currLink];
					ImpType deltaCost  = graph.LinkImp(currLink, currTime);
					ImpType deltaCost2 = linkImp2(currLink, currTime2);
					if (deltaCost < dh.m_MaxImp && deltaCost2 < dh.m_MaxImp2)
						dh.InsertLabel(otherNode
						,	currLabel.first + deltaCost
						,	currLabel.second + deltaCost2
						,	currStartPoint
						,	currLabelIdx, currLink);
					currLink = graph.node_link1_inv.Next(currLink);
				}
				if (!flags(df & (DijkstraFlag::Bidirectional | DijkstraFlag::BidirFlag)))
					continue;
				currLink = graph.node_link2_inv.First(currNode);
				while (currLink != UNDEFINED_VALUE(LinkType))
				{
					dms_assert(currLink < ni.nrE);
					NodeType otherNode = graph.linkF1Data[currLink];
					ImpType deltaCost  = graph.LinkImp(currLink, currTime);
					ImpType deltaCost2 = linkImp2(currLink, currTime2);
					if (deltaCost < dh.m_MaxImp && deltaCost2 < dh.m_MaxImp2)
						dh.InsertLabel(otherNode
						,	currLabel.first + deltaCost
						,	currLabel.second + deltaCost2
						,	currStartPoint
						,	currLabelIdx, currLink);
					currLink = graph.node_link2_inv.Next(currLink);
				}
			}

			// The frontier is exhausted: every parked candidate within the cutoffs is final.
			// Pop them ALL (see the header comment on why this flush cannot early-out) and let
			// CommitY apply the per-zone dominance test.
			while (!endPointHeap.empty())
			{
				const auto& parked = endPointHeap.front().Imp();
				if (parked.first < dh.m_MaxImp && parked.second < dh.m_MaxImp2)
					nzc.CommitY(endPointHeap.front().Value().y, endPointHeap.front().Value().startPoint, parked.first, parked.second, parkedLabel(endPointHeap.front().Value()));
				std::pop_heap(endPointHeap.begin(), endPointHeap.end());
				endPointHeap.pop_back();
			}

			// Emit rows in commit order into the row buffers of this worker, and hand them over in the order of the origin zones
			SizeT zonalResultCount = nzc.CommitCount();
			if (sink)
			{
				auto& rowBuf = rowBufC.local();
				auto rowRes = res;
				sink->PointInto(rowBuf, zonalResultCount, rowRes);
				for (SizeT r = 0; r != zonalResultCount; ++r)
				{
					const auto& commit = nzc.Commit(r);
					if (rowRes.od_ImpData)        rowRes.od_ImpData       [r] = commit.imp;
					if (rowRes.od_AltLinkImp)     rowRes.od_AltLinkImp    [r] = commit.imp2;
					if (rowRes.od_SrcZoneIds)     rowRes.od_SrcZoneIds    [r] = orgZone;
					if (rowRes.od_DstZoneIds)     rowRes.od_DstZoneIds    [r] = commit.dstZone;
					if (rowRes.od_StartPointIds)  rowRes.od_StartPointIds [r] = commit.startPoint;
					if (rowRes.od_EndPointIds)    rowRes.od_EndPointIds   [r] = commit.y;
				}
				SizeT nrLinks = 0;
				if constexpr (TraceLabels)
					nrLinks = WriteParetoLinkSets(dh, nzc, rowBuf.links, rowBuf.linkCounts);
				sink->Deliver(orgZone, rowBuf, zonalResultCount, nrLinks);
			}
			resultCount += zonalResultCount;

			zoneCount++;
			if (processTimer.PassedSecs())
				reportF(SeverityTypeID::ST_MajorTrace, "{}impedance_matrix {} {} of {} sources: resulted in {} pareto od-pairs"
					, itemRef
					, actionMsg
					, AsString(zoneCount), AsString(ni.nrOrgZones), AsString(resultCount));
		};

	// Launch parallel per-origin processing
	parallel_for<ZoneType>(ni.nrOrgZones, orgZoneTask);

	if (CancelableFrame::CurrActiveCanceled())
		return UNDEFINED_VALUE(SizeT);

	reportF(SeverityTypeID::ST_MajorTrace, "{}impedance_matrix {} all {} sources: resulted in {} pareto od-pairs"
		, itemRef
		, actionMsg
		, AsString(ni.nrOrgZones), AsString(resultCount));

	return resultCount;
}

// *****************************************************************************
// DijkstraMatrOperator<T>:
//   Runtime operator wrapper integrating with the host framework's
//   data/argument resolution system. Responsible for:
//     * Parsing flags from spec string
//     * Validating argument count and types/unified units
//     * Allocating result units/items
//     * Executing two-pass run (count + fill) for sparse OD mode
//     * Delegating heavy lifting to ProcessDijkstra
//
// Template argument T = Impedance & mass numeric type.
// *****************************************************************************
template <class T>
class DijkstraMatrOperator : public VariadicOperator
{
	using ImpType = T;
	using MassType = T;
	using ParamType = div_type_t<T>;
	using LinkType = UInt32;
	using ZoneType = UInt32;
	using EdgeSeq = sequence_traits<LinkType>::container_type;

	using ArgImpType  = DataArray<ImpType>;
	using ArgNodeType = DataArray<NodeType>;
	using ArgZoneType = DataArray<ZoneType>;
	using ArgFlagType = DataArray<Bool>;

	using SrcNodeType = ArgNodeType;
	using SrcDistType = ArgImpType;
	using SrcZoneType = ArgZoneType;
	using ZoneLocType = DataArray<euclid_location_t>;

	using DstNodeType = ArgNodeType;
	using DstDistType = ArgImpType;
	using DstZoneType = ArgZoneType;

	using ArgMassType = DataArray<MassType>;

	using ArgSMType = DataArray<MassType>;
	using ArgDMType = DataArray<MassType>;
	using ArgParamType = DataArray<ParamType>;

	using ResultUnitType = Unit<ZoneType>;
	using ResultImpType  = DataArray<ImpType>;
	using ResultSubType  = DataArray<ZoneType>;
	using ResultLinkSetType = DataArray<EdgeSeq>;

	static arg_index CalcNrArgs(DijkstraFlag df)
	{
		arg_index nrArgs = 4;
		if (flags(df & DijkstraFlag::BidirFlag)) ++nrArgs;
		if (flags(df & DijkstraFlag::OrgNode)) ++nrArgs;
		if (flags(df & DijkstraFlag::OrgImp)) ++nrArgs;
		if (flags(df & DijkstraFlag::OrgZone)) ++nrArgs;
		if (flags(df & DijkstraFlag::OrgZoneLoc)) ++nrArgs;
		if (flags(df & DijkstraFlag::OrgMinImp)) ++nrArgs;
		if (flags(df & DijkstraFlag::DstNode)) ++nrArgs;
		if (flags(df & DijkstraFlag::DstImp)) ++nrArgs;
		if (flags(df & DijkstraFlag::DstZone)) ++nrArgs;
		if (flags(df & DijkstraFlag::DstZoneLoc)) ++nrArgs;
		if (flags(df & DijkstraFlag::DstMinImp)) ++nrArgs;
		if (flags(df & DijkstraFlag::ImpCut)) ++nrArgs;
		if (flags(df & DijkstraFlag::DstLimit)) nrArgs += 2;
		if (flags(df & DijkstraFlag::UseEuclidicFilter)) ++nrArgs;
		if (flags(df & DijkstraFlag::UseAltLinkImp)) ++nrArgs;
		if (flags(df & DijkstraFlag::UseLinkAttr)) ++nrArgs;
		if (flags(df & DijkstraFlag::Imp2Cut)) ++nrArgs;
		if (flags(df & DijkstraFlag::Imp2Epsilon)) ++nrArgs;
		if (flags(df & DijkstraFlag::TimeDependentAny)) nrArgs += 4;
		if (flags(df & DijkstraFlag::InteractionVi)) ++nrArgs;
		if (flags(df & DijkstraFlag::InteractionWj)) ++nrArgs;
		if (flags(df & DijkstraFlag::DistDecay)) ++nrArgs;
		if (flags(df & DijkstraFlag::DistLogit)) nrArgs += 3;
		if (flags(df & DijkstraFlag::InteractionAlpha)) ++nrArgs;
		if (flags(df & DijkstraFlag::PrecalculatedNrDstZones)) ++nrArgs;

		assert(nrArgs >= 3 && nrArgs <= 29);
		return nrArgs;
	}

	oper_arg_policy GetArgPolicy(arg_index argNr, CharPtr firstArgValue) const override
	{
		dms_assert(firstArgValue == nullptr || *firstArgValue == char(0));
		return (argNr) 
			? oper_arg_policy::calc_as_result
			: oper_arg_policy::calc_always;
	}
	static const UnitClass* GetResultUnitClass(DijkstraFlag df)
	{
		dms_assert(flags(df & DijkstraFlag::OD));
		return flags(df & DijkstraFlag::UInt64_Od)
			? Unit<UInt64>::GetStaticClass()
			: Unit<UInt32>::GetStaticClass();
	}

public:
	DijkstraMatrOperator(AbstrOperGroup* og, DijkstraFlag df)
		: VariadicOperator(og, flags(df & DijkstraFlag::OD) ? typesafe_cast<const Class*>(GetResultUnitClass(df)) : typesafe_cast<const Class*>(ResultImpType::GetStaticClass())
		,	CalcNrArgs(df))
		,	m_OperFlags(df)
	{
		ClassCPtr* argClsIter = m_ArgClasses.get();

		dms_assert(og->AllowExtraArgs());
		*argClsIter++ = DataArray<SharedStr>::GetStaticClass();
		*argClsIter++ = ArgImpType::GetStaticClass();
		*argClsIter++ = ArgNodeType::GetStaticClass();
		*argClsIter++ = ArgNodeType::GetStaticClass();

		dms_assert(m_ArgClassesEnd == argClsIter);
	}

	// batch F (§11 floor, §16 ruling): the impedance/dijkstra family is the K13
	// archetype -- the specification string, read at meta time, decides the whole
	// argument layout and every unit obligation. The description therefore
	// CONSTRAINS NOTHING: the four registered prefix positions are stated as
	// prose (their relations -- one Links domain, one Node set -- fire in
	// CreateResult's UnifyDomain preamble below), the shape is dynamic, and the
	// result is ⊤. This record exists purely so the printer can state the
	// contract -- the vocabulary's floor case the design promised to prove.
	bool DescribeSignature(AbstrSignatureBuilder& sb) const override
	{
		if (auto a0 = dynamic_cast<const DataItemClass*>(this->GetArgClass(0)))
			sb.ArgMetaValue(0, a0->GetValuesType(), "the specification: directs the remaining arguments");
		else
			sb.ArgDeferred(0, "specification");
		sb.ArgDeferred(1, "linkImpedance: attribute<Imp>(Links)");
		sb.ArgDeferred(2, "fromNode_rel: attribute<Nodes>(Links)");
		sb.ArgDeferred(3, "toNode_rel: attribute<Nodes>(Links)");
		sb.DeferredRelation("linkImpedance, fromNode_rel and toNode_rel share one Links domain; the node_rels range over one Node set; further arguments and their unit relations are directed by the specification");
		sb.DynamicShape("the argument layout is computed from the specification string (K13)");
		if (flags(m_OperFlags & DijkstraFlag::OD))
			sb.ResultDeferred("a new OD-pairs unit with impedance and zone-rel sub-items");
		else
			sb.ResultDeferred("attribute<Imp> over the origin zones");
		return true;
	}

	// §12.7 impedance tranche: the CONCRETE signature for a definition-time-known
	// spec. Positions follow CreateResult's extraction order exactly; the emitted
	// count therefore equals CalcNrArgs(df) -- the walker's ruled honest arity
	// check. Claim discipline: hard unit-variable shares mirror UNCONDITIONAL
	// UnifyDomain calls of the metainfo preamble below (given the flags); value
	// classes checked by MG_USERCHECK/checked-casts at metainfo become fixed or
	// member classes; UnifyValues discharges stay class-level (shared class vars,
	// never unit identity); void-escaping (UM_AllowVoidRight) domains use the
	// shared var too -- a void-domain actual short-circuits in the walker, so the
	// escape is preserved. A parse/CheckFlags throw makes the walker defer.
	bool DescribeSpecSignature(AbstrSignatureBuilder& sb, CharPtr specValue) const override
	{
		auto df = DijkstraFlag(m_OperFlags | ParseDijkstraString(specValue)); // throws on syntax error -> honest definition-time report (§12.7 upgrade)
		CheckFlags(df);                                                       // throws on invalid combos -> honest definition-time report
		bool isOD = flags(df & DijkstraFlag::OD);

		sig_var E = sb.UnitVar("Links");  sb.FixedValueClass(E, ValueWrap<LinkType>::GetStaticClass()); // checked_domain<LinkType>
		sig_var N = sb.UnitVar("Nodes");  sb.FixedValueClass(N, ValueWrap<NodeType>::GetStaticClass()); // const_unit_cast<NodeType>
		sig_var I = sb.UnitVar("Imp");    sb.MemberValueClass(I, ValueWrap<ImpType>::GetStaticClass());

		arg_index i = 0;
		sb.ArgName(i, "specification");
		sb.ArgMetaValue(i, DataArray<SharedStr>::GetStaticClass()->GetValuesType(), "the evaluated specification"); ++i;
		sb.ArgName(i, "linkImpedance"); sb.ArgAttr(i, I, E, ValueComposition::Single); ++i;
		sb.ArgName(i, "fromNode_rel"); sb.ArgAttr(i, N, E, ValueComposition::Single); ++i; // Links domain + Node values, both UnifyDomain-enforced
		sb.ArgName(i, "toNode_rel");   sb.ArgAttr(i, N, E, ValueComposition::Single); ++i;
		if (flags(df & DijkstraFlag::BidirFlag))
		{
			sig_var B = sb.UnitVar("BidirFlag"); sb.FixedValueClass(B, ValueWrap<Bool>::GetStaticClass());
			sb.ArgName(i, "bidirectional_flag"); sb.ArgAttr(i, B, E, ValueComposition::Single); ++i;
		}
		sig_var X = N, Y = N; // start/end point sets collapse to the Node set without Org/DstNode
		if (flags(df & DijkstraFlag::OrgNode))
		{
			X = sb.UnitVar("StartPoints"); sb.FixedValueClass(X, ValueWrap<NodeType>::GetStaticClass()); // checked_domain<NodeType>
			sb.ArgName(i, "startPoint_node_rel"); sb.ArgAttr(i, N, X, ValueComposition::Single); ++i;    // values ranged over the Node set
		}
		if (flags(df & DijkstraFlag::OrgImp))
		{
			sig_var OI = sb.UnitVar("OrgImp"); sb.MemberValueClass(OI, ValueWrap<ImpType>::GetStaticClass());
			sb.ArgName(i, "startPoint_impedance"); sb.ArgAttr(i, OI, X, ValueComposition::Single); ++i;  // domain == start-point set (unconditional)
		}
		// orgZones: OD -> the start-point set unless an explicit OrgZone_rel; !OD -> void
		sig_var OZ = isOD ? X : no_sig_var;
		if (flags(df & DijkstraFlag::OrgZone)) // CheckFlags: requires OD
		{
			OZ = sb.UnitVar("OrgZones"); sb.FixedValueClass(OZ, ValueWrap<ZoneType>::GetStaticClass());
			sb.ArgName(i, "startPoint_OrgZone_rel"); sb.ArgAttr(i, OZ, X, ValueComposition::Single); ++i;
		}
		auto ozDom = [&]() -> sig_var { return OZ != no_sig_var ? OZ : sb.VoidDomain(); }; // !OD: the arg must be a void-domain parameter
		if (flags(df & DijkstraFlag::OrgZoneLoc))
		{
			sig_var L = sb.UnitVar("OrgZoneLoc"); sb.FixedValueClass(L, ValueWrap<euclid_location_t>::GetStaticClass());
			sb.ArgName(i, "OrgZone_location"); sb.ArgAttr(i, L, ozDom(), ValueComposition::Single); ++i;
		}
		if (flags(df & DijkstraFlag::DstNode))
		{
			Y = sb.UnitVar("EndPoints"); sb.FixedValueClass(Y, ValueWrap<NodeType>::GetStaticClass());
			sb.ArgName(i, "endPoint_node_rel"); sb.ArgAttr(i, N, Y, ValueComposition::Single); ++i;
		}
		if (flags(df & DijkstraFlag::DstImp))
		{
			sig_var DI = sb.UnitVar("DstImp"); sb.MemberValueClass(DI, ValueWrap<ImpType>::GetStaticClass());
			sb.ArgName(i, "endPoint_impedance"); sb.ArgAttr(i, DI, Y, ValueComposition::Single); ++i;
		}
		sig_var DZ = Y; // dstZones collapse to the end-point set without DstZone
		if (flags(df & DijkstraFlag::DstZone))
		{
			DZ = sb.UnitVar("DstZones"); sb.FixedValueClass(DZ, ValueWrap<ZoneType>::GetStaticClass());
			sb.ArgName(i, "endPoint_DstZone_rel"); sb.ArgAttr(i, DZ, Y, ValueComposition::Single); ++i;
		}
		if (flags(df & DijkstraFlag::DstZoneLoc))
		{
			sig_var L = sb.UnitVar("DstZoneLoc"); sb.FixedValueClass(L, ValueWrap<euclid_location_t>::GetStaticClass());
			sb.ArgName(i, "DstZone_location"); sb.ArgAttr(i, L, DZ, ValueComposition::Single); ++i;
		}
		if (flags(df & DijkstraFlag::ImpCut))
		{
			sig_var MI = sb.UnitVar("OrgZone_max_imp"); sb.MemberValueClass(MI, ValueWrap<MassType>::GetStaticClass());
			sb.ArgName(i, "OrgZone_max_imp"); sb.ArgAttr(i, MI, ozDom(), ValueComposition::Single); ++i;
		}
		if (flags(df & DijkstraFlag::DstLimit))
		{
			sig_var M1 = sb.UnitVar("OrgZone_max_mass"); sb.MemberValueClass(M1, ValueWrap<MassType>::GetStaticClass());
			sb.ArgName(i, "OrgZone_max_mass"); sb.ArgAttr(i, M1, ozDom(), ValueComposition::Single); ++i;
			sig_var M2 = sb.UnitVar("DstZone_mass"); sb.MemberValueClass(M2, ValueWrap<MassType>::GetStaticClass());
			sb.ArgName(i, "DstZone_mass"); sb.ArgAttr(i, M2, DZ, ValueComposition::Single); ++i;
		}
		if (flags(df & DijkstraFlag::UseEuclidicFilter))
		{
			sig_var SD = sb.UnitVar("maxSqrDist"); sb.FixedValueClass(SD, ValueWrap<sqr_dist_t>::GetStaticClass());
			sb.ArgName(i, "maxSqrDist"); sb.ArgAttr(i, SD, sb.VoidDomain(), ValueComposition::Single); ++i;
		}
		if (flags(df & DijkstraFlag::UseAltLinkImp))
		{
			sig_var AI = sb.UnitVar("AltImp"); sb.MemberValueClass(AI, ValueWrap<ImpType>::GetStaticClass());
			sb.ArgName(i, "alternative_link_imp"); sb.ArgAttr(i, AI, E, ValueComposition::Single); ++i;
		}
		if (flags(df & DijkstraFlag::UseLinkAttr))
		{
			sig_var LA = sb.UnitVar("LinkAttr"); sb.MemberValueClass(LA, ValueWrap<MassType>::GetStaticClass());
			sb.ArgName(i, "link_attr"); sb.ArgAttr(i, LA, sb.UnitVar("LinkAttrDomain"), ValueComposition::Single); ++i; // no domain unify exists: fresh single-use var
		}
		if (flags(df & DijkstraFlag::Imp2Cut)) // pareto(OrgZone_max_imp2); UnifyValues (AllowDefault) -> fresh class-level var, per convention
		{
			sig_var MI2 = sb.UnitVar("OrgZone_max_imp2"); sb.MemberValueClass(MI2, ValueWrap<ImpType>::GetStaticClass());
			sb.ArgName(i, "OrgZone_max_imp2"); sb.ArgAttr(i, MI2, ozDom(), ValueComposition::Single); ++i;
		}
		if (flags(df & DijkstraFlag::Imp2Epsilon)) // pareto(imp2_epsilon): same shape as the cut, per origin zone or void; a dimensionless fraction (#1282)
		{
			sig_var E2 = sb.UnitVar("Imp2Epsilon"); sb.MemberValueClass(E2, ValueWrap<ParamType>::GetStaticClass());
			sb.ArgName(i, "imp2_epsilon"); sb.ArgAttr(i, E2, ozDom(), ValueComposition::Single); ++i;
		}
		if (flags(df & DijkstraFlag::TimeDependentAny)) // #1304: timedependent or timedependent_alt, the same four arguments
		{
			// the profile relation: uint8, uint16 or uint32 values, so no class claim
			sb.ArgName(i, "link_profile_rel"); sb.ArgAttr(i, sb.UnitVar("Profiles"), E, ValueComposition::Single); ++i;
			// per (profile, slot): a float32 or float64 factor, over a domain whose count is a multiple of the profile count; neither is a unit relation
			sb.ArgName(i, "profile_slot_factor"); sb.ArgAttr(i, sb.UnitVar("SlotFactor"), sb.UnitVar("ProfileSlots"), ValueComposition::Single); ++i;
			sig_var SD = sb.UnitVar("slot_duration"); sb.MemberValueClass(SD, ValueWrap<ImpType>::GetStaticClass());
			sb.ArgName(i, "slot_duration"); sb.ArgAttr(i, SD, sb.VoidDomain(), ValueComposition::Single); ++i;
			sig_var DT = sb.UnitVar("departure_time"); sb.MemberValueClass(DT, ValueWrap<ImpType>::GetStaticClass());
			sb.ArgName(i, "departure_time"); sb.ArgAttr(i, DT, ozDom(), ValueComposition::Single); ++i;
		}
		if (flags(df & DijkstraFlag::OrgMinImp))
		{
			sig_var MI = sb.UnitVar("OrgMinImp"); sb.MemberValueClass(MI, ValueWrap<ImpType>::GetStaticClass());
			sb.ArgName(i, "OrgZone_min_imp"); sb.ArgAttr(i, MI, ozDom(), ValueComposition::Single); ++i;
		}
		if (flags(df & DijkstraFlag::DstMinImp))
		{
			sig_var MI = sb.UnitVar("DstMinImp"); sb.MemberValueClass(MI, ValueWrap<ImpType>::GetStaticClass());
			sb.ArgName(i, "DstZone_min_imp"); sb.ArgAttr(i, MI, DZ, ValueComposition::Single); ++i;
		}
		if (flags(df & DijkstraFlag::InteractionVi))
		{
			sig_var MV = sb.UnitVar("v_i"); sb.MemberValueClass(MV, ValueWrap<MassType>::GetStaticClass());
			sb.ArgName(i, "v_i"); sb.ArgAttr(i, MV, ozDom(), ValueComposition::Single); ++i;
		}
		if (flags(df & DijkstraFlag::InteractionWj))
		{
			sig_var MW = sb.UnitVar("w_j"); sb.MemberValueClass(MW, ValueWrap<MassType>::GetStaticClass());
			sb.ArgName(i, "w_j"); sb.ArgAttr(i, MW, DZ, ValueComposition::Single); ++i;
		}
		if (flags(df & DijkstraFlag::DistDecay))
		{
			sig_var P = sb.UnitVar("dist_decay"); sb.MemberValueClass(P, ValueWrap<ParamType>::GetStaticClass());
			sb.ArgName(i, "dist_decay_beta"); sb.ArgAttr(i, P, sb.VoidDomain(), ValueComposition::Single); ++i;
		}
		if (flags(df & DijkstraFlag::DistLogit))
		{
			for (CharPtr nm : { "logit_alpha", "logit_beta", "logit_gamma" })
			{
				sig_var P = sb.UnitVar(nm); sb.MemberValueClass(P, ValueWrap<ParamType>::GetStaticClass());
				sb.ArgName(i, nm); sb.ArgAttr(i, P, sb.VoidDomain(), ValueComposition::Single); ++i;
			}
		}
		if (flags(df & DijkstraFlag::InteractionAlpha))
		{
			sig_var MA = sb.UnitVar("OrgZone_alpha"); sb.MemberValueClass(MA, ValueWrap<MassType>::GetStaticClass());
			sb.ArgName(i, "OrgZone_alpha"); sb.ArgAttr(i, MA, ozDom(), ValueComposition::Single); ++i;
		}
		if (flags(df & DijkstraFlag::PrecalculatedNrDstZones))
		{
			sig_var PC = sb.UnitVar("NrDstZones"); sb.FixedValueClass(PC, ValueWrap<ZoneType>::GetStaticClass());
			sb.ArgName(i, "precalculated_NrDstZones"); sb.ArgAttr(i, PC, OZ, ValueComposition::Single); ++i; // OD-only (CheckFlags); strict domain
		}
		assert(i == CalcNrArgs(df)); // the walker's arity check rests on this equality

		if (isOD)
		{
			sig_var R = sb.GeneratedUnit("OD_Pairs");
			sb.FixedValueClass(R, flags(df & DijkstraFlag::UInt64_Od)
				? static_cast<const ValueClass*>(ValueWrap<UInt64>::GetStaticClass())
				: static_cast<const ValueClass*>(ValueWrap<UInt32>::GetStaticClass()));
			sb.ResultUnit(R);
			// §12.8 slSubItemCall tranche: the OD result's sub-item zoo, exactly
			// as CreateResult emits it (SAME Prod* flag gating; :1741-1830),
			// typed through the vars the arguments already bound. In OD:
			// orgZonesOrVoid==OZ, dstZones==DZ, x/y/e==X/Y/E, impUnit/imp2Unit
			// are Unit<ImpType>==I's class (:1576-1578, :1643). Members over R
			// (impedance/LinkSet/*_rel) share the fresh OD_Pairs node; the zone
			// aggregates ride OZ/DZ. Values claimed only where the unit is a
			// described var -- the Imp class (values-only ⇒ class-level, the K2
			// rule), and the Links/zone/point units by IDENTITY (they are in a
			// domain role); mass/param-derived values stay unclaimed (no_sig_var),
			// exactly as union/connect. impedance_matrix is CACHEABLE, so these
			// members are INLINE-usable in a body (slSubItemCall), not just
			// diagnostic. The set is COMPLETE: df fixes exactly which exist.
			auto od = [&](DijkstraFlag f, CharPtr nm, sig_var vals, sig_var dom, ValueComposition vc)
			{
				if (flags(df & f))
					sb.ResultContainerMember(nm, vals, dom, vc);
			};
			od(DijkstraFlag::ProdOdImpedance,      "impedance",           I,          R,  ValueComposition::Single);
			od(DijkstraFlag::ProdOdLinkSet,        "LinkSet",             E,          R,  ValueComposition::Sequence);
			od(DijkstraFlag::ProdOdAltImpedance,   "alt_imp",             I,          R,  ValueComposition::Single);
			od(DijkstraFlag::ProdOdLinkAttr,       "LinkAttr",            no_sig_var, R,  ValueComposition::Single);
			od(DijkstraFlag::ProdOrgFactor,        "D_i",                 no_sig_var, OZ, ValueComposition::Single);
			od(DijkstraFlag::ProdOrgDemand,        "M_ix",                no_sig_var, OZ, ValueComposition::Single);
			od(DijkstraFlag::ProdDstFactor,        "C_j",                 no_sig_var, DZ, ValueComposition::Single);
			od(DijkstraFlag::ProdDstSupply,        "M_xj",                no_sig_var, DZ, ValueComposition::Single);
			od(DijkstraFlag::ProdOrgNrDstZones,    "OrgZone_NrDstZones",  no_sig_var, OZ, ValueComposition::Single);
			od(DijkstraFlag::ProdOrgSumImp,        "OrgZone_SumImp",      I,          OZ, ValueComposition::Single);
			od(DijkstraFlag::ProdOrgSumLinkAttr,   "OrgZone_SumLinkAttr", no_sig_var, OZ, ValueComposition::Single);
			od(DijkstraFlag::ProdOrgMaxImp,        "OrgZone_MaxImp",      I,          OZ, ValueComposition::Single);
			od(DijkstraFlag::ProdLinkFlow,         "Link_flow",           no_sig_var, E,  ValueComposition::Single);
			od(DijkstraFlag::ProdOdOrgZone_rel,    "OrgZone_rel",         OZ,         R,  ValueComposition::Single);
			od(DijkstraFlag::ProdOdDstZone_rel,    "DstZone_rel",         DZ,         R,  ValueComposition::Single);
			od(DijkstraFlag::ProdOdStartPoint_rel, "StartPoint_rel",      X,          R,  ValueComposition::Single);
			od(DijkstraFlag::ProdOdEndPoint_rel,   "EndPoint_rel",        Y,          R,  ValueComposition::Single);
			sb.ResultMembersComplete();
		}
		else
		{
			sb.ResultAttr(I, DZ, ValueComposition::Single); // impedance_table: attribute<Imp>(dstZones)
			// the non-OD result attribute also carries a TraceBack sub-item
			// (attribute<Links>(Nodes)-shaped: domain v==N, values e==E).
			// NOT marked complete -- non-OD aggregate members (CheckFlags-gated)
			// are not enumerated here, so unknown members must defer, not error.
			if (flags(df & DijkstraFlag::ProdTraceBack))
				sb.ResultContainerMember("TraceBack", E, N, ValueComposition::Single);
		}
		return true;
	}

	bool CreateResult(TreeItemDualRef& resultHolder, const ArgSeqType& args, bool mustCalc) const override
	{
		DijkstraFlag df = m_OperFlags;

		arg_index argCounter = 0;
		const AbstrDataItem* paramStrA = AsDataItem(args[argCounter++]);
		MG_CHECK(paramStrA->HasVoidDomainGuarantee());

		SharedStr paramSpec = const_array_cast<SharedStr>(paramStrA)->GetIndexedValue(0);
		df = DijkstraFlag(df | ParseDijkstraString(paramSpec.c_str()));
		CheckFlags(DijkstraFlag(df));

		if (args.size() != CalcNrArgs(df))
			throwDmsErrF(
				"number of given arguments doesn't match the specification '{}': {} arguments given (including the specification), but {} expected"
			,	paramSpec.c_str()
			,	args.size()
			,	CalcNrArgs(df)
			); 

		// Argument extraction logic
		const AbstrDataItem* adiLinkImp             = AsDataItem(args[argCounter++]); 
		const AbstrDataItem* adiLinkF1              = AsDataItem(args[argCounter++]);
		const AbstrDataItem* adiLinkF2              = AsDataItem(args[argCounter++]);
		const AbstrDataItem* adiLinkBidirFlag       = flags(df & DijkstraFlag::BidirFlag) ? AsCheckedDataItem(args[argCounter++]) : nullptr;
		const AbstrDataItem* adiStartPointNode      = flags(df & DijkstraFlag::OrgNode) ? AsCheckedDataItem(args[argCounter++]) : nullptr;
		const AbstrDataItem* adiStartPointImpedance = flags(df & DijkstraFlag::OrgImp) ? AsCheckedDataItem(args[argCounter++]) : nullptr;
		const AbstrDataItem* adiStartPoinOrgZone    = flags(df & DijkstraFlag::OrgZone) ? AsCheckedDataItem(args[argCounter++]) : nullptr;
		const AbstrDataItem* adiOrgZoneLocation     = flags(df & DijkstraFlag::OrgZoneLoc) ? AsCheckedDataItem(args[argCounter++]) : nullptr;
		const AbstrDataItem* adiEndPointNode        = flags(df & DijkstraFlag::DstNode) ? AsCheckedDataItem(args[argCounter++]) : nullptr;
		const AbstrDataItem* adiEndPointImpedance   = flags(df & DijkstraFlag::DstImp) ? AsCheckedDataItem(args[argCounter++]) : nullptr;
		const AbstrDataItem* adiEndPointDstZone     = flags(df & DijkstraFlag::DstZone) ? AsCheckedDataItem(args[argCounter++]) : nullptr;
		const AbstrDataItem* adiDstZoneLocation     = flags(df & DijkstraFlag::DstZoneLoc) ? AsCheckedDataItem(args[argCounter++]) : nullptr;

		const AbstrDataItem* adiOrgMaxImp           = flags(df & DijkstraFlag::ImpCut) ? AsCheckedDataItem(args[argCounter++]) : nullptr;
		const AbstrDataItem* adiOrgMassLimit        = flags(df & DijkstraFlag::DstLimit) ? AsCheckedDataItem(args[argCounter++]) : nullptr;
		const AbstrDataItem* adiDstMassLimit        = flags(df & DijkstraFlag::DstLimit) ? AsCheckedDataItem(args[argCounter++]) : nullptr;

		const AbstrDataItem* adiEuclidicSqrDist     = flags(df & DijkstraFlag::UseEuclidicFilter) ? AsCheckedDataItem(args[argCounter++]) : nullptr;

		const AbstrDataItem* adiLinkAltImp          = flags(df & DijkstraFlag::UseAltLinkImp) ? AsCheckedDataItem(args[argCounter++]) : nullptr;
		const AbstrDataItem* adiLinkAttr            = flags(df & DijkstraFlag::UseLinkAttr  ) ? AsCheckedDataItem(args[argCounter++]) : nullptr;
		const AbstrDataItem* adiOrgMaxImp2          = flags(df & DijkstraFlag::Imp2Cut      ) ? AsCheckedDataItem(args[argCounter++]) : nullptr;
		const AbstrDataItem* adiImp2Epsilon         = flags(df & DijkstraFlag::Imp2Epsilon  ) ? AsCheckedDataItem(args[argCounter++]) : nullptr;
		const AbstrDataItem* adiLinkProfile         = flags(df & DijkstraFlag::TimeDependentAny) ? AsCheckedDataItem(args[argCounter++]) : nullptr;
		const AbstrDataItem* adiProfileSlotFactor   = flags(df & DijkstraFlag::TimeDependentAny) ? AsCheckedDataItem(args[argCounter++]) : nullptr;
		const AbstrDataItem* adiSlotDuration        = flags(df & DijkstraFlag::TimeDependentAny) ? AsCheckedDataItem(args[argCounter++]) : nullptr;
		const AbstrDataItem* adiDepartureTime       = flags(df & DijkstraFlag::TimeDependentAny) ? AsCheckedDataItem(args[argCounter++]) : nullptr;

		const AbstrDataItem* adiOrgMinImp  = flags(df & DijkstraFlag::OrgMinImp) ? AsCheckedDataItem(args[argCounter++]) : nullptr;
		const AbstrDataItem* adiDstMinImp  = flags(df & DijkstraFlag::DstMinImp) ? AsCheckedDataItem(args[argCounter++]) : nullptr;
		const AbstrDataItem* adiOrgMass    = flags(df & DijkstraFlag::InteractionVi) ? AsCheckedDataItem(args[argCounter++]) : nullptr;
		const AbstrDataItem* adiDstMass    = flags(df & DijkstraFlag::InteractionWj) ? AsCheckedDataItem(args[argCounter++]) : nullptr;
		const AbstrDataItem* adiDistDecayBetaParam  = flags(df & DijkstraFlag::DistDecay) ? AsCheckedDataItem(args[argCounter++]) : nullptr;
		const AbstrDataItem* adiDistLogitAlphaParam = flags(df & DijkstraFlag::DistLogit) ? AsCheckedDataItem(args[argCounter++]) : nullptr;
		const AbstrDataItem* adiDistLogitBetaParam  = flags(df & DijkstraFlag::DistLogit) ? AsCheckedDataItem(args[argCounter++]) : nullptr;
		const AbstrDataItem* adiDistLogitGammaParam = flags(df & DijkstraFlag::DistLogit) ? AsCheckedDataItem(args[argCounter++]) : nullptr;
		const AbstrDataItem* adiOrgAlpha            = flags(df & DijkstraFlag::InteractionAlpha) ? AsCheckedDataItem(args[argCounter++]) : nullptr;
		const AbstrDataItem* adiPrecalculatedNrDstZones = flags(df & DijkstraFlag::PrecalculatedNrDstZones) ? AsCheckedDataItem(args[argCounter++]) : nullptr;

		MG_CHECK(argCounter == args.size());

		const AbstrUnit* resultUnit;
		AbstrUnit* mutableResultUnit;
		AbstrDataItem* resDist;
		TreeItem* resultContext;

		dms_assert(adiLinkImp && adiLinkF1 && adiLinkF2);
		dms_assert((adiOrgMassLimit != nullptr) == (adiDstMassLimit != nullptr));
		const Unit<LinkType>* e        = checked_domain<LinkType>(adiLinkImp, "Link Impedance");
		const Unit<NodeType>* v        = const_unit_cast<NodeType>(adiLinkF1->GetAbstrValuesUnit());
		const Unit<ImpType>* impUnit = const_unit_cast<ImpType>(adiLinkImp->GetAbstrValuesUnit());
		const Unit<NodeType>* x = adiStartPointNode ? checked_domain<NodeType>(adiStartPointNode, "startPoint Node_rel") : v;
		const Unit<NodeType>* y = adiEndPointNode   ? checked_domain<NodeType>(adiEndPointNode, "endPoint Node_rel") : v;
		const Unit<NodeType>* orgZones = flags(df & DijkstraFlag::OD) ? (adiStartPoinOrgZone ? const_unit_cast<NodeType>(adiStartPoinOrgZone->GetAbstrValuesUnit()) : x) : nullptr;
		const Unit<NodeType>* dstZones = adiEndPointDstZone ? const_unit_cast<NodeType>(adiEndPointDstZone->GetAbstrValuesUnit()) : y;
		const AbstrUnit* orgZonesOrVoid = orgZones ? orgZones : Unit<Void>::GetStaticClass()->CreateDefault();

		assert(e && v && impUnit && x && y && (orgZones || !flags(df & DijkstraFlag::OD))&& dstZones);
		e->UnifyDomain(adiLinkF1->GetAbstrDomainUnit(), "Links", "Domain of FromNode_rel attribute", UM_Throw);
		e->UnifyDomain(adiLinkF2->GetAbstrDomainUnit(), "Links", "Domain of ToNode_rel attribute", UM_Throw);
		v->UnifyDomain(adiLinkF1->GetAbstrValuesUnit(), "Nodes", "Values of FromNode_rel attribute", UM_Throw);
		v->UnifyDomain(adiLinkF2->GetAbstrValuesUnit(), "Nodes", "Values of ToNode_rel attribute", UM_Throw);
		if (adiLinkBidirFlag) e->UnifyDomain(adiLinkBidirFlag->GetAbstrDomainUnit(), "Links", "Domain of Bidirectional flag attribute", UM_Throw);
		if (adiLinkBidirFlag) MG_USERCHECK(adiLinkBidirFlag->GetAbstrValuesUnit()->IsKindOf(Unit<Bool>::GetStaticClass()));
		if (adiStartPointNode) v->UnifyDomain(adiStartPointNode->GetAbstrValuesUnit(), "NodeSet", "Domain of StartLink Node_rel", UM_Throw);
		if (adiStartPointImpedance) x->UnifyDomain(adiStartPointImpedance->GetAbstrDomainUnit(), "StartLinks", "Domain of StartLink Impedance", UM_Throw);
		if (adiStartPoinOrgZone) x->UnifyDomain(adiStartPoinOrgZone->GetAbstrDomainUnit(), "StartLinks", "Domain of StartLink OrgZone_rel", UM_Throw);
		if (adiStartPointImpedance) impUnit->UnifyValues(adiStartPointImpedance->GetAbstrValuesUnit(), "LinkImpedances", "StartLink Impedances", UM_Throw);
		if (adiOrgZoneLocation)
		{
			assert(adiDstZoneLocation);
			assert(adiEuclidicSqrDist);
			// an impedance_table has no origin zones; CheckFlags lets startPoint(Node_rel,OrgZone_loc) through
			// for it, and the null orgZones was dereferenced right here
			MG_USERCHECK2(orgZones, "an OrgZone_loc for the euclid filter needs origin zones, which an impedance_table does not have; use impedance_matrix");
			orgZones->UnifyDomain(adiOrgZoneLocation->GetAbstrDomainUnit(), "OrgZones", "OrgZoneLoc", UM_Throw);
			MG_USERCHECK(adiOrgZoneLocation->GetValueComposition() == ValueComposition::Single);
			MG_USERCHECK(adiOrgZoneLocation->GetAbstrValuesUnit()->GetValueType()->GetValueClassID() == ValueWrap<euclid_location_t>::GetStaticClass()->GetValueClassID());
		}
		if (adiEndPointNode) v->UnifyDomain(adiEndPointNode->GetAbstrValuesUnit(), "NodeSet", "Domain of EndLink Node_rel ", UM_Throw);
		if (adiEndPointImpedance) y->UnifyDomain(adiEndPointImpedance->GetAbstrDomainUnit(), "EndLinks", "Domain of EndLink Impedance", UM_Throw);
		if (adiEndPointDstZone) y->UnifyDomain(adiEndPointDstZone->GetAbstrDomainUnit(), "EndLinks", "Domain of EndLink OrgZone_rel", UM_Throw);
		if (adiEndPointImpedance) impUnit->UnifyValues(adiEndPointImpedance->GetAbstrValuesUnit(), "LinkImpedances", "EndLink Impedances", UM_Throw);
		if (adiDstZoneLocation)
		{
			assert(adiOrgZoneLocation);
			assert(adiEuclidicSqrDist);
			dstZones->UnifyDomain(adiDstZoneLocation->GetAbstrDomainUnit(), "DstZones", "DstZoneLoc", UM_Throw);
			MG_USERCHECK(adiDstZoneLocation->GetValueComposition() == ValueComposition::Single);
			MG_USERCHECK(adiDstZoneLocation->GetAbstrValuesUnit()->GetValueType()->GetValueClassID() == ValueWrap<euclid_location_t>::GetStaticClass()->GetValueClassID());
		}
		if (adiOrgMaxImp)
		{
			MG_USERCHECK2(dynamic_cast<const Unit<MassType>*>(adiOrgMaxImp->GetAbstrValuesUnit())
				, "value type of orgZone_MaxImp doesn't match with the values type of Impedances"
			);

			orgZonesOrVoid->UnifyDomain(adiOrgMaxImp->GetAbstrDomainUnit(), "OrgZones", "Domain of orgZone_MaxImp", UnifyMode(UM_Throw | UM_AllowVoidRight));
			impUnit->UnifyValues(adiOrgMaxImp->GetAbstrValuesUnit(), "ImpedanceUnit", "Values of orgZone_MaxImp", UnifyMode(UM_Throw | UM_AllowDefault));
		}
		if (adiOrgMassLimit)
		{
			MG_USERCHECK2(dynamic_cast<const Unit<MassType>*>(adiOrgMassLimit->GetAbstrValuesUnit())
				, "value type of OrgZone_max_mass doesn't match with the values type of Impedances"
			);
			MG_USERCHECK2(dynamic_cast<const Unit<MassType>*>(adiDstMassLimit->GetAbstrValuesUnit())
				, "value type of DstZone_mass doesn't match with the values type of Impedances"
			);


			assert(adiDstMassLimit);
			adiOrgMassLimit->GetAbstrValuesUnit()->UnifyValues(adiDstMassLimit->GetAbstrValuesUnit(), "Values of OrgZone_max_mass", "Values of DstmassLimit", UnifyMode(UM_Throw | UM_AllowDefault));
			orgZonesOrVoid->UnifyDomain(adiOrgMassLimit->GetAbstrDomainUnit(), "OrgZones", "Domain of OrgZone_max_mass", UnifyMode(UM_Throw | UM_AllowVoidRight));
			dstZones->UnifyDomain(adiDstMassLimit->GetAbstrDomainUnit(), "DstZones", "Domain of DstZone_mass", UnifyMode(UM_Throw | UM_AllowVoidRight));
		}
		if (adiEuclidicSqrDist)
		{
			assert(adiOrgZoneLocation);
			assert(adiDstZoneLocation);
			MG_USERCHECK(!adiEuclidicSqrDist || adiEuclidicSqrDist->HasVoidDomainGuarantee());
			MG_USERCHECK(adiEuclidicSqrDist->GetValueComposition() == ValueComposition::Single);
			MG_USERCHECK(adiEuclidicSqrDist->GetAbstrValuesUnit()->GetValueType()->GetValueClassID() == ValueWrap<sqr_dist_t>::GetStaticClass()->GetValueClassID());
		}
		const Unit<ImpType>* imp2Unit= impUnit;
		CharPtr impUnitRef = "ImpUnit";
		if (adiLinkAltImp)
		{
			MG_USERCHECK2(dynamic_cast<const Unit<ImpType>*>(adiLinkAltImp->GetAbstrValuesUnit())
				, "value type of Alternative Impedances doesn't match with the values type of Impedances"
			);

			imp2Unit= const_unit_cast<ImpType>(adiLinkAltImp->GetAbstrValuesUnit());
			impUnitRef = "AltImpUnit";
			e->UnifyDomain(adiLinkAltImp->GetAbstrDomainUnit(), "Edges", "Domain of Alternative Impedances", UnifyMode(UM_Throw | UM_AllowVoidRight));
		}
		const Unit<ImpType>* linkAttrUnit = nullptr;
		if (adiLinkAttr)
		{
			MG_USERCHECK2(dynamic_cast<const Unit<MassType>*>(adiLinkAttr->GetAbstrValuesUnit())
				, "value type of Link Attribute doesn't match with the values type of Impedances"
			);


			linkAttrUnit = const_unit_cast<ImpType>(adiLinkAttr->GetAbstrValuesUnit());
		}
		if (adiOrgMaxImp2)
		{
			assert(adiLinkAltImp); // CheckFlags: Imp2Cut implies pareto implies alternative(link_imp), so imp2Unit is the alternative's
			orgZonesOrVoid->UnifyDomain(adiOrgMaxImp2->GetAbstrDomainUnit(), "OrgZones", "Domain of OrgZone_max_imp2", UnifyMode(UM_Throw | UM_AllowVoidRight));
			imp2Unit->UnifyValues(adiOrgMaxImp2->GetAbstrValuesUnit(), impUnitRef, "Values of OrgZone_max_imp2", UnifyMode(UM_Throw | UM_AllowDefault));
		}
		if (adiImp2Epsilon)
		{
			assert(adiLinkAltImp); // CheckFlags: Imp2Epsilon implies pareto implies alternative(link_imp)
			orgZonesOrVoid->UnifyDomain(adiImp2Epsilon->GetAbstrDomainUnit(), "OrgZones", "Domain of imp2_epsilon", UnifyMode(UM_Throw | UM_AllowVoidRight));
			// relative: a fraction, so without a metric; an epsilon in the unit of the second criterion, as
			// the builds until 2026-10-05 took it, is refused here instead of being read as a fraction
			MG_USERCHECK2(IsEmpty(adiImp2Epsilon->GetAbstrValuesUnit()->GetCurrMetric())
			,	"pareto: imp2_epsilon is relative, a dimensionless fraction from 0 to 1 (0.01 = 1%), and may not have a metric; earlier builds took a bucket width in the unit of the second criterion"
			);
			// a float of either size, whatever the type of the impedances, integer ones included; read as Float64
			const ValueClassID epsVcId = adiImp2Epsilon->GetAbstrValuesUnit()->GetValueType()->GetValueClassID();
			MG_USERCHECK2(epsVcId == ValueClassID::VT_Float32 || epsVcId == ValueClassID::VT_Float64
			,	"pareto: imp2_epsilon must be a float32 or float64 fraction from 0 to 1 (0.01 = 1%), also when the impedances are integers"
			);
		}
		if (adiLinkProfile) // timedependent() -- #1304
		{
			assert(adiProfileSlotFactor && adiSlotDuration && adiDepartureTime);
			e->UnifyDomain(adiLinkProfile->GetAbstrDomainUnit(), "Links", "Domain of link_profile_rel", UM_Throw);
			const ValueClassID profileVcId = adiLinkProfile->GetAbstrValuesUnit()->GetValueType()->GetValueClassID();
			MG_USERCHECK2(profileVcId == ValueClassID::VT_UInt8 || profileVcId == ValueClassID::VT_UInt16 || profileVcId == ValueClassID::VT_UInt32
			,	"timedependent: link_profile_rel must be a relation from the links to a profile unit of uint8, uint16 or uint32"
			);

			// relative to free flow, so without a metric, as imp2_epsilon
			MG_USERCHECK2(IsEmpty(adiProfileSlotFactor->GetAbstrValuesUnit()->GetCurrMetric())
			,	"timedependent: profile_slot_factor is the speed relative to free flow (1 = free flow, 0.5 = half the speed) and may not have a metric"
			);
			const ValueClassID factorVcId = adiProfileSlotFactor->GetAbstrValuesUnit()->GetValueType()->GetValueClassID();
			MG_USERCHECK2(factorVcId == ValueClassID::VT_Float32 || factorVcId == ValueClassID::VT_Float64
			,	"timedependent: profile_slot_factor must be a float32 or float64 speed relative to free flow (1 = free flow), also when the impedances are integers"
			);

			MG_USERCHECK2(adiSlotDuration->HasVoidDomainGuarantee(), "timedependent: slot_duration must be a parameter");
			MG_USERCHECK2(dynamic_cast<const Unit<ImpType>*>(adiSlotDuration->GetAbstrValuesUnit())
			,	"timedependent: the value type of slot_duration doesn't match with the value type of the link impedances"
			);
			// in the unit of the impedance the profiles apply to: the link impedance, or with timedependent_alt the alternative one
			const Unit<ImpType>* tdUnit = flags(df & DijkstraFlag::TimeDependentAlt) ? imp2Unit : impUnit;
			CharPtr tdUnitRef = flags(df & DijkstraFlag::TimeDependentAlt) ? "AltImpUnit" : "ImpedanceUnit";
			tdUnit->UnifyValues(adiSlotDuration->GetAbstrValuesUnit(), tdUnitRef, "Values of slot_duration", UnifyMode(UM_Throw | UM_AllowDefault));

			orgZonesOrVoid->UnifyDomain(adiDepartureTime->GetAbstrDomainUnit(), "OrgZones", "Domain of departure_time", UnifyMode(UM_Throw | UM_AllowVoidRight));
			MG_USERCHECK2(dynamic_cast<const Unit<ImpType>*>(adiDepartureTime->GetAbstrValuesUnit())
			,	"timedependent: the value type of departure_time doesn't match with the value type of the link impedances"
			);
			tdUnit->UnifyValues(adiDepartureTime->GetAbstrValuesUnit(), tdUnitRef, "Values of departure_time", UnifyMode(UM_Throw | UM_AllowDefault));
		}
		if (adiOrgMinImp)
		{
			orgZonesOrVoid->UnifyDomain(adiOrgMinImp->GetAbstrDomainUnit(), "OrgZones", "Domain of OrgMinImp", UnifyMode(UM_Throw | UM_AllowVoidRight));
			imp2Unit->UnifyValues(adiOrgMinImp->GetAbstrValuesUnit(), impUnitRef, "Values of OrgMinImp", UnifyMode(UM_Throw | UM_AllowDefault));
		}
		if (adiDstMinImp)
		{
			dstZones->UnifyDomain(adiDstMinImp->GetAbstrDomainUnit(), "DstZones", "Domain of DstMinImp", UnifyMode(UM_Throw | UM_AllowVoidRight));
			imp2Unit->UnifyValues(adiDstMinImp->GetAbstrValuesUnit(), impUnitRef, "Values of DstMinImp", UnifyMode(UM_Throw | UM_AllowDefault));
		}
		if (adiOrgMass)
		{
			assert(adiDistDecayBetaParam);
			orgZonesOrVoid->UnifyDomain(adiOrgMass->GetAbstrDomainUnit(), "OrgZones", "Domain of OrgMass attribute", UnifyMode(UM_Throw | UM_AllowVoidRight));
			MG_USERCHECK2(dynamic_cast<const Unit<MassType>*>(adiOrgMass->GetAbstrValuesUnit())
				, "value type of the OrgMass attribute doesn't match with the value type of Impedance");
		}
		if (adiDistDecayBetaParam)
		{
			MG_USERCHECK(adiDistDecayBetaParam->HasVoidDomainGuarantee());
			MG_USERCHECK2(dynamic_cast<const Unit<ParamType>*>(adiDistDecayBetaParam->GetAbstrValuesUnit())
				,	"value type of DistDecayBetaParam should be Float64"
			);
		}
		if (adiDistLogitAlphaParam)
		{
			MG_USERCHECK(adiDistLogitAlphaParam->HasVoidDomainGuarantee());
			MG_USERCHECK2(dynamic_cast<const Unit<ParamType>*>(adiDistLogitAlphaParam->GetAbstrValuesUnit())
				, "value type of DistLogitAlphaParam should be Float64"
			);
		}
		if (adiDistLogitBetaParam)
		{
			MG_USERCHECK(!adiDistLogitBetaParam || adiDistLogitBetaParam->HasVoidDomainGuarantee());
			MG_USERCHECK2(dynamic_cast<const Unit<ParamType>*>(adiDistLogitBetaParam->GetAbstrValuesUnit())
				, "value type of DistLogitBetaParam should be Float64"
			);
		}
		if (adiDistLogitGammaParam)
		{
			MG_USERCHECK(!adiDistLogitGammaParam || adiDistLogitGammaParam->HasVoidDomainGuarantee());
			MG_USERCHECK2(dynamic_cast<const Unit<ParamType>*>(adiDistLogitGammaParam->GetAbstrValuesUnit())
				, "value type of DistLogitGammaParam should be Float64"
			);
		}
		assert(adiDistDecayBetaParam || (!adiOrgMass && !adiDstMass));
		if (adiDstMass)
		{
			dstZones->UnifyDomain(adiDstMass->GetAbstrDomainUnit(), "DstZones", "Domain of DstMass attribute", UnifyMode(UM_Throw | UM_AllowVoidRight));
			MG_USERCHECK2(dynamic_cast<const Unit<MassType>*>(adiDstMass->GetAbstrValuesUnit())
				, "value type of the DstMass doesn't match with the value type of Impedance"
			);
		}
		if (adiOrgAlpha)
		{
			orgZonesOrVoid->UnifyDomain(adiOrgAlpha->GetAbstrDomainUnit(), "OrgZones", "Domain of OrgAlpha attribute", UnifyMode(UM_Throw | UM_AllowVoidRight));
			MG_USERCHECK2(dynamic_cast<const Unit<MassType>*>(adiOrgAlpha->GetAbstrValuesUnit())
				, "value type of OrgAlpha doesn't match with the value type of Impedance"
			);
		}
		if (adiPrecalculatedNrDstZones)
		{
			MG_CHECK(flags(df & DijkstraFlag::OD));
			orgZonesOrVoid->UnifyDomain(adiPrecalculatedNrDstZones->GetAbstrDomainUnit(), "OrgZones", "Domain of precalculated number of destination zones", UM_Throw);
			MG_USERCHECK2(dynamic_cast<const Unit<ZoneType>*>(adiPrecalculatedNrDstZones->GetAbstrValuesUnit())
				, "Precalculated number of destination zones (aka PrecalculatedNrDstZones) expected as UInt32 values"
			)
		}

		if (flags(df & DijkstraFlag::OD))
		{ 
			auto mutableResultUnit_owner = GetResultUnitClass(df)->CreateResultUnit(resultHolder.GetNew()); mutableResultUnit = mutableResultUnit_owner.get();
			mutableResultUnit->SetTSF(TSF_Categorical);
			resultHolder = mutableResultUnit;
			resultUnit = mutableResultUnit;
			resultContext = resultHolder.GetNew();
			resDist = flags(df & DijkstraFlag::ProdOdImpedance)
				? CreateDataItem(resultContext, GetTokenID_mt("impedance"), resultUnit, impUnit).get() // owned by resultContext
				: nullptr;
		}
		else
		{
			mutableResultUnit = nullptr;
			resultUnit = dstZones;
			if (!resultHolder)
				resultHolder = CreateCacheDataItem(resultUnit, impUnit);
			resultContext = resultHolder.GetNew();
			resDist = AsDataItem(resultContext);
		}
			
		AbstrDataItem* resTB= nullptr;
		if (flags(df & DijkstraFlag::ProdTraceBack))
		{
			dms_assert(!flags(df & DijkstraFlag::OD));
			resTB = CreateDataItem(resultContext, GetTokenID_mt("TraceBack"), v, e).get(); // owned by resultContext
			resTB->SetTSF(TSF_Categorical);
		}

		AbstrDataItem* resLS = flags(df & DijkstraFlag::ProdOdLinkSet)
			?	CreateDataItem(resultContext, GetTokenID_mt("LinkSet"), resultUnit, e, ValueComposition::Sequence).get() // owned by resultContext
			:	nullptr;
		if (resLS) resLS->SetTSF(TSF_Categorical);

		AbstrDataItem* resAltLinkImp = flags(df & DijkstraFlag::ProdOdAltImpedance)
			? CreateDataItem(resultContext, GetTokenID_mt("alt_imp"), resultUnit, imp2Unit).get() // owned by resultContext
			:	nullptr;

		AbstrDataItem* resLinkAttr = flags(df & DijkstraFlag::ProdOdLinkAttr)
			? CreateDataItem(resultContext, GetTokenID_mt("LinkAttr"), resultUnit, linkAttrUnit).get() // owned by resultContext
			: nullptr;

		auto mijMassUnit = Unit<MassType>::GetStaticClass()->CreateDefault();
		auto orgMassUnit = adiOrgMass ? adiOrgMass->GetAbstrValuesUnit() : mijMassUnit;
		auto dstMassUnit = adiDstMass ? adiDstMass->GetAbstrValuesUnit() : mijMassUnit;

		AbstrDataItem* resOrgFactor = flags(df & DijkstraFlag::ProdOrgFactor)
			? CreateDataItem(resultContext, GetTokenID_mt("D_i"), orgZonesOrVoid, dstMassUnit).get() // owned by resultContext
			: nullptr;
		AbstrDataItem* resOrgDemand = flags(df & DijkstraFlag::ProdOrgDemand)
			? CreateDataItem(resultContext, GetTokenID_mt("M_ix"), orgZonesOrVoid, mijMassUnit).get() // owned by resultContext
			: nullptr;

		AbstrDataItem* resDstFactor = flags(df & DijkstraFlag::ProdDstFactor)
			? CreateDataItem(resultContext, GetTokenID_mt("C_j"), dstZones, orgMassUnit).get() // owned by resultContext
			: nullptr;
		AbstrDataItem* resDstSupply = flags(df & DijkstraFlag::ProdDstSupply)
			? CreateDataItem(resultContext, GetTokenID_mt("M_xj"), dstZones, mijMassUnit).get() // owned by resultContext
			: nullptr;

		// a count, so a plain count unit: in the destination zone unit the count of an origin that reaches every zone lay outside its own range (GEO-A30)
		AbstrDataItem* resOrgNrDstZones = flags(df & DijkstraFlag::ProdOrgNrDstZones)
			? CreateDataItem(resultContext, GetTokenID_mt("OrgZone_NrDstZones"), orgZonesOrVoid, Unit<ZoneType>::GetStaticClass()->CreateDefault()).get() // owned by resultContext
			: nullptr;

		AbstrDataItem* resOrgSumImp = flags(df & DijkstraFlag::ProdOrgSumImp)
			? CreateDataItem(resultContext, GetTokenID_mt("OrgZone_SumImp"), orgZonesOrVoid, imp2Unit).get() // owned by resultContext
			: nullptr;

		AbstrDataItem* resOrgSumLinkAttr = flags(df & DijkstraFlag::ProdOrgSumLinkAttr)
			? CreateDataItem(resultContext, GetTokenID_mt("OrgZone_SumLinkAttr"), orgZonesOrVoid, linkAttrUnit).get() // owned by resultContext
			: nullptr;

		AbstrDataItem* resOrgMaxImp = flags(df & DijkstraFlag::ProdOrgMaxImp)
			? CreateDataItem(resultContext, GetTokenID_mt("OrgZone_MaxImp"), orgZonesOrVoid, impUnit).get() // owned by resultContext
			: nullptr;

		AbstrDataItem* resLinkFlow = flags(df & DijkstraFlag::ProdLinkFlow)
			? CreateDataItem(resultContext, GetTokenID_mt("Link_flow"), e, orgMassUnit).get() // owned by resultContext; without v_i each origin weighs 1, and adiOrgMass was null here
			: nullptr;
		AbstrDataItem* resSrcZone = flags(df & DijkstraFlag::ProdOdOrgZone_rel)
			? CreateDataItem(resultContext, GetTokenID_mt("OrgZone_rel"), resultUnit, orgZonesOrVoid).get() // owned by resultContext
			: nullptr;
		if (resSrcZone) resSrcZone->SetTSF(TSF_Categorical);

		AbstrDataItem* resDstZone = flags(df & DijkstraFlag::ProdOdDstZone_rel)
			? CreateDataItem(resultContext, GetTokenID_mt("DstZone_rel"), resultUnit, dstZones).get() // owned by resultContext
			: nullptr;
		if (resDstZone) resDstZone->SetTSF(TSF_Categorical);

		AbstrDataItem* resStartPoint = flags(df & DijkstraFlag::ProdOdStartPoint_rel)
			? CreateDataItem(resultContext, GetTokenID_mt("StartPoint_rel"), resultUnit, x).get() // owned by resultContext
			: nullptr;
		if (resStartPoint) resStartPoint->SetTSF(TSF_Categorical);
		AbstrDataItem* resEndPoint = flags(df & DijkstraFlag::ProdOdEndPoint_rel)
			? CreateDataItem(resultContext, GetTokenID_mt("EndPoint_rel"), resultUnit, y).get() // owned by resultContext
			: nullptr;
		if (resEndPoint) resEndPoint->SetTSF(TSF_Categorical);

		if (mustCalc)
		{
			DataReadLock arg1Lock(adiLinkImp);
			DataReadLock argLinkF1Lock(adiLinkF1);
			DataReadLock argLinkF2Lock(adiLinkF2);
			DataReadLock argLinkFlagLock(adiLinkBidirFlag);
			DataReadLock arg4Lock(adiStartPointNode);
			DataReadLock arg5Lock(adiStartPointImpedance);
			DataReadLock arg6Lock(adiStartPoinOrgZone);
			DataReadLock arg7Lock(adiEndPointNode);
			DataReadLock arg8Lock(adiEndPointImpedance);
			DataReadLock arg9Lock(adiEndPointDstZone);

			DataReadLock argALock(adiOrgMaxImp);
			DataReadLock argBLock(adiOrgMassLimit);
			DataReadLock argCLock(adiDstMassLimit);
			DataReadLock argWLock(adiLinkAltImp);
			DataReadLock argA2Lock(adiOrgMaxImp2);
			DataReadLock argE2Lock(adiImp2Epsilon);
			DataReadLock argLinkProfileLock(adiLinkProfile);
			DataReadLock argProfileSlotFactorLock(adiProfileSlotFactor);
			DataReadLock argSlotDurationLock(adiSlotDuration);
			DataReadLock argDepartureTimeLock(adiDepartureTime);
			DataReadLock argOrgMassLock(adiOrgMass);
			DataReadLock argDstMassLock(adiDstMass);
			DataReadLock argDistDecayB(adiDistDecayBetaParam);
			DataReadLock argDistLogitA(adiDistLogitAlphaParam);
			DataReadLock argDistLogitB(adiDistLogitBetaParam);
			DataReadLock argDistLogitC(adiDistLogitGammaParam);
			DataReadLock argOrgAlphaLock(adiOrgAlpha);
			DataReadLock argPrecalculatedNrDstZonesLock(adiPrecalculatedNrDstZones);

			DataReadLock argOrgZoneLocationLock(adiOrgZoneLocation);
			DataReadLock argDstZoneLocationLock(adiDstZoneLocation);
			DataReadLock argEuclidicSqrDistLock(adiEuclidicSqrDist);

			const ArgImpType* argLinkImp = const_array_cast<ImpType>(adiLinkImp);
			const ArgNodeType* argLinkF1 = const_array_cast<NodeType>(adiLinkF1);
			const ArgNodeType* argLinkF2 = const_array_cast<NodeType>(adiLinkF2);
			const ArgFlagType* argLinkBidirFlag = const_opt_array_checkedcast<Bool     >(adiLinkBidirFlag);
			const SrcNodeType* argStartPointNode = const_opt_array_checkedcast<NodeType >(adiStartPointNode);
			const SrcDistType* argStartPointImpedance = const_opt_array_checkedcast<ImpType  >(adiStartPointImpedance);
			const SrcZoneType* argStartPoinOrgZone = const_opt_array_checkedcast<ZoneType >(adiStartPoinOrgZone);
			const ZoneLocType* argOrgZoneLocation  = const_opt_array_checkedcast<euclid_location_t >(adiOrgZoneLocation);
			const DstNodeType* argEndPointNode = const_opt_array_checkedcast<NodeType >(adiEndPointNode);
			const DstDistType* argEndPointImpedance = const_opt_array_checkedcast<ImpType  >(adiEndPointImpedance);
			const DstZoneType* argEndPointDstZone = const_opt_array_checkedcast<ZoneType >(adiEndPointDstZone);
			const ZoneLocType* argDstZoneLocation = const_opt_array_checkedcast<euclid_location_t >(adiDstZoneLocation);
			const DstZoneType* argPrecalculatedNrDstZones = const_opt_array_checkedcast<ZoneType >(adiPrecalculatedNrDstZones);
			const ArgImpType* argOrgMinImp = const_opt_array_checkedcast<ImpType  >(adiOrgMinImp);
			const ArgImpType* argDstMinImp = const_opt_array_checkedcast<ImpType  >(adiDstMinImp);
			const ArgImpType* argOrgMaxImp = const_opt_array_checkedcast<ImpType  >(adiOrgMaxImp);
			const ArgImpType* argOrgMaxImp2 = const_opt_array_checkedcast<ImpType  >(adiOrgMaxImp2);
			const ArgImpType* argDepartureTime = const_opt_array_checkedcast<ImpType  >(adiDepartureTime);
			// imp2_epsilon (#1282): a float32 or float64 fraction per origin zone or one value, read as Float64
			std::vector<Float64> imp2EpsilonData;
			if (adiImp2Epsilon)
			{
				auto epsObj = adiImp2Epsilon->GetCurrRefObj(); // argE2Lock holds the data
				const SizeT nrEps = adiImp2Epsilon->GetAbstrDomainUnit()->GetCount();
				imp2EpsilonData.resize(nrEps);
				for (SizeT i = 0; i != nrEps; ++i)
					imp2EpsilonData[i] = epsObj->GetValueAsFloat64(i);
			}
			// timedependent() and timedependent_alt() (#1304): the profile per link read as uint32, whatever its value type;
			// the factors are read in place, float32 or float64 as given, as a profile per link of a national network is
			// some 10^8 of them
			std::vector<UInt32> linkProfileData;
			typename DataArray<Float32>::locked_cseq_t slotFactor32Data;
			typename DataArray<Float64>::locked_cseq_t slotFactor64Data;
			UInt32  nrSlots = 0;
			Float64 slotDuration = 0.0;
			if (adiLinkProfile)
			{
				const AbstrUnit* profileUnit = adiLinkProfile->GetAbstrValuesUnit();
				if (!profileUnit->IsOrdinalAndZeroBased())
					throwErrorF("dijkstra", "timedependent: the profile unit must have a range that starts at 0, as its ids are used as indices, but its range is {}"
						, profileUnit->GetRangeAsStr(FormattingFlags::None).c_str());
				const SizeT nrProfiles = profileUnit->GetCount();
				const SizeT nrFactors = adiProfileSlotFactor->GetAbstrDomainUnit()->GetCount();
				if (nrProfiles)
				{
					if (!nrFactors || nrFactors % nrProfiles)
						throwErrorF("dijkstra", "timedependent: profile_slot_factor has {} elements, which is not a positive multiple of the {} profiles of link_profile_rel"
							" (one factor per profile and time slot, profile-major, as combine(Profiles, TimeSlots) gives)"
							, nrFactors, nrProfiles);
					MG_USERCHECK2(nrFactors / nrProfiles <= MAX_VALUE(UInt32), "timedependent: too many time slots per profile");
					nrSlots = UInt32(nrFactors / nrProfiles);
				}

				{
					auto obj = adiLinkProfile->GetCurrRefObj(); // argLinkProfileLock holds the data
					const SizeT nrLinks = adiLinkProfile->GetAbstrDomainUnit()->GetCount();
					linkProfileData.resize(nrLinks);
					SizeT nrRead = 0;
					auto trd = obj->GetTiledRangeData();
					for (tile_id t = 0, tn = trd->GetNrTiles(); t != tn; ++t)
						nrRead += obj->GetValuesAsUInt32Array(tile_loc(t, 0), nrLinks - nrRead, linkProfileData.data() + nrRead);
					MG_CHECK(nrRead == nrLinks);
				}
				for (SizeT link = 0, n = linkProfileData.size(); link != n; ++link)
					if (IsDefined(linkProfileData[link]) && linkProfileData[link] >= nrProfiles)
						throwErrorF("dijkstra", "timedependent: link {} has profile {}, outside the {} profiles of link_profile_rel"
							, link, linkProfileData[link], nrProfiles);

				auto checkFactors = [nrSlots](const auto& factors)
				{
					for (SizeT i = 0, n = factors.size(); i != n; ++i)
					{
						Float64 factor = factors[i];
						if (!(factor > 0.0 && std::isfinite(factor)))
							throwErrorF("dijkstra", "timedependent: profile_slot_factor must be a positive speed relative to factor 1, but element {} (profile {}, slot {}) is {}"
								, i, nrSlots ? i / nrSlots : 0, nrSlots ? i % nrSlots : i, factor);
					}
				};
				if (adiProfileSlotFactor->GetAbstrValuesUnit()->GetValueType()->GetValueClassID() == ValueClassID::VT_Float32)
				{
					slotFactor32Data = const_array_cast<Float32>(adiProfileSlotFactor)->GetLockedDataRead();
					checkFactors(slotFactor32Data);
				}
				else
				{
					slotFactor64Data = const_array_cast<Float64>(adiProfileSlotFactor)->GetLockedDataRead();
					checkFactors(slotFactor64Data);
				}

				CheckDefineMode(adiSlotDuration, "slot_duration");
				slotDuration = adiSlotDuration->GetCurrRefObj()->GetValueAsFloat64(0);
				if (!(slotDuration > 0.0 && std::isfinite(slotDuration)))
					throwErrorF("dijkstra", "timedependent: slot_duration must be positive, but is {}", slotDuration);
			}
			const ArgMassType* argOrgMassLimit = const_opt_array_checkedcast<MassType >(adiOrgMassLimit);
			const ArgMassType* argDstMassLimit = const_opt_array_checkedcast<MassType >(adiDstMassLimit);
			const ArgImpType* argLinkAltImp = const_opt_array_checkedcast<MassType >(adiLinkAltImp);
			const ArgImpType* argLinkAttr = const_opt_array_checkedcast<MassType >(adiLinkAttr);
			const ArgSMType* argOrgMass = const_opt_array_checkedcast<MassType >(adiOrgMass);
			const ArgDMType* argDstMass = const_opt_array_checkedcast<MassType >(adiDstMass);
			const ArgParamType* argDistDecayBetaParam = const_opt_array_checkedcast<ParamType>(adiDistDecayBetaParam);
			const ArgParamType* argDistLogitAlphaParam = const_opt_array_checkedcast<ParamType>(adiDistLogitAlphaParam);
			const ArgParamType* argDistLogitBetaParam = const_opt_array_checkedcast<ParamType>(adiDistLogitBetaParam);
			const ArgParamType* argDistLogitGammaParam = const_opt_array_checkedcast<ParamType>(adiDistLogitGammaParam);
			const ArgParamType* argOrgAlpha = const_opt_array_checkedcast<ParamType>(adiOrgAlpha);

			if (IsDefined(vector_find_if(argLinkImp->GetLockedDataRead(), [](ImpType v) { return v < 0;  })))
				throwDmsErrD("Illegal negative value in Impedance data");

			// pareto: the alternative impedances and the start/end offsets now DRIVE pruning, so
			// they get the same nonnegativity requirement as the primary impedance -- a negative
			// imp2 cycle would make the per-node label set unbounded, and the parked-endpoint
			// release order assumes nonnegative offsets.
			if (flags(df & DijkstraFlag::BiCriteria))
			{
				if (IsDefined(vector_find_if(argLinkAltImp->GetLockedDataRead(), [](ImpType v) { return v < 0; })))
					throwDmsErrD("pareto: illegal negative value in alternative Impedance data");
				if (argStartPointImpedance && IsDefined(vector_find_if(argStartPointImpedance->GetLockedDataRead(), [](ImpType v) { return v < 0; })))
					throwDmsErrD("pareto: illegal negative value in startPoint impedance data");
				if (argEndPointImpedance && IsDefined(vector_find_if(argEndPointImpedance->GetLockedDataRead(), [](ImpType v) { return v < 0; })))
					throwDmsErrD("pareto: illegal negative value in endPoint impedance data");
				if (std::any_of(imp2EpsilonData.begin(), imp2EpsilonData.end(), [](Float64 v) { return !(v >= 0.0 && v <= 1.0); }))
					throwDmsErrD("pareto: imp2_epsilon must be a fraction from 0 to 1 (0.01 = 1%); earlier builds took a bucket width in the unit of the second criterion");
			}

			bool isBidirectional = flags(df & (DijkstraFlag::Bidirectional|DijkstraFlag::BidirFlag));
			
			sqr_dist_t euclidicSqrDist = MAX_VALUE(sqr_dist_t); 
			if (adiEuclidicSqrDist)
				euclidicSqrDist = const_array_cast<sqr_dist_t>(adiEuclidicSqrDist)->GetTile(0)[0];

			CheckDefineMode(adiLinkImp, "Link_impedance");
			CheckNoneMode  (adiLinkF1, "Link_Node1_rel");
			CheckNoneMode  (adiLinkF2, "Link_Node2_rel");
			CheckNoneMode  (adiStartPointNode, "startPoint_Node_rel");
			CheckDefineMode(adiStartPointImpedance, "startPoint_impedance");
			CheckNoneMode  (adiStartPoinOrgZone, "startPoint_OrgZone_rel");
			CheckNoneMode  (adiEndPointNode, "endPoint_Node_rel");
			CheckDefineMode(adiEndPointImpedance, "endPoint_impedance");
			CheckNoneMode(adiEndPointDstZone, "endPoint_DstZone_rel");

			CheckDefineMode(adiOrgMaxImp, "OrgZone_MaxImpedance");
			CheckDefineMode(adiOrgMaxImp2, "OrgZone_max_imp2");
			CheckDefineMode(adiImp2Epsilon, "imp2_epsilon");
			CheckDefineMode(adiDepartureTime, "departure_time");
			CheckDefineMode(adiOrgMassLimit, "OrgZone_MaxMass");
			CheckDefineMode(adiDstMassLimit, "DstZone_MassLimit");
			CheckDefineMode(adiLinkAltImp, "Link_AltImpedance");
			CheckDefineMode(adiOrgMass, "OrgZone_Mass");
			CheckDefineMode(adiDstMass, "DstZone_Mass");
			CheckDefineMode(adiDistDecayBetaParam, "DistDecayBeta");
			CheckDefineMode(adiDistLogitAlphaParam, "DistLogitAlpha");
			CheckDefineMode(adiDistLogitBetaParam, "DistLogitBeta");
			CheckDefineMode(adiDistLogitGammaParam, "DistLogitGamma");
			CheckDefineMode(adiOrgAlpha, "OrgZone_Alpha");

			auto linkImpData           = argLinkImp->GetLockedDataRead();
			auto linkF1Data            = argLinkF1->GetLockedDataRead();
			auto linkF2Data            = argLinkF2->GetLockedDataRead();
			auto linkBidirFlagData     = argLinkBidirFlag       ? argLinkBidirFlag      ->GetLockedDataRead() : typename ArgFlagType ::locked_cseq_t();
			auto startpointNodeData    = argStartPointNode      ? argStartPointNode     ->GetLockedDataRead() : typename SrcNodeType ::locked_cseq_t();
			auto startpointImpData     = argStartPointImpedance ? argStartPointImpedance->GetLockedDataRead() : typename SrcDistType ::locked_cseq_t();
			auto startpointOrgZoneData = argStartPoinOrgZone    ? argStartPoinOrgZone   ->GetLockedDataRead() : typename SrcZoneType ::locked_cseq_t();
			auto orgZoneLocationData   = argOrgZoneLocation     ? argOrgZoneLocation    ->GetLockedDataRead() : typename ZoneLocType ::locked_cseq_t();
			auto endPoint_Node_rel_Data= argEndPointNode        ? argEndPointNode       ->GetLockedDataRead() : typename DstNodeType ::locked_cseq_t();
			auto endpointImpData       = argEndPointImpedance   ? argEndPointImpedance  ->GetLockedDataRead() : typename DstDistType ::locked_cseq_t();
			auto endpointDstZoneData   = argEndPointDstZone     ? argEndPointDstZone    ->GetLockedDataRead() : typename DstZoneType ::locked_cseq_t();
			auto dstZoneLocationData   = argDstZoneLocation     ? argDstZoneLocation    ->GetLockedDataRead() : typename ZoneLocType ::locked_cseq_t();
			auto orgMinImpData         = argOrgMinImp           ? argOrgMinImp          ->GetLockedDataRead() : typename ArgImpType ::locked_cseq_t();
			auto dstMinImpData         = argDstMinImp           ? argDstMinImp          ->GetLockedDataRead() : typename ArgImpType ::locked_cseq_t();
			auto orgMaxImpedances      = argOrgMaxImp           ? argOrgMaxImp          ->GetLockedDataRead() : typename ArgImpType ::locked_cseq_t();
			auto orgMaxImp2Data        = argOrgMaxImp2          ? argOrgMaxImp2         ->GetLockedDataRead() : typename ArgImpType ::locked_cseq_t();
			auto departureTimeData     = argDepartureTime       ? argDepartureTime      ->GetLockedDataRead() : typename ArgImpType ::locked_cseq_t();
			auto orgMassLimit          = argOrgMassLimit        ? argOrgMassLimit       ->GetLockedDataRead() : typename ArgMassType ::locked_cseq_t();
			auto dstMassLimit          = argDstMassLimit        ? argDstMassLimit       ->GetLockedDataRead() : typename ArgMassType ::locked_cseq_t();
			auto altWeight             = argLinkAltImp          ? argLinkAltImp         ->GetLockedDataRead() : typename ArgImpType ::locked_cseq_t();
			auto linkAttr              = argLinkAttr            ? argLinkAttr           ->GetLockedDataRead() : typename ArgImpType ::locked_cseq_t();
			auto tgOrgMass             = argOrgMass             ? argOrgMass            ->GetLockedDataRead() : typename ArgSMType ::locked_cseq_t();
			auto tgDstMass             = argDstMass             ? argDstMass            ->GetLockedDataRead() : typename ArgDMType ::locked_cseq_t();
			auto tgDistDecayBetaParam  = argDistDecayBetaParam  ? argDistDecayBetaParam ->GetLockedDataRead() : typename ArgParamType ::locked_cseq_t();
			auto tgDistLogitA          = argDistLogitAlphaParam ? argDistLogitAlphaParam->GetLockedDataRead() : typename ArgParamType ::locked_cseq_t();
			auto tgDistLogitB          = argDistLogitBetaParam  ? argDistLogitBetaParam ->GetLockedDataRead() : typename ArgParamType ::locked_cseq_t();
			auto tgDistLogitC          = argDistLogitGammaParam ? argDistLogitGammaParam->GetLockedDataRead() : typename ArgParamType ::locked_cseq_t();
			auto tgOrgAlpha            = argOrgAlpha            ? argOrgAlpha           ->GetLockedDataRead() : typename ArgParamType ::locked_cseq_t();

			// a negative destination mass makes the summed potential negative and its log NaN
			for (auto dstMass : tgDstMass)
				if (dstMass < 0)
					throwErrorD("dijkstra", "the destination mass argument contains a negative value");

			// timedependent(): the time slots count from time 0, so a departure before it has no slot
			for (auto departure : departureTimeData)
				if (!(Float64(departure) >= 0.0))
					throwErrorD("dijkstra", "timedependent: departure_time contains a negative value");

			// Node and zone ids index the arrays from 0: on a unit whose range starts elsewhere, as for imported ids
			// (range(uint32, 1, N + 1)), a node or zone id of N passed the range check and wrote one past the end (GEO-A20).
			std::pair<const AbstrUnit*, CharPtr> idUnits[] = { { v, "node unit" }, { orgZonesOrVoid, "origin zone unit" }, { dstZones, "destination zone unit" } };
			for (auto [u, role] : idUnits)
				if (u->GetValueType() != ValueWrap<Void>::GetStaticClass() && !u->IsOrdinalAndZeroBased())
					throwErrorF("dijkstra", "the {} must have a range that starts at 0, as its ids are used as indices, but its range is {}"
						, role, u->GetRangeAsStr(FormattingFlags::None).c_str());

			NetworkInfo<NodeType, ZoneType, ImpType> networkInfo(
				v->GetCount(), e->GetCount()
			,	x->GetCount(), y->GetCount()
			,	orgZonesOrVoid->GetCount(), dstZones->GetCount()
			,	ZoneInfo<NodeType, ZoneType, ImpType>{startpointNodeData.begin(), startpointImpData.begin(), startpointOrgZoneData.begin(), orgZoneLocationData.begin()}
			,	ZoneInfo<NodeType, ZoneType, ImpType>{endPoint_Node_rel_Data.begin(), endpointImpData.begin(), endpointDstZoneData.begin(), dstZoneLocationData.begin()}
			);

			auto linkImpDataPtr = linkImpData.begin();
			GraphInfo<NodeType, LinkType, ImpType> graph{ linkF1Data.begin(), linkF2Data.begin(), linkImpDataPtr, {}, {} };
			// timedependent() applies the profiles to the link impedance, timedependent_alt() to the alternative one
			LinkProfiles<ImpType> imp2Profiles;
			if (adiLinkProfile)
			{
				auto& linkProfiles = flags(df & DijkstraFlag::TimeDependentAlt) ? imp2Profiles : graph.profiles;
				linkProfiles.linkProfile  = linkProfileData.data();
				linkProfiles.slotFactor32 = slotFactor32Data.size() ? slotFactor32Data.begin() : nullptr;
				linkProfiles.slotFactor64 = slotFactor64Data.size() ? slotFactor64Data.begin() : nullptr;
				linkProfiles.nrSlots      = nrSlots;
				linkProfiles.slotDuration = slotDuration;
				linkProfiles.departureTime = departureTimeData.begin();
				linkProfiles.departureTimeHasVoidDomain = HasVoidDomainGuarantee(adiDepartureTime);
			}
			graph.node_link1_inv.template Init<NodeType>(linkF1Data.begin(), networkInfo.nrE, networkInfo.nrV);
			if (isBidirectional)
			{
				if (flags(df & DijkstraFlag::Bidirectional))
					graph.node_link2_inv.Init(linkF2Data.begin(), networkInfo.nrE, networkInfo.nrV);
				else
					graph.node_link2_inv.Init(linkF2Data.begin(), networkInfo.nrE, networkInfo.nrV, begin_ptr(linkBidirFlagData));
			}
			Inverted_rel<ZoneType> node_endPoint_inv;
			if (argEndPointNode)
				node_endPoint_inv.Init(endPoint_Node_rel_Data.begin(), networkInfo.nrY, networkInfo.nrV);

			// The od rows (#1327). impedance_matrix makes them over a domain of its own. Their number is known
			// beforehand for a dense result (nrOrgZones x nrDstZones) and with precalculated_NrDstZones: then that
			// domain gets its count now and the rows go straight into the od attributes. For any other sparse
			// result the number is known only at the end: the rows go into a chain of tiles per attribute, and the
			// domain gets its count after the run. Either way each search runs once; until #1327 a sparse result
			// without precalculated_NrDstZones first ran every search in a counting pass. impedance_table writes its
			// row per destination zone straight into an attribute of the destination zones.
			bool isOdData = mutableResultUnit && flags(df & DijkstraFlag::OD_Data);
			bool isCountKnownAtEnd = isOdData && flags(df & DijkstraFlag::SparseResult) && !flags(df & DijkstraFlag::PrecalculatedNrDstZones);
			OwningPtrSizedArray<ZoneType> precalculatedNrDstZones;
			if (isOdData && !isCountKnownAtEnd)
			{
				SizeT nrRes;
				if (flags(df & DijkstraFlag::SparseResult))
				{
					MG_CHECK(argPrecalculatedNrDstZones);
					auto precalculatedNrDstZoneData = argPrecalculatedNrDstZones->GetLockedDataRead();
					auto firstNull = std::find_if(precalculatedNrDstZoneData.begin(), precalculatedNrDstZoneData.end(), [](ZoneType c) { return !IsDefined(c); });
					if (firstNull != precalculatedNrDstZoneData.end())
						throwErrorF("dijkstra", "precalculated_NrDstZones has a null count for origin zone {}", firstNull - precalculatedNrDstZoneData.begin());
					precalculatedNrDstZones = OwningPtrSizedArray<ZoneType>(networkInfo.nrOrgZones, dont_initialize MG_DEBUG_ALLOCATOR_SRC("dijkstra: precalculatedNrDstZones"));
					std::copy(precalculatedNrDstZoneData.begin(), precalculatedNrDstZoneData.end(), precalculatedNrDstZones.begin());
					nrRes = std::accumulate(precalculatedNrDstZoneData.begin(), precalculatedNrDstZoneData.end(), SizeT(0));
				}
				else
				{
					nrRes =  networkInfo.nrOrgZones;
					nrRes *= networkInfo.nrDstZones;
				}
				mutableResultUnit->SetCount(nrRes);
			}

			// Output data locking. An od attribute is locked once its domain has its count: here, or after the run.
			DataWriteLock resDistLock, resSrcZoneLock, resDstZoneLock, resStartPointLock, resEndPointLock, resLinkSetLock, resALWLock, resLinkAttrLock;
			auto lockOdAttributes = [&]()
				{
					resDistLock       = DataWriteLock(resDist);
					resSrcZoneLock    = DataWriteLock(resSrcZone);
					resDstZoneLock    = DataWriteLock(resDstZone);
					resStartPointLock = DataWriteLock(resStartPoint);
					resEndPointLock   = DataWriteLock(resEndPoint);
					resLinkSetLock    = DataWriteLock(resLS, dms_rw_mode::write_only_mustzero);
					resALWLock        = DataWriteLock(resAltLinkImp);
					resLinkAttrLock   = DataWriteLock(resLinkAttr);
				};
			DataWriteLock resTraceBackLock(resTB);
			DataWriteLock resOrgNrDstZonesLock(resOrgNrDstZones);
			// The five org-zone aggregates below are ACCUMULATED into (sums, and a max), and their
			// GetDataWrite() calls request write_only_mustzero -- so the zero must be arranged HERE.
			// For an untiled org-zone domain the result is a HeapSingleArray, which allocates in its
			// ctor and therefore takes the mode from this lock; the mode passed to GetDataWrite()
			// cannot zero anything. Defaulting to write_only_all left them uninitialised, the same
			// defect as perimeter (issue #1169). Their dstZone_/LinkFlow siblings already do this.
			DataWriteLock resOrgSumImpLock(resOrgSumImp, dms_rw_mode::write_only_mustzero);
			DataWriteLock resOrgSumLinkAttrLock(resOrgSumLinkAttr, dms_rw_mode::write_only_mustzero);
			DataWriteLock resOrgFactorLock(resOrgFactor, dms_rw_mode::write_only_mustzero);
			DataWriteLock resODLock(resOrgDemand, dms_rw_mode::write_only_mustzero);
			DataWriteLock resOMILock(resOrgMaxImp, dms_rw_mode::write_only_mustzero);
			DataWriteLock resDFLock(resDstFactor,      dms_rw_mode::write_only_mustzero);
			DataWriteLock resDSLock(resDstSupply,      dms_rw_mode::write_only_mustzero);
			DataWriteLock resLinkFlowLock(resLinkFlow, dms_rw_mode::write_only_mustzero);

			// The od rows go through the sink, in the order of the origin zones: into a chain of tiles per attribute,
			// or straight into the attributes when their domain has its count (OdRowSink).
			std::unique_ptr<OdRowSink<ZoneType, ImpType, LinkType>> sink;
			if (resDist || resAltLinkImp || resLinkAttr || resSrcZone || resDstZone || resStartPoint || resEndPoint || resLS)
			{
				sink = std::make_unique<OdRowSink<ZoneType, ImpType, LinkType>>(networkInfo.nrOrgZones);
				if (isCountKnownAtEnd)
				{
					SizeT maxNrRes = flags(df & DijkstraFlag::UInt64_Od) ? SizeT(MAX_VALUE(UInt64)) : SizeT(MAX_VALUE(UInt32));
					if (resDist      ) sink->imp       .InitChain(maxNrRes);
					if (resAltLinkImp) sink->altImp    .InitChain(maxNrRes);
					if (resLinkAttr  ) sink->linkAttr  .InitChain(maxNrRes);
					if (resSrcZone   ) sink->srcZone   .InitChain(maxNrRes);
					if (resDstZone   ) sink->dstZone   .InitChain(maxNrRes);
					if (resStartPoint) sink->startPoint.InitChain(maxNrRes);
					if (resEndPoint  ) sink->endPoint  .InitChain(maxNrRes);
					if (resLS        ) sink->linkSet   .InitChain(maxNrRes);
				}
				else
				{
					lockOdAttributes();
					if (resDist      ) sink->imp       .InitDirect(mutable_array_cast<ImpType >(resDistLock      ));
					if (resAltLinkImp) sink->altImp    .InitDirect(mutable_array_cast<ImpType >(resALWLock       ));
					if (resLinkAttr  ) sink->linkAttr  .InitDirect(mutable_array_cast<ImpType >(resLinkAttrLock  ));
					if (resSrcZone   ) sink->srcZone   .InitDirect(mutable_array_cast<ZoneType>(resSrcZoneLock   ));
					if (resDstZone   ) sink->dstZone   .InitDirect(mutable_array_cast<ZoneType>(resDstZoneLock   ));
					if (resStartPoint) sink->startPoint.InitDirect(mutable_array_cast<ZoneType>(resStartPointLock));
					if (resEndPoint  ) sink->endPoint  .InitDirect(mutable_array_cast<ZoneType>(resEndPointLock  ));
					if (resLS        ) sink->linkSet   .InitDirect(mutable_array_cast<EdgeSeq >(resLinkSetLock   ));
				}
			}
			auto sinkPtr = sink.get();

			// The engines receive BORROWED raw pointers to the buffers of the other results: ResultInfo
			// only communicates them to the worker threads; ownership stays with the
			// DataWriteLocks in THIS scope (never copy those into a worker lambda -- that
			// would turn mutable ownership into something shared). The write views that
			// own or shadow the buffers are materialized as TEMPORARIES IN THE ARGUMENT
			// LIST of the runEngine call below: C++ keeps argument temporaries alive
			// until the call returns, i.e. for the whole engine run, and destroys them
			// right after -- before the Commits, so a tiled domain's MutableShadowTile
			// (what GetDataWrite(no_tile, ...) hands out over a multi-tile domain, see
			// CastedUnaryAttrOper.h) copies its data back into the locked tiles first.
			// Do NOT hoist the aggregate into a named variable: that shortens the views'
			// lifetime to the end of that one statement, every pointer into a tiled
			// domain dangles for the whole run, and the stray writes land in whatever the
			// allocator reuses the freed shadow buffers for (the 20.18.0 operator-test
			// heap corruption).
			auto runEngine = [&](ResultInfo<ZoneType, ImpType, MassType>&& res) -> SizeT
			{
				if (flags(df & DijkstraFlag::BiCriteria))
				{
					// od:LinkSet takes the driver that pools the accepted labels (#1325); without it the
					// heap element and the search stay as they were
					auto runBi = [&](auto traceLabels) -> SizeT
					{
						return ProcessBiDijkstra<NodeType, LinkType, ZoneType, ImpType, MassType, decltype(traceLabels)::value>(resultHolder, networkInfo
						,	orgMaxImpedances.begin(), HasVoidDomainGuarantee(adiOrgMaxImp)
						,	orgMaxImp2Data.begin(), HasVoidDomainGuarantee(adiOrgMaxImp2)
						,	imp2EpsilonData.empty() ? nullptr : imp2EpsilonData.data(), HasVoidDomainGuarantee(adiImp2Epsilon)
						,	euclidicSqrDist
						,	graph
						,	altWeight.begin(), HasVoidDomainGuarantee(adiLinkAltImp)
						,	imp2Profiles
						,	node_endPoint_inv
						,	df
						,	sinkPtr
						,	std::move(res)
						,	"Filling"
						);
					};
					return res.od_LinkSet ? runBi(std::true_type()) : runBi(std::false_type());
				}
				return ProcessDijkstra<NodeType, LinkType, ZoneType, ImpType, MassType, ParamType>(resultHolder, networkInfo
				,	orgMaxImpedances.begin(), HasVoidDomainGuarantee(adiOrgMaxImp)
				,	orgMassLimit.begin(), HasVoidDomainGuarantee(adiOrgMassLimit)
				,	dstMassLimit.begin(), HasVoidDomainGuarantee(adiDstMassLimit)
				,	euclidicSqrDist
				,	graph, node_endPoint_inv
				,	df
				,	altWeight.begin(), HasVoidDomainGuarantee(adiLinkAltImp)
				,	linkAttr.begin(), HasVoidDomainGuarantee(adiLinkAttr)
				,	orgMinImpData.begin(), HasVoidDomainGuarantee(adiOrgMinImp)
				,	dstMinImpData.begin(), HasVoidDomainGuarantee(adiDstMinImp)
				,	tgOrgMass.begin(), HasVoidDomainGuarantee(adiOrgMass)
				,	tgDstMass.begin(), HasVoidDomainGuarantee(adiDstMass)
				,	argDistDecayBetaParam ? tgDistDecayBetaParam[0] : ParamType()
				,	argDistLogitAlphaParam? tgDistLogitA[0] : ParamType()
				,	argDistLogitBetaParam? tgDistLogitB[0] : ParamType()
				,	argDistLogitGammaParam? tgDistLogitC[0] : ParamType()
				,	tgOrgAlpha.begin(), HasVoidDomainGuarantee(adiOrgAlpha)
				,	precalculatedNrDstZones.begin()
				,	sinkPtr
				,	std::move(res)
				,	"Filling"
				);
			};

			SizeT nrRes2 = runEngine(ResultInfo<ZoneType, ImpType, MassType>{
				  .od_LinkSet          = (resLS != nullptr)
				, .node_TB             = resTB            ? mutable_array_cast<LinkType>(resTraceBackLock     )->GetDataWrite(no_tile, dms_rw_mode::write_only_all).begin() : nullptr
				, .orgZone_NrDstZones  = resOrgNrDstZones ? mutable_array_cast<ZoneType>(resOrgNrDstZonesLock )->GetDataWrite(no_tile, dms_rw_mode::write_only_all).begin() : nullptr
				, .orgZone_Factor      = resOrgFactor     ? mutable_array_cast<MassType>(resOrgFactorLock     )->GetDataWrite(no_tile, dms_rw_mode::write_only_mustzero).begin() : nullptr
				, .orgZone_Demand      = resOrgDemand     ? mutable_array_cast<MassType>(resODLock            )->GetDataWrite(no_tile, dms_rw_mode::write_only_mustzero).begin() : nullptr
				, .orgZone_SumImp      = resOrgSumImp     ? mutable_array_cast<MassType>(resOrgSumImpLock     )->GetDataWrite(no_tile, dms_rw_mode::write_only_mustzero).begin() : nullptr
				, .orgZone_SumLinkAttr = resOrgSumLinkAttr? mutable_array_cast<MassType>(resOrgSumLinkAttrLock)->GetDataWrite(no_tile, dms_rw_mode::write_only_mustzero).begin() : nullptr
				, .orgZone_MaxImp      = resOrgMaxImp     ? mutable_array_cast<ImpType >(resOMILock           )->GetDataWrite(no_tile, dms_rw_mode::write_only_mustzero).begin() : nullptr
				, .dstZone_Factor      = resDstFactor     ? mutable_array_cast<MassType>(resDFLock            )->GetDataWrite(no_tile, dms_rw_mode::write_only_mustzero).begin() : nullptr
				, .dstZone_Supply      = resDstSupply     ? mutable_array_cast<MassType>(resDSLock            )->GetDataWrite(no_tile, dms_rw_mode::write_only_mustzero).begin() : nullptr
				, .LinkFlow            = resLinkFlow      ? mutable_array_cast<MassType>(resLinkFlowLock      )->GetDataWrite(no_tile, dms_rw_mode::write_only_mustzero).begin() : nullptr
				});

			if (!IsDefined(nrRes2))
				return false;

			if (sink)
			{
				if (isCountKnownAtEnd)
				{
					SizeT nrRes = sink->FinishChains();
					MG_CHECK(nrRes == nrRes2);
					mutableResultUnit->SetCount(nrRes);
					lockOdAttributes();
					if (resDist      ) sink->imp       .AdoptInto(mutable_array_cast<ImpType >(resDistLock      ));
					if (resAltLinkImp) sink->altImp    .AdoptInto(mutable_array_cast<ImpType >(resALWLock       ));
					if (resLinkAttr  ) sink->linkAttr  .AdoptInto(mutable_array_cast<ImpType >(resLinkAttrLock  ));
					if (resSrcZone   ) sink->srcZone   .AdoptInto(mutable_array_cast<ZoneType>(resSrcZoneLock   ));
					if (resDstZone   ) sink->dstZone   .AdoptInto(mutable_array_cast<ZoneType>(resDstZoneLock   ));
					if (resStartPoint) sink->startPoint.AdoptInto(mutable_array_cast<ZoneType>(resStartPointLock));
					if (resEndPoint  ) sink->endPoint  .AdoptInto(mutable_array_cast<ZoneType>(resEndPointLock  ));
					if (resLS        ) sink->linkSet   .AdoptInto(mutable_array_cast<EdgeSeq >(resLinkSetLock   ));
				}
				else
					sink->CloseDirect();
			}
			if (mutableResultUnit && !flags(df & DijkstraFlag::OD_Data))
				mutableResultUnit->SetCount(nrRes2);

			if (resDist) resDistLock.Commit();
			if (resSrcZone) resSrcZoneLock.Commit();
			if (resDstZone) resDstZoneLock.Commit();
			if (resStartPoint) resStartPointLock.Commit();
			if (resEndPoint) resEndPointLock.Commit();
			if (resTB) resTraceBackLock.Commit();
			if (resLS) resLinkSetLock.Commit();
			if (resAltLinkImp) resALWLock.Commit();
			if (resLinkAttr) resLinkAttrLock.Commit();
			if (resOrgNrDstZones) resOrgNrDstZonesLock.Commit();
			if (resOrgFactor) resOrgFactorLock.Commit();
			if (resOrgDemand) resODLock.Commit();
			if (resOrgSumImp) resOrgSumImpLock.Commit();
			if (resOrgSumLinkAttr) resOrgSumLinkAttrLock.Commit();
			if (resOrgMaxImp) resOMILock.Commit();
			if (resDstFactor) resDFLock.Commit();
			if (resDstSupply) resDSLock.Commit();
			if (resLinkFlow) resLinkFlowLock.Commit();
		}
		return true;
	}

private:
	DijkstraFlag m_OperFlags;
};

// *****************************************************************************
// Instantiation & Registration
// *****************************************************************************

#include "RtcTypeLists.h"
#include "utl/TypeListOper.h"
#include "RtcInterface.h"
#include "RtcVersionNumbers.h" // DMS_VERSION_MAJOR, for the v21 removal tripwire on the obsolete dijkstra_* stubs

namespace
{
	// The obsolete dijkstra_s / dijkstra_m / dijkstra_m64 stubs below are still registered and
	// MUST BE REMOVED IN v21 (issue
	// #1177). The static_assert is the primary guarantee: it fails the BUILD when the major
	// version is bumped, whereas the throw below runs from a STATIC INITIALIZER and would
	// only surface as an opaque STATUS_DLL_INIT_FAILED (0xC0000142) with no message.
	static_assert(DMS_VERSION_MAJOR <= 20,
		"v21: REMOVE the obsolete dijkstra_s/dijkstra_m/dijkstra_m64 operator stubs below "
		"(GeoDMS issue #1177) rather than bumping the major version with them still registered.");

	oper_policy OldDijstraOperatorFlags()
	{
		// Dijkstra operator is renamed to impedance_table/matrix, but we want to keep the old name working for a while with a warning,
		// so we mark it as deprecated in v19, obsolete in v20 and this code should be removed in v21.
		if (DMS_GetMajorVersionNumber() < 20)
			return oper_policy::deprecated;
		if (DMS_GetMajorVersionNumber() == 20)
			return oper_policy::obsolete;

		throwDmsErrD("This code should be removed in v21");
	}

	using DistTypeList = tl::type_list<Float64, Float32, UInt32, UInt64>;
	using DijkstraOperListType = tl_oper::inst_tuple_templ< DistTypeList, DijkstraMatrOperator>;

	Obsolete < CommonOperGroup> dsGroup("use impedance_table", "dijkstra_s", oper_policy::allow_extra_args | oper_policy::better_not_in_meta_scripting| OldDijstraOperatorFlags());
	Obsolete < CommonOperGroup> dm32Group("use impedance_matrix", "dijkstra_m", oper_policy::allow_extra_args | oper_policy::better_not_in_meta_scripting| OldDijstraOperatorFlags());
	Obsolete < CommonOperGroup> dm64Group("use impedance_matrix_od64", "dijkstra_m64", oper_policy::allow_extra_args | oper_policy::better_not_in_meta_scripting | OldDijstraOperatorFlags());

	CommonOperGroup itGroup("impedance_table", oper_policy::allow_extra_args | oper_policy::better_not_in_meta_scripting);
	CommonOperGroup im32Group("impedance_matrix", oper_policy::allow_extra_args | oper_policy::better_not_in_meta_scripting);
	CommonOperGroup im64Group("impedance_matrix_od64", oper_policy::allow_extra_args | oper_policy::better_not_in_meta_scripting);

	DijkstraOperListType dsOpers  (&dsGroup  , DijkstraFlag());
	DijkstraOperListType dm32Opers(&dm32Group, DijkstraFlag(DijkstraFlag::OD));
	DijkstraOperListType dm64Opers(&dm64Group, DijkstraFlag(DijkstraFlag::OD | DijkstraFlag::UInt64_Od));

	DijkstraOperListType itOpers(&itGroup, DijkstraFlag());
	DijkstraOperListType im32Opers(&im32Group, DijkstraFlag(DijkstraFlag::OD));
	DijkstraOperListType im64Opers(&im64Group, DijkstraFlag(DijkstraFlag::OD | DijkstraFlag::UInt64_Od));
}
