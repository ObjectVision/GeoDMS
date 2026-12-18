// Copyright (C) 1998-2024 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#include "ClcPCH.h"

#if defined(CC_PRAGMAHDRSTOP)
#pragma hdrstop
#endif

#include "mci/CompositeCast.h"
#include "ser/AsString.h"
#include "ser/FormattedStream.h"
#include "ser/BaseStreamBuff.h"
#include "vt/CharPtrRange.h"
#include "vt/CheckedCalc.h"

#include "RtcTypeLists.h"

#include "ParallelTiles.h"
#include "UnitClass.h"
#include "UnitProcessor.h"
#include "Parallel.h"
#include "TileFunctorImpl.h"
#include "stg/AbstrStorageManager.h"

#include "AttrBinStruct.h"
#include "DataItemClass.h"
#include "Operator.h"
#include "OperSignature.h"
#include "OperUnit.h"
#include "UnitCreators.h"

// *****************************************************************************
//			VariadicAttrFunc operators
// *****************************************************************************

enum class MinMaxOperType {
	Minimum,
	Maximum
};

template <typename ArgValue>
auto // typename sequence_traits<ArgValue>::container_type
GetTileAsContainer(const AbstrDataItem* arg, tile_id t, SizeT n)
{
	auto argData = const_array_cast<ArgValue>(arg);
	if (arg->HasVoidDomainGuarantee()) // consider the parameter as a const value for all domain elements
	{
		auto tileData = argData->GetTile(0);
		ArgValue v = tileData[0];
		return typename sequence_traits<ArgValue>::container_type(n, v MG_DEBUG_ALLOCATOR_SRC("GetTileAsContainer"));
	}
	auto tileData = argData->GetTile(t);
	return typename sequence_traits<ArgValue>::container_type{ tileData.begin(), tileData.end() MG_DEBUG_ALLOCATOR_SRC("GetTileAsContainer") };
}

enum class null_policy {
	simple,
	fast,
	certain,
	known
};

template <typename ResValue, typename ArgValue, null_policy NP, bool IsArgIndex>
void InitializeResTile(auto& valueSoFarContainer, auto& valueSoFar, typename sequence_traits<ResValue>::seq_t resTile, const AbstrDataItem* arg1, tile_id t, tile_id n)
{
	DataReadLock lock(arg1);
	if constexpr (IsArgIndex)
	{
		valueSoFarContainer = GetTileAsContainer<ArgValue>(arg1, t, n);
		valueSoFar = typename sequence_traits<ArgValue>::seq_t(begin_ptr(valueSoFarContainer), end_ptr(valueSoFarContainer));

		// The following code will undefine zero-initialized indices that would refer to null values
		if constexpr (NP == null_policy::known || NP == null_policy::certain)
		{
			for (auto i = valueSoFarContainer.begin(), b = i, e = valueSoFarContainer.end(); i != e; ++i)
				if (!IsDefined(*i))
					MakeUndefined(resTile[i - b]);
		}
	}
	else
	{
		auto arg1Data = const_array_cast<ArgValue>(arg1);
		if (arg1->HasVoidDomainGuarantee()) // consider the parameter as a const value for all domain elements
		{
			auto argValues = arg1Data->GetTile(0);
			ArgValue argValue = argValues[0];
			fast_fill(resTile.begin(), resTile.end(), argValue);
		}
		else
		{
			auto argValues = arg1Data->GetTile(t);
			assert(argValues.size() == resTile.size());
			fast_copy_no_alias(argValues.begin(), argValues.end(), resTile.begin());
		}
		valueSoFar = resTile; // write directly to resTile;
	}
}

template <typename ResIndex, typename ArgValue, MinMaxOperType OperType, null_policy NP, bool IsArgIndex>
struct ArgMinMaxOper : UnaryOperator
{
	using ResValue = std::conditional_t<IsArgIndex, ResIndex, ArgValue>;

	ArgMinMaxOper(AbstrOperGroup& gr)
		: UnaryOperator(&gr, DataArray<ResValue>::GetStaticClass(), DataArray<ArgValue>::GetStaticClass())
	{}

	// mirrors CreateResult below: any number of attributes over one shared domain
	// (void broadcasts) with one shared values class; min_elem/max_elem return that
	// class, the argmin family returns its index class (per-member tuples carry it)
	bool DescribeSignature(AbstrSignatureBuilder& sb) const override
	{
		sig_var D = sb.UnitVar("D"), V = sb.UnitVar("V"), R = sb.UnitVar("R");
		sb.MemberValueClass(V, DataArray<ArgValue>::GetStaticClass()->GetValuesType());
		sb.MemberValueClass(R, DataArray<ResValue>::GetStaticClass()->GetValuesType());
		sb.ArgAttr(0, V, D, ValueComposition::Single);
		sb.RepeatArgs(1, V, D, ValueComposition::Single);
		sb.ResultAttr(R, D, ValueComposition::Single);
		return true;
	}

