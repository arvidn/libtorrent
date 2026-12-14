/*

Copyright (c) 2007-2008, 2010-2011, 2013-2020, 2022, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_ASSERT_HPP_INCLUDED
#define TORRENT_ASSERT_HPP_INCLUDED

#include "libtorrent/config.hpp"
#include "libtorrent/aux_/export.hpp"

#if TORRENT_USE_ASSERTS \
	|| defined TORRENT_ASIO_DEBUGGING \
	|| defined TORRENT_PROFILE_CALLS \
	|| defined TORRENT_DEBUG_BUFFERS

#include <string>
namespace libtorrent {
std::string demangle(char const* name);
TORRENT_EXPORT void print_backtrace(char* out, int len, int max_depth = 0, void* ctx = nullptr);
}
#endif

// this is to disable the warning of conditional expressions
// being constant in msvc
#ifdef _MSC_VER
#define TORRENT_WHILE_0  \
	__pragma( warning(push) ) \
	__pragma( warning(disable:4127) ) \
	while (false) \
	__pragma( warning(pop) )
#else
#define TORRENT_WHILE_0 while (false)
#endif


namespace libtorrent {
// declarations of the two functions

// internal
TORRENT_EXPORT void assert_print(char const* fmt, ...) TORRENT_FORMAT(1,2);

// GCC's flow-sensitive warnings (-Warray-bounds, -Walloc-size-larger-than)
// otherwise fire on the path past a failed assert, where the offending value
// is known. Not for clang, where -Wunreachable-code would then fire after
// TORRENT_ASSERT_FAIL().
#if TORRENT_USE_ASSERTS && !defined TORRENT_PRODUCTION_ASSERTS && defined __GNUC__ \
	&& !defined __clang__
#define TORRENT_ASSERT_FAIL_NORETURN [[noreturn]]
#else
#define TORRENT_ASSERT_FAIL_NORETURN
#endif

// internal
TORRENT_ASSERT_FAIL_NORETURN TORRENT_EXPORT void assert_fail(const char* expr,
	int line,
	char const* file,
	char const* function,
	char const* val,
	int kind = 0);
}

#if TORRENT_USE_ASSERTS

#ifdef TORRENT_PRODUCTION_ASSERTS
extern TORRENT_EXPORT char const* libtorrent_assert_log;
#endif

#if TORRENT_USE_IOSTREAM
#include <sstream>
#endif

#ifndef TORRENT_USE_SYSTEM_ASSERTS

#define TORRENT_ASSERT_PRECOND_MSG(x, msg) \
	do { if (x) {} else libtorrent::assert_fail(#x, __LINE__, __FILE__, __func__, msg, 1); } TORRENT_WHILE_0

#define TORRENT_ASSERT_PRECOND(x) \
	do { if (x) {} else libtorrent::assert_fail(#x, __LINE__, __FILE__, __func__, nullptr, 1); } TORRENT_WHILE_0

#define TORRENT_ASSERT(x) \
	do { if (x) {} else libtorrent::assert_fail(#x, __LINE__, __FILE__, __func__, nullptr, 0); } TORRENT_WHILE_0

#if TORRENT_USE_IOSTREAM
#define TORRENT_ASSERT_VAL(x, y) \
	do { if (x) {} else { std::stringstream _s; _s << #y ": " << y; \
	libtorrent::assert_fail(#x, __LINE__, __FILE__, __func__, _s.str().c_str(), 0); } } TORRENT_WHILE_0

#define TORRENT_ASSERT_PRECOND_VAL(x, y) \
	do \
	{ \
		if (x) \
		{} \
		else \
		{ \
			std::stringstream _s; \
			_s << #y ": " << y; \
			libtorrent::assert_fail(#x, __LINE__, __FILE__, __func__, _s.str().c_str(), 1); \
		} \
	} \
	TORRENT_WHILE_0

#define TORRENT_ASSERT_FAIL_VAL(y) \
	do { std::stringstream _s; _s << #y ": " << y; \
	libtorrent::assert_fail("<unconditional>", __LINE__, __FILE__, __func__, _s.str().c_str(), 0); } TORRENT_WHILE_0

#else
#define TORRENT_ASSERT_VAL(x, y) TORRENT_ASSERT(x)
#define TORRENT_ASSERT_PRECOND_VAL(x, y) TORRENT_ASSERT_PRECOND(x)
#define TORRENT_ASSERT_FAIL_VAL(x) TORRENT_ASSERT_FAIL()
#endif

#define TORRENT_ASSERT_FAIL() \
	libtorrent::assert_fail("<unconditional>", __LINE__, __FILE__, __func__, nullptr, 0)

#else
#include <cassert>
#define TORRENT_ASSERT_PRECOND_MSG(x, msg) assert(x)
#define TORRENT_ASSERT_PRECOND(x) assert(x)
#define TORRENT_ASSERT(x) assert(x)
#define TORRENT_ASSERT_VAL(x, y) assert(x)
#define TORRENT_ASSERT_PRECOND_VAL(x, y) assert(x)
#define TORRENT_ASSERT_FAIL_VAL(x) assert(false)
#define TORRENT_ASSERT_FAIL() assert(false)
#endif

// a violated invariant fails loudly here, rather than silently invoking
// undefined behavior through the optimizer hint used below when asserts
// are compiled out
#define TORRENT_ASSUME(x) TORRENT_ASSERT(x)

#else // TORRENT_USE_ASSERTS

#define TORRENT_ASSERT_PRECOND_MSG(a, msg) do {} TORRENT_WHILE_0
#define TORRENT_ASSERT_PRECOND(a) do {} TORRENT_WHILE_0
#define TORRENT_ASSERT(a) do {} TORRENT_WHILE_0
#define TORRENT_ASSERT_VAL(a, b) do {} TORRENT_WHILE_0
#define TORRENT_ASSERT_PRECOND_VAL(a, b) \
	do \
	{} \
	TORRENT_WHILE_0
#define TORRENT_ASSERT_FAIL_VAL(a) do {} TORRENT_WHILE_0
#define TORRENT_ASSERT_FAIL() do {} TORRENT_WHILE_0

// tells the optimizer that x is always true, undefined behavior otherwise
#if defined __has_cpp_attribute
// clang advertises [[assume]] in C++20 mode, but warns that it's an extension
#if __has_cpp_attribute(assume) >= 202207L && __cplusplus >= 202302L
#define TORRENT_ASSUME(x) [[assume(x)]]
#endif
#endif

#ifndef TORRENT_ASSUME
#if defined __GNUC__ || defined __clang__
#define TORRENT_ASSUME(x) \
	do \
	{ \
		if (!(x)) \
			__builtin_unreachable(); \
	} \
	while (false)
#elif defined _MSC_VER
#define TORRENT_ASSUME(x) __assume(x)
#else
#define TORRENT_ASSUME(x) \
	do \
	{} \
	while (false)
#endif
#endif

#endif // TORRENT_USE_ASSERTS

#endif // TORRENT_ASSERT_HPP_INCLUDED
