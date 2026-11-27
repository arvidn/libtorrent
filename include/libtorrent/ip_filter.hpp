/*

Copyright (c) 2017, Andrei Kurushin
Copyright (c) 2005-2007, 2009-2010, 2013, 2015-2017, 2019-2020, Arvid Norberg
Copyright (c) 2016-2018, 2020, Alden Torres
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_IP_FILTER_HPP
#define TORRENT_IP_FILTER_HPP

#include "libtorrent/config.hpp"

#include <set>
#include <vector>
#include <cstdint>
#include <tuple>
#include <limits>
#include <utility>

#include "libtorrent/address.hpp"

namespace libtorrent {

template <typename Addr>
struct ip_range
{
	Addr first;
	Addr last;
	std::uint32_t flags;
	friend bool operator==(ip_range const& lhs, ip_range const& rhs)
	{
		return lhs.first == rhs.first
			&& lhs.last == rhs.last
			&& lhs.flags == rhs.flags;
	}
};

namespace aux {

	template <typename Addr>
	TORRENT_EXTRA_EXPORT Addr zero();
	template <typename Addr>
	TORRENT_EXTRA_EXPORT Addr plus_one(Addr const& a);
	template <typename Addr>
	TORRENT_EXTRA_EXPORT Addr minus_one(Addr const& a);
	template <typename Addr>
	TORRENT_EXTRA_EXPORT Addr max_addr();

	extern template address_v4::bytes_type minus_one<address_v4::bytes_type>(address_v4::bytes_type const&);
	extern template address_v6::bytes_type minus_one<address_v6::bytes_type>(address_v6::bytes_type const&);
	extern template address_v4::bytes_type plus_one<address_v4::bytes_type>(address_v4::bytes_type const&);
	extern template address_v6::bytes_type plus_one<address_v6::bytes_type>(address_v6::bytes_type const&);
	extern template address_v4::bytes_type zero<address_v4::bytes_type>();
	extern template address_v6::bytes_type zero<address_v6::bytes_type>();
	extern template address_v4::bytes_type max_addr<address_v4::bytes_type>();
	extern template address_v6::bytes_type max_addr<address_v6::bytes_type>();

	inline std::uint16_t plus_one(std::uint16_t val) { return val + 1; }
	inline std::uint16_t minus_one(std::uint16_t val) { return val - 1; }
	template<>
	inline std::uint16_t zero<std::uint16_t>() { return 0; }
	template<>
	inline std::uint16_t max_addr<std::uint16_t>()
	{ return (std::numeric_limits<std::uint16_t>::max)(); }

	// filter_impl stores addresses as host order integers, since comparing
	// them is much cheaper than comparing byte arrays. IPv4 addresses are a
	// std::uint32_t, IPv6 addresses are the high and low 64 bits, which
	// std::pair orders lexicographically
	using ipv6_int = std::pair<std::uint64_t, std::uint64_t>;

	inline std::uint32_t plus_one(std::uint32_t const val) { return val + 1; }
	inline std::uint32_t minus_one(std::uint32_t const val) { return val - 1; }
	template <>
	inline std::uint32_t zero<std::uint32_t>()
	{
		return 0;
	}
	template <>
	inline std::uint32_t max_addr<std::uint32_t>()
	{
		return (std::numeric_limits<std::uint32_t>::max)();
	}

	inline ipv6_int plus_one(ipv6_int const& val)
	{
		std::uint64_t const low = val.second + 1;
		return {low == 0 ? val.first + 1 : val.first, low};
	}
	inline ipv6_int minus_one(ipv6_int const& val)
	{
		return {val.second == 0 ? val.first - 1 : val.first, val.second - 1};
	}
	template <>
	inline ipv6_int zero<ipv6_int>()
	{
		return {0, 0};
	}
	template <>
	inline ipv6_int max_addr<ipv6_int>()
	{
		return {(std::numeric_limits<std::uint64_t>::max)(),
			(std::numeric_limits<std::uint64_t>::max)()};
	}

	// this is the generic implementation of
	// a filter for a specific address type.
	// it works with IPv4 and IPv6
	template <typename Addr>
	class filter_impl
	{
	public:

		filter_impl();
		bool empty() const;
		void add_rule(Addr first, Addr last, std::uint32_t flags);
		std::uint32_t access(Addr const& addr) const;
		template <typename ExternalAddressType>
		std::vector<ip_range<ExternalAddressType>> export_filter() const;

	private:

		struct range
		{
			range(Addr addr, std::uint32_t a = 0) : start(addr), access(a) {} // NOLINT
			bool operator<(range const& r) const { return start < r.start; }
			Addr start;
			// the end of the range is implicit
			// and given by the next entry in the set
			std::uint32_t access;
			friend bool operator==(range const& lhs, range const& rhs)
			{ return lhs.start == rhs.start && lhs.access == rhs.access; }
			// lets upper_bound() look up an address without constructing a
			// temporary range
			friend bool operator<(Addr const& lhs, range const& rhs) { return lhs < rhs.start; }
		};

		std::set<range, std::less<>> m_access_list;
	};

	extern template class filter_impl<std::uint32_t>;
	extern template class filter_impl<ipv6_int>;
	extern template class filter_impl<std::uint16_t>;

	extern template std::vector<ip_range<address_v4>>
	filter_impl<std::uint32_t>::export_filter() const;
	extern template std::vector<ip_range<address_v6>> filter_impl<ipv6_int>::export_filter() const;
	extern template std::vector<ip_range<std::uint16_t>> filter_impl<std::uint16_t>::export_filter() const;
}

// The ``ip_filter`` class is a set of rules that uniquely categorizes all
// ip addresses as allowed or disallowed. The default constructor creates
// a single rule that allows all addresses (0.0.0.0 - 255.255.255.255 for
// the IPv4 range, and the equivalent range covering all addresses for the
// IPv6 range).
//
// A default constructed ip_filter does not filter any address.
//
// .. note::
//    Internally, IPv4 and IPv6 addresses are always kept in separate rule
//    sets. A rule added via ``add_rule()`` is only stored in the IPv4 set
//    when both endpoints of the range are v4-mapped IPv6 addresses
//    (``::ffff:0:0/96``); otherwise it is stored, unmodified, in the IPv6
//    set. Since ``access()`` always looks up a v4-mapped address in the
//    IPv4 set, an IPv6 rule that only partially overlaps
//    ``::ffff:0:0/96`` (for example one covering the entire IPv6 address
//    space) will never affect the result of looking up a v4-mapped
//    address; add the equivalent IPv4 (or fully v4-mapped) rule
//    explicitly if that coverage is required.
//
// this filter cannot be applied to connections whose hostname is resolved
// by a proxy instead of locally (see settings_pack::proxy_hostnames), since
// the target IP is never known to the client in that case.
struct TORRENT_EXPORT ip_filter
{
	ip_filter();
	ip_filter(ip_filter const&);
	ip_filter(ip_filter&&) noexcept;
	ip_filter& operator=(ip_filter const&);
	ip_filter& operator=(ip_filter&&) noexcept;
	~ip_filter();

	// the flags defined for an IP range
	enum access_flags
	{
		// indicates that IPs in this range should not be connected
		// to nor accepted as incoming connections
		blocked = 1
	};

	// returns true if the filter does not contain any rules
	bool empty() const;

	// Adds a rule to the filter. ``first`` and ``last`` defines a range of
	// ip addresses that will be marked with the given flags. The ``flags``
	// can currently be 0, which means allowed, or ``ip_filter::blocked``, which
	// means disallowed.
	//
	// precondition:
	// ``first.is_v4() == last.is_v4()``, and either both or neither of
	// ``first`` and ``last`` are v4-mapped IPv6 addresses. A rule violating
	// this is ignored.
	//
	// postcondition:
	// ``access(x) == flags`` for every ``x`` in the range [``first``, ``last``]
	//
	// This means that in a case of overlapping ranges, the last one applied takes
	// precedence.
	//
	// .. note::
	//    A range is normalized to IPv4 only when both ``first`` and ``last``
	//    are v4-mapped IPv6 addresses (``::ffff:0:0/96``); it is then added
	//    to the IPv4 rules, affecting lookups of both the plain and
	//    v4-mapped form. Any other range that overlaps or straddles
	//    ``::ffff:0:0/96`` is added unmodified as a plain IPv6 rule and is
	//    not split at the boundary; the overlapping portion can never be
	//    matched by access(), since a v4-mapped address is always looked up
	//    in the IPv4 rules. For example, blocking the whole IPv6 range does
	//    not block any IPv4 addresses; add both ranges explicitly if that
	//    is desired.
	void add_rule(address const& first, address const& last, std::uint32_t flags);

	// Returns the access permissions for the given address (``addr``). The permission
	// can currently be 0 or ``ip_filter::blocked``. The complexity of this operation
	// is O(``log`` n), where n is the minimum number of non-overlapping ranges to describe
	// the current filter.
	//
	// .. note::
	//    An IPv4-mapped IPv6 address (``::ffff:0:0/96``) is looked up as its
	//    equivalent IPv4 address, so a rule added for an IPv4 range also
	//    applies when that range is presented in v4-mapped IPv6 form.
	std::uint32_t access(address const& addr) const;

	using filter_tuple_t = std::tuple<std::vector<ip_range<address_v4>>
		, std::vector<ip_range<address_v6>>>;

	// This function will return the current state of the filter in the minimum number of
	// ranges possible. They are sorted from ranges in low addresses to high addresses. Each
	// entry in the returned vector is a range with the access control specified in its
	// ``flags`` field.
	//
	// The return value is a tuple containing two range-lists. One for IPv4 addresses
	// and one for IPv6 addresses. Note that a rule added via add_rule() with a
	// v4-mapped IPv6 range (``::ffff:0:0/96``) is stored, and returned, as an
	// IPv4 range rather than an IPv6 one. Since v4-mapped addresses are
	// never looked up in the IPv6 rules, IPv6 ranges that start or end
	// inside ``::ffff:0:0/96`` are trimmed to exclude it, and ranges
	// entirely inside it are left out.
	filter_tuple_t export_filter() const;

private:
	aux::filter_impl<std::uint32_t> m_filter4;
	aux::filter_impl<aux::ipv6_int> m_filter6;
};

// the port filter maps non-overlapping port ranges to flags. This
// is primarily used to indicate whether a range of ports should
// be connected to or not. The default is to have the full port
// range (0-65535) set to flag 0.
class TORRENT_EXPORT port_filter
{
public:

	port_filter();
	port_filter(port_filter const&);
	port_filter(port_filter&&);
	port_filter& operator=(port_filter const&);
	port_filter& operator=(port_filter&&);
	~port_filter();

	// the defined flags for a port range
	enum access_flags
	{
		// this flag indicates that destination ports in the
		// range should not be connected to
		blocked = 1
	};

	// set the flags for the specified port range (``first``, ``last``) to
	// ``flags`` overwriting any existing rule for those ports. The range
	// is inclusive, i.e. the port ``last`` also has the flag set on it.
	void add_rule(std::uint16_t first, std::uint16_t last, std::uint32_t flags);

	// test the specified port (``port``) for whether it is blocked
	// or not. The returned value is the flags set for this port.
	// see access_flags.
	std::uint32_t access(std::uint16_t port) const;

private:

	aux::filter_impl<std::uint16_t> m_filter;

};

}

#endif
