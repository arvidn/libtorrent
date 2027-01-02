/*

Copyright (c) 2026, Angel Leon
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "test.hpp"

#if TORRENT_USE_I2P

#include "i2cp_utils.hpp"

#include "libtorrent/address.hpp"
#include "libtorrent/aux_/escape_string.hpp"
#include "libtorrent/aux_/i2cp_socket.hpp"
#include "libtorrent/i2p_stream.hpp" // for i2p_error
#include "libtorrent/io_context.hpp"
#include "libtorrent/string_view.hpp"

#include "libtorrent/aux_/disable_warnings_push.hpp"
#include <boost/asio/read.hpp>
#include <boost/asio/write.hpp>
#include "libtorrent/aux_/disable_warnings_pop.hpp"

#include <algorithm>
#include <chrono>

using namespace lt;
using namespace lt::aux::i2cp;
using namespace std::chrono_literals;
using lt::aux::i2cp_socket;

namespace {

using bytes = std::vector<char>;

constexpr std::uint64_t router_date = 1722056360000;
std::array<char, 2> const session_id{{0x12, 0x34}};

enum message_type : int
{
	destroy_session = 3,
	session_status = 20,
	message_status = 22,
	disconnect = 30,
	message_payload = 31,
	set_date = 33,
	request_variable_lease_set = 37,
	host_reply_type = 39
};

// a hang must fail the test, not time out the whole test run
template <typename Done>
void run_until(io_context& ios, Done const& done)
{
	auto const deadline = std::chrono::steady_clock::now() + 10s;
	ios.restart();
	while (!done() && ios.run_one_until(deadline))
	{}
	TEST_CHECK(done());
}

span<char const> str(string_view s) { return {s.data(), std::ptrdiff_t(s.size())}; }

bytes frame(int const type, span<char const> body)
{
	return concat({big_endian(std::uint32_t(body.size())), big_endian(std::uint8_t(type)), body});
}

bytes lease_request_body(std::uint64_t const expires)
{
	return concat({session_id,
		big_endian(std::uint8_t(2)),
		bytes(36, 'a'),
		big_endian(expires),
		bytes(36, 'b'),
		big_endian(expires - 60000)});
}

bytes datagram_body(span<char const> message)
{
	return concat({session_id,
		big_endian(std::uint32_t(1)),
		big_endian(std::uint32_t(message.size())),
		message});
}

// a socket, connected to a router whose messages are written by the test
struct connection
{
	connection()
		: router(ios)
		, socket(ios)
	{
		tcp::acceptor acceptor(ios, tcp::endpoint(make_address_v4("127.0.0.1"), 0));
		int connected = 0;
		auto const handler = [&](error_code const& ec) {
			TEST_CHECK(!ec);
			++connected;
		};
		acceptor.async_accept(router, handler);
		socket.next_layer().async_connect(acceptor.local_endpoint(), handler);
		run_until(ios, [&] { return connected == 2; });
	}

	error_code handshake()
	{
		return wait([&](i2cp_socket::handler h) { socket.async_handshake(std::move(h)); });
	}

	error_code new_session(options const& settings = {})
	{
		return wait([&](i2cp_socket::handler h) {
			socket.async_new_session(keys, settings, std::move(h));
		});
	}

	void open_session()
	{
		send(set_date, big_endian(router_date));
		send(session_status, concat({session_id, big_endian(std::uint8_t(1))}));
		send(request_variable_lease_set, lease_request_body(router_date + 600000));
		TEST_CHECK(!handshake());
		TEST_CHECK(!new_session());
		// the greeting, CreateSession and CreateLeaseSet2
		receive_bytes(13);
		receive();
		receive();
	}

	error_code send_msg(client_message const& msg)
	{
		return wait([&](i2cp_socket::handler h) { socket.async_send_msg(msg, std::move(h)); });
	}

	// calls check with the next message, unless there's an error
	template <typename Fun>
	error_code receive_msg(Fun const& check)
	{
		return wait([&](i2cp_socket::handler h) {
			socket.async_receive_msg([&check, h](error_code const& ec, router_message const& msg) {
				if (!ec)
					check(msg);
				h(ec);
			});
		});
	}
	error_code receive_msg()
	{
		return receive_msg([](router_message const&) { TEST_ERROR("unexpected message"); });
	}

	void send_raw(span<char const> data)
	{
		boost::asio::write(router, boost::asio::buffer(data.data(), std::size_t(data.size())));
	}
	void send(int const type, span<char const> body) { send_raw(frame(type, body)); }

	bytes receive_bytes(std::size_t const size)
	{
		bytes ret(size, 0);
		error_code const ec = wait([&](i2cp_socket::handler h) {
			boost::asio::async_read(
				router, boost::asio::buffer(ret), [h](error_code const& e, std::size_t) { h(e); });
		});
		TEST_CHECK(!ec);
		return ret;
	}

	// a whole frame, including its header
	bytes receive()
	{
		auto const header = receive_bytes(5);
		char const* ptr = header.data();
		return concat({header, receive_bytes(aux::read_uint32(ptr))});
	}

	template <typename Fun>
	error_code wait(Fun const& start)
	{
		bool done = false;
		error_code ret;
		start([&](error_code const& ec) {
			TEST_CHECK(!done);
			ret = ec;
			done = true;
		});
		run_until(ios, [&] { return done; });
		return ret;
	}

	io_context ios;
	tcp::socket router;
	identity const keys = test_identity(0);
	i2cp_socket socket;
};
}

TORRENT_TEST(identity)
{
	auto const keys = test_identity(0);
	TEST_EQUAL(
		sha256(keys.dest()), "93d1c98d7b0ccf74b0095a3fce974dc324d47e8233bf981baa15627e45949cb3");
	TEST_EQUAL(sha256(test_identity(1).dest()),
		"b99f7013b1f2a1c2ba57d2e7fc7c03771298c1992c9d908678b1e271cbbf33fe");
	auto const sig = keys.sign(str("sample"));
	TEST_EQUAL(sha256(sig), "aebeadac7c2ace5eec14b2108cbff8abc6b9ec64f7ac98c21c0de3bc5a8e4d16");
	TEST_CHECK(verify(sig, str("sample"), keys.dest()));
	TEST_CHECK(!verify(sig, str("simple"), keys.dest()));
	TEST_CHECK(!verify(sig, str("sample"), test_identity(1).dest()));

	TEST_CHECK(valid_destination(keys.dest()));
	TEST_CHECK(!valid_destination(span<char const>(keys.dest()).first(390)));
	TEST_CHECK(!valid_destination({}));
	auto ecdsa = keys.dest();
	ecdsa[388] = 1;
	TEST_CHECK(!valid_destination(ecdsa));

	// random ones are unique
	identity const random;
	TEST_CHECK(valid_destination(random.dest()));
	TEST_CHECK(random.dest() != identity().dest());
	auto const encoded = encode_destination(random.dest());
	TEST_CHECK(is_valid_i2p_destination(encoded));
	auto const decoded = base64decode_i2p(encoded);
	TEST_CHECK(span<char const>(decoded) == span<char const>(random.dest()));
}

TORRENT_TEST(open_session)
{
	connection c;
	c.send(set_date, concat({big_endian(router_date), big_endian(std::uint8_t(6)), str("0.9.65")}));
	TEST_CHECK(!c.handshake());
	TEST_CHECK(c.socket.date() >= router_date && c.socket.date() < router_date + 10000);
	TEST_EQUAL(sha256(c.receive_bytes(13)),
		"0627891a5220aac19540d911c5acfd1875119b47ffd6a403a6a34ba0feb3d478");

	// a new date is used right away. Other messages are ignored until there
	// are tunnels.
	c.send(session_status, concat({session_id, big_endian(std::uint8_t(1))}));
	c.send(set_date, big_endian(router_date + 3600000));
	c.send(message_payload, datagram_body(gzip_message(bytes(10, 'x'))));
	c.send(host_reply_type, concat({session_id, bytes(5, 1)}));
	c.send(request_variable_lease_set, lease_request_body(router_date + 3600000 + 600000));
	TEST_CHECK(!c.new_session({{"inbound.length", "2"}, {"outbound.length", "1"}}));

	auto config = c.receive();
	auto const signed_config =
		span<char const>(config).subspan(5).first(int(config.size()) - 5 - 64);
	signature sig;
	std::copy(config.end() - 64, config.end(), sig.begin());
	TEST_CHECK(verify(sig, signed_config, c.keys.dest()));
	char const* ptr = signed_config.end() - 8;
	auto const date = aux::read_uint64(ptr);
	TEST_CHECK(date >= router_date && date < router_date + 10000);
	std::fill(config.end() - 72, config.end(), char(0));
	TEST_EQUAL(sha256(config), "49ebb12e299bff85e960122cb7938fc72f70fc1930ebb0befe3d82a23b7ae706");

	auto const ls = c.receive();
	TEST_EQUAL(ls.size(), 628);
	ptr = ls.data() + 5 + 2 + 1 + 391;
	auto const published = aux::read_uint32(ptr);
	auto const lifetime = aux::read_uint16(ptr);
	TEST_CHECK(published >= (router_date + 3600000) / 1000);
	TEST_EQUAL(published + lifetime, (router_date + 3600000 + 600000) / 1000);
}

// the hashes are of the messages the first version of this code sent
TORRENT_TEST(send)
{
	connection c;
	c.open_session();

	lease_set ls;
	ls.published = std::uint32_t(router_date / 1000);
	for (auto const& entry : {std::make_pair('a', 1722056960), std::make_pair('b', 1722056900)})
	{
		ls.leases.emplace_back();
		ls.leases.back().tunnel.fill(entry.first);
		ls.leases.back().expires = std::uint32_t(entry.second);
	}
	TEST_CHECK(!c.send_msg(ls));
	TEST_EQUAL(
		sha256(c.receive()), "13964f95266ef898692eca996bf6196961b9e313199d210635b2e6f6ec7096c5");

	TEST_CHECK(!c.send_msg(host_lookup{7, 15000, std::string("tracker.i2p")}));
	TEST_EQUAL(
		sha256(c.receive()), "7376ac886efdda613548f02d731028dc8af5991e48a39bd3d5c3f82d750b19a0");

	TEST_CHECK(!c.send_msg(host_lookup{8, 15000, sha256_hash(std::string(32, 'h'))}));
	TEST_EQUAL(
		sha256(c.receive()), "9daab1161cb5c4013c58c777cbcbb2f39eac769df8ec11a8a41225747d93c78f");

	outgoing_datagram msg;
	msg.to = test_identity(1).dest();
	msg.from_port = 123;
	msg.to_port = 456;
	msg.protocol = 6;
	msg.expires = router_date + 60123;
	msg.payload.assign(1000, 'x');
	TEST_CHECK(!c.send_msg(msg));
	TEST_EQUAL(
		sha256(c.receive()), "eb3a06e48c3291d1950ec753fbb2b67e29e3ea773e0d190fef6e842fc1c922b1");
}

TORRENT_TEST(receive)
{
	connection c;
	c.open_session();

	bytes const payload(8192, 'x');
	c.send(message_payload, datagram_body(gzip_message(payload)));
	TEST_CHECK(!c.receive_msg([&](router_message const& m) {
		auto const& msg = std::get<incoming_datagram>(m);
		TEST_EQUAL(msg.from_port, 123);
		TEST_EQUAL(msg.to_port, 456);
		TEST_EQUAL(msg.protocol, 6);
		TEST_CHECK(msg.payload == span<char const>(payload));
	}));

	auto const dest = test_identity(1).dest();
	c.send(host_reply_type,
		concat({session_id, big_endian(std::uint32_t(17)), big_endian(std::uint8_t(0)), dest}));
	TEST_CHECK(!c.receive_msg([&](router_message const& m) {
		auto const& msg = std::get<host_reply>(m);
		TEST_EQUAL(msg.request, 17);
		TEST_CHECK(msg.found);
		TEST_CHECK(msg.dest == span<char const>(dest));
	}));

	c.send(host_reply_type,
		concat({session_id, big_endian(std::uint32_t(18)), big_endian(std::uint8_t(1))}));
	TEST_CHECK(!c.receive_msg([&](router_message const& m) {
		auto const& msg = std::get<host_reply>(m);
		TEST_EQUAL(msg.request, 18);
		TEST_CHECK(!msg.found);
	}));

	c.send(request_variable_lease_set, lease_request_body(router_date + 900000));
	TEST_CHECK(!c.receive_msg([&](router_message const& m) {
		auto const& leases = std::get<lease_request>(m).new_leases.leases;
		TEST_EQUAL(leases.size(), 2);
		TEST_EQUAL(leases.at(0).tunnel[35], 'a');
		TEST_EQUAL(leases.at(0).expires, router_date / 1000 + 900);
		TEST_EQUAL(leases.at(1).tunnel[0], 'b');
		TEST_EQUAL(leases.at(1).expires, router_date / 1000 + 840);
	}));
}

// Routers ignore a lease set that's not newer than the previous one
TORRENT_TEST(lease_set_published)
{
	connection c;
	c.open_session();
	std::uint32_t last = 0;
	auto const renew = [&] {
		c.send(request_variable_lease_set, lease_request_body(router_date + 900000));
		TEST_CHECK(!c.receive_msg([&](router_message const& m) {
			auto const published = std::get<lease_request>(m).new_leases.published;
			TEST_CHECK(published > last);
			last = published;
		}));
	};
	renew();
	renew();
	c.send(set_date, big_endian(router_date - 5000));
	renew();
	c.send(set_date, big_endian(router_date + 60000));
	renew();
	TEST_CHECK(last >= router_date / 1000 + 60);
}

TORRENT_TEST(receive_split_messages)
{
	connection c;
	c.open_session();
	auto const msg = frame(message_payload, datagram_body(gzip_message(bytes(20, 'x'))));
	bool done = false;
	c.socket.async_receive_msg([&](error_code const& ec, router_message const& m) {
		TEST_CHECK(!ec);
		TEST_EQUAL(std::get<incoming_datagram>(m).payload.size(), 20);
		done = true;
	});
	for (char const b : msg)
	{
		TEST_CHECK(!done);
		c.send_raw(b);
		c.ios.restart();
		c.ios.poll();
	}
	run_until(c.ios, [&] { return done; });
}

// messages the user doesn't need to know about, and datagrams that other peers
// broke
TORRENT_TEST(skip_messages)
{
	connection c;
	c.open_session();
	c.send(session_status, concat({session_id, big_endian(std::uint8_t(2))}));
	c.send(message_status, concat({session_id, bytes(13, 0)}));
	c.send(set_date, big_endian(router_date + 3600000));

	auto const valid = gzip_message(str("last"));
	for (std::size_t i = 0; i < valid.size(); ++i)
		c.send(message_payload, datagram_body(span<char const>(valid).first(std::ptrdiff_t(i))));
	// the header fields, except for the ports and protocol, the length of the
	// block, the payload and the trailer
	for (int const i : {0, 1, 2, 3, 10, 11, 12, 13, 14, 15, 18, 19, 22, 23, 26})
	{
		auto broken = valid;
		broken[std::size_t(i)] ^= 1;
		c.send(message_payload, datagram_body(broken));
	}
	c.send(message_payload, datagram_body(gzip_message(bytes(8193, 'x'))));
	c.send(message_payload, datagram_body(gzip_message(bytes{})));

	c.send(message_payload, datagram_body(valid));
	TEST_CHECK(!c.receive_msg([](router_message const& m) {
		TEST_CHECK(std::get<incoming_datagram>(m).payload == str("last"));
	}));
	TEST_CHECK(c.socket.date() >= router_date + 3600000);
}

TORRENT_TEST(invalid_messages)
{
	auto const now = router_date;
	auto const lease_request_with = [&](int const count, std::uint64_t const expires) {
		auto ret = lease_request_body(expires);
		ret[2] = char(count);
		return ret;
	};
	std::vector<bytes> const invalid = {
		// too short and too long
		frame(set_date, bytes(7, 0)),
		frame(set_date, bytes(10, 0)),
		// a time that doesn't fit in 32 bits, in seconds
		frame(set_date, big_endian(std::uint64_t(0x100000000) * 1000)),
		frame(session_status, session_id),
		frame(session_status, concat({session_id, bytes(2, 2)})),
		frame(message_status, concat({session_id, bytes(12, 0)})),
		frame(message_payload, concat({session_id, bytes(7, 0)})),
		frame(message_payload, concat({session_id, bytes(9, 0)})),
		frame(host_reply_type, concat({session_id, bytes(4, 0)})),
		frame(request_variable_lease_set, session_id),
		frame(host_reply_type, {}),
		// unknown message type and status
		frame(99, session_id),
		frame(session_status, concat({session_id, bytes(1, 6)})),
		// the session is already created
		frame(session_status, concat({session_id, bytes(1, 1)})),
		// the wrong session
		frame(session_status, bytes(3, 2)),
		frame(host_reply_type, bytes(7, 1)),
		// the number of leases
		frame(request_variable_lease_set, lease_request_with(0, now + 600000)),
		frame(request_variable_lease_set, lease_request_with(1, now + 600000)),
		frame(request_variable_lease_set, lease_request_with(3, now + 600000)),
		frame(request_variable_lease_set,
			concat({session_id, big_endian(std::uint8_t(17)), bytes(17 * 44, 0)})),
		// their expiration
		frame(request_variable_lease_set, lease_request_with(2, now)),
		frame(request_variable_lease_set, lease_request_with(2, now + 65600000)),
		frame(request_variable_lease_set, lease_request_with(2, 0xffffffffffffffff)),
	};
	for (auto const& msg : invalid)
	{
		connection c;
		c.open_session();
		c.send_raw(msg);
		TEST_EQUAL(c.receive_msg(), error_code(i2p_error::parse_failed));
	}
}

TORRENT_TEST(errors)
{
	{
		connection c;
		c.open_session();
		c.send_raw(concat({big_endian(std::uint32_t(65537)), big_endian(std::uint8_t(31))}));
		TEST_EQUAL(c.receive_msg(), error_code(boost::asio::error::message_size));
	}
	{
		connection c;
		c.open_session();
		c.send(disconnect, bytes(1, 0));
		TEST_EQUAL(c.receive_msg(), error_code(boost::asio::error::connection_reset));
	}
	{
		connection c;
		c.open_session();
		c.router.close();
		TEST_CHECK(c.receive_msg());
	}
	// the router finds the session invalid, or refuses it
	for (char const status : {'\x03', '\x04'})
	{
		connection c;
		c.send(set_date, big_endian(router_date));
		TEST_CHECK(!c.handshake());
		c.send(session_status, concat({session_id, status}));
		TEST_EQUAL(c.new_session(), error_code(i2p_error::i2p_error));
	}
	// or destroys it
	{
		connection c;
		c.open_session();
		c.send(session_status, concat({session_id, bytes(1, 0)}));
		TEST_EQUAL(c.receive_msg(), error_code(boost::asio::error::connection_reset));
	}
	// messages before their time
	for (int const type : {session_status, host_reply_type, request_variable_lease_set})
	{
		connection c;
		c.send(type, concat({session_id, bytes(5, 1)}));
		TEST_EQUAL(c.handshake(), error_code(i2p_error::parse_failed));
	}
	{
		connection c;
		c.send(set_date, big_endian(router_date));
		TEST_CHECK(!c.handshake());
		c.send(request_variable_lease_set, lease_request_body(router_date + 600000));
		TEST_EQUAL(c.new_session(), error_code(i2p_error::parse_failed));
	}
}

TORRENT_TEST(close)
{
	connection c;
	c.open_session();
	error_code result;
	bool done = false;
	c.socket.async_receive_msg([&](error_code const& ec, router_message const&) {
		result = ec;
		done = true;
	});
	c.socket.close();
	TEST_CHECK(!done);
	run_until(c.ios, [&] { return done; });
	TEST_EQUAL(result, error_code(boost::asio::error::operation_aborted));
	TEST_CHECK(c.receive() == frame(destroy_session, session_id));
}
#else
TORRENT_TEST(dummy) {}
#endif
