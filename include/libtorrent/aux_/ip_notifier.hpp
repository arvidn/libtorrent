/*

Copyright (c) 2016, Steven Siloti
Copyright (c) 2017, Alden Torres
Copyright (c) 2017, 2019-2020, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_IP_NOTIFIER_HPP_INCLUDED
#define TORRENT_IP_NOTIFIER_HPP_INCLUDED

#include <functional>
#include <memory>

#include "libtorrent/error_code.hpp"
#include "libtorrent/io_context.hpp"
#include "libtorrent/span.hpp"

namespace libtorrent { namespace aux {

	struct TORRENT_EXTRA_EXPORT ip_change_notifier
	{
		// cb will be invoked when a change is detected in the
		// system's IP addresses, or (on Linux) when a network interface is
		// brought up
		virtual void async_wait(std::function<void(error_code const&)> cb) = 0;
		virtual void cancel() = 0;

		virtual ~ip_change_notifier() {}
	};

	TORRENT_EXTRA_EXPORT std::unique_ptr<ip_change_notifier> create_ip_notifier(io_context& ios);

#if TORRENT_USE_NETLINK && !defined TORRENT_BUILD_SIMULATOR
	// returns true if any of the netlink messages in the buffer may affect the
	// set of addresses we can listen on. i.e. an address was added or removed,
	// or an interface was brought up
	TORRENT_EXTRA_EXPORT bool is_ip_change(span<char const> buf);
#endif
}}

#endif