	// Override Operator
	bool CreateResult(TreeItemDualRef& resultHolder, const ArgSeqType& args, bool mustCalc) const override
	{
		dms_assert(args.size() >= 1);

		if (!resultHolder)
		{
			const AbstrDataItem* arg1A = AsDataItem(args[0]);
			const AbstrUnit* e1 = arg1A->GetAbstrDomainUnit();
			const AbstrUnit* v1 = arg1A->GetAbstrValuesUnit();

			for (arg_index i = 1; i != args.size(); ++i)
			{
				if (!IsDataItem(args[i]))
					GetGroup()->throwOperErrorF("argument {} is not an attribute", i);

				auto argA = AsDataItem(args[i]);
				auto e = argA->GetAbstrDomainUnit();
				auto v = argA->GetAbstrValuesUnit();
				if (e1->GetValueType() == ValueWrap<Void>::GetStaticClass())
					e1 = e;
				e1->UnifyDomain(e, "e1", "Domain of a subsequent attribute", UnifyMode(UM_Throw | UM_AllowVoidRight));
				v1->UnifyValues(v, "v1", "Values of a subsequent attribute ", UnifyMode(UM_Throw | UM_AllowDefault));
				if (v1->IsDefaultUnit())
					v1 = v;
			}
			if (IsArgIndex)
				v1 = Unit<ResValue>::GetStaticClass()->CreateDefault();
			resultHolder = CreateCacheDataItem(e1, v1, ValueComposition::Single);
		}
		if (mustCalc)
		{
			auto res = AsDataItem(resultHolder.GetNew());
			auto e1 = res->GetAbstrDomainUnit();

			DataWriteLock resLock(res, IsArgIndex ? dms_rw_mode::write_only_mustzero : dms_rw_mode::write_only_all);

			parallel_tileloop(e1->GetNrTiles(),
				[=, &resLock](tile_id t)
				{
					auto n = e1->GetTileSize(t);
					auto arg1 = AsDataItem(args[0]);

					auto valueSoFarContainer = typename sequence_traits<ArgValue>::container_type();
					auto valueSoFar = typename sequence_traits<ArgValue>::seq_t();

					auto resTile = mutable_array_cast<ResValue>(resLock)->GetWritableTile(t, IsArgIndex ? dms_rw_mode::write_only_mustzero : dms_rw_mode::write_only_all);
					InitializeResTile<ResValue, ArgValue, NP, IsArgIndex>(valueSoFarContainer, valueSoFar, resTile.get_view(), arg1, t, n);
					assert(resTile.size() == n);

					for (arg_index j = 1; j != args.size(); ++j)
					{
						auto argAttr = AsDataItem(args[j]);
						bool isParameter = argAttr->HasVoidDomainGuarantee();
						auto argData = const_array_cast<ArgValue>(argAttr);
						auto argTile = argData->GetTile(isParameter ? 0 : t);
						ArgValue argValue = ArgValue();
						if (isParameter)
							argValue = argTile[0];
						for (SizeT i = 0; i != n; ++i)
						{
							if (!isParameter)
								argValue = argTile[i];
							if constexpr (NP != null_policy::fast)
							{
								if (!IsDefined(argValue))
								{
									if constexpr (NP == null_policy::certain)
									{
										valueSoFar[i] = UNDEFINED_VALUE(ArgValue);
										if constexpr (IsArgIndex)
											resTile[i] = UNDEFINED_VALUE(ResIndex);
									}
									continue;
								}
							}
							bool argAndValueSoFarComparable = true;
							if constexpr (NP != null_policy::fast)
								if (!IsDefined(valueSoFar[i]))
								{
									if constexpr (NP == null_policy::certain)
										continue;
									argAndValueSoFarComparable = false;
								}
							if (argAndValueSoFarComparable)
							{
								if constexpr (OperType == MinMaxOperType::Maximum)
								{
									if (argValue <= valueSoFar[i])
										continue;
								}
								else
								{
									if (argValue >= valueSoFar[i])
										continue;
								}
							}
							valueSoFar[i] = argValue;
							if constexpr (IsArgIndex)
								resTile[i] = j;
						}
					}
				}
			);
			resLock.Commit();
		}
		return true;
	}
};

// *****************************************************************************
//			concat and concat_table (#1321)
// *****************************************************************************

// concat(a1, .., an) writes the pieces of each element one after the other into one text per element:
// a string as it is, a value of another scalar type or a point as string() writes it, and a null as
// nothing, so that the result is never null. A piece with a void domain (a literal or a parameter) is
// formatted once and repeats for every element. concat_table(a1, .., an, sep) gives the text that
// asList(concat(a1, .., an), sep) gives, without the column of rows in between; RewriteExpr.lsp turns
// that asList into concat_table_sep_first(sep, a1, .., an), which is concat_table with its separator first.
// Both read each tile of each argument once, with the tiles of all arguments for the same rows together.
// A tiled concat computes a tile when it is asked for (a LazyTileFunctor), so that a consumer that goes
// through the tiles in order can let each one go before the next is made. concat_table takes the tiles
// in order, as many at a time as there are threads, so that only those tiles of the arguments are needed
// at the same time; a single tile is split into blocks of rows that are formatted in parallel.

