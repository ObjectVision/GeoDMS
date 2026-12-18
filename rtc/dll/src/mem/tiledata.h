// Copyright (C) 1998-2023 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#if defined(_MSC_VER)
#pragma once
#endif

#if !defined(__RTC_MEM_TILEDATA_H)
#define __RTC_MEM_TILEDATA_H

//----------------------------------------------------------------------
// used modules and forward class references
//----------------------------------------------------------------------

#include "mem/ManagedAllocData.h"
#include "mem/SequenceObj.h"
#include "ptr/OwningPtrSizedArray.h"
#include "ptr/SharedObj.h"
#include "set/BitVector.h"

//----------------------------------------------------------------------
// class  : tile
//----------------------------------------------------------------------

template <typename V>
struct DMS_TYPE_VISIBLE tile : sequence_traits<V>::tile_container_type // , TileBase // TODO G8: replace by OwningArrayPtr
{
//	using TileBase::TileBase;
};

template <typename V> struct mapped_file_tile;
template <typename V>
struct file_tile : sequence_traits<V>::polymorph_vec_t //, TileBase // TODO G8: replace by OwningArrayPtr
{
//	using TileBase::TileBase;

	~file_tile()
	{
		assert(m_NrMappedFileTiles == 0);
	}

	// The first handle maps the view in the mode it asks for, and every later handle shares that view, also
	// one that the entry m_OpenFile no longer finds because its last owner is between release and destructor.
	// A writer that met a view mapped for reading only would fault on its first write (RTC-A12), so it gets
	// an error instead: the view cannot be mapped again while a reader holds pointers into it.
	std::shared_ptr<mapped_file_tile<V>> get(const SharedObj* fileTileArray, dms_rw_mode rwMode) const
	{
		std::lock_guard guard(cs_file);
		if (rwMode != dms_rw_mode::read_only && m_NrMappedFileTiles && !m_MappedForWrite)
			throwErrorF("FileTileArray", "a tile of {} is asked for writing while it is mapped for reading only"
				, this->GetFileName().c_str());

		auto result = m_OpenFile.lock();
		if (!result)
		{
			result = std::make_shared<mapped_file_tile<V>>(fileTileArray, this, rwMode);
				m_OpenFile = result;
		}
		return result;
	}

	mutable std::mutex cs_file;
	mutable std::weak_ptr<mapped_file_tile<V>> m_OpenFile;
	mutable UInt32 m_NrMappedFileTiles = 0;
	mutable bool   m_MappedForWrite = false; // the mode of the view while m_NrMappedFileTiles > 0
};

template <typename V> struct mapped_file_tile
{ 
	SharedPtr<const SharedObj> m_FileTileArray;
	const file_tile<V>* m_Info;

	mapped_file_tile(const SharedObj* fileTileArray, const file_tile<V>* info, dms_rw_mode rwMode)
		: m_FileTileArray(fileTileArray)
		, m_Info(info)
	{
		assert(info);
		if (!info->m_NrMappedFileTiles)
		{
			info->Lock(rwMode); // counted only once it succeeded: a throw here leaves no count without a view
			info->m_MappedForWrite = (rwMode != dms_rw_mode::read_only);
		}
		++info->m_NrMappedFileTiles;
		dbg_assert(info->IsLocked());
	}

	~mapped_file_tile()
	{
		if (!m_Info)
			return;

		std::lock_guard guard(m_Info->cs_file);

		dbg_assert(m_Info->IsLocked());
		// Release the control block of the entry, which requires the guard. A newer handle may have taken the entry
		// while this one waited for the guard (RTC-A12), so it is reset only when it has expired; get makes no
		// handle while the guard is held.
		if (m_Info->m_OpenFile.expired())
			m_Info->m_OpenFile.reset();
		if (!--m_Info->m_NrMappedFileTiles)
		{
			m_Info->UnLock();
			m_Info->m_MappedForWrite = false;
			dbg_assert(!m_Info->IsLocked());
		}
		m_Info = nullptr;
	}
};


#endif // __RTC_MEM_TILEDATA_H
