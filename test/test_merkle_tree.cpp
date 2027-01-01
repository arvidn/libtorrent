/*

Copyright (c) 2017, BitTorrent Inc.
Copyright (c) 2019-2020, Steven Siloti
Copyright (c) 2020, Alden Torres
Copyright (c) 2020-2021, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include <algorithm>
#include <iostream>

#include "libtorrent/aux_/merkle.hpp"
#include "libtorrent/aux_/merkle_tree.hpp"
#include "libtorrent/aux_/random.hpp"
#include "libtorrent/bitfield.hpp"

#include "test.hpp"
#include "test_utils.hpp"

using namespace lt;

namespace {

int const num_blocks = 259;
auto const f = build_tree(num_blocks);
int const num_leafs = merkle_num_leafs(num_blocks);
int const num_nodes = merkle_num_nodes(num_leafs);
int const num_pad_leafs = num_leafs - num_blocks;

using verified_t = bitfield;
verified_t const empty_verified(num_blocks);

using s = span<sha256_hash const>;

span<sha256_hash const> range(std::vector<sha256_hash> const& c, int first, int count)
{
	return s(c).subspan(first, count);
}

sha256_hash rand_sha256()
{
	sha256_hash ret;
	aux::random_bytes(ret);
	return ret;
}

std::vector<sha256_hash> build_proof(span<sha256_hash const> tree, int target, int end = 0)
{
	std::vector<sha256_hash> ret;
	while (target > end)
	{
		ret.push_back(tree[merkle_get_sibling(target)]);
		target = merkle_get_parent(target);
	}
	return ret;
}

std::vector<sha256_hash> corrupt(span<sha256_hash const> hashes)
{
	std::vector<sha256_hash> ret;
	ret.reserve(std::size_t(hashes.size()));
	std::copy(hashes.begin(), hashes.end(), std::back_inserter(ret));
	ret[146542934 % ret.size()][2] ^= 0x26;
	return ret;
}

bitfield all_set(int count)
{
	return bitfield(count, true);
}

bitfield none_set(int count)
{
	return bitfield(count);
}

bitfield set_range(bitfield bits, int start, int count)
{
	while (count > 0)
	{
		TORRENT_ASSERT(start >= 0);
		TORRENT_ASSERT(start < bits.size());
		bits.set_bit(start);
		++start;
		--count;
	}
	return bits;
}

bool mask_has_leafs(bitfield const& mask)
{
	int const first_leaf = merkle_first_leaf(num_leafs);
	for (int i = first_leaf; i < mask.size(); ++i)
		if (mask.get_bit(i))
			return true;
	return false;
}

void set_all_blocks(aux::merkle_tree& t)
{
	int const first_leaf = merkle_first_leaf(num_leafs);
	for (int i = 0; i < num_blocks; ++i)
	{
		auto const r = std::get<0>(t.set_block(i, f[first_leaf + i]));
		TEST_CHECK(r == aux::merkle_tree::set_block_result::ok
			|| r == aux::merkle_tree::set_block_result::unknown);
	}
	TEST_CHECK(t.is_complete());
}
}

TORRENT_TEST(load_tree)
{
	// test with full tree and valid root
	{
		aux::merkle_tree t(num_blocks, 1, f[0].data());
		t.load_tree(f, empty_verified);
		for (int i = 0; i < num_nodes - num_pad_leafs; ++i)
		{
			TEST_CHECK(t.has_node(i));
			TEST_CHECK(t.compare_node(i, f[i]));
		}
		for (int i = num_nodes - num_pad_leafs; i < num_nodes; ++i)
		{
			TEST_CHECK(!t.has_node(i));
			TEST_CHECK(t.compare_node(i, f[i]));
		}
	}

	// mismatching root hash
	{
		sha256_hash const bad_root("01234567890123456789012345678901");
		aux::merkle_tree t(num_blocks, 1, bad_root.data());
		t.load_tree(f, empty_verified);
		TEST_CHECK(t.has_node(0));
		for (int i = 1; i < num_nodes; ++i)
			TEST_CHECK(!t.has_node(i));
	}

	// mismatching size
	{
		aux::merkle_tree t(num_blocks, 1, f[0].data());
		t.load_tree(span<sha256_hash const>(f).first(f.end_index() - 1), empty_verified);
		TEST_CHECK(t.has_node(0));
		for (int i = 1; i < num_nodes; ++i)
			TEST_CHECK(!t.has_node(i));
	}
}

TORRENT_TEST(load_sparse_tree)
{
	// test with full tree and valid root
	{
		bitfield mask(int(f.size()), true);
		aux::merkle_tree t(num_blocks, 1, f[0].data());
		t.load_sparse_tree(f, mask, empty_verified);
		for (int i = 0; i < num_nodes - num_pad_leafs; ++i)
		{
			TEST_CHECK(t.has_node(i));
			TEST_CHECK(t.compare_node(i, f[i]));
		}
		for (int i = num_nodes - num_pad_leafs; i < num_nodes; ++i)
		{
			TEST_CHECK(!t.has_node(i));
			TEST_CHECK(t.compare_node(i, f[i]));
		}
	}

	// mismatching root hash
	{
		sha256_hash const bad_root("01234567890123456789012345678901");
		aux::merkle_tree t(num_blocks, 1, bad_root.data());
		bitfield mask(int(f.size()), false);
		mask.set_bit(1);
		mask.set_bit(2);
		t.load_sparse_tree(span<sha256_hash const>(f).subspan(1, 2), mask, empty_verified);
		TEST_CHECK(t.has_node(0));
		for (int i = 1; i < num_nodes; ++i)
			TEST_CHECK(!t.has_node(i));
	}

	// block layer
	{
		aux::merkle_tree t(num_blocks, 1, f[0].data());
		int const first_block = merkle_first_leaf(num_leafs);
		int const end_block = first_block + num_blocks;
		bitfield mask(int(f.size()), false);
		for (int i = first_block; i < end_block; ++i)
			mask.set_bit(i);
		t.load_sparse_tree(span<sha256_hash const>(f).subspan(first_block, num_blocks), mask, empty_verified);
		for (int i = 0; i < num_nodes - num_pad_leafs; ++i)
		{
			TEST_CHECK(t.has_node(i));
			TEST_CHECK(t.compare_node(i, f[i]));
		}
		for (int i = num_nodes - num_pad_leafs; i < num_nodes; ++i)
		{
			TEST_CHECK(!t.has_node(i));
			TEST_CHECK(t.compare_node(i, f[i]));
		}
	}

	// piece layer
	{
		int const num_pieces = (num_blocks + 1) / 2;
		int const first_piece = merkle_first_leaf(merkle_num_leafs(num_pieces));
		aux::merkle_tree t(num_blocks, 2, f[0].data());
		bitfield mask(int(f.size()), false);
		for (int i = first_piece, end = i + num_pieces; i < end; ++i)
			mask.set_bit(i);
		t.load_sparse_tree(span<sha256_hash const>(f).subspan(first_piece, num_pieces), mask, empty_verified);
		int const end_piece_layer = first_piece + merkle_num_leafs(num_pieces);
		for (int i = 0; i < end_piece_layer; ++i)
		{
			TEST_CHECK(t.has_node(i));
			TEST_CHECK(t.compare_node(i, f[i]));
		}
		for (int i = end_piece_layer; i < num_nodes; ++i)
		{
			TEST_CHECK(!t.has_node(i));
		}
	}
}

namespace {

// the hash of node idx if it only covers padding, otherwise zeros
sha256_hash padding_hash(int idx, int const block_count)
{
	int const first_leaf = merkle_first_leaf(merkle_num_leafs(block_count));
	int width = 1;
	while (idx < first_leaf)
	{
		idx = merkle_get_first_child(idx);
		width *= 2;
	}
	if (idx - first_leaf < block_count)
		return {};
	return merkle_pad(width, 1);
}

void test_roundtrip(aux::merkle_tree const& t
	, int const block_count
	, int const blocks_per_piece)
{
	auto const [tree, mask] = t.build_sparse_vector();

	aux::merkle_tree t2(block_count, blocks_per_piece, f[0].data());
	t2.load_sparse_tree(tree, mask, empty_verified);

	// nothing below the piece layer is saved
	int const num_pieces = (block_count + blocks_per_piece - 1) / blocks_per_piece;
	int const end = merkle_get_first_child(merkle_first_leaf(merkle_num_leafs(num_pieces)));
	TEST_EQUAL(mask.size(), end);
	for (int i = end; i < int(t.size()); ++i)
		TEST_CHECK(!t2.has_node(i));

	for (int i = 0; i < end; ++i)
	{
		// loading restores padding that may be missing from the original
		if (!t.has_node(i) && t2.has_node(i))
		{
			sha256_hash const pad = padding_hash(i, block_count);
			TEST_CHECK(!pad.is_all_zeros());
			TEST_EQUAL(t2[i], pad);
			continue;
		}

		TEST_EQUAL(t[i], t2[i]);
		TEST_EQUAL(t.has_node(i), t2.has_node(i));

		if (!t.has_node(i))
			TEST_CHECK(t[i].is_all_zeros());
		if (!t2.has_node(i))
			TEST_CHECK(t2[i].is_all_zeros());

		TEST_CHECK(t.compare_node(i, t2[i]));
		TEST_CHECK(t2.compare_node(i, t[i]));
	}
}
}

TORRENT_TEST(load_sparse_tree_restores_piece_layer_padding)
{
	int const blocks_per_piece = 4;
	int const num_pieces = (num_blocks + blocks_per_piece - 1) / blocks_per_piece;
	int const piece_layer_size = merkle_num_leafs(num_pieces);
	int const first_piece = merkle_first_leaf(piece_layer_size);
	int const end_piece_layer = merkle_get_first_child(first_piece);

	// with a piece missing, this can't be loaded as a piece layer
	int const missing_piece = first_piece + 3;
	bitfield mask(end_piece_layer, false);
	std::vector<sha256_hash> sparse;
	for (int i = 0; i < end_piece_layer; ++i)
	{
		if (!padding_hash(i, num_blocks).is_all_zeros() || i == missing_piece)
			continue;
		mask.set_bit(i);
		sparse.push_back(f[i]);
	}

	aux::merkle_tree t(num_blocks, blocks_per_piece, f[0].data());
	t.load_sparse_tree(sparse, mask, empty_verified);

	for (int i = 0; i < end_piece_layer; ++i)
	{
		// a hash can't be validated without its sibling
		if (i == missing_piece || i == merkle_get_sibling(missing_piece))
		{
			TEST_CHECK(!t.has_node(i));
			continue;
		}
		TEST_CHECK(t.has_node(i));
		TEST_CHECK(t.compare_node(i, f[i]));
	}

	// the second half of the piece layer is mostly padding
	auto const hashes = t.get_hashes(2, piece_layer_size / 2, piece_layer_size / 2, 0);
	TEST_EQUAL(int(hashes.size()), piece_layer_size / 2);
	for (int i = 0; i < int(hashes.size()); ++i)
		TEST_CHECK(hashes[std::size_t(i)] == f[first_piece + piece_layer_size / 2 + i]);
}

// the torrent loads the piece layer from the .torrent file before loading the
// merkle tree from resume data. An incomplete piece layer in the resume data
// must not lose any of it
TORRENT_TEST(load_sparse_tree_onto_piece_layer)
{
	int const blocks_per_piece = 4;
	int const num_pieces = (num_blocks + blocks_per_piece - 1) / blocks_per_piece;
	int const piece_layer_size = merkle_num_leafs(num_pieces);
	int const first_piece = merkle_first_leaf(piece_layer_size);
	int const end_piece_layer = merkle_get_first_child(first_piece);

	int const missing_piece = first_piece + 3;
	bitfield mask(end_piece_layer, false);
	std::vector<sha256_hash> sparse;
	for (int i = 0; i < end_piece_layer; ++i)
	{
		if (!padding_hash(i, num_blocks).is_all_zeros() || i == missing_piece)
			continue;
		mask.set_bit(i);
		sparse.push_back(f[i]);
	}

	aux::merkle_tree t(num_blocks, blocks_per_piece, f[0].data());
	TEST_CHECK(t.load_piece_layer(
		span<char const>(f[first_piece].data(), sha256_hash::size() * num_pieces)));
	t.load_sparse_tree(sparse, mask, empty_verified);

	for (int i = 0; i < end_piece_layer; ++i)
	{
		TEST_CHECK(t.has_node(i));
		TEST_CHECK(t.compare_node(i, f[i]));
	}

	auto const piece_layer = t.get_piece_layer();
	TEST_EQUAL(int(piece_layer.size()), num_pieces);
	for (int i = 0; i < num_pieces; ++i)
		TEST_CHECK(piece_layer[i] == f[first_piece + i]);
}

TORRENT_TEST(roundtrip_empty_tree)
{
	aux::merkle_tree t(num_blocks, 1, f[0].data());
	test_roundtrip(t, num_blocks, 1);
}

TORRENT_TEST(roundtrip_full_tree)
{
	aux::merkle_tree t(num_blocks, 1, f[0].data());
	t.load_tree(f, empty_verified);
	test_roundtrip(t, num_blocks, 1);
}

TORRENT_TEST(roundtrip_piece_layer_tree)
{
	aux::merkle_tree t(num_blocks, 2, f[0].data());
	auto sparse_tree = f;
	for (int i = f.end_index() / 2; i < f.end_index(); ++i)
		sparse_tree[i] = lt::sha256_hash{};
	t.load_tree(sparse_tree, empty_verified);
	test_roundtrip(t, num_blocks, 2);
}

TORRENT_TEST(roundtrip_partial_tree)
{
	aux::merkle_tree t(num_blocks, 2, f[0].data());
	auto sparse_tree = f;
	for (int i = f.end_index() / 4; i < f.end_index(); ++i)
	{
		if ((i % 3) == 0)
			sparse_tree[i] = lt::sha256_hash{};
	}

	t.load_tree(sparse_tree, empty_verified);
	test_roundtrip(t, num_blocks, 2);
}

TORRENT_TEST(roundtrip_more_partial_tree)
{
	aux::merkle_tree t(num_blocks, 2, f[0].data());
	auto sparse_tree = f;
	for (int i = f.end_index() / 4; i < f.end_index(); ++i)
	{
		if ((i % 4) == 0)
			sparse_tree[i] = lt::sha256_hash{};
	}

	t.load_tree(sparse_tree, empty_verified);
	test_roundtrip(t, num_blocks, 2);
}

TORRENT_TEST(roundtrip_one_block_tree)
{
	aux::merkle_tree t(1, 256, f[0].data());
	t.load_tree(span<sha256_hash const>(f).first(1), empty_verified);
	test_roundtrip(t, 1, 256);
}

TORRENT_TEST(roundtrip_two_block_tree)
{
	aux::merkle_tree t(2, 256, f[0].data());
	t.load_tree(span<sha256_hash const>(f).first(3), verified_t(std::size_t(2), false));
	test_roundtrip(t, 2, 256);
}

TORRENT_TEST(roundtrip_two_block_partial_tree)
{
	auto pf = f;
	pf.resize(3);
	pf[2].clear();
	aux::merkle_tree t(2, 256, f[0].data());
	t.load_tree(pf, verified_t(std::size_t(2), false));
	test_roundtrip(t, 2, 256);
}

TORRENT_TEST(small_tree)
{
	// a tree with a single block but large piece size
	aux::merkle_tree t(1, 256, f[0].data());

	TEST_CHECK(t.build_vector() == std::vector<lt::sha256_hash>{f[0]});
}

// the 4 layers of the tree:
//                        0
//             1                     2
//       3          4            5         6
//   7     8     9    10    11    12     13   14
// 15 16 17 18 19 20 21 22 23 24 25 26 27 28 29 30

TORRENT_TEST(sparse_merkle_tree_block_layer)
{
	aux::merkle_tree t(num_blocks, 2, f[0].data());

	t.load_tree(span<sha256_hash const>(f).first(int(t.size())), empty_verified);

	for (int i = 0; i < int(t.size()); ++i)
		TEST_CHECK(t[i] == f[i]);
}

TORRENT_TEST(build_sparse_vector_drops_leafs)
{
	int const blocks_per_piece = 4;
	int const num_pieces = (num_blocks + blocks_per_piece - 1) / blocks_per_piece;
	int const piece_layer_start = merkle_first_leaf(merkle_num_leafs(num_pieces));
	int const end_piece_layer = merkle_get_first_child(piece_layer_start);
	int const first_leaf = merkle_first_leaf(num_leafs);

	// the piece layer is padded, and the padding must not be saved
	TEST_CHECK(num_pieces != merkle_num_leafs(num_pieces));
	bitfield const piece_layer_mask =
		set_range(none_set(end_piece_layer), piece_layer_start, num_pieces);
	auto const piece_hashes = range(f, piece_layer_start, num_pieces);

	aux::merkle_tree t(num_blocks, blocks_per_piece, f[0].data());
	TEST_CHECK(t.load_piece_layer(
		span<char const>(f[piece_layer_start].data(), sha256_hash::size() * num_pieces)));

	// full_tree mode, with the first piece verified and a block of the second
	// piece not yet verified
	for (int i = 0; i < blocks_per_piece + 1; ++i)
		t.set_block(i, f[first_leaf + i]);
	TEST_CHECK(t.verified_leafs().get_bit(0));
	{
		auto const [sparse, mask] = t.build_sparse_vector();
		TEST_CHECK(mask == piece_layer_mask);
		TEST_CHECK(
			std::equal(sparse.begin(), sparse.end(), piece_hashes.begin(), piece_hashes.end()));
		aux::merkle_tree t2(num_blocks, blocks_per_piece, f[0].data());
		t2.load_sparse_tree(sparse, mask, t.verified_leafs());
		// loaded as a piece layer, without verified bits
		TEST_CHECK(t2.verified_leafs().empty());
		TEST_CHECK(t2.get_piece_layer() == t.get_piece_layer());
		set_all_blocks(t2);
	}

	// block_layer mode
	set_all_blocks(t);
	{
		auto const [sparse, mask] = t.build_sparse_vector();
		TEST_CHECK(mask == piece_layer_mask);
		TEST_CHECK(
			std::equal(sparse.begin(), sparse.end(), piece_hashes.begin(), piece_hashes.end()));
		aux::merkle_tree t2(num_blocks, blocks_per_piece, f[0].data());
		t2.load_sparse_tree(sparse, mask, t.verified_leafs());
		TEST_CHECK(t2.get_piece_layer() == t.get_piece_layer());
		set_all_blocks(t2);
	}
}

TORRENT_TEST(drop_block_layer)
{
	int const first_leaf = merkle_first_leaf(num_leafs);

	// multiple pieces, and a file smaller than a piece
	for (int const blocks_per_piece : {4, 1024})
	{
		aux::merkle_tree t(num_blocks, blocks_per_piece, f[0].data());
		set_all_blocks(t);
		auto const resume = t.build_sparse_vector();

		t.drop_block_layer();
		TEST_CHECK(!t.has_node(first_leaf));
		TEST_CHECK(t.build_sparse_vector() == resume);

		// a late hash response must not bring the block hashes back
		TEST_CHECK(t.add_hashes(
			first_leaf, piece_index_t::diff_type(0), range(f, first_leaf, num_leafs), {}));
		TEST_CHECK(!t.has_node(first_leaf));

		// a re-check must still tell good blocks from bad ones
		for (int i = 0; i < num_blocks; ++i)
			t.set_block(i, i == 2 ? rand_sha256() : f[first_leaf + i]);
		TEST_CHECK(!t.blocks_verified(0, 4));
		set_all_blocks(t);
	}
}

TORRENT_TEST(build_sparse_vector_full_tree_incomplete_piece_layer)
{
	int const blocks_per_piece = 4;
	int const num_pieces = (num_blocks + blocks_per_piece - 1) / blocks_per_piece;
	int const piece_layer_start = merkle_first_leaf(merkle_num_leafs(num_pieces));
	int const end_piece_layer = merkle_get_first_child(piece_layer_start);

	// the tree down to the piece layer, without the first two piece hashes.
	// Their parent is known, so the rest of the layer still verifies
	auto pf = f;
	std::fill(pf.begin() + piece_layer_start, pf.begin() + piece_layer_start + 2, sha256_hash{});
	std::fill(pf.begin() + end_piece_layer, pf.end(), sha256_hash{});

	aux::merkle_tree t(num_blocks, blocks_per_piece, f[0].data());
	t.load_tree(pf, empty_verified);

	// the padding and the interior nodes are needed to load a partial piece
	// layer
	auto const [sparse, mask] = t.build_sparse_vector();
	bitfield expected_mask = all_set(end_piece_layer);
	expected_mask.clear_bit(piece_layer_start);
	expected_mask.clear_bit(piece_layer_start + 1);
	TEST_CHECK(mask == expected_mask);
	TEST_EQUAL(int(sparse.size()), expected_mask.count());

	aux::merkle_tree t2(num_blocks, blocks_per_piece, f[0].data());
	t2.load_sparse_tree(sparse, mask, t.verified_leafs());
	TEST_CHECK(t2.get_piece_layer() == t.get_piece_layer());
}

TORRENT_TEST(build_sparse_vector_single_piece_file)
{
	// a file smaller than one piece. Its piece hash is the root
	int const blocks = 3;
	auto const small = build_tree(blocks);
	int const first_leaf = merkle_first_leaf(merkle_num_leafs(blocks));
	aux::merkle_tree t(blocks, 8, small[0].data());
	for (int i = 0; i < blocks; ++i)
		t.set_block(i, small[first_leaf + i]);
	TEST_CHECK(t.is_complete());

	auto const [sparse, mask] = t.build_sparse_vector();
	TEST_EQUAL(mask.size(), 1);
	TEST_EQUAL(int(sparse.size()), 1);
	TEST_CHECK(sparse[0] == small[0]);
	TEST_CHECK(mask.get_bit(0));
	for (int i = 1; i < mask.size(); ++i)
		TEST_CHECK(!mask.get_bit(i));
}

TORRENT_TEST(build_sparse_vector_single_block_per_piece_keeps_leafs)
{
	aux::merkle_tree t(num_blocks, 1, f[0].data());
	t.load_tree(f, empty_verified);
	auto const [sparse, mask] = t.build_sparse_vector();
	TEST_CHECK(mask_has_leafs(mask));
	TEST_EQUAL(mask.size(), int(t.size()));
}

TORRENT_TEST(large_file_sparse_vector_size)
{
	// an 8 TiB file with 256 MiB pieces
	int const blocks = 1 << 29;
	int const blocks_per_piece = 1 << 14;
	aux::merkle_tree const t(blocks, blocks_per_piece, f[0].data());
	auto const [sparse, mask] = t.build_sparse_vector();
	TEST_CHECK(sparse.empty());
	TEST_EQUAL(mask.size(), merkle_get_first_child(merkle_first_leaf(blocks / blocks_per_piece)));
	TEST_CHECK(t.verified_leafs().empty());
}

TORRENT_TEST(get_piece_layer)
{
	// 8 blocks per piece.
	aux::merkle_tree t(num_blocks, 8, f[0].data());
	TEST_CHECK(t.verified_leafs().empty());
	t.load_tree(span<sha256_hash const>(f).first(int(t.size())), empty_verified);

	int const num_pieces = (num_blocks + 7) / 8;
	int const piece_layer_size = merkle_num_leafs(num_pieces);
	int const piece_layer_start = merkle_first_leaf(piece_layer_size);
	auto const piece_layer = t.get_piece_layer();

	TEST_CHECK(t.verified_leafs() == all_set(num_blocks));

	TEST_EQUAL(num_pieces, int(piece_layer.size()));
	for (int i = 0; i < int(piece_layer.size()); ++i)
	{
		TEST_CHECK(t[piece_layer_start + i] == piece_layer[i]);
	}
}

TORRENT_TEST(get_piece_layer_single_piece)
{
	// a file smaller than a piece
	aux::merkle_tree t(num_blocks, 1024, f[0].data());
	TEST_CHECK(t.get_piece_layer() == aux::vector<sha256_hash>{f[0]});

	t.load_tree(span<sha256_hash const>(f).first(int(t.size())), empty_verified);
	TEST_CHECK(t.verified_leafs() == all_set(num_blocks));
	TEST_CHECK(t.get_piece_layer() == aux::vector<sha256_hash>{f[0]});
}

TORRENT_TEST(get_piece_layer_piece_layer_mode)
{
	aux::merkle_tree t(num_blocks, 4, f[0].data());
	int const num_pieces = (num_blocks + 3) / 4;

	// add the entire piece layer
	t.load_piece_layer(span<char const>(f[127].data(), sha256_hash::size() * num_pieces));

	int const piece_layer_size = merkle_num_leafs(num_pieces);
	int const piece_layer_start = merkle_first_leaf(piece_layer_size);
	auto const piece_layer = t.get_piece_layer();

	TEST_CHECK(t.verified_leafs().empty());

	TEST_EQUAL(num_pieces, int(piece_layer.size()));
	for (int i = 0; i < int(piece_layer.size()); ++i)
	{
		TEST_CHECK(t[piece_layer_start + i] == piece_layer[i]);
	}
}

TORRENT_TEST(merkle_tree_get_hashes)
{
	aux::merkle_tree t(num_blocks, 2, f[0].data());

	t.load_tree(span<sha256_hash const>(f).first(int(t.size())), empty_verified);

	// all nodes leaf layer
	{
		auto h = t.get_hashes(0, 0, num_blocks, 0);
		TEST_CHECK(s(h) == range(f, 511, num_blocks));
	}

	// all nodes leaf layer but the first
	{
		auto h = t.get_hashes(0, 1, num_blocks - 1, 0);
		TEST_CHECK(s(h) == range(f, 512, num_blocks - 1));
	}

	// all nodes leaf layer but the last
	{
		auto h = t.get_hashes(0, 0, num_blocks - 1, 0);
		TEST_CHECK(s(h) == range(f, 511, num_blocks - 1));
	}

	// one layer up
	{
		auto h = t.get_hashes(1, 0, 256, 0);
		TEST_CHECK(s(h) == range(f, 255, 256));
	}

	// one layer up + one layer proof
	{
		auto h = t.get_hashes(1, 0, 4, 2);
		TEST_CHECK(s(h).first(4) == range(f, 255, 4));

		// the proof is the sibling to the root of the tree we got back.
		// the hashes are rooted at 255 / 2 / 2 = 63
		std::vector<sha256_hash> const proofs{f[merkle_get_sibling(63)]};
		TEST_CHECK(s(h).subspan(4) == s(proofs));
	}

	// one layer up, hashes 2 - 10, 5 proof layers
	{
		auto h = t.get_hashes(1, 2, 8, 5);
		TEST_CHECK(s(h).first(8) == range(f, 255 + 2, 8));

		// the proof is the sibling to the root of the tree we got back.
		int const start_proofs = merkle_get_parent(merkle_get_parent(merkle_get_parent(257)));
		std::vector<sha256_hash> const proofs{
			f[merkle_get_sibling(start_proofs)]
			, f[merkle_get_sibling(merkle_get_parent(start_proofs))]
			, f[merkle_get_sibling(merkle_get_parent(merkle_get_parent(start_proofs)))]
			};
		TEST_CHECK(s(h).subspan(8) == s(proofs));
	}

	// full tree
	{
		auto h = t.get_hashes(0, 0, 512, 8);
		TEST_CHECK(s(h) == range(f, 511, 512));
		// there won't be any proofs, since we got the full tree
	}

	// second half of the tree
	{
		auto h = t.get_hashes(0, 256, 256, 8);
		TEST_CHECK(s(h).first(256) == range(f, 511 + 256, 256));

		// there just one proof hash
		std::vector<sha256_hash> const proofs{ f[1] };
		TEST_CHECK(s(h).subspan(256) == s(proofs));
	}

	// 3rd quarter of the tree
	{
		auto h = t.get_hashes(0, 256, 128, 8);
		TEST_CHECK(s(h).first(128) == range(f, 511 + 256, 128));

		// there just two proof hashes
		std::vector<sha256_hash> const proofs{ f[6], f[1] };
		TEST_CHECK(s(h).subspan(128) == s(proofs));
	}

	// 3rd quarter of the tree, starting one layer up
	{
		auto h = t.get_hashes(1, 128, 64, 7);
		TEST_CHECK(s(h).first(64) == range(f, 255 + 128, 64));

		// still just two proof hashes
		std::vector<sha256_hash> const proofs{ f[6], f[1] };
		TEST_CHECK(s(h).subspan(64) == s(proofs));
	}

	// 3rd quarter of the tree, starting one layer up
	// request no proof hashes
	{
		auto h = t.get_hashes(1, 128, 64, 0);
		TEST_CHECK(s(h) == range(f, 255 + 128, 64));
	}

	// a single leaf (count == 1) has no internal subtree of its own, so its
	// immediate sibling must be included as the first proof hash
	{
		auto h = t.get_hashes(0, 0, 1, 8);
		TEST_CHECK(s(h).first(1) == range(f, 511, 1));
		TEST_CHECK(s(h).subspan(1) == s(build_proof(f, 511)));
	}
}

//                             0
//                  1                     2
//            3          4            5         6
//        7     8     9    10    11    12     13   14
//      15 16 17 18 19 20 21 22 23 24 25 26 27 28 29 30
//     31      ...                                    62
//    63      ...                                      126
//   127     ...                                        254  <- piece layer
//  255     ...                                          510
// 511     ...         771   ... padding ...              1022 <- block layer

using pdiff = piece_index_t::diff_type;

TORRENT_TEST(add_hashes_full_tree)
{
	for (int blocks_per_piece : {1, 2, 4})
	{
		aux::merkle_tree t(num_blocks, blocks_per_piece, f[0].data());

		// add the entire block layer
		auto const result = t.add_hashes(511, pdiff(1), range(f, 511, 512), span<sha256_hash const>());

		TEST_CHECK(result);
		if (!result) return;

		auto const& res = *result;
		TEST_EQUAL(res.passed.size(), 0);
		TEST_EQUAL(res.failed.size(), 0);

		// check the piece layer
		for (int i = 127; i < 255; ++i)
			TEST_EQUAL(t[i], f[i]);

		// check the block layer
		for (int i = 511; i < 1023; ++i)
			TEST_EQUAL(t[i], f[i]);

		TEST_CHECK(t.verified_leafs() == all_set(num_blocks));
	}
}

TORRENT_TEST(add_hashes_one_piece)
{
	int const blocks_per_piece = 4;
	for (int piece_index : {0, 64, 5, 30})
	{
		aux::merkle_tree t(num_blocks, blocks_per_piece, f[0].data());

		int const insert_idx = 127 + piece_index;
		auto const result = t.add_hashes(511 + piece_index * blocks_per_piece, pdiff(1)
			, range(f, 511 + piece_index * blocks_per_piece, blocks_per_piece)
			, build_proof(f, insert_idx));

		TEST_CHECK(result);
		if (!result) return;

		auto const& res = *result;
		TEST_EQUAL(res.passed.size(), 0);
		TEST_EQUAL(res.failed.size(), 0);

		// the trail of proof hashes
		for (int i = insert_idx; i > 0; i = merkle_get_parent(i))
		{
			TEST_EQUAL(t[i], f[i]);
			TEST_EQUAL(t[merkle_get_sibling(i)], f[merkle_get_sibling(i)]);
		}

		// check the piece layer
		for (int i = 127; i < 255; ++i)
		{
			// one is the root of the hashes we added, the other is part of the
			// proof anchroing it in the root
			if (i == 127 + piece_index || merkle_get_sibling(i) == 127 + piece_index)
				TEST_EQUAL(t[i], f[i]);
			else
				TEST_CHECK(t[i].is_all_zeros());
		}

		// check the block layer
		for (int i = 511; i < 1023; ++i)
		{
			if (i >= 511 + piece_index*blocks_per_piece && i < 511 + piece_index*blocks_per_piece + 4)
				TEST_EQUAL(t[i], f[i]);
			else
				TEST_CHECK(t[i].is_all_zeros());
		}

		int const start_block = piece_index * blocks_per_piece;
		int const end_block = std::min(blocks_per_piece, num_blocks - start_block);
		TEST_CHECK(t.verified_leafs() == set_range(none_set(num_blocks)
			, start_block, end_block));
	}
}

TORRENT_TEST(add_hashes_one_piece_invalid_proof)
{
	int const blocks_per_piece = 4;
	for (int piece_index : {0, 64, 5, 30})
	{
		aux::merkle_tree t(num_blocks, blocks_per_piece, f[0].data());

		int const insert_idx = 127 + piece_index;
		auto const result = t.add_hashes(511 + piece_index * blocks_per_piece, pdiff(1)
			, range(f, 511 + piece_index * blocks_per_piece, blocks_per_piece)
			, corrupt(build_proof(f, insert_idx)));

		TEST_CHECK(!result);
		TEST_CHECK(t.verified_leafs() == none_set(num_blocks));
	}
}

TORRENT_TEST(add_hashes_one_piece_invalid_hash)
{
	int const blocks_per_piece = 4;
	for (int piece_index : {0, 64, 5, 30})
	{
		aux::merkle_tree t(num_blocks, blocks_per_piece, f[0].data());

		int const insert_idx = 127 + piece_index;
		auto const result = t.add_hashes(511 + piece_index * blocks_per_piece, pdiff(1)
			, corrupt(range(f, 511 + piece_index * blocks_per_piece, blocks_per_piece))
			, build_proof(f, insert_idx));

		TEST_CHECK(!result);
		TEST_CHECK(t.verified_leafs() == none_set(num_blocks));
	}
}

TORRENT_TEST(add_hashes_full_tree_existing_valid_blocks)
{
	for (int piece_index : {0, 63})
	{
		for (int blocks_per_piece : {1, 2, 4})
		{
			aux::merkle_tree t(num_blocks, blocks_per_piece, f[0].data());

			for (int i = 511 + piece_index * blocks_per_piece;
				i < 511 + std::min(piece_index * blocks_per_piece + 8, num_blocks);
				++i)
			{
				auto ret = t.set_block(i - 511, f[i]);
				TEST_CHECK(std::get<0>(ret) == aux::merkle_tree::set_block_result::unknown);
			}

			// add the entire block layer
			auto const result = t.add_hashes(511, pdiff(10), range(f, 511, 512), span<sha256_hash const>());

			TEST_CHECK(result);
			if (!result) return;

			auto const& res = *result;
			TEST_EQUAL(res.passed.size(), std::size_t(8 / blocks_per_piece));
			TEST_EQUAL(res.failed.size(), 0);

			piece_index_t idx(piece_index + 10);
			for (auto passed : res.passed)
			{
				TEST_EQUAL(passed, idx);
				++idx;
			}

			TEST_CHECK(t.verified_leafs() == all_set(num_blocks));
		}
	}
}

TORRENT_TEST(add_hashes_full_tree_existing_invalid_blocks)
{
	for (int piece_index : {0, 63})
	{
		std::cout << "piece: " << piece_index << std::endl;
		for (int blocks_per_piece : {1, 2, 4})
		{
			std::cout << "block per piece: " << blocks_per_piece << std::endl;
			aux::merkle_tree t(num_blocks, blocks_per_piece, f[0].data());

			for (int i = 511 + piece_index * blocks_per_piece;
				i < 511 + std::min(piece_index * blocks_per_piece + 8, num_blocks);
				++i)
			{
				// the hash is invalid
				auto ret = t.set_block(i - 511, rand_sha256());
				TEST_CHECK(std::get<0>(ret) == aux::merkle_tree::set_block_result::unknown);
			}

			// add the entire block layer
			auto const result = t.add_hashes(511, pdiff(10), range(f, 511, 512), span<sha256_hash const>());

			TEST_CHECK(result);
			if (!result) return;

			auto const& res = *result;
			TEST_EQUAL(res.passed.size(), 0);
			TEST_EQUAL(res.failed.size(), std::size_t(8 / blocks_per_piece));

			piece_index_t idx(piece_index);
			for (auto failed : res.failed)
			{
				TEST_EQUAL(failed.first, idx + pdiff(10));
				TEST_EQUAL(int(failed.second.size()), std::min(blocks_per_piece
					, num_blocks - static_cast<int>(idx) * blocks_per_piece));
				++idx;
				int block = 0;
				for (auto const b : failed.second)
				{
					TEST_EQUAL(b, block);
					++block;
				}
			}

			TEST_CHECK(t.verified_leafs() == all_set(num_blocks));
		}
	}
}

// a piece must only be reported as passed once every one of its blocks has
// matched; a partial set of already-known, matching blocks must not be
// enough, but the full set must still be recognized once it is.
TORRENT_TEST(add_hashes_full_tree_existing_valid_blocks_partial_piece)
{
	for (int piece_index : {0, 63})
	{
		for (int blocks_per_piece : {2, 4})
		{
			for (int known_count = 1; known_count <= blocks_per_piece; ++known_count)
			{
				aux::merkle_tree t(num_blocks, blocks_per_piece, f[0].data());

				// pre-confirm only the piece's first known_count blocks; the
				// rest (if any) are established by add_hashes() below
				int const piece_start = piece_index * blocks_per_piece;
				for (int i = piece_start; i < piece_start + known_count; ++i)
				{
					auto const set_ret = t.set_block(i, f[511 + i]);
					TEST_CHECK(std::get<0>(set_ret) == aux::merkle_tree::set_block_result::unknown);
				}

				// add the entire block layer
				auto const result =
					t.add_hashes(511, pdiff(10), range(f, 511, 512), span<sha256_hash const>());

				TEST_CHECK(result);
				if (!result)
					return;

				auto const& res = *result;
				TEST_EQUAL(res.failed.size(), 0);

				piece_index_t const piece(piece_index + 10);
				bool const piece_passed =
					std::find(res.passed.begin(), res.passed.end(), piece) != res.passed.end();

				// only once every block was already confirmed may the piece
				// be reported as passed
				TEST_EQUAL(piece_passed, known_count == blocks_per_piece);

				TEST_CHECK(t.verified_leafs() == all_set(num_blocks));
			}
		}
	}
}

// a piece whose block hashes are already verified must not be reported as
// passed again: neither when a block-layer answer arrives a second time (a
// second peer answering the same request, or the piece failing again and its
// block hashes being requested once more), nor when its piece-layer hash
// arrives again. The data on disk may no longer match the verified leaves.
TORRENT_TEST(add_hashes_already_verified_piece_not_reported_again)
{
	int const blocks_per_piece = 4;
	for (int piece_index : {0, 64, 5, 30})
	{
		aux::merkle_tree t(num_blocks, blocks_per_piece, f[0].data());
		int const first = piece_index * blocks_per_piece;
		int const count = std::min(blocks_per_piece, num_blocks - first);
		for (int i = first; i < first + count; ++i)
		{
			auto const set_ret = t.set_block(i, f[511 + i]);
			TEST_CHECK(std::get<0>(set_ret) == aux::merkle_tree::set_block_result::unknown);
		}

		auto const proof = build_proof(f, 127 + piece_index);
		for (int round = 0; round < 2; ++round)
		{
			auto const result =
				t.add_hashes(511 + first, pdiff(1), range(f, 511 + first, blocks_per_piece), proof);
			TEST_CHECK(result);
			if (!result)
				return;
			TEST_EQUAL(result->failed.size(), 0);
			TEST_EQUAL(result->passed.size(), std::size_t(round == 0 ? 1 : 0));
			if (round == 0 && !result->passed.empty())
				TEST_EQUAL(result->passed[0], piece_index_t(piece_index + 1));
			TEST_CHECK(t.blocks_verified(first, count));
		}

		// the piece layer, with this piece's hash, arrives as well
		auto const layer =
			t.add_hashes(127, pdiff(1), range(f, 127, 128), span<sha256_hash const>());
		TEST_CHECK(layer);
		if (!layer)
			return;
		TEST_EQUAL(layer->failed.size(), 0);
		TEST_EQUAL(layer->passed.size(), 0);
	}
}

// the piece-layer counterpart: blocks hashed while the piece hash was
// unknown pass when it arrives, but not when it arrives a second time
TORRENT_TEST(add_hashes_piece_layer_twice_reports_passed_once)
{
	int const blocks_per_piece = 4;
	for (int piece_index : {0, 64, 5, 30})
	{
		aux::merkle_tree t(num_blocks, blocks_per_piece, f[0].data());
		int const first = piece_index * blocks_per_piece;
		int const count = std::min(blocks_per_piece, num_blocks - first);
		for (int i = first; i < first + count; ++i)
			t.set_block(i, f[511 + i]);

		auto const proof = build_proof(f, 127 + piece_index);
		for (int round = 0; round < 2; ++round)
		{
			auto const result =
				t.add_hashes(127 + piece_index, pdiff(1), range(f, 127 + piece_index, 1), proof);
			TEST_CHECK(result);
			if (!result)
				return;
			TEST_EQUAL(result->failed.size(), 0);
			TEST_EQUAL(result->passed.size(), std::size_t(round == 0 ? 1 : 0));
			TEST_CHECK(t.blocks_verified(first, count));
		}
	}
}

TORRENT_TEST(set_block_full_block_layer)
{
	int const blocks_per_piece = 4;
	aux::merkle_tree t(num_blocks, blocks_per_piece, f[0].data());

	{
		// add the entire block layer
		auto const result = t.add_hashes(511, pdiff(1), range(f, 511, 512), span<sha256_hash const>());
		TEST_CHECK(result);
		if (!result) return;
	}

	TEST_CHECK(t.verified_leafs() == all_set(num_blocks));

	for (int block = 0; block < num_blocks; ++block)
	{
		// the tree is complete, we know all hashes already. This is just
		// comparing the hash against what we have in the tree
		auto const result = t.set_block(block, f[511 + block]);
		TEST_CHECK(std::get<0>(result) == aux::merkle_tree::set_block_result::ok);
		TEST_EQUAL(std::get<1>(result), block);
		TEST_EQUAL(std::get<2>(result), 1);
	}
}

TORRENT_TEST(set_block_invalid_full_block_layer)
{
	int const blocks_per_piece = 4;
	aux::merkle_tree t(num_blocks, blocks_per_piece, f[0].data());

	{
		// add the entire block layer
		auto const result = t.add_hashes(511, pdiff(1), range(f, 511, 512), span<sha256_hash const>());
		TEST_CHECK(result);
		if (!result) return;
	}

	TEST_CHECK(t.verified_leafs() == all_set(num_blocks));

	for (int block = 0; block < num_blocks; ++block)
	{
		// the tree is complete, we know all hashes already. This is just
		// comparing the hash against what we have in the tree
		auto const result = t.set_block(block, rand_sha256());
		TEST_CHECK(std::get<0>(result) == aux::merkle_tree::set_block_result::block_hash_failed);
		TEST_EQUAL(std::get<1>(result), block);
		TEST_EQUAL(std::get<2>(result), 1);
	}
}

TORRENT_TEST(set_block_full_piece_layer)
{
	int const blocks_per_piece = 4;
	aux::merkle_tree t(num_blocks, blocks_per_piece, f[0].data());

	{
		// add the entire piece layer
		auto const result = t.add_hashes(127, pdiff(1), range(f, 127, 128), span<sha256_hash const>());
		TEST_CHECK(result);
		if (!result) return;
	}

	for (int block = 0; block < num_blocks; ++block)
	{
		auto const result = t.set_block(block, f[511 + block]);
		if ((block % blocks_per_piece) == blocks_per_piece - 1 || block == num_blocks - 1)
		{
			TEST_CHECK(std::get<0>(result) == aux::merkle_tree::set_block_result::ok);
			TEST_EQUAL(std::get<1>(result), block - (block % blocks_per_piece));
			TEST_EQUAL(std::get<2>(result), blocks_per_piece);
			TEST_CHECK(t.verified_leafs() == set_range(none_set(num_blocks), 0, block + 1));
		}
		else
		{
			TEST_CHECK(std::get<0>(result) == aux::merkle_tree::set_block_result::unknown);
			TEST_CHECK(t.verified_leafs() == set_range(none_set(num_blocks), 0, block - (block % blocks_per_piece)));
		}
	}
}

TORRENT_TEST(set_block_invalid_full_piece_layer)
{
	int const blocks_per_piece = 4;
	aux::merkle_tree t(num_blocks, blocks_per_piece, f[0].data());

	{
		// add the entire piece layer
		auto const result = t.add_hashes(127, pdiff(1), range(f, 127, 128), span<sha256_hash const>());
		TEST_CHECK(result);
		if (!result) return;
	}

	for (int block = 0; block < num_blocks; ++block)
	{
		auto const result = t.set_block(block, rand_sha256());
		if ((block % blocks_per_piece) == blocks_per_piece - 1 || block == num_blocks - 1)
		{
			TEST_CHECK(std::get<0>(result) == aux::merkle_tree::set_block_result::hash_failed);
			TEST_EQUAL(std::get<1>(result), block - (block % blocks_per_piece));
			TEST_EQUAL(std::get<2>(result), blocks_per_piece);
		}
		else
		{
			TEST_CHECK(std::get<0>(result) == aux::merkle_tree::set_block_result::unknown);
		}
		TEST_CHECK(t.verified_leafs() == none_set(num_blocks));
	}
}

TORRENT_TEST(set_block_empty_tree)
{
	int const blocks_per_piece = 4;
	aux::merkle_tree t(num_blocks, blocks_per_piece, f[0].data());

	for (int block = 0; block < num_blocks - 1; ++block)
	{
		// the tree is complete, we know all hashes already. This is just
		// comparing the hash against what we have in the tree
		auto const result = t.set_block(block, f[511 + block]);
		TEST_CHECK(std::get<0>(result) == aux::merkle_tree::set_block_result::unknown);
		TEST_CHECK(t.verified_leafs() == none_set(num_blocks));
	}

	int const block = num_blocks - 1;
	auto const result = t.set_block(block, f[511 + block]);

	TEST_CHECK(std::get<0>(result) == aux::merkle_tree::set_block_result::ok);
	TEST_EQUAL(std::get<1>(result), 0);
	TEST_EQUAL(std::get<2>(result), num_leafs);

	TEST_CHECK(t.verified_leafs() == all_set(num_blocks));
}

TORRENT_TEST(set_block_invalid_empty_tree)
{
	int const blocks_per_piece = 4;
	aux::merkle_tree t(num_blocks, blocks_per_piece, f[0].data());

	for (int block = 0; block < num_blocks; ++block)
	{
		// the tree is complete, we know all hashes already. This is just
		// comparing the hash against what we have in the tree
		auto const result = t.set_block(block, rand_sha256());
		if (block == num_blocks - 1)
			TEST_CHECK(std::get<0>(result) == aux::merkle_tree::set_block_result::hash_failed);
		else
			TEST_CHECK(std::get<0>(result) == aux::merkle_tree::set_block_result::unknown);
		TEST_CHECK(t.verified_leafs() == none_set(num_blocks));
	}
}

TORRENT_TEST(add_hashes_block_layer_no_padding)
{
	aux::merkle_tree t(num_blocks, 4, f[0].data());

	auto const result = t.add_hashes(511, pdiff(1), range(f, 511, num_blocks), span<sha256_hash const>());

	TEST_CHECK(result);
	if (!result) return;

	auto const& res = *result;
	TEST_EQUAL(res.passed.size(), 0);
	TEST_EQUAL(res.failed.size(), 0);

	for (int i = 0; i < 1023; ++i)
		TEST_EQUAL(t[i], f[i]);

	TEST_CHECK(t.verified_leafs() == all_set(num_blocks));
}

TORRENT_TEST(add_hashes_piece_layer_no_padding)
{
	aux::merkle_tree t(num_blocks, 4, f[0].data());

	int const num_pieces = (num_blocks + 3) / 4;
	auto const result = t.add_hashes(127, pdiff(1), range(f, 127, num_pieces), span<sha256_hash const>());

	TEST_CHECK(result);
	if (!result) return;

	auto const& res = *result;
	TEST_EQUAL(res.passed.size(), 0);
	TEST_EQUAL(res.failed.size(), 0);

	for (int i = 0; i < 255; ++i)
		TEST_EQUAL(t[i], f[i]);

	for (int i = 255; i < 1023; ++i)
		TEST_CHECK(t[i].is_all_zeros());

	TEST_CHECK(t.verified_leafs() == none_set(num_blocks));
}

TORRENT_TEST(add_hashes_partial_proofs)
{
	aux::merkle_tree t(num_blocks, 4, f[0].data());

	// set the first 2 layers
	{
		auto const result = t.add_hashes(3, pdiff(1), range(f, 3, 4), span<sha256_hash const>());
		TEST_CHECK(result);
		if (!result) return;

		for (int i = 0; i < 7; ++i)
			TEST_EQUAL(t[i], f[i]);
	}

	// use a proof that ties the first piece node 3 (since we don't need it all
	// the way to the root).
	auto const result = t.add_hashes(127, pdiff(1), range(f, 127, 4), build_proof(f, 31, 3));
	TEST_CHECK(result);

	auto const& res = *result;
	TEST_EQUAL(res.passed.size(), 0);
	TEST_EQUAL(res.failed.size(), 0);

	for (int i = 127; i < 127 + 4; ++i)
		TEST_CHECK(t[i] == f[i]);

	TEST_CHECK(t.verified_leafs() == none_set(num_blocks));
}

// load_piece_layer transitions the tree out of full_tree mode by replacing
// m_tree with the freshly-validated piece layer. The piece_layer and
// block_layer invariants both require m_block_verified to be empty, so
// load_piece_layer must drop it on the transition even when the caller
// hands it a tree that's been brought into full_tree mode with some bits
// set -- a state set up here by installing the piece layer and then
// verifying piece 0 via per-block set_block calls. The INVARIANT_CHECK
// destructor in load_piece_layer enforces this on the way out, and a
// follow-up set_block exercises the entry-side check too.
TORRENT_TEST(load_piece_layer_clears_verified_bits)
{
	int const blocks_per_piece = 4;
	aux::merkle_tree t(num_blocks, blocks_per_piece, f[0].data());

	// install the piece-layer hashes; add_hashes only ever optimizes down to
	// block_layer/empty_tree, so the tree stays in full_tree mode here with
	// m_block_verified all-false
	auto const piece_result =
		t.add_hashes(127, pdiff(1), range(f, 127, 128), span<sha256_hash const>());
	TEST_CHECK(piece_result);
	if (!piece_result) return;

	// set all four block hashes for piece 0; the last call moves us into
	// full_tree mode and verifies the piece, setting m_block_verified[0..3].
	for (int b = 0; b < blocks_per_piece; ++b)
		t.set_block(b, f[511 + b]);
	TEST_CHECK(t.blocks_verified(0, blocks_per_piece));

	// materialize the piece-layer bytes from the reference
	int const npieces = (num_blocks + blocks_per_piece - 1) / blocks_per_piece;
	int const piece_layer_first = merkle_first_leaf(merkle_num_leafs(npieces));
	std::vector<char> piece_layer_bytes(std::size_t(npieces) * sha256_hash::size());
	for (int i = 0; i < npieces; ++i)
		std::memcpy(piece_layer_bytes.data() + i * int(sha256_hash::size()),
			f[piece_layer_first + i].data(),
			sha256_hash::size());

	TEST_CHECK(t.load_piece_layer(piece_layer_bytes));

	// in piece_layer mode with bpp > 1, no blocks should report as verified
	TEST_CHECK(t.verified_leafs().empty());

	// after load_piece_layer the tree is back in the piece_layer-only
	// state, so a single set_block can't yet verify against the sibling.
	auto const result = t.set_block(0, f[511]);
	TEST_CHECK(std::get<0>(result) == aux::merkle_tree::set_block_result::unknown);

	// the set_block above ran allocate_full(), bringing us back to full_tree
	// mode where verified_leafs()/blocks_verified() consult m_block_verified
	// directly (in piece_layer mode they ignore it). allocate_full's resize
	// preserves any pre-existing bits, so had load_piece_layer failed to
	// clear them the stale piece-0 bits would resurface as "verified" here --
	// catching the bug even in builds compiled without invariant checks.
	TEST_CHECK(!t.blocks_verified(0, blocks_per_piece));
	TEST_CHECK(t.verified_leafs() == none_set(num_blocks));
}

// TODO: add test for load_piece_layer()
// TODO: add test for add_hashes() with an odd number of blocks
// TODO: add test for set_block() (setting the last block) with an odd number of blocks

TORRENT_TEST(add_hashes_zero_block_hash)
{
	// a peer can ask us to insert a single block hash of all zeros. that's the
	// same value an unknown node has, so the insert must be rejected rather
	// than silently marking the block as verified. blocks_per_piece is 1 so a
	// lone leaf is a whole piece, as add_hashes() requires; a multi-leaf piece
	// wouldn't exercise this guard anyway, since the root of several leaves
	// isn't all-zero just because one of them is.
	aux::merkle_tree t(num_blocks, 1, f[0].data());

	std::vector<sha256_hash> const hashes{sha256_hash{}};
	std::vector<sha256_hash> const proofs{rand_sha256()};

	auto const result = t.add_hashes(merkle_first_leaf(num_leafs) + 1, pdiff(0), hashes, proofs);

	TEST_CHECK(!result);
	TEST_CHECK(t.verified_leafs() == none_set(num_blocks));
}

// a single-leaf (count==1) add_hashes() call for a leaf that a prior
// set_block() call already gave the correct value must still insert the
// sibling's hash from the proof's first uncle hash, and mark it verified.
// The target leaf's own value doesn't change, but the proof is the only
// place that sibling hash comes from.
TORRENT_TEST(single_leaf_resubmission_populates_sibling)
{
	// blocks_per_piece is 1 so a lone leaf is a whole piece, as add_hashes()
	// requires; this also matches how it can happen for real, e.g. the
	// trailing, less-than-512 batch of a piece-hash request.
	int const blocks_per_piece = 1;
	aux::merkle_tree t(num_blocks, blocks_per_piece, f[0].data());

	// downloaded block 0's data and hashed it locally; stored speculatively,
	// unverified (nothing else is known yet, so this can't be reconciled)
	auto const set_ret = t.set_block(0, f[511]);
	TEST_CHECK(std::get<0>(set_ret) == aux::merkle_tree::set_block_result::unknown);

	// a peer now sends us the network-proven hash for that SAME single
	// block; it matches what we already have, but the sibling's hash
	// (present as the proof's first uncle hash) is new information
	int const sibling = merkle_get_sibling(511);
	auto const result = t.add_hashes(511, pdiff(0), range(f, 511, 1), build_proof(f, 511));
	TEST_CHECK(result);

	TEST_CHECK(t.has_node(sibling));
	TEST_CHECK(t[sibling] == f[sibling]);
	TEST_CHECK(t.blocks_verified(1, 1));
}

// when there's a single block per piece, the sibling leaf populated from the
// proof's first uncle hash is only proven correct, not backed by downloaded
// data (no set_block() was ever called for it). It must not show up in
// add_hashes()'s passed list, even though blocks_verified() reports it
// verified.
TORRENT_TEST(single_leaf_resubmission_does_not_report_unknown_sibling_passed)
{
	int const blocks_per_piece = 1;
	aux::merkle_tree t(num_blocks, blocks_per_piece, f[0].data());

	auto const set_ret = t.set_block(0, f[511]);
	TEST_CHECK(std::get<0>(set_ret) == aux::merkle_tree::set_block_result::unknown);

	int const sibling = merkle_get_sibling(511);
	auto const result = t.add_hashes(511, pdiff(0), range(f, 511, 1), build_proof(f, 511));
	TEST_CHECK(result);
	if (!result)
		return;

	TEST_CHECK(t.has_node(sibling));
	TEST_CHECK(t[sibling] == f[sibling]);
	TEST_CHECK(t.blocks_verified(1, 1));

	// block 0 (the requested leaf, already known via set_block()) completes
	// its whole piece; block 1 (the sibling, only ever proven via this
	// proof, never downloaded) must not, despite also being verified
	TEST_EQUAL(result->passed.size(), 1);
	TEST_CHECK(
		std::find(result->passed.begin(), result->passed.end(), 0_piece) != result->passed.end());
	TEST_CHECK(
		std::find(result->passed.begin(), result->passed.end(), 1_piece) == result->passed.end());
}

// mirror of the case above: the sibling's block was already downloaded and
// hashed via set_block() (but left unverified, since nothing else was known
// yet), while the requested leaf itself is new. Reconciling the sibling's
// data-backed hash against the proof must report the sibling's piece as
// passed; the requested leaf's own piece must not, since its data was
// never downloaded.
TORRENT_TEST(single_leaf_resubmission_reports_previously_known_sibling_passed)
{
	int const blocks_per_piece = 1;
	aux::merkle_tree t(num_blocks, blocks_per_piece, f[0].data());

	int const sibling = merkle_get_sibling(511);
	auto const set_ret = t.set_block(1, f[sibling]);
	TEST_CHECK(std::get<0>(set_ret) == aux::merkle_tree::set_block_result::unknown);

	auto const result = t.add_hashes(511, pdiff(0), range(f, 511, 1), build_proof(f, 511));
	TEST_CHECK(result);
	if (!result)
		return;

	TEST_CHECK(t.has_node(sibling));
	TEST_CHECK(t[sibling] == f[sibling]);
	TEST_CHECK(t.blocks_verified(0, 2));

	// block 1 (the sibling, already known via set_block() before this call)
	// completes its whole piece once reconciled; block 0 (the requested
	// leaf, only just proven, never downloaded) must not
	TEST_EQUAL(result->passed.size(), 1);
	TEST_CHECK(
		std::find(result->passed.begin(), result->passed.end(), 1_piece) != result->passed.end());
	TEST_CHECK(
		std::find(result->passed.begin(), result->passed.end(), 0_piece) == result->passed.end());
}

// allocate_full() must preserve the implicit verified bit of a
// single-block tree; add_hashes() with no uncle_hashes is the simplest
// way to trigger it.
TORRENT_TEST(single_block_tree_allocate_full_preserves_verified_bit)
{
	aux::merkle_tree t(1, 1, f[0].data());

	auto const result = t.add_hashes(0, pdiff(0), range(f, 0, 1), span<sha256_hash const>());
	TEST_CHECK(result);

	TEST_CHECK(t.blocks_verified(0, 1));
}

// insert_root_idx == 0 only happens for a single-block tree, where the root
// is the leaf itself and has no sibling. merkle_get_sibling() asserts
// tree_node > 0, so add_hashes() must not evaluate it for this tree's lone
// leaf, even when a peer sends a (bogus, since none can exist) non-empty
// uncle_hashes list for it.
TORRENT_TEST(add_hashes_single_block_tree_rejects_uncle_hashes)
{
	aux::merkle_tree t(1, 1, f[0].data());

	std::vector<sha256_hash> const bogus_proof{rand_sha256()};
	auto const result = t.add_hashes(0, pdiff(0), range(f, 0, 1), bogus_proof);
	TEST_CHECK(!result);
}
