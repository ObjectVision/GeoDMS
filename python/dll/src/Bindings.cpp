// Copyright (C) 1998-2023 Object Vision b.v.
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////
#define PYBIND11_DETAILED_ERROR_MESSAGES
//#include "ShvDllInterface.h"
#include "TicInterface.h"
#include "ClcInterface.h"
#include "GeoInterface.h"
#include "StxInterface.h"
#include "RtcInterface.h"
#include "PropDefInterface.h"
#include "ShvUtils.h"

#include "dbg/debug.h"
#include "dbg/DebugLog.h"
#include "dbg/DmsCatch.h"
#include "mem/FixedAlloc.h" // ReleaseFreeStackMemory
#include "ptr/AutoDeletePtr.h"
#include "utl/Encodes.h"
#include "utl/Environment.h"
#include "utl/FileSystem.h"
#include "utl/scoped_exit.h"
#include "act/MainThread.h" // SetMainThreadID, ProcessMainThreadOpers
#include "act/TriggerOperator.h" // SuspendTrigger::Resume
#include "utl/splitPath.h"
#include "DataArray.h"

#if defined(_WIN32)
#include "libloaderapi.h"
#endif

#include "AbstrDataItem.h"
#include "AbstrDataObject.h"
#include "AbstrUnit.h"
#include "DataItemClass.h" // CreateDataItem
#include "DataLocks.h"
#include "DbgInterface.h"     // DMS_RegisterMsgCallback, MsgData
#include "Explain.h"          // the Value Info page
#include "ItemLocks.h"        // IsDataCurrReady: whether the result that a DataHandle holds is calculated
#include "OperationContext.h" // tg_maintainer: manages the global operation-context task group
#include "SessionData.h"      // SessionData: per-configuration session context
#include "TreeItemFlags.h"    // TSF_HasConfigData
#include "TreeItemProps.h"    // TreeItem_GetSourceDescr
#include "UnitClass.h"
#include "dbg/SeverityType.h" // SeverityAsChar
#include "mci/PropDef.h"
#include "mci/ValueClass.h"
#include "mci/ValueClassID.h"
#include "mci/ValueComposition.h"
#include "ser/MoreStreamBuff.h" // VectorOutStreamBuff
#include "xml/XMLOut.h"         // OutStream_HTM


#include <algorithm>
#include <array>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <functional>
#include <memory>
#include <mutex>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

// On compilers other than MSVC, cpc/CompChar.h defines override as an empty macro, which would erase
// the local variable of that name in pybind11.h (get_type_override); the macro is hidden while the
// pybind11 headers are read (#1355).
#pragma push_macro("override")
#undef override
#include <pybind11/pybind11.h>
#include <pybind11/cast.h>
#include <pybind11/native_enum.h>
#include <pybind11/stl.h>
#pragma pop_macro("override")

static_assert(PY_MAJOR_VERSION == GEODMS_PYTHON_MAJOR && PY_MINOR_VERSION == GEODMS_PYTHON_MINOR,
	"Python.h does not match python/PythonVersions.txt; point the ABI-specific Python root at the requested CPython minor");



namespace py = pybind11;

namespace py_geodms
{
	namespace
	{
#if defined(_WIN32)
		int binding_module_anchor;

		std::filesystem::path GetLoadedModulePath(HMODULE module)
		{
			std::vector<wchar_t> buffer(32768);
			const DWORD length = GetModuleFileNameW(module, buffer.data(), static_cast<DWORD>(buffer.size()));
			if (!length || length == buffer.size())
				throw py::import_error("Cannot determine a loaded DLL path while checking the GeoDMS GDAL runtime");
			return std::filesystem::path(std::wstring(buffer.data(), length));
		}

#ifdef GEODMS_GLOBIO
		bool FilesHaveEqualContent(const std::filesystem::path& lhs, const std::filesystem::path& rhs)
		{
			std::error_code fileError;
			const auto lhsSize = std::filesystem::file_size(lhs, fileError);
			if (fileError)
				return false;
			const auto rhsSize = std::filesystem::file_size(rhs, fileError);
			if (fileError || lhsSize != rhsSize)
				return false;

			std::ifstream lhsStream(lhs, std::ios::binary);
			std::ifstream rhsStream(rhs, std::ios::binary);
			if (!lhsStream || !rhsStream)
				return false;

			std::array<char, 64 * 1024> lhsBuffer;
			std::array<char, 64 * 1024> rhsBuffer;
			do {
				lhsStream.read(lhsBuffer.data(), lhsBuffer.size());
				rhsStream.read(rhsBuffer.data(), rhsBuffer.size());
				const auto lhsCount = lhsStream.gcount();
				const auto rhsCount = rhsStream.gcount();
				if (lhsCount != rhsCount || !std::equal(lhsBuffer.begin(), lhsBuffer.begin() + lhsCount, rhsBuffer.begin()))
					return false;
			} while (lhsStream);
			return true;
		}
#endif

		void CheckBundledGdalIsActive()
		{
			HMODULE bindingModule = nullptr;
			const auto anchorAddress = reinterpret_cast<LPCWSTR>(&binding_module_anchor);
			if (!GetModuleHandleExW(
				GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				anchorAddress, &bindingModule))
			{
				throw py::import_error("Cannot locate the loaded geodms extension while checking its GDAL runtime");
			}

#ifdef GEODMS_GLOBIO
			constexpr wchar_t gdalDllName[] = L"gdal301.dll";
#else
			constexpr wchar_t gdalDllName[] = L"gdal.dll";
#endif
			const HMODULE gdalModule = GetModuleHandleW(gdalDllName);
			if (!gdalModule)
				return; // DmGeo may be delay-loaded by a future build.

			const auto bindingPath = GetLoadedModulePath(bindingModule);

			// In a setup and in the build output, GeoDMS's own GDAL is the file of that name next to
			// the binding, and a copy of the same name from elsewhere that is already loaded is what
			// the engine's DLLs would bind to. In a wheel (#1355), delvewheel renamed GeoDMS's GDAL
			// (geodms.libs\gdal-<hash>.dll) and patched the imports to match, so a gdal.dll that
			// another package loaded is not the engine's and needs no check.
			std::error_code existsError;
			if (!std::filesystem::exists(bindingPath.parent_path() / gdalDllName, existsError))
				return;

			const auto gdalPath = GetLoadedModulePath(gdalModule);
			std::error_code pathError;
			const bool sameDirectory = std::filesystem::equivalent(
				bindingPath.parent_path(), gdalPath.parent_path(), pathError);
			if (!pathError && sameDirectory)
				return;

#ifdef GEODMS_GLOBIO
			// `osgeo` may have loaded the GLOBIO copy before geodms. Permit that
			// only when it is byte-for-byte the same locked gdal301.dll that the
			// G setup bundles; a matching version string alone is not an ABI proof.
			const auto bundledGdalPath = bindingPath.parent_path() / gdalDllName;
			if (FilesHaveEqualContent(gdalPath, bundledGdalPath))
				return;

			throw py::import_error(
				"The GeoDMS G flavour refused an already-loaded gdal301.dll from '" + gdalPath.string() +
				"' because it differs from the GLOBIO-locked copy in '" + bundledGdalPath.string() +
				"'. Recreate the environment from the pinned GLOBIO environment.yml or use separate processes.");
#else
			throw py::import_error(
				"GeoDMS refused to use an already-loaded GDAL from '" + gdalPath.string() +
				"'. The geodms extension and its bundled gdal.dll must be loaded from '" +
				bindingPath.parent_path().string() +
				"'. A different QGIS/OSGeo4W/GDAL build cannot safely share this Python process; "
				"use matching builds or separate processes.");
#endif
		}
#else
		// The Linux build links GDAL statically into DmStg (vcpkg triplet x64-linux) and hides the
		// symbols of every static library it links (-Wl,--exclude-libs,ALL), so DmStg calls
		// its own GDAL, also when another package, such as osgeo, put its GDAL in the global symbol
		// scope of the process before geodms was imported (#1381). There is nothing to check.
		void CheckBundledGdalIsActive() {}
#endif
	}

	//----------------------------------------------------------------------
	// helper: resolve a script value-type name (e.g. "float64", "uint32",
	//         "spoint", "string") to its UnitClass.
	//----------------------------------------------------------------------
	static const UnitClass* UnitClassFromValueTypeName(CharPtr valueTypeName)
	{
		const ValueClass* vc = ValueClass::FindByScriptName(GetTokenID_mt(valueTypeName));
		MG_USERCHECK2(vc, "unknown value type name; expected a basic type such as 'float64', 'uint32', 'spoint' or 'string'");
		return DMS_UnitClass_Find(vc);
	}

	//----------------------------------------------------------------------
	// The lifetime of a configuration and of its items (#1370)
	//
	// Every Python item object (ConstTreeItem, MutableTreeItem, UnitItem, MutableUnitItem, DataItem,
	// MutableDataItem) holds an ItemOwner, a shared owner of the ConfigState of the configuration that
	// the item belongs to. A configuration therefore stays loaded for as long as Python holds its Config
	// or any of its items, so engine.load_config(p).const_root().find("/x").asDataItem() works without a
	// variable for the Config. The TreeItem itself is held by a std::weak_ptr, as every stored pointer to
	// a TreeItem is (ptr/SharedTreePtr.h): the root owns the tree, and the ConfigState owns the root.
	//
	// Closing a configuration ends its session and releases its tree. That happens on Config.close(), at
	// the end of its with-block, when load_config or create_config_root finds it held by loose items only,
	// when the last owner goes, and at interpreter exit (ShutDown). After it, every method of its items
	// raises instead of reading a torn-down tree. A ConfigState holds the Engine, so the engine outlives
	// every configuration and every item.
	//
	// ItemRef has no default constructor and takes its owner as its first argument, so the compiler finds
	// every place where an item wrapper is made.
	//----------------------------------------------------------------------

	constexpr CharPtr closedItemMsg =
		"this item belongs to a configuration that has been closed, by Config.close(), at the end of its with-block, "
		"or by a later load_config() or create_config_root(); load the configuration again to use its items";
	constexpr CharPtr closedConfigMsg =
		"this Config has been closed; load the configuration again with Engine.load_config()";
	constexpr CharPtr goneItemMsg =
		"this item no longer exists in its configuration";
	constexpr CharPtr configStillHeldMsg =
		"only one configuration can be loaded at a time in a process, and the Config of the loaded one still exists: "
		"call its close(), or load it with 'with engine.load_config(...) as config:', before loading another configuration";
	constexpr CharPtr shutDownMsg =
		"the Python interpreter is exiting: the geodms engine has been shut down";

	struct Engine;

	static Engine* s_currSingleEngine = nullptr;
	static tg_maintainer* s_taskGroup = nullptr; // created by the first Engine, deleted by ShutDown(); see Engine()
	static bool s_isShutDown = false;

	//----------------------------------------------------------------------
	// Data requests and meta-scripting (#1413)
	//
	// A calculation that a script asks for, by update(), hold(), statistics() or a reader, is a data request,
	// as a view of the GUI or an item on the command line of GeoDmsRun is. The engine warns about an operator
	// that is better not used in meta-scripting (#653), such as modus or nth_element_weighted, when it runs on
	// the main thread inside a blocking action whose name does not start with '@'
	// (DataController's MakeResult); GeoDmsRun runs all its work inside "@DmsRun main", and the GUI gives its
	// data requests such names too. So the binding names the blocking action of each data request
	// "@geodms::<method>". Before that action starts, the meta info of the item is determined outside it,
	// as update_metainfo() does, so that meta-scripting that the item needs, such as a for_each whose items
	// depend on data, still warns, as 'UpdateMetaInfo [[<item>]]'. A failure there is recorded on the item,
	// and the data request that follows reports it.
	//----------------------------------------------------------------------

	void DetermineMetaInfoBeforeDataRequest(const TreeItem* item)
	{
		DMS_TreeItem_UpdateMetaInfo(item);
	}

	// DMS_TreeItem_Update opens a blocking action of its own, named "DMS_TreeItem_Update"; the outer one
	// named here is the one the engine reads, as "@DmsRun main" is in GeoDmsRun.
	void UpdateAsDataRequest(const TreeItem* item, CharPtr blockingAction)
	{
		assert(blockingAction && *blockingAction == '@');
		DetermineMetaInfoBeforeDataRequest(item);
		SuspendTrigger::FencedBlocker dataRequest(blockingAction);
		DMS_TreeItem_Update(item);
	}

	// update() of an attribute, a parameter or a unit asks for its data as well (#1408), as an item on the
	// command line of GeoDmsRun with @statistics does: TreeItem::PrepareData starts the calculation, waits
	// for it, and marks the item failed when it or a supplier fails, with the reason of the first failure.
	// The caller holds the interest under which the data is calculated; when it goes, the engine frees a result
	// of more than KEEPMEM_MAX_NR_BYTES, unless something else keeps it, such as a DataHandle. DMS_TreeItem_Update alone evaluates the integrity checks
	// and commits what has a storage, and calculates nothing else; for a container that is all update() does.
	void CalculateAsDataRequest(const TreeItem* item, CharPtr blockingAction)
	{
		assert(blockingAction && *blockingAction == '@');
		if (item->WasFailed() || !(IsDataItem(item) || IsUnit(item)))
			return;
		SuspendTrigger::FencedBlocker dataRequest(blockingAction);
		item->PrepareData();
	}

