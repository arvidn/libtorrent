/*
Copyright (c) 2026, libtorrent contributors
All rights reserved.
You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_HTTP2_TLS_HPP
#define TORRENT_HTTP2_TLS_HPP

#include "libtorrent/config.hpp"

#if defined TORRENT_USE_HTTP2 && TORRENT_USE_HTTP2

#if !TORRENT_USE_SSL
#error HTTP/2 tracker support requires a TLS backend
#endif

#include "libtorrent/aux_/socket_type.hpp"
#include "libtorrent/error_code.hpp"

#if (defined TORRENT_USE_WOLFSSL && !defined HAVE_ALPN) \
	|| (defined TORRENT_USE_GNUTLS && GNUTLS_VERSION_NUMBER < 0x030604) \
	|| (defined TORRENT_USE_OPENSSL && !defined TLS1_3_VERSION \
		&& !defined SSL_OP_NO_RENEGOTIATION)
#define TORRENT_HAS_HTTP2_TLS 0
#else
#define TORRENT_HAS_HTTP2_TLS 1
#endif

namespace libtorrent::aux::http2_tls {

// Offer h2 and http/1.1 via ALPN. Does nothing for a socket without TLS.
void offer(socket_type&, error_code&);

enum class result { http1, h2, unusable };

// After the handshake: h2 if the server selected it on a TLS connection that
// HTTP/2 permits (RFC 9113, 9.2), unusable if it selected h2 (or something not
// offered) on one that it doesn't, http1 otherwise.
result negotiated(socket_type&);

}

#endif // TORRENT_USE_HTTP2
#endif // TORRENT_HTTP2_TLS_HPP
