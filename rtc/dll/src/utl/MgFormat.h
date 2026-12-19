// Copyright (C) 1998-2026 Object Vision B.V.
// License: GNU GPL 3
/////////////////////////////////////////////

#if defined(_MSC_VER)
#pragma once
#endif

/*
 *  mgFormat: the std::format based formatting front-end (formerly
 *  ser/format.h; it replaced the boost::format engine). mgFormatArg
 *  adapts GeoDMS argument types, mgFormat2string renders to std::string,
 *  and mgFormat2SharedStr (moved here from ptr/SharedStr.h) to SharedStr.
 */

#if !defined(__UTL_MGFORMAT_H)
#define __UTL_MGFORMAT_H

//----------------------------------------------------------------------
// used modules and forward class references
//----------------------------------------------------------------------

#include <concepts>
#include <format>
#include <sstream>
#include <tuple>
#include <type_traits>
#include <utility>
#include "cpc/Types.h"

//----------------------------------------------------------------------
// std::format based formatting (replaces the former boost::format engine)
//
// Format strings use std::format syntax ({} placeholders), not printf %-directives.
// Arguments that std::format cannot format natively (SharedStr, TokenID, CharPtrRange,
// item pointers, enums with an operator<<, ...) are rendered up-front through their
// std::ostream operator<< -- exactly the path boost::format used -- and materialized
// as a std::string. A type that provides mgFormatArgOf(value) -> std::string (TokenID and
// SharedStr do; found by ADL, so this header stays a leaf) skips the stream: one copy into an
// SSO-sized std::string, ~8 ns against ~130 ns for the std::ostringstream detour.
// For a TokenID argument the token-registry usage the read takes ends inside the format
// call. A TokenStr argument -- x.GetStrLock(), or its .c_str() -- is the CALLER's temporary
// and keeps its usage to the end of the caller's full expression, i.e. across the whole sink
// (reportD and everything under it). Pass the TokenID, not ...Lock() and not
// AsSharedStr().c_str(); tools/check-lock-across-sink.ps1 flags the former at report sinks.
//----------------------------------------------------------------------

// The set of types std::format handles natively that these format calls actually use.
// Deliberately explicit rather than std::formattable<>: MSVC's std::formattable accepts a
// few pointer types (e.g. unsigned char* = SQLCHAR*) that std::make_format_args then rejects,
// and only arithmetic types ever carry a numeric spec ({:x}/{:f}) that needs a native value.
// Everything else -- SharedStr, TokenID, CharPtrRange, item/void/SQLCHAR pointers, enums with
// an operator<< -- is rendered up-front through its std::ostream operator<<, as boost did.
template <typename D>
concept mg_native_formattable =
	   std::is_arithmetic_v<D>
	|| std::is_same_v<D, char*> || std::is_same_v<D, const char*>
	|| std::is_same_v<D, std::string> || std::is_same_v<D, std::string_view>;

template <typename T>
auto mgFormatArg(T&& value)
{
	using D = std::decay_t<T>;               // arrays/functions -> pointers, strips cv/ref
	if constexpr (std::is_same_v<D, bool>)
		return int(value);                   // preserve stream default ("0"/"1"), not "true"/"false"
	else if constexpr (mg_native_formattable<D>)
		return std::forward<T>(value);
	else if constexpr (requires { { mgFormatArgOf(value) } -> std::convertible_to<std::string>; })
		return mgFormatArgOf(value);         // opted-in types (TokenID, SharedStr): a std::string, no stream
	else
	{
		std::ostringstream os;
		os << value;                         // the same operator<< boost::format fed into
		return std::move(os).str();
	}
}

//----------------------------------------------------------------------
// compile-time checked format strings (INF-A03)
//
// A sink that takes mg_format_string<Args...> instead of CharPtr has its format checked by the
// compiler against its arguments: a placeholder without an argument, an argument without a
// placeholder, an unbalanced brace or a spec that does not fit the argument's type is a compile
// error. std::vformat drops a surplus argument without a word, which is how messages lost their
// text (INF-A03 of doc/code-audit-2026-09-27.md), and std::format_string does not object to one
// either: the standard allows arguments that the format does not use. So mg_basic_format_string
// lets std::format_string check the syntax and the types, and checks itself that every argument
// is referred to. The format is checked against the type that mgFormatArg turns each argument
// into, since that is what std::vformat gets; a bare std::format_string<Args...> would reject
// SharedStr, TokenID, enums and item pointers. As in std::format_string, the parameter is a
// non-deduced context: Args come from the arguments.
//----------------------------------------------------------------------

template <typename T>
using mg_format_arg_t = decltype(mgFormatArg(std::declval<T>()));

// Never defined: a format that leaves an argument unused calls it during constant evaluation,
// which makes the compiler stop there and name this function.
void mg_format_error_an_argument_is_not_used_by_the_format();

