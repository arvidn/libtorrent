/*

Copyright (c) 2005-2008, 2013, 2015-2017, 2019-2021, Arvid Norberg
Copyright (c) 2016-2018, 2021, Alden Torres
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/ip_filter.hpp"
#include "setup_transfer.hpp" // for addr()
#include <utility>

#include "test.hpp"
#include "settings.hpp"
#include "libtorrent/aux_/socket_io.hpp"
#include "libtorrent/session.hpp"
#include "libtorrent/session_params.hpp"

using namespace lt;

template <class T>
void test_rules_invariant(std::vector<ip_range<T>> const& r, ip_filter const& f)
{
	TEST_CHECK(!r.empty());
	if (r.empty()) return;

	if (sizeof(r.front().first) == sizeof(address_v4))
	{
		TEST_CHECK(r.front().first == addr("0.0.0.0"));
		TEST_CHECK(r.back().last == addr("255.255.255.255"));
	}
	else
	{
		TEST_CHECK(r.front().first == addr("::0"));
		TEST_CHECK(r.back().last == addr("ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"));
	}

	for (auto i(r.begin()), j(std::next(r.begin()))
		, end(r.end()); j != end; ++j, ++i)
	{
		TEST_EQUAL(f.access(i->last), i->flags);
		TEST_EQUAL(f.access(j->first), j->flags);
		TEST_CHECK(aux::plus_one(i->last.to_bytes()) == j->first.to_bytes());
	}
}

TORRENT_TEST(session_get_ip_filter)
{
	session ses(settings());
	ip_filter const& ipf = ses.get_ip_filter();
	TEST_EQUAL(std::get<0>(ipf.export_filter()).size(), 1);
}

std::vector<ip_range<address_v4>> const expected1 =
{
	{addr4("0.0.0.0"), addr4("0.255.255.255"), 0}
	, {addr4("1.0.0.0"), addr4("3.0.0.0"), ip_filter::blocked}
	, {addr4("3.0.0.1"), addr4("255.255.255.255"), 0}
};

// test joining of ranges at the end
TORRENT_TEST(joining_ranges_at_end)
{
	ip_filter f;
	f.add_rule(addr("1.0.0.0"), addr("2.0.0.0"), ip_filter::blocked);
	f.add_rule(addr("2.0.0.1"), addr("3.0.0.0"), ip_filter::blocked);

	auto const range = std::get<0>(f.export_filter());
	test_rules_invariant(range, f);

	TEST_CHECK(range == expected1);
}

// test joining of ranges at the start
TORRENT_TEST(joining_ranges_at_start)
{
	ip_filter f;
	f.add_rule(addr("2.0.0.1"), addr("3.0.0.0"), ip_filter::blocked);
	f.add_rule(addr("1.0.0.0"), addr("2.0.0.0"), ip_filter::blocked);

	auto const range = std::get<0>(f.export_filter());
	test_rules_invariant(range, f);

	TEST_CHECK(range == expected1);
}

// test joining of overlapping ranges at the start
TORRENT_TEST(joining_overlapping_ranges_at_start)
{
	ip_filter f;
	f.add_rule(addr("2.0.0.1"), addr("3.0.0.0"), ip_filter::blocked);
	f.add_rule(addr("1.0.0.0"), addr("2.4.0.0"), ip_filter::blocked);

	auto const range = std::get<0>(f.export_filter());
	test_rules_invariant(range, f);

	TEST_CHECK(range == expected1);
}

// test joining of overlapping ranges at the end
TORRENT_TEST(joining_overlapping_ranges_at_end)
{
	ip_filter f;
	f.add_rule(addr("1.0.0.0"), addr("2.4.0.0"), ip_filter::blocked);
	f.add_rule(addr("2.0.0.1"), addr("3.0.0.0"), ip_filter::blocked);

	auto const range = std::get<0>(f.export_filter());
	test_rules_invariant(range, f);

	TEST_CHECK(range == expected1);
}

// test joining of multiple overlapping ranges 1
TORRENT_TEST(joining_multiple_overlapping_ranges_1)
{
	ip_filter f;
	f.add_rule(addr("1.0.0.0"), addr("2.0.0.0"), ip_filter::blocked);
	f.add_rule(addr("3.0.0.0"), addr("4.0.0.0"), ip_filter::blocked);
	f.add_rule(addr("5.0.0.0"), addr("6.0.0.0"), ip_filter::blocked);
	f.add_rule(addr("7.0.0.0"), addr("8.0.0.0"), ip_filter::blocked);

	f.add_rule(addr("1.0.1.0"), addr("9.0.0.0"), ip_filter::blocked);

	auto const range = std::get<0>(f.export_filter());
	test_rules_invariant(range, f);

	std::vector<ip_range<address_v4>> const expected =
	{
		{addr4("0.0.0.0"), addr4("0.255.255.255"), 0}
		, {addr4("1.0.0.0"), addr4("9.0.0.0"), ip_filter::blocked}
		, {addr4("9.0.0.1"), addr4("255.255.255.255"), 0}
	};
	TEST_CHECK(range == expected);
}

// test joining of multiple overlapping ranges 2
TORRENT_TEST(joining_multiple_overlapping_ranges_2)
{
	ip_filter f;
	f.add_rule(addr("1.0.0.0"), addr("2.0.0.0"), ip_filter::blocked);
	f.add_rule(addr("3.0.0.0"), addr("4.0.0.0"), ip_filter::blocked);
	f.add_rule(addr("5.0.0.0"), addr("6.0.0.0"), ip_filter::blocked);
	f.add_rule(addr("7.0.0.0"), addr("8.0.0.0"), ip_filter::blocked);

	f.add_rule(addr("0.0.1.0"), addr("7.0.4.0"), ip_filter::blocked);

	auto const range = std::get<0>(f.export_filter());
	test_rules_invariant(range, f);

	std::vector<ip_range<address_v4>> const expected =
	{
		{addr4("0.0.0.0"), addr4("0.0.0.255"), 0}
		, {addr4("0.0.1.0"), addr4("8.0.0.0"), ip_filter::blocked}
		, {addr4("8.0.0.1"), addr4("255.255.255.255"), 0}
	};

	TEST_CHECK(range == expected);
}

// test IPv6
TORRENT_TEST(ipv6)
{
	std::vector<ip_range<address_v6>> const expected2 =
	{
		{addr6("::0"), addr6("0:ffff:ffff:ffff:ffff:ffff:ffff:ffff"), 0}
		, {addr6("1::"), addr6("3::"), ip_filter::blocked}
		, {addr6("3::1"), addr6("ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"), 0}
	};

	ip_filter f;
	f.add_rule(addr("2::1"), addr("3::"), ip_filter::blocked);
	f.add_rule(addr("1::"), addr("2::"), ip_filter::blocked);

	std::vector<ip_range<address_v6>> rangev6;
	rangev6 = std::get<1>(f.export_filter());
	test_rules_invariant(rangev6, f);

	TEST_CHECK(rangev6 == expected2);
}

// addresses that differ only in the lower 64 bits rely on the tie-break in
// the IPv6 comparison
TORRENT_TEST(ipv6_low_half)
{
	ip_filter f;
	f.add_rule(addr("2001:db8::10"), addr("2001:db8::20"), ip_filter::blocked);
	f.add_rule(addr("2001:db8::1:0"), addr("2001:db8::1:ffff"), ip_filter::blocked);

	TEST_CHECK(f.access(addr("2001:db8::f")) == 0);
	TEST_CHECK(f.access(addr("2001:db8::10")) == ip_filter::blocked);
	TEST_CHECK(f.access(addr("2001:db8::18")) == ip_filter::blocked);
	TEST_CHECK(f.access(addr("2001:db8::20")) == ip_filter::blocked);
	TEST_CHECK(f.access(addr("2001:db8::21")) == 0);
	TEST_CHECK(f.access(addr("2001:db8::ffff")) == 0);
	TEST_CHECK(f.access(addr("2001:db8::1:0")) == ip_filter::blocked);
	TEST_CHECK(f.access(addr("2001:db8::1:ffff")) == ip_filter::blocked);
	TEST_CHECK(f.access(addr("2001:db8::2:0")) == 0);
	TEST_CHECK(f.access(addr("2001:db9::10")) == 0);

	test_rules_invariant(std::get<1>(f.export_filter()), f);
}

// a range ending at the last address of a /64 makes the next range start
// with a carry into the upper 64 bits, and exporting the range before one
// starting at the first address of a /64 borrows from them
TORRENT_TEST(ipv6_carry)
{
	ip_filter f;
	f.add_rule(addr("2001:db8::"), addr("2001:db8::ffff:ffff:ffff:ffff"), ip_filter::blocked);

	TEST_CHECK(f.access(addr("2001:db7:ffff:ffff:ffff:ffff:ffff:ffff")) == 0);
	TEST_CHECK(f.access(addr("2001:db8::")) == ip_filter::blocked);
	TEST_CHECK(f.access(addr("2001:db8::ffff:ffff:ffff:ffff")) == ip_filter::blocked);
	TEST_CHECK(f.access(addr("2001:db8:0:1::")) == 0);

	std::vector<ip_range<address_v6>> const expected = {
		{addr6("::"), addr6("2001:db7:ffff:ffff:ffff:ffff:ffff:ffff"), 0},
		{addr6("2001:db8::"), addr6("2001:db8::ffff:ffff:ffff:ffff"), ip_filter::blocked},
		{addr6("2001:db8:0:1::"), addr6("ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"), 0},
	};
	auto const ranges = std::get<1>(f.export_filter());
	test_rules_invariant(ranges, f);
	TEST_CHECK(ranges == expected);
}

// IPv4 rules covering the edges of the address space
TORRENT_TEST(ipv4_edges)
{
	ip_filter f;
	f.add_rule(addr("0.0.0.0"), addr("0.0.0.255"), ip_filter::blocked);
	f.add_rule(addr("255.255.255.0"), addr("255.255.255.255"), ip_filter::blocked);

	TEST_CHECK(f.access(addr("0.0.0.0")) == ip_filter::blocked);
	TEST_CHECK(f.access(addr("0.0.1.0")) == 0);
	TEST_CHECK(f.access(addr("255.255.254.255")) == 0);
	TEST_CHECK(f.access(addr("255.255.255.255")) == ip_filter::blocked);

	std::vector<ip_range<address_v4>> const expected = {
		{addr4("0.0.0.0"), addr4("0.0.0.255"), ip_filter::blocked},
		{addr4("0.0.1.0"), addr4("255.255.254.255"), 0},
		{addr4("255.255.255.0"), addr4("255.255.255.255"), ip_filter::blocked},
	};
	auto const ranges = std::get<0>(f.export_filter());
	test_rules_invariant(ranges, f);
	TEST_CHECK(ranges == expected);
}

TORRENT_TEST(default_empty)
{
	{
		ip_filter f;
		TEST_CHECK(f.empty());

		f.add_rule(addr("1::"), addr("2::"), ip_filter::blocked);
		TEST_CHECK(!f.empty());
	}

	{
		ip_filter f;
		f.add_rule(addr("0.0.1.0"), addr("7.0.4.0"), ip_filter::blocked);
		TEST_CHECK(!f.empty());
	}

	{
		ip_filter f;
		f.add_rule(addr("0.0.1.0"), addr("7.0.4.0"), 0);
		TEST_CHECK(f.empty());
	}
}

// test that v4-mapped IPv6 addresses are treated as their IPv4
// equivalent when looking up an address
TORRENT_TEST(v4_mapped_access)
{
	ip_filter f;
	f.add_rule(addr4("1.2.3.0"), addr4("1.2.3.255"), ip_filter::blocked);

	TEST_EQUAL(f.access(addr("::ffff:1.2.3.4")), ip_filter::blocked);
	TEST_EQUAL(f.access(addr("::ffff:1.2.4.4")), 0);

	// a genuine (non-mapped) IPv6 address is unaffected by the IPv4 rule
	TEST_EQUAL(f.access(addr("1234::1")), 0);
}

// test that adding a rule expressed as a v4-mapped IPv6 range ends
// up blocking the corresponding IPv4 addresses, and does not create a
// dead rule in the IPv6 filter (which access() never queries for
// addresses in the v4-mapped range)
TORRENT_TEST(v4_mapped_add_rule)
{
	ip_filter f;
	f.add_rule(addr("::ffff:1.2.3.0"), addr("::ffff:1.2.3.255"), ip_filter::blocked);

	TEST_EQUAL(f.access(addr4("1.2.3.4")), ip_filter::blocked);
	TEST_EQUAL(f.access(addr4("1.2.4.4")), 0);
	TEST_EQUAL(f.access(addr("::ffff:1.2.3.4")), ip_filter::blocked);

	auto const rangev6 = std::get<1>(f.export_filter());
	TEST_EQUAL(rangev6.size(), 1);
	TEST_EQUAL(rangev6[0].flags, 0);
}

// test that a v6 rule which only partially overlaps (or straddles)
// ::ffff:0:0/96 is kept as a plain IPv6 rule and is not split at the
// boundary, i.e. it has no effect on IPv4 addresses. Only a range with
// both endpoints expressed as v4-mapped addresses is normalized.
TORRENT_TEST(v4_mapped_range_not_split)
{
	ip_filter f;
	f.add_rule(addr6("::"), addr6("ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"), ip_filter::blocked);

	TEST_EQUAL(f.access(addr4("1.2.3.4")), 0);
	TEST_EQUAL(f.access(addr("2000::1")), ip_filter::blocked);
}

// test that a v6 range not overlapping the v4-mapped subnet leaves
// the IPv4 filter untouched
TORRENT_TEST(v4_mapped_range_no_overlap)
{
	ip_filter f;
	f.add_rule(addr6("2000::"), addr6("3000::"), ip_filter::blocked);

	TEST_EQUAL(f.access(addr4("1.2.3.4")), 0);

	auto const range4 = std::get<0>(f.export_filter());
	TEST_EQUAL(range4.size(), 1);
	TEST_EQUAL(range4[0].flags, 0);
}

// a range mixing IPv4 and IPv6 endpoints is ignored
TORRENT_TEST(mixed_range_ignored)
{
	ip_filter f;
	f.add_rule(addr("::ffff:1.2.3.4"), addr6("2000::"), ip_filter::blocked);
	f.add_rule(addr6("::1"), addr4("1.2.3.4"), ip_filter::blocked);
	f.add_rule(addr4("1.2.3.4"), addr("::ffff:1.2.3.5"), ip_filter::blocked);

	TEST_CHECK(f.empty());
}

// the IPv6 export must not contain ranges with a v4-mapped endpoint, since
// those can't be added back. Rule boundaries right at the edges of the
// v4-mapped block would otherwise produce such ranges
TORRENT_TEST(v4_mapped_export_round_trip)
{
	ip_filter f;
	f.add_rule(addr6("::"), addr6("ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"), ip_filter::blocked);
	f.add_rule(addr6("::"), addr6("::fffe:ffff:ffff"), 0);
	f.add_rule(addr6("::1:0:0:0"), addr6("::1:0:0:1"), 0);

	auto const ranges = std::get<1>(f.export_filter());
	for (auto const& r : ranges)
	{
		TEST_CHECK(!r.first.is_v4_mapped());
		TEST_CHECK(!r.last.is_v4_mapped());
	}

	ip_filter copy;
	for (auto const& r : ranges)
		copy.add_rule(r.first, r.last, r.flags);

	TEST_CHECK(copy.export_filter() == f.export_filter());
	TEST_EQUAL(copy.access(addr6("::fffe:ffff:ffff")), 0);
	TEST_EQUAL(copy.access(addr6("::1:0:0:1")), 0);
	TEST_EQUAL(copy.access(addr6("::1:0:0:2")), ip_filter::blocked);
	TEST_EQUAL(copy.access(addr4("1.2.3.4")), 0);
}

TORRENT_TEST(port_filter)
{
	port_filter pf;

	// default constructed port filter should allow any port
	TEST_CHECK(pf.access(0) == 0);
	TEST_CHECK(pf.access(65535) == 0);
	TEST_CHECK(pf.access(6881) == 0);

	// block port 100 - 300
	pf.add_rule(100, 300, port_filter::blocked);

	TEST_CHECK(pf.access(0) == 0);
	TEST_CHECK(pf.access(99) == 0);
	TEST_CHECK(pf.access(100) == port_filter::blocked);
	TEST_CHECK(pf.access(150) == port_filter::blocked);
	TEST_CHECK(pf.access(300) == port_filter::blocked);
	TEST_CHECK(pf.access(301) == 0);
	TEST_CHECK(pf.access(6881) == 0);
	TEST_CHECK(pf.access(65535) == 0);
}