namespace concat_impl
{
	// the number of rows that one task formats when a tile is split
	constexpr SizeT c_BlockSize = 4096;

	// appends to a buffer of the block; Rtc exports only the constructor of ExternalVectorOutStreamBuff
	struct AppendStreamBuff final : OutStreamBuff
	{
		vos_buffer_type& m_Data;

		AppendStreamBuff(vos_buffer_type& data) : m_Data(data) {}

		void WriteBytes(CBytePtr data, streamsize_t size) override { m_Data.insert(m_Data.end(), data, data + size); }
		streamsize_t CurrPos() const override { return m_Data.size(); }
		bool AtEnd() const override { return false; }
	};

	struct AbstrPiece
	{
		virtual ~AbstrPiece() = default;
		virtual void Write(FormattedOutStream& fout, SizeT i) const = 0;
	};

	// formats a value as string(value) does: AsString in AsString.h, with FormattingFlags::None
	template <typename V>
	struct TilePiece : AbstrPiece
	{
		using tile_type = decltype(std::declval<const DataArray<V>&>().GetTile(tile_id()));
		tile_type m_Tile;

		TilePiece(tile_type&& tile) : m_Tile(std::move(tile)) {}

		void Write(FormattedOutStream& fout, SizeT i) const override
		{
			decltype(auto) v = m_Tile[i];
			using ref_type = std::remove_cvref_t<decltype(v)>;
			if constexpr (std::is_same_v<V, SharedStr>)
			{
				if (v.IsDefined())
					fout.Buffer().WriteBytes(v.begin(), v.size());
			}
			else if constexpr (is_bit_reference_v<ref_type>)
				fout << v.value(); // a bit value is never null
			else if (IsDefined(v))
				fout << v;
		}
	};

	// a piece with a void domain, formatted once
	struct ConstPiece : AbstrPiece
	{
		vos_buffer_type m_Text;

		void Write(FormattedOutStream& fout, SizeT) const override
		{
			if (!m_Text.empty())
				fout.Buffer().WriteBytes(begin_ptr(m_Text), m_Text.size());
		}
	};

	using piece_ptr = std::shared_ptr<const AbstrPiece>;
	using pieces_t  = std::vector<piece_ptr>;

	// the data of an argument, kept for as long as a tile of the result can be asked for
	struct AbstrPieceSource
	{
		virtual ~AbstrPieceSource() = default;
		virtual piece_ptr GetPiece(tile_id t) const = 0;
	};

	template <typename V>
	struct TilePieceSource : AbstrPieceSource
	{
		using data_ptr = decltype(MakeSharedFromBorrowedObjectPtr(std::declval<const DataArray<V>*>()));
		data_ptr m_Data;

		TilePieceSource(data_ptr&& data) : m_Data(std::move(data)) {}

		piece_ptr GetPiece(tile_id t) const override { return std::make_shared<TilePiece<V>>(m_Data->GetTile(t)); }
	};

	struct ConstPieceSource : AbstrPieceSource
	{
		std::shared_ptr<const ConstPiece> m_Piece;

		ConstPieceSource(std::shared_ptr<const ConstPiece>&& piece) : m_Piece(std::move(piece)) {}

		piece_ptr GetPiece(tile_id) const override { return m_Piece; }
	};

	using sources_t = std::vector<std::unique_ptr<const AbstrPieceSource>>;

	bool IsFormattable(const AbstrDataItem* adi)
	{
		if (adi->GetValueComposition() != ValueComposition::Single)
			return false;
		auto vc = adi->GetAbstrValuesUnit()->GetValueType();
		return vc->IsNumericOrBool() || vc == ValueWrap<SharedStr>::GetStaticClass() || (vc->GetNrDims() == 2 && !vc->IsSequence());
	}

	// the domain of the pieces args[first, last): the first one that is not void, unified with the others;
	// nullptr when there are no pieces
	const AbstrUnit* GetPiecesDomain(const AbstrOperGroup* gr, const ArgSeqType& args, arg_index first, arg_index last)
	{
		const AbstrUnit* domain = nullptr;
		for (arg_index i = first; i != last; ++i)
		{
			if (!IsDataItem(args[i]))
				gr->throwOperErrorF("argument {} is not an attribute or a parameter", i + 1);
			auto argA = AsDataItem(args[i]);
			if (!IsFormattable(argA))
				gr->throwOperErrorF("argument {} has values of type {}, which cannot be written as text; a piece is a string, a number, a boolean or a point"
				,	i + 1, argA->GetAbstrValuesUnit()->GetValueType()->GetNameID()
				);
			auto argDomain = argA->GetAbstrDomainUnit();
			if (!domain || domain->GetValueType() == ValueWrap<Void>::GetStaticClass())
				domain = argDomain;
			else
			{
				auto rightRole = mySSPrintF("Domain of argument {}", i + 1);
				domain->UnifyDomain(argDomain, "Domain of the first piece", rightRole.c_str(), UnifyMode(UM_Throw | UM_AllowVoidRight));
			}
		}
		return domain;
	}

