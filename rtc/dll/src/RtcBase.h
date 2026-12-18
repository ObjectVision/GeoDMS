// Copyright (C) 1998-2025 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

// include file for standard system include files,
//  or project specific include files that are used frequently, but
//      are changed infrequently
//

#if defined(_MSC_VER)
#pragma once
#endif

#if !defined(__RTC_BASE_H)
#define __RTC_BASE_H

//----------------------------------------------------------------------
// Trigger MG_DEBUG mode
//----------------------------------------------------------------------

#if defined( _DEBUG )
#	define MG_DEBUG
// // NOW ALSO DEBUG RELEASE
// #else
// #	define MG_DEBUG 
#endif


//----------------------------------------------------------------------
// Used modules
//----------------------------------------------------------------------

#include "cpc/CompChar.h"
#include "cpc/Types.h"


#if defined(WIN32)

// avoid horrible Windows min & max definitions
#define NOMINMAX

// build for Windows 10
#define WINVER 0x0A00
#define _WIN32_WINNT 0x0A00

#endif

using dms_thread_id = UInt32;

//----------------------------------------------------------------------
// Lock-level callee annotations (#1227)
//----------------------------------------------------------------------
// Declares the OUTERMOST lock level an opaque callee may enter: a virtual on its BASE
// declaration (the contract every override must stay within), a function-pointer or
// std::function on its PARAMETER, or a plain function whose body a caller cannot see.
// DMS_CALLEE_ENTERS_NOTHING says the callee takes no leveled lock at all.
//
// Both expand to NOTHING and their arguments are never evaluated, so a leaf header can
// annotate without including LockLevels.h. They exist for the reader, and for the checker
// that validates a caller's DMS_ENTERS ceiling (see LockLevels.h) against what the callee
// actually enters at runtime: the annotation is where that contract is WRITTEN; the
// caller's ceiling is where it is ENFORCED.
#define DMS_CALLEE_ENTERS(...)
#define DMS_CALLEE_ENTERS_NOTHING

#include <memory>
#include <vector>

//----------------------------------------------------------------------
// BitValue support
//----------------------------------------------------------------------

using bit_size_t = int;
using bit_block_t = UInt32 ;

template <bit_size_t N> struct bit_value;
template <bit_size_t N, typename Block> struct bit_reference;

using Bool = bit_value<1>; // the packed element type of boolean attributes: converts to and from bool, but is not bool; never a return or predicate type
using UInt2 = bit_value<2>;
using UInt4 = bit_value<4>;

template <bit_size_t N, typename Block = bit_block_t>
struct BitVector;

template <bit_size_t N, typename Block = bit_block_t>
struct bit_iterator;

template <bit_size_t N, typename Block = bit_block_t>
struct bit_info;

template <bit_size_t N, typename Block = bit_block_t>
struct bit_sequence;

//----------------------------------------------------------------------
// C style Interface DLL export support 
//----------------------------------------------------------------------

#if defined(_MSC_VER)
#	define DMS_CONV __cdecl
#else
#	define DMS_CONV
#endif

// Each engine library has an export macro: RTC_CALL, SYM_CALL and TIC_CALL in DmRtc, SYNTAX_CALL,
// STGDLL_CALL, CLC_CALL, GEO_CALL and SHV_CALL. A function, member or variable that another library
// or program uses carries the macro of the library that defines it. With MSVC the macro is
// dllexport in that library and dllimport in the others. With gcc the engine is compiled with
// -fvisibility=hidden and -fvisibility-inlines-hidden (top CMakeLists.txt), so that a Linux library,
// like a Windows DLL, exports only what carries such a macro; there every one of them is
// DMS_GCC_EXPORT, in the defining library and in the using ones alike (#1383). DMS_GCC_EXPORT
// and DMS_TYPE_VISIBLE are defined in cpc/CompChar.h, which cpc/Types.h includes before it uses them.
#if !defined(_MSC_VER)
#	define RTC_CALL DMS_GCC_EXPORT
#elif defined(DMRTC_EXPORTS)
#	define RTC_CALL __declspec(dllexport)
#elif defined(DMRTC_STATIC)
#	define RTC_CALL
#else
#	define RTC_CALL __declspec(dllimport)
#endif

