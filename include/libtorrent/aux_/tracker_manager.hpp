/*

Copyright (c) 2015, Mikhail Titov
Copyright (c) 2004-2022, Arvid Norberg
Copyright (c) 2016, 2020-2021, Alden Torres
Copyright (c) 2016-2017, Steven Siloti
Copyright (c) 2020, Paul-Louis Ageneau
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_TRACKER_MANAGER_HPP_INCLUDED
#define TORRENT_TRACKER_MANAGER_HPP_INCLUDED

#include "libtorrent/config.hpp"

#include <vector>
#include <string>
#include <list>
#include <utility>
#include <cstdint>
#include <tuple>
#include <functional>
#include <memory>
#include <unordered_map>
#include <deque>
#include <cstddef>

#include "libtorrent/aux_/disable_warnings_push.hpp"
#include <boost/multi_index_container.hpp>
#include <boost/multi_index/sequenced_index.hpp>
#include <boost/multi_index/hashed_index.hpp>
#include <boost/multi_index/member.hpp>
#include <boost/multi_index/mem_fun.hpp>
#include "libtorrent/aux_/disable_warnings_pop.hpp"

#include "libtorrent/flags.hpp"
#include "libtorrent/socket.hpp"
#include "libtorrent/fwd.hpp"
#include "libtorrent/address.hpp"
#include "libtorrent/peer_id.hpp"
#include "libtorrent/aux_/peer.hpp" // peer_entry
#include "libtorrent/aux_/deadline_timer.hpp"
#include "libtorrent/aux_/union_endpoint.hpp"
#include "libtorrent/io_context.hpp"
#include "libtorrent/span.hpp"
#include "libtorrent/time.hpp"
#include "libtorrent/aux_/debug.hpp"
#include "libtorrent/error_code.hpp"
#include "libtorrent/aux_/listen_socket_handle.hpp"
#include "libtorrent/aux_/udp_socket.hpp"
#include "libtorrent/aux_/session_settings.hpp"
#include "libtorrent/aux_/ssl.hpp"
#include "libtorrent/tracker_event.hpp" // for event_t enum
#include "libtorrent/string_view.hpp"

#if TORRENT_USE_RTC
#include "libtorrent/aux_/rtc_signaling.hpp"
#endif

namespace libtorrent {

	struct counters;
#if TORRENT_USE_I2P
	class i2p_connection;
#endif
}

namespace libtorrent::aux {

	class tracker_manager;
	struct timeout_handler;
	struct session_logger;
	struct session_settings;
	struct resolver_interface;
	class http_tracker_connection;
#if defined TORRENT_USE_HTTP2 && TORRENT_USE_HTTP2
	struct http2_tracker;
#endif
	class udp_tracker_connection;
#if TORRENT_USE_RTC
	struct websocket_tracker_connection;
#endif

	// true if this build can dispatch the URL scheme of a tracker announce
	// URL, regardless of whether the tracker is actually reachable. Shared
	// by tracker_manager::queue_request() and torrent::tracker_supported()
	// so they can never disagree about which trackers are dispatchable.
	TORRENT_EXTRA_EXPORT bool is_tracker_protocol_supported(string_view url);

#if TORRENT_USE_RTC
	TORRENT_EXTRA_EXPORT bool is_websocket_tracker_url(string_view url);

	// neither WebRTC nor websocket tracker connections can be carried by any
	// of the supported proxies, so both are disabled when either peer or
	// tracker connections are proxied
	TORRENT_EXTRA_EXPORT bool webrtc_allowed(session_settings const& sett);
#endif

	using tracker_request_flags_t =
		flags::bitfield_flag<std::uint8_t, struct tracker_request_flags_tag>;

	struct TORRENT_EXTRA_EXPORT tracker_request
	{
		tracker_request() = default;

		static inline constexpr tracker_request_flags_t scrape_request = 0_bit;

		// affects interpretation of peers string in HTTP response
		// see parse_tracker_response()
		static inline constexpr tracker_request_flags_t i2p = 1_bit;

		// If set, this announce should be prioritized in the tracker queue.
		// This does not bypass concurrency caps; it only moves the request to
		// the front of the pending queue if we are at capacity.
		static constexpr tracker_request_flags_t high_priority = 2_bit;

		std::string url;
		std::string trackerid;
#if TORRENT_ABI_VERSION == 1
		std::string auth;
#endif

		std::shared_ptr<const ip_filter> filter;

		std::int64_t downloaded = -1;
		std::int64_t uploaded = -1;
		std::int64_t left = -1;
		std::int64_t corrupt = 0;
		std::int64_t redundant = 0;
		std::uint16_t listen_port = 0;
		event_t event = event_t::none;
		tracker_request_flags_t kind = {};

		std::uint32_t key = 0;
		int num_want = 0;
		std::vector<address_v6> ipv6;
		std::vector<address_v4> ipv4;
		sha1_hash info_hash;
		peer_id pid;

		aux::listen_socket_handle outgoing_socket;

		// set to true if the .torrent file this tracker announce is for is marked
		// as private (i.e. has the "priv": 1 key)
		bool private_torrent = false;

		// this is set to true if this request was triggered by a "manual" call to
		// scrape_tracker() or force_reannounce()
		bool triggered_manually = false;

#if TORRENT_USE_SSL
		ssl::context* ssl_ctx = nullptr;
#if defined TORRENT_USE_HTTP2 && TORRENT_USE_HTTP2 && defined TORRENT_SSL_PEERS
		// ssl_ctx belongs to the torrent, not the session
		bool torrent_ssl_context = false;
#endif
#endif
#if TORRENT_USE_I2P
		i2p_connection* i2pconn = nullptr;
#endif
#if TORRENT_USE_RTC
		std::vector<aux::rtc_offer> offers;
#endif
	};

	struct tracker_response
	{
		tracker_response()
			: interval(1800)
			, min_interval(1)
			, complete(-1)
			, incomplete(-1)
			, downloaders(-1)
			, downloaded(-1)
		{}

		// peers from the tracker, in various forms
		std::vector<peer_entry> peers;
		std::vector<ipv4_peer_entry> peers4;
		std::vector<ipv6_peer_entry> peers6;
#if TORRENT_USE_I2P
		std::vector<i2p_peer_entry> i2p_peers;
#endif
		// our external IP address (if the tracker responded with ti, otherwise
		// INADDR_ANY)
		address external_ip;

		// the tracker id, if it was included in the response, otherwise
		// an empty string
		std::string trackerid;

		// if the tracker returned an error, this is set to that error
		std::string failure_reason;

		// contains a warning message from the tracker, if included in
		// the response
		std::string warning_message;

		// re-announce interval, in seconds
		seconds32 interval;

		// the lowest force-announce interval
		seconds32 min_interval;

		// the number of seeds in the swarm
		int complete;

		// the number of downloaders in the swarm
		int incomplete;

		// if supported by the tracker, the number of actively downloading peers.
		// i.e. partial seeds. If not supported, -1
		int downloaders;

		// the number of times the torrent has been downloaded
		int downloaded;
	};

	struct TORRENT_EXTRA_EXPORT request_callback
	{
		friend class tracker_manager;
		request_callback() {}
		virtual ~request_callback() {}
		virtual void tracker_warning(tracker_request const& req
			, std::string const& msg) = 0;
		virtual void tracker_scrape_response(tracker_request const& /*req*/
			, int /*complete*/, int /*incomplete*/, int /*downloads*/
			, int /*downloaders*/) {}
		virtual void tracker_response(
			tracker_request const& req
			, address const& tracker_ip
			, std::list<address> const& ip_list
			, struct tracker_response const& response) = 0;
		virtual void tracker_request_error(
			tracker_request const& req
			, error_code const& ec
			, operation_t op
			, const std::string& msg
			, seconds32 retry_interval) = 0;
