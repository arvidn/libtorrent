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

	namespace aux {

	void sam_lookup_queue::add(string_view const name, handler h, lookup_kind const kind)
	{
		// only join work still in progress, never cache a completed answer
		if (m_active && m_active->name == name)
		{
			m_active->handlers.push_back(std::move(h));
			return;
		}
		auto const& names = m_pending.get<1>();
		auto const match = names.find(name);
		if (match == names.end())
		{
			lookup l{std::string(name), {}, kind};
			l.handlers.push_back(std::move(h));
			auto const pos = kind == lookup_kind::tracker ? m_first_peer : m_pending.end();
			auto const inserted = m_pending.insert(pos, std::move(l));
			if (kind == lookup_kind::peer && m_first_peer == m_pending.end())
				m_first_peer = inserted.first;
			return;
		}

		auto const pos = m_pending.project<0>(match);
		bool const promote = kind == lookup_kind::tracker && pos->kind == lookup_kind::peer;
		m_pending.modify(pos, [&](lookup& l) {
			l.handlers.push_back(std::move(h));
			if (promote)
				l.kind = kind;
		});
		if (!promote)
			return;
		// a tracker joined a lookup for a peer, move it ahead of the peers
		if (pos == m_first_peer)
			++m_first_peer;
		else
			m_pending.relocate(m_first_peer, pos);
	}

	std::string const& sam_lookup_queue::start()
	{
		TORRENT_ASSERT(!m_active);
		TORRENT_ASSERT(!m_pending.empty());
		auto const pos = m_pending.begin();
		if (pos == m_first_peer)
			++m_first_peer;
		// the name is the key of the index, it can't be moved from
		m_active.emplace(lookup{pos->name, {}, pos->kind});
		m_pending.modify(pos, [&](lookup& l) { m_active->handlers = std::move(l.handlers); });
		m_pending.erase(pos);
		return m_active->name;
	}

	std::vector<sam_lookup_queue::handler> sam_lookup_queue::finish()
	{
		std::vector<handler> ret;
		if (m_active)
			ret = std::move(m_active->handlers);
		m_active.reset();
		return ret;
	}

	std::vector<sam_lookup_queue::handler> sam_lookup_queue::clear()
	{
		std::vector<handler> ret = finish();
		while (!m_pending.empty())
		{
			start();
			for (auto& h : finish())
				ret.push_back(std::move(h));
		}
		return ret;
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
		fail_lookups(m_lookups.clear(), ec);
	}

	void i2p_connection::next_lookup()
	{
		if (m_lookups.empty())
			return;

		do_name_lookup(
			m_lookups.start(), [this, s = m_sam_socket](error_code const& ec, char const* dest) {
				// the session was closed or replaced, which already failed this
				// lookup. The active one may belong to the new session
				if (s != m_sam_socket)
					return;
				// a handler may look up the same name again
				for (auto const& h : m_lookups.finish())
					h(ec, dest);
			});
	}

	void i2p_connection::fail_lookups(
		std::vector<aux::sam_lookup_queue::handler> handlers, error_code const& ec)
	{
		// the handlers may keep their owners alive
		for (auto& handler : handlers)
			post(m_io_service, [h = std::move(handler), ec] { h(ec, nullptr); });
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
		return format_command("STREAM CONNECT ID=%s DESTINATION=%s\n", m_id, dest.c_str());
	}

	static_assert(std::is_nothrow_move_constructible<i2p_stream>::value
		, "should be nothrow move constructible");
}

#endif
