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
#include "libtorrent/aux_/escape_string.hpp"
#include "libtorrent/hasher.hpp"

#include <algorithm>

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

	i2p_connection::~i2p_connection() = default;

	void i2p_connection::close(error_code& e)
	{
		if (m_sam_socket) m_sam_socket->close(e);
		drop_session(boost::asio::error::operation_aborted);
		m_i2p_local_endpoint.clear();
		m_local_dest_hash.clear();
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

	void i2p_connection::abort()
	{
		if (!is_open())
		{
			error_code ignore;
			close(ignore);
			return;
		}

		for (auto i = m_name_lookups.begin(); i != m_name_lookups.end();)
		{
			m_name_lookups.modify(i, [&](name_lookup& l) {
				auto const aborted = std::stable_partition(l.callbacks.begin(),
					l.callbacks.end(),
					[](name_lookup::callback const& c) { return !c.abort_on_shutdown; });
				for (auto c = aborted; c != l.callbacks.end(); ++c)
					post(m_io_service, [h = std::move(c->handler)] {
						h(boost::asio::error::operation_aborted, nullptr);
					});
				l.callbacks.erase(aborted, l.callbacks.end());
			});

			// the active lookup can't be cancelled without closing the session
			bool const active = m_lookup_active && i == m_name_lookups.begin();
			if (active || !i->callbacks.empty())
			{
				++i;
				continue;
			}
			if (i == m_first_peer)
				++m_first_peer;
			i = m_name_lookups.erase(i);
		}
	}

	void i2p_connection::async_name_lookup(char const* name,
		name_lookup_handler handler,
		lookup_kind const kind,
		aux::resolver_flags const flags)
	{
		// without a SAM session nothing would ever drain the queue
		if (!m_sam_socket)
		{
			post(m_io_service,
				[h = std::move(handler)] { h(error_code(errors::no_i2p_router), nullptr); });
			return;
		}
		// lookups share the session's SAM control socket, failing them there
		// would tear down the whole i2p session
		string_view const n(name);
		if (n.size() > aux::max_i2p_name_len || !aux::is_valid_i2p_name(n))
		{
			post(m_io_service,
				[h = std::move(handler)] { h(error_code(i2p_error::invalid_key), nullptr); });
			return;
		}

		name_lookup::callback cb{
			std::move(handler), bool(flags & aux::resolver_interface::abort_on_shutdown)};

		auto& names = m_name_lookups.get<1>();
		auto const existing = names.find(n);
		if (existing != names.end())
		{
			names.modify(existing, [&](name_lookup& l) { l.callbacks.push_back(std::move(cb)); });
			return;
		}

		name_lookup l{std::string(n), {}};
		l.callbacks.push_back(std::move(cb));
		if (kind == lookup_kind::tracker)
		{
			m_name_lookups.insert(m_first_peer, std::move(l));
		}
		else
		{
			auto const i = m_name_lookups.insert(m_name_lookups.end(), std::move(l)).first;
			if (m_first_peer == m_name_lookups.end())
				m_first_peer = i;
		}

		if (m_state == sam_idle && is_open())
			next_name_lookup();
	}

	void i2p_connection::next_name_lookup()
	{
		TORRENT_ASSERT(!m_lookup_active);
		if (m_name_lookups.empty())
			return;

		auto const first = m_name_lookups.begin();
		if (first == m_first_peer)
			++m_first_peer;
		m_lookup_active = true;
		do_name_lookup(
			first->name, [this, s = m_sam_socket](error_code const& ec, char const* dest) {
				// the session was closed or replaced, which already failed this
				// lookup. The active one may belong to the new session
				if (s != m_sam_socket)
					return;
				// a handler may look up the same name again
				for (auto const& h : pop_name_lookup())
					h(ec, dest);
			});
	}

	std::vector<i2p_connection::name_lookup_handler> i2p_connection::pop_name_lookup()
	{
		std::vector<name_lookup_handler> ret;
		auto const first = m_name_lookups.begin();
		m_name_lookups.modify(first, [&](name_lookup& l) {
			for (auto& c : l.callbacks)
				ret.push_back(std::move(c.handler));
		});
		if (first == m_first_peer)
			++m_first_peer;
		m_name_lookups.erase(first);
		m_lookup_active = false;
		return ret;
	}

	void i2p_connection::abort_active_name_lookup(error_code const& ec)
	{
		if (!m_lookup_active)
			return;
		// the handlers may keep their owners alive
		for (auto& handler : pop_name_lookup())
			post(m_io_service, [h = std::move(handler), ec] { h(ec, nullptr); });
	}

	void i2p_connection::abort_name_lookups(error_code const& ec)
	{
		while (!m_name_lookups.empty())
		{
			for (auto& handler : pop_name_lookup())
				post(m_io_service, [h = std::move(handler), ec] { h(ec, nullptr); });
		}
	}

	bool i2p_connection::set_local_destination(string_view const dest)
	{
		std::vector<char> const decoded = decode_i2p_destination(dest);
		if (decoded.empty())
			return false;
		m_i2p_local_endpoint = dest;
		m_local_dest_hash = hasher256(decoded).final();
		return true;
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

	void i2p_stream::set_destination(span<char const> const d)
	{
		TORRENT_ASSERT(!d.empty());
		m_dest.assign(d.begin(), d.end());
		m_dest_hash = hasher256(d).final();
	}

	void i2p_stream::set_incoming_destination(string_view const d)
	{
		m_dest = decode_i2p_destination(d);
		if (m_dest.empty())
			m_dest_hash.clear();
		else
			m_dest_hash = hasher256(m_dest).final();
	}

	bool i2p_stream::format_connect_command()
	{
		std::string const dest = base64encode_i2p(m_dest);
		return format_command("STREAM CONNECT ID=%s DESTINATION=%s\n", m_id.c_str(), dest.c_str());
	}

	static_assert(std::is_nothrow_move_constructible<i2p_stream>::value
		, "should be nothrow move constructible");
}

#endif
