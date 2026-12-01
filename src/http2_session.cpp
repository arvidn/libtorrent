/*
Copyright (c) 2026, libtorrent contributors
All rights reserved.
You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/aux_/http2_session.hpp"

#if defined TORRENT_USE_HTTP2 && TORRENT_USE_HTTP2

#include "libtorrent/address.hpp"
#include "libtorrent/aux_/deadline_timer.hpp"
#include "libtorrent/aux_/escape_string.hpp"
#include "libtorrent/aux_/parse_url.hpp"
#include "libtorrent/aux_/string_util.hpp"
#include "libtorrent/gzip.hpp"
#include "nghttp2_compat.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <map>
#include <utility>

namespace libtorrent::aux {

struct http2_session::impl
{
	static constexpr std::uint32_t max_header_bytes = 64 * 1024;

	struct request
	{
		request(io_context& ios, request_id request, time_duration const limit, handler callback)
			: id(request)
			, timer(ios)
			, timeout(limit)
			, completion(std::move(callback))
		{}

		request_id id;
		deadline_timer timer;
		time_duration timeout;
		handler completion;
		std::vector<std::pair<std::string, std::string>> headers;
		http2_response response;
		std::string content_encoding;
		std::size_t header_bytes = 0;
		bool waiting_for_capacity = false;
		bool retried = false;
		bool response_headers = true;
		bool end_stream_received = false;
	};

	impl(http2_session& o, io_context& ios, std::unique_ptr<socket_type> s, int max_bytes,
		std::function<void()> state_change)
		: owner(o)
		, ioc(ios)
		, sock(std::move(s))
		, close_timer(ios)
		, response_limit(std::max(1, max_bytes))
		, on_state_change(std::move(state_change))
	{
		nghttp2_session_callbacks* callbacks = nullptr;
		if (nghttp2_session_callbacks_new(&callbacks) != 0)
			return;
		nghttp2_session_callbacks_set_on_header_callback(callbacks, &header);
		nghttp2_session_callbacks_set_on_data_chunk_recv_callback(callbacks, &data);
		nghttp2_session_callbacks_set_on_stream_close_callback(callbacks, &stream_closed);
		nghttp2_session_callbacks_set_on_frame_recv_callback(callbacks, &frame_received);
		if (nghttp2_session_client_new(&session, callbacks, this) != 0)
			session = nullptr;
		nghttp2_session_callbacks_del(callbacks);
	}

	~impl()
	{
		if (session)
			nghttp2_session_del(session);
	}

	void start()
	{
		if (started)
			return;
		started = true;
		nghttp2_settings_entry const settings[] = {{NGHTTP2_SETTINGS_ENABLE_PUSH, 0},
			{NGHTTP2_SETTINGS_MAX_HEADER_LIST_SIZE, max_header_bytes}};
		if (!session || nghttp2_submit_settings(session, NGHTTP2_FLAG_NONE, settings, 2) != 0)
		{
			fail(errors::no_memory);
			return;
		}
		write();
		read();
	}

	// Complete every request with ec and accept no more.
	void stop(error_code const ec)
	{
		closed = true;
		failure = ec;
		fail_pending(ec);
		while (!streams.empty())
			complete_stream(streams.begin()->first, ec);
		notify_unavailable();
	}

	void fail(error_code const ec)
	{
		if (closed)
			return;
		stop(ec);
		close_socket();
	}

	void close_socket()
	{
		closing = false;
		close_timer.cancel();
		error_code ignored;
		sock->close(ignored);
	}

	// Cancel all requests, then tell the peer with GOAWAY before closing.
	void shutdown()
	{
		if (closed)
			return;
		stop(boost::asio::error::operation_aborted);
		if (!started || !session
			|| nghttp2_session_terminate_session(session, NGHTTP2_NO_ERROR) != 0)
		{
			close_socket();
			return;
		}
		closing = true;
		// Don't let a peer that stopped reading hold the socket open.
		close_timer.expires_after(seconds(3));
		close_timer.async_wait([self = owner.shared_from_this()](error_code const& ec) {
			if (!ec) self->m_impl->close_socket();
		});
		write();
	}

	void notify_unavailable()
	{
		if (on_state_change)
			post(ioc, std::exchange(on_state_change, {}));
	}

	void fail_pending(error_code const& ec, bool const unprocessed = false)
	{
		while (!pending.empty())
		{
			pending.front()->response.unprocessed = unprocessed;
			finish(std::move(pending.front()), ec);
			pending.pop_front();
		}
	}

	void finish(std::unique_ptr<request> st, error_code ec)
	{
		st->timer.cancel();
		bool gzip = false;
		if (!ec)
		{
			for (auto coding : split_list(st->content_encoding))
			{
				if (coding.empty() || string_equal_no_case(coding, "identity"))
					continue;
				// Decode a single gzip layer, like http_connection. Anything else
				// would reach the bdecoder still encoded.
				if (gzip || !(string_equal_no_case(coding, "gzip")
						|| string_equal_no_case(coding, "x-gzip")))
				{
					ec = errors::http_parse_error;
					break;
				}
				gzip = true;
			}
		}
		if (!ec && gzip)
		{
			std::vector<char> inflated;
			inflate_gzip(st->response.body, inflated, response_limit, ec);
			if (!ec && inflated.size() > std::size_t(response_limit))
				ec = gzip_errors::inflated_data_too_large;
			if (!ec)
				st->response.body = std::move(inflated);
		}
		// A tracker callback may submit another request. Run it after nghttp2
		// has finished processing the current frame.
		post(ioc, [st = std::move(st), ec] { st->completion(ec, std::move(st->response)); });
	}

	void complete_stream(std::int32_t const id, error_code const& ec)
	{
		auto const i = streams.find(id);
		if (i == streams.end())
			return;
		finish(std::move(i->second), ec);
		streams.erase(i);
	}

	void reset_stream(std::int32_t const id, error_code const& ec)
	{
		nghttp2_submit_rst_stream(session, NGHTTP2_FLAG_NONE, id, NGHTTP2_CANCEL);
		complete_stream(id, ec);
	}

	void cancel(request_id const id, error_code const& ec)
	{
		auto const queued = std::find_if(
			pending.begin(), pending.end(), [id](auto const& st) { return st->id == id; });
		if (queued != pending.end())
		{
			finish(std::move(*queued), ec);
			pending.erase(queued);
		}
		else
		{
			auto const active = std::find_if(streams.begin(), streams.end(),
				[id](auto const& st) { return st.second->id == id; });
			if (active == streams.end()) return;
			reset_stream(active->first, ec);
		}
		// A caller can cancel several requests together. Wait until it has
		// removed them before giving any queued requests the freed slots.
		post(ioc, [weak = owner.weak_from_this()] {
			if (auto const self = weak.lock())
			{
				auto& p = *self->m_impl;
				p.submit_pending();
				p.write();
			}
		});
	}

	error_code prepare_request(
		request& st, std::string const& url, std::string const& user_agent, std::string const& auth)
	{
		error_code ec;
		auto [scheme, userinfo, host, port, path] = parse_url_components(url, ec);
		if (ec)
			return ec;
		if (scheme != "https")
			return errors::unsupported_url_protocol;
		if (port == 0 || port > 65535)
			return errors::invalid_port;
		if (port == -1)
			port = 443;

		// Restrict the closing IPv6 bracket to the URL authority.
		auto authority = string_view(url).substr(url.find(':') + 3);
		authority = authority.substr(0, authority.find_first_of("/?#"));
		if (!userinfo.empty())
			authority.remove_prefix(userinfo.size() + 1);
		if (authority.starts_with('['))
		{
			auto const closing = authority.find(']');
			if (closing == string_view::npos)
				return errors::expected_close_bracket_in_address;
			make_address_v6(string_view(host).substr(0, host.find('%')), ec);
			if (ec || (closing + 1 < authority.size() && authority[closing + 1] != ':'))
				return errors::invalid_hostname;
		}

		auto const fragment = path.find('#');
		if (fragment != std::string::npos)
			path.resize(fragment);
		if (std::any_of(
				path.begin(), path.end(), [](unsigned char c) { return c <= 0x20 || c == 0x7f; }))
			return errors::http_parse_error;

		// The opening GET belongs to the origin for which TLS was negotiated.
		// A shared connection may only carry subsequent requests for that origin.
		if (!origin_host.empty()
			&& (port != origin_port
				|| (host.find(':') == std::string::npos ? !string_equal_no_case(host, origin_host)
														: host != origin_host)))
			return errors::http_parse_error;

		st.headers = {{":method", "GET"},
			{":scheme", "https"},
			{":authority", format_host_header(host, port, 443)},
			{":path", std::move(path)},
			{"accept-encoding", "gzip"}};
		if (!user_agent.empty())
			st.headers.emplace_back("user-agent", user_agent);
		auto const& credentials = userinfo.empty() ? auth : userinfo;
		if (!credentials.empty())
			st.headers.emplace_back("authorization", "Basic " + base64encode(credentials));
		for (auto const& field : st.headers)
		{
			if (!nghttp2_check_header_value(
					reinterpret_cast<std::uint8_t const*>(field.second.data()),
					field.second.size()))
				return errors::http_parse_error;
		}
		if (origin_host.empty())
		{
			origin_host = std::move(host);
			origin_port = port;
		}
		return {};
	}

	static std::vector<string_view> split_list(string_view list)
	{
		std::vector<string_view> result;
		while (!list.empty())
		{
			auto const comma = list.find(',');
			auto item = list.substr(0, comma);
			while (!item.empty() && (item.front() == ' ' || item.front() == '\t')) item.remove_prefix(1);
			while (!item.empty() && (item.back() == ' ' || item.back() == '\t')) item.remove_suffix(1);
			result.push_back(item);
			if (comma == string_view::npos) break;
			list.remove_prefix(comma + 1);
		}
		return result;
	}

	std::uint32_t peer_capacity() const
	{
		return settings_received
			? nghttp2_session_get_remote_settings(session, NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS)
			: 0;
	}

	void arm_deadline(request& st, bool const waiting)
	{
		st.waiting_for_capacity = waiting;
		st.timer.expires_after(st.timeout);
		st.timer.async_wait([weak = owner.weak_from_this(), id = st.id, waiting](error_code const& ec) {
			if (ec) return;
			if (auto const self = weak.lock())
			{
				auto& p = *self->m_impl;
				if (!waiting) p.cancel(id, errors::timed_out);
				else if (!p.pending.empty() && p.pending.front()->id == id) p.fail(errors::timed_out);
			}
		});
	}

	void submit_pending()
	{
		if (closed || draining)
			return;
		auto const capacity = peer_capacity();
		while (streams.size() < capacity && !pending.empty())
		{
			auto st = std::move(pending.front());
			pending.pop_front();
			auto const id = submit_request(*st);
			if (id < 0)
			{
				finish(std::move(st), errors::http_error);
				fail(errors::http_error);
				return;
			}
			arm_deadline(*st, false);
			streams.emplace(id, std::move(st));
		}

		// Bound the wait for initial SETTINGS or a peer that advertises zero
		// streams. Active streams already have their own response deadlines.
		if (streams.empty() && !pending.empty() && !pending.front()->waiting_for_capacity)
			arm_deadline(*pending.front(), true);
	}

	std::int32_t submit_request(request& st)
	{
		std::vector<nghttp2_nv> headers;
		headers.reserve(st.headers.size());
		for (auto& field : st.headers)
		{
			// Announce paths can contain passkeys, so avoid indexing them or credentials.
			bool const sensitive = field.first == "authorization" || field.first == ":path";
			headers.push_back({reinterpret_cast<std::uint8_t*>(field.first.data()),
				reinterpret_cast<std::uint8_t*>(field.second.data()),
				field.first.size(),
				field.second.size(),
				std::uint8_t(sensitive ? NGHTTP2_NV_FLAG_NO_INDEX : NGHTTP2_NV_FLAG_NONE)});
		}
		// nghttp2 copies the fields. Keep ours in case the stream is refused.
		return nghttp2::submit_request(
			session, nullptr, headers.data(), headers.size(), nullptr, nullptr);
	}

	static int header(nghttp2_session*,
		nghttp2_frame const* frame,
		std::uint8_t const* name,
		std::size_t namelen,
		std::uint8_t const* value,
		std::size_t valuelen,
		std::uint8_t,
		void* opaque)
	{
		auto& p = *static_cast<impl*>(opaque);
		auto const id = frame->hd.stream_id;
		auto const i = p.streams.find(id);
		if (i == p.streams.end())
			return 0;
		auto& st = *i->second;
		// RFC 9113 charges 32 bytes per field in addition to its name and value.
		if (namelen > max_header_bytes || valuelen > max_header_bytes
			|| st.header_bytes + 32 + namelen + valuelen > max_header_bytes)
		{
			p.reset_stream(id, make_error_code(boost::system::errc::file_too_large));
			return 0;
		}
		st.header_bytes += 32 + namelen + valuelen;
		if (!st.response_headers)
			return 0;
		string_view const n(reinterpret_cast<char const*>(name), namelen);
		string_view const v(reinterpret_cast<char const*>(value), valuelen);
		if (n == ":status")
		{
			if (v.size() != 3
				|| !std::all_of(v.begin(), v.end(), [](char c) { return c >= '0' && c <= '9'; }))
			{
				p.reset_stream(id, errors::http_parse_error);
				return 0;
			}
			st.response.status = (v[0] - '0') * 100 + (v[1] - '0') * 10 + v[2] - '0';
		}
		else if (n == "location" || n == "content-encoding")
		{
			auto& field = n == "location" ? st.response.location : st.content_encoding;
			if (!field.empty())
				field += ", ";
			field.append(v);
		}
		return 0;
	}

	static int data(nghttp2_session*,
		std::uint8_t,
		std::int32_t id,
		std::uint8_t const* bytes,
		std::size_t len,
		void* opaque)
	{
		auto& p = *static_cast<impl*>(opaque);
		auto const i = p.streams.find(id);
		if (i == p.streams.end())
			return 0;
		auto& body = i->second->response.body;
		if (len > std::size_t(p.response_limit) - body.size())
			p.reset_stream(id, make_error_code(boost::system::errc::file_too_large));
		else
			body.insert(body.end(), bytes, bytes + len);
		return 0;
	}

	static int stream_closed(nghttp2_session*, std::int32_t id, std::uint32_t reason, void* opaque)
	{
		auto& p = *static_cast<impl*>(opaque);
		auto const i = p.streams.find(id);
		if (i == p.streams.end())
			return 0;
		auto& st = *i->second;
		if (reason == NGHTTP2_REFUSED_STREAM && st.header_bytes == 0 && !st.retried && !p.draining)
		{
			// The peer did not process the request (RFC 9113, 8.7), for example
			// because it lowered its stream limit. Retry it on this connection.
			auto request = std::move(i->second);
			p.streams.erase(i);
			request->timer.cancel();
			request->retried = true;
			request->waiting_for_capacity = false;
			request->response = {};
			request->content_encoding.clear();
			request->response_headers = true;
			request->end_stream_received = false;
			p.pending.push_front(std::move(request));
			return 0;
		}
		error_code ec;
		if (reason != NGHTTP2_NO_ERROR)
		{
			ec = errors::http_error;
			st.response.unprocessed = reason == NGHTTP2_REFUSED_STREAM && st.header_bytes == 0;
		}
		// RST_STREAM(NO_ERROR) also closes the stream. Require a complete response.
		else if (!st.end_stream_received || st.response.status < 200 || st.response.status > 599)
			ec = errors::http_parse_error;
		p.complete_stream(id, ec);
		return 0;
	}

	static int frame_received(nghttp2_session*, nghttp2_frame const* frame, void* opaque)
	{
		auto& p = *static_cast<impl*>(opaque);
		if (frame->hd.type == NGHTTP2_SETTINGS && !(frame->hd.flags & NGHTTP2_FLAG_ACK))
		{
			p.settings_received = true;
			if (p.on_state_change) post(p.ioc, p.on_state_change);
		}
		else if (frame->hd.type == NGHTTP2_DATA || frame->hd.type == NGHTTP2_HEADERS)
		{
			auto const i = p.streams.find(frame->hd.stream_id);
			if (i == p.streams.end())
				return 0;
			auto& st = *i->second;
			if (frame->hd.type == NGHTTP2_HEADERS && st.response.status < 200)
			{
				// Discard informational fields before reading the final response.
				st.response.status = 0;
				st.response.location.clear();
				st.content_encoding.clear();
			}
			else
				st.response_headers = false; // Ignore fields carried in trailers.
			st.end_stream_received = bool(frame->hd.flags & NGHTTP2_FLAG_END_STREAM);
		}
		else if (frame->hd.type == NGHTTP2_GOAWAY)
		{
			p.draining = true;
			p.fail_pending(errors::http_error, true);
			// The peer guarantees that streams above last_stream_id were unprocessed.
			while (!p.streams.empty() && p.streams.rbegin()->first > frame->goaway.last_stream_id)
			{
				auto& st = *p.streams.rbegin()->second;
				st.response.unprocessed = st.header_bytes == 0;
				p.complete_stream(p.streams.rbegin()->first, errors::http_error);
			}
			p.notify_unavailable();
		}
		return 0;
	}

	void read()
	{
		if (closed)
			return;
		sock->async_read_some(boost::asio::buffer(read_buffer),
			[self = owner.shared_from_this()](error_code const& ec, std::size_t size) {
				auto& p = *self->m_impl;
				if (p.closed)
					return;
				if (ec)
				{
					p.fail(ec);
					return;
				}
				auto const consumed = nghttp2::mem_recv(p.session, p.read_buffer.data(), size);
				if (consumed < 0 || std::size_t(consumed) != size)
				{
					p.fail(errors::http_parse_error);
					return;
				}
				p.submit_pending();
				p.write();
				p.read();
			});
	}

	void write()
	{
		if ((closed && !closing) || writing)
			return;
		std::uint8_t const* bytes = nullptr;
		auto const size = nghttp2::mem_send(session, &bytes);
		if (closing && size <= 0)
		{
			// GOAWAY has been sent, or can't be
			close_socket();
			return;
		}
		if (size < 0 || (size == 0 && !nghttp2_session_want_read(session)))
		{
			fail(errors::http_parse_error);
			return;
		}
		if (size == 0)
			return;

		// mem_send's buffer can be invalidated while a read processes another frame.
		write_buffer.assign(bytes, bytes + size);
		writing = true;
		async_write(*sock,
			boost::asio::buffer(write_buffer),
			[self = owner.shared_from_this()](error_code const& ec, std::size_t) {
				auto& p = *self->m_impl;
				p.writing = false;
				if (ec && p.closing)
					p.close_socket();
				else if (ec)
					p.fail(ec);
				else
					p.write();
			});
	}

	http2_session& owner;
	io_context& ioc;
	std::unique_ptr<socket_type> sock;
	deadline_timer close_timer;
	int const response_limit;
	std::function<void()> on_state_change;
	nghttp2_session* session = nullptr;
	std::array<std::uint8_t, 16 * 1024> read_buffer;
	std::vector<std::uint8_t> write_buffer;
	std::deque<std::unique_ptr<request>> pending;
	std::map<std::int32_t, std::unique_ptr<request>> streams;
	std::string origin_host;
	int origin_port = 0;
	request_id next_request = 0;
	error_code failure;
	bool started = false;
	bool writing = false;
	bool closed = false;
	// sending GOAWAY before closing the socket
	bool closing = false;
	bool draining = false;
	bool settings_received = false;
};

http2_session::http2_session(
	io_context& ios, std::unique_ptr<socket_type> sock, int max_response_bytes,
	std::function<void()> on_state_change)
	: m_impl(std::make_unique<impl>(
		  *this, ios, std::move(sock), max_response_bytes, std::move(on_state_change)))
{}

http2_session::~http2_session() = default;

http2_session::request_id http2_session::async_get(std::string const& url,
	std::string const& user_agent,
	std::string const& auth,
	time_duration timeout,
	handler completion)
{
	auto& p = *m_impl;
	auto const id = ++p.next_request;
	auto st = std::make_unique<impl::request>(p.ioc, id, timeout, std::move(completion));
	if (!accepting_requests())
	{
		p.finish(std::move(st), p.failure ? p.failure : error_code(errors::http_error));
		return id;
	}
	if (auto const ec = p.prepare_request(*st, url, user_agent, auth))
	{
		p.finish(std::move(st), ec);
		return id;
	}
	p.pending.push_back(std::move(st));
	p.start();
	p.submit_pending();
	p.write();
	return id;
}

void http2_session::cancel(request_id const id)
{
	m_impl->cancel(id, boost::asio::error::operation_aborted);
}

bool http2_session::accepting_requests() const { return !m_impl->closed && !m_impl->draining; }

int http2_session::available() const
{
	auto const& p = *m_impl;
	if (!accepting_requests()) return 0;
	// With nothing in flight, let one request wait for SETTINGS to open a
	// stream. Its deadline bounds a peer that never does.
	if (p.streams.empty() && p.pending.empty()) return 1;
	auto const used = p.streams.size() + p.pending.size();
	auto const capacity = std::size_t(p.peer_capacity());
	return used < capacity ? int(std::min(capacity - used, std::size_t(1000))) : 0;
}

void http2_session::close() { m_impl->shutdown(); }

}

#endif
