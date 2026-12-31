/*

Copyright (c) 2017, 2019-2020, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_DEFERRED_HANDLER_HPP
#define TORRENT_DEFERRED_HANDLER_HPP

#include "libtorrent/assert.hpp"
#include "libtorrent/io_context.hpp"

#include <type_traits>
#include <utility>

namespace libtorrent { namespace aux {

template <typename Handler>
struct handler_wrapper
{
	template <typename H>
	handler_wrapper(bool& in_flight, H&& h)
		: m_handler(std::forward<H>(h))
		, m_in_flight(in_flight)
	{}

	template <typename... Args>
	void operator()(Args&&... a)
	{
		TORRENT_ASSERT(m_in_flight);
		m_in_flight = false;
		m_handler(std::forward<Args>(a)...);
	}

	// forward allocator to the underlying handler's
	using allocator_type = typename Handler::allocator_type;

	allocator_type get_allocator() const noexcept
	{ return m_handler.get_allocator(); }

private:
	Handler m_handler;
	bool& m_in_flight;
};

template <typename Handler, typename = void>
struct has_allocator : std::false_type
{};

template <typename Handler>
struct has_allocator<Handler, std::void_t<typename Handler::allocator_type>> : std::true_type
{};

struct deferred_handler
{
	template <typename Handler>
	void post_deferred(lt::io_context& ios, Handler&& h)
	{
		if (m_in_flight) return;
		m_in_flight = true;
		if constexpr (has_allocator<std::decay_t<Handler>>::value)
		{
			post(
				ios, handler_wrapper<std::decay_t<Handler>>(m_in_flight, std::forward<Handler>(h)));
		}
		else
		{
			post(ios, [&in_flight = m_in_flight, fun = std::forward<Handler>(h)]() mutable {
				TORRENT_ASSERT(in_flight);
				in_flight = false;
				fun();
			});
		}
	}
private:
	bool m_in_flight = false;
};

}}
#endif