	// with the arguments read-locked; a parameter is formatted here, once
	std::unique_ptr<const AbstrPieceSource> MakeSource(const AbstrDataItem* argA)
	{
		std::unique_ptr<const AbstrPieceSource> result;
		bool isParameter = argA->HasVoidDomainGuarantee();
		visit<typelists::fields>(argA->GetAbstrValuesUnit(), [&]<typename V>(const Unit<V>*)
			{
				auto data = const_array_cast<V>(argA);
				if (!isParameter)
				{
					result = std::make_unique<TilePieceSource<V>>(MakeSharedFromBorrowedObjectPtr(data));
					return;
				}
				auto constPiece = std::make_shared<ConstPiece>();
				AppendStreamBuff out(constPiece->m_Text);
				FormattedOutStream fout(&out, FormattingFlags::None);
				TilePiece<V>(data->GetTile(0)).Write(fout, 0);
				result = std::make_unique<ConstPieceSource>(std::move(constPiece));
			}
		);
		assert(result);
		return result;
	}

	auto MakeSources(const ArgSeqType& args, arg_index first, arg_index last) -> std::shared_ptr<const sources_t>
	{
		auto sources = std::make_shared<sources_t>(); sources->reserve(last - first);
		for (arg_index i = first; i != last; ++i)
			sources->emplace_back(MakeSource(AsDataItem(args[i])));
		return sources;
	}

	// the tile t of every piece, taken once for all its rows
	pieces_t MakePieces(const sources_t& sources, tile_id t)
	{
		pieces_t pieces; pieces.reserve(sources.size());
		for (const auto& source : sources)
			pieces.emplace_back(source->GetPiece(t));
		return pieces;
	}

	SizeT NrBlocks(SizeT n) { return (n + c_BlockSize - 1) / c_BlockSize; }
	SizeT BlockEnd(SizeT b, SizeT n) { return Min<SizeT>((b + 1) * c_BlockSize, n); }

	// the texts of rows [first, last) one after the other, with the end of each row in rowEnds
	void FormatRows(vos_buffer_type& text, std::vector<SizeT>& rowEnds, const pieces_t& pieces, SizeT first, SizeT last)
	{
		AppendStreamBuff out(text);
		FormattedOutStream fout(&out, FormattingFlags::None);
		rowEnds.reserve(last - first);
		for (SizeT i = first; i != last; ++i)
		{
			for (const auto& piece : pieces)
				piece->Write(fout, i);
			rowEnds.emplace_back(text.size());
		}
	}

	struct RowBlock
	{
		vos_buffer_type    m_Text;
		std::vector<SizeT> m_RowEnds;
	};

	// one tile of concat: blocks of rows formatted in parallel, then copied into the tile in their order
	void FormatTile(sequence_traits<SharedStr>::seq_t resData, const pieces_t& pieces)
	{
		SizeT n = resData.size();
		SizeT nb = NrBlocks(n);
		std::vector<RowBlock> blocks(nb);
		parallel_for<SizeT>(nb, [&](SizeT b)
			{
				FormatRows(blocks[b].m_Text, blocks[b].m_RowEnds, pieces, b * c_BlockSize, BlockEnd(b, n));
			}
		);

		SizeT textSize = 0;
		for (const auto& block : blocks)
			textSize += block.m_Text.size();
		resData.get_sa().data_reserve(textSize MG_DEBUG_ALLOCATOR_SRC("concat"));

		auto ri = resData.begin();
		for (auto& block : blocks)
		{
			SizeT rowStart = 0;
			for (SizeT rowEnd : block.m_RowEnds)
			{
				ri->resize_uninitialized(rowEnd - rowStart MG_DEBUG_ALLOCATOR_SRC("concat"));
				fast_copy_no_alias(begin_ptr(block.m_Text) + rowStart, begin_ptr(block.m_Text) + rowEnd, ri->begin());
				rowStart = rowEnd;
				++ri;
			}
			vos_buffer_type().swap(block.m_Text); // the text is in the result now
		}
		assert(ri == resData.end());
	}

	// rows [first, last) as asList joins them: the separator before a row that is not empty and follows
	// one, and nothing for an empty row (unary_ser_aslist)
	void FormatTableRows(vos_buffer_type& text, const pieces_t& pieces, SizeT first, SizeT last, CharPtrRange sep)
	{
		AppendStreamBuff out(text);
		FormattedOutStream fout(&out, FormattingFlags::None);
		for (SizeT i = first; i != last; ++i)
		{
			SizeT rowStart = text.size();
			if (rowStart)
				out.WriteBytes(sep.begin(), sep.end() - sep.begin());
			SizeT textStart = text.size();
			for (const auto& piece : pieces)
				piece->Write(fout, i);
			if (text.size() == textStart)
				text.resize(rowStart);
		}
	}