	//----------------------------------------------------------------------
	// Held results (#1356)
	//
	// The data of a calculated item lives as long as the engine has an interest in the item. Each reader of
	// this binding takes that interest for the duration of its call only, and when the last interest goes,
	// the engine frees the data of a calculated item that takes more than KEEPMEM_MAX_NR_BYTES (128 bytes,
	// AbstrDataItem::TryCleanupMemImpl), so that the next call usually calculates it again; now and then the
	// data outlives the call that calculated it, which nothing should count on. A DataHandle, which hold()
	// returns, keeps an interest from hold() until release(), as a view of the GUI does for as long as it
	// shows an item. In between, the result stays calculated, and a read of the item, or the calculation of
	// an item from it, uses it.
	//
	// The engine invalidates a held result when something that it depends on changes, such as the expression
	// of a supplier: GetLastChangeTS runs DetermineState, which compares the last change of the suppliers with
	// that of the item. The state of a handle asks that first and then whether the data is ready, as the
	// tree view of the GUI does to colour an item (IsDataCurrReady), so that a handle never calls a result
	// current that the configuration as it is now would calculate otherwise.
	//
	// A handle holds its configuration loaded, as an item does. The configuration keeps a weak list of its
	// handles and releases them before it closes, because closing waits until no item has an interest left
	// (DrainSessionUsageOrReport in TreeItem::EnableAutoDelete), and because the interest owns its item.
	//----------------------------------------------------------------------

	constexpr CharPtr releasedByCallMsg = "released by release() or at the end of its with-block";
	constexpr CharPtr releasedByCloseMsg = "the configuration was closed";

	struct HoldState
	{
		HoldState(const TreeItem* item)
			: m_interest(item) // takes the interest; StartInterest determines the meta info of the item
			, m_fullName(item->GetFullName().AsStdString())
		{}
		HoldState(const HoldState&) = delete;
		HoldState& operator =(const HoldState&) = delete;

		bool IsHeld() const noexcept { return m_interest.has_ptr(); }

		auto Item() const -> const TreeItem*
		{
			if (!IsHeld())
				throwErrorF("DataHandle", "the handle of {} has been released: {}", m_fullName.c_str(), m_releaseReason);
			return m_interest.get_ptr();
		}

		// Calculates the item while the interest is held, as a read of the GUI does (PreparedDataReadLock), and
		// raises with the reason when it fails.
		void Calculate()
		{
			const TreeItem* item = Item();
			DetermineMetaInfoBeforeDataRequest(item);
			if (auto adi = AsDynamicDataItem(item))
			{
				PreparedDataReadLock lock(adi, "@geodms::hold");
			}
			else
			{
				// PrepareDataUsage of a unit starts the calculation of its range and returns while that
				// waits to run; whoever reads the range waits for it (Unit<V>::GetCurrSegmInfo), as the read
				// lock of a data item does. Without the wait, hold() of a unit calculated nothing.
				AsUnit(item)->PrepareDataUsage(DrlType::CertainOrThrow);
				auto rangeItem = item->GetCurrRangeItem();
				if (!WaitReady(rangeItem.get()) && rangeItem->WasFailed())
					rangeItem->ThrowFail();
			}
			if (item->WasFailed())
				item->ThrowFail();
			m_baseTS = item->GetLastChangeTS();
		}

		// current: the result is calculated and valid for the configuration as it is now; stale: something that
		// it depends on changed after the handle calculated it or took it; not calculated: neither, as after
		// hold(calculate=False); failed: the last calculation failed; released.
		auto State() const -> CharPtr
		{
			if (!IsHeld())
				return "released";
			const TreeItem* item = m_interest.get_ptr();
			TimeStamp ts = item->GetLastChangeTS(); // invalidates the result when a supplier changed since it was calculated
			if (item->WasFailed())
				return "failed";
			// A change of the item or of a supplier takes away its meta info, which the next use determines
			// again; until then GetCurrRangeItem may not be asked (a Debug build asserts) and the result cannot
			// be current. The tree view of the GUI checks the same before it asks (DmsTreeView.cpp).
			if (item->Was(ProgressState::MetaInfo) && IsDataCurrReady(item->GetCurrRangeItem().get()))
				return "current";
			return ts != m_baseTS ? "stale" : "not calculated";
		}

		// Calculates the result when it is not current; true when it did.
		bool Refresh()
		{
			if (std::string_view(State()) == "current")
			{
				m_baseTS = Item()->GetLastChangeTS();
				return false;
			}
			Calculate();
			return true;
		}

		void Release(CharPtr reason) noexcept
		{
			if (!IsHeld())
				return;
			m_releaseReason = reason;
			SharedTreeItemInterestPtr released;
			released.swap(m_interest); // released goes at the end of this block, and the interest with it
		}

		SharedTreeItemInterestPtr m_interest; // owns the item; empty once released
		std::string m_fullName;
		TimeStamp   m_baseTS = 0;  // the last change of the item when the handle last calculated it, or took it
		CharPtr     m_releaseReason = "";
	};

	struct ConfigState
	{
		explicit ConfigState(std::shared_ptr<Engine> engine)
			: m_engine(std::move(engine))
		{}
		ConfigState(const ConfigState&) = delete;
		ConfigState& operator =(const ConfigState&) = delete;

		~ConfigState()
		{
			try { Close(); }
			catch (...) { catchAndReportException(); }
		}

		bool IsOpen() const { return m_root != nullptr; }

		// End the session of this configuration and release its tree; does nothing when it is closed already.
		void Close();

		void AddHold(std::shared_ptr<HoldState> hold)
		{
			std::erase_if(m_holds, [](const std::weak_ptr<HoldState>& h) { return h.expired(); });
			m_holds.push_back(std::move(hold));
		}

		std::shared_ptr<Engine>      m_engine;  // the first member, so it is released last
		SharedMutableTreeItem        m_root;    // owns the tree; null once the configuration is closed
		std::shared_ptr<SessionData> m_session; // set for a configuration made by create_config_root
		std::vector<std::weak_ptr<HoldState>> m_holds; // the handles of its results, released by Close()
		bool                         m_hasConfigObject = false; // a Python Config object refers to this configuration
	};

	static std::weak_ptr<ConfigState> s_currConfig; // the configuration that was loaded last

	void ConfigState::Close()
	{
		if (!m_root)
			return;
		auto root = std::move(m_root); // closed from here on, also when the teardown below throws
		auto session = std::move(m_session);
		auto curr = s_currConfig.lock();
		if (!curr || curr.get() == this)
			s_currConfig.reset();
		for (const auto& weakHold : std::exchange(m_holds, {})) // before the teardown, which waits until no interest is left
			if (auto hold = weakHold.lock())
				hold->Release(releasedByCloseMsg);
		root->EnableAutoDelete(); // cancels and drains the workers, resets interest and configuration data, and lets SessionData release the root
		session.reset();
		root.reset(); // the items hold the tree weakly, so it is destroyed here
	}

	// What keeps the item of a Python item object usable: the configuration it belongs to, or for a
	// default unit of the engine, which belongs to no configuration, the engine itself.
	class ItemOwner
	{
	public:
		explicit ItemOwner(std::shared_ptr<ConfigState> config)
			: m_config(std::move(config))
		{
			MG_CHECK(m_config);
		}
		explicit ItemOwner(std::shared_ptr<Engine> engine)
			: m_engine(std::move(engine))
		{
			MG_CHECK(m_engine);
		}

		void CheckOpen() const
		{
			if (m_config && !m_config->IsOpen())
				throwDmsErrD(closedItemMsg);
		}

		// the configuration of the item; null for a default unit of the engine
		auto Config() const -> const std::shared_ptr<ConfigState>& { return m_config; }

	private:
		std::shared_ptr<ConfigState> m_config; // the configuration of the item, which holds the engine
		std::shared_ptr<Engine>      m_engine; // set instead of m_config for a default unit
	};

	template <typename T>
	class ItemRef
	{
	public:
		ItemRef(ItemOwner owner, T* item)
			: m_owner(std::move(owner))
			, m_item(make_weak_tree(item))
			, m_address(item)
			, m_isNull(item == nullptr)
		{}

		// the read-only view of the same item, with the same owner
		template <typename U> requires (std::is_convertible_v<U*, T*> && !std::is_same_v<U, T>)
		explicit ItemRef(const ItemRef<U>& rhs)
			: m_owner(rhs.m_owner)
			, m_item(rhs.m_item)
			, m_address(rhs.m_address)
			, m_isNull(rhs.m_isNull)
		{
			m_owner.CheckOpen(); // asConst() and asDataItem() raise after a close, as every other method does
		}

		auto Owner() const -> const ItemOwner& { return m_owner; }

		bool IsNull() const
		{
			m_owner.CheckOpen();
			return m_isNull;
		}

		// The item, held for the duration of a call; empty for the null item that find() gives for a
		// name that does not exist.
		auto GetOrNull() const -> std::shared_ptr<T>
		{
			m_owner.CheckOpen();
			if (m_isNull)
				return {};
			auto item = m_item.lock();
			MG_USERCHECK2(item, goneItemMsg);
			return item;
		}

		auto Get() const -> std::shared_ptr<T>
		{
			auto item = GetOrNull();
			MG_USERCHECK2(item, NullItemMsg());
			return item;
		}

		// Whether both refer to the same item of the engine, or both to no item. It does not lock the item, so it can be
		// asked of an item of a closed configuration too, as a set or a dict that still holds one does.
		template <typename U>
		bool RefersToSameItem(const ItemRef<U>& rhs) const
		{
			return !m_item.owner_before(rhs.m_item) && !rhs.m_item.owner_before(m_item);
		}

		// Equal for two objects that refer to the same item, and the same as long as the object exists.
		auto Hash() const -> std::size_t { return std::hash<const void*>{}(m_address); }

	private:
		static constexpr CharPtr NullItemMsg()
		{
			if constexpr (std::is_base_of_v<AbstrDataItem, std::remove_const_t<T>>)
				return "invalid dereference of a null data item";
			else if constexpr (std::is_base_of_v<AbstrUnit, std::remove_const_t<T>>)
				return "invalid dereference of a null unit";
			else
				return "invalid dereference of item nullptr";
		}

		template <typename U> friend class ItemRef;

		ItemOwner        m_owner;
		std::weak_ptr<T> m_item;
		const TreeItem*  m_address; // for Hash() only: the item can be gone
		bool             m_isNull;
	};

	//----------------------------------------------------------------------
	// TreeItem, unit and data item wrappers
	//----------------------------------------------------------------------
	struct ConstTreeItem : ItemRef<const TreeItem>
	{
		using ItemRef<const TreeItem>::ItemRef;
	};

	struct MutableTreeItem : ItemRef<TreeItem>
	{
		using ItemRef<TreeItem>::ItemRef;
		auto asConst() const -> ConstTreeItem { return ConstTreeItem(*this); }
	};

	struct UnitItem : ItemRef<const AbstrUnit>
	{
		using ItemRef<const AbstrUnit>::ItemRef;
	};

	struct MutableUnitItem : ItemRef<AbstrUnit>
	{
		using ItemRef<AbstrUnit>::ItemRef;
		auto asConst() const -> UnitItem { return UnitItem(*this); }
	};

	struct DataItem : ItemRef<const AbstrDataItem>
	{
		using ItemRef<const AbstrDataItem>::ItemRef;

		auto GetAbstrDomainUnit() const -> UnitItem
		{
			auto adi = Get();
			return UnitItem(Owner(), adi->GetAbstrDomainUnit());
		}

		auto GetAbstrValuesUnit() const -> UnitItem
		{
			auto adi = Get();
			return UnitItem(Owner(), adi->GetAbstrValuesUnit());
		}
	};

	struct MutableDataItem : ItemRef<AbstrDataItem>
	{
		using ItemRef<AbstrDataItem>::ItemRef;
		auto asDataItem() const -> DataItem { return DataItem(*this); }
	};

	//----------------------------------------------------------------------
	// DataHandle: the Python object that hold() returns, a held result (see HoldState above)
	//----------------------------------------------------------------------
	class DataHandle
	{
	public:
		DataHandle(ItemOwner owner, std::shared_ptr<HoldState> state)
			: m_owner(std::move(owner))
			, m_state(std::move(state))
		{}

		auto Item() const -> ConstTreeItem
		{
			const TreeItem* item = m_state->Item(); // raises when released
			return ConstTreeItem(m_owner, item);
		}
		auto FullName() const -> std::string { return m_state->m_fullName; }
		bool IsHeld() const { return m_state->IsHeld(); }
		auto State() const -> std::string { return m_state->State(); }
		bool IsCurrent() const { return std::string_view(m_state->State()) == "current"; }
		bool Refresh() { return m_state->Refresh(); }
		void Release() { m_state->Release(releasedByCallMsg); }
		auto ReleaseReason() const -> std::string { return m_state->IsHeld() ? std::string() : std::string(m_state->m_releaseReason); }
		auto InterestCount() const -> std::size_t { return m_state->IsHeld() ? std::size_t(m_state->m_interest->GetInterestCount()) : 0; }

