/*
Copyright (c) 2026, libtorrent contributors
All rights reserved.
You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_HTTP2_TRACKER_HPP_INCLUDED
#define TORRENT_HTTP2_TRACKER_HPP_INCLUDED

#include "libtorrent/config.hpp"

#if defined TORRENT_USE_HTTP2 && TORRENT_USE_HTTP2

#include "libtorrent/aux_/deadline_timer.hpp"
#include "libtorrent/aux_/http2_session.hpp"
#include "libtorrent/time.hpp"

#include <memory>
#include <string>
#include <vector>

namespace libtorrent::aux {

class http_tracker_connection;
class tracker_manager;

// The HTTP/2 connection of a pooled tracker connection (the root). Requests
// queued on the root are sent concurrently as streams, each by a worker
// http_tracker_connection that builds the URL and parses the response like
// any other. A request the stream can't complete (a redirect, or one the
// server didn't process) is retried by its worker over HTTP/1.1.
struct http2_tracker : std::enable_shared_from_this<http2_tracker>
{
	explicit http2_tracker(http_tracker_connection& root);

	// Called by send_request() in place of http_connection::get(). Returns
	// true if the request was sent as a stream. Otherwise url may have been
	// replaced (a worker's HTTP/1.1 retry), and if offer_h2 is set the
	// connection offers h2 and becomes a root if the server selects it.
	static bool dispatch(http_tracker_connection&, std::string& url, bool offer_h2,
		time_duration timeout, std::string const& user_agent);

	// close idle connections while others wait for a connection slot
	static void evict_idle(tracker_manager&);
	static void update_idle_timeout(tracker_manager&);

	void schedule();
	// close workers, keeping stopped announces if keep_stopped. Returns
	// true if any are left
	bool prune(bool keep_stopped);
	void close(http_tracker_connection& root);
	void complete_worker(http_tracker_connection const&);

private:
	struct worker
	{
		std::shared_ptr<http_tracker_connection> conn;
		http2_session::request_id stream = 0;
		// same-origin redirects followed on this connection
		int redirects = 0;
	};

	// what's needed to send a request again, for a redirect
	struct request
	{
		std::string url;
		std::string user_agent;
		std::string auth;
		time_duration timeout;
	};

	static void start(http_tracker_connection& root, std::unique_ptr<socket_type>);
	static bool has_waiting_socket(tracker_manager const&);
	void pump();
	bool reusable(http_tracker_connection const& root) const;
	bool keep_idle(http_tracker_connection& root);
	void check_idle();
	void submit(worker&, http_tracker_connection&, request);
	void on_response(std::weak_ptr<http_tracker_connection> const&, request const&,
		error_code const&, http2_response);
	worker* find(http_tracker_connection const&);
	void fallback(http_tracker_connection&, std::string url);

	std::weak_ptr<http_tracker_connection> m_root;
	std::shared_ptr<http2_session> m_session;
	std::vector<worker> m_workers;
	deadline_timer m_idle_timer;
	time_point m_idle_since;
	bool const m_validate_https;
	bool m_scheduled = false;
};

}

#endif
#endif
