/*

Copyright (c) 2026, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "test.hpp"
#include "libtorrent/aux_/pex_rate_limit.hpp"

using namespace lt;
using namespace std::chrono_literals;

namespace {

time_point const start = time_point(1000s);

// returns the 1-based index of the message that tripped the limit, or 0 if
// none did
int send(aux::pex_rate_limit& rl, time_point& t, int const count, time_duration const interval)
{
	for (int i = 1; i <= count; ++i)
	{
		t += interval;
		if (rl.incoming(t))
			return i;
	}
	return 0;
}

}

TORRENT_TEST(initial_burst)
{
	// the first 6 messages are always tolerated, to allow for a rate limited
	// connection delivering them back to back
	aux::pex_rate_limit rl;
	time_point t = start;
	TEST_EQUAL(send(rl, t, 10, 0s), 7);
}

TORRENT_TEST(initial_too_fast)
{
	aux::pex_rate_limit rl;
	time_point t = start;
	TEST_EQUAL(send(rl, t, 10, 9s), 7);
}

TORRENT_TEST(at_limit)
{
	aux::pex_rate_limit rl;
	time_point t = start;
	TEST_EQUAL(send(rl, t, 100, 10s), 0);
}

TORRENT_TEST(normal_rate)
{
	aux::pex_rate_limit rl;
	time_point t = start;
	TEST_EQUAL(send(rl, t, 100, 60s), 0);
}

TORRENT_TEST(burst_after_normal_rate)
{
	aux::pex_rate_limit rl;
	time_point t = start;
	TEST_EQUAL(send(rl, t, 20, 60s), 0);
	TEST_EQUAL(send(rl, t, 20, 0s), 10);
}

TORRENT_TEST(burst_after_long_silence)
{
	// a long quiet period must not allow a larger burst than a steady
	// normal rate does
	auto const burst_after_gap = [](time_duration const gap) {
		aux::pex_rate_limit rl;
		time_point t = start;
		TEST_EQUAL(send(rl, t, 20, 60s), 0);
		t += gap;
		return send(rl, t, 40, 0s);
	};
	int const normal = burst_after_gap(60s);
	TEST_CHECK(normal > 0);
	TEST_EQUAL(burst_after_gap(24h), normal);
}

TORRENT_TEST(sustained_too_fast_after_normal_rate)
{
	aux::pex_rate_limit rl;
	time_point t = start;
	TEST_EQUAL(send(rl, t, 20, 60s), 0);
	TEST_CHECK(send(rl, t, 100, 5s) > 0);
}
