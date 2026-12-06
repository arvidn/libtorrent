/*
Copyright (c) 2026, libtorrent contributors
All rights reserved.
You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_HTTP2_SESSION_HPP
#define TORRENT_HTTP2_SESSION_HPP

#include "libtorrent/config.hpp"

#if defined TORRENT_USE_HTTP2 && TORRENT_USE_HTTP2

#include "libtorrent/aux_/export.hpp"
#include "libtorrent/aux_/socket_type.hpp"
#include "libtorrent/error_code.hpp"
#include "libtorrent/io_context.hpp"
#include "libtorrent/time.hpp"
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace libtorrent::aux {

struct http2_response
{
	int status = 0;
	bool unprocessed = false;
	std::string location;
	std::vector<char> body;
};

// Multiplexes GET requests on an established TLS connection that negotiated h2.
// All calls and callbacks run on the owning io_context thread.
struct TORRENT_EXTRA_EXPORT http2_session : std::enable_shared_from_this<http2_session>
{
	using handler = std::function<void(error_code const&, http2_response)>;
	using request_id = std::uint64_t;

	// Notify the tracker when peer settings change or the connection retires.
	http2_session(io_context&, std::unique_ptr<socket_type>, int max_response_bytes,
		std::function<void()> on_state_change = {});
	~http2_session();
	http2_session(http2_session const&) = delete;
	http2_session& operator=(http2_session const&) = delete;

	// The response deadline starts when the peer permits the stream.
	request_id async_get(std::string const& url,
		std::string const& user_agent,
		std::string const& auth,
		time_duration timeout,
		handler);
	void cancel(request_id);
	bool accepting_requests() const;
	// How many more requests can be submitted without queuing.
	int available() const;
	// Cancel all requests and send GOAWAY before closing the socket.
	void close();

private:
	struct impl;
	std::unique_ptr<impl> m_impl;
};

}

#endif
#endif
