/*

Copyright (c) 2022, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/aux_/tracker_list.hpp"
#include "libtorrent/aux_/announce_entry.hpp"
#include "libtorrent/aux_/listen_socket_handle.hpp"
#include "libtorrent/announce_entry.hpp"
#include "test.hpp"

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

using namespace libtorrent::aux;

TORRENT_TEST(test_initial_state)
{
	tracker_list tl;
	TEST_EQUAL(tl.empty(), true);
	TEST_EQUAL(tl.size(), 0);
	TEST_CHECK(tl.begin() == tl.end());
	TEST_CHECK(tl.last_working() == nullptr);
	TEST_EQUAL(tl.last_working_url(), "");
}

TORRENT_TEST(test_duplicate_add)
{
	tracker_list tl;

	tl.add_tracker(announce_entry("http://example1.com/announce"));
	TEST_EQUAL(tl.size(), 1);
	tl.add_tracker(announce_entry("http://example2.com/announce"));
	TEST_EQUAL(tl.size(), 2);
	tl.add_tracker(announce_entry("http://example3.com/announce"));
	TEST_EQUAL(tl.size(), 3);

	// duplicate ignored
	tl.add_tracker(announce_entry("http://example1.com/announce"));
	TEST_EQUAL(tl.size(), 3);

	// we want the trackers to have been inserted in the most efficient order
	auto i = tl.begin();
	TEST_EQUAL(i->url, "http://example1.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://example2.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://example3.com/announce");
	++i;
	TEST_CHECK(i == tl.end());
}

TORRENT_TEST(test_add_sort_by_tier)
{
	tracker_list tl;
	announce_entry ae;

	ae.url = "http://example1.com/announce";
	ae.tier = 5;
	tl.add_tracker(ae);
	TEST_EQUAL(tl.size(), 1);

	ae.url = "http://example2.com/announce";
	ae.tier = 4;
	tl.add_tracker(ae);
	TEST_EQUAL(tl.size(), 2);

	ae.url = "http://example3.com/announce";
	ae.tier = 3;
	tl.add_tracker(ae);
	TEST_EQUAL(tl.size(), 3);

	ae.url = "http://example1.com/announce";
	ae.tier = 2;
	tl.add_tracker(ae);

	// duplicate ignored
	TEST_EQUAL(tl.size(), 3);

	// the trackers should be ordered by low tiers first
	auto i = tl.begin();
	TEST_EQUAL(i->url, "http://example3.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://example2.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://example1.com/announce");
	++i;
	TEST_CHECK(i == tl.end());
}

TORRENT_TEST(test_replace_duplicate)
{
	tracker_list tl;

	std::vector<lt::announce_entry> trackers;
	trackers.emplace_back("http://example1.com/announce");
	trackers.emplace_back("http://example2.com/announce");
	trackers.emplace_back("http://example3.com/announce");
	trackers.emplace_back("http://example1.com/announce");

	tl.replace(trackers);

	// duplicate ignored
	TEST_EQUAL(tl.size(), 3);

	// we want the trackers to have been inserted in the most efficient order
	auto i = tl.begin();
	TEST_EQUAL(i->url, "http://example1.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://example2.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://example3.com/announce");
	++i;
	TEST_CHECK(i == tl.end());
}

TORRENT_TEST(test_replace_sort_by_tier)
{
	tracker_list tl;

	std::vector<lt::announce_entry> trackers;
	trackers.emplace_back("http://example1.com/announce");
	trackers.back().tier = 5;
	trackers.emplace_back("http://example2.com/announce");
	trackers.back().tier = 4;
	trackers.emplace_back("http://example3.com/announce");
	trackers.back().tier = 3;
	trackers.emplace_back("http://example1.com/announce");
	trackers.back().tier = 1;

	tl.replace(trackers);

	// duplicate ignored
	TEST_EQUAL(tl.size(), 3);

	// the trackers should be ordered by low tiers first
	auto i = tl.begin();
	TEST_EQUAL(i->url, "http://example3.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://example2.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://example1.com/announce");
	++i;
	TEST_CHECK(i == tl.end());
}

TORRENT_TEST(test_prioritize_udp_different_host)
{
	tracker_list tl;

	std::vector<lt::announce_entry> trackers;
	trackers.emplace_back("http://example1.com/announce");
	trackers.emplace_back("http://example2.com/announce");
	trackers.emplace_back("http://example3.com/announce");
	trackers.emplace_back("udp://example4.com/announce");

	tl.replace(trackers);

	// duplicate ignored
	TEST_EQUAL(tl.size(), 4);

	// the trackers should be ordered by low tiers first
	auto i = tl.begin();
	TEST_EQUAL(i->url, "http://example1.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://example2.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://example3.com/announce");
	++i;
	TEST_EQUAL(i->url, "udp://example4.com/announce");
	++i;
	TEST_CHECK(i == tl.end());

	tl.prioritize_udp_trackers();

	// the hostname doesn't matter
	i = tl.begin();
	TEST_EQUAL(i->url, "udp://example4.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://example1.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://example2.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://example3.com/announce");
	++i;
	TEST_CHECK(i == tl.end());
}

TORRENT_TEST(test_prioritize_udp_mixed_case_scheme)
{
	tracker_list tl;

	std::vector<lt::announce_entry> trackers;
	trackers.emplace_back("http://example1.com/announce");
	trackers.emplace_back("UDP://example2.com/announce");
	trackers.emplace_back("Udp://example3.com/announce");

	tl.replace(trackers);
	tl.prioritize_udp_trackers();

	auto i = tl.begin();
	TEST_EQUAL(i->url, "udp://example2.com/announce");
	++i;
	TEST_EQUAL(i->url, "udp://example3.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://example1.com/announce");
	++i;
	TEST_CHECK(i == tl.end());
}

TORRENT_TEST(test_prioritize_udp)
{
	tracker_list tl;

	std::vector<lt::announce_entry> trackers;
	trackers.emplace_back("http://example1.com/announce");
	trackers.emplace_back("http://example2.com/announce");
	trackers.emplace_back("http://example3.com/announce");
	trackers.emplace_back("udp://example1.com/announce");

	tl.replace(trackers);

	// duplicate ignored
	TEST_EQUAL(tl.size(), 4);

	// the trackers should be ordered by low tiers first
	auto i = tl.begin();
	TEST_EQUAL(i->url, "http://example1.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://example2.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://example3.com/announce");
	++i;
	TEST_EQUAL(i->url, "udp://example1.com/announce");
	++i;
	TEST_CHECK(i == tl.end());

	tl.prioritize_udp_trackers();

	i = tl.begin();
	TEST_EQUAL(i->url, "udp://example1.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://example1.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://example2.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://example3.com/announce");
	++i;
	TEST_CHECK(i == tl.end());
}

TORRENT_TEST(test_prioritize_udp_tier)
{
	tracker_list tl;

	std::vector<lt::announce_entry> trackers;
	trackers.emplace_back("http://example1.com/announce");
	trackers.emplace_back("udp://example1.com/announce");
	trackers.back().tier = 2;

	tl.replace(trackers);

	// the trackers should be ordered by low tiers first
	auto i = tl.begin();
	TEST_EQUAL(i->url, "http://example1.com/announce");
	++i;
	TEST_EQUAL(i->url, "udp://example1.com/announce");
	++i;
	TEST_CHECK(i == tl.end());

	tl.prioritize_udp_trackers();

	// trackers are not re-ordered across tiers
	i = tl.begin();
	TEST_EQUAL(i->url, "http://example1.com/announce");
	TEST_EQUAL(i->tier, 0);
	++i;
	TEST_EQUAL(i->url, "udp://example1.com/announce");
	TEST_EQUAL(i->tier, 2);
	++i;
	TEST_CHECK(i == tl.end());
}

TORRENT_TEST(test_prioritize_udp_keeps_tier_order)
{
	tracker_list tl;

	std::vector<lt::announce_entry> trackers;
	trackers.emplace_back("http://example1.com/announce");
	trackers.emplace_back("udp://example1.com/announce");
	trackers.emplace_back("http://example2.com/announce");
	trackers.back().tier = 1;
	trackers.emplace_back("udp://example2.com/announce");
	trackers.back().tier = 2;

	tl.replace(trackers);
	tl.prioritize_udp_trackers();

	// within a tier, the udp tracker is moved first. The udp tracker in tier 2
	// stays behind the http tracker in tier 1, since every tracker in a tier
	// must be tried before moving on to the next one
	auto i = tl.begin();
	TEST_EQUAL(i->url, "udp://example1.com/announce");
	TEST_EQUAL(i->tier, 0);
	++i;
	TEST_EQUAL(i->url, "http://example1.com/announce");
	TEST_EQUAL(i->tier, 0);
	++i;
	TEST_EQUAL(i->url, "http://example2.com/announce");
	TEST_EQUAL(i->tier, 1);
	++i;
	TEST_EQUAL(i->url, "udp://example2.com/announce");
	TEST_EQUAL(i->tier, 2);
	++i;
	TEST_CHECK(i == tl.end());

	TEST_CHECK(std::is_sorted(tl.begin(),
		tl.end(),
		[](lt::aux::announce_entry const& lhs, lt::aux::announce_entry const& rhs) {
			return lhs.tier < rhs.tier;
		}));
}

namespace {

void check_order(tracker_list const& tl, std::vector<std::string> const& expected)
{
	std::vector<std::string> actual;
	for (auto const& ae : tl)
		actual.push_back(ae.url);
	TEST_CHECK(actual == expected);
	if (actual != expected)
	{
		for (auto const& u : actual)
			std::printf("  %s\n", u.c_str());
	}
}

} // anonymous namespace

TORRENT_TEST(test_prioritize_udp_adjacent)
{
	tracker_list tl;

	std::vector<lt::announce_entry> trackers;
	trackers.emplace_back("http://example1.com/announce");
	trackers.emplace_back("http://example2.com/announce");
	trackers.emplace_back("udp://example1.com/announce");
	trackers.emplace_back("udp://example2.com/announce");

	tl.replace(trackers);
	tl.prioritize_udp_trackers();

	// also the udp tracker immediately following one that was just moved
	check_order(tl,
		{"udp://example1.com/announce",
			"udp://example2.com/announce",
			"http://example1.com/announce",
			"http://example2.com/announce"});
}

TORRENT_TEST(test_prioritize_udp_adjacent_reverse)
{
	tracker_list tl;

	std::vector<lt::announce_entry> trackers;
	trackers.emplace_back("http://example1.com/announce");
	trackers.emplace_back("http://example2.com/announce");
	trackers.emplace_back("udp://example2.com/announce");
	trackers.emplace_back("udp://example1.com/announce");

	tl.replace(trackers);
	tl.prioritize_udp_trackers();

	// the relative order of udp and of http trackers is preserved
	check_order(tl,
		{"udp://example2.com/announce",
			"udp://example1.com/announce",
			"http://example1.com/announce",
			"http://example2.com/announce"});
}

TORRENT_TEST(test_prioritize_udp_multiple_same_host)
{
	tracker_list tl;

	std::vector<lt::announce_entry> trackers;
	trackers.emplace_back("http://example1.com/announce");
	trackers.emplace_back("udp://example1.com/announce");
	trackers.emplace_back("udp://example1.com:6969/announce");

	tl.replace(trackers);
	tl.prioritize_udp_trackers();

	check_order(tl,
		{"udp://example1.com/announce",
			"udp://example1.com:6969/announce",
			"http://example1.com/announce"});
}

TORRENT_TEST(test_prioritize_udp_same_host_multiple_tiers)
{
	tracker_list tl;

	std::vector<lt::announce_entry> trackers;
	trackers.emplace_back("http://example1.com/announce");
	trackers.emplace_back("http://example1.com:8080/announce");
	trackers.back().tier = 1;
	trackers.emplace_back("udp://example1.com/announce");
	trackers.back().tier = 1;
	trackers.emplace_back("http://example1.com:8081/announce");
	trackers.back().tier = 2;
	trackers.emplace_back("udp://example1.com:6969/announce");
	trackers.back().tier = 2;

	tl.replace(trackers);
	tl.prioritize_udp_trackers();

	// the udp trackers are only moved to the front of their own tier
	check_order(tl,
		{"http://example1.com/announce",
			"udp://example1.com/announce",
			"http://example1.com:8080/announce",
			"udp://example1.com:6969/announce",
			"http://example1.com:8081/announce"});

	auto i = tl.begin();
	TEST_EQUAL(i->tier, 0);
	++i;
	TEST_EQUAL(i->tier, 1);
	++i;
	TEST_EQUAL(i->tier, 1);
	++i;
	TEST_EQUAL(i->tier, 2);
	++i;
	TEST_EQUAL(i->tier, 2);
	++i;
	TEST_CHECK(i == tl.end());
}

TORRENT_TEST(test_replace_find_tracker)
{
	tracker_list tl;

	std::vector<lt::announce_entry> trackers;
	trackers.emplace_back("http://a.com/announce");
	trackers.emplace_back("http://b.com/announce");
	trackers.emplace_back("http://c.com/announce");
	tl.replace(trackers);

	TEST_EQUAL(tl.find_tracker("http://a.com/announce")->url, "http://a.com/announce");
	TEST_EQUAL(tl.find_tracker("http://b.com/announce")->url, "http://b.com/announce");
	TEST_EQUAL(tl.find_tracker("http://c.com/announce")->url, "http://c.com/announce");
	TEST_CHECK(tl.find_tracker("http://d.com/announce") == nullptr);
}

TORRENT_TEST(test_add_find_tracker)
{
	tracker_list tl;

	tl.add_tracker(announce_entry("http://a.com/announce"));
	tl.add_tracker(announce_entry("http://b.com/announce"));
	tl.add_tracker(announce_entry("http://c.com/announce"));

	TEST_EQUAL(tl.find_tracker("http://a.com/announce")->url, "http://a.com/announce");
	TEST_EQUAL(tl.find_tracker("http://b.com/announce")->url, "http://b.com/announce");
	TEST_EQUAL(tl.find_tracker("http://c.com/announce")->url, "http://c.com/announce");
	TEST_CHECK(tl.find_tracker("http://d.com/announce") == nullptr);
}

TORRENT_TEST(test_deprioritize_tracker)
{
	tracker_list tl;

	tl.add_tracker(announce_entry("http://a.com/announce"));
	tl.add_tracker(announce_entry("http://b.com/announce"));
	tl.add_tracker(announce_entry("http://c.com/announce"));

	auto i = tl.begin();
	TEST_EQUAL(i->url, "http://a.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://b.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://c.com/announce");
	++i;
	TEST_CHECK(i == tl.end());

	tl.deprioritize_tracker(tl.first());

	i = tl.begin();
	TEST_EQUAL(i->url, "http://b.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://c.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://a.com/announce");
	++i;
	TEST_CHECK(i == tl.end());

	tl.deprioritize_tracker(&*std::next(tl.begin()));

	i = tl.begin();
	TEST_EQUAL(i->url, "http://b.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://a.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://c.com/announce");
	++i;
	TEST_CHECK(i == tl.end());
}

TORRENT_TEST(test_deprioritize_tracker_tier)
{
	tracker_list tl;

	std::vector<lt::announce_entry> trackers;
	trackers.emplace_back("http://a.com/announce");
	trackers.back().tier = 1;
	trackers.emplace_back("http://b.com/announce");
	trackers.back().tier = 1;
	trackers.emplace_back("http://c.com/announce");
	tl.replace(trackers);

	auto i = tl.begin();
	TEST_EQUAL(i->url, "http://c.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://a.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://b.com/announce");
	++i;
	TEST_CHECK(i == tl.end());

	// the tracker won't move across the tier
	tl.deprioritize_tracker(tl.first());

	i = tl.begin();
	TEST_EQUAL(i->url, "http://c.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://a.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://b.com/announce");
	++i;
	TEST_CHECK(i == tl.end());

	tl.deprioritize_tracker(&*std::next(tl.begin()));

	i = tl.begin();
	TEST_EQUAL(i->url, "http://c.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://b.com/announce");
	++i;
	TEST_EQUAL(i->url, "http://a.com/announce");
	++i;
	TEST_CHECK(i == tl.end());
}

TORRENT_TEST(test_add_empty)
{
	tracker_list tl;

	tl.add_tracker(announce_entry(""));
	TEST_EQUAL(tl.size(), 0);
}

TORRENT_TEST(test_replace_empty)
{
	tracker_list tl;

	std::vector<lt::announce_entry> trackers;
	trackers.emplace_back("");
	tl.replace(trackers);
	TEST_EQUAL(tl.size(), 0);
}

TORRENT_TEST(test_last_working)
{
	tracker_list tl;
	tl.add_tracker(announce_entry("http://a.com/announce"));
	tl.add_tracker(announce_entry("http://b.com/announce"));
	tl.add_tracker(announce_entry("http://c.com/announce"));

	TEST_CHECK(tl.last_working() == nullptr);
	TEST_EQUAL(tl.last_working_url(), "");

	tl.record_working(tl.first());
	TEST_EQUAL(tl.last_working()->url, "http://a.com/announce");
	TEST_EQUAL(tl.last_working_url(), "http://a.com/announce");

	tl.record_working(&*std::next(tl.begin()));
	TEST_EQUAL(tl.last_working()->url, "http://b.com/announce");
	TEST_EQUAL(tl.last_working_url(), "http://b.com/announce");

	tl.record_working(&*std::next(std::next(tl.begin())));
	TEST_EQUAL(tl.last_working()->url, "http://c.com/announce");
	TEST_EQUAL(tl.last_working_url(), "http://c.com/announce");
}

TORRENT_TEST(complete_sent)
{
	tracker_list tl;
	tl.add_tracker(announce_entry("http://a.com/announce"));
	tl.add_tracker(announce_entry("http://b.com/announce"));
	tl.add_tracker(announce_entry("http://c.com/announce"));

	listen_socket_handle s;
	for (auto& ae : tl)
		ae.endpoints.emplace_back(s, false);

	for (auto const& ae : tl)
		for (auto const& aep : ae.endpoints)
			for (auto const& a : aep.info_hashes)
				TEST_EQUAL(a.complete_sent, false);

	tl.set_complete_sent();

	for (auto const& ae : tl)
		for (auto const& aep : ae.endpoints)
			for (auto const& a : aep.info_hashes)
				TEST_EQUAL(a.complete_sent, true);
}

TORRENT_TEST(normalize_url)
{
	tracker_list tl;
	tl.add_tracker(announce_entry("HTTP://User:PW@Tracker.COM:80/Announce?Key=V"));
	auto const* ae = tl.first();
	// only the scheme and hostname are case-insensitive
	TEST_EQUAL(ae->url, "http://User:PW@tracker.com:80/Announce?Key=V");
}

TORRENT_TEST(normalize_url_ipv6)
{
	tracker_list tl;
	tl.add_tracker(announce_entry("UDP://[2001:DB8::1]:6969/announce"));
	auto const* ae = tl.first();
	TEST_EQUAL(ae->url, "udp://[2001:db8::1]:6969/announce");
}

TORRENT_TEST(normalize_url_ipv6_zone_id)
{
	tracker_list tl;
	tl.add_tracker(announce_entry("UDP://[FE80::1%25EnP0s3]:6969/announce"));
	auto const* ae = tl.first();
	TEST_EQUAL(ae->url, "udp://[fe80::1%25EnP0s3]:6969/announce");
}

#if TORRENT_USE_I2P
TORRENT_TEST(i2p_case_insensitive)
{
	TEST_CHECK(announce_entry("http://tracker.I2P/announce").i2p);
	TEST_CHECK(announce_entry(lt::announce_entry("HTTP://Tracker.I2p/a")).i2p);
	TEST_CHECK(!announce_entry("http://tracker.com/x.I2P").i2p);
}
#endif

TORRENT_TEST(find_tracker_path_case_sensitive)
{
	tracker_list tl;
	tl.add_tracker(announce_entry("HTTP://Tracker.Com/announce"));
	TEST_CHECK(tl.find_tracker("http://tracker.com/announce") == tl.first());
	TEST_CHECK(tl.find_tracker("http://tracker.com/ANNOUNCE") == nullptr);
}

TORRENT_TEST(add_tracker_dedup_case)
{
	tracker_list tl;
	TEST_CHECK(tl.add_tracker(announce_entry("http://tracker.com/announce")));
	TEST_CHECK(!tl.add_tracker(announce_entry("HTTP://TRACKER.COM/announce")));
	TEST_EQUAL(tl.size(), 1);
}

TORRENT_TEST(replace_dedup_case)
{
	tracker_list tl;
	std::vector<lt::announce_entry> trackers;
	trackers.emplace_back("http://tracker.com/announce");
	trackers.emplace_back("http://TRACKER.com/announce");
	tl.replace(trackers);
	TEST_EQUAL(tl.size(), 1);
}

// TODO: reset
// TODO: completed
// TODO: dont_try_again
