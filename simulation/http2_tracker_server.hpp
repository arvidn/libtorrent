// Copyright (c) 2026, libtorrent contributors
// Distributed under the BSD license. See LICENSE.

#ifndef TORRENT_SIMULATION_HTTP2_TRACKER_SERVER_HPP
#define TORRENT_SIMULATION_HTTP2_TRACKER_SERVER_HPP

#include "test.hpp"
#include "libtorrent/aux_/http_parser.hpp"
#include "libtorrent/aux_/path.hpp"
#include "libtorrent/aux_/proxy_base.hpp"
#include "libtorrent/aux_/ssl_stream.hpp"
#include "../src/nghttp2_compat.hpp"

#include <boost/asio/read_until.hpp>
#include <boost/asio/write.hpp>
#include <algorithm>
#include <array>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace http2_test {
using namespace lt;

inline std::string ssl_fixture_path(std::string const& name)
{
	error_code ec;
	std::string path = "../../test/ssl/" + name;
	if (lt::exists(path, ec))
		return path;
	// The dedicated Boost.Build project can run one directory deeper.
	return "../" + path;
}

class tracker_server
{
public:
	enum class protocol
	{
		http2,
		http1
	};
	using headers = std::map<std::string, std::string>;

	struct connection : std::enable_shared_from_this<connection>
	{
		connection(tcp::socket sock, tracker_server& owner)
			: socket(std::move(sock), owner.m_tls)
			, server(owner)
		{}

		void start()
		{
#ifdef TORRENT_USE_GNUTLS
			unsigned char h2_name[] = "h2";
			unsigned char h1_name[] = "http/1.1";
			gnutls_datum_t protocols[] = {{h2_name, 2}, { h1_name, 8 }};
			int const first = server.m_protocol == protocol::http2 ? 0 : 1;
			TEST_EQUAL(gnutls_alpn_set_protocols(socket.handle()->native_handle(),
						   protocols + first,
						   2 - first,
						   GNUTLS_ALPN_SERVER_PRECEDENCE),
				0);
#endif
			socket.async_accept_handshake([self = shared_from_this()](error_code const& ec) {
				if (ec)
					return;
				auto const selected = self->negotiated_protocol();
				if (selected == "h2")
					self->start_http2();
				else
				{
					TEST_CHECK(selected.empty() || selected == "http/1.1");
					self->server.http1_selected += int(selected == "http/1.1");
					self->read_http1();
				}
			});
		}

		void respond(std::int32_t const stream,
			std::string body = "d8:intervali3600e5:peers0:e",
			int const status = 200,
			std::string const& location = {})
		{
			if (stream == 0)
			{
				http1_output = "HTTP/1.1 " + std::to_string(status) + " Test\r\nContent-Length: "
					+ std::to_string(body.size()) + "\r\nConnection: close\r\n";
				if (!location.empty())
					http1_output += "Location: " + location + "\r\n";
				http1_output += "\r\n" + body;
				boost::asio::async_write(socket,
					boost::asio::buffer(http1_output),
					[self = shared_from_this()](error_code const&, std::size_t) {
						error_code ignored;
						self->socket.close(ignored);
					});
				return;
			}

			auto const code = std::to_string(status);
			std::array<nghttp2_nv, 3> fields{header_field(":status", code)};
			std::size_t count = 1;
			if (!location.empty()) fields[count++] = header_field("location", location);
			if (!server.content_encoding.empty())
				fields[count++] = header_field("content-encoding", server.content_encoding);
			aux::nghttp2::data_provider provider{};
			if (!body.empty())
			{
				provider.source.ptr =
					&response_bodies.emplace(stream, std::move(body)).first->second;
				provider.read_callback = &read_response_body;
			}
			TEST_EQUAL(aux::nghttp2::submit_response(h2.get(),
						   stream,
						   fields.data(),
						   count,
						   provider.source.ptr ? &provider : nullptr),
				0);
		}

		void refuse(std::int32_t const stream)
		{
			TEST_EQUAL(nghttp2_submit_rst_stream(
						   h2.get(), NGHTTP2_FLAG_NONE, stream, NGHTTP2_REFUSED_STREAM),
				0);
		}

		void goaway(std::int32_t const last_stream)
		{
			TEST_EQUAL(nghttp2_submit_goaway(
						   h2.get(), NGHTTP2_FLAG_NONE, last_stream, NGHTTP2_NO_ERROR, nullptr, 0),
				0);
		}

