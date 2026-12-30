/*

Copyright (c) 2015-2017, Steven Siloti
Copyright (c) 2016-2018, Alden Torres
Copyright (c) 2020, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_IP_HELPERS_HPP_INCLUDED
#define TORRENT_IP_HELPERS_HPP_INCLUDED

#include "libtorrent/config.hpp"
#include "libtorrent/address.hpp"
#include "libtorrent/string_view.hpp"
#include "libtorrent/aux_/export.hpp"

namespace libtorrent {
namespace aux {

TORRENT_EXTRA_EXPORT address normalize_address(address const& a);
TORRENT_EXTRA_EXPORT bool is_global(address const& a);
TORRENT_EXTRA_EXPORT bool is_loopback(address const& a);
TORRENT_EXTRA_EXPORT bool is_local(address const& a);
TORRENT_EXTRA_EXPORT bool is_link_local(address const& addr);
TORRENT_EXTRA_EXPORT bool is_teredo(address const& addr);
TORRENT_EXTRA_EXPORT bool is_ip_address(std::string const& host);

// returns true if connecting to this address reaches the local host. This is
// the case for loopback addresses as well as the unspecified address (0.0.0.0
// or ::), which connect() treats as the local host on Linux and some other
// systems
TORRENT_EXTRA_EXPORT bool is_local_host(address const& a);

// returns true if a request for this URL path may be sent to the local host
// with ssrf_mitigation enabled. This is mitigation for Server Side Request
// Forgery: any tracker announce to the local host needs to look like a
// standard BitTorrent announce. Anything after "/announce" (and before the
// query string or fragment) that could introduce a path separator, like
// "/../", a backslash or a percent-encoding, could make the server resolve it
// to a different path
TORRENT_EXTRA_EXPORT bool is_local_host_path(string_view path);

// whether two IPv6 addresses share a /56, the unit used to bound how many
// peer list entries one network can claim
TORRENT_EXTRA_EXPORT bool same_v6_prefix(
	address_v6::bytes_type const& a, address_v6::bytes_type const& b);

// internal
template <typename Endpoint>
bool is_v4(Endpoint const& ep)
{
	return ep.protocol() == Endpoint::protocol_type::v4();
}
	template <typename Endpoint>
	bool is_v6(Endpoint const& ep)
	{
		return ep.protocol() == Endpoint::protocol_type::v6();
	}

	TORRENT_EXTRA_EXPORT address ensure_v6(address const& a);

}
}

#endif
