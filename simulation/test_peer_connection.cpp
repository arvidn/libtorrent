/*

Copyright (c) 2021, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include <array>
#include <functional>
#include <limits>
#include <string>
#include <string_view>
#include <memory>
#include <vector>

#include "libtorrent/session.hpp"
#include "libtorrent/session_params.hpp"
#include "libtorrent/torrent_handle.hpp"
#include "libtorrent/settings_pack.hpp"
#include "libtorrent/alert_types.hpp"
#include "libtorrent/disabled_disk_io.hpp"
#include "libtorrent/aux_/random.hpp"
#include "libtorrent/aux_/io_bytes.hpp"
#include "libtorrent/aux_/peer_connection.hpp"
#include "libtorrent/aux_/torrent.hpp"
#include "libtorrent/torrent_flags.hpp"
#include "libtorrent/create_torrent.hpp"
#include "libtorrent/load_torrent.hpp"
#include "libtorrent/torrent_info.hpp"
#include "libtorrent/bencode.hpp"
#include "settings.hpp"
#include "fake_peer.hpp"
#include "utils.hpp"
#include "test_utils.hpp"
#include "setup_transfer.hpp"
#include "create_torrent.hpp"
#include "disk_io.hpp"
#include "simulator/simulator.hpp"
#include "simulator/utils.hpp"
#include "simulator/queue.hpp"

// a dummy SHA-1 hash: `fill` repeated to fill all 20 bytes
lt::sha1_hash dummy_sha1(char const fill = 'a')
{
	return lt::sha1_hash(std::string(20, fill).c_str());
}

// a dummy SHA-256 hash: `fill` repeated to fill all 32 bytes
lt::sha256_hash dummy_sha256(char const fill = 'a')
{
	return lt::sha256_hash(std::string(32, fill).c_str());
}

// Shared core for every test in this file: creates a session, adds
// `params` to it, connects a single fake_peer presenting `connect_ih` in
// its handshake, invokes peer_fun(fake_peer&) once the connection is up,
// and forwards every subsequent alert to test(alert const*). `connect_ih`
// is independent of what's in `params` so callers can exercise a
// mismatched or not-yet-resolved info-hash (e.g. a magnet add). Without a
// `disk_io` constructor, the session uses disabled_disk_io, except in seed
// mode.
template <typename PeerFun, typename TestFun>
void run_fake_peer_session(lt::add_torrent_params params,
	lt::sha1_hash const& connect_ih,
	PeerFun&& peer_fun,
	TestFun&& test,
	lt::disk_io_constructor_type disk_io = {})
{
	sim::default_config cfg;
	sim::simulation sim{cfg};
	auto ios = std::make_unique<sim::asio::io_context>(sim, lt::make_address_v4("50.0.0.1"));
	lt::session_proxy zombie;

	lt::session_params sp;
	sp.settings = settings();
	sp.settings.set_int(lt::settings_pack::alert_mask, lt::alert_category::all & ~lt::alert_category::stats);
	if (disk_io)
		sp.disk_io_constructor = std::move(disk_io);
	else if (!(params.flags & lt::torrent_flags::seed_mode))
		sp.disk_io_constructor = lt::disabled_disk_io_constructor;

	// create session
	std::shared_ptr<lt::session> ses = std::make_shared<lt::session>(sp, *ios);

	auto peer = std::make_unique<fake_peer>(sim, "60.0.0.1");

	params.flags &= ~lt::torrent_flags::auto_managed;
	params.flags &= ~lt::torrent_flags::paused;
	ses->async_add_torrent(std::move(params));

	bool connected = false;
	print_alerts(*ses, [&](lt::session&, lt::alert const* a) {
		if (!connected && lt::alert_cast<lt::add_torrent_alert>(a))
		{
			connected = true;
			peer->connect_to(ep("50.0.0.1", 6881), connect_ih);
			peer_fun(*peer.get());
		}
		if (connected)
			test(a);
	});

	// set up a timer to fire later, to shut down
	sim::timer t2(sim, lt::seconds(700)
		, [&](boost::system::error_code const&)
	{
		// shut down
		zombie = ses->abort();
		ses.reset();
	});

	sim.run();
}

// a torrent with valid metadata from the start (the common case: most
// protocol edge cases don't care how the torrent got its metadata)
template <typename PeerFun, typename TestFun>
void test_peer(lt::torrent_flags_t const flags, PeerFun&& peer_fun, TestFun&& test)
{
	lt::add_torrent_params params = (flags & lt::torrent_flags::seed_mode)
		? ::create_torrent(0, true)
		: ::create_torrent(0, false);
	int const num_pieces = params.ti->num_pieces();
	lt::sha1_hash const info_hash = params.ti->info_hash();
	params.flags |= flags;

	run_fake_peer_session(
		std::move(params), info_hash, [&](fake_peer& p) { peer_fun(p, num_pieces); }, test);
}

// a torrent added as a magnet (info-hash only, no metadata); peer_fun is
// responsible for delivering matching metadata via BEP 9 first, if the
// case needs the torrent to actually acquire it. Useful for edge cases
// around the acquire-metadata transition (torrent::set_metadata()),
// which a torrent that already has valid metadata never exercises.
template <typename PeerFun, typename TestFun>
void test_peer_magnet(lt::info_hash_t const& hashes,
	PeerFun&& peer_fun,
	TestFun&& test,
	lt::disk_io_constructor_type disk_io = {})
{
	lt::add_torrent_params params;
	params.info_hashes = hashes;
	params.save_path = ".";

	run_fake_peer_session(std::move(params), hashes.get_best(), peer_fun, test, std::move(disk_io));
}

struct peer_errors
{
	void operator()(lt::alert const* a)
	{
		auto* pe = lt::alert_cast<lt::peer_error_alert>(a);
		if (!pe) return;
		alerts.push_back(pe->error);
	}

	std::vector<lt::error_code> alerts;
};

struct peer_disconnects
{
	void operator()(lt::alert const* a)
	{
		// when we're expecting an orderly disconnect, make sure we don't also
		// get a peer-error.
		TEST_CHECK(lt::alert_cast<lt::peer_error_alert>(a) == nullptr);

		auto* pd = lt::alert_cast<lt::peer_disconnected_alert>(a);
		if (!pd) return;
		alerts.push_back(pd->error);
	}

	std::vector<lt::error_code> alerts;
};

struct invalid_requests
{
	void operator()(lt::alert const* a)
	{
		// we don't expect a peer error
		TEST_CHECK(lt::alert_cast<lt::peer_error_alert>(a) == nullptr);

		auto* ir = lt::alert_cast<lt::invalid_request_alert>(a);
		if (!ir) return;
		alerts.push_back(ir->request);
	}

	std::vector<lt::peer_request> alerts;
};

using vec = std::vector<lt::error_code>;
using reqs = std::vector<lt::peer_request>;

TORRENT_TEST(alternate_have_all_have_none)
{
	peer_disconnects d;
	test_peer({}, [](fake_peer& p, int)
		{
			p.send_have_all();
			p.send_have_none();
			p.send_have_all();
			p.send_have_none();
		}
		, d);
	TEST_CHECK(d.alerts == vec{lt::errors::timed_out_inactivity});
}

TORRENT_TEST(alternate_have_all_have_none_seed)
{
	peer_disconnects d;
	test_peer(lt::torrent_flags::seed_mode, [](fake_peer& p, int)
		{
			p.send_have_all();
			p.send_have_none();
			p.send_have_all();
			p.send_have_none();
		}
		, d);
	TEST_CHECK(d.alerts == vec{lt::errors::upload_upload_connection});
}

TORRENT_TEST(bitfield_and_have_none)
{
	peer_disconnects d;
	test_peer({}, [](fake_peer& p, int const num_pieces)
		{
			std::vector<bool> bitfield(num_pieces, false);
			bitfield[lt::aux::random(num_pieces)] = true;
			p.send_bitfield(bitfield);
			p.send_have_none();
		}
		, d);
	TEST_CHECK(d.alerts == vec{lt::errors::timed_out_inactivity});
}

TORRENT_TEST(bitfield_and_have_all)
{
	peer_disconnects d;
	test_peer({}, [](fake_peer& p, int const num_pieces)
		{
			std::vector<bool> bitfield(num_pieces, false);
			bitfield[lt::aux::random(num_pieces)] = true;
			p.send_bitfield(bitfield);
			p.send_have_all();
		}
		, d);
	TEST_CHECK(d.alerts == vec{lt::errors::timed_out_inactivity});
}

TORRENT_TEST(full_bitfield_and_have_all)
{
	peer_disconnects d;
	test_peer({}, [](fake_peer& p, int const num_pieces)
		{
			std::vector<bool> bitfield(num_pieces, true);
			p.send_bitfield(bitfield);
			p.send_have_all();
		}
		, d);
	TEST_CHECK(d.alerts == vec{lt::errors::timed_out_inactivity});
}

TORRENT_TEST(full_bitfield_and_have_none)
{
	peer_disconnects d;
	test_peer({}, [](fake_peer& p, int const num_pieces)
		{
			std::vector<bool> bitfield(num_pieces, true);
			p.send_bitfield(bitfield);
			p.send_have_none();
		}
		, d);
	TEST_CHECK(d.alerts == vec{lt::errors::timed_out_inactivity});
}

TORRENT_TEST(invalid_request)
{
	invalid_requests e;
	test_peer({}, [](fake_peer& p, int const num_pieces)
		{
			p.send_interested();
			p.send_request(1_piece, 0);
		}
		, e);
	TEST_CHECK((e.alerts == reqs{lt::peer_request{1_piece, 0, lt::default_block_size}}));
}

TORRENT_TEST(large_message)
{
	peer_errors e;
	test_peer({}, [](fake_peer& p, int const num_pieces)
		{
			p.send_large_message();
		}
		, e);
	TEST_CHECK(e.alerts == vec{lt::errors::packet_too_large});
}

TORRENT_TEST(have_all_invalid_msg)
{
	peer_errors e;
	test_peer({}, [](fake_peer& p, int const num_pieces)
		{
			p.send_have_all();
			p.send_invalid_message();
		}
		, e);
	TEST_CHECK(e.alerts == vec{lt::errors::invalid_message});
}

TORRENT_TEST(invalid_message)
{
	peer_errors e;
	test_peer({}, [](fake_peer& p, int const num_pieces)
		{
			p.send_invalid_message();
		}
		, e);
	TEST_CHECK(e.alerts == vec{lt::errors::invalid_message});
}

TORRENT_TEST(short_bitfield)
{
	peer_errors e;
	test_peer({}, [](fake_peer& p, int const num_pieces)
		{
			std::vector<bool> bitfield(num_pieces - 1, true);
			p.send_bitfield(bitfield);
		}
		, e);
	TEST_CHECK(e.alerts == vec{lt::errors::invalid_bitfield_size});
}

TORRENT_TEST(long_bitfield)
{
	peer_errors e;
	test_peer({}, [](fake_peer& p, int const num_pieces)
		{
			std::vector<bool> bitfield(num_pieces + 9, true);
			p.send_bitfield(bitfield);
		}
		, e);
	TEST_CHECK(e.alerts == vec{lt::errors::invalid_bitfield_size});
}

// verify that a peer_disconnected_alert is posted even when the connection
// is torn down before being associated with a torrent (i.e. before the
// handshake completes successfully). Here the peer sends an info-hash that
// doesn't match any torrent in the session.
TORRENT_TEST(disconnect_unknown_info_hash)
{
	peer_disconnects d;
	run_fake_peer_session(::create_torrent(0, false), dummy_sha1('0'), [](fake_peer&) {}, d);
	TEST_CHECK(d.alerts == vec{lt::errors::invalid_info_hash});
}

// A peer's claims made during the BT handshake, in particular the
// v2-upgrade bit (reserved byte 7, bit 0x10), don't necessarily match what
// the torrent's metadata turns out to describe. A magnet link's info-hash
// alone doesn't establish whether the metadata will describe a hybrid
// (v1 + v2) torrent, so such a claim is recorded speculatively (see
// bt_peer_connection.cpp's handshake handling and torrent::set_metadata()
// in src/torrent.cpp) and must be corrected once metadata resolves the
// question, or v2 hash-exchange code (hash_picker,
// torrent::get_hashes()/add_hashes()) can be reached for a torrent with no
// per-file merkle trees at all.

struct built_torrent
{
	lt::info_hash_t hashes;
	std::vector<char> metadata; // raw bencoded info-dict, for set_metadata()
};

built_torrent from_params(lt::add_torrent_params const& atp)
{
	built_torrent ret;
	ret.hashes = atp.ti->info_hashes();
	auto const info = atp.ti->info_section();
	ret.metadata.assign(info.begin(), info.end());
	return ret;
}

// the metadata must fit in a single ut_metadata piece (16 kiB)
void send_metadata(fake_peer& p, std::vector<char> const& metadata)
{
	int const ut_metadata_piece_size = 16 * 1024;
	if (int(metadata.size()) > ut_metadata_piece_size)
	{
		TEST_ERROR("metadata does not fit in a single ut_metadata piece: "
			+ std::to_string(metadata.size()));
		return;
	}

	// d1:md11:ut_metadatai2ee13:metadata_sizei<N>ee
	std::string const extended_handshake =
		"d1:md11:ut_metadatai2ee13:metadata_sizei" + std::to_string(metadata.size()) + "ee";
	p.send_extended(0, extended_handshake);

	// d8:msg_typei1e5:piecei0e10:total_sizei<N>ee<metadata>
	std::string metadata_piece =
		"d8:msg_typei1e5:piecei0e10:total_sizei" + std::to_string(metadata.size()) + "ee";
	metadata_piece.insert(metadata_piece.end(), metadata.begin(), metadata.end());
	p.send_extended(2, metadata_piece);
}

// a single-file, single-piece torrent, either v1-only or genuinely hybrid
lt::add_torrent_params build_torrent_params(bool const hybrid)
{
	std::vector<lt::create_file_entry> fs;
	fs.emplace_back("test-torrent/file.txt", 16 * 1024);
	lt::create_torrent t(std::move(fs), 16 * 1024);

	for (lt::piece_index_t i : t.piece_range())
		t.set_hash(i, dummy_sha1());

	if (hybrid)
	{
		for (lt::file_index_t const f : t.file_range())
			for (lt::piece_index_t::diff_type i : t.file_piece_range(f))
				t.set_hash2(f, i, dummy_sha256());
	}

	std::vector<char> buf;
	lt::bencode(std::back_inserter(buf), t.generate());
	return lt::load_torrent_buffer(buf);
}

built_torrent build_torrent(bool const hybrid) { return from_params(build_torrent_params(hybrid)); }

// BEP 78 hash_request / hashes / hash_reject payload: a 32-byte file root
// followed by 4 big-endian int32 fields (base, index, count,
// proof_layers). The content doesn't matter for these cases, since the
// checks under test run before any of it is parsed.
std::vector<char> hash_msg_payload() { return std::vector<char>(32 + 4 * 4, '\0'); }

// reserved bytes advertising BEP 10 (extended protocol) plus the
// v2-upgrade bit (byte 7, bit 0x10)
std::array<char, 8> const v2_claim_reserved{0, 0, 0, 0, 0, 0x10, 0, 0x10};
// reserved bytes advertising only BEP 10 (extended protocol)
std::array<char, 8> const no_v2_claim_reserved{0, 0, 0, 0, 0, 0x10, 0, 0};

// runs one edge case: what torrent the peer connects to, what it claims and
// sends, and what libtorrent is expected to do about it. New cases can be
// added here without adding new plumbing.
void run_metadata_edge_case(bool const hybrid_torrent,
	std::array<char, 8> const& reserved,
	int const follow_up_msg // -1 = none, else a raw BT message type (e.g. 21/22/23)
	,
	bool const expect_metadata,
	bool const expect_peer_error)
{
	built_torrent const bt = build_torrent(hybrid_torrent);
	// did the torrent acquire metadata, and was that accompanied by a peer
	// error (e.g. the peer got disconnected once metadata resolved a claim
	// it made in the handshake to be false)?
	bool metadata_received = false;
	bool peer_error = false;
	test_peer_magnet(
		bt.hashes,
		[&](fake_peer& p) {
			p.set_reserved_bits(reserved);
			send_metadata(p, bt.metadata);

			if (follow_up_msg >= 0)
				p.send_message(std::uint8_t(follow_up_msg), hash_msg_payload());
		},
		[&](lt::alert const* a) {
			if (lt::alert_cast<lt::metadata_received_alert>(a))
				metadata_received = true;
			if (lt::alert_cast<lt::peer_error_alert>(a))
				peer_error = true;
		});

	TEST_EQUAL(metadata_received, expect_metadata);
	TEST_EQUAL(peer_error, expect_peer_error);
}

// peers don't necessarily agree on the size of the metadata. One announcing
// the wrong size must not prevent us from downloading the metadata from
// another one
TORRENT_TEST(metadata_size_disagreement)
{
	built_torrent const bt = build_torrent(false);
	std::string const size = std::to_string(bt.metadata.size());
	std::string const wrong_size = std::to_string(bt.metadata.size() + 1);

	sim::default_config cfg;
	sim::simulation sim{cfg};
	auto ios = std::make_unique<sim::asio::io_context>(sim, lt::make_address_v4("50.0.0.1"));
	lt::session_proxy zombie;

	lt::session_params sp;
	sp.settings = settings();
	sp.disk_io_constructor = lt::disabled_disk_io_constructor;
	std::shared_ptr<lt::session> ses = std::make_shared<lt::session>(sp, *ios);

	fake_peer honest(sim, "60.0.0.1");
	fake_peer liar(sim, "60.0.0.2");

	lt::add_torrent_params params;
	params.info_hashes = bt.hashes;
	params.save_path = ".";
	params.flags &= ~lt::torrent_flags::auto_managed;
	params.flags &= ~lt::torrent_flags::paused;
	ses->async_add_torrent(std::move(params));

	bool metadata_received = false;
	print_alerts(*ses, [&](lt::session&, lt::alert const* a) {
		if (lt::alert_cast<lt::metadata_received_alert>(a))
			metadata_received = true;
	});

	// we request the metadata from this peer
	sim::timer t1(sim, lt::seconds(1), [&](boost::system::error_code const&) {
		honest.set_reserved_bits(no_v2_claim_reserved);
		honest.send_extended(0, "d1:md11:ut_metadatai2ee13:metadata_sizei" + size + "ee");
		honest.connect_to(ep("50.0.0.1", 6881), bt.hashes.get_best());
	});

	// before it responds, another peer says the metadata has a different size
	sim::timer t2(sim, lt::seconds(2), [&](boost::system::error_code const&) {
		liar.set_reserved_bits(no_v2_claim_reserved);
		liar.send_extended(0, "d1:md11:ut_metadatai2ee13:metadata_sizei" + wrong_size + "ee");
		liar.connect_to(ep("50.0.0.1", 6881), bt.hashes.get_best());
	});

	sim::timer t3(sim, lt::seconds(3), [&](boost::system::error_code const&) {
		std::string piece = "d8:msg_typei1e5:piecei0e10:total_sizei" + size + "ee";
		piece.insert(piece.end(), bt.metadata.begin(), bt.metadata.end());
		honest.send_extended(2, piece);
		honest.flush_send_buffer();
	});

	sim::timer t4(sim, lt::seconds(10), [&](boost::system::error_code const&) {
		zombie = ses->abort();
		ses.reset();
	});

	sim.run();

	TEST_CHECK(metadata_received);
}

// the first peer we connect to announces the wrong size, and sends a piece of
// that size. This must not prevent us from downloading the metadata from a
// peer connecting later
TORRENT_TEST(metadata_wrong_size_first_peer)
{
	built_torrent const bt = build_torrent(false);
	std::string const size = std::to_string(bt.metadata.size());
	// the lying peer never sends the second piece
	std::string const wrong_size = std::to_string(2 * 16 * 1024);

	sim::default_config cfg;
	sim::simulation sim{cfg};
	auto ios = std::make_unique<sim::asio::io_context>(sim, lt::make_address_v4("50.0.0.1"));
	lt::session_proxy zombie;

	lt::session_params sp;
	sp.settings = settings();
	sp.disk_io_constructor = lt::disabled_disk_io_constructor;
	std::shared_ptr<lt::session> ses = std::make_shared<lt::session>(sp, *ios);

	fake_peer liar(sim, "60.0.0.1");
	fake_peer honest(sim, "60.0.0.2");

	lt::add_torrent_params params;
	params.info_hashes = bt.hashes;
	params.save_path = ".";
	params.flags &= ~lt::torrent_flags::auto_managed;
	params.flags &= ~lt::torrent_flags::paused;
	ses->async_add_torrent(std::move(params));

	bool metadata_received = false;
	print_alerts(*ses, [&](lt::session&, lt::alert const* a) {
		if (lt::alert_cast<lt::metadata_received_alert>(a))
			metadata_received = true;
	});

	sim::timer t1(sim, lt::seconds(1), [&](boost::system::error_code const&) {
		liar.set_reserved_bits(no_v2_claim_reserved);
		liar.send_extended(0, "d1:md11:ut_metadatai2ee13:metadata_sizei" + wrong_size + "ee");
		liar.connect_to(ep("50.0.0.1", 6881), bt.hashes.get_best());
	});

	sim::timer t2(sim, lt::seconds(2), [&](boost::system::error_code const&) {
		std::string piece = "d8:msg_typei1e5:piecei0e10:total_sizei" + wrong_size + "ee";
		piece.append(16 * 1024, 'x');
		liar.send_extended(2, piece);
		liar.flush_send_buffer();
	});

	sim::timer t3(sim, lt::seconds(3), [&](boost::system::error_code const&) {
		honest.set_reserved_bits(no_v2_claim_reserved);
		honest.send_extended(0, "d1:md11:ut_metadatai2ee13:metadata_sizei" + size + "ee");
		honest.connect_to(ep("50.0.0.1", 6881), bt.hashes.get_best());
	});

	sim::timer t4(sim, lt::seconds(4), [&](boost::system::error_code const&) {
		std::string piece = "d8:msg_typei1e5:piecei0e10:total_sizei" + size + "ee";
		piece.insert(piece.end(), bt.metadata.begin(), bt.metadata.end());
		honest.send_extended(2, piece);
		honest.flush_send_buffer();
	});

	sim::timer t5(sim, lt::seconds(10), [&](boost::system::error_code const&) {
		zombie = ses->abort();
		ses.reset();
	});

	sim.run();

	TEST_CHECK(metadata_received);
}

// v1-only torrent, peer falsely claims v2 support: the claim is recorded
// speculatively (see above) and must not survive metadata resolving to
// v1-only.

// maybe_send_hash_request() constructs a hash_picker for this file once
// metadata arrives; must not crash despite no known v2 hashes for a
// v1-only torrent, no crafted hash-exchange message required
TORRENT_TEST(v1_only_false_v2_claim_survives_metadata)
{
	run_metadata_edge_case(false, v2_claim_reserved, -1, true, false);
}

TORRENT_TEST(v1_only_false_v2_claim_rejects_hash_request)
{
	run_metadata_edge_case(false, v2_claim_reserved, 21, true, true);
}

TORRENT_TEST(v1_only_false_v2_claim_rejects_unsolicited_hashes)
{
	run_metadata_edge_case(false, v2_claim_reserved, 22, true, true);
}

TORRENT_TEST(v1_only_false_v2_claim_rejects_hash_reject)
{
	run_metadata_edge_case(false, v2_claim_reserved, 23, true, true);
}

// v1-only torrent, peer makes no v2 claim: hash messages are rejected for
// any peer that never claimed v2 support.

TORRENT_TEST(v1_only_honest_claim_survives_metadata)
{
	run_metadata_edge_case(false, no_v2_claim_reserved, -1, true, false);
}

TORRENT_TEST(v1_only_honest_claim_rejects_hash_request)
{
	run_metadata_edge_case(false, no_v2_claim_reserved, 21, true, true);
}

// hybrid torrent, peer honestly claims v2 support: a legitimate v2 peer on
// a torrent that actually has v2 hashes must not be penalized.

TORRENT_TEST(hybrid_honest_v2_claim_survives_metadata)
{
	run_metadata_edge_case(true, v2_claim_reserved, -1, true, false);
}

TORRENT_TEST(hybrid_honest_v2_claim_hash_request_not_rejected)
{
	// an unrecognized file-root gets a hash_reject reply, not a disconnect
	run_metadata_edge_case(true, v2_claim_reserved, 21, true, false);
}

// A peer that was connected while the torrent had no metadata stays
// connected when the metadata arrives and the files are checked. Piece data
// it sends during the check must not be written, since the check may be
// hashing the same piece, and a disk_interface may only see one async_hash()
// per piece between fences.
TORRENT_TEST(piece_while_checking_is_discarded)
{
	built_torrent const bt = from_params(::create_test_torrent(10, lt::create_torrent::v1_only, 4));

	bool metadata_received = false;
	bool unwanted_block = false;
	bool checked = false;
	bool unwanted_block_while_checking = false;
	bool block_finished = false;
	test_peer_magnet(
		bt.hashes,
		[&](fake_peer& p) {
			// BEP 10 and the fast extension, for have_all
			p.set_reserved_bits({0, 0, 0, 0, 0, 0x10, 0, 0x04});
			send_metadata(p, bt.metadata);
			p.send_have_all();
			p.send_message(1); // unchoke

			// unrequested, and of the piece the check is still hashing
			std::vector<char> const block(8 + lt::default_block_size, '\0');
			p.send_message(7, block);
		},
		[&](lt::alert const* a) {
			if (lt::alert_cast<lt::metadata_received_alert>(a))
				metadata_received = true;
			if (lt::alert_cast<lt::unwanted_block_alert>(a))
			{
				unwanted_block = true;
				unwanted_block_while_checking = !checked;
			}
			if (lt::alert_cast<lt::torrent_checked_alert>(a))
				checked = true;
			if (lt::alert_cast<lt::block_finished_alert>(a))
				block_finished = true;
		},
		// some files are on disk, so the torrent is checked once it has
		// metadata. Delaying the hash of piece 0 keeps the check running until
		// the peer's piece data has arrived
		test_disk()
			.set_files(existing_files_mode::partial_valid)
			.set_slow_hash(lt::piece_index_t{0}, lt::seconds(10)));

	TEST_CHECK(metadata_received);
	TEST_CHECK(checked);
	// otherwise the test did not exercise the check
	TEST_CHECK(unwanted_block);
	TEST_CHECK(unwanted_block_while_checking);
	TEST_CHECK(!block_finished);
}

namespace {

// sends block 0 of pieces [0, count) without being asked, and returns whether
// the peer was disconnected for it
bool send_unsolicited_blocks(int const count)
{
	int unwanted_blocks = 0;
	bool block_finished = false;
	bool disconnected = false;
	test_peer(
		{},
		[&](fake_peer& p, int const num_pieces) {
			TEST_CHECK(count <= num_pieces);
			// keep the peer choked and uninteresting, so nothing is requested
			for (int i = 0; i < count; ++i)
			{
				std::vector<char> block(8 + lt::default_block_size, '\0');
				block[3] = char(i);
				p.send_message(7, block);
			}
		},
		[&](lt::alert const* const a) {
			if (lt::alert_cast<lt::unwanted_block_alert>(a))
				++unwanted_blocks;
			if (lt::alert_cast<lt::block_finished_alert>(a))
				block_finished = true;
			if (auto const* const pe = lt::alert_cast<lt::peer_error_alert>(a))
			{
				if (pe->error == lt::errors::invalid_piece)
					disconnected = true;
			}
		});
	TEST_EQUAL(unwanted_blocks, count);
	TEST_CHECK(!block_finished);
	return disconnected;
}

}

// unsolicited blocks are discarded. A peer is tolerated until it has used up
// its trust points
TORRENT_TEST(unsolicited_blocks_are_discarded) { TEST_CHECK(!send_unsolicited_blocks(7)); }

TORRENT_TEST(unsolicited_blocks_disconnect) { TEST_CHECK(send_unsolicited_blocks(8)); }

// blocks requested before the torrent became a seed are not unsolicited, even
// when they arrive out of order
TORRENT_TEST(requested_blocks_after_seeding_out_of_order)
{
	int constexpr blocks_per_piece = 2;
	lt::add_torrent_params params =
		::create_test_torrent(2, lt::create_torrent::v1_only, blocks_per_piece);
	auto const ti = params.ti;
	lt::sha1_hash const info_hash = ti->info_hash();

	fake_peer* peer = nullptr;
	lt::torrent_handle h;
	int requests = 0;
	bool seeding = false;
	int unwanted_blocks = 0;
	bool peer_error = false;
	run_fake_peer_session(
		std::move(params),
		info_hash,
		[&](fake_peer& p) {
			peer = &p;
			p.set_reserved_bits({0, 0, 0, 0, 0, 0, 0, 0x04});
			// only piece 0, so the peer isn't a seed and stays connected once
			// we are
			std::vector<bool> pieces(std::size_t(ti->num_pieces()), false);
			pieces[0] = true;
			p.send_bitfield(pieces);
			p.send_message(1); // unchoke
		},
		[&](lt::alert const* a) {
			if (auto const* const at = lt::alert_cast<lt::add_torrent_alert>(a))
				h = at->handle;
			if (auto const* const pl = lt::alert_cast<lt::peer_log_alert>(a))
			{
				if (pl->direction == lt::peer_log_alert::outgoing_message
					&& pl->event_type == lt::peer_log_alert::request
					&& ++requests == blocks_per_piece)
				{
					// become a seed while both blocks of piece 0 are in flight
					for (lt::piece_index_t const piece : ti->piece_range())
					{
						std::vector<char> data(std::size_t(ti->piece_size(piece)));
						lt::peer_request const r{piece, 0, ti->piece_size(piece)};
						generate_block(data.data(), r, 0, ti->piece_length(), 0);
						h.add_piece(piece, data.data());
					}
				}
			}
			if (auto const* const sc = lt::alert_cast<lt::state_changed_alert>(a))
			{
				if (sc->state == lt::torrent_status::seeding && !seeding)
				{
					seeding = true;
					for (int const block : {1, 0})
					{
						std::vector<char> msg(8 + lt::default_block_size);
						lt::peer_request const r{lt::piece_index_t{0},
							block * lt::default_block_size,
							lt::default_block_size};
						char* ptr = msg.data();
						lt::aux::write_uint32(0, ptr);
						lt::aux::write_uint32(r.start, ptr);
						generate_block(msg.data() + 8, r, 0, ti->piece_length(), 0);
						peer->send_message(7, msg);
					}
					peer->flush_send_buffer();
				}
			}
			if (lt::alert_cast<lt::unwanted_block_alert>(a))
				++unwanted_blocks;
			if (lt::alert_cast<lt::peer_error_alert>(a))
				peer_error = true;
		},
		test_disk());

	// otherwise the test did not exercise the seed path
	TEST_EQUAL(requests, blocks_per_piece);
	TEST_CHECK(seeding);
	TEST_EQUAL(unwanted_blocks, 0);
	TEST_CHECK(!peer_error);
}

// A piece deadline set while the files are being checked must not issue
// time-critical requests until the check is done, since the requested piece
// data could not be written during the check
TORRENT_TEST(time_critical_request_while_checking)
{
	built_torrent const bt = from_params(::create_test_torrent(10, lt::create_torrent::v1_only, 4));

	bool checked = false;
	bool requested_while_checking = false;
	bool requested = false;
	test_peer_magnet(
		bt.hashes,
		[&](fake_peer& p) {
			// BEP 10 and the fast extension, for have_all
			p.set_reserved_bits({0, 0, 0, 0, 0, 0x10, 0, 0x04});
			send_metadata(p, bt.metadata);
			p.send_have_all();
			p.send_message(1); // unchoke
		},
		[&](lt::alert const* a) {
			if (auto const* mr = lt::alert_cast<lt::metadata_received_alert>(a))
			{
				// partial_valid leaves the second half missing
				mr->handle.set_piece_deadline(lt::piece_index_t{9}, 0);
			}
			if (lt::alert_cast<lt::block_downloading_alert>(a))
			{
				requested = true;
				if (!checked)
					requested_while_checking = true;
			}
			if (lt::alert_cast<lt::torrent_checked_alert>(a))
				checked = true;
		},
		// delaying the hash of piece 0 keeps the check running across several
		// second_tick()s, which is when time-critical pieces are requested
		test_disk()
			.set_files(existing_files_mode::partial_valid)
			.set_slow_hash(lt::piece_index_t{0}, lt::seconds(10)));

	TEST_CHECK(checked);
	TEST_CHECK(!requested_while_checking);
	// otherwise the peer could not have been sent requests at all
	TEST_CHECK(requested);
}

// Sending a time-critical request moves its bytes between two queues. This
// must not change its estimated completion time when the rate is unchanged.
TORRENT_TEST(download_queue_time)
{
	using namespace lt;
	using namespace lt::aux;

	sim::default_config cfg;
	sim::simulation sim{cfg};
	sim::asio::io_context ios{sim, make_address_v4("50.0.0.1")};
	lt::session_proxy zombie;

	lt::session_params sp;
	sp.settings = settings();
	sp.disk_io_constructor = lt::disabled_disk_io_constructor;
	auto ses = std::make_shared<lt::session>(sp, ios);
	fake_peer peer(sim, "60.0.0.1");

	auto params = ::create_torrent(0, false);
	params.flags &= ~(torrent_flags::auto_managed | torrent_flags::paused);
	auto const ih = params.ti->info_hash();
	torrent_handle h;
	print_alerts(*ses, [&](lt::session&, lt::alert const* a) {
		if (auto const* at = alert_cast<add_torrent_alert>(a))
		{
			h = at->handle;
			peer.connect_to(ep("50.0.0.1", 6881), ih);
			// Keep the peer choked so the regular picker does not interfere.
			peer.send_have_all();
		}
	});
	ses->async_add_torrent(std::move(params));

	bool checked = false;
	sim::timer t1(sim, seconds(1), [&](error_code const&) {
		auto const tor = h.native_handle();
		TEST_EQUAL(tor->num_peers(), 1);
		if (tor->num_peers() != 1)
			return;
		auto* p = *tor->begin();
		TEST_CHECK(p->request_queue().empty());
		TEST_CHECK(p->download_queue().empty());

		// No payload has arrived, so the estimate uses the 50 B/s floor.
		TEST_EQUAL(total_milliseconds(p->download_queue_time()), 0);
		TEST_EQUAL(total_milliseconds(p->download_queue_time(0x4000)), 327680);
		// Converting bytes to milliseconds must not overflow a 32-bit int.
		TEST_EQUAL(total_milliseconds(p->download_queue_time(std::numeric_limits<int>::max())),
			42949672940LL);

		TEST_CHECK(
			p->add_request(piece_block(piece_index_t(0), 0), peer_connection::time_critical));
		TEST_EQUAL(total_milliseconds(p->download_queue_time()), 327680);
		TEST_EQUAL(total_milliseconds(p->download_queue_time(0x4000)), 655360);
		p->send_block_requests();
	});

	sim::timer t2(sim, milliseconds(1500), [&](error_code const&) {
		auto const tor = h.native_handle();
		TEST_EQUAL(tor->num_peers(), 1);
		if (tor->num_peers() != 1)
			return;
		auto* p = *tor->begin();
		TEST_CHECK(p->request_queue().empty());
		TEST_EQUAL(p->outstanding_bytes(), 0x4000);
		TEST_EQUAL(total_milliseconds(p->download_queue_time()), 327680);
		TEST_EQUAL(total_milliseconds(p->download_queue_time(0x4000)), 655360);

		// Also cover a mixture of sent requests, queued urgent requests and
		// an extra block. Unsent ordinary requests do not delay urgent ones.
		TEST_CHECK(
			p->add_request(piece_block(piece_index_t(1), 0), peer_connection::time_critical));
		TEST_CHECK(p->add_request(piece_block(piece_index_t(2), 0)));
		TEST_EQUAL(total_milliseconds(p->download_queue_time()), 655360);
		TEST_EQUAL(total_milliseconds(p->download_queue_time(0x4000)), 983040);
		checked = true;
	});

	sim::timer t3(sim, seconds(2), [&](error_code const&) {
		zombie = ses->abort();
		ses.reset();
	});
	sim.run();
	TEST_CHECK(checked);
}

namespace {

using namespace std::literals::string_view_literals;

// accepts any number of connections, records the info-hash of each
// plaintext handshake (all zeros for an encrypted one) and closes it, like a
// peer that doesn't know the info-hash it was given
struct handshake_recorder
{
	handshake_recorder(sim::simulation& sim, char const* ip)
		: m_ioc(sim, lt::make_address(ip))
	{
		lt::error_code ec;
		m_acceptor.open(asio::ip::tcp::v4(), ec);
		TEST_CHECK(!ec);
		m_acceptor.bind(asio::ip::tcp::endpoint(asio::ip::address_v4::any(), 6881), ec);
		TEST_CHECK(!ec);
		m_acceptor.listen(10, ec);
		TEST_CHECK(!ec);
		accept();
	}

	void close() { m_acceptor.close(); }

	std::vector<lt::sha1_hash> attempts;

private:
	void accept()
	{
		auto const s = std::make_shared<asio::ip::tcp::socket>(m_ioc);
		m_acceptor.async_accept(*s, [this, s](lt::error_code const& ec) {
			if (ec)
				return;
			auto const buf = std::make_shared<std::array<char, 68>>();
			asio::async_read(
				*s, asio::buffer(*buf), [this, s, buf](lt::error_code const& e, std::size_t) {
					if (e)
						return;
					bool const plaintext = std::string_view(buf->data(), 20)
						== "\x13"
						   "BitTorrent protocol"sv;
					attempts.push_back(
						plaintext ? lt::sha1_hash(buf->data() + 28) : lt::sha1_hash());
					s->close();
				});
			accept();
		});
	}

	asio::io_context m_ioc;
	asio::ip::tcp::acceptor m_acceptor{m_ioc};
};

// a peer hinted to support v2 may only support v1. The next attempt must fall
// back to v1
void test_v2_hint_toggle(int const enc_policy)
{
	sim::default_config cfg;
	sim::simulation sim{cfg};
	auto const ios = std::make_unique<sim::asio::io_context>(sim, lt::make_address_v4("50.0.0.1"));
	lt::session_proxy zombie;

	lt::session_params sp;
	sp.settings = settings();
	sp.settings.set_int(lt::settings_pack::out_enc_policy, enc_policy);
	sp.settings.set_bool(lt::settings_pack::enable_outgoing_utp, false);
	sp.disk_io_constructor = lt::disabled_disk_io_constructor;
	auto ses = std::make_shared<lt::session>(sp, *ios);

	handshake_recorder peer(sim, "60.0.0.1");

	lt::add_torrent_params params = build_torrent_params(true);
	lt::info_hash_t const ih = params.ti->info_hashes();
	params.save_path = ".";
	params.flags &= ~lt::torrent_flags::auto_managed;
	params.flags &= ~lt::torrent_flags::paused;
	ses->async_add_torrent(std::move(params));

	print_alerts(*ses, [&](lt::session&, lt::alert const* a) {
		if (auto const* at = lt::alert_cast<lt::add_torrent_alert>(a))
			at->handle.connect_peer(ep("60.0.0.1", 6881), lt::peer_info::dht, lt::pex_lt_v2);
	});

	sim::timer t(sim, lt::seconds(700), [&](lt::error_code const&) {
		peer.close();
		zombie = ses->abort();
		ses.reset();
	});
	sim.run();

	std::vector<lt::sha1_hash> plaintext;
	for (auto const& h : peer.attempts)
		if (!h.is_all_zeros())
			plaintext.push_back(h);

	TEST_CHECK(plaintext.size() >= 2);
	if (plaintext.size() < 2)
		return;
	TEST_CHECK(plaintext[0] == ih.get(lt::protocol_version::V2));
	TEST_CHECK(plaintext[1] == ih.get(lt::protocol_version::V1));
}

} // anonymous namespace

TORRENT_TEST(v2_hint_toggle_plaintext) { test_v2_hint_toggle(lt::settings_pack::pe_disabled); }

TORRENT_TEST(v2_hint_toggle_pe_enabled) { test_v2_hint_toggle(lt::settings_pack::pe_enabled); }