#if TORRENT_USE_RTC
		virtual void generate_rtc_offers(int count
			, std::function<void(error_code const&, std::vector<aux::rtc_offer>)> handler) = 0;
		virtual void on_rtc_offer(aux::rtc_offer const&) = 0;
		virtual void on_rtc_answer(aux::rtc_answer const&) = 0;
#endif
#ifndef TORRENT_DISABLE_LOGGING
		virtual bool should_log() const = 0;
		virtual void debug_log(const char* fmt, ...) const noexcept TORRENT_FORMAT(2,3) = 0;
#endif
	};

	struct TORRENT_EXTRA_EXPORT timeout_handler
		: std::enable_shared_from_this<timeout_handler>
	{
		explicit timeout_handler(io_context&);

		timeout_handler(timeout_handler const&) = delete;
		timeout_handler& operator=(timeout_handler const&) = delete;

		void set_timeout(int completion_timeout, int read_timeout);
		void restart_read_timeout();
		void cancel();
		bool cancelled() const { return m_abort; }

		virtual void on_timeout(error_code const& ec) = 0;
		virtual ~timeout_handler();

		auto get_executor() { return m_timeout.get_executor(); }

	private:

		void timeout_callback(error_code const&);

		int m_completion_timeout = 0;

		// used for timeouts
		// this is set when the request has been sent
		time_point m_start_time;

		// this is set every time something is received
		time_point m_read_time;

		// the asio async operation
		deadline_timer m_timeout;

		int m_read_timeout = 0;

		bool m_abort = false;
#if TORRENT_USE_ASSERTS
		int m_outstanding_timer_wait = 0;
#endif
	};

	struct TORRENT_EXTRA_EXPORT tracker_connection
		: timeout_handler
	{
		tracker_connection(tracker_manager& man
			, tracker_request req
			, io_context& ios
			, std::weak_ptr<request_callback> r);

		std::shared_ptr<request_callback> requester() const;
		~tracker_connection() override {}

		tracker_request const& tracker_req() const { return m_req; }

		void fail(error_code const& ec, operation_t op, char const* msg = ""
			, seconds32 interval = seconds32(0), seconds32 min_interval = seconds32(0));
		virtual void start() = 0;
		virtual void close() = 0;
		aux::listen_socket_handle const& bind_socket() const { return m_req.outgoing_socket; }
		void sent_bytes(int bytes);
		void received_bytes(int bytes);

		std::shared_ptr<tracker_connection> shared_from_this()
		{
			return std::static_pointer_cast<tracker_connection>(
				timeout_handler::shared_from_this());
		}

	protected:

		void fail_impl(error_code const& ec, operation_t op, std::string msg = std::string()
			, seconds32 interval = seconds32(0), seconds32 min_interval = seconds32(0));

		tracker_request m_req;
		std::weak_ptr<request_callback> m_requester;

		// true whenever m_req's outcome (success or error) has not yet been
		// reported to m_requester. fail_impl() clears it when it reports an
		// error; subclasses clear it wherever else they report m_req's
		// outcome. This is what makes fail_impl() and a subclass's own
		// success path mutually exclusive, even when fail() was posted (by
		// e.g. tracker_manager::abort_all_requests()) around the same time
		// the connection's own logic independently reported an outcome.
		bool m_req_pending = true;

		tracker_manager& m_man;
	};

	class TORRENT_EXTRA_EXPORT tracker_manager final
		: single_threaded
	{
	public:

		using send_fun_t = std::function<void(aux::listen_socket_handle const&
			, udp::endpoint const&
			, span<char const>
			, error_code&, aux::udp_send_flags_t)>;
		using send_fun_hostname_t = std::function<void(aux::listen_socket_handle const&
			, char const*, int
			, span<char const>
			, error_code&, aux::udp_send_flags_t)>;

		tracker_manager(send_fun_t send_fun
			, send_fun_hostname_t send_fun_hostname
			, counters& stats_counters
			, aux::resolver_interface& resolver
			, aux::session_settings const& sett
#if !defined TORRENT_DISABLE_LOGGING || TORRENT_USE_ASSERTS
			, aux::session_logger& ses
#endif
			);

		~tracker_manager();

		tracker_manager(tracker_manager const&) = delete;
		tracker_manager& operator=(tracker_manager const&) = delete;

		void queue_request(
			io_context& ios
			, tracker_request&& r
			, aux::session_settings const& sett
			, std::weak_ptr<request_callback> c
				= std::weak_ptr<request_callback>());
		void queue_request(
			io_context& ios
			, tracker_request const& r
			, aux::session_settings const& sett
			, std::weak_ptr<request_callback> c
				= std::weak_ptr<request_callback>()) = delete;
		void abort_all_requests(bool all = false);

		// marks the tracker manager as shutting down, without touching
		// existing connections. Call before torrents dispatch their final
		// "stopped" announces, so is_stopping() (and the write-only path
		// for stop announces) is already in effect for that first wave.
		// Idempotent; stop() also calls this.
		void begin_shutdown();
		void stop();

		void remove_request(aux::http_tracker_connection const* c);
		void remove_request(aux::udp_tracker_connection const* c);
#if TORRENT_USE_RTC
		void remove_request(aux::websocket_tracker_connection const* c);
#endif
		bool empty() const;
		int num_requests() const;

		void sent_bytes(int bytes);
		void received_bytes(int bytes);

		// track counters::num_queued_tracker_announces per individual pending
		// request, not per pool entry: called when a request starts waiting
		// (queued behind the concurrency cap, or coalesced as a follower
		// behind an in-flight request on a shared connection) and stops
		// waiting (dispatched, dropped, or promoted), respectively.
		void inc_queued_requests();
		void dec_queued_requests();

		void incoming_error(error_code const& ec, udp::endpoint const& ep);
		bool incoming_packet(udp::endpoint const& ep, span<char const> buf);

		// this is only used for SOCKS packets, since
		// they may be addressed to hostname
		bool incoming_packet(string_view hostname, span<char const> buf);

		void update_transaction_id(
			std::shared_ptr<aux::udp_tracker_connection> c
			, std::uint32_t tid);

		aux::session_settings const& settings() const { return m_settings; }
		aux::resolver_interface& host_resolver() { return m_host_resolver; }
		bool is_stopping() const { return m_abort; }

		void send_hostname(aux::listen_socket_handle const& sock
			, char const* hostname, int port, span<char const> p
			, error_code& ec, aux::udp_send_flags_t flags = {});

		void send(aux::listen_socket_handle const& sock
			, udp::endpoint const& ep, span<char const> p
			, error_code& ec, aux::udp_send_flags_t flags = {});

	private:
#if defined TORRENT_USE_HTTP2 && TORRENT_USE_HTTP2
		friend struct http2_tracker;
		// idle HTTP/2 connections, oldest first
		std::vector<http_tracker_connection*> m_idle_http2;
#endif

		// maps transactionid to the udp_tracker_connection
		// These must use shared_ptr to avoid a dangling reference
		// if a connection is erased while a timeout event is in the queue
		std::unordered_map<std::uint32_t, std::shared_ptr<aux::udp_tracker_connection>> m_udp_conns;

		// identifies a tracker server that announces/scrapes can share a single
		// keep-alive connection to. It must capture everything that determines
		// which socket the request would use: the origin host/port/scheme, the
		// outgoing (bind) socket, the proxy, and -- since they are per-torrent --
		// the SSL context and i2p connection. ssl_ctx / i2p_conn are stored as
		// type-erased pointers (identity only) to keep this header light.
		struct http_pool_key
		{
			std::string hostname;
			aux::listen_socket_handle bind;
			std::string proxy_hostname;
			void const* ssl_ctx = nullptr;
			void const* i2p_conn = nullptr;
			// non-zero makes this key unique, so the request is never coalesced
			// with another. Used for requests we can't reliably key (e.g. a URL
			// that fails to parse), which must each get their own connection.
			std::uint64_t no_coalesce = 0;
			std::uint16_t port = 0;
			std::uint16_t proxy_port = 0;
			settings_pack::proxy_type_t proxy_type = settings_pack::none;
			bool ssl = false;
			// true if the tracker_manager was already shutting down
			// (tracker_manager::is_stopping()) when this key was computed. Once
			// shutting down, queue_request() only ever admits event::stopped
			// requests (see its m_abort guard), so this is equivalent to "is a
			// stop announce" for any request reaching make_pool_key() at that
			// point. It exists so shutdown announces get their own, fresh,
			// write-only connection instead of coalescing onto a connection
			// that was opened before shutdown began; in steady state this is
			// false and stopped events share the regular connection.
			bool is_shutdown = false;

			bool operator==(http_pool_key const& o) const = default;
		};

		struct http_pool_key_hash
		{
			std::size_t operator()(http_pool_key const& k) const;
		};

		struct http_pool_entry
		{
			std::shared_ptr<aux::http_tracker_connection> conn;
			http_pool_key key;
			bool started = false;

			// the connection's identity, used by index 2 below
			aux::http_tracker_connection const* connection() const { return conn.get(); }
		};

		using http_pool_t = boost::multi_index::multi_index_container<http_pool_entry,
			boost::multi_index::indexed_by<
				// index 0: queue order (started entries and the pending queue)
				boost::multi_index::sequenced<>,
				// index 1: look up the connection to a given server (whether
				// started or still queued) so a new request can coalesce onto it
				boost::multi_index::hashed_unique<boost::multi_index::member<http_pool_entry,
													  http_pool_key,
													  &http_pool_entry::key>,
					http_pool_key_hash>,
				// index 2: look up an entry by its connection pointer, for
				// remove_request()
				boost::multi_index::hashed_unique<boost::multi_index::const_mem_fun<http_pool_entry,
					aux::http_tracker_connection const*,
					&http_pool_entry::connection>>>>;

		// build the host key for a request (origin host from the URL, bind
		// socket, proxy, ssl/i2p context). A request whose URL does not parse
		// gets a unique key so it is never coalesced.
		http_pool_key make_pool_key(tracker_request const& req);

		// start the oldest not-yet-started queued connection, if below the
		// concurrency limit.
		void start_next_queued();

		// all HTTP tracker connections, both started (open socket) and queued.
		// At most one entry per server (host key); same-server requests coalesce
		// onto a single connection.
		http_pool_t m_http_conns;

		// number of started entries in m_http_conns, bounded by
		// settings_pack::max_concurrent_http_announces.
		int m_num_started_http = 0;

		// monotonic counter handing out unique no_coalesce values for requests
		// that must not be coalesced (see http_pool_key::no_coalesce).
		std::uint64_t m_http_unique = 0;

#if TORRENT_USE_RTC
		// websocket connections by URL
		std::unordered_map<std::string, std::shared_ptr<aux::websocket_tracker_connection>> m_websocket_conns;
#endif

		send_fun_t m_send_fun;
		send_fun_hostname_t m_send_fun_hostname;
		aux::resolver_interface& m_host_resolver;
		aux::session_settings const& m_settings;
		counters& m_stats_counters;
		bool m_abort = false;
#if !defined TORRENT_DISABLE_LOGGING || TORRENT_USE_ASSERTS
		aux::session_logger& m_ses;
#endif
	};
}

#endif // TORRENT_TRACKER_MANAGER_HPP_INCLUDED
