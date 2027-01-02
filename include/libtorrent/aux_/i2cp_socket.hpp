/*

Copyright (c) 2026, Angel Leon
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_I2CP_SOCKET_HPP
#define TORRENT_I2CP_SOCKET_HPP

#include "libtorrent/config.hpp"

#if TORRENT_USE_I2P

#include "libtorrent/aux_/debug.hpp"
#include "libtorrent/aux_/i2cp_identity.hpp"
#include "libtorrent/assert.hpp"
#include "libtorrent/error_code.hpp"
#include "libtorrent/io_context.hpp"
#include "libtorrent/sha1_hash.hpp"
#include "libtorrent/socket.hpp"
#include "libtorrent/span.hpp"
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace libtorrent::aux::i2cp {

// session options, as defined by the I2CP specification
using options = std::map<std::string, std::string>;

// an inbound tunnel other peers can reach us through
struct lease
{
	// the gateway's router hash, followed by the tunnel ID
	std::array<char, 36> tunnel;
	// posix time
	std::uint32_t expires;
};

struct lease_set
{
	// posix time
	std::uint32_t published = 0;
	std::vector<lease> leases;
};

// Messages from the router. The spans are valid until the next call to
// async_receive_msg().

// a datagram from another destination
struct incoming_datagram
{
	int from_port = 0;
	int to_port = 0;
	int protocol = 0;
	span<char const> payload;
};

// the response to a host_lookup
struct host_reply
{
	std::uint32_t request = 0;
	bool found = false;
	span<char const> dest;
};

// The leases are about to expire. Send new_leases to publish the new ones.
struct lease_request
{
	lease_set new_leases;
};

using router_message = std::variant<incoming_datagram, host_reply, lease_request>;

// Messages to the router

struct outgoing_datagram
{
	destination to;
	int from_port = 0;
	int to_port = 0;
	int protocol = 0;
	// milliseconds since the posix epoch
	std::uint64_t expires = 0;
	std::vector<char> payload;
};

struct host_lookup
{
	std::uint32_t request = 0;
	// milliseconds
	std::uint32_t timeout = 0;
	// a hostname or the hash of a destination
	std::variant<std::string, sha256_hash> name;
};

using client_message = std::variant<outgoing_datagram, host_lookup, lease_set>;

}

namespace libtorrent::aux {

// The client side of an I2CP connection to a router. It sends and receives
// whole messages and hides their encoding. The calls are, in order:
//
//   next_layer().async_connect()
//   async_handshake()
//   async_new_session()
//   async_receive_msg() and async_send_msg(), any number of times
//
// There can be one outstanding async_receive_msg() and one outstanding
// async_send_msg() at a time. The socket must outlive its operations, close()
// cancels them.
struct TORRENT_EXTRA_EXPORT i2cp_socket
{
	using handler = std::function<void(error_code const&)>;

	explicit i2cp_socket(io_context& ios);

	tcp::socket& next_layer() { return m_socket; }
	tcp::socket const& next_layer() const { return m_socket; }

	// agree on the protocol and learn the router's date
	void async_handshake(handler h);

	// Create a session for the destination ``keys`` and publish its first lease
	// set. It completes once the router has built tunnels, which may take
	// minutes. ``keys`` must outlive the socket.
	void async_new_session(i2cp::identity const& keys, i2cp::options const& settings, handler h);

	// The handler is void(error_code const&, i2cp::router_message).
	// Messages that only affect the state of the socket are not passed on.
	template <typename Handler>
	void async_receive_msg(Handler h)
	{
		async_read_frame([this, handler = std::move(h)](error_code ec) mutable {
			std::optional<i2cp::router_message> msg;
			if (!ec)
				msg = parse(ec);
			if (!ec && !msg)
				return async_receive_msg(std::move(handler));
			handler(ec, msg ? std::move(*msg) : i2cp::router_message{});
		});
	}

	// The handler is void(error_code const&). The payload of a datagram must
	// stay valid until it's called.
	template <typename Handler>
	void async_send_msg(i2cp::client_message const& msg, Handler h)
	{
		TORRENT_ASSERT(m_state == state_t::created);
		async_write_frame(
			std::visit([this](auto const& m) { return this->encode(m); }, msg), std::move(h));
	}

	// Tells the router to destroy the session, if that can be done without
	// blocking, and closes the connection.
	void close();

	// The router's date, in milliseconds since the posix epoch. It advances
	// with the monotonic clock, so that changes to the local time cannot
	// invalidate signed data.
	std::uint64_t date() const;

private:
	enum class state_t : std::uint8_t
	{
		handshake,
		synchronized,
		creating,
		created
	};

	// a header, a payload which isn't copied, and a trailer
	using frame_buffers = std::array<boost::asio::const_buffer, 3>;

	template <typename Handler>
	void async_read_frame(Handler h)
	{
		ADD_OUTSTANDING_ASYNC("i2cp_socket::on_header");
		boost::asio::async_read(m_socket,
			boost::asio::buffer(m_frame_header),
			[this, handler = std::move(h)](error_code ec, std::size_t) mutable {
				COMPLETE_ASYNC("i2cp_socket::on_header");
				if (!ec)
					allocate_frame(ec);
				if (ec)
					return handler(ec);
				ADD_OUTSTANDING_ASYNC("i2cp_socket::on_body");
				boost::asio::async_read(m_socket,
					boost::asio::buffer(m_receive_buffer),
					[hn = std::move(handler)](error_code const& e, std::size_t) mutable {
						COMPLETE_ASYNC("i2cp_socket::on_body");
						hn(e);
					});
			});
	}

	template <typename Handler>
	void async_write_frame(frame_buffers const& buffers, Handler h)
	{
		TORRENT_ASSERT(!m_writing);
		m_writing = true;
		ADD_OUTSTANDING_ASYNC("i2cp_socket::on_write");
		boost::asio::async_write(m_socket,
			buffers,
			[this, handler = std::move(h)](error_code const& ec, std::size_t) mutable {
				COMPLETE_ASYNC("i2cp_socket::on_write");
				m_writing = false;
				handler(ec);
			});
	}

	void await_leases(handler h);
	void allocate_frame(error_code& ec);
	std::optional<i2cp::router_message> parse(error_code& ec);
	std::optional<i2cp::router_message> parse_session_message(error_code& ec);
	std::optional<i2cp::router_message> parse_lease_request(span<char const> body, error_code& ec);
	std::optional<i2cp::router_message> parse_datagram(span<char const> message);

	// these encode a message into m_send_buffer. The payload of a datagram is
	// not copied
	void begin_message(std::uint8_t type);
	frame_buffers finish_frame(span<char const> payload = {}, int trailer_size = 0);
	frame_buffers encode(i2cp::outgoing_datagram const& msg);
	frame_buffers encode(i2cp::host_lookup const& msg);
	frame_buffers encode(i2cp::lease_set const& msg);

	tcp::socket m_socket;
	i2cp::identity const* m_keys = nullptr;

	// the length and type of the frame being received
	std::array<char, 5> m_frame_header{};
	std::vector<char> m_receive_buffer;
	// the uncompressed payload of the last datagram
	std::vector<char> m_datagram;
	std::vector<char> m_send_buffer;

	// what to add to the monotonic clock to get the router's date
	std::uint64_t m_date_offset = 0;
	// the posix time of the last lease set
	std::uint32_t m_published = 0;
	std::array<char, 2> m_session_id{};
	state_t m_state = state_t::handshake;
	bool m_writing = false;
};
}
#endif

#endif // TORRENT_I2CP_SOCKET_HPP
