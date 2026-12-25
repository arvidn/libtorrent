/*

Copyright (c) 2020, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/config.hpp"
#include "libtorrent/address.hpp"
#include "libtorrent/error_code.hpp"
#include "libtorrent/io_context.hpp"
#include "libtorrent/socket.hpp"
#include "libtorrent/aux_/ip_helpers.hpp"
#include "libtorrent/assert.hpp"

#include <algorithm>
#include <initializer_list>

namespace libtorrent {
namespace aux {

	address normalize_address(address const& a)
	{
		if (a.is_v6() && a.to_v6().is_v4_mapped())
			return make_address_v4(v4_mapped, a.to_v6());
		return a;
	}

	bool is_ip_address(std::string const& host)
	{
		error_code ec;
		make_address(host, ec);
		return !ec;
	}

	bool same_v6_prefix(address_v6::bytes_type const& a, address_v6::bytes_type const& b)
	{
		return std::equal(a.begin(), a.begin() + 7, b.begin());
	}

	namespace {

	bool v6_prefix(address_v6::bytes_type const& a,
		std::initializer_list<std::uint8_t> const prefix,
		int const bits)
	{
		int const full = bits / 8;
		int const rem = bits % 8;
		TORRENT_ASSERT(int(prefix.size()) == full + (rem ? 1 : 0));
		auto const p = prefix.begin();
		if (!std::equal(a.begin(), a.begin() + full, p))
			return false;
		if (rem == 0)
			return true;
		auto const mask = std::uint8_t(0xff << (8 - rem));
		return (a[std::size_t(full)] & mask) == (p[full] & mask);
	}

	address_v4 embedded_v4(address_v6::bytes_type const& a, int const offset)
	{
		address_v4::bytes_type b{};
		std::copy_n(a.begin() + offset, b.size(), b.begin());
		return address_v4(b);
	}
	}

	bool is_global(address const& addr)
	{
		address const a = normalize_address(addr);
		if (a.is_v6())
		{
			// global unicast is everything not reserved for a special purpose
			// (RFC 4291), IANA allocating only from 2000::/3 is policy. Overlay
			// networks like Yggdrasil (200::/7) live outside it.
			// https://www.iana.org/assignments/iana-ipv6-special-registry/
			// Documentation and benchmarking prefixes are unroutable but not
			// local, so they are deliberately not excluded
			address_v6 const a6 = a.to_v6();
			auto const b = a6.to_bytes();

			// NAT64 and 6to4 forward to the embedded IPv4 address
			if (v6_prefix(b, {0x00, 0x64, 0xff, 0x9b, 0, 0, 0, 0, 0, 0, 0, 0}, 96))
				return is_global(address(embedded_v4(b, 12)));
			if (v6_prefix(b, {0x20, 0x02}, 16))
				return is_global(address(embedded_v4(b, 2)));

			return !(a6.is_multicast()
				|| is_local(a)
				// ::/96, deprecated IPv4-compatible
				|| std::all_of(
					b.begin(), b.begin() + 12, [](std::uint8_t const v) { return v == 0; })
				// 64:ff9b:1::/48, local-use NAT64
				|| v6_prefix(b, {0x00, 0x64, 0xff, 0x9b, 0x00, 0x01}, 48)
				// 100::/64 discard-only and 100:0:0:1::/64 dummy prefix
				|| v6_prefix(b, {0x01, 0x00, 0, 0, 0, 0, 0, 0}, 63)
				// 5f00::/16, SRv6 SIDs
				|| v6_prefix(b, {0x5f, 0x00}, 16));
		}
		else
		{
			address_v4 const a4 = a.to_v4();
			std::uint32_t const ip = a4.to_uint();
			return !(a4.is_multicast() || is_local(a)
				|| (ip & 0xff000000) == 0 // 0.0.0.0/8, "this network"
				|| (ip & 0xf0000000) == 0xf0000000); // 240.0.0.0/4 reserved, and broadcast
		}
	}

	bool is_loopback(address const& addr) { return normalize_address(addr).is_loopback(); }

	bool is_link_local(address const& addr)
	{
		address const a = normalize_address(addr);
		if (a.is_v6())
		{
			address_v6 const a6 = a.to_v6();
			return a6.is_link_local()
				|| a6.is_multicast_link_local();
		}
		address_v4 const a4 = a.to_v4();
		std::uint32_t ip = a4.to_uint();
		return (ip & 0xffff0000) == 0xa9fe0000; // 169.254.x.x
	}

	bool is_local(address const& addr)
	{
		try
		{
			address const a = normalize_address(addr);
			if (a.is_v6())
			{
				// NOTE: site local is deprecated but by
				// https://www.ietf.org/rfc/rfc3879.txt:
				// routers SHOULD be configured to prevent
				// routing of this prefix by default.

				address_v6 const a6 = a.to_v6();
				return a6.is_loopback() || a6.is_link_local() || a6.is_site_local()
					|| a6.is_multicast_link_local()
					|| a6.is_multicast_site_local()
					//  fc00::/7, unique local address
					|| (a6.to_bytes()[0] & 0xfe) == 0xfc
					// the kernel treats the unspecified address as loopback when connecting
					|| a6.is_unspecified();
			}
			address_v4 a4 = a.to_v4();
			std::uint32_t const ip = a4.to_uint();
			return ((ip & 0xff000000) == 0x0a000000 // 10.x.x.x
				|| (ip & 0xfff00000) == 0xac100000 // 172.16.x.x
				|| (ip & 0xffff0000) == 0xc0a80000 // 192.168.x.x
				|| (ip & 0xffff0000) == 0xa9fe0000 // 169.254.x.x
				|| (ip & 0xff000000) == 0x7f000000 // 127.x.x.x
				|| (ip & 0xffc00000) == 0x64400000 // 100.64.0.0/10
				// the kernel treats 0.0.0.0 as loopback when connecting
				|| a4.is_unspecified());
		}
		catch (std::exception const&) { return false; }
	}

	bool valid_referral(address const& source, address const& target)
	{
		address const a = normalize_address(target);
		// is_local() includes IPv6 link- and site-local multicast, and the
		// unspecified address, which no peer or node can legitimately have
		if (a.is_multicast() || a.is_unspecified())
			return false;
		return is_global(a) || (is_local(a) && is_local(source));
	}

	bool is_teredo(address const& addr)
	{
		try
		{
			if (!addr.is_v6()) return false;
			static const std::uint8_t teredo_prefix[] = {0x20, 0x01, 0, 0};
			address_v6::bytes_type b = addr.to_v6().to_bytes();
			return std::memcmp(b.data(), teredo_prefix, 4) == 0;
		}
		catch (std::exception const&) { return false; }
	}

	address ensure_v6(address const& a) { return a == address_v4() ? address_v6() : a; }
}
}
