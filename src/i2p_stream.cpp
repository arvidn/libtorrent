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
#include "libtorrent/io_context.hpp"

#include "libtorrent/aux_/disable_warnings_push.hpp"
#include <boost/asio/read_until.hpp>
#include <boost/asio/write.hpp>
#include "libtorrent/aux_/disable_warnings_pop.hpp"

#include <tuple>
#include <utility>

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

	aux::sam_reply aux::parse_sam_reply(
		string_view line, string_view const topic, string_view const type)
	{
		sam_reply ret{error_code(i2p_error::parse_failed), {}, {}};

		string_view token;
		std::tie(token, line) = split_string(line, ' ');
		if (token != topic)
			return ret;
		std::tie(token, line) = split_string(line, ' ');
		if (token != type)
			return ret;

		for (;;)
		{
			string_view name;
			// a quoted value leaves the space following it
			std::tie(name, line) = split_string(ltrim(line), '=');
			if (name.empty())
				return ret;
			string_view value;
			if (!line.empty() && line[0] == '"')
			{
				line.remove_prefix(1);
				if (line.find('"') == string_view::npos)
				{
					ret.ec = i2p_error::parse_failed;
					return ret;
				}
				std::tie(value, line) = split_string(line, '"');
			}
			else
				std::tie(value, line) = split_string(line, ' ');

			if (name == "RESULT"_sv)
			{
				if (value == "OK"_sv)
					ret.ec.clear();
				else if (value == "CANT_REACH_PEER"_sv)
					ret.ec = i2p_error::cant_reach_peer;
				else if (value == "I2P_ERROR"_sv)
					ret.ec = i2p_error::i2p_error;
				else if (value == "INVALID_KEY"_sv)
					ret.ec = i2p_error::invalid_key;
				else if (value == "INVALID_ID"_sv)
					ret.ec = i2p_error::invalid_id;
				else if (value == "TIMEOUT"_sv)
					ret.ec = i2p_error::timeout;
				else if (value == "KEY_NOT_FOUND"_sv)
					ret.ec = i2p_error::key_not_found;
				else if (value == "DUPLICATED_ID"_sv)
					ret.ec = i2p_error::duplicated_id;
				else
					ret.ec = i2p_error::num_errors; // unknown error
			}
			else if (name == "VERSION"_sv)
				ret.version = value;
			else if (name == "VALUE"_sv)
				ret.value = value;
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
	}

	void i2p_connection::close_sam_socket(error_code const& ec)
	{
		// Keep the last endpoint available after a failed name lookup until
		// close() or open(). It is no longer usable for announces.
		if (m_state != sam_name_lookup || ec == boost::asio::error::operation_aborted)
			m_i2p_local_endpoint.clear();
		if (!m_sam_socket)
			return;
		error_code ignore;
		m_sam_socket->close(ignore);
		if (m_sam_socket->on_lookup)
			post(m_io_service,
				[h = std::exchange(m_sam_socket->on_lookup, nullptr), ec] { h(ec, nullptr); });
		m_sam_socket.reset();
		m_local_dest_hash.clear();
		m_master = false;
	}

	void i2p_connection::drop_session(error_code const& ec)
	{
		close_sam_socket(ec);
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

	void i2p_connection::do_name_lookup(string_view const name, name_lookup_handler handler)
	{
		TORRENT_ASSERT(m_state == sam_idle);
		m_state = sam_name_lookup;
		m_sam_socket->on_lookup = std::move(handler);
		send_command("NAMING LOOKUP NAME="_sv, name);
	}

	void i2p_connection::send_command(string_view const command, string_view const argument)
	{
		// the SAM bridge isn't reading what we send
		if (m_sam_socket->write_queue.size() > std::size_t(i2p_stream::max_line_length))
		{
			drop_session(boost::asio::error::no_buffer_space);
			return;
		}
		m_sam_socket->write_queue.append(command).append(argument) += '\n';
		// there can only be one outstanding write
		if (m_sam_socket->write_buffer.empty())
			write_commands(m_sam_socket);
	}

	void i2p_connection::write_commands(std::shared_ptr<control_stream> const& s)
	{
		TORRENT_ASSERT(s->write_buffer.empty());
		s->write_buffer.swap(s->write_queue);
		ADD_OUTSTANDING_ASYNC("i2p_connection::write_commands");
		boost::asio::async_write(s->next_layer(),
			boost::asio::buffer(s->write_buffer),
			[this, s](error_code const& ec, std::size_t) {
				COMPLETE_ASYNC("i2p_connection::write_commands");
				// this SAM session was closed or replaced
				if (s != m_sam_socket)
					return;
				if (ec)
				{
					drop_session(ec);
					return;
				}
				s->write_buffer.clear();
				if (!s->write_queue.empty())
					write_commands(s);
			});
	}

	void i2p_connection::read_line(std::shared_ptr<control_stream> const& s)
	{
		ADD_OUTSTANDING_ASYNC("i2p_connection::on_read_line");
		boost::asio::async_read_until(s->next_layer(),
			boost::asio::dynamic_buffer(s->read_buffer, i2p_stream::max_line_length),
			'\n',
			[this, s](error_code const& ec, std::size_t const len) { on_read_line(ec, len, s); });
	}

	void i2p_connection::on_read_line(
		error_code const& ec, std::size_t const len, std::shared_ptr<control_stream> const& s)
	{
		COMPLETE_ASYNC("i2p_connection::on_read_line");

		// this SAM session was closed or replaced
		if (s != m_sam_socket)
			return;

		error_code const invalid_response(i2p_error::parse_failed);
		if (ec)
		{
			// not_found means the line is too long
			drop_session(ec == boost::asio::error::not_found ? invalid_response : ec);
			return;
		}

		string_view const line(s->read_buffer.data(), len - 1);
		if (aux::split_string(line, ' ').first == "PING"_sv)
		{
			send_command("PONG"_sv, line.substr(4));
		}
		else if (m_state == sam_name_lookup)
		{
			aux::sam_reply reply = aux::parse_sam_reply(line, "NAMING"_sv, "REPLY"_sv);
			if (!reply.ec && reply.value.empty())
				reply.ec = invalid_response;
			if (reply.ec == invalid_response)
			{
				drop_session(invalid_response);
				return;
			}

			m_state = sam_idle;
			auto const handler = std::exchange(s->on_lookup, nullptr);
			if (reply.ec)
				handler(reply.ec, nullptr);
			else
			{
				// null-terminate the destination in place
				auto const start = std::size_t(reply.value.data() - line.data());
				s->read_buffer[start + reply.value.size()] = '\0';
				handler(reply.ec, &s->read_buffer[start]);
			}

			// the handler may have dropped the session, failing the queued lookups
			// with its error, or started a lookup of its own
			if (s == m_sam_socket && m_state == sam_idle && !m_name_lookup.empty())
			{
				auto nl = std::move(m_name_lookup.front());
				m_name_lookup.pop_front();
				do_name_lookup(nl.first, std::move(nl.second));
			}
		}
		else
		{
			// the only other message is the SESSION STATUS saying that the
			// session ended
			error_code const status = aux::parse_sam_reply(line, "SESSION"_sv, "STATUS"_sv).ec;
			drop_session(status ? status : invalid_response);
			return;
		}

		// the session may have been dropped
		if (s != m_sam_socket)
			return;
		s->read_buffer.erase(0, len);
		read_line(s);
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

	void i2p_stream::set_incoming_destination(string_view const line)
	{
		m_dest = decode_i2p_destination(aux::split_string(line, ' ').first);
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
