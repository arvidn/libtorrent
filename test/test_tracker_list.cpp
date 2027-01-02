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
using namespace std::chrono_literals;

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

TORRENT_TEST(test_add_limit)
{
	tracker_list tl;
	for (std::size_t i = 0; i < tracker_list::max_trackers + 10; ++i)
	{
		bool const added =
			tl.add_tracker(announce_entry("http://example.com/announce?n=" + std::to_string(i)));
		TEST_EQUAL(added, i < tracker_list::max_trackers);
	}
	TEST_EQUAL(tl.size(), tracker_list::max_trackers);

	// a URL already in the list still merges its source
	announce_entry ae("http://example.com/announce?n=0");
	ae.source = lt::announce_entry::source_tex;
	TEST_CHECK(!tl.add_tracker(ae));
	TEST_CHECK(tl.begin()->source & lt::announce_entry::source_tex);
}

TORRENT_TEST(test_replace_limit)
{
	tracker_list tl;

	std::vector<lt::announce_entry> trackers;
	// duplicates must not count against the limit
	trackers.emplace_back("http://example.com/announce?n=0");
	for (std::size_t i = 0; i < tracker_list::max_trackers + 10; ++i)
		trackers.emplace_back("http://example.com/announce?n=" + std::to_string(i));

	tl.replace(trackers);
	TEST_EQUAL(tl.size(), tracker_list::max_trackers);

	// the first trackers are the ones kept
	TEST_CHECK(tl.find_tracker("http://example.com/announce?n="
				   + std::to_string(tracker_list::max_trackers - 1))
		!= nullptr);
	TEST_CHECK(tl.find_tracker(
				   "http://example.com/announce?n=" + std::to_string(tracker_list::max_trackers))
		== nullptr);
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

namespace {

lt::time_point32 const now = lt::time_point_cast<lt::seconds32>(lt::clock_type::now());

// a, b in tier 0 and c, d in tier 1, each with one endpoint
void four_trackers(tracker_list& tl)
{
	for (auto const* url : {"http://a.com/announce",
			 "http://b.com/announce",
			 "http://c.com/announce",
			 "http://d.com/announce"})
	{
		announce_entry ae(url);
		ae.tier = std::uint8_t(url[7] < 'c' ? 0 : 1);
		tl.add_tracker(ae);
	}
	std::vector<listen_socket_handle> const sockets(1);
	tl.refresh_endpoints(1, sockets, false);
}

announce_infohash& slot(tracker_list& tl, char const* url)
{
	return tl.find_tracker(url)->endpoints.front().info_hashes[lt::protocol_version::V1];
}


struct result
{
	std::string sent;
	lt::time_point32 deadline;
};

// mimics torrent::send_tracker_request(), and records the host of each
// tracker sent to
result run(tracker_list& tl,
	announce_flags_t const flags = announce_flags::v1,
	bool const send = true,
	std::string const& unsupported = "")
{
	result r;
	r.deadline = tl.select_announces(
		now,
		flags,
		[&](announce_entry const& ae) { return ae.url != unsupported; },
		[&](announce_slot const& s) {
			r.sent += s.tracker.url[7];
			if (!send)
				return;
			s.state.updating = true;
			s.state.next_announce = now;
			s.state.min_announce = now;
		});
	return r;
}

}

TORRENT_TEST(select_announces_default)
{
	tracker_list tl;
	four_trackers(tl);
	auto const r = run(tl);
	TEST_EQUAL(r.sent, "a");
	TEST_CHECK(r.deadline == lt::time_point32::max());
}

TORRENT_TEST(select_announces_dry_run)
{
	tracker_list tl;
	four_trackers(tl);
	auto const r = run(tl, announce_flags::v1, false);
	TEST_EQUAL(r.sent, "a");
	TEST_CHECK(r.deadline <= now);
}

TORRENT_TEST(select_announces_all_trackers)
{
	tracker_list tl;
	four_trackers(tl);
	TEST_EQUAL(run(tl, announce_flags::v1 | announce_flags::all_trackers).sent, "ab");
}

TORRENT_TEST(select_announces_all_tiers)
{
	tracker_list tl;
	four_trackers(tl);
	TEST_EQUAL(run(tl, announce_flags::v1 | announce_flags::all_tiers).sent, "ac");
}

TORRENT_TEST(select_announces_all_trackers_and_tiers)
{
	tracker_list tl;
	four_trackers(tl);
	TEST_EQUAL(
		run(tl, announce_flags::v1 | announce_flags::all_tiers | announce_flags::all_trackers).sent,
		"abcd");
}

TORRENT_TEST(select_announces_failing_tracker)
{
	tracker_list tl;
	four_trackers(tl);
	auto& a = slot(tl, "http://a.com/announce");
	a.fails = 1;
	a.next_announce = now + 60s;
	auto const r = run(tl);
	TEST_EQUAL(r.sent, "b");
	TEST_CHECK(r.deadline == now + 60s);
}

TORRENT_TEST(select_announces_failing_tier)
{
	tracker_list tl;
	four_trackers(tl);
	for (auto const* url : {"http://a.com/announce", "http://b.com/announce"})
	{
		auto& a = slot(tl, url);
		a.fails = 1;
		a.next_announce = now + 60s;
	}
	TEST_EQUAL(run(tl).sent, "c");
}

TORRENT_TEST(select_announces_failed_out)
{
	tracker_list tl;
	four_trackers(tl);
	tl.find_tracker("http://a.com/announce")->fail_limit = 1;
	auto& a = slot(tl, "http://a.com/announce");
	a.fails = 1;
	a.next_announce = now + 60s;
	auto const r = run(tl);
	TEST_EQUAL(r.sent, "b");
	TEST_CHECK(r.deadline == lt::time_point32::max());
}

TORRENT_TEST(select_announces_not_due)
{
	tracker_list tl;
	four_trackers(tl);
	auto& a = slot(tl, "http://a.com/announce");
	a.next_announce = now + 100s;
	a.min_announce = now + 30s;
	auto const r = run(tl);
	TEST_EQUAL(r.sent, "");
	TEST_CHECK(r.deadline == now + 100s);
}

TORRENT_TEST(select_announces_min_interval)
{
	tracker_list tl;
	four_trackers(tl);
	auto& a = slot(tl, "http://a.com/announce");
	a.next_announce = now;
	a.min_announce = now + 30s;
	auto const r = run(tl);
	TEST_EQUAL(r.sent, "");
	TEST_CHECK(r.deadline == now + 30s);
}

TORRENT_TEST(select_announces_seed_ignores_min_interval)
{
	tracker_list tl;
	four_trackers(tl);
	auto& a = slot(tl, "http://a.com/announce");
	a.next_announce = now;
	a.min_announce = now + 30s;
	TEST_EQUAL(run(tl, announce_flags::v1 | announce_flags::seed).sent, "a");
}

TORRENT_TEST(select_announces_updating)
{
	tracker_list tl;
	four_trackers(tl);
	slot(tl, "http://a.com/announce").updating = true;
	auto const r = run(tl);
	TEST_EQUAL(r.sent, "");
	TEST_CHECK(r.deadline == lt::time_point32::max());
}

TORRENT_TEST(select_announces_stopping)
{
	tracker_list tl;
	four_trackers(tl);
	slot(tl, "http://b.com/announce").start_sent = true;
	TEST_EQUAL(run(tl, announce_flags::v1 | announce_flags::stopping).sent, "b");
}

TORRENT_TEST(select_announces_unsupported)
{
	tracker_list tl;
	four_trackers(tl);
	TEST_EQUAL(run(tl, announce_flags::v1, true, "http://a.com/announce").sent, "b");
}

TORRENT_TEST(select_announces_disabled_endpoint)
{
	tracker_list tl;
	four_trackers(tl);
	tl.find_tracker("http://a.com/announce")->endpoints.front().enabled = false;
	TEST_EQUAL(run(tl).sent, "b");
}

TORRENT_TEST(select_announces_both_versions)
{
	tracker_list tl;
	four_trackers(tl);
	// v1 is failing on a, so that lane moves on to b while v2 still
	// announces to a
	auto& a = slot(tl, "http://a.com/announce");
	a.fails = 1;
	a.next_announce = now + 60s;
	TEST_EQUAL(run(tl, announce_flags::v1 | announce_flags::v2).sent, "ab");
}

TORRENT_TEST(refresh_endpoints)
{
	tracker_list tl;
	four_trackers(tl);
	TEST_CHECK(!tl.endpoints_stale(1));
	TEST_CHECK(tl.endpoints_stale(2));
	for (auto const& ae : tl)
		TEST_EQUAL(ae.endpoints.size(), 1);

	tl.find_tracker("http://a.com/announce")->endpoints.front().enabled = false;
	tl.add_tracker(announce_entry("http://e.com/announce"));
	TEST_CHECK(tl.endpoints_stale(1));

	std::vector<listen_socket_handle> const sockets(1);
	tl.refresh_endpoints(1, sockets, false);
	TEST_CHECK(!tl.endpoints_stale(1));
	TEST_EQUAL(tl.find_tracker("http://e.com/announce")->endpoints.size(), 1);
	// a was already refreshed against this version, so it's left alone
	TEST_CHECK(!tl.find_tracker("http://a.com/announce")->endpoints.front().enabled);

	tl.refresh_endpoints(2, sockets, false);
	TEST_CHECK(tl.find_tracker("http://a.com/announce")->endpoints.front().enabled);

	tl.refresh_endpoints(3, {}, false);
	for (auto const& ae : tl)
		TEST_EQUAL(ae.endpoints.size(), 0);
}

TORRENT_TEST(invalidate_endpoints)
{
	tracker_list tl;
	four_trackers(tl);
	tl.find_tracker("http://a.com/announce")->endpoints.front().enabled = false;
	TEST_CHECK(!tl.endpoints_stale(1));

	tl.invalidate_endpoints();
	TEST_CHECK(tl.endpoints_stale(1));

	// the same listen socket version rebuilds every tracker
	std::vector<listen_socket_handle> const sockets(1);
	tl.refresh_endpoints(1, sockets, false);
	TEST_CHECK(!tl.endpoints_stale(1));
	TEST_CHECK(tl.find_tracker("http://a.com/announce")->endpoints.front().enabled);
}

namespace {
bool scrape_max_is(
	tracker_list const& tl, int const complete, int const incomplete, int const downloaded)
{
	return tl.scrape_max() == scrape_counts{complete, incomplete, downloaded};
}
}

TORRENT_TEST(scrape_max_initial)
{
	tracker_list tl;
	four_trackers(tl);
	TEST_CHECK(scrape_max_is(tl, -1, -1, -1));
}

TORRENT_TEST(scrape_max_raise)
{
	tracker_list tl;
	four_trackers(tl);
	tl.set_scrape(slot(tl, "http://a.com/announce"), {10, 20, 30});
	TEST_CHECK(scrape_max_is(tl, 10, 20, 30));
	tl.set_scrape(slot(tl, "http://b.com/announce"), {5, 25, 30});
	TEST_CHECK(scrape_max_is(tl, 10, 25, 30));
	TEST_EQUAL(slot(tl, "http://b.com/announce").scrape_complete, 5);
}

TORRENT_TEST(scrape_max_unknown_fields_ignored)
{
	tracker_list tl;
	four_trackers(tl);
	auto& a = slot(tl, "http://a.com/announce");
	tl.set_scrape(a, {10, 20, 30});
	tl.set_scrape(a, {-1, 5, -1});
	TEST_EQUAL(a.scrape_complete, 10);
	TEST_EQUAL(a.scrape_downloaded, 30);
	TEST_CHECK(scrape_max_is(tl, 10, 5, 30));
}

TORRENT_TEST(scrape_max_holder_decreases)
{
	tracker_list tl;
	four_trackers(tl);
	tl.set_scrape(slot(tl, "http://a.com/announce"), {10, 20, 30});
	tl.set_scrape(slot(tl, "http://c.com/announce"), {7, 3, 1});
	tl.set_scrape(slot(tl, "http://a.com/announce"), {2, 1, 0});
	TEST_CHECK(scrape_max_is(tl, 7, 3, 1));
}

TORRENT_TEST(scrape_max_tie)
{
	tracker_list tl;
	four_trackers(tl);
	tl.set_scrape(slot(tl, "http://a.com/announce"), {10, 10, 10});
	tl.set_scrape(slot(tl, "http://b.com/announce"), {10, 10, 10});
	tl.set_scrape(slot(tl, "http://a.com/announce"), {1, 1, 1});
	TEST_CHECK(scrape_max_is(tl, 10, 10, 10));
}

TORRENT_TEST(scrape_max_replace)
{
	tracker_list tl;
	four_trackers(tl);
	tl.set_scrape(slot(tl, "http://a.com/announce"), {10, 20, 30});
	tl.replace({lt::announce_entry("http://a.com/announce")});
	TEST_CHECK(scrape_max_is(tl, -1, -1, -1));
}

TORRENT_TEST(scrape_max_endpoint_removed)
{
	tracker_list tl;
	four_trackers(tl);
	tl.set_scrape(slot(tl, "http://a.com/announce"), {10, 20, 30});
	std::vector<listen_socket_handle> const sockets(1);
	tl.refresh_endpoints(2, sockets, false);
	TEST_CHECK(scrape_max_is(tl, 10, 20, 30));
	tl.refresh_endpoints(3, {}, false);
	TEST_CHECK(scrape_max_is(tl, -1, -1, -1));
}

namespace {
announce_infohash& first_infohash(tracker_list& tl)
{
	return tl.begin()->endpoints.front().info_hashes[lt::protocol_version::V1];
}

void add_one_tracker(tracker_list& tl)
{
	tl.add_tracker(announce_entry("http://a.com/announce"));
	tl.begin()->endpoints.emplace_back(listen_socket_handle{}, false);
}
} // anonymous namespace

TORRENT_TEST(stop_announcing_idle)
{
	tracker_list tl;
	add_one_tracker(tl);
	auto& a = first_infohash(tl);
	a.start_sent = true;
	a.next_announce = now + 1800s;
	a.min_announce = now + 60s;
	tl.stop_announcing(now, true);
	TEST_CHECK(a.next_announce == now);
	TEST_CHECK(a.min_announce == now);
	TEST_CHECK(!a.take_pending_stop());
}

TORRENT_TEST(stop_announcing_in_flight_succeeds)
{
	tracker_list tl;
	add_one_tracker(tl);
	auto& a = first_infohash(tl);
	a.start_sent = true;
	a.updating = true;
	tl.stop_announcing(now, true);

	a.updating = false;
	TEST_CHECK(a.take_pending_stop());
	TEST_CHECK(!a.take_pending_stop());
}

TORRENT_TEST(stop_announcing_in_flight_fails)
{
	tracker_list tl;
	add_one_tracker(tl);
	auto& a = first_infohash(tl);
	a.start_sent = true;
	a.updating = true;
	tl.stop_announcing(now, true);

	a.failed(250);
	TEST_CHECK(a.take_pending_stop());
}

// if the in-flight event=started fails, the tracker doesn't know about us
TORRENT_TEST(stop_announcing_in_flight_never_started)
{
	tracker_list tl;
	add_one_tracker(tl);
	auto& a = first_infohash(tl);
	a.updating = true;
	tl.stop_announcing(now, true);

	a.failed(250);
	TEST_CHECK(!a.take_pending_stop());
}

TORRENT_TEST(stop_announcing_in_flight_stops_disabled)
{
	tracker_list tl;
	add_one_tracker(tl);
	auto& a = first_infohash(tl);
	a.start_sent = true;
	a.updating = true;
	tl.stop_announcing(now, false);

	a.updating = false;
	TEST_CHECK(!a.take_pending_stop());
}

TORRENT_TEST(stop_announcing_in_flight_then_reset)
{
	tracker_list tl;
	add_one_tracker(tl);
	auto& a = first_infohash(tl);
	a.start_sent = true;
	a.updating = true;
	tl.stop_announcing(now, true);
	tl.reset();

	// resuming starts a new tracker session, since the stats are reset
	TEST_CHECK(!a.start_sent);
	a.updating = false;
	TEST_CHECK(!a.take_pending_stop());
}

// the in-flight event=started completes after resuming
TORRENT_TEST(stop_announcing_in_flight_started_then_reset)
{
	tracker_list tl;
	add_one_tracker(tl);
	auto& a = first_infohash(tl);
	a.updating = true;
	tl.stop_announcing(now, true);
	tl.reset();

	a.updating = false;
	a.start_sent = true;
	TEST_CHECK(!a.take_pending_stop());
}

TORRENT_TEST(reset_without_pending_stop)
{
	tracker_list tl;
	add_one_tracker(tl);
	auto& a = first_infohash(tl);
	a.start_sent = true;
	tl.stop_announcing(now, true);
	tl.reset();
	TEST_CHECK(!a.start_sent);
}

TORRENT_TEST(stop_announcing_per_infohash)
{
	tracker_list tl;
	add_one_tracker(tl);
	auto& aep = tl.begin()->endpoints.front();
	auto& v1 = aep.info_hashes[lt::protocol_version::V1];
	auto& v2 = aep.info_hashes[lt::protocol_version::V2];
	v1.start_sent = true;
	v2.start_sent = true;
	v1.updating = true;
	tl.stop_announcing(now, true);

	TEST_CHECK(!v2.take_pending_stop());
	v1.updating = false;
	TEST_CHECK(v1.take_pending_stop());
}

// TODO: reset
// TODO: completed
// TODO: dont_try_again
