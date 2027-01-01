/*

Copyright (c) 2015-2016, 2018-2019, 2021, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "transfer_sim.hpp"
#include "libtorrent/load_torrent.hpp"
#include "libtorrent/read_resume_data.hpp"
#include "libtorrent/write_resume_data.hpp"

#include <functional>
#include <set>
#include <string_view>
#include <variant>

using namespace sim;
using namespace lt;
using namespace std::chrono_literals;

TORRENT_TEST(socks4_tcp)
{
	run_test(
		[](lt::session& ses0, lt::session& ses1)
		{
			set_proxy(ses0, settings_pack::socks4);
			filter_ips(ses1);
		},
		[](lt::session&, lt::alert const*) {},
		expect_seed(true)
	);
}

TORRENT_TEST(socks5_tcp_connect)
{
	run_test(
		[](lt::session& ses0, lt::session& ses1)
		{
			set_proxy(ses0, settings_pack::socks5);
			filter_ips(ses1);
		},
		[](lt::session&, lt::alert const*) {},
		expect_seed(true)
	);
}

TORRENT_TEST(encryption_tcp)
{
	run_test(
		[](lt::session& ses0, lt::session& ses1)
		{ enable_enc(ses0); enable_enc(ses1); },
		[](lt::session&, lt::alert const*) {},
		expect_seed(true)
	);
}

// a seed that encrypts its send buffer in place has to copy a non-exclusive
// disk buffer before queueing it. The transfer succeeds either way, so only
// the seed's own buffers show the difference. This asserts the non-exclusive
// path was reached at all, which no other test does
TORRENT_TEST(encryption_non_exclusive_read_buffers)
{
	auto const seed_disk = test_disk();
	run_test(
		[](lt::session& ses0, lt::session& ses1) {
			enable_enc(ses0);
			enable_enc(ses1);
		},
		[](lt::session&, lt::alert const*) {},
		expect_seed(true),
		{},
		test_disk(),
		seed_disk);
	TEST_CHECK(*seed_disk.non_exclusive_reads > 0);
}

TORRENT_TEST(no_proxy_tcp_ipv6)
{
	run_test(
		no_init,
		[](lt::session&, lt::alert const*) {},
		expect_seed(true),
		tx::ipv6
	);
}

TORRENT_TEST(no_proxy_utp_ipv6)
{
	run_test(
		[](lt::session& ses0, lt::session& ses1)
		{ utp_only(ses0); utp_only(ses1); },
		[](lt::session&, lt::alert const*) {},
		expect_seed(true),
		tx::ipv6
	);
}

// TODO: the socks server does not support IPv6 addresses yet
/*
TORRENT_TEST(socks5_tcp_ipv6)
{
	run_test(
		[](lt::session& ses0, lt::session& ses1)
		{
			set_proxy(ses0, settings_pack::socks5);
			filter_ips(ses1);
		},
		[](lt::session&, lt::alert const*) {},
		[](std::shared_ptr<lt::session> ses[2]) {
			TEST_EQUAL(is_seed(*ses[0]), true);
		},
		tx::ipv6
	);
}
*/

#if TORRENT_USE_I2P
namespace {

void run_i2p_test(test_transfer_flags_t const flags,
	std::function<void(lt::session&, lt::session&)> setup = no_init,
	std::function<void(lt::session&, lt::alert const*)> handler = {},
	test_disk const seeder_disk = test_disk())
{
	bool i2p_peer = false;
	bool ip_peer = false;
	run_test(
		[&](lt::session& ses0, lt::session& ses1) {
			filter_ips(ses1);
			setup(ses0, ses1);
		},
		[&](lt::session& ses, lt::alert const* a) {
			if (auto const* pc = lt::alert_cast<lt::peer_connect_alert>(a))
			{
				if (std::holds_alternative<lt::sha256_hash>(pc->ep))
					i2p_peer = true;
				else
					ip_peer = true;
			}
			if (handler)
				handler(ses, a);
		},
		[&](std::shared_ptr<lt::session> ses[2]) {
			expect_seed(!(flags & tx::corruption))(ses);
			TEST_CHECK(i2p_peer);
			TEST_CHECK(!ip_peer);
		},
		flags | tx::i2p,
		test_disk(),
		seeder_disk,
		// SAM session setup alone takes several high latency round trips
		120s);
}

}

TORRENT_TEST(i2p) { run_i2p_test({}); }

TORRENT_TEST(i2p_v2_only) { run_i2p_test(tx::v2_only); }

TORRENT_TEST(i2p_v1_only) { run_i2p_test(tx::v1_only); }

