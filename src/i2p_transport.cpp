/*

Copyright (c) 2026, Angel Leon
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/config.hpp"

#if TORRENT_USE_I2P

#include "libtorrent/aux_/i2p_transport.hpp"
#include "libtorrent/aux_/string_util.hpp"
#include "libtorrent/settings_pack.hpp"
#include <utility>

namespace libtorrent::aux {

sam_transport::sam_transport(i2p_connection& conn)
	: m_conn(conn)
{}

bool sam_transport::is_open() const { return m_conn.is_open(); }

proxy_settings sam_transport::proxy() const { return m_conn.proxy(); }

std::string const& sam_transport::local_endpoint() const { return m_conn.local_endpoint(); }

void sam_transport::async_name_lookup(char const* name, lookup_handler h)
{
	m_conn.async_name_lookup(name, std::move(h));
}

void sam_transport::set_destination(socket_type& s, string_view const destination)
{
	auto& str = std::get<i2p_stream>(s);
	str.set_local_i2p_endpoint(m_conn.local_endpoint());
	str.set_destination(destination);
	str.set_command(i2p_stream::cmd_connect);
	str.set_session_id(m_conn.session_id());
}

i2cp_transport::i2cp_transport(io_context& ios)
	: m_ios(ios)
{}

i2cp_transport::~i2cp_transport() { close(); }

void i2cp_transport::open(std::string const& hostname,
	int const port,
	i2p_session_options const& options,
	i2cp_session::open_handler h)
{
	if (m_session && !m_session->stopped() && m_hostname == hostname && m_port == port)
		return;
	close();
	m_hostname = hostname;
	m_port = port;
	m_session = std::make_shared<i2cp_session>(m_ios);
	m_session->open(hostname, port, options, std::move(h));
}

void i2cp_transport::close()
{
	if (m_session)
		m_session->close();
	m_session.reset();
}

void i2cp_transport::accept(accept_handler h)
{
	TORRENT_ASSERT(is_open());
	m_session->incoming = [handler = std::move(h)](
							  i2cp_stream s) { handler(socket_type(std::move(s))); };
}

bool i2cp_transport::is_open() const { return m_session && m_session->ready(); }

proxy_settings i2cp_transport::proxy() const
{
	proxy_settings ret;
	ret.hostname = m_hostname;
	ret.port = std::uint16_t(m_port);
	ret.type = settings_pack::i2p_proxy;
	return ret;
}

std::string const& i2cp_transport::local_endpoint() const
{
	static std::string const empty;
	return is_open() ? m_session->endpoint() : empty;
}

void i2cp_transport::async_name_lookup(char const* name, lookup_handler h)
{
	if (m_session)
		return m_session->lookup(name, std::move(h));
	post(m_ios, [handler = std::move(h)] { handler(errors::no_i2p_router, nullptr); });
}

void i2cp_transport::set_destination(socket_type& s, string_view destination)
{
	if (string_ends_with(destination, ".i2p"))
		destination.remove_suffix(4);
	// without a session, connecting the socket fails
	s.emplace<i2cp_stream>(
		m_session ? m_session : std::make_shared<i2cp_session>(m_ios), destination);
}
}
#endif
