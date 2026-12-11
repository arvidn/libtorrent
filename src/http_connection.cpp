/*

Copyright (c) 2007-2022, Arvid Norberg
Copyright (c) 2015, Mikhail Titov
Copyright (c) 2016-2018, 2020-2021, Alden Torres
Copyright (c) 2016, Andrei Kurushin
Copyright (c) 2017, Jan Berkel
Copyright (c) 2017, Steven Siloti
Copyright (c) 2019, patch3proxyheaders915360
Copyright (c) 2020, Paul-Louis Ageneau
Copyright (c) 2022, AlexeyKhrolenko
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/aux_/http_connection.hpp"
#include "libtorrent/aux_/escape_string.hpp"
#include "libtorrent/aux_/instantiate_connection.hpp"
#include "libtorrent/gzip.hpp"
#include "libtorrent/aux_/parse_url.hpp"
#include "libtorrent/socket.hpp"
#include "libtorrent/aux_/socket_type.hpp" // for async_shutdown
#include "libtorrent/aux_/resolver_interface.hpp"
#include "libtorrent/aux_/bind_to_device.hpp"
#include "libtorrent/settings_pack.hpp"
#include "libtorrent/aux_/time.hpp"
#include "libtorrent/aux_/random.hpp"
#include "libtorrent/aux_/debug.hpp"
#include "libtorrent/time.hpp"
#include "libtorrent/io_context.hpp"
#include "libtorrent/i2p_stream.hpp"
#include "libtorrent/aux_/ip_helpers.hpp"
#include "libtorrent/aux_/ssl.hpp"
#include "libtorrent/aux_/string_util.hpp"

#include <functional>
#include <string>
#include <algorithm>
#include <sstream>

using namespace std::placeholders;

namespace libtorrent::aux {

namespace {

// redirects to URLs longer than this are rejected
constexpr std::size_t max_redirect_url_size = 4096;

// true when an HTTP-type proxy is expected to resolve "hostname" itself,
// via the hostname embedded in the CONNECT request. This only applies to
// SSL; the plaintext case doesn't use a CONNECT tunnel at all, so the
// hostname never needs to be forwarded this way (see http_connection::start()).
bool proxy_hostname_via_http_connect(aux::proxy_settings const& ps, bool const ssl)
{
	return ps.proxy_hostnames
		&& (ps.type == settings_pack::http || ps.type == settings_pack::http_pw) && ssl;
}

}

http_connection::http_connection(io_context& ios,
	aux::resolver_interface& resolver,
	http_handler handler,
	int max_bottled_buffer_size,
	http_connect_handler ch,
	http_filter_handler fh,
	hostname_filter_handler hfh
#if TORRENT_USE_SSL
	,
	std::weak_ptr<ssl::context> ssl_ctx
#endif
	)
	: m_ios(ios)
	, m_next_ep(0)
#if TORRENT_USE_SSL
	, m_ssl_ctx(std::move(ssl_ctx))
#endif
#if TORRENT_USE_I2P
	, m_i2p_conn(nullptr)
#endif
	, m_resolver(resolver)
	, m_handler(std::move(handler))
	, m_connect_handler(std::move(ch))
	, m_filter_handler(std::move(fh))
	, m_hostname_filter_handler(std::move(hfh))
	, m_timer(ios)
	, m_completion_timeout(seconds(5))
	, m_last_receive(aux::time_now())
	, m_start_time(aux::time_now())
	, m_read_pos(0)
	, m_redirects(5)
	, m_max_bottled_buffer_size(max_bottled_buffer_size)
	, m_port(0)
{
	TORRENT_ASSERT(m_handler);
}

http_connection::~http_connection() = default;

void http_connection::get(std::string const& url,
	time_duration timeout,
	aux::proxy_settings const* ps,
	int handle_redirects,
	std::string const& user_agent,
	std::optional<bind_info_t> const& bind_addr,
	aux::resolver_flags const resolve_flags,
	std::string const& auth_,
#if TORRENT_USE_I2P
	i2p_connection* i2p_conn,
#endif
	bool const keep_alive,
	bool const write_only)
{
	m_user_agent = user_agent;
	m_resolve_flags = resolve_flags;
	m_keep_alive = keep_alive;
	set_write_only(write_only);

	error_code ec;

	auto [protocol, auth, hostname, port, path]
		= parse_url_components(url, ec);

	if (auth.empty()) auth = auth_;

	m_auth = auth;

	int default_port = protocol == "https" ? 443 : 80;
	if (port == -1) port = default_port;

	// keep ourselves alive even if the callback function
	// deletes this object
	std::shared_ptr<http_connection> me(shared_from_this());

	if (ec)
	{
		post(m_ios, std::bind(&http_connection::callback
			, me, ec, span<char>{}));
		return;
	}

	if (m_hostname_filter_handler && !m_hostname_filter_handler(*this, hostname))
	{
		error_code err(errors::blocked_by_idna);
		post(m_ios, std::bind(&http_connection::callback
			, me, err, span<char>{}));
		return;
	}

	if (protocol != "http"
#if TORRENT_USE_SSL
		&& protocol != "https"
#endif
		)
	{
		error_code err(errors::unsupported_url_protocol);
		post(m_ios, std::bind(&http_connection::callback
			, me, err, span<char>{}));
		return;
	}

	bool ssl = (protocol == "https");

#if TORRENT_USE_I2P
	// Keep .i2p requests on SAM, not the configured HTTP proxy.
	bool const i2p = is_i2p_url(url);
	if (i2p && i2p_conn == nullptr)
	{
		post(m_ios,
			std::bind(
				&http_connection::callback, me, error_code(errors::no_i2p_router), span<char>{}));
		return;
	}
#endif

	std::stringstream request;

	bool const http_proxy = ps && (ps->type == settings_pack::http
		|| ps->type == settings_pack::http_pw)
#if TORRENT_USE_I2P
		&& !i2p
#endif
		;

	bool const tls_origination = http_proxy && ssl && ps->tls_origination;
	if (tls_origination) ssl = false;

	// exclude ssl here, because SSL assumes CONNECT support in the
	// proxy and is handled at the lower layer
	if (http_proxy && !ssl)
	{
		// if we're using an http proxy and not an ssl
		// connection, just do a regular http proxy request
		request << "GET " << url << " HTTP/1.1\r\n";
		if (ps->type == settings_pack::http_pw)
			request << "Proxy-Authorization: Basic " << base64encode(
				ps->username + ":" + ps->password) << "\r\n";

		request << "Host: " << format_host_header(hostname, port, default_port) << "\r\n";

		hostname = ps->hostname;
		port = ps->port;
	}
	else
	{
		request << "GET " << path
				<< " HTTP/1.1\r\nHost: " << format_host_header(hostname, port, default_port)
				<< "\r\n";
	}

//	request << "Accept: */*\r\n";

	if (!m_user_agent.empty())
		request << "User-Agent: " << m_user_agent << "\r\n";

	request << "Accept-Encoding: gzip\r\n";

	if (!auth.empty())
		request << "Authorization: Basic " << base64encode(auth) << "\r\n";

	// HTTP/1.1 defaults to persistent connections, but be explicit. When we
	// don't intend to reuse the socket, ask the server to close it after the
	// response so we don't leave a connection lingering.
	request << "Connection: " << (keep_alive ? "keep-alive" : "close") << "\r\n\r\n";

	m_sendbuffer.assign(request.str());
	m_url = url;
	start(hostname, port, timeout
		, ps, ssl, handle_redirects, bind_addr, m_resolve_flags
#if TORRENT_USE_I2P
		, i2p_conn
#endif
		, tls_origination);
}

