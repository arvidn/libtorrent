/*

Copyright (c) 2009, 2013-2021, Arvid Norberg
Copyright (c) 2016-2017, 2020-2021, Alden Torres
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_I2P_STREAM_HPP_INCLUDED
#define TORRENT_I2P_STREAM_HPP_INCLUDED

#include "libtorrent/config.hpp"

#if TORRENT_USE_I2P

#include <list>
#include <memory>
#include <string>
#include <vector>
#include <functional>
#include <cstdarg>
#include <cstdio>

#include "libtorrent/aux_/proxy_base.hpp"
#include "libtorrent/aux_/string_util.hpp"
#include "libtorrent/aux_/vector.hpp"
#include "libtorrent/aux_/proxy_settings.hpp"
#include "libtorrent/assert.hpp"
#include "libtorrent/error_code.hpp"
#include "libtorrent/settings_pack.hpp"
#include "libtorrent/aux_/random.hpp"
#include "libtorrent/hex.hpp" // for to_hex
#include "libtorrent/aux_/debug.hpp"
#include "libtorrent/sha1_hash.hpp"
#include "libtorrent/span.hpp"

namespace libtorrent {

namespace i2p_error {

	// error values for the i2p_category error_category.
	enum i2p_error_code
	{
		no_error = 0,
		parse_failed,
		cant_reach_peer,
		i2p_error,
		invalid_key,
		invalid_id,
		timeout,
		key_not_found,
		duplicated_id,
		num_errors
	};

	// hidden
	TORRENT_EXPORT boost::system::error_code make_error_code(i2p_error_code e);
}
}

namespace boost {
namespace system {

template<>
struct is_error_code_enum<libtorrent::i2p_error::i2p_error_code>
{ static const bool value = true; };

}
}


namespace libtorrent {

	// returns the error category for I2P errors
	TORRENT_EXPORT boost::system::error_category& i2p_category();

#if TORRENT_ABI_VERSION == 1
	TORRENT_DEPRECATED
	inline boost::system::error_category& get_i2p_category()
	{ return i2p_category(); }
#endif

	namespace aux {

	// a reply from the SAM bridge. The strings point into the line it was
	// parsed from
	struct sam_reply
	{
		// the RESULT, or parse_failed if the line is not the expected kind of
		// reply or doesn't have a RESULT
		error_code ec;
		string_view version;
		string_view value;
	};

	// ``topic`` and ``type`` are the two words the line must start with
	TORRENT_EXTRA_EXPORT sam_reply parse_sam_reply(
		string_view line, string_view topic, string_view type);
	}

struct i2p_session_options
{
	int m_inbound_quantity = 3;
	int m_outbound_quantity = 3;
	int m_inbound_length = 3;
	int m_outbound_length = 3;
	int m_inbound_length_variance = 0;
	int m_outbound_length_variance = 0;
};

struct TORRENT_EXTRA_EXPORT i2p_stream : aux::proxy_base
{
	explicit i2p_stream(io_context& io_context);
	i2p_stream(i2p_stream&&) noexcept = default;
	// explicitly disallow assignment, to silence msvc warning
	i2p_stream& operator=(i2p_stream const&) = delete;

	enum command_t : std::uint8_t
	{
		cmd_none,
		cmd_create_session,
		cmd_connect,
		cmd_accept,
		cmd_incoming,
		// like cmd_create_session, but if the SAM bridge supports SAM 3.3 it
		// creates a MASTER session with a STREAM subsession. The session ID is
		// that of the subsession, the MASTER session's is followed by "-m"
		cmd_create_master_session
	};

	void set_command(command_t c) { m_command = c; }

	void set_session_options(i2p_session_options const& session_options)
	{
		m_session_options = session_options;
	}
	i2p_session_options const& session_options() const { return m_session_options; }

	void set_session_id(char const* id) { m_id = id; }

	// the binary destination to connect to, it must be valid
	void set_destination(span<char const> d);

	// the binary destination of the remote end. For an accepted connection
	// it's empty if the SAM bridge reported an invalid destination
	span<char const> destination() const { return m_dest; }
	sha256_hash const& destination_hash() const { return m_dest_hash; }

	void close(error_code& ec)
	{
		m_closed = true;
		proxy_base::close(ec);
	}

#ifndef BOOST_NO_EXCEPTIONS
	void close()
	{
		m_closed = true;
		proxy_base::close();
	}
#endif

	template <class Handler>
	void async_connect(endpoint_type const&, Handler h)
	{
		async_handshake(aux::wrap_allocator(
			[](error_code const& ec, bool, Handler hn) { std::move(hn)(ec); }, std::move(h)));
	}

	// the second argument tells the caller whether we attempted MASTER
	template <class Handler>
	void async_handshake(Handler h)
	{
		m_closed = false;
		m_resolver.async_resolve(m_hostname, aux::to_string(m_port).data(), aux::wrap_allocator(
			[this](error_code const& ec, tcp::resolver::results_type ips, Handler hn) {
				do_connect(ec, std::move(ips), std::move(hn));
			}, std::move(h)));
	}

	// a NAMING REPLY or an incoming connection's destination line carries a
	// whole destination, plus some protocol text
	static constexpr int max_line_length = int(aux::max_i2p_destination_len) + 512;

private:
	// an operation that had completed already when close() was called is
	// aborted too
	template <typename Handler>
	bool handle_error(error_code const& e, Handler h)
	{
		return proxy_base::handle_error(
			m_closed ? error_code(boost::asio::error::operation_aborted) : e,
			[this, inner = std::move(h)](error_code const& ec) mutable {
				std::move(inner)(ec,
					m_state == read_master_create_response || m_state == read_session_add_response);
			});
	}

	enum state_t : std::uint8_t
	{
		read_hello_response,
		read_connect_response,
		read_accept_response,
		read_session_create_response,
		read_master_create_response,
		read_session_add_response
	};

	// decodes and validates the line announcing an incoming connection. It's a
	// base64 destination, optionally followed by a space and options
	void set_incoming_destination(string_view line);
	bool format_connect_command();

	// formats a SAM command into m_buffer, ready to be handed to async_write().
	// The command has to live in a member, and not in a local buffer, since it
	// must stay valid until the asynchronous write completes, which is after
	// the function starting it has returned. Returns false if the command
	// doesn't fit, in which case it would have been truncated into something
	// the SAM bridge can't parse.
	bool format_command(char const* fmt, ...) TORRENT_FORMAT(2, 3)
	{
		// STREAM CONNECT with the largest accepted destination (1024 bytes,
		// 1368 base64 characters) is 1440 characters
		int const capacity = 2048;
		m_buffer.resize(capacity);
		std::va_list args;
		va_start(args, fmt);
		int const size = std::vsnprintf(m_buffer.data(), std::size_t(capacity), fmt, args);
		va_end(args);
		if (size < 0 || size >= capacity)
		{
			m_buffer.clear();
			return false;
		}
		m_buffer.resize(size);
		return true;
	}

	template <typename Handler>
	void do_connect(error_code const& e, tcp::resolver::results_type ips, Handler h)
	{
		TORRENT_ASSERT(m_magic == 0x1337);
		if (e || ips.empty())
		{
			// the handler may destroy this stream
			error_code ec;
			close(ec);
			std::move(h)(e, false);
			return;
		}

		// the resolve may have completed before close() could cancel it,
		// connecting would open the socket again
		if (m_closed)
		{
			std::move(h)(boost::asio::error::operation_aborted, false);
			return;
		}

		auto i = ips.begin();
		ADD_OUTSTANDING_ASYNC("i2p_stream::connected");
		m_sock.async_connect(i->endpoint(), aux::wrap_allocator(
			[this](error_code const& ec, Handler hn) {
				connected(ec, std::move(hn));
			}, std::move(h)));
	}

	template <typename Handler>
	void connected(error_code const& e, Handler h)
	{
		TORRENT_ASSERT(m_magic == 0x1337);
		COMPLETE_ASYNC("i2p_stream::connected");
		if (handle_error(e, h)) return;

		// send hello command
		m_state = read_hello_response;
		// 3.3 is only required for MASTER sessions. From 3.2 on, the SAM bridge
		// appends ports to the destination of incoming connections, which
		// streams have no use for
		string_view const cmd = m_command == cmd_create_master_session
			? "HELLO VERSION MIN=3.1 MAX=3.3\n"_sv
			: "HELLO VERSION MIN=3.1 MAX=3.1\n"_sv;

		ADD_OUTSTANDING_ASYNC("i2p_stream::start_read_line");
		async_write(m_sock,
			boost::asio::buffer(cmd.data(), cmd.size()),
			aux::wrap_allocator(
				[this](error_code const& ec, std::size_t, Handler hn) {
					start_read_line(ec, std::move(hn));
				},
				std::move(h)));
	}

	template <typename Handler>
	void start_read_line(error_code const& e, Handler h)
	{
		TORRENT_ASSERT(m_magic == 0x1337);
		COMPLETE_ASYNC("i2p_stream::start_read_line");
		if (handle_error(e, h)) return;

		ADD_OUTSTANDING_ASYNC("i2p_stream::read_line");
		m_buffer.assign(1, '\0');
		async_read(m_sock, boost::asio::buffer(m_buffer), aux::wrap_allocator(
			[this](error_code const& ec, std::size_t, Handler hn) {
				read_line(ec, std::move(hn));
			}, std::move(h)));
	}

	template <typename Handler>
	void read_line(error_code const& e, Handler h)
	{
		TORRENT_ASSERT(m_magic == 0x1337);
		COMPLETE_ASYNC("i2p_stream::read_line");
		if (handle_error(e, h)) return;

		auto const read_pos = int(m_buffer.size());

		// look for \n which means end of the response
		if (m_buffer[read_pos - 1] != '\n')
		{
			if (read_pos >= max_line_length)
			{
				handle_error(error_code(i2p_error::parse_failed, i2p_category()), std::move(h));
				return;
			}
			ADD_OUTSTANDING_ASYNC("i2p_stream::read_line");
			// read another byte from the socket
			m_buffer.resize(read_pos + 1);
			async_read(m_sock, boost::asio::buffer(&m_buffer[read_pos], 1), aux::wrap_allocator(
			[this](error_code const& ec, std::size_t, Handler hn) {
				read_line(ec, std::move(hn));
			}, std::move(h)));
			return;
		}
		m_buffer[read_pos - 1] = 0;

		if (m_command == cmd_incoming)
		{
			// this is the line containing the destination
			// of the incoming connection in an accept call
			set_incoming_destination(m_buffer.data());
			// the handler may issue the next command into m_buffer
			std::vector<char>().swap(m_buffer);
			std::move(h)(e, false);
			return;
		}

		string_view topic = "SESSION"_sv;
		string_view type = "STATUS"_sv;
		if (m_state == read_hello_response)
		{
			topic = "HELLO"_sv;
			type = "REPLY"_sv;
		}
		else if (m_state == read_connect_response || m_state == read_accept_response)
			topic = "STREAM"_sv;

		aux::sam_reply const reply =
			aux::parse_sam_reply({m_buffer.data(), m_buffer.size() - 1}, topic, type);
		if (handle_error(reply.ec, h))
			return;

		switch (m_state)
		{
		case read_hello_response:
			switch (m_command)
			{
				case cmd_create_master_session:
					if (reply.version == "3.3"_sv)
					{
						m_state = read_master_create_response;
						send_session_create(std::move(h), "MASTER");
						break;
					}
					[[fallthrough]];
				case cmd_create_session:
					m_state = read_session_create_response;
					send_session_create(std::move(h), "STREAM");
					break;
				case cmd_accept:
					send_accept(std::move(h));
					break;
				case cmd_connect:
					send_connect(std::move(h));
					break;
				case cmd_none:
				case cmd_incoming:
					std::vector<char>().swap(m_buffer);
					std::move(h)(e, false);
			}
			break;
		case read_connect_response:
		case read_session_create_response:
		case read_session_add_response:
			std::vector<char>().swap(m_buffer);
			std::move(h)(e, m_state == read_session_add_response);
			break;
		case read_master_create_response:
			send_session_add(std::move(h));
			break;
		case read_accept_response:
			// the SAM bridge is waiting for an incoming
			// connection.
			// wait for one more line containing
			// the destination of the remote peer
			m_command = cmd_incoming;
			m_buffer.assign(1, '\0');
			ADD_OUTSTANDING_ASYNC("i2p_stream::read_line");
			async_read(m_sock, boost::asio::buffer(m_buffer), aux::wrap_allocator(
				[this](error_code const& err, std::size_t, Handler hn) {
					read_line(err, std::move(hn));
				}, std::move(h)));
			break;
		}
	}

	template <typename Handler>
	void send_connect(Handler h)
	{
		TORRENT_ASSERT(m_magic == 0x1337);
		m_state = read_connect_response;
		if (!format_connect_command())
		{
			handle_error(boost::asio::error::message_size, std::move(h));
			return;
		}
		ADD_OUTSTANDING_ASYNC("i2p_stream::start_read_line");
		async_write(m_sock,
			boost::asio::buffer(m_buffer),
			aux::wrap_allocator(
				[this](error_code const& ec, std::size_t, Handler hn) {
					start_read_line(ec, std::move(hn));
				},
				std::move(h)));
	}

	template <typename Handler>
	void send_accept(Handler h)
	{
		TORRENT_ASSERT(m_magic == 0x1337);
		m_state = read_accept_response;
		if (!format_command("STREAM ACCEPT ID=%s\n", m_id.c_str()))
		{
			handle_error(boost::asio::error::message_size, std::move(h));
			return;
		}
		ADD_OUTSTANDING_ASYNC("i2p_stream::start_read_line");
		async_write(m_sock,
			boost::asio::buffer(m_buffer),
			aux::wrap_allocator(
				[this](error_code const& ec, std::size_t, Handler hn) {
					start_read_line(ec, std::move(hn));
				},
				std::move(h)));
	}

	template <typename Handler>
	void send_session_add(Handler h)
	{
		TORRENT_ASSERT(m_magic == 0x1337);
		m_state = read_session_add_response;
		if (!format_command("SESSION ADD STYLE=STREAM ID=%s\n", m_id.c_str()))
		{
			handle_error(boost::asio::error::message_size, std::move(h));
			return;
		}
		ADD_OUTSTANDING_ASYNC("i2p_stream::start_read_line");
		async_write(m_sock,
			boost::asio::buffer(m_buffer),
			aux::wrap_allocator(
				[this](error_code const& ec, std::size_t, Handler hn) {
					start_read_line(ec, std::move(hn));
				},
				std::move(h)));
	}

	// style is either STREAM or MASTER. A MASTER session can't be used for
	// anything on its own, it needs subsessions added to it. All subsessions
	// share its destination and tunnels
	template <typename Handler>
	void send_session_create(Handler h, char const* const style)
	{
		TORRENT_ASSERT(m_magic == 0x1337);
		if (!format_command(
				"SESSION CREATE STYLE=%s ID=%s%s "
				"DESTINATION=TRANSIENT SIGNATURE_TYPE=7 i2cp.leaseSetEncType=4,0 "
				"inbound.quantity=%d outbound.quantity=%d inbound.length=%d outbound.length=%d "
				"inbound.lengthVariance=%d outbound.lengthVariance=%d\n",
				style,
				m_id.c_str(),
				style == "MASTER"_sv ? "-m" : "",
				m_session_options.m_inbound_quantity,
				m_session_options.m_outbound_quantity,
				m_session_options.m_inbound_length,
				m_session_options.m_outbound_length,
				m_session_options.m_inbound_length_variance,
				m_session_options.m_outbound_length_variance))
		{
			handle_error(boost::asio::error::message_size, std::move(h));
			return;
		}
		ADD_OUTSTANDING_ASYNC("i2p_stream::start_read_line");
		async_write(m_sock,
			boost::asio::buffer(m_buffer),
			aux::wrap_allocator(
				[this](error_code const& ec, std::size_t, Handler hn) {
					start_read_line(ec, std::move(hn));
				},
				std::move(h)));
	}

	// send and receive buffer
	aux::vector<char> m_buffer;
	// i2p_connection replaces its session ID when it opens a new SAM session,
	// possibly before this stream has sent its command
	std::string m_id;
	std::vector<char> m_dest;
	sha256_hash m_dest_hash;

	i2p_session_options m_session_options;

	command_t m_command;
	state_t m_state;
	bool m_closed = false;
};

class TORRENT_EXTRA_EXPORT i2p_connection
{
	using name_lookup_handler = std::function<void(error_code const&, char const*)>;

	// the connection controlling a SAM session, which ends when it's closed.
	// Outstanding operations may complete after the session was replaced. The
	// buffers they use belong to the connection
	struct control_stream : i2p_stream
	{
		using i2p_stream::i2p_stream;

		std::string read_buffer;
		// the commands being written, and the ones to write next
		std::string write_buffer;
		std::string write_queue;
		// called with the next NAMING REPLY
		name_lookup_handler on_lookup;
	};

public:
	explicit i2p_connection(io_context& ios);
	~i2p_connection();
	// explicitly disallow assignment, to silence msvc warning
	i2p_connection& operator=(i2p_connection const&) = delete;

	aux::proxy_settings proxy() const;

	bool is_open() const
	{
		return m_sam_socket
			&& m_sam_socket->is_open()
			&& m_state != sam_connecting;
	}
	template <typename Handler>
	void open(std::string const& hostname, int port,
		i2p_session_options const& session_options, Handler handler)
	{
		// we already seem to have a session to this SAM router
		if (m_hostname == hostname
			&& m_port == port
			&& m_sam_socket
			&& (is_open() || m_state == sam_connecting)) return;

		m_hostname = hostname;
		m_port = port;

		if (m_hostname.empty()) return;

		// late completions of the replaced session must not affect the new one
		close_sam_socket(boost::asio::error::operation_aborted);

		create_session(i2p_stream::cmd_create_master_session, session_options, std::move(handler));
	}
	void close(error_code&);

	// the ID of the SAM session to use for streams (STREAM CONNECT and STREAM
	// ACCEPT). With a MASTER session, that's its STREAM subsession
	// TODO: make this a string_view
	char const* session_id() const { return m_session_id.c_str(); }

	// true if the SAM session is a MASTER session (SAM 3.3), which
	// subsessions of other styles can be added to
	bool is_master_session() const { return m_master; }
	// our own base64 destination
	std::string const& local_endpoint() const { return m_i2p_local_endpoint; }
	sha256_hash const& local_destination_hash() const { return m_local_dest_hash; }

	template <typename Handler>
	void async_name_lookup(char const* name, Handler handler)
	{
		// without a SAM session nothing would ever drain the queue
		if (!m_sam_socket)
		{
			post(m_io_service, [h = std::move(handler)]() mutable {
				h(error_code(errors::no_i2p_router), nullptr);
			});
			return;
		}
		// lookups share the session's SAM control socket, failing them there
		// would tear down the whole i2p session
		string_view const n(name);
		if (n.size() > aux::max_i2p_name_len || !aux::is_valid_i2p_name(n))
		{
			post(m_io_service, [h = std::move(handler)]() mutable {
				h(error_code(i2p_error::invalid_key), nullptr);
			});
			return;
		}
		if (m_state == sam_idle && m_name_lookup.empty() && is_open())
			do_name_lookup(name, std::move(handler));
		else
			m_name_lookup.emplace_back(std::string(name)
				, std::move(handler));
	}

private:
	// cmd is cmd_create_master_session or cmd_create_session
	template <typename Handler>
	void create_session(i2p_stream::command_t const cmd,
		i2p_session_options const& session_options,
		Handler handler)
	{
		m_state = sam_connecting;

		char tmp[20];
		aux::random_bytes(tmp);
		m_session_id.resize(sizeof(tmp) * 2);
		aux::to_hex(tmp, &m_session_id[0]);

		m_sam_socket = std::make_shared<control_stream>(m_io_service);
		m_sam_socket->set_proxy(m_hostname, m_port);
		m_sam_socket->set_command(cmd);
		m_sam_socket->set_session_id(m_session_id.c_str());
		m_sam_socket->set_session_options(session_options);

		ADD_OUTSTANDING_ASYNC("i2p_stream::on_sam_connect");
		m_sam_socket->async_handshake(aux::wrap_allocator(
			[this, s = m_sam_socket](error_code const& ec, bool const master, Handler hn) {
				on_sam_connect(ec, master, s, std::move(hn));
			},
			std::move(handler)));
	}

	template <typename Handler>
	void on_sam_connect(error_code const& ec,
		bool const master,
		std::shared_ptr<control_stream> const& s,
		Handler h)
	{
		COMPLETE_ASYNC("i2p_stream::on_sam_connect");

		// this SAM session was closed or replaced
		if (s != m_sam_socket)
		{
			std::move(h)(error_code(boost::asio::error::operation_aborted));
			return;
		}

		if (ec && master)
		{
			// The SAM bridge may support MASTER sessions, but still fail to
			// create one. The Java SAM bridge does if its UDP port is taken.
			// Settle for a STREAM session. It needs a new connection, this one
			// may be closed or have a MASTER session already
			create_session(i2p_stream::cmd_create_session, s->session_options(), std::move(h));
			return;
		}

		m_state = sam_idle;

		if (ec)
		{
			// a SAM error reply leaves the socket open, the session must not be
			// reused for lookups or prevent open() from reconnecting
			drop_session(ec);
			std::move(h)(ec);
			return;
		}

		// from now on, there is always an outstanding read
		read_line(s);

		do_name_lookup("ME",
			[this, w = std::weak_ptr<control_stream>(s), master, hn = std::move(h)](
				error_code const& e, char const* dst) mutable {
				// this SAM session was closed or replaced
				if (w.lock() != m_sam_socket)
					std::move(hn)(e);
				else
					set_local_endpoint(e, dst, master, std::move(hn));
			});
	}

	// returns false if dest is not a valid base64 destination
	bool set_local_destination(string_view dest);

	void abort_name_lookups(error_code const& ec);
	void drop_session(error_code const& ec);

	// fails the outstanding lookup, but not the queued ones
	void close_sam_socket(error_code const& ec);

	void do_name_lookup(string_view name, name_lookup_handler handler);
	void send_command(string_view command, string_view argument);
	void write_commands(std::shared_ptr<control_stream> const& s);
	void read_line(std::shared_ptr<control_stream> const& s);
	void on_read_line(
		error_code const& ec, std::size_t len, std::shared_ptr<control_stream> const& s);

	template <typename Handler>
	void set_local_endpoint(error_code const& ec, char const* dest, bool const master, Handler h)
	{
		error_code e = ec;
		if (!e && (dest == nullptr || !set_local_destination(dest)))
			e = error_code(i2p_error::parse_failed, i2p_category());

		if (e)
			drop_session(e);
		else
			m_master = master;

		std::move(h)(e);
	}

	// to talk to i2p SAM bridge
	std::shared_ptr<control_stream> m_sam_socket;
	std::string m_hostname;
	int m_port;

	// our i2p endpoint key
	std::string m_i2p_local_endpoint;
	sha256_hash m_local_dest_hash;
	std::string m_session_id;

	// the current SAM session is a MASTER session, with a STREAM subsession
	bool m_master = false;

	std::list<std::pair<std::string, name_lookup_handler>> m_name_lookup;

	enum state_t
	{
		sam_connecting,
		sam_name_lookup,
		sam_idle
	};

	state_t m_state;

	io_context& m_io_service;
};

}

#endif // TORRENT_USE_I2P

#endif
