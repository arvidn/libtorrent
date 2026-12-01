/*
Copyright (c) 2026, libtorrent contributors
All rights reserved.
You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/aux_/http2_tls.hpp"

#if defined TORRENT_USE_HTTP2 && TORRENT_USE_HTTP2

#include <string>

namespace libtorrent::aux::http2_tls {

namespace {

struct handle_visitor
{
	template <typename T>
	ssl::stream_handle_type operator()(ssl_stream<T>& s) const { return s.handle(); }

	template <typename T>
	ssl::stream_handle_type operator()(T&) const { return nullptr; }
};

ssl::stream_handle_type handle(socket_type& s) { return std::visit(handle_visitor{}, s.var()); }

}

void offer(socket_type& s, error_code& ec)
{
#if TORRENT_HAS_HTTP2_TLS
	auto const stream = handle(s);
	if (!stream) return;
#if defined TORRENT_USE_OPENSSL
#ifdef SSL_OP_NO_COMPRESSION
	// HTTP/2 over TLS 1.2 forbids record compression (RFC 9113, 9.2.1).
	SSL_set_options(stream, SSL_OP_NO_COMPRESSION);
#endif
	static unsigned char const protocols[] = {2, 'h', '2', 8, 'h', 't', 't', 'p', '/', '1', '.', '1'};
	if (SSL_set_alpn_protos(stream, protocols, sizeof(protocols)) != 0)
		ec = make_error_code(boost::system::errc::protocol_error);
#elif defined TORRENT_USE_GNUTLS
	gnutls_datum_t protocols[] = {{reinterpret_cast<unsigned char*>(const_cast<char*>("h2")), 2},
		{reinterpret_cast<unsigned char*>(const_cast<char*>("http/1.1")), 8}};
	if (gnutls_alpn_set_protocols(stream->native_handle(), protocols, 2, 0) < 0)
		ec = make_error_code(boost::system::errc::protocol_error);
#endif
#else
	TORRENT_UNUSED(s);
	TORRENT_UNUSED(ec);
#endif
}

result negotiated(socket_type& s)
{
#if TORRENT_HAS_HTTP2_TLS
	auto const stream = handle(s);
	if (!stream) return result::http1;
	std::string protocol;
#if defined TORRENT_USE_OPENSSL
	unsigned char const* selected = nullptr;
	unsigned int length = 0;
	SSL_get0_alpn_selected(stream, &selected, &length);
	protocol.assign(reinterpret_cast<char const*>(selected), length);
#elif defined TORRENT_USE_GNUTLS
	gnutls_datum_t selected{};
	if (gnutls_alpn_get_selected_protocol(stream->native_handle(), &selected) == 0)
		protocol.assign(reinterpret_cast<char const*>(selected.data), selected.size);
#endif
	if (protocol.empty() || protocol == "http/1.1") return result::http1;
	if (protocol != "h2") return result::unusable;

	// HTTP/2 forbids TLS renegotiation once the preface is sent (RFC 9113, 9.2.1)
#if defined TORRENT_USE_OPENSSL
	auto const version = SSL_version(stream);
	if (version > TLS1_2_VERSION) return result::h2;
#ifdef SSL_OP_NO_RENEGOTIATION
	if (version == TLS1_2_VERSION
		&& (SSL_set_options(stream, SSL_OP_NO_RENEGOTIATION) & SSL_OP_NO_RENEGOTIATION))
		return result::h2;
#endif
	return result::unusable;
#elif defined TORRENT_USE_GNUTLS
	// asio-gnutls handles TLS 1.2 renegotiation internally, so require TLS 1.3
	return gnutls_protocol_get_version(stream->native_handle()) == GNUTLS_TLS1_3
		? result::h2 : result::unusable;
#endif
#else
	TORRENT_UNUSED(s);
	return result::http1;
#endif
}

}

#endif // TORRENT_USE_HTTP2