namespace {
	// two requests can share a socket only if they go through the same proxy.
	// Compares the fields that determine which server the socket actually connects
	// to (and how), so a SOCKS5/I2P tunnel or direct connection is never reused for
	// a request that should take a different route.
	bool same_proxy(aux::proxy_settings const& lhs, aux::proxy_settings const& rhs)
	{
		return lhs.type == rhs.type && lhs.port == rhs.port && lhs.hostname == rhs.hostname
			&& lhs.username == rhs.username && lhs.password == rhs.password
			&& lhs.proxy_hostnames == rhs.proxy_hostnames
			&& lhs.send_host_in_connect == rhs.send_host_in_connect
			&& lhs.tls_origination == rhs.tls_origination
			&& lhs.trusted_cidrs == rhs.trusted_cidrs;
	}
}

void http_connection::start(std::string const& hostname, int port
	, time_duration timeout, aux::proxy_settings const* ps, bool ssl
	, int handle_redirects
	, std::optional<bind_info_t> const& bind_addr
	, aux::resolver_flags const resolve_flags
#if TORRENT_USE_I2P
	, i2p_connection* i2p_conn
#endif
	, bool const tls_origination)
{
	m_redirects = handle_redirects;
	m_max_redirects = handle_redirects;
	m_resolve_flags = resolve_flags;

	// the existing socket (if any) was established for the proxy currently in
	// m_proxy. Capture whether this request uses the same proxy before m_proxy
	// is overwritten below; a request through a different proxy (or direct vs
	// proxied) cannot reuse the socket.
	bool const proxy_matches = ps ? same_proxy(*ps, m_proxy) : m_proxy.type == settings_pack::none;
	if (ps) m_proxy = *ps;

	// keep ourselves alive even if the callback function
	// deletes this object
	std::shared_ptr<http_connection> me(shared_from_this());

	m_completion_timeout = timeout;
	m_timer.expires_after(m_completion_timeout);
	ADD_OUTSTANDING_ASYNC("http_connection::on_timeout");
	m_timer.async_wait(std::bind(&http_connection::on_timeout
		, std::weak_ptr<http_connection>(me), _1));
	m_called = false;
	m_failover = false;
	m_parser.reset();
	m_recvbuffer.clear();
	m_read_pos = 0;

	// reuse the existing socket if the previous request left it in a reusable
	// state (keep-alive, server did not close it -- or, in write_only mode,
	// the previous write simply went out with nothing to indicate otherwise)
	// and it targets the same endpoint. m_reusable is consumed here: it is
	// set again only when the next request completes, so a failed reused
	// request won't be retried on a stale socket.
	bool const reuse_connection = m_sock && m_sock->is_open() && m_reusable && proxy_matches
		&& m_hostname == hostname && m_port == port && m_ssl == ssl && m_bind_addr == bind_addr
		&& m_tls_origination == tls_origination;
	m_reusable = false;

	if (reuse_connection)
	{
		// reset so on_timeout has a correct baseline and does not try a
		// stale next endpoint on expiry
		m_start_time = clock_type::now();
		m_next_ep = int(m_endpoints.size());
		m_reused_socket = true;
		ADD_OUTSTANDING_ASYNC("http_connection::on_write");
		note_write_dispatched();
		socket_op_started();
		async_write(*m_sock, boost::asio::buffer(m_sendbuffer)
			, std::bind(&http_connection::on_write, me, _1));
	}
	else
	{
		m_reused_socket = false;
		m_ssl = ssl;
		m_tls_origination = tls_origination;
		m_bind_addr = bind_addr;
		error_code err;
		if (m_sock && m_sock->is_open()) m_sock->close(err);

		aux::proxy_settings const* proxy = ps;

#if TORRENT_USE_I2P
		bool is_i2p = false;
		char const* top_domain = strrchr(hostname.c_str(), '.');
		aux::proxy_settings i2p_proxy;
		if (top_domain && top_domain == ".i2p"_sv && i2p_conn)
		{
			// this is an i2p name, we need to use the sam connection
			// to do the name lookup
			is_i2p = true;
			m_i2p_conn = i2p_conn;
			// quadruple the timeout for i2p destinations
			// because i2p is sloooooow
			m_completion_timeout *= 4;

			if (i2p_conn->proxy().type != settings_pack::i2p_proxy)
			{
				post(m_ios, std::bind(&http_connection::callback
					, me, error_code(errors::no_i2p_router), span<char>{}));
				return;
			}

			i2p_proxy = i2p_conn->proxy();
			proxy = &i2p_proxy;
		}
#endif

		// in this case, the upper layer is assumed to have taken
		// care of the proxying already. Don't instantiate the socket
		// with this proxy
		if (proxy && (proxy->type == settings_pack::http
			|| proxy->type == settings_pack::http_pw)
			&& !ssl)
		{
			proxy = nullptr;
		}
		m_sock_proxy = proxy ? *proxy : aux::proxy_settings{};

		error_code ec;
		create_socket(hostname, ec);
		if (ec)
		{
			post(m_ios, std::bind(&http_connection::callback
				, me, ec, span<char>{}));
			return;
		}

		m_endpoints.clear();
		m_next_ep = 0;

#if TORRENT_USE_I2P
		if (is_i2p)
		{
			ADD_OUTSTANDING_ASYNC("http_connection::on_i2p_resolve");
			i2p_conn->async_name_lookup(
				hostname.c_str(), std::bind(&http_connection::on_i2p_resolve, me, _1, _2));
		}
		else
#endif
			if (ps && ps->proxy_hostnames
				&& (ps->type == settings_pack::socks5 || ps->type == settings_pack::socks5_pw
					|| proxy_hostname_via_http_connect(*ps, ssl)))
		{
			m_hostname = hostname;
			m_port = std::uint16_t(port);
			m_endpoints.emplace_back(address(), m_port);
			connect();
		}
		else
		{
			m_resolving_host = true;
			ADD_OUTSTANDING_ASYNC("http_connection::on_resolve");
			m_resolver.async_resolve(hostname, m_resolve_flags
				, std::bind(&http_connection::on_resolve
				, me, _1, _2));
		}
		m_hostname = hostname;
		m_port = std::uint16_t(port);
	}
}