	private:
		ItemOwner                  m_owner; // the first member, so the configuration outlives the interest
		std::shared_ptr<HoldState> m_state;
	};

	// Takes an interest in the item and, with calculate, calculates it; raises when that fails, and then
	// holds nothing.
	auto Hold(const ItemOwner& owner, const TreeItem* item, bool calculate) -> DataHandle
	{
		const auto& config = owner.Config();
		if (!config)
			throw py::type_error(mgFormat2string("hold: {} is a default unit of the engine, which belongs to no configuration and is never calculated"
				, item->GetFullName().c_str()));
		if (!IsDataItem(item) && !IsUnit(item))
			throw py::type_error(mgFormat2string("hold: {} is a container; hold() keeps the result of an attribute, a parameter or a unit"
				, item->GetFullName().c_str()));
		if (item->InTemplate())
			throw py::type_error(mgFormat2string("hold: {} lies in a template, whose items are not calculated", item->GetFullName().c_str()));

		auto state = std::make_shared<HoldState>(item);
		if (calculate)
			state->Calculate(); // when it raises, state goes, and the interest with it
		else
			state->m_baseTS = item->GetLastChangeTS();
		config->AddHold(state);
		return DataHandle(owner, std::move(state));
	}

	//----------------------------------------------------------------------
	// Config: the Python object that load_config and create_config_root return. Its ConfigState can
	// outlive it, held by the items of the configuration.
	//----------------------------------------------------------------------
	struct Config
	{
		explicit Config(std::shared_ptr<ConfigState> state)
			: m_state(std::move(state))
		{
			m_state->m_hasConfigObject = true;
		}
		Config(Config&& rhs) noexcept = default;
		Config(const Config&) = delete;
		Config& operator =(const Config&) = delete;
		Config& operator =(Config&&) = delete;

		~Config()
		{
			if (m_state) // null when moved from
				m_state->m_hasConfigObject = false;
		}

		void close() { m_state->Close(); }

		void CheckOpen() const { MG_USERCHECK2(m_state->IsOpen(), closedConfigMsg); }

		auto get_root() const -> MutableTreeItem
		{
			CheckOpen();
			return MutableTreeItem(ItemOwner(m_state), m_state->m_root.get());
		}

		auto get_root_non_mutable() const -> ConstTreeItem
		{
			CheckOpen();
			return ConstTreeItem(ItemOwner(m_state), m_state->m_root.get());
		}

	private:
		std::shared_ptr<ConfigState> m_state;
	};

	// The warnings and errors that the engine reported, with the deprecations among them (ST_CaseMixup and
	// up), kept until take_messages() returns them, so that a script, such as the worker of the MCP server,
	// can tell what a call reported (#1356). At most MAX_KEPT_MESSAGES are kept: when more come before
	// the script takes them, the oldest are dropped and counted.
	constexpr std::size_t MAX_KEPT_MESSAGES = 1000;
	static std::mutex s_keptMessagesMutex;
	static std::deque<std::tuple<std::string, std::string>> s_keptMessages; // severity letter, text
	static std::size_t s_nrDroppedMessages = 0;

	static void DMS_CONV py_geodms_msg_callback(ClientHandle, const MsgData* msgData, bool)
	{
		if (!msgData)
			return;
		std::cerr << "[geodms] " << msgData->m_Txt.c_str() << std::endl;
		if (msgData->m_SeverityType < SeverityTypeID::ST_CaseMixup)
			return;
		std::lock_guard lock(s_keptMessagesMutex);
		if (msgData->m_IsFollowup && !s_keptMessages.empty()) // the next line of a message of more than one line
		{
			std::get<1>(s_keptMessages.back()) += '\n';
			std::get<1>(s_keptMessages.back()) += msgData->m_Txt.c_str();
			return;
		}
		if (s_keptMessages.size() == MAX_KEPT_MESSAGES)
		{
			s_keptMessages.pop_front();
			++s_nrDroppedMessages;
		}
		s_keptMessages.emplace_back(std::string(1, SeverityAsChar(msgData->m_SeverityType)), msgData->m_Txt.c_str());
	}

	// The engine queues a message as an operation of the main thread and hands it to the callback above
	// when the main thread processes those operations, which the engine does only at some points, such as
	// at the end of DMS_TreeItem_Update. A Python script runs on the main thread and processes nothing in
	// between, so a message used to reach the callback during a later call, or not at all (#1403).
	void DeliverQueuedMessages() noexcept
	{
		if (!IsMetaThread())
			return;
		// as DMS_TreeItem_UpdateMetaInfo does: a suspension left pending would make ProcessMainThreadOpers assert
		SuspendTrigger::Resume();
		try { ProcessMainThreadOpers(); }
		catch (...) {}
	}

	// Every method of the module carries this guard (py::call_guard), so it delivers the messages that
	// it caused before it returns, also when it raises.
	struct MessageDeliveryGuard
	{
		MessageDeliveryGuard() = default;
		MessageDeliveryGuard(const MessageDeliveryGuard&) = delete;
		MessageDeliveryGuard& operator =(const MessageDeliveryGuard&) = delete;
		~MessageDeliveryGuard() { DeliverQueuedMessages(); }
	};

	// The kept messages, oldest first, as (severity, text), and forgets them. The severity is a letter:
	// C for a deprecation, W for a warning, E for an error, F for a fatal error, D for an error shown in a
	// dialog of the GUI. When messages were dropped, a first entry with severity W says how many.
	auto take_messages() -> std::vector<std::tuple<std::string, std::string>>
	{
		DeliverQueuedMessages(); // what is still queued belongs to the calls before this one
		std::lock_guard lock(s_keptMessagesMutex);
		std::vector<std::tuple<std::string, std::string>> result;
		if (s_nrDroppedMessages)
			result.emplace_back("W", mgFormat2string("{} earlier messages were dropped: geodms keeps the last {} until take_messages() takes them"
				, s_nrDroppedMessages, MAX_KEPT_MESSAGES));
		result.insert(result.end(), s_keptMessages.begin(), s_keptMessages.end());
		s_keptMessages.clear();
		s_nrDroppedMessages = 0;
		return result;
	}

	struct Engine : std::enable_shared_from_this<Engine>
	{
		Engine()
		{
			MG_USERCHECK2(!s_isShutDown, shutDownMsg);
			MG_USERCHECK2(s_currSingleEngine == nullptr, "only one geodms.Engine can exist at a time in a process");

			// Identify the main thread here, on the thread that constructs the
			// single Engine (formerly done via DMS_Appl_SetExeDir). The exe-root
			// dir is now self-determined by GetExeDir() from the Rtc module's
			// own location, so it no longer needs to be conveyed.
			SetMainThreadID();

			DMS_RegisterMsgCallback(py_geodms_msg_callback, nullptr);
			try
			{
				DMS_Clc_Load();
				DMS_Geo_Load();
				DMS_Stx_Load(); // initialize the expression parser so runtime set_expr() can be compiled

				// Initialize the global operation-context task group (the worker pool used
				// by data calculation / Primary Data Access). The exe entry points create a
				// stack-scoped tg_maintainer in main(); without one, any data access dereferences
				// a null task-group singleton. The first Engine creates it and ShutDown() ends it
				// at interpreter exit, after the open configuration is closed, as main() ends.
				// It does not end with an Engine: ~tg_maintainer leaves s_OcTaskGroupIsCanceling
				// set, which would cancel every operation of a later Engine.
				if (!s_taskGroup)
					s_taskGroup = new tg_maintainer;
			}
			catch (...)
			{
				DMS_ReleaseMsgCallback(py_geodms_msg_callback, nullptr);
				throw;
			}
			s_currSingleEngine = this;
		}
		Engine(const Engine&) = delete;
		Engine& operator =(const Engine&) = delete;

		// Runs when the Python Engine object and every configuration and item of this engine are gone,
		// so that a later Engine() can start again.
		~Engine()
		{
			DeliverQueuedMessages();
			DMS_ReleaseMsgCallback(py_geodms_msg_callback, nullptr);
			s_currSingleEngine = nullptr;
		}

		Config load_config(CharPtr config_file_name)
		{
			auto state = NewConfigState();
			state->m_root = make_shared_tree(CreateTreeFromConfiguration(config_file_name), existing_obj{});
			MG_USERCHECK2(state->m_root, "load_config: the file holds no configuration");
			s_currConfig = state;
			return Config(std::move(state));
		}

		Config create_config_root(CharPtr akaName)
		{
			auto state = NewConfigState();
			TokenID configName = GetTokenID_mt(akaName);
			// Mirror DMS_CreateTreeFromString: a SessionData must be created and opened on
			// the root, otherwise SessionData::Curr() is unset and expression evaluation /
			// Primary Data Access produce undefined results.
			state->m_session = SessionData::Create(GetCurrentDir().c_str(), "");
			state->m_root = TreeItem::CreateConfigRoot(configName);
			state->m_session->Open(state->m_root.get());
			s_currConfig = state;
			return Config(std::move(state));
		}

		// Resolve a basic value-type name to its shared, non-ranged default unit,
		// e.g. default_unit("float64") yields the values unit for floating-point attributes.
		UnitItem default_unit(CharPtr valueTypeName)
		{
			return UnitItem(ItemOwner(shared_from_this()), DMS_GetDefaultUnit(UnitClassFromValueTypeName(valueTypeName)));
		}

		// The Void unit; the domain of any parameter.
		UnitItem void_unit()
		{
			return UnitItem(ItemOwner(shared_from_this()), DMS_GetDefaultUnit(DMS_VoidUnit_GetStaticClass()));
		}

	private:
		// One configuration at a time: an earlier one that only loose items hold is closed, and those
		// items raise from then on; one whose Config object still exists is refused.
		auto NewConfigState() -> std::shared_ptr<ConfigState>
		{
			MG_USERCHECK2(!s_isShutDown, shutDownMsg);
			if (auto prev = s_currConfig.lock())
			{
				MG_USERCHECK2(!prev->IsOpen() || !prev->m_hasConfigObject, configStillHeldMsg);
				prev->Close();
			}
			return std::make_shared<ConfigState>(shared_from_this());
		}
	};

	// Registered with atexit, so it runs when the interpreter starts to exit, before Python releases the
	// objects that are left in an order of its own. It closes the configuration that is still open, as
	// the exe entry points close theirs before main() returns, and then ends the task group. Items and
	// Configs released after it only drop their owners.
	void ShutDown()
	{
		s_isShutDown = true;
		try
		{
			if (auto curr = s_currConfig.lock())
				curr->Close();
		}
		catch (...)
		{
			catchAndReportException();
		}
		DeliverQueuedMessages(); // what closing reported, while the callback of the engine is still registered
		delete std::exchange(s_taskGroup, nullptr);
	}

} // namespace py_geodms



//----------------------------------------------------------------------
// TreeItem free functions (querying + building)
//----------------------------------------------------------------------

using py_geodms::ConstTreeItem;
using py_geodms::MutableTreeItem;
using py_geodms::UnitItem;
using py_geodms::MutableUnitItem;
using py_geodms::DataItem;
using py_geodms::MutableDataItem;

// asDataItem / asUnitItem: AsDataItem and AsUnit are a static_cast in Release, so a container passed
// here was mis-cast, and the null that find() gives for a missing name crashed on the first method
// call of the wrapper. Both now raise a Python exception that says which of the two it was.
auto treeitem_AsDataItem_const(const ConstTreeItem& self) -> DataItem {
	auto item = self.Get();
	auto adi = AsDynamicDataItem(item.get());
	MG_USERCHECK2(adi, "asDataItem: this item is not a data item; isDataItem() tells");
	return DataItem(self.Owner(), adi);
}

auto treeitem_AsDataItem_mutable(const MutableTreeItem& self) -> MutableDataItem {
	auto item = self.Get();
	auto adi = AsDynamicDataItem(item.get());
	MG_USERCHECK2(adi, "asDataItem: this item is not a data item; isDataItem() tells");
	return MutableDataItem(self.Owner(), adi);
}

auto treeitem_AsUnit_const(const ConstTreeItem& self) -> UnitItem {
	auto item = self.Get();
	auto au = AsDynamicUnit(item.get());
	MG_USERCHECK2(au, "asUnitItem: this item is not a unit; isUnitItem() tells");
	return UnitItem(self.Owner(), au);
}

auto treeitem_AsUnit_mutable(const MutableTreeItem& self) -> MutableUnitItem {
	auto item = self.Get();
	auto au = AsDynamicUnit(item.get());
	MG_USERCHECK2(au, "asUnitItem: this item is not a unit; isUnitItem() tells");
	return MutableUnitItem(self.Owner(), au);
}

