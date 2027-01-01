/*

Copyright (c) 2019 Paul-Louis Ageneau
Copyright (c) 2020-2021, Alden Torres
Copyright (c) 2020-2021, Arvid Norberg
Copyright (c) 2020-2021, Paul-Louis Ageneau
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/config.hpp" // for TORRENT_USE_RTC

#if TORRENT_USE_RTC

#include "libtorrent/aux_/escape_string.hpp"
#include "libtorrent/aux_/ip_helpers.hpp"
#include "libtorrent/aux_/parse_url.hpp"
#include "libtorrent/error.hpp"
#include "libtorrent/aux_/session_settings.hpp"
#include "libtorrent/aux_/websocket_tracker_connection.hpp"
#include "libtorrent/aux_/utf8.hpp"
#include "libtorrent/aux_/io_bytes.hpp"
#include "libtorrent/ip_filter.hpp"
#include "libtorrent/socket.hpp"
#include "libtorrent/aux_/socket_io.hpp"
#include "libtorrent/aux_/scope_end.hpp"
#include "libtorrent/span.hpp"
#include "libtorrent/aux_/tracker_manager.hpp"

#include "libtorrent/aux_/disable_warnings_push.hpp"
#include <boost/system/system_error.hpp>
#include <boost/json.hpp>
#ifdef BOOST_JSON_HEADER_ONLY
#include <boost/json/src.hpp>
#endif
#include "libtorrent/aux_/disable_warnings_pop.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio> // for snprintf
#include <exception>
#include <functional>
#include <list>
#include <locale>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace libtorrent::aux {

using namespace std::placeholders;
using namespace std::chrono_literals;
namespace errc = boost::system::errc;
namespace error = boost::asio::error;
namespace json = boost::json;

namespace {

// Overload for JSON strings
std::string utf8_latin1(json::string const& sv)
{
	return aux::utf8_latin1(std::string_view{sv.data(), sv.size()});
}

void report_error(std::weak_ptr<request_callback> const& cb,
	tracker_request const& req,
	error_code const& ec,
	operation_t const op)
{
	if (auto c = cb.lock())
		c->tracker_request_error(req, ec, op, ec.message(), seconds32(120));
}
}

websocket_tracker_connection::websocket_tracker_connection(io_context& ios,
	tracker_manager& man,
	tracker_request const& req,
	std::weak_ptr<request_callback> cb)
	: tracker_connection(man, req, ios, cb)
	, m_io_context(ios)
{
	queue_request(req, std::move(cb));
}

void websocket_tracker_connection::start()
{
	// at most one stream is opened per connection, so the buffers can't be
	// shared with a previous stream's outstanding operations. Once close() has
	// run, tracker_manager creates a new connection instead
	TORRENT_ASSERT(!cancelled() && !m_websocket);
	if (cancelled() || m_websocket)
		return;

	auto const& settings = m_man.settings();
	auto const& req = tracker_req();
	// always the session's context, see session_impl::queue_tracker_request()
	m_websocket =
		std::make_shared<aux::websocket_stream>(m_io_context, m_man.host_resolver(), req.ssl_ctx);

	// in anonymous mode we omit the user agent to mitigate fingerprinting of
	// the client. Private torrents is an exception because some private
	// trackers may require the user agent
	std::string const user_agent = settings.get_bool(settings_pack::anonymous_mode)
			&& !req.private_torrent ? "" : settings.get_str(settings_pack::user_agent);
	m_websocket->set_user_agent(user_agent);
	m_websocket->set_endpoint_filter(
		std::bind(&websocket_tracker_connection::on_filter, shared_from_this(), _1));

#ifndef TORRENT_DISABLE_LOGGING
	if (auto cb = requester())
		cb->debug_log("*** WEBSOCKET_TRACKER_CONNECT [ url: %s ]", req.url.c_str());
#endif

	ADD_OUTSTANDING_ASYNC("websocket_tracker_connection::on_connect");
	m_websocket->async_connect(
		req.url, std::bind(&websocket_tracker_connection::on_connect, shared_from_this(), _1));
}

// the websocket handshake is an HTTP GET request for the tracker URL's path
// and query string, so websocket trackers are subject to the same
// restrictions as HTTP trackers (see http_tracker_connection::on_filter()).
// With ssrf_mitigation enabled, a tracker on the local host may only be sent
// the conventional tracker path
error_code websocket_tracker_connection::on_filter(std::vector<tcp::endpoint>& endpoints)
{
	auto const& req = tracker_req();
	if (m_man.settings().get_bool(settings_pack::ssrf_mitigation)
		&& std::any_of(endpoints.begin(), endpoints.end(), [](tcp::endpoint const& ep) {
			   return aux::is_local_host(ep.address());
		   }))
	{
		error_code ec;
		std::string path;
		std::tie(std::ignore, std::ignore, std::ignore, std::ignore, path) =
			parse_url_components(req.url, ec);
		if (ec)
			return ec;

		// websocket trackers are conventionally served at the root, so "/" is
		// allowed on top of the conventional announce path
		if (!path.empty() && path != "/" && !aux::is_local_host_path(path))
		{
			endpoints.erase(std::remove_if(endpoints.begin(),
								endpoints.end(),
								[](tcp::endpoint const& ep) {
									return aux::is_local_host(ep.address());
								}),
				endpoints.end());
			if (endpoints.empty())
				return errors::ssrf_mitigation;
		}
	}

	if (req.filter)
	{
		endpoints.erase(std::remove_if(endpoints.begin(),
							endpoints.end(),
							[&](tcp::endpoint const& ep) {
								return req.filter->access(ep.address()) == ip_filter::blocked;
							}),
			endpoints.end());
	}

	// if every endpoint was removed, websocket_stream fails the connection
	// with banned_by_ip_filter
	return {};
}

void websocket_tracker_connection::close()
{
	// no specific failure triggered this (e.g. session shutdown)
	close(error::operation_aborted, operation_t::unknown);
}

void websocket_tracker_connection::close(error_code const& ec, operation_t const op)
{
	// fail_impl() follows up with another close()
	if (cancelled())
		return;
	cancel();

	if (m_websocket)
	{
		m_websocket->close();
		m_websocket.reset();
	}

	while (!m_pending.empty())
	{
		auto [msg, callback] = std::move(m_pending.front());
		m_pending.pop_front();
		if (callback.lock())
		{
			// only tracker_request messages ever carry a non-empty
			// callback (queue_answer() always passes an empty one). These
			// were never sent, so they were aborted rather than failed,
			// regardless of what ec/op close() was called with.
			auto const* req = std::get_if<tracker_request>(&msg);
			TORRENT_ASSERT(req);
			report_error(callback, *req, error::operation_aborted, operation_t::unknown);
		}
	}

	// any request still marked pending here never got a response. This is
	// the only place that reports it, whether it's the connection's
	// current request or another torrent multiplexed onto this same
	// connection. Unlike m_pending above, these were actually sent, so
	// they genuinely experienced ec/op (the reason this connection is
	// closing) rather than merely being aborted.
	for (auto& e : m_callbacks)
	{
		if (!e.second.pending)
			continue;
		e.second.pending = false;
		report_error(e.second.cb, e.second.req, ec, op);
	}

	m_callbacks.clear();
	m_offer_quota.clear();
	m_man.remove_request(this);
}

bool websocket_tracker_connection::is_started() const
{
	return m_websocket && (m_websocket->is_open() || m_websocket->is_connecting());
}

bool websocket_tracker_connection::is_open() const
{
	return m_websocket && m_websocket->is_open();
}

bool websocket_tracker_connection::prune_non_stopped_requests()
{
	error_code const ec = errors::announce_skipped;
	bool has_stopped = false;

	// a request_callback may queue a new request on this connection, so
	// report only once both containers are no longer being iterated
	std::vector<std::pair<std::weak_ptr<request_callback>, tracker_request>> to_abort;
	// with the storage reserved, the compaction pass cannot throw, so
	// m_pending is never left partially compacted
	static_assert(std::is_nothrow_move_constructible_v<decltype(to_abort)::value_type>);
	static_assert(std::is_nothrow_move_assignable_v<decltype(m_pending)::value_type>);
	to_abort.reserve(m_pending.size() + m_callbacks.size());

	// erasing is the common case, so compact in one pass rather than paying
	// for an O(n) shift on every deque::erase() of a single element.
	// std::remove_if() would not allow moving the pruned entries out
	auto out = m_pending.begin();
	for (auto it = m_pending.begin(); it != m_pending.end(); ++it)
	{
		auto& [msg, cb] = *it;
		auto* const req = std::get_if<tracker_request>(&msg);
		if (req && req->event != event_t::stopped)
		{
			to_abort.emplace_back(std::move(cb), std::move(*req));
			continue;
		}
		if (req)
			has_stopped = true;
		if (it != out)
			*out = std::move(*it);
		++out;
	}
	m_pending.erase(out, m_pending.end());

	for (auto it = m_callbacks.begin(); it != m_callbacks.end();)
	{
		if (!it->second.pending)
		{
			++it;
			continue;
		}
		if (it->second.req.event == event_t::stopped)
		{
			has_stopped = true;
			++it;
			continue;
		}

		to_abort.emplace_back(std::move(it->second.cb), std::move(it->second.req));
		it = m_callbacks.erase(it);
	}

	for (auto const& [cb, req] : to_abort)
		report_error(cb, req, ec, operation_t::bittorrent);

	return has_stopped;
}

void websocket_tracker_connection::queue_request(tracker_request req, std::weak_ptr<request_callback> cb)
{
	// close() removes this connection from tracker_manager, so no more
	// requests are routed to it
	TORRENT_ASSERT(!cancelled());
	m_pending.emplace_back(tracker_message{std::move(req)}, cb);
	if (is_open()) send_pending();
}

void websocket_tracker_connection::queue_answer(tracker_answer ans)
{
	if (cancelled())
		return;
	m_pending.emplace_back(tracker_message{std::move(ans)}, std::weak_ptr<request_callback>{});
	if (is_open()) send_pending();
}

void websocket_tracker_connection::send_pending()
{
	if (m_sending || m_pending.empty()) return;

	m_sending = true;

	auto [msg, callback] = std::move(m_pending.front());
	m_pending.pop_front();

	std::visit(
		[this, cb = callback](auto const& m) {
			// record every sent request, even ones whose callback has
			// already expired, so m_callbacks always reflects whether the
			// connection's current request is still pending (used by
			// prune_non_stopped_requests()); a dead callback just means
			// nothing is invoked when its outcome is reported.
			if constexpr (std::is_same_v<std::decay_t<decltype(m)>, tracker_request>)
			{
			// torrent invariants ensure at most one request per info_hash
			// is ever in flight at a time, so this must never overwrite a
			// still-pending entry
#if TORRENT_USE_ASSERTS
				auto const existing = m_callbacks.find(m.info_hash);
				TORRENT_ASSERT(existing == m_callbacks.end() || !existing->second.pending);
#endif
				m_callbacks[m.info_hash] = callback_entry{cb, m};
			}

			if (cb.lock())
				m_requester = cb;

			do_send(m);
		},
		msg);
}

void websocket_tracker_connection::do_send(tracker_request const& req)
{
	m_req = req;
	m_offer_quota[req.info_hash] = req.num_want;

	json::object payload;
	payload["action"] = "announce";
	payload["info_hash"] = latin1_utf8(req.info_hash);
	payload["uploaded"] = req.uploaded;
	payload["downloaded"] = req.downloaded;
	payload["left"] = req.left;
	payload["corrupt"] = req.corrupt;
	payload["numwant"] = req.num_want;

	char str_key[9];
	std::snprintf(str_key, sizeof(str_key), "%08X", req.key);
	payload["key"] = str_key;

	if (req.event != event_t::none)
	{
		static const char* event_string[] = { "completed", "started", "stopped", "paused" };
		int event_index = static_cast<int>(req.event) - 1;
		TORRENT_ASSERT(event_index >= 0 && event_index < 4);
		payload["event"] = event_string[event_index];
	}

	payload["peer_id"] = latin1_utf8(req.pid);

	json::array &offers_array = payload["offers"].emplace_array();
	for (auto const& offer : req.offers)
	{
		json::object payload_offer;
		payload_offer["offer_id"] = latin1_utf8(offer.id);
		json::object &obj = payload_offer["offer"].emplace_object();
		obj["type"] = "offer";
		obj["sdp"] = offer.sdp;
		offers_array.emplace_back(std::move(payload_offer));
	}

	m_write_data = json::serialize(payload);

#ifndef TORRENT_DISABLE_LOGGING
	if (auto cb = requester())
		cb->debug_log("*** WEBSOCKET_TRACKER_WRITE [ size: %ld, data: %s ]",
			long(m_write_data.size()),
			m_write_data.c_str());
#endif

	ADD_OUTSTANDING_ASYNC("websocket_tracker_connection::on_write");
	m_websocket->async_write(boost::asio::const_buffer(m_write_data.data(), m_write_data.size()),
		std::bind(&websocket_tracker_connection::on_write, shared_from_this(), _1, _2));
}

void websocket_tracker_connection::do_send(tracker_answer const& ans)
{
	if (!is_open()) return;

	json::object payload;
	payload["action"] = "announce";
	payload["info_hash"] = latin1_utf8(ans.info_hash);
	payload["offer_id"] = latin1_utf8(ans.answer.offer_id);
	payload["to_peer_id"] = latin1_utf8(ans.answer.pid);
	payload["peer_id"] =  latin1_utf8(ans.pid);
	json::object &obj = payload["answer"].emplace_object();
	obj["type"] = "answer";
	obj["sdp"] = ans.answer.sdp;

	m_write_data = json::serialize(payload);

#ifndef TORRENT_DISABLE_LOGGING
	if (auto cb = requester())
		cb->debug_log("*** WEBSOCKET_TRACKER_WRITE [ size: %ld, data: %s ]",
			long(m_write_data.size()),
			m_write_data.c_str());
#endif

	ADD_OUTSTANDING_ASYNC("websocket_tracker_connection::on_write");
	m_websocket->async_write(boost::asio::const_buffer(m_write_data.data(), m_write_data.size()),
		std::bind(&websocket_tracker_connection::on_write, shared_from_this(), _1, _2));
}

void websocket_tracker_connection::do_read()
{
	if (!is_open()) return;

	// Can be replaced by m_read_buffer.clear() with boost 1.70+
	if (m_read_buffer.size() > 0)
		m_read_buffer.consume(m_read_buffer.size());

	ADD_OUTSTANDING_ASYNC("websocket_tracker_connection::on_read");
	m_websocket->async_read(m_read_buffer,
		std::bind(&websocket_tracker_connection::on_read, shared_from_this(), _1, _2));
}

void websocket_tracker_connection::on_timeout(error_code const& ec)
{
	// No async
	if (ec)
	{
		fail(ec, operation_t::sock_read);
		return;
	}

#ifndef TORRENT_DISABLE_LOGGING
	if (auto cb = requester())
		cb->debug_log("*** WEBSOCKET_TRACKER_TIMEOUT [ url: %s ]", tracker_req().url.c_str());
#endif

	fail(error_code(error::timed_out), operation_t::sock_read);
	close(error_code(error::timed_out), operation_t::sock_read);
}

void websocket_tracker_connection::on_connect(error_code const& ec)
{
	COMPLETE_ASYNC("websocket_tracker_connection::on_connect");
	if (cancelled())
		return;

	if (ec)
	{
		fail(ec, operation_t::connect);
		close(ec, operation_t::connect);
		return;
	}

	send_pending();
	do_read();
}

void websocket_tracker_connection::on_read(error_code ec, std::size_t /* bytes_read */)
{
	COMPLETE_ASYNC("websocket_tracker_connection::on_read");
	if (cancelled())
		return;

	auto reissue_read = aux::scope_end([this] { do_read(); });
	if (ec)
	{
		reissue_read.disarm();
		if (ec != websocket::error::closed)
		{
			fail(ec, operation_t::sock_read);
			close(ec, operation_t::sock_read);
		}
		else
		{
			close();
		}
		return;
	}

	auto const& buf = m_read_buffer.data();

#ifndef TORRENT_DISABLE_LOGGING
	std::string str(static_cast<char const*>(buf.data()), buf.size());
	if (auto cb = requester())
		cb->debug_log("*** WEBSOCKET_TRACKER_READ [ size: %ld, data: %s ]", long(str.size()), str.c_str());
#endif

	auto ret = parse_websocket_tracker_response({static_cast<char const*>(buf.data()), long(buf.size())}, ec);
	if (ec)
	{
		reissue_read.disarm();
#ifndef TORRENT_DISABLE_LOGGING
		if (auto cb = requester())
		{
			TORRENT_ASSERT(std::holds_alternative<std::string>(ret));
			cb->debug_log("*** WEBSOCKET_TRACKER_READ [ ERROR: %s ]", std::get<std::string>(ret).c_str());
		}
#endif
		fail(ec, operation_t::handshake);
		close(ec, operation_t::handshake);
		return;
	}

	TORRENT_ASSERT(std::holds_alternative<websocket_tracker_response>(ret));
	auto response = std::move(std::get<websocket_tracker_response>(ret));

	if (!response.info_hash)
	{
#ifndef TORRENT_DISABLE_LOGGING
		if (auto cb = requester())
			cb->debug_log("*** WEBSOCKET_TRACKER_READ [ ignoring failure reason without an "
						  "info_hash: %s ]",
				response.failure_reason.c_str());
#endif
		return;
	}

	auto const& info_hash = *response.info_hash;

	std::shared_ptr<request_callback> cb;
	auto const cit = m_callbacks.find(info_hash);
	if (cit != m_callbacks.end())
		cb = cit->second.cb.lock();

	if (!cb)
	{
#ifndef TORRENT_DISABLE_LOGGING
		if (auto cb_ = requester())
			cb_->debug_log("*** WEBSOCKET_TRACKER_READ [ warning: no callback for info_hash ]");
#endif
		m_callbacks.erase(info_hash);
		m_offer_quota.erase(info_hash);
		return;
	}

	if (!response.failure_reason.empty())
	{
		// a failure reason only represents the outcome of an outstanding
		// announce. Otherwise it may be a stale response to an announce
		// we no longer track.
		if (cit->second.pending)
		{
			// mark it so close() won't also report an error for it
			cit->second.pending = false;

			cb->tracker_request_error(cit->second.req,
				errors::tracker_failure,
				operation_t::bittorrent,
				response.failure_reason,
				120s);
		}
		return;
	}

	if (response.offer)
	{
		auto const quota = m_offer_quota.find(info_hash);
		if (quota != m_offer_quota.end() && quota->second > 0)
		{
			--quota->second;

			response.offer->answer_callback = [hash = info_hash,
												  self = shared_from_this(),
												  id = response.offer->id,
												  pid = response.offer->pid](
												  peer_id const& local_pid,
												  aux::rtc_answer const& answer) {
				self->queue_answer({std::move(hash), std::move(local_pid), std::move(answer)});
			};

			cb->on_rtc_offer(*response.offer);
		}
	}

	if (response.answer)
	{
		cb->on_rtc_answer(*response.answer);
	}

	if (response.resp && cit->second.pending)
	{
		response.resp->interval = std::max(response.resp->interval,
			seconds32{m_man.settings().get_int(settings_pack::min_websocket_announce_interval)});

		// this request's outcome has just been reported to its
		// requester; mark it so close() won't also report an error
		// for it.
		cit->second.pending = false;

		cb->tracker_response(cit->second.req, {}, {}, *response.resp);
	}
}

