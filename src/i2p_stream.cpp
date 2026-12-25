/*

Copyright (c) 2015, Mikhail Titov
Copyright (c) 2017, Andrei Kurushin
Copyright (c) 2009, 2011, 2013-2021, Arvid Norberg
Copyright (c) 2016, 2019, Alden Torres
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/config.hpp"

#if TORRENT_USE_I2P

#include "libtorrent/i2p_stream.hpp"
#include "libtorrent/aux_/proxy_settings.hpp"
#include "libtorrent/assert.hpp"
#include "libtorrent/error_code.hpp"
#include "libtorrent/settings_pack.hpp"
#include "libtorrent/aux_/array.hpp"

namespace libtorrent {

	struct i2p_error_category final : boost::system::error_category
	{
		const char* name() const BOOST_SYSTEM_NOEXCEPT override
		{ return "i2p error"; }
		std::string message(int ev) const override
		{
			static aux::array<char const*, i2p_error::num_errors> messages{
			{
				"no error",
				"parse failed",
				"cannot reach peer",
				"i2p error",
				"invalid key",
				"invalid id",
				"timeout",
				"key not found",
				"duplicated id"
			}};

			if (ev < 0 || ev >= i2p_error::num_errors) return "unknown error";
			return messages[ev];
		}
		boost::system::error_condition default_error_condition(
			int ev) const BOOST_SYSTEM_NOEXCEPT override
		{ return {ev, *this}; }
	};


	boost::system::error_category& i2p_category()
	{
		static i2p_error_category i2p_category;
		return i2p_category;
	}

	namespace i2p_error
	{
		boost::system::error_code make_error_code(i2p_error_code e)
		{
			return {e, i2p_category()};
		}
	}

	i2p_connection::i2p_connection(io_context& ios)
		: m_port(0)
		, m_state(sam_idle)
		, m_io_service(ios)
	{}

	i2p_connection::~i2p_connection()
	{
		if (m_i2cp)
			m_i2cp->close();
	}

	void i2p_connection::open_i2cp(std::string const& hostname,
		int port,
		i2p_session_options const& options,
		aux::i2cp_session::open_handler handler)
	{
		if (m_i2cp && !m_i2cp->stopped() && m_hostname == hostname && m_port == port)
			return;
		error_code ignore;
		close(ignore);
		m_hostname = hostname;
		m_port = port;
		m_i2cp = std::make_shared<aux::i2cp_session>(m_io_service);
		m_i2cp->open(hostname, port, options, std::move(handler));
	}

	void i2p_connection::close(error_code& e)
	{
		if (m_i2cp)
			m_i2cp->close();
		m_i2cp.reset();
		if (m_sam_socket) m_sam_socket->close(e);
		drop_session(boost::asio::error::operation_aborted);
		m_i2p_local_endpoint.clear();
	}

	void i2p_connection::drop_session(error_code const& ec)
	{
		if (m_sam_socket)
		{
			error_code ignore;
			m_sam_socket->close(ignore);
		}
		m_sam_socket.reset();
		m_state = sam_idle;
		abort_name_lookups(ec);
	}

	void i2p_connection::abort_name_lookups(error_code const& ec)
	{
		// the handlers may keep their owners alive
		for (auto& nl : m_name_lookup)
			post(m_io_service, [h = std::move(nl.second), ec] { h(ec, nullptr); });
		m_name_lookup.clear();
	}

	aux::proxy_settings i2p_connection::proxy() const
	{
		aux::proxy_settings ret;
		ret.hostname = m_hostname;
		ret.port = std::uint16_t(m_port);
		ret.type = settings_pack::i2p_proxy;
		return ret;
	}

	i2p_stream::i2p_stream(io_context& io_context)
		: proxy_base(io_context)
		, m_command(cmd_create_session)
		, m_state(read_hello_response)
	{}

	static_assert(std::is_nothrow_move_constructible<i2p_stream>::value
		, "should be nothrow move constructible");
}

#endif