auto treeitem_find_const(const ConstTreeItem& self, CharPtr itemPath) -> ConstTreeItem {
	auto item = self.Get();
	auto foundItem = item->ResolveItemPath(CharPtrRange(itemPath));
	return ConstTreeItem(self.Owner(), foundItem.get());
}

auto treeitem_find_mutable(const MutableTreeItem& self, CharPtr itemPath) -> MutableTreeItem {
	auto item = self.Get();
	auto foundItem = item->ResolveItemPath(CharPtrRange(itemPath));
	return MutableTreeItem(self.Owner(), const_cast<TreeItem*>(foundItem.get())); // TODO: future improvement: use GetItem to stay non-const.
}

template <typename Wrapper>
auto treeitem_name(const Wrapper& self) -> std::string {
	return self.Get()->GetNameID().AsStdString();
}

template <typename Wrapper>
auto treeitem_fullname(const Wrapper& self) -> std::string {
	return self.Get()->GetFullName().AsStdString();
}

template <typename Wrapper>
auto treeitem_expr(const Wrapper& self) -> std::string {
	return self.Get()->GetExpr().AsStdString();
}

auto treeitem_descr_const(const ConstTreeItem& self) -> std::string {
	return self.Get()->GetDescr().AsStdString();
}

auto treeitem_GetFirstSubItem(const ConstTreeItem& self) -> ConstTreeItem {
	auto item = self.Get();
	return ConstTreeItem(self.Owner(), item->GetFirstSubItem());
}

auto treeitem_GetNextItem(const ConstTreeItem& self) -> ConstTreeItem {
	auto item = self.Get();
	return ConstTreeItem(self.Owner(), item->GetNextItem());
}

auto treeitem_subitems_const(const ConstTreeItem& self) -> std::vector<ConstTreeItem> {
	auto item = self.Get();
	std::vector<ConstTreeItem> result;
	for (auto si = item->GetFirstSubItem(); si; si = si->GetNextItem())
		result.push_back(ConstTreeItem(self.Owner(), si));
	return result;
}

auto treeitem_subitems_mutable(const MutableTreeItem& self) -> std::vector<MutableTreeItem> {
	auto item = self.Get();
	std::vector<MutableTreeItem> result;
	for (auto si = item->GetFirstSubItem(); si; si = si->GetNextItem())
		result.push_back(MutableTreeItem(self.Owner(), const_cast<TreeItem*>(si)));
	return result;
}

auto treeitem_parent_const(const ConstTreeItem& self) -> ConstTreeItem {
	auto item = self.Get();
	return ConstTreeItem(self.Owner(), DMS_TreeItem_GetParent(item.get()));
}

auto treeitem_parent_mutable(const MutableTreeItem& self) -> MutableTreeItem {
	auto item = self.Get();
	return MutableTreeItem(self.Owner(), const_cast<TreeItem*>(DMS_TreeItem_GetParent(item.get())));
}

auto treeitem_fail_reason_impl(const TreeItem* self) -> std::string {
	auto handle = DMS_TreeItem_GetFailReasonAsIString(self);
	if (!handle)
		return std::string();
	CharPtr str = DMS_IString_AsCharPtr(handle);
	std::string result = str ? str : "";
	DMS_IString_Release(handle);
	return result;
}

template <typename Wrapper>
auto treeitem_fail_reason(const Wrapper& self) -> std::string {
	auto item = self.Get();
	return treeitem_fail_reason_impl(item.get());
}

// Determine the meta info of an item without calculating it, which is what colours an item
// red in the GUI tree-view. update() calculates the data of the item and of the suppliers it
// needs, which for a raster attribute is a full calculation; this resolves the
// calculation rule, the units, the storage and the implied sub-items only, so a walk over a
// whole configuration stays cheap. Returns false for a failed item, whose reason is then
// available from fail_reason().
template <typename Wrapper>
auto treeitem_update_metainfo(const Wrapper& self) -> bool {
	auto item = self.Get();
	return DMS_TreeItem_UpdateMetaInfo(item.get());
}

template <typename Wrapper>
auto treeitem_in_template(const Wrapper& self) -> bool {
	return self.Get()->InTemplate();
}

template <typename Wrapper>
auto treeitem_is_template(const Wrapper& self) -> bool {
	return self.Get()->IsTemplate();
}

// Calculate the item and say whether that succeeded: false for an item that failed, whose reason
// fail_reason() then gives, as update_metainfo() does. A failed item is an outcome of the configuration
// and not a mistake in the call, so it does not raise; update() used to return None for it, and the
// script could not tell (#1404). For an attribute, a parameter or a unit, update() calculates its data
// (#1408); see CalculateAsDataRequest.
template <typename Wrapper>
auto treeitem_update(const Wrapper& self) -> bool {
	auto item = self.Get();
	SharedTreeItemInterestPtr ip(item.get()); // the data that update() calculates lives as long as this interest
	py_geodms::UpdateAsDataRequest(item.get(), "@geodms::update");
	py_geodms::CalculateAsDataRequest(item.get(), "@geodms::update");
	return !item->WasFailed();
}

// Keep the result of this item calculated until the handle is released (#1356); see HoldState.
template <typename Wrapper>
auto treeitem_hold(const Wrapper& self, bool calculate) -> py_geodms::DataHandle {
	auto item = self.Get();
	return py_geodms::Hold(self.Owner(), item.get(), calculate);
}

template <typename Wrapper>
auto treeitem_is_data_item(const Wrapper& self) -> bool {
	auto item = self.GetOrNull();
	return IsDataItem(item.get());
}

template <typename Wrapper>
auto treeitem_is_unit_item(const Wrapper& self) -> bool {
	auto item = self.GetOrNull();
	return IsUnit(item.get());
}

//----------------------------------------------------------------------
// TreeItem building free functions (mutable only)
//----------------------------------------------------------------------

// The builders call the members that DMS_CreateTreeItem, DMS_CreateUnit and DMS_CreateDataItem call,
// so that an error, such as a name with a character that an item name cannot have, or a name that the
// parent already gives to an item of another kind, raises a Python exception. Those C functions report
// it to the message callback and return null, and the null item that the builder then returned raised
// only when the script next used it, with a message that no longer named the call that failed (#1404).
auto treeitem_add_container(const MutableTreeItem& self, const std::string& name) -> MutableTreeItem {
	auto parent = self.Get();
	auto ti = parent->CreateItemFromPath(name.c_str());
	return MutableTreeItem(self.Owner(), ti.get()); // owned by its parent
}

auto treeitem_create_unit(const MutableTreeItem& self, const std::string& name, const std::string& valueType) -> MutableUnitItem {
	auto parent = self.Get();
	const UnitClass* uc = py_geodms::UnitClassFromValueTypeName(valueType.c_str());
	auto au = uc->CreateUnit(parent.get(), GetTokenID_mt(name.c_str()));
	return MutableUnitItem(self.Owner(), au.get()); // owned by its parent
}

auto add_data_item_to(const MutableTreeItem& self, const std::string& name,
	const AbstrUnit* domainUnit, const AbstrUnit* valuesUnit, ValueComposition vc) -> MutableDataItem {
	auto parent = self.Get();
	auto adi = CreateDataItem(parent.get(), GetTokenID_mt(name.c_str()), domainUnit, valuesUnit, vc);
	return MutableDataItem(self.Owner(), adi.get()); // owned by its parent
}

auto treeitem_add_data_item(const MutableTreeItem& self, const std::string& name,
	const UnitItem& domain, const UnitItem& values, ValueComposition vc) -> MutableDataItem {
	auto domainUnit = domain.Get();
	auto valuesUnit = values.Get();
	return add_data_item_to(self, name, domainUnit.get(), valuesUnit.get(), vc);
}

auto treeitem_add_attribute(const MutableTreeItem& self, const std::string& name,
	const UnitItem& domain, const std::string& valuesValueType) -> MutableDataItem {
	auto domainUnit = domain.Get();
	const AbstrUnit* values = DMS_GetDefaultUnit(py_geodms::UnitClassFromValueTypeName(valuesValueType.c_str()));
	return add_data_item_to(self, name, domainUnit.get(), values, ValueComposition::Single);
}

auto treeitem_add_param(const MutableTreeItem& self, const std::string& name, const std::string& valuesValueType) -> MutableDataItem {
	const AbstrUnit* voidUnit = DMS_GetDefaultUnit(DMS_VoidUnit_GetStaticClass());
	const AbstrUnit* values = DMS_GetDefaultUnit(py_geodms::UnitClassFromValueTypeName(valuesValueType.c_str()));
	return add_data_item_to(self, name, voidUnit, values, ValueComposition::Single);
}

void treeitem_set_storage_manager(const MutableTreeItem& self, const std::string& storageName, const std::string& storageType, bool readOnly) {
	auto item = self.Get();
	item->SetStorageManager(storageName.c_str(), storageType.c_str(),
		readOnly ? StorageReadOnlySetting::ReadOnly : StorageReadOnlySetting::ReadWrite);
}

//----------------------------------------------------------------------
// Unit range and count
//----------------------------------------------------------------------

// The range and the count of a unit are read while the unit holds an interest and is prepared, as
// DMS_Unit_GetCount does. get_range used to call DMS_NumericUnit_GetRangeAsFloat64 without either, and
// gave (0, 0) for a float unit that nothing had prepared yet. The members are called rather than those C
// functions, whose DMS_CALL_END reports an error to the message callback and returns 0, so that an error
// raises a Python exception instead (#1403).
SizeT unit_prepared_count(const AbstrUnit* au)
{
	SharedTreeItemInterestPtr ip(au);
	au->PrepareDataUsage(DrlType::CertainOrThrow);
	return au->GetCount();
}

// The value type of a unit as it is written in a configuration, such as int32, for a message.
SharedStr unit_value_type_name(const AbstrUnit* au)
{
	return au->GetValueType()->GetName();
}

//----------------------------------------------------------------------
// DataItem primary data access free functions
//----------------------------------------------------------------------

// A reader of an item that failed, such as one whose IntegrityCheck is not met, raises with the reason, as
// statistics() does, instead of returning a value that update() did not accept (#1408).
void throw_if_failed(const AbstrDataItem* adi, CharPtr funcName);

// The readers below are templates over the wrapper, so that a DataItem and a MutableDataItem read
// a data item in the same way: the item that asDataItem() gives on the mutable tree, and the one
// that add_attribute, add_param or add_data_item returns, is a MutableDataItem (#1372).

// Bulk-read all values of an attribute. We address tiles through the data object's own
// GetTiledLocation, as the DMS_NumericAttr_Get*Array C functions do since #1311; the domain
// unit's GetTiledRangeData() is null for a domain whose range is defined by an expression
// (the range then lives in the unit it refers to).
template <typename Wrapper>
auto dataitem_get_values_as_float_list(const Wrapper& self) -> std::vector<Float64> {
	auto adiHolder = self.Get();
	const AbstrDataItem* adi = adiHolder.get();
	SharedTreeItemInterestPtr ip(adi); // hold interest so a calculated item is computed and kept alive
	SizeT n = unit_prepared_count(adi->GetAbstrDomainUnit());
	std::vector<Float64> result(n);
	if (n) {
		py_geodms::DetermineMetaInfoBeforeDataRequest(adi);
		PreparedDataReadLock dlr(adi, "@geodms::get_values_as_float_list");
		throw_if_failed(adi, "get_values_as_float_list");
		auto ado = adi->GetRefObj();
		SizeT index = 0, len = n; Float64* ptr = result.data();
		while (len) {
			SizeT nrRead = ado->GetValuesAsFloat64Array(ado->GetTiledLocation(index), len, ptr);
			if (!nrRead) break;
			len -= nrRead; ptr += nrRead; index += nrRead;
		}
	}
	return result;
}

template <typename Wrapper>
auto dataitem_get_values_as_int_list(const Wrapper& self) -> std::vector<Int32> {
	auto adiHolder = self.Get();
	const AbstrDataItem* adi = adiHolder.get();
	SharedTreeItemInterestPtr ip(adi); // hold interest so a calculated item is computed and kept alive
	SizeT n = unit_prepared_count(adi->GetAbstrDomainUnit());
	std::vector<Int32> result(n);
	if (n) {
		py_geodms::DetermineMetaInfoBeforeDataRequest(adi);
		PreparedDataReadLock dlr(adi, "@geodms::get_values_as_int_list");
		throw_if_failed(adi, "get_values_as_int_list");
		auto ado = adi->GetRefObj();
		SizeT index = 0, len = n; Int32* ptr = result.data();
		while (len) {
			SizeT nrRead = ado->GetValuesAsInt32Array(ado->GetTiledLocation(index), len, ptr);
			if (!nrRead) break;
			len -= nrRead; ptr += nrRead; index += nrRead;
		}
	}
	return result;
}

