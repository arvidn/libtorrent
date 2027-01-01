/*

Copyright (c) 2026, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "test.hpp"

#if TORRENT_USE_I2P

#include "sam_server.hpp"
#include "settings.hpp"
#include "setup_transfer.hpp"
#include "simulator/utils.hpp"
#include "libtorrent/aux_/escape_string.hpp"
#include "libtorrent/i2p_stream.hpp"
#include "libtorrent/session.hpp"

#include <algorithm>
#include <deque>
#include <string>
#include <vector>

using namespace lt;

namespace {

char const* const bridge = "60.0.0.1";
std::string const local_dest = std::string(512, 'A') + "AAAA";
std::string const hello = "HELLO REPLY RESULT=OK VERSION=3.3\n";
std::string const hello31 = "HELLO REPLY RESULT=OK VERSION=3.1\n";
std::string const ok = "SESSION STATUS RESULT=OK ID=\"foo\" MESSAGE=\"ADD foo\"\n";
std::string const me = "NAMING REPLY RESULT=OK NAME=ME VALUE=" + local_dest + "\n";
std::string const lookup = "NAMING REPLY RESULT=OK NAME=foo.i2p VALUE=foo-dest\n";
std::string const refused = "SESSION STATUS RESULT=I2P_ERROR MESSAGE=\"Address already in use\"\n";

struct sam_test
{
	sim::default_config config;
	sim::simulation sim{config};
	io_context ios{sim, addr("50.0.0.1")};
	io_context sam_ios{sim, addr(bridge)};
	sim::sam_server sam{sam_ios, 7656};
	i2p_connection conn{ios};

	std::vector<std::string> lines;
	std::shared_ptr<sim::sam_connection> control;
	std::size_t fallback_at = 0;
	int opened = 0;
	std::deque<std::string> replies;

	sam_test()
	{
		sam.on_command([&](sim::sam_connection& c, std::string_view line) {
			if (fallback_at && control)
			{
				if (lines.size() == fallback_at)
				{
					TEST_CHECK(control.get() != &c);
					TEST_CHECK(!control->is_open());
				}
				else
					TEST_CHECK(control.get() == &c);
			}
			lines.emplace_back(line);
			control = c.shared_from_this();
			if (line.starts_with("PONG") || replies.empty())
				return true;
			auto reply = std::move(replies.front());
			replies.pop_front();
			if (reply.empty())
				c.close("no reply");
			else
				c.send(std::move(reply));
			return true;
		});
	}

	~sam_test()
	{
		error_code ignore;
		conn.close(ignore);
		TEST_CHECK(!conn.is_master_session());
		sam.stop();
		sim.run();
	}

	void open(std::deque<std::string> script = {hello, ok, ok, me})
	{
		replies = std::move(script);
		fallback_at = 0;
		opened = 0;
		conn.open(bridge, 7656, {}, [this](error_code const& ec) {
			TEST_CHECK(!ec);
			++opened;
		});
		sim.run();
		TEST_EQUAL(opened, 1);
		TEST_CHECK(conn.is_open());
		TEST_EQUAL(conn.local_endpoint(), local_dest);
	}

	void check_unknown() const
	{
		TEST_CHECK(!conn.is_master_session());
		TEST_CHECK(conn.local_endpoint().empty());
		TEST_CHECK(conn.local_destination_hash().is_all_zeros());
	}
};

}

TORRENT_TEST(sam33_creates_master_session)
{
	sam_test t;
	t.open();
	TEST_CHECK(t.conn.is_master_session());
	TEST_EQUAL(t.lines.size(), 4);
	if (t.lines.size() != 4)
		return;
	std::string const id = t.conn.session_id();
	TEST_EQUAL(t.lines[0], "HELLO VERSION MIN=3.1 MAX=3.3");
	TEST_CHECK(t.lines[1].starts_with("SESSION CREATE STYLE=MASTER ID=" + id + "-m "));
	TEST_EQUAL(t.lines[2], "SESSION ADD STYLE=STREAM ID=" + id);
	TEST_EQUAL(t.lines[3], "NAMING LOOKUP NAME=ME");
}

TORRENT_TEST(sam31_creates_stream_session)
{
	for (char const* version : {" VERSION=3.1", " VERSION=3.2", "", " VERSION=bogus"})
	{
		sam_test t;
		t.open({std::string("HELLO REPLY RESULT=OK") + version + "\n", ok, me});
		TEST_CHECK(!t.conn.is_master_session());
		TEST_EQUAL(t.lines.size(), 3);
		if (t.lines.size() != 3)
			continue;
		TEST_CHECK(t.lines[1].starts_with(
			std::string("SESSION CREATE STYLE=STREAM ID=") + t.conn.session_id() + " "));
		TEST_EQUAL(t.lines[2], "NAMING LOOKUP NAME=ME");
	}
}

TORRENT_TEST(stream_keeps_session_id)
{
	bool connected = false;
	sam_test t;
	t.open();
	std::string const id = t.conn.session_id();
	t.replies = {hello31, "STREAM STATUS RESULT=OK\n"};
	i2p_stream s(t.ios);
	s.set_proxy(bridge, 7656);
	s.set_command(i2p_stream::cmd_connect);
	s.set_destination(decode_i2p_destination(local_dest));
	s.set_session_id(t.conn.session_id());
	s.async_connect(tcp::endpoint(), [&](error_code const& ec) {
		TEST_CHECK(!ec);
		connected = true;
	});

	// replace the session before the stream sends its ID
	sim::sam_server other(t.sam_ios, 7657);
	other.on_command([](sim::sam_connection&, std::string_view) { return true; });
	t.conn.open(bridge, 7657, {}, [](error_code const&) {});
	TEST_CHECK(t.conn.session_id() != id);
	t.sim.run();
	TEST_CHECK(connected);
	TEST_EQUAL(t.lines.size(), 6);
	if (t.lines.size() == 6)
		TEST_CHECK(t.lines.back().starts_with("STREAM CONNECT ID=" + id + " DESTINATION="));
	error_code ignore;
	s.close(ignore);
	t.conn.close(ignore);
	other.stop();
	t.sim.run();
}

TORRENT_TEST(accept_ignores_ports)
{
	for (char const* ports : {"", " FROM_PORT=0 TO_PORT=0"})
	{
		bool done = false;
		sam_test t;
		t.replies = {hello31, "STREAM STATUS RESULT=OK\n" + local_dest + ports + "\n"};
		i2p_stream s(t.ios);
		s.set_proxy(bridge, 7656);
		s.set_command(i2p_stream::cmd_accept);
		s.set_session_id("foo");
		s.async_connect(tcp::endpoint(), [&](error_code const& ec) {
			TEST_CHECK(!ec);
			done = true;
		});
		t.sim.run();
		TEST_CHECK(done);
		TEST_EQUAL(t.lines.size(), 2);
		if (!t.lines.empty())
			TEST_EQUAL(t.lines[0], "HELLO VERSION MIN=3.1 MAX=3.1");
		TEST_CHECK(s.destination() == span<char const>(decode_i2p_destination(local_dest)));
		error_code ignore;
		s.close(ignore);
	}
}

// only an explicit RESULT=OK counts, even with quoted values
TORRENT_TEST(sam_reply_result)
{
	struct reply_t
	{
		char const* reply;
		i2p_error::i2p_error_code expected;
	};
	for (reply_t const& r : {
			 // this is what the Java SAM bridge replies to SESSION ADD
			 reply_t{"RESULT=OK ID=\"foo\" MESSAGE=\"ADD foo\"", i2p_error::no_error},
			 reply_t{"ID=\"foo\" RESULT=OK", i2p_error::no_error},
			 reply_t{"ID=\"foo\" MESSAGE=\"ADD foo\" RESULT=I2P_ERROR", i2p_error::i2p_error},
			 reply_t{"ID=\"foo\"", i2p_error::parse_failed},
			 reply_t{"MESSAGE=\"not RESULT=OK\"", i2p_error::parse_failed},
			 reply_t{"RESULT=", i2p_error::num_errors},
			 // the closing quote is missing
			 reply_t{"RESULT=\"OK", i2p_error::parse_failed},
			 reply_t{"RESULT=OK ID=\"foo", i2p_error::parse_failed},
		 })
	{
		int opened = 0;
		sam_test t;
		t.replies = {hello31, std::string("SESSION STATUS ") + r.reply + "\n", me};
		t.conn.open(bridge, 7656, {}, [&](error_code const& ec) {
			TEST_EQUAL(ec.value(), int(r.expected));
			++opened;
		});
		t.sim.run();
		TEST_EQUAL(opened, 1);
		TEST_EQUAL(t.conn.is_open(), r.expected == i2p_error::no_error);
	}
}

TORRENT_TEST(sam_ping)
{
	std::string dest;
	sam_test t;
	t.open();
	if (!t.control)
		return;
	t.control->send("PING 1234 5678\n");
	t.sim.run();
	t.control->send("PING\n");
	t.sim.run();
	TEST_CHECK(t.conn.is_open());

	// a PING may arrive on either side of a lookup reply
	t.replies = {"PING before\n" + lookup + "PING after\n"};
	t.conn.async_name_lookup("foo.i2p", [&](error_code const& ec, char const* d) {
		TEST_CHECK(!ec);
		if (d)
			dest = d;
	});
	t.sim.run();
	TEST_EQUAL(dest, "foo-dest");
	for (auto const line : {"PONG 1234 5678", "PONG", "PONG before", "PONG after"})
		TEST_EQUAL(std::count(t.lines.begin(), t.lines.end(), line), 1);
	TEST_CHECK(t.conn.is_open());
}

TORRENT_TEST(sam_ping_replies_not_read)
{
	sam_test t;
	t.open();
	if (!t.control)
		return;
	t.control->stop_reading();
	std::string pings;
	for (int i = 0; i < 64; ++i)
		pings += "PING " + std::string(1000, 'a') + "\n";
	t.control->send(std::move(pings));
	t.sim.run();
	TEST_CHECK(!t.conn.is_open());
}

TORRENT_TEST(sam_session_ends_while_idle)
{
	for (char const* line : {"",
			 "SESSION STATUS RESULT=I2P_ERROR MESSAGE=\"PONG timeout\"\n",
			 "SESSION STATUS RESULT=OK\n",
			 "bogus\n"})
	{
		sam_test t;
		t.open();
		if (!t.control)
			continue;
		if (*line)
			t.control->send(line);
		else
			t.control->close("session ended");
		t.sim.run();
		TEST_CHECK(!t.conn.is_open());
		t.check_unknown();
		t.open();
	}
}

TORRENT_TEST(sam_master_session_fallback)
{
	for (auto replies : {std::deque<std::string>{hello, refused},
			 {hello, ""},
			 {hello, ok, refused},
			 {hello, ok, "SESSION STATUS RESULT=DUPLICATED_ID\n"},
			 {hello, ok, ""}})
	{
		int opened = 0;
		std::string dest;
		sam_test t;
		auto const n = replies.size();
		t.fallback_at = n;
		t.replies = std::move(replies);
		t.replies.insert(t.replies.end(), {hello31, ok, me, lookup});
		i2p_session_options options;
		options.m_inbound_quantity = 7;
		t.conn.open(bridge, 7656, options, [&](error_code const& ec) {
			TEST_CHECK(!ec);
			++opened;
		});
		t.conn.async_name_lookup("foo.i2p", [&](error_code const& ec, char const* d) {
			TEST_CHECK(!ec);
			if (d)
				dest = d;
		});
		t.sim.run();
		TEST_EQUAL(dest, "foo-dest");
		TEST_EQUAL(opened, 1);
		TEST_CHECK(t.conn.is_open());
		TEST_CHECK(!t.conn.is_master_session());
		TEST_EQUAL(t.lines.size(), n + 4);
		if (t.lines.size() != n + 4)
			continue;
		TEST_EQUAL(t.lines[n], "HELLO VERSION MIN=3.1 MAX=3.1");
		auto const& create = t.lines[n + 1];
		TEST_CHECK(create.starts_with(
			std::string("SESSION CREATE STYLE=STREAM ID=") + t.conn.session_id() + " "));
		TEST_CHECK(create.find(" inbound.quantity=7 ") != std::string::npos);
		// the bridge may still be using the ID of the failed session
		TEST_CHECK(t.lines[1].find(t.conn.session_id()) == std::string::npos);

		t.control->close("session ended");
		t.sim.run();
		TEST_CHECK(!t.conn.is_open());
		t.open();
		TEST_CHECK(t.conn.is_master_session());
	}
}

TORRENT_TEST(sam_master_session_fallback_is_bounded)
{
	for (auto const& replies : {std::deque<std::string>{hello, refused, hello31, refused},
			 {hello31, refused},
			 {"HELLO REPLY RESULT=I2P_ERROR\n"},
			 {""},
			 {hello}})
	{
		int opened = 0;
		error_code result;
		sam_test t;
		t.replies = replies;
		if (replies.size() == 4)
			t.fallback_at = 2;
		t.conn.open(bridge, 7656, {}, [&](error_code const& ec) {
			result = ec;
			++opened;
		});
		t.sim.run();
		if (replies.size() == 1 && replies.front() == hello)
		{
			// close while the MASTER creation is outstanding
			TEST_EQUAL(opened, 0);
			error_code ignore;
			t.conn.close(ignore);
			t.sim.run();
			TEST_EQUAL(result, error_code(boost::asio::error::operation_aborted));
			TEST_EQUAL(t.lines.size(), 2);
		}
		else
			TEST_EQUAL(t.lines.size(), replies.size());
		TEST_CHECK(result);
		TEST_EQUAL(opened, 1);
		TEST_CHECK(!t.conn.is_open());
	}
}

TORRENT_TEST(sam_session_replaced)
{
	bool done = false;
	sam_test t;
	t.open();
	TEST_CHECK(t.conn.is_master_session());
	sim::sam_server other(t.sam_ios, 7657);
	other.on_command([&](sim::sam_connection& c, std::string_view line) {
		t.check_unknown();
		if (line != "NAMING LOOKUP NAME=ME")
			return false;
		c.send("NAMING REPLY RESULT=KEY_NOT_FOUND NAME=ME\n");
		return true;
	});
	t.conn.open(bridge, 7657, {}, [&](error_code const& ec) {
		TEST_EQUAL(ec, error_code(i2p_error::key_not_found));
		done = true;
	});
	t.check_unknown();
	t.sim.run();
	TEST_CHECK(done);
	t.check_unknown();
	TEST_CHECK(!t.conn.is_open());
	other.stop();
	t.open();
	TEST_CHECK(t.conn.is_master_session());
	error_code ignore;
	t.conn.close(ignore);
	t.check_unknown();
}

namespace {

enum class accept_error
{
	oversized_destination,
	invalid_id,
	disconnected,
	aborted,
	session_replaced
};

void test_accept(accept_error const error)
{
	struct sam_config : sim::default_config
	{
		sim::chrono::high_resolution_clock::duration hostname_lookup(address const& requestor,
			std::string hostname,
			std::vector<address>& result,
			error_code& ec) override
		{
			if (hostname != "sam.test")
				return default_config::hostname_lookup(requestor, hostname, result, ec);
			// cancel the first accept while the control socket is still open
			if (++lookups == 2)
				ec = boost::asio::error::operation_aborted;
			else
				result.push_back(addr(bridge));
			return milliseconds(1);
		}
		int lookups = 0;
	} config;
	sim::simulation sim{config};
	io_context ios{sim, addr("50.0.0.1")};
	io_context sam_ios{sim, addr(bridge)};
	sim::sam_server sam(sam_ios, 7656, {.keep_accepts = true});
	std::shared_ptr<sim::sam_connection> first;
	std::string accept;
	int accepts = 0;
	int sessions = 0;
	sam.on_command([&](sim::sam_connection& c, std::string_view line) {
		if (line.starts_with("SESSION CREATE"))
			++sessions;
		if (!line.starts_with("STREAM ACCEPT"))
			return false;
		++accepts;
		if (accepts == 1)
		{
			first = c.shared_from_this();
			accept = line;
			switch (error)
			{
				case accept_error::oversized_destination:
					c.send("STREAM STATUS RESULT=OK\n"
						+ std::string(i2p_stream::max_line_length, 'a'));
					break;
				case accept_error::invalid_id:
					c.send("STREAM STATUS RESULT=INVALID_ID\n");
					break;
				case accept_error::disconnected:
					c.close("bridge disconnected");
					break;
				case accept_error::aborted:
				case accept_error::session_replaced:
					return false;
			}
			return true;
		}
		if (accepts == 2)
		{
			TEST_CHECK(!first->is_open());
			TEST_EQUAL(line == accept, error == accept_error::oversized_destination);
			c.send("STREAM STATUS RESULT=OK\n" + local_dest + "\n");
			return true;
		}
		return false;
	});

	if (error == accept_error::session_replaced)
	{
		sam.on_session([&](address const& client) {
			// the bridge leaves the first accept pending indefinitely
			if (accepts == 1)
				sam.close_session(client);
		});
	}

	session_proxy zombie;
	settings_pack pack = settings();
	pack.set_str(settings_pack::listen_interfaces, "50.0.0.1:6881");
	pack.set_str(settings_pack::i2p_hostname, error == accept_error::aborted ? "sam.test" : bridge);
	pack.set_int(settings_pack::i2p_port, 7656);
	auto ses = std::make_unique<lt::session>(pack, ios);
	sim::timer timeout(sim, seconds(15), [&](error_code const&) {
		zombie = ses->abort();
		ses.reset();
		sam.stop();
	});
	sim.run();
	TEST_EQUAL(sessions, error == accept_error::oversized_destination ? 1 : 2);
	TEST_EQUAL(accepts, error == accept_error::aborted ? 1 : 3);
}

}

TORRENT_TEST(accept_left_open_by_sam_bridge) { test_accept(accept_error::session_replaced); }

TORRENT_TEST(oversized_destination_keeps_sam_session)
{
	test_accept(accept_error::oversized_destination);
}

TORRENT_TEST(invalid_id_reopens_sam_session) { test_accept(accept_error::invalid_id); }

TORRENT_TEST(aborted_accept_reopens_sam_session) { test_accept(accept_error::aborted); }

TORRENT_TEST(disconnected_accept_reopens_sam_session) { test_accept(accept_error::disconnected); }

#else
TORRENT_TEST(dummy) {}
#endif
