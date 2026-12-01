/*

Copyright (c) 2016, 2021, Alden Torres
Copyright (c) 2016-2021, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "setup_swarm.hpp"
#include "test.hpp"
#include "create_torrent.hpp"
#include "bittorrent_peer.hpp"
#include "settings.hpp"
#include "utils.hpp"
#include "simulator/utils.hpp"
#include "setup_transfer.hpp" // for addr()

#include "libtorrent/alert.hpp"
#include "libtorrent/alert_types.hpp"
#include "libtorrent/session.hpp"
#include "libtorrent/session_stats.hpp"
#include "libtorrent/io_context.hpp"
#include "libtorrent/torrent_info.hpp"
#include "libtorrent/aux_/deadline_timer.hpp"
#include "libtorrent/ip_filter.hpp"
#include "libtorrent/peer_info.hpp"

#include <algorithm>
#include <memory>
#include <numeric>
#include <random>

using namespace lt;

struct choke_state
{
	choke_state() : unchoke_duration(lt::seconds(0)), choked(true) {}
	lt::time_duration unchoke_duration;
	lt::time_point last_unchoke;
	bool choked;
};

TORRENT_TEST(optimistic_unchoke)
{
	int const num_nodes = 20;
	lt::time_duration const test_duration
		= lt::seconds(num_nodes * 90);

	dsl_config network_cfg;
	sim::simulation sim{network_cfg};

	io_context ios(sim, addr("50.1.0.0"));
	lt::time_point start_time(lt::clock_type::now());

	lt::add_torrent_params atp = ::create_torrent(0);
	atp.flags &= ~torrent_flags::auto_managed;
	atp.flags &= ~torrent_flags::paused;

	lt::settings_pack pack = settings();
	// only allow an optimistic unchoke slot
	pack.set_int(settings_pack::unchoke_slots_limit, 1);
	pack.set_int(settings_pack::num_optimistic_unchoke_slots, 1);
	pack.set_int(settings_pack::peer_timeout, 9999);

	std::vector<choke_state> peer_choke_state(num_nodes);

	session_proxy proxy;

	auto ses = std::make_shared<lt::session>(pack, ios);
	ses->async_add_torrent(atp);

	std::vector<std::shared_ptr<sim::asio::io_context>> io_context;
	std::vector<std::shared_ptr<peer_conn>> peers;

	print_alerts(*ses);

	sim::timer t(sim, lt::milliseconds(1), [&](boost::system::error_code const&)
	{
		for (int i = 0; i < num_nodes; ++i)
		{
			// create a new io_context
			char ep[30];
			std::snprintf(ep, sizeof(ep), "50.0.%d.%d", (i + 1) >> 8, (i + 1) & 0xff);
			io_context.push_back(std::make_shared<sim::asio::io_context>(
				sim, addr(ep)));
			peers.push_back(std::make_shared<peer_conn>(*io_context.back()
				, [&,i](int msg, char const* /* buf */, int /* len */)
				{
					choke_state& cs = peer_choke_state[i];
					if (msg == 0)
					{
						// choke
						if (!cs.choked)
						{
							cs.choked = true;
							cs.unchoke_duration += lt::clock_type::now() - cs.last_unchoke;
						}
					}
					else if (msg == 1)
					{
						// unchoke
						if (cs.choked)
						{
							cs.choked = false;
							cs.last_unchoke = lt::clock_type::now();
						}
					}
					else
					{
						return;
					}

					char const* msg_str[] = {"choke", "unchoke"};

					lt::time_duration d = lt::clock_type::now() - start_time;
					std::uint32_t const millis = std::uint32_t(
						lt::duration_cast<lt::milliseconds>(d).count());
					printf("\x1b[35m%4u.%03u: [%d] %s (%d ms)\x1b[0m\n"
						, millis / 1000, millis % 1000, i, msg_str[msg]
						, int(lt::duration_cast<lt::milliseconds>(cs.unchoke_duration).count()));
				}
				, *atp.ti
				, tcp::endpoint(addr("50.1.0.0"), 6881)
				, peer_conn::peer_mode_t::idle));
		}
	});

	sim::timer t2(sim, test_duration, [&](boost::system::error_code const&)
	{
		for (auto& p : peers)
		{
			p->abort();
		}
		proxy = ses->abort();
		ses.reset();
	});

	sim.run();

	std::int64_t const duration_ms = lt::duration_cast<lt::milliseconds>(test_duration).count();
	std::int64_t const average_unchoke_time = duration_ms / num_nodes;
	printf("EXPECT: %" PRId64 " ms\n", average_unchoke_time);
	for (auto& cs : peer_choke_state)
	{
		if (!cs.choked)
		{
			cs.choked = true;
			cs.unchoke_duration += lt::clock_type::now() - cs.last_unchoke;
		}
		std::int64_t const unchoke_duration = lt::duration_cast<lt::milliseconds>(cs.unchoke_duration).count();
		printf("%" PRId64 " ms\n", unchoke_duration);
		TEST_CHECK(std::abs(unchoke_duration - average_unchoke_time) < 1500);
	}
}

