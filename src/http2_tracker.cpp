/*
Copyright (c) 2026, libtorrent contributors
All rights reserved.
You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "http2_tracker.hpp"

#if defined TORRENT_USE_HTTP2 && TORRENT_USE_HTTP2

#include "libtorrent/aux_/http_connection.hpp"
#include "libtorrent/aux_/http_parser.hpp"
#include "libtorrent/aux_/http_tracker_connection.hpp"
#include "libtorrent/aux_/ip_helpers.hpp"
#include "libtorrent/aux_/parse_url.hpp"
#include "libtorrent/aux_/session_settings.hpp"

#include <algorithm>
#include <set>

namespace libtorrent::aux {

namespace {

// Bound per-connection work even when the peer advertises unlimited streams.
constexpr int max_tracker_streams = 32;
constexpr std::size_t max_redirect_url_size = 4096;
// the same limit send_request() gives http_connection
constexpr int max_redirects = 5;

}

http2_tracker::http2_tracker(http_tracker_connection& root)
	: m_root(root.shared_from_this())
	, m_idle_timer(root.m_ioc)
	, m_validate_https(root.m_man.settings().get_bool(settings_pack::validate_https_trackers))
{}

bool http2_tracker::dispatch(http_tracker_connection& c, std::string& url, bool const offer_h2,
	time_duration const timeout, std::string const& user_agent)
{
	if (!c.m_http2_fallback.empty())
	{
		url = std::exchange(c.m_http2_fallback, {});
		return false;
	}

	auto const group = c.m_http2_group.lock();
	if (!group)
	{
		if (offer_h2 && url.starts_with("https://"))
		{
			c.m_tracker_connection->set_http2_handler(
				[weak = std::weak_ptr<http_tracker_connection>(c.shared_from_this())](
					std::unique_ptr<socket_type> s) {
					if (auto const root = weak.lock()) start(*root, std::move(s));
				});
		}
		return false;
	}

	auto* const w = group->find(c);
	TORRENT_ASSERT(w != nullptr);
	if (w == nullptr) return false;

#if TORRENT_ABI_VERSION == 1
	std::string auth = c.tracker_req().auth;
#else
	std::string auth;
#endif
	group->submit(*w, c, request{url, user_agent, std::move(auth), timeout});
	return true;
}

void http2_tracker::submit(worker& w, http_tracker_connection& c, request req)
{
	// the handler keeps a copy for a redirect
	http2_session::handler on_done = [weak_group = weak_from_this(),
		weak = std::weak_ptr<http_tracker_connection>(c.shared_from_this()), req](
		error_code const& ec, http2_response response) {
		if (auto const self = weak_group.lock())
			self->on_response(weak, req, ec, std::move(response));
	};
	w.stream = m_session->async_get(req.url, req.user_agent, req.auth, req.timeout,
		std::move(on_done));
}

void http2_tracker::start(http_tracker_connection& root, std::unique_ptr<socket_type> sock)
{
	auto& man = root.m_man;
	auto const& settings = man.settings();
	auto group = std::make_shared<http2_tracker>(root);
	int const limit = std::min(settings.get_int(settings_pack::tracker_maximum_response_length),
		settings.get_int(settings_pack::max_http_recv_buffer_size));
	group->m_session = std::make_shared<http2_session>(root.m_ioc, std::move(sock), limit,
		[weak = group->weak_from_this()] {
			if (auto const self = weak.lock()) self->schedule();
		});
	root.m_http2 = group;

	// The connection's own request becomes its first stream.
	root.m_followers.emplace_front(root.tracker_req(), root.m_requester);
	man.inc_queued_requests();
	root.m_req_pending = false;
	--root.m_requests_sent;
	group->schedule();
}

void http2_tracker::schedule()
{
	if (m_scheduled) return;
	auto const root = m_root.lock();
	if (!root) return;
	m_scheduled = true;
	post(root->m_ioc, [weak = weak_from_this()] {
		if (auto const self = weak.lock())
		{
			self->m_scheduled = false;
			self->pump();
		}
	});
}

void http2_tracker::pump()
{
	auto const root = m_root.lock();
	if (!root || root->m_http2.get() != this) return;
	auto& man = root->m_man;

	std::vector<std::shared_ptr<http_tracker_connection>> started;
	if (reusable(*root))
	{
		int room = std::min(m_session->available(), max_tracker_streams - int(m_workers.size()));
		int const limit = man.settings().get_int(settings_pack::max_tracker_connection_requests);
		if (limit > 0) room = std::min(room, limit - root->m_requests_sent);

		// Announces for one torrent must reach the tracker in order. A scrape
		// only reads tracker state.
		std::set<sha1_hash> busy;
		for (auto const& w : m_workers)
		{
			auto const& req = w.conn->tracker_req();
			if (!(req.kind & tracker_request::scrape_request)) busy.insert(req.info_hash);
		}
		auto& followers = root->m_followers;
		for (auto i = followers.begin(); room > 0 && i != followers.end();)
		{
			if (!(i->first.kind & tracker_request::scrape_request)
				&& !busy.insert(i->first.info_hash).second)
			{
				++i;
				continue;
			}
			auto conn = std::make_shared<http_tracker_connection>(root->m_ioc, man,
				std::move(i->first), std::move(i->second));
			i = followers.erase(i);
			man.dec_queued_requests();
			conn->m_http2_group = weak_from_this();
			conn->m_tracker_ip = root->m_tracker_ip;
			m_workers.push_back(worker{conn, 0});
			started.push_back(std::move(conn));
			++root->m_requests_sent;
			--room;
		}
	}

	if (m_workers.empty())
	{
		// close() hands any remaining followers back to the manager
		if (!keep_idle(*root)) root->close();
		return;
	}

	std::erase(man.m_idle_http2, root.get());
	m_idle_timer.cancel();
	// started last: a worker can fail (and close) synchronously
	for (auto const& c : started) c->start();
}

bool http2_tracker::reusable(http_tracker_connection const& root) const
{
	auto const& settings = root.m_man.settings();
	int const limit = settings.get_int(settings_pack::max_tracker_connection_requests);
	return m_session->accepting_requests()
		&& !root.m_man.is_stopping()
		&& !settings.get_bool(settings_pack::disable_tracker_connection_reuse)
		&& settings.get_bool(settings_pack::validate_https_trackers) == m_validate_https
		&& (limit <= 0 || root.m_requests_sent < limit);
}

bool http2_tracker::has_waiting_socket(tracker_manager const& man)
{
	return std::size_t(man.m_num_started_http) < man.m_http_conns.size();
}

bool http2_tracker::keep_idle(http_tracker_connection& root)
{
	auto& man = root.m_man;
	if (man.settings().get_int(settings_pack::http2_tracker_idle_timeout) <= 0
		|| !root.m_followers.empty() || !reusable(root) || has_waiting_socket(man))
		return false;
#ifdef TORRENT_SSL_PEERS
	// A torrent can replace its certificate or release its TLS context.
	if (root.tracker_req().torrent_ssl_context) return false;
#endif
	auto& idle = man.m_idle_http2;
	if (std::find(idle.begin(), idle.end(), &root) == idle.end())
	{
		idle.push_back(&root);
		m_idle_since = clock_type::now();
		check_idle();
	}
	return true;
}

void http2_tracker::check_idle()
{
	auto const root = m_root.lock();
	if (!root) return;
	auto const& idle = root->m_man.m_idle_http2;
	if (std::find(idle.begin(), idle.end(), root.get()) == idle.end()) return;

	int const timeout = root->m_man.settings().get_int(settings_pack::http2_tracker_idle_timeout);
	auto const deadline = m_idle_since + seconds(timeout);
	if (timeout <= 0 || clock_type::now() >= deadline)
	{
		root->close();
		return;
	}
	m_idle_timer.expires_at(deadline);
	m_idle_timer.async_wait([weak = weak_from_this()](error_code const& ec) {
		if (ec) return;
		if (auto const self = weak.lock()) self->check_idle();
	});
}

void http2_tracker::update_idle_timeout(tracker_manager& man)
{
	auto const idle = man.m_idle_http2;
	for (auto* const r : idle)
	{
		if (std::find(man.m_idle_http2.begin(), man.m_idle_http2.end(), r) == man.m_idle_http2.end())
			continue;
		if (auto const group = r->m_http2) group->check_idle();
	}
}

void http2_tracker::evict_idle(tracker_manager& man)
{
	auto& idle = man.m_idle_http2;
	while (!idle.empty() && has_waiting_socket(man))
	{
		// closing the oldest frees its slot for the next queued connection
		auto const root = idle.front()->shared_from_this();
		root->close();
		TORRENT_ASSERT(idle.empty() || idle.front() != root.get());
	}
}

http2_tracker::worker* http2_tracker::find(http_tracker_connection const& c)
{
	auto const i = std::find_if(m_workers.begin(), m_workers.end(),
		[&](worker const& w) { return w.conn.get() == &c; });
	return i == m_workers.end() ? nullptr : &*i;
}

void http2_tracker::on_response(std::weak_ptr<http_tracker_connection> const& weak,
	request const& req, error_code const& ec, http2_response response)
{
	auto const c = weak.lock();
	auto* const w = c ? find(*c) : nullptr;
	// a closed worker's stream was cancelled
	if (w == nullptr || w->stream == 0) return;
	w->stream = 0;

	if (response.unprocessed)
	{
		// The server didn't process it (GOAWAY), so it's safe to send again.
		fallback(*c, req.url);
		return;
	}

	// once the limit is reached, the redirect is reported as an error,
	// like http_connection does
	if (!ec && is_redirect(response.status) && w->redirects < max_redirects)
	{
		if (response.location.empty())
		{
			c->fail(errors::http_missing_location, operation_t::sock_read);
			return;
		}
		std::string location = resolve_redirect_location(req.url, response.location);
		if (location.size() > max_redirect_url_size)
		{
			c->fail(errors::invalid_redirection, operation_t::sock_read);
			return;
		}

		// A same-origin redirect becomes another stream. Unless the tracker is
		// local and SSRF mitigation is on: then a new connection's endpoint
		// filter checks the new path.
		bool const ssrf_check = c->m_man.settings().get_bool(settings_pack::ssrf_mitigation)
			&& (c->m_tracker_ip.is_unspecified() || is_local(c->m_tracker_ip));
		if (same_origin(req.url, location) && m_session->accepting_requests() && !ssrf_check)
		{
			++w->redirects;
			request next = req;
			next.url = std::move(location);
			if (next.auth.empty())
			{
				// keep the credentials from the original URL, like HTTP/1.1
				error_code parse_ec;
				next.auth = std::get<1>(parse_url_components(req.url, parse_ec));
			}
			c->sent_bytes(int(next.url.size()) + 100);
			submit(*w, *c, std::move(next));
			return;
		}

#if TORRENT_ABI_VERSION == 1
		// don't send credentials to another origin
		if (!same_origin(req.url, location)) c->m_req.auth.clear();
#endif
		fallback(*c, std::move(location));
		return;
	}

	if (ec)
	{
		c->on_response(ec, http_parser(), {});
		return;
	}

	// on_response() reads the status from an HTTP/1.1 parser. nghttp2 already
	// validated and decoded the response. Don't copy peer-controlled headers.
	std::string const header = "HTTP/1.1 " + std::to_string(response.status)
		+ " HTTP/2\r\nContent-Length: " + std::to_string(response.body.size()) + "\r\n\r\n";
	std::vector<char> buffer(header.begin(), header.end());
	buffer.insert(buffer.end(), response.body.begin(), response.body.end());
	http_parser parser;
	bool error = false;
	parser.incoming(buffer, error);
	c->on_response(error ? error_code(errors::http_parse_error) : error_code(), parser,
		span<char const>(buffer).subspan(std::ptrdiff_t(header.size())));
}

void http2_tracker::fallback(http_tracker_connection& c, std::string url)
{
	// Leave the group, so the root can finish while this waits, and queue
	// for a connection slot like any other HTTP tracker connection. It's
	// already in progress, so it goes ahead of connections not yet started,
	// behind other waiting fallbacks.
	auto& man = c.m_man;
	auto& queue = man.m_http_conns.get<0>();
	auto const pos = std::find_if(queue.begin(), queue.end(), [](auto const& e) {
		return !e.started && e.conn->m_http2_fallback.empty();
	});
	c.m_http2_fallback = std::move(url);
	complete_worker(c);
	c.m_http2_group.reset();
	tracker_manager::http_pool_key key;
	key.no_coalesce = ++man.m_http_unique;
	queue.insert(pos,
		tracker_manager::http_pool_entry{c.shared_from_this(), std::move(key), false});
	man.inc_queued_requests();
	man.start_next_queued();
}

void http2_tracker::complete_worker(http_tracker_connection const& c)
{
	auto const i = std::find_if(m_workers.begin(), m_workers.end(),
		[&](worker const& w) { return w.conn.get() == &c; });
	if (i == m_workers.end()) return;
	if (i->stream != 0) m_session->cancel(i->stream);
	m_workers.erase(i);
	schedule();
}

bool http2_tracker::prune(bool const keep_stopped)
{
	// closing a worker removes it from m_workers
	auto const workers = m_workers;
	for (auto const& w : workers)
	{
		if (!keep_stopped || w.conn->tracker_req().event != event_t::stopped)
			w.conn->close();
	}
	return !m_workers.empty();
}

void http2_tracker::close(http_tracker_connection& root)
{
	std::erase(root.m_man.m_idle_http2, &root);
	m_idle_timer.cancel();
	auto const workers = std::exchange(m_workers, {});
	for (auto const& w : workers) w.conn->close();
	m_session->close();
}

}

#endif