		void set_stream_limit(std::uint32_t const value)
		{
			nghttp2_settings_entry const limit{NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, value};
			TEST_EQUAL(nghttp2_submit_settings(h2.get(), NGHTTP2_FLAG_NONE, &limit, 1), 0);
		}

		// The nghttp2 input callback queues frames. Flush after it returns, or
		// explicitly from a test timer holding a request open.
		void flush()
		{
			if (!output.empty())
				return;
			std::uint8_t const* ptr = nullptr;
			for (;;)
			{
				auto const n = aux::nghttp2::mem_send(h2.get(), &ptr);
				TEST_CHECK(n >= 0);
				if (n <= 0)
					break;
				output.insert(output.end(), ptr, ptr + n);
			}
			if (output.empty())
				return;
			boost::asio::async_write(socket,
				boost::asio::buffer(output),
				[self = shared_from_this()](error_code const& ec, std::size_t) {
					if (ec)
						return;
					self->output.clear();
					self->flush();
				});
		}

	private:
		string_view negotiated_protocol()
		{
#ifdef TORRENT_USE_GNUTLS
			gnutls_datum_t selected{};
			if (gnutls_alpn_get_selected_protocol(socket.handle()->native_handle(), &selected) != 0)
				return {};
			return {reinterpret_cast<char const*>(selected.data), selected.size};
#elif defined TORRENT_USE_OPENSSL
			unsigned char const* selected = nullptr;
			unsigned int length = 0;
			SSL_get0_alpn_selected(socket.handle(), &selected, &length);
			if (length != 0)
				return {reinterpret_cast<char const*>(selected), length};
#endif
			return {};
		}

		static nghttp2_nv header_field(string_view const name, string_view const value)
		{
			return {reinterpret_cast<std::uint8_t*>(const_cast<char*>(name.data())),
				reinterpret_cast<std::uint8_t*>(const_cast<char*>(value.data())),
				name.size(),
				value.size(),
				NGHTTP2_NV_FLAG_NONE};
		}

		static aux::nghttp2::ssize_type read_response_body(nghttp2_session*,
			std::int32_t,
			std::uint8_t* out,
			std::size_t size,
			std::uint32_t* flags,
			nghttp2_data_source* source,
			void*)
		{
			auto& body = *static_cast<std::string*>(source->ptr);
			auto const n = std::min(size, body.size());
			std::memcpy(out, body.data(), n);
			body.erase(0, n);
			if (body.empty())
				*flags |= NGHTTP2_DATA_FLAG_EOF;
			return static_cast<aux::nghttp2::ssize_type>(n);
		}

		static int on_header(nghttp2_session*,
			nghttp2_frame const* frame,
			std::uint8_t const* name,
			std::size_t name_size,
			std::uint8_t const* value,
			std::size_t value_size,
			std::uint8_t,
			void* userdata)
		{
			auto& self = *static_cast<connection*>(userdata);
			self.request_headers[frame->hd.stream_id]
								[std::string(reinterpret_cast<char const*>(name), name_size)]
									.assign(reinterpret_cast<char const*>(value), value_size);
			return 0;
		}

		static int on_frame(nghttp2_session*, nghttp2_frame const* frame, void* userdata)
		{
			auto& self = *static_cast<connection*>(userdata);
			if (frame->hd.type == NGHTTP2_GOAWAY)
				++self.server.goaways_received;
			if (frame->hd.type != NGHTTP2_HEADERS || frame->headers.cat != NGHTTP2_HCAT_REQUEST)
				return 0;
			auto const id = frame->hd.stream_id;
			self.handle_request(id, self.request_headers.at(id));
			self.request_headers.erase(id);
			return 0;
		}

		void start_http2()
		{
			nghttp2_session_callbacks* cb = nullptr;
			TEST_EQUAL(nghttp2_session_callbacks_new(&cb), 0);
			nghttp2_session_callbacks_set_on_header_callback(cb, &on_header);
			nghttp2_session_callbacks_set_on_frame_recv_callback(cb, &on_frame);
			nghttp2_session* ptr = nullptr;
			TEST_EQUAL(nghttp2_session_server_new(&ptr, cb, this), 0);
			nghttp2_session_callbacks_del(cb);
			h2.reset(ptr);
			set_stream_limit(server.max_streams);
			flush();
			read_http2();
		}