void http_connection::on_timeout(std::weak_ptr<http_connection> p
	, error_code const& e)
{
	COMPLETE_ASYNC("http_connection::on_timeout");
	std::shared_ptr<http_connection> c = p.lock();
	if (!c) return;

	if (e == boost::asio::error::operation_aborted) return;

	if (c->m_abort) return;

	time_point const now = clock_type::now();

	// be forgiving of timeout while we're still resolving the hostname
	// it may be delayed because we're queued up behind another slow lookup
	if (c->m_resolving_host
		&& (c->m_start_time + (c->m_completion_timeout * 2) > now))
	{
		ADD_OUTSTANDING_ASYNC("http_connection::on_timeout");
		c->m_timer.expires_at(c->m_start_time + c->m_completion_timeout * 2);
		c->m_timer.async_wait(std::bind(&http_connection::on_timeout, p, _1));
		return;
	}

	if (c->m_start_time + c->m_completion_timeout <= now)
	{
		if (c->write_only())
		{
			// write_only: let the handler close gracefully instead of trying
			// another endpoint or doing an abrupt timed-out close -- we're
			// best-effort here, and retrying elsewhere would only stall the
			// shutdown this mode exists to keep prompt. The handler may not
			// close yet (e.g. a "flushing" wait before a second firing) or
			// may dispatch a new follower (which re-arms the timer itself).
			// Re-arm here too unless it already closed -- otherwise nothing
			// else ever fires again.
			if (c->m_write_handler) c->m_write_handler(*c);
			if (c->m_abort) return;
		}
		// the connection timed out. If we have more endpoints to try, just
		// close this connection. The completion handler of the outstanding
		// operation will try the next endpoint in the list.
		else if (c->m_next_ep < int(c->m_endpoints.size()))
		{
			error_code ec;
			c->m_sock->close(ec);
			c->m_failover = true;
		}
		else
		{
			// the socket may have an outstanding operation, that keeps the
			// http_connection object alive. We want to cancel all that.
			error_code ec;
			c->m_sock->close(ec);
			c->callback(lt::errors::timed_out);
			return;
		}
		c->m_last_receive = now;
		c->m_start_time = c->m_last_receive;
	}

	ADD_OUTSTANDING_ASYNC("http_connection::on_timeout");
	c->m_timer.expires_at(c->m_start_time + c->m_completion_timeout);
	c->m_timer.async_wait(std::bind(&http_connection::on_timeout, p, _1));
}

