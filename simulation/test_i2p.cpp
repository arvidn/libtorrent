/*

Copyright (c) 2026, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "test.hpp"

#include "libtorrent/config.hpp"

#if TORRENT_USE_I2P

#include "sam_server.hpp"
#include "simulator/simulator.hpp"
#include "simulator/utils.hpp"
#include "libtorrent/address.hpp"
#include "libtorrent/error_code.hpp"
#include "libtorrent/i2p_stream.hpp"
#include "libtorrent/time.hpp"

#include <functional>
#include <memory>
#include <string>
#include <vector>

using namespace lt;

namespace {

struct lookup_result
{
	bool called = false;
	error_code ec;
};

// an i2p_connection and the SAM bridge it's connected to. "tracker.i2p"
// resolves, "broken.i2p" fails to and no other name is known
struct name_lookup_test
{
	name_lookup_test()
		: sam(sam_ios, 7656)
		, conn(ios)
	{
		sam.add_server_tunnel(
			"tracker.i2p", sim::asio::ip::tcp::endpoint(make_address_v4("3.0.0.1"), 8080));
		sam.fail_name_lookup("broken.i2p");
	}

	// runs f this long into the test
	void at(lt::time_duration const t, std::function<void()> f)
	{
		m_timers.push_back(std::make_unique<sim::timer>(
			sim, t, [f = std::move(f)](boost::system::error_code const&) { f(); }));
	}

	void open()
	{
		conn.open("60.0.0.1", 7656, i2p_session_options{}, [this](error_code const& ec) {
			TEST_CHECK(!ec);
			++opened;
		});
	}

	std::shared_ptr<lookup_result> lookup(char const* name)
	{
		auto r = std::make_shared<lookup_result>();
		conn.async_name_lookup(name, [r](error_code const& ec, char const*) {
			r->called = true;
			r->ec = ec;
		});
		// the handler is never called from within the lookup
		TEST_CHECK(!r->called);
		return r;
	}

	void run_until(lt::time_duration const t)
	{
		at(t, [this] {
			error_code ignore;
			conn.close(ignore);
			sam.stop();
		});
		sim.run();
	}

	sim::default_config network_cfg;
	sim::simulation sim{network_cfg};
	sim::asio::io_context sam_ios{sim, make_address_v4("60.0.0.1")};
	sim::asio::io_context ios{sim, make_address_v4("50.0.0.1")};
	sim::sam_server sam;
	i2p_connection conn;
	int opened = 0;

private:
	std::vector<std::unique_ptr<sim::timer>> m_timers;
};

error_code const not_found(i2p_error::key_not_found);
error_code const lookup_failed(i2p_error::i2p_error);

}

// all name lookups share the SAM control socket. The answer to one is kept,
// for other lookups of the same name
TORRENT_TEST(name_lookups_are_cached)
{
	name_lookup_test t;
	std::vector<std::shared_ptr<lookup_result>> found;
	std::vector<std::shared_ptr<lookup_result>> missing;

	// the lookups queued up behind the first one are answered by it
	t.open();
	for (int i = 0; i < 3; ++i)
	{
		found.push_back(t.lookup("tracker.i2p"));
		missing.push_back(t.lookup("missing.i2p"));
	}

	// and so are later ones, without asking the SAM bridge
	t.at(seconds(10), [&] {
		TEST_EQUAL(t.opened, 1);
		TEST_EQUAL(t.sam.name_lookups("tracker.i2p"), 1);
		TEST_EQUAL(t.sam.name_lookups("missing.i2p"), 1);
		found.push_back(t.lookup("tracker.i2p"));
		missing.push_back(t.lookup("missing.i2p"));
	});

	t.run_until(seconds(20));

	TEST_EQUAL(int(found.size()), 4);
	for (auto const& r : found)
	{
		TEST_CHECK(r->called);
		TEST_CHECK(!r->ec);
	}
	for (auto const& r : missing)
	{
		TEST_CHECK(r->called);
		TEST_EQUAL(r->ec, not_found);
	}
	TEST_EQUAL(t.sam.name_lookups("tracker.i2p"), 1);
	TEST_EQUAL(t.sam.name_lookups("missing.i2p"), 1);
}

// any failure to resolve a name is remembered, not just the name not being
// found. Asking again is unlikely to go any better
TORRENT_TEST(failed_name_lookups_are_cached)
{
	name_lookup_test t;
	std::vector<std::shared_ptr<lookup_result>> results;

	t.open();
	results.push_back(t.lookup("broken.i2p"));
	t.at(seconds(10), [&] {
		// the SAM session survives the failure
		TEST_CHECK(t.conn.is_open());
		results.push_back(t.lookup("broken.i2p"));
	});
	t.run_until(seconds(20));

	for (auto const& r : results)
	{
		TEST_CHECK(r->called);
		TEST_EQUAL(r->ec, lookup_failed);
	}
	TEST_EQUAL(t.sam.name_lookups("broken.i2p"), 1);
}

// a name that failed to resolve may do so later, it's asked for again sooner
// than one that resolved
TORRENT_TEST(cached_name_lookups_expire)
{
	name_lookup_test t;
	std::vector<std::shared_ptr<lookup_result>> results;
	auto const lookup_all = [&] {
		results.push_back(t.lookup("tracker.i2p"));
		results.push_back(t.lookup("missing.i2p"));
		results.push_back(t.lookup("broken.i2p"));
	};
	auto const expect = [&](int const found, int const failed) {
		TEST_EQUAL(t.sam.name_lookups("tracker.i2p"), found);
		TEST_EQUAL(t.sam.name_lookups("missing.i2p"), failed);
		TEST_EQUAL(t.sam.name_lookups("broken.i2p"), failed);
	};

	t.open();
	lookup_all();
	t.at(minutes(4), [&] {
		expect(1, 1);
		lookup_all();
	});
	t.at(minutes(6), [&] {
		expect(1, 1);
		lookup_all();
	});
	t.at(minutes(59), [&] {
		// the failures were looked up again at 6 minutes, and have expired
		// since
		expect(1, 2);
		results.push_back(t.lookup("tracker.i2p"));
	});
	t.at(minutes(61), [&] {
		expect(1, 2);
		results.push_back(t.lookup("tracker.i2p"));
	});
	t.run_until(minutes(62));

	expect(2, 2);
	for (auto const& r : results)
		TEST_CHECK(r->called);
}

// the answers belong to the SAM session. The next one may be able to reach a
// destination this one couldn't
TORRENT_TEST(new_sam_session_forgets_name_lookups)
{
	name_lookup_test t;
	std::shared_ptr<lookup_result> before;
	std::shared_ptr<lookup_result> after;

	t.open();
	before = t.lookup("missing.i2p");
	t.at(seconds(10), [&] {
		TEST_CHECK(before->called);
		TEST_EQUAL(before->ec, not_found);

		t.sam.add_server_tunnel(
			"missing.i2p", sim::asio::ip::tcp::endpoint(make_address_v4("3.0.0.2"), 8080));
		error_code ignore;
		t.conn.close(ignore);
		t.open();
		after = t.lookup("missing.i2p");
	});
	t.run_until(seconds(20));

	TEST_EQUAL(t.opened, 2);
	TEST_CHECK(after && after->called);
	TEST_CHECK(after && !after->ec);
	TEST_EQUAL(t.sam.name_lookups("missing.i2p"), 2);
}

#else
TORRENT_TEST(dummy) {}
#endif