	// concat_table of the pieces args[first, last) with the separator args[sepIndex]
	bool CreateTableResult(const AbstrOperGroup* gr, TreeItemDualRef& resultHolder, const ArgSeqType& args, arg_index first, arg_index last, arg_index sepIndex, CharPtr sepRole, bool mustCalc)
	{
		if (!resultHolder)
		{
			GetPiecesDomain(gr, args, first, last);
			if (!IsDataItem(args[sepIndex]))
				gr->throwOperErrorF("{}, the separator of the rows, is not a parameter<string>", sepRole);
			auto sepA = AsDataItem(args[sepIndex]);
			if (sepA->GetAbstrValuesUnit()->GetValueType() != ValueWrap<SharedStr>::GetStaticClass() || !sepA->HasVoidDomainGuarantee())
				gr->throwOperErrorF("{}, the separator of the rows, is not a parameter<string>", sepRole);

			resultHolder = CreateCacheDataItem(Unit<Void>::GetStaticClass()->CreateDefault(), Unit<SharedStr>::GetStaticClass()->CreateDefault(), ValueComposition::Single);
		}
		if (!mustCalc)
			return true;

		auto domain = GetPiecesDomain(gr, args, first, last);
		tile_id tn = domain ? domain->GetNrTiles() : 0;

		std::vector<DataReadLock> argLocks; argLocks.reserve(args.size());
		for (arg_index i = first; i != last; ++i)
			argLocks.emplace_back(AsDataItem(args[i]));
		argLocks.emplace_back(AsDataItem(args[sepIndex]));

		auto sepTile = const_array_cast<SharedStr>(AsDataItem(args[sepIndex]))->GetTile(0);
		vos_buffer_type sep; // a null separator is an empty one
		if (sepTile[0].IsDefined())
			sep.assign(sepTile[0].begin(), sepTile[0].end());
		CharPtrRange sepRange(begin_ptr(sep), end_ptr(sep));

		auto sources = MakeSources(args, first, last);
		argLocks.clear();

		// the tiles in order, a window of at most one per thread at a time: each thread takes the tile of
		// every piece once, formats its rows and lets the tiles go
		std::vector<vos_buffer_type> texts;
		tile_id window = Max<tile_id>(1, MaxConcurrentTreads());
		for (tile_id t0 = 0; t0 < tn; t0 += window)
		{
			tile_id t1 = Min<tile_id>(t0 + window, tn);
			std::vector<vos_buffer_type> windowTexts;
			if (t1 - t0 == 1)
			{
				// a single tile: blocks of rows in parallel; a block starts without a separator, the join adds it
				auto pieces = MakePieces(*sources, t0);
				SizeT n = domain->GetTileSize(t0);
				windowTexts.resize(NrBlocks(n));
				parallel_for<SizeT>(windowTexts.size(), [&](SizeT b)
					{
						FormatTableRows(windowTexts[b], pieces, b * c_BlockSize, BlockEnd(b, n), sepRange);
					}
				);
			}
			else
			{
				windowTexts.resize(t1 - t0);
				parallel_for<SizeT>(t1 - t0, [&](SizeT i)
					{
						tile_id t = t0 + i;
						FormatTableRows(windowTexts[i], MakePieces(*sources, t), 0, domain->GetTileSize(t), sepRange);
					}
				);
			}
			for (auto& text : windowTexts)
				if (!text.empty())
					texts.emplace_back(std::move(text));
		}
		sources.reset();

		SizeT totalSize = texts.empty() ? 0 : (texts.size() - 1) * sep.size();
		for (const auto& text : texts)
			totalSize += text.size();

		auto res = AsDataItem(resultHolder.GetNew());
		DataWriteLock resLock(res, dms_rw_mode::write_only_mustzero);
		auto resData = mutable_array_cast<SharedStr>(resLock)->GetDataWrite(no_tile, dms_rw_mode::write_only_mustzero);
		assert(resData.size() == 1);
		DataArray<SharedStr>::reference output = resData[0];
		output.resize_uninitialized(totalSize MG_DEBUG_ALLOCATOR_SRC("concat_table"));
		auto outPtr = begin_ptr(output);
		for (auto ti = texts.begin(), te = texts.end(); ti != te; ++ti)
		{
			if (ti != texts.begin())
				outPtr = fast_copy_no_alias(begin_ptr(sep), end_ptr(sep), outPtr);
			outPtr = fast_copy_no_alias(begin_ptr(*ti), end_ptr(*ti), outPtr);
			vos_buffer_type().swap(*ti);
		}
		assert(outPtr == end_ptr(output));
		resLock.Commit();
		return true;
	}
} // namespace concat_impl