TORRENT_TEST(i2p_magnet) { run_i2p_test(tx::magnet_download); }

TORRENT_TEST(i2p_resume_restart)
{
	run_i2p_test(tx::resume_restart, no_init, restore_from_resume());
}

#ifndef TORRENT_DISABLE_LOGGING
// an i2p peer has no IP address, make sure it can still be banned for
// sending corrupt data
TORRENT_TEST(i2p_corruption)
{
	test_transfer_flags_t const flags = tx::corruption;
	bool banned_peer = false;
	run_i2p_test(
		flags,
		no_init,
		[&](lt::session&, lt::alert const* a) {
			if (auto const* log = lt::alert_cast<lt::torrent_log_alert>(a))
			{
				std::string_view const msg = log->log_message();
				if (msg.find("Too many corrupt pieces") != std::string_view::npos
					|| msg.find("BANNING PEER") != std::string_view::npos)
					banned_peer = true;
			}
		},
		test_disk().send_corrupt_data(num_pieces(flags) / 4 * blocks_per_piece(flags)));
	TEST_CHECK(banned_peer);
}
#endif

TORRENT_TEST(i2p_encryption)
{
	run_i2p_test({}, [](lt::session& ses0, lt::session& ses1) {
		enable_enc(ses0);
		enable_enc(ses1);
	});
}
#endif

TORRENT_TEST(no_proxy_tcp)
{
	run_test(
		no_init,
		[](lt::session&, lt::alert const*) {},
		expect_seed(true)
	);
}

TORRENT_TEST(no_proxy_utp)
{
	run_test(
		[](lt::session& ses0, lt::session& ses1)
		{ utp_only(ses0); utp_only(ses1); },
		[](lt::session&, lt::alert const*) {},
		expect_seed(true)
	);
}

TORRENT_TEST(encryption_utp)
{
	run_test(
		[](lt::session& ses0, lt::session& ses1)
		{
			enable_enc(ses0);
			enable_enc(ses1);
			utp_only(ses0);
			utp_only(ses1);
		},
		[](lt::session&, lt::alert const*) {},
		expect_seed(true)
	);
}

TORRENT_TEST(socks5_utp)
{
	run_test(
		[](lt::session& ses0, lt::session& ses1)
		{
			set_proxy(ses0, settings_pack::socks5);
			utp_only(ses0);
			filter_ips(ses1);
			utp_only(ses1);
		},
		[](lt::session&, lt::alert const*) {},
		expect_seed(true)
	);
}

TORRENT_TEST(socks5_utp_incoming)
{
	run_test(
		[](lt::session& ses0, lt::session& ses1)
		{
			set_proxy(ses1, settings_pack::socks5);
			utp_only(ses0);
			utp_only(ses1);
			filter_ips(ses0);
		},
		[](lt::session&, lt::alert const*) {},
		expect_seed(true),
		tx::connect_proxy
	);
}

TORRENT_TEST(socks5_utp_circumvent_proxy_reject)
{
	run_test(
		[](lt::session& ses0, lt::session& ses1)
		{
			set_proxy(ses1, settings_pack::socks5);
			utp_only(ses0);
			utp_only(ses1);
		},
		[](lt::session&, lt::alert const*) {},
		expect_seed(false)
	);
}

// if we're not proxying peer connections, it's OK to accept incoming
// connections
TORRENT_TEST(socks5_utp_circumvent_proxy_ok)
{
	run_test(
		[](lt::session& ses0, lt::session& ses1)
		{
			set_proxy(ses1, settings_pack::socks5, {}, false);
			utp_only(ses0);
			utp_only(ses1);
		},
		[](lt::session&, lt::alert const*) {},

		// the UDP socket socks5 proxy support doesn't allow accepting direct
		// connections, circumventing the proxy, so this transfer will fail,
		// even though it would be reasonable for it to pass as well
		expect_seed(false)
	);
}

TORRENT_TEST(http_tcp_circumvent_proxy_reject)
{
	run_test(
		[](lt::session& ses0, lt::session& ses1)
		{
			set_proxy(ses1, settings_pack::http);
		},
		[](lt::session&, lt::alert const*) {},
		expect_seed(false)
	);
}

// if we're not proxying peer connections, it's OK to accept incoming
// connections
TORRENT_TEST(http_tcp_circumvent_proxy_ok)
{
	run_test(
		[](lt::session& ses0, lt::session& ses1)
		{
			set_proxy(ses1, settings_pack::http, {}, false);
		},
		[](lt::session&, lt::alert const*) {},
		expect_seed(true)
	);
}