void http_connection::create_socket(std::string const& hostname, error_code& ec)
{
	void* userdata = nullptr;
#if TORRENT_USE_SSL
	// held until the socket is set up, so the owner can't destruct it under us
	std::shared_ptr<ssl::context> ssl_ctx;
	if (m_ssl)
	{
		ssl_ctx = m_ssl_ctx.lock();
		if (!ssl_ctx)
		{
			ec = boost::asio::error::operation_aborted;
			return;
		}
		userdata = ssl_ctx.get();
	}
#endif
	if (m_sock)
	{
		// we may be called from a completion handler of the old socket, and
		// its stream layers (SSL, proxies) may still touch it after the
		// handler returns
		post(m_ios, [s = std::move(m_sock)] {});
	}
	// assume this is not a tracker connection. Tracker connections that
	// shouldn't be subject to the proxy should pass in nullptr as the proxy
	// pointer.
	m_sock = std::make_unique<aux::socket_type>(
		instantiate_connection(m_ios, m_sock_proxy, userdata, nullptr, false, false));

	if (m_bind_addr)
	{
		m_sock->open(m_bind_addr->ip.is_v4() ? tcp::v4() : tcp::v6(), ec);
#if TORRENT_HAS_BINDTODEVICE
		error_code ignore;
		bind_device(*m_sock, m_bind_addr->device.c_str(), ignore);
#endif
		m_sock->bind(tcp::endpoint(m_bind_addr->ip, 0), ec);
		if (ec)
			return;
	}

	setup_ssl_hostname(*m_sock, hostname, ec);
}

void http_connection::socket_op_started()
{
#if TORRENT_USE_ASSERTS
	// failover replaces the socket from the completion handler of the one
	// outstanding operation, which is only safe if there is no other
	TORRENT_ASSERT(m_socket_ops == 0);
	++m_socket_ops;
#endif
}

void http_connection::socket_op_completed()
{
#if TORRENT_USE_ASSERTS
	TORRENT_ASSERT(m_socket_ops == 1);
	--m_socket_ops;
#endif
}

void http_connection::reconnect()
{
	TORRENT_ASSERT(m_socket_ops == 0);
	if (m_abort)
		return;

	// the socket and its stream layers (SSL session, proxy handshake) carry
	// state from the previous endpoint, start the next one from scratch
	m_failover = false;
	error_code ec;
	create_socket(m_hostname, ec);
	if (ec)
	{
		callback(ec);
		return;
	}
	connect();
}

