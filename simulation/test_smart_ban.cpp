/*

Copyright (c) 2026, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "setup_swarm.hpp"
#include "disk_io.hpp"
#include "test.hpp"
#include "settings.hpp"
#include "simulator/simulator.hpp"
#include "simulator/utils.hpp"
#include "libtorrent/alert_types.hpp"
#include "libtorrent/create_torrent.hpp"
#include "libtorrent/session.hpp"
#include "libtorrent/settings_pack.hpp"

#include <string>
#include <string_view>

using namespace lt;

namespace {

// node 0 downloads a single, 4-block piece from node 1 (a normal seed) and
// node 2 (a seed that sends corrupt data for that piece). A tiny outstanding
// request limit forces both peers to contribute blocks to it, ruling out
// the affinity for requesting a whole piece from one peer. The bad block
// must be attributed to the right peer regardless of v1/v2, and only the
// corrupt peer should be banned.
void run_bans_correct_peer(lt::create_flags_t const torrent_flags)
{
	bool banned_bad_peer = false;
	bool banned_good_peer = false;

	// attribution only has anything interesting to do if piece 0 was
	// actually assembled from blocks contributed by both peers. if the
	// picker happened to fetch the whole piece from just one of them, the
	// test would pass without exercising the attribution logic at all
	bool good_peer_contributed = false;
	bool bad_peer_contributed = false;

	dsl_config network_cfg;
	sim::simulation sim{network_cfg};

	lt::settings_pack default_settings = settings();

	lt::add_torrent_params default_add_torrent;
	default_add_torrent.flags &= ~lt::torrent_flags::paused;
	default_add_torrent.flags &= ~lt::torrent_flags::auto_managed;

	setup_swarm(
		3,
		swarm_test::download,
		sim,
		default_settings,
		default_add_torrent
		// init session
		,
		[](lt::session&) {} // add session
		,
		[](lt::settings_pack& sett) {
			// don't request a whole piece from a single peer; force blocks
			// of the same piece to be split across both available peers
			sett.set_int(settings_pack::whole_pieces_threshold, 0);
			sett.set_int(settings_pack::max_out_request_queue, 1);
			// parole mode hands a failed piece to a single peer, which makes
			// attribution trivial. Keep both peers contributing to it
			sett.set_bool(settings_pack::use_parole_mode, false);
			sett.set_int(settings_pack::alert_mask, alert_category::all);
		}
		// add torrent
		,
		[](lt::add_torrent_params&) {} // on alert
		,
		[&](lt::alert const* a, lt::session&) {
			if (auto const* bf = alert_cast<block_finished_alert>(a))
			{
				if (bf->piece_index != piece_index_t{0})
					return;
				std::string const msg = bf->message();
				if (msg.find("50.0.0.2") != std::string::npos)
					good_peer_contributed = true;
				if (msg.find("50.0.0.3") != std::string::npos)
					bad_peer_contributed = true;
				return;
			}

			// smart_ban only logs its bans, penalize_peers() posts
			// peer_ban_alert
			std::string msg;
			if (auto const* ban = alert_cast<peer_ban_alert>(a))
				msg = ban->message();
			else if (auto const* log = alert_cast<torrent_log_alert>(a))
			{
				std::string_view const log_msg = log->log_message();
				if (log_msg.find("BANNING PEER") == std::string_view::npos)
					return;
				msg = std::string(log_msg);
			}
			else
				return;

			if (msg.find("50.0.0.3") != std::string::npos)
				banned_bad_peer = true;
			if (msg.find("50.0.0.2") != std::string::npos)
				banned_good_peer = true;
		}
		// terminate
		,
		[](int const ticks, lt::session&) -> bool { return ticks > 30; }
		// customize_disk: node 2 sends corrupt data, restricted to piece 0;
		// corrupting the padding trailing piece too would get node 2
		// banned for "too many corrupt pieces" first
		,
		[](test_disk& disk, int const i) {
			if (i == 2)
				disk = disk.send_corrupt_data(0, piece_index_t{0});
		}
		// a single piece with 8 blocks
		,
		8 * 0x4000,
		1,
		torrent_flags);

	TEST_CHECK(good_peer_contributed);
	TEST_CHECK(bad_peer_contributed);
	TEST_CHECK(banned_bad_peer);
	TEST_CHECK(!banned_good_peer);
}

} // anonymous namespace

TORRENT_TEST(smart_ban_bans_correct_peer) { run_bans_correct_peer(create_torrent::v1_only); }

TORRENT_TEST(v2_hash_failure_bans_correct_peer) { run_bans_correct_peer(create_torrent::v2_only); }

TORRENT_TEST(hybrid_hash_failure_bans_correct_peer) { run_bans_correct_peer({}); }
