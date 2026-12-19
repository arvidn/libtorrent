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

	void i2p_connection::queue_lookup(
		char const* name, name_lookup_handler handler, lookup_kind const kind)
	{
		// The SAM control socket is shared across torrents. Only join work
		// still in progress, never cache a completed answer.
		if (m_active && m_active->name == name)
		{
			m_active->handlers.push_back(std::move(handler));
			return;
		}
		auto const [it, inserted] = m_pending.try_emplace(name);
		if (inserted)
		{
			auto& queue = kind == lookup_kind::tracker ? m_tracker_lookups : m_peer_lookups;
			it->second = queue.emplace(queue.end(), lookup{name, {}, kind});
		}
		else if (kind == lookup_kind::tracker && it->second->kind == lookup_kind::peer)
		{
			// A tracker can join a queued peer lookup. Splicing keeps the
			// iterator in the name index valid.
			it->second->kind = kind;
			m_tracker_lookups.splice(m_tracker_lookups.end(), m_peer_lookups, it->second);
		}
		it->second->handlers.push_back(std::move(handler));
		if (m_state == sam_idle && is_open())
			next_lookup();
	}

	void i2p_connection::next_lookup()
	{
		if (m_peer_lookups.empty() && m_tracker_lookups.empty())
			return;

		// A tracker should not wait behind a backlog of peer lookups.
		// Alternate when both queues have work so neither can starve.
		m_last_was_tracker =
			!m_tracker_lookups.empty() && (!m_last_was_tracker || m_peer_lookups.empty());
		auto& queue = m_last_was_tracker ? m_tracker_lookups : m_peer_lookups;

		// Detach before sending. A completion may synchronously re-enter.
		m_active = std::make_shared<lookup>(std::move(queue.front()));
		queue.pop_front();
		m_pending.erase(m_active->name);
		do_name_lookup(
			m_active->name, [this, request = m_active](error_code const& ec, char const* dest) {
				// A replacement session may already have its own request.
				if (request == m_active)
					m_active.reset();
				for (auto& handler : request->handlers)
					handler(ec, dest);
			});
	}

	void i2p_connection::abort_name_lookups(error_code const& ec)
	{
		// The active request completes with its socket. Drop our reference
		// now so a new session cannot join it.
		m_active.reset();
		m_last_was_tracker = false;
		m_pending.clear();
		m_peer_lookups.splice(m_peer_lookups.end(), m_tracker_lookups);
		for (auto& request : m_peer_lookups)
			for (auto& handler : request.handlers)
				post(m_io_service, [h = std::move(handler), ec] { h(ec, nullptr); });
		m_peer_lookups.clear();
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