void http_connection::close(bool force)
{
	if (m_abort) return;

	if (m_sock)
	{
		error_code ec;
		if (force)
		{
			m_sock->close(ec);
			m_timer.cancel();
		}
		else
		{
			async_shutdown(*m_sock, shared_from_this());
		}
	}
	else
		m_timer.cancel();

	m_hostname.clear();
	m_port = 0;
	m_handler = nullptr;
	m_write_handler = nullptr;
	m_abort = true;
}

#if TORRENT_USE_I2P
void http_connection::on_i2p_resolve(error_code const& e, char const* destination)
{
	COMPLETE_ASYNC("http_connection::on_i2p_resolve");
	if (e)
	{
		callback(e);
		return;
	}

	if (m_abort)
		return;

	std::vector<char> const dest = decode_i2p_destination(destination);
	if (dest.empty())
	{
		callback(error_code(i2p_error::parse_failed));
		return;
	}
	TORRENT_ASSERT(std::get_if<i2p_stream>(&*m_sock));
#if TORRENT_USE_SSL
	TORRENT_ASSERT(m_ssl == false);
#endif
	std::get<i2p_stream>(*m_sock).set_destination(dest);
	std::get<i2p_stream>(*m_sock).set_command(i2p_stream::cmd_connect);
	std::get<i2p_stream>(*m_sock).set_session_id(m_i2p_conn->session_id());
	ADD_OUTSTANDING_ASYNC("http_connection::on_connect");
	TORRENT_ASSERT(!m_connecting);
	m_connecting = true;
	socket_op_started();
	m_sock->async_connect(tcp::endpoint(), std::bind(&http_connection::on_connect
		, shared_from_this(), _1));
}
#endif

void http_connection::on_resolve(error_code const& e
	, std::vector<address> const& addresses)
{
	COMPLETE_ASYNC("http_connection::on_resolve");
	m_resolving_host = false;
	if (e)
	{
		callback(e);
		return;
	}

	if (m_abort) return;

	TORRENT_ASSERT(!addresses.empty());

	// reset timeout
	m_start_time = clock_type::now();

	for (auto const& addr : addresses)
		m_endpoints.emplace_back(addr, m_port);

	if (m_filter_handler) m_filter_handler(*this, m_endpoints);
	if (m_endpoints.empty())
	{
		callback(error_code(boost::system::errc::host_unreachable, generic_category()));
		close();
		return;
	}

	if (m_tls_origination)
	{
		auto const new_end = std::remove_if(m_endpoints.begin(), m_endpoints.end()
			, [&](tcp::endpoint const& ep) { return !aux::in_cidr_list(ep.address(), m_proxy.trusted_cidrs); });

		m_endpoints.erase(new_end, m_endpoints.end());
		if (m_endpoints.empty())
		{
			callback(error_code(boost::system::errc::permission_denied, generic_category()));
			close();
			return;
		}
	}

	aux::random_shuffle(m_endpoints);

	// if we have been told to bind to a particular address
	// only connect to addresses of the same family
	if (m_bind_addr)
	{
		auto const new_end = std::remove_if(m_endpoints.begin(), m_endpoints.end()
			, [&](tcp::endpoint const& ep) { return aux::is_v4(ep) != m_bind_addr->ip.is_v4(); });

		m_endpoints.erase(new_end, m_endpoints.end());
		if (m_endpoints.empty())
		{
			callback(error_code(boost::system::errc::address_family_not_supported, generic_category()));
			close();
			return;
		}
	}

	connect();
}