// the purpose of these tests is to make sure that the sessions can't actually
// talk directly to each other. i.e. they are negative tests. If they can talk
// directly to each other, all other tests in here may be broken.
TORRENT_TEST(no_proxy_tcp_banned)
{
	run_test(
		[](lt::session&, lt::session& ses1) { filter_ips(ses1); },
		[](lt::session&, lt::alert const*) {},
		expect_seed(false)
	);
}

TORRENT_TEST(no_proxy_utp_banned)
{
	run_test(
		[](lt::session& ses0, lt::session& ses1)
		{ utp_only(ses0); utp_only(ses1); filter_ips(ses1); },
		[](lt::session&, lt::alert const*) {},
		expect_seed(false)
	);
}

TORRENT_TEST(piece_extent_affinity)
{
	run_test(
		[](lt::session& ses0, lt::session& ses1)
		{
			settings_pack p;
			p.set_bool(settings_pack::piece_extent_affinity, true);
			ses0.apply_settings(p);
			ses1.apply_settings(p);
		},
		[](lt::session&, lt::alert const*) {},
		expect_seed(true)
	);
}

// When the downloader has the flag, v1 validation is skipped and the transfer
// succeeds. Without it, the downloader detects the hash mismatch and aborts.
void run_disable_v1_hashes_test(bool const enable_on_downloader)
{
	bool got_inconsistent_error = false;
	run_test(
		no_init,
		[&](lt::session&, lt::alert const* a)
		{
			if (auto e = lt::alert_cast<lt::torrent_error_alert>(a))
				if (e->error == lt::errors::torrent_inconsistent_hashes)
					got_inconsistent_error = true;
		},
		[&](std::shared_ptr<lt::session> ses[2])
		{
			TEST_EQUAL(is_seed(*ses[0]), enable_on_downloader);
			TEST_EQUAL(got_inconsistent_error, !enable_on_downloader);
		},
		tx::bad_v1_hashes | (enable_on_downloader ? tx::disable_v1_hashes : test_transfer_flags_t{})
	);
}

// setting ON + bad v1 hashes -> should succeed, v1 validation is skipped
TORRENT_TEST(disable_v1_hashes_bad_v1_enabled)
{ run_disable_v1_hashes_test(true); }

// setting OFF + bad v1 hashes -> should fail with torrent_inconsistent_hashes
TORRENT_TEST(disable_v1_hashes_bad_v1_disabled)
{ run_disable_v1_hashes_test(false); }

#if TORRENT_ABI_VERSION < 4
// right after a v2 magnet download received its metadata, no peer has sent any
// hashes yet. A copy of the torrent without piece layers is not valid
TORRENT_TEST(v2_magnet_torrent_file_with_hashes)
{
	bool checked = false;
	run_test(
		no_init,
		[&](lt::session&, lt::alert const* a) {
			auto const* ma = alert_cast<metadata_received_alert>(a);
			if (!ma)
				return;
			checked = true;
			TEST_CHECK(!ma->handle.torrent_file_with_hashes());
		},
		[&](std::shared_ptr<lt::session> ses[2]) {
			TEST_CHECK(checked);
			TEST_EQUAL(is_seed(*ses[0]), true);
			TEST_CHECK(ses[0]->get_torrents()[0].torrent_file_with_hashes());
		},
		tx::v2_only | tx::magnet_download);
}
#endif

TORRENT_TEST(is_finished)
{
	bool prioritized = false;
	run_test(
		no_init,
		[&prioritized](lt::session& ses, lt::alert const* a) {
			if (!alert_cast<piece_finished_alert>(a))
				return;

			// further pieces may already be in flight and complete before
			// file priorities take effect below, so only assert on the first one
			if (prioritized)
				return;
			prioritized = true;

			TEST_EQUAL(is_finished(ses), false);
			std::vector<download_priority_t> prio(4, dont_download);
			ses.get_torrents()[0].prioritize_files(prio);
			// applying the priorities is asynchronous. the torrent may not
			// finish immediately
		},
		[](std::shared_ptr<lt::session> ses[2]) {
			TEST_EQUAL(is_finished(*ses[0]), true);
			TEST_EQUAL(is_finished(*ses[1]), true);
		});
}

