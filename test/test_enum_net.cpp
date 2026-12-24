/*

Copyright (c) 2015, 2017, 2019-2021, Arvid Norberg
Copyright (c) 2017, 2020-2021, Alden Torres
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "test.hpp"
#include "setup_transfer.hpp" // for supports_ipv6
#include "libtorrent/aux_/enum_net.hpp"
#include "libtorrent/address.hpp"
#include "libtorrent/aux_/ip_helpers.hpp"
#include "libtorrent/aux_/ip_notifier.hpp"
#include "libtorrent/aux_/netlink_utils.hpp"
#include "libtorrent/error_code.hpp"
#include <array>
#include <cstring>

#if TORRENT_USE_NETLINK && !defined TORRENT_BUILD_SIMULATOR
#include <net/if.h> // for IFF_UP
#endif

using namespace lt;
using namespace lt::aux;

TORRENT_TEST(normalize_address)
{
	TEST_CHECK(normalize_address(make_address("::ffff:127.0.0.1")) == make_address("127.0.0.1"));
	TEST_CHECK(
		normalize_address(make_address("::ffff:192.168.0.1")) == make_address("192.168.0.1"));
	TEST_CHECK(normalize_address(make_address("2001:db8::1")) == make_address("2001:db8::1"));
}

TORRENT_TEST(is_loopback)
{
	TEST_CHECK(is_loopback(make_address("127.0.0.1")));
	TEST_CHECK(is_loopback(make_address("::1")));
	TEST_CHECK(is_loopback(make_address("::ffff:127.0.0.1")));
	TEST_CHECK(!is_loopback(make_address("::ffff:192.168.0.1")));
}

TORRENT_TEST(is_local)
{
	error_code ec;
	TEST_CHECK(is_local(make_address("192.168.0.1", ec)));
	TEST_CHECK(!ec);
	TEST_CHECK(is_local(make_address("10.1.1.56", ec)));
	TEST_CHECK(!ec);
	TEST_CHECK(is_local(make_address("100.64.0.0", ec)));
	TEST_CHECK(!ec);
	TEST_CHECK(is_local(make_address("100.127.255.255", ec)));
	TEST_CHECK(!ec);
	TEST_CHECK(!is_local(make_address("14.14.251.63", ec)));
	TEST_CHECK(!ec);
	TEST_CHECK(is_local(make_address("::ffff:127.0.0.1", ec)));
	TEST_CHECK(!ec);
	TEST_CHECK(is_local(make_address("::ffff:192.168.0.1", ec)));
	TEST_CHECK(!ec);
	TEST_CHECK(!is_local(make_address("::ffff:14.14.251.63", ec)));
	TEST_CHECK(!ec);
	TEST_CHECK(is_local(make_address("0.0.0.0", ec)));
	TEST_CHECK(!ec);
	TEST_CHECK(is_local(make_address("::", ec)));
	TEST_CHECK(!ec);
}

TORRENT_TEST(valid_referral)
{
	address const global = make_address("14.14.251.63");
	address const local = make_address("192.168.0.1");

	TEST_CHECK(valid_referral(global, make_address("14.14.251.64")));
	TEST_CHECK(valid_referral(global, make_address("2001:db8::1")));
	TEST_CHECK(!valid_referral(global, make_address("10.0.0.1")));
	TEST_CHECK(!valid_referral(global, make_address("127.0.0.1")));
	TEST_CHECK(!valid_referral(global, make_address("::ffff:127.0.0.1")));
	TEST_CHECK(!valid_referral(global, make_address("0.0.0.0")));
	TEST_CHECK(!valid_referral(global, make_address("::")));
	TEST_CHECK(!valid_referral(global, make_address("fe80::1")));

	TEST_CHECK(valid_referral(local, make_address("14.14.251.64")));
	TEST_CHECK(valid_referral(local, make_address("10.0.0.1")));
	TEST_CHECK(valid_referral(local, make_address("127.0.0.1")));
	TEST_CHECK(valid_referral(make_address("::ffff:10.0.0.1"), make_address("10.0.0.2")));

	for (address const& source : {global, local})
	{
		TEST_CHECK(!valid_referral(source, make_address("224.0.0.1")));
		TEST_CHECK(!valid_referral(source, make_address("239.255.255.250")));
		TEST_CHECK(!valid_referral(source, make_address("::ffff:224.0.0.1")));
		TEST_CHECK(!valid_referral(source, make_address("ff02::1")));
		TEST_CHECK(!valid_referral(source, make_address("ff0e::1")));
		TEST_CHECK(!valid_referral(source, make_address("255.255.255.255")));
		TEST_CHECK(!valid_referral(source, make_address("240.0.0.1")));
		TEST_CHECK(!valid_referral(source, make_address("0.1.2.3")));
		TEST_CHECK(!valid_referral(source, make_address("64:ff9b::c0a8:101")));
		TEST_CHECK(!valid_referral(source, make_address("100::1")));
		TEST_CHECK(!valid_referral(source, make_address("0.0.0.0")));
		TEST_CHECK(!valid_referral(source, make_address("::")));
		TEST_CHECK(!valid_referral(source, make_address("::ffff:0.0.0.0")));
	}
}

TORRENT_TEST(is_global)
{
	TEST_CHECK(is_global(make_address("14.14.251.63")));
	TEST_CHECK(is_global(make_address("::ffff:14.14.251.63")));
	TEST_CHECK(is_global(make_address("2001:db8::1")));
	TEST_CHECK(is_global(make_address("3fff::1")));
	TEST_CHECK(is_global(make_address("2a00:1450:4001::1")));
	// Yggdrasil
	TEST_CHECK(is_global(make_address("200::1")));
	TEST_CHECK(is_global(make_address("301:1234::1")));
	// Teredo
	TEST_CHECK(is_global(make_address("2001:0:4136:e378:8000:63bf:3fff:fdd2")));
	// currently unallocated, but not reserved for a special purpose
	TEST_CHECK(is_global(make_address("4::4")));
	TEST_CHECK(is_global(make_address("4000::1")));
	TEST_CHECK(is_global(make_address("64:ff9b::e0e:fb3f")));
	TEST_CHECK(is_global(make_address("2002:e0e:fb3f::1")));
	TEST_CHECK(is_global(make_address("5f01::1")));
	TEST_CHECK(is_global(make_address("100:0:0:2::1")));

	TEST_CHECK(!is_global(make_address("10.0.0.1")));
	TEST_CHECK(!is_global(make_address("127.0.0.1")));
	TEST_CHECK(!is_global(make_address("0.0.0.0")));
	TEST_CHECK(!is_global(make_address("0.1.2.3")));
	TEST_CHECK(!is_global(make_address("224.0.0.1")));
	TEST_CHECK(!is_global(make_address("240.0.0.1")));
	TEST_CHECK(!is_global(make_address("255.255.255.255")));
	TEST_CHECK(!is_global(make_address("::")));
	TEST_CHECK(!is_global(make_address("::1")));
	TEST_CHECK(!is_global(make_address("fe80::1")));
	TEST_CHECK(!is_global(make_address("fc00::1")));
	TEST_CHECK(!is_global(make_address("ff0e::1")));
	TEST_CHECK(!is_global(make_address("64:ff9b::c0a8:101")));
	TEST_CHECK(!is_global(make_address("64:ff9b::7f00:1")));
	TEST_CHECK(!is_global(make_address("64:ff9b:1::e0e:fb3f")));
	TEST_CHECK(!is_global(make_address("2002:c0a8:101::1")));
	TEST_CHECK(!is_global(make_address("2002:7f00:1::1")));
	TEST_CHECK(!is_global(make_address("::7f00:1")));
	TEST_CHECK(!is_global(make_address("::e0e:fb3f")));
	TEST_CHECK(!is_global(make_address("100::1")));
	TEST_CHECK(!is_global(make_address("100:0:0:1::1")));
	TEST_CHECK(!is_global(make_address("5f00::1")));
	TEST_CHECK(!is_global(make_address("fec0::1")));
	TEST_CHECK(!is_global(make_address("fd00::1")));
	TEST_CHECK(!is_global(make_address("ff02::1")));
	TEST_CHECK(!is_global(make_address("ff3e::1")));
}

TORRENT_TEST(match_addr_mask)
{
	TEST_CHECK(match_addr_mask(
		make_address("10.0.1.176"),
		make_address("10.0.1.176"),
		make_address("255.255.255.0")));

	TEST_CHECK(match_addr_mask(
		make_address("10.0.1.3"),
		make_address("10.0.3.3"),
		make_address("255.255.0.0")));

	TEST_CHECK(!match_addr_mask(
		make_address("10.0.1.3"),
		make_address("10.1.3.3"),
		make_address("255.255.0.0")));

	TEST_CHECK(match_addr_mask(
		make_address("ff00:1234::"),
		make_address("ff00:5678::"),
		make_address("ffff::")));

	TEST_CHECK(!match_addr_mask(
		make_address("ff00:1234::"),
		make_address("ff00:5678::"),
		make_address("ffff:f000::")));

	// different scope IDs always means a mismatch
	TEST_CHECK(!match_addr_mask(
		make_address("ff00:1234::%1"),
		make_address("ff00:1234::%2"),
		make_address("ffff::")));
}

TORRENT_TEST(is_ip_address)
{
	TEST_EQUAL(is_ip_address("1.2.3.4"), true);
	TEST_EQUAL(is_ip_address("a.b.c.d"), false);
	TEST_EQUAL(is_ip_address("a:b:b:c"), false);
	TEST_EQUAL(is_ip_address("::1"), true);
	TEST_EQUAL(is_ip_address("2001:db8:85a3:0:0:8a2e:370:7334"), true);
}

TORRENT_TEST(build_netmask_v4)
{
	TEST_CHECK(build_netmask(0, AF_INET)  == make_address("0.0.0.0"));
	TEST_CHECK(build_netmask(1, AF_INET)  == make_address("128.0.0.0"));
	TEST_CHECK(build_netmask(2, AF_INET)  == make_address("192.0.0.0"));
	TEST_CHECK(build_netmask(3, AF_INET)  == make_address("224.0.0.0"));
	TEST_CHECK(build_netmask(4, AF_INET)  == make_address("240.0.0.0"));
	TEST_CHECK(build_netmask(5, AF_INET)  == make_address("248.0.0.0"));
	TEST_CHECK(build_netmask(6, AF_INET)  == make_address("252.0.0.0"));
	TEST_CHECK(build_netmask(7, AF_INET)  == make_address("254.0.0.0"));
	TEST_CHECK(build_netmask(8, AF_INET)  == make_address("255.0.0.0"));
	TEST_CHECK(build_netmask(9, AF_INET)  == make_address("255.128.0.0"));
	TEST_CHECK(build_netmask(10, AF_INET) == make_address("255.192.0.0"));
	TEST_CHECK(build_netmask(11, AF_INET) == make_address("255.224.0.0"));

	TEST_CHECK(build_netmask(22, AF_INET) == make_address("255.255.252.0"));
	TEST_CHECK(build_netmask(23, AF_INET) == make_address("255.255.254.0"));
	TEST_CHECK(build_netmask(24, AF_INET) == make_address("255.255.255.0"));
	TEST_CHECK(build_netmask(25, AF_INET) == make_address("255.255.255.128"));
	TEST_CHECK(build_netmask(26, AF_INET) == make_address("255.255.255.192"));
	TEST_CHECK(build_netmask(27, AF_INET) == make_address("255.255.255.224"));
	TEST_CHECK(build_netmask(28, AF_INET) == make_address("255.255.255.240"));
	TEST_CHECK(build_netmask(29, AF_INET) == make_address("255.255.255.248"));
	TEST_CHECK(build_netmask(30, AF_INET) == make_address("255.255.255.252"));
	TEST_CHECK(build_netmask(31, AF_INET) == make_address("255.255.255.254"));
	TEST_CHECK(build_netmask(32, AF_INET) == make_address("255.255.255.255"));

	// a prefix length that exceeds the address size is clamped to a full mask
	// rather than writing past the end of the mask buffer
	TEST_CHECK(build_netmask(33, AF_INET) == make_address("255.255.255.255"));
	TEST_CHECK(build_netmask(255, AF_INET) == make_address("255.255.255.255"));
}

TORRENT_TEST(build_netmask_v6)
{
	TEST_CHECK(build_netmask(0, AF_INET6)  == make_address("::"));
	TEST_CHECK(build_netmask(1, AF_INET6)  == make_address("8000::"));
	TEST_CHECK(build_netmask(2, AF_INET6)  == make_address("c000::"));
	TEST_CHECK(build_netmask(3, AF_INET6)  == make_address("e000::"));
	TEST_CHECK(build_netmask(4, AF_INET6)  == make_address("f000::"));
	TEST_CHECK(build_netmask(5, AF_INET6)  == make_address("f800::"));
	TEST_CHECK(build_netmask(6, AF_INET6)  == make_address("fc00::"));
	TEST_CHECK(build_netmask(7, AF_INET6)  == make_address("fe00::"));
	TEST_CHECK(build_netmask(8, AF_INET6)  == make_address("ff00::"));
	TEST_CHECK(build_netmask(9, AF_INET6)  == make_address("ff80::"));
	TEST_CHECK(build_netmask(10, AF_INET6) == make_address("ffc0::"));
	TEST_CHECK(build_netmask(11, AF_INET6) == make_address("ffe0::"));

	TEST_CHECK(build_netmask(119, AF_INET6) == make_address("ffff:ffff:ffff:ffff:ffff:ffff:ffff:fe00"));
	TEST_CHECK(build_netmask(120, AF_INET6) == make_address("ffff:ffff:ffff:ffff:ffff:ffff:ffff:ff00"));
	TEST_CHECK(build_netmask(121, AF_INET6) == make_address("ffff:ffff:ffff:ffff:ffff:ffff:ffff:ff80"));
	TEST_CHECK(build_netmask(122, AF_INET6) == make_address("ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffc0"));
	TEST_CHECK(build_netmask(123, AF_INET6) == make_address("ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffe0"));
	TEST_CHECK(build_netmask(124, AF_INET6) == make_address("ffff:ffff:ffff:ffff:ffff:ffff:ffff:fff0"));
	TEST_CHECK(build_netmask(125, AF_INET6) == make_address("ffff:ffff:ffff:ffff:ffff:ffff:ffff:fff8"));
	TEST_CHECK(build_netmask(126, AF_INET6) == make_address("ffff:ffff:ffff:ffff:ffff:ffff:ffff:fffc"));
	TEST_CHECK(build_netmask(127, AF_INET6) == make_address("ffff:ffff:ffff:ffff:ffff:ffff:ffff:fffe"));
	TEST_CHECK(build_netmask(128, AF_INET6) == make_address("ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"));

	// a prefix length that exceeds the address size is clamped to a full mask
	// rather than writing past the end of the mask buffer
	TEST_CHECK(
		build_netmask(129, AF_INET6) == make_address("ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"));
	TEST_CHECK(
		build_netmask(255, AF_INET6) == make_address("ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"));
}

TORRENT_TEST(build_netmask_unknown)
{
	TEST_CHECK(build_netmask(0, -1) == address{});
}

namespace {
	ip_route rt(char const* ip, char const* device, char const* gateway, char const* mask)
	{
		ip_route ret;
		ret.destination = make_address(ip);
		ret.gateway = make_address(gateway);
		ret.netmask = make_address(mask);
		std::strncpy(ret.name, device, sizeof(ret.name) - 1);
		ret.name[sizeof(ret.name) - 1] = '\0';
		return ret;
	}

	ip_interface ip(char const* addr, char const* name)
	{
		ip_interface ret;
		ret.interface_address = make_address(addr);
		ret.netmask = make_address("255.255.255.255");
		std::strncpy(ret.name, name, sizeof(ret.name) - 1);
		return ret;
	}
}

TORRENT_TEST(get_gateway_basic)
{
	std::vector<ip_route> const routes = {
		rt("0.0.0.0", "eth0", "192.168.0.1", "255.255.255.0"),
		rt("::", "eth0", "2a02::1234", "ffff::")
	};

	TEST_CHECK(get_gateway(ip("192.168.0.130", "eth0"), routes) == make_address("192.168.0.1"));
	TEST_CHECK(get_gateway(ip("2a02::4567", "eth0"), routes) == make_address("2a02::1234"));

	// the device name does not match the route
	TEST_CHECK(get_gateway(ip("192.168.0.130", "eth1"), routes) == std::nullopt);
	TEST_CHECK(get_gateway(ip("2a02::4567", "eth1"), routes) == std::nullopt);

	// for IPv6, the address family and device name matches, so it's a match
	TEST_CHECK(get_gateway(ip("2a02:8000::0123:4567", "eth0"), routes) == make_address("2a02::1234"));
}

TORRENT_TEST(get_gateway_no_default_route)
{
	std::vector<ip_route> const routes = {
		rt("192.168.0.0", "eth0", "0.0.0.0", "0.0.0.0"),
		rt("2a02::", "eth0", "::", "ffff::")
	};

	// no default route
	TEST_CHECK(get_gateway(ip("192.168.1.130", "eth0"), routes) == std::nullopt);
	TEST_CHECK(get_gateway(ip("2a02::1234", "eth0"), routes) == std::nullopt);
}

TORRENT_TEST(get_gateway_local_v6)
{
	std::vector<ip_route> const routes = {
		rt("2a02::", "eth0", "::", "ffff::")
	};

	// local IPv6 addresses never have a gateway
	TEST_CHECK(get_gateway(ip("fe80::1234", "eth0"), routes) == std::nullopt);
}

// an odd, imaginary setup, where the loopback network has a gateway
TORRENT_TEST(get_gateway_loopback)
{
	std::vector<ip_route> const routes = {
		rt("0.0.0.0", "eth0", "192.168.0.1", "255.255.0.0"),
		rt("0.0.0.0", "lo", "127.1.1.1", "255.0.0.0"),
		rt("::", "eth0", "fec0::1234", "ffff::"),
		rt("::", "lo", "::2", "ffff:ffff:ffff:ffff::")
	};

	TEST_CHECK(get_gateway(ip("127.0.0.1", "lo"), routes) == make_address("127.1.1.1"));

	// with IPv6, there are no gateways for local or loopback addresses
	TEST_CHECK(get_gateway(ip("::1", "lo"), routes) == std::nullopt);
}

TORRENT_TEST(get_gateway_multi_homed)
{
	std::vector<ip_route> const routes = {
		rt("0.0.0.0", "eth0", "192.168.0.1", "255.255.0.0"),
		rt("0.0.0.0", "eth1", "10.0.0.1", "255.0.0.0")
	};

	TEST_CHECK(get_gateway(ip("192.168.0.130", "eth0"), routes) == make_address("192.168.0.1"));
	TEST_CHECK(get_gateway(ip("10.0.1.130", "eth1"), routes) == make_address("10.0.0.1"));
}

TORRENT_TEST(has_internet_route)
{
	std::vector<ip_route> const routes = {
		rt("0.0.0.0", "eth0", "192.168.0.1", "255.255.0.0"),
		rt("0.0.0.0", "eth1", "0.0.0.0", "255.0.0.0"),
		rt("127.0.0.0", "lo", "0.0.0.0", "255.0.0.0"),
		rt("0.0.0.0", "tun0", "0.0.0.0", "128.0.0.0"),
		rt("128.0.0.0", "tun0", "0.0.0.0", "128.0.0.0"),
		rt("1.2.3.4", "tun1", "0.0.0.0", "255.255.0.0"),
		rt("2000:5678::1", "tun1", "::", "f::"),
	};

	TEST_CHECK(has_internet_route("eth0", AF_INET, routes));
	TEST_CHECK(!has_internet_route("eth0", AF_INET6, routes));

	TEST_CHECK(has_internet_route("eth1", AF_INET, routes));
	TEST_CHECK(!has_internet_route("eth1", AF_INET6, routes));

	TEST_CHECK(!has_internet_route("lo", AF_INET, routes));
	TEST_CHECK(!has_internet_route("lo", AF_INET6, routes));

	TEST_CHECK(!has_internet_route("eth2", AF_INET, routes));
	TEST_CHECK(!has_internet_route("eth2", AF_INET6, routes));

	TEST_CHECK(has_internet_route("tun0", AF_INET, routes));
	TEST_CHECK(!has_internet_route("tun0", AF_INET6, routes));

	TEST_CHECK(has_internet_route("tun1", AF_INET, routes));
	TEST_CHECK(has_internet_route("tun1", AF_INET6, routes));
}

#if TORRENT_USE_NETLINK && !defined TORRENT_BUILD_SIMULATOR
namespace {

struct link_msg
{
	nlmsghdr header;
	ifinfomsg info;
};

link_msg make_link_msg(int const type, unsigned int const flags, unsigned int const change)
{
	link_msg ret{};
	ret.header.nlmsg_len = std::uint32_t(sizeof(nlmsghdr) + sizeof(ifinfomsg));
	ret.header.nlmsg_type = std::uint16_t(type);
	ret.info.ifi_flags = flags;
	ret.info.ifi_change = change;
	return ret;
}

template <typename T>
span<char const> as_bytes(T const& msg)
{
	return {reinterpret_cast<char const*>(&msg), int(sizeof(T))};
}

} // anonymous namespace

TORRENT_TEST(netlink_address_change)
{
	struct
	{
		nlmsghdr header;
		ifaddrmsg info;
	} msg{};
	msg.header.nlmsg_len = std::uint32_t(sizeof(nlmsghdr) + sizeof(ifaddrmsg));

	msg.header.nlmsg_type = RTM_NEWADDR;
	TEST_CHECK(is_ip_change(as_bytes(msg)));
	msg.header.nlmsg_type = RTM_DELADDR;
	TEST_CHECK(is_ip_change(as_bytes(msg)));
	msg.header.nlmsg_type = RTM_NEWROUTE;
	TEST_CHECK(!is_ip_change(as_bytes(msg)));
}

TORRENT_TEST(netlink_link_change)
{
	// the interface was brought up
	auto msg = make_link_msg(RTM_NEWLINK, IFF_UP | IFF_RUNNING, IFF_UP);
	TEST_CHECK(is_ip_change(as_bytes(msg)));

	// the interface was created in the up state
	msg = make_link_msg(RTM_NEWLINK, IFF_UP, 0xffffffff);
	TEST_CHECK(is_ip_change(as_bytes(msg)));

	// the interface was created, but it's still down
	msg = make_link_msg(RTM_NEWLINK, IFF_NOARP, 0xffffffff);
	TEST_CHECK(!is_ip_change(as_bytes(msg)));

	// the interface was brought down
	msg = make_link_msg(RTM_NEWLINK, 0, IFF_UP);
	TEST_CHECK(!is_ip_change(as_bytes(msg)));

	// some other property changed on an interface that was already up
	msg = make_link_msg(RTM_NEWLINK, IFF_UP | IFF_RUNNING, 0);
	TEST_CHECK(!is_ip_change(as_bytes(msg)));
	msg = make_link_msg(RTM_NEWLINK, IFF_UP | IFF_PROMISC, IFF_PROMISC);
	TEST_CHECK(!is_ip_change(as_bytes(msg)));

	// the interface was removed
	msg = make_link_msg(RTM_DELLINK, IFF_UP, 0xffffffff);
	TEST_CHECK(!is_ip_change(as_bytes(msg)));
}

TORRENT_TEST(netlink_multiple_messages)
{
	std::array<link_msg, 2> const msgs{{
		make_link_msg(RTM_NEWLINK, IFF_UP, 0),
		make_link_msg(RTM_NEWLINK, IFF_UP, IFF_UP),
	}};
	TEST_CHECK(is_ip_change(as_bytes(msgs)));

	// only the first message
	TEST_CHECK(!is_ip_change(as_bytes(msgs).first(int(sizeof(link_msg)))));
}

TORRENT_TEST(netlink_truncated_message)
{
	auto msg = make_link_msg(RTM_NEWLINK, IFF_UP, IFF_UP);

	// the buffer is shorter than the message
	TEST_CHECK(!is_ip_change(as_bytes(msg).first(int(sizeof(msg)) - 1)));
	TEST_CHECK(!is_ip_change(as_bytes(msg).first(0)));

	// the message is too short to hold an ifinfomsg
	msg.header.nlmsg_len = std::uint32_t(sizeof(nlmsghdr) + sizeof(ifinfomsg) - 1);
	TEST_CHECK(!is_ip_change(as_bytes(msg)));
}
#endif