struct ConcatOperator : UnaryOperator
{
	ConcatOperator(AbstrOperGroup* gr)
		: UnaryOperator(gr, DataArray<SharedStr>::GetStaticClass(), AbstrDataItem::GetStaticClass())
	{}

	bool CreateResult(TreeItemDualRef& resultHolder, const ArgSeqType& args, bool mustCalc) const override
	{
		using namespace concat_impl;
		arg_index nrArgs = args.size();
		assert(nrArgs >= 1);

		if (!resultHolder)
		{
			auto domain = GetPiecesDomain(GetGroup(), args, 0, nrArgs);
			resultHolder = CreateCacheDataItem(domain, Unit<SharedStr>::GetStaticClass()->CreateDefault(), ValueComposition::Single);
		}
		if (!mustCalc)
			return true;

		auto res = AsDataItem(resultHolder.GetNew());
		auto domain = res->GetAbstrDomainUnit();
		tile_id tn = domain->GetNrTiles();

		std::vector<DataReadLock> argLocks; argLocks.reserve(nrArgs);
		for (arg_index i = 0; i != nrArgs; ++i)
			argLocks.emplace_back(AsDataItem(args[i]));
		auto sources = MakeSources(args, 0, nrArgs);

		if (IsMultiThreaded3() && (tn > 1) && !IsInMMD(res))
		{
			auto tileRangeData = AsUnit(domain->GetCurrRangeItem())->GetTiledRangeData();
			auto valuesUnit = AsUnit(res->GetValuesUnitOrThrow()->GetCurrRangeItem());
			MG_CHECK(valuesUnit);
			auto lazyTileFunctor = make_unique_LazyTileFunctor<SharedStr>(make_shared_tree(res, existing_obj{}), tileRangeData.get(), debug_cast<const Unit<SharedStr>*>(valuesUnit.get())->m_RangeDataPtr
				, [sources](AbstrDataObject* self, tile_id t)
				{
					auto resTile = mutable_array_cast<SharedStr>(self)->GetWritableTile(t, dms_rw_mode::write_only_all);
					FormatTile(resTile, MakePieces(*sources, t));
				}
				MG_DEBUG_ALLOCATOR_SRC(res->md_FullName + " := concat")
			);
			res->m_DataObject = lazyTileFunctor.release();
			return true;
		}

		DataWriteLock resLock(res);
		auto resultArray = mutable_array_cast<SharedStr>(resLock);
		for (tile_id t = 0; t != tn; ++t)
		{
			auto resTile = resultArray->GetWritableTile(t, dms_rw_mode::write_only_all);
			FormatTile(resTile, MakePieces(*sources, t));
		}
		resLock.Commit();
		return true;
	}
};

// concat_table(a1, .., an, sep)
struct ConcatTableOperator : UnaryOperator
{
	ConcatTableOperator(AbstrOperGroup* gr)
		: UnaryOperator(gr, DataArray<SharedStr>::GetStaticClass(), AbstrDataItem::GetStaticClass())
	{}

	bool CreateResult(TreeItemDualRef& resultHolder, const ArgSeqType& args, bool mustCalc) const override
	{
		arg_index nrArgs = args.size();
		if (nrArgs < 2)
			GetGroup()->throwOperErrorF("expects one or more pieces followed by the separator of the rows, but got one argument");
		return concat_impl::CreateTableResult(GetGroup(), resultHolder, args, 0, nrArgs - 1, nrArgs - 1, "the last argument", mustCalc);
	}
};

// concat_table_sep_first(sep, a1, .., an): the form into which RewriteExpr.lsp rewrites asList(concat(a1, .., an), sep);
// with no pieces, it gives the empty text, as asList(concat(), sep) does
struct ConcatTableSepFirstOperator : UnaryOperator
{
	ConcatTableSepFirstOperator(AbstrOperGroup* gr)
		: UnaryOperator(gr, DataArray<SharedStr>::GetStaticClass(), AbstrDataItem::GetStaticClass())
	{}

	bool CreateResult(TreeItemDualRef& resultHolder, const ArgSeqType& args, bool mustCalc) const override
	{
		return concat_impl::CreateTableResult(GetGroup(), resultHolder, args, 1, args.size(), 0, "the first argument", mustCalc);
	}
};

// *****************************************************************************
//											INSTANTIATION
// *****************************************************************************

template <typename ResIndex, MinMaxOperType Oper, null_policy NP, bool IsArgIndex>
struct ArgMinMaxOperGenerator
{
	template <typename ArgValue> struct apply 
		: ArgMinMaxOper<ResIndex, ArgValue, Oper, is_bitvalue_v<ArgValue> ? null_policy::fast : NP, IsArgIndex >
	{
		using ArgMinMaxOper<ResIndex, ArgValue, Oper, is_bitvalue_v<ArgValue> ? null_policy::fast : NP, IsArgIndex >::ArgMinMaxOper;
	};
};

#include "RtcTypeLists.h"
using namespace typelists;