namespace {

// with tx::v2_only | tx::multiple_files, files are file-1, a pad file, file-2,
// a pad file, file-3 and a pad file. file-2 spans more than one piece, and a magnet
// download has no piece layer for it until peers send one
lt::file_index_t const middle_file{2};

// sets file-2 to dont_download. Before the metadata arrives the priorities
// are only stored, and test_disk_io (which by default fails every
// async_set_file_priority()) is not involved
void skip_middle_file(lt::torrent_handle const& h)
{
	std::vector<lt::download_priority_t> prio(6, lt::default_priority);
	prio[std::size_t(static_cast<int>(middle_file))] = lt::dont_download;
	h.prioritize_files(prio);
}

void check_layout(lt::torrent_handle const& h)
{
	auto const& fs = h.torrent_file()->layout();
	TEST_EQUAL(fs.num_files(), 6);
	TEST_CHECK(!fs.pad_file_at(middle_file));
	TEST_CHECK(fs.file_size(middle_file) > fs.piece_length());
}

bool has_piece_layer(lt::torrent_handle const& h)
{
	auto const layers = h.piece_layers();
	return int(layers[std::size_t(static_cast<int>(middle_file))].size())
		== h.torrent_file()->layout().file_num_pieces(middle_file);
}

} // anonymous namespace

// a priority 0 file of a v2 magnet download never gets its piece layer. The
// torrent finishes without it
TORRENT_TEST(v2_magnet_priority_0_file)
{
	run_test(
		no_init,
		[](lt::session&, lt::alert const* a) {
			if (auto const* ta = alert_cast<add_torrent_alert>(a))
				skip_middle_file(ta->handle);
			else if (auto const* ma = alert_cast<metadata_received_alert>(a))
				check_layout(ma->handle);
		},
		[](std::shared_ptr<lt::session> ses[2]) {
			TEST_EQUAL(is_seed(*ses[0]), false);
			TEST_EQUAL(is_finished(*ses[0]), true);
			TEST_CHECK(!has_piece_layer(ses[0]->get_torrents()[0]));
		},
		tx::v2_only | tx::magnet_download | tx::multiple_files);
}

// a priority 0 file without its piece layer survives a resume. The resume
// data can only be written as a .torrent file that leaves that piece layer
// out, and once the file is wanted again, the torrent completes
TORRENT_TEST(v2_magnet_priority_0_file_resume)
{
	bool saved = false;
	bool readded = false;
	std::vector<char> resume;
	run_test(
		no_init,
		[&](lt::session& ses, lt::alert const* a) {
			if (auto const* ta = alert_cast<add_torrent_alert>(a))
			{
				if (!readded)
					skip_middle_file(ta->handle);
			}
			else if (auto const* ma = alert_cast<metadata_received_alert>(a))
				check_layout(ma->handle);
			else if (auto const* fa = alert_cast<torrent_finished_alert>(a))
			{
				if (saved)
					return;
				saved = true;
				TEST_CHECK(!has_piece_layer(fa->handle));
				fa->handle.save_resume_data(torrent_handle::save_info_dict);
			}
			else if (auto const* rd = alert_cast<save_resume_data_alert>(a))
			{
				lt::error_code ec;
				try
				{
					lt::write_torrent_file(rd->params);
				}
				catch (lt::system_error const& e)
				{
					ec = e.code();
				}
				TEST_EQUAL(ec, lt::error_code(lt::errors::torrent_invalid_piece_layer));

				lt::entry const e =
					lt::write_torrent_file(rd->params, lt::write_flags::allow_missing_piece_layer);
				auto const& fs = rd->params.ti->layout();
				auto const& layers = e["piece layers"].dict();
				TEST_CHECK(layers.find(fs.root(middle_file).to_string()) == layers.end());

				resume = lt::write_resume_data_buf(rd->params);
				ses.remove_torrent(rd->handle);
			}
			else if (alert_cast<torrent_removed_alert>(a))
			{
				lt::add_torrent_params atp = lt::read_resume_data(resume);
				// the resume data also holds the piece priorities that follow
				// from the file priorities
				atp.file_priorities.assign(6, lt::default_priority);
				atp.piece_priorities.clear();
				readded = true;
				ses.async_add_torrent(std::move(atp));
			}
		},
		[&](std::shared_ptr<lt::session> ses[2]) {
			TEST_CHECK(readded);
			TEST_EQUAL(is_seed(*ses[0]), true);
			TEST_CHECK(has_piece_layer(ses[0]->get_torrents()[0]));
		},
		tx::v2_only | tx::magnet_download | tx::multiple_files);
}

