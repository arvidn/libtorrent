/*

Copyright (c) 2026, Angel Leon
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/config.hpp"

#if TORRENT_USE_I2P
#include "libtorrent/aux_/i2cp_socket.hpp"
#include "libtorrent/aux_/io_bytes.hpp"
#include "libtorrent/io_context.hpp"

#include "libtorrent/aux_/disable_warnings_push.hpp"
#include <boost/asio/local/connect_pair.hpp>
#include <boost/asio/local/stream_protocol.hpp>
#include <boost/asio/write.hpp>
#include "libtorrent/aux_/disable_warnings_pop.hpp"
#endif

#include <csignal>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <vector>

#if TORRENT_USE_I2P
namespace {
using namespace lt::aux::i2cp;

// what the router sends to establish a session
std::vector<char> session_setup()
{
	std::uint64_t const date = 1722056360000;
	std::vector<char> ret;
	auto out = std::back_inserter(ret);
	// SetDate
	lt::aux::write_uint32(8, out);
	lt::aux::write_uint8(33, out);
	lt::aux::write_uint64(date, out);
	// SessionStatus, for a session with ID 0
	lt::aux::write_uint32(3, out);
	lt::aux::write_uint8(20, out);
	lt::aux::write_uint16(0, out);
	lt::aux::write_uint8(1, out);
	// RequestVariableLeaseSet
	lt::aux::write_uint32(47, out);
	lt::aux::write_uint8(37, out);
	lt::aux::write_uint16(0, out);
	lt::aux::write_uint8(1, out);
	ret.resize(ret.size() + 36);
	lt::aux::write_uint64(date + 600000, out);
	return ret;
}

struct client
{
	explicit client(lt::io_context& ios)
		: socket(ios)
	{}

	void receive()
	{
		socket.async_receive_msg([this](lt::error_code const& ec, router_message const& msg) {
			// closing the socket ends a write that waits for the router to read
			if (ec)
				return socket.close();
			if (auto const* request = std::get_if<lease_request>(&msg))
			{
				if (sending)
					return receive();
				sending = true;
				socket.async_send_msg(
					request->new_leases, [this](lt::error_code const&) { sending = false; });
			}
			receive();
		});
	}

	lt::aux::i2cp_socket socket;
	bool sending = false;
};
}
#endif

extern "C" int LLVMFuzzerTestOneInput(std::uint8_t const* data, std::size_t size)
{
#if TORRENT_USE_I2P
	if (size == 0)
		return 0;

	static lt::io_context ios;
	static identity const keys(identity::entropy{});
	static std::vector<char> const setup = session_setup();
	// the router may still be writing when the socket is closed
	static auto const old_handler = std::signal(SIGPIPE, SIG_IGN);
	(void)old_handler;
	ios.restart();

	// a TCP connection per run would exhaust the ephemeral ports
	using local = boost::asio::local::stream_protocol;
	local::socket router(ios);
	local::socket peer(ios);
	boost::asio::local::connect_pair(router, peer);
	client c(ios);
	c.socket.next_layer().assign(lt::tcp::v4(), peer.release());

	// most inputs start with a session, to not depend on the fuzzer to make one
	bool const established = data[0] != 0;
	auto const input = boost::asio::buffer(data + 1, size - 1);
	auto const on_written = [&](lt::error_code const&, std::size_t) {
		lt::error_code ec;
		router.shutdown(local::socket::shutdown_send, ec);
	};
	if (established)
		boost::asio::async_write(router,
			std::array<boost::asio::const_buffer, 2>{{boost::asio::buffer(setup), input}},
			on_written);
	else
		boost::asio::async_write(router, input, on_written);

	c.socket.async_handshake([&](lt::error_code const& ec) {
		if (ec)
			return c.socket.close();
		c.socket.async_new_session(keys, {}, [&](lt::error_code const& e) {
			if (e)
				return c.socket.close();
			c.receive();
		});
	});
	ios.run();
	c.socket.close();
#else
	(void)data;
	(void)size;
#endif
	return 0;
}
