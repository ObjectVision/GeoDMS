// Copyright (C) 1998-2025 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#if defined(_MSC_VER)
#pragma once
#endif


#if !defined(__TIC_USINGCACHE_H)
#define __TIC_USINGCACHE_H 1

#include "ptr/ObserverPtr.h"
#include "TreeItemSet.h"

struct UsingCache
{
	using usings_iterator = TreeItemCPtrArray::iterator;
	using const_usings_iterator = TreeItemCPtrArray::const_iterator;

	using item_array_iterator = TreeItemCPtrArray::iterator;
	using const_item_array_iterator = TreeItemCPtrArray::const_iterator;

	UsingCache(const TreeItem* context);
	UsingCache(const TreeItem* context, bool includeImplicitParent, const TreeItem* definitionNamespace);
	~UsingCache();

	void AddUsingUrl (TokenID url);
	void AddUsingUrls(CharPtr urlBegin, CharPtr urlEnd);

	void AddUsing (const TreeItem* ns);
	void AddUsings(const TreeItem** firstNameSpace, const TreeItem** lastNameSpace);

	void ClearUsings(bool keepFixedUsings);

	// Re-seat the fixed namespace base (implicit parent and/or lexical definition namespace)
	// of an EXISTING cache. Never replace the cache object to achieve this: ~UsingCache
	// detaches m_Context from every incoming cache, which for a context item that stays alive
	// silently strips the parent namespace from its sub-items forever.
	void ResetFixedUsings(bool includeImplicitParent, const TreeItem* definitionNamespace);

	UInt32 GetNrUsings() const;
	const TreeItem* GetUsing(UInt32 i) const;
	// #1268: the raw view, for the configuration dump: the namespaces resolved so far, and beside them
	// UsingUrls(), the urls not resolved yet. GetNrUsings/GetUsing resolve first (UpdateUsings, a path
	// walk with UpdateMetaInfo on the way), which a raw property read may not do.
	UInt32 GetNrCurrUsings() const { return m_Usings.size(); }
	const TreeItem* GetCurrUsing(UInt32 i) const;
	// #1377: how a dump writes resolved using i of item: as the url that resolved to it, spelled as
	// configured, or by its script name when no url produced it (the implicit parent, the definition
	// namespace of an instance). Empty for an expired entry and for a namespace that contains item,
	// which the dump leaves out. Reads members only, as GetCurrUsing does.
	SharedStr GetCurrUsingDumpName(UInt32 i, const TreeItem* item) const;

	auto FindItem(TokenID itemID) const -> SharedTreeItem;

	void OnItemAdded  (const TreeItem* child);
	void OnItemRemoved(const TreeItem* child) { SetDirty(); }

	const std::vector<TokenID>& UsingUrls() const { return m_UsingUrls; }

private:
	enum class CacheStateType {
		DIRTY,
		READY,
		BUSY,
		UNDEFINED
	};

	void SetDirty();

	bool AddUsingUrls(CharPtr urlsBegin, CharPtr urlsEnd, SizeT nrSkippedFromEnd);

	void CheckSearchSpace(const TreeItem* nameSpace) const;
	void UpdateUsings() const;
	void UpdateCache()  const;

	void AddIncoming(UsingCache* incoming) const;
	void DelIncoming(UsingCache* incoming) const;
	void AddParent();

	SharedTreeItem FindNamespace(TokenID url, bool allowAbsolutePath) const;
	bool AddUsingInternal(const TreeItem* ns, TokenID spelling = TokenID()) const;
	bool IsDirty() const { return m_CacheState == CacheStateType::DIRTY; }
	bool IsReady() const { return m_CacheState == CacheStateType::READY; }
	static void Update(const TreeItem* item);

	mutable CacheStateType               m_CacheState = CacheStateType::DIRTY;
	SizeT                                m_NrFixedUsings = 0; // implicit parent and/or lexical definition namespace

#if defined(MG_DEBUG_DATA)
	mutable CacheStateType               md_PrevState = CacheStateType::UNDEFINED;
#endif

	ObserverPtr<const TreeItem>          m_Context; // the item that owns this cache (TreeItem::m_UsingCache); ~TreeItem destroys the cache before anything else, so the cache never outlives it. A std::weak_ptr would already have expired in ~UsingCache, which still needs m_Context, and would cost a lock() per lookup.

	mutable std::vector<TokenID>         m_UsingUrls;
	mutable TreeItemCPtrArray            m_Usings; // non-owning: the tree owns these namespaces (parent-owns-child). An owning ref here forms a retain cycle up to the config root (teardown leak). The m_Incoming back-link keeps it consistent: a namespace detaches itself from its incomings on destruction.
	mutable std::vector<TokenID>         m_UsingSpellings; // #1377: parallel to m_Usings, the url that resolved to each entry, or an empty TokenID for an entry that no url produced
	mutable TreeItemCPtrArray            m_SortedItemCache;
	mutable std::vector<UsingCache*>     m_Incoming; // non-owning back-links: the caches that have m_Context in their m_Usings. AddIncoming, DelIncoming and ~UsingCache keep both sides symmetric, and since ~TreeItem destroys its cache first, no dead cache stays listed here.

#if defined(MG_DEBUG_DATA)
	SizeT md_SeqNr;
#endif

	friend void MergeCacheIntoArray(const UsingCache* uc, TreeItemCPtrArray& tmp1);
};


#endif //__TIC_USINGCACHE_H