void websocket_tracker_connection::on_write(error_code const& ec, std::size_t /* bytes_written */)
{
	COMPLETE_ASYNC("websocket_tracker_connection::on_write");
	if (cancelled())
		return;

	m_write_data.clear();
	m_sending = false;
	if (ec)
	{
		fail(ec, operation_t::sock_write);
		close(ec, operation_t::sock_write);
		return;
	}

	// Continue sending
	send_pending();
}

void websocket_tracker_connection::fail(error_code const& ec, operation_t const op)
{
	// suppress tracker_connection::fail_impl()'s own report: it would
	// report m_req to requester(), but this connection multiplexes several
	// torrents' requests, so m_req may not even belong to the torrent whose
	// outcome this is. Callers follow fail() with close(ec, op), which
	// reports every still-pending m_callbacks entry using each request's
	// own stored data and the real ec/op, superseding fail_impl()'s report
	// (and its generic, no-args close()) entirely.
	m_req_pending = false;

	tracker_connection::fail(ec, op, ec.message().c_str(), seconds32{120}, seconds32{120});
}

TORRENT_EXTRA_EXPORT std::variant<websocket_tracker_response, std::string>
parse_websocket_tracker_response(span<char const> message, error_code& ec) try
{
	json::object payload = json::parse({message.data(), size_t(message.size())}).as_object();

	auto it_info_hash = payload.find("info_hash");
	if (it_info_hash == payload.end())
	{
		// Trackers may send a failure reason when they cannot parse a request.
		// Without an info_hash, the response cannot be correlated to an announce.
		if (auto it = payload.find("failure reason");
			it != payload.end() && it->value().is_string())
		{
			websocket_tracker_response response;
			auto const& reason = it->value().as_string();
			response.failure_reason.assign(reason.data(), reason.size());
			return response;
		}

		ec = error_code(errors::invalid_tracker_response);
		return "no info hash in message";
	}

	auto const raw_info_hash = utf8_latin1(it_info_hash->value().as_string());
	if (raw_info_hash.size() != 20)
	{
		ec = error_code(errors::invalid_tracker_response);
		return "invalid info hash size " + std::to_string(raw_info_hash.size());
	}

	websocket_tracker_response response;
	response.info_hash = sha1_hash(span<char const>{raw_info_hash.data(), 20});

	if (auto it = payload.find("offer"); it != payload.end())
	{
		json::object& payload_offer = it->value().as_object();
		auto const& sdp = payload_offer["sdp"].as_string();
		if (sdp.size() > aux::RTC_MAX_SDP_SIZE)
		{
			ec = error_code(errors::invalid_tracker_response);
			return "offer SDP too large";
		}
		auto id = utf8_latin1(payload["offer_id"].as_string());
		auto pid = utf8_latin1(payload["peer_id"].as_string());
		if (id.size() != aux::RTC_OFFER_ID_LEN)
		{
			ec = error_code(errors::invalid_tracker_response);
			return "invalid offer_id size " + std::to_string(id.size());
		}
		if (pid.size() != 20)
		{
			ec = error_code(errors::invalid_tracker_response);
			return "invalid peer_id size " + std::to_string(pid.size());
		}

		aux::rtc_offer_id oid;
		std::copy(id.begin(), id.end(), oid.begin());
		response.offer.emplace(aux::rtc_offer{std::move(oid), peer_id(pid), {sdp.data(), sdp.size()}, nullptr});
	}

	if (auto it = payload.find("answer"); it != payload.end())
	{
		json::object& payload_answer = it->value().as_object();
		auto const& sdp = payload_answer["sdp"].as_string();
		if (sdp.size() > aux::RTC_MAX_SDP_SIZE)
		{
			ec = error_code(errors::invalid_tracker_response);
			return "answer SDP too large";
		}
		auto id = utf8_latin1(payload["offer_id"].as_string());
		auto pid = utf8_latin1(payload["peer_id"].as_string());
		if (id.size() != aux::RTC_OFFER_ID_LEN)
		{
			ec = error_code(errors::invalid_tracker_response);
			return "invalid offer_id size " + std::to_string(id.size());
		}
		if (pid.size() != 20)
		{
			ec = error_code(errors::invalid_tracker_response);
			return "invalid peer_id size " + std::to_string(pid.size());
		}

		aux::rtc_offer_id oid;
		std::copy(id.begin(), id.end(), oid.begin());
		response.answer.emplace(aux::rtc_answer{std::move(oid), peer_id(pid), {sdp.data(), sdp.size()}});
	}

	if (auto it = payload.find("failure reason"); it != payload.end())
	{
		auto const& reason = it->value().as_string();
		response.failure_reason.assign(reason.data(), reason.size());
	}

	if (payload.find("interval") != payload.end())
	{
		tracker_response& resp = response.resp.emplace();

		if (auto it = payload.find("interval"); it != payload.end())
			// the intervals are 32 bit second counts that are added to the
			// current time. Limit them to a week, to not overflow
			resp.interval = seconds32{std::clamp(
				it->value().as_int64(), std::int64_t(0), std::int64_t(7 * 24 * 60 * 60))};
		else
			resp.interval = seconds32{120};

		if (auto it = payload.find("min_interval"); it != payload.end())
			resp.min_interval = seconds32{std::clamp(
				it->value().as_int64(), std::int64_t(0), std::int64_t(7 * 24 * 60 * 60))};
		else
			resp.min_interval = seconds32{60};

		if (auto it = payload.find("complete"); it != payload.end())
			resp.complete = int(it->value().as_int64());
		else
			resp.complete = -1;

		if (auto it = payload.find("incomplete"); it != payload.end())
			resp.incomplete = int(it->value().as_int64());
		else
			resp.incomplete = -1;

		if (auto it = payload.find("downloaded"); it != payload.end())
			resp.downloaded = int(it->value().as_int64());
		else
			resp.downloaded = -1;
	}

	return response;
}
catch(boost::system::system_error const& e)
{
	ec = error_code(errors::invalid_tracker_response);
	return e.code().message();
}
catch(std::system_error const& e)
{
	ec = error_code(errors::invalid_tracker_response);
	return e.code().message();
}
catch(std::exception const& e)
{
	ec = error_code(errors::invalid_tracker_response);
	return std::string(e.what());
}

}

#endif // TORRENT_USE_RTC
