/*

Copyright (c) 2026, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_PEX_RATE_LIMIT_HPP_INCLUDED
#define TORRENT_PEX_RATE_LIMIT_HPP_INCLUDED

#include <algorithm>

#include "libtorrent/time.hpp"
#include "libtorrent/aux_/sliding_average.hpp"

namespace libtorrent::aux {

// detects peers flooding us with PEX messages, based on an exponential moving
// average of the interval between messages. BEP 11 allows one message per
// minute, so a 10 second limit leaves ample margin for jitter without having
// to tolerate bursts.
struct pex_rate_limit
{
	// returns true if the message received at now exceeds the allowed rate
	bool incoming(time_point const now)
	{
		using namespace std::chrono_literals;
		constexpr auto min_interval = 10s;

		if (m_last_msg != min_time())
		{
			// a long quiet period must not buy a long burst later. Capping at
			// window_size * min_interval never affects the outcome while the
			// window is filling up, since any such interval alone satisfies
			// the limit.
			auto const interval =
				std::min(now - m_last_msg, time_duration(min_interval * window_size));
			m_interval.add_sample(int(total_milliseconds(interval)));
		}
		m_last_msg = now;

		return m_interval.num_samples() >= window_size
			&& m_interval.mean() < total_milliseconds(min_interval);
	}

private:
	static constexpr int window_size = 6;

	time_point m_last_msg = min_time();

	// milliseconds between messages
	sliding_average<int, window_size> m_interval;
};

}

#endif