// a single piece of a priority 0 file is wanted, after everything else is
// complete. Its hashes are not requested before the piece is hashed, at which
// point no more messages arrive from the seed to trigger a request
TORRENT_TEST(v2_magnet_piece_of_priority_0_file)
{
	bool requested = false;
	run_test(
		[](lt::session& ses0, lt::session& ses1) {
			// stay connected when the torrent is finished
			settings_pack p;
			p.set_bool(settings_pack::close_redundant_connections, false);
			ses0.apply_settings(p);
			ses1.apply_settings(p);
		},
		[&](lt::session&, lt::alert const* a) {
			if (auto const* ta = alert_cast<add_torrent_alert>(a))
				skip_middle_file(ta->handle);
			else if (auto const* ma = alert_cast<metadata_received_alert>(a))
				check_layout(ma->handle);
			else if (auto const* fa = alert_cast<torrent_finished_alert>(a))
			{
				if (requested)
					return;
				requested = true;
				TEST_CHECK(!has_piece_layer(fa->handle));
				auto const& fs = fa->handle.torrent_file()->layout();
				fa->handle.piece_priority(fs.piece_index_at_file(middle_file), top_priority);
			}
		},
		[&](std::shared_ptr<lt::session> ses[2]) {
			TEST_CHECK(requested);
			auto const h = ses[0]->get_torrents()[0];
			TEST_CHECK(h.have_piece(h.torrent_file()->layout().piece_index_at_file(middle_file)));
			TEST_EQUAL(is_finished(*ses[0]), true);
		},
		tx::v2_only | tx::magnet_download | tx::multiple_files);
}

#ifndef TORRENT_DISABLE_LOGGING
// a piece of file-2 fails its hash check, which queues a request for its
// block hashes. file-2 is then set to dont_download before that request goes
// out, which shrinks its tree to the piece layer. The queued request must be
// dropped with the block layer, since its reply would be ignored for the
// unwanted file.
//
// The observable is the downloader's own outgoing HASH_REQUEST messages, as
// logged by peer_log_alert. Unlike the num_outgoing_hash_request counter,
// the log names the file and layer (base 0 is the block layer) of each
// request actually sent
TORRENT_TEST(v2_priority_0_file_drops_block_hash_request)
{
	int const piece_size = 2 * lt::default_block_size;
	int const num_pieces = 10;
	lt::create_flags_t const flags = lt::create_torrent::v2_only;
	// setup_swarm() creates the same torrent. It is created here to find the
	// first piece of file-2, and to compare against at the end
	lt::add_torrent_params const atp = ::create_test_torrent(piece_size, num_pieces, flags, 3);
	auto const& fs = atp.ti->layout();
	lt::piece_index_t const bad_piece = fs.piece_index_at_file(middle_file);
	std::string const block_request =
		"file: " + std::to_string(static_cast<int>(middle_file)) + " base: 0 ";

	int hash_failures = 0;
	bool block_hashes_queued = false;
	bool prio_applied = false;
	int pieces_after_prio = 0;
	int block_requests_after_prio = 0;

	// the downloader's incoming link is slow enough for the rest of the
	// download to take several seconds after the hash failure. That leaves
	// time for a queued request to be sent, more than once
	dsl_config network_cfg(100);
	sim::simulation sim{network_cfg};

	lt::add_torrent_params default_add_torrent;
	default_add_torrent.flags &= ~lt::torrent_flags::paused;
	default_add_torrent.flags &= ~lt::torrent_flags::auto_managed;

	setup_swarm(
		3,
		swarm_test::download,
		sim,
		settings(),
		default_add_torrent,
		[](lt::session&) {},
		[](lt::settings_pack&) {},
		// of file-2, only bad_piece is wanted (at top priority, to leave more
		// of the download after it). No other piece of file-2 sets block
		// hashes, so once bad_piece failed the tree holds none, and setting
		// the file to dont_download shrinks it
		[&](lt::add_torrent_params& p) {
			p.piece_priorities.assign(std::size_t(fs.num_pieces()), lt::default_priority);
			int const first = static_cast<int>(bad_piece);
			for (int i = first; i < first + fs.file_num_pieces(middle_file); ++i)
				p.piece_priorities[std::size_t(i)] = lt::dont_download;
			p.piece_priorities[std::size_t(static_cast<int>(bad_piece))] = lt::top_priority;
		},
		[&](lt::alert const* a, lt::session&) {
			if (auto const* hf = alert_cast<hash_failed_alert>(a))
			{
				TEST_EQUAL(hf->piece_index, bad_piece);
				// hash_failed_alert is posted right after the block hashes were
				// queued. The priority change completes without advancing the
				// simulated time, so before the queued request can be sent,
				// which takes an incoming block, and long before a reply
				if (hash_failures++ == 0)
					skip_middle_file(hf->handle);
			}
			else if (alert_cast<file_prio_alert>(a))
				prio_applied = true;
			else if (alert_cast<piece_finished_alert>(a))
			{
				if (prio_applied)
					++pieces_after_prio;
			}
			else if (auto const* tl = alert_cast<torrent_log_alert>(a))
			{
				std::string_view const msg = tl->log_message();
				if (msg.find("hash failure, requesting block hashes") != std::string_view::npos)
					block_hashes_queued = true;
			}
			else if (auto const* pl = alert_cast<peer_log_alert>(a))
			{
				// alerts are delivered in the order they were posted, so the
				// requests sent once the priority took effect come after
				// file_prio_alert
				if (prio_applied && pl->direction == peer_log_alert::outgoing_message
					&& pl->event_type == peer_log_alert::hash_request
					&& std::string_view(pl->log_message()).starts_with(block_request))
				{
					++block_requests_after_prio;
				}
			}
		},
		[&](int const ticks, lt::session& ses) {
			if (ticks < 60 && !(prio_applied && is_finished(ses)))
				return false;

			// bad_piece must have failed once and only once. Downloading it
			// again would fill the tree, which may legitimately request block
			// hashes again
			TEST_EQUAL(hash_failures, 1);
			TEST_CHECK(block_hashes_queued);
			TEST_CHECK(prio_applied);
			// a queued request would have been sent on the first block that
			// arrived afterwards
			TEST_CHECK(pieces_after_prio > 0);
			TEST_EQUAL(block_requests_after_prio, 0);

			TEST_CHECK(is_finished(ses));
			TEST_CHECK(!is_seed(ses));
#if TORRENT_ABI_VERSION < 4
			// the tree kept its piece layer, as in run_test()
			auto const ti = ses.get_torrents()[0].torrent_file_with_hashes();
			TEST_CHECK(ti);
			if (ti)
			{
				TEST_CHECK(ti->v2_piece_hashes_verified());
				TEST_CHECK(serialize(*ti) == serialize(atp));
			}
#endif
			return true;
		},
		// both seeds corrupt every block of bad_piece. Whichever sent it, the
		// piece fails. A peer that sent all of it is banned, the other one
		// stays connected to receive the hash requests
		[&](test_disk& disk, int const i) {
			if (i == 0)
				disk = disk.set_file_priority_supported();
			else
				disk = disk.send_corrupt_data(0, bad_piece);
		},
		piece_size,
		num_pieces,
		flags,
		3);
}
#endif

