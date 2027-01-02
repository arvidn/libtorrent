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

#include "libtorrent/error_code.hpp"
#include "libtorrent/io_context.hpp"
#include "libtorrent/socket.hpp"
#include "libtorrent/span.hpp"
#include "libtorrent/string_view.hpp"
#include <functional>
#include <memory>
#include <string>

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
	std::size_t send_buffer_size() const;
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
	// success if the stream is connected
	error_code status() const;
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
