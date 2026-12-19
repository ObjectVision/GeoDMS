// Copyright (C) 1998-2023 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#include "StoragePCH.h"
#include "act/UpdateMark.h" // UpdateMarker

#if defined(CC_PRAGMAHDRSTOP)
#pragma hdrstop
#endif

// AbstrStreamManager: stream-based storage-manager base, see AbstrStreamManager.h.

#include "AbstrStreamManager.h"

#include "act/TriggerOperator.h"
#include "dbg/debug.h"
#include "ser/BinaryStream.h"
#include "utl/FixedBufferFormat.h"
#include "utl/StrFormat.h"

#include "AbstrDataItem.h"
#include "AbstrDataObject.h"
#include "DataLocks.h"
#include "AbstrUnit.h"
#include "ItemLocks.h"
#include "TiledRangeData.h"
#include "TileLock.h"
#include "TreeItem.h"
#include "TreeItemClass.h"
#include "TreeItemContextHandle.h"

// *****************************************************************************
// 
// AbstrStreamManager
//
// *****************************************************************************


AbstrStreamManager::AbstrStreamManager() // link VTBL in TIC dll
{}

std::unique_ptr<OutStreamBuff> AbstrStreamManager::OpenOutStream(const StorageMetaInfo& smi, CharPtr path, tile_id t)
{ 
	auto nameStr = GetNameStr();

	assert(IsOpenForWrite());
	return DoOpenOutStream(smi, path, t); 
}

std::unique_ptr<InpStreamBuff> AbstrStreamManager::OpenInpStream(const StorageMetaInfo& smi, CharPtr path) const
{ 
	auto nameStr = GetNameStr();

	assert(IsOpen());
	return DoOpenInpStream(smi, path);
}

SharedStr GetRelativeName(const StorageMetaInfo* smi)
{
	return smi->CurrRI()->GetRelativeName(smi->StorageHolder());
}

SharedStr GetRelativeName(const StorageMetaInfo* smi, tile_id t)
{
	SharedStr result = GetRelativeName(smi);
	if (t && t!=no_tile)
		result += myArrayPrintF<10>(".{}", t);
	return result;
}

FileResult AbstrStreamManager::ReadDataItem(StorageMetaInfoPtr smi, AbstrDataObject* borrowedReadResultHolder, tile_id t)
{
	TreeItemContextHandle och1(smi->CurrWD(), "DataItem");
	assert( DoesExist(smi->StorageHolder()) );
	auto f = OpenInpStream(*smi, ::GetRelativeName(smi.get(), t).c_str() );
	if (! f )
		return std::unexpected(mySSPrintF("Cannot open Input Stream for tile {} in {}", t, GetNameStr().c_str()));

	BinaryInpStream ar(f.get()); 
	borrowedReadResultHolder->DoReadData(ar, t);

	return {};
}

FileResult AbstrStreamManager::WriteDataItem(StorageMetaInfoPtr&& smi)
{
	auto sm = smi->StorageManager();
	StorageWriteHandle hnd(checked_cast<NonmappableStorageManager*>(sm), std::move(smi));

	std::shared_ptr<const AbstrDataItem> adi = hnd.MetaInfo()->CurrRD();
	MG_CHECK(adi);

	SharedPtr<const AbstrDataObject> ado = adi->GetRefObj();
	MG_CHECK(ado);

	for (tile_id t=0, tn = ado->GetTiledRangeData()->GetNrTiles(); t!=tn; ++t)
	{
		auto ft = ado->GetFutureAbstrTile(t); // hold on to resource to avoid calculating twice
		auto f( OpenOutStream(*hnd.MetaInfo(), ::GetRelativeName(hnd.MetaInfo().get(), t).c_str(), t) );
		if (!f)
			return std::unexpected(mySSPrintF("Cannot open Output Stream for tile {} in {}", t, GetNameStr().c_str()));
			
		BinaryOutStream ar( f.get() ); 
		ado->DoWriteData(ar, t);
	}

	return {};
}

bool AbstrStreamManager::ReadUnitRange(const StorageMetaInfo& smi) const
{
	const TreeItem* storageHolder = smi.StorageHolder();
	dms_assert(storageHolder);

	dms_assert(IsOpen());
	dms_assert(DoesExist(smi.StorageHolder()));

	auto f = OpenInpStream(smi, ::GetRelativeName(&smi).c_str() );
	if ( !f )
		return false;
	auto target = smi.CurrWI(); // #587: the cache root of a storage_read_table, else the described unit itself
	assert(target == target->GetCurrUltimateItem().get());
	target->LoadBlobStream( f.get() );
	return true;
}

bool AbstrStreamManager::WriteUnitRange(StorageMetaInfoPtr&& smi)
{
	StorageWriteHandle storageHandle(this, std::move(smi)); 
	if (!IsOpenForWrite())
		return false; // or throw since there seems to be a problem and not a suspension

	auto f = OpenOutStream(*storageHandle.MetaInfo(), ::GetRelativeName(storageHandle.MetaInfo().get()).c_str(), no_tile);

	if (!f)
		return false; // or throw since there seems to be a problem and not a suspension

	SharedTreeItem uti = storageHandle.MetaInfo()->CurrRI()->GetCurrRangeItem(); // owned for the uses below; GetCurrRangeItem() can return an empty pointer
	MG_CHECK(uti); // not a dms_assert: in Release that is an assumption, and an empty uti below would be undefined behaviour
	dms_assert(uti->GetInterestCount());
	dms_assert(IsCalculatingOrReady(uti.get()));
	ItemReadLock lock(uti.get()); // or return false when Wait is requested.
	uti->StoreBlobStream( f.get() );
	return true;
}

void AbstrStreamManager::DoUpdateTree (const TreeItem* storageHolder, TreeItem* curr, SyncMode sm) const 
{
	NonmappableStorageManager::DoUpdateTree(storageHolder, curr, sm);

	if (curr != storageHolder)
		return; // noop

	UpdateMarker::ChangeSourceLock changeStamp( storageHolder, "DoUpdateTree");
}