TORRENT_TEST(v1_only_magnet)
{
	std::set<piece_index_t> passed;
	run_test(no_init
		, record_finished_pieces(passed)
		, expect_seed(true)
		, tx::v1_only | tx::magnet_download
	);
	TEST_EQUAL(passed.size(), 11);
}

TORRENT_TEST(disk_full)
{
	run_test(no_init
		, [](lt::session&, lt::alert const*) {}
		// the disk filled up, we failed to complete the download
		, expect_seed(false)
		, {}
		, test_disk().set_space_left(5 * lt::default_block_size)
	);
}

TORRENT_TEST(disk_full_recover)
{
	run_test(
		[](lt::session& ses0, lt::session&)
		{
			settings_pack p;
			p.set_int(settings_pack::optimistic_disk_retry, 30);
			ses0.apply_settings(p);
		},
		[](lt::session&, lt::alert const* a) {
			if (auto ta = alert_cast<lt::add_torrent_alert>(a))
			{
				// the torrent has to be auto-managed in order to automatically
				// leave upload mode after it hits disk-full
				ta->handle.set_flags(torrent_flags::auto_managed);
			}
		}
		// the disk filled up, we failed to complete the download, but then the
		// disk recovered and we completed it
		, expect_seed(true)
		, {}
		, test_disk().set_space_left(10 * lt::default_block_size).set_recover_full_disk()
		, test_disk()
		, lt::seconds(65)
	);
}

TORRENT_TEST(disk_full_recover_large_pieces)
{
	run_test(
		[](lt::session& ses0, lt::session&)
		{
			settings_pack p;
			p.set_int(settings_pack::optimistic_disk_retry, 30);
			ses0.apply_settings(p);
		},
		[](lt::session&, lt::alert const* a) {
			if (auto ta = alert_cast<lt::add_torrent_alert>(a))
			{
				// the torrent has to be auto-managed in order to automatically
				// leave upload mode after it hits disk-full
				ta->handle.set_flags(torrent_flags::auto_managed);
			}
		}
		// the disk filled up, we failed to complete the download, but then the
		// disk recovered and we completed it
		, expect_seed(true)
		, tx::large_pieces
		, test_disk().set_space_left(10 * lt::default_block_size).set_recover_full_disk()
		, test_disk()
		, lt::seconds(70)
	);
}