//----------------------------------------------------------------------
// CONDITIONAL DEFINES FOR SPECIFIC DEBUGGING
//----------------------------------------------------------------------
// DEBUG

#if defined(MG_DEBUG)

// Defines for determining the debug level

#	if defined(_MSC_VER)
#		define MG_CRTLOG
#	else
#		undef MG_CRTLOG
#	endif

#	define MG_DEBUG_DATA
//#	define MG_DEBUG_UPDATESOURCE
#	define MG_DEBUG_ALLOCATOR
#	define MG_DEBUG_INTERESTSOURCE 
#	define MG_DEBUG_DATASTORELOCK


// Defines for keeping obsolete functions
//#   define MG_OBSOLETE

#else
//#	define MG_DEBUG_INTERESTSOURCE 
#	undef MG_DEBUG_DATA
//#	define MG_DEBUG_ALLOCATOR
#endif

#if defined(MG_DEBUG_INTERESTSOURCE) || defined(MG_DEBUG_ALLOCATOR)
#	define MG_DEBUGREPORTER
#	define MG_DEBUG_INTERESTSOURCE_LOGGING
#	define MG_DEBUG_DATA
#   define MG_UNIT_TESTING
#else
#	undef MG_DEBUG_INTERESTSOURCE_LOGGING
#endif

#if defined(MG_DEBUG)
#	define release_protected public
#	define release_private public
#endif

#if defined(MG_DEBUG_DATASTORELOCK)
#	define MG_DEBUG_SOURCE_INFO
#endif

#if defined(MG_DEBUG_SOURCE_INFO)
#	define MG_SOURCE_INFO_CODE(x) x,
#	define MG_SOURCE_INFO_DECL  CharPtr srcInfo, 
#	define MG_SOURCE_INFO_USE   srcInfo, 
#else
#	define MG_SOURCE_INFO_DECL
#	define MG_SOURCE_INFO_USE 
#	define MG_SOURCE_INFO_CODE(x)
#endif
//----------------------------------------------------------------------
// Forward references 
//----------------------------------------------------------------------
template <typename VBase> struct SharedObjWrap;

class  Object;
class  PersistentObject;
class  AbstrValue;
class  AbstrPropDef;
class  Class;
class  ValueClass;

struct Actor;

using SharedObj = SharedObjWrap<Object>;
using SharedActor = SharedObjWrap<Actor>;

struct IString;
struct Undefined;

enum class SeverityTypeID  : UInt8;
enum class ValueClassID    : UInt8;
enum class ValueComposition: UInt8;
enum class dms_rw_mode     : Int8; // can have negative values
enum class FormattingFlags : UInt32;
enum class OrientationType : UInt8;

//----------------------------------------------------------------------
// StreamBuff types
//----------------------------------------------------------------------

using streamsize_t = std::size_t;

struct BinaryInpStream;
struct BinaryOutStream;
struct FormattedInpStream;
struct FormattedOutStream;
struct OutStreamBase;

class OutStreamBuff;
	class FileOutStreamBuff;
	class MemoOutStreamBuff;
	class VectorOutStreamBuff;
	class CallbackOutStreamBuff;
		typedef void* ClientHandle;
		typedef void (DMS_CONV *CallbackStreamFuncType)(ClientHandle clientHandle, const Byte* data, streamsize_t size);

const int utf8CP = 65001;
using vos_buffer_type = std::vector<Byte>;

//----------------------------------------------------------------------
// Common typedefs
//----------------------------------------------------------------------

typedef const Class*   ClassCPtr;
typedef const IString* IStringHandle;
struct TokenID;
struct TokenStr;

template <class T> class ValueWrap;

//----------------------------------------------------------------------
// Callback function typedefs
//----------------------------------------------------------------------

typedef void (DMS_CONV *TCppExceptionTranslator)(CharPtr msg);

//----------------------------------------------------------------------
// C style enumeration types for PropDefs
//----------------------------------------------------------------------

enum class xml_mode;
enum class set_mode;
enum class cpy_mode;
enum class chg_mode;

//=======================================
// scattered traits
//=======================================

template<typename T> struct minmax_traits;
template<typename T> T MinValue();
template<typename T> T MaxValue();

//=======================================
// forward reference
//=======================================

