// Copyright (c) 2026, libtorrent contributors
// Distributed under the BSD license. See LICENSE.

#ifndef TORRENT_NGHTTP2_COMPAT_HPP_INCLUDED
#define TORRENT_NGHTTP2_COMPAT_HPP_INCLUDED

#include <nghttp2/nghttp2ver.h>
#if NGHTTP2_VERSION_NUM < 0x012900
#error HTTP/2 tracker support requires nghttp2 1.41 or later
#endif

// nghttp2 1.60 added portable APIs for platforms without POSIX ssize_t.
#if NGHTTP2_VERSION_NUM >= 0x013c00 && !defined NGHTTP2_NO_SSIZE_T
#define NGHTTP2_NO_SSIZE_T
#elif NGHTTP2_VERSION_NUM < 0x013c00 && defined _MSC_VER && !defined _SSIZE_T_DEFINED
#include <BaseTsd.h>
using ssize_t = SSIZE_T;
#endif
#include <nghttp2/nghttp2.h>

namespace libtorrent::aux::nghttp2 {

#if NGHTTP2_VERSION_NUM >= 0x013c00
using ssize_type = nghttp2_ssize;
using data_provider = nghttp2_data_provider2;
inline constexpr auto& mem_recv = nghttp2_session_mem_recv2;
inline constexpr auto& mem_send = nghttp2_session_mem_send2;
inline constexpr auto& submit_request = nghttp2_submit_request2;
inline constexpr auto& submit_response = nghttp2_submit_response2;
#else
using ssize_type = ssize_t;
using data_provider = nghttp2_data_provider;
inline constexpr auto& mem_recv = nghttp2_session_mem_recv;
inline constexpr auto& mem_send = nghttp2_session_mem_send;
inline constexpr auto& submit_request = nghttp2_submit_request;
inline constexpr auto& submit_response = nghttp2_submit_response;
#endif

}
#endif