// Read a single value, holding interest so calculated items compute. Used by the scalar
// get_value_as_* and parameter accessors. Get() raises for a null item.
//
// The index must lie in the domain of the data item. The data object gives the null value of its value
// type for an index that lies in no tile (DataArrayBase<V>::GetIndexedValue), and the null value of a bool
// reads as false, so without this check a reader with a wrong index gave an answer (#1403). Like a Python
// sequence, the reader raises an IndexError instead.
void check_index(const AbstrDataItem* adi, const AbstrDataObject* ado, SizeT i, CharPtr funcName)
{
	SizeT n = ado->GetTiledRangeData()->GetElemCount();
	if (i < n)
		return;
	throw py::index_error(mgFormat2string("{}: index {} lies outside the domain of {}, which has {} elements"
		, funcName, i, adi->GetFullName().c_str(), n));
}

template <typename Wrapper>
auto dataitem_get_value_as_float(const Wrapper& self, SizeT i) -> Float64 {
	auto adi = self.Get();
	SharedTreeItemInterestPtr ip(adi.get());
	py_geodms::DetermineMetaInfoBeforeDataRequest(adi.get());
	PreparedDataReadLock dlr(adi.get(), "@geodms::get_value_as_float");
	throw_if_failed(adi.get(), "get_value_as_float");
	auto ado = adi->GetRefObj();
	check_index(adi.get(), ado.get(), i, "get_value_as_float");
	return ado->GetValueAsFloat64(i);
}

template <typename Wrapper>
auto dataitem_get_value_as_int(const Wrapper& self, SizeT i) -> Int32 {
	auto adi = self.Get();
	SharedTreeItemInterestPtr ip(adi.get());
	py_geodms::DetermineMetaInfoBeforeDataRequest(adi.get());
	PreparedDataReadLock dlr(adi.get(), "@geodms::get_value_as_int");
	throw_if_failed(adi.get(), "get_value_as_int");
	auto ado = adi->GetRefObj();
	check_index(adi.get(), ado.get(), i, "get_value_as_int");
	return ado->GetValueAsInt32(i);
}

// The value as text, for an attribute of any value type, formatted by AbstrDataObject::AsString
// without thousand separators, as DataItemColumn::GetOrgText of the GUI does. LockAndGetValue<SharedStr>
// would not do: it casts the data object to one of strings, which fails for any other value type (#1372).
template <typename Wrapper>
auto dataitem_get_value_as_str(const Wrapper& self, SizeT i) -> std::string {
	auto adi = self.Get();
	SharedTreeItemInterestPtr ip(adi.get());
	py_geodms::DetermineMetaInfoBeforeDataRequest(adi.get());
	PreparedDataReadLock dlr(adi.get(), "@geodms::get_value_as_str");
	throw_if_failed(adi.get(), "get_value_as_str");
	auto ado = adi->GetRefObj();
	check_index(adi.get(), ado.get(), i, "get_value_as_str");
	GuiReadLock tileLock;
	SharedStr text = ado->AsString(i, tileLock, FormattingFlags::None);
	return std::string(text.c_str(), text.ssize());
}

// Write primary data into a fresh in-memory attribute. We open the DataWriteLock in
// write_only_all mode (fresh allocation) rather than the read_write mode used by the
// DMS_NumericAttr_Set*Array C functions, which clone the previous data object and so
// crash on an attribute that has no data yet. The domain range is prepared first so the
// data object can be sized. The list must hold exactly one value per domain element, and it
// is written tile by tile, as the getters above read: the bulk setters write one tile and
// check their length only in a Debug build, so a longer list, or one spanning tiles, used to
// be written past the end of the first tile, and a shorter one left the rest undefined.
template <typename T>
void dataitem_set_values_from_list(AbstrDataItem* adi, const std::vector<T>& data, CharPtr funcName,
	void (AbstrDataObject::* setValues)(tile_loc, SizeT, const T*))
{
	MG_USERCHECK2(adi, "invalid dereference of a null data item");
	adi->SetTSF(TSF_HasConfigData); // mark as authoritative primary data so dependents don't recompute it
	SizeT n = unit_prepared_count(adi->GetAbstrDomainUnit());
	if (data.size() != n)
		throwErrorF(funcName, "the list has {} values, but the domain of {} has {} elements", data.size(), adi->GetFullName().c_str(), n);
	DataWriteLock lock(adi, dms_rw_mode::write_only_all);
	if (n)
	{
		auto trd = lock->GetTiledRangeData();
		SizeT index = 0;
		while (index != n)
		{
			tile_loc tl = lock->GetTiledLocation(index);
			if (!IsDefined(tl.first))
				throwErrorF(funcName, "element {} of the domain of {} lies in no tile", index, adi->GetFullName().c_str());
			SizeT len = trd->GetTileSize(tl.first) - tl.second;
			MakeMin(len, n - index);
			(lock.get()->*setValues)(tl, len, data.data() + index);
			index += len;
		}
	}
	lock.Commit();
}

void dataitem_set_values_from_float_list(const MutableDataItem& self, const std::vector<Float64>& data) {
	auto adi = self.Get();
	dataitem_set_values_from_list(adi.get(), data, "set_values_from_float_list", &AbstrDataObject::SetValuesAsFloat64Array);
}

void dataitem_set_values_from_int_list(const MutableDataItem& self, const std::vector<Int32>& data) {
	auto adi = self.Get();
	dataitem_set_values_from_list(adi.get(), data, "set_values_from_int_list", &AbstrDataObject::SetValuesAsInt32Array);
}

template <typename Wrapper>
auto dataitem_domain_unit(const Wrapper& self) -> UnitItem {
	auto adi = self.Get();
	return UnitItem(self.Owner(), adi->GetAbstrDomainUnit());
}

template <typename Wrapper>
auto dataitem_values_unit(const Wrapper& self) -> UnitItem {
	auto adi = self.Get();
	return UnitItem(self.Owner(), adi->GetAbstrValuesUnit());
}

template <typename Wrapper>
auto dataitem_value_composition(const Wrapper& self) -> ValueComposition {
	auto adi = self.Get();
	return DMS_DataItem_GetValueComposition(adi.get());
}

template <typename Wrapper>
auto dataitem_size(const Wrapper& self) -> SizeT {
	auto adi = self.Get();
	return unit_prepared_count(adi->GetAbstrDomainUnit());
}

// Unit<V>::SetCount, SetRangeAsFloat64 and GetRangeAsFloat64 do what their names say for some value types
// only; for any other they throw an error that calls itself internal (throwIllegalAbstract) and asks to
// report it. A script that calls one of them on a unit of another value type made a mistake of its own, so
// the binding checks the value type first and raises a TypeError that names the unit and its value type
// (#1403). The lists follow the conditions in Unit.cpp: SetCount needs an unsigned integer
// (ordinal_unit_v and std::is_unsigned_v), SetRangeAsFloat64 a one-dimensional numeric range
// (num_range_unit_v and ranged_unit_v), and GetRangeAsFloat64 accepts the bit value types as well, but
// not void.
bool is_unsigned_integer(ValueClassID vid)
{
	switch (vid)
	{
	case ValueClassID::VT_UInt8: case ValueClassID::VT_UInt16: case ValueClassID::VT_UInt32: case ValueClassID::VT_UInt64:
		return true;
	default:
		return false;
	}
}

bool is_integer_or_float(ValueClassID vid)
{
	switch (vid)
	{
	case ValueClassID::VT_Int8: case ValueClassID::VT_Int16: case ValueClassID::VT_Int32: case ValueClassID::VT_Int64:
	case ValueClassID::VT_Float32: case ValueClassID::VT_Float64:
		return true;
	default:
		return is_unsigned_integer(vid);
	}
}

bool has_numeric_range(ValueClassID vid)
{
	switch (vid)
	{
	case ValueClassID::VT_Bool: case ValueClassID::VT_UInt2: case ValueClassID::VT_UInt4:
		return true;
	default:
		return is_integer_or_float(vid);
	}
}

void check_unit_value_type(const AbstrUnit* au, bool (*fits)(ValueClassID), CharPtr funcName, CharPtr whatFits)
{
	if (fits(au->GetValueType()->GetValueClassID()))
		return;
	throw py::type_error(mgFormat2string("{}: {} has value type {}; {} {}"
		, funcName, au->GetFullName().c_str(), unit_value_type_name(au).c_str(), funcName, whatFits));
}

template <typename Wrapper>
auto unit_get_range(const Wrapper& self) -> std::pair<Float64, Float64> {
	auto au = self.Get();
	check_unit_value_type(au.get(), has_numeric_range, "get_range", "reads the range of a unit of an integer, float or bit value type");
	SharedTreeItemInterestPtr ip(au.get());
	au->PrepareDataUsage(DrlType::CertainOrThrow);
	auto range = au->GetRangeAsFloat64();
	return { range.first, range.second };
}

template <typename Wrapper>
auto unit_value_type_id(const Wrapper& self) -> ValueClassID {
	auto au = self.Get();
	return DMS_Unit_GetValueTypeID(au.get());
}

template <typename Wrapper>
auto unit_count(const Wrapper& self) -> SizeT {
	auto au = self.Get();
	return unit_prepared_count(au.get());
}

// set_count and set_range give a unit a range of its own, as nrofrows and the range property of a
// configuration do (ConfigProd::DoNrOfRowsProp, RangeProp::SetValue), and so they set the flag
// USF_HasConfigRange next to it. A unit without an expression or a calculator of its own counts as
// calculated only with that flag (TreeItem::HasCalculatorImpl); without it, the first preparation of
// the unit gives it the maximal range of its value type instead (#1373). The value type is checked
// first and the range is set before the flag, so that a call that raises leaves the unit as it was;
// set_range calls the member, not DMS_NumericUnit_SetRangeAsFloat64, which reports an error to the
// message callback and returns as if it had succeeded.
void unit_set_count(const MutableUnitItem& self, SizeT count) {
	auto au = self.Get();
	check_unit_value_type(au.get(), is_unsigned_integer, "set_count", "sizes a unit of value type uint8, uint16, uint32 or uint64");
	au->SetCount(count);
	au->SetTSF(USF_HasConfigRange | TSF_Categorical);
}

void unit_set_range(const MutableUnitItem& self, Float64 begin, Float64 end) {
	auto au = self.Get();
	check_unit_value_type(au.get(), is_integer_or_float, "set_range", "sets the range of a unit of an integer or float value type");
	au->SetRangeAsFloat64(begin, end);
	au->SetTSF(USF_HasConfigRange);
	au->ClearTSF(TSF_Categorical);
}

//----------------------------------------------------------------------
// Parameter values
//----------------------------------------------------------------------

// set_param_float, set_param_int and set_param_str write the one value of a parameter. They used to call
// DMS_NumericParam_SetValueAsFloat64 and DMS_StringParam_SetValue, whose DMS_CALL_END reports an error to
// the message callback and returns: on a parameter of another value type the call left the parameter
// without a value and returned None, set_param_str on a numeric one reported a failed cast, and the
// numeric setter on a point parameter wrote a meaningless point, and on an attribute of more than one
// element wrote the first value and left the others undefined. So, like the unit setters above, they
// first check the value type of the item and that it has one element, and raise a TypeError that names
// the item otherwise; the numeric setters accept the value types that AbstrDataObject::SetValueAsFloat64
// converts a number to. The value is then written into a fresh data object, as the list setters do, so
// that any other error raises as well (#1404).
bool is_string(ValueClassID vid)
{
	return vid == ValueClassID::VT_SharedStr;
}

void check_param(const AbstrDataItem* adi, bool (*fits)(ValueClassID), CharPtr funcName, CharPtr whatFits)
{
	const AbstrUnit* values = adi->GetAbstrValuesUnit();
	if (!fits(values->GetValueType()->GetValueClassID()))
		throw py::type_error(mgFormat2string("{}: {} has value type {}; {} {}"
			, funcName, adi->GetFullName().c_str(), unit_value_type_name(values).c_str(), funcName, whatFits));
	SizeT n = unit_prepared_count(adi->GetAbstrDomainUnit());
	if (n != 1)
		throw py::type_error(mgFormat2string("{}: {} has {} elements; {} sets the value of a parameter, which has one"
			, funcName, adi->GetFullName().c_str(), n, funcName));
}

template <typename Setter>
void param_set_value(const MutableDataItem& self, bool (*fits)(ValueClassID), CharPtr funcName, CharPtr whatFits, Setter&& setValue)
{
	auto adi = self.Get();
	check_param(adi.get(), fits, funcName, whatFits);
	adi->SetTSF(TSF_HasConfigData); // primary data of its own, as DMS_StringParam_SetValue and the list setters mark it
	DataWriteLock lock(adi.get(), dms_rw_mode::write_only_all);
	setValue(lock.get());
	lock.Commit();
}

void param_set_float(const MutableDataItem& self, Float64 v) {
	param_set_value(self, has_numeric_range, "set_param_float", "sets the value of a parameter of an integer, float or bit value type"
		, [v](AbstrDataObject* ado) { ado->SetValueAsFloat64(0, v); });
}

void param_set_int(const MutableDataItem& self, Int32 v) {
	param_set_value(self, has_numeric_range, "set_param_int", "sets the value of a parameter of an integer, float or bit value type"
		, [v](AbstrDataObject* ado) { ado->SetValueAsFloat64(0, Float64(v)); });
}

