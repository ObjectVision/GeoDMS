// Copyright (C) 1998-2023 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#pragma once

#if !defined(__RTC_THROWITEMERROR_H)
#define __RTC_THROWITEMERROR_H

#include "ptr/SharedStr.h"
#include "utl/StrFormat.h" // mgVFormat2string, SharedStr

class Object;

	//	====================== Why here, TODO G8 move to separate header
[[noreturn]] RTC_CALL void throwItemError(ErrMsgPtr msgPtr);

[[noreturn]] RTC_CALL void throwItemError(const Object* self, WeakStr msgStr);
[[noreturn]] RTC_CALL void throwItemError(const Object* self, CharPtr msg);

template<typename ...Args>
[[noreturn]] void throwItemErrorF(const Object* self, mg_format_string<Args...> msg, Args&&... args) {
	throwItemError(self, SharedStr(mgVFormat2string(msg.get(), std::forward<Args>(args)...)));
}


#endif // __RTC_THROWITEMERROR_H