		void read_http2()
		{
			socket.async_read_some(boost::asio::buffer(input),
				[self = shared_from_this()](error_code const& ec, std::size_t const n) {
					if (ec)
						return;
					auto const used = aux::nghttp2::mem_recv(self->h2.get(), self->input.data(), n);
					TEST_EQUAL(used, static_cast<aux::nghttp2::ssize_type>(n));
					if (used < 0)
						return;
					self->flush();
					self->read_http2();
				});
		}

		void read_http1()
		{
			boost::asio::async_read_until(socket,
				boost::asio::dynamic_buffer(http1_input, 65536),
				"\r\n\r\n",
				[self = shared_from_this()](error_code const& ec, std::size_t const n) {
					if (ec)
						return;
					aux::http_parser request;
					bool parse_error = false;
					request.incoming(
						{self->http1_input.data(), static_cast<std::ptrdiff_t>(n)}, parse_error);
					TEST_CHECK(!parse_error && request.header_finished());
					if (parse_error || !request.header_finished())
						return;
					headers fields{{":path", request.path()}, {":method", request.method()}};
					if (!request.header("authorization").empty())
						fields.emplace("authorization", request.header("authorization"));
					self->handle_request(0, fields);
				});
		}

		void handle_request(std::int32_t const stream, headers const& fields)
		{
			// Exclude shutdown announces from the request counts.
			if (fields.at(":path").find("event=stopped") != std::string::npos)
			{
				server.stopped_stream = stream;
				if (!server.hold_stopped) respond(stream);
				return;
			}
			++server.requests;
			if (server.on_request)
				server.on_request(*this, stream, fields);
			else
				respond(stream);
		}

		aux::ssl_stream<tcp::socket> socket;
		tracker_server& server;
		std::unique_ptr<nghttp2_session, decltype(&nghttp2_session_del)> h2{
			nullptr, nghttp2_session_del};
		std::array<std::uint8_t, 8192> input;
		std::vector<std::uint8_t> output;
		std::map<std::int32_t, headers> request_headers;
		std::map<std::int32_t, std::string> response_bodies;
		std::string http1_input, http1_output;
	};

	explicit tracker_server(
		io_context& io, std::uint16_t const port = 8080, protocol const preferred = protocol::http2)
		: m_acceptor(io)
		, m_tls(aux::ssl::context::tls_server)
		, m_protocol(preferred)
	{
		auto const pem = ssl_fixture_path("server.pem");
		m_tls.use_certificate_file(pem, aux::ssl::context::pem);
		m_tls.use_private_key_file(pem, aux::ssl::context::pem);
#ifdef TORRENT_USE_OPENSSL
		SSL_CTX_set_alpn_select_cb(
			m_tls.native_handle(),
			[](SSL*,
				unsigned char const** out,
				unsigned char* outlen,
				unsigned char const* in,
				unsigned int inlen,
				void* opaque) {
				static constexpr unsigned char protocols[] = {
					2, 'h', '2', 8, 'h', 't', 't', 'p', '/', '1', '.', '1'};
				auto const& server = *static_cast<tracker_server*>(opaque);
				auto const first = server.m_protocol == protocol::http2 ? 0 : 3;
				unsigned char* selected = nullptr;
				if (SSL_select_next_proto(
						&selected, outlen, protocols + first, sizeof(protocols) - first, in, inlen)
					!= OPENSSL_NPN_NEGOTIATED)
					return SSL_TLSEXT_ERR_NOACK;
				*out = selected;
				return SSL_TLSEXT_ERR_OK;
			},
			this);
#endif
		m_acceptor.open(tcp::v4());
		m_acceptor.bind({address_v4::any(), port});
		m_acceptor.listen();
		accept();
	}

	int accepted = 0;
	int requests = 0;
	int http1_selected = 0;
	int goaways_received = 0;
	std::string content_encoding;
	std::uint32_t max_streams = 100;
	std::int32_t stopped_stream = 0;
	bool hold_stopped = false;
	std::function<void(connection&, std::int32_t, headers const&)> on_request;

private:
	void accept()
	{
		m_acceptor.async_accept([this](error_code const& ec, tcp::socket sock) {
			if (ec)
				return;
			++accepted;
			std::make_shared<connection>(std::move(sock), *this)->start();
			accept();
		});
	}

	tcp::acceptor m_acceptor;
	aux::ssl::context m_tls;
	protocol m_protocol;
};

} // namespace http2_test

#endif