void param_set_str(const MutableDataItem& self, const std::string& v) {
	param_set_value(self, is_string, "set_param_str", "sets the value of a parameter of value type string"
		, [&v](AbstrDataObject* ado) { ado->SetValue<SharedStr>(0, SharedStr(v)); });
}

//----------------------------------------------------------------------
// What an item is: its kind, the value type of a unit, its properties and its storages (#1356)
//----------------------------------------------------------------------

auto as_std_string(const SharedStr& s) -> std::string {
	return s.empty() ? std::string() : std::string(s.c_str(), s.ssize());
}

// The kind of an item in the words of GeoDmsRun's @list (ListKind in run/exe/src/MainRun.cpp), so that
// a script and the MCP server describe a tree alike.
template <typename Wrapper>
auto treeitem_kind(const Wrapper& self) -> std::string {
	auto item = self.Get();
	if (item->IsFunctionItem())
		return "function";
	if (item->IsTemplate())
		return "template";
	if (IsDataItem(item.get()))
		return AsDataItem(item.get())->HasVoidDomainAsWritten() ? "parameter" : "attribute";
	if (IsUnit(item.get()))
		return "unit";
	return "container";
}

// The value type of a unit as a configuration writes it, such as uint32 or fpoint. ValueTypeId has no
// value for some value types, such as uint2.
template <typename Wrapper>
auto unit_value_type(const Wrapper& self) -> std::string {
	auto au = self.Get();
	return as_std_string(unit_value_type_name(au.get()));
}

// A property of an item by its name, such as Descr, Label, StorageName or IntegrityCheck, as text: the
// value that the item has (AbstrPropDef::GetValueAsSharedStr), empty when the property is not set. A name
// that is no property of an item of this kind raises a KeyError.
template <typename Wrapper>
auto treeitem_get_property(const Wrapper& self, const std::string& name) -> std::string {
	auto item = self.Get();
	const AbstrPropDef* propDef = item->GetDynamicClass()->FindPropDef(GetTokenID_mt(name.c_str()));
	if (!propDef)
		throw py::key_error(mgFormat2string("get_property: {} has no property {}", item->GetFullName().c_str(), name.c_str()));
	return as_std_string(propDef->GetValueAsSharedStr(item.get()));
}

// The storages that the value of an item is read from or written to, as the Source Description page of the
// GUI lists them and GeoDmsRun's @sourcedescr writes them (DumpSourceDescr in run/exe/src/MainRun.cpp).
SourceDescrMode source_descr_mode(const std::string& mode)
{
	if (mode == "configured") return SourceDescrMode::Configured;
	if (mode == "read_only")  return SourceDescrMode::ReadOnly;
	if (mode == "write_only") return SourceDescrMode::WriteOnly;
	if (mode == "all")        return SourceDescrMode::All;
	throw py::value_error(mgFormat2string("source_descr: the mode '{}' is none of 'configured', 'read_only', 'write_only' and 'all'", mode.c_str()));
}

template <typename Wrapper>
auto treeitem_source_descr(const Wrapper& self, const std::string& mode) -> std::string {
	auto item = self.Get();
	return as_std_string(TreeItem_GetSourceDescr(item.get(), source_descr_mode(mode), true));
}

// The name of a property as a kind of supplier: storage_name for StorageName
auto snake_case(CharPtr propName) -> std::string
{
	std::string result;
	for (; *propName; ++propName)
	{
		bool isUpper = *propName >= 'A' && *propName <= 'Z';
		if (isUpper && !result.empty())
			result += '_';
		result += isUpper ? char(*propName - 'A' + 'a') : *propName;
	}
	return result;
}

// The direct suppliers of an item, each with the kind of the relation (#1452); TreeItem_GetDirectSuppliers
// in TicInterface.h says which they are. With ImplSuppliers, the strings of an indirect rule or property are
// read again for it, which the blocking action of the call makes part of a data request; the warning about
// meta-scripting (#1413) was given when the meta info was determined.
auto supplier_kind_name(const DirectSupplier& supplier) -> std::string
{
	switch (supplier.kind)
	{
		case SupplierVisitFlag::Domain:            return "domain";
		case SupplierVisitFlag::Values:            return "values";
		case SupplierVisitFlag::NamedSuppliers:    return "calculation";
		case SupplierVisitFlag::ExplicitSuppliers: return "explicit";
		case SupplierVisitFlag::Checker:           return "integrity_check";
		case SupplierVisitFlag::ImplSuppliers:     return snake_case(supplier.propDef->GetName().c_str()); // #1458
		default: break; // the other bits are no kind of a DirectSupplier
	}
	throwErrorD("suppliers", "unknown kind of supplier");
}

// relations: which ones to look up, None for all of them.
template <typename Wrapper>
auto treeitem_suppliers(const Wrapper& self, std::optional<SupplierVisitFlag> relations) -> std::vector<std::pair<Wrapper, std::string>> {
	auto item = self.Get();
	py_geodms::DetermineMetaInfoBeforeDataRequest(item.get());
	SuspendTrigger::FencedBlocker dataRequest("@geodms::suppliers");
	std::vector<std::pair<Wrapper, std::string>> result;
	for (const auto& supplier : TreeItem_GetDirectSuppliers(item.get(), relations.value_or(DirectSupplierRelations)))
		result.emplace_back(Wrapper(self.Owner(), const_cast<TreeItem*>(supplier.item.get())), supplier_kind_name(supplier));
	return result;
}

//----------------------------------------------------------------------
// == and hash() of the item objects (#1452): by the item of the engine that they refer to, whichever of the six classes
// they are of, because each call that returns an item makes a new object for it
//----------------------------------------------------------------------

template <typename... Others, typename Wrapper>
auto item_eq_any_of(const Wrapper& self, py::handle other) -> py::object
{
	bool isItem = false, isSame = false;
	auto compareAs = [&]<typename Other>(std::type_identity<Other>)
	{
		if (isItem || !py::isinstance<Other>(other))
			return;
		isItem = true;
		isSame = self.RefersToSameItem(other.cast<const Other&>());
	};
	(compareAs(std::type_identity<Others>{}), ...);
	if (!isItem)
		return py::reinterpret_borrow<py::object>(Py_NotImplemented); // Python then finds them unequal
	return py::bool_(isSame);
}

template <typename Wrapper>
auto item_eq(const Wrapper& self, py::handle other) -> py::object
{
	return item_eq_any_of<ConstTreeItem, MutableTreeItem, UnitItem, MutableUnitItem, DataItem, MutableDataItem>(self, other);
}

template <typename Wrapper>
auto item_hash(const Wrapper& self) -> std::size_t { return self.Hash(); }

//----------------------------------------------------------------------
// The Statistics and Value Info pages of a data item (#1356)
//----------------------------------------------------------------------

// A page that is not complete yet, because a supplier is still being calculated, is made again, as
// GeoDmsRun's @valueinfo does (DumpValueInfo in run/exe/src/MainRun.cpp), at most this many times.
constexpr UInt32 MAX_PAGE_ATTEMPTS = 1000;

void throw_if_failed(const AbstrDataItem* adi, CharPtr funcName)
{
	if (adi->WasFailed())
		throwErrorF(funcName, "{} failed: {}", adi->GetFullName().c_str(), treeitem_fail_reason_impl(adi).c_str());
}

std::string_view trimmed(std::string_view s)
{
	constexpr std::string_view blanks = " \t\r";
	auto first = s.find_first_not_of(blanks);
	if (first == std::string_view::npos)
		return {};
	return s.substr(first, s.find_last_not_of(blanks) - first + 1);
}

// The text of an attribute that the HTML writer escaped (OutStream_XmlBase_WriteAttrChar in
// rtc/dll/src/xml/XMLOut.cpp, with the five entities that rtc/dll/src/xml/XmlParser.cpp registers).
std::string html_attribute_unescape(CharPtr first, CharPtr last)
{
	static const std::pair<std::string_view, char> entities[] = {
		{ "&lt;", '<' }, { "&gt;", '>' }, { "&amp;", '&' }, { "&apos;", '\'' }, { "&quot;", '"' } };
	std::string result;
	result.reserve(last - first);
	while (first != last)
	{
		if (*first == '&')
		{
			std::string_view rest(first, last - first);
			auto entity = std::find_if(std::begin(entities), std::end(entities), [rest](const auto& e) { return rest.starts_with(e.first); });
			if (entity != std::end(entities))
			{
				result += entity->second;
				first += entity->first.size();
				continue;
			}
		}
		result += *first++;
	}
	return result;
}

// The rows of the Statistics page of the GUI and of GeoDmsRun's @statistics (NumericDataItem_GetStatistics
// in clc/dll/src/GetStatistics.cpp), as names and values: Count, Minimum, Maximum, Sum, Average, #Nulls and
// the like, with the names that the page gives them. The page writes each row twice: in a table, and in the
// text of a copy-to-clipboard link, 'clipboard:' followed by a line per row with a tab between name and
// value. The rows are read from the first such link, without its row 'Item name'; a second link below it
// counts the occurrences of each value.
template <typename Wrapper>
auto dataitem_statistics(const Wrapper& self) -> py::dict {
	auto adiHolder = self.Get();
	const AbstrDataItem* adi = adiHolder.get();
	SharedTreeItemInterestPtr ip(adi); // the page is made of an item that holds an interest
	py_geodms::UpdateAsDataRequest(adi, "@geodms::statistics");
	throw_if_failed(adi, "statistics");

	vos_buffer_type page;
	for (UInt32 attempt = 0; ; ++attempt)
	{
		SuspendTrigger::Resume();
		bool ready = NumericDataItem_GetStatistics(adi, page);
		SuspendTrigger::Resume(); // a page that did not complete leaves its suspension, on which ProcessMainThreadOpers asserts
		ProcessMainThreadOpers();
		if (ready)
			break;
		if (attempt == MAX_PAGE_ATTEMPTS)
			throwErrorF("statistics", "the statistics of {} did not complete after {} attempts", adi->GetFullName().c_str(), MAX_PAGE_ATTEMPTS);
	}
	throw_if_failed(adi, "statistics");

	std::string_view text(page.data(), page.size());
	constexpr std::string_view linkStart = "href=\"clipboard:";
	auto start = text.find(linkStart);
	if (start == std::string_view::npos)
		throwErrorF("statistics", "the statistics page of {} has no rows: {}", adi->GetFullName().c_str(), std::string(text.substr(0, 1000)).c_str());
	start += linkStart.size();
	auto end = text.find('"', start); // a quote inside the text is written as &quot;
	if (end == std::string_view::npos)
		end = text.size();
	std::string rows = html_attribute_unescape(text.data() + start, text.data() + end);

	py::dict result;
	std::string_view rest(rows);
	while (!rest.empty())
	{
		auto lineEnd = rest.find('\n');
		auto line = rest.substr(0, lineEnd);
		rest = (lineEnd == std::string_view::npos) ? std::string_view() : rest.substr(lineEnd + 1);
		auto tab = line.find('\t');
		if (tab == std::string_view::npos)
			continue;
		// trimmed: the row of the formal range of a values unit without a name of its own is 'Formal Range '
		std::string name(trimmed(line.substr(0, tab))), value(trimmed(line.substr(tab + 1)));
		if (name != "Item name")
			result[py::str(name)] = py::str(value);
	}
	return result;
}

// The Value Info page of one value of a data item, as HTML: the expression of the item, the items that it
// refers to and their values for that element, as the GUI shows it and GeoDmsRun's @valueinfo writes it.
template <typename Wrapper>
auto dataitem_value_info(const Wrapper& self, SizeT index) -> std::string {
	auto adiHolder = self.Get();
	const AbstrDataItem* adi = adiHolder.get();
	SharedTreeItemInterestPtr ip(adi);
	SizeT n = unit_prepared_count(adi->GetAbstrDomainUnit());
	if (index >= n)
		throw py::index_error(mgFormat2string("value_info: index {} lies outside the domain of {}, which has {} elements"
			, index, adi->GetFullName().c_str(), n));

	auto context = Explain::CreateContext();
	for (UInt32 attempt = 0; ; ++attempt)
	{
		VectorOutStreamBuff outStreamBuff;
		bool done;
		{
			OutStream_HTM xmlOut(&outStreamBuff, "html", nullptr); // closes its elements when it goes
			SuspendTrigger::Resume();
			done = Explain::AttrValueToXML(context.get(), adi, &xmlOut, index, "", true);
			SuspendTrigger::Resume(); // as in statistics: a page that did not complete leaves its suspension
			ProcessMainThreadOpers();
		}
		if (done)
			return as_std_string(outStreamBuff.AsString());
		if (attempt == MAX_PAGE_ATTEMPTS)
			throwErrorF("value_info", "the explanation of {}[{}] did not complete after {} attempts", adi->GetFullName().c_str(), index, MAX_PAGE_ATTEMPTS);
	}
}