// Whether fmt refers to each of the nrArgs arguments, by automatic ({}) or manual ({1}) indexing,
// also as a nested width or precision ({:{}.{}f}). A format that std::format_string rejects
// may give any answer here; that check runs first.
constexpr bool mgFormatUsesAllArgs(std::string_view fmt, std::size_t nrArgs)
{
	constexpr std::size_t maxCheckedArgs = 64; // arguments beyond this many are not checked
	unsigned long long used = 0;
	std::size_t autoIndex = 0, i = 0, n = fmt.size();
	auto argId = [&]() // at the position after an opening brace of a (nested) replacement field
	{
		std::size_t id = 0;
		if (i < n && fmt[i] >= '0' && fmt[i] <= '9')
			while (i < n && fmt[i] >= '0' && fmt[i] <= '9')
				id = id * 10 + std::size_t(fmt[i++] - '0');
		else
			id = autoIndex++;
		if (id < maxCheckedArgs)
			used |= 1ull << id;
	};
	while (i < n)
	{
		char c = fmt[i++];
		if (c == '}')
		{
			if (i < n && fmt[i] == '}')
				++i;
			continue;
		}
		if (c != '{')
			continue;
		if (i < n && fmt[i] == '{') // an escaped brace
		{
			++i;
			continue;
		}
		argId();
		while (i < n && fmt[i] != '}') // the format spec, with nested replacement fields
		{
			if (fmt[i++] == '{')
			{
				argId();
				while (i < n && fmt[i] != '}')
					++i;
				++i;
			}
		}
		++i;
	}
	std::size_t nrChecked = nrArgs < maxCheckedArgs ? nrArgs : maxCheckedArgs;
	unsigned long long all = nrChecked == 64 ? ~0ull : (1ull << nrChecked) - 1;
	return (used & all) == all;
}

constexpr void mgCheckFormatUsesAllArgs(std::string_view fmt, std::size_t nrArgs)
{
	if (!mgFormatUsesAllArgs(fmt, nrArgs))
		mg_format_error_an_argument_is_not_used_by_the_format();
}

template <typename ...FormatArgs>
class mg_basic_format_string
{
public:
	template <typename S>
		requires std::convertible_to<const S&, std::string_view>
	consteval mg_basic_format_string(const S& s)
		: m_Fmt(std::format_string<FormatArgs...>(s).get())
	{
		mgCheckFormatUsesAllArgs(m_Fmt, sizeof...(FormatArgs));
	}
	std::string_view get() const noexcept { return m_Fmt; }

private:
	std::string_view m_Fmt;
};

template <typename ...Args>
using mg_format_string = mg_basic_format_string<mg_format_arg_t<Args>...>;

// The way out for a format that is chosen or built at run time and deliberately leaves
// arguments unused, which the check of mg_format_string forbids. It is not checked; a sink
// that accepts it has an overload for it. The constructor is explicit, so a literal never
// ends up here by accident.
struct mg_runtime_format
{
	explicit mg_runtime_format(std::string_view f) noexcept : fmt(f) {}
	std::string_view fmt;
};

// The formatting itself, without a check of the format: the sinks call this with the
// std::string_view of a checked format.
template <typename ...Args>
std::string mgVFormat2string(std::string_view msg, Args&&... args)
{
	// after mgFormatArg, every tuple element is natively std::format-able
	auto formatArgs = std::make_tuple(mgFormatArg(std::forward<Args>(args))...);
	try
	{
		return std::apply(
			[msg](auto&... a) { return std::vformat(msg, std::make_format_args(a...)); },
			formatArgs);
	}
	catch (const std::format_error&)
	{
		// never let a malformed format string mask the underlying report:
		// emit the raw format followed by the stringified arguments. Every tuple element is
		// natively formattable here (mgFormatArg already stringified the rest); vformat keeps
		// this off the consteval path so a bad element can't turn into a compile error.
		std::string result(msg);
		std::apply([&](auto&... a) { ((result += ' ', result += std::vformat("{}", std::make_format_args(a))), ...); }, formatArgs);
		return result;
	}
}

template <typename ...Args>
std::string mgFormat2string(mg_format_string<Args...> msg, Args&&... args)
{
	return mgVFormat2string(msg.get(), std::forward<Args>(args)...);
}

template <typename ...Args>
std::string mgFormat(mg_format_string<Args...> msg, Args&&... args)
{
	return mgVFormat2string(msg.get(), std::forward<Args>(args)...);
}

// mgFormat2SharedStr lives in utl/StrFormat.h: this header must stay a leaf
// (no ptr/SharedStr.h) because dbg/Diagnostics.h includes it while several
// headers in SharedStr's closure include dbg/Diagnostics.h back.

#endif // __UTL_MGFORMAT_H
