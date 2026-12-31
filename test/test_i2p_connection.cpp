/*

Copyright (c) 2026, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "test.hpp"

#if TORRENT_USE_I2P

#include "settings.hpp"
#include "setup_transfer.hpp"

#include "libtorrent/i2p_stream.hpp"
#include "libtorrent/io_context.hpp"
#include "libtorrent/socket.hpp"
#include "libtorrent/error_code.hpp"
#include "libtorrent/span.hpp"
#include "libtorrent/session.hpp"
#include "libtorrent/settings_pack.hpp"
#include "libtorrent/alert_types.hpp"
#include "libtorrent/session_stats.hpp"
#include "libtorrent/aux_/escape_string.hpp" // for i2p_destination_hash

#include <array>
#include <chrono>
#include <cstring>
#include <functional>
#include <memory>
#include <string>

using namespace lt;
using namespace std::chrono_literals;

namespace {

struct lookup_result
{
	bool called = false;
	error_code ec;
};

auto record(std::shared_ptr<lookup_result> r)
{
	return [r](error_code const& ec, char const*) {
		r->called = true;
		r->ec = ec;
	};
}

// a hang must fail the test, not time out the whole test run
void run_to_completion(io_context& ios)
{
	ios.restart();
	ios.run_for(10s);
	TEST_CHECK(ios.stopped());
}

void run_until(io_context& ios, bool const& done)
{
	auto const deadline = std::chrono::steady_clock::now() + 10s;
	while (!done && ios.run_one_until(deadline))
	{}
	TEST_CHECK(done);
}

}

TORRENT_TEST(name_lookup_without_session)
{
	io_context ios;
	i2p_connection conn(ios);

	auto const r = std::make_shared<lookup_result>();
	conn.async_name_lookup("foo.i2p", record(r));
	TEST_CHECK(!r->called);
	run_to_completion(ios);
	TEST_CHECK(r->called);
	TEST_EQUAL(r->ec, error_code(errors::no_i2p_router));
	TEST_EQUAL(r.use_count(), 1);
}

TORRENT_TEST(close_aborts_queued_name_lookups)
{
	io_context ios;

	// a SAM bridge that never answers keeps the session connecting
	tcp::acceptor sam(ios, tcp::endpoint(make_address_v4("127.0.0.1"), 0), false);
	tcp::socket sam_conn(ios);
	bool accepted = false;
	sam.async_accept(sam_conn, [&](error_code const& ec) { accepted = !ec; });

	i2p_connection conn(ios);
	error_code open_ec;
	conn.open(
		"127.0.0.1", sam.local_endpoint().port(), i2p_session_options{}, [&](error_code const& ec) {
			open_ec = ec;
		});

	auto const r1 = std::make_shared<lookup_result>();
	auto const r2 = std::make_shared<lookup_result>();
	conn.async_name_lookup("foo.i2p", record(r1));
	conn.async_name_lookup("bar.i2p", record(r2));

	run_until(ios, accepted);
	ios.run_for(200ms);
	TEST_CHECK(!conn.is_open());
	TEST_CHECK(!r1->called);
	TEST_CHECK(!r2->called);

	error_code ec;
	conn.close(ec);
	sam_conn.close(ec);
	run_to_completion(ios);

	TEST_CHECK(r1->called);
	TEST_CHECK(r2->called);
	TEST_EQUAL(r1->ec, error_code(boost::asio::error::operation_aborted));
	TEST_EQUAL(r2->ec, error_code(boost::asio::error::operation_aborted));
	TEST_EQUAL(open_ec, error_code(boost::asio::error::operation_aborted));
	TEST_EQUAL(r1.use_count(), 1);
	TEST_EQUAL(r2.use_count(), 1);

	// nothing would drain the queue after close()
	auto const r3 = std::make_shared<lookup_result>();
	conn.async_name_lookup("baz.i2p", record(r3));
	run_to_completion(ios);
	TEST_CHECK(r3->called);
	TEST_EQUAL(r3->ec, error_code(errors::no_i2p_router));
}

TORRENT_TEST(failed_sam_connect_aborts_queued_name_lookups)
{
	io_context ios;

	tcp::acceptor sam(ios, tcp::endpoint(make_address_v4("127.0.0.1"), 0), false);
	tcp::socket sam_conn(ios);
	sam.async_accept(sam_conn, [&](error_code const&) {
		error_code ignore;
		sam_conn.close(ignore);
	});

	i2p_connection conn(ios);
	error_code open_ec;
	conn.open(
		"127.0.0.1", sam.local_endpoint().port(), i2p_session_options{}, [&](error_code const& ec) {
			open_ec = ec;
		});

	auto const r1 = std::make_shared<lookup_result>();
	auto const r2 = std::make_shared<lookup_result>();
	conn.async_name_lookup("foo.i2p", record(r1));
	conn.async_name_lookup("bar.i2p", record(r2));

	run_to_completion(ios);

	TEST_CHECK(open_ec);
	TEST_CHECK(!conn.is_open());
	TEST_CHECK(r1->called);
	TEST_CHECK(r2->called);
	TEST_EQUAL(r1->ec, open_ec);
	TEST_EQUAL(r2->ec, open_ec);
	TEST_EQUAL(r1.use_count(), 1);
	TEST_EQUAL(r2.use_count(), 1);
}

TORRENT_TEST(open_closes_replaced_session)
{
	io_context ios;

	// the first SAM bridge never answers, reading is only to detect the
	// client closing the connection
	tcp::acceptor sam1(ios, tcp::endpoint(make_address_v4("127.0.0.1"), 0), false);
	tcp::socket sam1_conn(ios);
	std::array<char, 1024> buf;
	bool sam1_closed = false;
	std::function<void(error_code const&, std::size_t)> const drain = [&](error_code const& ec,
																		  std::size_t) {
		if (ec)
		{
			sam1_closed = true;
			return;
		}
		sam1_conn.async_read_some(boost::asio::buffer(buf), drain);
	};
	bool accepted = false;
	sam1.async_accept(sam1_conn, [&](error_code const& ec) {
		accepted = !ec;
		if (accepted)
			drain({}, 0);
	});

	i2p_connection conn(ios);
	error_code open1_ec;
	conn.open("127.0.0.1",
		sam1.local_endpoint().port(),
		i2p_session_options{},
		[&](error_code const& ec) { open1_ec = ec; });
	run_until(ios, accepted);

	tcp::acceptor sam2(ios, tcp::endpoint(make_address_v4("127.0.0.1"), 0), false);
	tcp::socket sam2_conn(ios);
	sam2.async_accept(sam2_conn, [&](error_code const&) {
		error_code ignore;
		sam2_conn.close(ignore);
	});

	error_code open2_ec;
	conn.open("127.0.0.1",
		sam2.local_endpoint().port(),
		i2p_session_options{},
		[&](error_code const& ec) { open2_ec = ec; });

	run_to_completion(ios);

	TEST_EQUAL(open1_ec, error_code(boost::asio::error::operation_aborted));
	TEST_CHECK(open2_ec);
	TEST_CHECK(open2_ec != error_code(boost::asio::error::operation_aborted));
	TEST_CHECK(sam1_closed);
}

TORRENT_TEST(sam_error_reply_drops_session)
{
	io_context ios;

	// a SAM bridge that rejects HELLO but leaves its end of the connection
	// open, reading on is only to detect the client closing it
	tcp::acceptor sam(ios, tcp::endpoint(make_address_v4("127.0.0.1"), 0), false);
	tcp::socket sam_conn(ios);
	std::array<char, 1024> buf;
	int accepted = 0;
	int closed = 0;
	std::function<void(error_code const&, std::size_t)> const drain = [&](error_code const& ec,
																		  std::size_t) {
		if (ec)
		{
			++closed;
			error_code ignore;
			sam_conn.close(ignore);
			return;
		}
		sam_conn.async_read_some(boost::asio::buffer(buf), drain);
	};
	std::string const reply = "HELLO REPLY RESULT=I2P_ERROR\n";
	auto const serve = [&] {
		sam.async_accept(sam_conn, [&](error_code const& ec) {
			if (ec)
				return;
			++accepted;
			// the client's HELLO is a single short write
			sam_conn.async_read_some(
				boost::asio::buffer(buf), [&](error_code const& e, std::size_t) {
					if (e)
						return drain(e, 0);
					boost::asio::async_write(sam_conn, boost::asio::buffer(reply), drain);
				});
		});
	};
	serve();

	i2p_connection conn(ios);
	error_code open_ec;
	auto const open = [&] {
		conn.open("127.0.0.1",
			sam.local_endpoint().port(),
			i2p_session_options{},
			[&](error_code const& ec) { open_ec = ec; });
	};
	open();

	auto const r1 = std::make_shared<lookup_result>();
	conn.async_name_lookup("foo.i2p", record(r1));

	run_to_completion(ios);

	error_code const sam_error(i2p_error::i2p_error, i2p_category());
	TEST_EQUAL(open_ec, sam_error);
	TEST_EQUAL(accepted, 1);
	TEST_EQUAL(closed, 1);
	TEST_CHECK(!conn.is_open());
	TEST_CHECK(r1->called);
	TEST_EQUAL(r1->ec, sam_error);
	TEST_EQUAL(r1.use_count(), 1);

	auto const r2 = std::make_shared<lookup_result>();
	conn.async_name_lookup("bar.i2p", record(r2));
	run_to_completion(ios);
	TEST_CHECK(r2->called);
	TEST_EQUAL(r2->ec, error_code(errors::no_i2p_router));

	// the same SAM bridge is retried
	open_ec.clear();
	serve();
	open();
	run_to_completion(ios);
	TEST_EQUAL(accepted, 2);
	TEST_EQUAL(closed, 2);
	TEST_EQUAL(open_ec, sam_error);
}

TORRENT_TEST(closed_sam_socket_fails_name_lookups)
{
	io_context ios;

	// a SAM bridge that sets up the session, then drops the connection on the
	// first name lookup
	tcp::acceptor sam(ios, tcp::endpoint(make_address_v4("127.0.0.1"), 0), false);
	tcp::socket sam_conn(ios);
	std::array<char, 1024> buf;
	std::array<std::string, 3> const replies{{"HELLO REPLY RESULT=OK\n",
		"SESSION STATUS RESULT=OK\n",
		"NAMING REPLY RESULT=OK NAME=ME VALUE=local-dest\n"}};
	std::size_t next_reply = 0;
	std::string pending;
	std::function<void(error_code const&, std::size_t)> const serve = [&](error_code const& ec,
																		  std::size_t const len) {
		if (ec)
			return;
		pending.clear();
		for (char const c : span<char const>(buf.data(), int(len)))
		{
			if (c != '\n')
				continue;
			if (next_reply == replies.size())
			{
				error_code ignore;
				sam_conn.close(ignore);
				return;
			}
			pending += replies[next_reply++];
		}
		if (pending.empty())
		{
			sam_conn.async_read_some(boost::asio::buffer(buf), serve);
			return;
		}
		boost::asio::async_write(
			sam_conn, boost::asio::buffer(pending), [&](error_code const& e, std::size_t) {
				if (e)
					return serve(e, 0);
				sam_conn.async_read_some(boost::asio::buffer(buf), serve);
			});
	};
	sam.async_accept(sam_conn, [&](error_code const& ec) {
		if (ec)
			return;
		sam_conn.async_read_some(boost::asio::buffer(buf), serve);
	});

	i2p_connection conn(ios);
	error_code open_ec;
	conn.open(
		"127.0.0.1", sam.local_endpoint().port(), i2p_session_options{}, [&](error_code const& ec) {
			open_ec = ec;
		});

	auto const r1 = std::make_shared<lookup_result>();
	auto const r2 = std::make_shared<lookup_result>();
	conn.async_name_lookup("foo.i2p", record(r1));
	conn.async_name_lookup("bar.i2p", record(r2));

	run_to_completion(ios);

	TEST_EQUAL(next_reply, replies.size());
	TEST_CHECK(!open_ec);
	TEST_EQUAL(conn.local_endpoint(), "local-dest");
	TEST_CHECK(!conn.is_open());
	TEST_CHECK(r1->called);
	TEST_CHECK(r2->called);
	TEST_CHECK(r1->ec);
	TEST_EQUAL(r2->ec, r1->ec);
	TEST_EQUAL(r1.use_count(), 1);
	TEST_EQUAL(r2.use_count(), 1);

	auto const r3 = std::make_shared<lookup_result>();
	conn.async_name_lookup("baz.i2p", record(r3));
	run_to_completion(ios);
	TEST_CHECK(r3->called);
	TEST_EQUAL(r3->ec, error_code(errors::no_i2p_router));
	TEST_EQUAL(r3.use_count(), 1);
}

TORRENT_TEST(invalid_name_lookup_keeps_session)
{
	io_context ios;

	// a SAM bridge that sets up the session and answers one name lookup
	tcp::acceptor sam(ios, tcp::endpoint(make_address_v4("127.0.0.1"), 0), false);
	tcp::socket sam_conn(ios);
	std::array<char, 1024> buf;
	std::array<std::string, 4> const replies{{"HELLO REPLY RESULT=OK\n",
		"SESSION STATUS RESULT=OK\n",
		"NAMING REPLY RESULT=OK NAME=ME VALUE=local-dest\n",
		"NAMING REPLY RESULT=OK NAME=bar.i2p VALUE=bar-dest\n"}};
	std::size_t next_reply = 0;
	std::string pending;
	std::function<void(error_code const&, std::size_t)> const serve = [&](error_code const& ec,
																		  std::size_t const len) {
		if (ec)
			return;
		pending.clear();
		for (char const c : span<char const>(buf.data(), int(len)))
		{
			if (c == '\n' && next_reply < replies.size())
				pending += replies[next_reply++];
		}
		if (pending.empty())
		{
			sam_conn.async_read_some(boost::asio::buffer(buf), serve);
			return;
		}
		boost::asio::async_write(
			sam_conn, boost::asio::buffer(pending), [&](error_code const& e, std::size_t) {
				if (e)
					return serve(e, 0);
				sam_conn.async_read_some(boost::asio::buffer(buf), serve);
			});
	};
	sam.async_accept(sam_conn, [&](error_code const& ec) {
		if (ec)
			return;
		sam_conn.async_read_some(boost::asio::buffer(buf), serve);
	});

	i2p_connection conn(ios);
	error_code open_ec;
	conn.open(
		"127.0.0.1", sam.local_endpoint().port(), i2p_session_options{}, [&](error_code const& ec) {
			open_ec = ec;
		});

	// rejected without any I/O, the session must survive for later lookups
	std::string const long_name(2000, 'a');
	auto const r1 = std::make_shared<lookup_result>();
	auto const r2 = std::make_shared<lookup_result>();
	auto const r3 = std::make_shared<lookup_result>();
	conn.async_name_lookup(long_name.c_str(), record(r1));
	conn.async_name_lookup("a.i2p\nSTREAM ACCEPT ID=foo", record(r2));
	conn.async_name_lookup("bar.i2p", record(r3));

	run_until(ios, r3->called);

	error_code const invalid_name(i2p_error::invalid_key);
	TEST_EQUAL(next_reply, replies.size());
	TEST_CHECK(!open_ec);
	TEST_CHECK(conn.is_open());
	TEST_CHECK(r1->called);
	TEST_CHECK(r2->called);
	TEST_EQUAL(r1->ec, invalid_name);
	TEST_EQUAL(r2->ec, invalid_name);
	TEST_CHECK(!r3->ec);
	TEST_EQUAL(r1.use_count(), 1);
	TEST_EQUAL(r2.use_count(), 1);
	TEST_EQUAL(r3.use_count(), 1);

	error_code ignore;
	conn.close(ignore);
	sam_conn.close(ignore);
	sam.close(ignore);
	run_to_completion(ios);
}

TORRENT_TEST(unterminated_sam_reply_fails_open)
{
	io_context ios;

	// a SAM bridge whose HELLO reply never ends
	tcp::acceptor sam(ios, tcp::endpoint(make_address_v4("127.0.0.1"), 0), false);
	tcp::socket sam_conn(ios);
	std::array<char, 1024> buf;
	bool closed = false;
	std::function<void(error_code const&, std::size_t)> const drain = [&](error_code const& ec,
																		  std::size_t) {
		if (ec)
		{
			closed = true;
			error_code ignore;
			sam_conn.close(ignore);
			return;
		}
		sam_conn.async_read_some(boost::asio::buffer(buf), drain);
	};
	std::string const reply(100000, 'A');
	sam.async_accept(sam_conn, [&](error_code const& ec) {
		if (ec)
			return;
		// the client's HELLO is a single short write
		sam_conn.async_read_some(boost::asio::buffer(buf), [&](error_code const& e, std::size_t) {
			if (e)
				return drain(e, 0);
			boost::asio::async_write(sam_conn, boost::asio::buffer(reply), drain);
		});
	});

	i2p_connection conn(ios);
	error_code open_ec;
	conn.open(
		"127.0.0.1", sam.local_endpoint().port(), i2p_session_options{}, [&](error_code const& ec) {
			open_ec = ec;
		});

	auto const r1 = std::make_shared<lookup_result>();
	conn.async_name_lookup("foo.i2p", record(r1));

	run_to_completion(ios);

	error_code const parse_error(i2p_error::parse_failed, i2p_category());
	TEST_EQUAL(open_ec, parse_error);
	TEST_CHECK(closed);
	TEST_CHECK(!conn.is_open());
	TEST_CHECK(r1->called);
	TEST_EQUAL(r1->ec, parse_error);
	TEST_EQUAL(r1.use_count(), 1);
}

namespace {

// reads one line from the session, without the newline
std::string read_sam_line(tcp::socket& s)
{
	std::string ret;
	for (;;)
	{
		char c;
		error_code ec;
		boost::asio::read(s, boost::asio::buffer(&c, 1), ec);
		if (ec || c == '\n')
			return ret;
		ret += c;
	}
}

void write_sam_line(tcp::socket& s, std::string const& line)
{
	error_code ec;
	boost::asio::write(s, boost::asio::buffer(line), ec);
	TEST_CHECK(!ec);
}

bool starts_with(std::string const& s, char const* prefix)
{
	return s.compare(0, std::strlen(prefix), prefix) == 0;
}

// waits for the session to connect to the SAM bridge
bool accept_sam(io_context& ios, tcp::acceptor& sam, tcp::socket& s)
{
	bool accepted = false;
	sam.async_accept(s, [&](error_code const& ec) { accepted = !ec; });
	auto const deadline = std::chrono::steady_clock::now() + 10s;
	ios.restart();
	while (!accepted && ios.run_one_until(deadline))
	{}
	if (!accepted)
	{
		error_code ignore;
		sam.cancel(ignore);
		ios.restart();
		ios.poll();
	}
	return accepted;
}

void serve_sam_session(io_context& ios, tcp::acceptor& sam, tcp::socket& s)
{
	TEST_CHECK(accept_sam(ios, sam, s));
	if (!s.is_open())
		return;
	TEST_CHECK(starts_with(read_sam_line(s), "HELLO"));
	write_sam_line(s, "HELLO REPLY RESULT=OK VERSION=3.1\n");
	TEST_CHECK(starts_with(read_sam_line(s), "SESSION CREATE"));
	write_sam_line(s, "SESSION STATUS RESULT=OK\n");
	TEST_CHECK(starts_with(read_sam_line(s), "NAMING LOOKUP NAME=ME"));
	write_sam_line(s, "NAMING REPLY RESULT=OK NAME=ME VALUE=local-dest\n");
}

// returns whether the session asked to accept incoming connections
bool serve_sam_accept(io_context& ios, tcp::acceptor& sam, tcp::socket& s)
{
	if (!accept_sam(ios, sam, s))
		return false;
	TEST_CHECK(starts_with(read_sam_line(s), "HELLO"));
	write_sam_line(s, "HELLO REPLY RESULT=OK VERSION=3.1\n");
	return starts_with(read_sam_line(s), "STREAM ACCEPT");
}

} // anonymous namespace

// a bridge that drops each connection should be retried after 1s, then 2s
TORRENT_TEST(sam_reconnect_backoff)
{
	io_context ios;
	tcp::acceptor sam(ios, tcp::endpoint(make_address_v4("127.0.0.1"), 0), false);

	settings_pack pack = settings();
	pack.set_str(settings_pack::listen_interfaces, "127.0.0.1:0");
	pack.set_str(settings_pack::i2p_hostname, "127.0.0.1");
	pack.set_int(settings_pack::i2p_port, sam.local_endpoint().port());
	lt::session ses(pack);

	for (int i = 0; i < 2; ++i)
	{
		tcp::socket s(ios);
		TEST_CHECK(accept_sam(ios, sam, s));
	}

	auto const start = std::chrono::steady_clock::now();
	tcp::socket retry(ios);
	TEST_CHECK(accept_sam(ios, sam, retry));
	TEST_CHECK(std::chrono::steady_clock::now() - start >= 1900ms);
}

// when the SAM bridge goes away (e.g. the i2p router is restarted), the
// pending STREAM ACCEPT fails. Once the session is pointed at the bridge
// again, it must accept incoming connections on the new SAM session
TORRENT_TEST(accept_after_sam_bridge_restart)
{
	io_context ios;
	tcp::acceptor sam(ios, tcp::endpoint(make_address_v4("127.0.0.1"), 0), false);

	settings_pack pack = settings();
	pack.set_str(settings_pack::listen_interfaces, "127.0.0.1:0");
	pack.set_str(settings_pack::i2p_hostname, "127.0.0.1");
	pack.set_int(settings_pack::i2p_port, sam.local_endpoint().port());
	lt::session ses(pack);

	tcp::socket ctrl1(ios);
	tcp::socket accept1(ios);
	serve_sam_session(ios, sam, ctrl1);
	TEST_CHECK(serve_sam_accept(ios, sam, accept1));

	// the router goes away
	error_code ignore;
	accept1.close(ignore);
	ctrl1.close(ignore);
	auto const accept_failed = [](alert const* a) {
		auto const* la = alert_cast<listen_failed_alert>(a);
		return la && la->socket_type == socket_type_t::i2p && la->op == operation_t::sock_accept;
	};
	TEST_CHECK(wait_for_alert(ses, "ses", accept_failed, seconds(10)));

	// the router is back, the application reconnects the session
	settings_pack p;
	p.set_str(settings_pack::i2p_hostname, "");
	ses.apply_settings(p);
	p.set_str(settings_pack::i2p_hostname, "127.0.0.1");
	ses.apply_settings(p);

	tcp::socket ctrl2(ios);
	tcp::socket accept2(ios);
	serve_sam_session(ios, sam, ctrl2);
	TEST_CHECK(serve_sam_accept(ios, sam, accept2));
}

// the router restarts on the same port, without a settings change
TORRENT_TEST(reconnect_after_sam_bridge_restart)
{
	io_context ios;
	tcp::acceptor sam(ios, tcp::endpoint(make_address_v4("127.0.0.1"), 0), false);

	settings_pack pack = settings();
	pack.set_str(settings_pack::listen_interfaces, "127.0.0.1:0");
	pack.set_str(settings_pack::i2p_hostname, "127.0.0.1");
	pack.set_int(settings_pack::i2p_port, sam.local_endpoint().port());
	lt::session ses(pack);

	for (int i = 0; i < 2; ++i)
	{
		tcp::socket ctrl(ios);
		tcp::socket accept(ios);
		serve_sam_session(ios, sam, ctrl);
		if (!ctrl.is_open())
			return;
		TEST_CHECK(serve_sam_accept(ios, sam, accept));
		write_sam_line(accept, "STREAM STATUS RESULT=OK\n");
	}
}

// a remote peer controls the destination line of an incoming stream. A line
// that fails to parse must not tear down the SAM session
TORRENT_TEST(oversized_destination_keeps_sam_session)
{
	io_context ios;
	tcp::acceptor sam(ios, tcp::endpoint(make_address_v4("127.0.0.1"), 0), false);

	settings_pack pack = settings();
	pack.set_str(settings_pack::listen_interfaces, "127.0.0.1:0");
	pack.set_str(settings_pack::i2p_hostname, "127.0.0.1");
	pack.set_int(settings_pack::i2p_port, sam.local_endpoint().port());
	lt::session ses(pack);

	tcp::socket ctrl(ios);
	tcp::socket accept1(ios);
	serve_sam_session(ios, sam, ctrl);
	TEST_CHECK(serve_sam_accept(ios, sam, accept1));
	write_sam_line(accept1, "STREAM STATUS RESULT=OK\n");
	write_sam_line(accept1, std::string(aux::max_i2p_destination_len + 1024, 'a'));

	// the next connection to the bridge must be another STREAM ACCEPT on the
	// same session, not a new SESSION CREATE
	tcp::socket accept2(ios);
	TEST_CHECK(serve_sam_accept(ios, sam, accept2));
	TEST_CHECK(ctrl.is_open());
}

// the local endpoint of an incoming i2p connection is our end of the SAM
// bridge connection, which is not one of the outgoing interfaces
TORRENT_TEST(incoming_i2p_with_outgoing_interfaces)
{
	io_context ios;
	tcp::acceptor sam(ios, tcp::endpoint(make_address_v4("127.0.0.1"), 0), false);

	settings_pack pack = settings();
	pack.set_str(settings_pack::listen_interfaces, "127.0.0.2:0");
	pack.set_str(settings_pack::outgoing_interfaces, "127.0.0.2");
	pack.set_str(settings_pack::i2p_hostname, "127.0.0.1");
	pack.set_int(settings_pack::i2p_port, sam.local_endpoint().port());
	lt::session ses(pack);

	tcp::socket ctrl(ios);
	tcp::socket accept(ios);
	serve_sam_session(ios, sam, ctrl);
	TEST_CHECK(serve_sam_accept(ios, sam, accept));

	// incoming connections are rejected unless there's an active torrent
	add_torrent_params atp = ::create_torrent(nullptr, "temporary", 16 * 1024, 13, false);
	atp.save_path = ".";
	atp.flags &= ~(torrent_flags::paused | torrent_flags::auto_managed);
	ses.async_add_torrent(std::move(atp));
	TEST_CHECK(wait_for_alert(ses, torrent_checked_alert::alert_type, "ses"));

	write_sam_line(accept, "STREAM STATUS RESULT=OK\n");
	write_sam_line(accept, std::string(512, 'b') + "AAAA\n");

	bool blocked = false;
	TEST_CHECK(wait_for_alert(
		ses,
		"ses",
		[&](alert const* a) {
			if (auto const* pb = alert_cast<peer_blocked_alert>(a))
			{
				if (pb->reason == peer_blocked_alert::invalid_local_interface)
					blocked = true;
				return blocked;
			}
			auto const* ic = alert_cast<incoming_connection_alert>(a);
			return ic && ic->socket_type == socket_type_t::i2p;
		},
		seconds(10)));
	TEST_CHECK(!blocked);
}

// an incoming i2p connection says nothing about whether our listen port is
// reachable
TORRENT_TEST(incoming_i2p_not_has_incoming_connections)
{
	io_context ios;
	tcp::acceptor sam(ios, tcp::endpoint(make_address_v4("127.0.0.1"), 0), false);

	settings_pack pack = settings();
	pack.set_str(settings_pack::listen_interfaces, "127.0.0.1:0");
	pack.set_str(settings_pack::i2p_hostname, "127.0.0.1");
	pack.set_int(settings_pack::i2p_port, sam.local_endpoint().port());
	lt::session ses(pack);

	tcp::socket ctrl(ios);
	tcp::socket accept(ios);
	serve_sam_session(ios, sam, ctrl);
	TEST_CHECK(serve_sam_accept(ios, sam, accept));

	// incoming connections are rejected unless there's an active torrent
	add_torrent_params atp = ::create_torrent(nullptr, "temporary", 16 * 1024, 13, false);
	atp.save_path = ".";
	atp.flags &= ~(torrent_flags::paused | torrent_flags::auto_managed);
	ses.async_add_torrent(std::move(atp));
	TEST_CHECK(wait_for_alert(ses, torrent_checked_alert::alert_type, "ses"));

	write_sam_line(accept, "STREAM STATUS RESULT=OK\n");
	write_sam_line(accept, std::string(512, 'b') + "AAAA\n");

	TEST_CHECK(wait_for_alert(
		ses,
		"ses",
		[](alert const* a) {
			auto const* ic = alert_cast<incoming_connection_alert>(a);
			return ic && ic->socket_type == socket_type_t::i2p;
		},
		seconds(10)));

	ses.post_session_stats();
	alert const* a = wait_for_alert(ses, session_stats_alert::alert_type, "ses");
	TEST_CHECK(a != nullptr);
	if (a == nullptr)
		return;
	int const idx = find_metric_idx("net.has_incoming_connections");
	TEST_CHECK(idx >= 0);
	if (idx < 0)
		return;
	TEST_EQUAL(alert_cast<session_stats_alert>(a)->counters()[idx], 0);
}

TORRENT_TEST(outgoing_i2p_with_outgoing_interfaces)
{
	io_context ios;
	tcp::acceptor sam(ios, tcp::endpoint(make_address_v4("127.0.0.1"), 0), false);

	settings_pack pack = settings();
	pack.set_str(settings_pack::listen_interfaces, "127.0.0.2:0");
	pack.set_str(settings_pack::outgoing_interfaces, "127.0.0.2");
	pack.set_str(settings_pack::i2p_hostname, "127.0.0.1");
	pack.set_int(settings_pack::i2p_port, sam.local_endpoint().port());
	lt::session ses(pack);

	tcp::socket ctrl(ios);
	tcp::socket accept(ios);
	serve_sam_session(ios, sam, ctrl);
	TEST_CHECK(serve_sam_accept(ios, sam, accept));

	add_torrent_params atp = ::create_torrent(nullptr, "temporary", 16 * 1024, 13, false);
	atp.save_path = ".";
	atp.flags &= ~(torrent_flags::paused | torrent_flags::auto_managed);
	ses.async_add_torrent(std::move(atp));
	alert const* a = wait_for_alert(ses, torrent_checked_alert::alert_type, "ses");
	TEST_CHECK(a != nullptr);
	if (a == nullptr)
		return;
	torrent_handle const h = alert_cast<torrent_checked_alert>(a)->handle;

	std::string const dest = std::string(512, 'b') + "AAAA";
	h.connect_peer(i2p_destination_hash(dest));

	TEST_CHECK(starts_with(read_sam_line(ctrl), "NAMING LOOKUP NAME="));
	write_sam_line(ctrl, "NAMING REPLY RESULT=OK NAME=peer VALUE=" + dest + "\n");

	tcp::socket conn(ios);
	TEST_CHECK(accept_sam(ios, sam, conn));
	TEST_CHECK(starts_with(read_sam_line(conn), "HELLO"));
	write_sam_line(conn, "HELLO REPLY RESULT=OK VERSION=3.1\n");
	TEST_CHECK(starts_with(read_sam_line(conn), "STREAM CONNECT"));
	write_sam_line(conn, "STREAM STATUS RESULT=OK\n");

	// outgoing_interfaces must not be applied to the SAM socket. If it were,
	// the connection would be closed here instead of sending the handshake
	std::array<char, 1> buf{};
	error_code ec;
	boost::asio::read(conn, boost::asio::buffer(buf), ec);
	TEST_CHECK(!ec);
	// protocol identifier length of the plaintext BitTorrent handshake
	TEST_EQUAL(int(buf[0]), 19);
}
#else
TORRENT_TEST(dummy) {}
#endif