namespace {

// returns the number of peers that rank within the regular unchoke slots, but
// are choked anyway
int choked_top_peers(std::uint32_t const seed)
{
	int const num_nodes = 20;
	int const unchoke_slots = 8;
	// one of the slots is used for the optimistic unchoke
	int const regular_slots = unchoke_slots - 1;

	// give every peer its own upload priority, in an order unrelated to the
	// order they connect in
	std::vector<int> priority(num_nodes);
	std::iota(priority.begin(), priority.end(), 2);
	std::shuffle(priority.begin(), priority.end(), std::mt19937(seed));

	dsl_config network_cfg;
	sim::simulation sim{network_cfg};

	io_context ios(sim, addr("50.1.0.0"));

	lt::add_torrent_params atp = ::create_torrent(0);
	atp.flags &= ~torrent_flags::auto_managed;
	atp.flags &= ~torrent_flags::paused;

	lt::settings_pack pack = settings();
	pack.set_int(settings_pack::unchoke_slots_limit, unchoke_slots);
	pack.set_int(settings_pack::num_optimistic_unchoke_slots, 1);

	session_proxy proxy;

	auto ses = std::make_shared<lt::session>(pack, ios);
	ses->async_add_torrent(atp);

	std::vector<std::shared_ptr<sim::asio::io_context>> io_context;
	std::vector<std::shared_ptr<peer_conn>> peers;
	int ret = 0;

	sim::timer t(sim, lt::milliseconds(1), [&](boost::system::error_code const&) {
		ip_filter f;
		for (int i = 0; i < num_nodes; ++i)
		{
			char ep[30];
			std::snprintf(ep, sizeof(ep), "50.0.0.%d", i + 1);

			peer_class_t const pc = ses->create_peer_class(ep);
			peer_class_info pci = ses->get_peer_class(pc);
			pci.upload_priority = priority[std::size_t(i)];
			ses->set_peer_class(pc, pci);
			f.add_rule(addr(ep), addr(ep), 1 << static_cast<std::uint32_t>(pc));

			io_context.push_back(std::make_shared<sim::asio::io_context>(sim, addr(ep)));
			peers.push_back(std::make_shared<peer_conn>(
				*io_context.back(),
				[](int, char const*, int) {},
				*atp.ti,
				tcp::endpoint(addr("50.1.0.0"), 6881),
				peer_conn::peer_mode_t::idle));
		}
		ses->set_peer_class_filter(f);
	});

	// check after a few unchoke rounds, but before the idle peers time out
	sim::timer t2(sim, lt::seconds(50), [&](boost::system::error_code const&) {
		std::vector<peer_info> pi;
		ses->get_torrents()[0].get_peer_info(pi);
		TEST_EQUAL(int(pi.size()), num_nodes);
		for (auto const& p : pi)
		{
			int const i = p.remote_endpoint().address().to_v4().to_bytes()[3] - 1;
			if (priority[std::size_t(i)] >= num_nodes + 2 - regular_slots
				&& (p.flags & peer_info::choked))
				++ret;
		}

		for (auto& p : peers)
			p->abort();
		proxy = ses->abort();
		ses.reset();
	});

	sim.run();
	return ret;
}

} // anonymous namespace

// the regular unchoke slots must go to the highest ranked peers, not just to
// any of the top unchoke_slots_limit peers
TORRENT_TEST(regular_unchoke_ranking)
{
	for (std::uint32_t seed = 0; seed < 20; ++seed)
		TEST_EQUAL(choked_top_peers(seed), 0);
}
