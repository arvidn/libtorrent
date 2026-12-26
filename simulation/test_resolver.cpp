/*

Copyright (c) 2026, Arvid Norberg
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions
are met:

    * Redistributions of source code must retain the above copyright
      notice, this list of conditions and the following disclaimer.
    * Redistributions in binary form must reproduce the above copyright
      notice, this list of conditions and the following disclaimer in
      the documentation and/or other materials provided with the distribution.
    * Neither the name of the author nor the names of its
      contributors may be used to endorse or promote products derived
      from this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
POSSIBILITY OF SUCH DAMAGE.

*/


#include "test.hpp"
#include "simulator/simulator.hpp"
#include "libtorrent/aux_/resolver.hpp"
#include "libtorrent/address.hpp"
#include "libtorrent/string_view.hpp"

#include <vector>
#include <string>

using namespace sim;
using namespace lt::literals;

namespace {

std::vector<lt::address> v4_range(int const count)
{
	std::vector<lt::address> ret;
	for (int i = 0; i < count; ++i)
		ret.push_back(lt::address_v4(0x0a000000u + std::uint32_t(i)));
	return ret;
}

std::vector<lt::address> v6_range(int const count)
{
	std::vector<lt::address> ret;
	for (int i = 0; i < count; ++i)
	{
		lt::address_v6::bytes_type b{};
		b[0] = 0x20;
		b[1] = 0x01;
		b[15] = std::uint8_t(i);
		b[14] = std::uint8_t(i >> 8);
		ret.push_back(lt::address_v6(b));
	}
	return ret;
}

std::vector<lt::address> concat(std::vector<lt::address> a, std::vector<lt::address> const& b)
{
	a.insert(a.end(), b.begin(), b.end());
	return a;
}

struct sim_config : sim::default_config
{
	explicit sim_config(std::vector<lt::address> addrs) : m_addrs(std::move(addrs)) {}

	chrono::high_resolution_clock::duration hostname_lookup(
		asio::ip::address const& requestor
		, std::string hostname
		, std::vector<asio::ip::address>& result
		, boost::system::error_code& ec) override
	{
		if (hostname == "many.test"_sv)
		{
			result = m_addrs;
			return chrono::milliseconds(100);
		}
		return default_config::hostname_lookup(requestor, hostname, result, ec);
	}

private:
	std::vector<lt::address> m_addrs;
};

std::vector<lt::address> lookup(std::vector<lt::address> addrs)
{
	sim_config cfg(std::move(addrs));
	sim::simulation sim{cfg};
	sim::asio::io_context ios(sim, lt::make_address_v4("40.30.20.10"));
	lt::aux::resolver res(ios);

	std::vector<lt::address> ret;
	res.async_resolve("many.test", lt::aux::resolver_flags{}
		, [&](lt::error_code const& ec, std::vector<lt::address> const& ips)
		{
			TEST_CHECK(!ec);
			ret = ips;
		});
	sim.run();
	return ret;
}

} // anonymous namespace

TORRENT_TEST(resolver_limit_v4)
{
	auto const addrs = v4_range(200);
	auto const ret = lookup(addrs);
	TEST_CHECK(ret == std::vector<lt::address>(addrs.begin(), addrs.begin() + 64));
}

TORRENT_TEST(resolver_limit_v6)
{
	auto const addrs = v6_range(200);
	auto const ret = lookup(addrs);
	TEST_CHECK(ret == std::vector<lt::address>(addrs.begin(), addrs.begin() + 64));
}

TORRENT_TEST(resolver_limit_per_family)
{
	auto const v4 = v4_range(100);
	auto const v6 = v6_range(100);
	auto const ret = lookup(concat(v4, v6));
	TEST_CHECK(ret == concat(
		std::vector<lt::address>(v4.begin(), v4.begin() + 64)
		, std::vector<lt::address>(v6.begin(), v6.begin() + 64)));
}

TORRENT_TEST(resolver_limit_preserves_order)
{
	std::vector<lt::address> addrs;
	auto const v4 = v4_range(100);
	auto const v6 = v6_range(100);
	for (int i = 0; i < 100; ++i)
	{
		addrs.push_back(v6[std::size_t(i)]);
		addrs.push_back(v4[std::size_t(i)]);
	}
	auto const ret = lookup(addrs);
	TEST_CHECK(ret == std::vector<lt::address>(addrs.begin(), addrs.begin() + 128));
}

TORRENT_TEST(resolver_limit_one_family)
{
	auto const v4 = v4_range(100);
	auto const v6 = v6_range(10);
	auto const ret = lookup(concat(v4, v6));
	TEST_CHECK(ret == concat(std::vector<lt::address>(v4.begin(), v4.begin() + 64), v6));
}

TORRENT_TEST(resolver_below_limit)
{
	auto const addrs = concat(v4_range(64), v6_range(64));
	TEST_CHECK(lookup(addrs) == addrs);
}

TORRENT_TEST(resolver_cache_hits_share_list)
{
	sim_config cfg(v4_range(10));
	sim::simulation sim{cfg};
	sim::asio::io_context ios(sim, lt::make_address_v4("40.30.20.10"));
	lt::aux::resolver res(ios);

	std::vector<std::vector<lt::address> const*> lists;
	auto const handler = [&](lt::error_code const& ec, std::vector<lt::address> const& ips)
	{
		TEST_CHECK(!ec);
		TEST_EQUAL(ips.size(), 10);
		lists.push_back(&ips);
	};

	res.async_resolve("many.test", lt::aux::resolver_flags{}, handler);
	sim.run();
	TEST_EQUAL(lists.size(), 1);

	sim.restart();
	for (int i = 0; i < 3; ++i)
		res.async_resolve("many.test", lt::aux::resolver_flags{}, handler);
	sim.run();

	TEST_EQUAL(lists.size(), 4);
	for (auto const* l : lists)
		TEST_CHECK(l == lists.front());
}