void http_connection::connect()
{
	TORRENT_ASSERT(m_next_ep < int(m_endpoints.size()));

	// a previous endpoint may have timed out part-way through a response
	m_parser.reset();
	m_recvbuffer.clear();
	m_read_pos = 0;
	m_redirects = m_max_redirects;

	std::shared_ptr<http_connection> me(shared_from_this());

	if (m_proxy.proxy_hostnames
		&& (m_proxy.type == settings_pack::socks5
			|| m_proxy.type == settings_pack::socks5_pw))
	{
		// test to see if m_hostname really just is an IP (and not a hostname). If it
		// is, ec will be represent "success". If so, don't set it as the socks5
		// hostname, just connect to the IP
		error_code ec;
		address adr = make_address(m_hostname, ec);

		if (ec)
		{
			// we're using a socks proxy and we're resolving
			// hostnames through it
#if TORRENT_USE_SSL
			if (m_ssl)
			{
				TORRENT_ASSERT(std::get_if<ssl_stream<socks5_stream>>(&*m_sock));
				std::get<ssl_stream<socks5_stream>>(*m_sock).next_layer().set_dst_name(m_hostname);
			}
			else
#endif
			{
				TORRENT_ASSERT(std::get_if<socks5_stream>(&*m_sock));
				std::get<socks5_stream>(*m_sock).set_dst_name(m_hostname);
			}
		}
		else
		{
			m_endpoints[0].address(adr);
		}
	}

	// when proxy_hostnames steered us away from resolving the hostname
	// locally (above), the CONNECT request must carry the hostname instead
	// of a (nonexistent) locally resolved IP
	bool const proxy_hostname_in_connect = proxy_hostname_via_http_connect(m_proxy, m_ssl);

	if (m_proxy.send_host_in_connect || proxy_hostname_in_connect)
	{
		if (auto* inner1 = std::get_if<http_stream>(&*m_sock))
		{
			inner1->set_host(m_hostname);
		}
#if TORRENT_USE_SSL
		else if (auto* inner2 = std::get_if<ssl_stream<http_stream>>(&*m_sock))
		{
			inner2->next_layer().set_host(m_hostname);
		}
#endif
	}

	TORRENT_ASSERT(m_next_ep < int(m_endpoints.size()));
	if (m_next_ep >= int(m_endpoints.size())) return;

	tcp::endpoint target_address = m_endpoints[m_next_ep];
	++m_next_ep;

	ADD_OUTSTANDING_ASYNC("http_connection::on_connect");
	TORRENT_ASSERT(!m_connecting);
	m_connecting = true;
	socket_op_started();
	m_sock->async_connect(target_address, std::bind(&http_connection::on_connect
		, me, _1));
}

void http_connection::on_connect(error_code const& e)
{
	COMPLETE_ASYNC("http_connection::on_connect");
	socket_op_completed();
	TORRENT_ASSERT(m_connecting);
	m_connecting = false;

	m_last_receive = clock_type::now();
	m_start_time = m_last_receive;

	if (m_failover)
	{
		reconnect();
		return;
	}

	if (!e)
	{
		if (m_connect_handler) m_connect_handler(*this);
		ADD_OUTSTANDING_ASYNC("http_connection::on_write");
		note_write_dispatched();
		socket_op_started();
		async_write(*m_sock, boost::asio::buffer(m_sendbuffer)
			, std::bind(&http_connection::on_write, shared_from_this(), _1));
	}
	else if (m_next_ep < int(m_endpoints.size()) && !m_abort)
	{
		// The connection failed. Try the next endpoint in the list.
		error_code ec;
		m_sock->close(ec);
		reconnect();
	}
	else
	{
		error_code ec;
		m_sock->close(ec);
		callback(e);
	}
}

void http_connection::retry_fresh_connection()
{
	m_reused_socket = false;
	bool const was_write_only = write_only();
	// the fresh connection needs its own first_write to start a drain loop;
	// set_write_only()'s promoted-dispatch state preservation doesn't apply
	// to a closed and replaced connection.
	if (was_write_only)
		m_write_only_state = write_only_state_t::not_started;
	error_code ec;
	if (m_sock)
		m_sock->close(ec);
	get(m_url,
		m_completion_timeout,
		&m_proxy,
		m_redirects,
		m_user_agent,
		m_bind_addr,
		m_resolve_flags,
		m_auth,
#if TORRENT_USE_I2P
		m_i2p_conn,
#endif
		m_keep_alive,
		was_write_only);
}

void http_connection::callback(error_code e, span<char> data)
{
	if (m_called) return;

	std::vector<char> buf;
	if (!data.empty() && m_parser.header_finished())
	{
		data = m_parser.collapse_chunk_headers(data);

		std::string const& encoding = m_parser.header("content-encoding");
		if (encoding == "gzip" || encoding == "x-gzip")
		{
			error_code ec;
			inflate_gzip(data, buf, m_max_bottled_buffer_size, ec);

			if (ec)
			{
				// regardless of m_handler, or on_timeout would keep acting on this request
				m_called = true;
				m_timer.cancel();
				if (m_handler) m_handler(ec, m_parser, data, *this);
				return;
			}
			data = buf;
		}

		// if we completed the whole response, no need
		// to tell the user that the connection was closed by
		// the server or by us. Just clear any error
		if (m_parser.finished()) e.clear();
	}
	m_called = true;
	m_timer.cancel();
	if (m_handler) m_handler(e, m_parser, data, *this);
}

