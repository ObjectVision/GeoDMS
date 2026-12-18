// Copyright (C) 1998-2026 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#if defined(_MSC_VER)
#pragma once
#endif

//----------------------------------------------------------------------
// ObserverPtr: non-owning pointer without a liveness check
//----------------------------------------------------------------------

#ifndef __RTC_PTR_OBSERVERPTR_H
#define __RTC_PTR_OBSERVERPTR_H

#include "dbg/Diagnostics.h"
#include "ptr/PtrBase.h"
#include <utility>

/*
 *	ObserverPtr: a non-owning pointer, named after std::experimental::observer_ptr.
 *	Null by default; -> and * throw on null (MG_CHECK, also in Release).
 *	It does not check that the object is still alive: a holder that keeps one beyond a call must
 *	say why the object outlives it (doc/development/ownership.md, section 5).
 */

template <class T>
struct DMS_TYPE_VISIBLE ObserverPtr : ptr_base<T, copyable>
{
	using base_type = ptr_base<T, copyable>;
	using typename base_type::pointer;

	constexpr ObserverPtr(pointer ptr = nullptr) noexcept
		: base_type(ptr) 
	{}
	ObserverPtr(const ObserverPtr& oth) : base_type(oth.m_Ptr) {}


	void reset(pointer ptr = nullptr) { this->m_Ptr = ptr; }
	void operator =(pointer ptr) { reset(ptr); }
	void operator =(const ObserverPtr& rhs) { reset(rhs.m_Ptr); }

	void swap(ObserverPtr& oth) { std::swap(this->m_Ptr, oth.m_Ptr); }

	operator bool() const noexcept { return this->m_Ptr != nullptr; }
};

#endif // __RTC_PTR_OBSERVERPTR_H
