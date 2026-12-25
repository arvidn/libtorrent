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

#include <array>
#include <chrono>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>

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

// our own destination must be valid for the session to open
std::string const local_dest = std::string(512, 'A') + "AAAA";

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
		"NAMING REPLY RESULT=OK NAME=ME VALUE=" + local_dest + "\n"}};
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
	TEST_EQUAL(conn.local_endpoint(), local_dest);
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
		"NAMING REPLY RESULT=OK NAME=ME VALUE=" + local_dest + "\n",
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
	TEST_CHECK(starts_with(read_sam_line(s), "HELLO"));
	write_sam_line(s, "HELLO REPLY RESULT=OK VERSION=3.1\n");
	TEST_CHECK(starts_with(read_sam_line(s), "SESSION CREATE"));
	write_sam_line(s, "SESSION STATUS RESULT=OK\n");
	TEST_CHECK(starts_with(read_sam_line(s), "NAMING LOOKUP NAME=ME"));
	write_sam_line(s, "NAMING REPLY RESULT=OK NAME=ME VALUE=" + local_dest + "\n");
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
	TEST_CHECK(wait_for_alert(ses, "ses", accept_failed, 10s));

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

namespace {

// a SAM bridge that answers each line it receives with the next reply in a
// script, and records the lines
struct scripted_sam
{
	explicit scripted_sam(io_context& ios)
		: m_acceptor(ios, tcp::endpoint(make_address_v4("127.0.0.1"), 0), false)
		, m_socket(ios)
	{}

	int port() const { return m_acceptor.local_endpoint().port(); }

	// serves one connection
	void serve(std::vector<std::string> replies)
	{
		error_code ignore;
		m_socket.close(ignore);
		m_replies = std::move(replies);
		m_next_reply = 0;
		m_acceptor.async_accept(m_socket, [this](error_code const& ec) {
			if (!ec)
				read();
		});
	}

	void close()
	{
		error_code ignore;
		m_socket.close(ignore);
		m_acceptor.close(ignore);
	}

	std::vector<std::string> lines;

private:
	void read()
	{
		m_socket.async_read_some(
			boost::asio::buffer(m_buf), [this](error_code const& ec, std::size_t const len) {
				if (ec)
					return;
				m_pending.clear();
				for (char const c : span<char const>(m_buf.data(), int(len)))
				{
					if (c != '\n')
					{
						m_line += c;
						continue;
					}
					lines.push_back(std::move(m_line));
					m_line.clear();
					if (m_next_reply < m_replies.size())
						m_pending += m_replies[m_next_reply++];
				}
				if (m_pending.empty())
					return read();
				boost::asio::async_write(m_socket,
					boost::asio::buffer(m_pending),
					[this](error_code const& e, std::size_t) {
						if (!e)
							read();
					});
			});
	}

	tcp::acceptor m_acceptor;
	tcp::socket m_socket;
	std::array<char, 1024> m_buf;
	std::vector<std::string> m_replies;
	std::size_t m_next_reply = 0;
	std::string m_line;
	std::string m_pending;
};

bool starts_with(std::string const& s, std::string const& prefix)
{
	return starts_with(s, prefix.c_str());
}

std::string const naming_reply_me = "NAMING REPLY RESULT=OK NAME=ME VALUE=" + local_dest + "\n";

}

// a SAM bridge supporting SAM 3.3 gets a MASTER session with a STREAM
// subsession, which is the one to use for streams
TORRENT_TEST(sam33_creates_master_session)
{
	io_context ios;
	scripted_sam sam(ios);
	sam.serve({"HELLO REPLY RESULT=OK VERSION=3.3\n",
		"SESSION STATUS RESULT=OK DESTINATION=foo\n",
		"SESSION STATUS RESULT=OK DESTINATION=foo\n",
		naming_reply_me});

	i2p_connection conn(ios);
	bool done = false;
	error_code open_ec;
	conn.open("127.0.0.1", sam.port(), i2p_session_options{}, [&](error_code const& ec) {
		open_ec = ec;
		done = true;
	});
	run_until(ios, done);

	TEST_CHECK(!open_ec);
	TEST_CHECK(conn.is_open());
	TEST_CHECK(conn.is_master_session());
	TEST_EQUAL(conn.local_endpoint(), local_dest);

	TEST_EQUAL(sam.lines.size(), 4);
	if (sam.lines.size() == 4)
	{
		TEST_EQUAL(sam.lines[0], "HELLO VERSION MIN=3.1 MAX=3.3");
		TEST_CHECK(starts_with(sam.lines[1], "SESSION CREATE STYLE=MASTER ID="));
		TEST_EQUAL(sam.lines[2], std::string("SESSION ADD STYLE=STREAM ID=") + conn.session_id());
		TEST_EQUAL(sam.lines[3], "NAMING LOOKUP NAME=ME");

		// the MASTER session and its subsession must have different IDs
		std::string const stream_id = conn.session_id();
		TEST_CHECK(!starts_with(sam.lines[1], "SESSION CREATE STYLE=MASTER ID=" + stream_id + " "));
	}

	error_code ignore;
	conn.close(ignore);
	TEST_CHECK(!conn.is_master_session());
	sam.close();
	run_to_completion(ios);
}

// a SAM bridge that doesn't support SAM 3.3 gets a plain STREAM session
TORRENT_TEST(sam31_creates_stream_session)
{
	for (char const* const hello : {"HELLO REPLY RESULT=OK VERSION=3.1\n",
			 "HELLO REPLY RESULT=OK VERSION=3.2\n",
			 "HELLO REPLY RESULT=OK\n",
			 "HELLO REPLY RESULT=OK VERSION=bogus\n"})
	{
		io_context ios;
		scripted_sam sam(ios);
		sam.serve({hello, "SESSION STATUS RESULT=OK DESTINATION=foo\n", naming_reply_me});

		i2p_connection conn(ios);
		bool done = false;
		error_code open_ec;
		conn.open("127.0.0.1", sam.port(), i2p_session_options{}, [&](error_code const& ec) {
			open_ec = ec;
			done = true;
		});
		run_until(ios, done);

		TEST_CHECK(!open_ec);
		TEST_CHECK(conn.is_open());
		TEST_CHECK(!conn.is_master_session());

		TEST_EQUAL(sam.lines.size(), 3);
		if (sam.lines.size() == 3)
		{
			TEST_CHECK(starts_with(sam.lines[1],
				std::string("SESSION CREATE STYLE=STREAM ID=") + conn.session_id() + " "));
			TEST_EQUAL(sam.lines[2], "NAMING LOOKUP NAME=ME");
		}

		error_code ignore;
		conn.close(ignore);
		sam.close();
		run_to_completion(ios);
	}
}
#else
TORRENT_TEST(dummy) {}
#endif
