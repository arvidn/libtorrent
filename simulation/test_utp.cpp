/*

Copyright (c) 2008, Arvid Norberg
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

#include "libtorrent/session.hpp"
#include "libtorrent/settings_pack.hpp"
#include "libtorrent/alert_types.hpp"
#include "libtorrent/time.hpp" // for clock_type
#include "libtorrent/aux_/utp_stream.hpp"
#include "libtorrent/session_stats.hpp"

#include "test.hpp"
#include "utils.hpp"
#include "setup_swarm.hpp"
#include "setup_transfer.hpp" // for addr()
#include "settings.hpp"
#include <algorithm>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "simulator/packet.hpp"
#include "simulator/simulator.hpp"
#include "simulator/sink.hpp"

using namespace lt;

namespace {

struct pppoe_config final : sim::default_config
{
	int path_mtu(address, address) override
	{
		// this is the size left after IP and UDP headers are deducted
		return 1464;
	}
};

std::int64_t metric(std::vector<std::int64_t> const& counters, char const* key)
{
	auto const idx = lt::find_metric_idx(key);
	return (idx < 0) ? -1 : counters[idx];
}

std::vector<std::int64_t> utp_test(sim::configuration& cfg, int send_buffer_size = 0)
{
	sim::simulation sim{cfg};

	std::vector<std::int64_t> cnt;

	setup_swarm(2, swarm_test::upload | swarm_test::large_torrent | swarm_test::no_auto_stop, sim
		// add session
		, [&](lt::settings_pack& pack) {
		// force uTP connection
			utp_only(pack);
			if (send_buffer_size != 0)
				pack.set_int(settings_pack::send_socket_buffer_size, send_buffer_size);
		}
		// add torrent
		, [](lt::add_torrent_params& params) {
			params.flags |= torrent_flags::seed_mode;
		}
		// on alert
		, [&](lt::alert const* a, lt::session& ses) {
			if (auto ss = alert_cast<session_stats_alert>(a))
				cnt.assign(ss->counters().begin(), ss->counters().end());
		}
		// terminate
		, [&](int const ticks, lt::session& s) -> bool
		{
			if (ticks == 100)
				s.post_session_stats();

			if (ticks > 100)
			{
				if (is_seed(s)) return true;

				TEST_ERROR("timeout");
				return true;
			}
			return false;
		});
	return cnt;
}
}

namespace {

// records the size of the large UDP packets passing through
struct size_recorder final : sim::sink
{
	void incoming_packet(sim::aux::packet p) override
	{
		int const size = int(p.buffer.size());
		// ignore ACKs, requests and other small messages
		if (size >= 500) sizes.emplace_back(lt::clock_type::now(), size);
		sim::forward_packet(std::move(p));
	}
	std::string label() const override { return "size recorder"; }

	std::vector<std::pair<lt::time_point, int>> sizes;
};

// The path is changed 2 seconds after the first large packet. By then the search
// for the MTU is done, and about half of the payload is left to send.
// The simulator silently drops packets with the DF flag that are larger than
// path_mtu(), and uTP only sets that flag on MTU probes.
struct changing_path_config : sim::default_config
{
	// session 0 is the one uploading
	sim::route channel_route(address const src, address const dst) override
	{
		sim::route r;
		if (src == addr("50.0.0.1")) r.append(m_recorder);
		return r.append(sim::default_config::channel_route(src, dst));
	}

	int path_mtu(address const src, address const dst) override
	{
		if (src == addr("50.0.0.1") && !m_recorder->sizes.empty())
		{
			auto const elapsed = lt::clock_type::now() - change_time();
			if (elapsed >= lt::seconds(0)) return changed_mtu(elapsed);
		}
		return sim::default_config::path_mtu(src, dst);
	}

	virtual int changed_mtu(lt::time_duration elapsed) = 0;

	// the sizes of the packets sent before and after the change
	std::vector<int> before() const { return sizes(false); }
	std::vector<int> after() const { return sizes(true); }

private:
	lt::time_point change_time() const
	{ return m_recorder->sizes.front().first + lt::seconds(2); }

	std::vector<int> sizes(bool const changed) const
	{
		std::vector<int> ret;
		for (auto const& s : m_recorder->sizes)
			if ((s.first >= change_time()) == changed) ret.push_back(s.second);
		return ret;
	}

	std::shared_ptr<size_recorder> m_recorder = std::make_shared<size_recorder>();
};

// all probes sent in the first 50 ms of every 500 ms are lost. There's at most
// one probe per round-trip, which takes more than 60 ms, so this is never more
// than one in a row
struct probe_loss_config final : changing_path_config
{
	int changed_mtu(lt::time_duration const elapsed) override
	{
		return lt::total_milliseconds(elapsed) % 500 < 50 ? 0 : 1475;
	}
};

struct smaller_mtu_config final : changing_path_config
{
	int changed_mtu(lt::time_duration) override { return 1200; }
};

} // anonymous namespace

// once the MTU is known, probes of that size keep being sent. Losing one of them
// is ordinary packet loss and must not make the packets smaller
TORRENT_TEST(utp_probe_lost_by_chance)
{
	probe_loss_config cfg;
	std::vector<std::int64_t> const cnt = utp_test(cfg);

	std::vector<int> const before = cfg.before();
	std::vector<int> const after = cfg.after();
	TEST_CHECK(!before.empty());
	TEST_CHECK(after.size() > 100);
	if (before.empty() || after.empty()) return;

	// make sure probes were in fact lost
	TEST_CHECK(metric(cnt, "utp.utp_packet_resend") > 0);

	// allow for the last steps of the search, and for some packets not being
	// filled
	int const full_size = *std::max_element(before.begin(), before.end()) - 16;
	auto const num_full = std::count_if(after.begin(), after.end()
		, [=](int const s) { return s >= full_size; });
	TEST_CHECK(num_full > std::ptrdiff_t(after.size()) * 9 / 10);
}

// if the path MTU gets smaller while the connection is up, every probe is lost,
// and the packets do become smaller
TORRENT_TEST(utp_path_mtu_reduced)
{
	smaller_mtu_config cfg;
	utp_test(cfg);

	std::vector<int> const before = cfg.before();
	std::vector<int> const after = cfg.after();
	TEST_CHECK(!before.empty());
	TEST_CHECK(after.size() > 100);
	if (before.empty() || after.size() < 50) return;

	TEST_CHECK(*std::max_element(before.begin(), before.end()) > 1200);

	// lost probes are resent without the DF flag, those are still larger
	auto const num_small = std::count_if(after.end() - 50, after.end()
		, [](int const s) { return s <= 1200; });
	TEST_CHECK(num_small >= 40);
}

// TODO: 3 simulate non-congestive packet loss
// TODO: 3 simulate unpredictable latencies
// TODO: 3 simulate proper (taildrop) queues (perhaps even RED and BLUE)

// The counters checked by these tests are proxies for the expected behavior. If
// they change, ensure the utp log and graph plot by parse_utp_log.py look good
// still!

TORRENT_TEST(utp_pmtud)
{
#if TORRENT_UTP_LOG
	lt::aux::set_utp_stream_logging(true);
#endif

	pppoe_config cfg;

	std::vector<std::int64_t> cnt = utp_test(cfg);

	// This is the one MTU probe that's lost. Note that fast-retransmit packets
	// (nor MTU-probes) are treated as congestion. Only packets treated as
	// congestion count as utp_packet_loss.
	TEST_EQUAL(metric(cnt, "utp.utp_fast_retransmit"), 2);
	TEST_EQUAL(metric(cnt, "utp.utp_packet_resend"), 2);

	TEST_EQUAL(metric(cnt, "utp.utp_packet_loss"), 0);

	TEST_EQUAL(metric(cnt, "utp.utp_timeout"), 0);

	TEST_EQUAL(metric(cnt, "utp.utp_packets_in"), 613);
	TEST_EQUAL(metric(cnt, "utp.utp_payload_pkts_in"), 23);

	TEST_EQUAL(metric(cnt, "utp.utp_packets_out"), 613);

	// we don't expect any invalid packets, since we're talking to ourself
	TEST_EQUAL(metric(cnt, "utp.utp_invalid_pkts_in"), 0);
	TEST_EQUAL(metric(cnt, "utp.utp_redundant_pkts_in"), 0);
}

TORRENT_TEST(utp_plain)
{
#if TORRENT_UTP_LOG
	lt::aux::set_utp_stream_logging(true);
#endif

	// the available bandwidth is so high the test never bumps up against it
	sim::default_config cfg;

	std::vector<std::int64_t> cnt = utp_test(cfg);

	TEST_EQUAL(metric(cnt, "utp.utp_packet_loss"), 0);
	TEST_EQUAL(metric(cnt, "utp.utp_timeout"), 0);
	TEST_EQUAL(metric(cnt, "utp.utp_fast_retransmit"), 0);
	TEST_EQUAL(metric(cnt, "utp.utp_packet_resend"), 0);

	TEST_EQUAL(metric(cnt, "utp.utp_packets_in"), 611);
	TEST_EQUAL(metric(cnt, "utp.utp_payload_pkts_in"), 23);

	TEST_EQUAL(metric(cnt, "utp.utp_packets_out"), 609);

	// we don't expect any invalid packets, since we're talking to ourself
	TEST_EQUAL(metric(cnt, "utp.utp_invalid_pkts_in"), 0);
	TEST_EQUAL(metric(cnt, "utp.utp_redundant_pkts_in"), 0);
}

TORRENT_TEST(utp_buffer_bloat)
{
#if TORRENT_UTP_LOG
	lt::aux::set_utp_stream_logging(true);
#endif

	// 50 kB/s, 500 kB send buffer size. That's 10 seconds
	dsl_config cfg(50, 500000);

	std::vector<std::int64_t> cnt = utp_test(cfg);

	TEST_EQUAL(metric(cnt, "utp.utp_packet_loss"), 0);
	TEST_EQUAL(metric(cnt, "utp.utp_timeout"), 0);
	TEST_EQUAL(metric(cnt, "utp.utp_fast_retransmit"), 0);
	TEST_EQUAL(metric(cnt, "utp.utp_packet_resend"), 0);

	TEST_EQUAL(metric(cnt, "utp.utp_samples_above_target"), 426);
	TEST_EQUAL(metric(cnt, "utp.utp_samples_below_target"), 155);

	TEST_EQUAL(metric(cnt, "utp.utp_packets_in"), 646);
	TEST_EQUAL(metric(cnt, "utp.utp_payload_pkts_in"), 62);

	TEST_EQUAL(metric(cnt, "utp.utp_packets_out"), 645);

	// we don't expect any invalid packets, since we're talking to ourself
	TEST_EQUAL(metric(cnt, "utp.utp_invalid_pkts_in"), 0);
	TEST_EQUAL(metric(cnt, "utp.utp_redundant_pkts_in"), 0);
}

// low bandwidth limit, but virtually no buffer
TORRENT_TEST(utp_straw)
{
#if TORRENT_UTP_LOG
	lt::aux::set_utp_stream_logging(true);
#endif

	// 50 kB/s, 500 kB send buffer size. That's 10 seconds
	dsl_config cfg(50, 1500);

	std::vector<std::int64_t> cnt = utp_test(cfg);

	TEST_EQUAL(metric(cnt, "utp.utp_packet_loss"), 72);
	TEST_EQUAL(metric(cnt, "utp.utp_timeout"), 27);
	TEST_EQUAL(metric(cnt, "utp.utp_fast_retransmit"), 80);
	TEST_EQUAL(metric(cnt, "utp.utp_packet_resend"), 142);

	TEST_EQUAL(metric(cnt, "utp.utp_samples_above_target"), 0);
	TEST_EQUAL(metric(cnt, "utp.utp_samples_below_target"), 358);

	TEST_EQUAL(metric(cnt, "utp.utp_packets_in"), 413);
	TEST_EQUAL(metric(cnt, "utp.utp_payload_pkts_in"), 54);

	TEST_EQUAL(metric(cnt, "utp.utp_packets_out"), 556);

	// we don't expect any invalid packets, since we're talking to ourself
	TEST_EQUAL(metric(cnt, "utp.utp_invalid_pkts_in"), 0);
	TEST_EQUAL(metric(cnt, "utp.utp_redundant_pkts_in"), 0);
}

TORRENT_TEST(utp_small_kernel_send_buf)
{
#if TORRENT_UTP_LOG
	lt::aux::set_utp_stream_logging(true);
#endif

	dsl_config cfg(50000, 1000000, lt::milliseconds(10));

	std::vector<std::int64_t> cnt = utp_test(cfg, 5000);

	TEST_EQUAL(metric(cnt, "utp.utp_packet_loss"), 0);
	TEST_EQUAL(metric(cnt, "utp.utp_timeout"), 0);
	TEST_EQUAL(metric(cnt, "utp.utp_fast_retransmit"), 0);
	TEST_EQUAL(metric(cnt, "utp.utp_packet_resend"), 138);

	TEST_EQUAL(metric(cnt, "utp.utp_samples_above_target"), 0);
	TEST_EQUAL(metric(cnt, "utp.utp_samples_below_target"), 589);

	TEST_EQUAL(metric(cnt, "utp.utp_packets_in"), 609);
	TEST_EQUAL(metric(cnt, "utp.utp_payload_pkts_in"), 16);

	TEST_EQUAL(metric(cnt, "utp.utp_packets_out"), 607);

	// we don't expect any invalid packets, since we're talking to ourself
	TEST_EQUAL(metric(cnt, "utp.utp_invalid_pkts_in"), 0);
	TEST_EQUAL(metric(cnt, "utp.utp_redundant_pkts_in"), 0);
}