void http_connection::on_write(error_code const& e)
{
	COMPLETE_ASYNC("http_connection::on_write");
	socket_op_completed();

	if (m_failover)
	{
		reconnect();
		return;
	}

	// this write is no longer outstanding either way; only the success path
	// below additionally starts the drain loop, the first time this happens.
	bool const was_first_write = m_write_only_state == write_only_state_t::first_write;
	if (was_first_write)
		m_write_only_state = write_only_state_t::not_started;
	else if (m_write_only_state == write_only_state_t::write_in_flight)
		m_write_only_state = write_only_state_t::idle;

	if (e == boost::asio::error::operation_aborted) return;

	if (e)
	{
		if (m_reused_socket && !m_abort)
		{
			retry_fresh_connection();
			return;
		}
		callback(e);
		return;
	}

	if (m_abort) return;

	// hold on to m_sendbuffer. If this endpoint times out, the request is sent
	// again to the next one

	// fire-and-forget: the request is on the wire; don't parse a response. Keep a
	// drain loop running so responses don't back up (which would stall the server
	// and turn our eventual close() into a RST). The handler then writes the next
	// request or closes the connection.
	if (write_only())
	{
		// the write succeeded; whether the socket is fair game for a following
		// write-only request depends on whether we asked to keep it alive --
		// there's no response to read a "Connection: close" out of in this
		// mode, so this is the only signal available.
		m_reusable = m_keep_alive;
		if (was_first_write)
		{
			m_write_only_state = write_only_state_t::idle;
			start_drain();
		}
		if (m_write_handler) m_write_handler(*this);
		return;
	}
	m_recvbuffer.resize(4096);

	int amount_to_read = int(m_recvbuffer.size()) - m_read_pos;
	if (amount_to_read <= 0)
	{
		// whatever state m_read_pos was left in, never read past the end of
		// m_recvbuffer
		TORRENT_ASSERT_FAIL();
		callback(error_code(boost::system::errc::no_buffer_space, generic_category()));
		return;
	}
	ADD_OUTSTANDING_ASYNC("http_connection::on_read");
	socket_op_started();
	m_sock->async_read_some(boost::asio::buffer(m_recvbuffer.data() + m_read_pos
		, std::size_t(amount_to_read))
		, std::bind(&http_connection::on_read
			, shared_from_this(), _1, _2));
}

void http_connection::start_drain()
{
	// read whatever the server sends and discard it. We never parse responses in
	// write_only mode; this just keeps the receive buffer empty.
	m_drain_buffer.resize(4096);
	ADD_OUTSTANDING_ASYNC("http_connection::on_drain");
	m_sock->async_read_some(boost::asio::buffer(m_drain_buffer.data(), m_drain_buffer.size()),
		std::bind(&http_connection::on_drain, shared_from_this(), _1, _2));
}

void http_connection::on_drain(error_code const& e, std::size_t)
{
	COMPLETE_ASYNC("http_connection::on_drain");

	if (e == boost::asio::error::operation_aborted) return;

	if (e || m_abort)
	{
		// the peer is gone (possibly just EOF); undo on_write()'s optimistic
		// m_reusable so we don't write onto a dead socket, and reset the
		// write-only state so a later reconnect starts its own drain loop
		// fresh.
		bool const write_in_flight = m_write_only_state == write_only_state_t::write_in_flight;
		m_write_only_state = write_only_state_t::not_started;
		m_reusable = false;
		// let the handler react immediately (promote the next follower, or
		// close) for a genuine read error/EOF on a still-live, currently idle
		// connection: m_abort set means close() already ran and handled
		// everything; write_in_flight set means a write dispatched from
		// this very handler, for a later request, is already underway, and
		// its own on_write() completion (success or failure) is what drives
		// the next step instead.
		if (e && !m_abort && !write_in_flight && write_only() && m_write_handler)
			m_write_handler(*this);
		return;
	}
	start_drain();
}

void http_connection::note_write_dispatched()
{
	if (!write_only()) return;
	m_write_only_state = m_write_only_state == write_only_state_t::not_started
		? write_only_state_t::first_write
		: write_only_state_t::write_in_flight;
}

void http_connection::set_write_only(bool const enable)
{
	if (enable)
	{
		if (m_write_only_state == write_only_state_t::normal_mode)
			m_write_only_state = write_only_state_t::not_started;
	}
	else
	{
		m_write_only_state = write_only_state_t::normal_mode;
	}
}

