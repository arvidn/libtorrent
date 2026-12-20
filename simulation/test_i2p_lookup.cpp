/*

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "test.hpp"
#include "sam_server.hpp"
#include "simulator/utils.hpp"
#include "libtorrent/i2p_stream.hpp"
#include "libtorrent/time.hpp"

#if TORRENT_USE_I2P

namespace {

using namespace lt;
using kind = i2p_connection::lookup_kind;

// Run the client and the SAM bridge on the same simulated clock. Record
// commands at the bridge so duplicate requests are visible on the wire.
template <typename Start>
std::vector<std::string> lookups(Start start)
{
	sim::default_config cfg;
	sim::simulation sim{cfg};
	sim::asio::io_context bridge(sim, make_address_v4("60.0.0.1"));
	sim::asio::io_context client(sim, make_address_v4("50.0.0.1"));
	sim::sam_server sam(bridge, 7656);
	sam.add_server_tunnel("a.i2p", {make_address_v4("3.0.0.1"), 8080});
	std::vector<std::string> names;
	sam.on_lookup([&](std::string_view name) {
		if (name != "ME")
			names.emplace_back(name);
	});

	i2p_connection conn(client);
	conn.open("60.0.0.1", 7656, i2p_session_options{}, [&](error_code const& ec) {
		TEST_CHECK(!ec);
		if (!ec)
			start(conn);
	});
	sim::timer timeout(sim, seconds(10), [&](error_code const&) {
		error_code ignore;
		conn.close(ignore);
		sam.stop();
	});
	sim.run();
	return names;
}

} // anonymous namespace

TORRENT_TEST(coalesce_sam_lookups)
{
	int successes = 0;
	int failures = 0;
	std::string result;
	auto const success = [&](error_code const& ec, char const* dest) {
		TEST_CHECK(!ec && dest != nullptr);
		if (!dest)
			return;
		if (successes == 0)
			result = dest;
		TEST_EQUAL(result, dest);
		++successes;
	};
	auto const failure = [&](error_code const& ec, char const* dest) {
		TEST_EQUAL(ec, error_code(i2p_error::key_not_found));
		TEST_CHECK(dest == nullptr);
		++failures;
	};
	auto const names = lookups([&](i2p_connection& conn) {
		conn.async_name_lookup("a.i2p", success);
		conn.async_name_lookup("b.i2p", failure);
		conn.async_name_lookup("a.i2p", success);
		conn.async_name_lookup("b.i2p", failure);
	});
	TEST_CHECK(names == std::vector<std::string>({"a.i2p", "b.i2p"}));
	TEST_EQUAL(successes, 2);
	TEST_EQUAL(failures, 2);
}

TORRENT_TEST(sam_lookup_reentrant_retry)
{
	int completed = 0;
	auto const done = [&](error_code const& ec, char const* dest) {
		TEST_CHECK(!ec && dest != nullptr);
		++completed;
	};
	auto const names = lookups([&](i2p_connection& conn) {
		conn.async_name_lookup("a.i2p", [&](error_code const& ec, char const* dest) {
			done(ec, dest);
			conn.async_name_lookup("a.i2p", done);
		});
		conn.async_name_lookup("a.i2p", done);
	});
	TEST_CHECK(names == std::vector<std::string>({"a.i2p", "a.i2p"}));
	TEST_EQUAL(completed, 3);
}

TORRENT_TEST(sam_tracker_priority)
{
	int completed = 0;
	auto const done = [&](error_code const& ec, char const*) {
		TEST_EQUAL(ec, error_code(i2p_error::key_not_found));
		++completed;
	};
	auto const names = lookups([&](i2p_connection& conn) {
		conn.async_name_lookup("active.i2p", done);
		conn.async_name_lookup("boundary.i2p", done);
		conn.async_name_lookup("first.i2p", done);
		conn.async_name_lookup("second.i2p", done);
		conn.async_name_lookup("shared.i2p", done);
		conn.async_name_lookup("shared.i2p", done, kind::tracker);
		// Promote the first peer too, then join an already-promoted name.
		conn.async_name_lookup("boundary.i2p", done, kind::tracker);
		conn.async_name_lookup("shared.i2p", done, kind::tracker);
		conn.async_name_lookup("tracker.i2p", done, kind::tracker);
	});
	TEST_CHECK(names
		== std::vector<std::string>({"active.i2p",
			"shared.i2p",
			"first.i2p",
			"boundary.i2p",
			"second.i2p",
			"tracker.i2p"}));
	TEST_EQUAL(completed, 9);
}

TORRENT_TEST(close_coalesced_sam_lookups)
{
	int aborted = 0;
	lookups([&](i2p_connection& conn) {
		auto const done = [&](error_code const& ec, char const* dest) {
			TEST_EQUAL(ec, error_code(boost::asio::error::operation_aborted));
			TEST_CHECK(dest == nullptr);
			++aborted;
		};
		for (int i = 0; i < 2; ++i)
		{
			conn.async_name_lookup("a.i2p", done);
			conn.async_name_lookup("b.i2p", done, kind::tracker);
			conn.async_name_lookup("c.i2p", done);
		}
		error_code ignore;
		conn.close(ignore);
	});
	TEST_EQUAL(aborted, 6);
}

#else
TORRENT_TEST(dummy) {}
#endif
