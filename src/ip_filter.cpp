/*

Copyright (c) 2005-2007, 2016-2017, 2019-2020, Arvid Norberg
Copyright (c) 2017-2018, 2020, Alden Torres
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include <cstring> // for memcpy
#include <iterator> // for next

#include "libtorrent/ip_filter.hpp"
#include "libtorrent/assert.hpp"
#include "libtorrent/aux_/ip_helpers.hpp"
#include "libtorrent/aux_/byteswap.hpp"
#include "libtorrent/aux_/io_bytes.hpp"

namespace libtorrent {

namespace {

// this is on the lookup path. Reading the bytes one at a time with
// read_uint64() isn't turned into a byte swap by GCC here, since the bytes
// are held in registers
aux::ipv6_int to_int(address_v6 const& addr)
{
	auto const bytes = addr.to_bytes();
	// TODO: use std::bit_cast instead of memcpy() once this is merged into master
	std::uint64_t high;
	std::uint64_t low;
	std::memcpy(&high, bytes.data(), sizeof(high));
	std::memcpy(&low, bytes.data() + sizeof(high), sizeof(low));
	return {aux::big_endian_to_host(high), aux::big_endian_to_host(low)};
}

constexpr aux::ipv6_int v4_mapped_first{0, 0xffff00000000};
constexpr aux::ipv6_int v4_mapped_last{0, 0xffffffffffff};

address_v4 to_external(std::uint32_t const addr) { return address_v4(addr); }

address_v6 to_external(aux::ipv6_int const& addr)
{
	address_v6::bytes_type bytes;
	auto it = bytes.begin();
	aux::write_uint64(addr.first, it);
	aux::write_uint64(addr.second, it);
	return address_v6(bytes);
}

std::uint16_t to_external(std::uint16_t const port) { return port; }
} // anonymous namespace

	ip_filter::ip_filter() = default;
	ip_filter::ip_filter(ip_filter const&) = default;
	ip_filter::ip_filter(ip_filter&&) noexcept = default;
	ip_filter& ip_filter::operator=(ip_filter const&) = default;
	ip_filter& ip_filter::operator=(ip_filter&&) noexcept = default;
	ip_filter::~ip_filter() = default;

	bool ip_filter::empty() const { return m_filter4.empty() && m_filter6.empty(); }

	void ip_filter::add_rule(address const& first, address const& last, std::uint32_t const flags)
	{
		address const a = aux::normalize_address(first);
		address const b = aux::normalize_address(last);

		if (first.is_v4() != last.is_v4() || a.is_v4() != b.is_v4())
			return;

		if (a.is_v4())
		{
			m_filter4.add_rule(a.to_v4().to_uint(), b.to_v4().to_uint(), flags);
			return;
		}

		m_filter6.add_rule(to_int(first.to_v6()), to_int(last.to_v6()), flags);
	}

	std::uint32_t ip_filter::access(address const& addr) const
	{
		address const a = aux::normalize_address(addr);
		if (a.is_v4())
			return m_filter4.access(a.to_v4().to_uint());
		return m_filter6.access(to_int(a.to_v6()));
	}

	ip_filter::filter_tuple_t ip_filter::export_filter() const
	{
		// access() never looks up v4-mapped addresses in m_filter6. Leaving
		// that block out keeps every exported range a valid add_rule() input,
		// rather than one mixing a v4-mapped and a non-mapped endpoint.
		// Merging neighbors across it makes the export independent of the
		// unreachable rules inside it
		std::vector<ip_range<address_v6>> v6;
		for (auto r : m_filter6.export_filter<address_v6>())
		{
			bool const first_mapped = r.first.is_v4_mapped();
			bool const last_mapped = r.last.is_v4_mapped();
			if (first_mapped && last_mapped)
				continue;
			if (!v6.empty() && v6.back().flags == r.flags)
			{
				v6.back().last = r.last;
				continue;
			}
			if (first_mapped)
				r.first = to_external(aux::plus_one(v4_mapped_last));
			if (last_mapped)
				r.last = to_external(aux::minus_one(v4_mapped_first));
			v6.push_back(r);
		}
		return std::make_tuple(m_filter4.export_filter<address_v4>(), std::move(v6));
	}

	port_filter::port_filter() = default;
	port_filter::port_filter(port_filter const&) = default;
	port_filter::port_filter(port_filter&&) = default;
	port_filter& port_filter::operator=(port_filter const&) = default;
	port_filter& port_filter::operator=(port_filter&&) = default;
	port_filter::~port_filter() = default;

	void port_filter::add_rule(std::uint16_t first, std::uint16_t last, std::uint32_t flags)
	{
		m_filter.add_rule(first, last, flags);
	}

	std::uint32_t port_filter::access(std::uint16_t port) const
	{
		return m_filter.access(port);
	}

namespace aux {

	template <typename Addr>
	Addr zero()
	{
		Addr zero;
		std::fill(zero.begin(), zero.end(), static_cast<typename Addr::value_type>(0));
		return zero;
	}

	template <typename Addr>
	Addr plus_one(Addr const& a)
	{
		Addr tmp(a);
		for (int i = int(tmp.size()) - 1; i >= 0; --i)
		{
			auto& t = tmp[std::size_t(i)];
			if (t < (std::numeric_limits<typename Addr::value_type>::max)())
			{
				t += 1;
				break;
			}
			t = 0;
		}
		return tmp;
	}

	template <typename Addr>
	Addr minus_one(Addr const& a)
	{
		Addr tmp(a);
		for (int i = int(tmp.size()) - 1; i >= 0; --i)
		{
			auto& t = tmp[std::size_t(i)];
			if (t > 0)
			{
				t -= 1;
				break;
			}
			t = (std::numeric_limits<typename Addr::value_type>::max)();
		}
		return tmp;
	}

	template <typename Addr>
	Addr max_addr()
	{
		Addr tmp;
		std::fill(tmp.begin(), tmp.end()
			, (std::numeric_limits<typename Addr::value_type>::max)());
		return tmp;
	}

#ifdef _MSC_VER
#define EXPORT_INST TORRENT_EXTRA_EXPORT
#else
#define EXPORT_INST
#endif

	template EXPORT_INST address_v4::bytes_type minus_one<address_v4::bytes_type>(address_v4::bytes_type const&);
	template EXPORT_INST address_v6::bytes_type minus_one<address_v6::bytes_type>(address_v6::bytes_type const&);
	template EXPORT_INST address_v4::bytes_type plus_one<address_v4::bytes_type>(address_v4::bytes_type const&);
	template EXPORT_INST address_v6::bytes_type plus_one<address_v6::bytes_type>(address_v6::bytes_type const&);
	template EXPORT_INST address_v4::bytes_type zero<address_v4::bytes_type>();
	template EXPORT_INST address_v6::bytes_type zero<address_v6::bytes_type>();
	template EXPORT_INST address_v4::bytes_type max_addr<address_v4::bytes_type>();
	template EXPORT_INST address_v6::bytes_type max_addr<address_v6::bytes_type>();

	template <typename Addr>
	filter_impl<Addr>::filter_impl()
	{
		// make the entire ip-range non-blocked
		m_access_list.insert(range(zero<Addr>(), 0));
	}

	template <typename Addr>
	bool filter_impl<Addr>::empty() const
	{
		return m_access_list.empty()
			|| (m_access_list.size() == 1 && *m_access_list.begin() == range(zero<Addr>(), 0));
	}

	template <typename Addr>
	void filter_impl<Addr>::add_rule(Addr first, Addr last, std::uint32_t const flags)
	{
		TORRENT_ASSERT(!m_access_list.empty());
		TORRENT_ASSERT(first < last || first == last);

		auto i = m_access_list.upper_bound(first);
		auto j = m_access_list.upper_bound(last);

		if (i != m_access_list.begin()) --i;

		TORRENT_ASSERT(j != m_access_list.begin());
		TORRENT_ASSERT(j != i);

		std::uint32_t first_access = i->access;
		std::uint32_t last_access = std::prev(j)->access;

		if (i->start != first && first_access != flags)
		{
			i = m_access_list.insert(i, range(first, flags));
		}
		else if (i != m_access_list.begin() && std::prev(i)->access == flags)
		{
			--i;
			first_access = i->access;
		}
		TORRENT_ASSERT(!m_access_list.empty());
		TORRENT_ASSERT(i != m_access_list.end());

		if (i != j) m_access_list.erase(std::next(i), j);
		if (i->start == first)
		{
			// This is an optimization over erasing and inserting a new element
			// here.
			// this const-cast is OK because we know that the new
			// start address will keep the set correctly ordered
			const_cast<Addr&>(i->start) = first;
			const_cast<std::uint32_t&>(i->access) = flags;
		}
		else if (first_access != flags)
		{
			m_access_list.insert(i, range(first, flags));
		}

		if ((j != m_access_list.end()
				&& minus_one(j->start) != last)
			|| (j == m_access_list.end()
				&& last != max_addr<Addr>()))
		{
			TORRENT_ASSERT(j == m_access_list.end() || last < minus_one(j->start));
			if (last_access != flags)
				j = m_access_list.insert(j, range(plus_one(last), last_access));
		}

		if (j != m_access_list.end() && j->access == flags) m_access_list.erase(j);
		TORRENT_ASSERT(!m_access_list.empty());
	}

	template <typename Addr>
	std::uint32_t filter_impl<Addr>::access(Addr const& addr) const
	{
		TORRENT_ASSERT(!m_access_list.empty());
		auto i = m_access_list.upper_bound(addr);
		if (i != m_access_list.begin()) --i;
		TORRENT_ASSERT(i != m_access_list.end());
		TORRENT_ASSERT(i->start <= addr && (std::next(i) == m_access_list.end()
			|| addr < std::next(i)->start));
		return i->access;
	}

	template <typename Addr>
	template <typename ExternalAddressType>
	std::vector<ip_range<ExternalAddressType>> filter_impl<Addr>::export_filter() const
	{
		std::vector<ip_range<ExternalAddressType>> ret;
		ret.reserve(m_access_list.size());

		for (auto i = m_access_list.begin()
			, end(m_access_list.end()); i != end;)
		{
			ip_range<ExternalAddressType> r;
			r.first = to_external(i->start);
			r.flags = i->access;

			++i;
			if (i == end)
				r.last = to_external(max_addr<Addr>());
			else
				r.last = to_external(minus_one(i->start));

			ret.push_back(r);
		}
		return ret;
	}

	template class EXPORT_INST filter_impl<std::uint32_t>;
	template class EXPORT_INST filter_impl<ipv6_int>;
	template class EXPORT_INST filter_impl<std::uint16_t>;

	template EXPORT_INST std::vector<ip_range<address_v4>>
	filter_impl<std::uint32_t>::export_filter() const;
	template EXPORT_INST std::vector<ip_range<address_v6>>
	filter_impl<ipv6_int>::export_filter() const;
	template EXPORT_INST std::vector<ip_range<std::uint16_t>> filter_impl<std::uint16_t>::export_filter() const;

#undef EXPORT_INST

} // namespace aux
}