void http_connection::on_read(error_code const& e
	, std::size_t bytes_transferred)
{
	COMPLETE_ASYNC("http_connection::on_read");
	socket_op_completed();

	if (m_failover)
	{
		reconnect();
		return;
	}

	if (e == boost::asio::error::operation_aborted) return;

	if (m_abort) return;

	// any data at all confirms the reused connection was actually alive;
	// don't second-guess a failure past this point by retrying, it would
	// discard whatever this response already delivered.
	if (bytes_transferred > 0)
		m_reused_socket = false;

	// keep ourselves alive even if the callback function
	// deletes this object
	std::shared_ptr<http_connection> me(shared_from_this());

	// when using the asio SSL wrapper, it seems like
	// we get the shut_down error instead of EOF
	if (e == boost::asio::error::eof || e == boost::asio::error::shut_down)
	{
		error_code ec = boost::asio::error::eof;
		TORRENT_ASSERT(bytes_transferred == 0);
		if (m_reused_socket)
		{
			retry_fresh_connection();
			return;
		}
		span<char> body;
		if (m_parser.header_finished())
		{
			body = span<char>(m_recvbuffer.data() + m_parser.body_start()
				, m_parser.get_body().size());
		}
		callback(ec, body);
		return;
	}

	if (e)
	{
		TORRENT_ASSERT(bytes_transferred == 0);
		if (m_reused_socket)
		{
			retry_fresh_connection();
			return;
		}
		callback(e);
		return;
	}

	m_read_pos += int(bytes_transferred);
	TORRENT_ASSERT(m_read_pos <= int(m_recvbuffer.size()));

	span<char const> rcv_buf(m_recvbuffer);
	bool error = false;
	m_parser.incoming(rcv_buf.first(m_read_pos), error);
	if (error)
	{
		// HTTP parse error
		error_code ec = errors::http_parse_error;
		callback(ec);
		return;
	}

	// having a nonempty path means we should handle redirects
	if (m_redirects && m_parser.header_finished())
	{
		int code = m_parser.status_code();

		if (aux::is_redirect(code))
		{
			// attempt a redirect
			std::string const& location = m_parser.header("location");
			if (location.empty())
			{
				// missing location header
				callback(error_code(errors::http_missing_location));
				return;
			}

			error_code ec;
			// it would be nice to gracefully shut down SSL here
			// but then we'd have to do all the reconnect logic
			// in its handler. For now, just kill the connection.
//				async_shutdown(m_sock, me);
			m_sock->close(ec);

			std::string url = aux::resolve_redirect_location(m_url, location);
			if (url.size() > max_redirect_url_size)
			{
				callback(error_code(errors::invalid_redirection));
				return;
			}

#if TORRENT_USE_I2P
			if (m_i2p_conn && !aux::is_i2p_url(url))
			{
				callback(error_code(errors::invalid_redirection));
				return;
			}
#endif

			// Don't forward Authorization credentials to a different
			// origin. The redirect target may be a third party server
			// that should not see our basic-auth credentials.
			std::string auth = m_auth;
			if (!auth.empty() && !same_origin(m_url, url)) auth.clear();

			get(url,
				m_completion_timeout,
				&m_proxy,
				m_redirects - 1,
				m_user_agent,
				m_bind_addr,
				m_resolve_flags,
				auth,
#if TORRENT_USE_I2P
				m_i2p_conn,
#endif
				m_keep_alive);
			return;
		}

		m_redirects = 0;
	}

	if (m_parser.finished())
	{
		m_timer.cancel();
		// capture whether this socket can be reused for a follow-up request,
		// while the parser still reflects the completed response. The caller
		// may issue another request (via get()) from the handler; start() will
		// reuse the socket only if this is set.
		m_reusable = !m_parser.connection_close();
		callback(e, span<char>(m_recvbuffer)
			.first(m_read_pos)
			.subspan(m_parser.body_start()));
		return;
	}

	// if we've hit the limit, double the buffer size
	if (int(m_recvbuffer.size()) == m_read_pos)
	{
		m_recvbuffer.resize(std::min(m_read_pos * 2, m_max_bottled_buffer_size));
		// the parser refers to the receive buffer, which may just have been
		// reallocated. Handlers may call get_body() on it if the connection
		// is closed before the response is finished
		m_parser.incoming(span<char const>(m_recvbuffer).first(m_read_pos), error);
	}

	if (m_read_pos == m_max_bottled_buffer_size)
	{
		// if we've reached the size limit, terminate the connection and
		// report the error
		callback(error_code(boost::system::errc::file_too_large, generic_category()));
		return;
	}
	int amount_to_read = int(m_recvbuffer.size()) - m_read_pos;
	if (amount_to_read <= 0)
	{
		// whatever state m_read_pos was left in, never read past the end of
		// m_recvbuffer
		TORRENT_ASSERT_FAIL();
		callback(error_code(boost::system::errc::no_buffer_space, generic_category()));
		return;
	}
	ADD_OUTSTANDING_ASYNC("http_connection::on_read");
	socket_op_started();
	m_sock->async_read_some(
		boost::asio::buffer(m_recvbuffer.data() + m_read_pos, std::size_t(amount_to_read)),
		std::bind(&http_connection::on_read, me, _1, _2));
}

}