template <typename T> struct Range;
template <typename T> struct Point;
template <typename T, typename U> struct Pair;
template <typename T> struct Couple;
template <typename T> struct IndexRange;

template <typename T> struct elem_traits;
template <typename T> struct sequence_traits;
template <typename T> struct sequence_obj;
template <typename T> struct locked_sequence;
template <typename T> struct my_vector;
template <typename T> struct sequence_array;
template <typename T> struct sequence_vector;
template <typename T> struct sequence_array_ref;
template <typename T> struct sequence_array_cref;
template <typename T> struct SA_ConstReference;
template <typename T> struct SA_Reference;
template <typename T> struct SA_ConstIterator;
template <typename T> struct SA_Iterator;
template <typename Iter> struct IterRange;
template <typename T> class abstr_sequence_provider;

//=======================================
// specific sequence_arrays
//=======================================

using StringArray = sequence_array <char>;
using StringVector = sequence_vector<char>;

typedef SA_ConstReference<char> StringCRef;
typedef SA_Reference     <char> StringRef;

#define SEQ_SUFFIX "seq.dmsdata" 

using tile_id = UInt32;
using tile_offset = UInt32;
using row_id = UInt64;
using datarow_id = UInt64;
using tile_loc = std::pair<tile_id, tile_offset>;

const tile_id no_tile   = -1;
const tile_id all_tiles = -2;

const UInt8 log2_default_tile_size = 8;
const UInt8 log2_default_segment_size = log2_default_tile_size * 2;

//=======================================
// RefCounted pointers to objects or arrays
//=======================================

template <typename T, typename CTorBase> struct ptr_base;
template <typename T, typename CTorBase> struct ref_base;

template <typename T> struct ObserverPtr;
template <typename T> struct SharedPtr;
template <typename T> struct SharedArray;
template <typename T> struct OwningPtr;
template <typename T> struct OwningPtrSizedArray;
template <typename P> struct InterestPtr;
typedef char                  CharType;
using SharedCharArray = SharedArray<CharType> ;
struct SharedStr;
struct WeakStr;
struct CharPtrRange;

//======================================= pointer destillation

using TileRef = std::shared_ptr<void>;
using TileCRef = std::shared_ptr<const void>;

//----------------------------------------------------------------------
// metafunc : pointer_traits
//----------------------------------------------------------------------

template <typename T> struct pointer_traits_helper 
{
	using value_type = T;
	using ptr_type = T*;
	using ref_type = T&;
	static T* get_ptr(T* ptr) { return ptr; }
};

template <typename P> struct pointer_traits;

template <typename T> struct pointer_traits<T*>             : pointer_traits_helper<T> {};
template <typename T> struct pointer_traits<SharedPtr<T>  > 
{
	using value_type = T;
	using ptr_type = T*;
	using ref_type = T&;
	static T* get_ptr(const SharedPtr<T>& ptr) { return ptr.get(); }
};

template <typename T> struct pointer_traits<OwningPtr<T>  > : pointer_traits_helper<T> 
{
	static T* get_ptr(const OwningPtr<T>& ptr) { return ptr.get(); }
};
template <typename T> struct pointer_traits<ObserverPtr  <T>  > : pointer_traits_helper<T> {};
template <typename P> struct pointer_traits<InterestPtr<P>> : pointer_traits<P> {};
template <typename T> struct pointer_traits<std::shared_ptr<T>  > : pointer_traits_helper<T> {
	static T* get_ptr(const std::shared_ptr<T>& ptr) { return ptr.get(); }
};
template <typename T> struct pointer_traits<std::weak_ptr<T>  > : pointer_traits_helper<T> {
	static T* get_ptr(const std::weak_ptr<T>& ptr) { return ptr.lock().get(); } // momentary lock; null if expired (enables InterestPtr<std::weak_ptr<T>>)
};

template <typename P> struct raw_ptr { using type = typename pointer_traits<P>::ptr_type; };

extern bool RTC_CALL g_IsTerminating;

// Throw the task cancellation object (task_canceled). Declared here (light) so lock_or_cancel in SharedTreePtr.h can
// throw it without pulling in the heavy parallel/ppl headers that define task_canceled; defined in portable_task_group.cpp.
[[noreturn]] RTC_CALL void throwTaskCanceled();


#endif // __RTC_BASE_H
