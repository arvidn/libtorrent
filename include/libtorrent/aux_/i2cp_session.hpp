/*

Copyright (c) 2026, Angel Leon
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_I2CP_SESSION_HPP
#define TORRENT_I2CP_SESSION_HPP

#include "libtorrent/config.hpp"

#if TORRENT_USE_I2P

#include "libtorrent/aux_/deadline_timer.hpp"
#include "libtorrent/aux_/i2cp_identity.hpp"
#include "libtorrent/aux_/i2cp_socket.hpp"
#include "libtorrent/aux_/i2cp_stream.hpp"
#include "libtorrent/aux_/i2cp_streaming.hpp"
#include <deque>
#include <map>

namespace libtorrent {
struct i2p_session_options;
namespace aux {
// All streams for a destination share one router socket and lease set.
struct TORRENT_EXTRA_EXPORT i2cp_session : std::enable_shared_from_this<i2cp_session>
{
	using lookup_handler = std::function<void(error_code const&, char const*)>;
	using open_handler = std::function<void(error_code const&)>;
	explicit i2cp_session(io_context& ios);
	void open(
		std::string const& host, int port, i2p_session_options const& options, open_handler h);
	void close();
	void lookup(std::string name, lookup_handler h);
	bool ready() const { return m_ready; }
	bool stopped() const { return m_stopped; }
	std::string const& endpoint() const { return m_endpoint; }
	std::function<void(i2cp_stream)> incoming;

private:
	friend struct i2cp_stream;
	void connect(tcp::endpoint const& router, i2cp::options settings);
	void fail(error_code const& ec);
	void send(i2cp::client_message msg);
	void write();
	void receive();
	void on_message(i2cp::incoming_datagram const& msg);
	void on_message(i2cp::host_reply const& msg);
	void on_message(i2cp::lease_request& msg);
	void tick();
	void arm_timer();
	void poll(i2cp_channel& channel);
	std::shared_ptr<i2cp_channel> make_channel();
	std::shared_ptr<i2cp_channel> accept_channel(
		i2cp::packet const& syn, i2cp::incoming_datagram const& msg);
	// Router replies can arrive out of order or after a local timeout.
	struct lookup_request
	{
		lookup_handler handler;
		std::int64_t deadline;
		// all zeros if the lookup is for a hostname
		sha256_hash hash;
	};
	io_context& m_ios;
	i2cp::identity m_keys;
	i2cp_socket m_socket;
	tcp::resolver m_resolver;
	deadline_timer m_timer;
	std::string m_endpoint;
	open_handler m_open;
	// The first message is being sent, the others wait for their turn.
	std::deque<i2cp::client_message> m_queue;
	// the result of polling a stream, kept to reuse its memory
	std::vector<i2cp::packet> m_packets;
	std::map<std::uint32_t, lookup_request> m_lookups;
	std::map<std::uint32_t, std::shared_ptr<i2cp_channel>> m_channels;
	std::uint32_t m_request = 0;
	std::int64_t m_deadline = 0;
	bool m_timer_armed = false;
	bool m_ready = false;
	bool m_stopped = false;
};
}
}
#endif

#endif // TORRENT_I2CP_SESSION_HPP
