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

#include "libtorrent/aux_/i2cp_stream.hpp"
#include "libtorrent/aux_/deadline_timer.hpp"
#include <deque>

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
	void fail(error_code ec);
	void send(int type, std::string body);
	void write();
	void read_header();
	bool handle(int type, string_view data);
	void payload(string_view data);
	void tick();
	void arm_timer();
	std::uint64_t date() const;
	void poll(i2cp_channel& channel);
	std::shared_ptr<i2cp_channel> make_channel(std::string dest);
	// Router replies can arrive out of order or after a local timeout.
	struct lookup_request
	{
		lookup_handler handler;
		std::int64_t deadline;
		std::string hash;
	};
	io_context& m_ios;
	tcp::socket m_socket;
	tcp::resolver m_resolver;
	deadline_timer m_timer;
	i2cp::identity m_keys;
	i2cp::options m_options;
	std::string m_endpoint;
	std::string m_id;
	open_handler m_open;
	std::array<char, 5> m_header{};
	std::string m_body;
	std::deque<std::string> m_queue;
	std::map<std::uint32_t, lookup_request> m_lookups;
	std::map<std::uint32_t, std::shared_ptr<i2cp_channel>> m_channels;
	std::uint32_t m_request = 0;
	std::int64_t m_deadline = 0;
	std::uint64_t m_date_offset = 0;
	bool m_timer_armed = false;
	bool m_ready = false;
	bool m_stopped = false;
	bool m_creating = false;
};
}
}
#endif

#endif // TORRENT_I2CP_SESSION_HPP
