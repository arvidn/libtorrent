/*

Copyright (c) 2021, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_TRANSFER_SIM_HPP
#define TORRENT_TRANSFER_SIM_HPP

#include <string>
#include <array>
#include <set>
#include <iostream>

#include "simulator/simulator.hpp"
#include "socks_server.hpp"
#include "sam_server.hpp"
#include "simulator/utils.hpp"
#include "simulator/queue.hpp"
#include "http_server.hpp"

#include "libtorrent/session.hpp"
#include "libtorrent/address.hpp"
#include "libtorrent/session_stats.hpp"
#include "libtorrent/settings_pack.hpp"
#include "libtorrent/ip_filter.hpp"
#include "libtorrent/alert_types.hpp"
#include "libtorrent/aux_/proxy_settings.hpp"
#include "libtorrent/aux_/escape_string.hpp"
#include "libtorrent/settings_pack.hpp"
#include "libtorrent/create_torrent.hpp"
#include "libtorrent/random.hpp"

#include "test.hpp"
#include "create_torrent.hpp"
#include "settings.hpp"
#include "setup_swarm.hpp"
#include "utils.hpp"
#include "test_utils.hpp"
#include "setup_transfer.hpp" // for addr()
#include "disk_io.hpp"

#if TORRENT_USE_SSL
// reads the content of a file under test/ssl/ (e.g. to embed a root
// certificate directly into a torrent, as opposed to passing a path to
// set_ssl_certificate(), which loads the file itself)
std::string read_ssl_fixture(std::string const& name);
#endif

// a stream relayed through the SAM bridge crosses two delayed routes,
// standing in for the outbound and inbound i2p tunnels
struct i2p_network_config : sim::default_config
{
	explicit i2p_network_config(lt::address const& sam_bridge)
		: m_sam_bridge(sam_bridge)
	{}

	void build(sim::simulation& s) override;
	sim::route channel_route(lt::address src, lt::address dst) override;
	void clear() override;

private:
	lt::address m_sam_bridge;
	std::shared_ptr<sim::queue> m_i2p_tunnel;
};

template <typename Setup, typename HandleAlerts, typename Test>
void run_test(
	Setup setup
	, HandleAlerts on_alert
	, Test test
	, test_transfer_flags_t flags = {}
	, test_disk const downloader_disk_constructor = test_disk()
	, test_disk const seed_disk_constructor = test_disk()
	, lt::seconds const timeout = lt::seconds(60)
	)
{
	using lt::settings_pack;
	using lt::address;
	using lt::alert_cast;

	const bool use_ipv6 = bool(flags & tx::ipv6);

	char const* peer0_ip[2] = { "50.0.0.1", "feed:face:baad:f00d::1" };
	char const* peer1_ip[2] = { "50.0.0.2", "feed:face:baad:f00d::2" };

	address peer0 = addr(peer0_ip[use_ipv6]);
	address peer1 = addr(peer1_ip[use_ipv6]);
	address proxy = (flags & tx::ipv6) ? addr("2001::2") : addr("50.50.50.50");
	address const sam_bridge = (flags & tx::ipv6) ? addr("2001::3") : addr("60.60.60.60");

	// an SSL torrent's peer connections are always TLS-wrapped, regardless of
	// which port they're made over, so both sessions listen on an SSL port
	// instead of a plain one, and the torrent's root certificate is embedded
	// in the .torrent file created below
	char const* const listen_port = (flags & tx::ssl) ? "6881s" : "6881";
#if TORRENT_USE_SSL
	std::string const ssl_root_cert =
		(flags & tx::ssl) ? read_ssl_fixture("root_ca_cert.pem") : std::string();
#endif

	// setup the simulation
	i2p_network_config network_cfg{sam_bridge};
	sim::simulation sim{network_cfg};
	sim::asio::io_context ios0 { sim, peer0 };
	sim::asio::io_context ios1 { sim, peer1 };

	lt::session_proxy zombie[2];

	sim::asio::io_context proxy_ios{sim, proxy };
	sim::socks_server socks4(proxy_ios, 4444, 4);
	sim::socks_server socks5(proxy_ios, 5555, 5);
	socks5.bind_start_port(3000);
#if TORRENT_USE_I2P
	sim::asio::io_context sam_ios{sim, sam_bridge};
	sim::sam_server sam(sam_ios,
		7656,
		{(flags & tx::i2p_sam31) ? 1 : 3,
			bool(flags & tx::i2p_ping),
			bool(flags & tx::i2p_refuse_master),
			bool(flags & tx::i2p_keep_open_on_error),
			bool(flags & tx::i2p_keep_accepts),
			bool(flags & tx::i2p_append_ports),
			bool(flags & tx::i2p_quote_id)});
#endif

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

#if TORRENT_USE_I2P
	if (flags & tx::i2p)
	{
		pack.set_str(settings_pack::i2p_hostname, sam_bridge.to_string());
		pack.set_int(settings_pack::i2p_port, 7656);
	}
#endif

	pack.set_str(settings_pack::listen_interfaces,
		make_ep_string(peer0_ip[use_ipv6], use_ipv6, listen_port));
	// create session
	std::shared_ptr<lt::session> ses[2];

	// session 0 is a downloader, session 1 is a seed

	params.disk_io_constructor = downloader_disk_constructor;
	ses[0] = std::make_shared<lt::session>(params, ios0);

	pack.set_str(settings_pack::listen_interfaces,
		make_ep_string(peer1_ip[use_ipv6], use_ipv6, listen_port));
	if (flags & tx::resume_restart)
	{
		// if we don't enable this, the second connection attempt will be
		// rejected
		pack.set_bool(settings_pack::allow_multiple_connections_per_ip, true);
	}

	params.disk_io_constructor = seed_disk_constructor.set_files(existing_files_mode::full_valid);
	ses[1] = std::make_shared<lt::session>(params, ios1);

	setup(*ses[0], *ses[1]);

	// unless the test deliberately corrupts data (tx::corruption), no piece
	// should ever fail its hash check or ban a peer
	bool hash_failure = false;
	bool peer_error = false;

#if TORRENT_USE_I2P
	// the seed's destination doesn't exist until its SAM session is up. The
	// downloader's own lookup is queued until its session is
	lt::torrent_handle i2p_downloader;
	bool i2p_seed_ready = false;
	auto const i2p_connect = [&] {
		if (!i2p_downloader.is_valid() || !i2p_seed_ready)
			return;
		auto const dest = sam.destination(peer1);
		// i2p_seed_ready is never reset, this relies on the seed's SAM
		// session staying up for the whole test
		TORRENT_ASSERT(dest);
		i2p_downloader.connect_peer(*dest);
		i2p_downloader = lt::torrent_handle();
	};
	bool i2p_drop_session = bool(flags & tx::i2p_session_lost);
	sim::asio::high_resolution_timer i2p_idle_timer(sam_ios);
	sam.on_session([&](address const& a) {
		if (a != peer1)
			return;
		if (std::exchange(i2p_drop_session, false))
		{
			post(sam_ios, [&] { sam.close_session(peer1); });
			return;
		}
		if (flags & tx::i2p_idle)
		{
			auto const dest = sam.destination(peer1);
			i2p_idle_timer.expires_after(std::chrono::minutes(10));
			i2p_idle_timer.async_wait([&, dest](boost::system::error_code const&) {
				// the session must still be the same
				TEST_CHECK(sam.destination(peer1) == dest);
				i2p_seed_ready = bool(sam.destination(peer1));
				i2p_connect();
			});
			return;
		}
		i2p_seed_ready = true;
		i2p_connect();
	});
#endif

	// only monitor alerts for session 0 (the downloader)
	print_alerts(*ses[0], [&](lt::session& ses, lt::alert const* a) {
		if (auto ta = lt::alert_cast<lt::add_torrent_alert>(a))
		{
			lt::torrent_handle h = ta->handle;
#if TORRENT_USE_SSL
			if (flags & tx::ssl)
				h.set_ssl_certificate(sim::ssl_fixture_path("peer_certificate.pem"),
					sim::ssl_fixture_path("peer_private_key.pem"),
					sim::ssl_fixture_path("dhparams.pem"),
					"test");
#endif
			if (flags & tx::i2p)
			{
#if TORRENT_USE_I2P
				i2p_downloader = h;
				i2p_connect();
#endif
			}
			else if (!(flags & tx::web_seed))
			{
				if (flags & tx::connect_proxy)
					h.connect_peer(lt::tcp::endpoint(proxy, 3000));
				else
					h.connect_peer(lt::tcp::endpoint(peer1, 6881));
			}
		}
		else if (lt::alert_cast<lt::hash_failed_alert>(a))
			hash_failure = true;
		else if (lt::alert_cast<lt::peer_error_alert>(a))
			peer_error = true;
		on_alert(ses, a);
	}, 0);

#if TORRENT_USE_SSL
	print_alerts(
		*ses[1],
		[&](lt::session&, lt::alert const* a) {
			if (!(flags & tx::ssl))
				return;
			if (auto ta = lt::alert_cast<lt::add_torrent_alert>(a))
			{
				lt::torrent_handle h = ta->handle;
				h.set_ssl_certificate(sim::ssl_fixture_path("peer_certificate.pem"),
					sim::ssl_fixture_path("peer_private_key.pem"),
					sim::ssl_fixture_path("dhparams.pem"),
					"test");
			}
		},
		1);
#else
	print_alerts(*ses[1], [](lt::session&, lt::alert const*){}, 1);
#endif

	int const piece_size = (flags & tx::small_pieces) ? lt::default_block_size
		: (flags & tx::large_pieces) ? (4 * lt::default_block_size)
		: (flags & tx::odd_pieces) ? (2 * lt::default_block_size + 123)
		: (2 * lt::default_block_size);

	int const num_pieces = 10;

	lt::create_flags_t const cflags
		= ((flags & tx::v2_only) ? lt::create_torrent::v2_only
		: (flags & tx::v1_only) ? lt::create_torrent::v1_only
		: lt::create_flags_t{})
		| lt::create_torrent::allow_odd_piece_size;

	int const num_files = (flags & tx::multiple_files) ? 3 : 1;

	lt::add_torrent_params atp = ::create_test_torrent(piece_size,
		num_pieces,
		cflags,
		num_files,
		bool(flags & tx::bad_v1_hashes)
#if TORRENT_USE_SSL
			,
		ssl_root_cert
#endif
	);
	// this is unused by the test disk I/O
	atp.save_path = ".";
	atp.flags &= ~lt::torrent_flags::auto_managed;
	atp.flags &= ~lt::torrent_flags::paused;
	if (flags & tx::i2p)
		atp.flags |= lt::torrent_flags::i2p_torrent;

	sim::asio::io_context web_server(sim, lt::make_address_v4("2.2.2.2"));
	sim::http_server http(web_server, 8080);

	int corrupt_counter = INT_MAX;
	if (flags & tx::corruption)
		corrupt_counter = lt::default_block_size * 2;

	if (flags & tx::web_seed)
	{
		auto const& fs = atp.ti->layout();
		for (lt::file_index_t f : fs.file_range())
		{
			std::string file_path = fs.file_path(f, "/");
			lt::convert_path_to_posix(file_path);
			http.register_content(file_path, fs.file_size(f)
				, [&fs,f,&corrupt_counter](std::int64_t offset, std::int64_t len)
				{
					TORRENT_ASSERT(offset + len <= fs.file_size(f));
					auto const req = fs.map_file(f, offset, len);
					std::string ret;
					ret.resize(req.length);
					generate_block(&ret[0], req, 0, fs.piece_length(), 0);
					if (corrupt_counter < 0)
						lt::aux::random_bytes(ret);
					else if (corrupt_counter - len < 0)
						lt::aux::random_bytes(lt::span<char>(ret).subspan(corrupt_counter));
					corrupt_counter -= len;
					return ret;
				});
		}
	}

	// The seeder needs disable_v1_hashes when v1 hashes are corrupted: its initial
	// check would fail on the wrong v1 hashes, preventing it from becoming a seed.
	// The downloader only gets the flag when tx::disable_v1_hashes is explicitly set.
	if ((flags & tx::disable_v1_hashes) || (flags & tx::bad_v1_hashes))
		atp.flags |= lt::torrent_flags::disable_v1_hashes;

	// if we're seeding with a web server, no need to start the second session
	if (!(flags & tx::web_seed))
		ses[1]->async_add_torrent(atp);

	if (!(flags & tx::disable_v1_hashes))
		atp.flags &= ~lt::torrent_flags::disable_v1_hashes;

	atp.save_path = save_path(0);
	if (flags & tx::web_seed)
		atp.url_seeds.emplace_back("http://2.2.2.2:8080/");

#if TORRENT_ABI_VERSION < 4
	auto atp_copy = atp;
#endif
	if (flags & tx::magnet_download)
	{
		atp.info_hashes = atp.ti->info_hashes();
#if TORRENT_USE_SSL
		// the root certificate normally travels embedded in the .torrent
		// file (ti), which a magnet download doesn't have, so give it to
		// the downloader directly instead
		if (flags & tx::ssl)
			atp.root_certificate = ssl_root_cert;
#endif
		atp.ti.reset();
	}

	ses[0]->async_add_torrent(atp);

	sim::timer t(sim, timeout, [&](boost::system::error_code const&)
	{
#if TORRENT_ABI_VERSION < 4
		auto h = ses[0]->get_torrents();
		auto ti = h[0].torrent_file_with_hashes();

		// if we're a seed, we should definitely have the torrent info. If we're
		// note a seed, we may still have the torrent_info in case it's a v1
		// torrent
		if (is_seed(*ses[0])) TEST_CHECK(ti);

		if (ti)
		{
			if (ti->v2())
				TEST_EQUAL(ti->v2_piece_hashes_verified(), true);

			{
				auto downloaded = serialize(*ti);
				auto added = serialize(atp_copy);
				TEST_CHECK(downloaded == added);
			}
		}
#endif

		// a piece failing its hash check is expected: when the seed deliberately
		// sends corrupt data (tx::corruption); when the downloader starts out
		// with deliberately wrong data already on disk (existing_files_mode::
		// full_invalid / partial_valid), since that's discovered via the same
		// piece-verification path as a bad download; and when a piece is
		// in flight but incomplete at the moment resume data is saved
		// (tx::resume_restart), which can legitimately need re-verifying once
		// restored
		bool const expect_hash_failure = bool(flags & tx::corruption)
			|| bool(flags & tx::resume_restart)
			|| downloader_disk_constructor.files == existing_files_mode::full_invalid
			|| downloader_disk_constructor.files == existing_files_mode::partial_valid;
		if (!expect_hash_failure)
		{
			TEST_CHECK(!hash_failure);
			TEST_CHECK(!peer_error);
		}

		test(ses);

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

bool run_matrix_test(test_transfer_flags_t const flags, existing_files_mode const files);

void no_init(lt::session& ses0, lt::session& ses1);


struct combine_t
{
	combine_t() {}

	void operator()(lt::session& s, lt::alert const* a)
	{
		for (auto& h : m_handlers)
			h(s, a);
	}

	void add(std::function<void(lt::session&, lt::alert const*)> h)
	{
		m_handlers.emplace_back(std::move(h));
	}

	std::vector<std::function<void(lt::session&, lt::alert const*)>> m_handlers;
};

// this alert handler records all pieces that complete and pass hash check into
// the set passed in to its constructor
struct record_finished_pieces
{
	record_finished_pieces(std::set<lt::piece_index_t>& p);
	void operator()(lt::session&, lt::alert const* a) const;
	std::set<lt::piece_index_t>* m_passed;
};

// this alert handler will save resume data, remove the torrent and add it back
// resuming from the saved state
struct restore_from_resume
{
	restore_from_resume();
	void operator()(lt::session&, lt::alert const* a);

	lt::time_point m_last_check;
	std::vector<char> m_resume_buffer;
	bool m_triggered = false;
	bool m_done = false;
};

struct expect_seed
{
	expect_seed(bool e);
	void operator()(std::shared_ptr<lt::session> ses[2]) const;
	bool m_expect;
};

int blocks_per_piece(test_transfer_flags_t const flags);
int num_pieces(test_transfer_flags_t const flags);

template <typename F>
void run_all_combinations(F fun)
{
	for (test_transfer_flags_t piece_size : {test_transfer_flags_t{}, tx::odd_pieces, tx::small_pieces, tx::large_pieces})
		for (test_transfer_flags_t web_seed : {tx::web_seed, test_transfer_flags_t{}})
			for (test_transfer_flags_t corruption : {test_transfer_flags_t{}, tx::corruption})
				for (test_transfer_flags_t bt_version : {test_transfer_flags_t{}, tx::v2_only, tx::v1_only, tx::disable_v1_hashes})
					for (test_transfer_flags_t magnet : {test_transfer_flags_t{}, tx::magnet_download})
						for (test_transfer_flags_t multi_file : {test_transfer_flags_t{}, tx::multiple_files})
							for (test_transfer_flags_t resume : {tx::resume_restart, test_transfer_flags_t{}})
#if TORRENT_USE_SSL
								for (test_transfer_flags_t ssl : {test_transfer_flags_t{}, tx::ssl})
#else
								for (test_transfer_flags_t ssl : {test_transfer_flags_t{}})
#endif
									if (fun(piece_size | bt_version | magnet | multi_file | web_seed
											| corruption | resume | ssl))
										return;
}

#endif