PYBIND11_MODULE(geodms, m) {
	py_geodms::CheckBundledGdalIsActive();

	// Each method delivers the messages that it caused before it returns (#1403).
	const auto deliver = py::call_guard<py_geodms::MessageDeliveryGuard>();

	// Every kind of item can say why it failed and can be updated, a unit and a data item as well (#1404).
	const char* failReasonDoc = "Failure reason string, or empty when the item is valid";
	const char* updateMetaInfoDoc = "Determine the meta info of this item without calculating it, as the GUI does before it colours an item red; "
		"returns False when the item failed, whose reason is then given by fail_reason()";
	const char* updateDoc = "Calculate the data of this attribute, parameter or unit and of the suppliers it needs, evaluate the integrity checks and write what has a storage; for a container only the latter two. Returns False when the item failed, whose reason is then given by fail_reason(). When update() returns, the engine frees a result of more than 128 bytes again, unless hold() keeps it";

	const char* itemEqDoc = "True when the other object refers to the same item, also when it is of another class, such as the DataItem of a ConstTreeItem";

	// What an item is, and the Statistics and Value Info pages of a data item (#1356).
	const char* kindDoc = "The kind of this item, as GeoDmsRun's @list names it: container, unit, attribute, parameter, template or function";
	const char* getPropertyDoc = "The value of the property of this item with the given name, such as Descr, Label, StorageName or IntegrityCheck, as text; "
		"empty when it is not set; a KeyError for a name that is no property of this item";
	const char* sourceDescrDoc = "The storages that the value of this item is read from or written to, as the Source Description page lists them; "
		"mode 'configured', 'read_only', 'write_only' or 'all'";
	const char* suppliersDoc = "The items that this item refers to directly, as a list of (item, kind) tuples, without calculating this item; kind is 'domain', 'values', "
		"'calculation' (named in the calculation rule), 'explicit' (an ExplicitSupplier), 'integrity_check' (named in the IntegrityCheck) or, for an item "
		"that another property reads by starting with '=', the name of that property, such as 'storage_name' or 'sql_string'. "
		"An item with more than one kind of relation is given once for each; raises when the meta info of this item failed, "
		"and when a rule or property that starts with '=' cannot be evaluated. "
		"relations, a member of SupplierVisitFlag or a combination of members with |, limits the search to those relations; None is all of them";
	const char* valueTypeDoc = "The value type of this unit as a configuration writes it, such as 'uint32' or 'fpoint'";
	const char* statisticsDoc = "Calculate this data item and return its statistics as a dict of names and values, both text, as the Statistics page shows them: "
		"Count, Minimum, Maximum, Sum, Average, #Nulls and the like; raises when the item fails";
	const char* valueInfoDoc = "The Value Info page of the value with the given index, as HTML: the expression of this item and the values it was calculated from";
	const char* takeMessagesDoc = "The warnings and errors that the engine reported since the previous call, oldest first, as (severity, text) tuples, and forgets them; "
		"the severity is 'C' (a deprecation), 'W' (a warning), 'E' (an error), 'F' (a fatal error) or 'D' (an error that the GUI shows in a dialog)";

	// A held result (#1356).
	const char* holdDoc = "Calculate this attribute, parameter or unit and keep its result until the returned DataHandle is released, "
		"so that later reads of it, and calculations from it, use it instead of calculating it again; "
		"with calculate=False the result is kept from its first calculation on. Raises when the item fails";

	// The memory that the engine keeps for reuse after a calculation (#1356).
	const char* releaseFreeMemoryDoc = "Hand back to the operating system the memory that the engine keeps after a calculation for reuse by the next one, "
		"and return how many bytes that was: the freed tile buffers from 8 KB to 1 MB, which otherwise stay with the process until it ends. "
		"Results that a DataHandle holds stay; the next calculation takes the memory it needs from the operating system again";

	m.doc() = "Python bindings for the GeoDMS Data & Model Server: read/query a configuration, "
	          "set parameter values, build an in-memory configuration without a model script, "
	          "and query results via Primary Data Access.";

	// Close the open configuration and end the task group before the interpreter releases what is left (#1370).
	py::module_::import("atexit").attr("register")(py::cpp_function(&py_geodms::ShutDown));

	// meta data
	m.def("version", DMS_GetVersion, "GeoDMS version string", deliver);
	m.def("take_messages", &py_geodms::take_messages, takeMessagesDoc, deliver);
	m.def("release_free_memory", &ReleaseFreeStackMemory, releaseFreeMemoryDoc, deliver);

	// value composition of an attribute / values unit
	py::enum_<ValueComposition>(m, "ValueComposition")
		.value("Single", ValueComposition::Single)
		.value("Polygon", ValueComposition::Polygon)
		.value("Sequence", ValueComposition::Sequence)
		.value("MultiPoint", ValueComposition::MultiPoint)
		;

	// the relations that suppliers() looks up (#1452), the bits of the engine's SupplierVisitFlag that are a direct relation;
	// an enum.Flag of Python, which combines them with |
	py::native_enum<SupplierVisitFlag>(m, "SupplierVisitFlag", "enum.Flag", "The relations that suppliers() looks up, to be combined with |")
		.value("Domain", SupplierVisitFlag::Domain, "the domain unit")
		.value("Values", SupplierVisitFlag::Values, "the values unit")
		.value("DomainValues", SupplierVisitFlag::DomainValues, "the domain unit and the values unit")
		.value("NamedSuppliers", SupplierVisitFlag::NamedSuppliers, "the items that the calculation rule names; of a rule that starts with '=', the rule that it results in")
		.value("ImplSuppliers", SupplierVisitFlag::ImplSuppliers, "the items that a calculation rule or a property such as StorageName reads when it starts with '=', which evaluates it once more; "
			"those of the IntegrityCheck with Checker, and those of ExplicitSuppliers with ExplicitSuppliers")
		.value("ExplicitSuppliers", SupplierVisitFlag::ExplicitSuppliers, "the ExplicitSuppliers")
		.value("Checker", SupplierVisitFlag::Checker, "the items that the IntegrityCheck names")
		.finalize();

	// the value type of a unit, as an enumeration (no type-system structure is exposed)
	py::enum_<ValueClassID>(m, "ValueTypeId")
		.value("UInt32", ValueClassID::VT_UInt32)
		.value("Int32", ValueClassID::VT_Int32)
		.value("UInt16", ValueClassID::VT_UInt16)
		.value("Int16", ValueClassID::VT_Int16)
		.value("UInt8", ValueClassID::VT_UInt8)
		.value("Int8", ValueClassID::VT_Int8)
		.value("UInt64", ValueClassID::VT_UInt64)
		.value("Int64", ValueClassID::VT_Int64)
		.value("Float64", ValueClassID::VT_Float64)
		.value("Float32", ValueClassID::VT_Float32)
		.value("Bool", ValueClassID::VT_Bool)
		.value("UInt4", ValueClassID::VT_UInt4)
		.value("SPoint", ValueClassID::VT_SPoint)
		.value("WPoint", ValueClassID::VT_WPoint)
		.value("IPoint", ValueClassID::VT_IPoint)
		.value("UPoint", ValueClassID::VT_UPoint)
		.value("FPoint", ValueClassID::VT_FPoint)
		.value("DPoint", ValueClassID::VT_DPoint)
		.value("String", ValueClassID::VT_SharedStr)
		.value("Void", ValueClassID::VT_Void)
		.value("Unknown", ValueClassID::VT_Unknown)
		;

	// engine: held by a shared_ptr, because every Config and item holds it as well (#1370)
	py::class_<py_geodms::Engine, std::shared_ptr<py_geodms::Engine>>(m, "Engine")
		.def(py::init(), deliver)
		.def("load_config", &py_geodms::Engine::load_config,
			"Load a configuration from a .dms file and return its Config. An earlier configuration that only "
			"loose items still hold is closed first; one whose Config still exists must be closed with close() first", deliver)
		.def("create_config_root", &py_geodms::Engine::create_config_root,
			"Create an empty in-memory configuration with the given root name; one configuration at a time, as load_config", deliver)
		.def("default_unit", &py_geodms::Engine::default_unit, "Return the shared default unit for a basic value type name (e.g. 'float64')", deliver)
		.def("void_unit", &py_geodms::Engine::void_unit, "Return the Void unit, used as the domain of parameters", deliver)
		;

	// config
	py::class_<py_geodms::Config>(m, "Config")
		.def("root", &py_geodms::Config::get_root, "Return the mutable root container of the configuration", deliver)
		.def("const_root", &py_geodms::Config::get_root_non_mutable, "Return the read-only root container of the configuration", deliver)
		.def("close", &py_geodms::Config::close,
			"Close the configuration: end its session and release its items, whose methods raise from then on. "
			"Closing a closed configuration does nothing", deliver)
		.def("__enter__", [](py::object self) -> py::object { self.cast<py_geodms::Config&>().CheckOpen(); return self; }, deliver)
		.def("__exit__", [](py_geodms::Config& self, py::args) -> bool { self.close(); return false; },
			"Close the configuration at the end of a with-block", deliver)
		;

	// a held result, which hold() returns (#1356)
	py::class_<py_geodms::DataHandle>(m, "DataHandle",
		"A held result: keeps the result of an item of a loaded configuration calculated from hold() until release(), "
		"the end of its with-block or the close of the configuration")
		.def("item", &py_geodms::DataHandle::Item, "The held item, read-only; raises once the handle is released", deliver)
		.def("full_name", &py_geodms::DataHandle::FullName, "The path of the held item", deliver)
		.def("is_held", &py_geodms::DataHandle::IsHeld, "False once the handle is released or its configuration closed", deliver)
		.def("state", &py_geodms::DataHandle::State,
			"'current' when the result is calculated and valid for the configuration as it is now; 'stale' when something it depends on "
			"changed after the handle calculated it, so that the next read or refresh() calculates it again; 'not calculated' after "
			"hold(calculate=False) until something reads it; 'failed'; or 'released'", deliver)
		.def("is_current", &py_geodms::DataHandle::IsCurrent, "True when state() is 'current'", deliver)
		.def("refresh", &py_geodms::DataHandle::Refresh,
			"Calculate the result again when it is not current, and return True when it did; raises when the item fails or the handle is released", deliver)
		.def("release", &py_geodms::DataHandle::Release,
			"Release the result, which the engine may then free; releasing a released handle does nothing", deliver)
		.def("release_reason", &py_geodms::DataHandle::ReleaseReason, "Why the handle is no longer held; empty while it is held", deliver)
		.def("interest_count", &py_geodms::DataHandle::InterestCount,
			"The interests that the engine has in the held item: one for each handle and each read that holds it now, "
			"and those of the engine itself, such as of an item calculated from it; 0 once the handle is released", deliver)
		.def("__enter__", [](py::object self) { return self; }, deliver)
		.def("__exit__", [](py_geodms::DataHandle& self, py::args) -> bool { self.Release(); return false; },
			"Release the result at the end of a with-block", deliver)
		;

	// non-mutable treeitem
	py::class_<ConstTreeItem>(m, "ConstTreeItem")
		.def("is_null", &ConstTreeItem::IsNull, deliver)
		.def("__eq__", &item_eq<ConstTreeItem>, itemEqDoc, py::arg("other"))
		.def("__hash__", &item_hash<ConstTreeItem>)
		.def("find", &treeitem_find_const, "Find a sub-item by relative or absolute path", deliver)
		.def("name", &treeitem_name<ConstTreeItem>, deliver)
		.def("full_name", &treeitem_fullname<ConstTreeItem>, deliver)
		.def("expr", &treeitem_expr<ConstTreeItem>, deliver)
		.def("descr", &treeitem_descr_const, deliver)
		.def("first_subitem", &treeitem_GetFirstSubItem, deliver)
		.def("next", &treeitem_GetNextItem, deliver)
		.def("sub_items", &treeitem_subitems_const, "Return a list of all direct sub-items", deliver)
		.def("parent", &treeitem_parent_const, deliver)
		.def("fail_reason", &treeitem_fail_reason<ConstTreeItem>, failReasonDoc, deliver)
		.def("update_metainfo", &treeitem_update_metainfo<ConstTreeItem>, updateMetaInfoDoc, deliver)
		.def("in_template", &treeitem_in_template<ConstTreeItem>,
			"True for a template and for every item inside one; such a body is inert and is not meant to be updated", deliver)
		.def("is_template", &treeitem_is_template<ConstTreeItem>,
			"True for the template item itself", deliver)
		.def("update", &treeitem_update<ConstTreeItem>, updateDoc, deliver)
		.def("hold", &treeitem_hold<ConstTreeItem>, holdDoc, py::arg("calculate") = true, deliver)
		.def("isDataItem", &treeitem_is_data_item<ConstTreeItem>, deliver)
		.def("asDataItem", &treeitem_AsDataItem_const, deliver)
		.def("isUnitItem", &treeitem_is_unit_item<ConstTreeItem>, deliver)
		.def("asUnitItem", &treeitem_AsUnit_const, deliver)
		.def("kind", &treeitem_kind<ConstTreeItem>, kindDoc, deliver)
		.def("get_property", &treeitem_get_property<ConstTreeItem>, getPropertyDoc, py::arg("name"), deliver)
		.def("source_descr", &treeitem_source_descr<ConstTreeItem>, sourceDescrDoc, py::arg("mode") = "all", deliver)
		.def("suppliers", &treeitem_suppliers<ConstTreeItem>, suppliersDoc, py::arg("relations") = py::none(), deliver)
		;

	// mutable treeitem
	py::class_<MutableTreeItem>(m, "MutableTreeItem")
		.def("is_null", &MutableTreeItem::IsNull, deliver)
		.def("__eq__", &item_eq<MutableTreeItem>, itemEqDoc, py::arg("other"))
		.def("__hash__", &item_hash<MutableTreeItem>)
		.def("find", &treeitem_find_mutable, "Find a sub-item by relative or absolute path", deliver)
		.def("name", &treeitem_name<MutableTreeItem>, deliver)
		.def("full_name", &treeitem_fullname<MutableTreeItem>, deliver)
		.def("expr", &treeitem_expr<MutableTreeItem>, deliver)
		.def("asConst", &MutableTreeItem::asConst, deliver)
		.def("sub_items", &treeitem_subitems_mutable, "Return a list of all direct sub-items", deliver)
		.def("parent", &treeitem_parent_mutable, deliver)
		.def("fail_reason", &treeitem_fail_reason<MutableTreeItem>, failReasonDoc, deliver)
		.def("update_metainfo", &treeitem_update_metainfo<MutableTreeItem>, updateMetaInfoDoc, deliver)
		.def("in_template", &treeitem_in_template<MutableTreeItem>,
			"True for a template and for every item inside one", deliver)
		.def("is_template", &treeitem_is_template<MutableTreeItem>,
			"True for the template item itself", deliver)
		.def("update", &treeitem_update<MutableTreeItem>, updateDoc, deliver)
		.def("hold", &treeitem_hold<MutableTreeItem>, holdDoc, py::arg("calculate") = true, deliver)
		.def("set_expr", [](const MutableTreeItem& self, const std::string& str) { self.Get()->SetExpr(SharedStr(str)); }, "Set the calculation expression of this item", deliver)
		.def("set_descr", [](const MutableTreeItem& self, const std::string& str) { self.Get()->SetDescr(SharedStr(str)); }, "Set the description property of this item", deliver)
		// configuration building
		.def("add_container", &treeitem_add_container, "Create and return a new sub-container with the given name", deliver)
		.def("create_unit", &treeitem_create_unit, "Create a named unit of the given basic value type (e.g. 'uint32', 'spoint')", deliver)
		.def("add_data_item", &treeitem_add_data_item,
			py::arg("name"), py::arg("domain"), py::arg("values"), py::arg("vc") = ValueComposition::Single,
			"Create an attribute with the given domain unit, values unit and value composition", deliver)
		.def("add_attribute", &treeitem_add_attribute,
			py::arg("name"), py::arg("domain"), py::arg("values_value_type"),
			"Create an attribute over the given domain whose values unit is the default unit of a basic value type", deliver)
		.def("add_param", &treeitem_add_param,
			py::arg("name"), py::arg("values_value_type"),
			"Create a parameter (Void domain) whose values unit is the default unit of a basic value type", deliver)
		.def("set_storage_manager", &treeitem_set_storage_manager,
			py::arg("storage_name"), py::arg("storage_type"), py::arg("read_only") = true,
			"Attach a storage manager (e.g. type 'gdal.vect', 'gdal.grid') to this item", deliver)
		.def("disable_storage", [](const MutableTreeItem& self) { self.Get()->DisableStorage(); }, "Force in-memory / calculator-only operation", deliver)
		.def("isDataItem", &treeitem_is_data_item<MutableTreeItem>, deliver)
		.def("asDataItem", &treeitem_AsDataItem_mutable, deliver)
		.def("isUnitItem", &treeitem_is_unit_item<MutableTreeItem>, deliver)
		.def("asUnitItem", &treeitem_AsUnit_mutable, deliver)
		.def("kind", &treeitem_kind<MutableTreeItem>, kindDoc, deliver)
		.def("get_property", &treeitem_get_property<MutableTreeItem>, getPropertyDoc, py::arg("name"), deliver)
		.def("source_descr", &treeitem_source_descr<MutableTreeItem>, sourceDescrDoc, py::arg("mode") = "all", deliver)
		.def("suppliers", &treeitem_suppliers<MutableTreeItem>, suppliersDoc, py::arg("relations") = py::none(), deliver)
		;

	// const unit
	py::class_<UnitItem>(m, "UnitItem")
		.def("is_null", &UnitItem::IsNull, deliver)
		.def("__eq__", &item_eq<UnitItem>, itemEqDoc, py::arg("other"))
		.def("__hash__", &item_hash<UnitItem>)
		.def("name", &treeitem_name<UnitItem>, deliver)
		.def("full_name", &treeitem_fullname<UnitItem>, deliver)
		.def("value_type_id", &unit_value_type_id<UnitItem>, "The value type of this unit, as a ValueTypeId enumeration value", deliver)
		.def("count", &unit_count<UnitItem>, "Number of elements (entity count) of this domain unit", deliver)
		.def("get_range", &unit_get_range<UnitItem>, deliver)
		.def("fail_reason", &treeitem_fail_reason<UnitItem>, failReasonDoc, deliver)
		.def("update_metainfo", &treeitem_update_metainfo<UnitItem>, updateMetaInfoDoc, deliver)
		.def("update", &treeitem_update<UnitItem>, updateDoc, deliver)
		.def("hold", &treeitem_hold<UnitItem>, holdDoc, py::arg("calculate") = true, deliver)
		.def("value_type", &unit_value_type<UnitItem>, valueTypeDoc, deliver)
		;

	// mutable unit
	py::class_<MutableUnitItem>(m, "MutableUnitItem")
		.def("is_null", &MutableUnitItem::IsNull, deliver)
		.def("__eq__", &item_eq<MutableUnitItem>, itemEqDoc, py::arg("other"))
		.def("__hash__", &item_hash<MutableUnitItem>)
		.def("name", &treeitem_name<MutableUnitItem>, deliver)
		.def("full_name", &treeitem_fullname<MutableUnitItem>, deliver)
		.def("value_type_id", &unit_value_type_id<MutableUnitItem>, "The value type of this unit, as a ValueTypeId enumeration value", deliver)
		.def("asConst", &MutableUnitItem::asConst, deliver)
		.def("count", &unit_count<MutableUnitItem>, deliver)
		.def("set_expr", [](const MutableUnitItem& self, const std::string& str) { self.Get()->SetExpr(SharedStr(str)); }, "Define this (domain) unit by an expression, e.g. 'range(uint32, 0, n)'", deliver)
		.def("set_count", &unit_set_count, "Set the entity count of an ordinal domain unit, giving it the range [0, count) as nrofrows does", deliver)
		.def("set_range", &unit_set_range, "Set the numeric range [begin, end) of this unit, as the range property does", deliver)
		.def("get_range", &unit_get_range<MutableUnitItem>, deliver)
		.def("fail_reason", &treeitem_fail_reason<MutableUnitItem>, failReasonDoc, deliver)
		.def("update_metainfo", &treeitem_update_metainfo<MutableUnitItem>, updateMetaInfoDoc, deliver)
		.def("update", &treeitem_update<MutableUnitItem>, updateDoc, deliver)
		.def("hold", &treeitem_hold<MutableUnitItem>, holdDoc, py::arg("calculate") = true, deliver)
		.def("value_type", &unit_value_type<MutableUnitItem>, valueTypeDoc, deliver)
		;

	py::implicitly_convertible<MutableUnitItem, UnitItem>();

	// const data item
	py::class_<DataItem>(m, "DataItem")
		.def("is_null", &DataItem::IsNull, deliver)
		.def("__eq__", &item_eq<DataItem>, itemEqDoc, py::arg("other"))
		.def("__hash__", &item_hash<DataItem>)
		.def("name", &treeitem_name<DataItem>, deliver)
		.def("full_name", &treeitem_fullname<DataItem>, deliver)
		.def("domain_unit", &DataItem::GetAbstrDomainUnit, deliver)
		.def("values_unit", &DataItem::GetAbstrValuesUnit, deliver)
		.def("value_composition", &dataitem_value_composition<DataItem>, deliver)
		.def("size", &dataitem_size<DataItem>, "Number of values (= domain unit count)", deliver)
		.def("update", &treeitem_update<DataItem>, updateDoc, deliver)
		.def("hold", &treeitem_hold<DataItem>, holdDoc, py::arg("calculate") = true, deliver)
		.def("fail_reason", &treeitem_fail_reason<DataItem>, failReasonDoc, deliver)
		.def("update_metainfo", &treeitem_update_metainfo<DataItem>, updateMetaInfoDoc, deliver)
		// Primary Data Access (scalar)
		.def("get_value_as_float", &dataitem_get_value_as_float<DataItem>, "Read value i of this attribute as a float", deliver)
		.def("get_value_as_int", &dataitem_get_value_as_int<DataItem>, "Read value i of this attribute as an int", deliver)
		.def("get_value_as_str", &dataitem_get_value_as_str<DataItem>, "Read value i of this attribute as text, for any value type", deliver)
		.def("LockAndGetStringValue", &dataitem_get_value_as_str<DataItem>, deliver) // backward-compatible alias
		// Primary Data Access (bulk)
		.def("get_values_as_float_list", &dataitem_get_values_as_float_list<DataItem>, "Read all values of this attribute as a list of floats", deliver)
		.def("get_values_as_int_list", &dataitem_get_values_as_int_list<DataItem>, "Read all values of this attribute as a list of ints", deliver)
		.def("statistics", &dataitem_statistics<DataItem>, statisticsDoc, deliver)
		.def("value_info", &dataitem_value_info<DataItem>, valueInfoDoc, py::arg("index"), deliver)
		;

	// mutable data item
	py::class_<MutableDataItem>(m, "MutableDataItem")
		.def("is_null", &MutableDataItem::IsNull, deliver)
		.def("__eq__", &item_eq<MutableDataItem>, itemEqDoc, py::arg("other"))
		.def("__hash__", &item_hash<MutableDataItem>)
		.def("name", &treeitem_name<MutableDataItem>, deliver)
		.def("full_name", &treeitem_fullname<MutableDataItem>, deliver)
		.def("asDataItem", &MutableDataItem::asDataItem, "Return a read-only view of this data item", deliver)
		.def("domain_unit", &dataitem_domain_unit<MutableDataItem>, deliver)
		.def("values_unit", &dataitem_values_unit<MutableDataItem>, deliver)
		.def("value_composition", &dataitem_value_composition<MutableDataItem>, deliver)
		.def("size", &dataitem_size<MutableDataItem>, deliver)
		.def("update", &treeitem_update<MutableDataItem>, updateDoc, deliver)
		.def("hold", &treeitem_hold<MutableDataItem>, holdDoc, py::arg("calculate") = true, deliver)
		.def("fail_reason", &treeitem_fail_reason<MutableDataItem>, failReasonDoc, deliver)
		.def("update_metainfo", &treeitem_update_metainfo<MutableDataItem>, updateMetaInfoDoc, deliver)
		.def("set_expr", [](const MutableDataItem& self, const std::string& str) { self.Get()->SetExpr(SharedStr(str)); }, "Set the calculation expression of this data item", deliver)
		// Primary Data Access, the same readers as a DataItem has (#1372)
		.def("get_value_as_float", &dataitem_get_value_as_float<MutableDataItem>, "Read value i of this attribute as a float", deliver)
		.def("get_value_as_int", &dataitem_get_value_as_int<MutableDataItem>, "Read value i of this attribute as an int", deliver)
		.def("get_value_as_str", &dataitem_get_value_as_str<MutableDataItem>, "Read value i of this attribute as text, for any value type", deliver)
		.def("get_values_as_float_list", &dataitem_get_values_as_float_list<MutableDataItem>, "Read all values of this attribute as a list of floats", deliver)
		.def("get_values_as_int_list", &dataitem_get_values_as_int_list<MutableDataItem>, "Read all values of this attribute as a list of ints", deliver)
		.def("statistics", &dataitem_statistics<MutableDataItem>, statisticsDoc, deliver)
		.def("value_info", &dataitem_value_info<MutableDataItem>, valueInfoDoc, py::arg("index"), deliver)
		// Primary Data Modification (bulk; fresh in-memory allocation via write_only_all)
		.def("set_values_from_float_list", &dataitem_set_values_from_float_list, "Write all values of this attribute from a list of floats", deliver)
		.def("set_values_from_int_list", &dataitem_set_values_from_int_list, "Write all values of this attribute from a list of ints", deliver)
		// Parameter (Void domain) convenience accessors
		.def("set_param_float", &param_set_float, "Set the value of a parameter of an integer, float or bit value type", deliver)
		.def("set_param_int", &param_set_int, "Set the value of a parameter of an integer, float or bit value type", deliver)
		.def("set_param_str", &param_set_str, "Set the value of a parameter of value type string", deliver)
		.def("get_param_float", [](const MutableDataItem& self) -> Float64 { return dataitem_get_value_as_float(self, 0); }, "Read the value of a numeric parameter", deliver)
		;
}