// Below is a series of tests to transfer torrents with varying pad-file related
// traits
void run_torrent_test(lt::add_torrent_params atp)
{
	using asio::ip::address;
	address peer0 = addr("50.0.0.1");
	address peer1 = addr("50.0.0.2");

	// setup the simulation
	sim::default_config network_cfg;
	sim::simulation sim{network_cfg};
	sim::asio::io_context ios0 { sim, peer0 };
	sim::asio::io_context ios1 { sim, peer1 };

	lt::session_proxy zombie[2];

	lt::session_params params;
	// setup settings pack to use for the session (customization point)
	lt::settings_pack& pack = params.settings;
	pack = settings();
	pack.set_bool(settings_pack::disable_hash_checks, false);

	// disable utp by default
	pack.set_bool(settings_pack::enable_outgoing_utp, false);
	pack.set_bool(settings_pack::enable_incoming_utp, false);

	// disable encryption by default
	pack.set_bool(settings_pack::prefer_rc4, false);
	pack.set_int(settings_pack::in_enc_policy, settings_pack::pe_disabled);
	pack.set_int(settings_pack::out_enc_policy, settings_pack::pe_disabled);
	pack.set_int(settings_pack::allowed_enc_level, settings_pack::pe_plaintext);

	pack.set_str(settings_pack::listen_interfaces, "50.0.0.1:6881");

	// create session
	std::shared_ptr<lt::session> ses[2];

	// session 0 is a downloader, session 1 is a seed

	params.disk_io_constructor = test_disk();
	ses[0] = std::make_shared<lt::session>(params, ios0);

	pack.set_str(settings_pack::listen_interfaces, "50.0.0.2:6881");

	params.disk_io_constructor = test_disk().set_files(existing_files_mode::full_valid);
	ses[1] = std::make_shared<lt::session>(params, ios1);

	// only monitor alerts for session 0 (the downloader)
	print_alerts(*ses[0], [=](lt::session& ses, lt::alert const* a) {
		if (auto ta = alert_cast<lt::add_torrent_alert>(a))
		{
			ta->handle.connect_peer(lt::tcp::endpoint(peer1, 6881));
		}
	}, 0);

	print_alerts(*ses[1], [](lt::session&, lt::alert const*){}, 1);

	atp.save_path = ".";

	atp.flags &= ~lt::torrent_flags::auto_managed;
	atp.flags &= ~lt::torrent_flags::paused;

	ses[1]->async_add_torrent(atp);

	ses[0]->async_add_torrent(atp);

	sim::timer t(sim, lt::seconds(10), [&](boost::system::error_code const&)
	{
		auto h = ses[0]->get_torrents();
#if TORRENT_ABI_VERSION < 4
		auto ti = h[0].torrent_file_with_hashes();

		if (ti->v2())
			TEST_EQUAL(ti->v2_piece_hashes_verified(), true);

		auto downloaded = serialize(*ti);
		auto added = serialize(atp);
		TEST_CHECK(downloaded == added);
#endif

		TEST_CHECK(is_seed(*ses[0]));
		TEST_CHECK(is_seed(*ses[1]));

		h[0].force_recheck();
	});

	sim::timer t2(sim, lt::minutes(1), [&](boost::system::error_code const&)
	{
		// shut down
		int idx = 0;
		for (auto& s : ses)
		{
			zombie[idx++] = s->abort();
			s.reset();
		}
	});

	sim.run();
}

namespace {

lt::add_torrent_params test_torrent(std::vector<lt::create_file_entry> fs
	, int const piece_size, lt::create_flags_t const flags)
{
	lt::create_torrent ct(std::move(fs), piece_size, flags);
	lt::settings_pack pack;
	lt::error_code ec;
	lt::set_piece_hashes(ct, "", pack, test_disk().set_files(existing_files_mode::full_valid)
		, [](lt::piece_index_t p) { std::cout << "."; std::cout.flush();}, ec);

	return lt::load_torrent_buffer(lt::bencode(ct.generate()));
}

}

TORRENT_TEST(simple_torrent)
{
	run_torrent_test(test_torrent(make_files(
		{{0x3ff0, false}, {0x10, true}}), 0x4000, {}));
}

TORRENT_TEST(odd_last_pad_file)
{
	run_torrent_test(test_torrent(make_files(
		{{0x4100, false}, {0x10, true}}), 0x4000, {}));
}

TORRENT_TEST(small_piece_size)
{
	run_torrent_test(test_torrent(make_files(
		{{0x3ff0, false}, {0x10, true}}), 0x2000, {}));
}

TORRENT_TEST(odd_piece_size)
{
	run_torrent_test(test_torrent(make_files(
		{{0x1ffe, false}, {0x1, true}}), 0x1fff, {}));
}

