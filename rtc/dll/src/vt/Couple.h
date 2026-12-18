// Copyright (C) 1998-2026 Object Vision B.V.
// License: GNU GPL 3
/////////////////////////////////////////////

#if defined(_MSC_VER)
#pragma once
#endif

/*
 *  Couple<T>: an ordered pair of two T's - the base of Point and IterRange,
 *  with comparison and streaming.
 */

#if !defined(__VT_COUPLE_H)
#define __VT_COUPLE_H

//----------------------------------------------------------------------
// used modules and forward class references
//----------------------------------------------------------------------

#include "dbg/Diagnostics.h"
#include "vt/ElemTraits.h"
#include "vt/Undefined.h"

#include <type_traits>
#include <utility>

//----------------------------------------------------------------------
// class  : Couple<T>
//----------------------------------------------------------------------

template <class T>
struct Couple
{
	typedef T value_type;
	typedef typename param_type<T>::type value_cref;

//	Constructors (specified)
	constexpr Couple() : first(), second() {} // value initialization
	constexpr Couple(value_cref a, value_cref b): first(a), second(b) {}
	constexpr Couple(Undefined): first(UNDEFINED_VALUE(T)), second(UNDEFINED_VALUE(T))  {}

//	Other Operations (specified)
	// Defaulted rather than written out, which made every Couple, Point, Range and IndexRange non-trivially copyable
	// and kept them from the memcpy, memmove and memset paths of rangefuncs.h and the standard library (RTC-A07).
	Couple& operator = (const Couple& rhs) = default;
	constexpr void swap(Couple& oth)
	{
		std::swap(first,  oth.first );
		std::swap(second, oth.second);
	}

	T first, second;
};

static_assert(std::is_trivially_copyable_v<Couple<double>>);

//----------------------------------------------------------------------
// Section      : Value identity
//----------------------------------------------------------------------

template <typename T>
constexpr bool operator == (const Couple<T>& lhs, const Couple<T>& rhs)
{
	return
		lhs.first  == rhs.first
	&&	lhs.second == rhs.second;
}

template <typename T>
constexpr bool operator != (const Couple<T>& lhs, const Couple<T>& rhs)
{
	return
		lhs.first  != rhs.first
	||	lhs.second != rhs.second;
}

//----------------------------------------------------------------------
// Section      : Undefined
//----------------------------------------------------------------------

template <class T>
inline void MakeUndefined(Couple<T>& v)
{
	MakeUndefined(v.first);
	MakeUndefined(v.second);
}

template <class T>
inline void MakeUndefinedOrZero(Couple<T>& v)
{
	MakeUndefinedOrZero(v.first);
	MakeUndefinedOrZero(v.second);
}

template <class T>
inline bool IsDefined(const Couple<T>& x)
{
	return IsDefined(x.first) || IsDefined(x.second);
}

//----------------------------------------------------------------------
// Section      : casting
//----------------------------------------------------------------------

template <class T>
inline Float64 AsFloat64(const Couple<T>& x )
{
	throwIllegalAbstract(MG_POS, "Point::AsFloat64");
}

#endif // __VT_COUPLE_H
