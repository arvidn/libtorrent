/*

Copyright (c) 2017, BitTorrent Inc.
Copyright (c) 2019-2020, Steven Siloti
Copyright (c) 2020, Alden Torres
Copyright (c) 2020-2021, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include <iostream>

#include "libtorrent/aux_/hash_picker.hpp"
#include "libtorrent/peer_connection_interface.hpp"
#include "libtorrent/aux_/stat.hpp"
#include "libtorrent/aux_/merkle.hpp"
#include "libtorrent/hex.hpp"
#include "libtorrent/disk_interface.hpp" // for default_block_size

#include "test.hpp"
#include "test_utils.hpp"

#include <thread>

using namespace lt;

// every file has the default priority
static aux::vector<download_priority_t, file_index_t> const default_prio;

#if 0
struct mock_peer_connection final : peer_connection_interface
{
	tcp::endpoint const& remote() const override { return m_remote; }
	tcp::endpoint local_endpoint() const override { return {}; }
	void disconnect(error_code const&, operation_t, disconnect_severity_t) override {}
	peer_id const& pid() const override { return m_pid; }
	peer_id our_pid() const override { return m_pid; }
	void set_holepunch_mode() override {}
	aux::torrent_peer* peer_info_struct() const override { return m_torrent_peer; }
	void set_peer_info(aux::torrent_peer* pi) override { m_torrent_peer = pi; }
	bool is_outgoing() const override { return false; }
	void add_stat(std::int64_t, std::int64_t) override {}
	bool fast_reconnect() const override { return false; }
	bool is_choked() const override { return false; }
	bool failed() const override { return false; }
	aux::stat const& statistics() const override { return m_stat; }
	void get_peer_info(peer_info&) const override {}
#ifndef TORRENT_DISABLE_LOGGING
	bool should_log(peer_log_alert::direction_t) const override { return true; }
	void peer_log(peer_log_alert::direction_t
		, char const*, char const*, ...) const noexcept override TORRENT_FORMAT(4, 5) {}
#endif
#if TORRENT_USE_I2P
	span<char const> destination() const override { return {}; }
	sha256_hash const& local_i2p_endpoint() const override
	{
		static sha256_hash const empty;
		return empty;
	}
#endif

	aux::torrent_peer* m_torrent_peer;
	aux::stat m_stat;
	tcp::endpoint m_remote;
	peer_id m_pid;
};

TORRENT_TEST(pick_piece_layer)
{
	file_storage fs;
	fs.set_piece_length(16 * 1024);

	fs.add_file_borrow({}, "test/tmp1", 4 * 512 * 16 * 1024);
	fs.add_file_borrow({}, "test/tmp2", 4 * 512 * 16 * 1024);

	aux::vector<aux::merkle_tree, file_index_t> trees;

	trees.push_back(aux::merkle_tree(merkle_num_nodes(merkle_num_leafs(4 * 512))));
	aux::from_hex("0000000000000000000000000000000000000000000000000000000000000001", trees.back()[0].data());
	trees.push_back(aux::merkle_tree(merkle_num_nodes(merkle_num_leafs(4 * 512))));
	aux::from_hex("0000000000000000000000000000000000000000000000000000000000000001", trees.back()[0].data());

	aux::hash_picker picker(fs, trees, default_prio);

	typed_bitfield<piece_index_t> pieces;
	pieces.resize(8 * 512);
	pieces.set_all();

	mock_peer_connection mock_peer1, mock_peer2;
	mock_peer1.m_torrent_peer = (torrent_peer*)0x1;
	mock_peer2.m_torrent_peer = (torrent_peer*)0x2;

	auto picked = picker.pick_hashes(pieces, 2, &mock_peer1);
	TEST_EQUAL(int(picked.size()), 2);
	TEST_EQUAL(picked[0].file, 0_file);
	TEST_EQUAL(picked[0].base, 0);
	TEST_EQUAL(picked[0].count, 512);
	TEST_EQUAL(picked[0].index, 0);
	TEST_EQUAL(picked[0].proof_layers, 10);
	TEST_EQUAL(picked[1].file, 0_file);
	TEST_EQUAL(picked[1].base, 0);
	TEST_EQUAL(picked[1].count, 512);
	TEST_EQUAL(picked[1].index, 512);
	TEST_EQUAL(picked[1].proof_layers, 10);

	picked = picker.pick_hashes(pieces, 3, &mock_peer2);
	TEST_EQUAL(int(picked.size()), 3);
	TEST_EQUAL(picked[0].file, 0_file);
	TEST_EQUAL(picked[0].base, 0);
	TEST_EQUAL(picked[0].count, 512);
	TEST_EQUAL(picked[0].index, 1024);
	TEST_EQUAL(picked[0].proof_layers, 10);
	TEST_EQUAL(picked[1].file, 0_file);
	TEST_EQUAL(picked[1].base, 0);
	TEST_EQUAL(picked[1].count, 512);
	TEST_EQUAL(picked[1].index, 1536);
	TEST_EQUAL(picked[1].proof_layers, 10);
	TEST_EQUAL(picked[2].file, 1_file);
	TEST_EQUAL(picked[2].base, 0);
	TEST_EQUAL(picked[2].count, 512);
	TEST_EQUAL(picked[2].index, 0);
	TEST_EQUAL(picked[2].proof_layers, 10);

	picked = picker.pick_hashes(pieces, 4, &mock_peer1);
	TEST_EQUAL(int(picked.size()), 3);
	TEST_EQUAL(picked[0].file, 1_file);
	TEST_EQUAL(picked[0].base, 0);
	TEST_EQUAL(picked[0].count, 512);
	TEST_EQUAL(picked[0].index, 512);
	TEST_EQUAL(picked[0].proof_layers, 10);
	TEST_EQUAL(picked[1].file, 1_file);
	TEST_EQUAL(picked[1].base, 0);
	TEST_EQUAL(picked[1].count, 512);
	TEST_EQUAL(picked[1].index, 1024);
	TEST_EQUAL(picked[1].proof_layers, 10);
	TEST_EQUAL(picked[2].file, 1_file);
	TEST_EQUAL(picked[2].base, 0);
	TEST_EQUAL(picked[2].count, 512);
	TEST_EQUAL(picked[2].index, 1536);
	TEST_EQUAL(picked[2].proof_layers, 10);
}
#endif

namespace {
sha256_hash from_hex(span<char const> str)
{
	sha256_hash ret;
	aux::from_hex(str, ret.data());
	return ret;
}
}

// hash_picker must not index m_merkle_trees using the file_storage's file
// range: m_merkle_trees is empty for a v1-only torrent, unlike file_storage
TORRENT_TEST(hash_picker_empty_trees)
{
	file_storage fs;
	fs.set_piece_length(16 * 1024);
	fs.add_file_borrow({}, "test/tmp1", 4 * 512 * 16 * 1024);

	aux::vector<aux::merkle_tree, file_index_t> trees;

	aux::hash_picker picker(fs, trees, default_prio);

	typed_bitfield<piece_index_t> const pieces(4 * 512, true);
	auto const picked = picker.pick_hashes(pieces);
	TEST_EQUAL(picked.count, 0);
}

TORRENT_TEST(reject_piece_request)
{
	file_storage fs;
	fs.set_piece_length(16 * 1024);

	fs.add_file_borrow({}, "test/tmp1", 4 * 512 * 16 * 1024);

	aux::vector<aux::merkle_tree, file_index_t> trees;
	auto const root = from_hex("0000000000000000000000000000000000000000000000000000000000000001");
	trees.emplace_back(4 * 512, 1, root.data());

	aux::hash_picker picker(fs, trees, default_prio);

	typed_bitfield<piece_index_t> const pieces(4 * 512, true);

	auto const picked = picker.pick_hashes(pieces);
	picker.hashes_rejected(picked);

	// the rejecting peer is asked again on its next message, so a rejection
	// must not bypass min_request_interval
	TEST_CHECK(!(picker.pick_hashes(pieces) == picked));
}

TORRENT_TEST(reject_block_hash_request)
{
	file_storage fs;
	// 16 blocks per piece, so a block index is 16 times the piece index
	fs.set_piece_length(16 * default_block_size);

	// 100 pieces means m_piece_hash_requested only has a single 512-piece bucket
	fs.add_file_borrow({}, "test/tmp1", 100 * 16 * default_block_size);

	aux::vector<aux::merkle_tree, file_index_t> trees;
	auto const root = from_hex("0000000000000000000000000000000000000000000000000000000000000001");
	trees.emplace_back(100 * 16, 16, root.data());

	aux::hash_picker picker(fs, trees, default_prio);

	// a failed piece hash makes the picker ask for the block hashes of that
	// piece, which is a request at the block layer (base 0)
	picker.verify_block_hashes(piece_index_t{40});

	typed_bitfield<piece_index_t> const pieces(100, true);

	auto const picked = picker.pick_hashes(pieces);
	TEST_EQUAL(picked.base, 0);

	// the index of a base 0 request counts blocks, not pieces, so it must not
	// be used to index the piece-layer bookkeeping
	picker.hashes_rejected(picked);
}

TORRENT_TEST(block_hash_request_reissued_after_timeout)
{
	using namespace std::chrono_literals;

	file_storage fs;
	// 16 blocks per piece, so a block index is 16 times the piece index
	fs.set_piece_length(16 * default_block_size);

	// 100 pieces means m_piece_hash_requested only has a single 512-piece bucket
	fs.add_file_borrow({}, "test/tmp1", 100 * 16 * default_block_size);

	aux::vector<aux::merkle_tree, file_index_t> trees;
	auto const root = from_hex("0000000000000000000000000000000000000000000000000000000000000001");
	trees.emplace_back(100 * 16, 16, root.data());

	aux::hash_picker picker(fs, trees, default_prio);

	// a failed piece hash makes the picker ask for the block hashes of that
	// piece, which is a request at the block layer (base 0)
	picker.verify_block_hashes(piece_index_t{40});

	// an all-false bitfield means we don't have any piece data, so the
	// piece-layer request loop never has anything to offer, isolating the
	// block-hash re-request path exercised below
	typed_bitfield<piece_index_t> const pieces(100, false);

	auto const picked = picker.pick_hashes(pieces);
	TEST_EQUAL(picked.base, 0);

	// the request is still outstanding, well within min_request_interval (3
	// seconds), so it must not be reissued yet
	TEST_CHECK(picker.pick_hashes(pieces) == aux::hash_request());

	std::this_thread::sleep_for(4s);

	// min_request_interval has now elapsed, so the same block hashes are
	// eligible to be requested again, e.g. from a different peer, in case the
	// first one never responds
	TEST_CHECK(picker.pick_hashes(pieces) == picked);
}

TORRENT_TEST(block_hash_request_resolved_stops_reissue)
{
	using namespace std::chrono_literals;

	file_storage fs;
	// 16 blocks per piece, so a block index is 16 times the piece index
	fs.set_piece_length(16 * default_block_size);

	// 100 pieces means m_piece_hash_requested only has a single 512-piece bucket
	fs.add_file_borrow({}, "test/tmp1", 100 * 16 * default_block_size);

	auto const full_tree = build_tree(100 * 16);

	// a fully populated reference tree, standing in for a peer that can
	// answer any hash request; it's kept separate from the picker's own
	// (initially empty) tree
	aux::merkle_tree server_tree(100 * 16, 16, full_tree[0].data());
	server_tree.load_tree(full_tree, bitfield(merkle_num_leafs(100 * 16)));

	aux::vector<aux::merkle_tree, file_index_t> trees;
	trees.emplace_back(100 * 16, 16, full_tree[0].data());

	// establish the piece layer up front; layers_to_verify() needs an
	// already-known ancestor to bound the block-hash proof it requests
	int const piece_layer_start = merkle_first_leaf(merkle_num_leafs(100));
	auto const piece_result = trees.front().add_hashes(piece_layer_start,
		piece_index_t::diff_type(0),
		span<sha256_hash const>(full_tree).subspan(piece_layer_start, 100),
		span<sha256_hash const>());
	TEST_CHECK(piece_result);

	aux::hash_picker picker(fs, trees, default_prio);

	// a failed piece hash makes the picker ask for the block hashes of that
	// piece, which is a request at the block layer (base 0)
	picker.verify_block_hashes(40_piece);

	// an all-false bitfield means we don't have any piece data, so the
	// piece-layer request loop never has anything to offer, isolating the
	// block-hash re-request path exercised below
	typed_bitfield<piece_index_t> const pieces(100, false);

	aux::hash_request const picked = picker.pick_hashes(pieces);
	TEST_EQUAL(picked.base, 0);

	auto const hashes =
		server_tree.get_hashes(picked.base, picked.index, picked.count, picked.proof_layers);
	aux::add_hashes_result const result = picker.add_hashes(picked, hashes);
	TEST_CHECK(result.valid);

	std::this_thread::sleep_for(4s);

	// this piece's block hashes are now fully known, so even well past
	// min_request_interval, the resolved request must not be reissued
	TEST_CHECK(picker.pick_hashes(pieces) == aux::hash_request());
}

TORRENT_TEST(block_hash_request_cleared_when_piece_and_block_layer_coincide)
{
	using namespace std::chrono_literals;

	file_storage fs;
	// one block per piece, so m_piece_layer == 0 and the piece and block
	// layers coincide
	fs.set_piece_length(default_block_size);

	// piece 512 starts a fresh 512-piece bucket with only one piece left in
	// it, so its block-hash request also has the tail-chunk shape of a
	// piece-layer request
	fs.add_file_borrow({}, "test/tmp1", 513 * default_block_size);

	auto const full_tree = build_tree(513);

	// load the complete tree so the request's proof is trivially satisfied
	// (layers_to_verify() finds an already-known parent immediately),
	// isolating the request-shape bookkeeping under test from unrelated
	// proof-depth handling
	aux::vector<aux::merkle_tree, file_index_t> trees;
	trees.emplace_back(513, 1, full_tree[0].data());
	trees.front().load_tree(full_tree, bitfield(merkle_num_leafs(513)));

	aux::hash_picker picker(fs, trees, default_prio);

	picker.verify_block_hashes(512_piece);

	typed_bitfield<piece_index_t> const pieces(513, false);

	aux::hash_request const picked = picker.pick_hashes(pieces);
	TEST_EQUAL(picked.base, 0);
	TEST_EQUAL(picked.index, 512);
	TEST_EQUAL(picked.count, 1);
	TEST_EQUAL(picked.proof_layers, 0);

	auto const hashes =
		trees.front().get_hashes(picked.base, picked.index, picked.count, picked.proof_layers);
	aux::add_hashes_result const result = picker.add_hashes(picked, hashes);
	TEST_CHECK(result.valid);

	std::this_thread::sleep_for(4s);

	// the request satisfies both the block-layer and piece-layer shapes at
	// once, so it must be cleared regardless of which bookkeeping branch runs
	TEST_CHECK(picker.pick_hashes(pieces) == aux::hash_request());
}

TORRENT_TEST(block_hash_request_retried_when_piece_and_block_layer_coincide)
{
	using namespace std::chrono_literals;

	file_storage fs;
	// one block per piece, so m_piece_layer == 0 and the piece and block
	// layers coincide
	fs.set_piece_length(default_block_size);

	// piece 512 starts a fresh 512-piece bucket with only one piece left in
	// it, so its block-hash request also has the tail-chunk shape of a
	// piece-layer request
	fs.add_file_borrow({}, "test/tmp1", 513 * default_block_size);

	auto const full_tree = build_tree(513);

	aux::vector<aux::merkle_tree, file_index_t> trees;
	trees.emplace_back(513, 1, full_tree[0].data());
	trees.front().load_tree(full_tree, bitfield(merkle_num_leafs(513), false));

	aux::hash_picker picker(fs, trees, default_prio);

	picker.verify_block_hashes(512_piece);

	typed_bitfield<piece_index_t> const pieces(513, false);

	aux::hash_request const picked = picker.pick_hashes(pieces);
	TEST_EQUAL(picked.base, 0);
	TEST_EQUAL(picked.index, 512);
	TEST_EQUAL(picked.count, 1);

	picker.hashes_rejected(picked);

	// the request satisfies both the block-layer and piece-layer shapes at
	// once; a rejection must leave it in the block-request queue, to be
	// retried once min_request_interval has passed
	TEST_CHECK(picker.pick_hashes(pieces) == aux::hash_request());

	std::this_thread::sleep_for(4s);

	TEST_CHECK(picker.pick_hashes(pieces) == picked);
}

TORRENT_TEST(add_leaf_hashes)
{
	file_storage fs;
	fs.set_piece_length(16 * 1024);

	fs.add_file_borrow({}, "test/tmp1", 4 * 512 * 16 * 1024);

	aux::vector<aux::merkle_tree, file_index_t> trees;
	auto const full_tree = build_tree(4 * 512);
	sha256_hash const root = full_tree[0];
	trees.emplace_back(4 * 512, 1, root.data());

	aux::hash_picker picker(fs, trees, default_prio);

	std::vector<sha256_hash> hashes;
	auto const pieces_start = full_tree.end_index() - merkle_num_leafs(4 * 512);
	for (int i = 0; i < 512; ++i) hashes.push_back(full_tree[pieces_start + i]);
	for (int i = 3; i > 0; i = merkle_get_parent(i))
	{
		hashes.push_back(full_tree[merkle_get_sibling(i)]);
	}
	aux::add_hashes_result result = picker.add_hashes(aux::hash_request(0_file, 0, 0, 512, 10)
		, hashes);
	TEST_CHECK(result.valid);

	result = picker.add_hashes(aux::hash_request(0_file, 0, 512, 512, 0)
		, span<sha256_hash const>(full_tree).last(merkle_num_leafs(4 * 512) - 512).first(512));
	TEST_CHECK(result.valid);

	hashes.clear();
	for (int i = 1024; i < 1536; ++i) hashes.push_back(full_tree[pieces_start + i]);
	for (int i = 5; i > 0; i = merkle_get_parent(i))
	{
		hashes.push_back(full_tree[merkle_get_sibling(i)]);
	}

	result = picker.add_hashes(aux::hash_request(0_file, 0, 1024, 512, 10)
		, hashes);
	TEST_CHECK(result.valid);

	result = picker.add_hashes(aux::hash_request(0_file, 0, 1536, 512, 0)
		, span<sha256_hash const>(full_tree).last(merkle_num_leafs(4 * 512) - 1536).first(512));
	TEST_CHECK(result.valid);

	TEST_CHECK(trees.front().build_vector() == full_tree);
}

TORRENT_TEST(add_piece_hashes)
{
	file_storage fs;
	fs.set_piece_length(4 * 16 * 1024);

	fs.add_file_borrow({}, "test/tmp1", 4 * 1024 * 16 * 1024);

	aux::vector<aux::merkle_tree, file_index_t> trees;
	auto const full_tree = build_tree(4 * 1024);
	sha256_hash const root = full_tree[0];
	trees.emplace_back(4 * 1024, 4, root.data());

	aux::hash_picker picker(fs, trees, default_prio);

	auto pieces_start = full_tree.begin() + merkle_num_nodes(1024) - 1024;

	std::vector<sha256_hash> hashes;
	std::copy(pieces_start, pieces_start + 512, std::back_inserter(hashes));
	hashes.push_back(full_tree[2]);
	aux::add_hashes_result result = picker.add_hashes(aux::hash_request(0_file, 2, 0, 512, 9), hashes);
	TEST_CHECK(result.valid);

	hashes.clear();
	std::copy(pieces_start + 512, pieces_start + 1024, std::back_inserter(hashes));
	result = picker.add_hashes(aux::hash_request(0_file, 2, 512, 512, 8), hashes);
	TEST_CHECK(result.valid);

	auto const cmp = trees.front().build_vector();
	TEST_CHECK(std::equal(cmp.begin(), cmp.begin() + merkle_num_nodes(1024), full_tree.begin()));
}

TORRENT_TEST(add_piece_hashes_marks_request_complete)
{
	using namespace std::chrono_literals;

	file_storage fs;
	fs.set_piece_length(4 * 16 * 1024);

	fs.add_file_borrow({}, "test/tmp1", 4 * 512 * 16 * 1024);

	aux::vector<aux::merkle_tree, file_index_t> trees;
	auto const full_tree = build_tree(4 * 512);
	sha256_hash const root = full_tree[0];
	trees.emplace_back(4 * 512, 4, root.data());

	aux::hash_picker picker(fs, trees, default_prio);

	typed_bitfield<piece_index_t> const pieces(512, true);

	aux::hash_request const picked = picker.pick_hashes(pieces);
	TEST_EQUAL(picked.file, 0_file);
	TEST_EQUAL(picked.base, 2);
	TEST_EQUAL(picked.index, 0);
	TEST_EQUAL(picked.count, 512);

	// let the retry interval expire before the valid response is processed
	std::this_thread::sleep_for(4s);

	auto pieces_start = full_tree.begin() + merkle_num_nodes(512) - 512;

	std::vector<sha256_hash> hashes;
	std::copy(pieces_start, pieces_start + 512, std::back_inserter(hashes));
	aux::add_hashes_result const result = picker.add_hashes(picked, hashes);
	TEST_CHECK(result.valid);

	aux::hash_request const picked2 = picker.pick_hashes(pieces);
	TEST_EQUAL(picked2.count, 0);
}

TORRENT_TEST(add_piece_hashes_padded)
{
	file_storage fs;
	fs.set_piece_length(4 * 16 * 1024);

	fs.add_file_borrow({}, "test/tmp1", 4 * 1029 * 16 * 1024);

	aux::vector<aux::merkle_tree, file_index_t> trees;
	auto const full_tree = build_tree(4 * 1029);
	sha256_hash const root = full_tree[0];
	trees.emplace_back(4 * 1029, 4, root.data());

	aux::hash_picker picker(fs, trees, default_prio);

	auto pieces_start = merkle_num_nodes(merkle_num_leafs(1029)) - merkle_num_leafs(1029);

	std::vector<sha256_hash> hashes;
	// 5 hashes left after 1024 rounds up to 8, 1024 + 8 = 1032
	std::copy(full_tree.begin() + pieces_start + 1024, full_tree.begin() + pieces_start + 1032
		, std::back_inserter(hashes));
	auto proof = merkle_get_parent(merkle_get_parent(merkle_get_parent(pieces_start + 1024)));
	while (proof > 0)
	{
		hashes.push_back(full_tree[merkle_get_sibling(proof)]);
		proof = merkle_get_parent(proof);
	}
	aux::add_hashes_result result = picker.add_hashes(aux::hash_request(0_file, 2, 1024, 8, 10), hashes);
	TEST_CHECK(result.valid);
}

TORRENT_TEST(add_piece_hashes_unpadded)
{
	file_storage fs;
	fs.set_piece_length(4 * 16 * 1024);

	fs.add_file_borrow({}, "test/tmp1", 4 * 1029 * 16 * 1024);

	aux::vector<aux::merkle_tree, file_index_t> trees;
	auto const full_tree = build_tree(4 * 1029);
	sha256_hash const root = full_tree[0];
	trees.emplace_back(4 * 1029, 4, root.data());

	aux::hash_picker picker(fs, trees, default_prio);

	auto pieces_start = merkle_num_nodes(merkle_num_leafs(1029)) - merkle_num_leafs(1029);

	std::vector<sha256_hash> hashes;
	std::copy(full_tree.begin() + pieces_start + 1024, full_tree.begin() + pieces_start + 1029
		, std::back_inserter(hashes));
	auto proof = merkle_get_parent(merkle_get_parent(merkle_get_parent(pieces_start + 1024)));
	while (proof > 0)
	{
		hashes.push_back(full_tree[merkle_get_sibling(proof)]);
		proof = merkle_get_parent(proof);
	}
	aux::add_hashes_result result = picker.add_hashes(aux::hash_request(0_file, 2, 1024, 5, 10), hashes);
	TEST_CHECK(result.valid);
}

TORRENT_TEST(add_bad_hashes)
{
	file_storage fs;
	fs.set_piece_length(4 * 16 * 1024);

	fs.add_file_borrow({}, "test/tmp1", 4 * 512 * 16 * 1024);

	aux::vector<aux::merkle_tree, file_index_t> trees;
	auto const full_tree = build_tree(4 * 512);
	sha256_hash const root = full_tree[0];
	trees.emplace_back(4 * 512, 4, root.data());

	aux::hash_picker picker(fs, trees, default_prio);

	// totally bogus hashes
	std::vector<sha256_hash> hashes(512);
	auto result = picker.add_hashes(aux::hash_request(0_file, 2, 0, 512, 0), hashes);
	TEST_CHECK(!result.valid);

	// bad proof hash
	hashes.clear();
	auto const pieces_start = full_tree.end_index() - 512;
	for (int i = 0; i < 512; ++i) hashes.push_back(full_tree[pieces_start + i]);
	hashes.back()[1] ^= 0xaa;
	result = picker.add_hashes(aux::hash_request(0_file, 2, 0, 512, 0), hashes);
	TEST_CHECK(!result.valid);
}

TORRENT_TEST(bad_block_hash)
{
	file_storage fs;
	fs.set_piece_length(16 * 1024);

	fs.add_file_borrow({}, "test/tmp1", 4 * 512 * 16 * 1024);

	auto const full_tree = build_tree(4 * 512);

	aux::vector<aux::merkle_tree, file_index_t> trees;
	trees.emplace_back(4 * 512, 1, full_tree[0].data());

	sha256_hash hash;
	aux::from_hex("0000000000000000000000000000000000000000000000000000000000000001"
		, hash.data());

	trees.front().set_block(1, hash);

	aux::hash_picker picker(fs, trees, default_prio);

	std::vector<sha256_hash> hashes;
	auto leafs_start = full_tree.end() - merkle_num_leafs(4 * 512);
	std::copy(leafs_start, leafs_start + 512, std::back_inserter(hashes));
	for (int i = 3; i > 0; i = merkle_get_parent(i))
	{
		hashes.push_back(full_tree[merkle_get_sibling(i)]);
	}
	aux::add_hashes_result result = picker.add_hashes(aux::hash_request(0_file, 0, 0, 512, 10)
		, hashes);
	TEST_CHECK(result.valid);
	TEST_EQUAL(result.hash_failed.size(), 1);
	if (result.hash_failed.size() == 1)
	{
		TEST_EQUAL(result.hash_failed[0].first, 1_piece);
		TEST_CHECK((result.hash_failed[0].second == std::vector<int>{0}));
	}
}

TORRENT_TEST(set_block_hash)
{
	file_storage fs;
	fs.set_piece_length(4 * 16 * 1024);

	fs.add_file_borrow({}, "test/tmp1", 4 * 512 * 16 * 1024);

	aux::vector<aux::merkle_tree, file_index_t> trees;
	auto const full_tree = build_tree(4 * 512);
	trees.emplace_back(4 * 512, 4, full_tree[0].data());
	trees.front().load_tree(full_tree, bitfield(merkle_num_leafs(4 * 512)));

	int const first_leaf = full_tree.end_index() - merkle_num_leafs(4 * 512);

	aux::hash_picker picker(fs, trees, default_prio);
	auto result = picker.set_block_hash(1_piece, default_block_size
		, full_tree[first_leaf + 5]);
	TEST_CHECK(result.status == aux::set_block_hash_result::result::success);

	result = picker.set_block_hash(2_piece, default_block_size * 2
		, full_tree[first_leaf + 10]);
	TEST_CHECK(result.status == aux::set_block_hash_result::result::success);

	result = picker.set_block_hash(2_piece, default_block_size * 2
		, sha256_hash("01234567890123456789012345678901"));
	TEST_CHECK(result.status == aux::set_block_hash_result::result::block_hash_failed);
}

TORRENT_TEST(set_block_hash_fail)
{
	file_storage fs;
	fs.set_piece_length(4 * 16 * 1024);

	fs.add_file_borrow({}, "test/tmp1", 4 * 512 * 16 * 1024);

	aux::vector<aux::merkle_tree, file_index_t> trees;
	auto full_tree = build_tree(4 * 512);
	trees.emplace_back(4 * 512, 4, full_tree[0].data());

	// zero out the inner nodes for a piece along with a single leaf node
	// then add a bogus hash for the leaf

	int const first_leaf = full_tree.end_index() - merkle_num_leafs(4 * 512);

	full_tree[merkle_get_parent(first_leaf + 12)].clear();
	full_tree[merkle_get_parent(first_leaf + 14)].clear();
	full_tree[first_leaf + 13].clear();

	trees.front().load_tree(full_tree, bitfield(merkle_num_leafs(4 * 512)));

	aux::hash_picker picker(fs, trees, default_prio);

	TEST_CHECK(picker.set_block_hash(3_piece, 0, full_tree[first_leaf + 12]).status
		== aux::set_block_hash_result::result::unknown);
	TEST_CHECK(picker.set_block_hash(3_piece, 2 * default_block_size, full_tree[first_leaf + 14]).status
		== aux::set_block_hash_result::result::unknown);
	TEST_CHECK(picker.set_block_hash(3_piece, 3 * default_block_size, full_tree[first_leaf + 15]).status
		== aux::set_block_hash_result::result::unknown);

	auto const result = picker.set_block_hash(3_piece, default_block_size, sha256_hash("01234567890123456789012345678901"));
	TEST_CHECK(result.status == aux::set_block_hash_result::result::piece_hash_failed);

	TEST_CHECK(trees.front()[merkle_get_parent(first_leaf + 12)].is_all_zeros());
	TEST_CHECK(trees.front()[merkle_get_parent(first_leaf + 13)].is_all_zeros());
	TEST_CHECK(trees.front()[merkle_get_parent(first_leaf + 14)].is_all_zeros());
	TEST_CHECK(trees.front()[merkle_get_parent(first_leaf + 15)].is_all_zeros());
}

TORRENT_TEST(set_block_hash_pass)
{
	file_storage fs;
	fs.set_piece_length(4 * 16 * 1024);

	fs.add_file_borrow({}, "test/tmp1", 4 * 512 * 16 * 1024);

	aux::vector<aux::merkle_tree, file_index_t> trees;
	auto full_tree = build_tree(4 * 512);
	trees.emplace_back(4 * 512, 4, full_tree[0].data());

	// zero out the inner nodes for a piece along with a single leaf node
	// then add a bogus hash for the leaf

	int const first_leaf = full_tree.end_index() - merkle_num_leafs(4 * 512);

	full_tree[merkle_get_parent(first_leaf + 12)].clear();
	full_tree[merkle_get_parent(first_leaf + 14)].clear();
	auto const orig_hash = full_tree[first_leaf + 13];
	full_tree[first_leaf + 13].clear();

	trees.front().load_tree(full_tree, bitfield(merkle_num_leafs(4 * 512)));

	aux::hash_picker picker(fs, trees, default_prio);

	TEST_CHECK(picker.set_block_hash(3_piece, 0, full_tree[first_leaf + 12]).status
		== aux::set_block_hash_result::result::unknown);
	TEST_CHECK(picker.set_block_hash(3_piece, 2 * default_block_size, full_tree[first_leaf + 14]).status
		== aux::set_block_hash_result::result::unknown);
	TEST_CHECK(picker.set_block_hash(3_piece, 3 * default_block_size, full_tree[first_leaf + 15]).status
		== aux::set_block_hash_result::result::unknown);

	auto const result = picker.set_block_hash(3_piece, default_block_size, orig_hash);
	TEST_CHECK(result.status == aux::set_block_hash_result::result::success);
}

TORRENT_TEST(pass_piece)
{
	file_storage fs;
	fs.set_piece_length(4 * 16 * 1024);

	fs.add_file_borrow({}, "test/tmp1", 4 * 512 * 16 * 1024);

	auto const full_tree = build_tree(4 * 512);

	aux::vector<aux::merkle_tree, file_index_t> trees;
	sha256_hash root = full_tree[0];
	trees.emplace_back(4 * 512, 4, root.data());

	aux::hash_picker picker(fs, trees, default_prio);

	int const first_leaf = full_tree.end_index() - merkle_num_leafs(4 * 512);

	for (int i = 0; i < 4; ++i)
	{
		auto result = picker.set_block_hash(0_piece, default_block_size * i
			, full_tree[first_leaf + i]);
		TEST_CHECK(result.status == aux::set_block_hash_result::result::unknown);
	}

	auto const pieces_start = full_tree.begin() + merkle_num_nodes(512) - 512;

	std::vector<sha256_hash> hashes;
	std::copy(pieces_start, pieces_start + 512, std::back_inserter(hashes));
	aux::add_hashes_result result = picker.add_hashes(aux::hash_request(0_file, 2, 0, 512, 8), hashes);
	TEST_CHECK(result.valid);
	TEST_EQUAL(result.hash_passed.size(), 1);
	if (result.hash_passed.size() == 1)
	{
		TEST_EQUAL(result.hash_passed[0], 0_piece);
	}
}

TORRENT_TEST(only_pick_have_pieces)
{
	file_storage fs;
	fs.set_piece_length(16 * 1024);

	fs.add_file_borrow({}, "test/tmp1", 4 * 512 * 16 * 1024);

	aux::vector<aux::merkle_tree, file_index_t> trees;
	sha256_hash root = from_hex("0000000000000000000000000000000000000000000000000000000000000001");
	trees.emplace_back(4 * 512, 1, root.data());

	aux::hash_picker picker(fs, trees, default_prio);

	typed_bitfield<piece_index_t> pieces;
	pieces.resize(4 * 512);
	pieces.set_bit(512_piece);
	pieces.set_bit(1537_piece);

	std::vector<aux::hash_request> picked;
	for (int i = 0; i < 3; ++i)
		picked.push_back(picker.pick_hashes(pieces));
	TEST_EQUAL(picked[0].file, 0_file);
	TEST_EQUAL(picked[0].base, 0);
	TEST_EQUAL(picked[0].count, 512);
	TEST_EQUAL(picked[0].index, 512);
	TEST_EQUAL(picked[0].proof_layers, 10);
	TEST_EQUAL(picked[1].file, 0_file);
	TEST_EQUAL(picked[1].base, 0);
	TEST_EQUAL(picked[1].count, 512);
	TEST_EQUAL(picked[1].index, 1536);
	TEST_EQUAL(picked[1].proof_layers, 10);
	TEST_EQUAL(picked[2].count, 0);
}

TORRENT_TEST(validate_hash_request)
{
	file_storage fs;
	fs.set_piece_length(16 * 1024);
	fs.add_file_borrow({}, "test/tmp1", 2048 * 16 * 1024);

	// the merkle tree for this file has 2048 blocks
	int const num_leaves = merkle_num_leafs(2048);
	int const num_layers = merkle_num_layers(num_leaves);

	int const max = std::numeric_limits<int>::max();
	int const min = std::numeric_limits<int>::min();

	// hash_request make function
	// (file_index_t const f, int const b, int const i, int const c, int const p)
	using hash_request = aux::hash_request;

	TEST_CHECK(validate_hash_request(hash_request(file_index_t{0}, 0, 0, 1, 0), fs));

	// file index out-of-range
	TEST_CHECK(!validate_hash_request(hash_request(file_index_t{1}, 0, 0, 1, 0), fs));
	TEST_CHECK(!validate_hash_request(hash_request(file_index_t{-1}, 0, 0, 1, 0), fs));
	TEST_CHECK(!validate_hash_request(hash_request(file_index_t{max}, 0, 0, 1, 0), fs));
	TEST_CHECK(!validate_hash_request(hash_request(file_index_t{min}, 0, 0, 1, 0), fs));

	// base out-of-range
	TEST_CHECK(!validate_hash_request(hash_request(file_index_t{0}, -1, 0, 1, 0), fs));
	TEST_CHECK(!validate_hash_request(hash_request(file_index_t{0}, num_layers, 0, 1, 0), fs));
	TEST_CHECK(!validate_hash_request(hash_request(file_index_t{0}, max, 0, 1, 0), fs));
	TEST_CHECK(!validate_hash_request(hash_request(file_index_t{0}, min, 0, 1, 0), fs));

	// base in-range
	TEST_CHECK(validate_hash_request(hash_request(file_index_t{0}, 0, 0, 1, 0), fs));
	TEST_CHECK(validate_hash_request(hash_request(file_index_t{0}, num_layers-1, 0, 1, 0), fs));

	// count out-of-range
	// the upper limit of count depends on base and index
	TEST_CHECK(!validate_hash_request(hash_request(file_index_t{0}, 0, 0, 0, 0), fs));
	TEST_CHECK(!validate_hash_request(hash_request(file_index_t{0}, 0, 0, num_leaves + 1, 0), fs));
	TEST_CHECK(!validate_hash_request(hash_request(file_index_t{0}, 0, 100, num_leaves - 100 + 1, 0), fs));
	TEST_CHECK(!validate_hash_request(hash_request(file_index_t{0}, 0, 0, 8193, 0), fs));
	TEST_CHECK(!validate_hash_request(hash_request(file_index_t{0}, 0, 0, min, 0), fs));
	TEST_CHECK(!validate_hash_request(hash_request(file_index_t{0}, 0, 0, max, 0), fs));

	TEST_CHECK(!validate_hash_request(hash_request(file_index_t{0}, 1, 0, num_leaves / 2 + 1, 0), fs));
	TEST_CHECK(!validate_hash_request(hash_request(file_index_t{0}, 2, 0, num_leaves / 4 + 1, 0), fs));
	TEST_CHECK(!validate_hash_request(hash_request(file_index_t{0}, 3, 0, num_leaves / 8 + 1, 0), fs));
	TEST_CHECK(!validate_hash_request(hash_request(file_index_t{0}, 3, 5, num_leaves / 8 - 5 + 1, 0), fs));

	// count in-range
	TEST_CHECK(validate_hash_request(hash_request(file_index_t{0}, 0, 100, num_leaves - 100, 0), fs));
	TEST_CHECK(validate_hash_request(hash_request(file_index_t{0}, 0, 0, 1, 0), fs));
	TEST_CHECK(validate_hash_request(hash_request(file_index_t{0}, 0, 0, num_leaves, 0), fs));

	TEST_CHECK(validate_hash_request(hash_request(file_index_t{0}, 1, 0, num_leaves / 2, 0), fs));
	TEST_CHECK(validate_hash_request(hash_request(file_index_t{0}, 2, 0, num_leaves / 4, 0), fs));
	TEST_CHECK(validate_hash_request(hash_request(file_index_t{0}, 3, 0, num_leaves / 8, 0), fs));
	TEST_CHECK(validate_hash_request(hash_request(file_index_t{0}, 3, 5, num_leaves / 8 - 5, 0), fs));

	// proof_layers out-of-range
	TEST_CHECK(!validate_hash_request(hash_request(file_index_t{0}, 0, 0, 1, num_layers), fs));
	TEST_CHECK(!validate_hash_request(hash_request(file_index_t{0}, 1, 0, 1, num_layers), fs));
	TEST_CHECK(!validate_hash_request(hash_request(file_index_t{0}, 1, 0, 1, min), fs));
	TEST_CHECK(!validate_hash_request(hash_request(file_index_t{0}, 1, 0, 1, max), fs));
	TEST_CHECK(!validate_hash_request(hash_request(file_index_t{0}, 1, 0, 1, -1), fs));

	// proof_layers in-range
	TEST_CHECK(validate_hash_request(hash_request(file_index_t{0}, 0, 0, 1, num_layers - 1), fs));
	TEST_CHECK(validate_hash_request(hash_request(file_index_t{0}, 1, 0, 1, num_layers - 2), fs));
}

TORRENT_TEST(validate_hash_request_pad_file)
{
	file_storage fs;
	fs.set_piece_length(16 * 1024);
	fs.add_file_borrow({}, "test/tmp1", 2048 * 16 * 1024);
	fs.add_file_borrow({}, ".pad/16384", 16 * 1024, file_storage::flag_pad_file);

	// sanity: requests for the regular file are still accepted
	TEST_CHECK(validate_hash_request(aux::hash_request(file_index_t{0}, 0, 0, 1, 0), fs));

	// requests targeting the pad file must be rejected. The pad file's
	// merkle tree is uninitialized, so allowing such a request would
	// otherwise reach merkle_tree::add_hashes with an empty m_tree.
	TEST_CHECK(!validate_hash_request(aux::hash_request(file_index_t{1}, 0, 0, 1, 0), fs));
}

TORRENT_TEST(validate_hash_request_empty_file)
{
	file_storage fs;
	fs.set_piece_length(16 * 1024);
	fs.add_file_borrow({}, "test/tmp1", 2048 * 16 * 1024);
	fs.add_file_borrow({}, "test/empty", 0);

	// sanity: requests for the regular file are still accepted
	TEST_CHECK(validate_hash_request(aux::hash_request(file_index_t{0}, 0, 0, 1, 0), fs));

	// requests targeting the zero-size file must be rejected. Like pad
	// files, its merkle tree is uninitialized.
	TEST_CHECK(!validate_hash_request(aux::hash_request(file_index_t{1}, 0, 0, 1, 0), fs));
}

TORRENT_TEST(validate_hash_request_single_block_file)
{
	// For a file that fits in a single block, the merkle tree has one leaf
	// and that leaf IS the root, so no hash exchange is ever needed. The
	// tree has 0 layers above the root, so every request, including
	// base=0, index=0, count=1, must be rejected.
	file_storage fs;
	fs.set_piece_length(16 * 1024);
	fs.add_file_borrow({}, "test/tmp1", 16 * 1024);

	TEST_EQUAL(merkle_num_leafs(fs.file_num_blocks(file_index_t{0})), 1);
	TEST_EQUAL(merkle_num_layers(merkle_num_leafs(fs.file_num_blocks(file_index_t{0}))), 0);

	TEST_CHECK(!validate_hash_request(aux::hash_request(file_index_t{0}, 0, 0, 1, 0), fs));
}

// a file whose size is <= piece_length has no piece-layer bookkeeping at
// all (see the hash_picker constructor), so hashes_rejected() must handle
// a rejected block-hash request for such a file without touching the
// empty m_piece_hash_requested[file] vector.
TORRENT_TEST(hashes_rejected_single_piece_file_does_not_crash)
{
	file_storage fs;
	fs.set_piece_length(default_block_size);
	fs.add_file_borrow({}, "test/tmp1", default_block_size);

	aux::vector<aux::merkle_tree, file_index_t> trees;
	auto const root = from_hex("0000000000000000000000000000000000000000000000000000000000000001");
	trees.emplace_back(1, 1, root.data());

	aux::hash_picker picker(fs, trees, default_prio);

	// the only piece failed verification, so the picker asks for its block
	// hash directly, a base-0 request indistinguishable in shape from a
	// piece-layer chunk request when m_piece_layer == 0
	picker.verify_block_hashes(0_piece);

	typed_bitfield<piece_index_t> const pieces(1, false);

	aux::hash_request const picked = picker.pick_hashes(pieces);
	TEST_EQUAL(picked.base, 0);
	TEST_EQUAL(picked.index, 0);
	TEST_EQUAL(picked.count, 1);

	// this must return without touching m_piece_hash_requested[0], which is
	// empty
	picker.hashes_rejected(picked);
}

// when blocks_per_piece == 1, a block-hash request is always for a lone
// leaf (count == 1). get_hashes() must return the right number of uncle
// hashes for that shape whenever a real, non-zero proof is needed.
TORRENT_TEST(add_hashes_lone_leaf_with_proof)
{
	file_storage fs;
	fs.set_piece_length(default_block_size);
	fs.add_file_borrow({}, "test/tmp1", 10 * default_block_size);

	auto const full_tree = build_tree(10);

	// a fully populated reference tree, standing in for a peer that can
	// answer any hash request
	aux::merkle_tree server_tree(10, 1, full_tree[0].data());
	server_tree.load_tree(full_tree, bitfield(merkle_num_leafs(10)));

	aux::vector<aux::merkle_tree, file_index_t> trees;
	trees.emplace_back(10, 1, full_tree[0].data());

	aux::hash_picker picker(fs, trees, default_prio);

	// piece 5 failed verification; nothing else is known yet, so the
	// resulting block-hash request needs a real, non-trivial proof
	picker.verify_block_hashes(5_piece);

	typed_bitfield<piece_index_t> const pieces(10, false);

	aux::hash_request const picked = picker.pick_hashes(pieces);
	TEST_EQUAL(picked.base, 0);
	TEST_EQUAL(picked.index, 5);
	TEST_EQUAL(picked.count, 1);
	TEST_CHECK(picked.proof_layers > 0);

	auto const hashes =
		server_tree.get_hashes(picked.base, picked.index, picked.count, picked.proof_layers);

	// this is a legitimate, correctly sized response; it must be accepted
	aux::add_hashes_result const result = picker.add_hashes(picked, hashes);
	TEST_CHECK(result.valid);
}

TORRENT_TEST(unwanted_file_not_picked)
{
	file_storage fs;
	fs.set_piece_length(16 * 1024);

	fs.add_file_borrow({}, "test/tmp1", 4 * 512 * 16 * 1024);
	fs.add_file_borrow({}, "test/tmp2", 4 * 512 * 16 * 1024);

	aux::vector<aux::merkle_tree, file_index_t> trees;
	sha256_hash root = from_hex("0000000000000000000000000000000000000000000000000000000000000001");
	trees.emplace_back(4 * 512, 1, root.data());
	trees.emplace_back(4 * 512, 1, root.data());

	aux::vector<download_priority_t, file_index_t> const prio{dont_download, default_priority};
	aux::hash_picker picker(fs, trees, prio);

	typed_bitfield<piece_index_t> const pieces(2 * 4 * 512, true);
	aux::hash_request const picked = picker.pick_hashes(pieces);
	TEST_EQUAL(picked.file, 1_file);
	TEST_CHECK(!trees[0_file].is_full_tree());
}

TORRENT_TEST(unwanted_file_with_block_hashes_picked)
{
	file_storage fs;
	fs.set_piece_length(16 * 1024);

	fs.add_file_borrow({}, "test/tmp1", 4 * 512 * 16 * 1024);

	aux::vector<aux::merkle_tree, file_index_t> trees;
	auto const full_tree = build_tree(4 * 512);
	trees.emplace_back(4 * 512, 1, full_tree[0].data());

	aux::vector<download_priority_t, file_index_t> const prio{dont_download};
	aux::hash_picker picker(fs, trees, prio);

	// a block hash from data on disk makes the tree full. It still needs the
	// piece layer to be verified
	auto const leafs_start = full_tree.end_index() - merkle_num_leafs(4 * 512);
	picker.set_block_hash(0_piece, 0, full_tree[leafs_start]);
	TEST_CHECK(trees[0_file].is_full_tree());

	typed_bitfield<piece_index_t> const pieces(4 * 512, true);
	aux::hash_request const picked = picker.pick_hashes(pieces);
	TEST_EQUAL(picked.file, 0_file);
	TEST_EQUAL(picked.count, 512);
}

TORRENT_TEST(unwanted_file_hashes_not_added)
{
	file_storage fs;
	fs.set_piece_length(4 * 16 * 1024);

	fs.add_file_borrow({}, "test/tmp1", 4 * 512 * 16 * 1024);

	aux::vector<aux::merkle_tree, file_index_t> trees;
	auto const full_tree = build_tree(4 * 512);
	trees.emplace_back(4 * 512, 4, full_tree[0].data());

	aux::vector<download_priority_t, file_index_t> prio{default_priority};
	aux::hash_picker picker(fs, trees, prio);

	typed_bitfield<piece_index_t> const pieces(512, true);
	aux::hash_request const picked = picker.pick_hashes(pieces);
	TEST_EQUAL(picked.count, 512);

	// the file is set to dont_download while the request is in flight
	prio[0_file] = dont_download;

	auto const pieces_start = full_tree.begin() + merkle_num_nodes(512) - 512;
	std::vector<sha256_hash> hashes(pieces_start, pieces_start + 512);
	aux::add_hashes_result const result = picker.add_hashes(picked, hashes);
	TEST_CHECK(result.valid);
	TEST_CHECK(!trees[0_file].is_full_tree());
	TEST_CHECK(!picker.have_hash(0_piece));
	TEST_EQUAL(picker.pick_hashes(pieces).count, 0);

	// once the file is wanted again, so are the dropped hashes
	prio[0_file] = default_priority;
	TEST_CHECK(picker.pick_hashes(pieces) == picked);
	TEST_CHECK(picker.add_hashes(picked, hashes).valid);
	TEST_CHECK(picker.have_hash(0_piece));
}

TORRENT_TEST(release_unused_keeps_complete_piece_layer)
{
	file_storage fs;
	fs.set_piece_length(4 * 16 * 1024);

	fs.add_file_borrow({}, "test/tmp1", 4 * 512 * 16 * 1024);

	aux::vector<aux::merkle_tree, file_index_t> trees;
	auto const full_tree = build_tree(4 * 512);
	trees.emplace_back(4 * 512, 4, full_tree[0].data());

	aux::hash_picker picker(fs, trees, default_prio);

	typed_bitfield<piece_index_t> const pieces(512, true);
	aux::hash_request const picked = picker.pick_hashes(pieces);
	auto const pieces_start = full_tree.begin() + merkle_num_nodes(512) - 512;
	std::vector<sha256_hash> hashes(pieces_start, pieces_start + 512);
	TEST_CHECK(picker.add_hashes(picked, hashes).valid);
	TEST_CHECK(trees[0_file].is_full_tree());

	TEST_CHECK(trees[0_file].release_unused());
	picker.hashes_released(0_file);
	TEST_CHECK(!trees[0_file].is_full_tree());
	TEST_CHECK(picker.have_hash(0_piece));
	TEST_CHECK(picker.have_hash(511_piece));
	TEST_EQUAL(picker.pick_hashes(pieces).count, 0);
}

TORRENT_TEST(release_unused_drops_block_requests)
{
	file_storage fs;
	fs.set_piece_length(4 * 16 * 1024);

	fs.add_file_borrow({}, "test/tmp1", 4 * 512 * 16 * 1024);

	aux::vector<aux::merkle_tree, file_index_t> trees;
	auto const full_tree = build_tree(4 * 512);
	trees.emplace_back(4 * 512, 4, full_tree[0].data());

	aux::vector<download_priority_t, file_index_t> prio{default_priority};
	aux::hash_picker picker(fs, trees, prio);

	typed_bitfield<piece_index_t> const pieces(512, true);
	aux::hash_request const picked = picker.pick_hashes(pieces);
	auto const pieces_start = full_tree.begin() + merkle_num_nodes(512) - 512;
	std::vector<sha256_hash> hashes(pieces_start, pieces_start + 512);
	TEST_CHECK(picker.add_hashes(picked, hashes).valid);

	// a piece failed its hash check, so its block hashes are queued. They are
	// not picked here: a picked request is not picked again for
	// min_request_interval, which would hide a request left queued below
	picker.verify_block_hashes(0_piece);

	// the file is set to dont_download before the block hashes are requested.
	// Their reply would be dropped, so they must not be requested at all
	prio[0_file] = dont_download;
	TEST_CHECK(trees[0_file].release_unused());
	picker.hashes_released(0_file);
	TEST_EQUAL(picker.pick_hashes(pieces).count, 0);
	TEST_CHECK(picker.have_hash(0_piece));
}

TORRENT_TEST(release_unused_drops_partial_piece_layer)
{
	file_storage fs;
	fs.set_piece_length(4 * 16 * 1024);

	fs.add_file_borrow({}, "test/tmp1", 4 * 1024 * 16 * 1024);

	aux::vector<aux::merkle_tree, file_index_t> trees;
	auto const full_tree = build_tree(4 * 1024);
	trees.emplace_back(4 * 1024, 4, full_tree[0].data());

	aux::hash_picker picker(fs, trees, default_prio);

	auto const pieces_start = full_tree.begin() + merkle_num_nodes(1024) - 1024;
	std::vector<sha256_hash> hashes(pieces_start, pieces_start + 512);
	hashes.push_back(full_tree[2]);
	// the first half of the piece layer (base 2, index 0, 512 hashes), and
	// the uncle hash that proves it against the root (proof layers 9)
	TEST_CHECK(picker.add_hashes(aux::hash_request(0_file, 2, 0, 512, 9), hashes).valid);
	TEST_CHECK(trees[0_file].is_full_tree());

	TEST_CHECK(trees[0_file].release_unused());
	picker.hashes_released(0_file);
	TEST_CHECK(!trees[0_file].is_full_tree());
	TEST_CHECK(!picker.have_hash(0_piece));

	// the hashes are requested again
	typed_bitfield<piece_index_t> const pieces(1024, true);
	aux::hash_request const picked = picker.pick_hashes(pieces);
	TEST_EQUAL(picked.file, 0_file);
	TEST_EQUAL(picked.index, 0);
	TEST_EQUAL(picked.count, 512);
}

TORRENT_TEST(release_unused_keeps_block_hashes)
{
	file_storage fs;
	fs.set_piece_length(4 * 16 * 1024);

	fs.add_file_borrow({}, "test/tmp1", 4 * 512 * 16 * 1024);

	aux::vector<aux::merkle_tree, file_index_t> trees;
	auto const full_tree = build_tree(4 * 512);
	trees.emplace_back(4 * 512, 4, full_tree[0].data());

	aux::hash_picker picker(fs, trees, default_prio);

	auto const leafs_start = full_tree.end_index() - merkle_num_leafs(4 * 512);
	picker.set_block_hash(0_piece, 0, full_tree[leafs_start]);
	TEST_CHECK(trees[0_file].is_full_tree());

	TEST_CHECK(!trees[0_file].release_unused());
	TEST_CHECK(trees[0_file].is_full_tree());
}
