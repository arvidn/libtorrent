/*

Copyright (c) 2026, Angel Leon
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_I2CP_STREAM_HPP
#define TORRENT_I2CP_STREAM_HPP

#include "libtorrent/config.hpp"

#if TORRENT_USE_I2P

#include "libtorrent/aux_/i2cp.hpp"
#include "libtorrent/socket.hpp"
#include "libtorrent/error_code.hpp"
#include "libtorrent/io_context.hpp"
#include <functional>
#include <memory>

namespace libtorrent::aux::i2cp {

// Keep transport state independent of sockets so a simulator can drive both
// ends with the same monotonic clock. All times are in milliseconds.
struct TORRENT_EXTRA_EXPORT stream
{
	using tick = std::int64_t;
	stream(std::uint32_t id, tick now);
	void receive(packet p, tick now);
	std::vector<packet> poll(tick now);
	std::size_t write(string_view data);
	void close() { m_closing = true; }
	bool connected() const { return m_peer && !m_flight.count(0) && m_next > 0; }
	bool dead() const { return m_dead; }
	bool eof() const { return m_eof; }
	bool finished() const { return m_sent_close && m_flight.empty() && m_eof; }
	std::uint32_t peer_id() const { return m_peer; }
	std::string input;

private:
	// Retain the payload until acknowledged. Each retry gets fresh ACK fields.
	struct sent
	{
		int flags;
		std::string data;
		tick time;
		tick timeout = 0;
		int tries = 1;
		bool missing = false;
	};
	packet make_packet(std::uint32_t seq, sent const& item) const;
	void acknowledge(packet const& p, tick now);
	std::map<std::uint32_t, sent> m_flight;
	std::map<std::uint32_t, packet> m_early;
	std::string m_output;
	std::uint32_t m_id;
	std::uint32_t m_peer = 0;
	std::uint32_t m_next = 0;
	std::uint32_t m_expected = 0;
	std::uint32_t m_recovery = 0;
	// The standard streaming MTU leaves room for I2P tunnel overhead.
	std::size_t m_mtu = 1812;
	// Start with a small burst. Cap growth well below the 255 NACK wire limit.
	static constexpr int max_window = 128;
	double m_window = 6;
	double m_threshold = max_window;
	double m_peak = max_window;
	tick m_shrunk = 0;
	tick m_rtt = 0;
	tick m_variance = 0;
	// Allow for tunnel setup before we have a round trip measurement.
	tick m_timeout = 7000;
	tick m_received;
	tick m_sent;
	tick m_ack = 0;
	tick m_choked = 0;
	int m_pending = 0;
	// During silence only probe the front of the window. Once an ACK
	// advances, refill the rest without waiting for each packet to time out.
	tick m_probe = 0;
	tick m_refill = 0;
	bool m_closing = false;
	bool m_sent_close = false;
	bool m_eof = false;
	bool m_dead = false;
	bool m_full = false;
};
}

namespace libtorrent::aux {
struct i2cp_session;
struct i2cp_channel;

// Adapt one multiplexed channel to the socket interface used by peers and trackers.
struct TORRENT_EXTRA_EXPORT i2cp_stream
{
	using handler = std::function<void(error_code const&, std::size_t)>;
	i2cp_stream(std::shared_ptr<i2cp_session> session, string_view dest);
	i2cp_stream(std::shared_ptr<i2cp_session> session, std::shared_ptr<i2cp_channel> channel);
	i2cp_stream(i2cp_stream&&) noexcept = default;
	~i2cp_stream();

	std::string const& destination() const;
	std::string const& local_i2p_endpoint() const;
	void async_connect(tcp::endpoint const&, std::function<void(error_code const&)> h);
	void close();
	void close(error_code&) { close(); }
	void cancel();
	void cancel(error_code&) { cancel(); }
	bool is_open() const;
	std::size_t available() const;
	std::size_t available(error_code&) const { return available(); }
	tcp::endpoint local_endpoint() const
	{
		error_code ec;
		return local_endpoint(ec);
	}
	tcp::endpoint remote_endpoint() const { return {}; }
	tcp::endpoint local_endpoint(error_code& ec) const;
	tcp::endpoint remote_endpoint(error_code&) const { return {}; }
	template <typename Protocol>
	void open(Protocol const&, error_code&)
	{}
	template <typename Protocol>
	void open(Protocol const&)
	{}
	void bind(tcp::endpoint const&, error_code&) {}
	void bind(tcp::endpoint const&) {}
	void non_blocking(bool, error_code&) {}
	void non_blocking(bool) {}
	template <typename T>
	void set_option(T const&, error_code&)
	{}
	template <typename T>
	void set_option(T const&)
	{}
	template <typename T>
	void get_option(T&, error_code&)
	{}
	template <typename T>
	void get_option(T&)
	{}
	template <typename T>
	void io_control(T&, error_code&)
	{}
	template <typename T>
	void io_control(T&)
	{}

	template <typename Buffers>
	void async_read_some(Buffers const& b, handler h)
	{
		start_read(first<boost::asio::mutable_buffer>(b), std::move(h));
	}
	template <typename Buffers>
	void async_write_some(Buffers const& b, handler h)
	{
		start_write(first<boost::asio::const_buffer>(b), std::move(h));
	}
	template <typename Buffers>
	std::size_t read_some(Buffers const& b, error_code& ec)
	{
		return read_buffer(first<boost::asio::mutable_buffer>(b), ec);
	}
	template <typename Buffers>
	std::size_t write_some(Buffers const& b, error_code& ec)
	{
		return write_buffer(first<boost::asio::const_buffer>(b), ec);
	}

private:
	template <typename Buffer, typename Buffers>
	static Buffer first(Buffers const& buffers)
	{
		for (auto i = boost::asio::buffer_sequence_begin(buffers);
			 i != boost::asio::buffer_sequence_end(buffers);
			 ++i)
			if (Buffer(*i).size())
				return Buffer(*i);
		return {};
	}
	void start_read(boost::asio::mutable_buffer b, handler h);
	void start_write(boost::asio::const_buffer b, handler h);
	std::size_t read_buffer(boost::asio::mutable_buffer b, error_code& ec);
	std::size_t write_buffer(boost::asio::const_buffer b, error_code& ec);
	std::shared_ptr<i2cp_session> m_session;
	std::shared_ptr<i2cp_channel> m_channel;
};
}
#endif

#endif // TORRENT_I2CP_STREAM_HPP