namespace {
	CommonOperGroup cog_argmin("argmin", oper_policy::allow_extra_args);
	CommonOperGroup cog_argmax("argmax", oper_policy::allow_extra_args);
	CommonOperGroup cog_argmin_fast("argmin_fast", oper_policy::allow_extra_args);
	CommonOperGroup cog_argmax_fast("argmax_fast", oper_policy::allow_extra_args);
	CommonOperGroup cog_argmin8("argmin_uint8", oper_policy::allow_extra_args);
	CommonOperGroup cog_argmax8("argmax_uint8", oper_policy::allow_extra_args);
	CommonOperGroup cog_argmin16("argmin_uint16", oper_policy::allow_extra_args);
	CommonOperGroup cog_argmax16("argmax_uint16", oper_policy::allow_extra_args);
	CommonOperGroup cog_argminC("argmin_alldefined", oper_policy::allow_extra_args);
	CommonOperGroup cog_argmaxC("argmax_alldefined", oper_policy::allow_extra_args);
	CommonOperGroup cog_argminK("argmin_ifdefined", oper_policy::allow_extra_args);
	CommonOperGroup cog_argmaxK("argmax_ifdefined", oper_policy::allow_extra_args);
	CommonOperGroup cog_argminC8("argmin_alldefined_uint8", oper_policy::allow_extra_args);
	CommonOperGroup cog_argmaxC8("argmax_alldefined_uint8", oper_policy::allow_extra_args);
	CommonOperGroup cog_argminK8("argmin_ifdefined_uint8", oper_policy::allow_extra_args);
	CommonOperGroup cog_argmaxK8("argmax_ifdefined_uint8", oper_policy::allow_extra_args);
	CommonOperGroup cog_argminC16("argmin_alldefined_uint16", oper_policy::allow_extra_args);
	CommonOperGroup cog_argmaxC16("argmax_alldefined_uint16", oper_policy::allow_extra_args);
	CommonOperGroup cog_argminK16("argmin_ifdefined_uint16", oper_policy::allow_extra_args);
	CommonOperGroup cog_argmaxK16("argmax_ifdefined_uint16", oper_policy::allow_extra_args);

	CommonOperGroup cog_minelem("min_elem", oper_policy::allow_extra_args);
	CommonOperGroup cog_maxelem("max_elem", oper_policy::allow_extra_args);
	CommonOperGroup cog_minelem_fast("min_elem_fast", oper_policy::allow_extra_args);
	CommonOperGroup cog_maxelem_fast("max_elem_fast", oper_policy::allow_extra_args);
	CommonOperGroup cog_minelemC("min_elem_alldefined", oper_policy::allow_extra_args);
	CommonOperGroup cog_maxelemC("max_elem_alldefined", oper_policy::allow_extra_args);
	CommonOperGroup cog_minelemK("min_elem_ifdefined", oper_policy::allow_extra_args);
	CommonOperGroup cog_maxelemK("max_elem_ifdefined", oper_policy::allow_extra_args);

	// #1321: concat with no argument is the empty-string variant of the prelude function concat
	CommonOperGroup cog_concat("concat", oper_policy::allow_extra_args);
	CommonOperGroup cog_concat_table("concat_table", oper_policy::allow_extra_args);
	CommonOperGroup cog_concat_table_sep_first("concat_table_sep_first", oper_policy::allow_extra_args);
	ConcatOperator      concatOper(&cog_concat);
	ConcatTableOperator concatTableOper(&cog_concat_table);
	ConcatTableSepFirstOperator concatTableSepFirstOper(&cog_concat_table_sep_first);


	tl_oper::inst_tuple_templ<typelists::numerics, ArgMinMaxOperGenerator<UInt32, MinMaxOperType::Minimum, null_policy::simple, true>::apply> argMinOpers   (cog_argmin);
	tl_oper::inst_tuple_templ<typelists::numerics, ArgMinMaxOperGenerator<UInt32, MinMaxOperType::Maximum, null_policy::simple, true>::apply> argMaxOpers   (cog_argmax);
	tl_oper::inst_tuple_templ<typelists::numerics, ArgMinMaxOperGenerator<UInt8 , MinMaxOperType::Minimum, null_policy::simple, true>::apply> argMinOpersU8 (cog_argmin8);
	tl_oper::inst_tuple_templ<typelists::numerics, ArgMinMaxOperGenerator<UInt8 , MinMaxOperType::Maximum, null_policy::simple, true>::apply> argMaxOpersU8 (cog_argmax8);
	tl_oper::inst_tuple_templ<typelists::numerics, ArgMinMaxOperGenerator<UInt16, MinMaxOperType::Minimum, null_policy::simple, true>::apply> argMinOpersU16(cog_argmin16);
	tl_oper::inst_tuple_templ<typelists::numerics, ArgMinMaxOperGenerator<UInt16, MinMaxOperType::Maximum, null_policy::simple, true>::apply> argMaxOpersU16(cog_argmax16);

