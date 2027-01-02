/*

Copyright (c) 2026, Angel Leon
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_I2P_TRANSPORT_HPP
#define TORRENT_I2P_TRANSPORT_HPP

#include "libtorrent/config.hpp"

#if TORRENT_USE_I2P

#include "libtorrent/aux_/export.hpp"
#include "libtorrent/aux_/i2cp_session.hpp"
#include "libtorrent/aux_/proxy_settings.hpp"
#include "libtorrent/aux_/socket_type.hpp"
#include "libtorrent/error_code.hpp"
#include "libtorrent/i2p_stream.hpp"
#include "libtorrent/io_context.hpp"
#include "libtorrent/string_view.hpp"
#include <functional>
#include <memory>
#include <string>

namespace libtorrent::aux {

// A connection to the I2P router. It hides which protocol the router is
// controlled with, SAM or I2CP, from the peer and tracker connections.
struct TORRENT_EXTRA_EXPORT i2p_transport
{
	using lookup_handler = std::function<void(error_code const&, char const*)>;

	virtual bool is_open() const = 0;
	virtual proxy_settings proxy() const = 0;
	// our own base64 destination, or an empty string when closed
	virtual std::string const& local_endpoint() const = 0;

	// look up the base64 destination of a hostname
	virtual void async_name_lookup(char const* name, lookup_handler h) = 0;

	// ``s`` must have been created for proxy(). Makes its async_connect()
	// connect to a base64 destination, instead of the endpoint
	virtual void set_destination(socket_type& s, string_view destination) = 0;

protected:
	~i2p_transport() = default;
};

struct TORRENT_EXTRA_EXPORT sam_transport final : i2p_transport
{
	explicit sam_transport(i2p_connection& conn);

	bool is_open() const override;
	proxy_settings proxy() const override;
	std::string const& local_endpoint() const override;
	void async_name_lookup(char const* name, lookup_handler h) override;
	void set_destination(socket_type& s, string_view destination) override;

private:
	i2p_connection& m_conn;
};

struct TORRENT_EXTRA_EXPORT i2cp_transport final : i2p_transport
{
	using accept_handler = std::function<void(socket_type)>;

	explicit i2cp_transport(io_context& ios);
	~i2cp_transport();
	i2cp_transport(i2cp_transport const&) = delete;
	i2cp_transport& operator=(i2cp_transport const&) = delete;

	// does nothing if there already is a session with this router
	void open(std::string const& hostname,
		int port,
		i2p_session_options const& options,
		i2cp_session::open_handler h);
	void close();

	// call ``h`` for every incoming connection, until the session is closed
	void accept(accept_handler h);

	bool is_open() const override;
	proxy_settings proxy() const override;
	std::string const& local_endpoint() const override;
	void async_name_lookup(char const* name, lookup_handler h) override;
	void set_destination(socket_type& s, string_view destination) override;

private:
	io_context& m_ios;
	std::string m_hostname;
	int m_port = 0;
	// null when closed
	std::shared_ptr<i2cp_session> m_session;
};
}
#endif

#endif // TORRENT_I2P_TRANSPORT_HPP
