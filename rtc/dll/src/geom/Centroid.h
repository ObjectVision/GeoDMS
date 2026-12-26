// Copyright (C) 1998-2026 Object Vision B.V.
// License: GNU GPL 3
/////////////////////////////////////////////

#if defined(_MSC_VER)
#pragma once
#endif

/*
 *  Area-weighted polygon centroid and centroid-or-mid helpers over point
 *  iterators.
 */

#if !defined(__GEOM_CENTROID_H)
#define __GEOM_CENTROID_H

#include <cmath>
#include "geom/Area.h"
//#include "vt/GeoSequence.h"

//----------------------------------------------------------------------
// Section      : Distance Measures
//----------------------------------------------------------------------

template <typename CalcType, typename PointType, typename ConstPointIter>
PointType Centroid(ConstPointIter polyBegin, ConstPointIter polyEnd)
{
	if (std::distance(polyBegin, polyEnd) <= 2)
		return UNDEFINED_VALUE(PointType);

	using CoordType = scalar_of_t<PointType>;
	using DiffPoint = Point<diff_scalar_t<CoordType>>;

	CalcType        cumulDoubleArea = 0;
	Point<CalcType> result(0, 0);
	
	// edges (s-2,s-1) and (s-1,0) include zero based s-1 and can be skipped
	--polyEnd;

	DiffPoint polyBase  = DiffPointOf(*polyEnd);              // use this base for numerical stability
	DiffPoint prevPoint = DiffPointOf(*polyBegin) - polyBase; // usally zero

	while (++polyBegin != polyEnd)
	{
		DiffPoint thisPoint = DiffPointOf(*polyBegin) - polyBase;
		CalcType  a         = OutProduct<CalcType>(thisPoint, prevPoint);

		result          += Convert<Point<CalcType> >(prevPoint+thisPoint) * a;
		cumulDoubleArea += a;

		if (++polyBegin == polyEnd) break;
		prevPoint        = DiffPointOf(*polyBegin) - polyBase;
		a                = OutProduct<CalcType>(prevPoint, thisPoint);

		result          += Convert<Point<CalcType> >(prevPoint+thisPoint) * a;
		cumulDoubleArea += a;
	}
	if (cumulDoubleArea != 0)
	{
		result /= (3 * cumulDoubleArea);
		if constexpr (std::is_integral_v<CoordType>)
			// The offset from the base may not fit in the type of the coordinates, so it is cut off to whole units here and
			// converted after the base is added.
			return Convert<PointType>(Point<CalcType>(std::trunc(result.first), std::trunc(result.second)) + Convert<Point<CalcType>>(polyBase));
		else
			return Convert<PointType>(result) + polyBase;
	}

	return UNDEFINED_VALUE(PointType);
}


template <typename CalcType, typename PointType>
inline PointType Centroid(SA_ConstReference<PointType> poly)
{
	return Centroid<CalcType, PointType>( begin_ptr(poly), end_ptr(poly) );
}



#endif // __GEOM_CENTROID_H