TORRENT_TEST(large_pad_file)
{
	run_torrent_test(test_torrent(make_files(
		{{0x5000, false}, {0x100000000 - 0x5000, true}}), 0x100000, {}));
}

TORRENT_TEST(unaligned_pad_file)
{
	run_torrent_test(test_torrent(make_files(
		{{0x3fff, false}, {0x10, true}}), 0x4000, {}));
}

TORRENT_TEST(piece_size_pad_file)
{
	run_torrent_test(test_torrent(make_files(
		{{0x8000, false}, {0x8000, true}}), 0x8000, {}));
}

TORRENT_TEST(block_size_pad_file)
{
	run_torrent_test(test_torrent(make_files(
		{{0x4000, false}, {0x4000, true}}), 0x4000, {}));
}

TORRENT_TEST(back_to_back_pad_file)
{
	run_torrent_test(test_torrent(make_files(
		{{0x3000, false}, {0x800, true}, {0x800, true}}), 0x4000, {}));
}

TORRENT_TEST(small_file_large_piece)
{
	run_torrent_test(test_torrent(make_files(
		{{0x833ed, false}, {0x7cc13, true}, {0x3d, false}, {0x7ffc3, true}, {0x14000, false}}), 0x80000, {}));
}

TORRENT_TEST(empty_file)
{
	run_torrent_test(test_torrent(make_files(
		{{0x3000, false}, {0, false}, {0x8000, false}}), 0x4000, {}));
}

// Pieces that have all their blocks, but haven't passed the hash check yet, are
// counted as downloaded. The torrent's short last block and blocks that are
// partly padding must be counted at their actual size, not as full blocks.
TORRENT_TEST(unverified_pieces_bytes_done)
{
	for (test_transfer_flags_t const flags : {tx::v1_only,
			 tx::v2_only,
			 test_transfer_flags_t{},
			 tx::v1_only | tx::multiple_files,
			 tx::v2_only | tx::multiple_files,
			 tx::multiple_files,
			 tx::v1_only | tx::odd_pieces,
			 tx::v1_only | tx::odd_pieces | tx::multiple_files})
	{
		using namespace std::chrono_literals;
		test_disk slow_hash;
		// no hash job completes within the test
		slow_hash.hash_time = 1h;
		// test_disk runs its jobs in order, so the writes queued behind the
		// first hash job never complete either. Don't let them stall the
		// download with back-pressure
		slow_hash.high_watermark = 10000;
		slow_hash.low_watermark = 9000;

		run_test(
			no_init,
			[](lt::session&, lt::alert const*) {},
			[](std::shared_ptr<lt::session> ses[2]) {
				auto const h = ses[0]->get_torrents().at(0);
				auto const st = h.status();
				auto const& fs = h.torrent_file()->layout();

				std::int64_t payload = 0;
				for (auto const f : fs.file_range())
					if (!fs.pad_file_at(f))
						payload += fs.file_size(f);

				TEST_EQUAL(st.num_pieces, 0);
				TEST_EQUAL(st.total_wanted, payload);
				TEST_EQUAL(st.total, payload);
				TEST_EQUAL(st.total_wanted_done, payload);
				TEST_EQUAL(st.total_done, payload);
			},
			flags,
			slow_hash);
	}
}

#ifndef TORRENT_DISABLE_STREAMING
// Deadline downloads must still complete with the corrected queue estimates
// and the existing two-second scheduling limit.
TORRENT_TEST(piece_deadlines)
{
	for (int const queue_time : {1, 3, 10})
	{
		std::set<piece_index_t> pieces_read;
		int num_pieces = 0;
		run_test(
			[queue_time](lt::session& downloader, lt::session&) {
				settings_pack pack;
				pack.set_int(settings_pack::request_queue_time, queue_time);
				pack.set_int(settings_pack::download_rate_limit, 32 * 1024);
				downloader.apply_settings(pack);
			},
			[&](lt::session&, lt::alert const* a) {
				if (auto const* at = alert_cast<add_torrent_alert>(a))
				{
					num_pieces = at->params.ti->num_pieces();
					for (piece_index_t const piece : at->params.ti->piece_range())
						at->handle.set_piece_deadline(
							piece, int(piece) * 1000, torrent_handle::alert_when_available);
				}
				else if (auto const* rp = alert_cast<read_piece_alert>(a))
				{
					TEST_CHECK(!rp->error);
					TEST_CHECK(pieces_read.insert(rp->piece).second);
				}
			},
			expect_seed(true));
		TEST_CHECK(num_pieces > 0);
		TEST_EQUAL(int(pieces_read.size()), num_pieces);
	}
}
#endif