	tl_oper::inst_tuple_templ<typelists::numerics, ArgMinMaxOperGenerator<UInt32, MinMaxOperType::Minimum, null_policy::certain, true>::apply> argMinCOpers(cog_argminC);
	tl_oper::inst_tuple_templ<typelists::numerics, ArgMinMaxOperGenerator<UInt32, MinMaxOperType::Maximum, null_policy::certain, true>::apply> argMaxCOpers(cog_argmaxC);
	tl_oper::inst_tuple_templ<typelists::numerics, ArgMinMaxOperGenerator<UInt8, MinMaxOperType::Minimum, null_policy::certain, true>::apply> argMinCOpersU8(cog_argminC8);
	tl_oper::inst_tuple_templ<typelists::numerics, ArgMinMaxOperGenerator<UInt8, MinMaxOperType::Maximum, null_policy::certain, true>::apply> argMaxCOpersU8(cog_argmaxC8);
	tl_oper::inst_tuple_templ<typelists::numerics, ArgMinMaxOperGenerator<UInt16, MinMaxOperType::Minimum, null_policy::certain, true>::apply> argMinCOpersU16(cog_argminC16);
	tl_oper::inst_tuple_templ<typelists::numerics, ArgMinMaxOperGenerator<UInt16, MinMaxOperType::Maximum, null_policy::certain, true>::apply> argMaxCOpersU16(cog_argmaxC16);

	tl_oper::inst_tuple_templ<typelists::numerics, ArgMinMaxOperGenerator<UInt32, MinMaxOperType::Minimum, null_policy::known, true>::apply> argMinKOpers(cog_argminK);
	tl_oper::inst_tuple_templ<typelists::numerics, ArgMinMaxOperGenerator<UInt32, MinMaxOperType::Maximum, null_policy::known, true>::apply> argMaxKOpers(cog_argmaxK);
	tl_oper::inst_tuple_templ<typelists::numerics, ArgMinMaxOperGenerator<UInt8, MinMaxOperType::Minimum, null_policy::known, true>::apply> argMinKOpersU8(cog_argminK8);
	tl_oper::inst_tuple_templ<typelists::numerics, ArgMinMaxOperGenerator<UInt8, MinMaxOperType::Maximum, null_policy::known, true>::apply> argMaxKOpersU8(cog_argmaxK8);
	tl_oper::inst_tuple_templ<typelists::numerics, ArgMinMaxOperGenerator<UInt16, MinMaxOperType::Minimum, null_policy::known, true>::apply> argMinKOpersU16(cog_argminK16);
	tl_oper::inst_tuple_templ<typelists::numerics, ArgMinMaxOperGenerator<UInt16, MinMaxOperType::Maximum, null_policy::known, true>::apply> argMaxKOpersU16(cog_argmaxK16);

	tl_oper::inst_tuple_templ<typelists::numerics, ArgMinMaxOperGenerator<UInt32, MinMaxOperType::Minimum, null_policy::fast,  true>::apply> argMinOpers_fast(cog_argmin_fast);
	tl_oper::inst_tuple_templ<typelists::numerics, ArgMinMaxOperGenerator<UInt32, MinMaxOperType::Maximum, null_policy::fast,  true>::apply> argMaxOpers_fast(cog_argmax_fast);

	tl_oper::inst_tuple_templ<typelists::numerics, ArgMinMaxOperGenerator<void, MinMaxOperType::Minimum, null_policy::simple, false>::apply> minElemOpers(cog_minelem);
	tl_oper::inst_tuple_templ<typelists::numerics, ArgMinMaxOperGenerator<void, MinMaxOperType::Maximum, null_policy::simple, false>::apply> maxElemOpers(cog_maxelem);
	tl_oper::inst_tuple_templ<typelists::numerics, ArgMinMaxOperGenerator<void, MinMaxOperType::Minimum, null_policy::fast,  false>::apply> minElemFastOpers_fast(cog_minelem_fast);
	tl_oper::inst_tuple_templ<typelists::numerics, ArgMinMaxOperGenerator<void, MinMaxOperType::Maximum, null_policy::fast,  false>::apply> maxElemFastOpers_fast(cog_maxelem_fast);
	tl_oper::inst_tuple_templ<typelists::numerics, ArgMinMaxOperGenerator<void, MinMaxOperType::Minimum, null_policy::certain, false>::apply> minElemCOpers(cog_minelemC);
	tl_oper::inst_tuple_templ<typelists::numerics, ArgMinMaxOperGenerator<void, MinMaxOperType::Maximum, null_policy::certain, false>::apply> maxElemCOpers(cog_maxelemC);
	tl_oper::inst_tuple_templ<typelists::numerics, ArgMinMaxOperGenerator<void, MinMaxOperType::Minimum, null_policy::known, false>::apply> minElemKOpers(cog_minelemK);
	tl_oper::inst_tuple_templ<typelists::numerics, ArgMinMaxOperGenerator<void, MinMaxOperType::Maximum, null_policy::known, false>::apply> maxElemKOpers(cog_maxelemK);
} // namespace
